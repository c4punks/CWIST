#if defined(__linux__)
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <cwist/sys/io/uring_sqpoll.h>
#include <cwist/core/mem/alloc.h>
#include <cwist/core/mem/gc.h>
#include <sys/syscall.h>
#include <sys/mman.h>
#include <unistd.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>

typedef struct sqpoll_state_node {
    const cwist_sqpoll_ring_t *ring;
    int ring_fd;
    _Atomic uint32_t *sq_flags;
    void *cq_ring;
    size_t cq_ring_sz;
    bool cq_single_mmap;
    _Atomic uint32_t *cq_head;
    _Atomic uint32_t *cq_tail;
    struct sqpoll_state_node *next;
} sqpoll_state_node_t;

typedef struct sqpoll_cached_ptrs {
    const cwist_sqpoll_ring_t *ring;
    int ring_fd;
    uint64_t gen;
    _Atomic uint32_t *sq_flags;
    _Atomic uint32_t *cq_head;
    _Atomic uint32_t *cq_tail;
} sqpoll_cached_ptrs_t;

static pthread_mutex_t g_sqpoll_state_lock = PTHREAD_MUTEX_INITIALIZER;
static sqpoll_state_node_t *g_sqpoll_state_head = NULL;
static _Atomic uint64_t g_sqpoll_state_gen = 1;
static _Thread_local sqpoll_cached_ptrs_t t_sqpoll_cache;

static bool sqpoll_register_state(const cwist_sqpoll_ring_t *r, int ring_fd,
                                  _Atomic uint32_t *sq_flags, void *cq_ring, size_t cq_ring_sz,
                                  bool cq_single_mmap, _Atomic uint32_t *cq_head,
                                  _Atomic uint32_t *cq_tail) {
    pthread_mutex_lock(&g_sqpoll_state_lock);
    /* Re-initializing the same ring struct without an intervening destroy must
     * recycle the previous entry instead of leaking a list node. */
    for (sqpoll_state_node_t *cur = g_sqpoll_state_head; cur; cur = cur->next) {
        if (cur->ring == r) {
            if (!cur->cq_single_mmap && cur->cq_ring && cur->cq_ring_sz) {
                munmap(cur->cq_ring, cur->cq_ring_sz);
            }
            cur->ring_fd = ring_fd;
            cur->sq_flags = sq_flags;
            cur->cq_ring = cq_ring;
            cur->cq_ring_sz = cq_ring_sz;
            cur->cq_single_mmap = cq_single_mmap;
            cur->cq_head = cq_head;
            cur->cq_tail = cq_tail;
            atomic_fetch_add_explicit(&g_sqpoll_state_gen, 1, memory_order_release);
            pthread_mutex_unlock(&g_sqpoll_state_lock);
            return true;
        }
    }

    sqpoll_state_node_t *node = (sqpoll_state_node_t *)cwist_alloc(sizeof(*node));
    if (!node) {
        pthread_mutex_unlock(&g_sqpoll_state_lock);
        return false;
    }
    if (cwist_full_gc_enabled()) cwist_gc_scope_disown(node);
    node->ring = r;
    node->ring_fd = ring_fd;
    node->sq_flags = sq_flags;
    node->cq_ring = cq_ring;
    node->cq_ring_sz = cq_ring_sz;
    node->cq_single_mmap = cq_single_mmap;
    node->cq_head = cq_head;
    node->cq_tail = cq_tail;
    node->next = g_sqpoll_state_head;
    g_sqpoll_state_head = node;
    atomic_fetch_add_explicit(&g_sqpoll_state_gen, 1, memory_order_release);
    pthread_mutex_unlock(&g_sqpoll_state_lock);
    return true;
}

