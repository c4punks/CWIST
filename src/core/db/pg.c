/**
 * @file pg.c
 * @brief PostgreSQL client integration using libpq.
 */

#include <cwist/core/db/pg.h>
#include <cwist/core/mem/alloc.h>
#include <cwist/core/mem/gc.h>
#include <openssl/crypto.h>
#include <arpa/inet.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#if defined(CWIST_HAS_LIBPQ)
#if defined(__has_include)
#if __has_include(<libpq-fe.h>)
#define CWIST_INTERNAL_LIBPQ 1
#include <libpq-fe.h>
#elif __has_include(<postgresql/libpq-fe.h>)
#define CWIST_INTERNAL_LIBPQ 1
#include <postgresql/libpq-fe.h>
#endif
#else
#define CWIST_INTERNAL_LIBPQ 1
#include <libpq-fe.h>
#endif
#endif

#if defined(CWIST_INTERNAL_LIBPQ)

#define CWIST_PG_MAX_FIELDS 4096
#define CWIST_PG_MAX_ROWS 100000
#define CWIST_PG_MAX_CELL_BYTES (16U * 1024U * 1024U)
#define CWIST_PG_DEFAULT_QUERY_TIMEOUT_MS 30000

struct cwist_pg {
    PGconn *conn;
    char last_error[512];
    int query_timeout_ms;
    size_t pool_slot;
};

struct cwist_pg_pool {
    char *conninfo;
    size_t size;
    size_t idle_head;
    size_t idle_count;
    size_t in_use;
    cwist_pg_t **conns;
    size_t *idle_slots;
    bool *leased;
    bool closing;
    /* Process that created the pool; operations from any other process
     * (a fork() child) fail closed before touching mutexes or sockets. */
    pid_t owner_pid;
    _Atomic size_t acquire_refs;
    pthread_mutex_t mtx;
    pthread_cond_t cond;
};

static void set_last_error(cwist_pg_t *pg, const char *msg) {
    if (!pg) return;
    if (msg) {
        snprintf(pg->last_error, sizeof(pg->last_error), "%s", msg);
    } else {
        pg->last_error[0] = '\0';
    }
}

static long long pg_now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static int pg_wait_until_revents(cwist_pg_t *pg, short events, long long deadline,
                                 short *out_revents) {
    if (out_revents) *out_revents = 0;
    int fd = PQsocket(pg->conn);
    if (fd < 0) return -1;
    for (;;) {
        long long remaining = deadline - pg_now_ms();
        if (remaining <= 0) {
            set_last_error(pg, "database operation timed out");
            return 0;
        }
        struct pollfd pfd = {.fd = fd, .events = events, .revents = 0};
        int rc = poll(&pfd, 1, remaining > 2147483647 ? 2147483647 : (int)remaining);
        if (rc > 0) {
            if (out_revents) *out_revents = pfd.revents;
            return 1;
        }
        if (rc == 0) {
            set_last_error(pg, "database operation timed out");
            return 0;
        }
        if (errno != EINTR) {
            set_last_error(pg, strerror(errno));
            return -1;
        }
    }
}

static int pg_wait_until(cwist_pg_t *pg, short events, long long deadline) {
    return pg_wait_until_revents(pg, events, deadline, NULL);
}

static void pg_abort_connection(cwist_pg_t *pg) {
    if (pg->conn) {
        PQfinish(pg->conn);
        pg->conn = NULL;
    }
}

static int pg_flush(cwist_pg_t *pg, long long deadline) {
    int rc;
    while ((rc = PQflush(pg->conn)) == 1) {
        short revents = 0;
        if (pg_wait_until_revents(pg, POLLIN | POLLOUT, deadline, &revents) != 1) return -1;
        if ((revents & (POLLIN | POLLHUP | POLLERR)) != 0) {
            if (!PQconsumeInput(pg->conn)) {
                set_last_error(pg, PQerrorMessage(pg->conn));
                return -1;
            }
        }
    }
    if (rc < 0) set_last_error(pg, PQerrorMessage(pg->conn));
    return rc;
}

