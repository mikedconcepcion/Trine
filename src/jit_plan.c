/* The JIT: a region's analysis (plan_region) and which of its loops keep values in machine registers. */
#include "jit_x64.h"
#ifdef TRINE_JIT_PROF
#include <stdio.h>
#include <stdlib.h>
#endif

#ifdef TJIT_X64

/* ---- part 3: an innermost loop's values in machine registers ----
 * Every template loads its operands from the register file and stores its result back, so a loop's speed was set
 * by stores: about one a cycle, eleven a row in a two-predicate filter. Inside an allocated loop the busiest guest
 * registers live in machine registers instead. They are loaded on the way in (the pre-header, after its hoisting
 * guards, so a back edge skips them; and every door inside the loop, where the interpreter or the chain can
 * arrive) and stored back on every way out: falling out of the end, a branch or jump that leaves, `trap`/`halt`,
 * each out-of-line trap block and each budget stop. Every one of those is its own code site, and each has a
 * control build that leaves it out (TRINE_JIT_CTL_RA_*), which the suite must fail.
 *
 * The register file is therefore stale INSIDE an allocated loop and exact everywhere else, which is all the
 * interpreter, the hoisting guards and the chain ever see. */

/* For one instruction inside a candidate loop: the x86 registers its template overwrites besides rax (`clob`),
 * the guest registers it reads (`rd`, up to 6) and the ones it writes (`wr`, `wr2`; -1 none). Returns 0 for an
 * op an allocated loop may not hold. DEFAULT-DENY, as writes_reg is: an op added to native_able() and not here
 * declines the loop instead of running beside a stale register file. callx, tailx, tail and save are refused
 * on purpose: they read or rewrite registers in bulk, or leave through the chain from mid-loop. */
/* rd holds up to RA_NRD registers read: vsel's seven (a list of 6 overflowed into the caller's locals). vgroup
 * names twelve and has no case below, so a loop that holds one gets no machine registers (the default: an op
 * not listed declines the loop). It runs once a chunk of rows, never once a row. */
#define RA_NRD 8
/* Each read through RDP: a list too short traps at once rather than writing over the caller (no sanitizer on MSYS2). */
#define RDP(x) do { if (*nrd >= RA_NRD) __builtin_trap(); rd[(*nrd)++] = (x); } while (0)
static int ra_op(uint32_t w, const int *slot_of, uint32_t *clob, unsigned rd[RA_NRD], int *nrd, int *wr, int *wr2)
{
    unsigned a = T_A(w), b = T_B(w), c = T_C(w);
    uint8_t op = T_OP(w);
    *clob = 0; *nrd = 0; *wr = -1; *wr2 = -1;
    switch (op) {
    case OP_LI: case OP_LDC: case OP_LDD:
        *wr = (int)a; return 1;
    case OP_MOV: case OP_NEG: case OP_NOT: case OP_ADDI:
        RDP(b); *wr = (int)a; return 1;
    case OP_ADD: case OP_SUB: case OP_MUL: case OP_AND: case OP_OR: case OP_XOR:
    case OP_EQ: case OP_NE: case OP_LT: case OP_LE: case OP_GT: case OP_GE: case OP_LTU: case OP_LEU:
    case OP_SHL: case OP_SHR: case OP_SAR: case OP_DIV: case OP_MOD:
        RDP(b); RDP(c); *wr = (int)a;
        if (op == OP_SHL || op == OP_SHR || op == OP_SAR) *clob = RA_RCX;
        if (op == OP_DIV || op == OP_MOD) *clob = RA_RCX | RA_RDX;
        return 1;
    case OP_LD64:
        RDP(b); *wr = (int)a; *clob = slot_of[b] >= 0 ? 0u : RA_DEREF; return 1;
    case OP_ST64:
        RDP(a); RDP(b); *clob = slot_of[a] >= 0 ? 0u : RA_DEREF; return 1;
    case OP_LDX: case OP_LDX8: case OP_LDX16: case OP_LDX32:
        RDP(b); RDP(c); *wr = (int)a;
        *clob = slot_of[b] >= 0 ? RA_RDX : RA_DEREF; return 1;
    case OP_STX: case OP_STX8: case OP_STX16: case OP_STX32:
        RDP(a); RDP(b); RDP(c);
        *clob = slot_of[a] >= 0 ? RA_RDX : RA_DEREF; return 1;
    case OP_JZ: case OP_JNZ:
        RDP(a); return 1;
    case OP_RLEN:                                               /* rax only */
        RDP(b); *wr = (int)a; return 1;
    case OP_AHEAD:                                              /* rax, rcx and rdx */
        RDP(a); RDP(b); RDP(c);
#ifndef TRINE_JIT_CTL_AHEAD_RCX     /* CONTROL ONLY when defined: the planner told rcx and rdx are kept */
        *clob = RA_RCX | RA_RDX;
#endif
        return 1;
    case OP_SLICE:                                              /* rax, rcx and rdx */
        RDP(b); RDP(c); *wr = (int)a; *clob = RA_RCX | RA_RDX; return 1;
    case OP_JMP: case OP_TRAP: case OP_HALT: case OP_HOST:   /* host leaves, back at a door that loads */
        return 1;
    /* the narrow fixed forms take the unhoisted template; the float ones use rax and xmm0-1 (no xmm is
     * allocated), feq also rcx and f2i rdx. */
    case OP_LD8: case OP_LD16: case OP_LD32:
        RDP(b); *wr = (int)a; *clob = RA_DEREF; return 1;
    case OP_ST8: case OP_ST16: case OP_ST32:
        RDP(a); RDP(b); *clob = RA_DEREF; return 1;
#ifdef TRINE_FLOAT
    case OP_FADD: case OP_FSUB: case OP_FMUL: case OP_FDIV: case OP_FLT: case OP_FLE: case OP_FEQ:
        RDP(b); RDP(c); *wr = (int)a;
        if (op == OP_FEQ) *clob = RA_RCX;
        return 1;
    case OP_FNEG: case OP_I2F: case OP_F2I: case OP_FSQRT: case OP_S2F: case OP_F2S:
        RDP(b); *wr = (int)a;
        if (op == OP_F2I) *clob = RA_RDX;
        return 1;
#endif
#ifndef TRINE_JIT_RA71
    case OP_CALL: case OP_RET:                                  /* everything: written back, loaded at the door */
        *clob = RA_ALL; return 1;
    case OP_COPY:                                               /* rcx, rdx, r8-r11 (rdi, rsi kept) */
        RDP(a); RDP(a + 1); RDP(b); RDP(b + 1); RDP(c);
        *clob = RA_DEREF; return 1;
    case OP_VSUM64: case OP_VMIN64: case OP_VMAX64: case OP_VMINF: case OP_VMAXF:
    case OP_VMIN32: case OP_VMAX32:
        RDP(b); RDP(b + 1); RDP(c); *wr = (int)a; *clob = RA_DEREF; return 1;
    case OP_VI2F32:
        RDP(a); RDP(a + 1); RDP(b); RDP(b + 1); RDP(c);
        *clob = RA_DEREF; return 1;
    case OP_VSEL64: case OP_VSELF: case OP_VSEL32:
        RDP(a); RDP(a + 1); RDP(b); RDP(b + 1);
        RDP(c); RDP(c + 1); RDP(c + 2);
        *wr = (int)c; *clob = RA_DEREF; return 1;
    case OP_VMAP64: case OP_VZIP64:
        RDP(a); RDP(a + 1); RDP(b); RDP(b + 1); RDP(c); RDP(c + 1);
        if (op == OP_VMAP64) RDP(c + 2);
        *clob = RA_DEREF; return 1;
#ifdef TRINE_FLOAT
    case OP_VDOT: case OP_VDOTX: case OP_VDOT2: case OP_VDOT2X:
        RDP(a); RDP(b); RDP(b + 1); RDP(c); RDP(c + 1);
        *wr = (int)a; if (op == OP_VDOT2 || op == OP_VDOT2X) *wr2 = (int)a + 1;
        *clob = RA_DEREF; return 1;
#endif
#endif
    default:
        return 0;
    }
}

