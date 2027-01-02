/**
 * @file durable_queue.c
 * @brief Durable job queue backends over Redis (streams) and NATS (JetStream).
 *
 * EXPERIMENTAL (v3.7 Phase 4). See include/cwist/sys/job/durable_queue.h.
 *
 * Redis layout (prefix `cwist:jq:<name>:`):
 * - `<prefix>s`   stream; entries carry `type` + `payload` fields
 * - `<prefix>a`   hash: entry id -> delivery count (visibility-timeout
 *                 redeliveries increment it; ack/nack/dead-letter remove it)
 * - `<prefix>delay` zset: nacked jobs parked until their due time; each member
 *                 is [entry_id | blob] to keep identical jobs distinct. The blob
 *                 is [type_len:4BE][attempts:4BE][type][payload]
 * - `<prefix>dead`  list: dead-lettered blobs
 *
 * Claim order per poll: reap due delayed jobs (Lua, atomic), reclaim stale
 * pending entries via XAUTOCLAIM (visibility timeout), then read new
 * entries via XREADGROUP. Dead-lettering happens when the delivery count
 * exceeds max_retries.
 *
 * NATS layout: JetStream stream `<name>` (subject `<name>.jobs`) with a
 * durable pull consumer (AckWait = visibility, MaxDeliver = max_retries+1
 * as headroom). Exhausted deliveries are terminated and republished to a
 * companion `<name>_DEAD` stream, so both backends expose a dead count.
 */
#define _POSIX_C_SOURCE 200809L
#include <cwist/sys/job/durable_queue.h>
#include <cwist/core/mem/alloc.h>
#include <cwist/core/mem/gc.h>
#ifdef CWIST_NATS
#include <cwist/net/nats/cwist_nats.h>
#endif
#include <cwist/net/redis/cwist_redis.h>
#ifdef CWIST_NATS
#include <nats.h>
#endif
#include <stdio.h>
#include <errno.h>
#include <limits.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define CWIST_JQ_GROUP "cwist-jq"
#define CWIST_JQ_DEFAULT_VISIBILITY_MS 30000u
#define CWIST_JQ_DEFAULT_MAX_RETRIES 5u
#define CWIST_JQ_MAX_POLL_SLICE_MS 200u /* max single XREADGROUP BLOCK */
#define CWIST_JQ_MAX_AUTOCLAIM_PAGES 16u /* max XAUTOCLAIM cursor pages per poll */
#define CWIST_JQ_NATS_DLQ_RETRIES 16u /* extra JetStream MaxDeliver headroom for DLQ retries */
#define CWIST_JQ_MAX_NOT_BEFORE_DELAY_MS (365ULL * 24ULL * 60ULL * 60ULL * 1000ULL)

/* Atomically dead-letters a pending stream entry: only pushes if still pending
 * for this consumer and only acknowledges/cleans up after RPUSH succeeds.
 * Returns 1 (dead-lettered), 0 (entry no longer pending or owned by another
 * consumer). Passes group name in ARGV[1] (not KEYS) for Redis Cluster
 * compatibility (#2007). */
static const char *JQ_DEAD_LETTER_SCRIPT =
    "local p = redis.call('XPENDING', KEYS[1], ARGV[1], ARGV[2], ARGV[2], 1)\n"
    "if #p == 0 or not p[1] or p[1][1] ~= ARGV[2] or p[1][2] ~= ARGV[4] then return 0 end\n"
    "redis.call('RPUSH', KEYS[2], ARGV[3])\n"
    "redis.call('XACK', KEYS[1], ARGV[1], ARGV[2])\n"
    "redis.call('XDEL', KEYS[1], ARGV[2])\n"
    "redis.call('HDEL', KEYS[3], ARGV[2])\n"
    "return 1\n";

/* Atomically acknowledges a stream entry owned by this consumer, removes it
 * from the stream, and drops its attempts hash entry. Passes group name in
 * ARGV[1] (not KEYS) for Redis Cluster compatibility (#2007). */
static const char *JQ_ACK_SCRIPT =
    "local p = redis.call('XPENDING', KEYS[1], ARGV[1], ARGV[2], ARGV[2], 1)\n"
    "if #p == 0 or not p[1] or p[1][1] ~= ARGV[2] or p[1][2] ~= ARGV[3] then return 0 end\n"
    "local ok = redis.call('XACK', KEYS[1], ARGV[1], ARGV[2])\n"
    "if ok > 0 then redis.call('XDEL', KEYS[1], ARGV[2]) end\n"
    "redis.call('HDEL', KEYS[2], ARGV[2])\n"
    "return ok\n";

/* Atomically schedules a nacked job owned by this consumer: XACK + XDEL, then
 * either park it in the delay zset or dead-letter it. Returns 1 (delayed),
 * 2 (dead-lettered), 0 (entry no longer pending or owned by another consumer).
 * Passes group name in ARGV[1] (not KEYS) for Redis Cluster compatibility (#2007). */
static const char *JQ_NACK_SCRIPT =
    "local p = redis.call('XPENDING', KEYS[1], ARGV[1], ARGV[2], ARGV[2], 1)\n"
    "if #p == 0 or not p[1] or p[1][1] ~= ARGV[2] or p[1][2] ~= ARGV[7] then return 0 end\n"
    "local ok = redis.call('XACK', KEYS[1], ARGV[1], ARGV[2])\n"
    "if ok == 0 then return 0 end\n"
    "redis.call('XDEL', KEYS[1], ARGV[2])\n"
    "redis.call('HDEL', KEYS[4], ARGV[2])\n"
    "if tonumber(ARGV[3]) > tonumber(ARGV[4]) or "
    "(ARGV[3] == '4294967295' and ARGV[4] == '4294967295') then\n"
    "  redis.call('RPUSH', KEYS[2], ARGV[5])\n"
    "  return 2\n"
    "end\n"
    "redis.call('ZADD', KEYS[3], ARGV[6], ARGV[2] .. '|' .. ARGV[5])\n"
    "return 1\n";

/* Moves due delayed blobs back onto the stream. The attempts hash is
 * pre-seeded with attempts-1 because the fresh-claim path HINCRBYs.
 * Corrupt/truncated blobs are removed to avoid looping Lua errors. */
static const char *JQ_REAP_SCRIPT =
    "local items = redis.call('ZRANGEBYSCORE', KEYS[1], '-inf', ARGV[1], "
    "'LIMIT', 0, 128)\n"
    "for _, item in ipairs(items) do\n"
    "  local sep = string.find(item, '|', 1, true)\n"
    "  local blob = sep and string.sub(item, sep + 1) or item\n"
    "  if #blob < 8 then\n"
    "    redis.call('ZREM', KEYS[1], item)\n"
    "  else\n"
    "    local tl = string.byte(blob,1)*16777216 + string.byte(blob,2)*65536 + "
    "string.byte(blob,3)*256 + string.byte(blob,4)\n"
    "    local at = string.byte(blob,5)*16777216 + string.byte(blob,6)*65536 + "
    "string.byte(blob,7)*256 + string.byte(blob,8)\n"
    "    if #blob < 8 + tl then\n"
    "      redis.call('ZREM', KEYS[1], item)\n"
    "    else\n"
    "      local id = redis.call('XADD', KEYS[2], '*', 'type', "
    "string.sub(blob, 9, 8 + tl), 'payload', string.sub(blob, 9 + tl))\n"
    "      local seed = (at > 0) and (at - 1) or 0\n"
    "      redis.call('HSET', KEYS[3], id, seed)\n"
    "      redis.call('ZREM', KEYS[1], item)\n"
    "    end\n"
    "  end\n"
    "end\n"
    "return #items\n";

/* Ensures the consumer group exists; 1 = created, 2 = already existed,
 * 0 = real error. */
static const char *JQ_GROUP_SCRIPT =
    "local ok, err = pcall(redis.call, 'XGROUP', 'CREATE', KEYS[1], ARGV[1], "
    "'$', 'MKSTREAM')\n"
    "if ok then return 1 end\n"
    "if string.match(err, 'BUSYGROUP') then return 2 end\n"
    "return 0\n";

/* Refreshes the pending idle timer of an in-flight entry if still pending
 * for this consumer. Returns 1 when refreshed, 0 when the entry is no longer
 * pending or owned by another consumer. Passes group name in ARGV[1] (not KEYS)
 * for Redis Cluster compatibility (#1896). */
static const char *JQ_EXTEND_LEASE_SCRIPT =
    "local p = redis.call('XPENDING', KEYS[1], ARGV[1], ARGV[2], ARGV[2], 1)\n"
    "if #p == 0 or not p[1] or p[1][1] ~= ARGV[2] or p[1][2] ~= ARGV[3] then return 0 end\n"
    "local c = redis.call('XCLAIM', KEYS[1], ARGV[1], ARGV[3], 0, ARGV[2], "
    "'IDLE', 0, 'JUSTID')\n"
    "if #c == 0 then return 0 end\n"
    "return 1\n";

/* Moves up to ARGV[1] valid dead-letter blobs from KEYS[1] (dead list) back onto
 * KEYS[2] (ready stream), skipping corrupt entries without stranding later valid
 * entries. Returns (replayed * 2 + more) where more is 1 if KEYS[1] is non-empty. */
