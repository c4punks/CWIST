package main

import (
	"bytes"
	"fmt"
	"strings"
	"time"
)

// HTTP/1.1 request handling. Cases already in scripts/ci/h1probe.py, the C
// parser tests (tests/test_http.c, tests/test_http_chunked.c) or the REDbot
// run are not repeated here.

const (
	probe = "Http11Probe"            // github.com/http-arena/Http11Probe
	cispa = "cispa http-conformance" // github.com/cispa/http-conformance
)

const (
	hP   = "POST / HTTP/1.1\r\nHost: x\r\n"
	hT   = hP + "Transfer-Encoding: chunked\r\n\r\n"
	hG   = "GET / HTTP/1.1\r\nHost: x\r\n\r\n" // follow-up request
	hS   = "GET /static/a.txt HTTP/1.1\r\nHost: x\r\n"
	b23  = "D\r\nhello-bananas\r\n0\r\n\r\n"
	wsKV = "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\n"
)

// h1 describes one raw request and what may come back.
type h1 struct {
	id, src, rfc, name string
	raw                string
	allowed            []int // acceptable status of the first final response
	// rejectClose: a 4xx/5xx answer must also close the connection
	// (RFC 9112 section 6.3 for framing errors).
	rejectClose bool
	// body: when the first final response is 2xx, its content must be this.
	body *string
	// then: when the first final response is 2xx, the statuses of the
	// responses that must follow on the same connection (a pipelined
	// follow-up request proves where the server thinks the body ended).
	then []int
	// thenOnReject: like then, but also when the first response is an error
	// that leaves the connection open.
	thenOnReject []int
	head         bool // the first request is HEAD
	xfail        string
}

func str(s string) *string { return &s }

func (c h1) run(target string) error {
	ex, err := exchangeOpt(target, []byte(c.raw), 1500*time.Millisecond, c.head)
	if err != nil {
		return err
	}
	finals := ex.Finals()
	if len(finals) == 0 {
		if ex.Closed {
			return fmt.Errorf("connection closed with no response")
		}
		return fmt.Errorf("no response")
	}
	first := finals[0]
	ok := false
	for _, s := range c.allowed {
		ok = ok || first.Status == s
	}
	if !ok {
		return fmt.Errorf("status %d, expected %s", first.Status, statusList(c.allowed))
	}
	rest := finals[1:]
	want := []int(nil)
	if first.Status < 300 {
		if c.body != nil && string(first.Body) != *c.body {
			return fmt.Errorf("status %d with content %q, expected %q", first.Status, trunc(first.Body), *c.body)
		}
		want = c.then
	} else {
		if c.rejectClose && !ex.Closed {
			return fmt.Errorf("status %d but the connection stayed open", first.Status)
		}
		if c.rejectClose {
			want = nil
		} else {
			want = c.thenOnReject
		}
	}
	if len(rest) != len(want) {
		return fmt.Errorf("%d responses (statuses %s), expected %d", len(finals), statusesOf(finals), 1+len(want))
	}
	for i, r := range rest {
		if r.Status != want[i] {
			return fmt.Errorf("response %d has status %d, expected %d", i+2, r.Status, want[i])
		}
	}
	return nil
}

func trunc(b []byte) string {
	if len(b) > 40 {
		return string(b[:40]) + "..."
	}
	return string(b)
}

