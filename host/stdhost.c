/* The standard host (SPEC §11): streams, arguments, the clock and
 * randomness (part 1), files (part 2, files.c) and serving (part 3: serve.c,
 * listing.c, watch.c), under grants, with every request recorded and replayable.
 *
 * Two rules hold the line. Guest memory is reached only through rbuffer and
 * wbuffer below: trine_host_get to read and trine_host_get_w to write, the
 * checks a guest load and a guest store make, so no request can read or write
 * past a buffer, or write where the guest could not. And nothing
 * is ambient: a service not granted answers
 * DENIED, as a value, and a malformed request answers BAD_REQUEST. */
#include "stdhost_int.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#if defined(_WIN32)
#include <windows.h>
#define tell64(f)       _ftelli64(f)
#define seek64(f, o, w) _fseeki64(f, o, w)
#else
#define tell64(f)       ((int64_t)ftello(f))
#define seek64(f, o, w) fseeko(f, (off_t)(o), w)
#endif

#define LOG_CAP   (16u << 20)        /* §11.7: 16 MiB, then truncated */
#define LOG_VERSION 2u               /* r1-r7 and a header   */
#define HDR_BYTES 96u                /* §11.7, version 2               */
#define ENT_BYTES 80u                /* fixed part of one entry        */

/* §11.7: FNV-1a 32 over what the guest sent, so a replay notices a changed path
 * or changed output, not only changed registers. */
static uint32_t fnv32(uint32_t h, const uint8_t *p, size_t n)
{
    for (size_t i = 0; i < n; i++) h = (h ^ p[i]) * 16777619u;
    return h;
}

static void put32(uint8_t *p, uint32_t v) { for (int i = 0; i < 4; i++) p[i] = (uint8_t)(v >> (8 * i)); }
static void put64(uint8_t *p, int64_t sv)
{ uint64_t v = (uint64_t)sv; for (int i = 0; i < 8; i++) p[i] = (uint8_t)(v >> (8 * i)); }
static uint32_t get32(const uint8_t *p)
{ uint32_t v = 0; for (int i = 3; i >= 0; i--) v = (v << 8) | p[i]; return v; }
static int64_t get64(const uint8_t *p)
{ uint64_t v = 0; for (int i = 7; i >= 0; i--) v = (v << 8) | p[i]; return (int64_t)v; }

TrineStdHost *trine_stdhost_new(void)
{
    TrineStdHost *h = calloc(1, sizeof *h);
    if (!h) return NULL;
    h->cap = 4096;
    h->log = malloc(h->cap);
    if (!h->log) { free(h); return NULL; }
    memset(h->log, 0, HDR_BYTES);       /* filled in by trine_stdhost_log */
    h->len = HDR_BYTES;
    return h;
}

void trine_stdhost_free(TrineStdHost *h)
{
    if (!h) return;
    for (int i = 0; i < TSH_SLOTS; i++) {
        if (h->slot[i].f) fclose(h->slot[i].f);
        free(h->slot[i].real);
        free(h->slot[i].buf);
        tsh_watch_close(h->slot[i].w);
    }
    free(h->log);
    free(h);
}

int trine_stdhost_grant_dir(TrineStdHost *h, const char *path, int rw)
{
    int k = 3 + h->ndirs;
    if (k >= TSH_SLOTS) return -1;
    char *real = tsh_realdir(path);
    if (!real) return -1;
    h->slot[k].kind = SLOT_DIR;
    h->slot[k].rw = rw;
    h->slot[k].real = real;
    h->ndirs++;
    return k;
}

/* A handle's slot, if it is of `kind`; NULL otherwise (BAD_HANDLE). */
static TshSlot *slot_of(TrineStdHost *h, int64_t handle, int kind)
{
    if (handle < 3 || handle >= TSH_SLOTS || h->slot[handle].kind != kind) return NULL;
    return &h->slot[handle];
}

