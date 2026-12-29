/* the build's list of failure jumps grows as it fills, and a refused build stops at once.
 * */
#include "../src/trine_int.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if defined(_WIN32)
#define PSAPI_VERSION 2         /* GetProcessMemoryInfo from kernel32: no library to name */
#include <windows.h>
#include <psapi.h>
#endif

#define MANY  10000
#define MANY_MOST 7000
#define FUNCS 1500
#define TURNS 3
#define LONG  200000

static int checks = 0, fails = 0;
static void check(const char *prog, const char *what, int ok)
{
    checks++;
    if (!ok) { fails++; printf("  FAIL  %s: %s\n", prog, what); }
}

#if defined(_WIN32)
static void commit(size_t *now, size_t *peak)
{
    PROCESS_MEMORY_COUNTERS c; c.cb = sizeof c;
    if (!GetProcessMemoryInfo(GetCurrentProcess(), &c, sizeof c)) { *now = 0; *peak = (size_t)-1; return; }
    *now = c.PagefileUsage; *peak = c.PeakPagefileUsage;
}
#endif

/* the loop of tests/conformance/jit_twin_loop.tasm: r2, cached for a use the loop never reaches, holds a number */
#define LOOP "        li   r2, 5\n"            \
             "        li   r4, 0\n"            \
             "        li   r5, %d\n"           \
             "        li   r13, 0\n"           \
             "l%d:    jz   r13, s%d\n"         \
             "        ldx.64 r10, r2, r8\n"    \
             "s%d:    addi r0, r0, %d\n"       \
             "        addi r4, r4, 1\n"        \
             "        lt   r12, r4, r5\n"      \
             "        jnz  r12, l%d\n"

/* n regions, a vop after each, then halt: of the loop above, or of one span instruction */
static char *parted(int loops, long n)
{
    size_t cap = 64 + (size_t)n * 320, k = 0;
    char *s = malloc(cap);
    if (!s) exit(2);
    k += (size_t)snprintf(s + k, cap - k, ".entry main\nmain:\n");
    for (long i = 0; i < n; i++) {
        int f = (int)i;
        if (loops) k += (size_t)snprintf(s + k, cap - k, LOOP, TURNS, f, f, f, 1, f);
        else k += (size_t)snprintf(s + k, cap - k, "        vsel.i64 r1, r3, r5\n");
        k += (size_t)snprintf(s + k, cap - k, "        vop r6\n");
    }
    snprintf(s + k, cap - k, "        halt\n");
    return s;
}

static char *bails(void)
{
    size_t cap = 256 + (size_t)FUNCS * 320, n = 0;
    char *s = malloc(cap);
    if (!s) exit(2);
    n += (size_t)snprintf(s + n, cap - n, ".entry main\nmain:   li   r0, 0\n");
    for (int f = 0; f < FUNCS; f++) n += (size_t)snprintf(s + n, cap - n, "        call f%d\n", f);
    n += (size_t)snprintf(s + n, cap - n, "        halt\n");
    for (int f = 0; f < FUNCS; f++)
        n += (size_t)snprintf(s + n, cap - n, "f%d:\n" LOOP "        ret\n", f, TURNS, f, f, f, f + 1, f);
    return s;
}

static TrineImage *load(char *src, uint8_t **bytes)
{
    char err[256] = ""; size_t nb = 0; TrineImage *img = NULL;
    if (trine_assemble(src, strlen(src), bytes, &nb, err, sizeof err)) { printf("assemble: %s\n", err); exit(2); }
    if (trine_image_load(&img, *bytes, nb, err, sizeof err)) { printf("load: %s\n", err); exit(2); }
    free(src);
    return img;
}

static int64_t run(const TrineImage *img, const TrineJit *jit, int *trap, uint64_t *steps)
{
    TrineVM *vm;
    if (trine_vm_new(&vm, img, NULL, jit, NULL)) { *trap = -1; *steps = 0; return 0; }
    *trap = trine_vm_call(vm, trine_image_entry(img), 10000000ull);
    int64_t r = trine_vm_reg(vm, 0);
    *steps = trine_vm_steps(vm);
    trine_vm_free(vm);
    return r;
}