static const char *JQ_REPLAY_DEAD_SCRIPT =
    "local n = tonumber(ARGV[1])\n"
    "local replayed = 0\n"
    "local popped = 0\n"
    "while replayed < n and popped < 1024 do\n"
    "  local blob = redis.call('LPOP', KEYS[1])\n"
    "  if not blob then break end\n"
    "  popped = popped + 1\n"
    "  if #blob >= 8 then\n"
    "    local tl = string.byte(blob,1)*16777216 + string.byte(blob,2)*65536 + "
    "string.byte(blob,3)*256 + string.byte(blob,4)\n"
    "    if #blob >= 8 + tl then\n"
    "      redis.call('XADD', KEYS[2], '*', 'type', "
    "string.sub(blob, 9, 8 + tl), 'payload', string.sub(blob, 9 + tl))\n"
    "      replayed = replayed + 1\n"
    "    end\n"
    "  end\n"
    "end\n"
    "local more = (redis.call('LLEN', KEYS[1]) > 0) and 1 or 0\n"
    "return replayed * 2 + more\n";

typedef cwist_error_t (*jq_dead_count_fn)(cwist_job_queue_t *q, uint64_t *out_count);

#ifdef CWIST_NATS
static cwist_error_t jq_nats_dead_count(cwist_job_queue_t *q, uint64_t *out_count);
#endif

typedef struct {
    cwist_redis_t *conn; /* borrowed */
    char *stream;
    char *attempts;
    char *dead;
    char *delay;
    char *consumer; /* owned copy */
} jq_redis_t;

#ifdef CWIST_NATS
typedef struct {
    natsConnection *conn; /* borrowed */
    jsCtx *js;
    natsSubscription *sub;
    char *subject;      /* <base>.jobs */
    char *dead_subject; /* <base>.dead */
    char *dead_stream;  /* <base>_DEAD */
} jq_nats_t;
#endif

struct cwist_job_queue {
    int backend; /* 0 = redis, 1 = nats */
    char *name;
    char *consumer;
    uint64_t visibility_timeout_ms;
    uint32_t max_retries;
    uint64_t retry_delay_ms;
    jq_dead_count_fn dead_count;
    union {
        jq_redis_t redis;
#ifdef CWIST_NATS
        jq_nats_t nats;
#endif
    } u;
};

struct cwist_job {
    cwist_job_queue_t *q;
    void *backend; /* natsMsg* for the NATS backend, NULL for redis */
    char *id;
    char *type; /* NULL or owned copy */
    unsigned char *payload;
    size_t payload_len;
    uint32_t attempts;
};

/** @brief Wrap a raw int16 status code into a cwist_error_t (CWIST_ERR_INT16 carrier). */
static cwist_error_t jq_err(int16_t code) {
    cwist_error_t e = make_error(CWIST_ERR_INT16);
    e.error.err_i16 = code;
    return e;
}

/** @brief Current CLOCK_MONOTONIC time in milliseconds; monotonic and unaffected by wall-clock
 * changes. Used for local poll deadlines. */
static uint64_t jq_now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

/** @brief Current CLOCK_REALTIME Unix epoch time in milliseconds for persisted Redis schedules. */
static uint64_t jq_wall_now_ms(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_REALTIME, &ts) != 0 || ts.tv_sec < 0) return 0;
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

static uint64_t jq_deadline_after(uint64_t timeout_ms) {
    uint64_t now = jq_now_ms();
    return timeout_ms > UINT64_MAX - now ? UINT64_MAX : now + timeout_ms;
}

static _Atomic unsigned int jq_consumer_seq = 0;
static _Atomic uint64_t jq_delay_seq = 0;

/** @brief Build an owned default consumer name "w<pid>-<seq>"; unique per process run. */
static char *jq_default_consumer(void) {
    char buf[64];
    unsigned int seq = atomic_fetch_add_explicit(&jq_consumer_seq, 1, memory_order_relaxed) + 1;
    snprintf(buf, sizeof(buf), "w%d-%u", (int)getpid(), seq);
    return cwist_strdup(buf);
}

/** Copy opts with defaults filled in; returns false on invalid/ENOMEM. */
static bool jq_opts_init(cwist_job_queue_t *q, const cwist_job_queue_opts_t *opts) {
    if (!opts || !opts->name || !*opts->name) return false;
    if (q->backend == 0 && strpbrk(opts->name, ":{}") != NULL) return false;
    if (opts->retry_delay_ms > (uint64_t)INT64_MAX) return false;
    q->name = cwist_strdup(opts->name);
    if (q->name && cwist_full_gc_enabled()) cwist_gc_scope_disown(q->name);
    q->consumer =
        opts->consumer && *opts->consumer ? cwist_strdup(opts->consumer) : jq_default_consumer();
    if (q->consumer && cwist_full_gc_enabled()) cwist_gc_scope_disown(q->consumer);
    q->visibility_timeout_ms =
        opts->visibility_timeout_ms ? opts->visibility_timeout_ms : CWIST_JQ_DEFAULT_VISIBILITY_MS;
#ifdef CWIST_NATS
    if (q->visibility_timeout_ms > (uint64_t)INT64_MAX / 1000000u) return false;
#endif
    q->max_retries = opts->max_retries ? opts->max_retries : CWIST_JQ_DEFAULT_MAX_RETRIES;
    q->retry_delay_ms = opts->retry_delay_ms;
    if (!q->name || !q->consumer) return false;
    return true;
}

/**
 * @brief Free a job and all its owned resources.
 * @param job Job to release (NULL is a no-op). Also destroys the borrowed
 *            backend natsMsg, if any.
 */
static void cwist_job_free(cwist_job_t *job) {
    if (!job) return;
#ifdef CWIST_NATS
    if (job->backend) natsMsg_Destroy((natsMsg *)job->backend);
#endif
    cwist_free(job->id);
    cwist_free(job->type);
    cwist_free(job->payload);
    cwist_free(job);
}

/** @brief Public alias of cwist_job_free(); releases a job returned by claim. */
void cwist_job_destroy(cwist_job_t *job) {
    cwist_job_free(job);
}

/** @brief Return the job payload pointer and store its length in @a len (0 on NULL job). */
const void *cwist_job_payload(const cwist_job_t *job, size_t *len) {
    if (!job) {
        if (len) *len = 0;
        return NULL;
    }
    if (len) *len = job->payload_len;
    return job->payload;
}

/** @brief Return the job type string, or NULL if none / NULL job. */
const char *cwist_job_type(const cwist_job_t *job) {
    return job ? job->type : NULL;
}

/** @brief Return the backend entry id of the job, or NULL for a NULL job. */
const char *cwist_job_id(const cwist_job_t *job) {
    return job ? job->id : NULL;
}

/** @brief Return the delivery attempt count of the job (0 for a NULL job). */
uint32_t cwist_job_attempts(const cwist_job_t *job) {
    return job ? job->attempts : 0;
}

/* --- Redis backend ------------------------------------------------------ */

/** @brief Allocate an owned Redis key "cwist:jq:<name>:<suffix>"; NULL on ENOMEM. */
static char *jq_key(const char *name, const char *suffix) {
    size_t n = strlen(name) + strlen(suffix) + 16;
    char *key = cwist_alloc(n);
    if (key) {
        if (cwist_full_gc_enabled()) cwist_gc_scope_disown(key);
        snprintf(key, n, "cwist:jq:%s:%s", name, suffix);
    }
    return key;
}

/**
 * @brief Run an argv-style Redis command and keep only the reply.
 * @retval err 0 on success with *reply set; CWIST_FAILURE otherwise, with
 *         *reply freed and NULLed.
 */
static cwist_error_t jq_redis_cmd(cwist_redis_t *conn, size_t argc, const void *const *argv,
                                  const size_t *argv_lens, cwist_redis_reply_t **reply) {
    cwist_error_t err = cwist_redis_command_argv_reply(conn, argc, argv, argv_lens, reply);
    if (!cwist_error_is_ok(&err) || !*reply || (*reply)->type == '-') {
        cwist_redis_reply_free(*reply);
        *reply = NULL;
        return jq_err(CWIST_FAILURE);
    }
    return jq_err(0);
}

/** Run a command whose reply we only need the integer value of. */
static cwist_error_t jq_redis_int(cwist_redis_t *conn, size_t argc, const void *const *argv,
                                  const size_t *argv_lens, long long *out) {
    cwist_redis_reply_t *reply = NULL;
    cwist_error_t err = jq_redis_cmd(conn, argc, argv, argv_lens, &reply);
    if (!cwist_error_is_ok(&err)) return err;
    bool ok = true;
    if (reply->type == ':') {
        *out = reply->integer;
    } else if (reply->type == '$' && reply->str) {
        char *end = NULL;
        errno = 0;
        *out = strtoll(reply->str, &end, 10);
        ok = end != reply->str && end && *end == '\0' && errno != ERANGE;
    } else {
        ok = false;
    }
    cwist_redis_reply_free(reply);
    return jq_err(ok ? 0 : CWIST_FAILURE);
}

/** Pack [type_len:4BE][attempts:4BE][type][payload] into an owned blob. */
static char *jq_blob(const char *type, uint32_t attempts, const void *payload, size_t payload_len,
                     size_t *out_len) {
    size_t type_size = type ? strlen(type) : 0;
    if (type_size > UINT32_MAX || type_size > SIZE_MAX - 8 ||
        payload_len > SIZE_MAX - 8 - type_size)
        return NULL;
    uint32_t type_len = (uint32_t)type_size;
    size_t len = 8 + type_len + payload_len;
    char *blob = cwist_alloc(len ? len : 1);
    if (!blob) return NULL;
    blob[0] = (char)(type_len >> 24);
    blob[1] = (char)(type_len >> 16);
    blob[2] = (char)(type_len >> 8);
    blob[3] = (char)type_len;
    blob[4] = (char)(attempts >> 24);
    blob[5] = (char)(attempts >> 16);
    blob[6] = (char)(attempts >> 8);
    blob[7] = (char)attempts;
    if (type_len) memcpy(blob + 8, type, type_len);
    if (payload_len) memcpy(blob + 8 + type_len, payload, payload_len);
    *out_len = len;
    return blob;
}

