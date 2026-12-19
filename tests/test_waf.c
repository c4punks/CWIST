#include <cwist/sys/app/waf.h>
#include <cwist/net/http/http.h>
#include <cwist/core/mem/alloc.h>
#include <assert.h>
#include <stdio.h>
#include <string.h>

static int called;
static void next(cwist_http_request *req, cwist_http_response *res) {
    (void)req;
    (void)res;
    ++called;
}

static void test_signatures_are_rejected(void) {
    const char *bad[] = {"<ScRiPt>alert(1)</script>", "UNION SELECT password", "x' OR 1=1 --",
                         "javascript:alert(1)"};
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); ++i)
        assert(!cwist_waf_is_safe(bad[i], strlen(bad[i])));
    assert(cwist_waf_is_safe("search=flowers&sort=price", strlen("search=flowers&sort=price")));
    assert(cwist_waf_is_safe("*/*", 3));
    assert(cwist_waf_is_safe("2026--report", 12));
}

static void check_request(cwist_http_request *req, bool expected_safe) {
    cwist_middleware_func waf = cwist_mw_waf_lite();
    cwist_http_response *res = cwist_http_response_create();
    assert(res != NULL);
    called = 0;
    waf(req, res, next);
    assert((called == 1) == expected_safe);
    if (!expected_safe) assert(res->status_code == CWIST_HTTP_BAD_REQUEST);
    cwist_http_response_destroy(res);
    cwist_http_request_destroy(req);
}

static void test_middleware_rejects_and_allows(void) {
    cwist_http_request *req = cwist_http_request_create();
    cwist_sstring_assign(req->body, "q=<script>alert(1)</script>");
    check_request(req, false);

    req = cwist_http_request_create();
    cwist_sstring_assign(req->body, "name=Jane+Doe");
    check_request(req, true);

    req = cwist_http_request_create();
    cwist_sstring_assign(req->path, "/%3Cscript%3Ealert(1)%3C/script%3E");
    check_request(req, false);

    req = cwist_http_request_create();
    cwist_sstring_assign(req->query, "q=1+union+select+password");
    check_request(req, false);

    req = cwist_http_request_create();
    cwist_sstring_assign(req->query, "q=1%20union%20select%20password");
    check_request(req, false);

    req = cwist_http_request_create();
    cwist_sstring_assign(req->body, "q=1%20union%20select%20password");
    cwist_http_header_add(&req->headers, "Content-Type", "application/x-www-form-urlencoded");
    check_request(req, false);

    req = cwist_http_request_create();
    cwist_sstring_assign(req->path, "/2026--report");
    cwist_sstring_assign(req->query, "q=ordinary");
    cwist_sstring_assign(req->body, "body { --foreground: #fff; }");
    cwist_http_header_add(&req->headers, "Accept", "text/html,application/xhtml+xml,*/*;q=0.8");
    check_request(req, true);
}

static void check_body(const char *content_type, const char *body, bool expected_safe) {
    cwist_http_request *req = cwist_http_request_create();
    assert(req != NULL);
    cwist_sstring_assign(req->body, body);
    if (content_type) cwist_http_header_add(&req->headers, "Content-Type", content_type);
    check_request(req, expected_safe);
}

/* #1509: JSON escapes, unlisted content types and whitespace/comment variants
 * used to slip past the signatures. */
