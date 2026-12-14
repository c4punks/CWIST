/**
 * @file big_dumb_reply.h
 * @brief Auto-Caching Layer for repetitive requests.
 */

#ifndef __CWIST_BIG_DUMB_REPLY_H__
#define __CWIST_BIG_DUMB_REPLY_H__

#include <cwist/core/sstring/sstring.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdatomic.h>
#include <time.h>
#include <pthread.h>

/**
 * @brief Refcount-free cached response blob, reclaimed via libttak EBR.
 *
 * Readers hold the blob between cwist_bdr_get_pinned() and
 * cwist_bdr_unpin(); writers replace it with a single atomic exchange and
 * retire the predecessor across an epoch boundary, so a swapped-out blob is
 * never freed while a reader still serves it.  @p mem is the backing
 * allocation released with @p free_fn (cwist_free for internally learned
 * blobs, a user-supplied releaser for callback-provided buffers).
 */
typedef struct bdr_blob_t {
    void *mem;               ///< Backing allocation (this object for learned blobs).
    void (*free_fn)(void *); ///< Releaser for @p mem.
    size_t len;              ///< Length of @p data in bytes.
    const unsigned char *data; ///< Serialized HTTP response (headers + body).
} bdr_blob_t;

/**
 * @brief Revalidation callback attached to a cache entry.
 *
 * Invoked on cache hits for entries registered through
 * cwist_bdr_put_revalidatable().  Return false to keep serving the cached
 * blob.  Return true when the underlying value changed: @p *out_data must
 * then point to the freshly serialized response (ownership moves to the
 * cache — zero copy, only the pointer is swung), @p *out_len to its length,
 * and @p *out_free to the releaser for that buffer (NULL means cwist_free).
 */
typedef bool (*cwist_bdr_revalidate_fn)(void *arg, void **out_data, size_t *out_len,
                                        void (**out_free)(void *));

/**
 * @brief Big Dumb Reply Entry.
 * Holds an atomically swappable cached response blob.
 */
typedef struct bdr_entry_t {
    uint64_t request_hash;            ///< Key: SipHash(Method + Path)

    _Atomic uint64_t response_hash;   ///< Hash of the response content (stability check)
    _Atomic bool is_stable;           ///< True once the response proved stable
    _Atomic bool retired;             ///< Unlinked by the janitor; walkers skip it

    _Atomic(bdr_blob_t *) blob;       ///< Currently published response blob

    _Atomic uint64_t hits;            ///< Hit count (approximate, relaxed)
    _Atomic int64_t created_at;       ///< Creation timestamp (time_t)

    cwist_bdr_revalidate_fn revalidate; ///< Optional hit-time refresh hook
    void *revalidate_arg;               ///< Opaque argument for the hook

    _Atomic(struct bdr_entry_t *) next; ///< Immutable after publication
    struct bdr_entry_t *retire_next;  ///< Unused (kept for layout); always NULL
} bdr_entry_t;

/**
 * @brief Per-connection cursor that turns repeated hits of the same route
 * into a content-compare instead of a SipHash + bucket walk.
 *
 * Keep-alive clients overwhelmingly repeat the same few routes; the cursor
 * remembers the last served entry and its path, so the next lookup on the
 * same connection only memcmps the path (usually a handful of bytes) and
 * re-validates the entry state under the EBR epoch exactly like a full
 * lookup.  It holds no ownership: an evicted entry may already be freed, so
 * the remembered pointer is only dereferenced after it is found linked in
 * its bucket, and every use re-checks retirement/stability.  A stale cursor
 * degrades to a normal lookup, never to a wrong serve.
 *
 * Embed by value (zero-initialized) in per-connection state.
 */
#define CWIST_BDR_CURSOR_PATH_MAX 128
typedef struct cwist_bdr_cursor {
    bdr_entry_t *entry;   ///< Last served entry (not owned; validated per use)
    uint64_t req_hash;    ///< request_hash of @p entry
    size_t path_len;      ///< Length of @p path
    char path[CWIST_BDR_CURSOR_PATH_MAX]; ///< Last served path bytes
} cwist_bdr_cursor_t;

/**
 * @brief Big Dumb Reply Context.
 * Lock-free read/learn paths; the mutex only serializes janitor work
 * (sweep/trim/disk spill) and the disk-fallback path.
 */
typedef struct cwist_bdr_t {
    pthread_mutex_t lock;      ///< Serializes janitor and disk-mode operations.
    _Atomic(bdr_entry_t *) *buckets; ///< Hash buckets
    size_t bucket_count;       ///< Number of buckets

    /// Learning configuration parameters.
    int hit_threshold;         ///< (Unused) Hits before caching
    int latency_threshold_ms;  ///< Latency threshold to trigger caching

    _Atomic size_t current_bytes;    ///< Bytes held: blobs plus entry headers and keys
    size_t max_bytes;                ///< Soft limit for current_bytes
    time_t max_entry_age_sec;        ///< TTL for cached replies (0 = no TTL)
    uint64_t revalidate_hits;        ///< Force refresh after this many hits
    size_t gc_cursor;                ///< Round-robin sweep cursor

    _Atomic uint64_t put_count;      ///< Learn-path calls; drives janitor cadence
    bdr_entry_t *retired_entries;    ///< Unused (kept for layout); always NULL

    /// Fallback disk database mode.
    struct sqlite3 *disk_db;   ///< Unused (kept for layout); always NULL
    _Atomic bool is_disk_mode; ///< Unused (kept for layout); always false
} cwist_bdr_t;

