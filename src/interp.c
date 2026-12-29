/* The scalar interpreter.
 *
 * Every operation below has DEFINED semantics — there is no C undefined
 * behaviour in this file, and the definitions were chosen so a future JIT
 * emitting native instructions produces bit-identical results without
 * compensating code. Where hardware already defines a
 * behaviour (shift-amount masking), Trine adopts it rather than inventing a
 * tidier rule the JIT would then have to pay for.
 *
 * The dispatch loop carries no pc bounds check and no register-range check:
 * the first is unnecessary because the loader appends a sentinel,
 * the second because a 6-bit field cannot name a register that does not exist.
 * Those are the two checks a naive interpreter pays per instruction.
 */
#include "trine_int.h"
#include <stdlib.h>
#include <string.h>
#ifdef TRINE_FLOAT
#include <math.h>                /* sqrt */
#endif

/* Wrapping two's-complement arithmetic, spelled through uint64_t so signed
 * overflow is never undefined. The ISA specifies wrapping (SPEC.md). */
#define SADD(x, y) ((int64_t)((uint64_t)(x) + (uint64_t)(y)))
#define SSUB(x, y) ((int64_t)((uint64_t)(x) - (uint64_t)(y)))
#define SMUL(x, y) ((int64_t)((uint64_t)(x) * (uint64_t)(y)))
#define SNEG(x)    ((int64_t)(0u - (uint64_t)(x)))

/* Arithmetic right shift written out, because C's >> on a negative signed
 * value is implementation-defined. */
static inline int64_t sar64(int64_t v, uint64_t s)
{
    s &= 63u;                                   /* defined masking, see ISA */
    if (v >= 0) return (int64_t)((uint64_t)v >> s);
    return (int64_t)~((~(uint64_t)v) >> s);
}
static inline int64_t shl64(int64_t v, uint64_t s)
{ return (int64_t)((uint64_t)v << (s & 63u)); }
static inline int64_t shr64(int64_t v, uint64_t s)
{ return (int64_t)((uint64_t)v >> (s & 63u)); }

#ifdef TRINE_FLOAT
/* ---- floating point: optional, and deterministic where it exists ----
 * The conformance suite compares BYTES across three platforms, so "the answer
 * is right" is not enough here -- it has to be the same answer everywhere.
 * IEEE-754 gives that for +,-,*,/ under a fixed rounding mode, which is why
 * only those four are primitive. The three places it does NOT give it are
 * handled explicitly rather than inherited: */
#define F_CANON_NAN 0x7FF8000000000000ull      /* one quiet NaN, chosen once */

static double f_of(int64_t bits)
{ double d; memcpy(&d, &bits, 8); return d; }

static int64_t bits_of(double d)
{
    int64_t b;
    memcpy(&b, &d, 8);
    /* != itself is the NaN test that needs no library and no classification
     * table. Canonicalise here, once, so no other site has to remember. */
    if (d != d) { uint64_t c = F_CANON_NAN; memcpy(&b, &c, 8); }
    return b;
}
#endif

/* the JIT counts from minus its stop, so the stop must fit 63 bits;
 * 2^62 steps is far past any run. */
#define JIT_STOP_MAX ((uint64_t)1 << 62)
#define TRAP(code) do { vm->trap = (code); vm->trap_pc = pc; goto done; } while (0)

/* Loads sign-extend; stores truncate. memcpy rather than a cast through a
 * typed pointer, so unaligned access is DEFINED instead of being
 * undefined behaviour that happens to work on x86. The compiler turns these
 * into single instructions. */
#define MEM_LOAD(T, W) do {                                                   \
        uint8_t *p; int t_ = trine_deref(&vm->mem, R[b], t_u12(w), (W), &p);  \
        if (t_) TRAP(t_);                                                     \
        T v_; memcpy(&v_, p, sizeof v_); R[a] = (int64_t)v_;                  \
    } while (0); break

#define MEM_STORE(T, W) do {                                                  \
        uint8_t *p; int t_ = trine_deref_w(&vm->mem, R[a], t_u12(w), (W), &p);\
        if (t_) TRAP(t_);                                                     \
        T v_ = (T)R[b]; memcpy(p, &v_, sizeof v_);                            \
    } while (0); break

/* ---- embedding ----
 * A host enters repeatedly with state intact: a game loop stepping one frame, a server answering one query.
 * `trine_vm_new` (vm.c) allocates the guest region once and `trine_vm_call` enters at a caller-chosen pc with
 * **memory and registers intact**.
 *
 * Retired steps ACCUMULATE across calls, so `vm->steps` remains the total the
 * VM has ever executed. */
/* `ret` and `tail` both end a frame, so they share this. */
static void restore_frame(TrineVM *vm, int64_t *R)
{
    TrineSave *S = vm->mem.save;
    if (!S || !S->range[vm->csp]) return;
    unsigned rg = S->range[vm->csp], a0 = rg & 0xFFu, n = rg >> 8;
    S->sp -= n;
    memcpy(&R[a0], &S->val[S->sp], (size_t)n * sizeof R[0]);
    S->range[vm->csp] = 0;
}

static int vm_exec(TrineVM *vm, uint32_t entry_pc, uint64_t max_steps);

int trine_vm_call(TrineVM *vm, uint32_t entry_pc, uint64_t max_steps)
{
    /* an entry outside the code would be read before any check. */
    if (entry_pc >= vm->img->n_code) return TRINE_REFUSED;
    /* the frames the last run left live, 0 to its depth. A frame's range is written by `save` at the
     * current frame and cleared by the `ret` or `tail` that ends it, so every frame above already holds 0. */
    size_t live = vm->csp < vm->depth ? vm->csp : vm->depth;
#ifndef TRINE_VM_CTL_SAVESHORT      /* CONTROL ONLY when defined: the clearing one frame short */
    live++;
#endif
    vm->csp = 0;
    /* the call stack starts empty, so must every frame's save. A previous call that trapped mid-frame would
     * otherwise leave a range for a future `ret` at that depth to restore. */
    if (vm->mem.save) {
        vm->mem.save->sp = 0;
        memset(vm->mem.save->range, 0, live * sizeof vm->mem.save->range[0]);
    }
    return vm_exec(vm, entry_pc, max_steps);
}

/* continue after `host K`. Unlike a call, the call stack and the
 * save area are KEPT: the request may come from inside any frame, and that
 * frame's `ret` must still find its caller and its saved registers. Only a
 * host stop can be resumed, and only at a `host` of this image: a host that
 * rewrote trap_pc, or passed another image, is refused rather than sent to an
 * arbitrary pc. */
int trine_vm_resume(TrineVM *vm, uint64_t max_steps)
{
    const TrineImage *img = vm->img;
    /* a budget stop resumes too, AT the instruction it did not run.
     * That may be the sentinel (n_code), which then traps pc-overrun. */
    if (vm->trap == TRAP_STEP_BUDGET && vm->trap_pc <= img->n_code)
        return vm_exec(vm, vm->trap_pc, max_steps);
    if (vm->trap != TRAP_HOST || vm->trap_pc >= img->n_code ||
        T_OP(img->code[vm->trap_pc]) != OP_HOST)
        return TRINE_REFUSED;
    return vm_exec(vm, vm->trap_pc + 1, max_steps);
}

static uint64_t verb_extra(const TrineMem *m, int64_t desc);   /* below vm_exec */
/* a copy's steps past its first: ceil(n / 64), or none for an n past
 * any span, which traps span at the cost of one step. */
static inline uint64_t copy_extra(uint64_t n) { return n > TRINE_MAX_OBJ ? 0 : (n + 63) / 64; }
/* a span reduction's steps past its first: ceil(n / 8), or none for an n past any object (8-byte
 * elements: at most TRINE_MAX_OBJ / 8), which traps span at the cost of one step. */
