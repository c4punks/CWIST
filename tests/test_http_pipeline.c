/** Request bodies must not include subsequent pipelined messages (#25). */
#include <cwist/net/http/http.h>
#include <cwist/core/mem/alloc.h>
#ifdef NDEBUG
#undef NDEBUG /* Test operations must also run in release builds. */
#endif
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#ifdef CWIST_TEST_WRAP
/* Linked with --wrap=cwist_fast_monotonic_sec: the receive deadlines (#1520)
 * read this clock, so the test can move time forward without sleeping. */
static uint32_t g_fake_now = 1000;
uint32_t __wrap_cwist_fast_monotonic_sec(void);
uint32_t __wrap_cwist_fast_monotonic_sec(void) { return g_fake_now; }
#endif

static void check_blocking_pipeline(const char *first, const char *body) {
    const char next[] = "GET /next HTTP/1.1\r\nHost: x\r\n\r\n";
    char buf[4096];
    size_t first_len = strlen(first);
    assert(first_len + sizeof(next) <= sizeof(buf));
    memcpy(buf, first, first_len);
    memcpy(buf + first_len, next, sizeof(next));
    size_t len = first_len + sizeof(next) - 1;
    cwist_http_parse_error_t err;
    /* Complete messages are prebuffered; fd=-1 rejects accidental socket I/O. */
    cwist_http_request *req = cwist_http_receive_request(-1, buf, sizeof(buf), &len, &err);
    assert(req && err == CWIST_HTTP_PARSE_OK);
    assert(req->body && req->body->size == strlen(body));
    if (*body) assert(memcmp(req->body->data, body, strlen(body)) == 0);
    assert(len == sizeof(next) - 1 && memcmp(buf, next, sizeof(next)) == 0);
    cwist_http_request_destroy(req);
    req = cwist_http_receive_request(-1, buf, sizeof(buf), &len, &err);
    assert(req && err == CWIST_HTTP_PARSE_OK);
    assert(strcmp(req->path->data, "/next") == 0);
    assert(req->body->size == 0 && len == 0);
    cwist_http_request_destroy(req);
}

static void check_pipeline(const char *first, const char *body) {
    check_blocking_pipeline(first, body);
    const char next[] = "GET /next HTTP/1.1\r\nHost: x\r\n\r\n";
    size_t first_len = strlen(first);
    cwist_http_async_conn_t conn = {.fd = -1};
    conn.cap = first_len + sizeof(next);
    conn.rbuf = cwist_alloc(conn.cap);
    assert(conn.rbuf);
    memcpy(conn.rbuf, first, first_len);
    memcpy(conn.rbuf + first_len, next, sizeof(next));
    conn.len = conn.cap - 1;
    cwist_http_request *req = NULL;
    cwist_http_parse_error_t err;
    assert(cwist_http_receive_request_nb(&conn, &req, &err) == CWIST_RECV_OK);
    assert(req && err == CWIST_HTTP_PARSE_OK);
    assert(req->body && req->body->size == strlen(body));
    if (*body) assert(memcmp(req->body->data, body, strlen(body)) == 0);
    assert(conn.len == sizeof(next) - 1);
    assert(memcmp(conn.rbuf, next, sizeof(next)) == 0);
    cwist_http_request_destroy(req);
    assert(cwist_http_receive_request_nb(&conn, &req, &err) == CWIST_RECV_OK);
    assert(req && strcmp(req->path->data, "/next") == 0);
    assert(req->body->size == 0 && conn.len == 0);
    cwist_http_request_destroy(req);
    cwist_free(conn.rbuf);
}

static void check_header_colon_whitespace(void) {
    const char raw[] = "POST /first HTTP/1.1\r\nHost: x\r\nContent-Length : 5\r\n\r\nabcde";
    char buf[sizeof(raw)];
    memcpy(buf, raw, sizeof(raw));
    size_t len = sizeof(raw) - 1;
    cwist_http_parse_error_t err;
    cwist_http_request *req = cwist_http_receive_request(-1, buf, sizeof(buf), &len, &err);
    assert(!req && err == CWIST_HTTP_PARSE_MALFORMED);

    cwist_http_async_conn_t conn = {.fd = -1};
    conn.cap = sizeof(raw);
    conn.rbuf = cwist_alloc(conn.cap);
    assert(conn.rbuf);
    memcpy(conn.rbuf, raw, sizeof(raw));
    conn.len = sizeof(raw) - 1;
    req = NULL;
    assert(cwist_http_receive_request_nb(&conn, &req, &err) == CWIST_RECV_FATAL);
    assert(!req && err == CWIST_HTTP_PARSE_MALFORMED);
    cwist_free(conn.rbuf);
}

