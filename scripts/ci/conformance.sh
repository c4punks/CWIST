#!/usr/bin/env bash
# Protocol conformance gate (#1363). Every case must pass on the first run:
# there is no retry, no baseline of known failures, and a skipped or pending
# case fails the gate too.
#
#   h1  h1probe.py on request handling, and      (RFC 9110, 9111, 9112)
#       REDbot on dynamic and static responses
#   h2  h2spec in strict mode against h2c and    (RFC 9113, RFC 7541)
#       h2 over TLS
#   ws  Autobahn TestSuite against the blocking  (RFC 6455)
#       and the async echo route in C1M mode,
#       and the blocking route in classic mode,
#       each over plain TCP and over TLS (wss)
#   h3  h3spec against HTTP/3                    (RFC 9000, 9001, 9114, 9204)
#   ported  cwist-conformance (tests/conformance, Go): cases ported from
#       external suites CI cannot run as they are (Http11Probe, cispa
#       http-conformance, websockets/ws, Envoy, Kestrel,
#       HTTP3ConformanceTests, aioquic, wpt), over h1, ws, h2c, h3 and
#       h3 with a WebTransport handler (h3wt).
#       Not in the default set: it needs Go (make cwist-conformance).
#
# Usage: scripts/ci/conformance.sh [h1|h2|ws|h3|ported ...]   (default: h1 h2 ws h3)
#
# Tools: REDBOT (default redbot), H2SPEC (default h2spec), H3SPEC (default
# h3spec) and AUTOBAHN_IMAGE (default crossbario/autobahn-testsuite, run with
# docker).
set -euo pipefail

cd "$(dirname "$0")/../.."
REDBOT="${REDBOT:-redbot}"
# Python with the hpack package (h2probe.py).
PYTHON="${PYTHON:-python3}"
H2SPEC="${H2SPEC:-h2spec}"
H3SPEC="${H3SPEC:-h3spec}"
AUTOBAHN_IMAGE="${AUTOBAHN_IMAGE:-crossbario/autobahn-testsuite}"
PORT_BASE="${CONFORMANCE_PORT_BASE:-19100}"
WORKDIR="$(mktemp -d)"
SERVERS=()
SAMPLER_PID=""

cleanup() {
    if [ -n "$SAMPLER_PID" ]; then
        kill "$SAMPLER_PID" 2>/dev/null || true
        wait "$SAMPLER_PID" 2>/dev/null || true
        SAMPLER_PID=""
    fi
    for pid in "${SERVERS[@]}"; do
        # The server forks workers: stop its whole process group.
        kill -TERM -- "-$pid" 2>/dev/null || kill -TERM "$pid" 2>/dev/null || true
    done
    sleep 1
    for pid in "${SERVERS[@]}"; do
        kill -KILL -- "-$pid" 2>/dev/null || kill -KILL "$pid" 2>/dev/null || true
        wait "$pid" 2>/dev/null || true
    done
    rm -rf "$WORKDIR"
}
trap cleanup EXIT

# start_server PORT [ENV=VALUE ...]: run conformance-server in its own
# process group and wait until it accepts TCP connections.
start_server() {
    local port="$1"
    shift
    if command -v setsid >/dev/null 2>&1; then
        setsid env "$@" ./conformance-server "$port" >"$WORKDIR/server-$port.log" 2>&1 &
    else
        env "$@" ./conformance-server "$port" >"$WORKDIR/server-$port.log" 2>&1 &
    fi
    SERVERS+=("$!")
    for _ in $(seq 1 100); do
        if curl -s --max-time 1 -o /dev/null "http://127.0.0.1:$port/"; then return 0; fi
        sleep 0.1
    done
    echo "conformance-server did not start on port $port" >&2
    cat "$WORKDIR/server-$port.log" >&2
    return 1
}

