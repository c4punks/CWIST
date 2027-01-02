/** @file sctp.c
 * @brief SCTP DataChannels over DTLS (RFC 8831) and DCEP (RFC 8832).
 *
 * usrsctp runs in AF_CONN raw mode tunneled over the DTLS connection
 * (RFC 8831), initialised without its own threads.  Its global output
 * callback hands packets to cwist_webrtc_conn_sctp_out(), which encrypts them
 * on the conn's owner thread.
 *
 * The address handle convention follows usrsctp's ekr_loop example: every
 * endpoint registers its connection pointer as its handle, binds with it,
 * and the offering side "connects" to its own handle.  Packets are injected
 * with usrsctp_conninput(conn) and replies come back through the same
 * handle, which keeps routing unambiguous when several associations share
 * one usrsctp instance.  The answering side listens and accepts.  Inbound
 * data is drained with usrsctp_recvv() by the event loop; no receive
 * callbacks are registered, so usrsctp never calls into us with data on an
 * arbitrary thread.
 *
 * Timers: usrsctp keeps one process-wide timer wheel.  cwist_sctp_tick()
 * advances it by the real time elapsed since the previous tick, whichever
 * ctx calls it, so several ctxs ticking concurrently cannot make SCTP time
 * run fast.  A timer that fires may emit a packet for a conn owned by another
 * reactor; the output path marshals it there.  Teardown takes the same lock
 * as the tick, so a timer pass never runs against a half-closed conn.
 */
#include "webrtc_internal.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <usrsctp.h>

#include <cwist/core/mem/alloc.h>
#include <cwist/core/mem/gc.h>

/** @name DCEP message types (RFC 8832) */
/**@{*/
#define DCEP_ACK 0x02  /**< DCEP ACK: acknowledges a received OPEN. */
#define DCEP_OPEN 0x03 /**< DCEP OPEN: announces a new DataChannel. */
/**@}*/

/** @name DCEP channel types (RFC 8832 section 5.1) */
/**@{*/
#define DCEP_CH_TYPE_RELIABLE 0x00u         /**< Reliable, ordered (or unordered with 0x80). */
#define DCEP_CH_TYPE_REXMIT 0x01u           /**< Partial reliable, max retransmissions. */
#define DCEP_CH_TYPE_TIMED 0x02u            /**< Partial reliable, max lifetime (ms). */
#define DCEP_CH_TYPE_UNORDERED_BIT 0x80u    /**< Unordered delivery flag. */
#define DCEP_CH_TYPE_RELIABILITY_MASK 0x7Fu /**< Masks out unordered bit. */
/**@}*/

/** @name SCTP payload protocol identifiers (RFC 8831 section 8) */
/**@{*/
#define PPID_DCEP 50         /**< DCEP control message (OPEN/ACK). */
#define PPID_STRING 51       /**< UTF-8 string message. */
#define PPID_BINARY 53       /**< Binary message. */
#define PPID_STRING_EMPTY 56 /**< Empty string (sent as one 0x00 byte). */
#define PPID_BINARY_EMPTY 57 /**< Empty binary message (sent as one 0x00 byte). */
/**@}*/

/** WebRTC DataChannel well-known SCTP port (RFC 8831, both endpoints use it). */
#define CWIST_SCTP_PORT 5000

/** Streams negotiated in each direction (libwebrtc uses the same count). */
#define CWIST_SCTP_STREAMS 1024

/** SCTP packet size.  DTLS 1.2 with AES-GCM adds 37 bytes (13 header, 8
 *  explicit nonce, 16 tag), so the datagram stays under the 1200-byte DTLS
 *  link MTU with room to spare. */
#define CWIST_SCTP_MTU 1160

/** SCTP heartbeat interval (ms). */
#define CWIST_SCTP_HEARTBEAT_MS 10000

/** Socket buffer for each association: holds several max-size messages. */
#define CWIST_SCTP_SOCKBUF (1 << 20)

/** Serialises usrsctp_handle_timers() and the tick clock, and keeps conn
 *  teardown out of a timer pass (see the file comment). */
static pthread_mutex_t g_sctp_lock = PTHREAD_MUTEX_INITIALIZER;
/** Monotonic time (ms) up to which usrsctp's clock has been advanced. */
static uint64_t g_sctp_clock_ms;
/** Guards the one-time usrsctp initialisation. */
static pthread_once_t g_sctp_once = PTHREAD_ONCE_INIT;

/** Per-connection channel reliability/ordering config negotiated via DCEP_OPEN.
 *  Stored only for connections with non-default streams (normalized
 *  channel_type != 0 || reliability != 0), sharded across per-bucket mutexes
 *  to avoid global g_sctp_lock contention and O(N) list scans (#2169). */
#define SCTP_CFG_BUCKETS 64u

