/**
 * @file mysql.c
 * @brief MySQL and MariaDB client integration.
 */

#include <cwist/core/db/mysql.h>
#include <cwist/core/mem/alloc.h>
#include <cwist/core/mem/gc.h>
#include <openssl/crypto.h>
#include <ctype.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <sys/types.h>
#include <unistd.h>

#if defined(CWIST_HAS_MYSQL)
#if defined(__has_include)
#if __has_include(<mysql/mysql.h>)
#define CWIST_INTERNAL_MYSQL 1
#include <mysql/mysql.h>
#elif __has_include(<mysql.h>)
#define CWIST_INTERNAL_MYSQL 1
#include <mysql.h>
#elif __has_include(<mariadb/mysql.h>)
#define CWIST_INTERNAL_MYSQL 1
#include <mariadb/mysql.h>
#endif
#else
#define CWIST_INTERNAL_MYSQL 1
#include <mysql/mysql.h>
#endif
#endif

#if defined(CWIST_INTERNAL_MYSQL)

#include <arpa/inet.h>

#define CWIST_MYSQL_MAX_FIELDS 4096U
#define CWIST_MYSQL_MAX_ROWS 100000U
#define CWIST_MYSQL_MAX_CELL_BYTES (16U * 1024U * 1024U)

typedef __typeof__(*((MYSQL_BIND *)0)->is_null) cwist_mysql_bool_t;

typedef enum {
    CWIST_MYSQL_SSL_UNSET = 0,
    CWIST_MYSQL_SSL_DISABLED = 1,
    CWIST_MYSQL_SSL_PREFERRED = 2,
    CWIST_MYSQL_SSL_REQUIRED = 3,
} cwist_mysql_ssl_mode_t;

struct cwist_mysql {
    MYSQL *conn;
    char last_error[512];
    size_t pool_slot;
    bool in_tx;
};

struct cwist_mysql_pool {
    char *conninfo;
    size_t size;
    size_t idle_head;
    size_t idle_count;
    size_t in_use;
    cwist_mysql_t **conns;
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

static pthread_once_t g_mysql_lib_once = PTHREAD_ONCE_INIT;
static int g_mysql_lib_init_rc = 0;

static void mysql_lib_init_once(void) {
    g_mysql_lib_init_rc = mysql_library_init(0, NULL, NULL);
}

static bool mysql_ensure_library_init(void) {
    pthread_once(&g_mysql_lib_once, mysql_lib_init_once);
    return g_mysql_lib_init_rc == 0;
}

static void mysql_set_last_error(cwist_mysql_t *mysql, const char *msg) {
    if (!mysql) return;
    if (msg) {
        snprintf(mysql->last_error, sizeof(mysql->last_error), "%s", msg);
    } else {
        mysql->last_error[0] = '\0';
    }
}

static bool mysql_parse_kv_field(const char *conninfo, const char *key, char *out, size_t out_cap,
                                 bool *present) {
    size_t key_len = strlen(key);
    *present = false;
    const char *p = conninfo;
    while (*p) {
        while (*p == ' ' || *p == ';' || *p == '&') p++;
        const char *key_start = p;
        while (*p && *p != ' ' && *p != '=' && *p != ';' && *p != '&') p++;
        const char *key_end = p;
        while (*p == ' ') p++;
        if (*p != '=') {
            while (*p && *p != ' ' && *p != ';' && *p != '&') p++;
            continue;
        }
        p++;
        while (*p == ' ') p++;
        char quote = (*p == '\'' || *p == '"') ? *p++ : 0;
        const char *value_start = p;
        while (*p && (quote ? *p != quote : (*p != ' ' && *p != ';' && *p != '&'))) p++;
        size_t value_len = (size_t)(p - value_start);
        if (quote) {
            if (*p != quote) return false;
            p++;
        }
        if (*p && *p != ' ' && *p != ';' && *p != '&') return false;
        if ((size_t)(key_end - key_start) == key_len && strncmp(key_start, key, key_len) == 0) {
            if (value_len >= out_cap) return false;
            memcpy(out, value_start, value_len);
            out[value_len] = '\0';
            *present = true;
            return true;
        }
        if (quote && *p == quote) p++;
        while (*p && *p != ' ' && *p != ';' && *p != '&') p++;
    }
    return true;
}

static bool mysql_is_known_kv_key(const char *key, size_t len) {
    static const char *const known[] = {
        "host", "user", "password", "pass", "dbname", "database",
        "port", "connect_timeout", "read_timeout", "write_timeout",
        "ssl_mode", "charset", "socket",
    };
    for (size_t i = 0; i < sizeof(known) / sizeof(known[0]); i++) {
        if (strlen(known[i]) == len && strncmp(known[i], key, len) == 0) return true;
    }
    return false;
}

static bool mysql_streq_ci(const char *a, const char *b) {
    while (*a && *b) {
        if (tolower((unsigned char)*a) != tolower((unsigned char)*b)) return false;
        a++;
        b++;
    }
    return *a == '\0' && *b == '\0';
}

static bool mysql_addr_is_loopback(const char *host) {
    struct in_addr v4;
    if (inet_pton(AF_INET, host, &v4) == 1) {
        return (ntohl(v4.s_addr) >> 24) == 127U;
    }
    struct in6_addr v6;
    if (inet_pton(AF_INET6, host, &v6) == 1) {
        return IN6_IS_ADDR_LOOPBACK(&v6) != 0;
    }
    return false;
}

static bool mysql_is_local_target(const char *host, const char *unix_socket) {
    if (unix_socket && unix_socket[0] != '\0') return true;
    if (!host || host[0] == '\0') return true;
    if (mysql_streq_ci(host, "localhost")) return true;
    return mysql_addr_is_loopback(host);
}

static bool mysql_parse_ssl_mode(const char *val, cwist_mysql_ssl_mode_t *out_mode) {
    if (!val || val[0] == '\0') return false;
    if (mysql_streq_ci(val, "DISABLED")) {
        *out_mode = CWIST_MYSQL_SSL_DISABLED;
        return true;
    }
    if (mysql_streq_ci(val, "PREFERRED")) {
        *out_mode = CWIST_MYSQL_SSL_PREFERRED;
        return true;
    }
    if (mysql_streq_ci(val, "REQUIRED")) {
        *out_mode = CWIST_MYSQL_SSL_REQUIRED;
        return true;
    }
    return false;
}

static bool mysql_validate_charset(const char *charset) {
    if (!charset || charset[0] == '\0') return false;
    for (const char *p = charset; *p; p++) {
        unsigned char c = (unsigned char)*p;
        if (!isalnum(c) && c != '_' && c != '-') return false;
    }
    return true;
}

static bool mysql_validate_kv_keys(const char *conninfo) {
    const char *p = conninfo;
    while (*p) {
        while (*p == ' ' || *p == ';' || *p == '&') p++;
        if (!*p) break;
        const char *key_start = p;
        while (*p && *p != ' ' && *p != '=' && *p != ';' && *p != '&') p++;
        const char *key_end = p;
        while (*p == ' ') p++;
        if (*p != '=') return false;
        size_t key_len = (size_t)(key_end - key_start);
        if (key_len == 0 || !mysql_is_known_kv_key(key_start, key_len)) return false;
        p++;
        while (*p == ' ') p++;
        char quote = (*p == '\'' || *p == '"') ? *p++ : 0;
        while (*p && (quote ? *p != quote : (*p != ' ' && *p != ';' && *p != '&'))) p++;
        if (quote) {
            if (*p != quote) return false;
            p++;
        }
        if (*p && *p != ' ' && *p != ';' && *p != '&') return false;
    }
    return true;
}

static int mysql_hex_digit(unsigned char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static bool mysql_uri_component(char *out, size_t out_cap, const char *start, size_t len) {
    size_t out_len = 0;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)start[i];
        if (c == '%') {
            if (i + 2 >= len) return false;
            int hi = mysql_hex_digit((unsigned char)start[i + 1]);
            int lo = mysql_hex_digit((unsigned char)start[i + 2]);
            if (hi < 0 || lo < 0 || (hi == 0 && lo == 0)) return false;
            c = (unsigned char)((hi << 4) | lo);
            i += 2;
        }
        if (out_len + 1 >= out_cap) return false;
        out[out_len++] = (char)c;
    }
    out[out_len] = '\0';
    return true;
}

