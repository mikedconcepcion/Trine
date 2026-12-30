/* The JIT: the ways out of compiled code -- exits, the prologue, budget stops and trap blocks. */
#include "jit_x64.h"

#ifdef TJIT_X64

/* one more exit in the region's list (emit_region's efix), which emit_region sized by JIT_EXITS_PER_WORD. A
 * full list takes no more and marks the compile (e->over): the driver then compiles nothing and the program
 * runs interpreted, as past the code ceiling. */
static void efix_put(Emit *e, size_t *efix, int *nefix)
{
#ifndef TRINE_JIT_CTL_EXITS_OPEN
    if ((size_t)*nefix >= e->efcap) { e->over = 1; return; }
#endif
    efix[(*nefix)++] = e->n;
}

/* The region's other three lists, bounded as its exits are. Each is called where a jump's opcode was
 * just emitted: it notes the jump's place and emits the four bytes that are filled in later. bfix: a jump to a place
 * in the region, one a word at most; cfix: a jump to the region's one chain, the same; cold: a budget check's way out,
 * two a word at most. A full list takes no more and marks the compile (e->over), and the program runs interpreted. No
 * program is known that fills one; before 1.1.1 the appends wrote without looking. */
static int jfix_room(Emit *e, int n, int cap)
{
#ifndef TRINE_JIT_CTL_LISTS_OPEN    /* CONTROL ONLY when defined: the appends unchecked, as before */
    if (n >= cap) { e->over = 1; return 0; }
#else
    (void)e; (void)n; (void)cap;
#endif
    return 1;
}

void bfix_put(Emit *e, Fix *bfix, int *nbfix, uint32_t target, int back)
{
    if (jfix_room(e, *nbfix, e->jcap)) bfix[(*nbfix)++] = (Fix){ .at = e->n, .target = target, .back = back };
    e32(e, 0);
}

void cfix_put(Emit *e, size_t *cfix, int *ncfix)
{
    if (jfix_room(e, *ncfix, e->jcap)) cfix[(*ncfix)++] = e->n;
    e32(e, 0);
}

void cold_put(Emit *e, Cold *cold, int *ncold, uint32_t pc)
{
    if (jfix_room(e, *ncold, 2 * e->jcap)) cold[(*ncold)++] = (Cold){ .at = e->n, .pc = pc, .ra = e->ra };
    e32(e, 0);
}

/* leave the region: set the resume pc and jump to the epilogue */
void exit_to(Emit *e, uint32_t pc, size_t *fix, int *nfix)
{
    e8(e,0xB8); e32(e,pc);                    /* mov eax, pc               */
    e8(e,0xE9); efix_put(e, fix, nfix); e32(e,0); /* jmp epilogue          */
}

/* a branch that LEAVES its region goes through the CHAIN, as a tail out of the region already did.
 * When the target has native code (another region's door) it carries on there, through that door's
 * guards; when it has none (a non-native op) the chain finds no entry and returns the pc, as exit_to did.
 *
 * Before this, every such branch returned to the interpreter, which ran from the target to the NEXT branch
 * before trying native code again. Callers flush the block's steps first, so R15 is exact when the target's
 * budget check reads it. Bails, budget stops and trap exits still leave through the epilogue: a bail chained
 * back to its own door would fail the same guard forever. */
void branch_out(Emit *e, uint32_t pc, size_t *efix, int *nefix, size_t *cfix, int *ncfix)
{
#ifdef TRINE_JIT_NO_BRANCH_CHAIN
    (void)cfix; (void)ncfix;
    exit_to(e, pc, efix, nefix);
#else
    e8(e,0xB8); e32(e,pc);                         /* mov eax, pc   */
#ifdef TRINE_JIT_CTL_CHAIN_MISCOUNT
    e8(e,0x49); e8(e,0xFF); e8(e,0xCF);            /* dec r15: CONTROL ONLY, a chain that loses a step */
#endif
#ifdef TRINE_JIT_ONE_CHAIN
    (void)efix; (void)nefix;
    e8(e,0xE9); cfix_put(e, cfix, ncfix);         /* jmp chain     */
#else
    (void)cfix; (void)ncfix;
    emit_chain(e, efix, nefix);                    /* its own copy */
#endif
#endif
}