typedef struct sctp_stream_cfg {
    uint32_t reliability;
    uint8_t channel_type;
} sctp_stream_cfg_t;

typedef struct sctp_conn_cfg {
    const struct cwist_webrtc_conn *conn;
    sctp_stream_cfg_t *streams;
    uint32_t len;
    uint32_t nondefault_count;
    struct sctp_conn_cfg *next;
} sctp_conn_cfg_t;

typedef struct sctp_cfg_bucket {
    pthread_mutex_t lock;
    sctp_conn_cfg_t *head;
} sctp_cfg_bucket_t;

#define SCTP_CFG_INIT_1 {PTHREAD_MUTEX_INITIALIZER, NULL}
#define SCTP_CFG_INIT_4 SCTP_CFG_INIT_1, SCTP_CFG_INIT_1, SCTP_CFG_INIT_1, SCTP_CFG_INIT_1
#define SCTP_CFG_INIT_16 SCTP_CFG_INIT_4, SCTP_CFG_INIT_4, SCTP_CFG_INIT_4, SCTP_CFG_INIT_4
#define SCTP_CFG_INIT_64 SCTP_CFG_INIT_16, SCTP_CFG_INIT_16, SCTP_CFG_INIT_16, SCTP_CFG_INIT_16

static sctp_cfg_bucket_t g_sctp_cfg_buckets[SCTP_CFG_BUCKETS] = {SCTP_CFG_INIT_64};

static uint32_t sctp_conn_hash(const struct cwist_webrtc_conn *conn) {
    uint64_t v = (uint64_t)(uintptr_t)conn;
    v ^= v >> 32;
    v *= 0x9E3779B97F4A7C15ull;
    v ^= v >> 29;
    return (uint32_t)v & (SCTP_CFG_BUCKETS - 1u);
}

static void sctp_ch_cfg_normalize(uint8_t channel_type, uint32_t *reliability) {
    /* RFC 8832 section 5.1: reliability parameter is ignored for RELIABLE. */
    if ((channel_type & DCEP_CH_TYPE_RELIABILITY_MASK) == DCEP_CH_TYPE_RELIABLE) {
        *reliability = 0;
    }
}

static int sctp_ch_cfg_set(const struct cwist_webrtc_conn *conn, uint16_t sid,
                           uint8_t channel_type, uint32_t reliability) {
    if (!conn || sid >= CWIST_SCTP_STREAMS) return -1;
    sctp_ch_cfg_normalize(channel_type, &reliability);
    sctp_cfg_bucket_t *b = &g_sctp_cfg_buckets[sctp_conn_hash(conn)];
    pthread_mutex_lock(&b->lock);
    sctp_conn_cfg_t **pp = &b->head;
    while (*pp && (*pp)->conn != conn) pp = &(*pp)->next;
    if (channel_type == DCEP_CH_TYPE_RELIABLE && reliability == 0) {
        if (*pp && sid < (*pp)->len) {
            sctp_stream_cfg_t *sc = &(*pp)->streams[sid];
            if (sc->channel_type != DCEP_CH_TYPE_RELIABLE || sc->reliability != 0) {
                sc->channel_type = DCEP_CH_TYPE_RELIABLE;
                sc->reliability = 0;
                if ((*pp)->nondefault_count > 0) (*pp)->nondefault_count--;
            }
            if ((*pp)->nondefault_count == 0) {
                sctp_conn_cfg_t *victim = *pp;
                *pp = victim->next;
                cwist_free(victim->streams);
                cwist_free(victim);
            }
        }
        pthread_mutex_unlock(&b->lock);
        return 0;
    }
    sctp_conn_cfg_t *cc = *pp;
    bool created = false;
    if (!cc) {
        cc = cwist_alloc(sizeof(*cc));
        if (!cc) {
            pthread_mutex_unlock(&b->lock);
            return -1;
        }
        if (cwist_full_gc_enabled()) cwist_gc_scope_disown(cc);
        cc->conn = conn;
        cc->streams = NULL;
        cc->len = 0;
        cc->nondefault_count = 0;
        created = true;
    }
    if (sid >= cc->len) {
        uint32_t new_len = cc->len ? cc->len : 8u;
        while (sid >= new_len) new_len *= 2u;
        if (new_len > CWIST_SCTP_STREAMS) new_len = CWIST_SCTP_STREAMS;
        sctp_stream_cfg_t *streams = cwist_alloc_array(new_len, sizeof(*streams));
        if (!streams) {
            if (created) cwist_free(cc);
            pthread_mutex_unlock(&b->lock);
            return -1;
        }
        if (cwist_full_gc_enabled()) cwist_gc_scope_disown(streams);
        if (cc->len) memcpy(streams, cc->streams, cc->len * sizeof(*streams));
        cwist_free(cc->streams);
        cc->streams = streams;
        cc->len = new_len;
    }
    if (created) {
        cc->next = b->head;
        b->head = cc;
    }
    sctp_stream_cfg_t *sc = &cc->streams[sid];
    bool was_default = (sc->channel_type == DCEP_CH_TYPE_RELIABLE && sc->reliability == 0);
    sc->channel_type = channel_type;
    sc->reliability = reliability;
    if (was_default) cc->nondefault_count++;
    pthread_mutex_unlock(&b->lock);
    return 0;
}

