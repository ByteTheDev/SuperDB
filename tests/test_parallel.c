/* test_parallel — read-only commands run in parallel (see the command lock in
 * superdb_cmd.c). Checks that parallel readers still see every command as
 * atomic, never a multi-step write half done, while writers hammer the same
 * keys; and exercises the shared-read path that upgrades to exclusive when
 * it finds an expired key. Best run under -fsanitize=thread as well. */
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

#define READERS 4
#define WRITERS 2
#define ROUNDS  20000

static int g_stop;                      /* atomic: sdb_atomic_* */

/* Runs one space-separated command; the reply lands in out (reset first). */
static void run(sdb_ctx_t *ctx, sdb_session_t *s, const char *line, sbuf_t *out) {
    char buf[256];
    const char *args[16];
    size_t lens[16];
    char **av = NULL;
    size_t *al = NULL;
    int argc = 0, quit = 0;
    char *p = buf;
    snprintf(buf, sizeof buf, "%s", line);
    while (*p && argc < 16) {           /* strtok is not thread-safe */
        while (*p == ' ') p++;
        if (!*p) break;
        args[argc] = p;
        while (*p && *p != ' ') p++;
        lens[argc] = (size_t)(p - args[argc]);
        argc++;
        if (*p) *p++ = '\0';
    }
    out->len = 0;
    if (sdb_argv_make(args, lens, argc, &av, &al) != 0) return;
    if (!sdb_dispatch(ctx, s, av, al, argc, out, &quit)) sdb_free_argv(av, al, argc);
}

static int reply_is(const sbuf_t *b, const char *want) {
    return b->len == strlen(want) && memcmp(b->data, want, b->len) == 0;
}

typedef struct {
    sdb_ctx_t *ctx;
    int phase;
    int id;
    long bad;       /* invariant violations seen */
    long reads;
    char sample[160];
} worker_t;

/* ---- phase 1: SMOVE keeps x in exactly one of two sets ----
 * ---- phase 2: MSET writes two keys at once; MGET must never see a mix ----
 * ---- phase 3: keys with 1 ms TTLs; readers race their expiry ---- */

static void writer_main(void *arg) {
    worker_t *w = (worker_t*)arg;
    sdb_session_t s;
    sbuf_t out;
    long i;
    char line[128];
    sb_init(&out);
    sdb_session_init(&s, w->ctx);
    for (i = 0; i < ROUNDS && !sdb_atomic_load_acq(&g_stop); i++) {
        if (w->phase == 1) {
            run(w->ctx, &s, "SMOVE pa pb x", &out);
            run(w->ctx, &s, "SMOVE pb pa x", &out);
        } else if (w->phase == 2) {
            snprintf(line, sizeof line, "MSET m1 v%d-%ld m2 v%d-%ld", w->id, i, w->id, i);
            run(w->ctx, &s, line, &out);
        } else {
            snprintf(line, sizeof line, "SET e%ld v PX 1", i % 64);
            run(w->ctx, &s, line, &out);
            if (i % 50 == 0) sdb_sleep_ms(1);       /* let some of them expire */
        }
    }
    sdb_session_free(&s);
    sb_free(&out);
}

static void reader_main(void *arg) {
    worker_t *w = (worker_t*)arg;
    sdb_session_t s;
    sbuf_t out;
    char line[64];
    sb_init(&out);
    sdb_session_init(&s, w->ctx);
    while (!sdb_atomic_load_acq(&g_stop)) {
        w->reads++;
        if (w->phase == 1) {
            run(w->ctx, &s, "SINTERCARD 2 pa pb", &out);
            if (!reply_is(&out, ":0\r\n")) goto bad;
            run(w->ctx, &s, "SUNION pa pb", &out);
            if (!reply_is(&out, "*1\r\n$1\r\nx\r\n")) goto bad;
        } else if (w->phase == 2) {
            const char *a, *b, *nl;
            run(w->ctx, &s, "MGET m1 m2", &out);
            /* *2 $n v.. $n v..: both values must be identical */
            a = strstr(out.data ? out.data : "", "\r\nv");
            b = a ? strstr(a + 3, "\r\nv") : NULL;
            if (!a || !b) goto bad;
            nl = strstr(a + 2, "\r\n");
            if (!nl || strncmp(a + 2, b + 2, (size_t)(nl - (a + 2))) != 0) goto bad;
        } else {
            snprintf(line, sizeof line, "GET e%ld", w->reads % 64);
            run(w->ctx, &s, line, &out);
            if (!reply_is(&out, "$-1\r\n") && !reply_is(&out, "$1\r\nv\r\n")) goto bad;
            snprintf(line, sizeof line, "TTL e%ld", (w->reads + 7) % 64);
            run(w->ctx, &s, line, &out);
            if (out.len == 0 || out.data[0] != ':') goto bad;
        }
        continue;
    bad:
        if (!w->bad++) snprintf(w->sample, sizeof w->sample, "%.*s", (int)(out.len < 150 ? out.len : 150), out.data ? out.data : "");
    }
    sdb_session_free(&s);
    sb_free(&out);
}

