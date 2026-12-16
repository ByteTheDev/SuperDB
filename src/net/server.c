/* superdb-server — TCP server for SuperDB.
 * One thread per connection (bounded by --max-clients). The database is
 * mutex-guarded, so connections run concurrently; a slow client no longer
 * blocks the others. Owns sockets, connection registry and the accept loop;
 * the wire format lives in superdb_resp, commands in superdb_cmd, replication
 * in superdb_repl. Portable: POSIX sockets/pthreads and Winsock/Win32 threads.
 */
#include "superdb.h"
#include "superdb_resp.h"
#include "superdb_cmd.h"
#include "superdb_net.h"
#include "superdb_thread.h"
#include "superdb_repl.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef _WIN32
#  include <sys/socket.h>
#  include <netinet/tcp.h>
#endif

/* Largest request a client may send: one maximal value (64 MB, the core's
 * limit) plus room for the command, key and framing. Was 8 MB, which made
 * values between 8 and 64 MB impossible to SET over the network. */
#define CLIENT_BUF_MAX (64u * 1024u * 1024u + 1024u * 1024u)
/* An idle connection gives back an input buffer grown past this. */
#define CLIENT_BUF_KEEP (1024u * 1024u)
#define DEFAULT_MAX_CLIENTS 256
#define RECV_CHUNK (16u * 1024u)
/* A subscriber that falls this far behind is disconnected (like Redis's
 * client-output-buffer-limit for pubsub) instead of growing without bound. */
#define PUBSUB_OUT_MAX (32u * 1024u * 1024u)
/* How often a subscribed connection flushes queued messages when idle. */
#define PUBSUB_TICK_MS 5

typedef struct conn {
    sdb_sock_t fd;
    sdb_ctx_t *ctx;
    sdb_session_t sess;
    sdb_thread_t th;
    /* Outbound queue shared with publishers (Pub/Sub). Only the connection's
     * own thread does blocking sends; a publisher appends here, or sends
     * directly without blocking when nothing is queued or in flight, so
     * messages and replies keep their order. */
    sdb_mutex_t out_mu;
    sbuf_t pending;
    int sending;                /* own thread is inside a blocking send */
    int dead;                   /* output limit exceeded: connection is closing */
    int done;                   /* set under reg.mu when the thread has finished */
    struct conn *next;
} conn_t;

typedef struct {
    sdb_mutex_t mu;
    conn_t *head;
    size_t count;
} registry_t;

static registry_t reg;
static sdb_ctx_t *g_ctx;

static int send_text(sdb_sock_t fd, const char *s) {
    return sdb_net_send_all(fd, s, strlen(s));
}

/* Fsync policy (--fsync). ALWAYS = every acknowledged write is on disk, made
 * cheap by group commit; EVERYSEC = a background fsync once a second; NO =
 * leave it to the OS (the log is still flushed whenever its buffer fills). */
enum { FSYNC_ALWAYS = 0, FSYNC_EVERYSEC = 1, FSYNC_NO = 2 };
static int g_fsync = FSYNC_ALWAYS;
static volatile int g_sync_stop;

/* Replies pile up in one buffer per read burst and leave in a single send().
 * Before they do, one commit makes every write in the burst durable (and any
 * write other connections made meanwhile): N pipelined writes cost one fsync. */
#define OUT_FLUSH_AT (256u * 1024u)

/* Sends data (may be empty) after anything already queued for this
 * connection. Called only from the connection's own thread. 0 = ok. */
