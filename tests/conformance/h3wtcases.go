package main

import (
	"fmt"
	"time"

	"github.com/quic-go/quic-go/quicvarint"
)

// HTTP datagrams (RFC 9297) and the WebTransport CONNECT stream, against a
// conformance server started with CONFORMANCE_H3_WT (a WebTransport session
// handler is registered, so the server advertises extended CONNECT and
// SETTINGS_H3_DATAGRAM).

const h3DatagramError = 0x33

// h3wtDial dials with SETTINGS_H3_DATAGRAM=1 and SETTINGS_ENABLE_CONNECT_PROTOCOL=1
// and waits for the server's SETTINGS.
func h3wtDial(t string) (*h3Conn, error) {
	c, err := h3DialSettings(t, quicvarint.Append(quicvarint.Append(quicvarint.Append(quicvarint.Append(nil,
		h3SettingsH3Datagram), 1), h3SettingsExtConn), 1))
	if err != nil {
		return nil, err
	}
	if _, err := c.Settings(); err != nil {
		c.Close()
		return nil, err
	}
	return c, nil
}

func datagram(quarter uint64, payload string) []byte {
	return append(quicvarint.Append(nil, quarter), payload...)
}

// stillServes checks that the connection is open and answers a GET.
func (c *h3Conn) stillServes() error {
	time.Sleep(100 * time.Millisecond)
	if c.conn.Context().Err() != nil {
		return fmt.Errorf("the connection was closed")
	}
	if r := c.Request(h3HeadersFrame(h3Req("GET", "/")), true); r.Status != 200 {
		return fmt.Errorf("GET afterwards: %s", r)
	}
	return nil
}

func wtConnect() []field {
	return []field{{":method", "CONNECT"}, {":protocol", "webtransport"}, {":scheme", "https"},
		{":path", "/"}, {":authority", "localhost"}}
}