/* Append @p n bytes to a test connection's stash, growing it as needed. */
static void stash_append(cwist_http_async_conn_t *c, const char *p, size_t n) {
    if (c->len + n + 1 > c->cap) {
        size_t cap = c->len + n + 1;
        char *nb = cwist_realloc(c->rbuf, cap);
        assert(nb);
        c->rbuf = nb;
        c->cap = cap;
    }
    memcpy(c->rbuf + c->len, p, n);
    c->len += n;
    c->rbuf[c->len] = '\0';
}

static void conn_free(cwist_http_async_conn_t *c) {
    cwist_free(c->rbuf);
    cwist_free(c->obuf);
    c->rbuf = c->obuf = NULL;
    c->cap = c->len = c->ocap = c->olen = 0;
}

/* "GET / HTTP/1.1\r\nHost: x\r\n" plus filler fields and the empty line, so
 * that the whole header block is exactly @p total bytes long. */
static char *make_header_block(size_t total) {
    static const char head[] = "GET / HTTP/1.1\r\nHost: x\r\n";
    size_t off = sizeof(head) - 1;
    char *buf = malloc(total + 1);
    assert(buf && total >= off + 2 + 8);
    memcpy(buf, head, off);
    while (total - off > 2) {
        size_t room = total - off - 2;
        size_t line = room > 256 ? 256 : room;
        if (room > 256 && room - 256 < 8) line = room - 8; /* keep the last line >= 8 */
        memcpy(buf + off, "X-F: ", 5);
        memset(buf + off + 5, 'v', line - 7);
        memcpy(buf + off + line - 2, "\r\n", 2);
        off += line;
    }
    memcpy(buf + off, "\r\n", 2);
    buf[total] = '\0';
    return buf;
}

/* #1515: a header block that arrives in one burst is held to the same
 * CWIST_HTTP_READ_BUFFER_SIZE limit as one that trickles in. */
static void check_header_limit_one_burst(void) {
    cwist_http_parse_error_t err;
    cwist_http_request *req = NULL;

    size_t ok_len = CWIST_HTTP_READ_BUFFER_SIZE - 1;
    char *ok = make_header_block(ok_len);
    cwist_http_async_conn_t conn = {.fd = -1};
    stash_append(&conn, ok, ok_len);
    assert(cwist_http_receive_request_nb(&conn, &req, &err) == CWIST_RECV_OK);
    assert(req && err == CWIST_HTTP_PARSE_OK && conn.len == 0);
    cwist_http_request_destroy(req);
    conn_free(&conn);
    free(ok);

    size_t sizes[] = {CWIST_HTTP_READ_BUFFER_SIZE, 98937, 148937};
    for (size_t i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
        char *big = make_header_block(sizes[i]);
        cwist_http_async_conn_t c = {.fd = -1};
        stash_append(&c, big, sizes[i]);
        req = NULL;
        assert(cwist_http_receive_request_nb(&c, &req, &err) == CWIST_RECV_FATAL);
        assert(!req && err == CWIST_HTTP_PARSE_HEADER_OVERFLOW);
        conn_free(&c);
        free(big);
    }

    /* The fill loop stops growing the stash at the header limit while no
     * header terminator has been seen, instead of reading up to 10 MiB. */
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    for (int s = 0; s < 2; s++) {
        int fl = fcntl(sv[s], F_GETFL, 0);
        assert(fcntl(sv[s], F_SETFL, fl | O_NONBLOCK) == 0);
        /* Small kernel buffers on every platform, so Linux runs the same
         * interleaved path that macOS's default ~8 KiB buffers force. */
        int sz = 8192;
        (void)setsockopt(sv[s], SOL_SOCKET, SO_SNDBUF, &sz, sizeof(sz));
        (void)setsockopt(sv[s], SOL_SOCKET, SO_RCVBUF, &sz, sizeof(sz));
    }
    char *burst = make_header_block(98937);
    cwist_http_async_conn_t sc = {.fd = sv[0]};
    /* Interleave writes with fills: an AF_UNIX socketpair buffers only ~8 KiB
     * on macOS, so a blocking write of the whole burst would never return.
     * Stop once the writer is blocked and the fill no longer reads. */
    size_t sent = 0;
    for (int round = 0; round < 4096; round++) {
        ssize_t n = sent < 98937 ? write(sv[1], burst + sent, 98937 - sent) : 0;
        if (n > 0) sent += (size_t)n;
        else if (n < 0) assert(errno == EAGAIN || errno == EWOULDBLOCK);
        size_t before = sc.len;
        assert(cwist_http_async_conn_fill(&sc) == 0);
        if (n <= 0 && sc.len == before) break;
    }
    assert(sc.len >= CWIST_HTTP_READ_BUFFER_SIZE - 1);
    assert(sc.len <= CWIST_HTTP_READ_BUFFER_SIZE);
    req = NULL;
    assert(cwist_http_receive_request_nb(&sc, &req, &err) == CWIST_RECV_FATAL);
    assert(!req && err == CWIST_HTTP_PARSE_HEADER_OVERFLOW);
    conn_free(&sc);
    free(burst);
    close(sv[0]);
    close(sv[1]);
}

