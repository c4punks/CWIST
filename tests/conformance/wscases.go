package main

import (
	"bytes"
	"encoding/binary"
	"errors"
	"fmt"
	"net"
	"strings"
	"time"
)

// WebSocket opening handshake and the frame cases Autobahn TestSuite does
// not make (it only speaks well-formed handshakes). Autobahn 1.* to 13.*
// already run against /sync and /async in scripts/ci/conformance.sh.

const (
	wsSrc       = "websockets/ws" // github.com/websockets/ws test/
	envoySrc    = "Envoy websocket_integration_test.cc"
	acceptValue = "s3pPLMBiTxaQ9kYGzzhZRbK+xOo=" // for dGhlIHNhbXBsZSBub25jZQ==
)

// wsRequest builds an opening handshake for path; extra lines replace
// nothing, they are appended before the blank line. drop names header
// fields of the default set to leave out.
func wsRequest(path, extra string, drop ...string) string {
	lines := []string{
		"Host: x",
		"Connection: Upgrade",
		"Upgrade: websocket",
		"Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==",
		"Sec-WebSocket-Version: 13",
	}
	var b strings.Builder
	b.WriteString("GET " + path + " HTTP/1.1\r\n")
	for _, l := range lines {
		skip := false
		for _, d := range drop {
			skip = skip || strings.HasPrefix(l, d+":")
		}
		if !skip {
			b.WriteString(l + "\r\n")
		}
	}
	b.WriteString(extra + "\r\n")
	return b.String()
}

// wsHandshake sends raw and returns the connection and the parsed response
// head. Bytes after the head stay in rest.
func wsHandshake(target, raw string) (net.Conn, Response, []byte, error) {
	conn, err := net.DialTimeout("tcp", target, 3*time.Second)
	if err != nil {
		return nil, Response{}, nil, err
	}
	_ = conn.SetDeadline(time.Now().Add(5 * time.Second))
	if _, err := conn.Write([]byte(raw)); err != nil {
		conn.Close()
		return nil, Response{}, nil, err
	}
	data, _ := readUntil(conn, 3*time.Second, func(d []byte) bool { return bytes.Contains(d, []byte("\r\n\r\n")) })
	end := bytes.Index(data, []byte("\r\n\r\n"))
	if end < 0 {
		conn.Close()
		return nil, Response{}, nil, fmt.Errorf("no response head (got %q)", trunc(data))
	}
	rs, _ := parseResponses(data[:end+4])
	if len(rs) == 0 {
		conn.Close()
		return nil, Response{}, nil, fmt.Errorf("unparsable response head")
	}
	return conn, rs[0], data[end+4:], nil
}

// wsStatus checks the handshake status only.
func wsStatus(target, raw string, allowed ...int) (Response, error) {
	conn, r, _, err := wsHandshake(target, raw)
	if err != nil {
		return r, err
	}
	conn.Close()
	for _, s := range allowed {
		if r.Status == s {
			return r, nil
		}
	}
	return r, fmt.Errorf("status %d, expected %s", r.Status, statusList(allowed))
}

// wsMasked builds one masked client frame.
func wsMasked(b0 byte, payload []byte) []byte {
	mask := []byte{1, 2, 3, 4}
	var f []byte
	f = append(f, b0)
	switch n := len(payload); {
	case n < 126:
		f = append(f, 0x80|byte(n))
	case n < 65536:
		f = append(f, 0x80|126, byte(n>>8), byte(n))
	default:
		f = append(f, 0x80|127)
		f = binary.BigEndian.AppendUint64(f, uint64(n))
	}
	f = append(f, mask...)
	for i, c := range payload {
		f = append(f, c^mask[i%4])
	}
	return f
}

// wsFrame is one server frame.
type wsFrame struct {
	op      byte
	payload []byte
}

