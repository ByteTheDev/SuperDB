# SuperDB roadmap: ideas worth building

Ideas, roughly in the order they would pay off. Each one says why it matters
and what it touches. Most come from reading and profiling the current code,
so they point at real bottlenecks and gaps.

Effort: **S** = a day or less, **M** = a few days, **L** = a week or more.

## Speed

### 1. Let reads run in parallel (M, big win with many clients) — **done**
Shipped: read-only commands take a per-session reader slot instead of the
global lock, and the core has a read/write lock. GET with 16 clients went
from ~195k to ~600k ops/s. See `docs/ARCHITECTURE.md` (Locking). The
original note follows.

Every command runs under one global `exec_mu` in `superdb_cmd.c`, and then
under the db mutex. 32 clients doing GETs take turns on a single core. The
command table already flags writes, so read-only commands could take a
read/write lock in shared mode.
Catch: lazy expiry makes reads write (`live_locked` logs a DEL for an expired
key). A read that finds an expired key should either retry under the
exclusive lock or leave the delete to active expiry (idea 4).

### 2. An event loop instead of a thread per connection (L)
`--max-clients` defaults to 256 because each connection is an OS thread.
epoll/kqueue (with a select or IOCP fallback for Windows) would allow tens of
thousands of idle connections. Pub/Sub would also stop needing the 5 ms flush
tick for queued messages.

### 3. Incremental rehash (S)
`sdb_rehash` doubles the bucket array in one go under the lock. With 10M keys
that pauses every client for the full rehash. Moving a few buckets per
operation, the way Redis does, makes the pause disappear.

### 4. Active expiry (S)
Expired keys that nobody reads stay in memory until the next compaction,
backup or restart. Every 100 ms, sample about 20 keys that have a TTL and drop
the expired ones; repeat while more than a quarter of the sample was expired.
That needs a small side index of keys that have a TTL.

### 5. Hardware CRC (M, needs a format bump)
CRC32 (IEEE, slice-by-8) is about 12% of the CPU spent on a SET. CRC32C runs
at memory speed with SSE4.2 and ARMv8 instructions, but it is a different
checksum, so it would need an `SDB3` header and a migration path. Bundle it
with any other format change.

### 6. Compaction without a full in-memory copy (M)
`sdb_snapshot_locked` serializes the whole live dataset into one buffer under
the lock before the background write, so peak memory roughly doubles during a
rewrite. Streaming the snapshot in chunks, using a generation counter or
copy-on-write per bucket, would keep memory flat and shorten the time the lock
is held.

### 7. Inline small values (S)
Like Redis "embstr": values of 32 bytes or less could live in the entry's own
allocation (the key already does). That saves one `malloc` and one cache miss
per GET of a small value.

## Features

### 8. Blocking list and zset pops: BLPOP / BRPOP / BLMOVE / BZPOPMIN (M)
These turn SuperDB into a real job queue. The Pub/Sub push path (per-connection
outbound queue plus the subscribed-mode poll loop) is most of the plumbing a
blocked client needs.

### 9. WATCH / UNWATCH (S)
Optimistic check-and-set for MULTI/EXEC. Many client libraries use it for
safe read-modify-write. A per-key version counter is enough, because every
command already runs serialized.

### 10. Keyspace notifications (S, builds on Pub/Sub)
`__keyspace@0__:<key>` / `__keyevent@0__:<event>` messages, so apps can react
to changes and expirations (cache invalidation, live UIs).

### 11. Streams: XADD / XRANGE / XREAD / consumer groups (L)
An append-only log database is a natural home for streams: persisted, ordered
events with IDs. Pub/Sub that survives restarts.

### 12. Change feed and sync for embedders (M, the local-first feature)
`superdb_on_change(db, cb, ud)` fires after every committed mutation. On top of
it: `superdb sync a.sdb b.sdb`, or a sync protocol with last-writer-wins per
key using hybrid logical clocks. Two devices could then share a database
without a server, which is exactly the local-first pitch.

### 13. Point-in-time restore (M)
The log already holds the whole history until compaction. A periodic
timestamp record would allow `superdb restore --at "2026-12-01 14:00"` (replay
up to that moment), with an option to keep N hours of history before
compacting it away.

### 14. HyperLogLog: PFADD / PFCOUNT / PFMERGE (S)
Unique-visitor counts in 12 KB per key, stored as a plain string, with no new
record type.

### 15. RESP3 (HELLO 3) (M)
Typed replies (maps, doubles, booleans), and Pub/Sub messages on the same
connection as normal commands. Newer client libraries prefer it.

### 16. TLS and ACL users (M)
`--tls-cert/--tls-key`, plus per-user passwords and read-only users. Needed
before anyone runs this outside localhost.

### 17. Encryption at rest (M)
A per-file key (AES-GCM or ChaCha20-Poly1305 per record) for laptop and phone
databases. It fits the "your data lives in one file" story.

## Reach

### 18. Language bindings for embedded mode (M each)
Python (cffi wheel), Node (N-API), Go (cgo), Rust (`-sys` crate). Embedding is
the unique selling point against Redis, but today it is C only.

### 19. WebAssembly build (M)
Compile `src/core` to WASM with an OPFS backend, which gives a local-first
database in the browser with the same file format as the desktop.

### 20. Prometheus metrics (S)
`INFO` already has the numbers; add an optional `--metrics-port` that serves
them in Prometheus text format.

## Developer experience

- **Run the sanitizers in CI (S).** ASan, UBSan and TSan builds of `make test`
  are clean today; keeping them in CI keeps them clean. Add a libFuzzer target
  for `sdb_parse_resp` / `sdb_parse_inline`.
- **`superdb top` (S):** a live view of INFO (ops/s, clients, memory, slowlog).
- **Redis compatibility matrix (S):** one page listing which commands and
  options are supported, so people know what will work before they switch.
- **Cleanups (S):** `tests/test_cmd.c`'s `R()` helper leaks its replies;
  `superdb_tool.c` has unused parameters and ignored `system()` results that
  show up as compiler warnings.
