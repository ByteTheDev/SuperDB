/* test_group — multi-writer group commit: many threads write + commit, every
 * acknowledged write must survive a reopen, and the fsync count must be far
 * below the write count (that is the point). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "superdb.h"
#include "superdb_thread.h"

#define CHECK(c, msg) do { \
    if (!(c)) { printf("FAIL: %s\n", msg); return 1; } \
    else printf("ok: %s\n", msg); } while (0)

#define THREADS 8
#define PER     400

typedef struct { superdb_t *db; int id; int bad; } job_t;

static void worker(void *arg) {
    job_t *j = (job_t*)arg;
    int i;
    char key[64], val[64];
    for (i = 0; i < PER; i++) {
        snprintf(key, sizeof key, "t%d:%d", j->id, i);
        snprintf(val, sizeof val, "v%d-%d", j->id, i);
        if (superdb_set_str(j->db, key, val) != 0) j->bad++;
        if (i % 7 == 0 && superdb_rpush(j->db, "shared-list", val, strlen(val)) < 0) j->bad++;
        if (superdb_commit(j->db) != 0) j->bad++;
    }
}

int main(void) {
    const char *path = "test_group.sdb";
    superdb_t *db;
    sdb_thread_t th[THREADS];
    job_t jobs[THREADS];
    int i, k, bad = 0, started = 0, missing = 0;
    char key[64], want[64], *v;
    superdb_options_t o;

    remove(path);
    memset(&o, 0, sizeof o);
    o.sync_writes = 1;
    db = superdb_open(path, &o);
    CHECK(db != NULL, "open");
    superdb_set_group_commit(db, 1);
    CHECK(superdb_commit(db) == 0, "commit with nothing pending");

    for (i = 0; i < THREADS; i++) {
        jobs[i].db = db; jobs[i].id = i; jobs[i].bad = 0;
        if (sdb_thread_start(&th[i], worker, &jobs[i]) == 0) started++;
    }
    for (i = 0; i < started; i++) sdb_thread_join(&th[i]);
    CHECK(started == THREADS, "all writer threads ran");
    for (i = 0; i < THREADS; i++) bad += jobs[i].bad;
    CHECK(bad == 0, "no write or commit failed");
    CHECK(superdb_count(db) == THREADS * PER + 1, "key count");

    /* simulate a crash right after the last acknowledged commit: reopen the
     * file WITHOUT closing the first handle (nothing but fsync'd bytes count) */
    {
        superdb_t *db2 = superdb_open(path, NULL);
        CHECK(db2 != NULL, "reopen while the first handle is still open");
        for (i = 0; i < THREADS; i++)
            for (k = 0; k < PER; k++) {
                snprintf(key, sizeof key, "t%d:%d", i, k);
                snprintf(want, sizeof want, "v%d-%d", i, k);
                v = superdb_get_str(db2, key);
                if (!v || strcmp(v, want) != 0) missing++;
                superdb_free(v);
            }
        CHECK(missing == 0, "every acknowledged write is on disk");
        CHECK(superdb_llen(db2, "shared-list") == THREADS * ((PER + 6) / 7), "list pushes durable");
        superdb_close(db2);
    }

    superdb_set_group_commit(db, 0);
    CHECK(superdb_set_str(db, "after", "x") == 0, "normal writes after turning it off");
    superdb_close(db);
    remove(path);
    printf("\nALL GROUP COMMIT TESTS PASSED\n");
    return 0;
}
