# SuperDB wire protocol

RESP subset (Redis-compatible framing) plus inline telnet commands.
Implemented in `src/proto/superdb_resp.*`, dispatched in `src/proto/superdb_cmd.c`
and backed by the SDB2 log format.

## Requests

Either form; the server detects `*` (RESP) vs a text line (inline).

RESP array of bulk strings:
```
*<n>\r\n ($<len>\r\n<bytes>\r\n) * n
```
Inline (for `nc`/`telnet`; values with spaces OK, binary needs RESP):
```
SET foo hello world\n      -> SET key "hello world"
GET foo\n
```

Keys: ≤ 64 KB, no embedded NUL. Values: arbitrary bytes (RESP only).

## Replies

| Prefix | Meaning | Example |
|---|---|---|
| `+` | status | `+OK\r\n`, `+PONG\r\n` |
| `-` | error | `-ERR unknown command\r\n` |
| `:` | integer | `:16\r\n` |
| `$` | bulk (`$-1` = nil) | `$5\r\nhello\r\n` |
| `*` | array (KEYS) | `*2\r\n$3\r\nfoo\r\n...` |

## Commands

Connection: PING [msg] · ECHO msg · AUTH password · QUIT/EXIT (close) ·
SHUTDOWN (stop server) · COMMAND/HELP (command list)

Strings: SET key value [EX seconds|PX ms|KEEPTTL] [NX|XX] [GET] ·
SETEX key seconds value · PSETEX key ms value · SETNX key value · GET key ·
GETSET key value · GETDEL key · MGET key [key...] (nil for missing/non-string) ·
MSET/MSETNX key value [key value...] · APPEND key value (-> length) ·
STRLEN key · INCR/DECR key [by] · INCRBY/DECRBY key delta ·
INCRBYFLOAT key delta · GETRANGE/SUBSTR key start end · SETRANGE key offset value
(-> length, zero-pads, keeps the TTL) · GETEX key [EX s|PX ms|EXAT s|PXAT ms|PERSIST] ·
SETBIT key offset 0|1 (-> old bit) · GETBIT key offset · BITCOUNT key [start end [BYTE]]

Keys: DEL/UNLINK key [key...] (-> count) · EXISTS key [key...] (-> count) ·
KEYS [prefix*] (-> array) · SCAN cursor [MATCH pattern] [COUNT n] ·
TYPE key · RENAME src dst · EXPIRE key seconds [NX|XX|GT|LT] ·
PEXPIRE key ms [NX|XX|GT|LT] · EXPIREAT key unix-seconds [NX|XX|GT|LT] ·
PERSIST key · TTL key (seconds, -1 = no TTL, -2 = missing) ·
PTTL key (milliseconds) · EXPIRETIME/PEXPIRETIME key (absolute unix s/ms) ·
COPY src dst [REPLACE] (any type, carries the TTL) · RANDOMKEY · TOUCH key [key...] ·
TIME · SELECT 0 (SuperDB has one database) · DBSIZE · FLUSHALL

Client: CLIENT SETNAME name · CLIENT GETNAME · CLIENT ID · CLIENT SETINFO ...
(enough for stock client libraries that send them on connect)

Lists: LPUSH/RPUSH key value [value...] (-> length) · LPOP/RPOP key [count] ·
LLEN key · LRANGE key start stop · LINDEX key index · LSET key index value ·
LTRIM key start stop · LREM key count value · LINSERT key BEFORE|AFTER pivot value ·
LPUSHX/RPUSHX key value [value...] · RPOPLPUSH src dst ·
LMOVE src dst LEFT|RIGHT LEFT|RIGHT ·
LPOS key element [RANK r] [COUNT n] [MAXLEN len] (index, or array with COUNT; 0 = all)

LSET/LTRIM/LREM/LINSERT rewrite the list (O(n), one atomic log transaction,
TTL kept). Push/pop at either end stay O(1).

Hashes: HSET key field value [field value...] · HGET key field ·
HMGET key field [field...] · HEXISTS key field · HKEYS key · HVALS key ·
HINCRBY key field delta · HDEL key field [field...] · HLEN key ·
HGETALL key (interleaved field/value) · HSETNX key field value ·
HMSET key field value [field value...] · HSTRLEN key field ·
HINCRBYFLOAT key field delta · HSCAN key cursor [MATCH pat] [COUNT n] ·
HRANDFIELD key [count [WITHVALUES]] (negative count may repeat)