/* If that pc has native code, jump into its entry stub just past the stub's prologue (emit_region says why);
 * if not, leave through the epilogue with eax, and the interpreter carries on there. Uses r8-r10. */
void emit_chain(Emit *e, size_t *efix, int *nefix)
{
    PROF_MARK(e, 0, 'C');
#ifdef TRINE_JIT_CTL_CHAIN_NEXTPC   /* CONTROL ONLY: go on one instruction late */
    e8(e,0xFF); e8(e,0xC0);                             /* inc eax            */
#endif
    e8(e,0x4C); e8(e,0x8B); e8(e,0x47); e8(e,JC_ENTRY); /* mov r8,[rdi+entry] */
    e8(e,0x45); e8(e,0x8B); e8(e,0x0C); e8(e,0x80);     /* mov r9d,[r8+rax*4] */
    e8(e,0x45); e8(e,0x85); e8(e,0xC9);                 /* test r9d, r9d      */
    e8(e,0x0F); e8(e,0x84); efix_put(e, efix, nefix); e32(e,0); /* jz epilogue */
    e8(e,0x4C); e8(e,0x8B); e8(e,0x57); e8(e,JC_CODE);  /* mov r10,[rdi+code] */
#ifdef TRINE_JIT_CTL_CHAIN_NOGUARD
    /* CONTROL ONLY: land 5 bytes further, on the stub's guard-free jmp (emit_region's stubs) */
    e8(e,0x4B); e8(e,0x8D); e8(e,0x44); e8(e,0x0A); e8(e,(uint8_t)(prologue_len() + 4u));
#else
    e8(e,0x4B); e8(e,0x8D); e8(e,0x44); e8(e,0x0A); e8(e,(uint8_t)(prologue_len() - 1u));
#endif
                                          /* lea rax,[r10+r9-1+prologue]: past it */
    e8(e,0xFF); e8(e,0xE0);                             /* jmp rax            */
    PROF_END(e);
}

/* Pinned: RBX = register file, RSI = step counter, RDI = TrineJitCtx,
 * R15 = block-step accumulator. RAX/RCX/RDX/R8-R11 are scratch.
 * RBX, RSI, RDI and R15 are callee-saved in both ABIs, so all four are
 * pushed. */
void emit_prologue(Emit *e)
{
    e8(e,0x53); e8(e,0x56); e8(e,0x57);       /* push rbx, rsi, rdi        */
    e8(e,0x41); e8(e,0x57);                   /* push r15                  */
    e8(e,0x41); e8(e,0x54); e8(e,0x41); e8(e,0x55); e8(e,0x41); e8(e,0x56);
                                              /* push r12, r13, r14        */
#ifndef TRINE_JIT_NO_REGALLOC
    e8(e,0x55);                               /* push rbp: an allocated loop may use it (part 3) */
#endif
#ifdef JIT_XMM_SAVE
    xmm_enter(e);                             /* room for xmm6-xmm15, the caller's on Win64 */
#endif
#if defined(_WIN32)
    /* args: rcx=regs, rdx=steps, r8=ctx. No destination aliases a later
     * source, so the order is free. */
    e8(e,0x48); e8(e,0x89); e8(e,0xCB);       /* mov rbx, rcx  (regs)      */
    e8(e,0x48); e8(e,0x89); e8(e,0xD6);       /* mov rsi, rdx  (steps)     */
    e8(e,0x4C); e8(e,0x89); e8(e,0xC7);       /* mov rdi, r8   (ctx)       */
#else
    /* args: rdi=regs, rsi=steps, rdx=ctx. rbx MUST be taken from rdi before
     * rdi is overwritten. */
    e8(e,0x48); e8(e,0x89); e8(e,0xFB);       /* mov rbx, rdi  (regs)      */
    e8(e,0x48); e8(e,0x89); e8(e,0xD7);       /* mov rdi, rdx  (ctx)       */
#endif
    /* R15 starts at MINUS the steps this entry may retire, so the
     * budget check is one compare against a constant; the flushes add the
     * stop back. Without a budget the stop is 2^62, never reached. */
    e8(e,0x4C); e8(e,0x8B); e8(e,0x7F); e8(e,JC_STOP);  /* mov r15,[rdi+stop] */
    e8(e,0x49); e8(e,0xF7); e8(e,0xDF);                 /* neg r15            */
}

