/**
 * @file test_durable_queue.c
 * @brief Tests for the durable job queue (Redis + NATS backends), supported since v3.8.
 *
 * Redis: requires a server at CWIST_REDIS_HOST:CWIST_REDIS_PORT (default
 * 127.0.0.1:6379); skips cleanly when absent.
 * NATS: requires a JetStream-enabled server at CWIST_NATS_URL (default
 * nats://127.0.0.1:4222); skips cleanly when absent or not JetStream.
 *
 * Strict mode: CWIST_TEST_REQUIRE_DURABLE_QUEUE=1 turns every skip into a
 * failure (missing Redis, missing NATS, NATS without JetStream, or any
 * queue factory failure) and only passes when both backends execute all
 * scenarios. Unset or 0 keeps the local optional behavior above.
 */
#define _POSIX_C_SOURCE 200809L
#include <cwist/core/mem/alloc.h>
#include <cwist/core/mem/gc.h>
#include <cwist/net/nats/cwist_nats.h>
#include <cwist/net/redis/cwist_redis.h>
#include <cwist/sys/job/durable_queue.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdio.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define CHECK(cond, msg)                                        \
    do {                                                        \
        if (!(cond)) {                                          \
            fprintf(stderr, "[durable_queue] FAIL: %s\n", msg); \
            return -1;                                          \
        }                                                       \
    } while (0)

static void sleep_ms(uint64_t ms) {
    struct timespec ts = {(time_t)(ms / 1000), (long)(ms % 1000) * 1000000L};
    nanosleep(&ts, NULL);
}

#ifdef CWIST_TEST_WRAP
static int fail_type_alloc;
char *__real_cwist_strndup(const char *src, size_t n);
char *__wrap_cwist_strndup(const char *src, size_t n) {
    if (fail_type_alloc && n == 5) return NULL;
    return __real_cwist_strndup(src, n);
}
#endif

static unsigned int name_seq = 0;

static void make_name(char *buf, size_t len, const char *tag) {
    snprintf(buf, len, "dqtest-%s-%d-%ld-%u", tag, (int)getpid(), (long)time(NULL), ++name_seq);
}

/* enqueue -> claim -> ack; payload (binary) and type round-trip; ack removes. */
static int t_enqueue_claim_ack(cwist_job_queue_t *q) {
    cwist_error_t invalid = cwist_job_queue_enqueue(q, "x", SIZE_MAX, NULL);
    CHECK(invalid.error.err_i16 == CWIST_ERROR_INVALID_PARAM, "oversized payload was accepted");
    const char binary[] = {'h', '\0', 'l', '\0', 'o'};
    cwist_error_t err = cwist_job_queue_enqueue(q, binary, sizeof(binary), "email");
    CHECK(err.error.err_i16 == 0, "enqueue failed");

    cwist_job_t *job = NULL;
    err = cwist_job_queue_claim(q, 5000, &job);
    CHECK(err.error.err_i16 == 0 && job, "claim after enqueue failed");
    size_t len = 0;
    const void *payload = cwist_job_payload(job, &len);
    CHECK(len == sizeof(binary) && memcmp(payload, binary, len) == 0, "payload round-trip failed");
    CHECK(cwist_job_type(job) && strcmp(cwist_job_type(job), "email") == 0,
          "type round-trip failed");
    CHECK(cwist_job_attempts(job) == 1, "first delivery attempts != 1");

    err = cwist_job_queue_ack(q, job);
    CHECK(err.error.err_i16 == 0, "ack failed");
    err = cwist_job_queue_claim(q, 300, &job);
    CHECK(err.error.err_i16 == CWIST_ERROR_TIMEOUT && !job, "job still claimable after ack");
    return 0;
}

/* nack -> redelivered with incremented attempt count. */
static int t_nack_redelivers(cwist_job_queue_t *q) {
    cwist_error_t err = cwist_job_queue_enqueue(q, "payload-A", 9, NULL);
    CHECK(err.error.err_i16 == 0, "enqueue failed");

    cwist_job_t *job = NULL;
    err = cwist_job_queue_claim(q, 5000, &job);
    CHECK(err.error.err_i16 == 0 && job, "claim failed");
    CHECK(cwist_job_type(job) == NULL, "type should be NULL when enqueued without one");
    err = cwist_job_queue_nack(q, job);
    CHECK(err.error.err_i16 == 0, "nack failed");

    err = cwist_job_queue_claim(q, 5000, &job);
    CHECK(err.error.err_i16 == 0 && job, "redelivery failed");
    CHECK(cwist_job_attempts(job) == 2, "redelivered attempts != 2");
    size_t len = 0;
    const void *payload = cwist_job_payload(job, &len);
    CHECK(len == 9 && memcmp(payload, "payload-A", 9) == 0, "redelivered payload mismatch");
    err = cwist_job_queue_ack(q, job);
    CHECK(err.error.err_i16 == 0, "ack after redelivery failed");
    return 0;
}

static int t_identical_nacked_jobs(cwist_job_queue_t *q) {
    for (int i = 0; i < 2; i++) {
        cwist_error_t err = cwist_job_queue_enqueue(q, "same-job", 8, "same-type");
        CHECK(err.error.err_i16 == 0, "identical enqueue failed");
    }
    for (int i = 0; i < 2; i++) {
        cwist_job_t *job = NULL;
        cwist_error_t err = cwist_job_queue_claim(q, 5000, &job);
        CHECK(err.error.err_i16 == 0 && job, "identical initial claim failed");
        err = cwist_job_queue_nack(q, job);
        CHECK(err.error.err_i16 == 0, "identical nack failed");
    }
    int completed = 0;
    for (int round = 0; round < 8 && completed < 2; round++) {
        cwist_job_t *job = NULL;
        cwist_error_t err = cwist_job_queue_claim(q, 5000, &job);
        CHECK(err.error.err_i16 == 0 && job, "identical redelivery was lost");
        size_t len = 0;
        const void *payload = cwist_job_payload(job, &len);
        CHECK(len == 8 && memcmp(payload, "same-job", 8) == 0, "identical payload mismatch");
        uint32_t attempts = cwist_job_attempts(job);
        if (attempts >= 2) {
            err = cwist_job_queue_ack(q, job);
            CHECK(err.error.err_i16 == 0, "identical ack failed");
            completed++;
        } else {
            CHECK(attempts == 1, "identical attempts mismatch");
            err = cwist_job_queue_nack(q, job);
            CHECK(err.error.err_i16 == 0, "identical retry failed");
        }
    }
    CHECK(completed == 2, "identical redelivery count mismatch");
    return 0;
}

