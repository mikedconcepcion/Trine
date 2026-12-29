#include "jit_x64.h"

#ifdef TJIT_X64

/* ---- the span reductions ----
 * rax = the reduction of n 8-byte elements of (R[b], R[b+1]), checked as the interpreter checks them: an n above
 * 8,191 traps span, then copy's two-compare test at width 8n and §2's checks (emit_copy_ref). The .f64 forms reduce
 * keys (IEEE 754's totalOrder as a signed order: a negative's magnitude bits flipped, its own inverse) and turn the
 * result back. With AVX2 (asked as the code is built): four accumulators of four lanes, 16 elements a turn, combined
 * in a fixed order, then the scalar tail; without it, or under TRINE_NO_SIMD, the scalar loop alone. Every order
 * gives the same bits: the sum wraps, and the least or greatest of integers is exact.
 *
 *   in   RDX = n (the budget already tested: jit_emit.c)
 *   out  RAX = the result; R15 += its extra steps
 *   clobbers RCX, RDX, R8-R11 and YMM0-YMM5 (volatile in both ABIs; vzeroupper after) */

/* VEX's three-byte form, 256 bits, W0: map 1 0F, 2 0F38, 3 0F3A; pp 1 66, 2 F3. ymm d, ymm v, then ymm s or [r9+d8]. */
static void yop(Emit *e, unsigned map, unsigned pp, uint8_t opc, unsigned d, unsigned v, unsigned s)
{ EB(e, 0xC4, (uint8_t)(0xE0 | map), (uint8_t)((~v & 15u) << 3 | 4u | pp), opc, (uint8_t)(0xC0 | d << 3 | s)); }
static void ymem(Emit *e, unsigned map, unsigned pp, uint8_t opc, unsigned d, unsigned v, uint8_t disp)
{ EB(e, 0xC4, (uint8_t)(0xC0 | map), (uint8_t)((~v & 15u) << 3 | 4u | pp), opc, (uint8_t)(0x40 | d << 3 | 1), disp); }
/* ymm d = op(ymm d, ymm s): kind 0 the sum, 1 the least, 2 the greatest; ymm5 the mask */
static void vred(Emit *e, int kind, unsigned d, unsigned s)
{
    if (kind == 0) { yop(e, 1, 1, 0xD4, d, d, s); return; }                       /* vpaddq d, d, s        */
    if (kind == 1) yop(e, 2, 1, 0x37, 5, d, s);                                    /* vpcmpgtq y5, d, s     */
    else           yop(e, 2, 1, 0x37, 5, s, d);                                    /* vpcmpgtq y5, s, d     */
    yop(e, 3, 1, 0x4C, d, d, s); e8(e, 5 << 4);                                    /* vpblendvb d, d, s, y5 */
}
static void key_r8(Emit *e)  { EB(e, 0x4D,0x89,0xC2, 0x49,0xC1,0xFA,63, 0x49,0xD1,0xEA, 0x4D,0x31,0xD0); }  /* r8 ^= (r8 sar 63) shr 1 */
static void key_rax(Emit *e) { EB(e, 0x49,0x89,0xC2, 0x49,0xC1,0xFA,63, 0x49,0xD1,0xEA, 0x4C,0x31,0xD0); }  /* rax, the same */
static void patch8(Emit *e, size_t at) { if (e->n <= e->cap) e->b[at] = (uint8_t)(e->n - (at + 1)); }

void emit_span(Emit *e, uint8_t op, unsigned b, uint32_t pc, uint32_t blk, size_t *efix, int *nefix)
{
    int kind = op == OP_VSUM64 ? 0 : (op == OP_VMIN64 || op == OP_VMINF) ? 1 : 2;
    int f = op == OP_VMINF || op == OP_VMAXF;
#ifdef TRINE_JIT_CTL_SPAN_RAWBITS   /* CONTROL ONLY when defined: vmin.f64 and vmax.f64 compare the raw bits */
    f = 0;
#endif
    int avx = trine_simd_available();
    EB(e, 0x48,0x81,0xFA); e32(e, TRINE_MAX_OBJ / 8);                  /* cmp rdx, 8191         */
    check_or_trap(e, 0x86, TRAP_SPAN, pc, blk, efix, nefix);           /* jbe over: no object holds more */
#ifndef TRINE_JIT_CTL_SPAN_WIDTHN   /* CONTROL ONLY when defined: the span checked at width n */
    EB(e, 0x48,0xC1,0xE2,3);                                            /* shl rdx, 3: the bytes */
#endif
    ld_a(e, b); ld_to(e, 11, b + 1);
    emit_copy_ref(e, 0, pc, blk, efix, nefix);                          /* r9 = the first; rdx kept */
#ifdef TRINE_JIT_CTL_SPAN_WIDTHN
    EB(e, 0x48,0xC1,0xE2,3);
#endif
    EB(e, 0x49,0x89,0xD0, 0x49,0x83,0xC0,56, 0x49,0xC1,0xE8,6,          /* r8 = (8n + 56) / 64   */
          0x4D,0x01,0xC7);                                              /* add r15, r8: its extra steps */
    if (kind == 0) EB(e, 0x31,0xC0);                                    /* xor eax, eax: 0       */
    else movabs_a(e, kind == 1 ? (uint64_t)INT64_MAX : (uint64_t)INT64_MIN);   /* the order's identity, a key */
    if (avx) {
        EB(e, 0x48,0x89,0xD1, 0x48,0x83,0xE1,0x80, 0x0F,0x84);          /* rcx = rdx & -128; jz: under 16 */
        size_t skip = e->n; e32(e, 0);
        EB(e, 0x4C,0x01,0xC9, 0xC4,0xE1,0xF9,0x6E,0xC0);                /* add rcx, r9; vmovq xmm0, rax */
        yop(e, 2, 1, 0x59, 0, 0, 0);                                    /* vpbroadcastq ymm0, xmm0 */
        for (unsigned k = 1; k < 4; k++) yop(e, 1, 1, 0x6F, k, 0, 0);   /* vmovdqa ymmk, ymm0    */
        size_t top = e->n;
        for (unsigned j = 0; j < 4; j++) {
            if (kind == 0) { ymem(e, 1, 1, 0xD4, j, j, (uint8_t)(32 * j)); continue; }   /* vpaddq ymmj, ymmj, [r9+32j] */
            ymem(e, 1, 2, 0x6F, 4, 0, (uint8_t)(32 * j));               /* vmovdqu ymm4, [r9+32j] */
            if (f) {
                yop(e, 1, 1, 0xEF, 5, 5, 5);                            /* vpxor ymm5, ymm5, ymm5 */
                yop(e, 2, 1, 0x37, 5, 5, 4);                            /* vpcmpgtq ymm5, ymm5, ymm4: negative */
                yop(e, 1, 1, 0x73, 2, 5, 5); e8(e, 1);                  /* vpsrlq ymm5, ymm5, 1  */
                yop(e, 1, 1, 0xEF, 4, 4, 5);                            /* vpxor ymm4, ymm4, ymm5: the key */
            }
            vred(e, kind, j, 4);
        }
        EB(e, 0x49,0x81,0xC1); e32(e, 128);                             /* add r9, 128           */
        EB(e, 0x49,0x39,0xC9, 0x0F,0x82); e32(e, (uint32_t)(top - (e->n + 4)));   /* cmp r9, rcx; jb: the next turn */
        vred(e, kind, 0, 1); vred(e, kind, 2, 3); vred(e, kind, 0, 2);
        yop(e, 3, 1, 0x39, 0, 0, 1); e8(e, 1);                          /* vextracti128 xmm1, ymm0, 1 */
        vred(e, kind, 0, 1);
        yop(e, 1, 1, 0x70, 1, 0, 0); e8(e, 0x4E);                       /* vpshufd ymm1, ymm0, 0x4E */
        vred(e, kind, 0, 1);
        EB(e, 0xC4,0xE1,0xF9,0x7E,0xC0, 0xC5,0xF8,0x77);                /* vmovq rax, xmm0; vzeroupper */
        patch_here(e, skip);
        EB(e, 0x83,0xE2,0x7F);                                          /* and edx, 127: the tail's bytes */
    }
#ifdef TRINE_JIT_CTL_SPAN_NOTAIL    /* CONTROL ONLY when defined: with AVX2, the tail is dropped */
    if (!avx)
#endif
    {
        EB(e, 0x49,0x8D,0x0C,0x11, 0x49,0x39,0xC9, 0x73);              /* lea rcx, [r9+rdx]; cmp r9, rcx; jae */
        size_t out = e->n; e8(e, 0);
        size_t top = e->n;
        EB(e, 0x4D,0x8B,0x01);                                          /* mov r8, [r9]          */
        if (f) key_r8(e);
        if (kind == 0) EB(e, 0x4C,0x01,0xC0);                           /* add rax, r8           */
        else if (kind == 1) EB(e, 0x4C,0x39,0xC0, 0x49,0x0F,0x4F,0xC0); /* cmp rax, r8; cmovg rax, r8 */
        else EB(e, 0x4C,0x39,0xC0, 0x49,0x0F,0x4C,0xC0);                /* cmp rax, r8; cmovl rax, r8 */
        EB(e, 0x49,0x83,0xC1,8, 0x49,0x39,0xC9, 0x72);                  /* add r9, 8; cmp r9, rcx; jb */
        e8(e, (uint8_t)(top - (e->n + 1)));
        patch8(e, out);
    }
    if (f) key_rax(e);                                                  /* the key back to its bits */
}

