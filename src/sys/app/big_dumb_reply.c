#define _POSIX_C_SOURCE 200809L
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE
#endif
#include <cwist/sys/app/big_dumb_reply.h>
#include <cwist/core/mem/alloc.h>
#include <cwist/core/mem/gc.h>
#include <cwist/core/siphash/siphash.h>
#include <cwist/sys/sys_info.h>
#include <cwist/core/macros.h>
#ifdef CWIST_BAREMETAL
#include <cwist/sys/port.h>
#endif
#include <ttak/mem/epoch.h>
#ifdef CWIST_DB
#include <sqlite3.h>
#endif
#include <stdlib.h>
#include <errno.h>
#include <string.h>
#include <stdio.h>
#include <limits.h>
#include <fcntl.h>
#include <pthread.h>
#include <unistd.h>
#if defined(__wasi__) || defined(__EMSCRIPTEN__) || defined(__APPLE__) || defined(__linux__) || \
    defined(__FreeBSD__) || defined(__NetBSD__)
#include <sys/random.h>
#endif

/**
 * @file big_dumb_reply.c
 * @brief Opportunistic response cache that stores stable GET replies in memory or on disk.
 *
 * Concurrency model: bucket chains are published with a CAS push and
 * readers and learners walk them without locks inside a libttak EBR epoch.
 * The response blob lives behind an atomic pointer per entry; writers swap
 * it with one exchange and retire the predecessor through EBR, which
 * guarantees a swapped-out blob outlives every reader that entered its epoch
 * before the swap.  Only the janitor (TTL sweep, byte/candidate trim, low-RAM
 * drop; every 64 learns) unlinks entries, under the context mutex, and it
 * retires each unlinked entry through EBR as well (#1549): an evicted entry
 * is freed once no reader or learner can still hold it.
 *
 * Every entry counts its own header and key toward the byte budget, so
 * blob-less candidates (paths seen once) are bounded by it too, and the
 * number of candidates is capped separately.  The janitor evicts in
 * insertion order from an age list, giving entries that served hits since
 * the last pass a second chance, instead of scanning the whole table.
 */

#define BDR_BUCKETS 1024
#define BDR_GC_SWEEP 8
#define BDR_JANITOR_PERIOD 64
#define BDR_DEFAULT_MAX_BYTES CWIST_MIB(32)
#define BDR_DEFAULT_ENTRY_TTL 300
#define BDR_DEFAULT_REVALIDATE_HITS 100000
/* Blob-less candidate entries kept at most; the oldest go first. */
#define BDR_MAX_CANDIDATES 4096
/* Second chances granted per janitor pass before the head is evicted as is,
 * so a table of constantly hit entries still shrinks to its budget. */
#define BDR_TRIM_SECOND_CHANCES 256

/* --- Private layout --------------------------------------------------------- */

/**
 * @brief Entry plus its key and the janitor's bookkeeping.
 *
 * The public bdr_entry_t comes first, so an entry pointer and its keyed
 * wrapper share an address.
 */
typedef struct bdr_revalidate_hook {
    cwist_bdr_revalidate_fn fn;
    void *arg;
} bdr_revalidate_hook_t;

typedef struct bdr_keyed_entry {
    bdr_entry_t entry;
    struct bdr_keyed_entry *inbox_next; ///< Lock-free handoff to the janitor
    struct bdr_keyed_entry *age_prev;   ///< Age list (janitor lock)
    struct bdr_keyed_entry *age_next;   ///< Age list (janitor lock)
    uint64_t seen_hits;                 ///< hits at the last second-chance check
    size_t footprint;                   ///< Bytes counted toward max_bytes
    bool on_age_list;                   ///< Janitor owns it; only then may it retire
    size_t method_len;
    size_t path_len;
    _Atomic(bdr_revalidate_hook_t *) revalidate_hook; ///< Immutable EBR-retired {fn, arg}
    char key[];
} bdr_keyed_entry_t;

/**
 * @brief Cache context with private state behind the public struct.
 *
 * cwist_bdr_create() is the only allocator of cwist_bdr_t, so the public
 * layout stays as it is and the extra fields live past it.
 */
typedef struct {
    cwist_bdr_t pub;
    _Atomic(bdr_keyed_entry_t *) inbox; ///< New entries not yet on the age list
    bdr_keyed_entry_t *age_head;        ///< Oldest entry (janitor lock)
    bdr_keyed_entry_t *age_tail;        ///< Newest entry (janitor lock)
    _Atomic int64_t candidates;         ///< Live entries without a blob
    int64_t max_candidates;
} bdr_impl_t;

static bdr_impl_t *bdr_impl(cwist_bdr_t *bdr) {
    return (bdr_impl_t *)bdr;
}

static uint8_t bdr_key[16];
static int bdr_key_ok;
static pthread_once_t bdr_key_once = PTHREAD_ONCE_INIT;

static void bdr_key_init(void) {
    size_t off = 0;
#ifdef CWIST_BAREMETAL
    if (cwist_port_entropy(bdr_key, sizeof(bdr_key)) == 0) off = sizeof(bdr_key);
#else
    int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
    if (fd >= 0) {
        while (off < sizeof(bdr_key)) {
            ssize_t n = read(fd, bdr_key + off, sizeof(bdr_key) - off);
            if (n > 0) {
                off += (size_t)n;
            } else if (n < 0 && errno == EINTR) {
                continue;
            } else {
                break;
            }
        }
        close(fd);
    }
#if defined(__wasi__) || defined(__EMSCRIPTEN__) || defined(__APPLE__) || defined(__linux__) || \
    defined(__FreeBSD__) || defined(__OpenBSD__) || defined(__NetBSD__)
    while (off < sizeof(bdr_key)) {
        if (getentropy(bdr_key + off, sizeof(bdr_key) - off) == 0) {
            off = sizeof(bdr_key);
            break;
        }
        if (errno != EINTR) break;
    }
#endif
#endif
    bdr_key_ok = off == sizeof(bdr_key);
}

/* --- Blob lifetime -------------------------------------------------------- */

/**
 * @brief Epoch retire callback: release a blob and any buffer it owns.
 *
 * Reads the owned buffer and its free function before freeing, because for
 * inline (learned) blobs the buffer aliases the blob header itself.
 *
 * @param ptr Blob to free; NULL is tolerated.
 */
