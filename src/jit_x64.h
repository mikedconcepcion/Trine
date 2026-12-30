/* The JIT's own header: what its files share. It is not installed, and nothing outside the JIT includes it. */
#ifndef TRINE_JIT_X64_H
#define TRINE_JIT_X64_H

#include "trine_int.h"
#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#ifdef TRINE_TEST_ALLOC_FAIL       /* tests/test_nomem.c ONLY: the n-th allocation of the compiler from
                                    * now fails (0: none); every one is counted. jit.c holds the two. */
extern long trine_test_alloc_fail, trine_test_alloc_seen;
int trine_test_alloc_no(void);
#define malloc(n)     (trine_test_alloc_no() ? NULL : malloc(n))
#define calloc(a, b)  (trine_test_alloc_no() ? NULL : calloc(a, b))
#define realloc(p, n) (trine_test_alloc_no() ? NULL : realloc(p, n))
#endif

#if defined(__x86_64__) || defined(_M_X64)
#define TJIT_X64 1
#endif

/* Stage 1 is the straight encoder: no planner, cache, loop registers or twins. */
#ifdef TRINE_JIT_STAGE
#if TRINE_JIT_STAGE < 11
#define TRINE_JIT_NO_REGALLOC 1
#endif
#if TRINE_JIT_STAGE < 12
#define TRINE_JIT_RA71 1
#endif
#if TRINE_JIT_STAGE < 10               /* stage 10: the twins */
#define TRINE_JIT_NO_TWIN 1
#endif
#if TRINE_JIT_STAGE < 9                /* stage 9: the door cost */
#define TRINE_JIT_NO_DOORCOST 1
#endif
#if TRINE_JIT_STAGE < 13               /* stage 13: the XMM homes; then no switch is left */
#define TRINE_JIT_NO_XMM 1
#endif
#if TRINE_JIT_STAGE < 8                /* stage 8: the re-guard */
#define TRINE_JIT_NO_REGUARD 1
#endif
#if TRINE_JIT_STAGE < 2                /* stage 2: a branch out of its region takes the chain */
#define TRINE_JIT_NO_BRANCH_CHAIN 1
#endif
#if TRINE_JIT_STAGE < 7
#define JIT_NCACHE 0
#endif
#endif

#ifdef TJIT_X64

/* The helpers below were plain statics in one file, and stay so: each file inlines one where the compiler did
 * before (an `inline` here inlined e32 and writes_reg into every caller: 17 KB more engine). A file that does
 * not call one must not warn about it. */
#define JX_HELPER __attribute__((unused))

#define exit_to             trine_jx_exit_to
#define emit_chain          trine_jx_emit_chain
#define branch_out          trine_jx_branch_out
#define emit_prologue       trine_jx_emit_prologue
#define prologue_len        trine_jx_prologue_len
#define budget_check        trine_jx_budget_check
#define bfix_put            trine_jx_bfix_put
#define cfix_put            trine_jx_cfix_put
#define cold_put            trine_jx_cold_put
#define budget_exits        trine_jx_budget_exits
#define check_or_trap       trine_jx_check_or_trap
#define trap_block          trine_jx_trap_block
#define patch_here          trine_jx_patch_here
#define trap_exits          trine_jx_trap_exits
#define stop_at             trine_jx_stop_at
#define bail_to             trine_jx_bail_to
#define emit_deref_s        trine_jx_emit_deref_s
#define emit_deref          trine_jx_emit_deref
#define emit_copy_ref       trine_jx_emit_copy_ref
#define emit_alloca         trine_jx_emit_alloca
#define emit_reset          trine_jx_emit_reset
#define emit_allocp         trine_jx_emit_allocp
#define emit_free           trine_jx_emit_free
#define emit_span           trine_jx_emit_span
#define emit_vdot           trine_jx_emit_vdot
#define emit_vsel           trine_jx_emit_vsel
#define emit_vgroup         trine_jx_emit_vgroup
#define emit_vdotn          trine_jx_emit_vdotn
#define emit_span32         trine_jx_emit_span32
#define emit_vsel32         trine_jx_emit_vsel32
#define emit_vi2f           trine_jx_emit_vi2f
#define emit_vmap           trine_jx_emit_vmap
#define emit_xbound         trine_jx_emit_xbound
#define emit_xbound_hoisted trine_jx_emit_xbound_hoisted
#define cache_ld            trine_jx_cache_ld
#define cache_st            trine_jx_cache_st
#define cache_ldx           trine_jx_cache_ldx
#define cache_stx           trine_jx_cache_stx
#define r9_ld               trine_jx_r9_ld
#define r9_st               trine_jx_r9_st
#define emit_guard_set      trine_jx_emit_guard_set
#define emit_restore        trine_jx_emit_restore
#define ra_reload           trine_jx_ra_reload
#define store_check         trine_jx_store_check
#define copy_check          trine_jx_copy_check
#define emit_region         trine_jx_emit_region
#define plan_region         trine_jx_plan_region

/* ---- encoder ----------------------------------------------------------- */

/* an innermost loop's guest registers in machine registers. m[r] is the x86 register holding
 * guest register r inside the loop (-1: it stays in the register file); `live` has a bit for each allocated
 * register (loaded on the way in), `dirty` for each one the loop writes (stored back on every way out). */
/* x[r] is the XMM register (6-15) that is guest register r's HOME in the loop, a copy kept in step with the
 * file: every write of r writes the file too (write-through), so a way out writes nothing back; `xlive` has a bit
 * for each, loaded on the way in. A guest register has a machine register or a home, never both. */
typedef struct { int8_t m[TRINE_NREG]; uint64_t live, dirty; uint32_t head, end; int8_t x[TRINE_NREG]; uint64_t xlive; }
    RegMap;

/* a failed check's trap block, emitted after its region. `ra` is the loop it sits in, if any. */
typedef struct { size_t at; uint32_t pc, blk, code; const RegMap *ra; uint8_t lent; } TrapCold;
/* a region check whose failure first asks whether the bytes are lent (TrapCold.lent) */
#define LENT_READ  1u
#define LENT_WRITE 2u
#define LENT_COPY  4u    /* copy's registers: the length in rcx, the scratch r8 (else r8 and r9) */