static inline uint64_t span_extra(uint64_t n) { return n > TRINE_MAX_OBJ / 8 ? 0 : (n + 7) / 8; }
static inline int is_span(uint8_t op) { return op >= OP_VSUM64 && op <= OP_VMAXF; }
/* the 4-byte forms. Their steps are the 8-byte forms' by element; vmin.i32, vmax.i32 and vsel.i32 take
 * up to 16,383 elements (an object's bytes / 4), vi2f.i32 up to 8,191 (its destination is 8 bytes an element). */
static inline uint64_t span_extra32(uint64_t n) { return n > TRINE_MAX_OBJ / 4 ? 0 : (n + 7) / 8; }
static inline int is_span32(uint8_t op) { return op == OP_VMIN32 || op == OP_VMAX32 || op == OP_VSEL32; }
/* a dot product's, the same with binary32 (at most TRINE_MAX_OBJ / 4 elements); n is in rA. */
static inline uint64_t vdot_extra(uint64_t n) { return n > TRINE_MAX_OBJ / 4 ? 0 : (n + 7) / 8; }
static inline int is_vdot(uint8_t op) { return op >= OP_VDOT && op <= OP_VDOT2X; }
/* vdot2n.f32x16, n rows of d elements: none of d, n and n x d above a dot product's 16,383; its steps
 * a dot product's by element, over all the rows. */
static inline int vdotn_fits(uint64_t d, uint64_t n)
{ return d <= TRINE_MAX_OBJ / 4 && n <= TRINE_MAX_OBJ / 4 && n * d <= TRINE_MAX_OBJ / 4; }
static inline uint64_t vdotn_extra(uint64_t d, uint64_t n) { return vdotn_fits(d, n) ? (n * d + 7) / 8 : 0; }
/* IEEE 754's totalOrder as a signed order: a negative number's magnitude bits flipped. Its own inverse. */
static inline int64_t span_key(int64_t x) { return x ^ (int64_t)((uint64_t)(x >> 63) >> 1); }
/* vmap and vzip, elementwise: steps as a span reduction's; op 0 add, 1 sub, 2 mul (low 64), 3 min, 4 max
 * (signed), 5 and, 6 or, 7 xor, all wrapping. */
static inline int is_vew(uint8_t op) { return op == OP_VMAP64 || op == OP_VZIP64; }
static inline int64_t vew_op(int64_t x, int64_t y, uint64_t op)
{
    switch (op) {
    case 0:  return (int64_t)((uint64_t)x + (uint64_t)y);
    case 1:  return (int64_t)((uint64_t)x - (uint64_t)y);
    case 2:  return (int64_t)((uint64_t)x * (uint64_t)y);
    case 3:  return x < y ? x : y;
    case 4:  return x > y ? x : y;
    case 5:  return x & y;
    case 6:  return x | y;
    default: return x ^ y;
    }
}
/* vsel's steps are a span reduction's; n is in rC as well. */
static inline int is_vsel(uint8_t op) { return op == OP_VSEL64 || op == OP_VSELF; }
#ifdef TRINE_FLOAT
/* vgroup's rows (trine_int.h, SPEC.md): t the table, k and v the keys and the values, already checked.
 * -> the rows taken; *groups the count of slots first met. The compiled loop keeps a run's rows and aggregate in
 * machine registers; the operations and their order are these. */
static uint64_t vgroup_run(uint8_t *t, const uint8_t *k, const uint8_t *v, uint64_t n, uint64_t op, uint64_t slots,
                           uint64_t least, uint64_t first, uint64_t *groups)
{
    uint64_t g = *groups, i;
    for (i = 0; i < n; i++) {
        int64_t kb, vb, ab; double d;
        memcpy(&kb, k + 8 * i, 8); memcpy(&d, &kb, 8);
        if (d != d || d >= 9223372036854775808.0 || d < -9223372036854775808.0) break;
        int64_t w = (int64_t)d;
        double back = (double)w;
        if (memcmp(&back, &kb, 8) != 0) break;                /* a fraction, a -0 */
        uint64_t j = (uint64_t)w - least;
        if (j >= slots) break;
        uint8_t *s = t + 16 * j;
        uint32_t rows; memcpy(&rows, s, 4);
        memcpy(&vb, v + 8 * i, 8);
        if (rows == 0) {
            uint32_t f = (uint32_t)(first + i);
            memcpy(s + 4, &f, 4);
            if (g < slots) { uint32_t j32 = (uint32_t)j; memcpy(t + 16 * slots + 4 * g, &j32, 4); }
            g++;
            if (op >= 2) memcpy(s + 8, &vb, 8);
        }
        rows++; memcpy(s, &rows, 4);
        memcpy(&ab, s + 8, 8);
        if (op == 1) ab = bits_of(f_of(ab) + f_of(vb));
        else if (op == 2) { if (f_of(vb) < f_of(ab)) ab = vb; }
        else if (op == 3) { if (f_of(ab) < f_of(vb)) ab = vb; }
        memcpy(s + 8, &ab, 8);
    }
    *groups = g;
    return i;
}
#endif
/* vsel itself, the reference: the indices of the elements whose key lies in [lo, hi], ascending, to `out` (NULL:
 * none written); returns their count. */
static uint64_t vsel_run(uint8_t op, const uint8_t *p, uint64_t n, int64_t lo, int64_t hi, uint8_t *out)
{
    uint64_t cnt = 0;
    for (uint64_t i = 0; i < n; i++) {
        int64_t x;
        memcpy(&x, p + 8 * i, 8);
        if (op == OP_VSELF) x = span_key(x);
        if (x < lo || x > hi) continue;
        if (out) { uint32_t v = (uint32_t)i; memcpy(out + 4 * cnt, &v, 4); }
        cnt++;
    }
    return cnt;
}
/* The reduction itself, the reference every compiled one is held to: the elements in order, one at a time. */
static int64_t span_reduce(uint8_t op, const uint8_t *p, uint64_t n)
{
    int64_t acc = op == OP_VSUM64 ? 0 : (op == OP_VMIN64 || op == OP_VMINF) ? INT64_MAX : INT64_MIN;
    for (uint64_t i = 0; i < n; i++) {
        int64_t x;
        memcpy(&x, p + 8 * i, 8);
        if (op == OP_VMINF || op == OP_VMAXF) x = span_key(x);
        if (op == OP_VSUM64) acc = (int64_t)((uint64_t)acc + (uint64_t)x);
        else if (op == OP_VMIN64 || op == OP_VMINF) { if (x < acc) acc = x; }
        else if (x > acc) acc = x;
    }
    return op == OP_VMINF || op == OP_VMAXF ? span_key(acc) : acc;
}
/* compiled code adds lent_delta to an offset that lands in the lent bytes, so that memory + offset
 * is the lent address; computed on integers, never as an out-of-object pointer. */
static void jit_lent(TrineJitCtx *c, const TrineMem *m)
{
    c->lent_end = m->lent_end;
    c->lent_wend = m->lent_wend;
    c->lent_delta = m->lent ? (int64_t)((uintptr_t)m->lent - (uintptr_t)m->mem) - (int64_t)TRINE_BORROWED_BASE : 0;
}

/* one entry into compiled code, out of line. It syncs the context (reset bumps the epoch, the save area and
 * data table appear lazily), gives the JIT the budget left, and reports the steps the JIT retired in *used, so
 * the caller's budget stays a plain register variable. */
