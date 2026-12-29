/* The JIT — a straight x86-64 region encoder for the scalar core. */
#include "jit_x64.h"

#if defined(_WIN32)
  #include <windows.h>
#else
  #include <sys/mman.h>
#endif
#ifdef TRINE_JIT_PROF
#include <pthread.h>
#include <stdio.h>
#endif

struct TrineJit {
    uint8_t  *code;         /* executable region, owned by the JIT          */
    size_t    cap, used;
    uint32_t *entry;        /* guest pc -> native byte offset + 1; 0 = none */
    uint32_t  n_code;
    uint32_t  n_regions, n_compiled;
    int       available;
    size_t    place[2][6];  /* the last paged region's parts, and its twin's (tests/test_place.c) */
    uint32_t  n_emitted;    /* the regions the last attempt emitted, a refused one's too   */
    int       n_bails;      /* failure jumps aimed at twins (tests/test_lists.c)                              */
    int       has_save;     /* the image holds a save          */
    const TrineImage *img;  /* the image this was built from  */
};

/* a JIT's entry table and code are one image's. trine_vm_new asks, and
 * refuses another image's JIT, which ran the other program's code or fell off its table. NULL serves any image. */
int trine_jit_serves(const TrineJit *j, const TrineImage *img)
{
    return !j || (j->img == img && j->n_code == img->n_code);
}

#ifdef TJIT_X64

#ifdef TRINE_JIT_PROF
/* The profiling build's marks (jit_x64.h): appended under a lock, since two threads can build at once. */
typedef struct { const uint8_t *b; uint32_t off, pc; int kind; } ProfMark;
static ProfMark *prof_m; static size_t prof_n, prof_cap;
static pthread_mutex_t prof_mu = PTHREAD_MUTEX_INITIALIZER;
static _Thread_local uint32_t prof_pc; static _Thread_local int prof_kind;
void jit_prof_mark(const Emit *e, uint32_t pc, int kind)
{
    if (!e->b) return;
    if (kind == 'P' || kind == 'B' || kind == 'X' || kind == 'S') { prof_pc = pc; prof_kind = kind; }
    pthread_mutex_lock(&prof_mu);
    if (prof_n == prof_cap) {
        size_t nc = prof_cap ? prof_cap * 2 : 1 << 16;
        ProfMark *p = realloc(prof_m, nc * sizeof *p);
        if (p) { prof_m = p; prof_cap = nc; }
    }
    if (prof_n < prof_cap)
        prof_m[prof_n++] = (ProfMark){ e->b, (uint32_t)e->n, pc, kind | (e->nohoist ? 0x100 : 0) };
    pthread_mutex_unlock(&prof_mu);
}
void jit_prof_end(const Emit *e) { jit_prof_mark(e, prof_pc, prof_kind); }
/* a buffer that is given up (a first guess too small, a build refused) takes its marks with it */
static void prof_drop(const uint8_t *b)
{
    pthread_mutex_lock(&prof_mu);
    size_t k = 0;
    for (size_t i = 0; i < prof_n; i++) if (prof_m[i].b != b) prof_m[k++] = prof_m[i];
    prof_n = k;
    pthread_mutex_unlock(&prof_mu);
}
#define PROF_DROP(B) prof_drop(B)
static const uint8_t *prof_code; static size_t prof_used;     /* the largest build's code */
void trine_jit_prof_code(FILE *f) { if (prof_code) fwrite(prof_code, 1, prof_used, f); }
#define PROF_KEEP(J) do { pthread_mutex_lock(&prof_mu); if ((J)->used > prof_used) { prof_code = (J)->code; \
                          prof_used = (J)->used; } pthread_mutex_unlock(&prof_mu); } while (0)
void trine_jit_prof_dump(FILE *f)
{
    pthread_mutex_lock(&prof_mu);
    for (size_t i = 0; i < prof_n; i++)
        fprintf(f, "%p %u %u %d\n", (const void *)prof_m[i].b, prof_m[i].off, prof_m[i].pc, prof_m[i].kind);
    pthread_mutex_unlock(&prof_mu);
}
#else
#define PROF_KEEP(J) ((void)0)
#define PROF_DROP(B) ((void)0)
#endif