/* `ra`: the allocated loop being emitted, or NULL. Every guest register access goes through it. */
/* a region's TWIN (jit.c says why). While an Emit carries a TwinFix, a guard that fails and would leave at a
 * door of the region [lo,hi) jumps instead to that door in the twin, which is emitted later: the jump's place
 * and its pc are kept here for the driver to aim. `door` is the driver's is_target. */
typedef struct { size_t *at; uint32_t *pc; int n, cap; uint32_t lo, hi; const uint8_t *door; uint8_t *mark;
                 int lim; } TwinFix;      /* cap is the room the list has now, lim the most it may hold */
/* `tw`: the region's failure jumps, or NULL (every failure leaves for the interpreter). `nohoist`: emit a twin, with
 * no cache slots. */
/* `place`, when set, takes a paged region's start and its five later parts' starts (emit_region). */
typedef struct { uint8_t *b; size_t n, cap; TrapCold *tc; int ntc, tccap; const RegMap *ra;
                 TwinFix *tw; int nohoist;
                 size_t efcap; int over;            /* the exits' list's size; 1 once it was full */
                 int jcap;                          /* the most jumps inside the region (jfix_room) */
                 size_t *place; } Emit;
/* a PAGED region, one of JIT_PAGED_WORDS instructions or more, starts at a multiple of 4,096 bytes in the
 * code, and so does each part it emits after its body: the budget exits, the checks' blocks, the rets' rare
 * halves, the epilogue with the chain, the entry stubs. Its twin likewise. The filling is int3. */
#define JIT_PAGED_WORDS 1024u
#define JIT_PAGE(e) do { while ((e)->n & 4095) { if ((e)->n < (e)->cap) (e)->b[(e)->n] = 0xCC; (e)->n++; } } while (0)
/* PROF_END returns to the last 'P', 'B', 'X' or 'S'. */
#ifdef TRINE_JIT_PROF
void jit_prof_mark(const Emit *e, uint32_t pc, int kind);
void jit_prof_end(const Emit *e);
#define PROF_MARK(E, PC, K) jit_prof_mark((E), (PC), (K))
#define PROF_END(E) jit_prof_end(E)
#else
#define PROF_MARK(E, PC, K) ((void)0)
#define PROF_END(E) ((void)0)
#endif
/* Counter 0: a hoisted fixed access; 1: a hoisted indexed one; 2: a guard's run; 3 + 6 kind + 2 loop + repeat:
 * an unhoisted one. TRINE_JIT_COUNT_WEB (with it, never without): what three would-be plans of the slots would
 * do (jit_web.h), on the code generated as today. Counter 33 + plan: an access the plan would serve from a
 * slot; 36 + plan: a guard it would run. Plans 0, 1, 2 are jit_web.h's A, B, C; its D, added later, has 39 and
 * 40. 41, 42, 43: plan B's guards again, by where they run: at a door, at a pre-header, after a write. 44, 45:
 * an access whose liveness check jit_web.h's E1, E2 would skip; 46: one E2 skips at a site plan B's slots do
 * not serve. */
/* The compiler written in Trine does not know the switch. */
#define WEB_NPLAN 4
#define WEB_SERVED(V) ((V) < 3 ? 33 + (V) : 39)
#define WEB_GUARD(V)  ((V) < 3 ? 36 + (V) : 40)
#if defined(TRINE_JIT_COUNT_WEB) && !defined(TRINE_JIT_COUNT_LIFE)
#error "TRINE_JIT_COUNT_WEB needs TRINE_JIT_COUNT_LIFE"
#endif
#ifdef TRINE_JIT_COUNT_LIFE
#define LIFE_NCOUNT 47
void jit_life_count(Emit *e, int k);
#define LIFE_COUNT(E, K) jit_life_count((E), (K))
#else
#define LIFE_COUNT(E, K) ((void)0)
#endif

static JX_HELPER void e8 (Emit *e, unsigned v) { if (e->n < e->cap) e->b[e->n] = (uint8_t)v; e->n++; }
static JX_HELPER void e32(Emit *e, uint32_t v) { e8(e,v); e8(e,v>>8); e8(e,v>>16); e8(e,v>>24); }
static JX_HELPER void e64(Emit *e, uint64_t v) { e32(e,(uint32_t)v); e32(e,(uint32_t)(v>>32)); }
/* a fixed run of bytes. Each e8() compiles to ~50 bytes of engine, so copy's ~120-byte template written
 * as e8() calls cost 6 KB; as constant arrays it costs a fraction of that. */
static JX_HELPER void ebs(Emit *e, const uint8_t *s, size_t n) { for (size_t k = 0; k < n; k++) e8(e, s[k]); }
#define EB(e, ...) ebs((e), (const uint8_t[]){ __VA_ARGS__ }, sizeof((const uint8_t[]){ __VA_ARGS__ }))

#define RBX_DISP(r) ((uint32_t)((r) * 8u))

