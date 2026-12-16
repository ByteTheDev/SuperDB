/* superdb_cmd - implementation. See superdb_cmd.h.
 * Commands are table-driven: name, handler, arity, and flags (write / noauth
 * / transaction control). Dispatch handles auth, read-only replicas, MULTI
 * queueing, per-command stats and the slowlog. */
#include "superdb_cmd.h"
#include "superdb_thread.h"
#include "superdb_util.h"
#include "superdb_glob.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <errno.h>
#include <inttypes.h>
#include <ctype.h>

#define SLOWLOG_MAX       128
#define SLOWLOG_ARGS      8
#define SLOWLOG_ARG_BYTES 128
#define SYNCLOG_DEFAULT   (1u << 20)
#define SYNCLOG_MAX       (8u << 20)

typedef struct {
    uint64_t id;
    int64_t  ts_sec;
    int64_t  usec;
    int      argc;
    char     args[SLOWLOG_ARGS][SLOWLOG_ARG_BYTES];
    size_t   alen[SLOWLOG_ARGS];
} slow_ent_t;

struct sdb_ctx {
    superdb_t *db;
    char *password;             /* NULL = no auth required */
    int readonly;               /* read-only replica: reject writes */
    char primary[300];          /* "host:port" for INFO, "" if none */
    long long slowlog_us;
    int shutdown;
    /* Command lock: a "big reader" lock. Read-only commands (cmd_def_t.ro)
     * mark their session's own reader slot and run in parallel; any other
     * command takes exec_mu, raises writer, and waits for active readers to
     * finish, so EXEC and multi-step handlers see no interleaved commands.
     * A reader that meets a writer queues on exec_mu. The reader fast path
     * writes only its own cache line: a shared rwlock here thrashed between
     * modes under mixed load (2x slower than one mutex). */
    sdb_mutex_t exec_mu;
    int writer;                 /* a writer holds exec_mu / wants the readers out */
    struct rslot *rslots;       /* SDB_RSLOTS reader slots */
    int rslot_hwm;              /* slots [0, hwm) have ever been handed out
                                 * (int: the atomics below are 32-bit) */
    sdb_mutex_t mu;             /* guards the fields below */
    uint64_t conns_total, conns_open, cmds_total;
    int64_t start_ms;
    uint64_t *calls;            /* per command */
    int64_t  *usec;             /* per command */
    slow_ent_t slow[SLOWLOG_MAX];
    size_t slow_head, slow_count;
    uint64_t slow_next_id;
    uint64_t next_client_id;
    /* Pub/Sub: flat subscription list, guarded by ps_mu. Lock order is
     * exec_mu -> ps_mu -> (transport lock inside push). */
    sdb_mutex_t ps_mu;
    struct ps_sub *subs;
    size_t nsubs, subcap;
    uint64_t published;
};

/* One reader slot per session, alone on its cache line. */
#define SDB_RSLOTS 4096
/* Polls of the writer flag before a blocked reader sleeps on exec_mu. */
#ifndef SDB_READER_SPIN
#define SDB_READER_SPIN 1000
#endif
typedef struct rslot {
    int active;                 /* 1 while its session runs a read-only command */
    int owned;                  /* handed to a session (under ctx->mu) */
    char pad[64 - 2 * sizeof(int)];
} rslot_t;

typedef struct ps_sub {
    char *name;                 /* channel or glob pattern, NUL-terminated */
    size_t nlen;
    int pattern;
    sdb_session_t *s;
} ps_sub_t;

typedef struct call call_t;
typedef void (*cmd_fn)(call_t *c);

typedef struct {
    const char *name;
    cmd_fn fn;
    int min, max;               /* argc bounds, max < 0 = unlimited */
    int write;                  /* rejected on read-only replicas */
    int noauth;                 /* allowed before AUTH */
    int ctl;                    /* MULTI/EXEC/DISCARD: never queued */
    int ro;                     /* pure read: runs in parallel with other reads.
                                 * Only for handlers that call nothing but the
                                 * core's read API and touch no shared state */
} cmd_def_t;

struct call {
    sdb_ctx_t *ctx;
    sdb_session_t *s;
    int argc;
    char **argv;
    size_t *al;
    sbuf_t *out;
    int *quit;
    const cmd_def_t *def;
};

static const cmd_def_t *cmd_table(size_t *n);
static void rslot_take(sdb_ctx_t *ctx, sdb_session_t *s);
static void rslot_give_back(sdb_ctx_t *ctx, sdb_session_t *s);
static const cmd_def_t *cmd_lookup(const char *name);
static void run_cmd(sdb_ctx_t *ctx, sdb_session_t *s, const cmd_def_t *def,
                    char **argv, size_t *arglen, int argc, sbuf_t *out, int *quit);

static const char *WRONGTYPE_TXT = "WRONGTYPE Operation against a key holding the wrong kind of value";

/* ---------------- argument helpers ---------------- */

/* Opens a log transaction unless one is already open (EXEC opens its own). */
typedef struct { superdb_t *db; int own; } txn_t;
static void txn_open(txn_t *t, superdb_t *db) { t->db = db; t->own = superdb_txn_begin(db) == 0; }
static void txn_close(txn_t *t) { if (t->own) superdb_txn_commit(t->db); }


/* Key argument as a C string, or NULL if it contains NUL bytes. */
static const char *karg(call_t *c, int i) {
    if (strlen(c->argv[i]) != c->al[i]) return NULL;
    return c->argv[i];
}

static int parse_i64(call_t *c, int i, int64_t *out) {
    char *end = NULL;
    long long v;
    if (c->al[i] == 0 || c->al[i] > 31) return 0;
    errno = 0;
    v = strtoll(c->argv[i], &end, 10);
    if (errno != 0 || end != c->argv[i] + c->al[i]) return 0;
    *out = (int64_t)v;
    return 1;
}

static int parse_u64(call_t *c, int i, uint64_t *out) {
    char *end = NULL;
    unsigned long long v;
    if (c->al[i] == 0 || c->al[i] > 31 || c->argv[i][0] < '0' || c->argv[i][0] > '9') return 0;
    errno = 0;
    v = strtoull(c->argv[i], &end, 10);
    if (errno != 0 || end != c->argv[i] + c->al[i]) return 0;
    *out = (uint64_t)v;
    return 1;
}

static void key_err(call_t *c) {
    sb_err(c->out, "keys may not contain NUL bytes");
}

static void syntax_err(call_t *c) {
    sb_err(c->out, "syntax error");
}

static void err_rc(call_t *c, int rc) {
    if (rc == SUPERDB_WRONGTYPE) sb_raw_err(c->out, WRONGTYPE_TXT);
    else sb_err(c->out, superdb_err(c->ctx->db));
}

/* Constant-time comparison so password checks do not leak a prefix length. */
static int secure_eq(const char *a, size_t an, const char *b, size_t bn) {
    unsigned char d = (unsigned char)(an != bn);
    size_t i, n = an < bn ? an : bn;
    for (i = 0; i < n; i++) d |= (unsigned char)(a[i] ^ b[i]);
    return d == 0;
}

/* Longest TTLs that cannot overflow "now + ttl" in milliseconds. */
#define TTL_MAX_MS  (INT64_MAX / 2)
#define TTL_MAX_SEC (TTL_MAX_MS / 1000)

/* Parses a TTL argument into milliseconds. unit_ms is 1000 for seconds. */
static int parse_ttl(call_t *c, int i, int64_t unit_ms, int64_t *out_ms) {
    int64_t v = 0;
    if (!parse_i64(c, i, &v) || v <= 0 || v > TTL_MAX_MS / unit_ms) {
        sb_err(c->out, "invalid expire time");
        return 0;
    }
    *out_ms = v * unit_ms;
    return 1;
}

/* A score: any double including inf/-inf, but not NaN. */
static int parse_score(const char *s, size_t n, double *out) {
    char *end = NULL;
    double v;
    if (n == 0 || isspace((unsigned char)s[0])) return 0;
    errno = 0;
    v = strtod(s, &end);
    if (end != s + n || v != v) return 0;
    if (errno == ERANGE && v - v != 0) return 0;      /* overflowed to inf */
    *out = v;
    return 1;
}

/* A score bound: a score, optionally prefixed by "(" to exclude it. */
static int parse_bound(call_t *c, int i, double *v, int *excl) {
    const char *s = c->argv[i];
    size_t n = c->al[i];
    *excl = n > 0 && s[0] == '(';
    if (*excl) { s++; n--; }
    return parse_score(s, n, v);
}

static void reply_score(sbuf_t *out, double v) {
    char b[40];
    if (v - v != 0) {
        sb_bulk_str(out, v > 0 ? "inf" : "-inf");
        return;
    }
    snprintf(b, sizeof b, "%.15g", v);
    if (strtod(b, NULL) != v) snprintf(b, sizeof b, "%.17g", v);
    sb_bulk_str(out, b);
}

static void reply_items(call_t *c, const superdb_items_t *it) {
    size_t i;
    sb_array(c->out, it->count);
    for (i = 0; i < it->count; i++) sb_bulk(c->out, it->items[i], it->lens[i]);
}

/* Collects key/value pairs from argv[1..] for MSET and MSETNX. */
typedef struct { size_t n; const char **keys; const void **vals; size_t *vlens; } pairs_t;

static void pairs_free(pairs_t *p) {
    free(p->keys); free(p->vals); free(p->vlens);
}

static int pairs_parse(call_t *c, pairs_t *p) {
    size_t i;
    memset(p, 0, sizeof *p);
    if ((c->argc - 1) % 2) {
        sb_err(c->out, sdb_cmd_eq(c->def->name, "MSET")
                           ? "wrong number of arguments for 'mset' command"
                           : "wrong number of arguments for 'msetnx' command");
        return 0;
    }
    p->n = (size_t)(c->argc - 1) / 2;
    p->keys = (const char**)malloc(p->n * sizeof *p->keys);
    p->vals = (const void**)malloc(p->n * sizeof *p->vals);
    p->vlens = (size_t*)malloc(p->n * sizeof *p->vlens);
    if (!p->keys || !p->vals || !p->vlens) {
        pairs_free(p);
        sb_err(c->out, "out of memory");
        return 0;
    }
    for (i = 0; i < p->n; i++) {
        p->keys[i] = karg(c, (int)(1 + 2 * i));
        p->vals[i] = c->argv[2 + 2 * i];
        p->vlens[i] = c->al[2 + 2 * i];
        if (!p->keys[i]) { pairs_free(p); key_err(c); return 0; }
    }
    return 1;
}

/* ---------------- connection & auth ---------------- */

static void h_ping(call_t *c) {
    if (c->argc == 1) sb_str(c->out, "+PONG\r\n");
    else sb_bulk(c->out, c->argv[1], c->al[1]);
}

static void h_echo(call_t *c) {
    sb_bulk(c->out, c->argv[1], c->al[1]);
}

static void h_auth(call_t *c) {
    sdb_ctx_t *ctx = c->ctx;
    if (!ctx->password) {
        sb_err(c->out, "AUTH <password> called without any password configured for the server");
        return;
    }
    if (secure_eq(c->argv[1], c->al[1], ctx->password, strlen(ctx->password))) {
        c->s->authed = 1;
        sb_ok(c->out);
    } else {
        sb_raw_err(c->out, "WRONGPASS invalid password");
    }
}

static void h_quit(call_t *c) {
    sb_ok(c->out);
    *c->quit = 1;
}

static void h_shutdown(call_t *c) {
    sb_ok(c->out);
    *c->quit = 2;
}

/* ---------------- strings ---------------- */

static void h_set(call_t *c) {
    const char *k = karg(c, 1);
    int64_t ttl_ms = 0;
    int flags = 0, get = 0, i, rc;
    void *old = NULL;
    size_t n = 0;
    if (!k) { key_err(c); return; }
    for (i = 3; i < c->argc; i++) {
        int ex = sdb_cmd_eq(c->argv[i], "EX");
        if (ex || sdb_cmd_eq(c->argv[i], "PX")) {
            if (ttl_ms || (flags & SUPERDB_KEEPTTL) || i + 1 >= c->argc) { syntax_err(c); return; }
            if (!parse_ttl(c, ++i, ex ? 1000 : 1, &ttl_ms)) return;
        } else if (sdb_cmd_eq(c->argv[i], "KEEPTTL") && !ttl_ms) {
            flags |= SUPERDB_KEEPTTL;
        } else if (sdb_cmd_eq(c->argv[i], "NX") && !(flags & SUPERDB_XX)) {
            flags |= SUPERDB_NX;
        } else if (sdb_cmd_eq(c->argv[i], "XX") && !(flags & SUPERDB_NX)) {
            flags |= SUPERDB_XX;
        } else if (sdb_cmd_eq(c->argv[i], "GET")) {
            get = 1;
        } else {
            syntax_err(c); return;
        }
    }
    rc = superdb_set_opts(c->ctx->db, k, c->argv[2], c->al[2], ttl_ms, flags,
                          get ? &old : NULL, &n);
    if (rc < 0) { err_rc(c, rc); return; }
    if (get) {
        if (old) sb_bulk(c->out, old, n);
        else sb_nil(c->out);
        superdb_free(old);
    } else if (rc) sb_ok(c->out);
    else sb_nil(c->out);
}

/* SETEX key seconds value / PSETEX key milliseconds value */
static void h_setex(call_t *c) {
    const char *k = karg(c, 1);
    int64_t ttl_ms;
    if (!k) { key_err(c); return; }
    if (!parse_ttl(c, 2, sdb_cmd_eq(c->def->name, "SETEX") ? 1000 : 1, &ttl_ms)) return;
    if (superdb_set_ex(c->ctx->db, k, c->argv[3], c->al[3], ttl_ms) != 0)
        sb_err(c->out, superdb_err(c->ctx->db));
    else sb_ok(c->out);
}

static void h_mget(call_t *c) {
    int i;
    for (i = 1; i < c->argc; i++)
        if (!karg(c, i)) { key_err(c); return; }
    sb_array(c->out, (size_t)(c->argc - 1));
    for (i = 1; i < c->argc; i++) {
        void *v = NULL;
        size_t n = 0;
        if (superdb_get_ex(c->ctx->db, c->argv[i], &v, &n) == 1) {
            sb_bulk(c->out, v, n);
            superdb_free(v);
        } else sb_nil(c->out);          /* missing or not a string */
    }
}

static void h_mset(call_t *c) {
    pairs_t p;
    if (!pairs_parse(c, &p)) return;
    if (superdb_mset(c->ctx->db, p.n, p.keys, p.vals, p.vlens) != 0)
        sb_err(c->out, superdb_err(c->ctx->db));
    else sb_ok(c->out);
    pairs_free(&p);
}

static void h_append(call_t *c) {
    const char *k = karg(c, 1);
    int64_t n;
    if (!k) { key_err(c); return; }
    n = superdb_append(c->ctx->db, k, c->argv[2], c->al[2]);
    if (n < 0) err_rc(c, (int)n);
    else sb_int(c->out, n);
}

static void h_strlen(call_t *c) {
    const char *k = karg(c, 1);
    int64_t n;
    if (!k) { key_err(c); return; }
    n = superdb_strlen(c->ctx->db, k);
    if (n < 0) err_rc(c, (int)n);
    else sb_int(c->out, n);
}

static void h_getdel(call_t *c) {
    const char *k = karg(c, 1);
    void *v = NULL;
    size_t n = 0;
    int rc;
    if (!k) { key_err(c); return; }
    rc = superdb_getdel(c->ctx->db, k, &v, &n);
    if (rc == 1) { sb_bulk(c->out, v, n); superdb_free(v); }
    else if (rc == 0) sb_nil(c->out);
    else err_rc(c, rc);
}

static void h_setnx(call_t *c) {
    const char *k = karg(c, 1);
    int rc;
    if (!k) { key_err(c); return; }
    rc = superdb_setnx(c->ctx->db, k, c->argv[2], c->al[2]);
    if (rc < 0) err_rc(c, rc);
    else sb_int(c->out, rc);
}

/* superdb_get_into callback: the value lands directly in the reply buffer. */
static void *reply_slot(void *ud, size_t n) {
    char *p = sb_bulk_begin((sbuf_t*)ud, n);
    return p ? (void*)p : NULL;
}

static void h_get(call_t *c) {
    const char *k = karg(c, 1);
    int rc;
    if (!k) { key_err(c); return; }
    rc = superdb_get_into(c->ctx->db, k, reply_slot, c->out, NULL);
    if (rc == 0) sb_nil(c->out);
    else if (rc != 1) err_rc(c, rc);
}

static void h_getset(call_t *c) {
    const char *k = karg(c, 1);
    void *old = NULL;
    size_t n = 0;
    int rc;
    if (!k) { key_err(c); return; }
    rc = superdb_getset(c->ctx->db, k, c->argv[2], c->al[2], &old, &n);
    if (rc < 0) { err_rc(c, rc); return; }
    if (old) { sb_bulk(c->out, old, n); superdb_free(old); }
    else sb_nil(c->out);
}

static void h_msetnx(call_t *c) {
    pairs_t p;
    int rc;
    if (!pairs_parse(c, &p)) return;
    rc = superdb_msetnx(c->ctx->db, p.n, p.keys, p.vals, p.vlens);
    pairs_free(&p);
    if (rc < 0) err_rc(c, rc);
    else sb_int(c->out, rc);
}

static void h_incr(call_t *c) {
    const char *k = karg(c, 1);
    int64_t by = 1;
    int ok = 0;
    int64_t v;
    if (!k) { key_err(c); return; }
    if (c->argc == 3 && !parse_i64(c, 2, &by)) {
        sb_err(c->out, "value is not an integer or out of range");
        return;
    }
    if (c->def->name[0] == 'D') {                      /* DECR, DECRBY */
        if (by == INT64_MIN) { sb_err(c->out, "decrement would overflow"); return; }
        by = -by;
    }
    v = superdb_incr(c->ctx->db, k, by, &ok);
    if (!ok) {
        const char *msg = superdb_err(c->ctx->db);
        if (strncmp(msg, "WRONGTYPE", 9) == 0) sb_raw_err(c->out, msg);
        else sb_err(c->out, msg);
    } else {
        sb_int(c->out, v);
    }
}

/* ---------------- keyspace ---------------- */

static void h_del(call_t *c) {
    int64_t n = 0;
    int i;
    for (i = 1; i < c->argc; i++) {
        const char *k = karg(c, i);
        if (!k) { key_err(c); return; }
        n += superdb_del(c->ctx->db, k);
    }
    sb_int(c->out, n);
}

