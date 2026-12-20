/**
 * @file orm_socket.c
 * @brief SQLite-to-socket bridge implementation.
 *
 * This file is the only place in the ORM subsystem that directly
 * links against SQLite3.  It exposes the database as a byte stream
 * over a local Unix socket pair so that cwist_orm_t remains fully
 * decoupled from sqlite3.h.
 *
 * Trust boundary: the worker executes whatever SQL text arrives on its
 * end of the pair, verbatim.  That is safe only because the pair is
 * created with socketpair(AF_UNIX) in cwist_db_transfer_sqlite_to_socket():
 * it has no filesystem path or network address, so no other process can
 * connect to it, and the only peer is the caller's end (normally a
 * cwist_orm_t in the same process).  Anyone holding that caller fd can run
 * arbitrary SQL against the database, so it must never be handed to an
 * untrusted party (SCM_RIGHTS, inheritance across fork() without exec, and
 * so on).  Escaping of untrusted values is the job of the layer that
 * builds the SQL (orm.c), not of this bridge.
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE 1
#endif
#include <cwist/core/orm/orm_socket.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <arpa/inet.h>
#include <stdint.h>

#include <sqlite3.h>
#include <cjson/cJSON.h>
#include <cwist/core/mem/alloc.h>
#include "../utils/number_internal.h"
#include <math.h>
#include <stdbool.h>

/* ------------------------------------------------------------------------- */
/* Protocol constants                                                        */
/* ------------------------------------------------------------------------- */

/** @brief Magic value placed at the start of every response. */
#define ORM_PROTO_MAGIC 0x43574F52   /* "CWOR" in ASCII hex trickery */

/* ------------------------------------------------------------------------- */
/* Worker context                                                            */
/* ------------------------------------------------------------------------- */

/**
 * @brief Bundle passed to the background worker thread.
 */
typedef struct {
    int fd;       /**< Server-side socket descriptor. */
    char *db_path;  /**< SQLite database path (heap-allocated). */
} cwist_orm_worker_ctx_t;

/* ------------------------------------------------------------------------- */
/* Helpers                                                                   */
/* ------------------------------------------------------------------------- */

/**
 * @brief Receive exactly @p n bytes from @p fd into @p buf.
 * @return 0 on success, -1 on EOF or error.
 */
static int recv_all(int fd, void *buf, size_t n) {
    size_t total = 0;
    char *p = (char *)buf;
    while (total < n) {
        ssize_t r = recv(fd, p + total, n - total, MSG_WAITALL);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) return -1;
        total += (size_t)r;
    }
    return 0;
}

/**
 * @brief Send exactly @p n bytes from @p buf to @p fd.
 * @return 0 on success, -1 on error.
 */
static int send_all(int fd, const void *buf, size_t n) {
    size_t total = 0;
    const char *p = (const char *)buf;
    while (total < n) {
#ifdef MSG_NOSIGNAL
        ssize_t w = send(fd, p + total, n - total, MSG_NOSIGNAL);
#else
        ssize_t w = send(fd, p + total, n - total, 0);
#endif
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) return -1;
        total += (size_t)w;
    }
    return 0;
}

/**
 * @brief Free a heap-allocated worker context.
 */
static void free_worker_ctx(cwist_orm_worker_ctx_t *ctx) {
    /* The context is allocated by the caller's thread and freed by the
     * detached worker, so it stays on the raw allocator: a cwist_alloc
     * scope sweep on the caller side must not reclaim it. */
    if (!ctx) return;
    free(ctx->db_path);
    free(ctx);
}

/* ------------------------------------------------------------------------- */
/* SQLite statement execution                                                */
/* ------------------------------------------------------------------------- */

/**
 * @brief Check for canonical decimal text such as "1.5" or "-0.25".
 *
 * Accepts the JSON number grammar without an exponent, with a fraction that
 * does not end in '0'. Text that strtod() would also take ("0x1A", "1e3",
 * "inf", "nan", "1.50", " 1") is not canonical and stays a string.
 *
 * @param txt NUL-terminated cell text.
 * @return true when @p txt is a canonical decimal with a fraction.
 */
