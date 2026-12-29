/* Verbs: the ELEMENTWISE, MAC, SCAN and GATHER kernels, and their probes. */
#include "verb_int.h"

/* ---- kernels ----------------------------------------------------------- */

void k_elementwise_i64(void *vctx, uint32_t lo, uint32_t hi, uint32_t w)
{
    (void)w;
    ElemCtx *cx = vctx;
    uint8_t *dst = cx->dst; const uint8_t *src = cx->src; int64_t p0 = cx->p0;
    for (uint32_t i = lo; i < hi; i++) {
        int64_t d, s;
        memcpy(&d, dst + (size_t)i * 8, 8);
        memcpy(&s, src + (size_t)i * 8, 8);
        d = (int64_t)((uint64_t)d + (uint64_t)((uint64_t)s * (uint64_t)p0));
        memcpy(dst + (size_t)i * 8, &d, 8);
    }
}

/* MAC / I32:  C[i32] += A[i8] * B[i8]   — the kernel an int8 network runs.
 * Products fit i16 and accumulation is exact in i32,
 * so there is no rounding and no order dependence. */

/* C[i][j] += av * B[k][j] for one (i,k): a scalar times an int8 row, into an
 * int32 row. Scalar form. */
static void mac_row_scalar(uint8_t *crow, const uint8_t *brow,
                           int32_t av, uint32_t N)
{
    for (uint32_t j = 0; j < N; j++) {
        int32_t bv = (int8_t)brow[j], cv;
        memcpy(&cv, crow + (size_t)j * 4, 4);
        cv = (int32_t)((uint32_t)cv + (uint32_t)(av * bv));
        memcpy(crow + (size_t)j * 4, &cv, 4);
    }
}

#ifdef TRINE_SIMD_X64
/* Eight int32 lanes per step. The int8 row is sign-extended with
 * `_mm256_cvtepi8_epi32` rather than unpacked by hand, so the sign of a
 * negative weight cannot be lost -- an int8 network's weights are signed and
 * getting that wrong would be silently plausible.
 *
 * Bit-identical to the scalar form: every lane does the same i32 add, and
 * integer addition does not care about order. Same property that makes the
 * parallel partition deterministic. */
__attribute__((target("avx2")))
static void mac_row_avx2(uint8_t *crow, const uint8_t *brow,
                         int32_t av, uint32_t N)
{
    __m256i va = _mm256_set1_epi32(av);
    uint32_t j = 0;
    for (; j + 8 <= N; j += 8) {
        __m128i b8 = _mm_loadl_epi64((const __m128i *)(brow + j));
        __m256i bv = _mm256_cvtepi8_epi32(b8);
        __m256i cv = _mm256_loadu_si256((const __m256i *)(crow + (size_t)j * 4));
        cv = _mm256_add_epi32(cv, _mm256_mullo_epi32(va, bv));
        _mm256_storeu_si256((__m256i *)(crow + (size_t)j * 4), cv);
    }
    if (j < N) mac_row_scalar(crow + (size_t)j * 4, brow + j, av, N - j);
}
#endif

static void mac_row(uint8_t *crow, const uint8_t *brow, int32_t av, uint32_t N)
{
#ifdef TRINE_SIMD_X64
    if (g_have_avx2 > 0) { mac_row_avx2(crow, brow, av, N); return; }
#endif
    mac_row_scalar(crow, brow, av, N);
}

void k_mac_i32(void *vctx, uint32_t lo, uint32_t hi, uint32_t w)
{
    (void)w;
    MacCtx *cx = vctx;
    uint8_t *c = cx->c; const uint8_t *a = cx->a, *b = cx->b;
    uint32_t K = cx->K, N = cx->N;
    for (uint32_t i = lo; i < hi; i++)
        for (uint32_t k = 0; k < K; k++) {
            int32_t av = (int8_t)a[(size_t)i * K + k];
            /* Sparsity is free here and worth keeping: a zero weight skips a
             * whole row of work in either kernel. */
            if (av == 0) continue;
            mac_row(c + ((size_t)i * N) * 4, b + (size_t)k * N, av, N);
        }
}

