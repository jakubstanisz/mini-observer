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
