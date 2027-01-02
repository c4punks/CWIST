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
#include "app_internal.h"

#if defined(CWIST_PLATFORM_HOSTED)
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
bool cwist_app_priv_prepare_static(cwist_app *app, cwist_http_request *req,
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
 * cwist_app_priv_static_handler(). A symlinked regular file is still scanned; loading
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
void cwist_app_priv_mem_init(cwist_app *app) {
    if (!app || !app->static_dirs) return;

    cwist_static_cache_t *cache = cwist_alloc(sizeof(*cache));
    if (cache) {
        memset(cache, 0, sizeof(*cache));
        if (cwist_full_gc_enabled()) cwist_gc_scope_disown(cache);
    }
    app->mem_manager = cache ? &cache->pub : NULL;
    if (!app->mem_manager) {
        /* The server keeps running (#341), but static files are only ever
         * served from this cache: without it cwist_app_priv_static_handler() answers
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
/* noinline: inlined into cwist_app_priv_mem_watcher(), GCC with -fsanitize=address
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
void *cwist_app_priv_mem_watcher(void *arg) {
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

char *cwist_app_priv_normalize_prefix(const char *prefix) {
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

char *cwist_app_priv_normalize_directory(const char *directory) {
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

void cwist_app_priv_static_handler(cwist_http_request *req, cwist_http_response *res) {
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
