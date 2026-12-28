#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif
#include <sched.h>
#if defined(__linux__) && defined(_GNU_SOURCE)
#include "worker_affinity.h"
#endif
#include "assets_internal.h"
#include "../file_confine.h"
#include "routes_internal.h"
#include "app_route_internal.h"
/* Application headers (external) */
#include <cwist/sys/app/app.h>
#include <cwist/openapi.h>
#include <cwist/net/http/session.h>
#include <cwist/sys/app/config.h>
#include <cwist/sys/app/logger.h>
#include <cwist/sys/app/shutdown.h>
#include <cwist/sys/app/big_dumb_reply.h>
/* WASM/WASI header (external) */
#include <cwist/sys/wasi.h>
/* Healthz header (external) */
#include <cwist/sys/health/healthz.h>
/* Network headers (external) */
#include <cwist/net/http/http.h>
#include <cwist/net/http/async.h>
#include <cwist/net/http/https.h>
#include <cwist/net/http/http2.h>
#include <cwist/net/grpc/grpc.h>
#include <cwist/net/http/http3.h>
#ifdef CWIST_HTTP3
#include "../../net/http/http3_global.h"
#endif
#include <cwist/net/http/async_server.h>

/* Network headers (internal) */
#include "../../net/http/async_internal.h"
#include "../../net/http/http_header_internal.h"
#include "../../net/http/http_live.h"
#include "../../net/http/https_internal.h"
#include "../../net/http/path_decode.h"
#include "../../net/http/session_internal.h"
#include "../../net/http/sockopts.h"
#include "../../net/http/simd_parser.h"
#include "../../net/websocket/ws_async_internal.h"
#include "../../net/websocket/ws_tls.h"
/* I/O headers (internal) */
#include "../io/async_debug.h"
/* Core headers */
#include <cwist/core/sstring/sstring.h>
#include <cwist/core/db/nuke_db.h>
#include <cwist/core/mem/alloc.h>
#include <cwist/core/mem/gc.h>
#include <cwist/core/utils/json_builder.h>
/* Libttak headers */
#include <ttak/mem/mem.h>
#include <ttak/timing/timing.h>
#include <ttak/priority/scheduler.h>
#include <ttak/async/sched.h>

/* Standard C libraries & POSIX & etc */
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <ctype.h>
#include <strings.h>
#include <limits.h>
#include <stdatomic.h>
#ifndef PATH_MAX
#define PATH_MAX 4096
#endif
#include <unistd.h>
#include <cwist/sys/platform.h>
#if defined(CWIST_PLATFORM_HOSTED)
#include <sys/wait.h>
#if defined(__linux__)
#include <sys/prctl.h>
#endif
#include <signal.h>
#endif
#include <errno.h>
#include <fcntl.h>
#ifndef CWIST_BAREMETAL /* newlib ships no poll/inet/dirent headers */
#include <poll.h>
#endif
#if defined(__GLIBC__)
#include <malloc.h>
#endif
#ifndef CWIST_BAREMETAL
#include <arpa/inet.h>
#include <netinet/tcp.h>
#include <dirent.h>
#endif
#include <sys/stat.h>
#ifndef CWIST_PLATFORM_NO_PROC
#include <sys/resource.h>
#endif
#include <time.h>
#include <pthread.h>

#define CWIST_ROUTE_BUCKETS 127
#define CWIST_STATIC_RETIRE_NS TT_SECOND(5)

#ifndef __EMSCRIPTEN__
/* Default open-file soft-limit target: covers C1M's one-fd-per-connection
 * budget with headroom. Overridable via CWIST_FD_LIMIT_TARGET for
 * deployments that need a different budget (a smaller container quota, or a
 * larger one for a workload with more fds-per-connection than plain HTTP -
 * e.g. proxying, or per-connection log/temp files). */
#define CWIST_DEFAULT_FD_LIMIT_TARGET ((rlim_t)1050000)

/**
 * @brief Tune system resource limits to handle high concurrency loads.
 */
static void cwist_app_tune_system(void) {
#ifdef CWIST_PLATFORM_NO_PROC
    /* WASI preview1 has no rlimit; fd budgeting is the host's concern. */
#else
    struct rlimit rl;
    if (getrlimit(RLIMIT_NOFILE, &rl) != 0) {
        fprintf(stderr, "[CWIST] Cannot read file limits: %s\n", strerror(errno));
        return;
    }
    /* Keep the hard limit. Increase the soft limit only, up to a tunable
     * target - CWIST_FD_LIMIT_TARGET overrides the default when set to a
     * valid positive integer; any other value (unset, empty, non-numeric,
     * trailing garbage, zero or negative) falls back to the default rather
     * than silently using 0 or a partially-parsed number. */
    rlim_t target = CWIST_DEFAULT_FD_LIMIT_TARGET;
    const char *fd_limit_env = getenv("CWIST_FD_LIMIT_TARGET");
    if (fd_limit_env && fd_limit_env[0]) {
        char *end = NULL;
        errno = 0;
        long parsed = strtol(fd_limit_env, &end, 10);
        if (errno == 0 && end && *end == '\0' && parsed > 0) {
            target = (rlim_t)parsed;
        } else {
            fprintf(stderr,
                    "[CWIST] Ignoring invalid CWIST_FD_LIMIT_TARGET=\"%s\" (using default %llu)\n",
                    fd_limit_env, (unsigned long long)CWIST_DEFAULT_FD_LIMIT_TARGET);
        }
    }
    if (rl.rlim_max != RLIM_INFINITY && target > rl.rlim_max) {
        target = rl.rlim_max;
    }
    if (rl.rlim_cur < target) {
        rl.rlim_cur = target;
        if (setrlimit(RLIMIT_NOFILE, &rl) != 0) {
            fprintf(stderr, "[CWIST] Cannot increase file limit: %s\n", strerror(errno));
            return;
        }
    }
    printf("[CWIST] Open file soft limit: %llu\n", (unsigned long long)rl.rlim_cur);
#endif
}
#endif

#if defined(CWIST_PLATFORM_HOSTED)
/**
 * @brief Read the current libttak tick count used for static-file retirement deadlines.
 * @return Monotonic tick value compatible with libttak memory APIs.
 */
static inline uint64_t cwist_app_mem_now(void) {
    return ttak_get_tick_count();
}
#endif

#if defined(CWIST_PLATFORM_HOSTED)
/* The static-file memory cache rides on libttak's mem tree and a watcher
 * thread; WASM hosts get neither (cwist_prepare_static() always declines). */
/* Private state behind the public cwist_fix_server_mem (#1576). The public
 * struct is the first member, so app->mem_manager still points at it and
 * its layout is unchanged. last_use[i] is the LRU stamp of files[i]; both
 * arrays move together. All of it is guarded by mem->lock. */
typedef struct {
    cwist_fix_server_mem pub;
    uint64_t *last_use;
    uint64_t use_clock;
} cwist_static_cache_t;

static inline cwist_static_cache_t *cwist_static_cache_of(cwist_fix_server_mem *mem) {
    return (cwist_static_cache_t *)mem;
}

/** Mark files[idx] as just used. Called under mem->lock. */
static void cwist_mem_touch(cwist_fix_server_mem *mem, const cwist_file_t *file) {
    cwist_static_cache_t *c = cwist_static_cache_of(mem);
    size_t idx = (size_t)(file - mem->files);
    if (c->last_use && idx < mem->file_count) c->last_use[idx] = ++c->use_clock;
}

/**
 * @brief Check whether the static-file memory cache can admit a payload after reclamation.
 * @param mem Static-file memory manager.
 * @param incoming Size of the candidate payload.
 * @param reclaimable Bytes that could be reclaimed from an existing entry.
 * @return true when the projected usage fits inside the configured capacity.
 */
static bool cwist_mem_has_capacity(cwist_fix_server_mem *mem, size_t incoming, size_t reclaimable) {
    if (!mem || mem->total_capacity == 0) {
        return true;
    }
    if (incoming > mem->total_capacity) {
        return false;
    }
    size_t used = mem->current_used;
    if (reclaimable > used) {
        reclaimable = used;
    }
    size_t base = used - reclaimable;
    if (incoming > SIZE_MAX - base) return false;
    size_t projected = base + incoming;
    return projected <= mem->total_capacity;
}

/**
 * @brief Reserve one metadata slot in the static-file registry, growing the array when needed.
 * @param mem Static-file memory manager.
 * @param fs_path Filesystem path used to keep the registry sorted.
 * @return Pointer to the claimed entry slot, or NULL on allocation failure.
 */
static cwist_file_t *cwist_mem_claim_entry(cwist_fix_server_mem *mem, const char *fs_path) {
    if (!mem || !fs_path) return NULL;
    cwist_static_cache_t *c = cwist_static_cache_of(mem);
    if (mem->file_count >= mem->files_capacity) {
        size_t new_cap = mem->files_capacity == 0 ? 16 : mem->files_capacity * 2;
        uint64_t *new_use = cwist_realloc(c->last_use, new_cap * sizeof(*new_use));
        if (!new_use) return NULL;
        if (cwist_full_gc_enabled()) cwist_gc_scope_disown(new_use);
        c->last_use = new_use;
        cwist_file_t *new_files = cwist_realloc(mem->files, new_cap * sizeof(cwist_file_t));
        if (!new_files) {
            return NULL;
        }
        if (cwist_full_gc_enabled()) cwist_gc_scope_disown(new_files);
        mem->files = new_files;
        mem->files_capacity = new_cap;
    }
    size_t pos = mem->file_count;
    while (pos > 0 && strcmp(mem->files[pos - 1].fs_path, fs_path) > 0) pos--;
    if (pos < mem->file_count) {
        memmove(&mem->files[pos + 1], &mem->files[pos],
                (mem->file_count - pos) * sizeof(*mem->files));
        memmove(&c->last_use[pos + 1], &c->last_use[pos],
                (mem->file_count - pos) * sizeof(*c->last_use));
    }
    cwist_file_t *entry = &mem->files[pos];
    memset(entry, 0, sizeof(*entry));
    c->last_use[pos] = ++c->use_clock;
    mem->file_count++;
    return entry;
}

static void cwist_mem_cancel_claim(cwist_fix_server_mem *mem, cwist_file_t *entry) {
    cwist_static_cache_t *c = cwist_static_cache_of(mem);
    size_t pos = (size_t)(entry - mem->files);
    if (pos + 1 < mem->file_count) {
        memmove(&mem->files[pos], &mem->files[pos + 1],
                (mem->file_count - pos - 1) * sizeof(*mem->files));
        memmove(&c->last_use[pos], &c->last_use[pos + 1],
                (mem->file_count - pos - 1) * sizeof(*c->last_use));
    }
    mem->file_count--;
}

/**
 * @brief Load a filesystem object into libttak-managed memory and track its tree node.
 * @param mem Static-file memory manager.
 * @param fs_path Filesystem path to read.
 * @param size Number of bytes to load.
 * @param data_out Output pointer receiving the allocated payload.
 * @param node_out Output pointer receiving the libttak tree node.
 * @return true when the payload was loaded and registered successfully.
 */
static bool cwist_mem_create_payload(cwist_fix_server_mem *mem, const char *fs_path, size_t size,
                                     FILE *opened, void **data_out, ttak_mem_node_t **node_out) {
    if (!mem || !fs_path || !data_out || !node_out) {
        if (opened) fclose(opened);
        return false;
    }

    void *buffer =
        ttak_mem_alloc_safe(size ? size : 1, __TTAK_UNSAFE_MEM_FOREVER__, cwist_app_mem_now(), true,
                            false, true, true, TTAK_MEM_DEFAULT);
    if (!buffer) {
        fprintf(stderr, "[StaticMem] Failed to allocate %zu bytes via libttak for %s\n", size,
                fs_path);
        if (opened) fclose(opened);
        return false;
    }

    FILE *f = opened ? opened : fopen(fs_path, "rb");
    if (!f) {
        fprintf(stderr, "[StaticMem] Failed to open %s\n", fs_path);
        ttak_mem_free(buffer);
        return false;
    }

    size_t to_read = size;
    if (to_read > 0) {
        size_t read = fread(buffer, 1, to_read, f);
        if (read != to_read) {
            fprintf(stderr, "[StaticMem] Short read for %s (expected %zu, got %zu)\n", fs_path,
                    to_read, read);
            fclose(f);
            ttak_mem_free(buffer);
            return false;
        }
    }
    fclose(f);

    ttak_mem_node_t *node = ttak_mem_tree_add(&mem->file_tree, buffer, size ? size : 1,
                                              __TTAK_UNSAFE_MEM_FOREVER__, true);
    if (!node) {
        ttak_mem_free(buffer);
        return false;
    }

    *data_out = buffer;
    *node_out = node;
    return true;
}

/**
 * @brief Retire an old static-file node after a grace period so in-flight reads can finish.
 * @param mem Static-file memory manager.
 * @param node Previous libttak node to release.
 */
static void cwist_mem_release_node_delayed(cwist_fix_server_mem *mem, ttak_mem_node_t *node) {
    if (!mem || !node) return;
    uint64_t now = cwist_app_mem_now();
    pthread_mutex_lock(&node->lock);
    node->expires_tick = now + mem->retire_grace_ns;
    pthread_mutex_unlock(&node->lock);
    ttak_mem_node_release(node);
}

/**
 * @brief Drop one entry from the cache (#1576).
 *
 * Responses that still borrow the payload hold a reference on its node, so
 * the buffer is retired after the grace period like a hot-reloaded one.
 * Called under mem->lock.
 */
static void cwist_mem_evict(cwist_fix_server_mem *mem, cwist_file_t *entry) {
    if (mem->current_used >= entry->size)
        mem->current_used -= entry->size;
    else
        mem->current_used = 0;
    if (entry->node) cwist_mem_release_node_delayed(mem, entry->node);
    cwist_free(entry->path);
    cwist_free(entry->fs_path);
    cwist_mem_cancel_claim(mem, entry);
}

/**
 * @brief Evict least recently used entries until @p incoming bytes fit.
 * @return true when they fit (possibly without evicting anything).
 * Called under mem->lock.
 */
static bool cwist_mem_make_room(cwist_fix_server_mem *mem, size_t incoming) {
    if (mem->total_capacity != 0 && incoming > mem->total_capacity) return false;
    cwist_static_cache_t *c = cwist_static_cache_of(mem);
    while (!cwist_mem_has_capacity(mem, incoming, 0) && mem->file_count > 0 && c->last_use) {
        size_t victim = 0;
        for (size_t i = 1; i < mem->file_count; i++) {
            if (c->last_use[i] < c->last_use[victim]) victim = i;
        }
        cwist_mem_evict(mem, &mem->files[victim]);
    }
    return cwist_mem_has_capacity(mem, incoming, 0);
}

/**
 * @brief Read a whole regular file into a libttak buffer, without any lock.
 * @return The buffer (at least one byte), or NULL on allocation failure or a
 *         short read (the file changed underneath).
 */
static void *cwist_mem_read_fd(int fd, size_t size) {
    void *buffer =
        ttak_mem_alloc_safe(size ? size : 1, __TTAK_UNSAFE_MEM_FOREVER__, cwist_app_mem_now(), true,
                            false, true, true, TTAK_MEM_DEFAULT);
    if (!buffer) return NULL;
    size_t off = 0;
    while (off < size) {
        ssize_t n = pread(fd, (char *)buffer + off, size - off, (off_t)off);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) {
            ttak_mem_free(buffer);
            return NULL;
        }
        off += (size_t)n;
    }
    return buffer;
}

static bool cwist_mem_attach_entry(cwist_fix_server_mem *mem, cwist_file_t *entry,
                                   const char *fs_path, const struct stat *st, void *data,
                                   ttak_mem_node_t *node);
static cwist_file_t *cwist_mem_get_file(cwist_fix_server_mem *mem, const char *fs_path);

/**
 * @brief Admit a buffer read by cwist_mem_read_fd() as the entry for
 *        @p fs_path, evicting least recently used entries to make room.
 *        Consumes @p buffer on every path. Called under mem->lock.
 * @return The new entry, or NULL when it does not fit or memory ran out.
 */
static cwist_file_t *cwist_mem_adopt(cwist_fix_server_mem *mem, const char *fs_path,
                                     const struct stat *st, void *buffer) {
    size_t size = (size_t)st->st_size;
    if (!cwist_mem_make_room(mem, size)) {
        ttak_mem_free(buffer);
        return NULL;
    }
    ttak_mem_node_t *node = ttak_mem_tree_add(&mem->file_tree, buffer, size ? size : 1,
                                              __TTAK_UNSAFE_MEM_FOREVER__, true);
    if (!node) {
        ttak_mem_free(buffer);
        return NULL;
    }
    cwist_file_t *entry = cwist_mem_claim_entry(mem, fs_path);
    if (!entry) {
        ttak_mem_tree_remove(&mem->file_tree, node);
        ttak_mem_free(buffer);
        return NULL;
    }
    if (!cwist_mem_attach_entry(mem, entry, fs_path, st, buffer, node)) {
        /* attach_entry already removed the node from the tree. */
        ttak_mem_free(buffer);
        cwist_mem_cancel_claim(mem, entry);
        return NULL;
    }
    return entry;
}

/**
 * @brief Populate a registry entry with a freshly loaded static-file payload.
 * @param mem Static-file memory manager.
 * @param entry Registry entry to fill.
 * @param fs_path Filesystem path associated with the payload.
 * @param st Stat information for the file.
 * @param data Loaded file bytes.
 * @param node Libttak node tracking the payload.
 * @return true when the entry was attached successfully.
 */
static bool cwist_mem_attach_entry(cwist_fix_server_mem *mem, cwist_file_t *entry,
                                   const char *fs_path, const struct stat *st, void *data,
                                   ttak_mem_node_t *node) {
    if (!mem || !entry || !fs_path || !st) return false;
    char *path_copy = cwist_strdup(fs_path);
    if (!path_copy) {
        ttak_mem_tree_remove(&mem->file_tree, node);
        return false;
    }
    if (cwist_full_gc_enabled()) cwist_gc_scope_disown(path_copy);

    entry->path = NULL;
    entry->fs_path = path_copy;
    entry->data = data;
    entry->size = st->st_size;
    entry->last_mod = st->st_mtime;
    snprintf(entry->etag, sizeof(entry->etag), "\"%lx-%lx\"", (unsigned long)st->st_mtime,
             (unsigned long)st->st_size);
    cwist_http_format_date(st->st_mtime, entry->last_mod_hdr, sizeof(entry->last_mod_hdr));
    entry->node = node;

    mem->current_used += st->st_size;
    return true;
}

/**
 * @brief Register a new static file in the fixed-memory cache.
 * @param mem Static-file memory manager.
 * @param fs_path Filesystem path to cache.
 * @param st Stat information describing the file.
 * @param opened Optional already-confined stream; consumed on every path.
 * @return true when the file was admitted to the cache.
 */
static bool cwist_mem_register_file(cwist_fix_server_mem *mem, const char *fs_path,
                                    const struct stat *st, FILE *opened) {
    if (!mem || !fs_path || !st) {
        if (opened) fclose(opened);
        return false;
    }
    if (cwist_mem_get_file(mem, fs_path) != NULL) {
        if (opened) fclose(opened);
        return true;
    }
    if (!cwist_mem_has_capacity(mem, st->st_size, 0)) {
        fprintf(stderr, "[StaticMem] Skipping %s (size %zu exceeds capacity)\n", fs_path,
                st->st_size);
        if (opened) fclose(opened);
        return false;
    }
    cwist_file_t *entry = cwist_mem_claim_entry(mem, fs_path);
    if (!entry) {
        fprintf(stderr, "[StaticMem] Failed to allocate metadata entry for %s\n", fs_path);
        if (opened) fclose(opened);
        return false;
    }
    void *data = NULL;
    ttak_mem_node_t *node = NULL;
    if (!cwist_mem_create_payload(mem, fs_path, st->st_size, opened, &data, &node)) {
        cwist_mem_cancel_claim(mem, entry);
        return false;
    }
    if (!cwist_mem_attach_entry(mem, entry, fs_path, st, data, node)) {
        /* attach_entry already removed the node from file_tree; free payload. */
        ttak_mem_free(data);
        cwist_mem_cancel_claim(mem, entry);
        return false;
    }
    return true;
}

#endif /* __EMSCRIPTEN__ */

typedef struct cwist_route_entry {
    char *path;
    size_t path_len;  ///< Cached strlen(path); immutable after insert.
    char *name;
    bool has_params;
    cwist_http_method_t method;
    cwist_handler_func handler;
    cwist_handler_ex_func handler_ex; ///< Set instead of handler by the _ex routes.
    void *user_ctx;                   ///< Passed to handler_ex.
    /** Releases user_ctx; NULL when this entry does not own it (caller-owned,
     *  or a multiport clone sharing the root app's context). */
    cwist_handler_ctx_destroy_func ctx_destroy;
    cwist_ws_handler_func ws_handler;
    cwist_ws_handler_ex_func ws_handler_ex; ///< Set instead of ws_handler; called with user_ctx.
    cwist_ws_on_message_t ws_async_on_message;
    cwist_ws_on_open_t ws_async_on_open;
    cwist_ws_on_close_t ws_async_on_close;
    void *ws_async_user_data;
    size_t ws_async_max_message_bytes;
    /** Subprotocol an async route requires and answers with (a string
     *  with static storage), or NULL. */
    const char *ws_async_subprotocol;
    /** Origin list and deflate switch of a WebSocket route, or NULL for the
     *  defaults (#1573, #1587). */
    struct cwist_ws_route_policy *ws_policy;
    bool ws_policy_owned; ///< False in multiport clones, which share it.
    cwist_endpoint_opt_t opts;
    struct cwist_route_entry *next;
} cwist_route_entry;

typedef struct cwist_ws_route_policy {
    char **origins; ///< Copied allow-list; NULL when has_origins is false.
    size_t origin_count;
    bool has_origins;
    bool no_deflate;
} cwist_ws_route_policy;

/** Handler half of a route registration: exactly one of handler, handler_ex,
 *  ws_handler, ws_handler_ex or ws_async_on_message is set. user_ctx and
 *  ctx_destroy belong to handler_ex, ws_handler_ex or the async callbacks. */
typedef struct {
    cwist_handler_func handler;
    cwist_handler_ex_func handler_ex;
    void *user_ctx;
    cwist_handler_ctx_destroy_func ctx_destroy;
    cwist_ws_handler_func ws_handler;
    cwist_ws_handler_ex_func ws_handler_ex;
    /** Async WebSocket route: on_message set, the hooks optional. Its
     *  callbacks receive user_ctx, which ctx_destroy releases when set. */
    cwist_ws_on_message_t ws_async_on_message;
    cwist_ws_on_open_t ws_async_on_open;
    cwist_ws_on_close_t ws_async_on_close;
    size_t ws_async_max_message_bytes;
    const char *ws_async_subprotocol;
    /** Shared (not owned) WebSocket policy, for multiport clones. */
    cwist_ws_route_policy *ws_policy;
} cwist_route_target;

/** Context-carrying error handler. cwist_app and cwist_error_handler_entry
 *  are public structs with a frozen layout, so these live in the app's
 *  (opaque) route table instead. */
typedef struct cwist_error_handler_ex_entry {
    bool global; ///< Global handler; status_code is then unused.
    cwist_http_status_t status_code;
    cwist_error_handler_ex_func handler;
    void *user_ctx;
    cwist_handler_ctx_destroy_func destroy; ///< NULL when not owned (multiport clone).
    struct cwist_error_handler_ex_entry *next;
} cwist_error_handler_ex_entry;

struct cwist_route_table {
    size_t bucket_count;
    cwist_route_entry **buckets;
    cwist_route_entry *param_routes;
    cwist_error_handler_ex_entry *error_ex;
};

struct cwist_static_dir {
    char *url_prefix;
    char *fs_root;
    char *cache_control;
    struct cwist_static_dir *next;
};

typedef struct {
    cwist_middleware_node *current_mw_node;
    cwist_handler_func final_handler;
    void *handler_data;
} mw_executor_ctx;

typedef struct {
    cwist_static_dir *mapping;
    const char *relative_ptr;
    bool use_index;
} cwist_static_request_info;

static cwist_route_table *cwist_route_table_create(void);
static void cwist_route_table_destroy(cwist_route_table *table);
static bool cwist_route_table_insert(cwist_route_table *table, const char *path, const char *name,
                                     cwist_http_method_t method, const cwist_route_target *target,
                                     cwist_endpoint_opt_t opts);
static cwist_route_entry *cwist_route_table_lookup(cwist_route_table *table,
                                                   cwist_http_method_t method, const char *path);
static cwist_route_entry *cwist_route_table_match_params(cwist_route_table *table,
                                                         cwist_http_request *req,
                                                         cwist_http_method_t method);
static bool match_path(const char *pattern, const char *actual, cwist_query_map *params);
static void execute_chain(cwist_app *app, cwist_http_request *req, cwist_http_response *res,
                          cwist_handler_func final_handler, void *handler_data);
static bool cwist_prepare_static(cwist_app *app, cwist_http_request *req,
                                 cwist_static_request_info *info);
static void cwist_static_handler(cwist_http_request *req, cwist_http_response *res);
static void cwist_multiport_destroy_owned_subapps(cwist_app *root);
static void cwist_multiport_unlink_app(cwist_app *app);
#if defined(CWIST_PLATFORM_HOSTED)
static cwist_app *cwist_multiport_root_of(cwist_app *app);
#endif
static void cwist_multiport_h3_copy_tunables(cwist_http3_context *dst,
                                             const cwist_http3_context *src);

/**
 * @brief Detect whether a route pattern contains colon-prefixed path parameters.
 * @param path Route pattern to inspect.
 * @return true when the path contains parameter segments.
 */
static bool route_has_params(const char *path) {
    if (!path) return false;
    return strchr(path, ':') != NULL;
}

/**
 * @brief Hash a method/path pair into the fixed route-table bucket space.
 * @param method HTTP method associated with the route.
 * @param path Route path string.
 * @param bucket_count Number of buckets in the route table.
 * @return Bucket index for the route.
 */
static size_t cwist_route_hash(cwist_http_method_t method, const char *path, size_t path_len,
                               size_t bucket_count) {
    const unsigned long long FNV_OFFSET = 1469598103934665603ULL;
    const unsigned long long FNV_PRIME = 1099511628211ULL;
    unsigned long long hash = FNV_OFFSET ^ (unsigned long long)method;
    const unsigned char *ptr = (const unsigned char *)path;
    for (size_t i = 0; i < path_len; i++) {
        hash ^= (unsigned long long)ptr[i];
        hash *= FNV_PRIME;
    }
    return (size_t)(hash % bucket_count);
}

/* Run and forget an entry's context destructor, if it owns one. */
static void cwist_route_entry_release_ctx(cwist_route_entry *entry) {
    if (entry->ctx_destroy) entry->ctx_destroy(entry->user_ctx);
    entry->user_ctx = NULL;
    entry->ctx_destroy = NULL;
}

static void cwist_route_entry_set_target(cwist_route_entry *entry,
                                         const cwist_route_target *target) {
    entry->handler = target->handler;
    entry->handler_ex = target->handler_ex;
    entry->user_ctx = target->user_ctx;
    entry->ctx_destroy = target->ctx_destroy;
    entry->ws_handler = target->ws_handler;
    entry->ws_handler_ex = target->ws_handler_ex;
    entry->ws_async_on_message = target->ws_async_on_message;
    entry->ws_async_on_open = target->ws_async_on_open;
    entry->ws_async_on_close = target->ws_async_on_close;
    entry->ws_async_user_data = target->ws_async_on_message ? target->user_ctx : NULL;
    entry->ws_async_max_message_bytes = target->ws_async_max_message_bytes;
    entry->ws_async_subprotocol = target->ws_async_subprotocol;
}

static cwist_route_entry *cwist_route_entry_create(const char *path, const char *name,
                                                   cwist_http_method_t method,
                                                   const cwist_route_target *target,
                                                   cwist_endpoint_opt_t opts) {
    cwist_route_entry *entry = (cwist_route_entry *)cwist_alloc(sizeof(cwist_route_entry));
    if (!entry) return NULL;
    entry->path = cwist_strdup(path ? path : "/");
    entry->name = name ? cwist_strdup(name) : NULL;
    if (!entry->path || (name && !entry->name)) {
        cwist_free(entry->path);
        cwist_free(entry->name);
        cwist_free(entry);
        return NULL;
    }
    entry->path_len = strlen(entry->path);
    entry->method = method;
    cwist_route_entry_set_target(entry, target);
    entry->ws_policy = target->ws_policy;
    entry->ws_policy_owned = false;
    entry->opts = opts;
    entry->has_params = route_has_params(entry->path);
    entry->next = NULL;
    if (cwist_full_gc_enabled()) {
        cwist_gc_scope_disown(entry);
        cwist_gc_scope_disown(entry->path);
        cwist_gc_scope_disown(entry->name);
    }
    return entry;
}

/**
 * @brief Destroy one route entry, its owned strings, and its owned context.
 * @param entry Route entry to release.
 */
static void cwist_ws_route_policy_clear_origins(cwist_ws_route_policy *p) {
    for (size_t i = 0; i < p->origin_count; i++) cwist_free(p->origins[i]);
    cwist_free(p->origins);
    p->origins = NULL;
    p->origin_count = 0;
    p->has_origins = false;
}

static void cwist_route_entry_free(cwist_route_entry *entry) {
    if (!entry) return;
    if (entry->ws_policy_owned && entry->ws_policy) {
        cwist_ws_route_policy_clear_origins(entry->ws_policy);
        cwist_free(entry->ws_policy);
    }
    cwist_route_entry_release_ctx(entry);
    cwist_free(entry->path);
    cwist_free(entry->name);
    cwist_free(entry);
}

static cwist_route_table *cwist_route_table_create(void) {
    cwist_route_table *table = (cwist_route_table *)cwist_alloc(sizeof(cwist_route_table));
    if (!table) return NULL;
    table->bucket_count = CWIST_ROUTE_BUCKETS;
    table->buckets =
        (cwist_route_entry **)cwist_alloc_array(table->bucket_count, sizeof(cwist_route_entry *));
    if (!table->buckets) {
        cwist_free(table);
        return NULL;
    }
    if (cwist_full_gc_enabled()) {
        cwist_gc_scope_disown(table);
        cwist_gc_scope_disown(table->buckets);
    }
    table->param_routes = NULL;
    table->error_ex = NULL;
    return table;
}

static void error_ex_entry_free(cwist_error_handler_ex_entry *e) {
    if (e->destroy) e->destroy(e->user_ctx);
    cwist_free(e);
}

/* Unlink and release the context-carrying handler for @p status, or the
 * global one. */
static void error_ex_remove(cwist_route_table *table, bool global, cwist_http_status_t status) {
    if (!table) return;
    for (cwist_error_handler_ex_entry **link = &table->error_ex; *link; link = &(*link)->next) {
        cwist_error_handler_ex_entry *e = *link;
        if (e->global == global && (global || e->status_code == status)) {
            *link = e->next;
            error_ex_entry_free(e);
            return;
        }
    }
}

static cwist_error_handler_ex_entry *error_ex_find(const cwist_route_table *table, bool global,
                                                   cwist_http_status_t status) {
    if (!table) return NULL;
    for (cwist_error_handler_ex_entry *e = table->error_ex; e; e = e->next) {
        if (e->global == global && (global || e->status_code == status)) return e;
    }
    return NULL;
}

/* Takes ownership of user_ctx: on failure the destructor runs here. */
static bool error_ex_put(cwist_route_table *table, bool global, cwist_http_status_t status,
                         cwist_error_handler_ex_func handler, void *user_ctx,
                         cwist_handler_ctx_destroy_func destroy) {
    cwist_error_handler_ex_entry *e =
        (cwist_error_handler_ex_entry *)cwist_alloc(sizeof(*e));
    if (!e) {
        if (destroy) destroy(user_ctx);
        return false;
    }
    e->global = global;
    e->status_code = status;
    e->handler = handler;
    e->user_ctx = user_ctx;
    e->destroy = destroy;
    if (cwist_full_gc_enabled()) cwist_gc_scope_disown(e);
    cwist_error_handler_ex_entry *old = error_ex_find(table, global, status);
    if (old && user_ctx && old->user_ctx == user_ctx) old->destroy = NULL;
    error_ex_remove(table, global, status);
    e->next = table->error_ex;
    table->error_ex = e;
    return true;
}

/**
 * @brief Destroy the route table, including static and parameterized route chains.
 * @param table Route table to release.
 */
static void cwist_route_table_destroy(cwist_route_table *table) {
    if (!table) return;
    for (size_t i = 0; i < table->bucket_count; i++) {
        cwist_route_entry *curr = table->buckets[i];
        while (curr) {
            cwist_route_entry *next = curr->next;
            cwist_route_entry_free(curr);
            curr = next;
        }
    }
    cwist_free(table->buckets);

    cwist_route_entry *param = table->param_routes;
    while (param) {
        cwist_route_entry *next = param->next;
        cwist_route_entry_free(param);
        param = next;
    }
    while (table->error_ex) {
        cwist_error_handler_ex_entry *next = table->error_ex->next;
        error_ex_entry_free(table->error_ex);
        table->error_ex = next;
    }
    cwist_free(table);
}

/**
 * @brief Add a route, or replace the target of an existing exact route.
 *
 * The table takes ownership of target->user_ctx when target->ctx_destroy is
 * set; on failure the destructor runs before returning, so the caller never
 * has to clean up a context it handed over.
 * @return true when the route is in the table.
 */
static bool cwist_route_table_insert(cwist_route_table *table, const char *path, const char *name,
                                     cwist_http_method_t method, const cwist_route_target *target,
                                     cwist_endpoint_opt_t opts) {
    cwist_route_entry *entry =
        (table && path) ? cwist_route_entry_create(path, name, method, target, opts) : NULL;
    if (!entry) {
        if (target->ctx_destroy) target->ctx_destroy(target->user_ctx);
        return false;
    }

    if (entry->has_params) {
        cwist_route_entry *curr = table->param_routes;
        while (curr) {
            if (curr->method == method && strcmp(curr->path, entry->path) == 0) {
                if (!target->user_ctx || curr->user_ctx != target->user_ctx) {
                    cwist_route_entry_release_ctx(curr);
                }
                cwist_route_entry_set_target(curr, target);
                curr->opts = opts;
                if (entry->name) {
                    cwist_free(curr->name);
                    curr->name = entry->name;
                    entry->name = NULL;
                }
                entry->ctx_destroy = NULL;
                cwist_route_entry_free(entry);
                return true;
            }
            curr = curr->next;
        }
        entry->next = table->param_routes;
        table->param_routes = entry;
        return true;
    }

    size_t idx = cwist_route_hash(method, entry->path, entry->path_len, table->bucket_count);
    cwist_route_entry **bucket = &table->buckets[idx];
    cwist_route_entry *curr = *bucket;
    while (curr) {
        if (!curr->has_params && curr->method == method && strcmp(curr->path, entry->path) == 0) {
            /* Re-registering the same non-NULL context keeps it alive; anything else
             * releases the old one before the new target takes over. */
            if (!target->user_ctx || curr->user_ctx != target->user_ctx) {
                cwist_route_entry_release_ctx(curr);
            }
            cwist_route_entry_set_target(curr, target);
            curr->opts = opts;
            /* The replacement entry never owned the context now in curr. */
            entry->ctx_destroy = NULL;
            cwist_route_entry_free(entry);
            return true;
        }
        curr = curr->next;
    }

    entry->next = *bucket;
    *bucket = entry;
    return true;
}

static cwist_route_entry *cwist_route_table_lookup(cwist_route_table *table,
                                                   cwist_http_method_t method, const char *path) {
    if (!table || !path) return NULL;
    /* One scan of the path: length feeds both the hash and the compare. */
    size_t path_len = strlen(path);
    size_t idx = cwist_route_hash(method, path, path_len, table->bucket_count);
    cwist_route_entry *curr = table->buckets[idx];

    uint64_t path_u64 = 0;
    const bool use_fast_path = (path_len <= 8);
    if (use_fast_path) {
        memcpy(&path_u64, path, path_len); // Safe copy
    }

    while (curr) {
        if (curr->method == method) {
            if (use_fast_path) {
                /* Length is cached on the entry; immutable after insert. */
                if (curr->path_len == path_len) {
                    uint64_t curr_u64 = 0;
                    memcpy(&curr_u64, curr->path, curr->path_len);
                    if (path_u64 == curr_u64) return curr;
                }
            } else {
                if (curr->path_len == path_len && memcmp(curr->path, path, path_len) == 0) {
                    return curr;
                }
            }
        }
        curr = curr->next;
    }
    return NULL;
}

static cwist_route_entry *cwist_route_table_match_params(cwist_route_table *table,
                                                         cwist_http_request *req,
                                                         cwist_http_method_t method) {
    if (!table || !req || !req->path || !req->path->data) return NULL;
    cwist_route_entry *curr = table->param_routes;
    while (curr) {
        if (curr->method == method) {
            if (!req->path_params) {
                /* Probe without capturing: no heap alloc, no map clearing per
                 * candidate. Only a confirmed match pays for the params map. */
                if (match_path(curr->path, req->path->data, NULL)) {
                    req->path_params = cwist_query_map_create();
                    if (!req->path_params) return NULL;
                    match_path(curr->path, req->path->data, req->path_params);
                    return curr;
                }
            } else if (match_path(curr->path, req->path->data, req->path_params)) {
                return curr;
            }
        }
        curr = curr->next;
    }
    return NULL;
}

static bool cwist_route_table_path_allows(cwist_route_table *table, const char *path,
                                          cwist_http_method_t method) {
    if (cwist_route_table_lookup(table, method, path)) return true;
    for (cwist_route_entry *route = table->param_routes; route; route = route->next) {
        if (route->method == method && match_path(route->path, path, NULL)) return true;
    }
    return false;
}

/**
 * @brief Decode a static-file URI path without form-urlencoding semantics.
 * @return Number of bytes written to dst, or -1 for malformed input.
 */
static ssize_t cwist_url_decode_path(const char *src, char *dst, size_t dst_size) {
    size_t i = 0, j = 0;
    while (src[i]) {
        if (j + 1 >= dst_size) return -1;
        if (src[i] == '%') {
            if (!src[i + 1] || !src[i + 2] || !isxdigit((unsigned char)src[i + 1]) ||
                !isxdigit((unsigned char)src[i + 2]))
                return -1;
            char hex[3] = {src[i + 1], src[i + 2], '\0'};
            unsigned long decoded = strtoul(hex, NULL, 16);
            if (decoded == 0 || decoded < 0x20 || decoded == 0x7f) return -1;
            dst[j++] = (char)decoded;
            i += 3;
        } else {
            dst[j++] = src[i++];
        }
    }
    dst[j] = '\0';
    return (ssize_t)j;
}

/**
 * @brief Reject static-file paths that attempt parent-directory traversal.
 * @param path Relative path component derived from the request.
 * @return true when the path contains `..` traversal segments.
 */
static bool cwist_path_has_parent_ref(const char *path) {
    if (!path) return false;
    const char *cursor = path;
    while (*cursor) {
        if (*cursor == '.') {
            char prev = (cursor == path) ? '/' : *(cursor - 1);
            char next = *(cursor + 1);
            if (prev == '/' && next == '.' && (cursor[2] == '/' || cursor[2] == '\0')) {
                return true;
            }
        }
        cursor++;
    }
    return false;
}

/**
 * @brief Match a request path against one configured static-directory mapping.
 * @param entry Static-directory mapping candidate.
 * @param req_path Request path to inspect.
 * @param relative_ptr Output pointer receiving the unmatched suffix inside the mapping.
 * @param use_index Output flag indicating whether an index file should be served.
 * @return true when the request is covered by the mapping.
 */
static bool cwist_static_match_entry(const cwist_static_dir *entry, const char *req_path,
                                     const char **relative_ptr, bool *use_index) {
    if (!entry || !req_path || req_path[0] == '\0') return false;
    size_t prefix_len = strlen(entry->url_prefix);
    if (prefix_len == 0) return false;
    if (prefix_len == 1 && entry->url_prefix[0] == '/') {
        if (req_path[0] != '/') return false;
        if (req_path[1] == '\0') {
            if (use_index) *use_index = true;
            if (relative_ptr) *relative_ptr = NULL;
        } else {
            if (use_index) *use_index = false;
            if (relative_ptr) *relative_ptr = req_path + 1;
        }
        return true;
    }

    if (strncmp(req_path, entry->url_prefix, prefix_len) != 0) {
        return false;
    }

    char separator = req_path[prefix_len];
    if (separator == '\0') {
        if (use_index) *use_index = true;
        if (relative_ptr) *relative_ptr = NULL;
        return true;
    }
    if (separator != '/') {
        return false;
    }
    if (use_index) *use_index = false;
    if (relative_ptr) *relative_ptr = req_path + prefix_len + 1;
    return true;
}

/**
 * @brief Resolve a request path to one configured static directory before routing.
 * @param app Application that owns the static mappings.
 * @param req Incoming request to inspect.
 * @param info Output structure receiving the resolved mapping details.
 * @return true when the request should be served by the static-file handler.
 */
static bool cwist_prepare_static(cwist_app *app, cwist_http_request *req,
                                 cwist_static_request_info *info) {
#if !defined(CWIST_PLATFORM_HOSTED)
    /* No filesystem-backed static cache in WASM hosts. */
    (void)app;
    (void)req;
    (void)info;
    return false;
#else
    if (!app || !req || !req->path || !req->path->data) return false;
    if (!app->static_dirs) return false;
    if (req->method != CWIST_HTTP_GET && req->method != CWIST_HTTP_HEAD) return false;

    cwist_static_dir *entry = app->static_dirs;
    const char *path = req->path->data;
    while (entry) {
        bool use_index = false;
        const char *relative = NULL;
        if (cwist_static_match_entry(entry, path, &relative, &use_index)) {
            if (info) {
                info->mapping = entry;
                info->relative_ptr = relative;
                info->use_index = use_index;
            }
            return true;
        }
        entry = entry->next;
    }
    return false;
#endif
}

#if defined(CWIST_PLATFORM_HOSTED)
/* Files larger than this are not copied into the static RAM cache; they are
 * streamed from disk instead (#1576). CWIST_STATIC_CACHE_MAX_FILE overrides. */
#define CWIST_STATIC_CACHE_FILE_MAX_DEFAULT CWIST_MIB(8)

/* Static RAM cache budget when the app sets none (#1576). */
#define CWIST_STATIC_CACHE_DEFAULT_MAX CWIST_MIB(256)

static size_t cwist_static_cache_file_max(void) {
    static _Atomic size_t cached = SIZE_MAX;
    size_t v = atomic_load_explicit(&cached, memory_order_relaxed);
    if (v == SIZE_MAX) {
        v = CWIST_STATIC_CACHE_FILE_MAX_DEFAULT;
        const char *env = getenv("CWIST_STATIC_CACHE_MAX_FILE");
        if (env && *env) {
            char *end = NULL;
            unsigned long long parsed = strtoull(env, &end, 10);
            if (end && *end == '\0' && env[0] != '-' && parsed < SIZE_MAX) v = (size_t)parsed;
        }
        atomic_store_explicit(&cached, v, memory_order_relaxed);
    }
    return v;
}

/* Dotfiles (#1668): a path segment that starts with "." (".env", ".git",
 * ".htpasswd") is not served from a static directory and not cached, except
 * ".well-known" (RFC 8615). CWIST_STATIC_ALLOW_DOTFILES=1 serves them all. */
static bool cwist_static_allow_dotfiles(void) {
    static _Atomic int cached = -1;
    int v = atomic_load_explicit(&cached, memory_order_relaxed);
    if (v < 0) {
        const char *env = getenv("CWIST_STATIC_ALLOW_DOTFILES");
        v = env && strcmp(env, "1") == 0;
        atomic_store_explicit(&cached, v, memory_order_relaxed);
    }
    return v == 1;
}

static bool cwist_static_name_hidden(const char *name, size_t len) {
    if (len == 0 || name[0] != '.') return false;
    if (len == 11 && memcmp(name, ".well-known", 11) == 0) return false;
    return !cwist_static_allow_dotfiles();
}

/* True when any segment of the decoded relative path is a hidden name. */
static bool cwist_static_path_hidden(const char *path) {
    if (!path) return false;
    while (*path) {
        while (*path == '/') path++;
        const char *end = strchr(path, '/');
        size_t len = end ? (size_t)(end - path) : strlen(path);
        if (cwist_static_name_hidden(path, len)) return true;
        path += len;
    }
    return false;
}

/* Directory depth the startup scan descends to below a static root. */
#define CWIST_STATIC_SCAN_MAX_DEPTH 32

/**
 * @brief Recursively scan a static root directory to size or populate the fixed-memory cache.
 *
 * Symbolic links to directories are not followed (#1580): two links back to
 * an ancestor made the walk grow like 2^40, and a link to / walked the whole
 * filesystem, all before the server accepted a connection. Files reached
 * that way are still served on request, through the confined lookup in
 * cwist_static_handler(). A symlinked regular file is still scanned; loading
 * it goes through cwist_file_open_confined(), which refuses a target
 * outside the root.
 *
 * @param fs_root Filesystem directory to scan.
 * @param total_size Running byte total accumulated during the scan.
 * @param mem Static-file memory manager to populate when not in dry-run mode.
 * @param dry_run When true, only compute the required capacity.
 * @param depth Directory depth below the static root.
 */
static void cwist_scan_recursive(const char *fs_root, size_t *total_size, cwist_fix_server_mem *mem,
                                 bool dry_run, int depth) {
    if (depth > CWIST_STATIC_SCAN_MAX_DEPTH) return;
    DIR *d = opendir(fs_root);
    if (!d) return;

    struct dirent *dir;
    char full_path[PATH_MAX];
    struct stat st;

    while ((dir = readdir(d)) != NULL) {
        if (strcmp(dir->d_name, ".") == 0 || strcmp(dir->d_name, "..") == 0) continue;
        if (cwist_static_name_hidden(dir->d_name, strlen(dir->d_name))) continue;

        int pn = snprintf(full_path, sizeof(full_path), "%s/%s", fs_root, dir->d_name);
        if (pn < 0 || (size_t)pn >= sizeof(full_path)) continue;
        if (lstat(full_path, &st) == -1) continue;
        bool via_link = S_ISLNK(st.st_mode);
        if (via_link && stat(full_path, &st) == -1) continue;

        if (S_ISDIR(st.st_mode)) {
            if (!via_link) cwist_scan_recursive(full_path, total_size, mem, dry_run, depth + 1);
        } else if (S_ISREG(st.st_mode)) {
            if (dry_run) {
                if (total_size) *total_size += st.st_size;
            } else if (mem) {
                /* Files the cache would refuse stay on disk and are streamed
                 * on request (#1576): do not read them at startup. */
                if ((size_t)st.st_size > cwist_static_cache_file_max() ||
                    !cwist_mem_has_capacity(mem, (size_t)st.st_size, 0))
                    continue;
                char canonical[PATH_MAX];
                if (!realpath(full_path, canonical)) continue;
                int fd = cwist_file_open_confined(fs_root, canonical);
                FILE *opened = NULL;
                if (fd >= 0) {
                    if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode)) opened = fdopen(fd, "rb");
                    if (!opened) close(fd);
                }
                if (opened && !cwist_mem_register_file(mem, canonical, &st, opened)) {
                    fprintf(stderr, "[StaticMem] Failed to load %s\n", canonical);
                }
            }
        }
    }
    closedir(d);
}

/**
 * @brief Initialize the static-file fixed-memory cache based on configured directories.
 * @param app Application whose static mappings should be scanned and cached.
 */
static void cwist_mem_init(cwist_app *app) {
    if (!app || !app->static_dirs) return;

    cwist_static_cache_t *cache = cwist_alloc(sizeof(*cache));
    if (cache) {
        memset(cache, 0, sizeof(*cache));
        if (cwist_full_gc_enabled()) cwist_gc_scope_disown(cache);
    }
    app->mem_manager = cache ? &cache->pub : NULL;
    if (!app->mem_manager) {
        /* The server keeps running (#341), but static files are only ever
         * served from this cache: without it cwist_static_handler() answers
         * 500 "Server memory not initialized" for every static path. */
        fprintf(stderr, "[StaticMem] Out of memory; static files will answer 500\n");
        return;
    }
    app->mem_manager->check_interval_ms = 2000;
    pthread_mutex_init(&app->mem_manager->lock, NULL);
    app->mem_manager->retire_grace_ns = CWIST_STATIC_RETIRE_NS;
    ttak_mem_tree_init(&app->mem_manager->file_tree);

    size_t total_size = 0;
    cwist_static_dir *curr = app->static_dirs;
    while (curr) {
        cwist_scan_recursive(curr->fs_root, &total_size, NULL, true, 0);
        curr = curr->next;
    }

    if (app->max_mem_space > 0) {
        app->mem_manager->total_capacity = app->max_mem_space;
    } else {
        if (total_size == 0) total_size = CWIST_MIB(1);
        /* Bounded by default (#1576): the cache is filled at startup, so an
         * unbounded budget read the whole tree into RAM. Files beyond it are
         * streamed from disk; cwist_app_set_max_memspace() sets the budget. */
        app->mem_manager->total_capacity = total_size > CWIST_STATIC_CACHE_DEFAULT_MAX / 2
                                               ? CWIST_STATIC_CACHE_DEFAULT_MAX
                                               : total_size * 2;
    }

    app->mem_manager->current_used = 0;

    // Load files
    curr = app->static_dirs;
    while (curr) {
        cwist_scan_recursive(curr->fs_root, NULL, app->mem_manager, false, 0);
        curr = curr->next;
    }

    printf("Server Memory Initialized: %zu used / %zu total bytes (%zu files)\n",
           app->mem_manager->current_used, app->mem_manager->total_capacity,
           app->mem_manager->file_count);
}

static cwist_file_t *cwist_mem_get_file(cwist_fix_server_mem *mem, const char *fs_path);

/**
 * @brief Reload a cached static file after detecting a modification on disk.
 *
 * The file is read without mem->lock. The entry is then replaced only if it
 * still describes the version the watcher saw (@p old_mod, @p old_size). A
 * new version the cache cannot hold (too large, or no room even after
 * eviction) drops the entry, so requests stream the current file from disk
 * instead of being served the stale copy (#1576).
 * @param mem Static-file memory manager.
 * @param fs_path Canonical path of the cached file.
 * @param old_mod Modification time recorded in the entry.
 * @param old_size Size recorded in the entry.
 * @return true when the entry now holds the new contents.
 */
/* noinline: inlined into cwist_mem_watcher(), GCC with -fsanitize=address
 * reports a false -Wstringop-overflow on the watcher_running load. */
__attribute__((noinline)) static bool cwist_mem_refresh_file(cwist_fix_server_mem *mem,
                                                             const char *fs_path, time_t old_mod,
                                                             size_t old_size) {
    if (!mem || !fs_path) return false;
    char root[PATH_MAX];
    int root_len = snprintf(root, sizeof(root), "%s", fs_path);
    char *slash = root_len > 0 ? strrchr(root, '/') : NULL;
    if (root_len < 0 || root_len >= (int)sizeof(root) || !slash) return false;
    if (slash == root) {
        slash[1] = '\0';
    } else {
        *slash = '\0';
    }
    struct stat st;
    void *data = NULL;
    int fd = cwist_file_open_confined(root, fs_path);
    if (fd >= 0) {
        if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode) &&
            (size_t)st.st_size <= cwist_static_cache_file_max())
            data = cwist_mem_read_fd(fd, (size_t)st.st_size);
        close(fd);
    }

    bool refreshed = false;
    pthread_mutex_lock(&mem->lock);
    cwist_file_t *entry = cwist_mem_get_file(mem, fs_path);
    if (entry && entry->last_mod == old_mod && entry->size == old_size) {
        /* Drop the stale copy first, so its bytes count as free room. */
        cwist_mem_evict(mem, entry);
        if (data) {
            refreshed = cwist_mem_adopt(mem, fs_path, &st, data) != NULL;
            data = NULL;
        }
        if (!refreshed)
            fprintf(stderr, "[StaticMem] %s changed and is now served from disk\n", fs_path);
    }
    pthread_mutex_unlock(&mem->lock);
    if (data) ttak_mem_free(data);
    return refreshed;
}
static void *cwist_mem_watcher(void *arg) {
    cwist_app *app = (cwist_app *)arg;
    cwist_fix_server_mem *mem = app->mem_manager;

    /* watcher_running is a plain bool in the public layout; every access
     * goes through __atomic builtins instead of changing its type (#351). */
    while (__atomic_load_n(&mem->watcher_running, __ATOMIC_ACQUIRE)) {
        unsigned int remaining_ms = mem->check_interval_ms;
        while (remaining_ms > 0 && __atomic_load_n(&mem->watcher_running, __ATOMIC_ACQUIRE)) {
            unsigned int slice_ms = remaining_ms > 100U ? 100U : remaining_ms;
            struct timespec req_ts = {
                .tv_sec = 0,
                .tv_nsec = (long)slice_ms * 1000000L,
            };
            nanosleep(&req_ts, NULL);
            remaining_ms -= slice_ms;
        }
        if (!__atomic_load_n(&mem->watcher_running, __ATOMIC_ACQUIRE)) break;

        /* One entry at a time: the stat and the re-read happen without
         * mem->lock, so a large reload does not stall static requests
         * (#1576). Entries added or evicted meanwhile may be skipped or seen
         * twice in this pass; the next pass catches up. */
        for (size_t i = 0;;) {
            if (!__atomic_load_n(&mem->watcher_running, __ATOMIC_ACQUIRE)) break;
            char path[PATH_MAX];
            time_t old_mod;
            size_t old_size;
            pthread_mutex_lock(&mem->lock);
            if (i >= mem->file_count) {
                pthread_mutex_unlock(&mem->lock);
                break;
            }
            int pn = snprintf(path, sizeof(path), "%s", mem->files[i].fs_path);
            old_mod = mem->files[i].last_mod;
            old_size = mem->files[i].size;
            pthread_mutex_unlock(&mem->lock);
            if (pn < 0 || (size_t)pn >= sizeof(path)) {
                i++;
                continue;
            }
            struct stat st;
            if (stat(path, &st) != 0) {
                bool evicted = false;
                if (errno == ENOENT || errno == ENOTDIR) {
                    pthread_mutex_lock(&mem->lock);
                    cwist_file_t *entry = cwist_mem_get_file(mem, path);
                    if (entry && entry->last_mod == old_mod && entry->size == old_size) {
                        cwist_mem_evict(mem, entry);
                        evicted = true;
                    }
                    pthread_mutex_unlock(&mem->lock);
                }
                if (!evicted) i++;
                continue;
            }
            /* Any change counts: a deploy or rollback that restores an older
             * mtime (rsync -t, tar, git checkout) must reload too. */
            if (st.st_mtime == old_mod && (size_t)st.st_size == old_size) {
                i++;
                continue;
            }
            if (cwist_mem_refresh_file(mem, path, old_mod, old_size)) {
                printf("[Hot Reload] Updated: %s\n", path);
            }
            i++;
        }
    }
    return NULL;
}

static cwist_file_t *cwist_mem_get_file(cwist_fix_server_mem *mem, const char *fs_path) {
    if (!mem || !fs_path) return NULL;
    size_t lo = 0, hi = mem->file_count;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        int cmp = strcmp(mem->files[mid].fs_path, fs_path);
        if (cmp == 0) return &mem->files[mid];
        if (cmp < 0)
            lo = mid + 1;
        else
            hi = mid;
    }
    return NULL;
}
#endif /* __EMSCRIPTEN__ */

static char *cwist_normalize_prefix(const char *prefix) {
    if (!prefix || prefix[0] == '\0') {
        return cwist_strdup("/");
    }

    size_t len = strlen(prefix);
    bool needs_leading_slash = prefix[0] != '/';
    char *buffer = (char *)cwist_alloc(len + needs_leading_slash + 1);
    if (!buffer) {
        return NULL;
    }

    if (needs_leading_slash) {
        buffer[0] = '/';
        memcpy(buffer + 1, prefix, len + 1);
        len += 1;
    } else {
        memcpy(buffer, prefix, len + 1);
    }

    while (len > 1 && buffer[len - 1] == '/') {
        buffer[len - 1] = '\0';
        len--;
    }

    return buffer;
}

static char *cwist_normalize_directory(const char *directory) {
    if (!directory || directory[0] == '\0') {
        directory = ".";
    }
    char resolved[PATH_MAX];
    if (realpath(directory, resolved)) {
        char *copy = cwist_strdup(resolved);
        if (copy && cwist_full_gc_enabled()) cwist_gc_scope_disown(copy);
        return copy;
    }
    /* Fallback when the path does not yet exist: strip trailing slashes */
    size_t len = strlen(directory);
    while (len > 1 && directory[len - 1] == '/') {
        len--;
    }
    char *copy = (char *)cwist_alloc(len + 1);
    if (!copy) return NULL;
    memcpy(copy, directory, len);
    copy[len] = '\0';
    if (cwist_full_gc_enabled()) cwist_gc_scope_disown(copy);
    return copy;
}

#if defined(CWIST_PLATFORM_HOSTED)
/**
 * @brief Cleanup hook used when a response borrows a static-file cache payload.
 * @param ptr Borrowed body pointer.
 * @param len Borrowed body length.
 * @param ctx Cache entry that owns the libttak node.
 */
static void cwist_static_release_body(const void *ptr, size_t len, void *ctx) {
    (void)ptr;
    (void)len;
    ttak_mem_node_t *node = (ttak_mem_node_t *)ctx;
    if (node) {
        ttak_mem_node_release(node);
    }
}

/**
 * @brief Serve a static file response from the fixed-memory cache or disk fallback.
 * @param req Incoming request targeting a static mapping.
 * @param res Response object to populate.
 */
/** Parse one or more ASCII digits at @p p into @p out. Returns the first
 * byte after them, or NULL when there is no digit or the value overflows. */
static const char *static_range_digits(const char *p, uint64_t *out) {
    uint64_t v = 0;
    const char *s = p;
    while (*p >= '0' && *p <= '9') {
        unsigned d = (unsigned)(*p - '0');
        if (v > (UINT64_MAX - d) / 10) return NULL;
        v = v * 10 + d;
        p++;
    }
    if (p == s) return NULL;
    *out = v;
    return p;
}

/* Cache-Control for static files without one of their own. No "public": a
 * shared cache must not reuse a response to a request with Authorization
 * unless the response allows it (RFC 9111 Section 3.5), and "public" would,
 * for a static directory served behind authentication. */
#define CWIST_STATIC_DEFAULT_CACHE "max-age=3600"

/* One static file as the handler serves it: a pinned cache entry, or an
 * open, confined descriptor when the cache does not hold the file. */
typedef struct {
    size_t size;
    time_t last_mod;
    char etag[sizeof(((cwist_file_t *)0)->etag)];
    char last_mod_hdr[sizeof(((cwist_file_t *)0)->last_mod_hdr)];
    const char *data;      /* cache payload, or NULL */
    ttak_mem_node_t *node; /* reference held on the payload, or NULL */
    int fd;                /* disk file, or -1 */
} cwist_static_src_t;

/* Copy a cache entry and pin its payload. Called under mem->lock. */
static void cwist_static_src_from_entry(cwist_static_src_t *src, const cwist_file_t *file) {
    src->size = file->size;
    src->last_mod = file->last_mod;
    memcpy(src->etag, file->etag, sizeof(src->etag));
    memcpy(src->last_mod_hdr, file->last_mod_hdr, sizeof(src->last_mod_hdr));
    src->data = (const char *)file->data;
    src->node = file->node;
    if (src->node) ttak_mem_node_acquire(src->node);
    src->fd = -1;
}

/* Release whatever @p src still holds (the response did not take it). */
static void cwist_static_src_release(cwist_static_src_t *src) {
    if (src->node) ttak_mem_node_release(src->node);
    src->node = NULL;
    if (src->fd >= 0) close(src->fd);
    src->fd = -1;
}

/* Look @p canonical up in the cache, admitting it when it is small enough
 * and fits; otherwise leave @p src describing the open disk file. Takes
 * ownership of @p fd. Returns false only when nothing can be served. */
static bool cwist_static_src_open(cwist_fix_server_mem *mem, const char *canonical, int fd,
                                  cwist_static_src_t *src) {
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        close(fd);
        return false;
    }
    if (mem) {
        pthread_mutex_lock(&mem->lock);
        cwist_file_t *file = cwist_mem_get_file(mem, canonical);
        bool admit = !file && (size_t)st.st_size <= cwist_static_cache_file_max() &&
                     (mem->total_capacity == 0 || (size_t)st.st_size <= mem->total_capacity);
        if (file) {
            cwist_mem_touch(mem, file);
            cwist_static_src_from_entry(src, file);
            pthread_mutex_unlock(&mem->lock);
            close(fd);
            return true;
        }
        pthread_mutex_unlock(&mem->lock);
        /* Admission reads the file without the lock (#1576), then evicts
         * least recently used entries until it fits. */
        void *data = admit ? cwist_mem_read_fd(fd, (size_t)st.st_size) : NULL;
        if (data) {
            pthread_mutex_lock(&mem->lock);
            file = cwist_mem_get_file(mem, canonical);
            if (!file) {
                file = cwist_mem_adopt(mem, canonical, &st, data);
                data = NULL;
            }
            if (file) {
                cwist_mem_touch(mem, file);
                cwist_static_src_from_entry(src, file);
            }
            pthread_mutex_unlock(&mem->lock);
            if (data) ttak_mem_free(data); /* another request admitted it first */
            if (file) {
                close(fd);
                return true;
            }
        }
    }
    /* Not cached (too large, over the cache budget, or no cache): stream the
     * confined descriptor from disk (#1576). */
    src->size = (size_t)st.st_size;
    src->last_mod = st.st_mtime;
    snprintf(src->etag, sizeof(src->etag), "\"%lx-%lx\"", (unsigned long)st.st_mtime,
             (unsigned long)st.st_size);
    cwist_http_format_date(st.st_mtime, src->last_mod_hdr, sizeof(src->last_mod_hdr));
    src->data = NULL;
    src->node = NULL;
    src->fd = fd;
    return true;
}

static void cwist_static_handler(cwist_http_request *req, cwist_http_response *res) {
    mw_executor_ctx *ctx = (mw_executor_ctx *)req->private_data;
    cwist_static_request_info *info = ctx ? (cwist_static_request_info *)ctx->handler_data : NULL;
    if (!info || !info->mapping) {
        res->status_code = CWIST_HTTP_INTERNAL_ERROR;
        cwist_sstring_assign(res->body, "Static handler misconfigured");
        return;
    }

    char relative_buf[PATH_MAX];
    int rel_written;
    if (info->use_index || !info->relative_ptr || info->relative_ptr[0] == '\0') {
        rel_written = snprintf(relative_buf, sizeof(relative_buf), "index.html");
    } else {
        rel_written = snprintf(relative_buf, sizeof(relative_buf), "%s", info->relative_ptr);
    }
    if (rel_written < 0 || (size_t)rel_written >= sizeof(relative_buf)) {
        res->status_code = CWIST_HTTP_BAD_REQUEST;
        cwist_sstring_assign(res->body, "Static path too long");
        return;
    }

    char decoded_relative[PATH_MAX];
    if (cwist_url_decode_path(relative_buf, decoded_relative, sizeof(decoded_relative)) < 0) {
        res->status_code = CWIST_HTTP_BAD_REQUEST;
        cwist_sstring_assign(res->body, "Invalid static path");
        return;
    }

    if (cwist_path_has_parent_ref(decoded_relative)) {
        res->status_code = CWIST_HTTP_FORBIDDEN;
        cwist_sstring_assign(res->body, "Directory traversal blocked");
        return;
    }
    if (cwist_static_path_hidden(decoded_relative)) {
        res->status_code = CWIST_HTTP_NOT_FOUND;
        cwist_sstring_assign(res->body, "Not Found");
        return;
    }

    char fs_path[PATH_MAX];
    int written =
        snprintf(fs_path, sizeof(fs_path), "%s/%s", info->mapping->fs_root, decoded_relative);
    if (written < 0 || written >= (int)sizeof(fs_path)) {
        res->status_code = CWIST_HTTP_BAD_REQUEST;
        cwist_sstring_assign(res->body, "Static path too long");
        return;
    }

    /* Resolve and confine before stat() so symlink targets outside fs_root
     * cannot be probed for directory existence via 301 redirects. */
    char canonical[PATH_MAX];
    if (!realpath(fs_path, canonical)) {
        res->status_code = CWIST_HTTP_NOT_FOUND;
        cwist_sstring_assign(res->body, "Not Found");
        return;
    }
    size_t root_len = strlen(info->mapping->fs_root);
    if (strncmp(canonical, info->mapping->fs_root, root_len) != 0 ||
        (canonical[root_len] != '/' && canonical[root_len] != '\0')) {
        res->status_code = CWIST_HTTP_FORBIDDEN;
        cwist_sstring_assign(res->body, "Directory traversal blocked");
        return;
    }
    if (canonical[root_len] == '/' && cwist_static_path_hidden(canonical + root_len)) {
        res->status_code = CWIST_HTTP_NOT_FOUND;
        cwist_sstring_assign(res->body, "Not Found");
        return;
    }

    /* #1680: a subdirectory serves its index.html; without the trailing
     * slash it redirects first, so relative links in the page resolve. */
    struct stat dir_st;
    if (!info->use_index && stat(canonical, &dir_st) == 0 && S_ISDIR(dir_st.st_mode)) {
        const char *req_path = req->path && req->path->data ? req->path->data : "";
        size_t req_len = strlen(req_path);
        if (req_len == 0 || req_path[req_len - 1] != '/') {
            while (req_len > 1 && req_path[0] == '/' && req_path[1] == '/') {
                req_path++;
                req_len--;
            }
            const char *query = req->query && req->query->data ? req->query->data : "";
            size_t loc_len = req_len + 2 + strlen(query) + 1;
            char *location = (char *)cwist_alloc(loc_len);
            if (!location) {
                res->status_code = CWIST_HTTP_INTERNAL_ERROR;
                return;
            }
            snprintf(location, loc_len, "%s/%s%s", req_path, *query ? "?" : "", query);
            res->status_code = CWIST_HTTP_MOVED_PERMANENTLY;
            cwist_http_header_add(&res->headers, "Location", location);
            cwist_sstring_assign(res->body, "");
            cwist_free(location);
            return;
        }
        size_t canon_len = strlen(canonical);
        written = snprintf(canonical + canon_len, sizeof(canonical) - canon_len, "%sindex.html",
                           canon_len > 0 && canonical[canon_len - 1] == '/' ? "" : "/");
        if (written < 0 || (size_t)written >= sizeof(canonical) - canon_len) {
            res->status_code = CWIST_HTTP_BAD_REQUEST;
            cwist_sstring_assign(res->body, "Static path too long");
            return;
        }
        char index_canonical[PATH_MAX];
        if (!realpath(canonical, index_canonical)) {
            res->status_code = CWIST_HTTP_NOT_FOUND;
            cwist_sstring_assign(res->body, "Not Found");
            return;
        }
        if (strncmp(index_canonical, info->mapping->fs_root, root_len) != 0 ||
            (index_canonical[root_len] != '/' && index_canonical[root_len] != '\0')) {
            res->status_code = CWIST_HTTP_FORBIDDEN;
            cwist_sstring_assign(res->body, "Directory traversal blocked");
            return;
        }
        if (index_canonical[root_len] == '/' &&
            cwist_static_path_hidden(index_canonical + root_len)) {
            res->status_code = CWIST_HTTP_NOT_FOUND;
            cwist_sstring_assign(res->body, "Not Found");
            return;
        }
        snprintf(canonical, sizeof(canonical), "%s", index_canonical);
    }

    cwist_app *app = req->app;
    if (!app) {
        res->status_code = CWIST_HTTP_INTERNAL_ERROR;
        cwist_sstring_assign(res->body, "Server memory not initialized");
        return;
    }

    /* The cache is optional (#1576): without it (allocation failure at
     * startup) or for a file it does not hold, the file streams from disk. */
    cwist_fix_server_mem *mem = app->mem_manager;
    cwist_static_src_t src = {.fd = -1};
    bool found = false;
    if (mem) {
        pthread_mutex_lock(&mem->lock);
        cwist_file_t *file = cwist_mem_get_file(mem, canonical);
        if (file) {
            cwist_mem_touch(mem, file);
            cwist_static_src_from_entry(&src, file);
            found = true;
        }
        pthread_mutex_unlock(&mem->lock);
    }
    if (!found) {
        /* Files added after startup, or not cached, open through a confined
         * descriptor; the cache may admit them from it. */
        int fd = cwist_file_open_confined(info->mapping->fs_root, canonical);
        found = fd >= 0 && cwist_static_src_open(mem, canonical, fd, &src);
    }
#if !(defined(__linux__) || defined(__APPLE__) || defined(__FreeBSD__))
    /* The response file-stream path needs sendfile(); elsewhere only cached
     * files are served, as before. */
    if (found && src.fd >= 0) {
        cwist_static_src_release(&src);
        found = false;
    }
#endif

    if (found) {
        /* Same extension table as in-memory assets (.mjs, .wasm, .webp,
         * fonts, ...); the old local list sent those as octet-stream. */
        const char *mime = cwist_assets_content_type(canonical);

        // Cache headers are formatted once at load/reload time.
        const char *etag = src.etag;
        const char *last_mod_buf = src.last_mod_hdr;

        /* Preconditions in RFC 9110 section 13.2.2 order: If-Match, then
         * If-Unmodified-Since (ignored when If-Match is present or the date
         * is invalid); a false condition means 412 and no transfer. */
        bool precondition_failed = false;
        const char *if_match = cwist_http_header_get(req->headers, "If-Match");
        if (if_match) {
            precondition_failed = !cwist_assets_etag_matches_strong(if_match, etag);
        } else {
            const char *if_unmodified_since =
                cwist_http_header_get(req->headers, "If-Unmodified-Since");
            if (if_unmodified_since) {
                time_t ius = cwist_http_parse_date(if_unmodified_since);
                if (ius != (time_t)-1 && src.last_mod > ius) precondition_failed = true;
            }
        }
        if (precondition_failed) {
            res->status_code = CWIST_HTTP_PRECONDITION_FAILED;
            cwist_sstring_assign(res->body, "");
            cwist_static_src_release(&src);
            return;
        }

        // Check conditional requests
        bool not_modified = false;
        const char *if_none_match = cwist_http_header_get(req->headers, "If-None-Match");
        if (if_none_match) {
            not_modified = cwist_assets_etag_matches(if_none_match, etag);
        } else {
            const char *if_modified_since =
                cwist_http_header_get(req->headers, "If-Modified-Since");
            if (if_modified_since) {
                time_t ims = cwist_http_parse_date(if_modified_since);
                if (ims != (time_t)-1 && src.last_mod <= ims) {
                    not_modified = true;
                }
            }
        }

        if (not_modified) {
            res->status_code = CWIST_HTTP_NOT_MODIFIED; // 304
            /* ETag and Last-Modified are rewritten when the file is reloaded,
             * so they are copied; Cache-Control lives as long as the app. */
            cwist_http_response_header_add(res, "ETag", etag);
            cwist_http_response_header_add(res, "Last-Modified", last_mod_buf);
            const char *cc = info->mapping->cache_control ? info->mapping->cache_control
                                                          : CWIST_STATIC_DEFAULT_CACHE;
            cwist_http_response_header_add_borrowed(res, "Cache-Control", cc);
            cwist_sstring_assign(res->body, "");
        } else {
            /* HEAD falls through here: app_serve_parsed_request suppresses the
             * body at send time for every route, so only the headers matter. */
            size_t send_offset = 0;
            size_t send_len = src.size;

            /* --- Range Request Handling --- */
            const char *range_hdr = cwist_http_header_get(req->headers, "Range");
            const char *if_range = cwist_http_header_get(req->headers, "If-Range");
            bool range_allowed = !if_range || strcmp(if_range, etag) == 0;
            if (if_range && !range_allowed) {
                time_t validator_time = cwist_http_parse_date(if_range);
                range_allowed = validator_time != (time_t)-1 && validator_time == src.last_mod;
            }
            if (range_hdr && range_allowed && !strchr(range_hdr, ',') &&
                strncmp(range_hdr, "bytes=", 6) == 0) {
                const char *p = range_hdr + 6;
                size_t range_start = 0, range_end = src.size - 1;
                bool range_valid = true;

                /* RFC 9110 section 14.1.2: only DIGIT runs, so strtoull()'s
                 * whitespace, sign and trailing-junk tolerance never leaks in
                 * ("bytes=0--1", "bytes=0-5junk" used to be served). */
                uint64_t first = 0, last = 0;
                const char *q = p;
                if (*q == '-') {
                    q = static_range_digits(q + 1, &last);
                    if (!q || *q != '\0') {
                        range_valid = false;
                    } else {
                        range_start = (src.size > last) ? src.size - (size_t)last : 0;
                        range_end = src.size - 1;
                    }
                } else {
                    q = static_range_digits(q, &first);
                    if (!q || *q != '-') {
                        range_valid = false;
                    } else {
                        range_start = first > SIZE_MAX ? SIZE_MAX : (size_t)first;
                        q++;
                        if (*q == '\0') {
                            range_end = src.size - 1;
                        } else {
                            q = static_range_digits(q, &last);
                            if (!q || *q != '\0')
                                range_valid = false;
                            else
                                range_end = last > SIZE_MAX ? SIZE_MAX : (size_t)last;
                        }
                    }
                }

                if (!range_valid || range_start > range_end || range_start >= src.size) {
                    res->status_code = CWIST_HTTP_RANGE_NOT_SATISFIABLE;
                    char cr[128];
                    snprintf(cr, sizeof(cr), "bytes */%zu", src.size);
                    cwist_http_response_header_add(res, "Content-Range", cr);
                    cwist_sstring_assign(res->body, "");
                } else {
                    if (range_end >= src.size) range_end = src.size - 1;
                    send_offset = range_start;
                    send_len = range_end - range_start + 1;
                    res->status_code = CWIST_HTTP_PARTIAL_CONTENT;
                    char cr[128];
                    snprintf(cr, sizeof(cr), "bytes %zu-%zu/%zu", range_start, range_end,
                             src.size);
                    cwist_http_response_header_add(res, "Content-Range", cr);
                }
            }

            if (res->status_code != CWIST_HTTP_RANGE_NOT_SATISFIABLE) {
                if (src.data && src.node) {
                    /* The response takes over the pinned payload reference. */
                    cwist_http_response_set_body_ptr_managed(res, (char *)src.data + send_offset,
                                                             send_len, cwist_static_release_body,
                                                             src.node);
                    src.node = NULL;
                } else if (src.fd >= 0 && send_len > 0) {
                    /* The response closes the descriptor once it is sent. */
                    res->use_file_stream = true;
                    res->file_stream_fd = src.fd;
                    res->file_stream_len = send_len;
                    res->file_stream_offset = (off_t)send_offset;
                    res->file_stream_auto_close = true;
                    src.fd = -1;
                } else if (src.fd >= 0) {
                    cwist_sstring_assign(res->body, ""); /* empty file */
                } else {
                    res->status_code = CWIST_HTTP_INTERNAL_ERROR;
                    cwist_sstring_assign(res->body, "Static buffer missing");
                }
            }

            if (res->status_code != CWIST_HTTP_INTERNAL_ERROR &&
                res->status_code != CWIST_HTTP_RANGE_NOT_SATISFIABLE) {
                const char *cc = info->mapping->cache_control ? info->mapping->cache_control
                                                              : CWIST_STATIC_DEFAULT_CACHE;
                char len_buf[32];
                snprintf(len_buf, sizeof(len_buf), "%zu", send_len);
                /* Borrow strings that outlive the response (the MIME table,
                 * the mapping's Cache-Control, literals); copy the rest into
                 * the response arena. */
                cwist_http_response_header_add(res, "Content-Length", len_buf);
                cwist_http_response_header_add_borrowed(res, "Content-Type", mime);
                cwist_http_response_header_add(res, "ETag", etag);
                cwist_http_response_header_add(res, "Last-Modified", last_mod_buf);
                cwist_http_response_header_add_borrowed(res, "Cache-Control", cc);
                cwist_http_response_header_add_borrowed(res, "Accept-Ranges", "bytes");
                if (res->status_code != CWIST_HTTP_PARTIAL_CONTENT) {
                    res->status_code = CWIST_HTTP_OK;
                }
            }
        }
        cwist_static_src_release(&src);
    } else {
        res->status_code = CWIST_HTTP_NOT_FOUND;
        cwist_sstring_assign(res->body, "Not Found");
    }
}
#endif /* __EMSCRIPTEN__ */
#include <limits.h>
#include <errno.h>

#if defined(CWIST_PLATFORM_HOSTED)
static void static_ssl_http1_handler(cwist_https_connection *conn, void *ctx);
static void static_ssl_http2_handler(cwist_https_connection *conn, void *ctx);

static void cwist_app_refresh_https_request_handler(cwist_app *app) {
    if (!app) return;
    app->https_request_handler =
        app->use_https2 ? static_ssl_http2_handler : static_ssl_http1_handler;
}

/* The PQC layer used to reach only the TCP TLS context, so HTTP/3 kept
 * classical key exchange even with cwist_app_use_pqc_layer(). QUIC is
 * TLS 1.3 already; only the group list needs applying. */
static int cwist_app_apply_pqc_to_http3_ctx(const cwist_app *app, cwist_http3_context *ctx) {
#if defined(CWIST_HTTP3) && !defined(CWIST_TLS_MBEDTLS)
    if (!app || !ctx) return 0;
    if (!app->pqc_layer_enabled && !app->tls_groups) return 0;
    const char *groups = app->tls_groups ? app->tls_groups : "X25519MLKEM768:X25519:P-256";
    int rc = cwist_http3_internal_set_tls_groups(ctx, groups);
    if (rc != 0) {
        fprintf(stderr, "PQC layer: HTTP/3 rejected TLS groups %s\n", groups);
    }
    return rc;
#else
    (void)app;
    (void)ctx;
    return 0;
#endif
}

static void cwist_app_apply_pqc_to_http3(cwist_app *app) {
    if (!app) return;
    cwist_app_apply_pqc_to_http3_ctx(app, app->h3_ctx);
}

#ifdef CWIST_HTTP3
static cwist_error_t cwist_app_build_http3_context(const cwist_app *app, const char *cert_path,
                                                   const char *key_path, bool https3, bool http3,
                                                   cwist_http3_context **out) {
    cwist_error_t err = make_error(CWIST_ERR_INT16);
    *out = NULL;
    if (https3 && cert_path && key_path) {
        err = cwist_http3_init_context(out, cert_path, key_path);
    } else if (http3) {
        err = cwist_http3_init_context_ephemeral(out);
    } else {
        err.error.err_i16 = https3 ? -1 : 0;
        return err;
    }
    if (!cwist_error_is_ok(&err)) return err;

    if (app->wt_handler) cwist_http3_set_webtransport_handler(*out, app->wt_handler);
    return err;
}

static void cwist_app_replace_http3_context(cwist_app *app, cwist_http3_context *next) {
    cwist_http3_context *old = app->h3_ctx;
    app->h3_ctx = next;
    cwist_http3_destroy_context(old);
}
#endif

/* Prepare QUIC first so a failure on either transport leaves both unchanged.
 * The caller publishes the new paths, flags and handler only on success. */
static cwist_error_t cwist_app_refresh_https_context(cwist_app *app, const char *cert_path,
                                                     const char *key_path,
                                                     cwist_https_options options, bool refresh_h3) {
    cwist_error_t err;
#ifdef CWIST_HTTP3
    cwist_http3_context *next = NULL;
    if (refresh_h3) {
        err = cwist_app_build_http3_context(app, cert_path, key_path, options.enable_http3,
                                            app->use_http3, &next);
        if (!cwist_error_is_ok(&err)) return err;
        if (cwist_app_apply_pqc_to_http3_ctx(app, next) != 0) {
            cwist_http3_destroy_context(next);
            err.error.err_i16 = CWIST_FAILURE;
            return err;
        }
    }
#else
    (void)refresh_h3;
#endif
    if (app->ssl_ctx) {
        err = cwist_https_reconfigure_context(app->ssl_ctx, cert_path, key_path, options, app);
    } else {
        err = cwist_https_init_context_with_options(&app->ssl_ctx, cert_path, key_path, &options,
                                                    app);
    }
#ifdef CWIST_HTTP3
    if (refresh_h3) {
        if (cwist_error_is_ok(&err)) {
            cwist_app_replace_http3_context(app, next);
        } else {
            cwist_http3_destroy_context(next);
        }
    }
#endif
    return err;
}
#endif /* CWIST_PLATFORM_HOSTED */

cwist_app *cwist_app_create(void) {
    cwist_app *app = (cwist_app *)cwist_alloc(sizeof(cwist_app));
    if (!app) return NULL;

    app->port = 8080;
    app->use_ssl = false;
    app->use_http2 = false;
    app->use_http3 = false;
    app->use_https2 = false;
    app->use_https3 = false;
    app->cert_path = NULL;
    app->key_path = NULL;
    app->https_request_handler = NULL;
    app->router = cwist_route_table_create();
    if (!app->router) {
        cwist_free(app);
        return NULL;
    }
    app->middlewares = NULL;
    app->ssl_ctx = NULL;
    app->h3_ctx = NULL;
    app->error_handler = NULL;
    app->error_handlers = NULL;
    app->static_dirs = NULL;
    app->config = cwist_config_create();
    app->logger = cwist_logger_create("cwist");
    app->db = NULL;
    app->db_path = NULL;
    app->nuke_enabled = false;
    app->max_mem_space = 0;
    app->mem_manager = NULL;
    app->bdr_ctx = cwist_bdr_create();
    app->pqc_layer_enabled = false;
    app->tls_groups = NULL;
    app->wt_handler = NULL;

    app->session_secret = NULL;
    app->session_name = NULL;
    app->session_max_age = 0;
    app->db_pool = NULL;
    app->redis_pool = NULL;
    app->scheduler = NULL;
    app->grpc_routes = NULL;

#if defined(CWIST_PLATFORM_HOSTED)
    cwist_app_refresh_https_request_handler(app);
#endif

    if (cwist_full_gc_enabled()) cwist_gc_scope_disown(app);
    return app;
}

/* Shared body of cwist_app_use() and cwist_app_use_ex(). The context is owned
 * by the chain from here on, including on every failure path, as with the
 * cwist_app_*_ex() routes. */
static bool add_middleware(cwist_app *app, cwist_middleware_func mw, cwist_middleware_func_ex mw_ex,
                           void *user_ctx, cwist_middleware_ctx_destroy_func destroy) {
    bool valid = app && (mw != NULL) != (mw_ex != NULL);
    cwist_middleware_node *node = valid ? cwist_alloc(sizeof(cwist_middleware_node)) : NULL;
    if (!node) {
        if (destroy) destroy(user_ctx);
        return false;
    }
    if (cwist_full_gc_enabled()) cwist_gc_scope_disown(node);
    node->func = mw;
    node->func_ex = mw_ex;
    node->user_ctx = user_ctx;
    node->destroy = destroy;
    node->is_ex = mw_ex != NULL;
    node->next = NULL;

    if (!app->middlewares) {
        app->middlewares = node;
    } else {
        cwist_middleware_node *curr = app->middlewares;
        while (curr->next) curr = curr->next;
        curr->next = node;
    }
    return true;
}

/**
 * @brief Append a middleware callback to the application's execution chain.
 * @param app Application being configured.
 * @param mw Middleware callback to append.
 */
/* Stand-in for a middleware that could not be created (#1504). Factories
 * such as cwist_mw_jwt_auth() and cwist_mw_rate_limit_ip() return NULL on bad
 * input or exhausted slots, and cwist_app_use() returns void, so
 * `cwist_app_use(app, cwist_mw_jwt_auth(getenv("JWT_SECRET")))` used to start
 * a server without the protection. The stand-in fails every request closed
 * with 500, and app_config_has_null_middleware() makes the listeners refuse to
 * start. It lives in the chain itself so no public struct changes. */
static void app_null_middleware_guard(cwist_http_request *req, cwist_http_response *res,
                                      cwist_handler_func next) {
    (void)req;
    (void)next;
    if (!res) return;
    res->status_code = CWIST_HTTP_INTERNAL_ERROR;
    if (res->body) cwist_sstring_assign(res->body, "Internal Server Error");
}

/* True when cwist_app_use() was handed a NULL middleware on @p app. */
__attribute__((unused)) static bool app_config_has_null_middleware(const cwist_app *app) {
    if (!app) return false;
    for (const cwist_middleware_node *n = app->middlewares; n; n = n->next) {
        if (!n->is_ex && n->func == app_null_middleware_guard) return true;
    }
    return false;
}

void cwist_app_use(cwist_app *app, cwist_middleware_func mw) {
    if (app && !mw) {
        fprintf(stderr,
                "[CWIST] FATAL CONFIG: cwist_app_use() got a NULL middleware (a middleware "
                "factory failed, e.g. missing JWT secret or exhausted slots). Every request "
                "will be answered with 500 and cwist_app_listen() will refuse to start.\n");
        mw = app_null_middleware_guard;
    }
    add_middleware(app, mw, NULL, NULL, NULL);
}

/**
 * @brief Append an extended middleware callback to the application's execution chain.
 * @param app     Application being configured.
 * @param mw      Legacy middleware function (may be NULL if @p mw_ex is set).
 * @param mw_ex   Extended middleware function with user context (may be NULL if @p mw is set).
 * @param user_ctx Opaque context for @p mw_ex.
 * @param destroy  Destructor for @p user_ctx.
 * @return INT16 0 on success, -1 on failure (the context is already released).
 */
cwist_error_t cwist_app_use_ex(cwist_app *app, cwist_middleware_func mw,
                               cwist_middleware_func_ex mw_ex, void *user_ctx,
                               cwist_middleware_ctx_destroy_func destroy) {
    cwist_error_t err = make_error(CWIST_ERR_INT16);
    err.error.err_i16 = add_middleware(app, mw, mw_ex, user_ctx, destroy) ? 0 : -1;
    return err;
}

/**
 * @brief Override the static file memory budget used by cwist_mem_init().
 * @param app Application being configured.
 * @param size Maximum bytes reserved for static payload caching.
 */
void cwist_app_set_max_memspace(cwist_app *app, size_t size) {
    if (app) app->max_mem_space = size;
}

/**
 * @brief Install a custom HTTP error callback.
 * @param app Application being configured.
 * @param handler Handler invoked for framework-generated errors such as 404 responses.
 */
void cwist_app_set_error_handler(cwist_app *app, cwist_error_handler_func handler) {
    if (!app) return;
    error_ex_remove(app->router, true, (cwist_http_status_t)0);
    app->error_handler = handler;
}

cwist_error_t cwist_app_set_error_handler_ex(cwist_app *app, cwist_error_handler_ex_func handler,
                                             void *user_ctx,
                                             cwist_handler_ctx_destroy_func destroy) {
    cwist_error_t err = make_error(CWIST_ERR_INT16);
    err.error.err_i16 = -1;
    if (!app || !app->router) {
        if (destroy) destroy(user_ctx);
        return err;
    }
    if (!handler) {
        error_ex_remove(app->router, true, (cwist_http_status_t)0);
        if (destroy) destroy(user_ctx);
        err.error.err_i16 = 0;
        return err;
    }
    if (!error_ex_put(app->router, true, (cwist_http_status_t)0, handler, user_ctx, destroy))
        return err;
    app->error_handler = NULL;
    err.error.err_i16 = 0;
    return err;
}

void cwist_app_register_error_handler(cwist_app *app, cwist_http_status_t status,
                                      cwist_error_handler_func handler) {
    if (!app || !handler) return;
    cwist_error_handler_entry *curr = app->error_handlers;
    while (curr) {
        if (curr->status_code == status) {
            error_ex_remove(app->router, false, status);
            curr->handler = handler;
            return;
        }
        curr = curr->next;
    }
    cwist_error_handler_entry *entry =
        (cwist_error_handler_entry *)cwist_alloc(sizeof(cwist_error_handler_entry));
    if (!entry) return;
    if (cwist_full_gc_enabled()) cwist_gc_scope_disown(entry);
    error_ex_remove(app->router, false, status);
    entry->status_code = status;
    entry->handler = handler;
    entry->next = app->error_handlers;
    app->error_handlers = entry;
}

cwist_error_t cwist_app_register_error_handler_ex(cwist_app *app, cwist_http_status_t status,
                                                  cwist_error_handler_ex_func handler,
                                                  void *user_ctx,
                                                  cwist_handler_ctx_destroy_func destroy) {
    cwist_error_t err = make_error(CWIST_ERR_INT16);
    err.error.err_i16 = -1;
    if (!app || !app->router || !handler) {
        if (destroy) destroy(user_ctx);
        return err;
    }
    if (!error_ex_put(app->router, false, status, handler, user_ctx, destroy)) return err;
    for (cwist_error_handler_entry **link = &app->error_handlers; *link; link = &(*link)->next) {
        cwist_error_handler_entry *e = *link;
        if (e->status_code == status) {
            *link = e->next;
            cwist_free(e);
            break;
        }
    }
    err.error.err_i16 = 0;
    return err;
}

/* Run the application's error handler for @p status, if one is installed.
 * Per-status handlers come before the global one; a plain handler comes
 * before a context-carrying one, which only matters when the caller assigned
 * cwist_app.error_handler directly. */
static bool cwist_app_run_error_handler(cwist_app *app, cwist_http_request *req,
                                        cwist_http_response *res, cwist_http_status_t status) {
    if (!app) return false;
    for (cwist_error_handler_entry *curr = app->error_handlers; curr; curr = curr->next) {
        if (curr->status_code == status) {
            if (!curr->handler) return false;
            curr->handler(req, res, status);
            return true;
        }
    }
    const cwist_error_handler_ex_entry *ex = error_ex_find(app->router, false, status);
    if (!ex && app->error_handler) {
        app->error_handler(req, res, status);
        return true;
    }
    if (!ex) ex = error_ex_find(app->router, true, status);
    if (!ex) return false;
    ex->handler(ex->user_ctx, req, res, status);
    return true;
}

/**
 * @brief Configure the Big Dumb Reply cache thresholds for the application.
 * @param app Application whose BDR context should be tuned.
 * @param max_bytes Maximum total cache footprint.
 * @param max_entry_age_sec Maximum age for cached entries.
 * @param revalidate_hits Hit count that forces revalidation.
 */
void cwist_app_configure_bdr(cwist_app *app, size_t max_bytes, time_t max_entry_age_sec,
                             uint64_t revalidate_hits) {
    if (!app) return;
    if (max_bytes == 0) {
        if (app->bdr_ctx) {
            cwist_bdr_destroy(app->bdr_ctx);
            app->bdr_ctx = NULL;
        }
        return;
    }
    if (!app->bdr_ctx) {
        app->bdr_ctx = cwist_bdr_create();
        if (!app->bdr_ctx) return;
    }
    cwist_bdr_set_limits(app->bdr_ctx, max_bytes, max_entry_age_sec, revalidate_hits);
}

/**
 * @brief Release every resource owned by the application object.
 * @param app Application instance to destroy.
 */

void cwist_app_destroy(cwist_app *app) {
    if (!app) return;
#if defined(CWIST_PLATFORM_HOSTED)
    cwist_multiport_destroy_owned_subapps(app);
    cwist_multiport_unlink_app(app);
#endif
    if (app->cert_path) cwist_free(app->cert_path);
    if (app->key_path) cwist_free(app->key_path);
    if (app->tls_groups) cwist_free(app->tls_groups);
#if defined(CWIST_PLATFORM_HOSTED)
    if (app->ssl_ctx) cwist_https_destroy_context(app->ssl_ctx);
#ifdef CWIST_HTTP3
    if (app->h3_ctx) cwist_http3_destroy_context(app->h3_ctx);
#endif
#endif

    cwist_route_table_destroy(app->router);

    cwist_middleware_node *curr_m = app->middlewares;
    while (curr_m) {
        cwist_middleware_node *next = curr_m->next;
        if (curr_m->destroy) curr_m->destroy(curr_m->user_ctx);
        cwist_free(curr_m);
        curr_m = next;
    }

    cwist_error_handler_entry *curr_e = app->error_handlers;
    while (curr_e) {
        cwist_error_handler_entry *next = curr_e->next;
        cwist_free(curr_e);
        curr_e = next;
    }

    if (app->config) cwist_config_destroy(app->config);
    if (app->logger) cwist_logger_destroy(app->logger);
    if (app->rdbms) {
        cwist_rdbms_runtime *rt = app->rdbms;
        if (rt->host) cwist_free(rt->host);
        cwist_free(rt);
    }

    cwist_static_dir *curr_s = app->static_dirs;
    while (curr_s) {
        cwist_static_dir *next = curr_s->next;
        cwist_free(curr_s->url_prefix);
        cwist_free(curr_s->fs_root);
        cwist_free(curr_s->cache_control);
        cwist_free(curr_s);
        curr_s = next;
    }

#if defined(CWIST_PLATFORM_HOSTED)
    if (app->mem_manager) {
        __atomic_store_n(&app->mem_manager->watcher_running, false, __ATOMIC_RELEASE);
        // If thread was started, join it.
        // Note: In simple destroy we might not have started it or might be crashing, but try join.
        if (app->mem_manager->watcher_thread) {
            pthread_join(app->mem_manager->watcher_thread, NULL);
        }
        pthread_mutex_destroy(&app->mem_manager->lock);

        for (size_t i = 0; i < app->mem_manager->file_count; i++) {
            cwist_free(app->mem_manager->files[i].path);
            cwist_free(app->mem_manager->files[i].fs_path);
        }
        cwist_free(app->mem_manager->files);
        /* Leave nodes attached so ttak_mem_tree_destroy() joins its cleanup
         * thread and frees every remaining payload buffer via ttak_mem_free(). */
        ttak_mem_tree_destroy(&app->mem_manager->file_tree);
        cwist_static_cache_t *cache = cwist_static_cache_of(app->mem_manager);
        cwist_free(cache->last_use);
        cwist_free(cache);
    }
#endif /* __EMSCRIPTEN__ */

    if (app->bdr_ctx) {
        cwist_bdr_destroy(app->bdr_ctx);
    }
    cwist_assets_destroy(app->assets);
    app->assets = NULL;

#if defined(CWIST_PLATFORM_HOSTED) && defined(CWIST_DB)
    if (app->nuke_enabled) {
        cwist_nuke_close();
    }

    if (app->db) {
        // If nuke was used, app->db->conn was shared with nuke.
        // But nuke_close already closed its handles.
        // However, cwist_db_close will try to close it again if we are not careful.
        // Actually, NukeDB is a global singleton currently, so it's a bit messy.
        // If nuke_enabled is true, we should probably NOT call cwist_db_close(app->db)
        // OR we should make sure it's safe.
        // Based on cwist_db_close implementation, it calls sqlite3_close.
        if (app->nuke_enabled) {
            // Just free the wrapper, don't close the conn as Nuke already did it.
            ttak_mem_free(app->db);
        } else {
            cwist_db_close(app->db);
        }
        app->db = NULL;
    }
#endif /* __EMSCRIPTEN__ */
    if (app->db_path) {
        cwist_free(app->db_path);
    }

    cwist_session_app_destroy(app);
    if (app->session_secret) cwist_free(app->session_secret);
    if (app->session_name) cwist_free(app->session_name);

#if defined(CWIST_PLATFORM_HOSTED)
#ifdef CWIST_DB
    if (app->db_pool) {
        cwist_db_pool_destroy((cwist_db_pool_t *)app->db_pool);
    }
#endif
    if (app->redis_pool) {
        cwist_redis_pool_destroy((cwist_redis_pool_t *)app->redis_pool);
    }
    if (app->scheduler) {
        cwist_scheduler_destroy((cwist_scheduler_t *)app->scheduler);
    }
    cwist_grpc_routes_destroy(app);
#endif /* __EMSCRIPTEN__ */

    cwist_free(app);
}

/**
 * @brief Advance the middleware chain or invoke the final route handler.
 * @param req Active request object.
 * @param res Active response object.
 */
static void mw_next_wrapper(cwist_http_request *req, cwist_http_response *res) {
    mw_executor_ctx *ctx = (mw_executor_ctx *)req->private_data;
    if (!ctx) return;

    if (ctx->current_mw_node) {
        cwist_middleware_node *node = ctx->current_mw_node;
        // Advance the chain for the next "next" call
        ctx->current_mw_node = node->next;
        if (node->is_ex) {
            node->func_ex(req, res, mw_next_wrapper, node->user_ctx);
        } else {
            node->func(req, res, mw_next_wrapper);
        }
    } else if (ctx->final_handler) {
        ctx->final_handler(req, res);
    }
}

/**
 * @brief Execute the application's middleware list around one final route handler.
 * @param app Application whose middleware chain should run.
 * @param req Active request object.
 * @param res Active response object.
 * @param final_handler Route handler to invoke after middleware.
 * @param handler_data Reserved handler payload slot.
 */
static void execute_chain(cwist_app *app, cwist_http_request *req, cwist_http_response *res,
                          cwist_handler_func final_handler, void *handler_data) {
    mw_executor_ctx ctx = {app->middlewares, final_handler, handler_data};
    req->private_data = &ctx;
    if (__builtin_expect(!app->middlewares, 1)) {
        /* No middleware: still expose the executor ctx so final handlers
         * (e.g. the static-file handler) can reach handler_data. */
        if (final_handler) final_handler(req, res);
    } else {
        mw_next_wrapper(req, res);
    }
    req->private_data = NULL;
}

/**
 * @brief Enable TLS for the application using the supplied certificate pair.
 * @param app Application being configured.
 * @param cert_path PEM certificate chain path.
 * @param key_path PEM private key path.
 * @return Tagged CWIST error describing success or failure.
 */
cwist_error_t cwist_app_use_https(cwist_app *app, const char *cert_path, const char *key_path) {
#if !defined(CWIST_PLATFORM_HOSTED)
    (void)cert_path;
    (void)key_path;
    cwist_error_t err = make_error(CWIST_ERR_INT16);
    err.error.err_i16 = -1; /* TLS needs BoringSSL sockets; native builds only */
    (void)app;
    return err;
#else
    cwist_error_t err = make_error(CWIST_ERR_INT16);
    if (!app || !cert_path || !key_path) {
        err.error.err_i16 = -1;
        return err;
    }

    /* The supplied paths may be the app's current paths. */
    char *new_cert = cwist_strdup(cert_path);
    char *new_key = cwist_strdup(key_path);
    if (!new_cert || !new_key) {
        cwist_free(new_cert);
        cwist_free(new_key);
        err.error.err_i16 = CWIST_ERROR_NOMEM;
        return err;
    }
    if (cwist_full_gc_enabled()) {
        cwist_gc_scope_disown(new_cert);
        cwist_gc_scope_disown(new_key);
    }

    cwist_https_options options = {.enable_http2 = app->use_https2,
                                   .enable_http3 = app->use_https3};
    err = cwist_app_refresh_https_context(app, new_cert, new_key, options,
                                          app->use_https3 || app->use_http3);
    if (!cwist_error_is_ok(&err)) {
        cwist_free(new_cert);
        cwist_free(new_key);
        return err;
    }
    cwist_free(app->cert_path);
    cwist_free(app->key_path);
    app->cert_path = new_cert;
    app->key_path = new_key;
    app->use_ssl = true;
    return err;
#endif
}

#if defined(CWIST_PLATFORM_HOSTED)
static pthread_mutex_t g_app_tls_reload_mu = PTHREAD_MUTEX_INITIALIZER;
#ifdef CWIST_HTTP3
static int cwist_multiport_h3_collect_contexts(cwist_app *app, cwist_http3_context ***out,
                                               size_t *out_count);
#endif
#endif

/**
 * @brief Hot-reload the TLS certificate pair on every live TLS context of the
 *        application. See the public contract in app.h.
 */
cwist_error_t cwist_app_reload_tls(cwist_app *app, const char *cert_path, const char *key_path) {
#if !defined(CWIST_PLATFORM_HOSTED)
    (void)cert_path;
    (void)key_path;
    cwist_error_t err = make_error(CWIST_ERR_INT16);
    err.error.err_i16 = -1; /* TLS needs BoringSSL sockets; native builds only */
    (void)app;
    return err;
#else
    cwist_error_t err = make_error(CWIST_ERR_INT16);
    if (!app || !cert_path || !key_path) {
        err.error.err_i16 = -1;
        return err;
    }

    pthread_mutex_lock(&g_app_tls_reload_mu);

    if (!app->use_ssl || !app->ssl_ctx) {
        pthread_mutex_unlock(&g_app_tls_reload_mu);
        err.error.err_i16 = -1;
        return err;
    }

    /* Duplicate paths up front so allocation failure cannot leave TLS contexts
     * out of sync with app->cert_path / app->key_path, and so callers may pass
     * app->cert_path / app->key_path directly when reloading in place. */
    char *new_cert = cwist_strdup(cert_path);
    char *new_key = cwist_strdup(key_path);
    if (!new_cert || !new_key) {
        cwist_free(new_cert);
        cwist_free(new_key);
        pthread_mutex_unlock(&g_app_tls_reload_mu);
        err.error.err_i16 = -1;
        return err;
    }
    if (cwist_full_gc_enabled()) {
        cwist_gc_scope_disown(new_cert);
        cwist_gc_scope_disown(new_key);
    }

#ifdef CWIST_HTTP3
    cwist_http3_context **mp_ctxs = NULL;
    size_t mp_count = 0;
    if (app->use_https3) {
        if (cwist_multiport_h3_collect_contexts(app, &mp_ctxs, &mp_count) != 0) {
            cwist_free(new_cert);
            cwist_free(new_key);
            pthread_mutex_unlock(&g_app_tls_reload_mu);
            err.error.err_i16 = -1;
            return err;
        }
    }
#endif

    const char *old_cert = app->cert_path;
    const char *old_key = app->key_path;
    (void)old_cert;
    (void)old_key;

    err = cwist_https_reload_context(app->ssl_ctx, new_cert, new_key, app);
    if (!cwist_error_is_ok(&err)) {
#ifdef CWIST_HTTP3
        cwist_free(mp_ctxs);
#endif
        cwist_free(new_cert);
        cwist_free(new_key);
        pthread_mutex_unlock(&g_app_tls_reload_mu);
        return err;
    }

    /* HTTPS/3 keeps its own SSL_CTX for the QUIC engine (and multiport H3
     * fan-out listeners each keep their own); swap all of them together and
     * roll back on partial failure so TCP and QUIC never diverge. */
#ifdef CWIST_HTTP3
    if (app->use_https3) {
        bool main_h3_reloaded = false;
        size_t mp_reloaded = 0;
        if (app->h3_ctx) {
            err = cwist_http3_reload_context(app->h3_ctx, new_cert, new_key);
            if (!cwist_error_is_ok(&err)) {
                goto rollback_h3;
            }
            main_h3_reloaded = true;
        }
        for (; mp_reloaded < mp_count; mp_reloaded++) {
            err = cwist_http3_reload_context(mp_ctxs[mp_reloaded], new_cert, new_key);
            if (!cwist_error_is_ok(&err)) {
                goto rollback_h3;
            }
        }
        cwist_free(mp_ctxs);
        goto commit_paths;

    rollback_h3:
        if (old_cert && old_key) {
            for (size_t i = 0; i < mp_reloaded; i++) {
                cwist_error_t rb = cwist_http3_reload_context(mp_ctxs[i], old_cert, old_key);
                cwist_error_dispose(&rb);
            }
            if (main_h3_reloaded && app->h3_ctx) {
                cwist_error_t rb = cwist_http3_reload_context(app->h3_ctx, old_cert, old_key);
                cwist_error_dispose(&rb);
            }
            cwist_error_t rb = cwist_https_reload_context(app->ssl_ctx, old_cert, old_key, app);
            cwist_error_dispose(&rb);
        }
        cwist_free(mp_ctxs);
        cwist_free(new_cert);
        cwist_free(new_key);
        pthread_mutex_unlock(&g_app_tls_reload_mu);
        return err;
    }
    cwist_free(mp_ctxs);
commit_paths:
#endif

    cwist_free(app->cert_path);
    cwist_free(app->key_path);
    app->cert_path = new_cert;
    app->key_path = new_key;
    pthread_mutex_unlock(&g_app_tls_reload_mu);
    return err;
#endif
}

void cwist_app_use_pqc_layer(cwist_app *app, bool enabled) {
    if (!app) return;
    app->pqc_layer_enabled = enabled;
#if defined(CWIST_PLATFORM_HOSTED)
    cwist_app_apply_pqc_to_http3(app);
#endif
}

void cwist_app_set_tls_groups(cwist_app *app, const char *groups) {
    if (!app) return;
    if (app->tls_groups) {
        cwist_free(app->tls_groups);
        app->tls_groups = NULL;
    }
    if (groups) {
        app->tls_groups = cwist_strdup(groups);
        if (app->tls_groups && cwist_full_gc_enabled()) {
            cwist_gc_scope_disown(app->tls_groups);
        }
    }
#if defined(CWIST_PLATFORM_HOSTED)
    cwist_app_apply_pqc_to_http3(app);
#endif
}

cwist_error_t cwist_app_use_https2(cwist_app *app, bool enabled) {
    cwist_error_t err = make_error(CWIST_ERR_INT16);
    if (!app) {
        err.error.err_i16 = -1;
        return err;
    }

#if !defined(CWIST_PLATFORM_HOSTED)
    (void)enabled;
    err.error.err_i16 = -1; /* HTTP/2 transport is native-only */
    return err;
#else
    err.error.err_i16 = 0;
    if (app->use_ssl) {
        cwist_https_options options = {.enable_http2 = enabled, .enable_http3 = app->use_https3};
        err = cwist_app_refresh_https_context(app, app->cert_path, app->key_path, options, false);
        if (!cwist_error_is_ok(&err)) return err;
    }
    app->use_https2 = enabled;
    cwist_app_refresh_https_request_handler(app);
    return err;
#endif
}

cwist_error_t cwist_app_use_https3(cwist_app *app, bool enabled) {
    cwist_error_t err = make_error(CWIST_ERR_INT16);
    if (!app) {
        err.error.err_i16 = -1;
        return err;
    }

#if !defined(CWIST_PLATFORM_HOSTED) || !defined(CWIST_HTTP3)
    (void)enabled;
    err.error.err_i16 = -1; /* HTTP/3 transport is native-only, or compiled out (CWIST_HTTP3=0) */
    return err;
#else
    err.error.err_i16 = 0;
    if (app->use_ssl) {
        cwist_https_options options = {.enable_http2 = app->use_https2, .enable_http3 = enabled};
        err = cwist_app_refresh_https_context(app, app->cert_path, app->key_path, options, true);
        if (!cwist_error_is_ok(&err)) return err;
    }
    app->use_https3 = enabled;
    return err;
#endif
}

cwist_error_t cwist_app_use_http2(cwist_app *app, bool enabled) {
    cwist_error_t err = make_error(CWIST_ERR_INT16);
    if (!app) {
        err.error.err_i16 = -1;
        return err;
    }

    app->use_http2 = enabled;
    err.error.err_i16 = 0;
    return err;
}

cwist_error_t cwist_app_use_http3(cwist_app *app, bool enabled) {
    cwist_error_t err = make_error(CWIST_ERR_INT16);
    if (!app) {
        err.error.err_i16 = -1;
        return err;
    }

#if !defined(CWIST_PLATFORM_HOSTED) || !defined(CWIST_HTTP3)
    (void)enabled;
    err.error.err_i16 = -1; /* HTTP/3 transport is native-only, or compiled out (CWIST_HTTP3=0) */
    return err;
#else
    cwist_http3_context *next = NULL;
    err = cwist_app_build_http3_context(app, app->cert_path, app->key_path, app->use_https3,
                                        enabled, &next);
    if (!cwist_error_is_ok(&err)) return err;
    if (cwist_app_apply_pqc_to_http3_ctx(app, next) != 0) {
        cwist_http3_destroy_context(next);
        err.error.err_i16 = CWIST_FAILURE;
        return err;
    }
    cwist_app_replace_http3_context(app, next);
    app->use_http3 = enabled;
    return err;
#endif
}

struct cwist_http3_context *cwist_app_http3_context(cwist_app *app) {
    return app ? app->h3_ctx : NULL;
}

void cwist_app_use_webtransport(cwist_app *app, cwist_webtransport_handler_func handler) {
    if (!app) return;
    app->wt_handler = handler;
#if defined(CWIST_PLATFORM_HOSTED) && defined(CWIST_HTTP3)
    if (app->h3_ctx) {
        cwist_http3_set_webtransport_handler(app->h3_ctx, handler);
    }
#endif
}

/**
 * @brief Open a SQLite database and attach it as the shared application handle.
 * @param app Application being configured.
 * @param db_path Filesystem path or SQLite URI to open.
 * @return Tagged CWIST error describing success or failure.
 */
cwist_error_t cwist_app_use_db(cwist_app *app, const char *db_path) {
    cwist_error_t err = make_error(CWIST_ERR_INT16);
    if (!app || !db_path) {
        err.error.err_i16 = -1;
        return err;
    }

#if !defined(CWIST_PLATFORM_HOSTED) || !defined(CWIST_DB)
    err.error.err_i16 =
        -1; /* SQLite lives outside the minimal WASM core, or is compiled out (CWIST_DB=0) */
    return err;
#else
    cwist_db *db = NULL;
    err = cwist_db_open(&db, db_path);
    if (err.error.err_i16 < 0) {
        return err;
    }

    if (app->nuke_enabled) {
        cwist_nuke_close();
    }
    if (app->db) {
        if (app->nuke_enabled) {
            ttak_mem_free(app->db);
        } else {
            cwist_db_close(app->db);
        }
        app->db = NULL;
    }
    if (app->db_path) {
        cwist_free(app->db_path);
        app->db_path = NULL;
    }

    app->db = db;
    app->db_path = cwist_strdup(db_path);
    if (app->db_path && cwist_full_gc_enabled()) cwist_gc_scope_disown(app->db_path);
    app->nuke_enabled = false;
    return err;
#endif
}

/**
 * @brief Enable NUKE DB and fall back to standard SQLite when RAM bootstrap fails.
 * @param app Application being configured.
 * @param db_path On-disk database file to mirror into memory.
 * @param sync_interval_ms Synchronization interval forwarded to NUKE DB.
 * @return Tagged CWIST error describing success or failure.
 */
cwist_error_t cwist_app_use_nuke_db(cwist_app *app, const char *db_path, int sync_interval_ms) {
    cwist_error_t err = make_error(CWIST_ERR_INT16);
    if (!app || !db_path) {
        err.error.err_i16 = -1;
        return err;
    }

#if !defined(CWIST_PLATFORM_HOSTED) || !defined(CWIST_DB)
    (void)sync_interval_ms;
    err.error.err_i16 =
        -1; /* NUKE DB needs native libttak memory, or is compiled out (CWIST_DB=0) */
    return err;
#else
    int nuke_rc = cwist_nuke_init(db_path, sync_interval_ms);
    if (nuke_rc == CWIST_NUKE_ERR_LOW_MEMORY) {
        fprintf(
            stderr,
            "[CWIST] Nuke DB disabled for '%s' (insufficient RAM). Falling back to standard SQLite.\n",
            db_path);
        return cwist_app_use_db(app, db_path);
    } else if (nuke_rc != CWIST_NUKE_OK) {
        err.error.err_i16 = -1;
        return err;
    }

    if (app->db) {
        if (app->nuke_enabled)
            ttak_mem_free(app->db);
        else
            cwist_db_close(app->db);
        app->db = NULL;
    }
    if (app->db_path) {
        cwist_free(app->db_path);
    }

    app->db = (cwist_db *)ttak_mem_alloc_safe(sizeof(cwist_db), __TTAK_UNSAFE_MEM_FOREVER__,
                                              cwist_app_mem_now(), false, false, true, true,
                                              TTAK_MEM_DEFAULT);
    if (!app->db) {
        cwist_nuke_close();
        err.error.err_i16 = -1;
        return err;
    }
    app->db->conn = cwist_nuke_get_db();
    app->db_path = cwist_strdup(db_path);
    if (app->db_path && cwist_full_gc_enabled()) cwist_gc_scope_disown(app->db_path);
    app->nuke_enabled = true;

    err.error.err_i16 = 0;
    return err;
#endif
}

/**
 * @brief Return the active shared database wrapper for the application.
 * @param app Application whose database handle should be queried.
 * @return Database wrapper, or NULL when no database is configured.
 */
cwist_db *cwist_app_get_db(cwist_app *app) {
    if (!app) return NULL;
#if defined(CWIST_PLATFORM_HOSTED) && defined(CWIST_DB)
    if (app->nuke_enabled) {
        app->db->conn = cwist_nuke_get_db();
    }
#endif
    return app->db;
}

cwist_error_t cwist_app_use_db_pool(cwist_app *app, const char *db_path, size_t max_conns) {
    cwist_error_t err = make_error(CWIST_ERR_INT16);
    if (!app || !db_path || max_conns == 0) {
        err.error.err_i16 = -1;
        return err;
    }
#if !defined(CWIST_PLATFORM_HOSTED) || !defined(CWIST_DB)
    (void)db_path;
    (void)max_conns;
    err.error.err_i16 =
        -1; /* connection pools need native sockets/threads, or are compiled out (CWIST_DB=0) */
    return err;
#else
    if (app->db_pool) {
        cwist_db_pool_destroy((cwist_db_pool_t *)app->db_pool);
    }
    app->db_pool = cwist_db_pool_create(db_path, max_conns);
    if (!app->db_pool) {
        err.error.err_i16 = -1;
        return err;
    }
    err.error.err_i16 = 0;
    return err;
#endif
}

cwist_db_pool_t *cwist_app_get_db_pool(cwist_app *app) {
    if (!app) return NULL;
    /* A detached multiport sub-app uses (but does not own) its root's pool
     * (#999). */
#if defined(CWIST_PLATFORM_HOSTED)
    if (!app->db_pool) {
        cwist_app *root = cwist_multiport_root_of(app);
        if (root) return (cwist_db_pool_t *)root->db_pool;
    }
#endif
    return (cwist_db_pool_t *)app->db_pool;
}

cwist_error_t cwist_app_use_redis(cwist_app *app, const char *host, int port, size_t max_conns) {
    cwist_error_t err = make_error(CWIST_ERR_INT16);
    if (!app || !host || port <= 0 || max_conns == 0) {
        err.error.err_i16 = -1;
        return err;
    }
#if !defined(CWIST_PLATFORM_HOSTED)
    (void)host;
    (void)port;
    (void)max_conns;
    err.error.err_i16 = -1; /* Redis needs native sockets */
    return err;
#else
    if (app->redis_pool) {
        cwist_redis_pool_destroy((cwist_redis_pool_t *)app->redis_pool);
    }
    app->redis_pool = cwist_redis_pool_create(host, port, max_conns);
    if (!app->redis_pool) {
        err.error.err_i16 = -1;
        return err;
    }
    err.error.err_i16 = 0;
    return err;
#endif
}

cwist_redis_pool_t *cwist_app_get_redis_pool(cwist_app *app) {
    if (!app) return NULL;
#if defined(CWIST_PLATFORM_HOSTED)
    if (!app->redis_pool) {
        cwist_app *root = cwist_multiport_root_of(app);
        if (root) return (cwist_redis_pool_t *)root->redis_pool;
    }
#endif
    return (cwist_redis_pool_t *)app->redis_pool;
}

cwist_error_t cwist_app_use_scheduler(cwist_app *app, size_t worker_count, size_t queue_capacity) {
    cwist_error_t err = make_error(CWIST_ERR_INT16);
    if (!app || worker_count == 0) {
        err.error.err_i16 = -1;
        return err;
    }
#if !defined(CWIST_PLATFORM_HOSTED)
    (void)worker_count;
    (void)queue_capacity;
    err.error.err_i16 = -1; /* worker pools need native threads */
    return err;
#else
    if (app->scheduler) {
        cwist_scheduler_destroy((cwist_scheduler_t *)app->scheduler);
    }
    app->scheduler = cwist_scheduler_create(worker_count, queue_capacity);
    if (!app->scheduler) {
        err.error.err_i16 = -1;
        return err;
    }
    err.error.err_i16 = 0;
    return err;
#endif
}

cwist_scheduler_t *cwist_app_get_scheduler(cwist_app *app) {
    if (!app) return NULL;
    return (cwist_scheduler_t *)app->scheduler;
}

/**
 * @brief Register a filesystem directory to be served beneath a URL prefix.
 * @param app Application being configured.
 * @param url_prefix Request-path prefix such as "/static".
 * @param directory Filesystem directory that backs the mapping.
 * @return Tagged CWIST error describing success or failure.
 */
cwist_error_t cwist_app_static(cwist_app *app, const char *url_prefix, const char *directory) {
    cwist_error_t err = make_error(CWIST_ERR_INT16);
    if (!app || !url_prefix || !directory) {
        err.error.err_i16 = -1;
        return err;
    }

    char *normalized = cwist_normalize_prefix(url_prefix);
    if (!normalized) {
        err.error.err_i16 = -1;
        return err;
    }

    char *resolved = cwist_normalize_directory(directory);
    if (!resolved) {
        cwist_free(normalized);
        err.error.err_i16 = -1;
        return err;
    }

    cwist_static_dir *entry = (cwist_static_dir *)cwist_alloc(sizeof(cwist_static_dir));
    if (!entry) {
        cwist_free(normalized);
        cwist_free(resolved);
        err.error.err_i16 = -1;
        return err;
    }

    entry->url_prefix = normalized;
    entry->fs_root = resolved;
    entry->cache_control = NULL;
    if (cwist_full_gc_enabled()) {
        cwist_gc_scope_disown(entry);
        cwist_gc_scope_disown(normalized);
    }
    entry->next = app->static_dirs;
    app->static_dirs = entry;

    err.error.err_i16 = 0;
    return err;
}

/**
 * @brief Register a filesystem directory with a custom Cache-Control header.
 * @param app Application being configured.
 * @param url_prefix Request-path prefix such as "/static".
 * @param directory Filesystem directory that backs the mapping.
 * @param cache_control Value for the Cache-Control header (e.g. "public, max-age=86400").
 * @return Tagged CWIST error describing success or failure.
 */
cwist_error_t cwist_app_static_with_cache(cwist_app *app, const char *url_prefix,
                                          const char *directory, const char *cache_control) {
    cwist_error_t err = make_error(CWIST_ERR_INT16);
    if (!app || !url_prefix || !directory || !cache_control) {
        err.error.err_i16 = -1;
        return err;
    }

    char *normalized = cwist_normalize_prefix(url_prefix);
    if (!normalized) {
        err.error.err_i16 = -1;
        return err;
    }

    char *resolved = cwist_normalize_directory(directory);
    if (!resolved) {
        cwist_free(normalized);
        err.error.err_i16 = -1;
        return err;
    }

    cwist_static_dir *entry = (cwist_static_dir *)cwist_alloc(sizeof(cwist_static_dir));
    if (!entry) {
        cwist_free(normalized);
        cwist_free(resolved);
        err.error.err_i16 = -1;
        return err;
    }

    entry->url_prefix = normalized;
    entry->fs_root = resolved;
    entry->cache_control = cwist_strdup(cache_control);
    if (!entry->cache_control) {
        cwist_free(normalized);
        cwist_free(resolved);
        cwist_free(entry);
        err.error.err_i16 = -1;
        return err;
    }
    if (cwist_full_gc_enabled()) {
        cwist_gc_scope_disown(entry);
        cwist_gc_scope_disown(normalized);
        cwist_gc_scope_disown(entry->cache_control);
    }
    entry->next = app->static_dirs;
    app->static_dirs = entry;

    err.error.err_i16 = 0;
    return err;
}

static void add_route_named(cwist_app *app, const char *path, const char *name,
                            cwist_http_method_t method, cwist_handler_func handler,
                            cwist_endpoint_opt_t opts) {
    if (!app || !app->router || !path) return;
    if (opts == 0) {
        opts = CWIST_ENDPOINT_DEFAULT;
    }
    const cwist_route_target target = {.handler = handler};
    cwist_route_table_insert(app->router, path, name, method, &target, opts);
}

/* Shared body of the cwist_app_*_ex() registrations. The context is owned by
 * the route table from here on, including on every failure path. */
static cwist_error_t add_route_ex(cwist_app *app, const char *path, cwist_http_method_t method,
                                  cwist_handler_ex_func handler, void *user_ctx,
                                  cwist_handler_ctx_destroy_func destroy) {
    cwist_error_t err = make_error(CWIST_ERR_INT16);
    if (!app || !app->router || !handler) {
        if (destroy) destroy(user_ctx);
        err.error.err_i16 = -1;
        return err;
    }
    const cwist_route_target target = {
        .handler_ex = handler, .user_ctx = user_ctx, .ctx_destroy = destroy};
    /* On failure the table has already released the context. */
    bool ok =
        cwist_route_table_insert(app->router, path, NULL, method, &target, CWIST_ENDPOINT_DEFAULT);
    err.error.err_i16 = ok ? 0 : -1;
    return err;
}

cwist_error_t cwist_app_get_ex(cwist_app *app, const char *path, cwist_handler_ex_func handler,
                               void *user_ctx, cwist_handler_ctx_destroy_func destroy) {
    return add_route_ex(app, path, CWIST_HTTP_GET, handler, user_ctx, destroy);
}

cwist_error_t cwist_app_post_ex(cwist_app *app, const char *path, cwist_handler_ex_func handler,
                                void *user_ctx, cwist_handler_ctx_destroy_func destroy) {
    return add_route_ex(app, path, CWIST_HTTP_POST, handler, user_ctx, destroy);
}

cwist_error_t cwist_app_put_ex(cwist_app *app, const char *path, cwist_handler_ex_func handler,
                               void *user_ctx, cwist_handler_ctx_destroy_func destroy) {
    return add_route_ex(app, path, CWIST_HTTP_PUT, handler, user_ctx, destroy);
}

cwist_error_t cwist_app_delete_ex(cwist_app *app, const char *path, cwist_handler_ex_func handler,
                                  void *user_ctx, cwist_handler_ctx_destroy_func destroy) {
    return add_route_ex(app, path, CWIST_HTTP_DELETE, handler, user_ctx, destroy);
}

cwist_error_t cwist_app_patch_ex(cwist_app *app, const char *path, cwist_handler_ex_func handler,
                                 void *user_ctx, cwist_handler_ctx_destroy_func destroy) {
    return add_route_ex(app, path, CWIST_HTTP_PATCH, handler, user_ctx, destroy);
}

static void add_route(cwist_app *app, const char *path, cwist_http_method_t method,
                      cwist_handler_func handler, cwist_endpoint_opt_t opts) {
    add_route_named(app, path, NULL, method, handler, opts);
}

/**
 * @brief Register a GET handler with default endpoint options.
 * @param app Application being configured.
 * @param path Exact route path.
 * @param handler HTTP handler invoked for matching requests.
 */
void cwist_app_get(cwist_app *app, const char *path, cwist_handler_func handler) {
    add_route(app, path, CWIST_HTTP_GET, handler, CWIST_ENDPOINT_DEFAULT);
}

#include <cwist/sys/metrics/metrics.h>

static void cwist_metrics_route_handler(cwist_http_request *req, cwist_http_response *res) {
    (void)req;
    cwist_metrics_serve_http(res);
}

void cwist_app_enable_metrics(cwist_app *app) {
    if (!app) return;
    cwist_app_get(app, "/metrics", cwist_metrics_route_handler);
}

static void cwist_healthz_route_handler(cwist_http_request *req, cwist_http_response *res) {
    (void)req;
    cwist_app_healthz(res);
}

static void cwist_liveness_route_handler(cwist_http_request *req, cwist_http_response *res) {
    (void)req;
    if (!res) return;
    cwist_error_t err = cwist_sstring_assign(res->body, "{\"status\":\"alive\"}");
    if (!cwist_error_is_ok(&err)) {
        cwist_error_dispose(&err);
        res->status_code = CWIST_HTTP_INTERNAL_ERROR;
        return;
    }
    cwist_error_dispose(&err);

    err = cwist_http_header_add(&res->headers, "Content-Type", "application/json");
    if (!cwist_error_is_ok(&err)) {
        cwist_error_dispose(&err);
        res->status_code = CWIST_HTTP_INTERNAL_ERROR;
        return;
    }
    cwist_error_dispose(&err);

    res->status_code = CWIST_HTTP_OK;
}

static void cwist_readiness_route_handler(cwist_http_request *req, cwist_http_response *res) {
    (void)req;
    cwist_app_healthz(res);
}

void cwist_app_enable_healthz(cwist_app *app) {
    if (!app) return;
    cwist_app_get(app, "/healthz", cwist_healthz_route_handler);
    cwist_app_get(app, "/live", cwist_liveness_route_handler);
    cwist_app_get(app, "/ready", cwist_readiness_route_handler);
}

void cwist_app_get_named(cwist_app *app, const char *path, const char *name,
                         cwist_handler_func handler) {
    add_route_named(app, path, name, CWIST_HTTP_GET, handler, CWIST_ENDPOINT_DEFAULT);
}

/**
 * @brief Register a POST handler with default endpoint options.
 * @param app Application being configured.
 * @param path Exact route path.
 * @param handler HTTP handler invoked for matching requests.
 */
void cwist_app_post(cwist_app *app, const char *path, cwist_handler_func handler) {
    add_route(app, path, CWIST_HTTP_POST, handler, CWIST_ENDPOINT_DEFAULT);
}

bool cwist_app_post_checked(cwist_app *app, const char *path, cwist_handler_func handler) {
    if (!app || !app->router || !path) return false;
    const cwist_route_target target = {.handler = handler};
    return cwist_route_table_insert(app->router, path, NULL, CWIST_HTTP_POST, &target,
                                    CWIST_ENDPOINT_DEFAULT);
}

void cwist_app_put(cwist_app *app, const char *path, cwist_handler_func handler) {
    add_route(app, path, CWIST_HTTP_PUT, handler, CWIST_ENDPOINT_DEFAULT);
}

void cwist_app_delete(cwist_app *app, const char *path, cwist_handler_func handler) {
    add_route(app, path, CWIST_HTTP_DELETE, handler, CWIST_ENDPOINT_DEFAULT);
}

void cwist_app_patch(cwist_app *app, const char *path, cwist_handler_func handler) {
    add_route(app, path, CWIST_HTTP_PATCH, handler, CWIST_ENDPOINT_DEFAULT);
}

void cwist_app_post_named(cwist_app *app, const char *path, const char *name,
                          cwist_handler_func handler) {
    add_route_named(app, path, name, CWIST_HTTP_POST, handler, CWIST_ENDPOINT_DEFAULT);
}

void cwist_app_put_named(cwist_app *app, const char *path, const char *name,
                         cwist_handler_func handler) {
    add_route_named(app, path, name, CWIST_HTTP_PUT, handler, CWIST_ENDPOINT_DEFAULT);
}

void cwist_app_delete_named(cwist_app *app, const char *path, const char *name,
                            cwist_handler_func handler) {
    add_route_named(app, path, name, CWIST_HTTP_DELETE, handler, CWIST_ENDPOINT_DEFAULT);
}

void cwist_app_patch_named(cwist_app *app, const char *path, const char *name,
                           cwist_handler_func handler) {
    add_route_named(app, path, name, CWIST_HTTP_PATCH, handler, CWIST_ENDPOINT_DEFAULT);
}

/**
 * @brief Register a WebSocket upgrade endpoint with default options.
 * @param app Application being configured.
 * @param path Exact GET route that should upgrade to WebSocket.
 * @param handler WebSocket handler invoked after a successful upgrade.
 */
void cwist_app_ws(cwist_app *app, const char *path, cwist_ws_handler_func handler) {
#ifdef CWIST_WS
    if (!app || !app->router || !path) return;
    const cwist_route_target target = {.ws_handler = handler};
    cwist_route_table_insert(app->router, path, NULL, CWIST_HTTP_GET, &target,
                             CWIST_ENDPOINT_DEFAULT);
#else
    /* WebSocket compiled out (CWIST_WS=0): registration is a no-op. */
    (void)app;
    (void)path;
    (void)handler;
#endif
}

/**
 * @brief Register a callback-shaped non-blocking WebSocket endpoint (C1M mode).
 * @param app Application being configured.
 * @param path Exact GET route that should upgrade to WebSocket.
 * @param on_message Callback invoked per complete message on the reactor path.
 * @param user_data Opaque pointer forwarded to the callback.
 */
void cwist_app_ws_async(cwist_app *app, const char *path, cwist_ws_on_message_t on_message,
                        void *user_data) {
    (void)cwist_app_internal_ws_async(app, path, on_message, NULL, NULL, user_data, 0);
}

#ifdef CWIST_WS
/* Register an async WebSocket route. Takes ownership of @p user_data when
 * @p destroy is set: on failure the destructor has run. */
static bool app_ws_async_insert(cwist_app *app, const char *path, cwist_ws_on_message_t on_message,
                                cwist_ws_on_open_t on_open, cwist_ws_on_close_t on_close,
                                void *user_data, cwist_handler_ctx_destroy_func destroy,
                                size_t max_message_bytes, const char *subprotocol) {
    if (!app || !app->router || !path || !on_message) {
        if (destroy) destroy(user_data);
        return false;
    }
    const cwist_route_target target = {.user_ctx = user_data,
                                       .ctx_destroy = destroy,
                                       .ws_async_on_message = on_message,
                                       .ws_async_on_open = on_open,
                                       .ws_async_on_close = on_close,
                                       .ws_async_max_message_bytes = max_message_bytes,
                                       .ws_async_subprotocol = subprotocol};
    /* On failure the table has already released the context. */
    return cwist_route_table_insert(app->router, path, NULL, CWIST_HTTP_GET, &target,
                                    CWIST_ENDPOINT_DEFAULT);
}

/* The WebSocket layer reports a failure right after on_open through
 * on_close only when an on_open was given. A route with just on_close gets
 * this one, so its on_close still runs for every connection that opened. */
static void app_ws_async_open_noop(cwist_websocket_async *ws, void *user_data) {
    (void)ws;
    (void)user_data;
}
#endif

bool cwist_app_internal_ws_async(cwist_app *app, const char *path, cwist_ws_on_message_t on_message,
                                 cwist_ws_on_open_t on_open, cwist_ws_on_close_t on_close,
                                 void *user_data, size_t max_message_bytes) {
#ifdef CWIST_WS
    return app_ws_async_insert(app, path, on_message, on_open, on_close, user_data, NULL,
                               max_message_bytes, NULL);
#else
    (void)app;
    (void)path;
    (void)on_message;
    (void)on_open;
    (void)on_close;
    (void)user_data;
    (void)max_message_bytes;
    return false;
#endif
}

bool cwist_app_internal_ws_async_proto(cwist_app *app, const char *path,
                                       cwist_ws_on_message_t on_message,
                                       cwist_ws_on_open_t on_open, cwist_ws_on_close_t on_close,
                                       void *user_data, cwist_handler_ctx_destroy_func destroy,
                                       const char *subprotocol) {
#ifdef CWIST_WS
    return app_ws_async_insert(app, path, on_message, on_open, on_close, user_data, destroy, 0,
                               subprotocol);
#else
    (void)app;
    (void)path;
    (void)on_message;
    (void)on_open;
    (void)on_close;
    (void)subprotocol;
    if (destroy) destroy(user_data);
    return false;
#endif
}

cwist_error_t cwist_app_ws_async_ex(cwist_app *app, const char *path, cwist_ws_on_open_t on_open,
                                    cwist_ws_on_message_t on_message,
                                    cwist_ws_on_close_t on_close, void *user_data,
                                    cwist_handler_ctx_destroy_func destroy) {
    cwist_error_t err = make_error(CWIST_ERR_INT16);
    err.error.err_i16 = -1;
#ifdef CWIST_WS
    if (!on_open && on_close) on_open = app_ws_async_open_noop;
    if (app_ws_async_insert(app, path, on_message, on_open, on_close, user_data, destroy, 0,
                            NULL))
        err.error.err_i16 = 0;
#else
    /* WebSocket compiled out (CWIST_WS=0): nothing can be registered. */
    (void)app;
    (void)path;
    (void)on_open;
    (void)on_message;
    (void)on_close;
    if (destroy) destroy(user_data);
#endif
    return err;
}

/* Forwards to the inline helper so the two can never disagree. */
bool cwist_endpoint_has_extern(cwist_endpoint_opt_t opts, cwist_endpoint_opt_t flag) {
    return cwist_endpoint_has(opts, flag);
}

/**
 * @brief Register a GET handler with explicit endpoint options.
 * @param app Application being configured.
 * @param path Exact route path.
 * @param handler HTTP handler invoked for matching requests.
 * @param opts Endpoint flags controlling cache and transport behavior.
 */
void cwist_app_get_opt(cwist_app *app, const char *path, cwist_handler_func handler,
                       cwist_endpoint_opt_t opts) {
    add_route(app, path, CWIST_HTTP_GET, handler, opts);
}

/**
 * @brief Register a POST handler with explicit endpoint options.
 * @param app Application being configured.
 * @param path Exact route path.
 * @param handler HTTP handler invoked for matching requests.
 * @param opts Endpoint flags controlling cache and transport behavior.
 */
void cwist_app_post_opt(cwist_app *app, const char *path, cwist_handler_func handler,
                        cwist_endpoint_opt_t opts) {
    add_route(app, path, CWIST_HTTP_POST, handler, opts);
}

void cwist_app_put_opt(cwist_app *app, const char *path, cwist_handler_func handler,
                       cwist_endpoint_opt_t opts) {
    add_route(app, path, CWIST_HTTP_PUT, handler, opts);
}

void cwist_app_delete_opt(cwist_app *app, const char *path, cwist_handler_func handler,
                          cwist_endpoint_opt_t opts) {
    add_route(app, path, CWIST_HTTP_DELETE, handler, opts);
}

void cwist_app_patch_opt(cwist_app *app, const char *path, cwist_handler_func handler,
                         cwist_endpoint_opt_t opts) {
    add_route(app, path, CWIST_HTTP_PATCH, handler, opts);
}

/**
 * @brief Register a WebSocket route with explicit endpoint options.
 * @param app Application being configured.
 * @param path Exact GET route that should upgrade to WebSocket.
 * @param handler WebSocket handler invoked after a successful upgrade.
 * @param opts Endpoint flags associated with the route.
 */
cwist_error_t cwist_app_ws_opt_ex(cwist_app *app, const char *path,
                                  cwist_ws_handler_ex_func handler, cwist_endpoint_opt_t opts,
                                  void *user_ctx, cwist_handler_ctx_destroy_func destroy) {
    cwist_error_t err = make_error(CWIST_ERR_INT16);
    err.error.err_i16 = -1;
#ifdef CWIST_WS
    if (!app || !app->router || !path || !handler) {
        if (destroy) destroy(user_ctx);
        return err;
    }
    const cwist_route_target target = {
        .ws_handler_ex = handler, .user_ctx = user_ctx, .ctx_destroy = destroy};
    /* On failure the table has already released the context. */
    if (cwist_route_table_insert(app->router, path, NULL, CWIST_HTTP_GET, &target,
                                 opts ? opts : CWIST_ENDPOINT_DEFAULT))
        err.error.err_i16 = 0;
#else
    /* WebSocket compiled out (CWIST_WS=0): nothing can be registered. */
    (void)app;
    (void)path;
    (void)handler;
    (void)opts;
    if (destroy) destroy(user_ctx);
#endif
    return err;
}

cwist_error_t cwist_app_ws_ex(cwist_app *app, const char *path, cwist_ws_handler_ex_func handler,
                              void *user_ctx, cwist_handler_ctx_destroy_func destroy) {
    return cwist_app_ws_opt_ex(app, path, handler, CWIST_ENDPOINT_DEFAULT, user_ctx, destroy);
}

cwist_error_t cwist_app_route_ex(cwist_app *app, cwist_http_method_t method, const char *path,
                                 const char *name, cwist_endpoint_opt_t opts,
                                 cwist_handler_ex_func handler, void *user_ctx,
                                 cwist_handler_ctx_destroy_func destroy) {
    cwist_error_t err = make_error(CWIST_ERR_INT16);
    err.error.err_i16 = -1;
    if (!app || !app->router || !path || !handler || (int)method < 0 ||
        method >= CWIST_HTTP_UNKNOWN) {
        if (destroy) destroy(user_ctx);
        return err;
    }
    const cwist_route_target target = {
        .handler_ex = handler, .user_ctx = user_ctx, .ctx_destroy = destroy};
    if (cwist_route_table_insert(app->router, path, name, method, &target,
                                 opts ? opts : CWIST_ENDPOINT_DEFAULT))
        err.error.err_i16 = 0;
    return err;
}

void cwist_app_ws_opt(cwist_app *app, const char *path, cwist_ws_handler_func handler,
                      cwist_endpoint_opt_t opts) {
#ifdef CWIST_WS
    if (!app || !app->router || !path) return;
    if (opts == 0) {
        opts = CWIST_ENDPOINT_DEFAULT;
    }
    const cwist_route_target target = {.ws_handler = handler};
    cwist_route_table_insert(app->router, path, NULL, CWIST_HTTP_GET, &target, opts);
#else
    /* WebSocket compiled out (CWIST_WS=0): registration is a no-op. */
    (void)app;
    (void)path;
    (void)handler;
    (void)opts;
#endif
}

#ifdef CWIST_WS
/* The WebSocket route registered for exactly @p path, exact or `:param`. */
static cwist_route_entry *app_find_ws_route(cwist_app *app, const char *path) {
    if (!app || !app->router || !path) return NULL;
    cwist_route_entry *e = cwist_route_table_lookup(app->router, CWIST_HTTP_GET, path);
    if (e && strcmp(e->path, path) != 0) e = NULL;
    if (!e) {
        for (cwist_route_entry *p = app->router->param_routes; p; p = p->next) {
            if (p->method == CWIST_HTTP_GET && strcmp(p->path, path) == 0) {
                e = p;
                break;
            }
        }
    }
    if (!e || (!e->ws_handler && !e->ws_handler_ex && !e->ws_async_on_message)) return NULL;
    return e;
}

/* The route's own policy, created on first use. */
static cwist_ws_route_policy *app_ws_route_policy(cwist_route_entry *e) {
    if (e->ws_policy && e->ws_policy_owned) return e->ws_policy;
    cwist_ws_route_policy *p = (cwist_ws_route_policy *)cwist_alloc(sizeof(*p));
    if (!p) return NULL;
    if (cwist_full_gc_enabled()) cwist_gc_scope_disown(p);
    memset(p, 0, sizeof(*p));
    const cwist_ws_route_policy *shared = e->ws_policy;
    if (shared) {
        p->no_deflate = shared->no_deflate;
        if (shared->has_origins) {
            p->origins = (char **)cwist_alloc_array(
                shared->origin_count ? shared->origin_count : 1, sizeof(char *));
            if (!p->origins) {
                cwist_free(p);
                return NULL;
            }
            if (cwist_full_gc_enabled()) cwist_gc_scope_disown(p->origins);
            p->has_origins = true;
            for (size_t i = 0; i < shared->origin_count; i++) {
                p->origins[i] = cwist_strdup(shared->origins[i]);
                if (!p->origins[i]) {
                    cwist_ws_route_policy_clear_origins(p);
                    cwist_free(p);
                    return NULL;
                }
                if (cwist_full_gc_enabled()) cwist_gc_scope_disown(p->origins[i]);
                p->origin_count = i + 1;
            }
        }
    }
    e->ws_policy = p;
    e->ws_policy_owned = true;
    return p;
}
#endif /* CWIST_WS */

bool cwist_app_ws_allow_origins(cwist_app *app, const char *path, const char *const *origins,
                                size_t count) {
#ifdef CWIST_WS
    if (count > 0 && !origins) return false;
    for (size_t i = 0; i < count; i++)
        if (!origins[i]) return false;
    cwist_route_entry *e = app_find_ws_route(app, path);
    if (!e) return false;
    char **copy = NULL;
    if (origins) {
        copy = (char **)cwist_alloc_array(count ? count : 1, sizeof(char *));
        if (!copy) return false;
        if (cwist_full_gc_enabled()) cwist_gc_scope_disown(copy);
        for (size_t i = 0; i < count; i++) {
            copy[i] = cwist_strdup(origins[i]);
            if (!copy[i]) {
                for (size_t j = 0; j < i; j++) cwist_free(copy[j]);
                cwist_free(copy);
                return false;
            }
            if (cwist_full_gc_enabled()) cwist_gc_scope_disown(copy[i]);
        }
    }
    cwist_ws_route_policy *p = app_ws_route_policy(e);
    if (!p) {
        for (size_t i = 0; i < count; i++) cwist_free(copy[i]);
        cwist_free(copy);
        return false;
    }
    cwist_ws_route_policy_clear_origins(p);
    if (origins) {
        p->origins = copy;
        p->origin_count = count;
        p->has_origins = true;
    }
    return true;
#else
    (void)app;
    (void)path;
    (void)origins;
    (void)count;
    return false;
#endif
}

bool cwist_app_ws_set_deflate(cwist_app *app, const char *path, bool enabled) {
#ifdef CWIST_WS
    cwist_route_entry *e = app_find_ws_route(app, path);
    if (!e) return false;
    cwist_ws_route_policy *p = app_ws_route_policy(e);
    if (!p) return false;
    p->no_deflate = !enabled;
    return true;
#else
    (void)app;
    (void)path;
    (void)enabled;
    return false;
#endif
}

static bool match_path(const char *pattern, const char *actual, cwist_query_map *params) {
    if (params) {
        cwist_query_map_clear(params);
    }

    const char *p = pattern;
    const char *a = actual;
    for (;;) {
        while (*p == '/') p++;
        while (*a == '/') a++;
        if (*p == '\0' || *a == '\0') return *p == '\0' && *a == '\0';

        const char *p_slash = strchr(p, '/');
        const size_t p_len = p_slash ? (size_t)(p_slash - p) : strlen(p);
        const char *a_slash = strchr(a, '/');
        const size_t a_len = a_slash ? (size_t)(a_slash - a) : strlen(a);

        if (p[0] == ':') {
            char *val = NULL;
            if (cwist_http_path_segment_decode(a, a_len, params ? &val : NULL) != 0) return false;
            if (params) {
                char key[256];
                const size_t klen = (p_len - 1 < 255) ? p_len - 1 : 255;
                memcpy(key, p + 1, klen);
                key[klen] = '\0';
                cwist_query_map_set(params, key, val);
                cwist_free(val);
            }
        } else if (p_len != a_len || memcmp(p, a, p_len) != 0) {
            return false;
        }

        p += p_len;
        a += a_len;
    }
}

static cwist_route_entry *cwist_route_table_find_by_name(cwist_route_table *table,
                                                         const char *name) {
    if (!table || !name) return NULL;
    for (size_t i = 0; i < table->bucket_count; i++) {
        cwist_route_entry *curr = table->buckets[i];
        while (curr) {
            if (curr->name && strcmp(curr->name, name) == 0) return curr;
            curr = curr->next;
        }
    }
    cwist_route_entry *curr = table->param_routes;
    while (curr) {
        if (curr->name && strcmp(curr->name, name) == 0) return curr;
        curr = curr->next;
    }
    return NULL;
}

/** Append @p value percent-encoded as one path segment (RFC 3986 unreserved
 * characters pass through, every other byte becomes %XX). */
static bool url_for_append_encoded(cwist_sstring *out, const char *value) {
    static const char hex[] = "0123456789ABCDEF";
    for (const unsigned char *v = (const unsigned char *)value; *v; v++) {
        char buf[3];
        size_t n = 1;
        if (isalnum(*v) || *v == '-' || *v == '.' || *v == '_' || *v == '~') {
            buf[0] = (char)*v;
        } else {
            buf[0] = '%';
            buf[1] = hex[*v >> 4];
            buf[2] = hex[*v & 0x0f];
            n = 3;
        }
        cwist_error_t err = cwist_sstring_append_len(out, buf, n);
        bool ok = cwist_error_is_ok(&err);
        cwist_error_dispose(&err);
        if (!ok) return false;
    }
    return true;
}

char *cwist_url_for(cwist_app *app, const char *name, cwist_query_map *params) {
    if (!app || !app->router || !name) return NULL;
    cwist_route_entry *entry = cwist_route_table_find_by_name(app->router, name);
    if (!entry) return NULL;
    const char *path = entry->path;
    if (!params || !entry->has_params) {
        return cwist_strdup(path);
    }
    /* Copy the pattern verbatim (leading and trailing '/' included) and
     * replace each ":name" segment with its percent-encoded value, so a
     * value can never add path segments, a query, or a fragment. */
    cwist_sstring *result = cwist_sstring_create();
    if (!result) return NULL;
    bool ok = true;
    const char *p = path;
    while (*p && ok) {
        const char *seg_end = strchr(p, '/');
        size_t seg_len = seg_end ? (size_t)(seg_end - p) : strlen(p);
        const char *val = NULL;
        if (seg_len > 1 && p[0] == ':') {
            char name[256];
            if (seg_len - 1 < sizeof(name)) {
                memcpy(name, p + 1, seg_len - 1);
                name[seg_len - 1] = '\0';
                val = cwist_query_map_get(params, name);
            }
        }
        if (val) {
            ok = url_for_append_encoded(result, val);
        } else {
            cwist_error_t err = cwist_sstring_append_len(result, p, seg_len);
            ok = cwist_error_is_ok(&err);
            cwist_error_dispose(&err);
        }
        p += seg_len;
        if (*p == '/' && ok) {
            cwist_error_t err = cwist_sstring_append_len(result, "/", 1);
            ok = cwist_error_is_ok(&err);
            cwist_error_dispose(&err);
            p++;
        }
    }
    char *out = ok && result->data ? cwist_strdup(result->data) : NULL;
    cwist_sstring_destroy(result);
    return out;
}

// Forward declaration
#if defined(CWIST_PLATFORM_HOSTED)
static _Thread_local _Atomic int *g_app_tls_tracked_fd = NULL;
static _Thread_local pthread_mutex_t *g_app_tls_tracked_fd_mu = NULL;
static void app_tracked_fd_detach(_Atomic int *tracked_fd, pthread_mutex_t *tracked_fd_mu);
static bool app_tracked_fd_attach(_Atomic int *tracked_fd, pthread_mutex_t *tracked_fd_mu,
                                  int client_fd);
#endif

#if defined(CWIST_WS) && defined(CWIST_PLATFORM_HOSTED)
#define CWIST_WS_BLOCKING_MAX_THREADS_DEFAULT 256u
#define CWIST_WS_BLOCKING_MAX_THREADS_LIMIT 4096u

typedef struct app_ws_blocking {
    cwist_app *app;
    cwist_websocket *ws;
    cwist_ws_handler_func handler;
    cwist_ws_handler_ex_func handler_ex;
    void *user_ctx;
    cwist_https_connection *tls; /* wss: the TLS connection, owned here */
    pthread_t tid;
    _Atomic int fd;              /* live socket fd while handler runs, -1 once closing */
    pthread_mutex_t fd_mu;       /* synchronizes shutdown(fd) with close(fd) */
    _Atomic bool done;           /* true once thread is about to exit */
    struct app_ws_blocking *next;
} app_ws_blocking_t;

static pthread_mutex_t g_ws_blocking_mu = PTHREAD_MUTEX_INITIALIZER;
static app_ws_blocking_t *g_ws_blocking_list = NULL;
static size_t g_ws_blocking_count = 0;

static size_t app_ws_blocking_max_threads(void) {
    const char *env = getenv("CWIST_WS_BLOCKING_MAX_THREADS");
    if (env && env[0]) {
        char *end = NULL;
        long parsed = strtol(env, &end, 10);
        if (end && *end == '\0' && parsed >= 1) {
            if ((unsigned long)parsed > CWIST_WS_BLOCKING_MAX_THREADS_LIMIT)
                return CWIST_WS_BLOCKING_MAX_THREADS_LIMIT;
            return (size_t)parsed;
        }
    }
    return CWIST_WS_BLOCKING_MAX_THREADS_DEFAULT;
}

static void app_ws_blocking_close(cwist_websocket *ws, cwist_https_connection *tls, int fd) {
    if (ws) cwist_websocket_destroy(ws);
    if (tls)
        cwist_https_close_connection(tls); /* also closes fd */
    else
        cwist_ws_internal_close_fd(fd);
}

static void app_ws_blocking_reap(cwist_app *app, bool shutdown_all) {
    pthread_mutex_lock(&g_ws_blocking_mu);
    if (shutdown_all) {
        for (app_ws_blocking_t *h = g_ws_blocking_list; h; h = h->next) {
            if (app && h->app != app) continue;
            if (!atomic_load_explicit(&h->done, memory_order_acquire)) {
                pthread_mutex_lock(&h->fd_mu);
                int fd = atomic_load_explicit(&h->fd, memory_order_acquire);
                if (fd >= 0) shutdown(fd, SHUT_RDWR);
                pthread_mutex_unlock(&h->fd_mu);
            }
        }
    }
    app_ws_blocking_t **pp = &g_ws_blocking_list;
    while (*pp) {
        app_ws_blocking_t *h = *pp;
        bool done = atomic_load_explicit(&h->done, memory_order_acquire);
        bool match = !app || h->app == app;
        if (!done && (!shutdown_all || !match)) {
            pp = &h->next;
            continue;
        }
        *pp = h->next;
        if (g_ws_blocking_count > 0) g_ws_blocking_count--;
        if (!done) {
            pthread_mutex_lock(&h->fd_mu);
            int fd = atomic_load_explicit(&h->fd, memory_order_acquire);
            if (fd >= 0) shutdown(fd, SHUT_RDWR);
            pthread_mutex_unlock(&h->fd_mu);
        }
        pthread_mutex_unlock(&g_ws_blocking_mu);
        pthread_join(h->tid, NULL);
        pthread_mutex_destroy(&h->fd_mu);
        cwist_free(h);
        pthread_mutex_lock(&g_ws_blocking_mu);
        pp = &g_ws_blocking_list;
    }
    pthread_mutex_unlock(&g_ws_blocking_mu);
}

static void *app_ws_blocking_main(void *arg) {
    app_ws_blocking_t *h = (app_ws_blocking_t *)arg;
    int fd = h->ws->fd;
    if (atomic_load(&g_cwist_running)) {
        if (h->handler_ex)
            h->handler_ex(h->user_ctx, h->ws);
        else
            h->handler(h->ws);
    }
    pthread_mutex_lock(&h->fd_mu);
    atomic_store_explicit(&h->fd, -1, memory_order_release);
    pthread_mutex_unlock(&h->fd_mu);
    app_ws_blocking_close(h->ws, h->tls, fd);
    h->ws = NULL;
    h->tls = NULL;
    atomic_store_explicit(&h->done, true, memory_order_release);
    return NULL;
}

/**
 * @brief Upgrade a C1M connection for a blocking cwist_app_ws() handler and
 * run the handler on a dedicated, tracked thread.
 *
 * The thread owns the fd from here on: req->ws_async_handoff tells the HTTP
 * layer to release the connection shell without closing or re-arming it.
 * Bytes already read past the upgrade request are a protocol error, because
 * the client must wait for the 101 before sending frames (RFC 6455
 * section 4.1); such a request gets 400 and no upgrade.
 */
static void app_ws_blocking_handoff(cwist_http_request *req, cwist_http_response *res,
                                    const cwist_route_entry *route,
                                    const cwist_ws_upgrade_policy *policy) {
    cwist_http_async_conn_t *aconn = (cwist_http_async_conn_t *)req->async_conn;
    if (aconn->len > 0) {
        /* The validation call parked a deflate decision for this fd (#1507). */
        cwist_ws_internal_forget_upgrade(req->client_fd);
        res->status_code = CWIST_HTTP_BAD_REQUEST;
        cwist_sstring_assign(res->body, "WebSocket Upgrade Failed");
        res->keep_alive = false;
        return;
    }

    app_ws_blocking_reap(NULL, false);
    size_t max_threads = app_ws_blocking_max_threads();
    pthread_mutex_lock(&g_ws_blocking_mu);
    if (!atomic_load(&g_cwist_running) || g_ws_blocking_count >= max_threads) {
        pthread_mutex_unlock(&g_ws_blocking_mu);
        cwist_ws_internal_forget_upgrade(req->client_fd);
        res->status_code = CWIST_HTTP_SERVICE_UNAVAILABLE;
        cwist_sstring_assign(res->body, "Service Unavailable");
        res->keep_alive = false;
        return;
    }
    g_ws_blocking_count++;
    pthread_mutex_unlock(&g_ws_blocking_mu);

    if (aconn->olen > 0 && cwist_http_coalesce_flush_blocking(req->client_fd, aconn) != 0) {
        pthread_mutex_lock(&g_ws_blocking_mu);
        if (g_ws_blocking_count > 0) g_ws_blocking_count--;
        pthread_mutex_unlock(&g_ws_blocking_mu);
        cwist_ws_internal_forget_upgrade(req->client_fd);
        res->status_code = CWIST_HTTP_INTERNAL_ERROR;
        res->keep_alive = false;
        return;
    }
    app_ws_blocking_t *h = cwist_alloc(sizeof(*h));
    if (!h) {
        pthread_mutex_lock(&g_ws_blocking_mu);
        if (g_ws_blocking_count > 0) g_ws_blocking_count--;
        pthread_mutex_unlock(&g_ws_blocking_mu);
        cwist_ws_internal_forget_upgrade(req->client_fd);
        res->status_code = CWIST_HTTP_INTERNAL_ERROR;
        res->keep_alive = false;
        return;
    }
    int fd = req->client_fd;
    int fl = fcntl(fd, F_GETFL, 0);
    if (fl >= 0) fcntl(fd, F_SETFL, fl & ~O_NONBLOCK);
    /* On TLS (wss) the thread also takes the HTTPS connection. */
    cwist_https_connection *tls = (cwist_https_connection *)aconn->https_conn;
    aconn->https_conn = NULL;
    req->https_conn = NULL;
    cwist_websocket *ws =
        tls ? cwist_ws_internal_upgrade_tls(req, tls, policy) : cwist_ws_internal_upgrade(req, fd, policy);
    /* From here the HTTP layer must not touch the fd: either the 101 went
     * out and the thread owns it, or the upgrade failed and it is closed. */
    req->async_conn = NULL;
    req->ws_async_handoff = true;
    req->upgraded = true;
    if (!ws) {
        pthread_mutex_lock(&g_ws_blocking_mu);
        if (g_ws_blocking_count > 0) g_ws_blocking_count--;
        pthread_mutex_unlock(&g_ws_blocking_mu);
        cwist_free(h);
        app_ws_blocking_close(NULL, tls, fd);
        return;
    }
    h->app = req->app;
    h->ws = ws;
    h->handler = route->ws_handler;
    h->handler_ex = route->ws_handler_ex;
    h->user_ctx = route->user_ctx;
    h->tls = tls;
    atomic_init(&h->fd, fd);
    pthread_mutex_init(&h->fd_mu, NULL);
    atomic_init(&h->done, false);
    h->next = NULL;
    if (cwist_full_gc_enabled()) {
        cwist_gc_scope_disown(h);
        cwist_gc_scope_disown(ws);
    }

    pthread_mutex_lock(&g_ws_blocking_mu);
    int rc = pthread_create(&h->tid, NULL, app_ws_blocking_main, h);
    if (rc != 0) {
        if (g_ws_blocking_count > 0) g_ws_blocking_count--;
        pthread_mutex_unlock(&g_ws_blocking_mu);
        /* No thread: close with 1011 (internal error) rather than block the
         * reactor in the handler. */
        static const uint8_t code[2] = {0x03, 0xF3};
        cwist_websocket_send(ws, CWIST_WS_FRAME_CLOSE, code, sizeof(code));
        app_ws_blocking_close(ws, tls, fd);
        pthread_mutex_destroy(&h->fd_mu);
        cwist_free(h);
        return;
    }
    h->next = g_ws_blocking_list;
    g_ws_blocking_list = h;
    if (!atomic_load(&g_cwist_running)) {
        pthread_mutex_lock(&h->fd_mu);
        int cur_fd = atomic_load_explicit(&h->fd, memory_order_acquire);
        if (cur_fd >= 0) shutdown(cur_fd, SHUT_RDWR);
        pthread_mutex_unlock(&h->fd_mu);
    }
    pthread_mutex_unlock(&g_ws_blocking_mu);
}
#endif

static void internal_route_handler(cwist_app *app, cwist_http_request *req,
                                   cwist_http_response *res);

void cwist_app_dispatch(cwist_app *app, cwist_http_request *req, cwist_http_response *res) {
    if (!app || !req || !res) return;
    req->app = app;
    req->db = app->db;
    internal_route_handler(app, req, res);
}

int cwist_app_dispatch_memory(cwist_app *app, const char *req_buf, size_t req_len, char **res_buf,
                              size_t *res_len) {
    if (!app || !req_buf || !res_buf || !res_len) return -1;
    *res_buf = NULL;
    *res_len = 0;

    cwist_http_request *req = cwist_http_parse_request_len(req_buf, req_len);
    if (!req) return -1;

    cwist_http_response *res = cwist_http_response_create();
    if (!res) {
        cwist_http_request_destroy(req);
        return -1;
    }
    cwist_app_dispatch(app, req, res);
    cwist_http_request_destroy(req);

    /* Producer streams finalize at dispatch return when the handler did not
     * end them explicitly (terminator only; no sink is attached here). */
    if (res->stream_mode && !res->stream_ended) cwist_http_response_stream_end(res);

    /* One-shot buffer exchange: Connection: close semantics. */
    res->keep_alive = false;
    int rc = cwist_http_response_serialize(res, res_buf, res_len);
    cwist_http_response_destroy(res);
    return rc;
}

/* --- WASM boundary streaming (issue #93 Phase 3) -------------------------- */

/* Cap on the body bytes preallocated from the declared Content-Length.
 * Feeds beyond this grow the buffer on demand so a bogus huge declaration
 * cannot force a huge allocation at begin() time. */
#define CWIST_STREAM_REQ_EAGER_MAX ((size_t)1 << 20)

struct cwist_stream_req {
    /* Head and body share one contiguous buffer: the head sits at
     * [0, head_len) and fed body bytes are appended after it, so each
     * chunk is copied exactly once into its final wire position. */
    char *wire;
    size_t head_len;
    size_t content_length; /* parsed from Content-Length; 0 when absent */
    size_t body_len;
    size_t wire_cap;
    bool complete; /* set by a successful cwist_stream_req_end() */
};

/* Scan the head block for Content-Length with the main HTTP/1 parser's rules
 * (RFC 9112 section 6.3): the value is digits only after trimming OWS, every
 * copy must carry the same value, and Transfer-Encoding is refused because
 * this API frames bodies by Content-Length alone; accepting both is the
 * classic request smuggling setup.
 * Returns the declared length, 0 when absent, -1 on malformed or ambiguous
 * framing. */
static long cwist_stream_parse_content_length(const char *head, size_t head_len) {
    const char *p = head;
    const char *end = head + head_len;
    bool first_line = true;
    bool seen = false;
    long value = 0;
    while (p < end) {
        const char *eol = memchr(p, '\n', (size_t)(end - p));
        const char *line_end = eol ? eol : end;
        const char *le = line_end;
        if (le > p && le[-1] == '\r') le--;
        if (first_line) {
            first_line = false;
        } else if (le > p) {
            const char *colon = memchr(p, ':', (size_t)(le - p));
            if (colon) {
                size_t name_len = (size_t)(colon - p);
                const char *v = colon + 1;
                const char *ve = le;
                while (v < ve && (*v == ' ' || *v == '\t')) v++;
                while (ve > v && (ve[-1] == ' ' || ve[-1] == '\t')) ve--;
                if (name_len == 17 && strncasecmp(p, "transfer-encoding", 17) == 0) return -1;
                if (name_len == 14 && strncasecmp(p, "content-length", 14) == 0) {
                    if (v == ve) return -1;
                    long n = 0;
                    for (const char *d = v; d < ve; d++) {
                        if (*d < '0' || *d > '9') return -1;
                        if (n > (LONG_MAX - 9) / 10) return -1;
                        n = n * 10 + (*d - '0');
                    }
                    if (seen && n != value) return -1;
                    seen = true;
                    value = n;
                }
            }
        }
        if (!eol) break;
        p = eol + 1;
    }
    return value;
}

cwist_stream_req_t *cwist_stream_req_begin(const char *head, size_t head_len) {
    if (!head || head_len == 0) return NULL;
    cwist_stream_req_t *r = cwist_alloc(sizeof(*r));
    if (!r) return NULL;
    if (cwist_full_gc_enabled()) cwist_gc_scope_disown(r);
    long cl = cwist_stream_parse_content_length(head, head_len);
    if (cl < 0) {
        cwist_free(r);
        return NULL;
    }
    r->head_len = head_len;
    r->content_length = (size_t)cl;
    r->body_len = 0;
    /* Eagerly reserve the declared body when it is modest; larger bodies
     * grow on feed so a bogus Content-Length cannot force a big allocation. */
    size_t eager = (size_t)cl < CWIST_STREAM_REQ_EAGER_MAX ? (size_t)cl : 0;
    r->wire_cap = head_len + eager;
    r->wire = cwist_alloc(r->wire_cap);
    if (!r->wire) {
        cwist_free(r);
        return NULL;
    }
    if (cwist_full_gc_enabled()) cwist_gc_scope_disown(r->wire);
    memcpy(r->wire, head, head_len);
    r->complete = false;
    return r;
}

int cwist_stream_req_feed(cwist_stream_req_t *r, const char *chunk, size_t len) {
    if (!r || (!chunk && len > 0)) return -1;
    if (len > r->content_length - r->body_len) return -1; /* overflow of declared length */
    if (len == 0) return 0;
    size_t used = r->head_len + r->body_len;
    if (len > r->wire_cap - used) {
        if (len > SIZE_MAX - used) return -1;
        size_t need = used + len;
        size_t ncap = r->wire_cap ? r->wire_cap : 4096;
        while (ncap < need) {
            if (ncap > SIZE_MAX / 2) {
                ncap = need;
                break;
            }
            ncap *= 2;
        }
        char *nb = cwist_alloc(ncap);
        if (!nb) return -1;
        if (cwist_full_gc_enabled()) cwist_gc_scope_disown(nb);
        memcpy(nb, r->wire, used);
        cwist_free(r->wire);
        r->wire = nb;
        r->wire_cap = ncap;
    }
    memcpy(r->wire + used, chunk, len);
    r->body_len += len;
    return 0;
}

int cwist_stream_req_end(cwist_stream_req_t *r) {
    if (!r) return -1;
    if (r->body_len != r->content_length) return -1;
    r->complete = true;
    return 0;
}

void cwist_stream_req_destroy(cwist_stream_req_t *r) {
    if (!r) return;
    cwist_free(r->wire);
    cwist_free(r);
}

int cwist_stream_req_dispatch(cwist_stream_req_t *r, cwist_app *app, cwist_stream_write_fn write_fn,
                              void *write_ctx) {
    if (!r) return -1;
    int rc;
    if (!app || !write_fn || !r->complete) {
        rc = -1;
    } else {
        rc =
            cwist_app_dispatch_stream(app, r->wire, r->head_len + r->body_len, write_fn, write_ctx);
    }
    cwist_stream_req_destroy(r);
    return rc;
}

int cwist_app_dispatch_stream(cwist_app *app, const char *req_buf, size_t req_len,
                              cwist_stream_write_fn write_fn, void *write_ctx) {
    if (!app || !req_buf || !write_fn) return -1;

    cwist_http_request *req = cwist_http_parse_request_len(req_buf, req_len);
    if (!req) return -1;

    cwist_http_response *res = cwist_http_response_create();
    if (!res) {
        cwist_http_request_destroy(req);
        return -1;
    }
    /* Attach the sink before dispatch: producer writes stream head-first
     * and chunk-by-chunk while the handler is still running. */
    res->stream_sink = write_fn;
    res->stream_sink_ctx = write_ctx;
    cwist_app_dispatch(app, req, res);
    cwist_http_request_destroy(req);
    res->keep_alive = false;

    if (res->stream_mode) {
        /* Finalize an un-ended stream (flushes the terminator through the
         * sink), then detach: everything already travelled to write_fn. */
        if (!res->stream_ended) cwist_http_response_stream_end(res);
        res->stream_sink = NULL;
        /* Read the flag before the destroy, which releases res. */
        bool stream_failed = res->stream_failed;
        cwist_http_response_destroy(res);
        return stream_failed ? -2 : 0;
    }
    res->stream_sink = NULL;

    if (res->use_file_stream) {
        /* File-stream bodies are not resident memory; the streaming boundary
         * handles the same in-memory shapes as dispatch_memory. */
        cwist_http_response_destroy(res);
        return -1;
    }

    char head_buf[CWIST_HTTP_MAX_HEADER_SIZE];
    size_t head_len = cwist_http_serialize_headers(res, head_buf, sizeof(head_buf));
    if (head_len == 0 || head_len >= sizeof(head_buf)) {
        cwist_http_response_destroy(res);
        return -1;
    }
    if (write_fn(write_ctx, head_buf, head_len) != 0) {
        cwist_http_response_destroy(res);
        return -2;
    }

    const void *body_ptr = NULL;
    size_t body_len = 0;
    if (res->is_ptr_body) {
        body_ptr = res->ptr_body;
        body_len = res->ptr_body_len;
    } else if (res->body && res->body->data) {
        body_ptr = res->body->data;
        body_len = res->body->size;
    }
    int rc = 0;
    size_t off = 0;
    while (off < body_len) {
        size_t n = body_len - off;
        if (n > CWIST_STREAM_CHUNK) n = CWIST_STREAM_CHUNK;
        if (write_fn(write_ctx, (const char *)body_ptr + off, n) != 0) {
            rc = -2;
            break;
        }
        off += n;
    }
    cwist_http_response_destroy(res);
    return rc;
}

// Internal Router Logic
/**
 * @brief Serve a content-hashed in-memory asset resolved by cwist_assets_match().
 */
static void cwist_asset_handler(cwist_http_request *req, cwist_http_response *res) {
    mw_executor_ctx *ctx = (mw_executor_ctx *)req->private_data;
    cwist_assets_respond(req, res, ctx ? (const cwist_asset_match *)ctx->handler_data : NULL);
}

/* Final handler for cwist_app_*_ex() routes: execute_route() passes the route
 * entry as handler_data, which the middleware executor keeps reachable. */
static void cwist_route_ex_handler(cwist_http_request *req, cwist_http_response *res) {
    mw_executor_ctx *ctx = (mw_executor_ctx *)req->private_data;
    cwist_route_entry *route = ctx ? (cwist_route_entry *)ctx->handler_data : NULL;
    if (route && route->handler_ex) route->handler_ex(route->user_ctx, req, res);
}

/* RFC 9110 section 8.3: content SHOULD come with Content-Type, and without
 * one a recipient MAY assume application/octet-stream. Label a route
 * response the application left untyped with that type, so recipients are
 * told what they could otherwise only guess. Only buffered content of a
 * known, non-zero length counts: a HEAD answer keeps the GET body until it
 * is written, so both carry the same fields (section 9.3.2); 1xx, 204, 205
 * and 304 carry no content; streamed and deferred responses are left alone
 * (their head may already be out). Proxied responses do not pass through
 * here, so an upstream's missing Content-Type is forwarded as it is. */
static void app_default_content_type(cwist_http_response *res) {
    if (!res || cwist_async_res_deferred(res) || res->stream_mode ||
        CWIST_HTTP_STATUS_FORBIDS_BODY(res->status_code))
        return;
    size_t len = res->use_file_stream ? res->file_stream_len
                 : res->is_ptr_body   ? res->ptr_body_len
                 : res->body          ? res->body->size
                                      : 0;
    if (len == 0 || cwist_http_header_get(res->headers, "Content-Type")) return;
    (void)cwist_http_response_header_add_borrowed(res, "Content-Type", "application/octet-stream");
}

static void execute_route(cwist_app *app, cwist_http_request *req, cwist_http_response *res,
                          cwist_route_entry *route) {
    if (route->handler_ex) {
        execute_chain(app, req, res, cwist_route_ex_handler, route);
    } else {
        execute_chain(app, req, res, route->handler, NULL);
    }
    app_default_content_type(res);
}

static cwist_app_fallback_match_fn g_app_fallback_match;
static cwist_handler_func g_app_fallback_handler;

void cwist_app_internal_set_fallback(cwist_app_fallback_match_fn match,
                                     cwist_handler_func handler) {
    __atomic_store_n(&g_app_fallback_handler, handler, __ATOMIC_RELEASE);
    __atomic_store_n(&g_app_fallback_match, match, __ATOMIC_RELEASE);
}

/**
 * @brief Whether a GET for this request's path would be served from static
 *        storage (in-memory assets or a static directory mapping).
 *
 * Used to answer other methods on such paths with 405 and an Allow header
 * instead of 404 (RFC 9110 section 15.5.6).
 */
static bool app_path_served_as_file(cwist_app *app, cwist_http_request *req) {
    if (req->method == CWIST_HTTP_GET || req->method == CWIST_HTTP_HEAD) return false;
    cwist_http_method_t method = req->method;
    req->method = CWIST_HTTP_GET;
    cwist_asset_match asset_match = {0};
    bool served = cwist_assets_match(app, req, &asset_match);
    if (!served) {
        cwist_static_request_info static_info = {0};
        served = cwist_prepare_static(app, req, &static_info);
    }
    req->method = method;
    return served;
}

/** @brief Methods every CWIST server dispatches, advertised for OPTIONS *. */
static const char app_server_allow[] = "GET, HEAD, POST, PUT, DELETE, PATCH, OPTIONS";

#ifdef CWIST_WS
/* Upgrade policy for @p route: its own Origin list, else none, which the
 * WebSocket layer resolves to CWIST_WS_ALLOWED_ORIGINS or the same-origin
 * default; and its deflate switch. */
static void app_ws_policy_for(const cwist_route_entry *route, cwist_ws_upgrade_policy *out) {
    memset(out, 0, sizeof(*out));
    const cwist_ws_route_policy *p = route->ws_policy;
    if (p && p->has_origins) {
        out->allowed_origins = (const char *const *)p->origins;
        out->origin_count = p->origin_count;
    }
    out->no_deflate = p && p->no_deflate;
}

/* Upgrade one request on a WebSocket route. Runs as the final handler of
 * the middleware chain, so middleware sees (and can reject) the upgrade
 * request like any other request on the route (#1573). */
#if defined(CWIST_PLATFORM_HOSTED)
static void app_ws_call(const cwist_route_entry *route, cwist_websocket *ws) {
    if (route->ws_handler_ex)
        route->ws_handler_ex(route->user_ctx, ws);
    else
        route->ws_handler(ws);
}
#endif

#if defined(CWIST_PLATFORM_HOSTED)
/* True when the comma-separated Sec-WebSocket-Protocol value @p offered
 * lists @p protocol (RFC 6455 section 4.1: tokens, compared exactly). */
static bool app_ws_subprotocol_offered(const char *offered, const char *protocol) {
    size_t want = strlen(protocol);
    const char *p = offered;
    while (p && *p) {
        while (*p == ' ' || *p == '\t' || *p == ',') p++;
        const char *start = p;
        while (*p && *p != ',') p++;
        const char *end = p;
        while (end > start && (end[-1] == ' ' || end[-1] == '\t')) end--;
        if ((size_t)(end - start) == want && memcmp(start, protocol, want) == 0) return true;
    }
    return false;
}

/* Build the 101 for an async route. A route with a subprotocol refuses a
 * client that did not offer it (400) and names it in the 101. */
static bool app_ws_async_upgrade_response(cwist_http_request *req, cwist_http_response *res,
                                          const cwist_route_entry *route,
                                          const cwist_ws_upgrade_policy *policy) {
    const char *proto = route->ws_async_subprotocol;
    if (proto && !app_ws_subprotocol_offered(
                     cwist_http_header_get(req->headers, "Sec-WebSocket-Protocol"), proto)) {
        char body[128];
        snprintf(body, sizeof(body), "%s subprotocol required", proto);
        res->status_code = CWIST_HTTP_BAD_REQUEST;
        cwist_sstring_assign(res->body, body);
        return false;
    }
    if (!cwist_ws_internal_upgrade_response_parked(req, res, policy)) {
        if (res->status_code != CWIST_HTTP_FORBIDDEN &&
            res->status_code != CWIST_HTTP_UPGRADE_REQUIRED) {
            res->status_code = CWIST_HTTP_BAD_REQUEST;
            cwist_sstring_assign(res->body, "WebSocket Upgrade Failed");
        }
        return false;
    }
    if (!proto) return true;
    cwist_error_t err = cwist_http_header_add(&res->headers, "Sec-WebSocket-Protocol", proto);
    bool added = cwist_error_is_ok(&err);
    cwist_error_dispose(&err);
    if (!added) {
        /* Not a 101 any more: drop the parked deflate decision (#1507). */
        cwist_ws_internal_forget_upgrade(req->client_fd);
        res->status_code = CWIST_HTTP_INTERNAL_ERROR;
        cwist_sstring_assign(res->status_text, "Internal Server Error");
    }
    return added;
}
#endif

#if defined(CWIST_PLATFORM_HOSTED)
static _Thread_local bool g_app_ws_send_deferred = false;
#endif

static void app_ws_dispatch(cwist_http_request *req, cwist_http_response *res,
                            cwist_route_entry *route) {
    cwist_ws_upgrade_policy policy;
    app_ws_policy_for(route, &policy);
#if !defined(CWIST_PLATFORM_HOSTED)
    (void)policy;
#else
    g_app_ws_send_deferred = false;
#endif
    if (route->ws_async_on_message && req->async_conn) {
#if defined(CWIST_PLATFORM_HOSTED)
        /* C1M path (issue #181): the route handler runs on the reactor
         * thread, so invoking a blocking ws_handler here would park the
         * whole worker in recv().  Complete the upgrade, send the 101
         * through the coalesced writer, then hand the fd to the
         * reactor-driven callback-shaped WebSocket path. */
        cwist_http_async_conn_t *aconn = (cwist_http_async_conn_t *)req->async_conn;
        /* Avoid deferring a 101 behind prior buffered responses (#1994):
         * once cwist_http_send_response_coalesced() parks with keep_alive=false
         * the upgrade would be dropped and the socket closed after emitting 101.
         * Try a non-blocking drain on cleartext; on TLS or remaining backlog
         * return 503 instead so the client keeps its prior responses and can retry. */
        if (aconn->olen > CWIST_HTTP_COALESCE_MAX - CWIST_HTTP_MAX_HEADER_SIZE) {
            bool fatal_err = false;
            if (!aconn->https_conn) {
                int sflags = 0;
#if defined(MSG_NOSIGNAL)
                sflags |= MSG_NOSIGNAL;
#endif
#if defined(MSG_DONTWAIT)
                sflags |= MSG_DONTWAIT;
#endif
                size_t off = 0;
                while (off < aconn->olen) {
                    ssize_t n = send(req->client_fd, aconn->obuf + off, aconn->olen - off, sflags);
                    if (n > 0) {
                        off += (size_t)n;
                        continue;
                    }
                    if (n < 0 && errno == EINTR) continue;
                    if (n == 0 || (errno != EAGAIN && errno != EWOULDBLOCK)) fatal_err = true;
                    break;
                }
                if (off > 0) {
                    size_t left = aconn->olen - off;
                    if (left > 0) memmove(aconn->obuf, aconn->obuf + off, left);
                    aconn->olen = left;
                }
            }
            if (aconn->olen > 0) {
                res->status_code = CWIST_HTTP_SERVICE_UNAVAILABLE;
                cwist_sstring_assign(res->status_text, "Service Unavailable");
                cwist_sstring_assign(res->body, "Service Unavailable");
                res->keep_alive = !fatal_err;
                return;
            }
        }
        if (app_ws_async_upgrade_response(req, res, route, &policy)) {
            /* res->keep_alive = false ensures a deferred parked write does not
             * re-arm as HTTP/1.1 after 101, while keep_alive = true keeps
             * CWIST_ASYNC_SEND_KEEPALIVE distinct from errors on the common
             * coalesced path. */
            res->keep_alive = false;
            cwist_async_send_status_t send_st =
                cwist_http_send_response_coalesced(req->client_fd, res, aconn, true, false);
            if (send_st != CWIST_ASYNC_SEND_KEEPALIVE ||
                cwist_http_coalesce_flush_blocking(req->client_fd, aconn) != 0) {
                cwist_ws_internal_forget_upgrade(req->client_fd);
                if (send_st == CWIST_ASYNC_SEND_DEFERRED) {
                    g_app_ws_send_deferred = true;
                } else {
                    cwist_https_connection *tls = (cwist_https_connection *)aconn->https_conn;
                    aconn->https_conn = NULL;
                    req->https_conn = NULL;
                    app_ws_blocking_close(NULL, tls, req->client_fd);
                }
                req->async_conn = NULL;
                req->ws_async_handoff = true;
                req->upgraded = true;
                return;
            }
            req->upgraded = true;
            /* On TLS (wss) the WebSocket takes the HTTPS connection too:
             * its frames are read and written through the same SSL. */
            void *tls = aconn->https_conn;
            aconn->https_conn = NULL;
            req->https_conn = NULL;
            cwist_websocket_async *attached =
                tls ? cwist_websocket_async_attach_tls(
                          req->client_fd, tls, cwist_ws_internal_async_tls_ops(), aconn->reactor,
                          route->ws_async_on_message, route->ws_async_on_open,
                          route->ws_async_on_close, route->ws_async_user_data,
                          (const uint8_t *)aconn->rbuf, aconn->len,
                          route->ws_async_max_message_bytes, req)
                    : cwist_websocket_async_attach_full(
                          req->client_fd, aconn->reactor, route->ws_async_on_message,
                          route->ws_async_on_open, route->ws_async_on_close,
                          route->ws_async_user_data, (const uint8_t *)aconn->rbuf,
                          aconn->len, route->ws_async_max_message_bytes, req);
            if (attached) {
                /* Bytes already read past the upgrade request were
                 * copied into the WS stash by attach.  The HTTP layer
                 * releases the connection shell (without closing the fd)
                 * when the C1M loop reports CWIST_ASYNC_DETACH on
                 * req->ws_async_handoff; the WS async state owns the fd
                 * from here on. */
                req->async_conn = NULL;
                req->ws_async_handoff = true;
            } else {
                /* 101 already sent and attach closed the fd; detach so
                 * the HTTP layer only releases the connection shell. */
                req->async_conn = NULL;
                req->ws_async_handoff = true;
            }
        }
#endif
    } else if (route->ws_handler || route->ws_handler_ex) {
#if !defined(CWIST_PLATFORM_HOSTED)
        /* WebSocket upgrades need a live socket; in-memory dispatch has none. */
        res->status_code = CWIST_HTTP_BAD_REQUEST;
        cwist_sstring_assign(res->body, "WebSocket Upgrade Failed");
#else
        if (req->client_fd >= 0) {
            /* Validate first: cwist_websocket_upgrade() writes its own
             * 426/403 rejection, and the app would then send a second
             * response to the same request (RFC 9112 section 9.3). */
            cwist_http_response *check = cwist_http_response_create();
            bool valid = check && cwist_ws_internal_upgrade_response_parked(req, check, &policy);
            if (valid && req->async_conn) {
                /* C1M: the route handler runs on the reactor thread with
                 * a non-blocking fd, so the blocking handler would see
                 * EAGAIN at once and end the connection. Run it on its
                 * own thread instead. */
                app_ws_blocking_handoff(req, res, route, &policy);
                cwist_http_response_destroy(check);
                return;
            }
            if (valid && req->https_conn) {
                /* Classic HTTPS (wss): upgrade and run the handler over
                 * TLS on this pool thread. The connection ends with the
                 * handler; ws_async_handoff stops the HTTPS loop from
                 * sending a response after it. */
                cwist_websocket *tws =
                    cwist_ws_internal_upgrade_tls(req, req->https_conn, &policy);
                if (tws) {
                    app_ws_call(route, tws);
                    cwist_websocket_destroy(tws);
                }
                req->ws_async_handoff = true;
                cwist_http_response_destroy(check);
                return;
            }
            cwist_websocket *ws =
                valid ? cwist_ws_internal_upgrade(req, req->client_fd, &policy) : NULL;
            if (ws) {
                /* Re-expose the socket while the blocking WS handler owns this
                 * thread so multiport graceful shutdown can wake recv() via
                 * shutdown(fd, SHUT_RDWR) before joining the thread. */
                if (app_tracked_fd_attach(g_app_tls_tracked_fd, g_app_tls_tracked_fd_mu,
                                          req->client_fd)) {
                    app_ws_call(route, ws);
                    app_tracked_fd_detach(g_app_tls_tracked_fd, g_app_tls_tracked_fd_mu);
                }
                cwist_websocket_destroy(ws);
                /* The HTTP layer closes the fd: send FIN and drain first
                 * so that close does not reset the connection. */
                cwist_ws_internal_finish_fd(req->client_fd);
            } else if (check && !valid &&
                       (check->status_code == CWIST_HTTP_UPGRADE_REQUIRED ||
                        check->status_code == CWIST_HTTP_FORBIDDEN)) {
                res->status_code = check->status_code;
                cwist_sstring_assign_len(res->body, check->body->data, check->body->size);
                static const char *const copied[] = {"Sec-WebSocket-Version", "Upgrade",
                                                     "Connection"};
                for (size_t i = 0; i < sizeof(copied) / sizeof(copied[0]); i++) {
                    const char *v = cwist_http_header_get(check->headers, copied[i]);
                    if (v) cwist_http_header_add(&res->headers, copied[i], v);
                }
            } else if (!req->upgraded) {
                res->status_code = CWIST_HTTP_BAD_REQUEST;
                cwist_sstring_assign(res->body, "WebSocket Upgrade Failed");
            }
            if (check) cwist_http_response_destroy(check);
        }
#endif
    } else if (route->ws_async_on_message) {
        /* Callback-shaped WS routes are C1M-only; classic mode keeps the
         * blocking cwist_websocket_receive() API via cwist_app_ws(). */
        res->status_code = CWIST_HTTP_NOT_IMPLEMENTED;
        cwist_sstring_assign(res->status_text, "Not Implemented");
        cwist_sstring_assign(res->body, "WebSocket async handler requires C1M mode");
    }
}

static void app_ws_route_final(cwist_http_request *req, cwist_http_response *res) {
    mw_executor_ctx *ctx = (mw_executor_ctx *)req->private_data;
    cwist_route_entry *route = ctx ? (cwist_route_entry *)ctx->handler_data : NULL;
    if (route && res) app_ws_dispatch(req, res, route);
}
#endif

/* Final handler for requests no route, asset or static file serves (#1673):
 * the 400/404/405 answers run inside the middleware chain, so access logs,
 * request IDs, metrics, rate limits and CORS preflights (#1667) see them. */
typedef struct {
    cwist_app *app;
    cwist_http_status_t status;
    const char *allow; /* Allow header for 405, or NULL */
} app_unrouted_t;

static void app_unrouted_final(cwist_http_request *req, cwist_http_response *res) {
    mw_executor_ctx *ctx = (mw_executor_ctx *)req->private_data;
    const app_unrouted_t *u = ctx ? (const app_unrouted_t *)ctx->handler_data : NULL;
    if (!u || !res) return;
    res->status_code = u->status;
    if (u->status == CWIST_HTTP_BAD_REQUEST) res->keep_alive = false;
    if (u->allow) cwist_http_header_add(&res->headers, "Allow", u->allow);
    if (cwist_app_run_error_handler(u->app, req, res, u->status)) return;
    switch (u->status) {
        case CWIST_HTTP_BAD_REQUEST:
            cwist_http_response_set_body_ptr(res, "400 Bad Request", sizeof("400 Bad Request") - 1);
            break;
        case CWIST_HTTP_METHOD_NOT_ALLOWED:
            cwist_http_response_header_add_borrowed(res, "Content-Type", "text/plain");
            cwist_http_response_set_body_ptr(res, "405 Method Not Allowed",
                                             sizeof("405 Method Not Allowed") - 1);
            break;
        case CWIST_HTTP_NOT_FOUND:
            cwist_http_response_header_add_borrowed(res, "Content-Type", "text/plain");
            cwist_http_response_set_body_ptr(res, "404 Not Found", 13);
            break;
        default:
            cwist_http_response_set_body_ptr(res, "500 Internal Server Error",
                                             sizeof("500 Internal Server Error") - 1);
            break;
    }
}

static void internal_route_handler(cwist_app *app, cwist_http_request *req,
                                   cwist_http_response *res) {
    if (!req || !app || !app->router) return;

    req->endpoint_opts = CWIST_ENDPOINT_DEFAULT;
    if (res) {
        res->endpoint_opts = req->endpoint_opts;
        res->keep_alive = req->keep_alive;
        if (req->version && req->version->data)
            cwist_sstring_borrow(res->version, req->version->data, req->version->size);
        if (req->method == CWIST_HTTP_UNKNOWN) {
            res->status_code = CWIST_HTTP_NOT_IMPLEMENTED;
            /* RFC 9110 section 8.3: content SHOULD come with Content-Type. */
            cwist_http_response_header_add_borrowed(res, "Content-Type", "text/plain");
            cwist_sstring_assign(res->body, "Method Not Implemented");
            return;
        }
    }

    /* Route, run middleware and serve files on one canonical path (#1553):
     * "//x", "/./x", "/y/../x" and "/%78" all become "/x" here, so an exact
     * route's middleware cannot be skipped by respelling the target. */
    int norm = cwist_http_request_path_normalize(req->path);
    if (norm != 0) {
        cwist_http_status_t status =
            norm == -1 ? CWIST_HTTP_BAD_REQUEST : CWIST_HTTP_INTERNAL_ERROR;
        if (!res) return;
        res->keep_alive = false;
        if (status == CWIST_HTTP_BAD_REQUEST) {
            app_unrouted_t unrouted = {app, status, NULL};
            execute_chain(app, req, res, app_unrouted_final, &unrouted);
            res->keep_alive = false;
            return;
        }
        res->status_code = status;
        if (!cwist_app_run_error_handler(app, req, res, status))
            cwist_http_response_set_body_ptr(res, "500 Internal Server Error",
                                             sizeof("500 Internal Server Error") - 1);
        return;
    }

    const char *path = (req->path && req->path->data) ? req->path->data : "/";
    cwist_route_entry *found_route = cwist_route_table_lookup(app->router, req->method, path);
    if (!found_route) {
        found_route = cwist_route_table_match_params(app->router, req, req->method);
    }
    if (!found_route && req->method == CWIST_HTTP_HEAD) {
        found_route = cwist_route_table_lookup(app->router, CWIST_HTTP_GET, path);
        if (!found_route) {
            found_route = cwist_route_table_match_params(app->router, req, CWIST_HTTP_GET);
        }
    }

    if (found_route) {
        req->endpoint_opts = found_route->opts ? found_route->opts : CWIST_ENDPOINT_DEFAULT;
        if (res) res->endpoint_opts = req->endpoint_opts;
#ifdef CWIST_WS
        if (found_route->ws_handler || found_route->ws_handler_ex ||
            found_route->ws_async_on_message) {
            /* Middleware runs on the upgrade request too (#1573). */
            execute_chain(app, req, res, app_ws_route_final, found_route);
        } else {
            execute_route(app, req, res, found_route);
        }
#else
        /* WebSocket compiled out (CWIST_WS=0): ws routes can never register,
         * so every matched route is a plain HTTP route. */
        execute_route(app, req, res, found_route);
#endif
        return;
    }

    cwist_app_fallback_match_fn fb_match = __atomic_load_n(&g_app_fallback_match, __ATOMIC_ACQUIRE);
    if (fb_match && fb_match(app, req)) {
        cwist_handler_func fb = __atomic_load_n(&g_app_fallback_handler, __ATOMIC_ACQUIRE);
        if (fb) {
            execute_chain(app, req, res, fb, NULL);
            return;
        }
    }

    /* RFC 9110 section 9.3.7: OPTIONS with the asterisk-form target asks
     * about the server as a whole (a route registered for "*" wins above). */
    if (req->method == CWIST_HTTP_OPTIONS && strcmp(path, "*") == 0) {
        res->status_code = CWIST_HTTP_NO_CONTENT;
        cwist_http_header_add(&res->headers, "Allow", app_server_allow);
        cwist_sstring_assign(res->body, "");
        return;
    }

    /* In-memory assets need no filesystem, so unlike static directories they
     * are served on WASM hosts too. */
    cwist_asset_match asset_match = {0};
    if (cwist_assets_match(app, req, &asset_match)) {
        req->endpoint_opts = CWIST_ENDPOINT_FILE;
        if (res) res->endpoint_opts = req->endpoint_opts;
        execute_chain(app, req, res, cwist_asset_handler, &asset_match);
        return;
    }

    cwist_static_request_info static_info = {0};
    if (cwist_prepare_static(app, req, &static_info)) {
#if defined(CWIST_PLATFORM_HOSTED)
        req->endpoint_opts = CWIST_ENDPOINT_FILE;
        if (res) res->endpoint_opts = req->endpoint_opts;
        execute_chain(app, req, res, cwist_static_handler, &static_info);
        return;
#else
        /* Unreachable: cwist_prepare_static() always declines on WASM hosts,
         * and the filesystem-backed handler is not compiled in. Guarded so
         * the native-only handler reference stays out of the WASM link. */
        return;
#endif
    }

    bool allowed[CWIST_HTTP_UNKNOWN] = {0};
    for (int method = 0; method < CWIST_HTTP_UNKNOWN; method++) {
        allowed[method] =
            cwist_route_table_path_allows(app->router, path, (cwist_http_method_t)method);
    }
    if (!allowed[CWIST_HTTP_GET] && app_path_served_as_file(app, req))
        allowed[CWIST_HTTP_GET] = true;
    if (allowed[CWIST_HTTP_GET]) allowed[CWIST_HTTP_HEAD] = true;
    char allow[128] = {0};
    size_t allow_len = 0;
    for (int method = 0; method < CWIST_HTTP_UNKNOWN; method++) {
        if (!allowed[method]) continue;
        const char *name = cwist_http_method_to_string((cwist_http_method_t)method);
        size_t name_len = strlen(name);
        if (allow_len + name_len + 2 >= sizeof(allow)) {
            allow_len = 0;
            break;
        }
        if (allow_len) {
            memcpy(allow + allow_len, ", ", 2);
            allow_len += 2;
        }
        memcpy(allow + allow_len, name, name_len);
        allow_len += name_len;
        allow[allow_len] = '\0';
    }
    app_unrouted_t unrouted = {app, allow_len ? CWIST_HTTP_METHOD_NOT_ALLOWED : CWIST_HTTP_NOT_FOUND,
                               allow_len ? allow : NULL};
    execute_chain(app, req, res, app_unrouted_final, &unrouted);
}

/* Live socket sink for producer streams on HTTP/1 (#1590): each
 * cwist_http_response_stream_write() goes to the client as it is made
 * instead of collecting the whole body in stream_buf until the handler
 * returns. The first call carries the head. Over TLS the bytes go through
 * the connection's SSL object. */
typedef struct {
    int fd;
    cwist_http_async_conn_t *aconn; /* C1M connection, or NULL (classic) */
    void *tls;                      /* cwist_https_connection, or NULL */
    bool head_only;                 /* HEAD: write the head, drop the body */
    bool head_written;
} app_stream_sink_t;

static int app_stream_sink_write(void *ctx, const char *data, size_t len) {
    app_stream_sink_t *sink = (app_stream_sink_t *)ctx;
    bool is_head = !sink->head_written;
    sink->head_written = true;
    if (!is_head && sink->head_only) return 0;
    /* Responses coalesced for earlier pipelined requests go out first. */
    if (sink->aconn && sink->aconn->olen > 0 &&
        cwist_http_coalesce_flush_blocking(sink->fd, sink->aconn) != 0)
        return -1;
#ifndef CWIST_PLATFORM_NO_PROC
    if (sink->tls)
        return cwist_https_write_raw((cwist_https_connection *)sink->tls, data, len) == 0 ? 0 : -1;
#endif
    return cwist_http_write_raw(sink->fd, data, len) == 0 ? 0 : -1;
}

/* Finish a producer stream that went out through @p sink while the handler
 * ran: write the terminator (or the head when nothing was written) and
 * detach the sink. Returns true when the response was streamed, so the
 * caller must not send it again; *keep_out says whether the connection may
 * carry another request. */
static bool app_stream_sink_finish(cwist_http_request *req, cwist_http_response *res,
                                   bool *keep_out) {
    if (res->stream_sink != app_stream_sink_write) return false;
    bool streamed = res->stream_mode && !req->upgraded;
    if (streamed && !res->stream_ended) (void)cwist_http_response_stream_end(res);
    res->stream_sink = NULL;
    res->stream_sink_ctx = NULL;
    if (!streamed) return false;
    *keep_out = req->keep_alive && res->keep_alive && !res->stream_failed && res->stream_ended &&
                atomic_load(&g_cwist_running);
    return true;
}

#if !defined(__EMSCRIPTEN__) && !defined(CWIST_PLATFORM_NO_SOCKETS)
/* Everything below up to the multiport section is socket serving machinery:
 * TLS/plain connection handlers, h2/h3 bridges, async flush paths. */
static void static_http2_route_bridge(void *user_ctx, cwist_http_request *req,
                                      cwist_http_response *res) {
    cwist_app *app = (cwist_app *)user_ctx;
    if (!app || !req || !res) return;
    req->app = app;
    req->db = app->db;
    internal_route_handler(app, req, res);
}

#ifdef CWIST_HTTP3
static void static_http3_route_bridge(void *user_ctx, cwist_http_request *req,
                                      cwist_http_response *res) {
    cwist_app *app = (cwist_app *)user_ctx;
    if (!app || !req || !res) return;
    req->app = app;
    req->db = app->db;
    internal_route_handler(app, req, res);
    /* A defer was routed to the engine's completion queue by
     * cwist_async_defer() (http3.c brackets this call); acknowledge it so the
     * completion may take req/res. http3.c detaches them from the stream. */
    cwist_async *deferred = cwist_async_dispatch_take(res);
    if (deferred) cwist_async_dispatch_ack(deferred);
}
#endif

#ifndef CWIST_PLATFORM_NO_PROC
/* TLS connection handlers: BoringSSL is not linked on WASI, and the only
 * call sites (cwist_app_listen's SSL branch, multiport) are compiled out
 * there. */
static void static_ssl_handler(cwist_https_connection *conn, void *ctx) {
    cwist_app *app = (cwist_app *)ctx;
    if (!app || !conn) return;

    if (cwist_https_connection_uses_http2(conn)) {
        static_ssl_http2_handler(conn, ctx);
        return;
    }

    static_ssl_http1_handler(conn, ctx);
}

/* Optional hook for applications that need to take ownership of a
 * TLS-upgraded connection (e.g. reverse-session hijacking). The no-op
 * default lives in src/net/http/https_upgrade_hook.c and is overridden by
 * any strong definition from the embedding application at static link
 * time. Return true to detach the fd/ssl from cwist so they are not closed
 * after the response is sent. */
bool cwist_https_upgrade_handler(cwist_https_connection *conn, cwist_http_request *req,
                                 cwist_http_response *res);

static void static_ssl_http1_handler(cwist_https_connection *conn, void *ctx) {
    cwist_app *app = (cwist_app *)ctx;
    if (cwist_https_reactor_handoff(conn, cwist_app_http_handler_async, app)) return;

    /* HTTP/1.1 keep-alive loop: previously every request paid a full TCP
     * accept + TLS handshake + teardown because the connection closed after
     * a single response. cwist_https_receive_request bounds each header read
     * with CWIST_HTTP_HEADERS_TIMEOUT_MS, so idle keep-alive connections are
     * reaped automatically. */
    while (true) {
        /* Nothing to read: hand the connection to the park set instead of
         * holding this pool thread in the header read's poll(). */
        if (cwist_https_conn_idle(conn) &&
            cwist_https_park(conn, cwist_https_idle_timeout_ms(), CWIST_HTTPS_PARK_HTTP1))
            return;
        cwist_http_request *req = cwist_https_receive_request(conn);
        if (!req) return;
        req->app = app;
        req->db = app->db;
        req->https_conn = conn;

        cwist_http_response *res = cwist_http_response_create_in_arena(req->arena);
        if (!res) {
            cwist_http_request_destroy(req);
            return;
        }
        app_stream_sink_t stream_sink = {.fd = conn->fd,
                                         .tls = conn,
                                         .head_only = req->method == CWIST_HTTP_HEAD};
        res->stream_sink = app_stream_sink_write;
        res->stream_sink_ctx = &stream_sink;
        internal_route_handler(app, req, res);

        /* Deferred-response handoff: ownership of req/res and conn moved to cwist_async */
        cwist_async *deferred = cwist_async_dispatch_take(res);
        if (deferred) {
            /* The sink context lives on this stack frame. */
            res->stream_sink = NULL;
            res->stream_sink_ctx = NULL;
            cwist_async_dispatch_ack(deferred);
            return;
        }

        bool stream_keep = false;
        if (app_stream_sink_finish(req, res, &stream_keep)) {
            cwist_http_response_destroy(res);
            cwist_http_request_destroy(req);
            if (!stream_keep) return;
            continue;
        }

        /* A WebSocket ran on this connection (wss): it is finished, and no
         * HTTP response follows. */
        if (req->ws_async_handoff) {
            cwist_http_response_destroy(res);
            cwist_http_request_destroy(req);
            return;
        }

        bool keep_alive = req->keep_alive && res->keep_alive;
        res->keep_alive = keep_alive;
        bool upgraded = req->upgraded;

        /* During shutdown, answer in flight but mark the connection as
         * closing so the client does not race another request onto it. */
        if (!atomic_load(&g_cwist_running)) {
            res->keep_alive = false;
            keep_alive = false;
        }

        if (req->method == CWIST_HTTP_HEAD) {
            cwist_https_send_response_head(conn, res);
        } else {
            cwist_https_send_response(conn, res);
        }

        bool detached = false;
        if (upgraded) {
            detached = cwist_https_upgrade_handler(conn, req, res);
            if (detached) {
                conn->ssl = NULL;
                conn->fd = -1;
            }
        }

        cwist_http_response_destroy(res);
        cwist_http_request_destroy(req);

        if (!keep_alive || upgraded) return;
    }
}

static void static_ssl_http2_handler(cwist_https_connection *conn, void *ctx) {
    cwist_app *app = (cwist_app *)ctx;
    if (!cwist_https_connection_uses_http2(conn)) {
        static_ssl_http1_handler(conn, ctx);
        return;
    }

    cwist_error_t err = cwist_http2_serve_connection_ex(conn, app, static_http2_route_bridge,
                                                        cwist_grpc_http2_hooks());
    if (err.errtype == CWIST_ERR_JSON && err.error.err_json) {
        cJSON_Delete(err.error.err_json);
    }
}
#endif /* __wasi__ (TLS handlers need BoringSSL) */

/**
 * @brief Map a request parse failure to the RFC 9110/9112 error status the
 * client must see before close; 0 means close quietly (EOF/OOM).
 */
static int app_parse_error_status(cwist_http_parse_error_t perr) {
    switch (perr) {
        case CWIST_HTTP_PARSE_MALFORMED: return 400;
        case CWIST_HTTP_PARSE_BODY_TOO_LARGE: return 413;
        case CWIST_HTTP_PARSE_EXPECT_FAILED: return 417;
        case CWIST_HTTP_PARSE_HEADER_OVERFLOW: return 431;
        case CWIST_HTTP_PARSE_URI_TOO_LONG: return 414;
        case CWIST_HTTP_PARSE_TE_UNSUPPORTED: return 501;
        case CWIST_HTTP_PARSE_VERSION_UNSUPPORTED: return 505;
        case CWIST_HTTP_PARSE_METHOD_NOT_IMPLEMENTED: return 501;
        default: return 0;
    }
}

static void app_maybe_send_parse_error(int client_fd, cwist_http_parse_error_t perr) {
    int status = app_parse_error_status(perr);
    if (status > 0) {
        cwist_http_send_error_response(client_fd, status, NULL);
    }
}

/* Async variant: the error goes through the coalescing stash so it cannot
 * overtake responses buffered earlier in the same batch turn. */
static void app_maybe_send_parse_error_async(cwist_http_async_conn_t *conn,
                                             cwist_http_parse_error_t perr) {
    int status = app_parse_error_status(perr);
    if (status > 0) {
        (void)cwist_http_coalesce_error_response(conn, status);
    }
}

/* Flush the coalescing stash at a batch-turn exit.  A parked remainder owns
 * fd/conn from here (it re-arms or closes after draining), so the caller
 * must leave both untouched. */
static cwist_async_action_t app_async_flush_exit(int client_fd, cwist_http_async_conn_t *conn,
                                                 cwist_async_action_t action, bool keep_alive) {
    static _Atomic long dbg_parked;
    int d = cwist_async_debug_enabled();
    cwist_coalesce_flush_status_t fs = cwist_http_coalesce_flush(client_fd, conn, keep_alive);
    if (fs == CWIST_COALESCE_FLUSH_PARKED) {
        if (d) {
            long n = atomic_fetch_add(&dbg_parked, 1) + 1;
            if (n <= 5 || n % 10000 == 0)
                fprintf(stderr, "[async] flush-parked fd=%d total=%ld\n", client_fd, n);
        }
        return CWIST_ASYNC_DEFER;
    }
    if (fs == CWIST_COALESCE_FLUSH_ERROR) return CWIST_ASYNC_CLOSE;
    return action;
}

#ifndef CWIST_PLATFORM_NO_SOCKETS
/* --- Big Dumb Reply privacy rules (issue #706) ---------------------------
 * The reply cache is keyed by method + path only, so it must never hold or
 * replay a response that depends on who is asking.  A request is treated as
 * caller-specific when it carries credentials (Cookie, Authorization); a
 * response when it sets a cookie or its Cache-Control forbids shared reuse
 * (private, no-store, no-cache). */

/** @brief True when @p headers contain a header named @p name. */
static bool app_bdr_has_header(cwist_http_header_node *headers, const char *name) {
    return cwist_http_header_get(headers, name) != NULL;
}

/** @brief True when the request carries credentials or custom auth/security
 *         headers that make its reply per-caller or security-sensitive. */
static bool app_bdr_request_is_private(const cwist_http_request *req) {
    static const char *const private_headers[] = {
        "Cookie",        "Authorization", "Proxy-Authorization", "X-API-Key",
        "X-Auth-Token",  "X-Access-Token", "X-CSRF-Token",       "X-XSRF-Token",
    };
    for (size_t i = 0; i < sizeof(private_headers) / sizeof(private_headers[0]); i++) {
        if (app_bdr_has_header(req->headers, private_headers[i])) return true;
    }
    return false;
}

/** @brief Send an entire cached BDR blob, closing on error or short write. */
static int app_bdr_send_all(int fd, const void *buf, size_t len, bool nonblocking) {
    const unsigned char *p = (const unsigned char *)buf;
    size_t sent = 0;
    while (sent < len) {
        ssize_t n = send(fd, p + sent, len - sent, MSG_NOSIGNAL);
        if (n > 0) {
            sent += (size_t)n;
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
#ifndef CWIST_BAREMETAL
        if (n < 0 && nonblocking && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            struct pollfd pfd = {.fd = fd, .events = POLLOUT};
            int pr = poll(&pfd, 1, 5000);
            if (pr > 0 && (pfd.revents & POLLOUT)) continue;
            return -1;
        }
#else
        (void)nonblocking;
#endif
        return -1;
    }
    return 0;
}

/**
 * @brief True when the request asks for part of a representation or makes
 * it conditional, so its reply (206, 304, 412, ...) depends on headers the
 * cache key does not hold (#1551).
 */
static bool app_bdr_request_is_conditional(const cwist_http_request *req) {
    static const char *const names[] = {"Range",    "If-Range",          "If-None-Match",
                                        "If-Match", "If-Modified-Since", "If-Unmodified-Since"};
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        if (app_bdr_has_header(req->headers, names[i])) return true;
    }
    return false;
}

/* Longest host + path cache key; longer requests are not cached. */
#define APP_BDR_KEY_MAX 1024

/**
 * @brief Build the cache key for a request: the lower-cased Host followed by
 * the origin-form path ("example.com:8080/index.html"), so virtual hosts
 * served by one app do not share replies (#1551).
 *
 * The host may only hold authority characters (no '/', so the first '/'
 * always starts the path).
 *
 * @return Key length, or 0 when the request must not use the cache (no or
 *         unusual Host, a path that is not origin-form, or a key that does
 *         not fit @p cap).
 */
static size_t app_bdr_build_key(char *out, size_t cap, const char *host, size_t host_len,
                                const char *path, size_t path_len) {
    if (!host || host_len == 0 || !path || path_len == 0 || path[0] != '/') return 0;
    if (host_len >= cap || path_len >= cap - host_len) return 0;
    for (size_t i = 0; i < host_len; i++) {
        unsigned char c = (unsigned char)host[i];
        if (!isalnum(c) && !strchr("-._~:[]", c)) return 0;
        out[i] = (char)tolower(c);
    }
    memcpy(out + host_len, path, path_len);
    out[host_len + path_len] = '\0';
    return host_len + path_len;
}

/** @brief cwist_bdr key for a parsed request (see app_bdr_build_key()). */
static size_t app_bdr_request_key(const cwist_http_request *req, char *out, size_t cap) {
    const char *host = cwist_http_header_get(req->headers, "Host");
    if (!host || !req->path || !req->path->data) return 0;
    return app_bdr_build_key(out, cap, host, strlen(host), req->path->data, req->path->size);
}

/**
 * @brief True when one Cache-Control value names private, no-store or no-cache.
 *
 * Directives are comma separated and matched case-insensitively; a directive
 * with an argument (e.g. private="Set-Cookie") still counts.
 */
static bool app_bdr_cache_control_forbids(const char *value) {
    static const char *const forbidden[] = {"private", "no-store", "no-cache"};
    const char *p = value;
    while (p && *p) {
        while (*p == ' ' || *p == '\t' || *p == ',') p++;
        const char *tok = p;
        while (*p && *p != ',' && *p != '=' && *p != ' ' && *p != '\t') p++;
        size_t tlen = (size_t)(p - tok);
        for (size_t i = 0; i < sizeof(forbidden) / sizeof(forbidden[0]); i++) {
            if (tlen == strlen(forbidden[i]) && strncasecmp(tok, forbidden[i], tlen) == 0) {
                return true;
            }
        }
        /* Skip the rest of this directive, including a quoted argument. */
        bool quoted = false;
        while (*p && (quoted || *p != ',')) {
            if (*p == '"') quoted = !quoted;
            p++;
        }
    }
    return false;
}

/** @brief True when the response must not be stored in the shared reply cache. */
static bool app_bdr_response_is_private(const cwist_http_response *res) {
    for (cwist_http_header_node *h = res->headers; h; h = h->next) {
        if (!h->key || !h->key->data) continue;
        if (strcasecmp(h->key->data, "Set-Cookie") == 0) return true;
        if (strcasecmp(h->key->data, "Cache-Control") == 0 && h->value && h->value->data &&
            app_bdr_cache_control_forbids(h->value->data)) {
            return true;
        }
    }
    return false;
}

/** @brief What the classic ingress fast path needs from a raw header block. */
typedef struct {
    const char *host; ///< Host value (OWS trimmed), NULL when absent
    size_t host_len;
    bool close;       ///< Connection carries the "close" option
} app_bdr_raw_info_t;

/** @brief True when a Connection value [p, end) lists the "close" option. */
static bool app_bdr_connection_has_close(const char *p, const char *end) {
    while (p < end) {
        while (p < end && (*p == ' ' || *p == '\t' || *p == ',')) p++;
        const char *tok = p;
        while (p < end && *p != ',' && *p != ' ' && *p != '\t' && *p != '\r') p++;
        if (p - tok == 5 && strncasecmp(tok, "close", 5) == 0) return true;
        while (p < end && *p != ',') p++;
    }
    return false;
}

/**
 * @brief Whether a raw request must go through the full parser instead of
 * the classic ingress fast path, which looks up the cache before the request
 * is parsed; otherwise collect its Host and Connection: close.
 *
 * True for a caller-specific request (the raw-buffer form of
 * app_bdr_request_is_private()), for a ranged or conditional one (the form
 * of app_bdr_request_is_conditional(): every If-* field), for a request
 * line that is not HTTP/1.1, and for a missing or repeated Host.  Also
 * true for a request that announces a body: the fast path consumes the
 * header block only, so a request with Content-Length or Transfer-Encoding
 * has to be framed by the parser, otherwise its body bytes would be read
 * as the next request.
 * @param buf Start of the request (request line first).
 * @param hdr_end Position of the CRLFCRLF that ends the header block.
 * @param info Receives Host and the close option when false is returned.
 */
static bool app_bdr_raw_request_needs_parser(const char *buf, const char *hdr_end,
                                             app_bdr_raw_info_t *info) {
    info->host = NULL;
    info->host_len = 0;
    info->close = false;
    const char *line = memchr(buf, '\n', (size_t)(hdr_end - buf));
    if (!line || line - buf < 15 || memcmp(buf, "GET ", 4) != 0 ||
        memcmp(line - 10, " HTTP/1.1\r", 10) != 0)
        return true;
    const char *target_start = buf + 4;
    const char *target_end = line - 10;
    size_t target_len = (size_t)(target_end - target_start);
    if (target_start >= target_end || *target_start != '/') return true;
    if (!cwist_http_origin_target_is_valid(target_start, target_len) ||
        cwist_http_path_needs_normalize(target_start, target_len))
        return true;

    const char *block_end = hdr_end + 2; /* past the final header line's CRLF */
    const char *cur = line + 1;
    while (cur < block_end) {
        const char *eol = memchr(cur, '\n', (size_t)(block_end - cur));
        if (!eol || eol == cur || eol[-1] != '\r') return true;
        const char *line_end = eol - 1; /* points to '\r' */
        size_t line_len = (size_t)(line_end - cur);
        const char *colon = memchr(cur, ':', line_len);
        if (!colon || colon == cur) return true;
        for (const char *p = cur; p < colon; p++) {
            unsigned char c = (unsigned char)*p;
            /* RFC 9110 section 5.6.2 token characters only (rejects whitespace,
             * obs-fold, embedded CR/NUL, and non-token bytes). */
            if (!(isalnum(c) || c == '!' || c == '#' || c == '$' || c == '%' || c == '&' ||
                  c == '\'' || c == '*' || c == '+' || c == '-' || c == '.' || c == '^' ||
                  c == '_' || c == '`' || c == '|' || c == '~')) {
                return true;
            }
        }
        for (const char *p = colon + 1; p < line_end; p++) {
            unsigned char c = (unsigned char)*p;
            /* Reject bare CR, NUL, other CTL bytes (except HTAB), and DEL. */
            if ((c < 0x20 && c != '\t') || c == 0x7f) return true;
        }
        if ((line_len >= 7 && strncasecmp(cur, "Cookie:", 7) == 0) ||
            (line_len >= 14 && strncasecmp(cur, "Authorization:", 14) == 0) ||
            (line_len >= 20 && strncasecmp(cur, "Proxy-Authorization:", 20) == 0) ||
            (line_len >= 10 && strncasecmp(cur, "X-API-Key:", 10) == 0) ||
            (line_len >= 13 && strncasecmp(cur, "X-Auth-Token:", 13) == 0) ||
            (line_len >= 15 && strncasecmp(cur, "X-Access-Token:", 15) == 0) ||
            (line_len >= 13 && strncasecmp(cur, "X-CSRF-Token:", 13) == 0) ||
            (line_len >= 13 && strncasecmp(cur, "X-XSRF-Token:", 13) == 0) ||
            (line_len >= 15 && strncasecmp(cur, "Content-Length:", 15) == 0) ||
            (line_len >= 18 && strncasecmp(cur, "Transfer-Encoding:", 18) == 0) ||
            (line_len >= 7 && strncasecmp(cur, "Expect:", 7) == 0) ||
            (line_len >= 8 && strncasecmp(cur, "Upgrade:", 8) == 0) ||
            (line_len >= 6 && strncasecmp(cur, "Range:", 6) == 0) ||
            (line_len >= 3 && strncasecmp(cur, "If-", 3) == 0)) {
            return true;
        }
        if (line_len >= 5 && strncasecmp(cur, "Host:", 5) == 0) {
            if (info->host) return true; /* repeated Host: let the parser reject it */
            const char *v = cur + 5;
            const char *e = line_end;
            while (v < e && (*v == ' ' || *v == '\t')) v++;
            while (e > v && (e[-1] == ' ' || e[-1] == '\t')) e--;
            if (v == e) return true;
            info->host = v;
            info->host_len = (size_t)(e - v);
        } else if (line_len >= 11 && strncasecmp(cur, "Connection:", 11) == 0) {
            if (app_bdr_connection_has_close(cur + 11, line_end)) info->close = true;
        }
        cur = eol + 1;
    }
    return !info->host;
}
#endif

/**
 * @brief Route and respond to one fully parsed HTTP/1.1 request.
 * Shared by the blocking keep-alive loop and the event-driven async path.
 */
typedef enum {
    APP_SERVE_CLOSE = 0, /* Close the connection. */
    APP_SERVE_KEEPALIVE, /* Connection stays open. */
    APP_SERVE_DEFERRED, /* Handler deferred via cwist_async_defer; skip everything. */
    APP_SERVE_DETACH /* Upgraded fd handed to another owner (WS async); do not close or re-arm. */
} app_serve_result_t;

#ifndef CWIST_PLATFORM_NO_SOCKETS
/* Socket-server request serving: preview1 hosts dispatch in memory instead. */
/* carry/carry_len: bytes the classic handler already read past @p req (its
 * stack buffer dies when it returns on a defer); NULL/0 on the C1M path,
 * whose receive stash outlives the turn. */
static app_serve_result_t app_serve_parsed_request(cwist_app *app, int client_fd,
                                                   cwist_http_request *req, const char *carry,
                                                   size_t carry_len) {
    /* Credentialed requests neither read nor teach the shared cache (#706),
     * nor do ranged or conditional ones (#1551), nor requests on apps with
     * registered middleware (#1861) so rate limiters, WAF, custom auth, and
     * observability middleware cannot be bypassed. The key is Host + path. */
    char bdr_key[APP_BDR_KEY_MAX];
    size_t bdr_key_len = 0;
    bool req_http11 = req->version && req->version->size == 8 &&
                      memcmp(req->version->data, "HTTP/1.1", 8) == 0;
    if (app->bdr_ctx && !app->middlewares && req->method == CWIST_HTTP_GET && req_http11 &&
        (!req->query || req->query->size == 0) && !app_bdr_request_is_private(req) &&
        !app_bdr_request_is_conditional(req)) {
        /* Normalize before building bdr_key so equivalent spellings like
         * "/1/../fixed" share one canonical key and cannot thrash BDR. */
        if (cwist_http_request_path_normalize(req->path) == 0) {
            bdr_key_len = app_bdr_request_key(req, bdr_key, sizeof(bdr_key));
        }
    }

    // --- Big Dumb Reply (Read) ---
    if (bdr_key_len > 0) {
        size_t cached_len = 0;
        bdr_blob_t *bdr_pin = NULL;
        const void *cached_blob;
        if (req->async_conn) {
            /* Keep-alive connections repeat the same route: the per-connection
             * cursor turns the lookup into a content-compare + epoch-validated
             * entry reuse instead of a SipHash + bucket walk per request. */
            cwist_http_async_conn_t *aconn = req->async_conn;
            cached_blob = cwist_bdr_get_pinned_cursor(app->bdr_ctx, "GET", bdr_key, bdr_key_len,
                                                      &cached_len, &bdr_pin, &aconn->bdr_cursor);
        } else {
            cached_blob = cwist_bdr_get_pinned(app->bdr_ctx, "GET", bdr_key, &cached_len, &bdr_pin);
        }
        if (cached_blob && cached_len > 0) {
            bool keep_alive = req->keep_alive;
            if (req->async_conn) {
                cwist_http_async_conn_t *aconn = req->async_conn;
                if (cached_len > CWIST_HTTP_COALESCE_MAX ||
                    aconn->olen + cached_len > CWIST_HTTP_COALESCE_MAX) {
                    /* Non-blocking speculative write + parked POLLOUT remainder
                     * so a slow reader never stalls the C1M reactor thread or
                     * holds an EBR pin across poll() (#1893). */
                    cwist_async_send_status_t as_st = cwist_http_send_raw_async(
                        client_fd, aconn, cached_blob, cached_len, keep_alive);
                    cwist_bdr_unpin(bdr_pin);
                    cwist_http_request_destroy(req);
                    if (as_st == CWIST_ASYNC_SEND_DEFERRED) return APP_SERVE_DEFERRED;
                    if (as_st == CWIST_ASYNC_SEND_KEEPALIVE) return APP_SERVE_KEEPALIVE;
                    return APP_SERVE_CLOSE;
                }
                if (cwist_http_coalesce_append(aconn, cached_blob, cached_len) != 0) {
                    cwist_bdr_unpin(bdr_pin);
                    cwist_http_request_destroy(req);
                    return APP_SERVE_CLOSE;
                }
            } else {
                if (app_bdr_send_all(client_fd, cached_blob, cached_len, false) != 0) {
                    cwist_bdr_unpin(bdr_pin);
                    cwist_http_request_destroy(req);
                    return APP_SERVE_CLOSE;
                }
            }
            cwist_bdr_unpin(bdr_pin);
            cwist_http_request_destroy(req);
            return keep_alive ? APP_SERVE_KEEPALIVE : APP_SERVE_CLOSE;
        }
        if (bdr_pin) cwist_bdr_unpin(bdr_pin);
    }
    // -----------------------------

    /* Share the request arena: saves one arena create/destroy per request and
     * the response is always destroyed just before the request below. */
    cwist_http_response *res = cwist_http_response_create_in_arena(req->arena);
    if (!res) {
        cwist_http_request_destroy(req);
        return APP_SERVE_CLOSE;
    }

    struct timespec start, end;
    uint64_t duration_ms = 0;
    if (bdr_key_len > 0) {
        clock_gettime(CLOCK_MONOTONIC, &start);
    }

    app_stream_sink_t stream_sink = {.fd = client_fd,
                                     .aconn = (cwist_http_async_conn_t *)req->async_conn,
                                     .tls = req->https_conn,
                                     .head_only = req->method == CWIST_HTTP_HEAD};
    res->stream_sink = app_stream_sink_write;
    res->stream_sink_ctx = &stream_sink;

    internal_route_handler(app, req, res);

    /* Deferred-response handoff: ownership of req/res (and the connection)
     * moved to the cwist_async completion path.  Skip the send, BDR learning,
     * and both destroys; ack before returning so the completion may free.
     * The completion writes out-of-band, so coalesced responses buffered
     * from earlier requests in this turn must drain first to preserve
     * response order -- do that before the ack, because once the completion
     * may run it owns the fd/conn.  On flush failure the connection is dead,
     * but req/res ownership already moved to the cwist_async, so closing
     * here would leave the completion holding a dangling conn/fd (UAF, and
     * the response bytes could land on an unrelated fd reuse).  Hand the
     * teardown to the completion instead: ack, then abort it; the abort
     * response send fails on the dead connection and the completion's
     * send-response path closes the conn, which owns close in all outcomes. */
    cwist_async *deferred = cwist_async_dispatch_take(res);
    if (deferred) {
        /* The sink context lives on this stack frame. */
        res->stream_sink = NULL;
        res->stream_sink_ctx = NULL;
        cwist_http_async_conn_t *aconn = (cwist_http_async_conn_t *)req->async_conn;
        bool broken =
            aconn && aconn->olen > 0 && cwist_http_coalesce_flush_blocking(client_fd, aconn) != 0;
        /* Before the ack: afterwards the completion may already re-arm. */
        if (carry_len > 0) cwist_async_set_carry(deferred, carry, carry_len);
        bool detach_tls = aconn && req->https_conn;
        if (detach_tls) aconn->https_conn = NULL;
        cwist_async_dispatch_ack(deferred);
        if (broken) cwist_async_abort(deferred, CWIST_HTTP_INTERNAL_ERROR);
        return detach_tls ? APP_SERVE_DETACH : APP_SERVE_DEFERRED;
    }

    /* WebSocket async handoff (issue #181): the 101 was sent and the fd was
     * handed to the reactor-driven WS path inside internal_route_handler.
     * The HTTP layer must neither close nor re-arm it. When the 101 send was
     * deferred to a parked writer, return APP_SERVE_DEFERRED so aconn remains
     * owned by the parked write until completion. */
    if (req->ws_async_handoff) {
#if defined(CWIST_WS) && defined(CWIST_PLATFORM_HOSTED)
        bool send_deferred = g_app_ws_send_deferred;
        g_app_ws_send_deferred = false;
#else
        bool send_deferred = false;
#endif
        cwist_http_response_destroy(res);
        cwist_http_request_destroy(req);
        return send_deferred ? APP_SERVE_DEFERRED : APP_SERVE_DETACH;
    }

    /* A producer stream went out through the sink while the handler ran:
     * finish it (terminator, or the head when nothing was written) and do
     * not send the response again. */
    {
        bool keep = false;
        if (app_stream_sink_finish(req, res, &keep)) {
            cwist_http_response_destroy(res);
            cwist_http_request_destroy(req);
            return keep ? APP_SERVE_KEEPALIVE : APP_SERVE_CLOSE;
        }
    }

    /* Route opts are populated during internal_route_handler(); resolve
     * CWIST_ENDPOINT_FIXED here so fixed endpoints are learned on request 1. */
    bool endpoint_fixed = cwist_endpoint_has(req->endpoint_opts, CWIST_ENDPOINT_FIXED);
    if (bdr_key_len > 0 && !endpoint_fixed) {
        clock_gettime(CLOCK_MONOTONIC, &end);
        duration_ms = (end.tv_sec - start.tv_sec) * 1000 + (end.tv_nsec - start.tv_nsec) / 1000000;
    }

    bool handler_closed_conn = req->keep_alive && !res->keep_alive;
    const char *resp_conn = cwist_http_header_get(res->headers, "Connection");
    if (resp_conn && app_bdr_connection_has_close(resp_conn, resp_conn + strlen(resp_conn))) {
        handler_closed_conn = true;
    }
    bool keep_alive = req->keep_alive && res->keep_alive && !handler_closed_conn;
    res->keep_alive = keep_alive;
    bool upgraded = req->upgraded;

    /* During shutdown, answer in flight but mark the connection as closing
     * so the client does not race another request onto it. */
    bool server_running = atomic_load(&g_cwist_running);
    if (!server_running) {
        res->keep_alive = false;
        keep_alive = false;
    }

#ifndef CWIST_PLATFORM_NO_PROC
    if (upgraded && req->https_conn && req->async_conn) {
        cwist_http_async_conn_t *aconn = (cwist_http_async_conn_t *)req->async_conn;
        cwist_https_connection *https = (cwist_https_connection *)req->https_conn;
        if (aconn->olen > 0 && cwist_http_coalesce_flush_blocking(client_fd, aconn) != 0) {
            cwist_http_response_destroy(res);
            cwist_http_request_destroy(req);
            return APP_SERVE_CLOSE;
        }
        cwist_error_t send_err = req->method == CWIST_HTTP_HEAD
                                     ? cwist_https_send_response_head(https, res)
                                     : cwist_https_send_response(https, res);
        bool detached =
            cwist_error_is_ok(&send_err) && cwist_https_upgrade_handler(https, req, res);
        cwist_error_dispose(&send_err);
        if (detached) {
            https->ssl = NULL;
            https->fd = -1;
            aconn->https_conn = NULL;
            cwist_https_close_connection(https);
        }
        cwist_http_response_destroy(res);
        cwist_http_request_destroy(req);
        return detached ? APP_SERVE_DETACH : APP_SERVE_CLOSE;
    }
#endif

    if (!upgraded) {
        // --- Big Dumb Reply (Learn) ---
        /* Serialize before sending: the send releases a pointer body (and
         * a file stream), so a reply stringified afterwards has lost its
         * body bytes while an explicit Content-Length still announces them
         * (#1550). Shared by both C1M and classic paths (#1861). */
        if (bdr_key_len > 0) {
            bool endpoint_file = cwist_endpoint_has(req->endpoint_opts, CWIST_ENDPOINT_FILE);

            uint64_t threshold = (uint64_t)app->bdr_ctx->latency_threshold_ms;

            /* A response that declares Vary differs by request headers the
             * path-keyed cache cannot see (e.g. fragment vs full page), so
             * replaying it for another request would be wrong.  The same
             * holds for credentialed requests and for responses that set a
             * cookie or forbid shared caching (#706).  A file stream or a
             * streamed (chunked) body is not held in memory, so it cannot
             * be captured into a blob.  Only a 200 to an HTTP/1.1 request
             * is replayed to every caller of the key: a 206, 304 or error
             * (even a transient 5xx) must not stand in for it (#1551). */
            bool varies = cwist_http_header_get(res->headers, "Vary") != NULL;
            bool http11 = req->version && req->version->size == 8 &&
                          memcmp(req->version->data, "HTTP/1.1", 8) == 0;
            if (res->status_code == CWIST_HTTP_OK && http11 && server_running &&
                !handler_closed_conn && !endpoint_file && !varies && !res->use_file_stream &&
                !res->stream_mode && (endpoint_fixed || duration_ms > threshold) &&
                !app_bdr_response_is_private(res)) {
                /* Serialize shared BDR blobs with keep-alive so a single
                 * client sending Connection: close never poisons the cached
                 * wire image for keep-alive callers (#1893). */
                bool saved_keep_alive = res->keep_alive;
                res->keep_alive = true;
                cwist_sstring *bdr_learned = cwist_http_stringify_response(res);
                res->keep_alive = saved_keep_alive;
                /* Publish to BDR before writing bytes to the client socket so
                 * an immediate follow-up request from the same client cannot
                 * race ahead of cwist_bdr_put() on another worker thread under
                 * CPU load. */
                if (bdr_learned) {
                    if (endpoint_fixed) {
                        cwist_bdr_put_fixed(app->bdr_ctx, "GET", bdr_key, bdr_learned->data,
                                            bdr_learned->size);
                    } else {
                        cwist_bdr_put(app->bdr_ctx, "GET", bdr_key, bdr_learned->data,
                                      bdr_learned->size);
                    }
                    cwist_sstring_destroy(bdr_learned);
                }
            }
        }

        if (req->async_conn) {
            cwist_http_async_conn_t *aconn = (cwist_http_async_conn_t *)req->async_conn;
            cwist_async_send_status_t as_st =
                aconn->https_conn
                    ? cwist_http_send_response_async(client_fd, res, aconn, keep_alive,
                                                     req->method == CWIST_HTTP_HEAD)
                    : cwist_http_send_response_coalesced(client_fd, res, aconn, keep_alive,
                                                         req->method == CWIST_HTTP_HEAD);
            cwist_http_response_destroy(res);
            cwist_http_request_destroy(req);
            if (as_st == CWIST_ASYNC_SEND_DEFERRED) return APP_SERVE_DEFERRED;
            if (as_st == CWIST_ASYNC_SEND_KEEPALIVE) return APP_SERVE_KEEPALIVE;
            return APP_SERVE_CLOSE;
        }

        /* RFC 9110 section 9.3.2: HEAD replies carry the GET headers (Content-Length
         * included) but no body bytes, for every route. */
        cwist_error_t send_err = (req->method == CWIST_HTTP_HEAD)
                                     ? cwist_http_send_response_head(client_fd, res)
                                     : cwist_http_send_response(client_fd, res);
        if (send_err.error.err_i16 < 0) {
            cwist_http_response_destroy(res);
            cwist_http_request_destroy(req);
            return APP_SERVE_CLOSE;
        }
        // ------------------------------
    }

    keep_alive = keep_alive && res->keep_alive;
    cwist_http_response_destroy(res);
    cwist_http_request_destroy(req);

    return (keep_alive && !upgraded) ? APP_SERVE_KEEPALIVE : APP_SERVE_CLOSE;
}
#endif /* __wasi__ */

/**
 * @brief Event-driven HTTP/1.1 handler for the C1M reactor path.
 * Drains the socket without blocking and serves a bounded request batch.
 * Remaining buffered work is posted so other ready connections can run.
 */
#define CWIST_HTTP_REQUESTS_PER_TURN_DEFAULT 16
#define CWIST_HTTP_REQUESTS_PER_TURN_MAX 1024

/* Requests served per reactor callback before yielding to other connections.
 * CWIST_HTTP_BATCH overrides the default; values are clamped to [1, 1024]. */
static unsigned int app_http_requests_per_turn(void) {
    static _Atomic int cached = -1;
    int v = atomic_load_explicit(&cached, memory_order_relaxed);
    if (v < 0) {
        const char *env = getenv("CWIST_HTTP_BATCH");
        long parsed = env ? strtol(env, NULL, 10) : 0;
        if (parsed < 1) parsed = CWIST_HTTP_REQUESTS_PER_TURN_DEFAULT;
        if (parsed > CWIST_HTTP_REQUESTS_PER_TURN_MAX) parsed = CWIST_HTTP_REQUESTS_PER_TURN_MAX;
        v = (int)parsed;
        atomic_store_explicit(&cached, v, memory_order_relaxed);
    }
    return (unsigned int)v;
}

/* Yield granularity inside one batch: after this many served requests, if
 * pipelined bytes remain buffered the loop exits early and the continuation
 * path (cwist_http_async_rearm, http.c) reposts the connection so other
 * ready connections run first.  Defaults to the full batch (legacy behavior);
 * CWIST_HTTP_YIELD_BATCH overrides, clamped to [1, 1024]. */
static unsigned int app_http_yield_batch(void) {
    static _Atomic int cached = -1;
    int v = atomic_load_explicit(&cached, memory_order_relaxed);
    if (v < 0) {
        const char *env = getenv("CWIST_HTTP_YIELD_BATCH");
        long parsed = env ? strtol(env, NULL, 10) : 0;
        if (parsed < 1) parsed = app_http_requests_per_turn();
        if (parsed > CWIST_HTTP_REQUESTS_PER_TURN_MAX) parsed = CWIST_HTTP_REQUESTS_PER_TURN_MAX;
        v = (int)parsed;
        atomic_store_explicit(&cached, v, memory_order_relaxed);
    }
    return (unsigned int)v;
}

#ifndef CWIST_PLATFORM_NO_SOCKETS
static bool app_h2c_preface_candidate(const char *buf, size_t len) {
    static const char preface[] = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";
    if (!buf || len < sizeof(preface) - 1) return false;
    if (memcmp(buf, preface, sizeof(preface) - 1) == 0) return true;

    /* Empty lines before an HTTP/1 request-line are ignored (RFC 9112
     * section 2.2), so they must not make the request look like h2c. */
    size_t start = 0;
    while (start + 1 < len && buf[start] == '\r' && buf[start + 1] == '\n') start += 2;
    buf += start;
    len -= start;

    for (size_t i = 0; i + 1 < len; ++i) {
        if (buf[i] != '\r' || buf[i + 1] != '\n') continue;
        size_t line_len = i;
        /* A request-target that begins with "/" or "*" makes the line an
         * HTTP/1 request-line even when its version field is absent or broken
         * (e.g. "GET /\r\n", "GET / HTTX/1.1\r\n").  Route it to the HTTP/1
         * parser so the client gets the 400/505 it is owed instead of an h2c
         * GOAWAY for what is really a malformed HTTP/1 request (#1499). */
        const char *line_sp = memchr(buf, ' ', line_len);
        if (line_sp && (size_t)(line_sp - buf) + 1 < line_len &&
            (line_sp[1] == '/' || line_sp[1] == '*'))
            return false;
        if (line_len >= 9 && buf[line_len - 9] == ' ') {
            const char *version = buf + line_len - 8;
            /* An HTTP/1-style request-line is HTTP/1, whatever its version:
             * the HTTP/1 parser answers a major other than 1 with 505 (RFC
             * 9110 section 15.6.6). Only the h2 preface ("PRI * HTTP/2.0")
             * and lines that are not request-lines go to the h2c path. */
            if (memcmp(version, "HTTP/", 5) == 0 && version[5] >= '0' && version[5] <= '9' &&
                version[6] == '.' && version[7] >= '0' && version[7] <= '9' &&
                !(line_len >= 4 && memcmp(buf, "PRI ", 4) == 0))
                return false;
        }
        return true;
    }
    return false;
}

/* h2c connections are served by the HTTPS pool, as TLS HTTP/2 is: a pool
 * thread runs the session while it is busy and an idle session is parked,
 * holding no thread (#1584). */
static void app_h2c_pool_handler(cwist_https_connection *conn, void *ctx) {
    cwist_http2_serve_connection_ex(conn, (cwist_app *)ctx, static_http2_route_bridge,
                                    cwist_grpc_http2_hooks());
}

/* GOAWAY(INTERNAL_ERROR) for an h2c connection the server cannot take. */
static void app_h2c_refuse(int client_fd) {
    static const unsigned char goaway[] = {0x00, 0x00, 0x08, 0x07, 0x00, 0x00, 0x00, 0x00, 0x00,
                                           0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x02};
#ifdef MSG_NOSIGNAL
    (void)send(client_fd, goaway, sizeof(goaway), MSG_NOSIGNAL | MSG_DONTWAIT);
#else
    (void)send(client_fd, goaway, sizeof(goaway), MSG_DONTWAIT);
#endif
    close(client_fd);
}

cwist_async_action_t cwist_app_http_handler_async(int client_fd, cwist_http_async_conn_t *conn) {
    cwist_app *app = (cwist_app *)conn->user_ctx;
    static _Atomic long dbg_fill_fail, dbg_fatal, dbg_serve_close;
    /* getenv walks the whole environ vector; cache it instead of paying a
     * scan on every event.  The racy recompute is benign (same result). */
    static _Atomic int dbg_cached = -1;
    int d = atomic_load_explicit(&dbg_cached, memory_order_relaxed);
    if (d < 0) {
        d = getenv("CWIST_ASYNC_DEBUG") != NULL;
        atomic_store_explicit(&dbg_cached, d, memory_order_relaxed);
    }
    const bool dbg = (d != 0);

    if (cwist_http_async_conn_fill(conn) != 0) {
        if (dbg) {
            long n = atomic_fetch_add(&dbg_fill_fail, 1) + 1;
            if (n <= 5 || n % 10000 == 0)
                fprintf(stderr,
                        "[async] fill-fail fd=%d total=%ld fatal=%ld serve=%ld errno=%d len=%zu\n",
                        client_fd, n, atomic_load(&dbg_fatal), atomic_load(&dbg_serve_close), errno,
                        conn->len);
        }
        return CWIST_ASYNC_CLOSE;
    }

    /* h2c preface: hand the whole connection, with the bytes already read,
     * to the HTTPS pool. Serving HTTP/2 inline would pin this reactor while
     * the session lives, and every other connection on the loop would stall
     * behind it. The pool owns the fd from here (DETACH: the reactor never
     * touches it again, and the inflight slot is released, as for a TLS
     * connection the pool serves). */
    if (!conn->https_conn && app->use_http2 && app_h2c_preface_candidate(conn->rbuf, conn->len)) {
        if (!cwist_https_serve_cleartext(client_fd, conn->rbuf, conn->len, app_h2c_pool_handler,
                                         app))
            app_h2c_refuse(client_fd);
        return CWIST_ASYNC_DETACH;
    }

    /* One pipeline must not monopolize this reactor's other connections. */
    const unsigned int yield_batch = app_http_yield_batch();
    for (unsigned int handled = 0; handled < app_http_requests_per_turn(); ++handled) {
        cwist_http_request *req = NULL;
        cwist_http_parse_error_t perr = CWIST_HTTP_PARSE_OK;
        cwist_recv_status_t st = cwist_http_receive_request_nb(conn, &req, &perr);
        if (st == CWIST_RECV_NEED_MORE) {
            /* EOF with no complete frame must close, not wait or repost. */
            return app_async_flush_exit(client_fd, conn,
                                        conn->peer_eof ? CWIST_ASYNC_CLOSE : CWIST_ASYNC_REARM,
                                        !conn->peer_eof);
        }
        if (st == CWIST_RECV_FATAL) {
            app_maybe_send_parse_error_async(conn, perr);
            if (dbg) {
                long n = atomic_fetch_add(&dbg_fatal, 1) + 1;
                if (n <= 5 || n % 10000 == 0)
                    fprintf(stderr, "[async] recv-fatal fd=%d total=%ld len=%zu\n", client_fd, n,
                            conn->len);
            }
            return app_async_flush_exit(client_fd, conn, CWIST_ASYNC_CLOSE, false);
        }
        req->client_fd = client_fd;
        req->app = app;
        req->db = app->db;
        req->async_conn = conn;
        req->https_conn = conn->https_conn;
        app_serve_result_t sr = app_serve_parsed_request(app, client_fd, req, NULL, 0);
        /* Deferred: buffered coalesced responses from this turn already
         * drained inside app_serve_parsed_request, before the defer was
         * acked; the completion path owns the fd/conn now (it re-arms or
         * closes, including the flush-failure abort). Nothing to do here. */
        if (sr == APP_SERVE_DEFERRED) {
            return CWIST_ASYNC_DEFER;
        }
        if (sr == APP_SERVE_DETACH) {
            /* fd ownership moved (WebSocket async upgrade, issue #181); the
             * HTTP layer must not close or re-arm it. */
            return CWIST_ASYNC_DETACH;
        }
        if (sr == APP_SERVE_CLOSE) {
            if (dbg) {
                long n = atomic_fetch_add(&dbg_serve_close, 1) + 1;
                if (n <= 5 || n % 10000 == 0)
                    fprintf(stderr, "[async] serve-close fd=%d total=%ld\n", client_fd, n);
            }
            return app_async_flush_exit(client_fd, conn, CWIST_ASYNC_CLOSE, false);
        }
        /* Cooperative yield: buffered pipelined bytes cannot wait for a read
         * event, but serving the whole turn inline serializes every other
         * connection on this reactor.  Exit to the continuation path below,
         * which reposts this connection so it resumes after the ready CQEs. */
        if ((handled + 1) % yield_batch == 0 && conn->len > 0) break;
    }
    if (conn->len > 0) {
        /* Buffered work cannot wait for another read event. The continuation
         * owns fd/conn on success; rearm closes both on failure.  A parked
         * flush owns them instead and re-arms after draining. */
        cwist_coalesce_flush_status_t fs = cwist_http_coalesce_flush(client_fd, conn, true);
        if (fs == CWIST_COALESCE_FLUSH_ERROR) return CWIST_ASYNC_CLOSE;
        if (fs == CWIST_COALESCE_FLUSH_PARKED) {
#ifdef CWIST_PFC_TESTING
            /* Same park counter as app_async_flush_exit: this continuation
             * flush can produce PARKED too (issue #172). The seam has no
             * in-tree caller; declare it so an external harness compiling
             * this file with -DCWIST_PFC_TESTING does not rely on an
             * implicit declaration. */
            extern void cwist_pfc_test_parked(void);
            cwist_pfc_test_parked();
#endif
            return CWIST_ASYNC_DEFER;
        }
        cwist_http_async_rearm(client_fd, conn->reactor, conn);
        return CWIST_ASYNC_DEFER;
    }
    return app_async_flush_exit(
        client_fd, conn, conn->peer_eof ? CWIST_ASYNC_CLOSE : CWIST_ASYNC_REARM, !conn->peer_eof);
}
#endif /* CWIST_PLATFORM_NO_SOCKETS */

#ifndef CWIST_PLATFORM_NO_SOCKETS
static void app_tracked_fd_detach(_Atomic int *tracked_fd, pthread_mutex_t *tracked_fd_mu) {
    if (!tracked_fd || !tracked_fd_mu) return;
    pthread_mutex_lock(tracked_fd_mu);
    atomic_exchange_explicit(tracked_fd, -1, memory_order_acq_rel);
    pthread_mutex_unlock(tracked_fd_mu);
}

static bool app_tracked_fd_attach(_Atomic int *tracked_fd, pthread_mutex_t *tracked_fd_mu,
                                  int client_fd) {
    if (!atomic_load(&g_cwist_running)) return false;
    if (!tracked_fd || !tracked_fd_mu) return true;
    pthread_mutex_lock(tracked_fd_mu);
    bool running = atomic_load(&g_cwist_running) != 0;
    if (running) {
        atomic_store_explicit(tracked_fd, client_fd, memory_order_release);
    }
    pthread_mutex_unlock(tracked_fd_mu);
    return running;
}

static void app_http_handler_run_tracked(int client_fd, cwist_app *app, const char *initial,
                                         size_t initial_len, _Atomic int *tracked_fd,
                                         pthread_mutex_t *tracked_fd_mu);

static void app_http_handler_run(int client_fd, cwist_app *app, const char *initial,
                                 size_t initial_len) {
    app_http_handler_run_tracked(client_fd, app, initial, initial_len, NULL, NULL);
}

void cwist_app_http_handler(int client_fd, void *ctx) {
    app_http_handler_run(client_fd, (cwist_app *)ctx, NULL, 0);
}

void cwist_app_http_handler_resume(int client_fd, void *ctx) {
    cwist_http_carry *carry = (cwist_http_carry *)ctx;
    if (!carry) {
        close(client_fd);
        return;
    }
    app_http_handler_run(client_fd, carry->app, carry->bytes, carry->len);
    free(carry);
}

static void app_http_handler_run_tracked(int client_fd, cwist_app *app, const char *initial,
                                         size_t initial_len, _Atomic int *tracked_fd,
                                         pthread_mutex_t *tracked_fd_mu) {
    /* A resumed connection is already HTTP/1.1; never sniff an h2c preface. */
    if (app->use_http2 && initial_len == 0) {
        char peek_buf[64];
        ssize_t peeked = recv(client_fd, peek_buf, sizeof(peek_buf), MSG_PEEK);
        if (peeked > 0 && app_h2c_preface_candidate(peek_buf, (size_t)peeked)) {
            /* The preface is still in the socket (MSG_PEEK). */
            app_tracked_fd_detach(tracked_fd, tracked_fd_mu);
            if (cwist_https_serve_cleartext(client_fd, NULL, 0, app_h2c_pool_handler, app)) return;
            if (!app_tracked_fd_attach(tracked_fd, tracked_fd_mu, client_fd)) {
                close(client_fd);
                return;
            }
            /* No HTTPS pool in this process: serve on this thread. */
            cwist_https_connection conn = {.fd = client_fd,
                                           .ssl = NULL,
                                           .negotiated_http2 = true,
                                           .negotiated_protocol = CWIST_HTTPS_PROTOCOL_HTTP2};
            cwist_http2_serve_connection_ex(&conn, app, static_http2_route_bridge,
                                            cwist_grpc_http2_hooks());
            app_tracked_fd_detach(tracked_fd, tracked_fd_mu);
            close(client_fd);
            return;
        }
    }

    /* Stack buffer: the ingress read path allocates nothing. Aligned to a
     * 64-byte cache line. */
    _Alignas(64) char read_buf[CWIST_HTTP_READ_BUFFER_SIZE];
    size_t buf_len = 0;
    read_buf[0] = '\0';
    if (initial_len > 0) {
        /* The carry came out of this same buffer size, minus the NUL slot. */
        if (initial_len > sizeof(read_buf) - 1) {
            app_tracked_fd_detach(tracked_fd, tracked_fd_mu);
            close(client_fd);
            return;
        }
        memcpy(read_buf, initial, initial_len);
        buf_len = initial_len;
        read_buf[buf_len] = '\0';
    }

    while (true) {
        // --- Zero-Alloc Ingress Fast-Path for Cached / Fixed BDR Endpoints ---
        if (app->bdr_ctx && !app->middlewares) {
            while (true) {
                if (buf_len == 0) {
                    /* Keep-alive wait for the next request: a shutting-down
                     * classic pool closes idle connections (http_live.h). */
                    if (!cwist_http_live_idle_enter()) {
                        app_tracked_fd_detach(tracked_fd, tracked_fd_mu);
                        close(client_fd);
                        return;
                    }
                    ssize_t bytes = recv(client_fd, read_buf, sizeof(read_buf) - 1, 0);
                    cwist_http_live_idle_leave();
                    if (bytes <= 0) {
                        if (bytes < 0 && errno == EINTR) continue;
                        app_tracked_fd_detach(tracked_fd, tracked_fd_mu);
                        close(client_fd);
                        return;
                    }
                    buf_len = (size_t)bytes;
                    read_buf[buf_len] = '\0';
                }

                char *hdr_end = (char *)cwist_simd_find_crlfcrlf(read_buf, buf_len);
                app_bdr_raw_info_t raw_info;
                if (hdr_end &&
                    (read_buf[0] == 'G' && read_buf[1] == 'E' && read_buf[2] == 'T' &&
                     read_buf[3] == ' ') &&
                    !app_bdr_raw_request_needs_parser(read_buf, hdr_end, &raw_info)) {
                    const char *path_start = read_buf + 4;
                    const char *path_end =
                        (const char *)memchr(path_start, ' ', (size_t)(hdr_end - path_start));
                    if (path_end) {
                        /* Same Host + path key as the parsed path. */
                        char path_tmp[512];
                        size_t plen = (size_t)(path_end - path_start);
                        size_t key_len =
                            memchr(path_start, '?', plen)
                                ? 0
                                : app_bdr_build_key(path_tmp, sizeof(path_tmp), raw_info.host,
                                                    raw_info.host_len, path_start, plen);
                        if (key_len > 0) {
                            size_t cached_len = 0;
                            /* Pinned for the whole write: an unpinned blob
                             * can be retired while send() still reads it. */
                            bdr_blob_t *bdr_pin = NULL;
                            const unsigned char *cached_blob = cwist_bdr_get_pinned(
                                app->bdr_ctx, "GET", path_tmp, &cached_len, &bdr_pin);
                            if (cached_blob && cached_len > 0) {
                                size_t sent = 0;
                                while (sent < cached_len) {
                                    ssize_t sret = send(client_fd, cached_blob + sent,
                                                        cached_len - sent, MSG_NOSIGNAL);
                                    if (sret < 0 && errno == EINTR) continue;
                                    if (sret <= 0) break;
                                    sent += (size_t)sret;
                                }
                                cwist_bdr_unpin(bdr_pin);
                                /* A reply cut short cannot be followed by
                                 * another one on this connection, and a
                                 * request that sent "Connection: close"
                                 * ends it (#1551). */
                                if (sent < cached_len || raw_info.close) {
                                    app_tracked_fd_detach(tracked_fd, tracked_fd_mu);
                                    close(client_fd);
                                    return;
                                }
                                size_t consumed = (size_t)(hdr_end + 4 - read_buf);
                                if (buf_len > consumed) {
                                    memmove(read_buf, read_buf + consumed, buf_len - consumed);
                                    buf_len -= consumed;
                                    read_buf[buf_len] = '\0';
                                } else {
                                    buf_len = 0;
                                    read_buf[0] = '\0';
                                }
                                continue;
                            }
                            if (bdr_pin) cwist_bdr_unpin(bdr_pin);
                        }
                    }
                }
                break;
            }
        }

        cwist_http_parse_error_t perr = CWIST_HTTP_PARSE_OK;
        cwist_http_request *req =
            cwist_http_receive_request(client_fd, read_buf, sizeof(read_buf), &buf_len, &perr);
        if (!req) {
            app_maybe_send_parse_error(client_fd, perr);
            break;
        }
        req->client_fd = client_fd;
        req->app = app;
        req->db = app->db;

        /* app_serve_parsed_request() may hand the fd off to an async or WS
         * owner that closes it concurrently; stop exposing it to reap first. */
        app_tracked_fd_detach(tracked_fd, tracked_fd_mu);
#if defined(CWIST_PLATFORM_HOSTED)
        _Atomic int *prev_tracked_fd = g_app_tls_tracked_fd;
        pthread_mutex_t *prev_tracked_fd_mu = g_app_tls_tracked_fd_mu;
        g_app_tls_tracked_fd = tracked_fd;
        g_app_tls_tracked_fd_mu = tracked_fd_mu;
#endif
        app_serve_result_t sr = app_serve_parsed_request(app, client_fd, req, read_buf, buf_len);
#if defined(CWIST_PLATFORM_HOSTED)
        g_app_tls_tracked_fd = prev_tracked_fd;
        g_app_tls_tracked_fd_mu = prev_tracked_fd_mu;
#endif
        if (sr == APP_SERVE_DEFERRED) {
            /* The async completion owns the fd now; it re-arms on the pool
             * (keep-alive) or closes, resuming with any pipelined bytes
             * copied onto the handle.  Do not close here. */
            return;
        }
        if (sr == APP_SERVE_DETACH) {
            /* fd ownership moved to another subsystem (e.g. the reverse
             * proxy's raw tunnel relay for a WebSocket upgrade). That owner
             * closes it; the HTTP layer must not close or re-arm it. */
            return;
        }
        if (sr == APP_SERVE_CLOSE) {
            break;
        }
        if (!app_tracked_fd_attach(tracked_fd, tracked_fd_mu, client_fd)) {
            break;
        }
    }

    app_tracked_fd_detach(tracked_fd, tracked_fd_mu);
    close(client_fd);
}

static int cwist_app_make_socket(struct sockaddr_storage *addr, const char *address, uint16_t port,
                                 uint16_t backlog) {
#ifdef __wasi__
    return cwist_make_socket_ipv4((struct sockaddr_in *)addr, address, port, backlog);
#else
    return cwist_make_socket_dual((struct sockaddr_in6 *)addr, address, port, backlog);
#endif
}
#endif /* CWIST_PLATFORM_NO_SOCKETS (socket serving machinery) */
#endif /* __EMSCRIPTEN__ (socket serving machinery) */

#if defined(CWIST_PLATFORM_HOSTED)
/* Multiport listeners are socket/UDP machinery; WASM hosts never bind. */
#ifndef CWIST_MULTIPORT_MAX_PORTS
#define CWIST_MULTIPORT_MAX_PORTS 64
#endif

typedef struct cwist_multiport_slot {
    unsigned short port;
    cwist_app *app;
    bool detached;
    struct cwist_multiport_slot *next;
} cwist_multiport_slot;

typedef struct cwist_multiport_h3_listener {
    unsigned short port;
    int udp_fd;
    pthread_t thread;
    bool thread_started;
    bool running;
    cwist_app *app;
    cwist_http3_context *ctx;
} cwist_multiport_h3_listener;

typedef struct cwist_multiport_group {
    cwist_app *root;
    unsigned short public_port;
    cwist_multiport_slot *slots;
    cwist_multiport_h3_listener h3_listeners[CWIST_MULTIPORT_MAX_PORTS];
    size_t h3_listener_count;
    struct cwist_multiport_group *next;
} cwist_multiport_group;

static pthread_mutex_t g_cwist_multiport_groups_mu = PTHREAD_MUTEX_INITIALIZER;
static cwist_multiport_group *g_cwist_multiport_groups = NULL;

/**
 * @brief Build a counted multiport descriptor from an explicit pointer and length.
 * @param ports Source port array. A zero value stops copying for compatibility.
 * @param count Number of source elements.
 * @return Counted multiport descriptor with valid=false on construction failure.
 */
cwist_multiport_t cwist_create_multiport_from_array(const unsigned short *ports, size_t count) {
    cwist_multiport_t result;
    memset(&result, 0, sizeof(result));
    result.valid = false;

    if (count > CWIST_MULTIPORT_MAX_PORTS) {
        return result;
    }
    if (!ports && count > 0) {
        return result;
    }

    for (size_t i = 0; i < count; i++) {
        if (ports[i] == 0) {
            break;
        }
        result.ports[result.count++] = ports[i];
    }

    result.valid = true;
    return result;
}

/**
 * @brief The root app of a detached multiport sub-app, or NULL.
 * @param app App to look up.
 */
static cwist_app *cwist_multiport_root_of(cwist_app *app) {
    cwist_app *root = NULL;
    pthread_mutex_lock(&g_cwist_multiport_groups_mu);
    for (cwist_multiport_group *group = g_cwist_multiport_groups; group; group = group->next) {
        for (cwist_multiport_slot *slot = group->slots; slot; slot = slot->next) {
            if (slot->detached && slot->app == app) {
                root = group->root;
                break;
            }
        }
        if (root) break;
    }
    pthread_mutex_unlock(&g_cwist_multiport_groups_mu);
    return root;
}

/**
 * @brief Find the multiport group attached to a root app.
 * Caller must hold g_cwist_multiport_groups_mu.
 * @param root Root application pointer.
 * @return Existing group, or NULL when none exists.
 */
static cwist_multiport_group *cwist_multiport_find_group_locked(cwist_app *root) {
    cwist_multiport_group *group = g_cwist_multiport_groups;
    while (group) {
        if (group->root == root) return group;
        group = group->next;
    }
    return NULL;
}

/**
 * @brief Get or create the multiport group for a root app.
 * @param root Root application pointer.
 * @return Group object, or NULL on allocation failure.
 */
static cwist_multiport_group *cwist_multiport_get_group(cwist_app *root) {
    if (!root) return NULL;
    pthread_mutex_lock(&g_cwist_multiport_groups_mu);
    cwist_multiport_group *group = cwist_multiport_find_group_locked(root);
    if (group) {
        pthread_mutex_unlock(&g_cwist_multiport_groups_mu);
        return group;
    }

    group = (cwist_multiport_group *)cwist_alloc(sizeof(*group));
    if (!group) {
        pthread_mutex_unlock(&g_cwist_multiport_groups_mu);
        return NULL;
    }
    memset(group, 0, sizeof(*group));
    group->root = root;
    if (cwist_full_gc_enabled()) cwist_gc_scope_disown(group);
    group->next = g_cwist_multiport_groups;
    g_cwist_multiport_groups = group;
    pthread_mutex_unlock(&g_cwist_multiport_groups_mu);
    return group;
}

/**
 * @brief Find a per-port multiport slot.
 * Caller must hold g_cwist_multiport_groups_mu.
 * @param group Group to inspect.
 * @param port TCP port to match.
 * @return Matching slot, or NULL.
 */
static cwist_multiport_slot *cwist_multiport_find_slot_locked(cwist_multiport_group *group,
                                                              unsigned short port) {
    if (!group) return NULL;
    cwist_multiport_slot *slot = group->slots;
    while (slot) {
        if (slot->port == port) return slot;
        slot = slot->next;
    }
    return NULL;
}

/**
 * @brief Remove references to an app from every multiport group.
 * @param app Application being destroyed or detached externally.
 */
static void cwist_multiport_unlink_app(cwist_app *app) {
    if (!app) return;
    pthread_mutex_lock(&g_cwist_multiport_groups_mu);
    cwist_multiport_group *group = g_cwist_multiport_groups;
    while (group) {
        cwist_multiport_slot **link = &group->slots;
        while (*link) {
            cwist_multiport_slot *slot = *link;
            if (slot->app == app) {
                *link = slot->next;
                cwist_free(slot);
                continue;
            }
            link = &slot->next;
        }
        group = group->next;
    }
    pthread_mutex_unlock(&g_cwist_multiport_groups_mu);
}

/**
 * @brief Stop every HTTP/3 fan-out listener attached to a multiport group.
 * @param group Multiport group that owns the listener array.
 */
static void cwist_multiport_h3_stop_group(cwist_multiport_group *group) {
    if (!group) return;
    size_t count = group->h3_listener_count;
    for (size_t i = 0; i < count; i++) {
        cwist_multiport_h3_listener *listener = &group->h3_listeners[i];
        if (listener->ctx) {
            __atomic_store_n(&listener->ctx->running, 0, __ATOMIC_RELEASE);
        }
        /* Join before close: the listener thread may be inside recvmmsg() on
         * udp_fd, and closing under it races with the read. The loop notices
         * ctx->running within its poll timeout and exits on its own. */
        if (listener->thread_started) {
            pthread_join(listener->thread, NULL);
            listener->thread_started = false;
            listener->running = false;
        }
        if (listener->udp_fd >= 0) {
            close(listener->udp_fd);
            listener->udp_fd = -1;
        }
    }
#ifdef CWIST_HTTP3
    cwist_http3_context *to_destroy[CWIST_MULTIPORT_MAX_PORTS];
    size_t destroy_count = 0;
    pthread_mutex_lock(&g_app_tls_reload_mu);
    pthread_mutex_lock(&g_cwist_multiport_groups_mu);
    for (size_t i = 0; i < group->h3_listener_count; i++) {
        cwist_multiport_h3_listener *listener = &group->h3_listeners[i];
        if (listener->ctx && destroy_count < CWIST_MULTIPORT_MAX_PORTS) {
            to_destroy[destroy_count++] = listener->ctx;
        }
        listener->ctx = NULL;
    }
    group->h3_listener_count = 0;
    pthread_mutex_unlock(&g_cwist_multiport_groups_mu);
    pthread_mutex_unlock(&g_app_tls_reload_mu);
    for (size_t i = 0; i < destroy_count; i++) {
        cwist_http3_destroy_context(to_destroy[i]);
    }
#else
    pthread_mutex_lock(&g_cwist_multiport_groups_mu);
    group->h3_listener_count = 0;
    pthread_mutex_unlock(&g_cwist_multiport_groups_mu);
#endif
}

#ifdef CWIST_HTTP3
/**
 * @brief Collect all live multiport HTTP/3 contexts owned by @p app.
 * Caller must hold g_app_tls_reload_mu so collected contexts cannot be
 * destroyed concurrently by cwist_multiport_h3_stop_group().
 */
static int cwist_multiport_h3_collect_contexts(cwist_app *app, cwist_http3_context ***out,
                                               size_t *out_count) {
    *out = NULL;
    *out_count = 0;
    if (!app) return 0;
    pthread_mutex_lock(&g_cwist_multiport_groups_mu);
    size_t n = 0;
    for (cwist_multiport_group *g = g_cwist_multiport_groups; g; g = g->next) {
        for (size_t i = 0; i < g->h3_listener_count; i++) {
            if (g->h3_listeners[i].app == app && g->h3_listeners[i].ctx) n++;
        }
    }
    if (n == 0) {
        pthread_mutex_unlock(&g_cwist_multiport_groups_mu);
        return 0;
    }
    cwist_http3_context **arr = (cwist_http3_context **)cwist_alloc(n * sizeof(*arr));
    if (!arr) {
        pthread_mutex_unlock(&g_cwist_multiport_groups_mu);
        return -1;
    }
    size_t idx = 0;
    for (cwist_multiport_group *g = g_cwist_multiport_groups; g; g = g->next) {
        for (size_t i = 0; i < g->h3_listener_count; i++) {
            if (g->h3_listeners[i].app == app && g->h3_listeners[i].ctx) {
                arr[idx++] = g->h3_listeners[i].ctx;
            }
        }
    }
    pthread_mutex_unlock(&g_cwist_multiport_groups_mu);
    *out = arr;
    *out_count = idx;
    return 0;
}
#endif

/**
 * @brief Destroy sub-apps owned by a root multiport group and remove that group.
 * @param root Root application being destroyed.
 */
static void cwist_multiport_destroy_owned_subapps(cwist_app *root) {
    if (!root) return;
    cwist_multiport_group *victim = NULL;
    pthread_mutex_lock(&g_cwist_multiport_groups_mu);
    cwist_multiport_group **link = &g_cwist_multiport_groups;
    while (*link) {
        cwist_multiport_group *group = *link;
        if (group->root != root) {
            link = &group->next;
            continue;
        }
        *link = group->next;
        victim = group;
        break;
    }
    pthread_mutex_unlock(&g_cwist_multiport_groups_mu);
    if (!victim) return;

    cwist_multiport_h3_stop_group(victim);

    cwist_multiport_slot *slot = victim->slots;
    while (slot) {
        cwist_multiport_slot *next = slot->next;
        if (slot->detached && slot->app && slot->app != root) {
            cwist_app *sub_app = slot->app;
            slot->app = NULL;
            cwist_app_destroy(sub_app);
        }
        cwist_free(slot);
        slot = next;
    }

    cwist_free(victim);
}

/**
 * @brief Clone a route table into an independent table.
 * @param src Source route table.
 * @return Deep-cloned table, or NULL on failure.
 */
/* A cloned route shares the source's user context but never owns it: the
 * source app outlives its multiport sub-apps and releases the context once. */
static cwist_route_target cwist_route_clone_target(const cwist_route_entry *entry) {
    cwist_route_target target = {.handler = entry->handler,
                                 .handler_ex = entry->handler_ex,
                                 .user_ctx = entry->user_ctx,
                                 .ctx_destroy = NULL,
                                 .ws_handler = entry->ws_handler,
                                 .ws_handler_ex = entry->ws_handler_ex,
                                 .ws_async_on_message = entry->ws_async_on_message,
                                 .ws_async_on_open = entry->ws_async_on_open,
                                 .ws_async_on_close = entry->ws_async_on_close,
                                 .ws_async_max_message_bytes =
                                     entry->ws_async_max_message_bytes,
                                 .ws_async_subprotocol = entry->ws_async_subprotocol,
                                 .ws_policy = entry->ws_policy};
    return target;
}

static bool cwist_route_is_http(const cwist_route_entry *entry) {
    return !entry->ws_handler && !entry->ws_handler_ex && !entry->ws_async_on_message;
}

void cwist_app_foreach_route(cwist_app *app, cwist_route_visit_fn visit, void *ctx) {
    if (!app || !app->router || !visit) return;
    cwist_route_table *table = app->router;
    for (size_t i = 0; i < table->bucket_count; i++) {
        for (cwist_route_entry *entry = table->buckets[i]; entry; entry = entry->next) {
            if (cwist_route_is_http(entry)) visit(ctx, entry->method, entry->path);
        }
    }
    for (cwist_route_entry *entry = table->param_routes; entry; entry = entry->next) {
        if (cwist_route_is_http(entry)) visit(ctx, entry->method, entry->path);
    }
}

static cwist_route_table *cwist_route_table_clone(cwist_route_table *src) {
    if (!src) return cwist_route_table_create();
    cwist_route_table *dst = cwist_route_table_create();
    if (!dst) return NULL;

    for (size_t i = 0; i < src->bucket_count; i++) {
        for (cwist_route_entry *entry = src->buckets[i]; entry; entry = entry->next) {
            cwist_route_target target = cwist_route_clone_target(entry);
            if (!cwist_route_table_insert(dst, entry->path, entry->name, entry->method, &target,
                                          entry->opts)) {
                cwist_route_table_destroy(dst);
                return NULL;
            }
        }
    }
    for (cwist_route_entry *entry = src->param_routes; entry; entry = entry->next) {
        cwist_route_target target = cwist_route_clone_target(entry);
        if (!cwist_route_table_insert(dst, entry->path, entry->name, entry->method, &target,
                                      entry->opts)) {
            cwist_route_table_destroy(dst);
            return NULL;
        }
    }
    /* Shared, not owned, like a cloned route's context. */
    for (const cwist_error_handler_ex_entry *e = src->error_ex; e; e = e->next) {
        if (!error_ex_put(dst, e->global, e->status_code, e->handler, e->user_ctx, NULL)) {
            cwist_route_table_destroy(dst);
            return NULL;
        }
    }
    return dst;
}

/**
 * @brief Clone middleware nodes while preserving callback order.
 * @param src Source middleware list.
 * @param ok Receives false on allocation failure.
 * @return Cloned list, or NULL for an empty source or on OOM.
 */
static cwist_middleware_node *cwist_middleware_clone(cwist_middleware_node *src, bool *ok) {
    if (ok) *ok = true;
    cwist_middleware_node *head = NULL;
    cwist_middleware_node **tail = &head;
    while (src) {
        cwist_middleware_node *node = (cwist_middleware_node *)cwist_alloc(sizeof(*node));
        if (!node) {
            while (head) {
                cwist_middleware_node *next = head->next;
                cwist_free(head);
                head = next;
            }
            if (ok) *ok = false;
            return NULL;
        }
        if (cwist_full_gc_enabled()) cwist_gc_scope_disown(node);
        node->func = src->func;
        /* Like a cloned route, a cloned extended middleware shares the source's
         * context without owning it: the source app releases it once. */
        node->func_ex = src->func_ex;
        node->user_ctx = src->user_ctx;
        node->destroy = NULL;
        node->is_ex = src->is_ex;
        node->next = NULL;
        *tail = node;
        tail = &node->next;
        src = src->next;
    }
    return head;
}

/**
 * @brief Clone per-status error handlers.
 * @param src Source error-handler list.
 * @param ok Receives false on allocation failure.
 * @return Cloned list, or NULL for an empty source or on OOM.
 */
static cwist_error_handler_entry *cwist_error_handlers_clone(cwist_error_handler_entry *src,
                                                             bool *ok) {
    if (ok) *ok = true;
    cwist_error_handler_entry *head = NULL;
    cwist_error_handler_entry **tail = &head;
    while (src) {
        cwist_error_handler_entry *entry = (cwist_error_handler_entry *)cwist_alloc(sizeof(*entry));
        if (!entry) {
            while (head) {
                cwist_error_handler_entry *next = head->next;
                cwist_free(head);
                head = next;
            }
            if (ok) *ok = false;
            return NULL;
        }
        if (cwist_full_gc_enabled()) cwist_gc_scope_disown(entry);
        entry->status_code = src->status_code;
        entry->handler = src->handler;
        entry->next = NULL;
        *tail = entry;
        tail = &entry->next;
        src = src->next;
    }
    return head;
}

/**
 * @brief Clone static directory mappings into an independent list.
 * @param src Source static-dir list.
 * @param ok Receives false on allocation failure.
 * @return Cloned list, or NULL for an empty source or on OOM.
 */
static cwist_static_dir *cwist_static_dirs_clone(cwist_static_dir *src, bool *ok) {
    if (ok) *ok = true;
    cwist_static_dir *head = NULL;
    cwist_static_dir **tail = &head;
    while (src) {
        cwist_static_dir *entry = (cwist_static_dir *)cwist_alloc(sizeof(*entry));
        if (!entry) goto oom;
        entry->url_prefix = cwist_strdup(src->url_prefix);
        entry->fs_root = cwist_strdup(src->fs_root);
        entry->cache_control = src->cache_control ? cwist_strdup(src->cache_control) : NULL;
        entry->next = NULL;
        if (!entry->url_prefix || !entry->fs_root ||
            (src->cache_control && !entry->cache_control)) {
            cwist_free(entry->url_prefix);
            cwist_free(entry->fs_root);
            cwist_free(entry->cache_control);
            cwist_free(entry);
            goto oom;
        }
        if (cwist_full_gc_enabled()) {
            cwist_gc_scope_disown(entry);
            cwist_gc_scope_disown(entry->url_prefix);
            cwist_gc_scope_disown(entry->fs_root);
            cwist_gc_scope_disown(entry->cache_control);
        }
        *tail = entry;
        tail = &entry->next;
        src = src->next;
    }
    return head;

oom:
    while (head) {
        cwist_static_dir *next = head->next;
        cwist_free(head->url_prefix);
        cwist_free(head->fs_root);
        cwist_free(head->cache_control);
        cwist_free(head);
        head = next;
    }
    if (ok) *ok = false;
    return NULL;
}

/**
 * @brief Fork a root app into an independent sub-app for one port.
 * @param src Root application to clone.
 * @return Tunable sub-application, or NULL on failure.
 */
static cwist_app *cwist_app_clone_for_multiport(cwist_app *src) {
    if (!src) return NULL;
    cwist_app *dst = cwist_app_create();
    if (!dst) return NULL;

    cwist_route_table *router = cwist_route_table_clone(src->router);
    if (!router) {
        cwist_app_destroy(dst);
        return NULL;
    }
    cwist_route_table_destroy(dst->router);
    dst->router = router;

    dst->port = src->port;
    dst->use_http2 = src->use_http2;
    dst->use_https2 = src->use_https2;
    dst->use_http3 = src->use_http3;
    dst->use_https3 = src->use_https3;
    dst->error_handler = src->error_handler;
    dst->max_mem_space = src->max_mem_space;
    dst->pqc_layer_enabled = src->pqc_layer_enabled;
    if (!src->bdr_ctx) {
        cwist_app_configure_bdr(dst, 0, 0, 0);
    }
    if (src->tls_groups) {
        dst->tls_groups = cwist_strdup(src->tls_groups);
        if (!dst->tls_groups) {
            cwist_app_destroy(dst);
            return NULL;
        }
        if (cwist_full_gc_enabled()) cwist_gc_scope_disown(dst->tls_groups);
    }
    dst->wt_handler = src->wt_handler;

    bool clone_ok = false;
    dst->middlewares = cwist_middleware_clone(src->middlewares, &clone_ok);
    if (!clone_ok) {
        cwist_app_destroy(dst);
        return NULL;
    }
    dst->error_handlers = cwist_error_handlers_clone(src->error_handlers, &clone_ok);
    if (!clone_ok) {
        cwist_app_destroy(dst);
        return NULL;
    }
    dst->static_dirs = cwist_static_dirs_clone(src->static_dirs, &clone_ok);
    if (!clone_ok) {
        cwist_app_destroy(dst);
        return NULL;
    }
    if (cwist_assets_clone(&dst->assets, src->assets) != 0) {
        cwist_app_destroy(dst);
        return NULL;
    }
    if (cwist_grpc_routes_clone(dst, src) != 0) {
        cwist_app_destroy(dst);
        return NULL;
    }

    if (src->use_ssl && src->cert_path && src->key_path) {
        dst->use_https2 = src->use_https2;
        dst->use_https3 = src->use_https3;
        cwist_error_t err = cwist_app_use_https(dst, src->cert_path, src->key_path);
        bool ok = cwist_error_is_ok(&err);
        cwist_error_dispose(&err);
        if (!ok) {
            cwist_app_destroy(dst);
            return NULL;
        }
    }
    if (src->use_http3) {
        cwist_error_t err = cwist_app_use_http3(dst, true);
        bool ok = cwist_error_is_ok(&err);
        cwist_error_dispose(&err);
#ifdef CWIST_HTTP3
        if (!ok) {
            cwist_app_destroy(dst);
            return NULL;
        }
#else
        (void)ok;
#endif
    }
    if (src->h3_ctx && dst->h3_ctx) {
        cwist_multiport_h3_copy_tunables(dst->h3_ctx, src->h3_ctx);
    }
    if (src->db_path && !src->nuke_enabled) {
        cwist_error_t err = cwist_app_use_db(dst, src->db_path);
        bool ok = cwist_error_is_ok(&err);
        cwist_error_dispose(&err);
        if (!ok) {
            cwist_app_destroy(dst);
            return NULL;
        }
    }
    /* The cloned session middleware reads its settings from req->app, so a
     * detached port needs the root's secret, cookie name and max age, or it
     * generates its own secret and rejects the root's sessions (#999). The
     * DB and Redis pools are reached through the root by the getters. */
    if (src->session_secret && cwist_app_use_session(dst, src->session_secret) != 0) {
        cwist_app_destroy(dst);
        return NULL;
    }
    if (src->session_name) cwist_app_set_session_name(dst, src->session_name);
    if (src->session_max_age > 0) cwist_app_set_session_max_age(dst, src->session_max_age);
    cwist_app_refresh_https_request_handler(dst);
    return dst;
}

/**
 * @brief Detach one additional multiport port into an independent sub-app.
 * @param app_ref Address of the root app pointer.
 * @param port Additional TCP port to detach.
 * @return Detached sub-app for per-port tuning, or NULL on failure.
 */
cwist_app *cwist_multiport_get_app(cwist_app **app_ref, unsigned short port) {
    cwist_app *root = app_ref ? *app_ref : NULL;
    if (!root || port == 0 || port == (unsigned short)root->port) return NULL;

    cwist_multiport_group *group = cwist_multiport_get_group(root);
    if (!group) return NULL;

    pthread_mutex_lock(&g_cwist_multiport_groups_mu);
    cwist_multiport_slot *slot = cwist_multiport_find_slot_locked(group, port);
    if (slot) {
        cwist_app *existing = slot->detached ? slot->app : NULL;
        pthread_mutex_unlock(&g_cwist_multiport_groups_mu);
        return existing;
    }
    pthread_mutex_unlock(&g_cwist_multiport_groups_mu);

    cwist_app *sub_app = cwist_app_clone_for_multiport(root);
    if (!sub_app) return NULL;
    sub_app->port = port;

    slot = (cwist_multiport_slot *)cwist_alloc(sizeof(*slot));
    if (!slot) {
        cwist_app_destroy(sub_app);
        return NULL;
    }
    slot->port = port;
    slot->app = sub_app;
    slot->detached = true;
    if (cwist_full_gc_enabled()) cwist_gc_scope_disown(slot);

    pthread_mutex_lock(&g_cwist_multiport_groups_mu);
    cwist_multiport_slot *raced = cwist_multiport_find_slot_locked(group, port);
    if (raced) {
        cwist_app *existing = raced->detached ? raced->app : NULL;
        pthread_mutex_unlock(&g_cwist_multiport_groups_mu);
        cwist_free(slot);
        cwist_app_destroy(sub_app);
        return existing;
    }
    slot->next = group->slots;
    group->slots = slot;
    pthread_mutex_unlock(&g_cwist_multiport_groups_mu);
    return sub_app;
}

typedef struct cwist_multiport_http_client {
    _Atomic int client_fd;
    pthread_mutex_t fd_mu;
    cwist_app *app;
    pthread_t tid;
    _Atomic bool done;
    struct cwist_multiport_http_client *next;
} cwist_multiport_http_client;

#define CWIST_MULTIPORT_MAX_CLEAR_CLIENTS_DEFAULT 256u
#define CWIST_MULTIPORT_MAX_CLEAR_CLIENTS_LIMIT 4096u

static pthread_mutex_t g_multiport_clients_mu = PTHREAD_MUTEX_INITIALIZER;
static cwist_multiport_http_client *g_multiport_clients = NULL;
static size_t g_multiport_client_count = 0;

static size_t cwist_multiport_max_clear_clients(void) {
    static _Atomic int cached = -1;
    int v = atomic_load_explicit(&cached, memory_order_relaxed);
    if (v < 0) {
        const char *env = getenv("CWIST_MULTIPORT_MAX_CLIENTS");
        long parsed = env ? strtol(env, NULL, 10) : 0;
        if (parsed < 1) parsed = (long)CWIST_MULTIPORT_MAX_CLEAR_CLIENTS_DEFAULT;
        if ((unsigned long)parsed > CWIST_MULTIPORT_MAX_CLEAR_CLIENTS_LIMIT)
            parsed = (long)CWIST_MULTIPORT_MAX_CLEAR_CLIENTS_LIMIT;
        v = (int)parsed;
        atomic_store_explicit(&cached, v, memory_order_relaxed);
    }
    return (size_t)v;
}

static void *cwist_multiport_http_client_thread(void *arg) {
    cwist_multiport_http_client *client = (cwist_multiport_http_client *)arg;
    if (!client) return NULL;
    int fd = atomic_load_explicit(&client->client_fd, memory_order_acquire);
    if (fd >= 0) {
        app_http_handler_run_tracked(fd, client->app, NULL, 0, &client->client_fd, &client->fd_mu);
    }
    atomic_store_explicit(&client->done, true, memory_order_release);
    return NULL;
}

static void cwist_multiport_reap_clear_clients(bool join_all) {
    pthread_mutex_lock(&g_multiport_clients_mu);
    cwist_multiport_http_client **pp = &g_multiport_clients;
    while (*pp) {
        cwist_multiport_http_client *client = *pp;
        bool done = atomic_load_explicit(&client->done, memory_order_acquire);
        if (!done && !join_all) {
            pp = &client->next;
            continue;
        }
        *pp = client->next;
        if (g_multiport_client_count > 0) g_multiport_client_count--;
        if (!done) {
            pthread_mutex_lock(&client->fd_mu);
            int fd = atomic_load_explicit(&client->client_fd, memory_order_acquire);
            if (fd >= 0) {
                shutdown(fd, SHUT_RDWR);
            }
            pthread_mutex_unlock(&client->fd_mu);
        }
        pthread_mutex_unlock(&g_multiport_clients_mu);
        pthread_join(client->tid, NULL);
        pthread_mutex_destroy(&client->fd_mu);
        cwist_free(client);
        pthread_mutex_lock(&g_multiport_clients_mu);
        pp = &g_multiport_clients;
    }
    pthread_mutex_unlock(&g_multiport_clients_mu);
}

static int cwist_multiport_add_port(unsigned short *ports, size_t *count, unsigned short port) {
    if (!ports || !count || port == 0) return -1;
    for (size_t i = 0; i < *count; i++) {
        if (ports[i] == port) return 0;
    }
    if (*count >= CWIST_MULTIPORT_MAX_PORTS) return -1;
    ports[*count] = port;
    (*count)++;
    return 0;
}

static int cwist_multiport_set_nonblocking(int fd) {
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0) return -1;
    return fcntl(fd, F_SETFL, flags | O_NONBLOCK);
}

/**
 * @brief Back off after an accept() failure caused by resource exhaustion.
 *
 * EMFILE, ENFILE, ENOBUFS and ENOMEM leave the pending connection in the
 * backlog, so the listener stays readable and retrying at once spins this
 * thread at 100% CPU without serving anyone. Sleep briefly instead and let
 * the caller go back to poll().
 * @param err errno value from accept().
 * @return true when @p err was a resource error and the caller backed off.
 */
static bool cwist_multiport_accept_backoff(int err) {
    switch (err) {
        case EMFILE:
        case ENFILE:
        case ENOBUFS:
        case ENOMEM: {
            struct timespec ts = {.tv_sec = 0, .tv_nsec = 100L * 1000L * 1000L}; /* 100 ms */
            nanosleep(&ts, NULL);
            return true;
        }
        default: return false;
    }
}

static void cwist_multiport_close_all(struct pollfd *pfds, size_t count) {
    if (!pfds) return;
    for (size_t i = 0; i < count; i++) {
        if (pfds[i].fd >= 0) {
            close(pfds[i].fd);
            pfds[i].fd = -1;
        }
    }
}

static int cwist_multiport_start_clear_client(int client_fd, cwist_app *app) {
    cwist_multiport_reap_clear_clients(false);
    size_t max_clients = cwist_multiport_max_clear_clients();

    pthread_mutex_lock(&g_multiport_clients_mu);
    if (g_multiport_client_count >= max_clients) {
        pthread_mutex_unlock(&g_multiport_clients_mu);
        static const char busy[] =
            "HTTP/1.1 503 Service Unavailable\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
        (void)send(client_fd, busy, sizeof(busy) - 1, MSG_NOSIGNAL);
        close(client_fd);
        return -1;
    }
    pthread_mutex_unlock(&g_multiport_clients_mu);

    cwist_multiport_http_client *payload =
        (cwist_multiport_http_client *)cwist_alloc(sizeof(*payload));
    if (!payload) {
        close(client_fd);
        return -1;
    }
    if (cwist_full_gc_enabled()) cwist_gc_scope_disown(payload);

    atomic_init(&payload->client_fd, client_fd);
    pthread_mutex_init(&payload->fd_mu, NULL);
    payload->app = app;
    atomic_store_explicit(&payload->done, false, memory_order_relaxed);
    payload->next = NULL;

    pthread_mutex_lock(&g_multiport_clients_mu);
    if (g_multiport_client_count >= max_clients ||
        pthread_create(&payload->tid, NULL, cwist_multiport_http_client_thread, payload) != 0) {
        pthread_mutex_unlock(&g_multiport_clients_mu);
        pthread_mutex_destroy(&payload->fd_mu);
        close(client_fd);
        cwist_free(payload);
        return -1;
    }
    payload->next = g_multiport_clients;
    g_multiport_clients = payload;
    g_multiport_client_count++;
    pthread_mutex_unlock(&g_multiport_clients_mu);
    return 0;
}

/**
 * @brief Check whether a counted multiport descriptor contains a port.
 * @param ports Counted multiport descriptor.
 * @param port TCP port to find.
 * @return true when the port is present.
 */
static bool cwist_multiport_contains(cwist_multiport_t ports, unsigned short port) {
    for (size_t i = 0; i < ports.count; i++) {
        if (ports.ports[i] == port) return true;
    }
    return false;
}

/**
 * @brief Resolve the app assigned to a bound port.
 * @param group Multiport group for the root app.
 * @param root Root app used by non-detached ports.
 * @param port Bound TCP port.
 * @return Detached sub-app for the port, or root when not detached.
 */
static cwist_app *cwist_multiport_bound_app(cwist_multiport_group *group, cwist_app *root,
                                            unsigned short port) {
    cwist_app *resolved = root;
    pthread_mutex_lock(&g_cwist_multiport_groups_mu);
    cwist_multiport_slot *slot = cwist_multiport_find_slot_locked(group, port);
    if (slot && slot->detached && slot->app) {
        resolved = slot->app;
    }
    pthread_mutex_unlock(&g_cwist_multiport_groups_mu);
    return resolved;
}

/**
 * @brief Copy HTTP/3 tunables from one context into another fresh context.
 * @param dst Destination runtime context.
 * @param src Source template context.
 */
static void cwist_multiport_h3_copy_tunables(cwist_http3_context *dst,
                                             const cwist_http3_context *src) {
    if (!dst || !src) return;
    dst->push_enabled = src->push_enabled;
    dst->early_data_enabled = src->early_data_enabled;
    dst->allow_migration = src->allow_migration;
    dst->datagram_enabled = src->datagram_enabled;
    dst->datagram_cb = src->datagram_cb;
    dst->datagram_user_ctx = src->datagram_user_ctx;
    dst->datagram_conn_cb = src->datagram_conn_cb;
    dst->datagram_conn_user_ctx = src->datagram_conn_user_ctx;
    dst->wt_handler = src->wt_handler;
    dst->idle_timeout_ms = src->idle_timeout_ms;
    dst->handshake_timeout_ms = src->handshake_timeout_ms;
    dst->ping_period_ms = src->ping_period_ms;
    dst->noprogress_timeout_ms = src->noprogress_timeout_ms;
}

#ifdef CWIST_HTTP3
/**
 * @brief Create a fresh HTTP/3 context for one multiport UDP listener.
 * @param app Application whose protocol settings should be copied.
 * @param out Receives the newly allocated HTTP/3 context.
 * @return Tagged CWIST error describing success or failure.
 */
static cwist_error_t cwist_multiport_h3_context_create(cwist_app *app, cwist_http3_context **out) {
    cwist_error_t err = make_error(CWIST_ERR_INT16);
    if (!app || !out) {
        err.error.err_i16 = -1;
        return err;
    }
    *out = NULL;

    if (app->use_https3) {
        if (!app->cert_path || !app->key_path) {
            err.error.err_i16 = -1;
            return err;
        }
        err = cwist_http3_init_context(out, app->cert_path, app->key_path);
    } else if (app->use_http3) {
        err = cwist_http3_init_context_ephemeral(out);
    } else {
        err.error.err_i16 = 0;
        return err;
    }

    if (cwist_error_is_ok(&err) && *out) {
        if (app->h3_ctx) {
            cwist_multiport_h3_copy_tunables(*out, app->h3_ctx);
        }
        if (cwist_app_apply_pqc_to_http3_ctx(app, *out) != 0) {
            cwist_http3_destroy_context(*out);
            *out = NULL;
            err.error.err_i16 = CWIST_FAILURE;
        }
    }
    return err;
}

/**
 * @brief Bind a UDP socket for one HTTP/3 multiport listener.
 * @param port UDP port to bind.
 * @return UDP socket fd on success, or -1 on failure.
 */
static int cwist_multiport_bind_udp(unsigned short port) {
    int udp_fd = socket(AF_INET6, SOCK_DGRAM, 0);
    if (udp_fd < 0) return -1;

    struct sockaddr_in6 udp_addr;
    memset(&udp_addr, 0, sizeof(udp_addr));
    udp_addr.sin6_family = AF_INET6;
    udp_addr.sin6_addr = in6addr_any;
    udp_addr.sin6_port = htons(port);

    int opt = 1;
    setsockopt(udp_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
    opt = 0;
    setsockopt(udp_fd, IPPROTO_IPV6, IPV6_V6ONLY, &opt, sizeof(opt));
    opt = 1;
#ifdef SO_REUSEPORT
    if (cwist_reuseport_enabled()) {
        setsockopt(udp_fd, SOL_SOCKET, SO_REUSEPORT, &opt, sizeof(opt));
    }
#endif
    int rcvbuf = 2 * 1024 * 1024;
    int sndbuf = 2 * 1024 * 1024;
    setsockopt(udp_fd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf));
    setsockopt(udp_fd, SOL_SOCKET, SO_SNDBUF, &sndbuf, sizeof(sndbuf));

    if (bind(udp_fd, (struct sockaddr *)&udp_addr, sizeof(udp_addr)) != 0) {
        close(udp_fd);
        return -1;
    }
    return udp_fd;
}

/**
 * @brief Run one HTTP/3 multiport listener thread.
 * @param arg Pointer to cwist_multiport_h3_listener.
 * @return Always NULL.
 */
static void *cwist_multiport_h3_thread(void *arg) {
    cwist_multiport_h3_listener *listener = (cwist_multiport_h3_listener *)arg;
    if (!listener || !listener->ctx || !listener->app) return NULL;
    cwist_http3_server_loop(listener->udp_fd, listener->ctx, static_http3_route_bridge,
                            listener->app);
    listener->running = false;
    return NULL;
}
#endif /* CWIST_HTTP3 (multiport fan-out context, UDP bind, listener thread) */

/**
 * @brief Start one HTTP/3 UDP fan-out listener for a bound port.
 * @param group Multiport group that owns the listener slot.
 * @param app Application assigned to the port.
 * @param port UDP/TCP port number.
 * @return 0 on success, or -1 on failure.
 */
static int cwist_multiport_h3_start_one(cwist_multiport_group *group, cwist_app *app,
                                        unsigned short port) {
#ifdef CWIST_HTTP3
    if (!group || !app || (!app->use_http3 && !app->use_https3)) return 0;
    if (group->h3_listener_count >= CWIST_MULTIPORT_MAX_PORTS) return -1;

    cwist_multiport_h3_listener *listener = &group->h3_listeners[group->h3_listener_count];
    memset(listener, 0, sizeof(*listener));
    listener->port = port;
    listener->udp_fd = -1;
    listener->app = app;

    cwist_error_t err = cwist_multiport_h3_context_create(app, &listener->ctx);
    bool ctx_ok = cwist_error_is_ok(&err) && listener->ctx != NULL;
    cwist_error_dispose(&err);
    if (!ctx_ok) {
        if (listener->ctx) {
            cwist_http3_destroy_context(listener->ctx);
            listener->ctx = NULL;
        }
        return -1;
    }

    listener->udp_fd = cwist_multiport_bind_udp(port);
    if (listener->udp_fd < 0) {
        cwist_http3_destroy_context(listener->ctx);
        listener->ctx = NULL;
        return -1;
    }

    if (pthread_create(&listener->thread, NULL, cwist_multiport_h3_thread, listener) != 0) {
        close(listener->udp_fd);
        listener->udp_fd = -1;
        cwist_http3_destroy_context(listener->ctx);
        listener->ctx = NULL;
        return -1;
    }

    listener->thread_started = true;
    listener->running = true;
    pthread_mutex_lock(&g_cwist_multiport_groups_mu);
    group->h3_listener_count++;
    pthread_mutex_unlock(&g_cwist_multiport_groups_mu);
    if (__atomic_load_n(&g_cwist_udp_fd, __ATOMIC_SEQ_CST) < 0) {
        __atomic_store_n(&g_cwist_udp_fd, listener->udp_fd, __ATOMIC_SEQ_CST);
    }
    printf("CWIST multiport HTTP/3 fan-out listening on UDP port %hu\n", port);
#else
    /* HTTP/3 compiled out (CWIST_HTTP3=0): no fan-out listeners to start. */
    (void)group;
    (void)app;
    (void)port;
#endif
    return 0;
}

/**
 * @brief Start HTTP/3 UDP fan-out listeners for every bound multiport app.
 * @param group Multiport group.
 * @param root Root application.
 * @param bind_ports Bound TCP port list.
 * @param port_count Number of entries in bind_ports.
 * @return 0 on success, or -1 on any listener failure.
 */
static int cwist_multiport_h3_start_all(cwist_multiport_group *group, cwist_app *root,
                                        const unsigned short *bind_ports, size_t port_count) {
    if (!group || !root || !bind_ports) return -1;
    cwist_multiport_h3_stop_group(group);
    for (size_t i = 0; i < port_count; i++) {
        cwist_app *port_app = cwist_multiport_bound_app(group, root, bind_ports[i]);
        if (cwist_multiport_h3_start_one(group, port_app, bind_ports[i]) != 0) {
            cwist_multiport_h3_stop_group(group);
            return -1;
        }
    }
    return 0;
}

/**
 * @brief Validate protocol combinations for a port-bound application.
 * @param app Application assigned to the port.
 * @param port Port number used for diagnostics.
 * @return 0 when valid, or -1 when invalid.
 */
static int cwist_multiport_validate_port_app(cwist_app *app, unsigned short port) {
    if (!app) return -1;
    if (app_config_has_null_middleware(app)) {
        fprintf(stderr, "Port %hu invalid: cwist_app_use() was given a NULL middleware.\n",
                port);
        return -1;
    }
    if (app->use_ssl && app->use_http2) {
        fprintf(stderr, "Port %hu invalid: cleartext HTTP/2 cannot share a TLS listener.\n", port);
        return -1;
    }
    if (!app->use_ssl && app->use_https2) {
        fprintf(stderr, "Port %hu invalid: HTTPS/2 requires cwist_app_use_https.\n", port);
        return -1;
    }
    if (app->use_ssl && !app->ssl_ctx) {
        fprintf(stderr, "Port %hu invalid: SSL enabled but context not initialized.\n", port);
        return -1;
    }
    if (app->use_http3 && app->use_https3) {
        fprintf(stderr,
                "Port %hu invalid: ephemeral HTTP/3 and TLS HTTP/3 cannot both be enabled.\n",
                port);
        return -1;
    }
    if (app->use_https3 && (!app->cert_path || !app->key_path)) {
        fprintf(stderr, "Port %hu invalid: HTTPS/3 requires certificate and key paths.\n", port);
        return -1;
    }
    return 0;
}

/**
 * @brief Check whether any bound app needs the HTTPS worker pool.
 * @param group Multiport group.
 * @param root Root application.
 * @param bind_ports Bound port list.
 * @param port_count Number of entries in bind_ports.
 * @return true when at least one assigned app uses TLS over TCP.
 */
static bool cwist_multiport_needs_https_pool(cwist_multiport_group *group, cwist_app *root,
                                             const unsigned short *bind_ports, size_t port_count) {
    for (size_t i = 0; i < port_count; i++) {
        cwist_app *port_app = cwist_multiport_bound_app(group, root, bind_ports[i]);
        /* TLS, or cleartext HTTP/2, which the HTTPS pool serves too. */
        if (port_app && (port_app->use_ssl || port_app->use_http2)) return true;
    }
    return false;
}

/**
 * @brief Facade listener that serves one cwist_app over multiple TCP ports.
 *
 * The additional ports are counted in cwist_multiport_t so callers can pass a
 * normal C array through cwist_create_multiport().
 */
static int cwist_app_multiport_serve(cwist_app **app_ref, unsigned short public_port,
                                     cwist_multiport_t ports) {
    cwist_app_tune_system();

    cwist_app *app = app_ref ? *app_ref : NULL;
    if (!app || public_port == 0 || !ports.valid) return -1;
    app->port = public_port;

    cwist_multiport_group *group = cwist_multiport_get_group(app);
    if (!group) return -1;
    group->public_port = public_port;

    for (cwist_multiport_slot *slot = group->slots; slot; slot = slot->next) {
        if (slot->detached && slot->port == public_port) {
            fprintf(stderr, "cwist_multiport_get_app cannot detach the public/default port %hu.\n",
                    public_port);
            return -1;
        }
        if (slot->detached && !cwist_multiport_contains(ports, slot->port)) {
            fprintf(
                stderr,
                "Detached multiport sub-app port %hu is not present in the multiport descriptor.\n",
                slot->port);
            return -1;
        }
    }

    if (app->use_ssl && app->use_http2) {
        fprintf(stderr,
                "Assertion failed: Cannot use cleartext HTTP/2 and HTTPS on the same port.\n");
        return -1;
    }
    if (!app->use_ssl && app->use_https2) {
        fprintf(
            stderr,
            "Assertion failed: Cannot use HTTPS/2 without configuring SSL via cwist_app_use_https.\n");
        return -1;
    }
    if (app->use_ssl && !app->ssl_ctx) {
        fprintf(stderr, "SSL enabled but context not initialized.\n");
        return -1;
    }

    unsigned short bind_ports[CWIST_MULTIPORT_MAX_PORTS];
    size_t port_count = 0;
    if (cwist_multiport_add_port(bind_ports, &port_count, public_port) != 0) {
        return -1;
    }
    for (size_t i = 0; i < ports.count; i++) {
        if (cwist_multiport_add_port(bind_ports, &port_count, ports.ports[i]) != 0) {
            fprintf(stderr, "cwist_app_multiport supports up to %d total ports.\n",
                    CWIST_MULTIPORT_MAX_PORTS);
            return -1;
        }
    }

    for (size_t i = 0; i < port_count; i++) {
        cwist_app *port_app = cwist_multiport_bound_app(group, app, bind_ports[i]);
        if (cwist_multiport_validate_port_app(port_app, bind_ports[i]) != 0) {
            return -1;
        }
    }
    bool needs_https_pool = cwist_multiport_needs_https_pool(group, app, bind_ports, port_count);

    struct pollfd pfds[CWIST_MULTIPORT_MAX_PORTS];
    for (size_t i = 0; i < port_count; i++) {
        pfds[i].fd = -1;
        pfds[i].events = POLLIN;
        pfds[i].revents = 0;
    }

    for (size_t i = 0; i < port_count; i++) {
        struct sockaddr_storage addr;
        int fd = cwist_app_make_socket(&addr, "0.0.0.0", bind_ports[i], 32768);
        if (fd < 0) {
            perror("Failed to bind multiport listener");
            cwist_multiport_close_all(pfds, i);
            return -1;
        }
        if (cwist_multiport_set_nonblocking(fd) != 0) {
            perror("Failed to set multiport listener non-blocking");
            close(fd);
            cwist_multiport_close_all(pfds, i);
            return -1;
        }
        pfds[i].fd = fd;
        printf("CWIST multiport facade listening on TCP port %hu\n", bind_ports[i]);
    }

    if (cwist_multiport_h3_start_all(group, app, bind_ports, port_count) != 0) {
        fprintf(stderr, "Failed to initialize multiport HTTP/3 fan-out.\n");
        cwist_multiport_close_all(pfds, port_count);
        return -1;
    }

    if (needs_https_pool && https_pool_init() != 0) {
        fprintf(stderr, "Failed to initialize HTTPS worker pool.\n");
        cwist_multiport_h3_stop_group(group);
        cwist_multiport_close_all(pfds, port_count);
        return -1;
    }

    if (!app->mem_manager) {
        cwist_mem_init(app);
    }
    if (app->mem_manager &&
        !__atomic_load_n(&app->mem_manager->watcher_running, __ATOMIC_ACQUIRE)) {
        __atomic_store_n(&app->mem_manager->watcher_running, true, __ATOMIC_RELEASE);
        if (pthread_create(&app->mem_manager->watcher_thread, NULL, cwist_mem_watcher, app) != 0) {
            __atomic_store_n(&app->mem_manager->watcher_running, false, __ATOMIC_RELEASE);
            app->mem_manager->watcher_thread = 0;
        }
    }

    __atomic_store_n(&g_cwist_listen_fd, pfds[0].fd, __ATOMIC_SEQ_CST);
    printf("CWIST App running on %zu TCP ports via multiport facade (SSL: %s)\n", port_count,
           app->use_ssl ? "On" : "Off");

    while (atomic_load(&g_cwist_running)) {
        int ready = poll(pfds, (nfds_t)port_count, 1000);
        if (ready < 0) {
            if (errno == EINTR) continue;
            perror("cwist_app_multiport poll");
            break;
        }
        if (ready == 0) {
            cwist_multiport_reap_clear_clients(false);
            continue;
        }

        for (size_t i = 0; i < port_count; i++) {
            if (!(pfds[i].revents & POLLIN)) continue;

            while (atomic_load(&g_cwist_running)) {
                struct sockaddr_in peer;
                socklen_t peer_len = sizeof(peer);
                int client_fd = accept(pfds[i].fd, (struct sockaddr *)&peer, &peer_len);
                if (client_fd < 0) {
                    int accept_err = errno;
                    if (accept_err == EAGAIN || accept_err == EWOULDBLOCK || accept_err == EINTR)
                        break;
                    if (accept_err == EBADF || accept_err == EINVAL || accept_err == ENOTSOCK) {
                        atomic_store(&g_cwist_running, 0);
                        break;
                    }
                    if (cwist_multiport_accept_backoff(accept_err)) break;
                    continue;
                }

                /* The listeners are non-blocking. On macOS and the BSDs an
                 * accepted socket inherits that, and the blocking handlers
                 * below would end the connection on the first EAGAIN, before
                 * the request arrived. Linux never inherits it. */
                int client_fl = fcntl(client_fd, F_GETFL, 0);
                if (client_fl >= 0 && (client_fl & O_NONBLOCK))
                    fcntl(client_fd, F_SETFL, client_fl & ~O_NONBLOCK);

                int nodelay = 1;
                setsockopt(client_fd, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));

                cwist_app *port_app = cwist_multiport_bound_app(group, app, bind_ports[i]);
                if (port_app->use_ssl) {
                    https_pool_submit(client_fd, port_app->ssl_ctx, static_ssl_handler, port_app);
                } else {
                    cwist_multiport_start_clear_client(client_fd, port_app);
                }
            }
        }
        cwist_multiport_reap_clear_clients(false);
    }

    /* cwist_shutdown_request() takes g_cwist_listen_fd and closes it. Take
     * it back here first: if shutdown already closed pfds[0].fd, that number
     * may belong to a file another thread opened since, so it must not be
     * closed (or polled) again below. */
    if (__atomic_exchange_n(&g_cwist_listen_fd, -1, __ATOMIC_SEQ_CST) != pfds[0].fd) {
        pfds[0].fd = -1;
    }
    cwist_multiport_reap_clear_clients(true);
    if (needs_https_pool) {
        https_pool_destroy();
    }
    cwist_multiport_h3_stop_group(group);
    cwist_multiport_close_all(pfds, port_count);
    __atomic_store_n(&g_cwist_udp_fd, -1, __ATOMIC_SEQ_CST);

    if (app->mem_manager) {
        __atomic_store_n(&app->mem_manager->watcher_running, false, __ATOMIC_RELEASE);
        if (app->mem_manager->watcher_thread) {
            pthread_join(app->mem_manager->watcher_thread, NULL);
            app->mem_manager->watcher_thread = 0;
        }
    }

    printf("[CWIST] Multiport facade shutdown complete.\n");
    return 0;
}

int cwist_app_multiport(cwist_app **app_ref, unsigned short public_port, cwist_multiport_t ports) {
    signal(SIGPIPE, SIG_IGN);
    cwist_shutdown_install_handlers();
    int rc = cwist_app_multiport_serve(app_ref, public_port, ports);
    cwist_shutdown_restore_handlers();
    return rc;
}
#endif /* __EMSCRIPTEN__ (multiport) */

#if defined(CWIST_PLATFORM_HOSTED)
struct h3_thread_payload {
    int udp_fd;
    cwist_app *app;
};

static void *h3_server_thread_func(void *arg) {
#ifdef CWIST_HTTP3
    struct h3_thread_payload *payload = arg;
    cwist_http3_server_loop(payload->udp_fd, payload->app->h3_ctx, static_http3_route_bridge,
                            payload->app);
    free(payload);
#else
    /* HTTP/3 compiled out (CWIST_HTTP3=0). */
    (void)arg;
#endif
    return NULL;
}
#endif /* __EMSCRIPTEN__ */

/**
 * @brief Apply a CWIST_PROFILE preset before the per-variable env reads in
 * cwist_app_listen().  Each setenv() call uses overwrite=0 so any variable
 * already present in the caller's environment takes precedence.
 *
 * Profiles:
 *   performance - maximize request throughput: C1M enabled, glibc arena cap,
 *                 tighter reactor drain chunk (8 events between post drains),
 *                 larger per-turn HTTP batch so a hot connection yields less.
 *   lowmem      - minimize resident memory: C1M enabled, glibc arena capped,
 *                 worker count capped at 2 so total RSS scales with fewer
 *                 processes (throughput trades off against memory).
 *   lowlat      - minimize per-request latency: classic thread-pool mode,
 *                 sub-millisecond median at moderate concurrency.
 *   default     - C1M enabled with reactor drain chunk 8; also applied when
 *                 CWIST_PROFILE is unset, so the built-in app baseline uses
 *                 the tighter drain chunk instead of the reactor's 64-event
 *                 fallback. Explicit env vars still win (overwrite=0).
 */
void cwist_apply_profile(void) {
    const char *profile = getenv("CWIST_PROFILE");
    if (!profile || profile[0] == '\0' || strcmp(profile, "default") == 0) {
        setenv("CWIST_C1M_MODE", "1", 0);
        setenv("CWIST_REACTOR_DRAIN_CHUNK", "8", 0);
        return;
    }

    if (strcmp(profile, "performance") == 0) {
        setenv("CWIST_C1M_MODE", "1", 0);
        setenv("CWIST_MALLOC_ARENA_MAX", "1", 0);
        setenv("CWIST_REACTOR_DRAIN_CHUNK", "8", 0);
        setenv("CWIST_HTTP_BATCH", "64", 0);
        printf("[CWIST] profile: performance\n");
    } else if (strcmp(profile, "lowmem") == 0) {
        setenv("CWIST_C1M_MODE", "1", 0);
        setenv("CWIST_MALLOC_ARENA_MAX", "1", 0);
        setenv("CWIST_WORKERS", "2", 0);
        printf("[CWIST] profile: lowmem\n");
    } else if (strcmp(profile, "lowlat") == 0) {
        setenv("CWIST_C1M_MODE", "0", 0);
        printf("[CWIST] profile: lowlat\n");
    } else {
        fprintf(stderr, "[CWIST] unknown CWIST_PROFILE value \"%s\"; using defaults\n", profile);
        setenv("CWIST_C1M_MODE", "1", 0);
        setenv("CWIST_REACTOR_DRAIN_CHUNK", "8", 0);
    }
}

/**
 * @brief Initialize runtime services and enter the HTTP or HTTPS server loop.
 * @param app Application instance to run.
 * @param port TCP port to bind.
 * @return 0 on success, or -1 when initialization, bind, or worker shutdown fails.
 */
int cwist_app_listen(cwist_app *app, int port) {
    return cwist_app_listen_ex(app, port, 0, -1);
}

#if !defined(__EMSCRIPTEN__) && !defined(CWIST_PLATFORM_NO_SOCKETS)
static int app_listen_serve(cwist_app *app, int port, int workers_override, int c1m_override);
#endif

int cwist_app_listen_ex(cwist_app *app, int port, int workers_override, int c1m_override) {
#if defined(__EMSCRIPTEN__) || defined(CWIST_PLATFORM_NO_SOCKETS)
    (void)port;
    (void)workers_override;
    (void)c1m_override;
    if (app) app->port = port;
    return -1; /* WASM hosts drive requests through cwist_app_dispatch_memory() */
#else
#ifndef CWIST_PLATFORM_NO_PROC
    // Ignore SIGPIPE
    signal(SIGPIPE, SIG_IGN);
#endif
    /* SIGTERM/SIGINT request a graceful stop only while this server runs:
     * the caller's own handlers are back in place when it returns, on every
     * path (including in forked workers, which also return here). */
    cwist_shutdown_install_handlers();
    int rc = app_listen_serve(app, port, workers_override, c1m_override);
    cwist_shutdown_restore_handlers();
    return rc;
#endif
}

#if !defined(__EMSCRIPTEN__) && !defined(CWIST_PLATFORM_NO_SOCKETS)
/* Body of cwist_app_listen_ex() between installing and restoring the
 * shutdown signal handlers. */
static int app_listen_serve(cwist_app *app, int port, int workers_override, int c1m_override) {
    cwist_app_tune_system();
    cwist_apply_profile();
    if (!app) return -1;
    app->port = port;

    if (app_config_has_null_middleware(app)) {
        fprintf(stderr, "[CWIST] refusing to listen: cwist_app_use() was given a NULL "
                        "middleware, so a configured protection (auth, rate limit, ...) "
                        "is missing.\n");
        return -1;
    }

    // Validate protocol combinations for the same port
    if (app->use_ssl) {
        if (app->use_http2) {
            fprintf(stderr,
                    "[CWIST] Invalid protocol configuration: Cannot use cleartext HTTP/2 and HTTPS on the same port.\n");
            return -1;
        }
#ifdef CWIST_PLATFORM_NO_PROC
        fprintf(stderr, "TLS is not available on WASI (no BoringSSL); serve cleartext.\n");
        return -1;
#else
        if (!app->ssl_ctx) {
            fprintf(stderr, "SSL enabled but context not initialized.\n");
            return -1;
        }
#endif
    } else {
        if (app->use_https2) {
            fprintf(
                stderr,
                "[CWIST] Invalid protocol configuration: Cannot use HTTPS/2 without configuring SSL via cwist_app_use_https.\n");
            return -1;
        }
    }

    if (app->use_http3 && app->use_https3) {
        fprintf(
            stderr,
            "[CWIST] Invalid protocol configuration: Cannot use both ephemeral HTTP/3 and TLS HTTP/3 simultaneously on the same port.\n");
        return -1;
    }

    /* Create the shared TCP listen socket before forking workers.
     * With SO_REUSEPORT each worker process gets its own accept queue and the
     * kernel load-balances incoming connections.  Creating it here avoids the
     * previous anti-pattern where workers forked before binding and inherited
     * threads that do not exist in the child. */
    struct sockaddr_storage addr;
    int server_fd = cwist_app_make_socket(&addr, "0.0.0.0", port, 32768);
    if (server_fd < 0) {
        perror("Failed to bind port");
        return -1;
    }
    if (port == 0) {
        struct sockaddr_storage bound_addr;
        socklen_t bound_len = sizeof(bound_addr);
        if (getsockname(server_fd, (struct sockaddr *)&bound_addr, &bound_len) == 0) {
            if (bound_addr.ss_family == AF_INET) {
                port = ntohs(((struct sockaddr_in *)&bound_addr)->sin_port);
            } else if (bound_addr.ss_family == AF_INET6) {
                port = ntohs(((struct sockaddr_in6 *)&bound_addr)->sin6_port);
            }
            app->port = port;
        }
    }
    __atomic_store_n(&g_cwist_listen_fd, server_fd, __ATOMIC_SEQ_CST);

    /* Bind the HTTP/3 UDP socket before forking as well.  The thread that
     * services it is started per-process after the fork. */
    int udp_fd = -1;
#if defined(CWIST_HTTP3) && !defined(CWIST_PLATFORM_NO_PROC)
    if (app->h3_ctx && (app->use_http3 || app->use_https3)) {
        udp_fd = cwist_multiport_bind_udp(port);
        if (udp_fd < 0) perror("Failed to bind UDP port for HTTP/3");
    }
#endif

    // Fork worker processes before any threads are created.
    int workers = 1;
    const char *workers_env = getenv("CWIST_WORKERS");
    if (workers_override > 0) {
        workers = workers_override;
    } else if (workers_env) {
        if (strcmp(workers_env, "auto") == 0) {
            long cores = get_cpu_cores();
            workers = (cores > 0) ? (int)cores : 1;
        } else {
            char *end = NULL;
            long v = strtol(workers_env, &end, 10);
            workers = (end != workers_env && *end == '\0' && v >= 1 && v <= INT_MAX) ? (int)v : 1;
        }
    } else {
        // Default: one worker process per online core. PR #333 retuned this
        // to cores/3 citing a p99 win at moderate concurrency on a dedicated
        // 12-core box, but the retune failed the latency regression gate on
        // every CI run afterwards (5/5 runs across three CPU models, mean
        // latency 2-3x the same-CPU median; the 100 prior runs at
        // one-per-core had never failed). Local A/B on a 4-core taskset
        // emulation of the CI runner (wrk -t4 -c400, 10s after warmup):
        // 4 workers = 1.12ms mean / ~192k rps, 2 workers = 1.9-2.3ms mean /
        // ~205k rps - the retune buys ~5% throughput for ~1.8x mean latency
        // at high connection counts, and on shared CI vCPUs the latency cost
        // is larger still. CWIST's default profile is the ultra-low-latency
        // classic pool; deployments that prefer fewer, busier workers can
        // set CWIST_WORKERS explicitly.
        long cores = get_cpu_cores();
        workers = (cores > 0) ? (int)cores : 1;
    }
    if (workers < 1) workers = 1;

#if defined(__GLIBC__)
    /* Experimental (issue #25, ROADMAP.md v3.5): cap glibc's per-process
     * arena count before forking, so the setting is inherited by every
     * worker. mallopt() state is plain process memory, not something a
     * live fork() can "share back" afterward - COW means a child's first
     * write to any inherited page (which malloc always does) forks its own
     * private copy immediately, so there's no way to keep multiple
     * processes pointed at one mutable arena. What *is* achievable is
     * capping how many arenas each process can independently accumulate:
     * by default glibc lets internal thread contention grow up to
     * ncpus*8 arenas *per process* (each worker here forks before
     * creating its own watcher/HTTP-3 threads, so every worker can hit
     * that ceiling independently) - with N worker processes that's a
     * multiplicative blow-up, and each extra arena is its own mmap'd
     * region that adds directly to RSS. CWIST_MALLOC_ARENA_MAX=1 forces
     * every worker down to its single main arena regardless of how many
     * threads it spins up afterward. Unset by default: preserves today's
     * behavior exactly. Measured against the mimalloc A/B in that issue
     * and adopted (PR #35, merged) after winning on every metric - the CI
     * benchmark job keeps confirming that decision on every run, this is
     * not an open question anymore, just still opt-in rather than a
     * default so existing deployments' behavior never changes silently. */
    const char *arena_max_env = getenv("CWIST_MALLOC_ARENA_MAX");
    if (arena_max_env && arena_max_env[0]) {
        char *end = NULL;
        long arena_max = strtol(arena_max_env, &end, 10);
        if (end && *end == '\0' && arena_max >= 0 && arena_max <= INT_MAX) {
            mallopt(M_ARENA_MAX, (int)arena_max);
        }
    }
#endif

    /* Prime libttak's TSC calibration before forking workers. calibrate_tsc()
     * sleeps for 10 ms (timing.c) and is triggered lazily by the first
     * ttak_get_tick_count_ns() call - which used to arrive with the first
     * request's arena creation inside each worker process, adding ~10 ms to
     * that worker's first request. The calibrated g_tsc_freq_ghz/g_tsc_scale
     * globals are plain process memory, so fork children inherit the values
     * copy-on-write and never repeat the sleep. */
#ifndef CWIST_PLATFORM_NO_PROC
    (void)ttak_get_tick_count_ns();
#endif
    /* Create the shared metrics registry before forking, so all workers
     * count into one set of values (#1672). */
    (void)cwist_metrics_registry();

    bool is_worker_child = false;
    pid_t worker_pids[workers > 1 ? workers - 1 : 1];
    size_t worker_count = 0;
#ifndef CWIST_PLATFORM_NO_PROC
    int child_idx = 0;
    pid_t master_pid = getpid();
    for (int i = 1; i < workers; i++) {
        pid_t pid = fork();
        if (pid == 0) {
            is_worker_child = true;
            child_idx = i;
#if defined(__linux__)
            /* A worker must not outlive its master. The master stops its
             * workers on a graceful shutdown, but if it is killed outright
             * (SIGKILL, a crash) the workers would keep the port and serve
             * as orphans. Ask the kernel for a SIGTERM, which runs the same
             * graceful stop, when the master dies; check once in case it
             * died before the request took effect. */
            prctl(PR_SET_PDEATHSIG, SIGTERM);
            if (getppid() != master_pid) raise(SIGTERM);
#endif
            break;
        } else if (pid < 0) {
            perror("fork worker failed");
            break;
        } else {
            worker_pids[worker_count++] = pid;
        }
    }

#if defined(__linux__) && defined(_GNU_SOURCE)
    /* Keep each worker inside its inherited affinity mask (including sparse IDs). */
    if (workers > 1 && cwist_app_pin_worker((size_t)(is_worker_child ? child_idx : 0)) < 0) {
        /* On failure, retain the inherited mask rather than guessing a CPU ID. */
        perror("worker CPU affinity");
    }
#endif

    if (is_worker_child) {
        __atomic_store_n(&g_cwist_listen_fd, -1, __ATOMIC_SEQ_CST);
        close(server_fd);
        server_fd = cwist_app_make_socket(&addr, "0.0.0.0", port, 32768);
        if (server_fd < 0) {
            perror("Worker failed to bind port");
            if (udp_fd >= 0) {
                close(udp_fd);
                udp_fd = -1;
            }
            return -1;
        }
        __atomic_store_n(&g_cwist_listen_fd, server_fd, __ATOMIC_SEQ_CST);
        if (udp_fd >= 0) {
            close(udp_fd);
            udp_fd = -1;
        }
    }
#else
    (void)addr;
#endif /* __wasi__ (single process) */

    /* The static cache owns a libttak cleanup thread as well as the watcher.
     * Initialize it only after all worker forks so no child inherits mutexes
     * or a pthread handle whose owning thread exists only in the parent. */
#ifndef CWIST_PLATFORM_NO_PROC
    if (!app->mem_manager) {
        cwist_mem_init(app);
    }

    // Per-process threads start here.  Each worker gets its own watcher and
    // HTTP/3 thread, so fork-after-thread deadlock is avoided.
    if (app->mem_manager &&
        !__atomic_load_n(&app->mem_manager->watcher_running, __ATOMIC_ACQUIRE)) {
        __atomic_store_n(&app->mem_manager->watcher_running, true, __ATOMIC_RELEASE);
        if (pthread_create(&app->mem_manager->watcher_thread, NULL, cwist_mem_watcher, app) != 0) {
            __atomic_store_n(&app->mem_manager->watcher_running, false, __ATOMIC_RELEASE);
            app->mem_manager->watcher_thread = 0;
        }
    }

    pthread_t h3_tid = 0;
    bool h3_thread_started = false;
    if (udp_fd >= 0) {
        struct h3_thread_payload *h3_p = malloc(sizeof(*h3_p));
        if (h3_p) {
            h3_p->udp_fd = udp_fd;
            h3_p->app = app;
            if (pthread_create(&h3_tid, NULL, h3_server_thread_func, h3_p) == 0) {
                h3_thread_started = true;
                __atomic_store_n(&g_cwist_udp_fd, udp_fd, __ATOMIC_SEQ_CST);
                printf("HTTP/3 (QUIC) enabled on UDP port %d\n", port);
            } else {
                free(h3_p);
                close(udp_fd);
                udp_fd = -1;
            }
        } else {
            close(udp_fd);
            udp_fd = -1;
        }
    }

#endif /* __wasi__ (no static-cache thread, watcher, or H3 thread) */
    printf("CWIST App running on port %d (SSL: %s) [Event-driven, workers=%d, pid=%d]\n", port,
           app->use_ssl ? "On" : "Off", workers, (int)getpid());

    // Check config for non-blocking scale mode (default enabled)
    const char *c1m = getenv("CWIST_C1M_MODE");
#ifdef CWIST_PLATFORM_NO_PROC
    /* The C1M reactor is epoll/eventfd-based; WASI hosts run the blocking
     * accept loop instead. */
    bool use_c1m = false;
#else
    bool use_c1m = true;
#endif
    if (c1m_override < 0 && c1m) {
        if (c1m[0] == '0' || strcmp(c1m, "false") == 0) {
            use_c1m = false;
        }
    }
#ifndef CWIST_PLATFORM_NO_PROC
    if (c1m_override >= 0) use_c1m = c1m_override != 0;
#else
    (void)c1m_override;
#endif
    bool serve_failed = false;
    if (use_c1m) {
        cwist_async_server_loop(server_fd, app);
    } else {
#ifdef CWIST_PLATFORM_NO_PROC
        if (app->use_ssl) {
            fprintf(stderr, "TLS is not available on WASI (no BoringSSL); serve cleartext.\n");
            serve_failed = true;
        } else {
            /* Single-threaded host: no pool, no epoll - the blocking accept
             * fallback in cwist_http_server_loop() handles one connection at a
             * time, which is what a WASM socket grant can drive anyway. */
            cwist_server_config config = {
                .use_forking = false, .use_threading = false, .use_epoll = false};
            cwist_http_server_loop(server_fd, &config, cwist_app_http_handler, app);
        }
#else
        if (app->use_ssl) {
            if (!app->ssl_ctx) {
                fprintf(stderr, "SSL enabled but context not initialized.\n");
                serve_failed = true;
            } else {
                cwist_https_server_loop(server_fd, app->ssl_ctx, static_ssl_handler, app);
            }
        } else {
            cwist_server_config config = {
                .use_forking = false, .use_threading = true, .use_epoll = false};
            /* h2c sessions go to the HTTPS pool (#1584); without it they are
             * served on the classic pool thread. */
            bool h2c_pool = app->use_http2 && https_pool_init() == 0;
            cwist_http_server_loop(server_fd, &config, cwist_app_http_handler, app);
            if (h2c_pool) https_pool_destroy();
        }
#endif
    }

    /* Graceful shutdown cleanup */
    if (__atomic_exchange_n(&g_cwist_listen_fd, -1, __ATOMIC_SEQ_CST) == server_fd &&
        server_fd >= 0) {
        close(server_fd);
    }
    __atomic_store_n(&g_cwist_udp_fd, -1, __ATOMIC_SEQ_CST);
#if defined(CWIST_WS) && defined(CWIST_PLATFORM_HOSTED)
    /* Shut down and join all C1M blocking WebSocket threads before returning
     * so cwist_app_destroy() cannot free route user_ctx while handlers run. */
    app_ws_blocking_reap(app, true);
#endif

    if (app->h3_ctx) {
        __atomic_store_n(&app->h3_ctx->running, 0, __ATOMIC_RELEASE);
    }
#ifndef CWIST_PLATFORM_NO_PROC
    if (h3_thread_started) {
        pthread_join(h3_tid, NULL);
    }
    if (udp_fd >= 0) {
        close(udp_fd);
        udp_fd = -1;
    }
#endif

    if (app->mem_manager) {
        __atomic_store_n(&app->mem_manager->watcher_running, false, __ATOMIC_RELEASE);
#ifndef CWIST_PLATFORM_NO_PROC
        if (app->mem_manager->watcher_thread) {
            pthread_join(app->mem_manager->watcher_thread, NULL);
            app->mem_manager->watcher_thread = 0;
        }
#endif
    }

    /* Safety net after the real drain (async_server_drain() waited while the
     * worker reactors were still alive): the pools are torn down at this
     * point, so anything still counted here can only be a leftover the
     * teardown already released. Exit as soon as nothing remains instead of
     * sleeping out the timeout on every shutdown. */
    if ((is_worker_child || workers == 1) && g_cwist_drain_timeout_sec > 0) {
        for (int i = 0; i < g_cwist_drain_timeout_sec * 10; i++) {
            if (cwist_http_inflight_count() <= 0) break;
            usleep(100 * 1000);
        }
    }

    int worker_result = serve_failed ? -1 : 0;
    /* Parent process reaps worker children so they do not become zombies. */
#ifndef CWIST_PLATFORM_NO_PROC
    if (!is_worker_child && workers > 1) {
        /* SIGTERM is delivered to the supervisor only.  Ask every worker to
         * leave its inherited accept loop before waiting for it; otherwise a
         * supervisor shutdown can block indefinitely. */
        for (size_t i = 0; i < worker_count; i++) {
            kill(worker_pids[i], SIGTERM);
        }
        for (size_t i = 0; i < worker_count; i++) {
            int status;
            pid_t reaped;
            do {
                reaped = waitpid(worker_pids[i], &status, 0);
            } while (reaped < 0 && errno == EINTR);
            if (reaped < 0) {
                perror("waitpid worker");
                worker_result = -1;
            } else if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
                fprintf(stderr, "Worker %d exited abnormally (status=%d)\n", (int)worker_pids[i],
                        status);
                worker_result = -1;
            }
        }
    }
#else
    (void)worker_pids;
    (void)worker_count;
#endif /* __wasi__ (no child processes) */

    printf("[CWIST] Shutdown complete.\n");

    return worker_result;
}
#endif

typedef struct {
    char *json_path;
} cwist_swagger_ctx_t;

static void cwist_swagger_ctx_destroy(void *ctx) {
    cwist_swagger_ctx_t *sctx = (cwist_swagger_ctx_t *)ctx;
    if (!sctx) return;
    cwist_free(sctx->json_path);
    cwist_free(sctx);
}

static void cwist_swagger_html_handler(cwist_http_request *req, cwist_http_response *res) {
    (void)req;
    static const char html[] =
        "<!DOCTYPE html>\n<html>\n<head>\n"
        "<title>CWIST Swagger UI</title>\n"
        "<link rel=\"stylesheet\" "
        "href=\"https://unpkg.com/swagger-ui-dist@5.17.14/swagger-ui.css\" "
        "crossorigin=\"anonymous\" referrerpolicy=\"no-referrer\" />\n"
        "</head>\n<body>\n"
        "<div id=\"swagger-ui\"></div>\n"
        "<script src=\"https://unpkg.com/swagger-ui-dist@5.17.14/swagger-ui-bundle.js\" "
        "crossorigin=\"anonymous\" referrerpolicy=\"no-referrer\"></script>\n"
        "<script>\n"
        "window.onload = () => {\n"
        "  SwaggerUIBundle({\n"
        "    url: '/openapi.json',\n"
        "    dom_id: '#swagger-ui',\n"
        "  });\n"
        "};\n"
        "</script>\n"
        "</body>\n</html>\n";
    cwist_error_t body_err = cwist_sstring_assign(res->body, (char *)html);
    if (!cwist_error_is_ok(&body_err)) {
        cwist_error_dispose(&body_err);
        res->status_code = CWIST_HTTP_INTERNAL_ERROR;
        return;
    }
    cwist_error_dispose(&body_err);
    cwist_error_t header_err =
        cwist_http_header_add(&res->headers, "Content-Type", "text/html; charset=utf-8");
    if (!cwist_error_is_ok(&header_err)) {
        cwist_error_dispose(&header_err);
        res->status_code = CWIST_HTTP_INTERNAL_ERROR;
        return;
    }
    cwist_error_dispose(&header_err);
    res->status_code = CWIST_HTTP_OK;
}

static void cwist_swagger_json_handler(void *user_ctx, cwist_http_request *req,
                                       cwist_http_response *res) {
    (void)req;
    const cwist_swagger_ctx_t *sctx = (const cwist_swagger_ctx_t *)user_ctx;
    const char *path = (sctx && sctx->json_path) ? sctx->json_path : "openapi.json";
    FILE *f = fopen(path, "rb");
    if (!f) {
        res->status_code = 404;
        cwist_sstring_assign(res->body, (char *)"{\"error\":\"openapi.json not found\"}");
        cwist_http_header_add(&res->headers, "Content-Type", "application/json");
        return;
    }
    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        goto server_error;
    }
    long sz = ftell(f);
    if (sz < 0 || (unsigned long)sz > (unsigned long)SIZE_MAX - 1 ||
        fseek(f, 0, SEEK_SET) != 0) {
        fclose(f);
        goto server_error;
    }
    char *buf = (char *)cwist_alloc((size_t)sz + 1);
    if (!buf) {
        fclose(f);
        goto server_error;
    }
    size_t rd = fread(buf, 1, (size_t)sz, f);
    fclose(f);
    if (rd != (size_t)sz) {
        cwist_free(buf);
        goto server_error;
    }
    buf[rd] = '\0';
    cwist_error_t body_err = cwist_sstring_assign(res->body, buf);
    cwist_free(buf);
    if (!cwist_error_is_ok(&body_err)) {
        cwist_error_dispose(&body_err);
        goto server_error;
    }
    cwist_error_dispose(&body_err);
    cwist_error_t header_err = cwist_http_header_add(&res->headers, "Content-Type", "application/json");
    if (!cwist_error_is_ok(&header_err)) {
        cwist_error_dispose(&header_err);
        goto server_error;
    }
    cwist_error_dispose(&header_err);
    return;

server_error:
    res->status_code = CWIST_HTTP_INTERNAL_ERROR;
}

void cwist_app_enable_swagger(cwist_app *app, const char *mount_path,
                              const char *openapi_json_path) {
    if (!app) return;
    if (openapi_json_path && strnlen(openapi_json_path, PATH_MAX) >= PATH_MAX) {
        fprintf(stderr, "[CWIST] Swagger openapi_json_path exceeds PATH_MAX.\n");
        return;
    }
    const char *mp = mount_path ? mount_path : "/docs";
    cwist_app_get(app, mp, cwist_swagger_html_handler);

    /* Preserve an existing /openapi.json route (e.g. from cwist_app_enable_openapi()). */
    if (cwist_route_table_lookup(app->router, CWIST_HTTP_GET, "/openapi.json") != NULL) {
        return;
    }
    if (!openapi_json_path) {
        /* When no static spec path is given, reuse the dynamic OpenAPI handler. */
        cwist_app_enable_openapi(app, "/openapi.json", NULL);
        return;
    }

    cwist_swagger_ctx_t *sctx = (cwist_swagger_ctx_t *)cwist_alloc(sizeof(*sctx));
    if (!sctx) return;
    sctx->json_path = cwist_strdup(openapi_json_path);
    if (!sctx->json_path) {
        cwist_free(sctx);
        return;
    }
    if (cwist_full_gc_enabled()) {
        cwist_gc_scope_disown(sctx);
        cwist_gc_scope_disown(sctx->json_path);
    }
    /* cwist_app_get_ex() invokes cwist_swagger_ctx_destroy() on failure. */
    cwist_error_t err = cwist_app_get_ex(app, "/openapi.json", cwist_swagger_json_handler, sctx,
                                         cwist_swagger_ctx_destroy);
    cwist_error_dispose(&err);
}