/**
 * @brief Redis backend: append a job to the stream (XADD with type/payload fields).
 * @param type Optional job type (NULL stored as empty); payload may be binary.
 */
static cwist_error_t jq_redis_enqueue(cwist_job_queue_t *q, const void *payload, size_t payload_len,
                                      const char *type) {
    jq_redis_t *rs = &q->u.redis;
    const char empty[] = "";
    if (!type) type = empty;
    const void *argv[] = {"XADD", rs->stream, "*", "type", type, "payload", payload};
    size_t lens[] = {4, strlen(rs->stream), 1, 4, strlen(type), 7, payload_len};
    cwist_redis_reply_t *reply = NULL;
    cwist_error_t err = jq_redis_cmd(rs->conn, 7, argv, lens, &reply);
    cwist_redis_reply_free(reply);
    return err;
}

/** Look up a field in a stream entry's [k1, v1, k2, v2, ...] array. */
static const cwist_redis_reply_t *jq_entry_field(const cwist_redis_reply_t *fields,
                                                 const char *name) {
    if (!fields || fields->type != '*') return NULL;
    for (size_t i = 0; i + 1 < fields->elements; i += 2) {
        const cwist_redis_reply_t *k = fields->element[i];
        if (k && k->str && strcmp(k->str, name) == 0) return fields->element[i + 1];
    }
    return NULL;
}

/**
 * @brief Build an owned cwist_job_t from a [id, fields] stream entry reply.
 * @return New job, or NULL on malformed entry or allocation failure.
 */
static cwist_job_t *jq_job_from_entry(cwist_job_queue_t *q, const cwist_redis_reply_t *entry) {
    if (!entry || entry->type != '*' || entry->elements != 2 || !entry->element[0] ||
        !entry->element[0]->str)
        return NULL;
    const cwist_redis_reply_t *id = entry->element[0];
    const cwist_redis_reply_t *fields = entry->element[1];
    const cwist_redis_reply_t *type = jq_entry_field(fields, "type");
    const cwist_redis_reply_t *payload = jq_entry_field(fields, "payload");

    cwist_job_t *job = cwist_alloc(sizeof(*job));
    if (!job) return NULL;
    if (cwist_full_gc_enabled()) cwist_gc_scope_disown(job);
    memset(job, 0, sizeof(*job));
    job->q = q;
    job->id = cwist_strndup(id->str, id->len);
    if (job->id && cwist_full_gc_enabled()) cwist_gc_scope_disown(job->id);
    if (type && type->str && type->len) {
        job->type = cwist_strndup(type->str, type->len);
        if (job->type && cwist_full_gc_enabled()) cwist_gc_scope_disown(job->type);
    }
    job->payload_len = payload && payload->str ? payload->len : 0;
    if (job->payload_len) {
        job->payload = cwist_alloc(job->payload_len);
        if (job->payload) {
            if (cwist_full_gc_enabled()) cwist_gc_scope_disown(job->payload);
            memcpy(job->payload, payload->str, job->payload_len);
        }
    }
    if (!job->id || (type && type->str && type->len && !job->type) ||
        (job->payload_len && !job->payload)) {
        cwist_job_free(job);
        return NULL;
    }
    return job;
}

/** Increment the delivery count for a redis entry id. */
static cwist_error_t jq_redis_delivery_count(cwist_job_queue_t *q, const char *id, size_t id_len,
                                             uint32_t *out_attempts) {
    jq_redis_t *rs = &q->u.redis;
    char one[] = "1";
    const void *argv[] = {"HINCRBY", rs->attempts, id, one};
    size_t lens[] = {7, strlen(rs->attempts), id_len, 1};
    long long n = 0;
    cwist_error_t err = jq_redis_int(rs->conn, 4, argv, lens, &n);
    if (n <= 0 || n > (long long)UINT32_MAX) return jq_err(CWIST_FAILURE);
    if (cwist_error_is_ok(&err)) *out_attempts = (uint32_t)n;
    return err;
}

/** Run a command whose reply payload is discarded; propagates Redis errors. */
static cwist_error_t jq_redis_run(cwist_redis_t *conn, size_t argc, const void *const *argv,
                                  const size_t *argv_lens) {
    cwist_redis_reply_t *reply = NULL;
    cwist_error_t err = jq_redis_cmd(conn, argc, argv, argv_lens, &reply);
    cwist_redis_reply_free(reply);
    return err;
}

/** Dead-letter a stream entry atomically only if still pending and RPUSH succeeds. */
static bool jq_redis_dead_letter(cwist_job_queue_t *q, const char *id, size_t id_len,
                                 const char *type, const void *payload, size_t payload_len,
                                 uint32_t attempts) {
    jq_redis_t *rs = &q->u.redis;
    size_t blob_len = 0;
    char *blob = jq_blob(type, attempts, payload, payload_len, &blob_len);
    if (!blob) return false;
    const char three[] = "3";
    const void *argv[] = {"EVAL",       JQ_DEAD_LETTER_SCRIPT, three, rs->stream, rs->dead,
                          rs->attempts, CWIST_JQ_GROUP,        id,    blob,       rs->consumer};
    size_t lens[] = {4,
                     strlen(JQ_DEAD_LETTER_SCRIPT),
                     1,
                     strlen(rs->stream),
                     strlen(rs->dead),
                     strlen(rs->attempts),
                     strlen(CWIST_JQ_GROUP),
                     id_len,
                     blob_len,
                     strlen(rs->consumer)};
    long long rc = 0;
    cwist_error_t err = jq_redis_int(rs->conn, 10, argv, lens, &rc);
    cwist_free(blob);
    return cwist_error_is_ok(&err) && rc >= 0;
}

/** Reclaim at most one expired pending entry; may dead-letter exhausted ones. */
static cwist_error_t jq_redis_autoclaim(cwist_job_queue_t *q, cwist_job_t **out_job) {
    *out_job = NULL;
    jq_redis_t *rs = &q->u.redis;
    char vis[32];
    int vis_len = snprintf(vis, sizeof(vis), "%llu", (unsigned long long)q->visibility_timeout_ms);
    char cursor[64] = "0-0";
    size_t cursor_len = 3;
    const char *count = "1";
    cwist_job_t *job = NULL;

    for (unsigned int page = 0; page < CWIST_JQ_MAX_AUTOCLAIM_PAGES && !job; page++) {
        const void *argv[] = {"XAUTOCLAIM", rs->stream, CWIST_JQ_GROUP, rs->consumer,
                              vis,          cursor,     "COUNT",        count};
        size_t lens[] = {10,
                         strlen(rs->stream),
                         strlen(CWIST_JQ_GROUP),
                         strlen(rs->consumer),
                         (size_t)vis_len,
                         cursor_len,
                         5,
                         1};
        cwist_redis_reply_t *reply = NULL;
        cwist_error_t err = jq_redis_cmd(rs->conn, 8, argv, lens, &reply);
        if (!cwist_error_is_ok(&err) || !reply || reply->type != '*' || reply->elements < 2) {
            cwist_redis_reply_free(reply);
            return jq_err(CWIST_FAILURE);
        }
        const cwist_redis_reply_t *entries = reply->element[1];
        if (entries && entries->type == '*') {
            for (size_t i = 0; i < entries->elements && !job; i++) {
                cwist_job_t *candidate = jq_job_from_entry(q, entries->element[i]);
                if (!candidate) continue;
                uint32_t attempts = 0;
                cwist_error_t derr =
                    jq_redis_delivery_count(q, candidate->id, strlen(candidate->id), &attempts);
                if (!cwist_error_is_ok(&derr)) {
                    cwist_job_free(candidate);
                    continue;
                }
                if (attempts <= q->max_retries) {
                    candidate->attempts = attempts;
                    job = candidate;
                } else {
                    if (!jq_redis_dead_letter(q, candidate->id, strlen(candidate->id),
                                              candidate->type, candidate->payload,
                                              candidate->payload_len, attempts)) {
                        fprintf(stderr,
                                "cwist_job_queue: failed to dead-letter redis job %s on queue %s\n",
                                candidate->id, q->name ? q->name : "");
                    }
                    cwist_job_free(candidate);
                }
            }
        }
        const cwist_redis_reply_t *next_id = reply->element[0];
        bool more = !job && next_id && next_id->str && next_id->len > 0 &&
                    next_id->len < sizeof(cursor) &&
                    !(next_id->len == 3 && memcmp(next_id->str, "0-0", 3) == 0) &&
                    !(next_id->len == cursor_len && memcmp(next_id->str, cursor, cursor_len) == 0);
        if (more) {
            memcpy(cursor, next_id->str, next_id->len);
            cursor[next_id->len] = '\0';
            cursor_len = next_id->len;
        }
        cwist_redis_reply_free(reply);
        if (!more) break;
    }
    *out_job = job;
    return jq_err(0);
}

