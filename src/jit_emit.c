/* The JIT: emit_region, which emits one region from its plan (jit_plan.c). */
#include "jit_x64.h"
#include "jit_ahead.h"

#ifdef TJIT_X64

typedef struct { size_t at; uint32_t target; int back; } Fix;

#ifdef TRINE_JIT_COUNT_LIFE   /* MEASUREMENT ONLY (jit_x64.h says what) */
#include <inttypes.h>
#include <stdio.h>
static uint64_t life_count[LIFE_NCOUNT];
static void life_print(void)
{
    for (int k = 0; k < LIFE_NCOUNT; k++) fprintf(stderr, "life-count %d %" PRIu64 "\n", k, life_count[k]);
}
/* pushfq; push rax; mov rax, the counter; lock inc qword [rax]; pop rax; popfq: no register or flag changes */
void jit_life_count(Emit *e, int k)
{
    static volatile int once;
    if (!__sync_lock_test_and_set(&once, 1)) atexit(life_print);
    EB(e, 0x9C, 0x50); movabs_a(e, (uint64_t)(uintptr_t)&life_count[k]);
    EB(e, 0xF0,0x48,0xFF,0x00, 0x58, 0x9D);
}
static int life_kills(uint8_t op)   /* after it a reference checked before may be stale */
{
    return op == OP_FREE || op == OP_RESET || op == OP_CALL || op == OP_CALLX || op == OP_RET || op == OP_TAIL ||
           op == OP_TAILX || op == OP_HOST || op == OP_VOP;
}
#endif

/* Emit one region [lo,hi). Returns bytes written; fills entry offsets for the
 * head and for every branch target inside it. */
size_t emit_region(Emit *e, const TrineImage *img, uint32_t lo,
                          uint32_t hi, const uint8_t *is_target,
                          uint32_t *entry, size_t base)
{
    size_t start = e->n;
    size_t *lbl = calloc((size_t)(hi - lo) + 1, sizeof *lbl);
    /* A loop head needs TWO addresses: lbl_pre runs the pre-header guards,
     * lbl skips them. Backward edges (already inside the loop) target lbl;
     * fall-through, forward branches and entry stubs target lbl_pre. */
    size_t *lbl_pre = calloc((size_t)(hi - lo) + 1, sizeof *lbl_pre);
    Fix    *bfix = calloc((size_t)(hi - lo) + 1, sizeof *bfix);
    size_t  nefix_cap = (size_t)(hi - lo) * JIT_EXITS_PER_WORD + 64;      /* jit_x64.h */
    size_t *efix = calloc(nefix_cap, sizeof *efix);
    e->efcap = nefix_cap;                   /* efix_put (jit_exit.c) appends no further */
    int     nefix = 0;
    int     nbfix = 0;
    /* every compiled call and ret jumps to the region's CHAIN (under TRINE_JIT_ONE_CHAIN) */
    size_t *cfix = calloc((size_t)(hi - lo) + 1, sizeof *cfix);
    Cold   *cold = calloc(2 * (size_t)(hi - lo) + 1, sizeof *cold);
    int     ncold = 0;
    int     ncfix = 0;
    /* a door emitted in the body (its place + 1; 0: behind the body), and the rets' out-of-line halves */
    size_t *door = calloc((size_t)(hi - lo) + 1, sizeof *door);
    RetOut *rout = calloc((size_t)(hi - lo) + 1, sizeof *rout);
    int     nrout = 0;
    /* out-of-line trap blocks, at most 10 checks per word (ldx: 2 + 4; copy: 2 x 5) */
    e->tccap = (int)((hi - lo) * JIT_TC_PER_WORD + 8u);   /* jit_x64.h */
    e->tc = calloc((size_t)e->tccap, sizeof *e->tc);
    e->ntc = 0;
    if (!lbl || !lbl_pre || !bfix || !efix || !cfix || !cold || !door || !rout || !e->tc) {
        free(lbl); free(lbl_pre); free(bfix); free(efix); free(cfix); free(cold); free(door); free(rout);
        free(e->tc); e->tc = NULL;
        return 0;
    }

    /* the analysis (the hoisting, the loops, the guard sites, the slots and where each is needed, the
     * register plan) is plan_region's, in jit_plan.c. Its results keep the names the emitter has always used. */
    RegionPlan pl;
    plan_region(img, lo, hi, is_target, &pl, e->nohoist ? 0 : JIT_NCACHE);    /* a twin caches nothing */
    uint32_t  *loop_end = pl.loop_end;
    uint8_t   *gsite = pl.gsite, *gcov = pl.gcov, *need = pl.need, *rgs = pl.rgs, *slv = pl.slv;
    RegMap    *rmap = pl.rmap;
    int32_t   *loop_of = pl.loop_of;
    RegMap    *rview = pl.rview;
    int32_t   *view_of = pl.view_of;
    CacheSlot *cache = pl.cache;
    int        ncache = pl.ncache;
    int       *slot_of = pl.slot_of;
    uint32_t   stored = pl.stored;
#define GS(R,I) gsite[(size_t)(R) * (hi - lo) + ((I) - lo)]
#define GC(R,I) gcov [(size_t)(R) * (hi - lo) + ((I) - lo)]
#define NEED(K,I) (need ? (need[(I) - lo] >> (K) & 1u) : 1u)
#define WN(I) (need ? (uint32_t)(need[(I) - lo] >> 4) : 7u)
#define SLIVE(I) (slv ? (uint32_t)slv[(I) - lo] : 0u)
/* whether a write that resolves rA in full (a narrow fixed store, copy, vsel, vmap, vzip) is followed by
 * the store's check: always. Before, only when rA owned no slot. */
#ifndef TRINE_JIT_CTL_SLOT_NOCHECK
#define UNSLOTTED(A) 1
#else
#define UNSLOTTED(A) (slot_of[A] < 0)
#endif
#ifdef TRINE_JIT_COUNT_WEB   /* MEASUREMENT ONLY (jit_web.h): what the would-be plans would serve and run */
#define WEB_USE(R, I) do { for (int v_ = 0; pl.wv && v_ < WEB_NPLAN; v_++) \
        if (pl.wv[(size_t)(R) * (hi - lo) + ((I) - lo)] >> v_ & 1u) LIFE_COUNT(e, WEB_SERVED(v_)); } while (0)
#define WEB_GUARDS(KIND, I) do { for (int v_ = 0; pl.wg && v_ < WEB_NPLAN; v_++) \
        for (int c_ = pl.wg[(size_t)(WEB_NPLAN * (KIND) + v_) * (hi - lo) + ((I) - lo)]; c_ > 0; c_--) { \
            LIFE_COUNT(e, WEB_GUARD(v_)); if (v_ == 1) LIFE_COUNT(e, 41 + (KIND)); } } while (0)
#define WEB_SKIP(R, I) do { size_t wr_ = (size_t)((unsigned)(R) % TRINE_NREG), wo_ = (size_t)((I) - lo); \
        for (int v_ = 0; pl.we && v_ < 2; v_++) \
            if (pl.we[(size_t)v_ * (hi - lo) + wo_] >> wr_ & 1u) { \
                LIFE_COUNT(e, 44 + v_); \
                if (v_ == 1 && !(pl.wv && (pl.wv[wr_ * (hi - lo) + wo_] & 2u))) LIFE_COUNT(e, 46); } } while (0)
#else
#define WEB_USE(R, I) ((void)0)
#define WEB_GUARDS(KIND, I) ((void)0)
#define WEB_SKIP(R, I) ((void)0)
#endif
#ifdef TRINE_JIT_COUNT_LIFE   /* MEASUREMENT ONLY */
    /* lwr: per register, the writes before each word (a running sum); lkl: the words that could free, likewise;
     * lhd: the loops' heads; lseen: the registers checked since the last target with no write or free between */
    uint32_t  ln = hi - lo, nlh = 0;
    uint32_t *lwr = calloc(((size_t)ln + 1) * TRINE_NREG, sizeof *lwr), *lkl = calloc((size_t)ln + 1, sizeof *lkl);
    uint32_t *lhd = calloc((size_t)ln + 1, sizeof *lhd);
    uint64_t  lseen = 0;
    int       lok = lwr && lkl && lhd && loop_end;
    for (uint32_t j = 0; lok && j < ln; j++) {
        uint32_t wj = img->code[lo + j], *nx = lwr + ((size_t)j + 1) * TRINE_NREG;
        int d = writes_reg(wj), d2 = writes_reg2(wj);
        memcpy(nx, lwr + (size_t)j * TRINE_NREG, TRINE_NREG * sizeof *lwr);
        if (d >= 0) nx[(unsigned)d % TRINE_NREG]++;
        if (d2 >= 0) nx[(unsigned)d2 % TRINE_NREG]++;
        if (d == -2) for (unsigned r = 0; r < TRINE_NREG; r++) nx[r]++;
        lkl[j + 1] = lkl[j] + (life_kills(T_OP(wj)) || d == -2);
        if (loop_end[j]) lhd[nlh++] = lo + j;
    }
/* loop: 2 when a loop around word i neither writes R nor holds a word that could free, 1 when it holds one, else 0 */
#define LIFE_SITE(KIND, R) do { unsigned r_ = (unsigned)(R) % TRINE_NREG; int lp_ = 0; \
        for (uint32_t q_ = 0; lok && q_ < nlh && lp_ < 2; q_++) { \
            uint32_t t_ = lhd[q_], le_ = loop_end[t_ - lo]; \
            if (t_ > i || le_ < i) continue; \
            if (lwr[(size_t)(le_ + 1 - lo) * TRINE_NREG + r_] != lwr[(size_t)(t_ - lo) * TRINE_NREG + r_]) continue; \
            lp_ = lkl[le_ + 1 - lo] == lkl[t_ - lo] ? 2 : 1; } \
        LIFE_COUNT(e, 3 + (KIND) * 6 + lp_ * 2 + (int)(lseen >> r_ & 1u)); lseen |= (uint64_t)1 << r_; } while (0)
#else
#define LIFE_SITE(KIND, R) ((void)0)
#endif

    e->ra = NULL;
#define LOOP_OF(I) (loop_of ? loop_of[(I) - lo] : -1)
#ifdef TRINE_JIT_CTL_RA_NOEXITFLUSH   /* CONTROL ONLY: leaving a loop by a branch or its end loses its registers */
#define RA_EXIT_FLUSH() ((void)0)
#else
#define RA_EXIT_FLUSH() ra_flush(e, e->ra)
#endif
/* each transfer through the chain carries its own copy of it (jit_exit.c's emit_chain), so each has its own
 * indirect jump for the processor to predict. */