#if defined(__GNUC__)
__attribute__((noinline))
#endif
static uint32_t jit_go(TrineVM *vm, const TrineJit *J, uint32_t pc, int64_t *R, uint64_t *retired,
                       TrineJitCtx *jctx, uint64_t budget, uint64_t *used)
{
    jctx->mem = vm->mem.mem; jctx->limit = vm->mem.limit;
#ifndef TRINE_JIT_CTL_SAVE_LAZY
    /* allocated before compiled code's first entry, so `save` has no first-use exit. */
    if (!vm->mem.save && trine_jit_has_save(J)) vm->mem.save = trine_save_new(vm->depth);
#endif
    jctx->save = vm->mem.save; jctx->dref = vm->mem.dref;
    jctx->arena = &vm->mem.arena_cur;
    jctx->epoch[0] = vm->mem.epoch[0]; jctx->epoch[1] = vm->mem.epoch[1];
    jit_lent(jctx, &vm->mem);
    jctx->stop = budget < JIT_STOP_MAX ? budget : JIT_STOP_MAX;
    uint64_t before = *retired;
    uint32_t np = trine_jit_enter(J, pc, R, retired, jctx);
    *used = *retired - before;
    return np;
}

#ifdef TRINE_JIT_PROFILE
TrineJitProfile trine_jit_prof;
#define PROF_INTERP(op) (trine_jit_prof.interp[(op)]++)
#define PROF_ENTRY(np, used) do { trine_jit_prof.entries++; trine_jit_prof.native += (used); \
        if (!(used)) trine_jit_prof.empty++; else trine_jit_prof.exit_op[T_OP(code[(np)])]++; } while (0)
#else
#define PROF_INTERP(op) ((void)0)
#define PROF_ENTRY(np, used) ((void)0)
#endif

static int vm_exec(TrineVM *vm, uint32_t entry_pc, uint64_t max_steps)
{
    const TrineImage *img = vm->img;
    const uint32_t *code   = img->code;
    const int64_t  *consts = img->consts;
    const TrineJit *jit = vm->jit;

    vm->trap = 0; vm->trap_arg = 0; vm->trap_pc = 0;
    /* the data items are placed ONCE per memory. */
#ifdef TRINE_VM_CTL_LAZYITEMS
    if (trine_vm_place_items(vm)) { vm->trap = TRAP_ALLOC; vm->trap_pc = entry_pc; return vm->trap; }
#endif
    const uint32_t *funcs = img->funcs;
    const uint32_t  n_funcs = img->n_funcs;
    int64_t *R = vm->R;
    uint32_t pc = entry_pc;

    /* Unbounded is expressed as "a budget nobody can exhaust" rather than as a
     * mode flag, so the loop has one uniform test instead of a branch on a
     * configuration bit. Tested before decrementing rather than with a fused
     * post-decrement, so the counter cannot wrap on the trapping path and the
     * retired-instruction count stays exact. */
    uint64_t budget = max_steps ? max_steps : UINT64_MAX;
    const uint64_t started = budget;

    /* the JIT runs under a budget too. */
    const TrineJit *J = (jit && trine_jit_available(jit)) ? jit : NULL;
    uint64_t retired = 0;   /* what native regions add to, in guest units  */
    /* The deref state, flattened for native code. Rebuilt here because
     * mem.mem is allocated per run; `trap` is how a compiled memory template
     * reports a failed check. */
    TrineJitCtx jctx;
    jctx.mem = vm->mem.mem; jctx.limit = vm->mem.limit;
    jctx.epoch[0] = vm->mem.epoch[0]; jctx.epoch[1] = vm->mem.epoch[1];
    jctx.trap = 0; jctx.arg = 0;
    jit_lent(&jctx, &vm->mem);
    /* native call/ret work on the VM's own stack, by pointer. */
    jctx.csp = &vm->csp; jctx.cstack = vm->cstack; jctx.depth = vm->depth;
    jctx.entry = NULL; jctx.code = NULL;     /* trine_jit_enter fills these */
    jctx.save = vm->mem.save;                /* JIT_SYNC refreshes */
    jctx.dref = vm->mem.dref;
    jctx.arena = &vm->mem.arena_cur;
    jctx.stop = JIT_STOP_MAX;                /* JIT_ENTER sets it */

/* A compiled region can trap. It writes the code into the shared context and
 * returns the faulting pc, and the interpreter RAISES it here rather than
 * resuming at that pc — otherwise the faulting instruction would be executed
 * a second time by the interpreter and counted twice. The conformance suite
 * caught exactly that, to the step. */
/* jctx is a FLAT COPY of the VM state native code needs, and a copy of mutable
 * state is a staleness bug waiting for a reader. `reset` bumps mem.epoch, and
 * while the JIT was entered at branches only that never mattered — nothing
 * re-entered native code after a reset. The moment fall-through entry was
 * added, a use-after-reset started SUCCEEDING against a stale epoch, and
 * `trap_epoch` caught it to the step.
 *
 * The fix is not to update the copy where epoch happens to change today. It is
 * to re-sync in the ONE place native code can be entered, so no future op can
 * reintroduce this by mutating VM state and not knowing about jctx. Four moves
 * on a path that is already a call. */
#define JIT_SYNC() do { jctx.mem = vm->mem.mem; jctx.limit = vm->mem.limit; jctx.save = vm->mem.save; jctx.dref = vm->mem.dref;                         jctx.epoch[0] = vm->mem.epoch[0];                         jctx.epoch[1] = vm->mem.epoch[1]; } while (0)

/* a stop compiled code made itself: a halt or a top-level ret (TRINE_JIT_HALT) ends the run as the
 * interpreter's would; trap and host carry K, which no other trap sets. */
#define JIT_STOP(np) do { vm->trap = jctx.trap == TRINE_JIT_HALT ? TRAP_NONE : (int)jctx.trap; vm->trap_pc = (np); \
        if (vm->trap == TRAP_USER || vm->trap == TRAP_HOST) vm->trap_arg = (int64_t)jctx.arg; } while (0)
#define JIT_ENTER() do { if (J) { uint64_t u_; uint32_t np_ = jit_go(vm, J, pc, R, &retired, &jctx, budget, &u_); PROF_ENTRY(np_, u_); budget -= u_; if (jctx.trap) { JIT_STOP(np_); goto done; } if (np_ != pc) { pc = np_; continue; } } } while (0)

    /* Testing the entry table after every instruction closes that. */
/* Entering the JIT after an op that ENDS a region.
 *
 * The op list here duplicates native_able()'s, and DRIFT IS SAFE IN ONE
 * DIRECTION: a future non-native op that forgets this loses the optimisation,
 * it does not lose correctness. Same default-deny shape as writes_reg(). */
/* div and mod are native ops (jit_emit.c), so like every native op they do not try to enter compiled code
 * after themselves, except in the forced-off A/B build. */
#ifdef TRINE_JIT_NO_DIV
#define DIV_NEXT() NEXT_REGION()
#else
#define DIV_NEXT() break
#endif
#ifdef TRINE_NO_FT_ENTER
#define NEXT_REGION() break
#else
/* Deliberately NOT wrapped in do{...}while(0).
 *
 * (JIT_ENTER has the same shape and is safe only because every one of its call
 * sites follows it with an explicit `continue`; its internal one does nothing.)
 *
 * Every use here is `NEXT_REGION();` as the last statement of a case. */
