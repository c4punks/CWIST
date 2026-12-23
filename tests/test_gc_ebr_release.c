#define _POSIX_C_SOURCE 200809L
/* Exercises the "exactly-once release" pattern for a value shared by two
 * sibling references that can be torn down from either side concurrently:
 *
 *   holder.ref_a and holder.ref_b both point at the same heap block. Either
 *   side may decide to release it first, and only one of them may actually
 *   detach the pair and free the shared block; the other must back off.
 *
 * The release itself goes through cwist_ebr_free() instead of cwist_free()
 * so that a reader on some other thread, wrapped in
 * ttak_epoch_enter()/ttak_epoch_exit(), can never observe a freed block --
 * the real free is deferred until cwist_gc_pipeline_tick() confirms every
 * thread has moved past the epoch the release happened in.
 */
#include <cwist/core/mem/alloc.h>
#include <cwist/core/mem/gc.h>
#include <ttak/mem/epoch.h>
#include <assert.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>

typedef struct {
    void *ref_a;
    void *ref_b;
} dual_ref_t;

typedef struct {
    dual_ref_t *holder;
    cwist_release_guard_t *guard;
    atomic_int *release_count;
} racer_arg_t;

/* One racer's attempt to tear the shared block down. Whichever of the two
 * concurrent callers wins cwist_release_guard_acquire() performs the
 * detach + deferred free; the loser is a no-op. */
static void *racer_main(void *arg) {
    racer_arg_t *a = (racer_arg_t *)arg;

    if (cwist_release_guard_acquire(a->guard)) {
        void *shared = a->holder->ref_a;
        a->holder->ref_a = NULL;
        a->holder->ref_b = NULL;
        atomic_fetch_add(a->release_count, 1);
        cwist_ebr_free(shared);
    }

    /* Short-lived helper thread: leave the epoch's active-thread list so it
     * cannot block a future ttak_epoch_reclaim() forever. */
    ttak_epoch_deregister_thread();
    return NULL;
}

/* A reader that repeatedly accesses the shared block through holder.ref_a
 * while the two racers above may be tearing it down. Every access is
 * wrapped in ttak_epoch_enter()/ttak_epoch_exit() so cwist_ebr_free()'s
 * deferred release can never land while this thread is mid-read. */
static void *reader_main(void *arg) {
    dual_ref_t *holder = (dual_ref_t *)arg;
    for (int i = 0; i < 1000; i++) {
        ttak_epoch_enter();
        void *seen = holder->ref_a;
        if (seen) {
            /* Touch the memory to make a use-after-free observable under
             * a sanitizer if the deferred-free guarantee ever broke. */
            volatile char probe = *(volatile char *)seen;
            (void)probe;
        }
        ttak_epoch_exit();
    }
    ttak_epoch_deregister_thread();
    return NULL;
}

typedef struct {
    cwist_gc_t *gc;
    atomic_int stop;
} reg_stress_arg_t;

static void *reg_stress_main(void *arg) {
    reg_stress_arg_t *a = arg;
    while (!atomic_load_explicit(&a->stop, memory_order_acquire)) {
        void *p = cwist_alloc(32);
        if (!p) continue;
        if (cwist_full_gc_enabled()) cwist_gc_scope_disown(p);
        cwist_reg_ptr_sized(a->gc, p, 32);
        cwist_free(p);
    }
    ttak_epoch_deregister_thread();
    return NULL;
}

typedef struct {
    cwist_gc_t *gc;
    atomic_int registered;
    atomic_int shutdown_done;
} reg_handoff_arg_t;