#ifdef TRINE_JIT_ONE_CHAIN
#define CHAIN_JMP() do { e8(e,0xE9); cfix[ncfix++] = e->n; e32(e,0); } while (0)
#else
#define CHAIN_JMP() emit_chain(e, efix, &nefix)
#endif

    /* The BODY carries no prologue. Every arrival that is not fall-through is
     * a branch, and each such target needs RBX and RSI established — so each
     * gets its own ENTRY STUB (prologue, then a jump into the body) emitted
     * after the body, below.
     *
     * The first version pointed every entry at the body directly and skipped
     * the prologue, so RBX held whatever the caller left there. It segfaulted
     * on the first program. A region has one body and many doors. */
    uint32_t blk_count = 0;
    int have_blk = 0;

    for (uint32_t i = lo; i < hi; i++) {
#ifdef TRINE_JIT_COUNT_LIFE   /* MEASUREMENT ONLY: what the word before did to the registers checked */
        if (i > lo) {
            uint32_t wp = img->code[i - 1]; int d = writes_reg(wp), d2 = writes_reg2(wp);
            if (d >= 0) lseen &= ~((uint64_t)1 << ((unsigned)d % TRINE_NREG));
            if (d2 >= 0) lseen &= ~((uint64_t)1 << ((unsigned)d2 % TRINE_NREG));
            if (d == -2 || life_kills(T_OP(wp))) lseen = 0;
        }
        if (is_target[i]) lseen = 0;
#endif
        /* part 3: falling out of an allocated loop's end writes it back, before anything else can land here */
        if (e->ra && i == e->ra->end + 1) { RA_EXIT_FLUSH(); e->ra = NULL; }
        /* a block boundary: emit the pending count, then start a new block */
        if (is_target[i] && have_blk) { add_steps(e, blk_count); blk_count = 0; }
        /* The pending block count is flushed ABOVE, so R15 is correct here and
         * a failing pre-header guard can simply bail with the loop head's pc:
         * every instruction before it has retired and been counted. That is
         * the only reason a guard can live mid-region at all. */
        /* the instruction after a call or a callx is a door that nothing falls into (the call left by a
         * jump). Its stub is emitted here and falls into the pre-header, so a return's jump lands on the guards that
         * precede the code it returns to, where it landed behind the body and jumped back: one taken jump less a
         * return (taken jumps are what a placement costs). Every other door stays behind the body. */
        if (i > lo && is_target[i] && (T_OP(img->code[i - 1]) == OP_CALL || T_OP(img->code[i - 1]) == OP_CALLX)) {
            door[i - lo] = e->n + 1;
            PROF_MARK(e, i, 'S');
            emit_prologue(e);
#ifdef TRINE_JIT_CTL_CHAIN_NOGUARD   /* CONTROL ONLY, as at the stubs behind the body */
            size_t ctl_over = e->n;
            e8(e,0xE9); e32(e,0);
            e8(e,0xE9); size_t ctl_at = e->n; e32(e,0);
            if (e->n <= e->cap) {
                int32_t rel = (int32_t)(e->n - (ctl_over + 5)); memcpy(e->b + ctl_over + 1, &rel, 4);
            }
#endif
            for (int k = 0, live = 0; k < ncache; k++)
                if (GC(cache[k].reg, i) && !GS(cache[k].reg, i) && NEED(k, i)) {
                    emit_guard_set(e, cache, k, (uint32_t)live, stored, WN(i), i, efix, &nefix);
                    live |= 1 << k;
                }
            WEB_GUARDS(0, i);
#ifndef TRINE_JIT_CTL_RA_NODOORLOAD   /* CONTROL ONLY when defined: a door inside a loop does not load it */
            if (LOOP_OF(i) >= 0 && rmap[LOOP_OF(i)].head != i) ra_load(e, &rmap[LOOP_OF(i)]);
#endif
#ifdef TRINE_JIT_CTL_CHAIN_NOGUARD
            if (e->n <= e->cap) { int32_t rel = (int32_t)(e->n - (ctl_at + 4)); memcpy(e->b + ctl_at, &rel, 4); }
#endif
        }
        lbl_pre[i - lo] = e->n;
        PROF_MARK(e, i, 'P');
        /* a pre-header guard, like a door's, only where a use of its slot can be reached before
         * an end: past one a door checks again. Before, a loop holding calls checked at its head a register the
         * calls fill (a return value) though no use came before the next call, and left the code when it held a
         * number. The alias set likewise counts only slots needed here: a pair matters only if one of the two is
         * used after this point, and past an end the door's check reads the header afresh. */
        for (int k = 0; k < ncache; k++)
            if (GS(cache[k].reg, i) && NEED(k, i)) {
                uint32_t live = 0;     /* established on the way here, or earlier at this site */
                for (int j = 0; j < ncache; j++)
                    if (j != k && GC(cache[j].reg, i) && (!GS(cache[j].reg, i) || j < k) && NEED(j, i))
                        live |= 1u << j;
                emit_guard_set(e, cache, k, live, stored, WN(i), i, efix, &nefix);
            }
        WEB_GUARDS(1, i);
        /* part 3: an allocated loop's way in, after its guards and before lbl, so a back edge skips both */
        if (LOOP_OF(i) >= 0 && rmap[LOOP_OF(i)].head == i) {
            e->ra = &rmap[LOOP_OF(i)];
            ra_load(e, e->ra);
        }
        lbl[i - lo] = e->n;
        PROF_MARK(e, i, 'B');
        /* the budget is checked where code can be ENTERED: the region
         * head and every target (a branch's, a call's return, a door). A block
         * reached only by falling through is covered by the check before it,
         * which charges every word up to the next target: a forward branch can
         * only land on a target, which checks again, so the charge is never
         * short, only sometimes long, and long only exits to the interpreter
         * earlier, which is exact. */
        if (i == lo || is_target[i]) {
            uint32_t nx = i + 1;
            while (nx < hi && !is_target[nx]) nx++;
            budget_check(e, nx - i, i, cold, &ncold);
        }
        have_blk = 1;

        uint32_t w = img->code[i];
        uint8_t  op = T_OP(w);
        unsigned a = T_A(w), b = T_B(w), c = T_C(w);
        blk_count++;

        /* an instruction whose template overwrites machine registers holding the loop's values. Those the
         * loop writes are stored first; the template runs under a view without them (it reads and writes them in the
         * file, and its trap blocks and budget stops write back only what is still held); then they are loaded back.
         * Not after `call` or `ret`: a call comes back through its return point's door, which loads the loop. */
        const RegMap *ra_full = e->ra;
        uint64_t ra_moved = 0;
        if (e->ra && view_of && view_of[i - lo] >= 0) {
            const RegMap *v = &rview[view_of[i - lo]];
            ra_moved = e->ra->live & ~v->live;
            int spill = 1;
#ifdef TRINE_JIT_CTL_RA_NOSPILL      /* CONTROL ONLY when defined: no store before an overwriting instruction */
            if (op != OP_CALL && op != OP_RET) spill = 0;
#endif
#ifdef TRINE_JIT_CTL_RA_CALLNOFLUSH  /* CONTROL ONLY when defined: no write-back before a call */
            if (op == OP_CALL) spill = 0;
#endif
#ifdef TRINE_JIT_CTL_RA_RETNOFLUSH   /* CONTROL ONLY when defined: no write-back before a ret */
            if (op == OP_RET) spill = 0;
#endif
            for (unsigned r = 0; spill && r < TRINE_NREG; r++)
                if ((ra_moved & e->ra->dirty) >> r & 1u) st_file(e, (unsigned)e->ra->m[r], r);
#ifndef TRINE_JIT_CTL_RA_NOVIEW      /* CONTROL ONLY when defined: the template given the loop's whole map */
            e->ra = v;
#endif
        }

        switch (op) {
        case OP_MOV: ld_a(e,b); st_a(e,a); break;
        case OP_LI:  li_a(e,(uint64_t)t_s18(w)); st_a(e,a); break;
        /* The constant pool is known at compile time, so `ldc` becomes an
         * immediate — the first specialisation, and it is free. */
        case OP_LDC: li_a(e,(uint64_t)img->consts[T_U18(w)]); st_a(e,a); break;
        /* the item's reference, from the table placed before the
         * first instruction ran. The index was proved < n_items at load. */
        case OP_LDD:
            e8(e,0x48); e8(e,0x8B); e8(e,0x47); e8(e,JC_DREF);  /* mov rax,[rdi+dref] */
            e8(e,0x48); e8(e,0x8B); e8(e,0x80); e32(e,T_U18(w) * 8u); /* mov rax,[rax+8k] */
            st_a(e,a); break;
        case OP_ADD: ld_a(e,b); alu_a(e,0x03,c); st_a(e,a); break;
        case OP_SUB: ld_a(e,b); alu_a(e,0x2B,c); st_a(e,a); break;
        case OP_AND: ld_a(e,b); alu_a(e,0x23,c); st_a(e,a); break;
        case OP_OR:  ld_a(e,b); alu_a(e,0x0B,c); st_a(e,a); break;
        case OP_XOR: ld_a(e,b); alu_a(e,0x33,c); st_a(e,a); break;
        case OP_MUL: ld_a(e,b); imul_a(e,c); st_a(e,a); break;
        case OP_NOT: ld_a(e,b); e8(e,0x48); e8(e,0xF7); e8(e,0xD0); st_a(e,a); break;
        /* div and mod, the interpreter's semantics exactly. idiv
         * truncates toward zero and leaves the remainder with the dividend's
         * sign, as C does. Its two faults are checked first and trap as the
         * interpreter does, out of line: divisor 0 traps div-by-zero,
         * INT64_MIN by -1 traps div-overflow, for mod too. blk_count includes
         * this instruction, as the interpreter counts a trapping one. */
        case OP_DIV: case OP_MOD: {
            ld_a(e,b);                                          /* rax = dividend   */
            ld_c(e,c);                                          /* rcx = divisor    */
            e8(e,0x48); e8(e,0x85); e8(e,0xC9);                 /* test rcx, rcx    */
#ifdef TRINE_JIT_CTL_DIV_MISCOUNT   /* CONTROL ONLY: the trap counts one step short */
            check_or_trap(e, 0x85, TRAP_DIV_ZERO, i, blk_count - 1, efix, &nefix);
#else
            check_or_trap(e, 0x85, TRAP_DIV_ZERO, i, blk_count, efix, &nefix);   /* jnz: go on */
#endif
#ifndef TRINE_JIT_CTL_DIV_NOOVF     /* CONTROL ONLY when defined: no overflow check; idiv faults */
            e8(e,0x48); e8(e,0x83); e8(e,0xF9); e8(e,0xFF);     /* cmp rcx, -1      */
            e8(e,0x0F); e8(e,0x85); size_t nm1 = e->n; e32(e,0); /* jne do          */
            e8(e,0x48); e8(e,0xBA); e64(e,UINT64_C(0x8000000000000000)); /* movabs rdx, INT64_MIN */
            e8(e,0x48); e8(e,0x39); e8(e,0xD0);                 /* cmp rax, rdx     */
            check_or_trap(e, 0x85, TRAP_DIV_OVERFLOW, i, blk_count, efix, &nefix); /* jne: go on */
            if (e->n <= e->cap) {
                int32_t rel = (int32_t)(e->n - (nm1 + 4)); memcpy(e->b + nm1, &rel, 4);
            }
#endif
            e8(e,0x48); e8(e,0x99);                             /* cqo              */
            e8(e,0x48); e8(e,0xF7); e8(e,0xF9);                 /* idiv rcx         */
            if (op == OP_DIV) st_a(e,a);
            else st_from(e, 2, a);                                 /* rA = rdx         */
            break;
        }
        case OP_NEG: ld_a(e,b); e8(e,0x48); e8(e,0xF7); e8(e,0xD8); st_a(e,a); break;
        /* ahead rA, rB, rC. The place is rA's offset field plus R[rB], with no test of the span, the
         * generation or the epoch: nothing is read, so nothing can fault or wait. The block (jit_ahead.h, from
         * tools/jitgen/ahead.s) asks for the lines of R[rC] bytes from there on, only inside the VM's own memory
         * or its lent bytes: a request for any address would let a program time the host's address space.
         * rax, rcx and rdx only. */
        case OP_AHEAD:
            ld_a(e,a);
            EB(e, 0x89,0xC0);                                   /* mov eax, eax: the offset field */
            alu_a(e,0x03,b);                                    /* add rax, rB       */
            ld_c(e,c);                                          /* rcx = the bytes, read last: rA or rB may live in rcx */
            ebs(e, ahead_block, sizeof ahead_block);
#ifdef TRINE_JIT_CTL_AHEAD_WRITE    /* CONTROL ONLY: the place written back into rA */
            st_a(e,a);
#endif
            break;
        /* rlen and slice, as interp.c has them. A reference is offset (bits 0-31), length (32-47) and
         * generation (48-63). slice traps unless 0 <= rC <= the length (one unsigned compare also catches a
         * negative rC), counting itself as the interpreter counts a trapping op, then keeps the offset and the
         * generation and puts rC in the length. */
        case OP_RLEN:
            ld_a(e,b);
#ifdef TRINE_JIT_CTL_RLEN_GEN      /* CONTROL ONLY: the generation's bits */
            e8(e,0x48); e8(e,0xC1); e8(e,0xE8); e8(e,48);       /* shr rax, 48      */
#else
            e8(e,0x48); e8(e,0xC1); e8(e,0xE8); e8(e,32);       /* shr rax, 32      */
#endif
            e8(e,0x0F); e8(e,0xB7); e8(e,0xC0);                 /* movzx eax, ax    */
            st_a(e,a); break;
        case OP_SLICE:
            ld_c(e,b);                                          /* rcx = rB         */
            ld_to(e,2,c);                                       /* rdx = rC         */
            e8(e,0x48); e8(e,0x89); e8(e,0xC8);                 /* mov rax, rcx     */
            e8(e,0x48); e8(e,0xC1); e8(e,0xE8); e8(e,32);       /* shr rax, 32      */
            e8(e,0x0F); e8(e,0xB7); e8(e,0xC0);                 /* movzx eax, ax    */
            e8(e,0x48); e8(e,0x39); e8(e,0xC2);                 /* cmp rdx, rax     */
#if defined(TRINE_JIT_CTL_SLICE_STRICT)    /* CONTROL ONLY: rC equal to the length refused */
            check_or_trap(e, 0x82, TRAP_SLICE, i, blk_count, efix, &nefix);
#elif defined(TRINE_JIT_CTL_SLICE_NOCOUNT) /* CONTROL ONLY: the trap leaves without counting itself */
            check_or_trap(e, 0x86, TRAP_SLICE, i, blk_count - 1, efix, &nefix);
#else
            check_or_trap(e, 0x86, TRAP_SLICE, i, blk_count, efix, &nefix);   /* jbe: go on */
#endif
#ifdef TRINE_JIT_CTL_SLICE_KEEPLEN         /* CONTROL ONLY: the old length kept */
            e8(e,0x48); e8(e,0x89); e8(e,0xC8);                 /* mov rax, rcx     */
#else
            movabs_a(e, UINT64_C(0xFFFF0000FFFFFFFF));
            e8(e,0x48); e8(e,0x21); e8(e,0xC8);                 /* and rax, rcx     */
            e8(e,0x48); e8(e,0xC1); e8(e,0xE2); e8(e,32);       /* shl rdx, 32      */
            e8(e,0x48); e8(e,0x09); e8(e,0xD0);                 /* or rax, rdx      */
#endif
            st_a(e,a); break;
        /* x86 masks the shift count to 6 bits in 64-bit mode, which is
         * exactly the semantics SPEC.md defines — so the hardware rule
         * was adopted precisely so this template needs no compensation. */
        case OP_SHL: ld_a(e,b); ld_c(e,c); e8(e,0x48); e8(e,0xD3); e8(e,0xE0); st_a(e,a); break;
        case OP_SHR: ld_a(e,b); ld_c(e,c); e8(e,0x48); e8(e,0xD3); e8(e,0xE8); st_a(e,a); break;
        case OP_SAR: ld_a(e,b); ld_c(e,c); e8(e,0x48); e8(e,0xD3); e8(e,0xF8); st_a(e,a); break;
        case OP_ADDI: ld_a(e,b); e8(e,0x48); e8(e,0x05);
                      e32(e,(uint32_t)(int32_t)t_s12(w)); st_a(e,a); break;
        case OP_EQ: case OP_NE: case OP_LT:
        case OP_LE: case OP_GT: case OP_GE: {
            static const uint8_t CC[] = { 0x94, 0x95, 0x9C, 0x9E, 0x9F, 0x9D };
            ld_a(e,b); alu_a(e,0x3B,c);
            e8(e,0x0F); e8(e,CC[op - OP_EQ]); e8(e,0xC0);   /* setcc al    */
            e8(e,0x48); e8(e,0x0F); e8(e,0xB6); e8(e,0xC0); /* movzx rax,al*/
            st_a(e,a); break;
        }
        case OP_LTU: case OP_LEU:
            ld_a(e,b); alu_a(e,0x3B,c);
            e8(e,0x0F); e8(e, op == OP_LTU ? 0x92 : 0x96); e8(e,0xC0); /* setb/setbe al */
            e8(e,0x48); e8(e,0x0F); e8(e,0xB6); e8(e,0xC0);             /* movzx rax,al  */
            st_a(e,a); break;
        /* ---- b: checked memory ---- */
        case OP_LD64: {
            WEB_USE(b, i);
            if (slot_of[b] >= 0) {   /* hoisted: the check is at the door */
                LIFE_COUNT(e, 0);
                cache_ld(e, slot_of[b], (uint32_t)t_u12(w));
                st_a(e, a);
                break;
            }
            LIFE_SITE(0, b); WEB_SKIP(b, i);
            ld_a(e, b);                                   /* rax = ref      */
            e8(e,0x41); e8(e,0xBB); e32(e,(uint32_t)t_u12(w)); /* mov r11d,imm */
            emit_deref(e, 8, 0, i, blk_count, efix, &nefix);
            e8(e,0x49); e8(e,0x8B); e8(e,0x01);           /* mov rax,[r9]   */
            st_a(e, a);
            break;
        }
        case OP_ST64: {
            WEB_USE(a, i);
            if (slot_of[a] >= 0) {
                LIFE_COUNT(e, 0);
                ld_a(e, b);                                            /* rax = rB         */
                cache_st(e, slot_of[a], (uint32_t)t_u12(w));
                break;
            }
            LIFE_SITE(0, a); WEB_SKIP(a, i);
            ld_a(e, a);                                   /* rax = ref      */
            e8(e,0x41); e8(e,0xBB); e32(e,(uint32_t)t_u12(w)); /* mov r11d,imm */
            emit_deref(e, 8, 1, i, blk_count, efix, &nefix);
            /* value last: emit_deref clobbers rax's neighbours, not rax, but
             * the value must be loaded AFTER the check so a trapping store
             * leaves memory untouched. */
            ld_a(e, b);                                   /* rax = rB       */
            e8(e,0x49); e8(e,0x89); e8(e,0x01);           /* mov [r9],rax   */
#ifndef TRINE_JIT_CTL_STORE_NOCHECK   /* CONTROL ONLY when defined: no check after it */
            store_check(e, 8, SLIVE(i), i + 1, blk_count, efix, &nefix);
#endif
            break;
        }
        /* ---- the fixed-offset narrow forms, ld.64/st.64's unhoisted template at their width ---- */
        case OP_LD8: case OP_LD16: case OP_LD32: {
            uint32_t wd = f_width(op);
            LIFE_SITE(1, b); WEB_SKIP(b, i);
            ld_a(e, b);                                   /* rax = ref      */
            e8(e,0x41); e8(e,0xBB); e32(e,(uint32_t)t_u12(w)); /* mov r11d,imm */
            emit_deref(e, wd, 0, i, blk_count, efix, &nefix);
#ifdef TRINE_JIT_CTL_NARROW_ZX  /* CONTROL ONLY: zero-extended, not sign-extended */
            if (wd == 1) EB(e, 0x49,0x0F,0xB6,0x01); else if (wd == 2) EB(e, 0x49,0x0F,0xB7,0x01);
            else EB(e, 0x41,0x8B,0x01);
#else
            r9_ld(e, wd);                                 /* rax = [r9], sign-extended */
#endif
            st_a(e, a);
            break;
        }
        case OP_ST8: case OP_ST16: case OP_ST32: {
            uint32_t wd = f_width(op);
            LIFE_SITE(1, a); WEB_SKIP(a, i);
            ld_a(e, a);                                   /* rax = ref      */
            e8(e,0x41); e8(e,0xBB); e32(e,(uint32_t)t_u12(w)); /* mov r11d,imm */
            emit_deref(e, wd, 1, i, blk_count, efix, &nefix);
            ld_a(e, b);                                   /* value, after the checks */
            r9_st(e, wd);                                 /* [r9] = low bytes */
            /* checked with a slot or without. This template resolves rA in full and never reads the
             * cache, and rA's slot says only that the register owns one somewhere in the region, not that it holds
             * this value: re-pointed after its loop, it wrote a cached header unchecked. */
#ifndef TRINE_JIT_CTL_NARROW_NOSTORE   /* CONTROL ONLY when defined (left out of the check) */
            if (UNSLOTTED(a)) store_check(e, wd, SLIVE(i), i + 1, blk_count, efix, &nefix);
#endif
            break;
        }
#ifdef TRINE_FLOAT
        case OP_FADD: case OP_FSUB: case OP_FMUL: case OP_FDIV: {
            unsigned opc = op == OP_FADD ? 0x58 : op == OP_FSUB ? 0x5C : op == OP_FMUL ? 0x59 : 0x5E;
            unsigned sb = fx_src(e, 0, b);
            if (sb != 0) XMOVAPS(e, 0, sb);                   /* xmm0 = rB      */
            unsigned sc = fx_src(e, 1, c);
            sse_rr(e, 0xF2, 0, opc, 0, sc);                   /* op xmm0, rC    */
            fx_res(e, a); break;
        }
        case OP_FSQRT: {
            unsigned sb = fx_src(e, 0, b);
            if (sb != 0) XMOVAPS(e, 0, sb);
            EB(e, 0xF2,0x0F,0x51,0xC0);                   /* sqrtsd xmm0, xmm0 */
            fx_res(e, a); break;
        }
        case OP_FNEG:                                     /* the sign bit, even of a NaN */
            ld_a(e, b);
            EB(e, 0x48,0x0F,0xBA,0xF8,0x3F);              /* btc rax, 63    */
            st_a(e, a); break;
        case OP_I2F:
            ld_a(e, b);
            EB(e, 0x0F,0x57,0xC0,                         /* xorps xmm0, xmm0: no stale dependency */
                  0xF2,0x48,0x0F,0x2A,0xC0);              /* cvtsi2sd xmm0, rax */
            if (xa_of(e, a) >= 0) { fx_put(e, a); break; }
            EB(e, 0x66,0x48,0x0F,0x7E,0xC0);              /* movq rax, xmm0 */
            st_a(e, a); break;
        /* f2i: cvttsd2si gives INT64_MIN for a NaN, for a value out of range, and for -2^63 itself; only the last
         * is an answer. The trap counts this instruction, as div's do. */
        case OP_F2I: {
            unsigned sb = fx_src(e, 0, b);
            if (sb != 0) XMOVAPS(e, 0, sb);
            EB(e, 0xF2,0x48,0x0F,0x2C,0xC0);              /* cvttsd2si rax, xmm0 */
            e8(e,0x48); e8(e,0xBA); e64(e,UINT64_C(0x8000000000000000)); /* movabs rdx, INT64_MIN */
            EB(e, 0x48,0x39,0xD0);                        /* cmp rax, rdx   */
#ifdef TRINE_JIT_CTL_F2I_EDGE   /* CONTROL ONLY: -2^63 traps too */
            check_or_trap(e, 0x85, TRAP_FLOAT_DOMAIN, i, blk_count, efix, &nefix);
#else
            e8(e,0x0F); e8(e,0x85); size_t in_range = e->n; e32(e,0);   /* jne: an answer */
            e8(e,0x48); e8(e,0xBA); e64(e,UINT64_C(0xC3E0000000000000)); /* movabs rdx, -2^63 as a double */
            EB(e, 0x66,0x48,0x0F,0x6E,0xCA,               /* movq xmm1, rdx */
                  0x66,0x0F,0x2E,0xC1);                   /* ucomisd xmm0, xmm1 */
            check_or_trap(e, 0x8B, TRAP_FLOAT_DOMAIN, i, blk_count, efix, &nefix);  /* jnp: not a NaN   */
            check_or_trap(e, 0x84, TRAP_FLOAT_DOMAIN, i, blk_count, efix, &nefix);  /* je: exactly -2^63 */
            patch_here(e, in_range);
#endif
            st_a(e, a); break;
        }
        /* NaN compares false: flt and fle test c against b, where an unordered pair sets CF */
        case OP_FLT: case OP_FLE: {
            unsigned sb = fx_src(e, 0, b), sc = fx_src(e, 1, c);
            sse_rr(e, 0x66, 0, 0x2E, sc, sb);             /* ucomisd rC, rB */
            e8(e,0x0F); e8(e, op == OP_FLT ? 0x97 : 0x93); e8(e,0xC0);   /* seta / setae al */
            EB(e, 0x48,0x0F,0xB6,0xC0);                   /* movzx rax, al  */
            st_a(e, a); break;
        }
        case OP_FEQ: {
            unsigned sb = fx_src(e, 0, b), sc = fx_src(e, 1, c);
            sse_rr(e, 0x66, 0, 0x2E, sb, sc);             /* ucomisd rB, rC */
            EB(e, 0x0F,0x94,0xC0,                         /* sete al        */
                  0x0F,0x9B,0xC1,                         /* setnp cl       */
                  0x20,0xC8,                              /* and al, cl     */
                  0x48,0x0F,0xB6,0xC0);                   /* movzx rax, al  */
            st_a(e, a); break;
        }
        case OP_S2F: {
            int hb = xa_of(e, b);
            if (hb >= 0) {
                EB(e, 0x0F,0x57,0xC0);                    /* xorps xmm0, xmm0 */
                sse_rr(e, 0xF3, 0, 0x5A, 0, (unsigned)hb);   /* cvtss2sd xmm0, rB's low 32 bits */
            } else {
                ld_a(e, b);
                EB(e, 0x66,0x0F,0x6E,0xC0,                /* movd xmm0, eax */
                      0xF3,0x0F,0x5A,0xC0);               /* cvtss2sd xmm0, xmm0 */
            }
            fx_res(e, a); break;
        }
        case OP_F2S: {
            unsigned sb = fx_src(e, 1, b);
            if (xa_of(e, a) >= 0) {           /* the 32 bits, zero-extended, made in xmm0 */
#ifndef TRINE_JIT_CTL_XMM_DIRTYF2S   /* CONTROL ONLY when defined: xmm0 not zeroed, its upper bits kept */
                EB(e, 0x0F,0x57,0xC0);                    /* xorps xmm0, xmm0 */
#endif
                sse_rr(e, 0xF2, 0, 0x5A, 0, sb);          /* cvtsd2ss xmm0, rB */
#ifndef TRINE_JIT_CTL_FNAN
                EB(e, 0x0F,0x2E,0xC0,                     /* ucomiss xmm0, xmm0 */
                      0x7B,0x09,                          /* jnp +9         */
                      0xB8,0x00,0x00,0xC0,0x7F,           /* mov eax, 0x7FC00000 */
                      0x66,0x0F,0x6E,0xC0);               /* movd xmm0, eax */
#endif
                fx_put(e, a); break;
            }
            if (sb != 0) XMOVAPS(e, 0, sb);
            EB(e, 0xF2,0x0F,0x5A,0xC0,                    /* cvtsd2ss xmm0, xmm0 */
                  0x66,0x0F,0x7E,0xC0);                   /* movd eax, xmm0 (rax's upper half 0) */
#ifndef TRINE_JIT_CTL_FNAN
            EB(e, 0x0F,0x2E,0xC0,                         /* ucomiss xmm0, xmm0 */
                  0x7B,0x05,                              /* jnp +5         */
                  0xB8,0x00,0x00,0xC0,0x7F);              /* mov eax, 0x7FC00000 */
#endif
            st_a(e, a); break;
        }
#endif
        /* One template, so the bound cannot differ between widths. */
        case OP_LDX: case OP_LDX8: case OP_LDX16: case OP_LDX32: {
            uint32_t wd = x_width(op);
            WEB_USE(b, i);
            if (slot_of[b] >= 0) {
                LIFE_COUNT(e, 1);
                emit_xbound_hoisted(e, b, c, wd, i, blk_count, efix, &nefix);
                cache_ldx(e, slot_of[b], wd);         /* rax = [base+rdx]   */
                st_a(e, a);
                break;
            }
            LIFE_SITE(2, b); WEB_SKIP(b, i);
            ld_to(e, 11, c);                              /* mov r11, k     */
            ld_a(e, b);                                   /* rax = ref      */
            emit_xbound(e, wd, i, blk_count, efix, &nefix);
            emit_deref_s(e, wd, 0, 1, i, blk_count, efix, &nefix);
            r9_ld(e, wd);                                 /* rax = [r9]     */
            st_a(e, a);
            break;
        }
        case OP_STX: case OP_STX8: case OP_STX16: case OP_STX32: {
            uint32_t wd = x_width(op);
            WEB_USE(a, i);
            if (slot_of[a] >= 0) {
                LIFE_COUNT(e, 1);
                emit_xbound_hoisted(e, a, c, wd, i, blk_count, efix, &nefix);
                /* value AFTER the bound, so a trapping store leaves memory
                 * untouched — and rdx still holds the index. */
                ld_a(e, b);
                cache_stx(e, slot_of[a], wd);         /* [base+rdx] = rax   */
                break;
            }
            LIFE_SITE(2, a); WEB_SKIP(a, i);
            ld_to(e, 11, c);                              /* mov r11, k     */
            ld_a(e, a);                                   /* rax = ref      */
            emit_xbound(e, wd, i, blk_count, efix, &nefix);
            emit_deref_s(e, wd, 1, 1, i, blk_count, efix, &nefix);
            ld_a(e, b);                                   /* value          */
            r9_st(e, wd);                                 /* [r9] = rax     */
#ifndef TRINE_JIT_CTL_STORE_NOCHECK
            store_check(e, wd, SLIVE(i), i + 1, blk_count, efix, &nefix);
#endif
            break;
        }
        /* copy. What ran before it in the block is counted first, so
         * R15 is exact at its pc; then its budget: the rest of the block, up to
         * the next target (charged at the block's start), plus its extra
         * ceil(n / 64). If R15 + that > 0 it leaves for the interpreter at its
         * pc, out of line, and the interpreter stops exactly. Then the source's
         * checks and the destination's (emit_copy_ref), each trap counting the
         * copy as one step, and a rep movsb, backwards when the destination
         * overlaps above the source. RSI and RDI are this code's own, so they
         * are kept in R8 and R10 around it. Loops holding a copy keep their
         * values in the register file (ra_op declines it). */
        case OP_COPY: {
            uint32_t nx = i + 1;
            while (nx < hi && !is_target[nx]) nx++;
            add_steps(e, blk_count - 1); blk_count = 1;
            ld_to(e, 2, c);                                          /* rdx = n     */
            EB(e, 0x49,0x89,0xD0,                                    /* mov r8, rdx */
                  0x49,0x83,0xC0,63,                                 /* add r8, 63  */
                  0x49,0xC1,0xE8,6,                                  /* shr r8, 6   */
                  0x4D,0x89,0xC2,                                    /* mov r10, r8 */
                  0x4D,0x01,0xFA,                                    /* add r10, r15 */
                  0x49,0x81,0xC2);                                   /* add r10, imm32: */
            e32(e, nx - i);                                          /*   the rest of the block */
            EB(e, 0x4D,0x85,0xD2,                                    /* test r10, r10 */
                  0x0F,0x8F);                                        /* jg: the interpreter */
            cold[ncold].at = e->n; e32(e,0);
            cold[ncold].ra = e->ra;
            cold[ncold++].pc = i;
            LIFE_SITE(3, b); LIFE_SITE(3, a); WEB_SKIP(b, i); WEB_SKIP(a, i);
            ld_a(e, b); ld_to(e, 11, b + 1);                         /* the source  */
            emit_copy_ref(e, 0, i, blk_count, efix, &nefix);         /* r9 = from   */
            ld_a(e, a); ld_to(e, 11, a + 1);                         /* the destination */
            emit_copy_ref(e, 1, i, blk_count, efix, &nefix);         /* rax = to    */
            EB(e, 0x49,0x89,0xF8,                                    /* mov r8, rdi */
                  0x49,0x89,0xF2,                                    /* mov r10, rsi */
                  0x48,0x89,0xD1,                                    /* mov rcx, rdx */
                  0x48,0x89,0xC7,                                    /* mov rdi, rax */
                  0x4C,0x29,0xCF,                                    /* sub rdi, r9: to - from */
                  0x48,0x39,0xD7,                                    /* cmp rdi, rdx */
                  0x72,10,                                           /* jb: overlaps above */
                  0x48,0x89,0xC7,                                    /* mov rdi, rax */
                  0x4C,0x89,0xCE,                                    /* mov rsi, r9 */
                  0xF3,0xA4,                                         /* rep movsb   */
                  0xEB,14,                                           /* jmp done    */
                  0x49,0x8D,0x74,0x11,0xFF,                          /* lea rsi,[r9+rdx-1] */
                  0x48,0x8D,0x7C,0x10,0xFF,                          /* lea rdi,[rax+rdx-1] */
                  0xFD,                                              /* std         */
                  0xF3,0xA4,                                         /* rep movsb   */
                  0xFC,                                              /* cld         */
                  0x4C,0x89,0xC7,                                    /* done: mov rdi, r8 */
                  0x4C,0x89,0xD6,                                    /* mov rsi, r10 */
                  0x49,0x89,0xD0,                                    /* mov r8, rdx */
                  0x49,0x83,0xC0,63,                                 /* add r8, 63  */
                  0x49,0xC1,0xE8,6,                                  /* shr r8, 6   */
                  0x4D,0x01,0xC7);                                   /* add r15, r8: its extra steps */
#ifndef TRINE_JIT_CTL_COPY_NOCHECK   /* CONTROL ONLY when defined: no check after it */
            if (UNSLOTTED(a)) copy_check(e, SLIVE(i), i + 1, blk_count, efix, &nefix);   /* always */
#else
            (void)copy_check;
#endif
            break;
        }
        /* a span reduction. Its budget as copy's (ceil(n / 8) extra steps; short, to the interpreter
         * at its pc), then the checks and the loop (emit_span, jit_mem.c). ra_op declines loops holding one. */
        case OP_VSUM64: case OP_VMIN64: case OP_VMAX64: case OP_VMINF: case OP_VMAXF:
        case OP_VMIN32: case OP_VMAX32: {                            /* the 4-byte forms */
            uint32_t nx = i + 1;
            while (nx < hi && !is_target[nx]) nx++;
            add_steps(e, blk_count - 1); blk_count = 1;
            ld_to(e, 2, c);                                          /* rdx = n     */
            EB(e, 0x49,0x89,0xD0, 0x49,0x83,0xC0,7, 0x49,0xC1,0xE8,3, /* r8 = (n + 7) / 8 */
                  0x4D,0x89,0xC2, 0x4D,0x01,0xFA, 0x49,0x81,0xC2);   /* r10 = r8 + r15 + */
            e32(e, nx - i);                                          /*   the rest of the block */
            EB(e, 0x4D,0x85,0xD2, 0x0F,0x8F);                        /* test r10, r10; jg: the interpreter */
            cold[ncold].at = e->n; e32(e,0);
            cold[ncold].ra = e->ra;
            cold[ncold++].pc = i;
            LIFE_SITE(4, b);
            if (op == OP_VMIN32 || op == OP_VMAX32) emit_span32(e, op, b, i, blk_count, efix, &nefix);
            else emit_span(e, op, b, i, blk_count, efix, &nefix);
            st_a(e, a);
            break;
        }
        /* vsel, the same shape (jit_span.c's emit_vsel); then rC = the count, and copy's check, as it
         * writes memory through rA */
        case OP_VSEL64: case OP_VSELF: case OP_VSEL32: {             /* vsel.i32 */
            uint32_t nx = i + 1;
            while (nx < hi && !is_target[nx]) nx++;
            add_steps(e, blk_count - 1); blk_count = 1;
            ld_to(e, 2, c);                                          /* rdx = n     */
            EB(e, 0x49,0x89,0xD0, 0x49,0x83,0xC0,7, 0x49,0xC1,0xE8,3, /* r8 = (n + 7) / 8 */
                  0x4D,0x89,0xC2, 0x4D,0x01,0xFA, 0x49,0x81,0xC2);   /* r10 = r8 + r15 + */
            e32(e, nx - i);                                          /*   the rest of the block */
            EB(e, 0x4D,0x85,0xD2, 0x0F,0x8F);                        /* test r10, r10; jg: the interpreter */
            cold[ncold].at = e->n; e32(e,0);
            cold[ncold].ra = e->ra;
            cold[ncold++].pc = i;
            LIFE_SITE(4, b); LIFE_SITE(4, a);
            if (op == OP_VSEL32) emit_vsel32(e, a, b, c, i, blk_count, efix, &nefix);
            else emit_vsel(e, op, a, b, c, i, blk_count, efix, &nefix);
            EB(e, 0x49,0x92);                                        /* xchg rax, r10: the count */
            st_a(e, c);
            EB(e, 0x4C,0x89,0xD0);                                   /* mov rax, r10: the destination */
            if (UNSLOTTED(a)) copy_check(e, SLIVE(i), i + 1, blk_count, efix, &nefix);
            break;
        }
        case OP_RESET: case OP_FREE: case OP_ALLOCA: case OP_ALLOCP: {
            int guards = 1;
            if (op == OP_RESET)       emit_reset(e);
            else if (op == OP_FREE)   emit_free(e, a, i, blk_count, efix, &nefix);   /* its traps counted first */
            else if (op == OP_ALLOCA) { emit_alloca(e, b, i, blk_count, efix, &nefix); st_a(e, a); }
            else                      { emit_allocp(e, b, i, blk_count, efix, &nefix); st_a(e, a); }
            if (!guard_after(op)) break;                         /* only under TRINE_JIT_CTL_ALLOC_NOGUARD */
            add_steps(e, blk_count); blk_count = 0;
#ifdef TRINE_JIT_CTL_RESET_NOGUARD    /* CONTROL ONLY when defined: no guards after a reset */
            if (op == OP_RESET) guards = 0;
#endif
#ifdef TRINE_JIT_CTL_FREE_NOGUARD     /* CONTROL ONLY when defined: no guards after a free */
            if (op == OP_FREE) guards = 0;
#endif
            if (guards && i + 1 < hi)
                for (int k = 0, live = 0; k < ncache; k++)
                    if (GC(cache[k].reg, i + 1) && !GS(cache[k].reg, i + 1) && NEED(k, i + 1)) {
                        emit_guard_set(e, cache, k, (uint32_t)live, stored, WN(i + 1), i + 1, efix, &nefix);
                        live |= 1 << k;
                    }
            if (i + 1 < hi) WEB_GUARDS(0, i + 1);
            break;
        }
        /* vmap, vzip, the same shape (jit_span.c's emit_vmap); no register written, then copy's check, as
         * they write memory through rA */
        case OP_VMAP64: case OP_VZIP64: case OP_VI2F32: {            /* vi2f.i32 */
            uint32_t nx = i + 1;
            while (nx < hi && !is_target[nx]) nx++;
            add_steps(e, blk_count - 1); blk_count = 1;
            ld_to(e, 2, c);                                          /* rdx = n     */
            EB(e, 0x49,0x89,0xD0, 0x49,0x83,0xC0,7, 0x49,0xC1,0xE8,3, /* r8 = (n + 7) / 8 */
                  0x4D,0x89,0xC2, 0x4D,0x01,0xFA, 0x49,0x81,0xC2);   /* r10 = r8 + r15 + */
            e32(e, nx - i);                                          /*   the rest of the block */
            EB(e, 0x4D,0x85,0xD2, 0x0F,0x8F);                        /* test r10, r10; jg: the interpreter */
            cold[ncold].at = e->n; e32(e,0);
            cold[ncold].ra = e->ra;
            cold[ncold++].pc = i;
            LIFE_SITE(4, b); LIFE_SITE(4, a);
            if (op == OP_VI2F32) emit_vi2f(e, a, b, i, blk_count, efix, &nefix);
            else emit_vmap(e, op, a, b, c, i, blk_count, efix, &nefix);
            if (UNSLOTTED(a)) copy_check(e, SLIVE(i), i + 1, blk_count, efix, &nefix);
            break;
        }
#ifdef TRINE_FLOAT
        /* vgroup, the same shape (jit_span.c's emit_vgroup, which stores rC and rA + 3); then copy's
         * check over the table's bytes, as it writes memory through rA */
        case OP_VGROUP: {
            uint32_t nx = i + 1;
            while (nx < hi && !is_target[nx]) nx++;
            add_steps(e, blk_count - 1); blk_count = 1;
            ld_to(e, 2, c);                                          /* rdx = n     */
            EB(e, 0x49,0x89,0xD0, 0x49,0x83,0xC0,7, 0x49,0xC1,0xE8,3, /* r8 = (n + 7) / 8 */
                  0x4D,0x89,0xC2, 0x4D,0x01,0xFA, 0x49,0x81,0xC2);   /* r10 = r8 + r15 + */
            e32(e, nx - i);                                          /*   the rest of the block */
            EB(e, 0x4D,0x85,0xD2, 0x0F,0x8F);                        /* test r10, r10; jg: the interpreter */
            cold[ncold].at = e->n; e32(e,0);
            cold[ncold].ra = e->ra;
            cold[ncold++].pc = i;
            LIFE_SITE(4, b); LIFE_SITE(4, b + 2); LIFE_SITE(4, a);
            emit_vgroup(e, a, b, c, i, blk_count, efix, &nefix);
            if (UNSLOTTED(a)) copy_check(e, SLIVE(i), i + 1, blk_count, efix, &nefix);
            break;
        }
        /* vdot2n.f32x16 (jit_span.c's emit_vdotn): d in rC + 2, n in rC + 3, its extra steps
         * ceil(nd / 8). r9 = d | n | nd for emit_vdotn's limit: a product that wrapped has d | n over it. No
         * register is written; then copy's check over the destination's bytes, as it writes memory through rA */
        case OP_VDOT2N: {
            uint32_t nx = i + 1;
            while (nx < hi && !is_target[nx]) nx++;
            ld_to(e, 1, c + 3);                                      /* rcx = n     */
            add_steps(e, blk_count - 1); blk_count = 1;
            ld_to(e, 2, c + 2);                                      /* rdx = d     */
            EB(e, 0x49,0x89,0xD1, 0x49,0x09,0xC9,                    /* r9 = d | n  */
                  0x48,0x0F,0xAF,0xD1, 0x49,0x09,0xD1,               /* rdx = nd; r9 |= nd */
                  0x49,0x89,0xD0, 0x49,0x83,0xC0,7, 0x49,0xC1,0xE8,3, /* r8 = (nd + 7) / 8 */
                  0x4D,0x89,0xC2, 0x4D,0x01,0xFA, 0x49,0x81,0xC2);   /* r10 = r8 + r15 + */
            e32(e, nx - i);                                          /*   the rest of the block */
            EB(e, 0x4D,0x85,0xD2, 0x0F,0x8F);                        /* test r10, r10; jg: the interpreter */
            cold[ncold].at = e->n; e32(e,0);
            cold[ncold].ra = e->ra;
            cold[ncold++].pc = i;
            LIFE_SITE(4, b); LIFE_SITE(4, c); LIFE_SITE(4, a);
            emit_vdotn(e, a, b, c, i, blk_count, efix, &nefix);
            if (UNSLOTTED(a)) copy_check(e, SLIVE(i), i + 1, blk_count, efix, &nefix);
            break;
        }
        /* the dot products, the same shape with n in rA (jit_span.c's emit_vdot) */
        case OP_VDOT: case OP_VDOTX: case OP_VDOT2: case OP_VDOT2X: {
            uint32_t nx = i + 1;
            while (nx < hi && !is_target[nx]) nx++;
            add_steps(e, blk_count - 1); blk_count = 1;
            ld_to(e, 2, a);                                          /* rdx = n     */
            EB(e, 0x49,0x89,0xD0, 0x49,0x83,0xC0,7, 0x49,0xC1,0xE8,3, /* r8 = (n + 7) / 8 */
                  0x4D,0x89,0xC2, 0x4D,0x01,0xFA, 0x49,0x81,0xC2);   /* r10 = r8 + r15 + */
            e32(e, nx - i);                                          /*   the rest of the block */
            EB(e, 0x4D,0x85,0xD2, 0x0F,0x8F);                        /* test r10, r10; jg: the interpreter */
            cold[ncold].at = e->n; e32(e,0);
            cold[ncold].ra = e->ra;
            cold[ncold++].pc = i;
            LIFE_SITE(4, b); LIFE_SITE(4, c);
            emit_vdot(e, op, a, b, c, i, blk_count, efix, &nefix);
            st_a(e, a);
            break;
        }
#endif
        /* trap and halt sit inside a region. A host's pc + 1 is a door, where trine_vm_resume comes back in. */
        case OP_TRAP: case OP_HALT: case OP_HOST: {
            uint32_t n = blk_count, code = op == OP_HALT ? TRINE_JIT_HALT : op == OP_TRAP ? TRAP_USER : TRAP_HOST;
            int flush = 1, has_arg = op != OP_HALT;
#ifdef TRINE_JIT_CTL_TRAP_NOCOUNT    /* CONTROL ONLY when defined: the block before it goes uncounted */
            n = 1;
#endif
#ifdef TRINE_JIT_CTL_STOP_MISCOUNT   /* CONTROL ONLY when defined: a stop one step short */
            n -= 1;
#endif
#ifdef TRINE_JIT_CTL_RA_NOHALTFLUSH  /* CONTROL ONLY when defined: trap/halt in a loop lose its registers */
            flush = 0;
#endif
#ifdef TRINE_JIT_CTL_STOP_NOARG      /* CONTROL ONLY when defined: K not passed */
            has_arg = 0;
#endif
            stop_at(e, n, code, has_arg, T_U18(w), i, flush, efix, &nefix);
            blk_count = 0;
            break;
        }
        case OP_JMP: {
            uint32_t t = t_target(w, i);
            add_steps(e, blk_count); blk_count = 0;
            if (e->ra && (t < e->ra->head || t > e->ra->end)) RA_EXIT_FLUSH();   /* part 3: leaves the loop */
            if (t >= lo && t < hi) {
                e8(e,0xE9); bfix[nbfix].at = e->n; bfix[nbfix].target = t;
                bfix[nbfix].back = (t <= i); nbfix++; e32(e,0);
            } else branch_out(e, t, efix, &nefix, cfix, &ncfix);
            break;
        }
        case OP_JZ: case OP_JNZ: {
            uint32_t t = t_target(w, i);
            /* The step count is added BEFORE the flags are set. `add [rsi],k`
             * writes ZF, so emitting it between `test` and `jcc` makes the
             * branch test the counter instead of the register — and since the
             * counter only ever grows, ZF is never set and a conditional
             * backward branch becomes an infinite loop. That is exactly what
             * the first version did, and `loop.tasm` hung on it. */
            int leaves = e->ra && (t < e->ra->head || t > e->ra->end);   /* part 3 */
            add_steps(e, blk_count); blk_count = 0;
            ld_a(e,a);
            e8(e,0x48); e8(e,0x85); e8(e,0xC0);            /* test rax,rax */
            if (t >= lo && t < hi && !leaves) {
                e8(e,0x0F); e8(e, op == OP_JZ ? 0x84 : 0x85);
                bfix[nbfix].at = e->n; bfix[nbfix].target = t;
                bfix[nbfix].back = (t <= i); nbfix++; e32(e,0);
            } else {
                /* taken leaves the region, or an allocated loop: branch over an inline exit */
                e8(e,0x0F); e8(e, op == OP_JZ ? 0x85 : 0x84);
                size_t over = e->n; e32(e,0);
                if (leaves) RA_EXIT_FLUSH();
                if (t >= lo && t < hi) {
                    e8(e,0xE9); bfix[nbfix].at = e->n; bfix[nbfix].target = t;
                    bfix[nbfix].back = (t <= i); nbfix++; e32(e,0);
                } else
                    branch_out(e, t, efix, &nefix, cfix, &ncfix);
                if (e->n <= e->cap) {
                    int32_t rel = (int32_t)(e->n - (over + 4));
                    memcpy(e->b + over, &rel, 4);
                }
            }
            break;
        }
        /* ---- call and ret ----
         * Both END the block. The instructions before them are counted first. The success path counts the call or ret.
         *
         * The transfer never jumps into a body label. It goes to the CHAIN,
         * which finds the target's entry stub, so every arrival after a call
         * or ret re-runs the guards of the door it lands on — the callee may
         * have rewritten any register a cached reference came from. */
        case OP_CALL: {
            add_steps(e, blk_count - 1); blk_count = 0;
            e8(e,0x48); e8(e,0x8B); e8(e,0x4F); e8(e,JC_CSP);  /* mov rcx,[rdi+csp] */
            e8(e,0x8B); e8(e,0x11);                            /* mov edx,[rcx]     */
            e8(e,0x3B); e8(e,0x57); e8(e,JC_DEPTH);            /* cmp edx,[rdi+depth] */
            check_or_trap(e, 0x82, TRAP_CALL_DEPTH, i, 1, efix, &nefix);   /* jb push; full. */
            add_steps(e, 1);                                   /* the call retires */
            e8(e,0x4C); e8(e,0x8B); e8(e,0x47); e8(e,JC_CSTACK); /* mov r8,[rdi+cstack] */
            e8(e,0x41); e8(e,0xC7); e8(e,0x04); e8(e,0x90); e32(e,i + 1);
                                                   /* mov dword [r8+rdx*4], i+1 */
            e8(e,0xFF); e8(e,0xC2);                            /* inc edx           */
            e8(e,0x89); e8(e,0x11);                            /* mov [rcx], edx    */
            uint32_t t = t_target(w, i);
            if (t >= lo && t < hi) {
                /* Same region: run the door's stub guards INLINE and jump to
                 * its pre-header label. That is the stub minus its prologue
                 * and epilogue; a failing guard still bails with pc = t and R15
                 * exact, as a mid-region pre-header guard does. */
                for (int k = 0, live = 0; k < ncache; k++)
                    if (GC(cache[k].reg, t) && !GS(cache[k].reg, t) && NEED(k, t)) {
                        emit_guard_set(e, cache, k, (uint32_t)live, stored, WN(t), t, efix, &nefix);
                        live |= 1 << k;
                    }
                WEB_GUARDS(0, t);
                e8(e,0xE9); bfix[nbfix].at = e->n; bfix[nbfix].target = t;
                bfix[nbfix].back = 0; nbfix++; e32(e,0);       /* jmp lbl_pre[t] */
            } else {
                e8(e,0xB8); e32(e,t);                          /* mov eax, target   */
                CHAIN_JMP();                                  /* the chain         */
            }
            break;
        }
        case OP_RET: {
            add_steps(e, blk_count - 1); blk_count = 0;
            e8(e,0x48); e8(e,0x8B); e8(e,0x4F); e8(e,JC_CSP);  /* mov rcx,[rdi+csp] */
            e8(e,0x8B); e8(e,0x11);                            /* mov edx,[rcx]     */
            e8(e,0x85); e8(e,0xD2);                            /* test edx, edx     */
            /* the two rare halves are left by jumps not taken and emitted after the region's exits: the
             * empty stack (the run ends) and the restore of a frame that saved. Before, a
             * ret jumped over the first and, in a frame that saved nothing, over the second. */
            e8(e,0x0F); e8(e,0x84); rout[nrout].halt = e->n; e32(e,0);   /* jz halt */
            rout[nrout].pc = i; rout[nrout].ra = e->ra;
            add_steps(e, 1);                                   /* the ret retires  */
            emit_restore_hot(e, &rout[nrout].cold, &rout[nrout].back);
            nrout++;
            e8(e,0xFF); e8(e,0xCA);                            /* dec edx           */
            e8(e,0x89); e8(e,0x11);                            /* mov [rcx], edx    */
            e8(e,0x4C); e8(e,0x8B); e8(e,0x47); e8(e,JC_CSTACK); /* mov r8,[rdi+cstack] */
            e8(e,0x41); e8(e,0x8B); e8(e,0x04); e8(e,0x90);    /* mov eax,[r8+rdx*4] */
            CHAIN_JMP();                                      /* the chain         */
            break;
        }
        /* ---- callx / tailx rA, through the function table ----
         * The index is the only run-time check (entries were proved at load). The target is dynamic, so the transfer
         * is always the CHAIN. */
        case OP_CALLX: case OP_TAILX: {
            add_steps(e, blk_count - 1); blk_count = 0;
            ld_a(e, a);                                        /* rax = index       */
            e8(e,0x48); e8(e,0x3D); e32(e,img->n_funcs);      /* cmp rax, n_funcs  */
            check_or_trap(e, 0x82, TRAP_FUNC, i, 1, efix, &nefix);         /* jb on      */
            e8(e,0x48); e8(e,0x8B); e8(e,0x4F); e8(e,JC_CSP);  /* mov rcx,[rdi+csp] */
            e8(e,0x8B); e8(e,0x11);                            /* mov edx,[rcx]     */
            if (op == OP_CALLX) {
                e8(e,0x3B); e8(e,0x57); e8(e,JC_DEPTH);      /* cmp edx,[rdi+depth] */
                check_or_trap(e, 0x82, TRAP_CALL_DEPTH, i, 1, efix, &nefix);   /* jb on    */
            }
            add_steps(e, 1);                                  /* it retires        */
            e8(e,0x49); e8(e,0xB9); e64(e,(uint64_t)(uintptr_t)img->funcs); /* movabs r9 */
            e8(e,0x41); e8(e,0x8B); e8(e,0x04); e8(e,0x81);   /* mov eax,[r9+rax*4]*/
            if (op == OP_CALLX) {
                e8(e,0x4C); e8(e,0x8B); e8(e,0x47); e8(e,JC_CSTACK); /* mov r8,[rdi+cstack] */
                e8(e,0x41); e8(e,0xC7); e8(e,0x04); e8(e,0x90); e32(e,i + 1);
                                                   /* mov dword [r8+rdx*4], i+1 */
                e8(e,0xFF); e8(e,0xC2);                        /* inc edx           */
                e8(e,0x89); e8(e,0x11);                        /* mov [rcx], edx    */
            } else {
                e8(e,0x50);                                    /* push rax (target) */
                emit_restore(e);                               /* end this frame    */
                e8(e,0x58);                                    /* pop rax           */
            }
            CHAIN_JMP();                                     /* the chain         */
            break;
        }
        /* ---- tail T ----
         * End this frame as ret does (restore and clear what it saved), then
         * continue at T through the CHAIN, so T's door re-guards whatever the
         * restore rewrote. No push, no pop, and nothing to trap on. */
        case OP_TAIL:
            add_steps(e, blk_count); blk_count = 0;          /* tail retires */
            e8(e,0x48); e8(e,0x8B); e8(e,0x4F); e8(e,JC_CSP);  /* mov rcx,[rdi+csp] */
            e8(e,0x8B); e8(e,0x11);                            /* mov edx,[rcx]     */
            emit_restore(e);
            {
            uint32_t t = t_target(w, i);
            if (t >= lo && t < hi) {
                /* Same region: run the door's stub guards INLINE and jump to
                 * its pre-header label. That is the stub minus its prologue
                 * and epilogue; a failing guard still bails with pc = t and R15
                 * exact, as a mid-region pre-header guard does. */
                for (int k = 0, live = 0; k < ncache; k++)
                    if (GC(cache[k].reg, t) && !GS(cache[k].reg, t) && NEED(k, t)) {
                        emit_guard_set(e, cache, k, (uint32_t)live, stored, WN(t), t, efix, &nefix);
                        live |= 1 << k;
                    }
                WEB_GUARDS(0, t);
                e8(e,0xE9); bfix[nbfix].at = e->n; bfix[nbfix].target = t;
                bfix[nbfix].back = 0; nbfix++; e32(e,0);       /* jmp lbl_pre[t] */
            } else {
                e8(e,0xB8); e32(e,t);                          /* mov eax, target   */
                CHAIN_JMP();                                  /* the chain         */
            }
            }
            break;
        /* ---- save rA, rB ----
         * The fast path needs an allocated area, an unsaved frame and room.
         * A frame that saved already, or no room, traps `save` from an out-of-
         * line block. Without an area (its allocation at the first
         * entry failed) it leaves BEFORE counting, and the
         * interpreter executes the save itself: it allocates, or traps. */
        case OP_SAVE: {
            uint32_t n = (uint32_t)(b - a) + 1u;      /* a <= b, proved at load */
            size_t bail[1]; int nb = 0;
            add_steps(e, blk_count - 1); blk_count = 0;
            e8(e,0x48); e8(e,0x8B); e8(e,0x4F); e8(e,JC_SAVE);  /* mov rcx,[rdi+save] */
            e8(e,0x48); e8(e,0x85); e8(e,0xC9);                 /* test rcx, rcx      */
            e8(e,0x0F); e8(e,0x84); bail[nb++] = e->n; e32(e,0); /* jz bail           */
            e8(e,0x4C); e8(e,0x8B); e8(e,0x47); e8(e,JC_CSP);   /* mov r8,[rdi+csp]   */
            e8(e,0x41); e8(e,0x8B); e8(e,0x10);                 /* mov edx, [r8]      */
            e8(e,0x66); e8(e,0x83); e8(e,0xBC); e8(e,0x51); e32(e,SAVE_RANGE); e8(e,0x00);
                                              /* cmp word [rcx+rdx*2+range], 0 */
            check_or_trap(e, 0x84, TRAP_SAVE, i, 1, efix, &nefix);
            e8(e,0x8B); e8(e,0x01);                             /* mov eax, [rcx] (sp)*/
            e8(e,0x3D); e32(e,TRINE_SAVE_WORDS - n);            /* cmp eax, room      */
            check_or_trap(e, 0x86, TRAP_SAVE, i, 1, efix, &nefix);
            for (uint32_t k = 0; k < n; k++) {
                e8(e,0x4C); e8(e,0x8B); e8(e,0x8B); e32(e,RBX_DISP(a + k)); /* mov r9,[rbx+r] */
                e8(e,0x4C); e8(e,0x89); e8(e,0x8C); e8(e,0xC1); e32(e,SAVE_VAL + 8u * k);
                                              /* mov [rcx+rax*8+val+8k], r9     */
            }
            e8(e,0x05); e32(e,n);                               /* add eax, n         */
            e8(e,0x89); e8(e,0x01);                             /* mov [rcx], eax     */
            e8(e,0x66); e8(e,0xC7); e8(e,0x84); e8(e,0x51); e32(e,SAVE_RANGE);
            e8(e,(n << 8 | a) & 0xFF); e8(e,(n << 8 | a) >> 8); /* range = n<<8 | a   */
            add_steps(e, 1);                                    /* the save retires   */
            e8(e,0xE9); size_t done = e->n; e32(e,0);           /* jmp done           */
            if (e->n <= e->cap)
                for (int k = 0; k < nb; k++) {
                    int32_t rel = (int32_t)(e->n - (bail[k] + 4)); memcpy(e->b + bail[k], &rel, 4);
                }
            exit_to(e, i, efix, &nefix);    /* no area: the interpreter saves */
            if (e->n <= e->cap) {
                int32_t rel = (int32_t)(e->n - (done + 4)); memcpy(e->b + done, &rel, 4);
            }
            break;
        }
        default: break;    /* unreachable: the region only holds native ops */
        }
        if (ra_moved) {                                  /* the loop's values back in their registers */
            e->ra = ra_full;
#ifndef TRINE_JIT_CTL_RA_NORELOAD    /* CONTROL ONLY when defined: no load after an overwriting instruction */
            if (op != OP_CALL && op != OP_RET)
                for (unsigned r = 0; r < TRINE_NREG; r++)
                    if (ra_moved >> r & 1u) ld_file(e, (unsigned)ra_full->m[r], r);
#endif
        }
        /* a re-guarded reference was just written, and a use is ahead: check it again here. The block's
         * steps so far are counted first and an allocated loop is written back, so a failing check leaves for the
         * interpreter at i + 1 exactly as a pre-header guard leaves at its loop's head; the alias checks run
         * against the slots established here (needed, and not about to be guarded at i + 1's own pre-header). */
#ifndef TRINE_JIT_CTL_RG_NOREGUARD   /* CONTROL ONLY when defined: no check after a write */
        if (rgs && rgs[i - lo]) {
            int k = rgs[i - lo] - 1;
#ifndef TRINE_JIT_CTL_RG_NOFLUSH     /* CONTROL ONLY when defined: an allocated loop is not written back first */
            ra_flush(e, e->ra);
#endif
#ifndef TRINE_JIT_CTL_RG_NOCOUNT     /* CONTROL ONLY when defined: the steps so far are not counted first */
            add_steps(e, blk_count); blk_count = 0;
#endif
            uint32_t live = 0;
#ifndef TRINE_JIT_CTL_RG_NOALIAS     /* CONTROL ONLY when defined: no alias checks */
            for (int j = 0; j < ncache; j++)
                if (j != k && GC(cache[j].reg, i + 1) && !GS(cache[j].reg, i + 1) && NEED(j, i + 1)) live |= 1u << j;
#endif
            emit_guard_set(e, cache, k, live, stored, WN(i + 1), i + 1, efix, &nefix);
            if (e->ra) ra_reload(e, e->ra);
        }
#else
        (void)ra_reload;
#endif
        WEB_GUARDS(2, i);
    }
    /* fell out of the region's end */
    PROF_MARK(e, hi, 'X');
    add_steps(e, blk_count);
    if (e->ra) { RA_EXIT_FLUSH(); e->ra = NULL; }
    size_t lbl_end = 0;                                  /* the sentinel's entry lands here */
    if (hi == img->n_code) {
        /* the end of the code, the loader's sentinel: pc-overrun here, one step, after a one-step budget
         * check (a budget spent here stops at the sentinel, as the interpreter does). */
        lbl_end = e->n;
        budget_check(e, 1, hi, cold, &ncold);
        stop_at(e, 1, TRAP_PC_OVERRUN, 0, 0, hi, 0, efix, &nefix);
    } else
        exit_to(e, hi, efix, &nefix);
    /* a paged region's later parts each start a page (jit_x64.h, JIT_PAGED_WORDS) */
