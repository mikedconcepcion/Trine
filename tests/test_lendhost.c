/* the standard host and lent memory in one VM. */
#include "../src/trine.h"
#include "../host/stdhost.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <direct.h>
#define MKDIR(p) _mkdir(p)
#else
#include <sys/stat.h>
#define MKDIR(p) mkdir(p, 0777)
#endif

#define DIR "build/lendhost"
#define GEN 1
#define NLB 72
#define A_BUF 8             /* the three lent objects, 16 bytes each: a buffer, */
#define A_NAME 32           /* the name of a file that exists,                  */
#define A_MISS 56           /* and the name of one that does not                */

static _Alignas(8) uint8_t LB[NLB], PRISTINE[NLB], AFTER[NLB];
static int checks = 0, fails = 0;
static void check(const char *what, int ok)
{
    checks++;
    if (!ok) fails++;
    printf("  %s  %s\n", ok ? "ok  " : "FAIL", what);
}

static int64_t lref(uint32_t at) { return trine_lend_ref(at, 16, GEN); }

static void layout(void)
{
    static const struct { uint32_t at; const char *s; } O[3] = {
        { A_BUF, "read-only bytes." }, { A_NAME, "lh.txt" }, { A_MISS, "missing.txt" } };
    for (int k = 0; k < 3; k++) {
        uint64_t h = trine_lend_header(16, GEN);
        memcpy(LB + O[k].at - 8, &h, 8);
        memcpy(LB + O[k].at, O[k].s, strlen(O[k].s));
    }
    memcpy(PRISTINE, LB, NLB);
    MKDIR("build"); MKDIR(DIR);
    FILE *f = fopen(DIR "/lh.txt", "wb");
    if (!f || fwrite("FILE-CONTENT", 1, 12, f) != 12 || fclose(f)) { printf("cannot write %s/lh.txt\n", DIR); exit(2); }
}

typedef struct { int trap, answer, same; int64_t r0, r7; uint8_t *log; size_t nlog; } Out;

/* Run `src` on a fresh VM whose requests the standard host answers. The lend is read-only, or writable when `rw`.
 * `replay`: a log to answer from. `keep`: return a copy of the recording. r5, r6, r8: the three lent objects. */
static Out run(const char *src, int jit, int rw, const uint8_t *replay, size_t nreplay, int keep)
{
    uint8_t *b; size_t n; char err[200]; Out o; memset(&o, 0, sizeof o);
    if (trine_assemble(src, strlen(src), &b, &n, err, sizeof err)) { printf("assemble: %s\n%s\n", err, src); exit(2); }
    TrineImage *img; TrineVM *vm;
    if (trine_image_load(&img, b, n, err, sizeof err)) { printf("load: %s\n", err); exit(2); }
    TrineJit *j = jit ? trine_jit_build(img) : NULL;
    if (trine_vm_new(&vm, img, NULL, j, NULL)) { printf("vm\n"); exit(2); }
    memcpy(LB, PRISTINE, NLB);
    if (rw ? trine_vm_lend_rw(vm, LB, NLB) : trine_vm_lend(vm, LB, NLB)) { printf("lend\n"); exit(2); }
    trine_vm_set_reg(vm, 5, lref(A_BUF));
    trine_vm_set_reg(vm, 6, lref(A_NAME));
    trine_vm_set_reg(vm, 8, lref(A_MISS));
    TrineStdHost *sh = trine_stdhost_new();
    static char arg0[] = "OVERWRITTEN!";
    static char *argv[] = { arg0 };
    trine_stdhost_args(sh, 1, argv);
    if (trine_stdhost_grant_dir(sh, DIR, 0) != 3) { printf("cannot grant %s\n", DIR); exit(2); }
    if (replay && trine_stdhost_replay(sh, replay, nreplay)) {
        printf("replay: %s\n", trine_stdhost_error(sh)); exit(2);
    }
    trine_vm_call(vm, trine_image_entry(img), 0);
    while (trine_vm_trap(vm) == TRAP_HOST) {
        if ((o.answer = trine_stdhost_answer(sh, vm)) != 0) break;
        trine_vm_resume(vm, 0);
    }
    o.trap = trine_vm_trap(vm); o.r0 = trine_vm_reg(vm, 0); o.r7 = trine_vm_reg(vm, 7);
    o.same = !memcmp(LB, PRISTINE, NLB);
    memcpy(AFTER, LB, NLB);
    if (keep) {
        const uint8_t *l = trine_stdhost_log(sh, &o.nlog);
        if (!(o.log = malloc(o.nlog))) exit(2);
        memcpy(o.log, l, o.nlog);
    }
    trine_stdhost_free(sh); trine_vm_free(vm); trine_jit_free(j); trine_image_free(img); free(b);
    return o;
}

static const char *ARG =                    /* ARG 0 into r5's 16 bytes, at most 12 */
    "    li r1, 0\n    addi r2, r5, 0\n    li r3, 12\n    host 4\n    halt\n";
static const char *READ =                   /* OPEN r6's name for reading (r7: its answer), READ 12 bytes into r5 */
    "    li r1, 3\n    addi r2, r6, 0\n    li r3, 6\n    li r4, 0\n    host 7\n    addi r7, r0, 0\n"
    "    addi r1, r0, 0\n    addi r2, r5, 0\n    li r3, 12\n    host 1\n    halt\n";
