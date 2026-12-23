#!/usr/bin/env python3
"""HTTP/2 checks that h2spec does not make (RFC 9113, RFC 7541).

Each case opens a cleartext HTTP/2 connection (prior knowledge) to the
conformance server and checks one requirement h2spec 2.6 leaves out. Needs the
`hpack` package.

Usage: h2probe.py HOST PORT
"""

import socket
import struct
import sys

import hpack

HOST, PORT = sys.argv[1], int(sys.argv[2])
PREFACE = b"PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n"
DATA, HEADERS, PRIORITY, RST, SETTINGS, PING, GOAWAY, WINDOW_UPDATE, CONT = 0, 1, 2, 3, 4, 6, 7, 8, 9
END_STREAM, ACK, END_HEADERS = 0x1, 0x1, 0x4
NO_ERROR, PROTOCOL_ERROR, REFUSED_STREAM = 0x0, 0x1, 0x7


def frame(ftype, flags, stream, payload=b""):
    return struct.pack(">I", len(payload))[1:] + bytes([ftype, flags]) + struct.pack(">I", stream) + payload


def settings(pairs=()):
    return frame(SETTINGS, 0, 0, b"".join(struct.pack(">HI", k, v) for k, v in pairs))


class Conn:
    def __init__(self, first=None, peer_settings=()):
        self.s = socket.create_connection((HOST, PORT), timeout=3)
        self.enc = hpack.Encoder()
        self.dec = hpack.Decoder()
        self.buf = b""
        self.s.sendall(PREFACE + (first if first is not None else settings(peer_settings)))

    def send(self, data):
        self.s.sendall(data)

    def headers(self, stream, fields, end_stream=True):
        block = self.enc.encode(fields, huffman=False)
        self.send(frame(HEADERS, END_HEADERS | (END_STREAM if end_stream else 0), stream, block))

    def read_frame(self):
        while len(self.buf) < 9:
            chunk = self.s.recv(65536)
            if not chunk:
                return None
            self.buf += chunk
        length = int.from_bytes(self.buf[:3], "big")
        while len(self.buf) < 9 + length:
            chunk = self.s.recv(65536)
            if not chunk:
                return None
            self.buf += chunk
        f = (self.buf[3], self.buf[4], int.from_bytes(self.buf[5:9], "big") & 0x7FFFFFFF,
             self.buf[9:9 + length])
        self.buf = self.buf[9 + length:]
        if f[0] == SETTINGS and not f[1] & ACK:
            self.send(frame(SETTINGS, ACK, 0))
        return f

    def until(self, pred, limit=200):
        """Read frames until pred(frame) is true; None on close or timeout."""
        try:
            for _ in range(limit):
                f = self.read_frame()
                if f is None or pred(f):
                    return f
        except (socket.timeout, ConnectionResetError):
            return None
        return None

    def response(self, stream):
        """(status, header dict, body, header blocks) of a stream, or the
        RST_STREAM / GOAWAY that ended it as ('rst'|'goaway', code)."""
        fields, body, blocks = [], b"", []
        while True:
            f = self.until(lambda f: f[2] in (stream, 0) and f[0] in (HEADERS, CONT, DATA, RST, GOAWAY))
            if f is None:
                return ("closed", None)
            ftype, flags, sid, payload = f
            if ftype == RST:
                return ("rst", struct.unpack(">I", payload)[0])
            if ftype == GOAWAY:
                return ("goaway", struct.unpack(">I", payload[4:8])[0])
            if ftype in (HEADERS, CONT):
                blocks.append(payload)
                fields += self.dec.decode(payload)
            elif ftype == DATA:
                body += payload
            if flags & END_STREAM:
                d = {}
                for k, v in fields:
                    k = k.decode() if isinstance(k, bytes) else k
                    v = v.decode() if isinstance(v, bytes) else v
                    d.setdefault(k, v)
                return (int(d.get(":status", "0")), d, body, blocks, fields)

    def close(self):
        self.s.close()


def req(path="/", method="GET", extra=()):
    return [(":method", method), (":scheme", "http"), (":path", path), (":authority", "x")] + list(extra)


def case_cookie_join():
    """RFC 9113 8.2.3: split cookie fields reach the application joined with "; "."""
    c = Conn()
    c.headers(1, req("/headers", extra=[("cookie", "a=1"), ("cookie", "b=2")]))
    r = c.response(1)
    c.close()
    if r[0] != 200:
        return "response %r" % (r[:2],)
    if b"cookie=a=1; b=2\n" not in r[2]:
        return "application saw %r" % r[2].split(b"\n")[0]
    return None


def case_first_frame_settings():
    """RFC 9113 3.4: the preface must be followed by SETTINGS; anything else is
    a connection error of type PROTOCOL_ERROR."""
    c = Conn(first=frame(PING, 0, 0, b"12345678"))
    f = c.until(lambda f: f[0] == GOAWAY)
    c.close()
    if f is None:
        return "no GOAWAY"
    code = struct.unpack(">I", f[3][4:8])[0]
    return None if code == PROTOCOL_ERROR else "GOAWAY code %d" % code


def case_value_whitespace():
    """RFC 9113 8.2.1: a field value with leading or trailing whitespace makes
    the request malformed (stream error PROTOCOL_ERROR)."""
    c = Conn()
    c.headers(1, req(extra=[("x-a", " lead")]))
    r = c.response(1)
    c.close()
    return None if r[:2] == ("rst", PROTOCOL_ERROR) else "got %r" % (r[:2],)