static sqpoll_cached_ptrs_t sqpoll_lookup_state(const cwist_sqpoll_ring_t *r) {
    uint64_t gen = atomic_load_explicit(&g_sqpoll_state_gen, memory_order_acquire);
    if (t_sqpoll_cache.gen == gen && t_sqpoll_cache.ring == r &&
        t_sqpoll_cache.ring_fd == r->ring_fd) {
        return t_sqpoll_cache;
    }
    sqpoll_cached_ptrs_t out;
    memset(&out, 0, sizeof(out));
    pthread_mutex_lock(&g_sqpoll_state_lock);
    gen = atomic_load_explicit(&g_sqpoll_state_gen, memory_order_acquire);
    for (sqpoll_state_node_t *cur = g_sqpoll_state_head; cur; cur = cur->next) {
        if (cur->ring == r && cur->ring_fd == r->ring_fd) {
            out.ring = r;
            out.ring_fd = r->ring_fd;
            out.gen = gen;
            out.sq_flags = cur->sq_flags;
            out.cq_head = cur->cq_head;
            out.cq_tail = cur->cq_tail;
            t_sqpoll_cache = out;
            break;
        }
    }
    pthread_mutex_unlock(&g_sqpoll_state_lock);
    return out;
}

static void sqpoll_unregister_state(const cwist_sqpoll_ring_t *r) {
    void *cq_unmap = NULL;
    size_t cq_unmap_sz = 0;
    pthread_mutex_lock(&g_sqpoll_state_lock);
    sqpoll_state_node_t **pp = &g_sqpoll_state_head;
    while (*pp) {
        if ((*pp)->ring == r && (*pp)->ring_fd == r->ring_fd) {
            sqpoll_state_node_t *victim = *pp;
            *pp = victim->next;
            if (!victim->cq_single_mmap && victim->cq_ring && victim->cq_ring_sz) {
                cq_unmap = victim->cq_ring;
                cq_unmap_sz = victim->cq_ring_sz;
            }
            cwist_free(victim);
            atomic_fetch_add_explicit(&g_sqpoll_state_gen, 1, memory_order_release);
            break;
        }
        pp = &(*pp)->next;
    }
    pthread_mutex_unlock(&g_sqpoll_state_lock);
    if (cq_unmap && cq_unmap_sz) {
        munmap(cq_unmap, cq_unmap_sz);
    }
}

/**
 * @brief Invoke the io_uring_setup syscall.
 *
 * @param entries Number of submission queue entries to request.
 * @param params  io_uring_params filled in by the kernel on success.
 * @return Ring file descriptor on success, or -1 with errno set by the syscall.
 */
static inline int sqpoll_io_uring_setup(unsigned entries, struct io_uring_params *p) {
    return (int)syscall(__NR_io_uring_setup, entries, p);
}

static inline int sqpoll_io_uring_enter(int fd, unsigned to_submit, unsigned min_complete,
                                        unsigned flags) {
    return (int)syscall(__NR_io_uring_enter, fd, to_submit, min_complete, flags, NULL, 0);
}

/**
 * @brief Initialize an SQPOLL io_uring ring for send operations.
 *
 * Creates the ring with IORING_SETUP_SQPOLL so a kernel thread polls the
 * submission queue, and mmaps the SQ ring, CQ ring, and SQE array as shared
 * memory so completions are drained before the CQ ring can overflow.
 *
 * @param r                 Ring state to initialize; zeroed before use.
 * @param entries           Requested submission queue size (must be non-zero).
 * @param sq_thread_idle_ms Idle timeout for the kernel SQ thread; 0 selects
 *                          the default of 2000 ms.
 * @return 0 on success, -1 on failure (invalid arguments, or the ring file
 *         descriptor or any mmap failed; all resources are released).
 */