/* x86 register numbers: rax 0, rcx 1, rdx 2, rbp 5, r8-r15 8-15. */
static JX_HELPER int ra_of(const Emit *e, unsigned r) { return e->ra ? e->ra->m[r] : -1; }
/* guest register r's XMM home in the loop being emitted, or -1 */
static JX_HELPER int xa_of(const Emit *e, unsigned r) { return e->ra && (e->ra->xlive >> r & 1u) ? e->ra->x[r] : -1; }
/* An SSE instruction between registers: [pfx] [REX] 0F op /r, reg and rm 0-15 (xmm or general), w for REX.W */
static JX_HELPER void sse_rr(Emit *e, unsigned pfx, unsigned w, unsigned op, unsigned reg, unsigned rm)
{
    unsigned rex = (w ? 8u : 0u) | (reg >= 8 ? 4u : 0u) | (rm >= 8 ? 1u : 0u);
    if (pfx) e8(e, pfx);
    if (rex) e8(e, 0x40 | rex);
    e8(e,0x0F); e8(e,op); e8(e,0xC0 | (reg & 7u) << 3 | (rm & 7u));
}
/* ... with guest register r's place in the file: [pfx] [REX] 0F op /r [rbx+disp32] */
static JX_HELPER void sse_rm(Emit *e, unsigned pfx, unsigned op, unsigned reg, unsigned r)
{
    if (pfx) e8(e, pfx);
    if (reg >= 8) e8(e, 0x44);
    e8(e,0x0F); e8(e,op); e8(e,0x83 | (reg & 7u) << 3); e32(e,RBX_DISP(r));
}
#define XMOVQ_TO_GPR(e, g, x)  sse_rr((e), 0x66, 1, 0x7E, (x), (g))   /* movq g, xmmX           */
#define XMOVQ_TO_XMM(e, x, g)  sse_rr((e), 0x66, 1, 0x6E, (x), (g))   /* movq xmmX, g           */
#define XLOAD(e, x, r)         sse_rm((e), 0xF3, 0x7E, (x), (r))      /* movq xmmX, [rbx+8r]    */
#define XSTORE(e, x, r)        sse_rm((e), 0xF2, 0x11, (x), (r))      /* movsd [rbx+8r], xmmX   */
#define XMOVAPS(e, d, s)       sse_rr((e), 0, 0, 0x28, (d), (s))      /* movaps xmmD, xmmS      */
/* Win64 gives xmm6-xmm15 to the caller. A float build's entry reserves 176 bytes below its pushes: [rsp] the
 * number n of them saved so far, 0 at entry; [rsp+16+16i] xmm(6+i)'s slot. Homes are given from xmm6 up, so
 * the door of a loop with k homes saves xmm(6+n)..xmm(5+k) and sets n = k (a register saved earlier now holds
 * another loop's home and is not saved twice); the exit restores the first n. Every stub's prologue is the
 * same, so a chain into another stub keeps the frame. */
#if defined(TRINE_FLOAT) && defined(_WIN32) && !defined(TRINE_JIT_NO_REGALLOC) && !defined(TRINE_JIT_NO_XMM)
#define JIT_XMM_SAVE 1
/* movups [rsp+16+16i], xmm(6+i)  or  movups xmm(6+i), [rsp+16+16i] */
static JX_HELPER void xmm_slot(Emit *e, unsigned i, int load)
{
    unsigned x = 6 + i, d = 16 + 16 * i;
    if (x >= 8) e8(e, 0x44);
    e8(e,0x0F); e8(e, load ? 0x10 : 0x11);
    if (d < 128) { e8(e, 0x44 | (x & 7u) << 3); e8(e,0x24); e8(e,d); }
    else         { e8(e, 0x84 | (x & 7u) << 3); e8(e,0x24); e32(e,d); }
}
static JX_HELPER void xmm_enter(Emit *e)
{
    EB(e, 0x48,0x81,0xEC,0xB0,0x00,0x00,0x00,          /* sub rsp, 176          */
          0xC6,0x04,0x24,0x00);                        /* mov byte [rsp], 0     */
}
/* a door of a loop with k homes; flags are dead between instructions */
static JX_HELPER void xmm_door(Emit *e, unsigned k)
{
#ifndef TRINE_JIT_CTL_XMM_NOSAVE   /* CONTROL ONLY when defined: the caller's registers are not saved */
    EB(e, 0x80,0x3C,0x24,(uint8_t)k, 0x0F,0x83);       /* cmp byte [rsp], k; jae done */
    size_t done = e->n; e32(e, 0);
    for (unsigned i = 0; i < k; i++) {                 /* saved already when n > i */
        EB(e, 0x80,0x3C,0x24,(uint8_t)i, 0x77);        /* cmp byte [rsp], i; ja +len */
        size_t at = e->n; e8(e, 0);
        xmm_slot(e, i, 0);
        if (e->n <= e->cap) e->b[at] = (uint8_t)(e->n - at - 1);
    }
    EB(e, 0xC6,0x04,0x24,(uint8_t)k);                  /* mov byte [rsp], k     */
    if (e->n <= e->cap) { int32_t rel = (int32_t)(e->n - (done + 4)); memcpy(e->b + done, &rel, 4); }
#else
    (void)e; (void)k;
#endif
}
/* the epilogue: eax is the answer, rcx free */
static JX_HELPER void xmm_exit(Emit *e)
{
    size_t jd[10];
    for (unsigned i = 0; i < 10; i++) {                /* restored while i < n */
        EB(e, 0x80,0x3C,0x24,(uint8_t)i, 0x0F,0x86);   /* cmp byte [rsp], i; jbe done */
        jd[i] = e->n; e32(e, 0);
        xmm_slot(e, i, 1);
    }
    for (unsigned i = 0; i < 10; i++)
        if (e->n <= e->cap) { int32_t rel = (int32_t)(e->n - (jd[i] + 4)); memcpy(e->b + jd[i], &rel, 4); }
    EB(e, 0x48,0x81,0xC4,0xB0,0x00,0x00,0x00);         /* add rsp, 176          */
}
#endif
/* mov dst, [rbx+disp]  and  mov [rbx+disp], src: the register file */
static JX_HELPER void ld_file(Emit *e, unsigned dst, unsigned r)
{ e8(e,0x48 | (dst >= 8 ? 4u : 0u)); e8(e,0x8B); e8(e,0x83 | (dst & 7u) << 3); e32(e,RBX_DISP(r)); }
static JX_HELPER void st_file(Emit *e, unsigned src, unsigned r)
{ e8(e,0x48 | (src >= 8 ? 4u : 0u)); e8(e,0x89); e8(e,0x83 | (src & 7u) << 3); e32(e,RBX_DISP(r)); }
/* mov dst, src */
static JX_HELPER void mov_rr(Emit *e, unsigned dst, unsigned src)
{
    if (dst == src) return;
    e8(e,0x48 | (src >= 8 ? 4u : 0u) | (dst >= 8 ? 1u : 0u)); e8(e,0x89); e8(e,0xC0 | (src & 7u) << 3 | (dst & 7u));
}
/* guest register r into machine register dst, and back */
/* a homed register is read from its home, and written to the file and then the home */
static JX_HELPER void ld_to(Emit *e, unsigned dst, unsigned r)
{
    int m = ra_of(e, r);
    if (m >= 0) mov_rr(e, dst, (unsigned)m);
    else if ((m = xa_of(e, r)) >= 0) XMOVQ_TO_GPR(e, dst, (unsigned)m);
    else ld_file(e, dst, r);
}
static JX_HELPER void st_from(Emit *e, unsigned src, unsigned r)
{
    int m = ra_of(e, r);
    if (m >= 0) { mov_rr(e, (unsigned)m, src); return; }
    st_file(e, src, r);
#ifndef TRINE_JIT_CTL_XMM_NOSYNC   /* CONTROL ONLY when defined: an integer write leaves the home stale */
    if ((m = xa_of(e, r)) >= 0) XMOVQ_TO_XMM(e, (unsigned)m, src);
#endif
}

