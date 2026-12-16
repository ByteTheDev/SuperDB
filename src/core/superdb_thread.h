/* sdb_thread — mutex + thread + sleep, over pthreads (POSIX) or Win32.
 * Private to SuperDB. Mutexes are NOT recursive on either platform. */
#ifndef SDB_THREAD_H
#define SDB_THREAD_H

#ifdef _WIN32
#  ifndef _WIN32_WINNT
#  define _WIN32_WINNT 0x0600   /* condition variables need Vista+ */
#  endif
#  ifndef WIN32_LEAN_AND_MEAN
#  define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
typedef CRITICAL_SECTION sdb_mutex_t;
typedef CONDITION_VARIABLE sdb_cond_t;
typedef SRWLOCK sdb_rwlock_t;
typedef HANDLE sdb_thread_t;
#else
#  include <pthread.h>
typedef pthread_mutex_t sdb_mutex_t;
typedef pthread_cond_t sdb_cond_t;
typedef pthread_rwlock_t sdb_rwlock_t;
typedef pthread_t sdb_thread_t;
#endif

typedef void (*sdb_thread_fn)(void *arg);

int  sdb_mutex_init(sdb_mutex_t *m);     /* 0 = ok */
void sdb_mutex_destroy(sdb_mutex_t *m);

#ifdef _WIN32
static inline void sdb_mutex_lock(sdb_mutex_t *m)   { EnterCriticalSection(m); }
static inline void sdb_mutex_unlock(sdb_mutex_t *m) { LeaveCriticalSection(m); }
#else
static inline void sdb_mutex_lock(sdb_mutex_t *m)   { pthread_mutex_lock(m); }
static inline void sdb_mutex_unlock(sdb_mutex_t *m) { pthread_mutex_unlock(m); }
#endif

/* Reader/writer lock: many readers or one writer. Writer-preferring where the
 * platform allows (glibc), so a stream of readers cannot starve writes.
 * NOT recursive: a thread must never take the read side twice, because a
 * waiting writer would block the second acquisition. */
int  sdb_rwlock_init(sdb_rwlock_t *l);   /* 0 = ok */
void sdb_rwlock_destroy(sdb_rwlock_t *l);
#ifdef _WIN32
static inline void sdb_rwlock_rd(sdb_rwlock_t *l)       { AcquireSRWLockShared(l); }
static inline void sdb_rwlock_rdunlock(sdb_rwlock_t *l) { ReleaseSRWLockShared(l); }
static inline void sdb_rwlock_wr(sdb_rwlock_t *l)       { AcquireSRWLockExclusive(l); }
static inline void sdb_rwlock_wrunlock(sdb_rwlock_t *l) { ReleaseSRWLockExclusive(l); }
#else
static inline void sdb_rwlock_rd(sdb_rwlock_t *l)       { pthread_rwlock_rdlock(l); }
static inline void sdb_rwlock_rdunlock(sdb_rwlock_t *l) { pthread_rwlock_unlock(l); }
static inline void sdb_rwlock_wr(sdb_rwlock_t *l)       { pthread_rwlock_wrlock(l); }
static inline void sdb_rwlock_wrunlock(sdb_rwlock_t *l) { pthread_rwlock_unlock(l); }
#endif

/* Relaxed atomic add for statistics counters bumped by concurrent readers. */
#if defined(_MSC_VER)
#  include <intrin.h>
#  define sdb_atomic_add64(p, v) ((void)_InterlockedExchangeAdd64((volatile __int64*)(p), (__int64)(v)))
#else
#  define sdb_atomic_add64(p, v) ((void)__atomic_fetch_add((p), (v), __ATOMIC_RELAXED))
#endif

/* Minimal atomics for the command layer's reader slots (see superdb_cmd.c):
 * acquire load and release store, plus sequentially consistent ones for the
 * reader/writer handshake, which needs "my store is visible before my load"
 * (a seq_cst store/load pair gives that, and unlike a bare fence it is
 * something ThreadSanitizer can check). The MSVC interlocked calls are full
 * barriers, so they serve for both. */
#if defined(_MSC_VER)
#  define sdb_atomic_load_acq(p)     ((int)_InterlockedOr((volatile long*)(p), 0))
#  define sdb_atomic_store_rel(p, v) ((void)_InterlockedExchange((volatile long*)(p), (long)(v)))
#  define sdb_atomic_load_sc(p)      sdb_atomic_load_acq(p)
#  define sdb_atomic_store_sc(p, v)  sdb_atomic_store_rel(p, v)
#else
#  define sdb_atomic_load_acq(p)     __atomic_load_n((p), __ATOMIC_ACQUIRE)
#  define sdb_atomic_store_rel(p, v) __atomic_store_n((p), (v), __ATOMIC_RELEASE)
#  define sdb_atomic_load_sc(p)      __atomic_load_n((p), __ATOMIC_SEQ_CST)
#  define sdb_atomic_store_sc(p, v)  __atomic_store_n((p), (v), __ATOMIC_SEQ_CST)
#endif

/* Gives up the CPU to another ready thread. */
void sdb_yield(void);

/* Condition variable. Wait atomically releases m and re-acquires it before
 * returning; spurious wakeups happen, so always wait in a loop. */
int  sdb_cond_init(sdb_cond_t *c);
void sdb_cond_destroy(sdb_cond_t *c);
void sdb_cond_wait(sdb_cond_t *c, sdb_mutex_t *m);
void sdb_cond_broadcast(sdb_cond_t *c);

/* Starts a detached-by-join thread running fn(arg). 0 = ok. Must be joined. */
int  sdb_thread_start(sdb_thread_t *t, sdb_thread_fn fn, void *arg);
void sdb_thread_join(sdb_thread_t *t);
void sdb_sleep_ms(unsigned ms);

#endif
