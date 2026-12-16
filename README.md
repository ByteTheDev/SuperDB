# SuperDB — super ultra lightweight local-first database

A tiny **key-value store** in **pure C99** with **zero dependencies**.
Local-first: your data lives in a single append-only log file on disk,
with an in-memory hash index. Optional TCP server + CLI included.

```
bin/superdb.exe          project CLI: init/install, offline get/set/dump, serve/start/stop, .sdb assoc
bin/superdb-server.exe   TCP server (thread per client, 256 clients)
bin/superdb-cli.exe      one-shot client + REPL
include/superdb.h        embeddable library (core modules in src/core/*)
lib/libsuperdb.a         static lib (util/crc/store/log/api)
```

## Quick start

### Windows (no `make` needed)

```bat
build.bat
bin\superdb-server.exe --db ./data.sdb --port 7381
```

In another terminal:

```bat
bin\superdb-cli.exe SET hello world
bin\superdb-cli.exe GET hello
bin\superdb-cli.exe            :: interactive REPL
```

### Project CLI (`superdb`)

Scaffold a repo, work offline (no server), manage the server lifecycle —
see [`docs/CLI.md`](docs/CLI.md):

```sh
superdb init myapp --db ./data.sdb   # superdb.json + .vscode/ + .gitignore + example
superdb install myapp                # vendor src/core/ into third_party/superdb
superdb set greeting hello           # offline, direct on the .sdb file
superdb get greeting
superdb dump --out backup.json       # JSON backup (values base64, TTLs kept)
superdb start / stop / status        # background server via pid file
superdb doctor                        # binaries, config, db health, assoc
superdb assoc                         # register the .sdb file association
```

Plus a VS Code extension (`.sdb` inspector, `.sdbc` script highlighting,
one-click server commands) — see [`docs/VSCODE.md`](docs/VSCODE.md).

### POSIX (make)

```sh
make
./bin/superdb-server --db ./data.sdb --port 7381
./bin/superdb-cli SET hello world
./bin/superdb-cli GET hello
make test
```

### Embed it (local-first, no server)

```c
#include "superdb.h"

superdb_t *db = superdb_open("./hello.sdb", NULL);
superdb_set_str(db, "greeting", "hello, local-first!");
char *v = superdb_get_str(db, "greeting");  // malloc'd
printf("%s\n", v);
superdb_free(v);
superdb_close(db);
```

See `examples/example.c`. Compile against the static lib (or add all
`src/core/*.c` to your build):

```sh
make lib                       # produces lib/libsuperdb.a
gcc -std=c99 -O2 -Iinclude your_app.c -Llib -lsuperdb -o app [-lpthread]
# Windows: ... -lws2_32 (only needed for server/cli, not the lib)
```

CMake alternative: `cmake -B build && cmake --build build` (see
`CMakeLists.txt`; installs headers, lib and tools via `cmake --install`).

## Commands

| Group | Commands |
|---|---|
| Strings | `SET` (`EX`/`PX`/`KEEPTTL`, `NX`/`XX`, `GET`) `SETEX` `PSETEX` `SETNX` `GET` `GETSET` `GETDEL` `GETEX` `MGET` `MSET` `MSETNX` `APPEND` `STRLEN` `GETRANGE` `SETRANGE` `INCR` `INCRBY` `INCRBYFLOAT` `DECR` `DECRBY` `SETBIT` `GETBIT` `BITCOUNT` |
| Keys | `DEL` `UNLINK` `EXISTS` `KEYS` `SCAN` `TYPE` `RENAME` `EXPIRE` `PEXPIRE` `EXPIREAT` (all with `NX`/`XX`/`GT`/`LT`) `PERSIST` `TTL` `PTTL` `EXPIRETIME` `PEXPIRETIME` `COPY` `RANDOMKEY` `TOUCH` |
| Lists | `LPUSH` `RPUSH` `LPUSHX` `RPUSHX` `LPOP` `RPOP` (with count) `LLEN` `LRANGE` `LINDEX` `LSET` `LTRIM` `LREM` `LINSERT` `LMOVE` `RPOPLPUSH` `LPOS` |
| Hashes | `HSET` `HGET` `HMGET` `HDEL` `HLEN` `HEXISTS` `HKEYS` `HVALS` `HGETALL` `HINCRBY` `HINCRBYFLOAT` `HSETNX` `HMSET` `HSTRLEN` `HSCAN` `HRANDFIELD` |
| Sets | `SADD` `SREM` `SISMEMBER` `SCARD` `SMEMBERS` `SINTER` `SUNION` `SDIFF` `SINTERSTORE` `SUNIONSTORE` `SDIFFSTORE` `SPOP` `SRANDMEMBER` `SMOVE` `SSCAN` `SMISMEMBER` `SINTERCARD` |
| Sorted sets | `ZADD` `ZINCRBY` `ZREM` `ZSCORE` `ZRANK` `ZREVRANK` `ZCARD` `ZCOUNT` `ZRANGE` `ZREVRANGE` `ZRANGEBYSCORE` `ZREVRANGEBYSCORE` `ZPOPMIN` `ZPOPMAX` `ZREMRANGEBYRANK` `ZREMRANGEBYSCORE` `ZMSCORE` `ZUNIONSTORE` `ZINTERSTORE` `ZSCAN` `ZRANDMEMBER` |
| Pub/Sub | `SUBSCRIBE` `PSUBSCRIBE` `UNSUBSCRIBE` `PUNSUBSCRIBE` `PUBLISH` `PUBSUB` |
| Transactions | `MULTI` `EXEC` `DISCARD` |
| Server | `PING` `ECHO` `AUTH` `CLIENT` `SELECT` `TIME` `INFO` `SLOWLOG` `DBSIZE` `FLUSHALL` `COMPACT` `BGREWRITEAOF` `BACKUP` `QUIT` `SHUTDOWN` |

