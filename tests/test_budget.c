/* budgets are exact under the JIT, a budget stop resumes, and a verb
 * costs its work.
 *
 * Differential: every conformance program that loads is run unbounded, then at
 * many budgets interpreted and under the JIT. Each stop must be the same in
 * both: trap, pc, steps, the steps the next instruction needs, every register
 * and every byte of memory. Small programs are stopped at EVERY step. Then each
 * is run again in slices, resuming after every stop, and must finish exactly as
 * the unbounded run did. The verb rule is checked by hand on verb_fuse_nested:
 * its one verb has quantity 16, so it costs 1 + 2 = 3 steps; and a copy's rule on copy_move.
 *
 * test_budget [NAME...]: with names, the differential runs only those conformance programs, and every one of
 * them must load; the checks before it run as always. */
#include "../src/trine_int.h"
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int checks = 0, fails = 0;

static void check(const char *what, int ok)
{
    int sweep = what[0] == '#';           /* a sweep line counts only if it fails */
    if (!sweep) checks++;
    if (!ok) fails++;
    if (!ok || !sweep) printf("  %s  %s\n", ok ? "ok  " : "FAIL", what);
}

static TrineImage *load_tasm(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    static char src[1 << 20];
    size_t n = fread(src, 1, sizeof src - 1, f);
    fclose(f);
    src[n] = 0;
    uint8_t *b; size_t nb; char err[256]; TrineImage *img = NULL;
    if (trine_assemble(src, n, &b, &nb, err, sizeof err)) return NULL;
    if (trine_image_load(&img, b, nb, err, sizeof err)) img = NULL;   /* a float image, here */
    free(b);
    return img;
}

/* A stop, everything a host can see of it. */
typedef struct { int trap; uint32_t pc; uint64_t steps; int64_t arg; int64_t R[TRINE_NREG]; uint8_t *mem; uint32_t n; } Stop;

static void take(TrineVM *vm, int trap, Stop *s)
{
    s->trap = trap; s->pc = trine_vm_pc(vm); s->steps = trine_vm_steps(vm);
    s->arg = trap == TRAP_STEP_BUDGET ? trine_vm_trap_arg(vm) : 0;
    for (unsigned r = 0; r < TRINE_NREG; r++) s->R[r] = trine_vm_reg(vm, r);
    s->n = vm->mem.n_mem;
    s->mem = malloc(s->n);
    if (s->mem) memcpy(s->mem, vm->mem.mem, s->n);
}
static int same(const Stop *a, const Stop *b)
{
    return a->trap == b->trap && a->pc == b->pc && a->steps == b->steps && a->arg == b->arg &&
           !memcmp(a->R, b->R, sizeof a->R) && a->n == b->n && a->mem && b->mem && !memcmp(a->mem, b->mem, a->n);
}

/* One run from the entry with budget `b` (0: none), or in slices of `slice`. */
static int run(const TrineImage *img, const TrineJit *jit, uint64_t b, uint64_t slice, Stop *s, uint64_t *native)
{
    TrineVM *vm = NULL;
    if (trine_vm_new(&vm, img, NULL, jit, NULL)) return -1;
    int t = trine_vm_call(vm, trine_image_entry(img), slice ? slice : b);
    /* A host resumes with at least what the stop says it needs: a verb can cost
     * more than a slice, and resuming with less makes no progress. */
    for (long k = 0; slice && t == TRAP_STEP_BUDGET && k < 10000000; k++) {
        uint64_t need = (uint64_t)trine_vm_trap_arg(vm);
        t = trine_vm_resume(vm, slice < need ? need : slice);
    }
    take(vm, t, s);
    if (native) *native = vm->native;
    trine_vm_free(vm);
    return 0;
}

static uint64_t rng = 0x9E3779B97F4A7C15u;
static uint64_t rnd(uint64_t n) { rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17; return n ? rng % n : 0; }