/* SCAN / I64 — the shape a column store actually runs: */

/* Count and sum of rows > thresh, scalar -- and BRANCHLESS BY CONSTRUCTION,
 * not by hoping the compiler if-converts. */
static void scan_rows_scalar(const uint8_t *p, uint32_t rows, int64_t thresh,
                             int64_t *cnt, int64_t *sum)
{
    int64_t c = 0, s = 0;
    for (uint32_t i = 0; i < rows; i++) {
        int64_t v;
        memcpy(&v, p + (size_t)i * 8, 8);
        int64_t m = -(int64_t)(v > thresh);          /* 0 or -1, no branch */
        c -= m;
        s = (int64_t)((uint64_t)s + ((uint64_t)v & (uint64_t)m));
    }
    *cnt = c; *sum = s;
}

#ifdef TRINE_SIMD_X64
/* Four int64 lanes per step. `_mm256_cmpgt_epi64` yields -1 in a matching
 * lane, so SUBTRACTING the mask counts and ANDing it selects the addends --
 * branchless, which is exactly what the scalar loop's conditional cost. */
__attribute__((target("avx2")))
static void scan_rows_avx2(const uint8_t *p, uint32_t rows, int64_t thresh,
                           int64_t *cnt, int64_t *sum)
{
    __m256i vt = _mm256_set1_epi64x(thresh);
    __m256i vc = _mm256_setzero_si256(), vs = _mm256_setzero_si256();
    uint32_t i = 0;
    for (; i + 4 <= rows; i += 4) {
        __m256i v = _mm256_loadu_si256((const __m256i *)(p + (size_t)i * 8));
        __m256i m = _mm256_cmpgt_epi64(v, vt);
        vc = _mm256_sub_epi64(vc, m);                    /* -(-1) per hit */
        vs = _mm256_add_epi64(vs, _mm256_and_si256(v, m));
    }
    int64_t lc[4], ls[4];
    _mm256_storeu_si256((__m256i *)lc, vc);
    _mm256_storeu_si256((__m256i *)ls, vs);
    int64_t c = lc[0] + lc[1] + lc[2] + lc[3];
    int64_t s = (int64_t)((uint64_t)ls[0] + (uint64_t)ls[1]
                        + (uint64_t)ls[2] + (uint64_t)ls[3]);
    for (; i < rows; i++) {                              /* tail */
        int64_t v;
        memcpy(&v, p + (size_t)i * 8, 8);
        if (v > thresh) { c++; s = (int64_t)((uint64_t)s + (uint64_t)v); }
    }
    *cnt = c; *sum = s;
}
#endif

static void scan_rows(const uint8_t *p, uint32_t rows, int64_t thresh,
                      int64_t *cnt, int64_t *sum)
{
#ifdef TRINE_SIMD_X64
    if (g_have_avx2 > 0) { scan_rows_avx2(p, rows, thresh, cnt, sum); return; }
#endif
    scan_rows_scalar(p, rows, thresh, cnt, sum);
}

/* ---- packed columns: the same scan over narrower elements ----
 * The width switch is hoisted OUT of the row loop, one specialised branchless loop per width. Learned once,
 * applied here. */
#define SCAN_NARROW(TYPE)                                               \
    for (uint32_t i = 0; i < rows; i++) {                               \
        TYPE raw;                                                       \
        memcpy(&raw, p + (size_t)i * sizeof(TYPE), sizeof(TYPE));       \
        int64_t v = (int64_t)raw;              /* sign-extends */       \
        int64_t m = -(int64_t)(v > thresh);                             \
        c -= m;                                                         \
        s = (int64_t)((uint64_t)s + ((uint64_t)v & (uint64_t)m));       \
    }