/* visibility timeout: an unacked job becomes claimable again. */
static int t_visibility_timeout(cwist_job_queue_t *q, uint64_t visibility_ms) {
    cwist_error_t err = cwist_job_queue_enqueue(q, "payload-B", 9, NULL);
    CHECK(err.error.err_i16 == 0, "enqueue failed");

    cwist_job_t *job = NULL;
    err = cwist_job_queue_claim(q, 5000, &job);
    CHECK(err.error.err_i16 == 0 && job, "first claim failed");
    cwist_job_destroy(job); /* drop without ack: simulates a crashed worker */

    sleep_ms(visibility_ms + 400);

    job = NULL;
    err = cwist_job_queue_claim(q, 10000, &job);
    CHECK(err.error.err_i16 == 0 && job, "timeout redelivery failed");
    size_t len = 0;
    const void *payload = cwist_job_payload(job, &len);
    CHECK(len == 9 && memcmp(payload, "payload-B", 9) == 0, "timeout redelivery payload mismatch");
    CHECK(cwist_job_attempts(job) == 2, "timeout redelivery attempts != 2");
    err = cwist_job_queue_ack(q, job);
    CHECK(err.error.err_i16 == 0, "ack after timeout redelivery failed");
    return 0;
}

/* retries exhausted -> dead-lettered; queue drains; dead count increments. */
static int t_dead_letter(cwist_job_queue_t *q, uint32_t max_retries) {
    uint64_t before = 0;
    cwist_error_t err = cwist_job_queue_dead_count(q, &before);
    CHECK(err.error.err_i16 == 0, "dead_count failed");

    err = cwist_job_queue_enqueue(q, "poison", 6, "poison-type");
    CHECK(err.error.err_i16 == 0, "enqueue failed");

    /* Claim + nack until the job stops coming back. */
    for (uint32_t i = 0; i < max_retries + 1; i++) {
        cwist_job_t *job = NULL;
        err = cwist_job_queue_claim(q, 5000, &job);
        if (err.error.err_i16 == CWIST_ERROR_TIMEOUT) break;
        CHECK(err.error.err_i16 == 0 && job, "claim during retry loop failed");
        err = cwist_job_queue_nack(q, job);
        CHECK(err.error.err_i16 == 0, "nack during retry loop failed");
    }

    cwist_job_t *job = NULL;
    err = cwist_job_queue_claim(q, 1000, &job);
    CHECK(err.error.err_i16 == CWIST_ERROR_TIMEOUT && !job, "dead-lettered job still claimable");

    uint64_t after = 0;
    err = cwist_job_queue_dead_count(q, &after);
    CHECK(err.error.err_i16 == 0, "dead_count failed");
    CHECK(after == before + 1, "dead count did not increase by 1");
    return 0;
}

/* Runs all scenarios against fresh queues. Returns 0 pass, -1 fail, -2 when
 * the backend could not create a queue (server absent / not JetStream). */
static int run_suite(cwist_job_queue_t *(*create)(void *ctx, const char *name,
                                                  const cwist_job_queue_opts_t *opts),
                     void *ctx, const char *tag) {
    char name[96];
    cwist_job_queue_t *q;

    make_name(name, sizeof(name), tag);
    q = create(ctx, name, &(cwist_job_queue_opts_t){.name = name});
    if (!q) return -2;
    if (strcmp(tag, "nats") == 0) {
        cwist_error_t invalid = cwist_job_queue_enqueue(q, "x", (size_t)INT_MAX + 1, NULL);
        CHECK(invalid.error.err_i16 == CWIST_ERROR_INVALID_PARAM,
              "NATS payload length above INT_MAX was accepted");
        make_name(name, sizeof(name), tag);
        cwist_job_queue_t *invalid_q =
            create(ctx, name,
                   &(cwist_job_queue_opts_t){.name = name, .visibility_timeout_ms = UINT64_MAX});
        CHECK(invalid_q == NULL, "NATS visibility timeout above the nanosecond range was accepted");
    }
    make_name(name, sizeof(name), tag);
    cwist_job_queue_t *bad_delay_q =
        create(ctx, name,
               &(cwist_job_queue_opts_t){.name = name, .retry_delay_ms = (uint64_t)INT64_MAX + 1});
    CHECK(bad_delay_q == NULL, "retry_delay_ms above INT64_MAX was accepted");
    if (t_enqueue_claim_ack(q) != 0) return -1;
    cwist_job_queue_destroy(q);

    make_name(name, sizeof(name), tag);
    q = create(ctx, name, &(cwist_job_queue_opts_t){.name = name});
    if (!q) return -2;
    if (t_nack_redelivers(q) != 0) return -1;
    cwist_job_queue_destroy(q);

    make_name(name, sizeof(name), tag);
    q = create(ctx, name, &(cwist_job_queue_opts_t){.name = name});
    if (!q) return -2;
    if (t_identical_nacked_jobs(q) != 0) return -1;
    cwist_job_queue_destroy(q);

    make_name(name, sizeof(name), tag);
    q = create(ctx, name, &(cwist_job_queue_opts_t){.name = name, .visibility_timeout_ms = 500});
    if (!q) return -2;
    if (t_visibility_timeout(q, 500) != 0) return -1;
    cwist_job_queue_destroy(q);

    make_name(name, sizeof(name), tag);
    q = create(ctx, name,
               &(cwist_job_queue_opts_t){.name = name, .max_retries = 2, .retry_delay_ms = 50});
    if (!q) return -2;
    if (t_dead_letter(q, 2) != 0) return -1;
    cwist_job_queue_destroy(q);

    return 0;
}