static void program(const char *dir, const char *name, int *tried, long *stops)
{
    char path[600]; snprintf(path, sizeof path, "%s/%s", dir, name);
    TrineImage *img = load_tasm(path);
    if (!img) return;
    TrineJit *jit = trine_jit_build(img);
    Stop full, fj;
    /* The reference run is capped: some programs loop forever on purpose, to
     * test --max-steps. Those, and programs that ask the host, are skipped. */
    if (run(img, NULL, 300001, 0, &full, NULL) || full.trap == TRAP_HOST || full.trap == TRAP_STEP_BUDGET) {
        free(full.mem); trine_jit_free(jit); trine_image_free(img); return;
    }
    (*tried)++;
    char what[700];
    run(img, jit, 0, 0, &fj, NULL);
    snprintf(what, sizeof what, "# %s unbounded", name);
    check(what, same(&full, &fj));
    free(fj.mem);

    uint64_t S = full.steps;
    for (int k = 0; k < (S <= 400 ? (int)S + 1 : 160); k++) {
        uint64_t b = S <= 400 ? (uint64_t)k + 1 : k < 40 ? (uint64_t)k + 1 : k < 60 ? S - 40 + (uint64_t)(k - 20) : 1 + rnd(S);
        Stop i, j;
        run(img, NULL, b, 0, &i, NULL);
        run(img, jit, b, 0, &j, NULL);
        snprintf(what, sizeof what, "# %s budget %llu", name, (unsigned long long)b);
        int ok = same(&i, &j);
        check(what, ok);
        if (!ok) printf("        interp trap %d pc %u steps %llu | jit trap %d pc %u steps %llu\n", i.trap, i.pc,
                        (unsigned long long)i.steps, j.trap, j.pc, (unsigned long long)j.steps);
        (*stops)++;
        free(i.mem); free(j.mem);
    }
    static const uint64_t slices[] = { 1, 3, 17, 1000 };
    for (int k = 0; k < 4; k++) {
        if (slices[k] == 1 && S > 20000) continue;
        Stop i, j;
        run(img, NULL, 0, slices[k], &i, NULL);
        run(img, jit, 0, slices[k], &j, NULL);
        snprintf(what, sizeof what, "# %s in slices of %llu", name, (unsigned long long)slices[k]);
        check(what, same(&i, &full) && same(&j, &full));
        free(i.mem); free(j.mem);
    }
    free(full.mem); trine_jit_free(jit); trine_image_free(img);
}

static void verb_rule(void)
{
    TrineImage *img = load_tasm("tests/conformance/verb_fuse_nested.tasm");
    if (!img) { check("verb_fuse_nested loads", 0); return; }
    uint32_t vpc = 0;
    for (uint32_t i = 0; i < img->n_code; i++) if (T_OP(img->code[i]) == OP_VOP) vpc = i;
    Stop full; run(img, NULL, 0, 0, &full, NULL);
    /* The budget that reaches the verb with fewer than its 3 steps left. */
    TrineVM *vm = NULL; trine_vm_new(&vm, img, NULL, NULL, NULL);
    uint64_t b = 0; int t = 0;
    for (b = 1; b < full.steps; b++) {
        trine_vm_free(vm); vm = NULL; trine_vm_new(&vm, img, NULL, NULL, NULL);
        t = trine_vm_call(vm, trine_image_entry(img), b);
        if (t == TRAP_STEP_BUDGET && trine_vm_pc(vm) == vpc) break;
    }
    uint64_t at = trine_vm_steps(vm);
    check("a verb of quantity 16 the budget cannot cover stops at it, not run, needing 3 steps",
          t == TRAP_STEP_BUDGET && trine_vm_pc(vm) == vpc && trine_vm_trap_arg(vm) == 3 && at == b);
    t = trine_vm_resume(vm, 2);
    check("resumed with 2 steps it stops again where it was, nothing retired",
          t == TRAP_STEP_BUDGET && trine_vm_pc(vm) == vpc && trine_vm_steps(vm) == at && trine_vm_trap_arg(vm) == 3);
    t = trine_vm_resume(vm, 0);
    Stop end; take(vm, t, &end);
    check("resumed without a budget it finishes as the unbounded run did (95 steps)", same(&end, &full) && full.steps == 95);
    free(end.mem); free(full.mem); trine_vm_free(vm); trine_image_free(img);
}

