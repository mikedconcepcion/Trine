/* Dispatch chooses its workers from timed real calls. */
#include "trine_int.h"
#include <stdlib.h>
#include <string.h>

#define LN_CLASSES 33               /* a quantity's bit length, 0..32          */
#define LN_SAMP    5               /* a ring of the last five per candidate    */
#define LN_NEED    3               /* compared only with three or more        */
#define LN_REPROBE 64
#define LN_MARGIN  0.90f

typedef struct {
    float    t[TRINE_LN_MAXC][LN_SAMP];   /* ns per unit, a ring per candidate */
    uint8_t  n[TRINE_LN_MAXC], pos[TRINE_LN_MAXC];
    uint8_t  init, best, turn, last, probe, probe_left, settled;   /* settled: loaded, not yet re-probed */
    uint16_t since;
    uint32_t calls, explored;
} Class;

struct TrineLearn {
    int      nc;
    uint32_t cand[TRINE_LN_MAXC];
    uint64_t rng;
    Class    k[TV__COUNT][LN_CLASSES];
};

static int class_of(uint32_t q) { int b = 0; while (q) { b++; q >>= 1; } return b; }

TrineLearn *trine_learn_new(const uint32_t *cand, int ncand)
{
    if (ncand < 1 || ncand > TRINE_LN_MAXC) return NULL;
    TrineLearn *L = calloc(1, sizeof *L);
    if (!L) return NULL;
    L->nc = ncand;
    memcpy(L->cand, cand, (size_t)ncand * sizeof *cand);
    L->rng = 0x9E3779B97F4A7C15ull;
    return L;
}

void trine_learn_free(TrineLearn *L) { free(L); }

/* The estimate: the median of the samples held (three to five); -1 with fewer than three. */
static float est(const Class *c, int i)
{
    int n = c->n[i];
    if (n < LN_NEED) return -1.0f;
    float v[LN_SAMP];
    memcpy(v, c->t[i], (size_t)n * sizeof *v);
    for (int a = 1; a < n; a++) {
        float x = v[a]; int b = a - 1;
        while (b >= 0 && v[b] > x) { v[b + 1] = v[b]; b--; }
        v[b + 1] = x;
    }
    return n % 2 ? v[n / 2] : (v[n / 2 - 1] + v[n / 2]) * 0.5f;
}

static int valid(const TrineLearn *L, int i) { return i >= 0 && i < L->nc; }

int trine_learn_choose(TrineLearn *L, uint16_t kind, uint32_t quantity)
{
    if (!L || kind >= TV__COUNT) return 0;
#ifdef TRINE_DISPATCH_CHAOS
    L->rng = L->rng * 6364136223846793005ull + 1442695040888963407ull;
    (void)quantity;
    return (int)((L->rng >> 33) % (uint64_t)L->nc);
#else
    Class *k = L->k[kind], *c = &k[class_of(quantity)];
    if (!c->init) {                          /* start where the nearest class ended */
        int me = (int)(c - k);
        for (int d = 1; d < LN_CLASSES && !c->init; d++) {
            if (me - d >= 0 && k[me - d].init) c->best = k[me - d].best, c->init = 1;
            else if (me + d < LN_CLASSES && k[me + d].init) c->best = k[me + d].best, c->init = 1;
        }
        c->init = 1;
        c->last = 0xFF;
    }
    c->calls++;
    if (c->probe_left) { c->probe_left--; return c->probe; }
    if (c->settled && c->since < LN_REPROBE) { c->since++; return c->best; }   /* loaded: hold until the first re-probe */
    c->settled = 0;
    for (;;) {
        int b = c->best, order[3] = { b, b + 1, b - 1 };
        for (int j = 0; j < 3; j++)
            if (valid(L, order[j]) && c->n[order[j]] < LN_NEED) return order[j];
        int nb = b;
        float eb = est(c, b);
        for (int j = 1; j < 3; j++) {
            int o = order[j];
            if (!valid(L, o)) continue;
            float eo = est(c, o);
#ifdef TRINE_DISPATCH_CTL_WORST
            if (eo > eb) { nb = o; eb = eo; }
#else
            if (eo < eb * LN_MARGIN) { nb = o; eb = eo; }
#endif
        }
        if (nb == b) break;
        c->best = (uint8_t)nb;               /* climbed: its new neighbours may need samples */
    }
    if (c->since >= LN_REPROBE) {
        c->since = 0;
        c->turn ^= 1;
        int o = c->best + (c->turn ? 1 : -1);
        if (!valid(L, o)) o = c->best + (c->turn ? -1 : 1);
        if (valid(L, o)) { c->probe = (uint8_t)o; c->probe_left = 1; return o; }   /* two in a row */
    }
    c->since++;
    return c->best;
#endif
}