#ifdef TRINE_FLOAT
/* the operands (bit 0 a, 1 b, 2 c) instruction w reads or writes AS A DOUBLE OR A SINGLE in an XMM register:
 * fadd-fdiv, fsqrt, s2f and f2s both ways, flt, fle, feq and f2i their operands, i2f its result. fneg is integer
 * work. Counted per operand, as ra_plan's cnt counts accesses: f2s r5, r5 is two. */
static unsigned ra_fuse(uint32_t w)
{
    enum { A = 1, B = 2, C = 4 };
    switch (T_OP(w)) {
    case OP_FADD: case OP_FSUB: case OP_FMUL: case OP_FDIV: return A | B | C;
    case OP_FSQRT: case OP_S2F: case OP_F2S:                return A | B;
    case OP_FLT: case OP_FLE: case OP_FEQ:                  return B | C;
    case OP_F2I:                                            return B;
    case OP_I2F:                                            return A;
    default:                                                return 0;
    }
}
#endif

/* Past an end a door or a pre-header checks it again, so its register is dead in the loop. */
static uint32_t ra_free_slots(uint32_t lo, uint32_t hi, uint32_t t, uint32_t end, int ncache,
                              const uint8_t *need, const uint8_t *rgs)
{
    uint32_t fr = 0;
    for (int k = 0; k < ncache; k++) {
#ifndef TRINE_JIT_CTL_RA_SLOTALL   /* CONTROL ONLY when defined: a slot's register taken even where it is needed */
        if (!need) continue;
        int ok = !(end + 1 < hi && (need[end + 1 - lo] >> k & 1u));
        for (uint32_t j = t; j <= end && ok; j++)
            if ((need[j - lo] >> k & 1u) || (rgs && rgs[j - lo] == k + 1)) ok = 0;
        if (!ok) continue;
#else
        (void)lo; (void)hi; (void)t; (void)end; (void)need; (void)rgs;
#endif
        fr |= 1u << (12 + k);
    }
    return fr;
}

/* view v of map m for an instruction that overwrites the machine registers `ov`: m without the guest
 * registers held there. The emitter stores those the loop writes before the instruction, emits it under the view
 * (its template and its trap blocks and budget stops see them in the file), and loads them back after. */
static int ra_view(RegMap **views, int *nv, int *cap, int first, const RegMap *m, uint32_t ov)
{
    uint64_t moved = 0;
    if (!ov) return -1;
    for (uint64_t x = m->live; x; x &= x - 1) {
        unsigned r = (unsigned)__builtin_ctzll(x);
        if (ov >> (unsigned)m->m[r] & 1u) moved |= (uint64_t)1 << r;
    }
    if (!moved) return -1;
    for (int k = first; k < *nv; k++)
        if (((*views)[k].live ^ m->live) == moved) return k;
    if (*nv == *cap) {
        int nc = *cap ? 2 * *cap : 16;
        RegMap *nvw = realloc(*views, (size_t)nc * sizeof *nvw);
        if (!nvw) return -2;
        *views = nvw; *cap = nc;
    }
    RegMap *v = &(*views)[*nv];
    *v = *m;
    for (unsigned r = 0; r < TRINE_NREG; r++) if (moved >> r & 1u) v->m[r] = -1;
    v->live &= ~moved; v->dirty &= ~moved;
    return (*nv)++;
}

/* where the region's jumps arrive. in_lo[d - lo] and in_hi[d - lo] are the lowest and the highest pc of
 * [lo,hi) that branches to d (with calls, also calls or tails to it); UINT32_MAX and 0 when none does. 0 when the
 * memory is not there (nothing is left allocated). */
