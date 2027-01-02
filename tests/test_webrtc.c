#include <ctype.h>
/** @file test_webrtc.c
 * @brief End-to-end WebRTC DataChannel tests over UDP loopback.
 *
 * Drives full ICE + DTLS + SCTP exchanges between in-process cwist webrtc
 * contexts (an answering ICE-lite endpoint and an offering peer built on the
 * internal client role) and checks:
 *   - STUN and SDP building blocks,
 *   - ping/pong in both directions, channel-open notification,
 *   - a message near the 256 KiB limit (SCTP partial delivery reassembly)
 *     and rejection of one over it,
 *   - the 4 MiB send-queue cap while SCTP is not up,
 *   - close from a foreign thread reaching the peer's close handler,
 *   - a ctx attached to a caller-run reactor (cwist_webrtc_ctx_new_on) and
 *     freed from another thread.
 */
#include <cwist/net/webrtc.h>
#include <cwist/sys/io/reactor.h>

#include "../src/net/webrtc/webrtc_internal.h"

#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <openssl/x509.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <usrsctp.h>

#define BIG_LEN 200000

typedef struct test_peer {
    atomic_int got_ping;
    atomic_int got_pong;
    atomic_int got_channel;
    atomic_int got_big;
    atomic_int got_text;       /* "hi" received as a string */
    atomic_int got_empty_text; /* empty string */
    atomic_int got_empty_bin;  /* empty binary */
    atomic_int closed;
    char label[64];
} test_peer;

static uint64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ull + (uint64_t)ts.tv_nsec / 1000000ull;
}

/* Wait until *flag reaches want, up to timeout_ms. */
static int wait_flag(atomic_int *flag, int want, int timeout_ms) {
    uint64_t end = now_ms() + (uint64_t)timeout_ms;
    while (atomic_load(flag) < want) {
        if (now_ms() > end) return -1;
        usleep(1000);
    }
    return 0;
}

static int big_payload_ok(const uint8_t *data, size_t len) {
    if (len != BIG_LEN) return 0;
    for (size_t i = 0; i < len; i++) {
        if (data[i] != (uint8_t)(i * 31u)) return 0;
    }
    return 1;
}

/* Track string/empty messages; echo them back with the same type. */
static int note_typed(test_peer *p, cwist_webrtc_conn *conn, uint16_t channel, const uint8_t *data,
                      size_t len, cwist_webrtc_data_type type, int echo) {
    if (len == 0) {
        atomic_fetch_add(type == CWIST_WEBRTC_DATA_STRING ? &p->got_empty_text : &p->got_empty_bin,
                         1);
    } else if (len == 2 && memcmp(data, "hi", 2) == 0 && type == CWIST_WEBRTC_DATA_STRING) {
        atomic_fetch_add(&p->got_text, 1);
    } else {
        return 0;
    }
    if (echo) assert(cwist_webrtc_conn_send(conn, channel, data, len, type) == 0);
    return 1;
}

static void server_on_message(cwist_webrtc_conn *conn, uint16_t channel, const uint8_t *data,
                              size_t len, cwist_webrtc_data_type type, void *user) {
    test_peer *p = user;
    if (note_typed(p, conn, channel, data, len, type, 1)) return;
    if (len == 4 && memcmp(data, "ping", 4) == 0) {
        atomic_fetch_add(&p->got_ping, 1);
        /* Reply on the same channel from inside the callback (owner path). */
        assert(cwist_webrtc_conn_send(conn, channel, (const uint8_t *)"pong", 4,
                                      CWIST_WEBRTC_DATA_BINARY) == 0);
    } else if (big_payload_ok(data, len)) {
        atomic_fetch_add(&p->got_big, 1);
        /* Echo the big message back: exercises the owner-side queue. */
        assert(cwist_webrtc_conn_send(conn, channel, data, len, CWIST_WEBRTC_DATA_BINARY) == 0);
    }
}

static void client_on_message(cwist_webrtc_conn *conn, uint16_t channel, const uint8_t *data,
                              size_t len, cwist_webrtc_data_type type, void *user) {
    test_peer *p = user;
    if (note_typed(p, conn, channel, data, len, type, 0)) return;
    if (len == 4 && memcmp(data, "pong", 4) == 0)
        atomic_fetch_add(&p->got_pong, 1);
    else if (big_payload_ok(data, len))
        atomic_fetch_add(&p->got_big, 1);
}

static void peer_on_channel(cwist_webrtc_conn *conn, uint16_t channel, const char *label,
                            void *user) {
    test_peer *p = user;
    (void)conn;
    (void)channel;
    snprintf(p->label, sizeof(p->label), "%s", label);
    atomic_store(&p->got_channel, 1);
}

static void peer_on_close(cwist_webrtc_conn *conn, void *user) {
    test_peer *p = user;
    (void)conn;
    atomic_fetch_add(&p->closed, 1);
}

/* Answer an offer on @p server and dial it from @p client.  The offer carries
 * the client ctx's real ICE credentials, as a browser's would, so the server
 * adopts the conn it parked for the offer. */
static cwist_webrtc_conn *dial_with_fingerprint(cwist_webrtc_ctx *server, cwist_webrtc_ctx *client,
                                                const char *fingerprint) {
    char offer[1024];
    assert(cwist_sdp_write_offer(offer, sizeof(offer), cwist_webrtc_ctx_fingerprint(client),
                                 client->ice_ufrag, client->ice_pwd, "0") == 0);
    char answer[2048];
    assert(cwist_webrtc_handle_offer(server, offer, answer, sizeof(answer)) == 0);
    assert(strstr(answer, "a=ice-lite") != NULL);
    assert(strstr(answer, "a=setup:passive") != NULL);
    assert(strstr(answer, "webrtc-datachannel") != NULL);
    assert(strstr(answer, "a=candidate:") != NULL);
    cwist_sdp_info ans;
    assert(cwist_sdp_parse(answer, strlen(answer), &ans) == 0);

    struct sockaddr_in remote;
    memset(&remote, 0, sizeof(remote));
    remote.sin_family = AF_INET;
    remote.sin_port = htons(cwist_webrtc_ctx_port(server));
    remote.sin_addr.s_addr = htonl(0x7F000001);
    cwist_webrtc_conn *conn =
        cwist_webrtc_connect(client, &remote, ans.ice_ufrag, ans.ice_pwd, fingerprint);
    assert(conn != NULL);
    return conn;
}

static cwist_webrtc_conn *dial(cwist_webrtc_ctx *server, cwist_webrtc_ctx *client) {
    return dial_with_fingerprint(server, client, cwist_webrtc_ctx_fingerprint(server));
}

typedef struct {
    cwist_reactor_post_t post;
    cwist_webrtc_ctx *ctx;
    atomic_int done;
    int parked;
    uint32_t nconns;
} table_probe;

static void table_probe_cb(void *arg) {
    table_probe *p = arg;
    p->parked = 0;
    for (cwist_webrtc_conn *c = p->ctx->parked; c; c = c->hnext) p->parked++;
    p->nconns = p->ctx->nconns;
    atomic_store(&p->done, 1);
}

/* Read the server's connection table on its reactor thread. */
static void probe_table(cwist_webrtc_ctx *ctx, int *parked, uint32_t *nconns) {
    table_probe p = {.ctx = ctx};
    p.post.cb = table_probe_cb;
    p.post.ctx = &p;
    assert(cwist_reactor_post(ctx->reactor, &p.post));
    assert(wait_flag(&p.done, 1, 5000) == 0);
    *parked = p.parked;
    *nconns = p.nconns;
}

typedef struct {
    atomic_int *start;
    int rc;
} crc_init_probe;

static void *crc_init_worker(void *arg) {
    crc_init_probe *probe = arg;
    while (!atomic_load(probe->start)) sched_yield();
    uint8_t req[128];
    uint8_t txid[12] = {0};
    int len = cwist_ice_stun_build_request(req, sizeof(req), txid, "", UINT64_C(0x0102030405060708));
    if (len < 0) {
        probe->rc = -1;
        return NULL;
    }
    len = cwist_ice_stun_sign_request(req, sizeof(req), (size_t)len, "testpassword0123456789");
    probe->rc =
        len > 0 && cwist_ice_stun_validate_request(req, (size_t)len, "testpassword0123456789") == 1
            ? 0
            : -1;
    return NULL;
}

static void test_concurrent_crc_init(void) {
    enum { THREAD_COUNT = 8 };
    pthread_t threads[THREAD_COUNT];
    crc_init_probe probes[THREAD_COUNT];
    atomic_int start = 0;
    for (size_t i = 0; i < THREAD_COUNT; i++) {
        probes[i] = (crc_init_probe){.start = &start, .rc = -1};
        assert(pthread_create(&threads[i], NULL, crc_init_worker, &probes[i]) == 0);
    }
    atomic_store(&start, 1);
    for (size_t i = 0; i < THREAD_COUNT; i++) {
        assert(pthread_join(threads[i], NULL) == 0);
        assert(probes[i].rc == 0);
    }
}