Exact syntax: [`docs/PROTOCOL.md`](docs/PROTOCOL.md). A leaderboard:

```
ZADD scores 120 ann 95 bob
ZINCRBY scores 40 bob
ZREVRANGE scores 0 9 WITHSCORES
```

Values are **binary-safe** (can contain `\0`, newlines). Keys are C
strings up to 64 KB (no embedded NUL).

## What's new in 2.3

**Speed:**

- **Auto-compaction is back in the background, and much rarer.** It had become
  a synchronous rewrite under the db lock every time 4 MB of garbage piled up,
  so a big database rewrote all its live data over and over and stalled every
  client while doing it. It now runs on a background thread, and only once the
  garbage is at least as large as the live data (write amplification <= ~2x).
  Durable pipelined SET with overwrites: **~200k -> ~540k ops/s**; mixed 80/20:
  **~430k -> ~800k ops/s**; p99 latency roughly halved.
- **Zero-copy GET.** Values go straight from the index into the reply buffer
  (new `superdb_get_into()` API). Pipelined GET: **~1.05M -> ~1.4M ops/s**.
- Reply headers are formatted by hand (no `snprintf` per reply), the RESP parser
  scans each request once, connections `recv` straight into their buffer, index
  entries hold their key inline (one `malloc` per new key), and overwriting a
  string resizes it in place.

(4-core cloud VM, `bench/bench_net`, 4 clients x 100-deep pipelines, 100-byte
values, `--fsync always`. Numbers vary run to run; compare on your own box.)

**Parallel reads.** Read-only commands (GET, MGET, HGET, LRANGE, ZRANGE,
SCAN and 46 others) no longer take turns on one lock: many clients reading at
once now run on all cores. Writes still run one at a time, and multi-key reads
still see a consistent snapshot.

| 16-byte keys, 100-byte values | before | after |
|---|---|---|
| GET, 16 clients, one request at a time | ~195k ops/s | ~600k ops/s |
| GET, 8 clients x 32-deep pipelines | ~1.15M ops/s | ~3.0M ops/s |
| mixed 80/20, `--fsync always` | ~410k ops/s | ~430k ops/s |

(Mixed load with `--fsync no` is within run-to-run noise of before, at most a
few percent slower.)

**Pub/Sub**, wire-compatible with Redis, so existing client libraries work:

```
SUBSCRIBE news            # in one connection
PSUBSCRIBE user:*         # glob patterns
PUBLISH news "hello"      # in another: -> (integer) receivers
PUBSUB NUMSUB news
```

A publisher never waits on a slow subscriber (messages queue per connection;
one that falls 32 MB behind is disconnected). Messages are fire-and-forget:
not persisted, not replicated.

**Commands:** `LPOS`, `SMISMEMBER`, `SINTERCARD`, `HRANDFIELD`, `ZRANDMEMBER`,
and the Redis 7 `NX`/`XX`/`GT`/`LT` conditions on `EXPIRE`/`PEXPIRE`/`EXPIREAT`.

