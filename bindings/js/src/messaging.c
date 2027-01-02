/**
 * @file messaging.c
 * @brief Redis, Redis pool, NATS, and durable job queue bindings.
 */
#include "util.h"

static const napi_type_tag TAG_REDIS = {0x3912cb0841e4c19fULL, 0xb91d1036b18f8302ULL};
static const napi_type_tag TAG_REDIS_POOL = {0x4dbe0309c0bb7855ULL, 0x1b3b286c4e5d5156ULL};
static const napi_type_tag TAG_NATS = {0xd34170b1c360fe53ULL, 0xacce6dc3f342e99dULL};
static const napi_type_tag TAG_JOB_QUEUE = {0x213eb124320c9f75ULL, 0x5ac2ac4d5e092bfbULL};
static const napi_type_tag TAG_JOB = {0xc44a9969daa2c795ULL, 0xb8dc1c30b557ce67ULL};

#include <limits.h>
#include <stdint.h>

/* --- Shared helpers ------------------------------------------------------- */

static napi_value throw_cwist_error(napi_env env, cwist_error_t err, const char *what) {
    char message[512];
    if (err.errtype == CWIST_ERR_INT16) {
        snprintf(message, sizeof(message), "%s (code %d)", what, (int)err.error.err_i16);
    } else if (err.errtype == CWIST_ERR_INT32) {
        snprintf(message, sizeof(message), "%s (code %d)", what, (int)err.error.err_i32);
    } else {
        snprintf(message, sizeof(message), "%s", what);
    }
    (void)take_error(err);
    return throw_error(env, message);
}

static bool read_bytes_or_string(napi_env env, napi_value value, unsigned char **owned,
                                 const void **out_ptr, size_t *out_len) {
    *owned = NULL;
    *out_ptr = "";
    *out_len = 0;
    bool is_buf = false;
    if (napi_is_buffer(env, value, &is_buf) == napi_ok && is_buf) {
        void *ptr = NULL;
        size_t len = 0;
        if (napi_get_buffer_info(env, value, &ptr, &len) != napi_ok) {
            throw_error(env, "cwist: cannot read Buffer argument");
            return false;
        }
        *out_ptr = ptr ? ptr : "";
        *out_len = len;
        return true;
    }
    napi_valuetype type = napi_undefined;
    if (napi_typeof(env, value, &type) != napi_ok || type != napi_string) {
        napi_throw_type_error(env, NULL, "expected a string or Buffer");
        return false;
    }
    size_t len = 0;
    if (napi_get_value_string_utf8(env, value, NULL, 0, &len) != napi_ok) {
        throw_error(env, "cwist: cannot read string argument");
        return false;
    }
    unsigned char *buf = malloc(len + 1);
    if (!buf) {
        throw_error(env, "cwist: out of memory");
        return false;
    }
    if (napi_get_value_string_utf8(env, value, (char *)buf, len + 1, &len) != napi_ok) {
        free(buf);
        throw_error(env, "cwist: cannot read string argument");
        return false;
    }
    *owned = buf;
    *out_ptr = buf;
    *out_len = len;
    return true;
}

typedef struct argv_list {
    size_t count;
    const void **ptrs;
    size_t *lens;
    unsigned char **owned;
} argv_list;

static void argv_list_free(argv_list *a) {
    if (!a) return;
    for (size_t i = 0; i < a->count; i++) free(a->owned[i]);
    free(a->owned);
    free(a->lens);
    free(a->ptrs);
    memset(a, 0, sizeof(*a));
}

static bool read_argv_list(napi_env env, napi_value value, argv_list *out) {
    memset(out, 0, sizeof(*out));
    bool is_array = false;
    if (napi_is_array(env, value, &is_array) != napi_ok || !is_array) {
        throw_error(env, "cwist: command arguments must be an array");
        return false;
    }
    uint32_t length = 0;
    if (napi_get_array_length(env, value, &length) != napi_ok || length == 0) {
        throw_error(env, "cwist: command arguments must be a non-empty array");
        return false;
    }
    out->ptrs = calloc(length, sizeof(out->ptrs[0]));
    out->lens = calloc(length, sizeof(out->lens[0]));
    out->owned = calloc(length, sizeof(out->owned[0]));
    if (!out->ptrs || !out->lens || !out->owned) {
        argv_list_free(out);
        throw_error(env, "cwist: out of memory");
        return false;
    }
    out->count = length;
    for (uint32_t i = 0; i < length; i++) {
        napi_value item;
        if (napi_get_element(env, value, i, &item) != napi_ok ||
            !read_bytes_or_string(env, item, &out->owned[i], &out->ptrs[i], &out->lens[i])) {
            argv_list_free(out);
            return false;
        }
    }
    return true;
}

#define REDIS_REPLY_MAX_DEPTH 64

static napi_value redis_reply_to_js_depth(napi_env env, const cwist_redis_reply_t *reply,
                                          int depth) {
    napi_value out = NULL;
    if (depth > REDIS_REPLY_MAX_DEPTH) {
        return throw_error(env, "cwist: Redis reply nesting exceeds maximum depth");
    }
    if (!reply) {
        NAPI_OK(env, napi_get_null(env, &out));
        return out;
    }
    switch (reply->type) {
        case '+':
        case '-':
            NAPI_OK(env, napi_create_string_utf8(env, reply->str ? reply->str : "",
                                                  reply->str ? reply->len : 0, &out));
            return out;
        case ':':
            NAPI_OK(env, napi_create_double(env, (double)reply->integer, &out));
            return out;
        case '$':
            if (!reply->str) {
                NAPI_OK(env, napi_get_null(env, &out));
                return out;
            }
            NAPI_OK(env, napi_create_buffer_copy(env, reply->len, reply->str, NULL, &out));
            return out;
        case '*':
            if (reply->integer == -1 && reply->elements == 0) {
                NAPI_OK(env, napi_get_null(env, &out));
                return out;
            }
            NAPI_OK(env, napi_create_array_with_length(env, reply->elements, &out));
            for (size_t i = 0; i < reply->elements; i++) {
                napi_value child = redis_reply_to_js_depth(env, reply->element[i], depth + 1);
                if (!child) return NULL;
                NAPI_OK(env, napi_set_element(env, out, (uint32_t)i, child));
            }
            return out;
        default:
            NAPI_OK(env, napi_get_null(env, &out));
            return out;
    }
}

static napi_value redis_reply_to_js(napi_env env, const cwist_redis_reply_t *reply) {
    return redis_reply_to_js_depth(env, reply, 0);
}

/* --- Handle wrappers with safe deferred teardown -------------------------- */

typedef struct js_redis {
    cwist_redis_t *conn;
    size_t refs;
    size_t active_queues;
    bool closed;
} js_redis;

typedef struct js_nats {
    cwist_nats_t *conn;
    size_t refs;
    size_t active_queues;
    bool closed;
} js_nats;