#ifndef TRINE_JIT_CTL_PART_NOALIGN  /* CONTROL ONLY when defined: no part starts a page; test_place must fail */
    const int paged = hi - lo >= JIT_PAGED_WORDS;
#else
    const int paged = 0;
#endif
    size_t part[6] = { start, 0, 0, 0, 0, 0 };
#define PART(K) do { if (paged) JIT_PAGE(e); part[K] = e->n; } while (0)
    PART(1);
    budget_exits(e, cold, ncold, efix, &nefix);
    PART(2);
    trap_exits(e, efix, &nefix);
    free(e->tc); e->tc = NULL;                           /* later checks go inline */
    PART(3);
    for (int k = 0; k < nrout; k++) {                    /* the rets' rare halves, in the rets' order */
        PROF_MARK(e, rout[k].pc, 'X');
        if (e->n <= e->cap) {
            int32_t rel = (int32_t)(e->n - (rout[k].halt + 4)); memcpy(e->b + rout[k].halt, &rel, 4);
        }
        /* empty: the run ends here, frame 0's saved registers put back first */
        const RegMap *ra_was = e->ra;
        e->ra = rout[k].ra;
        ra_flush(e, e->ra);
        emit_restore(e);                                 /* rdx = 0, frame 0 */
        stop_at(e, 1, TRINE_JIT_HALT, 0, 0, rout[k].pc, 0, efix, &nefix);
        e->ra = ra_was;
        emit_restore_cold(e, rout[k].cold, rout[k].back);   /* what this frame saved, and back */
    }

    PART(4);
    size_t epi = e->n;