static PGresult *pg_results(cwist_pg_t *pg, const char *sql, int n_params,
                            const char *const *param_values) {
    int timeout_ms = pg->query_timeout_ms > 0 ? pg->query_timeout_ms
                                              : CWIST_PG_DEFAULT_QUERY_TIMEOUT_MS;
    long long deadline = pg_now_ms() + timeout_ms;
    int sent = n_params >= 0 ? PQsendQueryParams(pg->conn, sql, n_params, NULL,
                                                 param_values, NULL, NULL, 0)
                             : PQsendQuery(pg->conn, sql);
    if (sent != 1) {
        set_last_error(pg, PQerrorMessage(pg->conn));
        return NULL;
    }
    if (pg_flush(pg, deadline) < 0) return NULL;

    PGresult *last = NULL;
    for (;;) {
        while (PQisBusy(pg->conn)) {
            if (!PQconsumeInput(pg->conn)) {
                set_last_error(pg, PQerrorMessage(pg->conn));
                goto fail;
            }
            if (!PQisBusy(pg->conn)) break;
            if (pg_wait_until(pg, POLLIN, deadline) != 1) goto fail;
        }
        PGresult *next = PQgetResult(pg->conn);
        if (!next) return last;
        ExecStatusType st = PQresultStatus(next);
        if (st == PGRES_COPY_IN || st == PGRES_COPY_OUT || st == PGRES_COPY_BOTH) {
            set_last_error(pg, "COPY protocol responses are not supported");
            PQclear(next);
            pg_abort_connection(pg);
            goto fail;
        }
        PQclear(last);
        last = next;
    }

fail:
    PQclear(last);
    return NULL;
}

static bool pg_addr_is_loopback(const char *addr) {
    struct in_addr v4;
    if (inet_pton(AF_INET, addr, &v4) == 1) {
        return (ntohl(v4.s_addr) >> 24) == 127U;
    }
    struct in6_addr v6;
    if (inet_pton(AF_INET6, addr, &v6) == 1) {
        return IN6_IS_ADDR_LOOPBACK(&v6) != 0;
    }
    return false;
}

static bool pg_host_list_is_local(const char *list, bool allow_hostname) {
    if (!list || list[0] == '\0') return true;
    const char *p = list;
    while (*p != '\0') {
        const char *comma = strchr(p, ',');
        size_t len = comma ? (size_t)(comma - p) : strlen(p);
        if (len == 0 || len >= 256) return false;
        char token[256];
        memcpy(token, p, len);
        token[len] = '\0';
        bool local = false;
        if (allow_hostname && (token[0] == '/' || token[0] == '@' ||
                               strcasecmp(token, "localhost") == 0)) {
            local = true;
        } else if (pg_addr_is_loopback(token)) {
            local = true;
        }
        if (!local) return false;
        p = comma ? comma + 1 : p + len;
    }
    return true;
}

