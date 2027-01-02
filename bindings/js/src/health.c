/**
 * @file health.c
 * @brief Health probes that report a status set by JavaScript.
 */
#include <pthread.h>
#include <stdatomic.h>

#include "util.h"

/* CWIST reads the name of a probe on its own threads, also shortly after the
 * probe was removed. So a probe is never freed, and its name is used again. */
typedef struct js_probe {
    struct js_probe *next;
    bool registered;
    atomic_int status; /* cwist_health_status_t */
    char name[];
} js_probe;

static js_probe *g_probes;
static pthread_mutex_t g_probes_lock = PTHREAD_MUTEX_INITIALIZER;

static cwist_health_probe_t run_probe(void *ctx) {
    js_probe *p = (js_probe *)ctx;
    return (cwist_health_probe_t){p->name, (cwist_health_status_t)atomic_load(&p->status), NULL};
}

/* With @p created, adds the probe when there is none and tells whether it did. */
static js_probe *find_probe(const char *name, bool *created) {
    js_probe *p = g_probes;
    while (p && strcmp(p->name, name) != 0) p = p->next;
    if (!p && created) {
        size_t size = strlen(name) + 1;
        p = calloc(1, sizeof(*p) + size);
        if (!p) return NULL;
        memcpy(p->name, name, size);
        p->next = g_probes;
        g_probes = p;
        *created = true;
    }
    return p;
}

/* setHealth(name, status) -> false when CWIST cannot take another probe. */
static napi_value set_health(napi_env env, napi_callback_info info) {
    napi_value argv[2], out;
    int32_t status = 0;
    if (!get_args(env, info, 2, argv)) return NULL;
    NAPI_OK(env, napi_get_value_int32(env, argv[1], &status));
    char *name = get_text(env, argv[0]);
    if (!name) return NULL;
    pthread_mutex_lock(&g_probes_lock);
    bool created = false;
    js_probe *p = find_probe(name, &created);
    if (p) {
        atomic_store(&p->status, status);
        if (!p->registered) p->registered = cwist_healthz_register(p->name, run_probe, p);
    }
    bool ok = p && p->registered;
    if (p && !ok && created) {
        /* CWIST never got to know this one. */
        g_probes = p->next;
        free(p);
    }
    pthread_mutex_unlock(&g_probes_lock);
    free(name);
    NAPI_OK(env, napi_get_boolean(env, ok, &out));
    return out;
}

/* deleteHealth(name) -> whether it was set */
static napi_value delete_health(napi_env env, napi_callback_info info) {
    napi_value argv[1], out;
    if (!get_args(env, info, 1, argv)) return NULL;
    char *name = get_text(env, argv[0]);
    if (!name) return NULL;
    pthread_mutex_lock(&g_probes_lock);
    js_probe *p = find_probe(name, NULL);
    bool found = p && p->registered;
    if (found) {
        cwist_healthz_unregister(p->name);
        p->registered = false;
    }
    pthread_mutex_unlock(&g_probes_lock);
    free(name);
    NAPI_OK(env, napi_get_boolean(env, found, &out));
    return out;
}

bool register_health(napi_env env, napi_value exports) {
    const napi_property_descriptor functions[] = {
        {"setHealth", NULL, set_health, NULL, NULL, NULL, napi_enumerable, NULL},
        {"deleteHealth", NULL, delete_health, NULL, NULL, NULL, napi_enumerable, NULL},
    };
    return define_functions(env, exports, functions, sizeof(functions) / sizeof(functions[0]));
}
