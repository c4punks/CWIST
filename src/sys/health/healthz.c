/**
 * @file healthz.c
 * @brief Health probe registry and JSON endpoint generation.
 */

#include <cwist/sys/health/healthz.h>
#include <cwist/core/utils/json_builder.h>
#include <cwist/core/sstring/sstring.h>
#include <cwist/core/mem/alloc.h>
#include <cwist/core/mem/gc.h>
#include <string.h>
#include <stdio.h>
#include <pthread.h>

/* -------------------------------------------------------------------------
 * Internal probe registry
 * ---------------------------------------------------------------------- */

#define CWIST_HEALTHZ_MAX_PROBES 16

/* State of a cwist_healthz_register_ex() registration: the copied name and
 * the context with its release hook. refs counts the registry slot plus
 * every cwist_healthz_run() that snapshotted the entry and has not finished
 * calling it, so the hook never runs under a probe that is still executing. */
typedef struct cwist_healthz_hold {
    char *name;
    void *ctx;
    void (*destroy)(void *ctx);
    int refs; /* guarded by g_entries_lock */
} cwist_healthz_hold_t;

typedef struct cwist_healthz_entry {
    const char *name;
    cwist_health_probe_fn fn;
    void *ctx;
    bool active;
    cwist_healthz_hold_t *hold; /* NULL for a cwist_healthz_register() entry */
} cwist_healthz_entry_t;

static cwist_healthz_entry_t g_entries[CWIST_HEALTHZ_MAX_PROBES];
static int g_entry_count = 0;
static pthread_mutex_t g_entries_lock = PTHREAD_MUTEX_INITIALIZER;

/* Drop one reference with g_entries_lock held. Returns the hold when that
 * was the last one; the caller finishes it with healthz_hold_finish() after
 * unlocking, so the hook never runs under the registry lock. */
static cwist_healthz_hold_t *healthz_hold_unref_locked(cwist_healthz_hold_t *hold) {
    if (!hold || --hold->refs > 0) return NULL;
    return hold;
}

static void healthz_hold_finish(cwist_healthz_hold_t *hold) {
    if (!hold) return;
    if (hold->destroy) hold->destroy(hold->ctx);
    cwist_free(hold->name);
    cwist_free(hold);
}

/* -------------------------------------------------------------------------
 * Registration
 * ---------------------------------------------------------------------- */

/* Install a probe. @p hold is NULL for a caller-owned name and context;
 * otherwise it carries the copied name and takes the registry's reference.
 * On failure the caller still owns @p hold. */
static bool healthz_install(const char *name, cwist_health_probe_fn fn, void *ctx,
                            cwist_healthz_hold_t *hold) {
    cwist_healthz_hold_t *replaced = NULL;
    bool ok = true;
    int slot = -1;

    pthread_mutex_lock(&g_entries_lock);
    for (int i = 0; i < g_entry_count; ++i) {
        if (g_entries[i].active) {
            if (strcmp(g_entries[i].name, name) == 0) {
                /* Same name: replace in place, keeping its position. */
                replaced = healthz_hold_unref_locked(g_entries[i].hold);
                slot = i;
                break;
            }
        } else if (slot == -1) {
            slot = i;
        }
    }
    if (slot == -1) {
        if (g_entry_count >= CWIST_HEALTHZ_MAX_PROBES)
            ok = false;
        else
            slot = g_entry_count++;
    }
    if (ok) {
        g_entries[slot].name = hold ? hold->name : name;
        g_entries[slot].fn = fn;
        g_entries[slot].ctx = ctx;
        g_entries[slot].hold = hold;
        g_entries[slot].active = true;
    }
    pthread_mutex_unlock(&g_entries_lock);
    healthz_hold_finish(replaced);
    return ok;
}

/**
 * @brief Register or update a health probe.
 *
 * If a probe with the same name is already active, its function and context
 * are replaced in place. Otherwise the probe is appended to the registry.
 *
 * @param name Probe name; must be non-NULL and outlive the registration.
 * @param fn Probe function; must be non-NULL.
 * @param ctx Opaque context passed to @p fn on each evaluation.
 * @return true on success, false if @p name or @p fn is NULL or the registry
 *         is full.
 */
bool cwist_healthz_register(const char *name, cwist_health_probe_fn fn, void *ctx) {
    if (!name || !fn) return false;
    return healthz_install(name, fn, ctx, NULL);
}