/* ---- vsel ----
 * The n elements of (R[b], R[b+1]) whose key lies in [R[c+1], R[c+2]]: their indices to (R[a], R[a+1]), or only
 * their count when R[a] is 0. Checked as the interpreter checks: n above 8,191 traps span, the source at width 8n,
 * the destination at 4n, then an overlap of the two traps verb-alias; the extra steps are added only past them.
 * With AVX2, 16 elements a turn (four groups of four: the key, two compares against the broadcast bounds, a mask),
 * the indices by a bit loop that writes only passing ones, or their count by popcnt; then a scalar loop for the
 * tail, and for everything without AVX2. The bounds are pushed for it (no trap can follow the push).
 *
 *   in   RDX = n (the budget already tested: jit_emit.c)
 *   out  R10 = the count, RAX = the destination's address (0: none), RDX = the bytes written; R15 += its steps
 *   clobbers RCX, R8, R9, R11 and YMM0-YMM5 (vzeroupper after) */
static void vsel_loop(Emit *e, unsigned c, int f, int wr, int avx)
{
    EB(e, 0x49,0x89,0xD0, 0x49,0x83,0xC0,56, 0x49,0xC1,0xE8,6,          /* r8 = (8n + 56) / 64   */
          0x4D,0x01,0xC7,                                               /* add r15, r8: its extra steps */
          0x49,0x8D,0x14,0x11, 0x45,0x31,0xD2, 0x45,0x31,0xDB);         /* rdx = the end; r10 = r11 = 0 */
    ld_to(e, 8, c + 2); EB(e, 0x41,0x50);                               /* push hi               */
    ld_to(e, 8, c + 1); EB(e, 0x41,0x50);                               /* push lo: [rsp] lo, [rsp+8] hi */
    if (avx) {
        EB(e, 0x48,0x8B,0x0C,0x24, 0xC4,0xE1,0xF9,0x6E,0xC1);           /* vmovq xmm0, lo        */
        yop(e, 2, 1, 0x59, 0, 0, 0);                                    /* vpbroadcastq ymm0, xmm0 */
        EB(e, 0x48,0x8B,0x4C,0x24,0x08, 0xC4,0xE1,0xF9,0x6E,0xC9);      /* vmovq xmm1, hi        */
        yop(e, 2, 1, 0x59, 1, 0, 1);                                    /* vpbroadcastq ymm1, xmm1 */
        if (f) yop(e, 1, 1, 0xEF, 2, 2, 2);                             /* vpxor ymm2: 0         */
        size_t top = e->n;
        EB(e, 0x4D,0x8D,0x81); e32(e, 128);                             /* lea r8, [r9+128]      */
        EB(e, 0x49,0x39,0xD0, 0x0F,0x87);                               /* cmp r8, rdx; ja: the tail */
        size_t out = e->n; e32(e, 0);
        for (unsigned j = 0; j < 4; j++) {
            ymem(e, 1, 2, 0x6F, 3, 0, (uint8_t)(32 * j));               /* vmovdqu ymm3, [r9+32j] */
            if (f) {
                yop(e, 2, 1, 0x37, 4, 2, 3);                            /* vpcmpgtq ymm4, 0, ymm3: negative */
                yop(e, 1, 1, 0x73, 2, 4, 4); e8(e, 1);                  /* vpsrlq ymm4, ymm4, 1  */
                yop(e, 1, 1, 0xEF, 3, 3, 4);                            /* vpxor ymm3: the key   */
            }
            yop(e, 2, 1, 0x37, 4, 0, 3);                                /* vpcmpgtq ymm4, lo, x  */
            yop(e, 2, 1, 0x37, 5, 3, 1);                                /* vpcmpgtq ymm5, x, hi  */
            yop(e, 1, 1, 0xEB, 4, 4, 5);                                /* vpor: fails           */
            if (j == 0) EB(e, 0xC4,0xE1,0x7D,0x50,0xCC);                /* vmovmskpd ecx, ymm4   */
            else EB(e, 0xC4,0x61,0x7D,0x50,0xC4,                        /* vmovmskpd r8d, ymm4   */
                       0x41,0xC1,0xE0,(uint8_t)(4 * j), 0x44,0x09,0xC1);   /* shl r8d, 4j; or ecx, r8d */
        }
        EB(e, 0x81,0xF1); e32(e, 0xFFFF);                               /* xor ecx, 0xFFFF: passes */
        EB(e, 0x74); size_t nx = e->n; e8(e, 0);                        /* jz: the next turn     */
        if (wr) {
            size_t bl = e->n;
            EB(e, 0x4C,0x0F,0xBC,0xC1, 0x4D,0x01,0xD8,                  /* bsf r8, rcx; add r8, r11 */
                  0x46,0x89,0x04,0x90, 0x49,0xFF,0xC2,                  /* mov [rax+r10*4], r8d; inc r10 */
                  0x4C,0x8D,0x41,0xFF, 0x4C,0x21,0xC1, 0x75);           /* rcx &= rcx - 1; jnz   */
            e8(e, (uint8_t)(bl - (e->n + 1)));
#ifdef TRINE_JIT_CTL_VSEL_OVER   /* CONTROL ONLY when defined: one index written past the count */
            EB(e, 0x46,0x89,0x1C,0x90);                                 /* mov [rax+r10*4], r11d */
#endif
        } else
            EB(e, 0xF3,0x44,0x0F,0xB8,0xC1, 0x4D,0x01,0xC2);            /* popcnt r8d, ecx; add r10, r8 */
        patch8(e, nx);
        EB(e, 0x49,0x81,0xC1); e32(e, 128);                             /* add r9, 128           */
        EB(e, 0x49,0x83,0xC3,16, 0xE9);                                 /* add r11, 16; jmp: the next turn */
        e32(e, (uint32_t)(top - (e->n + 4)));
        patch_here(e, out);
        EB(e, 0xC5,0xF8,0x77);                                          /* vzeroupper            */
    }
#ifdef TRINE_JIT_CTL_VSEL_TAIL   /* CONTROL ONLY when defined: with AVX2, the count-only form drops the tail */
    if (!avx || wr)
#endif
    {
        EB(e, 0x49,0x39,0xD1, 0x73);                                    /* cmp r9, rdx; jae      */
        size_t out = e->n; e8(e, 0);
        size_t top = e->n;
        EB(e, 0x4D,0x8B,0x01);                                          /* mov r8, [r9]          */
        if (f) EB(e, 0x4C,0x89,0xC1, 0x48,0xC1,0xF9,63, 0x48,0xD1,0xE9, 0x49,0x31,0xC8);   /* the key */
        EB(e, 0x4C,0x3B,0x04,0x24, 0x7C);                               /* cmp r8, lo; jl: no    */
        size_t s1 = e->n; e8(e, 0);
        EB(e, 0x4C,0x3B,0x44,0x24,0x08, 0x7F);                          /* cmp r8, hi; jg: no    */
        size_t s2 = e->n; e8(e, 0);
        if (wr) EB(e, 0x46,0x89,0x1C,0x90);                             /* mov [rax+r10*4], r11d */
        EB(e, 0x49,0xFF,0xC2);                                          /* inc r10               */
        patch8(e, s1); patch8(e, s2);
        EB(e, 0x49,0xFF,0xC3, 0x49,0x83,0xC1,8, 0x49,0x39,0xD1, 0x72);  /* inc r11; add r9, 8; cmp r9, rdx; jb */
        e8(e, (uint8_t)(top - (e->n + 1)));
        patch8(e, out);
    }
    EB(e, 0x48,0x83,0xC4,16,                                            /* add rsp, 16           */
          0x4C,0x89,0xD2, 0x48,0xC1,0xE2,2);                            /* rdx = 4 * the count   */
}