/* a copy costs 1 + ceil(n / 64). copy_move's last copy moves 65 bytes, so it costs 3 steps. */
static void copy_rule(void)
{
    TrineImage *img = load_tasm("tests/conformance/copy_move.tasm");
    if (!img) { check("copy_move loads", 0); return; }
    uint32_t cpc = 0;
    for (uint32_t i = 0; i < img->n_code; i++) if (T_OP(img->code[i]) == OP_COPY) cpc = i;
    Stop full; run(img, NULL, 0, 0, &full, NULL);
    TrineVM *vm = NULL; trine_vm_new(&vm, img, NULL, NULL, NULL);
    uint64_t b = 0; int t = 0;
    for (b = 1; b < full.steps; b++) {
        trine_vm_free(vm); vm = NULL; trine_vm_new(&vm, img, NULL, NULL, NULL);
        t = trine_vm_call(vm, trine_image_entry(img), b);
        if (t == TRAP_STEP_BUDGET && trine_vm_pc(vm) == cpc) break;
    }
    uint64_t at = trine_vm_steps(vm);
    check("a 65-byte copy the budget cannot cover stops at it, not run, needing 3 steps",
          t == TRAP_STEP_BUDGET && trine_vm_pc(vm) == cpc && trine_vm_trap_arg(vm) == 3 && at == b);
    t = trine_vm_resume(vm, 2);
    check("resumed with 2 steps it stops again where it was, nothing retired",
          t == TRAP_STEP_BUDGET && trine_vm_pc(vm) == cpc && trine_vm_steps(vm) == at && trine_vm_trap_arg(vm) == 3);
    t = trine_vm_resume(vm, 0);
    Stop end; take(vm, t, &end);
    check("resumed without a budget it finishes as the unbounded run did (375 steps)", same(&end, &full) && full.steps == 375);
    free(end.mem); free(full.mem); trine_vm_free(vm); trine_image_free(img);
}

/* a span reduction costs 1 + ceil(n / 8). span_i64's last one reduces 31 elements, so it costs 5 steps. */
static void span_rule(void)
{
    TrineImage *img = load_tasm("tests/conformance/span_i64.tasm");
    if (!img) { check("span_i64 loads", 0); return; }
    uint32_t spc = 0;
    for (uint32_t i = 0; i < img->n_code; i++) if (T_OP(img->code[i]) == OP_VMIN64) spc = i;
    Stop full; run(img, NULL, 0, 0, &full, NULL);
    TrineVM *vm = NULL; trine_vm_new(&vm, img, NULL, NULL, NULL);
    uint64_t b = 0; int t = 0;
    for (b = 1; b < full.steps; b++) {
        trine_vm_free(vm); vm = NULL; trine_vm_new(&vm, img, NULL, NULL, NULL);
        t = trine_vm_call(vm, trine_image_entry(img), b);
        if (t == TRAP_STEP_BUDGET && trine_vm_pc(vm) == spc) break;
    }
    uint64_t at = trine_vm_steps(vm);
    check("a 31-element vmin.i64 the budget cannot cover stops at it, not run, needing 5 steps",
          t == TRAP_STEP_BUDGET && trine_vm_pc(vm) == spc && trine_vm_trap_arg(vm) == 5 && at == b);
    t = trine_vm_resume(vm, 4);
    check("resumed with 4 steps it stops again where it was, nothing retired",
          t == TRAP_STEP_BUDGET && trine_vm_pc(vm) == spc && trine_vm_steps(vm) == at && trine_vm_trap_arg(vm) == 5);
    t = trine_vm_resume(vm, 0);
    Stop end; take(vm, t, &end);
    check("resumed without a budget it finishes as the unbounded run did (130 steps)", same(&end, &full) && full.steps == 130);
    free(end.mem); free(full.mem); trine_vm_free(vm); trine_image_free(img);
}

/* vsel costs 1 + ceil(n / 8). vsel_i64_2's first one selects from 40 elements, so it costs 6 steps.
 * vmap and vzip the same; jit_ra_vmap's first of each runs over 16 elements, so each costs 3. */
