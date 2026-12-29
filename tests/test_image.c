/* image version 4. Branch targets relative to the branch, so code can
 * pass 262,144 words; and typed sections after the data, of which EXPORTS is
 * the first. Images are built by hand here, so each rule is attacked directly.
 * Every expected value is worked out by hand from the listed words. */
#include "../src/trine_int.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int checks = 0, fails = 0;

static void check(const char *what, int ok)
{
    checks++;
    if (!ok) fails++;
    printf("  %s  %s\n", ok ? "ok  " : "FAIL", what);
}

static void w16(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void w32(uint8_t *p, uint32_t v) { for (int i = 0; i < 4; i++) p[i] = (uint8_t)(v >> (8 * i)); }

/* An image of `n` code words, no constants, data or functions, then `nsec`
 * section bytes. `flags` and `w36` are written as given, to attack them. */
static uint8_t *build(const uint32_t *code, uint32_t n, unsigned version, unsigned flags, uint32_t w36,
                      const uint8_t *sec, uint32_t nsec, size_t *len)
{
    *len = 40 + (size_t)n * 4 + nsec;
    uint8_t *b = calloc(1, *len);
    if (!b) { printf("  FAIL  out of memory\n"); exit(1); }
    w32(b, TRINE_MAGIC); w16(b + 4, version); w16(b + 6, flags);
    w32(b + 8, n); w32(b + 24, 65536); w32(b + 36, w36);
    for (uint32_t i = 0; i < n; i++) w32(b + 40 + (size_t)i * 4, code[i]);
    if (nsec) memcpy(b + 40 + (size_t)n * 4, sec, nsec);
    return b;
}

static TrineImage *img;
static char err[256];

/* Loads; 1 if accepted. The image stays in `img` until the next call. */
static int load(const uint8_t *b, size_t len)
{
    trine_image_free(img); img = NULL;
    return trine_image_load(&img, b, len, err, sizeof err) == 0;
}
static int load_v(const uint32_t *code, uint32_t n, const uint8_t *sec, uint32_t nsec)
{
    size_t len; uint8_t *b = build(code, n, TRINE_IMAGE_VERSION, nsec ? TRINE_IMG_SECTIONS : 0, nsec, sec, nsec, &len);
    int ok = load(b, len); free(b); return ok;
}

/* A section under construction. */
static uint8_t S[1024]; static uint32_t ns;
static void u32(uint32_t v) { w32(S + ns, v); ns += 4; }
static void bytes(const char *t) { size_t k = strlen(t); memcpy(S + ns, t, k); ns += (uint32_t)k; }
/* EXPORTS of `count` (word, name) pairs. */
static void exports(int count, const uint32_t *pcs, const char *const *names)
{
    uint32_t len = 4;
    for (int i = 0; i < count; i++) len += 8 + (uint32_t)strlen(names[i]);
    u32(TRINE_SEC_EXPORTS); u32(len); u32((uint32_t)count);
    for (int i = 0; i < count; i++) { u32(pcs[i]); u32((uint32_t)strlen(names[i])); bytes(names[i]); }
}

/* A whole run, interpreted or under the JIT. */
static int run(uint32_t entry, int jit, int64_t *r0, uint32_t *pc, uint64_t *steps)
{
    TrineJit *j = jit ? trine_jit_build(img) : NULL;
    TrineVM *vm = NULL;
    int t = trine_vm_new(&vm, img, NULL, j, NULL);
    if (!t) t = trine_vm_call(vm, entry, 0);
    if (vm) { *r0 = trine_vm_reg(vm, 0); *pc = trine_vm_pc(vm); *steps = trine_vm_steps(vm); }
    trine_vm_free(vm); trine_jit_free(j);
    return t;
}

#define REL(k) ((uint32_t)(k) & 0x3FFFFu)

static void branches(void)
{
    printf("relative branch targets\n");
    uint32_t back[] = { OP_HALT, t_enc_ri(OP_JMP, 0, REL(-1)) };
    check("jmp -1 at word 1 (to word 0) is accepted", load_v(back, 2, NULL, 0));
    uint32_t under[] = { t_enc_ri(OP_JMP, 0, REL(-1)), OP_HALT };
    check("jmp -1 at word 0 (to word -1) is refused", !load_v(under, 2, NULL, 0) && strstr(err, "target -1"));
    uint32_t fwd[] = { t_enc_ri(OP_JZ, 1, 2), OP_HALT, OP_HALT };
    check("jz +2 at word 0 of 3 is accepted", load_v(fwd, 3, NULL, 0));
    uint32_t over[] = { t_enc_ri(OP_JZ, 1, 3), OP_HALT, OP_HALT };
    check("jz +3 at word 0 of 3 is refused", !load_v(over, 3, NULL, 0));

    /* 0 li r1,3 | 1 li r9,1 | 2 sub r1,r1,r9 | 3 jnz r1,-1 | 4 halt: 2 + 3 x 2 + 1 = 9 steps */
    uint32_t loop[] = { t_enc_ri(OP_LI, 1, 3), t_enc_ri(OP_LI, 9, 1), t_enc_rrr(OP_SUB, 1, 1, 9, 0),
                        t_enc_ri(OP_JNZ, 1, REL(-1)), OP_HALT };
    int64_t r0; uint32_t pc; uint64_t st, st2; int64_t r02; uint32_t pc2;
    int ok = load_v(loop, 5, NULL, 0) && run(0, 0, &r0, &pc, &st) == TRAP_NONE && pc == 4 && st == 9;
    ok = ok && run(0, 1, &r02, &pc2, &st2) == TRAP_NONE && pc2 == 4 && st2 == 9;
    check("a backward loop runs 9 steps to pc 4, interpreted and under the JIT", ok);

    /* Past 262,144 words: 0 li r1,7 | 1 call +131071 -> 131072 jmp +131071 -> 262143
     * jmp +37854 -> 299997 add r0,r1,r1 | 299998 ret -> 2 halt. 7 steps, r0 14. */
    const uint32_t N = 300000;
    uint32_t *big = malloc((size_t)N * 4);
    if (!big) { printf("  FAIL  out of memory\n"); exit(1); }
    for (uint32_t i = 0; i < N; i++) big[i] = OP_HALT;
    big[0] = t_enc_ri(OP_LI, 1, 7);
    big[1] = t_enc_ri(OP_CALL, 0, 131071);
    big[131072] = t_enc_ri(OP_JMP, 0, 131071);
    big[262143] = t_enc_ri(OP_JMP, 0, 37854);
    big[299997] = t_enc_rrr(OP_ADD, 0, 1, 1, 0);
    big[299998] = OP_RET;
    ok = load_v(big, N, NULL, 0) && run(0, 0, &r0, &pc, &st) == TRAP_NONE && r0 == 14 && pc == 2 && st == 7;
    ok = ok && run(0, 1, &r02, &pc2, &st2) == TRAP_NONE && r02 == 14 && pc2 == 2 && st2 == 7;
    check("300,000 words: a call and two jumps reach word 299,997 and return; 7 steps, both ways", ok);
    free(big);

    size_t len; uint8_t *b = build(back, 2, 3, 0, 0, NULL, 0, &len);
    check("a version-3 image (absolute targets) is refused", !load(b, len) && strstr(err, "version 3"));
    free(b);
}

static void sections(void)
{
    printf("sections\n");
    const uint32_t code[] = { OP_HALT, t_enc_ri(OP_LI, 0, 5), OP_RET };
    static const uint32_t pcs[] = { 1, 0 };
    static const char *const names[] = { "five", "start" };

    ns = 0; exports(2, pcs, names);
    int ok = load_v(code, 3, S, ns) && trine_image_exports(img) == 2;
    uint32_t pc = 99, pc1 = 99;
    const char *n1 = ok ? trine_image_export(img, 1, &pc1) : NULL;
    ok = ok && n1 && strcmp(n1, "start") == 0 && pc1 == 0 && trine_image_export(img, 2, NULL) == NULL;
    ok = ok && trine_image_lookup(img, "five", &pc) == 0 && pc == 1 && trine_image_lookup(img, "six", &pc) == -1;
    int64_t r0; uint32_t at; uint64_t st;
    ok = ok && run(pc, 0, &r0, &at, &st) == TRAP_NONE && r0 == 5 && at == 2 && st == 2;
    check("EXPORTS: two names, looked up and enumerated; calling 'five' returns 5 after 2 steps", ok);

    ns = 0; u32(7); u32(3); bytes("abc"); exports(2, pcs, names);
    check("an unknown optional section (type 7) is skipped", load_v(code, 3, S, ns) && trine_image_exports(img) == 2);
    ns = 0; u32(TRINE_SEC_REQUIRED | 7u); u32(0);
    check("an unknown required section is refused", !load_v(code, 3, S, ns) && strstr(err, "required"));
    ns = 0; exports(1, pcs, names); exports(1, pcs + 1, names + 1);
    check("a second EXPORTS section is refused", !load_v(code, 3, S, ns) && strstr(err, "second"));

    static const uint32_t far[] = { 3 };
    ns = 0; exports(1, far, names);
    check("an export outside the code is refused", !load_v(code, 3, S, ns) && strstr(err, "outside code"));
    static const char *const twice[] = { "a", "a" };
    ns = 0; exports(2, pcs, twice);
    check("a name exported twice is refused", !load_v(code, 3, S, ns) && strstr(err, "twice"));
    static const char *const spaced[] = { "a b" };
    ns = 0; exports(1, pcs, spaced);
    check("a name with a space is refused", !load_v(code, 3, S, ns) && strstr(err, "byte 20"));
    static const char *const empty[] = { "" };
    ns = 0; exports(1, pcs, empty);
    check("an empty name is refused", !load_v(code, 3, S, ns));
    char longn[257]; memset(longn, 'x', 256); longn[256] = 0;
    const char *const longv[] = { longn };
    ns = 0; exports(1, pcs, longv);
    check("a 256-byte name is refused", !load_v(code, 3, S, ns) && strstr(err, "256 bytes"));

    ns = 0; exports(1, pcs, names); w32(S + 4, 4 + 8 + 4 + 1); S[ns++] = 0;   /* one byte too many */
    check("EXPORTS with a byte left over is refused", !load_v(code, 3, S, ns) && strstr(err, "left over"));
    ns = 0; u32(7); u32(100);
    check("a section longer than what remains is refused", !load_v(code, 3, S, ns) && strstr(err, "remain"));

    size_t len; uint8_t *b;
    ns = 0; exports(1, pcs, names);
    b = build(code, 3, TRINE_IMAGE_VERSION, TRINE_IMG_SECTIONS, 0, S, ns, &len);
    int r = load(b, len); free(b);
    b = build(code, 3, TRINE_IMAGE_VERSION, TRINE_IMG_SECTIONS, 4, S, 4, &len);
    r = r || load(b, len); free(b);
    check("flag 1 with 0 or 4 section bytes is refused", !r);
    b = build(code, 3, TRINE_IMAGE_VERSION, 0, ns, S, ns, &len);
    check("sections without flag 1 are refused (word 36 is reserved)", !load(b, len) && strstr(err, "reserved"));
    free(b);
    b = build(code, 3, TRINE_IMAGE_VERSION, 2, 0, NULL, 0, &len);
    check("an unknown flag bit is refused", !load(b, len) && strstr(err, "flag"));
    free(b);
}

int main(void)
{
    printf("image version 4\n");
    branches();
    sections();
    trine_image_free(img);
    printf("image: %d checks, %d failures\n", checks, fails);
    return fails ? 1 : 0;
}
