# SuperDB architecture

```
include/superdb.h       PUBLIC API (stable; versioned SUPERDB_VERSION)
src/
  core/                 the embeddable engine (`superdb install` vendors this)
    superdb.c           public API implementation (orchestration only)
    superdb_int.h           private: entry + db structs, lock helpers
    superdb_util.h/.c       time, little-endian codecs, fsync, atomic replace
    superdb_crc.h/.c        CRC32 table + streaming (record integrity)
    superdb_store.h/.c      in-memory hash index (chained, cached hash+len)
    superdb_coll.h/.c       list/hash/set/sorted-set value containers
    superdb_glob.h/.c       glob matching for SCAN
    superdb_thread.h/.c     mutex + thread primitives
    superdb_log.h/.c        append-only log: encode, replay, compaction
  proto/                wire protocol — no db, no sockets
    superdb_resp.h/.c       RESP-subset framing: reply builders + request parsers
    superdb_cmd.h/.c        table-driven commands (auth, MULTI, stats, slowlog)
  net/                  sockets only (thin transport)
    server.c            TCP accept loop, one connection thread per client
    superdb_client.h/.c     blocking client transport (used by cli)
    superdb_net.h/.c        socket helpers shared by server and replica client
    superdb_repl.h/.c       log replication client (primary -> replica)
  cli/                  user-facing entry points (thin)
    cli.c               arg parsing + REPL
    superdb_tool.c      `superdb` project manager + offline toolkit
tests/                  test_basic (CRUD/persist), test_batch (batch API), test_group
                        (multi-writer group commit), test_ext (extended commands),
                        test_zset (sorted sets vs. a brute-force model),
                        test_resp (protocol unit tests, no db needed),
                        test_tool.sh (CLI roundtrip)
bench/                  bench_sdb, bench_net (TCP), bench_sqlite, probe_fsync
examples/               example (embed), batch (group commit), demo.sdbc (script)
editors/vscode-superdb/ VS Code extension (.sdb inspector, grammar, commands)
tools/                  OS installers + .sdb file-association files
```

## Data flow

```
client --RESP--> server.c --argv--> superdb_cmd --superdb_*--> superdb.c
                                                              |-- superdb_store (memtable)
                                                              +-- superdb_log   (append log)
```

`server.c` never touches the db directly — everything goes through
`sdb_dispatch()` in the command layer. `superdb_resp` never touches the db at
all, which is why it has fast dependency-free unit tests. The replica client in
`src/net/superdb_repl.*` feeds primary log bytes into the same core.

## Locking (parallel reads)

Two layers, always taken in this order:

1. **Command layer** (`superdb_cmd.c`): a big-reader lock. Every session owns
   a cache-line-sized reader slot. A read-only command (the `ro` column of the
   command table) sets its slot's `active` flag, checks the global `writer`
   flag and runs; it touches no shared cache line, so reads on different
   cores do not contend. Any other command takes `exec_mu`, sets `writer`,
   and waits for every active slot to clear. Both sides use sequentially
   consistent stores and loads (a Dekker handshake), so a reader and a writer
   never both proceed. A reader that meets a writer clears its flag, polls
   briefly (most writes take about a microsecond), then queues on `exec_mu`.
   Multi-key reads such as `MGET` or `SUNION` therefore see one consistent
   snapshot, and so do `MULTI`/`EXEC` blocks, which run as writes.
2. **Core** (`superdb.c`): `rw` (a read/write lock that prefers writers where
   the platform allows) plus the `lock` mutex. Writers take `rw` exclusive
   and then `lock` (`sdb_lock`). Readers take only `rw` shared
   (`sdb_rlock`), so threads embedding the library also read in parallel. A
   read that finds an expired key drops back, takes the exclusive lock, and
   looks again before deleting it (lazy expiry writes a DEL record).
   `superdb_commit` takes only `lock`: the group-commit condition variable
   needs a mutex, and it must not wait behind readers.

Hit/miss and per-command counters are updated with atomics, so reads never
need the mutex for statistics.

## Group commit

`superdb_set_group_commit(db, 1)` makes writes append-only (no inline fsync);
each writer then calls `superdb_commit()` before acknowledging its client.
The first committer becomes the *leader*: it flushes, duplicates the log
descriptor and fsyncs it **with the db lock released**, so other threads keep
appending while it waits on the disk. Committers whose data is already covered
by an fsync in flight wait on a condition variable instead of issuing their own.
`server.c` accumulates a whole read burst's replies, commits once, then sends.

## Pub/Sub

Subscriptions live in the command context (`sdb_ctx_t`), guarded by `ps_mu`.
The transport gives each session a non-blocking `push` callback
(`sdb_session_set_push`). PUBLISH runs on the publisher's thread and calls
`push` for every match. In `server.c` that either hands the bytes to the
socket with a non-blocking send (when nothing is queued or in flight) or
appends them to the connection's outbound queue. Only the connection's own
thread does blocking sends, so replies and messages never reorder. A
subscribed connection polls with a 5 ms tick to flush its queue.
Lock order: `exec_mu` (or a reader slot) -> `ps_mu` -> the connection's
`out_mu`. A connection
calls `sdb_session_unsubscribe_all` before closing its socket; after that no
publisher can reach it.

## Compaction policy

Auto-compaction starts when dead bytes pass `compact_threshold` **and** are at
least as large as the live data, so rewrites cost at most about 2x the data
written. The rewrite runs on a background thread: the lock is held only to
snapshot the index, and writes made during the rewrite are captured in a
delta and appended before the atomic rename. `COMPACT` is still synchronous.

## Ownership rules

- `superdb.h` is the only public header. Everything under `src/core`,
  `src/proto` and `src/net` is private; don't include it from outside
  `src/`, `tests/` or `bench/`.
- `superdb_int.h` owns the `struct superdb` layout. Only `superdb.c`,
  `superdb_store.c` and `superdb_log.c` may touch struct fields. Everyone else
  goes through the public API or the small `_locked` helpers.
- `_locked` suffix = caller must hold the db exclusively (`sdb_lock`).
  Read paths that hold only `sdb_rlock` must not call helpers that mutate.
- On-disk format is owned by `superdb_log.h` (`SDB_MAGIC`, record layout).
  It is SDB2 (since 2.0); SDB1 files are migrated in the replay path. Change it
  only with a version bump + migration.
- `superdb_cmd.c` may copy keys (NUL-safety) but must never retain pointers
  into request buffers.

## Adding a command

1. Implement a handler in `src/proto/superdb_cmd.c` and add its name, arity and
   flags to `cmd_tab`; reply with `sb_*`.
2. Add cases to `tests/test_resp.c` if parsing is involved, `tests/test_cmd.c`
   for dispatch, or the relevant core suite (`test_basic`, `test_types`,
   `test_txn`, `test_repl`, `test_compact`).
3. Document in `docs/PROTOCOL.md` and the `COMMAND`/`HELP` string.

## Adding a core op

1. Index change in `src/core/superdb_store.*`, persistence in `src/core/superdb_log.*`,
   public function in `src/core/superdb.c` + declaration in `include/superdb.h`.
2. Keep the log format backward-compatible (old files must still load).
3. Add tests in `tests/test_basic.c` (and a bench in `bench/` if hot-path).