static bool mysql_parse_uint(const char *start, size_t len, unsigned int max, unsigned int *out) {
    if (len == 0) return false;
    unsigned int value = 0;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)start[i];
        if (c < '0' || c > '9') return false;
        unsigned int digit = c - '0';
        if (value > (max - digit) / 10) return false;
        value = value * 10 + digit;
    }
    if (value == 0 || value > max) return false;
    *out = value;
    return true;
}

static bool mysql_parse_uri_query(const char *query, cwist_mysql_ssl_mode_t *ssl_mode,
                                  char *charset, size_t charset_cap,
                                  char *unix_socket, size_t unix_socket_cap,
                                  unsigned int *connect_timeout, unsigned int *read_timeout,
                                  unsigned int *write_timeout) {
    const char *p = query;
    while (*p) {
        const char *amp = strchr(p, '&');
        size_t seg_len = amp ? (size_t)(amp - p) : strlen(p);
        if (seg_len == 0) return false;
        const char *eq = memchr(p, '=', seg_len);
        if (!eq || eq == p) return false;
        size_t key_len = (size_t)(eq - p);
        const char *val_start = eq + 1;
        size_t val_len = seg_len - key_len - 1;
        char decoded[256];
        if (!mysql_uri_component(decoded, sizeof(decoded), val_start, val_len)) return false;

        if (key_len == 8 && strncmp(p, "ssl_mode", 8) == 0) {
            if (!mysql_parse_ssl_mode(decoded, ssl_mode)) return false;
        } else if (key_len == 7 && strncmp(p, "charset", 7) == 0) {
            if (!mysql_validate_charset(decoded) || strlen(decoded) >= charset_cap) return false;
            snprintf(charset, charset_cap, "%s", decoded);
        } else if (key_len == 6 && strncmp(p, "socket", 6) == 0) {
            if (decoded[0] == '\0' || strlen(decoded) >= unix_socket_cap) return false;
            snprintf(unix_socket, unix_socket_cap, "%s", decoded);
        } else if (key_len == 15 && strncmp(p, "connect_timeout", 15) == 0) {
            if (!mysql_parse_uint(decoded, strlen(decoded), 86400, connect_timeout)) return false;
        } else if (key_len == 12 && strncmp(p, "read_timeout", 12) == 0) {
            if (!mysql_parse_uint(decoded, strlen(decoded), 86400, read_timeout)) return false;
        } else if (key_len == 13 && strncmp(p, "write_timeout", 13) == 0) {
            if (!mysql_parse_uint(decoded, strlen(decoded), 86400, write_timeout)) return false;
        } else {
            return false;
        }

        if (!amp) break;
        p = amp + 1;
        if (*p == '\0') return false;
    }
    return true;
}

