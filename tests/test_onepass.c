/* the compile at start in one pass. */
#include "../src/trine_int.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if defined(_WIN32)
#include <windows.h>
#endif

#define TURNS 3

static int checks = 0, fails = 0;
static void check(const char *prog, const char *what, int ok)
{
    checks++;
    if (!ok) { fails++; printf("  FAIL  %s: %s\n", prog, what); }
}

/* `funcs` functions as tests/test_place.c makes them; funcs 0: the plain program; funcs -1: the long one */
static char *program(int funcs)
{
    size_t cap = 8192 + (size_t)(funcs > 0 ? funcs : 0) * 400, n = 0;
    char *s = malloc(cap);
    if (!s) exit(2);
    if (funcs == 0) {
        snprintf(s, cap, ".entry main\nmain:   li   r0, 7\n        addi r0, r0, 35\n        halt\n");
        return s;
    }
    if (funcs < 0) {
        n += (size_t)snprintf(s + n, cap - n, ".entry main\nmain:   li   r0, 5\n        halt\n");
        for (int k = 0; k < 120; k++) n += (size_t)snprintf(s + n, cap - n, "        vsel.i64 r1, r3, r5\n");
        return s;
    }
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

#if defined(_WIN32)
/* the bytes from p on that hold memory, as one run of pages; 0 when p's page holds none */
static size_t held(const void *p)
{
    MEMORY_BASIC_INFORMATION m;
    if (!VirtualQuery(p, &m, sizeof m) || m.State != MEM_COMMIT) return 0;
    return m.RegionSize;
}
#endif

static void one(const char *name, int funcs, int64_t want, int paged_twin)
{
    char *src = program(funcs), err[256] = "", what[160];
    int f0 = fails;                     /* a build is run only while no check of its program has failed */
    uint8_t *bytes = NULL; size_t nb = 0;
    TrineImage *img = NULL;
    if (trine_assemble(src, strlen(src), &bytes, &nb, err, sizeof err)) { printf("assemble: %s\n", err); exit(2); }
    if (trine_image_load(&img, bytes, nb, err, sizeof err)) { printf("load: %s\n", err); exit(2); }
    free(src);

    int itrap = 0; uint64_t isteps = 0;
    int64_t ir = run(img, NULL, &itrap, &isteps);
    check(name, "interpreted, it halts with the answer worked out by hand", itrap == TRAP_NONE && ir == want);

    TrineJit *ref = trine_jit_build_sized(img, 0);
    check(name, "the build's own guess: compiled", ref && trine_jit_available(ref));
    if (!ref || !trine_jit_available(ref)) { trine_jit_free(ref); trine_image_free(img); free(bytes); return; }
    uint32_t rregions = 0; size_t rused = 0, rcap = trine_jit_dbg_cap(ref);
    trine_jit_stats(ref, &rregions, &rused);
    check(name, "the buffer is whole pages and holds the code", rcap >= rused && rused > 0 && !(rcap & 4095));
    size_t words = img->n_code;
    size_t guess = (words * 384u + 65536u + 4095u) & ~(size_t)4095u;
    if (funcs < 0) check(name, "it needs more than the build's own guess", rcap > guess);
    else check(name, "the build's own guess is enough for it", rcap <= guess);
    if (paged_twin) check(name, "its region is paged and has a twin", trine_jit_dbg_place(ref, 0)[1] != 0
                                                                     && trine_jit_dbg_place(ref, 1)[1] != 0);

    const size_t first[4] = { 4096, rcap, rcap > 4096 ? rcap - 4096 : 4096, rcap + (1u << 20) };
    static const char *fname[4] = { "one page", "the exact size", "a page short", "far too large" };
    int same = 1;
    for (int k = 0; k < 4; k++) {
        TrineJit *j = trine_jit_build_sized(img, first[k]);
        snprintf(what, sizeof what, "first buffer %s: compiled", fname[k]);
        check(name, what, j && trine_jit_available(j));
        if (!j || !trine_jit_available(j)) { same = 0; trine_jit_free(j); continue; }
        uint32_t regions = 0; size_t used = 0;
        trine_jit_stats(j, &regions, &used);
        int eq = regions == rregions && used == rused && trine_jit_dbg_cap(j) == rcap;
        snprintf(what, sizeof what, "first buffer %s: the same regions, bytes in use and buffer size", fname[k]);
        check(name, what, eq);
        int code = eq && !memcmp(trine_jit_dbg_code(j), trine_jit_dbg_code(ref), rused);
        snprintf(what, sizeof what, "first buffer %s: the same code, byte for byte", fname[k]);
        check(name, what, code);
        int tab = !memcmp(trine_jit_entry_table(j), trine_jit_entry_table(ref), (words + 1) * sizeof(uint32_t));
        snprintf(what, sizeof what, "first buffer %s: the same entry table", fname[k]);
        check(name, what, tab);
#if defined(_WIN32)
        snprintf(what, sizeof what, "first buffer %s: memory is held for the buffer and no further", fname[k]);
        check(name, what, held(trine_jit_dbg_code(j)) == rcap
                          && (k != 3 || held(trine_jit_dbg_code(j) + rcap) == 0));
#endif
        if (eq && code && tab && fails == f0) {
            int trap = 0; uint64_t steps = 0;
            int64_t r = run(img, j, &trap, &steps);
            snprintf(what, sizeof what, "first buffer %s: it runs to the answer in the interpreter's steps", fname[k]);
            check(name, what, trap == TRAP_NONE && r == want && steps == isteps);
        } else same = 0;
        trine_jit_free(j);
    }
    if (same && fails == f0) {
        int trap = 0; uint64_t steps = 0;
        int64_t r = run(img, ref, &trap, &steps);
        check(name, "the build's own guess: it runs to the answer in the interpreter's steps",
              trap == TRAP_NONE && r == want && steps == isteps);
    }
    trine_jit_free(ref); trine_image_free(img); free(bytes);
}

int main(void)
{
    if (!trine_jit_supported()) {
        printf("test_onepass: no code generator for this machine; nothing to check\n0 checks, 0 failed\n");
        return 0;
    }
    one("small", 3, TURNS * 6, 0);
    one("paged", 110, TURNS * 110 * 111 / 2, 1);
    one("plain", 0, 42, 0);
    one("long", -1, 5, 0);
    printf("%d checks, %d failed\n", checks, fails);
    return fails != 0;
}
