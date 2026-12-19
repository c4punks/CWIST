#define _POSIX_C_SOURCE 200809L
#include "../src/net/http/tls_chain.c"

#include <assert.h>
#include <stdio.h>
#include <string.h>

static void assert_v4_blocked(const char *ip, bool expect_blocked) {
    struct sockaddr_in sin;
    memset(&sin, 0, sizeof(sin));
    sin.sin_family = AF_INET;
    assert(inet_pton(AF_INET, ip, &sin.sin_addr) == 1);
    assert(cwist_cert_ip_is_blocked((const struct sockaddr *)&sin) == expect_blocked);
}

static void assert_v6_blocked(const char *ip, bool expect_blocked) {
    struct sockaddr_in6 sin6;
    memset(&sin6, 0, sizeof(sin6));
    sin6.sin6_family = AF_INET6;
    assert(inet_pton(AF_INET6, ip, &sin6.sin6_addr) == 1);
    assert(cwist_cert_ip_is_blocked((const struct sockaddr *)&sin6) == expect_blocked);
}

int main(void) {
    /* Blocked IPv4 ranges */
    assert_v4_blocked("127.0.0.1", true);
    assert_v4_blocked("127.255.255.254", true);
    assert_v4_blocked("10.0.0.1", true);
    assert_v4_blocked("172.16.0.1", true);
    assert_v4_blocked("172.31.255.255", true);
    assert_v4_blocked("192.168.1.1", true);
    assert_v4_blocked("169.254.169.254", true);
    assert_v4_blocked("0.0.0.0", true);
    assert_v4_blocked("100.64.0.1", true);
    assert_v4_blocked("224.0.0.1", true);
    assert_v4_blocked("240.0.0.1", true);
    /* Public IPv4 allowed */
    assert_v4_blocked("93.184.216.34", false);
    assert_v4_blocked("1.1.1.1", false);
    assert_v4_blocked("172.32.0.1", false);

    /* Blocked IPv6 ranges */
    assert_v6_blocked("::", true);
    assert_v6_blocked("::1", true);
    assert_v6_blocked("fc00::1", true);
    assert_v6_blocked("fd12:3456::1", true);
    assert_v6_blocked("fe80::1", true);
    assert_v6_blocked("ff02::1", true);
    assert_v6_blocked("::ffff:127.0.0.1", true);
    assert_v6_blocked("::ffff:169.254.169.254", true);
    assert_v6_blocked("64:ff9b::10.0.0.1", true);
    assert_v6_blocked("64:ff9b:1::1", true);
    assert_v6_blocked("2002:c000:0201::1", true);
    assert_v6_blocked("2001:0000:4136:e378::1", true);
    assert_v6_blocked("fec0::1", true);
    /* Public IPv6 allowed */
    assert_v6_blocked("2606:2800:220:1:248:1893:25c8:1946", false);
    assert_v6_blocked("::ffff:1.1.1.1", false);

    /* URL parser */
    char host[128];
    int port = 0;
    assert(cwist_cert_url_parse_host_port("http://example.com/ca.cer", host, sizeof(host), &port));
    assert(strcmp(host, "example.com") == 0 && port == 80);
    assert(cwist_cert_url_parse_host_port("https://[::1]:8443/ca", host, sizeof(host), &port));
    assert(strcmp(host, "::1") == 0 && port == 8443);
    assert(!cwist_cert_url_parse_host_port("http://user:pass@example.com/ca", host, sizeof(host), &port));
    assert(!cwist_cert_url_parse_host_port("file:///etc/passwd", host, sizeof(host), &port));

    /* Fetch rejects loopback, metadata, private, and non-HTTP URLs immediately */
    cwist_cert_fetch_buffer buf = {0};
    assert(!cwist_fetch_cert_url("http://127.0.0.1:8080/cert.der", &buf));
    assert(!cwist_fetch_cert_url("http://[::1]:8080/cert.der", &buf));
    assert(!cwist_fetch_cert_url("http://169.254.169.254/latest/meta-data/", &buf));
    assert(!cwist_fetch_cert_url("http://10.0.0.1/cert.der", &buf));
    assert(!cwist_fetch_cert_url("http://192.168.1.1/cert.der", &buf));
    assert(!cwist_fetch_cert_url("file:///etc/passwd", &buf));

    puts("test_tls_chain_ssrf: OK");
    return 0;
}