void emit_vsel(Emit *e, uint8_t op, unsigned a, unsigned b, unsigned c, uint32_t pc, uint32_t blk,
               size_t *efix, int *nefix)
{
    int f = op == OP_VSELF;
#ifdef TRINE_JIT_CTL_VSEL_RAW   /* CONTROL ONLY when defined: vsel.f64 compares the raw bits */
    f = 0;
#endif
    int avx = trine_simd_available();
    EB(e, 0x48,0x81,0xFA); e32(e, TRINE_MAX_OBJ / 8);                  /* cmp rdx, 8191         */
    check_or_trap(e, 0x86, TRAP_SPAN, pc, blk, efix, nefix);           /* jbe over              */
    EB(e, 0x48,0xC1,0xE2,3);                                            /* shl rdx, 3: the bytes */
    ld_a(e, b); ld_to(e, 11, b + 1);
    emit_copy_ref(e, 0, pc, blk, efix, nefix);                          /* r9 = the source; rdx kept */
    ld_a(e, a);
    EB(e, 0x48,0x85,0xC0, 0x0F,0x84);                                   /* test rax, rax; jz: the count only */
    size_t cnt = e->n; e32(e, 0);
    ld_to(e, 11, a + 1);
    EB(e, 0x48,0xD1,0xEA);                                              /* shr rdx, 1: 4n        */
    emit_copy_ref(e, 1, pc, blk, efix, nefix);                          /* rax = the destination; r9, rdx kept */
    EB(e, 0x49,0x8D,0x0C,0x51, 0x48,0x39,0xC8, 0x73);                   /* lea rcx,[r9+2rdx]; cmp rax, rcx; jae */
    size_t ok = e->n; e8(e, 0);
    EB(e, 0x48,0x8D,0x0C,0x10, 0x49,0x39,0xC9);                         /* lea rcx,[rax+rdx]; cmp r9, rcx */
    check_or_trap(e, 0x83, TRAP_VERB_ALIAS, pc, blk, efix, nefix);     /* jae over: apart       */
    patch8(e, ok);
    EB(e, 0x48,0xD1,0xE2);                                              /* shl rdx, 1: 8n        */
    vsel_loop(e, c, f, 1, avx);
    EB(e, 0xE9); size_t done = e->n; e32(e, 0);
    patch_here(e, cnt);
    vsel_loop(e, c, f, 0, avx);                                         /* rax is 0 here         */
    patch_here(e, done);
}

/* ---- vmap.i64, vzip.i64 ----
 * The destination (R[a], R[a+1]) element by element: vmap = the source's element op R[c+2], vzip = its own op the
 * source's. op = R[c+1]: 0 add, 1 sub, 2 mul, 3 min, 4 max, 5 and, 6 or, 7 xor, all wrapping; above 7 traps verb.
 * Checked as the interpreter checks: n above 8,191 traps span, the op, the source at width 8n, the destination
 * (writable), a partial overlap verb-alias (the same bytes, in place, pass). Then the op compared once and one of
 * eight loops: AVX2 eight elements a turn (but mul: AVX2 has no 64-bit multiply), the scalar loop for the rest.
 *
 *   in   RDX = n (the budget tested: jit_emit.c)
 *   out  RAX = the destination, RDX = 8n (copy_check's inputs); R15 += its extra steps
 *   clobbers RCX, R8-R11, YMM0-YMM5 */

/* ymm reg <-> [base + disp8], base r8-r15 given less 8: vmovdqu (F3 0F 6F load, 7F store) */
static void ymov(Emit *e, int store, unsigned reg, unsigned base, uint8_t disp)
{ EB(e, 0xC4, 0xC1, 0x7E, store ? 0x7F : 0x6F, (uint8_t)(0x40 | reg << 3 | base), disp); }

