# 작업 큐, 비동기 I/O, io_uring SQPOLL 및 lwIP 포트 API

*헤더:* `<cwist/sys/job/durable_queue.h>`, `<cwist/sys/job/scheduler.h>`, `<cwist/sys/io/cwist_io.h>`, `<cwist/sys/io/uring_sqpoll.h>`, `<cwist/sys/port/lwip.h>`

Redis/NATS 기반 영속 작업 큐, 인프로세스 백그라운드 작업 스케줄러, OS 독립 비동기 I/O 작업 큐, Linux `io_uring` SQPOLL 링 헬퍼 및 베어메탈/RTOS용 lwIP 원시 TCP HTTP 어댑터 API입니다.

## 영속 작업 큐

*헤더:* `<cwist/sys/job/durable_queue.h>`

Redis Streams(`XREADGROUP`/`XAUTOCLAIM`과 데드레터 리스트 `<prefix>:dead`) 또는 NATS JetStream(영속 풀 컨슈머와 `<name>_DEAD` 스트림) 위에서 최소 1회(at-least-once) 전달을 보장하는 영속 작업 큐입니다.

### 타입 및 옵션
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
`name`은 필수이며 Redis 키 접두사(`cwist:jq:<name>:*`) 또는 JetStream 스트림 이름으로 사용됩니다. `consumer`가 `NULL`이면 고유한 워커 식별자를 자동 생성합니다. 기본값은 `visibility_timeout_ms = 30000`, `max_retries = 5`(데드레터 이동 전 총 전달 횟수), `retry_delay_ms = 0`입니다.

### 큐 생명주기 및 작업 조작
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
두 생성 함수 모두 `conn`/`nats`의 소유권을 가져가지 않으므로 하부 클라이언트가 큐보다 오래 생존해야 합니다. NATS에서는 `name`의 `[A-Za-z0-9_-]` 외 문자가 스트림 이름에서 `_`로 치환되며 다른 큐의 스트림과 충돌하면 `NULL`을 반환합니다. `cwist_job_queue_enqueue_delayed()`는 `delay_ms` 밀리초 뒤에 가져갈 수 있도록 바이너리 안전한 작업을 예약합니다(Redis에서는 `now + delay_ms` 점수로 지연 ZSET에 보관했다가 만료 후 다음 claim 시 시도 횟수 `1`로 준비 스트림에 옮기며, `out_id`가 주어지면 최대 `out_id_cap` 바이트로 예약 ID를 기록). `cwist_job_queue_claim()`은 `timeout_ms`(`0`은 1회 폴링) 내에 작업이 없으면 `CWIST_ERROR_TIMEOUT`을 반환합니다. `cwist_job_queue_extend_lease()`는 처리 중인 작업의 가시성 임대를 연장합니다(`extra_ms` 힌트, Redis는 `XCLAIM`으로 유휴 타이머를 재설정하고 NATS는 `InProgress` 하트비트를 전송하며 `CWIST_SUCCESS`, `CWIST_ERROR_INVALID_PARAM`, `CWIST_FAILURE` 중 하나를 반환). `cwist_job_queue_replay_dead()`는 최대 `max_count`개의 데드레터 작업을 시도 횟수 `1`로 초기화해 준비 큐로 되돌리며 선택적으로 재처리 개수를 `*out_replayed`에 기록합니다. 가져온 작업은 반드시 `cwist_job_queue_ack()`, `cwist_job_queue_nack()`, 또는 `cwist_job_destroy()`로 마무리해야 합니다.

## 백그라운드 스케줄러

*헤더:* `<cwist/sys/job/scheduler.h>`