func init() {
	register("h3wt",
		Case{ID: "h3wt-01", Source: wptWS + " test_local_settings_enable_extended_connect, " + aioquic + " _validate_settings", RFC: "RFC 9220 section 3, RFC 9297 section 2.1.1",
			Name: "with a WebTransport handler the server offers extended CONNECT, HTTP/3 datagrams and QUIC DATAGRAM", Run: func(t string) error {
				c, err := h3wtDial(t)
				if err != nil {
					return err
				}
				defer c.Close()
				s, _ := c.Settings()
				if s[h3SettingsExtConn] != 1 || s[h3SettingsH3Datagram] != 1 {
					return fmt.Errorf("SETTINGS %v lack ENABLE_CONNECT_PROTOCOL=1 or H3_DATAGRAM=1", s)
				}
				if !c.conn.ConnectionState().SupportsDatagrams.Remote {
					return fmt.Errorf("SETTINGS_H3_DATAGRAM=1 but no max_datagram_frame_size transport parameter")
				}
				return nil
			}},
		Case{ID: "h3wt-02", Source: aioquic + " test_handle_datagram_stream_state", RFC: "RFC 9297 section 2.1",
			Name: "datagram for a stream whose receive side is closed is silently dropped",
			Run: func(t string) error {
				c, err := h3wtDial(t)
				if err != nil {
					return err
				}
				defer c.Close()
				// Use /slow (deferred 400 ms response) with FIN on the request so
				// the receive side is closed while stream 0 is still open in lsquic.
				// Sending after a completed GET races closed-stream eviction and
				// hits the lsquic unknown-stream close tracked by h3wt-03.
				done := make(chan h3Result, 1)
				go func() { done <- c.Request(h3HeadersFrame(h3Req("GET", "/slow")), true) }()
				time.Sleep(100 * time.Millisecond)
				if err := c.conn.SendDatagram(datagram(0, "late")); err != nil {
					return err
				}
				if r := <-done; r.Status != 200 {
					return fmt.Errorf("slow GET: %s", r)
				}
				return c.stillServes()
			}},
		Case{ID: "h3wt-03", Source: aioquic + " test_handle_datagram_before_headers", RFC: "RFC 9297 section 2.1",
			Name: "datagram for a stream not yet created is dropped or buffered",
			Run: func(t string) error {
				c, err := h3wtDial(t)
				if err != nil {
					return err
				}
				defer c.Close()
				if err := c.conn.SendDatagram(datagram(25, "early")); err != nil {
					return err
				}
				return c.stillServes()
			}},
		Case{ID: "h3wt-04", Source: aioquic + " test_handle_datagram_before_headers (beyond limits)", RFC: "RFC 9297 section 2.1",
			Name:  "datagram for a stream beyond the stream limit is H3_ID_ERROR (SHOULD)",
			XFail: "a datagram with Quarter Stream ID 2^40 closes the connection with H3_DATAGRAM_ERROR (0x33) instead of H3_ID_ERROR (0x108)",
			Run: func(t string) error {
				c, err := h3wtDial(t)
				if err != nil {
					return err
				}
				defer c.Close()
				if err := c.conn.SendDatagram(datagram(1<<40, "x")); err != nil {
					return err
				}
				code, err := c.connCloseCode(3e9)
				if err != nil {
					return err
				}
				if code != h3IDError {
					return fmt.Errorf("connection closed with 0x%x, expected H3_ID_ERROR (0x108)", code)
				}
				return nil
			}},
		Case{ID: "h3wt-05", Source: aioquic + " test_handle_datagram_truncated", RFC: "RFC 9297 section 2.1",
			Name:  "datagram too short for a Quarter Stream ID is H3_DATAGRAM_ERROR",
			XFail: "needs upstream lsquic change: lsquic 4.13.0 (main's pin, with patches/lsquic) has no RFC 9297 HTTP Datagram handling and ignores the datagram; dev's lsquic pin has it",
			Run: func(t string) error {
				c, err := h3wtDial(t)
				if err != nil {
					return err
				}
				defer c.Close()
				if err := c.conn.SendDatagram([]byte{0x40}); err != nil { // 2-byte varint cut after 1 byte
					return err
				}
				code, err := c.connCloseCode(3e9)
				if err != nil {
					return err
				}
				if code != h3DatagramError {
					return fmt.Errorf("connection closed with 0x%x, expected H3_DATAGRAM_ERROR (0x33)", code)
				}
				return nil
			}},
		Case{ID: "h3wt-06", Source: aioquic + " test_handle_datagram_quarter_stream_id_too_large", RFC: "RFC 9297 section 2.1",
			Name:  "Quarter Stream ID above 2^60-1 is H3_DATAGRAM_ERROR",
			XFail: "needs upstream lsquic change: lsquic 4.13.0 (main's pin, with patches/lsquic) has no RFC 9297 HTTP Datagram handling and ignores the datagram; dev's lsquic pin has it",
			Run: func(t string) error {
				c, err := h3wtDial(t)
				if err != nil {
					return err
				}
				defer c.Close()
				if err := c.conn.SendDatagram(datagram(1<<60, "x")); err != nil {
					return err
				}
				code, err := c.connCloseCode(3e9)
				if err != nil {
					return err
				}
				if code != h3DatagramError {
					return fmt.Errorf("connection closed with 0x%x, expected H3_DATAGRAM_ERROR (0x33)", code)
				}
				return nil
			}},
		Case{ID: "h3wt-07", Source: h3conf + " PLAN.md (GET + datagram), " + aioquic + " (datagram on a request stream)", RFC: "RFC 9297 section 2",
			Name:  "datagram on a POST request stream aborts it with H3_DATAGRAM_ERROR",
			XFail: "needs upstream lsquic change: lsquic 4.13.0 (main's pin, with patches/lsquic) has no HTTP Datagram callbacks, so the datagram never reaches the request stream; dev's lsquic pin has them",
			Run: func(t string) error {
				c, err := h3wtDial(t)
				if err != nil {
					return err
				}
				defer c.Close()
				done := make(chan h3Result, 1)
				go func() { done <- c.Request(h3HeadersFrame(h3Req("POST", "/")), false) }()
				time.Sleep(200 * time.Millisecond)
				if err := c.conn.SendDatagram(datagram(0, "x")); err != nil {
					return err
				}
				r := <-done
				if r.Reset && r.Code == h3DatagramError {
					return nil
				}
				return fmt.Errorf("%s, expected the stream aborted with H3_DATAGRAM_ERROR", r)
			}},
		Case{ID: "h3wt-08", Source: wptWT + " test_connect_headers_ending_stream_close_input", RFC: "RFC 9220 section 3",
			Name: "20 extended CONNECTs that end the stream at once leave the connection serving", Run: func(t string) error {
				c, err := h3wtDial(t)
				if err != nil {
					return err
				}
				defer c.Close()
				for i := 0; i < 20; i++ {
					if r := c.Request(h3HeadersFrame(wtConnect()), true); r.ConnErr != nil {
						return fmt.Errorf("CONNECT %d: %s", i+1, r)
					}
				}
				return c.stillServes()
			}},
		Case{ID: "h3wt-09", Source: wptWT + " capsule.py test_final_invalid", RFC: "RFC 9297 section 3.3",
			Name:  "truncated capsule at the end of the CONNECT stream is a malformed message (H3_MESSAGE_ERROR)",
			XFail: "needs upstream lsquic change: lsquic 4.13.0 (main's pin, with patches/lsquic) does not parse capsules on the CONNECT stream and resets it with 0x0; dev's lsquic pin does (fc95288)",
			Run: func(t string) error {
				c, err := h3wtDial(t)
				if err != nil {
					return err
				}
				defer c.Close()
				r := c.Request(append(h3HeadersFrame(wtConnect()), h3Frame(h3FrameData, []byte{0x40})...), true)
				if r.Reset && r.Code == h3MessageError {
					return nil
				}
				if r.Status >= 400 && r.Status < 500 {
					return nil
				}
				code, err := c.connCloseCode(2e9)
				if err == nil && code == h3MessageError {
					return nil
				}
				if err == nil {
					return fmt.Errorf("connection closed with 0x%x, expected H3_MESSAGE_ERROR", code)
				}
				return fmt.Errorf("%s, expected H3_MESSAGE_ERROR", r)
			}},
	)
}
