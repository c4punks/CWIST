/**
 * @file http2.c
 * @brief HTTP/2 connection lifecycle, stream table, dispatcher loop, and public entrypoints.
 * @author Lee Yunjin
 * @date 2026-04-27
 */

#include "http2_internal.h"


uint64_t cwist_h2_priv_now_ms(void) {
    return h2_now_ns() / 1000000;
}

/**
 * @brief Monotonic clock in microseconds, for flow-control RTT samples/pacing.
 * @return Current CLOCK_MONOTONIC time in microseconds.
 */
uint64_t cwist_h2_priv_now_us(void) {
    return h2_now_ns() / 1000;
}


/**
 * @brief Idle deadline for a connection with no complete frame arriving.
 * Defaults to CWIST_HTTP2_IDLE_TIMEOUT_MS, overridable via the env var of the
 * same name (read once at first use).
 * @return Idle timeout in milliseconds.
 */
/**
 * @brief Longest stretch, in microseconds, a busy connection keeps its thread
 * before stepping aside. Past it, at the next point where no stream needs
 * the connection thread (none open, or every open one waiting for its route
 * handler or an SSE event), a session served by the HTTPS pool (TLS or h2c)
 * is re-queued behind connections waiting for a pool thread; a connection
 * served on a thread of its own yields the CPU. CWIST_HTTP2_YIELD_US overrides
 * the default; 0 disables both.
 */
#define CWIST_HTTP2_YIELD_US_DEFAULT 250
/* How long, in milliseconds, a session with open streams waits on a pool
 * thread before it looks for such connections again. Nothing else has to end
 * that wait while a route handler runs, or while SSE streams are quiet and the
 * session could not park. The wait doubles up to the maximum as long as the
 * session keeps the thread. */
#define H2_YIELD_CHECK_MS 10
#define H2_YIELD_CHECK_MAX_MS 80
/* These knobs are read once and cached. Several HTTPS pool threads may
 * read a cache at the same time, so it is atomic; every thread computes the
 * same value, so a relaxed race to fill it is harmless. */
static long h2_yield_us(void) {
    static _Atomic long yield_us = -1;
    long v = atomic_load_explicit(&yield_us, memory_order_relaxed);
    if (v < 0) {
        v = h2_env_long(getenv("CWIST_HTTP2_YIELD_US"), CWIST_HTTP2_YIELD_US_DEFAULT, 0);
        atomic_store_explicit(&yield_us, v, memory_order_relaxed);
    }
    return v;
}

int cwist_h2_priv_idle_timeout_ms(void) {
    static _Atomic int timeout_ms = 0;
    int v = atomic_load_explicit(&timeout_ms, memory_order_relaxed);
    if (v == 0) {
        v = (int)h2_env_long(getenv("CWIST_HTTP2_IDLE_TIMEOUT_MS"), CWIST_HTTP2_IDLE_TIMEOUT_MS, 1);
        atomic_store_explicit(&timeout_ms, v, memory_order_relaxed);
    }
    return v;
}

/**
 * @brief Progress deadline for a request stream waiting on client input.
 * A stream whose request body (or a header block in CONTINUATION frames)
 * makes no progress for this long is reset; the HTTP/2 counterpart of the
 * HTTP/1 body idle timeout. CWIST_HTTP2_STREAM_TIMEOUT_MS overrides the
 * default CWIST_HTTP_BODY_IDLE_TIMEOUT_MS.
 */
uint64_t cwist_h2_priv_stream_timeout_ms(void) {
    static _Atomic long timeout_ms = 0;
    long v = atomic_load_explicit(&timeout_ms, memory_order_relaxed);
    if (v == 0) {
        v = h2_env_long(getenv("CWIST_HTTP2_STREAM_TIMEOUT_MS"), CWIST_HTTP_BODY_IDLE_TIMEOUT_MS,
                        1);
        atomic_store_explicit(&timeout_ms, v, memory_order_relaxed);
    }
    return (uint64_t)v;
}

/**
 * @brief Grace window between sending GOAWAY on idle timeout and closing the
 * connection.
 * A client that raced a request onto the connection just as it went idle needs
 * time to see the GOAWAY and retry; closing the socket the instant GOAWAY
 * leaves makes strict clients (Firefox) surface a protocol error where
 * lenient ones silently retry.  Overridable via CWIST_HTTP2_GOAWAY_GRACE_MS.
 */
#define CWIST_HTTP2_GOAWAY_GRACE_MS_DEFAULT 2000
static int h2_goaway_grace_ms(void) {
    static _Atomic int grace_ms = -1;
    int v = atomic_load_explicit(&grace_ms, memory_order_relaxed);
    if (v < 0) {
        v = (int)h2_env_long(getenv("CWIST_HTTP2_GOAWAY_GRACE_MS"),
                             CWIST_HTTP2_GOAWAY_GRACE_MS_DEFAULT, 0);
        atomic_store_explicit(&grace_ms, v, memory_order_relaxed);
    }
    return v;
}

/**
 * @brief Maximum burst of RST_STREAM frames accepted per refill window.
 * Defaults to CWIST_HTTP2_DEFAULT_RST_BURST, overridable via
 * CWIST_HTTP2_MAX_RST_BURST (read once at first use).
 * @return RST burst budget.
 */
static uint32_t h2_max_rst_burst(void) {
    static _Atomic uint32_t val = 0;
    uint32_t v = atomic_load_explicit(&val, memory_order_relaxed);
    if (v == 0) {
        v = (uint32_t)h2_env_long(getenv("CWIST_HTTP2_MAX_RST_BURST"),
                                  CWIST_HTTP2_DEFAULT_RST_BURST, 1);
        atomic_store_explicit(&val, v, memory_order_relaxed);
    }
    return v;
}

/**
 * @brief RST_STREAM refill rate in credits per second.
 * Defaults to CWIST_HTTP2_DEFAULT_RST_RATE, overridable via
 * CWIST_HTTP2_MAX_RST_RATE (read once at first use).
 * @return RST refill rate per second.
 */
static uint32_t h2_max_rst_rate(void) {
    static _Atomic uint32_t val = 0;
    uint32_t v = atomic_load_explicit(&val, memory_order_relaxed);
    if (v == 0) {
        v = (uint32_t)h2_env_long(getenv("CWIST_HTTP2_MAX_RST_RATE"), CWIST_HTTP2_DEFAULT_RST_RATE,
                                  1);
        atomic_store_explicit(&val, v, memory_order_relaxed);
    }
    return v;
}

/**
 * @brief Burst of control / no-progress frames a connection may send.
 * Defaults to CWIST_HTTP2_DEFAULT_CTRL_BURST, overridable via
 * CWIST_HTTP2_MAX_CTRL_BURST (read once at first use).
 */
static uint32_t h2_max_ctrl_burst(void) {
    static _Atomic uint32_t val = 0;
    uint32_t v = atomic_load_explicit(&val, memory_order_relaxed);
    if (v == 0) {
        v = (uint32_t)h2_env_long(getenv("CWIST_HTTP2_MAX_CTRL_BURST"),
                                  CWIST_HTTP2_DEFAULT_CTRL_BURST, 1);
        atomic_store_explicit(&val, v, memory_order_relaxed);
    }
    return v;
}

/**
 * @brief Refill rate, per second, of the control-frame budget.
 * Defaults to CWIST_HTTP2_DEFAULT_CTRL_RATE, overridable via
 * CWIST_HTTP2_MAX_CTRL_RATE (read once at first use).
 */
static uint32_t h2_max_ctrl_rate(void) {
    static _Atomic uint32_t val = 0;
    uint32_t v = atomic_load_explicit(&val, memory_order_relaxed);
    if (v == 0) {
        v = (uint32_t)h2_env_long(getenv("CWIST_HTTP2_MAX_CTRL_RATE"),
                                  CWIST_HTTP2_DEFAULT_CTRL_RATE, 1);
        atomic_store_explicit(&val, v, memory_order_relaxed);
    }
    return v;
}

/**
 * @brief Request-body bytes one connection may hold buffered at once.
 * Without a budget 100 streams could hold CWIST_HTTP_MAX_BODY_SIZE each
 * (#1575). h2_upload_credit() returns stream credit only for bytes that fit,
 * so a body waits for its turn (#1629). DATA that still pushes the
 * connection past the budget resets its stream with REFUSED_STREAM. Defaults
 * to the HTTP/3 per-connection budget; CWIST_HTTP2_CONN_BODY_BUDGET
 * overrides it (bytes, read once).
 */
#define CWIST_HTTP2_CONN_BODY_BUDGET_DEFAULT ((long)32 * 1024 * 1024)
size_t cwist_h2_priv_conn_body_budget(void) {
    static _Atomic long budget = 0;
    long v = atomic_load_explicit(&budget, memory_order_relaxed);
    if (v == 0) {
        v = h2_env_long(getenv("CWIST_HTTP2_CONN_BODY_BUDGET"),
                        CWIST_HTTP2_CONN_BODY_BUDGET_DEFAULT, 1);
        atomic_store_explicit(&budget, v, memory_order_relaxed);
    }
    return (size_t)v;
}

/**
 * @brief Route handlers one connection may have running (or waiting for a
 * handler thread) at once (#1583).
 * Handlers run on the shared handler pool, never on the connection thread.
 * Without a per-connection bound one client could occupy the whole pool with
 * the up to CWIST_HTTP2_MAX_CONCURRENT_STREAMS streams it may open; further
 * completed requests of the connection wait on it, in order, until one of
 * its handlers returns. CWIST_HTTP2_CONN_HANDLERS overrides the default.
 */
#define CWIST_HTTP2_CONN_HANDLERS_DEFAULT 16
uint32_t cwist_h2_priv_conn_handlers(void) {
    static _Atomic uint32_t val = 0;
    uint32_t v = atomic_load_explicit(&val, memory_order_relaxed);
    if (v == 0) {
        long n =
            h2_env_long(getenv("CWIST_HTTP2_CONN_HANDLERS"), CWIST_HTTP2_CONN_HANDLERS_DEFAULT, 1);
        if (n > CWIST_HTTP2_MAX_CONCURRENT_STREAMS) n = CWIST_HTTP2_MAX_CONCURRENT_STREAMS;
        v = (uint32_t)n;
        atomic_store_explicit(&val, v, memory_order_relaxed);
    }
    return v;
}

/**
 * @brief Upper bound for the HTTP/2 handler pool of a process (#1583).
 * The pool starts a thread when queued handler calls outnumber idle threads,
 * up to this many; CWIST_HTTP2_HANDLER_THREADS overrides the default.
 */
#define CWIST_HTTP2_HANDLER_THREADS_DEFAULT 256
#define CWIST_HTTP2_HANDLER_THREADS_CAP 2048
size_t cwist_h2_priv_handler_threads_max(void) {
    static _Atomic long val = 0;
    long v = atomic_load_explicit(&val, memory_order_relaxed);
    if (v == 0) {
        v = h2_env_long(getenv("CWIST_HTTP2_HANDLER_THREADS"), CWIST_HTTP2_HANDLER_THREADS_DEFAULT,
                        1);
        if (v > CWIST_HTTP2_HANDLER_THREADS_CAP) v = CWIST_HTTP2_HANDLER_THREADS_CAP;
        atomic_store_explicit(&val, v, memory_order_relaxed);
    }
    return (size_t)v;
}

/**
 * @brief Initialize a connection state struct to RFC defaults.
 * Zeros the struct, seeds peer defaults (frame size, initial window), sets up
 * flow control, DoS-mitigation budgets, and the out_mu/fc_mu mutexes (fc_cond
 * is torn down again if its init fails).  No resources are freed here; pair
 * with h2_conn_destroy().
 * @param hc Connection state to initialize.
 * @param conn Owning HTTPS connection; may be NULL for test scaffolding.
 */
