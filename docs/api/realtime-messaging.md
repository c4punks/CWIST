# Realtime Messaging, WebRTC, and Reverse Proxy API

*Headers:* `<cwist/net/redis/cwist_redis.h>`, `<cwist/net/nats/cwist_nats.h>`, `<cwist/net/webrtc.h>`, `<cwist/net/proxy/proxy.h>`

In-tree RESP2 Redis client and connection pool, NATS client wrapper, DataChannel-only WebRTC server (ICE-lite + DTLS + SCTP), and HTTP/1.1, HTTP/2, HTTP/3, TCP, and UDP reverse proxy.

## Redis Client (RESP2)

*Header:* `<cwist/net/redis/cwist_redis.h>`

### Types and Callbacks
```c
typedef struct cwist_redis cwist_redis_t;
typedef struct cwist_redis_pool cwist_redis_pool_t;
typedef void (*cwist_redis_msg_cb)(const char *channel, const char *message, void *ctx);
typedef void (*cwist_redis_msg_bin_cb)(const char *channel, const char *payload,
                                       size_t payload_len, void *user_data);

typedef struct cwist_redis_reply {
    int type;
    char *str;
    size_t len;
    long long integer;
    struct cwist_redis_reply **element;
    size_t elements;
} cwist_redis_reply_t;
```
`cwist_redis_reply_t::type` holds the RESP2 type byte (`'+'`, `'-'`, `':'`, `'$'`, `'*'`). For `'$'` and `':'`, `str` is NUL-terminated (`len` gives exact binary length) and `integer` holds the parsed integer (`-1` for nil bulk string or nil array). `cwist_redis_msg_bin_cb` delivers binary-safe pub/sub payloads together with their exact byte length `payload_len`.

### Single-Connection API
```c
cwist_redis_t *cwist_redis_connect(const char *host, int port);
int cwist_redis_set_timeout_ms(cwist_redis_t *r, int timeout_ms);
void cwist_redis_close(cwist_redis_t *r);
cwist_error_t cwist_redis_command(cwist_redis_t *r, const char *cmd, char **out);
cwist_error_t cwist_redis_command_argv(cwist_redis_t *r, size_t argc, const void *const *argv,
                                       const size_t *argv_lens, char **out, size_t *out_len);
cwist_error_t cwist_redis_command_argv_reply(cwist_redis_t *r, size_t argc, const void *const *argv,
                                             const size_t *argv_lens, cwist_redis_reply_t **reply);
void cwist_redis_reply_free(cwist_redis_reply_t *reply);
cwist_error_t cwist_redis_auth(cwist_redis_t *r, const char *username, const char *password);
cwist_error_t cwist_redis_select(cwist_redis_t *r, unsigned int database);
cwist_error_t cwist_redis_get(cwist_redis_t *r, const char *key, char **out_value);
cwist_error_t cwist_redis_set(cwist_redis_t *r, const char *key, const char *value);
cwist_error_t cwist_redis_setex(cwist_redis_t *r, const char *key, const char *value, int seconds);
cwist_error_t cwist_redis_del(cwist_redis_t *r, const char *key);
cwist_error_t cwist_redis_expire(cwist_redis_t *r, const char *key, int seconds);
cwist_error_t cwist_redis_publish(cwist_redis_t *r, const char *channel, const char *message);
cwist_error_t cwist_redis_subscribe(cwist_redis_t *r, const char **channels, cwist_redis_msg_cb cb,
                                    void *ctx);
cwist_error_t cwist_redis_psubscribe(cwist_redis_t *r, const char **patterns, size_t count,
                                     cwist_redis_msg_bin_cb cb, void *user_data);
```
Connect uses a 5-second deadline; legacy I/O defaults to 30 seconds and can be tuned with `cwist_redis_set_timeout_ms()`. `cwist_redis_auth()` sends plaintext RESP and rejects non-loopback peers unless `CWIST_REDIS_ALLOW_INSECURE_AUTH=1` is set. `cwist_redis_command()` and `cwist_redis_command_argv()` return `err_i16 == 0` with `*out == NULL` on nil, array, or Redis error replies (free `*out` with `cwist_free()`). `cwist_redis_command_argv_reply()` returns the full tree and reports `-EPROTO` on Redis `'-'` error replies while still populating `*reply` with the error node (always pass to `cwist_redis_reply_free()`). Typed helpers (`auth`, `select`, `get`, `set`, `setex`, `del`, `expire`, `publish`) also return `-EPROTO` on Redis error replies. `cwist_redis_subscribe()` and `cwist_redis_psubscribe()` block on a dedicated connection; `cwist_redis_psubscribe()` subscribes to `count` (`> 0`) channel patterns (`PSUBSCRIBE`) and invokes `cb` with binary-safe payloads (which may contain embedded NUL bytes), returning `0` when stopped cleanly or a negative errno on error. Stop either call by calling `cwist_redis_close()` from another thread or from inside `cb`.