static void bdr_blob_free_cb(void *ptr) {
    bdr_blob_t *blob = (bdr_blob_t *)ptr;
    if (!blob) return;
    /* Read the fields before releasing: for inline blobs mem == blob, so the
     * free below clobbers the very bytes the branch would inspect (glibc
     * writes its tcache links into freed chunks). */
    void *mem = blob->mem;
    void (*free_fn)(void *) = blob->free_fn;
    free_fn(mem);
    if (mem != ptr) cwist_free(blob);
}

/**
 * @brief Retire a swapped-out blob; the epoch guarantees no reader still serves it.
 * @param blob Blob to retire; NULL is a no-op.
 */
static void bdr_blob_retire(bdr_blob_t *blob) {
    if (blob) ttak_epoch_retire(blob, bdr_blob_free_cb);
}

/**
 * @brief Build a learned blob: one allocation carries header and bytes (single copy from
 * the caller-owned serialization, whose lifetime the cache cannot borrow).
 * @return New blob on success, NULL on allocation failure.
 */
static bdr_blob_t *bdr_blob_learn(const void *data, size_t len) {
    if (len > SIZE_MAX - sizeof(bdr_blob_t)) return NULL;
    bdr_blob_t *blob = cwist_alloc(sizeof(bdr_blob_t) + len);
    if (!blob) return NULL;
    blob->mem = blob;
    blob->free_fn = cwist_free;
    blob->len = len;
    blob->data = (const unsigned char *)(blob + 1);
    memcpy((void *)blob->data, data, len);
    /* Freed from an EBR callback, possibly on another thread. */
    if (cwist_full_gc_enabled()) cwist_gc_scope_disown(blob);
    return blob;
}

/**
 * @brief Build a callback-provided blob: header only, the buffer pointer is swung as-is.
 * @param mem Buffer owned by the caller/callback; freed via @p free_fn.
 * @param free_fn Deallocator for @p mem; defaults to cwist_free when NULL.
 * @return New blob on success, NULL on allocation failure.
 */
static bdr_blob_t *bdr_blob_wrap(void *mem, size_t len, void (*free_fn)(void *)) {
    bdr_blob_t *blob = cwist_alloc(sizeof(bdr_blob_t));
    if (!blob) return NULL;
    blob->mem = mem;
    blob->free_fn = free_fn ? free_fn : cwist_free;
    blob->len = len;
    blob->data = (const unsigned char *)mem;
    /* Freed from an EBR callback, possibly on another thread. */
    if (cwist_full_gc_enabled()) cwist_gc_scope_disown(blob);
    return blob;
}

/**
 * @brief Add @p len bytes to the cache's current byte counter (relaxed atomic).
 * @param bdr Cache instance.
 * @param len Number of bytes to add.
 */
static void bdr_bytes_add(cwist_bdr_t *bdr, size_t len) {
    atomic_fetch_add_explicit(&bdr->current_bytes, len, memory_order_relaxed);
}

/**
 * @brief Subtract @p len bytes from the cache's current byte counter, clamping at zero.
 * @param bdr Cache instance.
 * @param len Number of bytes to subtract.
 */
static void bdr_bytes_sub(cwist_bdr_t *bdr, size_t len) {
    size_t cur = atomic_load_explicit(&bdr->current_bytes, memory_order_relaxed);
    while (cur > 0) {
        size_t next = cur >= len ? cur - len : 0;
        if (atomic_compare_exchange_weak_explicit(&bdr->current_bytes, &cur, next,
                                                  memory_order_relaxed, memory_order_relaxed))
            return;
    }
}

/**
 * @brief Exchange an entry's blob, keeping the byte and candidate counters in
 * step, and retire the predecessor through EBR.
 */
static void bdr_entry_swap(cwist_bdr_t *bdr, bdr_entry_t *entry, bdr_blob_t *blob) {
    if (blob) bdr_bytes_add(bdr, blob->len);
    bdr_blob_t *old = atomic_exchange_explicit(&entry->blob, blob, memory_order_seq_cst);
    if (old) {
        bdr_bytes_sub(bdr, old->len);
        bdr_blob_retire(old);
    }
    if (!old && blob)
        atomic_fetch_sub_explicit(&bdr_impl(bdr)->candidates, 1, memory_order_relaxed);
    else if (old && !blob)
        atomic_fetch_add_explicit(&bdr_impl(bdr)->candidates, 1, memory_order_relaxed);
}

/**
 * @brief Swap a new blob into an entry and retire whatever was published before.
 *
 * Keeps the byte counter in sync and retires the predecessor through EBR so
 * readers inside its epoch keep a valid blob.  A learner can publish into an
 * entry the janitor has just unlinked; the retired flag and the exchange are
 * sequentially consistent, so either the janitor's clearing exchange takes
 * the new blob or this call sees the flag and takes it back out.  Nothing is
 * left behind in an entry that is about to be freed.
 *
 * @param bdr Cache instance (byte accounting).
 * @param entry Entry whose blob pointer is exchanged.
 * @param blob New blob, or NULL to clear the entry.
 */
static void bdr_entry_publish(cwist_bdr_t *bdr, bdr_entry_t *entry, bdr_blob_t *blob) {
    bdr_entry_swap(bdr, entry, blob);
    if (blob && atomic_load_explicit(&entry->retired, memory_order_seq_cst))
        bdr_entry_swap(bdr, entry, NULL);
}

/* --- Lookup helpers ------------------------------------------------------- */

static bool bdr_key_matches(const bdr_entry_t *entry, const char *method, const char *path,
                            size_t path_len) {
    const bdr_keyed_entry_t *keyed = (const bdr_keyed_entry_t *)entry;
    size_t method_len = strlen(method);
    return keyed->method_len == method_len && keyed->path_len == path_len &&
           memcmp(keyed->key, method, method_len) == 0 &&
           memcmp(keyed->key + method_len + 1, path, path_len) == 0;
}

/**
 * @brief Hash the complete method and path without concatenating temporary buffers.
 */
static uint64_t bdr_hash_n(const char *method, const char *path, size_t path_len) {
    uint64_t method_hash = siphash24(method, strlen(method), bdr_key);
    uint64_t path_hash = siphash24(path, path_len, bdr_key);
    return method_hash ^ (path_hash + 0x9e3779b97f4a7c15ULL + (method_hash << 6) +
                          (method_hash >> 2));
}

static uint64_t bdr_hash(const char *method, const char *path) {
    return bdr_hash_n(method, path, strlen(path));
}

