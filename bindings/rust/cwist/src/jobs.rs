//! Durable job queue over Redis Streams or NATS JetStream: jobs survive a
//! worker crash and are redelivered until acknowledged or dead-lettered.

use crate::nats::Nats;
use crate::redis::Redis;
use crate::support::{bytes, check, cstr, opt_cstr, opt_ptr, optional_timeout_ms};
use crate::Error;
use cwist_sys as sys;
use std::marker::PhantomData;
use std::ptr::{self, NonNull};
use std::time::Duration;

fn millis(d: Option<Duration>) -> u64 {
    d.map_or(0, |d| u64::try_from(d.as_millis()).unwrap_or(u64::MAX))
}

/// Settings of a [`JobQueue`].
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct JobQueueOptions<'a> {
    /// The queue name: the Redis key prefix (`cwist:jq:<name>:*`) or the
    /// JetStream stream name.
    pub name: &'a str,
    /// This worker's identity in the consumer group; `None` picks a
    /// unique one.
    pub consumer: Option<&'a str>,
    /// How long a claimed job stays invisible to other workers before it
    /// can be claimed again, rounded up to whole milliseconds.
    /// `None` and zero select the 30 s default.
    pub visibility_timeout: Option<Duration>,
    /// Deliveries, including the first, before a job is dead-lettered
    /// (0: the default of 5).
    pub max_retries: u32,
    /// The delay before a rejected job can be claimed again (`None`: the
    /// C default).
    pub retry_delay: Option<Duration>,
}

impl<'a> JobQueueOptions<'a> {
    /// The defaults for a queue called `name`.
    pub fn new(name: &'a str) -> Self {
        JobQueueOptions {
            name,
            consumer: None,
            visibility_timeout: None,
            max_retries: 0,
            retry_delay: None,
        }
    }
}

/// A durable job queue, destroyed on drop. It borrows the connection it
/// was created over. Neither `Send` nor `Sync`.
pub struct JobQueue<'c> {
    raw: NonNull<sys::cwist_job_queue_t>,
    _conn: PhantomData<&'c mut ()>,
}

impl<'c> JobQueue<'c> {
    fn create(
        options: &JobQueueOptions<'_>,
        op: &'static str,
        make: impl FnOnce(*const sys::cwist_job_queue_opts_t) -> *mut sys::cwist_job_queue_t,
    ) -> Result<JobQueue<'c>, Error> {
        let name = cstr(options.name, "queue name")?;
        let consumer = opt_cstr(options.consumer, "consumer name")?;
        let raw_options = sys::cwist_job_queue_opts_t {
            name: name.as_ptr(),
            consumer: opt_ptr(&consumer),
            visibility_timeout_ms: optional_timeout_ms(options.visibility_timeout),
            max_retries: options.max_retries,
            retry_delay_ms: millis(options.retry_delay),
        };
        NonNull::new(make(&raw_options))
            .map(|raw| JobQueue {
                raw,
                _conn: PhantomData,
            })
            .ok_or(Error::Call(op))
    }

    /// A queue over a Redis connection (Redis Streams with a consumer
    /// group). The connection is used by the queue alone until the queue
    /// is dropped.
    pub fn over_redis(
        conn: &'c mut Redis,
        options: &JobQueueOptions<'_>,
    ) -> Result<JobQueue<'c>, Error> {
        Self::create(options, "cwist_job_queue_create_redis", |opts| {
            // SAFETY: the connection is live and exclusively borrowed for
            // 'c; the options are read (and their strings copied) during
            // the call.
            unsafe { sys::cwist_job_queue_create_redis(conn.as_ptr(), opts) }
        })
    }

    /// A queue over a NATS connection. The server needs JetStream.
    pub fn over_nats(nats: &'c Nats, options: &JobQueueOptions<'_>) -> Result<JobQueue<'c>, Error> {
        Self::create(options, "cwist_job_queue_create_nats", |opts| {
            // SAFETY: the connection is live for 'c; the options are read
            // during the call.
            unsafe { sys::cwist_job_queue_create_nats(nats.as_ptr(), opts) }
        })
    }

    /// Persists a job. `job_type` is an optional tag workers can read.
    pub fn enqueue(&self, payload: &[u8], job_type: Option<&str>) -> Result<(), Error> {
        let job_type = opt_cstr(job_type, "job type")?;
        // SAFETY: the queue is live; payload and type are copied during
        // the call.
        check(
            unsafe {
                sys::cwist_job_queue_enqueue(
                    self.raw.as_ptr(),
                    payload.as_ptr().cast(),
                    payload.len(),
                    opt_ptr(&job_type),
                )
            },
            "cwist_job_queue_enqueue",
        )
    }

    /// Schedules a job to become claimable after `delay`. Returns the
    /// scheduled job identifier assigned by the backend.
    pub fn enqueue_delayed(
        &self,
        payload: &[u8],
        job_type: Option<&str>,
        delay: Duration,
    ) -> Result<String, Error> {
        let job_type = opt_cstr(job_type, "job type")?;
        let mut id_buf = [0u8; 256];
        // SAFETY: the queue is live; payload and type are copied during the
        // call; `id_buf` is writable for its length and NUL-terminated on
        // success.
        check(
            unsafe {
                sys::cwist_job_queue_enqueue_delayed(
                    self.raw.as_ptr(),
                    opt_ptr(&job_type),
                    payload.as_ptr().cast(),
                    payload.len(),
                    millis(Some(delay)),
                    id_buf.as_mut_ptr().cast(),
                    id_buf.len(),
                )
            },
            "cwist_job_queue_enqueue_delayed",
        )?;
        // SAFETY: CWIST NUL-terminates `id_buf` on success.
        Ok(unsafe { std::ffi::CStr::from_ptr(id_buf.as_ptr().cast()) }
            .to_string_lossy()
            .into_owned())
    }

    /// Claims one job, waiting up to `timeout` (zero polls once).
    /// `Ok(None)` when no job appeared in time. A claimed job must be
    /// acknowledged or rejected; dropping it leaves it to be claimed
    /// again after the visibility timeout.
    pub fn claim(&self, timeout: Duration) -> Result<Option<Job<'_>>, Error> {
        let mut job = ptr::null_mut();
        // SAFETY: the queue is live; `job` receives a handle this call
        // owns.
        let err = unsafe {
            sys::cwist_job_queue_claim(self.raw.as_ptr(), millis(Some(timeout)), &mut job)
        };
        let timed_out = err.errtype == sys::CWIST_ERR_INT16
            && i32::from(err.error.err_i16) == sys::CWIST_ERROR_TIMEOUT;
        let job = NonNull::new(job).map(|raw| Job { raw, queue: self });
        let ok = check(err, "cwist_job_queue_claim");
        match (job, ok) {
            (Some(job), Ok(())) => Ok(Some(job)),
            (None, Ok(())) => Ok(None),
            (_, Err(_)) if timed_out => Ok(None),
            (_, Err(e)) => Err(e),
        }
    }

    /// The number of jobs in the dead-letter store.
    pub fn dead_count(&self) -> Result<u64, Error> {
        let mut count = 0u64;
        // SAFETY: the queue is live; count is writable.
        check(
            unsafe { sys::cwist_job_queue_dead_count(self.raw.as_ptr(), &mut count) },
            "cwist_job_queue_dead_count",
        )?;
        Ok(count)
    }

    /// Moves up to `max_count` dead-lettered jobs back onto the ready queue
    /// and returns how many were replayed.
    pub fn replay_dead(&self, max_count: usize) -> Result<usize, Error> {
        let mut replayed = 0usize;
        // SAFETY: the queue is live; `replayed` is writable.
        check(
            unsafe {
                sys::cwist_job_queue_replay_dead(self.raw.as_ptr(), max_count, &mut replayed)
            },
            "cwist_job_queue_replay_dead",
        )?;
        Ok(replayed)
    }
}