#define NEXT_REGION() pc++; JIT_ENTER(); continue
#endif

    JIT_ENTER();
    for (;;) {
        if (budget == 0) goto out_of_steps;    /* cold, and kept out of the loop */
        budget--;

        uint32_t w = code[pc];
        PROF_INTERP(T_OP(w));
        unsigned a = T_A(w), b = T_B(w), c = T_C(w);

        switch (T_OP(w)) {
        /* ---- control ---- */
        case OP_HALT: vm->trap = TRAP_NONE; vm->trap_pc = pc; goto done;
        case OP_TRAP: vm->trap_arg = (int64_t)T_U18(w); TRAP(TRAP_USER);
        /* a request. It retires like `trap` (one step, no result);
         * the host answers and trine_vm_resume continues at pc + 1. */
        case OP_HOST: vm->trap_arg = (int64_t)T_U18(w); TRAP(TRAP_HOST);
        case OP_JMP:  pc = t_target(w, pc); JIT_ENTER(); continue;
        case OP_JZ:   pc = R[a] == 0 ? t_target(w, pc) : pc + 1; JIT_ENTER(); continue;
        case OP_JNZ:  pc = R[a] != 0 ? t_target(w, pc) : pc + 1; JIT_ENTER(); continue;
        case OP_CALL:
            if (vm->csp >= vm->depth) TRAP(TRAP_CALL_DEPTH);
            vm->cstack[vm->csp++] = pc + 1;
            pc = t_target(w, pc); JIT_ENTER(); continue;
        case OP_RET:
            restore_frame(vm, R);       /* what this frame saved */
            /* the frame the host entered has returned, so the run
             * ends as at `halt`, with frame 0's saved registers put back: the
             * host is that frame's caller. Before, this trapped `ret-empty`,
             * so a function a host called had to end in `halt` and could not
             * also be called by the guest. */
            if (vm->csp == 0) { vm->trap = TRAP_NONE; vm->trap_pc = pc; goto done; }
            pc = vm->cstack[--vm->csp]; JIT_ENTER(); continue;
        /* Never traps: at the top level it is frame 0's restore and a jump. */
        case OP_TAIL:
            restore_frame(vm, R);
            pc = t_target(w, pc); JIT_ENTER(); continue;
        /* The INDEX is the only run-time check: every entry was proved a valid word at load, so no value in a register
         * can name the middle of a function. */
        case OP_CALLX: {
            uint64_t k = (uint64_t)R[a];
            if (k >= n_funcs) TRAP(TRAP_FUNC);
            if (vm->csp >= vm->depth) TRAP(TRAP_CALL_DEPTH);
            vm->cstack[vm->csp++] = pc + 1;
            pc = funcs[k]; JIT_ENTER(); continue;
        }
        case OP_TAILX: {
            uint64_t k = (uint64_t)R[a];
            if (k >= n_funcs) TRAP(TRAP_FUNC);
            restore_frame(vm, R);
            pc = funcs[k]; JIT_ENTER(); continue;
        }

        /* ---- move / constants ---- */
        case OP_MOV: R[a] = R[b];              break;
        /* a request, never a read. The place is the offset field plus R[b], unchecked but for being
         * the VM's own memory or its lent bytes (as compiled code tests it: jit_emit.c). */
        case OP_AHEAD: {
            uint64_t pl = (uint64_t)TR_OFF(R[a]) + (uint64_t)R[b];
            uint64_t n = (uint64_t)R[c] > 4096u ? 4096u : (uint64_t)R[c], end, hi;
            const uint8_t *base;
            if (pl < vm->mem.limit) { base = vm->mem.mem; hi = vm->mem.limit; }
            else if (pl - TRINE_BORROWED_BASE < vm->mem.lent_end) {
                pl -= TRINE_BORROWED_BASE; base = vm->mem.lent; hi = vm->mem.lent_end;
            } else break;
            end = pl + n < hi ? pl + n : hi;
            for (uint64_t q = pl & ~(uint64_t)63; q < end; q += 64) __builtin_prefetch(base + q);
            break;
        }
        case OP_LI:  R[a] = t_s18(w);          break;
        case OP_LDC: R[a] = consts[T_U18(w)];  break;   /* index proved at load */
        /* index proved < n_items; placed before the first call. The
         * test is defence in depth for a host that swaps memory mid-run. */
        case OP_LDD:
            if (T_U18(w) >= vm->mem.n_dref) TRAP(TRAP_ALLOC);
            R[a] = vm->mem.dref[T_U18(w)]; break;

        /* ---- integer ALU ---- */
        case OP_ADD: R[a] = SADD(R[b], R[c]); break;
        case OP_SUB: R[a] = SSUB(R[b], R[c]); break;
        case OP_MUL: R[a] = SMUL(R[b], R[c]); break;
        case OP_DIV:
            if (R[c] == 0) TRAP(TRAP_DIV_ZERO);
            if (R[b] == INT64_MIN && R[c] == -1) TRAP(TRAP_DIV_OVERFLOW);
            R[a] = R[b] / R[c]; DIV_NEXT();
        case OP_MOD:
            if (R[c] == 0) TRAP(TRAP_DIV_ZERO);
            if (R[b] == INT64_MIN && R[c] == -1) TRAP(TRAP_DIV_OVERFLOW);
            R[a] = R[b] % R[c]; DIV_NEXT();
        case OP_NEG: R[a] = SNEG(R[b]);        break;
        case OP_AND: R[a] = R[b] & R[c];       break;
        case OP_OR:  R[a] = R[b] | R[c];       break;
        case OP_XOR: R[a] = R[b] ^ R[c];       break;
        case OP_NOT: R[a] = ~R[b];             break;
        case OP_SHL: R[a] = shl64(R[b], (uint64_t)R[c]); break;
        case OP_SHR: R[a] = shr64(R[b], (uint64_t)R[c]); break;
        case OP_SAR: R[a] = sar64(R[b], (uint64_t)R[c]); break;
        case OP_ADDI: R[a] = SADD(R[b], t_s12(w)); break;

        /* ---- comparisons ---- */
        case OP_EQ: R[a] = R[b] == R[c]; break;
        case OP_NE: R[a] = R[b] != R[c]; break;
        case OP_LT: R[a] = R[b] <  R[c]; break;
        case OP_LE: R[a] = R[b] <= R[c]; break;
        case OP_GT: R[a] = R[b] >  R[c]; break;
        case OP_GE: R[a] = R[b] >= R[c]; break;
        case OP_LTU: R[a] = (uint64_t)R[b] <  (uint64_t)R[c]; break;
        case OP_LEU: R[a] = (uint64_t)R[b] <= (uint64_t)R[c]; break;

        /* ---- checked memory ----
         * Every access re-derives its pointer through trine_deref, which is four compares and one header load. There
         * is no unchecked accessor and no "trusted" fast path. */
        case OP_LD8:  MEM_LOAD(int8_t,   1);
        case OP_LD16: MEM_LOAD(int16_t,  2);
        case OP_LD32: MEM_LOAD(int32_t,  4);
        case OP_LD64: MEM_LOAD(int64_t,  8);
        case OP_ST8:  MEM_STORE(int8_t,  1);
        case OP_ST16: MEM_STORE(int16_t, 2);
        case OP_ST32: MEM_STORE(int32_t, 4);
        case OP_ST64: MEM_STORE(int64_t, 8);

        /* ---- reference narrowing: SHRINK ONLY ----
         * This is what keeps headers unreachable from any reference a program
         * can derive, so it is enforced rather than documented. */
        case OP_SLICE: {                    /* rA = rB limited to rC bytes  */
            int64_t nl = R[c];
            if (nl < 0 || (uint64_t)nl > TR_LEN(R[b])) TRAP(TRAP_SLICE);
            R[a] = TR_MAKE(TR_OFF(R[b]), (uint32_t)nl, TR_GEN(R[b]));
            NEXT_REGION();
        }
        case OP_RLEN: R[a] = (int64_t)TR_LEN(R[b]); NEXT_REGION();

        /* ---- allocation ---- */
        /* the whole 64-bit size is checked BEFORE the allocator runs. Checked after, a size like 2^32 + 5
         * allocated 5 bytes (moving the arena and writing a header) and then trapped: a trap that wrote. */
        case OP_ALLOCA: {
            int64_t ref;
            if (R[b] < 0 || R[b] > (int64_t)TRINE_MAX_OBJ) TRAP(TRAP_ALLOC);
            int t = trine_alloc_arena(&vm->mem, (uint32_t)(uint64_t)R[b], &ref);
            if (t) TRAP(t);
            R[a] = ref; NEXT_REGION();
        }
        case OP_ALLOCP: {
            int64_t ref;
            if (R[b] < 0 || R[b] > (int64_t)TRINE_MAX_OBJ) TRAP(TRAP_ALLOC);   /* before, as alloc.arena */
            int t = trine_alloc_pool(&vm->mem, (uint32_t)(uint64_t)R[b], &ref);
            if (t) TRAP(t);
            R[a] = ref; NEXT_REGION();
        }
        case OP_FREE: {
            int t = trine_free_ref(&vm->mem, R[a]);
            if (t) TRAP(t);
            NEXT_REGION();
        }
        case OP_RESET: trine_reset(&vm->mem); NEXT_REGION();

        /* The register offset is read as UNSIGNED, so a negative value becomes
         * a huge one and fails `k > len` — the same tier-A move that fixed the
         * immediate form, applied where the value is genuinely dynamic and
         * cannot be proved at load. Written as two compares rather than
         * `k + width > len`, because that sum wraps for large k. */
        case OP_LDX: {
            uint64_t k = (uint64_t)R[c];
            uint32_t len = TR_LEN(R[b]);
            if (k > len || (uint64_t)(len - k) < 8u) TRAP(TRAP_SPAN);
            uint8_t *p; int t = trine_deref(&vm->mem, R[b], k, 8u, &p);
            if (t) TRAP(t);
            int64_t v; memcpy(&v, p, sizeof v); R[a] = v;
            break;
        }
        case OP_STX: {
            uint64_t k = (uint64_t)R[c];
            uint32_t len = TR_LEN(R[a]);
            if (k > len || (uint64_t)(len - k) < 8u) TRAP(TRAP_SPAN);
            uint8_t *p; int t = trine_deref_w(&vm->mem, R[a], k, 8u, &p);
            if (t) TRAP(t);
            int64_t v = R[b]; memcpy(p, &v, sizeof v);
            break;
        }
        /* One macro, so the bound cannot differ between widths: it is ldx's two-compare test at the access's own width
         * W, then the ordinary deref. Loads sign-extend and stores truncate, as ld.N/st.N do. Native in the JIT like
         * ldx.64 (jit_mem.c, one shared template), so they end with `break`, not NEXT_REGION: they never end a region. */
#define MEMX_LOAD(T, W) do {                                                  \
            uint64_t k_ = (uint64_t)R[c]; uint32_t len_ = TR_LEN(R[b]);       \
            if (k_ > len_ || (uint64_t)(len_ - k_) < (W)) TRAP(TRAP_SPAN);    \
            uint8_t *p_; int t_ = trine_deref(&vm->mem, R[b], k_, (W), &p_);  \
            if (t_) TRAP(t_);                                                 \
            T v_; memcpy(&v_, p_, sizeof v_); R[a] = (int64_t)v_;             \
        } while (0)
#define MEMX_STORE(T, W) do {                                                 \
            uint64_t k_ = (uint64_t)R[c]; uint32_t len_ = TR_LEN(R[a]);       \
            if (k_ > len_ || (uint64_t)(len_ - k_) < (W)) TRAP(TRAP_SPAN);    \
            uint8_t *p_; int t_ = trine_deref_w(&vm->mem, R[a], k_, (W), &p_);\
            if (t_) TRAP(t_);                                                 \
            T v_ = (T)(uint64_t)R[b]; memcpy(p_, &v_, sizeof v_);             \
        } while (0)
        case OP_LDX8:  MEMX_LOAD(int8_t,  1u);  break;
        case OP_LDX16: MEMX_LOAD(int16_t, 2u);  break;
        case OP_LDX32: MEMX_LOAD(int32_t, 4u);  break;
        case OP_STX8:  MEMX_STORE(uint8_t,  1u); break;
        case OP_STX16: MEMX_STORE(uint16_t, 2u); break;
        case OP_STX32: MEMX_STORE(uint32_t, 4u); break;

        /* Frame `csp` keeps rA..rB; `ret` restores them. One save per frame, so a frame's range is a single record and
         * a second save cannot silently drop what the first one kept. The area is allocated here, on first use, so a
         * program that never saves pays nothing; it is owned by vm->mem and freed with it. */
        case OP_SAVE: {
            TrineSave *S = vm->mem.save;
            if (!S) {
                S = trine_save_new(vm->depth);
                if (!S) TRAP(TRAP_ALLOC);
                vm->mem.save = S;
            }
            unsigned n = b - a + 1u;                  /* a <= b, proved at load */
            if (S->range[vm->csp] || S->sp > TRINE_SAVE_WORDS - n) TRAP(TRAP_SAVE);
            memcpy(&S->val[S->sp], &R[a], (size_t)n * sizeof R[0]);
            S->sp += n;
            S->range[vm->csp] = (uint16_t)((n << 8) | a);
            break;
        }