static int conn_send(conn_t *c, const char *data, size_t n) {
    sbuf_t take;
    const char *p = data;
    size_t len = n;
    int rc = 0;
    sb_init(&take);
    sdb_mutex_lock(&c->out_mu);
    if (c->pending.len) {
        if (n) sb_append(&c->pending, data, n);
        take = c->pending;
        sb_init(&c->pending);
        p = take.data;
        len = take.len;
    }
    if (!len) { sdb_mutex_unlock(&c->out_mu); return 0; }
    c->sending = 1;
    sdb_mutex_unlock(&c->out_mu);
    for (;;) {
        rc = sdb_net_send_all(c->fd, p, len);
        sdb_mutex_lock(&c->out_mu);
        if (rc != 0 || c->pending.len == 0) {
            c->sending = 0;
            sdb_mutex_unlock(&c->out_mu);
            break;
        }
        /* messages queued while we were sending: keep going, in order */
        sb_free(&take);
        take = c->pending;
        sb_init(&c->pending);
        p = take.data;
        len = take.len;
        sdb_mutex_unlock(&c->out_mu);
    }
    sb_free(&take);
    return rc;
}

/* sdb_push_fn for Pub/Sub: runs on the publisher's thread, never blocks. */
static void conn_push(void *ud, const void *data, size_t n) {
    conn_t *c = (conn_t*)ud;
    sdb_mutex_lock(&c->out_mu);
    if (!c->dead) {
        if (c->pending.len + n > PUBSUB_OUT_MAX) {
            c->dead = 1;
            sdb_net_shutdown(c->fd);    /* its thread sees EOF and cleans up */
        } else {
            long sent = 0;
            if (!c->sending && c->pending.len == 0) {
                sent = sdb_net_try_send(c->fd, data, n);
                if (sent < 0) sent = (long)n;   /* broken socket: its thread will notice */
            }
            if ((size_t)sent < n) sb_append(&c->pending, (const char*)data + sent, n - (size_t)sent);
        }
    }
    sdb_mutex_unlock(&c->out_mu);
}

static int flush_out(conn_t *c, sbuf_t *out) {
    if (g_fsync == FSYNC_ALWAYS) superdb_commit(sdb_ctx_db(c->ctx));
    if (conn_send(c, out->data, out->len) != 0) return -1;
    out->len = 0;
    return 0;
}

/* Executes every complete request in the buffer. Returns 1 to close the
 * connection (QUIT, SHUTDOWN, protocol error or failed send). */
static int drain(conn_t *c, char **bufp, size_t *lenp, size_t *offp, size_t *capp) {
    sbuf_t out;
    int ret = 0;
    sb_init(&out);
    for (;;) {
        char **argv = NULL; size_t *arglen = NULL;
        int argc = 0, r = 0, quit = 0, queued;
        size_t consumed = 0;
        if (*offp >= *lenp) {
            if (*offp > 0) { *lenp = 0; *offp = 0; }
            break;
        }
        {
            size_t avail = *lenp - *offp;
            char *base = *bufp + *offp;
            if (base[0] == '*')
                r = sdb_parse_resp(base, avail, &argv, &arglen, &argc, &consumed);
            else if (memchr(base, '\n', avail))
                r = sdb_parse_inline(base, avail, &argv, &arglen, &argc, &consumed);
            else
                break;                          /* need more bytes */
        }
        if (r == 0) { sdb_free_argv(argv, arglen, argc); break; }
        if (r < 0) {
            sb_str(&out, "-ERR protocol error\r\n");
            ret = 1;
            break;
        }
        *offp += consumed;
        if (*offp > *capp / 2) {
            size_t rem = *lenp - *offp;
            if (rem > 0) memmove(*bufp, *bufp + *offp, rem);
            *lenp = rem;
            *offp = 0;
        }
        if (argc == 0) { sdb_free_argv(argv, arglen, argc); continue; }

        queued = sdb_dispatch(c->ctx, &c->sess, argv, arglen, argc, &out, &quit);
        if (!queued) sdb_free_argv(argv, arglen, argc);
        if (quit) { ret = 1; break; }
        if (out.len >= OUT_FLUSH_AT && flush_out(c, &out) != 0) { ret = 1; break; }
    }
    if (flush_out(c, &out) != 0) ret = 1;
    sb_free(&out);
    return ret;
}