cwist_mysql_t *cwist_mysql_connect(const char *conninfo) {
    if (!conninfo || conninfo[0] == '\0') return NULL;
    if (!mysql_ensure_library_init()) return NULL;

    cwist_mysql_t *mysql = (cwist_mysql_t *)cwist_alloc(sizeof(*mysql));
    if (!mysql) return NULL;
    memset(mysql, 0, sizeof(*mysql));

    mysql->conn = mysql_init(NULL);
    if (!mysql->conn) {
        cwist_free(mysql);
        return NULL;
    }

    char host[256] = "127.0.0.1";
    char user[128] = "root";
    char password[128] = "";
    char dbname[128] = "";
    char charset[64] = "";
    char unix_socket[256] = "";
    cwist_mysql_ssl_mode_t ssl_mode = CWIST_MYSQL_SSL_UNSET;
    unsigned int port = 3306;
    unsigned int connect_timeout = 5;
    unsigned int read_timeout = 30;
    unsigned int write_timeout = 30;
    bool host_present = false;
    bool present;

    if (strncmp(conninfo, "mysql://", 8) == 0 || strncmp(conninfo, "mariadb://", 10) == 0) {
        const char *p = strstr(conninfo, "://") + 3;
        const char *authority_end = p + strcspn(p, "/?");
        const char *slash = *authority_end == '/' ? authority_end : NULL;
        const char *at = memchr(p, '@', (size_t)(authority_end - p));
        if (at) {
            const char *colon = memchr(p, ':', (size_t)(at - p));
            if (colon) {
                if (!mysql_uri_component(user, sizeof(user), p, (size_t)(colon - p)) ||
                    !mysql_uri_component(password, sizeof(password), colon + 1,
                                         (size_t)(at - colon - 1)))
                    goto invalid;
            } else if (!mysql_uri_component(user, sizeof(user), p, (size_t)(at - p))) {
                goto invalid;
            }
            p = at + 1;
        }

        if (p < authority_end && *p == '[') {
            const char *close = memchr(p + 1, ']', (size_t)(authority_end - p - 1));
            if (!close || !mysql_uri_component(host, sizeof(host), p + 1, (size_t)(close - p - 1)))
                goto invalid;
            host_present = host[0] != '\0';
            if (close + 1 < authority_end) {
                if (close[1] != ':' ||
                    !mysql_parse_uint(close + 2, (size_t)(authority_end - close - 2), 65535, &port))
                    goto invalid;
            }
        } else {
            const char *colon = memchr(p, ':', (size_t)(authority_end - p));
            const char *host_end = colon ? colon : authority_end;
            if (colon &&
                (memchr(colon + 1, ':', (size_t)(authority_end - colon - 1)) ||
                 !mysql_parse_uint(colon + 1, (size_t)(authority_end - colon - 1), 65535, &port)))
                goto invalid;
            if (!mysql_uri_component(host, sizeof(host), p, (size_t)(host_end - p))) goto invalid;
            host_present = host[0] != '\0';
        }
        const char *query = NULL;
        if (slash && slash[1]) {
            const char *db_end = strchr(slash + 1, '?');
            size_t db_len = db_end ? (size_t)(db_end - slash - 1) : strlen(slash + 1);
            if (!mysql_uri_component(dbname, sizeof(dbname), slash + 1, db_len)) goto invalid;
            if (db_end) query = db_end + 1;
        } else if (*authority_end == '?') {
            query = authority_end + 1;
        }
        if (query && *query != '\0') {
            if (!mysql_parse_uri_query(query, &ssl_mode, charset, sizeof(charset),
                                       unix_socket, sizeof(unix_socket),
                                       &connect_timeout, &read_timeout, &write_timeout)) {
                mysql_set_last_error(mysql, "unsupported MySQL URI query parameter");
                goto invalid;
            }
        }
    } else {
        if (!mysql_validate_kv_keys(conninfo)) {
            mysql_set_last_error(mysql, "unsupported MySQL connection option");
            goto invalid;
        }
        if (!mysql_parse_kv_field(conninfo, "host", host, sizeof(host), &host_present) ||
            !mysql_parse_kv_field(conninfo, "user", user, sizeof(user), &present) ||
            !mysql_parse_kv_field(conninfo, "password", password, sizeof(password), &present))
            goto invalid;
        if (password[0] == '\0' &&
            !mysql_parse_kv_field(conninfo, "pass", password, sizeof(password), &present))
            goto invalid;
        if (!mysql_parse_kv_field(conninfo, "dbname", dbname, sizeof(dbname), &present))
            goto invalid;
        if (dbname[0] == '\0' &&
            !mysql_parse_kv_field(conninfo, "database", dbname, sizeof(dbname), &present))
            goto invalid;
        char number[16] = "";
        if (!mysql_parse_kv_field(conninfo, "port", number, sizeof(number), &present)) goto invalid;
        if (present && !mysql_parse_uint(number, strlen(number), 65535, &port)) goto invalid;
        if (!mysql_parse_kv_field(conninfo, "connect_timeout", number, sizeof(number), &present))
            goto invalid;
        if (present && !mysql_parse_uint(number, strlen(number), 86400, &connect_timeout))
            goto invalid;
        if (!mysql_parse_kv_field(conninfo, "read_timeout", number, sizeof(number), &present))
            goto invalid;
        if (present && !mysql_parse_uint(number, strlen(number), 86400, &read_timeout))
            goto invalid;
        if (!mysql_parse_kv_field(conninfo, "write_timeout", number, sizeof(number), &present))
            goto invalid;
        if (present && !mysql_parse_uint(number, strlen(number), 86400, &write_timeout))
            goto invalid;
        char ssl_buf[32] = "";
        if (!mysql_parse_kv_field(conninfo, "ssl_mode", ssl_buf, sizeof(ssl_buf), &present))
            goto invalid;
        if (present && !mysql_parse_ssl_mode(ssl_buf, &ssl_mode)) goto invalid;
        if (!mysql_parse_kv_field(conninfo, "charset", charset, sizeof(charset), &present))
            goto invalid;
        if (present && !mysql_validate_charset(charset)) goto invalid;
        if (!mysql_parse_kv_field(conninfo, "socket", unix_socket, sizeof(unix_socket), &present))
            goto invalid;
        if (present && unix_socket[0] == '\0') goto invalid;
    }

    if (mysql_options(mysql->conn, MYSQL_OPT_CONNECT_TIMEOUT, &connect_timeout) != 0 ||
        mysql_options(mysql->conn, MYSQL_OPT_READ_TIMEOUT, &read_timeout) != 0 ||
        mysql_options(mysql->conn, MYSQL_OPT_WRITE_TIMEOUT, &write_timeout) != 0)
        goto invalid;

    if (charset[0] != '\0') {
        if (mysql_options(mysql->conn, MYSQL_SET_CHARSET_NAME, charset) != 0) goto invalid;
    }

    if (unix_socket[0] != '\0') {
        unsigned int proto = MYSQL_PROTOCOL_SOCKET;
        if (mysql_options(mysql->conn, MYSQL_OPT_PROTOCOL, &proto) != 0) goto invalid;
        if (!host_present) host[0] = '\0';
    }

    unsigned int local_infile = 0;
    if (mysql_options(mysql->conn, MYSQL_OPT_LOCAL_INFILE, &local_infile) != 0) goto invalid;

    if (ssl_mode == CWIST_MYSQL_SSL_UNSET && !mysql_is_local_target(host, unix_socket)) {
        /* Require verified TLS by default for non-local TCP connections (#2182). */
        ssl_mode = CWIST_MYSQL_SSL_REQUIRED;
    }

    if (ssl_mode != CWIST_MYSQL_SSL_UNSET) {
#if defined(LIBMARIADB) || defined(MARIADB_BASE_VERSION)
        cwist_mysql_bool_t enforce = (ssl_mode == CWIST_MYSQL_SSL_REQUIRED) ? 1 : 0;
        if (mysql_options(mysql->conn, MYSQL_OPT_SSL_ENFORCE, &enforce) != 0) goto invalid;
        if (ssl_mode == CWIST_MYSQL_SSL_REQUIRED) {
            cwist_mysql_bool_t verify = 1;
            if (mysql_options(mysql->conn, MYSQL_OPT_SSL_VERIFY_SERVER_CERT, &verify) != 0)
                goto invalid;
        } else if (ssl_mode == CWIST_MYSQL_SSL_DISABLED) {
            cwist_mysql_bool_t verify = 0;
            (void)mysql_options(mysql->conn, MYSQL_OPT_SSL_VERIFY_SERVER_CERT, &verify);
        }
#elif defined(MYSQL_VERSION_ID) && MYSQL_VERSION_ID >= 50711
        unsigned int mode = SSL_MODE_PREFERRED;
        if (ssl_mode == CWIST_MYSQL_SSL_DISABLED) {
            mode = SSL_MODE_DISABLED;
        } else if (ssl_mode == CWIST_MYSQL_SSL_REQUIRED) {
            /* Map REQUIRED to full CA and hostname verification (#2180). */
            mode = SSL_MODE_VERIFY_IDENTITY;
        }
        if (mysql_options(mysql->conn, MYSQL_OPT_SSL_MODE, &mode) != 0) goto invalid;
#else
        /* Fail closed when client headers cannot enforce TLS (#1895). */
        if (ssl_mode == CWIST_MYSQL_SSL_REQUIRED) {
            mysql_set_last_error(mysql,
                                 "ssl_mode=REQUIRED is not supported by this MySQL client library");
            goto invalid;
        }
#endif
    }

    if (!mysql_real_connect(mysql->conn, host[0] ? host : NULL, user[0] ? user : NULL,
                            password[0] ? password : NULL, dbname[0] ? dbname : NULL, port,
                            unix_socket[0] ? unix_socket : NULL, 0)) {
        mysql_set_last_error(mysql, mysql_error(mysql->conn));
        goto invalid;
    }

    if (ssl_mode == CWIST_MYSQL_SSL_REQUIRED && !mysql_get_ssl_cipher(mysql->conn)) {
        mysql_set_last_error(mysql, "ssl_mode=REQUIRED but connection is not encrypted");
        goto invalid;
    }
    if (ssl_mode == CWIST_MYSQL_SSL_DISABLED && mysql_get_ssl_cipher(mysql->conn) != NULL) {
        mysql_set_last_error(mysql, "ssl_mode=DISABLED but TLS was negotiated");
        goto invalid;
    }

    OPENSSL_cleanse(password, sizeof(password));
    mysql_set_last_error(mysql, NULL);
    if (cwist_full_gc_enabled()) cwist_gc_scope_disown(mysql);
    return mysql;

invalid:
    OPENSSL_cleanse(password, sizeof(password));
    mysql_close(mysql->conn);
    cwist_free(mysql);
    return NULL;
}