int cwist_io_uring_init_sqpoll(cwist_sqpoll_ring_t *r, unsigned entries,
                               unsigned sq_thread_idle_ms) {
    if (!r || entries == 0) return -1;
    memset(r, 0, sizeof(*r));

    struct io_uring_params p;
    memset(&p, 0, sizeof(p));
    p.flags = IORING_SETUP_SQPOLL;
    p.sq_thread_idle = sq_thread_idle_ms ? sq_thread_idle_ms : 2000;

    int fd = sqpoll_io_uring_setup(entries, &p);
    if (fd < 0) {
        return -1;
    }

    if (p.sq_entries == 0 || p.cq_entries == 0
#if SIZE_MAX <= UINT32_MAX
        || p.sq_entries > (SIZE_MAX - (size_t)p.sq_off.array) / sizeof(uint32_t)
        || p.sq_entries > SIZE_MAX / sizeof(struct io_uring_sqe)
        || p.cq_entries > (SIZE_MAX - (size_t)p.cq_off.cqes) / sizeof(struct io_uring_cqe)
#endif
    ) {
        close(fd);
        return -1;
    }

    r->ring_fd = fd;
    r->entries = p.sq_entries;

    size_t sq_sz = (size_t)p.sq_off.array + (size_t)p.sq_entries * sizeof(uint32_t);
#if SIZE_MAX <= UINT32_MAX
    if ((size_t)p.sq_off.flags > SIZE_MAX - sizeof(uint32_t) ||
        (size_t)p.cq_off.head > SIZE_MAX - sizeof(uint32_t) ||
        (size_t)p.cq_off.tail > SIZE_MAX - sizeof(uint32_t)) {
        close(fd);
        memset(r, 0, sizeof(*r));
        return -1;
    }
#endif
    size_t flags_end = (size_t)p.sq_off.flags + sizeof(uint32_t);
    if (sq_sz < flags_end) sq_sz = flags_end;

    size_t cq_sz = (size_t)p.cq_off.cqes + (size_t)p.cq_entries * sizeof(struct io_uring_cqe);
    size_t cq_head_end = (size_t)p.cq_off.head + sizeof(uint32_t);
    size_t cq_tail_end = (size_t)p.cq_off.tail + sizeof(uint32_t);
    if (cq_sz < cq_head_end) cq_sz = cq_head_end;
    if (cq_sz < cq_tail_end) cq_sz = cq_tail_end;

    bool single_mmap = (p.features & IORING_FEAT_SINGLE_MMAP) != 0;
    if (single_mmap && sq_sz < cq_sz) {
        sq_sz = cq_sz;
    }

    void *sq_ptr = mmap(NULL, sq_sz, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_POPULATE, fd,
                        IORING_OFF_SQ_RING);
    if (sq_ptr == MAP_FAILED) {
        close(fd);
        memset(r, 0, sizeof(*r));
        return -1;
    }
    r->sq_ring = sq_ptr;
    r->sq_ring_sz = sq_sz;

    void *cq_ptr = sq_ptr;
    if (!single_mmap) {
        cq_ptr = mmap(NULL, cq_sz, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_POPULATE, fd,
                      IORING_OFF_CQ_RING);
        if (cq_ptr == MAP_FAILED) {
            munmap(sq_ptr, sq_sz);
            close(fd);
            memset(r, 0, sizeof(*r));
            return -1;
        }
    }

    r->sq_head = (_Atomic uint32_t *)((uint8_t *)sq_ptr + p.sq_off.head);
    r->sq_tail = (_Atomic uint32_t *)((uint8_t *)sq_ptr + p.sq_off.tail);
    r->sq_ring_mask = (uint32_t *)((uint8_t *)sq_ptr + p.sq_off.ring_mask);
    r->sq_array = (uint32_t *)((uint8_t *)sq_ptr + p.sq_off.array);
    _Atomic uint32_t *sq_flags = (_Atomic uint32_t *)((uint8_t *)sq_ptr + p.sq_off.flags);
    _Atomic uint32_t *cq_head = (_Atomic uint32_t *)((uint8_t *)cq_ptr + p.cq_off.head);
    _Atomic uint32_t *cq_tail = (_Atomic uint32_t *)((uint8_t *)cq_ptr + p.cq_off.tail);

    size_t sqes_sz = (size_t)p.sq_entries * sizeof(struct io_uring_sqe);
    void *sqes_ptr =
        mmap(NULL, sqes_sz, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_POPULATE, fd, IORING_OFF_SQES);
    if (sqes_ptr == MAP_FAILED) {
        if (!single_mmap) munmap(cq_ptr, cq_sz);
        munmap(sq_ptr, sq_sz);
        close(fd);
        memset(r, 0, sizeof(*r));
        return -1;
    }
    if (!sqpoll_register_state(r, fd, sq_flags, cq_ptr, cq_sz, single_mmap, cq_head, cq_tail)) {
        munmap(sqes_ptr, sqes_sz);
        if (!single_mmap) munmap(cq_ptr, cq_sz);
        munmap(sq_ptr, sq_sz);
        close(fd);
        memset(r, 0, sizeof(*r));
        return -1;
    }
    r->sqes_sz = sqes_sz;
    r->sqes = (struct io_uring_sqe *)sqes_ptr;
    r->active = true;

    return 0;
}

