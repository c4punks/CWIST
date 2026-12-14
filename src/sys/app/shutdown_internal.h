/**
 * @file shutdown_internal.h
 * @brief Internal shutdown hooks shared by the server loops (not public API).
 */
#ifndef CWIST_SHUTDOWN_INTERNAL_H
#define CWIST_SHUTDOWN_INTERNAL_H

/**
 * @brief Descriptor that becomes readable once a graceful shutdown was
 * requested (cwist_shutdown_request(), SIGTERM, SIGINT).
 *
 * Blocking loops add it to their poll set so they notice the request at
 * once instead of at their next timeout. It stays readable until
 * cwist_shutdown_reset(); a loop that has acted on it must stop polling it.
 * Created on first use and kept for the life of the process.
 * @return The read side, or -1 when it cannot be created (or on platforms
 *         without processes); callers then rely on their own timeouts.
 */
int cwist_shutdown_wake_fd(void);

#endif