### Pooled Redis API
```c
cwist_redis_pool_t *cwist_redis_pool_create(const char *host, int port, size_t max_conns);
cwist_error_t cwist_redis_pool_set_auth(cwist_redis_pool_t *pool, const char *password);
cwist_error_t cwist_redis_pool_set_db(cwist_redis_pool_t *pool, int db_index);
void cwist_redis_pool_destroy(cwist_redis_pool_t *pool);
cwist_error_t cwist_redis_pool_get(cwist_redis_pool_t *pool, const char *key, char **out_value);
cwist_error_t cwist_redis_pool_set(cwist_redis_pool_t *pool, const char *key, const char *value);
cwist_error_t cwist_redis_pool_setex(cwist_redis_pool_t *pool, const char *key, const char *value,
                                     int seconds);
cwist_error_t cwist_redis_pool_del(cwist_redis_pool_t *pool, const char *key);
cwist_error_t cwist_redis_pool_publish(cwist_redis_pool_t *pool, const char *channel,
                                       const char *message);
cwist_error_t cwist_redis_pool_command_argv(cwist_redis_pool_t *pool, size_t argc,
                                            const void *const *argv, const size_t *argv_lens,
                                            char **out, size_t *out_len);
cwist_error_t cwist_redis_pool_command_argv_reply_timeout(cwist_redis_pool_t *pool, size_t argc,
                                                          const void *const *argv,
                                                          const size_t *argv_lens,
                                                          unsigned timeout_ms,
                                                          cwist_redis_reply_t **reply);
```
`cwist_redis_pool_set_auth()` configures an `AUTH` password automatically applied to pooled and reconnected connections; passing `NULL` or an empty string clears the stored password, and the password buffer is wiped with `OPENSSL_cleanse()` when replaced or when the pool is destroyed. `cwist_redis_pool_set_db()` configures the logical database index (`SELECT`) automatically applied to pooled and reconnected connections. `cwist_redis_pool_command_argv_reply_timeout()` runs a binary-safe command under a single `CLOCK_MONOTONIC` budget covering pool wait, reconnect (without per-request DNS or state replay such as `AUTH`/`SELECT`), write, and strict RESP2 reply parsing (capped at 8 nesting levels, 65536 nodes, 8 MiB per bulk string, 16 MiB total payload). Rejects pools inherited across `fork()` with `-EPERM` and returns `-EINVAL`, `-ETIMEDOUT`, `-EIO`, `-EPROTO`, `-EBADMSG` (top-level Redis error with connection kept reusable), or `-ENOMEM`.

## NATS Client

*Header:* `<cwist/net/nats/cwist_nats.h>`

