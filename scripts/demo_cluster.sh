#!/usr/bin/env bash
# Three local nodes and a coordinator without Docker: query, stop one node, query again.
set -euo pipefail
cd "$(dirname "$0")/.."
BUILD=${BUILD_DIR:-build}
if [[ ! -x $BUILD/miniobserver || ! -x $BUILD/loadgen ]]; then
    cmake -S . -B "$BUILD" -DCMAKE_BUILD_TYPE=Release
    cmake --build "$BUILD" --parallel --target miniobserver loadgen
fi

DATA=$(mktemp -d)
PIDS=()
trap 'kill "${PIDS[@]}" 2>/dev/null || true; wait 2>/dev/null || true; rm -rf "$DATA"' EXIT
for i in 1 2 3; do
    "$BUILD/miniobserver" serve --token demo-token --data "$DATA/$i" --ingest-port 910$i --search-port 920$i >/dev/null &
    PIDS+=($!)
done
"$BUILD/miniobserver" coordinate --nodes 127.0.0.1:9201,127.0.0.1:9202,127.0.0.1:9203 --search-port 9200 >/dev/null &
PIDS+=($!)
for port in 9200 9201 9202 9203; do
    for _ in $(seq 50); do curl -fs localhost:$port/healthz >/dev/null 2>&1 && break; sleep 0.1; done
done

"$BUILD/loadgen" --token demo-token --events 300000 --connections 6 \
    --target 127.0.0.1:9101 --target 127.0.0.1:9102 --target 127.0.0.1:9103
query() {
    curl -s localhost:9200/api/v1/search -d '{"query":"status>=500 | stats count p95(duration_ms) by host | sort -count"}' |
        python3 -c 'import json,sys; r=json.load(sys.stdin); print(*r["rows"], "partial: %s" % r["partial"], *r["warnings"], sep="\n")'
}
echo; echo "== 3 nodes"; query
kill "${PIDS[1]}"; wait "${PIDS[1]}" 2>/dev/null || true
echo; echo "== node 2 stopped"; query
