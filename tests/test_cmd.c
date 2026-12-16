/* test_cmd — command layer through sdb_dispatch (no sockets). Checks exact RESP
 * replies for every command family, plus auth, read-only, MULTI/EXEC, slowlog,
 * INFO, SYNCLOG and BACKUP. */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include "superdb.h"
#include "superdb_cmd.h"
#include "superdb_resp.h"
#include "superdb_thread.h"

#define CHECK(c, msg) do { \
    if (!(c)) { printf("FAIL: %s (line %d)\n", msg, __LINE__); return 1; } \
    else printf("ok: %s\n", msg); } while (0)

/* Runs one inline command line; returns the reply as a malloc'd string. */
static char *R(sdb_ctx_t *ctx, sdb_session_t *s, const char *line, int *queued) {
    char buf[2048];
    char **argv = NULL;
    size_t *al = NULL;
    int argc = 0, quit = 0;
    size_t consumed = 0;
    sbuf_t out;
    int q;
    snprintf(buf, sizeof buf, "%s\n", line);
    if (sdb_parse_inline(buf, strlen(buf), &argv, &al, &argc, &consumed) != 1) return NULL;
    sb_init(&out);
    q = sdb_dispatch(ctx, s, argv, al, argc, &out, &quit);
    if (!q) sdb_free_argv(argv, al, argc);
    if (queued) *queued = q;
    {
        char *r = (char*)malloc(out.len + 1);
        if (r) { memcpy(r, out.data ? out.data : "", out.len); r[out.len] = '\0'; }
        sb_free(&out);
        return r;
    }
}

/* Same, but asserts the reply equals want exactly. */
static int expect(sdb_ctx_t *ctx, sdb_session_t *s, const char *line, const char *want) {
    char *r = R(ctx, s, line, NULL);
    int ok = r && strcmp(r, want) == 0;
    if (!ok) printf("  [%s] got: %s\n  want: %s\n", line, r ? r : "(null)", want);
    free(r);
    return ok;
}

/* Like expect(), but splits on spaces without the inline parser's SET tail
 * joining, the way a RESP client sends options. */
static int expectv(sdb_ctx_t *ctx, sdb_session_t *s, const char *line, const char *want) {
    char buf[512];
    const char *args[32];
    size_t lens[32];
    char **av = NULL;
    size_t *al = NULL;
    int argc = 0, quit = 0, ok;
    char *tok;
    sbuf_t out;
    snprintf(buf, sizeof buf, "%s", line);
    for (tok = strtok(buf, " "); tok && argc < 32; tok = strtok(NULL, " ")) {
        args[argc] = tok;
        lens[argc] = strlen(tok);
        argc++;
    }
    if (sdb_argv_make(args, lens, argc, &av, &al) != 0) return 0;
    sb_init(&out);
    if (!sdb_dispatch(ctx, s, av, al, argc, &out, &quit)) sdb_free_argv(av, al, argc);
    ok = out.len == strlen(want) && memcmp(out.data, want, out.len) == 0;
    if (!ok) printf("  [%s] got: %.*s\n  want: %s\n", line, (int)out.len, out.data, want);
    sb_free(&out);
    return ok;
}

/* Pub/Sub test transport: pushed messages pile up in a buffer. */
static void push_collect(void *ud, const void *data, size_t n) {
    sb_append((sbuf_t*)ud, data, n);
}

static int pushed_is(sbuf_t *b, const char *want) {
    int ok = b->len == strlen(want) && memcmp(b->data, want, b->len) == 0;
    if (!ok) printf("  pushed: %.*s\n  want: %s\n", (int)b->len, b->data ? b->data : "", want);
    b->len = 0;
    return ok;
}

#define TXN_ROUNDS 300

typedef struct { sdb_ctx_t *ctx; int bad; } hammer_t;

static void hammer(void *arg) {
    hammer_t *h = (hammer_t*)arg;
    sdb_session_t s;
    int i;
    sdb_session_init(&s, h->ctx);
    for (i = 0; i < TXN_ROUNDS; i++) {
        char *r;
        free(R(h->ctx, &s, "MULTI", NULL));
        free(R(h->ctx, &s, "INCR hammer", NULL));
        free(R(h->ctx, &s, "INCR hammer", NULL));
        r = R(h->ctx, &s, "EXEC", NULL);
        /* isolation: nothing runs between the two queued increments */
        {
            long long a = 0, b = 0;
            if (!r || sscanf(r, "*2\r\n:%lld\r\n:%lld", &a, &b) != 2 || b != a + 1) h->bad++;
        }
        free(r);
    }
    sdb_session_free(&s);
}

static int contains(sdb_ctx_t *ctx, sdb_session_t *s, const char *line, const char *needle) {
    char *r = R(ctx, s, line, NULL);
    int ok = r && strstr(r, needle) != NULL;
    if (!ok) printf("  [%s] reply lacks '%s': %s\n", line, needle, r ? r : "(null)");
    free(r);
    return ok;
}