/** Read one new entry (BLOCK up to block_ms). */
static cwist_error_t jq_redis_readgroup(cwist_job_queue_t *q, uint64_t block_ms,
                                        cwist_job_t **out_job) {
    *out_job = NULL;
    jq_redis_t *rs = &q->u.redis;
    char block[32];
    int block_len = snprintf(block, sizeof(block), "%llu", (unsigned long long)block_ms);
    const char gt[] = ">";
    const void *argv[] = {"XREADGROUP", "GROUP", CWIST_JQ_GROUP, rs->consumer, "COUNT", "1",
                          "BLOCK",      block,   "STREAMS",      rs->stream,   gt};
    size_t lens[] = {10,
                     5,
                     strlen(CWIST_JQ_GROUP),
                     strlen(rs->consumer),
                     5,
                     1,
                     5,
                     (size_t)block_len,
                     7,
                     strlen(rs->stream),
                     1};
    cwist_redis_reply_t *reply = NULL;
    cwist_error_t err = jq_redis_cmd(rs->conn, 11, argv, lens, &reply);
    if (!cwist_error_is_ok(&err) || !reply) {
        cwist_redis_reply_free(reply);
        return jq_err(CWIST_FAILURE);
    }
    /* XREADGROUP BLOCK timeout returns nil bulk string ($-1) or nil/empty array. */
    if ((reply->type == '$' && reply->integer == -1) ||
        (reply->type == '*' && (reply->integer == -1 || reply->elements == 0))) {
        cwist_redis_reply_free(reply);
        return jq_err(0);
    }
    if (reply->type != '*') {
        cwist_redis_reply_free(reply);
        return jq_err(CWIST_FAILURE);
    }
    cwist_job_t *job = NULL;
    const cwist_redis_reply_t *top = reply->element[0];
    if (top && top->type == '*' && top->elements == 2 && top->element[1] &&
        top->element[1]->type == '*') {
        const cwist_redis_reply_t *entries = top->element[1];
        for (size_t i = 0; i < entries->elements && !job; i++) {
            cwist_job_t *candidate = jq_job_from_entry(q, entries->element[i]);
            if (!candidate) continue;
            uint32_t attempts = 0;
            cwist_error_t derr =
                jq_redis_delivery_count(q, candidate->id, strlen(candidate->id), &attempts);
            if (cwist_error_is_ok(&derr)) {
                candidate->attempts = attempts;
                job = candidate;
            } else {
                cwist_job_free(candidate);
            }
        }
    }
    cwist_redis_reply_free(reply);
    *out_job = job;
    return jq_err(0);
}

/** @brief Move delayed blobs whose due time passed back onto the stream (Lua). */
static cwist_error_t jq_redis_reap_delay(cwist_job_queue_t *q) {
    jq_redis_t *rs = &q->u.redis;
    char now[32];
    int now_len = snprintf(now, sizeof(now), "%llu", (unsigned long long)jq_wall_now_ms());
    const char three[] = "3";
    const void *argv[] = {"EVAL", JQ_REAP_SCRIPT, three, rs->delay, rs->stream, rs->attempts, now};
    size_t lens[] = {4,
                     strlen(JQ_REAP_SCRIPT),
                     1,
                     strlen(rs->delay),
                     strlen(rs->stream),
                     strlen(rs->attempts),
                     (size_t)now_len};
    return jq_redis_run(rs->conn, 7, argv, lens);
}

/**
 * @brief Redis backend: claim one job within timeout_ms.
 * @return 0 with *job set on success; CWIST_ERROR_TIMEOUT when the deadline
 *         passes with no job; CWIST_FAILURE on Redis I/O or protocol error.
 *         Polls reaped delayed jobs, then stale pending entries, then blocks
 *         for new entries.
 */
static cwist_error_t jq_redis_claim(cwist_job_queue_t *q, uint64_t timeout_ms, cwist_job_t **job) {
    uint64_t deadline = jq_deadline_after(timeout_ms);
    bool polled = false;
    for (;;) {
        cwist_error_t err = jq_redis_reap_delay(q);
        if (!cwist_error_is_ok(&err)) return err;
        cwist_job_t *found = NULL;
        err = jq_redis_autoclaim(q, &found);
        if (!cwist_error_is_ok(&err)) return err;
        if (found) {
            *job = found;
            return jq_err(0);
        }
        uint64_t now = jq_now_ms();
        if (polled && now >= deadline) return jq_err(CWIST_ERROR_TIMEOUT);
        polled = true;
        uint64_t block = deadline > now ? deadline - now : 1;
        if (block > CWIST_JQ_MAX_POLL_SLICE_MS) block = CWIST_JQ_MAX_POLL_SLICE_MS;
        uint64_t before_read = jq_now_ms();
        err = jq_redis_readgroup(q, block, &found);
        if (!cwist_error_is_ok(&err)) return err;
        if (found) {
            *job = found;
            return jq_err(0);
        }
        uint64_t after_read = jq_now_ms();
        if (after_read >= deadline) return jq_err(CWIST_ERROR_TIMEOUT);
        /* Avoid busy-spinning if XREADGROUP returned without blocking (e.g.,
         * skipped malformed entry or non-blocking peer). */
        if (after_read == before_read) {
            uint64_t rem = deadline - after_read;
            uint64_t backoff_ms = rem < 10 ? rem : 10;
            struct timespec ts = {0, (long)(backoff_ms * 1000000L)};
            nanosleep(&ts, NULL);
        }
    }
}

/** @brief Redis backend: acknowledge a job (XACK) and drop its attempts hash entry atomically. */
static cwist_error_t jq_redis_ack(cwist_job_queue_t *q, cwist_job_t *job) {
    jq_redis_t *rs = &q->u.redis;
    const char two[] = "2";
    const void *argv[] = {"EVAL",       JQ_ACK_SCRIPT,  two,     rs->stream,
                          rs->attempts, CWIST_JQ_GROUP, job->id, rs->consumer};
    size_t lens[] = {4,
                     strlen(JQ_ACK_SCRIPT),
                     1,
                     strlen(rs->stream),
                     strlen(rs->attempts),
                     strlen(CWIST_JQ_GROUP),
                     strlen(job->id),
                     strlen(rs->consumer)};
    cwist_redis_reply_t *reply = NULL;
    cwist_error_t err = jq_redis_cmd(rs->conn, 8, argv, lens, &reply);
    cwist_redis_reply_free(reply);
    return err;
}

/**
 * @brief Redis backend: negatively acknowledge a job via the JQ_NACK_SCRIPT
 *        Lua script, parking it in the delay zset or dead-lettering it once
 *        max_retries is exceeded.
 * @retval CWIST_ERROR_NOMEM if the delay blob cannot be allocated.
 */
static cwist_error_t jq_redis_nack(cwist_job_queue_t *q, cwist_job_t *job) {
    jq_redis_t *rs = &q->u.redis;
    uint32_t next = job->attempts == UINT32_MAX ? UINT32_MAX : job->attempts + 1;
    uint64_t now = jq_wall_now_ms();
    uint64_t due = q->retry_delay_ms > UINT64_MAX - now ? UINT64_MAX : now + q->retry_delay_ms;
    char next_buf[16], max_buf[16], due_buf[32];
    int next_len = snprintf(next_buf, sizeof(next_buf), "%u", next);
    int max_len = snprintf(max_buf, sizeof(max_buf), "%u", q->max_retries);
    int due_len = snprintf(due_buf, sizeof(due_buf), "%llu", (unsigned long long)due);
    size_t blob_len = 0;
    char *blob = jq_blob(job->type, next, job->payload, job->payload_len, &blob_len);
    if (!blob) return jq_err(CWIST_ERROR_NOMEM);
    const char four[] = "4";
    const void *argv[] = {"EVAL",    JQ_NACK_SCRIPT, four,           rs->stream, rs->dead,
                          rs->delay, rs->attempts,   CWIST_JQ_GROUP, job->id,    next_buf,
                          max_buf,   blob,           due_buf,        rs->consumer};
    size_t lens[] = {4,
                     strlen(JQ_NACK_SCRIPT),
                     1,
                     strlen(rs->stream),
                     strlen(rs->dead),
                     strlen(rs->delay),
                     strlen(rs->attempts),
                     strlen(CWIST_JQ_GROUP),
                     strlen(job->id),
                     (size_t)next_len,
                     (size_t)max_len,
                     blob_len,
                     (size_t)due_len,
                     strlen(rs->consumer)};
    cwist_redis_reply_t *reply = NULL;
    cwist_error_t err = jq_redis_cmd(rs->conn, 14, argv, lens, &reply);
    cwist_redis_reply_free(reply);
    cwist_free(blob);
    return err;
}

/** @brief Redis backend: store the length of the dead-letter list in *out_count. */
static cwist_error_t jq_redis_dead_count(cwist_job_queue_t *q, uint64_t *out_count) {
    jq_redis_t *rs = &q->u.redis;
    const void *argv[] = {"LLEN", rs->dead};
    size_t lens[] = {4, strlen(rs->dead)};
    long long n = 0;
    cwist_error_t err = jq_redis_int(rs->conn, 2, argv, lens, &n);
    if (cwist_error_is_ok(&err)) *out_count = n > 0 ? (uint64_t)n : 0;
    return err;
}

/** @brief Redis backend: park a job directly into the delayed ZSET scored by now + delay_ms. */
static cwist_error_t jq_redis_enqueue_delayed(cwist_job_queue_t *q, const char *type,
                                              const void *payload, size_t payload_len,
                                              uint64_t delay_ms, char *out_id, size_t out_id_cap) {
    jq_redis_t *rs = &q->u.redis;
    uint64_t now = jq_wall_now_ms();
    uint64_t due = delay_ms > UINT64_MAX - now ? UINT64_MAX : now + delay_ms;
    uint64_t seq = atomic_fetch_add_explicit(&jq_delay_seq, 1, memory_order_relaxed) + 1;

    char id_buf[64];
    int id_n = snprintf(id_buf, sizeof(id_buf), "d-%llu-%d-%llu", (unsigned long long)now,
                        (int)getpid(), (unsigned long long)seq);
    if (id_n <= 0 || (size_t)id_n >= sizeof(id_buf)) return jq_err(CWIST_FAILURE);
    size_t id_len = (size_t)id_n;

    size_t blob_len = 0;
    char *blob = jq_blob(type, 1, payload, payload_len, &blob_len);
    if (!blob) return jq_err(CWIST_ERROR_NOMEM);

    if (blob_len > SIZE_MAX - id_len - 1) {
        cwist_free(blob);
        return jq_err(CWIST_ERROR_INVALID_PARAM);
    }
    size_t member_len = id_len + 1 + blob_len;
    char *member = cwist_alloc(member_len);
    if (!member) {
        cwist_free(blob);
        return jq_err(CWIST_ERROR_NOMEM);
    }
    memcpy(member, id_buf, id_len);
    member[id_len] = '|';
    memcpy(member + id_len + 1, blob, blob_len);
    cwist_free(blob);

    char due_buf[32];
    int due_len = snprintf(due_buf, sizeof(due_buf), "%llu", (unsigned long long)due);
    const void *argv[] = {"ZADD", rs->delay, due_buf, member};
    size_t lens[] = {4, strlen(rs->delay), (size_t)due_len, member_len};
    cwist_error_t err = jq_redis_run(rs->conn, 4, argv, lens);
    cwist_free(member);
    if (cwist_error_is_ok(&err) && out_id && out_id_cap > 0) {
        snprintf(out_id, out_id_cap, "%s", id_buf);
    }
    return err;
}

