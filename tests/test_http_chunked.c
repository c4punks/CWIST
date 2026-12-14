#include <cwist/net/http/http.h>
#include <stdio.h>
#include <string.h>
#include <assert.h>
#include <unistd.h>
#include <sys/socket.h>
#include <pthread.h>

void test_chunked_parsing() {
    printf("Testing chunked transfer encoding...\n");

    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);

    const char *request = "POST /upload HTTP/1.1\r\n"
                          "Host: localhost\r\n"
                          "Transfer-Encoding: chunked\r\n"
                          "\r\n"
                          "5\r\n"
                          "Hello\r\n"
                          "6\r\n"
                          " World\r\n"
                          "0\r\n"
                          "\r\n";

    size_t req_len = strlen(request);
    ssize_t written = write(sv[1], request, req_len);
    assert(written == (ssize_t)req_len);
    close(sv[1]);

    char buf[4096];
    memset(buf, 0, sizeof(buf));
    size_t buf_len = 0;
    cwist_http_request *req = cwist_http_receive_request(sv[0], buf, sizeof(buf), &buf_len, NULL);
    close(sv[0]);

    assert(req != NULL);
    assert(req->body != NULL);
    assert(strcmp(req->body->data, "Hello World") == 0);
    assert(req->body->size == 11);

    cwist_http_request_destroy(req);
    printf("Passed chunked transfer encoding.\n");
}

void test_chunked_with_trailers() {
    printf("Testing chunked with trailers...\n");

    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);

    const char *request = "POST /upload HTTP/1.1\r\n"
                          "Host: localhost\r\n"
                          "Transfer-Encoding: chunked\r\n"
                          "\r\n"
                          "4\r\n"
                          "test\r\n"
                          "0\r\n"
                          "X-Trailer: value\r\n"
                          "\r\n";

    size_t req_len = strlen(request);
    ssize_t written = write(sv[1], request, req_len);
    assert(written == (ssize_t)req_len);
    close(sv[1]);

    char buf[4096];
    memset(buf, 0, sizeof(buf));
    size_t buf_len = 0;
    cwist_http_request *req = cwist_http_receive_request(sv[0], buf, sizeof(buf), &buf_len, NULL);
    close(sv[0]);

    assert(req != NULL);
    assert(req->body != NULL);
    assert(strcmp(req->body->data, "test") == 0);
    assert(req->body->size == 4);

    cwist_http_request_destroy(req);
    printf("Passed chunked with trailers.\n");
}

void test_chunked_rejects_corrupted_boundary() {
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    const char *request =
        "POST /upload HTTP/1.1\r\nHost: localhost\r\nTransfer-Encoding: chunked\r\n\r\n"
        "4junk\r\ntest\r\n0\r\n\r\n";
    assert(write(sv[1], request, strlen(request)) == (ssize_t)strlen(request));
    close(sv[1]);
    char buf[4096] = {0};
    size_t buf_len = 0;
    assert(cwist_http_receive_request(sv[0], buf, sizeof(buf), &buf_len, NULL) == NULL);
    close(sv[0]);
    puts("Rejected corrupted chunk boundary.");
}

/* Writes the head, the last chunk, then 1 MiB of trailer lines. */
static void *endless_trailer_writer(void *arg) {
    int fd = *(int *)arg;
    const char *head = "POST /upload HTTP/1.1\r\nHost: localhost\r\nTransfer-Encoding: chunked\r\n"
                       "\r\n0\r\n";
    (void)send(fd, head, strlen(head), MSG_NOSIGNAL);
    char lines[4096];
    for (size_t i = 0; i + 6 <= sizeof(lines); i += 6) memcpy(lines + i, "a: b\r\n", 6);
    size_t line_bytes = (sizeof(lines) / 6) * 6;
    for (int i = 0; i < 256; i++) {
        if (send(fd, lines, line_bytes, MSG_NOSIGNAL) < 0) break;
    }
    (void)send(fd, "\r\n", 2, MSG_NOSIGNAL);
    close(fd);
    return NULL;
}

/* #1590: the blocking chunked reader bounds the trailer section like the
 * async one (#1516) instead of reading trailer lines forever. */
void test_chunked_trailer_section_is_bounded() {
    int sv[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    pthread_t writer;
    assert(pthread_create(&writer, NULL, endless_trailer_writer, &sv[1]) == 0);
    char buf[4096] = {0};
    size_t buf_len = 0;
    cwist_http_request *req = cwist_http_receive_request(sv[0], buf, sizeof(buf), &buf_len, NULL);
    assert(req == NULL);
    close(sv[0]);
    assert(pthread_join(writer, NULL) == 0);
    puts("Rejected an oversized trailer section.");
}

int main(void) {
    test_chunked_parsing();
    test_chunked_with_trailers();
    test_chunked_rejects_corrupted_boundary();
    test_chunked_trailer_section_is_bounded();
    printf("All chunked encoding tests passed.\n");
    return 0;
}