static void h_exists(call_t *c) {
    int64_t n = 0;
    int i;
    for (i = 1; i < c->argc; i++) {
        const char *k = karg(c, i);
        if (!k) { key_err(c); return; }
        n += superdb_exists(c->ctx->db, k);
    }
    sb_int(c->out, n);
}

static void reply_keys(call_t *c, superdb_keys_t *ks) {
    size_t i;
    sb_array(c->out, ks->count);
    for (i = 0; i < ks->count; i++) sb_bulk_str(c->out, ks->keys[i]);
}

static void h_keys(call_t *c) {
    superdb_keys_t ks = {NULL, 0};
    char *pfx;
    size_t pn = c->argc == 2 ? c->al[1] : 0;
    if (pn > 0 && c->argv[1][pn - 1] == '*') pn--;     /* "prefix*" form */
    pfx = (char*)malloc(pn + 1);
    if (!pfx) { sb_err(c->out, "out of memory"); return; }
    if (pn) memcpy(pfx, c->argv[1], pn);
    pfx[pn] = '\0';
    if (strlen(pfx) != pn) { free(pfx); key_err(c); return; }
    ks = superdb_keys(c->ctx->db, pfx);
    free(pfx);
    reply_keys(c, &ks);
    superdb_free_keys(&ks);
}

static void h_scan(call_t *c) {
    uint64_t cur, next;
    size_t count = 10;
    const char *pat = NULL;
    superdb_keys_t ks = {NULL, 0};
    int i;
    char nb[32];
    int nl;
    if (!parse_u64(c, 1, &cur)) { sb_err(c->out, "invalid cursor"); return; }
    for (i = 2; i < c->argc; i += 2) {
        if (i + 1 >= c->argc) { syntax_err(c); return; }
        if (sdb_cmd_eq(c->argv[i], "MATCH")) {
            pat = karg(c, i + 1);
            if (!pat) { key_err(c); return; }
        } else if (sdb_cmd_eq(c->argv[i], "COUNT")) {
            int64_t v = 0;
            if (!parse_i64(c, i + 1, &v) || v < 1) { sb_err(c->out, "COUNT must be >= 1"); return; }
            count = (size_t)v;
        } else {
            syntax_err(c); return;
        }
    }
    next = superdb_scan(c->ctx->db, cur, pat, count, &ks);
    if (next == UINT64_MAX) {
        superdb_free_keys(&ks);
        sb_err(c->out, "out of memory");
        return;
    }
    nl = snprintf(nb, sizeof nb, "%" PRIu64, next);
    sb_array(c->out, 2);
    sb_bulk(c->out, nb, (size_t)nl);
    reply_keys(c, &ks);
    superdb_free_keys(&ks);
}

static void h_type(call_t *c) {
    const char *k = karg(c, 1);
    int t;
    if (!k) { key_err(c); return; }
    t = superdb_type(c->ctx->db, k);
    switch (t) {
    case SUPERDB_T_STRING: sb_str(c->out, "+string\r\n"); break;
    case SUPERDB_T_LIST:   sb_str(c->out, "+list\r\n"); break;
    case SUPERDB_T_HASH:   sb_str(c->out, "+hash\r\n"); break;
    case SUPERDB_T_SET:    sb_str(c->out, "+set\r\n"); break;
    case SUPERDB_T_ZSET:   sb_str(c->out, "+zset\r\n"); break;
    default:               sb_str(c->out, "+none\r\n"); break;
    }
}

static void h_rename(call_t *c) {
    const char *a = karg(c, 1), *b = karg(c, 2);
    int rc;
    if (!a || !b) { key_err(c); return; }
    rc = superdb_rename(c->ctx->db, a, b);
    if (rc == 1) sb_ok(c->out);
    else if (rc == 0) sb_err(c->out, "no such key");
    else sb_err(c->out, superdb_err(c->ctx->db));
}

/* ---------------- expiry ---------------- */

/* EXPIRE options (Redis 7): NX only without a TTL, XX only with one, GT/LT only
 * if the new deadline is later/earlier. A key without a TTL counts as an
 * infinite deadline for GT/LT. 0 = proceed, 1 = condition failed, -1 = syntax
 * error (already replied). ms_left = the new TTL in ms from now. */
static int expire_cond(call_t *c, const char *k, int i, int64_t ms_left) {
    int64_t cur;
    if (c->argc <= i) return 0;
    if (c->argc > i + 1) { syntax_err(c); return -1; }
    cur = superdb_ttl(c->ctx->db, k);            /* ms, -1 none, -2 missing */
    if (cur == -2) return 1;
    if (sdb_cmd_eq(c->argv[i], "NX")) return cur != -1;
    if (sdb_cmd_eq(c->argv[i], "XX")) return cur == -1;
    if (sdb_cmd_eq(c->argv[i], "GT")) return cur == -1 || ms_left <= cur;
    if (sdb_cmd_eq(c->argv[i], "LT")) return cur != -1 && ms_left >= cur;
    syntax_err(c);
    return -1;
}

static void h_expire(call_t *c) {
    const char *k = karg(c, 1);
    int64_t ttl_ms;
    int cond;
    if (!k) { key_err(c); return; }
    if (!parse_ttl(c, 2, c->def->name[0] == 'P' ? 1 : 1000, &ttl_ms)) return;
    cond = expire_cond(c, k, 3, ttl_ms);
    if (cond < 0) return;
    if (cond) { sb_int(c->out, 0); return; }
    sb_int(c->out, superdb_expire(c->ctx->db, k, ttl_ms));
}

static void h_expireat(call_t *c) {
    const char *k = karg(c, 1);
    int64_t secs = 0;
    int cond;
    if (!k) { key_err(c); return; }
    if (!parse_i64(c, 2, &secs) || secs < 0 || secs > TTL_MAX_SEC) {
        sb_err(c->out, "bad timestamp");
        return;
    }
    cond = expire_cond(c, k, 3, secs * 1000 - sdb_now_ms());
    if (cond < 0) return;
    if (cond) { sb_int(c->out, 0); return; }
    sb_int(c->out, superdb_expireat(c->ctx->db, k, secs * 1000));
}

static void h_persist(call_t *c) {
    const char *k = karg(c, 1);
    if (!k) { key_err(c); return; }
    sb_int(c->out, superdb_persist(c->ctx->db, k));
}

static void h_ttl(call_t *c) {
    const char *k = karg(c, 1);
    int64_t t;
    if (!k) { key_err(c); return; }
    t = superdb_ttl(c->ctx->db, k);
    /* TTL reports whole seconds (rounded up); PTTL reports milliseconds. */
    if (t >= 0 && sdb_cmd_eq(c->def->name, "TTL")) t = (t + 999) / 1000;
    sb_int(c->out, t);
}

/* ---------------- lists ---------------- */

static void h_push(call_t *c, int front) {
    const char *k = karg(c, 1);
    int64_t n = 0;
    int i;
    if (!k) { key_err(c); return; }
    for (i = 2; i < c->argc; i++) {
        n = front ? superdb_lpush(c->ctx->db, k, c->argv[i], c->al[i])
                  : superdb_rpush(c->ctx->db, k, c->argv[i], c->al[i]);
        if (n < 0) { err_rc(c, (int)n); return; }
    }
    sb_int(c->out, n);
}
static void h_lpush(call_t *c) { h_push(c, 1); }
static void h_rpush(call_t *c) { h_push(c, 0); }

static void h_pop(call_t *c, int front) {
    const char *k = karg(c, 1);
    void *v = NULL;
    size_t n = 0;
    int rc;
    int64_t want = 1, i;
    if (!k) { key_err(c); return; }
    if (c->argc == 3) {
        txn_t t;
        int t_ty;
        if (!parse_i64(c, 2, &want) || want < 0) { sb_err(c->out, "value is out of range, must be positive"); return; }
        t_ty = superdb_type(c->ctx->db, k);
        if (t_ty == SUPERDB_T_NONE) { sb_nil(c->out); return; }
        if (t_ty != SUPERDB_T_LIST) { err_rc(c, SUPERDB_WRONGTYPE); return; }
        {
            int64_t have = superdb_llen(c->ctx->db, k);
            if (want > have) want = have;
        }
        sb_array(c->out, (size_t)want);
        txn_open(&t, c->ctx->db);
        for (i = 0; i < want; i++) {
            rc = front ? superdb_lpop(c->ctx->db, k, &v, &n) : superdb_rpop(c->ctx->db, k, &v, &n);
            if (rc == 1) { sb_bulk(c->out, v, n); superdb_free(v); } else sb_nil(c->out);
        }
        txn_close(&t);
        return;
    }
    rc = front ? superdb_lpop(c->ctx->db, k, &v, &n) : superdb_rpop(c->ctx->db, k, &v, &n);
    if (rc == 1) { sb_bulk(c->out, v, n); superdb_free(v); }
    else if (rc == 0) sb_nil(c->out);
    else err_rc(c, rc);
}
static void h_lpop(call_t *c) { h_pop(c, 1); }
static void h_rpop(call_t *c) { h_pop(c, 0); }

static void h_llen(call_t *c) {
    const char *k = karg(c, 1);
    int64_t n;
    if (!k) { key_err(c); return; }
    n = superdb_llen(c->ctx->db, k);
    if (n < 0) err_rc(c, (int)n);
    else sb_int(c->out, n);
}

static void h_lrange(call_t *c) {
    const char *k = karg(c, 1);
    int64_t a, b;
    superdb_items_t it;
    size_t i;
    int rc;
    if (!k) { key_err(c); return; }
    if (!parse_i64(c, 2, &a) || !parse_i64(c, 3, &b)) {
        sb_err(c->out, "value is not an integer or out of range");
        return;
    }
    rc = superdb_lrange(c->ctx->db, k, a, b, &it);
    if (rc < 0) { err_rc(c, rc); return; }
    sb_array(c->out, it.count);
    for (i = 0; i < it.count; i++) sb_bulk(c->out, it.items[i], it.lens[i]);
    superdb_free_items(&it);
}

static void h_lindex(call_t *c) {
    const char *k = karg(c, 1);
    int64_t i;
    superdb_items_t it;
    int rc;
    if (!k) { key_err(c); return; }
    if (!parse_i64(c, 2, &i)) { sb_err(c->out, "value is not an integer or out of range"); return; }
    rc = superdb_lrange(c->ctx->db, k, i, i, &it);
    if (rc < 0) { err_rc(c, rc); return; }
    if (it.count) sb_bulk(c->out, it.items[0], it.lens[0]);
    else sb_nil(c->out);
    superdb_free_items(&it);
}

/* ---------------- hashes ---------------- */

static void h_hset(call_t *c) {
    const char *k = karg(c, 1);
    int64_t added = 0;
    int i;
    if (!k) { key_err(c); return; }
    if ((c->argc - 2) % 2) { sb_err(c->out, "wrong number of arguments for 'hset' command"); return; }
    for (i = 2; i < c->argc; i += 2) {
        int r = superdb_hset(c->ctx->db, k, c->argv[i], c->al[i], c->argv[i + 1], c->al[i + 1]);
        if (r < 0) { err_rc(c, r); return; }
        added += r;
    }
    sb_int(c->out, added);
}

static void h_hget(call_t *c) {
    const char *k = karg(c, 1);
    void *v = NULL;
    size_t n = 0;
    int rc;
    if (!k) { key_err(c); return; }
    rc = superdb_hget(c->ctx->db, k, c->argv[2], c->al[2], &v, &n);
    if (rc == 1) { sb_bulk(c->out, v, n); superdb_free(v); }
    else if (rc == 0) sb_nil(c->out);
    else err_rc(c, rc);
}

static void h_hdel(call_t *c) {
    const char *k = karg(c, 1);
    int64_t n = 0;
    int i;
    if (!k) { key_err(c); return; }
    for (i = 2; i < c->argc; i++) {
        int r = superdb_hdel(c->ctx->db, k, c->argv[i], c->al[i]);
        if (r < 0) { err_rc(c, r); return; }
        n += r;
    }
    sb_int(c->out, n);
}

static void h_hlen(call_t *c) {
    const char *k = karg(c, 1);
    int64_t n;
    if (!k) { key_err(c); return; }
    n = superdb_hlen(c->ctx->db, k);
    if (n < 0) err_rc(c, (int)n);
    else sb_int(c->out, n);
}

static void h_hgetall(call_t *c) {
    const char *k = karg(c, 1);
    superdb_items_t it;
    size_t i;
    int rc;
    if (!k) { key_err(c); return; }
    rc = superdb_hgetall(c->ctx->db, k, &it);
    if (rc < 0) { err_rc(c, rc); return; }
    sb_array(c->out, it.count);
    for (i = 0; i < it.count; i++) sb_bulk(c->out, it.items[i], it.lens[i]);
    superdb_free_items(&it);
}

static void h_hexists(call_t *c) {
    const char *k = karg(c, 1);
    void *v = NULL;
    size_t n = 0;
    int rc;
    if (!k) { key_err(c); return; }
    rc = superdb_hget(c->ctx->db, k, c->argv[2], c->al[2], &v, &n);
    superdb_free(v);
    if (rc < 0) err_rc(c, rc);
    else sb_int(c->out, rc);
}

/* HKEYS (first = 0) and HVALS (first = 1): every other item of HGETALL. */
static void h_hkeys_hvals(call_t *c) {
    const char *k = karg(c, 1);
    superdb_items_t it;
    size_t i = sdb_cmd_eq(c->def->name, "HVALS") ? 1 : 0;
    int rc;
    if (!k) { key_err(c); return; }
    rc = superdb_hgetall(c->ctx->db, k, &it);
    if (rc < 0) { err_rc(c, rc); return; }
    sb_array(c->out, it.count / 2);
    for (; i < it.count; i += 2) sb_bulk(c->out, it.items[i], it.lens[i]);
    superdb_free_items(&it);
}

static void h_hmget(call_t *c) {
    const char *k = karg(c, 1);
    int i, t;
    if (!k) { key_err(c); return; }
    t = superdb_type(c->ctx->db, k);
    if (t != SUPERDB_T_NONE && t != SUPERDB_T_HASH) { err_rc(c, SUPERDB_WRONGTYPE); return; }
    sb_array(c->out, (size_t)(c->argc - 2));
    for (i = 2; i < c->argc; i++) {
        void *v = NULL;
        size_t n = 0;
        if (superdb_hget(c->ctx->db, k, c->argv[i], c->al[i], &v, &n) == 1) {
            sb_bulk(c->out, v, n);
            superdb_free(v);
        } else sb_nil(c->out);
    }
}

static void h_hincrby(call_t *c) {
    const char *k = karg(c, 1);
    int64_t by, v = 0;
    int rc;
    if (!k) { key_err(c); return; }
    if (!parse_i64(c, 3, &by)) { sb_err(c->out, "value is not an integer or out of range"); return; }
    rc = superdb_hincrby(c->ctx->db, k, c->argv[2], c->al[2], by, &v);
    if (rc < 0) err_rc(c, rc);
    else sb_int(c->out, v);
}

/* ---------------- sets ---------------- */

static void h_sadd_srem(call_t *c, int add) {
    const char *k = karg(c, 1);
    int64_t n = 0;
    int i;
    if (!k) { key_err(c); return; }
    for (i = 2; i < c->argc; i++) {
        int r = add ? superdb_sadd(c->ctx->db, k, c->argv[i], c->al[i])
                    : superdb_srem(c->ctx->db, k, c->argv[i], c->al[i]);
        if (r < 0) { err_rc(c, r); return; }
        n += r;
    }
    sb_int(c->out, n);
}
static void h_sadd(call_t *c) { h_sadd_srem(c, 1); }
static void h_srem(call_t *c) { h_sadd_srem(c, 0); }

static void h_sismember(call_t *c) {
    const char *k = karg(c, 1);
    int r;
    if (!k) { key_err(c); return; }
    r = superdb_sismember(c->ctx->db, k, c->argv[2], c->al[2]);
    if (r < 0) err_rc(c, r);
    else sb_int(c->out, r);
}

static void h_scard(call_t *c) {
    const char *k = karg(c, 1);
    int64_t n;
    if (!k) { key_err(c); return; }
    n = superdb_scard(c->ctx->db, k);
    if (n < 0) err_rc(c, (int)n);
    else sb_int(c->out, n);
}

static void h_smembers(call_t *c) {
    const char *k = karg(c, 1);
    superdb_items_t it;
    size_t i;
    int rc;
    if (!k) { key_err(c); return; }
    rc = superdb_smembers(c->ctx->db, k, &it);
    if (rc < 0) { err_rc(c, rc); return; }
    sb_array(c->out, it.count);
    for (i = 0; i < it.count; i++) sb_bulk(c->out, it.items[i], it.lens[i]);
    superdb_free_items(&it);
}

typedef struct { const void *p; size_t n; } ref_t;

static int ref_cmp(const void *a, const void *b) {
    const ref_t *x = (const ref_t*)a, *y = (const ref_t*)b;
    int c = memcmp(x->p, y->p, x->n < y->n ? x->n : y->n);
    if (c) return c;
    return x->n == y->n ? 0 : x->n < y->n ? -1 : 1;
}

/* All keys argv[first..] must be sets or missing. Replies with the error if not. */
static int set_keys_ok(call_t *c, int first) {
    int i;
    for (i = first; i < c->argc; i++) {
        int t;
        if (!karg(c, i)) { key_err(c); return 0; }
        t = superdb_type(c->ctx->db, c->argv[i]);
        if (t != SUPERDB_T_NONE && t != SUPERDB_T_SET) { err_rc(c, SUPERDB_WRONGTYPE); return 0; }
    }
    return 1;
}

/* Result of a set operation: refs point into the loaded member lists. */
typedef struct { ref_t *v; size_t n; superdb_items_t *its; size_t nits; } setres_t;

static void setres_free(setres_t *r) {
    size_t i;
    for (i = 0; i < r->nits; i++) superdb_free_items(&r->its[i]);
    free(r->its);
    free(r->v);
    memset(r, 0, sizeof *r);
}

/* kind 0 = intersection of argv[first..], 1 = union, 2 = difference (first minus
 * the rest). Returns 0 or -1 (out of memory, nothing to free). */