/* mov rax, rA */
static JX_HELPER void ld_a(Emit *e, unsigned r) { ld_to(e, 0, r); }
/* mov rA, rax */
static JX_HELPER void st_a(Emit *e, unsigned r) { st_from(e, 0, r); }
/* mov rcx, rA */
static JX_HELPER void ld_c(Emit *e, unsigned r) { ld_to(e, 1, r); }
/* <op> rax, rA  (the r64, r/m64 form: add 03, sub 2B, and 23, or 0B, xor 33, cmp 3B) */
static JX_HELPER void alu_a(Emit *e, unsigned opc, unsigned r)
{
    int m = ra_of(e, r);
    if (m >= 0) { e8(e,0x48 | (m >= 8 ? 1u : 0u)); e8(e,opc); e8(e,0xC0 | ((unsigned)m & 7u)); }
    else        { e8(e,0x48); e8(e,opc); e8(e,0x83); e32(e,RBX_DISP(r)); }
}
/* imul rax, rA */
static JX_HELPER void imul_a(Emit *e, unsigned r)
{
    int m = ra_of(e, r);
    if (m >= 0) { e8(e,0x48 | (m >= 8 ? 1u : 0u)); e8(e,0x0F); e8(e,0xAF); e8(e,0xC0 | ((unsigned)m & 7u)); }
    else        { e8(e,0x48); e8(e,0x0F); e8(e,0xAF); e8(e,0x83); e32(e,RBX_DISP(r)); }
}
/* An allocated loop's way in (every allocated register from the file) and way out (every one it writes, back). */
static JX_HELPER void ra_load(Emit *e, const RegMap *m)
{
    for (unsigned r = 0; r < TRINE_NREG; r++)
        if (m->live >> r & 1u) ld_file(e, (unsigned)m->m[r], r);
#ifdef JIT_XMM_SAVE
    if (m->xlive) xmm_door(e, (unsigned)__builtin_popcountll(m->xlive));   /* the caller's, first */
#endif
#ifndef TRINE_JIT_CTL_XMM_NOLOAD     /* CONTROL ONLY when defined: the way in does not load the homes */
    for (unsigned r = 0; r < TRINE_NREG; r++)                       /* the homes */
        if (m->xlive >> r & 1u) XLOAD(e, (unsigned)m->x[r], r);
#endif
}
static JX_HELPER void ra_flush(Emit *e, const RegMap *m)
{
    if (!m) return;
    for (unsigned r = 0; r < TRINE_NREG; r++)
        if (m->dirty >> r & 1u) st_file(e, (unsigned)m->m[r], r);
}
/* movabs rax, imm64 */
static JX_HELPER void movabs_a(Emit *e, uint64_t v) { e8(e,0x48); e8(e,0xB8); e64(e,v); }
/* the constant of `li` and `ldc` in the shortest form that makes it. 0 to 2^32-1: mov eax, imm32 (the
 * processor clears the upper half); -2^31 to -1: mov rax, imm32 sign-extended; any other: movabs. The same value in
 * rax each way. TRINE_JIT_CTL_LI_ZEXT is the control that must fail: a negative constant in the 5-byte form. */
static JX_HELPER void li_a(Emit *e, uint64_t v)
{
    int neg32 = (int64_t)v < 0 && (int64_t)v >= INT32_MIN;
#ifdef TRINE_JIT_CTL_LI_ZEXT
    if (neg32) { e8(e,0xB8); e32(e,(uint32_t)v); return; }
#endif
    if (v <= 0xFFFFFFFFu) { e8(e,0xB8); e32(e,(uint32_t)v); }                      /* mov eax, imm32  */
    else if (neg32)       { e8(e,0x48); e8(e,0xC7); e8(e,0xC0); e32(e,(uint32_t)v); } /* mov rax, simm32 */
    else                  movabs_a(e, v);
}

#ifdef TRINE_FLOAT
/* guest register r into xmm0 (x 0) or xmm1 (x 1), through rax: movq xmmX, rax */
static JX_HELPER void ld_xmm(Emit *e, unsigned x, unsigned r)
{ ld_a(e, r); e8(e,0x66); e8(e,0x48); e8(e,0x0F); e8(e,0x6E); e8(e,0xC0 | x << 3); }
/* rax = xmm0's bits, a NaN replaced by the canonical one, where interp.c's bits_of replaces it */
static JX_HELPER void canon_d(Emit *e)
{
    EB(e, 0x66,0x48,0x0F,0x7E,0xC0);                /* movq rax, xmm0     */
#ifndef TRINE_JIT_CTL_FNAN      /* CONTROL ONLY when defined: the hardware's NaN kept */
    EB(e, 0x66,0x0F,0x2E,0xC0,                      /* ucomisd xmm0, xmm0 */
          0x7B,0x0A);                               /* jnp +10            */
    movabs_a(e, UINT64_C(0x7FF8000000000000));      /* the canonical NaN  */
#endif
}
/* the XMM register holding guest r for a float template: its home, or xmm `x` (0 or 1) loaded through rax */
static JX_HELPER unsigned fx_src(Emit *e, unsigned x, unsigned r)
{
    int h = xa_of(e, r);
    if (h >= 0) return (unsigned)h;
    ld_xmm(e, x, r);
    return x;
}
/* xmm0 into guest register a with a home: the home, and the file (write-through) */
static JX_HELPER void fx_put(Emit *e, unsigned a)
{
    XMOVAPS(e, (unsigned)xa_of(e, a), 0);
#ifndef TRINE_JIT_CTL_XMM_NOWT   /* CONTROL ONLY when defined: the file is not written */
    XSTORE(e, 0, a);
#endif
}
/* xmm0, a double result, into guest register a: a NaN replaced by the canonical one, as canon_d does in rax */
static JX_HELPER void fx_res(Emit *e, unsigned a)
{
    if (xa_of(e, a) < 0) { canon_d(e); st_a(e, a); return; }
#ifndef TRINE_JIT_CTL_FNAN
    EB(e, 0x66,0x0F,0x2E,0xC0,                      /* ucomisd xmm0, xmm0 */
          0x7B,0x0F);                               /* jnp +15            */
    movabs_a(e, UINT64_C(0x7FF8000000000000));      /* the canonical NaN  */
    EB(e, 0x66,0x48,0x0F,0x6E,0xC0);                /* movq xmm0, rax     */
#endif
    fx_put(e, a);
}
#endif