static bool socket_is_plain_decimal(const char *txt) {
    const char *p = txt;
    if (*p == '-') p++;
    if (*p == '0') {
        p++;
    } else if (*p >= '1' && *p <= '9') {
        while (*p >= '0' && *p <= '9') p++;
    } else {
        return false;
    }
    if (*p != '.') return false;
    p++;
    const char *frac = p;
    while (*p >= '0' && *p <= '9') p++;
    return p > frac && *p == '\0' && p[-1] != '0';
}

static cJSON *socket_b64_string(const unsigned char *data, int n);

/**
 * @brief Add one cell of the current row to the legacy JSON row object.
 *
 * REAL values and exactly representable canonical integers are emitted as
 * JSON numbers. Larger integers, non-canonical numeric text, and ASCII BLOBs
 * stay strings; other BLOBs are base64 strings, and NULL stays null.
 *
 * @param ctype sqlite3_column_type() read before any text conversion.
 */
static bool socket_add_legacy_cell(cJSON *row, sqlite3_stmt *stmt, int i, int ctype,
                                   bool *embedded_nul) {
    const char *colname = sqlite3_column_name(stmt, i);
    if (!colname) colname = "";

    if (ctype == SQLITE_BLOB) {
        const unsigned char *blob = (const unsigned char *)sqlite3_column_blob(stmt, i);
        int blob_len = sqlite3_column_bytes(stmt, i);
        if (blob_len < 0 || (!blob && blob_len > 0)) return false;
        bool ascii = true;
        for (int j = 0; j < blob_len; j++) {
            if (blob[j] == 0 || blob[j] >= 0x80) {
                ascii = false;
                break;
            }
        }
        if (ascii) {
            if (blob_len == 0) return cJSON_AddStringToObject(row, colname, "") != NULL;
            char *str = (char *)malloc((size_t)blob_len + 1);
            if (!str) return false;
            memcpy(str, blob, (size_t)blob_len);
            str[blob_len] = '\0';
            bool ok = cJSON_AddStringToObject(row, colname, str) != NULL;
            free(str);
            return ok;
        }
        cJSON *encoded = socket_b64_string(blob ? blob : (const unsigned char *)"", blob_len);
        if (!encoded) return false;
        if (cJSON_AddItemToObject(row, colname, encoded)) return true;
        cJSON_Delete(encoded);
        return false;
    }

    if (ctype == SQLITE_NULL) return cJSON_AddNullToObject(row, colname) != NULL;

    /* A REAL value is a number whatever its text looks like ("100.0"). */
    if (ctype == SQLITE_FLOAT) {
        double d = sqlite3_column_double(stmt, i);
        if (cwist_number_double_is_finite(d)) {
            char num[40];
            cwist_number_format_double(num, sizeof(num), d);
            return cJSON_AddRawToObject(row, colname, num) != NULL;
        }
        const char *ftxt = (const char *)sqlite3_column_text(stmt, i);
        if (!ftxt) return cJSON_AddNullToObject(row, colname) != NULL;
        int ftext_len = sqlite3_column_bytes(stmt, i);
        if (ftext_len > 0 && memchr(ftxt, '\0', (size_t)ftext_len)) {
            if (embedded_nul) *embedded_nul = true;
            return false;
        }
        return cJSON_AddStringToObject(row, colname, ftxt) != NULL;
    }

    const char *txt = (const char *)sqlite3_column_text(stmt, i);
    if (!txt) return cJSON_AddNullToObject(row, colname) != NULL;
    int text_len = sqlite3_column_bytes(stmt, i);
    if (text_len > 0 && memchr(txt, '\0', (size_t)text_len)) {
        if (embedded_nul) *embedded_nul = true;
        return false;
    }

    /* Attempt numeric conversion for cleaner JSON. */
    char *endptr = NULL;
    errno = 0;
    long long ll = strtoll(txt, &endptr, 10);
    char canon[32];
    if (endptr && *endptr == '\0' && errno == 0) {
        /* Emit the digits as raw JSON: cJSON prints numbers with 15
         * significant digits, which corrupted integers from ~1e15 up.
         * Only canonical integer text becomes a number; "007" or
         * " 12" is text that merely parses as one and stays a string. */
        snprintf(canon, sizeof(canon), "%lld", ll);
        if (strcmp(canon, txt) == 0) {
            if (ll >= -9007199254740991LL && ll <= 9007199254740991LL)
                return cJSON_AddRawToObject(row, colname, txt) != NULL;
            return cJSON_AddStringToObject(row, colname, txt) != NULL;
        }
        return cJSON_AddStringToObject(row, colname, txt) != NULL;
    }
    if (socket_is_plain_decimal(txt)) return cJSON_AddRawToObject(row, colname, txt) != NULL;
    return cJSON_AddStringToObject(row, colname, txt) != NULL;
}