void cwist_mysql_disconnect(cwist_mysql_t *mysql) {
    if (!mysql) return;
    if (mysql->conn) {
        mysql_close(mysql->conn);
        mysql->conn = NULL;
    }
    cwist_free(mysql);
}

bool cwist_mysql_is_connected(cwist_mysql_t *mysql) {
    if (!mysql || !mysql->conn) return false;
    return mysql_ping(mysql->conn) == 0;
}

cwist_error_t cwist_mysql_exec(cwist_mysql_t *mysql, const char *sql) {
    cwist_error_t err = make_error(CWIST_ERR_INT16);
    if (!mysql || !mysql->conn || !sql) {
        err.error.err_i16 = CWIST_ERROR_INVALID_PARAM;
        return err;
    }

    if (mysql_query(mysql->conn, sql) != 0) {
        mysql_set_last_error(mysql, mysql_error(mysql->conn));
        err.error.err_i16 = CWIST_ERROR_PROTOCOL;
        return err;
    }

    MYSQL_RES *res = mysql_store_result(mysql->conn);
    if (res) {
        mysql_free_result(res);
    } else if (mysql_field_count(mysql->conn) != 0 && mysql_errno(mysql->conn) != 0) {
        mysql_set_last_error(mysql, mysql_error(mysql->conn));
        err.error.err_i16 = CWIST_ERROR_IO;
        return err;
    }

    mysql_set_last_error(mysql, NULL);
    err.error.err_i16 = CWIST_SUCCESS;
    return err;
}