static bool pg_check_tls_policy(const char *conninfo) {
    char *errmsg = NULL;
    PQconninfoOption *opts = PQconninfoParse(conninfo, &errmsg);
    if (!opts) {
        if (errmsg) {
            fprintf(stderr, "[cwist][pg] error: failed to parse conninfo: %s\n", errmsg);
            PQfreemem(errmsg);
        } else {
            fprintf(stderr, "[cwist][pg] error: failed to parse conninfo\n");
        }
        return false;
    }

    const char *host = NULL;
    const char *hostaddr = NULL;
    const char *sslmode = NULL;
    for (PQconninfoOption *o = opts; o->keyword != NULL; o++) {
        if (strcmp(o->keyword, "host") == 0) {
            host = o->val;
        } else if (strcmp(o->keyword, "hostaddr") == 0) {
            hostaddr = o->val;
        } else if (strcmp(o->keyword, "sslmode") == 0) {
            sslmode = o->val;
        }
    }

    if (!host) {
        host = getenv("PGHOST");
    }
    if (!hostaddr) {
        hostaddr = getenv("PGHOSTADDR");
    }
    if (!sslmode || sslmode[0] == '\0') {
        sslmode = getenv("PGSSLMODE");
    }

    bool is_local = (hostaddr && hostaddr[0] != '\0')
                        ? pg_host_list_is_local(hostaddr, false)
                        : pg_host_list_is_local(host, true);
    bool ssl_unset = (!sslmode || sslmode[0] == '\0');
    bool allowed = true;
    if (!is_local && ssl_unset) {
        const char *allow_env = getenv("CWIST_PG_ALLOW_INSECURE");
        if (allow_env && strcmp(allow_env, "1") == 0) {
            fprintf(stderr, "[cwist][pg] warning: non-local connection without explicit sslmode\n");
        } else {
            fprintf(stderr,
                    "[cwist][pg] error: refusing non-local connection without explicit sslmode "
                    "(set sslmode=require/verify-full or CWIST_PG_ALLOW_INSECURE=1)\n");
            allowed = false;
        }
    } else if (!is_local && (strcasecmp(sslmode, "disable") == 0 ||
                             strcasecmp(sslmode, "allow") == 0 ||
                             strcasecmp(sslmode, "prefer") == 0)) {
        fprintf(stderr, "[cwist][pg] warning: non-local connection configured with sslmode=%s\n",
                sslmode);
    }

    PQconninfoFree(opts);
    return allowed;
}

cwist_pg_t *cwist_pg_connect(const char *conninfo) {
    if (!conninfo || conninfo[0] == '\0') return NULL;
    if (!pg_check_tls_policy(conninfo)) return NULL;

    cwist_pg_t *pg = (cwist_pg_t *)cwist_alloc(sizeof(*pg));
    if (!pg) return NULL;
    memset(pg, 0, sizeof(*pg));
    pg->query_timeout_ms = CWIST_PG_DEFAULT_QUERY_TIMEOUT_MS;

    pg->conn = PQconnectStart(conninfo);
    if (!pg->conn) {
        cwist_free(pg);
        return NULL;
    }
    long long deadline = pg_now_ms() + 5000;
    for (;;) {
        PostgresPollingStatusType status = PQconnectPoll(pg->conn);
        if (status == PGRES_POLLING_OK) break;
        if (status == PGRES_POLLING_FAILED) {
            set_last_error(pg, PQerrorMessage(pg->conn));
            pg_abort_connection(pg);
            cwist_free(pg);
            return NULL;
        }
        short events = status == PGRES_POLLING_READING ? POLLIN : POLLOUT;
        if (pg_wait_until(pg, events, deadline) != 1) {
            pg_abort_connection(pg);
            cwist_free(pg);
            return NULL;
        }
    }
    if (PQsetnonblocking(pg->conn, 1) != 0) {
        set_last_error(pg, PQerrorMessage(pg->conn));
        pg_abort_connection(pg);
        cwist_free(pg);
        return NULL;
    }

    set_last_error(pg, NULL);
    if (cwist_full_gc_enabled()) cwist_gc_scope_disown(pg);
    return pg;
}

void cwist_pg_disconnect(cwist_pg_t *pg) {
    if (!pg) return;
    if (pg->conn) {
        PQfinish(pg->conn);
        pg->conn = NULL;
    }
    cwist_free(pg);
}

bool cwist_pg_is_connected(cwist_pg_t *pg) {
    if (!pg || !pg->conn) return false;
    return PQstatus(pg->conn) == CONNECTION_OK;
}