/** @brief Base64 alphabet for BLOB cells in the typed payload. */
static const char socket_b64_table[] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

/**
 * @brief Base64-encode @p n bytes of @p data into a new cJSON string.
 * @return The string node, or NULL on allocation failure.
 */
static cJSON *socket_b64_string(const unsigned char *data, int n) {
    size_t out_cap = ((size_t)n / 3 + 1) * 4 + 1;
    char *out = (char *)malloc(out_cap);
    if (!out) return NULL;
    size_t o = 0;
    int i = 0;
    for (; i + 3 <= n; i += 3) {
        unsigned v = ((unsigned)data[i] << 16) | ((unsigned)data[i + 1] << 8) | data[i + 2];
        out[o++] = socket_b64_table[(v >> 18) & 63];
        out[o++] = socket_b64_table[(v >> 12) & 63];
        out[o++] = socket_b64_table[(v >> 6) & 63];
        out[o++] = socket_b64_table[v & 63];
    }
    int rem = n - i;
    if (rem == 1) {
        unsigned v = (unsigned)data[i] << 16;
        out[o++] = socket_b64_table[(v >> 18) & 63];
        out[o++] = socket_b64_table[(v >> 12) & 63];
        out[o++] = '=';
        out[o++] = '=';
    } else if (rem == 2) {
        unsigned v = ((unsigned)data[i] << 16) | ((unsigned)data[i + 1] << 8);
        out[o++] = socket_b64_table[(v >> 18) & 63];
        out[o++] = socket_b64_table[(v >> 12) & 63];
        out[o++] = socket_b64_table[(v >> 6) & 63];
        out[o++] = '=';
    }
    out[o] = '\0';
    cJSON *node = cJSON_CreateString(out);
    free(out);
    return node;
}

/**
 * @brief Build the typed cell object for one column of the current row.
 *
 * The cell is typed from the value's SQLite storage class
 * (sqlite3_column_type()), not its text: {"t":"int","v":"-5"} carries
 * the digits as a string so int64 values above 2^53 survive the JSON
 * payload exactly; "real" is a JSON number; "text" a JSON string;
 * "blob" a base64 string with its byte length in "n"; "null" has no
 * payload.  A TEXT value that only looks numeric keeps t=="text".
 */
static cJSON *socket_typed_cell(sqlite3_stmt *stmt, int i, int ctype, bool *embedded_nul) {
    cJSON *cell = cJSON_CreateObject();
    if (!cell) return NULL;

    /* Read the typed payload before any text conversion: sqlite3_column_text()
     * changes what sqlite3_column_type() reports for the same column. */
    bool ok = true;
    switch (ctype) {
        case SQLITE_INTEGER: {
            char digits[32];
            snprintf(digits, sizeof(digits), "%lld", (long long)sqlite3_column_int64(stmt, i));
            ok = cJSON_AddStringToObject(cell, "t", "int") &&
                 cJSON_AddStringToObject(cell, "v", digits);
            break;
        }
        case SQLITE_FLOAT: {
            double val = sqlite3_column_double(stmt, i);
            if (isfinite(val)) {
                ok = cJSON_AddStringToObject(cell, "t", "real") &&
                     cJSON_AddNumberToObject(cell, "v", val);
            } else {
                const char *repr = isnan(val) ? "NaN" : (val < 0 ? "-Inf" : "Inf");
                ok = cJSON_AddStringToObject(cell, "t", "real") &&
                     cJSON_AddStringToObject(cell, "v", repr);
            }
            break;
        }
        case SQLITE_BLOB: {
            const unsigned char *blob = (const unsigned char *)sqlite3_column_blob(stmt, i);
            int n = sqlite3_column_bytes(stmt, i);
            if (n < 0 || (!blob && n > 0)) {
                ok = false;
                break;
            }
            cJSON *encoded = socket_b64_string(blob ? blob : (const unsigned char *)"", n);
            ok = cJSON_AddStringToObject(cell, "t", "blob") && encoded;
            bool attached = false;
            if (ok) {
                attached = cJSON_AddItemToObject(cell, "v", encoded);
                ok = attached && cJSON_AddNumberToObject(cell, "n", (double)n);
            }
            if (!ok && !attached) cJSON_Delete(encoded);
            break;
        }
        case SQLITE_TEXT: {
            const char *text = (const char *)sqlite3_column_text(stmt, i);
            int text_len = sqlite3_column_bytes(stmt, i);
            if (text && text_len > 0 && memchr(text, '\0', (size_t)text_len)) {
                if (embedded_nul) *embedded_nul = true;
                ok = false;
                break;
            }
            ok = text && cJSON_AddStringToObject(cell, "t", "text") &&
                 cJSON_AddStringToObject(cell, "v", text);
            break;
        }
        case SQLITE_NULL:
        default: ok = cJSON_AddStringToObject(cell, "t", "null") != NULL; break;
    }
    if (!ok) {
        cJSON_Delete(cell);
        return NULL;
    }
    return cell;
}