/**
 * @brief Queue a SEND operation on the SQPOLL submission ring.
 *
 * Not thread-safe: the caller must serialize submissions. Non-blocking: if
 * the submission queue is full, no SQE is posted. Any completed CQEs are
 * drained before submitting so the kernel CQ ring does not overflow.
 *
 * @param r         Active ring initialized by cwist_io_uring_init_sqpoll().
 * @param fd        Socket file descriptor to send on.
 * @param buf       Buffer to send; must remain valid until the operation completes.
 * @param len       Number of bytes to send.
 * @param user_data Value carried through to the completion for this operation.
 * @retval true  The SQE was posted to the submission queue.
 * @retval false The ring is NULL or inactive, or the submission queue is full.
 */
bool cwist_io_uring_sqpoll_send(cwist_sqpoll_ring_t *r, int fd, const void *buf, size_t len,
                                uint64_t user_data) {
    if (!r || !r->active || len > UINT32_MAX) return false;

    sqpoll_cached_ptrs_t st = sqpoll_lookup_state(r);
    /* Reap any completed CQEs before submitting so the kernel CQ ring never
     * accumulates unreaped entries into IORING_SQ_CQ_OVERFLOW. */
    if (st.cq_head && st.cq_tail) {
        uint32_t c_head = atomic_load_explicit(st.cq_head, memory_order_relaxed);
        uint32_t c_tail = atomic_load_explicit(st.cq_tail, memory_order_acquire);
        if (c_head != c_tail) {
            atomic_store_explicit(st.cq_head, c_tail, memory_order_release);
        }
    }
    if (st.sq_flags &&
        (atomic_load_explicit(st.sq_flags, memory_order_relaxed) & IORING_SQ_CQ_OVERFLOW)) {
        (void)sqpoll_io_uring_enter(r->ring_fd, 0, 0, IORING_ENTER_GETEVENTS);
        if (st.cq_head && st.cq_tail) {
            uint32_t c_tail = atomic_load_explicit(st.cq_tail, memory_order_acquire);
            atomic_store_explicit(st.cq_head, c_tail, memory_order_release);
        }
    }

    uint32_t tail = atomic_load_explicit(r->sq_tail, memory_order_relaxed);
    uint32_t head = atomic_load_explicit(r->sq_head, memory_order_acquire);

    if (tail - head >= r->entries) {
        return false;
    }

    uint32_t idx = tail & (*r->sq_ring_mask);
    struct io_uring_sqe *sqe = &r->sqes[idx];

    memset(sqe, 0, sizeof(*sqe));
    sqe->opcode = IORING_OP_SEND;
    sqe->fd = fd;
    sqe->addr = (uint64_t)(uintptr_t)buf;
    sqe->len = (uint32_t)len;
    sqe->flags = 0;
    sqe->user_data = user_data;

    r->sq_array[idx] = idx;
    atomic_store_explicit(r->sq_tail, tail + 1, memory_order_release);
    /* Full barrier required before reading sq_flags so the kernel SQ thread
     * observes the updated tail before deciding whether to sleep. */
    atomic_thread_fence(memory_order_seq_cst);
    if (st.sq_flags &&
        (atomic_load_explicit(st.sq_flags, memory_order_relaxed) & IORING_SQ_NEED_WAKEUP)) {
        (void)sqpoll_io_uring_enter(r->ring_fd, 0, 0, IORING_ENTER_SQ_WAKEUP);
    }
    return true;
}

/**
 * @brief Tear down an SQPOLL ring and release its resources.
 *
 * Unmaps the SQE array, CQ ring, and SQ ring, closes the ring file descriptor,
 * and zeroes the ring state so a subsequent destroy is a no-op. Safe to call on
 * a NULL or already-destroyed ring.
 *
 * @param r Ring to destroy.
 */
void cwist_io_uring_destroy_sqpoll(cwist_sqpoll_ring_t *r) {
    if (!r || !r->active) return;
    sqpoll_unregister_state(r);
    if (r->sqes && r->sqes_sz) {
        munmap(r->sqes, r->sqes_sz);
    }
    if (r->sq_ring && r->sq_ring_sz) {
        munmap(r->sq_ring, r->sq_ring_sz);
    }
    if (r->ring_fd >= 0) {
        close(r->ring_fd);
    }
    memset(r, 0, sizeof(*r));
}
#endif
