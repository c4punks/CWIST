package main

import (
	"bytes"
	"context"
	"errors"
	"fmt"
	"strings"
	"time"

	"github.com/quic-go/quic-go"

	"github.com/quic-go/quic-go/quicvarint"
)

// HTTP/3 request handling. h3spec (scripts/ci/conformance.sh h3) already
// covers frame-on-wrong-stream, SETTINGS, control/QPACK stream and QPACK
// errors, and tests/test_http3.c covers unknown pseudo-headers, plain
// CONNECT with :scheme/:path, content-length rules, connection/upgrade/te
// fields, uppercase names, :method and field-name tokens, 413, 431 and
// 0-RTT; those are not repeated here.

const (
	aioquic   = "aioquic tests/test_h3.py"
	h3conf    = "HTTP3ConformanceTests"
	wptWS     = "wpt tools/websocket/h3"
	wptWT     = "wpt tools/webtransport/h3"
	h3reqLine = ":method GET, :scheme https, :path /, :authority localhost"
)

func h3Malformed(id, src, rfc, name string, fields []field) Case {
	return Case{ID: id, Source: src, RFC: rfc, Name: name, Run: func(t string) error {
		return h3ExpectMalformed(t, h3HeadersFrame(fields))
	}}
}

// h3Status sends one request and wants a response with status want.
func h3Status(t string, raw []byte, fin bool, want int) (h3Result, error) {
	c, err := h3Dial(t)
	if err != nil {
		return h3Result{}, err
	}
	defer c.Close()
	r := c.Request(raw, fin)
	if r.Status != want {
		return r, fmt.Errorf("%s, expected status %d", r, want)
	}
	return r, nil
}

func h3OK(id, src, rfc, name string, fields []field) Case {
	return Case{ID: id, Source: src, RFC: rfc, Name: name, Run: func(t string) error {
		_, err := h3Status(t, h3HeadersFrame(fields), true, 200)
		return err
	}}
}

// h3Prompt wants any final status in 400..599 or a stream reset for a
// request whose stream stays open (no FIN), as an extended CONNECT does: a
// server that waits for the end of the stream never answers it.
func h3Prompt(t string, fields []field) error {
	c, err := h3Dial(t)
	if err != nil {
		return err
	}
	defer c.Close()
	r := c.Request(h3HeadersFrame(fields), false)
	switch {
	case r.Status >= 400 && r.Status < 600:
		return nil
	case r.Reset && r.Status == 0:
		return nil
	default:
		return fmt.Errorf("%s", r)
	}
}

var grease = h3Frame(0x21, []byte("grease")) // reserved type 0x1f*N+0x21, RFC 9114 section 7.2.8