/* ymm d = ymm x op ymm y; ymm5 the mask for min and max */
static void vew_avx(Emit *e, unsigned op, unsigned d, unsigned x, unsigned y)
{
    static const uint8_t alu[8] = { 0xD4, 0xFB, 0, 0, 0, 0xDB, 0xEB, 0xEF };   /* vpaddq vpsubq . . . vpand vpor vpxor */
    if (op == 3 || op == 4) {
        yop(e, 2, 1, 0x37, 5, x, y);                                    /* vpcmpgtq ymm5, x, y: x > y */
        yop(e, 3, 1, 0x4B, d, op == 3 ? x : y, op == 3 ? y : x);        /* vblendvpd d: min y, max x where x > y */
        e8(e, 5 << 4);
    } else
        yop(e, 1, 1, alu[op], d, x, y);
}

/* r8 = r8 op the other: r10 (vmap) or rdx (vzip) */
static void vew_scalar(Emit *e, unsigned op, int map)
{
    static const uint8_t alu[8] = { 0x01, 0x29, 0, 0, 0, 0x21, 0x09, 0x31 };  /* add sub . . . and or xor r/m, r */
    uint8_t rm = map ? 0x4D : 0x49, rg = map ? 0x4D : 0x4C;                     /* r8 as r/m; r8 as reg */
    if (op == 2) EB(e, rg, 0x0F, 0xAF, 0xC2);                                   /* imul r8, src */
    else if (op == 3 || op == 4) EB(e, rm, 0x39, 0xD0, rg, 0x0F, op == 3 ? 0x4F : 0x4C, 0xC2);   /* cmp; cmovg/l */
    else EB(e, rm, alu[op], 0xD0);
}

/* in: r9 the source, r11 the destination, rcx the source's end, r10 = x (vmap) */
static void vew_loop(Emit *e, unsigned op, int map, int avx)
{
    int rev = 0;
#ifdef TRINE_JIT_CTL_VZIP_SUB      /* CONTROL ONLY when defined: vzip's sub computes the source less the destination */
    rev = !map && op == 1;
#endif
    if (avx && op != 2) {
        if (map) { EB(e, 0xC4,0xC1,0xF9,0x6E,0xC2); yop(e, 2, 1, 0x59, 0, 0, 0); }   /* ymm0 = x, broadcast */
        size_t top = e->n;
        EB(e, 0x4D,0x8D,0x41,64, 0x49,0x39,0xC8, 0x0F,0x87);             /* lea r8, [r9+64]; cmp r8, rcx; ja: the rest */
        size_t out = e->n; e32(e, 0);
        for (unsigned j = 0; j < 2; j++) {
            ymem(e, 1, 2, 0x6F, 1 + j, 0, (uint8_t)(32 * j));           /* vmovdqu ymm1+j, [r9+32j] */
            if (!map) ymov(e, 0, 3 + j, 3, (uint8_t)(32 * j));          /* vmovdqu ymm3+j, [r11+32j] */
            unsigned x = map ? 1 + j : 3 + j, y = map ? 0 : 1 + j;
            if (rev) { unsigned t = x; x = y; y = t; }
            vew_avx(e, op, 3 + j, x, y);
            ymov(e, 1, 3 + j, 3, (uint8_t)(32 * j));                    /* vmovdqu [r11+32j], ymm3+j */
        }
        EB(e, 0x49,0x83,0xC1,64, 0x49,0x83,0xC3,64, 0xE9);               /* add r9, 64; add r11, 64; jmp */
        e32(e, (uint32_t)(top - (e->n + 4)));
        patch_here(e, out);
        EB(e, 0xC5,0xF8,0x77);                                          /* vzeroupper */
    }
#ifdef TRINE_JIT_CTL_VMAP_TAIL     /* CONTROL ONLY when defined: with AVX2, the elements past the last turn skipped */
    if (!avx || op == 2)
#endif
    {
        EB(e, 0x49,0x39,0xC9, 0x73);                                    /* cmp r9, rcx; jae */
        size_t out = e->n; e8(e, 0);
        size_t top = e->n;
        if (map) EB(e, 0x4D,0x8B,0x01);                                 /* mov r8, [r9] */
        else if (rev) EB(e, 0x4D,0x8B,0x01, 0x49,0x8B,0x13);            /* mov r8, [r9]; mov rdx, [r11] */
        else EB(e, 0x4D,0x8B,0x03, 0x49,0x8B,0x11);                     /* mov r8, [r11]; mov rdx, [r9] */
        vew_scalar(e, op, map);
        EB(e, 0x4D,0x89,0x03,                                           /* mov [r11], r8 */
              0x49,0x83,0xC1,8, 0x49,0x83,0xC3,8, 0x49,0x39,0xC9, 0x72);   /* add r9, 8; add r11, 8; cmp; jb */
        e8(e, (uint8_t)(top - (e->n + 1)));
        patch8(e, out);
    }
}

void emit_vmap(Emit *e, uint8_t op, unsigned a, unsigned b, unsigned c, uint32_t pc, uint32_t blk,
               size_t *efix, int *nefix)
{
    int map = op == OP_VMAP64, avx = trine_simd_available();
    EB(e, 0x48,0x81,0xFA); e32(e, TRINE_MAX_OBJ / 8);                  /* cmp rdx, 8191 */
    check_or_trap(e, 0x86, TRAP_SPAN, pc, blk, efix, nefix);           /* jbe over */
    ld_to(e, 8, c + 1);
    EB(e, 0x49,0x83,0xF8,7);                                            /* cmp r8, 7 */
    check_or_trap(e, 0x86, TRAP_VERB, pc, blk, efix, nefix);           /* jbe over: unsigned, so below 0 too */
    EB(e, 0x48,0xC1,0xE2,3);                                            /* shl rdx, 3: the bytes */
    ld_a(e, b); ld_to(e, 11, b + 1);
    emit_copy_ref(e, 0, pc, blk, efix, nefix);                          /* r9 = the source; rdx kept */
    ld_a(e, a); ld_to(e, 11, a + 1);
    emit_copy_ref(e, 1, pc, blk, efix, nefix);                          /* rax = the destination; r9, rdx kept */
#ifndef TRINE_JIT_CTL_VMAP_ALIAS   /* CONTROL ONLY when defined: a partial overlap allowed */
    EB(e, 0x4C,0x39,0xC8, 0x74);                                        /* cmp rax, r9; je: in place */
    size_t same = e->n; e8(e, 0);
    EB(e, 0x49,0x8D,0x0C,0x11, 0x48,0x39,0xC8, 0x73);                   /* lea rcx, [r9+rdx]; cmp rax, rcx; jae */
    size_t after = e->n; e8(e, 0);
    EB(e, 0x48,0x8D,0x0C,0x10, 0x49,0x39,0xC9);                         /* lea rcx, [rax+rdx]; cmp r9, rcx */
    check_or_trap(e, 0x83, TRAP_VERB_ALIAS, pc, blk, efix, nefix);     /* jae over: apart */
    patch8(e, same); patch8(e, after);
#endif
    EB(e, 0x49,0x89,0xD0, 0x49,0x83,0xC0,56, 0x49,0xC1,0xE8,6,          /* r8 = (8n + 56) / 64 */
          0x4D,0x01,0xC7);                                              /* add r15, r8: its extra steps */
    if (map) ld_to(e, 10, c + 2);                                       /* r10 = x */
    ld_to(e, 8, c + 1);                                                 /* r8 = op */
    EB(e, 0x52, 0x50,                                                   /* push rdx; push rax */
          0x49,0x89,0xC3, 0x49,0x8D,0x0C,0x11);                         /* r11 = rax; rcx = r9 + rdx: the end */
    size_t done[7];
    for (unsigned o = 0; o < 8; o++) {
        size_t nx = 0;
        if (o < 7) { EB(e, 0x49,0x83,0xF8,(uint8_t)o, 0x0F,0x85); nx = e->n; e32(e, 0); }   /* cmp r8, o; jne */
        vew_loop(e, o, map, avx);
        if (o < 7) { EB(e, 0xE9); done[o] = e->n; e32(e, 0); patch_here(e, nx); }
    }
    for (unsigned o = 0; o < 7; o++) patch_here(e, done[o]);
    EB(e, 0x58, 0x5A);                                                  /* pop rax; pop rdx */
}