static int set_eval(call_t *c, int kind, int first, setres_t *r) {
    size_t nk = (size_t)(c->argc - first), load = kind == 1 ? nk : 1, total = 0, i, j, n = 0;
    memset(r, 0, sizeof *r);
    r->its = (superdb_items_t*)calloc(load, sizeof *r->its);
    if (!r->its) return -1;
    r->nits = load;
    for (i = 0; i < load; i++) {
        if (superdb_smembers(c->ctx->db, c->argv[first + (int)i], &r->its[i]) < 0) goto fail;
        total += r->its[i].count;
    }
    r->v = (ref_t*)malloc((total ? total : 1) * sizeof *r->v);
    if (!r->v) goto fail;
    if (kind == 1) {
        size_t uniq = 0;
        for (i = 0; i < load; i++)
            for (j = 0; j < r->its[i].count; j++, n++) { r->v[n].p = r->its[i].items[j]; r->v[n].n = r->its[i].lens[j]; }
        qsort(r->v, n, sizeof *r->v, ref_cmp);
        for (i = 0; i < n; i++)
            if (!uniq || ref_cmp(&r->v[uniq - 1], &r->v[i]) != 0) r->v[uniq++] = r->v[i];
        r->n = uniq;
    } else {
        for (i = 0; i < r->its[0].count; i++) {
            int k, ok = 1;
            for (k = first + 1; k < c->argc && ok; k++)
                ok = (superdb_sismember(c->ctx->db, c->argv[k], r->its[0].items[i], r->its[0].lens[i]) == 1) == (kind == 0);
            if (ok) { r->v[n].p = r->its[0].items[i]; r->v[n++].n = r->its[0].lens[i]; }
        }
        r->n = n;
    }
    return 0;
fail:
    setres_free(r);
    return -1;
}

static void reply_setres(call_t *c, setres_t *r) {
    size_t i;
    sb_array(c->out, r->n);
    for (i = 0; i < r->n; i++) sb_bulk(c->out, r->v[i].p, r->v[i].n);
}

static void h_sunion(call_t *c) {
    setres_t r;
    if (!set_keys_ok(c, 1)) return;
    if (set_eval(c, 1, 1, &r) != 0) { sb_err(c->out, "out of memory"); return; }
    reply_setres(c, &r);
    setres_free(&r);
}

/* SINTER keeps members of the first set found in every other set; SDIFF keeps
 * those found in none. */
static void h_sinter_sdiff(call_t *c) {
    setres_t r;
    if (!set_keys_ok(c, 1)) return;
    if (set_eval(c, sdb_cmd_eq(c->def->name, "SINTER") ? 0 : 2, 1, &r) != 0) { sb_err(c->out, "out of memory"); return; }
    reply_setres(c, &r);
    setres_free(&r);
}

/* ---------------- sorted sets ---------------- */

/* ZADD key [NX|XX] [CH] score member [score member ...] */
static void h_zadd(call_t *c) {
    const char *k = karg(c, 1);
    int flags = 0, ch = 0, i = 2, j;
    int64_t added = 0, changed = 0;
    double score;
    if (!k) { key_err(c); return; }
    for (; i < c->argc; i++) {
        if (sdb_cmd_eq(c->argv[i], "NX")) flags |= SUPERDB_NX;
        else if (sdb_cmd_eq(c->argv[i], "XX")) flags |= SUPERDB_XX;
        else if (sdb_cmd_eq(c->argv[i], "CH")) ch = 1;
        else break;
    }
    if (flags == (SUPERDB_NX | SUPERDB_XX) || i >= c->argc || (c->argc - i) % 2) {
        syntax_err(c); return;
    }
    /* validate everything before writing anything */
    for (j = i; j < c->argc; j += 2) {
        if (!parse_score(c->argv[j], c->al[j], &score)) { sb_err(c->out, "value is not a valid float"); return; }
        if (c->al[j + 1] > 65535) { sb_err(c->out, "member too large"); return; }
    }
    for (j = i; j < c->argc; j += 2) {
        int r;
        parse_score(c->argv[j], c->al[j], &score);
        r = superdb_zadd(c->ctx->db, k, score, c->argv[j + 1], c->al[j + 1], flags);
        if (r < 0) { err_rc(c, r); return; }
        added += r == 1;
        changed += r != 0;
    }
    sb_int(c->out, ch ? changed : added);
}

static void h_zincrby(call_t *c) {
    const char *k = karg(c, 1);
    double by, v = 0;
    int rc;
    if (!k) { key_err(c); return; }
    if (!parse_score(c->argv[2], c->al[2], &by)) { sb_err(c->out, "value is not a valid float"); return; }
    rc = superdb_zincrby(c->ctx->db, k, by, c->argv[3], c->al[3], &v);
    if (rc < 0) err_rc(c, rc);
    else reply_score(c->out, v);
}

static void h_zrem(call_t *c) {
    const char *k = karg(c, 1);
    int64_t n = 0;
    int i;
    if (!k) { key_err(c); return; }
    for (i = 2; i < c->argc; i++) {
        int r = superdb_zrem(c->ctx->db, k, c->argv[i], c->al[i]);
        if (r < 0) { err_rc(c, r); return; }
        n += r;
    }
    sb_int(c->out, n);
}

static void h_zscore(call_t *c) {
    const char *k = karg(c, 1);
    double v = 0;
    int rc;
    if (!k) { key_err(c); return; }
    rc = superdb_zscore(c->ctx->db, k, c->argv[2], c->al[2], &v);
    if (rc == 1) reply_score(c->out, v);
    else if (rc == 0) sb_nil(c->out);
    else err_rc(c, rc);
}

static void h_zrank(call_t *c) {
    const char *k = karg(c, 1);
    int64_t r = 0;
    int rc;
    if (!k) { key_err(c); return; }
    rc = superdb_zrank(c->ctx->db, k, c->argv[2], c->al[2],
                       sdb_cmd_eq(c->def->name, "ZREVRANK"), &r);
    if (rc == 1) sb_int(c->out, r);
    else if (rc == 0) sb_nil(c->out);
    else err_rc(c, rc);
}

static void h_zcard(call_t *c) {
    const char *k = karg(c, 1);
    int64_t n;
    if (!k) { key_err(c); return; }
    n = superdb_zcard(c->ctx->db, k);
    if (n < 0) err_rc(c, (int)n);
    else sb_int(c->out, n);
}

static void reply_scored(call_t *c, const superdb_items_t *it, const double *scores) {
    size_t i;
    if (!scores) { reply_items(c, it); return; }
    sb_array(c->out, it->count * 2);
    for (i = 0; i < it->count; i++) {
        sb_bulk(c->out, it->items[i], it->lens[i]);
        reply_score(c->out, scores[i]);
    }
}

/* ZRANGE / ZREVRANGE key start stop [WITHSCORES] */
static void h_zrange(call_t *c) {
    const char *k = karg(c, 1);
    int64_t a, b;
    superdb_items_t it;
    double *sc = NULL;
    int ws = 0, rc;
    if (!k) { key_err(c); return; }
    if (c->argc == 5) {
        if (!sdb_cmd_eq(c->argv[4], "WITHSCORES")) { syntax_err(c); return; }
        ws = 1;
    }
    if (!parse_i64(c, 2, &a) || !parse_i64(c, 3, &b)) {
        sb_err(c->out, "value is not an integer or out of range");
        return;
    }
    rc = superdb_zrange(c->ctx->db, k, a, b, sdb_cmd_eq(c->def->name, "ZREVRANGE"),
                        &it, ws ? &sc : NULL);
    if (rc < 0) { err_rc(c, rc); return; }
    reply_scored(c, &it, sc);
    superdb_free(sc);
    superdb_free_items(&it);
}

/* ZRANGEBYSCORE key min max / ZREVRANGEBYSCORE key max min
 * [WITHSCORES] [LIMIT offset count] */
static void h_zrangebyscore(call_t *c) {
    const char *k = karg(c, 1);
    int rev = sdb_cmd_eq(c->def->name, "ZREVRANGEBYSCORE");
    double min, max;
    int minex, maxex, ws = 0, i, rc;
    int64_t off = 0, lim = -1;
    superdb_items_t it;
    double *sc = NULL;
    if (!k) { key_err(c); return; }
    if (!parse_bound(c, rev ? 3 : 2, &min, &minex) || !parse_bound(c, rev ? 2 : 3, &max, &maxex)) {
        sb_err(c->out, "min or max is not a float");
        return;
    }
    for (i = 4; i < c->argc; i++) {
        if (sdb_cmd_eq(c->argv[i], "WITHSCORES")) ws = 1;
        else if (sdb_cmd_eq(c->argv[i], "LIMIT") && i + 2 < c->argc) {
            if (!parse_i64(c, i + 1, &off) || !parse_i64(c, i + 2, &lim)) {
                sb_err(c->out, "value is not an integer or out of range");
                return;
            }
            i += 2;
        } else { syntax_err(c); return; }
    }
    rc = superdb_zrangebyscore(c->ctx->db, k, min, minex, max, maxex, rev, off, lim,
                               &it, ws ? &sc : NULL);
    if (rc < 0) { err_rc(c, rc); return; }
    reply_scored(c, &it, sc);
    superdb_free(sc);
    superdb_free_items(&it);
}

static void h_zcount(call_t *c) {
    const char *k = karg(c, 1);
    double min, max;
    int minex, maxex;
    int64_t n;
    if (!k) { key_err(c); return; }
    if (!parse_bound(c, 2, &min, &minex) || !parse_bound(c, 3, &max, &maxex)) {
        sb_err(c->out, "min or max is not a float");
        return;
    }
    n = superdb_zcount(c->ctx->db, k, min, minex, max, maxex);
    if (n < 0) err_rc(c, (int)n);
    else sb_int(c->out, n);
}

/* ZPOPMIN / ZPOPMAX key [count] -> flat member, score pairs */
static void h_zpop(call_t *c) {
    const char *k = karg(c, 1);
    int highest = sdb_cmd_eq(c->def->name, "ZPOPMAX");
    int64_t want = 1, have, i;
    if (!k) { key_err(c); return; }
    if (c->argc == 3 && (!parse_i64(c, 2, &want) || want < 0)) {
        sb_err(c->out, "count must be >= 0");
        return;
    }
    have = superdb_zcard(c->ctx->db, k);
    if (have < 0) { err_rc(c, (int)have); return; }
    if (want > have) want = have;
    sb_array(c->out, (size_t)want * 2);
    for (i = 0; i < want; i++) {
        void *m = NULL;
        size_t n = 0;
        double s = 0;
        if (superdb_zpop(c->ctx->db, k, highest, &m, &n, &s) == 1) {
            sb_bulk(c->out, m, n);
            reply_score(c->out, s);
            superdb_free(m);
        } else {                       /* keep the array well formed */
            sb_nil(c->out);
            sb_nil(c->out);
        }
    }
}

/* ---------------- maintenance ---------------- */

static void h_dbsize(call_t *c) {
    sb_int(c->out, (int64_t)superdb_count(c->ctx->db));
}

static void h_flushall(call_t *c) {
    if (superdb_flushall(c->ctx->db) != 0) sb_err(c->out, superdb_err(c->ctx->db));
    else sb_ok(c->out);
}

static void h_compact(call_t *c) {
    if (superdb_compact(c->ctx->db) != 0) sb_err(c->out, superdb_err(c->ctx->db));
    else sb_ok(c->out);
}

static void h_bgrewriteaof(call_t *c) {
    int r = superdb_compact_async(c->ctx->db);
    if (r == 0) sb_str(c->out, "+Background append only file rewriting started\r\n");
    else if (r == 1) sb_str(c->out, "+Background append only file rewriting already in progress\r\n");
    else sb_err(c->out, superdb_err(c->ctx->db));
}

static void h_backup(call_t *c) {
    char *path = (char*)malloc(c->al[1] + 1);
    int rc;
    if (!path) { sb_err(c->out, "out of memory"); return; }
    memcpy(path, c->argv[1], c->al[1]);
    path[c->al[1]] = '\0';
    rc = superdb_backup(c->ctx->db, path);
    free(path);
    if (rc != 0) sb_err(c->out, "backup failed");
    else sb_ok(c->out);
}

static void sb_line(sbuf_t *s, const char *fmt, ...) {
    char b[512];
    int n;
    va_list ap;
    va_start(ap, fmt);
    n = vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    if (n > 0) sb_append(s, b, (size_t)(n < (int)sizeof b ? n : (int)sizeof b - 1));
}

static void h_info(call_t *c) {
    sdb_ctx_t *ctx = c->ctx;
    superdb_stats_t st;
    sbuf_t b;
    size_t i;
    int64_t now = sdb_now_ms();
    uint64_t conns_total, conns_open, cmds_total;
    superdb_get_stats(ctx->db, &st);
    sdb_mutex_lock(&ctx->mu);
    conns_total = ctx->conns_total;
    conns_open = ctx->conns_open;
    cmds_total = ctx->cmds_total;
    sdb_mutex_unlock(&ctx->mu);

    sb_init(&b);
    sb_line(&b, "# Server\r\n");
    sb_line(&b, "superdb_version:%s\r\n", SUPERDB_VERSION);
    sb_line(&b, "uptime_in_seconds:%lld\r\n", (long long)((now - ctx->start_ms) / 1000));
    sb_line(&b, "role:%s\r\n", ctx->readonly ? "replica" : "primary");
    sb_line(&b, "# Clients\r\n");
    sb_line(&b, "connected_clients:%llu\r\n", (unsigned long long)conns_open);
    sb_line(&b, "total_connections_received:%llu\r\n", (unsigned long long)conns_total);
    sb_line(&b, "# Stats\r\n");
    sb_line(&b, "total_commands_processed:%llu\r\n", (unsigned long long)cmds_total);
    sb_line(&b, "keyspace_hits:%llu\r\n", (unsigned long long)st.hits);
    sb_line(&b, "keyspace_misses:%llu\r\n", (unsigned long long)st.misses);
    sb_line(&b, "expired_keys:%llu\r\n", (unsigned long long)st.expired_keys);
    sb_line(&b, "# Keyspace\r\n");
    sb_line(&b, "keys:%lu\r\n", (unsigned long)st.keys);
    sb_line(&b, "# Persistence\r\n");
    sb_line(&b, "log_bytes:%lu\r\n", (unsigned long)st.log_bytes);
    sb_line(&b, "dead_bytes:%lu\r\n", (unsigned long)st.dead_bytes);
    sb_line(&b, "compactions:%llu\r\n", (unsigned long long)st.compactions);
    sb_line(&b, "compacting:%d\r\n", st.compacting);
    sb_line(&b, "# Replication\r\n");
    sb_line(&b, "role:%s\r\n", ctx->readonly ? "replica" : "primary");
    if (ctx->primary[0]) sb_line(&b, "primary:%s\r\n", ctx->primary);
    sb_line(&b, "# Commandstats\r\n");
    {
        size_t ncmd = 0;
        const cmd_def_t *tab = cmd_table(&ncmd);
        sdb_mutex_lock(&ctx->mu);
        for (i = 0; i < ncmd; i++) {
            if (!ctx->calls[i]) continue;   /* only commands that ran */
            {
                char name[64];
                size_t j;
                for (j = 0; j < sizeof name - 1 && tab[i].name[j]; j++)
                    name[j] = (char)tolower((unsigned char)tab[i].name[j]);
                name[j] = '\0';
                sb_line(&b, "cmdstat_%s:calls=%llu,usec=%lld\r\n",
                        name, (unsigned long long)ctx->calls[i], (long long)ctx->usec[i]);
            }
        }
        sdb_mutex_unlock(&ctx->mu);
    }
    sb_bulk(c->out, b.data, b.len);
    sb_free(&b);
}

/* ================= extended commands =================
 * Composed from the core API. Every writing command runs with the command lock
 * held exclusively (cmd_lock_write), so a read-modify-write here is atomic with respect to every
 * other command, and
 * multi-record changes go through a log transaction (all or nothing on disk). */

#define STR_MAX (64u * 1024u * 1024u)   /* mirrors the core's value size limit */

static uint64_t rng_state;              /* only touched with the command lock held exclusively
                                         * (random commands are never .ro) */

static uint64_t rnd64(void) {
    uint64_t z;
    if (!rng_state) rng_state = (uint64_t)sdb_now_us() ^ 0x9E3779B97F4A7C15ull;
    z = (rng_state += 0x9E3779B97F4A7C15ull);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    return z ^ (z >> 31);
}
static uint64_t rnd_below(uint64_t n) { return n ? rnd64() % n : 0; }


static void fmt_double(char *b, size_t n, double v) {
    int p;
    for (p = 15; p <= 17; p++) {
        snprintf(b, n, "%.*g", p, v);
        if (strtod(b, NULL) == v) return;
    }
}

/* The whole argument must be a finite float. */
static int parse_float(const char *s, size_t n, double *out) {
    double v;
    if (!parse_score(s, n, &v) || v - v != 0) return 0;
    *out = v;
    return 1;
}

/* 1 found (*v malloc'd), 0 missing, <0 wrong type/error (already replied). */
static int fetch_str(call_t *c, const char *k, void **v, size_t *n) {
    int rc = superdb_get_ex(c->ctx->db, k, v, n);
    if (rc < 0) err_rc(c, rc);
    return rc;
}

static void reply_not_int(call_t *c) { sb_err(c->out, "value is not an integer or out of range"); }

/* ---- strings ---- */

static void h_getrange(call_t *c) {
    const char *k = karg(c, 1);
    int64_t a, b, len;
    void *v = NULL;
    size_t n = 0;
    int rc;
    if (!k) { key_err(c); return; }
    if (!parse_i64(c, 2, &a) || !parse_i64(c, 3, &b)) { reply_not_int(c); return; }
    rc = fetch_str(c, k, &v, &n);
    if (rc < 0) return;
    len = (int64_t)n;
    if (a < 0) a += len;
    if (b < 0) b += len;
    if (a < 0) a = 0;
    if (rc == 0 || len == 0 || b < 0 || a >= len || a > b) { sb_bulk(c->out, "", 0); superdb_free(v); return; }
    if (b >= len) b = len - 1;
    sb_bulk(c->out, (const char*)v + a, (size_t)(b - a + 1));
    superdb_free(v);
}