static void unit_checks(void) {
    test_concurrent_crc_init();

    /* ICE/STUN: build, sign, validate, respond. */
    {
        uint8_t req[512];
        uint8_t txid[12];
        memset(txid, 0xAB, sizeof(txid));
        int len = cwist_ice_stun_build_request(req, sizeof(req), txid, "rfrag:lfrag",
                                               UINT64_C(0x0102030405060708));
        assert(len > 0);
        static const uint8_t expected_tie[] = {1, 2, 3, 4, 5, 6, 7, 8};
        assert(memcmp(req + 40, expected_tie, sizeof(expected_tie)) == 0);
        assert(cwist_ice_stun_validate_request(req, (size_t)len, "testpassword0123456789") == 0);
        len = cwist_ice_stun_sign_request(req, sizeof(req), (size_t)len, "testpassword0123456789");
        assert(len > 0);
        assert(cwist_ice_stun_is_message(req, (size_t)len));
        assert(cwist_ice_stun_is_binding_request(req, (size_t)len));
        assert(cwist_ice_stun_has_use_candidate(req, (size_t)len));
        assert(cwist_ice_stun_validate_request(req, (size_t)len, "testpassword0123456789") == 1);
        assert(cwist_ice_stun_validate_request(req, (size_t)len, "wrongpassword000000000") == 0);
        char validated[16];
        assert(cwist_ice_stun_validate_username(req, (size_t)len, "rfrag", validated,
                                                sizeof(validated)) == 0);
        assert(strcmp(validated, "lfrag") == 0);
        assert(cwist_ice_stun_validate_username(req, (size_t)len, "lfrag", validated,
                                                sizeof(validated)) == -1);

        uint8_t injected[512];
        memcpy(injected, req, 44);
        memmove(injected + 32, injected + 36, 8);
        memset(injected + 36, 0, 4);
        injected[2] = 0;
        injected[3] = 20;
        int injected_len =
            cwist_ice_stun_sign_request(injected, sizeof(injected), 40, "testpassword0123456789");
        assert(injected_len > 8);
        /* Strip trailing FINGERPRINT so we test an MI-only packet with an
         * unauthenticated USE-CANDIDATE appended after MESSAGE-INTEGRITY. */
        injected_len -= 8;
        memset(injected + injected_len, 0, 4);
        injected[injected_len + 1] = 0x25;
        injected_len += 4;
        uint16_t body_len = (uint16_t)(injected_len - 20);
        injected[2] = (uint8_t)(body_len >> 8);
        injected[3] = (uint8_t)body_len;
        assert(cwist_ice_stun_validate_request(injected, (size_t)injected_len,
                                               "testpassword0123456789") == 1);
        assert(!cwist_ice_stun_has_use_candidate(injected, (size_t)injected_len));

        /* STUN FINGERPRINT (0x8028) validation: corrupted CRC, trailing attr
         * after FINGERPRINT, and bad FINGERPRINT length must all be rejected. */
        {
            uint8_t bad_fp[512];
            memcpy(bad_fp, req, (size_t)len);
            bad_fp[len - 1] ^= 0x01;
            assert(cwist_ice_stun_validate_request(bad_fp, (size_t)len,
                                                   "testpassword0123456789") == 0);

            /* Appending an attribute after FINGERPRINT violates RFC 5389 §15.5. */
            memcpy(bad_fp, req, (size_t)len);
            memset(bad_fp + len, 0, 4);
            bad_fp[len + 1] = 0x25;
            size_t bad_fp_len = (size_t)len + 4;
            uint16_t bad_fp_body = (uint16_t)(bad_fp_len - 20);
            bad_fp[2] = (uint8_t)(bad_fp_body >> 8);
            bad_fp[3] = (uint8_t)bad_fp_body;
            assert(cwist_ice_stun_validate_request(bad_fp, bad_fp_len,
                                                   "testpassword0123456789") == 0);

            /* FINGERPRINT with wrong length (8 instead of 4) must be rejected. */
            memcpy(bad_fp, req, (size_t)len);
            bad_fp[len - 6] = 8;
            memset(bad_fp + len, 0, 4);
            bad_fp_len = (size_t)len + 4;
            bad_fp_body = (uint16_t)(bad_fp_len - 20);
            bad_fp[2] = (uint8_t)(bad_fp_body >> 8);
            bad_fp[3] = (uint8_t)bad_fp_body;
            assert(cwist_ice_stun_validate_request(bad_fp, bad_fp_len,
                                                   "testpassword0123456789") == 0);
        }

        /* Exercise every mismatch position across the 20-byte HMAC (Issue #747) */
        size_t mi_pos = 0;
        for (size_t off = 20; off + 24 <= (size_t)len;) {
            uint16_t atype = (uint16_t)((req[off] << 8) | req[off + 1]);
            uint16_t alen = (uint16_t)((req[off + 2] << 8) | req[off + 3]);
            if (atype == 0x0008 && alen == 20) {
                mi_pos = off + 4;
                break;
            }
            off += 4 + ((alen + 3) & ~3);
        }
        assert(mi_pos > 0);
        for (size_t byte_idx = 0; byte_idx < 20; byte_idx++) {
            req[mi_pos + byte_idx] ^= 0x5A;
            assert(cwist_ice_stun_validate_request(req, (size_t)len, "testpassword0123456789") ==
                   0);
            req[mi_pos + byte_idx] ^= 0x5A;
        }
        assert(cwist_ice_stun_validate_request(req, (size_t)len, "testpassword0123456789") == 1);

        uint8_t truncated[19] = {0};
        assert(cwist_ice_stun_sign_request(truncated, sizeof(truncated), 0,
                                           "testpassword0123456789") == -1);
        assert(cwist_ice_stun_sign_request(truncated, sizeof(truncated), sizeof(truncated),
                                           "testpassword0123456789") == -1);
        assert(cwist_ice_stun_sign_request(req, 19, (size_t)len, "testpassword0123456789") == -1);

        char rfrag[64];
        /* USERNAME is "<recipient>:<sender>"; the sender's ufrag comes back. */
        assert(cwist_ice_stun_get_remote_ufrag(req, (size_t)len, rfrag, sizeof(rfrag)) == 0);
        assert(strcmp(rfrag, "lfrag") == 0);

        struct sockaddr_in mapped;
        memset(&mapped, 0, sizeof(mapped));
        mapped.sin_family = AF_INET;
        mapped.sin_port = htons(54321);
        mapped.sin_addr.s_addr = htonl(0x7F000001);
        uint8_t resp[512];
        int rlen = cwist_ice_stun_build_response(resp, sizeof(resp), req, (size_t)len, &mapped,
                                                 "testpassword0123456789");
        assert(rlen > 0);
        struct sockaddr_in parsed;
        assert(cwist_ice_stun_parse_response(resp, (size_t)rlen, txid, "testpassword0123456789",
                                             &parsed) == 1);
        assert(parsed.sin_port == htons(54321));
        assert(parsed.sin_addr.s_addr == htonl(0x7F000001));

        /* RFC 8489 section 14.2: X-Port is the port XORed with the most
         * significant 16 bits of the magic cookie (0x2112).  RFC 5769
         * section 2.2 vector: 192.0.2.1:32853 encodes as port a1 47 and
         * address e1 12 a6 43.  A round trip alone cannot catch a wrong
         * mask, because the encoder and the decoder share it. */
        struct sockaddr_in vector;
        memset(&vector, 0, sizeof(vector));
        vector.sin_family = AF_INET;
        vector.sin_port = htons(32853);
        vector.sin_addr.s_addr = htonl(0xC0000201);
        uint8_t vector_resp[512];
        int vlen = cwist_ice_stun_build_response(vector_resp, sizeof(vector_resp), req,
                                                 (size_t)len, &vector, "testpassword0123456789");
        assert(vlen >= 32);
        static const uint8_t xor_mapped_vector[12] = {0x00, 0x20, 0x00, 0x08, 0x00, 0x01,
                                                      0xa1, 0x47, 0xe1, 0x12, 0xa6, 0x43};
        assert(memcmp(vector_resp + 20, xor_mapped_vector, sizeof(xor_mapped_vector)) == 0);
        struct sockaddr_in vector_parsed;
        assert(cwist_ice_stun_parse_response(vector_resp, (size_t)vlen, txid,
                                             "testpassword0123456789", &vector_parsed) == 1);
        assert(vector_parsed.sin_port == htons(32853));
        assert(vector_parsed.sin_addr.s_addr == htonl(0xC0000201));

        /* Corrupted FINGERPRINT on a STUN Binding response must be rejected. */
        {
            uint8_t bad_resp[512];
            memcpy(bad_resp, resp, (size_t)rlen);
            bad_resp[rlen - 1] ^= 0x80;
            struct sockaddr_in bad_parsed;
            assert(cwist_ice_stun_parse_response(bad_resp, (size_t)rlen, txid,
                                                 "testpassword0123456789", &bad_parsed) == 0);
        }

        uint8_t trailing_req[512];
        size_t req_no_fp = (size_t)len - 8;
        memcpy(trailing_req, req, req_no_fp);
        trailing_req[req_no_fp] = 0x00;
        trailing_req[req_no_fp + 1] = 0x06;
        trailing_req[req_no_fp + 2] = 0x00;
        trailing_req[req_no_fp + 3] = 0x03;
        memcpy(trailing_req + req_no_fp + 4, "r:x", 3);
        trailing_req[req_no_fp + 7] = 0;
        size_t trailing_req_len = req_no_fp + 8;
        uint16_t trailing_body = (uint16_t)(trailing_req_len - 20);
        trailing_req[2] = (uint8_t)(trailing_body >> 8);
        trailing_req[3] = (uint8_t)trailing_body;
        assert(cwist_ice_stun_validate_request(trailing_req, trailing_req_len,
                                               "testpassword0123456789") == 1);
        assert(cwist_ice_stun_get_remote_ufrag(trailing_req, trailing_req_len, rfrag,
                                               sizeof(rfrag)) == 0);
        assert(strcmp(rfrag, "lfrag") == 0);

        uint8_t trailing_resp[512];
        size_t resp_no_fp = (size_t)rlen - 8;
        memcpy(trailing_resp, resp, resp_no_fp);
        trailing_resp[resp_no_fp] = 0x00;
        trailing_resp[resp_no_fp + 1] = 0x20;
        trailing_resp[resp_no_fp + 2] = 0x00;
        trailing_resp[resp_no_fp + 3] = 0x08;
        trailing_resp[resp_no_fp + 4] = 0x00;
        trailing_resp[resp_no_fp + 5] = 0x01;
        trailing_resp[resp_no_fp + 6] = 0x00;
        trailing_resp[resp_no_fp + 7] = 0x00;
        memset(trailing_resp + resp_no_fp + 8, 0, 4);
        size_t trailing_resp_len = resp_no_fp + 12;
        trailing_body = (uint16_t)(trailing_resp_len - 20);
        trailing_resp[2] = (uint8_t)(trailing_body >> 8);
        trailing_resp[3] = (uint8_t)trailing_body;
        memset(&parsed, 0, sizeof(parsed));
        assert(cwist_ice_stun_parse_response(trailing_resp, trailing_resp_len, txid,
                                             "testpassword0123456789", &parsed) == 1);
        assert(parsed.sin_port == htons(54321));
        assert(parsed.sin_addr.s_addr == htonl(0x7F000001));

        uint8_t *oversized = calloc(1, 65560);
        assert(oversized);
        assert(cwist_ice_stun_sign_request(oversized, 65560, 20 + 65508,
                                           "testpassword0123456789") == -1);
        free(oversized);

        uint8_t truncated_req[19] = {0};
        assert(cwist_ice_stun_build_response(resp, sizeof(resp), truncated_req,
                                             sizeof(truncated_req), &mapped,
                                             "testpassword0123456789") == -1);

        uint8_t short_msg[20];
        memcpy(short_msg, req, sizeof(short_msg));
        short_msg[2] = 0xFF;
        short_msg[3] = 0xFF;
        assert(cwist_ice_stun_validate_request(short_msg, sizeof(short_msg),
                                               "testpassword0123456789") == 0);

        uint8_t bad_ufrag[24] = {0};
        memcpy(bad_ufrag, req, sizeof(short_msg));
        bad_ufrag[2] = 0xFF;
        bad_ufrag[3] = 0xFF;
        bad_ufrag[20] = 0x00;
        bad_ufrag[21] = 0x06;
        bad_ufrag[23] = 0x04;
        assert(cwist_ice_stun_get_remote_ufrag(bad_ufrag, sizeof(bad_ufrag), rfrag,
                                               sizeof(rfrag)) == -1);
        assert(cwist_ice_stun_get_remote_ufrag(req, (size_t)len, rfrag, 0) == -1);

        char long_username[513];
        memset(long_username, 'u', sizeof(long_username) - 1);
        long_username[sizeof(long_username) - 1] = '\0';
        assert(cwist_ice_stun_build_request(req, sizeof(req), txid, long_username,
                                            UINT64_C(0x0102030405060708)) == -1);
        assert(cwist_ice_stun_build_request(req, sizeof(short_msg), txid, "rfrag:lfrag",
                                            UINT64_C(0x0102030405060708)) == -1);
    }

    /* ICE credentials: normal output and zero-capacity calls. */
    {
        char ufrag[9];
        char pwd[33];
        cwist_ice_random_creds(ufrag, sizeof(ufrag), pwd, sizeof(pwd));
        assert(strlen(ufrag) == 8);
        assert(strlen(pwd) == 32);
        /* Every character is an ice-char, and the second half of the
         * password is not a copy of the first (#969). Equal halves from
         * independent bytes have probability 2^-96. */
        for (size_t i = 0; i < 32; i++)
            assert(isalnum((unsigned char)pwd[i]) || pwd[i] == '+' || pwd[i] == '/');
        for (size_t i = 0; i < 8; i++)
            assert(isalnum((unsigned char)ufrag[i]) || ufrag[i] == '+' || ufrag[i] == '/');
        assert(memcmp(pwd, pwd + 16, 16) != 0);

        char zero_ufrag = 'u';
        char zero_pwd = 'p';
        cwist_ice_random_creds(&zero_ufrag, 0, &zero_pwd, 0);
        assert(zero_ufrag == 'u');
        assert(zero_pwd == 'p');
        cwist_ice_random_creds(NULL, 0, NULL, 0);
    }

    /* SDP. */
    {
        char offer[1024];
        assert(cwist_sdp_write_offer(offer, sizeof(offer),
                                     "AA:BB:CC:DD:EE:FF:00:11:22:33:44:55:66:77:88:99:"
                                     "AA:BB:CC:DD:EE:FF:00:11:22:33:44:55:66:77:88:99",
                                     "offrfrag", "offpassword0123456789012", "0") == 0);
        cwist_sdp_info info;
        assert(cwist_sdp_parse(offer, strlen(offer), &info) == 0);
        assert(strcmp(info.ice_ufrag, "offrfrag") == 0);
        assert(strcmp(info.ice_pwd, "offpassword0123456789012") == 0);
        assert(strcmp(info.setup, "active") == 0);
        assert(info.has_lite == 0);

        static const char no_final_crlf[] =
            "v=0\r\no=- 1 2 IN IP4 127.0.0.1\r\ns=-\r\nt=0 0\r\n"
            "m=application 9 UDP/DTLS/SCTP webrtc-datachannel\r\n"
            "a=fingerprint:sha-256 AA\r\n"
            "a=ice-ufrag:ufrag\r\na=ice-pwd:password\r\na=setup:active\r\na=sctp-port:5000";
        char input[sizeof(no_final_crlf) - 1];
        memcpy(input, no_final_crlf, sizeof(input));
        assert(cwist_sdp_parse(input, sizeof(input), &info) == 0);
        assert(strcmp(info.ice_ufrag, "ufrag") == 0);
        assert(strcmp(info.ice_pwd, "password") == 0);

        static const char missing_fp[] =
            "v=0\r\no=- 1 2 IN IP4 127.0.0.1\r\ns=-\r\nt=0 0\r\n"
            "m=application 9 UDP/DTLS/SCTP webrtc-datachannel\r\n"
            "a=ice-ufrag:ufrag\r\na=ice-pwd:password\r\na=setup:active\r\na=sctp-port:5000\r\n";
        assert(cwist_sdp_parse(missing_fp, sizeof(missing_fp) - 1, &info) == -1);

        static const char zero_port[] =
            "v=0\r\no=- 1 2 IN IP4 127.0.0.1\r\ns=-\r\nt=0 0\r\n"
            "m=application 0 UDP/DTLS/SCTP webrtc-datachannel\r\n"
            "a=fingerprint:sha-256 AA\r\n"
            "a=ice-ufrag:ufrag\r\na=ice-pwd:password\r\na=setup:active\r\na=sctp-port:5000\r\n";
        assert(cwist_sdp_parse(zero_port, sizeof(zero_port) - 1, &info) == -1);

        static const char ufrag_line[] = "a=ice-ufrag:ufrag\r\n";
        char long_line[640];
        memset(long_line, 'x', sizeof(long_line));
        memcpy(long_line, ufrag_line, sizeof(ufrag_line) - 1);
        memcpy(long_line + sizeof(ufrag_line) - 1 + 511, "a=ice-pwd:embedded", 18);
        assert(cwist_sdp_parse(long_line, sizeof(long_line), &info) == -1);

        char max_ufrag[CWIST_WEBRTC_ICE_CREDENTIAL_CAP];
        char max_pwd[CWIST_WEBRTC_ICE_CREDENTIAL_CAP];
        memset(max_ufrag, 'u', CWIST_WEBRTC_ICE_CREDENTIAL_MAX);
        memset(max_pwd, 'p', CWIST_WEBRTC_ICE_CREDENTIAL_MAX);
        max_ufrag[CWIST_WEBRTC_ICE_CREDENTIAL_MAX] = '\0';
        max_pwd[CWIST_WEBRTC_ICE_CREDENTIAL_MAX] = '\0';
        char max_sdp[1024];
        int sdp_len = snprintf(max_sdp, sizeof(max_sdp),
                               "v=0\r\no=- 1 2 IN IP4 127.0.0.1\r\ns=-\r\nt=0 0\r\n"
                               "m=application 9 UDP/DTLS/SCTP webrtc-datachannel\r\n"
                               "a=fingerprint:sha-256 AA\r\n"
                               "a=ice-ufrag:%s\r\na=ice-pwd:%s\r\na=setup:active\r\na=sctp-port:5000\r\n",
                               max_ufrag, max_pwd);
        assert(sdp_len > 0 && (size_t)sdp_len < sizeof(max_sdp));
        assert(cwist_sdp_parse(max_sdp, (size_t)sdp_len, &info) == 0);
        assert(strcmp(info.ice_ufrag, max_ufrag) == 0);
        assert(strcmp(info.ice_pwd, max_pwd) == 0);

        char over_pwd[CWIST_WEBRTC_ICE_CREDENTIAL_CAP + 1];
        memset(over_pwd, 'p', CWIST_WEBRTC_ICE_CREDENTIAL_MAX + 1);
        over_pwd[CWIST_WEBRTC_ICE_CREDENTIAL_MAX + 1] = '\0';
        sdp_len = snprintf(max_sdp, sizeof(max_sdp),
                           "v=0\r\no=- 1 2 IN IP4 127.0.0.1\r\ns=-\r\nt=0 0\r\n"
                           "m=application 9 UDP/DTLS/SCTP webrtc-datachannel\r\n"
                           "a=fingerprint:sha-256 AA\r\n"
                           "a=ice-ufrag:ufrag\r\na=ice-pwd:%s\r\na=setup:active\r\na=sctp-port:5000\r\n",
                           over_pwd);
        assert(sdp_len > 0 && (size_t)sdp_len < sizeof(max_sdp));
        assert(cwist_sdp_parse(max_sdp, (size_t)sdp_len, &info) == -1);
        assert(cwist_sdp_parse(NULL, 0, &info) == -1);
        assert(cwist_sdp_parse(max_sdp, 0, NULL) == -1);
    }

    /* Multi-section offers preserve m-line order and negotiate one data channel. */
    {
        static const char offer[] = "v=0\r\n"
                                    "o=- 1234 2 IN IP4 192.0.2.1\r\n"
                                    "s=-\r\n"
                                    "t=0 0\r\n"
                                    "a=group:BUNDLE audio video data\r\n"
                                    "a=ice-ufrag:sessionu\r\n"
                                    "a=ice-pwd:sessionpassword\r\n"
                                    "a=fingerprint:sha-256 DD\r\n"
                                    "m=audio 49170 RTP/AVP 0\r\n"
                                    "a=mid:audio\r\n"
                                    "a=ice-ufrag:remoteu\r\n"
                                    "a=ice-pwd:remotepassword\r\n"
                                    "a=fingerprint:sha-512 AA\r\n"
                                    "a=fingerprint:SHA-256 BB\r\n"
                                    "m=video 51372 RTP/AVP 99\r\n"
                                    "a=mid:video\r\n"
                                    "m=application 9 UDP/DTLS/SCTP webrtc-datachannel\r\n"
                                    "a=mid:data\r\n"
                                    "a=setup:passive\r\n"
                                    "a=sctp-port:5000\r\n"
                                    "m=audio 49171 RTP/AVP 0\r\n"
                                    "a=mid:late\r\n"
                                    "a=ice-ufrag:evilu\r\n"
                                    "a=ice-pwd:evilpassword\r\n"
                                    "a=fingerprint:sha-256 EVIL\r\n"
                                    "a=setup:active\r\n";
        cwist_sdp_info info;
        assert(cwist_sdp_parse(offer, sizeof(offer) - 1, &info) == 0);
        assert(info.section_count == 4);
        assert(strcmp(info.sections[0].mid, "audio") == 0);
        assert(strcmp(info.sections[1].mid, "video") == 0);
        assert(strcmp(info.sections[2].mid, "data") == 0);
        assert(strcmp(info.sections[3].mid, "late") == 0);
        assert(strcmp(info.ice_ufrag, "sessionu") == 0);
        assert(strcmp(info.ice_pwd, "sessionpassword") == 0);
        assert(strcmp(info.fingerprint, "DD") == 0);
        assert(strcmp(info.setup, "passive") == 0);
        assert(strcmp(info.sections[3].ice_ufrag, "evilu") == 0);

        char answer[4096];
        assert(cwist_sdp_write_answer_for_offer(answer, sizeof(answer), "CC", "localu",
                                                "localpassword", &info, "127.0.0.1", 5000) == 0);
        /* Rejected sections stay out of BUNDLE and carry c= (#993). */
        assert(strstr(answer, "a=group:BUNDLE data\r\n") != NULL);
        char *audio = strstr(answer, "m=audio 0 RTP/AVP 0\r\nc=IN IP4 0.0.0.0\r\n");
        char *video = strstr(answer, "m=video 0 RTP/AVP 99\r\nc=IN IP4 0.0.0.0\r\n");
        char *data = strstr(answer, "m=application 9 UDP/DTLS/SCTP webrtc-datachannel\r\n");
        assert(audio && video && data && audio < video && video < data);
        assert(strstr(answer, "a=setup:active\r\n") != NULL);
        assert(strstr(answer, "a=fingerprint:sha-256 CC\r\n") != NULL);
        assert(strstr(answer, "a=ice-lite\r\n") != NULL);
    }

    /* Port zero on another section is a stopped (RFC 3264 section 8.2) or
     * bundle-only (RFC 9143 section 6) stream; it is answered as rejected. */
    {
        static const char head[] = "v=0\r\no=- 1 2 IN IP4 127.0.0.1\r\ns=-\r\nt=0 0\r\n"
                                   "a=group:BUNDLE 0 1 2\r\n"
                                   "m=video 9 UDP/TLS/RTP/SAVPF 96\r\na=mid:0\r\n"
                                   "m=video 0 UDP/TLS/RTP/SAVPF 96\r\na=mid:1\r\n"
                                   "a=bundle-only\r\n";
        static const char tail[] = "a=mid:2\r\na=fingerprint:sha-256 AA\r\n"
                                   "a=ice-ufrag:ufrag\r\na=ice-pwd:password\r\n"
                                   "a=setup:actpass\r\na=sctp-port:5000\r\n";
        char offer[1024], answer[2048];
        cwist_sdp_info info;
        int n = snprintf(offer, sizeof(offer),
                         "%sm=application 9 UDP/DTLS/SCTP webrtc-datachannel\r\n%s", head, tail);
        assert(cwist_sdp_parse(offer, (size_t)n, &info) == 0);
        assert(info.section_count == 3 && strcmp(info.mid, "2") == 0);
        assert(cwist_sdp_write_answer_for_offer(answer, sizeof(answer), "CC", "localu",
                                                "localpassword", &info, "127.0.0.1", 5000) == 0);
        assert(strstr(answer, "a=group:BUNDLE 2\r\n") != NULL);
        assert(strstr(answer, "m=video 0 UDP/TLS/RTP/SAVPF 96\r\nc=IN IP4 0.0.0.0\r\na=mid:0\r\n"
                              "m=video 0 UDP/TLS/RTP/SAVPF 96\r\nc=IN IP4 0.0.0.0\r\na=mid:1\r\n"
                              "m=application 9 ") != NULL);

        /* A stopped data section is not the one to accept. */
        n = snprintf(offer, sizeof(offer),
                     "%sm=application 0 UDP/DTLS/SCTP webrtc-datachannel\r\na=mid:x\r\n"
                     "m=application 9 UDP/DTLS/SCTP webrtc-datachannel\r\n%s",
                     head, tail);
        assert(cwist_sdp_parse(offer, (size_t)n, &info) == 0);
        assert(info.section_count == 4 && strcmp(info.mid, "2") == 0);
        assert(cwist_sdp_write_answer_for_offer(answer, sizeof(answer), "CC", "localu",
                                                "localpassword", &info, "127.0.0.1", 5000) == 0);
        assert(strstr(answer, "m=application 0 UDP/DTLS/SCTP webrtc-datachannel\r\n"
                              "c=IN IP4 0.0.0.0\r\na=mid:x\r\nm=application 9 ") != NULL);
        n = snprintf(offer, sizeof(offer),
                     "%sm=application 0 UDP/DTLS/SCTP webrtc-datachannel\r\n%s", head, tail);
        assert(cwist_sdp_parse(offer, (size_t)n, &info) == -1);
    }

    /* SDP structure and negotiation failures are rejected before answering. */
    {
        cwist_sdp_info info;
        static const char incomplete_sdp[] = "a=ice-ufrag:u\r\na=ice-pwd:p\r\n";
        assert(cwist_sdp_parse(incomplete_sdp, sizeof(incomplete_sdp) - 1, &info) == -1);
        static const char missing_setup[] =
            "v=0\r\no=- 1 2 IN IP4 127.0.0.1\r\ns=-\r\nt=0 0\r\n"
            "m=application 9 UDP/DTLS/SCTP webrtc-datachannel\r\n"
            "a=ice-ufrag:u\r\na=ice-pwd:p\r\na=sctp-port:5000\r\n";
        assert(cwist_sdp_parse(missing_setup, sizeof(missing_setup) - 1, &info) == -1);
        static const char missing_port[] =
            "v=0\r\no=- 1 2 IN IP4 127.0.0.1\r\ns=-\r\nt=0 0\r\n"
            "m=application 9 UDP/DTLS/SCTP webrtc-datachannel\r\n"
            "a=ice-ufrag:u\r\na=ice-pwd:p\r\na=setup:holdconn\r\n";
        assert(cwist_sdp_parse(missing_port, sizeof(missing_port) - 1, &info) == -1);

        char offer[1024], answer[1024];
        assert(cwist_sdp_write_offer(offer, sizeof(offer), "AA", "remoteu", "remotepassword", "0") == 0);
        assert(cwist_sdp_parse(offer, strlen(offer), &info) == 0);
        info.bundle_group[0] = '\0';
        info.sections[0].mid[0] = '\0';
        assert(cwist_sdp_write_answer_for_offer(answer, sizeof(answer), "BB", "localu",
                                                "localpassword", &info, "127.0.0.1", 5000) == 0);
        assert(strstr(answer, "a=group:BUNDLE") == NULL);
        assert(strstr(answer, "a=mid:") == NULL);
    }

    /* Partial-message reassembly never mixes stream or payload identities. */
    {
        struct cwist_webrtc_conn partial = {0};
        assert(cwist_sctp_rx_partial_append(&partial, 1, 53, (const uint8_t *)"ab", 2) == 0);
        assert(cwist_sctp_rx_partial_append(&partial, 2, 53, (const uint8_t *)"XX", 2) == -1);
        assert(cwist_sctp_rx_partial_append(&partial, 1, 51, (const uint8_t *)"XX", 2) == -1);
        assert(partial.rx_partial_len == 2);
        assert(memcmp(partial.rx_partial, "ab", 2) == 0);
        assert(cwist_sctp_rx_partial_append(&partial, 1, 53, (const uint8_t *)"cd", 2) == 0);
        assert(partial.rx_partial_len == 4);
        assert(memcmp(partial.rx_partial, "abcd", 4) == 0);
        assert(partial.rx_partial_sid == 1 && partial.rx_partial_ppid == 53);
        free(partial.rx_partial);
    }
}

