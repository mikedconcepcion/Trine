/* the compiler's build with each of its allocations failing in turn. */
#include "../src/trine_int.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef TRINE_TEST_ALLOC_FAIL
#error "tests/test_nomem.c is built with -DTRINE_TEST_ALLOC_FAIL"
#endif
extern long trine_test_alloc_fail, trine_test_alloc_seen;

#define TURNS 3

static int checks = 0, fails = 0;
static void check(const char *prog, const char *what, int ok)
{
    checks++;
    if (!ok) { fails++; printf("  FAIL  %s: %s\n", prog, what); }
}

static char *small(int funcs)
{
    size_t cap = 8192 + (size_t)funcs * 400, n = 0;
    char *s = malloc(cap);
    if (!s) exit(2);
    n += (size_t)snprintf(s + n, cap - n, ".mem 1048576\n.entry main\nmain:   li   r0, 0\n");
    for (int f = 0; f < funcs; f++) n += (size_t)snprintf(s + n, cap - n, "        call f%d\n", f);
    n += (size_t)snprintf(s + n, cap - n, "        halt\n");
    for (int f = 0; f < funcs; f++)
        n += (size_t)snprintf(s + n, cap - n,
                              "f%d:    li   r16, %d\n"
                              "        li   r17, 8\n"
                              "        alloc.arena r18, r17\n"
                              "        st.64 r18, r16, 0\n"
                              "        li   r20, %d\n"
                              "l%d:    ld.64 r19, r18, 0\n"
                              "        add  r0, r0, r19\n"
                              "        addi r20, r20, -1\n"
                              "        jnz  r20, l%d\n"
                              "        ret\n", f, f + 1, TURNS, f, f);
    return s;
}

static char *bails(int funcs)
{
    size_t cap = 256 + (size_t)funcs * 320, n = 0;
    char *s = malloc(cap);
    if (!s) exit(2);
    n += (size_t)snprintf(s + n, cap - n, ".entry main\nmain:   li   r0, 0\n");
    for (int f = 0; f < funcs; f++) n += (size_t)snprintf(s + n, cap - n, "        call f%d\n", f);
    n += (size_t)snprintf(s + n, cap - n, "        halt\n");
    for (int f = 0; f < funcs; f++)
        n += (size_t)snprintf(s + n, cap - n,
                              "f%d:    li   r2, 5\n"
                              "        li   r4, 0\n"
                              "        li   r5, %d\n"
                              "        li   r13, 0\n"
                              "l%d:    jz   r13, s%d\n"
                              "        ldx.64 r10, r2, r8\n"
                              "s%d:    addi r0, r0, %d\n"
                              "        addi r4, r4, 1\n"
                              "        lt   r12, r4, r5\n"
                              "        jnz  r12, l%d\n"
                              "        ret\n", f, TURNS, f, f, f, f + 1, f);
    return s;
}

static char *longp(void)
{
    size_t cap = 8192, n = 0;
    char *s = malloc(cap);
    if (!s) exit(2);
    n += (size_t)snprintf(s + n, cap - n, ".entry main\nmain:   li   r0, 5\n        halt\n");
    for (int k = 0; k < 120; k++) n += (size_t)snprintf(s + n, cap - n, "        vsel.i64 r1, r3, r5\n");
    return s;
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

static void one(const char *name, char *src, int64_t want, uint64_t wsteps)
{
    char err[256] = "", what[160];
    uint8_t *bytes = NULL; size_t nb = 0;
    TrineImage *img = NULL;
    if (trine_assemble(src, strlen(src), &bytes, &nb, err, sizeof err)) { printf("assemble: %s\n", err); exit(2); }
    if (trine_image_load(&img, bytes, nb, err, sizeof err)) { printf("load: %s\n", err); exit(2); }
    free(src);

    int trap = 0; uint64_t steps = 0;
    int64_t r = run(img, NULL, &trap, &steps);
    check(name, "interpreted, the answer and the steps worked out by hand",
          trap == TRAP_NONE && r == want && steps == wsteps);

    trine_test_alloc_fail = 0; trine_test_alloc_seen = 0;
    TrineJit *j = trine_jit_build(img);
    long count = trine_test_alloc_seen;
    check(name, "undisturbed: compiled, and it runs to the answer", j && trine_jit_available(j));
    if (j && trine_jit_available(j)) {
        r = run(img, j, &trap, &steps);
        check(name, "undisturbed: the answer and the steps", trap == TRAP_NONE && r == want && steps == wsteps);
    }
    trine_jit_free(j);

    long none = 0, nothing = 0, code = 0, wrong = 0, reached = 0, entries = 0;
    for (long n = 1; n <= count; n++) {
        trine_test_alloc_fail = n;
        j = trine_jit_build(img);
        if (trine_test_alloc_fail == 0) reached++;      /* the n-th allocation was asked for, and failed */
        trine_test_alloc_fail = 0;
        if (!j) none++; else if (!trine_jit_available(j)) nothing++; else code++;
        if (j && !trine_jit_available(j)) {
            const uint32_t *t = trine_jit_entry_table(j);
            for (uint32_t i = 0; i <= img->n_code; i++) if (t[i]) { entries++; break; }
        }
        r = run(img, j, &trap, &steps);
        if (!(trap == TRAP_NONE && r == want && steps == wsteps)) {
            if (!wrong++) printf("  %s: allocation %ld failing: trap %d, r0 %lld, %llu steps\n", name, n, trap,
                                 (long long)r, (unsigned long long)steps);
        }
        trine_jit_free(j);
    }
    printf("%s: %ld allocations in a build; with one failing: %ld no build, %ld nothing compiled, %ld compiled\n",
           name, count, none, nothing, code);
    snprintf(what, sizeof what, "each of its %ld allocations failing in turn: the answer and the steps every time",
             count);
    check(name, what, wrong == 0);
    check(name, "every failure asked for was met", reached == count && count > 10);
    check(name, "a build with nothing compiled has no entry", entries == 0);
    trine_image_free(img); free(bytes);
}

int main(void)
{
    if (!trine_jit_supported()) {
        printf("test_nomem: no code generator for this machine; nothing to check\n0 checks, 0 failed\n");
        return 0;
    }
    one("small", small(3), TURNS * 6, 2 + 3 + 3 * (6 + 4 * TURNS));
    one("bails", bails(1100), (int64_t)TURNS * 1100 * 1101 / 2, 2 + 1100 + 20 * 1100);
    one("long", longp(), 5, 2);
    printf("%d checks, %d failed\n", checks, fails);
    return fails != 0;
}