/** @brief Redis backend: refresh the pending idle time of a claimed job. */
static cwist_error_t jq_redis_extend_lease(cwist_job_queue_t *q, const cwist_job_t *job,
                                           uint64_t extra_ms) {
    (void)extra_ms;
    jq_redis_t *rs = &q->u.redis;
    const char one[] = "1";
    const void *argv[] = {"EVAL",         JQ_EXTEND_LEASE_SCRIPT, one, rs->stream,
                          CWIST_JQ_GROUP, job->id,                rs->consumer};
    size_t lens[] = {4,
                     strlen(JQ_EXTEND_LEASE_SCRIPT),
                     1,
                     strlen(rs->stream),
                     strlen(CWIST_JQ_GROUP),
                     strlen(job->id),
                     strlen(rs->consumer)};
    long long refreshed = 0;
    cwist_error_t err = jq_redis_int(rs->conn, 7, argv, lens, &refreshed);
    if (!cwist_error_is_ok(&err)) return err;
    return refreshed > 0 ? jq_err(CWIST_SUCCESS) : jq_err(CWIST_FAILURE);
}

/** @brief Redis backend: move up to max_count entries from dead list back onto ready stream. */
static cwist_error_t jq_redis_replay_dead(cwist_job_queue_t *q, size_t max_count,
                                          size_t *out_replayed) {
    jq_redis_t *rs = &q->u.redis;
    size_t total = 0;
    const char two[] = "2";
    while (total < max_count) {
        size_t batch = max_count - total;
        if (batch > 128) batch = 128;
        char batch_buf[32];
        int batch_len = snprintf(batch_buf, sizeof(batch_buf), "%zu", batch);
        const void *argv[] = {"EVAL",   JQ_REPLAY_DEAD_SCRIPT, two,
                              rs->dead, rs->stream,            batch_buf};
        size_t lens[] = {4,
                         strlen(JQ_REPLAY_DEAD_SCRIPT),
                         1,
                         strlen(rs->dead),
                         strlen(rs->stream),
                         (size_t)batch_len};
        long long ret = 0;
        cwist_error_t err = jq_redis_int(rs->conn, 6, argv, lens, &ret);
        if (!cwist_error_is_ok(&err)) {
            if (out_replayed) *out_replayed = total;
            return err;
        }
        if (ret <= 0) break;
        size_t n = (size_t)(ret / 2);
        bool more = (ret & 1) != 0;
        total += n;
        if (!more) break;
    }
    if (out_replayed) *out_replayed = total;
    return jq_err(CWIST_SUCCESS);
}

/**
 * @brief Create a durable job queue backed by Redis streams.
 * @param conn Borrowed Redis connection (must outlive the queue).
 * @return New queue with consumer group ensured, or NULL on invalid opts,
 *         ENOMEM, or Redis error. Frees nothing on @a conn.
 */
cwist_job_queue_t *cwist_job_queue_create_redis(cwist_redis_t *conn,
                                                const cwist_job_queue_opts_t *opts) {
    if (!conn) return NULL;
    cwist_job_queue_t *q = cwist_alloc(sizeof(*q));
    if (!q) return NULL;
    if (cwist_full_gc_enabled()) cwist_gc_scope_disown(q);
    memset(q, 0, sizeof(*q));
    q->backend = 0;
    if (!jq_opts_init(q, opts)) goto fail;
    q->dead_count = jq_redis_dead_count;
    jq_redis_t *rs = &q->u.redis;
    rs->conn = conn;
    rs->stream = jq_key(q->name, "s");
    rs->attempts = jq_key(q->name, "a");
    rs->dead = jq_key(q->name, "dead");
    rs->delay = jq_key(q->name, "delay");
    rs->consumer = cwist_strdup(q->consumer);
    if (rs->consumer && cwist_full_gc_enabled()) cwist_gc_scope_disown(rs->consumer);
    if (!rs->stream || !rs->attempts || !rs->dead || !rs->delay || !rs->consumer) goto fail;

    const void *argv[] = {"EVAL", JQ_GROUP_SCRIPT, "1", rs->stream, CWIST_JQ_GROUP};
    size_t lens[] = {4, strlen(JQ_GROUP_SCRIPT), 1, strlen(rs->stream), strlen(CWIST_JQ_GROUP)};
    long long created = 0;
    cwist_error_t gerr = jq_redis_int(conn, 5, argv, lens, &created);
    if (!cwist_error_is_ok(&gerr) || created == 0) goto fail;
    return q;

fail:
    if (q) {
        if (q->u.redis.stream) cwist_free(q->u.redis.stream);
        if (q->u.redis.attempts) cwist_free(q->u.redis.attempts);
        if (q->u.redis.dead) cwist_free(q->u.redis.dead);
        if (q->u.redis.delay) cwist_free(q->u.redis.delay);
        if (q->u.redis.consumer) cwist_free(q->u.redis.consumer);
        cwist_free(q->name);
        cwist_free(q->consumer);
        cwist_free(q);
    }
    return NULL;
}

/* --- NATS backend ------------------------------------------------------- */

#ifdef CWIST_NATS
/** [A-Za-z0-9_-] only; everything else becomes '_' (stream/consumer name and
 * subject-safe base). */
static char *jq_sanitize(const char *name) {
    size_t len = strlen(name);
    char *out = cwist_alloc(len + 1);
    if (!out) return NULL;
    for (size_t i = 0; i < len; i++) {
        char c = name[i];
        out[i] = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                         c == '-' || c == '_'
                     ? c
                     : '_';
    }
    out[len] = '\0';
    return out;
}

/**
 * @brief Create the JetStream stream if it does not already exist (file storage).
 * @retval 0 on success (already present or created); CWIST_FAILURE otherwise.
 */
static cwist_error_t jq_nats_ensure_stream(jq_nats_t *ns, const char *stream, const char *subject,
                                           const char *owner) {
    jsErrCode jerr = 0;
    jsStreamInfo *si = NULL;
    if (js_GetStreamInfo(&si, ns->js, stream, NULL, &jerr) == NATS_OK) {
        /* Queue names are sanitized into stream names, so different names
         * ("orders.v1", "orders_v1") or a name ending in "_DEAD" can land on
         * a stream that belongs to another queue. Refuse a stream recorded for
         * a different queue, or one that does not carry this queue's subject
         * (#996). Streams created before the owner was recorded have no
         * description and are only checked by subject. */
        bool ok = si && si->Config;
        if (ok && si->Config->Description && si->Config->Description[0] &&
            strcmp(si->Config->Description, owner) != 0)
            ok = false;
        if (ok) {
            bool has_subject = false;
            for (int i = 0; i < si->Config->SubjectsLen; i++) {
                if (si->Config->Subjects[i] && strcmp(si->Config->Subjects[i], subject) == 0)
                    has_subject = true;
            }
            ok = has_subject;
        }
        jsStreamInfo_Destroy(si);
        return jq_err(ok ? 0 : CWIST_FAILURE);
    }
    const char *subjects[] = {subject};
    jsStreamConfig cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.Name = stream;
    cfg.Description = owner;
    cfg.Subjects = subjects;
    cfg.SubjectsLen = 1;
    cfg.Storage = js_FileStorage;
    if (js_AddStream(&si, ns->js, &cfg, NULL, &jerr) != NATS_OK) return jq_err(CWIST_FAILURE);
    jsStreamInfo_Destroy(si);
    return jq_err(0);
}

/**
 * @brief Create a durable job queue backed by NATS JetStream.
 * @param nats Borrowed cwist_nats wrapper; its native connection must outlive the queue.
 * @return New queue with streams and durable pull consumer ensured, or NULL
 *         on invalid opts, ENOMEM, or NATS error.
 */