/* The exact step count for a basic block, accumulated in R15.
 *
 * The first version did `add qword [rsi], k` — a memory read-modify-write once per block, serialising on the
 * same address every iteration through store-to-load forwarding. Accumulating in a register and storing once
 * at region exit is the same arithmetic without the dependent memory chain.
 *
 * NOTE it still writes flags, so it must be emitted BEFORE a test, never
 * between the test and its branch — see OP_JZ/OP_JNZ. */
static JX_HELPER void add_steps(Emit *e, uint32_t k)
{
#ifdef TRINE_JIT_NO_STEPS
    /* Never shipped — without it the step count is wrong and the conformance suite fails, which is the point. */
    (void)e; (void)k; return;
#else
    if (!k) return;
    /* a count of 1 to 127 as a sign-extended byte. TRINE_JIT_CTL_STEPS_IMM8 is the control that must
     * fail: 128 to 255 that way too, which the processor reads as negative. */
#ifdef TRINE_JIT_CTL_STEPS_IMM8
    if (k < 256) { e8(e,0x49); e8(e,0x83); e8(e,0xC7); e8(e,(uint8_t)k); return; }
#endif
    if (k < 128) { e8(e,0x49); e8(e,0x83); e8(e,0xC7); e8(e,(uint8_t)k); return; }   /* add r15, imm8 */
    e8(e,0x49); e8(e,0x81); e8(e,0xC7); e32(e,k);   /* add r15, imm32     */
#endif
}

/* a branch inside the image: the driver, the exits and plan_region ask */
static JX_HELPER int is_branch(uint8_t op)
{ return op == OP_JMP || op == OP_JZ || op == OP_JNZ; }

/* ---- the context's layout (TrineJitCtx), read by generated code; jit_mem.c's templates say more ---- */
#define JC_MEM   0
#define JC_LIMIT 8
#define JC_EPOCH 16
#define JC_TRAP  24
#define JC_ARG   28
#define JC_CSP    32
#define JC_CSTACK 40
#define JC_ENTRY  48
#define JC_CODE   56
#define JC_SAVE   64
#define JC_DREF   72
#define JC_LENT_END 88
#define JC_LDELTA   96
#define JC_LENT_WEND 104
#define JC_STOP   80     /* TrineJitCtx.stop */
#define JC_ARENA  112    /* TrineJitCtx.arena */
#define JC_DEPTH  120    /* TrineJitCtx.depth */

/* Generated code reads these layouts; a struct edit that moved them would
 * corrupt the save area silently, so it fails to compile instead. */
_Static_assert(offsetof(TrineJitCtx, csp)  == JC_CSP,  "ctx layout");
_Static_assert(offsetof(TrineJitCtx, save) == JC_SAVE, "ctx layout");
_Static_assert(offsetof(TrineJitCtx, dref) == JC_DREF, "ctx layout");
_Static_assert(offsetof(TrineJitCtx, stop) == JC_STOP, "ctx layout");
_Static_assert(offsetof(TrineJitCtx, lent_end) == JC_LENT_END, "ctx layout");
_Static_assert(offsetof(TrineJitCtx, lent_delta) == JC_LDELTA, "ctx layout");
_Static_assert(offsetof(TrineJitCtx, lent_wend) == JC_LENT_WEND, "ctx layout");
_Static_assert(offsetof(TrineJitCtx, arena) == JC_ARENA, "ctx layout");
_Static_assert(offsetof(TrineJitCtx, depth) == JC_DEPTH, "ctx layout");
_Static_assert(offsetof(TrineMem, pool_cur) == offsetof(TrineMem, arena_cur) + 4, "arena words");
_Static_assert(offsetof(TrineMem, arena_hi) == offsetof(TrineMem, arena_cur) + 8, "arena words");
_Static_assert(offsetof(TrineMem, epoch) + 4 == offsetof(TrineMem, arena_cur) + 16, "arena words");
_Static_assert(offsetof(TrineMem, resets) == offsetof(TrineMem, arena_cur) + 24, "arena words");
_Static_assert(offsetof(TrineMem, free_tail) == offsetof(TrineMem, arena_cur) + 32, "arena words");
_Static_assert(offsetof(TrineMem, n_mem) + 16 == offsetof(TrineMem, arena_cur), "arena words");
_Static_assert(offsetof(TrineSave, sp)    == 0,    "save layout");
_Static_assert(offsetof(TrineSave, val)   == 8,      "save layout");
_Static_assert(offsetof(TrineSave, range) == 131080, "save layout");   /* last, as long as the depth */
#define SAVE_VAL   8
#define SAVE_RANGE 131080