var h1Cases = []h1{
	// Content-Length (RFC 9110 section 8.6, RFC 9112 section 6.3).
	{id: "h1-01", src: probe + " SMUG-CL-LEADING-ZEROS-OCTAL", rfc: "RFC 9110 section 8.6",
		name: "Content-Length 0200 is decimal", raw: hP + "Content-Length: 0200\r\n\r\n" + strings.Repeat("a", 200) + hG,
		allowed: []int{200, 400}, rejectClose: true, body: str(strings.Repeat("a", 200)), then: []int{200}},
	{id: "h1-02", src: probe + " SMUG-CL-LEADING-ZEROS", rfc: "RFC 9110 section 8.6",
		name: "Content-Length 005", raw: hP + "Content-Length: 005\r\n\r\nhello" + hG,
		allowed: []int{200, 400}, rejectClose: true, body: str("hello"), then: []int{200}},
	{id: "h1-03", src: probe + " SMUG-CL-TRAILING-SPACE", rfc: "RFC 9110 section 5.5",
		name: "Content-Length with trailing OWS", raw: hP + "Content-Length: 5 \r\n\r\nhello" + hG,
		allowed: []int{200, 400}, rejectClose: true, body: str("hello"), then: []int{200}},
	{id: "h1-04", src: probe + " MAL-CL-TAB-BEFORE-VALUE", rfc: "RFC 9110 section 5.5",
		name: "Content-Length with a tab before the value", raw: hP + "Content-Length:\t5\r\n\r\nhello" + hG,
		allowed: []int{200, 400}, rejectClose: true, body: str("hello"), then: []int{200}},
	{id: "h1-05", src: probe + " SMUG-CL-COMMA-DIFFERENT", rfc: "RFC 9112 section 6.3",
		name: "Content-Length list with different values", raw: hP + "Content-Length: 5, 10\r\n\r\nhello",
		allowed: []int{400}, rejectClose: true},
	{id: "h1-06", src: probe + " SMUG-CL-COMMA-SAME", rfc: "RFC 9110 section 8.6",
		name: "Content-Length list with equal values", raw: hP + "Content-Length: 5, 5\r\n\r\nhello" + hG,
		allowed: []int{200, 400}, rejectClose: true, body: str("hello"), then: []int{200}},
	{id: "h1-07", src: probe + " SMUG-CL-HEX-PREFIX", rfc: "RFC 9112 section 6.3",
		name: "Content-Length 0x5", raw: hP + "Content-Length: 0x5\r\n\r\nhello",
		allowed: []int{400}, rejectClose: true},
	{id: "h1-08", src: probe + " SMUG-CL-INTERNAL-SPACE", rfc: "RFC 9112 section 6.3",
		name: "Content-Length 1 0", raw: hP + "Content-Length: 1 0\r\n\r\nhello12345",
		allowed: []int{400}, rejectClose: true},
	{id: "h1-09", src: probe + " MAL-CL-EMPTY", rfc: "RFC 9112 section 6.3",
		name: "empty Content-Length", raw: hP + "Content-Length: \r\n\r\n",
		allowed: []int{400}, rejectClose: true},
	{id: "h1-10", src: probe + " MAL-CL-OVERFLOW", rfc: "RFC 9112 section 6.3",
		name: "Content-Length 2^64+5 does not wrap to 5", raw: hP + "Content-Length: 18446744073709551621\r\n\r\nhello",
		allowed: []int{400, 413}, rejectClose: true},

	// Transfer-Encoding (RFC 9112 sections 6.1, 6.3, 7).
	{id: "h1-11", src: probe + " SMUG-TE-XCHUNKED", rfc: "RFC 9112 section 6.3",
		name: "Transfer-Encoding xchunked with Content-Length", raw: hP + "Transfer-Encoding: xchunked\r\nContent-Length: 5\r\n\r\nhello",
		allowed: []int{400, 501}, rejectClose: true},
	{id: "h1-12", src: probe + " SMUG-TE-IDENTITY", rfc: "RFC 9112 section 6.3",
		name: "Transfer-Encoding identity with Content-Length", raw: hP + "Transfer-Encoding: identity\r\nContent-Length: 5\r\n\r\nhello",
		allowed: []int{400, 501}, rejectClose: true},
	{id: "h1-13", src: probe + " SMUG-TE-EMPTY-VALUE", rfc: "RFC 9112 section 6.3",
		name: "empty Transfer-Encoding with Content-Length", raw: hP + "Transfer-Encoding: \r\nContent-Length: 5\r\n\r\nhello",
		allowed: []int{400, 501}, rejectClose: true},
	{id: "h1-14", src: probe + " SMUG-TE-DUPLICATE-HEADERS", rfc: "RFC 9112 section 6.3",
		name: "Transfer-Encoding lines combining to chunked, identity", raw: hP + "Transfer-Encoding: chunked\r\nTransfer-Encoding: identity\r\nContent-Length: 5\r\n\r\nhello",
		allowed: []int{400, 501}, rejectClose: true},
	{id: "h1-15", src: probe + " SMUG-TE-CASE-MISMATCH", rfc: "RFC 9112 section 7",
		name: "Transfer-Encoding Chunked is chunked", raw: hP + "Transfer-Encoding: Chunked\r\n\r\n5\r\nhello\r\n0\r\n\r\n" + hG,
		allowed: []int{200}, body: str("hello"), then: []int{200}},
	{id: "h1-16", src: probe + " SMUG-TE-VTAB", rfc: "RFC 9112 section 6.3",
		name: "vertical tab before chunked", raw: hP + "Transfer-Encoding: \x0bchunked\r\nContent-Length: 5\r\n\r\nhello",
		allowed: []int{400, 501}, rejectClose: true},
	{id: "h1-17", src: probe + " SMUG-TE-FORMFEED", rfc: "RFC 9112 section 6.3",
		name: "form feed before chunked", raw: hP + "Transfer-Encoding: \x0cchunked\r\nContent-Length: 5\r\n\r\nhello",
		allowed: []int{400, 501}, rejectClose: true},
	{id: "h1-18", src: probe + " SMUG-CHUNKED-WITH-PARAMS", rfc: "RFC 9112 section 7.1",
		name: "chunked with a parameter", raw: hP + "Transfer-Encoding: chunked;ext=val\r\n\r\n5\r\nhello\r\n0\r\n\r\n" + hG,
		allowed: []int{200, 400}, rejectClose: true, body: str("hello"), then: []int{200}},
	{id: "h1-19", src: probe + " SMUG-TRANSFER_ENCODING", rfc: "RFC 9110 section 5.1",
		name: "Transfer_Encoding is not Transfer-Encoding", raw: hP + "Transfer_Encoding: chunked\r\nContent-Length: 5\r\n\r\nhello" + hG,
		allowed: []int{200, 400}, rejectClose: true, body: str("hello"), then: []int{200}},
	{id: "h1-20", src: probe + " NORM-UNDERSCORE-CL", rfc: "RFC 9110 section 5.1",
		name: "Content_Length is not Content-Length", raw: hP + "Content-Length: 11\r\nContent_Length: 99\r\n\r\nhello world" + hG,
		allowed: []int{200, 400}, rejectClose: true, body: str("hello world"), then: []int{200}},
	{id: "h1-21", src: probe + " NORM-CASE-TE", rfc: "RFC 9112 section 6.1",
		name: "TRANSFER-ENCODING with Content-Length", raw: hP + "Content-Length: 11\r\nTRANSFER-ENCODING: chunked\r\n\r\nhello world",
		allowed: []int{400}, rejectClose: true},

	// Chunked framing (RFC 9112 section 7.1).
	{id: "h1-22", src: probe + " SMUG-CHUNK-HEX-PREFIX", rfc: "RFC 9112 section 7.1",
		name: "chunk size 0x5", raw: hT + "0x5\r\nhello\r\n0\r\n\r\n", allowed: []int{400}, rejectClose: true},
	{id: "h1-23", src: probe + " SMUG-CHUNK-SIZE-PLUS", rfc: "RFC 9112 section 7.1",
		name: "chunk size +5", raw: hT + "+5\r\nhello\r\n0\r\n\r\n", allowed: []int{400}, rejectClose: true},
	{id: "h1-24", src: probe + " SMUG-CHUNK-INVALID-SIZE-DESYNC", rfc: "RFC 9112 section 7.1",
		name: "chunk size +0 then a smuggled request", raw: hT + "+0\r\n\r\nXGET / HTTP/1.1\r\nHost: x\r\n\r\n",
		allowed: []int{400}, rejectClose: true},
	{id: "h1-25", src: probe + " SMUG-CHUNK-LEADING-SP", rfc: "RFC 9112 section 7.1",
		name: "chunk size with a leading space", raw: hT + " 5\r\nhello\r\n0\r\n\r\n", allowed: []int{400}, rejectClose: true},
	{id: "h1-26", src: probe + " SMUG-CHUNK-NEGATIVE", rfc: "RFC 9112 section 7.1",
		name: "chunk size -1", raw: hT + "-1\r\nhello\r\n0\r\n\r\n", allowed: []int{400}, rejectClose: true},
	{id: "h1-27", src: probe + " SMUG-CHUNK-BARE-SEMICOLON", rfc: "RFC 9112 section 7.1.1",
		name: "chunk extension without a name", raw: hT + "5;\r\nhello\r\n0\r\n\r\n" + hG,
		allowed: []int{200, 400}, rejectClose: true, body: str("hello"), then: []int{200}},
	{id: "h1-28", src: probe + " (grammar check next to SMUG-CHUNK-SIZE-TRAILING-OWS)", rfc: "RFC 9112 section 7.1.1",
		name: "BWS before a chunk extension is valid", raw: hT + "5 ;a=b\r\nhello\r\n0\r\n\r\n" + hG,
		allowed: []int{200}, body: str("hello"), then: []int{200}},
	{id: "h1-29", src: probe + " SMUG-CHUNK-EXT-LF", rfc: "RFC 9112 section 2.2",
		name: "bare LF ending a chunk extension", raw: hT + "5;x\nABCDE\r\n0\r\n\r\n\r\n0\r\n\r\n",
		allowed: []int{200, 400}, rejectClose: true, body: str("ABCDE")},
	{id: "h1-30", src: probe + " SMUG-CHUNK-LF-TERM", rfc: "RFC 9112 section 2.2",
		name: "bare LF after chunk data", raw: hT + "5\r\nhello\n0\r\n\r\n",
		allowed: []int{200, 400}, rejectClose: true, body: str("hello")},
	{id: "h1-31", src: probe + " SMUG-CHUNK-BARE-CR-TERM", rfc: "RFC 9112 section 2.2",
		name: "bare CR ending a chunk size", raw: hT + "5\rhello\r\n0\r\n\r\n", allowed: []int{400}, rejectClose: true},
	{id: "h1-32", src: probe + " SMUG-CHUNK-EXT-CR", rfc: "RFC 9112 section 2.2",
		name: "bare CR in a chunk extension", raw: hT + "5;a\rX\r\nhello\r\n0\r\n\r\n",
		allowed: []int{200, 400}, rejectClose: true, body: str("hello")},
	{id: "h1-33", src: probe + " SMUG-CHUNK-EXT-CTRL", rfc: "RFC 9112 section 7.1.1",
		name: "NUL in a chunk extension", raw: hT + "5;\x00ext\r\nhello\r\n0\r\n\r\n",
		allowed: []int{200, 400}, rejectClose: true, body: str("hello")},
	{id: "h1-34", src: probe + " SMUG-TRAILER-CL", rfc: "RFC 9110 section 6.5.1",
		name: "Content-Length in the trailer does not reframe", raw: hT + "5\r\nhello\r\n0\r\nContent-Length: 50\r\n\r\n" + hG,
		allowed: []int{200, 400}, rejectClose: true, body: str("hello"), then: []int{200}},
	{id: "h1-35", src: probe + " SMUG-TRAILER-TE", rfc: "RFC 9110 section 6.5.1",
		name: "Transfer-Encoding in the trailer does not reframe", raw: hT + "5\r\nhello\r\n0\r\nTransfer-Encoding: chunked\r\n\r\n" + hG,
		allowed: []int{200, 400}, rejectClose: true, body: str("hello"), then: []int{200}},

	// Body consumption: the follow-up request proves where the body ended.
	{id: "h1-36", src: probe + " SMUG-GET-CL-BODY-DESYNC", rfc: "RFC 9112 section 6.3",
		name: "GET with a body", raw: "GET / HTTP/1.1\r\nHost: x\r\nContent-Length: 5\r\n\r\nhello" + hG,
		allowed: []int{200, 400}, rejectClose: true, then: []int{200}},
	{id: "h1-37", src: probe + " SMUG-HEAD-CL-BODY", rfc: "RFC 9112 section 6.3",
		name: "HEAD with a body", raw: "HEAD / HTTP/1.1\r\nHost: x\r\nContent-Length: 5\r\n\r\nhello" + hG,
		allowed: []int{200, 400}, rejectClose: true, head: true, body: str(""), then: []int{200}},
	{id: "h1-38", src: probe + " SMUG-OPTIONS-CL-BODY-DESYNC", rfc: "RFC 9112 section 6.3",
		name: "body on a 405 answer is consumed", raw: "OPTIONS / HTTP/1.1\r\nHost: x\r\nContent-Length: 5\r\n\r\nhello" + hG,
		allowed: []int{200, 204, 400, 405}, then: []int{200}, thenOnReject: []int{200}},
	{id: "h1-39", src: probe + " (404 variant of SMUG-GET-CL-BODY-DESYNC)", rfc: "RFC 9112 section 6.3",
		name: "body on a 404 answer is consumed", raw: "GET /nope HTTP/1.1\r\nHost: x\r\nContent-Length: 5\r\n\r\nhello" + hG,
		allowed: []int{404}, thenOnReject: []int{200}},
	{id: "h1-40", src: probe + " SMUG-CL0-BODY-POISON", rfc: "RFC 9112 section 6.2",
		name: "Content-Length 0 then garbage is a new request", raw: hP + "Content-Length: 0\r\n\r\nXGET / HTTP/1.1\r\nHost: x\r\n\r\n",
		allowed: []int{200}, body: str(""), then: []int{501}},

	// Host and request-line.
	{id: "h1-41", src: probe + " SMUG-MULTIPLE-HOST-COMMA", rfc: "RFC 9112 section 3.2",
		name: "Host with a list", raw: "GET / HTTP/1.1\r\nHost: x, other.example.com\r\n\r\n", allowed: []int{400}},
	{id: "h1-42", src: probe + " COMP-HOST-WITH-USERINFO", rfc: "RFC 9112 section 3.2",
		name: "Host with userinfo", raw: "GET / HTTP/1.1\r\nHost: user@x\r\n\r\n", allowed: []int{400}},
	{id: "h1-43", src: probe + " COMP-HOST-WITH-PATH", rfc: "RFC 9112 section 3.2",
		name: "Host with a path", raw: "GET / HTTP/1.1\r\nHost: x/path\r\n\r\n", allowed: []int{400}},
	{id: "h1-44", src: cispa + " code_400_after_bad_host_request", rfc: "RFC 9112 section 3.2",
		name: "Host ###", raw: "GET / HTTP/1.1\r\nHost: ###\r\n\r\n", allowed: []int{400}},
	{id: "h1-45", src: probe + " COMP-HOST-EMPTY-ABSOLUTE-FORM", rfc: "RFC 9112 section 3.2.2",
		name: "empty Host with an absolute-form target", raw: "GET http://x/ HTTP/1.1\r\nHost: \r\n\r\n", allowed: []int{200}},
	{id: "h1-46", src: probe + " RFC9112-3-CR-ONLY-LINE-ENDING", rfc: "RFC 9112 section 2.2",
		name: "bare CR ending the request-line", raw: "GET / HTTP/1.1\rHost: x\r\n\r\n", allowed: []int{400}},
	{id: "h1-47", src: probe + " COMP-VERSION-LEADING-ZEROS", rfc: "RFC 9112 section 2.3",
		name: "HTTP/01.01", raw: "GET / HTTP/01.01\r\nHost: x\r\n\r\n", allowed: []int{400}},
	{id: "h1-48", src: probe + " RFC9112-3-MULTI-SP-REQUEST-LINE", rfc: "RFC 9112 section 3",
		name: "two spaces in the request-line", raw: "GET  / HTTP/1.1\r\nHost: x\r\n\r\n", allowed: []int{200, 400}},
	{id: "h1-49", src: probe + " MAL-NUL-IN-URL", rfc: "RFC 9112 section 3.2",
		name: "NUL in the target", raw: "GET /static/a.txt\x00x HTTP/1.1\r\nHost: x\r\n\r\n", allowed: []int{400}},
	{id: "h1-50", src: probe + " MAL-NON-ASCII-HEADER-NAME", rfc: "RFC 9110 section 5.1",
		name: "non-ASCII field name", raw: "GET / HTTP/1.1\r\nHost: x\r\nX-T\xc3\xabst: value\r\n\r\n", allowed: []int{400}},
	{id: "h1-51", src: probe + " COMP-LONG-URL-OK", rfc: "RFC 9112 section 3",
		name: "request-line of 7900 octets is read", raw: "GET /" + strings.Repeat("a", 7900) + " HTTP/1.1\r\nHost: x\r\n\r\n", allowed: []int{404}},

	// Methods, ranges, conditionals.
	{id: "h1-52", src: probe + " COMP-POST-NO-CL-NO-TE", rfc: "RFC 9112 section 6.3",
		name: "POST without framing has no content", raw: "POST / HTTP/1.1\r\nHost: x\r\n\r\n" + hG,
		allowed: []int{200}, body: str(""), then: []int{200}},
	{id: "h1-53", src: probe + " COMP-RANGE-POST", rfc: "RFC 9110 section 14.2",
		name: "Range on POST is ignored", raw: hP + "Content-Length: 5\r\nRange: bytes=0-2\r\n\r\nhello",
		allowed: []int{200}, body: str("hello")},
	{id: "h1-54", src: probe + " (unit variant of COMP-RANGE-INVALID)", rfc: "RFC 9110 section 14.2",
		name: "Range with an unknown unit is ignored", raw: hS + "Range: lines=0-1\r\n\r\n",
		allowed: []int{200}, body: str("hello static\n")},
	{id: "h1-55", src: cispa + " (If-Modified-Since validity)", rfc: "RFC 9110 section 13.1.3",
		name: "invalid If-Modified-Since is ignored", raw: hS + "If-Modified-Since: not-a-date\r\n\r\n",
		allowed: []int{200}, body: str("hello static\n")},

	// Connection management.
	{id: "h1-56", src: probe + " COMP-CONNECTION-CLOSE-PIPELINED", rfc: "RFC 9112 section 9.6",
		name: "nothing after Connection: close is processed", raw: "GET / HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n" + hG,
		allowed: []int{200}, then: []int{}},
	{id: "h1-57", src: probe + " COMP-WHITESPACE-BEFORE-HEADERS-ECHO", rfc: "RFC 9112 section 2.2",
		name: "indented first field line is not processed", raw: "GET /headers HTTP/1.1\r\n Cookie: injected\r\nHost: x\r\n\r\n",
		allowed: []int{200, 400}},
}

