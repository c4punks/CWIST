/**
 * @file platform.c
 * @brief Metrics, config, logger, sys info, color/CSS helpers, GraphQL, and
 *        Protobuf zigzag helpers.
 */
#include "util.h"

static const napi_type_tag TAG_CONFIG = {0x86b91885cb96cdb9ULL, 0xd90f5053d630fb66ULL};
static const napi_type_tag TAG_LOGGER = {0xd42eff96ed061ca0ULL, 0x141e348262409e1aULL};
static const napi_type_tag TAG_GQL_SCHEMA = {0xdfa07c730a6410b9ULL, 0x51edf4e3081448a9ULL};

/* --- Metrics -------------------------------------------------------------- */

static bool check_metric_id(napi_env env, int32_t id) {
    if (id < 0 || id >= (int32_t)CWIST_METRIC_COUNT) {
        napi_throw_range_error(env, NULL, "metric id out of range");
        return false;
    }
    return true;
}

/* metricsRenderPrometheus() -> string */
static napi_value metrics_render_prometheus(napi_env env, napi_callback_info info) {
    (void)info;
    napi_value out = NULL;
    cwist_metrics_registry_t *reg = cwist_metrics_registry();
    if (!reg) return throw_error(env, "cwist_metrics_registry failed");
    char *text = cwist_metrics_render_prometheus(reg);
    if (!text) return throw_error(env, "cwist_metrics_render_prometheus failed");
    napi_status st = napi_create_string_utf8(env, text, NAPI_AUTO_LENGTH, &out);
    free(text);
    if (st != napi_ok) return throw_error(env, "cwist: cannot create metrics string");
    return out;
}

/* metricsReset() -> undefined */
static napi_value metrics_reset(napi_env env, napi_callback_info info) {
    (void)info;
    cwist_metrics_registry_t *reg = cwist_metrics_registry();
    if (!reg) return throw_error(env, "cwist_metrics_registry failed");
    cwist_metrics_reset(reg);
    return NULL;
}

/* metricInc(id) -> undefined */
static napi_value metric_inc(napi_env env, napi_callback_info info) {
    napi_value argv[1];
    int32_t id = 0;
    if (!get_args(env, info, 1, argv)) return NULL;
    NAPI_OK(env, napi_get_value_int32(env, argv[0], &id));
    if (!check_metric_id(env, id)) return NULL;
    cwist_metric_inc(cwist_metrics_registry(), (cwist_metric_id_t)id);
    return NULL;
}

/* metricAdd(id, delta) -> undefined */
static napi_value metric_add(napi_env env, napi_callback_info info) {
    napi_value argv[2];
    int32_t id = 0;
    int64_t delta = 0;
    if (!get_args(env, info, 2, argv)) return NULL;
    NAPI_OK(env, napi_get_value_int32(env, argv[0], &id));
    NAPI_OK(env, napi_get_value_int64(env, argv[1], &delta));
    if (!check_metric_id(env, id)) return NULL;
    if (delta < 0) {
        napi_throw_range_error(env, NULL, "delta must be non-negative");
        return NULL;
    }
    cwist_metric_add(cwist_metrics_registry(), (cwist_metric_id_t)id, (uintmax_t)delta);
    return NULL;
}

/* metricSet(id, value) -> undefined */
static napi_value metric_set(napi_env env, napi_callback_info info) {
    napi_value argv[2];
    int32_t id = 0;
    double value = 0.0;
    if (!get_args(env, info, 2, argv)) return NULL;
    NAPI_OK(env, napi_get_value_int32(env, argv[0], &id));
    NAPI_OK(env, napi_get_value_double(env, argv[1], &value));
    if (!check_metric_id(env, id)) return NULL;
    cwist_metric_set_f64(cwist_metrics_registry(), (cwist_metric_id_t)id, value);
    return NULL;
}

/* metricObserve(id, value) -> undefined */
static napi_value metric_observe(napi_env env, napi_callback_info info) {
    napi_value argv[2];
    int32_t id = 0;
    double value = 0.0;
    if (!get_args(env, info, 2, argv)) return NULL;
    NAPI_OK(env, napi_get_value_int32(env, argv[0], &id));
    NAPI_OK(env, napi_get_value_double(env, argv[1], &value));
    if (!check_metric_id(env, id)) return NULL;
    cwist_metric_observe_f64(cwist_metrics_registry(), (cwist_metric_id_t)id, value);
    return NULL;
}

