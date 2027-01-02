/**
 * @file security.c
 * @brief WAF screening, HTML sanitization, CSRF rotation, sessions, hashing,
 *        and authenticated sequenced envelopes.
 */
#include "util.h"

static const napi_type_tag TAG_SESSION = {0x47afa803bfa1f7ceULL, 0x1964c1a61dd04c22ULL};
static const napi_type_tag TAG_SESSION_MANAGER = {0xa631f4ffbf6eb97eULL, 0x85721bac582f2442ULL};
static const napi_type_tag TAG_SEQ_AUTH = {0x7ff5e16ab84f23feULL, 0x1609adad82fba51dULL};

/* Copy raw bytes from a Buffer (never returns NULL when *out_ok is true, even
 * for length 0 by returning a static empty byte). */
static bool get_buffer(napi_env env, napi_value value, const uint8_t **data, size_t *len) {
    bool is_buf = false;
    if (napi_is_buffer(env, value, &is_buf) != napi_ok || !is_buf) {
        napi_throw_type_error(env, NULL, "expected a Buffer");
        return false;
    }
    void *ptr = NULL;
    size_t n = 0;
    if (napi_get_buffer_info(env, value, &ptr, &n) != napi_ok) {
        throw_error(env, "cwist: cannot read a Buffer argument");
        return false;
    }
    static const uint8_t empty = 0;
    *data = (ptr && n > 0) ? (const uint8_t *)ptr : &empty;
    *len = n;
    return true;
}

static bool get_fixed_buffer(napi_env env, napi_value value, size_t expected,
                             const uint8_t **data) {
    size_t len = 0;
    if (!get_buffer(env, value, data, &len)) return false;
    if (len != expected) {
        char msg[96];
        snprintf(msg, sizeof(msg), "expected a Buffer of length %zu", expected);
        napi_throw_range_error(env, NULL, msg);
        return false;
    }
    return true;
}

/* --- WAF ------------------------------------------------------------------ */

/* wafIsSafe(buffer) -> boolean */
static napi_value waf_is_safe(napi_env env, napi_callback_info info) {
    napi_value argv[1], out;
    const uint8_t *data = NULL;
    size_t len = 0;
    if (!get_args(env, info, 1, argv) || !get_buffer(env, argv[0], &data, &len)) return NULL;
    bool safe = cwist_waf_is_safe((const char *)data, len);
    NAPI_OK(env, napi_get_boolean(env, safe, &out));
    return out;
}

/* wafAddRule(pattern) -> boolean (true on success) */
static napi_value waf_add_rule(napi_env env, napi_callback_info info) {
    napi_value argv[1], out;
    if (!get_args(env, info, 1, argv)) return NULL;
    char *pattern = get_text(env, argv[0]);
    if (!pattern) return NULL;
    int rc = cwist_waf_add_rule(pattern);
    free(pattern);
    NAPI_OK(env, napi_get_boolean(env, rc == 0, &out));
    return out;
}

/* wafSetAuditMode(auditOnly) -> undefined */
static napi_value waf_set_audit_mode(napi_env env, napi_callback_info info) {
    napi_value argv[1];
    bool audit_only = false;
    if (!get_args(env, info, 1, argv)) return NULL;
    NAPI_OK(env, napi_get_value_bool(env, argv[0], &audit_only));
    cwist_waf_set_audit_mode(audit_only);
    return NULL;
}

/* sanitizeHtml(input) -> string */
static napi_value sanitize_html(napi_env env, napi_callback_info info) {
    napi_value argv[1], out = NULL;
    if (!get_args(env, info, 1, argv)) return NULL;
    char *input = get_text(env, argv[0]);
    if (!input) return NULL;
    char *escaped = cwist_sanitize_html(input);
    free(input);
    if (!escaped) return throw_error(env, "cwist_sanitize_html failed");
    napi_status st = napi_create_string_utf8(env, escaped, NAPI_AUTO_LENGTH, &out);
    cwist_free(escaped);
    if (st != napi_ok) return throw_error(env, "cwist: cannot create sanitized string");
    return out;
}