static void h_setrange(call_t *c) {
    const char *k = karg(c, 1);
    int64_t off;
    void *v = NULL;
    char *buf;
    size_t n = 0, vl = c->al[3], nl;
    int rc;
    if (!k) { key_err(c); return; }
    if (!parse_i64(c, 2, &off) || off < 0) { sb_err(c->out, "offset is out of range"); return; }
    if ((uint64_t)off + vl > STR_MAX) { sb_err(c->out, "string exceeds maximum allowed size"); return; }
    rc = fetch_str(c, k, &v, &n);
    if (rc < 0) return;
    if (rc == 0 && vl == 0) { sb_int(c->out, 0); return; }
    nl = n > (size_t)off + vl ? n : (size_t)off + vl;
    buf = (char*)calloc(nl ? nl : 1, 1);
    if (!buf) { superdb_free(v); sb_err(c->out, "out of memory"); return; }
    if (n) memcpy(buf, v, n);
    if (vl) memcpy(buf + off, c->argv[3], vl);
    superdb_free(v);
    rc = superdb_set_opts(c->ctx->db, k, buf, nl, 0, SUPERDB_KEEPTTL, NULL, NULL);
    free(buf);
    if (rc < 0) err_rc(c, rc); else sb_int(c->out, (int64_t)nl);
}

static void h_incrbyfloat(call_t *c) {
    const char *k = karg(c, 1);
    double by, cur = 0, r;
    void *v = NULL;
    size_t n = 0;
    char b[40];
    int rc;
    if (!k) { key_err(c); return; }
    if (!parse_float(c->argv[2], c->al[2], &by)) { sb_err(c->out, "value is not a valid float"); return; }
    rc = fetch_str(c, k, &v, &n);
    if (rc < 0) return;
    if (rc == 1 && !parse_float((const char*)v, n, &cur)) {
        superdb_free(v);
        sb_err(c->out, "value is not a valid float");
        return;
    }
    superdb_free(v);
    r = cur + by;
    if (r - r != 0) { sb_err(c->out, "increment would produce NaN or Infinity"); return; }
    fmt_double(b, sizeof b, r);
    rc = superdb_set_opts(c->ctx->db, k, b, strlen(b), 0, SUPERDB_KEEPTTL, NULL, NULL);
    if (rc < 0) err_rc(c, rc); else sb_bulk_str(c->out, b);
}

/* GETEX key [EX s | PX ms | EXAT s | PXAT ms | PERSIST] */
static void h_getex(call_t *c) {
    const char *k = karg(c, 1);
    void *v = NULL;
    size_t n = 0;
    int rc, mode = 0;       /* 0 none, 1 relative ms, 2 absolute ms, 3 persist */
    int64_t ms = 0, t;
    if (!k) { key_err(c); return; }
    if (c->argc > 2) {
        const char *o = c->argv[2];
        if (sdb_cmd_eq(o, "PERSIST") && c->argc == 3) mode = 3;
        else if (c->argc == 4 && (sdb_cmd_eq(o, "EX") || sdb_cmd_eq(o, "PX"))) {
            if (!parse_ttl(c, 3, sdb_cmd_eq(o, "EX") ? 1000 : 1, &ms)) return;
            mode = 1;
        } else if (c->argc == 4 && (sdb_cmd_eq(o, "EXAT") || sdb_cmd_eq(o, "PXAT"))) {
            if (!parse_i64(c, 3, &t) || t <= 0 || t > TTL_MAX_SEC * 1000) { sb_err(c->out, "invalid expire time"); return; }
            ms = sdb_cmd_eq(o, "EXAT") ? t * 1000 : t;
            mode = 2;
        } else { syntax_err(c); return; }
    }
    rc = fetch_str(c, k, &v, &n);
    if (rc < 0) return;
    if (rc == 0) { sb_nil(c->out); return; }
    if (mode == 1) superdb_expire(c->ctx->db, k, ms);
    else if (mode == 2) superdb_expireat(c->ctx->db, k, ms);
    else if (mode == 3) superdb_persist(c->ctx->db, k);
    sb_bulk(c->out, v, n);
    superdb_free(v);
}

static const unsigned char popcnt8[16] = {0,1,1,2,1,2,2,3,1,2,2,3,2,3,3,4};

static void h_setbit(call_t *c) {
    const char *k = karg(c, 1);
    int64_t off, bit;
    void *v = NULL;
    char *buf;
    size_t n = 0, nl, byte;
    int rc, old, mask;
    if (!k) { key_err(c); return; }
    if (!parse_i64(c, 2, &off) || off < 0 || (uint64_t)(off >> 3) >= STR_MAX) { sb_err(c->out, "bit offset is not an integer or out of range"); return; }
    if (!parse_i64(c, 3, &bit) || (bit != 0 && bit != 1)) { sb_err(c->out, "bit is not an integer or out of range"); return; }
    rc = fetch_str(c, k, &v, &n);
    if (rc < 0) return;
    byte = (size_t)(off >> 3);
    nl = n > byte + 1 ? n : byte + 1;
    buf = (char*)calloc(nl, 1);
    if (!buf) { superdb_free(v); sb_err(c->out, "out of memory"); return; }
    if (n) memcpy(buf, v, n);
    superdb_free(v);
    mask = 0x80 >> (off & 7);
    old = (((unsigned char)buf[byte]) & mask) != 0;
    if (bit) buf[byte] = (char)((unsigned char)buf[byte] | mask);
    else buf[byte] = (char)((unsigned char)buf[byte] & ~mask);
    rc = superdb_set_opts(c->ctx->db, k, buf, nl, 0, SUPERDB_KEEPTTL, NULL, NULL);
    free(buf);
    if (rc < 0) err_rc(c, rc); else sb_int(c->out, old);
}

static void h_getbit(call_t *c) {
    const char *k = karg(c, 1);
    int64_t off;
    void *v = NULL;
    size_t n = 0;
    int rc, bit = 0;
    if (!k) { key_err(c); return; }
    if (!parse_i64(c, 2, &off) || off < 0) { sb_err(c->out, "bit offset is not an integer or out of range"); return; }
    rc = fetch_str(c, k, &v, &n);
    if (rc < 0) return;
    if (rc == 1 && (uint64_t)(off >> 3) < n) bit = (((unsigned char*)v)[off >> 3] & (0x80 >> (off & 7))) != 0;
    superdb_free(v);
    sb_int(c->out, bit);
}

/* BITCOUNT key [start end [BYTE]] */
static void h_bitcount(call_t *c) {
    const char *k = karg(c, 1);
    int64_t a = 0, b = -1, len, i, total = 0;
    void *v = NULL;
    size_t n = 0;
    int rc;
    if (!k) { key_err(c); return; }
    if (c->argc == 3 || c->argc > 5 || (c->argc == 5 && !sdb_cmd_eq(c->argv[4], "BYTE"))) { syntax_err(c); return; }
    if (c->argc >= 4 && (!parse_i64(c, 2, &a) || !parse_i64(c, 3, &b))) { reply_not_int(c); return; }
    rc = fetch_str(c, k, &v, &n);
    if (rc < 0) return;
    len = (int64_t)n;
    if (a < 0) a += len;
    if (b < 0) b += len;
    if (a < 0) a = 0;
    if (b >= len) b = len - 1;
    if (rc == 1) for (i = a; i <= b; i++) {
        unsigned char ch = ((unsigned char*)v)[i];
        total += popcnt8[ch & 15] + popcnt8[ch >> 4];
    }
    superdb_free(v);
    sb_int(c->out, total);
}

/* ---- keys ---- */

static void h_expiretime(call_t *c) {
    const char *k = karg(c, 1);
    int64_t ttl;
    if (!k) { key_err(c); return; }
    ttl = superdb_ttl(c->ctx->db, k);
    if (ttl < 0) { sb_int(c->out, ttl); return; }
    ttl += sdb_now_ms();
    sb_int(c->out, sdb_cmd_eq(c->def->name, "PEXPIRETIME") ? ttl : ttl / 1000);
}

static void h_randomkey(call_t *c) {
    superdb_keys_t ks;
    uint64_t cur = rnd64() & 0xFFFF;
    int pass;
    memset(&ks, 0, sizeof ks);
    for (pass = 0; pass < 2 && ks.count == 0; pass++) {
        do {
            cur = superdb_scan(c->ctx->db, cur, NULL, 16, &ks);
        } while (cur != 0 && cur != UINT64_MAX && ks.count == 0);
        cur = 0;
    }
    if (ks.count) sb_bulk_str(c->out, ks.keys[rnd_below(ks.count)]);
    else sb_nil(c->out);
    superdb_free_keys(&ks);
}

/* Copies any value src -> dst (dst is replaced), carrying the TTL. 1 ok, <0 error. */
static int copy_value(superdb_t *db, const char *src, const char *dst) {
    int type = superdb_type(db, src), rc = 0;
    int64_t ttl = superdb_ttl(db, src);
    superdb_items_t it;
    size_t i;
    superdb_del(db, dst);
    if (type == SUPERDB_T_STRING) {
        void *v = NULL; size_t n = 0;
        rc = superdb_get_ex(db, src, &v, &n);
        if (rc == 1) rc = superdb_set(db, dst, v, n);
        superdb_free(v);
    } else if (type == SUPERDB_T_LIST) {
        if ((rc = superdb_lrange(db, src, 0, -1, &it)) == 0) {
            for (i = 0; i < it.count && rc >= 0; i++) rc = (int)superdb_rpush(db, dst, it.items[i], it.lens[i]);
            superdb_free_items(&it);
        }
    } else if (type == SUPERDB_T_HASH) {
        if ((rc = superdb_hgetall(db, src, &it)) == 0) {
            for (i = 0; i + 1 < it.count && rc >= 0; i += 2)
                rc = superdb_hset(db, dst, it.items[i], it.lens[i], it.items[i + 1], it.lens[i + 1]);
            superdb_free_items(&it);
        }
    } else if (type == SUPERDB_T_SET) {
        if ((rc = superdb_smembers(db, src, &it)) == 0) {
            for (i = 0; i < it.count && rc >= 0; i++) rc = superdb_sadd(db, dst, it.items[i], it.lens[i]);
            superdb_free_items(&it);
        }
    } else if (type == SUPERDB_T_ZSET) {
        double *sc = NULL;
        if ((rc = superdb_zrange(db, src, 0, -1, 0, &it, &sc)) == 0) {
            for (i = 0; i < it.count && rc >= 0; i++) rc = superdb_zadd(db, dst, sc[i], it.items[i], it.lens[i], 0);
            superdb_free_items(&it);
            superdb_free(sc);
        }
    }
    if (rc >= 0 && ttl > 0) superdb_expire(db, dst, ttl);
    return rc < 0 ? rc : 1;
}

/* COPY source destination [REPLACE] */
static void h_copy(call_t *c) {
    const char *s = karg(c, 1), *d = karg(c, 2);
    int replace = 0, rc;
    txn_t t;
    if (!s || !d) { key_err(c); return; }
    if (c->argc == 4 && sdb_cmd_eq(c->argv[3], "REPLACE")) replace = 1;
    else if (c->argc != 3) { syntax_err(c); return; }
    if (strcmp(s, d) == 0) { sb_err(c->out, "source and destination objects are the same"); return; }
    if (!superdb_exists(c->ctx->db, s) || (!replace && superdb_exists(c->ctx->db, d))) { sb_int(c->out, 0); return; }
    txn_open(&t, c->ctx->db);
    rc = copy_value(c->ctx->db, s, d);
    txn_close(&t);
    if (rc < 0) err_rc(c, rc); else sb_int(c->out, 1);
}

static void h_time(call_t *c) {
    int64_t ms = sdb_now_ms();
    char b[24];
    sb_array(c->out, 2);
    snprintf(b, sizeof b, "%" PRId64, ms / 1000);
    sb_bulk_str(c->out, b);
    snprintf(b, sizeof b, "%" PRId64, (ms % 1000) * 1000);
    sb_bulk_str(c->out, b);
}

static void h_select(call_t *c) {
    int64_t n;
    if (!parse_i64(c, 1, &n)) { reply_not_int(c); return; }
    if (n != 0) { sb_err(c->out, "DB index is out of range (SuperDB has a single database)"); return; }
    sb_ok(c->out);
}

/* CLIENT SETNAME|GETNAME|ID|SETINFO ... : enough for stock client libraries. */
static void h_client(call_t *c) {
    const char *sub = c->argv[1];
    if (sdb_cmd_eq(sub, "SETNAME") && c->argc == 3) {
        size_t i;
        if (c->al[2] >= sizeof c->s->name) { sb_err(c->out, "client name too long"); return; }
        for (i = 0; i < c->al[2]; i++)
            if ((unsigned char)c->argv[2][i] <= ' ' || (unsigned char)c->argv[2][i] > '~') {
                sb_err(c->out, "client names cannot contain spaces, newlines or special characters");
                return;
            }
        memcpy(c->s->name, c->argv[2], c->al[2] + 1);
        sb_ok(c->out);
    } else if (sdb_cmd_eq(sub, "GETNAME") && c->argc == 2) {
        if (c->s->name[0]) sb_bulk_str(c->out, c->s->name); else sb_nil(c->out);
    } else if (sdb_cmd_eq(sub, "ID") && c->argc == 2) {
        sb_int(c->out, (int64_t)c->s->id);
    } else if (sdb_cmd_eq(sub, "SETINFO") && c->argc == 4) {
        sb_ok(c->out);
    } else {
        sb_err(c->out, "unknown subcommand or wrong number of arguments for 'client'");
    }
}

/* ---- lists ---- */

/* Rewrites list k as items it[0..n) in one transaction, keeping its TTL. */
static int list_replace(call_t *c, const char *k, const superdb_items_t *it) {
    superdb_t *db = c->ctx->db;
    int64_t ttl = superdb_ttl(db, k);
    size_t i;
    int rc = 0;
    txn_t t;
    txn_open(&t, db);
    superdb_del(db, k);
    for (i = 0; i < it->count && rc >= 0; i++) rc = (int)superdb_rpush(db, k, it->items[i], it->lens[i]);
    if (rc >= 0 && it->count && ttl > 0) superdb_expire(db, k, ttl);
    txn_close(&t);
    return rc < 0 ? rc : 0;
}

/* Loads the whole list. Replies and returns -1 if k is not a usable list. */
static int list_load(call_t *c, const char *k, superdb_items_t *it, int must_exist) {
    int rc = superdb_lrange(c->ctx->db, k, 0, -1, it);
    if (rc < 0) { err_rc(c, rc); return -1; }
    if (must_exist && it->count == 0 && superdb_type(c->ctx->db, k) == SUPERDB_T_NONE) {
        superdb_free_items(it);
        sb_err(c->out, "no such key");
        return -1;
    }
    return 0;
}

static void h_lset(call_t *c) {
    const char *k = karg(c, 1);
    int64_t idx;
    superdb_items_t it;
    int rc;
    if (!k) { key_err(c); return; }
    if (!parse_i64(c, 2, &idx)) { reply_not_int(c); return; }
    if (list_load(c, k, &it, 1) != 0) return;
    if (idx < 0) idx += (int64_t)it.count;
    if (idx < 0 || (size_t)idx >= it.count) { superdb_free_items(&it); sb_err(c->out, "index out of range"); return; }
    {
        void *nv = malloc(c->al[3] ? c->al[3] : 1);
        if (!nv) { superdb_free_items(&it); sb_err(c->out, "out of memory"); return; }
        memcpy(nv, c->argv[3], c->al[3]);
        free(it.items[idx]);
        it.items[idx] = nv;
        it.lens[idx] = c->al[3];
    }
    rc = list_replace(c, k, &it);
    superdb_free_items(&it);
    if (rc < 0) err_rc(c, rc); else sb_ok(c->out);
}

static void h_ltrim(call_t *c) {
    const char *k = karg(c, 1);
    int64_t a, b;
    superdb_items_t it;
    int rc;
    int64_t len;
    if (!k) { key_err(c); return; }
    if (!parse_i64(c, 2, &a) || !parse_i64(c, 3, &b)) { reply_not_int(c); return; }
    len = superdb_llen(c->ctx->db, k);
    if (len < 0) { err_rc(c, (int)len); return; }
    if (len == 0) { sb_ok(c->out); return; }
    rc = superdb_lrange(c->ctx->db, k, a, b, &it);
    if (rc < 0) { err_rc(c, rc); return; }
    if ((int64_t)it.count == len) { superdb_free_items(&it); sb_ok(c->out); return; }
    rc = list_replace(c, k, &it);
    superdb_free_items(&it);
    if (rc < 0) err_rc(c, rc); else sb_ok(c->out);
}

static int item_eq(const superdb_items_t *it, size_t i, const void *p, size_t n) {
    return it->lens[i] == n && (n == 0 || memcmp(it->items[i], p, n) == 0);
}

/* LREM key count element */
static void h_lrem(call_t *c) {
    const char *k = karg(c, 1);
    int64_t count, removed = 0, i;
    superdb_items_t it, keep;
    size_t kept = 0;
    char *gone;
    int rc = 0;
    if (!k) { key_err(c); return; }
    if (!parse_i64(c, 2, &count)) { reply_not_int(c); return; }
    if (list_load(c, k, &it, 0) != 0) return;
    gone = (char*)calloc(it.count ? it.count : 1, 1);
    if (!gone) { superdb_free_items(&it); sb_err(c->out, "out of memory"); return; }
    if (count >= 0) {
        for (i = 0; i < (int64_t)it.count && (count == 0 || removed < count); i++)
            if (item_eq(&it, (size_t)i, c->argv[3], c->al[3])) { gone[i] = 1; removed++; }
    } else {
        for (i = (int64_t)it.count - 1; i >= 0 && removed < -count; i--)
            if (item_eq(&it, (size_t)i, c->argv[3], c->al[3])) { gone[i] = 1; removed++; }
    }
    if (removed) {
        keep.items = (void**)malloc(it.count * sizeof(void*));
        keep.lens = (size_t*)malloc(it.count * sizeof(size_t));
        if (!keep.items || !keep.lens) { free(keep.items); free(keep.lens); free(gone); superdb_free_items(&it); sb_err(c->out, "out of memory"); return; }
        for (i = 0; i < (int64_t)it.count; i++)
            if (!gone[i]) { keep.items[kept] = it.items[i]; keep.lens[kept++] = it.lens[i]; }
        keep.count = kept;
        rc = list_replace(c, k, &keep);
        free(keep.items); free(keep.lens);
    }
    free(gone);
    superdb_free_items(&it);
    if (rc < 0) err_rc(c, rc); else sb_int(c->out, removed);
}

