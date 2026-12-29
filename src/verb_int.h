/* The verbs' own header: what verb.c (the descriptor, validation and dispatch) and the kernels' two files share.
 * It is not installed, and nothing outside the verbs includes it.
 *
 * NAMES. As in jit_x64.h: a function or variable one file defines and another uses keeps its name in the source and
 * links as trine_vx_<name>, because every name Trine exports starts trine_. */
#ifndef TRINE_VERB_INT_H
#define TRINE_VERB_INT_H

#include "trine_int.h"
#include <stdlib.h>

#define g_have_avx2       trine_vx_g_have_avx2
#define simd_probe        trine_vx_simd_probe
#define k_elementwise_i64 trine_vx_k_elementwise_i64
#define k_mac_i32         trine_vx_k_mac_i32
#define k_scan_f64        trine_vx_k_scan_f64
#define k_scan_i64        trine_vx_k_scan_i64
#define k_gather_i64      trine_vx_k_gather_i64
#define k_fuse_i64        trine_vx_k_fuse_i64
#define k_fscan_i64       trine_vx_k_fscan_i64
#define k_group_i64       trine_vx_k_group_i64

/* SIMD in the verb path: verb.c says why, and why not -mavx2 */
#if (defined(__x86_64__) || defined(_M_X64)) && defined(__GNUC__)     && !defined(TRINE_NO_SIMD)
#define TRINE_SIMD_X64 1
#include <immintrin.h>
#endif

extern int g_have_avx2;          /* -1 = not yet probed (verb.c) */
void simd_probe(void);

/* ---- the kernels' contexts: dispatch (verb.c) fills them ---- */

/* ELEMENTWISE and MAC (verb_scan.c) */
typedef struct { uint8_t *dst; const uint8_t *src; int64_t p0; } ElemCtx;
typedef struct { uint8_t *c; const uint8_t *a, *b; uint32_t K, N; } MacCtx;

/* SCAN (verb_scan.c) */
#define SCAN_MAXW 64
typedef struct {
    struct { _Alignas(64) int64_t count, sum; char pad[48]; } part[SCAN_MAXW];
    uint8_t **chunk;      /* resolved chunk payload pointers                */
    uint32_t  rows;       /* rows per chunk                                 */
    uint32_t  ebytes;     /* 1/2/4/8 -- the packed column width              */
    int64_t   thresh;
} ScanCtx;

#ifdef TRINE_FLOAT
/* float SCAN (verb_scan.c: the reduction-order discipline) */
typedef struct {
    uint8_t **chunk;
    double   *sum;        /* one slot per CHUNK, never per worker */
    int64_t  *cnt;
    uint32_t  rows;
    double    thresh;
} ScanFCtx;
#endif

/* GATHER (verb_scan.c) */
#define GATHER_MAXW 64
typedef struct {
    struct { _Alignas(64) int64_t sum; char pad[56]; } part[GATHER_MAXW];
    uint8_t **ichunk;        /* index chunks                                */
    uint8_t **dchunk;        /* data chunks                                 */
    uint32_t  rows;          /* per chunk, a power of two                   */
    uint32_t  shift, mask;   /* index -> (chunk, row), so no division       */
} GatherCtx;

/* FUSE (verb_fuse.c) */
#define FUSE_MAXW 64

typedef struct {
    uint16_t op, col;
    int64_t  imm;
} FuseStage;

typedef struct {
    struct { _Alignas(64) int64_t count, sum; char pad[48]; } part[FUSE_MAXW];
    uint8_t **chunk;              /* ncols * nchunk, column-major */
    FuseStage st[TRINE_MAX_STAGES];
    uint32_t  ncols, nchunk, rows, nfilter, sumcol;   /* sumcol: the terminal's column */
    uint32_t  term;               /* the terminal. */
} FuseCtx;

/* ---- the MIN and MAX terminals ----
 * Keys compare as signed integers: the value itself for FS_MIN/FS_MAX, and for
 * FS_FMIN/FS_FMAX binary64's bits mapped by x ^ (INT64_MAX where x is negative),
 * whose signed order is IEEE 754's totalOrder. The map is its own inverse. A
 * row the mask removes contributes the order's end, so the loop has no branch,
 * and four running extremes keep the compare-select chain from serialising. */
static inline int fuse_terminal(uint32_t op) { return op == FS_SUM || (op >= FS_MIN && op <= FS_FMAX); }
static inline int fuse_isfloat(uint32_t op)  { return op == FS_FMIN || op == FS_FMAX; }
static inline int fuse_ismin(uint32_t op)    { return op == FS_MIN || op == FS_FMIN; }
static inline int64_t fuse_key(int64_t v, int64_t flip)
{
    return v ^ (flip & -(int64_t)((uint64_t)v >> 63));
}
/* The order's end: what a minimum starts from, and what no surviving row reports. */
static inline int64_t fuse_ident(uint32_t op)
{
#ifdef TRINE_FUSE_CTL_IDENT
    (void)op; return 0;           /* control: must FAIL verb_fuse_minmax */
#else
    return op == FS_SUM ? 0 : fuse_ismin(op) ? INT64_MAX : INT64_MIN;
#endif
}

/* FSCAN (verb_fuse.c) */
#define FSCAN_MAXW 64
typedef struct {
    struct { _Alignas(64) int64_t count, sum; char pad[48]; } part[FSCAN_MAXW];
    uint8_t **chunk;        /* ncols*nchunk, column-major                   */
    uint32_t  ncols, nchunk, rows;
    int64_t   thr[TRINE_MAX_COLS];
    uint32_t  op[TRINE_MAX_COLS];
} FScanCtx;

/* GROUP (verb_fuse.c) */
#define GROUP_MAXW 64

typedef struct {
    int64_t  *acc;          /* GROUP_MAXW * stride, cache-line padded        */
    uint32_t  stride;       /* i64s per worker slice                         */
    uint8_t **chunk;        /* 2*nchunk: keys then values                    */
    uint32_t  ngroups, nchunk, rows, nworkers;
    volatile int bad_key;   /* a key outside [0,ngroups) was seen            */
} GroupCtx;

/* ---- the kernels ---- */
void k_elementwise_i64(void *vctx, uint32_t lo, uint32_t hi, uint32_t w);
void k_mac_i32(void *vctx, uint32_t lo, uint32_t hi, uint32_t w);
#ifdef TRINE_FLOAT
void k_scan_f64(void *vctx, uint32_t lo, uint32_t hi, uint32_t w);
#endif
void k_scan_i64(void *vctx, uint32_t lo, uint32_t hi, uint32_t w);
void k_gather_i64(void *vctx, uint32_t lo, uint32_t hi, uint32_t w);
void k_fuse_i64(void *vctx, uint32_t lo, uint32_t hi, uint32_t w);
void k_fscan_i64(void *vctx, uint32_t lo, uint32_t hi, uint32_t w);
void k_group_i64(void *vctx, uint32_t lo, uint32_t hi, uint32_t w);

#endif /* TRINE_VERB_INT_H */