/* --- CSRF ----------------------------------------------------------------- */

/* csrfRotateToken(secret, cookieHeader) -> { token, setCookie } */
static napi_value csrf_rotate_token(napi_env env, napi_callback_info info) {
    napi_value argv[2], out = NULL;
    if (!get_args(env, info, 2, argv)) return NULL;
    char *secret = get_text(env, argv[0]);
    char *cookie = secret ? get_text(env, argv[1]) : NULL;
    if (!cookie) {
        free(secret);
        return NULL;
    }

    cwist_app *app = cwist_app_create();
    cwist_http_request *req = app ? cwist_http_request_create() : NULL;
    cwist_http_response *res = req ? cwist_http_response_create() : NULL;
    if (!res) {
        cwist_http_request_destroy(req);
        cwist_app_destroy(app);
        free(cookie);
        free(secret);
        return throw_error(env, "cwist: out of memory");
    }

    if (secret[0] && cwist_app_use_session(app, secret) != 0) {
        cwist_http_response_destroy(res);
        cwist_http_request_destroy(req);
        cwist_app_destroy(app);
        free(cookie);
        free(secret);
        return throw_error(env, "cwist_app_use_session failed");
    }
    req->app = app;
    if (cookie[0]) {
        (void)take_error(cwist_http_header_add(&req->headers, "Cookie", cookie));
    }

    bool failed = take_error(cwist_csrf_rotate_token(req, res));
    const char *token = failed ? NULL : cwist_csrf_token(req);
    const char *set_cookie = failed ? NULL : cwist_http_response_header(res, "Set-Cookie");
    if (failed || !token) {
        throw_error(env, "cwist_csrf_rotate_token failed");
    } else if (napi_create_object(env, &out) == napi_ok) {
        napi_value tok_val, cookie_val;
        if (napi_create_string_utf8(env, token, NAPI_AUTO_LENGTH, &tok_val) != napi_ok ||
            napi_set_named_property(env, out, "token", tok_val) != napi_ok ||
            (set_cookie
                 ? napi_create_string_latin1(env, set_cookie, NAPI_AUTO_LENGTH, &cookie_val)
                 : napi_get_null(env, &cookie_val)) != napi_ok ||
            napi_set_named_property(env, out, "setCookie", cookie_val) != napi_ok) {
            out = NULL;
            throw_error(env, "cwist: cannot build CSRF result");
        }
    }

    cwist_http_response_destroy(res);
    cwist_http_request_destroy(req);
    cwist_app_destroy(app);
    free(cookie);
    free(secret);
    return out;
}

/* --- Session -------------------------------------------------------------- */

typedef struct js_session {
    cwist_app *app;
    cwist_session_t *session;
} js_session;

static void session_release(js_session *s) {
    if (!s) return;
    if (s->session) {
        cwist_session_destroy(s->session);
        s->session = NULL;
    }
    if (s->app) {
        cwist_app_destroy(s->app);
        s->app = NULL;
    }
}

static void session_finalize(napi_env env, void *data, void *hint) {
    (void)env;
    (void)hint;
    js_session *s = (js_session *)data;
    session_release(s);
    free(s);
}