/* metricLoad(id) -> BigInt */
static napi_value metric_load(napi_env env, napi_callback_info info) {
    napi_value argv[1], out;
    int32_t id = 0;
    if (!get_args(env, info, 1, argv)) return NULL;
    NAPI_OK(env, napi_get_value_int32(env, argv[0], &id));
    if (!check_metric_id(env, id)) return NULL;
    uintmax_t val = cwist_metric_load(cwist_metrics_registry(), (cwist_metric_id_t)id);
    NAPI_OK(env, napi_create_bigint_uint64(env, (uint64_t)val, &out));
    return out;
}

/* --- Config --------------------------------------------------------------- */

typedef struct js_config {
    cwist_config *cfg;
} js_config;

static void config_finalize(napi_env env, void *data, void *hint) {
    (void)env;
    (void)hint;
    js_config *c = (js_config *)data;
    if (c->cfg) {
        cwist_config_destroy(c->cfg);
        c->cfg = NULL;
    }
    free(c);
}

static cwist_config *require_config(napi_env env, napi_value value) {
    js_config *c = get_handle(env, value, &TAG_CONFIG);
    if (!c) return NULL;
    if (!c->cfg) {
        throw_error(env, "cwist: config is destroyed");
        return NULL;
    }
    return c->cfg;
}

/* configCreate() -> handle */
static napi_value config_create(napi_env env, napi_callback_info info) {
    (void)info;
    js_config *c = malloc(sizeof(*c));
    cwist_config *raw = c ? cwist_config_create() : NULL;
    if (!c || !raw) {
        free(c);
        return throw_error(env, "cwist_config_create failed");
    }
    c->cfg = raw;
    napi_value handle;
    if (make_handle(env, c, config_finalize, &TAG_CONFIG, &handle) != napi_ok) {
        cwist_config_destroy(raw);
        free(c);
        return throw_error(env, "cwist: cannot create config handle");
    }
    return handle;
}

/* configDestroy(handle) -> undefined */
static napi_value config_destroy(napi_env env, napi_callback_info info) {
    napi_value argv[1];
    if (!get_args(env, info, 1, argv)) return NULL;
    js_config *c = get_handle(env, argv[0], &TAG_CONFIG);
    if (!c) return NULL;
    if (c->cfg) {
        cwist_config_destroy(c->cfg);
        c->cfg = NULL;
    }
    return NULL;
}

/* configLoadEnv(handle, prefix) -> undefined */
static napi_value config_load_env(napi_env env, napi_callback_info info) {
    napi_value argv[2];
    if (!get_args(env, info, 2, argv)) return NULL;
    cwist_config *cfg = require_config(env, argv[0]);
    if (!cfg) return NULL;
    char *prefix = get_text(env, argv[1]);
    if (!prefix) return NULL;
    cwist_config_load_env(cfg, prefix[0] ? prefix : NULL);
    free(prefix);
    return NULL;
}

/* configLoadFile(handle, path) -> undefined */
static napi_value config_load_file(napi_env env, napi_callback_info info) {
    napi_value argv[2];
    if (!get_args(env, info, 2, argv)) return NULL;
    cwist_config *cfg = require_config(env, argv[0]);
    if (!cfg) return NULL;
    char *path = get_text(env, argv[1]);
    if (!path) return NULL;
    cwist_config_load_file(cfg, path);
    free(path);
    return NULL;
}

/* configGet(handle, key) -> string | null */
static napi_value config_get(napi_env env, napi_callback_info info) {
    napi_value argv[2], out = NULL;
    if (!get_args(env, info, 2, argv)) return NULL;
    cwist_config *cfg = require_config(env, argv[0]);
    if (!cfg) return NULL;
    char *key = get_text(env, argv[1]);
    if (!key) return NULL;
    const char *val = cwist_config_get(cfg, key);
    free(key);
    if (val) {
        NAPI_OK(env, napi_create_string_utf8(env, val, NAPI_AUTO_LENGTH, &out));
    } else {
        NAPI_OK(env, napi_get_null(env, &out));
    }
    return out;
}