### Types and Functions
```c
typedef struct cwist_nats cwist_nats_t;
typedef struct __natsConnection natsConnection;
typedef void (*cwist_nats_msg_cb)(const char *subject, const char *data, size_t len, void *ctx);

cwist_error_t cwist_nats_connect(cwist_nats_t **nats, const char *url);
cwist_error_t cwist_nats_subscribe(cwist_nats_t *nats, const char *subject, cwist_nats_msg_cb cb,
                                   void *ctx);
cwist_error_t cwist_nats_publish_string(cwist_nats_t *nats, const char *subject, const char *data);
cwist_error_t cwist_nats_publish_bytes(cwist_nats_t *nc, const char *subject, const void *data,
                                       size_t len);
cwist_error_t cwist_nats_flush(cwist_nats_t *nc, int timeout_ms);
cwist_error_t cwist_nats_unsubscribe(cwist_nats_t *nc);
void cwist_nats_dispatch(cwist_nats_t *nats);
void cwist_nats_destroy(cwist_nats_t *nats);
natsConnection *cwist_nats_native(cwist_nats_t *nats);
```
Each `cwist_nats_t` handle supports one active subscription; a second `cwist_nats_subscribe()` fails and leaves the existing subscription intact. `cwist_nats_publish_bytes()` publishes a binary payload without forcing a blocking per-message flush RTT; call `cwist_nats_flush()` when batch delivery confirmation is needed (`timeout_ms == 0` uses the library default flush timeout; negative values return `CWIST_ERROR_INVALID_PARAM`). `cwist_nats_unsubscribe()` cleanly unsubscribes and destroys the active subscription after waiting for any in-flight callback to return (no-op returning `0` if no subscription is active; do not call from inside the message callback). `cwist_nats_destroy()` waits for any in-flight message callback to finish (do not call it from inside the callback). `cwist_nats_native()` borrows the underlying `cnats` `natsConnection *` without transferring ownership.

## WebRTC DataChannel Server

*Header:* `<cwist/net/webrtc.h>`

DataChannel-only WebRTC server (RFC 8831/8832) combining ICE-lite, BoringSSL DTLS, and `usrsctp`. Callbacks run on the context's reactor thread; `cwist_webrtc_handle_offer()`, `cwist_webrtc_conn_send()`, `cwist_webrtc_conn_close()`, and `cwist_webrtc_ctx_free()` are safe from any thread. A context belongs to the process that created it and cannot be shared across `fork()`.

### Types and Callbacks
```c
typedef struct cwist_webrtc_ctx cwist_webrtc_ctx;
typedef struct cwist_webrtc_conn cwist_webrtc_conn;

typedef enum {
    CWIST_WEBRTC_DATA_BINARY = 0,
    CWIST_WEBRTC_DATA_STRING = 1
} cwist_webrtc_data_type;

typedef void (*cwist_webrtc_message_cb)(cwist_webrtc_conn *conn, uint16_t channel_id,
                                        const uint8_t *data, size_t len,
                                        cwist_webrtc_data_type type, void *user);
typedef void (*cwist_webrtc_channel_cb)(cwist_webrtc_conn *conn, uint16_t channel_id,
                                        const char *label, void *user);
typedef void (*cwist_webrtc_close_cb)(cwist_webrtc_conn *conn, void *user);
```

### Context and Connection Functions
```c
cwist_webrtc_ctx *cwist_webrtc_ctx_new(uint16_t port);
cwist_webrtc_ctx *cwist_webrtc_ctx_new_on(cwist_reactor_t *reactor, uint16_t port);
uint16_t cwist_webrtc_ctx_port(const cwist_webrtc_ctx *ctx);
void cwist_webrtc_ctx_set_message_handler(cwist_webrtc_ctx *ctx, cwist_webrtc_message_cb cb,
                                          void *user);
void cwist_webrtc_ctx_set_channel_handler(cwist_webrtc_ctx *ctx, cwist_webrtc_channel_cb cb,
                                          void *user);
void cwist_webrtc_ctx_set_close_handler(cwist_webrtc_ctx *ctx, cwist_webrtc_close_cb cb,
                                        void *user);
int cwist_webrtc_handle_offer(cwist_webrtc_ctx *ctx, const char *offer, char *answer_out,
                              size_t out_len);
int cwist_webrtc_ctx_connection_count(const cwist_webrtc_ctx *ctx);
int cwist_webrtc_conn_send(cwist_webrtc_conn *conn, uint16_t channel_id, const uint8_t *data,
                           size_t len, cwist_webrtc_data_type type);
size_t cwist_webrtc_conn_buffered_amount(const cwist_webrtc_conn *conn);
const char *cwist_webrtc_ctx_fingerprint(const cwist_webrtc_ctx *ctx);
void cwist_webrtc_conn_retain(cwist_webrtc_conn *conn);
void cwist_webrtc_conn_release(cwist_webrtc_conn *conn);
void cwist_webrtc_conn_close(cwist_webrtc_conn *conn);
void cwist_webrtc_ctx_free(cwist_webrtc_ctx *ctx);
```
`cwist_webrtc_ctx_new()` creates a private reactor and thread (`port = 0` selects an ephemeral UDP port); `cwist_webrtc_ctx_new_on()` attaches to an existing reactor. `cwist_webrtc_handle_offer()` generates an ICE-lite `setup:passive` SDP answer (`0` on success, `-1` on error; unanswered peers time out after 30 seconds). `cwist_webrtc_conn_send()` queues or transmits up to 262144 bytes per message (4 MiB queue cap). Use `cwist_webrtc_conn_retain()` / `cwist_webrtc_conn_release()` when keeping a `cwist_webrtc_conn *` beyond a callback.

