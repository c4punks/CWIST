package main

import (
	"bytes"
	"context"
	"crypto/tls"
	"errors"
	"fmt"
	"io"
	"net"
	"time"

	"github.com/quic-go/qpack"
	"github.com/quic-go/quic-go"
	"github.com/quic-go/quic-go/quicvarint"
)

// HTTP/3 frame types (RFC 9114 section 7.2) and error codes (section 8.1).
const (
	h3FrameData     = 0x00
	h3FrameHeaders  = 0x01
	h3FrameSettings = 0x04
	h3FrameGoaway   = 0x07

	h3NoError            = 0x100
	h3GeneralProtocol    = 0x101
	h3FrameUnexpected    = 0x105
	h3RequestRejected    = 0x10b
	h3MessageError       = 0x10e
	h3SettingsExtConn    = 0x08 // SETTINGS_ENABLE_CONNECT_PROTOCOL, RFC 9220 section 3
	h3SettingsH3Datagram = 0x33 // SETTINGS_H3_DATAGRAM, RFC 9297 section 2.1.1
)

// h3Conn is a minimal HTTP/3 client connection that writes request streams
// byte by byte, so a case can send what a real client library refuses to.
type h3Conn struct {
	conn     *quic.Conn
	ctrl     *quic.SendStream  // our control stream
	settings map[uint64]uint64 // the server's SETTINGS, once read
	setErr   error
	setDone  chan struct{}
}

func h3Dial(target string) (*h3Conn, error) { return h3DialSettings(target, nil) }

// h3DialSettings dials with settings (identifier, value pairs, already
// varint-encoded) as the payload of our SETTINGS frame.
func h3DialSettings(target string, settings []byte) (*h3Conn, error) {
	return h3DialCtrl(target, h3Frame(h3FrameSettings, settings))
}

// h3DialCtrl dials and writes ctrl (frames) after the control stream type.
func h3DialCtrl(target string, ctrlFrames []byte) (*h3Conn, error) {
	ctx, cancel := context.WithTimeout(context.Background(), 5*time.Second)
	defer cancel()
	conn, err := quic.DialAddr(ctx, target, &tls.Config{
		InsecureSkipVerify: true, // the conformance server uses an ephemeral certificate
		NextProtos:         []string{"h3"},
	}, &quic.Config{MaxIdleTimeout: 10 * time.Second, EnableDatagrams: true})
	if err != nil {
		return nil, err
	}
	c := &h3Conn{conn: conn, setDone: make(chan struct{})}
	// Our control stream: stream type 0x00, then an empty SETTINGS frame.
	ctrl, err := conn.OpenUniStreamSync(ctx)
	if err != nil {
		conn.CloseWithError(0, "")
		return nil, err
	}
	c.ctrl = ctrl
	b := quicvarint.Append(nil, 0x00)
	b = append(b, ctrlFrames...)
	if _, err := ctrl.Write(b); err != nil {
		conn.CloseWithError(0, "")
		return nil, err
	}
	go c.readServerControl()
	return c, nil
}

func (c *h3Conn) Close() { c.conn.CloseWithError(h3NoError, "") }

// readServerControl accepts the server's unidirectional streams and parses
// the SETTINGS frame on its control stream.
func (c *h3Conn) readServerControl() {
	done := false
	finish := func(err error) {
		if !done {
			c.setErr = err
			done = true
			close(c.setDone)
		}
	}
	for {
		str, err := c.conn.AcceptUniStream(context.Background())
		if err != nil {
			finish(err)
			return
		}
		go func(str *quic.ReceiveStream) {
			r := quicvarint.NewReader(str)
			typ, err := quicvarint.Read(r)
			if err != nil || typ != 0x00 {
				_, _ = io.Copy(io.Discard, str) // QPACK streams and others
				return
			}
			ft, err := quicvarint.Read(r)
			if err != nil {
				finish(err)
				return
			}
			fl, err := quicvarint.Read(r)
			if err != nil {
				finish(err)
				return
			}
			if ft != h3FrameSettings {
				finish(fmt.Errorf("first frame on the server control stream is 0x%x, not SETTINGS", ft))
				return
			}
			payload := make([]byte, fl)
			if _, err := io.ReadFull(r, payload); err != nil {
				finish(err)
				return
			}
			s := map[uint64]uint64{}
			pr := bytes.NewReader(payload)
			for pr.Len() > 0 {
				id, err1 := quicvarint.Read(pr)
				v, err2 := quicvarint.Read(pr)
				if err1 != nil || err2 != nil {
					finish(fmt.Errorf("truncated SETTINGS payload"))
					return
				}
				s[id] = v
			}
			c.settings = s
			finish(nil)
			_, _ = io.Copy(io.Discard, str)
		}(str)
	}
}

// Settings waits for the server's SETTINGS frame.
func (c *h3Conn) Settings() (map[uint64]uint64, error) {
	select {
	case <-c.setDone:
		return c.settings, c.setErr
	case <-time.After(5 * time.Second):
		return nil, fmt.Errorf("no SETTINGS from the server")
	}
}

type field struct{ name, value string }