/* LINSERT key BEFORE|AFTER pivot element */
static void h_linsert(call_t *c) {
    const char *k = karg(c, 1);
    superdb_items_t it, out;
    size_t i, p = 0, j;
    int before, found = 0, rc;
    if (!k) { key_err(c); return; }
    if (sdb_cmd_eq(c->argv[2], "BEFORE")) before = 1;
    else if (sdb_cmd_eq(c->argv[2], "AFTER")) before = 0;
    else { syntax_err(c); return; }
    if (list_load(c, k, &it, 0) != 0) return;
    if (it.count == 0) { superdb_free_items(&it); sb_int(c->out, 0); return; }
    for (i = 0; i < it.count && !found; i++)
        if (item_eq(&it, i, c->argv[3], c->al[3])) { found = 1; p = i; }
    if (!found) { superdb_free_items(&it); sb_int(c->out, -1); return; }
    out.count = it.count + 1;
    out.items = (void**)malloc(out.count * sizeof(void*));
    out.lens = (size_t*)malloc(out.count * sizeof(size_t));
    if (!out.items || !out.lens) { free(out.items); free(out.lens); superdb_free_items(&it); sb_err(c->out, "out of memory"); return; }
    {
        void *nv = malloc(c->al[4] ? c->al[4] : 1);
        if (!nv) { free(out.items); free(out.lens); superdb_free_items(&it); sb_err(c->out, "out of memory"); return; }
        memcpy(nv, c->argv[4], c->al[4]);
        for (i = 0, j = 0; i < it.count; i++) {
            if (i == p && before) { out.items[j] = nv; out.lens[j++] = c->al[4]; }
            out.items[j] = it.items[i]; out.lens[j++] = it.lens[i];
            if (i == p && !before) { out.items[j] = nv; out.lens[j++] = c->al[4]; }
        }
        rc = list_replace(c, k, &out);
        free(nv);
    }
    free(out.items); free(out.lens);
    superdb_free_items(&it);
    if (rc < 0) err_rc(c, rc); else sb_int(c->out, (int64_t)out.count);
}

static void h_pushx(call_t *c) {
    const char *k = karg(c, 1);
    int t;
    if (!k) { key_err(c); return; }
    t = superdb_type(c->ctx->db, k);
    if (t == SUPERDB_T_NONE) { sb_int(c->out, 0); return; }
    if (t != SUPERDB_T_LIST) { err_rc(c, SUPERDB_WRONGTYPE); return; }
    if (sdb_cmd_eq(c->def->name, "LPUSHX")) h_lpush(c); else h_rpush(c);
}

/* Moves one element between lists. from_left/to_left pick the ends. */
static void list_move(call_t *c, const char *s, const char *d, int from_left, int to_left) {
    superdb_t *db = c->ctx->db;
    void *v = NULL;
    size_t n = 0;
    int rc, st = superdb_type(db, s), dt = superdb_type(db, d);
    txn_t t;
    if ((st != SUPERDB_T_NONE && st != SUPERDB_T_LIST) || (dt != SUPERDB_T_NONE && dt != SUPERDB_T_LIST)) {
        err_rc(c, SUPERDB_WRONGTYPE); return;
    }
    txn_open(&t, db);
    rc = from_left ? superdb_lpop(db, s, &v, &n) : superdb_rpop(db, s, &v, &n);
    if (rc == 1) {
        int64_t r = to_left ? superdb_lpush(db, d, v, n) : superdb_rpush(db, d, v, n);
        if (r < 0) rc = (int)r;
    }
    txn_close(&t);
    if (rc == 1) sb_bulk(c->out, v, n);
    else if (rc == 0) sb_nil(c->out);
    else err_rc(c, rc);
    superdb_free(v);
}

static void h_rpoplpush(call_t *c) {
    const char *s = karg(c, 1), *d = karg(c, 2);
    if (!s || !d) { key_err(c); return; }
    list_move(c, s, d, 0, 1);
}

/* LMOVE source destination LEFT|RIGHT LEFT|RIGHT */
static void h_lmove(call_t *c) {
    const char *s = karg(c, 1), *d = karg(c, 2);
    int fl, tl;
    if (!s || !d) { key_err(c); return; }
    if (sdb_cmd_eq(c->argv[3], "LEFT")) fl = 1; else if (sdb_cmd_eq(c->argv[3], "RIGHT")) fl = 0; else { syntax_err(c); return; }
    if (sdb_cmd_eq(c->argv[4], "LEFT")) tl = 1; else if (sdb_cmd_eq(c->argv[4], "RIGHT")) tl = 0; else { syntax_err(c); return; }
    list_move(c, s, d, fl, tl);
}

/* ---- hashes ---- */

static void h_hsetnx(call_t *c) {
    const char *k = karg(c, 1);
    void *cur = NULL;
    size_t cn = 0;
    int rc;
    if (!k) { key_err(c); return; }
    rc = superdb_hget(c->ctx->db, k, c->argv[2], c->al[2], &cur, &cn);
    if (rc < 0) { err_rc(c, rc); return; }
    superdb_free(cur);
    if (rc == 1) { sb_int(c->out, 0); return; }
    rc = superdb_hset(c->ctx->db, k, c->argv[2], c->al[2], c->argv[3], c->al[3]);
    if (rc < 0) err_rc(c, rc); else sb_int(c->out, 1);
}

static void h_hmset(call_t *c) {
    const char *k = karg(c, 1);
    int i;
    txn_t t;
    if (!k) { key_err(c); return; }
    if ((c->argc - 2) % 2) { sb_err(c->out, "wrong number of arguments for 'hmset' command"); return; }
    txn_open(&t, c->ctx->db);
    for (i = 2; i < c->argc; i += 2) {
        int r = superdb_hset(c->ctx->db, k, c->argv[i], c->al[i], c->argv[i + 1], c->al[i + 1]);
        if (r < 0) { txn_close(&t); err_rc(c, r); return; }
    }
    txn_close(&t);
    sb_ok(c->out);
}

static void h_hstrlen(call_t *c) {
    const char *k = karg(c, 1);
    void *v = NULL;
    size_t n = 0;
    int rc;
    if (!k) { key_err(c); return; }
    rc = superdb_hget(c->ctx->db, k, c->argv[2], c->al[2], &v, &n);
    if (rc < 0) { err_rc(c, rc); return; }
    superdb_free(v);
    sb_int(c->out, rc == 1 ? (int64_t)n : 0);
}

static void h_hincrbyfloat(call_t *c) {
    const char *k = karg(c, 1);
    double by, cur = 0, r;
    void *v = NULL;
    size_t n = 0;
    char b[40];
    int rc;
    if (!k) { key_err(c); return; }
    if (!parse_float(c->argv[3], c->al[3], &by)) { sb_err(c->out, "value is not a valid float"); return; }
    rc = superdb_hget(c->ctx->db, k, c->argv[2], c->al[2], &v, &n);
    if (rc < 0) { err_rc(c, rc); return; }
    if (rc == 1 && !parse_float((const char*)v, n, &cur)) {
        superdb_free(v);
        sb_err(c->out, "hash value is not a float");
        return;
    }
    superdb_free(v);
    r = cur + by;
    if (r - r != 0) { sb_err(c->out, "increment would produce NaN or Infinity"); return; }
    fmt_double(b, sizeof b, r);
    rc = superdb_hset(c->ctx->db, k, c->argv[2], c->al[2], b, strlen(b));
    if (rc < 0) err_rc(c, rc); else sb_bulk_str(c->out, b);
}

/* ---- sets ---- */

/* Picks up to want distinct entries of refs (partial Fisher-Yates, in place). */
static size_t sample_refs(ref_t *r, size_t n, size_t want) {
    size_t i;
    if (want > n) want = n;
    for (i = 0; i < want; i++) {
        size_t j = i + (size_t)rnd_below(n - i);
        ref_t tmp = r[i]; r[i] = r[j]; r[j] = tmp;
    }
    return want;
}

static ref_t *refs_of(const superdb_items_t *it) {
    ref_t *r = (ref_t*)malloc((it->count ? it->count : 1) * sizeof *r);
    size_t i;
    if (!r) return NULL;
    for (i = 0; i < it->count; i++) { r[i].p = it->items[i]; r[i].n = it->lens[i]; }
    return r;
}

/* SPOP key [count] */
static void h_spop(call_t *c) {
    const char *k = karg(c, 1);
    superdb_items_t it;
    ref_t *r;
    int64_t want = 1;
    size_t n, i;
    int rc;
    txn_t t;
    if (!k) { key_err(c); return; }
    if (c->argc == 3 && (!parse_i64(c, 2, &want) || want < 0)) { sb_err(c->out, "value is out of range, must be positive"); return; }
    rc = superdb_smembers(c->ctx->db, k, &it);
    if (rc < 0) { err_rc(c, rc); return; }
    r = refs_of(&it);
    if (!r) { superdb_free_items(&it); sb_err(c->out, "out of memory"); return; }
    n = sample_refs(r, it.count, (size_t)want);
    txn_open(&t, c->ctx->db);
    for (i = 0; i < n; i++) superdb_srem(c->ctx->db, k, r[i].p, r[i].n);
    txn_close(&t);
    if (c->argc == 3) {
        sb_array(c->out, n);
        for (i = 0; i < n; i++) sb_bulk(c->out, r[i].p, r[i].n);
    } else if (n) sb_bulk(c->out, r[0].p, r[0].n);
    else sb_nil(c->out);
    free(r);
    superdb_free_items(&it);
}

/* SRANDMEMBER key [count]: count < 0 may repeat members. */
static void h_srandmember(call_t *c) {
    const char *k = karg(c, 1);
    superdb_items_t it;
    ref_t *r;
    int64_t want = 1;
    size_t n, i;
    int rc;
    if (!k) { key_err(c); return; }
    if (c->argc == 3 && !parse_i64(c, 2, &want)) { reply_not_int(c); return; }
    rc = superdb_smembers(c->ctx->db, k, &it);
    if (rc < 0) { err_rc(c, rc); return; }
    r = refs_of(&it);
    if (!r) { superdb_free_items(&it); sb_err(c->out, "out of memory"); return; }
    if (c->argc == 2) {
        if (it.count) { ref_t *p = &r[rnd_below(it.count)]; sb_bulk(c->out, p->p, p->n); }
        else sb_nil(c->out);
    } else if (want >= 0) {
        n = sample_refs(r, it.count, (size_t)want);
        sb_array(c->out, n);
        for (i = 0; i < n; i++) sb_bulk(c->out, r[i].p, r[i].n);
    } else if (it.count) {
        n = (size_t)(-want);
        sb_array(c->out, n);
        for (i = 0; i < n; i++) { ref_t *p = &r[rnd_below(it.count)]; sb_bulk(c->out, p->p, p->n); }
    } else sb_array(c->out, 0);
    free(r);
    superdb_free_items(&it);
}

static void h_smove(call_t *c) {
    const char *s = karg(c, 1), *d = karg(c, 2);
    int st, dt, rc;
    txn_t t;
    if (!s || !d) { key_err(c); return; }
    st = superdb_type(c->ctx->db, s); dt = superdb_type(c->ctx->db, d);
    if ((st != SUPERDB_T_NONE && st != SUPERDB_T_SET) || (dt != SUPERDB_T_NONE && dt != SUPERDB_T_SET)) {
        err_rc(c, SUPERDB_WRONGTYPE); return;
    }
    if (superdb_sismember(c->ctx->db, s, c->argv[3], c->al[3]) != 1) { sb_int(c->out, 0); return; }
    if (strcmp(s, d) == 0) { sb_int(c->out, 1); return; }
    txn_open(&t, c->ctx->db);
    rc = superdb_srem(c->ctx->db, s, c->argv[3], c->al[3]);
    if (rc >= 0) rc = superdb_sadd(c->ctx->db, d, c->argv[3], c->al[3]);
    txn_close(&t);
    if (rc < 0) err_rc(c, rc); else sb_int(c->out, 1);
}

/* SINTERSTORE / SUNIONSTORE / SDIFFSTORE destination key [key ...] */
static void h_setstore(call_t *c) {
    const char *d = karg(c, 1);
    setres_t r;
    size_t i;
    int kind = sdb_cmd_eq(c->def->name, "SINTERSTORE") ? 0 : sdb_cmd_eq(c->def->name, "SUNIONSTORE") ? 1 : 2;
    int rc = 0;
    txn_t t;
    if (!d) { key_err(c); return; }
    if (!set_keys_ok(c, 2)) return;
    if (set_eval(c, kind, 2, &r) != 0) { sb_err(c->out, "out of memory"); return; }
    txn_open(&t, c->ctx->db);
    superdb_del(c->ctx->db, d);
    for (i = 0; i < r.n && rc >= 0; i++) rc = superdb_sadd(c->ctx->db, d, r.v[i].p, r.v[i].n);
    txn_close(&t);
    if (rc < 0) err_rc(c, rc); else sb_int(c->out, (int64_t)r.n);
    setres_free(&r);
}

/* SSCAN / HSCAN / ZSCAN key cursor [MATCH pattern] [COUNT n]
 * SuperDB returns the whole (filtered) collection with cursor 0, which every
 * client treats as a completed scan. */
static void h_collscan(call_t *c) {
    const char *k = karg(c, 1);
    const char *pat = NULL;
    size_t plen = 0, i, step = 1, shown = 0;
    superdb_items_t it;
    double *sc = NULL;
    uint64_t cur;
    int rc, ty;
    char b[40];
    if (!k) { key_err(c); return; }
    if (!parse_u64(c, 2, &cur)) { sb_err(c->out, "invalid cursor"); return; }
    for (i = 3; i < (size_t)c->argc; i += 2) {
        if (i + 1 >= (size_t)c->argc) { syntax_err(c); return; }
        if (sdb_cmd_eq(c->argv[i], "MATCH")) { pat = c->argv[i + 1]; plen = c->al[i + 1]; }
        else if (sdb_cmd_eq(c->argv[i], "COUNT")) { int64_t n; if (!parse_i64(c, (int)i + 1, &n) || n < 1) { reply_not_int(c); return; } }
        else { syntax_err(c); return; }
    }
    ty = sdb_cmd_eq(c->def->name, "SSCAN") ? SUPERDB_T_SET : sdb_cmd_eq(c->def->name, "HSCAN") ? SUPERDB_T_HASH : SUPERDB_T_ZSET;
    if (cur != 0) { sb_array(c->out, 2); sb_bulk_str(c->out, "0"); sb_array(c->out, 0); return; }
    memset(&it, 0, sizeof it);
    if (ty == SUPERDB_T_SET) rc = superdb_smembers(c->ctx->db, k, &it);
    else if (ty == SUPERDB_T_HASH) { rc = superdb_hgetall(c->ctx->db, k, &it); step = 2; }
    else { rc = superdb_zrange(c->ctx->db, k, 0, -1, 0, &it, &sc); step = 1; }
    if (rc < 0) { err_rc(c, rc); return; }
    for (i = 0; i < it.count; i += (ty == SUPERDB_T_HASH ? 2 : 1))
        if (!pat || sdb_glob_match(pat, plen, it.items[i], it.lens[i])) shown++;
    sb_array(c->out, 2);
    sb_bulk_str(c->out, "0");
    sb_array(c->out, shown * (ty == SUPERDB_T_SET ? 1 : 2));
    for (i = 0; i < it.count; i += step) {
        if (pat && !sdb_glob_match(pat, plen, it.items[i], it.lens[i])) continue;
        sb_bulk(c->out, it.items[i], it.lens[i]);
        if (ty == SUPERDB_T_HASH) sb_bulk(c->out, it.items[i + 1], it.lens[i + 1]);
        else if (ty == SUPERDB_T_ZSET) { fmt_double(b, sizeof b, sc[i]); sb_bulk_str(c->out, b); }
    }
    superdb_free_items(&it);
    superdb_free(sc);
}

/* ---- sorted sets ---- */

static void zrem_all(call_t *c, const char *k, superdb_items_t *it, int64_t *removed) {
    size_t i;
    txn_t t;
    txn_open(&t, c->ctx->db);
    for (i = 0; i < it->count; i++) *removed += superdb_zrem(c->ctx->db, k, it->items[i], it->lens[i]) == 1;
    txn_close(&t);
}

static void h_zremrangebyrank(call_t *c) {
    const char *k = karg(c, 1);
    int64_t a, b, removed = 0;
    superdb_items_t it;
    int rc;
    if (!k) { key_err(c); return; }
    if (!parse_i64(c, 2, &a) || !parse_i64(c, 3, &b)) { reply_not_int(c); return; }
    rc = superdb_zrange(c->ctx->db, k, a, b, 0, &it, NULL);
    if (rc < 0) { err_rc(c, rc); return; }
    zrem_all(c, k, &it, &removed);
    superdb_free_items(&it);
    sb_int(c->out, removed);
}

static void h_zremrangebyscore(call_t *c) {
    const char *k = karg(c, 1);
    double lo, hi;
    int loe, hie, rc;
    int64_t removed = 0;
    superdb_items_t it;
    if (!k) { key_err(c); return; }
    if (!parse_bound(c, 2, &lo, &loe) || !parse_bound(c, 3, &hi, &hie)) { sb_err(c->out, "min or max is not a float"); return; }
    rc = superdb_zrangebyscore(c->ctx->db, k, lo, loe, hi, hie, 0, 0, -1, &it, NULL);
    if (rc < 0) { err_rc(c, rc); return; }
    zrem_all(c, k, &it, &removed);
    superdb_free_items(&it);
    sb_int(c->out, removed);
}

static void h_zmscore(call_t *c) {
    const char *k = karg(c, 1);
    int i, rc;
    double s;
    if (!k) { key_err(c); return; }
    rc = superdb_type(c->ctx->db, k);
    if (rc != SUPERDB_T_NONE && rc != SUPERDB_T_ZSET) { err_rc(c, SUPERDB_WRONGTYPE); return; }
    sb_array(c->out, (size_t)(c->argc - 2));
    for (i = 2; i < c->argc; i++) {
        rc = superdb_zscore(c->ctx->db, k, c->argv[i], c->al[i], &s);
        if (rc == 1) reply_score(c->out, s); else sb_nil(c->out);
    }
}

typedef struct { const void *m; size_t ml; double s; } zent_t;

static int zent_cmp(const void *a, const void *b) {
    const zent_t *x = (const zent_t*)a, *y = (const zent_t*)b;
    int r = memcmp(x->m, y->m, x->ml < y->ml ? x->ml : y->ml);
    if (r) return r;
    return x->ml == y->ml ? 0 : x->ml < y->ml ? -1 : 1;
}

