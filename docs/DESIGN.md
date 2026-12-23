# MiniObserver design

MiniObserver accepts log events over HTTP, stores them durably, indexes them and
answers queries in a small SPL-like language. This document fixes the formats and
guarantees. Reasons for individual choices are in [DECISIONS.md](DECISIONS.md).

## Data flow

```
POST /services/collector/event
   -> parse and validate the whole request
   -> append ONE record to the write-ahead log (WAL)
   -> add the batch to the active in-memory buffer        (now searchable)
   -> acknowledge

buffer full -> start WAL n+1 and a new buffer -> background thread turns
               buffer n into immutable segment n -> delete WAL n
```

**One number ties everything together.** Generation `n` names a WAL file, the buffer
it protects and the segment it becomes. Recovery therefore needs no manifest: if
segment `n` exists, WAL `n` is obsolete and is deleted; otherwise WAL `n` is replayed.
A segment appears atomically (`write tmp, fsync, rename, fsync dir`), so a crash
at any point leaves each event in exactly one place.

## Files

All integers are little-endian. `varint` is LEB128. `str` is a varint length and bytes.
CRC is CRC-32C.

### `wal-<gen>.log`

```
header:  "MOBSWAL1"  u64 gen
record:  u32 payload_len  u32 crc(payload)  payload
payload: varint event_count, events
event:   i64 time_ms  str host  str source  str sourcetype  str raw
         varint n_fields  (str name  str value)*
```

A record is one HTTP request, so a request is recovered completely or not at all.
Replay stops at the first record that is short or fails its CRC. If anything had to be
dropped, the file is kept as `wal-<gen>.log.damaged` instead of being deleted.
The process never appends to a replayed file: recovery converts it to a segment and
starts a fresh WAL.

### `seg-<gen>.seg`

```
"MOBSSEG1"
event blocks   zstd(events), about 128 KiB before compression, sorted by time
term blocks    zstd(sorted entries: varint shared_prefix, str suffix,
                    varint count, str postings), about 32 KiB each
footer         block table, sparse term index (first term of every term block)
trailer        u64 footer_offset  u32 footer_len  u32 crc(footer)  "MOBSEND1"
```

Every block has a CRC in the footer. Postings are delta-encoded varints of event
ordinals. Terms are `w<token>` for words of the raw text and `f<name>\x1f<value>`
for fields, lower-cased except for the field name and truncated to 256 bytes.

Only the footer is kept in memory. A query skips a segment or a block by time range,
then by postings, and decompresses only blocks holding candidate events.

## Durability

| Mode | Acknowledged after | Survives `kill -9` | Survives power loss |
|---|---|---|---|
| `--fsync always` | WAL synced | yes | yes |
| `--fsync interval` (default, 200 ms) | `write(2)` | yes | all but about the last interval |
| `--fsync never` | `write(2)` | yes | only finished segments |

On macOS a sync is `F_FULLFSYNC`, because plain `fsync` does not flush the drive cache.
In `always` mode concurrent requests share one sync (group commit).

Delivery is at-least-once: a client that times out and retries may store a batch twice.

## Threads

- **Ingest server** (port 8088) and **search server** (port 8089) are two separate
  `httpd::Server` instances. An `httpd` handler runs on the event loop, so a slow query
  blocks its worker; separate servers keep that away from ingest.
- **Flusher**: one thread that builds segments and applies retention.
- **Syncer**: one thread, only in `interval` mode.
- **Alert checker** and, with a webhook, **notifier**: one thread each.
- **Search helpers**: a query scans segments on up to `--search-threads` threads. Each builds
  its own partial result and they are merged at the end. "Newest N" queries use one thread,
  because they usually stop after a few blocks.

One mutex protects the store's list of buffers and segments. A query takes a snapshot of
shared pointers and then runs without locks; a segment deleted by retention stays
readable until the last query releases it.

**Bounded memory.** At most `max_sealed` buffers wait for the flusher. Beyond that ingest
answers 503 / HEC code 9 until the disk catches up.

## Query language