## Reverse Proxy

*Header:* `<cwist/net/proxy/proxy.h>`

Forwards HTTP/1.1, HTTP/2, and HTTP/3 fronts to HTTP/1.1 upstreams, plus raw TCP and UDP transport forwarding. Enforces strict security defaults: requests are parsed and re-serialized, hop-by-hop and client-supplied `X-Forwarded-*`/`X-Real-IP`/`Forwarded` headers are stripped, dot segments and malformed escapes are rejected with `400`, upstream redirects are never followed, and upstream TLS certificates are verified.

### Global Configuration
```c
typedef struct cwist_proxy_config {
    bool h2_enabled;
    bool h3_enabled;
    bool http_auto_promote;
    const char *cert_path;
    const char *key_path;
    bool preserve_host;
    int connect_timeout_ms;
    int timeout_ms;
    size_t max_response_bytes;
    size_t workers;
    bool tls_auto_promote;
    const char *upstream_ca_path;
} cwist_proxy_config;

extern cwist_proxy_config cwist_proxy;
```
Modify `cwist_proxy` fields before calling `cwist_proxy_listen()`. Defaults: `connect_timeout_ms = 5000`, `timeout_ms = 30000`, `max_response_bytes = 64 MiB`, `workers = 8`. When `tls_auto_promote` is `true`, both front listeners and `https://` upstreams require hybrid post-quantum key exchange (`X25519MLKEM768`, TLS 1.3), failing upstream requests with `502` if not negotiated.

### Rule Registration and Lifecycle
```c
cwist_error_t cwist_proxy_route(const char *origin, const char *origin_route, const char *target,
                                const char *target_route);
cwist_error_t cwist_proxy_port_forward(unsigned short origin_port, unsigned short target_port);
cwist_error_t cwist_proxy_tcp_forward(unsigned short origin_port, const char *target_host,
                                      unsigned short target_port);
cwist_error_t cwist_proxy_udp_forward(unsigned short origin_port, const char *target_host,
                                      unsigned short target_port);
int cwist_proxy_listen(void);
void cwist_proxy_reset(void);
```
`cwist_proxy_route()` matches exact `Host` (`421 Misdirected Request` for unmatched hosts) and longest path prefix (`404` when no prefix matches). `cwist_proxy_port_forward()` forwards any `Host` on `origin_port` to `127.0.0.1:target_port`. `cwist_proxy_tcp_forward()` and `cwist_proxy_udp_forward()` relay raw TCP/UDP traffic (e.g. Redis, NATS, DNS). `cwist_proxy_listen()` blocks until graceful shutdown (`0` on clean exit, `-1` if nothing is registered or binding fails). `cwist_proxy_reset()` clears all rules and restores default settings when not serving.

## Example

```c
#include <cwist/net/redis/cwist_redis.h>
#include <stdio.h>

int main(void) {
    cwist_redis_pool_t *pool = cwist_redis_pool_create("127.0.0.1", 6379, 4);
    if (!pool) return 1;

    const void *argv[] = { "PING" };
    const size_t lens[] = { 4 };
    cwist_redis_reply_t *reply = NULL;
    cwist_error_t err = cwist_redis_pool_command_argv_reply_timeout(
        pool, 1, argv, lens, 1000, &reply);
    if (err.error.err_i16 == 0 && reply) {
        printf("Redis reply (%c): %s\n", reply->type, reply->str ? reply->str : "");
    }
    cwist_redis_reply_free(reply);
    cwist_redis_pool_destroy(pool);
    return 0;
}
```
