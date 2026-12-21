/**
 * @file cwist_nats.h
 * @brief NATS client interface.
 */

#ifndef __CWIST_NATS_H__
#define __CWIST_NATS_H__

#include <cwist/sys/err/cwist_err.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct cwist_nats cwist_nats_t;

typedef struct __natsConnection natsConnection;

typedef void (*cwist_nats_msg_cb)(const char *subject, const char *data, size_t len, void *ctx);

/**
 * @brief Connect to a NATS server.
 */
cwist_error_t cwist_nats_connect(cwist_nats_t **nats, const char *url);

/**
 * @brief Subscribe to a subject.
 *
 * A handle supports one subscription. A second attempt returns an error and
 * leaves the existing subscription and callback unchanged.
 */
cwist_error_t cwist_nats_subscribe(cwist_nats_t *nats, const char *subject, cwist_nats_msg_cb cb,
                                   void *ctx);

/**
 * @brief Publish a string message.
 */
cwist_error_t cwist_nats_publish_string(cwist_nats_t *nats, const char *subject, const char *data);

/**
 * @brief Publish a binary payload without forcing a blocking per-message flush RTT.
 *
 * Call cwist_nats_flush() explicitly when batch delivery confirmation is needed.
 */
cwist_error_t cwist_nats_publish_bytes(cwist_nats_t *nc, const char *subject, const void *data,
                                       size_t len);

/**
 * @brief Flush buffered outgoing NATS messages with an optional timeout in milliseconds.
 *
 * A @p timeout_ms of 0 uses the library default flush timeout; negative values return
 * CWIST_ERROR_INVALID_PARAM.
 */
cwist_error_t cwist_nats_flush(cwist_nats_t *nc, int timeout_ms);

/**
 * @brief Unsubscribe and cleanly destroy the active subscription on @p nc.
 *
 * Waits until any in-flight message callback returns before destroying the subscription.
 * Calling on a handle with no active subscription is a no-op returning 0.
 * Do not call from inside the message callback.
 */
cwist_error_t cwist_nats_unsubscribe(cwist_nats_t *nc);

/**
 * @brief Dispatch incoming messages.
 */
void cwist_nats_dispatch(cwist_nats_t *nats);

/**
 * @brief Disconnect and destroy the NATS handle.
 *
 * Waits until an in-flight message callback has returned, so the callback
 * never runs after this function returns. Do not call it from inside the
 * message callback.
 */
void cwist_nats_destroy(cwist_nats_t *nats);

/**
 * @brief Borrow the underlying cnats connection.
 *
 * Supported since v3.8. Used by opt-in extensions built on top of the bundled
 * cnats client (e.g. the durable job queue's JetStream backend). Ownership
 * stays with the cwist_nats_t handle; do not destroy the returned connection.
 */
natsConnection *cwist_nats_native(cwist_nats_t *nats);

#ifdef __cplusplus
}
#endif

#endif