/* a jump to a place in the region, filled in once every place is known (bfix_put, jit_exit.c) */
typedef struct { size_t at; uint32_t target; int back; } Fix;
/* a budget check's out-of-line exit (budget_check, jit_exit.c) */
typedef struct { size_t at; uint32_t pc; const RegMap *ra; } Cold;
/* a ret's two rare halves, emitted after the region's exits: its halt (the jz's rel32), its restore
 * (the jnz's rel32 and where the restore jumps back to) */
typedef struct { size_t halt, cold, back; uint32_t pc; const RegMap *ra; } RetOut;

/* ---- hoisting (jit_mem.c says why and how): the cache slots ---- */
#ifndef JIT_NCACHE
#define JIT_NCACHE 3
#endif

typedef struct {
    unsigned reg;        /* guest register holding the reference            */
    uint32_t span;       /* widest offset+width used with it in the region  */
} CacheSlot;
/* WHERE each guard runs is a per-index map, not a field here, because one
 * register can qualify through SEVERAL loops — see the analysis in
 * emit_region. GS(r,i): emit r's guard at i's pre-header. GC(r,i): index i is
 * inside a range some guard for r covers. */

/* The register-offset forms at every width: the access width in bytes, or 0
 * for anything else; and whether the form is a load (its reference is `b`) or
 * a store (its reference is `a`). One place, so the hoist analysis, the loop
 * pass and the emitter cannot disagree about which ops these are. */
static JX_HELPER uint32_t x_width(uint8_t op)
{
    switch (op) {
    case OP_LDX:   case OP_STX:   return 8;
    case OP_LDX8:  case OP_STX8:  return 1;
    case OP_LDX16: case OP_STX16: return 2;
    case OP_LDX32: case OP_STX32: return 4;
    default:                      return 0;
    }
}
static JX_HELPER int x_load(uint8_t op)
{ return op == OP_LDX || op == OP_LDX8 || op == OP_LDX16 || op == OP_LDX32; }
/* does w dereference register r as a reference? */
static JX_HELPER int uses_ref(uint32_t w, unsigned r)
{
    uint8_t op = T_OP(w);
    if (op == OP_LD64 || op == OP_LD8 || op == OP_LD16 || op == OP_LD32 || x_load(op)) return T_B(w) == r;
    if (op == OP_ST64 || op == OP_ST8 || op == OP_ST16 || op == OP_ST32 || x_width(op)) return T_A(w) == r;
    if (op == OP_COPY) return T_A(w) == r || T_B(w) == r;
    /* not vsel, as not the span reductions: it checks both references in full, and its rA may be 0 (the
     * count only). Counted as a use, a 0 written there was re-guarded as a reference, failed, and left compiled code. */
    return 0;
}
static JX_HELPER uint64_t ref_mask(uint32_t w)
{
    uint8_t op = T_OP(w);
    if (op == OP_LD64 || op == OP_LD8 || op == OP_LD16 || op == OP_LD32 || x_load(op)) return 1ull << T_B(w);
    if (op == OP_ST64 || op == OP_ST8 || op == OP_ST16 || op == OP_ST32 || x_width(op)) return 1ull << T_A(w);
    if (op == OP_COPY) return 1ull << T_A(w) | 1ull << T_B(w);
    return 0;
}
/* the stores a cached reference serves without a check of its own (st.64, stx): the guard must have
 * asked for writable memory. Narrow fixed stores and copy run the full check, lend included. */
static JX_HELPER int op_hstore(uint8_t op) { return op == OP_ST64 || (x_width(op) && !x_load(op)); }
/* After each of them the next pc's door guards run, and a reference whose header changed leaves for the
 * interpreter there. */
static JX_HELPER int guard_after(uint8_t op)
{
    if (op == OP_RESET || op == OP_FREE) return 1;
#ifndef TRINE_JIT_CTL_ALLOC_NOGUARD
    if (op == OP_ALLOCA || op == OP_ALLOCP) return 1;
#endif
    return 0;
}
/* after these, control reaches a door that checks for itself (a return point's, through the chain; a
 * same-region callee's, inline at the call), or leaves for good (halt, trap), so a path from a door ends here. */
static JX_HELPER int guard_end(uint8_t op)
{
    return op == OP_CALL || op == OP_CALLX || op == OP_TAIL || op == OP_TAILX || op == OP_RET || op == OP_HALT
        || op == OP_TRAP || op == OP_HOST               /* a host comes back through its pc + 1's door */
        || guard_after(op);                             /* their door guards run after them */
}
/* the fixed-offset narrow forms' width (never hoisted: the hoisted form is 64-bit only). */
static JX_HELPER uint32_t f_width(uint8_t op)
{
    switch (op) {
    case OP_LD8:  case OP_ST8:  return 1;
    case OP_LD16: case OP_ST16: return 2;
    case OP_LD32: case OP_ST32: return 4;
    default:                    return 0;
    }
}

/* Which guest register does an instruction WRITE?
 *   >= 0  that register
 *   -1    none
 *   -2    UNKNOWN — the caller must abandon hoisting for the whole region */