static long long redis_pending_count(cwist_redis_t *conn, const char *name) {
    char stream[128];
    snprintf(stream, sizeof(stream), "cwist:jq:%s:s", name);
    const void *argv[] = {"XPENDING", stream, "cwist-jq"};
    size_t lens[] = {8, strlen(stream), 8};
    cwist_redis_reply_t *reply = NULL;
    cwist_error_t err = cwist_redis_command_argv_reply(conn, 3, argv, lens, &reply);
    long long count = -1;
    if (cwist_error_is_ok(&err) && reply && reply->type == '*' && reply->elements > 0 &&
        reply->element[0] && reply->element[0]->type == ':')
        count = reply->element[0]->integer;
    cwist_redis_reply_free(reply);
    return count;
}

static int t_redis_dead_letter_publish_failure(cwist_redis_t *conn) {
    char name[96];
    make_name(name, sizeof(name), "redis-dl-error");
    cwist_job_queue_t *q = cwist_job_queue_create_redis(
        conn,
        &(cwist_job_queue_opts_t){.name = name, .visibility_timeout_ms = 100, .max_retries = 1});
    CHECK(q != NULL, "queue for dead-letter failure test was not created");

    char dead_key[128];
    snprintf(dead_key, sizeof(dead_key), "cwist:jq:%s:dead", name);
    cwist_error_t err = cwist_redis_set(conn, dead_key, "not-a-list");
    CHECK(err.error.err_i16 == 0, "failed to prepare invalid dead-letter key");
    err = cwist_job_queue_enqueue(q, "recoverable", 11, "poison");
    CHECK(err.error.err_i16 == 0, "enqueue for dead-letter failure test failed");
    cwist_job_t *job = NULL;
    err = cwist_job_queue_claim(q, 5000, &job);
    CHECK(err.error.err_i16 == 0 && job, "initial claim for dead-letter failure test failed");
    cwist_job_destroy(job);
    sleep_ms(200);

    err = cwist_job_queue_claim(q, 300, &job);
    CHECK(err.error.err_i16 == CWIST_ERROR_TIMEOUT && !job,
          "failed dead-letter write unexpectedly returned a job");
    long long pending = redis_pending_count(conn, name);
    fprintf(stderr, "[durable_queue] pending after failed dead-letter write: %lld\n", pending);
    CHECK(pending == 1, "failed dead-letter write acknowledged the original job");

    err = cwist_redis_del(conn, dead_key);
    CHECK(err.error.err_i16 == 0, "failed to restore dead-letter key");
    err = cwist_job_queue_claim(q, 1000, &job);
    CHECK(err.error.err_i16 == CWIST_ERROR_TIMEOUT && !job,
          "restored dead-letter write did not retire the job");
    CHECK(redis_pending_count(conn, name) == 0,
          "successful dead-letter write left the original pending");
    uint64_t dead = 0;
    err = cwist_job_queue_dead_count(q, &dead);
    CHECK(err.error.err_i16 == 0 && dead == 1, "successful dead-letter write was not stored");
    cwist_job_queue_destroy(q);
    return 0;
}

static int redis_restore_attempts(cwist_redis_t *conn, const char *name) {
    char stream[128], attempts_key[128];
    snprintf(stream, sizeof(stream), "cwist:jq:%s:s", name);
    snprintf(attempts_key, sizeof(attempts_key), "cwist:jq:%s:a", name);
    const void *pending_argv[] = {"XPENDING", stream, "cwist-jq"};
    size_t pending_lens[] = {8, strlen(stream), 8};
    cwist_redis_reply_t *reply = NULL;
    cwist_error_t err = cwist_redis_command_argv_reply(conn, 3, pending_argv, pending_lens, &reply);
    if (!cwist_error_is_ok(&err) || !reply || reply->type != '*' || reply->elements < 2 ||
        !reply->element[1] || !reply->element[1]->str) {
        cwist_redis_reply_free(reply);
        return -1;
    }
    err = cwist_redis_del(conn, attempts_key);
    if (!cwist_error_is_ok(&err)) {
        cwist_redis_reply_free(reply);
        return -1;
    }
    const void *argv[] = {"HSET", attempts_key, reply->element[1]->str, "1"};
    size_t lens[] = {4, strlen(attempts_key), reply->element[1]->len, 1};
    char *out = NULL;
    err = cwist_redis_command_argv(conn, 4, argv, lens, &out, NULL);
    cwist_free(out);
    cwist_redis_reply_free(reply);
    return cwist_error_is_ok(&err) ? 0 : -1;
}

static int t_redis_delivery_count_failure(cwist_redis_t *conn) {
    char name[96];
    make_name(name, sizeof(name), "redis-attempt-error");
    cwist_job_queue_t *q = cwist_job_queue_create_redis(
        conn,
        &(cwist_job_queue_opts_t){.name = name, .visibility_timeout_ms = 100, .max_retries = 1});
    CHECK(q != NULL, "queue for delivery-count failure test was not created");

    char attempts_key[128];
    snprintf(attempts_key, sizeof(attempts_key), "cwist:jq:%s:a", name);
    cwist_error_t err = cwist_job_queue_enqueue(q, "pending", 7, "attempts");
    CHECK(err.error.err_i16 == 0, "enqueue for delivery-count failure test failed");
    cwist_job_t *job = NULL;
    err = cwist_job_queue_claim(q, 5000, &job);
    CHECK(err.error.err_i16 == 0 && job, "initial claim for delivery-count failure test failed");
    cwist_job_destroy(job);

    err = cwist_redis_set(conn, attempts_key, "not-a-hash");
    CHECK(err.error.err_i16 == 0, "failed to prepare invalid attempts key");
    sleep_ms(200);
    err = cwist_job_queue_claim(q, 300, &job);
    CHECK(err.error.err_i16 == CWIST_ERROR_TIMEOUT && !job,
          "delivery-count failure incorrectly returned a job");
    CHECK(redis_pending_count(conn, name) == 1,
          "delivery-count failure removed the original pending job");

    CHECK(redis_restore_attempts(conn, name) == 0, "failed to restore attempts key");
    err = cwist_job_queue_claim(q, 1000, &job);
    CHECK(err.error.err_i16 == CWIST_ERROR_TIMEOUT && !job,
          "restored delivery counter did not retire the job");
    long long recovered_pending = redis_pending_count(conn, name);
    uint64_t recovered_dead = 0;
    cwist_error_t dead_err = cwist_job_queue_dead_count(q, &recovered_dead);
    fprintf(stderr, "[durable_queue] after recovery: pending=%lld dead=%llu dead_err=%d\n",
            recovered_pending, (unsigned long long)recovered_dead, dead_err.error.err_i16);
    CHECK(recovered_pending == 0, "successful retry processing left the original pending");
    uint64_t dead = 0;
    err = cwist_job_queue_dead_count(q, &dead);
    CHECK(err.error.err_i16 == 0 && dead == 1, "job was not dead-lettered after recovery");
    cwist_job_queue_destroy(q);
    return 0;
}

