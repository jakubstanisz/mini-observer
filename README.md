# MiniObserver

A small log search engine in C++20: it ingests events through a Splunk-compatible HTTP endpoint, stores them durably, indexes them and answers queries in a subset of SPL.

```console
$ ./scripts/demo.sh        # builds, starts the server, sends 1,000,000 events, runs queries
```

```
== sourcetype=nginx status>=500 | stats count p95(duration_ms) by host | sort -count
  host   count  p95(duration_ms)
  web-3  5779   1043.34
  web-4  971    54.06
  ...
```

## Build

```bash
brew install cmake epoll-shim simdjson zstd googletest                                   # macOS
sudo apt install build-essential cmake git libsimdjson-dev libzstd-dev libgtest-dev      # Ubuntu 24.04

cmake -S . -B build && cmake --build build --parallel && ctest --test-dir build --parallel 4
./build/miniobserver serve --token secret --data ./data
```

```bash
curl localhost:8088/services/collector/event -H 'Authorization: Splunk secret' \
     -d '{"event": "level=ERROR msg=\"disk full\"", "host": "web-1"}'
curl localhost:8089/api/v1/search -d '{"query": "level=ERROR | stats count by host", "earliest": "-15m"}'
```

The HTTP layer is [my own epoll server](https://github.com/jakubstanisz/high-performance-http-server), used as a library.
Design: [docs/DESIGN.md](docs/DESIGN.md). Reasons: [docs/DECISIONS.md](docs/DECISIONS.md).
