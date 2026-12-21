/** @file rate_limit_redis.c
 * @brief Optional process-shared Redis rate limiter.
 */
#define _POSIX_C_SOURCE 200809L
#include <cwist/sys/app/middleware.h>
#include <cwist/core/mem/alloc.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdatomic.h>
#include <errno.h>
#include <unistd.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>

#define REDIS_RATE_SLOTS 8
#define REDIS_RATE_PREFIX_MAX 128

typedef struct {
    cwist_redis_pool_t *pool;
    int rpm;
    unsigned timeout_ms;
    bool fail_closed;
    char prefix[REDIS_RATE_PREFIX_MAX + 1];
} redis_rate_cfg;

static redis_rate_cfg rate_cfgs[REDIS_RATE_SLOTS];
static size_t rate_cfg_count;
static atomic_long rate_warning_pids[REDIS_RATE_SLOTS];
static pthread_mutex_t rate_cfg_mutex = PTHREAD_MUTEX_INITIALIZER;

/* A server-side window avoids process clock skew. TTL is set in the same
 * atomic operation as INCR and is not extended by later or denied requests.
 * Repair a pre-existing counter without an expiry instead of leaking it. */
static const char rate_script[] = "local n=redis.call('INCR',KEYS[1]);"
                                  "local t=redis.call('PTTL',KEYS[1]);"
                                  "if n==1 or t<0 then "
                                  "redis.call('PEXPIRE',KEYS[1],60000);t=60000;end;return {n,t}";

static pthread_once_t rate_sha1_once = PTHREAD_ONCE_INIT;
static char rate_script_sha1[41];

static uint32_t sha1_rol(uint32_t v, unsigned bits) {
    return (v << bits) | (v >> (32U - bits));
}