/**
 * @brief Hash response bytes (fingerprint used to detect content changes).
 * @param data Response bytes.
 * @param len Length of @p data in bytes.
 * @return 64-bit response hash.
 */
static uint64_t bdr_hash_data(const void *data, size_t len) {
    return siphash24(data, len, bdr_key);
}

/**
 * @brief Decide whether an entry should be retired by the janitor.
 *
 * An entry decays when its age exceeds @c max_entry_age_sec, or when it is
 * stable and has accumulated at least @c revalidate_hits hits.
 *
 * @param bdr Cache instance (limits; may be NULL).
 * @param entry Entry to inspect (may be NULL).
 * @param now Current time.
 * @retval true The entry should be retired.
 * @retval false The entry stays live, or arguments are NULL.
 */
static bool bdr_entry_should_decay(const cwist_bdr_t *bdr, const bdr_entry_t *entry, time_t now) {
    if (!bdr || !entry) return false;
    int64_t created = atomic_load_explicit(&entry->created_at, memory_order_relaxed);
    if (bdr->max_entry_age_sec > 0 && created > 0) {
        if (now - (time_t)created > bdr->max_entry_age_sec) return true;
    }
    if (atomic_load_explicit(&entry->is_stable, memory_order_relaxed) && bdr->revalidate_hits > 0 &&
        atomic_load_explicit(&entry->hits, memory_order_relaxed) >= bdr->revalidate_hits) {
        return true;
    }
    return false;
}

/**
 * @brief Walk a bucket chain for a precomputed request hash.
 *
 * The caller is inside an EBR epoch (or holds the janitor lock), so an
 * entry the janitor unlinks meanwhile stays readable.  Retired entries are
 * skipped.
 *
 * @param bdr Cache instance.
 * @param req_h Precomputed request hash.
 * @return Matching live entry, or NULL if none.
 */
static bdr_entry_t *bdr_find(cwist_bdr_t *bdr, uint64_t req_h, const char *method,
                             const char *path, size_t path_len) {
    size_t idx = req_h % bdr->bucket_count;
    bdr_entry_t *curr = atomic_load_explicit(&bdr->buckets[idx], memory_order_acquire);
    while (curr) {
        if (curr->request_hash == req_h && bdr_key_matches(curr, method, path, path_len) &&
            !atomic_load_explicit(&curr->retired, memory_order_acquire)) {
            return curr;
        }
        curr = atomic_load_explicit(&curr->next, memory_order_acquire);
    }
    return NULL;
}

static bdr_entry_t *bdr_find_or_insert(cwist_bdr_t *bdr, uint64_t req_h, const char *method,
                                       const char *path) {
    size_t path_len = strlen(path);
    bdr_entry_t *found = bdr_find(bdr, req_h, method, path, path_len);
    if (found) return found;

    size_t method_len = strlen(method);
    if (method_len > SIZE_MAX - sizeof(bdr_keyed_entry_t) - 2 ||
        path_len > SIZE_MAX - sizeof(bdr_keyed_entry_t) - method_len - 2)
        return NULL;
    size_t footprint = sizeof(bdr_keyed_entry_t) + method_len + path_len + 2;
    bdr_keyed_entry_t *keyed = cwist_alloc(footprint);
    if (!keyed) return NULL;
    keyed->inbox_next = NULL;
    keyed->age_prev = NULL;
    keyed->age_next = NULL;
    keyed->seen_hits = 0;
    keyed->footprint = footprint;
    keyed->on_age_list = false;
    keyed->method_len = method_len;
    keyed->path_len = path_len;
    memcpy(keyed->key, method, method_len + 1);
    memcpy(keyed->key + method_len + 1, path, path_len + 1);
    bdr_entry_t *entry = &keyed->entry;
    entry->request_hash = req_h;
    atomic_init(&entry->response_hash, 0);
    atomic_init(&entry->is_stable, false);
    atomic_init(&entry->retired, false);
    atomic_init(&entry->blob, NULL);
    atomic_init(&entry->hits, 0);
    atomic_init(&entry->created_at, (int64_t)time(NULL));
    entry->revalidate = NULL;
    entry->revalidate_arg = NULL;
    atomic_init(&keyed->revalidate_hook, NULL);
    entry->retire_next = NULL;

    size_t idx = req_h % bdr->bucket_count;
    bdr_entry_t *head = atomic_load_explicit(&bdr->buckets[idx], memory_order_acquire);
    do {
        bdr_entry_t *race = bdr_find(bdr, req_h, method, path, path_len);
        if (race) {
            cwist_free(keyed);
            return race;
        }
        atomic_store_explicit(&entry->next, head, memory_order_relaxed);
    } while (!atomic_compare_exchange_weak_explicit(&bdr->buckets[idx], &head, entry,
                                                    memory_order_release, memory_order_acquire));
    /* Freed by an EBR callback once evicted, possibly on another thread. */
    if (cwist_full_gc_enabled()) cwist_gc_scope_disown(keyed);
    bdr_bytes_add(bdr, footprint);
    bdr_impl_t *impl = bdr_impl(bdr);
    atomic_fetch_add_explicit(&impl->candidates, 1, memory_order_relaxed);
    /* Hand the entry to the janitor, which links it into the age list. */
    bdr_keyed_entry_t *top = atomic_load_explicit(&impl->inbox, memory_order_relaxed);
    do {
        keyed->inbox_next = top;
    } while (!atomic_compare_exchange_weak_explicit(&impl->inbox, &top, keyed,
                                                    memory_order_release, memory_order_relaxed));
    return entry;
}

/* --- Janitor (mutex-serialized, runs every BDR_JANITOR_PERIOD learns) ----- */

/**
 * @brief EBR callback: free an evicted entry once no reader can hold it.
 *
 * bdr_entry_publish() never leaves a blob in a retired entry, but release
 * one defensively; no reader can be serving it by now either.
 */
static void bdr_entry_free_cb(void *ptr) {
    bdr_keyed_entry_t *keyed = (bdr_keyed_entry_t *)ptr;
    bdr_blob_t *blob = atomic_load_explicit(&keyed->entry.blob, memory_order_acquire);
    if (blob) bdr_blob_free_cb(blob);
    bdr_revalidate_hook_t *rh = atomic_load_explicit(&keyed->revalidate_hook, memory_order_relaxed);
    if (rh) cwist_free(rh);
    cwist_free(keyed);
}