/* The prologue's length, the same for every stub in this build: a chain enters a stub just past it. */
size_t prologue_len(void)
{
    uint8_t t[64];                    /* no static cache: JITs build on any thread */
    Emit x = { .b = t, .n = 0, .cap = sizeof t };
    emit_prologue(&x);
    return x.n;
}

/* code runs on only if the budget covers what it may retire before
 * the next check. R15 holds the steps this region has retired MINUS ctx->stop
 * (every earlier block flushed), so it continues only if R15 + len <= 0, that
 * is R15 <= -len: one compare with a constant. Otherwise it exits to the
 * interpreter at that word, which steps exactly to the budget's end. An
 * over-count only exits earlier, which is exact; an under-count would be a
 * bug. Unbounded runs pass a stop of 2^62. */

void budget_check(Emit *e, uint32_t len, uint32_t pc, Cold *cold, int *ncold)
{
#ifdef TRINE_JIT_NO_BUDGET     /* MEASUREMENT ONLY: prices the check; budgets break */
    (void)e; (void)len; (void)pc; (void)cold; (void)ncold; return;
#endif
    e8(e,0x49); e8(e,0x81); e8(e,0xFF); e32(e,(uint32_t)-(int32_t)len); /* cmp r15,-len */
    e8(e,0x0F); e8(e,0x8F); cold_put(e, cold, ncold, pc);               /* jg  cold exit */
}

/* The exits, after the body: each lands here and leaves at its pc. */
void budget_exits(Emit *e, const Cold *cold, int ncold, size_t *efix, int *nefix)
{
    for (int k = 0; k < ncold; k++) {
        if (e->n <= e->cap) {
            int32_t rel = (int32_t)(e->n - (cold[k].at + 4));
            memcpy(e->b + cold[k].at, &rel, 4);
        }
#ifndef TRINE_JIT_CTL_RA_NOBUDGETFLUSH   /* CONTROL ONLY when defined: a budget stop loses the loop's registers */
        ra_flush(e, cold[k].ra);         /* a stop inside an allocated loop writes it back */
#endif
        exit_to(e, cold[k].pc, efix, nefix);
    }
}

/* Emit one check's branch to its trap block. The trap block writes the code to
 * ctx->trap and exits with the faulting pc.
 *
 * `cc_over` is the condition for CONTINUING (the inverse of the failure), so
 * the caller states the failure and the inverse is written here once.
 *
 * inside a region the block goes OUT OF LINE, after the region's body (trap_exits), and the check branches to
 * it on FAILURE (cc_over ^ 1, the x86 condition's inverse): a passing check falls through. */
void check_or_trap(Emit *e, unsigned cc_over, uint32_t code,
                          uint32_t pc, uint32_t blk, size_t *efix, int *nefix)
{
    if (e->tc && e->ntc < e->tccap) {
        TrapCold *t = &e->tc[e->ntc++];
        e8(e,0x0F); e8(e,cc_over ^ 1u); t->at = e->n; e32(e,0);
        t->pc = pc; t->blk = blk; t->code = code; t->ra = e->ra; t->lent = 0;
        return;
    }
#ifndef TRINE_JIT_CTL_TC_OLD
    /* a region's list is full. The check below is written inline, where a region check has no entry to
     * carry its lent mark (check_region), so the compile is marked and nothing of it is kept: the program runs
     * interpreted. Until then a reference into lent memory trapped span there. */
    if (e->tc) e->over = 1;
#endif
    e8(e,0x0F); e8(e,cc_over); size_t over = e->n; e32(e,0);
    /* The block's instruction count is normally added at the block's END, so a
     * trap would exit before it and under-report by exactly the instructions
     * run so far. The interpreter counts the TRAPPING instruction (it consumed
     * its budget slot), and `blk` already includes it — so adding it here makes
     * the two agree exactly, which the conformance suite caught to the step. */
    add_steps(e, blk);
    ra_flush(e, e->ra);     /* never set here today: inline checks run outside allocated loops */
    if (code) {
        e8(e,0xC7); e8(e,0x47); e8(e,JC_TRAP); e32(e,code);   /* mov [rdi+24],code */
        e8(e,0xB8); e32(e,pc);                              /* mov eax, pc       */
        e8(e,0xE9); efix_put(e, efix, nefix); e32(e,0);      /* jmp epilogue      */
    } else
        bail_to(e, pc, efix, nefix);                        /* 0 bails; to the twin */
    if (e->n <= e->cap) {
        int32_t rel = (int32_t)(e->n - (over + 4));
        memcpy(e->b + over, &rel, 4);
    }
}