**Fixed:** values between 8 MB and the documented 64 MB limit could not be sent
over the network (the server dropped the connection). The server now also
ignores `SIGPIPE`.

**Expiry and allocations:** an expired key is dropped from memory on read with
no durable `DEL` append or `fsync`. Replay and the startup sweep still discard
expired records, and compaction removes them from the log. `MSETNX`, `INCR`,
and list pushes allocate less, and key hashes are computed once per call.

Ideas for what comes next: [`docs/ROADMAP.md`](docs/ROADMAP.md).

## What's new in 2.2

**Speed** (same durability guarantees):

- **Group commit.** The server used to `fsync` once per command. Writes from
  every connection, and every request in a pipeline, now share one `fsync`
  (leader/follower, the `fsync` runs outside the db lock). A 100-deep SET
  pipeline went from ~5k to ~100k+ durable ops/s; 32 concurrent clients doing
  one SET at a time went from ~5.7k to ~28k. `kill -9` after the last ack loses
  nothing (verified: 80,000 of 80,000 keys back after restart).
- Replies to pipelined requests leave in one `send()` instead of one per command.
- Requests parse into a single allocation (was ~5 `malloc`s each); command lookup
  is a hash instead of a linear scan; CRC32 is slice-by-8. ~30% fewer
  instructions per request.
- New `--fsync always|everysec|no` server flag, and a public
  `superdb_set_group_commit()` / `superdb_commit()` pair for embedders with many
  writer threads.
- `bench/bench_net.c`: pipelined, multi-client TCP load generator.

**Commands** (42 new): `GETRANGE` `SETRANGE` `INCRBYFLOAT` `GETEX` `SETBIT`
`GETBIT` `BITCOUNT` `COPY` `RANDOMKEY` `EXPIRETIME` `LSET` `LTRIM` `LREM`
`LINSERT` `LMOVE` `RPOPLPUSH` `LPUSHX` `LPOP key count` `HSETNX` `HMSET`
`HINCRBYFLOAT` `SPOP` `SRANDMEMBER` `SMOVE` `S*STORE` `ZUNIONSTORE`
`ZINTERSTORE` `ZREMRANGEBY*` `ZMSCORE` `SSCAN`/`HSCAN`/`ZSCAN`, and `CLIENT` /
`SELECT` / `TIME` so stock Redis client libraries connect cleanly. Multi-record
commands run as one atomic log transaction.

## What's new in 2.1

- Sorted sets, with `O(log n)` insert and rank.
- Conditional `SET`, multi-key and string commands, hash and set helpers.
- Fixed: `superdb dump` / `restore` silently turned lists, hashes and sets into
  empty strings.
- Fixed: concurrent `EXEC`s could interleave; a read-only `EXEC` on a replica
  wrote to its mirrored log.
- Fixed: overflow in `INCR` and in very large expire times.

**Upgrading:** 2.1 reads 2.0 files. Once a file holds a sorted set, do not open
it with 2.0: it treats the new records as corruption and **truncates the log
there**. Upgrade replicas before the primary.

## Wire protocol

RESP subset (Redis-compatible framing), plus inline `telnet` commands:

- Request: `*<n>\r\n$<len>\r\n<bytes>\r\n...` **or** `SET foo bar\n`
- Replies: `+OK`, `-ERR msg`, `:int`, `$<len>\r\n<bytes>\r\n` (`$-1` = nil), `*<n>` arrays

So `nc`/`telnet` works for debugging, and the CLI uses RESP for
binary safety.

## How it works

```
            ┌─────────────┐
  SET ──►   │ hash index  │ ──► GET (O(1), in-memory)
            │ (FNV-1a)    │
            └──────┬──────┘
                   │ append
                   ▼
         ┌───────────────────┐
         │ data.sdb (append  │  record: crc32 | op | expire_at | klen | vlen | key | val
         │  -only log)       │  header: "SDB2"
         └───────────────────┘
```

- **Write:** append record + `fflush` + `fsync` (`sync_writes=1`); the server
  shares one `fsync` across concurrent/pipelined writes (group commit).
- **Read:** hash lookup; lazy expiry check.
- **Open:** replay log, verify CRC per record, **truncate torn tail**
  (crash mid-write is recovered automatically — verified by test).
- **Compaction:** when dead bytes pass the threshold (default 4 MB) *and*
  outweigh the live data, a background thread rewrites only live keys to
  `data.sdb.tmp` + atomic `rename` (writes keep flowing meanwhile). Also on
  demand via `COMPACT`.