/**
 * @brief Creates a BDR context.
 */
cwist_bdr_t *cwist_bdr_create(void);

/**
 * @brief Destroys a BDR context and frees all cached blobs.
 */
void cwist_bdr_destroy(cwist_bdr_t *bdr);

/**
 * @brief Try to find a cached response.
 * @param bdr Context.
 * @param method HTTP Method (only GET supported).
 * @param path Request path.
 * @param out_len [out] Length of the found blob.
 * @return Pointer to the blob if found, NULL otherwise.
 *
 * @note Legacy convenience wrapper: the returned pointer is not protected
 * against concurrent replacement.  New code that serves the blob should use
 * cwist_bdr_get_pinned()/cwist_bdr_unpin().
 */
const void *cwist_bdr_get(cwist_bdr_t *bdr, const char *method, const char *path, size_t *out_len);

/**
 * @brief Find a cached response and pin it for the duration of the serve.
 *
 * The pin is an EBR epoch: the blob stays valid until cwist_bdr_unpin(),
 * even if a concurrent learn or revalidation swaps it out.  Runs the
 * entry's revalidation hook first when one is registered.
 *
 * @param bdr Context.
 * @param method HTTP Method (only GET supported).
 * @param path Request path.
 * @param out_len [out] Length of the found blob.
 * @param out_pin [out] Opaque pin handle for cwist_bdr_unpin().
 * @return Pointer to the blob bytes if found, NULL otherwise.
 */
const void *cwist_bdr_get_pinned(cwist_bdr_t *bdr, const char *method, const char *path,
                                 size_t *out_len, bdr_blob_t **out_pin);

/**
 * @brief cwist_bdr_get_pinned() with a per-connection fast path.
 *
 * Identical semantics to cwist_bdr_get_pinned() (same epoch pin, same
 * revalidation hook, same stability checks), but when @p cursor remembers
 * the same path the SipHash and bucket walk are skipped: the cached entry
 * pointer is re-validated under the epoch instead.  Falls back to the full
 * lookup on any mismatch and refreshes the cursor on success.  @p path_len
 * must be the exact path length in bytes (no strlen is performed).
 */
const void *cwist_bdr_get_pinned_cursor(cwist_bdr_t *bdr, const char *method, const char *path,
                                        size_t path_len, size_t *out_len, bdr_blob_t **out_pin,
                                        cwist_bdr_cursor_t *cursor);

/**
 * @brief Release a pin acquired by cwist_bdr_get_pinned().
 */
void cwist_bdr_unpin(bdr_blob_t *pin);

/**
 * @brief Copy a stable response from the cache for concurrent server use.
 *
 * The caller owns the returned buffer and must release it with cwist_free().
 */
void *cwist_bdr_copy_get(cwist_bdr_t *bdr, const char *method, const char *path, size_t *out_len);

/**
 * @brief Store a response in the cache (lock-free learn path).
 * @param bdr Context.
 * @param method HTTP Method.
 * @param path Request path.
 * @param data Serialized response data.
 * @param len Length of data.
 */
void cwist_bdr_put(cwist_bdr_t *bdr, const char *method, const char *path, const void *data,
                   size_t len);

/**
 * @brief Immediately cache a fixed static response on request 1.
 */
void cwist_bdr_put_fixed(cwist_bdr_t *bdr, const char *method, const char *path, const void *data,
                         size_t len);

/**
 * @brief Cache a response whose backing value may change over time.
 *
 * Behaves like cwist_bdr_put_fixed() (stable from the first request) but
 * attaches @p fn to the entry.  Every cache hit invokes @p fn first; when it
 * reports a change, the new buffer it supplies is published with a single
 * pointer exchange — no memcpy, no global lock — and the old blob is
 * retired across an epoch boundary.
 */
void cwist_bdr_put_revalidatable(cwist_bdr_t *bdr, const char *method, const char *path,
                                 const void *data, size_t len, cwist_bdr_revalidate_fn fn,
                                 void *arg);

/**
 * @brief Adjusts guard-rail policies for the in-memory cache.
 * @param bdr Context.
 * @param max_bytes Maximum bytes to keep in RAM (0 keeps default).
 * @param max_entry_age_sec Time-to-live for cached entries (<=0 keeps default).
 * @param revalidate_hits Force relearning after this many hits (0 keeps default).
 */
void cwist_bdr_set_limits(cwist_bdr_t *bdr, size_t max_bytes, time_t max_entry_age_sec,
                          uint64_t revalidate_hits);

#endif
