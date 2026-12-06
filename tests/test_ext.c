/* test_ext — extended command set: strings/bits, key utilities, list rewrites,
 * hash/set/zset additions, SCAN family, CLIENT, and persistence of all of it. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "superdb.h"
#include "superdb_cmd.h"
#include "superdb_resp.h"

static int g_fail;

/* Runs one inline command; returns the malloc'd reply. */
static char *run(sdb_ctx_t *ctx, sdb_session_t *s, const char *line) {
    char buf[2048], **argv = NULL;
    size_t *al = NULL, consumed = 0;
    int argc = 0, quit = 0, q;
    sbuf_t out;
    char *r;
    snprintf(buf, sizeof buf, "%s\n", line);
    if (sdb_parse_inline(buf, strlen(buf), &argv, &al, &argc, &consumed) != 1) return NULL;
    sb_init(&out);
    q = sdb_dispatch(ctx, s, argv, al, argc, &out, &quit);
    if (!q) sdb_free_argv(argv, al, argc);
    r = (char*)malloc(out.len + 1);
    memcpy(r, out.data ? out.data : "", out.len);
    r[out.len] = 0;
    sb_free(&out);
    return r;
}

/* Like run(), but splits on spaces without SET-tail joining (RESP-client style). */
static char *runv(sdb_ctx_t *ctx, sdb_session_t *s, const char *line) {
    char buf[1024], **argv = NULL, *tok;
    const char *args[64];
    size_t lens[64], *al = NULL;
    int argc = 0, quit = 0;
    sbuf_t out;
    char *r;
    snprintf(buf, sizeof buf, "%s", line);
    for (tok = strtok(buf, " "); tok && argc < 64; tok = strtok(NULL, " ")) { args[argc] = tok; lens[argc++] = strlen(tok); }
    sdb_argv_make(args, lens, argc, &argv, &al);
    sb_init(&out);
    if (!sdb_dispatch(ctx, s, argv, al, argc, &out, &quit)) sdb_free_argv(argv, al, argc);
    r = (char*)malloc(out.len + 1);
    memcpy(r, out.data ? out.data : "", out.len);
    r[out.len] = 0;
    sb_free(&out);
    return r;
}

static void ck(sdb_ctx_t *ctx, sdb_session_t *s, const char *line, const char *want) {
    char *r = runv(ctx, s, line);
    if (!r || strcmp(r, want) != 0) {
        printf("FAIL [%s]\n   got:  ", line);
        { const char *p; for (p = r ? r : "(null)"; *p; p++) { if (*p == '\r') printf("\\r"); else if (*p == '\n') printf("\\n"); else putchar(*p); } }
        printf("\n   want: ");
        { const char *p; for (p = want; *p; p++) { if (*p == '\r') printf("\\r"); else if (*p == '\n') printf("\\n"); else putchar(*p); } }
        printf("\n");
        g_fail++;
    }
    free(r);
}

/* Reply must start with prefix (for random / order-dependent replies). */
static void ckp(sdb_ctx_t *ctx, sdb_session_t *s, const char *line, const char *prefix) {
    char *r = runv(ctx, s, line);
    if (!r || strncmp(r, prefix, strlen(prefix)) != 0) {
        printf("FAIL [%s]\n   got: %s\n   want prefix: %s\n", line, r ? r : "(null)", prefix);
        g_fail++;
    }
    free(r);
}

/* TTL-style integer reply must fall in [lo, hi]. */
static void ckr(sdb_ctx_t *ctx, sdb_session_t *s, const char *line, long lo, long hi) {
    char *r = runv(ctx, s, line);
    long v = (r && r[0] == ':') ? atol(r + 1) : -999999;
    if (v < lo || v > hi) { printf("FAIL [%s]\n   got: %s   want %ld..%ld\n", line, r ? r : "(null)", lo, hi); g_fail++; }
    free(r);
}

static int tokcmp(const void *a, const void *b) { return strcmp(*(char* const*)a, *(char* const*)b); }

