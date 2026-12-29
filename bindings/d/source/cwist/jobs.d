/**
 * Background work: the in-process `Scheduler` (immediate and delayed
 * jobs) and the durable `JobQueue` over Redis or NATS JetStream.
 */
module cwist.jobs;

import cwist.app : App;
import cwist.base;
import cwist.c;
import cwist.nats : Nats;
import cwist.redis : Redis;

private extern (C) void jobTrampoline(void* arg) nothrow
{
    auto ts = ThreadScope.enter();
    scope (exit)
        ts.leave();
    try
        (cast(Box!(void delegate())*) arg).fn();
    catch (Throwable)
    {
        // A job has nobody to report to.
    }
    unrootBox(arg);
}

private extern (C) void jobDropped(void* arg) nothrow
{
    unrootBox(arg);
}

/**
 * A pool of worker threads for immediate and delayed jobs. Thread-safe.
 * Owns the scheduler unless it is a view from `App.scheduler`.
 * Non-copyable. An exception from a job is dropped.
 */
struct Scheduler
{
    private cwist_scheduler_t* raw;
    private bool borrowed;

    @disable this(this);

    /// A scheduler with `workers` threads (0 is taken as 1).
    static Scheduler create(size_t workers, size_t queueCapacity = 1024) @trusted
    {
        Scheduler s;
        s.raw = cwist_scheduler_create(workers, queueCapacity);
        if (s.raw is null)
            throw new CwistException("cannot create the scheduler");
        return s;
    }

    /// A non-owning view of a C scheduler.
    static Scheduler borrow(cwist_scheduler_t* scheduler) @system
    {
        Scheduler s;
        s.raw = scheduler;
        s.borrowed = true;
        return s;
    }

    ~this() @trusted
    {
        close();
    }

    cwist_scheduler_t* ptr() @safe pure nothrow @nogc
    {
        return raw;
    }

    bool isNull() const @safe pure nothrow @nogc
    {
        return raw is null;
    }

    private cwist_scheduler_t* live() @safe
    {
        if (raw is null)
            throw new CwistException("scheduler is closed");
        return raw;
    }

    /// Runs `job` as soon as a worker is free. False when the scheduler is stopping.
    bool submit(void delegate() job) @trusted
    {
        auto s = live();
        auto box = rootBox(job);
        if (cwist_scheduler_submit(s, &jobTrampoline, box))
            return true;
        unrootBox(box);
        return false;
    }

    /// Runs `job` after `delayMs` milliseconds. False on failure.
    bool schedule(void delegate() job, ulong delayMs) @trusted
    {
        auto s = live();
        auto box = rootBox(job);
        if (cwist_scheduler_schedule(s, &jobTrampoline, box, delayMs))
            return true;
        unrootBox(box);
        return false;
    }

    /// Delayed jobs that have not fired yet.
    size_t pendingCount() @trusted
    {
        return cwist_scheduler_pending_count(live());
    }

    /// Cancels every delayed job that has not fired yet; returns how many.
    size_t cancelPending() @trusted
    {
        return cwist_scheduler_cancel_pending(live(), &jobDropped);
    }

    /**
     * Stops an owned scheduler: immediate jobs already submitted still
     * run, delayed jobs that have not fired are dropped. A view is only
     * cleared. Idempotent.
     */
    void close() @trusted
    {
        if (raw !is null && !borrowed)
        {
            cwist_scheduler_cancel_pending(raw, &jobDropped);
            cwist_scheduler_destroy(raw);
        }
        raw = null;
    }
}

/// Gives the app a background scheduler (`App.scheduler`).
ref App useScheduler(return ref App app, size_t workers, size_t queueCapacity = 1024) @trusted
{
    check(cwist_app_use_scheduler(app.ptr, workers, queueCapacity), "cannot create the application scheduler");
    return app;
}

/// The application's scheduler as a view (`isNull` when none is configured). The app owns it.
Scheduler scheduler(ref App app) @trusted
{
    return Scheduler.borrow(cwist_app_get_scheduler(app.ptr));
}

/// Settings of a durable queue; zero values select the C defaults.
struct JobQueueOptions
{
    string name; /// required
    string consumer; /// worker identity; null picks a unique one
    ulong visibilityTimeoutMs; /// default 30000
    uint maxRetries; /// deliveries before dead-lettering; default 5
    ulong retryDelayMs; /// delay before a nacked job is claimable again
}