typedef struct js_redis_pool {
    cwist_redis_pool_t *pool;
    bool closed;
} js_redis_pool;

typedef struct js_job_queue {
    cwist_job_queue_t *queue;
    js_redis *redis_parent;
    js_nats *nats_parent;
    size_t refs;
    bool closed;
} js_job_queue;

typedef struct js_job {
    cwist_job_t *job;
    js_job_queue *queue;
    bool done;
} js_job;

static void redis_maybe_close(js_redis *r) {
    if (r->closed && r->conn && r->active_queues == 0) {
        cwist_redis_close(r->conn);
        r->conn = NULL;
    }
}

static void redis_unref(js_redis *r) {
    if (--r->refs != 0) return;
    r->closed = true;
    redis_maybe_close(r);
    free(r);
}

static void redis_finalize(napi_env env, void *data, void *hint) {
    (void)env;
    (void)hint;
    js_redis *r = (js_redis *)data;
    r->closed = true;
    redis_maybe_close(r);
    redis_unref(r);
}

static void nats_maybe_close(js_nats *n) {
    if (n->closed && n->conn && n->active_queues == 0) {
        cwist_nats_destroy(n->conn);
        n->conn = NULL;
    }
}

static void nats_unref(js_nats *n) {
    if (--n->refs != 0) return;
    n->closed = true;
    nats_maybe_close(n);
    free(n);
}

static void nats_finalize(napi_env env, void *data, void *hint) {
    (void)env;
    (void)hint;
    js_nats *n = (js_nats *)data;
    n->closed = true;
    nats_maybe_close(n);
    nats_unref(n);
}

static void redis_pool_release_native(js_redis_pool *p) {
    if (p->closed) return;
    p->closed = true;
    if (p->pool) cwist_redis_pool_destroy(p->pool);
    p->pool = NULL;
}

static void redis_pool_finalize(napi_env env, void *data, void *hint) {
    (void)env;
    (void)hint;
    js_redis_pool *p = (js_redis_pool *)data;
    redis_pool_release_native(p);
    free(p);
}

static void job_queue_release_native(js_job_queue *q) {
    if (q->closed) return;
    q->closed = true;
    if (q->queue) {
        cwist_job_queue_destroy(q->queue);
        q->queue = NULL;
    }
    if (q->redis_parent) {
        js_redis *r = q->redis_parent;
        q->redis_parent = NULL;
        r->active_queues--;
        redis_maybe_close(r);
        redis_unref(r);
    }
    if (q->nats_parent) {
        js_nats *n = q->nats_parent;
        q->nats_parent = NULL;
        n->active_queues--;
        nats_maybe_close(n);
        nats_unref(n);
    }
}

static void job_queue_unref(js_job_queue *q) {
    if (--q->refs != 0) return;
    job_queue_release_native(q);
    free(q);
}

static void job_queue_finalize(napi_env env, void *data, void *hint) {
    (void)env;
    (void)hint;
    js_job_queue *q = (js_job_queue *)data;
    job_queue_release_native(q);
    job_queue_unref(q);
}

static void job_release_native(js_job *j) {
    if (j->done) return;
    j->done = true;
    if (j->job) {
        cwist_job_destroy(j->job);
        j->job = NULL;
    }
    if (j->queue) {
        js_job_queue *q = j->queue;
        j->queue = NULL;
        job_queue_unref(q);
    }
}

static void job_finalize(napi_env env, void *data, void *hint) {
    (void)env;
    (void)hint;
    js_job *j = (js_job *)data;
    job_release_native(j);
    free(j);
}

static js_redis *require_open_redis(napi_env env, napi_value value) {
    js_redis *r = get_handle(env, value, &TAG_REDIS);
    if (!r) return NULL;
    if (r->closed || !r->conn) {
        throw_error(env, "cwist: Redis connection is closed");
        return NULL;
    }
    return r;
}

static js_redis_pool *require_open_redis_pool(napi_env env, napi_value value) {
    js_redis_pool *p = get_handle(env, value, &TAG_REDIS_POOL);
    if (!p) return NULL;
    if (p->closed || !p->pool) {
        throw_error(env, "cwist: Redis pool is closed");
        return NULL;
    }
    return p;
}

static js_nats *require_open_nats(napi_env env, napi_value value) {
    js_nats *n = get_handle(env, value, &TAG_NATS);
    if (!n) return NULL;
    if (n->closed || !n->conn) {
        throw_error(env, "cwist: NATS connection is closed");
        return NULL;
    }
    return n;
}

static js_job_queue *require_open_job_queue(napi_env env, napi_value value) {
    js_job_queue *q = get_handle(env, value, &TAG_JOB_QUEUE);
    if (!q) return NULL;
    if (q->closed || !q->queue) {
        throw_error(env, "cwist: job queue is closed");
        return NULL;
    }
    if ((q->redis_parent && (q->redis_parent->closed || !q->redis_parent->conn)) ||
        (q->nats_parent && (q->nats_parent->closed || !q->nats_parent->conn))) {
        throw_error(env, "cwist: underlying connection is closed");
        return NULL;
    }
    return q;
}

/* --- Redis client --------------------------------------------------------- */

/* redisConnect(host, port) -> handle */
static napi_value redis_connect(napi_env env, napi_callback_info info) {
    napi_value argv[2], handle = NULL;
    int32_t port = 0;
    if (!get_args(env, info, 2, argv)) return NULL;
    NAPI_OK(env, napi_get_value_int32(env, argv[1], &port));
    char *host = get_text(env, argv[0]);
    if (!host) return NULL;
    cwist_redis_t *raw = cwist_redis_connect(host, (int)port);
    free(host);
    if (!raw) return throw_error(env, "cwist_redis_connect failed");
    js_redis *r = calloc(1, sizeof(*r));
    if (!r) {
        cwist_redis_close(raw);
        return throw_error(env, "cwist: out of memory");
    }
    r->conn = raw;
    r->refs = 1;
    if (make_handle(env, r, redis_finalize, &TAG_REDIS, &handle) != napi_ok) {
        cwist_redis_close(raw);
        free(r);
        return throw_error(env, "cwist: cannot create Redis handle");
    }
    return handle;
}

/* redisClose(r) */
static napi_value redis_close(napi_env env, napi_callback_info info) {
    napi_value argv[1];
    if (!get_args(env, info, 1, argv)) return NULL;
    js_redis *r = get_handle(env, argv[0], &TAG_REDIS);
    if (!r) return NULL;
    r->closed = true;
    redis_maybe_close(r);
    return NULL;
}