#undef MEMX_LOAD
#undef MEMX_STORE
#ifdef TRINE_FLOAT
        case OP_FADD: R[a] = bits_of(f_of(R[b]) + f_of(R[c])); break;
        case OP_FSUB: R[a] = bits_of(f_of(R[b]) - f_of(R[c])); break;
        case OP_FMUL: R[a] = bits_of(f_of(R[b]) * f_of(R[c])); break;
        /* No TRAP_DIV_ZERO here, deliberately: integer division by zero has no
         * answer, float division by zero has a DEFINED one (+/-inf, or NaN for
         * 0/0). Trapping would be inventing a rule IEEE already settled. */
        case OP_FDIV: R[a] = bits_of(f_of(R[b]) / f_of(R[c])); break;
        /* Sign flip on the BIT PATTERN, so it is exact and cannot turn a NaN
         * into a different NaN -- negation is the one float operation with no
         * rounding and no canonicalisation to do. */
        case OP_FNEG: R[a] = (int64_t)((uint64_t)R[b] ^ 0x8000000000000000ull);
                      break;
        case OP_I2F:  R[a] = bits_of((double)R[b]); break;
        case OP_F2I: {
            double d = f_of(R[b]);
            /* The bound is written as a comparison against 2^63 rather than
             * against INT64_MAX, because (double)INT64_MAX rounds UP to 2^63
             * and the obvious test would admit exactly the value it excludes. */
            if (d != d || d >= 9223372036854775808.0
                       || d <  -9223372036854775808.0) TRAP(TRAP_FLOAT_DOMAIN);
            R[a] = (int64_t)d;                     /* truncates toward zero */
            break;
        }
        /* NaN compares FALSE against everything, INCLUDING itself, which is
         * what C's operators already do -- so these are written as the plain
         * comparison and not as the negation of the opposite one. flt(a,b)
         * and !fle(b,a) differ exactly on NaN, and that is the bug this note
         * exists to prevent. */
        case OP_FLT:  R[a] = f_of(R[b]) <  f_of(R[c]); break;
        case OP_FLE:  R[a] = f_of(R[b]) <= f_of(R[c]); break;
        case OP_FEQ:  R[a] = f_of(R[b]) == f_of(R[c]); break;
        case OP_FSQRT: R[a] = bits_of(sqrt(f_of(R[b]))); break;
        case OP_S2F: {
            uint32_t u = (uint32_t)(uint64_t)R[b];
            float f; memcpy(&f, &u, 4);
            R[a] = bits_of((double)f);                /* exact; NaN canonical */
            break;
        }
        case OP_F2S: {
            double d = f_of(R[b]);
            uint32_t u;
#ifdef TRINE_F2S_CTL_TRUNC
            /* control: toward zero, not to nearest. Must FAIL float_single. */
            {
                float f = (float)d; memcpy(&u, &f, 4);
                double back = (double)f;
                if (d == d && ((d > 0 && back > d) || (d < 0 && back < d))) u -= 1;
            }
#else
            float f = (float)d;                      /* round to nearest even */
            memcpy(&u, &f, 4);
#endif
            if (d != d) u = 0x7FC00000u;             /* binary32's canonical NaN */
            R[a] = (int64_t)(uint64_t)u;             /* zero-extended */
            break;
        }