static void sctp_ch_cfg_get(const struct cwist_webrtc_conn *conn, uint16_t sid,
                            uint8_t *out_type, uint32_t *out_reliability) {
    *out_type = DCEP_CH_TYPE_RELIABLE;
    *out_reliability = 0;
    if (!conn || sid >= CWIST_SCTP_STREAMS) return;
    sctp_cfg_bucket_t *b = &g_sctp_cfg_buckets[sctp_conn_hash(conn)];
    pthread_mutex_lock(&b->lock);
    for (const sctp_conn_cfg_t *cc = b->head; cc; cc = cc->next) {
        if (cc->conn == conn) {
            if (sid < cc->len) {
                *out_type = cc->streams[sid].channel_type;
                *out_reliability = cc->streams[sid].reliability;
            }
            break;
        }
    }
    pthread_mutex_unlock(&b->lock);
}

static void sctp_ch_cfg_clear_conn(const struct cwist_webrtc_conn *conn) {
    if (!conn) return;
    sctp_cfg_bucket_t *b = &g_sctp_cfg_buckets[sctp_conn_hash(conn)];
    sctp_conn_cfg_t *victim = NULL;
    pthread_mutex_lock(&b->lock);
    sctp_conn_cfg_t **pp = &b->head;
    while (*pp) {
        if ((*pp)->conn == conn) {
            victim = *pp;
            *pp = victim->next;
            break;
        }
        pp = &(*pp)->next;
    }
    pthread_mutex_unlock(&b->lock);
    if (victim) {
        cwist_free(victim->streams);
        cwist_free(victim);
    }
}

/** @brief CLOCK_MONOTONIC in milliseconds. */
static uint64_t sctp_now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ull + (uint64_t)ts.tv_nsec / 1000000ull;
}

/**
 * @brief usrsctp's global output callback.
 * @param addr The conn registered as the AF_CONN address.
 * @return 0 when handed off, -1 if there is no conn.
 */
static int sctp_global_output(void *addr, void *buffer, size_t length, uint8_t tos,
                              uint8_t set_df) {
    (void)tos;
    (void)set_df;
    struct cwist_webrtc_conn *conn = addr;
    if (!conn) return -1;
    cwist_webrtc_conn_sctp_out(conn, buffer, length);
    return 0;
}

/** @brief Initialise usrsctp once: no threads, no UDP encapsulation. */
static void sctp_init_once(void) {
    pthread_mutex_lock(&g_sctp_lock);
    usrsctp_init_nothreads(0, &sctp_global_output, NULL);
    /* RFC 8831: SCTP runs directly over DTLS, never over UDP tunneling. */
    usrsctp_sysctl_set_sctp_udp_tunneling_port(0);
    usrsctp_sysctl_set_sctp_pr_enable(1);
    g_sctp_clock_ms = sctp_now_ms();
    pthread_mutex_unlock(&g_sctp_lock);
}

int cwist_sctp_global_init(void) {
    pthread_once(&g_sctp_once, sctp_init_once);
    return 0;
}

void cwist_sctp_tick(void) {
    pthread_mutex_lock(&g_sctp_lock);
    uint64_t now = sctp_now_ms();
    if (now > g_sctp_clock_ms) {
        uint64_t elapsed = now - g_sctp_clock_ms;
        g_sctp_clock_ms = now;
        usrsctp_handle_timers((uint32_t)(elapsed > UINT32_MAX ? UINT32_MAX : elapsed));
    }
    pthread_mutex_unlock(&g_sctp_lock);
}

/* ---- per-stream state: 4 bits per stream id ---- */

enum {
    CH_BIT_PEER_OPEN = 0,
    CH_BIT_LOCAL_OPEN = 1,
    CH_BIT_ACK_PENDING = 2,
};

/** @brief Read flag @p bit (0: opened by peer, 1: OPEN sent, 2: ACK pending) of stream @p ch. */
static bool ch_get(const struct cwist_webrtc_conn *conn, uint16_t ch, int bit) {
    size_t off = (size_t)ch * 4 + (size_t)bit;
    if (off / 8 >= conn->ch_bits_len) return false;
    return (conn->ch_bits[off / 8] >> (off % 8)) & 1u;
}