static int t_redis_type_allocation_failure(cwist_redis_t *conn) {
    char name[96];
    make_name(name, sizeof(name), "redis-type-oom");
    cwist_job_queue_t *q = cwist_job_queue_create_redis(
        conn, &(cwist_job_queue_opts_t){.name = name, .visibility_timeout_ms = 100});
    CHECK(q != NULL, "queue for type allocation failure test was not created");
    cwist_error_t err = cwist_job_queue_enqueue(q, "payload", 7, "typed");
    CHECK(err.error.err_i16 == 0, "enqueue for type allocation failure test failed");
    cwist_job_t *job = NULL;
#ifdef CWIST_TEST_WRAP
    fail_type_alloc = 1;
    err = cwist_job_queue_claim(q, 200, &job);
    fail_type_alloc = 0;
    CHECK(err.error.err_i16 == CWIST_ERROR_TIMEOUT && !job,
          "type allocation failure returned an untyped job");
#endif
    sleep_ms(200);
    err = cwist_job_queue_claim(q, 1000, &job);
    CHECK(err.error.err_i16 == 0 && job && cwist_job_type(job) &&
              strcmp(cwist_job_type(job), "typed") == 0,
          "type did not survive recovery after allocation failure");
    if (job) err = cwist_job_queue_ack(q, job);
    CHECK(err.error.err_i16 == 0, "ack after type allocation recovery failed");
    cwist_job_queue_destroy(q);
    return 0;
}

static int t_redis_delivery_count_overflow(cwist_redis_t *conn) {
    char name[96];
    make_name(name, sizeof(name), "redis-attempt-overflow");
    cwist_job_queue_t *q = cwist_job_queue_create_redis(
        conn,
        &(cwist_job_queue_opts_t){.name = name, .visibility_timeout_ms = 100, .max_retries = 1});
    CHECK(q != NULL, "queue for delivery-count overflow test was not created");
    cwist_error_t err = cwist_job_queue_enqueue(q, "pending", 7, "attempts");
    CHECK(err.error.err_i16 == 0, "enqueue for delivery-count overflow test failed");
    cwist_job_t *job = NULL;
    err = cwist_job_queue_claim(q, 1000, &job);
    CHECK(err.error.err_i16 == 0 && job, "initial claim for delivery-count overflow test failed");
    cwist_job_destroy(job);

    char stream[128], attempts_key[128];
    snprintf(stream, sizeof(stream), "cwist:jq:%s:s", name);
    snprintf(attempts_key, sizeof(attempts_key), "cwist:jq:%s:a", name);
    const void *pending_argv[] = {"XPENDING", stream, "cwist-jq"};
    size_t pending_lens[] = {8, strlen(stream), 8};
    cwist_redis_reply_t *reply = NULL;
    err = cwist_redis_command_argv_reply(conn, 3, pending_argv, pending_lens, &reply);
    CHECK(cwist_error_is_ok(&err) && reply && reply->element[1] && reply->element[1]->str,
          "failed to find pending id for delivery-count overflow test");
    const void *argv[] = {"HSET", attempts_key, reply->element[1]->str, "4294967296"};
    size_t lens[] = {4, strlen(attempts_key), reply->element[1]->len, 10};
    char *out = NULL;
    err = cwist_redis_command_argv(conn, 4, argv, lens, &out, NULL);
    cwist_free(out);
    cwist_redis_reply_free(reply);
    CHECK(cwist_error_is_ok(&err), "failed to set overflowing delivery count");
    sleep_ms(200);
    err = cwist_job_queue_claim(q, 300, &job);
    CHECK(err.error.err_i16 == CWIST_ERROR_TIMEOUT && !job,
          "overflowing delivery count returned a job");
    CHECK(redis_pending_count(conn, name) == 1,
          "overflowing delivery count removed the original pending job");
    CHECK(redis_restore_attempts(conn, name) == 0, "failed to restore attempts after overflow");
    err = cwist_job_queue_claim(q, 1000, &job);
    CHECK(err.error.err_i16 == CWIST_ERROR_TIMEOUT && !job,
          "restored delivery count did not retire the job");
    uint64_t dead = 0;
    err = cwist_job_queue_dead_count(q, &dead);
    CHECK(err.error.err_i16 == 0 && dead == 1, "job was not dead-lettered after overflow recovery");
    cwist_job_queue_destroy(q);
    return 0;
}

static uint64_t test_now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

static long long redis_stream_len(cwist_redis_t *conn, const char *name) {
    char stream[128];
    snprintf(stream, sizeof(stream), "cwist:jq:%s:s", name);
    const void *argv[] = {"XLEN", stream};
    size_t lens[] = {4, strlen(stream)};
    cwist_redis_reply_t *reply = NULL;
    cwist_error_t err = cwist_redis_command_argv_reply(conn, 2, argv, lens, &reply);
    long long count = -1;
    if (cwist_error_is_ok(&err) && reply && reply->type == ':') count = reply->integer;
    cwist_redis_reply_free(reply);
    return count;
}