static void h2_conn_init(h2_conn *hc, cwist_https_connection *conn) {
    memset(hc, 0, sizeof(*hc));
    hc->conn = conn;
    atomic_init(&hc->peer_max_frame_size, CWIST_HTTP2_MAX_FRAME_SIZE);
    hc->peer_initial_window_size = 65535;
    atomic_init(&hc->peer_max_header_list_size, UINT64_MAX);
    hc->peer_enable_push = true;
    {
        /* Off unless the application handles :protocol itself: cwist_app_ws()
         * routes do not work over HTTP/2, and a browser that sees the setting
         * may open wss:// there instead of over HTTP/1.1. */
        const char *ext_connect_env = getenv("CWIST_HTTP2_ENABLE_CONNECT_PROTOCOL");
        hc->enable_connect_protocol = ext_connect_env && strcmp(ext_connect_env, "1") == 0;
    }
    hc->peer_enable_connect_protocol = false;
    hc->next_server_stream_id = 2;
    /* Start at the RFC-default 65535 on the send side; the startup code
     * bumps our receive credit to 16 MiB on the wire and mirrors that into
     * fc.receive_window. */
    cwist_http2_flow_control_init(&hc->fc, 0, CWIST_HTTP2_MAX_RECEIVE_WINDOW);
    hc->fc.send_window = 65535;
    hc->peak_send_window = 65535;
    hc->cont_end_stream = false;
    atomic_store_explicit(&hc->last_activity, cwist_h2_priv_now_ms(), memory_order_relaxed);
    hc->rst_budget = h2_max_rst_burst();
    hc->rst_last_refill_ms = hc->last_activity;
    hc->ping_budget = CWIST_HTTP2_DEFAULT_PING_BURST;
    hc->ping_last_refill_ms = hc->last_activity;
    hc->rtt_pings = H2_RTT_PING_BURST;
    hc->rtt_refill_ms = hc->last_activity;
    hc->ctrl_budget = h2_max_ctrl_burst();
    hc->ctrl_last_refill_ms = hc->last_activity;
    hc->out_rst_budget = h2_max_rst_burst();
    hc->out_rst_last_refill_ms = hc->last_activity;
    hc->cont_frame_count = 0;
    /* The extension carries application bodies and must not be enabled over
     * h2c: its ordering metadata is not an integrity mechanism.  HTTPS/TLS
     * supplies authenticated transport protection against on-path mutation. */
    hc->sequenced_data = conn && conn->ssl && conn->http2_sequenced_data;
    hc->hpack_capacity = CWIST_HTTP2_HEADER_TABLE_SIZE;
    hc->out_mu_init = (pthread_mutex_init(&hc->out_mu, NULL) == 0);
    hc->ssl_mu_init = (pthread_mutex_init(&hc->ssl_mu, NULL) == 0);
    hc->fc_mu_init = (pthread_mutex_init(&hc->fc_mu, NULL) == 0);
    if (hc->fc_mu_init && cwist_cond_init_clock(&hc->fc_cond) != 0) {
        pthread_mutex_destroy(&hc->fc_mu);
        hc->fc_mu_init = false;
    }
}

/**
 * @brief Wake handler threads parked waiting for send-window credit.
 * Call after any update that may have restored credit (WINDOW_UPDATE applied,
 * SETTINGS initial-window delta, stream abort/detach).
 * @param hc Connection whose fc_cond is broadcast.
 */
void cwist_h2_priv_fc_credit_signal(h2_conn *hc) {
    if (!hc->fc_mu_init) return;
    pthread_mutex_lock(&hc->fc_mu);
    pthread_cond_broadcast(&hc->fc_cond);
    pthread_mutex_unlock(&hc->fc_mu);
}

/**
 * @brief Detach a stream from send-credit waiters and block until none
 * remain.
 * Marks the stream detached (parked threads then exit instead of touching
 * it) and waits until all fc_waiters have left, so the stream can be freed
 * without a parked handler thread waking up on a dangling pointer.  Must be
 * called before the stream is freed.
 * @param hc Connection owning fc_mu/fc_cond.
 * @param s Stream to quiesce.
 */
static void h2_stream_drain_waiters(h2_conn *hc, h2_stream *s) {
    if (!hc->fc_mu_init) return;
    pthread_mutex_lock(&hc->fc_mu);
    s->fc_detached = true;
    pthread_cond_broadcast(&hc->fc_cond);
    while (s->fc_waiters > 0) pthread_cond_wait(&hc->fc_cond, &hc->fc_mu);
    pthread_mutex_unlock(&hc->fc_mu);
}

/**
 * @brief Tear down a connection state struct and everything it owns.
 * Drains send-credit waiters and fires on_close hooks per stream before
 * freeing requests, sequenced-body assemblers, the HPACK dynamic table, the
 * deferred-frame list, buffers, mutexes, and the async completion queue
 * (pending completions are discarded).  Safe only when no handler threads
 * can still be using the streams.
 * @param hc Connection state to destroy; not freed itself.
 */
static void h2_stream_cleanup_sse(h2_stream *s) {
    if (s->sse_handle) {
        atomic_store_explicit(&s->sse_handle->dead, 1, memory_order_release);
        cwist_h2_priv_sse_handle_release(s->sse_handle);
        s->sse_handle = NULL;
    }
    cwist_free(s->sse_buf);
    s->sse_buf = NULL;
    s->sse_buf_len = 0;
    s->sse_buf_cap = 0;
    s->sse_buf_sent = 0;
    s->sse_eof = false;
}

static void h2_conn_destroy(h2_conn *hc) {
    /* First: drop queued completions and handler jobs, and wait for the
     * handlers still running. They may use hc->conn through their request,
     * and the caller closes it once this returns. */
    if (hc->async_q) cwist_h2_priv_async_queue_close(hc->async_q);
    h2_stream *s = hc->streams;
    while (s) {
        h2_stream *next = s->next;
        /* Drain before on_close: a handler thread parked in a send holds its
         * session write mutex, which on_close needs to detach. */
        h2_stream_drain_waiters(hc, s);
        h2_stream_cleanup_sse(s);
        if (s->hook_ctx && hc->hooks && hc->hooks->on_close)
            hc->hooks->on_close(hc->hook_ctx, s->hook_ctx);
        if (s->async_response)
            cwist_h2_priv_async_node_discard(s->async_response);
        else if (s->response)
            cwist_http_response_destroy(s->response);
        if (s->req) cwist_http_request_destroy(s->req);
        cwist_seq_assembler_destroy(s->body_assembler);
        cwist_free(s);
        s = next;
    }
    hc->streams = NULL;
    memset(hc->stream_buckets, 0, sizeof(hc->stream_buckets));
    if (hc->hooks && hc->hooks->on_conn_close) hc->hooks->on_conn_close(hc->hook_ctx);
    cwist_free(hc->cont_buf);
    cwist_free(hc->rx_payload);
    cwist_free(hc->out_buf);
    while (hc->stream_pool) {
        h2_stream *s = hc->stream_pool;
        hc->stream_pool = s->next;
        cwist_free(s);
    }
    hc->stream_pool_count = 0;
    for (uint32_t i = 0; i < hc->hpack_count; i++)
        cwist_free(
            hc->hpack_ring[(hc->hpack_newest + H2_HPACK_MAX_ENTRIES - i) % H2_HPACK_MAX_ENTRIES]);
    hc->hpack_count = 0;
    hc->hpack_size = 0;
    if (hc->out_mu_init) pthread_mutex_destroy(&hc->out_mu);
    if (hc->ssl_mu_init) pthread_mutex_destroy(&hc->ssl_mu);
    if (hc->fc_mu_init) {
        pthread_cond_destroy(&hc->fc_cond);
        pthread_mutex_destroy(&hc->fc_mu);
    }
    if (hc->async_q) {
        /* Closed above: completions arriving later hit queue->closed and
         * discard themselves. The handle-held references keep the queue
         * alive until the last worker releases. */
        cwist_h2_async_queue_release(hc->async_q);
        hc->async_q = NULL;
    }
}

/**
 * @brief Consume one inbound RST_STREAM credit (CVE-2023-44487 mitigation).
 * Refills the budget from h2_max_rst_rate() based on elapsed time, capped at
 * h2_max_rst_burst().
 * @param hc Connection whose budget is spent.
 * @retval true Credit available and consumed.
 * @retval false Budget depleted; caller must answer with GOAWAY.
 */
static bool h2_conn_consume_rst_budget(h2_conn *hc) {
    uint64_t now = cwist_h2_priv_now_ms();
    uint64_t elapsed = (now > hc->rst_last_refill_ms) ? (now - hc->rst_last_refill_ms) : 0;
    if (elapsed >= 1000) {
        hc->rst_budget = h2_max_rst_burst();
        hc->rst_last_refill_ms = now;
    } else if (elapsed > 0) {
        uint32_t add = (uint32_t)((elapsed * h2_max_rst_rate()) / 1000);
        if (add > 0) {
            hc->rst_budget += add;
            if (hc->rst_budget > h2_max_rst_burst()) {
                hc->rst_budget = h2_max_rst_burst();
            }
            hc->rst_last_refill_ms = now;
        }
    }

    if (hc->rst_budget == 0) {
        return false;
    }
    hc->rst_budget--;
    return true;
}

/**
 * @brief Consume one outbound RST_STREAM credit (issue #97: "Made You
 * Reset").
 * @param hc Connection whose outbound budget is spent.
 * @retval false Budget depleted — caller must send GOAWAY.
 * @retval true Credit available and consumed.
 */
bool cwist_h2_priv_conn_consume_out_rst_budget(h2_conn *hc) {
    uint64_t now = cwist_h2_priv_now_ms();
    uint64_t elapsed = (now > hc->out_rst_last_refill_ms) ? (now - hc->out_rst_last_refill_ms) : 0;
    if (elapsed >= 1000) {
        hc->out_rst_budget = h2_max_rst_burst();
        hc->out_rst_last_refill_ms = now;
    } else if (elapsed > 0) {
        uint32_t add = (uint32_t)((elapsed * h2_max_rst_rate()) / 1000);
        if (add > 0) {
            hc->out_rst_budget += add;
            if (hc->out_rst_budget > h2_max_rst_burst()) hc->out_rst_budget = h2_max_rst_burst();
            hc->out_rst_last_refill_ms = now;
        }
    }
    if (hc->out_rst_budget == 0) return false;
    hc->out_rst_budget--;
    return true;
}

/**
 * @brief Consume one inbound PING credit (ping-flood mitigation).
 * Refills CWIST_HTTP2_DEFAULT_PING_BURST at CWIST_HTTP2_DEFAULT_PING_RATE
 * credits per second based on elapsed time.
 * @param hc Connection whose ping budget is spent.
 * @retval true Credit available and consumed.
 * @retval false Budget depleted; caller should throttle/close.
 */
static bool h2_conn_consume_ping_budget(h2_conn *hc) {
    uint64_t now = cwist_h2_priv_now_ms();
    uint64_t elapsed = (now > hc->ping_last_refill_ms) ? (now - hc->ping_last_refill_ms) : 0;
    if (elapsed >= 1000) {
        hc->ping_budget = CWIST_HTTP2_DEFAULT_PING_BURST;
        hc->ping_last_refill_ms = now;
    } else if (elapsed > 0) {
        uint32_t add = (uint32_t)((elapsed * CWIST_HTTP2_DEFAULT_PING_RATE) / 1000);
        if (add > 0) {
            hc->ping_budget += add;
            if (hc->ping_budget > CWIST_HTTP2_DEFAULT_PING_BURST) {
                hc->ping_budget = CWIST_HTTP2_DEFAULT_PING_BURST;
            }
            hc->ping_last_refill_ms = now;
        }
    }

    if (hc->ping_budget == 0) {
        return false;
    }
    hc->ping_budget--;
    return true;
}

/**
 * @brief Consume one control / no-progress frame credit (#1536).
 * Refills at h2_max_ctrl_rate() per second, capped at h2_max_ctrl_burst().
 * @param hc Connection whose budget is spent.
 * @retval true Credit available and consumed.
 * @retval false Budget depleted; the caller answers GOAWAY(ENHANCE_YOUR_CALM).
 */
static bool h2_conn_consume_ctrl_budget(h2_conn *hc) {
    uint32_t burst = h2_max_ctrl_burst();
    uint64_t now = cwist_h2_priv_now_ms();
    uint64_t elapsed = (now > hc->ctrl_last_refill_ms) ? (now - hc->ctrl_last_refill_ms) : 0;
    uint64_t add = 0;
    if (elapsed >= 1000) {
        add = burst;
        hc->ctrl_last_refill_ms = now;
    } else if (elapsed > 0) {
        add = (elapsed * h2_max_ctrl_rate()) / 1000;
        if (add > 0) hc->ctrl_last_refill_ms = now;
    }
    uint64_t budget = (uint64_t)hc->ctrl_budget + add;
    hc->ctrl_budget = budget > burst ? burst : (uint32_t)budget;
    if (hc->ctrl_budget == 0) return false;
    hc->ctrl_budget--;
    return true;
}