static void elem_rule(const char *path, uint8_t op, uint64_t need, const char *what)
{
    char name[160];
    TrineImage *img = load_tasm(path);
    if (!img) { check(path, 0); return; }
    uint32_t spc = 0;
    for (uint32_t i = img->n_code; i-- > 0; ) if (T_OP(img->code[i]) == op) spc = i;
    Stop full; run(img, NULL, 0, 0, &full, NULL);
    TrineVM *vm = NULL; trine_vm_new(&vm, img, NULL, NULL, NULL);
    uint64_t b = 0; int t = 0;
    for (b = 1; b < full.steps; b++) {
        trine_vm_free(vm); vm = NULL; trine_vm_new(&vm, img, NULL, NULL, NULL);
        t = trine_vm_call(vm, trine_image_entry(img), b);
        if (t == TRAP_STEP_BUDGET && trine_vm_pc(vm) == spc) break;
    }
    uint64_t at = trine_vm_steps(vm);
    snprintf(name, sizeof name, "%s the budget cannot cover stops at it, not run, needing %llu steps", what,
             (unsigned long long)need);
    check(name, t == TRAP_STEP_BUDGET && trine_vm_pc(vm) == spc && trine_vm_trap_arg(vm) == (int64_t)need && at == b);
    t = trine_vm_resume(vm, need - 1);
    snprintf(name, sizeof name, "%s: resumed with %llu steps it stops again where it was, nothing retired", what,
             (unsigned long long)(need - 1));
    check(name, t == TRAP_STEP_BUDGET && trine_vm_pc(vm) == spc && trine_vm_steps(vm) == at &&
                trine_vm_trap_arg(vm) == (int64_t)need);
    t = trine_vm_resume(vm, 0);
    Stop end; take(vm, t, &end);
    snprintf(name, sizeof name, "%s: resumed without a budget it finishes as the unbounded run did, memory included", what);
    check(name, same(&end, &full));
    free(end.mem); free(full.mem); trine_vm_free(vm); trine_image_free(img);
}

#ifdef TRINE_FLOAT
/* a dot product costs 1 + ceil(n / 8). vdot_vals's last one, vdot2.f32x16 over 33 elements, costs 6. */
static void vdot_rule(void)
{
    TrineImage *img = load_tasm("tests/conformance/vdot_vals.tasm");
    if (!img) { check("vdot_vals loads", 0); return; }
    uint32_t vpc = 0;
    for (uint32_t i = 0; i < img->n_code; i++) if (T_OP(img->code[i]) == OP_VDOT2X) vpc = i;
    Stop full; run(img, NULL, 0, 0, &full, NULL);
    TrineVM *vm = NULL; trine_vm_new(&vm, img, NULL, NULL, NULL);
    uint64_t b = 0; int t = 0;
    for (b = 1; b < full.steps; b++) {
        trine_vm_free(vm); vm = NULL; trine_vm_new(&vm, img, NULL, NULL, NULL);
        t = trine_vm_call(vm, trine_image_entry(img), b);
        if (t == TRAP_STEP_BUDGET && trine_vm_pc(vm) == vpc) break;
    }
    uint64_t at = trine_vm_steps(vm);
    check("a 33-element vdot2.f32x16 the budget cannot cover stops at it, not run, needing 6 steps",
          t == TRAP_STEP_BUDGET && trine_vm_pc(vm) == vpc && trine_vm_trap_arg(vm) == 6 && at == b);
    t = trine_vm_resume(vm, 5);
    check("resumed with 5 steps it stops again where it was, nothing retired",
          t == TRAP_STEP_BUDGET && trine_vm_pc(vm) == vpc && trine_vm_steps(vm) == at && trine_vm_trap_arg(vm) == 6);
    t = trine_vm_resume(vm, 0);
    Stop end; take(vm, t, &end);
    check("resumed without a budget it finishes as the unbounded run did", same(&end, &full) && full.trap == TRAP_NONE);
    free(end.mem); free(full.mem); trine_vm_free(vm); trine_image_free(img);
}

#if defined(_WIN32) && defined(__x86_64__) && defined(__GNUC__)
/* Win64 gives xmm6-xmm15 to the caller, and compiled loops keep float values there (XMM homes). Ten
 * doubles held in them across a compiled run of jit_xmm_chain (ten homes), and again across one stopped by a budget
 * inside its loop, must come back unchanged. The control TRINE_JIT_CTL_XMM_NOSAVE fails it. */
#define XR(n) register double x##n __asm__("xmm" #n) = n + 0.5
#define XPIN() __asm__ volatile("" : "+x"(x6), "+x"(x7), "+x"(x8), "+x"(x9), "+x"(x10), "+x"(x11), "+x"(x12), \
                                     "+x"(x13), "+x"(x14), "+x"(x15))