/* #1864 Finding 3: XAUTOCLAIM COUNT 1 must not reset idle timers of other
 * expired PEL entries so multiple expired jobs can be reclaimed immediately. */
static int t_redis_autoclaim_preserves_other_expired(cwist_redis_t *conn) {
    char name[96];
    make_name(name, sizeof(name), "redis-autoclaim-count1");
    cwist_job_queue_t *q = cwist_job_queue_create_redis(
        conn, &(cwist_job_queue_opts_t){.name = name, .visibility_timeout_ms = 500});
    CHECK(q != NULL, "queue for autoclaim test was not created");

    for (int i = 0; i < 3; i++) {
        char payload[16];
        int n = snprintf(payload, sizeof(payload), "job-%d", i);
        cwist_error_t err = cwist_job_queue_enqueue(q, payload, (size_t)n, "batch");
        CHECK(err.error.err_i16 == 0, "enqueue for autoclaim test failed");
    }
    for (int i = 0; i < 3; i++) {
        cwist_job_t *job = NULL;
        cwist_error_t err = cwist_job_queue_claim(q, 2000, &job);
        CHECK(err.error.err_i16 == 0 && job, "initial claim for autoclaim test failed");
        cwist_job_destroy(job); /* drop all 3 without ack */
    }
    sleep_ms(650);

    /* All 3 expired jobs must be reclaimed immediately (< 350ms total), NOT
     * pushed back another 500ms visibility timeout each. */
    uint64_t t0 = test_now_ms();
    for (int i = 0; i < 3; i++) {
        cwist_job_t *job = NULL;
        cwist_error_t err = cwist_job_queue_claim(q, 300, &job);
        CHECK(err.error.err_i16 == 0 && job, "failed to reclaim all expired jobs promptly");
        CHECK(cwist_job_attempts(job) == 2, "reclaimed job attempts != 2");
        err = cwist_job_queue_ack(q, job);
        CHECK(err.error.err_i16 == 0, "ack after reclaim failed");
    }
    uint64_t elapsed = test_now_ms() - t0;
    CHECK(elapsed < 400, "autoclaim took too long (likely dropped extra PEL entries)");
    cwist_job_queue_destroy(q);
    return 0;
}

/* #1864 Finding 4: ack, nack, and dead-letter must XDEL entries from stream. */
static int t_redis_stream_trimmed_on_ack_and_nack(cwist_redis_t *conn) {
    char name[96];
    make_name(name, sizeof(name), "redis-xdel");
    cwist_job_queue_t *q = cwist_job_queue_create_redis(
        conn, &(cwist_job_queue_opts_t){.name = name, .max_retries = 1, .retry_delay_ms = 10});
    CHECK(q != NULL, "queue for xdel test was not created");

    CHECK(cwist_job_queue_enqueue(q, "one", 3, "t").error.err_i16 == 0, "enqueue 1 failed");
    CHECK(cwist_job_queue_enqueue(q, "two", 3, "t").error.err_i16 == 0, "enqueue 2 failed");
    CHECK(redis_stream_len(conn, name) == 2, "expected 2 entries in stream before claim");

    cwist_job_t *j1 = NULL;
    CHECK(cwist_job_queue_claim(q, 2000, &j1).error.err_i16 == 0 && j1, "claim 1 failed");
    CHECK(cwist_job_queue_ack(q, j1).error.err_i16 == 0, "ack 1 failed");
    CHECK(redis_stream_len(conn, name) == 1, "ack did not XDEL stream entry");

    cwist_job_t *j2 = NULL;
    CHECK(cwist_job_queue_claim(q, 2000, &j2).error.err_i16 == 0 && j2, "claim 2 failed");
    CHECK(cwist_job_queue_nack(q, j2).error.err_i16 == 0, "nack 2 failed");
    CHECK(redis_stream_len(conn, name) == 0, "nack did not XDEL stream entry");

    cwist_job_queue_destroy(q);
    return 0;
}

typedef struct {
    int listen_fd;
    uint16_t port;
    pthread_t thread;
} drop_redis_server;

static void *drop_redis_main(void *arg) {
    drop_redis_server *s = (drop_redis_server *)arg;
    int fd = accept(s->listen_fd, NULL, NULL);
    if (fd >= 0) {
        char buf[1024];
        /* Answer JQ_GROUP_SCRIPT EVAL with :1, then immediately close TCP. */
        (void)recv(fd, buf, sizeof(buf), 0);
        static const char ok[] = ":1\r\n";
        (void)send(fd, ok, sizeof(ok) - 1, MSG_NOSIGNAL);
        close(fd);
    }
    close(s->listen_fd);
    return NULL;
}

/* #1864 Finding 5: broken Redis connection must return CWIST_FAILURE promptly,
 * never busy-spin until deadline and return CWIST_ERROR_TIMEOUT. */
static int t_redis_claim_propagates_io_error(void) {
    drop_redis_server s;
    memset(&s, 0, sizeof(s));
    s.listen_fd = socket(AF_INET, SOCK_STREAM, 0);
    CHECK(s.listen_fd >= 0, "socket failed");
    struct sockaddr_in addr = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    CHECK(bind(s.listen_fd, (struct sockaddr *)&addr, sizeof(addr)) == 0, "bind failed");
    socklen_t alen = sizeof(addr);
    CHECK(getsockname(s.listen_fd, (struct sockaddr *)&addr, &alen) == 0, "getsockname failed");
    s.port = ntohs(addr.sin_port);
    CHECK(listen(s.listen_fd, 1) == 0, "listen failed");
    CHECK(pthread_create(&s.thread, NULL, drop_redis_main, &s) == 0, "pthread_create failed");

    cwist_redis_t *conn = cwist_redis_connect("127.0.0.1", s.port);
    CHECK(conn != NULL, "connect to drop server failed");
    cwist_job_queue_t *q =
        cwist_job_queue_create_redis(conn, &(cwist_job_queue_opts_t){.name = "io-err-test"});
    CHECK(q != NULL, "queue create on drop server failed");
    pthread_join(s.thread, NULL);

    cwist_job_t *job = NULL;
    uint64_t t0 = test_now_ms();
    cwist_error_t err = cwist_job_queue_claim(q, 5000, &job);
    uint64_t elapsed = test_now_ms() - t0;
    CHECK(err.error.err_i16 == CWIST_FAILURE && !job,
          "claim on broken Redis did not propagate CWIST_FAILURE");
    CHECK(elapsed < 1000, "claim on broken Redis spun instead of failing promptly");

    cwist_job_queue_destroy(q);
    cwist_redis_close(conn);
    return 0;
}

