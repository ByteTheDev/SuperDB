/* superdb_int — private SuperDB internals shared by core modules.
 * NOT part of the public API (see include/superdb.h). */
#ifndef SUPERDB_INT_H
#define SUPERDB_INT_H

#include "superdb.h"
#include "superdb_util.h"
#include "superdb_thread.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Value types. Numeric values match superdb_type_t. */
#define SDB_T_STRING 1
#define SDB_T_LIST   2
#define SDB_T_HASH   3
#define SDB_T_SET    4
#define SDB_T_ZSET   5

typedef struct sdb_entry {
    char *key;          /* points just past the entry (one allocation) */
    size_t klen;        /* cached strlen(key) */
    uint64_t hash;      /* cached FNV-1a(key) */
    int64_t expire_at;  /* 0 = none */
    struct sdb_entry *next;
    unsigned char type; /* SDB_T_* */
    char *val;          /* SDB_T_STRING: malloc'd, may be NULL if vlen==0 */
    size_t vlen;
    void *coll;         /* LIST: sdb_list_t*, HASH/SET: sdb_htab_t*, ZSET: sdb_zset_t* */
} sdb_entry_t;

struct superdb {
    char path[1024];
    FILE *log;
    sdb_entry_t **buckets;
    size_t nbuckets;
    size_t count;
    size_t log_size;        /* bytes in the log file (valid end offset) */
    size_t dead_bytes;      /* approximate garbage, drives auto-compaction */
    size_t compact_threshold;
    int sync_writes;
    int batch_depth;        /* >0: defer fsync until batch_end */
    int pending_sync;       /* buffered writes needing fsync */
    int group_commit;       /* 1: writes only mark pending; callers use superdb_commit() */
    uint64_t commit_seq;    /* dirty marks so far (group commit) */
    uint64_t synced_seq;    /* dirty marks known durable */
    int syncing;            /* a leader is fsyncing outside the lock */
    sdb_cond_t sync_cv;     /* signalled when a leader finishes */
    int in_txn;             /* a TXN_BEGIN has been written and not committed */
    int replica;            /* 1: read-only mirror, no own compaction */
    uint64_t gen;           /* log layout generation (see superdb_log_gen) */
    uint64_t rng;           /* splitmix state for gen ids */
    size_t replay_off;      /* replica: offset up to which records are applied */
    /* stats */
    uint64_t hits, misses;    /* bumped by concurrent readers: sdb_atomic_add64 */
    uint64_t expired_keys, compactions;
    /* background compaction: delta captures writes made during a rewrite */
    int compacting;
    int cthread_valid;
    sdb_thread_t cthread;
    sdb_buf_t delta;
    int delta_on;
    size_t dead_at_snap;
    /* Locking. Writers (anything that changes the index or the log) hold rw
     * exclusively AND lock: sdb_lock()/sdb_unlock(). Pure readers hold rw
     * shared and nothing else: sdb_rlock()/sdb_runlock(), so reads run in
     * parallel. Group commit (superdb_commit) takes only lock, because it
     * waits on sync_cv, which needs a mutex; everything it touches (log
     * handle, commit counters) is changed only under lock. errmsg is written
     * only under lock. Order: rw before lock. */
    sdb_rwlock_t rw;
    sdb_mutex_t lock;
    char errmsg[256];
};

static inline void sdb_lock(superdb_t *db)    { sdb_rwlock_wr(&db->rw); sdb_mutex_lock(&db->lock); }
static inline void sdb_unlock(superdb_t *db)  { sdb_mutex_unlock(&db->lock); sdb_rwlock_wrunlock(&db->rw); }
static inline void sdb_rlock(superdb_t *db)   { sdb_rwlock_rd(&db->rw); }
static inline void sdb_runlock(superdb_t *db) { sdb_rwlock_rdunlock(&db->rw); }

void sdb_set_err(superdb_t *db, const char *m);

#endif