/** @brief Append an entry to the age list (newest end). Janitor lock held. */
static void bdr_age_append(bdr_impl_t *impl, bdr_keyed_entry_t *k) {
    k->age_next = NULL;
    k->age_prev = impl->age_tail;
    if (impl->age_tail)
        impl->age_tail->age_next = k;
    else
        impl->age_head = k;
    impl->age_tail = k;
}

/** @brief Remove an entry from the age list. Janitor lock held. */
static void bdr_age_remove(bdr_impl_t *impl, bdr_keyed_entry_t *k) {
    if (k->age_prev)
        k->age_prev->age_next = k->age_next;
    else
        impl->age_head = k->age_next;
    if (k->age_next)
        k->age_next->age_prev = k->age_prev;
    else
        impl->age_tail = k->age_prev;
    k->age_prev = k->age_next = NULL;
}

/**
 * @brief Move entries published since the last pass onto the age list.
 *
 * Only entries on the age list may be retired: one still in the inbox can
 * be reached through it, so it must not be freed before it is drained.
 */
static void bdr_drain_inbox(bdr_impl_t *impl) {
    bdr_keyed_entry_t *list = atomic_exchange_explicit(&impl->inbox, NULL, memory_order_acquire);
    /* The inbox is a stack; reverse it to keep insertion order. */
    bdr_keyed_entry_t *ordered = NULL;
    while (list) {
        bdr_keyed_entry_t *next = list->inbox_next;
        list->inbox_next = ordered;
        ordered = list;
        list = next;
    }
    while (ordered) {
        bdr_keyed_entry_t *next = ordered->inbox_next;
        ordered->inbox_next = NULL;
        ordered->on_age_list = true;
        bdr_age_append(impl, ordered);
        ordered = next;
    }
}

/**
 * @brief Unlink an entry from its bucket chain and retire it through EBR.
 *
 * Tombstones the entry (readers may still hold it), clears its blob, drops
 * it from the byte and candidate counters and the age list, and hands it to
 * EBR, which frees it once every reader or learner that could have reached
 * it has left its epoch.  Must be called with the janitor lock held, for an
 * entry on the age list.
 *
 * @param bdr Cache instance.
 * @param idx Bucket index of the entry.
 * @param prev Predecessor in the chain, or NULL if @p entry is the bucket head.
 * @param entry Entry to retire.
 */
static void bdr_retire_entry(cwist_bdr_t *bdr, size_t idx, bdr_entry_t *prev, bdr_entry_t *entry) {
    atomic_store_explicit(&entry->retired, true, memory_order_seq_cst);
    bdr_entry_t *next = atomic_load_explicit(&entry->next, memory_order_acquire);
    if (prev) {
        atomic_store_explicit(&prev->next, next, memory_order_release);
    } else {
        bdr_entry_t *expected = entry;
        while (!atomic_compare_exchange_weak_explicit(&bdr->buckets[idx], &expected, next,
                                                      memory_order_release, memory_order_acquire)) {
            prev = NULL;
            bdr_entry_t *curr = expected;
            while (curr && curr != entry) {
                prev = curr;
                curr = atomic_load_explicit(&curr->next, memory_order_acquire);
            }
            if (prev) {
                atomic_store_explicit(&prev->next, next, memory_order_release);
                break;
            }
            expected = entry;
        }
    }
    bdr_entry_publish(bdr, entry, NULL);
    bdr_impl_t *impl = bdr_impl(bdr);
    bdr_keyed_entry_t *keyed = (bdr_keyed_entry_t *)entry;
    atomic_fetch_sub_explicit(&impl->candidates, 1, memory_order_relaxed);
    bdr_bytes_sub(bdr, keyed->footprint);
    bdr_age_remove(impl, keyed);
    keyed->on_age_list = false;
    ttak_epoch_retire(keyed, bdr_entry_free_cb);
}

/**
 * @brief Retire an entry whose chain predecessor is not known. Janitor lock held.
 */
static void bdr_retire_entry_walk(cwist_bdr_t *bdr, bdr_entry_t *entry) {
    size_t idx = entry->request_hash % bdr->bucket_count;
    bdr_entry_t *prev = NULL;
    bdr_entry_t *curr = atomic_load_explicit(&bdr->buckets[idx], memory_order_acquire);
    while (curr && curr != entry) {
        prev = curr;
        curr = atomic_load_explicit(&curr->next, memory_order_acquire);
    }
    /* Not found cannot happen for a live entry on the age list; the head CAS
     * in bdr_retire_entry() copes with a NULL prev either way. */
    bdr_retire_entry(bdr, idx, curr ? prev : NULL, entry);
}

/**
 * @brief Incremental GC sweep: visit @p steps buckets and retire decayed entries.
 *
 * Advances @c gc_cursor so successive calls cover the table over time.
 *
 * @param bdr Cache instance.
 * @param steps Number of buckets to visit; 0 is a no-op.
 */
static void bdr_sweep(cwist_bdr_t *bdr, size_t steps) {
    if (!bdr || bdr->bucket_count == 0 || steps == 0) return;
    time_t now = time(NULL);
    for (size_t i = 0; i < steps; ++i) {
        size_t idx = bdr->gc_cursor % bdr->bucket_count;
        bdr->gc_cursor = (bdr->gc_cursor + 1) % bdr->bucket_count;
        bdr_entry_t *prev = NULL;
        bdr_entry_t *curr = atomic_load_explicit(&bdr->buckets[idx], memory_order_acquire);
        while (curr) {
            bdr_entry_t *next = atomic_load_explicit(&curr->next, memory_order_acquire);
            if (!atomic_load_explicit(&curr->retired, memory_order_relaxed) &&
                ((bdr_keyed_entry_t *)curr)->on_age_list &&
                bdr_entry_should_decay(bdr, curr, now)) {
                bdr_retire_entry(bdr, idx, prev, curr);
            } else {
                prev = curr;
            }
            curr = next;
        }
    }
}

/**
 * @brief Evict entries in age order while the cache is over its byte budget
 * or holds too many candidates.
 *
 * A stable entry that served hits since its last check moves to the young
 * end once (second chance); after BDR_TRIM_SECOND_CHANCES of those in one
 * pass the oldest entry is evicted regardless.
 *
 * @param bdr Cache instance.
 */