### 타입 및 함수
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
`cwist_scheduler_create()`는 `worker_count == 0`을 `1`로 처리합니다. `cwist_scheduler_destroy()`는 이미 제출된 즉시 실행 작업을 모두 처리한 뒤 아직 만료되지 않은 지연 작업을 폐기합니다. `cwist_scheduler_cancel_pending()`은 타이머 힙에 대기 중인 모든 지연 작업을 제거하고 `drop_cb`가 `NULL`이 아니면 `drop_cb(arg)`를 호출한 뒤 취소된 개수를 반환합니다(`cwist_scheduler_schedule()`과 동시 호출 가능).

## 플랫폼 독립 비동기 I/O 큐

*헤더:* `<cwist/sys/io/cwist_io.h>`

### 타입 및 함수
```c
typedef struct cwist_io_queue cwist_io_queue;
typedef void (*cwist_job_func)(void *arg);

cwist_io_queue *cwist_io_queue_create(size_t capacity);
bool cwist_io_queue_submit(cwist_io_queue *q, cwist_job_func func, void *arg);
void cwist_io_queue_run(cwist_io_queue *q);
void cwist_io_queue_stop(cwist_io_queue *q);
void cwist_io_queue_destroy(cwist_io_queue *q);
```
OS 백엔드(`io_uring`, `kqueue`, `select`) 기반의 비동기 작업 큐입니다. `cwist_io_queue_stop()`으로 `cwist_io_queue_run()` 실행 스레드를 깨워 종료시키고 조인한 뒤 `cwist_io_queue_destroy()`를 호출하세요.

## Linux `io_uring` SQPOLL 엔진

*헤더:* `<cwist/sys/io/uring_sqpoll.h>` (Linux 전용, `#if defined(__linux__)`)

### 타입 및 함수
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
`cwist_io_uring_init_sqpoll()`은 2의 거듭제곱 크기 `entries`로 SQPOLL 링을 초기화합니다(성공 `0`, 미지원 또는 권한 부족 시 `-1`). `cwist_io_uring_sqpoll_send()`는 시스템 콜 없이 공유 메모리에 `SEND` SQE를 적재합니다(링이 가득 차면 `false`). `cwist_io_uring_destroy_sqpoll()`은 공유 메모리 매핑을 해제하고 `ring_fd`를 닫습니다.

## lwIP 원시 TCP 어댑터

*헤더:* `<cwist/sys/port/lwip.h>`

lwIP의 원시 `tcp_pcb` 콜백 API(`LWIP_TCP`, `LWIP_CALLBACK_API`, `NO_SYS=1` 지원) 위에서 `cwist_app`을 직접 서빙합니다. 모든 호출과 핸들러는 lwIP 코어 컨텍스트(메인 루프 또는 `tcpip` 스레드)에서 실행됩니다. `src/sys/port/lwip.c`를 `-DCWIST_LWIP_TLS`로 컴파일하고 mbedTLS 3.6을 링크하면 TLS 1.2를 지원합니다.

### 설정, 상태 및 통계 타입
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
`cwist_lwip_config_init()`이 채우는 기본값은 `port = 80`, `max_conns = 4`, `max_header_bytes = 4096`(초과 시 `431`), `max_body_bytes = 16384`(초과 시 `413`), `rx_buffer_bytes = 2048`, `tx_buffer_bytes = 2048`, `idle_timeout_ms = 30000`, `keep_alive = true`, `tls = NULL`입니다.

### 리스너 및 TLS 함수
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
`cwist_lwip_listen()`은 `cfg`를 복사(`NULL`이면 기본값)하고 HTTP/1.1 요청을 `app`으로 전달합니다(`app`은 `srv`보다 오래 생존해야 합니다). `cwist_lwip_tls_create()`는 PEM(`cert_len`/`key_len`에 끝 NUL 포함) 또는 DER 자격 증명을 파싱하고 `cwist_port_entropy()`로 DRBG를 시드하며, 오류 발생 시 또는 `CWIST_LWIP_TLS` 미활성화 빌드에서는 `NULL`을 반환합니다. `cwist_lwip_tls_destroy()` 호출 전에 해당 컨텍스트를 사용하는 모든 서버를 닫아야 합니다.

## 예제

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