static void test_bypass_variants(void) {
    const char *bad[] = {"1 union  select password", "1 union/**/select password",
                         "1 UNION\tSELECT password", "1 union\r\n select x",
                         "1 union/* c */ /**/select x", "1 union/*!50000select*/ x",
                         "'or 1=1--", "x' OR '1'='1", "x'   or   '1'='1",
                         "1 UNION ALL SELECT x"};
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); ++i) {
        if (cwist_waf_is_safe(bad[i], strlen(bad[i]))) {
            fprintf(stderr, "not rejected: %s\n", bad[i]);
            assert(0);
        }
    }
    const char *good[] = {"plain   text with   spaces", "a/b/c", "price: 3 / 4",
                          "color 1 = 1", "/* just a comment */", "Bob's order"};
    for (size_t i = 0; i < sizeof(good) / sizeof(good[0]); ++i) {
        if (!cwist_waf_is_safe(good[i], strlen(good[i]))) {
            fprintf(stderr, "false positive: %s\n", good[i]);
            assert(0);
        }
    }

    check_body("application/json", "{\"q\":\"<script>alert(1)</script>\"}", false);
    check_body("application/json", "{\"q\":\"\\u003cscript>alert(1)\\u003c/script>\"}", false);
    check_body("application/json", "{\"q\":\"\\u003CSCRIPT>\"}", false);
    check_body("application/json", "{\"q\":\"1 union\\u0020select 2\"}", false);
    check_body("application/json", "{\"q\":\"a\\nb \\u00e9 \\\"quoted\\\"\"}", true);
    /* An escaped backslash followed by "u003c" decodes to text, not '<'. */
    check_body("application/json", "{\"q\":\"\\\\u003cscript\"}", true);
    check_body("application/x-json", "{\"q\":\"<script>alert(1)</script>\"}", false);
    check_body("application/yaml", "q: <script>alert(1)</script>", false);
    check_body("application/csp-report", "{\"x\":\"\\u003cscript\"}", false);
    check_body("text/plain", "1 union  select password", false);
    check_body("text/plain", "1 union/**/select password", false);
    check_body("text/plain", "x' OR '1'='1", false);
    /* Opaque binary types are still passed unscanned. */
    check_body("application/octet-stream", "<script>", true);
    check_body("image/png", "<script>", true);
    check_body("application/vnd.api+json", "{\"q\":\"<script>\"}", false);
    /* #1700: unclosed and closed SQL block comments must not hide payloads
     * or control bytes from scanning. */
    const char *comment_bad[] = {
        "/* <script>alert(1)</script>",
        "/* <script>alert(1)</script> */",
        "/* comment union select password",
        "/* safe */ <script>alert(1)</script>",
    };
    for (size_t i = 0; i < sizeof(comment_bad) / sizeof(comment_bad[0]); ++i) {
        if (cwist_waf_is_safe(comment_bad[i], strlen(comment_bad[i]))) {
            fprintf(stderr, "comment bypass not rejected: %s\n", comment_bad[i]);
            assert(0);
        }
    }
    static const char comment_ctrl[] = "/* \x01 */";
    assert(!cwist_waf_is_safe(comment_ctrl, sizeof(comment_ctrl) - 1));
    assert(cwist_waf_is_safe("/* just a comment */", 20));
    assert(cwist_waf_is_safe("*/*", 3));

    /* #1700: multipart field with empty filename must still be scanned when
     * its content type is text or omitted. */
    check_body("multipart/form-data; boundary=B",
               "--B\r\n"
               "Content-Disposition: form-data; name=\"q\"; filename=\"\"\r\n"
               "Content-Type: text/plain\r\n\r\n"
               "<script>alert(1)</script>\r\n--B--\r\n",
               false);
    check_body("multipart/form-data; boundary=B",
               "--B\r\n"
               "Content-Disposition: form-data; name=\"q\"; filename=\"\"\r\n\r\n"
               "1 union select password\r\n--B--\r\n",
               false);
    check_body("multipart/form-data; boundary=B",
               "--B\r\n"
               "Content-Disposition: form-data; name=\"q\"; filename=\"\"\r\n"
               "Content-Type: text/plain\r\n\r\n"
               "ordinary field value\r\n--B--\r\n",
               true);
}

static void test_html_escape(void) {
    char *escaped = cwist_sanitize_html("<a href='x'>&\"");
    assert(escaped && strcmp(escaped, "&lt;a href=&#39;x&#39;&gt;&amp;&quot;") == 0);
    cwist_free(escaped);
}

int main(void) {
    test_signatures_are_rejected();
    test_middleware_rejects_and_allows();
    test_bypass_variants();
    test_html_escape();
    puts("All WAF tests passed.");
}
