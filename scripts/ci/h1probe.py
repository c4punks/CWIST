#!/usr/bin/env python3
"""HTTP/1.1 request-handling probe (RFC 9110, RFC 9112) for the conformance gate.

There is no h2spec for HTTP/1.1, so each case below sends raw bytes and checks
the status against what the RFC allows. Where the RFC lets a server either
reject or tolerate something (obs-fold, a bare LF), both are accepted; a MUST
is checked exactly, including "close the connection after responding".

Usage: h1probe.py HOST PORT   (the conformance server: GET / and POST / echo)
"""

import socket
import sys

HOST, PORT = sys.argv[1], int(sys.argv[2])
H = "Host: x\r\n"


def exchange(raw, timeout=3.0, close_wait=1.5):
    """Send raw bytes; return (list of (status, headers, body), closed).

    After a complete response, wait up to close_wait seconds for the server
    to close: closed tells whether it did.
    """
    s = socket.create_connection((HOST, PORT), timeout=timeout)
    try:
        s.sendall(raw)
    except (BrokenPipeError, ConnectionResetError):
        pass
    data = b""
    closed = False
    try:
        while True:
            if parse(data, complete_only=True) is not None and data:
                s.settimeout(close_wait)
            try:
                chunk = s.recv(65536)
            except ConnectionResetError:
                closed = True
                break
            if not chunk:
                closed = True
                break
            data += chunk
    except socket.timeout:
        pass
    finally:
        s.close()
    return parse(data) or [], closed


def parse(data, complete_only=False):
    responses = []
    while data:
        end = data.find(b"\r\n\r\n")
        if end < 0:
            return None if complete_only else responses
        head = data[:end].decode("latin-1").split("\r\n")
        try:
            status = int(head[0].split(" ")[1])
        except (IndexError, ValueError):
            return None if complete_only else responses
        headers = {}
        for line in head[1:]:
            if ":" in line:
                k, v = line.split(":", 1)
                headers.setdefault(k.strip().lower(), []).append(v.strip())
        rest = data[end + 4:]
        if 100 <= status < 200:
            responses.append((status, headers, b""))
            data = rest
            continue
        length = int(headers.get("content-length", ["0"])[0])
        if len(rest) < length:
            return None if complete_only else responses + [(status, headers, rest)]
        responses.append((status, headers, rest[:length]))
        data = rest[length:]
    return responses