/* sessionCreate(secret, cookieName, maxAgeSeconds, cookieHeader) -> handle */
static napi_value session_create(napi_env env, napi_callback_info info) {
    napi_value argv[4], handle = NULL;
    int32_t max_age = 0;
    if (!get_args(env, info, 4, argv)) return NULL;
    NAPI_OK(env, napi_get_value_int32(env, argv[2], &max_age));
    char *secret = get_text(env, argv[0]);
    char *cookie_name = secret ? get_text(env, argv[1]) : NULL;
    char *cookie_hdr = cookie_name ? get_text(env, argv[3]) : NULL;
    if (!cookie_hdr) {
        free(cookie_name);
        free(secret);
        return NULL;
    }

    js_session *s = calloc(1, sizeof(*s));
    cwist_http_request *req = NULL;
    cwist_http_response *res = NULL;
    if (s) {
        s->app = cwist_app_create();
        req = s->app ? cwist_http_request_create() : NULL;
        res = req ? cwist_http_response_create() : NULL;
    }
    if (!res) {
        cwist_http_request_destroy(req);
        session_release(s);
        free(s);
        free(cookie_hdr);
        free(cookie_name);
        free(secret);
        return throw_error(env, "cwist: out of memory");
    }

    if (cwist_app_use_session(s->app, secret[0] ? secret : NULL) != 0) {
        cwist_http_response_destroy(res);
        cwist_http_request_destroy(req);
        session_release(s);
        free(s);
        free(cookie_hdr);
        free(cookie_name);
        free(secret);
        return throw_error(env, "cwist_app_use_session failed");
    }
    if (cookie_name[0]) cwist_app_set_session_name(s->app, cookie_name);
    if (max_age > 0) cwist_app_set_session_max_age(s->app, max_age);
    if (cookie_hdr[0]) {
        (void)take_error(cwist_http_header_add(&req->headers, "Cookie", cookie_hdr));
    }

    cwist_session_t *started = cwist_session_start(s->app, req, res);
    s->session = started ? cwist_session_detach(req) : NULL;
    cwist_http_response_destroy(res);
    cwist_http_request_destroy(req);
    free(cookie_hdr);
    free(cookie_name);
    free(secret);

    if (!s->session) {
        session_release(s);
        free(s);
        return throw_error(env, "cwist_session_start failed");
    }
    if (make_handle(env, s, session_finalize, &TAG_SESSION, &handle) != napi_ok) {
        session_release(s);
        free(s);
        return throw_error(env, "cwist: cannot create session handle");
    }
    return handle;
}

/* sessionGet(handle, key) -> string | null */
static napi_value session_get(napi_env env, napi_callback_info info) {
    napi_value argv[2], out = NULL;
    if (!get_args(env, info, 2, argv)) return NULL;
    js_session *s = get_handle(env, argv[0], &TAG_SESSION);
    if (!s) return NULL;
    if (!s->session) return throw_error(env, "cwist: session is destroyed");
    char *key = get_text(env, argv[1]);
    if (!key) return NULL;
    const char *val = cwist_session_get(s->session, key);
    free(key);
    if (val) {
        NAPI_OK(env, napi_create_string_utf8(env, val, NAPI_AUTO_LENGTH, &out));
    } else {
        NAPI_OK(env, napi_get_null(env, &out));
    }
    return out;
}

/* sessionSet(handle, key, value) -> boolean */
static napi_value session_set(napi_env env, napi_callback_info info) {
    napi_value argv[3], out;
    if (!get_args(env, info, 3, argv)) return NULL;
    js_session *s = get_handle(env, argv[0], &TAG_SESSION);
    if (!s) return NULL;
    if (!s->session) return throw_error(env, "cwist: session is destroyed");
    char *key = get_text(env, argv[1]);
    char *val = key ? get_text(env, argv[2]) : NULL;
    if (!val) {
        free(key);
        return NULL;
    }
    int rc = cwist_session_set(s->session, key, val);
    free(val);
    free(key);
    NAPI_OK(env, napi_get_boolean(env, rc == 0, &out));
    return out;
}

/* sessionDelete(handle, key) -> undefined */
static napi_value session_delete(napi_env env, napi_callback_info info) {
    napi_value argv[2];
    if (!get_args(env, info, 2, argv)) return NULL;
    js_session *s = get_handle(env, argv[0], &TAG_SESSION);
    if (!s) return NULL;
    if (!s->session) return throw_error(env, "cwist: session is destroyed");
    char *key = get_text(env, argv[1]);
    if (!key) return NULL;
    cwist_session_delete(s->session, key);
    free(key);
    return NULL;
}