#endif
        case OP_VOP: {
            /* a verb costs 1 + ceil(quantity / 8) steps, so a budget
             * bounds work and not only instructions. It runs only if the budget
             * covers all of it; otherwise it stops here, not run and not
             * counted, with the steps it needs in trap_arg. One that traps costs
             * one step, as any trapping instruction does. */
            uint64_t extra = verb_extra(&vm->mem, R[a]);
            if (extra > budget) {
                budget++;
                vm->trap_arg = (int64_t)(extra + 1);
                TRAP(TRAP_STEP_BUDGET);
            }
            int t = trine_vop(&vm->mem, vm->pool, R[a]);
            if (t) TRAP(t);
            budget -= extra;
            NEXT_REGION();
        }

        case OP_COPY: {
            /* R[c] bytes from (R[b], R[b+1]) to (R[a], R[a+1]), as if
             * through a temporary. It costs 1 + ceil(n / 64) steps and runs only
             * if the budget covers all of them, as a verb does; an n past any
             * span costs 1 and traps span. The source is checked, then the
             * destination, each with ldx's two-compare test at width n and then
             * the ordinary deref, so a trap writes nothing. Not native in the
             * JIT: it ends a region, as vop does. */
            uint64_t n = (uint64_t)R[c];
            uint64_t extra = copy_extra(n);
            if (extra > budget) {
                budget++;
                vm->trap_arg = (int64_t)(extra + 1);
                TRAP(TRAP_STEP_BUDGET);
            }
            uint64_t ks = (uint64_t)R[b + 1], kd = (uint64_t)R[a + 1];
            uint32_t ls = TR_LEN(R[b]), ld = TR_LEN(R[a]);
            if (ks > ls || (uint64_t)(ls - ks) < n) TRAP(TRAP_SPAN);
            uint8_t *ps; int t = trine_deref(&vm->mem, R[b], ks, (uint32_t)n, &ps);
            if (t) TRAP(t);
            if (kd > ld || (uint64_t)(ld - kd) < n) TRAP(TRAP_SPAN);
            uint8_t *pd; t = trine_deref_w(&vm->mem, R[a], kd, (uint32_t)n, &pd);
            if (t) TRAP(t);
            memmove(pd, ps, (size_t)n);
            budget -= extra;
            NEXT_REGION();
        }

        /* rA = the reduction of R[c] 8-byte elements from (R[b], R[b+1]). 1 + ceil(n / 8) steps, run
         * only if the budget covers all of them; an n past any object costs 1 and traps span; then copy's span
         * test at width 8n and the ordinary deref, so a trap writes nothing. */
        case OP_VSUM64: case OP_VMIN64: case OP_VMAX64: case OP_VMINF: case OP_VMAXF: {
            uint64_t n = (uint64_t)R[c];
            uint64_t extra = span_extra(n);
            if (extra > budget) {
                budget++;
                vm->trap_arg = (int64_t)(extra + 1);
                TRAP(TRAP_STEP_BUDGET);
            }
            if (n > TRINE_MAX_OBJ / 8) TRAP(TRAP_SPAN);
            uint64_t k = (uint64_t)R[b + 1];
            uint32_t l = TR_LEN(R[b]);
            if (k > l || (uint64_t)(l - k) < 8 * n) TRAP(TRAP_SPAN);
            uint8_t *p; int t = trine_deref(&vm->mem, R[b], k, (uint32_t)(8 * n), &p);
            if (t) TRAP(t);
            R[a] = span_reduce(T_OP(w), p, n);
            budget -= extra;
            NEXT_REGION();
        }
        /* vsel. Its steps and the n check as a span reduction's; then the source at width 8n, the
         * destination at 4n unless R[a] is 0, and the two in one object overlapping traps verb-alias: a trap
         * writes nothing, R[c] keeps n. */
        case OP_VSEL64: case OP_VSELF: {
            uint64_t n = (uint64_t)R[c];
            uint64_t extra = span_extra(n);
            if (extra > budget) {
                budget++;
                vm->trap_arg = (int64_t)(extra + 1);
                TRAP(TRAP_STEP_BUDGET);
            }
            if (n > TRINE_MAX_OBJ / 8) TRAP(TRAP_SPAN);
            uint64_t k = (uint64_t)R[b + 1];
            uint32_t l = TR_LEN(R[b]);
            if (k > l || (uint64_t)(l - k) < 8 * n) TRAP(TRAP_SPAN);
            uint8_t *p; int t = trine_deref(&vm->mem, R[b], k, (uint32_t)(8 * n), &p);
            if (t) TRAP(t);
            uint8_t *q = NULL;
            if (R[a] != 0) {
                uint64_t kd = (uint64_t)R[a + 1];
                uint32_t ld = TR_LEN(R[a]);
                if (kd > ld || (uint64_t)(ld - kd) < 4 * n) TRAP(TRAP_SPAN);
                t = trine_deref_w(&vm->mem, R[a], kd, (uint32_t)(4 * n), &q);
                if (t) TRAP(t);
                uintptr_t ps = (uintptr_t)p, qs = (uintptr_t)q;
                if (n && qs < ps + 8 * n && ps < qs + 4 * n) TRAP(TRAP_VERB_ALIAS);
            }
            R[c] = (int64_t)vsel_run(T_OP(w), p, n, R[c + 1], R[c + 2], q);
            budget -= extra;
            NEXT_REGION();
        }
        /* vmap, vzip. Steps and the n check as a span reduction's; then the op (above 7: verb), the source at
         * width 8n, the destination at 8n, writable; the two in one object overlapping, unless the same bytes, traps
         * verb-alias. A trap writes nothing. No register is written. */
        case OP_VMAP64: case OP_VZIP64: {
            uint64_t n = (uint64_t)R[c];
            uint64_t extra = span_extra(n);
            if (extra > budget) {
                budget++;
                vm->trap_arg = (int64_t)(extra + 1);
                TRAP(TRAP_STEP_BUDGET);
            }
            if (n > TRINE_MAX_OBJ / 8) TRAP(TRAP_SPAN);
            uint64_t o = (uint64_t)R[c + 1];
            if (o > 7) TRAP(TRAP_VERB);
            uint64_t k = (uint64_t)R[b + 1];
            uint32_t l = TR_LEN(R[b]);
            if (k > l || (uint64_t)(l - k) < 8 * n) TRAP(TRAP_SPAN);
            uint8_t *p; int t = trine_deref(&vm->mem, R[b], k, (uint32_t)(8 * n), &p);
            if (t) TRAP(t);
            uint64_t kd = (uint64_t)R[a + 1];
            uint32_t ld = TR_LEN(R[a]);
            if (kd > ld || (uint64_t)(ld - kd) < 8 * n) TRAP(TRAP_SPAN);
            uint8_t *q; t = trine_deref_w(&vm->mem, R[a], kd, (uint32_t)(8 * n), &q);
            if (t) TRAP(t);
            uintptr_t ps = (uintptr_t)p, qs = (uintptr_t)q;
#ifndef TRINE_JIT_CTL_VMAP_ALIAS   /* CONTROL ONLY when defined: a partial overlap allowed */
            if (n && qs != ps && qs < ps + 8 * n && ps < qs + 8 * n) TRAP(TRAP_VERB_ALIAS);
#else
            (void)ps; (void)qs;
#endif
            int map = T_OP(w) == OP_VMAP64;
            int64_t x = map ? R[c + 2] : 0;
            for (uint64_t i = 0; i < n; i++) {
                int64_t sv, dv;
                memcpy(&sv, p + 8 * i, 8);
                if (map) dv = vew_op(sv, x, o);
                else { memcpy(&dv, q + 8 * i, 8); dv = vew_op(dv, sv, o); }
                memcpy(q + 8 * i, &dv, 8);
            }
            budget -= extra;
            NEXT_REGION();
        }
        /* vmin.i32, vmax.i32: a span reduction over 4-byte signed elements, at most 16,383. */
        case OP_VMIN32: case OP_VMAX32: {
            uint64_t n = (uint64_t)R[c];
            uint64_t extra = span_extra32(n);
            if (extra > budget) {
                budget++;
                vm->trap_arg = (int64_t)(extra + 1);
                TRAP(TRAP_STEP_BUDGET);
            }
            if (n > TRINE_MAX_OBJ / 4) TRAP(TRAP_SPAN);
            uint64_t k = (uint64_t)R[b + 1];
            uint32_t l = TR_LEN(R[b]);
            if (k > l || (uint64_t)(l - k) < 4 * n) TRAP(TRAP_SPAN);
            uint8_t *p; int t = trine_deref(&vm->mem, R[b], k, (uint32_t)(4 * n), &p);
            if (t) TRAP(t);
            int least = T_OP(w) == OP_VMIN32;
            int64_t acc = least ? INT64_MAX : INT64_MIN;
            for (uint64_t i = 0; i < n; i++) {
                int32_t x;
                memcpy(&x, p + 4 * i, 4);
                if (least ? x < acc : x > acc) acc = x;
            }
            R[a] = acc;
            budget -= extra;
            NEXT_REGION();
        }
        /* vsel.i32: vsel.i64 over 4-byte signed elements; the bounds are 64-bit numbers. */
        case OP_VSEL32: {
            uint64_t n = (uint64_t)R[c];
            uint64_t extra = span_extra32(n);
            if (extra > budget) {
                budget++;
                vm->trap_arg = (int64_t)(extra + 1);
                TRAP(TRAP_STEP_BUDGET);
            }
            if (n > TRINE_MAX_OBJ / 4) TRAP(TRAP_SPAN);
            uint64_t k = (uint64_t)R[b + 1];
            uint32_t l = TR_LEN(R[b]);
            if (k > l || (uint64_t)(l - k) < 4 * n) TRAP(TRAP_SPAN);
            uint8_t *p; int t = trine_deref(&vm->mem, R[b], k, (uint32_t)(4 * n), &p);
            if (t) TRAP(t);
            uint8_t *q = NULL;
            if (R[a] != 0) {
                uint64_t kd = (uint64_t)R[a + 1];
                uint32_t ld = TR_LEN(R[a]);
                if (kd > ld || (uint64_t)(ld - kd) < 4 * n) TRAP(TRAP_SPAN);
                t = trine_deref_w(&vm->mem, R[a], kd, (uint32_t)(4 * n), &q);
                if (t) TRAP(t);
                uintptr_t ps = (uintptr_t)p, qs = (uintptr_t)q;
                if (n && qs < ps + 4 * n && ps < qs + 4 * n) TRAP(TRAP_VERB_ALIAS);
            }
            int64_t lo = R[c + 1], hi = R[c + 2];
            uint64_t cnt = 0;
            for (uint64_t i = 0; i < n; i++) {
                int32_t x;
                memcpy(&x, p + 4 * i, 4);
                if (x < lo || x > hi) continue;
                if (q) { uint32_t v = (uint32_t)i; memcpy(q + 4 * cnt, &v, 4); }
                cnt++;
            }
            R[c] = (int64_t)cnt;
            budget -= extra;
            NEXT_REGION();
        }
