# Tutorial 22: Throughput Rate Limiting Middleware

Protect sensitive API endpoints from Denial-of-Service (DoS) flooding using rate-limiting middleware.

## Key Concepts
- Attaching a per-IP token-bucket rate limiter with `cwist_mw_rate_limit_ip(requests_per_minute)`.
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
`CWIST_WORKERS` unset, `cwist_app_listen()` starts one worker process per CPU
(`CWIST_PROFILE=lowmem` sets two workers instead; see
[docs/runtime-config.md](../../docs/runtime-config.md) for how CPUs are
counted), each with its own buckets, so a client can get the configured
allowance from every worker.
To serve all requests from a single set of buckets, run one worker:

```bash
CWIST_WORKERS=1 ./tut22
```

Each bucket starts with `requests_per_minute` tokens and refills continuously
at that rate, so the number of requests allowed in a given minute depends on
their timing: a burst of 60 is allowed, and one more request about a second
later is allowed too.

For one limit shared across independent server processes, see the Redis-backed
limiter in
[docs/api/middleware.md](../../docs/api/middleware.md).