#ifdef TRINE_FLOAT
/* ---- the dot products ----
 * rax = the dot product of n binary32 at (R[b], R[b+1]) and at (R[c], R[c+1]), widened to binary64 (a NaN the
 * canonical one, canon_d), and for vdot2 R[a+1] = the first span's own, stored here. Checked as the interpreter
 * checks: an n above 16,383 traps span, then the first span at width 4n (emit_copy_ref), then the second. S32 is
 * SSE2 scalar code, on every machine. S32X16, emitted only where AVX2 and FMA run (jit.c's native_able), keeps two
 * 8-wide accumulators of vfmadd231ps (four, paired) over 16 elements a turn; then T = A + B, its eight lanes added
 * left to right; then vzeroupper, and S32's loop for the rest, from that sum. vdot.c holds the reference.
 *
 *   in   RDX = n (the budget already tested: jit_emit.c)
 *   out  RAX = the result; R15 += its extra steps
 *   clobbers RCX, RDX, R8-R11 and XMM0-XMM5, YMM0-YMM5 (volatile in both ABIs) */

/* VEX's three-byte form, 128 bits (L 0), W0: xmm d, xmm v, xmm s */
static void xop(Emit *e, unsigned map, unsigned pp, uint8_t opc, unsigned d, unsigned v, unsigned s)
{ EB(e, 0xC4, (uint8_t)(0xE0 | map), (uint8_t)((~v & 15u) << 3 | pp), opc, (uint8_t)(0xC0 | d << 3 | s)); }
/* 256 bits: ymm d, ymm v, [rax+d8] */
static void ymem_rax(Emit *e, unsigned map, unsigned pp, uint8_t opc, unsigned d, unsigned v, uint8_t disp)
{ EB(e, 0xC4, (uint8_t)(0xE0 | map), (uint8_t)((~v & 15u) << 3 | 4u | pp), opc, (uint8_t)(0x40 | d << 3), disp); }
/* xmm dst = the eight lanes of (xmm lo, xmm hi) added in order, lane by lane (vpermilps brings each to lane 0) */
static void hsum8(Emit *e, unsigned dst, unsigned lo, unsigned hi, unsigned tmp)
{
    for (unsigned k = 0; k < 8; k++) {
#ifdef TRINE_JIT_CTL_VDOT_COMBINE   /* CONTROL ONLY when defined: the lanes added right to left */
        unsigned l = 7 - k;
#else
        unsigned l = k;
#endif
        xop(e, 3, 1, 0x04, k ? tmp : dst, 0, l < 4 ? lo : hi); e8(e, l & 3);      /* vpermilps t, src, lane */
        if (k) xop(e, 1, 2, 0x58, dst, dst, tmp);                                  /* vaddss dst, dst, t    */
    }
}