/* ZUNIONSTORE|ZINTERSTORE destination numkeys key [key ...]
 *   [WEIGHTS w [w ...]] [AGGREGATE SUM|MIN|MAX] */
static void h_zstore(call_t *c) {
    const char *d = karg(c, 1);
    int inter = sdb_cmd_eq(c->def->name, "ZINTERSTORE");
    int64_t nk;
    int i, aggr = 0, pos, rc = 0;
    double *w = NULL;
    superdb_items_t *its = NULL;
    double **scs = NULL;
    zent_t *ents = NULL;
    size_t total = 0, n = 0, g, j, nout = 0;
    txn_t t;
    if (!d) { key_err(c); return; }
    if (!parse_i64(c, 2, &nk) || nk < 1 || nk > c->argc - 3) { sb_err(c->out, "at least 1 input key is needed, and numkeys must match the keys given"); return; }
    for (i = 3; i < 3 + (int)nk; i++) if (!karg(c, i)) { key_err(c); return; }
    w = (double*)malloc((size_t)nk * sizeof *w);
    its = (superdb_items_t*)calloc((size_t)nk, sizeof *its);
    scs = (double**)calloc((size_t)nk, sizeof *scs);
    if (!w || !its || !scs) { sb_err(c->out, "out of memory"); goto done; }
    for (i = 0; i < nk; i++) w[i] = 1.0;
    for (pos = 3 + (int)nk; pos < c->argc;) {
        if (sdb_cmd_eq(c->argv[pos], "WEIGHTS") && pos + (int)nk <= c->argc - 1) {
            for (i = 0; i < nk; i++)
                if (!parse_float(c->argv[pos + 1 + i], c->al[pos + 1 + i], &w[i])) { sb_err(c->out, "weight value is not a float"); goto done; }
            pos += 1 + (int)nk;
        } else if (sdb_cmd_eq(c->argv[pos], "AGGREGATE") && pos + 1 < c->argc) {
            if (sdb_cmd_eq(c->argv[pos + 1], "SUM")) aggr = 0;
            else if (sdb_cmd_eq(c->argv[pos + 1], "MIN")) aggr = 1;
            else if (sdb_cmd_eq(c->argv[pos + 1], "MAX")) aggr = 2;
            else { syntax_err(c); goto done; }
            pos += 2;
        } else { syntax_err(c); goto done; }
    }
    for (i = 0; i < nk; i++) {
        rc = superdb_zrange(c->ctx->db, c->argv[3 + i], 0, -1, 0, &its[i], &scs[i]);
        if (rc < 0) { err_rc(c, rc); goto done; }
        total += its[i].count;
    }
    ents = (zent_t*)malloc((total ? total : 1) * sizeof *ents);
    if (!ents) { sb_err(c->out, "out of memory"); goto done; }
    for (i = 0; i < nk; i++)
        for (j = 0; j < its[i].count; j++, n++) {
            double s = scs[i][j] * w[i];
            if (s != s) s = 0;                      /* inf * 0 */
            ents[n].m = its[i].items[j]; ents[n].ml = its[i].lens[j]; ents[n].s = s;
        }
    qsort(ents, n, sizeof *ents, zent_cmp);
    /* fold equal members in place; ents[0..nout) become the result */
    for (g = 0; g < n;) {
        size_t e = g + 1;
        double acc = ents[g].s;
        while (e < n && zent_cmp(&ents[g], &ents[e]) == 0) {
            if (aggr == 0) { acc += ents[e].s; if (acc != acc) acc = 0; }
            else if (aggr == 1) { if (ents[e].s < acc) acc = ents[e].s; }
            else if (ents[e].s > acc) acc = ents[e].s;
            e++;
        }
        if (!inter || (int64_t)(e - g) == nk) { ents[nout] = ents[g]; ents[nout].s = acc; nout++; }
        g = e;
    }
    txn_open(&t, c->ctx->db);
    superdb_del(c->ctx->db, d);
    for (j = 0; j < nout && rc >= 0; j++) rc = superdb_zadd(c->ctx->db, d, ents[j].s, ents[j].m, ents[j].ml, 0);
    txn_close(&t);
    if (rc < 0) err_rc(c, rc); else sb_int(c->out, (int64_t)nout);
done:
    for (i = 0; its && i < nk; i++) { superdb_free_items(&its[i]); if (scs) superdb_free(scs[i]); }
    free(ents); free(w); free(its); free(scs);
}

/* ---------------- transactions ---------------- */

static void h_multi(call_t *c) {
    if (c->s->in_multi) { sb_err(c->out, "MULTI calls can not be nested"); return; }
    c->s->in_multi = 1;
    sb_ok(c->out);
}

static void session_clear_queue(sdb_session_t *s) {
    size_t i;
    for (i = 0; i < s->nq; i++) sdb_free_argv(s->q[i].argv, s->q[i].arglen, s->q[i].argc);
    s->nq = 0;
}

static void h_discard(call_t *c) {
    if (!c->s->in_multi) { sb_err(c->out, "DISCARD without MULTI"); return; }
    session_clear_queue(c->s);
    c->s->in_multi = 0;
    sb_ok(c->out);
}

static void h_exec(call_t *c) {
    sdb_session_t *s = c->s;
    size_t i, n;
    int txn = 0;
    if (!s->in_multi) { sb_err(c->out, "EXEC without MULTI"); return; }
    s->in_multi = 0;
    n = s->nq;
    sb_array(c->out, n);
    /* One TXN group makes the writes atomic on disk. Read-only batches must not
     * touch the log, least of all on a replica mirroring the primary's bytes. */
    for (i = 0; i < n && !c->ctx->readonly && !txn; i++) {
        const cmd_def_t *def = cmd_lookup(s->q[i].argv[0]);
        if (def && def->write) txn = superdb_txn_begin(c->ctx->db) == 0;
    }
    for (i = 0; i < n; i++) {
        sdb_queued_t *q = &s->q[i];
        int dquit = 0;
        const cmd_def_t *def = cmd_lookup(q->argv[0]);
        if (!def) sb_err(c->out, "unknown command");
        else run_cmd(c->ctx, s, def, q->argv, q->arglen, q->argc, c->out, &dquit);
        sdb_free_argv(q->argv, q->arglen, q->argc);
    }
    if (txn) superdb_txn_commit(c->ctx->db);
    s->nq = 0;
}

/* ---------------- observability ---------------- */

static void slowlog_add(sdb_ctx_t *ctx, call_t *c, int64_t usec) {
    slow_ent_t *e = &ctx->slow[ctx->slow_head];
    int i, n = c->argc < SLOWLOG_ARGS ? c->argc : SLOWLOG_ARGS;
    e->id = ctx->slow_next_id++;
    e->ts_sec = sdb_now_ms() / 1000;
    e->usec = usec;
    e->argc = c->argc;
    for (i = 0; i < n; i++) {
        size_t l = c->al[i] < SLOWLOG_ARG_BYTES ? c->al[i] : SLOWLOG_ARG_BYTES - 1;
        memcpy(e->args[i], c->argv[i], l);
        e->args[i][l] = '\0';
        e->alen[i] = l;
    }
    ctx->slow_head = (ctx->slow_head + 1) % SLOWLOG_MAX;
    if (ctx->slow_count < SLOWLOG_MAX) ctx->slow_count++;
}

static void h_slowlog(call_t *c) {
    sdb_ctx_t *ctx = c->ctx;
    if (sdb_cmd_eq(c->argv[1], "RESET") && c->argc == 2) {
        sdb_mutex_lock(&ctx->mu);
        ctx->slow_count = 0;
        sdb_mutex_unlock(&ctx->mu);
        sb_ok(c->out);
    } else if (sdb_cmd_eq(c->argv[1], "LEN") && c->argc == 2) {
        sdb_mutex_lock(&ctx->mu);
        sb_int(c->out, (int64_t)ctx->slow_count);
        sdb_mutex_unlock(&ctx->mu);
    } else if (sdb_cmd_eq(c->argv[1], "GET") && (c->argc == 2 || c->argc == 3)) {
        int64_t want = 10, i;
        int64_t take;
        if (c->argc == 3 && (!parse_i64(c, 2, &want) || want < 0)) {
            sb_err(c->out, "count must be >= 0"); return;
        }
        sdb_mutex_lock(&ctx->mu);
        take = (int64_t)ctx->slow_count < want ? (int64_t)ctx->slow_count : want;
        sb_array(c->out, (size_t)take);
        for (i = 0; i < take; i++) {   /* newest first */
            size_t idx = (ctx->slow_head + SLOWLOG_MAX - 1 - (size_t)i) % SLOWLOG_MAX;
            slow_ent_t *e = &ctx->slow[idx];
            int a, na = e->argc < SLOWLOG_ARGS ? e->argc : SLOWLOG_ARGS;
            sb_array(c->out, 4);
            sb_int(c->out, (int64_t)e->id);
            sb_int(c->out, e->ts_sec);
            sb_int(c->out, e->usec);
            sb_array(c->out, (size_t)na);
            for (a = 0; a < na; a++) sb_bulk(c->out, e->args[a], e->alen[a]);
        }
        sdb_mutex_unlock(&ctx->mu);
    } else {
        sb_err(c->out, "SLOWLOG GET [count] | LEN | RESET");
    }
}

/* SYNCLOG <gen> <offset> [max]: raw log bytes for replicas.
 * Reply: *3 $gen $total $data  (data is nil when gen does not match). */
static void h_synclog(call_t *c) {
    uint64_t gen, off, maxb = SYNCLOG_DEFAULT, total = 0, rgen = 0;
    void *buf = NULL;
    size_t n = 0;
    int rc;
    char g[32], t[32];
    int gl, tl;
    if (!parse_u64(c, 1, &gen) || !parse_u64(c, 2, &off)) { sb_err(c->out, "bad SYNCLOG arguments"); return; }
    if (c->argc == 4 && (!parse_u64(c, 3, &maxb) || maxb == 0)) { sb_err(c->out, "bad SYNCLOG max"); return; }
    if (maxb > SYNCLOG_MAX) maxb = SYNCLOG_MAX;
    rc = superdb_log_read(c->ctx->db, off, (size_t)maxb, &buf, &n, &total, &rgen);
    gl = snprintf(g, sizeof g, "%" PRIu64, rgen);
    tl = snprintf(t, sizeof t, "%" PRIu64, total);
    sb_array(c->out, 3);
    sb_bulk(c->out, g, (size_t)gl);
    sb_bulk(c->out, t, (size_t)tl);
    if (rgen != gen) {
        sb_nil(c->out);
    } else if (off > total) {
        sb_err(c->out, "offset is past the end of the log");
    } else if (rc != 0) {
        sb_err(c->out, "offset is past the end of the log");
    } else {
        sb_bulk(c->out, buf, n);
    }
    superdb_free(buf);
}

static void h_command(call_t *c) {
    size_t n = 0, i;
    const cmd_def_t *tab = cmd_table(&n);
    sb_array(c->out, n);
    for (i = 0; i < n; i++) sb_bulk_str(c->out, tab[i].name);
}

/* ---------------- command table ---------------- */



/* ---------------- Pub/Sub ---------------- */

static int ps_has_locked(sdb_ctx_t *ctx, sdb_session_t *s, const char *n, size_t nl, int pat) {
    size_t i;
    for (i = 0; i < ctx->nsubs; i++) {
        ps_sub_t *e = &ctx->subs[i];
        if (e->s == s && e->pattern == pat && e->nlen == nl && memcmp(e->name, n, nl) == 0) return 1;
    }
    return 0;
}

/* 0 ok (added or already there), -1 out of memory. */
static int ps_add_locked(sdb_ctx_t *ctx, sdb_session_t *s, const char *n, size_t nl, int pat) {
    ps_sub_t *e;
    if (ps_has_locked(ctx, s, n, nl, pat)) return 0;
    if (ctx->nsubs == ctx->subcap) {
        size_t nc = ctx->subcap ? ctx->subcap * 2 : 16;
        ps_sub_t *ns = (ps_sub_t*)realloc(ctx->subs, nc * sizeof *ns);
        if (!ns) return -1;
        ctx->subs = ns;
        ctx->subcap = nc;
    }
    e = &ctx->subs[ctx->nsubs];
    e->name = (char*)malloc(nl + 1);
    if (!e->name) return -1;
    memcpy(e->name, n, nl);
    e->name[nl] = '\0';
    e->nlen = nl;
    e->pattern = pat;
    e->s = s;
    ctx->nsubs++;
    s->nsubs++;
    return 0;
}

static void ps_del_at_locked(sdb_ctx_t *ctx, size_t i) {
    ctx->subs[i].s->nsubs--;
    free(ctx->subs[i].name);
    ctx->subs[i] = ctx->subs[--ctx->nsubs];
}

/* 1 removed, 0 was not subscribed. */
static int ps_del_locked(sdb_ctx_t *ctx, sdb_session_t *s, const char *n, size_t nl, int pat) {
    size_t i;
    for (i = 0; i < ctx->nsubs; i++) {
        ps_sub_t *e = &ctx->subs[i];
        if (e->s == s && e->pattern == pat && e->nlen == nl && memcmp(e->name, n, nl) == 0) {
            ps_del_at_locked(ctx, i);
            return 1;
        }
    }
    return 0;
}

/* *3 kind name count  (subscribe / unsubscribe confirmations) */
static void ps_confirm(sbuf_t *out, const char *kind, const char *n, size_t nl, size_t count) {
    sb_array(out, 3);
    sb_bulk_str(out, kind);
    if (n) sb_bulk(out, n, nl); else sb_nil(out);
    sb_int(out, (int64_t)count);
}

/* SUBSCRIBE / PSUBSCRIBE channel [channel ...] */
static void h_subscribe(call_t *c) {
    int pat = c->def->name[0] == 'P', i;
    sdb_ctx_t *ctx = c->ctx;
    if (!c->s->push) { sb_err(c->out, "Pub/Sub is not available on this connection"); return; }
    if (c->s->in_multi) { sb_err(c->out, "SUBSCRIBE inside MULTI is not allowed"); return; }
    sdb_mutex_lock(&ctx->ps_mu);
    for (i = 1; i < c->argc; i++) {
        if (ps_add_locked(ctx, c->s, c->argv[i], c->al[i], pat) != 0) {
            sdb_mutex_unlock(&ctx->ps_mu);
            sb_err(c->out, "out of memory");
            return;
        }
        ps_confirm(c->out, pat ? "psubscribe" : "subscribe", c->argv[i], c->al[i], c->s->nsubs);
    }
    sdb_mutex_unlock(&ctx->ps_mu);
}

/* UNSUBSCRIBE / PUNSUBSCRIBE [channel ...]  (no arguments = all of that kind) */
static void h_unsubscribe(call_t *c) {
    int pat = c->def->name[0] == 'P', i;
    const char *kind = pat ? "punsubscribe" : "unsubscribe";
    sdb_ctx_t *ctx = c->ctx;
    sdb_mutex_lock(&ctx->ps_mu);
    if (c->argc == 1) {
        size_t j = 0, replied = 0;
        while (j < ctx->nsubs) {
            ps_sub_t *e = &ctx->subs[j];
            if (e->s == c->s && e->pattern == pat) {
                char *n = e->name;
                size_t nl = e->nlen;
                e->name = NULL;
                ctx->subs[j].s->nsubs--;
                ctx->subs[j] = ctx->subs[--ctx->nsubs];
                ps_confirm(c->out, kind, n, nl, c->s->nsubs);
                free(n);
                replied++;
            } else j++;
        }
        if (!replied) ps_confirm(c->out, kind, NULL, 0, c->s->nsubs);
    } else {
        for (i = 1; i < c->argc; i++) {
            ps_del_locked(ctx, c->s, c->argv[i], c->al[i], pat);
            ps_confirm(c->out, kind, c->argv[i], c->al[i], c->s->nsubs);
        }
    }
    sdb_mutex_unlock(&ctx->ps_mu);
}

/* PUBLISH channel message -> number of subscriptions that received it.
 * Delivery goes through each subscriber's push callback, which only queues:
 * a slow subscriber never stalls the publisher. */
static void h_publish(call_t *c) {
    sdb_ctx_t *ctx = c->ctx;
    const char *ch = c->argv[1], *msg = c->argv[2];
    size_t cl = c->al[1], ml = c->al[2], i;
    int64_t receivers = 0;
    sbuf_t m;
    sb_init(&m);
    sdb_mutex_lock(&ctx->ps_mu);
    for (i = 0; i < ctx->nsubs; i++) {
        ps_sub_t *e = &ctx->subs[i];
        if (e->pattern) {
            if (!sdb_glob_match(e->name, e->nlen, ch, cl)) continue;
            m.len = 0;
            sb_array(&m, 4);
            sb_bulk(&m, "pmessage", 8);
            sb_bulk(&m, e->name, e->nlen);
        } else {
            if (e->nlen != cl || memcmp(e->name, ch, cl) != 0) continue;
            m.len = 0;
            sb_array(&m, 3);
            sb_bulk(&m, "message", 7);
        }
        sb_bulk(&m, ch, cl);
        sb_bulk(&m, msg, ml);
        e->s->push(e->s->push_ud, m.data, m.len);
        receivers++;
    }
    ctx->published++;
    sdb_mutex_unlock(&ctx->ps_mu);
    sb_free(&m);
    sb_int(c->out, receivers);
}

/* PUBSUB CHANNELS [pattern] | NUMSUB [channel ...] | NUMPAT */
static void h_pubsub(call_t *c) {
    sdb_ctx_t *ctx = c->ctx;
    const char *sub = c->argv[1];
    size_t i, j;
    sdb_mutex_lock(&ctx->ps_mu);
    if (sdb_cmd_eq(sub, "CHANNELS") && c->argc <= 3) {
        /* distinct channel names (not patterns), optionally filtered by a glob */
        sbuf_t names;
        size_t count = 0;
        sb_init(&names);
        for (i = 0; i < ctx->nsubs; i++) {
            ps_sub_t *e = &ctx->subs[i];
            int dup = 0;
            if (e->pattern) continue;
            if (c->argc == 3 && !sdb_glob_match(c->argv[2], c->al[2], e->name, e->nlen)) continue;
            for (j = 0; j < i && !dup; j++)
                dup = !ctx->subs[j].pattern && ctx->subs[j].nlen == e->nlen &&
                      memcmp(ctx->subs[j].name, e->name, e->nlen) == 0;
            if (dup) continue;
            sb_bulk(&names, e->name, e->nlen);
            count++;
        }
        sb_array(c->out, count);
        if (names.len) sb_append(c->out, names.data, names.len);
        sb_free(&names);
    } else if (sdb_cmd_eq(sub, "NUMSUB")) {
        int a;
        sb_array(c->out, (size_t)(2 * (c->argc - 2)));
        for (a = 2; a < c->argc; a++) {
            int64_t n = 0;
            for (i = 0; i < ctx->nsubs; i++)
                if (!ctx->subs[i].pattern && ctx->subs[i].nlen == c->al[a] &&
                    memcmp(ctx->subs[i].name, c->argv[a], c->al[a]) == 0) n++;
            sb_bulk(c->out, c->argv[a], c->al[a]);
            sb_int(c->out, n);
        }
    } else if (sdb_cmd_eq(sub, "NUMPAT") && c->argc == 2) {
        int64_t n = 0;
        for (i = 0; i < ctx->nsubs; i++) n += ctx->subs[i].pattern;
        sb_int(c->out, n);
    } else {
        sb_err(c->out, "unknown PUBSUB subcommand (try CHANNELS, NUMSUB or NUMPAT)");
    }
    sdb_mutex_unlock(&ctx->ps_mu);
}