cwist_job_queue_t *cwist_job_queue_create_nats(cwist_nats_t *nats,
                                               const cwist_job_queue_opts_t *opts) {
    if (!nats) return NULL;
    natsConnection *nc = cwist_nats_native(nats);
    if (!nc) return NULL;
    cwist_job_queue_t *q = cwist_alloc(sizeof(*q));
    if (!q) return NULL;
    if (cwist_full_gc_enabled()) cwist_gc_scope_disown(q);
    memset(q, 0, sizeof(*q));
    q->backend = 1;
    if (!jq_opts_init(q, opts)) goto fail;
    q->dead_count = jq_nats_dead_count;
    jq_nats_t *ns = &q->u.nats;
    ns->conn = nc;
    char *base = jq_sanitize(q->name);
    char *consumer = jq_sanitize(q->consumer);
    if (!base || !consumer) {
        cwist_free(base);
        cwist_free(consumer);
        goto fail;
    }
    size_t n = strlen(base);
    ns->subject = cwist_alloc(n + 6);
    ns->dead_subject = cwist_alloc(n + 6);
    ns->dead_stream = cwist_alloc(n + 6);
    if (!ns->subject || !ns->dead_subject || !ns->dead_stream) {
        cwist_free(base);
        cwist_free(consumer);
        goto fail;
    }
    if (cwist_full_gc_enabled()) {
        cwist_gc_scope_disown(ns->subject);
        cwist_gc_scope_disown(ns->dead_subject);
        cwist_gc_scope_disown(ns->dead_stream);
    }
    snprintf(ns->subject, n + 6, "%s.jobs", base);
    snprintf(ns->dead_subject, n + 6, "%s.dead", base);
    snprintf(ns->dead_stream, n + 6, "%s_DEAD", base);

    if (natsConnection_JetStream(&ns->js, nc, NULL) != NATS_OK) {
        cwist_free(base);
        cwist_free(consumer);
        goto fail;
    }
    size_t owner_len = strlen(q->name) + 32;
    char *owner = cwist_alloc(owner_len);
    char *dead_owner = cwist_alloc(owner_len);
    cwist_error_t serr = jq_err(CWIST_FAILURE);
    if (owner && dead_owner) {
        snprintf(owner, owner_len, "cwist job queue %s", q->name);
        snprintf(dead_owner, owner_len, "cwist job queue %s (dead letters)", q->name);
        serr = jq_nats_ensure_stream(ns, base, ns->subject, owner);
        if (cwist_error_is_ok(&serr))
            serr = jq_nats_ensure_stream(ns, ns->dead_stream, ns->dead_subject, dead_owner);
    }
    cwist_free(owner);
    cwist_free(dead_owner);
    if (!cwist_error_is_ok(&serr)) {
        cwist_free(base);
        cwist_free(consumer);
        goto fail;
    }

    /* Durable pull consumer; tolerate "already exists" (same config from a
     * previous run). */
    jsErrCode jerr = 0;
    jsConsumerInfo *ci = NULL;
    jsConsumerConfig cc;
    memset(&cc, 0, sizeof(cc));
    cc.Durable = consumer;
    cc.AckPolicy = js_AckExplicit;
    cc.AckWait = (int64_t)q->visibility_timeout_ms * 1000000;
    cc.MaxDeliver = (int64_t)q->max_retries + 1 + (int64_t)CWIST_JQ_NATS_DLQ_RETRIES;
    cc.DeliverPolicy = js_DeliverAll;
    cc.FilterSubject = ns->subject;
    if (js_AddConsumer(&ci, ns->js, base, &cc, NULL, &jerr) == NATS_OK) {
        jsConsumerInfo_Destroy(ci);
    } else if (js_GetConsumerInfo(&ci, ns->js, base, consumer, NULL, &jerr) != NATS_OK) {
        cwist_free(base);
        cwist_free(consumer);
        goto fail;
    } else {
        bool compatible = ci && ci->Config && ci->Config->Durable &&
                          strcmp(ci->Config->Durable, consumer) == 0 &&
                          ci->Config->FilterSubject &&
                          strcmp(ci->Config->FilterSubject, ns->subject) == 0 &&
                          ci->Config->AckPolicy == cc.AckPolicy && ci->Config->AckWait == cc.AckWait &&
                          ci->Config->MaxDeliver == cc.MaxDeliver &&
                          ci->Config->DeliverPolicy == cc.DeliverPolicy;
        jsConsumerInfo_Destroy(ci);
        if (!compatible) {
            cwist_free(base);
            cwist_free(consumer);
            goto fail;
        }
    }
    if (js_PullSubscribe(&ns->sub, ns->js, ns->subject, consumer, NULL, NULL, &jerr) != NATS_OK ||
        natsConnection_Flush(nc) != NATS_OK) {
        cwist_free(base);
        cwist_free(consumer);
        goto fail;
    }
    cwist_free(base);
    cwist_free(consumer);
    return q;

fail:
    if (q) {
        if (q->u.nats.sub) natsSubscription_Destroy(q->u.nats.sub);
        if (q->u.nats.js) jsCtx_Destroy(q->u.nats.js);
        cwist_free(q->u.nats.subject);
        cwist_free(q->u.nats.dead_subject);
        cwist_free(q->u.nats.dead_stream);
        cwist_free(q->name);
        cwist_free(q->consumer);
        cwist_free(q);
    }
    return NULL;
}

/**
 * @brief NATS backend: publish a job message with an optional "Cwist-Type" header.
 * @retval CWIST_FAILURE on message creation or publish failure.
 */
static cwist_error_t jq_nats_enqueue(cwist_job_queue_t *q, const void *payload, size_t payload_len,
                                     const char *type) {
    jq_nats_t *ns = &q->u.nats;
    natsMsg *msg = NULL;
    if (natsMsg_Create(&msg, ns->subject, NULL, (const char *)payload, (int)payload_len) != NATS_OK)
        return jq_err(CWIST_FAILURE);
    if (type && natsMsgHeader_Set(msg, "Cwist-Type", type) != NATS_OK) {
        natsMsg_Destroy(msg);
        return jq_err(CWIST_FAILURE);
    }
    jsErrCode jerr = 0;
    jsPubAck *pa = NULL;
    natsStatus s = js_PublishMsg(&pa, ns->js, msg, NULL, &jerr);
    if (pa) jsPubAck_Destroy(pa);
    natsMsg_Destroy(msg);
    return s == NATS_OK ? jq_err(0) : jq_err(CWIST_FAILURE);
}

/** Terminate an exhausted delivery only after its dead-stream copy is stored. */
static bool jq_nats_dead_letter(jq_nats_t *ns, natsMsg *msg, const jsMsgMetaData *meta) {
    natsMsg *dm = NULL;
    if (natsMsg_Create(&dm, ns->dead_subject, NULL, natsMsg_GetData(msg),
                       natsMsg_GetDataLength(msg)) != NATS_OK)
        return false;
    const char *type = NULL;
    if (natsMsgHeader_Get(msg, "Cwist-Type", &type) == NATS_OK && type &&
        natsMsgHeader_Set(dm, "Cwist-Type", type) != NATS_OK) {
        natsMsg_Destroy(dm);
        return false;
    }
    if (meta) {
        const char *prefix = ns->dead_stream ? ns->dead_stream : "dlq";
        size_t id_cap = strlen(prefix) + 24;
        char *msg_id = cwist_alloc(id_cap);
        if (!msg_id) {
            natsMsg_Destroy(dm);
            return false;
        }
        snprintf(msg_id, id_cap, "%s:%llu", prefix, (unsigned long long)meta->Sequence.Stream);
        natsStatus hstatus = natsMsgHeader_Set(dm, "Nats-Msg-Id", msg_id);
        cwist_free(msg_id);
        if (hstatus != NATS_OK) {
            natsMsg_Destroy(dm);
            return false;
        }
    }
    jsErrCode jerr = 0;
    jsPubAck *pa = NULL;
    natsStatus status = js_PublishMsg(&pa, ns->js, dm, NULL, &jerr);
    if (pa) jsPubAck_Destroy(pa);
    natsMsg_Destroy(dm);
    if (status != NATS_OK) return false;
    return natsMsg_Term(msg, NULL) == NATS_OK;
}

/**
 * @brief NATS backend: fetch one job within timeout_ms via the pull consumer.
 * @return 0 with *job set; CWIST_ERROR_TIMEOUT on deadline expiry,
 *         CWIST_FAILURE on fetch error, CWIST_ERROR_NOMEM on allocation
 *         failure. Exhausted deliveries are dead-lettered and skipped.
 */
