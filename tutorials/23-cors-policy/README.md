# Tutorial 23: CORS Cross-Origin Policy

Configure Cross-Origin Resource Sharing (CORS) headers to allow frontend Single Page Applications (SPAs) to consume APIs safely.

## Key Concepts
- Cross-origin access is disabled by default.
- Allow an exact frontend origin with `cwist_mw_cors_allow_origin()`.
- Wildcard access requires the explicit `cwist_mw_cors_allow_origin("*")` opt-in.

## Build and Run

```bash
mkdir build && cd build
cmake ..
make
./tut23
```