void trine_learn_record(TrineLearn *L, uint16_t kind, uint32_t quantity, int ci, double ns)
{
    if (!L || kind >= TV__COUNT || !valid(L, ci)) return;
    Class *c = &L->k[kind][class_of(quantity)];
    if (!c->init) { c->init = 1; c->last = 0xFF; }
    if (ci != c->best) c->explored++;
    int same = c->last == ci;
    c->last = (uint8_t)ci;
    if (!same) return;                       /* a switch: it warmed the threads, it is not a sample */
    float u = (float)(ns / (double)(quantity ? quantity : 1u));
    c->t[ci][c->pos[ci]] = u;
    c->pos[ci] = (uint8_t)((c->pos[ci] + 1) % LN_SAMP);
    if (c->n[ci] < LN_SAMP) c->n[ci]++;
}

/* ---- carried between processes ------------------------------------------
 * A fixed layout, little-endian as the host writes it: "TRDL", version, the
 * pool's worker count, the processor count, the candidates, then per kind and
 * class: init, best, and each candidate's estimate (-1: not known). Loading
 * gives each known estimate three samples and holds the class at its best
 * until its first re-probe, 64 calls on. */
#define LN_MAGIC 0x4C445254u        /* "TRDL" */
#define LN_VER   1u

static size_t save_size(const TrineLearn *L)
{
    return 16 + 4 * (size_t)TRINE_LN_MAXC
         + (size_t)TV__COUNT * LN_CLASSES * (2 + 4 * (size_t)L->nc);
}

static void put32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
static uint32_t get32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }

size_t trine_learn_save(const TrineLearn *L, uint32_t nthreads, uint32_t cpus, void *buf, size_t cap)
{
    if (!L) return 0;
    size_t need = save_size(L);
    if (!buf || cap < need) return need;
    uint8_t *p = buf;
    put32(p, LN_MAGIC); put32(p + 4, LN_VER); put32(p + 8, nthreads); put32(p + 12, cpus);
    p += 16;
    for (int i = 0; i < TRINE_LN_MAXC; i++, p += 4) put32(p, i < L->nc ? L->cand[i] : 0u);
    for (int k = 0; k < TV__COUNT; k++)
        for (int c = 0; c < LN_CLASSES; c++) {
            const Class *cl = &L->k[k][c];
            *p++ = cl->init; *p++ = cl->best;
            for (int i = 0; i < L->nc; i++, p += 4) { float e = est(cl, i); memcpy(p, &e, 4); }
        }
    return need;
}

int trine_learn_load(TrineLearn *L, uint32_t nthreads, uint32_t cpus, const void *buf, size_t n)
{
    const uint8_t *p = buf;
    if (!L || !buf || n != save_size(L)) return -1;
    if (get32(p) != LN_MAGIC || get32(p + 4) != LN_VER || get32(p + 8) != nthreads || get32(p + 12) != cpus)
        return -1;
    p += 16;
    for (int i = 0; i < TRINE_LN_MAXC; i++, p += 4)
        if (get32(p) != (i < L->nc ? L->cand[i] : 0u)) return -1;
    for (int k = 0; k < TV__COUNT; k++)
        for (int c = 0; c < LN_CLASSES; c++) {
            Class *cl = &L->k[k][c];
            memset(cl, 0, sizeof *cl);
            cl->last = 0xFF;
            cl->init = p[0] ? 1 : 0;
            cl->settled = cl->init;
            cl->best = (uint8_t)(p[1] < L->nc ? p[1] : 0);
            p += 2;
            for (int i = 0; i < L->nc; i++, p += 4) {
                float e; memcpy(&e, p, 4);
                if (e >= 0.0f) {
                    for (int j = 0; j < LN_NEED; j++) cl->t[i][j] = e;
                    cl->n[i] = LN_NEED; cl->pos[i] = LN_NEED;
                }
            }
        }
    return 0;
}

void trine_learn_report(const TrineLearn *L, FILE *out)
{
    static const char *NAME[TV__COUNT] = { "?", "ELEMENTWISE", "MAC", "SCAN", "FSCAN", "GROUP", "GATHER", "FUSE" };
    if (!L) { fprintf(out, "dispatch: not learning (threshold mode, or one worker)\n"); return; }
    fprintf(out, "dispatch: learned (ns per unit; '-' not tried)\n");
    fprintf(out, "  %-11s %-22s %5s", "kind", "quantity", "best");
    for (int i = 0; i < L->nc; i++) fprintf(out, " %7u", L->cand[i]);
    fprintf(out, " %8s %8s\n", "calls", "explored");
    for (int k = 1; k < TV__COUNT; k++)
        for (int c = 0; c < LN_CLASSES; c++) {
            const Class *cl = &L->k[k][c];
            if (!cl->calls && !cl->n[cl->best]) continue;
            uint32_t lo = c ? 1u << (c - 1) : 0u;
            fprintf(out, "  %-11s %10u..%-10u %5u", NAME[k], lo,
                    c >= 32 ? 0xFFFFFFFFu : (c ? (1u << c) - 1u : 0u), L->cand[cl->best]);
            for (int i = 0; i < L->nc; i++) {
                float e = est(cl, i);
                if (e < 0.0f) fprintf(out, " %7s", "-"); else fprintf(out, " %7.3f", (double)e);
            }
            fprintf(out, " %8u %8u\n", cl->calls, cl->explored);
        }
}