/**
 * @brief Consume one credit for a received WINDOW_UPDATE (#1627).
 * Credit earned by the DATA we sent is spent first. It has no cap: a client
 * may return a whole window at once, and the total stays proportional to the
 * bytes it was sent. Past that, WINDOW_UPDATE draws on the control-frame
 * budget like any other control frame.
 * @param hc Connection whose budget is spent.
 * @retval true Credit available and consumed.
 * @retval false Budget depleted; the caller answers GOAWAY(ENHANCE_YOUR_CALM).
 */
static bool h2_conn_consume_window_update_budget(h2_conn *hc) {
    if (atomic_load_explicit(&hc->wu_credit_earned, memory_order_relaxed) > hc->wu_credit_spent) {
        hc->wu_credit_spent++;
        return true;
    }
    return h2_conn_consume_ctrl_budget(hc);
}

/**
 * @brief Look up a live stream by ID.
 * @param hc Connection to search.
 * @param stream_id Stream identifier to find.
 * @return Matching stream, or NULL when no such stream is open.
 */
h2_stream *cwist_h2_priv_stream_find(h2_conn *hc, uint32_t stream_id) {
    h2_stream *s = hc->stream_buckets[h2_stream_bucket_index(stream_id)];
    while (s) {
        if (s->stream_id == stream_id) return s;
        s = s->hash_next;
    }
    return NULL;
}

/**
 * @brief Allocate and register a new stream on the connection.
 * Receive credit is seeded to the INITIAL_WINDOW_SIZE we advertise;
 * send credit starts at the peer's initial window.  Pushes the stream onto
 * the connection's list and bumps active_streams.
 * @param hc Connection to attach the stream to.
 * @param stream_id Identifier for the new stream.
 * @return New stream, or NULL on allocation failure (active_streams
 *         unchanged).
 */
h2_stream *cwist_h2_priv_stream_create(h2_conn *hc, uint32_t stream_id) {
    h2_stream *s = hc->stream_pool;
    if (s) {
        hc->stream_pool = s->next;
        hc->stream_pool_count--;
    } else {
        s = (h2_stream *)cwist_alloc(sizeof(*s));
    }
    if (!s) return NULL;
    memset(s, 0, sizeof(*s));
    s->stream_id = stream_id;
    s->hc = hc;
    /* Receive credit matches the INITIAL_WINDOW_SIZE we advertise in
     * SETTINGS; send credit starts at the peer's initial window. */
    cwist_http2_stream_flow_control_init(&s->fc, stream_id, CWIST_HTTP2_MAX_RECEIVE_WINDOW,
                                         CWIST_HTTP2_MAX_RECEIVE_WINDOW);
    s->fc.receive_window = CWIST_HTTP2_INITIAL_STREAM_CREDIT;
    s->fc.send_window = hc->peer_initial_window_size;
    s->next = hc->streams;
    hc->streams = s;
    size_t b = h2_stream_bucket_index(stream_id);
    s->hash_next = hc->stream_buckets[b];
    hc->stream_buckets[b] = s;
    if (stream_id & 1u)
        hc->active_client_streams++;
    else
        hc->active_server_streams++;
    return s;
}

static void h2_stream_response_discard(h2_stream *s) {
    if (s->async_response)
        cwist_h2_priv_async_node_discard(s->async_response);
    else if (s->response)
        cwist_http_response_destroy(s->response);
    s->response = NULL;
    s->async_response = NULL;
}

/**
 * @brief Remove and free a stream from the connection's table.
 * Drains send-credit waiters first, fires the on_close hook when the stream
 * was hook-taken, then destroys any pending response, the request, and the
 * body assembler. No-op when the ID is not present.
 * @param hc Connection owning the stream table.
 * @param stream_id Identifier of the stream to retire.
 */
/* Drop the handler job of @p stream_id if it is still in the connection's
 * backlog: the stream is gone, so its handler need not run. A job already
 * running finishes; its response is discarded by h2_async_drain. */
static void h2_job_cancel(cwist_h2_async_queue *q, uint32_t stream_id) {
    h2_job *found = NULL;
    pthread_mutex_lock(&q->mu);
    h2_job *prev = NULL;
    for (h2_job *j = q->backlog; j; prev = j, j = j->next) {
        if (j->stream_id != stream_id) continue;
        if (prev)
            prev->next = j->next;
        else
            q->backlog = j->next;
        if (q->backlog_tail == j) q->backlog_tail = prev;
        found = j;
        break;
    }
    pthread_mutex_unlock(&q->mu);
    if (found) cwist_h2_priv_job_discard(found);
}

void cwist_h2_priv_stream_remove(h2_conn *hc, uint32_t stream_id) {
    size_t b = h2_stream_bucket_index(stream_id);
    h2_stream **bp = &hc->stream_buckets[b];
    h2_stream *s = NULL;
    while (*bp) {
        if ((*bp)->stream_id == stream_id) {
            s = *bp;
            *bp = s->hash_next;
            s->hash_next = NULL;
            break;
        }
        bp = &(*bp)->hash_next;
    }
    if (!s) return;

    h2_stream **pp = &hc->streams;
    while (*pp) {
        if (*pp == s) {
            *pp = s->next;
            break;
        }
        pp = &(*pp)->next;
    }

    if (s->dispatched && hc->async_q) h2_job_cancel(hc->async_q, stream_id);
    if (stream_id & 1u) {
        if (hc->active_client_streams > 0) hc->active_client_streams--;
    } else {
        if (hc->active_server_streams > 0) hc->active_server_streams--;
    }
    hc->body_buffered -= s->body_charged;
    s->body_charged = 0;
    h2_stream_drain_waiters(hc, s);
    h2_stream_cleanup_sse(s);
    if (s->hook_ctx && hc->hooks && hc->hooks->on_close)
        hc->hooks->on_close(hc->hook_ctx, s->hook_ctx);
    h2_stream_response_discard(s);
    if (s->req) cwist_http_request_destroy(s->req);
    cwist_seq_assembler_destroy(s->body_assembler);
    if (hc->stream_pool_count < 16) {
        s->next = hc->stream_pool;
        hc->stream_pool = s;
        hc->stream_pool_count++;
    } else {
        cwist_free(s);
    }
}

/* Whether a frame counts as progress for the connection idle timer. Frames
 * that only keep the connection alive must not: a peer sending one PING a
 * minute could otherwise hold a pool thread forever (#1527). WINDOW_UPDATE
 * counts while a stream is open, since it is how a client paces a download
 * (and the control-frame budget bounds its rate). */
static bool h2_frame_is_progress(const h2_conn *hc, uint8_t type, uint8_t flags, uint32_t len) {
    switch (type) {
        case CWIST_HTTP2_FRAME_HEADERS:
        case CWIST_HTTP2_FRAME_CONTINUATION:
        case CWIST_HTTP2_FRAME_RST_STREAM:
        case CWIST_HTTP2_FRAME_GOAWAY: return true;
        case CWIST_HTTP2_FRAME_DATA: return len > 0 || (flags & CWIST_HTTP2_FLAG_END_STREAM);
        case CWIST_HTTP2_FRAME_WINDOW_UPDATE: return hc->streams != NULL;
        default: return false;
    }
}

/* Earliest per-stream progress deadline (0 when none). */
static uint64_t h2_next_stream_deadline(const h2_conn *hc) {
    uint64_t next = hc->expecting_continuation ? hc->cont_deadline_ms : 0;
    for (const h2_stream *s = hc->streams; s; s = s->next) {
        if (!cwist_h2_priv_stream_awaits_input(s)) continue;
        if (!next || s->input_deadline_ms < next) next = s->input_deadline_ms;
    }
    return next;
}

/* Reset request streams whose body made no progress within
 * h2_stream_timeout_ms (RST_STREAM CANCEL). Returns -1 on a write error. */
static int h2_expire_stalled_streams(h2_conn *hc, uint64_t now) {
    h2_stream *s = hc->streams;
    while (s) {
        h2_stream *next = s->next;
        if (cwist_h2_priv_stream_awaits_input(s) && now >= s->input_deadline_ms) {
            uint32_t id = s->stream_id;
            CWIST_LOG_WARN("[h2] stream %u made no request progress in %llu ms; resetting", id,
                           (unsigned long long)cwist_h2_priv_stream_timeout_ms());
            int rc = cwist_h2_priv_write_rst_raw(hc, id, H2_ERR_CANCEL);
            cwist_h2_priv_stream_remove(hc, id);
            if (rc != 0) return -1;
        }
        s = next;
    }
    return 0;
}

static int h2_resume_responses(h2_conn *hc) {
    h2_stream *s = hc->streams;
    while (s) {
        h2_stream *next = s->next;
        if (s->sse_handle) {
            if (s->sse_buf_sent < s->sse_buf_len || s->sse_eof) {
                uint32_t stream_id = s->stream_id;
                int rc = cwist_h2_priv_sse_flush_stream(hc, s);
                if (rc == 2) {
                    cwist_h2_priv_stream_remove(hc, stream_id);
                } else if (rc < 0) {
                    cwist_h2_priv_stream_remove(hc, stream_id);
                    return -1;
                }
            }
        } else if (s->response) {
            uint32_t stream_id = s->stream_id;
            int rc = cwist_h2_priv_send_response_hc(hc, stream_id, s->response, s->standard_data);
            if (rc == 1) {
                s = next;
                continue;
            }
            cwist_h2_priv_stream_remove(hc, stream_id);
            if (rc != 0) return -1;
        }
        s = next;
    }
    return 0;
}

/* --- Connection Dispatcher --- */

/**
 * @brief Serve one HTTP/2 connection until it closes (no stream hooks).
 * Convenience wrapper over cwist_http2_serve_connection_ex with NULL hooks.
 * @param conn HTTPS connection with a completed TLS (or h2c) handshake.
 * @param user_ctx Opaque context passed to @p handler.
 * @param handler Request handler invoked per stream.
 * @return CWIST_ERR_INT16 with err_i16 0 on orderly close, -1 on setup or
 *         preface failure.
 */
cwist_error_t cwist_http2_serve_connection(cwist_https_connection *conn, void *user_ctx,
                                           cwist_http2_request_handler_func handler) {
    return cwist_http2_serve_connection_ex(conn, user_ctx, handler, NULL);
}

/* HTTP/2 session state that survives parking (cwist_https_park): the frame
 * loop's locals that must persist between pool threads live here. */
typedef struct h2_session {
    h2_conn hc;
    bool sent_goaway;
    uint64_t goaway_close_at;
    bool goaway_lingering;
    uint64_t goaway_grace_end;
} h2_session;

/**
 * @brief proto_state_free callback: destroy a parked session struct.
 * @param p h2_session to tear down (connection state plus the struct).
 */
static void h2_session_free(void *p) {
    h2_session *st = (h2_session *)p;
    h2_conn_destroy(&st->hc);
    cwist_free(st);
}

/* During a graceful shutdown the peer first gets GOAWAY(last processed
 * stream, NO_ERROR), so it knows which requests are safe to retry instead
 * of seeing the socket simply close (#1531). One non-blocking write: a
 * parked session has nothing else queued, and teardown must not wait. */
void cwist_http2_session_stop(void *proto_state) {
    h2_conn *hc = &((h2_session *)proto_state)->hc;
    /* Before the preface our SETTINGS is not out, and nothing may precede it. */
    if (!atomic_load(&g_cwist_running) && hc->preface_done && !hc->goaway_sent && hc->conn &&
        hc->conn->fd >= 0) {
        unsigned char frame[CWIST_HTTP2_FRAME_HEADER_SIZE + 8];
        cwist_h2_priv_make_frame_header(frame, 8, CWIST_HTTP2_FRAME_GOAWAY, 0, 0);
        h2_put_u31(frame + CWIST_HTTP2_FRAME_HEADER_SIZE, hc->last_processed_stream_id);
        h2_put_u32(frame + CWIST_HTTP2_FRAME_HEADER_SIZE + 4, H2_ERR_NO_ERROR);
        if (hc->conn->ssl) {
            int err = 0;
            (void)cwist_h2_priv_write_locked(cwist_h2_priv_ssl_mu(hc), hc->conn, frame, (int)sizeof(frame), &err);
        } else {
#ifdef MSG_NOSIGNAL
            (void)send(hc->conn->fd, frame, sizeof(frame), MSG_DONTWAIT | MSG_NOSIGNAL);
#else
            (void)send(hc->conn->fd, frame, sizeof(frame), MSG_DONTWAIT);
#endif
        }
        hc->goaway_sent = true;
    }
    cwist_h2_priv_async_queue_stop(hc->async_q);
}

