/* superdb_resp — implementation. See superdb_resp.h. */
#include "superdb_resp.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <inttypes.h>

/* ---------- reply builders ---------- */

void sb_init(sbuf_t *s) { s->data = NULL; s->len = 0; s->cap = 0; }

void sb_free(sbuf_t *s) {
    if (s) { free(s->data); s->data = NULL; s->len = 0; s->cap = 0; }
}

void sb_append(sbuf_t *s, const void *p, size_t n) {
    if (s->len + n + 1 > s->cap) {
        size_t nc = s->cap ? s->cap * 2 : 256;
        char *nd;
        while (nc < s->len + n + 1) nc *= 2;
        nd = (char*)realloc(s->data, nc);
        if (!nd) return; /* OOM: reply truncated; caller still sends prefix */
        s->data = nd;
        s->cap = nc;
    }
    memcpy(s->data + s->len, p, n);
    s->len += n;
    s->data[s->len] = '\0';
}

void sb_str(sbuf_t *s, const char *t) { sb_append(s, t, strlen(t)); }
void sb_ok(sbuf_t *s) { sb_str(s, "+OK\r\n"); }

void sb_err(sbuf_t *s, const char *m) {
    sb_str(s, "-ERR "); sb_str(s, m); sb_str(s, "\r\n");
}

void sb_int(sbuf_t *s, int64_t v) {
    char b[64]; int n = snprintf(b, sizeof b, ":%" PRId64 "\r\n", v);
    if (n > 0) sb_append(s, b, (size_t)n);
}

void sb_bulk(sbuf_t *s, const void *p, size_t n) {
    char b[64]; int h;
    if (!p) { sb_str(s, "$-1\r\n"); return; }
    h = snprintf(b, sizeof b, "$%lu\r\n", (unsigned long)n);
    if (h > 0) sb_append(s, b, (size_t)h);
    sb_append(s, p, n);
    sb_str(s, "\r\n");
}

void sb_bulk_str(sbuf_t *s, const char *t) {
    if (!t) sb_str(s, "$-1\r\n");
    else sb_bulk(s, t, strlen(t));
}

void sb_nil(sbuf_t *s) { sb_str(s, "$-1\r\n"); }

void sb_array(sbuf_t *s, size_t n) {
    char b[64];
    int h = snprintf(b, sizeof b, "*%lu\r\n", (unsigned long)n);
    if (h > 0) sb_append(s, b, (size_t)h);
}

void sb_raw_err(sbuf_t *s, const char *m) {
    sb_str(s, "-"); sb_str(s, m); sb_str(s, "\r\n");
}

int sdb_cmd_eq(const char *a, const char *b) {
    while (*a && *b) {
        char ca = *a++, cb = *b++;
        if (ca >= 'A' && ca <= 'Z') ca += 32;
        if (cb >= 'A' && cb <= 'Z') cb += 32;
        if (ca != cb) return 0;
    }
    return *a == *b;
}

/* ---------- request parsing ---------- */

/* Parses a decimal at p (stopping at end), requiring it to be followed by \r or
 * \n. Returns the number of digits, or 0 if there are none / it is too long. */
static size_t scan_num(const char *p, const char *end, long *out) {
    const char *q = p;
    long v = 0;
    while (q < end && *q >= '0' && *q <= '9') {
        if (q - p >= 10) return 0;
        v = v * 10 + (*q - '0');
        q++;
    }
    if (q == p || q >= end || (*q != '\r' && *q != '\n')) return 0;
    *out = v;
    return (size_t)(q - p);
}

/* Builds the single-allocation argv block: [char*[n]] [size_t[n]] [bytes...].
 * Every arg is NUL-terminated. Free with sdb_free_argv (one free). */