#ifdef TRINE_FLOAT
        /* vi2f.i32: n doubles from n 4-byte signed elements (each conversion is exact). The source at
         * width 4n, the destination at 8n, writable; the two byte ranges overlapping traps verb-alias. A trap
         * writes nothing. No register is written. */
        case OP_VI2F32: {
            uint64_t n = (uint64_t)R[c];
            uint64_t extra = span_extra(n);
            if (extra > budget) {
                budget++;
                vm->trap_arg = (int64_t)(extra + 1);
                TRAP(TRAP_STEP_BUDGET);
            }
            if (n > TRINE_MAX_OBJ / 8) TRAP(TRAP_SPAN);
            uint64_t k = (uint64_t)R[b + 1];
            uint32_t l = TR_LEN(R[b]);
            if (k > l || (uint64_t)(l - k) < 4 * n) TRAP(TRAP_SPAN);
            uint8_t *p; int t = trine_deref(&vm->mem, R[b], k, (uint32_t)(4 * n), &p);
            if (t) TRAP(t);
            uint64_t kd = (uint64_t)R[a + 1];
            uint32_t ld = TR_LEN(R[a]);
            if (kd > ld || (uint64_t)(ld - kd) < 8 * n) TRAP(TRAP_SPAN);
            uint8_t *q; t = trine_deref_w(&vm->mem, R[a], kd, (uint32_t)(8 * n), &q);
            if (t) TRAP(t);
            uintptr_t ps = (uintptr_t)p, qs = (uintptr_t)q;
            if (n && qs < ps + 4 * n && ps < qs + 8 * n) TRAP(TRAP_VERB_ALIAS);
            for (uint64_t i = 0; i < n; i++) {
                int32_t x;
                memcpy(&x, p + 4 * i, 4);
                double d = (double)x;
                memcpy(q + 8 * i, &d, 8);
            }
            budget -= extra;
            NEXT_REGION();
        }
        /* vdot2n.f32x16. For each of n = R[c+3] rows of d = R[c+2] binary32 at (rB, rB+1): the two sums
         * vdot2.f32x16 gives for the row and y, the d binary32 at (rC, rC+1), as 16 bytes at (rA, rA+1). d, n or
         * n x d above 16,383 traps span; then the rows at width 4nd, y at 4d, the destination at 16n, writable;
         * the destination's bytes overlapping the rows' or y's traps verb-alias (a span of no bytes overlaps
         * nothing). A trap writes nothing. No register is written. */
        case OP_VDOT2N: {
            uint64_t d = (uint64_t)R[c + 2], n = (uint64_t)R[c + 3];
            uint64_t extra = vdotn_extra(d, n);
            if (extra > budget) {
                budget++;
                vm->trap_arg = (int64_t)(extra + 1);
                TRAP(TRAP_STEP_BUDGET);
            }
            if (!vdotn_fits(d, n)) TRAP(TRAP_SPAN);
            uint64_t nd = n * d;
            uint64_t k = (uint64_t)R[b + 1];
            uint32_t l = TR_LEN(R[b]);
            if (k > l || (uint64_t)(l - k) < 4 * nd) TRAP(TRAP_SPAN);
            uint8_t *p; int t = trine_deref(&vm->mem, R[b], k, (uint32_t)(4 * nd), &p);
            if (t) TRAP(t);
            k = (uint64_t)R[c + 1];
            l = TR_LEN(R[c]);
            if (k > l || (uint64_t)(l - k) < 4 * d) TRAP(TRAP_SPAN);
            uint8_t *y; t = trine_deref(&vm->mem, R[c], k, (uint32_t)(4 * d), &y);
            if (t) TRAP(t);
            uint64_t kd = (uint64_t)R[a + 1];
            uint32_t ld = TR_LEN(R[a]);
            if (kd > ld || (uint64_t)(ld - kd) < 16 * n) TRAP(TRAP_SPAN);
            uint8_t *q; t = trine_deref_w(&vm->mem, R[a], kd, (uint32_t)(16 * n), &q);
            if (t) TRAP(t);
            uintptr_t ps = (uintptr_t)p, ys = (uintptr_t)y, qs = (uintptr_t)q;
            if (n && ((nd && qs < ps + 4 * nd && ps < qs + 16 * n) || (d && qs < ys + 4 * d && ys < qs + 16 * n)))
                TRAP(TRAP_VERB_ALIAS);
            for (uint64_t i = 0; i < n; i++) {
                uint64_t out[2];
                trine_vdot(OP_VDOT2X, p + 4 * d * i, y, d, out);
                memcpy(q + 16 * i, out, 16);
            }
            budget -= extra;
            NEXT_REGION();
        }
        /* vgroup. Steps and the n check as a span reduction's; then the op (above 3: verb), the slots
         * (above 3,276: span), the keys and the values at width 8n, the table at 20 bytes a slot, writable; the
         * table's bytes overlapping either span's traps verb-alias. A trap writes nothing. rC = the rows taken,
         * rA+3 = the groups. */
        case OP_VGROUP: {
            uint64_t n = (uint64_t)R[c];
            uint64_t extra = span_extra(n);
            if (extra > budget) {
                budget++;
                vm->trap_arg = (int64_t)(extra + 1);
                TRAP(TRAP_STEP_BUDGET);
            }
            if (n > TRINE_MAX_OBJ / 8) TRAP(TRAP_SPAN);
            uint64_t o = (uint64_t)R[c + 1];
            if (o > 3) TRAP(TRAP_VERB);
            uint64_t slots = (uint64_t)R[a + 2];
            if (slots > TRINE_MAX_OBJ / 20) TRAP(TRAP_SPAN);
            uint64_t k = (uint64_t)R[b + 1];
            uint32_t l = TR_LEN(R[b]);
            if (k > l || (uint64_t)(l - k) < 8 * n) TRAP(TRAP_SPAN);
            uint8_t *kp; int t = trine_deref(&vm->mem, R[b], k, (uint32_t)(8 * n), &kp);
            if (t) TRAP(t);
            k = (uint64_t)R[b + 3];
            l = TR_LEN(R[b + 2]);
            if (k > l || (uint64_t)(l - k) < 8 * n) TRAP(TRAP_SPAN);
            uint8_t *vp; t = trine_deref(&vm->mem, R[b + 2], k, (uint32_t)(8 * n), &vp);
            if (t) TRAP(t);
            k = (uint64_t)R[a + 1];
            l = TR_LEN(R[a]);
            if (k > l || (uint64_t)(l - k) < 20 * slots) TRAP(TRAP_SPAN);
            uint8_t *tp; t = trine_deref_w(&vm->mem, R[a], k, (uint32_t)(20 * slots), &tp);
            if (t) TRAP(t);
            uintptr_t ts = (uintptr_t)tp, ks = (uintptr_t)kp, vs = (uintptr_t)vp;
            if (n && slots && ((ts < ks + 8 * n && ks < ts + 20 * slots) || (ts < vs + 8 * n && vs < ts + 20 * slots)))
                TRAP(TRAP_VERB_ALIAS);                        /* no bytes, no overlap */
            uint64_t groups = (uint64_t)R[a + 3];
            R[c] = (int64_t)vgroup_run(tp, kp, vp, n, o, slots, (uint64_t)R[c + 2], (uint64_t)R[c + 3], &groups);
            R[a + 3] = (int64_t)groups;
            budget -= extra;
            NEXT_REGION();
        }
        /* the dot products. rA holds n; the first span is checked in full, then the second; a trap
         * writes nothing. The f32x16 forms may be left here by the JIT (no FMA, or TRINE_NO_SIMD). */
        case OP_VDOT: case OP_VDOTX: case OP_VDOT2: case OP_VDOT2X: {
            uint64_t n = (uint64_t)R[a];
            uint64_t extra = vdot_extra(n);
            if (extra > budget) {
                budget++;
                vm->trap_arg = (int64_t)(extra + 1);
                TRAP(TRAP_STEP_BUDGET);
            }
            if (n > TRINE_MAX_OBJ / 4) TRAP(TRAP_SPAN);
            uint64_t k = (uint64_t)R[b + 1];
            uint32_t l = TR_LEN(R[b]);
            if (k > l || (uint64_t)(l - k) < 4 * n) TRAP(TRAP_SPAN);
            uint8_t *p; int t = trine_deref(&vm->mem, R[b], k, (uint32_t)(4 * n), &p);
            if (t) TRAP(t);
            k = (uint64_t)R[c + 1];
            l = TR_LEN(R[c]);
            if (k > l || (uint64_t)(l - k) < 4 * n) TRAP(TRAP_SPAN);
            uint8_t *q; t = trine_deref(&vm->mem, R[c], k, (uint32_t)(4 * n), &q);
            if (t) TRAP(t);
            uint64_t out[2];
            trine_vdot(T_OP(w), p, q, n, out);
            R[a] = (int64_t)out[0];
            if (T_OP(w) >= OP_VDOT2) R[a + 1] = (int64_t)out[1];
            budget -= extra;
            NEXT_REGION();
        }