/* Ping/pong, channel open, big message, close handler: both ctxs on their
 * own reactor threads. */
static void test_end_to_end(void) {
    cwist_webrtc_ctx *server = cwist_webrtc_ctx_new(0);
    assert(server != NULL);
    assert(cwist_webrtc_ctx_port(server) > 0);
    assert(strchr(cwist_webrtc_ctx_fingerprint(server), ':') != NULL);
    test_peer *sp = calloc(1, sizeof(*sp));
    test_peer *cp = calloc(1, sizeof(*cp));
    cwist_webrtc_ctx_set_message_handler(server, &server_on_message, sp);
    cwist_webrtc_ctx_set_channel_handler(server, &peer_on_channel, sp);
    cwist_webrtc_ctx_set_close_handler(server, &peer_on_close, sp);

    cwist_webrtc_ctx *client = cwist_webrtc_ctx_new(0);
    assert(client != NULL);
    cwist_webrtc_ctx_set_message_handler(client, &client_on_message, cp);
    cwist_webrtc_ctx_set_close_handler(client, &peer_on_close, cp);

    cwist_webrtc_conn *conn = dial(server, client);

    /* Queued before SCTP is up; flushed once the association comes up. */
    assert(cwist_webrtc_conn_send(conn, 0, (const uint8_t *)"ping", 4, CWIST_WEBRTC_DATA_BINARY) ==
           0);
    assert(wait_flag(&sp->got_ping, 1, 10000) == 0);
    assert(wait_flag(&sp->got_channel, 1, 1000) == 0);
    assert(strcmp(sp->label, "dc0") == 0);
    assert(wait_flag(&cp->got_pong, 1, 5000) == 0);
    assert(cwist_webrtc_ctx_connection_count(server) == 1);
    assert(cwist_webrtc_ctx_connection_count(client) == 1);
    /* The conn parked by handle_offer was adopted, not duplicated. */
    int parked;
    uint32_t nconns;
    probe_table(server, &parked, &nconns);
    assert(parked == 0);
    assert(nconns == 1);

    /* Second exchange on the established channel. */
    assert(cwist_webrtc_conn_send(conn, 0, (const uint8_t *)"ping", 4, CWIST_WEBRTC_DATA_BINARY) ==
           0);
    assert(wait_flag(&sp->got_ping, 2, 5000) == 0);
    assert(wait_flag(&cp->got_pong, 2, 5000) == 0);

    /* Large message both ways: more than one SCTP read, reassembled. */
    uint8_t *big = malloc(BIG_LEN);
    for (size_t i = 0; i < BIG_LEN; i++) big[i] = (uint8_t)(i * 31u);
    assert(cwist_webrtc_conn_send(conn, 0, big, BIG_LEN, CWIST_WEBRTC_DATA_BINARY) == 0);
    assert(wait_flag(&sp->got_big, 1, 10000) == 0);
    assert(wait_flag(&cp->got_big, 1, 10000) == 0);
    free(big);

    /* Message types survive the round trip, including empty messages
     * (RFC 8831 empty PPIDs). */
    assert(cwist_webrtc_conn_send(conn, 0, (const uint8_t *)"hi", 2, CWIST_WEBRTC_DATA_STRING) ==
           0);
    assert(cwist_webrtc_conn_send(conn, 0, NULL, 0, CWIST_WEBRTC_DATA_STRING) == 0);
    assert(cwist_webrtc_conn_send(conn, 0, NULL, 0, CWIST_WEBRTC_DATA_BINARY) == 0);
    assert(wait_flag(&sp->got_text, 1, 5000) == 0);
    assert(wait_flag(&sp->got_empty_text, 1, 5000) == 0);
    assert(wait_flag(&sp->got_empty_bin, 1, 5000) == 0);
    assert(wait_flag(&cp->got_text, 1, 5000) == 0);
    assert(wait_flag(&cp->got_empty_text, 1, 5000) == 0);
    assert(wait_flag(&cp->got_empty_bin, 1, 5000) == 0);

    /* Over the advertised max-message-size: rejected up front. */
    uint8_t *huge = calloc(1, CWIST_WEBRTC_MAX_MESSAGE + 1);
    assert(cwist_webrtc_conn_send(conn, 0, huge, CWIST_WEBRTC_MAX_MESSAGE + 1,
                                  CWIST_WEBRTC_DATA_BINARY) == -1);
    free(huge);

    /* Close from this (foreign) thread: our close handler runs, the SCTP
     * ABORT reaches the server and its close handler runs too. */
    cwist_webrtc_conn_close(conn);
    assert(wait_flag(&cp->closed, 1, 5000) == 0);
    assert(wait_flag(&sp->closed, 1, 5000) == 0);
    assert(cwist_webrtc_ctx_connection_count(client) == 0);
    assert(cwist_webrtc_ctx_connection_count(server) == 0);
    /* The retained conn outlives its teardown; sends now fail fast. */
    assert(cwist_webrtc_conn_send(conn, 0, (const uint8_t *)"late", 4, CWIST_WEBRTC_DATA_BINARY) ==
           -1);
    cwist_webrtc_conn_release(conn);

    cwist_webrtc_ctx_free(client);
    cwist_webrtc_ctx_free(server);
    free(sp);
    free(cp);
}