func init() {
	register("h3",
		// Field validation (RFC 9114 sections 4.2 and 4.3.1).
		h3Malformed("h3-01", aioquic+" test_validate_request_headers", "RFC 9114 section 4.2",
			"keep-alive is a connection-specific field", h3Req("GET", "/", field{"keep-alive", "1"})),
		h3Malformed("h3-02", aioquic+" test_validate_request_headers", "RFC 9114 section 4.2",
			"proxy-connection is a connection-specific field", h3Req("GET", "/", field{"proxy-connection", "x"})),
		h3Malformed("h3-03", aioquic+" test_validate_request_headers", "RFC 9114 section 4.2",
			"transfer-encoding is a connection-specific field", h3Req("GET", "/", field{"transfer-encoding", "chunked"})),
		h3OK("h3-04", aioquic+" test_validate_request_headers", "RFC 9110 section 10.1.4",
			"te: Trailers is the trailers keyword (case-insensitive)", h3Req("GET", "/", field{"te", "Trailers"})),
		Case{ID: "h3-05", Source: aioquic + " test_validate_request_headers", RFC: "RFC 9114 section 10.3",
			Name: "field value with leading or trailing whitespace is malformed", Run: func(t string) error {
				for _, v := range []string{" foo", "foo\t", "\tfoo", "foo "} {
					if err := h3ExpectMalformed(t, h3HeadersFrame(h3Req("GET", "/", field{"x-foo", v}))); err != nil {
						return fmt.Errorf("value %q: %w", v, err)
					}
				}
				return nil
			}},
		Case{ID: "h3-06", Source: aioquic + " test_validate_request_headers", RFC: "RFC 9114 section 10.3",
			Name: "NUL, CR or LF in a field value is malformed", Run: func(t string) error {
				for _, v := range []string{"a\x00b", "a\rb", "a\nb"} {
					if err := h3ExpectMalformed(t, h3HeadersFrame(h3Req("GET", "/", field{"x-foo", v}))); err != nil {
						return fmt.Errorf("value %q: %w", v, err)
					}
				}
				return nil
			}},
		h3Malformed("h3-07", aioquic+" test_validate_request_headers (pseudo-headers missing)", "RFC 9114 section 4.3.1",
			"no :authority and no host", []field{{":method", "GET"}, {":scheme", "https"}, {":path", "/"}}),
		h3OK("h3-08", h3conf+" PLAN.md (malformed detection)", "RFC 9114 section 4.3.1",
			"host instead of :authority is accepted", []field{{":method", "GET"}, {":scheme", "https"}, {":path", "/"}, {"host", "localhost"}}),
		h3Malformed("h3-09", h3conf+" PLAN.md (malformed detection)", "RFC 9114 section 4.3.1",
			":authority and host that differ", h3Req("GET", "/", field{"host", "example.com"})),
		h3Malformed("h3-10", aioquic+" test_validate_request_headers", "RFC 9114 section 4.3.1",
			"empty :authority", []field{{":method", "GET"}, {":scheme", "https"}, {":path", "/"}, {":authority", ""}}),
		h3Malformed("h3-11", h3conf+" PLAN.md (malformed detection)", "RFC 9114 section 4.3.1",
			":authority with userinfo", []field{{":method", "GET"}, {":scheme", "https"}, {":path", "/"}, {":authority", "user@localhost"}}),
		Case{ID: "h3-12", Source: h3conf + " PLAN.md (malformed detection)", RFC: "RFC 9114 section 4.3.1",
			Name: ":path that is not origin-form or asterisk-form is malformed", Run: func(t string) error {
				for _, p := range []string{"foo", "http://localhost/", "/a#b"} {
					if err := h3ExpectMalformed(t, h3HeadersFrame(h3Req("GET", p))); err != nil {
						return fmt.Errorf(":path %q: %w", p, err)
					}
				}
				return nil
			}},
		h3Malformed("h3-13", aioquic+" test_validate_request_headers", "RFC 9114 section 4.3.1",
			"empty :path on GET", h3Req("GET", "")),
		h3Malformed("h3-14", aioquic+" test_validate_request_headers", "RFC 9114 section 4.3.1",
			":path * on GET", h3Req("GET", "*")),
		Case{ID: "h3-15", Source: aioquic + " test_validate_request_headers (scheme)", RFC: "RFC 9114 section 4.1.2",
			Name: ":scheme that is not a URI scheme is malformed",
			Run: func(t string) error {
				for _, s := range []string{"", "ht tp", "1x"} {
					fs := []field{{":method", "GET"}, {":scheme", s}, {":path", "/"}, {":authority", "localhost"}}
					if err := h3ExpectMalformed(t, h3HeadersFrame(fs)); err != nil {
						return fmt.Errorf(":scheme %q: %w", s, err)
					}
				}
				return nil
			}},
		h3Malformed("h3-16", aioquic+" test_validate_request_headers", "RFC 9220 section 3",
			":protocol on a GET is malformed", h3Req("GET", "/", field{":protocol", "websocket"})),
		Case{ID: "h3-17", Source: wptWT + " webtransport_h3_server.py (_handshake_webtransport)", RFC: "RFC 9220 section 3",
			Name: "extended CONNECT without :path, :scheme or :authority is malformed", Run: func(t string) error {
				all := []field{{":method", "CONNECT"}, {":protocol", "websocket"}, {":scheme", "https"}, {":path", "/sync"}, {":authority", "localhost"}}
				for drop := 2; drop < len(all); drop++ {
					var fs []field
					for i, f := range all {
						if i != drop {
							fs = append(fs, f)
						}
					}
					if err := h3ExpectMalformed(t, h3HeadersFrame(fs)); err != nil {
						return fmt.Errorf("without %s: %w", all[drop].name, err)
					}
				}
				return nil
			}},
		Case{ID: "h3-18", Source: wptWS + " ws_h3_handshake.py, aioquic test_h3.py (extended CONNECT not enabled)", RFC: "RFC 9220 section 3",
			Name:  "extended CONNECT for websocket is answered without waiting for the end of the stream",
			XFail: "CWIST does not send SETTINGS_ENABLE_CONNECT_PROTOCOL here and has no WebSocket over HTTP/3, but it queues the request until the stream ends (FIN), which a WebSocket client never sends; the client waits until the idle timeout",
			Run: func(t string) error {
				return h3Prompt(t, []field{{":method", "CONNECT"}, {":protocol", "websocket"}, {":scheme", "https"},
					{":path", "/sync"}, {":authority", "localhost"}, {"sec-websocket-version", "13"}})
			}},
		Case{ID: "h3-19", Source: h3conf + " PLAN.md (valid CONNECT), " + wptWT + " (CONNECT on a non-proxy)", RFC: "RFC 9114 section 4.4",
			Name:  "plain CONNECT to a server that is not a proxy is answered without waiting for the end of the stream",
			XFail: "CWIST queues a plain CONNECT until the stream ends (FIN), which a tunnel client never sends",
			Run: func(t string) error {
				return h3Prompt(t, []field{{":method", "CONNECT"}, {":authority", "localhost:443"}})
			}},
		Case{ID: "h3-20", Source: wptWS + " tests (split cookie fields)", RFC: "RFC 9114 section 4.2.1",
			Name: "split cookie fields reach the application joined with \"; \"", Run: func(t string) error {
				r, err := h3Status(t, h3HeadersFrame(h3Req("GET", "/headers", field{"cookie", "first=one"},
					field{"x-value", "a"}, field{"cookie", "second=two"})), true, 200)
				if err != nil {
					return err
				}
				if !bytes.Contains(r.Body, []byte("cookie=first=one; second=two\n")) {
					return fmt.Errorf("application saw %q", strings.SplitN(string(r.Body), "\n", 2)[0])
				}
				return nil
			}},
		Case{ID: "h3-21", Source: aioquic + " test_content_length_does_not_match_when_headers_end_stream", RFC: "RFC 9114 section 4.1.2",
			Name:  "content-length 5 with no content is malformed",
			XFail: "needs upstream lsquic change: lsquic 4.13.0 (main's pin, with patches/lsquic) checks content-length itself and closes the connection with H3_MESSAGE_ERROR instead of resetting the stream, before CWIST sees the request; dev's lsquic pin fixes this (e744d98, df27de1)",
			Run: func(t string) error {
				return h3ExpectMalformed(t, h3HeadersFrame(h3Req("POST", "/", field{"content-length", "5"})))
			}},

		// Frames on the request stream (RFC 9114 sections 4.1 and 9).
		Case{ID: "h3-22", Source: aioquic + " test_request_with_trailers, " + h3conf + " h3semantics", RFC: "RFC 9114 section 4.1",
			Name:  "request with trailers is served",
			XFail: "CWIST takes only the first header set of a request stream; lsquic holds the trailer set until the application takes it and stops delivering the stream, so the request never completes (no response, no reset)",
			Run: func(t string) error {
				raw := append(h3HeadersFrame(h3Req("POST", "/", field{"content-length", "3"})), h3Frame(h3FrameData, []byte("abc"))...)
				raw = append(raw, h3HeadersFrame([]field{{"x-checksum", "1"}})...)
				r, err := h3Status(t, raw, true, 200)
				if err == nil && string(r.Body) != "abc" {
					return fmt.Errorf("echoed %q, expected abc", r.Body)
				}
				return err
			}},
		Case{ID: "h3-23", Source: aioquic + " test_validate_trailers", RFC: "RFC 9114 section 4.1.2",
			Name:  "pseudo-header in trailers is malformed",
			XFail: "trailers are never read: CWIST takes only the first header set of a request stream; lsquic holds the trailer set until the application takes it and stops delivering the stream, so the request never completes (no response, no reset)",
			Run: func(t string) error {
				raw := append(h3HeadersFrame(h3Req("POST", "/", field{"content-length", "3"})), h3Frame(h3FrameData, []byte("abc"))...)
				raw = append(raw, h3HeadersFrame([]field{{":path", "/x"}})...)
				return h3ExpectMalformed(t, raw)
			}},
		Case{ID: "h3-24", Source: aioquic + " test_handle_request_frame_unknown", RFC: "RFC 9114 section 9",
			Name: "reserved frame types before HEADERS, between HEADERS and DATA and after DATA are ignored", Run: func(t string) error {
				raw := append([]byte{}, grease...)
				raw = append(raw, h3HeadersFrame(h3Req("POST", "/", field{"content-length", "2"}))...)
				raw = append(raw, grease...)
				raw = append(raw, h3Frame(h3FrameData, []byte("hi"))...)
				raw = append(raw, grease...)
				r, err := h3Status(t, raw, true, 200)
				if err == nil && string(r.Body) != "hi" {
					return fmt.Errorf("echoed %q, expected hi", r.Body)
				}
				return err
			}},
		Case{ID: "h3-25", Source: aioquic + " test_streams_are_closed_after_end_without_headers", RFC: "RFC 9114 section 4.1",
			Name:  "request stream that ends before HEADERS is aborted with H3_REQUEST_INCOMPLETE (SHOULD)",
			XFail: "the stream is reset with error code 0x0, which is not an HTTP/3 error code; RFC 9114 section 4.1 recommends H3_REQUEST_INCOMPLETE (0x10d), a SHOULD",
			Run: func(t string) error {
				c, err := h3Dial(t)
				if err != nil {
					return err
				}
				defer c.Close()
				r := c.Request(grease, true)
				if r.Reset && r.Code == 0x10d {
					return nil
				}
				return fmt.Errorf("%s, expected stream reset 0x10d", r)
			}},
		Case{ID: "h3-26", Source: aioquic + " test_handle_request_frame_headers_after_trailers", RFC: "RFC 9114 section 4.1",
			Name:  "DATA after trailers is H3_FRAME_UNEXPECTED",
			XFail: "the stream stalls at the trailers before the DATA frame is looked at: CWIST takes only the first header set of a request stream; lsquic holds the trailer set until the application takes it and stops delivering the stream, so the request never completes (no response, no reset)",
			Run: func(t string) error {
				c, err := h3Dial(t)
				if err != nil {
					return err
				}
				defer c.Close()
				raw := append(h3HeadersFrame(h3Req("POST", "/")), h3Frame(h3FrameData, []byte("a"))...)
				raw = append(raw, h3HeadersFrame([]field{{"x-t", "1"}})...)
				raw = append(raw, h3Frame(h3FrameData, []byte("b"))...)
				r := c.Request(raw, true)
				if r.Reset && r.Code == h3FrameUnexpected {
					return nil // a stream error is allowed to stay a stream error
				}
				code, err := c.connCloseCode(3e9)
				if err != nil {
					return fmt.Errorf("%s; %v", r, err)
				}
				if code != h3FrameUnexpected {
					return fmt.Errorf("connection closed with 0x%x, expected H3_FRAME_UNEXPECTED (0x105)", code)
				}
				return nil
			}},

		// SETTINGS and the control stream (RFC 9114 sections 7.2.4 and 5.2).
		Case{ID: "h3-27", Source: wptWS + " test_local_settings_enable_extended_connect, " + aioquic + " _validate_settings", RFC: "RFC 9220 section 3, RFC 9297 section 2.1.1",
			Name: "SETTINGS advertise neither extended CONNECT nor HTTP datagrams without a handler for them", Run: func(t string) error {
				c, err := h3Dial(t)
				if err != nil {
					return err
				}
				defer c.Close()
				s, err := c.Settings()
				if err != nil {
					return err
				}
				if v, ok := s[h3SettingsExtConn]; ok && v != 0 {
					return fmt.Errorf("SETTINGS_ENABLE_CONNECT_PROTOCOL=%d without an extended CONNECT handler", v)
				}
				if v, ok := s[h3SettingsH3Datagram]; ok && v != 0 {
					return fmt.Errorf("SETTINGS_H3_DATAGRAM=%d without a datagram handler", v)
				}
				for id := range s {
					if id >= 0x02 && id <= 0x05 {
						return fmt.Errorf("HTTP/2 setting 0x%x sent (RFC 9114 section 7.2.4.1)", id)
					}
				}
				return nil
			}},
		Case{ID: "h3-28", Source: aioquic + " test_validate_settings_h3_datagram_invalid_value", RFC: "RFC 9297 section 2.1.1",
			Name:  "SETTINGS_H3_DATAGRAM=2 is H3_SETTINGS_ERROR",
			XFail: "needs upstream lsquic change: lsquic 4.13.0 (main's pin, with patches/lsquic) reads peer SETTINGS itself and does not validate the SETTINGS_H3_DATAGRAM value; CWIST never sees it; dev's lsquic pin (HTTP Datagram support) does",
			Run: func(t string) error {
				return h3SettingsError(t, h3SettingsH3Datagram, 2)
			}},
		Case{ID: "h3-29", Source: aioquic + " test_validate_settings_enable_connect_protocol_invalid_value", RFC: "RFC 8441 section 3, RFC 9220 section 3",
			Name:  "SETTINGS_ENABLE_CONNECT_PROTOCOL=2 is H3_SETTINGS_ERROR",
			XFail: "needs upstream lsquic change: lsquic 4.13.0 (main's pin, with patches/lsquic) reads peer SETTINGS itself and does not validate the SETTINGS_ENABLE_CONNECT_PROTOCOL value; CWIST never sees it; dev's lsquic pin does",
			Run: func(t string) error {
				return h3SettingsError(t, h3SettingsExtConn, 2)
			}},
		Case{ID: "h3-30", Source: aioquic + " test_handle_control_frame_goaway_invalid_id", RFC: "RFC 9114 section 5.2",
			Name: "client GOAWAY with a larger identifier than before is H3_ID_ERROR", Run: func(t string) error {
				c, err := h3Dial(t)
				if err != nil {
					return err
				}
				defer c.Close()
				if _, err := c.Settings(); err != nil {
					return err
				}
				b := h3Frame(h3FrameGoaway, quicvarint.Append(nil, 4))
				b = append(b, h3Frame(h3FrameGoaway, quicvarint.Append(nil, 8))...)
				if _, err := c.ctrl.Write(b); err != nil {
					return err
				}
				code, err := c.connCloseCode(3e9)
				if err != nil {
					return err
				}
				if code != 0x108 {
					return fmt.Errorf("connection closed with 0x%x, expected H3_ID_ERROR (0x108)", code)
				}
				return nil
			}},
	)
	register("h3", h3Should...)
}

