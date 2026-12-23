<div align="center">

<img src="docs/logo.svg" width="96" alt="">

# MiniObserver

**Collect logs, search them in milliseconds and get told when something breaks.**

<p>
  <a href="https://github.com/jakubstanisz/mini-observer/actions/workflows/ci.yml"><img src="https://github.com/jakubstanisz/mini-observer/actions/workflows/ci.yml/badge.svg" alt="CI"></a>
  <a href="CMakeLists.txt"><img src="https://img.shields.io/badge/C%2B%2B-20-blue" alt="C++ 20"></a>
  <a href="CMakeLists.txt"><img src="https://img.shields.io/badge/CMake-3.28%2B-blue" alt="CMake 3.28+"></a>
  <a href="#try-it"><img src="https://img.shields.io/badge/Platform-Linux%20%7C%20macOS-blue" alt="Platform Linux and macOS"></a>
  <a href="docker-compose.yml"><img src="https://img.shields.io/badge/Docker-Compose-blue" alt="Docker Compose"></a>
  <a href="LICENSE"><img src="https://img.shields.io/badge/License-MIT-blue" alt="License MIT"></a>
</p>

[Try it](#try-it) | [Features](#features) | [How it works](#how-it-works) | [Measurements](#measurements) | [Verification](#verification) | [Limitations](#limitations)

![A query counts server errors by host, one request is found among a million events, and an alert starts firing](docs/demo.gif)

<sub>The demo from <a href="#try-it">Try it</a>, with the waiting cut out.</sub>

</div>

A small log search engine in C++20. It collects logs from files or over HTTP, stores and indexes them, and answers queries in a subset of SPL, Splunk's query language.

- **Collect:** a Splunk-compatible HTTP endpoint (HEC), and an [agent](#agent) that follows log files through rotation and restarts.
- **Store:** a write-ahead log, then compressed segments with an inverted index. Acknowledged events survive `kill -9`.
- **Query:** filters, statistics, time charts and anomaly detection, on one node or [a cluster](#how-it-works).
- **Watch:** a [web page](#web-page) with search and dashboards, and [alerts](#alerts) that run by themselves.

On a laptop it takes in about 640,000 events per second and finds one request among 2 million events in 0.4 ms. [Measurements](#measurements) has the conditions and the less flattering cases, [Limitations](#limitations) what is missing.

## Try it

```bash
brew install cmake epoll-shim simdjson zstd googletest                                # macOS
sudo apt install build-essential cmake git libsimdjson-dev libzstd-dev libgtest-dev   # Ubuntu 24.04

./scripts/demo.sh
```

The demo builds everything, sends 1,000,000 generated events and runs a few queries. Then open <http://localhost:8089>: new events keep arriving, and every four minutes one host has a bad minute and an alert fires.

```
== sourcetype=nginx status>=500 | stats count p95(duration_ms) by host | sort -count
  host   count  p95(duration_ms)
  web-3  5779   1043.34
  web-4  971    54.06
  web-2  963    55.15
```

`./scripts/demo_cluster.sh` starts three nodes and a coordinator, and stops one node halfway.

### Step by step

```bash
cmake -S . -B build && cmake --build build --parallel
./build/miniobserver serve --token secret --data ./data
```

In a second terminal, send an event and search for it:

```bash
curl localhost:8088/services/collector/event -H 'Authorization: Splunk secret' \
     -d '{"event": "level=ERROR msg=\"disk full\"", "host": "web-1"}'
curl localhost:8089/api/v1/search -d '{"query": "level=ERROR | stats count by host", "earliest": "-15m"}'
```

`./build/miniobserver` without arguments lists all options.

### With Docker

```bash
docker build -t miniobserver . && docker compose up     # three nodes and a coordinator on port 8089
```

## Features

### Web page

Plain JavaScript modules, compiled into the binary. No framework, no build step, nothing loaded from other servers.

- **Search:** events over time (drag to zoom), fields with their most frequent values (click to filter), highlighted matches, suggestions, and the query in the address so that it can be shared.
- **How it ran:** every block on disk, colored by whether it was read or why it was skipped, the work of each thread, and a comparison with a full scan.
- **Dashboard:** saved queries refreshed every 5 seconds. Panels can be added and edited; they are kept in the browser.

![Search results with histogram and fields](docs/search.jpg)

![Dashboard with server errors by host; unusual values are circled](docs/dashboard.jpg)

"How it ran", for a search that finds one request among a million events:

![Almost every block was skipped](docs/engine.jpg)

### Alerts

An alert is a query that the server runs by itself, compared with a number. It is reported when it starts and when it ends, and survives a restart.

![One alert is firing, with the value and its limit](docs/alerts.jpg)

Alerts are edited on the page or through the API:

```bash
curl localhost:8089/api/v1/alerts -H 'Content-Type: application/json' \
     -d '{"name": "Errors", "query": "status>=500 | stats count by host", "condition": "above", "threshold": 100, "window_s": 60, "every_s": 10}'
```

With `serve --webhook http://host/path` every change is also sent to another program:

```json
{"text":"Errors is firing: 142, more than 100 in the last 1 min (web-4 142)","alert":"Errors","state":"firing","value":142,"time":1798036511.005}
```

If a node of the cluster does not answer, an alert that is firing does not end: missing data is not good news.

### Agent

Follows log files and sends new lines to a server:

```bash
./build/miniobserver agent --token secret --files '/var/log/nginx/*.log' --sourcetype nginx
```

- A file is recognized by its inode and a checksum of its first bytes, so rotation by rename and by truncation both work, also when it happens while the agent is stopped.
- The position moves only after the server has accepted the lines. If the server is down or busy, the agent waits: the log file is the queue.
- The time of an event is read from the line (ISO 8601, web server and syslog forms). Lines in the common or combined log format of nginx and Apache get the fields `client method path status bytes user_agent`.

### Query language

`words`, `"a phrase"`, `prefix*`, `field=value`, `!= < <= > >=`, `AND OR NOT ( )`, then `| where`, `| stats`, `| timechart span=5m`, `| sort`, `| head`, `| anomalies`. Aggregates: `count sum avg min max pNN`, with `as` and `by`. Fields come from JSON events and `key=value` text at search time.

### HEC compatibility

`/services/collector`, `/services/collector/event` and `/services/collector/health`, with `Authorization: Splunk <token>`, batched events, `time host source sourcetype event fields`, and Splunk's status codes. Not supported: the raw endpoint, indexer acknowledgement, several tokens or indexes (`index` is ignored), Basic and query-string authorization, batches as a JSON array. The error field `invalid-event-number` follows Splunk's behaviour as I know it; I did not find it in the current documentation.

## How it works

```mermaid
flowchart LR
    files[("Log files")] --> agent[Agent]
    agent -->|"HEC, port 8088"| ingest[Ingest server]
    client(["Other clients"]) --> ingest
    ingest --> wal[("WAL n")]
    ingest --> buffer["Buffer n<br/>in memory"]
    buffer -->|"flusher thread"| seg[("Segment n<br/>zstd blocks + inverted index")]
    user(["User"]) -->|"query, port 8089"| search[Search server]
    search --> map["map: filter,<br/>partial aggregates"]
    map -.reads.-> buffer
    map -.reads.-> seg
    map --> reduce["reduce: merge,<br/>rest of the pipeline"]
    alerts[Alerts] -->|"on a schedule"| map
    alerts -->|"on a change"| hook(["Webhook"])
    coord[Coordinator] -->|"same map step<br/>on every node"| search
```

- **One number replaces a manifest.** Buffer *n* is protected by WAL *n* and becomes segment *n*. If segment *n* exists after a crash, WAL *n* is obsolete; otherwise it is replayed. Segments appear by an atomic rename, so an event is never lost or doubled between the two.
- **The index proposes, the predicate decides.** Postings return a superset of the matching events, and the filter is evaluated on each of them. A mistake in the index logic is found by a test that compares it with a full scan.
- **Partial aggregates are mergeable.** `avg` travels as sum and count, percentiles as a [DDSketch](https://www.vldb.org/pvldb/vol12/p2195-masson.pdf) with 1% relative error. The same code merges threads of one query and nodes of a cluster.
- **Slow queries do not stop ingest.** An `httpd` handler blocks its event loop, so ingest and search are separate servers. When the disk falls behind, ingest answers 503 instead of using more memory.

The HTTP layer is [my own epoll server](https://github.com/jakubstanisz/high-performance-http-server), used as a library. File formats, durability and the grammar are in [docs/DESIGN.md](docs/DESIGN.md), rejected alternatives in [docs/DECISIONS.md](docs/DECISIONS.md).

### Source code

| Directory | Contents |
|---|---|
| `src/net` | HTTP endpoints, a node, the cluster coordinator |
| `src/storage` | write-ahead log, segments with their index, retention |
| `src/query` | parser, filters, aggregates, map and reduce, anomalies |
| `src/agent`, `src/alert` | the agent and the alerts |
| `web` | the page, with its own tests |
| `tests`, `fuzz` | unit, crash and fuzz tests |
| `bench`, `eval`, `tools` | measurements, anomaly evaluation, load generator |

## Measurements

Apple M5, 10 cores, macOS, Release build. 2,000,000 generated events, 190 MB of raw text. Client and server share the machine (loopback). Reproduce with `python3 bench/run.py`; raw data in [bench/results.json](bench/results.json). It is a laptop with other programs running: medians differed by up to about 50% between runs.

| Ingest | events/s, median of 3 | request p50 | p99 |
|---|---:|---:|---:|
| 100 events per request, fsync every 200 ms | 644,384 | 0.14 ms | 0.29 ms |
| 100 events per request, fsync before each reply | 47,400 | 7.97 ms | 13.00 ms |
| 1 event per request, fsync every 200 ms | 89,796 | 0.04 ms | 0.09 ms |

In the first row the client was told to slow down (503) 375 times: building segments is the limit, not HTTP or the WAL. On disk the data takes 104 MB including the index, 1.83 times less than the raw text.

| Query (4 threads) | with index, p50 | p99 | full scan, p50 | blocks read |
|---|---:|---:|---:|---:|
| one request id | 0.4 ms | 0.9 ms | 118.9 ms | 1 / 2158 |
| newest 100 with `level=ERROR` | 1.0 ms | 1.4 ms | 1.3 ms | 5 / 2158 |
| last 5 minutes, `avg` by host | 26.9 ms | 35.8 ms | 25.7 ms | 179 / 2158 |
| `"failed password" root`, count by host | 62.9 ms | 67.9 ms | 125.9 ms | 2157 / 2158 |
| `level=ERROR`, count by message | 61.5 ms | 69.6 ms | 101.1 ms | 2158 / 2158 |
| `status>=500`, count and p95 by host | 112.4 ms | 210.0 ms | 113.4 ms | 2158 / 2158 |

The index is worth 280x for a rare term and only about 2x for a common one, because matches are then spread over every block. Range conditions do not use it at all.

**Two optimizations, measured one at a time** on `status>=500 | stats count p95(duration_ms) by host`: the profile showed 57% of the time in building a list of all fields of each event. Looking up only the needed ones took the median from 482 to 297 ms. Scanning segments on 4 threads took it to 88 ms in the same session.

### Anomaly detection

`| timechart ... | anomalies` compares each value with the rolling median of its series, in units of the MAD. This is a statistical rule, not a trained model. On 23 files of the [Numenta Anomaly Benchmark](https://github.com/numenta/NAB), with parameters chosen on 24 other files:

| Method | precision | recall | F1 |
|---|---:|---:|---:|
| rolling median / MAD (this project) | 0.15 | 0.82 | 0.26 |
| fixed threshold | 0.36 | 0.22 | 0.27 |
| Isolation Forest (scikit-learn) | 0.20 | 0.65 | 0.31 |

It finds most labelled anomalies but raises many false alarms, and Isolation Forest is better overall. I kept the simple rule because it needs no training, explains itself (`expected`, `score`) and runs inside a query. After a long incident the return to normal is marked too, because the incident has become the expected value. It suits narrowing down a chart, not paging someone at night, so an alert compares with a number you choose. The protocol is in [eval/evaluate.py](eval/evaluate.py) and is simpler than NAB's own score.

## Verification

- **Crash test:** a real server gets `SIGKILL` at random moments under four writers. After the restart every acknowledged event is there exactly once, batches are whole, refused ones are absent.
- **Agent crash test:** the agent is killed again and again while a program writes and rotates its log, and the server is restarted once. Every line arrives; some arrive twice.
- **Differential test:** 400 random filters over random data; index, full scan and a separate reference evaluation must agree.
- **Fuzzing:** query engine, WAL replay and segment reader with libFuzzer, about 4.5 million runs in total without a finding.
- **Damage:** flipping any single byte of a small segment or a WAL record is detected.
- **Sanitizers:** the whole suite, crash test included, passes under ASan + UBSan and under TSan.
- **CI:** the suite runs on Ubuntu 24.04 in Release, ASan + UBSan and TSan builds; the Docker image and a Compose cluster that loses a node are tested too.
- **Injected defects:** five deliberate bugs were put into the code. Four were caught at once; the fifth showed a missing test, which was added.

The benchmark also found a bug: with several threads `avg` changed in its 15th digit from run to run, because sums were added in a different order. Sums now carry their rounding error.

## Limitations

- The search API has no authentication. Everything listens on 127.0.0.1 unless told otherwise.
- No TLS and no replication: when a node is down its data is missing, and the result says so (`"partial": true`). Surviving that would need every WAL record on several nodes and an agreement about which copy leads, for example with Raft.
- The page was checked by hand in one browser engine (Chromium). Automated tests cover its query text functions, axis steps, durations and choice of chart.
- Delivery is at-least-once. A client that repeats a request after a timeout can store it twice, and so does an agent that was killed before it saved its position (every 200 ms).
- The agent sends every line as its own event, so a stack trace is many events. A file that is rotated twice while the agent is stopped is only found if the pattern matches its new name (`app.log*`), and compressed files are not read.
- Alerts run one after another. There is no "for at least 5 minutes" and no silencing, and a group that sends nothing has no row, so "less than" cannot see it with `by`. The webhook is plain HTTP without a signature.
- Long queries can occupy all search workers. Small segments are never compacted.
- Power loss was not tested, only process crashes.

[MIT](LICENSE)
