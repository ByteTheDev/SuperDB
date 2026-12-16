/* sdb_coll — implementation. See sdb_coll.h. */
#include "superdb_coll.h"
#include "superdb_util.h"

#include <stdlib.h>
#include <string.h>

/* ---------------- list ---------------- */

sdb_list_t *sdb_list_new(void) {
    sdb_list_t *l = (sdb_list_t*)calloc(1, sizeof *l);
    if (!l) return NULL;
    l->cap = 8;
    l->a = (sdb_blob_t*)calloc(l->cap, sizeof *l->a);
    if (!l->a) { free(l); return NULL; }
    return l;
}

void sdb_list_free(sdb_list_t *l) {
    size_t i;
    if (!l) return;
    for (i = 0; i < l->len; i++)
        free(l->a[(l->head + i) & (l->cap - 1)].p);
    free(l->a);
    free(l);
}

static int list_grow(sdb_list_t *l) {
    size_t i, nc = l->cap * 2;
    sdb_blob_t *na = (sdb_blob_t*)calloc(nc, sizeof *na);
    if (!na) return -1;
    for (i = 0; i < l->len; i++)
        na[i] = l->a[(l->head + i) & (l->cap - 1)];
    free(l->a);
    l->a = na; l->cap = nc; l->head = 0;
    return 0;
}

int sdb_list_push(sdb_list_t *l, int front, const void *p, size_t n) {
    sdb_blob_t b;
    if (l->len == l->cap && list_grow(l) != 0) return -1;
    b.p = (char*)malloc(n ? n : 1);
    if (!b.p) return -1;
    if (n) memcpy(b.p, p, n);
    b.n = n;
    if (front) {
        l->head = (l->head + l->cap - 1) & (l->cap - 1);
        l->a[l->head] = b;
    } else {
        l->a[(l->head + l->len) & (l->cap - 1)] = b;
    }
    l->len++;
    l->bytes += n;
    return 0;
}

int sdb_list_pop(sdb_list_t *l, int front, sdb_blob_t *out) {
    size_t idx;
    if (!l->len) return 0;
    if (front) {
        idx = l->head;
        l->head = (l->head + 1) & (l->cap - 1);
    } else {
        idx = (l->head + l->len - 1) & (l->cap - 1);
    }
    *out = l->a[idx];
    l->a[idx].p = NULL;
    l->a[idx].n = 0;
    l->len--;
    l->bytes -= out->n;
    if (!l->len) l->head = 0;
    return 1;
}

const sdb_blob_t *sdb_list_at(const sdb_list_t *l, size_t i) {
    return &l->a[(l->head + i) & (l->cap - 1)];
}

/* ---------------- hash table ---------------- */

sdb_htab_t *sdb_ht_new(void) {
    sdb_htab_t *t = (sdb_htab_t*)calloc(1, sizeof *t);
    if (!t) return NULL;
    t->nb = 16;
    t->b = (sdb_fent_t**)calloc(t->nb, sizeof *t->b);
    if (!t->b) { free(t); return NULL; }
    return t;
}

void sdb_ht_free(sdb_htab_t *t) {
    size_t i;
    if (!t) return;
    for (i = 0; i < t->nb; i++) {
        sdb_fent_t *e = t->b[i];
        while (e) {
            sdb_fent_t *nx = e->next;
            free(e->f); free(e->v); free(e);
            e = nx;
        }
    }
    free(t->b);
    free(t);
}

sdb_fent_t *sdb_ht_find(const sdb_htab_t *t, const void *f, size_t fl) {
    uint64_t h = sdb_hash_len((const char*)f, fl);
    sdb_fent_t *e = t->b[(size_t)(h & (uint64_t)(t->nb - 1))];
    while (e) {
        if (e->h == h && e->fl == fl && (fl == 0 || memcmp(e->f, f, fl) == 0)) return e;
        e = e->next;
    }
    return NULL;
}

