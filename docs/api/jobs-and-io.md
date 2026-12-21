# Jobs, Async I/O, io_uring SQPOLL, and lwIP Port API

*Headers:* `<cwist/sys/job/durable_queue.h>`, `<cwist/sys/job/scheduler.h>`, `<cwist/sys/io/cwist_io.h>`, `<cwist/sys/io/uring_sqpoll.h>`, `<cwist/sys/port/lwip.h>`

Persistent Redis/NATS durable job queues, in-process background task scheduler, platform-agnostic async I/O job queue, Linux `io_uring` SQPOLL ring helper, and bare-metal/RTOS lwIP raw TCP HTTP adapter.

## Durable Job Queue

*Header:* `<cwist/sys/job/durable_queue.h>`

At-least-once persistent job queues backed by Redis Streams (`XREADGROUP` / `XAUTOCLAIM` with dead-letter list `<prefix>:dead`) or NATS JetStream (durable pull consumer with companion `<name>_DEAD` stream).

### Types and Options
```c
typedef struct cwist_job_queue cwist_job_queue_t;
typedef struct cwist_job cwist_job_t;

typedef struct cwist_job_queue_opts {
    const char *name;
    const char *consumer;
    uint64_t visibility_timeout_ms;
    uint32_t max_retries;
    uint64_t retry_delay_ms;
} cwist_job_queue_opts_t;
```
`name` is required and forms the Redis key prefix (`cwist:jq:<name>:*`) or JetStream stream name. `consumer` may be `NULL` for an auto-generated worker identity. Defaults: `visibility_timeout_ms = 30000`, `max_retries = 5` (total deliveries before dead-lettering), `retry_delay_ms = 0`.

