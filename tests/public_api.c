/* an embedder's whole session through the PUBLIC headers alone.
 *
 * It includes trine.h and stdhost.h and nothing internal, so it compiles only
 * while the public header carries every name docs/EMBEDDING.md uses; the probes
 * in tests/public_leak.c prove the internal names stay out. `build.sh api`
 * builds and runs both. Every expected value is worked out by hand from SRC:
 * five instructions, each retired once, the two host stops included. */
#include "../src/trine.h"
#include "../host/stdhost.h"
#include <stdlib.h>
#include <string.h>

static int fails = 0, checks = 0;

static void check(const char *what, int ok)
{
    checks++;
    if (!ok) fails++;
    printf("  %s  %s\n", ok ? "ok  " : "FAIL", what);
}

static const char *SRC =
    "        host 3                     ; ARGC: two arguments\n"
    "        mov  r10, r0\n"
    "        host 4096                  ; the embedder's own request\n"
    "        add  r10, r10, r0          ; 2 + 40\n"
    "        halt\n";

/* the opaque API's own promises. f doubles r1; the guest calls it,
 * and so does the host, which a top-level `ret` now allows. Counted by hand:
 * the guest run retires li, call, add, ret, halt (5); the host's call of f
 * retires add, ret (2 more). */
static const char *SRC43 =
    "        .export f                  ; the host finds f by name\n"
    "        li   r1, 5                 ; pc 0\n"
    "        call f                     ; pc 1\n"
    "        halt                       ; pc 2\n"
    "f:      add  r0, r1, r1            ; pc 3\n"
    "        ret                        ; pc 4\n";

static void phase43(void)
{
    uint8_t *bytes; size_t nb; char err[256];
    TrineImage *img = NULL;
    if (trine_assemble(SRC43, strlen(SRC43), &bytes, &nb, err, sizeof err) ||
        trine_image_load(&img, bytes, nb, err, sizeof err)) {
        printf("  FAIL  phase 43 image: %s\n", err); fails++; return;
    }
    check("the engine implements this header's API", trine_api() == TRINE_API &&
          strcmp(trine_release(), TRINE_RELEASE) == 0);
    uint32_t imem = trine_image_mem(img);           /* 65,536: the assembler's default */

    TrineVM *vm = NULL;
    TrineOptions o = TRINE_OPTIONS_INIT;
    o.mem = imem - 8;
    int ok = trine_vm_new(&vm, img, NULL, NULL, &o) == TRINE_REFUSED && !vm;
    o.mem = TRINE_MAX_MEM + 8;
    ok = ok && trine_vm_new(&vm, img, NULL, NULL, &o) == TRINE_REFUSED && !vm;
    o.mem = 0; o.size = sizeof o + 8;               /* a newer host's options */
    ok = ok && trine_vm_new(&vm, img, NULL, NULL, &o) == TRINE_REFUSED && !vm;
    check("options refused: memory below the image's, above the cap, an unknown size", ok);

    o.size = sizeof o; o.mem = 2 * imem;
    check("a VM with twice the memory the image asks for",
          trine_vm_new(&vm, img, NULL, NULL, &o) == 0 && trine_vm_mem_size(vm) == 2 * imem);
    trine_vm_free(vm); vm = NULL;
    check("no options: the image's memory",
          trine_vm_new(&vm, img, NULL, NULL, NULL) == 0 && trine_vm_mem_size(vm) == imem);
    if (!vm) { fails++; trine_image_free(img); free(bytes); return; }

    check("an entry outside the code is refused and changes nothing",
          trine_vm_call(vm, 5, 0) == TRINE_REFUSED && trine_vm_steps(vm) == 0 &&
          trine_vm_trap(vm) == TRAP_NONE);
    int trap = trine_vm_call(vm, trine_image_entry(img), 0);
    check("the guest calls f: r0 = 10, halted at pc 2 after 5 steps",
          trap == TRAP_NONE && trine_vm_reg(vm, 0) == 10 && trine_vm_pc(vm) == 2 && trine_vm_steps(vm) == 5);
    uint32_t f = 0;
    check("the image exports f at word 3", trine_image_exports(img) == 1 &&
          trine_image_lookup(img, "f", &f) == 0 && f == 3);
    trine_vm_set_reg(vm, 1, 21);
    trap = trine_vm_call(vm, f, 0);
    check("the host calls f: its ret returns here, r0 = 42 at pc 4, 7 steps",
          trap == TRAP_NONE && trine_vm_reg(vm, 0) == 42 && trine_vm_pc(vm) == 4 && trine_vm_steps(vm) == 7);
    check("a returned VM refuses to resume", trine_vm_resume(vm, 0) == TRINE_REFUSED);

    trine_vm_set_reg(vm, TRINE_NREG + 9, 77);
    check("a register index is taken modulo 64", trine_vm_reg(vm, 9) == 77);

    uint32_t u0 = trine_vm_mem_used(vm);
    int64_t ref;
    ok = trine_host_put(vm, NULL, 100, &ref) == 0;
    uint32_t u1 = trine_vm_mem_used(vm);
    trine_vm_reset(vm);
    check("memory used: a 100-byte object claims 100 or more, reset returns it",
          ok && u1 >= u0 + 100 && u1 <= u0 + 100 + 16 && trine_vm_mem_used(vm) == u0);

    trine_vm_free(vm);
    trine_vm_free(NULL);
    trine_image_free(img);
    trine_image_free(NULL);
    free(bytes);
}

/* TrineOptions.depth. f calls itself by callx until the stack is full: 1 + depth + 1 steps. */
static const char *SRC104 = ".func f\n        li   r1, 0\nf:      callx r1\n";