/* redisSetTimeout(r, timeoutMs) */
static napi_value redis_set_timeout(napi_env env, napi_callback_info info) {
    napi_value argv[2];
    int32_t timeout_ms = 0;
    if (!get_args(env, info, 2, argv)) return NULL;
    js_redis *r = require_open_redis(env, argv[0]);
    if (!r) return NULL;
    NAPI_OK(env, napi_get_value_int32(env, argv[1], &timeout_ms));
    int rc = cwist_redis_set_timeout_ms(r->conn, (int)timeout_ms);
    if (rc != 0) return throw_error(env, "cwist_redis_set_timeout_ms failed");
    return NULL;
}

/* redisAuth(r, usernameOrEmpty, password) */
static napi_value redis_auth(napi_env env, napi_callback_info info) {
    napi_value argv[3];
    if (!get_args(env, info, 3, argv)) return NULL;
    js_redis *r = require_open_redis(env, argv[0]);
    char *username = r ? get_text(env, argv[1]) : NULL;
    char *password = username ? get_text(env, argv[2]) : NULL;
    if (!password) {
        free(username);
        return NULL;
    }
    cwist_error_t err = cwist_redis_auth(r->conn, username[0] ? username : NULL, password);
    free(password);
    free(username);
    if (!cwist_error_is_ok(&err)) return throw_cwist_error(env, err, "cwist_redis_auth failed");
    (void)take_error(err);
    return NULL;
}

/* redisSelect(r, database) */
static napi_value redis_select(napi_env env, napi_callback_info info) {
    napi_value argv[2];
    uint32_t db = 0;
    if (!get_args(env, info, 2, argv)) return NULL;
    js_redis *r = require_open_redis(env, argv[0]);
    if (!r) return NULL;
    NAPI_OK(env, napi_get_value_uint32(env, argv[1], &db));
    cwist_error_t err = cwist_redis_select(r->conn, (unsigned int)db);
    if (!cwist_error_is_ok(&err)) return throw_cwist_error(env, err, "cwist_redis_select failed");
    (void)take_error(err);
    return NULL;
}

/* redisPing(r) -> reply string or null */
static napi_value redis_ping(napi_env env, napi_callback_info info) {
    napi_value argv[1], out = NULL;
    if (!get_args(env, info, 1, argv)) return NULL;
    js_redis *r = require_open_redis(env, argv[0]);
    if (!r) return NULL;
    char *val = NULL;
    cwist_error_t err = cwist_redis_command(r->conn, "PING", &val);
    if (!cwist_error_is_ok(&err)) {
        cwist_free(val);
        return throw_cwist_error(env, err, "PING failed");
    }
    (void)take_error(err);
    if (val) {
        napi_status st = napi_create_string_utf8(env, val, NAPI_AUTO_LENGTH, &out);
        cwist_free(val);
        if (st != napi_ok) return throw_error(env, "cwist: cannot create reply string");
    } else {
        NAPI_OK(env, napi_get_null(env, &out));
    }
    return out;
}

/* redisGet(r, key) -> string or null */
static napi_value redis_get(napi_env env, napi_callback_info info) {
    napi_value argv[2], out = NULL;
    if (!get_args(env, info, 2, argv)) return NULL;
    js_redis *r = require_open_redis(env, argv[0]);
    char *key = r ? get_text(env, argv[1]) : NULL;
    if (!key) return NULL;
    char *val = NULL;
    cwist_error_t err = cwist_redis_get(r->conn, key, &val);
    free(key);
    if (!cwist_error_is_ok(&err)) {
        cwist_free(val);
        return throw_cwist_error(env, err, "cwist_redis_get failed");
    }
    (void)take_error(err);
    if (val) {
        napi_status st = napi_create_string_utf8(env, val, NAPI_AUTO_LENGTH, &out);
        cwist_free(val);
        if (st != napi_ok) return throw_error(env, "cwist: cannot create value string");
    } else {
        NAPI_OK(env, napi_get_null(env, &out));
    }
    return out;
}

/* redisSet(r, key, value, ttlSeconds) -> ttlSeconds <= 0 means no expiry */
static napi_value redis_set(napi_env env, napi_callback_info info) {
    napi_value argv[4];
    int32_t ttl = 0;
    if (!get_args(env, info, 4, argv)) return NULL;
    js_redis *r = require_open_redis(env, argv[0]);
    if (!r) return NULL;
    NAPI_OK(env, napi_get_value_int32(env, argv[3], &ttl));
    char *key = get_text(env, argv[1]);
    char *val = key ? get_text(env, argv[2]) : NULL;
    if (!val) {
        free(key);
        return NULL;
    }
    cwist_error_t err = ttl > 0 ? cwist_redis_setex(r->conn, key, val, (int)ttl)
                                : cwist_redis_set(r->conn, key, val);
    free(val);
    free(key);
    if (!cwist_error_is_ok(&err)) return throw_cwist_error(env, err, "cwist_redis_set failed");
    (void)take_error(err);
    return NULL;
}

/* redisDel(r, key) */
static napi_value redis_del(napi_env env, napi_callback_info info) {
    napi_value argv[2];
    if (!get_args(env, info, 2, argv)) return NULL;
    js_redis *r = require_open_redis(env, argv[0]);
    char *key = r ? get_text(env, argv[1]) : NULL;
    if (!key) return NULL;
    cwist_error_t err = cwist_redis_del(r->conn, key);
    free(key);
    if (!cwist_error_is_ok(&err)) return throw_cwist_error(env, err, "cwist_redis_del failed");
    (void)take_error(err);
    return NULL;
}

/* redisCommand(r, cmd) -> string or null */
static napi_value redis_command(napi_env env, napi_callback_info info) {
    napi_value argv[2], out = NULL;
    if (!get_args(env, info, 2, argv)) return NULL;
    js_redis *r = require_open_redis(env, argv[0]);
    char *cmd = r ? get_text(env, argv[1]) : NULL;
    if (!cmd) return NULL;
    char *reply = NULL;
    cwist_error_t err = cwist_redis_command(r->conn, cmd, &reply);
    free(cmd);
    if (!cwist_error_is_ok(&err)) {
        cwist_free(reply);
        return throw_cwist_error(env, err, "cwist_redis_command failed");
    }
    (void)take_error(err);
    if (reply) {
        napi_status st = napi_create_string_utf8(env, reply, NAPI_AUTO_LENGTH, &out);
        cwist_free(reply);
        if (st != napi_ok) return throw_error(env, "cwist: cannot create reply string");
    } else {
        NAPI_OK(env, napi_get_null(env, &out));
    }
    return out;
}

/* redisCommandArgv(r, args) -> Buffer or null */
static napi_value redis_command_argv(napi_env env, napi_callback_info info) {
    napi_value argv[2], out = NULL;
    if (!get_args(env, info, 2, argv)) return NULL;
    js_redis *r = require_open_redis(env, argv[0]);
    if (!r) return NULL;
    argv_list args;
    if (!read_argv_list(env, argv[1], &args)) return NULL;
    char *reply = NULL;
    size_t reply_len = 0;
    cwist_error_t err =
        cwist_redis_command_argv(r->conn, args.count, args.ptrs, args.lens, &reply, &reply_len);
    argv_list_free(&args);
    if (!cwist_error_is_ok(&err)) {
        cwist_free(reply);
        return throw_cwist_error(env, err, "cwist_redis_command_argv failed");
    }
    (void)take_error(err);
    if (reply) {
        napi_status st = napi_create_buffer_copy(env, reply_len, reply, NULL, &out);
        cwist_free(reply);
        if (st != napi_ok) return throw_error(env, "cwist: cannot create reply Buffer");
    } else {
        NAPI_OK(env, napi_get_null(env, &out));
    }
    return out;
}