static cwist_error_t jq_nats_claim(cwist_job_queue_t *q, uint64_t timeout_ms, cwist_job_t **job) {
    jq_nats_t *ns = &q->u.nats;
    uint64_t deadline = jq_deadline_after(timeout_ms);
    for (;;) {
        uint64_t now = jq_now_ms();
        uint64_t remaining = now >= deadline ? 1 : deadline - now;
        int64_t slice =
            (int64_t)(remaining > CWIST_JQ_MAX_POLL_SLICE_MS ? CWIST_JQ_MAX_POLL_SLICE_MS
                                                             : remaining);
        natsMsgList list;
        memset(&list, 0, sizeof(list));
        natsStatus s = natsSubscription_Fetch(&list, ns->sub, 1, slice, NULL);
        if (s != NATS_OK) {
            if (s == NATS_TIMEOUT) {
                if (jq_now_ms() >= deadline) return jq_err(CWIST_ERROR_TIMEOUT);
                continue;
            }
            return jq_err(CWIST_FAILURE);
        }
        for (int i = 0; i < list.Count; i++) {
            natsMsg *msg = list.Msgs[i];
            list.Msgs[i] = NULL; /* keep the list from double-destroying it */
            jsMsgMetaData *meta = NULL;
            if (natsMsg_GetMetaData(&meta, msg) != NATS_OK) {
                natsMsg_Destroy(msg);
                continue;
            }
            uint64_t delivered = meta->NumDelivered;
            if (delivered > UINT32_MAX) {
                natsMsg_Destroy(msg);
                jsMsgMetaData_Destroy(meta);
                natsMsgList_Destroy(&list);
                return jq_err(CWIST_FAILURE);
            }
            const char *nb_hdr = NULL;
            bool has_not_before = false;
            if (natsMsgHeader_Get(msg, "Cwist-Not-Before", &nb_hdr) == NATS_OK && nb_hdr &&
                *nb_hdr) {
                bool digits_only = true;
                for (const char *p = nb_hdr; *p; p++) {
                    if (*p < '0' || *p > '9') {
                        digits_only = false;
                        break;
                    }
                }
                if (digits_only) {
                    char *endp = NULL;
                    errno = 0;
                    unsigned long long not_before = strtoull(nb_hdr, &endp, 10);
                    if (errno != ERANGE && endp && *endp == '\0' && not_before > 0) {
                        uint64_t wall_now = jq_wall_now_ms();
                        uint64_t wait_ms =
                            (wall_now < (uint64_t)not_before) ? (uint64_t)not_before - wall_now : 0;
                        if (wait_ms <= CWIST_JQ_MAX_NOT_BEFORE_DELAY_MS) {
                            has_not_before = true;
                            if (wait_ms > 0) {
                                int64_t delay =
                                    wait_ms > (uint64_t)INT64_MAX ? INT64_MAX : (int64_t)wait_ms;
                                (void)natsMsg_NakWithDelay(msg, delay, NULL);
                                natsMsg_Destroy(msg);
                                jsMsgMetaData_Destroy(meta);
                                continue;
                            }
                        }
                    }
                }
            }
            uint64_t effective_delivered =
                (has_not_before && delivered > 1) ? delivered - 1 : delivered;
            if (effective_delivered > (uint64_t)q->max_retries) {
                /* Max deliveries exhausted: park and terminate. On failure,
                 * Nak for retry instead of silently dropping the message. */
                if (!jq_nats_dead_letter(ns, msg, meta)) {
                    if (q->retry_delay_ms) {
                        int64_t delay_ms = q->retry_delay_ms > (uint64_t)INT64_MAX
                                               ? INT64_MAX
                                               : (int64_t)q->retry_delay_ms;
                        (void)natsMsg_NakWithDelay(msg, delay_ms, NULL);
                    } else {
                        (void)natsMsg_Nak(msg, NULL);
                    }
                    natsMsg_Destroy(msg);
                    jsMsgMetaData_Destroy(meta);
                    natsMsgList_Destroy(&list);
                    return jq_err(CWIST_FAILURE);
                }
                natsMsg_Destroy(msg);
                jsMsgMetaData_Destroy(meta);
                continue;
            }
            cwist_job_t *j = cwist_alloc(sizeof(*j));
            if (!j) {
                natsMsg_Destroy(msg);
                jsMsgMetaData_Destroy(meta);
                natsMsgList_Destroy(&list);
                return jq_err(CWIST_ERROR_NOMEM);
            }
            if (cwist_full_gc_enabled()) cwist_gc_scope_disown(j);
            memset(j, 0, sizeof(*j));
            j->q = q;
            j->backend = msg; /* ownership moves to the job */
            char id_buf[32];
            snprintf(id_buf, sizeof(id_buf), "%llu", (unsigned long long)meta->Sequence.Stream);
            j->id = cwist_strdup(id_buf);
            if (j->id && cwist_full_gc_enabled()) cwist_gc_scope_disown(j->id);
            int dlen = natsMsg_GetDataLength(msg);
            j->payload_len = dlen > 0 ? (size_t)dlen : 0;
            if (j->payload_len) {
                j->payload = cwist_alloc(j->payload_len);
                if (j->payload) {
                    if (cwist_full_gc_enabled()) cwist_gc_scope_disown(j->payload);
                    memcpy(j->payload, natsMsg_GetData(msg), j->payload_len);
                }
            }
            const char *type = NULL;
            if (natsMsgHeader_Get(msg, "Cwist-Type", &type) == NATS_OK && type && *type) {
                j->type = cwist_strdup(type);
                if (j->type && cwist_full_gc_enabled()) cwist_gc_scope_disown(j->type);
            }
            j->attempts = (uint32_t)effective_delivered;
            jsMsgMetaData_Destroy(meta);
            if (!j->id || (type && *type && !j->type) || (j->payload_len && !j->payload)) {
                cwist_job_free(j);
                natsMsgList_Destroy(&list);
                return jq_err(CWIST_ERROR_NOMEM);
            }
            natsMsgList_Destroy(&list); /* frees the array, not the claimed msg */
            *job = j;
            return jq_err(0);
        }
        natsMsgList_Destroy(&list);
        if (jq_now_ms() >= deadline) return jq_err(CWIST_ERROR_TIMEOUT);
    }
}

/** @brief NATS backend: ack the message and take over its destruction (job->backend is NULLed). */
static cwist_error_t jq_nats_ack(cwist_job_queue_t *q, cwist_job_t *job) {
    (void)q;
    natsStatus s = natsMsg_Ack((natsMsg *)job->backend, NULL);
    natsMsg_Destroy((natsMsg *)job->backend);
    job->backend = NULL;
    return s == NATS_OK ? jq_err(0) : jq_err(CWIST_FAILURE);
}

/** @brief NATS backend: nak the message (with retry delay if configured) and destroy it;
 * job->backend is NULLed. */
static cwist_error_t jq_nats_nack(cwist_job_queue_t *q, cwist_job_t *job) {
    natsStatus s;
    if (q->retry_delay_ms) {
        int64_t delay_ms = q->retry_delay_ms > (uint64_t)INT64_MAX ? INT64_MAX
                                                                   : (int64_t)q->retry_delay_ms;
        s = natsMsg_NakWithDelay((natsMsg *)job->backend, delay_ms, NULL);
    } else
        s = natsMsg_Nak((natsMsg *)job->backend, NULL);
    natsMsg_Destroy((natsMsg *)job->backend);
    job->backend = NULL;
    return s == NATS_OK ? jq_err(0) : jq_err(CWIST_FAILURE);
}

/** @brief NATS backend: store the message count of the dead-letter stream in *out_count. */
static cwist_error_t jq_nats_dead_count(cwist_job_queue_t *q, uint64_t *out_count) {
    jq_nats_t *ns = &q->u.nats;
    jsErrCode jerr = 0;
    jsStreamInfo *si = NULL;
    if (js_GetStreamInfo(&si, ns->js, ns->dead_stream, NULL, &jerr) != NATS_OK)
        return jq_err(CWIST_FAILURE);
    *out_count = (uint64_t)si->State.Msgs;
    jsStreamInfo_Destroy(si);
    return jq_err(0);
}

static cwist_error_t jq_nats_enqueue_delayed(cwist_job_queue_t *q, const char *type,
                                             const void *payload, size_t payload_len,
                                             uint64_t delay_ms, char *out_id, size_t out_id_cap) {
    jq_nats_t *ns = &q->u.nats;
    natsMsg *msg = NULL;
    if (natsMsg_Create(&msg, ns->subject, NULL, (const char *)payload, (int)payload_len) != NATS_OK)
        return jq_err(CWIST_FAILURE);
    if (type && natsMsgHeader_Set(msg, "Cwist-Type", type) != NATS_OK) {
        natsMsg_Destroy(msg);
        return jq_err(CWIST_FAILURE);
    }
    if (delay_ms > 0) {
        uint64_t wall_now = jq_wall_now_ms();
        if (wall_now == 0 || delay_ms > UINT64_MAX - wall_now) {
            natsMsg_Destroy(msg);
            return jq_err(CWIST_ERROR_INVALID_PARAM);
        }
        char nb_buf[32];
        snprintf(nb_buf, sizeof(nb_buf), "%llu", (unsigned long long)(wall_now + delay_ms));
        if (natsMsgHeader_Set(msg, "Cwist-Not-Before", nb_buf) != NATS_OK) {
            natsMsg_Destroy(msg);
            return jq_err(CWIST_FAILURE);
        }
    }
    jsErrCode jerr = 0;
    jsPubAck *pa = NULL;
    natsStatus s = js_PublishMsg(&pa, ns->js, msg, NULL, &jerr);
    if (s == NATS_OK && pa && out_id && out_id_cap > 0) {
        snprintf(out_id, out_id_cap, "%llu", (unsigned long long)pa->Sequence);
    }
    if (pa) jsPubAck_Destroy(pa);
    natsMsg_Destroy(msg);
    return s == NATS_OK ? jq_err(CWIST_SUCCESS) : jq_err(CWIST_FAILURE);
}

static cwist_error_t jq_nats_extend_lease(cwist_job_queue_t *q, const cwist_job_t *job,
                                          uint64_t extra_ms) {
    (void)q;
    (void)extra_ms;
    if (!job->backend) return jq_err(CWIST_ERROR_INVALID_PARAM);
    natsStatus s = natsMsg_InProgress((natsMsg *)job->backend, NULL);
    return s == NATS_OK ? jq_err(CWIST_SUCCESS) : jq_err(CWIST_FAILURE);
}