/* configGetInt(handle, key, defaultVal) -> number */
static napi_value config_get_int(napi_env env, napi_callback_info info) {
    napi_value argv[3], out;
    int32_t default_val = 0;
    if (!get_args(env, info, 3, argv)) return NULL;
    cwist_config *cfg = require_config(env, argv[0]);
    if (!cfg) return NULL;
    NAPI_OK(env, napi_get_value_int32(env, argv[2], &default_val));
    char *key = get_text(env, argv[1]);
    if (!key) return NULL;
    int val = cwist_config_get_int(cfg, key, default_val);
    free(key);
    NAPI_OK(env, napi_create_int32(env, val, &out));
    return out;
}

/* configGetBool(handle, key, defaultVal) -> boolean */
static napi_value config_get_bool(napi_env env, napi_callback_info info) {
    napi_value argv[3], out;
    bool default_val = false;
    if (!get_args(env, info, 3, argv)) return NULL;
    cwist_config *cfg = require_config(env, argv[0]);
    if (!cfg) return NULL;
    NAPI_OK(env, napi_get_value_bool(env, argv[2], &default_val));
    char *key = get_text(env, argv[1]);
    if (!key) return NULL;
    bool val = cwist_config_get_bool(cfg, key, default_val);
    free(key);
    NAPI_OK(env, napi_get_boolean(env, val, &out));
    return out;
}

/* configSet(handle, key, value) -> undefined */
static napi_value config_set(napi_env env, napi_callback_info info) {
    napi_value argv[3];
    if (!get_args(env, info, 3, argv)) return NULL;
    cwist_config *cfg = require_config(env, argv[0]);
    if (!cfg) return NULL;
    char *key = get_text(env, argv[1]);
    char *val = key ? get_text(env, argv[2]) : NULL;
    if (!val) {
        free(key);
        return NULL;
    }
    cwist_config_set(cfg, key, val);
    free(val);
    free(key);
    return NULL;
}

/* --- Logger --------------------------------------------------------------- */

typedef struct js_logger {
    cwist_logger *log;
} js_logger;

static void logger_finalize(napi_env env, void *data, void *hint) {
    (void)env;
    (void)hint;
    js_logger *l = (js_logger *)data;
    if (l->log) {
        cwist_logger_destroy(l->log);
        l->log = NULL;
    }
    free(l);
}

static cwist_logger *require_logger(napi_env env, napi_value value) {
    js_logger *l = get_handle(env, value, &TAG_LOGGER);
    if (!l) return NULL;
    if (!l->log) {
        throw_error(env, "cwist: logger is destroyed");
        return NULL;
    }
    return l->log;
}

/* loggerCreate(name) -> handle */
static napi_value logger_create(napi_env env, napi_callback_info info) {
    napi_value argv[1], handle = NULL;
    if (!get_args(env, info, 1, argv)) return NULL;
    char *name = get_text(env, argv[0]);
    if (!name) return NULL;
    js_logger *l = malloc(sizeof(*l));
    cwist_logger *raw = l ? cwist_logger_create(name) : NULL;
    free(name);
    if (!l || !raw) {
        free(l);
        return throw_error(env, "cwist_logger_create failed");
    }
    l->log = raw;
    if (make_handle(env, l, logger_finalize, &TAG_LOGGER, &handle) != napi_ok) {
        cwist_logger_destroy(raw);
        free(l);
        return throw_error(env, "cwist: cannot create logger handle");
    }
    return handle;
}

/* loggerDestroy(handle) -> undefined */
static napi_value logger_destroy(napi_env env, napi_callback_info info) {
    napi_value argv[1];
    if (!get_args(env, info, 1, argv)) return NULL;
    js_logger *l = get_handle(env, argv[0], &TAG_LOGGER);
    if (!l) return NULL;
    if (l->log) {
        cwist_logger_destroy(l->log);
        l->log = NULL;
    }
    return NULL;
}