/* EVERYSEC: one fsync per second, only if something was written. */
static void sync_main(void *arg) {
    superdb_t *db = (superdb_t*)arg;
    unsigned waited = 0;
    while (!g_sync_stop) {
        sdb_sleep_ms(50);
        if (++waited < 20) continue;
        waited = 0;
        superdb_sync(db);
    }
}

static void conn_main(void *arg) {
    conn_t *c = (conn_t*)arg;
    char *buf = NULL;
    size_t len = 0, off = 0, cap = 0;
    for (;;) {
        long n;
        int close_now = 0;
        /* recv straight into the connection buffer (no bounce copy); keep at
         * least RECV_CHUNK bytes free so one call can take a full burst */
        if (cap - len < RECV_CHUNK && off > 0) {
            /* reclaim the bytes of requests already executed */
            memmove(buf, buf + off, len - off);
            len -= off;
            off = 0;
        }
        if (cap - len < RECV_CHUNK) {
            size_t nc = cap ? cap : RECV_CHUNK * 2;
            char *nb;
            while (nc - len < RECV_CHUNK) nc *= 2;
            if (nc > CLIENT_BUF_MAX) nc = CLIENT_BUF_MAX;
            if (nc <= len) break;           /* request larger than any allowed */
            if (nc != cap) {
                nb = (char*)realloc(buf, nc);
                if (!nb) break;
                buf = nb;
                cap = nc;
            }
        }
        if (sdb_session_subscribed(&c->sess)) {
            /* Pub/Sub mode: wake up regularly to flush messages that a
             * publisher could not hand to the socket without blocking. */
            int r = sdb_net_poll_readable(c->fd, PUBSUB_TICK_MS);
            if (r < 0) break;
            if (r == 0) {
                if (conn_send(c, NULL, 0) != 0) break;
                continue;
            }
        }
        n = sdb_net_recv(c->fd, buf + len, cap - len);
        if (n <= 0) break;
        len += (size_t)n;
        close_now = drain(c, &buf, &len, &off, &cap);
        if (close_now) break;
        if (len == 0 && cap > CLIENT_BUF_KEEP) {
            /* a big request is done: do not pin its buffer for the
             * lifetime of the connection */
            free(buf);
            buf = NULL;
            cap = 0;
            off = 0;
        }
    }
    free(buf);
    /* after this no publisher touches c, so the socket can go */
    sdb_session_unsubscribe_all(&c->sess);
    sdb_ctx_conn_closed(c->ctx);

    sdb_mutex_lock(&reg.mu);
    sdb_net_close(c->fd);
    c->fd = SDB_SOCK_INVALID;
    c->done = 1;
    sdb_mutex_unlock(&reg.mu);
}

static void conn_free(conn_t *c) {
    sdb_session_free(&c->sess);
    sb_free(&c->pending);
    sdb_mutex_destroy(&c->out_mu);
    free(c);
}

/* Joins and frees connections whose threads have finished. */
static void reap_finished(void) {
    conn_t *done = NULL, **pp;
    sdb_mutex_lock(&reg.mu);
    pp = &reg.head;
    while (*pp) {
        conn_t *c = *pp;
        if (c->done) {
            *pp = c->next;
            c->next = done;
            done = c;
            reg.count--;
        } else {
            pp = &c->next;
        }
    }
    sdb_mutex_unlock(&reg.mu);
    while (done) {
        conn_t *c = done;
        done = c->next;
        sdb_thread_join(&c->th);
        conn_free(c);
    }
}

static void usage(const char *prog) {
    fprintf(stderr,
        "Usage: %s [--db FILE] [--host ADDR] [--port N] [--max-clients N]\n"
        "          [--requirepass PWD] [--slowlog-us N] [--replicaof HOST:PORT]\n"
        "          [--primary-auth PWD] [--fsync always|everysec|no] [-v]\n"
        "Defaults: --db ./superdb.sdb --host 127.0.0.1 --port 7381 --max-clients 256\n"
        "          --slowlog-us 10000 (log commands slower than this; -1 = off)\n"
        "          --fsync always (group commit: one fsync per burst of requests)\n"
        "Password can also come from the SUPERDB_PASSWORD environment variable.\n", prog);
}

