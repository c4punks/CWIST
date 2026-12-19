#if defined(__linux__)
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <cwist/sys/io/uring_sqpoll.h>
#include <sys/syscall.h>
#include <sys/mman.h>
#include <unistd.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>

typedef struct sqpoll_flags_node {
    const cwist_sqpoll_ring_t *ring;
    int ring_fd;
    _Atomic uint32_t *sq_flags;
    struct sqpoll_flags_node *next;
} sqpoll_flags_node_t;

static pthread_mutex_t g_sqpoll_flags_lock = PTHREAD_MUTEX_INITIALIZER;
static sqpoll_flags_node_t *g_sqpoll_flags_head = NULL;

static bool sqpoll_register_flags(const cwist_sqpoll_ring_t *r, int ring_fd,
                                  _Atomic uint32_t *sq_flags) {
    sqpoll_flags_node_t *node = (sqpoll_flags_node_t *)malloc(sizeof(*node));
    if (!node) return false;
    node->ring = r;
    node->ring_fd = ring_fd;
    node->sq_flags = sq_flags;
    pthread_mutex_lock(&g_sqpoll_flags_lock);
    node->next = g_sqpoll_flags_head;
    g_sqpoll_flags_head = node;
    pthread_mutex_unlock(&g_sqpoll_flags_lock);
    return true;
}

static _Atomic uint32_t *sqpoll_lookup_flags(const cwist_sqpoll_ring_t *r) {
    _Atomic uint32_t *flags = NULL;
    pthread_mutex_lock(&g_sqpoll_flags_lock);
    for (sqpoll_flags_node_t *cur = g_sqpoll_flags_head; cur; cur = cur->next) {
        if (cur->ring == r && cur->ring_fd == r->ring_fd) {
            flags = cur->sq_flags;
            break;
        }
    }
    pthread_mutex_unlock(&g_sqpoll_flags_lock);
    return flags;
}

static void sqpoll_unregister_flags(const cwist_sqpoll_ring_t *r) {
    pthread_mutex_lock(&g_sqpoll_flags_lock);
    sqpoll_flags_node_t **pp = &g_sqpoll_flags_head;
    while (*pp) {
        if ((*pp)->ring == r && (*pp)->ring_fd == r->ring_fd) {
            sqpoll_flags_node_t *victim = *pp;
            *pp = victim->next;
            free(victim);
            break;
        }
        pp = &(*pp)->next;
    }
    pthread_mutex_unlock(&g_sqpoll_flags_lock);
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
 * @brief Initialize an SQPOLL io_uring ring for submission-only send operations.
 *
 * Creates the ring with IORING_SETUP_SQPOLL so a kernel thread polls the
 * submission queue, and mmaps the SQ ring and SQE array as shared memory.
 *
 * @param r                 Ring state to initialize; zeroed before use.
 * @param entries           Requested submission queue size (must be non-zero).
 * @param sq_thread_idle_ms Idle timeout for the kernel SQ thread; 0 selects
 *                          the default of 2000 ms.
 * @return 0 on success, -1 on failure (invalid arguments, or the ring file
 *         descriptor or either mmap failed; all resources are released).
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

    if (p.sq_entries == 0
#if SIZE_MAX <= UINT32_MAX
        || p.sq_entries > (SIZE_MAX - (size_t)p.sq_off.array) / sizeof(uint32_t)
        || p.sq_entries > SIZE_MAX / sizeof(struct io_uring_sqe)
#endif
    ) {
        close(fd);
        return -1;
    }

    r->ring_fd = fd;
    r->entries = p.sq_entries;

    size_t sq_sz = (size_t)p.sq_off.array + (size_t)p.sq_entries * sizeof(uint32_t);
#if SIZE_MAX <= UINT32_MAX
    if ((size_t)p.sq_off.flags > SIZE_MAX - sizeof(uint32_t)) {
        close(fd);
        memset(r, 0, sizeof(*r));
        return -1;
    }
#endif
    size_t flags_end = (size_t)p.sq_off.flags + sizeof(uint32_t);
    if (sq_sz < flags_end) sq_sz = flags_end;

    void *sq_ptr = mmap(NULL, sq_sz, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_POPULATE, fd,
                        IORING_OFF_SQ_RING);
    if (sq_ptr == MAP_FAILED) {
        close(fd);
        memset(r, 0, sizeof(*r));
        return -1;
    }
    r->sq_ring = sq_ptr;
    r->sq_ring_sz = sq_sz;

    r->sq_head = (_Atomic uint32_t *)((uint8_t *)sq_ptr + p.sq_off.head);
    r->sq_tail = (_Atomic uint32_t *)((uint8_t *)sq_ptr + p.sq_off.tail);
    r->sq_ring_mask = (uint32_t *)((uint8_t *)sq_ptr + p.sq_off.ring_mask);
    r->sq_array = (uint32_t *)((uint8_t *)sq_ptr + p.sq_off.array);
    _Atomic uint32_t *sq_flags = (_Atomic uint32_t *)((uint8_t *)sq_ptr + p.sq_off.flags);

    size_t sqes_sz = (size_t)p.sq_entries * sizeof(struct io_uring_sqe);
    void *sqes_ptr =
        mmap(NULL, sqes_sz, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_POPULATE, fd, IORING_OFF_SQES);
    if (sqes_ptr == MAP_FAILED) {
        munmap(sq_ptr, sq_sz);
        close(fd);
        memset(r, 0, sizeof(*r));
        return -1;
    }
    if (!sqpoll_register_flags(r, fd, sq_flags)) {
        munmap(sqes_ptr, sqes_sz);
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
 * the submission queue is full, no SQE is posted.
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
    _Atomic uint32_t *sq_flags = sqpoll_lookup_flags(r);
    if (sq_flags &&
        (atomic_load_explicit(sq_flags, memory_order_relaxed) & IORING_SQ_NEED_WAKEUP)) {
        (void)sqpoll_io_uring_enter(r->ring_fd, 0, 0, IORING_ENTER_SQ_WAKEUP);
    }
    return true;
}

/**
 * @brief Tear down an SQPOLL ring and release its resources.
 *
 * Unmaps the SQE array and SQ ring, closes the ring file descriptor, and
 * zeroes the ring state so a subsequent destroy is a no-op. Safe to call on
 * a NULL or already-destroyed ring.
 *
 * @param r Ring to destroy.
 */
void cwist_io_uring_destroy_sqpoll(cwist_sqpoll_ring_t *r) {
    if (!r || !r->active) return;
    sqpoll_unregister_flags(r);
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
