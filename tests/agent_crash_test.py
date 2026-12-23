#!/usr/bin/env python3
"""Agent crash test: a program writes and rotates a log while the agent is killed again and
again with SIGKILL and the server is restarted once.

Guarantee under test: every line arrives at least once. Lines may repeat, because the agent
saves its position every 200 ms. Uses only the standard library.
"""
import argparse
import http.client
import json
import os
import random
import subprocess
import sys
import tempfile
import threading
import time

TOKEN = "crash-test"


def start_server(binary, data, port=0):
    p = subprocess.Popen([binary, "serve", "--token", TOKEN, "--data", data, "--ingest-port", str(port), "--search-port", "0"],
                         stdout=subprocess.PIPE, text=True)
    ports = {}
    while len(ports) < 2:
        line = p.stdout.readline()
        if not line:
            sys.exit("server did not start")
        for kind in ("ingest", "search"):
            if f": {kind} http://" in line:
                ports[kind] = int(line.split("://")[1].split("/")[0].split(":")[1])
    return p, ports


def writer(logs, stop, written):
    path, n, rotations = os.path.join(logs, "app.log"), 0, 0
    f = open(path, "a")
    while not stop.is_set():
        for _ in range(50):
            f.write(f"n={n} some text to make the line longer\n")
            n += 1
        f.flush()
        if n % 5000 == 0:
            rotations += 1
            os.rename(path, f"{path}.{rotations}")
            f.write(f"n={n} written to the renamed file\n")  # its writer has not noticed yet
            n += 1
            f.close()
            f = open(path, "a")
            n += 49
            f.write("".join(f"n={i}\n" for i in range(n - 49, n)))
        time.sleep(0.002)
    f.close()
    written.append(n)


def query(port, text):
    conn = http.client.HTTPConnection("127.0.0.1", port, timeout=60)
    conn.request("POST", "/api/v1/search", json.dumps({"query": text}))
    return json.loads(conn.getresponse().read())["rows"]


def main():
    a = argparse.ArgumentParser()
    a.add_argument("binary")
    a.add_argument("--rounds", type=int, default=12)
    a.add_argument("--seed", type=int, default=random.randrange(1 << 30))
    args = a.parse_args()
    rng = random.Random(args.seed)
    print("seed", args.seed)

    with tempfile.TemporaryDirectory() as tmp:
        data, logs = os.path.join(tmp, "data"), os.path.join(tmp, "logs")
        os.mkdir(logs)
        server, ports = start_server(args.binary, data)
        command = [args.binary, "agent", "--token", TOKEN, "--files", os.path.join(logs, "app.log*"), "--sourcetype", "test",
                   "--state", os.path.join(tmp, "agent.state"), "--server", f"127.0.0.1:{ports['ingest']}"]
        stop, written = threading.Event(), []
        t = threading.Thread(target=writer, args=(logs, stop, written))
        t.start()
        for round_no in range(args.rounds):
            agent = subprocess.Popen(command, stdout=subprocess.DEVNULL)
            time.sleep(rng.uniform(0.02, 1.6))
            if round_no == args.rounds // 2:
                server.terminate()
                server.wait()
                time.sleep(0.3)
                server, ports = start_server(args.binary, data, ports["ingest"])
            agent.kill()
            agent.wait()
        stop.set()
        t.join()

        agent = subprocess.Popen(command, stdout=subprocess.DEVNULL)
        total, distinct = written[0], 0
        # Done when nothing new has arrived for two seconds.
        seen, quiet_since = -1, time.time()
        while time.time() - quiet_since < 2:
            stored = query(ports["search"], "| stats count")[0][0]
            if stored != seen:
                seen, quiet_since = stored, time.time()
            time.sleep(0.1)
        agent.terminate()
        if agent.wait() != 0:
            sys.exit("FAILED: the agent did not stop cleanly")
        # At most 10,000 rows per answer, so distinct lines are counted in parts.
        for first in range(0, total, 5000):
            distinct += query(ports["search"], f"| where n>={first} n<{first + 5000} | stats count by n | stats count")[0][0]
        server.terminate()
        server.wait()
        print(f"{total} lines written in {len(os.listdir(logs))} files, {distinct:.0f} distinct arrived, {stored - distinct:.0f} repeated")
        if distinct != total:
            sys.exit("FAILED: lines are missing")
        if total < 5000:
            sys.exit("FAILED: too few lines for a meaningful test")
    print("OK")


if __name__ == "__main__":
    main()