static int ht_rehash(sdb_htab_t *t, size_t nb) {
    sdb_fent_t **nbk = (sdb_fent_t**)calloc(nb, sizeof *nbk);
    size_t i;
    if (!nbk) return -1;
    for (i = 0; i < t->nb; i++) {
        sdb_fent_t *e = t->b[i];
        while (e) {
            sdb_fent_t *nx = e->next;
            size_t b = (size_t)(e->h & (uint64_t)(nb - 1));
            e->next = nbk[b]; nbk[b] = e;
            e = nx;
        }
    }
    free(t->b);
    t->b = nbk;
    t->nb = nb;
    return 0;
}

int sdb_ht_put(sdb_htab_t *t, const void *f, size_t fl, const void *v, size_t vl) {
    /* Compute the hash once and reuse it for both lookup and storage. */
    uint64_t h = sdb_hash_len((const char*)f, fl);
    size_t b = (size_t)(h & (uint64_t)(t->nb - 1));
    sdb_fent_t *e = t->b[b];
    while (e) {
        if (e->h == h && e->fl == fl && memcmp(e->f, f, fl) == 0) {
            char *nv = NULL;
            if (vl) {
                nv = (char*)malloc(vl);
                if (!nv) return -1;
                memcpy(nv, v, vl);
            }
            free(e->v);
            e->v = nv; t->bytes = t->bytes - e->vl + vl; e->vl = vl;
            return 0;
        }
        e = e->next;
    }
    e = (sdb_fent_t*)calloc(1, sizeof *e);
    if (!e) return -1;
    e->f = (char*)malloc(fl ? fl : 1);
    if (!e->f) { free(e); return -1; }
    if (fl) memcpy(e->f, f, fl);
    e->fl = fl;
    if (vl) {
        e->v = (char*)malloc(vl);
        if (!e->v) { free(e->f); free(e); return -1; }
        memcpy(e->v, v, vl);
        e->vl = vl;
    }
    e->h = h;
    e->next = t->b[b];
    t->b[b] = e;
    t->count++;
    t->bytes += fl + vl;
    if (t->count > t->nb * 3 / 4) ht_rehash(t, t->nb * 2);
    return 1;
}

int sdb_ht_del(sdb_htab_t *t, const void *f, size_t fl) {
    uint64_t h = sdb_hash_len((const char*)f, fl);
    size_t b = (size_t)(h & (uint64_t)(t->nb - 1));
    sdb_fent_t *e = t->b[b], *prev = NULL;
    while (e) {
        if (e->h == h && e->fl == fl && (fl == 0 || memcmp(e->f, f, fl) == 0)) {
            if (prev) prev->next = e->next; else t->b[b] = e->next;
            t->count--;
            t->bytes -= e->fl + e->vl;
            free(e->f); free(e->v); free(e);
            return 1;
        }
        prev = e; e = e->next;
    }
    return 0;
}

/* ---------------- sorted set ---------------- */

double sdb_zent_score(const sdb_fent_t *e) {
    double d;
    memcpy(&d, e->v, sizeof d);
    return d;
}

static int zcmp(double s, const sdb_fent_t *m, const sdb_znode_t *n) {
    size_t a, b;
    int c;
    if (s != n->score) return s < n->score ? -1 : 1;
    a = m->fl; b = n->m->fl;
    c = memcmp(m->f, n->m->f, a < b ? a : b);
    if (c) return c;
    return a == b ? 0 : a < b ? -1 : 1;
}

static size_t zsz(const sdb_znode_t *n) { return n ? n->sz : 0; }
static void zfix(sdb_znode_t *n) { n->sz = 1 + zsz(n->l) + zsz(n->r); }

static sdb_znode_t *zrot_right(sdb_znode_t *n) {
    sdb_znode_t *l = n->l;
    n->l = l->r; l->r = n;
    zfix(n); zfix(l);
    return l;
}

static sdb_znode_t *zrot_left(sdb_znode_t *n) {
    sdb_znode_t *r = n->r;
    n->r = r->l; r->l = n;
    zfix(n); zfix(r);
    return r;
}

static sdb_znode_t *zinsert(sdb_znode_t *root, sdb_znode_t *x) {
    if (!root) return x;
    if (zcmp(x->score, x->m, root) < 0) {
        root->l = zinsert(root->l, x);
        if (root->l->pr > root->pr) return zrot_right(root);
    } else {
        root->r = zinsert(root->r, x);
        if (root->r->pr > root->pr) return zrot_left(root);
    }
    zfix(root);
    return root;
}