/* loggerSetLevel(handle, level) -> undefined */
static napi_value logger_set_level(napi_env env, napi_callback_info info) {
    napi_value argv[2];
    int32_t level = 0;
    if (!get_args(env, info, 2, argv)) return NULL;
    cwist_logger *log = require_logger(env, argv[0]);
    if (!log) return NULL;
    NAPI_OK(env, napi_get_value_int32(env, argv[1], &level));
    if (level < CWIST_LOG_DEBUG || level > CWIST_LOG_ERROR) {
        napi_throw_range_error(env, NULL, "log level out of range");
        return NULL;
    }
    cwist_logger_set_level(log, (cwist_log_level_t)level);
    return NULL;
}

/* loggerSetColors(handle, enabled) -> undefined */
static napi_value logger_set_colors(napi_env env, napi_callback_info info) {
    napi_value argv[2];
    bool enabled = false;
    if (!get_args(env, info, 2, argv)) return NULL;
    cwist_logger *log = require_logger(env, argv[0]);
    if (!log) return NULL;
    NAPI_OK(env, napi_get_value_bool(env, argv[1], &enabled));
    cwist_logger_set_colors(log, enabled);
    return NULL;
}

/* loggerWrite(handle, level, message) -> undefined */
static napi_value logger_write(napi_env env, napi_callback_info info) {
    napi_value argv[3];
    int32_t level = 0;
    if (!get_args(env, info, 3, argv)) return NULL;
    cwist_logger *log = require_logger(env, argv[0]);
    if (!log) return NULL;
    NAPI_OK(env, napi_get_value_int32(env, argv[1], &level));
    if (level < CWIST_LOG_DEBUG || level > CWIST_LOG_ERROR) {
        napi_throw_range_error(env, NULL, "log level out of range");
        return NULL;
    }
    char *msg = get_text(env, argv[2]);
    if (!msg) return NULL;
    cwist_logger_log(log, (cwist_log_level_t)level, "%s", msg);
    free(msg);
    return NULL;
}

/* loggerAsyncStart(bufferBytes) -> boolean */
static napi_value logger_async_start(napi_env env, napi_callback_info info) {
    napi_value argv[1], out;
    uint32_t buffer_bytes = 0;
    if (!get_args(env, info, 1, argv)) return NULL;
    NAPI_OK(env, napi_get_value_uint32(env, argv[0], &buffer_bytes));
    bool ok = cwist_log_async_start(buffer_bytes);
    NAPI_OK(env, napi_get_boolean(env, ok, &out));
    return out;
}

/* loggerAsyncFlush() -> undefined */
static napi_value logger_async_flush(napi_env env, napi_callback_info info) {
    (void)env;
    (void)info;
    cwist_log_async_flush();
    return NULL;
}

/* loggerAsyncStop() -> undefined */
static napi_value logger_async_stop(napi_env env, napi_callback_info info) {
    (void)env;
    (void)info;
    cwist_log_async_stop();
    return NULL;
}

/* loggerAsyncActive() -> boolean */
static napi_value logger_async_active(napi_env env, napi_callback_info info) {
    (void)info;
    napi_value out;
    NAPI_OK(env, napi_get_boolean(env, cwist_log_async_active(), &out));
    return out;
}

/* --- SysInfo -------------------------------------------------------------- */

/* getAvailableRam() -> number */
static napi_value get_available_ram(napi_env env, napi_callback_info info) {
    (void)info;
    napi_value out;
    NAPI_OK(env, napi_create_double(env, (double)cwist_get_available_ram(), &out));
    return out;
}

/* isRamCritical(thresholdBytes) -> boolean */
static napi_value is_ram_critical(napi_env env, napi_callback_info info) {
    napi_value argv[1], out;
    double threshold = 0.0;
    if (!get_args(env, info, 1, argv)) return NULL;
    NAPI_OK(env, napi_get_value_double(env, argv[0], &threshold));
    if (threshold < 0.0) {
        napi_throw_range_error(env, NULL, "threshold must be non-negative");
        return NULL;
    }
    NAPI_OK(env, napi_get_boolean(env, cwist_is_ram_critical((uint64_t)threshold), &out));
    return out;
}