#ifndef TRINE_JIT_NO_STEPS
    e8(e,0x4C); e8(e,0x03); e8(e,0x7F); e8(e,JC_STOP); /* add r15,[rdi+stop]: unbias */
    e8(e,0x4C); e8(e,0x01); e8(e,0x3E);        /* add [rsi], r15            */
#endif
#ifdef JIT_XMM_SAVE
    xmm_exit(e);                               /* the saved ones of xmm6-xmm15 back */
#endif
#ifndef TRINE_JIT_NO_REGALLOC
    e8(e,0x5D);                                /* pop rbp                   */
#endif
    e8(e,0x41); e8(e,0x5E); e8(e,0x41); e8(e,0x5D); e8(e,0x41); e8(e,0x5C);
                                               /* pop r14, r13, r12         */
    e8(e,0x41); e8(e,0x5F);                    /* pop r15                   */
    e8(e,0x5F); e8(e,0x5E); e8(e,0x5B);        /* pop rdi, rsi, rbx         */
    e8(e,0xC3);                                /* ret                       */
#ifdef TRINE_JIT_CTL_ENC_BAD       /* CONTROL ONLY when defined: an undefined opcode after the ret, never run */
    e8(e,0xD6);
#endif
#ifdef TRINE_JIT_CTL_ENC_MIDJUMP   /* CONTROL ONLY when defined: a jump into its own middle, never run */
    e8(e,0xE9); e32(e,(uint32_t)-4);