/* Splits a reply on CRLF and sorts the pieces, so unordered replies compare equal. */
static char *canon(const char *r) {
    char *copy = (char*)malloc(strlen(r) + 1), *tok, *save, *out;
    char *toks[256];
    int n = 0, i;
    strcpy(copy, r);
    for (tok = copy; *tok && n < 256;) {
        char *e = strstr(tok, "\r\n");
        if (!e) { toks[n++] = tok; break; }
        *e = 0;
        toks[n++] = tok;
        tok = e + 2;
    }
    qsort(toks, (size_t)n, sizeof *toks, tokcmp);
    out = (char*)calloc(strlen(r) + n * 2 + 1, 1);
    for (i = 0; i < n; i++) { strcat(out, toks[i]); strcat(out, "|"); }
    (void)save;
    free(copy);
    return out;
}

/* Same as ck(), but the elements of the reply may come in any order. */
static void cku(sdb_ctx_t *ctx, sdb_session_t *s, const char *line, const char *want) {
    char *r = runv(ctx, s, line), *a = canon(r ? r : ""), *b = canon(want);
    if (strcmp(a, b) != 0) { printf("FAIL [%s] (unordered)\n   got:  %s\n   want: %s\n", line, a, b); g_fail++; }
    free(r); free(a); free(b);
}