/**
 * @brief Accumulator used by the statement loop to build both payloads.
 */
typedef struct {
    cJSON *rows;    /**< Legacy cJSON array of row objects (text-typed). */
    cJSON *columns; /**< Typed payload: column names of the row-producing statement. */
    cJSON *trows;   /**< Typed payload: array of row arrays, parallel to @p rows. */
} query_accumulator_t;

/**
 * @brief Run every statement in @p sql, collecting rows into @p acc.
 *
 * Iterates the text statement by statement (sqlite3_prepare_v2's tail
 * pointer), so multi-statement requests such as the MySQL-dialect
 * "INSERT ...; SELECT LAST_INSERT_ID() ..." behave like sqlite3_exec
 * did: rows from all statements merge into one legacy array.  Typed rows
 * and column names come from the last statement that produces columns.
 *
 * @return SQLITE_OK on success, otherwise the failing statement's code
 *         with @p errmsg set to a heap copy of sqlite3_errmsg().
 */
static int socket_exec_all(sqlite3 *db, const char *sql, query_accumulator_t *acc, char **errmsg) {
    const char *tail = sql;
    const char *custom_errmsg = NULL;
    int rc = SQLITE_OK;

    while (tail && *tail) {
        sqlite3_stmt *stmt = NULL;
        rc = sqlite3_prepare_v2(db, tail, -1, &stmt, &tail);
        if (rc != SQLITE_OK) break;
        if (!stmt) continue; /* comment or whitespace between statements */

        int ncols = sqlite3_column_count(stmt);
        if (ncols > 0 && acc->columns) {
            /* Keep the typed rows and columns from the same statement. */
            cJSON *columns = cJSON_CreateArray();
            cJSON *trows = cJSON_CreateArray();
            if (!columns || !trows) {
                cJSON_Delete(columns);
                cJSON_Delete(trows);
                rc = SQLITE_NOMEM;
                custom_errmsg = "out of memory while serializing query result";
            } else {
                cJSON_Delete(acc->columns);
                cJSON_Delete(acc->trows);
                acc->columns = columns;
                acc->trows = trows;
                for (int i = 0; i < ncols; i++) {
                    const char *name = sqlite3_column_name(stmt, i);
                    cJSON *column = cJSON_CreateString(name ? name : "");
                    if (!column || !cJSON_AddItemToArray(acc->columns, column)) {
                        cJSON_Delete(column);
                        rc = SQLITE_NOMEM;
                        custom_errmsg = "out of memory while serializing query result";
                        break;
                    }
                }
            }
        }
        if (rc != SQLITE_OK) {
            sqlite3_finalize(stmt);
            break;
        }

        while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
            cJSON *row = cJSON_CreateObject();
            cJSON *trow = cJSON_CreateArray();
            if (!row || !trow) {
                cJSON_Delete(row);
                cJSON_Delete(trow);
                rc = SQLITE_NOMEM;
                custom_errmsg = "out of memory while serializing query result";
                break;
            }
            bool row_ok = true;
            bool embedded_nul = false;
            for (int i = 0; i < ncols; i++) {
                int ctype = sqlite3_column_type(stmt, i);
                cJSON *cell = socket_typed_cell(stmt, i, ctype, &embedded_nul);
                if (!cell) {
                    row_ok = false;
                    break;
                }
                if (!cJSON_AddItemToArray(trow, cell)) {
                    cJSON_Delete(cell);
                    row_ok = false;
                    break;
                }
                if (!socket_add_legacy_cell(row, stmt, i, ctype, &embedded_nul)) {
                    row_ok = false;
                    break;
                }
            }
            if (row_ok) {
                if (cJSON_AddItemToArray(acc->trows, trow))
                    trow = NULL;
                else
                    row_ok = false;
            }
            if (row_ok) {
                if (cJSON_AddItemToArray(acc->rows, row))
                    row = NULL;
                else
                    row_ok = false;
            }
            if (!row_ok) {
                cJSON_Delete(row);
                cJSON_Delete(trow);
                if (embedded_nul) {
                    rc = SQLITE_ERROR;
                    custom_errmsg = "text column contains embedded NUL byte";
                } else {
                    rc = SQLITE_NOMEM;
                    custom_errmsg = "out of memory while serializing query result";
                }
                break;
            }
        }

        int frc = sqlite3_finalize(stmt);
        if (rc == SQLITE_DONE && frc != SQLITE_OK) rc = frc;
        if (rc != SQLITE_DONE) break;
        rc = SQLITE_OK;
    }

    if (rc != SQLITE_OK && errmsg) {
        const char *msg = custom_errmsg ? custom_errmsg : sqlite3_errmsg(db);
        *errmsg = cwist_strdup(msg ? msg : "unknown sqlite error");
    }
    return rc;
}

