/**
 * @file healthz.h
 * @brief Standardised readiness and liveness probing for CWIST.
 *
 * Provides a cwist_app_healthz endpoint that reports the aggregated
 * health of dependent subsystems (database, io_uring backend, memory).
 */

#ifndef __CWIST_HEALTHZ_H__
#define __CWIST_HEALTHZ_H__

#include <cwist/net/http/http.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* -------------------------------------------------------------------------
 * Probe types
 * ---------------------------------------------------------------------- */

/** @brief Classification of a subsystem health check. */
typedef enum cwist_health_status {
    CWIST_HEALTH_OK,       /**< Subsystem is healthy. */
    CWIST_HEALTH_DEGRADED, /**< Subsystem is functional but impaired. */
    CWIST_HEALTH_FAIL,     /**< Subsystem is down or unreachable. */
} cwist_health_status_t;

/** @brief Result of a single probe. */
typedef struct cwist_health_probe {
    const char *name;           /**< Probe name (e.g., "database"). */
    cwist_health_status_t status;
    const char *message;        /**< Human-readable detail (optional). */
} cwist_health_probe_t;

/** @brief User-provided probe callback. */
typedef cwist_health_probe_t (*cwist_health_probe_fn)(void *ctx);

/* -------------------------------------------------------------------------
 * Registry
 * ---------------------------------------------------------------------- */

/**
 * @brief Register a custom probe function.
 *
 * Probes are evaluated in registration order when /healthz is requested.
 *
 * @param name Probe name exposed in the JSON response.
 * @param fn   Probe callback.
 * @param ctx  Opaque context forwarded to @p fn.
 * @return true on success.
 */
bool cwist_healthz_register(const char *name, cwist_health_probe_fn fn, void *ctx);

/**
 * @brief Register a probe whose name is copied and whose context has a
 *        release hook.
 *
 * Like cwist_healthz_register(), with two differences: @p name is copied,
 * so it need not outlive the call, and @p destroy, when not NULL, is called
 * as `destroy(ctx)` exactly once when the registration ends:
 *
 * - cwist_healthz_unregister() removes the probe,
 * - a later cwist_healthz_register() or cwist_healthz_register_ex() call
 *   replaces the probe of the same name (also when it passes the same
 *   @p ctx again), or
 * - this call fails (false): @p name or @p fn is NULL, the registry already
 *   holds 16 probes, or memory runs out. The hook then runs before the call
 *   returns.
 *
 * The registry is process-wide and is never torn down, so a probe that is
 * still registered at exit is not released.
 *
 * Lifetime: the hook does not run while a cwist_healthz_run() (or
 * cwist_app_healthz()) that started before the removal is still evaluating
 * probes. In that case it runs on the evaluating thread once its probe
 * calls are done, which can be after cwist_healthz_unregister() returned.
 * Otherwise it runs on the thread that removes or replaces the probe.
 *
 * Strings in the probe result: the `name` and `message` of the returned
 * cwist_health_probe_t are not copied. cwist_healthz_run() hands them to its
 * caller, and cwist_app_healthz() reads them while it renders the JSON body,
 * after every probe has run and after the context may have been released.
 * Return string literals, or storage that stays valid until the same thread
 * evaluates the probe again (a thread-local buffer, for example). Do not
 * return pointers into @p ctx storage that @p destroy frees.
 *
 * Thread safety: may be called from any thread, concurrently with
 * evaluations. @p fn can run on several threads at once and @p destroy can
 * run on any of them, so @p ctx needs its own synchronization.
 *
 * @param name    Probe name; copied.
 * @param fn      Probe callback.
 * @param ctx     Opaque context forwarded to @p fn; may be NULL.
 * @param destroy Releases @p ctx; may be NULL (the caller keeps ownership).
 * @return true on success.
 */
bool cwist_healthz_register_ex(const char *name, cwist_health_probe_fn fn, void *ctx,
                               void (*destroy)(void *ctx));

/**
 * @brief Unregister a previously registered probe.
 *
 * A probe registered with cwist_healthz_register_ex() has its release hook
 * run, see there for when.
 */
void cwist_healthz_unregister(const char *name);

/**
 * @brief Evaluate all probes and return the aggregate status.
 *
 * @param out_probes     [out] Array of probe results (caller provides storage).
 * @param max_probes     Capacity of @p out_probes.
 * @param out_count      [out] Number of probes written.
 * @param out_overall    [out] OK only if every probe is OK; FAIL if any probe is FAIL;
 *                       otherwise DEGRADED.
 */
void cwist_healthz_run(cwist_health_probe_t *out_probes, size_t max_probes, size_t *out_count,
                       cwist_health_status_t *out_overall);

/* -------------------------------------------------------------------------
 * HTTP integration
 * ---------------------------------------------------------------------- */

/**
 * @brief Populate an HTTP response with the healthz JSON payload.
 *
 * Status mapping:
 *  - 200 OK       when overall == CWIST_HEALTH_OK
 *  - 503 Service Unavailable when overall == CWIST_HEALTH_FAIL or DEGRADED
 *
 * JSON shape:
 * @code
 * {"status":"ok","probes":[{"name":"database","status":"ok"},...]}
 * @endcode
 *
 * @param res Response to populate.
 */
void cwist_app_healthz(cwist_http_response *res);

/**
 * @brief Register built-in health check routes on an application.
 *
 * Adds /healthz, /live, and /ready GET routes.
 *
 * @param app Application to register routes on.
 */
void cwist_app_enable_healthz(struct cwist_app *app);

#ifdef __cplusplus
}
#endif

#endif /* __CWIST_HEALTHZ_H__ */