static void bdr_trim(cwist_bdr_t *bdr) {
    bdr_impl_t *impl = bdr_impl(bdr);
    unsigned second_chances = 0;
    for (;;) {
        bool over_bytes =
            bdr->max_bytes > 0 &&
            atomic_load_explicit(&bdr->current_bytes, memory_order_relaxed) > bdr->max_bytes;
        bool over_candidates = atomic_load_explicit(&impl->candidates, memory_order_relaxed) >
                               impl->max_candidates;
        if (!over_bytes && !over_candidates) return;
        bdr_keyed_entry_t *k = impl->age_head;
        if (!k) return;
        bdr_entry_t *e = &k->entry;
        bool stable = atomic_load_explicit(&e->blob, memory_order_relaxed) != NULL;
        if (!over_bytes && stable) {
            /* Only candidates are over their cap: keep stable entries. */
            bdr_age_remove(impl, k);
            bdr_age_append(impl, k);
            if (++second_chances > BDR_TRIM_SECOND_CHANCES) return;
            continue;
        }
        uint64_t hits = atomic_load_explicit(&e->hits, memory_order_relaxed);
        if (stable && hits != k->seen_hits && second_chances < BDR_TRIM_SECOND_CHANCES) {
            k->seen_hits = hits;
            second_chances++;
            bdr_age_remove(impl, k);
            bdr_age_append(impl, k);
            continue;
        }
        bdr_retire_entry_walk(bdr, e);
    }
}

/**
 * @brief Drop the cached replies when available RAM is critical.
 *
 * When available RAM drops below the 64 MiB threshold, retires every entry
 * on the age list so its memory is reclaimed; the cache keeps working and
 * relearns replies afterwards. Must be called with the janitor lock held.
 *
 * @param bdr Cache instance.
 */
static void bdr_check_ram(cwist_bdr_t *bdr) {
    /* Low RAM: drop every cached reply and keep serving from RAM as entries
     * are learned again. The former "disk mode" wrote each reply to
     * cwist_bdr_fallback.db in the working directory but never read it, so
     * the cache stopped serving for good while the file grew (#991). */
    if (!cwist_is_ram_critical(CWIST_MIB(64))) return;
    bdr_impl_t *impl = bdr_impl(bdr);
    while (impl->age_head) bdr_retire_entry_walk(bdr, &impl->age_head->entry);
}

/**
 * @brief Periodic janitor hook, invoked from the lock-free learn path.
 *
 * Runs every @c BDR_JANITOR_PERIOD puts: links new entries into the age
 * list, drops everything when RAM is critical, sweeps a few buckets for
 * decayed entries, and evicts the oldest entries while the byte budget or
 * the candidate cap is exceeded.  Serialized with a trylock so a contended
 * tick is skipped rather than blocking the learn path.  Then lets EBR free
 * what earlier ticks retired.  Call it outside an epoch.
 *
 * @param bdr Cache instance.
 */
static void bdr_janitor_tick(cwist_bdr_t *bdr) {
    uint64_t n = atomic_fetch_add_explicit(&bdr->put_count, 1, memory_order_relaxed) + 1;
    if (n % BDR_JANITOR_PERIOD != 0) return;
    if (pthread_mutex_trylock(&bdr->lock) != 0) return; /* another tick holds it */
    bdr_drain_inbox(bdr_impl(bdr));
    bdr_check_ram(bdr);
    bdr_sweep(bdr, BDR_GC_SWEEP);
    bdr_trim(bdr);
    pthread_mutex_unlock(&bdr->lock);
    ttak_epoch_reclaim();
}

/* --- Lifecycle ------------------------------------------------------------ */

/**
 * @brief Create a reply cache instance with default limits.
 *
 * Initializes the mutex, the bucket table, and the default tuning values
 * (32 MiB byte budget, 300 s entry TTL, 100000 revalidate hits).
 *
 * @return New cache instance on success, NULL on allocation or mutex failure.
 */
cwist_bdr_t *cwist_bdr_create(void) {
    pthread_once(&bdr_key_once, bdr_key_init);
    if (!bdr_key_ok) return NULL;
    bdr_impl_t *impl = cwist_alloc(sizeof(bdr_impl_t));
    if (!impl) return NULL;
    if (cwist_full_gc_enabled()) cwist_gc_scope_disown(impl);
    cwist_bdr_t *bdr = &impl->pub;
    if (pthread_mutex_init(&bdr->lock, NULL) != 0) {
        cwist_free(bdr);
        return NULL;
    }
    bdr->bucket_count = BDR_BUCKETS;
    bdr->buckets = cwist_alloc_array(BDR_BUCKETS, sizeof(bdr_entry_t *));
    if (!bdr->buckets) {
        pthread_mutex_destroy(&bdr->lock);
        cwist_free(bdr);
        return NULL;
    }
    if (cwist_full_gc_enabled()) cwist_gc_scope_disown(bdr->buckets);
    bdr->latency_threshold_ms = 10;
    atomic_init(&bdr->current_bytes, 0);
    bdr->max_bytes = BDR_DEFAULT_MAX_BYTES;
    bdr->max_entry_age_sec = BDR_DEFAULT_ENTRY_TTL;
    bdr->revalidate_hits = BDR_DEFAULT_REVALIDATE_HITS;
    bdr->gc_cursor = 0;
    atomic_init(&bdr->put_count, 0);
    bdr->retired_entries = NULL;
    bdr->disk_db = NULL;
    atomic_init(&bdr->is_disk_mode, false);
    atomic_init(&impl->inbox, NULL);
    impl->age_head = NULL;
    impl->age_tail = NULL;
    atomic_init(&impl->candidates, 0);
    impl->max_candidates = BDR_MAX_CANDIDATES;
    return bdr;
}

/**
 * @brief Destroy a cache instance and release all its resources.
 *
 * Frees every linked entry and its blob, the bucket table, and the disk
 * fallback database (including the "cwist_bdr_fallback.db" file).  Entries
 * already evicted are owned by EBR and freed by its callback, which does not
 * touch the context.  Safe to call with NULL.
 *
 * @param bdr Cache instance to destroy, or NULL.
 */