#if defined(TRINE_JIT_STAGE) && TRINE_JIT_STAGE < 13   /* stage 13 is the product's JIT */
/* the opcodes a staged reference compiles (jit_x64.h says why); the rest are left to the interpreter */
static int stage_able(uint8_t op)
{
    return op == OP_MOV || op == OP_LI || op == OP_LDC || (op >= OP_ADD && op <= OP_ADDI && op != OP_DIV && op != OP_MOD)
        || (op >= OP_EQ && op <= OP_GE) || op == OP_LTU || op == OP_LEU
        || op == OP_JMP || op == OP_JZ || op == OP_JNZ || op == OP_HALT || op == OP_TRAP
#if TRINE_JIT_STAGE >= 2   /* the transfers, div and mod, rlen and slice, host, ldd */
        || op == OP_DIV || op == OP_MOD || op == OP_RLEN || op == OP_SLICE || op == OP_HOST || op == OP_CALL
        || op == OP_RET || op == OP_TAIL || op == OP_CALLX || op == OP_TAILX || op == OP_SAVE || op == OP_LDD
#endif
#if TRINE_JIT_STAGE >= 3   /* checked memory at every width, unhoisted */
        || (op >= OP_LD8 && op <= OP_ST64) || (op >= OP_LDX && op <= OP_STX32 && op != OP_VOP)
#endif
#if TRINE_JIT_STAGE >= 4   /* copy and the allocator */
        || op == OP_COPY || op == OP_ALLOCA || op == OP_RESET || op == OP_ALLOCP || op == OP_FREE
#endif
#if TRINE_JIT_STAGE >= 5   /* the span instructions (not the dot products: floats, stage 6) */
        || (op >= OP_VSUM64 && op <= OP_VMAXF) || (op >= OP_VSEL64 && op <= OP_VZIP64)
        || (op >= OP_VMIN32 && op <= OP_VI2F32)
#endif
#if TRINE_JIT_STAGE >= 6 && defined(TRINE_FLOAT)   /* the floats and the dot products */
        || (op >= OP_FADD && op <= OP_F2S) || (op >= OP_VDOT && op <= OP_VDOT2X)
        || op == OP_VDOT2N
#endif
        ;
}
#endif

static int native_able(uint8_t op)
{
#if defined(TRINE_JIT_STAGE) && TRINE_JIT_STAGE < 13
    if (!stage_able(op)) return 0;
#endif
    switch (op) {
    case OP_MOV: case OP_LI: case OP_LDC:
    case OP_ADD: case OP_SUB: case OP_MUL: case OP_NEG:
    case OP_AND: case OP_OR:  case OP_XOR: case OP_NOT:
    case OP_SHL: case OP_SHR: case OP_SAR: case OP_ADDI:
    case OP_EQ:  case OP_NE:  case OP_LT:  case OP_LE:
    case OP_GT:  case OP_GE:
    case OP_JMP: case OP_JZ:  case OP_JNZ:
    /* Before this a memory op ENDED a region, so a loop containing one got no native code at all. The narrower
     * widths follow the same template and wait for a workload. */
    case OP_LD64: case OP_ST64:
    /* One extra bound on top of the 4b template, and the shape that carries almost all real work: a scan, a frame
     * loop, a tensor kernel and an interpreter's dispatch all index. */
    case OP_LDX: case OP_STX:
    case OP_LDX8: case OP_LDX16: case OP_LDX32:
    case OP_STX8: case OP_STX16: case OP_STX32:
    /* They now push and pop the VM's own frame stack and CHAIN into the target's entry stub. */
    case OP_CALL: case OP_RET:
    case OP_SAVE:
    case OP_TAIL: case OP_LTU: case OP_LEU:
    case OP_LDD: case OP_CALLX: case OP_TAILX:
        return 1;
    case OP_AHEAD:
        return 1;
#ifndef TRINE_JIT_NO_RLEN
    /* rlen and slice read and narrow a reference, and touch no memory. Left to the interpreter, each left compiled
     * code and came back. */
    case OP_RLEN: case OP_SLICE:
        return 1;
#endif
#ifndef TRINE_JIT_NO_DIV
    /* Their two traps go out of line like a memory check's. */
    case OP_DIV: case OP_MOD:
        return 1;
#endif
#ifndef TRINE_JIT_NO_TRAP_INREGION
    /* Ending the region there split every error check (`jz ok; trap K; ok:`) into regions, and the hot path
     * crossed them on every pass. Neither can be resumed (trine_vm_resume continues only after `host` or a budget
     * stop), so what follows them is reached only by a branch, whose target has a door. */
    case OP_TRAP: case OP_HALT:
        return 1;
#endif
    case OP_HOST:
        return 1;
#ifndef TRINE_JIT_NO_COPY
    /* Handed to the interpreter, each one left compiled code and came back, and the code after it often ran
     * interpreted. */
    case OP_COPY:
        return 1;
#endif
    case OP_VSUM64: case OP_VMIN64: case OP_VMAX64: case OP_VMINF: case OP_VMAXF:
        return 1;
    case OP_VMIN32: case OP_VMAX32: case OP_VSEL32:
        return 1;
#ifdef TRINE_FLOAT
    case OP_VI2F32:
        return 1;
#endif
    /* AVX2 where it runs, the scalar loop elsewhere */
    case OP_VSEL64: case OP_VSELF:
        return 1;
    case OP_VMAP64: case OP_VZIP64:
        return 1;
    case OP_ALLOCA: case OP_RESET:
        return 1;
    case OP_ALLOCP: case OP_FREE:
        return 1;
#ifdef TRINE_FLOAT
    /* S32 on every machine (SSE2 scalar); S32X16 only where AVX2 and FMA run. Elsewhere, and under TRINE_NO_SIMD,
     * the interpreter's exact emulation runs them. */
    case OP_VDOT: case OP_VDOT2:
        return 1;
    /* SSE2, the same bytes on every machine */
    case OP_VGROUP:
        return 1;
    case OP_VDOTX: case OP_VDOT2X:
    case OP_VDOT2N:                                             /* emit_vdotn, one block of AVX2 and FMA */
        return trine_fma_available();
#endif
    case OP_LD8: case OP_LD16: case OP_LD32: case OP_ST8: case OP_ST16: case OP_ST32:
        return 1;
#ifdef TRINE_FLOAT
    /* Under the f2s control f2s stays interpreted. */
    case OP_FADD: case OP_FSUB: case OP_FMUL: case OP_FDIV: case OP_FNEG:
    case OP_I2F:  case OP_F2I:  case OP_FLT:  case OP_FLE:  case OP_FEQ:
    case OP_FSQRT: case OP_S2F:
        return 1;
#ifndef TRINE_F2S_CTL_TRUNC
    case OP_F2S:
        return 1;
#endif
#endif
    default:
        /* Everything else returns to the interpreter, deliberately. */
        return 0;
    }
}