void emit_vdot(Emit *e, uint8_t op, unsigned a, unsigned b, unsigned c, uint32_t pc, uint32_t blk,
               size_t *efix, int *nefix)
{
    int x16 = op == OP_VDOTX || op == OP_VDOT2X, two = op >= OP_VDOT2;
    EB(e, 0x48,0x81,0xFA); e32(e, TRINE_MAX_OBJ / 4);                  /* cmp rdx, 16383        */
    check_or_trap(e, 0x86, TRAP_SPAN, pc, blk, efix, nefix);           /* jbe over: no object holds more */
#ifndef TRINE_JIT_CTL_VDOT_WIDTHN   /* CONTROL ONLY when defined: the spans checked at width n */
    EB(e, 0x48,0xC1,0xE2,2);                                            /* shl rdx, 2: the bytes */
#endif
    ld_a(e, b); ld_to(e, 11, b + 1);
    emit_copy_ref(e, 0, pc, blk, efix, nefix);                          /* r9 = x; rdx kept      */
    ld_a(e, c); ld_to(e, 11, c + 1);
    emit_copy_ref(e, 2, pc, blk, efix, nefix);                          /* rax = y, a read; r9 kept */
#ifdef TRINE_JIT_CTL_VDOT_WIDTHN
    EB(e, 0x48,0xC1,0xE2,2);
#endif
    EB(e, 0x49,0x89,0xD0, 0x49,0x83,0xC0,28, 0x49,0xC1,0xE8,5,          /* r8 = (4n + 28) / 32   */
          0x4D,0x01,0xC7);                                              /* add r15, r8: its extra steps */
    if (x16) {
        for (unsigned k = 0; k < (two ? 4u : 2u); k++) yop(e, 1, 0, 0x57, k, k, k);   /* vxorps ymmk: +0 */
        EB(e, 0x48,0x89,0xD1, 0x48,0x83,0xE1,0xC0, 0x0F,0x84);          /* rcx = rdx & -64; jz: under 16 */
        size_t skip = e->n; e32(e, 0);
        EB(e, 0x4C,0x01,0xC9);                                          /* add rcx, r9: the blocks' end */
        size_t top = e->n;
        ymem(e, 1, 0, 0x10, 4, 0, 0);                                   /* vmovups ymm4, [r9]    */
        ymem(e, 1, 0, 0x10, 5, 0, 32);                                  /* vmovups ymm5, [r9+32] */
        if (two) {
            yop(e, 2, 1, 0xB8, 2, 4, 4);                                /* vfmadd231ps ymm2, ymm4, ymm4 */
            yop(e, 2, 1, 0xB8, 3, 5, 5);                                /* vfmadd231ps ymm3, ymm5, ymm5 */
        }
#ifdef TRINE_JIT_CTL_VDOT_NOFMA     /* CONTROL ONLY when defined: x.y multiplied, then added (two roundings) */
        ymem_rax(e, 1, 0, 0x59, 4, 4, 0);   yop(e, 1, 0, 0x58, 0, 0, 4);  /* vmulps ymm4, [rax]; vaddps ymm0 */
        ymem_rax(e, 1, 0, 0x59, 5, 5, 32);  yop(e, 1, 0, 0x58, 1, 1, 5);
#else
        ymem_rax(e, 2, 1, 0xB8, 0, 4, 0);                               /* vfmadd231ps ymm0, ymm4, [rax]    */
        ymem_rax(e, 2, 1, 0xB8, 1, 5, 32);                              /* vfmadd231ps ymm1, ymm5, [rax+32] */
#endif
        EB(e, 0x49,0x83,0xC1,64, 0x48,0x83,0xC0,64,                     /* add r9, 64; add rax, 64 */
              0x49,0x39,0xC9, 0x0F,0x82); e32(e, (uint32_t)(top - (e->n + 4)));   /* cmp r9, rcx; jb: the next turn */
        patch_here(e, skip);
        yop(e, 1, 0, 0x58, 0, 0, 1);                                    /* vaddps ymm0, ymm0, ymm1: T */
        yop(e, 3, 1, 0x19, 0, 0, 1); e8(e, 1);                          /* vextractf128 xmm1, ymm0, 1 */
        hsum8(e, 4, 0, 1, 5);                                           /* xmm4 = s */
        if (two) {
            yop(e, 1, 0, 0x58, 2, 2, 3);                                /* vaddps ymm2, ymm2, ymm3: U */
            yop(e, 3, 1, 0x19, 2, 0, 3); e8(e, 1);                      /* vextractf128 xmm3, ymm2, 1 */
            hsum8(e, 0, 2, 3, 1);                                       /* xmm0 = r */
        }
        EB(e, 0xC5,0xF8,0x77,                                           /* vzeroupper            */
              0x83,0xE2,0x3F);                                          /* and edx, 63: the rest's bytes */
    } else {
        EB(e, 0x0F,0x57,0xE4);                                          /* xorps xmm4, xmm4: s = +0 */
        if (two) EB(e, 0x0F,0x57,0xC0);                                 /* xorps xmm0, xmm0: r = +0 */
    }
    EB(e, 0x49,0x8D,0x0C,0x11, 0x49,0x39,0xC9, 0x73);                  /* lea rcx, [r9+rdx]; cmp r9, rcx; jae */
    size_t out = e->n; e8(e, 0);
    size_t top = e->n;
    EB(e, 0xF3,0x41,0x0F,0x10,0x29,                                     /* movss xmm5, [r9]      */
          0xF3,0x0F,0x10,0x08,                                          /* movss xmm1, [rax]     */
          0xF3,0x0F,0x59,0xCD,                                          /* mulss xmm1, xmm5      */
          0xF3,0x0F,0x58,0xE1);                                         /* addss xmm4, xmm1      */
    if (two) EB(e, 0xF3,0x0F,0x59,0xED, 0xF3,0x0F,0x58,0xC5);          /* mulss xmm5, xmm5; addss xmm0, xmm5 */
    EB(e, 0x49,0x83,0xC1,4, 0x48,0x83,0xC0,4, 0x49,0x39,0xC9, 0x72);   /* add r9, 4; add rax, 4; cmp; jb */
    e8(e, (uint8_t)(top - (e->n + 1)));
    patch8(e, out);
    if (two) {
        EB(e, 0xF3,0x0F,0x5A,0xC0);                                     /* cvtss2sd xmm0, xmm0   */
        canon_d(e);
        st_a(e, a + 1);
    }
    EB(e, 0xF3,0x0F,0x5A,0xC4);                                         /* cvtss2sd xmm0, xmm4   */
    canon_d(e);
}

/* ---- vgroup.f64 ----
 * A table counted and accumulated by key (trine_int.h says the operands; SPEC.md the definition). In: rdx = n.
 * Checked in the interpreter's order: n above 8,191 traps span, the op above 3 verb, the slots above 3,276 span,
 * then the keys and the values at width 8n and the table at 20 bytes a slot, writable (emit_copy_ref), then the
 * table's bytes against both spans' (verb-alias). Then the steps, and the loops: one block of machine code
 * assembled once (tools/jitgen/vgroup.s -> jit_vgroup.h), the same bytes in the compiler written in Trine. The
 * addresses wait in xmm2-xmm4 across the checks: nothing is pushed while a check can still trap.
 * Out: rC and rA + 3 stored (in that order, as the interpreter writes them; every operand was read before),
 * rax = the table's address and rdx = its bytes, for copy's check. */