static int wait_detached(cwist_webrtc_conn *conn, int timeout_ms) {
    uint64_t end = now_ms() + (uint64_t)timeout_ms;
    while (!atomic_load(&conn->detached)) {
        if (now_ms() > end) return -1;
        usleep(1000);
    }
    return 0;
}

static void test_lowercase_fingerprint(void) {
    cwist_webrtc_ctx *server = cwist_webrtc_ctx_new(0);
    cwist_webrtc_ctx *client = cwist_webrtc_ctx_new(0);
    assert(server && client);
    test_peer *sp = calloc(1, sizeof(*sp));
    test_peer *cp = calloc(1, sizeof(*cp));
    assert(sp && cp);
    cwist_webrtc_ctx_set_message_handler(server, &server_on_message, sp);
    cwist_webrtc_ctx_set_message_handler(client, &client_on_message, cp);

    char lower[128];
    snprintf(lower, sizeof(lower), "%s", cwist_webrtc_ctx_fingerprint(server));
    for (char *p = lower; *p; p++) *p = (char)tolower((unsigned char)*p);
    cwist_webrtc_conn *conn = dial_with_fingerprint(server, client, lower);
    assert(cwist_webrtc_conn_send(conn, 0, (const uint8_t *)"ping", 4, CWIST_WEBRTC_DATA_BINARY) ==
           0);
    assert(wait_flag(&sp->got_ping, 1, 3000) == 0);
    assert(wait_flag(&cp->got_pong, 1, 3000) == 0);

    cwist_webrtc_conn_close(conn);
    cwist_webrtc_conn_release(conn);
    cwist_webrtc_ctx_free(server);
    cwist_webrtc_ctx_free(client);
    free(sp);
    free(cp);
}

