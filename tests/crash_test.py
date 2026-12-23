#!/usr/bin/env python3
"""Crash test: SIGKILL the server at random moments during ingest, restart, check.

Guarantee under test: every acknowledged event is present exactly once; an event whose
request got no answer is present at most once, and a batch is present completely or not
at all. Uses only the standard library.
"""
import argparse
import http.client
import json
import random
import subprocess
import sys
import tempfile
import threading
import time

TOKEN = "crash-test"
BATCH = 20


def start(binary, data, fsync):
    p = subprocess.Popen(
        [binary, "serve", "--token", TOKEN, "--data", data, "--ingest-port", "0", "--search-port", "0",
         "--buffer-mb", "1", "--fsync", fsync], stdout=subprocess.PIPE, text=True)
    ports = {}
    while len(ports) < 2:
        line = p.stdout.readline()
        if not line:
            sys.exit("server did not start")
        for kind in ("ingest", "search"):
            if f": {kind} http://" in line:
                ports[kind] = int(line.split("://")[1].split("/")[0].split(":")[1])
    return p, ports


def writer(port, worker, first, acked, sent, lock, stop):
    conn = http.client.HTTPConnection("127.0.0.1", port, timeout=10)
    n = first
    pad = "x" * 300
    while not stop.is_set():
        batch = f"w{worker}b{n}"
        body = "".join(json.dumps({"event": f"batch={batch} item={i} {pad}"}) for i in range(BATCH))
        with lock:
            sent.add(batch)
        try:
            conn.request("POST", "/services/collector/event", body, {"Authorization": "Splunk " + TOKEN})
            r = conn.getresponse()
            r.read()
        except (OSError, http.client.HTTPException):
            return
        with lock:
            if r.status == 200:
                acked.add(batch)
            else:
                sent.discard(batch)  # refused (503), so it must not be stored
        n += 1


def stored(port):
    """batch -> number of events, plus the number of distinct events in total"""
    counts = {}
    for w in range(4):  # one query per worker keeps each result below the row limit
        conn = http.client.HTTPConnection("127.0.0.1", port, timeout=60)
        q = {"query": f"batch=w{w}b* | stats count min(item) max(item) sum(item) by batch"}
        conn.request("POST", "/api/v1/search", json.dumps(q))
        r = json.loads(conn.getresponse().read())
        if "rows" not in r or r["truncated"] or r["partial"]:
            sys.exit(f"bad search answer: {str(r)[:500]}")
        for batch, count, lo, hi, total in r["rows"]:
            counts[batch] = (count, lo, hi, total)
    return counts


def main():
    a = argparse.ArgumentParser()
    a.add_argument("binary")
    a.add_argument("--rounds", type=int, default=12)
    a.add_argument("--fsync", default="interval")
    a.add_argument("--seed", type=int, default=None)
    args = a.parse_args()
    seed = args.seed if args.seed is not None else random.randrange(1 << 30)
    rng = random.Random(seed)
    print("seed", seed)

    complete = (BATCH, 0, BATCH - 1, BATCH * (BATCH - 1) // 2)
    acked, sent, lock = set(), set(), threading.Lock()
    with tempfile.TemporaryDirectory() as data:
        for round_no in range(args.rounds):
            p, ports = start(args.binary, data, args.fsync)
            stop = threading.Event()
            threads = [threading.Thread(target=writer, args=(ports["ingest"], w, round_no * 1_000_000, acked, sent, lock, stop))
                       for w in range(4)]
            for t in threads:
                t.start()
            time.sleep(rng.uniform(0.02, 0.6))
            p.kill()
            p.wait()
            stop.set()
            for t in threads:
                t.join()

            p, ports = start(args.binary, data, args.fsync)
            found = stored(ports["search"])
            # Alternate the way this checking process ends, to cover both paths.
            p.terminate() if round_no % 2 else p.kill()
            p.wait()

            missing = acked - found.keys()
            damaged = {b: c for b, c in found.items() if c != complete}
            unknown = found.keys() - sent
            print(f"round {round_no}: {len(acked)} acknowledged, {len(found)} stored, {len(sent - acked)} unanswered")
            if missing or damaged or unknown:
                sys.exit(f"FAILED: missing={sorted(missing)[:5]} damaged={list(damaged.items())[:5]} unknown={sorted(unknown)[:5]}")
    if len(acked) < args.rounds:
        sys.exit("FAILED: too few acknowledged batches for a meaningful test")
    print("OK")


if __name__ == "__main__":
    main()