void trine_stdhost_grant(TrineStdHost *h, unsigned grants, uint64_t seed)
{
    h->grants |= grants;
    if (grants & TSH_G_RANDOM) h->rng = h->seed = seed;
}

/* The log's digest against the image's, once both are known. */
static int digest_check(TrineStdHost *h)
{
    static const uint8_t none[32];
    /* only while replaying. `rp` is NULL otherwise, and NULL + 16 is
     * undefined: clang's UB-trapping build stopped every host request here. */
    if (!h->replaying || !h->have_digest) return 0;
    const uint8_t *d = h->rp + 16;
    if (!memcmp(d, none, 32) || !memcmp(d, h->digest, 32)) return 0;
    snprintf(h->err, sizeof h->err, "replay: the log was recorded from a different image");
    return -1;
}

int trine_stdhost_image(TrineStdHost *h, const uint8_t *bytes, size_t n)
{
    tsh_sha256(bytes, n, h->digest);
    h->have_digest = 1;
    return digest_check(h);
}

void trine_stdhost_args(TrineStdHost *h, int argc, char **argv) { h->argc = argc; h->argv = argv; }

int trine_stdhost_replay(TrineStdHost *h, const uint8_t *log, size_t len)
{
    if (len < 16 || memcmp(log, "TRINEREC", 8)) {
        snprintf(h->err, sizeof h->err, "replay: not a Trine run log"); return -1;
    }
    if (get32(log + 8) != LOG_VERSION || len < HDR_BYTES) {
        snprintf(h->err, sizeof h->err, "replay: a version %u log; this host reads version %u",
                 get32(log + 8), LOG_VERSION); return -1;
    }
    if (get32(log + 12) & 1u) {
        snprintf(h->err, sizeof h->err, "replay: the log was truncated when it was recorded"); return -1;
    }
    h->rp = log; h->rlen = len; h->rpos = HDR_BYTES; h->replaying = 1;
    return digest_check(h);
}

const char *trine_stdhost_error(const TrineStdHost *h) { return h->err; }

const uint8_t *trine_stdhost_log(const TrineStdHost *h, size_t *len)
{
    /* §11.7, version 2: what the run was, so a replay can refuse the wrong one. */
    uint8_t *p = h->log;
    memcpy(p, "TRINEREC", 8);
    put32(p + 8, LOG_VERSION);
    put32(p + 12, h->truncated ? 1u : 0u);
    if (h->have_digest) memcpy(p + 16, h->digest, 32);
    const char *rel = trine_release();
    memset(p + 48, 0, 16);
    memcpy(p + 48, rel, strlen(rel) < 15 ? strlen(rel) : 15);
    put32(p + 64, h->grants);
    put32(p + 68, (uint32_t)h->ndirs);
    uint64_t rw = 0;
    for (int i = 0; i < h->ndirs; i++) if (h->slot[3 + i].rw) rw |= (uint64_t)1 << i;
    put64(p + 72, (int64_t)rw);
    put64(p + 80, (int64_t)h->seed);
    put32(p + 88, h->mem);
    put32(p + 92, 0);
    *len = h->len;
    return h->log;
}

static void record(TrineStdHost *h, uint32_t k, uint32_t dig, const int64_t r[8], int64_t r0,
                   const uint8_t *payload, uint32_t n)
{
    if (h->truncated) return;
    size_t need = h->len + ENT_BYTES + n;
    if (need > LOG_CAP) { h->truncated = 1; return; }
    if (need > h->cap) {
        size_t cap = h->cap;
        while (cap < need) cap *= 2;
        uint8_t *g = realloc(h->log, cap);
        if (!g) { h->truncated = 1; return; }
        h->log = g; h->cap = cap;
    }
    uint8_t *e = h->log + h->len;
    put32(e, k); put32(e + 4, dig);
    for (int i = 1; i <= 7; i++) put64(e + 8 * i, r[i]);     /* +8 .. +56 */
    put64(e + 64, r0);
    put32(e + 72, n); put32(e + 76, 0);
    if (n) memcpy(e + ENT_BYTES, payload, n);
    h->len = need;
}