static void all(sdb_ctx_t *ctx, sdb_session_t *s) {
    char *r;
    /* ---------- strings ---------- */
    ck(ctx, s, "SET s Hello_World", "+OK\r\n");
    ck(ctx, s, "GETRANGE s 0 4", "$5\r\nHello\r\n");
    ck(ctx, s, "GETRANGE s -5 -1", "$5\r\nWorld\r\n");
    ck(ctx, s, "GETRANGE s 6 100", "$5\r\nWorld\r\n");
    ck(ctx, s, "GETRANGE s 5 2", "$0\r\n\r\n");
    ck(ctx, s, "GETRANGE s 50 60", "$0\r\n\r\n");
    ck(ctx, s, "GETRANGE nokey 0 -1", "$0\r\n\r\n");
    ck(ctx, s, "SUBSTR s 0 1", "$2\r\nHe\r\n");
    ck(ctx, s, "SETRANGE s 6 Redis", ":11\r\n");
    ck(ctx, s, "GET s", "$11\r\nHello_Redis\r\n");
    ck(ctx, s, "SETRANGE pad 3 ab", ":5\r\n");
    r = runv(ctx, s, "GET pad");
    if (!r || memcmp(r, "$5\r\n\0\0\0ab\r\n", 11) != 0) { printf("FAIL: SETRANGE zero padding\n"); g_fail++; }
    free(r);
    ck(ctx, s, "SETRANGE ghost 0 x", ":1\r\n");
    {   /* an empty value on a missing key creates nothing (needs a real empty arg) */
        const char *a[4] = {"SETRANGE", "ghost2", "0", ""};
        size_t l[4] = {8, 6, 1, 0};
        char **av = NULL; size_t *al = NULL; sbuf_t out; int quit = 0;
        sdb_argv_make(a, l, 4, &av, &al);
        sb_init(&out);
        sdb_dispatch(ctx, s, av, al, 4, &out, &quit);
        sdb_free_argv(av, al, 4);
        if (out.len != 4 || memcmp(out.data, ":0\r\n", 4) != 0) { printf("FAIL: SETRANGE with empty value\n"); g_fail++; }
        sb_free(&out);
        ck(ctx, s, "EXISTS ghost2", ":0\r\n");
    }
    ck(ctx, s, "SETRANGE s -1 x", "-ERR offset is out of range\r\n");
    ck(ctx, s, "SETRANGE s 99999999999 x", "-ERR string exceeds maximum allowed size\r\n");
    ck(ctx, s, "EXPIRE s 1000", ":1\r\n");
    ck(ctx, s, "SETRANGE s 0 J", ":11\r\n");
    ckr(ctx, s, "TTL s", 990, 1000);                              /* TTL survives SETRANGE */

    ck(ctx, s, "SET f 10.5", "+OK\r\n");
    ck(ctx, s, "INCRBYFLOAT f 0.1", "$4\r\n10.6\r\n");
    ck(ctx, s, "INCRBYFLOAT f -10.6", "$1\r\n0\r\n");
    ck(ctx, s, "INCRBYFLOAT newf 3.25", "$4\r\n3.25\r\n");
    ck(ctx, s, "SET txt abc", "+OK\r\n");
    ck(ctx, s, "INCRBYFLOAT txt 1", "-ERR value is not a valid float\r\n");
    ck(ctx, s, "INCRBYFLOAT f nan", "-ERR value is not a valid float\r\n");
    ck(ctx, s, "INCRBYFLOAT f inf", "-ERR value is not a valid float\r\n");
    ck(ctx, s, "SET big 1e308", "+OK\r\n");
    ck(ctx, s, "INCRBYFLOAT big 1e308", "-ERR increment would produce NaN or Infinity\r\n");

    ck(ctx, s, "SET g val", "+OK\r\n");
    ck(ctx, s, "GETEX g PX 50000", "$3\r\nval\r\n");
    ckr(ctx, s, "PTTL g", 49000, 50000);
    ck(ctx, s, "GETEX g PERSIST", "$3\r\nval\r\n");
    ck(ctx, s, "TTL g", ":-1\r\n");
    ck(ctx, s, "GETEX g EX 0", "-ERR invalid expire time\r\n");
    ck(ctx, s, "GETEX g BOGUS 1", "-ERR syntax error\r\n");
    ck(ctx, s, "GETEX nokey EX 10", "$-1\r\n");

    ck(ctx, s, "SETBIT b 7 1", ":0\r\n");
    ck(ctx, s, "SETBIT b 7 1", ":1\r\n");
    ck(ctx, s, "GETBIT b 7", ":1\r\n");
    ck(ctx, s, "GETBIT b 6", ":0\r\n");
    ck(ctx, s, "GETBIT b 1000", ":0\r\n");
    ck(ctx, s, "GETBIT nokey 0", ":0\r\n");
    ck(ctx, s, "SETBIT b 0 1", ":0\r\n");
    ck(ctx, s, "GET b", "$1\r\n\x81\r\n");
    ck(ctx, s, "SETBIT b 7 0", ":1\r\n");
    ck(ctx, s, "SETBIT b 2 2", "-ERR bit is not an integer or out of range\r\n");
    ck(ctx, s, "SETBIT b -1 1", "-ERR bit offset is not an integer or out of range\r\n");
    ck(ctx, s, "SET bc foobar", "+OK\r\n");
    ck(ctx, s, "BITCOUNT bc", ":26\r\n");
    ck(ctx, s, "BITCOUNT bc 0 0", ":4\r\n");
    ck(ctx, s, "BITCOUNT bc 1 1", ":6\r\n");
    ck(ctx, s, "BITCOUNT bc -2 -1", ":7\r\n");
    ck(ctx, s, "BITCOUNT nokey", ":0\r\n");
    ck(ctx, s, "BITCOUNT bc 1", "-ERR syntax error\r\n");

    /* ---------- keys ---------- */
    ck(ctx, s, "EXPIRETIME nokey", ":-2\r\n");
    ck(ctx, s, "EXPIRETIME txt", ":-1\r\n");
    ck(ctx, s, "SET e 1", "+OK\r\n");
    ck(ctx, s, "EXPIREAT e 4102444800", ":1\r\n");
    ck(ctx, s, "EXPIRETIME e", ":4102444800\r\n");
    ck(ctx, s, "PEXPIRETIME e", ":4102444800000\r\n");
    ckp(ctx, s, "TIME", "*2\r\n$10\r\n");
    ck(ctx, s, "SELECT 0", "+OK\r\n");
    ckp(ctx, s, "SELECT 1", "-ERR DB index");
    ck(ctx, s, "TOUCH txt nokey s", ":2\r\n");

    ck(ctx, s, "FLUSHALL", "+OK\r\n");
    ck(ctx, s, "RANDOMKEY", "$-1\r\n");
    ck(ctx, s, "SET only k1", "+OK\r\n");
    ck(ctx, s, "RANDOMKEY", "$4\r\nonly\r\n");
    ck(ctx, s, "SET s1 str", "+OK\r\n");

    /* COPY across every type, TTL carried */
    ck(ctx, s, "SET cs v", "+OK\r\n");
    ck(ctx, s, "EXPIRE cs 500", ":1\r\n");
    ck(ctx, s, "RPUSH cl a b c", ":3\r\n");
    ck(ctx, s, "HSET ch f1 v1 f2 v2", ":2\r\n");
    ck(ctx, s, "SADD cset x y", ":2\r\n");
    ck(ctx, s, "ZADD cz 1 one 2 two", ":2\r\n");
    ck(ctx, s, "COPY cs cs2", ":1\r\n");
    ck(ctx, s, "GET cs2", "$1\r\nv\r\n");
    ckr(ctx, s, "TTL cs2", 490, 500);
    ck(ctx, s, "COPY cl cl2", ":1\r\n");
    ck(ctx, s, "LRANGE cl2 0 -1", "*3\r\n$1\r\na\r\n$1\r\nb\r\n$1\r\nc\r\n");
    ck(ctx, s, "COPY ch ch2", ":1\r\n");
    ck(ctx, s, "HGET ch2 f2", "$2\r\nv2\r\n");
    ck(ctx, s, "COPY cset cset2", ":1\r\n");
    ck(ctx, s, "SCARD cset2", ":2\r\n");
    ck(ctx, s, "COPY cz cz2", ":1\r\n");
    ck(ctx, s, "ZRANGE cz2 0 -1 WITHSCORES", "*4\r\n$3\r\none\r\n$1\r\n1\r\n$3\r\ntwo\r\n$1\r\n2\r\n");
    ck(ctx, s, "COPY cs cl", ":0\r\n");
    ck(ctx, s, "COPY cs cl REPLACE", ":1\r\n");
    ck(ctx, s, "TYPE cl", "+string\r\n");
    ck(ctx, s, "COPY nokey x", ":0\r\n");
    ck(ctx, s, "COPY cs cs", "-ERR source and destination objects are the same\r\n");

    /* ---------- lists ---------- */
    ck(ctx, s, "DEL L", ":0\r\n");
    ck(ctx, s, "RPUSH L a b c d e", ":5\r\n");
    ck(ctx, s, "LSET L 1 B", "+OK\r\n");
    ck(ctx, s, "LSET L -1 E", "+OK\r\n");
    ck(ctx, s, "LRANGE L 0 -1", "*5\r\n$1\r\na\r\n$1\r\nB\r\n$1\r\nc\r\n$1\r\nd\r\n$1\r\nE\r\n");
    ck(ctx, s, "LSET L 9 x", "-ERR index out of range\r\n");
    ck(ctx, s, "LSET nolist 0 x", "-ERR no such key\r\n");
    ck(ctx, s, "LTRIM L 1 -2", "+OK\r\n");
    ck(ctx, s, "LRANGE L 0 -1", "*3\r\n$1\r\nB\r\n$1\r\nc\r\n$1\r\nd\r\n");
    ck(ctx, s, "LTRIM L 5 9", "+OK\r\n");
    ck(ctx, s, "EXISTS L", ":0\r\n");
    ck(ctx, s, "LTRIM nolist 0 1", "+OK\r\n");
    ck(ctx, s, "RPUSH R x y x z x", ":5\r\n");
    ck(ctx, s, "LREM R 2 x", ":2\r\n");
    ck(ctx, s, "LRANGE R 0 -1", "*3\r\n$1\r\ny\r\n$1\r\nz\r\n$1\r\nx\r\n");
    ck(ctx, s, "LREM R -1 x", ":1\r\n");
    ck(ctx, s, "LREM R 0 nothere", ":0\r\n");
    ck(ctx, s, "LREM R 0 y", ":1\r\n");
    ck(ctx, s, "LREM R 0 z", ":1\r\n");
    ck(ctx, s, "EXISTS R", ":0\r\n");
    ck(ctx, s, "RPUSH I a c", ":2\r\n");
    ck(ctx, s, "LINSERT I BEFORE c b", ":3\r\n");
    ck(ctx, s, "LINSERT I AFTER c d", ":4\r\n");
    ck(ctx, s, "LRANGE I 0 -1", "*4\r\n$1\r\na\r\n$1\r\nb\r\n$1\r\nc\r\n$1\r\nd\r\n");
    ck(ctx, s, "LINSERT I BEFORE zz q", ":-1\r\n");
    ck(ctx, s, "LINSERT nolist BEFORE a q", ":0\r\n");
    ck(ctx, s, "LINSERT I SIDEWAYS a q", "-ERR syntax error\r\n");
    ck(ctx, s, "EXPIRE I 300", ":1\r\n");
    ck(ctx, s, "LREM I 1 a", ":1\r\n");
    ckr(ctx, s, "TTL I", 290, 300);                              /* TTL survives a rewrite */
    ck(ctx, s, "LPUSHX nolist a", ":0\r\n");
    ck(ctx, s, "RPUSHX I e", ":4\r\n");
    ck(ctx, s, "LPUSHX I a", ":5\r\n");
    ckp(ctx, s, "LPUSHX s1 a", "-WRONGTYPE");
    ck(ctx, s, "RPUSH P 1 2 3 4 5", ":5\r\n");
    ck(ctx, s, "LPOP P 2", "*2\r\n$1\r\n1\r\n$1\r\n2\r\n");
    ck(ctx, s, "RPOP P 9", "*3\r\n$1\r\n5\r\n$1\r\n4\r\n$1\r\n3\r\n");
    ck(ctx, s, "LPOP P 1", "$-1\r\n");
    ck(ctx, s, "RPUSH Q a b c", ":3\r\n");
    ck(ctx, s, "RPOPLPUSH Q Q2", "$1\r\nc\r\n");
    ck(ctx, s, "LRANGE Q2 0 -1", "*1\r\n$1\r\nc\r\n");
    ck(ctx, s, "RPOPLPUSH Q Q", "$1\r\nb\r\n");
    ck(ctx, s, "LRANGE Q 0 -1", "*2\r\n$1\r\nb\r\n$1\r\na\r\n");
    ck(ctx, s, "LMOVE Q Q2 LEFT RIGHT", "$1\r\nb\r\n");
    ck(ctx, s, "LRANGE Q2 0 -1", "*2\r\n$1\r\nc\r\n$1\r\nb\r\n");
    ck(ctx, s, "LMOVE Q Q2 UP DOWN", "-ERR syntax error\r\n");
    ck(ctx, s, "LMOVE nolist Q2 LEFT LEFT", "$-1\r\n");
    ckp(ctx, s, "LMOVE Q cs LEFT LEFT", "-WRONGTYPE");

    /* ---------- hashes ---------- */
    ck(ctx, s, "HSETNX H f v", ":1\r\n");
    ck(ctx, s, "HSETNX H f other", ":0\r\n");
    ck(ctx, s, "HGET H f", "$1\r\nv\r\n");
    ck(ctx, s, "HMSET H a 1 b 2", "+OK\r\n");
    ck(ctx, s, "HLEN H", ":3\r\n");
    ck(ctx, s, "HMSET H a", "-ERR wrong number of arguments for 'hmset' command\r\n");
    ck(ctx, s, "HSTRLEN H a", ":1\r\n");
    ck(ctx, s, "HSTRLEN H nope", ":0\r\n");
    ck(ctx, s, "HINCRBYFLOAT H a 1.5", "$3\r\n2.5\r\n");
    ck(ctx, s, "HINCRBYFLOAT H fresh 0.25", "$4\r\n0.25\r\n");
    ck(ctx, s, "HINCRBYFLOAT H f 1", "-ERR hash value is not a float\r\n");
    ckp(ctx, s, "HSETNX s1 a b", "-WRONGTYPE");

    /* ---------- sets ---------- */
    ck(ctx, s, "SADD A 1 2 3 4", ":4\r\n");
    ck(ctx, s, "SADD B 3 4 5", ":3\r\n");
    ck(ctx, s, "SINTERSTORE D A B", ":2\r\n");
    cku(ctx, s, "SMEMBERS D", "*2\r\n$1\r\n3\r\n$1\r\n4\r\n");
    ck(ctx, s, "SUNIONSTORE D A B", ":5\r\n");
    ck(ctx, s, "SCARD D", ":5\r\n");
    ck(ctx, s, "SDIFFSTORE D A B", ":2\r\n");
    cku(ctx, s, "SMEMBERS D", "*2\r\n$1\r\n1\r\n$1\r\n2\r\n");
    ck(ctx, s, "SINTERSTORE D A nokey", ":0\r\n");
    ck(ctx, s, "EXISTS D", ":0\r\n");
    ck(ctx, s, "SDIFFSTORE A A B", ":2\r\n");                  /* destination may be a source */
    cku(ctx, s, "SMEMBERS A", "*2\r\n$1\r\n1\r\n$1\r\n2\r\n");
    ckp(ctx, s, "SUNIONSTORE D A s1", "-WRONGTYPE");
    ck(ctx, s, "SMOVE A B 1", ":1\r\n");
    ck(ctx, s, "SISMEMBER B 1", ":1\r\n");
    ck(ctx, s, "SISMEMBER A 1", ":0\r\n");
    ck(ctx, s, "SMOVE A B 1", ":0\r\n");
    ck(ctx, s, "SMOVE A A 2", ":1\r\n");
    ckp(ctx, s, "SMOVE A s1 2", "-WRONGTYPE");
    ck(ctx, s, "SADD P1 a b c d e f", ":6\r\n");
    ckp(ctx, s, "SPOP P1", "$1\r\n");
    ck(ctx, s, "SCARD P1", ":5\r\n");
    ckp(ctx, s, "SPOP P1 3", "*3\r\n");
    ck(ctx, s, "SCARD P1", ":2\r\n");
    ckp(ctx, s, "SPOP P1 10", "*2\r\n");
    ck(ctx, s, "EXISTS P1", ":0\r\n");
    ck(ctx, s, "SPOP P1", "$-1\r\n");
    ck(ctx, s, "SADD P2 a b c", ":3\r\n");
    ckp(ctx, s, "SRANDMEMBER P2", "$1\r\n");
    ckp(ctx, s, "SRANDMEMBER P2 2", "*2\r\n");
    ckp(ctx, s, "SRANDMEMBER P2 10", "*3\r\n");
    ckp(ctx, s, "SRANDMEMBER P2 -7", "*7\r\n");
    ck(ctx, s, "SCARD P2", ":3\r\n");
    ck(ctx, s, "SRANDMEMBER nokey", "$-1\r\n");

    /* ---------- sorted sets ---------- */
    ck(ctx, s, "ZADD Z 1 a 2 b 3 c 4 d 5 e", ":5\r\n");
    ck(ctx, s, "ZMSCORE Z a nope e", "*3\r\n$1\r\n1\r\n$-1\r\n$1\r\n5\r\n");
    ck(ctx, s, "ZREMRANGEBYRANK Z 0 1", ":2\r\n");
    ck(ctx, s, "ZRANGE Z 0 -1", "*3\r\n$1\r\nc\r\n$1\r\nd\r\n$1\r\ne\r\n");
    ck(ctx, s, "ZREMRANGEBYSCORE Z (3 4", ":1\r\n");
    ck(ctx, s, "ZRANGE Z 0 -1", "*2\r\n$1\r\nc\r\n$1\r\ne\r\n");
    ck(ctx, s, "ZREMRANGEBYSCORE Z -inf +inf", ":2\r\n");
    ck(ctx, s, "EXISTS Z", ":0\r\n");
    ck(ctx, s, "ZADD Z1 1 a 2 b 3 c", ":3\r\n");
    ck(ctx, s, "ZADD Z2 10 b 20 c 30 d", ":3\r\n");
    ck(ctx, s, "ZUNIONSTORE ZU 2 Z1 Z2", ":4\r\n");
    ck(ctx, s, "ZRANGE ZU 0 -1 WITHSCORES", "*8\r\n$1\r\na\r\n$1\r\n1\r\n$1\r\nb\r\n$2\r\n12\r\n$1\r\nc\r\n$2\r\n23\r\n$1\r\nd\r\n$2\r\n30\r\n");
    ck(ctx, s, "ZINTERSTORE ZI 2 Z1 Z2 WEIGHTS 2 1", ":2\r\n");
    ck(ctx, s, "ZRANGE ZI 0 -1 WITHSCORES", "*4\r\n$1\r\nb\r\n$2\r\n14\r\n$1\r\nc\r\n$2\r\n26\r\n");
    ck(ctx, s, "ZINTERSTORE ZI 2 Z1 Z2 AGGREGATE MAX", ":2\r\n");
    ck(ctx, s, "ZRANGE ZI 0 -1 WITHSCORES", "*4\r\n$1\r\nb\r\n$2\r\n10\r\n$1\r\nc\r\n$2\r\n20\r\n");
    ck(ctx, s, "ZUNIONSTORE ZU 2 Z1 Z2 AGGREGATE MIN", ":4\r\n");
    ck(ctx, s, "ZSCORE ZU b", "$1\r\n2\r\n");
    ck(ctx, s, "ZINTERSTORE ZI 2 Z1 nokey", ":0\r\n");
    ck(ctx, s, "EXISTS ZI", ":0\r\n");
    ck(ctx, s, "ZUNIONSTORE Z1 1 Z1", ":3\r\n");                /* destination may be a source */
    ck(ctx, s, "ZUNIONSTORE ZU 3 Z1 Z2", "-ERR at least 1 input key is needed, and numkeys must match the keys given\r\n");
    ck(ctx, s, "ZUNIONSTORE ZU 1 Z1 WEIGHTS", "-ERR syntax error\r\n");
    ckp(ctx, s, "ZUNIONSTORE ZU 1 s1", "-WRONGTYPE");

    /* ---------- SCAN family ---------- */
    ck(ctx, s, "SADD SS apple apricot banana", ":3\r\n");
    cku(ctx, s, "SSCAN SS 0", "*2\r\n$1\r\n0\r\n*3\r\n$5\r\napple\r\n$7\r\napricot\r\n$6\r\nbanana\r\n");
    cku(ctx, s, "SSCAN SS 0 MATCH ap* COUNT 5", "*2\r\n$1\r\n0\r\n*2\r\n$5\r\napple\r\n$7\r\napricot\r\n");
    ck(ctx, s, "SSCAN SS 7", "*2\r\n$1\r\n0\r\n*0\r\n");
    ck(ctx, s, "SSCAN nokey 0", "*2\r\n$1\r\n0\r\n*0\r\n");
    ck(ctx, s, "HSET HH a 1 b 2 ab 3", ":3\r\n");
    cku(ctx, s, "HSCAN HH 0 MATCH a*", "*2\r\n$1\r\n0\r\n*4\r\n$1\r\na\r\n$1\r\n1\r\n$2\r\nab\r\n$1\r\n3\r\n");
    ck(ctx, s, "ZADD ZS 1.5 m1 2 m2", ":2\r\n");
    ck(ctx, s, "ZSCAN ZS 0", "*2\r\n$1\r\n0\r\n*4\r\n$2\r\nm1\r\n$3\r\n1.5\r\n$2\r\nm2\r\n$1\r\n2\r\n");
    ckp(ctx, s, "SSCAN s1 0", "-WRONGTYPE");
    ckp(ctx, s, "SSCAN SS abc", "-ERR invalid cursor");

    /* ---------- CLIENT ---------- */
    ck(ctx, s, "CLIENT GETNAME", "$-1\r\n");
    ck(ctx, s, "CLIENT SETNAME worker-1", "+OK\r\n");
    ck(ctx, s, "CLIENT GETNAME", "$8\r\nworker-1\r\n");
    ckp(ctx, s, "CLIENT SETNAME bad name", "-ERR unknown subcommand");
    ckp(ctx, s, "CLIENT ID", ":");
    ck(ctx, s, "CLIENT SETINFO LIB-NAME redis-py", "+OK\r\n");
    ckp(ctx, s, "CLIENT FROB", "-ERR unknown subcommand");

    /* ---------- arity / type errors on new commands ---------- */
    ck(ctx, s, "GETRANGE s", "-ERR wrong number of arguments for 'getrange' command\r\n");
    ckp(ctx, s, "GETRANGE Q 0 1", "-WRONGTYPE");
    ckp(ctx, s, "LSET s1 0 x", "-WRONGTYPE");
    ckp(ctx, s, "ZREMRANGEBYRANK H 0 1", "-WRONGTYPE");
    ck(ctx, s, "LREM L x y", "-ERR value is not an integer or out of range\r\n");
}