# (name, RFC reference, raw request, allowed final statuses, must_close)
CASES = [
    ("valid request", "9112 3", f"GET / HTTP/1.1\r\n{H}\r\n", {200}, False),
    ("request-line without version", "9112 3", f"GET /\r\n{H}\r\n", {400}, True),
    ("request-line with extra field", "9112 3", f"GET / HTTP/1.1 extra\r\n{H}\r\n", {400}, True),
    ("request-line with bad version token", "9112 3", f"GET / HTTX/1.1\r\n{H}\r\n", {400}, True),
    ("leading empty lines", "9112 2.2", f"\r\n\r\nGET / HTTP/1.1\r\n{H}\r\n", {200}, False),
    ("bare LF line ends", "9112 2.2", "GET / HTTP/1.1\nHost: x\n\n", {200, 400}, False),
    ("missing Host", "9112 3.2", "GET / HTTP/1.1\r\n\r\n", {400}, False),
    ("two Host fields", "9112 3.2", f"GET / HTTP/1.1\r\n{H}{H}\r\n", {400}, False),
    ("invalid Host", "9112 3.2", "GET / HTTP/1.1\r\nHost: a b\r\n\r\n", {400}, False),
    ("HTTP/1.0 without Host", "9112 3.2", "GET / HTTP/1.0\r\n\r\n", {200}, False),
    ("absolute-form target", "9112 3.2.2", f"GET http://x/ HTTP/1.1\r\n{H}\r\n", {200}, False),
    ("space before colon", "9112 5.1", "GET / HTTP/1.1\r\nHost : x\r\n\r\n", {400}, False),
    ("tab before colon", "9112 5.1", "GET / HTTP/1.1\r\nHost\t: x\r\n\r\n", {400}, False),
    ("space in field name", "9110 5.1", f"GET / HTTP/1.1\r\n{H}X Y: z\r\n\r\n", {400}, False),
    ("obs-fold", "9112 5.2", f"GET / HTTP/1.1\r\n{H}X: a\r\n b\r\n\r\n", {200, 400}, False),
    ("bare CR in a value", "9112 2.2", f"GET / HTTP/1.1\r\n{H}X: a\rb\r\n\r\n", {200, 400}, False),
    ("NUL in a value", "9110 5.5", f"GET / HTTP/1.1\r\n{H}X: a\x00b\r\n\r\n", {400}, False),
    ("invalid method", "9110 9.1", f"G@T / HTTP/1.1\r\n{H}\r\n", {400}, False),
    ("unknown method", "9110 9.1", f"FOO / HTTP/1.1\r\n{H}\r\n", {501, 405}, False),
    ("HTTP/1.2", "9110 2.5", f"GET / HTTP/1.2\r\n{H}\r\n", {200}, False),
    # 505 is optional (RFC 9110 15.6.6). The v4 LTS line refuses with 400: its
    # frozen public API has no 505 parse error.
    ("HTTP/2.0 request-line", "9110 15.6.6", f"GET / HTTP/2.0\r\n{H}\r\n", {505, 400}, False),
    ("no HTTP version", "9112 3", "GET /\r\n\r\n", {400}, False),
    # No limit is mandated; a server must still bound what it buffers.
    ("field section of 1 MiB", "6585 5", f"GET / HTTP/1.1\r\n{H}X: {'a' * (1 << 20)}\r\n\r\n",
     {431, 400}, True),
    ("target of 1 MiB", "9110 15.5.15", f"GET /{'a' * (1 << 20)} HTTP/1.1\r\n{H}\r\n",
     {414, 431, 400}, True),
    ("Content-Length body", "9112 6.2", f"POST / HTTP/1.1\r\n{H}Content-Length: 5\r\n\r\nhello",
     {200}, False),
    ("invalid Content-Length", "9112 6.3", f"POST / HTTP/1.1\r\n{H}Content-Length: abc\r\n\r\n",
     {400}, True),
    ("signed Content-Length", "9112 6.3", f"POST / HTTP/1.1\r\n{H}Content-Length: +5\r\n\r\nhello",
     {400}, True),
    ("conflicting Content-Length", "9112 6.3",
     f"POST / HTTP/1.1\r\n{H}Content-Length: 5\r\nContent-Length: 6\r\n\r\nhello!", {400}, True),
    ("Content-Length and chunked", "9112 6.1",
     f"POST / HTTP/1.1\r\n{H}Content-Length: 5\r\nTransfer-Encoding: chunked\r\n\r\n"
     "5\r\nhello\r\n0\r\n\r\n", {200, 400}, True),
    ("chunked body", "9112 7.1",
     f"POST / HTTP/1.1\r\n{H}Transfer-Encoding: chunked\r\n\r\n5\r\nhello\r\n0\r\n\r\n",
     {200}, False),
    ("chunked with extension and trailer", "9112 7.1",
     f"POST / HTTP/1.1\r\n{H}Transfer-Encoding: chunked\r\n\r\n5;a=b\r\nhello\r\n0\r\n"
     "X-T: 1\r\n\r\n", {200}, False),
    ("chunked not final", "9112 6.3", f"POST / HTTP/1.1\r\n{H}Transfer-Encoding: chunked, gzip\r\n\r\n",
     {400}, True),
    ("unknown transfer coding", "9112 6.1", f"POST / HTTP/1.1\r\n{H}Transfer-Encoding: foo, chunked\r\n\r\n"
     "0\r\n\r\n", {501, 400}, True),
    ("chunked twice", "9112 7", f"POST / HTTP/1.1\r\n{H}Transfer-Encoding: chunked, chunked\r\n\r\n"
     "0\r\n\r\n", {400, 501}, True),
    ("invalid chunk size", "9112 7.1", f"POST / HTTP/1.1\r\n{H}Transfer-Encoding: chunked\r\n\r\nzz\r\n",
     {400}, True),
    ("overflowing chunk size", "9112 7.1",
     f"POST / HTTP/1.1\r\n{H}Transfer-Encoding: chunked\r\n\r\nFFFFFFFFFFFFFFFFFF\r\n", {400, 413}, True),
    ("chunk without CRLF after data", "9112 7.1",
     f"POST / HTTP/1.1\r\n{H}Transfer-Encoding: chunked\r\n\r\n5\r\nhelloXX0\r\n\r\n", {400}, True),
    ("unsupported expectation", "9110 10.1.1", f"GET / HTTP/1.1\r\n{H}Expect: foo\r\n\r\n",
     {417}, False),
    ("OPTIONS *", "9110 9.3.7", f"OPTIONS * HTTP/1.1\r\n{H}\r\n", {200, 204}, False),
    ("whitespace before the first field", "9112 2.2",
     f"GET / HTTP/1.1\r\n {H}\r\n", {400, 200}, False),
    ("Transfer-Encoding in HTTP/1.0", "9112 6.1",
     "POST / HTTP/1.0\r\nTransfer-Encoding: chunked\r\nContent-Length: 5\r\n\r\nhello", {400}, True),
    ("asterisk-form on GET", "9112 3.2.4", f"GET * HTTP/1.1\r\n{H}\r\n", {400}, False),
]


