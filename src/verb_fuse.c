/* Verbs: the FUSE, FSCAN and GROUP kernels, and their probes. */
#include "verb_int.h"

/* ---- FUSE: a bounded chain of stages in one pass ----
 * The vocabulary-miss cliff is the reason this exists. Adding a kind per shape does not converge. */
#define FUSE_TILE 256

#define FUSE_EXT(BETTER, MASKED)                                              \
    do {                                                                      \
        int64_t b0 = best, b1 = best, b2 = best, b3 = best;                   \
        uint32_t i = 0;                                                       \
        for (; i + 4 <= n; i += 4) {                                          \
            int64_t v0, v1, v2, v3;                                           \
            memcpy(&v0, sb + (size_t)i * 8, 8);                               \
            memcpy(&v1, sb + (size_t)i * 8 + 8, 8);                           \
            memcpy(&v2, sb + (size_t)i * 8 + 16, 8);                          \
            memcpy(&v3, sb + (size_t)i * 8 + 24, 8);                          \
            int64_t k0 = fuse_key(v0, flip), k1 = fuse_key(v1, flip);         \
            int64_t k2 = fuse_key(v2, flip), k3 = fuse_key(v3, flip);         \
            if (MASKED) {                                                     \
                k0 = (k0 & m[i])     | (id & ~m[i]);                          \
                k1 = (k1 & m[i + 1]) | (id & ~m[i + 1]);                      \
                k2 = (k2 & m[i + 2]) | (id & ~m[i + 2]);                      \
                k3 = (k3 & m[i + 3]) | (id & ~m[i + 3]);                      \
            }                                                                 \
            b0 = (k0 BETTER b0) ? k0 : b0;  b1 = (k1 BETTER b1) ? k1 : b1;    \
            b2 = (k2 BETTER b2) ? k2 : b2;  b3 = (k3 BETTER b3) ? k3 : b3;    \
        }                                                                     \
        for (; i < n; i++) {                                                  \
            int64_t v; memcpy(&v, sb + (size_t)i * 8, 8);                     \
            int64_t k = fuse_key(v, flip);                                    \
            if (MASKED) k = (k & m[i]) | (id & ~m[i]);                        \
            b0 = (k BETTER b0) ? k : b0;                                      \
        }                                                                     \
        b0 = (b1 BETTER b0) ? b1 : b0;  b2 = (b3 BETTER b2) ? b3 : b2;        \
        best = (b2 BETTER b0) ? b2 : b0;                                      \
    } while (0)

/* One tile's extreme, in key space; m is NULL for a terminal-only chain. */
static int64_t fuse_extreme(const uint8_t *sb, const int64_t *m, uint32_t n,
                            uint32_t op, int64_t best)
{
    int64_t flip = fuse_isfloat(op) ? INT64_MAX : 0, id = fuse_ident(op);
#ifdef TRINE_FUSE_CTL_FLT
    /* Control: binary64 compared with `<` on doubles, the value already kept
     * winning a tie. Must FAIL verb_fuse_fminmax. */
    if (flip) {
        int64_t bb = best == id ? id : fuse_key(best, flip);
        for (uint32_t i = 0; i < n; i++) {
            if (m && !m[i]) continue;
            int64_t v; memcpy(&v, sb + (size_t)i * 8, 8);
            double d, bd; memcpy(&d, &v, 8); memcpy(&bd, &bb, 8);
            if (bb == id || (fuse_ismin(op) ? d < bd : d > bd)) bb = v;
        }
        return bb == id ? id : fuse_key(bb, flip);
    }
#endif
    if (fuse_ismin(op)) { if (m) FUSE_EXT(<, 1); else FUSE_EXT(<, 0); }
    else                { if (m) FUSE_EXT(>, 1); else FUSE_EXT(>, 0); }
    return best;
}

/* One stage over a tile, operator resolved OUTSIDE the loop. `first` starts
 * the mask rather than combining into it: an OR against an all-true mask is
 * meaningless, so stage zero establishes and the rest combine. */
#define FUSE_PASS(CMP, COMB)                                            \
    for (uint32_t i = 0; i < n; i++) {                                  \
        int64_t v;                                                      \
        memcpy(&v, base + (size_t)i * 8, 8);                            \
        m[i] COMB -(int64_t)(v CMP t);                                  \
    }