### Queue Lifecycle and Job Operations
```c
cwist_job_queue_t *cwist_job_queue_create_redis(cwist_redis_t *conn,
                                                const cwist_job_queue_opts_t *opts);
cwist_job_queue_t *cwist_job_queue_create_nats(cwist_nats_t *nats,
                                               const cwist_job_queue_opts_t *opts);
void cwist_job_queue_destroy(cwist_job_queue_t *q);
cwist_error_t cwist_job_queue_enqueue(cwist_job_queue_t *q, const void *payload, size_t payload_len,
                                      const char *type);
cwist_error_t cwist_job_queue_enqueue_delayed(cwist_job_queue_t *q, const char *type,
                                              const void *payload, size_t len, uint64_t delay_ms,
                                              char *out_id, size_t out_id_cap);
cwist_error_t cwist_job_queue_claim(cwist_job_queue_t *q, uint64_t timeout_ms, cwist_job_t **job);
cwist_error_t cwist_job_queue_extend_lease(cwist_job_queue_t *q, const cwist_job_t *job,
                                           uint64_t extra_ms);
cwist_error_t cwist_job_queue_ack(cwist_job_queue_t *q, cwist_job_t *job);
cwist_error_t cwist_job_queue_nack(cwist_job_queue_t *q, cwist_job_t *job);
void cwist_job_destroy(cwist_job_t *job);
const void *cwist_job_payload(const cwist_job_t *job, size_t *len);
const char *cwist_job_type(const cwist_job_t *job);
const char *cwist_job_id(const cwist_job_t *job);
uint32_t cwist_job_attempts(const cwist_job_t *job);
cwist_error_t cwist_job_queue_dead_count(cwist_job_queue_t *q, uint64_t *out_count);
cwist_error_t cwist_job_queue_replay_dead(cwist_job_queue_t *q, size_t max_count,
                                          size_t *out_replayed);
```
Neither creation function takes ownership of `conn` / `nats`; the underlying client must outlive the queue. For NATS, characters outside `[A-Za-z0-9_-]` in `name` map to `_` in the stream name, and creation returns `NULL` on stream name collision with another queue. `cwist_job_queue_enqueue_delayed()` persists a binary-safe job scheduled to become claimable after `delay_ms` (on Redis, parked in the queue's delayed ZSET scored by `now + delay_ms` and reaped onto the ready stream with attempt count `1` on the next claim after the deadline; optionally writes a scheduled job ID into `out_id` up to `out_id_cap`). `cwist_job_queue_claim()` returns `CWIST_ERROR_TIMEOUT` when no job arrives within `timeout_ms` (`0` performs a single poll). `cwist_job_queue_extend_lease()` refreshes the visibility lease of an in-flight claimed job (`extra_ms` hint; Redis resets the pending idle timer via `XCLAIM`, NATS sends an `InProgress` heartbeat; returns `CWIST_SUCCESS`, `CWIST_ERROR_INVALID_PARAM`, or `CWIST_FAILURE`). `cwist_job_queue_replay_dead()` moves up to `max_count` dead-lettered jobs back onto the ready queue with a fresh attempt counter starting at `1`, optionally writing the replayed count to `*out_replayed`. Every claimed job must be passed to `cwist_job_queue_ack()`, `cwist_job_queue_nack()`, or `cwist_job_destroy()`.

## Background Scheduler

*Header:* `<cwist/sys/job/scheduler.h>`

### Types and Functions
```c
typedef struct cwist_scheduler cwist_scheduler_t;
typedef void (*cwist_scheduler_drop_cb)(void *arg);

cwist_scheduler_t *cwist_scheduler_create(size_t worker_count, size_t queue_capacity);
void cwist_scheduler_destroy(cwist_scheduler_t *s);
bool cwist_scheduler_submit(cwist_scheduler_t *s, cwist_job_func func, void *arg);
bool cwist_scheduler_schedule(cwist_scheduler_t *s, cwist_job_func func, void *arg,
                              uint64_t delay_ms);
size_t cwist_scheduler_pending_count(cwist_scheduler_t *s);
size_t cwist_scheduler_cancel_pending(cwist_scheduler_t *s,
                                      cwist_scheduler_drop_cb drop_cb);
```
`cwist_scheduler_create()` treats `worker_count == 0` as `1`. `cwist_scheduler_destroy()` drains already queued immediate jobs and drops delayed jobs that have not yet fired. `cwist_scheduler_cancel_pending()` removes every unfired delayed job from the timer heap, invokes `drop_cb(arg)` if non-`NULL`, and returns the number of cancelled jobs (thread-safe with `cwist_scheduler_schedule()`).

## Platform-Agnostic Async I/O Queue

*Header:* `<cwist/sys/io/cwist_io.h>`

### Types and Functions
```c
typedef struct cwist_io_queue cwist_io_queue;
typedef void (*cwist_job_func)(void *arg);

cwist_io_queue *cwist_io_queue_create(size_t capacity);
bool cwist_io_queue_submit(cwist_io_queue *q, cwist_job_func func, void *arg);
void cwist_io_queue_run(cwist_io_queue *q);
void cwist_io_queue_stop(cwist_io_queue *q);
void cwist_io_queue_destroy(cwist_io_queue *q);
```
Provides an OS-backed asynchronous job queue (`io_uring`, `kqueue`, or `select`). Call `cwist_io_queue_stop()` to wake and terminate worker threads running `cwist_io_queue_run()`, join them, and then call `cwist_io_queue_destroy()`.

## Linux `io_uring` SQPOLL Engine

*Header:* `<cwist/sys/io/uring_sqpoll.h>` (Linux only, `#if defined(__linux__)`)

### Types and Functions
```c
typedef struct {
    int ring_fd;
    struct io_uring_sqe *sqes;
    _Atomic uint32_t *sq_head;
    _Atomic uint32_t *sq_tail;
    uint32_t *sq_ring_mask;
    uint32_t *sq_array;
    uint32_t entries;
    void *sq_ring;
    size_t sq_ring_sz;
    size_t sqes_sz;
    bool active;
} cwist_sqpoll_ring_t;

int cwist_io_uring_init_sqpoll(cwist_sqpoll_ring_t *r, unsigned entries,
                               unsigned sq_thread_idle_ms);
bool cwist_io_uring_sqpoll_send(cwist_sqpoll_ring_t *r, int fd, const void *buf, size_t len,
                                uint64_t user_data);
void cwist_io_uring_destroy_sqpoll(cwist_sqpoll_ring_t *r);
```
`cwist_io_uring_init_sqpoll()` initializes a power-of-two `entries` SQPOLL ring (`0` on success, `-1` when unsupported or lacking privileges). `cwist_io_uring_sqpoll_send()` enqueues a `SEND` SQE into shared memory without issuing a syscall (`false` if the ring is full). `cwist_io_uring_destroy_sqpoll()` unmaps ring memory and closes `ring_fd`.

## lwIP Raw TCP Adapter

*Header:* `<cwist/sys/port/lwip.h>`

Serves a `cwist_app` directly over lwIP's raw `tcp_pcb` callback API (`LWIP_TCP`, `LWIP_CALLBACK_API`, supports `NO_SYS=1`). All calls and handlers execute in lwIP's core context (main loop or `tcpip` thread). Optional TLS 1.2 support is enabled by compiling `src/sys/port/lwip.c` with `-DCWIST_LWIP_TLS` and linking mbedTLS 3.6.

### Configuration, State, and Statistics Types
```c
typedef struct cwist_lwip_tls cwist_lwip_tls;
typedef struct cwist_lwip_server cwist_lwip_server;

typedef struct cwist_lwip_config {
    uint16_t port;
    uint16_t max_conns;
    size_t max_header_bytes;
    size_t max_body_bytes;
    size_t rx_buffer_bytes;
    size_t tx_buffer_bytes;
    uint32_t idle_timeout_ms;
    bool keep_alive;
    struct cwist_lwip_tls *tls;
} cwist_lwip_config;

typedef struct cwist_lwip_server_stats {
    size_t max_connections;
    size_t active_connections;
    uint64_t accepted_connections;
    uint64_t rejected_connections;
} cwist_lwip_server_stats;

typedef enum cwist_lwip_conn_state {
    CWIST_LWIP_CONN_FREE = 0,
    CWIST_LWIP_CONN_IDLE,
    CWIST_LWIP_CONN_RECEIVING,
    CWIST_LWIP_CONN_SENDING,
    CWIST_LWIP_CONN_STREAMING,
} cwist_lwip_conn_state;

typedef struct cwist_lwip_conn_info {
    cwist_lwip_conn_state state;
    size_t rx_buffered;
    size_t tx_remaining;
    uint32_t idle_ms;
} cwist_lwip_conn_info;
```
Defaults filled by `cwist_lwip_config_init()`: `port = 80`, `max_conns = 4`, `max_header_bytes = 4096` (`431` above), `max_body_bytes = 16384` (`413` above), `rx_buffer_bytes = 2048`, `tx_buffer_bytes = 2048`, `idle_timeout_ms = 30000`, `keep_alive = true`, `tls = NULL`.

### Listener and TLS Functions
```c
void cwist_lwip_config_init(cwist_lwip_config *cfg);
cwist_lwip_server *cwist_lwip_listen(cwist_app *app, const cwist_lwip_config *cfg);
void cwist_lwip_close(cwist_lwip_server *srv);
size_t cwist_lwip_active_connections(const cwist_lwip_server *srv);
void cwist_lwip_get_server_stats(const cwist_lwip_server *srv, cwist_lwip_server_stats *stats);
size_t cwist_lwip_get_connection_info(const cwist_lwip_server *srv, cwist_lwip_conn_info *out,
                                      size_t capacity);
cwist_lwip_tls *cwist_lwip_tls_create(const unsigned char *cert, size_t cert_len,
                                      const unsigned char *key, size_t key_len);
void cwist_lwip_tls_destroy(cwist_lwip_tls *tls);
```
`cwist_lwip_listen()` copies `cfg` (`NULL` uses defaults) and dispatches HTTP/1.1 requests to `app` (`app` must outlive `srv`). `cwist_lwip_tls_create()` parses PEM (including trailing NUL in `cert_len`/`key_len`) or DER credentials and seeds its DRBG from `cwist_port_entropy()`; returns `NULL` on error or when built without `CWIST_LWIP_TLS`. Close every server using a `cwist_lwip_tls` context before calling `cwist_lwip_tls_destroy()`.

## Example

```c
#include <cwist/sys/job/scheduler.h>
#include <stdio.h>

static void task_fn(void *arg) {
    printf("running task: %s\n", (const char *)arg);
}

int main(void) {
    cwist_scheduler_t *sched = cwist_scheduler_create(2, 64);
    if (!sched) return 1;

    cwist_scheduler_submit(sched, task_fn, "immediate");
    cwist_scheduler_schedule(sched, task_fn, "delayed", 250);
    cwist_scheduler_cancel_pending(sched, NULL);

    cwist_scheduler_destroy(sched);
    return 0;
}
```
