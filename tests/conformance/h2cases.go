package main

import (
	"fmt"

	"golang.org/x/net/http2"
)

// HTTP/2 extended CONNECT (RFC 8441) as seen by a server that does not
// implement it. CWIST has no WebSocket over HTTP/2 and by default does not
// send SETTINGS_ENABLE_CONNECT_PROTOCOL, so every case checks a refusal that
// leaves the connection usable. h2spec and scripts/ci/h2probe.py
// (case_protocol_pseudo: one extended CONNECT is reset) cover the rest.

const kestrel = "Kestrel Http2WebSocketTests.cs"

func h2Req(method, path string, extra ...field) []field {
	return append([]field{{":method", method}, {":scheme", "http"}, {":path", path}, {":authority", "x"}}, extra...)
}

// h2ResetThenServe sends fields on stream 1 and expects RST_STREAM
// PROTOCOL_ERROR (RFC 9113 section 8.1.1, malformed request), then a GET on
// stream 3 on the same connection that gets 200.
func h2ResetThenServe(fields []field) func(string) error {
	return func(t string) error {
		c, err := h2Dial(t)
		if err != nil {
			return err
		}
		defer c.Close()
		if err := c.Headers(1, fields, false); err != nil {
			return err
		}
		r := c.Await(1)
		if !r.RST || r.Code != http2.ErrCodeProtocol {
			return fmt.Errorf("stream 1: %s, expected RST_STREAM PROTOCOL_ERROR", r)
		}
		if err := c.Headers(3, h2Req("GET", "/"), true); err != nil {
			return err
		}
		if r := c.Await(3); r.Status != 200 {
			return fmt.Errorf("stream 3 after the reset: %s, expected status 200", r)
		}
		return nil
	}
}

func init() {
	register("h2",
		Case{ID: "h2-01", Source: kestrel + " (SETTINGS_ENABLE_CONNECT_PROTOCOL negotiation)", RFC: "RFC 8441 section 3",
			Name: "server SETTINGS do not offer extended CONNECT it does not implement", Run: func(t string) error {
				c, err := h2Dial(t)
				if err != nil {
					return err
				}
				defer c.Close()
				if v, ok := c.settings[http2.SettingEnableConnectProtocol]; ok && v != 0 {
					return fmt.Errorf("SETTINGS_ENABLE_CONNECT_PROTOCOL=%d", v)
				}
				return nil
			}},
		Case{ID: "h2-02", Source: kestrel + " HEADERS_Received_SecondRequest_ConnectProtocolReset", RFC: "RFC 8441 section 3, RFC 9113 section 8.1.1",
			Name: "extended CONNECT is reset and the connection keeps serving",
			Run: h2ResetThenServe([]field{{":method", "CONNECT"}, {":protocol", "websocket"}, {":scheme", "http"},
				{":path", "/sync"}, {":authority", "x"}, {"sec-websocket-version", "13"}})},
		Case{ID: "h2-03", Source: kestrel + " ProtocolWithoutCONNECTMethod_Reset", RFC: "RFC 8441 section 4, RFC 9113 section 8.3",
			Name: ":protocol on a GET is reset", Run: h2ResetThenServe(h2Req("GET", "/", field{":protocol", "websocket"}))},
		Case{ID: "h2-04", Source: kestrel + " ExtendedCONNECT_WithoutSchemeOrPath_Reset", RFC: "RFC 8441 section 4, RFC 9113 section 8.5",
			Name: "extended CONNECT without :path or :scheme is reset", Run: func(t string) error {
				for _, fs := range [][]field{
					{{":method", "CONNECT"}, {":protocol", "websocket"}, {":scheme", "http"}, {":authority", "x"}},
					{{":method", "CONNECT"}, {":protocol", "websocket"}, {":path", "/sync"}, {":authority", "x"}},
				} {
					if err := h2ResetThenServe(fs)(t); err != nil {
						return fmt.Errorf("fields %v: %w", fs, err)
					}
				}
				return nil
			}},
		Case{ID: "h2-05", Source: kestrel + " (CONNECT without :protocol)", RFC: "RFC 9113 section 8.5",
			Name: "plain CONNECT carrying :scheme and :path is reset", Run: h2ResetThenServe(
				[]field{{":method", "CONNECT"}, {":scheme", "http"}, {":path", "/"}, {":authority", "x:443"}})},
		Case{ID: "h2-06", Source: kestrel + " (HTTP/1.1 style upgrade on HTTP/2)", RFC: "RFC 9113 section 8.2.2",
			Name: "upgrade field in an HTTP/2 request is reset", Run: h2ResetThenServe(h2Req("GET", "/sync", field{"upgrade", "websocket"}))},
		Case{ID: "h2-07", Source: kestrel + " (HTTP/1.1 style upgrade on HTTP/2)", RFC: "RFC 9113 section 8.6, RFC 9110 section 15.5.1",
			Name: "GET to a WebSocket route over HTTP/2 does not switch protocols", Run: func(t string) error {
				c, err := h2Dial(t)
				if err != nil {
					return err
				}
				defer c.Close()
				if err := c.Headers(1, h2Req("GET", "/sync", field{"sec-websocket-version", "13"},
					field{"sec-websocket-key", "dGhlIHNhbXBsZSBub25jZQ=="}), true); err != nil {
					return err
				}
				r := c.Await(1)
				if r.Status < 400 || r.Status >= 500 {
					return fmt.Errorf("%s, expected a 4xx", r)
				}
				return nil
			}},
	)
}