#endif

    /* ---- the CHAIN — eax = the guest pc to continue at ----
     * If that pc has native code, jump into its entry stub PAST the stub's
     * prologue. Every stub's prologue pushes the same registers and
     * loads the same three pointers, all already in place, so the chain keeps
     * this entry's stack and registers and only the stub's guards run. R15
     * carries on counting toward the same stop, so the target's budget checks
     * see every step since the entry from the interpreter. The final epilogue,
     * wherever it is, pops what the first prologue pushed and returns to C. If
     * the pc has no native code, the epilogue returns it and the interpreter
     * carries on there. */
    if (ncfix) {                      /* only under TRINE_JIT_ONE_CHAIN; else each site has a copy */
        size_t chain = e->n;
        emit_chain(e, efix, &nefix);
        if (e->n <= e->cap)
            for (int k = 0; k < ncfix; k++) {
                int32_t rel = (int32_t)(chain - (cfix[k] + 4));
                memcpy(e->b + cfix[k], &rel, 4);
            }
    }

    /* One entry stub per door: prologue, then jump to that instruction's
     * native code. The region head always gets one; so does every branch
     * target inside it, or a loop whose head is mid-region would re-enter the
     * interpreter on every iteration. (the door after a call or a
     * callx has its stub in the body, at the instruction, and none here.) */
    PART(5);