cwist_error_t cwist_pg_exec(cwist_pg_t *pg, const char *sql) {
    cwist_error_t err = make_error(CWIST_ERR_INT16);
    if (!pg || !pg->conn || !sql) {
        err.error.err_i16 = CWIST_ERROR_INVALID_PARAM;
        return err;
    }

    PGresult *res = pg_results(pg, sql, -1, NULL);
    if (!res) {
        pg_abort_connection(pg);
        err.error.err_i16 = CWIST_ERROR_IO;
        return err;
    }

    ExecStatusType status = PQresultStatus(res);
    if (status != PGRES_COMMAND_OK && status != PGRES_TUPLES_OK) {
        set_last_error(pg, PQresultErrorMessage(res));
        PQclear(res);
        err.error.err_i16 = CWIST_ERROR_PROTOCOL;
        return err;
    }

    PQclear(res);
    set_last_error(pg, NULL);
    err.error.err_i16 = CWIST_SUCCESS;
    return err;
}

cwist_error_t cwist_pg_exec_params(cwist_pg_t *pg, const char *sql, int n_params,
                                   const char *const *param_values, cJSON **out_rows) {
    cwist_error_t err = make_error(CWIST_ERR_INT16);
    cJSON *rows = NULL;
    if (out_rows) *out_rows = NULL;
    if (!pg || !pg->conn || !sql || n_params < 0 || (n_params > 0 && !param_values)) {
        err.error.err_i16 = CWIST_ERROR_INVALID_PARAM;
        return err;
    }

    PGresult *res = pg_results(pg, sql, n_params, param_values);
    if (!res) {
        pg_abort_connection(pg);
        err.error.err_i16 = CWIST_ERROR_IO;
        return err;
    }

    ExecStatusType status = PQresultStatus(res);
    if (status != PGRES_COMMAND_OK && status != PGRES_TUPLES_OK) {
        set_last_error(pg, PQresultErrorMessage(res));
        PQclear(res);
        err.error.err_i16 = CWIST_ERROR_PROTOCOL;
        return err;
    }

    if (out_rows) {
        int n_rows = PQntuples(res);
        int n_fields = PQnfields(res);
        if (n_rows < 0 || n_rows > CWIST_PG_MAX_ROWS ||
            n_fields < 0 || n_fields > CWIST_PG_MAX_FIELDS) {
            PQclear(res);
            set_last_error(pg, "result exceeds maximum row or field count");
            err.error.err_i16 = CWIST_ERROR_PROTOCOL;
            return err;
        }
        rows = cJSON_CreateArray();
        if (!rows) goto oom;

        for (int i = 0; i < n_rows; i++) {
            cJSON *row = cJSON_CreateObject();
            if (!row) goto oom;
            for (int j = 0; j < n_fields; j++) {
                const char *field_name = PQfname(res, j);
                cJSON *cell;
                if (PQgetisnull(res, i, j)) {
                    cell = cJSON_AddNullToObject(row, field_name);
                } else {
                    int cell_len = PQgetlength(res, i, j);
                    if (cell_len < 0 || (size_t)cell_len > CWIST_PG_MAX_CELL_BYTES) {
                        cJSON_Delete(row);
                        cJSON_Delete(rows);
                        PQclear(res);
                        set_last_error(pg, "result cell exceeds maximum size");
                        err.error.err_i16 = CWIST_ERROR_PROTOCOL;
                        return err;
                    }
                    cell = cJSON_AddStringToObject(row, field_name, PQgetvalue(res, i, j));
                }
                if (!cell) {
                    cJSON_Delete(row);
                    goto oom;
                }
            }
            if (!cJSON_AddItemToArray(rows, row)) {
                cJSON_Delete(row);
                goto oom;
            }
        }
        *out_rows = rows;
    }

    PQclear(res);
    set_last_error(pg, NULL);
    err.error.err_i16 = CWIST_SUCCESS;
    return err;

oom:
    cJSON_Delete(rows);
    PQclear(res);
    set_last_error(pg, "out of memory");
    err.error.err_i16 = CWIST_ERROR_NOMEM;
    return err;
}

cwist_error_t cwist_pg_begin(cwist_pg_t *pg) {
    return cwist_pg_exec(pg, "BEGIN;");
}