cwist_error_t cwist_mysql_exec_params(cwist_mysql_t *mysql, const char *sql, int n_params,
                                      const char *const *param_values, cJSON **out_rows) {
    cwist_error_t err = make_error(CWIST_ERR_INT16);
    MYSQL_STMT *stmt = NULL;
    MYSQL_RES *meta = NULL;
    MYSQL_BIND *param_binds = NULL;
    MYSQL_BIND *result_binds = NULL;
    char **buffers = NULL;
    size_t *capacities = NULL;
    unsigned long *lengths = NULL;
    cwist_mysql_bool_t *is_null = NULL;
    cJSON *rows = NULL;
    cJSON *row = NULL;
    unsigned int num_fields = 0;

    if (out_rows) *out_rows = NULL;
    if (!mysql || !mysql->conn || !sql || n_params < 0 || (n_params > 0 && !param_values)) {
        if (mysql) mysql_set_last_error(mysql, "invalid parameter");
        err.error.err_i16 = CWIST_ERROR_INVALID_PARAM;
        return err;
    }

    stmt = mysql_stmt_init(mysql->conn);
    if (!stmt) {
        mysql_set_last_error(mysql, mysql_error(mysql->conn));
        err.error.err_i16 = CWIST_ERROR_NOMEM;
        return err;
    }

    if (mysql_stmt_prepare(stmt, sql, (unsigned long)strlen(sql)) != 0) goto driver_error;

    unsigned long expected_params = mysql_stmt_param_count(stmt);
    if (expected_params != (unsigned long)n_params) {
        char msg[128];
        snprintf(msg, sizeof(msg), "parameter count mismatch: expected %lu, got %d",
                 expected_params, n_params);
        mysql_set_last_error(mysql, msg);
        err.error.err_i16 = CWIST_ERROR_INVALID_PARAM;
        goto cleanup;
    }

    if (n_params > 0) {
        param_binds = (MYSQL_BIND *)cwist_alloc_array((size_t)n_params, sizeof(MYSQL_BIND));
        if (!param_binds) goto oom;
        memset(param_binds, 0, sizeof(MYSQL_BIND) * (size_t)n_params);
        for (int i = 0; i < n_params; i++) {
            if (!param_values[i]) {
                param_binds[i].buffer_type = MYSQL_TYPE_NULL;
            } else {
                param_binds[i].buffer_type = MYSQL_TYPE_STRING;
                param_binds[i].buffer = (void *)param_values[i];
                param_binds[i].buffer_length = (unsigned long)strlen(param_values[i]);
            }
        }
        if (mysql_stmt_bind_param(stmt, param_binds) != 0) goto driver_error;
    }

    if (mysql_stmt_execute(stmt) != 0) goto driver_error;

    if (out_rows) {
        meta = mysql_stmt_result_metadata(stmt);
        if (!meta && mysql_stmt_field_count(stmt) != 0) goto driver_error;
        if (meta) {
            num_fields = mysql_num_fields(meta);
            if (num_fields > CWIST_MYSQL_MAX_FIELDS) {
                num_fields = 0;
                mysql_set_last_error(mysql, "result exceeds maximum field count");
                err.error.err_i16 = CWIST_ERROR_PROTOCOL;
                goto cleanup;
            }
            MYSQL_FIELD *fields = mysql_fetch_fields(meta);
            rows = cJSON_CreateArray();
            if (!rows) goto oom;
            if (num_fields == 0) {
                *out_rows = rows;
                rows = NULL;
                mysql_set_last_error(mysql, NULL);
                err.error.err_i16 = CWIST_SUCCESS;
                goto cleanup;
            }
            result_binds = (MYSQL_BIND *)cwist_alloc_array(num_fields, sizeof(MYSQL_BIND));
            buffers = (char **)cwist_alloc_array(num_fields, sizeof(char *));
            capacities = (size_t *)cwist_alloc_array(num_fields, sizeof(size_t));
            lengths = (unsigned long *)cwist_alloc_array(num_fields, sizeof(unsigned long));
            is_null = (cwist_mysql_bool_t *)cwist_alloc_array(num_fields, sizeof(cwist_mysql_bool_t));
            if (!result_binds || !buffers || !capacities || !lengths || !is_null) goto oom;
            memset(result_binds, 0, sizeof(MYSQL_BIND) * num_fields);
            memset(buffers, 0, sizeof(char *) * num_fields);
            for (unsigned int j = 0; j < num_fields; j++) {
                buffers[j] = (char *)cwist_alloc(4096);
                if (!buffers[j]) goto oom;
                capacities[j] = 4096;
                result_binds[j].buffer_type = MYSQL_TYPE_STRING;
                result_binds[j].buffer = buffers[j];
                result_binds[j].buffer_length = 4096;
                result_binds[j].length = &lengths[j];
                result_binds[j].is_null = &is_null[j];
            }
            if (mysql_stmt_bind_result(stmt, result_binds) != 0 ||
                mysql_stmt_store_result(stmt) != 0)
                goto driver_error;

            size_t row_count = 0;
            for (;;) {
                int fetch_rc = mysql_stmt_fetch(stmt);
                if (fetch_rc == MYSQL_NO_DATA) break;
                if (fetch_rc != 0 && fetch_rc != MYSQL_DATA_TRUNCATED) goto driver_error;
                if (row_count >= CWIST_MYSQL_MAX_ROWS) {
                    mysql_set_last_error(mysql, "result exceeds maximum row count");
                    err.error.err_i16 = CWIST_ERROR_PROTOCOL;
                    goto cleanup;
                }
                row_count++;
                bool resized = false;
                for (unsigned int j = 0; j < num_fields; j++) {
                    if (is_null[j]) continue;
                    if (lengths[j] > CWIST_MYSQL_MAX_CELL_BYTES) {
                        mysql_set_last_error(mysql, "result cell exceeds maximum size");
                        err.error.err_i16 = CWIST_ERROR_PROTOCOL;
                        goto cleanup;
                    }
                    if (lengths[j] < capacities[j]) continue;
                    if (lengths[j] >= SIZE_MAX) goto oom;
                    size_t new_cap = (size_t)lengths[j] + 1;
                    char *new_buffer = (char *)cwist_alloc(new_cap);
                    if (!new_buffer) goto oom;
                    cwist_free(buffers[j]);
                    buffers[j] = new_buffer;
                    capacities[j] = new_cap;
                    result_binds[j].buffer = new_buffer;
                    result_binds[j].buffer_length = (unsigned long)new_cap;
                    if (mysql_stmt_fetch_column(stmt, &result_binds[j], j, 0) != 0)
                        goto driver_error;
                    resized = true;
                }
                if (resized && mysql_stmt_bind_result(stmt, result_binds) != 0) goto driver_error;

                row = cJSON_CreateObject();
                if (!row) goto oom;
                for (unsigned int j = 0; j < num_fields; j++) {
                    const char *fname = fields[j].name ? fields[j].name : "";
                    cJSON *cell;
                    if (is_null[j]) {
                        cell = cJSON_AddNullToObject(row, fname);
                    } else {
                        if (memchr(buffers[j], '\0', lengths[j])) {
                            mysql_set_last_error(mysql, "result string contains embedded NUL");
                            err.error.err_i16 = CWIST_ERROR_PROTOCOL;
                            goto cleanup;
                        }
                        buffers[j][lengths[j]] = '\0';
                        cell = cJSON_AddStringToObject(row, fname, buffers[j]);
                    }
                    if (!cell) goto oom;
                }
                if (!cJSON_AddItemToArray(rows, row)) goto oom;
                row = NULL;
            }
            *out_rows = rows;
            rows = NULL;
        }
    }

    mysql_set_last_error(mysql, NULL);
    err.error.err_i16 = CWIST_SUCCESS;
    goto cleanup;

driver_error:
    mysql_set_last_error(mysql, mysql_stmt_error(stmt));
    err.error.err_i16 = CWIST_ERROR_PROTOCOL;
    goto cleanup;
oom:
    mysql_set_last_error(mysql, "out of memory");
    err.error.err_i16 = CWIST_ERROR_NOMEM;
cleanup:
    cJSON_Delete(row);
    cJSON_Delete(rows);
    if (buffers) {
        for (unsigned int j = 0; j < num_fields; j++) cwist_free(buffers[j]);
    }
    cwist_free(result_binds);
    cwist_free(buffers);
    cwist_free(capacities);
    cwist_free(lengths);
    cwist_free(is_null);
    if (meta) mysql_free_result(meta);
    cwist_free(param_binds);
    if (stmt) mysql_stmt_close(stmt);
    return err;
}

