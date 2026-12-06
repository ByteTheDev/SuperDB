/* bench_net — SuperDB server throughput over TCP (POSIX only).
 * Usage: bench_net [--host H] [--port P] [--clients C] [--n N] [--pipeline D]
 *                  [--vlen L] [--op set|get|incr|mixed]
 * N is the number of commands per client; each client keeps D requests in
 * flight (pipeline depth). Reports aggregate ops/sec and p50/p99 batch latency.
 */
#define _POSIX_C_SOURCE 200809L
#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

static const char *g_host = "127.0.0.1";
static int g_port = 7381, g_clients = 4, g_depth = 1, g_vlen = 100;
static long g_n = 100000;
static const char *g_op = "set";

typedef struct { int id; long done; double *lat; long nlat; int err; } job_t;

static double now_s(void) {
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

static int dial(void) {
    struct sockaddr_in a; int fd = socket(AF_INET, SOCK_STREAM, 0), one = 1;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET; a.sin_port = htons((unsigned short)g_port);
    inet_pton(AF_INET, g_host, &a.sin_addr);
    if (fd < 0 || connect(fd, (struct sockaddr*)&a, sizeof a) != 0) return -1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    return fd;
}

static int send_all(int fd, const char *p, size_t n) {
    while (n) { ssize_t w = send(fd, p, n, 0); if (w <= 0) return -1; p += w; n -= (size_t)w; }
    return 0;
}

/* Reads exactly `want` complete RESP replies (simple, bulk, integer, error). */
static int read_replies(int fd, long want, char *buf, size_t cap) {
    size_t len = 0, pos = 0; long got = 0;
    while (got < want) {
        while (pos < len) {
            char t = buf[pos]; char *eol = memchr(buf + pos, '\n', len - pos);
            if (!eol) break;
            if (t == '$') {
                long bl = strtol(buf + pos + 1, NULL, 10);
                size_t hdr = (size_t)(eol - (buf + pos)) + 1;
                if (bl < 0) { pos += hdr; got++; }
                else if (len - pos >= hdr + (size_t)bl + 2) { pos += hdr + (size_t)bl + 2; got++; }
                else break;
            } else if (t == '-') { return -1; }
            else { pos = (size_t)(eol - buf) + 1; got++; }
            if (got >= want) return 0;
        }
        if (pos == len) { pos = len = 0; }
        else if (pos > 0) { memmove(buf, buf + pos, len - pos); len -= pos; pos = 0; }
        if (len == cap) return -1;
        { ssize_t r = recv(fd, buf + len, cap - len, 0); if (r <= 0) return -1; len += (size_t)r; }
    }
    return 0;
}

static void *worker(void *arg) {
    job_t *j = (job_t*)arg;
    int fd = dial();
    char *val = malloc((size_t)g_vlen + 1), *out = malloc(((size_t)g_vlen + 128) * (size_t)g_depth);
    char *rbuf = malloc(1 << 20);
    long i = 0;
    if (fd < 0 || !val || !out || !rbuf) { j->err = 1; return NULL; }
    memset(val, 'x', (size_t)g_vlen); val[g_vlen] = 0;
    j->lat = malloc(sizeof(double) * (size_t)(g_n / g_depth + 2));
    while (i < g_n) {
        long b = g_n - i < g_depth ? g_n - i : g_depth, k; size_t o = 0; double t0;
        for (k = 0; k < b; k++, i++) {
            char key[48]; int kl = snprintf(key, sizeof key, "k:%d:%ld", j->id, i % 100000);
            int mixed_get = strcmp(g_op, "mixed") == 0 && (i % 5) != 0;
            if (strcmp(g_op, "set") == 0 || (strcmp(g_op, "mixed") == 0 && !mixed_get))
                o += (size_t)sprintf(out + o, "*3\r\n$3\r\nSET\r\n$%d\r\n%s\r\n$%d\r\n%s\r\n", kl, key, g_vlen, val);
            else if (strcmp(g_op, "incr") == 0)
                o += (size_t)sprintf(out + o, "*2\r\n$4\r\nINCR\r\n$%d\r\n%s\r\n", kl, key);
            else
                o += (size_t)sprintf(out + o, "*2\r\n$3\r\nGET\r\n$%d\r\n%s\r\n", kl, key);
        }
        t0 = now_s();
        if (send_all(fd, out, o) != 0 || read_replies(fd, b, rbuf, 1 << 20) != 0) { j->err = 1; break; }
        j->lat[j->nlat++] = now_s() - t0;
        j->done += b;
    }
    close(fd); free(val); free(out); free(rbuf);
    return NULL;
}

static int cmpd(const void *a, const void *b) {
    double x = *(const double*)a, y = *(const double*)b; return x < y ? -1 : x > y;
}

int main(int argc, char **argv) {
    int i; pthread_t *th; job_t *jobs; double t0, t1, *all; long total = 0, nl = 0, p = 0;
    for (i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--host") && i + 1 < argc) g_host = argv[++i];
        else if (!strcmp(argv[i], "--port") && i + 1 < argc) g_port = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--clients") && i + 1 < argc) g_clients = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--n") && i + 1 < argc) g_n = atol(argv[++i]);
        else if (!strcmp(argv[i], "--pipeline") && i + 1 < argc) g_depth = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--vlen") && i + 1 < argc) g_vlen = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--op") && i + 1 < argc) g_op = argv[++i];
    }
    if (g_depth < 1) g_depth = 1;
    th = malloc(sizeof *th * (size_t)g_clients); jobs = calloc((size_t)g_clients, sizeof *jobs);
    t0 = now_s();
    for (i = 0; i < g_clients; i++) { jobs[i].id = i; pthread_create(&th[i], NULL, worker, &jobs[i]); }
    for (i = 0; i < g_clients; i++) { pthread_join(th[i], NULL); total += jobs[i].done; nl += jobs[i].nlat; }
    t1 = now_s();
    all = malloc(sizeof(double) * (size_t)(nl + 1));
    for (i = 0; i < g_clients; i++) { memcpy(all + p, jobs[i].lat, sizeof(double) * (size_t)jobs[i].nlat); p += jobs[i].nlat; if (jobs[i].err) printf("client %d error\n", i); }
    qsort(all, (size_t)nl, sizeof(double), cmpd);
    printf("NET %-5s: %ld ops, %d clients, pipeline %d, vlen %d: %.0f ops/sec  (batch p50 %.0fus p99 %.0fus)\n",
           g_op, total, g_clients, g_depth, g_vlen, total / (t1 - t0 + 1e-9),
           nl ? all[nl / 2] * 1e6 : 0, nl ? all[(long)(nl * 0.99)] * 1e6 : 0);
    return 0;
}
