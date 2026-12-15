package main

import (
	"bytes"
	"errors"
	"fmt"
	"io"
	"net"
	"sort"
	"strconv"
	"strings"
	"time"
)

// Response is one parsed HTTP/1.1 response.
type Response struct {
	Status  int
	Headers map[string][]string // lowercase names
	Body    []byte
}

func (r Response) Header(name string) string {
	if v := r.Headers[strings.ToLower(name)]; len(v) > 0 {
		return v[0]
	}
	return ""
}

// Exchange is what one raw HTTP/1.1 exchange produced.
type Exchange struct {
	Responses []Response // interim (1xx) responses included
	Closed    bool       // the server closed (or reset) the connection
	Raw       []byte
}

// Finals returns the non-1xx responses.
func (e Exchange) Finals() []Response {
	var out []Response
	for _, r := range e.Responses {
		if r.Status >= 200 {
			out = append(out, r)
		}
	}
	return out
}

// exchange sends raw on a new TCP connection and reads until the server
// closes, or until closeWait passes after the last complete response.
func exchange(target string, raw []byte, closeWait time.Duration) (Exchange, error) {
	return exchangeOpt(target, raw, closeWait, false)
}

// exchangeOpt is exchange; headFirst says the first request is HEAD, so
// its response has no content whatever Content-Length says (RFC 9110
// section 9.3.2).
func exchangeOpt(target string, raw []byte, closeWait time.Duration, headFirst bool) (Exchange, error) {
	conn, err := net.DialTimeout("tcp", target, 3*time.Second)
	if err != nil {
		return Exchange{}, err
	}
	defer conn.Close()
	_ = conn.SetDeadline(time.Now().Add(5 * time.Second))
	_, _ = conn.Write(raw) // the server may reject and close before reading all of it
	var data []byte
	buf := make([]byte, 65536)
	ex := Exchange{}
	for {
		if rs, complete := parseResponsesOpt(data, headFirst); complete && len(rs) > 0 {
			_ = conn.SetReadDeadline(time.Now().Add(closeWait))
		}
		n, err := conn.Read(buf)
		data = append(data, buf[:n]...)
		if err != nil {
			var ne net.Error
			if errors.As(err, &ne) && ne.Timeout() {
				break
			}
			ex.Closed = true // EOF or reset
			break
		}
	}
	ex.Raw = data
	ex.Responses, _ = parseResponsesOpt(data, headFirst)
	return ex, nil
}

// parseResponses parses as many responses as data holds; complete is true
// when data ends exactly at a response boundary.
func parseResponses(data []byte) ([]Response, bool) { return parseResponsesOpt(data, false) }

func parseResponsesOpt(data []byte, headFirst bool) ([]Response, bool) {
	var out []Response
	for len(data) > 0 {
		end := bytes.Index(data, []byte("\r\n\r\n"))
		if end < 0 {
			return out, false
		}
		lines := strings.Split(string(data[:end]), "\r\n")
		parts := strings.SplitN(lines[0], " ", 3)
		if len(parts) < 2 {
			return out, false
		}
		status, err := strconv.Atoi(parts[1])
		if err != nil {
			return out, false
		}
		r := Response{Status: status, Headers: map[string][]string{}}
		for _, l := range lines[1:] {
			if i := strings.IndexByte(l, ':'); i > 0 {
				k := strings.ToLower(strings.TrimSpace(l[:i]))
				r.Headers[k] = append(r.Headers[k], strings.TrimSpace(l[i+1:]))
			}
		}
		data = data[end+4:]
		if status < 200 {
			out = append(out, r)
			continue
		}
		n := 0
		if headFirst && len(out) == 0 {
			// no content in a response to HEAD
		} else if cl := r.Header("content-length"); cl != "" {
			n, _ = strconv.Atoi(cl)
		}
		if len(data) < n {
			r.Body = data
			return append(out, r), false
		}
		r.Body = data[:n]
		data = data[n:]
		out = append(out, r)
	}
	return out, true
}

// expectStatus sends raw and checks that exactly one final response arrives
// with a status in allowed; mustClose also requires the server to close.
func expectStatus(target, raw string, allowed []int, mustClose bool) error {
	ex, err := exchange(target, []byte(raw), 1500*time.Millisecond)
	if err != nil {
		return err
	}
	return checkStatus(ex, allowed, mustClose)
}

func checkStatus(ex Exchange, allowed []int, mustClose bool) error {
	finals := ex.Finals()
	if len(finals) == 0 {
		if ex.Closed {
			return fmt.Errorf("connection closed with no response")
		}
		return fmt.Errorf("no response")
	}
	ok := false
	for _, s := range allowed {
		if finals[0].Status == s {
			ok = true
		}
	}
	if !ok {
		return fmt.Errorf("status %d, expected %s", finals[0].Status, statusList(allowed))
	}
	if len(finals) > 1 {
		return fmt.Errorf("%d responses to one request (statuses %s)", len(finals), statusesOf(finals))
	}
	if mustClose && !ex.Closed {
		return fmt.Errorf("status %d but the connection stayed open", finals[0].Status)
	}
	return nil
}

func statusList(s []int) string {
	c := append([]int(nil), s...)
	sort.Ints(c)
	parts := make([]string, len(c))
	for i, v := range c {
		parts[i] = strconv.Itoa(v)
	}
	return strings.Join(parts, "/")
}

func statusesOf(rs []Response) string {
	parts := make([]string, len(rs))
	for i, r := range rs {
		parts[i] = strconv.Itoa(r.Status)
	}
	return strings.Join(parts, ",")
}

// readUntil reads from conn until pred(data) holds, EOF or the deadline.
func readUntil(conn net.Conn, d time.Duration, pred func([]byte) bool) ([]byte, error) {
	_ = conn.SetReadDeadline(time.Now().Add(d))
	var data []byte
	buf := make([]byte, 65536)
	for !pred(data) {
		n, err := conn.Read(buf)
		data = append(data, buf[:n]...)
		if err != nil {
			if err == io.EOF {
				return data, io.EOF
			}
			return data, err
		}
	}
	return data, nil
}