#include "jit_vgroup.h"
void emit_vgroup(Emit *e, unsigned a, unsigned b, unsigned c, uint32_t pc, uint32_t blk, size_t *efix, int *nefix)
{
    EB(e, 0x48,0x81,0xFA); e32(e, TRINE_MAX_OBJ / 8);                  /* cmp rdx, 8191         */
    check_or_trap(e, 0x86, TRAP_SPAN, pc, blk, efix, nefix);           /* jbe over              */
    ld_to(e, 8, c + 1);
    EB(e, 0x49,0x83,0xF8,3);                                            /* cmp r8, 3             */
    check_or_trap(e, 0x86, TRAP_VERB, pc, blk, efix, nefix);           /* jbe over: unsigned, so below 0 too */
    ld_to(e, 1, a + 2);
    EB(e, 0x48,0x81,0xF9); e32(e, TRINE_MAX_OBJ / 20);                 /* cmp rcx, 3276         */
    check_or_trap(e, 0x86, TRAP_SPAN, pc, blk, efix, nefix);           /* jbe over              */
    EB(e, 0x48,0xC1,0xE2,3);                                            /* shl rdx, 3: the spans' bytes */
    ld_a(e, b); ld_to(e, 11, b + 1);
    emit_copy_ref(e, 0, pc, blk, efix, nefix);                          /* r9 = the keys; rdx kept */
    XMOVQ_TO_XMM(e, 2, 9);                                              /* xmm2 = the keys       */
    ld_a(e, b + 2); ld_to(e, 11, b + 3);
    emit_copy_ref(e, 2, pc, blk, efix, nefix);                          /* rax = the values; rdx kept */
    XMOVQ_TO_XMM(e, 3, 0);                                              /* xmm3 = the values     */
    XMOVQ_TO_XMM(e, 4, 2);                                              /* xmm4 = 8n             */
    ld_to(e, 2, a + 2);
    EB(e, 0x48,0x8D,0x14,0x92, 0x48,0xC1,0xE2,2);                       /* lea rdx,[rdx+rdx*4]; shl rdx, 2: 20 a slot */
    ld_a(e, a); ld_to(e, 11, a + 1);
    emit_copy_ref(e, 1, pc, blk, efix, nefix);                          /* rax = the table; rdx kept */
    XMOVQ_TO_GPR(e, 8, 4);                                              /* r8 = 8n               */
#ifndef TRINE_JIT_CTL_VGROUP_ALIAS   /* CONTROL ONLY when defined: the table may lie over its keys or values */
    ebs(e, vgroup_alias, sizeof vgroup_alias);                          /* ZF: apart             */
    check_or_trap(e, 0x84, TRAP_VERB_ALIAS, pc, blk, efix, nefix);     /* je over               */
#endif
    EB(e, 0x49,0x83,0xC0,56, 0x49,0xC1,0xE8,6, 0x4D,0x01,0xC7);         /* r8 = (8n + 56) / 64; add r15, r8 */
    ld_to(e, 1, a + 3); EB(e, 0x51);                                    /* push the groups       */
    ld_to(e, 1, c + 3); EB(e, 0x51);                                    /* push the first row's number */
    ld_to(e, 1, c + 2); EB(e, 0x51);                                    /* push the least key    */
    XMOVQ_TO_GPR(e, 9, 2); XMOVQ_TO_GPR(e, 10, 3); XMOVQ_TO_GPR(e, 2, 4);
    EB(e, 0x48,0xC1,0xEA,3);                                            /* shr rdx, 3: n         */
    ld_to(e, 8, c + 1); ld_to(e, 11, a + 2);
#ifdef TRINE_JIT_CTL_VGROUP_FIRST    /* CONTROL ONLY when defined: the first row's number one too many */
    EB(e, 0x48,0xFF,0x44,0x24,0x08);                                    /* inc qword [rsp+8]     */
#endif
#ifdef TRINE_JIT_CTL_VGROUP_NOSTORE  /* CONTROL ONLY when defined: a run's sum is lost when the slot changes */
    ebs(e, vgroup_rows, VGROUP_ROWS_STORE);
    EB(e, 0x90,0x90,0x90,0x90,0x90,0x90);
    ebs(e, vgroup_rows + VGROUP_ROWS_STORE + 6, sizeof vgroup_rows - VGROUP_ROWS_STORE - 6);
#else
    ebs(e, vgroup_rows, sizeof vgroup_rows);                            /* rax = the rows taken, r11 = the table */
#endif
    EB(e, 0x59, 0x59, 0x41,0x58);                                       /* pop rcx; pop rcx; pop r8: the groups */
    ld_to(e, 2, a + 2);
    EB(e, 0x48,0x8D,0x14,0x92, 0x48,0xC1,0xE2,2);                       /* rdx = 20 a slot, read before a store */
    st_a(e, c);
    EB(e, 0x4C,0x89,0xC0);                                              /* mov rax, r8           */
    st_a(e, a + 3);
    EB(e, 0x4C,0x89,0xD8);                                              /* mov rax, r11: the table */
}
#endif

/* ---- vdot2n.f32x16 ----
 * The two sums of vdot2.f32x16 for each of n rows, written to memory (trine_int.h says the operands; SPEC.md the
 * definition). In: r9 = d | n | nd and rdx = nd (jit_emit.c). Checked in the interpreter's order: any of the
 * three above 16,383 traps span, then the rows at width 4nd, y at 4d and the destination at 16n, writable
 * (emit_copy_ref), then the destination's bytes against the rows' and y's (verb-alias). Then the steps and the
 * loop: two blocks of machine code assembled once (tools/jitgen/vdotn.s -> jit_vdotn.h), the same bytes in the
 * compiler written in Trine. The addresses wait in xmm2-xmm4 across the checks. Only a machine with AVX2 and FMA
 * is given this (jit.c's native_able). Out: rax = the destination's address and rdx = its bytes, for copy's
 * check. */
#ifdef TRINE_FLOAT
#include "jit_vdotn.h"
#if defined(TRINE_JIT_CTL_VDOTN_STAY) || defined(TRINE_JIT_CTL_VDOTN_NOTAIL) || defined(TRINE_JIT_CTL_VDOTN_LANES)
/* CONTROL ONLY: the rows' block with the one place of `pat` (n bytes) ending in the byte `to` */
static void vdotn_planted(Emit *e, const uint8_t *pat, size_t n, uint8_t to)
{
    uint8_t blk[sizeof vdn_rows]; size_t at = 0, hits = 0;
    memcpy(blk, vdn_rows, sizeof blk);
    for (size_t i = 0; i + n <= sizeof blk; i++) if (!memcmp(blk + i, pat, n)) { at = i; hits++; }
    if (hits != 1) { fprintf(stderr, "vdotn control: its place is in the block %zu times\n", hits); abort(); }
    blk[at + n - 1] = to;
    ebs(e, blk, sizeof blk);
}
#endif
void emit_vdotn(Emit *e, unsigned a, unsigned b, unsigned c, uint32_t pc, uint32_t blk, size_t *efix, int *nefix)
{
    EB(e, 0x49,0x81,0xF9); e32(e, TRINE_MAX_OBJ / 4);                  /* cmp r9, 16383: d | n | nd */
    check_or_trap(e, 0x86, TRAP_SPAN, pc, blk, efix, nefix);           /* jbe over              */
    EB(e, 0x48,0xC1,0xE2,2);                                            /* shl rdx, 2: the rows' bytes */
    ld_a(e, b); ld_to(e, 11, b + 1);
    emit_copy_ref(e, 0, pc, blk, efix, nefix);                          /* r9 = the rows; rdx kept */
    XMOVQ_TO_XMM(e, 2, 9);                                              /* xmm2 = the rows       */
    XMOVQ_TO_XMM(e, 4, 2);                                              /* xmm4 = 4nd            */
    ld_to(e, 2, c + 2);
    EB(e, 0x48,0xC1,0xE2,2);                                            /* rdx = 4d: y's bytes   */
    ld_a(e, c); ld_to(e, 11, c + 1);
    emit_copy_ref(e, 2, pc, blk, efix, nefix);                          /* rax = y               */
    XMOVQ_TO_XMM(e, 3, 0);                                              /* xmm3 = y              */
    ld_to(e, 2, c + 3);
    EB(e, 0x48,0xC1,0xE2,4);                                            /* rdx = 16n: the destination's bytes */
    ld_a(e, a); ld_to(e, 11, a + 1);
    emit_copy_ref(e, 1, pc, blk, efix, nefix);                          /* rax = the destination */
    ld_to(e, 8, c + 2);                                                 /* r8 = d                */
#ifndef TRINE_JIT_CTL_VDOTN_ALIAS    /* CONTROL ONLY when defined: the destination may lie over the rows or y */
    ebs(e, vdn_alias, sizeof vdn_alias);                                /* ZF: apart             */
    check_or_trap(e, 0x84, TRAP_VERB_ALIAS, pc, blk, efix, nefix);     /* je over               */
#endif
    ld_to(e, 1, c + 3);                                                 /* rcx = n               */
#if defined(TRINE_JIT_CTL_VDOTN_STAY)     /* CONTROL ONLY when defined: every row written to the first 16 bytes */
    { static const uint8_t p[] = {0x49,0x83,0xC3,0x10}; vdotn_planted(e, p, sizeof p, 0x00); }
#elif defined(TRINE_JIT_CTL_VDOTN_NOTAIL) /* CONTROL ONLY when defined: the elements past the last 16 dropped */
    { static const uint8_t p[] = {0x83,0xE2,0x3F}; vdotn_planted(e, p, sizeof p, 0x00); }
#elif defined(TRINE_JIT_CTL_VDOTN_LANES)  /* CONTROL ONLY when defined: x.y's lane 3 added where lane 1 is */
    { static const uint8_t p[] = {0xC4,0xE3,0x79,0x04,0xE8,0x01}; vdotn_planted(e, p, sizeof p, 0x03); }
#else
    ebs(e, vdn_rows, sizeof vdn_rows);                                  /* rax = the destination, rdx = 16n */
#endif
}
#endif