/* redisCommandArgvReply(r, args) -> decoded JS value */
static napi_value redis_command_argv_reply(napi_env env, napi_callback_info info) {
    napi_value argv[2];
    if (!get_args(env, info, 2, argv)) return NULL;
    js_redis *r = require_open_redis(env, argv[0]);
    if (!r) return NULL;
    argv_list args;
    if (!read_argv_list(env, argv[1], &args)) return NULL;
    cwist_redis_reply_t *reply = NULL;
    cwist_error_t err =
        cwist_redis_command_argv_reply(r->conn, args.count, args.ptrs, args.lens, &reply);
    argv_list_free(&args);
    if (!cwist_error_is_ok(&err)) {
        char msg[512];
        if (reply && reply->type == '-' && reply->str) {
            snprintf(msg, sizeof(msg), "%s", reply->str);
        } else {
            snprintf(msg, sizeof(msg), "cwist_redis_command_argv_reply failed");
        }
        cwist_redis_reply_free(reply);
        (void)take_error(err);
        return throw_error(env, msg);
    }
    (void)take_error(err);
    napi_value out = redis_reply_to_js(env, reply);
    cwist_redis_reply_free(reply);
    return out;
}

/* --- Redis pool ----------------------------------------------------------- */

/* redisPoolCreate(host, port, maxConns) -> handle */
static napi_value redis_pool_create(napi_env env, napi_callback_info info) {
    napi_value argv[3], handle = NULL;
    int32_t port = 0;
    uint32_t max_conns = 0;
    if (!get_args(env, info, 3, argv)) return NULL;
    NAPI_OK(env, napi_get_value_int32(env, argv[1], &port));
    NAPI_OK(env, napi_get_value_uint32(env, argv[2], &max_conns));
    if (max_conns == 0) return throw_error(env, "cwist: maxConns must be at least 1");
    char *host = get_text(env, argv[0]);
    if (!host) return NULL;
    cwist_redis_pool_t *raw = cwist_redis_pool_create(host, (int)port, (size_t)max_conns);
    free(host);
    if (!raw) return throw_error(env, "cwist_redis_pool_create failed");
    js_redis_pool *p = calloc(1, sizeof(*p));
    if (!p) {
        cwist_redis_pool_destroy(raw);
        return throw_error(env, "cwist: out of memory");
    }
    p->pool = raw;
    if (make_handle(env, p, redis_pool_finalize, &TAG_REDIS_POOL, &handle) != napi_ok) {
        cwist_redis_pool_destroy(raw);
        free(p);
        return throw_error(env, "cwist: cannot create Redis pool handle");
    }
    return handle;
}

/* redisPoolDestroy(pool) */
static napi_value redis_pool_destroy(napi_env env, napi_callback_info info) {
    napi_value argv[1];
    if (!get_args(env, info, 1, argv)) return NULL;
    js_redis_pool *p = get_handle(env, argv[0], &TAG_REDIS_POOL);
    if (!p) return NULL;
    redis_pool_release_native(p);
    return NULL;
}

/* redisPoolSetAuth(pool, passwordOrEmpty) */
static napi_value redis_pool_set_auth(napi_env env, napi_callback_info info) {
    napi_value argv[2];
    if (!get_args(env, info, 2, argv)) return NULL;
    js_redis_pool *p = require_open_redis_pool(env, argv[0]);
    char *password = p ? get_text(env, argv[1]) : NULL;
    if (!password) return NULL;
    cwist_error_t err = cwist_redis_pool_set_auth(p->pool, password[0] ? password : NULL);
    free(password);
    if (!cwist_error_is_ok(&err)) {
        return throw_cwist_error(env, err, "cwist_redis_pool_set_auth failed");
    }
    (void)take_error(err);
    return NULL;
}

/* redisPoolSetDb(pool, dbIndex) */
static napi_value redis_pool_set_db(napi_env env, napi_callback_info info) {
    napi_value argv[2];
    int32_t db_index = 0;
    if (!get_args(env, info, 2, argv)) return NULL;
    js_redis_pool *p = require_open_redis_pool(env, argv[0]);
    if (!p) return NULL;
    NAPI_OK(env, napi_get_value_int32(env, argv[1], &db_index));
    cwist_error_t err = cwist_redis_pool_set_db(p->pool, (int)db_index);
    if (!cwist_error_is_ok(&err)) {
        return throw_cwist_error(env, err, "cwist_redis_pool_set_db failed");
    }
    (void)take_error(err);
    return NULL;
}

/* redisPoolGet(pool, key) -> string or null */
static napi_value redis_pool_get(napi_env env, napi_callback_info info) {
    napi_value argv[2], out = NULL;
    if (!get_args(env, info, 2, argv)) return NULL;
    js_redis_pool *p = require_open_redis_pool(env, argv[0]);
    char *key = p ? get_text(env, argv[1]) : NULL;
    if (!key) return NULL;
    char *val = NULL;
    cwist_error_t err = cwist_redis_pool_get(p->pool, key, &val);
    free(key);
    if (!cwist_error_is_ok(&err)) {
        cwist_free(val);
        return throw_cwist_error(env, err, "cwist_redis_pool_get failed");
    }
    (void)take_error(err);
    if (val) {
        napi_status st = napi_create_string_utf8(env, val, NAPI_AUTO_LENGTH, &out);
        cwist_free(val);
        if (st != napi_ok) return throw_error(env, "cwist: cannot create value string");
    } else {
        NAPI_OK(env, napi_get_null(env, &out));
    }
    return out;
}

/* redisPoolSet(pool, key, value, ttlSeconds) */
static napi_value redis_pool_set(napi_env env, napi_callback_info info) {
    napi_value argv[4];
    int32_t ttl = 0;
    if (!get_args(env, info, 4, argv)) return NULL;
    js_redis_pool *p = require_open_redis_pool(env, argv[0]);
    if (!p) return NULL;
    NAPI_OK(env, napi_get_value_int32(env, argv[3], &ttl));
    char *key = get_text(env, argv[1]);
    char *val = key ? get_text(env, argv[2]) : NULL;
    if (!val) {
        free(key);
        return NULL;
    }
    cwist_error_t err = ttl > 0 ? cwist_redis_pool_setex(p->pool, key, val, (int)ttl)
                                : cwist_redis_pool_set(p->pool, key, val);
    free(val);
    free(key);
    if (!cwist_error_is_ok(&err)) {
        return throw_cwist_error(env, err, "cwist_redis_pool_set failed");
    }
    (void)take_error(err);
    return NULL;
}