/* sessionInvalidate(handle) -> undefined */
static napi_value session_invalidate(napi_env env, napi_callback_info info) {
    napi_value argv[1];
    if (!get_args(env, info, 1, argv)) return NULL;
    js_session *s = get_handle(env, argv[0], &TAG_SESSION);
    if (!s) return NULL;
    if (!s->session) return throw_error(env, "cwist: session is destroyed");
    cwist_session_invalidate(s->session);
    return NULL;
}

/* sessionCommit(handle) -> Set-Cookie string | null */
static napi_value session_commit(napi_env env, napi_callback_info info) {
    napi_value argv[1], out = NULL;
    if (!get_args(env, info, 1, argv)) return NULL;
    js_session *s = get_handle(env, argv[0], &TAG_SESSION);
    if (!s) return NULL;
    if (!s->session) return throw_error(env, "cwist: session is destroyed");
    cwist_http_response *res = cwist_http_response_create();
    if (!res) return throw_error(env, "cwist_http_response_create failed");
    int rc = cwist_session_commit(s->session, res);
    if (rc != 0) {
        cwist_http_response_destroy(res);
        return throw_error(env, "cwist_session_commit failed");
    }
    const char *header = cwist_http_response_header(res, "Set-Cookie");
    if (header) {
        napi_create_string_latin1(env, header, NAPI_AUTO_LENGTH, &out);
    } else {
        napi_get_null(env, &out);
    }
    cwist_http_response_destroy(res);
    return out;
}

/* sessionDestroy(handle) -> undefined */
static napi_value session_destroy(napi_env env, napi_callback_info info) {
    napi_value argv[1];
    if (!get_args(env, info, 1, argv)) return NULL;
    js_session *s = get_handle(env, argv[0], &TAG_SESSION);
    if (!s) return NULL;
    session_release(s);
    return NULL;
}

/* --- Session Arena Manager ------------------------------------------------ */

typedef struct js_session_manager {
    struct session_manager mgr;
    uint8_t *buffer;
} js_session_manager;

static void session_manager_finalize(napi_env env, void *data, void *hint) {
    (void)env;
    (void)hint;
    js_session_manager *m = (js_session_manager *)data;
    free(m->buffer);
    free(m);
}

/* sessionManagerCreate(capacity) -> handle */
static napi_value session_manager_create(napi_env env, napi_callback_info info) {
    napi_value argv[1], handle = NULL;
    uint32_t capacity = 0;
    if (!get_args(env, info, 1, argv)) return NULL;
    NAPI_OK(env, napi_get_value_uint32(env, argv[0], &capacity));
    if (capacity == 0) {
        napi_throw_range_error(env, NULL, "capacity must be positive");
        return NULL;
    }
    js_session_manager *m = calloc(1, sizeof(*m));
    if (m) m->buffer = malloc(capacity);
    if (!m || !m->buffer) {
        free(m ? m->buffer : NULL);
        free(m);
        return throw_error(env, "cwist: out of memory");
    }
    session_manager_init(&m->mgr, m->buffer, capacity);
    if (make_handle(env, m, session_manager_finalize, &TAG_SESSION_MANAGER, &handle) != napi_ok) {
        free(m->buffer);
        free(m);
        return throw_error(env, "cwist: cannot create session manager handle");
    }
    return handle;
}

/* sessionManagerAlloc(handle, size) -> offset number | null */
static napi_value session_manager_alloc(napi_env env, napi_callback_info info) {
    napi_value argv[2], out = NULL;
    uint32_t size = 0;
    if (!get_args(env, info, 2, argv)) return NULL;
    js_session_manager *m = get_handle(env, argv[0], &TAG_SESSION_MANAGER);
    if (!m) return NULL;
    NAPI_OK(env, napi_get_value_uint32(env, argv[1], &size));
    void *ptr = session_arena_alloc(&m->mgr.request_arena, size);
    if (!ptr) {
        NAPI_OK(env, napi_get_null(env, &out));
    } else {
        size_t offset = (size_t)((uint8_t *)ptr - m->buffer);
        NAPI_OK(env, napi_create_double(env, (double)offset, &out));
    }
    return out;
}