/* fastMonotonicSec() -> uint32 */
static napi_value fast_monotonic_sec(napi_env env, napi_callback_info info) {
    (void)info;
    napi_value out;
    NAPI_OK(env, napi_create_uint32(env, cwist_fast_monotonic_sec(), &out));
    return out;
}

/* --- Color / CSS ---------------------------------------------------------- */

static napi_value make_rgb_object(napi_env env, cwist_color_rgb rgb) {
    napi_value obj, vr, vg, vb;
    if (napi_create_object(env, &obj) != napi_ok ||
        napi_create_uint32(env, rgb.r, &vr) != napi_ok ||
        napi_create_uint32(env, rgb.g, &vg) != napi_ok ||
        napi_create_uint32(env, rgb.b, &vb) != napi_ok ||
        napi_set_named_property(env, obj, "r", vr) != napi_ok ||
        napi_set_named_property(env, obj, "g", vg) != napi_ok ||
        napi_set_named_property(env, obj, "b", vb) != napi_ok) {
        return throw_error(env, "cwist: cannot build RGB object");
    }
    return obj;
}

static bool read_rgb(napi_env env, napi_value *argv, cwist_color_rgb *out) {
    uint32_t r = 0, g = 0, b = 0;
    if (napi_get_value_uint32(env, argv[0], &r) != napi_ok ||
        napi_get_value_uint32(env, argv[1], &g) != napi_ok ||
        napi_get_value_uint32(env, argv[2], &b) != napi_ok) {
        throw_error(env, "cwist: invalid RGB channel");
        return false;
    }
    if (r > 255u || g > 255u || b > 255u) {
        napi_throw_range_error(env, NULL, "RGB channels must be between 0 and 255");
        return false;
    }
    *out = (cwist_color_rgb){(unsigned char)r, (unsigned char)g, (unsigned char)b};
    return true;
}

/* colorHexToRgb(hex) -> { r, g, b } */
static napi_value color_hex_to_rgb(napi_env env, napi_callback_info info) {
    napi_value argv[1];
    if (!get_args(env, info, 1, argv)) return NULL;
    char *hex = get_text(env, argv[0]);
    if (!hex) return NULL;
    cwist_color_rgb rgb = cwist_color_hex_to_rgb(hex);
    free(hex);
    return make_rgb_object(env, rgb);
}

/* colorRgbToHex(r, g, b) -> string */
static napi_value color_rgb_to_hex(napi_env env, napi_callback_info info) {
    napi_value argv[3], out;
    cwist_color_rgb rgb;
    if (!get_args(env, info, 3, argv) || !read_rgb(env, argv, &rgb)) return NULL;
    char hex[8];
    cwist_color_rgb_to_hex(rgb, hex);
    NAPI_OK(env, napi_create_string_latin1(env, hex, NAPI_AUTO_LENGTH, &out));
    return out;
}

/* colorRgbToHsl(r, g, b) -> { h, s, l } */
static napi_value color_rgb_to_hsl(napi_env env, napi_callback_info info) {
    napi_value argv[3], obj, vh, vs, vl;
    cwist_color_rgb rgb;
    if (!get_args(env, info, 3, argv) || !read_rgb(env, argv, &rgb)) return NULL;
    cwist_color_hsl hsl = cwist_color_rgb_to_hsl(rgb);
    if (napi_create_object(env, &obj) != napi_ok ||
        napi_create_double(env, hsl.h, &vh) != napi_ok ||
        napi_create_double(env, hsl.s, &vs) != napi_ok ||
        napi_create_double(env, hsl.l, &vl) != napi_ok ||
        napi_set_named_property(env, obj, "h", vh) != napi_ok ||
        napi_set_named_property(env, obj, "s", vs) != napi_ok ||
        napi_set_named_property(env, obj, "l", vl) != napi_ok) {
        return throw_error(env, "cwist: cannot build HSL object");
    }
    return obj;
}

/* colorHslToRgb(h, s, l) -> { r, g, b } */
static napi_value color_hsl_to_rgb(napi_env env, napi_callback_info info) {
    napi_value argv[3];
    double h = 0.0, s = 0.0, l = 0.0;
    if (!get_args(env, info, 3, argv)) return NULL;
    NAPI_OK(env, napi_get_value_double(env, argv[0], &h));
    NAPI_OK(env, napi_get_value_double(env, argv[1], &s));
    NAPI_OK(env, napi_get_value_double(env, argv[2], &l));
    cwist_color_rgb rgb = cwist_color_hsl_to_rgb((cwist_color_hsl){(float)h, (float)s, (float)l});
    return make_rgb_object(env, rgb);
}