static sdb_znode_t *zmerge(sdb_znode_t *a, sdb_znode_t *b) {
    if (!a) return b;
    if (!b) return a;
    if (a->pr > b->pr) { a->r = zmerge(a->r, b); zfix(a); return a; }
    b->l = zmerge(a, b->l); zfix(b);
    return b;
}

/* Detaches the node matching (s, m) into *out. */
static sdb_znode_t *zunlink(sdb_znode_t *root, double s, const sdb_fent_t *m,
                            sdb_znode_t **out) {
    int c;
    if (!root) return NULL;
    c = zcmp(s, m, root);
    if (c == 0) { *out = root; return zmerge(root->l, root->r); }
    if (c < 0) root->l = zunlink(root->l, s, m, out);
    else root->r = zunlink(root->r, s, m, out);
    zfix(root);
    return root;
}

static void znodes_free(sdb_znode_t *n) {
    if (!n) return;
    znodes_free(n->l);
    znodes_free(n->r);
    free(n);
}

sdb_zset_t *sdb_zset_new(void) {
    sdb_zset_t *z = (sdb_zset_t*)calloc(1, sizeof *z);
    if (!z) return NULL;
    z->h = sdb_ht_new();
    if (!z->h) { free(z); return NULL; }
    z->rng = (uint64_t)sdb_now_us() ^ (uint64_t)(uintptr_t)z;
    return z;
}

void sdb_zset_free(sdb_zset_t *z) {
    if (!z) return;
    znodes_free(z->root);
    sdb_ht_free(z->h);
    free(z);
}

static void zlink(sdb_zset_t *z, sdb_znode_t *x, double score, const sdb_fent_t *m) {
    x->score = score; x->m = m; x->sz = 1; x->l = x->r = NULL;
    x->pr = sdb_rand64(&z->rng);
    z->root = zinsert(z->root, x);
}

int sdb_zset_put(sdb_zset_t *z, const void *m, size_t ml, double score) {
    sdb_fent_t *e = sdb_ht_find(z->h, m, ml);
    sdb_znode_t *x = NULL;
    if (e) {
        double old = sdb_zent_score(e);
        if (old == score) return 0;
        z->root = zunlink(z->root, old, e, &x);
        memcpy(e->v, &score, sizeof score);
        zlink(z, x, score, e);
        return 0;
    }
    x = (sdb_znode_t*)malloc(sizeof *x);
    if (!x) return -1;
    if (sdb_ht_put(z->h, m, ml, &score, sizeof score) < 0) { free(x); return -1; }
    zlink(z, x, score, sdb_ht_find(z->h, m, ml));
    return 1;
}

int sdb_zset_del(sdb_zset_t *z, const void *m, size_t ml) {
    sdb_fent_t *e = sdb_ht_find(z->h, m, ml);
    sdb_znode_t *x = NULL;
    if (!e) return 0;
    z->root = zunlink(z->root, sdb_zent_score(e), e, &x);
    free(x);
    return sdb_ht_del(z->h, m, ml);
}

size_t sdb_zset_rank(const sdb_zset_t *z, const sdb_fent_t *e) {
    const sdb_znode_t *n = z->root;
    double s = sdb_zent_score(e);
    size_t r = 0;
    while (n) {
        int c = zcmp(s, e, n);
        if (c == 0) return r + zsz(n->l);
        if (c < 0) n = n->l;
        else { r += zsz(n->l) + 1; n = n->r; }
    }
    return r;
}

const sdb_znode_t *sdb_zset_at(const sdb_zset_t *z, size_t i) {
    const sdb_znode_t *n = z->root;
    while (n) {
        size_t ls = zsz(n->l);
        if (i == ls) break;
        if (i < ls) n = n->l;
        else { i -= ls + 1; n = n->r; }
    }
    return n;
}

size_t sdb_zset_below(const sdb_zset_t *z, double s, int inclusive) {
    const sdb_znode_t *n = z->root;
    size_t r = 0;
    while (n) {
        if (n->score < s || (inclusive && n->score == s)) { r += zsz(n->l) + 1; n = n->r; }
        else n = n->l;
    }
    return r;
}