/* sessionManagerReset(handle) -> undefined */
static napi_value session_manager_reset_js(napi_env env, napi_callback_info info) {
    napi_value argv[1];
    if (!get_args(env, info, 1, argv)) return NULL;
    js_session_manager *m = get_handle(env, argv[0], &TAG_SESSION_MANAGER);
    if (!m) return NULL;
    session_manager_reset(&m->mgr);
    return NULL;
}

/* --- Crypto: SipHash-2-4, SHA-256, HMAC-SHA256 ---------------------------- */

/* siphash24(dataBuf, key16Buf) -> BigInt */
static napi_value js_siphash24(napi_env env, napi_callback_info info) {
    napi_value argv[2], out;
    const uint8_t *data = NULL, *key = NULL;
    size_t data_len = 0;
    if (!get_args(env, info, 2, argv) || !get_buffer(env, argv[0], &data, &data_len) ||
        !get_fixed_buffer(env, argv[1], 16, &key)) {
        return NULL;
    }
    uint64_t hash = siphash24(data, data_len, key);
    NAPI_OK(env, napi_create_bigint_uint64(env, hash, &out));
    return out;
}

/* generateHashSeed() -> Buffer(16) */
static napi_value generate_hash_seed(napi_env env, napi_callback_info info) {
    (void)info;
    napi_value out;
    uint8_t seed[16];
    cwist_generate_hash_seed(seed);
    NAPI_OK(env, napi_create_buffer_copy(env, sizeof(seed), seed, NULL, &out));
    return out;
}

/* sha256(dataBuf) -> Buffer(32) */
static napi_value js_sha256(napi_env env, napi_callback_info info) {
    napi_value argv[1], out;
    const uint8_t *data = NULL;
    size_t len = 0;
    if (!get_args(env, info, 1, argv) || !get_buffer(env, argv[0], &data, &len)) return NULL;
    cwist_sha256_ctx ctx;
    uint8_t digest[CWIST_SHA256_DIGEST_LEN];
    cwist_sha256_init(&ctx);
    if (len > 0) cwist_sha256_update(&ctx, data, len);
    cwist_sha256_final(&ctx, digest);
    NAPI_OK(env, napi_create_buffer_copy(env, sizeof(digest), digest, NULL, &out));
    return out;
}

/* hmacSha256(keyBuf, dataBuf) -> Buffer(32) */
static napi_value js_hmac_sha256(napi_env env, napi_callback_info info) {
    napi_value argv[2], out;
    const uint8_t *key = NULL, *data = NULL;
    size_t key_len = 0, data_len = 0;
    if (!get_args(env, info, 2, argv) || !get_buffer(env, argv[0], &key, &key_len) ||
        !get_buffer(env, argv[1], &data, &data_len)) {
        return NULL;
    }
    uint8_t mac[CWIST_SHA256_DIGEST_LEN];
    if (!cwist_hmac_sha256(key, key_len, data, data_len, mac)) {
        return throw_error(env, "cwist_hmac_sha256 failed");
    }
    NAPI_OK(env, napi_create_buffer_copy(env, sizeof(mac), mac, NULL, &out));
    return out;
}

/* --- Authenticated Sequenced Envelopes ------------------------------------ */

typedef struct js_seq_auth {
    cwist_seq_auth_context_t *ctx;
} js_seq_auth;

static void seq_auth_finalize(napi_env env, void *data, void *hint) {
    (void)env;
    (void)hint;
    js_seq_auth *a = (js_seq_auth *)data;
    if (a->ctx) cwist_seq_auth_context_destroy(a->ctx);
    free(a);
}