static __attribute__((noinline)) int xmm_kept(TrineVM *vm, uint32_t entry, uint64_t budget)
{
    XR(6); XR(7); XR(8); XR(9); XR(10); XR(11); XR(12); XR(13); XR(14); XR(15);
    XPIN();
    int t = trine_vm_call(vm, entry, budget);
    XPIN();
    int ok = x6 == 6.5 && x7 == 7.5 && x8 == 8.5 && x9 == 9.5 && x10 == 10.5 && x11 == 11.5 && x12 == 12.5 &&
             x13 == 13.5 && x14 == 14.5 && x15 == 15.5;
    return ok ? t : -1;
}
static void xmm_abi(void)
{
    TrineImage *img = load_tasm("tests/conformance/jit_xmm_chain.tasm");
    if (!img) { check("jit_xmm_chain loads", 0); return; }
    TrineJit *jit = trine_jit_build(img);
    if (!jit || !trine_jit_available(jit)) { trine_jit_free(jit); trine_image_free(img); return; }
    TrineVM *vm = NULL; trine_vm_new(&vm, img, NULL, jit, NULL);
    int t = xmm_kept(vm, trine_image_entry(img), 0);
    trine_vm_free(vm); vm = NULL; trine_vm_new(&vm, img, NULL, jit, NULL);
    int u = xmm_kept(vm, trine_image_entry(img), 200);
    check("xmm6-xmm15 (the caller's on Win64) kept across compiled runs with XMM homes, whole and stopped",
          t == TRAP_NONE && u == TRAP_STEP_BUDGET);
    trine_vm_free(vm); trine_jit_free(jit); trine_image_free(img);
}
#endif
#endif

static void jit_runs(void)
{
    /* 0 li r1,1000 | 1 li r9,1 | 2 add r2,r2,r1 | 3 sub r1,r1,r9 | 4 jnz r1,-2 | 5 halt: 2 + 3000 + 1 */
    const char *src = "        li r1, 1000\n        li r9, 1\nl:      add r2, r2, r1\n        sub r1, r1, r9\n"
                      "        jnz r1, l\n        halt\n";
    uint8_t *b; size_t nb; char err[256]; TrineImage *img = NULL;
    if (trine_assemble(src, strlen(src), &b, &nb, err, sizeof err) || trine_image_load(&img, b, nb, err, sizeof err)) {
        check("loop assembles", 0); return;
    }
    free(b);
    TrineJit *jit = trine_jit_build(img);
    if (!jit || !trine_jit_available(jit)) {
        printf("  skip  no code generator on this target\n");
        trine_jit_free(jit); trine_image_free(img); return;
    }
    Stop s; uint64_t native = 0;
    run(img, jit, 1500, 0, &s, &native);
    check("under a 1,500-step budget the JIT runs (native steps > 1,000) and stops at exactly 1,500",
          s.trap == TRAP_STEP_BUDGET && s.steps == 1500 && native > 1000);
    free(s.mem);
    run(img, jit, 0, 0, &s, &native);
    check("unbounded: 3,003 steps, r2 = 500,500", s.trap == TRAP_NONE && s.steps == 3003 && s.R[2] == 500500);
    free(s.mem); trine_jit_free(jit); trine_image_free(img);
}

/* a size past 65,534 in its upper 32 bits traps alloc having written nothing. Interpreted and compiled, each
 * instruction: the same stop, and memory still all zero. */
static void alloc_rule(void)
{
    static const char *const OPS[2] = { "alloc.arena", "alloc.pool" };
    for (int k = 0; k < 2; k++) {
        char src[160], what[160];
        snprintf(src, sizeof src, ".mem 4096\n        jmp go\ngo:     ldc r1, 4294967301\n        %s r2, r1\n"
                 "        halt\n", OPS[k]);
        uint8_t *b; size_t nb; char err[256]; TrineImage *img = NULL;
        if (trine_assemble(src, strlen(src), &b, &nb, err, sizeof err) || trine_image_load(&img, b, nb, err, sizeof err)) {
            check("the alloc program assembles", 0); return;
        }
        free(b);
        TrineJit *jit = trine_jit_build(img);
        Stop si, sj; uint64_t native = 0;
        run(img, NULL, 0, 0, &si, NULL);
        run(img, jit && trine_jit_available(jit) ? jit : NULL, 0, 0, &sj, &native);
        int zero = si.mem != NULL;
        for (uint32_t i = 0; zero && i < si.n; i++) zero = si.mem[i] == 0;
        snprintf(what, sizeof what, "%s of 2^32 + 5 bytes traps alloc, writes nothing, the same compiled", OPS[k]);
        check(what, si.trap == TRAP_ALLOC && zero && same(&si, &sj));
        free(si.mem); free(sj.mem); trine_jit_free(jit); trine_image_free(img);
    }
}

