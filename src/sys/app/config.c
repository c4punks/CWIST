/** @file config.c
 * @brief config.c interface.
 */
#define _POSIX_C_SOURCE 200809L
#include <cwist/sys/app/config.h>
#include <cwist/core/mem/alloc.h>
#include <cwist/core/mem/gc.h>
#if defined(CWIST_BAREMETAL)
#include "../port/baremetal_compat.h"
#endif
#include <errno.h>
#include <limits.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <ctype.h>

#define CWIST_CONFIG_BUCKETS 64

/** @brief Hash a config key using the djb2 algorithm.
 * @param key NUL-terminated key string.
 * @return Hash value, used modulo the bucket count.
 */
static size_t cwist_config_hash(const char *key) {
    size_t hash = 5381;
    unsigned char c;
    while ((c = (unsigned char)*key++)) hash = ((hash << 5) + hash) + c;
    return hash;
}

/** @brief Create an empty config store.
 * @return Newly allocated config on success, NULL if allocation fails.
 */
cwist_config *cwist_config_create(void) {
    cwist_config *cfg = (cwist_config *)cwist_alloc(sizeof(cwist_config));
    if (!cfg) return NULL;
    cfg->bucket_count = CWIST_CONFIG_BUCKETS;
    cfg->buckets =
        (cwist_config_bucket **)cwist_alloc_array(cfg->bucket_count, sizeof(cwist_config_bucket *));
    if (!cfg->buckets) {
        cwist_free(cfg);
        return NULL;
    }
    if (cwist_full_gc_enabled()) {
        cwist_gc_scope_disown(cfg);
        cwist_gc_scope_disown(cfg->buckets);
    }
    return cfg;
}

/** @brief Free a config store and all of its key/value entries.
 * @param cfg Config to destroy; NULL is accepted and ignored.
 */
void cwist_config_destroy(cwist_config *cfg) {
    if (!cfg) return;
    for (size_t i = 0; i < cfg->bucket_count; i++) {
        cwist_config_bucket *curr = cfg->buckets[i];
        while (curr) {
            cwist_config_bucket *next = curr->next;
            cwist_free(curr->key);
            cwist_free(curr->value);
            cwist_free(curr);
            curr = next;
        }
    }
    cwist_free(cfg->buckets);
    cwist_free(cfg);
}

/** @brief Set a config key to a value, replacing any existing entry.
 * @param cfg Config store; NULL is accepted and ignored.
 * @param key Key to set; NULL is accepted and ignored. A copy is stored.
 * @param value Value to set; NULL is stored as an empty string. A copy is stored.
 */
void cwist_config_set(cwist_config *cfg, const char *key, const char *value) {
    if (!cfg || !key) return;
    size_t idx = cwist_config_hash(key) % cfg->bucket_count;
    cwist_config_bucket *curr = cfg->buckets[idx];
    while (curr) {
        if (strcmp(curr->key, key) == 0) {
            /* Keep the old value if the copy fails, so get() never sees NULL. */
            char *copy = cwist_strdup(value ? value : "");
            if (!copy) return;
            if (cwist_full_gc_enabled()) cwist_gc_scope_disown(copy);
            cwist_free(curr->value);
            curr->value = copy;
            return;
        }
        curr = curr->next;
    }
    cwist_config_bucket *bucket = (cwist_config_bucket *)cwist_alloc(sizeof(cwist_config_bucket));
    if (!bucket) return;
    bucket->key = cwist_strdup(key);
    bucket->value = cwist_strdup(value ? value : "");
    if (!bucket->key || !bucket->value) {
        cwist_free(bucket->key);
        cwist_free(bucket->value);
        cwist_free(bucket);
        return;
    }
    if (cwist_full_gc_enabled()) {
        cwist_gc_scope_disown(bucket);
        cwist_gc_scope_disown(bucket->key);
        cwist_gc_scope_disown(bucket->value);
    }
    bucket->next = cfg->buckets[idx];
    cfg->buckets[idx] = bucket;
}

/** @brief Look up the value for a key.
 * @param cfg Config store; NULL is accepted.
 * @param key Key to look up; NULL is accepted.
 * @return Pointer to the stored value string, or NULL if the key is not found
 *         or the arguments are invalid. The pointer is owned by the config and
 *         must not be freed.
 */
const char *cwist_config_get(cwist_config *cfg, const char *key) {
    if (!cfg || !key) return NULL;
    size_t idx = cwist_config_hash(key) % cfg->bucket_count;
    cwist_config_bucket *curr = cfg->buckets[idx];
    while (curr) {
        if (strcmp(curr->key, key) == 0) {
            return curr->value;
        }
        curr = curr->next;
    }
    return NULL;
}

/** @brief Get a config value parsed as an integer.
 * @param cfg Config store.
 * @param key Key to look up.
 * @param default_val Value returned when the key is missing or is not a
 *                    well-formed base-10 integer.
 * @return The parsed integer, or @p default_val on missing/malformed values.
 */