/* cssMinify(css) -> string */
static napi_value css_minify(napi_env env, napi_callback_info info) {
    napi_value argv[1], out = NULL;
    if (!get_args(env, info, 1, argv)) return NULL;
    char *css = get_text(env, argv[0]);
    if (!css) return NULL;
    cwist_sstring *min = cwist_css_minify(css);
    free(css);
    if (!min) return throw_error(env, "cwist_css_minify failed");
    napi_status st = napi_create_string_utf8(env, min->data ? min->data : "", min->size, &out);
    cwist_sstring_destroy(min);
    if (st != napi_ok) return throw_error(env, "cwist: cannot create minified CSS string");
    return out;
}

/* --- GraphQL -------------------------------------------------------------- */

typedef struct js_gql_resolver {
    struct js_gql_resolver *next;
    char *json_value;
} js_gql_resolver;

typedef struct js_gql_schema {
    cwist_graphql_schema_t *schema;
    js_gql_resolver *resolvers;
} js_gql_schema;

static cJSON *static_json_resolver(const cJSON *args, const cJSON *variables, void *ctx) {
    (void)args;
    (void)variables;
    js_gql_resolver *r = (js_gql_resolver *)ctx;
    return (r && r->json_value) ? cJSON_Parse(r->json_value) : cJSON_CreateNull();
}

static void gql_schema_release(js_gql_schema *s) {
    if (!s) return;
    if (s->schema) {
        cwist_graphql_schema_destroy(s->schema);
        s->schema = NULL;
    }
    js_gql_resolver *r = s->resolvers;
    while (r) {
        js_gql_resolver *next = r->next;
        free(r->json_value);
        free(r);
        r = next;
    }
    s->resolvers = NULL;
}

static void gql_schema_finalize(napi_env env, void *data, void *hint) {
    (void)env;
    (void)hint;
    js_gql_schema *s = (js_gql_schema *)data;
    gql_schema_release(s);
    free(s);
}

/* graphqlSchemaCreate() -> handle */
static napi_value graphql_schema_create(napi_env env, napi_callback_info info) {
    (void)info;
    js_gql_schema *s = calloc(1, sizeof(*s));
    if (s) s->schema = cwist_graphql_schema_create();
    if (!s || !s->schema) {
        free(s);
        return throw_error(env, "cwist_graphql_schema_create failed");
    }
    napi_value handle;
    if (make_handle(env, s, gql_schema_finalize, &TAG_GQL_SCHEMA, &handle) != napi_ok) {
        gql_schema_release(s);
        free(s);
        return throw_error(env, "cwist: cannot create GraphQL schema handle");
    }
    return handle;
}

/* graphqlSchemaDestroy(handle) -> undefined */
static napi_value graphql_schema_destroy(napi_env env, napi_callback_info info) {
    napi_value argv[1];
    if (!get_args(env, info, 1, argv)) return NULL;
    js_gql_schema *s = get_handle(env, argv[0], &TAG_GQL_SCHEMA);
    if (!s) return NULL;
    gql_schema_release(s);
    return NULL;
}

static napi_value graphql_add_field(napi_env env, napi_callback_info info, bool is_mutation) {
    napi_value argv[3], out;
    if (!get_args(env, info, 3, argv)) return NULL;
    js_gql_schema *s = get_handle(env, argv[0], &TAG_GQL_SCHEMA);
    if (!s) return NULL;
    if (!s->schema) return throw_error(env, "cwist: GraphQL schema is destroyed");
    char *field = get_text(env, argv[1]);
    char *json_val = field ? get_text(env, argv[2]) : NULL;
    if (!json_val) {
        free(field);
        return NULL;
    }
    js_gql_resolver *r = malloc(sizeof(*r));
    if (!r) {
        free(json_val);
        free(field);
        return throw_error(env, "cwist: out of memory");
    }
    r->json_value = json_val;
    r->next = NULL;
    bool ok = is_mutation ? cwist_graphql_add_mutation(s->schema, field, static_json_resolver, r)
                          : cwist_graphql_add_query(s->schema, field, static_json_resolver, r);
    free(field);
    if (ok) {
        r->next = s->resolvers;
        s->resolvers = r;
    } else {
        free(r->json_value);
        free(r);
    }
    NAPI_OK(env, napi_get_boolean(env, ok, &out));
    return out;
}