/* redisPoolDel(pool, key) */
static napi_value redis_pool_del(napi_env env, napi_callback_info info) {
    napi_value argv[2];
    if (!get_args(env, info, 2, argv)) return NULL;
    js_redis_pool *p = require_open_redis_pool(env, argv[0]);
    char *key = p ? get_text(env, argv[1]) : NULL;
    if (!key) return NULL;
    cwist_error_t err = cwist_redis_pool_del(p->pool, key);
    free(key);
    if (!cwist_error_is_ok(&err)) {
        return throw_cwist_error(env, err, "cwist_redis_pool_del failed");
    }
    (void)take_error(err);
    return NULL;
}

/* redisPoolCommandArgv(pool, args) -> Buffer or null */
static napi_value redis_pool_command_argv(napi_env env, napi_callback_info info) {
    napi_value argv[2], out = NULL;
    if (!get_args(env, info, 2, argv)) return NULL;
    js_redis_pool *p = require_open_redis_pool(env, argv[0]);
    if (!p) return NULL;
    argv_list args;
    if (!read_argv_list(env, argv[1], &args)) return NULL;
    char *reply = NULL;
    size_t reply_len = 0;
    cwist_error_t err = cwist_redis_pool_command_argv(p->pool, args.count, args.ptrs, args.lens,
                                                      &reply, &reply_len);
    argv_list_free(&args);
    if (!cwist_error_is_ok(&err)) {
        cwist_free(reply);
        return throw_cwist_error(env, err, "cwist_redis_pool_command_argv failed");
    }
    (void)take_error(err);
    if (reply) {
        napi_status st = napi_create_buffer_copy(env, reply_len, reply, NULL, &out);
        cwist_free(reply);
        if (st != napi_ok) return throw_error(env, "cwist: cannot create reply Buffer");
    } else {
        NAPI_OK(env, napi_get_null(env, &out));
    }
    return out;
}

/* redisPoolCommandArgvReplyTimeout(pool, args, timeoutMs) -> decoded JS value */
static napi_value redis_pool_command_argv_reply_timeout(napi_env env, napi_callback_info info) {
    napi_value argv[3];
    uint32_t timeout_ms = 0;
    if (!get_args(env, info, 3, argv)) return NULL;
    js_redis_pool *p = require_open_redis_pool(env, argv[0]);
    if (!p) return NULL;
    NAPI_OK(env, napi_get_value_uint32(env, argv[2], &timeout_ms));
    argv_list args;
    if (!read_argv_list(env, argv[1], &args)) return NULL;
    cwist_redis_reply_t *reply = NULL;
    cwist_error_t err = cwist_redis_pool_command_argv_reply_timeout(
        p->pool, args.count, args.ptrs, args.lens, (unsigned)timeout_ms, &reply);
    argv_list_free(&args);
    if (!cwist_error_is_ok(&err)) {
        cwist_redis_reply_free(reply);
        return throw_cwist_error(env, err, "cwist_redis_pool_command_argv_reply_timeout failed");
    }
    (void)take_error(err);
    napi_value out = redis_reply_to_js(env, reply);
    cwist_redis_reply_free(reply);
    return out;
}

/* --- NATS client ---------------------------------------------------------- */

/* natsConnect(url) -> handle */
static napi_value nats_connect(napi_env env, napi_callback_info info) {
    napi_value argv[1], handle = NULL;
    if (!get_args(env, info, 1, argv)) return NULL;
    char *url = get_text(env, argv[0]);
    if (!url) return NULL;
    cwist_nats_t *raw = NULL;
    cwist_error_t err = cwist_nats_connect(&raw, url);
    free(url);
    if (!cwist_error_is_ok(&err) || !raw) {
        if (raw) cwist_nats_destroy(raw);
        return throw_cwist_error(env, err, "cwist_nats_connect failed");
    }
    (void)take_error(err);
    js_nats *n = calloc(1, sizeof(*n));
    if (!n) {
        cwist_nats_destroy(raw);
        return throw_error(env, "cwist: out of memory");
    }
    n->conn = raw;
    n->refs = 1;
    if (make_handle(env, n, nats_finalize, &TAG_NATS, &handle) != napi_ok) {
        cwist_nats_destroy(raw);
        free(n);
        return throw_error(env, "cwist: cannot create NATS handle");
    }
    return handle;
}

/* natsPublish(nc, subject, dataOrBuffer) */
static napi_value nats_publish(napi_env env, napi_callback_info info) {
    napi_value argv[3];
    if (!get_args(env, info, 3, argv)) return NULL;
    js_nats *n = require_open_nats(env, argv[0]);
    char *subject = n ? get_text(env, argv[1]) : NULL;
    if (!subject) return NULL;
    unsigned char *owned = NULL;
    const void *data = NULL;
    size_t len = 0;
    if (!read_bytes_or_string(env, argv[2], &owned, &data, &len)) {
        free(subject);
        return NULL;
    }
    cwist_error_t err = cwist_nats_publish_bytes(n->conn, subject, data, len);
    free(owned);
    free(subject);
    if (!cwist_error_is_ok(&err)) return throw_cwist_error(env, err, "nats publish failed");
    (void)take_error(err);
    return NULL;
}

/* natsFlush(nc, timeoutMs) */
static napi_value nats_flush(napi_env env, napi_callback_info info) {
    napi_value argv[2];
    int32_t timeout_ms = 0;
    if (!get_args(env, info, 2, argv)) return NULL;
    js_nats *n = require_open_nats(env, argv[0]);
    if (!n) return NULL;
    NAPI_OK(env, napi_get_value_int32(env, argv[1], &timeout_ms));
    cwist_error_t err = cwist_nats_flush(n->conn, (int)timeout_ms);
    if (!cwist_error_is_ok(&err)) return throw_cwist_error(env, err, "cwist_nats_flush failed");
    (void)take_error(err);
    return NULL;
}

/* natsDestroy(nc) */
static napi_value nats_destroy(napi_env env, napi_callback_info info) {
    napi_value argv[1];
    if (!get_args(env, info, 1, argv)) return NULL;
    js_nats *n = get_handle(env, argv[0], &TAG_NATS);
    if (!n) return NULL;
    n->closed = true;
    nats_maybe_close(n);
    return NULL;
}

/* --- Durable job queue ---------------------------------------------------- */

