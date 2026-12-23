#!/usr/bin/env python3
"""Benchmark: ingest throughput, compression, query latency with and without the index.

Starts its own server in a temporary directory. Standard library only.
Usage: bench/run.py [--build build] [--events 2000000] [--out bench/results.json]
"""
import argparse
import http.client
import json
import os
import platform
import subprocess
import tempfile
import time

QUERIES = [
    ("rare token", "8edf288130206578 | stats count"),
    ("two terms", '"failed password" root | stats count by host'),
    ("one field value", "level=ERROR | stats count by msg"),
    ("numeric range", "sourcetype=nginx status>=500 | stats count p95(duration_ms) by host"),
    ("aggregate everything", "| stats count by sourcetype"),
    ("newest 100 events", "level=ERROR"),
    ("last 5 minutes", "sourcetype=nginx | stats avg(duration_ms) by host"),
]


class Server:
    def __init__(self, build, data, *args):
        self.p = subprocess.Popen([f"{build}/miniobserver", "serve", "--token", "bench", "--data", data,
                                   "--ingest-port", "0", "--search-port", "0", *args], stdout=subprocess.PIPE, text=True)
        self.ports = {}
        while len(self.ports) < 2:
            line = self.p.stdout.readline()
            if not line:
                raise SystemExit("server did not start")
            for kind in ("ingest", "search"):
                if f": {kind} http://" in line:
                    self.ports[kind] = int(line.split("://")[1].split("/")[0].split(":")[1])
        self.conn = http.client.HTTPConnection("127.0.0.1", self.ports["search"], timeout=120)

    def call(self, method, path, body=None):
        self.conn.request(method, path, body)
        r = json.loads(self.conn.getresponse().read())
        if "error" in r:
            raise SystemExit(r["error"])
        return r

    def __enter__(self):
        return self

    def __exit__(self, *_):
        self.p.terminate()
        self.p.wait()


def loadgen(build, port, events, *args):
    out = subprocess.run([f"{build}/loadgen", "--token", "bench", "--target", f"127.0.0.1:{port}", "--events", str(events), *args],
                         check=True, stdout=subprocess.PIPE, text=True).stdout
    return json.loads(out)


def cpu():
    try:
        return subprocess.run(["sysctl", "-n", "machdep.cpu.brand_string"], stdout=subprocess.PIPE, text=True, check=True).stdout.strip()
    except (OSError, subprocess.CalledProcessError):
        return platform.processor()


def main():
    a = argparse.ArgumentParser()
    a.add_argument("--build", default="build")
    a.add_argument("--events", type=int, default=2_000_000)
    a.add_argument("--repeat", type=int, default=3, help="ingest runs per mode")
    a.add_argument("--query-repeat", type=int, default=30)
    a.add_argument("--search-threads", default="4")
    a.add_argument("--only", choices=["ingest", "queries"])
    a.add_argument("--out")
    args = a.parse_args()
    result = {"machine": f"{cpu()}, {os.cpu_count()} cores, {platform.system()} {platform.release()}",
              "events": args.events, "ingest": [], "queries": []}
    print(result["machine"])

    print(f"\n{'ingest':<34}{'events/s (median, min-max)':<36}{'p50 ms':>8}{'p99 ms':>8}{'503s':>6}")
    for name, n, flags, load in [
            ("fsync interval, batch 100", args.events, ["--fsync", "interval"], []),
            ("fsync always, batch 100", args.events // 50, ["--fsync", "always"], []),
            ("fsync interval, batch 1", args.events // 20, ["--fsync", "interval"], ["--batch", "1"])]:
        if args.only == "queries":
            continue
        runs = []
        for _ in range(args.repeat):
            with tempfile.TemporaryDirectory() as data, Server(args.build, data, *flags) as s:
                runs.append(loadgen(args.build, s.ports["ingest"], n, *load))
        runs.sort(key=lambda r: r["events_per_second"])
        m = runs[len(runs) // 2]
        speed = f"{m['events_per_second']:,} ({runs[0]['events_per_second']:,}-{runs[-1]['events_per_second']:,})"
        print(f"{name:<34}{speed:<36}{m['p50_ms']:>8.2f}{m['p99_ms']:>8.2f}{m['busy_replies']:>6}")
        result["ingest"].append({"name": name, "events": n, "runs": runs})

    if args.only != "ingest":
        measure_queries(args, result)
    if args.out:
        with open(args.out, "w") as f:
            json.dump(result, f, indent=1)


def measure_queries(args, result):
    with tempfile.TemporaryDirectory() as data:
        with Server(args.build, data) as s:
            loadgen(args.build, s.ports["ingest"], args.events)
        with Server(args.build, data, "--search-threads", args.search_threads) as s:  # restarting turns all buffers into segments
            st = s.call("GET", "/api/v1/stats")
            assert st["events"] == args.events and st["buffered_events"] == 0
            result["storage"] = st
            print(f"\n{st['segments']} segments, {st['segment_raw_bytes'] / 1e6:.0f} MB of raw text in "
                  f"{st['segment_bytes'] / 1e6:.0f} MB on disk with index ({st['segment_raw_bytes'] / st['segment_bytes']:.2f}x)")
            now = time.time()
            print(f"\n{'query':<24}{'index p50':>10}{'p99':>8}{'scan p50':>10}{'speedup':>9}{'blocks read':>14}{'matched':>10}")
            for name, q in QUERIES:
                row = {"name": name, "query": q}
                for mode in (True, False):
                    body = {"query": q, "use_index": mode}
                    if name.startswith("last"):
                        body["earliest"] = now - 300
                    times = []
                    # Full scans are slow and steady, so fewer repetitions are enough.
                    for _ in range(args.query_repeat if mode else max(3, args.query_repeat // 6)):
                        t = time.perf_counter()
                        r = s.call("POST", "/api/v1/search", json.dumps(body))
                        times.append((time.perf_counter() - t) * 1000)
                    times.sort()
                    key = "index" if mode else "scan"
                    row[key] = {"p50_ms": times[len(times) // 2], "p99_ms": times[int(0.99 * (len(times) - 1) + 0.5)],
                                "runs": len(times), "stats": r["stats"]}
                    row.setdefault("rows", r["rows"])
                    assert row["rows"] == r["rows"], f"index and scan disagree: {q}"
                del row["rows"]
                i, f = row["index"], row["scan"]
                blocks = f"{i['stats']['blocks_read']}/{i['stats']['blocks']}"
                print(f"{name:<24}{i['p50_ms']:>10.1f}{i['p99_ms']:>8.1f}{f['p50_ms']:>10.1f}{f['p50_ms'] / i['p50_ms']:>8.1f}x"
                      f"{blocks:>14}{i['stats']['events_matched']:>10,}")
                result["queries"].append(row)


if __name__ == "__main__":
    main()