static void scan_rows_packed(const uint8_t *p, uint32_t rows, int64_t thresh,
                             uint32_t ebytes, int64_t *cnt, int64_t *sum)
{
    int64_t c = 0, s = 0;
    switch (ebytes) {
    case 1: SCAN_NARROW(int8_t)  break;
    case 2: SCAN_NARROW(int16_t) break;
    case 4: SCAN_NARROW(int32_t) break;
    default:
        scan_rows(p, rows, thresh, cnt, sum);
        return;
    }
    *cnt = c; *sum = s;
}

#ifdef TRINE_FLOAT
/* ---- float SCAN: the reduction-order discipline ----
 * THE PROBLEM. The integer kernel below keeps a partial PER WORKER and
 * combines them by worker index. That is correct for integers because
 * addition is associative: any grouping gives the same answer, which is
 * exactly why parallel dispatch is bit-identical to serial. Float addition is
 * NOT associative, so the same structure would make the result depend on HOW
 * MANY WORKERS RAN, and the determinism gates would be right to fail it. */

/* ---- the lane discipline: SPEC §5.1 ----
 * Rule 1 above fixed the partial per CHUNK so the WORKER COUNT cannot reach the
 * answer. Rule 2 is the same move one level down, because a VECTOR LANE belongs
 * to the machine exactly the way a worker belongs to the schedule: row i
 * accumulates into lane (i mod TRINE_FFLANES), and the lanes combine in
 * ascending order. */
#define TRINE_FFLANES 8u

/* Not compiled into the forced-WRONG half: that build reduces per worker inside
 * k_scan_f64 and returns before reaching any of this, so every function here
 * would be unused and -Werror would reject the A/B binary the determinism gate
 * needs in order to be shown failing. */
#ifndef TRINE_FLOAT_UNSAFE_REDUCE

/* The combine, in one place so the scalar and AVX2 paths cannot drift: ascending
 * lane order, which is what §5.1 specifies. */
static double fflane_combine(const double *a)
{
    double s = 0.0;
    for (uint32_t j = 0; j < TRINE_FFLANES; j++) s += a[j];
    return s;
}

/* Scalar realisation of the eight lanes. Also the tail handler for the vector
 * path, which is why it takes a starting row: at the tail `i` is already a
 * multiple of 8, so (i & 7) resumes the same mapping rather than restarting it.
 *
 * Masked, not branched -- see §5.1. */
static void ffscan_scalar(const uint8_t *p, uint32_t from, uint32_t rows,
                          double thresh, double *a, int64_t *n)
{
    for (uint32_t i = from; i < rows; i++) {
        double v;
        memcpy(&v, p + (size_t)i * 8, 8);
        int pass = v > thresh;              /* false for NaN: excluded, not poison */
        *n += pass;
        a[i & (TRINE_FFLANES - 1u)] += pass ? v : 0.0;
    }
}

#ifdef TRINE_SIMD_X64
/* Eight logical lanes as two 4-wide registers: rows i..i+3 land in lanes 0-3 and
 * rows i+4..i+7 in lanes 4-7, so one iteration consumes exactly one 8-row block
 * and row i lands in lane i%8 -- identical grouping to the scalar path BY
 * CONSTRUCTION, not by testing.
 *
 * _CMP_GT_OQ is ORDERED, so NaN compares false and matches `v > thresh` in C. A
 * failing lane contributes +0.0 through the AND, which §5.1 proves is a no-op
 * for an accumulator that starts at +0.0. */