/* one trap block: flush, count, set the code, leave at the pc. */
void trap_block(Emit *e, const TrapCold *t, uint32_t code, size_t *efix, int *nefix)
{
#ifndef TRINE_JIT_CTL_RA_NOTRAPFLUSH     /* CONTROL ONLY when defined: a trap loses the loop's registers */
    ra_flush(e, t->ra);                  /* a trap inside an allocated loop writes it back */
#endif
    add_steps(e, t->blk);                                  /* see above      */
    if (!code) { bail_to(e, t->pc, efix, nefix); return; } /* a bail goes on in the twin */
    e8(e,0xC7); e8(e,0x47); e8(e,JC_TRAP); e32(e,code);    /* mov [rdi+24],code */
    e8(e,0xB8); e32(e,t->pc);                              /* mov eax, pc    */
    e8(e,0xE9); efix_put(e, efix, nefix); e32(e,0);         /* jmp epilogue   */
}

/* room for one more failure jump. No memory for more: the compile is marked (e->over), as by a full list of
 * exits; the driver then compiles nothing and the program runs interpreted. */
static int twin_room(Emit *e, TwinFix *t)
{
    if (t->n < t->cap) return 1;
#ifdef TRINE_JIT_CTL_TWIN_NOGROW    /* CONTROL ONLY when defined: the list never grows past its first room */
    if (t->cap) { e->over = 1; return 0; }
#endif
    int cap = !t->cap ? 1024 : t->cap > t->lim / 2 ? t->lim : t->cap * 2;
    if (cap > t->lim) cap = t->lim;
#ifdef TRINE_JIT_CTL_TWIN_FULL
    cap = t->lim;
#endif
    size_t *at = realloc(t->at, (size_t)cap * sizeof *at);
    if (at) t->at = at;
    uint32_t *pc = realloc(t->pc, (size_t)cap * sizeof *pc);
    if (pc) t->pc = pc;
    if (!at || !pc) { e->over = 1; return 0; }
    t->cap = cap;
    return 1;
}

/* a bail, the steps counted and the register file current: in a region with a twin, jump to the twin at `pc`
 * (marking pc as one of the twin's doors; the driver aims the jump); else leave for the interpreter at pc. */
void bail_to(Emit *e, uint32_t pc, size_t *efix, int *nefix)
{
    TwinFix *t = e->tw;
#ifdef TRINE_JIT_CTL_BAIL_NEXT     /* CONTROL ONLY when defined: the twin entered one instruction late */
    if (t && pc + 1 < t->hi) pc++;
#endif
#ifdef TRINE_JIT_CTL_BAIL_OUT
    if (t && !(pc == t->lo || t->door[pc])) t = NULL;
#endif
    if (t && pc >= t->lo && pc < t->hi && t->n < t->lim && twin_room(e, t)) {
        if (t->mark) t->mark[pc] = 1;
        e8(e,0xE9); t->at[t->n] = e->n; t->pc[t->n++] = pc; e32(e,0);   /* jmp the twin's door */
        return;
    }
    e8(e,0xB8); e32(e,pc);                                 /* mov eax, pc    */
    e8(e,0xE9); efix_put(e, efix, nefix); e32(e,0);         /* jmp epilogue   */
}

