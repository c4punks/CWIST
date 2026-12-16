package main

import "fmt"

// The request-target octet rule shared by all three protocols: raw octets
// above 0x7e and the backslash are outside the URI grammar (RFC 3986
// sections 2 and 3.3). HTTP/1 answers 400 (h1-60, h1-75); here the same
// :path is a malformed request.
var badPaths = []string{"/caf\xc3\xa9", "/path\\file", "/p?a=\\b"}

func init() {
	register("h2",
		Case{ID: "h2-08", Source: probe + " MAL-NON-ASCII-URL, MAL-URL-BACKSLASH (HTTP/2 form)", RFC: "RFC 9113 section 8.1.1",
			Name: ":path with raw non-ASCII or a backslash is reset with PROTOCOL_ERROR",
			Run: func(t string) error {
				for _, p := range badPaths {
					if err := h2ResetThenServe(h2Req("GET", p))(t); err != nil {
						return fmt.Errorf(":path %q: %w", p, err)
					}
				}
				return nil
			}})
	register("h3",
		Case{ID: "h3-44", Source: probe + " MAL-NON-ASCII-URL, MAL-URL-BACKSLASH (HTTP/3 form)", RFC: "RFC 9114 section 4.1.2",
			Name: ":path with raw non-ASCII or a backslash is malformed",
			Run: func(t string) error {
				// h3ExpectMalformed takes any 4xx, and an unknown path gets
				// 404 anyway: require the stream reset (or a 400) here.
				for _, p := range badPaths {
					c, err := h3Dial(t)
					if err != nil {
						return err
					}
					r := c.Request(h3HeadersFrame(h3Req("GET", p)), true)
					c.Close()
					if !(r.Reset && r.Status == 0 && r.Code == h3MessageError) && r.Status != 400 {
						return fmt.Errorf(":path %q: %s, expected H3_MESSAGE_ERROR or 400", p, r)
					}
				}
				return nil
			}})
}
