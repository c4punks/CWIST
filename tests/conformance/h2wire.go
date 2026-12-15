package main

import (
	"bytes"
	"fmt"
	"net"
	"time"

	"golang.org/x/net/http2"
	"golang.org/x/net/http2/hpack"
)

// h2Conn is a cleartext HTTP/2 connection (prior knowledge, RFC 9113
// section 3.3) driven frame by frame.
type h2Conn struct {
	nc       net.Conn
	fr       *http2.Framer
	enc      *hpack.Encoder
	encBuf   bytes.Buffer
	dec      *hpack.Decoder
	settings map[http2.SettingID]uint32 // the server's first SETTINGS
}

func h2Dial(target string) (*h2Conn, error) {
	nc, err := net.DialTimeout("tcp", target, 3*time.Second)
	if err != nil {
		return nil, err
	}
	_ = nc.SetDeadline(time.Now().Add(5 * time.Second))
	c := &h2Conn{nc: nc, settings: map[http2.SettingID]uint32{}}
	c.fr = http2.NewFramer(nc, nc)
	c.fr.ReadMetaHeaders = nil
	c.enc = hpack.NewEncoder(&c.encBuf)
	c.dec = hpack.NewDecoder(4096, nil)
	if _, err := nc.Write([]byte(http2.ClientPreface)); err != nil {
		nc.Close()
		return nil, err
	}
	if err := c.fr.WriteSettings(); err != nil {
		nc.Close()
		return nil, err
	}
	// The server's connection preface starts with SETTINGS (section 3.4).
	f, err := c.fr.ReadFrame()
	if err != nil {
		nc.Close()
		return nil, err
	}
	sf, ok := f.(*http2.SettingsFrame)
	if !ok || sf.IsAck() {
		nc.Close()
		return nil, fmt.Errorf("first server frame is %v, not SETTINGS", f.Header().Type)
	}
	_ = sf.ForeachSetting(func(s http2.Setting) error { c.settings[s.ID] = s.Val; return nil })
	_ = c.fr.WriteSettingsAck()
	return c, nil
}

func (c *h2Conn) Close() { c.nc.Close() }

func (c *h2Conn) block(fields []field) []byte {
	c.encBuf.Reset()
	for _, f := range fields {
		_ = c.enc.WriteField(hpack.HeaderField{Name: f.name, Value: f.value})
	}
	return append([]byte(nil), c.encBuf.Bytes()...)
}

func (c *h2Conn) Headers(stream uint32, fields []field, endStream bool) error {
	return c.fr.WriteHeaders(http2.HeadersFrameParam{
		StreamID: stream, BlockFragment: c.block(fields), EndStream: endStream, EndHeaders: true,
	})
}

// h2Result is how the server ended one stream.
type h2Result struct {
	Status int
	Body   []byte
	RST    bool
	Code   http2.ErrCode
	Goaway bool
	GoCode http2.ErrCode
	Closed bool
}

func (r h2Result) String() string {
	switch {
	case r.Goaway:
		return fmt.Sprintf("GOAWAY %v", r.GoCode)
	case r.RST && r.Status == 0:
		return fmt.Sprintf("RST_STREAM %v", r.Code)
	case r.Closed && r.Status == 0:
		return "connection closed"
	default:
		return fmt.Sprintf("status %d", r.Status)
	}
}

// Await reads frames until stream ends (END_STREAM, RST_STREAM, GOAWAY or
// connection close).
func (c *h2Conn) Await(stream uint32) h2Result {
	var res h2Result
	for {
		f, err := c.fr.ReadFrame()
		if err != nil {
			res.Closed = true
			return res
		}
		switch f := f.(type) {
		case *http2.SettingsFrame:
			if !f.IsAck() {
				_ = c.fr.WriteSettingsAck()
			}
		case *http2.PingFrame:
			if !f.IsAck() {
				_ = c.fr.WritePing(true, f.Data)
			}
		case *http2.GoAwayFrame:
			res.Goaway, res.GoCode = true, f.ErrCode
			return res
		case *http2.RSTStreamFrame:
			if f.StreamID == stream {
				res.RST, res.Code = true, f.ErrCode
				return res
			}
		case *http2.HeadersFrame:
			if f.StreamID != stream {
				continue
			}
			hfs, _ := c.dec.DecodeFull(f.HeaderBlockFragment())
			for _, hf := range hfs {
				if hf.Name == ":status" && (res.Status == 0 || res.Status < 200) {
					fmt.Sscanf(hf.Value, "%d", &res.Status)
				}
			}
			if f.StreamEnded() {
				return res
			}
		case *http2.DataFrame:
			if f.StreamID != stream {
				continue
			}
			res.Body = append(res.Body, f.Data()...)
			if len(f.Data()) > 0 {
				_ = c.fr.WriteWindowUpdate(0, uint32(len(f.Data())))
				_ = c.fr.WriteWindowUpdate(stream, uint32(len(f.Data())))
			}
			if f.StreamEnded() {
				return res
			}
		}
	}
}