static void test_fingerprint_mismatch(void) {
    cwist_webrtc_ctx *server = cwist_webrtc_ctx_new(0);
    cwist_webrtc_ctx *client = cwist_webrtc_ctx_new(0);
    assert(server && client);
    cwist_webrtc_conn *conn =
        dial_with_fingerprint(server, client,
                              "00:00:00:00:00:00:00:00:00:00:00:00:00:00:00:00:"
                              "00:00:00:00:00:00:00:00:00:00:00:00:00:00:00:00");
    assert(wait_detached(conn, 10000) == 0);
    assert(cwist_webrtc_ctx_connection_count(client) == 0);
    cwist_webrtc_conn_release(conn);
    cwist_webrtc_ctx_free(client);
    cwist_webrtc_ctx_free(server);
}

/* Sends queue while SCTP is down, up to the 4 MiB cap. */
static void test_send_queue_cap(void) {
    cwist_webrtc_ctx *server = cwist_webrtc_ctx_new(0);
    cwist_webrtc_ctx *client = cwist_webrtc_ctx_new(0);
    assert(server && client);
    /* No offer answered on server: it ignores our Binding requests, so the
     * conn stays in ICE and every send is queued. */
    struct sockaddr_in remote;
    memset(&remote, 0, sizeof(remote));
    remote.sin_family = AF_INET;
    remote.sin_port = htons(cwist_webrtc_ctx_port(server));
    remote.sin_addr.s_addr = htonl(0x7F000001);
    cwist_webrtc_conn *conn = cwist_webrtc_connect(client, &remote, "nouser", "nopassword", NULL);
    assert(conn);

    static uint8_t chunk[65536];
    size_t accepted = 0;
    int rc;
    while ((rc = cwist_webrtc_conn_send(conn, 0, chunk, sizeof(chunk), CWIST_WEBRTC_DATA_BINARY)) ==
           0)
        accepted += sizeof(chunk);
    assert(accepted == CWIST_WEBRTC_MAX_BUFFERED);
    assert(cwist_webrtc_conn_buffered_amount(conn) == CWIST_WEBRTC_MAX_BUFFERED);

    cwist_webrtc_ctx_free(client);
    /* Teardown dropped the queue. */
    assert(cwist_webrtc_conn_buffered_amount(conn) == 0);
    cwist_webrtc_conn_release(conn);
    cwist_webrtc_ctx_free(server);
}

static void *reactor_main(void *arg) {
    cwist_reactor_run(arg);
    return NULL;
}

/* A server ctx on a reactor this test runs itself, freed from this thread
 * while the reactor keeps running. */
