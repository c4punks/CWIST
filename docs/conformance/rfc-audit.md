# RFC conformance audit

Clause-by-clause review behind the v4.4 release gate (#1363, #1373). Each row
is a requirement (MUST unless marked SHOULD or MAY), how CWIST meets it, and
how it is checked. The automated suites run on every push in
`scripts/ci/conformance.sh`; "code" marks requirements checked by reading the
implementation.

Status: **ok** = conforms; **fixed** = conformed only after the named change;
**n/a** = feature not offered.

Audited 2026-12-01 on dev for v4.4, and re-checked on the v4 LTS line for
patch 2026-12-02. Rows marked **LTS** describe where this line differs: its
public API is frozen at v4.0, so it keeps 400 where v4.4 added a parse error,
and HTTPS runs on the classic pool only. Re-audit a row whenever its code
changes.

## HTTP semantics and HTTP/1.1 (RFC 9110, 9111, 9112)

| Clause | Requirement | Status | Checked by |
|---|---|---|---|
| 9112 2.2 | Ignore empty lines before the request-line | ok (#1352) | h1probe |
| 9112 2.2 | Whitespace between start-line and first field: reject or ignore | ok (400) | h1probe |
| 9112 2.2 | Bare CR in a field value: reject or replace | ok | h1probe |
| 9112 3 | Request-line syntax; invalid version → 400 | ok | h1probe |
| 9112 3 | Invalid request-target (raw non-ASCII, backslash, malformed percent-escape) gets 400 (SHOULD) | ok | test_http, cwist-conformance h1-60, h1-75 |
| 9110 2.5, 15.6.6 | HTTP/1.x processed as 1.1; other majors refused (505 is optional) | ok; **LTS** answers 400, having no 505 parse error in its API | h1probe |
| 9112 3 | Method longer than any implemented gets 501 (SHOULD) | open on **LTS**: its API has no parse error for it, so the request is answered 431 at the header limit (expected failure h1-61) | cwist-conformance |
| 9112 3.2 | Exactly one valid Host in HTTP/1.1 | ok | h1probe |
| 9112 3.2.2 | absolute-form target overrides Host | ok | h1probe |
| 9112 3.2.4 | asterisk-form only with OPTIONS | ok | h1probe |
| 9112 5.1 | No whitespace between field name and colon | ok | h1probe |
| 9112 5.2 | obs-fold: reject or replace with SP | ok (400) | h1probe |
| 9110 5.5 | NUL in a field value is rejected | ok | h1probe |
| 9112 6.1 | Transfer-Encoding in an HTTP/1.0 request: framing is faulty, close | ok | h1probe |
| 9112 6.1 | Never send chunked to an HTTP/1.0 client | ok | h1probe, code (`http.c` serializer) |
| 9112 6.1, 6.3 | Content-Length with Transfer-Encoding; chunked not final; unknown coding | ok (400/501, close) | h1probe |
| 9112 6.3 | Invalid or conflicting Content-Length → 400 and close | ok | h1probe |
| 9112 7.1 | Chunk size, extensions, trailers, CRLF after data | ok | h1probe |
| 9112 9.3 | HTTP/1.0 closes unless keep-alive; pipelined responses in order | ok | h1probe |
| 9112 9.6 | Connection: close ends the connection after the response | ok | h1probe |
| 9110 5.3, 8.3 | Content-Type is a singleton: two different values get 400 | ok | test_http, cwist-conformance h1-70 |
| 9110 8.3 | Content SHOULD carry Content-Type; untyped route content gets application/octet-stream | ok | test_dispatch_memory, cwist-conformance h1-79 |
| 9110 6.6.1 | Date on every response from a server with a clock | ok | h1probe, REDbot |
| 9110 8.6 | No Content-Length in 1xx and 204 | ok | h1probe, code |
| 9110 9.3.2 | HEAD: same fields as GET, no content | ok | h1probe, REDbot |
| 9110 9.3.7 | OPTIONS * | ok (#1356) | h1probe |
| 9110 10.1.1 | Expect: 100-continue (1.1 only); other expectations → 417 | ok (#1349) | h1probe |
| 9110 7.8 | Upgrade with Expect: 100-continue: 100 before 101 | ok | test_http, cwist-conformance h1-59 |
| 9110 13.1, 13.2.2 | Preconditions in order; If-Match/If-Unmodified-Since → 412; If-None-Match beats If-Modified-Since; weak compare for If-None-Match; invalid dates ignored | ok (#1350) | code, REDbot, manual |
| 9110 13.1.5 | If-Range uses strong comparison | ok | manual |
| 9110 14.2 | Unknown range unit ignored; unsatisfiable → 416 with `Content-Range: bytes */len` | ok | manual, REDbot |
| 9110 15.3.5, 15.4.5 | No content in 204/304; 304 repeats ETag, Cache-Control, Date | ok | code, manual |
| 9110 15.5.6 | 405 carries Allow (dynamic routes, static paths, WebSocket routes) | ok (#1355) | h1probe |
| 9110 15.5.22, 7.8 | 426 carries Upgrade and the "upgrade" connection option | **fixed** (this audit) | test_websocket |
| 9111 3.5 | Responses to authenticated requests not stored by shared caches unless allowed | **fixed** (default static Cache-Control lost `public`, #1366) | REDbot, test_static_and_range |
| 9111 | Validators, freshness on static files and assets | ok | REDbot |

## HTTP/2 (RFC 9113) and HPACK (RFC 7541)

| Clause | Requirement | Status | Checked by |
|---|---|---|---|
| 9113 3.4 | Invalid preface → PROTOCOL_ERROR | ok (#1366 on main); **LTS fixed**: h2c closed without GOAWAY | h2spec |
| 9113 3.4 | Preface followed by SETTINGS; anything else → PROTOCOL_ERROR | **fixed** (this audit) | h2probe |
| 9113 4.2 | Frames above SETTINGS_MAX_FRAME_SIZE → FRAME_SIZE_ERROR | ok | h2spec |
| 9113 4.3, 6.10 | Header block contiguity; CONTINUATION rules | ok | h2spec |
| 9113 5.1 | Stream states, idle/closed stream frames | ok | h2spec |
| 9113 5.1.2 | Streams beyond MAX_CONCURRENT_STREAMS refused | ok | h2probe |
| 9113 5.3.1 | Self-dependency → PROTOCOL_ERROR | ok | h2spec |
| 9113 6.5 | SETTINGS syntax, values, ACK | ok | h2spec, code |
| 9113 6.9.1 | Flow-control windows, zero increment, overflow | ok | h2spec, code |
| 9113 6.9.2 | SETTINGS_INITIAL_WINDOW_SIZE overflow → FLOW_CONTROL_ERROR | **fixed** (#1372) | test_http2 |
| 9113 8.1 | Trailers; second HEADERS without END_STREAM malformed | ok | h2probe, h2spec |
| 9113 8.1.1 | Content-Length must match DATA | ok | h2spec |
| 9113 8.2.1 | Lowercase names; no leading/trailing whitespace or CR/LF/NUL in values | ok | h2spec, h2probe |
| 9113 8.2.2 | Connection-specific fields malformed; TE only "trailers"; never sent in responses | ok | h2spec, h2probe |
| 9113 8.2.3 | Split Cookie fields joined with "; " for the application | **fixed** (this audit) | h2probe |
| 9113 8.3.1 | Request pseudo-headers; Host vs :authority (SHOULD) | ok | h2spec, h2probe |
| 9113 8.1.1, 8.3.1 | :path with raw non-ASCII or a backslash is malformed (same octet rule as HTTP/1) | ok | test_http, cwist-conformance h2-08 |
| 9113 8.3.2 | :status the only response pseudo-header | ok | h2probe |
| 9113 8.4 | Client PUSH_PROMISE → PROTOCOL_ERROR; push disabled | ok | h2spec |
| 9113 9.2 | TLS 1.2+, AEAD-only ciphers with h2, no compression or renegotiation | ok | manual (openssl s_client) |
| RFC 8441 3 | :protocol without SETTINGS_ENABLE_CONNECT_PROTOCOL malformed | ok (extended CONNECT not offered) | h2probe |
| 7541 2-6 | Decoder: indices, integers, Huffman padding/EOS, table size updates | ok | h2spec (hpack) |
| 7541 4.2, 6.3 | Encoder sends a table size update after the peer lowers SETTINGS_HEADER_TABLE_SIZE | **fixed** (this audit) | h2probe |

## HTTP/3 (RFC 9114), QPACK (RFC 9204), QUIC (RFC 9000, 9001, 9368)

The QUIC transport and QPACK are lsquic's (c4punks fork). The clauses below
were checked with h3spec 0.1.15 (86 cases, none pending) and by reading the
CWIST layer in `src/net/http/http3.c`.

| Clause | Requirement | Status | Checked by |
|---|---|---|---|
| 9114 4.1.2 | Malformed request → stream error H3_MESSAGE_ERROR | **fixed** (#1366) | h3spec, test_http3 |
| 9114 4.1.2 | Content-Length must match the body | ok | code, test_http3 |
| 9114 4.2 | Lowercase names; connection-specific fields malformed and never sent | ok | h3spec, code |
| 9114 4.2.1 | Split Cookie fields joined with "; " | **fixed** (this audit) | code (same helper as HTTP/2) |
| 9114 4.3 | Pseudo-header rules | ok | h3spec |
| 9114 4.1.2, 4.3.1 | :path with raw non-ASCII or a backslash is malformed (same octet rule as HTTP/1) | ok | test_http, cwist-conformance h3-44 |
| 9114 5.2 | GOAWAY id may not increase | **fixed** (#1366, lsquic) | h3spec |
| 9114 6.2 | Unidirectional stream types and limits | ok | h3spec |
| 9114 7.1, 7.2.4 | Frame and SETTINGS syntax, duplicates | **fixed** (#1366, lsquic) | h3spec |
| 9204 4 | Encoder/decoder streams, capacity limits | ok | h3spec |
| 9000 7.5 | CRYPTO buffer limit | **fixed** (#1366, lsquic) | h3spec |
| 9000 12.4 | Frame encoding errors and frame/packet-type rules | **fixed** (#1366, lsquic) | h3spec |
| 9000 8.1 | Address validation (Retry) without losing 0-RTT | **fixed** (#1369, lsquic) | h3spec |
| 9001 4.4, 6 | No client TLS messages after Finished (KeyUpdate) | **fixed** (#1366, lsquic) | h3spec |
| 9368 | Compatible version negotiation (client) | **fixed** (#1360, lsquic) | test_proxy (HTTP/3) |
| 9114 4.1 | Trailer section taken and checked; pseudo-header or connection-specific field in trailers is H3_MESSAGE_ERROR; DATA after trailers H3_FRAME_UNEXPECTED | **fixed** (#1605) | cwist-conformance h3-22, h3-23, h3-26; test_http3_request_stream |
| 9114 4.1 | Stream that ends before its header section aborted with H3_REQUEST_INCOMPLETE (SHOULD) | **fixed** (#1605) | cwist-conformance h3-25; test_http3_request_stream |
| 9114 4.4, RFC 9220 3 | CONNECT and extended CONNECT nothing handles answered 501 on the header section, without waiting for FIN | **fixed** (#1606) | cwist-conformance h3-18, h3-19; test_http3_request_stream |
| RFC 9297 2 | HTTP Datagram for an open request stream without datagram semantics aborts it with H3_DATAGRAM_ERROR | open: needs the HTTP Datagram callbacks that lsquic 4.13.0 does not have (expected failure h3wt-07) | cwist-conformance |
| 9114 7.1 | Truncated last frame on a stream is H3_FRAME_ERROR | open: lsquic does not check a DATA frame cut short by FIN (expected failure h3-38) | cwist-conformance |
| 9114 7.2.4.1 | SETTINGS carries a reserved setting identifier (SHOULD) | open: lsquic's SETTINGS writer (expected failure h3-31) | cwist-conformance |
| 9114 4.2.2 | Response header section within the peer's SETTINGS_MAX_FIELD_SECTION_SIZE (SHOULD NOT exceed) | open: lsquic ignores the peer's value and does not pass it on (expected failure h3-41) | cwist-conformance |
| RFC 9297 2.1 | Datagram for a stream not opened yet dropped or buffered; beyond the stream limit H3_ID_ERROR (SHOULD) | the unopened stream case passes (h3wt-03); open: beyond the stream limit the connection closes with H3_DATAGRAM_ERROR (expected failure h3wt-04) | cwist-conformance |

## WebSocket (RFC 6455)

| Clause | Requirement | Status | Checked by |
|---|---|---|---|
| 4.2.1 | Handshake: GET, HTTP/1.1+, Host, Upgrade, Connection, 16-byte key, version 13 | ok; **LTS fixed**: Upgrade is read as a list ("h2c, websocket") | test_websocket, manual |
| 4.2.2, 4.4 | Unsupported version → 426 with Sec-WebSocket-Version; no unrequested subprotocol or extension | ok; **LTS fixed**: it answered 400 without the version | test_websocket, test_static_and_range |
| 4.1 | Frames before the 101 rejected | ok (#1366) | test_websocket_app_modes |
| 5, 6, 7 | Framing, masking, fragmentation, control frames, close codes | ok | Autobahn (six routes, TCP and TLS; **LTS** five, no async route over TLS) |
| 8.1 | Invalid UTF-8 fails the connection at once | **fixed** (#1366) | Autobahn, unit tests |
| 9 / RFC 7692 | permessage-deflate negotiated on request; both directions, fragmented messages, `no_context_takeover`, window-bits parameters, 64 MiB decompressed cap | ok (#1500) | Autobahn 12.*/13.* (blocking + reactor) |
| RFC 8441 / 9220 | WebSocket over HTTP/2 / HTTP/3 | n/a (not advertised) | h2probe |