cwist_error_t cwist_mysql_begin(cwist_mysql_t *mysql) {
    cwist_error_t err = cwist_mysql_exec(mysql, "START TRANSACTION;");
    if (mysql && cwist_error_is_ok(&err)) mysql->in_tx = true;
    return err;
}

cwist_error_t cwist_mysql_commit(cwist_mysql_t *mysql) {
    cwist_error_t err = cwist_mysql_exec(mysql, "COMMIT;");
    if (mysql && cwist_error_is_ok(&err)) mysql->in_tx = false;
    return err;
}

cwist_error_t cwist_mysql_rollback(cwist_mysql_t *mysql) {
    cwist_error_t err = cwist_mysql_exec(mysql, "ROLLBACK;");
    if (mysql && cwist_error_is_ok(&err)) mysql->in_tx = false;
    return err;
}

const char *cwist_mysql_last_error(cwist_mysql_t *mysql) {
    if (!mysql) return "";
    return mysql->last_error;
}

bool cwist_mysql_ping(cwist_mysql_t *mysql) {
    if (!mysql || !mysql->conn) return false;
    if (mysql_ping(mysql->conn) != 0) {
        mysql_set_last_error(mysql, mysql_error(mysql->conn));
        return false;
    }
    mysql_set_last_error(mysql, NULL);
    return true;
}

static void mysql_pool_idle_push_locked(cwist_mysql_pool_t *pool, size_t slot) {
    size_t tail = pool->idle_head + pool->idle_count;
    if (tail >= pool->size) tail -= pool->size;
    pool->idle_slots[tail] = slot;
    ++pool->idle_count;
}