impl Drop for JobQueue<'_> {
    fn drop(&mut self) {
        // SAFETY: the queue is live and owned by this value; every job
        // borrowed it and is gone.
        unsafe { sys::cwist_job_queue_destroy(self.raw.as_ptr()) };
    }
}

/// A claimed job. [`Job::ack`] removes it for good, [`Job::nack`] returns
/// it for a retry; dropping it does neither.
pub struct Job<'q> {
    raw: NonNull<sys::cwist_job_t>,
    queue: &'q JobQueue<'q>,
}

impl Job<'_> {
    /// The payload bytes.
    pub fn payload(&self) -> &[u8] {
        let mut len = 0usize;
        // SAFETY: the job is live; the payload is owned by it.
        unsafe {
            let data = sys::cwist_job_payload(self.raw.as_ptr(), &mut len);
            bytes(data.cast(), len)
        }
    }

    /// The type tag the job was enqueued with.
    pub fn job_type(&self) -> Option<&str> {
        // SAFETY: the job is live; the string is owned by it.
        unsafe { crate::http::c_str(sys::cwist_job_type(self.raw.as_ptr())) }
    }

    /// The backend delivery token (Redis stream entry id or NATS
    /// sequence).
    pub fn id(&self) -> &str {
        // SAFETY: as in job_type.
        unsafe { crate::http::c_str(sys::cwist_job_id(self.raw.as_ptr())) }.unwrap_or("")
    }

    /// The number of deliveries so far, including this one.
    pub fn attempts(&self) -> u32 {
        // SAFETY: the job is live.
        unsafe { sys::cwist_job_attempts(self.raw.as_ptr()) }
    }

    fn finish(
        self,
        call: unsafe extern "C" fn(
            *mut sys::cwist_job_queue_t,
            *mut sys::cwist_job_t,
        ) -> sys::cwist_error_t,
        op: &'static str,
    ) -> Result<(), Error> {
        let job = std::mem::ManuallyDrop::new(self);
        // SAFETY: queue and job are live and the job belongs to the
        // queue; the call releases the job on every outcome, so Drop is
        // skipped.
        check(
            unsafe { call(job.queue.raw.as_ptr(), job.raw.as_ptr()) },
            op,
        )
    }

    /// Refreshes the visibility lease of this in-flight job: the queue's
    /// visibility timeout starts again from now. `extra` is only a hint that
    /// both Redis and NATS backends ignore, so it does not make the lease
    /// longer. Call this again before the visibility timeout runs out.
    pub fn extend_lease(&self, extra: Duration) -> Result<(), Error> {
        // SAFETY: queue and job are live and the job belongs to the queue.
        check(
            unsafe {
                sys::cwist_job_queue_extend_lease(
                    self.queue.raw.as_ptr(),
                    self.raw.as_ptr(),
                    millis(Some(extra)),
                )
            },
            "cwist_job_queue_extend_lease",
        )
    }

    /// Acknowledges the job: it is removed permanently.
    pub fn ack(self) -> Result<(), Error> {
        self.finish(sys::cwist_job_queue_ack, "cwist_job_queue_ack")
    }

    /// Rejects the job: it becomes claimable again after the retry delay,
    /// or is dead-lettered once its deliveries exceed the limit.
    pub fn nack(self) -> Result<(), Error> {
        self.finish(sys::cwist_job_queue_nack, "cwist_job_queue_nack")
    }
}

impl Drop for Job<'_> {
    fn drop(&mut self) {
        // SAFETY: the job is live and owned by this value.
        unsafe { sys::cwist_job_destroy(self.raw.as_ptr()) };
    }
}