/* trine_vm_resets counts compiled resets as it counts interpreted ones (the template bumps the VM's own
 * counter through the context's arena pointer): 1,000 resets in a loop, the count read back both ways. */
static void resets_rule(void)
{
    const char *src = ".mem 4096\n        jmp go\ngo:     li r1, 1000\nl:      reset\n        addi r1, r1, -1\n"
                      "        jnz r1, l\n        halt\n";
    uint8_t *b; size_t nb; char err[256]; TrineImage *img = NULL;
    if (trine_assemble(src, strlen(src), &b, &nb, err, sizeof err) || trine_image_load(&img, b, nb, err, sizeof err)) {
        check("the reset loop assembles", 0); return;
    }
    free(b);
    TrineJit *jit = trine_jit_build(img);
    uint64_t n[2] = { 0, 0 }, native = 0;
    for (int k = 0; k < 2; k++) {
        TrineVM *vm = NULL;
        if (trine_vm_new(&vm, img, NULL, k && jit && trine_jit_available(jit) ? jit : NULL, NULL)) continue;
        if (trine_vm_call(vm, trine_image_entry(img), 0) == TRAP_NONE) n[k] = trine_vm_resets(vm);
        if (k) native = vm->native;
        trine_vm_free(vm);
    }
    check("1,000 resets: trine_vm_resets reads 1,000 interpreted and compiled (the loop native)",
          n[0] == 1000 && n[1] == 1000 && (native >= 3000 || !trine_jit_supported()));
    trine_jit_free(jit); trine_image_free(img);
}

/* every step of these runs in compiled code. Each runs interpreted and compiled from its entry, each
 * request answered with its own number (1, 2, ...): the two stops must be the same (trap, pc, steps, registers,
 * memory), and the compiled run's steps all native. A stop or trap left for the interpreter to run, a host without
 * a door after it, or a save area allocated at the first save shows as steps the interpreter ran. */
static int run_answered(const TrineImage *img, const TrineJit *jit, const char *ex, Stop *s, uint64_t *native)
{
    TrineVM *vm = NULL;
    uint32_t entry = trine_image_entry(img), pc;
    for (uint32_t k = 0; ex && k < trine_image_exports(img); k++)     /* entered by an export's name */
        if (!strcmp(trine_image_export(img, k, &pc), ex)) entry = pc;
    if (trine_vm_new(&vm, img, NULL, jit, NULL)) return -1;
    int t = trine_vm_call(vm, entry, 0);
    for (int64_t k = 1; t == TRAP_HOST && k < 100000; k++) {
        trine_vm_set_reg(vm, 0, k);
        t = trine_vm_resume(vm, 0);
    }
    take(vm, t, s);
    *native = vm->native;
    trine_vm_free(vm);
    return 0;
}
static void native_rule(void)
{
    if (!trine_jit_supported()) { printf("  skip  no code generator on this target\n"); return; }
    static const char *const P[] = {
        "host_cached", "host_loop", "host_in_frame", "save_fib", "trap_calldepth", "jit_ra_calldepth",
        "trap_callx_depth", "trap_func", "trap_tailx_neg", "trap_save_full", "trap_save_twice", "trap_falloff",
        "ret_top", "tail_toplevel", "trap_user", "jit_trap_inregion",
        /* bails that go on in the twin, an exported entry, a resume after a final host */
        "jit_hoist_bail", "vsel_edges", "jit_store_check_copy", "jit_reguard_alias", "export_entry:twice", "host_last",
    };
    int bad = 0;
    for (size_t k = 0; k < sizeof P / sizeof P[0]; k++) {
        char name[64], path[128]; snprintf(name, sizeof name, "%s", P[k]);
        char *ex = strchr(name, ':');
        if (ex) *ex++ = 0;
        snprintf(path, sizeof path, "tests/conformance/%s.tasm", name);
        TrineImage *img = load_tasm(path);
        TrineJit *jit = img ? trine_jit_build(img) : NULL;
        Stop a = {0}, c = {0}; uint64_t na = 0, nc = 0;
        int ok = img && jit && trine_jit_available(jit) && run_answered(img, NULL, ex, &a, &na) == 0
                 && run_answered(img, jit, ex, &c, &nc) == 0 && same(&a, &c) && nc == c.steps;
        if (!ok) {
            printf("        %s: interp trap %d pc %u steps %llu | jit trap %d pc %u steps %llu, %llu native\n", P[k],
                   a.trap, a.pc, (unsigned long long)a.steps, c.trap, c.pc, (unsigned long long)c.steps,
                   (unsigned long long)nc);
            bad++;
        }
        free(a.mem); free(c.mem); trine_jit_free(jit); trine_image_free(img);
    }
    check("22 programs of requests, saves, stops, traps, bails and entries: every compiled step native, the stops "
          "the interpreter's", bad == 0);
}

