# Othello & Reversi Web Example

A web-based Othello and Reversi game implementation powered by the CWIST C web framework.

## Features
- Built with the high-performance **CWIST** C web framework.
- Supports single-player (vs AI bot) and multi-player room-based matchmaking.
- Real-time game state synchronization using SQLite and JSON APIs.
- Optional HTTPS support via OpenSSL/BoringSSL.

## Building and Running

### Prerequisites
Make sure `libcwist.a` is built at the project root:
```bash
make
```

### Build Othello Web Server
```bash
cd example/othello-web
make
```

### Run
WARNING: The bundled `server.crt` and `server.key` files are public,
self-signed test fixtures shared by the repository test suite. Do NOT use them
in production.

Generate fresh local self-signed certificates (optional):
```bash
rm -f server.crt server.key
./keygen.sh
```

Or specify your own certificate and key via environment variables:
```bash
OTHELLO_TLS_CERT=/path/to/cert.pem OTHELLO_TLS_KEY=/path/to/key.pem ./server
```

Run server (default port: `31744`):
```bash
./server
```
Or run without HTTPS:
```bash
./server --no-certs
```

Access the game in your browser at `https://localhost:31744` (or `http://localhost:31744` if run with `--no-certs`).