Sets: SADD/SREM key member [member...] (-> count) · SISMEMBER key member ·
SCARD key · SMEMBERS key · SINTER/SUNION/SDIFF key [key...] ·
SINTERSTORE/SUNIONSTORE/SDIFFSTORE dst key [key...] (-> size) ·
SPOP key [count] · SRANDMEMBER key [count] (negative count may repeat) ·
SMOVE src dst member · SSCAN key cursor [MATCH pat] [COUNT n] ·
SMISMEMBER key member [member...] (-> array of 0/1) ·
SINTERCARD numkeys key [key...] [LIMIT n] (-> size, stops at n)

Sorted sets: ZADD key [NX|XX] [CH] score member [score member...] ·
ZINCRBY key delta member · ZREM key member [member...] · ZSCORE key member ·
ZRANK/ZREVRANK key member · ZCARD key · ZCOUNT key min max ·
ZRANGE/ZREVRANGE key start stop [WITHSCORES] ·
ZRANGEBYSCORE key min max [WITHSCORES] [LIMIT offset count] ·
ZREVRANGEBYSCORE key max min [WITHSCORES] [LIMIT offset count] ·
ZPOPMIN/ZPOPMAX key [count] · ZREMRANGEBYRANK key start stop ·
ZREMRANGEBYSCORE key min max · ZMSCORE key member [member...] ·
ZUNIONSTORE/ZINTERSTORE dst numkeys key [key...] [WEIGHTS w...] [AGGREGATE SUM|MIN|MAX] ·
ZSCAN key cursor [MATCH pat] [COUNT n] · ZRANDMEMBER key [count [WITHSCORES]]

Scores are doubles (`inf`/`-inf` allowed, NaN rejected) returned as bulk
strings; prefix a bound with `(` to exclude it. Equal scores order by member bytes.

Server: INFO · SLOWLOG [GET|LEN|RESET] · SYNCLOG offset [maxlen] ·
MULTI/EXEC/DISCARD · COMPACT (aliases: SAVE, BGREWRITEAOF) ·
BACKUP dst-path

Pub/Sub: SUBSCRIBE channel [channel...] · PSUBSCRIBE pattern [pattern...] ·
UNSUBSCRIBE [channel...] · PUNSUBSCRIBE [pattern...] (none = all) ·
PUBLISH channel message (-> receivers) · PUBSUB CHANNELS [pattern] ·
PUBSUB NUMSUB [channel...] · PUBSUB NUMPAT

Messages arrive as `*3 message <channel> <payload>` or
`*4 pmessage <pattern> <channel> <payload>`, exactly as in Redis (RESP2).

Typed commands return `-WRONGTYPE ...` when the key holds another type.

## Notes

- Pipelining works: the server drains all complete requests per `recv` and
  answers them with a single `send`.
- `SSCAN`/`HSCAN`/`ZSCAN` return the whole (filtered) collection with cursor `0`,
  which every client treats as a finished scan.
- Durability is set with `--fsync always|everysec|no` (default `always`).
  `always` is **group commit**: every write is on disk before its reply is sent,
  but concurrent and pipelined writes share one `fsync`. `everysec` fsyncs in
  the background once a second (a crash can lose up to ~1 s); `no` leaves it to
  the OS.
- Connections are handled concurrently (one thread each, `--max-clients` limit).
- If `--requirepass`/`SUPERDB_PASSWORD` is set, all commands except AUTH need
  authentication; password comparison is constant-time.
- With `--replicaof HOST:PORT` the server is read-only (writes return `-READONLY`)
  and pulls the primary's log; SYNCLOG exposes it to replicas.
- MULTI queues commands per connection; EXEC replies with an array of results.
  Commands are serialized, so no other client's command runs during an EXEC.
- Inline `SET key ...` treats the whole rest of the line as the value; use RESP
  (the bundled CLI does) to pass SET options.
- EXPIRE conditions follow Redis 7: `NX` only if the key has no TTL, `XX` only if
  it has one, `GT`/`LT` only if the new deadline is later/earlier. A key without a
  TTL counts as an infinite deadline, so `GT` never applies to it and `LT` always does.
- Pub/Sub: a subscribed connection accepts only (P)SUBSCRIBE, (P)UNSUBSCRIBE, PING
  (answered as `*2 pong <msg>`) and QUIT. Publishing never blocks on a slow
  subscriber: messages queue per connection, and a subscriber more than 32 MB
  behind is disconnected. Messages are not persisted or replicated.
- A single request may be up to 65 MB (one 64 MB value plus framing).
- `KEYS`/`SCAN` return RESP arrays of bulk strings; an empty db returns `*0`.
- Binary values round-trip exactly over RESP (length-prefixed).