static JX_HELPER int writes_reg(uint32_t w)
{
    switch (T_OP(w)) {
    case OP_MOV: case OP_LI:  case OP_LDC: case OP_ADD: case OP_SUB:
    case OP_MUL: case OP_NEG: case OP_AND: case OP_OR:  case OP_XOR:
    case OP_NOT: case OP_SHL: case OP_SHR: case OP_SAR: case OP_ADDI:
    case OP_EQ:  case OP_NE:  case OP_LT:  case OP_LE:  case OP_GT:
    case OP_GE:  case OP_LD64: case OP_LDX: case OP_LTU: case OP_LEU: case OP_LDD:
    case OP_LDX8: case OP_LDX16: case OP_LDX32:
    case OP_DIV: case OP_MOD:
    case OP_LD8: case OP_LD16: case OP_LD32:
    case OP_RLEN: case OP_SLICE:
#ifdef TRINE_FLOAT
    case OP_FADD: case OP_FSUB: case OP_FMUL: case OP_FDIV: case OP_FNEG:
    case OP_I2F:  case OP_F2I:  case OP_FLT:  case OP_FLE:  case OP_FEQ:
    case OP_FSQRT: case OP_S2F: case OP_F2S:
#endif
        return (int)T_A(w);
    /* writes no register AND cannot change allocation state.
     * STX's `a` is the reference, `b` the value and `c` the index. */
    case OP_ST64: case OP_STX: case OP_JMP: case OP_JZ: case OP_JNZ:
    case OP_STX8: case OP_STX16: case OP_STX32:
    case OP_ST8: case OP_ST16: case OP_ST32:
    /* CALL and RET write no register themselves. What the CALLEE writes is
     * either in this region (and counted there) or elsewhere — and every
     * arrival after a call or ret goes through an entry stub, which re-runs
     * the guards for the door it lands on. See OP_CALL in emit_region. */
    case OP_CALL: case OP_RET:
    /* SAVE only reads registers. RET's restore WRITES them, but control then
     * leaves through the CHAIN and arrives through a stub, which re-guards. */
    case OP_SAVE:
    /* TAIL's restore writes registers too; it leaves through the CHAIN. */
    case OP_TAIL: case OP_CALLX: case OP_TAILX:
    /* trap and halt end the run; compiled code leaves at them (host too, back at a door). */
    case OP_TRAP: case OP_HALT: case OP_HOST:
        return -1;
    /* ahead writes no register and no memory */
    case OP_AHEAD:
        return -1;
    case OP_ALLOCA:
        return (int)T_A(w);
    /* reset writes no register and no memory; what it changes, the arena's epoch, cached references meet
     * at the guards after it (guard_end). Unknown (-2) turned caching off in every region that held one. */
    case OP_RESET:
        return -1;
    /* alloc.pool writes rA and memory no live genuine reference names (a reused block was freed, so every
     * reference to it is stale); free writes no register. Their header writes meet cached references at the guards
     * after them (guard_after; alloc.pool's). */
    case OP_ALLOCP:
        return (int)T_A(w);
    case OP_FREE:
        return -1;
    /* copy writes memory through rA (the store rule below), never a register. */
    case OP_COPY: case OP_VMAP64: case OP_VZIP64: case OP_VI2F32:   /* vi2f.i32 */
    case OP_VDOT2N:
        return -1;
    /* a span reduction writes rA and reads through rB without a cached base (it checks in full).
     * so does a dot product, through rB and rC; vdot2 writes rA + 1 as well (writes_reg2). */
    case OP_VSUM64: case OP_VMIN64: case OP_VMAX64: case OP_VMINF: case OP_VMAXF:
    case OP_VDOT: case OP_VDOTX: case OP_VDOT2: case OP_VDOT2X:
    case OP_VMIN32: case OP_VMAX32:
        return (int)T_A(w);
    /* vsel writes rC, and memory through rA as copy does (the store rule, jit_plan.c) */
    case OP_VSEL64: case OP_VSELF: case OP_VSEL32:
        return (int)T_C(w);
    /* vgroup writes rC and rA + 3 (writes_reg2), and memory through rA as vsel does */
    case OP_VGROUP:
        return (int)T_C(w);
    default:
        return -2;
    }
}
/* the ops that write a second register, vdot2's rA + 1 (and vgroup's rA + 3); -1 for every
 * other. jit_plan.c never caches such a register (it is not re-guarded after the write), so writes_reg's other users
 * need not know of it. */
static JX_HELPER int writes_reg2(uint32_t w)
{
    if (T_OP(w) == OP_VGROUP) return (int)T_A(w) + 3;
    return T_OP(w) == OP_VDOT2 || T_OP(w) == OP_VDOT2X ? (int)T_A(w) + 1 : -1;
}

/* the machine registers a template clobbers besides rax */
#define RA_RCX   (1u << 1)
#define RA_RDX   (1u << 2)
#define RA_DEREF ((1u << 1) | (1u << 2) | (1u << 8) | (1u << 9) | (1u << 10) | (1u << 11))
/* every register an allocated loop can hold a value in (rcx, rdx, rbp, r8-r14): what a call or ret overwrites */
#define RA_ALL   (RA_DEREF | (1u << 5) | (1u << 12) | (1u << 13) | (1u << 14))

/* The most exits one word of a region can add (emit_region's efix): every door can carry JIT_NCACHE guards of 4
 * bails each, and each guard up to 2 alias bails per other slot; the rest are a word's own exits, one of
 * them its copy of the chain. A region's twin failure jumps (TwinFix) are some of these.
 *
 * a word's own exits are 18, not 6. With 6, a build with no slots (-DJIT_NCACHE=0) wrote past the list on a
 * region dense in checks; the product's 36 a word was never passed. The appends are bounded besides
 * (efix_put). */
#ifdef TRINE_JIT_CTL_EXITS1     /* CONTROL ONLY when defined: a list any dense region fills */
#define JIT_EXITS_PER_WORD 1
#else
#define JIT_EXITS_PER_WORD (4 * JIT_NCACHE + 2 * JIT_NCACHE * JIT_NCACHE + 18)
#endif

/* a region's list of pending checks (check_or_trap), entries a word. The most one word makes is 22: vgroup.f64
 * makes 19 and vdot2n.f32x16 17, and three more each where the region caches three references. A full list marks the compile (e->over), as the exits' list does. src/jit/main.tasm sizes its own
 * the same. */
#ifdef TRINE_JIT_CTL_TC_OLD
#define JIT_TC_PER_WORD 16u
#else
#define JIT_TC_PER_WORD 24u
#endif

/* ---- jit_exit.c ---- */
void exit_to(Emit *e, uint32_t pc, size_t *fix, int *nfix);
void emit_chain(Emit *e, size_t *efix, int *nefix);
void branch_out(Emit *e, uint32_t pc, size_t *efix, int *nefix, size_t *cfix, int *ncfix);
void emit_prologue(Emit *e);
size_t prologue_len(void);
void bfix_put(Emit *e, Fix *bfix, int *nbfix, uint32_t target, int back);
void cfix_put(Emit *e, size_t *cfix, int *ncfix);
void cold_put(Emit *e, Cold *cold, int *ncold, uint32_t pc);
void budget_check(Emit *e, uint32_t len, uint32_t pc, Cold *cold, int *ncold);
void budget_exits(Emit *e, const Cold *cold, int ncold, size_t *efix, int *nefix);
void check_or_trap(Emit *e, unsigned cc_over, uint32_t code,
                          uint32_t pc, uint32_t blk, size_t *efix, int *nefix);