/**
 * @brief Set flag @p bit of stream @p ch, growing the bitmap on demand (most
 *        conns use a handful of low stream ids).
 * @return 0, or -1 on allocation failure.
 */
static int ch_set(struct cwist_webrtc_conn *conn, uint16_t ch, int bit) {
    size_t off = (size_t)ch * 4 + (size_t)bit;
    if (off / 8 >= conn->ch_bits_len) {
        uint32_t len = conn->ch_bits_len ? conn->ch_bits_len : 16;
        while (off / 8 >= len) len *= 2;
        uint8_t *bits = cwist_alloc(len);
        if (!bits) return -1;
        if (cwist_full_gc_enabled()) cwist_gc_scope_disown(bits);
        if (conn->ch_bits_len) memcpy(bits, conn->ch_bits, conn->ch_bits_len);
        cwist_free(conn->ch_bits);
        conn->ch_bits = bits;
        conn->ch_bits_len = len;
    }
    conn->ch_bits[off / 8] |= (uint8_t)(1u << (off % 8));
    return 0;
}

static void ch_clear(struct cwist_webrtc_conn *conn, uint16_t ch, int bit) {
    size_t off = (size_t)ch * 4 + (size_t)bit;
    if (off / 8 >= conn->ch_bits_len) return;
    conn->ch_bits[off / 8] &= (uint8_t)~(1u << (off % 8));
}

/** @brief The socket carrying the association (accepted socket on the server). */
static struct socket *sctp_data_sock(const struct cwist_webrtc_conn *conn) {
    return conn->sctp_acc ? conn->sctp_acc : conn->is_server_role ? NULL : conn->sctp_sock;
}

/**
 * @brief Send a DCEP control message (OPEN with @p label, or ACK).
 * @return 0 when sent, 1 when the send buffer is full, -1 on error.
 */
static int dcep_send(struct cwist_webrtc_conn *conn, uint16_t channel, uint8_t type,
                     const char *label) {
    uint8_t msg[256];
    size_t len = 0;
    msg[len++] = type;
    if (type == DCEP_OPEN) {
        size_t label_len = label ? strlen(label) : 0;
        if (label_len > 200) label_len = 200;
        msg[len++] = 0x00; /* DATA_CHANNEL_RELIABLE */
        msg[len++] = 0x00;
        msg[len++] = 0x00; /* priority */
        msg[len++] = 0x00;
        msg[len++] = 0x00;
        msg[len++] = 0x00; /* reliability parameter */
        msg[len++] = 0x00;
        msg[len++] = (uint8_t)(label_len >> 8);
        msg[len++] = (uint8_t)label_len;
        msg[len++] = 0x00;
        msg[len++] = 0x00; /* protocol length 0 */
        memcpy(msg + len, label, label_len);
        len += label_len;
    }

    struct sctp_sndinfo info;
    memset(&info, 0, sizeof(info));
    info.snd_sid = channel;
    info.snd_ppid = htonl(PPID_DCEP);
    pthread_mutex_lock(&g_sctp_lock);
    struct socket *sock = sctp_data_sock(conn);
    if (!sock) {
        pthread_mutex_unlock(&g_sctp_lock);
        return -1;
    }
    ssize_t rc = usrsctp_sendv(sock, msg, len, NULL, 0, &info, sizeof(info),
                               SCTP_SENDV_SNDINFO, 0);
    int saved_errno = errno;
    pthread_mutex_unlock(&g_sctp_lock);
    if (rc >= 0) return 0;
    return (saved_errno == EWOULDBLOCK || saved_errno == EAGAIN) ? 1 : -1;
}

