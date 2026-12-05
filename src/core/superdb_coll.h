/* sdb_coll — in-memory collection types used by typed values.
 *   sdb_list_t : deque of binary blobs (ring buffer, O(1) push/pop at both ends)
 *   sdb_htab_t : chained hash table of (field, value) pairs. Hashes use both
 *                fields; sets use member as field with a NULL value.
 * Pure data structures: no db, no locks. Private to SuperDB core. */
#ifndef SDB_COLL_H
#define SDB_COLL_H

#include <stddef.h>
#include <stdint.h>

typedef struct { char *p; size_t n; } sdb_blob_t;

typedef struct {
    sdb_blob_t *a;      /* ring buffer, cap is a power of two */
    size_t cap, head, len;
    size_t bytes;       /* sum of element lengths */
} sdb_list_t;

sdb_list_t *sdb_list_new(void);
void        sdb_list_free(sdb_list_t *l);
int         sdb_list_push(sdb_list_t *l, int front, const void *p, size_t n); /* 0 ok */
/* Removes one end. Returns 1 and moves ownership of out->p to the caller. */
int         sdb_list_pop(sdb_list_t *l, int front, sdb_blob_t *out);
/* i must be < len. Borrowed pointer, valid until the next mutation. */
const sdb_blob_t *sdb_list_at(const sdb_list_t *l, size_t i);

typedef struct sdb_fent {
    char *f;  size_t fl;
    char *v;  size_t vl;     /* NULL/0 for set members */
    uint64_t h;
    struct sdb_fent *next;
} sdb_fent_t;

typedef struct {
    sdb_fent_t **b;
    size_t nb, count, bytes;  /* bytes = sum of field + value lengths */
} sdb_htab_t;

sdb_htab_t *sdb_ht_new(void);
void        sdb_ht_free(sdb_htab_t *t);
sdb_fent_t *sdb_ht_find(const sdb_htab_t *t, const void *f, size_t fl);
/* Insert or replace. Returns 1 = new entry, 0 = value replaced, -1 = oom. */
int         sdb_ht_put(sdb_htab_t *t, const void *f, size_t fl, const void *v, size_t vl);
/* 1 = removed, 0 = absent. */
int         sdb_ht_del(sdb_htab_t *t, const void *f, size_t fl);

/* Sorted set: a member -> score table plus a treap ordered by (score, member)
 * with subtree sizes, so insert, delete, rank and select are O(log n). */
typedef struct sdb_znode {
    double score;
    const sdb_fent_t *m;     /* borrowed from the table; f/fl is the member */
    uint64_t pr;
    size_t sz;
    struct sdb_znode *l, *r;
} sdb_znode_t;

typedef struct {
    sdb_htab_t *h;           /* field = member, value = the double's bytes */
    sdb_znode_t *root;
    uint64_t rng;
} sdb_zset_t;

sdb_zset_t *sdb_zset_new(void);
void        sdb_zset_free(sdb_zset_t *z);
/* Insert or rescore. Returns 1 = new member, 0 = existing, -1 = oom. */
int         sdb_zset_put(sdb_zset_t *z, const void *m, size_t ml, double score);
int         sdb_zset_del(sdb_zset_t *z, const void *m, size_t ml);  /* 1 = removed */
double      sdb_zent_score(const sdb_fent_t *e);
size_t      sdb_zset_rank(const sdb_zset_t *z, const sdb_fent_t *e); /* 0 = lowest */
/* i must be < member count. */
const sdb_znode_t *sdb_zset_at(const sdb_zset_t *z, size_t i);
/* Number of members with score < s (or <= s when inclusive). */
size_t      sdb_zset_below(const sdb_zset_t *z, double s, int inclusive);

#endif