static void fuse_stage(int64_t *m, const uint8_t *base, uint32_t n,
                       int64_t t, uint32_t op, int first)
{
    if (first) {
        switch (op) {
        case FS_AND_GT: case FS_OR_GT: FUSE_PASS(>,  =) break;
        case FS_AND_LT: case FS_OR_LT: FUSE_PASS(<,  =) break;
        case FS_AND_GE: case FS_OR_GE: FUSE_PASS(>=, =) break;
        case FS_AND_LE: case FS_OR_LE: FUSE_PASS(<=, =) break;
        case FS_AND_EQ: case FS_OR_EQ: FUSE_PASS(==, =) break;
        default:                       FUSE_PASS(!=, =) break;
        }
        return;
    }
    switch (op) {
    case FS_AND_GT: FUSE_PASS(>,  &=) break;
    case FS_AND_LT: FUSE_PASS(<,  &=) break;
    case FS_AND_GE: FUSE_PASS(>=, &=) break;
    case FS_AND_LE: FUSE_PASS(<=, &=) break;
    case FS_AND_EQ: FUSE_PASS(==, &=) break;
    case FS_AND_NE: FUSE_PASS(!=, &=) break;
    case FS_OR_GT:  FUSE_PASS(>,  |=) break;
    case FS_OR_LT:  FUSE_PASS(<,  |=) break;
    case FS_OR_GE:  FUSE_PASS(>=, |=) break;
    case FS_OR_LE:  FUSE_PASS(<=, |=) break;
    case FS_OR_EQ:  FUSE_PASS(==, |=) break;
    default:        FUSE_PASS(!=, |=) break;
    }
}

void k_fuse_i64(void *vctx, uint32_t lo, uint32_t hi, uint32_t w)
{
    FuseCtx *cx = vctx;
    if (w >= FUSE_MAXW) w = FUSE_MAXW - 1;
    uint32_t rows = cx->rows, nch = cx->nchunk, nf = cx->nfilter;
    int64_t cnt = 0, sum = 0, ext = fuse_ident(cx->term);
    int64_t term[FUSE_TILE], m[FUSE_TILE];
    for (uint32_t c = lo; c < hi; c++) {
        for (uint32_t t0 = 0; t0 < rows; t0 += FUSE_TILE) {
            uint32_t n = rows - t0 < FUSE_TILE ? rows - t0 : FUSE_TILE;
            /* DISJUNCTIVE NORMAL FORM, and this is what makes the chain
             * boolean-COMPLETE rather than merely useful. */
            const uint8_t *sb = cx->chunk[(size_t)cx->sumcol * nch + c]
                              + (size_t)t0 * 8;
            if (nf == 0) {                /* the terminal alone takes every row */
                if (cx->term == FS_SUM) {
                    cnt += n;
                    for (uint32_t i = 0; i < n; i++) {
                        int64_t v;
                        memcpy(&v, sb + (size_t)i * 8, 8);
                        sum = (int64_t)((uint64_t)sum + (uint64_t)v);
                    }
                } else {
                    cnt += n;
                    ext = fuse_extreme(sb, NULL, n, cx->term, ext);
                }
                continue;
            }
            for (uint32_t i = 0; i < n; i++) m[i] = 0;
            for (uint32_t s = 0; s < nf; s++) {
                const uint8_t *base = cx->chunk[(size_t)cx->st[s].col * nch + c]
                                    + (size_t)t0 * 8;
                uint32_t op = cx->st[s].op;
                int opens = (s == 0) || (op >= FS_OR_GT && op <= FS_OR_NE);
                if (opens) {
                    if (s != 0)                       /* close the last term */
                        for (uint32_t i = 0; i < n; i++) m[i] |= term[i];
                    fuse_stage(term, base, n, cx->st[s].imm, op, 1);
                } else {
                    fuse_stage(term, base, n, cx->st[s].imm, op, 0);
                }
            }
            for (uint32_t i = 0; i < n; i++) m[i] |= term[i];
            if (cx->term != FS_SUM) {
                for (uint32_t i = 0; i < n; i++) cnt -= m[i];
                ext = fuse_extreme(sb, m, n, cx->term, ext);
                continue;
            }
            for (uint32_t i = 0; i < n; i++) {
                int64_t v;
                memcpy(&v, sb + (size_t)i * 8, 8);
                cnt -= m[i];
                sum = (int64_t)((uint64_t)sum + ((uint64_t)v & (uint64_t)m[i]));
            }
        }
    }
    if (cx->term != FS_SUM) {         /* the extreme, combined in key space */
        int64_t p = cx->part[w].sum;
        cx->part[w].sum = (fuse_ismin(cx->term) ? ext < p : ext > p) ? ext : p;
        cx->part[w].count = (int64_t)((uint64_t)cx->part[w].count + (uint64_t)cnt);
        return;
    }
    /* Integer accumulation, so a per-worker partial is sound and the grouping
     * cannot change the answer -- the same argument SCAN makes, and the one
     * the float scan could NOT make. */
    cx->part[w].count = (int64_t)((uint64_t)cx->part[w].count + (uint64_t)cnt);
    cx->part[w].sum   = (int64_t)((uint64_t)cx->part[w].sum   + (uint64_t)sum);
}