/* seqAuthCreate(key32, sessionId16, replayWindow) -> handle */
static napi_value seq_auth_create(napi_env env, napi_callback_info info) {
    napi_value argv[3], handle = NULL;
    const uint8_t *key = NULL, *sid = NULL;
    uint32_t replay_window = 0;
    if (!get_args(env, info, 3, argv) ||
        !get_fixed_buffer(env, argv[0], CWIST_SEQ_AUTH_KEY_SIZE, &key) ||
        !get_fixed_buffer(env, argv[1], CWIST_SEQ_AUTH_SESSION_ID_SIZE, &sid)) {
        return NULL;
    }
    NAPI_OK(env, napi_get_value_uint32(env, argv[2], &replay_window));
    cwist_seq_auth_context_t *ctx = cwist_seq_auth_context_create(key, sid, replay_window);
    if (!ctx) return throw_error(env, "cwist_seq_auth_context_create failed");
    js_seq_auth *a = malloc(sizeof(*a));
    if (!a) {
        cwist_seq_auth_context_destroy(ctx);
        return throw_error(env, "cwist: out of memory");
    }
    a->ctx = ctx;
    if (make_handle(env, a, seq_auth_finalize, &TAG_SEQ_AUTH, &handle) != napi_ok) {
        cwist_seq_auth_context_destroy(ctx);
        free(a);
        return throw_error(env, "cwist: cannot create seqAuth handle");
    }
    return handle;
}

/* seqAuthDestroy(handle) -> undefined */
static napi_value seq_auth_destroy(napi_env env, napi_callback_info info) {
    napi_value argv[1];
    if (!get_args(env, info, 1, argv)) return NULL;
    js_seq_auth *a = get_handle(env, argv[0], &TAG_SEQ_AUTH);
    if (!a) return NULL;
    if (a->ctx) {
        cwist_seq_auth_context_destroy(a->ctx);
        a->ctx = NULL;
    }
    return NULL;
}

/* seqAuthRandom(length) -> Buffer */
static napi_value seq_auth_random(napi_env env, napi_callback_info info) {
    napi_value argv[1], out = NULL;
    uint32_t len = 0;
    if (!get_args(env, info, 1, argv)) return NULL;
    NAPI_OK(env, napi_get_value_uint32(env, argv[0], &len));
    if (len == 0 || len > 1024 * 1024) {
        napi_throw_range_error(env, NULL, "length must be between 1 and 1048576");
        return NULL;
    }
    uint8_t *buf = malloc(len);
    if (!buf) return throw_error(env, "cwist: out of memory");
    bool ok = cwist_seq_auth_random(buf, len);
    if (!ok) {
        free(buf);
        return throw_error(env, "cwist_seq_auth_random failed");
    }
    napi_status st = napi_create_buffer_copy(env, len, buf, NULL, &out);
    free(buf);
    if (st != napi_ok) return throw_error(env, "cwist: cannot create Buffer");
    return out;
}

/* seqSplit(dataBuf, chunkPayloadSize) -> Buffer[] */
static napi_value seq_split(napi_env env, napi_callback_info info) {
    napi_value argv[2], out = NULL;
    const uint8_t *data = NULL;
    size_t len = 0;
    uint32_t chunk_size = 0;
    if (!get_args(env, info, 2, argv) || !get_buffer(env, argv[0], &data, &len)) return NULL;
    NAPI_OK(env, napi_get_value_uint32(env, argv[1], &chunk_size));
    if (chunk_size == 0 || chunk_size > 65535u) {
        napi_throw_range_error(env, NULL, "chunkPayloadSize must be between 1 and 65535");
        return NULL;
    }
    cwist_seq_message_t msg = {0};
    if (!cwist_seq_split(data, len, (uint16_t)chunk_size, &msg)) {
        return throw_error(env, "cwist_seq_split failed");
    }
    bool ok = napi_create_array_with_length(env, msg.count, &out) == napi_ok;
    for (size_t i = 0; ok && i < msg.count; i++) {
        napi_value item;
        ok = napi_create_buffer_copy(env, msg.chunk_lens[i], msg.chunks[i], NULL, &item) ==
                 napi_ok &&
             napi_set_element(env, out, (uint32_t)i, item) == napi_ok;
    }
    cwist_seq_message_free(&msg);
    if (!ok) return throw_error(env, "cwist: cannot create chunk array");
    return out;
}