func init() {
	for _, c := range h1Cases {
		c := c
		run := c.run
		if c.id == "h1-57" {
			run = func(t string) error {
				if err := c.run(t); err != nil {
					return err
				}
				ex, _ := exchange(t, []byte(c.raw), 500*time.Millisecond)
				if f := ex.Finals(); len(f) > 0 && bytes.Contains(f[0].Body, []byte("cookie=injected")) {
					return fmt.Errorf("the indented line reached the application as a Cookie field")
				}
				return nil
			}
		}
		register("h1", Case{ID: c.id, Source: c.src, RFC: c.rfc, Name: c.name, Run: run, XFail: c.xfail})
	}
	register("h1",
		Case{ID: "h1-58", Source: probe + " COMP-HOST-EMPTY-ABSOLUTE-FORM", RFC: "RFC 9112 section 3.2.2",
			Name: "absolute-form authority replaces an empty Host",
			Run: func(t string) error {
				ex, err := exchange(t, []byte("GET http://a.example/headers HTTP/1.1\r\nHost:\r\n\r\n"), time.Second)
				if err != nil {
					return err
				}
				if err := checkStatus(ex, []int{200}, false); err != nil {
					return err
				}
				if !bytes.Contains(ex.Finals()[0].Body, []byte("host=a.example\n")) {
					return fmt.Errorf("application saw %q", trunc(ex.Finals()[0].Body))
				}
				return nil
			}},
		Case{ID: "h1-59", Source: cispa + " continue_before_upgrade", RFC: "RFC 9110 section 7.8",
			Name:  "100 (Continue) before 101 when Expect and Upgrade are both present",
			XFail: "CWIST answers 101 directly when the request has no content; RFC 9110 section 10.1.1 lets a server skip 100 when the framing shows no content, section 7.8 says 100 MUST precede 101",
			Run: func(t string) error {
				raw := "GET /sync HTTP/1.1\r\nHost: x\r\nConnection: Upgrade\r\nUpgrade: websocket\r\n" + wsKV +
					"Expect: 100-continue\r\n\r\n"
				ex, err := exchange(t, []byte(raw), 500*time.Millisecond)
				if err != nil {
					return err
				}
				if len(ex.Responses) == 0 {
					return fmt.Errorf("no response")
				}
				if ex.Responses[0].Status != 100 {
					return fmt.Errorf("first response is %d, not 100", ex.Responses[0].Status)
				}
				return nil
			}},
	)
}
