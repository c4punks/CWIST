/**
 * @file cwist_redis.h
 * @brief Minimal in-tree Redis client (RESP2) with connection pooling.
 */

#ifndef __CWIST_REDIS_H__
#define __CWIST_REDIS_H__

#include <cwist/sys/err/cwist_err.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Single Redis connection handle.
 */
typedef struct cwist_redis cwist_redis_t;

/**
 * @brief Redis connection pool handle.
 */
typedef struct cwist_redis_pool cwist_redis_pool_t;

/**
 * @brief Pub/sub message callback.
 */
typedef void (*cwist_redis_msg_cb)(const char *channel, const char *message, void *ctx);

/**
 * @brief Open a TCP connection to a Redis server.
 *
 * @param host Hostname or IP address.
 * @param port TCP port.
 * @return Connection handle, or NULL on failure.
 */
cwist_redis_t *cwist_redis_connect(const char *host, int port);

/** Set the legacy connection send/receive timeout in milliseconds. */
int cwist_redis_set_timeout_ms(cwist_redis_t *r, int timeout_ms);

/**
 * @brief Close a Redis connection.
 */
void cwist_redis_close(cwist_redis_t *r);

/**
 * @brief Execute a Redis command given as text and return the reply value.
 *
 * @p cmd is either an inline command, words separated by spaces such as
 * "GET foo", or a complete RESP frame. CRLF is appended unless @p cmd
 * already ends in a newline; text that does is sent as written. An inline
 * command cannot carry binary data or values with spaces: use
 * cwist_redis_command_argv() for those.
 *
 * A Redis error reply is not a failure here: the call succeeds and @p out
 * is NULL, as for a nil or array reply. Use cwist_redis_command_argv_reply()
 * to see the error text.
 *
 * @param r        Connection.
 * @param cmd      Inline command text (e.g. "GET foo") or a RESP frame.
 * @param out      If non-NULL and the reply is a string or integer, receives
 *                 a heap copy; NULL otherwise. Caller frees with
 *                 cwist_free().
 * @return err_i16 == 0 on success, or a negative errno: -EINVAL for a NULL
 *         argument or an empty or blank command, -ENOMEM, -EIO on a
 *         transport failure or malformed reply.
 */
cwist_error_t cwist_redis_command(cwist_redis_t *r, const char *cmd, char **out);

/** Execute a binary-safe Redis command expressed as explicit arguments.
 * Reply strings are allocated with cwist_alloc() and may contain NUL bytes;
 * use @p out_len to obtain their exact length. */
cwist_error_t cwist_redis_command_argv(cwist_redis_t *r, size_t argc, const void *const *argv,
                                       const size_t *argv_lens, char **out, size_t *out_len);

/** Authenticate/select a logical Redis database on this connection.
 *
 * @warning AUTH uses plaintext RESP. Non-loopback peers are rejected unless
 * CWIST_REDIS_ALLOW_INSECURE_AUTH=1 is explicitly set for a trusted tunnel.
 * Connect uses a 5-second deadline; legacy I/O defaults to 30 seconds and can
 * be changed with cwist_redis_set_timeout_ms().
 *
 * A Redis error reply (wrong credentials, bad index) is a failure (-EPROTO).
 * The same holds for the other typed helpers below (GET, SET, SETEX, DEL,
 * EXPIRE, PUBLISH); only cwist_redis_command() and cwist_redis_command_argv()
 * keep the legacy form, success with a NULL value. */
cwist_error_t cwist_redis_auth(cwist_redis_t *r, const char *username, const char *password);
cwist_error_t cwist_redis_select(cwist_redis_t *r, unsigned int database);

/** Parsed RESP2 reply tree.
 *
 * Supported since v3.8. Returned by cwist_redis_command_argv_reply(). @p type
 * is the RESP type byte: '+', '-', ':', '$', '*'. For '-', @p str holds the
 * error text and the command reports failure. For ':' and '$', @p str is the
 * textual value (always NUL-terminated; use @p len for exact bulk length) and
 * @p integer holds the parsed number. For '*', @p element/@p elements hold
 * children.
 */
typedef struct cwist_redis_reply {
    int type;
    char *str;
    size_t len;
    long long integer;
    struct cwist_redis_reply **element;
    size_t elements;
} cwist_redis_reply_t;

/** Execute a binary-safe command and return the full parsed reply tree.
 *
 * Required for array-reply commands such as XREADGROUP/XAUTOCLAIM. On success
 * *@p reply is set (free with cwist_redis_reply_free()); on a Redis '-' error
 * the tree still describes the error but the returned error code is non-zero. */
cwist_error_t cwist_redis_command_argv_reply(cwist_redis_t *r, size_t argc, const void *const *argv,
                                             const size_t *argv_lens, cwist_redis_reply_t **reply);

/** Release a reply tree returned by cwist_redis_command_argv_reply(). */
void cwist_redis_reply_free(cwist_redis_reply_t *reply);

/**
 * @brief Convenience commands.
 * @{ */
cwist_error_t cwist_redis_get(cwist_redis_t *r, const char *key, char **out_value);
cwist_error_t cwist_redis_set(cwist_redis_t *r, const char *key, const char *value);
cwist_error_t cwist_redis_setex(cwist_redis_t *r, const char *key, const char *value, int seconds);
cwist_error_t cwist_redis_del(cwist_redis_t *r, const char *key);
cwist_error_t cwist_redis_expire(cwist_redis_t *r, const char *key, int seconds);
cwist_error_t cwist_redis_publish(cwist_redis_t *r, const char *channel, const char *message);
/** @} */

/**
 * @brief Subscribe to channels on a dedicated connection.
 *
 * This call blocks the current thread and invokes @p cb for each message.
 * Use it inside a background thread. To stop, call cwist_redis_close() from
 * another thread, or from @p cb itself: the read loop exits and the handle
 * is freed once the loop has left it. Do not use @p r after that call.
 *
 * @param r         Connection. Must not be shared with other commands.
 * @param channels  NULL-terminated array of channel names.
 * @param cb        Message callback.
 * @param ctx       User context forwarded to callback.
 * @return 0 when stopped cleanly, -1 on error.
 */
cwist_error_t cwist_redis_subscribe(cwist_redis_t *r, const char **channels, cwist_redis_msg_cb cb,
                                    void *ctx);

/**
 * @brief Create a Redis connection pool.
 *
 * @param host      Redis host.
 * @param port      Redis port.
 * @param max_conns Maximum connections in pool.
 * @return Pool handle, or NULL on failure.
 */
cwist_redis_pool_t *cwist_redis_pool_create(const char *host, int port, size_t max_conns);

/**
 * @brief Destroy the pool and close all connections.
 */
void cwist_redis_pool_destroy(cwist_redis_pool_t *pool);

/**
 * @brief Pooled convenience commands.
 * @{ */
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
/** @} */

#ifdef __cplusplus
}
#endif

#endif /* __CWIST_REDIS_H__ */