cwist_error_t cwist_pg_commit(cwist_pg_t *pg) {
    return cwist_pg_exec(pg, "COMMIT;");
}

cwist_error_t cwist_pg_rollback(cwist_pg_t *pg) {
    return cwist_pg_exec(pg, "ROLLBACK;");
}

const char *cwist_pg_last_error(cwist_pg_t *pg) {
    if (!pg) return "";
    return pg->last_error;
}

bool cwist_pg_ping(cwist_pg_t *pg) {
    if (!pg || !pg->conn) return false;
    if (PQstatus(pg->conn) != CONNECTION_OK) {
        set_last_error(pg, PQerrorMessage(pg->conn));
        return false;
    }
    PGresult *res = pg_results(pg, "SELECT 1;", -1, NULL);
    if (!res) {
        pg_abort_connection(pg);
        return false;
    }
    ExecStatusType status = PQresultStatus(res);
    bool ok = (status == PGRES_TUPLES_OK || status == PGRES_COMMAND_OK);
    if (!ok) {
        set_last_error(pg, PQresultErrorMessage(res));
    } else {
        set_last_error(pg, NULL);
    }
    PQclear(res);
    return ok;
}

void cwist_pg_set_timeout_ms(cwist_pg_t *pg, int query_timeout_ms) {
    if (!pg) return;
    pg->query_timeout_ms = query_timeout_ms > 0 ? query_timeout_ms
                                                : CWIST_PG_DEFAULT_QUERY_TIMEOUT_MS;
}

static void pg_pool_idle_push_locked(cwist_pg_pool_t *pool, size_t slot) {
    size_t tail = pool->idle_head + pool->idle_count;
    if (tail >= pool->size) tail -= pool->size;
    pool->idle_slots[tail] = slot;
    ++pool->idle_count;
}

static cwist_pg_t *pg_pool_acquire_locked(cwist_pg_pool_t *pool, size_t *out_slot) {
    if (pool->closing || pool->idle_count == 0) return NULL;
    size_t slot = pool->idle_slots[pool->idle_head];
    if (++pool->idle_head == pool->size) pool->idle_head = 0;
    --pool->idle_count;
    pool->leased[slot] = true;
    ++pool->in_use;
    *out_slot = slot;
    return pool->conns[slot];
}

static void pg_pool_acquire_leave_locked(cwist_pg_pool_t *pool) {
    atomic_fetch_sub_explicit(&pool->acquire_refs, 1, memory_order_release);
    if (pool->closing && atomic_load_explicit(&pool->acquire_refs, memory_order_acquire) == 0) {
        pthread_cond_broadcast(&pool->cond);
    }
}