bool cwist_healthz_register_ex(const char *name, cwist_health_probe_fn fn, void *ctx,
                               void (*destroy)(void *ctx)) {
    cwist_healthz_hold_t *hold =
        (name && fn) ? (cwist_healthz_hold_t *)cwist_alloc(sizeof(*hold)) : NULL;
    char *copy = hold ? cwist_strdup(name) : NULL;
    if (!copy) {
        cwist_free(hold);
        if (destroy) destroy(ctx);
        return false;
    }
    hold->name = copy;
    hold->ctx = ctx;
    hold->destroy = destroy;
    hold->refs = 1;
    if (cwist_full_gc_enabled()) {
        cwist_gc_scope_disown(hold);
        cwist_gc_scope_disown(copy);
    }
    if (!healthz_install(name, fn, ctx, hold)) {
        healthz_hold_finish(hold); /* runs destroy */
        return false;
    }
    return true;
}

/**
 * @brief Deactivate a registered health probe.
 *
 * Marks every active entry with the given name as inactive; inactive entries
 * are skipped by @ref cwist_healthz_run and their slots may be reused by
 * @ref cwist_healthz_register. A cwist_healthz_register_ex() entry drops its
 * registry reference, which runs its release hook unless an evaluation is
 * still using the probe.
 *
 * @param name Probe name to remove; NULL is a no-op.
 */
void cwist_healthz_unregister(const char *name) {
    if (!name) return;
    cwist_healthz_hold_t *done[CWIST_HEALTHZ_MAX_PROBES];
    size_t done_count = 0;
    pthread_mutex_lock(&g_entries_lock);
    for (int i = 0; i < g_entry_count; ++i) {
        if (g_entries[i].active && strcmp(g_entries[i].name, name) == 0) {
            g_entries[i].active = false;
            if (g_entries[i].hold) {
                cwist_healthz_hold_t *hold = healthz_hold_unref_locked(g_entries[i].hold);
                /* The copied name goes with the hold: do not leave it dangling. */
                g_entries[i].hold = NULL;
                g_entries[i].name = "";
                if (hold) done[done_count++] = hold;
            }
        }
    }
    pthread_mutex_unlock(&g_entries_lock);
    for (size_t i = 0; i < done_count; ++i) healthz_hold_finish(done[i]);
}

/* -------------------------------------------------------------------------
 * Evaluation
 * ---------------------------------------------------------------------- */

/**
 * @brief Map a health status enum to its JSON string representation.
 *
 * @param s Health status value.
 * @return "ok", "degraded", "fail", or "unknown" for unrecognized values.
 */
static const char *status_str(cwist_health_status_t s) {
    switch (s) {
        case CWIST_HEALTH_OK: return "ok";
        case CWIST_HEALTH_DEGRADED: return "degraded";
        case CWIST_HEALTH_FAIL: return "fail";
        default: return "unknown";
    }
}

/**
 * @brief Run all active probes and aggregate their results.
 *
 * Probes are evaluated in registration order. The overall status is FAIL if
 * any probe reports FAIL, DEGRADED if at least one reports DEGRADED and none
 * report FAIL, and OK otherwise.
 *
 * @param out_probes Optional array receiving per-probe results; at most
 *        @p max_probes entries are written.
 * @param max_probes Capacity of @p out_probes.
 * @param out_count Optional output receiving the number of active probes
 *        evaluated.
 * @param out_overall Optional output receiving the aggregated status.
 */
