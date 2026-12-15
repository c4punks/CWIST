# Tutorial 22: Throughput Rate Limiting Middleware

Protect sensitive API endpoints from Denial-of-Service (DoS) flooding using rate-limiting middleware.

## Key Concepts
- Attaching a per-IP sliding-window rate limiter with `cwist_mw_rate_limit_ip(requests_per_minute)`.
- The middleware responds with `429 Too Many Requests` when the limit is exceeded and short-circuits the handler chain.

## Build and Run

```bash
mkdir build && cd build
cmake ..
make
./tut22
```

## Worker processes

The limiter keeps its buckets in the memory of one process. With
`CWIST_WORKERS` unset, `cwist_app_listen()` forks one worker per online CPU,
each with its own buckets, so a client can get up to the configured rate from
every worker. To see `429` at exactly the configured rate, run a single worker:

```bash
CWIST_WORKERS=1 ./tut22
```

For one limit shared across independent server processes, see the Redis-backed
limiter in
[docs/api/middleware.md](../../docs/api/middleware.md).