/* #1858 Finding 7: queue and claimed job strings must survive full-GC flush. */
static int t_redis_full_gc_disown(const char *host, int port) {
    pid_t pid = fork();
    CHECK(pid >= 0, "fork failed for full-GC test");
    if (pid == 0) {
        cwist_full_gc(true);
        cwist_redis_t *c = cwist_redis_connect(host, port);
        if (!c) _exit(2);
        char name[96];
        make_name(name, sizeof(name), "redis-fullgc");
        cwist_job_queue_t *q = cwist_job_queue_create_redis(
            c, &(cwist_job_queue_opts_t){.name = name, .consumer = "gc-worker"});
        if (!q) _exit(3);
        /* cwist-ack: cwist_gc_scope_flush */
        cwist_gc_scope_flush();
        if (cwist_job_queue_enqueue(q, "gc-payload", 10, "gc-type").error.err_i16 != 0) _exit(4);
        cwist_job_t *job = NULL;
        if (cwist_job_queue_claim(q, 2000, &job).error.err_i16 != 0 || !job) _exit(5);
        /* cwist-ack: cwist_gc_scope_flush */
        cwist_gc_scope_flush();
        size_t plen = 0;
        const void *p = cwist_job_payload(job, &plen);
        if (!cwist_job_id(job) || !cwist_job_type(job) ||
            strcmp(cwist_job_type(job), "gc-type") != 0 || plen != 10 ||
            memcmp(p, "gc-payload", 10) != 0)
            _exit(6);
        if (cwist_job_queue_ack(q, job).error.err_i16 != 0) _exit(7);
        cwist_job_queue_destroy(q);
        cwist_redis_close(c);
        _exit(0);
    }
    int status = 0;
    CHECK(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0,
          "full-GC durable queue child failed");
    return 0;
}

/* #1877: delayed enqueue directly into Redis ZSET, claimable only after delay_ms. */
static int t_redis_enqueue_delayed(cwist_redis_t *conn) {
    char name[96];
    make_name(name, sizeof(name), "redis-delayed");
    cwist_job_queue_t *q =
        cwist_job_queue_create_redis(conn, &(cwist_job_queue_opts_t){.name = name});
    CHECK(q != NULL, "queue for delayed enqueue test was not created");

    const char binary[] = {'d', '\0', 'l', 'y'};
    char out_id[64] = {0};
    cwist_error_t err =
        cwist_job_queue_enqueue_delayed(q, "delayed-type", binary, sizeof(binary), 350, out_id,
                                        sizeof(out_id));
    CHECK(cwist_error_is_ok(&err) && out_id[0] != '\0', "enqueue_delayed failed");

    /* Must not be claimable before delay_ms elapses. */
    cwist_job_t *job = NULL;
    err = cwist_job_queue_claim(q, 80, &job);
    CHECK(err.error.err_i16 == CWIST_ERROR_TIMEOUT && !job,
          "delayed job was claimed before delay elapsed");

    sleep_ms(350);
    err = cwist_job_queue_claim(q, 2000, &job);
    CHECK(cwist_error_is_ok(&err) && job, "delayed job was not claimed after delay");
    size_t len = 0;
    const void *payload = cwist_job_payload(job, &len);
    CHECK(len == sizeof(binary) && memcmp(payload, binary, len) == 0,
          "delayed job payload mismatch");
    CHECK(cwist_job_type(job) && strcmp(cwist_job_type(job), "delayed-type") == 0,
          "delayed job type mismatch");
    CHECK(cwist_job_attempts(job) == 1, "delayed job initial attempts != 1");
    CHECK(cwist_error_is_ok(&err), "delayed claim error check");
    err = cwist_job_queue_ack(q, job);
    CHECK(cwist_error_is_ok(&err), "ack delayed job failed");

    cwist_job_queue_destroy(q);
    return 0;
}

/* #1877: extend_lease refreshes pending idle time so long-running jobs are not reclaimed. */
static int t_redis_extend_lease(cwist_redis_t *conn) {
    char name[96];
    make_name(name, sizeof(name), "redis-lease");
    cwist_job_queue_t *q1 = cwist_job_queue_create_redis(
        conn, &(cwist_job_queue_opts_t){
                  .name = name, .consumer = "worker-a", .visibility_timeout_ms = 450});
    cwist_job_queue_t *q2 = cwist_job_queue_create_redis(
        conn, &(cwist_job_queue_opts_t){
                  .name = name, .consumer = "worker-b", .visibility_timeout_ms = 450});
    CHECK(q1 != NULL && q2 != NULL, "queues for extend_lease test were not created");

    cwist_error_t err = cwist_job_queue_enqueue(q1, "long-job", 8, "work");
    CHECK(cwist_error_is_ok(&err), "enqueue for extend_lease failed");

    cwist_job_t *job = NULL;
    err = cwist_job_queue_claim(q1, 2000, &job);
    CHECK(cwist_error_is_ok(&err) && job, "claim for extend_lease failed");

    /* Invalid extra_ms and mismatched queue must be rejected. */
    err = cwist_job_queue_extend_lease(q1, job, UINT64_MAX);
    CHECK(err.error.err_i16 == CWIST_ERROR_INVALID_PARAM, "overflow extra_ms accepted");
    err = cwist_job_queue_extend_lease(q2, job, 450);
    CHECK(err.error.err_i16 == CWIST_ERROR_INVALID_PARAM, "wrong queue accepted");

    sleep_ms(260);
    err = cwist_job_queue_extend_lease(q1, job, 450);
    CHECK(cwist_error_is_ok(&err), "extend_lease failed");

    /* Total elapsed ~520ms > 450ms visibility_timeout_ms, yet still leased by q1. */
    sleep_ms(220);
    cwist_job_t *stolen = NULL;
    err = cwist_job_queue_claim(q2, 80, &stolen);
    CHECK(err.error.err_i16 == CWIST_ERROR_TIMEOUT && !stolen,
          "extended lease job was prematurely reclaimed by another worker");

    err = cwist_job_queue_ack(q1, job);
    CHECK(cwist_error_is_ok(&err), "ack after extend_lease failed");

    cwist_job_queue_destroy(q2);
    cwist_job_queue_destroy(q1);
    return 0;
}