static void *reg_handoff_thread(void *arg) {
    reg_handoff_arg_t *a = (reg_handoff_arg_t *)arg;
    size_t before = cwist_gc_scope_pending_count();
    void *p = cwist_alloc(64);
    assert(p != NULL);
    assert(cwist_gc_scope_pending_count() == before + 1);
    /* Transfer ownership to a->gc without calling cwist_gc_scope_disown():
     * cwist_reg_ptr() must untrack @p from this thread's full-GC pending set. */
    cwist_reg_ptr(a->gc, p);
    assert(cwist_gc_scope_pending_count() == before);
    atomic_store_explicit(&a->registered, 1, memory_order_release);
    while (!atomic_load_explicit(&a->shutdown_done, memory_order_acquire)) {
        sched_yield();
    }
    /* Both an explicit flush and thread exit must not double-free @p. */
    cwist_gc_scope_flush();
    ttak_epoch_deregister_thread();
    return NULL;
}

typedef struct {
    void *shared;
    atomic_int in_epoch;
    atomic_int shutdown_done;
} ebr_pin_reader_arg_t;

static void *ebr_pin_reader(void *arg) {
    ebr_pin_reader_arg_t *a = (ebr_pin_reader_arg_t *)arg;
    ttak_epoch_enter();
    atomic_store_explicit(&a->in_epoch, 1, memory_order_release);
    while (!atomic_load_explicit(&a->shutdown_done, memory_order_acquire)) {
        sched_yield();
    }
    /* Must still be live because cwist_ebr_free() detached it from the GC
     * context before cwist_gc_shutdown() ran, and we hold an epoch pin. */
    assert(*(volatile unsigned char *)a->shared == 0x5Au);
    ttak_epoch_exit();
    ttak_epoch_deregister_thread();
    return NULL;
}