int sdb_argv_make(const char *const *args, const size_t *lens, int n,
                  char ***argv, size_t **arglen) {
    size_t total = (size_t)n * (sizeof(char*) + sizeof(size_t)), i;
    char *blk, *d;
    char **av;
    size_t *al;
    for (i = 0; i < (size_t)n; i++) total += lens[i] + 1;
    blk = (char*)malloc(total ? total : 1);
    if (!blk) return -1;
    av = (char**)blk;
    al = (size_t*)(blk + (size_t)n * sizeof(char*));
    d = blk + (size_t)n * (sizeof(char*) + sizeof(size_t));
    for (i = 0; i < (size_t)n; i++) {
        av[i] = d;
        al[i] = lens[i];
        if (lens[i]) memcpy(d, args[i], lens[i]);
        d[lens[i]] = '\0';
        d += lens[i] + 1;
    }
    *argv = av; *arglen = al;
    return 0;
}

int sdb_parse_resp(const char *p, size_t len,
                   char ***argv, size_t **arglen,
                   int *argc, size_t *consumed) {
    const char *end = p + len, *q;
    size_t pos, data = 0, n;
    long narg, i, v;
    char *blk, *d;
    char **av;
    size_t *al;

    if (len < 1 || p[0] != '*') return 0;
    /* pass 1: validate the whole request without allocating */
    {
        const char *eol = memchr(p, '\n', len);
        size_t dg;
        if (!eol) return 0;
        dg = scan_num(p + 1, end, &v);
        if (!dg || v <= 0 || v > 1024) return -1;
        narg = v;
        pos = (size_t)(eol - p) + 1;
    }
    for (i = 0; i < narg; i++) {
        const char *eol;
        size_t dg;
        if (pos >= len) return 0;
        if (p[pos] != '$') return -1;
        eol = memchr(p + pos, '\n', len - pos);
        if (!eol) return 0;
        dg = scan_num(p + pos + 1, end, &v);
        if (!dg || v > 64*1024*1024) return -1;
        pos = (size_t)(eol - p) + 1;
        if (len - pos < (size_t)v + 2) return 0;
        pos += (size_t)v;
        if (!(p[pos] == '\r' && p[pos+1] == '\n')) {
            if (p[pos] != '\n') return -1;
            pos += 1;
        } else pos += 2;
        data += (size_t)v + 1;
    }
    /* pass 2: one allocation, copy the arguments out */
    n = (size_t)narg;
    blk = (char*)malloc(n * (sizeof(char*) + sizeof(size_t)) + data);
    if (!blk) return -1;
    av = (char**)blk;
    al = (size_t*)(blk + n * sizeof(char*));
    d = blk + n * (sizeof(char*) + sizeof(size_t));
    q = memchr(p, '\n', len) + 1;
    for (i = 0; i < narg; i++) {
        size_t bl;
        scan_num(q + 1, end, &v);
        bl = (size_t)v;
        q = memchr(q, '\n', (size_t)(end - q)) + 1;
        av[i] = d;
        al[i] = bl;
        memcpy(d, q, bl);
        d[bl] = '\0';
        d += bl + 1;
        q += bl;
        q += (q[0] == '\r') ? 2 : 1;
    }
    *argv = av; *arglen = al; *argc = (int)narg; *consumed = pos;
    return 1;
}