__attribute__((target("avx2")))
static void ffscan_avx2(const uint8_t *p, uint32_t rows, double thresh,
                        double *a, int64_t *n)
{
    __m256d a0 = _mm256_loadu_pd(a), a1 = _mm256_loadu_pd(a + 4);
    __m256d vt = _mm256_set1_pd(thresh);
    int64_t cnt = 0;
    uint32_t i = 0;
    for (; i + TRINE_FFLANES <= rows; i += TRINE_FFLANES) {
        __m256d v0 = _mm256_loadu_pd((const double *)(p + (size_t)i * 8));
        __m256d v1 = _mm256_loadu_pd((const double *)(p + (size_t)(i + 4) * 8));
        __m256d m0 = _mm256_cmp_pd(v0, vt, _CMP_GT_OQ);
        __m256d m1 = _mm256_cmp_pd(v1, vt, _CMP_GT_OQ);
        a0 = _mm256_add_pd(a0, _mm256_and_pd(v0, m0));
        a1 = _mm256_add_pd(a1, _mm256_and_pd(v1, m1));
        cnt += __builtin_popcount((unsigned)_mm256_movemask_pd(m0))
             + __builtin_popcount((unsigned)_mm256_movemask_pd(m1));
    }
    _mm256_storeu_pd(a,     a0);
    _mm256_storeu_pd(a + 4, a1);
    *n += cnt;
    ffscan_scalar(p, i, rows, thresh, a, n);   /* i is a multiple of 8 here */
}
#endif

static void ffscan_chunk(const uint8_t *p, uint32_t rows, double thresh,
                         double *out_sum, int64_t *out_cnt)
{
    double a[TRINE_FFLANES];
    for (uint32_t j = 0; j < TRINE_FFLANES; j++) a[j] = 0.0;
    int64_t n = 0;
#ifdef TRINE_SIMD_X64
    if (g_have_avx2 > 0) ffscan_avx2(p, rows, thresh, a, &n);
    else                 ffscan_scalar(p, 0, rows, thresh, a, &n);
#else
    ffscan_scalar(p, 0, rows, thresh, a, &n);
#endif
    *out_sum = fflane_combine(a);
    *out_cnt = n;
}

#endif  /* !TRINE_FLOAT_UNSAFE_REDUCE */

void k_scan_f64(void *vctx, uint32_t lo, uint32_t hi, uint32_t w)
{
#ifdef TRINE_FLOAT_UNSAFE_REDUCE
    /* The forced-WRONG half of the A/B, kept buildable from one source the way
     * TRINE_NO_ZEROING and TRINE_NO_SIMD are. It does what the integer kernel
     * does -- accumulate into a per-WORKER slot -- which is correct there and
     * wrong here. The suite MUST FAIL on this build; a gate nobody has watched
     * fail is a gate that has not been shown to work. */
    ScanFCtx *cx = vctx;
    double ws = 0.0; int64_t wn = 0;
    for (uint32_t c = lo; c < hi; c++) {
        const uint8_t *p = cx->chunk[c];
        for (uint32_t i = 0; i < cx->rows; i++) {
            double v; memcpy(&v, p + (size_t)i * 8, 8);
            if (v > cx->thresh) { wn++; ws += v; }
        }
        cx->sum[c] = 0.0; cx->cnt[c] = 0;
    }
    cx->sum[lo] = ws; cx->cnt[lo] = wn;   /* one slot per worker's RANGE */
    (void)w;
    return;
#else
    (void)w;              /* deliberately unused: the slot is the chunk's */
    ScanFCtx *cx = vctx;
    for (uint32_t c = lo; c < hi; c++)
        ffscan_chunk(cx->chunk[c], cx->rows, cx->thresh,
                     &cx->sum[c], &cx->cnt[c]);
#endif
}
#endif

void k_scan_i64(void *vctx, uint32_t lo, uint32_t hi, uint32_t w)
{
    ScanCtx *cx = vctx;
    if (w >= SCAN_MAXW) w = SCAN_MAXW - 1;
    int64_t cnt = 0, sum = 0;
    for (uint32_t c = lo; c < hi; c++) {
        int64_t kc, ks;
        scan_rows_packed(cx->chunk[c], cx->rows, cx->thresh,
                         cx->ebytes, &kc, &ks);
        cnt = (int64_t)((uint64_t)cnt + (uint64_t)kc);
        sum = (int64_t)((uint64_t)sum + (uint64_t)ks);
    }
    cx->part[w].count += cnt;
    cx->part[w].sum   += sum;
}

