# CWIST WebTransport Example

This example includes a minimal WebTransport server built on CWIST, a small
browser client, and a native C client available on the `dev` branch.

## Build

The HTTP/3 transport builds on Linux, macOS, and BSD systems. Linux uses its
`epoll` path; macOS/BSD use portable polling, and unavailable optional ECN
socket extensions are disabled automatically.

```sh
make example/webtransport/server/webtransport-server
```

## Run

```sh
./example/webtransport/server/webtransport-server 9443
```

The server listens on `https://localhost:9443/wt` by default.

## Client

Open `example/webtransport/client/index.html` in a browser with WebTransport
support and connect to the server URL above.

The example uses the public self-signed test fixture at
`example/othello-web/server.crt` and `example/othello-web/server.key`. Do NOT
use it in production. Because it is self-signed, the browser must trust it or
you need to use a local development certificate flow.

## Native C client (dev)

The development branch pins [LSQUIC PR #629](https://github.com/litespeedtech/lsquic/pull/629).
Build and run the native client against the server above (TLS certificate
verification is enabled by default):

```sh
make -C example/webtransport/native-client
./example/webtransport/native-client/webtransport-native-client --ca example/othello-web/server.crt localhost /wt
```

To explicitly opt out of certificate verification for local self-signed testing,
pass `--insecure`:

```sh
./example/webtransport/native-client/webtransport-native-client --insecure localhost /wt
```

The client performs Extended CONNECT, upgrades it through LSQUIC's
WebTransport session API, sends a datagram, and pumps QUIC I/O until closed.