// wsReadFrames reads server frames until a Close frame, EOF or the deadline.
func wsReadFrames(conn net.Conn, pending []byte) ([]wsFrame, error) {
	data := pending
	var out []wsFrame
	buf := make([]byte, 65536)
	_ = conn.SetReadDeadline(time.Now().Add(3 * time.Second))
	for {
		for len(data) >= 2 {
			n := int(data[1] & 0x7f)
			hdr := 2
			if n == 126 {
				if len(data) < 4 {
					break
				}
				n, hdr = int(binary.BigEndian.Uint16(data[2:4])), 4
			} else if n == 127 {
				if len(data) < 10 {
					break
				}
				n, hdr = int(binary.BigEndian.Uint64(data[2:10])), 10
			}
			if len(data) < hdr+n {
				break
			}
			f := wsFrame{op: data[0] & 0x0f, payload: append([]byte(nil), data[hdr:hdr+n]...)}
			out = append(out, f)
			data = data[hdr+n:]
			if f.op == 0x8 {
				return out, nil
			}
		}
		n, err := conn.Read(buf)
		data = append(data, buf[:n]...)
		if err != nil {
			return out, err
		}
	}
}

func closeCode(fs []wsFrame) int {
	for _, f := range fs {
		if f.op == 0x8 && len(f.payload) >= 2 {
			return int(binary.BigEndian.Uint16(f.payload))
		}
	}
	return -1
}

func wsCase(id, src, rfc, name string, run func(t string) error) Case {
	return Case{ID: id, Source: src, RFC: rfc, Name: name, Run: run}
}

// both runs check against the blocking (/sync) and the reactor (/async)
// WebSocket routes.
func both(check func(t, path string) error) func(string) error {
	return func(t string) error {
		for _, p := range []string{"/sync", "/async"} {
			if err := check(t, p); err != nil {
				return fmt.Errorf("%s: %w", p, err)
			}
		}
		return nil
	}
}

func expectReject(extra string, drop ...string) func(string) error {
	return both(func(t, p string) error {
		r, err := wsStatus(t, wsRequest(p, extra, drop...), 400, 426)
		if err == nil && r.Header("sec-websocket-accept") != "" {
			return fmt.Errorf("error response carries Sec-WebSocket-Accept")
		}
		return err
	})
}

// expectExtension checks the negotiated Sec-WebSocket-Extensions (want ""
// means the offer must be declined, so no header at all).
func expectExtension(extra, want string) func(string) error {
	return both(func(t, p string) error {
		r, err := wsStatus(t, wsRequest(p, extra), 101)
		if err != nil {
			return err
		}
		got := strings.Join(r.Headers["sec-websocket-extensions"], ", ")
		if want == "" && got != "" {
			return fmt.Errorf("offer accepted as %q, expected it declined", got)
		}
		if want != "" && got != want && !strings.HasPrefix(got, want+";") {
			return fmt.Errorf("negotiated %q, expected %q", got, want)
		}
		if strings.Contains(got, "foo") {
			return fmt.Errorf("negotiated %q, which echoes a parameter from a declined offer", got)
		}
		return nil
	})
}

// echoAfter completes a handshake, sends frames and expects a text echo of
// "hello" followed by Close 1000.
func echoAfter(raw func(p string) string, frames []byte) func(string) error {
	return both(func(t, p string) error {
		conn, r, rest, err := wsHandshake(t, raw(p))
		if err != nil {
			return err
		}
		defer conn.Close()
		if r.Status != 101 {
			return fmt.Errorf("status %d, expected 101", r.Status)
		}
		if _, err := conn.Write(frames); err != nil {
			return err
		}
		fs, _ := wsReadFrames(conn, rest)
		if len(fs) == 0 || fs[0].op != 0x1 || string(fs[0].payload) != "hello" {
			return fmt.Errorf("no text echo of hello (frames %v)", fs)
		}
		if c := closeCode(fs); c != 1000 {
			return fmt.Errorf("close code %d, expected 1000", c)
		}
		return nil
	})
}

var (
	textHello = wsMasked(0x81, []byte("hello"))
	close1000 = wsMasked(0x88, []byte{0x03, 0xe8})
)