/**
 * @brief proto_state_free callback: the connection is torn down while no
 * thread serves the session (parked, or queued when the pool stops).
 * @param p h2_session to tear down.
 */
static void h2_session_release(void *p) {
    cwist_http2_session_stop(p);
    h2_session_free(p);
}

/* An open stream that waits only for the rest of its request and can do so
 * without a thread. The body assembler of a sequenced request cannot change
 * threads under full GC. */
static bool h2_stream_waits_parked(const h2_stream *s) {
    return cwist_h2_priv_stream_awaits_input(s) && !(s->body_assembler && cwist_full_gc_enabled());
}

/* The earlier of two deadlines, where 0 means none. */
static uint64_t h2_earlier(uint64_t a, uint64_t b) {
    return !a || (b && b < a) ? b : a;
}

/**
 * @brief Whether the session may be parked off its thread.
 * Only a session with no hook deadline (gRPC) may leave its thread, and every
 * open stream must be a live SSE stream or wait for its client. An SSE stream
 * has nothing to do between two events, also when it waits for flow-control
 * credit: the next event comes through the async queue and the credit through
 * the socket, and both resume the session. The rest of a request, of a header
 * block or of a frame comes through the socket too, and what arrived of it is
 * kept in the session.
 * @param hc Connection state to check.
 * @retval true Safe to park.
 * @retval false Live work requires the connection thread.
 */
static bool h2_can_park(h2_conn *hc) {
    if (hc->pacing_waiting) return false;
    if (hc->hooks && hc->hooks->next_deadline_ms && hc->hooks->next_deadline_ms(hc->hook_ctx))
        return false;
    for (const h2_stream *s = hc->streams; s; s = s->next) {
        if (h2_stream_waits_parked(s)) continue;
        if (!s->sse_handle || s->response || s->async_response || s->hook_ctx) return false;
    }
    return !atomic_load_explicit(&hc->async_q->has_items, memory_order_acquire);
}

/* Whether the client is in the middle of a frame, a header block or a request
 * body, so more input should follow. */
static bool h2_input_open(const h2_conn *hc) {
    if (hc->rx_deadline_ms || hc->expecting_continuation) return true;
    for (const h2_stream *s = hc->streams; s; s = s->next)
        if (cwist_h2_priv_stream_awaits_input(s)) return true;
    return false;
}

/* Whether to wait a moment on the thread instead of parking. The next bytes of
 * a request usually follow the last ones closely, and parking for each piece
 * would cost more than the wait. */
static bool h2_rx_linger(const h2_conn *hc) {
    return hc->rx_burst >= H2_RX_MIN_PROGRESS && h2_input_open(hc);
}

/**
 * @brief Descriptor that must resume the session while it is parked, besides
 *        its socket: the async queue's, when an event of an SSE stream or a
 *        handler still running (for a stream the peer reset, or feeding an
 *        SSE stream) can use the queue.
 *
 * With a descriptor the session also goes back to a thread when a graceful
 * shutdown stops the park set, and keeps its grace window there. So a session
 * in the middle of a frame or a header block has one too, before its stream is
 * open. An idle session has none: it gets GOAWAY and is closed at once.
 * @return Wake descriptor, or -1 for an idle session.
 */
static int h2_park_wake_fd(h2_conn *hc) {
    if (!hc->streams && !h2_input_open(hc) && cwist_h2_priv_jobs_quiet(hc)) return -1;
    return cwist_h2_priv_async_queue_fd(hc->async_q);
}

/**
 * @brief Whether the session may be re-queued on the HTTPS pool.
 * Like h2_can_park, but open streams may also wait for their route handler:
 * such a stream owns nothing but its struct, and the thread that resumes the
 * session waits on the async queue as this one does.
 */
static bool h2_can_yield(h2_conn *hc) {
    if (hc->hooks && hc->hooks->next_deadline_ms && hc->hooks->next_deadline_ms(hc->hook_ctx))
        return false;
    for (const h2_stream *s = hc->streams; s; s = s->next) {
        if (h2_stream_waits_parked(s)) continue;
        if (!s->dispatched || s->response || s->async_response || s->hook_ctx || s->req ||
            s->body_assembler)
            return false;
    }
    return true;
}

/**
 * @brief Hand a parkable session's allocations off this thread's full-GC
 *        pending-sweep list, so it may resume on another pool thread.
 *
 * A session that yields (h2_can_yield) or parks (h2_can_park) may have open
 * streams: one that waits for its handler owns only its struct, which is
 * disowned too, a live SSE stream also its handle and its buffer, which are
 * disowned when they are allocated, and one that waits for its client also the
 * request.
 * Otherwise such a session owns only the session struct, the batch, payload
 * and CONTINUATION buffers, the HPACK dynamic table, and the hook context
 * (the gRPC connection context is refcounted and already released from
 * other threads; disowning a pointer this thread never tracked, such as an
 * app passed as user_ctx, is a no-op). The async queue is disowned when
 * created. Whatever a later thread allocates for the session is tracked
 * there and disowned again at the next park. No-op without full GC.
 * @param st Session about to be parked.
 */
static void h2_session_disown(h2_session *st) {
    if (!cwist_full_gc_enabled()) return;
    h2_conn *hc = &st->hc;
    cwist_gc_scope_disown(hc->out_buf);
    cwist_gc_scope_disown(hc->cont_buf);
    cwist_gc_scope_disown(hc->rx_payload);
    for (uint32_t i = 0; i < hc->hpack_count; i++)
        cwist_gc_scope_disown(
            hc->hpack_ring[(hc->hpack_newest + H2_HPACK_MAX_ENTRIES - i) % H2_HPACK_MAX_ENTRIES]);
    cwist_gc_scope_disown(hc->hook_ctx);
    /* Pooled streams stay with the session too: a flush that retired them
     * would leave the pool with freed entries. */
    for (h2_stream *s = hc->stream_pool; s; s = s->next) cwist_gc_scope_disown(s);
    /* Open streams (h2_can_yield, h2_can_park) own nothing else tracked. */
    for (h2_stream *s = hc->streams; s; s = s->next) {
        cwist_gc_scope_disown(s);
        if (s->req) cwist_http_async_disown_request(s->req);
    }
    cwist_gc_scope_disown(st);
}

/**
 * @brief Wait for the client preface, then send our SETTINGS.
 * @param st New session, already stored in its connection.
 * @retval 1 The session is ready for frames.
 * @retval 0 The session left this thread, parked or re-queued; do not touch it.
 * @retval -1 The preface did not come or does not match; end the session.
 */
static int h2_session_start(h2_session *st) {
    h2_conn *hc = &st->hc;
    cwist_https_connection *conn = hc->conn;
    uint64_t check_ms = 0;
    for (;;) {
        int rc = cwist_h2_priv_verify_preface(hc);
        if (rc < 0) return -1;
        if (rc > 0) break;
        uint64_t now = cwist_h2_priv_now_ms();
        if (!atomic_load(&g_cwist_running) && !hc->preface_stopping) {
            /* GOAWAY cannot go out before our SETTINGS, but the client gets the
             * same grace window. */
            hc->preface_stopping = true;
            uint64_t grace_end = now + (uint64_t)h2_goaway_grace_ms();
            if (grace_end < hc->rx_deadline_ms) hc->rx_deadline_ms = grace_end;
        }
        if (now >= hc->rx_deadline_ms) return -1;
        uint64_t wait_until = hc->rx_deadline_ms;
        if (cwist_https_conn_idle(conn)) {
            /* As in h2_park_wake_fd(): a part of the preface keeps the grace
             * window at a shutdown, a client that sent nothing is idle. */
            int wake_fd = hc->rx_head_len > 0 ? cwist_h2_priv_async_queue_fd(hc->async_q) : -1;
            h2_session_disown(st);
            if (cwist_https_park_session(conn, wait_until - now, wake_fd)) return 0;
            if (conn->pool_handler && h2_yield_us() > 0) {
                /* Not parked (CWIST_HTTPS_PARK=0): after each wait make room
                 * for connections that wait for a pool thread. */
                if (check_ms && cwist_https_yield(conn)) return 0;
                check_ms = check_ms ? check_ms * 2 : H2_YIELD_CHECK_MS;
                if (check_ms > H2_YIELD_CHECK_MAX_MS) check_ms = H2_YIELD_CHECK_MAX_MS;
                if (wait_until > now + check_ms) wait_until = now + check_ms;
            }
        }
        if (cwist_h2_priv_wait_readable(hc, wait_until) < 0 && cwist_h2_priv_now_ms() < wait_until) return -1;
    }

    /* One SETTINGS entry per row: 2-byte identifier then 4-byte value.  The
       row grouping is the wire format, so it is laid out by hand. */
    // clang-format off
    unsigned char settings[30] = {
        0x00, 0x01, 0x00, 0x00, 0x10, 0x00, // SETTINGS_HEADER_TABLE_SIZE = 4096 (CWIST_HTTP2_HEADER_TABLE_SIZE; HPACK dynamic table enabled)
        0x00, 0x03, 0x00, 0x00, 0x00, 0x64, // SETTINGS_MAX_CONCURRENT_STREAMS = 100 (CWIST_HTTP2_MAX_CONCURRENT_STREAMS)
        0x00, 0x04, 0x00, 0x00, 0xff, 0xff, // SETTINGS_INITIAL_WINDOW_SIZE = 65535 (CWIST_HTTP2_INITIAL_STREAM_CREDIT)
        0x00, 0x06, 0x00, 0x01, 0x00, 0x00, // SETTINGS_MAX_HEADER_LIST_SIZE = 65536
        0x00, 0x08, 0x00, 0x00, 0x00, 0x01  // SETTINGS_ENABLE_CONNECT_PROTOCOL = 1 (RFC 8441)
    };
    // clang-format on
    size_t settings_len = hc->enable_connect_protocol ? 30 : 24;
    if (cwist_h2_priv_write_frame(hc, CWIST_HTTP2_FRAME_SETTINGS, 0, 0, settings, settings_len) != 0)
        return -1;

    /* Upgrade connection flow control window to 16 MiB */
    cwist_h2_priv_send_window_update(hc, 0, CWIST_HTTP2_MAX_RECEIVE_WINDOW - 65535);
    hc->fc.receive_window = CWIST_HTTP2_MAX_RECEIVE_WINDOW;

    /* Kick off RTT sampling for the adaptive flow control; the ACK arrives
     * in the main loop below.  Failure is non-fatal: pacing simply stays
     * uncalibrated. */
    cwist_h2_priv_send_ping(hc);
    return 1;
}

/**
 * @brief How long a connection past its GOAWAY grace window keeps serving
 *        the streams it still has.
 * Every stream left in the table is one the GOAWAY announced (later ones are
 * refused), so each is owed a response. Lingering ends when the peer makes
 * no progress for the stream timeout (a download the client never credits,
 * a deferred response nobody completes) and, during process shutdown, at
 * the drain timeout counted from the end of the grace window, after which
 * the app is torn down anyway.
 * @param hc Connection that sent GOAWAY.
 * @param grace_end Monotonic ms at which the grace window ended.
 * @return Monotonic ms of the next close check, or 0 to close now.
 */
static uint64_t h2_goaway_linger_until(h2_conn *hc, uint64_t grace_end) {
    if (!hc->streams) return 0;
    uint64_t now = cwist_h2_priv_now_ms();
    uint64_t until =
        atomic_load_explicit(&hc->last_activity, memory_order_relaxed) + cwist_h2_priv_stream_timeout_ms();
    /* A frame that is still arriving is progress too, until its deadline. */
    if (hc->rx_deadline_ms > until) until = hc->rx_deadline_ms;
    if (!atomic_load(&g_cwist_running)) {
        uint64_t drain_ms =
            g_cwist_drain_timeout_sec > 0 ? (uint64_t)g_cwist_drain_timeout_sec * 1000 : 0;
        uint64_t drain_end = grace_end + drain_ms;
        if (drain_end < until) until = drain_end;
    }
    return until > now ? until : 0;
}