static int server_run(int argc, char **argv);

#ifdef _WIN32
/* ---- Windows service mode (`superdb-server --service`) ----------------
 * Started by the Service Control Manager (see `superdb service install`).
 * The SCM handshake is handled here; the server loop itself is unchanged.
 * STOP/SHUTDOWN requests a graceful shutdown through the same flag the
 * loop already polls. */
#include <windows.h>

#define SVC_NAME "SuperDB"

static int g_svc_argc;
static char **g_svc_argv;
static int g_svc_rc;
static SERVICE_STATUS_HANDLE g_svc_handle;

static void svc_report(DWORD state, DWORD win32_code, DWORD specific_code) {
    SERVICE_STATUS st;
    memset(&st, 0, sizeof st);
    st.dwServiceType = SERVICE_WIN32_OWN_PROCESS;
    st.dwCurrentState = state;
    st.dwControlsAccepted = (state == SERVICE_RUNNING) ? (SERVICE_ACCEPT_STOP | SERVICE_ACCEPT_SHUTDOWN) : 0;
    st.dwWin32ExitCode = win32_code;
    st.dwServiceSpecificExitCode = specific_code;
    st.dwWaitHint = (state == SERVICE_STOP_PENDING) ? 15000 : 0;
    SetServiceStatus(g_svc_handle, &st);
}

static void WINAPI svc_ctrl(DWORD code) {
    if (code == SERVICE_CONTROL_STOP || code == SERVICE_CONTROL_SHUTDOWN) {
        svc_report(SERVICE_STOP_PENDING, NO_ERROR, 0);
        if (g_ctx) sdb_ctx_request_shutdown(g_ctx);
    }
}

static void WINAPI svc_main(DWORD argc, LPSTR *argv) {
    (void)argc; (void)argv;
    g_svc_handle = RegisterServiceCtrlHandlerA(SVC_NAME, svc_ctrl);
    if (!g_svc_handle) return;
    svc_report(SERVICE_START_PENDING, NO_ERROR, 0);
    svc_report(SERVICE_RUNNING, NO_ERROR, 0);
    g_svc_rc = server_run(g_svc_argc, g_svc_argv);
    svc_report(SERVICE_STOPPED, g_svc_rc ? ERROR_SERVICE_SPECIFIC_ERROR : NO_ERROR, (DWORD)g_svc_rc);
}
#endif

int main(int argc, char **argv) {
#ifdef _WIN32
    {
        int i;
        for (i = 1; i < argc; i++) {
            if (strcmp(argv[i], "--service") == 0) {
                SERVICE_TABLE_ENTRYA table[2];
                memset(table, 0, sizeof table);
                table[0].lpServiceName = (LPSTR)SVC_NAME;
                table[0].lpServiceProc = svc_main;
                g_svc_argc = argc;
                g_svc_argv = argv;
                if (!StartServiceCtrlDispatcherA(table)) {
                    fprintf(stderr, "--service must be started by the Service Control Manager\n"
                                    "(use `superdb service install`, or run without --service)\n");
                    return 1;
                }
                return g_svc_rc;
            }
        }
    }
#endif
    return server_run(argc, argv);
}