static bool read_job_queue_opts(napi_env env, napi_value obj, cwist_job_queue_opts_t *opts,
                                char **name_out, char **consumer_out) {
    memset(opts, 0, sizeof(*opts));
    *name_out = NULL;
    *consumer_out = NULL;
    napi_value v;
    if (napi_get_named_property(env, obj, "name", &v) != napi_ok) {
        throw_error(env, "cwist: job queue options must have a name");
        return false;
    }
    *name_out = get_text(env, v);
    if (!*name_out) return false;
    opts->name = *name_out;

    napi_valuetype type = napi_undefined;
    if (napi_get_named_property(env, obj, "consumer", &v) == napi_ok &&
        napi_typeof(env, v, &type) == napi_ok && type != napi_undefined && type != napi_null) {
        *consumer_out = get_text(env, v);
        if (!*consumer_out) {
            free(*name_out);
            *name_out = NULL;
            return false;
        }
        opts->consumer = (*consumer_out)[0] ? *consumer_out : NULL;
    }
    if (napi_get_named_property(env, obj, "visibilityTimeoutMs", &v) == napi_ok &&
        napi_typeof(env, v, &type) == napi_ok && type == napi_number) {
        double ms = 0;
        if (napi_get_value_double(env, v, &ms) == napi_ok && ms >= 0) {
            opts->visibility_timeout_ms = (uint64_t)ms;
        }
    }
    if (napi_get_named_property(env, obj, "maxRetries", &v) == napi_ok &&
        napi_typeof(env, v, &type) == napi_ok && type == napi_number) {
        uint32_t retries = 0;
        if (napi_get_value_uint32(env, v, &retries) == napi_ok) {
            opts->max_retries = retries;
        }
    }
    if (napi_get_named_property(env, obj, "retryDelayMs", &v) == napi_ok &&
        napi_typeof(env, v, &type) == napi_ok && type == napi_number) {
        double ms = 0;
        if (napi_get_value_double(env, v, &ms) == napi_ok && ms >= 0) {
            opts->retry_delay_ms = (uint64_t)ms;
        }
    }
    return true;
}

/* jobQueueCreateRedis(redis, opts) -> handle */
static napi_value job_queue_create_redis(napi_env env, napi_callback_info info) {
    napi_value argv[2], handle = NULL;
    if (!get_args(env, info, 2, argv)) return NULL;
    js_redis *r = require_open_redis(env, argv[0]);
    if (!r) return NULL;
    cwist_job_queue_opts_t opts;
    char *name = NULL, *consumer = NULL;
    if (!read_job_queue_opts(env, argv[1], &opts, &name, &consumer)) return NULL;
    cwist_job_queue_t *raw = cwist_job_queue_create_redis(r->conn, &opts);
    free(consumer);
    free(name);
    if (!raw) return throw_error(env, "cwist_job_queue_create_redis failed");
    js_job_queue *q = calloc(1, sizeof(*q));
    if (!q) {
        cwist_job_queue_destroy(raw);
        return throw_error(env, "cwist: out of memory");
    }
    q->queue = raw;
    q->redis_parent = r;
    q->refs = 1;
    r->refs++;
    r->active_queues++;
    if (make_handle(env, q, job_queue_finalize, &TAG_JOB_QUEUE, &handle) != napi_ok) {
        job_queue_release_native(q);
        free(q);
        return throw_error(env, "cwist: cannot create job queue handle");
    }
    return handle;
}

/* jobQueueCreateNats(nats, opts) -> handle */
static napi_value job_queue_create_nats(napi_env env, napi_callback_info info) {
    napi_value argv[2], handle = NULL;
    if (!get_args(env, info, 2, argv)) return NULL;
    js_nats *n = require_open_nats(env, argv[0]);
    if (!n) return NULL;
    cwist_job_queue_opts_t opts;
    char *name = NULL, *consumer = NULL;
    if (!read_job_queue_opts(env, argv[1], &opts, &name, &consumer)) return NULL;
    cwist_job_queue_t *raw = cwist_job_queue_create_nats(n->conn, &opts);
    free(consumer);
    free(name);
    if (!raw) return throw_error(env, "cwist_job_queue_create_nats failed");
    js_job_queue *q = calloc(1, sizeof(*q));
    if (!q) {
        cwist_job_queue_destroy(raw);
        return throw_error(env, "cwist: out of memory");
    }
    q->queue = raw;
    q->nats_parent = n;
    q->refs = 1;
    n->refs++;
    n->active_queues++;
    if (make_handle(env, q, job_queue_finalize, &TAG_JOB_QUEUE, &handle) != napi_ok) {
        job_queue_release_native(q);
        free(q);
        return throw_error(env, "cwist: cannot create job queue handle");
    }
    return handle;
}

/* jobQueueDestroy(q) */
static napi_value job_queue_destroy(napi_env env, napi_callback_info info) {
    napi_value argv[1];
    if (!get_args(env, info, 1, argv)) return NULL;
    js_job_queue *q = get_handle(env, argv[0], &TAG_JOB_QUEUE);
    if (!q) return NULL;
    job_queue_release_native(q);
    return NULL;
}

/* jobQueueEnqueue(q, payloadOrString, typeOrNull) */
static napi_value job_queue_enqueue(napi_env env, napi_callback_info info) {
    napi_value argv[3];
    if (!get_args(env, info, 3, argv)) return NULL;
    js_job_queue *q = require_open_job_queue(env, argv[0]);
    if (!q) return NULL;
    unsigned char *owned = NULL;
    const void *payload = NULL;
    size_t len = 0;
    if (!read_bytes_or_string(env, argv[1], &owned, &payload, &len)) return NULL;
    char *type_str = NULL;
    napi_valuetype type_kind = napi_undefined;
    NAPI_OK(env, napi_typeof(env, argv[2], &type_kind));
    if (type_kind != napi_null && type_kind != napi_undefined) {
        type_str = get_text(env, argv[2]);
        if (!type_str) {
            free(owned);
            return NULL;
        }
    }
    cwist_error_t err = cwist_job_queue_enqueue(q->queue, payload, len, type_str);
    free(type_str);
    free(owned);
    if (!cwist_error_is_ok(&err)) {
        return throw_cwist_error(env, err, "cwist_job_queue_enqueue failed");
    }
    (void)take_error(err);
    return NULL;
}