static const char *OPEN_MISSING =           /* OPEN r8's name: no such file */
    "    li r1, 3\n    addi r2, r8, 0\n    li r3, 11\n    li r4, 0\n    host 7\n    halt\n";

static void cases(int jit)
{
    const char *e = jit ? "compiled" : "interpreted";
    char what[200];

    Out o = run(ARG, jit, 0, NULL, 0, 0);
    snprintf(what, sizeof what, "T1 %s: ARG into a read-only lend answers BAD_REQUEST (r0 %lld)", e, (long long)o.r0);
    check(what, o.trap == TRAP_NONE && o.r0 == TSH_BAD_REQUEST);
    snprintf(what, sizeof what, "T1 %s: C5, the lent bytes are unchanged (\"%.16s\")", e, (const char *)AFTER + A_BUF);
    check(what, o.same);

    o = run(READ, jit, 0, NULL, 0, 0);
    snprintf(what, sizeof what, "T2 %s: READ into a read-only lend answers BAD_REQUEST (OPEN %lld, READ %lld)", e,
             (long long)o.r7, (long long)o.r0);
    check(what, o.trap == TRAP_NONE && o.r7 > 3 && o.r0 == TSH_BAD_REQUEST);
    snprintf(what, sizeof what, "T2 %s: C5, the lent bytes are unchanged (\"%.16s\")", e, (const char *)AFTER + A_BUF);
    check(what, o.same);

    Out rec = run(ARG, jit, 1, NULL, 0, 1);
    snprintf(what, sizeof what, "T4 %s: ARG into a writable lend answers the length and writes (r0 %lld, \"%.16s\")", e,
             (long long)rec.r0, (const char *)AFTER + A_BUF);
    check(what, rec.trap == TRAP_NONE && rec.r0 == 12 && !memcmp(AFTER + A_BUF, "OVERWRITTEN!tes.", 16));

    o = run(ARG, jit, 0, rec.log, rec.nlog, 0);
    snprintf(what, sizeof what, "T3 %s: that run's log, replayed on a read-only lend, stops (answer %d)", e, o.answer);
    check(what, o.answer == -1 && o.trap == TRAP_HOST);
    snprintf(what, sizeof what, "T3 %s: C5, the lent bytes are unchanged (\"%.16s\")", e, (const char *)AFTER + A_BUF);
    check(what, o.same);
    free(rec.log);

    o = run(OPEN_MISSING, jit, 0, NULL, 0, 0);
    snprintf(what, sizeof what, "T5 %s: OPEN reads its path from a read-only lend: NOT_FOUND (r0 %lld)", e,
             (long long)o.r0);
    check(what, o.trap == TRAP_NONE && o.r0 == TSH_NOT_FOUND && o.same);
}

#ifndef LENDHOST_BEFORE
static void accessor(void)
{
    const char *src = "    halt\n";
    uint8_t *b; size_t n; char err[200];
    TrineImage *img; TrineVM *vm;
    if (trine_assemble(src, strlen(src), &b, &n, err, sizeof err) || trine_image_load(&img, b, n, err, sizeof err) ||
        trine_vm_new(&vm, img, NULL, NULL, NULL)) { printf("T6 setup: %s\n", err); exit(2); }
    memcpy(LB, PRISTINE, NLB);
    int64_t own = 0; void *p = NULL, *q = NULL; uint32_t len = 0;
    trine_host_put(vm, "abcdefgh", 8, &own);
    check("T6: trine_host_get_w resolves the VM's own memory, as trine_host_get does",
          trine_host_get_w(vm, own, &p, &len) == 0 && len == 8 && !memcmp(p, "abcdefgh", 8) &&
          trine_host_get(vm, own, &q, NULL) == 0 && p == q);
    trine_vm_lend_rw(vm, LB, NLB);
    p = NULL; len = 0;
    check("T6: it resolves a writable lend",
          trine_host_get_w(vm, lref(A_BUF), &p, &len) == 0 && p == (void *)(LB + A_BUF) && len == 16);
    check("T6: a stale reference into a writable lend is TRAP_GEN",
          trine_host_get_w(vm, trine_lend_ref(A_BUF, 16, GEN + 1), &p, &len) == TRAP_GEN);
    trine_vm_lend(vm, LB, NLB);
    p = q = NULL;
    check("T6: a read-only lend is TRAP_READONLY, and trine_host_get still reads it",
          trine_host_get_w(vm, lref(A_BUF), &p, &len) == TRAP_READONLY && p == NULL &&
          trine_host_get(vm, lref(A_BUF), &q, &len) == 0 && q == (void *)(LB + A_BUF));
    check("T6: no VM, or nowhere to put the pointer, is refused",
          trine_host_get_w(NULL, own, &p, &len) != 0 && trine_host_get_w(vm, own, NULL, &len) != 0);
    trine_vm_free(vm); trine_image_free(img); free(b);
}
#endif

int main(void)
{
    printf("the standard host and lent memory\n");
    layout();
    cases(0);
    cases(1);
#ifndef LENDHOST_BEFORE
    accessor();
#endif
    printf("lendhost: %d checks, %d failures\n", checks, fails);
    return fails ? 1 : 0;
}