```
query    := [expr] ("|" command)*
expr     := and ("OR" and)*
and      := unary (["AND"] unary)*
unary    := "NOT" unary | "(" expr ")" | term
term     := word | "quoted phrase" | field op value
op       := = | != | < | <= | > | >=
command  := "where" expr                      (comparisons only)
          | "stats" agg+ ["by" field+]
          | "timechart" ["span="dur] agg+ ["by" field]
          | "sort" (["-"]field)+
          | "head" n
          | "anomalies" [option=value]*
agg      := count | (count|sum|avg|min|max|pNN)(field) ["as" name]
```

- A word matches whole tokens of the raw text, ignoring case. `10.0.0.1` is the token
  sequence `10 0 0 1`. A trailing `*` is a prefix match.
- Fields are extracted at search time from JSON events and `key=value` text, on top of
  `host`, `source`, `sourcetype` and the explicit HEC `fields`.
- `a!=b` requires the field to exist; `NOT a=b` does not.

**The index only proposes, the predicate decides.** The index returns a superset of the
matching events and the full predicate is evaluated on each of them. A gap in the index
logic can cost time but cannot add wrong results, and a test compares it with a full scan.

Execution has two halves: *map* (filter and partially aggregate, next to the data) and
*reduce* (merge partials, finish the pipeline). A single node runs both; the cluster
runs map on every node and reduce on the coordinator. Partial aggregates are therefore
mergeable: `avg` travels as sum and count, percentiles as a DDSketch.

Each query has a deadline and a memory budget and fails with a clear error beyond them.

## Cluster

A client sends events to any node. The coordinator holds no data. It sends a query with
absolute time bounds to every node (`POST /internal/v1/map`, binary), merges the partial
results and runs reduce. A node that is down, too slow or answers with damaged data is left
out; the result then has `"partial": true` and a warning naming the node. Only when no node
answers is the query an error. The protocol has no authentication and belongs on a private
network.

## Query trace

`"trace": true` in a search request adds what happened to every block, one character each:
`m` read and contains matches, `r` read in vain, `i` ruled out by the index, `t` outside the
time range, `n` not needed because enough newer events were found, `x` unreadable. Segments
and buffers also report the thread that scanned them and when. Nodes send the trace to the
coordinator with their partial result.

## Anomalies

For each series (the text columns of a table) a value `x` is compared with the median `m` of
the preceding `window` values: `score = (x - m) / max(1.4826 * MAD, 1% of |m|)`. Rows with
`|score| > threshold` get `anomaly=1`. The first `window / 2` rows of a series are not judged.

## Agent

One thread. Each round looks for files matching the patterns, reads at most 256 KiB of new
lines from each and sends them as one request. After HTTP 200 the position moves; it is saved
every 200 ms (`write tmp, fsync, rename`) as `inode offset head_length crc32c(head) path`, where
the head is the first 256 bytes or everything before the position, if that is less.

- *Renamed:* the open file is read until it has not grown for a minute, then left.
- *Renamed while stopped:* its directory is searched for the saved inode and head.
- *Truncated:* the size is below the position, or the head differs. It is read from the start.
- *Refused:* 5xx and network errors are repeated after 0.1 to 5 s. Other errors (a wrong token)
  end the agent, because repeating cannot help and skipping would lose lines.

A line without a timestamp gets the time of the last line that had one. Lines above 64 KiB are
split. Bytes that are not UTF-8 become U+FFFD, because JSON cannot carry them.

## Alerts

`alerts.json` in the data directory holds rules, states and the last 100 changes, and is
rewritten atomically at every change. One thread runs the due queries in turn, over
`[t - window, t)` where `t` is a multiple of the interval. The last column of each row is
compared with the threshold; one row beyond it is enough. A second thread calls the webhook,
in order, with pauses of 1 to 60 s after failures, for up to an hour per change.
A coordinator has no data directory; it keeps alerts if started with `--alerts FILE`.

`POST` and `PUT` require `Content-Type: application/json`. A browser may not send that to
another site without asking first, so a foreign page cannot create alerts on `localhost`.

## Main risks

| Risk | Answer |
|---|---|
| Lost or duplicated events around a crash | generation rule above; `kill -9` test |
| Index and scan disagree | superset rule; randomized differential test |
| Damaged file crashes the process | CRCs, bounds-checked reader, fuzzing |
| Slow query hurts ingest | separate servers, deadline |
| Many small segments after frequent restarts | accepted; no compaction |
