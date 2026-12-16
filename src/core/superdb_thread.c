/* sdb_thread — implementation. See sdb_thread.h. */
#if defined(__linux__) && !defined(_GNU_SOURCE)
#  define _GNU_SOURCE    /* pthread_rwlockattr_setkind_np (writer preference) */
#endif
#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#  define _POSIX_C_SOURCE 200809L
#endif
#include "superdb_thread.h"

#include <stdint.h>
#include <stdlib.h>

#ifdef _WIN32
#  include <process.h>

typedef struct { sdb_thread_fn fn; void *arg; } sdb_tramp_t;

static unsigned __stdcall sdb_tramp(void *p) {
    sdb_tramp_t t = *(sdb_tramp_t*)p;
    free(p);
    t.fn(t.arg);
    return 0;
}

int sdb_cond_init(sdb_cond_t *c) { InitializeConditionVariable(c); return 0; }
void sdb_cond_destroy(sdb_cond_t *c) { (void)c; }
void sdb_cond_wait(sdb_cond_t *c, sdb_mutex_t *m) { SleepConditionVariableCS(c, m, INFINITE); }
void sdb_cond_broadcast(sdb_cond_t *c) { WakeAllConditionVariable(c); }

int sdb_mutex_init(sdb_mutex_t *m) { InitializeCriticalSection(m); return 0; }
int sdb_rwlock_init(sdb_rwlock_t *l) { InitializeSRWLock(l); return 0; }
void sdb_rwlock_destroy(sdb_rwlock_t *l) { (void)l; }
void sdb_mutex_destroy(sdb_mutex_t *m) { DeleteCriticalSection(m); }

int sdb_thread_start(sdb_thread_t *t, sdb_thread_fn fn, void *arg) {
    sdb_tramp_t *p = (sdb_tramp_t*)malloc(sizeof *p);
    uintptr_t h;
    if (!p) return -1;
    p->fn = fn; p->arg = arg;
    h = _beginthreadex(NULL, 0, sdb_tramp, p, 0, NULL);
    if (!h) { free(p); return -1; }
    *t = (HANDLE)h;
    return 0;
}

void sdb_thread_join(sdb_thread_t *t) {
    if (!t || !*t) return;
    WaitForSingleObject(*t, INFINITE);
    CloseHandle(*t);
    *t = NULL;
}

void sdb_sleep_ms(unsigned ms) { Sleep(ms); }
void sdb_yield(void) { SwitchToThread(); }

#else
#  include <unistd.h>
#  include <sched.h>
#  include <time.h>

typedef struct { sdb_thread_fn fn; void *arg; } sdb_tramp_t;

static void *sdb_tramp(void *p) {
    sdb_tramp_t t = *(sdb_tramp_t*)p;
    free(p);
    t.fn(t.arg);
    return NULL;
}

int sdb_cond_init(sdb_cond_t *c) { return pthread_cond_init(c, NULL); }
void sdb_cond_destroy(sdb_cond_t *c) { pthread_cond_destroy(c); }
void sdb_cond_wait(sdb_cond_t *c, sdb_mutex_t *m) { pthread_cond_wait(c, m); }
void sdb_cond_broadcast(sdb_cond_t *c) { pthread_cond_broadcast(c); }

int sdb_mutex_init(sdb_mutex_t *m) { return pthread_mutex_init(m, NULL); }

int sdb_rwlock_init(sdb_rwlock_t *l) {
    pthread_rwlockattr_t a;
    int r;
    if (pthread_rwlockattr_init(&a) != 0) return -1;
#if defined(__GLIBC__) && defined(_GNU_SOURCE)
    /* glibc defaults to reader preference: writers could wait forever */
    pthread_rwlockattr_setkind_np(&a, PTHREAD_RWLOCK_PREFER_WRITER_NONRECURSIVE_NP);
#endif
    r = pthread_rwlock_init(l, &a);
    pthread_rwlockattr_destroy(&a);
    return r == 0 ? 0 : -1;
}

void sdb_rwlock_destroy(sdb_rwlock_t *l) { pthread_rwlock_destroy(l); }
void sdb_mutex_destroy(sdb_mutex_t *m) { pthread_mutex_destroy(m); }

int sdb_thread_start(sdb_thread_t *t, sdb_thread_fn fn, void *arg) {
    sdb_tramp_t *p = (sdb_tramp_t*)malloc(sizeof *p);
    if (!p) return -1;
    p->fn = fn; p->arg = arg;
    if (pthread_create(t, NULL, sdb_tramp, p) != 0) { free(p); return -1; }
    return 0;
}

void sdb_thread_join(sdb_thread_t *t) {
    if (!t || !*t) return;
    pthread_join(*t, NULL);
    *t = (sdb_thread_t)0; /* match Win32: prevent double-join */
}

void sdb_yield(void) { sched_yield(); }

void sdb_sleep_ms(unsigned ms) {
    struct timespec ts;
    ts.tv_sec = ms / 1000;
    ts.tv_nsec = (long)(ms % 1000) * 1000000L;
    nanosleep(&ts, NULL);
}
#endif