cwist_pg_pool_t *cwist_pg_pool_create(const char *conninfo, size_t size) {
    if (!conninfo || conninfo[0] == '\0' || size == 0) return NULL;

    cwist_pg_pool_t *pool = (cwist_pg_pool_t *)cwist_alloc(sizeof(*pool));
    if (!pool) return NULL;
    if (cwist_full_gc_enabled()) cwist_gc_scope_disown(pool);
    memset(pool, 0, sizeof(*pool));
    pool->owner_pid = getpid();

    pool->conninfo = cwist_strdup(conninfo);
    pool->conns = (cwist_pg_t **)cwist_alloc_array(size, sizeof(*pool->conns));
    pool->idle_slots = (size_t *)cwist_alloc_array(size, sizeof(*pool->idle_slots));
    pool->leased = (bool *)cwist_alloc_array(size, sizeof(*pool->leased));
    if (pool->conninfo && cwist_full_gc_enabled()) cwist_gc_scope_disown(pool->conninfo);
    if (pool->conns && cwist_full_gc_enabled()) cwist_gc_scope_disown(pool->conns);
    if (pool->idle_slots && cwist_full_gc_enabled()) cwist_gc_scope_disown(pool->idle_slots);
    if (pool->leased && cwist_full_gc_enabled()) cwist_gc_scope_disown(pool->leased);

    bool mutex_ready = false;
    bool cond_ready = false;
    if (!pool->conninfo || !pool->conns || !pool->idle_slots || !pool->leased) goto fail;

    memset(pool->conns, 0, size * sizeof(*pool->conns));
    memset(pool->idle_slots, 0, size * sizeof(*pool->idle_slots));
    memset(pool->leased, 0, size * sizeof(*pool->leased));

    if (pthread_mutex_init(&pool->mtx, NULL) != 0) goto fail;
    mutex_ready = true;
    if (pthread_cond_init(&pool->cond, NULL) != 0) goto fail;
    cond_ready = true;

    pool->size = size;
    for (size_t i = 0; i < size; ++i) {
        cwist_pg_t *conn = cwist_pg_connect(pool->conninfo);
        if (!conn) goto fail;
        conn->pool_slot = i;
        pool->conns[i] = conn;
        pool->idle_slots[pool->idle_count++] = i;
    }
    return pool;

fail:
    if (pool->conns) {
        for (size_t i = 0; i < size; ++i) cwist_pg_disconnect(pool->conns[i]);
    }
    if (cond_ready) pthread_cond_destroy(&pool->cond);
    if (mutex_ready) pthread_mutex_destroy(&pool->mtx);
    cwist_free(pool->leased);
    cwist_free(pool->idle_slots);
    cwist_free(pool->conns);
    if (pool->conninfo) OPENSSL_cleanse(pool->conninfo, strlen(pool->conninfo));
    cwist_free(pool->conninfo);
    cwist_free(pool);
    return NULL;
}

void cwist_pg_pool_destroy(cwist_pg_pool_t *pool) {
    if (!pool || pool->owner_pid != getpid()) return;
    pthread_mutex_lock(&pool->mtx);
    pool->closing = true;
    pthread_cond_broadcast(&pool->cond);
    while (pool->in_use != 0 ||
           atomic_load_explicit(&pool->acquire_refs, memory_order_acquire) != 0) {
        pthread_cond_wait(&pool->cond, &pool->mtx);
    }
    pthread_mutex_unlock(&pool->mtx);

    for (size_t i = 0; i < pool->size; ++i) cwist_pg_disconnect(pool->conns[i]);
    pthread_cond_destroy(&pool->cond);
    pthread_mutex_destroy(&pool->mtx);
    cwist_free(pool->leased);
    cwist_free(pool->idle_slots);
    cwist_free(pool->conns);
    if (pool->conninfo) OPENSSL_cleanse(pool->conninfo, strlen(pool->conninfo));
    cwist_free(pool->conninfo);
    cwist_free(pool);
}

cwist_pg_t *cwist_pg_pool_acquire(cwist_pg_pool_t *pool) {
    if (!pool || pool->owner_pid != getpid()) return NULL;
    atomic_fetch_add_explicit(&pool->acquire_refs, 1, memory_order_acquire);
    pthread_mutex_lock(&pool->mtx);
    while (!pool->closing && pool->idle_count == 0) {
        pthread_cond_wait(&pool->cond, &pool->mtx);
    }
    size_t slot = 0;
    cwist_pg_t *conn = pg_pool_acquire_locked(pool, &slot);
    pg_pool_acquire_leave_locked(pool);
    pthread_mutex_unlock(&pool->mtx);

    if (!conn) return NULL;
    bool healthy =
        cwist_pg_is_connected(conn) && PQtransactionStatus(conn->conn) == PQTRANS_IDLE;
    if (!healthy) {
        int saved_timeout = conn->query_timeout_ms;
        cwist_pg_t *fresh = cwist_pg_connect(pool->conninfo);
        if (fresh) {
            fresh->query_timeout_ms = saved_timeout;
            fresh->pool_slot = slot;
            cwist_pg_disconnect(conn);
            pthread_mutex_lock(&pool->mtx);
            pool->conns[slot] = fresh;
            pthread_mutex_unlock(&pool->mtx);
            return fresh;
        }
        /* Tear down any still-open dirty/in-transaction session so the slot
         * cannot be handed out without a clean reconnect (#1895). */
        pg_abort_connection(conn);
        pthread_mutex_lock(&pool->mtx);
        pool->leased[slot] = false;
        pg_pool_idle_push_locked(pool, slot);
        --pool->in_use;
        if (pool->closing) {
            pthread_cond_broadcast(&pool->cond);
        } else {
            pthread_cond_signal(&pool->cond);
        }
        pthread_mutex_unlock(&pool->mtx);
        return NULL;
    }
    return conn;
}