- **Expiry:** absolute ms timestamp per key, persisted in the log.
  Lazy on read + swept on compact/load.
- **Threading:** the library takes a read/write lock, so reads run in
  parallel and writes one at a time. The server runs one thread per client;
  read-only commands run concurrently, writes are serialized (Winsock + POSIX).

## Durability knobs

```c
superdb_options_t opts = {
    .sync_writes = 1,          /* 1 = fsync every write (crash-safe), 0 = fast */
    .compact_threshold = 4*1024*1024, /* dead bytes before auto-compact, 0 = off */
    .initial_buckets = 1024,
};
superdb_t *db = superdb_open("./data.sdb", &opts);
```

### Group commit (the fast durable path)

Per-op `fsync` caps every engine at disk latency (~500/s here).
Batch N ops behind **one** `fsync` — crash-safe per batch boundary:

```c
superdb_batch_begin(db);
for (...) superdb_set(db, k, v, n);   /* no fsync inside */
superdb_batch_end(db);                /* exactly one fsync */
superdb_sync(db);                     /* flush + fsync any time */
```

## Speed: SuperDB vs SQLite (same box, 16B key / 100B value)

| Workload | SuperDB | SQLite | Result |
|---|---|---|---|
| Durable SET, 1 fsync/op (`--sync` / autocommit `synchronous=FULL`) | ~510/s (= raw `_commit` floor) | 106/s | **4.8x** (SQLite fsyncs 2-3x per txn) |
| Durable batched SET, 1 fsync/1000 (`--sync --batch 1000` / one txn per 1000, FULL) | **324,000/s** | 70,000/s | **4.6x** |
| Fast SET (`--nosync` / `WAL + synchronous=NORMAL`, batched) | **1,400,000/s** | 205,000/s | **6.8x** |
| GET (hit) | **3.8–4.4M/s** | 18k (FULL) – 306k (WAL) | **12–240x** |
| MIXED 50/50 SET/GET, nosync | 2,160,000/s | — | — |

Reproduce: `bench/bench_sdb --n 100000 [--sync] [--batch 1000]`
vs `bench/bench_sqlite --n 100000 --mode autocommit|batch|wal`
(sources in `bench/`; sqlite3 via MSYS2 `mingw-w64-ucrt-x86_64-sqlite3`).

What made v2 fast (from 3 parallel optimization passes):
in-memory hash/length cached per entry (hash once), table-driven CRC32,
zero-malloc stageless log append with single-`fwrite` fast path, 1 MB
stdio buffering with no per-op `fflush` when `sync=0`, single-lock `INCR`
with stack parse, atomic-replace compaction. On-disk format unchanged —
v1 files load as-is.

## Layout

```
include/superdb.h       public API (all value types, expiry, transactions)
src/
  core/                 embeddable engine: superdb.c (API), superdb_int (structs),
                        superdb_util/superdb_crc, superdb_store (index), superdb_log (log)
  proto/                wire protocol: superdb_resp (framing) + superdb_cmd (dispatch)
  net/                  sockets: server.c (accept loop), superdb_client (transport)
  cli/                  entry points: cli.c (REPL), superdb_tool.c (superdb CLI)
tests/                  test_basic, test_batch, test_zset, test_resp (protocol unit tests),
                        test_tool.sh (project-CLI roundtrip)
bench/                  bench_sdb, bench_sqlite, probe_fsync
examples/               example (embed), batch (group commit), demo.sdbc (script)
editors/vscode-superdb/ VS Code extension (.sdb inspector, .sdbc grammar)
tools/                  OS installers (install.sh/.bat) + .sdb association files
docs/                   ARCHITECTURE.md, PROTOCOL.md, CLI.md, VSCODE.md, ROADMAP.md
```
See `docs/ARCHITECTURE.md` for the module map and ownership rules,
`docs/PROTOCOL.md` for the wire spec, `CONTRIBUTING.md` for workflow.

## Limits (by design)

- Keys: ≤ 64 KB, no NUL bytes. Values: ≤ 64 MB, arbitrary bytes.
- Single file per DB. No secondary indexes. Transactions have no rollback;
  replication is one-way, primary to read-only replica.
- Pub/Sub messages live only in memory: not written to the log, not replicated.
- Up to 256 concurrent clients by default (`--max-clients`), localhost-oriented.
  Bind `--host 0.0.0.0` only with `--requirepass` and a firewall you trust.

## License

MIT — do whatever you want.
