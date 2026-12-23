# Decisions

Format: what was chosen, what was rejected, why.

1. **One WAL file per buffer instead of one long log with checkpoints.** Deleting a
   whole file is the checkpoint. No manifest that can disagree with the directory.
2. **Recovery turns the WAL into a segment** rather than reopening it for append. No
   code has to cut a torn tail in place. Cost: a small segment per restart.
3. **Schema on read.** Fields are extracted during the search, as in Splunk; events are
   stored as they came. Cost: CPU per scanned event.
4. **Index as a superset, predicate always re-checked.** Rejected: trusting postings
   alone, which is faster for `count` but turns every index bug into a wrong answer.
5. **`pread` instead of `mmap`.** A truncated file gives an error code, not SIGBUS, and
   a slow disk does not stall in the middle of ordinary memory access.
6. **DDSketch for percentiles.** Exact percentiles cannot be merged between nodes without
   sending all values. The sketch has a 1% relative error bound and merges exactly.
7. **Two `httpd` servers instead of an async handler API.** Isolation with no change in
   the library. Limit: long queries can occupy all search workers.
8. **`httpd` is pinned and patched** (`patches/`) only for missing status codes.
9. **Parallel scan by segment, not by block.** No shared state while scanning, and the merge
   step already existed for the cluster. Cost: one large segment is not split.
10. **Compensated sums.** Merging in thread order made `avg` differ in the last digits between
   runs. Rejected: comparing with a tolerance in tests, which would only hide it.
11. **Median and MAD instead of Isolation Forest**, although the latter scored better on NAB
   (F1 0.31 against 0.26): no training step, no model to store, and an explainable score.
12. **Plain JavaScript modules embedded in the binary.** Rejected: React with a bundler. Three
   pages do not need it, and the server would no longer build with CMake alone. Cost: charts
   are written by hand.
13. **The histogram is a second query.** The event search stops as soon as it has the newest
   events, so it cannot count all of them. Two requests keep the list fast.
14. **The agent is a subcommand that speaks HEC.** One binary to install, and it can also send
   to Splunk's own endpoint in principle (not tried). Rejected: inotify and kqueue. Reading the
   size of a few files four times a second costs little and works the same everywhere.
15. **A file is an inode and a checksum of its head.** The path alone breaks on rename, the inode
   alone on truncation and reuse. Not detected: a file that is truncated and then grows past the
   old position with the same first 256 bytes.
16. **The webhook is an option of the server, not of an alert.** The API has no login, so an
   address in an alert would let anyone who reaches it send requests from this machine.
17. **Checks at multiples of the interval, one second late.** Windows of successive checks touch
   exactly. Starting each check "a minute after the last one" would leave small gaps. An event
   that needs more than a second to arrive can still be missed if window and interval are equal.
18. **An uncertain answer changes nothing.** With a node missing, "more than" can still be
   proven and "less than" cannot. Rejected: treating errors as an alert of their own.
