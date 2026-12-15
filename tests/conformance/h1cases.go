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
	// closeOK: closing without any response is also acceptable, and
	// silentOK: so is neither answering nor closing (the server waits).
	closeOK, silentOK bool
	xfail             string
}

func str(s string) *string { return &s }

// garbage is Http11Probe MAL-BINARY-GARBAGE's payload size (256 octets);
// the bytes are a fixed pseudo-random sequence, not .NET's Random(42).
func garbage() []byte {
	b := make([]byte, 256)
	x := uint32(42)
	for i := range b {
		x = x*1103515245 + 12345
		b[i] = byte(x >> 16)
	}
	return b
}

func (c h1) run(target string) error {
	ex, err := exchangeOpt(target, []byte(c.raw), 1500*time.Millisecond, c.head)
	if err != nil {
		return err
	}
	finals := ex.Finals()
	if len(finals) == 0 {
		if ex.Closed {
			if c.closeOK {
				return nil
			}
			return fmt.Errorf("connection closed with no response")
		}
		if c.silentOK {
			return nil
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
		name: "chunked with a parameter is an error (SHOULD)", raw: hP + "Transfer-Encoding: chunked;ext=val\r\n\r\n5\r\nhello\r\n0\r\n\r\n" + hG,
		allowed: []int{400}, rejectClose: true},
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
		name: "two spaces in the request-line are rejected (SHOULD)", raw: "GET  / HTTP/1.1\r\nHost: x\r\n\r\n", allowed: []int{400}},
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

	// SHOULD and MAY level cases. Where Http11Probe scores an outcome as a
	// warning (RFC-permitted but not recommended), it is not accepted here.
	{id: "h1-60", src: probe + " MAL-NON-ASCII-URL", rfc: "RFC 9112 section 3",
		name: "raw non-ASCII octets in the target get 400 (SHOULD)", raw: "GET /caf\xc3\xa9 HTTP/1.1\r\nHost: x\r\n\r\n",
		allowed: []int{400}, closeOK: true,
		xfail: "CWIST routes the target and answers 404; RFC 9112 section 3 says an invalid request-line SHOULD get 400"},
	{id: "h1-61", src: probe + " MAL-LONG-METHOD", rfc: "RFC 9112 section 3",
		name: "100000-octet method gets 400 or 501 (SHOULD)", raw: strings.Repeat("A", 100000) + " / HTTP/1.1\r\nHost: x\r\n\r\n",
		allowed: []int{400, 501}, closeOK: true,
		xfail: "CWIST answers 431 (the request-line counts against the header-section limit); RFC 9112 section 3 says a method longer than any implemented SHOULD get 501"},
	{id: "h1-62", src: probe + " MAL-LONG-URL", rfc: "RFC 9112 section 3",
		name: "100000-octet target is rejected (SHOULD 414)", raw: "GET /" + strings.Repeat("A", 100000) + " HTTP/1.1\r\nHost: x\r\n\r\n",
		allowed: []int{400, 414, 431}, closeOK: true},
	{id: "h1-63", src: probe + " MAL-LONG-HEADER-VALUE", rfc: "RFC 6585 section 5",
		name: "100000-octet field value is rejected (SHOULD 431)", raw: "GET / HTTP/1.1\r\nHost: x\r\nX-Big: " + strings.Repeat("B", 100000) + "\r\n\r\n",
		allowed: []int{400, 431}, closeOK: true},
	{id: "h1-64", src: probe + " MAL-LONG-HEADER-NAME", rfc: "RFC 6585 section 5",
		name: "100000-octet field name is rejected (SHOULD)", raw: "GET / HTTP/1.1\r\nHost: x\r\n" + strings.Repeat("A", 100000) + ": val\r\n\r\n",
		allowed: []int{400, 431}, closeOK: true},
	{id: "h1-65", src: probe + " COMP-METHOD-TRACE", rfc: "RFC 9110 section 9.3.8",
		name: "TRACE is not served (SHOULD)", raw: "TRACE / HTTP/1.1\r\nHost: x\r\n\r\n",
		allowed: []int{405, 501}, closeOK: true},
	{id: "h1-66", src: probe + " COMP-TRACE-WITH-BODY", rfc: "RFC 9110 section 9.3.8",
		name: "TRACE with content is rejected (SHOULD)", raw: "TRACE / HTTP/1.1\r\nHost: x\r\nContent-Length: 5\r\n\r\nhello",
		allowed: []int{400, 405, 501}, closeOK: true},
	{id: "h1-67", src: probe + " COMP-OPTIONS-ALLOW", rfc: "RFC 9110 section 9.3.7",
		name: "OPTIONS on a resource: 2xx with Allow, or 405 (SHOULD)", raw: "OPTIONS / HTTP/1.1\r\nHost: x\r\n\r\n",
		allowed: []int{200, 204, 405}},
	{id: "h1-68", src: probe + " COMP-ACCEPT-NONSENSE", rfc: "RFC 9110 section 12.5.1",
		name: "unknown Accept value: 406 or the default representation", raw: "GET / HTTP/1.1\r\nHost: x\r\nAccept: application/x-nonsense\r\n\r\n",
		allowed: []int{200, 406}},
	{id: "h1-69", src: probe + " COMP-POST-UNSUPPORTED-CT", rfc: "RFC 9110 section 15.5.16",
		name: "unknown request Content-Type: 415 or accepted (MAY)", raw: hP + "Content-Length: 5\r\nContent-Type: application/x-nonsense\r\n\r\nhello",
		allowed: []int{200, 415}},
	{id: "h1-70", src: probe + " COMP-DUPLICATE-CT", rfc: "RFC 9110 section 5.3",
		name: "two different Content-Type fields are rejected (SHOULD)", raw: hP + "Content-Length: 5\r\nContent-Type: text/plain\r\nContent-Type: text/html\r\n\r\nhello",
		allowed: []int{400}, closeOK: true,
		xfail: "CWIST accepts the request (200); Content-Type is a singleton field (RFC 9110 sections 5.3, 8.3) and Http11Probe expects 400"},
	{id: "h1-71", src: probe + " COMP-METHOD-CASE", rfc: "RFC 9110 section 9.1",
		name: "lowercase get is not GET (SHOULD)", raw: "get / HTTP/1.1\r\nHost: x\r\n\r\n",
		allowed: []int{400, 405, 501}},
	{id: "h1-72", src: probe + " COMP-METHOD-CONNECT", rfc: "RFC 9110 section 9.3.6",
		name: "CONNECT to an origin server is refused (SHOULD)", raw: "CONNECT example.com:443 HTTP/1.1\r\nHost: example.com:443\r\n\r\n",
		allowed: []int{400, 404, 405, 501}, closeOK: true},
	{id: "h1-73", src: probe + " CAP-IMS-FUTURE", rfc: "RFC 9110 section 13.1.3",
		name: "If-Modified-Since in the future gives 304 (SHOULD)", raw: hS + "If-Modified-Since: Thu, 01 Jan 2099 00:00:00 GMT\r\n\r\n",
		allowed: []int{304}},
	{id: "h1-75", src: probe + " MAL-URL-BACKSLASH", rfc: "RFC 9112 section 3",
		name: "backslash in the target gets 400 (SHOULD)", raw: "GET /path\\file HTTP/1.1\r\nHost: x\r\n\r\n",
		allowed: []int{400}, closeOK: true,
		xfail: "CWIST routes the target and answers 404; a backslash is not a URI character (RFC 3986 section 2) and RFC 9112 section 3 says an invalid request-line SHOULD get 400"},
	{id: "h1-76", src: probe + " COMP-REQUEST-LINE-TAB", rfc: "RFC 9112 section 3",
		name: "tab as a request-line separator is rejected (SHOULD)", raw: "GET\t/ HTTP/1.1\r\nHost: x\r\n\r\n",
		allowed: []int{400}},
	{id: "h1-77", src: probe + " MAL-BINARY-GARBAGE", rfc: "RFC 9112 section 2.2",
		name: "256 octets of binary garbage get 400, a close or no answer (SHOULD)", raw: string(garbage()),
		allowed: []int{400}, closeOK: true, silentOK: true},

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
		Case{ID: "h1-74", Source: probe + " CAP-INM-UNQUOTED", RFC: "RFC 9110 section 8.8.3",
			Name: "If-None-Match with the ETag unquoted does not match",
			Run: func(t string) error {
				ex, err := exchange(t, []byte(hS+"\r\n"), 500*time.Millisecond)
				if err != nil {
					return err
				}
				f := ex.Finals()
				if len(f) == 0 || f[0].Header("etag") == "" {
					return fmt.Errorf("no ETag on the static file")
				}
				tag := strings.Trim(strings.TrimPrefix(f[0].Header("etag"), "W/"), "\"")
				return expectStatus(t, hS+"If-None-Match: "+tag+"\r\n\r\n", []int{200}, false)
			}},
		Case{ID: "h1-78", Source: probe + " COMP-TRACE-SENSITIVE", RFC: "RFC 9110 section 9.3.8",
			Name: "TRACE does not echo credentials (SHOULD)",
			Run: func(t string) error {
				ex, err := exchange(t, []byte("TRACE / HTTP/1.1\r\nHost: x\r\nAuthorization: Bearer secret-token-123\r\n\r\n"), 500*time.Millisecond)
				if err != nil {
					return err
				}
				if bytes.Contains(ex.Raw, []byte("secret-token-123")) {
					return fmt.Errorf("the Authorization value was echoed")
				}
				return checkStatus(ex, []int{200, 405, 501}, false)
			}},
		Case{ID: "h1-79", Source: probe + " COMP-CONTENT-TYPE", RFC: "RFC 9110 section 8.3",
			Name:  "a 2xx with content carries Content-Type (SHOULD)",
			XFail: "the conformance server's GET / handler sets no Content-Type and CWIST adds no default for application responses",
			Run: func(t string) error {
				return wantHeader(t, "GET / HTTP/1.1\r\nHost: x\r\n\r\n", 200, "content-type")
			}},
		Case{ID: "h1-80", Source: cispa + " content_type_header_required", RFC: "RFC 9110 section 8.3",
			Name: "generated 404, 405 and 501 bodies carry Content-Type (SHOULD)",
			Run: func(t string) error {
				for _, c := range []struct {
					raw    string
					status int
				}{
					{"GET /nope HTTP/1.1\r\nHost: x\r\n\r\n", 404},
					{"DELETE /headers HTTP/1.1\r\nHost: x\r\n\r\n", 405},
					{"FOO / HTTP/1.1\r\nHost: x\r\n\r\n", 501},
				} {
					if err := wantHeader(t, c.raw, c.status, "content-type"); err != nil {
						return err
					}
				}
				return nil
			}},
		Case{ID: "h1-81", Source: cispa + " close_option_in_final_response", RFC: "RFC 9112 section 9.6",
			Name: "the response to Connection: close carries the close option (SHOULD)",
			Run: func(t string) error {
				ex, err := exchange(t, []byte("GET / HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n"), time.Second)
				if err != nil {
					return err
				}
				f := ex.Finals()
				if len(f) == 0 || !strings.Contains(strings.ToLower(f[0].Header("connection")), "close") {
					return fmt.Errorf("no Connection: close in the response")
				}
				return nil
			}},
		Case{ID: "h1-82", Source: cispa + " code_416_content_range", RFC: "RFC 9110 section 15.5.17",
			Name: "416 carries Content-Range: bytes */length (SHOULD)",
			Run: func(t string) error {
				ex, err := exchange(t, []byte(hS+"Range: bytes=100-200\r\n\r\n"), 500*time.Millisecond)
				if err != nil {
					return err
				}
				if err := checkStatus(ex, []int{416}, false); err != nil {
					return err
				}
				if cr := ex.Finals()[0].Header("content-range"); cr != "bytes */13" {
					return fmt.Errorf("Content-Range %q, expected bytes */13", cr)
				}
				return nil
			}},
		Case{ID: "h1-83", Source: cispa + " head_get_headers", RFC: "RFC 9110 section 9.3.2",
			Name: "HEAD sends the same header fields as GET (SHOULD)",
			Run: func(t string) error {
				for _, path := range []string{"/", "/static/a.txt"} {
					get, err := exchange(t, []byte("GET "+path+" HTTP/1.1\r\nHost: x\r\n\r\n"), 300*time.Millisecond)
					if err != nil {
						return err
					}
					head, err := exchangeOpt(t, []byte("HEAD "+path+" HTTP/1.1\r\nHost: x\r\n\r\n"), 300*time.Millisecond, true)
					if err != nil {
						return err
					}
					g, h := get.Finals(), head.Finals()
					if len(g) == 0 || len(h) == 0 {
						return fmt.Errorf("%s: missing response", path)
					}
					for name := range g[0].Headers {
						if _, ok := h[0].Headers[name]; !ok && name != "date" {
							return fmt.Errorf("%s: HEAD lacks %s", path, name)
						}
					}
					for name := range h[0].Headers {
						if _, ok := g[0].Headers[name]; !ok && name != "date" {
							return fmt.Errorf("%s: HEAD adds %s", path, name)
						}
					}
				}
				return nil
			}},
		Case{ID: "h1-84", Source: cispa + " server_header_long", RFC: "RFC 9110 section 10.2.4",
			Name: "no needlessly detailed Server field (SHOULD NOT; cispa flags more than 100 octets)",
			Run: func(t string) error {
				ex, err := exchange(t, []byte("GET / HTTP/1.1\r\nHost: x\r\n\r\n"), 300*time.Millisecond)
				if err != nil {
					return err
				}
				if f := ex.Finals(); len(f) > 0 && len(f[0].Header("server")) > 100 {
					return fmt.Errorf("Server is %d octets", len(f[0].Header("server")))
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

// wantHeader sends raw and wants status with header name present.
func wantHeader(t, raw string, status int, name string) error {
	ex, err := exchange(t, []byte(raw), 300*time.Millisecond)
	if err != nil {
		return err
	}
	if err := checkStatus(ex, []int{status}, false); err != nil {
		return err
	}
	if ex.Finals()[0].Header(name) == "" {
		return fmt.Errorf("status %d without %s", status, name)
	}
	return nil
}
