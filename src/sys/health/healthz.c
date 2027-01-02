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
    int flags;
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
                            cwist_healthz_hold_t *hold, int flags) {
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
        g_entries[slot].flags = flags;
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
    return healthz_install(name, fn, ctx, NULL, CWIST_HEALTHZ_ALL);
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
    if (!healthz_install(name, fn, ctx, hold, CWIST_HEALTHZ_ALL)) {
        healthz_hold_finish(hold); /* runs destroy */
        return false;
    }
    return true;
}

static cwist_error_t healthz_err(int16_t code) {
    cwist_error_t err = make_error(CWIST_ERR_INT16);
    err.error.err_i16 = code;
    return err;
}

cwist_error_t cwist_healthz_add_probe_ex(cwist_healthz_t *hz, const char *name,
                                         cwist_healthz_probe_fn fn, void *user_data, int flags) {
    if (hz != NULL || !name || !*name || !fn || (flags & CWIST_HEALTHZ_ALL) == 0 ||
        (flags & ~CWIST_HEALTHZ_ALL) != 0)
        return healthz_err(CWIST_ERROR_INVALID_PARAM);

    cwist_healthz_hold_t *hold = (cwist_healthz_hold_t *)cwist_alloc(sizeof(*hold));
    char *copy = hold ? cwist_strdup(name) : NULL;
    if (!copy) {
        cwist_free(hold);
        return healthz_err(CWIST_ERROR_NOMEM);
    }
    hold->name = copy;
    hold->ctx = user_data;
    hold->destroy = NULL;
    hold->refs = 1;
    if (cwist_full_gc_enabled()) {
        cwist_gc_scope_disown(hold);
        cwist_gc_scope_disown(copy);
    }
    if (!healthz_install(name, fn, user_data, hold, flags)) {
        healthz_hold_finish(hold);
        return healthz_err(CWIST_FAILURE);
    }
    return healthz_err(CWIST_SUCCESS);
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

/* One evaluation of the registry. Until healthz_release() the entries stay
 * pinned, so the names and contexts of cwist_healthz_register_ex() stay valid.
 * The name of an entry without a hold is a copy: its owner may free the
 * original as soon as the probe is unregistered. */
typedef struct healthz_evaluation {
    cwist_healthz_entry_t entries[CWIST_HEALTHZ_MAX_PROBES];
    cwist_health_probe_t probes[CWIST_HEALTHZ_MAX_PROBES];
    size_t count;
    cwist_health_status_t overall;
} healthz_evaluation;

/**
 * @brief Run the active probes of the given kinds and aggregate their results.
 *
 * Probes are evaluated in registration order. The overall status is FAIL if
 * any probe reports FAIL, DEGRADED if at least one reports DEGRADED and none
 * report FAIL, and OK otherwise.
 *
 * @param kind_mask Kinds to run, CWIST_HEALTHZ_LIVENESS and/or _READINESS.
 * @param run Receives the results; finish it with healthz_release().
 */
static void healthz_evaluate(int kind_mask, healthz_evaluation *run) {
    run->count = 0;
    run->overall = CWIST_HEALTH_OK;

    pthread_mutex_lock(&g_entries_lock);
    for (int i = 0; i < g_entry_count; ++i) {
        if (g_entries[i].active && (g_entries[i].flags & kind_mask) != 0) {
            if (g_entries[i].hold) g_entries[i].hold->refs++;
            cwist_healthz_entry_t *entry = &run->entries[run->count++];
            *entry = g_entries[i];
            if (!entry->hold) entry->name = cwist_strdup(entry->name);
        }
    }
    pthread_mutex_unlock(&g_entries_lock);

    for (size_t i = 0; i < run->count; ++i) {
        cwist_health_probe_t r = run->entries[i].fn(run->entries[i].ctx);
        run->probes[i] = r;
        if (r.status == CWIST_HEALTH_FAIL)
            run->overall = CWIST_HEALTH_FAIL;
        else if (r.status == CWIST_HEALTH_DEGRADED && run->overall == CWIST_HEALTH_OK)
            run->overall = CWIST_HEALTH_DEGRADED;
    }
}

/* Unpin the entries. A probe unregistered or replaced meanwhile is released here. */
static void healthz_release(const healthz_evaluation *run) {
    cwist_healthz_hold_t *done[CWIST_HEALTHZ_MAX_PROBES];
    size_t done_count = 0;
    pthread_mutex_lock(&g_entries_lock);
    for (size_t i = 0; i < run->count; ++i) {
        cwist_healthz_hold_t *hold = healthz_hold_unref_locked(run->entries[i].hold);
        if (hold) done[done_count++] = hold;
    }
    pthread_mutex_unlock(&g_entries_lock);
    for (size_t i = 0; i < done_count; ++i) healthz_hold_finish(done[i]);
    for (size_t i = 0; i < run->count; ++i) {
        if (!run->entries[i].hold) cwist_free((char *)run->entries[i].name);
    }
}

void cwist_healthz_run(cwist_health_probe_t *out_probes, size_t max_probes, size_t *out_count,
                       cwist_health_status_t *out_overall) {
    healthz_evaluation run;
    healthz_evaluate(CWIST_HEALTHZ_ALL, &run);
    for (size_t i = 0; out_probes && i < run.count && i < max_probes; ++i) {
        out_probes[i] = run.probes[i];
    }
    healthz_release(&run);
    if (out_count) *out_count = run.count;
    if (out_overall) *out_overall = run.overall;
}

/* Evaluate the probes of @p kind_mask and render the JSON summary. A probe that
 * returns no name is shown with the one it was registered with. Returns NULL
 * when memory runs out; the caller destroys the builder. */
static cwist_json_builder *healthz_render(int kind_mask, cwist_health_status_t *out_overall) {
    healthz_evaluation run;
    healthz_evaluate(kind_mask, &run);
    *out_overall = run.overall;

    cwist_json_builder *jb = cwist_json_builder_create();
    if (jb) {
        cwist_json_begin_object(jb);
        cwist_json_add_string(jb, "status", status_str(run.overall));
        cwist_json_begin_array(jb, "probes");
        for (size_t i = 0; i < run.count; ++i) {
            const cwist_health_probe_t *probe = &run.probes[i];
            cwist_json_begin_object(jb);
            cwist_json_add_string(jb, "name", probe->name ? probe->name : run.entries[i].name);
            cwist_json_add_string(jb, "status", status_str(probe->status));
            if (probe->message) cwist_json_add_string(jb, "message", probe->message);
            cwist_json_end_object(jb);
        }
        cwist_json_end_array(jb);
        cwist_json_end_object(jb);
    }
    healthz_release(&run);
    return jb;
}

bool cwist_healthz_check_kind(cwist_healthz_t *hz, int kind, char *out_json, size_t out_cap) {
    if (hz != NULL || (kind & CWIST_HEALTHZ_ALL) == 0 || (kind & ~CWIST_HEALTHZ_ALL) != 0) {
        if (out_json && out_cap > 0) out_json[0] = '\0';
        return false;
    }

    if (!out_json || out_cap == 0) {
        healthz_evaluation run;
        healthz_evaluate(kind, &run);
        healthz_release(&run);
        return run.overall == CWIST_HEALTH_OK;
    }

    cwist_health_status_t overall = CWIST_HEALTH_OK;
    cwist_json_builder *jb = healthz_render(kind, &overall);
    const char *json = jb ? cwist_json_get_raw(jb) : NULL;
    size_t jlen = json ? strlen(json) : 0;
    bool fits = json && jlen < out_cap;
    if (fits) {
        memcpy(out_json, json, jlen + 1);
    } else {
        out_json[0] = '\0';
    }
    cwist_json_builder_destroy(jb);
    return fits && overall == CWIST_HEALTH_OK;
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

    cwist_health_status_t overall = CWIST_HEALTH_OK;
    cwist_json_builder *jb = healthz_render(CWIST_HEALTHZ_ALL, &overall);
    if (!jb) {
        res->status_code = CWIST_HTTP_INTERNAL_ERROR;
        cwist_sstring_assign(res->body, "health render failed");
        return;
    }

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