/** @brief Route one complete inbound message: DCEP control or user data. */
static void dispatch_message(struct cwist_webrtc_conn *conn, uint16_t sid, uint32_t ppid,
                             const uint8_t *msg, size_t datalen) {
    if (ppid == PPID_DCEP && datalen >= 1) {
        if (msg[0] == DCEP_OPEN) {
            if (sid >= CWIST_SCTP_STREAMS) return;
            /* RFC 8832 section 6: DTLS client opens even streams, server opens odd. */
            uint16_t expected_peer_parity = conn->is_server_role ? 0u : 1u;
            if ((sid & 1u) != expected_peer_parity) return;
            if (datalen < 12) return;
            uint8_t channel_type = msg[1];
            uint8_t rel_mode = channel_type & DCEP_CH_TYPE_RELIABILITY_MASK;
            if (rel_mode != DCEP_CH_TYPE_RELIABLE && rel_mode != DCEP_CH_TYPE_REXMIT &&
                rel_mode != DCEP_CH_TYPE_TIMED) {
                return;
            }
            uint32_t reliability = ((uint32_t)msg[4] << 24) | ((uint32_t)msg[5] << 16) |
                                   ((uint32_t)msg[6] << 8) | (uint32_t)msg[7];
            sctp_ch_cfg_normalize(channel_type, &reliability);
            uint16_t label_len = (uint16_t)((uint16_t)msg[8] << 8 | msg[9]);
            uint16_t protocol_len = (uint16_t)((uint16_t)msg[10] << 8 | msg[11]);
            if ((size_t)label_len + protocol_len != datalen - 12) return;
            if (ch_get(conn, sid, CH_BIT_PEER_OPEN) || ch_get(conn, sid, CH_BIT_LOCAL_OPEN)) return;
            char *label = cwist_alloc((size_t)label_len + 1);
            if (!label) return;
            memcpy(label, msg + 12, label_len);
            label[label_len] = '\0';
            if (ch_set(conn, sid, CH_BIT_PEER_OPEN) != 0) {
                cwist_free(label);
                return;
            }
            if (sctp_ch_cfg_set(conn, sid, channel_type, reliability) != 0) {
                ch_clear(conn, sid, CH_BIT_PEER_OPEN);
                cwist_free(label);
                return;
            }
            int ack_rc = dcep_send(conn, sid, DCEP_ACK, NULL);
            if (ack_rc < 0) {
                (void)sctp_ch_cfg_set(conn, sid, DCEP_CH_TYPE_RELIABLE, 0);
                ch_clear(conn, sid, CH_BIT_PEER_OPEN);
                cwist_free(label);
                return;
            }
            if (ack_rc == 1 && !ch_get(conn, sid, CH_BIT_ACK_PENDING) &&
                ch_set(conn, sid, CH_BIT_ACK_PENDING) == 0) {
                conn->dcep_ack_pending++;
            }
            cwist_webrtc_conn_on_channel_open(conn, sid, label);
            cwist_free(label);
        }
        /* ACK (0x02): the channel we opened is confirmed; nothing to do. */
    } else if (ppid == PPID_BINARY) {
        cwist_webrtc_conn_on_message(conn, sid, msg, datalen, 0);
    } else if (ppid == PPID_STRING) {
        cwist_webrtc_conn_on_message(conn, sid, msg, datalen, 1);
    } else if ((ppid == PPID_BINARY_EMPTY || ppid == PPID_STRING_EMPTY) && datalen == 1 &&
               msg[0] == 0) {
        /* SCTP cannot carry a zero-length message: the 0x00 is padding. */
        cwist_webrtc_conn_on_message(conn, sid, msg, 0, ppid == PPID_STRING_EMPTY);
    }
}

/** @brief Socket options shared by the listening, connecting and accepted sockets.
 *  @note Caller must hold g_sctp_lock. */
static void sctp_apply_sockopts(struct socket *sock) {
    int on = 1;
    usrsctp_set_non_blocking(sock, 1);
    usrsctp_setsockopt(sock, IPPROTO_SCTP, SCTP_RECVRCVINFO, &on, sizeof(on));
    usrsctp_setsockopt(sock, IPPROTO_SCTP, SCTP_NODELAY, &on, sizeof(on));

    int fragment_interleave = 0;
    usrsctp_setsockopt(sock, IPPROTO_SCTP, SCTP_FRAGMENT_INTERLEAVE, &fragment_interleave,
                       sizeof(fragment_interleave));

    /* close() aborts instead of lingering in SHUTDOWN: no timer can fire for
     * the association after its conn is gone. */
    struct linger lg = {.l_onoff = 1, .l_linger = 0};
    usrsctp_setsockopt(sock, SOL_SOCKET, SO_LINGER, &lg, sizeof(lg));

    int buf = CWIST_SCTP_SOCKBUF;
    usrsctp_setsockopt(sock, SOL_SOCKET, SO_SNDBUF, &buf, sizeof(buf));
    usrsctp_setsockopt(sock, SOL_SOCKET, SO_RCVBUF, &buf, sizeof(buf));

    struct sctp_initmsg init;
    memset(&init, 0, sizeof(init));
    init.sinit_num_ostreams = CWIST_SCTP_STREAMS;
    init.sinit_max_instreams = CWIST_SCTP_STREAMS;
    usrsctp_setsockopt(sock, IPPROTO_SCTP, SCTP_INITMSG, &init, sizeof(init));

    /* Fixed path MTU: the DTLS link MTU is known and PMTU probes would only
     * get lost inside the tunnel. */
    struct sctp_paddrparams pp;
    memset(&pp, 0, sizeof(pp));
    pp.spp_assoc_id = SCTP_FUTURE_ASSOC;
    pp.spp_flags = SPP_PMTUD_DISABLE | SPP_HB_ENABLE;
    pp.spp_pathmtu = CWIST_SCTP_MTU;
    /* Heartbeats keep both directions talking well inside the 30 s liveness
     * window even when the peer sends no ICE consent checks. */
    pp.spp_hbinterval = CWIST_SCTP_HEARTBEAT_MS;
    usrsctp_setsockopt(sock, IPPROTO_SCTP, SCTP_PEER_ADDR_PARAMS, &pp, sizeof(pp));

    /* Association loss (abort, shutdown) arrives as a notification so the
     * conn is closed right away instead of waiting for the liveness timer. */
    struct sctp_event ev;
    memset(&ev, 0, sizeof(ev));
    ev.se_assoc_id = SCTP_ALL_ASSOC;
    ev.se_on = 1;
    ev.se_type = SCTP_ASSOC_CHANGE;
    usrsctp_setsockopt(sock, IPPROTO_SCTP, SCTP_EVENT, &ev, sizeof(ev));
}