#undef PART
    if (e->place && e->b && hi - lo >= JIT_PAGED_WORDS) memcpy(e->place, part, sizeof part);
    for (uint32_t i = lo; i < hi; i++) {
        if (i != lo && !is_target[i]) continue;
        if (door[i - lo]) { entry[i] = (uint32_t)(base + door[i - lo] - 1) + 1u; continue; }
        size_t stub = e->n;
        PROF_MARK(e, i, 'S');
        emit_prologue(e);
#ifdef TRINE_JIT_CTL_CHAIN_NOGUARD
        /* CONTROL ONLY: an entry from C jumps over the next jmp to the guards; a chain lands ON it
         * and skips them. Never built into the engine; the suite must fail on it. */
        size_t ctl_over = e->n;
        e8(e,0xE9); e32(e,0);
        e8(e,0xE9); size_t ctl_at = e->n; e32(e,0);
        if (e->n <= e->cap) {
            int32_t rel = (int32_t)(lbl_pre[i - lo] - (ctl_at + 4)); memcpy(e->b + ctl_at, &rel, 4);
            rel = (int32_t)(e->n - (ctl_over + 5)); memcpy(e->b + ctl_over + 1, &rel, 4);
        }
#endif
        /* A door inside a loop is entered from the interpreter, bypassing the
         * pre-header — so the stub must establish the cached base itself.
         * `i == pre` is excluded because lbl_pre already carries that guard,
         * and the stub jumps there. */
        for (int k = 0, live = 0; k < ncache; k++)
            if (GC(cache[k].reg, i) && !GS(cache[k].reg, i) && NEED(k, i)) {
                emit_guard_set(e, cache, k, (uint32_t)live, stored, WN(i), i, efix, &nefix);
                live |= 1 << k;
            }
        WEB_GUARDS(0, i);
#ifndef TRINE_JIT_CTL_RA_NODOORLOAD   /* CONTROL ONLY when defined: a door inside a loop does not load it */
        /* part 3: a door inside an allocated loop (not its head, whose pre-header loads) loads it here */
        if (LOOP_OF(i) >= 0 && rmap[LOOP_OF(i)].head != i) ra_load(e, &rmap[LOOP_OF(i)]);
#endif
        e8(e,0xE9); size_t at = e->n; e32(e,0);
        if (e->n <= e->cap) {
            int32_t rel = (int32_t)(lbl_pre[i - lo] - (at + 4));
            memcpy(e->b + at, &rel, 4);
        }
        entry[i] = (uint32_t)(base + stub) + 1u;
    }