double trine_fuse_probe_once(void *chunks, uint32_t rows)
{
    FuseCtx cx;
    memset(&cx, 0, sizeof cx);
    cx.chunk = (uint8_t **)chunks;
    cx.ncols = 2; cx.nchunk = 1; cx.rows = rows; cx.nfilter = 2; cx.sumcol = 0;
    cx.term = FS_SUM;
    cx.st[0].op = FS_AND_GT; cx.st[0].col = 0; cx.st[0].imm = (int64_t)1u << 30;
    cx.st[1].op = FS_OR_LT;  cx.st[1].col = 1; cx.st[1].imm = (int64_t)1u << 30;
    double t0 = trine_now_ns();
    k_fuse_i64(&cx, 0, 1, 0);
    return trine_now_ns() - t0;
}

/* ---- FSCAN: a filtered scan over several columns ----
 * Every predicate is evaluated for every row -- no short-circuit. Masks are cheaper and their cost does not
 * depend on the data. */

/* 0 or -1 for one value against one predicate. */
/* Only the AVX2 tail loop still evaluates one row at a time; the scalar path
 * below went column-at-a-time to get itself vectorised, and this per-element
 * switch is exactly what it had to stop doing. */
#ifdef TRINE_SIMD_X64
static int64_t pred_mask(int64_t v, int64_t t, uint32_t op)
{
    int hit;
    switch (op) {
    case TP_GT: hit = v >  t; break;
    case TP_LT: hit = v <  t; break;
    case TP_GE: hit = v >= t; break;
    case TP_LE: hit = v <= t; break;
    case TP_EQ: hit = v == t; break;
    default:    hit = v != t; break;      /* TP_NE; the loader proved range */
    }
    return -(int64_t)hit;
}
#endif

/* ---- the scalar FSCAN path, shaped so a compiler can vectorise it ----
 * The first version ran one row at a time with pred_mask() inside the loop, so every element paid a `switch
 * (op)` on a value that is LOOP-INVARIANT, plus an `if (col == 0)`. */
#define FSCAN_TILE 256

#define FSCAN_PRED_LOOP(CMP)                                            \
    for (uint32_t i = 0; i < n; i++) {                                  \
        int64_t v;                                                      \
        memcpy(&v, base + (size_t)i * 8, 8);                            \
        m[i] &= -(int64_t)(v CMP t);                                    \
    }

static void fscan_col_mask(int64_t *m, const uint8_t *base, uint32_t n,
                           int64_t t, uint32_t op)
{
    switch (op) {
    case TP_GT: FSCAN_PRED_LOOP(>)  break;
    case TP_LT: FSCAN_PRED_LOOP(<)  break;
    case TP_GE: FSCAN_PRED_LOOP(>=) break;
    case TP_LE: FSCAN_PRED_LOOP(<=) break;
    case TP_EQ: FSCAN_PRED_LOOP(==) break;
    default:    FSCAN_PRED_LOOP(!=) break;  /* TP_NE; the loader proved range */
    }
}