int cwist_sctp_conn_open(struct cwist_webrtc_conn *conn) {
    cwist_sctp_global_init();
    pthread_mutex_lock(&g_sctp_lock);
    conn->sctp_sock = usrsctp_socket(AF_CONN, SOCK_STREAM, IPPROTO_SCTP, NULL, NULL, 0, NULL);
    if (!conn->sctp_sock) {
        pthread_mutex_unlock(&g_sctp_lock);
        return -1;
    }
    sctp_apply_sockopts(conn->sctp_sock);
    usrsctp_register_address(conn);

    uint16_t sctp_port = conn->sctp_port ? conn->sctp_port : CWIST_SCTP_PORT;
    struct sockaddr_conn local;
    memset(&local, 0, sizeof(local));
    local.sconn_family = AF_CONN;
    local.sconn_port = htons(sctp_port);
    local.sconn_addr = conn;
    if (usrsctp_bind(conn->sctp_sock, (struct sockaddr *)&local, sizeof(local)) < 0) goto fail;

    if (conn->is_server_role) {
        /* Passive side must accept the incoming SCTP association. */
        if (usrsctp_listen(conn->sctp_sock, 1) < 0) goto fail;
    } else {
        /* Active side initiates the SCTP association (sends the INIT). */
        struct sockaddr_conn remote = local;
        if (usrsctp_connect(conn->sctp_sock, (struct sockaddr *)&remote, sizeof(remote)) < 0 &&
            errno != EINPROGRESS)
            goto fail;
    }
    pthread_mutex_unlock(&g_sctp_lock);
    return 0;

fail:
    pthread_mutex_unlock(&g_sctp_lock);
    cwist_sctp_conn_close(conn);
    return -1;
}

void cwist_sctp_conn_close(struct cwist_webrtc_conn *conn) {
    if (!conn) return;
    sctp_ch_cfg_clear_conn(conn);
    pthread_mutex_lock(&g_sctp_lock);
    if (!conn->sctp_sock && !conn->sctp_acc) {
        pthread_mutex_unlock(&g_sctp_lock);
        return;
    }
    if (conn->sctp_acc) {
        usrsctp_close(conn->sctp_acc);
        conn->sctp_acc = NULL;
    }
    if (conn->sctp_sock) {
        usrsctp_close(conn->sctp_sock);
        conn->sctp_sock = NULL;
    }
    usrsctp_deregister_address(conn);
    pthread_mutex_unlock(&g_sctp_lock);
    cwist_free(conn->ch_bits);
    conn->ch_bits = NULL;
    conn->ch_bits_len = 0;
    conn->dcep_ack_pending = 0;
    cwist_free(conn->rx_partial);
    conn->rx_partial = NULL;
    conn->rx_partial_len = conn->rx_partial_cap = 0;
    conn->rx_partial_active = false;
}

void cwist_sctp_conn_input(struct cwist_webrtc_conn *conn, const uint8_t *data, size_t len) {
    pthread_mutex_lock(&g_sctp_lock);
    if (conn->sctp_sock || conn->sctp_acc) usrsctp_conninput(conn, data, len, 0);
    pthread_mutex_unlock(&g_sctp_lock);
}

int cwist_sctp_rx_partial_append(struct cwist_webrtc_conn *conn, uint16_t sid, uint32_t ppid,
                                 const uint8_t *data, size_t len) {
    if (conn->rx_partial_active && (conn->rx_partial_sid != sid || conn->rx_partial_ppid != ppid))
        return -1;
    if (len > CWIST_WEBRTC_MAX_MESSAGE - conn->rx_partial_len) return -1;
    size_t need = conn->rx_partial_len + len;
    if (need > conn->rx_partial_cap) {
        size_t cap = conn->rx_partial_cap ? conn->rx_partial_cap : 65536;
        while (cap < need) cap *= 2;
        uint8_t *buf = cwist_alloc(cap);
        if (!buf) return -1;
        if (cwist_full_gc_enabled()) cwist_gc_scope_disown(buf);
        if (conn->rx_partial_len) memcpy(buf, conn->rx_partial, conn->rx_partial_len);
        cwist_free(conn->rx_partial);
        conn->rx_partial = buf;
        conn->rx_partial_cap = cap;
    }
    if (!conn->rx_partial_active) {
        conn->rx_partial_sid = sid;
        conn->rx_partial_ppid = ppid;
        conn->rx_partial_active = true;
    }
    memcpy(conn->rx_partial + conn->rx_partial_len, data, len);
    conn->rx_partial_len = need;
    return 0;
}