/* jobQueueEnqueueDelayed(q, payloadOrString, typeOrNull, delayMs) -> id string or null */
static napi_value job_queue_enqueue_delayed(napi_env env, napi_callback_info info) {
    napi_value argv[4], out = NULL;
    double delay_ms = 0;
    if (!get_args(env, info, 4, argv)) return NULL;
    js_job_queue *q = require_open_job_queue(env, argv[0]);
    if (!q) return NULL;
    NAPI_OK(env, napi_get_value_double(env, argv[3], &delay_ms));
    if (delay_ms < 0) return throw_error(env, "cwist: delayMs must be non-negative");
    unsigned char *owned = NULL;
    const void *payload = NULL;
    size_t len = 0;
    if (!read_bytes_or_string(env, argv[1], &owned, &payload, &len)) return NULL;
    char *type_str = NULL;
    napi_valuetype type_kind = napi_undefined;
    NAPI_OK(env, napi_typeof(env, argv[2], &type_kind));
    if (type_kind != napi_null && type_kind != napi_undefined) {
        type_str = get_text(env, argv[2]);
        if (!type_str) {
            free(owned);
            return NULL;
        }
    }
    char out_id[128] = {0};
    cwist_error_t err = cwist_job_queue_enqueue_delayed(q->queue, type_str, payload, len,
                                                        (uint64_t)delay_ms, out_id, sizeof(out_id));
    free(type_str);
    free(owned);
    if (!cwist_error_is_ok(&err)) {
        return throw_cwist_error(env, err, "cwist_job_queue_enqueue_delayed failed");
    }
    (void)take_error(err);
    if (out_id[0]) {
        NAPI_OK(env, napi_create_string_utf8(env, out_id, NAPI_AUTO_LENGTH, &out));
    } else {
        NAPI_OK(env, napi_get_null(env, &out));
    }
    return out;
}

/* jobQueueClaim(q, timeoutMs) -> [jobHandle, id, typeOrNull, payloadBuf, attempts] or null */
static napi_value job_queue_claim(napi_env env, napi_callback_info info) {
    napi_value argv[2], out = NULL;
    double timeout_ms = 0;
    if (!get_args(env, info, 2, argv)) return NULL;
    js_job_queue *q = require_open_job_queue(env, argv[0]);
    if (!q) return NULL;
    NAPI_OK(env, napi_get_value_double(env, argv[1], &timeout_ms));
    if (timeout_ms < 0) return throw_error(env, "cwist: timeoutMs must be non-negative");
    cwist_job_t *raw = NULL;
    cwist_error_t err = cwist_job_queue_claim(q->queue, (uint64_t)timeout_ms, &raw);
    if (!cwist_error_is_ok(&err)) {
        if (raw) cwist_job_destroy(raw);
        if (err.errtype == CWIST_ERR_INT16 && err.error.err_i16 == CWIST_ERROR_TIMEOUT) {
            (void)take_error(err);
            NAPI_OK(env, napi_get_null(env, &out));
            return out;
        }
        return throw_cwist_error(env, err, "cwist_job_queue_claim failed");
    }
    (void)take_error(err);
    if (!raw) {
        NAPI_OK(env, napi_get_null(env, &out));
        return out;
    }
    js_job *j = calloc(1, sizeof(*j));
    if (!j) {
        cwist_job_destroy(raw);
        return throw_error(env, "cwist: out of memory");
    }
    j->job = raw;
    j->queue = q;
    q->refs++;

    napi_value jhandle, id_val, type_val, payload_val, attempts_val;
    if (make_handle(env, j, job_finalize, &TAG_JOB, &jhandle) != napi_ok) {
        job_release_native(j);
        free(j);
        return throw_error(env, "cwist: cannot create job handle");
    }
    const char *id = cwist_job_id(raw);
    const char *type = cwist_job_type(raw);
    size_t payload_len = 0;
    const void *payload = cwist_job_payload(raw, &payload_len);
    uint32_t attempts = cwist_job_attempts(raw);

    NAPI_OK(env, napi_create_string_utf8(env, id ? id : "", NAPI_AUTO_LENGTH, &id_val));
    if (type) {
        NAPI_OK(env, napi_create_string_utf8(env, type, NAPI_AUTO_LENGTH, &type_val));
    } else {
        NAPI_OK(env, napi_get_null(env, &type_val));
    }
    NAPI_OK(env, napi_create_buffer_copy(env, payload_len, payload ? payload : "", NULL,
                                         &payload_val));
    NAPI_OK(env, napi_create_uint32(env, attempts, &attempts_val));
    NAPI_OK(env, napi_create_array_with_length(env, 5, &out));
    NAPI_OK(env, napi_set_element(env, out, 0, jhandle));
    NAPI_OK(env, napi_set_element(env, out, 1, id_val));
    NAPI_OK(env, napi_set_element(env, out, 2, type_val));
    NAPI_OK(env, napi_set_element(env, out, 3, payload_val));
    NAPI_OK(env, napi_set_element(env, out, 4, attempts_val));
    return out;
}

/* jobQueueAck(q, job) */
static napi_value job_queue_ack(napi_env env, napi_callback_info info) {
    napi_value argv[2];
    if (!get_args(env, info, 2, argv)) return NULL;
    js_job_queue *q = require_open_job_queue(env, argv[0]);
    js_job *j = q ? get_handle(env, argv[1], &TAG_JOB) : NULL;
    if (!j) return NULL;
    if (j->queue != q) return throw_error(env, "cwist: job does not belong to this queue");
    if (j->done || !j->job) return throw_error(env, "cwist: job is already completed");
    cwist_error_t err = cwist_job_queue_ack(q->queue, j->job);
    if (!cwist_error_is_ok(&err)) return throw_cwist_error(env, err, "cwist_job_queue_ack failed");
    (void)take_error(err);
    j->job = NULL;
    job_release_native(j);
    return NULL;
}

/* jobQueueNack(q, job) */
static napi_value job_queue_nack(napi_env env, napi_callback_info info) {
    napi_value argv[2];
    if (!get_args(env, info, 2, argv)) return NULL;
    js_job_queue *q = require_open_job_queue(env, argv[0]);
    js_job *j = q ? get_handle(env, argv[1], &TAG_JOB) : NULL;
    if (!j) return NULL;
    if (j->queue != q) return throw_error(env, "cwist: job does not belong to this queue");
    if (j->done || !j->job) return throw_error(env, "cwist: job is already completed");
    cwist_error_t err = cwist_job_queue_nack(q->queue, j->job);
    if (!cwist_error_is_ok(&err)) return throw_cwist_error(env, err, "cwist_job_queue_nack failed");
    (void)take_error(err);
    j->job = NULL;
    job_release_native(j);
    return NULL;
}

/* jobQueueExtendLease(q, job, extraMs) */
static napi_value job_queue_extend_lease(napi_env env, napi_callback_info info) {
    napi_value argv[3];
    double extra_ms = 0;
    if (!get_args(env, info, 3, argv)) return NULL;
    js_job_queue *q = require_open_job_queue(env, argv[0]);
    js_job *j = q ? get_handle(env, argv[1], &TAG_JOB) : NULL;
    if (!j) return NULL;
    if (j->queue != q) return throw_error(env, "cwist: job does not belong to this queue");
    if (j->done || !j->job) return throw_error(env, "cwist: job is already completed");
    NAPI_OK(env, napi_get_value_double(env, argv[2], &extra_ms));
    if (extra_ms < 0) return throw_error(env, "cwist: extraMs must be non-negative");
    cwist_error_t err = cwist_job_queue_extend_lease(q->queue, j->job, (uint64_t)extra_ms);
    if (!cwist_error_is_ok(&err)) {
        return throw_cwist_error(env, err, "cwist_job_queue_extend_lease failed");
    }
    (void)take_error(err);
    return NULL;
}