static void test_external_reactor(void) {
    cwist_reactor_t *reactor = cwist_reactor_create();
    assert(reactor);
    cwist_webrtc_ctx *server = cwist_webrtc_ctx_new_on(reactor, 0);
    assert(server);
    test_peer *sp = calloc(1, sizeof(*sp));
    test_peer *cp = calloc(1, sizeof(*cp));
    cwist_webrtc_ctx_set_message_handler(server, &server_on_message, sp);
    cwist_webrtc_ctx_set_close_handler(server, &peer_on_close, sp);
    pthread_t th;
    assert(pthread_create(&th, NULL, reactor_main, reactor) == 0);

    cwist_webrtc_ctx *client = cwist_webrtc_ctx_new(0);
    assert(client);
    cwist_webrtc_ctx_set_message_handler(client, &client_on_message, cp);
    cwist_webrtc_conn *conn = dial(server, client);
    assert(cwist_webrtc_conn_send(conn, 2, (const uint8_t *)"ping", 4, CWIST_WEBRTC_DATA_BINARY) ==
           0);
    assert(wait_flag(&sp->got_ping, 1, 10000) == 0);
    assert(wait_flag(&cp->got_pong, 1, 5000) == 0);

    /* Freed off the reactor thread: waits for the teardown, which runs the
     * server's close handler on the reactor thread. */
    cwist_webrtc_ctx_free(server);
    assert(atomic_load(&sp->closed) == 1);

    cwist_reactor_stop(reactor);
    assert(pthread_join(th, NULL) == 0);
    cwist_reactor_destroy(reactor);

    cwist_webrtc_conn_release(conn);
    cwist_webrtc_ctx_free(client);
    free(sp);
    free(cp);
}

static void test_per_offer_creds_and_park_cap(void) {
    cwist_webrtc_ctx *server = cwist_webrtc_ctx_new(0);
    cwist_webrtc_ctx *client = cwist_webrtc_ctx_new(0);
    assert(server && client);

    char offer[2048];
    char ans1[2048];
    char ans2[2048];
    assert(cwist_sdp_write_offer(offer, sizeof(offer), client->fingerprint, client->ice_ufrag,
                                 client->ice_pwd, "0") == 0);
    assert(cwist_webrtc_handle_offer(server, offer, ans1, sizeof(ans1)) == 0);
    assert(cwist_webrtc_handle_offer(server, offer, ans2, sizeof(ans2)) == 0);

    cwist_sdp_info i1, i2;
    assert(cwist_sdp_parse(ans1, strlen(ans1), &i1) == 0);
    assert(cwist_sdp_parse(ans2, strlen(ans2), &i2) == 0);
    assert(strcmp(i1.ice_ufrag, i2.ice_ufrag) != 0);
    assert(strcmp(i1.ice_pwd, i2.ice_pwd) != 0);

    /* Fill remaining parked slots up to WEBRTC_MAX_PARKED (1024), then verify rejection. */
    for (int i = 2; i < 1024; i++) {
        assert(cwist_webrtc_handle_offer(server, offer, ans1, sizeof(ans1)) == 0);
    }
    assert(cwist_webrtc_handle_offer(server, offer, ans1, sizeof(ans1)) == -1);

    cwist_webrtc_ctx_free(client);
    cwist_webrtc_ctx_free(server);
}

/* Regression for #1865: negotiated non-5000 a=sctp-port is honored by SCTP. */
static void test_negotiated_sctp_port(void) {
    cwist_webrtc_ctx *server = cwist_webrtc_ctx_new(0);
    assert(server);
    test_peer *sp = calloc(1, sizeof(*sp));
    test_peer *cp = calloc(1, sizeof(*cp));
    assert(sp && cp);
    cwist_webrtc_ctx_set_message_handler(server, &server_on_message, sp);

    cwist_reactor_t *creactor = cwist_reactor_create();
    assert(creactor);
    cwist_webrtc_ctx *client = cwist_webrtc_ctx_new_on(creactor, 0);
    assert(client);
    cwist_webrtc_ctx_set_message_handler(client, &client_on_message, cp);

    char offer[2048];
    int n = snprintf(offer, sizeof(offer),
                     "v=0\r\n"
                     "o=- 337018573 2 IN IP4 127.0.0.1\r\n"
                     "s=-\r\n"
                     "t=0 0\r\n"
                     "a=group:BUNDLE 0\r\n"
                     "m=application 9 UDP/DTLS/SCTP webrtc-datachannel\r\n"
                     "c=IN IP4 0.0.0.0\r\n"
                     "a=mid:0\r\n"
                     "a=ice-ufrag:%s\r\n"
                     "a=ice-pwd:%s\r\n"
                     "a=fingerprint:sha-256 %s\r\n"
                     "a=setup:active\r\n"
                     "a=sctp-port:5001\r\n"
                     "a=max-message-size:262144\r\n",
                     client->ice_ufrag, client->ice_pwd, cwist_webrtc_ctx_fingerprint(client));
    assert(n > 0 && (size_t)n < sizeof(offer));

    char answer[2048];
    assert(cwist_webrtc_handle_offer(server, offer, answer, sizeof(answer)) == 0);
    assert(strstr(answer, "a=sctp-port:5001\r\n") != NULL);
    cwist_sdp_info parsed;
    assert(cwist_sdp_parse(answer, strlen(answer), &parsed) == 0);
    assert(parsed.sctp_port == 5001);

    struct sockaddr_in remote;
    memset(&remote, 0, sizeof(remote));
    remote.sin_family = AF_INET;
    remote.sin_port = htons(cwist_webrtc_ctx_port(server));
    remote.sin_addr.s_addr = htonl(0x7F000001);
    cwist_webrtc_conn *conn =
        cwist_webrtc_connect(client, &remote, parsed.ice_ufrag, parsed.ice_pwd, parsed.fingerprint);
    assert(conn);
    /* Set negotiated port before the client reactor thread begins servicing conn. */
    conn->sctp_port = 5001;

    pthread_t th;
    assert(pthread_create(&th, NULL, reactor_main, creactor) == 0);

    assert(cwist_webrtc_conn_send(conn, 0, (const uint8_t *)"ping", 4, CWIST_WEBRTC_DATA_BINARY) ==
           0);
    assert(wait_flag(&sp->got_ping, 1, 10000) == 0);
    assert(wait_flag(&cp->got_pong, 1, 5000) == 0);

    cwist_webrtc_conn_close(conn);
    cwist_webrtc_conn_release(conn);
    cwist_webrtc_ctx_free(client);
    cwist_reactor_stop(creactor);
    assert(pthread_join(th, NULL) == 0);
    cwist_reactor_destroy(creactor);
    cwist_webrtc_ctx_free(server);
    free(sp);
    free(cp);
    printf("negotiated non-5000 sctp-port (#1865): ok\n");
}

/* Regression for #1865: stale active connection at same IP:port falls back to
 * ufrag_buckets for a newly parked offer from the same endpoint. */
static void test_stale_conn_ufrag_fallback(void) {
    cwist_webrtc_ctx *server = cwist_webrtc_ctx_new(0);
    assert(server);

    int raw_fd = socket(AF_INET, SOCK_DGRAM, 0);
    assert(raw_fd >= 0);
    struct sockaddr_in local = {.sin_family = AF_INET,
                                .sin_port = htons(0),
                                .sin_addr.s_addr = htonl(0x7F000001)};
    assert(bind(raw_fd, (struct sockaddr *)&local, sizeof(local)) == 0);

    struct sockaddr_in srv_addr = {.sin_family = AF_INET,
                                   .sin_port = htons(cwist_webrtc_ctx_port(server)),
                                   .sin_addr.s_addr = htonl(0x7F000001)};

    /* Offer 1 -> nominate from raw_fd so raw_fd is active in server->buckets. */
    char offer1[2048], ans1[2048];
    assert(cwist_sdp_write_offer(offer1, sizeof(offer1), cwist_webrtc_ctx_fingerprint(server),
                                 "ufrag1", "password1111111111111111", "0") == 0);
    assert(cwist_webrtc_handle_offer(server, offer1, ans1, sizeof(ans1)) == 0);
    cwist_sdp_info i1;
    assert(cwist_sdp_parse(ans1, strlen(ans1), &i1) == 0);

    uint8_t req1[256], resp[256];
    uint8_t tx1[12] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12};
    char uname1[CWIST_WEBRTC_ICE_CREDENTIAL_CAP + 16];
    snprintf(uname1, sizeof(uname1), "%s:ufrag1", i1.ice_ufrag);
    int rlen1 = cwist_ice_stun_build_request(req1, sizeof(req1), tx1, uname1, 1);
    assert(rlen1 > 0);
    rlen1 = cwist_ice_stun_sign_request(req1, sizeof(req1), (size_t)rlen1, i1.ice_pwd);
    assert(rlen1 > 0);
    /* Retry briefly in case park_post_cb is still queued on the server reactor. */
    bool got1 = false;
    for (int attempt = 0; attempt < 20 && !got1; attempt++) {
        assert(sendto(raw_fd, req1, (size_t)rlen1, 0, (struct sockaddr *)&srv_addr,
                      sizeof(srv_addr)) == rlen1);
        struct pollfd pfd = {.fd = raw_fd, .events = POLLIN};
        if (poll(&pfd, 1, 100) == 1) {
            ssize_t n = recv(raw_fd, resp, sizeof(resp), 0);
            struct sockaddr_in mapped;
            if (n > 0 && cwist_ice_stun_parse_response(resp, (size_t)n, tx1, i1.ice_pwd, &mapped))
                got1 = true;
        }
    }
    assert(got1);

    /* Offer 2 -> nominate from the EXACT SAME raw_fd while offer 1 is still active. */
    char offer2[2048], ans2[2048];
    assert(cwist_sdp_write_offer(offer2, sizeof(offer2), cwist_webrtc_ctx_fingerprint(server),
                                 "ufrag2", "password2222222222222222", "0") == 0);
    assert(cwist_webrtc_handle_offer(server, offer2, ans2, sizeof(ans2)) == 0);
    cwist_sdp_info i2;
    assert(cwist_sdp_parse(ans2, strlen(ans2), &i2) == 0);

    uint8_t req2[256];
    uint8_t tx2[12] = {21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31, 32};
    char uname2[CWIST_WEBRTC_ICE_CREDENTIAL_CAP + 16];
    snprintf(uname2, sizeof(uname2), "%s:ufrag2", i2.ice_ufrag);
    int rlen2 = cwist_ice_stun_build_request(req2, sizeof(req2), tx2, uname2, 2);
    assert(rlen2 > 0);
    rlen2 = cwist_ice_stun_sign_request(req2, sizeof(req2), (size_t)rlen2, i2.ice_pwd);
    assert(rlen2 > 0);
    bool got2 = false;
    for (int attempt = 0; attempt < 20 && !got2; attempt++) {
        assert(sendto(raw_fd, req2, (size_t)rlen2, 0, (struct sockaddr *)&srv_addr,
                      sizeof(srv_addr)) == rlen2);
        struct pollfd pfd = {.fd = raw_fd, .events = POLLIN};
        if (poll(&pfd, 1, 100) == 1) {
            ssize_t n = recv(raw_fd, resp, sizeof(resp), 0);
            struct sockaddr_in mapped;
            if (n > 0 && cwist_ice_stun_parse_response(resp, (size_t)n, tx2, i2.ice_pwd, &mapped))
                got2 = true;
        }
    }
    assert(got2);

    close(raw_fd);
    cwist_webrtc_ctx_free(server);
    printf("stale active conn falls back to ufrag_buckets (#1865): ok\n");
}