int cwist_sctp_flush_pending_acks(struct cwist_webrtc_conn *conn) {
    if (!conn || conn->dcep_ack_pending == 0) return 0;
    uint32_t max_streams = conn->ch_bits_len * 2u;
    if (max_streams > CWIST_SCTP_STREAMS) max_streams = CWIST_SCTP_STREAMS;
    for (uint32_t sid = 0; sid < max_streams && conn->dcep_ack_pending > 0; sid++) {
        if (!ch_get(conn, (uint16_t)sid, CH_BIT_ACK_PENDING)) continue;
        int rc = dcep_send(conn, (uint16_t)sid, DCEP_ACK, NULL);
        if (rc == 1) return 1; /* Send buffer still full; retry later. */
        ch_clear(conn, (uint16_t)sid, CH_BIT_ACK_PENDING);
        conn->dcep_ack_pending--;
        if (rc < 0) return -1;
    }
    return 0;
}

int cwist_sctp_conn_drain(struct cwist_webrtc_conn *conn) {
    if (!conn->sctp_sock && !conn->sctp_acc) return 0;
    if (conn->is_server_role && !conn->sctp_acc) {
        pthread_mutex_lock(&g_sctp_lock);
        if (!conn->sctp_sock) {
            pthread_mutex_unlock(&g_sctp_lock);
            return 0;
        }
        conn->sctp_acc = usrsctp_accept(conn->sctp_sock, NULL, NULL);
        if (!conn->sctp_acc) {
            pthread_mutex_unlock(&g_sctp_lock);
            return 0;
        }
        sctp_apply_sockopts(conn->sctp_acc);
        /* One association per conn: the listener has done its job. */
        usrsctp_close(conn->sctp_sock);
        conn->sctp_sock = NULL;
        pthread_mutex_unlock(&g_sctp_lock);
    }
    struct socket *sock = sctp_data_sock(conn);
    if (!sock) return 0;
    (void)cwist_sctp_flush_pending_acks(conn);
    uint8_t *buf = conn->ctx->sctp_buf;
    for (;;) {
        struct sctp_rcvinfo rcv;
        socklen_t infolen = sizeof(rcv);
        unsigned int infotype = 0;
        int msg_flags = 0;
        struct sockaddr_conn from;
        socklen_t fromlen = sizeof(from);
        pthread_mutex_lock(&g_sctp_lock);
        sock = sctp_data_sock(conn);
        if (!sock) {
            pthread_mutex_unlock(&g_sctp_lock);
            return 0;
        }
        ssize_t n = usrsctp_recvv(sock, buf, CWIST_WEBRTC_MAX_MESSAGE, (struct sockaddr *)&from,
                                  &fromlen, &rcv, &infolen, &infotype, &msg_flags);
        int saved_errno = errno;
        pthread_mutex_unlock(&g_sctp_lock);
        if (n < 0) {
            if (saved_errno == EWOULDBLOCK || saved_errno == EAGAIN) {
                (void)cwist_sctp_flush_pending_acks(conn);
                return 0;
            }
            return -1;
        }
        if (n == 0) return -1; /* peer shut the association down */
        if (msg_flags & MSG_NOTIFICATION) {
            const union sctp_notification *note = (const union sctp_notification *)buf;
            if ((size_t)n >= sizeof(note->sn_header) &&
                note->sn_header.sn_type == SCTP_ASSOC_CHANGE &&
                (size_t)n >= sizeof(note->sn_assoc_change)) {
                uint16_t state = note->sn_assoc_change.sac_state;
                if (state == SCTP_COMM_LOST || state == SCTP_SHUTDOWN_COMP ||
                    state == SCTP_CANT_STR_ASSOC)
                    return -1;
            }
            continue;
        }
        if (infotype != SCTP_RECVV_RCVINFO || infolen < (socklen_t)sizeof(rcv)) continue;
        uint32_t ppid = ntohl(rcv.rcv_ppid);
        if (!(msg_flags & MSG_EOR)) {
            if (cwist_sctp_rx_partial_append(conn, rcv.rcv_sid, ppid, buf, (size_t)n) < 0)
                return -1;
            continue;
        }
        if (conn->rx_partial_active) {
            if (cwist_sctp_rx_partial_append(conn, rcv.rcv_sid, ppid, buf, (size_t)n) < 0)
                return -1;
            size_t total = conn->rx_partial_len;
            uint16_t sid = conn->rx_partial_sid;
            uint32_t partial_ppid = conn->rx_partial_ppid;
            conn->rx_partial_len = 0;
            conn->rx_partial_active = false;
            dispatch_message(conn, sid, partial_ppid, conn->rx_partial, total);
        } else {
            dispatch_message(conn, rcv.rcv_sid, ppid, buf, (size_t)n);
        }
        if (conn->close_requested || atomic_load(&conn->detached)) return 0;
    }
}

