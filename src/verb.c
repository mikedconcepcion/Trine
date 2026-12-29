/* Verbs — the descriptor, its validation, and the first kernels. */
#include "verb_int.h"

/* descriptor layout — 64 bytes, one cache line */
#define D_KIND  0u    /* u16 */
#define D_ACC   2u    /* u16 */
#define D_QTY   4u    /* u32 */
#define D_REF0  8u    /* i64 — destination                                  */
#define D_REF1  16u   /* i64 */
#define D_REF2  24u   /* i64 */
#define D_P0    32u   /* i64 */
#define D_P1    40u   /* i64 */
#define D_P2    48u   /* i64 */
#define D_RSVD  56u   /* u64 — proved zero, so the spare space stays spare  */

static uint16_t rd_u16(const uint8_t *p, uint32_t o)
{ uint16_t v; memcpy(&v, p + o, sizeof v); return v; }
static uint32_t rd_u32(const uint8_t *p, uint32_t o)
{ uint32_t v; memcpy(&v, p + o, sizeof v); return v; }
static int64_t  rd_i64(const uint8_t *p, uint32_t o)
{ int64_t v; memcpy(&v, p + o, sizeof v); return v; }
static uint64_t rd_u64(const uint8_t *p, uint32_t o)
{ uint64_t v; memcpy(&v, p + o, sizeof v); return v; }

/* Validate an operand reference and require at least `need` bytes of span.
 * Operands go through the SAME check as any other access — the deref is not
 * bypassed just because a kernel is about to run a loop over it. */
static int operand(const TrineMem *m, int64_t ref, uint64_t need, uint8_t **p)
{
    if (need == 0 || need > TRINE_MAX_OBJ) return TRAP_VERB;
    return trine_deref(m, ref, 0, (uint32_t)need, p);
}
/* the operand a verb writes (its destination, REF0): lent bytes trap `readonly`. */
static int operand_w(const TrineMem *m, int64_t ref, uint64_t need, uint8_t **p)
{
    if (need == 0 || need > TRINE_MAX_OBJ) return TRAP_VERB;
    return trine_deref_w(m, ref, 0, (uint32_t)need, p);
}

/* ---- operand disjointness: a CONCURRENCY property, not a memory one ----
 * MAC splits by ROWS OF C, so each worker writes its own rows but READS ALL OF B — and nothing stopped a guest
 * passing the same reference as both. A plain program, no unsafe instruction, produced SIX DIFFERENT ANSWERS
 * from six identical runs at the same worker count. */
static int overlaps(int64_t x, uint64_t nx, int64_t y, uint64_t ny)
{
#ifndef TRINE_VERB_CTL_OFFALIAS
    uint64_t ox = TR_OFF(x), oy = TR_OFF(y);
    return ox < oy + ny && oy < ox + nx;
#else
    (void)nx; (void)ny;
    return TR_OFF(x) == TR_OFF(y);
#endif
}

/* ---- SIMD in the verb path ----
 * THE POINT OF VERBS, cashed in. A verb declares intent -- "count and sum the
 * rows above a threshold" -- and never says how. So the kernel can be replaced
 * with a vectorised one and EVERY PROGRAM THAT USES THE VERB GETS IT, without
 * changing a line of guest code, without recompiling an image, and without the
 * guest knowing SIMD exists. */

int g_have_avx2 = -1;          /* -1 = not yet probed */
static int g_have_fma = 0;     /* AVX2 and FMA both, set with g_have_avx2 */

void simd_probe(void)
{
#ifdef TRINE_SIMD_X64
    __builtin_cpu_init();
    g_have_avx2 = __builtin_cpu_supports("avx2") ? 1 : 0;
    g_have_fma = g_have_avx2 && __builtin_cpu_supports("fma");
#else
    g_have_avx2 = 0;
#endif
}