/* seqAuthWrap(handle, messageId16, nonce12, chunkBuf) -> Buffer */
static napi_value seq_auth_wrap(napi_env env, napi_callback_info info) {
    napi_value argv[4], out = NULL;
    const uint8_t *msg_id = NULL, *nonce = NULL, *chunk = NULL;
    size_t chunk_len = 0;
    if (!get_args(env, info, 4, argv)) return NULL;
    js_seq_auth *a = get_handle(env, argv[0], &TAG_SEQ_AUTH);
    if (!a) return NULL;
    if (!a->ctx) return throw_error(env, "cwist: seqAuth context is destroyed");
    if (!get_fixed_buffer(env, argv[1], CWIST_SEQ_AUTH_MESSAGE_ID_SIZE, &msg_id) ||
        !get_fixed_buffer(env, argv[2], CWIST_SEQ_AUTH_NONCE_SIZE, &nonce) ||
        !get_buffer(env, argv[3], &chunk, &chunk_len)) {
        return NULL;
    }
    uint8_t *wrapped = NULL;
    size_t wrapped_len = 0;
    if (!cwist_seq_auth_wrap(a->ctx, msg_id, nonce, chunk, chunk_len, &wrapped, &wrapped_len)) {
        return throw_error(env, "cwist_seq_auth_wrap failed");
    }
    napi_status st = napi_create_buffer_copy(env, wrapped_len, wrapped, NULL, &out);
    cwist_free(wrapped);
    if (st != napi_ok) return throw_error(env, "cwist: cannot create Buffer");
    return out;
}

/* seqAuthUnwrap(handle, wireBuf) -> { messageId, nonce, seq, total, chunkSize, payload } | null */
static napi_value seq_auth_unwrap(napi_env env, napi_callback_info info) {
    napi_value argv[2], out = NULL;
    const uint8_t *data = NULL;
    size_t len = 0;
    if (!get_args(env, info, 2, argv)) return NULL;
    js_seq_auth *a = get_handle(env, argv[0], &TAG_SEQ_AUTH);
    if (!a) return NULL;
    if (!a->ctx) return throw_error(env, "cwist: seqAuth context is destroyed");
    if (!get_buffer(env, argv[1], &data, &len)) return NULL;

    cwist_seq_auth_metadata_t meta = {0};
    cwist_seq_chunk_t chunk = {0};
    if (!cwist_seq_auth_unwrap(a->ctx, data, len, &meta, &chunk)) {
        NAPI_OK(env, napi_get_null(env, &out));
        return out;
    }
    napi_value v_mid, v_nonce, v_seq, v_total, v_csize, v_payload;
    if (napi_create_object(env, &out) != napi_ok ||
        napi_create_buffer_copy(env, sizeof(meta.message_id), meta.message_id, NULL, &v_mid) !=
            napi_ok ||
        napi_create_buffer_copy(env, sizeof(meta.nonce), meta.nonce, NULL, &v_nonce) != napi_ok ||
        napi_create_uint32(env, chunk.seq, &v_seq) != napi_ok ||
        napi_create_uint32(env, chunk.total, &v_total) != napi_ok ||
        napi_create_uint32(env, chunk.chunk_size, &v_csize) != napi_ok ||
        napi_create_buffer_copy(env, chunk.payload_len, chunk.payload, NULL, &v_payload) !=
            napi_ok ||
        napi_set_named_property(env, out, "messageId", v_mid) != napi_ok ||
        napi_set_named_property(env, out, "nonce", v_nonce) != napi_ok ||
        napi_set_named_property(env, out, "seq", v_seq) != napi_ok ||
        napi_set_named_property(env, out, "total", v_total) != napi_ok ||
        napi_set_named_property(env, out, "chunkSize", v_csize) != napi_ok ||
        napi_set_named_property(env, out, "payload", v_payload) != napi_ok) {
        return throw_error(env, "cwist: cannot build unwrap result");
    }
    return out;
}