static cwist_mysql_t *mysql_pool_acquire_locked(cwist_mysql_pool_t *pool, size_t *out_slot) {
    if (pool->closing || pool->idle_count == 0) return NULL;
    size_t slot = pool->idle_slots[pool->idle_head];
    if (++pool->idle_head == pool->size) pool->idle_head = 0;
    --pool->idle_count;
    pool->leased[slot] = true;
    ++pool->in_use;
    *out_slot = slot;
    return pool->conns[slot];
}

static void mysql_pool_acquire_leave_locked(cwist_mysql_pool_t *pool) {
    atomic_fetch_sub_explicit(&pool->acquire_refs, 1, memory_order_release);
    if (pool->closing && atomic_load_explicit(&pool->acquire_refs, memory_order_acquire) == 0) {
        pthread_cond_broadcast(&pool->cond);
    }
}

cwist_mysql_pool_t *cwist_mysql_pool_create(const char *conninfo, size_t size) {
    if (!conninfo || conninfo[0] == '\0' || size == 0) return NULL;

    cwist_mysql_pool_t *pool = (cwist_mysql_pool_t *)cwist_alloc(sizeof(*pool));
    if (!pool) return NULL;
    if (cwist_full_gc_enabled()) cwist_gc_scope_disown(pool);
    memset(pool, 0, sizeof(*pool));
    pool->owner_pid = getpid();

    pool->conninfo = cwist_strdup(conninfo);
    pool->conns = (cwist_mysql_t **)cwist_alloc_array(size, sizeof(*pool->conns));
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
        cwist_mysql_t *conn = cwist_mysql_connect(pool->conninfo);
        if (!conn) goto fail;
        conn->pool_slot = i;
        pool->conns[i] = conn;
        pool->idle_slots[pool->idle_count++] = i;
    }
    return pool;