func h3SettingsError(t string, id, v uint64) error {
	c, err := h3DialSettings(t, quicvarint.Append(quicvarint.Append(nil, id), v))
	if err != nil {
		return err
	}
	defer c.Close()
	code, err := c.connCloseCode(3e9)
	if err != nil {
		return err
	}
	if code != 0x109 {
		return fmt.Errorf("connection closed with 0x%x, expected H3_SETTINGS_ERROR (0x109)", code)
	}
	return nil
}

// h3ConnError opens a connection with ctrl frames on our control stream,
// optionally writes reqStream on a request stream, and wants the server to
// close the connection with code.
func h3ConnError(t string, ctrl []byte, reqStream []byte, code uint64) error {
	c, err := h3DialCtrl(t, ctrl)
	if err != nil {
		return err
	}
	defer c.Close()
	if reqStream != nil {
		go c.Request(reqStream, false)
	}
	got, err := c.connCloseCode(3e9)
	if err != nil {
		return err
	}
	if got != code {
		return fmt.Errorf("connection closed with 0x%x, expected 0x%x", got, code)
	}
	return nil
}

func settingsFrame(pairs ...uint64) []byte {
	var b []byte
	for _, v := range pairs {
		b = quicvarint.Append(b, v)
	}
	return h3Frame(h3FrameSettings, b)
}