/* While subscribed, RESP2 clients may only manage subscriptions, PING or QUIT. */
static int allowed_while_subscribed(const char *name) {
    return sdb_cmd_eq(name, "SUBSCRIBE") || sdb_cmd_eq(name, "PSUBSCRIBE") ||
           sdb_cmd_eq(name, "UNSUBSCRIBE") || sdb_cmd_eq(name, "PUNSUBSCRIBE") ||
           sdb_cmd_eq(name, "PING") || sdb_cmd_eq(name, "QUIT") || sdb_cmd_eq(name, "EXIT");
}

void sdb_session_set_push(sdb_session_t *s, sdb_push_fn fn, void *ud) {
    s->push = fn;
    s->push_ud = ud;
}

int sdb_session_subscribed(sdb_session_t *s) {
    /* nsubs is only ever changed by commands on this session, i.e. on the
     * calling thread, so no lock (this runs before every recv) */
    return s->nsubs > 0;
}

void sdb_session_unsubscribe_all(sdb_session_t *s) {
    sdb_ctx_t *ctx = s->ctx;
    size_t i = 0;
    if (!ctx) return;
    sdb_mutex_lock(&ctx->ps_mu);
    while (i < ctx->nsubs) {
        if (ctx->subs[i].s == s) ps_del_at_locked(ctx, i);
        else i++;
    }
    sdb_mutex_unlock(&ctx->ps_mu);
}

/* ---------------- 2.3 commands ---------------- */

/* SMISMEMBER key member [member ...] -> array of 0/1 */
static void h_smismember(call_t *c) {
    const char *k = karg(c, 1);
    int i, t;
    if (!k) { key_err(c); return; }
    t = superdb_type(c->ctx->db, k);
    if (t != SUPERDB_T_NONE && t != SUPERDB_T_SET) { err_rc(c, SUPERDB_WRONGTYPE); return; }
    sb_array(c->out, (size_t)(c->argc - 2));
    for (i = 2; i < c->argc; i++)
        sb_int(c->out, superdb_sismember(c->ctx->db, k, c->argv[i], c->al[i]) == 1);
}

/* SINTERCARD numkeys key [key ...] [LIMIT limit] -> size of the intersection,
 * stopping early at limit (0 = no limit). */
static void h_sintercard(call_t *c) {
    int64_t nk, limit = 0;
    int argc_all = c->argc, last;
    setres_t r;
    if (!parse_i64(c, 1, &nk) || nk <= 0) { sb_err(c->out, "numkeys should be greater than 0"); return; }
    if (nk > c->argc - 2) { sb_err(c->out, "Number of keys can't be greater than number of args"); return; }
    last = 2 + (int)nk;
    if (last < c->argc) {
        if (last + 2 != c->argc || !sdb_cmd_eq(c->argv[last], "LIMIT")) { syntax_err(c); return; }
        if (!parse_i64(c, last + 1, &limit) || limit < 0) { sb_err(c->out, "LIMIT can't be negative"); return; }
    }
    c->argc = last;                     /* set_* helpers read keys up to argc */
    if (!set_keys_ok(c, 2)) { c->argc = argc_all; return; }
    if (set_eval(c, 0, 2, &r) != 0) { c->argc = argc_all; sb_err(c->out, "out of memory"); return; }
    c->argc = argc_all;
    sb_int(c->out, (int64_t)(limit && r.n > (size_t)limit ? (size_t)limit : r.n));
    setres_free(&r);
}

/* LPOS key element [RANK rank] [COUNT num] [MAXLEN len] */
static void h_lpos(call_t *c) {
    const char *k = karg(c, 1);
    int64_t rank = 1, count = -1, maxlen = 0, matches = 0, emitted = 0;
    superdb_items_t it;
    size_t n, scanned;
    int i, rc;
    sbuf_t hits;
    if (!k) { key_err(c); return; }
    for (i = 3; i < c->argc; i += 2) {
        int64_t v;
        if (i + 1 >= c->argc) { syntax_err(c); return; }
        if (!parse_i64(c, i + 1, &v)) { reply_not_int(c); return; }
        if (sdb_cmd_eq(c->argv[i], "RANK")) {
            if (v == 0 || v == INT64_MIN) {
                sb_err(c->out, "RANK can't be zero: use 1 to start from the first match, 2 from the second ... or use negative to start from the end of the list");
                return;
            }
            rank = v;
        } else if (sdb_cmd_eq(c->argv[i], "COUNT")) {
            if (v < 0) { sb_err(c->out, "COUNT can't be negative"); return; }
            count = v;
        } else if (sdb_cmd_eq(c->argv[i], "MAXLEN")) {
            if (v < 0) { sb_err(c->out, "MAXLEN can't be negative"); return; }
            maxlen = v;
        } else { syntax_err(c); return; }
    }
    rc = superdb_lrange(c->ctx->db, k, 0, -1, &it);
    if (rc < 0) { err_rc(c, rc); return; }
    n = it.count;
    sb_init(&hits);
    for (scanned = 0; scanned < n; scanned++) {
        size_t idx = rank > 0 ? scanned : n - 1 - scanned;
        if (maxlen && (int64_t)scanned >= maxlen) break;
        if (it.lens[idx] != c->al[2] || memcmp(it.items[idx], c->argv[2], c->al[2]) != 0) continue;
        if (++matches < (rank > 0 ? rank : -rank)) continue;
        sb_int(&hits, (int64_t)idx);
        emitted++;
        if (count < 0 || (count > 0 && emitted >= count)) break;
    }
    if (count < 0) {
        if (emitted) sb_append(c->out, hits.data, hits.len);
        else sb_nil(c->out);
    } else {
        sb_array(c->out, (size_t)emitted);
        if (hits.len) sb_append(c->out, hits.data, hits.len);
    }
    sb_free(&hits);
    superdb_free_items(&it);
}

/* Shared by HRANDFIELD (pairs = 1: items are field,value pairs) and
 * ZRANDMEMBER (zset = 1: items are members, scores parallel). count < 0 may repeat; count >= 0 returns distinct picks. */
static void reply_random_pick(call_t *c, const superdb_items_t *it, int zset,
                              const double *scores, int has_count, int64_t count, int with) {
    size_t total = zset ? it->count : it->count / 2, n, i;
    size_t *idx;
    if (!has_count) {
        size_t j;
        if (!total) { sb_nil(c->out); return; }
        j = (size_t)rnd_below(total);
        if (zset) sb_bulk(c->out, it->items[j], it->lens[j]);
        else sb_bulk(c->out, it->items[2 * j], it->lens[2 * j]);
        return;
    }
    if (count >= 0) n = (size_t)count < total ? (size_t)count : total;
    else n = total ? (size_t)(-count) : 0;
    if (count < 0 && n > 1000000) { sb_err(c->out, "value is out of range"); return; }
    idx = (size_t*)malloc((n ? n : 1) * sizeof *idx);
    if (!idx) { sb_err(c->out, "out of memory"); return; }
    if (count >= 0) {
        size_t *all = (size_t*)malloc((total ? total : 1) * sizeof *all);
        if (!all) { free(idx); sb_err(c->out, "out of memory"); return; }
        for (i = 0; i < total; i++) all[i] = i;
        for (i = 0; i < n; i++) {            /* partial Fisher-Yates */
            size_t j = i + (size_t)rnd_below(total - i), t = all[i];
            all[i] = all[j]; all[j] = t;
            idx[i] = all[i];
        }
        free(all);
    } else {
        for (i = 0; i < n; i++) idx[i] = (size_t)rnd_below(total);
    }
    sb_array(c->out, with ? 2 * n : n);
    for (i = 0; i < n; i++) {
        size_t j = idx[i];
        if (zset) {
            sb_bulk(c->out, it->items[j], it->lens[j]);
            if (with && scores) reply_score(c->out, scores[j]);
        } else {
            sb_bulk(c->out, it->items[2 * j], it->lens[2 * j]);
            if (with) sb_bulk(c->out, it->items[2 * j + 1], it->lens[2 * j + 1]);
        }
    }
    free(idx);
}

static int parse_rand_args(call_t *c, const char *with_word, int64_t *count, int *with) {
    *count = 1; *with = 0;
    if (c->argc >= 3 && !parse_i64(c, 2, count)) { reply_not_int(c); return 0; }
    if (c->argc == 4) {
        if (!sdb_cmd_eq(c->argv[3], with_word)) { syntax_err(c); return 0; }
        *with = 1;
    }
    return 1;
}

/* HRANDFIELD key [count [WITHVALUES]] */
static void h_hrandfield(call_t *c) {
    const char *k = karg(c, 1);
    superdb_items_t it;
    int64_t count;
    int with, rc;
    if (!k) { key_err(c); return; }
    if (!parse_rand_args(c, "WITHVALUES", &count, &with)) return;
    rc = superdb_hgetall(c->ctx->db, k, &it);
    if (rc < 0) { err_rc(c, rc); return; }
    reply_random_pick(c, &it, 0, NULL, c->argc >= 3, count, with);
    superdb_free_items(&it);
}

/* ZRANDMEMBER key [count [WITHSCORES]] */
static void h_zrandmember(call_t *c) {
    const char *k = karg(c, 1);
    superdb_items_t it;
    double *sc = NULL;
    int64_t count;
    int with, rc;
    if (!k) { key_err(c); return; }
    if (!parse_rand_args(c, "WITHSCORES", &count, &with)) return;
    rc = superdb_zrange(c->ctx->db, k, 0, -1, 0, &it, &sc);
    if (rc < 0) { err_rc(c, rc); return; }
    reply_random_pick(c, &it, 1, sc, c->argc >= 3, count, with);
    superdb_free(sc);
    superdb_free_items(&it);
}

static const cmd_def_t cmd_tab[] = {
    {"PING",        h_ping,        1, 2,  0, 0, 0, 1},
    {"ECHO",        h_echo,        2, 2,  0, 0, 0, 1},
    {"AUTH",        h_auth,        2, 2,  0, 1, 0, 0},
    {"QUIT",        h_quit,        1, 1,  0, 1, 0, 0},
    {"EXIT",        h_quit,        1, 1,  0, 1, 0, 0},
    {"SHUTDOWN",    h_shutdown,    1, 1,  0, 0, 0, 0},
    {"SET",         h_set,         3, -1, 1, 0, 0, 0},
    {"SETEX",       h_setex,       4, 4,  1, 0, 0, 0},
    {"PSETEX",      h_setex,       4, 4,  1, 0, 0, 0},
    {"MGET",        h_mget,        2, -1, 0, 0, 0, 1},
    {"MSET",        h_mset,        3, -1, 1, 0, 0, 0},
    {"APPEND",      h_append,      3, 3,  1, 0, 0, 0},
    {"STRLEN",      h_strlen,      2, 2,  0, 0, 0, 1},
    {"GETDEL",      h_getdel,      2, 2,  1, 0, 0, 0},
    {"SETNX",       h_setnx,       3, 3,  1, 0, 0, 0},
    {"GET",         h_get,         2, 2,  0, 0, 0, 1},
    {"GETSET",      h_getset,      3, 3,  1, 0, 0, 0},
    {"MSETNX",      h_msetnx,      3, -1, 1, 0, 0, 0},
    {"DEL",         h_del,         2, -1, 1, 0, 0, 0},
    {"UNLINK",      h_del,         2, -1, 1, 0, 0, 0},
    {"EXISTS",      h_exists,      2, -1, 0, 0, 0, 1},
    {"KEYS",        h_keys,        1, 2,  0, 0, 0, 1},
    {"SCAN",        h_scan,        2, -1, 0, 0, 0, 1},
    {"TYPE",        h_type,        2, 2,  0, 0, 0, 1},
    {"RENAME",      h_rename,      3, 3,  1, 0, 0, 0},
    {"EXPIRE",      h_expire,      3, 4,  1, 0, 0, 0},
    {"PEXPIRE",     h_expire,      3, 4,  1, 0, 0, 0},
    {"EXPIREAT",    h_expireat,    3, 4,  1, 0, 0, 0},
    {"PERSIST",     h_persist,     2, 2,  1, 0, 0, 0},
    {"TTL",         h_ttl,         2, 2,  0, 0, 0, 1},
    {"PTTL",        h_ttl,         2, 2,  0, 0, 0, 1},
    {"INCR",        h_incr,        2, 3,  1, 0, 0, 0},
    {"INCRBY",      h_incr,        3, 3,  1, 0, 0, 0},
    {"DECR",        h_incr,        2, 3,  1, 0, 0, 0},
    {"DECRBY",      h_incr,        3, 3,  1, 0, 0, 0},
    {"LPUSH",       h_lpush,       3, -1, 1, 0, 0, 0},
    {"RPUSH",       h_rpush,       3, -1, 1, 0, 0, 0},
    {"LPOP",        h_lpop,        2, 3,  1, 0, 0, 0},
    {"RPOP",        h_rpop,        2, 3,  1, 0, 0, 0},
    {"LLEN",        h_llen,        2, 2,  0, 0, 0, 1},
    {"LRANGE",      h_lrange,      4, 4,  0, 0, 0, 1},
    {"LINDEX",      h_lindex,      3, 3,  0, 0, 0, 1},
    {"HSET",        h_hset,        4, -1, 1, 0, 0, 0},
    {"HMGET",       h_hmget,       3, -1, 0, 0, 0, 1},
    {"HEXISTS",     h_hexists,     3, 3,  0, 0, 0, 1},
    {"HKEYS",       h_hkeys_hvals, 2, 2,  0, 0, 0, 1},
    {"HVALS",       h_hkeys_hvals, 2, 2,  0, 0, 0, 1},
    {"HINCRBY",     h_hincrby,     4, 4,  1, 0, 0, 0},
    {"HGET",        h_hget,        3, 3,  0, 0, 0, 1},
    {"HDEL",        h_hdel,        3, -1, 1, 0, 0, 0},
    {"HLEN",        h_hlen,        2, 2,  0, 0, 0, 1},
    {"HGETALL",     h_hgetall,     2, 2,  0, 0, 0, 1},
    {"SADD",        h_sadd,        3, -1, 1, 0, 0, 0},
    {"SREM",        h_srem,        3, -1, 1, 0, 0, 0},
    {"SISMEMBER",   h_sismember,   3, 3,  0, 0, 0, 1},
    {"SCARD",       h_scard,       2, 2,  0, 0, 0, 1},
    {"SMEMBERS",    h_smembers,    2, 2,  0, 0, 0, 1},
    {"SINTER",      h_sinter_sdiff,2, -1, 0, 0, 0, 1},
    {"SDIFF",       h_sinter_sdiff,2, -1, 0, 0, 0, 1},
    {"SUNION",      h_sunion,      2, -1, 0, 0, 0, 1},
    {"ZADD",        h_zadd,        4, -1, 1, 0, 0, 0},
    {"ZINCRBY",     h_zincrby,     4, 4,  1, 0, 0, 0},
    {"ZREM",        h_zrem,        3, -1, 1, 0, 0, 0},
    {"ZSCORE",      h_zscore,      3, 3,  0, 0, 0, 1},
    {"ZRANK",       h_zrank,       3, 3,  0, 0, 0, 1},
    {"ZREVRANK",    h_zrank,       3, 3,  0, 0, 0, 1},
    {"ZCARD",       h_zcard,       2, 2,  0, 0, 0, 1},
    {"ZCOUNT",      h_zcount,      4, 4,  0, 0, 0, 1},
    {"ZRANGE",      h_zrange,      4, 5,  0, 0, 0, 1},
    {"ZREVRANGE",   h_zrange,      4, 5,  0, 0, 0, 1},
    {"ZRANGEBYSCORE",    h_zrangebyscore, 4, -1, 0, 0, 0, 1},
    {"ZREVRANGEBYSCORE", h_zrangebyscore, 4, -1, 0, 0, 0, 1},
    {"ZPOPMIN",     h_zpop,        2, 3,  1, 0, 0, 0},
    {"ZPOPMAX",     h_zpop,        2, 3,  1, 0, 0, 0},
    {"DBSIZE",      h_dbsize,      1, 1,  0, 0, 0, 1},
    {"FLUSHALL",    h_flushall,    1, 1,  1, 0, 0, 0},
    {"COMPACT",     h_compact,     1, 1,  1, 0, 0, 0},
    {"SAVE",        h_compact,     1, 1,  1, 0, 0, 0},
    {"BGREWRITEAOF",h_bgrewriteaof,1, 1,  1, 0, 0, 0},
    {"BACKUP",      h_backup,      2, 2,  0, 0, 0, 0},
    {"INFO",        h_info,        1, 2,  0, 0, 0, 0},
    {"SLOWLOG",     h_slowlog,     2, 3,  0, 0, 0, 0},
    {"SYNCLOG",     h_synclog,     3, 4,  0, 0, 0, 0},
    {"MULTI",       h_multi,       1, 1,  0, 0, 1, 0},
    {"EXEC",        h_exec,        1, 1,  0, 0, 1, 0},
    {"DISCARD",     h_discard,     1, 1,  0, 0, 1, 0},
    {"GETRANGE",    h_getrange,    4, 4,  0, 0, 0, 1},
    {"SUBSTR",      h_getrange,    4, 4,  0, 0, 0, 1},
    {"SETRANGE",    h_setrange,    4, 4,  1, 0, 0, 0},
    {"INCRBYFLOAT", h_incrbyfloat, 3, 3,  1, 0, 0, 0},
    {"GETEX",       h_getex,       2, 4,  1, 0, 0, 0},
    {"SETBIT",      h_setbit,      4, 4,  1, 0, 0, 0},
    {"GETBIT",      h_getbit,      3, 3,  0, 0, 0, 1},
    {"BITCOUNT",    h_bitcount,    2, 5,  0, 0, 0, 1},
    {"EXPIRETIME",  h_expiretime,  2, 2,  0, 0, 0, 1},
    {"PEXPIRETIME", h_expiretime,  2, 2,  0, 0, 0, 1},
    {"RANDOMKEY",   h_randomkey,   1, 1,  0, 0, 0, 0},
    {"COPY",        h_copy,        3, 4,  1, 0, 0, 0},
    {"TOUCH",       h_exists,      2, -1, 0, 0, 0, 0},
    {"TIME",        h_time,        1, 1,  0, 0, 0, 1},
    {"SELECT",      h_select,      2, 2,  0, 0, 0, 0},
    {"CLIENT",      h_client,      2, -1, 0, 0, 0, 0},
    {"LSET",        h_lset,        4, 4,  1, 0, 0, 0},
    {"LTRIM",       h_ltrim,       4, 4,  1, 0, 0, 0},
    {"LREM",        h_lrem,        4, 4,  1, 0, 0, 0},
    {"LINSERT",     h_linsert,     5, 5,  1, 0, 0, 0},
    {"LPUSHX",      h_pushx,       3, -1, 1, 0, 0, 0},
    {"RPUSHX",      h_pushx,       3, -1, 1, 0, 0, 0},
    {"RPOPLPUSH",   h_rpoplpush,   3, 3,  1, 0, 0, 0},
    {"LMOVE",       h_lmove,       5, 5,  1, 0, 0, 0},
    {"HSETNX",      h_hsetnx,      4, 4,  1, 0, 0, 0},
    {"HMSET",       h_hmset,       4, -1, 1, 0, 0, 0},
    {"HSTRLEN",     h_hstrlen,     3, 3,  0, 0, 0, 1},
    {"HINCRBYFLOAT",h_hincrbyfloat,4, 4,  1, 0, 0, 0},
    {"SPOP",        h_spop,        2, 3,  1, 0, 0, 0},
    {"SRANDMEMBER", h_srandmember, 2, 3,  0, 0, 0, 0},
    {"SMOVE",       h_smove,       4, 4,  1, 0, 0, 0},
    {"SINTERSTORE", h_setstore,    3, -1, 1, 0, 0, 0},
    {"SUNIONSTORE", h_setstore,    3, -1, 1, 0, 0, 0},
    {"SDIFFSTORE",  h_setstore,    3, -1, 1, 0, 0, 0},
    {"SSCAN",       h_collscan,    3, -1, 0, 0, 0, 1},
    {"HSCAN",       h_collscan,    3, -1, 0, 0, 0, 1},
    {"ZSCAN",       h_collscan,    3, -1, 0, 0, 0, 1},
    {"ZREMRANGEBYRANK",  h_zremrangebyrank,  4, 4, 1, 0, 0, 0},
    {"ZREMRANGEBYSCORE", h_zremrangebyscore, 4, 4, 1, 0, 0, 0},
    {"ZMSCORE",     h_zmscore,     3, -1, 0, 0, 0, 1},
    {"ZUNIONSTORE", h_zstore,      4, -1, 1, 0, 0, 0},
    {"ZINTERSTORE", h_zstore,      4, -1, 1, 0, 0, 0},
    {"SMISMEMBER",  h_smismember,  3, -1, 0, 0, 0, 1},
    {"SINTERCARD",  h_sintercard,  3, -1, 0, 0, 0, 1},
    {"LPOS",        h_lpos,        3, 9,  0, 0, 0, 1},
    {"HRANDFIELD",  h_hrandfield,  2, 4,  0, 0, 0, 0},
    {"ZRANDMEMBER", h_zrandmember, 2, 4,  0, 0, 0, 0},
    {"SUBSCRIBE",   h_subscribe,   2, -1, 0, 0, 0, 0},
    {"PSUBSCRIBE",  h_subscribe,   2, -1, 0, 0, 0, 0},
    {"UNSUBSCRIBE", h_unsubscribe, 1, -1, 0, 0, 0, 0},
    {"PUNSUBSCRIBE",h_unsubscribe, 1, -1, 0, 0, 0, 0},
    {"PUBLISH",     h_publish,     3, 3,  0, 0, 0, 0},
    {"PUBSUB",      h_pubsub,      2, -1, 0, 0, 0, 0},
    {"COMMAND",     h_command,     1, -1, 0, 0, 0, 0},
    {"HELP",        h_command,     1, -1, 0, 0, 0, 0}
};