fail:
    if (pool->conns) {
        for (size_t i = 0; i < size; ++i) cwist_mysql_disconnect(pool->conns[i]);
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

void cwist_mysql_pool_destroy(cwist_mysql_pool_t *pool) {
    if (!pool || pool->owner_pid != getpid()) return;
    pthread_mutex_lock(&pool->mtx);
    pool->closing = true;
    pthread_cond_broadcast(&pool->cond);
    while (pool->in_use != 0 ||
           atomic_load_explicit(&pool->acquire_refs, memory_order_acquire) != 0) {
        pthread_cond_wait(&pool->cond, &pool->mtx);
    }
    pthread_mutex_unlock(&pool->mtx);

    for (size_t i = 0; i < pool->size; ++i) cwist_mysql_disconnect(pool->conns[i]);
    pthread_cond_destroy(&pool->cond);
    pthread_mutex_destroy(&pool->mtx);
    cwist_free(pool->leased);
    cwist_free(pool->idle_slots);
    cwist_free(pool->conns);
    if (pool->conninfo) OPENSSL_cleanse(pool->conninfo, strlen(pool->conninfo));
    cwist_free(pool->conninfo);
    cwist_free(pool);
}

static void mysql_abort_connection(cwist_mysql_t *mysql) {
    if (!mysql) return;
    if (mysql->conn) {
        mysql_close(mysql->conn);
        mysql->conn = NULL;
    }
    mysql->in_tx = false;
}

static bool mysql_conn_in_tx(const cwist_mysql_t *conn) {
    if (!conn) return false;
#ifdef SERVER_STATUS_IN_TRANS
    return conn->in_tx ||
           (conn->conn && (conn->conn->server_status & SERVER_STATUS_IN_TRANS) != 0);
#else
    return conn->in_tx;
#endif
}

cwist_mysql_t *cwist_mysql_pool_acquire(cwist_mysql_pool_t *pool) {
    if (!pool || pool->owner_pid != getpid()) return NULL;
    atomic_fetch_add_explicit(&pool->acquire_refs, 1, memory_order_acquire);
    pthread_mutex_lock(&pool->mtx);
    while (!pool->closing && pool->idle_count == 0) {
        pthread_cond_wait(&pool->cond, &pool->mtx);
    }
    size_t slot = 0;
    cwist_mysql_t *conn = mysql_pool_acquire_locked(pool, &slot);
    mysql_pool_acquire_leave_locked(pool);
    pthread_mutex_unlock(&pool->mtx);

    if (!conn) return NULL;
    bool healthy = !mysql_conn_in_tx(conn) && cwist_mysql_ping(conn) && !mysql_conn_in_tx(conn);
    if (!healthy) {
        cwist_mysql_t *fresh = cwist_mysql_connect(pool->conninfo);
        if (fresh) {
            fresh->pool_slot = slot;
            cwist_mysql_disconnect(conn);
            pthread_mutex_lock(&pool->mtx);
            pool->conns[slot] = fresh;
            pthread_mutex_unlock(&pool->mtx);
            return fresh;
        }
        mysql_abort_connection(conn);
        pthread_mutex_lock(&pool->mtx);
        pool->leased[slot] = false;
        mysql_pool_idle_push_locked(pool, slot);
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

void cwist_mysql_pool_release(cwist_mysql_pool_t *pool, cwist_mysql_t *conn) {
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
    /* Claim exclusive release ownership before unlocking so a concurrent
     * double-release cannot race on MYSQL* I/O, overflow idle_slots, or
     * underflow in_use. Keep in_use incremented until cleanup completes. */
    pool->leased[slot] = false;
    bool closing = pool->closing;
    pthread_mutex_unlock(&pool->mtx);

    if (!closing) {
        bool rollback_ok = true;
        if (mysql_conn_in_tx(conn)) {
            cwist_error_t rb_err = cwist_mysql_rollback(conn);
            rollback_ok = cwist_error_is_ok(&rb_err);
            cwist_error_dispose(&rb_err);
        }
        bool healthy = rollback_ok && !mysql_conn_in_tx(conn) && cwist_mysql_ping(conn) &&
                       !mysql_conn_in_tx(conn);
        if (!healthy) {
            cwist_mysql_t *fresh = cwist_mysql_connect(pool->conninfo);
            if (fresh) {
                fresh->pool_slot = slot;
                cwist_mysql_disconnect(conn);
                conn = fresh;
            } else {
                /* Never return a dirty or in-transaction MySQL handle to
                 * idle_slots when rollback/ping fails and reconnect fails (#1895). */
                mysql_abort_connection(conn);
            }
        }
    }

    pthread_mutex_lock(&pool->mtx);
    pool->conns[slot] = conn;
    mysql_pool_idle_push_locked(pool, slot);
    --pool->in_use;
    if (pool->closing) {
        pthread_cond_broadcast(&pool->cond);
    } else {
        pthread_cond_signal(&pool->cond);
    }
    pthread_mutex_unlock(&pool->mtx);
}

cwist_error_t cwist_mysql_pool_exec(cwist_mysql_pool_t *pool, const char *sql) {
    cwist_error_t err = make_error(CWIST_ERR_INT16);
    if (!pool || !sql) {
        err.error.err_i16 = CWIST_ERROR_INVALID_PARAM;
        return err;
    }
    cwist_mysql_t *conn = cwist_mysql_pool_acquire(pool);
    if (!conn) {
        err.error.err_i16 = CWIST_ERROR_IO;
        return err;
    }
    err = cwist_mysql_exec(conn, sql);
    cwist_mysql_pool_release(pool, conn);
    return err;
}

cwist_error_t cwist_mysql_pool_exec_params(cwist_mysql_pool_t *pool, const char *sql, int n_params,
                                           const char *const *param_values, cJSON **out_rows) {
    cwist_error_t err = make_error(CWIST_ERR_INT16);
    if (out_rows) *out_rows = NULL;
    if (!pool || !sql || n_params < 0 || (n_params > 0 && !param_values)) {
        err.error.err_i16 = CWIST_ERROR_INVALID_PARAM;
        return err;
    }
    cwist_mysql_t *conn = cwist_mysql_pool_acquire(pool);
    if (!conn) {
        err.error.err_i16 = CWIST_ERROR_IO;
        return err;
    }
    err = cwist_mysql_exec_params(conn, sql, n_params, param_values, out_rows);
    cwist_mysql_pool_release(pool, conn);
    return err;
}

#else

/* Stubs when CWIST_HAS_MYSQL is not enabled or mysql client header is absent */
cwist_mysql_t *cwist_mysql_connect(const char *conninfo) {
    (void)conninfo;
    return NULL;
}

void cwist_mysql_disconnect(cwist_mysql_t *mysql) {
    (void)mysql;
}

bool cwist_mysql_is_connected(cwist_mysql_t *mysql) {
    (void)mysql;
    return false;
}

cwist_error_t cwist_mysql_exec(cwist_mysql_t *mysql, const char *sql) {
    (void)mysql;
    (void)sql;
    cwist_error_t err = make_error(CWIST_ERR_INT16);
    err.error.err_i16 = -1;
    return err;
}

cwist_error_t cwist_mysql_exec_params(cwist_mysql_t *mysql, const char *sql, int n_params,
                                      const char *const *param_values, cJSON **out_rows) {
    (void)mysql;
    (void)sql;
    (void)n_params;
    (void)param_values;
    if (out_rows) *out_rows = NULL;
    cwist_error_t err = make_error(CWIST_ERR_INT16);
    err.error.err_i16 = -1;
    return err;
}

cwist_error_t cwist_mysql_begin(cwist_mysql_t *mysql) {
    (void)mysql;
    cwist_error_t err = make_error(CWIST_ERR_INT16);
    err.error.err_i16 = -1;
    return err;
}

cwist_error_t cwist_mysql_commit(cwist_mysql_t *mysql) {
    (void)mysql;
    cwist_error_t err = make_error(CWIST_ERR_INT16);
    err.error.err_i16 = -1;
    return err;
}

cwist_error_t cwist_mysql_rollback(cwist_mysql_t *mysql) {
    (void)mysql;
    cwist_error_t err = make_error(CWIST_ERR_INT16);
    err.error.err_i16 = -1;
    return err;
}

const char *cwist_mysql_last_error(cwist_mysql_t *mysql) {
    (void)mysql;
    return "mysql support is disabled";
}

bool cwist_mysql_ping(cwist_mysql_t *mysql) {
    (void)mysql;
    return false;
}

cwist_mysql_pool_t *cwist_mysql_pool_create(const char *conninfo, size_t size) {
    (void)conninfo;
    (void)size;
    return NULL;
}

void cwist_mysql_pool_destroy(cwist_mysql_pool_t *pool) {
    (void)pool;
}

cwist_mysql_t *cwist_mysql_pool_acquire(cwist_mysql_pool_t *pool) {
    (void)pool;
    return NULL;
}

void cwist_mysql_pool_release(cwist_mysql_pool_t *pool, cwist_mysql_t *conn) {
    (void)pool;
    (void)conn;
}

cwist_error_t cwist_mysql_pool_exec(cwist_mysql_pool_t *pool, const char *sql) {
    (void)pool;
    (void)sql;
    cwist_error_t err = make_error(CWIST_ERR_INT16);
    err.error.err_i16 = -1;
    return err;
}

cwist_error_t cwist_mysql_pool_exec_params(cwist_mysql_pool_t *pool, const char *sql, int n_params,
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