static void redis_rate_sha1_block(uint32_t h[5], const uint8_t block[64]) {
    uint32_t w[80];
    for (int i = 0; i < 16; i++) {
        w[i] = ((uint32_t)block[4 * i] << 24) | ((uint32_t)block[4 * i + 1] << 16) |
               ((uint32_t)block[4 * i + 2] << 8) | (uint32_t)block[4 * i + 3];
    }
    for (int i = 16; i < 80; i++) {
        w[i] = sha1_rol(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
    }
    uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
    for (int i = 0; i < 80; i++) {
        uint32_t f, k;
        if (i < 20) {
            f = (b & c) | ((~b) & d);
            k = 0x5A827999U;
        } else if (i < 40) {
            f = b ^ c ^ d;
            k = 0x6ED9EBA1U;
        } else if (i < 60) {
            f = (b & c) | (b & d) | (c & d);
            k = 0x8F1BBCDCU;
        } else {
            f = b ^ c ^ d;
            k = 0xCA62C1D6U;
        }
        uint32_t temp = sha1_rol(a, 5) + f + e + k + w[i];
        e = d;
        d = c;
        c = sha1_rol(b, 30);
        b = a;
        a = temp;
    }
    h[0] += a;
    h[1] += b;
    h[2] += c;
    h[3] += d;
    h[4] += e;
}

static void redis_rate_sha1_hex(const uint8_t *data, size_t len, char out_hex[41]) {
    uint32_t h[5] = {0x67452301U, 0xEFCDAB89U, 0x98BADCFEU, 0x10325476U, 0xC3D2E1F0U};
    size_t offset = 0;
    while (len - offset >= 64) {
        redis_rate_sha1_block(h, data + offset);
        offset += 64;
    }
    uint8_t tail[64];
    size_t rem = len - offset;
    memset(tail, 0, sizeof(tail));
    if (rem > 0) memcpy(tail, data + offset, rem);
    tail[rem] = 0x80U;
    if (rem >= 56) {
        redis_rate_sha1_block(h, tail);
        memset(tail, 0, sizeof(tail));
    }
    uint64_t bit_len = (uint64_t)len * 8U;
    for (int i = 0; i < 8; i++) {
        tail[63 - i] = (uint8_t)(bit_len >> (8 * i));
    }
    redis_rate_sha1_block(h, tail);
    snprintf(out_hex, 41, "%08x%08x%08x%08x%08x", h[0], h[1], h[2], h[3], h[4]);
}

static void rate_sha1_init(void) {
    redis_rate_sha1_hex((const uint8_t *)rate_script, sizeof(rate_script) - 1, rate_script_sha1);
}

/* IPv6 clients usually control a whole /64, so they share one counter, as in
 * the in-memory limiter. IPv4 and unparsable input are used as given. */
static void redis_rate_ip_key(const char *input, char output[INET6_ADDRSTRLEN]) {
    struct in6_addr addr;
    if (inet_pton(AF_INET6, input, &addr) == 1) {
        memset(addr.s6_addr + 8, 0, 8);
        if (inet_ntop(AF_INET6, &addr, output, INET6_ADDRSTRLEN)) return;
    }
    snprintf(output, INET6_ADDRSTRLEN, "%s", input);
}

static void backend_failure(const redis_rate_cfg *cfg, cwist_http_request *req,
                            cwist_http_response *res, cwist_handler_func next, int code) {
    size_t slot = (size_t)(cfg - rate_cfgs);
    long pid = (long)getpid();
    if (atomic_exchange_explicit(&rate_warning_pids[slot], pid, memory_order_relaxed) != pid) {
        fprintf(stderr,
                "[CWIST] Redis rate limiter backend error %d (%s); "
                "check pool process ownership and Redis connectivity/permissions.\n",
                code, cfg->fail_closed ? "fail-closed" : "fail-open");
    }
    if (!cfg->fail_closed) {
        next(req, res);
        return;
    }
    res->status_code = 503;
    cwist_sstring_assign(res->body, "Rate limit backend unavailable");
}

static void redis_rate_handler(size_t slot, cwist_http_request *req, cwist_http_response *res,
                               cwist_handler_func next) {
    const redis_rate_cfg *cfg = &rate_cfgs[slot];
    char ip[INET6_ADDRSTRLEN];
    cwist_sstring *peer = cwist_http_request_client_ip(req);
    if (!peer || !peer->data || peer->size >= sizeof(ip)) {
        cwist_sstring_destroy(peer);
        backend_failure(cfg, req, res, next, -ENOTCONN);
        return;
    }
    memcpy(ip, peer->data, peer->size);
    ip[peer->size] = '\0';
    cwist_sstring_destroy(peer);
    char grouped[INET6_ADDRSTRLEN];
    redis_rate_ip_key(ip, grouped);
    /* The limit is part of the key: limiters with different limits that
     * share a prefix must not share a counter. */
    char key[REDIS_RATE_PREFIX_MAX + 16 + INET6_ADDRSTRLEN];
    snprintf(key, sizeof(key), "%s%d:%s", cfg->prefix, cfg->rpm, grouped);
    pthread_once(&rate_sha1_once, rate_sha1_init);
    const void *sha_args[] = {"EVALSHA", rate_script_sha1, "1", key};
    size_t sha_lengths[] = {7, 40, 1, strlen(key)};
    cwist_redis_reply_t *reply = NULL;
    cwist_error_t err = cwist_redis_pool_command_argv_reply_timeout(cfg->pool, 4, sha_args,
                                                                    sha_lengths, cfg->timeout_ms,
                                                                    &reply);
    if ((reply && reply->type == '-' && reply->str && strncmp(reply->str, "NOSCRIPT", 8) == 0) ||
        (!cwist_error_is_ok(&err) && err.errtype == CWIST_ERR_INT16 &&
         err.error.err_i16 == -EBADMSG)) {
        /* cwist_redis_pool_command_argv_reply_timeout() translates a Redis '-'
         * error (including NOSCRIPT) into -EBADMSG with reply == NULL. Fall
         * back to EVAL to load the script into Redis's cache and execute it. */
        cwist_error_dispose(&err);
        cwist_redis_reply_free(reply);
        reply = NULL;
        const void *eval_args[] = {"EVAL", rate_script, "1", key};
        size_t eval_lengths[] = {4, sizeof(rate_script) - 1, 1, strlen(key)};
        err = cwist_redis_pool_command_argv_reply_timeout(cfg->pool, 4, eval_args, eval_lengths,
                                                          cfg->timeout_ms, &reply);
    }
    if (!cwist_error_is_ok(&err) || !reply || reply->type != '*' || reply->elements != 2 ||
        !reply->element || !reply->element[0] || reply->element[0]->type != ':' ||
        reply->element[0]->integer <= 0 || !reply->element[1] || reply->element[1]->type != ':') {
        int code = cwist_error_is_ok(&err) ? -EPROTO : err.error.err_i16;
        cwist_error_dispose(&err);
        cwist_redis_reply_free(reply);
        backend_failure(cfg, req, res, next, code);
        return;
    }
    long long count = reply->element[0]->integer;
    bool allowed = count <= cfg->rpm;
    long long ttl_ms = reply->element[1]->integer;
    cwist_error_dispose(&err);
    cwist_redis_reply_free(reply);

    /* Seconds until the window ends, rounded up (RFC 9110 section 10.2.3). */
    long long retry = 1;
    if (ttl_ms > 0) {
        retry = ttl_ms >= 60000 ? 60 : (ttl_ms + 999) / 1000;
    }
    long long remaining = (long long)cfg->rpm - count;
    if (remaining < 0) remaining = 0;
    time_t now_epoch = time(NULL);
    long long reset_epoch = (now_epoch > 0 ? (long long)now_epoch : 0) + retry;
    char limit_buf[24], rem_buf[24], reset_buf[32];
    snprintf(limit_buf, sizeof(limit_buf), "%d", cfg->rpm);
    snprintf(rem_buf, sizeof(rem_buf), "%lld", remaining);
    snprintf(reset_buf, sizeof(reset_buf), "%lld", reset_epoch);
    {
        cwist_error_t herr = cwist_http_header_add(&res->headers, "X-RateLimit-Limit", limit_buf);
        cwist_error_dispose(&herr);
        herr = cwist_http_header_add(&res->headers, "X-RateLimit-Remaining", rem_buf);
        cwist_error_dispose(&herr);
        herr = cwist_http_header_add(&res->headers, "X-RateLimit-Reset", reset_buf);
        cwist_error_dispose(&herr);
    }

    if (allowed) {
        next(req, res);
        return;
    }
    res->status_code = 429;
    cwist_sstring_assign(res->body, "Too Many Requests");
    char retry_buf[24];
    snprintf(retry_buf, sizeof(retry_buf), "%lld", retry);
    cwist_error_t herr = cwist_http_header_add(&res->headers, "Retry-After", retry_buf);
    cwist_error_dispose(&herr);
}

#define REDIS_RATE_WRAPPER(N)                                                          \
    static void redis_rate_wrap_##N(cwist_http_request *req, cwist_http_response *res, \
                                    cwist_handler_func next) {                         \
        redis_rate_handler(N, req, res, next);                                         \
    }