const (
	h3FrameCancelPush     = 0x03
	h3FrameMaxPushID      = 0x0d
	h3FramePriorityUpdate = 0xf0700
	h3FramePriorityPush   = 0xf0701
	h3IDError             = 0x108
	h3MissingSettings     = 0x10a
	h3FrameError          = 0x106
	rfc9218               = "RFC 9218 section 7.2"
)

// More cases from the same sources, including the SHOULD-level ones.
var h3Should = []Case{
	{ID: "h3-31", Source: aioquic + " _validate_settings (GREASE), " + h3conf + " PLAN.md", RFC: "RFC 9114 section 7.2.4.1",
		Name:  "server SETTINGS include a reserved (GREASE) setting (SHOULD)",
		XFail: "lsquic's SETTINGS writer sends no reserved setting identifier (0x1f * N + 0x21)",
		Run: func(t string) error {
			c, err := h3Dial(t)
			if err != nil {
				return err
			}
			defer c.Close()
			s, err := c.Settings()
			if err != nil {
				return err
			}
			for id := range s {
				if id >= 0x21 && (id-0x21)%0x1f == 0 {
					return nil
				}
			}
			return fmt.Errorf("no reserved setting in %v", s)
		}},
	{ID: "h3-32", Source: aioquic + " test_handle_control_frame_max_push_id_reduced", RFC: "RFC 9114 section 7.2.7",
		Name: "MAX_PUSH_ID lower than before is H3_ID_ERROR", Run: func(t string) error {
			ctrl := append(settingsFrame(), h3Frame(h3FrameMaxPushID, quicvarint.Append(nil, 5))...)
			ctrl = append(ctrl, h3Frame(h3FrameMaxPushID, quicvarint.Append(nil, 2))...)
			return h3ConnError(t, ctrl, nil, h3IDError)
		}},
	{ID: "h3-33", Source: aioquic + " test_handle_control_frame_cancel_push", RFC: "RFC 9114 section 7.2.3",
		Name: "CANCEL_PUSH for a push ID never promised is H3_ID_ERROR", Run: func(t string) error {
			ctrl := append(settingsFrame(), h3Frame(h3FrameCancelPush, quicvarint.Append(nil, 0))...)
			return h3ConnError(t, ctrl, nil, h3IDError)
		}},
	{ID: "h3-34", Source: h3conf + " PLAN.md (Priorities)", RFC: rfc9218,
		Name: "PRIORITY_UPDATE on a request stream is H3_FRAME_UNEXPECTED", Run: func(t string) error {
			pu := h3Frame(h3FramePriorityUpdate, append(quicvarint.Append(nil, 0), []byte("u=1")...))
			req := append(h3HeadersFrame(h3Req("POST", "/")), pu...)
			return h3ConnError(t, settingsFrame(), req, h3FrameUnexpected)
		}},
	{ID: "h3-35", Source: h3conf + " PLAN.md (Priorities)", RFC: rfc9218,
		Name: "PRIORITY_UPDATE naming a stream that is not a request stream is H3_ID_ERROR", Run: func(t string) error {
			ctrl := append(settingsFrame(), h3Frame(h3FramePriorityUpdate, append(quicvarint.Append(nil, 2), []byte("u=1")...))...)
			return h3ConnError(t, ctrl, nil, h3IDError)
		}},
	{ID: "h3-36", Source: h3conf + " PLAN.md (Priorities)", RFC: rfc9218,
		Name: "PRIORITY_UPDATE for a push ID never promised is H3_ID_ERROR", Run: func(t string) error {
			ctrl := append(settingsFrame(), h3Frame(h3FramePriorityPush, append(quicvarint.Append(nil, 0), []byte("u=1")...))...)
			return h3ConnError(t, ctrl, nil, h3IDError)
		}},
	{ID: "h3-37", Source: h3conf + " PLAN.md (Priorities)", RFC: rfc9218,
		Name: "PRIORITY_UPDATE for a stream beyond the stream limit is H3_ID_ERROR (SHOULD)", Run: func(t string) error {
			ctrl := append(settingsFrame(), h3Frame(h3FramePriorityUpdate, append(quicvarint.Append(nil, 4*100000), []byte("u=1")...))...)
			return h3ConnError(t, ctrl, nil, h3IDError)
		}},
	{ID: "h3-38", Source: aioquic + " test_handle_request_frame_truncated", RFC: "RFC 9114 section 7.1",
		Name:  "DATA frame cut short by the end of the stream is H3_FRAME_ERROR",
		XFail: "a DATA frame header announcing 5 bytes followed by 3 bytes and FIN is answered 200 and the connection stays open; RFC 9114 section 7.1 makes a truncated last frame a connection error of type H3_FRAME_ERROR",
		Run: func(t string) error {
			req := append(h3HeadersFrame(h3Req("POST", "/")), quicvarint.Append(quicvarint.Append(nil, h3FrameData), 5)...)
			req = append(req, "abc"...)
			c, err := h3Dial(t)
			if err != nil {
				return err
			}
			defer c.Close()
			r := c.Request(req, true)
			code, err := c.connCloseCode(3e9)
			if err != nil {
				return fmt.Errorf("%s; %v", r, err)
			}
			if code != h3FrameError {
				return fmt.Errorf("connection closed with 0x%x, expected H3_FRAME_ERROR (0x106)", code)
			}
			return nil
		}},
	{ID: "h3-39", Source: h3conf + " h3semantics (control stream), " + aioquic + " test_handle_control_frame_unknown_before_settings", RFC: "RFC 9114 sections 9 and 6.2.1",
		Name: "unknown frame before SETTINGS on the control stream is H3_MISSING_SETTINGS (SHOULD)", Run: func(t string) error {
			return h3ConnError(t, append(append([]byte{}, grease...), settingsFrame()...), nil, h3MissingSettings)
		}},
	{ID: "h3-40", Source: h3conf + " h3semantics (16 concurrent requests)", RFC: "RFC 9114 section 6.1",
		Name: "at least 100 request streams are permitted at a time (SHOULD)", Run: func(t string) error {
			c, err := h3Dial(t)
			if err != nil {
				return err
			}
			defer c.Close()
			for i := 0; i < 100; i++ {
				if _, err := c.conn.OpenStream(); err != nil {
					return fmt.Errorf("stream %d could not be opened: %v", i+1, err)
				}
			}
			return nil
		}},
	{ID: "h3-41", Source: h3conf + " PLAN.md (MAX_FIELD_SECTION_SIZE)", RFC: "RFC 9114 section 4.2.2",
		Name:  "response header section stays within the client's SETTINGS_MAX_FIELD_SECTION_SIZE (SHOULD NOT exceed)",
		XFail: "with SETTINGS_MAX_FIELD_SECTION_SIZE=60 from the client, GET / is answered with a 90-byte header section (:status, content-length, date)",
		Run: func(t string) error {
			c, err := h3DialSettings(t, quicvarint.Append(quicvarint.Append(nil, 0x06), 60))
			if err != nil {
				return err
			}
			defer c.Close()
			r := c.Request(h3HeadersFrame(h3Req("GET", "/")), true)
			size := 0
			for _, f := range r.Fields {
				size += len(f.name) + len(f.value) + 32
			}
			if r.Status != 0 && size > 60 {
				return fmt.Errorf("response header section of %d bytes, the client allowed 60", size)
			}
			return nil
		}},
	{ID: "h3-42", Source: h3conf + " h3attack (cancellation storm), " + aioquic + " streams_are_closed_after_reset", RFC: "RFC 9114 section 4.1.1",
		Name: "requests the client cancels do not stop the connection from serving", Run: func(t string) error {
			c, err := h3Dial(t)
			if err != nil {
				return err
			}
			defer c.Close()
			for i := 0; i < 20; i++ {
				str, err := c.conn.OpenStreamSync(context.Background())
				if err != nil {
					return err
				}
				_, _ = str.Write(h3HeadersFrame(h3Req("POST", "/")))
				str.CancelWrite(0x10c) // H3_REQUEST_CANCELLED
				str.CancelRead(0x10c)
			}
			if r := c.Request(h3HeadersFrame(h3Req("GET", "/")), true); r.Status != 200 {
				return fmt.Errorf("GET after 20 cancelled requests: %s", r)
			}
			return nil
		}},
	{ID: "h3-43", Source: aioquic + " test_h3.py (early response, stop sending)", RFC: "RFC 9114 section 4.1.1",
		Name: "STOP_SENDING after an early response uses H3_NO_ERROR (SHOULD)", Run: func(t string) error {
			c, err := h3Dial(t)
			if err != nil {
				return err
			}
			defer c.Close()
			ctx, cancel := context.WithTimeout(context.Background(), 5e9)
			defer cancel()
			str, err := c.conn.OpenStreamSync(ctx)
			if err != nil {
				return err
			}
			_ = str.SetDeadline(time.Now().Add(5 * time.Second))
			// Over CWIST_HTTP_MAX_BODY_SIZE: answered (413) before the body.
			if _, err := str.Write(h3HeadersFrame(h3Req("POST", "/", field{"content-length", "999999999999"}))); err != nil {
				return err
			}
			r := readH3Response(str)
			if r.Status == 0 {
				return fmt.Errorf("no early response: %s", r)
			}
			chunk := h3Frame(h3FrameData, make([]byte, 1024))
			for i := 0; i < 200; i++ {
				if _, err := str.Write(chunk); err != nil {
					var se *quic.StreamError
					if errors.As(err, &se) && se.Remote {
						if se.ErrorCode != h3NoError {
							return fmt.Errorf("STOP_SENDING with 0x%x, expected H3_NO_ERROR (0x100)", uint64(se.ErrorCode))
						}
						return nil
					}
					return nil
				}
			}
			return nil // reading was not aborted: allowed (MAY)
		}},
}