int main(void) {
    const char *path = "test_cmd.sdb";
    superdb_t *db;
    sdb_ctx_t *ctx;
    sdb_session_t s;
    char *r;
    int queued = 0;

    remove(path); remove("test_cmd.sdb.tmp");
    db = superdb_open(path, NULL);
    CHECK(db != NULL, "open");
    ctx = sdb_ctx_new(db, NULL, -1);
    CHECK(ctx != NULL, "context");
    sdb_session_init(&s, ctx);

    /* ---- connection & basics ---- */
    CHECK(expect(ctx, &s, "PING", "+PONG\r\n"), "PING");
    CHECK(expect(ctx, &s, "ECHO hi", "$2\r\nhi\r\n"), "ECHO");
    CHECK(expect(ctx, &s, "FOO bar", "-ERR unknown command\r\n"), "unknown command is an error");
    CHECK(expect(ctx, &s, "GET", "-ERR wrong number of arguments for 'get' command\r\n"),
          "arity is checked before the handler");

    /* ---- strings ---- */
    CHECK(expect(ctx, &s, "SET k v", "+OK\r\n"), "SET");
    CHECK(expect(ctx, &s, "GET k", "$1\r\nv\r\n"), "GET");
    CHECK(expect(ctx, &s, "GET missing", "$-1\r\n"), "GET missing -> nil");
    CHECK(expect(ctx, &s, "SETNX k other", ":0\r\n"), "SETNX existing -> 0");
    CHECK(expect(ctx, &s, "SETNX fresh 1", ":1\r\n"), "SETNX new -> 1");
    CHECK(expect(ctx, &s, "INCR c", ":1\r\n"), "INCR");
    CHECK(expect(ctx, &s, "INCRBY c 4", ":5\r\n"), "INCRBY");
    CHECK(expect(ctx, &s, "INCR k", "-ERR value is not an integer\r\n"), "INCR on text fails");
    CHECK(expect(ctx, &s, "GETSET c 99", "$1\r\n5\r\n"), "GETSET returns old");
    CHECK(expect(ctx, &s, "MSETNX a 1 b 2", ":1\r\n"), "MSETNX all new");
    CHECK(expect(ctx, &s, "MSETNX a 9 zz 1", ":0\r\n"), "MSETNX refuses if any key exists");
    CHECK(expect(ctx, &s, "GET zz", "$-1\r\n"), "MSETNX wrote nothing on refusal");
    CHECK(expect(ctx, &s, "MSETNX a 1 b", "-ERR wrong number of arguments for 'msetnx' command\r\n"),
          "MSETNX needs key/value pairs");

    /* binary values over RESP */
    {
        const char *req = "*3\r\n$3\r\nSET\r\n$1\r\nb\r\n$4\r\na\r\nb\r\n";
        char **argv = NULL; size_t *al = NULL; int argc = 0; size_t consumed = 0; sbuf_t out;
        int quit = 0;
        CHECK(sdb_parse_resp(req, strlen(req), &argv, &al, &argc, &consumed) == 1, "parse binary SET");
        sb_init(&out);
        sdb_dispatch(ctx, &s, argv, al, argc, &out, &quit);
        sdb_free_argv(argv, al, argc);
        CHECK(out.len == 5 && memcmp(out.data, "+OK\r\n", 5) == 0, "binary SET accepted");
        sb_free(&out);
        CHECK(expect(ctx, &s, "GET b", "$4\r\na\r\nb\r\n"), "binary value with CRLF round-trips");
    }

    /* ---- lists ---- */
    CHECK(expect(ctx, &s, "LPUSH l a b", ":2\r\n"), "LPUSH returns length");
    CHECK(expect(ctx, &s, "LRANGE l 0 -1", "*2\r\n$1\r\nb\r\n$1\r\na\r\n"), "LRANGE");
    CHECK(expect(ctx, &s, "RPOP l", "$1\r\na\r\n"), "RPOP");
    CHECK(expect(ctx, &s, "LLEN l", ":1\r\n"), "LLEN");
    CHECK(expect(ctx, &s, "GET l", "-WRONGTYPE Operation against a key holding the wrong kind of value\r\n"),
          "GET on a list is WRONGTYPE");

    /* ---- hashes ---- */
    CHECK(expect(ctx, &s, "HSET h f v g w", ":2\r\n"), "HSET multiple pairs");
    CHECK(expect(ctx, &s, "HGET h f", "$1\r\nv\r\n"), "HGET");
    CHECK(expect(ctx, &s, "HGET h nope", "$-1\r\n"), "HGET missing -> nil");
    CHECK(contains(ctx, &s, "HGETALL h", "*4\r\n"), "HGETALL returns 4 elements");
    CHECK(expect(ctx, &s, "HDEL h f nope", ":1\r\n"), "HDEL counts removed fields");
    CHECK(expect(ctx, &s, "HLEN h", ":1\r\n"), "HLEN");

    /* ---- sets ---- */
    CHECK(expect(ctx, &s, "SADD s a b a", ":2\r\n"), "SADD counts new members");
    CHECK(expect(ctx, &s, "SCARD s", ":2\r\n"), "SCARD");
    CHECK(expect(ctx, &s, "SISMEMBER s a", ":1\r\n"), "SISMEMBER yes");
    CHECK(expect(ctx, &s, "SISMEMBER s z", ":0\r\n"), "SISMEMBER no");
    CHECK(contains(ctx, &s, "SMEMBERS s", "*2\r\n"), "SMEMBERS");
    CHECK(expect(ctx, &s, "SREM s a", ":1\r\n"), "SREM");

    /* ---- keyspace & expiry ---- */
    CHECK(expect(ctx, &s, "TYPE l", "+list\r\n"), "TYPE list");
    CHECK(expect(ctx, &s, "TYPE k", "+string\r\n"), "TYPE string");
    CHECK(expect(ctx, &s, "TYPE nothing", "+none\r\n"), "TYPE none");
    CHECK(expect(ctx, &s, "EXPIRE k 100", ":1\r\n"), "EXPIRE");
    CHECK(contains(ctx, &s, "TTL k", ":"), "TTL");
    CHECK(expect(ctx, &s, "PERSIST k", ":1\r\n"), "PERSIST");
    CHECK(expect(ctx, &s, "TTL k", ":-1\r\n"), "TTL after PERSIST is -1");
    CHECK(expect(ctx, &s, "EXPIREAT k 1", ":1\r\n"), "EXPIREAT in the past");
    CHECK(expect(ctx, &s, "GET k", "$-1\r\n"), "key removed by EXPIREAT");
    CHECK(expect(ctx, &s, "RENAME l l2", "+OK\r\n"), "RENAME");
    CHECK(expect(ctx, &s, "RENAME nosuch x", "-ERR no such key\r\n"), "RENAME missing");
    CHECK(expect(ctx, &s, "LLEN l2", ":1\r\n"), "renamed list kept its contents");
    CHECK(expect(ctx, &s, "DEL a b", ":2\r\n"), "DEL counts");
    CHECK(expect(ctx, &s, "EXISTS c fresh", ":2\r\n"), "EXISTS counts");
    CHECK(contains(ctx, &s, "KEYS *", "$"), "KEYS");
    CHECK(expect(ctx, &s, "SCAN 0 COUNT 100000 MATCH f*", "*2\r\n$1\r\n0\r\n*1\r\n$5\r\nfresh\r\n"),
          "SCAN with MATCH walks to completion in one call");
    CHECK(expect(ctx, &s, "SCAN xyz", "-ERR invalid cursor\r\n"), "SCAN rejects a bad cursor");

    /* ---- strings added in 2.1 ---- */
    CHECK(expectv(ctx, &s, "SET o 1 NX", "+OK\r\n"), "SET NX on a new key");
    CHECK(expectv(ctx, &s, "SET o 2 NX", "$-1\r\n"), "SET NX skips an existing key");
    CHECK(expectv(ctx, &s, "SET nokey 2 XX", "$-1\r\n"), "SET XX skips a missing key");
    CHECK(expectv(ctx, &s, "SET o 3 XX GET EX 100", "$1\r\n1\r\n"), "SET GET returns the old value");
    CHECK(expectv(ctx, &s, "SET o 4 KEEPTTL", "+OK\r\n"), "SET KEEPTTL");
    CHECK(expectv(ctx, &s, "TTL o", ":100\r\n"), "TTL survived KEEPTTL");
    CHECK(expectv(ctx, &s, "SET o 5", "+OK\r\n"), "plain SET");
    CHECK(expectv(ctx, &s, "TTL o", ":-1\r\n"), "plain SET clears the TTL");
    CHECK(expectv(ctx, &s, "SET o 5 NX XX", "-ERR syntax error\r\n"), "NX and XX conflict");
    CHECK(expectv(ctx, &s, "SET o 5 EX 9223372036854775807", "-ERR invalid expire time\r\n"),
          "overflowing TTL rejected");
    CHECK(expectv(ctx, &s, "EXPIRE o 9223372036854775807", "-ERR invalid expire time\r\n"),
          "overflowing EXPIRE rejected");
    CHECK(expectv(ctx, &s, "SETEX o 50 v", "+OK\r\n"), "SETEX");
    CHECK(expectv(ctx, &s, "TTL o", ":50\r\n"), "SETEX set the TTL");
    CHECK(expectv(ctx, &s, "APPEND o wxyz", ":5\r\n"), "APPEND");
    CHECK(expectv(ctx, &s, "TTL o", ":50\r\n"), "APPEND keeps the TTL");
    CHECK(expectv(ctx, &s, "STRLEN o", ":5\r\n"), "STRLEN");
    CHECK(expectv(ctx, &s, "GETDEL o", "$5\r\nvwxyz\r\n"), "GETDEL returns the value");
    CHECK(expectv(ctx, &s, "GETDEL o", "$-1\r\n"), "GETDEL removed it");
    CHECK(expectv(ctx, &s, "MSET p 1 q 2", "+OK\r\n"), "MSET");
    CHECK(expectv(ctx, &s, "MGET p nokey q", "*3\r\n$1\r\n1\r\n$-1\r\n$1\r\n2\r\n"), "MGET");
    CHECK(expectv(ctx, &s, "DECR p", ":0\r\n"), "DECR");
    CHECK(expectv(ctx, &s, "DECRBY p 5", ":-5\r\n"), "DECRBY");
    CHECK(expectv(ctx, &s, "SET big 9223372036854775807", "+OK\r\n"), "SET INT64_MAX");
    CHECK(expectv(ctx, &s, "INCR big", "-ERR increment or decrement would overflow\r\n"),
          "INCR refuses to overflow");
    CHECK(expectv(ctx, &s, "UNLINK p q big", ":3\r\n"), "UNLINK");

    /* ---- list / hash / set helpers ---- */
    CHECK(expectv(ctx, &s, "RPUSH li a b c", ":3\r\n"), "RPUSH");
    CHECK(expectv(ctx, &s, "LINDEX li -1", "$1\r\nc\r\n"), "LINDEX from the end");
    CHECK(expectv(ctx, &s, "LINDEX li 3", "$-1\r\n"), "LINDEX out of range");
    CHECK(expectv(ctx, &s, "HSET hh f v", ":1\r\n"), "HSET");
    CHECK(expectv(ctx, &s, "HEXISTS hh f", ":1\r\n"), "HEXISTS");
    CHECK(expectv(ctx, &s, "HKEYS hh", "*1\r\n$1\r\nf\r\n"), "HKEYS");
    CHECK(expectv(ctx, &s, "HVALS hh", "*1\r\n$1\r\nv\r\n"), "HVALS");
    CHECK(expectv(ctx, &s, "HMGET hh f g", "*2\r\n$1\r\nv\r\n$-1\r\n"), "HMGET");
    CHECK(expectv(ctx, &s, "HINCRBY hh n 7", ":7\r\n"), "HINCRBY creates the field");
    CHECK(expectv(ctx, &s, "HINCRBY hh n -9", ":-2\r\n"), "HINCRBY adds");
    CHECK(expectv(ctx, &s, "HINCRBY hh f 1", "-ERR hash value is not an integer\r\n"),
          "HINCRBY on text");
    CHECK(expectv(ctx, &s, "SADD s1 a b", ":2\r\n"), "SADD s1");
    CHECK(expectv(ctx, &s, "SADD s2 b c", ":2\r\n"), "SADD s2");
    CHECK(expectv(ctx, &s, "SINTER s1 s2", "*1\r\n$1\r\nb\r\n"), "SINTER");
    CHECK(expectv(ctx, &s, "SDIFF s1 s2", "*1\r\n$1\r\na\r\n"), "SDIFF");
    CHECK(expectv(ctx, &s, "SUNION s1 s2 nokey",
                  "*3\r\n$1\r\na\r\n$1\r\nb\r\n$1\r\nc\r\n"), "SUNION");
    CHECK(expectv(ctx, &s, "SINTER s1 li",
                  "-WRONGTYPE Operation against a key holding the wrong kind of value\r\n"),
          "SINTER type check");

    /* ---- sorted sets ---- */
    CHECK(expectv(ctx, &s, "ZADD z 10 ann 20 bob 15 cat", ":3\r\n"), "ZADD");
    CHECK(expectv(ctx, &s, "ZADD z CH 25 ann 1 dan", ":2\r\n"), "ZADD CH counts changes");
    CHECK(expectv(ctx, &s, "ZADD z NX 99 ann", ":0\r\n"), "ZADD NX");
    CHECK(expectv(ctx, &s, "ZADD z XX 99 nobody", ":0\r\n"), "ZADD XX");
    CHECK(expectv(ctx, &s, "ZADD z 1 ok nan bad", "-ERR value is not a valid float\r\n"),
          "ZADD rejects NaN");
    CHECK(expectv(ctx, &s, "ZCARD z", ":4\r\n"), "a rejected ZADD wrote nothing");
    CHECK(expectv(ctx, &s, "TYPE z", "+zset\r\n"), "TYPE zset");
    CHECK(expectv(ctx, &s, "ZSCORE z ann", "$2\r\n25\r\n"), "ZSCORE");
    CHECK(expectv(ctx, &s, "ZINCRBY z 0.5 dan", "$3\r\n1.5\r\n"), "ZINCRBY");
    CHECK(expectv(ctx, &s, "ZRANK z dan", ":0\r\n"), "ZRANK");
    CHECK(expectv(ctx, &s, "ZREVRANK z ann", ":0\r\n"), "ZREVRANK");
    CHECK(expectv(ctx, &s, "ZRANK z nobody", "$-1\r\n"), "ZRANK missing");
    CHECK(expectv(ctx, &s, "ZREVRANGE z 0 1 WITHSCORES",
                  "*4\r\n$3\r\nann\r\n$2\r\n25\r\n$3\r\nbob\r\n$2\r\n20\r\n"), "leaderboard");
    CHECK(expectv(ctx, &s, "ZRANGE z 0 0", "*1\r\n$3\r\ndan\r\n"), "ZRANGE");
    CHECK(expectv(ctx, &s, "ZRANGEBYSCORE z (15 +inf", "*2\r\n$3\r\nbob\r\n$3\r\nann\r\n"),
          "ZRANGEBYSCORE exclusive");
    CHECK(expectv(ctx, &s, "ZREVRANGEBYSCORE z +inf -inf LIMIT 1 2",
                  "*2\r\n$3\r\nbob\r\n$3\r\ncat\r\n"), "ZREVRANGEBYSCORE LIMIT");
    CHECK(expectv(ctx, &s, "ZCOUNT z 15 20", ":2\r\n"), "ZCOUNT");
    CHECK(expectv(ctx, &s, "ZPOPMAX z", "*2\r\n$3\r\nann\r\n$2\r\n25\r\n"), "ZPOPMAX");
    CHECK(expectv(ctx, &s, "ZPOPMIN z 9",
                  "*6\r\n$3\r\ndan\r\n$3\r\n1.5\r\n$3\r\ncat\r\n$2\r\n15\r\n$3\r\nbob\r\n$2\r\n20\r\n"),
          "ZPOPMIN count");
    CHECK(expectv(ctx, &s, "EXISTS z", ":0\r\n"), "an emptied zset is removed");
    CHECK(expectv(ctx, &s, "ZADD li 1 x",
                  "-WRONGTYPE Operation against a key holding the wrong kind of value\r\n"),
          "ZADD type check");

    /* ---- EXEC: read-only batches stay out of the log; writers are isolated ---- */
    {
        size_t before = superdb_log_size(db);
        hammer_t a, b;
        sdb_thread_t t;
        expectv(ctx, &s, "MULTI", "+OK\r\n");
        expectv(ctx, &s, "DBSIZE", "+QUEUED\r\n");
        free(R(ctx, &s, "EXEC", NULL));
        CHECK(superdb_log_size(db) == before, "read-only EXEC writes nothing");
        a.ctx = b.ctx = ctx; a.bad = b.bad = 0;
        CHECK(sdb_thread_start(&t, hammer, &a) == 0, "start second client");
        hammer(&b);
        sdb_thread_join(&t);
        CHECK(a.bad == 0 && b.bad == 0, "concurrent EXECs never interleave");
        CHECK(expectv(ctx, &s, "GET hammer", "$4\r\n1200\r\n"), "no increment lost");
    }

    /* ---- admin ---- */
    CHECK(contains(ctx, &s, "INFO", "superdb_version:2.3.0"), "INFO has version");
    CHECK(contains(ctx, &s, "INFO", "keys:"), "INFO has keys");
    CHECK(contains(ctx, &s, "INFO", "cmdstat_get:calls="), "INFO has command stats");
    CHECK(contains(ctx, &s, "COMMAND", "*"), "COMMAND lists commands");

    /* ---- MULTI / EXEC / DISCARD ---- */
    CHECK(expect(ctx, &s, "EXEC", "-ERR EXEC without MULTI\r\n"), "EXEC without MULTI");
    CHECK(expect(ctx, &s, "DISCARD", "-ERR DISCARD without MULTI\r\n"), "DISCARD without MULTI");
    CHECK(expect(ctx, &s, "MULTI", "+OK\r\n"), "MULTI");
    CHECK(expect(ctx, &s, "MULTI", "-ERR MULTI calls can not be nested\r\n"), "nested MULTI rejected");
    r = R(ctx, &s, "SET m1 1", &queued);
    CHECK(queued == 1 && strcmp(r, "+QUEUED\r\n") == 0, "commands are queued inside MULTI");
    free(r);
    r = R(ctx, &s, "INCR m1", &queued);
    CHECK(queued == 1, "second command queued");
    free(r);
    CHECK(expect(ctx, &s, "EXEC", "*2\r\n+OK\r\n:2\r\n"), "EXEC runs the queue in order");
    CHECK(expect(ctx, &s, "GET m1", "$1\r\n2\r\n"), "EXEC effects visible");
    CHECK(expect(ctx, &s, "MULTI", "+OK\r\n"), "MULTI again");
    R(ctx, &s, "SET z 1", NULL);
    CHECK(expect(ctx, &s, "DISCARD", "+OK\r\n"), "DISCARD");
    CHECK(expect(ctx, &s, "GET z", "$-1\r\n"), "discarded commands never ran");

    /* ---- SYNCLOG (replica protocol) ---- */
    {
        uint64_t gen = superdb_log_gen(db);
        char req[128];
        snprintf(req, sizeof req, "SYNCLOG %llu 4 1000", (unsigned long long)gen);
        char stale[128];
        char *sr;
        snprintf(stale, sizeof stale, "SYNCLOG %llu 4 1000", (unsigned long long)(gen + 1));
        CHECK(contains(ctx, &s, req, "*3\r\n"), "SYNCLOG with a matching generation returns data");
        sr = R(ctx, &s, stale, NULL);
        CHECK(sr && strstr(sr, "$-1\r\n") != NULL && strstr(sr, "*3\r\n") == sr,
              "SYNCLOG with a stale generation sends nil");
        free(sr);
        snprintf(stale, sizeof stale, "SYNCLOG %llu 999999999 10", (unsigned long long)gen);
        sr = R(ctx, &s, stale, NULL);
        CHECK(sr && strstr(sr, "-ERR") != NULL, "SYNCLOG past the end is refused");
        free(sr);
    }

    /* ---- BACKUP ---- */
    CHECK(expect(ctx, &s, "BACKUP test_cmd_backup.sdb", "+OK\r\n"), "BACKUP writes a snapshot");
    {
        superdb_t *bk = superdb_open("test_cmd_backup.sdb", NULL);
        char *v;
        CHECK(bk != NULL, "backup opens as a database");
        v = superdb_get_str(bk, "fresh");
        CHECK(v && strcmp(v, "1") == 0, "backup holds the data");
        superdb_free(v);
        superdb_close(bk);
        remove("test_cmd_backup.sdb");
    }

    /* ---- Pub/Sub ---- */
    {
        sdb_session_t sub, pub;
        sbuf_t inbox;
        sb_init(&inbox);
        sdb_session_init(&sub, ctx);
        sdb_session_init(&pub, ctx);
        CHECK(contains(ctx, &pub, "SUBSCRIBE ch", "-ERR Pub/Sub is not available"), "SUBSCRIBE needs a push transport");
        sdb_session_set_push(&sub, push_collect, &inbox);
        CHECK(expectv(ctx, &sub, "SUBSCRIBE news sport",
                      "*3\r\n$9\r\nsubscribe\r\n$4\r\nnews\r\n:1\r\n*3\r\n$9\r\nsubscribe\r\n$5\r\nsport\r\n:2\r\n"), "SUBSCRIBE");
        CHECK(expectv(ctx, &sub, "PSUBSCRIBE n*", "*3\r\n$10\r\npsubscribe\r\n$2\r\nn*\r\n:3\r\n"), "PSUBSCRIBE");
        CHECK(sdb_session_subscribed(&sub) == 1, "session is in Pub/Sub mode");
        CHECK(contains(ctx, &sub, "GET k2", "-ERR Can't execute 'get'"), "only Pub/Sub commands while subscribed");
        CHECK(expectv(ctx, &sub, "PING", "*2\r\n$4\r\npong\r\n$0\r\n\r\n"), "PING in Pub/Sub mode");
        CHECK(expectv(ctx, &pub, "PUBLISH news hi", ":2\r\n"), "PUBLISH reaches channel and pattern");
        CHECK(pushed_is(&inbox, "*3\r\n$7\r\nmessage\r\n$4\r\nnews\r\n$2\r\nhi\r\n"
                                "*4\r\n$8\r\npmessage\r\n$2\r\nn*\r\n$4\r\nnews\r\n$2\r\nhi\r\n"), "message and pmessage delivered");
        CHECK(expectv(ctx, &pub, "PUBLISH other x", ":0\r\n"), "PUBLISH with no subscribers");
        CHECK(pushed_is(&inbox, ""), "nothing delivered for other channels");
        CHECK(expectv(ctx, &pub, "PUBSUB CHANNELS", "*2\r\n$4\r\nnews\r\n$5\r\nsport\r\n"), "PUBSUB CHANNELS");
        CHECK(expectv(ctx, &pub, "PUBSUB CHANNELS s*", "*1\r\n$5\r\nsport\r\n"), "PUBSUB CHANNELS pattern");
        CHECK(expectv(ctx, &pub, "PUBSUB NUMSUB news zz", "*4\r\n$4\r\nnews\r\n:1\r\n$2\r\nzz\r\n:0\r\n"), "PUBSUB NUMSUB");
        CHECK(expectv(ctx, &pub, "PUBSUB NUMPAT", ":1\r\n"), "PUBSUB NUMPAT");
        CHECK(expectv(ctx, &sub, "UNSUBSCRIBE news", "*3\r\n$11\r\nunsubscribe\r\n$4\r\nnews\r\n:2\r\n"), "UNSUBSCRIBE one");
        CHECK(expectv(ctx, &sub, "PUNSUBSCRIBE", "*3\r\n$12\r\npunsubscribe\r\n$2\r\nn*\r\n:1\r\n"), "PUNSUBSCRIBE all");
        CHECK(expectv(ctx, &pub, "PUBLISH news again", ":0\r\n"), "unsubscribed channel gets nothing");
        CHECK(expectv(ctx, &sub, "UNSUBSCRIBE", "*3\r\n$11\r\nunsubscribe\r\n$5\r\nsport\r\n:0\r\n"), "UNSUBSCRIBE all");
        CHECK(expectv(ctx, &sub, "UNSUBSCRIBE", "*3\r\n$11\r\nunsubscribe\r\n$-1\r\n:0\r\n"), "UNSUBSCRIBE with nothing left");
        CHECK(sdb_session_subscribed(&sub) == 0, "back to normal mode");
        CHECK(expectv(ctx, &sub, "PING", "+PONG\r\n"), "normal commands work again");
        CHECK(expectv(ctx, &sub, "SUBSCRIBE gone", "*3\r\n$9\r\nsubscribe\r\n$4\r\ngone\r\n:1\r\n"), "resubscribe");
        sdb_session_free(&sub);           /* drops its subscriptions */
        CHECK(expectv(ctx, &pub, "PUBLISH gone x", ":0\r\n"), "freed session no longer receives");
        sdb_session_free(&pub);
        sb_free(&inbox);
    }

    /* ---- 2.3 commands ---- */
    CHECK(expectv(ctx, &s, "SADD ns a b c", ":3\r\n"), "SADD for 2.3 tests");
    CHECK(expectv(ctx, &s, "SADD nt b c d", ":3\r\n"), "SADD second set");
    CHECK(expectv(ctx, &s, "SMISMEMBER ns a x c", "*3\r\n:1\r\n:0\r\n:1\r\n"), "SMISMEMBER");
    CHECK(expectv(ctx, &s, "SMISMEMBER nomissing a", "*1\r\n:0\r\n"), "SMISMEMBER on a missing key");
    CHECK(expectv(ctx, &s, "SINTERCARD 2 ns nt", ":2\r\n"), "SINTERCARD");
    CHECK(expectv(ctx, &s, "SINTERCARD 2 ns nt LIMIT 1", ":1\r\n"), "SINTERCARD LIMIT");
    CHECK(contains(ctx, &s, "SINTERCARD 3 ns nt", "-ERR"), "SINTERCARD numkeys too large");
    CHECK(expectv(ctx, &s, "RPUSH nl a b c 1 2 3 c c", ":8\r\n"), "RPUSH for LPOS");
    CHECK(expectv(ctx, &s, "LPOS nl c", ":2\r\n"), "LPOS first match");
    CHECK(expectv(ctx, &s, "LPOS nl c RANK 2", ":6\r\n"), "LPOS RANK 2");
    CHECK(expectv(ctx, &s, "LPOS nl c RANK -1", ":7\r\n"), "LPOS negative RANK");
    CHECK(expectv(ctx, &s, "LPOS nl c COUNT 0", "*3\r\n:2\r\n:6\r\n:7\r\n"), "LPOS COUNT 0 = all");
    CHECK(expectv(ctx, &s, "LPOS nl c COUNT 2 RANK -1", "*2\r\n:7\r\n:6\r\n"), "LPOS COUNT from the tail");
    CHECK(expectv(ctx, &s, "LPOS nl c MAXLEN 2", "$-1\r\n"), "LPOS MAXLEN");
    CHECK(expectv(ctx, &s, "LPOS nl zz COUNT 1", "*0\r\n"), "LPOS no match with COUNT");
    CHECK(contains(ctx, &s, "LPOS nl c RANK 0", "-ERR RANK"), "LPOS RANK 0 is an error");
    CHECK(expectv(ctx, &s, "HSET nh f1 v1", ":1\r\n"), "HSET for HRANDFIELD");
    CHECK(expectv(ctx, &s, "HRANDFIELD nh", "$2\r\nf1\r\n"), "HRANDFIELD single");
    CHECK(expectv(ctx, &s, "HRANDFIELD nh 5 WITHVALUES", "*2\r\n$2\r\nf1\r\n$2\r\nv1\r\n"), "HRANDFIELD WITHVALUES caps at size");
    CHECK(expectv(ctx, &s, "HRANDFIELD nh -3", "*3\r\n$2\r\nf1\r\n$2\r\nf1\r\n$2\r\nf1\r\n"), "HRANDFIELD negative count repeats");
    CHECK(expectv(ctx, &s, "HRANDFIELD nohash", "$-1\r\n"), "HRANDFIELD missing key");
    CHECK(expectv(ctx, &s, "ZADD nz 1.5 m", ":1\r\n"), "ZADD for ZRANDMEMBER");
    CHECK(expectv(ctx, &s, "ZRANDMEMBER nz 1 WITHSCORES", "*2\r\n$1\r\nm\r\n$3\r\n1.5\r\n"), "ZRANDMEMBER WITHSCORES");
    CHECK(expectv(ctx, &s, "ZRANDMEMBER nozset 2", "*0\r\n"), "ZRANDMEMBER missing key");
    CHECK(expectv(ctx, &s, "SET ek v", "+OK\r\n"), "SET for EXPIRE options");
    CHECK(expectv(ctx, &s, "EXPIRE ek 100 XX", ":0\r\n"), "EXPIRE XX skips a key without TTL");
    CHECK(expectv(ctx, &s, "EXPIRE ek 100 NX", ":1\r\n"), "EXPIRE NX sets a first TTL");
    CHECK(expectv(ctx, &s, "EXPIRE ek 200 NX", ":0\r\n"), "EXPIRE NX skips a key with TTL");
    CHECK(expectv(ctx, &s, "EXPIRE ek 50 GT", ":0\r\n"), "EXPIRE GT skips a shorter TTL");
    CHECK(expectv(ctx, &s, "EXPIRE ek 200 GT", ":1\r\n"), "EXPIRE GT extends");
    CHECK(expectv(ctx, &s, "EXPIRE ek 300 LT", ":0\r\n"), "EXPIRE LT skips a longer TTL");
    CHECK(expectv(ctx, &s, "PEXPIRE ek 50000 LT", ":1\r\n"), "PEXPIRE LT shortens");
    CHECK(contains(ctx, &s, "EXPIRE ek 10 SOON", "-ERR"), "EXPIRE bad option");
    CHECK(expectv(ctx, &s, "EXPIRE nokey 10 NX", ":0\r\n"), "EXPIRE option on a missing key");

    /* ---- BGREWRITEAOF / COMPACT ---- */
    r = R(ctx, &s, "BGREWRITEAOF", NULL);
    CHECK(r && strncmp(r, "+Background", 11) == 0, "BGREWRITEAOF starts a background rewrite");
    free(r);
    CHECK(expect(ctx, &s, "COMPACT", "+OK\r\n"), "COMPACT waits for it and rewrites");

    /* ---- slowlog (threshold 0 logs everything) ---- */
    {
        sdb_ctx_t *slow = sdb_ctx_new(db, NULL, 0);
        sdb_session_t ss;
        CHECK(slow != NULL, "slowlog context");
        sdb_session_init(&ss, slow);
        R(slow, &ss, "PING", NULL);
        R(slow, &ss, "GET k2", NULL);
        /* PING and GET were logged; the LEN reply is computed before its own entry */
        CHECK(expect(slow, &ss, "SLOWLOG LEN", ":2\r\n"), "SLOWLOG records slow commands");
        CHECK(contains(slow, &ss, "SLOWLOG GET 2", "*2\r\n"), "SLOWLOG GET returns entries");
        CHECK(expect(slow, &ss, "SLOWLOG RESET", "+OK\r\n"), "SLOWLOG RESET");
        sdb_session_free(&ss);
        sdb_ctx_free(slow);
    }

    /* ---- authentication ---- */
    {
        sdb_ctx_t *authctx = sdb_ctx_new(db, "s3cret", -1);
        sdb_session_t as;
        CHECK(authctx != NULL, "auth context");
        sdb_session_init(&as, authctx);
        CHECK(expect(authctx, &as, "GET fresh", "-NOAUTH Authentication required.\r\n"),
              "commands need AUTH first");
        CHECK(expect(authctx, &as, "PING", "-NOAUTH Authentication required.\r\n"), "PING needs AUTH too");
        CHECK(expect(authctx, &as, "AUTH nope", "-WRONGPASS invalid password\r\n"), "wrong password");
        CHECK(expect(authctx, &as, "AUTH s3cret", "+OK\r\n"), "right password");
        CHECK(expect(authctx, &as, "GET fresh", "$1\r\n1\r\n"), "authenticated session works");
        sdb_session_free(&as);
        sdb_ctx_free(authctx);
    }

    /* ---- read-only replica ---- */
    {
        sdb_ctx_t *ro = sdb_ctx_new(db, NULL, -1);
        sdb_session_t rs;
        sdb_ctx_set_readonly(ro, 1);
        sdb_session_init(&rs, ro);
        CHECK(expect(ro, &rs, "SET x y", "-READONLY You can't write against a read only replica.\r\n"),
              "writes rejected on a read-only replica");
        CHECK(expect(ro, &rs, "GET fresh", "$1\r\n1\r\n"), "reads allowed on a read-only replica");
        sdb_session_free(&rs);
        sdb_ctx_free(ro);
    }

    /* ---- QUIT / SHUTDOWN signalling ---- */
    {
        sbuf_t out;
        char **argv = NULL; size_t *al = NULL; int argc = 0, quit = -1; size_t consumed = 0;
        char buf[16] = "QUIT\n";
        sdb_parse_inline(buf, strlen(buf), &argv, &al, &argc, &consumed);
        sb_init(&out);
        sdb_dispatch(ctx, &s, argv, al, argc, &out, &quit);
        sdb_free_argv(argv, al, argc);
        sb_free(&out);
        CHECK(quit == 1, "QUIT asks to close the connection");
        strcpy(buf, "SHUTDOWN\n");
        sdb_parse_inline(buf, strlen(buf), &argv, &al, &argc, &consumed);
        sb_init(&out);
        sdb_dispatch(ctx, &s, argv, al, argc, &out, &quit);
        sdb_free_argv(argv, al, argc);
        sb_free(&out);
        CHECK(quit == 2 && sdb_ctx_shutdown_requested(ctx), "SHUTDOWN requests server stop");
    }

    sdb_session_free(&s);
    sdb_ctx_free(ctx);
    superdb_close(db);
    remove(path); remove("test_cmd.sdb.tmp");
    printf("\nALL COMMAND TESTS PASSED\n");
    return 0;
}