static void fscan_rows_scalar(FScanCtx *cx, uint32_t c, int64_t *cnt, int64_t *sum)
{
    uint32_t rows = cx->rows, nc = cx->ncols, nch = cx->nchunk;
    int64_t k = 0, s = 0;
    int64_t m[FSCAN_TILE];
    for (uint32_t t0 = 0; t0 < rows; t0 += FSCAN_TILE) {
        uint32_t n = rows - t0 < FSCAN_TILE ? rows - t0 : FSCAN_TILE;
        for (uint32_t i = 0; i < n; i++) m[i] = -1;
        for (uint32_t col = 0; col < nc; col++)
            fscan_col_mask(m, cx->chunk[(size_t)col * nch + c] + (size_t)t0 * 8,
                           n, cx->thr[col], cx->op[col]);
        const uint8_t *a0b = cx->chunk[c] + (size_t)t0 * 8;   /* col 0 */
        for (uint32_t i = 0; i < n; i++) {
            int64_t v;
            memcpy(&v, a0b + (size_t)i * 8, 8);
            k -= m[i];
            s = (int64_t)((uint64_t)s + ((uint64_t)v & (uint64_t)m[i]));
        }
    }
    *cnt = k; *sum = s;
}

#ifdef TRINE_SIMD_X64
/* AVX2 has only `cmpgt` and `cmpeq` for i64, so every operator is built from
 * those two and a NOT -- which is exact, not an approximation: GE is !(t > v),
 * LE is !(v > t), NE is !(v == t). */
__attribute__((target("avx2")))
static __m256i pred_vec(__m256i v, __m256i t, uint32_t op)
{
    __m256i ones = _mm256_set1_epi64x(-1);
    switch (op) {
    case TP_GT: return _mm256_cmpgt_epi64(v, t);
    case TP_LT: return _mm256_cmpgt_epi64(t, v);
    case TP_GE: return _mm256_xor_si256(_mm256_cmpgt_epi64(t, v), ones);
    case TP_LE: return _mm256_xor_si256(_mm256_cmpgt_epi64(v, t), ones);
    case TP_EQ: return _mm256_cmpeq_epi64(v, t);
    default:    return _mm256_xor_si256(_mm256_cmpeq_epi64(v, t), ones);
    }
}

__attribute__((target("avx2")))
static void fscan_rows_avx2(FScanCtx *cx, uint32_t c, int64_t *cnt, int64_t *sum)
{
    uint32_t rows = cx->rows, nc = cx->ncols, nch = cx->nchunk;
    __m256i vc = _mm256_setzero_si256(), vs = _mm256_setzero_si256();
    uint32_t i = 0;
    for (; i + 4 <= rows; i += 4) {
        __m256i m = _mm256_set1_epi64x(-1), a0 = _mm256_setzero_si256();
        for (uint32_t col = 0; col < nc; col++) {
            const uint8_t *p = cx->chunk[(size_t)col * nch + c] + (size_t)i * 8;
            __m256i v = _mm256_loadu_si256((const __m256i *)p);
            if (col == 0) a0 = v;
            m = _mm256_and_si256(m, pred_vec(v, _mm256_set1_epi64x(cx->thr[col]),
                                             cx->op[col]));
        }
        vc = _mm256_sub_epi64(vc, m);
        vs = _mm256_add_epi64(vs, _mm256_and_si256(a0, m));
    }
    int64_t lc[4], ls[4];
    _mm256_storeu_si256((__m256i *)lc, vc);
    _mm256_storeu_si256((__m256i *)ls, vs);
    int64_t k = lc[0] + lc[1] + lc[2] + lc[3];
    int64_t s = (int64_t)((uint64_t)ls[0] + (uint64_t)ls[1]
                        + (uint64_t)ls[2] + (uint64_t)ls[3]);
    for (; i < rows; i++) {                        /* tail */
        int64_t m = -1, a0 = 0;
        for (uint32_t col = 0; col < nc; col++) {
            int64_t v;
            memcpy(&v, cx->chunk[(size_t)col * nch + c] + (size_t)i * 8, 8);
            if (col == 0) a0 = v;
            m &= pred_mask(v, cx->thr[col], cx->op[col]);
        }
        k -= m;
        s = (int64_t)((uint64_t)s + ((uint64_t)a0 & (uint64_t)m));
    }
    *cnt = k; *sum = s;
}
#endif