def case_max_concurrent():
    """RFC 9113 5.1.2: streams beyond SETTINGS_MAX_CONCURRENT_STREAMS (100) are
    refused (REFUSED_STREAM or PROTOCOL_ERROR stream error)."""
    c = Conn()
    for i in range(101):
        c.headers(1 + 2 * i, req(method="POST"), end_stream=False)
    f = c.until(lambda f: f[0] in (RST, GOAWAY))
    c.close()
    if f is None:
        return "stream 101 was accepted"
    if f[0] == GOAWAY:
        return "connection closed (GOAWAY) instead of refusing one stream"
    code = struct.unpack(">I", f[3])[0]
    return None if code in (REFUSED_STREAM, PROTOCOL_ERROR) and f[2] == 201 else \
        "RST_STREAM %d on stream %d" % (code, f[2])


def case_protocol_pseudo():
    """RFC 8441 section 4: :protocol is only valid on CONNECT requests;
    :protocol on a non-CONNECT method is malformed (PROTOCOL_ERROR)."""
    c = Conn()
    c.headers(1, [(":method", "GET"), (":protocol", "websocket"), (":scheme", "http"),
                  (":path", "/"), (":authority", "x")])
    r = c.response(1)
    c.close()
    return None if r[:2] == ("rst", PROTOCOL_ERROR) else "got %r" % (r[:2],)


def case_head_no_content():
    """RFC 9110 9.3.2: a HEAD response carries no content."""
    c = Conn()
    c.headers(1, req(method="HEAD"))
    r = c.response(1)
    c.close()
    if not isinstance(r[0], int) or r[0] != 200:
        return "response %r" % (r[:2],)
    return None if r[2] == b"" else "%d bytes of content" % len(r[2])


def case_204_no_content():
    """RFC 9110 15.3.5: a 204 response carries no content (OPTIONS *)."""
    c = Conn()
    c.headers(1, req(path="*", method="OPTIONS"))
    r = c.response(1)
    c.close()
    if r[0] != 204:
        return "response %r" % (r[:2],)
    return None if r[2] == b"" else "%d bytes of content" % len(r[2])


def case_response_fields():
    """RFC 9113 8.2.1, 8.2.2, 8.3.2: response field names are lowercase, no
    connection-specific field, and :status is the only pseudo-header."""
    c = Conn()
    c.headers(1, req())
    r = c.response(1)
    c.close()
    if not isinstance(r[0], int):
        return "response %r" % (r[:2],)
    bad = []
    for k, _ in r[4]:
        k = k.decode() if isinstance(k, bytes) else k
        if k != k.lower():
            bad.append("uppercase " + k)
        if k in ("connection", "keep-alive", "proxy-connection", "transfer-encoding", "upgrade"):
            bad.append("connection-specific " + k)
        if k.startswith(":") and k != ":status":
            bad.append("pseudo-header " + k)
    return ", ".join(bad) or None


def case_trailers():
    """RFC 9113 8.1: a request with trailers (HEADERS, DATA, HEADERS with
    END_STREAM) is valid."""
    c = Conn()
    c.headers(1, req(method="POST"), end_stream=False)
    c.send(frame(DATA, 0, 1, b"hi"))
    c.send(frame(HEADERS, END_HEADERS | END_STREAM, 1, c.enc.encode([("x-trailer", "1")], huffman=False)))
    r = c.response(1)
    c.close()
    return None if r[0] == 200 and r[2] == b"hi" else "got %r" % (r[:3],)


def case_host_mismatch():
    """RFC 9113 8.3.1: a Host field that differs from :authority makes the
    request malformed (SHOULD; CWIST does)."""
    c = Conn()
    c.headers(1, req(extra=[("host", "y")]))
    r = c.response(1)
    c.close()
    return None if r[:2] == ("rst", PROTOCOL_ERROR) else "got %r" % (r[:2],)


def case_table_size_update():
    """RFC 7541 4.2 and 6.3: after the peer lowers SETTINGS_HEADER_TABLE_SIZE
    below 4096, the next header block starts with a dynamic table size update
    within the new limit."""
    c = Conn(peer_settings=[(0x1, 0)])
    c.dec.max_allowed_table_size = 0
    c.headers(1, req())
    r = c.response(1)
    c.close()
    if not isinstance(r[0], int):
        return "response %r" % (r[:2],)
    first = r[3][0][0] if r[3] and r[3][0] else None
    if first is None or (first & 0xE0) != 0x20:
        return "first response header block does not start with a table size update"
    if first & 0x1F:
        return "table size update above the new limit of 0"
    return None


CASES = [case_cookie_join, case_first_frame_settings, case_value_whitespace, case_max_concurrent,
         case_protocol_pseudo, case_head_no_content, case_204_no_content, case_response_fields,
         case_trailers, case_host_mismatch, case_table_size_update]


def main():
    failures = []
    for case in CASES:
        try:
            problem = case()
        except Exception as e:  # noqa: BLE001 - report any probe failure
            problem = "%s: %s" % (type(e).__name__, e)
        if problem:
            failures.append((case.__doc__.strip().split("\n")[0], problem))
    print("h2probe: %d cases, %d failed" % (len(CASES), len(failures)))
    for doc, problem in failures:
        print("  %s -> %s" % (doc, problem))
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
