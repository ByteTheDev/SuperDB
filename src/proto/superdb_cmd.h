/* superdb_cmd - command layer: request argv -> SuperDB core -> RESP reply.
 * Owns per-server state (ctx: password, read-only flag, stats, slowlog) and
 * per-connection state (session: auth, MULTI queue). Private to SuperDB tools.
 *
 * Argument invariant: every argv[i] comes from the RESP/inline parser, which
 * NUL-terminates it. Key arguments are used as C strings only after checking
 * that strlen() matches arglen (binary keys are rejected).
 */
#ifndef SUPERDB_CMD_H
#define SUPERDB_CMD_H

#include "superdb.h"
#include "superdb_resp.h"

typedef struct sdb_ctx sdb_ctx_t;

/* A request queued by MULTI. Owns its argv arrays. */
typedef struct { char **argv; size_t *arglen; int argc; } sdb_queued_t;

/* Out-of-band delivery for Pub/Sub. The transport installs one per connection;
 * PUBLISH calls it from another connection's thread with the ready-to-send
 * RESP bytes. It must not block on the network and must not call back into
 * the command layer. */
typedef void (*sdb_push_fn)(void *ud, const void *data, size_t n);

typedef struct sdb_session {
    sdb_ctx_t *ctx;
    int authed;                 /* passed AUTH (or no password is configured) */
    int in_multi;               /* between MULTI and EXEC/DISCARD */
    sdb_queued_t *q;
    size_t nq, qcap;
    uint64_t id;                /* CLIENT ID */
    char name[64];              /* CLIENT SETNAME */
    sdb_push_fn push;           /* NULL = this connection cannot subscribe */
    void *push_ud;
    size_t nsubs;               /* channels + patterns subscribed (under ctx's pubsub lock) */
    int rslot;                  /* reader slot for parallel reads, -1 = none */
} sdb_session_t;

/* password: NULL = no authentication. slowlog_us: log commands slower than
 * this many microseconds (0 = all, <0 = off). Returns NULL on oom. */
sdb_ctx_t *sdb_ctx_new(superdb_t *db, const char *password, long long slowlog_us);
void        sdb_ctx_free(sdb_ctx_t *ctx);
superdb_t  *sdb_ctx_db(sdb_ctx_t *ctx);
void        sdb_ctx_set_readonly(sdb_ctx_t *ctx, int ro);
void        sdb_ctx_set_primary(sdb_ctx_t *ctx, const char *host, int port); /* INFO only */
void        sdb_ctx_request_shutdown(sdb_ctx_t *ctx);
int         sdb_ctx_shutdown_requested(sdb_ctx_t *ctx);
void        sdb_ctx_conn_opened(sdb_ctx_t *ctx);
void        sdb_ctx_conn_closed(sdb_ctx_t *ctx);

void sdb_session_init(sdb_session_t *s, sdb_ctx_t *ctx);
void sdb_session_free(sdb_session_t *s);   /* also drops its subscriptions */
/* Enables SUBSCRIBE/PSUBSCRIBE on this session. */
void sdb_session_set_push(sdb_session_t *s, sdb_push_fn fn, void *ud);
/* 1 while subscribed to anything (the connection is in Pub/Sub mode).
 * Call from the thread that runs this session's commands. */
int  sdb_session_subscribed(sdb_session_t *s);
/* Drops every subscription. Call before the transport behind push goes away:
 * once it returns, no publisher will call push for this session again. */
void sdb_session_unsubscribe_all(sdb_session_t *s);

/* Executes one request and appends exactly one reply to out (EXEC appends an
 * array). *quit: 0 = keep going, 1 = close this connection, 2 = shut down.
 * Returns 1 if the request was queued by MULTI (the caller must NOT free argv,
 * the session owns it now), 0 otherwise (the caller frees argv). */
int sdb_dispatch(sdb_ctx_t *ctx, sdb_session_t *s, char **argv, size_t *arglen,
                 int argc, sbuf_t *out, int *quit);

#endif