static int named(int argc, char **argv, const char *file, size_t len)
{
    for (int i = 1; i < argc; i++)
        if (strlen(argv[i]) == len && !strncmp(argv[i], file, len)) return 1;
    return argc == 1;
}

/* trine_vm_call clears the save area's ranges of the frames the last run left live, not all of them.
 * A run is stopped five frames deep, each frame having saved two registers (a trap, a budget, a host request never
 * answered); then the same VM is called again, registers set to 0: `all` saves in each of frames 1 to 7 (a range
 * left behind traps save), `none` saves in frame 2 only, returns from frames 7, 6 and 5 and halts in frame 4 (a
 * range left behind at frame 5 puts frame 2's saved values in r2 and r3). Each must end as on a new VM. */
static const char *frames_src =
    "        .export stop_trap\n        .export stop_spin\n        .export stop_host\n"
    "        .export all\n        .export none\n"
    "stop_trap: li r20, 0\n        jmp down\n"
    "stop_spin: li r20, 1\n        jmp down\n"
    "stop_host: li r20, 2\n"
    "down:   li r1, 5\n        li r9, 1\n        call d\n        halt\n"
    "d:      save r2, r3\n        li r2, 70\n        li r3, 71\n        sub r1, r1, r9\n        jz r1, bottom\n"
    "        call d\n        ret\n"
    "bottom: jz r20, b_trap\n        sub r21, r20, r9\n        jz r21, b_spin\n        host 7\n        ret\n"
    "b_trap: trap 9\n"
    "b_spin: jmp b_spin\n"
    "all:    li r1, 7\n        li r9, 1\n        li r2, 11\n        li r3, 12\n        call s\n        halt\n"
    "s:      save r2, r3\n        add r2, r2, r9\n        add r3, r3, r1\n        sub r1, r1, r9\n        jz r1, s_up\n"
    "        call s\n"
    "s_up:   ret\n"
    "none:   li r2, 21\n        li r3, 22\n        call n1\n        halt\n"
    "n1:     call n2\n        ret\n"
    "n2:     save r2, r3\n        li r2, 31\n        li r3, 32\n        call n3\n        ret\n"
    "n3:     call n4\n        ret\n"
    "n4:     call n5\n        halt\n"
    "n5:     li r2, 51\n        li r3, 52\n        call n6\n        ret\n"
    "n6:     call n7\n        ret\n"
    "n7:     ret\n";

static uint32_t export_pc(const TrineImage *img, const char *name)
{
    uint32_t pc = 0;
    for (uint32_t k = 0; k < trine_image_exports(img); k++) {
        uint32_t at; if (!strcmp(trine_image_export(img, k, &at), name)) pc = at;
    }
    return pc;
}

/* `second` on a VM whose last run was `first` (NULL: a new VM): what it ends with, steps counted from its start. */
static int frames_run(const TrineImage *img, const TrineJit *jit, const char *first, int want, const char *second,
                      Stop *s)
{
    TrineVM *vm = NULL;
    if (trine_vm_new(&vm, img, NULL, jit, NULL)) return -1;
    int ok = 1;
    if (first) {
        int t = trine_vm_call(vm, export_pc(img, first), 400);
        ok = t == want && vm->csp == 5;
    }
    memset(vm->R, 0, sizeof vm->R);
    uint64_t before = trine_vm_steps(vm);
    int t = trine_vm_call(vm, export_pc(img, second), 0);
    take(vm, t, s);
    s->steps -= before;
    trine_vm_free(vm);
    return ok;
}