static const cmd_def_t *cmd_table(size_t *n) {
    *n = sizeof cmd_tab / sizeof cmd_tab[0];
    return cmd_tab;
}

/* Open-addressing name -> command index table (case-insensitive FNV-1a).
 * Built once by sdb_ctx_new, before any connection thread exists, then only read. */
#define CMD_HASH_SIZE 512   /* power of two, > 2x the number of commands */
static unsigned short cmd_hash[CMD_HASH_SIZE];   /* index + 1, 0 = empty */
static int cmd_hash_ready;

static unsigned cmd_hash_of(const char *s) {
    unsigned h = 2166136261u;
    for (; *s; s++) {
        unsigned char ch = (unsigned char)*s;
        if (ch >= 'A' && ch <= 'Z') ch += 32;
        h = (h ^ ch) * 16777619u;
    }
    return h;
}

static void cmd_hash_build(void) {
    size_t i, n = sizeof cmd_tab / sizeof cmd_tab[0];
    if (cmd_hash_ready) return;
    for (i = 0; i < n; i++) {
        unsigned h = cmd_hash_of(cmd_tab[i].name) & (CMD_HASH_SIZE - 1);
        while (cmd_hash[h]) h = (h + 1) & (CMD_HASH_SIZE - 1);
        cmd_hash[h] = (unsigned short)(i + 1);
    }
    cmd_hash_ready = 1;
}

static const cmd_def_t *cmd_lookup(const char *name) {
    unsigned h;
    if (!cmd_hash_ready) cmd_hash_build();
    h = cmd_hash_of(name) & (CMD_HASH_SIZE - 1);
    while (cmd_hash[h]) {
        const cmd_def_t *d = &cmd_tab[cmd_hash[h] - 1];
        if (sdb_cmd_eq(name, d->name)) return d;
        h = (h + 1) & (CMD_HASH_SIZE - 1);
    }
    return NULL;
}

/* ---------------- context & session ---------------- */

sdb_ctx_t *sdb_ctx_new(superdb_t *db, const char *password, long long slowlog_us) {
    sdb_ctx_t *ctx = (sdb_ctx_t*)calloc(1, sizeof *ctx);
    size_t n = sizeof cmd_tab / sizeof cmd_tab[0];
    if (!ctx) return NULL;
    cmd_hash_build();
    ctx->db = db;
    ctx->slowlog_us = slowlog_us;
    ctx->start_ms = sdb_now_ms();
    if (password && *password) {
        ctx->password = (char*)malloc(strlen(password) + 1);
        if (!ctx->password) { free(ctx); return NULL; }
        strcpy(ctx->password, password);
    }
    ctx->calls = (uint64_t*)calloc(n, sizeof *ctx->calls);
    ctx->usec = (int64_t*)calloc(n, sizeof *ctx->usec);
    if (!ctx->calls || !ctx->usec || sdb_mutex_init(&ctx->mu) != 0) {
        free(ctx->calls); free(ctx->usec); free(ctx->password); free(ctx);
        return NULL;
    }
    ctx->rslots = (rslot_t*)calloc(SDB_RSLOTS, sizeof *ctx->rslots);
    if (!ctx->rslots || sdb_mutex_init(&ctx->exec_mu) != 0) {
        free(ctx->rslots);
        sdb_mutex_destroy(&ctx->mu);
        free(ctx->calls); free(ctx->usec); free(ctx->password); free(ctx);
        return NULL;
    }
    if (sdb_mutex_init(&ctx->ps_mu) != 0) {
        sdb_mutex_destroy(&ctx->exec_mu);
        free(ctx->rslots);
        sdb_mutex_destroy(&ctx->mu);
        free(ctx->calls); free(ctx->usec); free(ctx->password); free(ctx);
        return NULL;
    }
    return ctx;
}

void sdb_ctx_free(sdb_ctx_t *ctx) {
    if (!ctx) return;
    sdb_mutex_destroy(&ctx->mu);
    sdb_mutex_destroy(&ctx->exec_mu);
    free(ctx->rslots);
    {
        size_t i;
        for (i = 0; i < ctx->nsubs; i++) free(ctx->subs[i].name);
        free(ctx->subs);
    }
    sdb_mutex_destroy(&ctx->ps_mu);
    free(ctx->calls);
    free(ctx->usec);
    free(ctx->password);
    free(ctx);
}

superdb_t *sdb_ctx_db(sdb_ctx_t *ctx) { return ctx->db; }

void sdb_ctx_set_readonly(sdb_ctx_t *ctx, int ro) { ctx->readonly = ro ? 1 : 0; }

void sdb_ctx_set_primary(sdb_ctx_t *ctx, const char *host, int port) {
    snprintf(ctx->primary, sizeof ctx->primary, "%s:%d", host, port);
}

void sdb_ctx_request_shutdown(sdb_ctx_t *ctx) {
    sdb_mutex_lock(&ctx->mu);
    ctx->shutdown = 1;
    sdb_mutex_unlock(&ctx->mu);
}

int sdb_ctx_shutdown_requested(sdb_ctx_t *ctx) {
    int r;
    sdb_mutex_lock(&ctx->mu);
    r = ctx->shutdown;
    sdb_mutex_unlock(&ctx->mu);
    return r;
}

void sdb_ctx_conn_opened(sdb_ctx_t *ctx) {
    sdb_mutex_lock(&ctx->mu);
    ctx->conns_total++;
    ctx->conns_open++;
    sdb_mutex_unlock(&ctx->mu);
}

void sdb_ctx_conn_closed(sdb_ctx_t *ctx) {
    sdb_mutex_lock(&ctx->mu);
    if (ctx->conns_open) ctx->conns_open--;
    sdb_mutex_unlock(&ctx->mu);
}

void sdb_session_init(sdb_session_t *s, sdb_ctx_t *ctx) {
    memset(s, 0, sizeof *s);
    s->ctx = ctx;
    s->authed = ctx->password == NULL;
    rslot_take(ctx, s);
    sdb_mutex_lock(&ctx->mu);
    s->id = ++ctx->next_client_id;
    sdb_mutex_unlock(&ctx->mu);
}

void sdb_session_free(sdb_session_t *s) {
    sdb_session_unsubscribe_all(s);
    if (s->ctx) rslot_give_back(s->ctx, s);
    session_clear_queue(s);
    free(s->q);
    s->q = NULL;
    s->qcap = 0;
}

/* ---------------- dispatch ---------------- */

static void lowercase_into(char *dst, size_t cap, const char *src) {
    size_t i;
    for (i = 0; src[i] && i + 1 < cap; i++)
        dst[i] = (char)((src[i] >= 'A' && src[i] <= 'Z') ? src[i] + 32 : src[i]);
    dst[i < cap ? i : cap - 1] = '\0';
}


/* ---------------- command lock ----------------
 * Dekker-style handshake: a reader publishes active = 1 then checks writer;
 * a writer publishes writer = 1 then checks every active. Both stores and
 * loads are sequentially consistent, so at least one side sees the other,
 * so a reader and a writer never both proceed. */

static void cmd_lock_write(sdb_ctx_t *ctx) {
    int i, n;
    sdb_mutex_lock(&ctx->exec_mu);
    sdb_atomic_store_sc(&ctx->writer, 1);
    n = sdb_atomic_load_acq(&ctx->rslot_hwm);
    for (i = 0; i < n; i++) {
        unsigned spins = 0;
        while (sdb_atomic_load_sc(&ctx->rslots[i].active)) {
            if (++spins > 64) sdb_yield();     /* reads are short; rarely taken */
        }
    }
}

static void cmd_unlock_write(sdb_ctx_t *ctx) {
    sdb_atomic_store_rel(&ctx->writer, 0);
    sdb_mutex_unlock(&ctx->exec_mu);
}

static void cmd_lock_read(sdb_ctx_t *ctx, rslot_t *r) {
    for (;;) {
        sdb_atomic_store_sc(&r->active, 1);
        if (!sdb_atomic_load_sc(&ctx->writer)) return;
        /* a writer is in or waiting: step aside. Most writes take about a
         * microsecond, so poll briefly before queueing behind it (measured:
         * sleeping right away cost ~10% on mixed read/write load) */
        sdb_atomic_store_rel(&r->active, 0);
        {
            unsigned spins = 0;
            while (sdb_atomic_load_acq(&ctx->writer) && ++spins < SDB_READER_SPIN) { }
            if (spins >= SDB_READER_SPIN) {
                sdb_mutex_lock(&ctx->exec_mu);
                sdb_mutex_unlock(&ctx->exec_mu);
            }
        }
    }
}

static void cmd_unlock_read(rslot_t *r) { sdb_atomic_store_rel(&r->active, 0); }

static void rslot_take(sdb_ctx_t *ctx, sdb_session_t *s) {
    size_t i;
    s->rslot = -1;
    sdb_mutex_lock(&ctx->mu);
    for (i = 0; i < SDB_RSLOTS; i++) {
        if (ctx->rslots[i].owned) continue;
        ctx->rslots[i].owned = 1;
        s->rslot = (int)i;
        if ((int)i + 1 > ctx->rslot_hwm) sdb_atomic_store_rel(&ctx->rslot_hwm, (int)i + 1);
        break;
    }
    sdb_mutex_unlock(&ctx->mu);
}

static void rslot_give_back(sdb_ctx_t *ctx, sdb_session_t *s) {
    if (s->rslot < 0) return;
    sdb_mutex_lock(&ctx->mu);
    ctx->rslots[s->rslot].owned = 0;
    sdb_mutex_unlock(&ctx->mu);
    s->rslot = -1;
}

static void run_cmd(sdb_ctx_t *ctx, sdb_session_t *s, const cmd_def_t *def,
                    char **argv, size_t *arglen, int argc, sbuf_t *out, int *quit) {
    call_t c;
    int64_t t0, dt;
    size_t idx = (size_t)(def - cmd_tab);
    c.ctx = ctx; c.s = s; c.argc = argc; c.argv = argv; c.al = arglen;
    c.out = out; c.quit = quit; c.def = def;
    *quit = 0;

    if (argc < def->min || (def->max >= 0 && argc > def->max)) {
        char nm[32];
        char msg[128];
        lowercase_into(nm, sizeof nm, def->name);
        snprintf(msg, sizeof msg, "wrong number of arguments for '%s' command", nm);
        sb_err(out, msg);
        return;
    }
    if (def->write && ctx->readonly) {
        sb_raw_err(out, "READONLY You can't write against a read only replica.");
        return;
    }
    t0 = sdb_now_us();
    def->fn(&c);
    dt = sdb_now_us() - t0;

    /* parallel readers get here at once: counters are atomic, and the
     * mutex is only taken for an actual slowlog entry */
    sdb_atomic_add64(&ctx->cmds_total, 1);
    sdb_atomic_add64(&ctx->calls[idx], 1);
    sdb_atomic_add64(&ctx->usec[idx], dt);
    if (ctx->slowlog_us >= 0 && dt >= ctx->slowlog_us) {
        sdb_mutex_lock(&ctx->mu);
        slowlog_add(ctx, &c, dt);
        sdb_mutex_unlock(&ctx->mu);
    }
}

static int queue_request(sdb_session_t *s, char **argv, size_t *arglen, int argc) {
    if (s->nq == s->qcap) {
        size_t nc = s->qcap ? s->qcap * 2 : 8;
        sdb_queued_t *nq = (sdb_queued_t*)realloc(s->q, nc * sizeof *nq);
        if (!nq) return -1;
        s->q = nq;
        s->qcap = nc;
    }
    s->q[s->nq].argv = argv;
    s->q[s->nq].arglen = arglen;
    s->q[s->nq].argc = argc;
    s->nq++;
    return 0;
}

int sdb_dispatch(sdb_ctx_t *ctx, sdb_session_t *s, char **argv, size_t *arglen,
                 int argc, sbuf_t *out, int *quit) {
    const cmd_def_t *def;
    *quit = 0;
    if (argc < 1) { sb_err(out, "empty command"); return 0; }
    def = cmd_lookup(argv[0]);
    if (!def) { sb_err(out, "unknown command"); return 0; }
    if (!s->authed && !def->noauth) {
        sb_raw_err(out, "NOAUTH Authentication required.");
        return 0;
    }
    if (s->nsubs && !allowed_while_subscribed(def->name)) {
        /* nsubs only changes on this session's own thread: safe to read */
        char nm[32], msg[200];
        lowercase_into(nm, sizeof nm, argv[0]);
        snprintf(msg, sizeof msg, "Can't execute '%s': only (P)SUBSCRIBE / (P)UNSUBSCRIBE / PING / QUIT are allowed in this context", nm);
        sb_err(out, msg);
        return 0;
    }
    if (s->nsubs && sdb_cmd_eq(def->name, "PING")) {
        /* RESP2 Pub/Sub mode answers PING as a message-shaped array */
        sb_array(out, 2);
        sb_bulk(out, "pong", 4);
        if (argc > 1) sb_bulk(out, argv[1], arglen[1]); else sb_bulk(out, "", 0);
        return 0;
    }
    if (s->in_multi && !def->ctl) {
        if (queue_request(s, argv, arglen, argc) != 0) {
            sb_err(out, "out of memory");
            return 0;
        }
        sb_str(out, "+QUEUED\r\n");
        return 1;
    }
    if (def->ro && s->rslot >= 0) {
        rslot_t *r = &ctx->rslots[s->rslot];
        cmd_lock_read(ctx, r);
        run_cmd(ctx, s, def, argv, arglen, argc, out, quit);
        cmd_unlock_read(r);
    } else {
        cmd_lock_write(ctx);
        run_cmd(ctx, s, def, argv, arglen, argc, out, quit);
        cmd_unlock_write(ctx);
    }
    if (*quit == 2) sdb_ctx_request_shutdown(ctx);
    return 0;
}