bool cwist_sctp_assoc_established(struct cwist_webrtc_conn *conn) {
    if (conn->is_server_role) return conn->sctp_acc != NULL;
    struct sctp_status status;
    socklen_t slen = sizeof(status);
    memset(&status, 0, sizeof(status));
    pthread_mutex_lock(&g_sctp_lock);
    if (!conn->sctp_sock) {
        pthread_mutex_unlock(&g_sctp_lock);
        return false;
    }
    int rc = usrsctp_getsockopt(conn->sctp_sock, IPPROTO_SCTP, SCTP_STATUS, &status, &slen);
    pthread_mutex_unlock(&g_sctp_lock);
    if (rc < 0) return false;
    return status.sstat_state == SCTP_ESTABLISHED;
}

int cwist_sctp_send(struct cwist_webrtc_conn *conn, uint16_t channel, const uint8_t *data,
                    size_t len, int is_string) {
    struct socket *sock = sctp_data_sock(conn);
    if (!sock || !conn->sctp_ready || channel >= CWIST_SCTP_STREAMS) return -1;
    int ack_rc = cwist_sctp_flush_pending_acks(conn);
    if (ack_rc != 0) return ack_rc;
    if (!ch_get(conn, channel, CH_BIT_PEER_OPEN) && !ch_get(conn, channel, CH_BIT_LOCAL_OPEN)) {
        /* Brand-new channel opened by us: announce it with DCEP OPEN. */
        char label[32];
        snprintf(label, sizeof(label), "dc%u", channel);
        int rc = dcep_send(conn, channel, DCEP_OPEN, label);
        if (rc != 0) return rc;
        if (ch_set(conn, channel, CH_BIT_LOCAL_OPEN) < 0) return -1;
    }
    struct sctp_sendv_spa spa;
    memset(&spa, 0, sizeof(spa));
    spa.sendv_flags = SCTP_SEND_SNDINFO_VALID;
    spa.sendv_sndinfo.snd_sid = channel;
    static const uint8_t empty_pad = 0;
    if (len == 0) {
        /* RFC 8831 section 6.6: an empty message is one byte with an
         * "empty" PPID. */
        spa.sendv_sndinfo.snd_ppid = htonl(is_string ? PPID_STRING_EMPTY : PPID_BINARY_EMPTY);
        data = &empty_pad;
        len = 1;
    } else {
        spa.sendv_sndinfo.snd_ppid = htonl(is_string ? PPID_STRING : PPID_BINARY);
    }
    uint8_t ch_type = DCEP_CH_TYPE_RELIABLE;
    uint32_t ch_rel = 0;
    sctp_ch_cfg_get(conn, channel, &ch_type, &ch_rel);
    pthread_mutex_lock(&g_sctp_lock);
    if (ch_type & DCEP_CH_TYPE_UNORDERED_BIT) {
        spa.sendv_sndinfo.snd_flags |= SCTP_UNORDERED;
    }
    uint8_t rel_mode = ch_type & DCEP_CH_TYPE_RELIABILITY_MASK;
    if (rel_mode == DCEP_CH_TYPE_REXMIT) {
        spa.sendv_flags |= SCTP_SEND_PRINFO_VALID;
        spa.sendv_prinfo.pr_policy = SCTP_PR_SCTP_RTX;
        spa.sendv_prinfo.pr_value = ch_rel;
    } else if (rel_mode == DCEP_CH_TYPE_TIMED) {
        spa.sendv_flags |= SCTP_SEND_PRINFO_VALID;
        spa.sendv_prinfo.pr_policy = SCTP_PR_SCTP_TTL;
        spa.sendv_prinfo.pr_value = ch_rel;
    }
    sock = sctp_data_sock(conn);
    if (!sock) {
        pthread_mutex_unlock(&g_sctp_lock);
        return -1;
    }
    ssize_t rc =
        usrsctp_sendv(sock, data, len, NULL, 0, &spa, sizeof(spa), SCTP_SENDV_SPA, 0);
    int saved_errno = errno;
    pthread_mutex_unlock(&g_sctp_lock);
    if (rc >= 0) return 0;
    return (saved_errno == EWOULDBLOCK || saved_errno == EAGAIN) ? 1 : -1;
}