/* ---- GATHER: declared independence ----
 * sum of data[idx[i]]. PREFETCHING DOES NOT HELP, because the reorder window already extracts as much overlap
 * as this pattern offers. */

void k_gather_i64(void *vctx, uint32_t lo, uint32_t hi, uint32_t w)
{
    GatherCtx *cx = vctx;
    if (w >= GATHER_MAXW) w = GATHER_MAXW - 1;
    uint32_t rows = cx->rows, shift = cx->shift, mask = cx->mask;
    int64_t a0=0,a1=0,a2=0,a3=0;
    for (uint32_t c = lo; c < hi; c++) {
        const uint8_t *ip = cx->ichunk[c];
        uint32_t i = 0;
        /* Four independent accumulators and four in-flight loads. */
        for (; i + 4 <= rows; i += 4) {
            int64_t k0,k1,k2,k3;
            memcpy(&k0, ip + (size_t)(i+0)*8, 8);
            memcpy(&k1, ip + (size_t)(i+1)*8, 8);
            memcpy(&k2, ip + (size_t)(i+2)*8, 8);
            memcpy(&k3, ip + (size_t)(i+3)*8, 8);
            int64_t v0,v1,v2,v3;
            memcpy(&v0, cx->dchunk[(uint64_t)k0 >> shift] + (((uint64_t)k0 & mask) * 8), 8);
            memcpy(&v1, cx->dchunk[(uint64_t)k1 >> shift] + (((uint64_t)k1 & mask) * 8), 8);
            memcpy(&v2, cx->dchunk[(uint64_t)k2 >> shift] + (((uint64_t)k2 & mask) * 8), 8);
            memcpy(&v3, cx->dchunk[(uint64_t)k3 >> shift] + (((uint64_t)k3 & mask) * 8), 8);
            a0 = (int64_t)((uint64_t)a0 + (uint64_t)v0);
            a1 = (int64_t)((uint64_t)a1 + (uint64_t)v1);
            a2 = (int64_t)((uint64_t)a2 + (uint64_t)v2);
            a3 = (int64_t)((uint64_t)a3 + (uint64_t)v3);
        }
        for (; i < rows; i++) {
            int64_t k, v;
            memcpy(&k, ip + (size_t)i*8, 8);
            memcpy(&v, cx->dchunk[(uint64_t)k >> shift] + (((uint64_t)k & mask) * 8), 8);
            a0 = (int64_t)((uint64_t)a0 + (uint64_t)v);
        }
    }
    /* Integer addition, so the grouping cannot change the answer and a
     * per-WORKER partial is sound here -- unlike the float scan, which had to
     * keep its partial per chunk. */
    cx->part[w].sum = (int64_t)((uint64_t)cx->part[w].sum
                              + (uint64_t)a0 + (uint64_t)a1
                              + (uint64_t)a2 + (uint64_t)a3);
}

double trine_gather_probe_once(void *ich, void *dch, uint32_t rows,
                               uint32_t shift, uint32_t mask)
{
    GatherCtx cx;
    memset(&cx, 0, sizeof cx);
    cx.ichunk = (uint8_t **)ich; cx.dchunk = (uint8_t **)dch;
    cx.rows = rows; cx.shift = shift; cx.mask = mask;
    double t0 = trine_now_ns();
    k_gather_i64(&cx, 0, 1, 0);
    return trine_now_ns() - t0;
}

/* The fix is not a new constant: it is to probe through `scan_rows`, so whichever variant the machine selected
 * -- AVX2 or scalar -- is the one that sets the threshold. */
/* ONE timed pass, not a min-of-N loop. */
double trine_scan_probe_once(const void *buf, uint32_t rows)
{
    if (g_have_avx2 < 0) simd_probe();
    int64_t c, s;
    double t0 = trine_now_ns();
    scan_rows((const uint8_t *)buf, rows, (int64_t)1u << 30, &c, &s);
    return trine_now_ns() - t0;
}