REDIS_RATE_WRAPPER(0)
REDIS_RATE_WRAPPER(1)
REDIS_RATE_WRAPPER(2)
REDIS_RATE_WRAPPER(3)
REDIS_RATE_WRAPPER(4)
REDIS_RATE_WRAPPER(5)
REDIS_RATE_WRAPPER(6)
REDIS_RATE_WRAPPER(7)

static cwist_middleware_func wrappers[REDIS_RATE_SLOTS] = {
    redis_rate_wrap_0, redis_rate_wrap_1, redis_rate_wrap_2, redis_rate_wrap_3,
    redis_rate_wrap_4, redis_rate_wrap_5, redis_rate_wrap_6, redis_rate_wrap_7,
};

cwist_middleware_func cwist_mw_rate_limit_ip_redis(const cwist_rate_limit_redis_cfg_t *cfg) {
    if (!cfg || !cfg->pool || cfg->requests_per_minute <= 0 || cfg->timeout_ms > 60000) return NULL;
    const char *prefix = cfg->key_prefix ? cfg->key_prefix : "cwist:rl:";
    if (strnlen(prefix, REDIS_RATE_PREFIX_MAX + 1) > REDIS_RATE_PREFIX_MAX) return NULL;
    unsigned timeout = cfg->timeout_ms ? cfg->timeout_ms : 50;
    pthread_mutex_lock(&rate_cfg_mutex);
    for (size_t i = 0; i < rate_cfg_count; ++i) {
        const redis_rate_cfg *old = &rate_cfgs[i];
        if (old->pool == cfg->pool && old->rpm == cfg->requests_per_minute &&
            old->timeout_ms == timeout && old->fail_closed == cfg->fail_closed &&
            strcmp(old->prefix, prefix) == 0) {
            pthread_mutex_unlock(&rate_cfg_mutex);
            return wrappers[i];
        }
    }
    if (rate_cfg_count == REDIS_RATE_SLOTS) {
        pthread_mutex_unlock(&rate_cfg_mutex);
        return NULL;
    }
    size_t slot = rate_cfg_count++;
    rate_cfgs[slot] = (redis_rate_cfg){.pool = cfg->pool,
                                       .rpm = cfg->requests_per_minute,
                                       .timeout_ms = timeout,
                                       .fail_closed = cfg->fail_closed};
    memcpy(rate_cfgs[slot].prefix, prefix, strlen(prefix) + 1);
    pthread_mutex_unlock(&rate_cfg_mutex);
    return wrappers[slot];
}