/* graphqlAddQuery(handle, field, jsonValue) -> boolean */
static napi_value graphql_add_query(napi_env env, napi_callback_info info) {
    return graphql_add_field(env, info, false);
}

/* graphqlAddMutation(handle, field, jsonValue) -> boolean */
static napi_value graphql_add_mutation(napi_env env, napi_callback_info info) {
    return graphql_add_field(env, info, true);
}

/* graphqlExecute(handle, requestJson) -> string | null */
static napi_value graphql_execute(napi_env env, napi_callback_info info) {
    napi_value argv[2], out = NULL;
    if (!get_args(env, info, 2, argv)) return NULL;
    js_gql_schema *s = get_handle(env, argv[0], &TAG_GQL_SCHEMA);
    if (!s) return NULL;
    if (!s->schema) return throw_error(env, "cwist: GraphQL schema is destroyed");
    char *request_json = get_text(env, argv[1]);
    if (!request_json) return NULL;
    cwist_sstring *res_json = NULL;
    bool failed = take_error(cwist_graphql_execute(s->schema, request_json, &res_json));
    free(request_json);
    if (failed || !res_json) {
        cwist_sstring_destroy(res_json);
        NAPI_OK(env, napi_get_null(env, &out));
        return out;
    }
    napi_status st =
        napi_create_string_utf8(env, res_json->data ? res_json->data : "", res_json->size, &out);
    cwist_sstring_destroy(res_json);
    if (st != napi_ok) return throw_error(env, "cwist: cannot create GraphQL response string");
    return out;
}

/* --- Protobuf Zigzag Helpers ---------------------------------------------- */

/* pbZigzagEncode(bigint) -> bigint */
static napi_value pb_zigzag_encode(napi_env env, napi_callback_info info) {
    napi_value argv[1], out;
    int64_t val = 0;
    bool lossless = false;
    if (!get_args(env, info, 1, argv)) return NULL;
    NAPI_OK(env, napi_get_value_bigint_int64(env, argv[0], &val, &lossless));
    if (!lossless) {
        napi_throw_range_error(env, NULL, "value does not fit in int64");
        return NULL;
    }
    NAPI_OK(env, napi_create_bigint_uint64(env, cwist_pb_zigzag_encode(val), &out));
    return out;
}

/* pbZigzagDecode(bigint) -> bigint */
static napi_value pb_zigzag_decode(napi_env env, napi_callback_info info) {
    napi_value argv[1], out;
    uint64_t val = 0;
    bool lossless = false;
    if (!get_args(env, info, 1, argv)) return NULL;
    NAPI_OK(env, napi_get_value_bigint_uint64(env, argv[0], &val, &lossless));
    if (!lossless) {
        napi_throw_range_error(env, NULL, "value does not fit in uint64");
        return NULL;
    }
    NAPI_OK(env, napi_create_bigint_int64(env, cwist_pb_zigzag_decode(val), &out));
    return out;
}

