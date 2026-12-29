/* the short forms of a constant and of a step count (src/jit_x64.h,
 * li_a and add_steps). */
#include "../src/trine_int.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int checks = 0, fails = 0;
static void check(const char *what, int ok)
{
    checks++;
    if (!ok) { fails++; printf("  FAIL  %s\n", what); }
}

/* a constant, the register it goes to, and its bytes in the compiled code: the form, then mov [rbx + 8 r], rax */
typedef struct { const char *op, *text; unsigned reg; uint64_t value; int nform; uint8_t form[10]; } Const;
static const Const CONSTS[] = {
    { "ldc", "0x0",                16, 0x0ull,                5,  { 0xB8, 0x00, 0x00, 0x00, 0x00 } },
    { "ldc", "0x1",                17, 0x1ull,                5,  { 0xB8, 0x01, 0x00, 0x00, 0x00 } },
    { "ldc", "0x7FFFFFFF",         18, 0x7FFFFFFFull,         5,  { 0xB8, 0xFF, 0xFF, 0xFF, 0x7F } },
    { "ldc", "0x80000000",         19, 0x80000000ull,         5,  { 0xB8, 0x00, 0x00, 0x00, 0x80 } },
    { "ldc", "0xFFFFFFFF",         20, 0xFFFFFFFFull,         5,  { 0xB8, 0xFF, 0xFF, 0xFF, 0xFF } },
    { "ldc", "0x100000000",        21, 0x100000000ull,        10, { 0x48, 0xB8, 0, 0, 0, 0, 1, 0, 0, 0 } },
    { "ldc", "0xFFFFFFFFFFFFFFFF", 22, 0xFFFFFFFFFFFFFFFFull, 7,  { 0x48, 0xC7, 0xC0, 0xFF, 0xFF, 0xFF, 0xFF } },
    { "ldc", "0xFFFFFFFF80000000", 23, 0xFFFFFFFF80000000ull, 7,  { 0x48, 0xC7, 0xC0, 0x00, 0x00, 0x00, 0x80 } },
    { "ldc", "0xFFFFFFFF7FFFFFFF", 24, 0xFFFFFFFF7FFFFFFFull, 10,
      { 0x48, 0xB8, 0xFF, 0xFF, 0xFF, 0x7F, 0xFF, 0xFF, 0xFF, 0xFF } },
    { "ldc", "0x8000000000000000", 25, 0x8000000000000000ull, 10, { 0x48, 0xB8, 0, 0, 0, 0, 0, 0, 0, 0x80 } },
    { "ldc", "0x7FFFFFFFFFFFFFFF", 26, 0x7FFFFFFFFFFFFFFFull, 10,
      { 0x48, 0xB8, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x7F } },
    /* li's least and greatest: -131072 is FFFE0000 sign-extended, 131071 is 0001FFFF */
    { "li",  "-131072",            27, 0xFFFFFFFFFFFE0000ull, 7,  { 0x48, 0xC7, 0xC0, 0x00, 0x00, 0xFE, 0xFF } },
    { "li",  "131071",             28, 0x1FFFFull,            5,  { 0xB8, 0xFF, 0xFF, 0x01, 0x00 } },
};
enum { NC = (int)(sizeof CONSTS / sizeof CONSTS[0]) };
#define R0_END 255      /* 127 + 128 */
#define STEPS  273      /* 13 constants, 2 calls, halt; 127 and ret; 128 and ret */

static char *program(void)
{
    size_t cap = 16384, n = 0;
    char *s = malloc(cap);
    if (!s) exit(2);
    n += (size_t)snprintf(s + n, cap - n, ".mem 65536\n.entry main\nmain:\n");
    for (int k = 0; k < NC; k++)
        n += (size_t)snprintf(s + n, cap - n, "        %s r%u, %s\n", CONSTS[k].op, CONSTS[k].reg, CONSTS[k].text);
    n += (size_t)snprintf(s + n, cap - n, "        call f127\n        call f128\n        halt\nf127:\n");
    for (int k = 0; k < 127; k++) n += (size_t)snprintf(s + n, cap - n, "        addi r0, r0, 1\n");
    n += (size_t)snprintf(s + n, cap - n, "        ret\nf128:\n");
    for (int k = 0; k < 128; k++) n += (size_t)snprintf(s + n, cap - n, "        addi r0, r0, 1\n");
    n += (size_t)snprintf(s + n, cap - n, "        ret\n");
    return s;
}

/* how many times `pat` lies in the code */
static int count(const uint8_t *c, size_t used, const uint8_t *pat, size_t np)
{
    int k = 0;
    for (size_t i = 0; i + np <= used; i++) if (!memcmp(c + i, pat, np)) k++;
    return k;
}