/* Feed @p raw to the async receiver @p step bytes at a time; return the
 * final status and the request (on OK). */
static cwist_recv_status_t feed_in_steps(const char *raw, size_t len, size_t step,
                                         cwist_http_request **out,
                                         cwist_http_parse_error_t *err) {
    cwist_http_async_conn_t c = {.fd = -1};
    cwist_recv_status_t st = CWIST_RECV_NEED_MORE;
    size_t off = 0;
    *out = NULL;
    while (off < len) {
        size_t n = len - off < step ? len - off : step;
        stash_append(&c, raw + off, n);
        off += n;
        st = cwist_http_receive_request_nb(&c, out, err);
        if (st != CWIST_RECV_NEED_MORE) break;
    }
    if (st == CWIST_RECV_OK) assert(c.len == len - off);
    conn_free(&c);
    return st;
}

/* #1516: chunk-size lines and the trailer section are size-limited, and a
 * message split at any byte boundary still decodes. */
static void check_chunked_line_and_trailer_limits(void) {
    cwist_http_parse_error_t err;
    cwist_http_request *req = NULL;
    static const char head[] = "POST /c HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\n\r\n";

    /* Incremental decode with extensions and trailers, every split point. */
    static const char ok[] = "POST /c HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\n\r\n"
                             "5;name=value\r\nhello\r\n6\r\n world\r\n0\r\n"
                             "X-T: 1\r\nX-U: two\r\n\r\n";
    for (size_t step = 1; step <= 9; step++) {
        assert(feed_in_steps(ok, sizeof(ok) - 1, step, &req, &err) == CWIST_RECV_OK);
        assert(req && req->body->size == 11 && memcmp(req->body->data, "hello world", 11) == 0);
        cwist_http_request_destroy(req);
    }

    /* A chunk-size line (extensions included) over 4 KiB is rejected, both
     * while it is still incomplete and once its CRLF arrives. */
    size_t ext_len = 5000;
    char *raw = malloc(sizeof(head) + ext_len + 64);
    assert(raw);
    memcpy(raw, head, sizeof(head) - 1);
    size_t off = sizeof(head) - 1;
    memcpy(raw + off, "1;a=", 4);
    off += 4;
    memset(raw + off, 'b', ext_len);
    off += ext_len;
    assert(feed_in_steps(raw, off, 1000, &req, &err) == CWIST_RECV_FATAL);
    assert(!req && err == CWIST_HTTP_PARSE_MALFORMED);
    memcpy(raw + off, "\r\nx\r\n0\r\n\r\n", 10);
    off += 10;
    assert(feed_in_steps(raw, off, off, &req, &err) == CWIST_RECV_FATAL);
    assert(!req && err == CWIST_HTTP_PARSE_MALFORMED);
    free(raw);

    /* The trailer section is held to the request header limit. */
    size_t tr_total = CWIST_HTTP_READ_BUFFER_SIZE + 4096;
    raw = malloc(sizeof(head) + 16 + tr_total + 64);
    assert(raw);
    memcpy(raw, head, sizeof(head) - 1);
    off = sizeof(head) - 1;
    memcpy(raw + off, "1\r\nx\r\n0\r\n", 9);
    off += 9;
    size_t tr_start = off;
    while (off - tr_start < tr_total) {
        memcpy(raw + off, "X-T: aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa\r\n", 51);
        off += 51;
    }
    memcpy(raw + off, "\r\n", 2);
    off += 2;
    assert(feed_in_steps(raw, off, off, &req, &err) == CWIST_RECV_FATAL);
    assert(!req && err == CWIST_HTTP_PARSE_HEADER_OVERFLOW);
    assert(feed_in_steps(raw, off, 1000, &req, &err) == CWIST_RECV_FATAL);
    assert(!req && err == CWIST_HTTP_PARSE_HEADER_OVERFLOW);
    free(raw);
}