/* jobDestroy(job) */
static napi_value job_destroy(napi_env env, napi_callback_info info) {
    napi_value argv[1];
    if (!get_args(env, info, 1, argv)) return NULL;
    js_job *j = get_handle(env, argv[0], &TAG_JOB);
    if (!j) return NULL;
    job_release_native(j);
    return NULL;
}

/* jobQueueDeadCount(q) -> number */
static napi_value job_queue_dead_count(napi_env env, napi_callback_info info) {
    napi_value argv[1], out = NULL;
    if (!get_args(env, info, 1, argv)) return NULL;
    js_job_queue *q = require_open_job_queue(env, argv[0]);
    if (!q) return NULL;
    uint64_t count = 0;
    cwist_error_t err = cwist_job_queue_dead_count(q->queue, &count);
    if (!cwist_error_is_ok(&err)) {
        return throw_cwist_error(env, err, "cwist_job_queue_dead_count failed");
    }
    (void)take_error(err);
    NAPI_OK(env, napi_create_double(env, (double)count, &out));
    return out;
}

/* jobQueueReplayDead(q, maxCount) -> number replayed */
static napi_value job_queue_replay_dead(napi_env env, napi_callback_info info) {
    napi_value argv[2], out = NULL;
    uint32_t max_count = 0;
    if (!get_args(env, info, 2, argv)) return NULL;
    js_job_queue *q = require_open_job_queue(env, argv[0]);
    if (!q) return NULL;
    NAPI_OK(env, napi_get_value_uint32(env, argv[1], &max_count));
    size_t replayed = 0;
    cwist_error_t err = cwist_job_queue_replay_dead(q->queue, (size_t)max_count, &replayed);
    if (!cwist_error_is_ok(&err)) {
        return throw_cwist_error(env, err, "cwist_job_queue_replay_dead failed");
    }
    (void)take_error(err);
    NAPI_OK(env, napi_create_double(env, (double)replayed, &out));
    return out;
}

/* --- Module registration -------------------------------------------------- */

bool register_messaging(napi_env env, napi_value exports) {
    const napi_property_descriptor functions[] = {
        {"redisConnect", NULL, redis_connect, NULL, NULL, NULL, napi_enumerable, NULL},
        {"redisClose", NULL, redis_close, NULL, NULL, NULL, napi_enumerable, NULL},
        {"redisSetTimeout", NULL, redis_set_timeout, NULL, NULL, NULL, napi_enumerable, NULL},
        {"redisAuth", NULL, redis_auth, NULL, NULL, NULL, napi_enumerable, NULL},
        {"redisSelect", NULL, redis_select, NULL, NULL, NULL, napi_enumerable, NULL},
        {"redisPing", NULL, redis_ping, NULL, NULL, NULL, napi_enumerable, NULL},
        {"redisGet", NULL, redis_get, NULL, NULL, NULL, napi_enumerable, NULL},
        {"redisSet", NULL, redis_set, NULL, NULL, NULL, napi_enumerable, NULL},
        {"redisDel", NULL, redis_del, NULL, NULL, NULL, napi_enumerable, NULL},
        {"redisCommand", NULL, redis_command, NULL, NULL, NULL, napi_enumerable, NULL},
        {"redisCommandArgv", NULL, redis_command_argv, NULL, NULL, NULL, napi_enumerable, NULL},
        {"redisCommandArgvReply", NULL, redis_command_argv_reply, NULL, NULL, NULL,
         napi_enumerable, NULL},
        {"redisPoolCreate", NULL, redis_pool_create, NULL, NULL, NULL, napi_enumerable, NULL},
        {"redisPoolDestroy", NULL, redis_pool_destroy, NULL, NULL, NULL, napi_enumerable, NULL},
        {"redisPoolSetAuth", NULL, redis_pool_set_auth, NULL, NULL, NULL, napi_enumerable, NULL},
        {"redisPoolSetDb", NULL, redis_pool_set_db, NULL, NULL, NULL, napi_enumerable, NULL},
        {"redisPoolGet", NULL, redis_pool_get, NULL, NULL, NULL, napi_enumerable, NULL},
        {"redisPoolSet", NULL, redis_pool_set, NULL, NULL, NULL, napi_enumerable, NULL},
        {"redisPoolDel", NULL, redis_pool_del, NULL, NULL, NULL, napi_enumerable, NULL},
        {"redisPoolCommandArgv", NULL, redis_pool_command_argv, NULL, NULL, NULL,
         napi_enumerable, NULL},
        {"redisPoolCommandArgvReplyTimeout", NULL, redis_pool_command_argv_reply_timeout, NULL,
         NULL, NULL, napi_enumerable, NULL},
        {"natsConnect", NULL, nats_connect, NULL, NULL, NULL, napi_enumerable, NULL},
        {"natsPublish", NULL, nats_publish, NULL, NULL, NULL, napi_enumerable, NULL},
        {"natsFlush", NULL, nats_flush, NULL, NULL, NULL, napi_enumerable, NULL},
        {"natsDestroy", NULL, nats_destroy, NULL, NULL, NULL, napi_enumerable, NULL},
        {"jobQueueCreateRedis", NULL, job_queue_create_redis, NULL, NULL, NULL,
         napi_enumerable, NULL},
        {"jobQueueCreateNats", NULL, job_queue_create_nats, NULL, NULL, NULL,
         napi_enumerable, NULL},
        {"jobQueueDestroy", NULL, job_queue_destroy, NULL, NULL, NULL, napi_enumerable, NULL},
        {"jobQueueEnqueue", NULL, job_queue_enqueue, NULL, NULL, NULL, napi_enumerable, NULL},
        {"jobQueueEnqueueDelayed", NULL, job_queue_enqueue_delayed, NULL, NULL, NULL,
         napi_enumerable, NULL},
        {"jobQueueClaim", NULL, job_queue_claim, NULL, NULL, NULL, napi_enumerable, NULL},
        {"jobQueueAck", NULL, job_queue_ack, NULL, NULL, NULL, napi_enumerable, NULL},
        {"jobQueueNack", NULL, job_queue_nack, NULL, NULL, NULL, napi_enumerable, NULL},
        {"jobQueueExtendLease", NULL, job_queue_extend_lease, NULL, NULL, NULL,
         napi_enumerable, NULL},
        {"jobDestroy", NULL, job_destroy, NULL, NULL, NULL, napi_enumerable, NULL},
        {"jobQueueDeadCount", NULL, job_queue_dead_count, NULL, NULL, NULL, napi_enumerable, NULL},
        {"jobQueueReplayDead", NULL, job_queue_replay_dead, NULL, NULL, NULL,
         napi_enumerable, NULL},
    };
    return define_functions(env, exports, functions, sizeof(functions) / sizeof(functions[0]));
}