void cwist_bdr_destroy(cwist_bdr_t *bdr) {
    if (!bdr) return;
    pthread_mutex_lock(&bdr->lock);
    for (size_t i = 0; i < bdr->bucket_count; i++) {
        bdr_entry_t *curr = bdr->buckets[i];
        while (curr) {
            bdr_entry_t *next = curr->next;
            if (curr == NULL) break;
            if (curr->blob != NULL)
                bdr_blob_free_cb(atomic_load_explicit(&curr->blob, memory_order_relaxed));
            bdr_revalidate_hook_t *rh = atomic_load_explicit(
                &((bdr_keyed_entry_t *)curr)->revalidate_hook, memory_order_relaxed);
            if (rh) cwist_free(rh);
            cwist_free(curr);
            curr = next;
        }
    }
    while (bdr->retired_entries) {
        bdr_entry_t *next = bdr->retired_entries->retire_next;
        bdr_blob_free_cb(atomic_load_explicit(&bdr->retired_entries->blob, memory_order_relaxed));
        bdr_revalidate_hook_t *rh = atomic_load_explicit(
            &((bdr_keyed_entry_t *)bdr->retired_entries)->revalidate_hook, memory_order_relaxed);
        if (rh) cwist_free(rh);
        cwist_free(bdr->retired_entries);
        bdr->retired_entries = next;
    }
    cwist_free(bdr->buckets);
#if !defined(__EMSCRIPTEN__) && defined(CWIST_DB)
    if (bdr->disk_db) {
        sqlite3_close(bdr->disk_db);
        remove("cwist_bdr_fallback.db");
    }
#endif
    pthread_mutex_unlock(&bdr->lock);
    pthread_mutex_destroy(&bdr->lock);
    cwist_free(bdr);
}

/* --- Read path ------------------------------------------------------------ */

/**
 * @brief Shared read core: epoch-protected hit validation for a precomputed
 * request hash, optionally starting from a caller-cached entry hint.
 *
 * The hint is not dereferenced until it is found linked in its bucket under
 * the epoch: an evicted entry may already be freed (#1549).  It is then
 * re-validated (retirement + key match); a stale hint degrades to a full
 * bucket walk, never to a wrong serve.
 *
 * @param bdr Cache instance.
 * @param req_h Precomputed request hash.
 * @param hint Candidate entry from a cursor, or NULL for a full lookup.
 * @param out_len Receives the blob length on a hit (may be NULL).
 * @param out_pin Receives the pinned blob; released with cwist_bdr_unpin().
 * @param out_entry Receives the served entry on a hit (may be NULL); valid
 *        while the pin is held.
 * @return Blob bytes with the pin held, or NULL with no pin held.
 */
static const void *bdr_serve_hit(cwist_bdr_t *bdr, uint64_t req_h, const char *method,
                                 const char *path, size_t path_len, bdr_entry_t *hint,
                                 size_t *out_len, bdr_blob_t **out_pin, bdr_entry_t **out_entry) {
    ttak_epoch_enter();
    bdr_entry_t *entry = NULL;
    if (hint) {
        bdr_entry_t *curr =
            atomic_load_explicit(&bdr->buckets[req_h % bdr->bucket_count], memory_order_acquire);
        while (curr && curr != hint) curr = atomic_load_explicit(&curr->next, memory_order_acquire);
        if (curr && !atomic_load_explicit(&curr->retired, memory_order_acquire) &&
            curr->request_hash == req_h && bdr_key_matches(curr, method, path, path_len)) {
            entry = curr;
        }
    }
    if (!entry) entry = bdr_find(bdr, req_h, method, path, path_len);
    if (!entry) {
        ttak_epoch_exit();
        return NULL;
    }
    atomic_fetch_add_explicit(&entry->hits, 1, memory_order_relaxed);

    /* Hit-time revalidation: load the immutable {fn, arg} pair with acquire
     * order; a true report swaps in the callback's buffer with one pointer
     * exchange, and both predecessor blobs and hooks retire across an epoch. */
    bdr_revalidate_hook_t *rh =
        atomic_load_explicit(&((bdr_keyed_entry_t *)entry)->revalidate_hook, memory_order_acquire);
    if (rh && rh->fn) {
        void *fresh = NULL;
        size_t fresh_len = 0;
        void (*fresh_free)(void *) = NULL;
        if (rh->fn(rh->arg, &fresh, &fresh_len, &fresh_free) && fresh && fresh_len > 0) {
            bdr_blob_t *nb = bdr_blob_wrap(fresh, fresh_len, fresh_free);
            if (nb) {
                bdr_entry_publish(bdr, entry, nb);
            } else {
                (fresh_free ? fresh_free : cwist_free)(fresh);
            }
        }
    }

    bdr_blob_t *blob = atomic_load_explicit(&entry->blob, memory_order_acquire);
    if (!blob || !atomic_load_explicit(&entry->is_stable, memory_order_acquire)) {
        ttak_epoch_exit();
        return NULL;
    }
    if (out_len) *out_len = blob->len;
    if (out_entry) *out_entry = entry;
    *out_pin = blob;
    return blob->data;
}

/**
 * @brief Look up a cached GET reply, returning epoch-pinned bytes.
 *
 * Only GET requests are served, and only while the cache is in RAM mode.  The
 * caller must release the pin with cwist_bdr_unpin() once done reading.
 *
 * @param bdr Cache instance.
 * @param method HTTP method; must be "GET".
 * @param path NUL-terminated request path.
 * @param out_len Receives the reply length on a hit (may be NULL).
 * @param out_pin Receives the pin to pass to cwist_bdr_unpin().
 * @return Reply bytes pinned for the caller, or NULL on miss/invalid input.
 */
const void *cwist_bdr_get_pinned(cwist_bdr_t *bdr, const char *method, const char *path,
                                 size_t *out_len, bdr_blob_t **out_pin) {
    if (!bdr || !method || !path || !out_pin) return NULL;
    if (strcmp(method, "GET") != 0) return NULL;
    if (atomic_load_explicit(&bdr->is_disk_mode, memory_order_acquire)) return NULL;

    return bdr_serve_hit(bdr, bdr_hash(method, path), method, path, strlen(path), NULL, out_len,
                         out_pin, NULL);
}

/**
 * @brief Cursor-accelerated variant of cwist_bdr_get_pinned() for non-NUL-terminated paths.
 *
 * When the cursor's cached entry still matches the request it is used as a
 * lookup hint; a stale hint degrades to a full bucket walk.  On a hit the
 * cursor is refreshed to point at the served entry, so repeated reads of the
 * same path skip the chain walk.
 *
 * @param bdr Cache instance.
 * @param method HTTP method; must be "GET".
 * @param path Request path bytes (not required to be NUL-terminated).
 * @param path_len Length of @p path in bytes.
 * @param out_len Receives the reply length on a hit (may be NULL).
 * @param out_pin Receives the pin to pass to cwist_bdr_unpin().
 * @param cursor Reusable lookup cursor, updated on every call.
 * @return Reply bytes pinned for the caller, or NULL on miss/invalid input.
 */