static int server_run(int argc, char **argv) {
    const char *dbpath = "./superdb.sdb";
    const char *host = "127.0.0.1";
    const char *password = getenv("SUPERDB_PASSWORD");
    const char *primary_auth = getenv("SUPERDB_PRIMARY_PASSWORD");
    const char *replicaof = NULL;
    long long slowlog_us = 10000;
    int port = 7381;
    size_t max_clients = DEFAULT_MAX_CLIENTS;
    superdb_options_t dbopts;
    sdb_thread_t sync_th;
    int sync_th_on = 0;
    superdb_t *db;
    sdb_sock_t ls;
    sdb_repl_t *repl = NULL;
    int i;

    for (i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--db") == 0 && i + 1 < argc) dbpath = argv[++i];
        else if (strcmp(argv[i], "--host") == 0 && i + 1 < argc) host = argv[++i];
        else if (strcmp(argv[i], "--port") == 0 && i + 1 < argc) port = atoi(argv[++i]);
        else if (strcmp(argv[i], "--max-clients") == 0 && i + 1 < argc) max_clients = (size_t)atol(argv[++i]);
        else if (strcmp(argv[i], "--requirepass") == 0 && i + 1 < argc) password = argv[++i];
        else if (strcmp(argv[i], "--primary-auth") == 0 && i + 1 < argc) primary_auth = argv[++i];
        else if (strcmp(argv[i], "--slowlog-us") == 0 && i + 1 < argc) slowlog_us = atoll(argv[++i]);
        else if (strcmp(argv[i], "--replicaof") == 0 && i + 1 < argc) replicaof = argv[++i];
        else if (strcmp(argv[i], "--fsync") == 0 && i + 1 < argc) {
            const char *m = argv[++i];
            if (strcmp(m, "always") == 0) g_fsync = FSYNC_ALWAYS;
            else if (strcmp(m, "everysec") == 0) g_fsync = FSYNC_EVERYSEC;
            else if (strcmp(m, "no") == 0) g_fsync = FSYNC_NO;
            else { fprintf(stderr, "--fsync expects always, everysec or no\n"); return 1; }
        }
        else if (strcmp(argv[i], "-v") == 0 || strcmp(argv[i], "--verbose") == 0) { /* accepted for compatibility */ }
        else if (strcmp(argv[i], "--service") == 0) { /* Windows SCM mode, handled in main() */ }
        else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) { usage(argv[0]); return 0; }
        else { usage(argv[0]); return 1; }
    }
    if (max_clients == 0) max_clients = DEFAULT_MAX_CLIENTS;

    if (sdb_net_init() != 0) { fprintf(stderr, "network init failed\n"); return 1; }
    sdb_net_ignore_sigpipe();
    if (sdb_mutex_init(&reg.mu) != 0) { fprintf(stderr, "mutex init failed\n"); return 1; }

    memset(&dbopts, 0, sizeof dbopts);
    dbopts.sync_writes = g_fsync == FSYNC_ALWAYS;
    dbopts.compact_threshold = 4u * 1024u * 1024u;
    db = superdb_open(dbpath, &dbopts);
    if (!db) { fprintf(stderr, "cannot open db '%s'\n", dbpath); return 1; }
    if (replicaof) superdb_set_replica(db, 1);
    if (g_fsync == FSYNC_ALWAYS) superdb_set_group_commit(db, 1);
    if (g_fsync == FSYNC_EVERYSEC && sdb_thread_start(&sync_th, sync_main, db) == 0) sync_th_on = 1;

    g_ctx = sdb_ctx_new(db, password, slowlog_us);
    if (!g_ctx) { fprintf(stderr, "out of memory\n"); superdb_close(db); return 1; }
    if (replicaof) {
        char hostbuf[256];
        const char *colon = strrchr(replicaof, ':');
        int pport;
        if (!colon || colon == replicaof || (size_t)(colon - replicaof) >= sizeof hostbuf) {
            fprintf(stderr, "--replicaof expects HOST:PORT\n");
            return 1;
        }
        memcpy(hostbuf, replicaof, (size_t)(colon - replicaof));
        hostbuf[colon - replicaof] = '\0';
        pport = atoi(colon + 1);
        sdb_ctx_set_readonly(g_ctx, 1);
        sdb_ctx_set_primary(g_ctx, hostbuf, pport);
        repl = sdb_repl_start(g_ctx, hostbuf, pport, primary_auth);
        if (!repl) { fprintf(stderr, "cannot start replication\n"); return 1; }
    }

    ls = sdb_net_listen(host, port);
    if (ls == SDB_SOCK_INVALID) {
        fprintf(stderr, "cannot listen on %s:%d\n", host, port);
        if (repl) sdb_repl_stop(repl);
        sdb_ctx_free(g_ctx);
        superdb_close(db);
        return 1;
    }

    printf("SuperDB %s listening on %s:%d (db: %s)%s\n", SUPERDB_VERSION, host, port, dbpath,
           replicaof ? " [read-only replica]" : "");
    fflush(stdout);

    for (;;) {
        int ready;
        if (sdb_ctx_shutdown_requested(g_ctx)) break;
        ready = sdb_net_poll_readable(ls, 200);
        reap_finished();
        if (ready <= 0) continue;

        {
            sdb_sock_t cfd = accept(ls, NULL, NULL);
            conn_t *c;
            int full;
            if (cfd == SDB_SOCK_INVALID) continue;
#if defined(TCP_NODELAY) && defined(IPPROTO_TCP)
            {
                int one = 1;
                setsockopt(cfd, IPPROTO_TCP, TCP_NODELAY, (const char*)&one, sizeof one);
            }
#endif
            sdb_mutex_lock(&reg.mu);
            full = reg.count >= max_clients;
            sdb_mutex_unlock(&reg.mu);
            if (full) {
                send_text(cfd, "-ERR max number of clients reached\r\n");
                sdb_net_close(cfd);
                continue;
            }
            c = (conn_t*)calloc(1, sizeof *c);
            if (!c) { sdb_net_close(cfd); continue; }
            if (sdb_mutex_init(&c->out_mu) != 0) { free(c); sdb_net_close(cfd); continue; }
            c->fd = cfd;
            c->ctx = g_ctx;
            sb_init(&c->pending);
            sdb_session_init(&c->sess, g_ctx);
            sdb_session_set_push(&c->sess, conn_push, c);
            sdb_ctx_conn_opened(g_ctx);
            sdb_mutex_lock(&reg.mu);
            c->next = reg.head;
            reg.head = c;
            reg.count++;
            sdb_mutex_unlock(&reg.mu);
            if (sdb_thread_start(&c->th, conn_main, c) != 0) {
                /* No thread will ever run for c: unregister and free it here. */
                conn_t **pp;
                sdb_mutex_lock(&reg.mu);
                for (pp = &reg.head; *pp; pp = &(*pp)->next) {
                    if (*pp == c) { *pp = c->next; reg.count--; break; }
                }
                sdb_mutex_unlock(&reg.mu);
                sdb_net_close(cfd);
                sdb_ctx_conn_closed(g_ctx);
                conn_free(c);
            }
        }
    }

    /* Shutdown: wake every connection thread, wait for them, then tear down. */
    sdb_mutex_lock(&reg.mu);
    {
        conn_t *c;
        for (c = reg.head; c; c = c->next) sdb_net_shutdown(c->fd);
    }
    sdb_mutex_unlock(&reg.mu);
    {
        conn_t *c = reg.head;
        while (c) {
            conn_t *nx = c->next;
            sdb_thread_join(&c->th);
            conn_free(c);
            c = nx;
        }
        reg.head = NULL;
        reg.count = 0;
    }

    if (repl) sdb_repl_stop(repl);
    if (sync_th_on) { g_sync_stop = 1; sdb_thread_join(&sync_th); }
    sdb_net_close(ls);
    sdb_ctx_free(g_ctx);
    g_ctx = NULL;
    superdb_close(db);
    sdb_mutex_destroy(&reg.mu);
    sdb_net_cleanup();
    printf("bye.\n");
    return 0;
}