static cwist_error_t jq_nats_replay_dead(cwist_job_queue_t *q, size_t max_count,
                                         size_t *out_replayed) {
    jq_nats_t *ns = &q->u.nats;
    jsErrCode jerr = 0;
    jsStreamInfo *si = NULL;
    if (js_GetStreamInfo(&si, ns->js, ns->dead_stream, NULL, &jerr) != NATS_OK)
        return jq_err(CWIST_FAILURE);
    uint64_t first = si->State.FirstSeq;
    uint64_t last = si->State.LastSeq;
    uint64_t msgs = si->State.Msgs;
    jsStreamInfo_Destroy(si);

    size_t replayed = 0;
    if (msgs > 0 && first > 0 && last >= first) {
        for (uint64_t seq = first; seq <= last && replayed < max_count; seq++) {
            natsMsg *dm = NULL;
            natsStatus gs = js_GetMsg(&dm, ns->js, ns->dead_stream, seq, NULL, &jerr);
            if (gs == NATS_NOT_FOUND) continue;
            if (gs != NATS_OK || !dm) {
                if (out_replayed) *out_replayed = replayed;
                return jq_err(CWIST_FAILURE);
            }
            const char *type = NULL;
            (void)natsMsgHeader_Get(dm, "Cwist-Type", &type);
            int dlen = natsMsg_GetDataLength(dm);
            natsMsg *rm = NULL;
            if (natsMsg_Create(&rm, ns->subject, NULL, natsMsg_GetData(dm),
                               dlen > 0 ? dlen : 0) != NATS_OK) {
                natsMsg_Destroy(dm);
                if (out_replayed) *out_replayed = replayed;
                return jq_err(CWIST_FAILURE);
            }
            if (type && natsMsgHeader_Set(rm, "Cwist-Type", type) != NATS_OK) {
                natsMsg_Destroy(rm);
                natsMsg_Destroy(dm);
                if (out_replayed) *out_replayed = replayed;
                return jq_err(CWIST_FAILURE);
            }
            /* Deterministic Nats-Msg-Id makes replay idempotent if js_DeleteMsg
             * fails and the caller retries replay_dead (#1896). */
            const char *prefix = ns->dead_stream ? ns->dead_stream : "dlq";
            size_t id_cap = strlen(prefix) + 32;
            char *msg_id = cwist_alloc(id_cap);
            if (!msg_id) {
                natsMsg_Destroy(rm);
                natsMsg_Destroy(dm);
                if (out_replayed) *out_replayed = replayed;
                return jq_err(CWIST_ERROR_NOMEM);
            }
            snprintf(msg_id, id_cap, "replay:%s:%llu", prefix, (unsigned long long)seq);
            natsStatus hs = natsMsgHeader_Set(rm, "Nats-Msg-Id", msg_id);
            cwist_free(msg_id);
            natsMsg_Destroy(dm);
            if (hs != NATS_OK) {
                natsMsg_Destroy(rm);
                if (out_replayed) *out_replayed = replayed;
                return jq_err(CWIST_FAILURE);
            }
            jsPubAck *pa = NULL;
            natsStatus ps = js_PublishMsg(&pa, ns->js, rm, NULL, &jerr);
            if (pa) jsPubAck_Destroy(pa);
            natsMsg_Destroy(rm);
            if (ps != NATS_OK) {
                if (out_replayed) *out_replayed = replayed;
                return jq_err(CWIST_FAILURE);
            }
            natsStatus ds = js_DeleteMsg(ns->js, ns->dead_stream, seq, NULL, &jerr);
            if (ds != NATS_OK && ds != NATS_NOT_FOUND) {
                if (out_replayed) *out_replayed = replayed;
                return jq_err(CWIST_FAILURE);
            }
            replayed++;
        }
    }
    if (out_replayed) *out_replayed = replayed;
    return jq_err(CWIST_SUCCESS);
}
#else
/* CWIST_NATS=0: the JetStream backend is compiled out; creation reports
 * unsupported the same way an invalid wrapper does. */
cwist_job_queue_t *cwist_job_queue_create_nats(cwist_nats_t *nats,
                                               const cwist_job_queue_opts_t *opts) {
    (void)nats;
    (void)opts;
    return NULL;
}
#endif /* CWIST_NATS */

/* --- Dispatch ----------------------------------------------------------- */

/** @brief Destroy a queue and all backend resources it owns; NULL is a no-op. In-flight jobs are
 * not touched. */
void cwist_job_queue_destroy(cwist_job_queue_t *q) {
    if (!q) return;
    if (q->backend == 0) {
        cwist_free(q->u.redis.stream);
        cwist_free(q->u.redis.attempts);
        cwist_free(q->u.redis.dead);
        cwist_free(q->u.redis.delay);
        cwist_free(q->u.redis.consumer);
    }
#ifdef CWIST_NATS
    else {
        if (q->u.nats.sub) natsSubscription_Destroy(q->u.nats.sub);
        if (q->u.nats.js) jsCtx_Destroy(q->u.nats.js);
        cwist_free(q->u.nats.subject);
        cwist_free(q->u.nats.dead_subject);
        cwist_free(q->u.nats.dead_stream);
    }
#endif
    cwist_free(q->name);
    cwist_free(q->consumer);
    cwist_free(q);
}

/**
 * @brief Enqueue a job payload with an optional type.
 * @retval CWIST_ERROR_INVALID_PARAM on NULL queue or NULL payload with nonzero length.
 */
cwist_error_t cwist_job_queue_enqueue(cwist_job_queue_t *q, const void *payload, size_t payload_len,
                                      const char *type) {
    if (!q || (!payload && payload_len)) return jq_err(CWIST_ERROR_INVALID_PARAM);
    size_t type_len = type ? strlen(type) : 0;
    if (type_len > UINT32_MAX || type_len > SIZE_MAX - 8 ||
        payload_len > SIZE_MAX - 8 - type_len)
        return jq_err(CWIST_ERROR_INVALID_PARAM);
    if (!payload) payload = "";
#ifdef CWIST_NATS
    if (q->backend != 0 && payload_len > INT_MAX) return jq_err(CWIST_ERROR_INVALID_PARAM);
    return q->backend == 0 ? jq_redis_enqueue(q, payload, payload_len, type)
                           : jq_nats_enqueue(q, payload, payload_len, type);
#else
    return jq_redis_enqueue(q, payload, payload_len, type);
#endif
}

/**
 * @brief Claim one job, waiting up to timeout_ms.
 * @return 0 with *job set (NULL on parameter error); backend errors propagate.
 */
cwist_error_t cwist_job_queue_claim(cwist_job_queue_t *q, uint64_t timeout_ms, cwist_job_t **job) {
    if (!q || !job) return jq_err(CWIST_ERROR_INVALID_PARAM);
    *job = NULL;
#ifdef CWIST_NATS
    return q->backend == 0 ? jq_redis_claim(q, timeout_ms, job) : jq_nats_claim(q, timeout_ms, job);
#else
    return jq_redis_claim(q, timeout_ms, job);
#endif
}

/**
 * @brief Acknowledge a claimed job and free it.
 * @retval CWIST_ERROR_INVALID_PARAM if the job does not belong to @a q.
 */
cwist_error_t cwist_job_queue_ack(cwist_job_queue_t *q, cwist_job_t *job) {
    if (!q || !job || job->q != q) return jq_err(CWIST_ERROR_INVALID_PARAM);
#ifdef CWIST_NATS
    cwist_error_t err = q->backend == 0 ? jq_redis_ack(q, job) : jq_nats_ack(q, job);
#else
    cwist_error_t err = jq_redis_ack(q, job);
#endif
    cwist_job_free(job);
    return err;
}

/**
 * @brief Negatively acknowledge a claimed job (retry or dead-letter) and free it.
 * @retval CWIST_ERROR_INVALID_PARAM if the job does not belong to @a q.
 */
cwist_error_t cwist_job_queue_nack(cwist_job_queue_t *q, cwist_job_t *job) {
    if (!q || !job || job->q != q) return jq_err(CWIST_ERROR_INVALID_PARAM);
#ifdef CWIST_NATS
    cwist_error_t err = q->backend == 0 ? jq_redis_nack(q, job) : jq_nats_nack(q, job);
#else
    cwist_error_t err = jq_redis_nack(q, job);
#endif
    cwist_job_free(job);
    return err;
}

/**
 * @brief Store the number of dead-lettered jobs in *out_count.
 * @retval CWIST_ERROR_INVALID_PARAM on NULL arguments; CWIST_FAILURE if the
 *         backend has no dead-count implementation.
 */
cwist_error_t cwist_job_queue_dead_count(cwist_job_queue_t *q, uint64_t *out_count) {
    if (!q || !out_count) return jq_err(CWIST_ERROR_INVALID_PARAM);
    if (!q->dead_count) return jq_err(CWIST_FAILURE);
    return q->dead_count(q, out_count);
}

cwist_error_t cwist_job_queue_enqueue_delayed(cwist_job_queue_t *q, const char *type,
                                              const void *payload, size_t len, uint64_t delay_ms,
                                              char *out_id, size_t out_id_cap) {
    if (out_id && out_id_cap > 0) out_id[0] = '\0';
    if (!q || (!payload && len) || delay_ms > (uint64_t)INT64_MAX)
        return jq_err(CWIST_ERROR_INVALID_PARAM);
    size_t type_len = type ? strlen(type) : 0;
    if (type_len > UINT32_MAX || type_len > SIZE_MAX - 8 || len > SIZE_MAX - 8 - type_len)
        return jq_err(CWIST_ERROR_INVALID_PARAM);
    if (!payload) payload = "";
#ifdef CWIST_NATS
    if (q->backend != 0 && len > INT_MAX) return jq_err(CWIST_ERROR_INVALID_PARAM);
    return q->backend == 0
               ? jq_redis_enqueue_delayed(q, type, payload, len, delay_ms, out_id, out_id_cap)
               : jq_nats_enqueue_delayed(q, type, payload, len, delay_ms, out_id, out_id_cap);
#else
    return jq_redis_enqueue_delayed(q, type, payload, len, delay_ms, out_id, out_id_cap);
#endif
}

cwist_error_t cwist_job_queue_extend_lease(cwist_job_queue_t *q, const cwist_job_t *job,
                                           uint64_t extra_ms) {
    if (!q || !job || job->q != q || extra_ms > (uint64_t)INT64_MAX)
        return jq_err(CWIST_ERROR_INVALID_PARAM);
#ifdef CWIST_NATS
    return q->backend == 0 ? jq_redis_extend_lease(q, job, extra_ms)
                           : jq_nats_extend_lease(q, job, extra_ms);
#else
    return jq_redis_extend_lease(q, job, extra_ms);
#endif
}

cwist_error_t cwist_job_queue_replay_dead(cwist_job_queue_t *q, size_t max_count,
                                          size_t *out_replayed) {
    if (out_replayed) *out_replayed = 0;
    if (!q) return jq_err(CWIST_ERROR_INVALID_PARAM);
    if (max_count == 0) return jq_err(CWIST_SUCCESS);
#ifdef CWIST_NATS
    return q->backend == 0 ? jq_redis_replay_dead(q, max_count, out_replayed)
                           : jq_nats_replay_dead(q, max_count, out_replayed);
#else
    return jq_redis_replay_dead(q, max_count, out_replayed);
#endif
}