/* a stop compiled code makes itself, where it had handed the pc to the interpreter to run the instruction:
 * `steps` counted (the instruction's own included), an allocated loop's registers written back unless `flush` is 0,
 * the code set (TRINE_JIT_HALT for a halt or a top-level ret) and, for trap and host, K; then it leaves at pc. */
void stop_at(Emit *e, uint32_t steps, uint32_t code, int has_arg, uint32_t arg, uint32_t pc, int flush,
             size_t *efix, int *nefix)
{
    add_steps(e, steps);
    if (flush) ra_flush(e, e->ra);
    e8(e,0xC7); e8(e,0x47); e8(e,JC_TRAP); e32(e,code);                 /* mov dword [rdi+24], code */
    if (has_arg) { e8(e,0xC7); e8(e,0x47); e8(e,JC_ARG); e32(e,arg); }  /* mov dword [rdi+28], K    */
    exit_to(e, pc, efix, nefix);
}

void patch_here(Emit *e, size_t at)
{
    if (e->n <= e->cap) { int32_t rel = (int32_t)(e->n - (at + 4)); memcpy(e->b + at, &rel, 4); }
}

/* the out-of-line trap blocks, after the region's body.
 *
 * a region check marked `lent` lands on a detour first. R10 holds the offset and R8 the length (RCX at
 * copy's check). If [off - 8, off + len) lies in the lent bytes (the one compare trine_lent_ok makes, on
 * off - (2^31 + 8) in 32 bits), a read adds ctx->lent_delta to R10 and goes back to the instruction after its
 * region check: from there memory + R10 is the lent payload, so the span, header, generation and epoch checks
 * and the address run unchanged. A write traps `readonly` there, unless the same value is also below
 * ctx->lent_wend (a writable lend), when it goes back as a read does; anything else traps `span`. */
void trap_exits(Emit *e, size_t *efix, int *nefix)
{
    for (int k = 0; k < e->ntc; k++) {
        const TrapCold *t = &e->tc[k];
        patch_here(e, t->at);
        if (t->lent) {
            if (t->lent & LENT_COPY)
                EB(e, 0x45,0x8D,0x82,0xF8,0xFF,0xFF,0x7F,      /* lea r8d,[r10+0x7FFFFFF8] */
                      0x49,0x01,0xC8,                          /* add r8, rcx             */
                      0x4C,0x3B,0x47,JC_LENT_END);             /* cmp r8,[rdi+88]         */
            else
                EB(e, 0x45,0x8D,0x8A,0xF8,0xFF,0xFF,0x7F,      /* lea r9d,[r10+0x7FFFFFF8] */
                      0x4D,0x01,0xC1,                          /* add r9, r8              */
                      0x4C,0x3B,0x4F,JC_LENT_END);             /* cmp r9,[rdi+88]         */
            /* the traps lie behind the jump back, so an access into lent memory takes two jumps
             * (here, and back) where it took three: the same compares in the same order. */
            e8(e,0x0F); e8(e,0x83); size_t sp = e->n; e32(e,0);   /* jae: not in the lent bytes */
            size_t ro = 0;
#ifndef TRINE_LEND_CTL_WRITABLE  /* CONTROL ONLY when defined: writes reach lent bytes */
            if (t->lent & LENT_WRITE) {
                if (t->lent & LENT_COPY) EB(e, 0x4C,0x3B,0x47,JC_LENT_WEND);   /* cmp r8,[rdi+104] */
                else                     EB(e, 0x4C,0x3B,0x4F,JC_LENT_WEND);   /* cmp r9,[rdi+104] */
                e8(e,0x0F); e8(e,0x83); ro = e->n; e32(e,0);                  /* jae: read-only   */
            }
#endif
            EB(e, 0x4C,0x03,0x57,JC_LDELTA);                   /* add r10,[rdi+96]        */
            e8(e,0xE9); e32(e,(uint32_t)(int32_t)((t->at + 4) - (e->n + 4)));  /* jmp back */
            patch_here(e, sp);
            trap_block(e, t, TRAP_SPAN, efix, nefix);
            if (ro) { patch_here(e, ro); trap_block(e, t, TRAP_READONLY, efix, nefix); }
            continue;
        }
        trap_block(e, t, t->code, efix, nefix);
    }
}

#endif