run_h1() {
    local port=$((PORT_BASE + 8)) status=0
    local dir="$WORKDIR/static"
    mkdir -p "$dir"
    printf 'hello static\n' >"$dir/a.txt"
    printf '<!doctype html><title>x</title><p>hi</p>\n' >"$dir/index.html"
    head -c 200000 /dev/urandom >"$dir/big.bin"
    start_server "$port" CONFORMANCE_STATIC_DIR="$dir"
    python3 -I scripts/ci/h1probe.py 127.0.0.1 "$port" || status=1
    # REDbot: no BAD or WARN note on the framework's responses. "/" is a
    # handler that sets no caching policy, so a heuristic-freshness WARN
    # there is the application's choice, not a framework defect.
    for path in / /static/a.txt /static/index.html /static/big.bin /static/missing.txt; do
        "$REDBOT" -o har "http://127.0.0.1:$port$path" >"$WORKDIR/redbot.har" 2>/dev/null || true
        python3 -I scripts/ci/redbot_check.py "$WORKDIR/redbot.har" "$path" || status=1
    done
    return $status
}

# h2spec_run NAME PORT [h2spec options]: run h2spec in strict mode and
# require every case to pass.
h2spec_run() {
    local name="$1" port="$2" out="$WORKDIR/h2spec-$1.txt"
    shift 2
    "$H2SPEC" -h 127.0.0.1 -p "$port" -o 5 -S "$@" >"$out" 2>&1 || true
    local summary
    summary="$(grep -aoE '[0-9]+ tests, [0-9]+ passed, [0-9]+ skipped, [0-9]+ failed' "$out" | tail -1)"
    echo "h2spec $name (strict): ${summary:-no summary}"
    if [[ ! "$summary" =~ ^([0-9]+)\ tests,\ ([0-9]+)\ passed,\ 0\ skipped,\ 0\ failed$ ]] ||
        [ "${BASH_REMATCH[1]}" != "${BASH_REMATCH[2]}" ]; then
        sed -n '/^Failures:/,$p' "$out"
        return 1
    fi
}

run_h2() {
    local h2c=$((PORT_BASE + 1)) tls=$((PORT_BASE + 5)) status=0
    start_server "$h2c"
    h2spec_run h2c "$h2c" || status=1
    # RFC 9113 and RFC 7541 requirements h2spec does not check.
    "$PYTHON" -I scripts/ci/h2probe.py 127.0.0.1 "$h2c" || status=1
    # h2 over TLS takes a different path (the HTTPS reactor and ALPN).
    start_server_tls "$tls" CONFORMANCE_TLS_CERT=example/othello-web/server.crt \
        CONFORMANCE_TLS_KEY=example/othello-web/server.key
    h2spec_run tls "$tls" -t -k || status=1
    return $status
}

# start_server_tls PORT [ENV=VALUE ...]: like start_server, for a server
# that speaks TLS.
start_server_tls() {
    local port="$1"
    shift
    if command -v setsid >/dev/null 2>&1; then
        setsid env "$@" ./conformance-server "$port" >"$WORKDIR/server-$port.log" 2>&1 &
    else
        env "$@" ./conformance-server "$port" >"$WORKDIR/server-$port.log" 2>&1 &
    fi
    SERVERS+=("$!")
    for _ in $(seq 1 100); do
        if curl -sk --max-time 1 -o /dev/null "https://127.0.0.1:$port/"; then return 0; fi
        sleep 0.1
    done
    echo "conformance-server (TLS) did not start on port $port" >&2
    cat "$WORKDIR/server-$port.log" >&2
    return 1
}