def check(name, ref, raw, allowed, must_close):
    responses, closed = exchange(raw.encode("latin-1"))
    finals = [r for r in responses if r[0] >= 200]
    if not finals:
        return "no response"
    status = finals[0][0]
    if status not in allowed:
        return "status %d, expected %s" % (status, "/".join(map(str, sorted(allowed))))
    if must_close and not closed:
        return "status %d but the connection stayed open" % status
    if len(finals) > 1:
        return "%d responses to one request" % len(finals)
    return None


def header_value(resp, name):
    v = resp[1].get(name.lower())
    return v[0] if v else None


def special_cases():
    """Cases that need more than one exchange or a look at the headers."""
    failures = []
    # 405 for a method the route does not have, with Allow (9110 15.5.6 MUST).
    r, _ = exchange(f"DELETE /headers HTTP/1.1\r\n{H}\r\n".encode())
    if not r or r[0][0] != 405:
        failures.append(("405 for an unsupported method", "9110 15.5.6",
                         "status %s" % (r[0][0] if r else "none")))
    elif not header_value(r[0], "allow") or "GET" not in header_value(r[0], "allow"):
        failures.append(("405 for an unsupported method", "9110 15.5.6",
                         "Allow is %r" % header_value(r[0], "allow")))
    # No Content-Length in a 204 (9110 8.6 MUST NOT).
    r, _ = exchange(f"OPTIONS * HTTP/1.1\r\n{H}\r\n".encode())
    if r and r[0][0] == 204 and header_value(r[0], "content-length") is not None:
        failures.append(("204 without Content-Length", "9110 8.6", "Content-Length sent"))
    # HTTP/1.0 without keep-alive: the server closes (9112 9.3).
    r, closed = exchange(b"GET / HTTP/1.0\r\n\r\n")
    if not r or not closed:
        failures.append(("HTTP/1.0 closes by default", "9112 9.3", "connection stayed open"))
    # HTTP/1.0 response framing: no chunked (9112 6.1 MUST NOT).
    if r and "chunked" in (header_value(r[0], "transfer-encoding") or ""):
        failures.append(("no chunked to HTTP/1.0", "9112 6.1", "chunked response"))
    # absolute-form: the target's authority wins over Host (9112 3.2.2 MUST).
    r, _ = exchange(b"GET http://a.example/headers HTTP/1.1\r\nHost: b.example\r\n\r\n")
    if not r or r[0][0] != 200 or b"host=a.example\n" not in r[0][2]:
        failures.append(("absolute-form overrides Host", "9112 3.2.2",
                         "application saw %r" % (r[0][2].split(b"\n")[1] if r and r[0][2].count(b"\n") > 1 else r)))
    # obs-fold: reject, or replace with SP before use (9112 5.2 MUST).
    r, _ = exchange(f"GET /headers HTTP/1.1\r\n{H}Cookie: a=1\r\n b=2\r\n\r\n".encode())
    if r and r[0][0] == 200:
        line = [l for l in r[0][2].split(b"\n") if l.startswith(b"cookie=")]
        if not line or b"\r" in line[0] or b"\n " in r[0][2] or line[0] not in (b"cookie=a=1 b=2", b"cookie=a=1  b=2"):
            failures.append(("obs-fold", "9112 5.2", "application saw %r" % (line[0] if line else None)))
    elif not r or r[0][0] != 400:
        failures.append(("obs-fold", "9112 5.2", "status %s" % (r[0][0] if r else "none")))
    # Expect: 100-continue: 100 before the body, then the final response.
    s = socket.create_connection((HOST, PORT), timeout=3)
    s.sendall(f"POST / HTTP/1.1\r\n{H}Content-Length: 5\r\nExpect: 100-continue\r\n\r\n".encode())
    interim = s.recv(4096)
    if not interim.startswith(b"HTTP/1.1 100"):
        failures.append(("Expect: 100-continue", "9110 10.1.1", "no 100 before the body"))
    else:
        s.sendall(b"hello")
        data = b""
        while b"hello" not in data:
            chunk = s.recv(4096)
            if not chunk:
                break
            data += chunk
        if not data.startswith(b"HTTP/1.1 200"):
            failures.append(("Expect: 100-continue", "9110 10.1.1", "no 200 after the body"))
    s.close()
    # HEAD: same header fields as GET and no content.
    get, _ = exchange(f"GET / HTTP/1.1\r\n{H}\r\n".encode())
    head, _ = exchange(f"HEAD / HTTP/1.1\r\n{H}\r\n".encode())
    if not get or not head or head[0][0] != get[0][0]:
        failures.append(("HEAD", "9110 9.3.2", "status differs from GET"))
    elif head[0][1].get("content-length") != get[0][1].get("content-length") or head[0][2]:
        failures.append(("HEAD", "9110 9.3.2", "Content-Length differs from GET or content sent"))
    # Pipelined requests get their responses in order.
    raw = f"POST / HTTP/1.1\r\n{H}Content-Length: 1\r\n\r\naPOST / HTTP/1.1\r\n{H}Content-Length: 1\r\n\r\nb"
    responses, _ = exchange(raw.encode())
    if [r[2] for r in responses] != [b"a", b"b"]:
        failures.append(("pipelining", "9112 9.3.2", "responses missing or out of order"))
    # Connection: close ends the connection after the response.
    responses, closed = exchange(f"GET / HTTP/1.1\r\n{H}Connection: close\r\n\r\n".encode())
    if not responses or not closed:
        failures.append(("Connection: close", "9112 9.6", "connection stayed open"))
    # Every response carries Date (the server has a clock).
    if get and "date" not in get[0][1]:
        failures.append(("Date", "9110 6.6.1", "no Date header field"))
    return failures


def main():
    failures = []
    for name, ref, raw, allowed, must_close in CASES:
        problem = check(name, ref, raw, allowed, must_close)
        if problem:
            failures.append((name, ref, problem))
    failures += special_cases()
    total = len(CASES) + 11
    print("h1probe: %d cases, %d failed" % (total, len(failures)))
    for name, ref, problem in failures:
        print("  RFC %s, %s: %s" % (ref, name, problem))
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