int main(void) {
    const char *path = "test_ext.sdb";
    superdb_t *db;
    sdb_ctx_t *ctx;
    sdb_session_t s;
    char *r;
    int i;

    remove(path); remove("test_ext.sdb.tmp");
    db = superdb_open(path, NULL);
    ctx = sdb_ctx_new(db, NULL, -1);
    sdb_session_init(&s, ctx);
    r = run(ctx, &s, "SET s1 str"); free(r);
    all(ctx, &s);

    /* Everything above must also survive a reopen: replay the log and compare. */
    {
        const char *keys[] = {"Q","Q2","I","P","H","A","B","ZU","ZI","Z1","cl","cs2","ch2","cset2","cz2","f","pad","b"};
        char *before[sizeof keys / sizeof *keys];
        char cmd[64];
        for (i = 0; i < (int)(sizeof keys / sizeof *keys); i++) {
            const char *ty;
            r = run(ctx, &s, (snprintf(cmd, sizeof cmd, "TYPE %s", keys[i]), cmd));
            ty = r;
            if (strstr(ty, "list")) snprintf(cmd, sizeof cmd, "LRANGE %s 0 -1", keys[i]);
            else if (strstr(ty, "hash")) snprintf(cmd, sizeof cmd, "HGETALL %s", keys[i]);
            else if (strstr(ty, "set") && !strstr(ty, "zset")) snprintf(cmd, sizeof cmd, "SMEMBERS %s", keys[i]);
            else if (strstr(ty, "zset")) snprintf(cmd, sizeof cmd, "ZRANGE %s 0 -1 WITHSCORES", keys[i]);
            else snprintf(cmd, sizeof cmd, "GET %s", keys[i]);
            free(r);
            before[i] = run(ctx, &s, cmd);
        }
        sdb_session_free(&s);
        sdb_ctx_free(ctx);
        superdb_close(db);
        db = superdb_open(path, NULL);
        ctx = sdb_ctx_new(db, NULL, -1);
        sdb_session_init(&s, ctx);
        for (i = 0; i < (int)(sizeof keys / sizeof *keys); i++) {
            const char *ty;
            char *after;
            r = run(ctx, &s, (snprintf(cmd, sizeof cmd, "TYPE %s", keys[i]), cmd));
            ty = r;
            if (strstr(ty, "list")) snprintf(cmd, sizeof cmd, "LRANGE %s 0 -1", keys[i]);
            else if (strstr(ty, "hash")) snprintf(cmd, sizeof cmd, "HGETALL %s", keys[i]);
            else if (strstr(ty, "set") && !strstr(ty, "zset")) snprintf(cmd, sizeof cmd, "SMEMBERS %s", keys[i]);
            else if (strstr(ty, "zset")) snprintf(cmd, sizeof cmd, "ZRANGE %s 0 -1 WITHSCORES", keys[i]);
            else snprintf(cmd, sizeof cmd, "GET %s", keys[i]);
            free(r);
            after = run(ctx, &s, cmd);
            if (strcmp(before[i], after) != 0) { printf("FAIL: %s differs after reopen\n  %s\n  %s\n", keys[i], before[i], after); g_fail++; }
            free(after); free(before[i]);
        }
        printf("ok: %d keys identical after reopen\n", (int)(sizeof keys / sizeof *keys));
    }

    sdb_session_free(&s);
    sdb_ctx_free(ctx);
    superdb_close(db);
    remove(path); remove("test_ext.sdb.tmp");
    if (g_fail) { printf("\n%d CHECK(S) FAILED\n", g_fail); return 1; }
    printf("\nALL EXTENDED COMMAND TESTS PASSED\n");
    return 0;
}