/**
 * A claimed job. Owns the handle until `JobQueue.ack` or `nack` takes it;
 * a job that goes out of scope unacknowledged is claimable again after the
 * visibility timeout. Non-copyable.
 */
struct Job
{
    private cwist_job_t* raw;

    @disable this(this);

    ~this() @trusted
    {
        release();
    }

    bool isNull() const @safe pure nothrow @nogc
    {
        return raw is null;
    }

    private cwist_job_t* live() @safe
    {
        if (raw is null)
            throw new CwistException("job was already acknowledged or released");
        return raw;
    }

    /// The payload bytes; valid until the job is acknowledged or released.
    const(ubyte)[] payload() @trusted
    {
        size_t n;
        auto p = cast(const(ubyte)*) cwist_job_payload(live(), &n);
        return p is null ? null : p[0 .. n];
    }

    /// The type tag; null when the job has none.
    const(char)[] type() @trusted
    {
        return cstr(cwist_job_type(live()));
    }

    /// The backend delivery token.
    const(char)[] id() @trusted
    {
        return cstr(cwist_job_id(live()));
    }

    /// Deliveries so far, this one included.
    uint attempts() @trusted
    {
        return cwist_job_attempts(live());
    }

    /// Releases the handle without ack or nack. Idempotent.
    void release() @trusted
    {
        if (raw !is null)
        {
            cwist_job_destroy(raw);
            raw = null;
        }
    }
}

/**
 * A persistent, at-least-once job queue. The connection it was created
 * over must outlive it. Non-copyable; one thread at a time per handle.
 */
struct JobQueue
{
    private cwist_job_queue_t* raw;

    @disable this(this);

    private static cwist_job_queue_opts_t toC(ref const JobQueueOptions o) @trusted
    {
        cwist_job_queue_opts_t c;
        c.name = cz(o.name);
        c.consumer = czOpt(o.consumer);
        c.visibility_timeout_ms = o.visibilityTimeoutMs;
        c.max_retries = o.maxRetries;
        c.retry_delay_ms = o.retryDelayMs;
        return c;
    }

    /// A queue on a Redis stream with a consumer group.
    static JobQueue overRedis(ref Redis conn, JobQueueOptions options) @trusted
    {
        enforceCwist(conn.ptr !is null, "Redis connection is closed");
        auto c = toC(options);
        JobQueue q;
        q.raw = cwist_job_queue_create_redis(conn.ptr, &c);
        if (q.raw is null)
            throw new CwistException("cannot create the Redis job queue");
        return q;
    }

    /// A queue on a NATS JetStream stream with a durable pull consumer.
    static JobQueue overNats(ref Nats conn, JobQueueOptions options) @trusted
    {
        enforceCwist(conn.ptr !is null, "NATS connection is closed");
        auto c = toC(options);
        JobQueue q;
        q.raw = cwist_job_queue_create_nats(conn.ptr, &c);
        if (q.raw is null)
            throw new CwistException("cannot create the NATS job queue");
        return q;
    }

    ~this() @trusted
    {
        close();
    }

    cwist_job_queue_t* ptr() @safe pure nothrow @nogc
    {
        return raw;
    }

    private cwist_job_queue_t* live() @safe
    {
        if (raw is null)
            throw new CwistException("job queue is closed");
        return raw;
    }

    /// Persists a job; `type` is an optional tag.
    void enqueue(scope const(void)[] payload, scope const(char)[] type = null) @trusted
    {
        check(cwist_job_queue_enqueue(live(), payload.ptr, payload.length, czOpt(type)), "cannot enqueue the job");
    }

    /**
     * Persists a job scheduled to become claimable after `delayMs` milliseconds.
     * Returns the scheduled job identifier (or empty string if none was returned).
     */
    string enqueueDelayed(scope const(void)[] payload, ulong delayMs, scope const(char)[] type = null) @trusted
    {
        char[256] idBuf = 0;
        check(cwist_job_queue_enqueue_delayed(live(), czOpt(type), payload.ptr, payload.length,
                delayMs, idBuf.ptr, idBuf.length), "cannot enqueue delayed job");
        return cstr(idBuf.ptr).idup;
    }

    /// Refreshes the visibility lease of an in-flight claimed job: the queue's
    /// visibility timeout starts again from now. `extraMs` is only a hint that
    /// both Redis and NATS backends ignore, so it does not make the lease
    /// longer. Call this again before the visibility timeout runs out.
    void extendLease(ref Job job, ulong extraMs) @trusted
    {
        check(cwist_job_queue_extend_lease(live(), job.live(), extraMs), "cannot extend job lease");
    }