/* #1517: once the header block has been parsed, later reads only add body
 * bytes; the header block is not parsed again. The stash bytes of the
 * already-parsed request-line are overwritten between reads: a re-parse
 * would see the new path. */
static void check_header_parsed_once(void) {
    cwist_http_parse_error_t err;
    cwist_http_request *req = NULL;
    static const char *const heads[] = {
        "POST /aaa HTTP/1.1\r\nHost: x\r\nContent-Length: 10\r\n\r\n",
        "POST /aaa HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\n\r\n",
    };
    static const char *const first[] = {"01234", "5\r\n01234\r\n"};
    static const char *const rest[] = {"56789", "5\r\n56789\r\n0\r\n\r\n"};
    for (int i = 0; i < 2; i++) {
        cwist_http_async_conn_t c = {.fd = -1};
        stash_append(&c, heads[i], strlen(heads[i]));
        stash_append(&c, first[i], strlen(first[i]));
        assert(cwist_http_receive_request_nb(&c, &req, &err) == CWIST_RECV_NEED_MORE);
        assert(memcmp(c.rbuf, "POST /aaa", 9) == 0);
        memcpy(c.rbuf + 6, "zzz", 3);
        stash_append(&c, rest[i], strlen(rest[i]));
        assert(cwist_http_receive_request_nb(&c, &req, &err) == CWIST_RECV_OK);
        assert(req && strcmp(req->path->data, "/aaa") == 0);
        assert(req->body->size == 10 && memcmp(req->body->data, "0123456789", 10) == 0);
        assert(c.len == 0);
        cwist_http_request_destroy(req);
        conn_free(&c);
    }
}

#ifdef CWIST_TEST_WRAP
static bool obuf_has_408(const cwist_http_async_conn_t *c) {
    return c->obuf && c->olen >= 12 && memcmp(c->obuf, "HTTP/1.1 408", 12) == 0;
}

/* #1520: partial reads do not extend a request forever. The header block has
 * a total budget from its first byte; a body must keep making progress. */