/* ---- the 4-byte forms ----
 * vmin.i32, vmax.i32, vsel.i32 and vi2f.i32: the wrappers below make the 8-byte forms' checks at the other width
 * (n at most 16,383, or 8,191 for vi2f.i32; the spans at 4n and, vi2f.i32's destination, 8n), in the
 * interpreter's order; each loop is one block of machine code assembled once (tools/jitgen/span32.s ->
 * jit_span32.h), the same bytes in the compiler written in Trine, an AVX2 block or a scalar one as the machine
 * has it (asked as the code is built). The blocks add the extra steps and cannot trap.
 *   in RDX = n (the budget tested: jit_emit.c); out as the 8-byte forms': emit_span's, emit_vsel's, emit_vmap's */
#include "jit_span32.h"
#define S32(name) (avx ? s32_##name##_avx : s32_##name##_sc), (avx ? sizeof s32_##name##_avx : sizeof s32_##name##_sc)

void emit_span32(Emit *e, uint8_t op, unsigned b, uint32_t pc, uint32_t blk, size_t *efix, int *nefix)
{
    int avx = trine_simd_available();
    EB(e, 0x48,0x81,0xFA); e32(e, TRINE_MAX_OBJ / 4);                  /* cmp rdx, 16383        */
    check_or_trap(e, 0x86, TRAP_SPAN, pc, blk, efix, nefix);           /* jbe over              */
    EB(e, 0x48,0xC1,0xE2,2);                                            /* shl rdx, 2: the bytes */
    ld_a(e, b); ld_to(e, 11, b + 1);
    emit_copy_ref(e, 0, pc, blk, efix, nefix);                          /* r9 = the first; rdx kept */
#ifdef TRINE_JIT_CTL_S32_NOTAIL     /* CONTROL ONLY when defined: the elements past the last 32 are dropped */
    EB(e, 0x48,0x83,0xE2,0x80);                                         /* and rdx, -128         */
#endif
    if (op == OP_VMIN32) ebs(e, S32(min)); else ebs(e, S32(max));       /* rax = the result      */
}

void emit_vsel32(Emit *e, unsigned a, unsigned b, unsigned c, uint32_t pc, uint32_t blk, size_t *efix, int *nefix)
{
    int avx = trine_simd_available();
    EB(e, 0x48,0x81,0xFA); e32(e, TRINE_MAX_OBJ / 4);                  /* cmp rdx, 16383        */
    check_or_trap(e, 0x86, TRAP_SPAN, pc, blk, efix, nefix);           /* jbe over              */
    EB(e, 0x48,0xC1,0xE2,2);                                            /* shl rdx, 2: 4n, both widths */
    ld_a(e, b); ld_to(e, 11, b + 1);
    emit_copy_ref(e, 0, pc, blk, efix, nefix);                          /* r9 = the source; rdx kept */
    ld_a(e, a);
    EB(e, 0x48,0x85,0xC0, 0x0F,0x84);                                   /* test rax, rax; jz: the count only */
    size_t cnt = e->n; e32(e, 0);
    ld_to(e, 11, a + 1);
    emit_copy_ref(e, 1, pc, blk, efix, nefix);                          /* rax = the destination; r9, rdx kept */
    EB(e, 0x49,0x8D,0x0C,0x11, 0x48,0x39,0xC8, 0x73);                   /* lea rcx,[r9+rdx]; cmp rax, rcx; jae */
    size_t ok = e->n; e8(e, 0);
    EB(e, 0x48,0x8D,0x0C,0x10, 0x49,0x39,0xC9);                         /* lea rcx,[rax+rdx]; cmp r9, rcx */
    check_or_trap(e, 0x83, TRAP_VERB_ALIAS, pc, blk, efix, nefix);     /* jae over: apart       */
    patch8(e, ok);
    patch_here(e, cnt);
    ld_to(e, 8, c + 1); ld_to(e, 11, c + 2);                            /* r8 = lo, r11 = hi     */
#ifdef TRINE_JIT_CTL_S32_CLAMP      /* CONTROL ONLY when defined: the bounds cut to 32 bits, not clamped */
    EB(e, 0x4D,0x63,0xC0, 0x4D,0x63,0xDB);                              /* movsxd r8, r8d; movsxd r11, r11d */
#endif
    ebs(e, S32(sel));                                                   /* r10 = the count, rdx = 4 x it */
}

void emit_vi2f(Emit *e, unsigned a, unsigned b, uint32_t pc, uint32_t blk, size_t *efix, int *nefix)
{
    int avx = trine_simd_available();
    EB(e, 0x48,0x81,0xFA); e32(e, TRINE_MAX_OBJ / 8);                  /* cmp rdx, 8191         */
    check_or_trap(e, 0x86, TRAP_SPAN, pc, blk, efix, nefix);           /* jbe over              */
    EB(e, 0x48,0xC1,0xE2,2);                                            /* shl rdx, 2: the source's 4n */
    ld_a(e, b); ld_to(e, 11, b + 1);
    emit_copy_ref(e, 0, pc, blk, efix, nefix);                          /* r9 = the source; rdx kept */
    EB(e, 0x48,0xD1,0xE2);                                              /* shl rdx, 1: the destination's 8n */
    ld_a(e, a); ld_to(e, 11, a + 1);
    emit_copy_ref(e, 1, pc, blk, efix, nefix);                          /* rax = the destination; r9, rdx kept */
    EB(e, 0x48,0xD1,0xEA);                                              /* shr rdx, 1: 4n        */
#ifndef TRINE_JIT_CTL_S32_ALIAS     /* CONTROL ONLY when defined: the destination may lie over its source */
    EB(e, 0x49,0x8D,0x0C,0x11, 0x48,0x39,0xC8, 0x73);                   /* lea rcx,[r9+rdx]; cmp rax, rcx; jae */
    size_t ok = e->n; e8(e, 0);
    EB(e, 0x48,0x8D,0x0C,0x50, 0x49,0x39,0xC9);                         /* lea rcx,[rax+2rdx]; cmp r9, rcx */
    check_or_trap(e, 0x83, TRAP_VERB_ALIAS, pc, blk, efix, nefix);     /* jae over: apart       */
    patch8(e, ok);
#endif
    ebs(e, S32(i2f));                                                   /* rax = the destination, rdx = 8n */
}

#endif