static void run(const TrineImage *img, const TrineJit *jit, const char *how)
{
    char what[160];
    TrineVM *vm;
    if (trine_vm_new(&vm, img, NULL, jit, NULL)) { check("a VM", 0); return; }
    int trap = trine_vm_call(vm, trine_image_entry(img), 10000000ull);
    snprintf(what, sizeof what, "%s: it halts with r0 = 255", how);
    check(what, trap == TRAP_NONE && trine_vm_reg(vm, 0) == R0_END);
    for (int k = 0; k < NC; k++) {
        snprintf(what, sizeof what, "%s: r%u holds %s", how, CONSTS[k].reg, CONSTS[k].text);
        check(what, (uint64_t)trine_vm_reg(vm, CONSTS[k].reg) == CONSTS[k].value);
    }
    snprintf(what, sizeof what, "%s: 273 steps retired", how);
    check(what, trine_vm_steps(vm) == STEPS);
    trine_vm_free(vm);

    if (trine_vm_new(&vm, img, NULL, jit, NULL)) { check("a VM", 0); return; }
    trap = trine_vm_call(vm, trine_image_entry(img), STEPS - 1);
    snprintf(what, sizeof what, "%s: 272 steps allowed: it stops for the budget", how);
    check(what, trap == TRAP_STEP_BUDGET);
    trine_vm_free(vm);
    if (trine_vm_new(&vm, img, NULL, jit, NULL)) { check("a VM", 0); return; }
    trap = trine_vm_call(vm, trine_image_entry(img), STEPS);
    snprintf(what, sizeof what, "%s: 273 steps allowed: it halts", how);
    check(what, trap == TRAP_NONE && trine_vm_reg(vm, 0) == R0_END);
    trine_vm_free(vm);
}

int main(void)
{
    if (!trine_jit_supported()) {
        printf("test_short: no code generator for this machine: nothing compared; 0 checks, 0 failed\n");
        return 0;
    }
    char *src = program(), err[256] = "", what[160];
    uint8_t *bytes = NULL;
    size_t nb = 0;
    TrineImage *img = NULL;
    if (trine_assemble(src, strlen(src), &bytes, &nb, err, sizeof err)) { printf("assemble: %s\n", err); return 2; }
    if (trine_image_load(&img, bytes, nb, err, sizeof err)) { printf("load: %s\n", err); return 2; }
    TrineJit *jit = trine_jit_build(img);
    check("it is compiled", jit && trine_jit_available(jit));

    run(img, NULL, "interpreted");
    if (jit && trine_jit_available(jit)) {
        run(img, jit, "compiled");
        size_t used = 0;
        trine_jit_stats(jit, NULL, &used);
        const uint8_t *c = trine_jit_dbg_code(jit);
        for (int k = 0; k < NC; k++) {
            /* the form, then mov [rbx + 8 r], rax: 48 89 83 and 8 r as four bytes (r < 32: one byte, three zeros) */
            uint8_t pat[17];
            size_t np = (size_t)CONSTS[k].nform;
            memcpy(pat, CONSTS[k].form, np);
            pat[np++] = 0x48; pat[np++] = 0x89; pat[np++] = 0x83;
            pat[np++] = (uint8_t)(CONSTS[k].reg * 8u); pat[np++] = 0; pat[np++] = 0; pat[np++] = 0;
            snprintf(what, sizeof what, "the code holds %s for r%u in %d bytes, once", CONSTS[k].text, CONSTS[k].reg,
                     CONSTS[k].nform);
            check(what, count(c, used, pat, np) == 1);
        }
        static const uint8_t s127[] = { 0x49, 0x83, 0xC7, 0x7F }, l127[] = { 0x49, 0x81, 0xC7, 0x7F, 0, 0, 0 };
        static const uint8_t s128[] = { 0x49, 0x83, 0xC7, 0x80 }, l128[] = { 0x49, 0x81, 0xC7, 0x80, 0, 0, 0 };
        check("a count of 127 is add r15, imm8", count(c, used, s127, sizeof s127) >= 1);
        check("a count of 127 is not add r15, imm32", count(c, used, l127, sizeof l127) == 0);
        check("a count of 128 is add r15, imm32", count(c, used, l128, sizeof l128) >= 1);
        check("a count of 128 is not add r15, imm8", count(c, used, s128, sizeof s128) == 0);
    }
    trine_jit_free(jit);
    trine_image_free(img);
    free(bytes);
    free(src);
    printf("test_short: the short forms of a constant and of a step count: %d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