/**
 * @brief Serve one HTTP/2 connection until it closes.
 * Verifies the preface, sends our SETTINGS, then runs the frame dispatcher:
 * HEADERS/CONTINUATION, DATA, SETTINGS, PING, WINDOW_UPDATE, RST_STREAM, and
 * GOAWAY, with per-connection DoS budgets and flow control. Route handlers
 * run on the handler pool (h2_dispatch), never on this thread. A session may
 * be parked off its thread (cwist_https_park) and resumed via
 * conn->proto_state; on exit the session is torn down and proto_state
 * cleared.
 * @param conn HTTPS connection with a completed TLS (or h2c) handshake.
 * @param user_ctx Opaque context passed to @p handler and the hooks.
 * @param handler Request handler invoked per stream, on a handler pool
 *        thread.
 * @param hooks Optional stream-lifetime hooks (may be NULL).
 * @return CWIST_ERR_INT16 with err_i16 0 on orderly close, -1 on argument,
 *         allocation, or preface failure.
 */
/* Assemble any sequenced DATA chunks into s->req->body and verify
 * Content-Length before dispatching @p s to its route handler.
 * Returns 0 on success, 1 when the stream was reset and removed, or -1 on a
 * fatal connection error. */
static int h2_finalize_request_body(h2_conn *hc, h2_stream *s) {
    uint32_t stream_id = s->stream_id;
    /* No assembler means no sequenced chunks ever arrived; an empty body is complete. */
    bool sequence_complete = !hc->sequenced_data || !s->body_assembler;
    if (hc->sequenced_data && s->body_assembler) {
        const uint8_t *assembled = NULL;
        size_t assembled_len = 0;
        if (cwist_seq_assembler_get_data(s->body_assembler, &assembled, &assembled_len)) {
            if (s->req->body->size + assembled_len <= CWIST_HTTP_MAX_BODY_SIZE) {
                s->recv_xor ^= cwist_h2_priv_xor_bytes(assembled, assembled_len);
                cwist_error_t app_err = cwist_sstring_append_len(
                    s->req->body, (const char *)assembled, assembled_len);
                if (!cwist_error_is_ok(&app_err)) {
                    cwist_error_dispose(&app_err);
                    int rc = cwist_h2_priv_send_rst_stream(hc, stream_id, H2_ERR_INTERNAL_ERROR);
                    if (rc == 0 && cwist_h2_priv_auto_window_update(hc, NULL) != 0) rc = -1;
                    cwist_h2_priv_stream_remove(hc, stream_id);
                    return rc == 0 ? 1 : -1;
                }
                cwist_error_dispose(&app_err);
                sequence_complete = true;
            }
        }
    }
    if (!sequence_complete) {
        /* TASFA-style ARQ boundary: the assembler retains the exact missing
         * sequence numbers as recovery targets; HTTP/2 represents "retry this
         * unprocessed request" with REFUSED_STREAM. Never call the handler
         * with a partial sequenced body. */
        int rc = cwist_h2_priv_send_rst_stream(hc, stream_id, H2_ERR_REFUSED_STREAM);
        if (rc == 0 && cwist_h2_priv_auto_window_update(hc, NULL) != 0) rc = -1;
        cwist_h2_priv_stream_remove(hc, stream_id);
        return rc == 0 ? 1 : -1;
    }
    if (hc->sequenced_data) s->received_content = s->req->body->size;
    if (!hc->sequenced_data && s->req->body->size != s->received_content) {
        int rc = cwist_h2_priv_send_rst_stream(hc, stream_id, H2_ERR_INTERNAL_ERROR);
        if (rc == 0 && cwist_h2_priv_auto_window_update(hc, NULL) != 0) rc = -1;
        cwist_h2_priv_stream_remove(hc, stream_id);
        return rc == 0 ? 1 : -1;
    }
    if (!cwist_h2_priv_content_length_matches(s)) {
        return cwist_h2_priv_reject_content_length(hc, s) < 0 ? -1 : 1;
    }
    return 0;
}