    /// Moves up to `maxCount` dead-lettered jobs back onto the ready queue; returns how many were replayed.
    size_t replayDead(size_t maxCount) @trusted
    {
        size_t replayed;
        check(cwist_job_queue_replay_dead(live(), maxCount, &replayed), "cannot replay dead-letter jobs");
        return replayed;
    }

    /// Claims one job, waiting up to `timeoutMs` (0: one poll). False when none appeared.
    bool claim(ulong timeoutMs, out Job job) @trusted
    {
        cwist_job_t* j;
        auto err = cwist_job_queue_claim(live(), timeoutMs, &j);
        scope (exit)
            cwist_error_dispose(&err);
        if (cwist_error_is_ok_extern(&err) && j !is null)
        {
            job.raw = j;
            return true;
        }
        const timedOut = err.errtype == CWIST_ERR_INT16 && err.error.err_i16 == CWIST_ERROR_TIMEOUT;
        if (!timedOut)
            throw new CwistException("cannot claim a job");
        return false;
    }

    /// Removes a claimed job for good; `job` is empty afterwards.
    void ack(ref Job job) @trusted
    {
        auto q = live();
        auto j = job.live();
        job.raw = null;
        check(cwist_job_queue_ack(q, j), "cannot acknowledge the job");
    }

    /// Returns a claimed job to the queue (or dead-letters it once retries are used up).
    void nack(ref Job job) @trusted
    {
        auto q = live();
        auto j = job.live();
        job.raw = null;
        check(cwist_job_queue_nack(q, j), "cannot return the job");
    }

    /// Jobs in the dead-letter store.
    ulong deadCount() @trusted
    {
        ulong n;
        check(cwist_job_queue_dead_count(live(), &n), "cannot read the dead-letter count");
        return n;
    }

    /// Releases the handle; the jobs stay in the backend. Idempotent.
    void close() @trusted
    {
        if (raw !is null)
        {
            cwist_job_queue_destroy(raw);
            raw = null;
        }
    }
}

unittest
{
    import core.atomic : atomicLoad, atomicOp;
    import core.thread : Thread;
    import core.time : dur;

    shared int ran;
    {
        auto s = Scheduler.create(2);
        assert(s.submit({ atomicOp!"+="(ran, 1); }));
        assert(s.submit({ throw new Exception("job failed"); }));
        assert(s.schedule({ atomicOp!"+="(ran, 10); }, 30));
        assert(s.schedule({ atomicOp!"+="(ran, 1000); }, 60_000));
        assert(s.schedule({ atomicOp!"+="(ran, 1000); }, 60_000));
        foreach (i; 0 .. 300)
        {
            if (atomicLoad(ran) == 11)
                break;
            Thread.sleep(dur!"msecs"(10));
        }
        assert(atomicLoad(ran) == 11);
        assert(s.pendingCount == 2);
        assert(s.cancelPending() == 2 && s.pendingCount == 0);
        assert(s.schedule({ atomicOp!"+="(ran, 1000); }, 60_000)); // dropped by close
        s.close();
        s.close();
        assert(throws({ s.submit({}); }));
    }
    assert(atomicLoad(ran) == 11);
    {
        auto one = Scheduler.create(0); // 0 workers means one
        assert(!one.isNull);
    }

    auto app = App.create();
    assert(app.scheduler.isNull);
    app.useScheduler(1, 16);
    auto view = app.scheduler;
    assert(view.submit({ atomicOp!"+="(ran, 100); }));
    foreach (i; 0 .. 300)
    {
        if (atomicLoad(ran) == 111)
            break;
        Thread.sleep(dur!"msecs"(10));
    }
    assert(atomicLoad(ran) == 111);

    // Queue handles without a backend.
    Redis noRedis;
    assert(throws({ auto q = JobQueue.overRedis(noRedis, JobQueueOptions("q")); }));
    Nats noNats;
    assert(throws({ auto q = JobQueue.overNats(noNats, JobQueueOptions("q")); }));
    JobQueue none;
    assert(throws({ none.enqueue("x"); }));
    assert(throws({ none.enqueueDelayed("x", 1000); }));
    assert(throws({ none.replayDead(10); }));
    Job job;
    assert(job.isNull);
    assert(throws({ job.payload; }));
    assert(throws({ none.ack(job); }));
    assert(throws({ none.extendLease(job, 1000); }));
    job.release();
}