void trap_block(Emit *e, const TrapCold *t, uint32_t code, size_t *efix, int *nefix);
void bail_to(Emit *e, uint32_t pc, size_t *efix, int *nefix);
void patch_here(Emit *e, size_t at);
void trap_exits(Emit *e, size_t *efix, int *nefix);
void stop_at(Emit *e, uint32_t steps, uint32_t code, int has_arg, uint32_t arg, uint32_t pc, int flush,
             size_t *efix, int *nefix);

/* ---- jit_mem.c ---- */
void emit_deref_s(Emit *e, uint32_t width, int write, int spanned, uint32_t pc, uint32_t blk,
                         size_t *efix, int *nefix);
void emit_deref(Emit *e, uint32_t width, int write, uint32_t pc, uint32_t blk,
                       size_t *efix, int *nefix);
void emit_copy_ref(Emit *e, int out_rax, uint32_t pc, uint32_t blk, size_t *efix, int *nefix);
void emit_xbound(Emit *e, uint32_t width, uint32_t pc, uint32_t blk,
                        size_t *efix, int *nefix);
void emit_xbound_hoisted(Emit *e, unsigned ref, unsigned idx,
                                uint32_t width, uint32_t pc, uint32_t blk,
                                size_t *efix, int *nefix);
void cache_ld(Emit *e, int slot, uint32_t disp);
void cache_st(Emit *e, int slot, uint32_t disp);
void cache_ldx(Emit *e, int slot, uint32_t width);
void cache_stx(Emit *e, int slot, uint32_t width);
void r9_ld(Emit *e, uint32_t width);
void r9_st(Emit *e, uint32_t width);
void emit_guard_set(Emit *e, const CacheSlot *cache, int k, uint32_t live, uint32_t stored, uint32_t wneed,
                           uint32_t entry_pc, size_t *efix, int *nefix);
void emit_restore(Emit *e);
void emit_restore_hot(Emit *e, size_t *cold, size_t *back);
void emit_restore_cold(Emit *e, size_t cold, size_t back);
void ra_reload(Emit *e, const RegMap *m);
void store_check(Emit *e, uint32_t width, uint32_t live, uint32_t pc, uint32_t blk, size_t *efix, int *nefix);
void copy_check(Emit *e, uint32_t live, uint32_t pc, uint32_t blk, size_t *efix, int *nefix);

/* ---- jit_alloc.c ---- */
void emit_alloca(Emit *e, unsigned b, uint32_t pc, uint32_t blk, size_t *efix, int *nefix);
void emit_reset(Emit *e);
void emit_allocp(Emit *e, unsigned b, uint32_t pc, uint32_t blk, size_t *efix, int *nefix);
void emit_free(Emit *e, unsigned a, uint32_t pc, uint32_t blk, size_t *efix, int *nefix);

/* ---- jit_span.c ---- */
void emit_span(Emit *e, uint8_t op, unsigned b, uint32_t pc, uint32_t blk, size_t *efix, int *nefix);
void emit_vsel(Emit *e, uint8_t op, unsigned a, unsigned b, unsigned c, uint32_t pc, uint32_t blk,
               size_t *efix, int *nefix);
void emit_vmap(Emit *e, uint8_t op, unsigned a, unsigned b, unsigned c, uint32_t pc, uint32_t blk,
               size_t *efix, int *nefix);
void emit_span32(Emit *e, uint8_t op, unsigned b, uint32_t pc, uint32_t blk, size_t *efix, int *nefix);
void emit_vsel32(Emit *e, unsigned a, unsigned b, unsigned c, uint32_t pc, uint32_t blk, size_t *efix, int *nefix);
void emit_vi2f(Emit *e, unsigned a, unsigned b, uint32_t pc, uint32_t blk, size_t *efix, int *nefix);
#ifdef TRINE_FLOAT
void emit_vgroup(Emit *e, unsigned a, unsigned b, unsigned c, uint32_t pc, uint32_t blk, size_t *efix, int *nefix);
void emit_vdotn(Emit *e, unsigned a, unsigned b, unsigned c, uint32_t pc, uint32_t blk, size_t *efix, int *nefix);
void emit_vdot(Emit *e, uint8_t op, unsigned a, unsigned b, unsigned c, uint32_t pc, uint32_t blk,
               size_t *efix, int *nefix);
#endif

/* ---- jit_plan.c ---- */
typedef struct {
    uint32_t *loop_end;
    uint8_t  *gsite, *gcov, *need, *rgs, *slv;
    RegMap   *rmap;
    int32_t  *loop_of;
    RegMap   *rview;      /* the views instructions in allocated loops are emitted under (jit_plan.c) */
    int32_t  *view_of;    /*   one a word: its view in rview, or -1 */
    CacheSlot cache[JIT_NCACHE];
    int       ncache;
    int       slot_of[TRINE_NREG];
    uint32_t  stored;
#ifdef TRINE_JIT_COUNT_WEB    /* MEASUREMENT ONLY (jit_web.h): the would-be plans, or NULL */
    uint8_t  *wv;         /*   a register and word: the plans (a bit each) whose slot serves it there */
    uint8_t  *wg;         /*   a plan's guards at a word's door, at its pre-header, after it: 3 x WEB_NPLAN a word */
    uint64_t *we;         /*   two a word: the registers whose liveness check E1, E2 know there */
#endif
} RegionPlan;
void plan_region(const TrineImage *img, uint32_t lo, uint32_t hi, const uint8_t *is_target, RegionPlan *p,
                 int ncache_max);

/* ---- jit_emit.c ---- */

size_t emit_region(Emit *e, const TrineImage *img, uint32_t lo,
                          uint32_t hi, const uint8_t *is_target,
                          uint32_t *entry, size_t base);

#endif /* TJIT_X64 */
#endif /* TRINE_JIT_X64_H */