cwist_error_t cwist_http2_serve_connection_ex(cwist_https_connection *conn, void *user_ctx,
                                              cwist_http2_request_handler_func handler,
                                              const cwist_http2_stream_hooks *hooks) {
    cwist_error_t result;

    if (!conn || !handler) {
        result = make_error(CWIST_ERR_INT16);
        result.error.err_i16 = -1;
        return result;
    }

    /* The HTTPS pool hands over blocking sockets. The reads and writes here
     * wait in poll() with the idle deadline, so make the socket non-blocking:
     * otherwise SSL_read blocks inside a record a peer never completes and
     * pins the pool thread with no deadline at all. A cleartext connection
     * the pool serves (h2c) must not block a pool thread either. */
    if (conn->ssl || conn->pool_handler) {
        int fl = fcntl(conn->fd, F_GETFL, 0);
        if (fl >= 0 && !(fl & O_NONBLOCK)) fcntl(conn->fd, F_SETFL, fl | O_NONBLOCK);
    }

    /* A connection resumed from the HTTPS park set carries its session in
     * conn->proto_state; a fresh one sets the session up here. */
    h2_session *st = (h2_session *)conn->proto_state;
    bool resumed = st != NULL;
    /* Start of this thread's turn on the connection (see h2_yield_us). */
    uint64_t turn_start_us = cwist_h2_priv_now_us();
    uint64_t yield_check_ms = H2_YIELD_CHECK_MS;
    if (!st) {
        st = (h2_session *)cwist_alloc(sizeof(*st));
        if (!st) {
            result = make_error(CWIST_ERR_INT16);
            result.error.err_i16 = -1;
            return result;
        }
        memset(st, 0, sizeof(*st));
    }
    h2_conn *hc = &st->hc;
    if (!resumed) {
        h2_conn_init(hc, conn);
        hc->hooks = hooks;
        hc->hook_ctx = (hooks && hooks->on_conn_open) ? hooks->on_conn_open(user_ctx) : user_ctx;
        /* Every response comes back from its handler through this queue. */
        hc->async_q = cwist_h2_priv_async_queue_create();

        if (!hc->async_q) {
            h2_conn_destroy(hc);
            cwist_free(st);
            result = make_error(CWIST_ERR_INT16);
            result.error.err_i16 = -1;
            return result;
        }
        /* Set before the preface is there: the session can park to wait for
         * it. The whole preface has one deadline. */
        hc->rx_deadline_ms = cwist_h2_priv_now_ms() + (uint64_t)cwist_h2_priv_idle_timeout_ms();
        conn->proto_state = st;
        conn->proto_state_free = h2_session_release;
    }
    if (!hc->preface_done) {
        int start_rc = h2_session_start(st);
        if (start_rc <= 0) {
            if (start_rc < 0) {
                conn->proto_state = NULL;
                conn->proto_state_free = NULL;
                h2_session_free(st);
            }
            /* Parked or re-queued (0): another pool thread may own the session
             * now. */
            result = make_error(CWIST_ERR_INT16);
            result.error.err_i16 = (int16_t)start_rc;
            return result;
        }
    }

    bool connected = true;
    bool sent_goaway = st->sent_goaway;
    uint64_t goaway_close_at = st->goaway_close_at; /* monotonic ms; set once GOAWAY is out */
    /* Past the grace window, still finishing announced streams. */
    bool goaway_lingering = st->goaway_lingering;
    uint64_t goaway_grace_end = st->goaway_grace_end;
    bool park_expired = resumed && conn->park_expired;
    conn->park_expired = false;
    /* The session came back because of input or an event, or it handed its
     * thread on before. */
    uint64_t resume_grace_end = resumed && !park_expired ? cwist_h2_priv_now_ms() + H2_RESUME_GRACE_MS : 0;
    if (park_expired && !sent_goaway && !hc->rx_deadline_ms &&
        cwist_h2_priv_now_ms() - hc->last_activity >= (uint64_t)cwist_h2_priv_idle_timeout_ms()) {
        /* Parked past the idle timeout: announce the shutdown and keep the
         * grace window, as the in-thread idle expiry below does. After the
         * GOAWAY the park ends at goaway_close_at, which the loop handles, as
         * it does the deadline of a frame or of a stalled request. */
        if (cwist_h2_priv_send_goaway(hc, hc->last_processed_stream_id, H2_ERR_NO_ERROR) != 0) {
            connected = false;
        } else {
            sent_goaway = true;
            goaway_close_at = cwist_h2_priv_now_ms() + (uint64_t)h2_goaway_grace_ms();
        }
    }
    while (connected) {
        /* Process shutdown: announce GOAWAY and keep serving in-flight
         * streams for the grace window instead of dropping them mid-flight. */
        if (!sent_goaway && !atomic_load(&g_cwist_running)) {
            if (cwist_h2_priv_send_goaway(hc, hc->last_processed_stream_id, H2_ERR_NO_ERROR) != 0) {
                connected = false;
                break;
            }
            sent_goaway = true;
            goaway_close_at = cwist_h2_priv_now_ms() + (uint64_t)h2_goaway_grace_ms();
        }
        /* The post-GOAWAY grace window elapsed. Streams the GOAWAY announced
         * as processed are still owed their responses (RFC 9113 section
         * 6.8), so the connection lingers while any is in flight, then
         * closes as soon as the last one is done (#1588). */
        if (sent_goaway && goaway_close_at && cwist_h2_priv_now_ms() >= goaway_close_at) {
            if (!goaway_lingering) goaway_grace_end = goaway_close_at;
            goaway_close_at = h2_goaway_linger_until(hc, goaway_grace_end);
            if (!goaway_close_at) {
                connected = false;
                break;
            }
            goaway_lingering = true;
        }
        if (goaway_lingering && !hc->streams) {
            connected = false;
            break;
        }
        hc->pacing_waiting = false;
        hc->send_more = false;
        /* Handler responses that landed while frames kept arriving: the
         * wait below is skipped while input is buffered. */
        if (atomic_load_explicit(&hc->async_q->has_items, memory_order_acquire) &&
            cwist_h2_priv_async_drain(hc) != 0) {
            connected = false;
            break;
        }
        if (h2_resume_responses(hc) != 0) {
            connected = false;
            break;
        }
        /* Hook-taken streams: enforce deadlines and reap finished streams. */
        if (hooks && hooks->on_poll) {
            h2_stream *ps = hc->streams;
            while (ps) {
                h2_stream *next = ps->next;
                if (ps->hook_ctx && hooks->on_poll(hc->hook_ctx, ps->hook_ctx))
                    cwist_h2_priv_stream_remove(hc, ps->stream_id);
                ps = next;
            }
        }
        /* Stream credit for uploads; before the deadline sweep, which must
         * not reset a stream that waits for budget. */
        if ((hc->upload_check || hc->upload_waiting) && !hc->expecting_continuation &&
            cwist_h2_priv_upload_credit(hc) != 0) {
            connected = false;
            break;
        }
        /* Per-stream progress deadlines (#1527): stalled request bodies are
         * reset; a header block stuck mid-CONTINUATION blocks every other
         * frame, so it costs the connection. */
        {
            uint64_t now = cwist_h2_priv_now_ms();
            if (!hc->expecting_continuation)
                hc->cont_deadline_ms = 0;
            else if (!hc->cont_deadline_ms)
                hc->cont_deadline_ms = now + cwist_h2_priv_stream_timeout_ms();
            uint64_t due = h2_next_stream_deadline(hc);
            if (hc->rx_deadline_ms) {
                /* Nothing else can arrive before the rest of this frame, so
                 * only its own deadline counts until then. */
                if (now >= hc->rx_deadline_ms && !cwist_h2_priv_input_ready(hc)) {
                    CWIST_LOG_WARN("[h2] frame not completed in time; closing the connection");
                    connected = false;
                    break;
                }
            } else if (!due || now < due) {
                hc->overdue_until_ms = 0;
            } else {
                /* Set once: a later turn must not move it. */
                if (!hc->overdue_until_ms)
                    hc->overdue_until_ms = resume_grace_end > now ? resume_grace_end : now;
                bool input_first = now < hc->overdue_until_ms && cwist_h2_priv_input_ready(hc);
                if (!input_first && h2_expire_stalled_streams(hc, now) != 0) {
                    connected = false;
                    break;
                }
                if (!input_first && hc->cont_deadline_ms && now >= hc->cont_deadline_ms) {
                    CWIST_LOG_WARN("[h2] header block not completed in %llu ms",
                                   (unsigned long long)cwist_h2_priv_stream_timeout_ms());
                    cwist_h2_priv_send_goaway(hc, hc->last_processed_stream_id, H2_ERR_PROTOCOL_ERROR);
                    connected = false;
                    break;
                }
            }
        }
        /* The peer sent GOAWAY and every stream it opened is answered:
         * close (the final flush below runs before the socket is shut). */
        if (hc->peer_goaway && !hc->streams && !hc->expecting_continuation) {
            connected = false;
            break;
        }
        unsigned char *payload CWIST_DEFER_FREE = NULL;

        /* Idle between requests, SSE events or pieces of a request: hand the
         * session to the HTTPS park set instead of holding this pool thread in
         * poll(). The grace window after GOAWAY is a wait like any other: many
         * sessions that reach the idle timeout together must not take a thread
         * each. */
        bool parkable = h2_can_park(hc);
        bool park_tried = false;
        /* Keep sampling the RTT while streams are active, so the estimate
         * tracks changing network conditions. SSE streams between events and
         * uploads that send nothing are not active: a PING would resume the
         * parked session for nothing. A send that waits for pacing starts the
         * sampling again: the rate follows the estimate, and a single slow
         * sample may be all it has. */
        if (hc->pacing_waiting || (hc->rtt_sampling && hc->streams && (!parkable || hc->rx_body)))
            cwist_h2_priv_sample_rtt(hc);
        else if (!h2_input_open(hc))
            hc->rtt_sampling = false;
        hc->rx_body = false;
        uint64_t input_deadline =
            hc->rx_deadline_ms ? hc->rx_deadline_ms : h2_next_stream_deadline(hc);
        bool linger = parkable && h2_rx_linger(hc);
        if (parkable && !linger) {
            if (cwist_h2_priv_out_flush(hc) != 0) {
                connected = false;
                break;
            }
            uint64_t now = cwist_h2_priv_now_ms();
            uint64_t park_until = input_deadline;
            if (sent_goaway)
                park_until = h2_earlier(park_until, goaway_close_at);
            else if (!hc->rx_deadline_ms)
                park_until =
                    h2_earlier(park_until, hc->last_activity + (uint64_t)cwist_h2_priv_idle_timeout_ms());
            if (now < park_until && cwist_https_conn_idle(conn)) {
                park_tried = true;
                hc->rx_burst = 0;
                st->sent_goaway = sent_goaway;
                st->goaway_close_at = goaway_close_at;
                st->goaway_lingering = goaway_lingering;
                st->goaway_grace_end = goaway_grace_end;
                h2_session_disown(st);
                if (cwist_https_park_session(conn, park_until - now, h2_park_wake_fd(hc))) {
                    /* Another pool thread may own the session now. */
                    result = make_error(CWIST_ERR_INT16);
                    result.error.err_i16 = 0;
                    return result;
                }
            }
        }
        bool input_open = h2_input_open(hc);
        if ((!park_tried || hc->streams || input_open) && !sent_goaway && h2_yield_us() > 0 &&
            cwist_h2_priv_now_us() - turn_start_us >= (uint64_t)h2_yield_us() &&
            (parkable || h2_can_yield(hc))) {
            /* Busy, but no stream needs this thread right now: past its
             * turn, step behind any connection waiting for a pool thread.
             * The next thread resumes the session where this one left. */
            if (cwist_h2_priv_out_flush(hc) != 0) {
                connected = false;
                break;
            }
            st->sent_goaway = sent_goaway;
            st->goaway_close_at = goaway_close_at;
            h2_session_disown(st);
            if (cwist_https_yield(conn)) {
                result = make_error(CWIST_ERR_INT16);
                result.error.err_i16 = 0;
                return result;
            }
            /* A connection served on a thread of its own (no pool), and
             * pinned workers put every such thread on one CPU: hand the CPU
             * to the next runnable connection instead of running out the
             * scheduler's time slice. */
            if (!conn->pool_handler) sched_yield();
            turn_start_us = cwist_h2_priv_now_us();
        }
        /* Bound the wait for the next frame with the idle deadline so an
         * idle connection cannot monopolize a pool worker forever.  A
         * hook-provided deadline (gRPC timeout) tightens the wait. */
        uint64_t retry_ms = 0;
        if (hc->pacing_waiting) {
            retry_ms = 2;
        } else if (linger && conn->pool_handler) {
            retry_ms = H2_RX_LINGER_MS;
        } else if ((hc->streams || input_open) && !sent_goaway && conn->pool_handler &&
                   h2_yield_us() > 0) {
            retry_ms = yield_check_ms;
            if (yield_check_ms < H2_YIELD_CHECK_MAX_MS) yield_check_ms *= 2;
        }
        uint64_t wait_start = cwist_h2_priv_now_ms();
        uint64_t retry_deadline = retry_ms ? wait_start + retry_ms : 0;
        uint64_t wait_deadline = sent_goaway ? goaway_close_at : 0;
        if (retry_deadline && (!wait_deadline || retry_deadline < wait_deadline))
            wait_deadline = retry_deadline;
        uint64_t hook_deadline = 0;
        if (hooks && hooks->next_deadline_ms) {
            hook_deadline = hooks->next_deadline_ms(hc->hook_ctx);
            if (hook_deadline && (!wait_deadline || hook_deadline < wait_deadline))
                wait_deadline = hook_deadline;
        }
        /* Past its deadline but still here: there is input to read first. */
        if (input_deadline && input_deadline <= wait_start) input_deadline = wait_start + 1;
        wait_deadline = h2_earlier(wait_deadline, input_deadline);
        int wait_rc = cwist_h2_priv_wait_readable(hc, wait_deadline);
        /* Input that was already there does not use up the short wait. */
        if (linger && cwist_h2_priv_now_ms() > wait_start) hc->rx_burst = 0;
        if (wait_rc > 0) {
            /* Async defer completions: send them before reading more. */
            if (cwist_h2_priv_async_drain(hc) != 0) {
                connected = false;
                break;
            }
            continue;
        }
        if (wait_rc != 0) {
            uint64_t now = cwist_h2_priv_now_ms();
            if (retry_deadline && now >= retry_deadline) continue;
            /* A frame or stream progress deadline: the loop top acts. */
            if (input_deadline && now >= input_deadline) continue;
            /* The grace window or a linger check is due: the loop top
             * decides whether announced streams keep the connection. */
            if (sent_goaway && goaway_close_at && now >= goaway_close_at) continue;
            /* A hook deadline expiring is not a connection error: the
             * poll sweep at the loop top expires the stream.  Compare the
             * deadline this wait used: the call may have ended meanwhile,
             * and then the hook no longer reports it. */
            if (hook_deadline && now >= hook_deadline) continue;
            if (!sent_goaway && !hc->rx_deadline_ms &&
                now - hc->last_activity >= (uint64_t)cwist_h2_priv_idle_timeout_ms()) {
                /* Announce the shutdown, then keep serving briefly so a
                 * request that raced onto the connection just before the
                 * idle expiry still gets its response instead of a reset. */
                if (cwist_h2_priv_send_goaway(hc, hc->last_processed_stream_id, H2_ERR_NO_ERROR) != 0) {
                    connected = false;
                    break;
                }
                sent_goaway = true;
                goaway_close_at = now + (uint64_t)h2_goaway_grace_ms();
                continue;
            }
            connected = false;
            break;
        }
        /* A frame may straddle TLS records or TCP segments. What arrived of it
         * stays in the session, and the loop goes on until the rest is here. */
        const unsigned char *hdr = hc->rx_head;
        int head_rc = cwist_h2_priv_rx_fill(hc, hc->rx_head, CWIST_HTTP2_FRAME_HEADER_SIZE, &hc->rx_head_len);
        if (head_rc < 0) {
            connected = false;
            break;
        }
        if (head_rc == 0) continue;

        /* The checks of the header run again when more of the payload comes. */
        uint32_t len = h2_get_u24(hdr);
        uint8_t type = hdr[3];
        uint8_t flags = hdr[4];
        uint32_t stream_id = h2_get_u31(hdr + 5);

        if (len > CWIST_HTTP2_MAX_FRAME_SIZE) {
            cwist_h2_priv_send_goaway(hc, hc->last_processed_stream_id, H2_ERR_FRAME_SIZE_ERROR);
            connected = false;
            break;
        }

        /* RFC 9113 section 3.4: the client preface ends with a SETTINGS
         * frame; anything else first is an invalid preface. */
        if (!hc->peer_settings_seen) {
            if (type != CWIST_HTTP2_FRAME_SETTINGS || (flags & CWIST_HTTP2_FLAG_ACK)) {
                cwist_h2_priv_send_goaway(hc, 0, H2_ERR_PROTOCOL_ERROR);
                connected = false;
                break;
            }
            hc->peer_settings_seen = true;
        }

        if (hc->expecting_continuation &&
            (type != CWIST_HTTP2_FRAME_CONTINUATION || stream_id != hc->cont_stream_id)) {
            cwist_h2_priv_send_goaway(hc, hc->last_processed_stream_id, H2_ERR_PROTOCOL_ERROR);
            connected = false;
            break;
        }

        if (len > 0) {
            if (!hc->rx_payload) hc->rx_payload = (unsigned char *)cwist_alloc(len);
            if (!hc->rx_payload) {
                connected = false;
                break;
            }
            int payload_rc = cwist_h2_priv_rx_fill(hc, hc->rx_payload, len, &hc->rx_payload_len);
            if (payload_rc < 0) {
                connected = false;
                break;
            }
            if (payload_rc == 0) continue;
            payload = hc->rx_payload;
        }
        cwist_h2_priv_rx_done(hc);
        /* The body of a new request usually follows at once. */
        if (type == CWIST_HTTP2_FRAME_HEADERS) hc->rx_burst += H2_RX_MIN_PROGRESS;

        if (h2_frame_is_progress(hc, type, flags, len))
            atomic_store_explicit(&hc->last_activity, cwist_h2_priv_now_ms(), memory_order_relaxed);

        switch (type) {
            case CWIST_HTTP2_FRAME_SETTINGS: {
                if (stream_id != 0) { /* RFC 9113 section 6.5 */
                    cwist_h2_priv_send_goaway(hc, hc->last_processed_stream_id, H2_ERR_PROTOCOL_ERROR);
                    connected = false;
                    break;
                }
                if (!h2_conn_consume_ctrl_budget(hc)) {
                    CWIST_LOG_WARN("[h2] peer exceeded SETTINGS rate limit (CVE-2019-9515)");
                    cwist_h2_priv_send_goaway(hc, hc->last_processed_stream_id, H2_ERR_ENHANCE_YOUR_CALM);
                    connected = false;
                    break;
                }
                int settings_rc =
                    cwist_h2_priv_handle_settings(hc, payload, len, flags & CWIST_HTTP2_FLAG_ACK);
                if (settings_rc != 0) {
                    cwist_h2_priv_send_goaway(hc, hc->last_processed_stream_id, (uint32_t)settings_rc);
                    connected = false;
                } else if ((flags & CWIST_HTTP2_FLAG_ACK) == 0) {
                    if (cwist_h2_priv_write_frame(hc, CWIST_HTTP2_FRAME_SETTINGS, CWIST_HTTP2_FLAG_ACK, 0,
                                       NULL, 0) != 0) {
                        connected = false;
                    }
                }
                break;
            }

            case CWIST_HTTP2_FRAME_HEADERS: {
                if (stream_id == 0 || (stream_id % 2) == 0) {
                    cwist_h2_priv_send_goaway(hc, 0, H2_ERR_PROTOCOL_ERROR);
                    connected = false;
                    break;
                }
                /* Strip PADDED and PRIORITY from payload for decoding */
                size_t block_offset = 0;
                size_t block_len = len;
                if (flags & CWIST_HTTP2_FLAG_PADDED) {
                    if (block_len == 0 || payload[0] >= block_len) {
                        cwist_h2_priv_send_goaway(hc, hc->last_processed_stream_id, H2_ERR_PROTOCOL_ERROR);
                        connected = false;
                        break;
                    }
                    uint8_t pad_len = payload[block_offset++];
                    block_len -= (size_t)pad_len + 1;
                }
                if (flags & CWIST_HTTP2_FLAG_PRIORITY) {
                    if (block_len < 5 || h2_get_u31(payload + block_offset) == stream_id) {
                        /* Truncated priority, or a stream depending on itself
                         * (RFC 9113 section 5.3.1). Escalated to a connection
                         * error: the header block is not decoded, so the HPACK
                         * state could not stay in sync with a stream reset. */
                        cwist_h2_priv_send_goaway(hc, hc->last_processed_stream_id, H2_ERR_PROTOCOL_ERROR);
                        connected = false;
                        break;
                    }
                    block_offset += 5;
                    block_len -= 5;
                }
                int hdr_rc = cwist_h2_priv_begin_headers(
                    hc, stream_id, block_len ? payload + block_offset : NULL, block_len,
                    flags & CWIST_HTTP2_FLAG_END_HEADERS, flags & CWIST_HTTP2_FLAG_END_STREAM);
                if (hdr_rc < 0) {
                    uint32_t err = (hdr_rc == -2)                        ? H2_ERR_ENHANCE_YOUR_CALM
                                   : (hdr_rc == H2_RC_COMPRESSION_ERROR) ? H2_ERR_COMPRESSION_ERROR
                                                                         : H2_ERR_PROTOCOL_ERROR;
                    cwist_h2_priv_send_goaway(hc, hc->last_processed_stream_id, err);
                    connected = false;
                    break;
                }
                if ((flags & CWIST_HTTP2_FLAG_END_HEADERS) &&
                    stream_id > hc->last_processed_stream_id) {
                    hc->last_processed_stream_id = stream_id;
                }
                if (hdr_rc > 0) {
                    /* Stream refused or malformed: RST_STREAM already queued. */
                    break;
                }
                if (!(flags & CWIST_HTTP2_FLAG_END_HEADERS)) {
                    /* Header block spans CONTINUATION frames: defer hook offer
                     * and dispatch until END_HEADERS completes the block (#1867). */
                    break;
                }
                {
                    h2_stream *s = cwist_h2_priv_stream_find(hc, stream_id);
                    if (s && (flags & CWIST_HTTP2_FLAG_END_STREAM)) s->remote_closed = true;
                    if (s && s->hook_ctx) {
                        /* Client trailers on a hook-taken stream: END_STREAM
                         * terminates the inbound message flow. */
                        if ((flags & CWIST_HTTP2_FLAG_END_STREAM) && !hc->sequenced_data &&
                            !cwist_h2_priv_content_length_matches(s)) {
                            if (cwist_h2_priv_reject_content_length(hc, s) < 0) connected = false;
                            break;
                        }
                        if (hooks && hooks->on_data && (flags & CWIST_HTTP2_FLAG_END_STREAM))
                            hooks->on_data(hc->hook_ctx, s->hook_ctx, NULL, 0, 1);
                        break;
                    }
                    if ((flags & CWIST_HTTP2_FLAG_END_STREAM) && s && s->req) {
                        int fin_rc = h2_finalize_request_body(hc, s);
                        if (fin_rc != 0) {
                            if (fin_rc < 0) connected = false;
                            break;
                        }
                    }
                    cwist_h2_priv_hook_offer(hc, s);
                    if (s && s->hook_ctx) {
                        if (hooks->on_data && (flags & CWIST_HTTP2_FLAG_END_STREAM))
                            hooks->on_data(hc->hook_ctx, s->hook_ctx, NULL, 0, 1);
                        break;
                    }
                }
                {
                    h2_stream *s = cwist_h2_priv_stream_find(hc, stream_id);
                    bool ext_connect = s && s->req && s->req->method == CWIST_HTTP_CONNECT &&
                                       cwist_http_request_header(s->req, ":protocol") != NULL;
                    if (((flags & CWIST_HTTP2_FLAG_END_STREAM) || ext_connect) && s && s->req &&
                        cwist_h2_priv_dispatch(hc, s, handler, user_ctx) != 0)
                        connected = false;
                }
                break;
            }

            case CWIST_HTTP2_FRAME_CONTINUATION: {
                if (stream_id == 0 || !hc->expecting_continuation ||
                    hc->cont_stream_id != stream_id) {
                    cwist_h2_priv_send_goaway(hc, hc->last_processed_stream_id, H2_ERR_PROTOCOL_ERROR);
                    connected = false;
                    break;
                }
                int cont_rc = cwist_h2_priv_handle_continuation(hc, stream_id, payload, len,
                                                     flags & CWIST_HTTP2_FLAG_END_HEADERS);
                if (cont_rc < 0) {
                    uint32_t err = (cont_rc == -2)                        ? H2_ERR_ENHANCE_YOUR_CALM
                                   : (cont_rc == H2_RC_COMPRESSION_ERROR) ? H2_ERR_COMPRESSION_ERROR
                                                                          : H2_ERR_PROTOCOL_ERROR;
                    cwist_h2_priv_send_goaway(hc, hc->last_processed_stream_id, err);
                    connected = false;
                    break;
                }
                if ((flags & CWIST_HTTP2_FLAG_END_HEADERS) &&
                    stream_id > hc->last_processed_stream_id) {
                    hc->last_processed_stream_id = stream_id;
                }
                if (cont_rc > 0) {
                    /* Refused/malformed header block: RST_STREAM already sent. */
                    break;
                }
                if (flags & CWIST_HTTP2_FLAG_END_HEADERS) {
                    h2_stream *s = cwist_h2_priv_stream_find(hc, stream_id);
                    if (s && hc->cont_end_stream) s->remote_closed = true;
                    if (s && s->hook_ctx) {
                        if (hc->cont_end_stream && !hc->sequenced_data &&
                            !cwist_h2_priv_content_length_matches(s)) {
                            if (cwist_h2_priv_reject_content_length(hc, s) < 0) connected = false;
                            break;
                        }
                        if (hooks && hooks->on_data && hc->cont_end_stream)
                            hooks->on_data(hc->hook_ctx, s->hook_ctx, NULL, 0, 1);
                        break;
                    }
                    if (hc->cont_end_stream && s && s->req) {
                        int fin_rc = h2_finalize_request_body(hc, s);
                        if (fin_rc != 0) {
                            if (fin_rc < 0) connected = false;
                            break;
                        }
                    }
                    cwist_h2_priv_hook_offer(hc, s);
                    if (s && s->hook_ctx) {
                        if (hooks && hooks->on_data && hc->cont_end_stream)
                            hooks->on_data(hc->hook_ctx, s->hook_ctx, NULL, 0, 1);
                        break;
                    }
                    bool ext_connect = s && s->req && s->req->method == CWIST_HTTP_CONNECT &&
                                       cwist_http_request_header(s->req, ":protocol") != NULL;
                    if ((hc->cont_end_stream || ext_connect) && s && s->req &&
                        cwist_h2_priv_dispatch(hc, s, handler, user_ctx) != 0)
                        connected = false;
                }
                break;
            }

            case CWIST_HTTP2_FRAME_DATA: {
                if (stream_id == 0) {
                    cwist_h2_priv_send_goaway(hc, 0, H2_ERR_PROTOCOL_ERROR);
                    connected = false;
                    break;
                }
                const unsigned char *data = payload;
                size_t data_len = len;
                if (flags & CWIST_HTTP2_FLAG_PADDED) {
                    if (len == 0 || payload[0] > len - 1) {
                        cwist_h2_priv_send_goaway(hc, hc->last_processed_stream_id, H2_ERR_PROTOCOL_ERROR);
                        connected = false;
                        break;
                    }
                    data = payload + 1;
                    data_len = len - 1 - payload[0];
                }
                if (data_len == 0 && !(flags & CWIST_HTTP2_FLAG_END_STREAM) &&
                    !h2_conn_consume_ctrl_budget(hc)) {
                    CWIST_LOG_WARN("[h2] peer exceeded empty DATA rate limit (CVE-2019-9518)");
                    cwist_h2_priv_send_goaway(hc, hc->last_processed_stream_id, H2_ERR_ENHANCE_YOUR_CALM);
                    connected = false;
                    break;
                }
                h2_stream *s = cwist_h2_priv_stream_find(hc, stream_id);
                if (!s && cwist_h2_priv_stream_is_idle(hc, stream_id)) {
                    /* RFC 9113 section 5.1: DATA on an idle stream. */
                    cwist_h2_priv_send_goaway(hc, hc->last_processed_stream_id, H2_ERR_PROTOCOL_ERROR);
                    connected = false;
                    break;
                }
                if (!s || s->remote_closed) {
                    /* Closed or half-closed (remote) stream. The payload still
                     * counts against the connection window (section 6.9). */
                    if (!cwist_http2_flow_control_receive(&hc->fc, len)) {
                        cwist_h2_priv_send_goaway(hc, hc->last_processed_stream_id, H2_ERR_FLOW_CONTROL_ERROR);
                        connected = false;
                        break;
                    }
                    cwist_http2_flow_control_consume(&hc->fc, len);
                    if (cwist_h2_priv_auto_window_update(hc, NULL) != 0) {
                        connected = false;
                        break;
                    }
                    /* Frames racing our own RST_STREAM are ignored; otherwise
                     * this is a STREAM_CLOSED stream error. */
                    if (!s && cwist_h2_priv_was_locally_reset(hc, stream_id)) break;
                    if (s && s->hook_ctx && hooks && hooks->on_cancel)
                        hooks->on_cancel(hc->hook_ctx, s->hook_ctx);
                    int rst_rc = cwist_h2_priv_send_rst_stream(hc, stream_id, H2_ERR_STREAM_CLOSED);
                    if (s) cwist_h2_priv_stream_remove(hc, stream_id);
                    if (rst_rc != 0) connected = false;
                    break;
                }
                if (len > 0) {
                    if (!cwist_http2_flow_control_receive(&hc->fc, len) ||
                        !cwist_http2_stream_flow_control_receive(&s->fc, len)) {
                        cwist_h2_priv_send_goaway(hc, hc->last_processed_stream_id, H2_ERR_FLOW_CONTROL_ERROR);
                        connected = false;
                        break;
                    }
                    cwist_http2_flow_control_consume(&hc->fc, len);
                    cwist_http2_stream_flow_control_consume(&s->fc, len);
                }
                if (s->rejected || s->dispatched) {
                    if (flags & CWIST_HTTP2_FLAG_END_STREAM) s->remote_closed = true;
                    if (cwist_h2_priv_auto_window_update(hc, s) != 0) connected = false;
                    break;
                }
                if (data_len > 0) {
                    s->input_deadline_ms = cwist_h2_priv_now_ms() + cwist_h2_priv_stream_timeout_ms();
                    hc->rx_body = true;
                }
                if (!hc->sequenced_data) {
                    s->received_content += data_len;
                    if (s->has_content_length && s->received_content > s->content_length) {
                        if (cwist_h2_priv_reject_content_length(hc, s) < 0) connected = false;
                        break;
                    }
                }
                if (s->hook_ctx) {
                    /* Hook-taken stream: DATA is fed to the hook as it
                     * arrives instead of being buffered for dispatch. */
                    int end_stream = (flags & CWIST_HTTP2_FLAG_END_STREAM) != 0;
                    if (end_stream) s->remote_closed = true;
                    if (end_stream && !hc->sequenced_data && !cwist_h2_priv_content_length_matches(s)) {
                        if (cwist_h2_priv_reject_content_length(hc, s) < 0) connected = false;
                        s = NULL;
                        break;
                    }
                    int hook_rc = 0;
                    if ((data_len > 0 || end_stream) && hooks->on_data)
                        hook_rc =
                            hooks->on_data(hc->hook_ctx, s->hook_ctx, data, data_len, end_stream);
                    if (hook_rc != 0) {
                        if (cwist_h2_priv_send_rst_stream(hc, stream_id, H2_ERR_INTERNAL_ERROR) != 0)
                            connected = false;
                        else if (cwist_h2_priv_auto_window_update(hc, NULL) != 0)
                            connected = false;
                        cwist_h2_priv_stream_remove(hc, stream_id);
                        s = NULL;
                        break;
                    }
                    if (end_stream && hooks->on_poll && hooks->on_poll(hc->hook_ctx, s->hook_ctx)) {
                        cwist_h2_priv_auto_window_update(hc, s);
                        cwist_h2_priv_stream_remove(hc, stream_id);
                        s = NULL;
                        break;
                    }
                    cwist_h2_priv_auto_window_update(hc, s);
                    break;
                }
                if (data && data_len > 0) {
                    /* Per-connection buffered-body budget (#1575). Stream
                     * credit keeps a peer below it unless the budget is
                     * smaller than the initial windows (#1629). Refused
                     * before anything is buffered. */
                    if (data_len > cwist_h2_priv_conn_body_budget() - hc->body_buffered) {
                        CWIST_LOG_WARN("[h2] request body budget of %zu bytes exceeded on a "
                                       "connection; refusing stream %u",
                                       cwist_h2_priv_conn_body_budget(), stream_id);
                        if (cwist_h2_priv_send_rst_stream(hc, stream_id, H2_ERR_REFUSED_STREAM) < 0)
                            connected = false;
                        else if (cwist_h2_priv_auto_window_update(hc, NULL) != 0)
                            connected = false;
                        cwist_h2_priv_stream_remove(hc, stream_id);
                        s = NULL;
                        break;
                    }
                    hc->body_buffered += data_len;
                    s->body_charged += data_len;
                    if (hc->sequenced_data && data_len >= CWIST_SEQ_HEADER_SIZE) {
                        cwist_seq_chunk_t chunk;
                        if (cwist_seq_chunk_parse(data, data_len, &chunk)) {
                            if (!s->body_assembler) {
                                s->body_assembler =
                                    cwist_seq_assembler_create_limited(CWIST_HTTP_MAX_BODY_SIZE);
                                if (!s->body_assembler) {
                                    connected = false;
                                    break;
                                }
                            }
                            if (!cwist_seq_assembler_feed(s->body_assembler, &chunk)) {
                                /* A conflicting duplicate is corruption, not a
                                 * retransmission.  Refuse the stream without
                                 * exposing a mixed body to the application. */
                                if (cwist_h2_priv_send_rst_stream(hc, stream_id, H2_ERR_PROTOCOL_ERROR) < 0)
                                    connected = false;
                                else if (cwist_h2_priv_auto_window_update(hc, NULL) != 0)
                                    connected = false;
                                cwist_h2_priv_stream_remove(hc, stream_id);
                                s = NULL;
                                break;
                            }
                        }
                        /* Malformed sequence chunks are ignored (discarded). */
                    } else if (!hc->sequenced_data) {
                        if (s->req->body->size + data_len > CWIST_HTTP_MAX_BODY_SIZE) {
                            if (cwist_h2_priv_send_rst_stream(hc, stream_id, H2_ERR_REFUSED_STREAM) < 0)
                                connected = false;
                            else if (cwist_h2_priv_auto_window_update(hc, NULL) != 0)
                                connected = false;
                            cwist_h2_priv_stream_remove(hc, stream_id);
                            s = NULL;
                            break;
                        }
                        s->recv_xor ^= cwist_h2_priv_xor_bytes(data, data_len);
                        cwist_error_t app_err =
                            cwist_sstring_append_len(s->req->body, (const char *)data, data_len);
                        if (!cwist_error_is_ok(&app_err)) {
                            cwist_error_dispose(&app_err);
                            if (cwist_h2_priv_send_rst_stream(hc, stream_id, H2_ERR_INTERNAL_ERROR) < 0)
                                connected = false;
                            else if (cwist_h2_priv_auto_window_update(hc, NULL) != 0)
                                connected = false;
                            cwist_h2_priv_stream_remove(hc, stream_id);
                            s = NULL;
                            break;
                        }
                        cwist_error_dispose(&app_err);
                    }
                }
                if (flags & CWIST_HTTP2_FLAG_END_STREAM) {
                    s->remote_closed = true;
                    int fin_rc = h2_finalize_request_body(hc, s);
                    if (fin_rc != 0) {
                        if (fin_rc < 0) connected = false;
                        s = NULL;
                        break;
                    }
                    /* Return the final window credit before the handler
                     * runs; the stream stays for its response. */
                    if (cwist_h2_priv_auto_window_update(hc, s) != 0 ||
                        cwist_h2_priv_dispatch(hc, s, handler, user_ctx) != 0)
                        connected = false;
                    s = NULL;
                }
                if (connected && s) {
                    cwist_h2_priv_auto_window_update(hc, s);
                }
                break;
            }

            case CWIST_HTTP2_FRAME_RST_STREAM: {
                if (stream_id == 0) {
                    cwist_h2_priv_send_goaway(hc, hc->last_processed_stream_id, H2_ERR_PROTOCOL_ERROR);
                    connected = false;
                    break;
                }
                if (len != 4) {
                    cwist_h2_priv_send_goaway(hc, hc->last_processed_stream_id, H2_ERR_FRAME_SIZE_ERROR);
                    connected = false;
                    break;
                }
                if (cwist_h2_priv_stream_is_idle(hc, stream_id)) {
                    /* RFC 7540 section 5.1: RST_STREAM frames MUST NOT be sent for a
                     * stream in the "idle" state. Connection error of type
                     * PROTOCOL_ERROR. */
                    CWIST_LOG_WARN(
                        "[h2] RST_STREAM received for idle stream %u > last_processed %u",
                        stream_id, hc->last_processed_stream_id);
                    cwist_h2_priv_send_goaway(hc, hc->last_processed_stream_id, H2_ERR_PROTOCOL_ERROR);
                    connected = false;
                    break;
                }
                if (!h2_conn_consume_rst_budget(hc)) {
                    CWIST_LOG_WARN(
                        "[h2] peer exceeded RST_STREAM rate limit (Rapid Reset CVE-2023-44487 detected)");
                    cwist_h2_priv_send_goaway(hc, hc->last_processed_stream_id, H2_ERR_ENHANCE_YOUR_CALM);
                    connected = false;
                    break;
                }
                {
                    h2_stream *s = cwist_h2_priv_stream_find(hc, stream_id);
                    if (s && s->hook_ctx && hooks && hooks->on_cancel)
                        hooks->on_cancel(hc->hook_ctx, s->hook_ctx);
                }
                cwist_h2_priv_stream_remove(hc, stream_id);
                break;
            }

            case CWIST_HTTP2_FRAME_PING: {
                if (stream_id != 0) { /* RFC 9113 section 6.7 */
                    cwist_h2_priv_send_goaway(hc, hc->last_processed_stream_id, H2_ERR_PROTOCOL_ERROR);
                    connected = false;
                    break;
                }
                if (len != 8) {
                    cwist_h2_priv_send_goaway(hc, hc->last_processed_stream_id, H2_ERR_FRAME_SIZE_ERROR);
                    connected = false;
                    break;
                }
                if ((flags & CWIST_HTTP2_FLAG_ACK) == 0) {
                    if (!h2_conn_consume_ping_budget(hc)) {
                        CWIST_LOG_WARN("[h2] peer exceeded PING rate limit (CVE-2019-9512)");
                        cwist_h2_priv_send_goaway(hc, hc->last_processed_stream_id, H2_ERR_ENHANCE_YOUR_CALM);
                        connected = false;
                        break;
                    }
                    if (cwist_h2_priv_write_frame(hc, CWIST_HTTP2_FRAME_PING, CWIST_HTTP2_FLAG_ACK, 0, payload,
                                       8) != 0) {
                        connected = false;
                    }
                } else if (hc->ping_outstanding && memcmp(payload, hc->ping_payload, 8) == 0) {
                    /* RTT sample for the adaptive window/pacing tuner. The
                     * loop sends the next PING when it is due. */
                    uint64_t sample = cwist_h2_priv_now_us() - hc->ping_sent_us;
                    hc->ping_outstanding = false;
                    if (sample > 0) {
                        cwist_h2_priv_fc_lock(hc);
                        cwist_http2_flow_control_update_rtt(&hc->fc, sample);
                        cwist_h2_priv_pacing_retune(hc);
                        cwist_h2_priv_fc_unlock(hc);
                    }
                    hc->rtt_sampling = true;
                }
                break;
            }

            case CWIST_HTTP2_FRAME_GOAWAY: {
                if (stream_id != 0) {
                    cwist_h2_priv_send_goaway(hc, hc->last_processed_stream_id, H2_ERR_PROTOCOL_ERROR);
                    connected = false;
                    break;
                }
                if (len < 8) {
                    cwist_h2_priv_send_goaway(hc, hc->last_processed_stream_id, H2_ERR_FRAME_SIZE_ERROR);
                    connected = false;
                    break;
                }
                /* RFC 9113 section 6.8: a client's last stream id refers to
                 * server-initiated (pushed) streams; its own streams still
                 * expect responses. With NO_ERROR keep serving them (no new
                 * streams, no pushes) and close when they are done; an error
                 * code means the peer is tearing the connection down. */
                hc->peer_goaway = true;
                hc->peer_enable_push = false;
                if (h2_get_u32(payload + 4) != H2_ERR_NO_ERROR) connected = false;
                break;
            }

            case CWIST_HTTP2_FRAME_WINDOW_UPDATE: {
                if (len != 4) {
                    cwist_h2_priv_send_goaway(hc, hc->last_processed_stream_id, H2_ERR_FRAME_SIZE_ERROR);
                    connected = false;
                    break;
                }
                if (!h2_conn_consume_window_update_budget(hc)) {
                    CWIST_LOG_WARN("[h2] peer exceeded WINDOW_UPDATE rate limit");
                    cwist_h2_priv_send_goaway(hc, hc->last_processed_stream_id, H2_ERR_ENHANCE_YOUR_CALM);
                    connected = false;
                    break;
                }
                int wu_rc = cwist_h2_priv_handle_window_update(hc, stream_id, payload, len);
                if (wu_rc < 0) {
                    cwist_h2_priv_send_goaway(hc, hc->last_processed_stream_id,
                                   wu_rc == -2 ? H2_ERR_FLOW_CONTROL_ERROR : H2_ERR_PROTOCOL_ERROR);
                    connected = false;
                } else if (wu_rc > 0) {
                    /* Stream error: reset only the offending stream. */
                    h2_stream *ws = cwist_h2_priv_stream_find(hc, stream_id);
                    if (ws && ws->hook_ctx && hooks && hooks->on_cancel)
                        hooks->on_cancel(hc->hook_ctx, ws->hook_ctx);
                    int rst_rc = cwist_h2_priv_send_rst_stream(hc, stream_id, (uint32_t)wu_rc);
                    cwist_h2_priv_stream_remove(hc, stream_id);
                    if (rst_rc != 0) connected = false;
                }
                break;
            }

            case CWIST_HTTP2_FRAME_PRIORITY: {
                /* RFC 9113 section 6.3: the priority scheme is deprecated and
                 * the signal is ignored, but the frame is still validated. */
                if (stream_id == 0) {
                    cwist_h2_priv_send_goaway(hc, hc->last_processed_stream_id, H2_ERR_PROTOCOL_ERROR);
                    connected = false;
                    break;
                }
                if (!h2_conn_consume_ctrl_budget(hc)) {
                    CWIST_LOG_WARN("[h2] peer exceeded PRIORITY rate limit (CVE-2019-9513)");
                    cwist_h2_priv_send_goaway(hc, hc->last_processed_stream_id, H2_ERR_ENHANCE_YOUR_CALM);
                    connected = false;
                    break;
                }
                uint32_t prio_err = 0;
                if (len != 5)
                    prio_err = H2_ERR_FRAME_SIZE_ERROR;
                else if (h2_get_u31(payload) == stream_id) /* section 5.3.1 */
                    prio_err = H2_ERR_PROTOCOL_ERROR;
                if (!prio_err) break;
                if (cwist_h2_priv_stream_is_idle(hc, stream_id)) {
                    /* RST_STREAM must not be sent on an idle stream. */
                    cwist_h2_priv_send_goaway(hc, hc->last_processed_stream_id, prio_err);
                    connected = false;
                    break;
                }
                {
                    h2_stream *ps = cwist_h2_priv_stream_find(hc, stream_id);
                    if (ps && ps->hook_ctx && hooks && hooks->on_cancel)
                        hooks->on_cancel(hc->hook_ctx, ps->hook_ctx);
                }
                if (cwist_h2_priv_send_rst_stream(hc, stream_id, prio_err) != 0) connected = false;
                cwist_h2_priv_stream_remove(hc, stream_id);
                break;
            }

            case CWIST_HTTP2_FRAME_PUSH_PROMISE:
                /* RFC 9113 section 8.4: a client cannot push. */
                cwist_h2_priv_send_goaway(hc, hc->last_processed_stream_id, H2_ERR_PROTOCOL_ERROR);
                connected = false;
                break;

            default:
                /* Unknown frames MUST be ignored (RFC 7540 Section 5.5) */
                break;
        }
    }

    if (connected && !atomic_load(&g_cwist_running) && !sent_goaway) {
        cwist_h2_priv_send_goaway(hc, hc->last_processed_stream_id, H2_ERR_NO_ERROR);
        sent_goaway = true;
    }

    cwist_h2_priv_out_flush(hc); /* best effort: last GOAWAY/batched frames */
    /* Half-close and drain only after the final flush: shutting the write
     * side first lost every frame still batched (#1529). */
    if (hc->peer_goaway) cwist_h2_priv_drain_peer_goaway(conn);
    conn->proto_state = NULL;
    conn->proto_state_free = NULL;
    h2_session_free(st);

    result = make_error(CWIST_ERR_INT16);
    result.error.err_i16 = 0;
    return result;
}