const void *cwist_bdr_get_pinned_cursor(cwist_bdr_t *bdr, const char *method, const char *path,
                                        size_t path_len, size_t *out_len, bdr_blob_t **out_pin,
                                        cwist_bdr_cursor_t *cursor) {
    if (!bdr || !method || !path || !out_pin || !cursor) return NULL;
    if (strcmp(method, "GET") != 0) return NULL;
    if (atomic_load_explicit(&bdr->is_disk_mode, memory_order_acquire)) return NULL;

    uint64_t req_h;
    bdr_entry_t *hint = NULL;
    if (cursor->entry && cursor->path_len == path_len && path_len < CWIST_BDR_CURSOR_PATH_MAX &&
        cursor->req_hash != 0 && memcmp(cursor->path, path, path_len) == 0) {
        hint = cursor->entry;
        req_h = cursor->req_hash;
    } else {
        req_h = bdr_hash_n(method, path, path_len);
    }

    bdr_entry_t *served = NULL;
    const void *data =
        bdr_serve_hit(bdr, req_h, method, path, path_len, hint, out_len, out_pin, &served);
    if (data && path_len < CWIST_BDR_CURSOR_PATH_MAX) {
        cursor->entry = served;
        cursor->req_hash = req_h;
        cursor->path_len = path_len;
        memcpy(cursor->path, path, path_len);
    } else if (!data) {
        cursor->entry = NULL;
    }
    return data;
}

/**
 * @brief Release a pin obtained from a cwist_bdr_get_pinned*() call.
 *
 * The pin is the EBR epoch itself, so this simply leaves the epoch.
 *
 * @param pin Pin to release (ignored beyond symmetry with the get calls).
 */
void cwist_bdr_unpin(bdr_blob_t *pin) {
    (void)pin; /* The pin is the epoch itself. */
    ttak_epoch_exit();
}

/**
 * @brief Look up a cached GET reply and return a borrowed pointer to its bytes.
 *
 * Convenience wrapper over cwist_bdr_get_pinned() that unpins immediately, so
 * the returned pointer is only valid until the next janitor activity that
 * could retire the entry; prefer the pinned API for anything but a memcpy.
 *
 * @param bdr Cache instance.
 * @param method HTTP method; must be "GET".
 * @param path NUL-terminated request path.
 * @param out_len Receives the reply length on a hit (may be NULL).
 * @return Reply bytes (unpinned), or NULL on miss/invalid input.
 */
const void *cwist_bdr_get(cwist_bdr_t *bdr, const char *method, const char *path, size_t *out_len) {
    bdr_blob_t *pin = NULL;
    const void *data = cwist_bdr_get_pinned(bdr, method, path, out_len, &pin);
    if (pin) cwist_bdr_unpin(pin);
    return data;
}

/**
 * @brief Look up a cached GET reply and return an owned copy of its bytes.
 *
 * Unlike cwist_bdr_get(), the returned buffer is allocated with cwist_alloc()
 * and survives cache eviction; the caller frees it with cwist_free().
 *
 * @param bdr Cache instance.
 * @param method HTTP method; must be "GET".
 * @param path NUL-terminated request path.
 * @param out_len Receives the copy length on a hit (may be NULL).
 * @return Newly allocated copy of the reply, or NULL on miss/invalid input/allocation failure.
 */
void *cwist_bdr_copy_get(cwist_bdr_t *bdr, const char *method, const char *path, size_t *out_len) {
    bdr_blob_t *pin = NULL;
    size_t len = 0;
    const void *data = cwist_bdr_get_pinned(bdr, method, path, &len, &pin);
    void *copy = NULL;
    if (data && len > 0) {
        copy = cwist_alloc(len);
        if (copy) {
            memcpy(copy, data, len);
            if (out_len) *out_len = len;
        }
    }
    if (pin) cwist_bdr_unpin(pin);
    return copy;
}

/* --- Learn path (lock-free) ------------------------------------------------ */


/**
 * @brief Learn a reply observation into the cache (lock-free fast path).
 *
 * Only GET replies are tracked.  An entry stabilizes once the same response
 * bytes are seen twice in a row; a content change under a stable entry demotes
 * it back to candidate.  In disk mode the observation is written to SQLite
 * instead.  Triggers the janitor tick periodically.
 *
 * @param bdr Cache instance.
 * @param method HTTP method; must be "GET".
 * @param path NUL-terminated request path.
 * @param data Observed response bytes.
 * @param len Length of @p data in bytes.
 */
void cwist_bdr_put(cwist_bdr_t *bdr, const char *method, const char *path, const void *data,
                   size_t len) {
    if (!bdr || !method || !path || !data || len == 0) return;
    if (strcmp(method, "GET") != 0) return;
    if (len > SIZE_MAX - sizeof(bdr_blob_t)) return;

    uint64_t req_h = bdr_hash(method, path);
    uint64_t res_h = bdr_hash_data(data, len);


    /* The epoch keeps the entry alive should the janitor evict it meanwhile. */
    ttak_epoch_enter();
    bdr_entry_t *entry = bdr_find_or_insert(bdr, req_h, method, path);
    if (!entry) {
        ttak_epoch_exit();
        return;
    }

    if (atomic_load_explicit(&entry->is_stable, memory_order_acquire)) {
        /* Content changed under a stable entry: demote to candidate. */
        if (atomic_load_explicit(&entry->response_hash, memory_order_relaxed) != res_h) {
            bdr_entry_publish(bdr, entry, NULL);
            atomic_store_explicit(&entry->response_hash, res_h, memory_order_release);
            atomic_store_explicit(&entry->is_stable, false, memory_order_release);
            atomic_store_explicit(&entry->hits, 0, memory_order_relaxed);
            atomic_store_explicit(&entry->created_at, (int64_t)time(NULL), memory_order_relaxed);
        }
    } else {
        uint64_t expect = res_h;
        if (atomic_compare_exchange_strong_explicit(&entry->response_hash, &expect, res_h,
                                                    memory_order_acq_rel, memory_order_relaxed)) {
            /* Candidate reproduced the same bytes: stabilize.  A concurrent
             * stabilizer publishes an identical blob; the loser's duplicate
             * comes back from the exchange and is retired unused. */
            bdr_blob_t *blob = bdr_blob_learn(data, len);
            if (blob) {
                bdr_entry_publish(bdr, entry, blob);
                atomic_store_explicit(&entry->is_stable, true, memory_order_release);
                atomic_store_explicit(&entry->hits, 0, memory_order_relaxed);
                atomic_store_explicit(&entry->created_at, (int64_t)time(NULL),
                                      memory_order_relaxed);
            }
        } else {
            /* Different bytes: the entry now tracks the new candidate hash. */
            atomic_store_explicit(&entry->response_hash, res_h, memory_order_release);
        }
    }
    ttak_epoch_exit();

    bdr_janitor_tick(bdr);
}