void cwist_pg_pool_release(cwist_pg_pool_t *pool, cwist_pg_t *conn) {
    if (!pool || !conn || pool->owner_pid != getpid()) return;
    pthread_mutex_lock(&pool->mtx);
    size_t slot = pool->size;
    for (size_t i = 0; i < pool->size; i++) {
        if (pool->conns[i] == conn) {
            slot = i;
            break;
        }
    }
    if (slot >= pool->size || !pool->leased[slot] || pool->idle_count >= pool->size) {
        pthread_mutex_unlock(&pool->mtx);
        return;
    }
    /* Claim exclusive release ownership before unlocking so concurrent
     * double-releases cannot race on PGconn I/O or corrupt idle_slots. */
    pool->leased[slot] = false;
    bool closing = pool->closing;
    pthread_mutex_unlock(&pool->mtx);

    if (!closing) {
        if (conn->conn && PQstatus(conn->conn) == CONNECTION_OK) {
            PGTransactionStatusType tx = PQtransactionStatus(conn->conn);
            if (tx == PQTRANS_INTRANS || tx == PQTRANS_INERROR) {
                (void)cwist_pg_rollback(conn);
            }
        }
        bool healthy = cwist_pg_is_connected(conn) &&
                       PQtransactionStatus(conn->conn) == PQTRANS_IDLE;
        if (!healthy) {
            int saved_timeout = conn->query_timeout_ms;
            cwist_pg_t *fresh = cwist_pg_connect(pool->conninfo);
            if (fresh) {
                fresh->query_timeout_ms = saved_timeout;
                fresh->pool_slot = slot;
                cwist_pg_disconnect(conn);
                conn = fresh;
            } else {
                /* Never return a dirty or in-transaction PGconn to idle_slots
                 * if replacement reconnect fails (#1895). */
                pg_abort_connection(conn);
            }
        }
    }

    pthread_mutex_lock(&pool->mtx);
    pool->conns[slot] = conn;
    pg_pool_idle_push_locked(pool, slot);
    --pool->in_use;
    if (pool->closing) {
        pthread_cond_broadcast(&pool->cond);
    } else {
        pthread_cond_signal(&pool->cond);
    }
    pthread_mutex_unlock(&pool->mtx);
}

cwist_error_t cwist_pg_pool_exec(cwist_pg_pool_t *pool, const char *sql) {
    cwist_error_t err = make_error(CWIST_ERR_INT16);
    if (!pool || !sql) {
        err.error.err_i16 = CWIST_ERROR_INVALID_PARAM;
        return err;
    }
    cwist_pg_t *conn = cwist_pg_pool_acquire(pool);
    if (!conn) {
        err.error.err_i16 = CWIST_ERROR_IO;
        return err;
    }
    err = cwist_pg_exec(conn, sql);
    cwist_pg_pool_release(pool, conn);
    return err;
}