static void check_receive_deadlines(void) {
    cwist_http_parse_error_t err;
    cwist_http_request *req = NULL;
    const uint32_t hdr_budget = CWIST_HTTP_HEADERS_TIMEOUT_MS / 1000;
    const uint32_t body_window = CWIST_HTTP_BODY_IDLE_TIMEOUT_MS / 1000;

    /* Header trickle: one byte every 10 s never completes the block. */
    cwist_http_async_conn_t c = {.fd = -1};
    static const char trickle[] = "GET / HTTP/1.1\r\nHost: x\r\nX-Slow: abcdefghijklmnop";
    cwist_recv_status_t st = CWIST_RECV_NEED_MORE;
    uint32_t start = g_fake_now;
    for (size_t i = 0; i < sizeof(trickle) - 1; i++) {
        stash_append(&c, trickle + i, 1);
        st = cwist_http_receive_request_nb(&c, &req, &err);
        if (st != CWIST_RECV_NEED_MORE) break;
        g_fake_now += 10;
    }
    assert(st == CWIST_RECV_FATAL && !req && err == CWIST_HTTP_PARSE_EOF);
    assert(g_fake_now - start > hdr_budget && g_fake_now - start <= hdr_budget + 10);
    assert(obuf_has_408(&c));
    conn_free(&c);

    /* A header block that completes inside the budget is served. */
    static const char slow_ok[] = "GET /ok HTTP/1.1\r\nHost: x\r\n\r\n";
    for (size_t i = 0; i < sizeof(slow_ok) - 1; i++) {
        stash_append(&c, slow_ok + i, 1);
        st = cwist_http_receive_request_nb(&c, &req, &err);
        if (st != CWIST_RECV_NEED_MORE) break;
        g_fake_now += 3;
    }
    assert(st == CWIST_RECV_OK && req && strcmp(req->path->data, "/ok") == 0);
    cwist_http_request_destroy(req);
    /* The next request on the connection gets a fresh budget. */
    g_fake_now += hdr_budget * 2;
    stash_append(&c, "GET /n", 6);
    assert(cwist_http_receive_request_nb(&c, &req, &err) == CWIST_RECV_NEED_MORE);
    g_fake_now += hdr_budget - 1;
    stash_append(&c, "ext HTTP/1.1\r\nHost: x\r\n\r\n", 25);
    assert(cwist_http_receive_request_nb(&c, &req, &err) == CWIST_RECV_OK);
    assert(req && strcmp(req->path->data, "/next") == 0 && !obuf_has_408(&c));
    cwist_http_request_destroy(req);
    conn_free(&c);

    /* Body trickle (Content-Length and chunked): one byte every 2 s. */
    static const char *const body_heads[] = {
        "POST / HTTP/1.1\r\nHost: x\r\nContent-Length: 100000\r\n\r\n",
        "POST / HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\n\r\n186a0\r\n",
    };
    for (int i = 0; i < 2; i++) {
        stash_append(&c, body_heads[i], strlen(body_heads[i]));
        assert(cwist_http_receive_request_nb(&c, &req, &err) == CWIST_RECV_NEED_MORE);
        start = g_fake_now;
        do {
            g_fake_now += 2;
            stash_append(&c, "b", 1);
            st = cwist_http_receive_request_nb(&c, &req, &err);
        } while (st == CWIST_RECV_NEED_MORE && g_fake_now - start < 10 * body_window);
        assert(st == CWIST_RECV_FATAL && !req && err == CWIST_HTTP_PARSE_EOF);
        assert(g_fake_now - start > body_window && g_fake_now - start <= body_window + 2);
        assert(obuf_has_408(&c));
        conn_free(&c);
    }

    /* A slow body that keeps making progress is not cut off. */
    size_t body_len = 8 * 32 * 1024;
    char *body = malloc(body_len);
    assert(body);
    memset(body, 'p', body_len);
    char head[128];
    int hn = snprintf(head, sizeof(head),
                      "POST /slow HTTP/1.1\r\nHost: x\r\nContent-Length: %zu\r\n\r\n", body_len);
    stash_append(&c, head, (size_t)hn);
    assert(cwist_http_receive_request_nb(&c, &req, &err) == CWIST_RECV_NEED_MORE);
    size_t piece = 32 * 1024;
    for (size_t off = 0; off < body_len; off += piece) {
        g_fake_now += body_window - 5;
        stash_append(&c, body + off, piece);
        st = cwist_http_receive_request_nb(&c, &req, &err);
        if (off + piece < body_len) assert(st == CWIST_RECV_NEED_MORE);
    }
    assert(st == CWIST_RECV_OK && req && req->body->size == body_len && !obuf_has_408(&c));
    cwist_http_request_destroy(req);
    conn_free(&c);
    free(body);
}
#endif

int main(void) {
    check_header_colon_whitespace();
    check_pipeline("GET /first HTTP/1.1\r\nHost: x\r\n\r\n", "");
    check_pipeline("POST /first HTTP/1.1\r\nHost: x\r\nContent-Length: 0\r\n\r\n", "");
    check_pipeline("POST /first HTTP/1.1\r\nHost: x\r\nContent-Length: 4\r\n\r\nbody", "body");
    check_pipeline(
        "POST /first HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\n\r\n4\r\nbody\r\n0\r\n\r\n",
        "body");
    check_header_limit_one_burst();
    check_chunked_line_and_trailer_limits();
    check_header_parsed_once();
#ifdef CWIST_TEST_WRAP
    check_receive_deadlines();
#else
    puts("receive deadline checks skipped: no --wrap support on this linker");
#endif
    puts("HTTP pipeline body isolation tests passed");
    return 0;
}
