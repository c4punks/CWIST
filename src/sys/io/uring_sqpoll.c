#if defined(__linux__)
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <cwist/sys/io/uring_sqpoll.h>
#include <sys/syscall.h>
#include <sys/mman.h>
#include <unistd.h>
#include <string.h>
#include <errno.h>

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

    r->ring_fd = fd;
    r->entries = p.sq_entries;

    size_t sq_sz = p.sq_off.array + p.sq_entries * sizeof(uint32_t);
    void *sq_ptr = mmap(NULL, sq_sz, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_POPULATE, fd,
                        IORING_OFF_SQ_RING);
    if (sq_ptr == MAP_FAILED) {
        close(fd);
        return -1;
    }
    r->sq_ring = sq_ptr;
    r->sq_ring_sz = sq_sz;

    r->sq_head = (_Atomic uint32_t *)((uint8_t *)sq_ptr + p.sq_off.head);
    r->sq_tail = (_Atomic uint32_t *)((uint8_t *)sq_ptr + p.sq_off.tail);
    r->sq_ring_mask = (uint32_t *)((uint8_t *)sq_ptr + p.sq_off.ring_mask);
    r->sq_array = (uint32_t *)((uint8_t *)sq_ptr + p.sq_off.array);

    size_t sqes_sz = p.sq_entries * sizeof(struct io_uring_sqe);
    void *sqes_ptr =
        mmap(NULL, sqes_sz, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_POPULATE, fd, IORING_OFF_SQES);
    if (sqes_ptr == MAP_FAILED) {
        munmap(sq_ptr, sq_sz);
        close(fd);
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