static void frames_rule(void)
{
    uint8_t *b; size_t nb; char err[256]; TrineImage *img = NULL;
    if (trine_assemble(frames_src, strlen(frames_src), &b, &nb, err, sizeof err) ||
        trine_image_load(&img, b, nb, err, sizeof err)) { check("the frames program assembles", 0); return; }
    free(b);
    TrineJit *jit = trine_jit_build(img);
    static const struct { const char *first; int want; const char *what; } F[3] = {
        { "stop_trap", TRAP_USER, "a trap" }, { "stop_spin", TRAP_STEP_BUDGET, "a budget stop" },
        { "stop_host", TRAP_HOST, "a host request never answered" } };
    for (int m = 0; m < 2; m++) {
        const TrineJit *J = m ? jit : NULL;
        if (m && (!jit || !trine_jit_available(jit))) { printf("  skip  no code generator on this target\n"); break; }
        Stop na, nn; frames_run(img, J, NULL, 0, "all", &na); frames_run(img, J, NULL, 0, "none", &nn);
        int sane = na.trap == TRAP_NONE && na.R[2] == 11 && na.R[3] == 12 && nn.trap == TRAP_NONE && nn.R[2] == 51 &&
                   nn.R[3] == 52;
        for (int f = 0; f < 3; f++) {
            Stop a, n; char what[200];
            int oa = frames_run(img, J, F[f].first, F[f].want, "all", &a);
            int on = frames_run(img, J, F[f].first, F[f].want, "none", &n);
            snprintf(what, sizeof what, "%s: after %s five frames deep, a call ends as on a new VM",
                     m ? "compiled" : "interpreted", F[f].what);
            check(what, sane && oa == 1 && on == 1 && same(&a, &na) && same(&n, &nn));
            free(a.mem); free(n.mem);
        }
        free(na.mem); free(nn.mem);
    }
    trine_jit_free(jit); trine_image_free(img);
}

int main(int argc, char **argv)
{
    printf("budgets\n");
    jit_runs();
    verb_rule();
    copy_rule();
    span_rule();
    alloc_rule();
    resets_rule();
    native_rule();
    frames_rule();
    elem_rule("tests/conformance/vsel_i64_2.tasm", OP_VSEL64, 6, "a 40-element vsel.i64");
    elem_rule("tests/conformance/jit_ra_vmap.tasm", OP_VMAP64, 3, "a 16-element vmap.i64");
    elem_rule("tests/conformance/jit_ra_vmap.tasm", OP_VZIP64, 3, "a 16-element vzip.i64");
    /* the 4-byte forms cost the same by element */
    elem_rule("tests/conformance/v32_steps.tasm", OP_VMIN32, 6, "a 40-element vmin.i32");
    elem_rule("tests/conformance/v32_steps.tasm", OP_VMAX32, 4, "a 17-element vmax.i32");
    elem_rule("tests/conformance/v32_steps.tasm", OP_VSEL32, 6, "a 33-element vsel.i32");
#ifdef TRINE_FLOAT
    elem_rule("tests/conformance/v32_steps_f.tasm", OP_VI2F32, 4, "a 20-element vi2f.i32");
    /* vdot2n.f32x16 costs by element over all its rows */
    elem_rule("tests/conformance/vdn_steps.tasm", OP_VDOT2N, 9, "vdot2n.f32x16 over 3 rows of 20");
    vdot_rule();
#if defined(_WIN32) && defined(__x86_64__) && defined(__GNUC__)
    xmm_abi();
#endif
#endif
    const char *dir = "tests/conformance";
    DIR *d = opendir(dir);
    if (!d) { printf("  FAIL  cannot open %s\n", dir); return 1; }
    char *names[512]; int nn = 0;
    for (struct dirent *e; (e = readdir(d)) && nn < 512; ) {
        size_t l = strlen(e->d_name);
        if (l > 5 && !strcmp(e->d_name + l - 5, ".tasm") && named(argc, argv, e->d_name, l - 5))
            names[nn++] = strdup(e->d_name);
    }
    closedir(d);
    int tried = 0, before = fails, least = argc > 1 ? argc - 2 : 50; long stops = 0;
    for (int i = 0; i < nn; i++) { program(dir, names[i], &tried, &stops); free(names[i]); }
    char what[200];
    snprintf(what, sizeof what, "%d programs, %ld budgets: the JIT stops where the interpreter does, "
             "and slices finish as unbounded runs", tried, stops);
    checks++;                                 /* the sweep as one line; failures print above */
    printf("  %s  %s\n", fails == before && tried > least ? "ok  " : "FAIL", what);
    if (tried <= least) fails++;
    printf("budget: %d checks, %d failures\n", checks, fails);
    return fails ? 1 : 0;
}