static int no_entry(const TrineJit *j, const TrineImage *img)
{
    const uint32_t *t = trine_jit_entry_table(j);
    for (uint32_t i = 0; i <= img->n_code; i++) if (t[i]) return 0;
    return 1;
}

int main(void)
{
    if (!trine_jit_supported()) {
        printf("test_lists: no code generator for this machine; nothing to check\n0 checks, 0 failed\n");
        return 0;
    }
    uint8_t *bytes = NULL;

    /* many: the first build of the process */
    TrineImage *img = load(parted(1, MANY), &bytes);
#if defined(_WIN32)
    size_t c0, p0, c1, p1;
    commit(&c0, &p0);
#endif
    TrineJit *j = trine_jit_build(img);
#if defined(_WIN32)
    commit(&c1, &p1);
#endif
    uint32_t regions = 0; size_t used = 0;
    if (j) trine_jit_stats(j, &regions, &used);
    check("many", "compiled, a region a loop", j && trine_jit_available(j) && regions == MANY + 1);
    if (j) check("many", "a failure jump or more a region", trine_jit_dbg_bails(j) >= MANY);
#if defined(_WIN32)
    if (getenv("TEST_LISTS_SAY")) printf("many: %zu bytes of commit a region\n", p1 > c0 ? (p1 - c0) / MANY : 0);
    check("many", "the build takes less than MANY_MOST bytes of commit a region",
          p1 != (size_t)-1 && (p1 <= c0 || p1 - c0 < (size_t)MANY * MANY_MOST));
#endif
    trine_jit_free(j); trine_image_free(img); free(bytes);

    /* bails */
    img = load(bails(), &bytes);
    const int64_t want = (int64_t)TURNS * FUNCS * (FUNCS + 1) / 2;
    const uint64_t wsteps = 2 + FUNCS + (uint64_t)FUNCS * 20;
    int trap = 0; uint64_t steps = 0;
    int64_t r = run(img, NULL, &trap, &steps);
    check("bails", "interpreted, the answer and the steps worked out by hand",
          trap == TRAP_NONE && r == want && steps == wsteps);
    j = trine_jit_build(img);
    check("bails", "compiled", j && trine_jit_available(j));
    if (j && trine_jit_available(j)) {
        check("bails", "more than 1,024 failure jumps: the list grew", trine_jit_dbg_bails(j) > 1024);
        check("bails", "its region is paged and has a twin", trine_jit_dbg_place(j, 0)[1] != 0
                                                             && trine_jit_dbg_place(j, 1)[1] != 0);
        r = run(img, j, &trap, &steps);
        check("bails", "compiled, the answer and the steps worked out by hand",
              trap == TRAP_NONE && r == want && steps == wsteps);
    }
    trine_jit_free(j);

    /* paged: the same program under a ceiling of one page */
    j = trine_jit_build_ceil(img, 4096);
    check("paged", "refused: a build with nothing compiled and no entry",
          j && !trine_jit_available(j) && no_entry(j, img));
    if (j) {
        int placed = 0;
        for (int t = 0; t < 2; t++) for (int k = 0; k < 6; k++) placed |= trine_jit_dbg_place(j, t)[k] != 0;
        check("paged", "no part has a place", !placed);
        check("paged", "one region emitted: no twin after the refusal was known", trine_jit_dbg_emitted(j) == 1);
        r = run(img, j, &trap, &steps);
        check("paged", "it runs interpreted to the answer worked out by hand",
              trap == TRAP_NONE && r == want && steps == wsteps);
    }
    trine_jit_free(j); trine_image_free(img); free(bytes);

    /* long */
    img = load(parted(0, LONG), &bytes);
    j = trine_jit_build_ceil(img, 1u << 20);
    check("long", "refused: a build with nothing compiled and no entry",
          j && !trine_jit_available(j) && no_entry(j, img));
    if (j) check("long", "it stopped at the ceiling: no more than 131,073 of its 200,001 regions emitted",
                 trine_jit_dbg_emitted(j) >= 1 && trine_jit_dbg_emitted(j) <= (1u << 20) / 8 + 1);
    trine_jit_free(j); trine_image_free(img); free(bytes);

    printf("%d checks, %d failed\n", checks, fails);
    return fails != 0;
}