cwist_error_t cwist_pg_pool_exec_params(cwist_pg_pool_t *pool, const char *sql, int n_params,
                                        const char *const *param_values, cJSON **out_rows) {
    cwist_error_t err = make_error(CWIST_ERR_INT16);
    if (out_rows) *out_rows = NULL;
    if (!pool || !sql || n_params < 0 || (n_params > 0 && !param_values)) {
        err.error.err_i16 = CWIST_ERROR_INVALID_PARAM;
        return err;
    }
    cwist_pg_t *conn = cwist_pg_pool_acquire(pool);
    if (!conn) {
        err.error.err_i16 = CWIST_ERROR_IO;
        return err;
    }
    err = cwist_pg_exec_params(conn, sql, n_params, param_values, out_rows);
    cwist_pg_pool_release(pool, conn);
    return err;
}

#else

/* Stubs when CWIST_HAS_LIBPQ is not enabled or libpq header is absent */
cwist_pg_t *cwist_pg_connect(const char *conninfo) {
    (void)conninfo;
    return NULL;
}

void cwist_pg_disconnect(cwist_pg_t *pg) {
    (void)pg;
}

bool cwist_pg_is_connected(cwist_pg_t *pg) {
    (void)pg;
    return false;
}

cwist_error_t cwist_pg_exec(cwist_pg_t *pg, const char *sql) {
    (void)pg; (void)sql;
    cwist_error_t err = make_error(CWIST_ERR_INT16);
    err.error.err_i16 = -1;
    return err;
}

cwist_error_t cwist_pg_exec_params(cwist_pg_t *pg, const char *sql, int n_params,
                                   const char *const *param_values, cJSON **out_rows) {
    (void)pg; (void)sql; (void)n_params; (void)param_values;
    if (out_rows) *out_rows = NULL;
    cwist_error_t err = make_error(CWIST_ERR_INT16);
    err.error.err_i16 = -1;
    return err;
}

cwist_error_t cwist_pg_begin(cwist_pg_t *pg) {
    (void)pg;
    cwist_error_t err = make_error(CWIST_ERR_INT16);
    err.error.err_i16 = -1;
    return err;
}

cwist_error_t cwist_pg_commit(cwist_pg_t *pg) {
    (void)pg;
    cwist_error_t err = make_error(CWIST_ERR_INT16);
    err.error.err_i16 = -1;
    return err;
}

cwist_error_t cwist_pg_rollback(cwist_pg_t *pg) {
    (void)pg;
    cwist_error_t err = make_error(CWIST_ERR_INT16);
    err.error.err_i16 = -1;
    return err;
}

const char *cwist_pg_last_error(cwist_pg_t *pg) {
    (void)pg;
    return "libpq support is disabled";
}

bool cwist_pg_ping(cwist_pg_t *pg) {
    (void)pg;
    return false;
}

void cwist_pg_set_timeout_ms(cwist_pg_t *pg, int query_timeout_ms) {
    (void)pg;
    (void)query_timeout_ms;
}

cwist_pg_pool_t *cwist_pg_pool_create(const char *conninfo, size_t size) {
    (void)conninfo;
    (void)size;
    return NULL;
}

void cwist_pg_pool_destroy(cwist_pg_pool_t *pool) {
    (void)pool;
}

cwist_pg_t *cwist_pg_pool_acquire(cwist_pg_pool_t *pool) {
    (void)pool;
    return NULL;
}

void cwist_pg_pool_release(cwist_pg_pool_t *pool, cwist_pg_t *conn) {
    (void)pool;
    (void)conn;
}

cwist_error_t cwist_pg_pool_exec(cwist_pg_pool_t *pool, const char *sql) {
    (void)pool;
    (void)sql;
    cwist_error_t err = make_error(CWIST_ERR_INT16);
    err.error.err_i16 = -1;
    return err;
}

cwist_error_t cwist_pg_pool_exec_params(cwist_pg_pool_t *pool, const char *sql, int n_params,
                                        const char *const *param_values, cJSON **out_rows) {
    (void)pool;
    (void)sql;
    (void)n_params;
    (void)param_values;
    if (out_rows) *out_rows = NULL;
    cwist_error_t err = make_error(CWIST_ERR_INT16);
    err.error.err_i16 = -1;
    return err;
}

#endif