/**
 * @brief Publish a reply as immediately stable, bypassing the learning phase.
 *
 * For responses that are known to be constant; stores the bytes and marks the
 * entry stable in one shot.  In disk mode the observation is written to
 * SQLite instead.  Triggers the janitor tick periodically.
 *
 * @param bdr Cache instance.
 * @param method HTTP method; must be "GET".
 * @param path NUL-terminated request path.
 * @param data Response bytes to cache.
 * @param len Length of @p data in bytes.
 */
void cwist_bdr_put_fixed(cwist_bdr_t *bdr, const char *method, const char *path, const void *data,
                         size_t len) {
    if (!bdr || !method || !path || !data || len == 0) return;
    if (strcmp(method, "GET") != 0) return;
    if (len > SIZE_MAX - sizeof(bdr_blob_t)) return;

    uint64_t req_h = bdr_hash(method, path);


    bdr_blob_t *blob = bdr_blob_learn(data, len);
    if (!blob) return;
    ttak_epoch_enter();
    bdr_entry_t *entry = bdr_find_or_insert(bdr, req_h, method, path);
    if (!entry) {
        ttak_epoch_exit();
        cwist_free(blob);
        return;
    }
    atomic_store_explicit(&entry->response_hash, bdr_hash_data(data, len), memory_order_release);
    bdr_entry_publish(bdr, entry, blob);
    atomic_store_explicit(&entry->is_stable, true, memory_order_release);
    atomic_store_explicit(&entry->hits, 0, memory_order_relaxed);
    atomic_store_explicit(&entry->created_at, (int64_t)time(NULL), memory_order_relaxed);
    ttak_epoch_exit();

    bdr_janitor_tick(bdr);
}

/**
 * @brief Publish a stable reply together with a hit-time revalidation hook.
 *
 * On every subsequent hit the hook is invoked and, if it reports fresh
 * bytes, the entry's blob is swapped to the callback-provided buffer through
 * one pointer exchange.  The hook is published before the blob so a reader
 * never observes a revalidatable blob without its hook.  In disk mode the
 * observation is written to SQLite instead (hook not persisted).  Triggers
 * the janitor tick periodically.
 *
 * @param bdr Cache instance.
 * @param method HTTP method; must be "GET".
 * @param path NUL-terminated request path.
 * @param data Response bytes to cache.
 * @param len Length of @p data in bytes.
 * @param fn Revalidation callback invoked on hits.
 * @param arg Opaque argument passed to @p fn.
 */
void cwist_bdr_put_revalidatable(cwist_bdr_t *bdr, const char *method, const char *path,
                                 const void *data, size_t len, cwist_bdr_revalidate_fn fn,
                                 void *arg) {
    if (!bdr || !method || !path || !data || len == 0 || !fn) return;
    if (strcmp(method, "GET") != 0) return;
    if (len > SIZE_MAX - sizeof(bdr_blob_t)) return;

    uint64_t req_h = bdr_hash(method, path);


    ttak_epoch_enter();
    bdr_entry_t *entry = bdr_find_or_insert(bdr, req_h, method, path);
    if (!entry) {
        ttak_epoch_exit();
        return;
    }

    /* Publish the immutable {fn, arg} hook before the blob so a reader never
     * observes a revalidatable blob without its hook or a torn pair on update. */
    bdr_revalidate_hook_t *rh = cwist_alloc(sizeof(*rh));
    if (!rh) {
        ttak_epoch_exit();
        return;
    }
    if (cwist_full_gc_enabled()) cwist_gc_scope_disown(rh);
    rh->fn = fn;
    rh->arg = arg;
    bdr_revalidate_hook_t *old_rh = atomic_exchange_explicit(
        &((bdr_keyed_entry_t *)entry)->revalidate_hook, rh, memory_order_acq_rel);
    if (old_rh) ttak_epoch_retire(old_rh, cwist_free);

    bdr_blob_t *blob = bdr_blob_learn(data, len);
    if (!blob) {
        ttak_epoch_exit();
        return;
    }
    atomic_store_explicit(&entry->response_hash, bdr_hash_data(data, len), memory_order_release);
    bdr_entry_publish(bdr, entry, blob);
    atomic_store_explicit(&entry->is_stable, true, memory_order_release);
    atomic_store_explicit(&entry->hits, 0, memory_order_relaxed);
    atomic_store_explicit(&entry->created_at, (int64_t)time(NULL), memory_order_relaxed);
    ttak_epoch_exit();

    bdr_janitor_tick(bdr);
}

/**
 * @brief Update cache limits; zero arguments leave the corresponding limit unchanged.
 *
 * Takes the context mutex so the new limits are not torn against a running
 * janitor tick.
 *
 * @param bdr Cache instance.
 * @param max_bytes New byte budget; 0 keeps the current value.
 * @param max_entry_age_sec New entry TTL in seconds; 0 keeps the current value.
 * @param revalidate_hits New stability hit threshold; 0 keeps the current value.
 */
void cwist_bdr_set_limits(cwist_bdr_t *bdr, size_t max_bytes, time_t max_entry_age_sec,
                          uint64_t revalidate_hits) {
    if (!bdr) return;
    pthread_mutex_lock(&bdr->lock);
    if (max_bytes > 0) bdr->max_bytes = max_bytes;
    if (max_entry_age_sec > 0) bdr->max_entry_age_sec = max_entry_age_sec;
    if (revalidate_hits > 0) bdr->revalidate_hits = revalidate_hits;
    pthread_mutex_unlock(&bdr->lock);
}
