/* test_zset — sorted sets checked against a brute-force model under random
 * operations, then persistence across reopen, compaction, rename and backup. */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include "superdb.h"

#define CHECK(c, msg) do { \
    if (!(c)) { printf("FAIL: %s (line %d)\n", msg, __LINE__); return 1; } \
    else printf("ok: %s\n", msg); } while (0)

#define NM 400

typedef struct { char name[8]; double score; int present; } model_t;
static model_t model[NM];

static int by_score(const void *a, const void *b) {
    const model_t *x = *(model_t *const *)a, *y = *(model_t *const *)b;
    if (x->score != y->score) return x->score < y->score ? -1 : 1;
    return strcmp(x->name, y->name);
}

/* 1 if the zset at key matches the model: order, scores, ranks and counts. */
static int matches(superdb_t *db, const char *key) {
    model_t *sorted[NM];
    superdb_items_t it;
    double *sc = NULL;
    size_t n = 0, i, in_range = 0;
    int ok = 1;
    for (i = 0; i < NM; i++)
        if (model[i].present) {
            sorted[n++] = &model[i];
            if (model[i].score > -10 && model[i].score <= 10) in_range++;
        }
    qsort(sorted, n, sizeof *sorted, by_score);
    if (superdb_zcard(db, key) != (int64_t)n) return 0;
    if (superdb_zcount(db, key, -10, 1, 10, 0) != (int64_t)in_range) return 0;
    if (superdb_zrange(db, key, 0, -1, 0, &it, &sc) != 0 || it.count != n) return 0;
    for (i = 0; i < n && ok; i++) {
        int64_t rank = -1;
        size_t len = strlen(sorted[i]->name);
        ok = it.lens[i] == len && memcmp(it.items[i], sorted[i]->name, len) == 0 &&
             sc[i] == sorted[i]->score &&
             superdb_zrank(db, key, sorted[i]->name, len, 0, &rank) == 1 && rank == (int64_t)i;
    }
    superdb_free(sc);
    superdb_free_items(&it);
    return ok;
}

int main(void) {
    const char *path = "test_zset.sdb";
    superdb_options_t opts = {0, 0, 0};       /* no fsync, no auto-compaction */
    superdb_t *db;
    superdb_items_t it;
    double *sc = NULL, d = 0;
    void *m = NULL;
    size_t n = 0;
    int i, ok = 1;

    remove(path); remove("test_zset_backup.sdb");
    db = superdb_open(path, &opts);
    CHECK(db != NULL, "open");

    srand(12345);
    for (i = 0; i < NM; i++) snprintf(model[i].name, sizeof model[i].name, "m%d", i);
    for (i = 0; i < 20000 && ok; i++) {
        model_t *x = &model[rand() % NM];
        size_t len = strlen(x->name);
        if (rand() % 4 == 0) {
            ok = superdb_zrem(db, "z", x->name, len) == x->present;
            x->present = 0;
        } else {
            double s = rand() % 101 - 50;     /* plenty of ties */
            int want = !x->present ? 1 : x->score != s ? 2 : 0;
            ok = superdb_zadd(db, "z", s, x->name, len, 0) == want;
            x->present = 1;
            x->score = s;
        }
        if (i % 1000 == 999) ok = ok && matches(db, "z");
    }
    CHECK(ok && matches(db, "z"), "random operations match the model");

    superdb_close(db);
    db = superdb_open(path, &opts);
    CHECK(db && matches(db, "z"), "replay restores the zset");
    CHECK(superdb_compact(db) == 0 && matches(db, "z"), "compaction keeps the zset");
    superdb_close(db);
    db = superdb_open(path, &opts);
    CHECK(db && matches(db, "z"), "compacted file replays");
    CHECK(superdb_rename(db, "z", "z2") == 1 && matches(db, "z2"), "rename keeps the zset");
    CHECK(superdb_backup(db, "test_zset_backup.sdb") == 0, "backup");
    superdb_close(db);
    db = superdb_open("test_zset_backup.sdb", &opts);
    CHECK(db && matches(db, "z2"), "backup holds the zset");

    /* ---- edges ---- */
    CHECK(superdb_zadd(db, "e", 0.0 / 1.0, "a", 1, 0) == 1, "zadd");
    {
        double zero = 0.0, nan = zero / zero;
        CHECK(superdb_zadd(db, "e", nan, "b", 1, 0) == SUPERDB_ERR, "NaN score rejected");
        CHECK(superdb_zadd(db, "e", 1.0 / zero, "hi", 2, 0) == 1, "infinite score allowed");
        CHECK(superdb_zincrby(db, "e", -1.0 / zero, "hi", 2, &d) == SUPERDB_ERR,
              "inf - inf rejected");
    }
    CHECK(superdb_zadd(db, "e", 5, "b\0in", 4, 0) == 1, "binary member");
    CHECK(superdb_zscore(db, "e", "b\0in", 4, &d) == 1 && d == 5, "binary member score");
    CHECK(superdb_zrangebyscore(db, "e", 6, 0, 1, 0, 0, 0, -1, &it, &sc) == 0 &&
          it.count == 0 && sc == NULL, "inverted range is empty");
    CHECK(superdb_zrange(db, "e", 5, 9, 0, &it, NULL) == 0 && it.count == 0,
          "rank range past the end");
    CHECK(superdb_zpop(db, "missing", 0, &m, &n, &d) == 0, "zpop on a missing key");
    CHECK(superdb_set_str(db, "str", "x") == 0 &&
          superdb_zcard(db, "str") == SUPERDB_WRONGTYPE, "wrong type");
    CHECK(superdb_set_str(db, "e", "now a string") == 0 &&
          superdb_type(db, "e") == SUPERDB_T_STRING, "SET replaces a zset");

    superdb_close(db);
    remove(path); remove("test_zset_backup.sdb");
    printf("\nALL SORTED SET TESTS PASSED\n");
    return 0;
}