/* seqAuthMarkComplete(handle, messageId16) -> undefined */
static napi_value seq_auth_mark_complete(napi_env env, napi_callback_info info) {
    napi_value argv[2];
    const uint8_t *msg_id = NULL;
    if (!get_args(env, info, 2, argv)) return NULL;
    js_seq_auth *a = get_handle(env, argv[0], &TAG_SEQ_AUTH);
    if (!a) return NULL;
    if (!a->ctx) return throw_error(env, "cwist: seqAuth context is destroyed");
    if (!get_fixed_buffer(env, argv[1], CWIST_SEQ_AUTH_MESSAGE_ID_SIZE, &msg_id)) return NULL;
    cwist_seq_auth_mark_complete(a->ctx, msg_id);
    return NULL;
}

bool register_security(napi_env env, napi_value exports) {
    const napi_property_descriptor functions[] = {
        {"wafIsSafe", NULL, waf_is_safe, NULL, NULL, NULL, napi_enumerable, NULL},
        {"wafAddRule", NULL, waf_add_rule, NULL, NULL, NULL, napi_enumerable, NULL},
        {"wafSetAuditMode", NULL, waf_set_audit_mode, NULL, NULL, NULL, napi_enumerable, NULL},
        {"sanitizeHtml", NULL, sanitize_html, NULL, NULL, NULL, napi_enumerable, NULL},
        {"csrfRotateToken", NULL, csrf_rotate_token, NULL, NULL, NULL, napi_enumerable, NULL},
        {"sessionCreate", NULL, session_create, NULL, NULL, NULL, napi_enumerable, NULL},
        {"sessionGet", NULL, session_get, NULL, NULL, NULL, napi_enumerable, NULL},
        {"sessionSet", NULL, session_set, NULL, NULL, NULL, napi_enumerable, NULL},
        {"sessionDelete", NULL, session_delete, NULL, NULL, NULL, napi_enumerable, NULL},
        {"sessionInvalidate", NULL, session_invalidate, NULL, NULL, NULL, napi_enumerable, NULL},
        {"sessionCommit", NULL, session_commit, NULL, NULL, NULL, napi_enumerable, NULL},
        {"sessionDestroy", NULL, session_destroy, NULL, NULL, NULL, napi_enumerable, NULL},
        {"sessionManagerCreate", NULL, session_manager_create, NULL, NULL, NULL, napi_enumerable,
         NULL},
        {"sessionManagerAlloc", NULL, session_manager_alloc, NULL, NULL, NULL, napi_enumerable,
         NULL},
        {"sessionManagerReset", NULL, session_manager_reset_js, NULL, NULL, NULL, napi_enumerable,
         NULL},
        {"siphash24", NULL, js_siphash24, NULL, NULL, NULL, napi_enumerable, NULL},
        {"generateHashSeed", NULL, generate_hash_seed, NULL, NULL, NULL, napi_enumerable, NULL},
        {"sha256", NULL, js_sha256, NULL, NULL, NULL, napi_enumerable, NULL},
        {"hmacSha256", NULL, js_hmac_sha256, NULL, NULL, NULL, napi_enumerable, NULL},
        {"seqAuthCreate", NULL, seq_auth_create, NULL, NULL, NULL, napi_enumerable, NULL},
        {"seqAuthDestroy", NULL, seq_auth_destroy, NULL, NULL, NULL, napi_enumerable, NULL},
        {"seqAuthRandom", NULL, seq_auth_random, NULL, NULL, NULL, napi_enumerable, NULL},
        {"seqSplit", NULL, seq_split, NULL, NULL, NULL, napi_enumerable, NULL},
        {"seqAuthWrap", NULL, seq_auth_wrap, NULL, NULL, NULL, napi_enumerable, NULL},
        {"seqAuthUnwrap", NULL, seq_auth_unwrap, NULL, NULL, NULL, napi_enumerable, NULL},
        {"seqAuthMarkComplete", NULL, seq_auth_mark_complete, NULL, NULL, NULL, napi_enumerable,
         NULL},
    };
    return define_functions(env, exports, functions, sizeof(functions) / sizeof(functions[0]));
}