static int deep(const TrineImage *img, const TrineJit *jit, const TrineOptions *o, uint64_t steps)
{
    TrineVM *vm = NULL;
    if (trine_vm_new(&vm, img, NULL, jit, o)) return 0;
    int ok = trine_vm_call(vm, trine_image_entry(img), 0) == TRAP_CALL_DEPTH && trine_vm_pc(vm) == 1 &&
             trine_vm_steps(vm) == steps;
    trine_vm_free(vm);
    return ok;
}

static void phase104(void)
{
    uint8_t *bytes; size_t nb; char err[256];
    TrineImage *img = NULL;
    if (trine_assemble(SRC104, strlen(SRC104), &bytes, &nb, err, sizeof err) ||
        trine_image_load(&img, bytes, nb, err, sizeof err)) {
        printf("  FAIL  phase 104 image: %s\n", err); fails++; return;
    }
    TrineJit *jit = trine_jit_build(img);
    for (int k = 0; k < 2; k++) {
        const TrineJit *j = k ? jit : NULL;
        if (k && !(jit && trine_jit_available(jit))) break;
        TrineOptions o = TRINE_OPTIONS_INIT;
        o.size = 16; o.pad = 0xFFFFFFFFu; o.depth = 7;    /* a 1.0 host: its size stops before depth */
        check(k ? "1.0-sized options: 1,024 frames (JIT)" : "1.0-sized options: 1,024 frames", deep(img, j, &o, 1026));
        o.size = sizeof o; o.depth = 5;
        check(k ? "depth 5: the sixth call traps (JIT)" : "depth 5: the sixth call traps", deep(img, j, &o, 7));
        o.depth = TRINE_MAX_DEPTH;
        check(k ? "depth TRINE_MAX_DEPTH (JIT)" : "depth TRINE_MAX_DEPTH", deep(img, j, &o, TRINE_MAX_DEPTH + 2ull));
    }
    TrineVM *vm = NULL;
    TrineOptions o = TRINE_OPTIONS_INIT;
    o.depth = TRINE_MAX_DEPTH + 1;
    check("depth past TRINE_MAX_DEPTH is refused", trine_vm_new(&vm, img, NULL, NULL, &o) == TRINE_REFUSED && !vm);
    trine_jit_free(jit);
    trine_image_free(img);
    free(bytes);
}

int main(void)
{
    phase43();
    phase104();
    uint8_t *bytes; size_t nb; char err[256];
    TrineImage *img = NULL;
    if (trine_assemble(SRC, strlen(SRC), &bytes, &nb, err, sizeof err) ||
        trine_image_load(&img, bytes, nb, err, sizeof err)) {
        printf("  FAIL  assemble or load: %s\n", err);
        return 1;
    }
    uint32_t sites = 0;
    int ok = trine_image_host_next(img, 0, &sites) == 3 && sites == 1;
    ok = ok && trine_image_host_next(img, 4, NULL) == 4096;
    ok = ok && trine_image_host_next(img, 4097, NULL) == TRINE_NO_HOST;
    check("reach: requests 3 and 4096, nothing else", ok);
    check("reach: 3 is the standard host's argc", strcmp(trine_stdhost_service(3, NULL), "argc") == 0);

    TrinePool *pool = trine_pool_create(2);
    TrineJit *jit = trine_jit_build(img);
    check("a JIT exactly where the target has a code generator",
          (jit != NULL && trine_jit_available(jit)) == (trine_jit_supported() != 0));

    TrineVM *vm = NULL;
    check("open", trine_vm_new(&vm, img, pool, jit, NULL) == 0);

    int64_t ref = 0; void *p = NULL; uint32_t len = 0;
    ok = trine_host_put(vm, "hi", 2, &ref) == 0 && trine_host_get(vm, ref, &p, &len) == 0;
    check("host data: put two bytes, get them back", ok && len == 2 && memcmp(p, "hi", 2) == 0);

    static char a0[] = "x", a1[] = "y";
    static char *argv[] = { a0, a1 };
    TrineStdHost *h = trine_stdhost_new();
    trine_stdhost_args(h, 2, argv);
    int trap = trine_vm_call(vm, trine_image_entry(img), 0);
    check("stops at host 3", trap == TRAP_HOST && trine_vm_trap_arg(vm) == 3 && trine_vm_pc(vm) == 0);
    check("the standard host answers it", trine_stdhost_answer(h, vm) == 0 && trine_vm_reg(vm, 0) == 2);
    trap = trine_vm_resume(vm, 0);
    check("stops at host 4096, which is ours", trap == TRAP_HOST && trine_vm_trap_arg(vm) == 4096 &&
          trine_stdhost_answer(h, vm) == 1);
    trine_vm_set_reg(vm, 0, 40);
    trap = trine_vm_resume(vm, 0);
    check("halts with r10 = 42 after 5 steps", trap == TRAP_NONE && trine_vm_reg(vm, 10) == 42 && trine_vm_steps(vm) == 5);
    check("a halted VM refuses to resume", trine_vm_resume(vm, 0) == TRINE_REFUSED);
    check("trap names", strcmp(trine_trap_name(TRAP_HOST), "host") == 0);
    size_t loglen = 0;
    check("one request recorded (header + one entry)",
          trine_stdhost_log(h, &loglen) != NULL && loglen == 96 + 80);
    trine_vm_reset(vm);

    trine_stdhost_free(h);
    trine_vm_free(vm);
    trine_jit_free(jit);
    trine_pool_destroy(pool);
    trine_image_free(img);
    free(bytes);
    printf("\npublic api: %d checks, %d failures\n", checks, fails);
    return fails ? 1 : 0;
}
