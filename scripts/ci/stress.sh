#!/usr/bin/env bash
# Stress gate (#1363): run the timing-sensitive tests repeatedly while every
# CPU but one is kept busy, and fail on the first failure. Races such as the
# test_websocket_async wait race, the UDP proxy eviction race and the HTTPS
# pool stall only showed under load; a single green run of `make test` does
# not exclude them.
#
# Usage: scripts/ci/stress.sh [RUNS]   (default 20 runs per test)
#        STRESS_TESTS="test_a test_b" overrides the list.
set -euo pipefail

cd "$(dirname "$0")/../.."
RUNS="${1:-${STRESS_RUNS:-20}}"
TESTS="${STRESS_TESTS:-test_websocket_async test_websocket_app_modes test_proxy_transport \
test_proxy test_http2 test_grpc_client_headers test_bdr_privacy test_idle_reap \
test_https_stalled_peer test_worker_master_death test_http3 test_reactor_drain_chunk}"
# Each token is passed to make and used in log paths: accept only test names.
for t in $TESTS; do
    if [[ ! "$t" =~ ^test_[A-Za-z0-9_]+$ ]]; then
        echo "stress: invalid test name '$t' in STRESS_TESTS (expected test_[A-Za-z0-9_]+)" >&2
        exit 2
    fi
done

LOGDIR="$(mktemp -d)"
BURNERS=()

cleanup() {
    for pid in "${BURNERS[@]}"; do kill "$pid" 2>/dev/null || true; done
    rm -rf "$LOGDIR"
}
trap cleanup EXIT

# Build each test once (make also runs it once, unloaded).
for t in $TESTS; do
    make -- "$t" >"$LOGDIR/build-$t.log" 2>&1 || {
        echo "build or first run of $t failed:"
        tail -20 "$LOGDIR/build-$t.log"
        exit 1
    }
done

cpus="$(nproc)"
burn=$((cpus > 1 ? cpus - 1 : 1))
for _ in $(seq 1 "$burn"); do
    (while :; do :; done) &
    BURNERS+=("$!")
done
echo "stress: $RUNS runs per test with $burn of $cpus CPUs busy"

status=0
for t in $TESTS; do
    fails=0
    for i in $(seq 1 "$RUNS"); do
        if ! timeout 300 "./$t" >"$LOGDIR/$t.$i.log" 2>&1; then
            fails=$((fails + 1))
            if [ "$fails" -eq 1 ]; then
                echo "  $t run $i failed:"
                # The failure lines first: a long passing log would push
                # them out of the tail.
                grep -E 'FAIL|Assert|failed|error' "$LOGDIR/$t.$i.log" | head -10 | sed 's/^/    /'
                echo "    --- last lines:"
                tail -8 "$LOGDIR/$t.$i.log" | sed 's/^/    /'
            fi
        fi
    done
    echo "$t: $((RUNS - fails))/$RUNS passed"
    # Notes a test prints about timing it tolerated (e.g. test_bdr_privacy).
    notes=$(cat "$LOGDIR/$t".*.log 2>/dev/null | grep -c '^note' || true)
    if [ "$notes" -gt 0 ]; then
        echo "  $notes note(s), first:"
        cat "$LOGDIR/$t".*.log | grep -m1 '^note' | sed 's/^/    /'
    fi
    [ "$fails" -eq 0 ] || status=1
done
exit $status