/* Regression for #1865: DTLS cert backdates notBefore by 24h and rotates within 24h of expiry. */
static void test_dtls_cert_backdate_and_rotation(void) {
    X509 *cert = NULL;
    EVP_PKEY *pkey = NULL;
    assert(cwist_dtls_generate_cert(&cert, &pkey) == 0);
    time_t half_day_ago = time(NULL) - (12L * 3600L);
    assert(X509_cmp_time(X509_get0_notBefore(cert), &half_day_ago) < 0);
    assert(!cwist_dtls_cert_needs_rotation(cert, 86400L));
    X509_free(cert);
    EVP_PKEY_free(pkey);

    cwist_reactor_t *reactor = cwist_reactor_create();
    assert(reactor);
    cwist_webrtc_ctx *server = cwist_webrtc_ctx_new_on(reactor, 0);
    assert(server);

    char old_fp[128];
    snprintf(old_fp, sizeof(old_fp), "%s", cwist_webrtc_ctx_fingerprint(server));
    /* Force cert to expire in 1 hour (inside the 24h rotation window). */
    X509_gmtime_adj(X509_getm_notAfter(server->cert), 3600L);
    assert(cwist_dtls_cert_needs_rotation(server->cert, 86400L));

    char offer[2048], answer[2048];
    assert(cwist_sdp_write_offer(offer, sizeof(offer), old_fp, "rot_u", "rot_password_1234567890",
                                 "0") == 0);
    assert(cwist_webrtc_handle_offer(server, offer, answer, sizeof(answer)) == 0);

    const char *new_fp = cwist_webrtc_ctx_fingerprint(server);
    assert(strcmp(old_fp, new_fp) != 0);
    assert(strstr(answer, new_fp) != NULL);
    assert(!cwist_dtls_cert_needs_rotation(server->cert, 86400L));

    /* Clean up on the reactor thread. */
    pthread_t th;
    assert(pthread_create(&th, NULL, reactor_main, reactor) == 0);
    cwist_webrtc_ctx_free(server);
    cwist_reactor_stop(reactor);
    assert(pthread_join(th, NULL) == 0);
    cwist_reactor_destroy(reactor);
    printf("DTLS cert backdate & pre-expiry rotation (#1865): ok\n");
}

typedef struct {
    cwist_webrtc_conn *conn;
    int count;
    const char *payload;
    atomic_int *go;
} kick_sender_arg;

static void *kick_sender_thread(void *arg) {
    kick_sender_arg *a = (kick_sender_arg *)arg;
    while (!atomic_load(a->go)) sched_yield();
    for (int i = 0; i < a->count; i++) {
        (void)cwist_webrtc_conn_send(a->conn, 0, (const uint8_t *)a->payload, strlen(a->payload),
                                     CWIST_WEBRTC_DATA_BINARY);
    }
    return NULL;
}

typedef struct {
    cwist_webrtc_ctx *server;
    atomic_int done;
    int flush_rc;
    uint16_t pending_after;
} dcep_ack_probe_t;

static void dcep_ack_probe_cb(void *arg) {
    dcep_ack_probe_t *p = (dcep_ack_probe_t *)arg;
    struct cwist_webrtc_conn *sconn = NULL;
    for (uint32_t i = 0; i < p->server->nbuckets && !sconn; i++) sconn = p->server->buckets[i];
    assert(sconn && sconn->ch_bits && sconn->ch_bits_len > 0);
    /* Mark stream 0 as CH_BIT_ACK_PENDING (bit 2 of nibble 0) and flush. */
    sconn->ch_bits[(0 * 4 + 2) / 8] |= (uint8_t)(1u << ((0 * 4 + 2) % 8));
    sconn->dcep_ack_pending = 1;
    p->flush_rc = cwist_sctp_flush_pending_acks(sconn);
    p->pending_after = sconn->dcep_ack_pending;
    atomic_store(&p->done, 1);
}

/* Regression for #1865: concurrent multi-thread kick_post + teardown + DCEP_ACK retry. */
static void test_concurrent_kick_and_dcep_ack_retry(void) {
    cwist_webrtc_ctx *server = cwist_webrtc_ctx_new(0);
    cwist_webrtc_ctx *client = cwist_webrtc_ctx_new(0);
    assert(server && client);
    test_peer *sp = calloc(1, sizeof(*sp));
    test_peer *cp = calloc(1, sizeof(*cp));
    assert(sp && cp);
    cwist_webrtc_ctx_set_message_handler(server, &server_on_message, sp);
    cwist_webrtc_ctx_set_message_handler(client, &client_on_message, cp);

    cwist_webrtc_conn *conn = dial(server, client);
    assert(cwist_webrtc_conn_send(conn, 0, (const uint8_t *)"ping", 4, CWIST_WEBRTC_DATA_BINARY) ==
           0);
    assert(wait_flag(&sp->got_ping, 1, 10000) == 0);
    assert(wait_flag(&cp->got_pong, 1, 5000) == 0);

    /* Phase 1: 4 threads concurrently send 50 messages each -> all 200 arrive. */
    atomic_int go = 0;
    pthread_t threads[4];
    kick_sender_arg args[4];
    for (int i = 0; i < 4; i++) {
        args[i].conn = conn;
        args[i].count = 50;
        args[i].payload = "ping";
        args[i].go = &go;
        assert(pthread_create(&threads[i], NULL, kick_sender_thread, &args[i]) == 0);
    }
    atomic_store(&go, 1);
    for (int i = 0; i < 4; i++) assert(pthread_join(threads[i], NULL) == 0);
    assert(wait_flag(&sp->got_ping, 201, 10000) == 0);

    /* Phase 2: 4 threads concurrently hammer send while close/teardown runs. */
    atomic_store(&go, 0);
    for (int i = 0; i < 4; i++) {
        args[i].count = 200;
        args[i].payload = "noop";
        assert(pthread_create(&threads[i], NULL, kick_sender_thread, &args[i]) == 0);
    }
    atomic_store(&go, 1);
    usleep(500);
    cwist_webrtc_conn_close(conn);
    for (int i = 0; i < 4; i++) assert(pthread_join(threads[i], NULL) == 0);
    assert(wait_detached(conn, 10000) == 0);

    cwist_webrtc_conn_release(conn);
    cwist_webrtc_ctx_free(client);
    cwist_webrtc_ctx_free(server);
    free(sp);
    free(cp);

    /* Verify DCEP_ACK pending retry flushes cleanly on an established conn. */
    cwist_reactor_t *sreactor = cwist_reactor_create();
    assert(sreactor);
    server = cwist_webrtc_ctx_new_on(sreactor, 0);
    client = cwist_webrtc_ctx_new(0);
    assert(server && client);
    sp = calloc(1, sizeof(*sp));
    cp = calloc(1, sizeof(*cp));
    cwist_webrtc_ctx_set_message_handler(server, &server_on_message, sp);
    cwist_webrtc_ctx_set_message_handler(client, &client_on_message, cp);
    pthread_t sth;
    assert(pthread_create(&sth, NULL, reactor_main, sreactor) == 0);

    conn = dial(server, client);
    assert(cwist_webrtc_conn_send(conn, 0, (const uint8_t *)"ping", 4, CWIST_WEBRTC_DATA_BINARY) ==
           0);
    assert(wait_flag(&sp->got_ping, 1, 10000) == 0);
    assert(wait_flag(&cp->got_pong, 1, 5000) == 0);

    dcep_ack_probe_t probe = {.server = server, .done = 0, .flush_rc = -1, .pending_after = 99};
    cwist_reactor_post_t post = {.cb = dcep_ack_probe_cb, .ctx = &probe};
    assert(cwist_reactor_post(sreactor, &post));
    assert(wait_flag(&probe.done, 1, 5000) == 0);
    assert(probe.flush_rc == 0);
    assert(probe.pending_after == 0);

    cwist_webrtc_conn_close(conn);
    cwist_webrtc_conn_release(conn);
    cwist_webrtc_ctx_free(server);
    cwist_reactor_stop(sreactor);
    assert(pthread_join(sth, NULL) == 0);
    cwist_reactor_destroy(sreactor);
    cwist_webrtc_ctx_free(client);
    free(sp);
    free(cp);
    printf("concurrent kick_post & DCEP_ACK retry (#1865): ok\n");
}

typedef struct {
    cwist_webrtc_conn *conn;
    atomic_int done;
    int rc;
} dcep_open_send_t;