func init() {
	register("ws",
		// Opening handshake (RFC 6455 section 4.2.1).
		wsCase("ws-01", wsSrc+" websocket-server.test.js (Sec-WebSocket-Key is invalid)", "RFC 6455 section 11.3.1",
			"two Sec-WebSocket-Key fields are refused", expectReject("Sec-WebSocket-Key: AQIDBAUGBwgJCgsMDQ4PEA==\r\n")),
		wsCase("ws-02", wsSrc+" websocket-server.test.js (Sec-WebSocket-Version is invalid)", "RFC 6455 section 11.3.5",
			"two Sec-WebSocket-Version fields are refused", expectReject("Sec-WebSocket-Version: 13\r\n")),
		wsCase("ws-03", wsSrc+" websocket-server.test.js (Sec-WebSocket-Key is invalid)", "RFC 6455 section 4.2.1",
			"key decoding to 17 bytes is refused", expectReject("Sec-WebSocket-Key: AAAAAAAAAAAAAAAAAAAAAAA=\r\n", "Sec-WebSocket-Key")),
		wsCase("ws-04", wsSrc+" websocket-server.test.js (Sec-WebSocket-Key is invalid)", "RFC 6455 section 4.2.1",
			"key without base64 padding is refused", expectReject("Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ\r\n", "Sec-WebSocket-Key")),
		wsCase("ws-05", wsSrc+" websocket-server.test.js (Sec-WebSocket-Key is invalid)", "RFC 6455 section 4.2.1",
			"empty key is refused", expectReject("Sec-WebSocket-Key: \r\n", "Sec-WebSocket-Key")),
		wsCase("ws-06", wsSrc+" subprotocol.test.js (optional white space)", "RFC 9110 section 5.5",
			"OWS around the key is not part of it", both(func(t, p string) error {
				r, err := wsStatus(t, wsRequest(p, "Sec-WebSocket-Key:   dGhlIHNhbXBsZSBub25jZQ==  \r\n", "Sec-WebSocket-Key"), 101)
				if err == nil && r.Header("sec-websocket-accept") != acceptValue {
					return fmt.Errorf("Sec-WebSocket-Accept %q", r.Header("sec-websocket-accept"))
				}
				return err
			})),
		wsCase("ws-07", wsSrc+" websocket-server.test.js (Sec-WebSocket-Version is invalid)", "RFC 6455 section 4.4",
			"version tokens that only look like 13 get 426 with Sec-WebSocket-Version: 13", both(func(t, p string) error {
				for _, v := range []string{"12", "0xd", "013", "13.0", "+13", "13, 8"} {
					r, err := wsStatus(t, wsRequest(p, "Sec-WebSocket-Version: "+v+"\r\n", "Sec-WebSocket-Version"), 426)
					if err != nil {
						return fmt.Errorf("version %q: %w", v, err)
					}
					if r.Header("sec-websocket-version") != "13" {
						return fmt.Errorf("version %q: 426 without Sec-WebSocket-Version: 13", v)
					}
				}
				return nil
			})),
		wsCase("ws-08", wsSrc+" websocket-server.test.js (Upgrade header field value is not websocket)", "RFC 6455 section 4.2.1",
			"Upgrade value other than websocket is refused", both(func(t, p string) error {
				for _, v := range []string{"foo", "websocket/13"} {
					if _, err := wsStatus(t, wsRequest(p, "Upgrade: "+v+"\r\n", "Upgrade"), 400, 426); err != nil {
						return fmt.Errorf("Upgrade %q: %w", v, err)
					}
				}
				return nil
			})),
		wsCase("ws-09", wsSrc+" websocket-server.test.js", "RFC 6455 section 4.2.1",
			"Upgrade token is case-insensitive and may arrive on a second line", both(func(t, p string) error {
				for _, extra := range []string{"Upgrade: WebSocket\r\n", "Upgrade: WEBSOCKET\r\n", "Upgrade: foo\r\nUpgrade: websocket\r\n"} {
					if _, err := wsStatus(t, wsRequest(p, extra, "Upgrade"), 101); err != nil {
						return fmt.Errorf("%q: %w", extra, err)
					}
				}
				return nil
			})),
		wsCase("ws-10", wsSrc+" websocket-server.test.js (Connection header is missing)", "RFC 6455 section 4.2.1",
			"handshake without Connection is refused", expectReject("", "Connection")),
		wsCase("ws-11", wsSrc+" websocket-server.test.js (Hixie-76)", "RFC 6455 section 4.2.1",
			"Hixie-76 handshake (Key1/Key2, no Sec-WebSocket-Key) is refused",
			expectReject("Sec-WebSocket-Key1: 4 @1  46546xW%0l 1 5\r\nSec-WebSocket-Key2: 12998 5 Y3 1  .P00\r\n",
				"Sec-WebSocket-Key", "Sec-WebSocket-Version")),
		wsCase("ws-12", wsSrc+" websocket-server.test.js (path does not match)", "RFC 9110 section 15.5.5",
			"upgrade to a path with no WebSocket route is not switched", func(t string) error {
				_, err := wsStatus(t, wsRequest("/nope", ""), 404, 400)
				return err
			}),
		wsCase("ws-13", wsSrc+" websocket-server.test.js (method is not GET)", "RFC 6455 section 4.1",
			"HEAD with upgrade headers is not switched", both(func(t, p string) error {
				raw := strings.Replace(wsRequest(p, ""), "GET ", "HEAD ", 1)
				ex, err := exchange(t, []byte(raw), 500*time.Millisecond)
				if err != nil {
					return err
				}
				if len(ex.Responses) == 0 || ex.Responses[0].Status == 101 {
					return fmt.Errorf("switched protocols (or no response) for HEAD")
				}
				if f := ex.Finals(); len(f) > 0 && len(f[0].Body) > 0 {
					return fmt.Errorf("HEAD response carries content")
				}
				return nil
			})),
		wsCase("ws-14", envoySrc+" NonWebsocketUpgrade", "RFC 9110 section 7.8",
			"unsupported Upgrade on a plain route is ignored", func(t string) error {
				return expectStatus(t, "GET / HTTP/1.1\r\nHost: x\r\nConnection: Upgrade\r\nUpgrade: foo\r\n\r\n", []int{200}, false)
			}),

		// Subprotocols and extensions (RFC 6455 section 4.2.2, RFC 7692).
		wsCase("ws-15", wsSrc+" subprotocol.test.js, websocket-server.test.js (handleProtocols)", "RFC 6455 section 4.2.2",
			"no Sec-WebSocket-Protocol in the 101 when the server selected none", both(func(t, p string) error {
				for _, v := range []string{"chat, superchat", "chat, chat", ""} {
					r, err := wsStatus(t, wsRequest(p, "Sec-WebSocket-Protocol: "+v+"\r\n"), 101)
					if err != nil {
						return fmt.Errorf("offer %q: %w", v, err)
					}
					if r.Header("sec-websocket-protocol") != "" {
						return fmt.Errorf("offer %q: echoed %q", v, r.Header("sec-websocket-protocol"))
					}
				}
				return nil
			})),
		wsCase("ws-16", wsSrc+" permessage-deflate.test.js (parameter has an invalid name)", "RFC 7692 section 5",
			"offer with an unknown parameter is declined", expectExtension("Sec-WebSocket-Extensions: permessage-deflate; foo\r\n", "")),
		wsCase("ws-17", wsSrc+" permessage-deflate.test.js (multiple values)", "RFC 7692 section 7",
			"offer with a repeated parameter is declined",
			expectExtension("Sec-WebSocket-Extensions: permessage-deflate; server_no_context_takeover; server_no_context_takeover\r\n", "")),
		wsCase("ws-18", wsSrc+" permessage-deflate.test.js (client_no_context_takeover has a value)", "RFC 7692 section 7.1.1.2",
			"client_no_context_takeover with a value is declined",
			expectExtension("Sec-WebSocket-Extensions: permessage-deflate; client_no_context_takeover=10\r\n", "")),
		wsCase("ws-19", wsSrc+" permessage-deflate.test.js (invalid server_max_window_bits)", "RFC 7692 section 7.1.2.1",
			"server_max_window_bits=7 is declined",
			expectExtension("Sec-WebSocket-Extensions: permessage-deflate; server_max_window_bits=7\r\n", "")),
		wsCase("ws-20", wsSrc+" permessage-deflate.test.js (invalid client_max_window_bits)", "RFC 7692 section 7.1.2.2",
			"client_max_window_bits outside 8..15 or not decimal is declined", both(func(t, p string) error {
				for _, v := range []string{"16", "0xa", "10.0", ""} {
					if err := expectExtension("Sec-WebSocket-Extensions: permessage-deflate; client_max_window_bits="+v+"\r\n", "")(t); err != nil {
						return fmt.Errorf("value %q: %w", v, err)
					}
				}
				return nil
			})),
		wsCase("ws-21", wsSrc+" permessage-deflate.test.js (accepts the first supported offer)", "RFC 7692 section 5.1",
			"an invalid first offer falls back to the next one",
			expectExtension("Sec-WebSocket-Extensions: permessage-deflate; foo, permessage-deflate; client_max_window_bits\r\n",
				"permessage-deflate")),
		wsCase("ws-22", wsSrc+" extension.test.js (unsupported extensions)", "RFC 6455 section 9.1",
			"an extension that was not offered is never answered", both(func(t, p string) error {
				for _, v := range []string{"foo; bar", "x-webkit-deflate-frame"} {
					if err := expectExtension("Sec-WebSocket-Extensions: "+v+"\r\n", "")(t); err != nil {
						return fmt.Errorf("offer %q: %w", v, err)
					}
				}
				return nil
			})),

		// Request content and data around the handshake.
		wsCase("ws-23", envoySrc+" BidirectionalUpgradeWithContentLength", "RFC 9110 section 7.8",
			"request content (Content-Length) is not read as frames",
			echoAfter(func(p string) string { return wsRequest(p, "Content-Length: 5\r\n") + "hello" }, append(append([]byte{}, textHello...), close1000...))),
		wsCase("ws-24", envoySrc+" BidirectionalUpgradeWithTransferEncoding", "RFC 9110 section 7.8",
			"request content (chunked) is not read as frames",
			echoAfter(func(p string) string { return wsRequest(p, "Transfer-Encoding: chunked\r\n") + "0\r\n\r\n" }, append(append([]byte{}, textHello...), close1000...))),
		wsCase("ws-25", wsSrc+" websocket.test.js (ignores any data after a close frame)", "RFC 6455 section 5.5.1",
			"data after the client's Close is not processed", both(func(t, p string) error {
				conn, r, rest, err := wsHandshake(t, wsRequest(p, ""))
				if err != nil {
					return err
				}
				defer conn.Close()
				if r.Status != 101 {
					return fmt.Errorf("status %d", r.Status)
				}
				_, _ = conn.Write(append(append([]byte{}, close1000...), textHello...))
				fs, _ := wsReadFrames(conn, rest)
				for _, f := range fs {
					if f.op == 0x1 {
						return fmt.Errorf("echoed a text frame sent after Close")
					}
				}
				if c := closeCode(fs); c != 1000 {
					return fmt.Errorf("close code %d, expected 1000", c)
				}
				return nil
			})),
		wsCase("ws-27", wsSrc+" websocket.test.js (close event is raised when server closes connection)", "RFC 6455 section 7.1.1",
			"after the closing handshake the server closes the TCP connection first (SHOULD)", both(func(t, p string) error {
				conn, r, rest, err := wsHandshake(t, wsRequest(p, ""))
				if err != nil {
					return err
				}
				defer conn.Close()
				if r.Status != 101 {
					return fmt.Errorf("status %d", r.Status)
				}
				if _, err := conn.Write(close1000); err != nil {
					return err
				}
				fs, err := wsReadFrames(conn, rest)
				if c := closeCode(fs); c != 1000 {
					return fmt.Errorf("close code %d, expected 1000", c)
				}
				if err == nil { // stopped at the Close frame: wait for EOF
					_, err = readUntil(conn, 3*time.Second, func([]byte) bool { return false })
				}
				var ne net.Error
				if errors.As(err, &ne) && ne.Timeout() {
					return fmt.Errorf("the server kept the TCP connection open after the Close exchange")
				}
				return nil
			})),
		wsCase("ws-26", wsSrc+" receiver.test.js (payload length > 2^53 - 1)", "RFC 6455 section 5.2",
			"64-bit length with the most significant bit set fails with 1002", both(func(t, p string) error {
				conn, r, rest, err := wsHandshake(t, wsRequest(p, ""))
				if err != nil {
					return err
				}
				defer conn.Close()
				if r.Status != 101 {
					return fmt.Errorf("status %d", r.Status)
				}
				_, _ = conn.Write([]byte{0x82, 0xff, 0x80, 0, 0, 0, 0, 0, 0, 1, 1, 2, 3, 4})
				fs, _ := wsReadFrames(conn, rest)
				if c := closeCode(fs); c != 1002 {
					return fmt.Errorf("close code %d, expected 1002", c)
				}
				return nil
			})),
	)
}