/* The lowest free handle above the granted directories (§11.4), or TSH_SLOTS. */
static int free_slot(const TrineStdHost *h)
{
    int fs = 3 + h->ndirs;
    while (fs < TSH_SLOTS && h->slot[fs].kind != SLOT_FREE) fs++;
    return fs;
}

/* An open handle of any kind but a directory, or NULL. */
static TshSlot *open_slot(TrineStdHost *h, int64_t handle)
{
    if (handle < 3 || handle >= TSH_SLOTS) return NULL;
    int k = h->slot[handle].kind;
    return k == SLOT_FREAD || k == SLOT_FWRITE || k == SLOT_LIST || k == SLOT_WATCH ? &h->slot[handle] : NULL;
}

/* A guest buffer holding `want` bytes, or NULL (BAD_REQUEST). rbuffer is for a request that reads the guest's
 * bytes, wbuffer for one that fills them. */
static const uint8_t *rbuffer(const TrineVM *vm, int64_t ref, int64_t want)
{
    void *p; uint32_t len;
    if (trine_host_get(vm, ref, &p, &len)) return NULL;
    if (want < 0 || (uint64_t)want > len) return NULL;
    return p;
}
static uint8_t *wbuffer(TrineVM *vm, int64_t ref, int64_t want)
{
    void *p; uint32_t len;
    if (trine_host_get_w(vm, ref, &p, &len)) return NULL;
    if (want < 0 || (uint64_t)want > len) return NULL;
    return p;
}