run_ws() {
    local c1m=$((PORT_BASE + 2)) classic=$((PORT_BASE + 3)) tls=$((PORT_BASE + 6))
    local tls_classic=$((PORT_BASE + 7))
    local cert=CONFORMANCE_TLS_CERT=example/othello-web/server.crt
    local key=CONFORMANCE_TLS_KEY=example/othello-web/server.key
    start_server "$c1m"
    start_server "$classic" CWIST_C1M_MODE=0
    start_server_tls "$tls" "$cert" "$key"
    start_server_tls "$tls_classic" "$cert" "$key" CWIST_C1M_MODE=0
    mkdir -p "$WORKDIR/ab/reports"
    cat >"$WORKDIR/ab/fuzzingclient.json" <<EOF
{
  "outdir": "/reports",
  "servers": [
    {"agent": "c1m-blocking", "url": "ws://127.0.0.1:$c1m/sync"},
    {"agent": "c1m-async", "url": "ws://127.0.0.1:$c1m/async"},
    {"agent": "classic-blocking", "url": "ws://127.0.0.1:$classic/sync"},
    {"agent": "tls-blocking", "url": "wss://127.0.0.1:$tls/sync"},
    {"agent": "tls-async", "url": "wss://127.0.0.1:$tls/async"},
    {"agent": "tls-classic-blocking", "url": "wss://127.0.0.1:$tls_classic/sync"}
  ],
  "cases": ["*"],
  "exclude-cases": [],
  "exclude-agent-cases": {}
}
EOF
    # Host and container memory every 15 s: wstest has died with SIGKILL
    # (status 137) mid-run on CI and nothing else said why.
    (while :; do
        echo "$(date +%T) $(LC_ALL=C free -m | awk '/^Mem:/ {print "used=" $3 "M avail=" $7 "M"}')" \
            "$(docker stats --no-stream --format '{{.Name}}={{.MemUsage}}' 2>/dev/null | tr '\n' ' ')" \
            "$(tail -n 1 "$WORKDIR/ab/run.log" 2>/dev/null | grep -o 'ID [0-9.]* for agent [a-z0-9-]*')"
        sleep 15
    done) >"$WORKDIR/ab/mem.log" 2>&1 &
    local sampler=$!
    SAMPLER_PID="$sampler"
    # wstest (PyPy) leaves most of each case's garbage - zlib streams and
    # message buffers held outside the GC heap - uncollected, so one agent
    # grew past 13 GiB on a 16 GiB runner and the kernel killed it (status
    # 137) at case 12.2.15.  Collect after every case: one agent then peaks
    # near 0.8 GiB instead of 3.5 GiB locally, with the same verdicts.
    cat >"$WORKDIR/ab/wstest_gc.py" <<'EOF'
import gc
from autobahntestsuite import fuzzing
from autobahntestsuite.wstest import run

_log_case = fuzzing.FuzzingFactory.logCase

def log_case(self, results):
    _log_case(self, results)
    gc.collect()

fuzzing.FuzzingFactory.logCase = log_case
run()
EOF
    docker run --rm --network host -v "$WORKDIR/ab:/config" -v "$WORKDIR/ab/reports:/reports" \
        "$AUTOBAHN_IMAGE" pypy /config/wstest_gc.py -m fuzzingclient -s /config/fuzzingclient.json \
        >"$WORKDIR/ab/run.log" 2>&1 || echo "wstest exited with status $?"
    kill "$sampler" 2>/dev/null || true
    wait "$sampler" 2>/dev/null || true
    SAMPLER_PID=""
    if [ ! -s "$WORKDIR/ab/reports/index.json" ]; then
        # Without a report the evaluator below has nothing to say: show why.
        echo "autobahn: no report; last wstest output:"
        tail -n 60 "$WORKDIR/ab/run.log"
        echo "--- memory (every 15 s, last 40)"
        tail -n 40 "$WORKDIR/ab/mem.log"
        echo "--- kernel log (OOM / kills)"
        (sudo -n dmesg 2>/dev/null || dmesg 2>/dev/null) | grep -iE 'oom|killed process|out of memory' | tail -n 20 || true
        for log in "$WORKDIR"/server-*.log; do
            [ -f "$log" ] || continue
            echo "--- $(basename "$log") (tail)"
            tail -n 20 "$log"
        done
        return 1
    fi
    # 12.* and 13.* exercise permessage-deflate (RFC 7692), which CWIST now
    # negotiates on every WebSocket path, so they must fully conform too.
    python3 - "$WORKDIR/ab/reports/index.json" <<'EOF'
import json, sys
from collections import Counter
report = json.load(open(sys.argv[1]))
ok = {"OK", "INFORMATIONAL"}
status = 0
for agent, cases in sorted(report.items()):
    bad = []
    for case, r in cases.items():
        if r["behavior"] not in ok or r["behaviorClose"] not in ok:
            bad.append("%s (%s/%s)" % (case, r["behavior"], r["behaviorClose"]))
    counts = Counter(r["behavior"] for r in cases.values())
    print("autobahn %s: %d cases, %s" % (agent, len(cases), dict(sorted(counts.items()))))
    if bad:
        status = 1
        print("  %d not conforming: %s%s" % (len(bad), ", ".join(sorted(bad)[:20]),
                                             ", ..." if len(bad) > 20 else ""))
if not report:
    print("autobahn: empty report")
    status = 1
sys.exit(status)
EOF
}