static int plan_arrivals(const TrineImage *img, uint32_t lo, uint32_t hi, int calls, uint32_t **in_lo,
                         uint32_t **in_hi)
{
    uint32_t *a = malloc(((size_t)(hi - lo) + 1) * sizeof *a), *b = calloc((size_t)(hi - lo) + 1, sizeof *b);
    if (!a || !b) { free(a); free(b); return 0; }
    for (uint32_t j = lo; j < hi; j++) a[j - lo] = UINT32_MAX;
    for (uint32_t j = lo; j < hi; j++) {
        uint32_t w = img->code[j];
        uint8_t op = T_OP(w);
        if (!is_branch(op) && !(calls && (op == OP_CALL || op == OP_TAIL))) continue;
        uint32_t d = t_target(w, j);
        if (d < lo || d >= hi) continue;
        if (j < a[d - lo]) a[d - lo] = j;
        if (j > b[d - lo]) b[d - lo] = j;
    }
    *in_lo = a; *in_hi = b;
    return 1;
}
/* 1 when a pc of the region outside [t,end] goes to one in (t,end]: into the loop past its head. */
static int plan_entered(const uint32_t *in_lo, const uint32_t *in_hi, uint32_t lo, uint32_t hi, uint32_t t,
                        uint32_t end)
{
    for (uint32_t d = t + 1; d <= end && d < hi; d++)
        if (in_lo[d - lo] < t || in_hi[d - lo] > end) return 1;
    return 0;
}

/* Choose the allocated loops of region [lo,hi). Fills map[] and returns how many; loop_of[i - lo] is the loop
 * a pc belongs to, or -1. A loop qualifies when it is innermost, every op in it passes ra_op, and nothing
 * elsewhere in the region branches, calls or tails into it past its head (the rule hoisting uses; arrivals
 * from OTHER regions come through a door, which loads). Allocated loops cannot overlap: of two that did, one
 * would hold the other's head and not be innermost. */