/* #1877: replay_dead moves dead-letter entries back onto the ready stream. */
static int t_redis_replay_dead(cwist_redis_t *conn) {
    char name[96];
    make_name(name, sizeof(name), "redis-replay-dead");
    cwist_job_queue_t *q = cwist_job_queue_create_redis(
        conn, &(cwist_job_queue_opts_t){.name = name, .max_retries = 1, .retry_delay_ms = 0});
    CHECK(q != NULL, "queue for replay_dead test was not created");

    const char *payloads[3] = {"dead-0", "dead-1", "dead-2"};
    for (int i = 0; i < 3; i++) {
        cwist_error_t err = cwist_job_queue_enqueue(q, payloads[i], 6, "dlq-job");
        CHECK(cwist_error_is_ok(&err), "enqueue for replay_dead failed");
        cwist_job_t *j = NULL;
        err = cwist_job_queue_claim(q, 2000, &j);
        CHECK(cwist_error_is_ok(&err) && j, "claim for replay_dead failed");
        err = cwist_job_queue_nack(q, j);
        CHECK(cwist_error_is_ok(&err), "nack to DLQ failed");
    }

    uint64_t dead = 0;
    cwist_error_t err = cwist_job_queue_dead_count(q, &dead);
    CHECK(cwist_error_is_ok(&err) && dead == 3, "expected 3 dead jobs before replay");

    /* Replay first 2 dead jobs in FIFO order. */
    size_t replayed = 0;
    err = cwist_job_queue_replay_dead(q, 2, &replayed);
    CHECK(cwist_error_is_ok(&err) && replayed == 2, "replay_dead(2) count mismatch");

    err = cwist_job_queue_dead_count(q, &dead);
    CHECK(cwist_error_is_ok(&err) && dead == 1, "expected 1 dead job remaining after replay(2)");

    for (int i = 0; i < 2; i++) {
        cwist_job_t *j = NULL;
        err = cwist_job_queue_claim(q, 2000, &j);
        CHECK(cwist_error_is_ok(&err) && j, "claim replayed job failed");
        size_t len = 0;
        const void *p = cwist_job_payload(j, &len);
        CHECK(len == 6 && memcmp(p, payloads[i], 6) == 0, "replayed payload order/data mismatch");
        CHECK(cwist_job_type(j) && strcmp(cwist_job_type(j), "dlq-job") == 0,
              "replayed job type mismatch");
        CHECK(cwist_job_attempts(j) == 1, "replayed job should start with attempts == 1");
        err = cwist_job_queue_ack(q, j);
        CHECK(cwist_error_is_ok(&err), "ack replayed job failed");
    }

    /* Replay remaining 1 dead job. */
    replayed = 0;
    err = cwist_job_queue_replay_dead(q, 10, &replayed);
    CHECK(cwist_error_is_ok(&err) && replayed == 1, "replay_dead(10) count mismatch");
    cwist_job_t *last = NULL;
    err = cwist_job_queue_claim(q, 2000, &last);
    CHECK(cwist_error_is_ok(&err) && last, "claim last replayed job failed");
    size_t len = 0;
    const void *p = cwist_job_payload(last, &len);
    CHECK(len == 6 && memcmp(p, payloads[2], 6) == 0, "last replayed payload mismatch");
    err = cwist_job_queue_ack(q, last);
    CHECK(cwist_error_is_ok(&err), "ack last replayed job failed");

    /* Replaying an empty DLQ succeeds with 0 replayed. */
    replayed = 99;
    err = cwist_job_queue_replay_dead(q, 5, &replayed);
    CHECK(cwist_error_is_ok(&err) && replayed == 0, "replay_dead on empty DLQ != 0");

    cwist_job_queue_destroy(q);
    return 0;
}

/* --- Backend factories -------------------------------------------------- */

typedef struct {
    cwist_redis_t *conn;
} redis_ctx_t;

static cwist_job_queue_t *create_redis(void *ctx, const char *name,
                                       const cwist_job_queue_opts_t *opts) {
    (void)name;
    return cwist_job_queue_create_redis(((redis_ctx_t *)ctx)->conn, opts);
}

typedef struct {
    cwist_nats_t *nats;
} nats_ctx_t;

static cwist_job_queue_t *create_nats(void *ctx, const char *name,
                                      const cwist_job_queue_opts_t *opts) {
    (void)name;
    return cwist_job_queue_create_nats(((nats_ctx_t *)ctx)->nats, opts);
}

static int strict_required(void) {
    const char *v = getenv("CWIST_TEST_REQUIRE_DURABLE_QUEUE");
    return v && v[0] != '\0' && strcmp(v, "0") != 0;
}