/* ------------------------------------------------------------------------- */
/* Worker main loop                                                          */
/* ------------------------------------------------------------------------- */

/**
 * @brief Background thread that owns the SQLite connection.
 *
 * Reads framed SQL requests from the socket, executes them, and writes
 * framed JSON responses back.
 */
static void *cwist_orm_socket_worker(void *arg) {
    cwist_orm_worker_ctx_t *ctx = (cwist_orm_worker_ctx_t *)arg;
    if (!ctx) return NULL;

    sqlite3 *db = NULL;
    int rc = sqlite3_open(ctx->db_path, &db);
    if (rc != SQLITE_OK) {
        fprintf(stderr, "[ORM-SOCKET] sqlite3_open failed: %s\n", sqlite3_errmsg(db));
        sqlite3_close(db);
        close(ctx->fd);
        free_worker_ctx(ctx);
        return NULL;
    }

    sqlite3_busy_timeout(db, 5000);

    /* Speed up concurrent access semantics for single-writer scenarios. */
    sqlite3_exec(db, "PRAGMA journal_mode=WAL;", NULL, NULL, NULL);

    for (;;) {
        /* ---- read request length (4 bytes, big-endian) ---- */
        uint32_t net_len = 0;
        if (recv_all(ctx->fd, &net_len, sizeof(net_len)) != 0) break;
        uint32_t sql_len = ntohl(net_len);
        if (sql_len == 0 || sql_len > 16 * 1024 * 1024) break; /* sanity */

        /* ---- read SQL text ---- */
        char *sql = (char *)cwist_alloc(sql_len + 1);
        if (!sql) break;
        if (recv_all(ctx->fd, sql, sql_len) != 0) {
            cwist_free(sql);
            break;
        }
        sql[sql_len] = '\0';

        /* ---- execute ----
         * sql comes from the in-process peer, not from an external client;
         * see the trust boundary note at the top of this file. */
        query_accumulator_t acc;
        acc.rows = cJSON_CreateArray();
        acc.columns = cJSON_CreateArray();
        acc.trows = cJSON_CreateArray();
        /* socket_exec_all() allocates this with cwist_strdup, so release it with cwist_free(). */
        char *errmsg = NULL;

        if (!acc.rows || !acc.columns || !acc.trows) {
            rc = SQLITE_NOMEM;
        } else {
            rc = socket_exec_all(db, sql, &acc, &errmsg);
        }
        cwist_free(sql);

        /* ---- build response payload ---- */
        cJSON *resp = cJSON_CreateObject();
        if (!resp) {
            cJSON_Delete(acc.rows);
            cJSON_Delete(acc.columns);
            cJSON_Delete(acc.trows);
            cwist_free(errmsg);
            break;
        }

        bool metadata_ok = cJSON_AddNumberToObject(resp, "status", (double)rc) != NULL;
        if (errmsg) {
            metadata_ok = metadata_ok && cJSON_AddStringToObject(resp, "error", errmsg) != NULL;
        } else {
            metadata_ok = metadata_ok && cJSON_AddNullToObject(resp, "error") != NULL;
        }
        cwist_free(errmsg);
        if (!metadata_ok) {
            cJSON_Delete(resp);
            cJSON_Delete(acc.rows);
            cJSON_Delete(acc.columns);
            cJSON_Delete(acc.trows);
            break;
        }
        if (cJSON_AddItemToObject(resp, "rows", acc.rows)) acc.rows = NULL;
        cJSON *typed = cJSON_AddObjectToObject(resp, "typed");
        if (typed) {
            if (cJSON_AddItemToObject(typed, "columns", acc.columns)) acc.columns = NULL;
            if (cJSON_AddItemToObject(typed, "rows", acc.trows)) acc.trows = NULL;
        }
        if (!typed || acc.rows || acc.columns || acc.trows) {
            cJSON_Delete(resp);
            cJSON_Delete(acc.rows);
            cJSON_Delete(acc.columns);
            cJSON_Delete(acc.trows);
            break;
        }

        char *payload = cJSON_PrintUnformatted(resp);
        cJSON_Delete(resp);
        if (!payload) break;

        size_t payload_sz = strlen(payload);
        if (payload_sz > UINT32_MAX - 1) {
            cJSON_free(payload);
            break;
        }
        uint32_t payload_len = (uint32_t)payload_sz;

        /* ---- send framed response ---- */
        uint32_t net_payload = htonl(payload_len);
        if (send_all(ctx->fd, &net_payload, sizeof(net_payload)) != 0) {
            cJSON_free(payload);
            break;
        }
        if (send_all(ctx->fd, payload, payload_len) != 0) {
            cJSON_free(payload);
            break;
        }
        cJSON_free(payload);
    }

    sqlite3_close(db);
    close(ctx->fd);
    free_worker_ctx(ctx);
    return NULL;
}