int main(void) {
    cwist_release_guard_t guard;
    atomic_int release_count = 0;

    void *shared = cwist_ebr_alloc(sizeof(int));
    assert(shared != NULL);
    *(int *)shared = 42;

    dual_ref_t holder = {.ref_a = shared, .ref_b = shared};
    cwist_release_guard_init(&guard);

    racer_arg_t arg_a = {&holder, &guard, &release_count};
    racer_arg_t arg_b = {&holder, &guard, &release_count};

    pthread_t reader, racer_a, racer_b;
    assert(pthread_create(&reader, NULL, reader_main, &holder) == 0);
    assert(pthread_create(&racer_a, NULL, racer_main, &arg_a) == 0);
    assert(pthread_create(&racer_b, NULL, racer_main, &arg_b) == 0);

    pthread_join(reader, NULL);
    pthread_join(racer_a, NULL);
    pthread_join(racer_b, NULL);

    /* Exactly one of the two racers must have won the guard. */
    assert(atomic_load(&release_count) == 1);
    assert(holder.ref_a == NULL);
    assert(holder.ref_b == NULL);

    /* Drive the EBR pipeline until the deferred free actually runs. Every
     * racer/reader thread already deregistered above, so this converges
     * in a bounded number of ticks. */
    for (int i = 0; i < 16; i++) {
        cwist_gc_pipeline_tick();
    }

    /* Under full GC the block from cwist_ebr_alloc() is tracked by the
     * allocating thread.  cwist_ebr_free() retires it, so it must also leave
     * that thread's pending set; otherwise the scope flush (or the thread
     * exit sweep) retires it a second time and it is freed twice. */
    cwist_full_gc(true);
    size_t pending_before = cwist_gc_scope_pending_count();
    void *tracked = cwist_ebr_alloc(64);
    assert(tracked != NULL);
    assert(cwist_gc_scope_pending_count() == pending_before + 1);
    cwist_ebr_free(tracked);
    assert(cwist_gc_scope_pending_count() == pending_before);
    cwist_gc_scope_flush();
    for (int i = 0; i < 16; i++) {
        cwist_gc_pipeline_tick();
    }

    /* Stress cwist_reg_ptr_sized() and cwist_free() concurrently on the same
     * GC context, then verify idempotent cwist_gc_shutdown(). */
    cwist_gc_t stress_gc = {0};
    cwist_gc(&stress_gc, true);
    reg_stress_arg_t stress_arg = {.gc = &stress_gc, .stop = 0};
    pthread_t st1, st2;
    assert(pthread_create(&st1, NULL, reg_stress_main, &stress_arg) == 0);
    assert(pthread_create(&st2, NULL, reg_stress_main, &stress_arg) == 0);
    for (int iter = 0; iter < 500; iter++) {
        void *p = cwist_alloc(32);
        assert(p != NULL);
        if (cwist_full_gc_enabled()) cwist_gc_scope_disown(p);
        cwist_reg_ptr_sized(&stress_gc, p, 32);
        cwist_free(p);
    }
    atomic_store_explicit(&stress_arg.stop, 1, memory_order_release);
    pthread_join(st1, NULL);
    pthread_join(st2, NULL);
    for (int i = 0; i < 32; i++) {
        void *p = cwist_alloc(32);
        assert(p != NULL);
        if (cwist_full_gc_enabled()) cwist_gc_scope_disown(p);
        cwist_reg_ptr_sized(&stress_gc, p, 32);
    }
    cwist_gc_shutdown(&stress_gc);
    cwist_gc_shutdown(&stress_gc);

    /* Issue #1914 (1): cwist_reg_ptr() under full-GC untracks from the
     * allocating thread's TLS pending set so cross-thread cwist_gc_shutdown()
     * followed by flush/exit on the allocating thread does not double-free. */
    cwist_gc_t handoff_gc = {0};
    cwist_gc(&handoff_gc, true);
    reg_handoff_arg_t handoff = {.gc = &handoff_gc, .registered = 0, .shutdown_done = 0};
    pthread_t ht;
    assert(pthread_create(&ht, NULL, reg_handoff_thread, &handoff) == 0);
    while (!atomic_load_explicit(&handoff.registered, memory_order_acquire)) {
        sched_yield();
    }
    cwist_gc_shutdown(&handoff_gc);
    atomic_store_explicit(&handoff.shutdown_done, 1, memory_order_release);
    pthread_join(ht, NULL);

    /* Issue #1914 (2): cwist_ebr_free() detaches a cwist_reg_ptr() block from
     * its GC context so cwist_gc_shutdown() during an active EBR epoch pin
     * neither UAFs the reader nor double-frees on later reclamation. */
    cwist_gc_t ebr_gc = {0};
    cwist_gc(&ebr_gc, true);
    unsigned char *pinned = (unsigned char *)cwist_alloc(64);
    assert(pinned != NULL);
    *pinned = 0x5Au;
    cwist_reg_ptr_sized(&ebr_gc, pinned, 64);
    ebr_pin_reader_arg_t pin_arg = {.shared = pinned, .in_epoch = 0, .shutdown_done = 0};
    pthread_t pin_reader;
    assert(pthread_create(&pin_reader, NULL, ebr_pin_reader, &pin_arg) == 0);
    while (!atomic_load_explicit(&pin_arg.in_epoch, memory_order_acquire)) {
        sched_yield();
    }
    cwist_ebr_free(pinned);
    cwist_gc_shutdown(&ebr_gc);
    atomic_store_explicit(&pin_arg.shutdown_done, 1, memory_order_release);
    pthread_join(pin_reader, NULL);
    for (int i = 0; i < 16; i++) {
        cwist_gc_pipeline_tick();
    }

    /* Issue #1914: cwist_realloc() on a registered pointer keeps ownership in
     * the GC context rather than putting it back onto TLS pending scope. */
    cwist_gc_t realloc_gc = {0};
    cwist_gc(&realloc_gc, true);
    size_t pending_before_realloc = cwist_gc_scope_pending_count();
    void *rp = cwist_alloc(32);
    assert(rp != NULL);
    cwist_reg_ptr_sized(&realloc_gc, rp, 32);
    assert(cwist_gc_scope_pending_count() == pending_before_realloc);
    rp = cwist_realloc(rp, 256);
    assert(rp != NULL);
    assert(cwist_gc_scope_pending_count() == pending_before_realloc);
    cwist_gc_shutdown(&realloc_gc);
    cwist_gc_scope_flush();
    for (int i = 0; i < 16; i++) {
        cwist_gc_pipeline_tick();
    }

    printf("test_gc_ebr_release: ok (released=%d)\n", atomic_load(&release_count));
    return 0;
}