/* Whether the SIMD kernels will actually RUN here — the build has them and the
 * CPU supports them. Reported by `trine caps` so a harness can ask rather than
 * infer; tests/floatwidth.sh needs it to know that the two engines it is
 * diffing are genuinely different kernels and not the same one twice. */
int trine_simd_available(void)
{
    if (g_have_avx2 < 0) simd_probe();
    return g_have_avx2 > 0;
}

/* the JIT emits vdot's f32x16 forms as fused multiply-adds only where they run; elsewhere the
 * interpreter's exact emulation does (the same bits). False under TRINE_NO_SIMD, as trine_simd_available is. */
int trine_fma_available(void)
{
    if (g_have_avx2 < 0) simd_probe();
    return g_have_fma;
}

/* ---- dispatch ---------------------------------------------------------- */

int trine_vop(TrineMem *m, TrinePool *pool, int64_t desc_ref)
{
    if (g_have_avx2 < 0) simd_probe();
    uint8_t *d;
    int t = trine_deref(m, desc_ref, 0, TRINE_DESC_BYTES, &d);
    if (t) return t;

    if (rd_u64(d, D_RSVD) != 0) return TRAP_VERB;

    uint16_t kind = rd_u16(d, D_KIND);
    uint16_t acc  = rd_u16(d, D_ACC);
    uint32_t qty  = rd_u32(d, D_QTY);

    switch (kind) {
    case TV_ELEMENTWISE: {
        if (acc != TA_I64) return TRAP_VERB;
        if (qty == 0) return TRAP_VERB;
        uint64_t need = (uint64_t)qty * 8u;
        uint8_t *dst, *src;
        /* in place (the same offset) each worker reads and writes index i only; shifted, they race */
        if (TR_OFF(rd_i64(d, D_REF0)) != TR_OFF(rd_i64(d, D_REF1))
            && overlaps(rd_i64(d, D_REF0), need, rd_i64(d, D_REF1), need)) return TRAP_VERB_ALIAS;
        if ((t = operand_w(m, rd_i64(d, D_REF0), need, &dst))) return t;
        if ((t = operand(m, rd_i64(d, D_REF1), need, &src))) return t;
        ElemCtx cx = { dst, src, rd_i64(d, D_P0) };
        /* Dispatch chooses; the descriptor never says how. */
        trine_dispatch(pool, TV_ELEMENTWISE, qty, k_elementwise_i64, &cx, qty);
        return 0;
    }
    case TV_MAC: {
        if (acc != TA_I32) return TRAP_VERB;
        int64_t M = rd_i64(d, D_P0), K = rd_i64(d, D_P1), N = rd_i64(d, D_P2);
        if (M < 1 || K < 1 || N < 1
            || M > 65535 || K > 65535 || N > 65535) return TRAP_VERB;
        /* The declared quantity must equal the shape's MAC count. Dispatch
         * chooses strategy from `quantity`, so a descriptor whose
         * quantity disagrees with its shape would make that choice on a lie. */
        if ((uint64_t)M * (uint64_t)K * (uint64_t)N != (uint64_t)qty)
            return TRAP_VERB;
        /* Disjointness BEFORE the operand derefs, so a descriptor that is
         * both malformed and aliased reports the malformation first — the
         * same reason ldx's dynamic bound runs before trine_deref. */
        uint64_t cn = (uint64_t)M * (uint64_t)N * 4u;
        if (overlaps(rd_i64(d, D_REF0), cn, rd_i64(d, D_REF1), (uint64_t)M * (uint64_t)K) ||
            overlaps(rd_i64(d, D_REF0), cn, rd_i64(d, D_REF2), (uint64_t)K * (uint64_t)N))
            return TRAP_VERB_ALIAS;
        uint8_t *c, *a, *b;
        if ((t = operand_w(m, rd_i64(d, D_REF0), (uint64_t)M * (uint64_t)N * 4u, &c))) return t;
        if ((t = operand(m, rd_i64(d, D_REF1), (uint64_t)M * (uint64_t)K, &a))) return t;
        if ((t = operand(m, rd_i64(d, D_REF2), (uint64_t)K * (uint64_t)N, &b))) return t;
        MacCtx cx = { c, a, b, (uint32_t)K, (uint32_t)N };
        /* items = rows of C; quantity = MACs, which is what the threshold is
         * expressed in. Splitting rows keeps every worker's writes disjoint. */
        trine_dispatch(pool, TV_MAC, qty, k_mac_i32, &cx, (uint32_t)M);
        return 0;
    }
    case TV_SCAN: {
#ifdef TRINE_FLOAT
        if (acc == TA_F64) {
            int64_t fnchunk = rd_i64(d, D_P1), frows = rd_i64(d, D_P2);
            if (fnchunk < 1 || fnchunk > (int64_t)TRINE_MAX_CHUNKS
                || frows < 1 || frows > (int64_t)(TRINE_MAX_OBJ / 8u))
                return TRAP_VERB;
            if ((uint64_t)fnchunk * (uint64_t)frows != (uint64_t)qty)
                return TRAP_VERB;
            uint8_t *fdst, *fvec;
            if ((t = operand_w(m, rd_i64(d, D_REF0), 16u, &fdst))) return t;
            if ((t = operand(m, rd_i64(d, D_REF1),
                             (uint64_t)fnchunk * 8u, &fvec))) return t;
            ScanFCtx fx;
            fx.rows = (uint32_t)frows;
            memcpy(&fx.thresh, &(int64_t){rd_i64(d, D_P0)}, 8);
            fx.chunk = malloc((size_t)fnchunk * sizeof *fx.chunk);
            fx.sum   = malloc((size_t)fnchunk * sizeof *fx.sum);
            fx.cnt   = malloc((size_t)fnchunk * sizeof *fx.cnt);
            if (!fx.chunk || !fx.sum || !fx.cnt) {
                free(fx.chunk); free(fx.sum); free(fx.cnt); return TRAP_VERB;
            }
            for (int64_t i = 0; i < fnchunk; i++) {
                int64_t cref;
                memcpy(&cref, fvec + (size_t)i * 8, 8);
                if ((t = operand(m, cref, (uint64_t)frows * 8u, &fx.chunk[i]))) {
                    free(fx.chunk); free(fx.sum); free(fx.cnt); return t;
                }
            }
            trine_dispatch(pool, TV_SCAN, qty, k_scan_f64, &fx,
                           (uint32_t)fnchunk);
            /* Combined in CHUNK order, which no worker count can perturb.
             * This loop is the determinism guarantee; the kernel above only
             * had to keep its partials somewhere the schedule does not name. */
            double fsum = 0.0; int64_t fcnt = 0;
            for (int64_t i = 0; i < fnchunk; i++) {
                fcnt += fx.cnt[i];
                fsum += fx.sum[i];
            }
            free(fx.chunk); free(fx.sum); free(fx.cnt);
#ifndef TRINE_VERB_CTL_RAWNAN      /* CONTROL ONLY when defined: the sum stored as it came */
            /* a NaN sum is the canonical one, as every NaN result (SPEC 4.9); -inf and
             * +inf gave 0xFFF8... here, and the other sign on a machine whose default NaN has it. */
            if (fsum != fsum) memcpy(&fsum, &(uint64_t){0x7FF8000000000000ull}, 8);
#endif
            memcpy(fdst, &fcnt, 8);
            memcpy(fdst + 8, &fsum, 8);
            return 0;
        }
#endif
        /* `acc` names the COLUMN ELEMENT WIDTH here; accumulation always
         * widens to i64. A scan is memory-bound, so the width is the term
         * that matters, and a narrow column must answer exactly what the same
         * values as i64 would. */
        uint32_t eb = trine_elem_bytes(acc);
        if (eb == 0) return TRAP_VERB;
        int64_t nchunk = rd_i64(d, D_P1), rows = rd_i64(d, D_P2);
        if (nchunk < 1 || nchunk > (int64_t)TRINE_MAX_CHUNKS
            || rows < 1 || rows > (int64_t)(TRINE_MAX_OBJ / eb)) return TRAP_VERB;
        if ((uint64_t)nchunk * (uint64_t)rows != (uint64_t)qty) return TRAP_VERB;

        uint8_t *dst, *vec;
        if ((t = operand_w(m, rd_i64(d, D_REF0), 16u, &dst))) return t;   /* count,sum */
        if ((t = operand(m, rd_i64(d, D_REF1),
                         (uint64_t)nchunk * 8u, &vec))) return t;

        /* Every chunk reference is validated for its whole span before any of
         * them is read — nchunk checks for nchunk*rows rows. A verb is not a
         * bypass, and a vector operand does not become one. */
        ScanCtx cx;
        memset(cx.part, 0, sizeof cx.part);
        cx.rows = (uint32_t)rows;
        cx.ebytes = eb;
        cx.thresh = rd_i64(d, D_P0);
        cx.chunk = malloc((size_t)nchunk * sizeof *cx.chunk);
        if (!cx.chunk) return TRAP_VERB;
        for (int64_t i = 0; i < nchunk; i++) {
            int64_t cref;
            memcpy(&cref, vec + (size_t)i * 8, 8);
            if ((t = operand(m, cref, (uint64_t)rows * eb, &cx.chunk[i]))) {
                free(cx.chunk); return t;
            }
        }
        trine_dispatch(pool, TV_SCAN, qty, k_scan_i64, &cx, (uint32_t)nchunk);
        free(cx.chunk);

        int64_t cnt = 0, sum = 0;
        for (int i = 0; i < SCAN_MAXW; i++) {
            cnt = (int64_t)((uint64_t)cnt + (uint64_t)cx.part[i].count);
            sum = (int64_t)((uint64_t)sum + (uint64_t)cx.part[i].sum);
        }
        memcpy(dst, &cnt, 8);
        memcpy(dst + 8, &sum, 8);
        return 0;
    }
    case TV_FSCAN: {
        if (acc != TA_I64) return TRAP_VERB;
        int64_t ncols  = rd_i64(d, D_P0);
        int64_t nchunk = rd_i64(d, D_P1);
        int64_t rows   = rd_i64(d, D_P2);
        if (ncols < 1 || ncols > (int64_t)TRINE_MAX_COLS) return TRAP_VERB;
        if (nchunk < 1 || nchunk > (int64_t)TRINE_MAX_CHUNKS) return TRAP_VERB;
        if (rows < 1 || rows > (int64_t)(TRINE_MAX_OBJ / 8u)) return TRAP_VERB;
        /* Quantity is PREDICATE EVALUATIONS. Dispatch chooses strategy from it,
         * so a descriptor whose quantity disagrees with its shape would make
         * that choice on a lie -- the same check MAC carries. */
        if ((uint64_t)nchunk * (uint64_t)rows * (uint64_t)ncols != (uint64_t)qty)
            return TRAP_VERB;

        uint8_t *dst, *vec, *pred;
        if ((t = operand_w(m, rd_i64(d, D_REF0), 16u, &dst))) return t;
        if ((t = operand(m, rd_i64(d, D_REF1),
                         (uint64_t)ncols * (uint64_t)nchunk * 8u, &vec))) return t;
        if ((t = operand(m, rd_i64(d, D_REF2),
                         (uint64_t)ncols * TRINE_PRED_BYTES, &pred))) return t;

        FScanCtx cx;
        memset(cx.part, 0, sizeof cx.part);
        cx.ncols = (uint32_t)ncols; cx.nchunk = (uint32_t)nchunk;
        cx.rows  = (uint32_t)rows;
        for (int64_t i = 0; i < ncols; i++) {
            memcpy(&cx.thr[i], pred + (size_t)i * TRINE_PRED_BYTES, 8);
            uint32_t op;
            memcpy(&op, pred + (size_t)i * TRINE_PRED_BYTES + 8, 4);
            /* An unknown operator is REJECTED, not defaulted. A predicate that
             * silently became "not equal" would produce a plausible answer to
             * a question nobody asked. */
            if (op == TP_NONE || op >= TP__COUNT) return TRAP_VERB;
            cx.op[i] = op;
            uint32_t rsvd;
            memcpy(&rsvd, pred + (size_t)i * TRINE_PRED_BYTES + 12, 4);
            if (rsvd != 0) return TRAP_VERB;   /* spare space stays spare */
        }

        /* Every chunk reference is validated for its whole span before any of
         * them is read -- ncols*nchunk checks for ncols*nchunk*rows units. A
         * vector operand is not a bypass, and a second column does not make it
         * one. */
        cx.chunk = malloc((size_t)ncols * (size_t)nchunk * sizeof *cx.chunk);
        if (!cx.chunk) return TRAP_VERB;
        for (int64_t i = 0; i < ncols * nchunk; i++) {
            int64_t cref;
            memcpy(&cref, vec + (size_t)i * 8, 8);
            if ((t = operand(m, cref, (uint64_t)rows * 8u, &cx.chunk[i]))) {
                free(cx.chunk); return t;
            }
        }
        /* qty is already PREDICATE EVALUATIONS (nchunk*rows*ncols), enforced above. The real error was the per-unit
         * COST, not the quantity: see calibrate_kind. */
        trine_dispatch(pool, TV_FSCAN, qty, k_fscan_i64, &cx, (uint32_t)nchunk);
        free(cx.chunk);

        int64_t cnt = 0, sum = 0;
        for (int i = 0; i < FSCAN_MAXW; i++) {
            cnt = (int64_t)((uint64_t)cnt + (uint64_t)cx.part[i].count);
            sum = (int64_t)((uint64_t)sum + (uint64_t)cx.part[i].sum);
        }
        memcpy(dst, &cnt, 8);
        memcpy(dst + 8, &sum, 8);
        return 0;
    }
    case TV_FUSE: {
        if (acc != TA_I64) return TRAP_VERB;
        int64_t nstage = rd_i64(d, D_P0);
        int64_t nchunk = rd_i64(d, D_P1), rows = rd_i64(d, D_P2);
        /* the terminal alone (nstage 1) takes every row. */
        if (nstage < 1 || nstage > (int64_t)TRINE_MAX_STAGES) return TRAP_VERB;
        if (nchunk < 1 || nchunk > (int64_t)TRINE_MAX_CHUNKS
            || rows < 1 || rows > (int64_t)(TRINE_MAX_OBJ / 8u)) return TRAP_VERB;
        /* Quantity is PREDICATE EVALUATIONS, the unit Dispatch's cost is
         * calibrated in -- rows times the number of filters, not rows. Passing
         * a row count is what put FSCAN's threshold several times too high. */
        int64_t nfilter = nstage - 1;    /* a terminal alone counts each row once */
        if ((uint64_t)nchunk * (uint64_t)rows * (uint64_t)(nfilter ? nfilter : 1)
            != (uint64_t)qty) return TRAP_VERB;

        uint8_t *dst, *stbytes;
        if ((t = operand_w(m, rd_i64(d, D_REF0), 16u, &dst))) return t;
        if ((t = operand(m, rd_i64(d, D_REF2),
                         (uint64_t)nstage * TRINE_STAGE_BYTES, &stbytes)))
            return t;

        FuseCtx cx;
        memset(cx.part, 0, sizeof cx.part);
        cx.term = FS_SUM;
        cx.nchunk = (uint32_t)nchunk; cx.rows = (uint32_t)rows;
        cx.nfilter = (uint32_t)nfilter;

        /* Read and validate every stage BEFORE any column is touched, and
         * derive the shape from them: ncols is one past the highest column any
         * stage names. The descriptor therefore cannot disagree with its own
         * stages about how wide the table is. */
        uint32_t maxcol = 0;
        for (int64_t i = 0; i < nstage; i++) {
            const uint8_t *sp = stbytes + (size_t)i * TRINE_STAGE_BYTES;
            uint16_t op, col; uint32_t rsvd; int64_t imm;
            memcpy(&op,   sp,      2);
            memcpy(&col,  sp + 2,  2);
            memcpy(&rsvd, sp + 4,  4);
            memcpy(&imm,  sp + 8,  8);
            if (rsvd != 0) return TRAP_VERB;      /* spare space stays spare */
            if (col >= TRINE_MAX_COLS) return TRAP_VERB;
            /* An unknown stage operator is REJECTED, never defaulted: a stage
             * that silently became "not equal" would answer a question nobody
             * asked. Same rule FSCAN's predicates already follow. */
            if (op == 0 || op >= FS__COUNT) return TRAP_VERB;
            /* The last stage is the terminal and must be the only terminal; the
             * others must be filters. A chain with two terminals, or none, has
             * no defined meaning and is rejected rather than interpreted. */
            if (i == nstage - 1) {
                if (!fuse_terminal(op)) return TRAP_VERB;
#ifndef TRINE_FLOAT
                /* binary64 has no meaning in an integer-only engine, as acc =
                 * TA_F64 has none */
                if (fuse_isfloat(op)) return TRAP_VERB;
#endif
                cx.sumcol = col; cx.term = op;
            } else {
                if (fuse_terminal(op)) return TRAP_VERB;
                cx.st[i].op = op; cx.st[i].col = col; cx.st[i].imm = imm;
            }
            if (col > maxcol) maxcol = col;
        }
        cx.ncols = maxcol + 1u;
        if (cx.term != FS_SUM)
            for (int i = 0; i < FUSE_MAXW; i++) cx.part[i].sum = fuse_ident(cx.term);

        uint8_t *vec;
        if ((t = operand(m, rd_i64(d, D_REF1),
                         (uint64_t)cx.ncols * (uint64_t)nchunk * 8u, &vec)))
            return t;
        cx.chunk = malloc((size_t)cx.ncols * (size_t)nchunk * sizeof *cx.chunk);
        if (!cx.chunk) return TRAP_VERB;
        for (uint64_t i = 0; i < (uint64_t)cx.ncols * (uint64_t)nchunk; i++) {
            int64_t cref;
            memcpy(&cref, vec + (size_t)i * 8, 8);
            if ((t = operand(m, cref, (uint64_t)rows * 8u, &cx.chunk[i]))) {
                free(cx.chunk); return t;
            }
        }

        trine_dispatch(pool, TV_FUSE, qty, k_fuse_i64, &cx, (uint32_t)nchunk);
        free(cx.chunk);

        int64_t fc = 0, fs = 0;
        if (cx.term != FS_SUM) {      /* every worker's extreme, any order */
            fs = fuse_ident(cx.term);
            for (int i = 0; i < FUSE_MAXW; i++) {
                int64_t p = cx.part[i].sum;
                fc = (int64_t)((uint64_t)fc + (uint64_t)cx.part[i].count);
                if (fuse_ismin(cx.term) ? p < fs : p > fs) fs = p;
            }
            if (fuse_isfloat(cx.term)) fs = fuse_key(fs, INT64_MAX);   /* back to the bits */
        } else
        for (int i = 0; i < FUSE_MAXW; i++) {
            fc = (int64_t)((uint64_t)fc + (uint64_t)cx.part[i].count);
            fs = (int64_t)((uint64_t)fs + (uint64_t)cx.part[i].sum);
        }
        memcpy(dst, &fc, 8);
        memcpy(dst + 8, &fs, 8);
        return 0;
    }
    case TV_GATHER: {
        if (acc != TA_I64) return TRAP_VERB;
        int64_t nchunk = rd_i64(d, D_P1), rows = rd_i64(d, D_P2);
        if (nchunk < 1 || nchunk > (int64_t)TRINE_MAX_CHUNKS
            || rows < 1 || rows > (int64_t)(TRINE_MAX_OBJ / 8u)) return TRAP_VERB;
        /* rows must be a power of two so index -> (chunk,row) is a shift and a
         * mask rather than a division. Required, not rounded. */
        if ((uint64_t)rows & ((uint64_t)rows - 1u)) return TRAP_VERB;
        if ((uint64_t)nchunk * (uint64_t)rows != (uint64_t)qty) return TRAP_VERB;
        uint32_t shift = 0;
        while ((1u << shift) < (uint32_t)rows) shift++;

        uint8_t *dst, *ivec, *dvec;
        if ((t = operand_w(m, rd_i64(d, D_REF0), 16u, &dst))) return t;
        if ((t = operand(m, rd_i64(d, D_REF1),
                         (uint64_t)nchunk * 8u, &ivec))) return t;
        if ((t = operand(m, rd_i64(d, D_REF2),
                         (uint64_t)nchunk * 8u, &dvec))) return t;

        GatherCtx cx;
        memset(cx.part, 0, sizeof cx.part);
        cx.rows = (uint32_t)rows; cx.shift = shift;
        cx.mask = (uint32_t)rows - 1u;
        cx.ichunk = malloc((size_t)nchunk * sizeof *cx.ichunk);
        cx.dchunk = malloc((size_t)nchunk * sizeof *cx.dchunk);
        if (!cx.ichunk || !cx.dchunk) {
            free(cx.ichunk); free(cx.dchunk); return TRAP_VERB;
        }
        for (int64_t i = 0; i < nchunk; i++) {
            int64_t iref, dref;
            memcpy(&iref, ivec + (size_t)i * 8, 8);
            memcpy(&dref, dvec + (size_t)i * 8, 8);
            if ((t = operand(m, iref, (uint64_t)rows * 8u, &cx.ichunk[i]))
             || (t = operand(m, dref, (uint64_t)rows * 8u, &cx.dchunk[i]))) {
                free(cx.ichunk); free(cx.dchunk); return t;
            }
        }

        /* INDEX PREPASS. Every index is proved in range before any value is read, so the kernel carries no bounds
         * branch. This is sequential and streams at roughly a seventh of the gather's own per-access cost, so the
         * guarantee is a few percent rather than a doubling -- and it is the same discipline as validating chunk
         * references up front. */
        uint64_t total = (uint64_t)nchunk * (uint64_t)rows;
        for (int64_t c = 0; c < nchunk; c++) {
            const uint8_t *ip = cx.ichunk[c];
            for (int64_t i = 0; i < rows; i++) {
                int64_t k;
                memcpy(&k, ip + (size_t)i * 8, 8);
                if ((uint64_t)k >= total) {
                    free(cx.ichunk); free(cx.dchunk); return TRAP_SPAN;
                }
            }
        }

        trine_dispatch(pool, TV_GATHER, qty, k_gather_i64, &cx,
                       (uint32_t)nchunk);
        free(cx.ichunk); free(cx.dchunk);

        int64_t gsum = 0;
        for (int i = 0; i < GATHER_MAXW; i++)
            gsum = (int64_t)((uint64_t)gsum + (uint64_t)cx.part[i].sum);
        memcpy(dst, &total, 8);          /* count: how many were gathered */
        memcpy(dst + 8, &gsum, 8);
        return 0;
    }
    case TV_GROUP: {
        if (acc != TA_I64) return TRAP_VERB;
        int64_t ng     = rd_i64(d, D_P0);
        int64_t nchunk = rd_i64(d, D_P1);
        int64_t rows   = rd_i64(d, D_P2);
        if (ng < 1 || ng > (int64_t)TRINE_MAX_GROUPS) return TRAP_VERB;
        if (nchunk < 1 || nchunk > (int64_t)TRINE_MAX_CHUNKS) return TRAP_VERB;
        if (rows < 1 || rows > (int64_t)(TRINE_MAX_OBJ / 8u)) return TRAP_VERB;
        if ((uint64_t)nchunk * (uint64_t)rows != (uint64_t)qty) return TRAP_VERB;

        uint8_t *dst, *vec;
        if ((t = operand_w(m, rd_i64(d, D_REF0),
                         (uint64_t)ng * 16u, &dst))) return t;
        if ((t = operand(m, rd_i64(d, D_REF1),
                         (uint64_t)nchunk * 2u * 8u, &vec))) return t;

        GroupCtx cx;
        cx.ngroups = (uint32_t)ng; cx.nchunk = (uint32_t)nchunk;
        cx.rows = (uint32_t)rows; cx.bad_key = 0;
        /* Pad each worker's slice to a cache line. */
        cx.stride = (uint32_t)(((ng * 2 + 7) / 8) * 8);
        /* Sized to the workers that EXIST, not to GROUP_MAXW. Allocating for 64
         * when 12 run cost 16 KB of calloc per verb call -- small against the
         * work, but per-call and allocator-dependent, and it showed up as the
         * GROUP figure being the least reproducible number in the claims
         * harness while every serial one held. */
        int nw = pool ? trine_pool_threads(pool) : 1;
        if (nw < 1) nw = 1;
        if (nw > GROUP_MAXW) nw = GROUP_MAXW;
        cx.nworkers = (uint32_t)nw;
        cx.acc = calloc((size_t)nw * cx.stride, sizeof *cx.acc);
        cx.chunk = malloc((size_t)nchunk * 2u * sizeof *cx.chunk);
        if (!cx.acc || !cx.chunk) { free(cx.acc); free(cx.chunk); return TRAP_VERB; }
        for (int64_t i = 0; i < nchunk * 2; i++) {
            int64_t cref;
            memcpy(&cref, vec + (size_t)i * 8, 8);
            if ((t = operand(m, cref, (uint64_t)rows * 8u, &cx.chunk[i]))) {
                free(cx.acc); free(cx.chunk); return t;
            }
        }
        /* qty is rows, which is GROUP's unit; passed through unscaled for the
         * same reason as FSCAN. Its per-row cost is calibrated with its own
         * kernel rather than SCAN's -- a GROUP row streams two columns AND does
         * a read-modify-write, which a single-column scan does not. */
        trine_dispatch(pool, TV_GROUP, qty, k_group_i64, &cx, (uint32_t)nchunk);
        free(cx.chunk);

        if (cx.bad_key) { free(cx.acc); return TRAP_VERB; }

        /* Combined in GROUP ORDER, not completion order, so the answer does not
         * depend on how many workers ran. */
        for (int64_t g = 0; g < ng; g++) {
            int64_t c2 = 0, s2 = 0;
            for (uint32_t wi = 0; wi < cx.nworkers; wi++) {
                const int64_t *a2 = cx.acc + (size_t)wi * cx.stride;
                c2 = (int64_t)((uint64_t)c2 + (uint64_t)a2[g * 2]);
                s2 = (int64_t)((uint64_t)s2 + (uint64_t)a2[g * 2 + 1]);
            }
            memcpy(dst + (size_t)g * 16,     &c2, 8);
            memcpy(dst + (size_t)g * 16 + 8, &s2, 8);
        }
        free(cx.acc);
        return 0;
    }
#ifdef TRINE_FLOAT
#endif
    default:
        /* kind 0 is deliberately invalid, so a zeroed descriptor — the state a
         * fresh allocation is in — is rejected rather than silently doing an
         * "empty" operation. */
        return TRAP_VERB;
    }
}