/* ------------------------------------------------------------------------- */
/* Public API                                                                */
/* ------------------------------------------------------------------------- */

#ifndef SOCK_CLOEXEC
#define SOCK_CLOEXEC 0
#endif

static void set_cloexec(int fd) {
    if (fd >= 0) {
        int flags = fcntl(fd, F_GETFD);
        if (flags != -1) {
            fcntl(fd, F_SETFD, flags | FD_CLOEXEC);
        }
    }
}

int cwist_orm_socketpair_cloexec(int domain, int type, int protocol, int sv[2]) {
    int res = -1;
#if defined(SOCK_CLOEXEC) && SOCK_CLOEXEC != 0
    res = socketpair(domain, type | SOCK_CLOEXEC, protocol, sv);
#endif
    if (res != 0) {
        res = socketpair(domain, type & ~SOCK_CLOEXEC, protocol, sv);
        if (res == 0) {
            set_cloexec(sv[0]);
            set_cloexec(sv[1]);
        }
    } else {
        set_cloexec(sv[0]);
        set_cloexec(sv[1]);
    }
#ifdef SO_NOSIGPIPE
    if (res == 0) {
        int one = 1;
        setsockopt(sv[0], SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
        setsockopt(sv[1], SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
    }
#endif
    return res;
}

int cwist_db_transfer_sqlite_to_socket(const char *db_path) {
    if (!db_path) {
        errno = EINVAL;
        return -1;
    }

    int sv[2];
    /* SOCK_CLOEXEC is not available on every BSD-family system (macOS lacks
     * it); the helper falls back to fcntl(FD_CLOEXEC) there. */
    if (cwist_orm_socketpair_cloexec(AF_UNIX, SOCK_STREAM, 0, sv) != 0) {
        return -1;
    }

    cwist_orm_worker_ctx_t *ctx = (cwist_orm_worker_ctx_t *)calloc(1, sizeof(*ctx));
    if (!ctx) {
        close(sv[0]);
        close(sv[1]);
        return -1;
    }

    ctx->fd = sv[1];
    ctx->db_path = strdup(db_path);
    if (!ctx->db_path) {
        free(ctx);
        close(sv[0]);
        close(sv[1]);
        return -1;
    }

    pthread_t tid;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);

    int rc = pthread_create(&tid, &attr, cwist_orm_socket_worker, ctx);
    pthread_attr_destroy(&attr);

    if (rc != 0) {
        free_worker_ctx(ctx);
        close(sv[0]);
        close(sv[1]);
        errno = rc;
        return -1;
    }

    return sv[0]; /* caller owns this end */
}