func h3Frame(typ uint64, payload []byte) []byte {
	b := quicvarint.Append(nil, typ)
	b = quicvarint.Append(b, uint64(len(payload)))
	return append(b, payload...)
}

func h3HeadersFrame(fields []field) []byte {
	var blk bytes.Buffer
	enc := qpack.NewEncoder(&blk)
	for _, f := range fields {
		_ = enc.WriteField(qpack.HeaderField{Name: f.name, Value: f.value})
	}
	return h3Frame(h3FrameHeaders, blk.Bytes())
}

// h3Result is how the server ended one request stream.
type h3Result struct {
	Status  int
	Fields  []field // response header fields
	Body    []byte
	Reset   bool   // the server reset the stream
	Code    uint64 // its error code
	Timeout bool   // nothing ended the stream within the deadline
	ConnErr error  // the connection was closed instead
}

func (r h3Result) String() string {
	switch {
	case r.Timeout && r.Status == 0:
		return "no response within 5 s"
	case r.ConnErr != nil:
		return "connection error: " + r.ConnErr.Error()
	case r.Reset && r.Status == 0:
		return fmt.Sprintf("stream reset 0x%x", r.Code)
	default:
		return fmt.Sprintf("status %d", r.Status)
	}
}

// Request writes raw (already framed) bytes on a new request stream, closes
// the sending side when fin is set and reads what comes back.
func (c *h3Conn) Request(raw []byte, fin bool) h3Result {
	ctx, cancel := context.WithTimeout(context.Background(), 5*time.Second)
	defer cancel()
	str, err := c.conn.OpenStreamSync(ctx)
	if err != nil {
		return h3Result{ConnErr: err}
	}
	_ = str.SetDeadline(time.Now().Add(5 * time.Second))
	if _, err := str.Write(raw); err != nil {
		return classifyH3(err, h3Result{})
	}
	if fin {
		_ = str.Close()
	}
	return readH3Response(str)
}

func readH3Response(str *quic.Stream) h3Result {
	var res h3Result
	r := quicvarint.NewReader(str)
	for {
		typ, err := quicvarint.Read(r)
		if err != nil {
			if errors.Is(err, io.EOF) {
				return res
			}
			return classifyH3(err, res)
		}
		l, err := quicvarint.Read(r)
		if err != nil {
			return classifyH3(err, res)
		}
		payload := make([]byte, l)
		if _, err := io.ReadFull(r, payload); err != nil {
			return classifyH3(err, res)
		}
		switch typ {
		case h3FrameHeaders:
			dec := qpack.NewDecoder().Decode(payload)
			var fields []field
			for {
				hf, err := dec()
				if err != nil {
					break
				}
				fields = append(fields, field{hf.Name, hf.Value})
			}
			if res.Status == 0 || res.Status < 200 {
				res.Fields = fields
				for _, f := range fields {
					if f.name == ":status" {
						fmt.Sscanf(f.value, "%d", &res.Status)
					}
				}
			}
		case h3FrameData:
			res.Body = append(res.Body, payload...)
		}
	}
}

// connCloseCode waits until the server closes the connection and returns
// the application error code it used.
func (c *h3Conn) connCloseCode(d time.Duration) (uint64, error) {
	select {
	case <-c.conn.Context().Done():
	case <-time.After(d):
		return 0, fmt.Errorf("the connection stayed open")
	}
	var ae *quic.ApplicationError
	if err := context.Cause(c.conn.Context()); errors.As(err, &ae) && ae.Remote {
		return uint64(ae.ErrorCode), nil
	} else {
		return 0, fmt.Errorf("connection ended by %v", err)
	}
}

func classifyH3(err error, res h3Result) h3Result {
	var se *quic.StreamError
	var ne net.Error
	switch {
	case errors.As(err, &se):
		res.Reset, res.Code = true, uint64(se.ErrorCode)
	case errors.As(err, &ne) && ne.Timeout():
		res.Timeout = true
	default:
		res.ConnErr = err
	}
	return res
}

// h3Req returns the pseudo-header fields of a well-formed request.
func h3Req(method, path string, extra ...field) []field {
	f := []field{{":method", method}, {":scheme", "https"}, {":path", path}, {":authority", "localhost"}}
	return append(f, extra...)
}

// h3ExpectMalformed checks the RFC 9114 section 4.1.2 outcome for a malformed
// request: a stream error of type H3_MESSAGE_ERROR, or (allowed by section
// 4.1.2, "MAY send ... before closing or resetting") a 4xx response. A
// connection error is not acceptable for a malformed request alone.
func h3ExpectMalformed(target string, raw []byte) error {
	c, err := h3Dial(target)
	if err != nil {
		return err
	}
	defer c.Close()
	r := c.Request(raw, true)
	switch {
	case r.ConnErr != nil:
		return fmt.Errorf("%s", r)
	case r.Status >= 400 && r.Status < 500:
		return nil
	case r.Reset && r.Status == 0 && r.Code == h3MessageError:
		return nil
	case r.Reset && r.Status == 0:
		return fmt.Errorf("stream reset with 0x%x, expected H3_MESSAGE_ERROR (0x10e)", r.Code)
	default:
		return fmt.Errorf("%s, expected H3_MESSAGE_ERROR or a 4xx", r)
	}
}