void cwist_healthz_run(cwist_health_probe_t *out_probes, size_t max_probes, size_t *out_count,
                       cwist_health_status_t *out_overall) {
    cwist_healthz_entry_t entries[CWIST_HEALTHZ_MAX_PROBES];
    size_t count = 0;
    cwist_health_status_t overall = CWIST_HEALTH_OK;

    pthread_mutex_lock(&g_entries_lock);
    for (int i = 0; i < g_entry_count; ++i) {
        if (g_entries[i].active) {
            /* Pin the context of a cwist_healthz_register_ex() probe until
             * it has been called below. */
            if (g_entries[i].hold) g_entries[i].hold->refs++;
            entries[count++] = g_entries[i];
        }
    }
    pthread_mutex_unlock(&g_entries_lock);

    for (size_t i = 0; i < count; ++i) {
        cwist_health_probe_t r = entries[i].fn(entries[i].ctx);
        if (out_probes && i < max_probes) out_probes[i] = r;
        if (r.status == CWIST_HEALTH_FAIL)
            overall = CWIST_HEALTH_FAIL;
        else if (r.status == CWIST_HEALTH_DEGRADED && overall == CWIST_HEALTH_OK)
            overall = CWIST_HEALTH_DEGRADED;
    }

    cwist_healthz_hold_t *done[CWIST_HEALTHZ_MAX_PROBES];
    size_t done_count = 0;
    pthread_mutex_lock(&g_entries_lock);
    for (size_t i = 0; i < count; ++i) {
        cwist_healthz_hold_t *hold = healthz_hold_unref_locked(entries[i].hold);
        if (hold) done[done_count++] = hold;
    }
    pthread_mutex_unlock(&g_entries_lock);
    /* A probe unregistered or replaced while it ran is released here. */
    for (size_t i = 0; i < done_count; ++i) healthz_hold_finish(done[i]);

    if (out_count) *out_count = count;
    if (out_overall) *out_overall = overall;
}

/* -------------------------------------------------------------------------
 * HTTP response helper
 * ---------------------------------------------------------------------- */

/**
 * @brief Serve the /healthz HTTP endpoint as a JSON response.
 *
 * Runs all registered probes and writes a JSON body with an overall "status"
 * field and a "probes" array of per-probe name, status, and optional message.
 * The response Content-Type is set to application/json.
 *
 * @param res Response to fill; NULL is a no-op. The body and headers are
 *        (re)assigned on success.
 */
void cwist_app_healthz(cwist_http_response *res) {
    if (!res) return;

    cwist_health_probe_t probes[CWIST_HEALTHZ_MAX_PROBES];
    size_t count = 0;
    cwist_health_status_t overall = CWIST_HEALTH_OK;
    cwist_healthz_run(probes, CWIST_HEALTHZ_MAX_PROBES, &count, &overall);

    cwist_json_builder *jb = cwist_json_builder_create();
    if (!jb) {
        res->status_code = CWIST_HTTP_INTERNAL_ERROR;
        cwist_sstring_assign(res->body, "health render failed");
        return;
    }
    cwist_json_begin_object(jb);
    cwist_json_add_string(jb, "status", status_str(overall));
    cwist_json_begin_array(jb, "probes");
    for (size_t i = 0; i < count; ++i) {
        cwist_json_begin_object(jb);
        cwist_json_add_string(jb, "name", probes[i].name);
        cwist_json_add_string(jb, "status", status_str(probes[i].status));
        if (probes[i].message) {
            cwist_json_add_string(jb, "message", probes[i].message);
        }
        cwist_json_end_object(jb);
    }
    cwist_json_end_array(jb);
    cwist_json_end_object(jb);

    const char *json = cwist_json_get_raw(jb);
    if (!json) {
        res->status_code = CWIST_HTTP_INTERNAL_ERROR;
        cwist_sstring_assign(res->body, "health render failed");
        cwist_json_builder_destroy(jb);
        return;
    }
    cwist_error_t body_err = cwist_sstring_assign(res->body, (char *)json);
    if (!cwist_error_is_ok(&body_err)) {
        cwist_error_dispose(&body_err);
        res->status_code = CWIST_HTTP_INTERNAL_ERROR;
        cwist_json_builder_destroy(jb);
        return;
    }
    cwist_error_dispose(&body_err);
    cwist_error_t header_err = cwist_http_header_add(&res->headers, "Content-Type", "application/json");
    if (!cwist_error_is_ok(&header_err)) {
        cwist_error_dispose(&header_err);
        res->status_code = CWIST_HTTP_INTERNAL_ERROR;
        cwist_json_builder_destroy(jb);
        return;
    }
    cwist_error_dispose(&header_err);

    switch (overall) {
        case CWIST_HEALTH_OK: res->status_code = CWIST_HTTP_OK; break;
        case CWIST_HEALTH_DEGRADED: res->status_code = CWIST_HTTP_SERVICE_UNAVAILABLE; break;
        case CWIST_HEALTH_FAIL: res->status_code = CWIST_HTTP_SERVICE_UNAVAILABLE; break;
        default: res->status_code = CWIST_HTTP_SERVICE_UNAVAILABLE; break;
    }
    cwist_json_builder_destroy(jb);
}