#ifdef TRINE_TEST_ALLOC_FAIL       /* tests/test_nomem.c ONLY (jit_x64.h) */
long trine_test_alloc_fail, trine_test_alloc_seen;
int trine_test_alloc_no(void)
{
    trine_test_alloc_seen++;
    return trine_test_alloc_fail && --trine_test_alloc_fail == 0;
}
#endif

static void *alloc_rwx(size_t n)
{
#ifdef TRINE_TEST_ALLOC_FAIL
    if (trine_test_alloc_no()) return NULL;
#endif
#if defined(_WIN32)
    return VirtualAlloc(NULL, n, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
#else
    void *p = mmap(NULL, n, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    return p == MAP_FAILED ? NULL : p;
#endif
}
static int make_exec(void *p, size_t n)
{
#if defined(_WIN32)
    DWORD old;
    if (!VirtualProtect(p, n, PAGE_EXECUTE_READ, &old)) return 0;
    FlushInstructionCache(GetCurrentProcess(), p, n);
    return 1;
#else
    return mprotect(p, n, PROT_READ | PROT_EXEC) == 0;
#endif
}
static void free_exec(void *p, size_t n)
{
#if defined(_WIN32)
    (void)n; if (p) VirtualFree(p, 0, MEM_RELEASE);
#else
    if (p) munmap(p, n);
#endif
}
/* of a mapping of `had` bytes, the pages from `keep` on are given back (both multiples of a page). On
 * Windows they stay reserved, without memory or access, until free_exec releases the whole; elsewhere they are
 * unmapped, and free_exec is given `keep`. */
static void trim_rw(void *p, size_t keep, size_t had)
{
    if (had <= keep) return;
#if defined(_WIN32)
    VirtualFree((uint8_t *)p + keep, had - keep, MEM_DECOMMIT);
#else
    munmap((uint8_t *)p + keep, had - keep);
#endif
}

/* a region or twin starts 16-aligned, and the gap before it is int3s, not the zero bytes the pages
 * start as: a linear decode of the code stays in step at every region, and a stray jump into
 * a gap traps. */
#define JIT_PAD16(e) do { while ((e).n & 15) { if ((e).n < (e).cap) (e).b[(e).n] = 0xCC; (e).n++; } } while (0)
/* a paged region starts a page (jit_x64.h, JIT_PAGED_WORDS); sized from 0, it fills alike when emitted */
#define JIT_START(e, lo, hi) do { if ((hi) - (lo) >= JIT_PAGED_WORDS) JIT_PAGE(&(e)); else JIT_PAD16(e); } while (0)
#define JIT_START_MOST(lo, hi) ((hi) - (lo) >= JIT_PAGED_WORDS ? (size_t)4096 : (size_t)16)
/* the first buffer's bytes for a compilable word, and the bytes beside them. The products' programs
 * take 152 to 265 a word with their twins (the 64 KiB covers a short program of long instructions); a program
 * that takes more is built a second time at its exact size. A build with JIT_GUESS 1 and JIT_GUESS_BESIDE 0
 * takes the second attempt for nearly every program. */
#ifndef JIT_GUESS
#define JIT_GUESS 384u
#endif
#ifndef JIT_GUESS_BESIDE
#define JIT_GUESS_BESIDE 65536u
#endif

/* ONE PASS. Until now every region was emitted twice: a dry run into no buffer, to learn the size, then
 * the code. Now the buffer is a guess (`first` bytes; 0: JIT_GUESS for each compilable word, and 64 KiB), every
 * region is emitted once into it, and what the dry run learned is learned on the way: a region with a bail gets
 * its twin (every region carries the TwinFix, as the dry run did), and `need` is summed as the dry run summed it,
 * so the buffer kept is the size it always was; the pages past it are given back. A guess too small loses nothing: the
 * emitter drops the bytes past the buffer's end and skips its patches (e8, `e->n <= e->cap`: the dry run's own
 * rule), `need` is exact all the same, and the build is done once more at that size. The emitted bytes, the
 * entry table and the buffer's size are what the two passes gave (tests/test_onepass.c). */
static TrineJit *jit_build(const TrineImage *img, size_t first, size_t ceil)
{
    TrineJit *j = calloc(1, sizeof *j);
    if (!j) return NULL;
    j->n_code = img->n_code;
    j->img = img;
    j->entry = calloc(img->n_code + 1, sizeof *j->entry);
    if (!j->entry) { free(j); return NULL; }

    /* Branch targets, collected exactly as the validator already proved them
     * in range — so no bounds check is needed here. */
    uint8_t *is_target = calloc(img->n_code + 1, 1);
    if (!is_target) { free(j->entry); free(j); return NULL; }
    is_target[img->entry] = 1;
    for (uint32_t i = 0; i < img->n_code; i++) {
        uint32_t w = img->code[i];
        uint8_t op = T_OP(w);
        if (is_branch(op) || op == OP_CALL || op == OP_TAIL) is_target[t_target(w, i)] = 1;
        if ((op == OP_CALL || op == OP_CALLX) && i + 1 < img->n_code) is_target[i + 1] = 1;
#ifndef TRINE_JIT_CTL_HOST_NODOOR   /* CONTROL ONLY when defined: no door after a host */
        if (op == OP_HOST && i + 1 < img->n_code) is_target[i + 1] = 1;   /* trine_vm_resume enters here */
#endif
        if (op == OP_SAVE) j->has_save = 1;
    }
    /* every function-table entry can be reached by callx/tailx. */
    for (uint32_t k = 0; k < img->n_funcs; k++) is_target[img->funcs[k]] = 1;
#ifndef TRINE_JIT_CTL_EXPORT_NODOOR  /* CONTROL ONLY when defined: an exported entry has no door */
    /* and every export can be entered by a host, so each is a door too. */
    for (uint32_t k = 0; k < img->n_exports; k++) is_target[img->ex_pc[k]] = 1;
#endif

    /* TWINS. A region in which a door's guard can fail is emitted twice: as planned, and, after every
     * region, a twin planned with no cache slots, whose doors guard nothing. A guard that fails and would leave at
     * a door of its region jumps to that door in the twin instead, just past its prologue, where the chain enters a
     * door: the register file current, the steps counted, where the interpreter would have resumed. The twin
     * leaves through its chains like any region, so the next entry from outside guards again.
     *
     * The interpreter runs one pass, enters at the same door and leaves again.
     *
     * twin[] is the twins' entry table, kept only while building; twinned[] marks the regions (by head) that have
     * one. */
    uint32_t *twin = calloc(img->n_code + 1, sizeof *twin);
    uint8_t  *twinned = calloc(img->n_code + 1, 1);
    /* the twins' doors: every door, and every pc a bail of its region goes on at (bail_to marks them) */
    uint8_t  *tdoor = malloc(img->n_code + 1);
    if (tdoor) memcpy(tdoor, is_target, img->n_code + 1);
    size_t words = 0, fcap = 0;         /* compilable words; the most failure jumps their regions can hold */
    for (uint32_t i = 0; i < img->n_code; ) {
        if (!native_able(T_OP(img->code[i]))) { i++; continue; }
        uint32_t lo = i;
        while (i < img->n_code && native_able(T_OP(img->code[i]))) i++;
        words += i - lo;
        fcap += (size_t)(i - lo) * JIT_EXITS_PER_WORD + 64;
    }
    TwinFix all = { .door = is_target, .mark = tdoor };
#define FREE_TWINS() do { free(twin); free(twinned); free(all.at); free(all.pc); free(tdoor); } while (0)
    if (!twin || !twinned || !tdoor) { FREE_TWINS(); free(is_target); free(j->entry); free(j); return NULL; }
    if (!words) { FREE_TWINS(); free(is_target); j->available = 0; return j; }
    /* the list starts empty and grows as it fills (jit_exit.c, twin_room); fcap is only its bound */
    if (fcap >= 0x7FFFFFFFu) { FREE_TWINS(); free(is_target); free(j->entry); free(j); return NULL; }  /* cannot be */
    all.lim = (int)fcap;

    size_t cap = first ? first
               : words > (TRINE_JIT_MAX_CODE - JIT_GUESS_BESIDE) / JIT_GUESS ? TRINE_JIT_MAX_CODE
                                                                             : words * JIT_GUESS + JIT_GUESS_BESIDE;
    if (cap > ceil) cap = ceil;
    cap = (cap + 4095) & ~(size_t)4095;
#ifdef TRINE_JIT_CTL_ONEPASS_NORETRY   /* CONTROL ONLY when defined: a guess too small is kept */
    int kept_short = 0;
#endif
    size_t need;
    Emit e;
    /* a build that is refused already (a full list of exits, or more code than the ceiling). */
#if defined(TRINE_JIT_CTL_NOCEIL) || defined(TRINE_JIT_CTL_REFUSE_LATE)   /* CONTROL ONLY when either is defined */
#define JIT_REFUSED() 0
#else
#define JIT_REFUSED() (e.over || need > ceil)
#endif
    for (int attempt = 0; ; attempt++) {
        j->code = alloc_rwx(cap);
        if (!j->code && !attempt) cap = 0;
        else if (!j->code) { FREE_TWINS(); free(is_target); free(j->entry); free(j); return NULL; }
        e = (Emit){ .b = j->code, .n = 0, .cap = cap };
        need = 0; all.n = 0; j->n_regions = 0; j->n_compiled = 0; j->n_emitted = 0;
        if (attempt) {                  /* the second attempt starts as the first did */
            memcpy(tdoor, is_target, img->n_code + 1);
            memset(twinned, 0, img->n_code + 1);
            memset(j->entry, 0, (size_t)(img->n_code + 1) * sizeof *j->entry);
            memset(twin, 0, (size_t)(img->n_code + 1) * sizeof *twin);
        }
        for (uint32_t i = 0; i < img->n_code && !JIT_REFUSED(); ) {
            if (!native_able(T_OP(img->code[i]))) { i++; continue; }
            uint32_t lo = i;
            while (i < img->n_code && native_able(T_OP(img->code[i]))) i++;
            JIT_START(e, lo, i);
            size_t at = e.n; int n0 = all.n;
#ifndef TRINE_JIT_NO_TWIN
            all.lo = lo; all.hi = i; e.tw = &all;
#endif
            e.place = j->place[0];
            emit_region(&e, img, lo, i, is_target, j->entry, 0);
            e.tw = NULL;
            need += (e.n - at) + JIT_START_MOST(lo, i);
#ifndef TRINE_JIT_CTL_ONEPASS_NOTWIN   /* CONTROL ONLY when defined: no region is marked for a twin */
            twinned[lo] = all.n > n0;   /* a bail of this region waits for its twin */
#else
            (void)n0;
#endif
            j->n_regions++; j->n_compiled++; j->n_emitted++;
        }
        /* the twins, after every region, so the code that runs stays together */
        for (uint32_t i = 0; i < img->n_code && !JIT_REFUSED(); ) {
            if (!native_able(T_OP(img->code[i]))) { i++; continue; }
            uint32_t lo = i;
            while (i < img->n_code && native_able(T_OP(img->code[i]))) i++;
            if (!twinned[lo]) continue;
            JIT_START(e, lo, i);
            size_t at = e.n;
            e.nohoist = 1;
            e.place = j->place[1];
            emit_region(&e, img, lo, i, tdoor, twin, 0);
            e.nohoist = 0;
            need += (e.n - at) + JIT_START_MOST(lo, i);
        }
        /* a region's list of exits was full (jit_exit.c, efix_put): its code would have jumps that go nowhere. Either
         * way nothing is compiled, and the program runs interpreted, as one with nothing to compile does. */
        int refused = e.over;
#ifndef TRINE_JIT_CTL_NOCEIL
        if (need > ceil) refused = 1;
#endif
        if (refused) {
            PROF_DROP(j->code);
            free_exec(j->code, cap); j->code = NULL; j->cap = 0; j->n_regions = 0; j->n_compiled = 0;
#ifndef TRINE_JIT_CTL_REFUSE_ENTRIES   /* CONTROL ONLY when defined: a refused build keeps its entry table */
            memset(j->entry, 0, (size_t)(img->n_code + 1) * sizeof *j->entry);
#endif
            memset(j->place, 0, sizeof j->place);       /* no code, so no part of it has a place */
            FREE_TWINS(); free(is_target); j->available = 0; return j;
        }
        j->cap = (need + 4095) & ~(size_t)4095;         /* the size two passes mapped */
        if (j->code && j->cap <= cap) { trim_rw(j->code, j->cap, cap); break; }
#ifdef TRINE_JIT_CTL_ONEPASS_NORETRY
        if (j->code) { kept_short = 1; j->cap = cap; break; }
#endif
        PROF_DROP(j->code);
        free_exec(j->code, cap); j->code = NULL;
        if (attempt) { FREE_TWINS(); free(is_target); free(j->entry); free(j); return NULL; }   /* cannot be */
        cap = j->cap;
    }
    /* each failure jump to its door in the twin, past the prologue. A twin has a stub at every door of its region
     * and at every pc a bail goes on at (tdoor), so a missing one is this code's fault: no JIT then, and the
     * interpreter runs everything. */
    int aimed = 1;
    for (int k = 0; k < all.n && e.n <= e.cap; k++) {
        uint32_t pc = all.pc[k];
#ifdef TRINE_JIT_CTL_TWIN_HEAD      /* CONTROL ONLY: the twin's first door, not the guard's own */
        while (pc > 0 && !twinned[pc]) pc--;
#endif
        if (!twin[pc]) { aimed = 0; break; }
        size_t to = (size_t)twin[pc] - 1u + prologue_len();
#ifdef TRINE_JIT_CTL_TWIN_RESTEP    /* CONTROL ONLY: the prologue's last 7 bytes again, which restart R15 */
        to -= 7;
#endif
        int32_t rel = (int32_t)(to - (all.at[k] + 4));
        memcpy(e.b + all.at[k], &rel, 4);
    }
#ifdef TRINE_JIT_CTL_ONEPASS_NORETRY
    if (kept_short) e.n = j->cap;
#endif
    j->used = e.n; j->n_bails = all.n;
    free(is_target); FREE_TWINS();
#undef FREE_TWINS
#undef JIT_REFUSED

    if (e.n > j->cap || !aimed || !make_exec(j->code, j->cap)) {
        PROF_DROP(j->code);                             /* its marks go with it */
        free_exec(j->code, j->cap); free(j->entry); free(j);
        return NULL;
    }
    j->available = 1;
    PROF_KEEP(j);
    return j;
}

TrineJit *trine_jit_build_sized(const TrineImage *img, size_t first)
{
    return jit_build(img, first, TRINE_JIT_MAX_CODE);
}
TrineJit *trine_jit_build_ceil(const TrineImage *img, size_t ceil)
{
    return jit_build(img, 0, ceil < TRINE_JIT_MAX_CODE ? ceil : TRINE_JIT_MAX_CODE);
}
TrineJit *trine_jit_build(const TrineImage *img) { return trine_jit_build_sized(img, 0); }

void trine_jit_free(TrineJit *j)
{
    if (!j) return;
    free_exec(j->code, j->cap);
    free(j->entry);
    free(j);
}

int trine_jit_available(const TrineJit *j) { return j && j->available; }
int trine_jit_has_save(const TrineJit *j) { return j && j->has_save; }

uint32_t trine_jit_enter(const TrineJit *j, uint32_t pc, int64_t *regs,
                         uint64_t *steps, TrineJitCtx *ctx)
{
    uint32_t off = j->entry[pc];
    if (!off) return pc;
    ctx->entry = j->entry; ctx->code = j->code;   /* call/ret chain */
    typedef uint32_t (*Fn)(int64_t *, uint64_t *, TrineJitCtx *);
    return ((Fn)(void *)(j->code + off - 1u))(regs, steps, ctx);
}

/* The interpreter needs to know, per pc, whether native code exists there —
 * cheaply enough to test after EVERY instruction. Handing back the table lets
 * it do that with one indexed load, instead of a call into the JIT that would
 * usually just return the same pc. */
const uint32_t *trine_jit_entry_table(const TrineJit *j)
{ return j ? j->entry : NULL; }

void trine_jit_stats(const TrineJit *j, uint32_t *regions, size_t *bytes)
{ if (regions) *regions = j ? j->n_compiled : 0; if (bytes) *bytes = j ? j->used : 0; }

uint8_t *trine_jit_dbg_code(TrineJit *j) { return j->code; }
size_t trine_jit_dbg_cap(const TrineJit *j) { return j->cap; }
uint32_t trine_jit_dbg_emitted(const TrineJit *j) { return j->n_emitted; }
int trine_jit_dbg_bails(const TrineJit *j) { return j->n_bails; }
const size_t *trine_jit_dbg_place(const TrineJit *j, int twin) { return j->place[twin ? 1 : 0]; }
size_t   trine_jit_dbg_used(TrineJit *j) { return j->used; }

int trine_jit_supported(void) { return 1; }

#else  /* not x86-64 */

/* Distinct from trine_jit_available(), which asks of a BUILT handle "did this
 * image hold anything native-able". This asks of the TARGET "is there a code
 * generator at all". A harness needs the second: on a machine with no code
 * generator the JIT suite is not a weaker test of the JIT, it is not a test of
 * the JIT at all, and it must say so rather than report 69 passes. */
int trine_jit_supported(void) { return 0; }

TrineJit *trine_jit_build(const TrineImage *img) { (void)img; return NULL; }
TrineJit *trine_jit_build_sized(const TrineImage *img, size_t first) { (void)img; (void)first; return NULL; }
TrineJit *trine_jit_build_ceil(const TrineImage *img, size_t ceil) { (void)img; (void)ceil; return NULL; }
void trine_jit_free(TrineJit *j) { (void)j; }
int  trine_jit_available(const TrineJit *j) { (void)j; return 0; }
int  trine_jit_has_save(const TrineJit *j) { (void)j; return 0; }
uint32_t trine_jit_enter(const TrineJit *j, uint32_t pc, int64_t *r,
                         uint64_t *s, TrineJitCtx *c)
{ (void)j; (void)r; (void)s; (void)c; return pc; }
void trine_jit_stats(const TrineJit *j, uint32_t *rg, size_t *by)
{ (void)j; if (rg) *rg = 0; if (by) *by = 0; }
/* A stub list that has to track the real one is a drift hazard -- see writes_reg's default-deny -- but the
 * compiler catches this one, which is the difference. */
const uint32_t *trine_jit_entry_table(const TrineJit *j) { (void)j; return NULL; }
/* what the tests of the code generator look at: they link here too, ask trine_jit_supported, and stop */
uint8_t *trine_jit_dbg_code(TrineJit *j) { (void)j; return NULL; }
size_t trine_jit_dbg_cap(const TrineJit *j) { (void)j; return 0; }
uint32_t trine_jit_dbg_emitted(const TrineJit *j) { (void)j; return 0; }
int trine_jit_dbg_bails(const TrineJit *j) { (void)j; return 0; }
const size_t *trine_jit_dbg_place(const TrineJit *j, int twin)
{ static const size_t none[6]; (void)j; (void)twin; return none; }
#ifdef TRINE_TEST_ALLOC_FAIL
long trine_test_alloc_fail, trine_test_alloc_seen;
#endif

#endif