static void send_custom_dcep_open(struct socket *sock, uint16_t sid, uint8_t ch_type,
                                  uint32_t reliability, const char *label) {
    uint8_t msg[64];
    size_t l = strlen(label);
    msg[0] = 0x03; /* DCEP_OPEN */
    msg[1] = ch_type;
    msg[2] = 0;
    msg[3] = 0; /* priority */
    msg[4] = (uint8_t)(reliability >> 24);
    msg[5] = (uint8_t)(reliability >> 16);
    msg[6] = (uint8_t)(reliability >> 8);
    msg[7] = (uint8_t)reliability;
    msg[8] = (uint8_t)(l >> 8);
    msg[9] = (uint8_t)l;
    msg[10] = 0;
    msg[11] = 0;
    memcpy(msg + 12, label, l);
    struct sctp_sndinfo info;
    memset(&info, 0, sizeof(info));
    info.snd_sid = sid;
    info.snd_ppid = htonl(50); /* PPID_DCEP */
    ssize_t rc = usrsctp_sendv(sock, msg, 12 + l, NULL, 0, &info, sizeof(info),
                               SCTP_SENDV_SNDINFO, 0);
    assert(rc >= 0);
}

static void dcep_open_probe_cb(void *arg) {
    dcep_open_send_t *p = (dcep_open_send_t *)arg;
    assert(p->conn && p->conn->sctp_sock);
    /* Stream 4: unordered + partial reliable timed (250 ms), even for DTLS client. */
    send_custom_dcep_open(p->conn->sctp_sock, 4, 0x82, 250, "unord-ttl");
    /* Stream 6: ordered + partial reliable rexmit (3), even for DTLS client. */
    send_custom_dcep_open(p->conn->sctp_sock, 6, 0x01, 3, "ord-rtx");
    /* Stream 8: invalid channel_type (0x05) -> must be ignored by server. */
    send_custom_dcep_open(p->conn->sctp_sock, 8, 0x05, 0, "bad-type");
    p->rc = 0;
    atomic_store(&p->done, 1);
}

typedef struct {
    atomic_int opened_s3;
    atomic_int opened_s5;
    atomic_int opened_s7;
    atomic_int rx_s3;
    atomic_int rx_s5;
} dcep_mode_state_t;

static void dcep_mode_on_channel(cwist_webrtc_conn *conn, uint16_t channel, const char *label,
                                 void *user) {
    dcep_mode_state_t *st = (dcep_mode_state_t *)user;
    if (channel == 4 && strcmp(label, "unord-ttl") == 0) {
        atomic_fetch_add(&st->opened_s3, 1);
        /* Echo back on the unordered timed channel to exercise PR-SCTP TTL + UNORDERED. */
        assert(cwist_webrtc_conn_send(conn, 4, (const uint8_t *)"u-ok", 4,
                                      CWIST_WEBRTC_DATA_STRING) == 0);
    } else if (channel == 6 && strcmp(label, "ord-rtx") == 0) {
        atomic_fetch_add(&st->opened_s5, 1);
        /* Echo back on the ordered rexmit channel to exercise PR-SCTP RTX. */
        assert(cwist_webrtc_conn_send(conn, 6, (const uint8_t *)"r-ok", 4,
                                      CWIST_WEBRTC_DATA_STRING) == 0);
    } else if (channel == 8) {
        atomic_fetch_add(&st->opened_s7, 1);
    }
}

static void dcep_mode_client_msg(cwist_webrtc_conn *conn, uint16_t channel, const uint8_t *data,
                                 size_t len, cwist_webrtc_data_type type, void *user) {
    (void)conn;
    (void)type;
    dcep_mode_state_t *st = (dcep_mode_state_t *)user;
    if (channel == 4 && len == 4 && memcmp(data, "u-ok", 4) == 0)
        atomic_fetch_add(&st->rx_s3, 1);
    else if (channel == 6 && len == 4 && memcmp(data, "r-ok", 4) == 0)
        atomic_fetch_add(&st->rx_s5, 1);
}

static void test_dcep_channel_type_and_reliability(void) {
    cwist_webrtc_ctx *server = cwist_webrtc_ctx_new(0);
    cwist_reactor_t *creactor = cwist_reactor_create();
    assert(server && creactor);
    cwist_webrtc_ctx *client = cwist_webrtc_ctx_new_on(creactor, 0);
    assert(client);
    pthread_t cth;
    assert(pthread_create(&cth, NULL, reactor_main, creactor) == 0);

    dcep_mode_state_t st;
    memset(&st, 0, sizeof(st));
    test_peer *sp = calloc(1, sizeof(*sp));
    assert(sp);
    cwist_webrtc_ctx_set_channel_handler(server, dcep_mode_on_channel, &st);
    cwist_webrtc_ctx_set_message_handler(server, server_on_message, sp);
    cwist_webrtc_ctx_set_message_handler(client, dcep_mode_client_msg, &st);

    cwist_webrtc_conn *conn = dial(server, client);
    assert(cwist_webrtc_conn_send(conn, 0, (const uint8_t *)"ping", 4, CWIST_WEBRTC_DATA_BINARY) ==
           0);
    assert(wait_flag(&sp->got_ping, 1, 10000) == 0);

    dcep_open_send_t probe = {.conn = conn, .done = 0, .rc = -1};
    cwist_reactor_post_t post = {.cb = dcep_open_probe_cb, .ctx = &probe};
    assert(cwist_reactor_post(creactor, &post));
    assert(wait_flag(&probe.done, 1, 5000) == 0);
    assert(probe.rc == 0);

    assert(wait_flag(&st.opened_s3, 1, 5000) == 0);
    assert(wait_flag(&st.opened_s5, 1, 5000) == 0);
    assert(wait_flag(&st.rx_s3, 1, 5000) == 0);
    assert(wait_flag(&st.rx_s5, 1, 5000) == 0);
    assert(atomic_load(&st.opened_s7) == 0);

    cwist_webrtc_conn_close(conn);
    cwist_webrtc_conn_release(conn);
    cwist_webrtc_ctx_free(client);
    cwist_reactor_stop(creactor);
    assert(pthread_join(cth, NULL) == 0);
    cwist_reactor_destroy(creactor);
    cwist_webrtc_ctx_free(server);
    free(sp);
    printf("DCEP channel_type (unordered / PR-SCTP rexmit & timed): ok\n");
}

/* #1922 item 5: invalid channel_id >= 1024 rejected up front, and
 * cwist_webrtc_ctx_free() tears down locally when external reactor post fails. */
static void test_r10_channel_validation_and_stopped_reactor_free(void) {
    /* 1. channel_id >= 1024 rejected before queuing or inflating buffered_amount. */
    cwist_webrtc_ctx *client = cwist_webrtc_ctx_new(0);
    assert(client != NULL);
    struct sockaddr_in remote;
    memset(&remote, 0, sizeof(remote));
    remote.sin_family = AF_INET;
    remote.sin_port = htons(9);
    remote.sin_addr.s_addr = htonl(0x7F000001);
    cwist_webrtc_conn *conn = cwist_webrtc_connect(client, &remote, "ufrag", "password", NULL);
    assert(conn != NULL);
    assert(cwist_webrtc_conn_send(conn, 1024, (const uint8_t *)"bad", 3,
                                  CWIST_WEBRTC_DATA_BINARY) == -1);
    assert(cwist_webrtc_conn_send(conn, 65535, (const uint8_t *)"bad", 3,
                                  CWIST_WEBRTC_DATA_STRING) == -1);
    assert(cwist_webrtc_conn_buffered_amount(conn) == 0);
    cwist_webrtc_conn_release(conn);
    cwist_webrtc_ctx_free(client);

    /* 2. Caller-owned reactor with failed post (reactor == NULL): ctx_free must
     * tear down parked/active conns, close udp_fd, and break conn->ctx ref cycle. */
    cwist_reactor_t *reactor = cwist_reactor_create();
    assert(reactor != NULL);
    cwist_webrtc_ctx *server = cwist_webrtc_ctx_new_on(reactor, 0);
    assert(server != NULL);
    int udp_fd = server->udp_fd;
    assert(udp_fd >= 0);

    char offer[2048], answer[2048];
    assert(cwist_sdp_write_offer(offer, sizeof(offer), cwist_webrtc_ctx_fingerprint(server),
                                 "ufrag123", "password12345678", "0") == 0);
    assert(cwist_webrtc_handle_offer(server, offer, answer, sizeof(answer)) == 0);

    /* Drain the park_post so the conn sits in server->parked (creating a
     * server->parked -> conn -> server ref cycle), then stop the reactor. */
    cwist_reactor_stop(reactor);
    cwist_reactor_run(reactor);

    /* Simulate reactor no longer accepting posts (cwist_reactor_post(NULL, ...) == false). */
    cwist_reactor_del(reactor, udp_fd);
    server->reactor = NULL;
    cwist_webrtc_ctx_free(server);

    /* udp_fd must be closed (EBADF on fcntl). */
    errno = 0;
    assert(fcntl(udp_fd, F_GETFD) == -1 && errno == EBADF);
    cwist_reactor_destroy(reactor);
    printf("WebRTC channel_id validation & failed-post ctx_free (#1922): ok\n");
}

int main(void) {
    unit_checks();
    test_end_to_end();
    test_lowercase_fingerprint();
    test_fingerprint_mismatch();
    test_send_queue_cap();
    test_external_reactor();
    test_per_offer_creds_and_park_cap();
    test_negotiated_sctp_port();
    test_stale_conn_ufrag_fallback();
    test_dtls_cert_backdate_and_rotation();
    test_concurrent_kick_and_dcep_ack_retry();
    test_dcep_channel_type_and_reliability();
    test_r10_channel_validation_and_stopped_reactor_free();
    printf("test_webrtc: all assertions passed\n");
    return 0;
}