int cwist_config_get_int(cwist_config *cfg, const char *key, int default_val) {
    const char *val = cwist_config_get(cfg, key);
    if (!val) return default_val;
    char *endptr;
    errno = 0;
    long l = strtol(val, &endptr, 10);
    if (endptr == val || *endptr != '\0' || errno == ERANGE) return default_val;
    if (l < INT_MIN || l > INT_MAX) return default_val;
    return (int)l;
}

/** @brief Get a config value parsed as a boolean.
 * Accepted true spellings (case-insensitive): "true", "1", "yes".
 * Accepted false spellings (case-insensitive): "false", "0", "no".
 * @param cfg Config store.
 * @param key Key to look up.
 * @param default_val Value returned when the key is missing or matches no
 *                    recognized spelling.
 * @return The parsed boolean, or @p default_val on unrecognized values.
 */
bool cwist_config_get_bool(cwist_config *cfg, const char *key, bool default_val) {
    const char *val = cwist_config_get(cfg, key);
    if (!val) return default_val;
    if (strcasecmp(val, "true") == 0 || strcasecmp(val, "1") == 0 || strcasecmp(val, "yes") == 0)
        return true;
    if (strcasecmp(val, "false") == 0 || strcasecmp(val, "0") == 0 || strcasecmp(val, "no") == 0)
        return false;
    return default_val;
}

/** @brief Load key/value pairs from the process environment into the config.
 * Entries without '=' are skipped. If @p prefix is non-NULL and non-empty,
 * only variables starting with the prefix are loaded; the prefix is kept in
 * the stored key.
 * @param cfg Config store; NULL is accepted and ignored.
 * @param prefix Optional key prefix filter; NULL or empty matches all.
 */
void cwist_config_load_env(cwist_config *cfg, const char *prefix) {
    if (!cfg) return;
    extern char **environ;
    size_t prefix_len = prefix ? strlen(prefix) : 0;
    for (char **env = environ; env && *env; env++) {
        char *eq = strchr(*env, '=');
        if (!eq) continue;
        size_t key_len = (size_t)(eq - *env);
        if (prefix_len > 0) {
            if (key_len < prefix_len || strncmp(*env, prefix, prefix_len) != 0) continue;
        }
        char *key CWIST_DEFER_FREE = (char *)cwist_alloc(key_len + 1);
        if (!key) continue; /* skip this variable rather than crash */
        memcpy(key, *env, key_len);
        key[key_len] = '\0';
        cwist_config_set(cfg, key, eq + 1);
    }
}

/** @brief Load key/value pairs from a simple properties-style file.
 * Each non-blank, non-comment line must be `key=value`. Leading/trailing
 * whitespace around keys and values is trimmed. A value that starts with a
 * single or double quote ends at the matching quote and is taken as is (no
 * escape processing). In an unquoted value, '#' at its start or after a space
 * or tab starts a comment that runs to the end of the line. A leading `export `
 * before the key is ignored, as in shell-style .env files. Lines starting
 * with '#' and lines without '=' are skipped. A UTF-8 byte order mark at the start of the
 * file is ignored. If the file cannot be opened, nothing is loaded.
 * @param cfg Config store; NULL is accepted and ignored.
 * @param path Path of the file to load; NULL is accepted and ignored.
 */
void cwist_config_load_file(cwist_config *cfg, const char *path) {
    if (!cfg || !path) return;
    FILE *f = fopen(path, "r");
    if (!f) return;
    char *line = NULL;
    size_t line_cap = 0;
    bool first_line = true;
    while (getline(&line, &line_cap, f) != -1) {
        char *p = line;
        if (first_line && strncmp(p, "\xEF\xBB\xBF", 3) == 0) p += 3;
        first_line = false;
        while (isspace((unsigned char)*p)) p++;
        if (*p == '#' || *p == '\0') continue;
        char *eq = strchr(p, '=');
        if (!eq) continue;
        *eq = '\0';
        char *key = p;
        char *value = eq + 1;
        if (strncmp(key, "export", 6) == 0 && (key[6] == ' ' || key[6] == '\t')) {
            key += 6;
            while (isspace((unsigned char)*key)) key++;
        }
        // trim key
        char *ke = key + strlen(key);
        while (ke > key && isspace((unsigned char)ke[-1])) *--ke = '\0';
        if (key[0] == '\0') continue;
        // trim value
        while (isspace((unsigned char)*value)) value++;
        char *close = NULL;
        if (*value == '"' || *value == '\'') close = strchr(value + 1, *value);
        if (close) {
            /* A quoted value ends at its closing quote; anything after it
             * (such as a comment) is dropped. */
            *close = '\0';
            value++;
        } else {
            /* #1676: in an unquoted value, '#' at the start or after a space
             * or tab begins a comment, as in python-dotenv and Compose.
             * '#' inside a word ("a#b") is kept. */
            for (char *h = value; *h; h++) {
                if (*h == '#' && (h == value || h[-1] == ' ' || h[-1] == '\t')) {
                    *h = '\0';
                    break;
                }
            }
            char *ve = value + strlen(value);
            while (ve > value && isspace((unsigned char)ve[-1])) *--ve = '\0';
        }
        cwist_config_set(cfg, key, value);
    }
    /* getline() allocates with libc, so its buffer must be released with free(). */
    free(line);
    fclose(f);
}