run_h3() {
    local port=$((PORT_BASE + 4)) out="$WORKDIR/h3spec.txt"
    # Allow more unidirectional streams than a client needs, so h3spec can
    # open a second control, encoder or decoder stream (or a push stream)
    # and check that the server rejects it; 0-RTT is accepted by the
    # conformance server so the 0-RTT cases run too.
    start_server "$port" CONFORMANCE_HTTP3=1 CWIST_H3_MAX_UNI_STREAMS=16
    "$H3SPEC" 127.0.0.1 "$port" -n >"$out" 2>&1 || true
    local summary
    summary="$(grep -aoE '[0-9]+ examples, [0-9]+ failures?(, [0-9]+ pending)?' "$out" | tail -1)"
    echo "h3spec: ${summary:-no summary}"
    if [[ ! "$summary" =~ ^[0-9]+\ examples,\ 0\ failures$ ]]; then
        sed -n '/^Failures:/,$p' "$out"
        grep -a -A1 'PENDING' "$out" || true
        return 1
    fi
}

# run_ported: the Go cases. One server for HTTP/1.1, WebSocket and h2c, one
# for HTTP/3 and one for HTTP/3 with WebTransport; cwist-conformance prints every failing case with its RFC
# section and source suite, and fails on an unexpected pass of a case marked
# as a known failure too.
run_ported() {
    local tcp=$((PORT_BASE + 9)) h3=$((PORT_BASE + 10)) h3wt=$((PORT_BASE + 11)) status=0
    local dir="$WORKDIR/static-ported"
    mkdir -p "$dir"
    printf 'hello static\n' >"$dir/a.txt"
    make cwist-conformance >/dev/null
    start_server "$tcp" CONFORMANCE_STATIC_DIR="$dir"
    for suite in h1 ws h2; do
        ./cwist-conformance "$suite" "127.0.0.1:$tcp" || status=1
    done
    start_server "$h3" CONFORMANCE_HTTP3=1
    ./cwist-conformance h3 "127.0.0.1:$h3" || status=1
    # With a WebTransport handler: extended CONNECT and HTTP datagrams.
    start_server "$h3wt" CONFORMANCE_HTTP3=1 CONFORMANCE_H3_WT=1
    ./cwist-conformance h3wt "127.0.0.1:$h3wt" || status=1
    return $status
}

make conformance-server >/dev/null

suites=("$@")
[ ${#suites[@]} -eq 0 ] && suites=(h1 h2 ws h3)
status=0
for suite in "${suites[@]}"; do
    case "$suite" in
        h1) run_h1 || status=1 ;;
        h2) run_h2 || status=1 ;;
        ws) run_ws || status=1 ;;
        h3) run_h3 || status=1 ;;
        ported) run_ported || status=1 ;;
        *) echo "unknown suite: $suite" >&2; exit 2 ;;
    esac
done
exit $status