static int ra_plan(const TrineImage *img, uint32_t lo, uint32_t hi, const uint32_t *loop_end,
                   const int *slot_of, int ncache, const uint8_t *need, const uint8_t *rgs,
                   RegMap *map, int32_t *loop_of, RegMap **views, int *nviews, int32_t *view_of)
{
    /* rax is every template's scratch; rbx, rsi, rdi, r15 are pinned; R12-R14 are the cache slots in use */
    static const uint8_t POOL[] = { 8, 9, 10, 11, 1, 2, 5, 14, 13, 12 };
    int vcap = 0;
    for (uint32_t i = lo; i < hi; i++) { loop_of[i - lo] = -1; view_of[i - lo] = -1; }
#ifdef TRINE_JIT_NO_REGALLOC
    (void)img; (void)loop_end; (void)slot_of; (void)ncache; (void)need; (void)rgs; (void)map; (void)POOL;
    (void)ra_op; (void)ra_free_slots; (void)ra_view; (void)views; (void)nviews; (void)vcap;
#ifdef TRINE_FLOAT
    (void)ra_fuse;                /* a float build with loop registers off had never been built */
#endif
    return 0;
#else
    int n = 0;
    /* the lowest and the highest place in the region that branches, calls or tails to each pc, found once. The
     * question below walked the whole region for every loop. */
    uint32_t *in_lo = NULL, *in_hi = NULL;
    if (!map) return 0;
    if (!plan_arrivals(img, lo, hi, 1, &in_lo, &in_hi)) return -1;          /* no memory: no allocation */
    for (uint32_t t = lo; t < hi; t++) {
        uint32_t end = loop_end[t - lo];
        if (!end) continue;
        int ok = 1;
        uint32_t clob = 0, cnt[TRINE_NREG], ben[TRINE_NREG], ov[16], fac[TRINE_NREG];
        uint64_t used = 0, wrote = 0;
        memset(cnt, 0, sizeof cnt); memset(ben, 0, sizeof ben); memset(ov, 0, sizeof ov); memset(fac, 0, sizeof fac);
        for (uint32_t j = t; j <= end && ok; j++) {
            unsigned rd[RA_NRD]; int nrd, wr, wr2; uint32_t cl;
            if (j > t && loop_end[j - lo]) { ok = 0; break; }              /* holds a loop: not innermost */
            if (!ra_op(img->code[j], slot_of, &cl, rd, &nrd, &wr, &wr2)) { ok = 0; break; }
            if (T_OP(img->code[j]) == OP_CALL) {          /* a call lands at its target's pre-header */
                uint32_t d = t_target(img->code[j], j);   /* label without the door's load, so not past the head */
                if (d > t && d <= end) { ok = 0; break; }
            }
            clob |= cl; (void)clob;     /* read by nothing here; clang refuses a variable set and not used (O7) */
            for (unsigned x = 0; x < 16; x++) ov[x] += cl >> x & 1u;
            for (int k = 0; k < nrd; k++) { cnt[rd[k]]++; ben[rd[k]]++; used |= (uint64_t)1 << rd[k]; }
            if (wr >= 0) { cnt[wr]++; ben[wr] += 2; used |= (uint64_t)1 << wr; wrote |= (uint64_t)1 << wr; }
            if (wr2 >= 0) { cnt[wr2]++; ben[wr2] += 2; used |= (uint64_t)1 << wr2; wrote |= (uint64_t)1 << wr2; }
#ifdef TRINE_FLOAT
            unsigned fu = ra_fuse(img->code[j]);
            if (fu & 1u) fac[T_A(img->code[j])]++;
            if (fu & 2u) fac[T_B(img->code[j])]++;
            if (fu & 4u) fac[T_C(img->code[j])]++;
#endif
        }
        if (ok && plan_entered(in_lo, in_hi, lo, hi, t, end)) ok = 0;        /* a way in past the head */
#ifdef TRINE_JIT_PROF
        if (!ok && getenv("TRINE_RADUMP")) fprintf(stderr, "ra %u %u decline\n", t, end);
#endif
        if (!ok) continue;
        RegMap *m = &map[n];
        memset(m->m, -1, sizeof m->m); memset(m->x, -1, sizeof m->x);
        m->live = m->dirty = m->xlive = 0; m->head = t; m->end = end;
#if defined(TRINE_FLOAT) && !defined(TRINE_JIT_NO_XMM)
        /* XMM homes, xmm6-xmm15, for the registers used more as floats than as integers (cnt counts each
         * access, fac the float ones), the most float accesses first (ties: the lower number). They leave `used`:
         * a register has a home or a machine register, never both. */
        for (unsigned h = 6; h < 16; h++) {
            int best = -1;
            for (unsigned r = 0; r < TRINE_NREG; r++)
                if ((used >> r & 1u) && 2 * fac[r] > cnt[r] && (best < 0 || fac[r] > fac[best])) best = (int)r;
            if (best < 0) break;
            m->x[best] = (int8_t)h;
            m->xlive |= (uint64_t)1 << best;
            used &= ~((uint64_t)1 << best);
        }
#else
        (void)fac;
#endif
        uint8_t pool[sizeof POOL]; int np = 0;
#ifdef TRINE_JIT_RA71
        (void)need; (void)rgs; (void)ben; (void)ov; (void)ra_free_slots;
        for (size_t k = 0; k < sizeof POOL; k++) {
            unsigned x = POOL[k];
            if (clob >> x & 1u) continue;
            if (x >= 12 && (int)(x - 12) < ncache) continue;
            pool[np++] = (uint8_t)x;
        }
        for (int k = 0; k < np; k++) {
            int best = -1;
            for (unsigned r = 0; r < TRINE_NREG; r++) {
                if (!(used >> r & 1u) || m->m[r] >= 0) continue;
                if (best < 0) { best = (int)r; continue; }
                unsigned wb = (unsigned)(wrote >> best & 1u), wr = (unsigned)(wrote >> r & 1u);
                if (wr > wb || (wr == wb && cnt[r] > cnt[best])) best = (int)r;
            }
            if (best < 0) break;
            m->m[best] = (int8_t)pool[k];
            m->live |= (uint64_t)1 << best;
            if (wrote >> best & 1u) m->dirty |= (uint64_t)1 << best;
        }
#else
        /* every register but the slots the loop needs; a register an instruction overwrites costs, for
         * each such instruction, a load back, and a store first when the loop writes the value. The pairs that save
         * most, while they save anything, in a fixed order on ties. */
        (void)cnt;
        uint32_t fr = ra_free_slots(lo, hi, t, end, ncache, need, rgs);
        for (size_t k = 0; k < sizeof POOL; k++) {
            unsigned x = POOL[k];
            if (x >= 12 && (int)(x - 12) < ncache && !(fr >> x & 1u)) continue;
            pool[np++] = (uint8_t)x;
        }
        /* The best guest for a register is the top of one of two lists, by benefit (ties: the lower number): the
         * written values (each overwriting instruction costs 3) and the read-only ones (1). */
        uint8_t lst[2][TRINE_NREG]; int nl[2] = { 0, 0 }, top[2] = { 0, 0 };
        for (unsigned r = 0; r < TRINE_NREG; r++) {
            if (!(used >> r & 1u)) continue;
            int c = (int)(wrote >> r & 1u), j = nl[c]++;
            while (j > 0 && ben[lst[c][j - 1]] < ben[r]) { lst[c][j] = lst[c][j - 1]; j--; }
            lst[c][j] = (uint8_t)r;
        }
        uint8_t taken[sizeof POOL];
        memset(taken, 0, sizeof taken);
        for (;;) {
            int bc = -1, bk = -1; int64_t bv = 0;
            for (int k = 0; k < np; k++) {
                if (taken[k]) continue;
                for (int c = 0; c < 2; c++) {
                    if (top[c] >= nl[c]) continue;
                    unsigned g = lst[c][top[c]];
                    int64_t v = (int64_t)ben[g] - (int64_t)ov[pool[k]] * (c ? 3 : 1);
                    if (v > bv || (v == bv && bc >= 0 && bk == k && g < lst[bc][top[bc]])) { bv = v; bc = c; bk = k; }
                }
            }
            if (bc < 0) break;
            unsigned bg = lst[bc][top[bc]++];
            taken[bk] = 1;
            m->m[bg] = (int8_t)pool[bk];
            m->live |= (uint64_t)1 << bg;
            if (bc) m->dirty |= (uint64_t)1 << bg;
        }
#endif
#ifdef TRINE_JIT_PROF
        if (getenv("TRINE_RADUMP")) {
            int nlv = 0, nu = 0;
            for (unsigned r = 0; r < TRINE_NREG; r++) { nlv += (int)(m->live >> r & 1u); nu += (int)(used >> r & 1u); }
            fprintf(stderr, "ra %u %u alloc pool=%d live=%d used=%d clob=%x map", t, end, np, nlv, nu, clob);
            for (unsigned r = 0; r < TRINE_NREG; r++)
                if (m->live >> r & 1u) fprintf(stderr, " r%u:%d%s", r, m->m[r], (m->dirty >> r & 1u) ? "w" : "");
            for (unsigned r = 0; r < TRINE_NREG; r++)                      /* the homes */
                if (m->xlive >> r & 1u) fprintf(stderr, " r%u:x%d", r, m->x[r]);
            fprintf(stderr, "\n");
        }
#endif
        if (!m->live && !m->xlive) continue;
        int first = *nviews;
        for (uint32_t j = t; j <= end; j++) {
            unsigned rd[RA_NRD]; int nrd, wr, wr2; uint32_t cl;
            ra_op(img->code[j], slot_of, &cl, rd, &nrd, &wr, &wr2);
            int v = ra_view(views, nviews, &vcap, first, m, cl);
            if (v == -2) { free(in_lo); free(in_hi); return -1; }           /* out of memory: no allocation */
            view_of[j - lo] = v;
        }
        for (uint32_t j = t; j <= end; j++) loop_of[j - lo] = n;
        n++;
    }
    free(in_lo); free(in_hi);
    return n;
#endif
}

#ifdef TRINE_JIT_COUNT_WEB   /* MEASUREMENT ONLY */
#include "jit_web.h"
#endif