static int64_t clock_ns(int wall)
{
#if defined(_WIN32)
    if (wall) {
        FILETIME ft; GetSystemTimePreciseAsFileTime(&ft);
        uint64_t t = ((uint64_t)ft.dwHighDateTime << 32) | ft.dwLowDateTime;
        return (int64_t)((t - 116444736000000000ull) * 100u);
    }
    LARGE_INTEGER f, c; QueryPerformanceFrequency(&f); QueryPerformanceCounter(&c);
    return (int64_t)((double)c.QuadPart * 1e9 / (double)f.QuadPart);
#else
    struct timespec ts;
    clock_gettime(wall ? CLOCK_REALTIME : CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
#endif
}

static uint64_t splitmix64(uint64_t *s)
{
    uint64_t z = (*s += 0x9E3779B97F4A7C15ull);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    return z ^ (z >> 31);
}

/* One live request: the reply, and any bytes written into guest memory. */
static int64_t serve(TrineStdHost *h, TrineVM *vm, uint32_t k, const int64_t r[8],
                     uint8_t **payload, uint32_t *n)
{
    *payload = NULL; *n = 0;
    uint8_t *p;             /* a buffer this request fills */
    const uint8_t *q;       /* a buffer this request reads */
    switch (k) {
    case TSH_READ: {
        TshSlot *s = r[1] == 0 ? NULL : open_slot(h, r[1]);
        if (r[1] == 0 && !(h->grants & TSH_G_STDIN)) return TSH_DENIED;
        if (r[1] != 0 && (!s || s->kind == SLOT_FWRITE)) return TSH_BAD_HANDLE;   /* none, or not readable */
        if (!(p = wbuffer(vm, r[2], r[3]))) return TSH_BAD_REQUEST;
        int64_t got;
        if (!s) got = tsh_stdin_read(p, (size_t)r[3]);                /* §11.11: what has arrived */
        else if (s->kind == SLOT_FREAD) {
#ifndef TRINE_HOST_CTL_STICKYEOF
            /* glibc keeps a stream at its end of file until told otherwise, so a file
             * another handle had appended to went on reading 0 bytes on Linux. SPEC 11.9: the bytes are read. */
            clearerr(s->f);
#endif
            size_t g = fread(p, 1, (size_t)r[3], s->f);               /* a file: full reads */
            got = g < (size_t)r[3] && ferror(s->f) ? TSH_IO : (int64_t)g;
        } else if (s->kind == SLOT_LIST) {
            size_t left = s->blen - s->bpos, c = left < (size_t)r[3] ? left : (size_t)r[3];
            memcpy(p, s->buf + s->bpos, c);
            s->bpos += c;
            got = (int64_t)c;
        } else got = tsh_watch_read(s->w, p, (size_t)r[3]);          /* whole lines, never waits */
        if (got < 0) return got;
        *payload = p; *n = (uint32_t)got;
        return got;
    }
    case TSH_WRITE: {
        FILE *f;
        TshSlot *s;
        if (r[1] == 1) { if (!(h->grants & TSH_G_STDOUT)) return TSH_DENIED; f = stdout; }
        else if (r[1] == 2) { if (!(h->grants & TSH_G_STDERR)) return TSH_DENIED; f = stderr; }
        else if ((s = slot_of(h, r[1], SLOT_FWRITE))) f = s->f;
        else return TSH_BAD_HANDLE;
        if (!(q = rbuffer(vm, r[2], r[3]))) return TSH_BAD_REQUEST;
        size_t put = fwrite(q, 1, (size_t)r[3], f);
        /* the bytes are in the stream's buffer; whether they arrived is the flush's
         * answer. Dropped, a write to a closed pipe or a full disk answered as written. */
        int lost = fflush(f) != 0;
#ifdef TRINE_HOST_CTL_NOFLUSH
        lost = 0;
#endif
        return put < (size_t)r[3] || lost ? TSH_IO : (int64_t)put;
    }
    case TSH_OPEN: {                             /* §11.9 */
        TshSlot *d = slot_of(h, r[1], SLOT_DIR);
        if (!d) return TSH_BAD_HANDLE;
        if (r[4] < 0 || r[4] > 2) return TSH_BAD_REQUEST;
        if (r[4] == 1 && !d->rw) return TSH_DENIED;
        if (!(q = rbuffer(vm, r[2], r[3]))) return TSH_BAD_REQUEST;
        int64_t v = r[4] == 2 && r[3] == 0 ? 0 : tsh_path_check(q, (size_t)r[3]);   /* a listing may name the grant */
        if (v) return v;
        int fs = free_slot(h);
        if (fs == TSH_SLOTS) return TSH_LIMIT;
        char rel[1025];
        memcpy(rel, q, (size_t)r[3]);
        rel[r[3]] = 0;
        if (r[4] == 2) {                         /* §11.11: a listing */
            uint8_t *text; size_t len;
            v = tsh_list(d, rel, &text, &len);
            if (v) return v;
            h->slot[fs].kind = SLOT_LIST;
            h->slot[fs].buf = text; h->slot[fs].blen = len; h->slot[fs].bpos = 0;
            return fs;
        }
        FILE *f = NULL;
        v = tsh_open_file(d, rel, (int)r[4], &f);
        if (v) return v;
        h->slot[fs].kind = r[4] ? SLOT_FWRITE : SLOT_FREAD;
        h->slot[fs].f = f;
        return fs;
    }
    case TSH_CLOSE: {
        TshSlot *s = open_slot(h, r[1]);
        if (!s) return TSH_BAD_HANDLE;
        int bad = s->f && fclose(s->f) != 0;
        free(s->buf);
        tsh_watch_close(s->w);
        s->f = NULL; s->buf = NULL; s->blen = s->bpos = 0; s->w = NULL; s->kind = SLOT_FREE;
        return bad ? TSH_IO : 0;
    }
    case TSH_SIZE: {
        TshSlot *s = open_slot(h, r[1]);
        if (s && s->kind == SLOT_LIST) return (int64_t)s->blen;
        if (!s || s->kind == SLOT_WATCH) return TSH_BAD_HANDLE;
        fflush(s->f);
        int64_t at = tell64(s->f);          /* 64-bit everywhere: Windows' long is 32 */
        if (at < 0 || seek64(s->f, 0, SEEK_END)) return TSH_IO;
        int64_t end = tell64(s->f);
        if (end < 0 || seek64(s->f, at, SEEK_SET)) return TSH_IO;
        return end;
    }
    case TSH_ARGC:
        return h->argc;
    case TSH_ARG: {
        if (r[1] < 0 || r[1] >= h->argc) return TSH_NOT_FOUND;
        if (!(p = wbuffer(vm, r[2], r[3]))) return TSH_BAD_REQUEST;
        size_t full = strlen(h->argv[r[1]]);
        size_t c = full < (size_t)r[3] ? full : (size_t)r[3];
        memcpy(p, h->argv[r[1]], c);
        *payload = p; *n = (uint32_t)c;
        return (int64_t)full;
    }
    case TSH_CLOCK:
        if (!(h->grants & TSH_G_CLOCK)) return TSH_DENIED;
        if (r[1] != 0 && r[1] != 1) return TSH_BAD_REQUEST;
        return clock_ns((int)r[1]);
    case TSH_RANDOM:
        if (!(h->grants & TSH_G_RANDOM)) return TSH_DENIED;
        return (int64_t)(splitmix64(&h->rng) >> 1);
    case TSH_WAIT: {                             /* §11.11 */
        if (r[2] < 1 || r[2] > TSH_SLOTS || r[3] < -1) return TSH_BAD_REQUEST;
        if (!(q = rbuffer(vm, r[1], r[2] * 8))) return TSH_BAD_REQUEST;
        int64_t hs[TSH_SLOTS];
        memcpy(hs, q, (size_t)r[2] * 8);
        return tsh_wait(h, hs, r[2], r[3]);
    }
    case TSH_WATCH: {                            /* §11.11 */
        TshSlot *d = slot_of(h, r[1], SLOT_DIR);
        if (!d) return TSH_BAD_HANDLE;
        int fs = free_slot(h);
        if (fs == TSH_SLOTS) return TSH_LIMIT;
        TshWatch *w = NULL;
        int64_t v = tsh_watch_open(d->real, &w);
        if (v) return v;
        h->slot[fs].kind = SLOT_WATCH;
        h->slot[fs].w = w;
        return fs;
    }
    default:
        return TSH_UNSUPPORTED;      /* 0, and every unassigned standard number */
    }
}

/* One replayed request: the logged answer, checked against what was asked. */
static int replay_one(TrineStdHost *h, TrineVM *vm, uint32_t k, uint32_t dig, const int64_t r[8])
{
    const uint8_t *e = h->rp + h->rpos;
    if (h->rpos + ENT_BYTES > h->rlen) {
        snprintf(h->err, sizeof h->err, "replay: the log ends before request %llu (K %u)",
                 (unsigned long long)h->nreq + 1, k);
        return -1;
    }
    uint32_t n = get32(e + 72);
    int same = get32(e) == k && get32(e + 4) == dig;
    for (int i = 1; i <= 7; i++) same = same && get64(e + 8 * i) == r[i];
#ifndef TRINE_HOSTW_CTL_REPLAYN
    /* the bytes a request is answered with are never more than its r3 (READ
     * and ARG, the two that fill a buffer), so a log that says otherwise is not this run's. The buffer's own size
     * is checked below, so the bytes stayed inside the object; they were more than the program asked for. */
    if (n && (r[3] < 0 || (uint64_t)n > (uint64_t)r[3])) {
        snprintf(h->err, sizeof h->err, "replay diverged at request %llu: the log answers K %u with %u bytes, "
                 "more than the %lld asked for", (unsigned long long)h->nreq + 1, k, n, (long long)r[3]);
        return -1;
    }
#endif
    if (h->rpos + ENT_BYTES + n > h->rlen || !same) {
        snprintf(h->err, sizeof h->err, "replay diverged at request %llu: K %u (r1 %lld, r3 %lld), "
                 "the log has K %u", (unsigned long long)h->nreq + 1, k, (long long)r[1],
                 (long long)r[3], get32(e));
        return -1;
    }
    int64_t r0 = get64(e + 64);
    if (n) {
        uint8_t *p = wbuffer(vm, r[2], n);
        if (!p) { snprintf(h->err, sizeof h->err, "replay: request %llu's buffer no longer holds %u bytes",
                           (unsigned long long)h->nreq + 1, n); return -1; }
        memcpy(p, e + ENT_BYTES, n);
    }
    /* A write that succeeded is written again, so a replay prints what the run printed. */
    if (k == TSH_WRITE && r0 > 0 && (r[1] == 1 || r[1] == 2)) {
        const uint8_t *p = rbuffer(vm, r[2], r0);
        if (p) { FILE *f = r[1] == 1 ? stdout : stderr; fwrite(p, 1, (size_t)r0, f); fflush(f); }
    }
    h->rpos += ENT_BYTES + n;
    trine_vm_set_reg(vm, 0, r0);
    return 0;
}

int trine_stdhost_answer(TrineStdHost *h, TrineVM *vm)
{
    if (trine_vm_trap(vm) != TRAP_HOST) return 1;
    uint32_t k = (uint32_t)trine_vm_trap_arg(vm);
    if (k >= TSH_K_PRIVATE) return 1;
    int64_t r[8] = { 0 };                       /* §4.6: arguments in r1-r7 */
    for (unsigned i = 1; i <= 7; i++) r[i] = trine_vm_reg(vm, i);
    if (h->nreq == 0) {                         /* the VM's memory, for the header */
        uint32_t m = trine_vm_mem_size(vm), lm = h->replaying ? get32(h->rp + 88) : 0;
        if (lm && lm != m) {
            snprintf(h->err, sizeof h->err, "replay: the log's VM had %u bytes of memory, this one has %u", lm, m);
            return -1;
        }
        h->mem = m;
    }
    /* What the guest SENT, digested (§11.7): a WRITE's data, an OPEN's mode and path,
     * a WAIT's list of handles (§11.11). */
    uint32_t dig = 0;
    if (k == TSH_WRITE || k == TSH_OPEN) {
        const uint8_t *q = rbuffer(vm, r[2], r[3]);
        if (q) {
            uint8_t mode = (uint8_t)r[4];
            dig = 2166136261u;
            if (k == TSH_OPEN) dig = fnv32(dig, &mode, 1);
            dig = fnv32(dig, q, (size_t)r[3]);
        }
    } else if (k == TSH_WAIT && r[2] >= 1 && r[2] <= TSH_SLOTS) {
        const uint8_t *q = rbuffer(vm, r[1], r[2] * 8);
        if (q) dig = fnv32(2166136261u, q, (size_t)r[2] * 8);
    }
    if (h->replaying) {
        if (replay_one(h, vm, k, dig, r)) return -1;
        h->nreq++;
        return 0;
    }
    uint8_t *payload; uint32_t n;
    int64_t r0 = serve(h, vm, k, r, &payload, &n);
    record(h, k, dig, r, r0, payload, n);
    trine_vm_set_reg(vm, 0, r0);
    h->nreq++;
    return 0;
}

/* §11.10: what each standard service is called and which grants can answer it. */
const char *trine_stdhost_service(uint32_t k, const char **needs)
{
    static const char *const T[][2] = {
        { NULL, "-" },                          /* 0: never a service */
        { "read",   "stdin|dir:PATH" },
        { "write",  "stdout|stderr|dir:PATH:rw" },
        { "argc",   "-" },
        { "arg",    "-" },
        { "clock",  "clock" },
        { "random", "random:SEED" },
        { "open",   "dir:PATH[:rw]" },
        { "close",  "dir:PATH[:rw]" },
        { "size",   "dir:PATH[:rw]" },
        { "wait",   "stdin|dir:PATH" },
        { "watch",  "dir:PATH" },
    };
    uint32_t i = k < sizeof T / sizeof T[0] ? k : 0;
    if (needs) *needs = T[i][1];
    return T[i][0];
}