int main(void) {
    int rc = 0;
    int strict = strict_required();
    int redis_ran = 0;
    int nats_ran = 0;

    cwist_nats_t *invalid_nats = (cwist_nats_t *)1;
    cwist_error_t invalid_err = cwist_nats_connect(&invalid_nats, "://");
    CHECK(invalid_err.error.err_i16 != 0 && invalid_nats == NULL,
          "failed NATS connect must leave the output handle NULL");

    /* Parameter guards for new #1877 durable queue APIs (run even without servers). */
    {
        size_t replayed = 99;
        cwist_error_t e = cwist_job_queue_enqueue_delayed(NULL, "t", "x", 1, 100, NULL, 0);
        CHECK(e.error.err_i16 == CWIST_ERROR_INVALID_PARAM, "enqueue_delayed(NULL) guard");
        e = cwist_job_queue_extend_lease(NULL, NULL, 100);
        CHECK(e.error.err_i16 == CWIST_ERROR_INVALID_PARAM, "extend_lease(NULL) guard");
        e = cwist_job_queue_replay_dead(NULL, 5, &replayed);
        CHECK(e.error.err_i16 == CWIST_ERROR_INVALID_PARAM && replayed == 0,
              "replay_dead(NULL) guard");
    }

    if (t_redis_claim_propagates_io_error() != 0) {
        fprintf(stderr, "[durable_queue] Redis claim I/O error propagation test failed.\n");
        rc = 1;
    }

    /* Redis backend. */
    const char *host = getenv("CWIST_REDIS_HOST") ? getenv("CWIST_REDIS_HOST") : "127.0.0.1";
    int port = getenv("CWIST_REDIS_PORT") ? atoi(getenv("CWIST_REDIS_PORT")) : 6379;
    cwist_redis_t *conn = cwist_redis_connect(host, port);
    if (!conn) {
        if (strict) {
            fprintf(stderr,
                    "[durable_queue] REQUIRED: no Redis server at %s:%d "
                    "(CWIST_TEST_REQUIRE_DURABLE_QUEUE=1).\n",
                    host, port);
            rc = 1;
        } else {
            printf("[durable_queue] No Redis server at %s:%d, skipping redis backend.\n", host,
                   port);
        }
    } else {
        redis_ctx_t ctx = {conn};
        int r = run_suite(create_redis, &ctx, "redis");
        if (r == -2 && strict) {
            fprintf(stderr,
                    "[durable_queue] REQUIRED: Redis queue factory failed at %s:%d "
                    "(CWIST_TEST_REQUIRE_DURABLE_QUEUE=1).\n",
                    host, port);
            rc = 1;
        } else if (r != 0) {
            fprintf(stderr, "[durable_queue] Redis backend tests failed (%d).\n", r);
            rc = 1;
        } else {
            printf("[durable_queue] Redis backend tests passed.\n");
            redis_ran = 1;
            if (t_redis_dead_letter_publish_failure(conn) != 0) {
                fprintf(stderr, "[durable_queue] Redis dead-letter failure test failed.\n");
                rc = 1;
            }
            if (t_redis_delivery_count_failure(conn) != 0) {
                fprintf(stderr, "[durable_queue] Redis delivery-count failure test failed.\n");
                rc = 1;
            }
            if (t_redis_type_allocation_failure(conn) != 0) {
                fprintf(stderr, "[durable_queue] Redis type allocation failure test failed.\n");
                rc = 1;
            }
            if (t_redis_delivery_count_overflow(conn) != 0) {
                fprintf(stderr, "[durable_queue] Redis delivery-count overflow test failed.\n");
                rc = 1;
            }
            if (t_redis_autoclaim_preserves_other_expired(conn) != 0) {
                fprintf(stderr, "[durable_queue] Redis autoclaim COUNT 1 test failed.\n");
                rc = 1;
            }
            if (t_redis_stream_trimmed_on_ack_and_nack(conn) != 0) {
                fprintf(stderr, "[durable_queue] Redis stream XDEL trim test failed.\n");
                rc = 1;
            }
            if (t_redis_full_gc_disown(host, port) != 0) {
                fprintf(stderr, "[durable_queue] Redis full-GC disown test failed.\n");
                rc = 1;
            }
            if (t_redis_enqueue_delayed(conn) != 0) {
                fprintf(stderr, "[durable_queue] Redis enqueue_delayed test failed.\n");
                rc = 1;
            }
            if (t_redis_extend_lease(conn) != 0) {
                fprintf(stderr, "[durable_queue] Redis extend_lease test failed.\n");
                rc = 1;
            }
            if (t_redis_replay_dead(conn) != 0) {
                fprintf(stderr, "[durable_queue] Redis replay_dead test failed.\n");
                rc = 1;
            }
        }
        cwist_redis_close(conn);
    }

    /* NATS backend (requires JetStream). */
    const char *url = getenv("CWIST_NATS_URL") ? getenv("CWIST_NATS_URL") : "nats://127.0.0.1:4222";
    cwist_nats_t *nats = NULL;
    cwist_error_t err = cwist_nats_connect(&nats, url);
    if (err.error.err_i16 != 0 || !nats) {
        if (strict) {
            fprintf(stderr,
                    "[durable_queue] REQUIRED: no NATS server at %s "
                    "(CWIST_TEST_REQUIRE_DURABLE_QUEUE=1).\n",
                    url);
            rc = 1;
        } else {
            printf("[durable_queue] No NATS server at %s, skipping nats backend.\n", url);
        }
    } else {
        nats_ctx_t ctx = {nats};
        int r = run_suite(create_nats, &ctx, "nats");
        if (r == -2) {
            if (strict) {
                fprintf(stderr,
                        "[durable_queue] REQUIRED: NATS server at %s has no JetStream (or queue "
                        "factory failed) (CWIST_TEST_REQUIRE_DURABLE_QUEUE=1).\n",
                        url);
                rc = 1;
            } else {
                printf(
                    "[durable_queue] NATS server at %s has no JetStream, skipping nats backend.\n",
                    url);
            }
        } else if (r != 0) {
            fprintf(stderr, "[durable_queue] NATS backend tests failed (%d).\n", r);
            rc = 1;
        } else {
            printf("[durable_queue] NATS backend tests passed.\n");
            nats_ran = 1;
        }
        cwist_nats_destroy(nats);
    }

    if (strict) {
        if (rc == 0 && (!redis_ran || !nats_ran)) {
            fprintf(stderr,
                    "[durable_queue] REQUIRED: strict mode needs both backends executed "
                    "(redis=%d nats=%d) (CWIST_TEST_REQUIRE_DURABLE_QUEUE=1).\n",
                    redis_ran, nats_ran);
            rc = 1;
        }
        if (rc == 0) printf("All durable queue tests passed (redis and nats backends executed).\n");
        return rc;
    }

    if (rc == 0) printf("All durable queue tests passed (skipped backends logged above).\n");
    return rc;
}