void k_fscan_i64(void *vctx, uint32_t lo, uint32_t hi, uint32_t w)
{
    FScanCtx *cx = vctx;
    if (w >= FSCAN_MAXW) w = FSCAN_MAXW - 1;
    int64_t cnt = 0, sum = 0;
    for (uint32_t c = lo; c < hi; c++) {
        int64_t kc, ks;
#ifdef TRINE_SIMD_X64
        if (g_have_avx2 > 0) fscan_rows_avx2(cx, c, &kc, &ks);
        else
#endif
        fscan_rows_scalar(cx, c, &kc, &ks);
        cnt = (int64_t)((uint64_t)cnt + (uint64_t)kc);
        sum = (int64_t)((uint64_t)sum + (uint64_t)ks);
    }
    cx->part[w].count += cnt;
    cx->part[w].sum   += sum;
}

/* ---- GROUP: a grouped aggregate ----
 * Each worker gets its OWN accumulator array, padded to a cache line, and they are combined in group order
 * afterwards.
 *
 * The result therefore does not depend on how many workers ran -- integer
 * addition is associative and the combination order is by group index, not by
 * completion order. Same argument as SCAN's two partials, with an array. */

void k_group_i64(void *vctx, uint32_t lo, uint32_t hi, uint32_t w)
{
    GroupCtx *cx = vctx;
    if (w >= cx->nworkers) w = cx->nworkers - 1;
    int64_t *acc = cx->acc + (size_t)w * cx->stride;
    uint32_t rows = cx->rows, nch = cx->nchunk, ng = cx->ngroups;
    for (uint32_t c = lo; c < hi; c++) {
        const uint8_t *kp = cx->chunk[c];
        const uint8_t *vp = cx->chunk[nch + c];
        for (uint32_t i = 0; i < rows; i++) {
            int64_t kk, vv;
            memcpy(&kk, kp + (size_t)i * 8, 8);
            memcpy(&vv, vp + (size_t)i * 8, 8);
            /* A key outside the domain is recorded and the row skipped, so the
             * kernel cannot write out of bounds and cannot abort a worker
             * mid-partition. The verb turns it into a trap afterwards -- a
             * kernel that returned early would leave a partial result whose
             * content depended on which worker noticed first. */
            if ((uint64_t)kk >= (uint64_t)ng) { cx->bad_key = 1; continue; }
            acc[(size_t)kk * 2]     += 1;
            acc[(size_t)kk * 2 + 1] =
                (int64_t)((uint64_t)acc[(size_t)kk * 2 + 1] + (uint64_t)vv);
        }
    }
}

/* The shape is the same and the memory pattern is NOT: SCAN streams one column, FSCAN streams ncols of them
 * concurrently and ANDs the masks, and GROUP streams two and does a read-modify-write per row.
 *
 * These probe the real kernels. */
double trine_fscan_probe_once(void *chunks, uint32_t rows)
{
    if (g_have_avx2 < 0) simd_probe();
    FScanCtx cx;
    memset(&cx, 0, sizeof cx);
    cx.chunk = (uint8_t **)chunks;
    cx.ncols = 2; cx.nchunk = 1; cx.rows = rows;
    cx.thr[0] = (int64_t)1u << 30; cx.op[0] = TP_GT;
    cx.thr[1] = (int64_t)1u << 30; cx.op[1] = TP_LT;
    double t0 = trine_now_ns();
    k_fscan_i64(&cx, 0, 1, 0);
    return trine_now_ns() - t0;
}

double trine_group_probe_once(void *chunks, int64_t *acc, uint32_t rows,
                              uint32_t ngroups)
{
    if (g_have_avx2 < 0) simd_probe();
    GroupCtx cx;
    memset(&cx, 0, sizeof cx);
    cx.acc = acc; cx.stride = ngroups * 2u;
    cx.chunk = (uint8_t **)chunks;
    cx.ngroups = ngroups; cx.nchunk = 1; cx.rows = rows; cx.nworkers = 1;
    double t0 = trine_now_ns();
    k_group_i64(&cx, 0, 1, 0);
    return trine_now_ns() - t0;
}