/* emit_region's analysis, moved here unchanged (but for the results, handed over in p at the end). */
void plan_region(const TrineImage *img, uint32_t lo, uint32_t hi, const uint8_t *is_target, RegionPlan *p,
                 int ncache_max)
{
    (void)is_target;
    /* ---- hoisting analysis -------------------------------------------------
     * A reference register is cacheable when it is used by a memory op in this
     * region and NEVER WRITTEN in it. `off`, `len` and the header are then
     * invariant across the whole region, including any loop inside it, so the
     * check can move to the doors. Ranked by use count so the busiest
     * references get the three cache registers. */
    uint8_t  written[TRINE_NREG], rgref[TRINE_NREG]; uint32_t uses[TRINE_NREG], span[TRINE_NREG];
    uint32_t umin[TRINE_NREG], umax[TRINE_NREG];
    int hoistable = 1;
    memset(written, 0, sizeof written);
    memset(rgref, 0, sizeof rgref);
    memset(uses, 0, sizeof uses);
    memset(span, 0, sizeof span);
    for (unsigned r = 0; r < TRINE_NREG; r++) { umin[r] = hi; umax[r] = lo; }
    for (uint32_t i = lo; i < hi; i++) {
        uint32_t w = img->code[i];
        int d = writes_reg(w);
        if (d == -2) hoistable = 0;      /* unknown op: no hoisting at all */
        else if (d >= 0) written[d] = 1;
        if (T_OP(w) == OP_LD64 || T_OP(w) == OP_ST64 || x_width(T_OP(w))) {
            unsigned rr = (T_OP(w) == OP_LD64 || x_load(T_OP(w)))
                        ? T_B(w) : T_A(w);
            if (i < umin[rr]) umin[rr] = i;
            if (i > umax[rr]) umax[rr] = i;
        }
        if (T_OP(w) == OP_LD64 || T_OP(w) == OP_ST64) {
            unsigned r = T_OP(w) == OP_LD64 ? T_B(w) : T_A(w);
            uint32_t need = (uint32_t)t_u12(w) + 8;
            uses[r]++;
            if (need > span[r]) span[r] = need;
        } else if (x_width(T_OP(w))) {
            /* The reference is hoistable even though the OFFSET is not: `off`, `len`, the header, the generation and the
             * epoch do not depend on the index. */
            unsigned r = x_load(T_OP(w)) ? T_B(w) : T_A(w);
            uses[r]++;
            if (span[r] < x_width(T_OP(w))) span[r] = x_width(T_OP(w));
        }
    }
    /* vdot2 writes rA + 1 too, and no re-guard follows that write: the register is never cached. */
    for (uint32_t i = lo; i < hi; i++) {
        int d2 = writes_reg2(img->code[i]);
        if (d2 >= 0) { written[d2] = 1; uses[d2] = 0; }
    }
    /* ---- LOOPS ----
     * A loop is a backward branch. Its head is the target; its end is the
     * FURTHEST source that branches back to it, so any backward edge into the
     * head is inside the range by construction. */
    uint32_t *loop_end = calloc((size_t)(hi - lo) + 1, sizeof *loop_end);
    if (!loop_end) hoistable = 0;
    if (hoistable) {
        for (uint32_t i = lo; i < hi; i++) {
            uint32_t w = img->code[i];
            if (!is_branch(T_OP(w))) continue;
            uint32_t t = t_target(w, i);
            if (t >= lo && t <= i && loop_end[t - lo] < i) loop_end[t - lo] = i;
        }
    }

    CacheSlot cache[JIT_NCACHE]; int ncache = 0;
    int slot_of[TRINE_NREG];
    for (unsigned r = 0; r < TRINE_NREG; r++) slot_of[r] = -1;

    /* Where can this reference's guard live? */
    /* a twin caches nothing (ncache_max 0), so nothing reads its guard sites, its cover or its ranks:
     * they are not worked out, and the two tables are not made. */
    const int caching = ncache_max > 0;
    uint8_t *gsite = caching ? calloc((size_t)(hi - lo) * TRINE_NREG, 1) : NULL;
    uint8_t *gcov  = caching ? calloc((size_t)(hi - lo) * TRINE_NREG, 1) : NULL;
    if (caching && (!gsite || !gcov)) hoistable = 0;
#define GS(R,I) gsite[(size_t)(R) * (hi - lo) + ((I) - lo)]
#define GC(R,I) gcov [(size_t)(R) * (hi - lo) + ((I) - lo)]

    /* the loops' heads in order, and where the region's branches arrive: the search below walked every
     * instruction of the region for each use, and the whole region again for each loop around it. */
    uint32_t *lhead = NULL, nlhead = 0, *bin_lo = NULL, *bin_hi = NULL, *lmost = NULL;
    if (hoistable && caching) {
        lhead = malloc(((size_t)(hi - lo) + 1) * sizeof *lhead);
        lmost = malloc(((size_t)(hi - lo) + 1) * sizeof *lmost);
        if (!lhead || !lmost || !plan_arrivals(img, lo, hi, 0, &bin_lo, &bin_hi)) hoistable = 0;
        for (uint32_t t = lo; hoistable && t < hi; t++) if (loop_end[t - lo]) lhead[nlhead++] = t;
        /* lmost[q] = the furthest end of the loops 0..q. A use past it is in none of them, and the
         * uses come in order: the search for a use starts at the first loop that could hold it. */
        for (uint32_t q = 0; hoistable && q < nlhead; q++) {
            uint32_t le = loop_end[lhead[q] - lo];
            lmost[q] = q && lmost[q - 1] > le ? lmost[q - 1] : le;
        }
    }
    for (unsigned r = 0; hoistable && caching && r < TRINE_NREG; r++) {
        if (!uses[r] || span[r] > 0xFFFFu) { uses[r] = 0; continue; }
        if (!written[r]) {                            /* invariant region-wide */
            memset(&GC(r, lo), 1, hi - lo);
            continue;
        }
        int ok = 1;
        uint32_t q0 = 0;
        for (uint32_t u = umin[r]; u <= umax[r] && ok; u++) {
            uint32_t w = img->code[u];
            uint8_t op = T_OP(w);
            if (op != OP_LD64 && op != OP_ST64 && !x_width(op))
                continue;
            unsigned ur = (op == OP_LD64 || x_load(op)) ? T_B(w) : T_A(w);
            if (ur != r) continue;
            if (GC(r, u)) continue;                   /* already covered */
            int found = 0;
            while (q0 < nlhead && lmost[q0] < u) q0++;
            for (uint32_t q = q0; q < nlhead && lhead[q] <= u && !found; q++) {
                uint32_t t = lhead[q], lend = loop_end[t - lo];
                if (u > lend) continue;
                int clean = 1;
                for (uint32_t j = t; j <= lend && clean; j++)
                    if (writes_reg(img->code[j]) == (int)r) clean = 0;
                if (clean && plan_entered(bin_lo, bin_hi, lo, hi, t, lend)) clean = 0;   /* past the guard */
                if (!clean) continue;
                GS(r, t) = 1;
                memset(&GC(r, t), 1, (size_t)(lend - t) + 1);
                found = 1;
            }
            if (!found) ok = 0;
        }
        if (!ok) {
#ifdef TRINE_JIT_NO_REGUARD
            uses[r] = 0;
            for (uint32_t j = lo; j < hi; j++) { GS(r, j) = 0; GC(r, j) = 0; }
#else
            /* RE-GUARDED. The slot covers the whole region; the check runs at the doors and again after
             * each instruction that writes r, where a use can be reached before the next write (rgs, below). */
            rgref[r] = 1;
            memset(&GS(r, lo), 0, hi - lo);
            memset(&GC(r, lo), 1, hi - lo);
#endif
        }
    }
    free(lhead); free(lmost); free(bin_lo); free(bin_hi);

    /* WHICH references get the slots. */
    uint64_t rank[TRINE_NREG];
    for (unsigned r = 0; r < TRINE_NREG; r++) rank[r] = caching ? uses[r] : 0;
#ifndef TRINE_JIT_FLAT_RANK
    if (hoistable && caching) {
        int32_t *dd = calloc((size_t)(hi - lo) + 2, sizeof *dd);    /* loop depth, as a difference array */
        if (dd) {
            memset(rank, 0, sizeof rank);
            for (uint32_t t = lo; t < hi; t++)
                if (loop_end[t - lo]) { dd[t - lo]++; dd[loop_end[t - lo] - lo + 1]--; }
            int32_t depth = 0;
            for (uint32_t i = lo; i < hi; i++) {
                depth += dd[i - lo];
                uint32_t w = img->code[i];
                uint8_t op = T_OP(w);
                if (op != OP_LD64 && op != OP_ST64 && !x_width(op)) continue;
                int load = op == OP_LD64 || x_load(op);
                unsigned rr = load ? T_B(w) : T_A(w);
                if (!uses[rr]) continue;                               /* not cacheable */
                rank[rr] += (uint64_t)1 << (4 * (depth < 4 ? depth : 4));
                if (!load) rank[rr] |= (uint64_t)1 << 62;
            }
            free(dd);
        }
    }
#endif
#if !defined(TRINE_JIT_FLAT_RANK) && !defined(TRINE_JIT_NO_REGUARD) && !defined(TRINE_JIT_NO_DOORCOST)
#ifndef JIT_DOOR_COST
#define JIT_DOOR_COST 4u
#endif
#ifndef JIT_GUARD_COST
#define JIT_GUARD_COST 1u
#endif
    /* Each hoisted use saves a check; each guard costs JIT_GUARD_COST of them: at the region head, at a return
     * point (the chain enters its door on every return), at a call into the region (the callee's door runs
     * inline), at a pre-header, and after a write to a re-guarded reference. */
    if (hoistable && caching) {
        size_t nn = (size_t)(hi - lo);
        uint64_t *na = calloc(nn + 1, sizeof *na), *wt = calloc(nn + 1, sizeof *wt);
        int32_t  *dd = calloc(nn + 2, sizeof *dd);
        /* what an instruction adds whatever follows it (own), which of the next one's it passes on
         * (pass), and where its branch goes (to: 1 + the index, 0 none): worked out once, not at every pass. */
        uint64_t *own = malloc((2 * nn + 1) * sizeof *own), *pass = own ? own + nn : NULL;
        uint32_t *to = malloc((nn + 1) * sizeof *to);
        if (na && wt && dd && own && to) {
            uint64_t cand = 0, rgm = 0, gain[TRINE_NREG], cost[TRINE_NREG];
            for (unsigned r = 0; r < TRINE_NREG; r++) {
                if (uses[r]) cand |= 1ull << r;
                if (rgref[r]) rgm |= 1ull << r;
                gain[r] = cost[r] = 0;
            }
            for (uint32_t t = lo; t < hi; t++)
                if (loop_end[t - lo]) { dd[t - lo]++; dd[loop_end[t - lo] - lo + 1]--; }
            int32_t depth = 0;
            for (uint32_t i = lo; i < hi; i++) {
                depth += dd[i - lo];
                wt[i - lo] = (uint64_t)1 << (4 * (depth < 4 ? depth : 4));
            }
            for (uint32_t i = lo; i < hi; i++) {
                uint32_t w = img->code[i];
                uint8_t op = T_OP(w);
                own[i - lo] = ref_mask(w) & cand; pass[i - lo] = 0; to[i - lo] = 0;
                if (!guard_end(op)) {
                    int d = writes_reg(w);
                    uint64_t kill = d >= 0 ? rgm & (1ull << d) : 0;
                    if (op != OP_JMP && i + 1 < hi) pass[i - lo] = ~kill;
                    if (is_branch(op)) {
                        uint32_t t = t_target(w, i);
                        if (t >= lo && t < hi) to[i - lo] = t - lo + 1;
                    }
                }
            }
            for (int changed = 1; changed; ) {
                changed = 0;
                for (uint32_t i = hi; i-- > lo; ) {
                    uint64_t m = own[i - lo] | (na[i + 1 - lo] & pass[i - lo]);     /* na[hi - lo] is 0 */
                    if (to[i - lo]) m |= na[to[i - lo] - 1];
                    if (m != na[i - lo]) { na[i - lo] = m; changed = 1; }
                }
            }
            for (uint32_t i = lo; i < hi; i++) {
                uint32_t w = img->code[i];
                uint8_t op = T_OP(w);
                uint64_t g = 0, gd = 0;
                if (op == OP_LD64 || op == OP_ST64 || x_width(op)) {
                    unsigned rr = (op == OP_LD64 || x_load(op)) ? T_B(w) : T_A(w);
                    gain[rr] += wt[i - lo];
                }
                if (i == lo) gd |= na[0];
                else if (is_target[i] && (T_OP(img->code[i - 1]) == OP_CALL || T_OP(img->code[i - 1]) == OP_CALLX
                                          || T_OP(img->code[i - 1]) == OP_HOST))   /* each resume */
                    gd |= na[i - lo];
                if (op == OP_CALL) {
                    uint32_t t = t_target(w, i);
                    if (t >= lo && t < hi) gd |= na[t - lo];
                }
                if (guard_after(op) && i + 1 < hi) gd |= na[i + 1 - lo];
                int d = guard_after(op) ? -1 : writes_reg(w);   /* rA's guard is among alloc's doors' */
                if (d >= 0 && (rgm >> d & 1u) && i + 1 < hi) g |= na[i + 1 - lo] & (1ull << d);
                for (uint64_t x = g & cand; x; x &= x - 1) cost[__builtin_ctzll(x)] += JIT_GUARD_COST * wt[i - lo];
                for (uint64_t x = gd & cand; x; x &= x - 1) cost[__builtin_ctzll(x)] += JIT_DOOR_COST * wt[i - lo];
                if (loop_end[i - lo])                           /* a guard site is a loop's head */
                    for (uint64_t x = cand & na[i - lo]; x; x &= x - 1) {   /* a pre-header runs one loop out */
                        unsigned r = (unsigned)__builtin_ctzll(x);
                        if (GS(r, i)) cost[r] += JIT_GUARD_COST * (wt[i - lo] >> 4 ? wt[i - lo] >> 4 : 1);
                    }
            }
            for (unsigned r = 0; r < TRINE_NREG; r++) rank[r] = gain[r] > cost[r] ? gain[r] - cost[r] : 0;
        }
        free(na); free(wt); free(dd); free(own); free(to);
    }
#else
    (void)ref_mask;
#endif
    for (int k = 0; hoistable && k < JIT_NCACHE && k < ncache_max; k++) {   /* a twin takes none */
        unsigned best = 0; uint64_t bestu = 0;
        for (unsigned r = 0; r < TRINE_NREG; r++)
            if (slot_of[r] < 0 && uses[r] && rank[r] > bestu) { bestu = rank[r]; best = r; }
        if (!bestu) break;
        slot_of[best] = ncache;
        cache[ncache].reg = best;  cache[ncache].span = span[best];
        ncache++;
    }
    /* a store through a reference that is not cached could reach any header, a cached one's included, so such a
     * region cached nothing. */
    uint32_t stored = 0;
    for (uint32_t i = lo; i < hi && ncache; i++) {
        uint32_t w = img->code[i];
        uint8_t op = T_OP(w);
        /* the fixed narrow stores too. Left out, a st.32 through a forged reference rewrote a cached
         * reference's header after its door had checked it (the fuzzer, seed 5801, on jit_forged_fake_header). */
#ifndef TRINE_JIT_CTL_NARROW_NOSTORE   /* CONTROL ONLY when defined: the narrow stores left out of the rule */
        if (op == OP_ST8 || op == OP_ST16 || op == OP_ST32) { /* a store: the rule applies */ } else
#endif
        if (op != OP_ST64 && op != OP_COPY && op != OP_VSEL64 && op != OP_VSELF   /* vsel stores too */
            && op != OP_VMAP64 && op != OP_VZIP64                                 /* vmap, vzip */
            && op != OP_VGROUP
            && op != OP_VSEL32 && op != OP_VI2F32
            && op != OP_VDOT2N
            && !(x_width(op) && !x_load(op))) continue;
        if (slot_of[T_A(w)] >= 0) stored |= 1u << slot_of[T_A(w)];
#ifdef TRINE_JIT_NO_REGUARD   /* the forced-off half. */
        else {
            for (int k = 0; k < ncache; k++) slot_of[cache[k].reg] = -1;
            ncache = 0;
        }
#endif
    }
    uint32_t rgslot = 0;                         /* the slots that are re-guarded */
    for (int k = 0; k < ncache; k++) if (rgref[cache[k].reg]) rgslot |= 1u << k;

    /* which slots each door checks. A slot is checked at pc t only if a use of its register can be reached from t
     * along the region's edges before an end (guard_end, a branch out, falling out of the region): past an end, a
     * door checks again. Before this every door checked every region-invariant slot, and a callee leaves numbers
     * in registers the region never writes, so the check failed and the code left for the interpreter: A backward
     * pass over a bitmask per pc, to a fixed point (loops). */
    uint8_t *need = ncache ? calloc((size_t)(hi - lo) + 1, 1) : NULL;
    /* an instruction's own bits and its kill, worked out once (nown, nkill), not at every pass */
    uint8_t *nown = need ? malloc(2 * (size_t)(hi - lo) + 1) : NULL, *nkill = nown ? nown + (hi - lo) : NULL;
    if (need && !nown) { free(need); need = NULL; }
    if (ncache && !need) { for (int k = 0; k < ncache; k++) slot_of[cache[k].reg] = -1; ncache = 0; }
    for (uint32_t i = lo; need && i < hi; i++) {
        uint32_t w = img->code[i];
        uint8_t m = 0;
        /* past a write, a re-guarded slot is checked again (kill). Bits 4-6: the same walk for the
         * hoisted stores alone (st.64, stx), which write through the cached base unchecked: NEEDW. */
        uint8_t kill = 0, hst = op_hstore(T_OP(w));
        for (int k = 0; k < ncache; k++) {
            if (uses_ref(w, cache[k].reg)) m |= (uint8_t)(1u << k);
            if (hst && T_A(w) == cache[k].reg) m |= (uint8_t)(1u << (4 + k));
            if ((rgslot >> k & 1u) && writes_reg(w) == (int)cache[k].reg) kill |= (uint8_t)(0x11u << k);
        }
        nown[i - lo] = m; nkill[i - lo] = kill;
    }
    for (int changed = need != NULL; changed; ) {
        changed = 0;
        for (uint32_t i = hi; i-- > lo; ) {
            uint8_t m = nown[i - lo], kill = nkill[i - lo];
#ifndef TRINE_JIT_CTL_GUARD_HERE      /* CONTROL ONLY when defined: a use counts only at the door itself */
            uint32_t w = img->code[i];
            uint8_t op = T_OP(w);
            if (!guard_end(op)) {
                if (op != OP_JMP && i + 1 < hi) m |= (uint8_t)(need[i + 1 - lo] & ~kill);
#ifndef TRINE_JIT_CTL_GUARD_NOBRANCH  /* CONTROL ONLY when defined: uses do not propagate along branches */
                if (is_branch(op)) {
                    uint32_t t = t_target(w, i);
                    if (t >= lo && t < hi) m |= need[t - lo];
                }
#endif
            }
#else
            (void)guard_end; (void)kill;
#endif
            if (m != need[i - lo]) { need[i - lo] = m; changed = 1; }
        }
    }
    free(nown);
#define NEED(K,I) (need ? (need[(I) - lo] >> (K) & 1u) : 1u)
#define WN(I) (need ? (uint32_t)(need[(I) - lo] >> 4) : 7u)

    /* rgs[i - lo] = 1 + the slot to check again after instruction i (it writes that slot's register, and a
     * use can be reached from i + 1), else 0. slv[i - lo] = the slots a store at i through a reference that is not
     * cached must check: established at i (covered, and needed there) and needed after it. */
    uint8_t *rgs = ncache ? calloc((size_t)(hi - lo), 1) : NULL;
    uint8_t *slv = ncache ? calloc((size_t)(hi - lo), 1) : NULL;
    if (ncache && (!rgs || !slv)) { for (int k = 0; k < ncache; k++) slot_of[cache[k].reg] = -1; ncache = 0; rgslot = 0; }
    for (uint32_t i = lo; ncache && i + 1 < hi; i++) {
        uint32_t w = img->code[i];
        int d = guard_after(T_OP(w)) ? -1 : writes_reg(w);   /* an allocation's doors check rA's */
        if (d >= 0 && slot_of[d] >= 0 && (rgslot >> slot_of[d] & 1u) && NEED(slot_of[d], i + 1))
            rgs[i - lo] = (uint8_t)(1 + slot_of[d]);
        for (int k = 0; k < ncache; k++)
            if (GC(cache[k].reg, i) && NEED(k, i + 1)) slv[i - lo] |= (uint8_t)(1u << k);
    }
#define SLIVE(I) (slv ? (uint32_t)slv[(I) - lo] : 0u)

    /* ---- part 3: which loops keep their values in machine registers (ra_plan) ---- */
    RegMap  *rmap = NULL, *rview = NULL;
    int32_t *loop_of = NULL, *view_of = NULL;
    if (hoistable && loop_end) {
        uint32_t heads = 0;
        for (uint32_t t = lo; t < hi; t++) if (loop_end[t - lo]) heads++;
        if (heads) {
            int nviews = 0;
            rmap = calloc(heads, sizeof *rmap);
            loop_of = calloc((size_t)(hi - lo) + 1, sizeof *loop_of);
            view_of = calloc((size_t)(hi - lo) + 1, sizeof *view_of);
            if (rmap && loop_of && view_of &&
                ra_plan(img, lo, hi, loop_end, slot_of, ncache, need, rgs, rmap, loop_of, &rview, &nviews, view_of) <= 0) {
                free(rmap); rmap = NULL;
            }
            if (!rmap) { free(loop_of); loop_of = NULL; free(view_of); view_of = NULL; free(rview); rview = NULL; }
        }
    }

#ifdef TRINE_JIT_PROF
    if (getenv("TRINE_PLANDUMP")) {           /* the profiling build: each region's plan, on stderr */
        uint32_t nl = 0, nra = 0;
        for (uint32_t t = lo; t < hi; t++) if (loop_end && loop_end[t - lo]) nl++;
        if (rmap) for (uint32_t t = lo; t < hi; t++) if (loop_of && loop_of[t - lo] >= 0 && rmap[loop_of[t - lo]].head == t) nra++;
        fprintf(stderr, "plan %u %u ncache %d loops %u ra %u slots", lo, hi, ncache, nl, nra);
        for (int k = 0; k < ncache; k++) fprintf(stderr, " r%u:%llu", cache[k].reg, (unsigned long long)rank[cache[k].reg]);
        fprintf(stderr, " | cands");
        for (unsigned r = 0; r < TRINE_NREG; r++) if (uses[r] && slot_of[r] < 0 && rank[r]) fprintf(stderr, " r%u:%llu", r, (unsigned long long)rank[r]);
        fprintf(stderr, "\n");
    }
#endif
    p->loop_end = loop_end; p->gsite = gsite; p->gcov = gcov;
    p->need = need; p->rgs = rgs; p->slv = slv;
    p->rmap = rmap; p->loop_of = loop_of; p->rview = rview; p->view_of = view_of;
    memcpy(p->cache, cache, sizeof cache);
    p->ncache = ncache;
    memcpy(p->slot_of, slot_of, sizeof slot_of);
    p->stored = stored;
#ifdef TRINE_JIT_COUNT_WEB   /* MEASUREMENT ONLY: the would-be plans; a twin has none */
    p->wv = p->wg = NULL; p->we = NULL;
    if (hoistable && ncache_max > 0 && gsite && gcov) {
        web_plan(img, lo, hi, is_target, loop_end, uses, rgref, gsite, gcov, rank, p);
        web_avail(img, lo, hi, is_target, slot_of, p);
    }
#endif
#undef GS
#undef GC
#undef NEED
#undef WN
#undef SLIVE
}

#endif