bool register_platform(napi_env env, napi_value exports) {
    const napi_property_descriptor functions[] = {
        {"metricsRenderPrometheus", NULL, metrics_render_prometheus, NULL, NULL, NULL,
         napi_enumerable, NULL},
        {"metricsReset", NULL, metrics_reset, NULL, NULL, NULL, napi_enumerable, NULL},
        {"metricInc", NULL, metric_inc, NULL, NULL, NULL, napi_enumerable, NULL},
        {"metricAdd", NULL, metric_add, NULL, NULL, NULL, napi_enumerable, NULL},
        {"metricSet", NULL, metric_set, NULL, NULL, NULL, napi_enumerable, NULL},
        {"metricObserve", NULL, metric_observe, NULL, NULL, NULL, napi_enumerable, NULL},
        {"metricLoad", NULL, metric_load, NULL, NULL, NULL, napi_enumerable, NULL},
        {"configCreate", NULL, config_create, NULL, NULL, NULL, napi_enumerable, NULL},
        {"configDestroy", NULL, config_destroy, NULL, NULL, NULL, napi_enumerable, NULL},
        {"configLoadEnv", NULL, config_load_env, NULL, NULL, NULL, napi_enumerable, NULL},
        {"configLoadFile", NULL, config_load_file, NULL, NULL, NULL, napi_enumerable, NULL},
        {"configGet", NULL, config_get, NULL, NULL, NULL, napi_enumerable, NULL},
        {"configGetInt", NULL, config_get_int, NULL, NULL, NULL, napi_enumerable, NULL},
        {"configGetBool", NULL, config_get_bool, NULL, NULL, NULL, napi_enumerable, NULL},
        {"configSet", NULL, config_set, NULL, NULL, NULL, napi_enumerable, NULL},
        {"loggerCreate", NULL, logger_create, NULL, NULL, NULL, napi_enumerable, NULL},
        {"loggerDestroy", NULL, logger_destroy, NULL, NULL, NULL, napi_enumerable, NULL},
        {"loggerSetLevel", NULL, logger_set_level, NULL, NULL, NULL, napi_enumerable, NULL},
        {"loggerSetColors", NULL, logger_set_colors, NULL, NULL, NULL, napi_enumerable, NULL},
        {"loggerWrite", NULL, logger_write, NULL, NULL, NULL, napi_enumerable, NULL},
        {"loggerAsyncStart", NULL, logger_async_start, NULL, NULL, NULL, napi_enumerable, NULL},
        {"loggerAsyncFlush", NULL, logger_async_flush, NULL, NULL, NULL, napi_enumerable, NULL},
        {"loggerAsyncStop", NULL, logger_async_stop, NULL, NULL, NULL, napi_enumerable, NULL},
        {"loggerAsyncActive", NULL, logger_async_active, NULL, NULL, NULL, napi_enumerable, NULL},
        {"getAvailableRam", NULL, get_available_ram, NULL, NULL, NULL, napi_enumerable, NULL},
        {"isRamCritical", NULL, is_ram_critical, NULL, NULL, NULL, napi_enumerable, NULL},
        {"fastMonotonicSec", NULL, fast_monotonic_sec, NULL, NULL, NULL, napi_enumerable, NULL},
        {"colorHexToRgb", NULL, color_hex_to_rgb, NULL, NULL, NULL, napi_enumerable, NULL},
        {"colorRgbToHex", NULL, color_rgb_to_hex, NULL, NULL, NULL, napi_enumerable, NULL},
        {"colorRgbToHsl", NULL, color_rgb_to_hsl, NULL, NULL, NULL, napi_enumerable, NULL},
        {"colorHslToRgb", NULL, color_hsl_to_rgb, NULL, NULL, NULL, napi_enumerable, NULL},
        {"cssMinify", NULL, css_minify, NULL, NULL, NULL, napi_enumerable, NULL},
        {"graphqlSchemaCreate", NULL, graphql_schema_create, NULL, NULL, NULL, napi_enumerable,
         NULL},
        {"graphqlSchemaDestroy", NULL, graphql_schema_destroy, NULL, NULL, NULL, napi_enumerable,
         NULL},
        {"graphqlAddQuery", NULL, graphql_add_query, NULL, NULL, NULL, napi_enumerable, NULL},
        {"graphqlAddMutation", NULL, graphql_add_mutation, NULL, NULL, NULL, napi_enumerable,
         NULL},
        {"graphqlExecute", NULL, graphql_execute, NULL, NULL, NULL, napi_enumerable, NULL},
        {"pbZigzagEncode", NULL, pb_zigzag_encode, NULL, NULL, NULL, napi_enumerable, NULL},
        {"pbZigzagDecode", NULL, pb_zigzag_decode, NULL, NULL, NULL, napi_enumerable, NULL},
    };
    return define_functions(env, exports, functions, sizeof(functions) / sizeof(functions[0]));
}