#endif

        /* Reached only by falling off the end of code — the loader's sentinel.
         * Sequential execution can step at most ONE word past the last
         * instruction, and every branch target was proved in range, so this
         * one word replaces a per-instruction bounds check. */
        case OP_SENTINEL: TRAP(TRAP_PC_OVERRUN);

        /* Unreachable: the loader rejects unassigned opcodes. Kept as defence
         * in depth so a future loader bug degrades to a deterministic trap
         * rather than to undefined dispatch. */
        default: TRAP(TRAP_BAD_OPCODE);
        }
        pc++;
    }

out_of_steps:
    /* out of the loop on purpose. */
    {
        uint32_t nw = code[pc];
        vm->trap_arg = 1 + (T_OP(nw) == OP_VOP ? (int64_t)verb_extra(&vm->mem, R[T_A(nw)])
                          : T_OP(nw) == OP_COPY ? (int64_t)copy_extra((uint64_t)R[T_C(nw)])
                          : is_span(T_OP(nw)) || is_vsel(T_OP(nw)) || is_vew(T_OP(nw)) || T_OP(nw) == OP_VGROUP
                            || T_OP(nw) == OP_VI2F32
                                ? (int64_t)span_extra((uint64_t)R[T_C(nw)])
                          : is_span32(T_OP(nw)) ? (int64_t)span_extra32((uint64_t)R[T_C(nw)])
                          : is_vdot(T_OP(nw)) ? (int64_t)vdot_extra((uint64_t)R[T_A(nw)])
                          : T_OP(nw) == OP_VDOT2N ? (int64_t)vdotn_extra((uint64_t)R[(T_C(nw) + 2) % TRINE_NREG],
                                                                         (uint64_t)R[(T_C(nw) + 3) % TRINE_NREG])
                          : 0);
        vm->trap = TRAP_STEP_BUDGET; vm->trap_pc = pc;
    }
done:
    vm->pc = vm->trap_pc;
    /* Exact: a trapping instruction consumed its budget slot but produced no
     * result, and a step-budget trap never fetched anything at all. Both are
     * accounted for because the budget is decremented only after the test. */
    vm->steps += started - budget;      /* native steps are deducted on return */
    vm->native += retired;
    return vm->trap;
}

/* the steps a verb costs beyond its own, ceil(quantity / 8), read from its descriptor before it runs. 0 if the
 * descriptor is not a live object: trine_vop then traps, and a trapping instruction costs one step. */
static uint64_t verb_extra(const TrineMem *m, int64_t desc)
{
    uint8_t *p;
    if (trine_deref(m, desc, 4, 4, &p)) return 0;
    uint32_t q; memcpy(&q, p, 4);
    return ((uint64_t)q + 7u) >> 3;
}
