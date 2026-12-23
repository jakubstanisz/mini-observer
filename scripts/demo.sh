#!/usr/bin/env bash
# Builds MiniObserver, starts it with generated logs and runs a few queries.
# The server keeps running, with new events arriving, until Ctrl+C (or stops at once with
# --once). Data goes to a temporary directory.
set -euo pipefail
cd "$(dirname "$0")/.."

BUILD=${BUILD_DIR:-build}
if [[ ! -x $BUILD/miniobserver || ! -x $BUILD/loadgen ]]; then
    cmake -S . -B "$BUILD" -DCMAKE_BUILD_TYPE=Release
    cmake --build "$BUILD" --parallel --target miniobserver loadgen
fi

DATA=$(mktemp -d)
"$BUILD/miniobserver" serve --token demo-token --data "$DATA" &
SERVER=$!
LIVE=
trap 'kill $LIVE $SERVER 2>/dev/null || true; wait $LIVE $SERVER 2>/dev/null || true; rm -rf "$DATA"' EXIT
for _ in $(seq 50); do
    curl -fs localhost:8089/healthz >/dev/null 2>&1 && break
    kill -0 $SERVER 2>/dev/null || exit 1
    sleep 0.1
done

echo; echo "== Sending 1,000,000 events covering the last hour"
"$BUILD/loadgen" --token demo-token --events 1000000

search() {
    echo; echo "== $1"
    curl -s localhost:8089/api/v1/search --data-binary @- <<<"$(python3 -c 'import json,sys; print(json.dumps({"query": sys.argv[1], "earliest": "-2h"}))' "$1")" |
        python3 -c '
import json, sys, time
r = json.load(sys.stdin)
if "error" in r: sys.exit(r["error"]["message"])
fmt = lambda v: "" if v is None else f"{v:.2f}".rstrip("0").rstrip(".") if isinstance(v, float) else str(v)
cell = lambda c, v: time.strftime("%H:%M:%S", time.localtime(v)) if c == "_time" else fmt(v)
rows = [r["columns"]] + [[cell(c, v) for c, v in zip(r["columns"], row)] for row in r["rows"]]
widths = [max(len(row[i]) for row in rows) for i in range(len(rows[0]))]
for row in rows: print("  " + "  ".join(c.ljust(w) for c, w in zip(row, widths)).rstrip())
s = r["stats"]
print("  -- {:,} matched, {:,} scanned, {}/{} blocks read, {:.1f} ms".format(
    s["events_matched"], s["events_scanned"], s["blocks_read"], s["blocks"], s["elapsed_ms"]))'
}
search 'sourcetype=nginx status>=500 | stats count p95(duration_ms) by host | sort -count'
search 'level=ERROR | stats count by msg | sort -count | head 3'
search '"failed password" root | stats count by host'
search 'sourcetype=nginx status=503 | timechart span=2m count'
search 'database timeout | head 2'

[[ ${1:-} == --once ]] && exit 0
"$BUILD/loadgen" --token demo-token --events 100 --hours 0.001 --follow 280 >/dev/null &
LIVE=$!

echo; echo "== Following a log file with the agent, and adding two alerts"
while sleep 1; do
    echo "127.0.0.1 - - [$(date '+%d/%b/%Y:%H:%M:%S %z')] \"GET /page/$((RANDOM % 20)) HTTP/1.1\" 200 $((RANDOM % 9000)) \"-\" \"demo\""
done >"$DATA/access.log" &
LIVE="$LIVE $!"
"$BUILD/miniobserver" agent --token demo-token --files "$DATA/access.log" --sourcetype access --host website --state "$DATA/agent.state" &
LIVE="$LIVE $!"
sleep 3
alert() { curl -fs localhost:8089/api/v1/alerts -H 'Content-Type: application/json' -d "$1" >/dev/null; }
alert '{"name": "Server errors on one host", "query": "status>=500 | stats count by host", "window_s": 60, "every_s": 10, "threshold": 100}'
alert '{"name": "Website log is silent", "query": "sourcetype=access | stats count", "window_s": 60, "every_s": 10, "condition": "below", "threshold": 1}'

echo; echo "Send your own logs: $BUILD/miniobserver agent --token demo-token --files '/path/to/*.log'"
echo "Open http://localhost:8089 (280 new events per second are arriving). Ctrl+C stops everything."
wait $SERVER