#ifndef TRINE_JIT_CTL_SENTINEL_NODOOR   /* CONTROL ONLY when defined: no entry at the sentinel */
    /* a region that ends at the code's end has an entry at the sentinel too, landing on its end-of-code stop:
     * a resume after a final host, or after a budget stop there, stays in compiled code. */
    if (lbl_end) {
        size_t stub = e->n;
        emit_prologue(e);
        e8(e,0xE9); size_t at = e->n; e32(e,0);
        if (e->n <= e->cap) { int32_t rel = (int32_t)(lbl_end - (at + 4)); memcpy(e->b + at, &rel, 4); }
        entry[hi] = (uint32_t)(base + stub) + 1u;
    }
#else
    (void)lbl_end;                          /* the control builds under -Werror again */
#endif

    if (e->n <= e->cap) {
        for (int i = 0; i < nbfix; i++) {
            size_t dst = bfix[i].back ? lbl[bfix[i].target - lo]
                                      : lbl_pre[bfix[i].target - lo];
            int32_t rel = (int32_t)(dst - (bfix[i].at + 4));
            memcpy(e->b + bfix[i].at, &rel, 4);
        }
        for (int i = 0; i < nefix; i++) {
            int32_t rel = (int32_t)(epi - (efix[i] + 4));
            memcpy(e->b + efix[i], &rel, 4);
        }
    }
    free(lbl); free(lbl_pre); free(bfix); free(efix); free(cfix); free(cold); free(loop_end); free(door); free(rout);
#ifdef TRINE_JIT_COUNT_LIFE
    free(lwr); free(lkl); free(lhd);
#endif
    free(gsite); free(gcov); free(rmap); free(loop_of); free(rview); free(view_of); free(need); free(rgs); free(slv);
#ifdef TRINE_JIT_COUNT_WEB
    free(pl.wv); free(pl.wg); free(pl.we);
#endif
#undef GS
#undef GC
#undef LOOP_OF
#undef NEED
#undef WN
#undef SLIVE
#undef RA_EXIT_FLUSH
#undef CHAIN_JMP
    return e->n - start;
}

#endif