static int parse_inline_loose(const char *buf, size_t len,
                     char ***argv, size_t **arglen,
                     int *argc, size_t *consumed) {
    const char *eol = memchr(buf, '\n', len);
    size_t linelen;
    char *line, *tok;
    char **av = NULL; size_t *al = NULL;
    int cap = 0, n = 0;
    size_t i;

    if (!eol) return 0;
    linelen = (size_t)(eol - buf);
    if (linelen > 0 && buf[linelen-1] == '\r') linelen--;
    line = (char*)malloc(linelen + 1);
    if (!line) return -1;
    memcpy(line, buf, linelen);
    line[linelen] = 0;
    *consumed = (size_t)(eol - buf) + 1;

    /* tokenize: for SET, rejoin tail so values with spaces work */
    tok = line;
    /* skip leading spaces */
    while (*tok == ' ' || *tok == '\t') tok++;
    while (*tok) {
        char *end = tok;
        while (*end && *end != ' ' && *end != '\t') end++;
        if (n >= cap) {
            int nc = cap ? cap * 2 : 8;
            char **na = (char**)realloc(av, (size_t)nc * sizeof(*na));
            if (!na) { free(line);
                for (i = 0; i < (size_t)n; i++) free(av[i]);
                free(av); free(al); return -1; }
            av = na;
            {
                size_t *nl = (size_t*)realloc(al, (size_t)nc * sizeof(*nl));
                if (!nl) { free(line);
                    for (i = 0; i < (size_t)n; i++) free(av[i]);
                    free(av); free(al); return -1; }
                al = nl;
            }
            cap = nc;
        }
        {
            size_t tl = (size_t)(end - tok);
            av[n] = (char*)malloc(tl + 1);
            if (!av[n]) { free(line);
                for (i = 0; i < (size_t)n; i++) free(av[i]);
                free(av); free(al); return -1; }
            memcpy(av[n], tok, tl); av[n][tl] = 0; al[n] = tl; n++;
        }
        if (!*end) break;
        *end = 0;
        tok = end + 1;
        while (*tok == ' ' || *tok == '\t') tok++;
        /* SET key <rest-of-line>: join remaining as value */
        if (n == 2 && av[0] && (sdb_cmd_eq(av[0], "SET"))) {
            if (*tok) {
                size_t rest = strlen(tok);
                char *joined = (char*)malloc(rest + 1);
                if (!joined) { free(line);
                    for (i = 0; i < (size_t)n; i++) free(av[i]);
                    free(av); free(al); return -1; }
                /* collect remaining tokens with single spaces */
                joined[0] = 0;
                {
                    char *r = tok;
                    size_t jl = 0;
                    while (*r) {
                        char *e2 = r;
                        while (*e2 && *e2 != ' ' && *e2 != '\t') e2++;
                        if (jl) joined[jl++] = ' ';
                        memcpy(joined + jl, r, (size_t)(e2 - r));
                        jl += (size_t)(e2 - r);
                        if (!*e2) break;
                        r = e2 + 1;
                        while (*r == ' ' || *r == '\t') r++;
                    }
                    joined[jl] = 0;
                    /* keep av[0]=cmd, av[1]=key; append joined value as av[2] */
                    if (n == 2) {
                        av[n] = joined; al[n] = strlen(joined); n++;
                    } else { free(joined); }
                }
            } else {
                /* SET with no value yet: leave for arity error */
            }
            break;
        }
    }
    free(line);
    if (n == 0) {
        free(av); free(al);
        *argv = NULL; *arglen = NULL; *argc = 0;
        return 1; /* empty line: caller ignores */
    }
    *argv = av; *arglen = al; *argc = n;
    return 1;
}

/* Inline (telnet) requests are a debugging path: tokenize with separate
 * allocations, then pack into the same single-block layout as RESP. */
int sdb_parse_inline(const char *buf, size_t len,
                     char ***argv, size_t **arglen,
                     int *argc, size_t *consumed) {
    char **av = NULL; size_t *al = NULL;
    int n = 0, r, i, rc;
    r = parse_inline_loose(buf, len, &av, &al, &n, consumed);
    if (r != 1) return r;
    if (n == 0) { *argv = NULL; *arglen = NULL; *argc = 0; return 1; }
    rc = sdb_argv_make((const char *const*)av, al, n, argv, arglen);
    for (i = 0; i < n; i++) free(av[i]);
    free(av); free(al);
    if (rc != 0) return -1;
    *argc = n;
    return 1;
}

void sdb_free_argv(char **argv, size_t *arglen, int argc) {
    (void)arglen; (void)argc;
    free(argv);   /* argv, arglen and the bytes are one block */
}