static int run_phase(sdb_ctx_t *ctx, int phase, const char *what) {
    sdb_thread_t wt[WRITERS], rt[READERS];
    worker_t ww[WRITERS], rw[READERS];
    long bad = 0, reads = 0;
    int i;
    char msg[160];
    sdb_atomic_store_rel(&g_stop, 0);
    memset(ww, 0, sizeof ww);
    memset(rw, 0, sizeof rw);
    for (i = 0; i < READERS; i++) {
        rw[i].ctx = ctx; rw[i].phase = phase; rw[i].id = i;
        if (sdb_thread_start(&rt[i], reader_main, &rw[i]) != 0) return 1;
    }
    for (i = 0; i < WRITERS; i++) {
        ww[i].ctx = ctx; ww[i].phase = phase; ww[i].id = i;
        if (sdb_thread_start(&wt[i], writer_main, &ww[i]) != 0) return 1;
    }
    for (i = 0; i < WRITERS; i++) sdb_thread_join(&wt[i]);
    sdb_atomic_store_rel(&g_stop, 1);
    for (i = 0; i < READERS; i++) {
        sdb_thread_join(&rt[i]);
        bad += rw[i].bad;
        reads += rw[i].reads;
        if (rw[i].bad) printf("  reader %d saw: %s\n", i, rw[i].sample);
    }
    snprintf(msg, sizeof msg, "%s (%ld reads alongside %d writers)", what, reads, WRITERS);
    CHECK(bad == 0 && reads > 0, msg);
    return 0;
}

int main(void) {
    const char *path = "test_parallel.sdb";
    superdb_options_t o;
    superdb_t *db;
    sdb_ctx_t *ctx;
    sdb_session_t s;
    sbuf_t out;
    remove(path);
    memset(&o, 0, sizeof o);
    o.sync_writes = 0;
    o.compact_threshold = 64 * 1024;    /* background compaction joins in */
    db = superdb_open(path, &o);
    CHECK(db != NULL, "open");
    ctx = sdb_ctx_new(db, NULL, -1);
    CHECK(ctx != NULL, "context");
    sb_init(&out);
    sdb_session_init(&s, ctx);
    CHECK(s.rslot >= 0, "session has a reader slot");

    run(ctx, &s, "SADD pa x", &out);
    CHECK(reply_is(&out, ":1\r\n"), "setup set");
    run(ctx, &s, "MSET m1 v0-0 m2 v0-0", &out);
    CHECK(reply_is(&out, "+OK\r\n"), "setup pair");

    if (run_phase(ctx, 1, "SMOVE is atomic for parallel SUNION/SINTERCARD")) return 1;
    if (run_phase(ctx, 2, "MSET is atomic for parallel MGET")) return 1;
    if (run_phase(ctx, 3, "reads racing TTL expiry stay consistent")) return 1;

    sdb_sleep_ms(5);
    run(ctx, &s, "GET e1", &out);
    CHECK(reply_is(&out, "$-1\r\n"), "expired key is gone");
    run(ctx, &s, "SCARD pa", &out);
    CHECK(reply_is(&out, ":1\r\n") || reply_is(&out, ":0\r\n"), "set still well formed");

    sdb_session_free(&s);
    sb_free(&out);
    sdb_ctx_free(ctx);
    superdb_close(db);

    /* the expired keys and the final pair survive a reopen consistently */
    db = superdb_open(path, &o);
    CHECK(db != NULL, "reopen");
    {
        size_t n1 = 0, n2 = 0;
        char *a = (char*)superdb_get(db, "m1", &n1);
        char *b = (char*)superdb_get(db, "m2", &n2);
        CHECK(a && b && n1 == n2 && memcmp(a, b, n1) == 0, "pair is consistent after reopen");
        superdb_free(a);
        superdb_free(b);
    }
    superdb_close(db);
    remove(path);
    printf("\nALL PARALLEL READ TESTS PASSED\n");
    return 0;
}
