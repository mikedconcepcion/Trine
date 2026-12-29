/* lent memory. */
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

#define NCH 4
#define ROWS 512
#define CHB (ROWS * 8)
#define GEN 7
#define CAP (1 << 17)
static uint8_t LB[CAP + 64], LB2[256];      /* +64: slack the past-end control may read */
static uint32_t CUR = 8, NB;
static uint8_t PRISTINE[CAP + 64], AFTER[2][CAP + 64];   /* LB before, and after each run */
static uint8_t BEFORE[CAP + 64];                         /* LB as a read-only run began */
static int c5_runs = 0, c5_changed = 0;
static int64_t VAL[NCH][ROWS], KEY[NCH][ROWS];
static uint32_t PA, PV[NCH], PK[NCH], PTS, PTF, PTG, PPR, PDRO, PDOK, PDRD, PEND;

static uint32_t place(uint8_t *b, uint32_t *cur, uint32_t size)
{
    uint32_t at = *cur;
    uint64_t h = trine_lend_header(size, GEN);
    memcpy(b + at - 8, &h, 8);
    *cur = (at + size + 7u) / 8u * 8u + 8u;
    return at;
}
static int64_t R(uint32_t at, uint32_t len) { return trine_lend_ref(at, len, GEN); }
static void put(uint32_t at, int64_t v) { memcpy(LB + at, &v, 8); }

static void layout(void)
{
    uint64_t s = 1;
    for (int c = 0; c < NCH; c++)
        for (int r = 0; r < ROWS; r++) {
            s *= 6364136223846793005ull; VAL[c][r] = (int64_t)(s >> 33);
            s *= 6364136223846793005ull; KEY[c][r] = (int64_t)(s >> 61);          /* 0..7 */
        }
    PA = place(LB, &CUR, 64);
    for (int i = 0; i < 64; i++) LB[PA + i] = (uint8_t)(0x80 + i * 3);
    for (int c = 0; c < NCH; c++) { PV[c] = place(LB, &CUR, CHB); memcpy(LB + PV[c], VAL[c], CHB); }
    for (int c = 0; c < NCH; c++) { PK[c] = place(LB, &CUR, CHB); memcpy(LB + PK[c], KEY[c], CHB); }
    PTS = place(LB, &CUR, NCH * 8);
    PTF = place(LB, &CUR, 2 * NCH * 8);                /* FSCAN: value chunks, then key chunks */
    PTG = place(LB, &CUR, 2 * NCH * 8);                /* GROUP: key chunks, then value chunks */
    for (int c = 0; c < NCH; c++) {
        put(PTS + 8 * c, R(PV[c], CHB));
        put(PTF + 8 * c, R(PV[c], CHB)); put(PTF + 8 * (NCH + c), R(PK[c], CHB));
        put(PTG + 8 * c, R(PK[c], CHB)); put(PTG + 8 * (NCH + c), R(PV[c], CHB));
    }
    PPR = place(LB, &CUR, 32);                         /* value > 2^30 AND key < 4 */
    put(PPR, 1 << 30); put(PPR + 8, 1); put(PPR + 16, 4); put(PPR + 24, 2);
    PDRO = place(LB, &CUR, 16);
    PDOK = place(LB, &CUR, 64);
    PDRD = place(LB, &CUR, 64);
    uint32_t d[2] = { PDOK, PDRD };
    for (int k = 0; k < 2; k++) {                      /* SCAN descriptors; PDOK's REF0 is set per VM */
        uint16_t kind = 3, acc = 2; uint32_t qty = NCH * ROWS;
        memcpy(LB + d[k], &kind, 2); memcpy(LB + d[k] + 2, &acc, 2); memcpy(LB + d[k] + 4, &qty, 4);
        put(d[k] + 8, k ? R(PDRO, 16) : 0); put(d[k] + 16, R(PTS, NCH * 8));
        put(d[k] + 32, 1 << 30); put(d[k] + 40, NCH); put(d[k] + 48, ROWS);
    }
    PEND = CUR + 1;                                    /* the last object: 7 bytes, ending the lend */
    uint64_t h = trine_lend_header(8, GEN);
    memcpy(LB + PEND - 8, &h, 8);
    for (int i = 0; i < 8; i++) LB[PEND + i] = (uint8_t)(0xA0 + i);
    NB = PEND + 7;
    uint32_t c2 = 8, a2 = place(LB2, &c2, 64);         /* a second lend: A with other bytes */
    for (int i = 0; i < 64; i++) LB2[a2 + i] = (uint8_t)(0x11 * (i % 15));
}

typedef struct { int rc, trap; uint32_t pc, pad; uint64_t steps; int64_t r[16]; } Out;
static uint64_t NATIVE;     /* the last run's steps retired in compiled code */

static uint8_t *img_bytes(const char *src, size_t *n)
{
    uint8_t *b; char err[256];
    if (trine_assemble(src, strlen(src), &b, n, err, sizeof err)) { printf("assemble: %s\n%s\n", err, src); exit(2); }
    return b;
}

/* Run `src` on a fresh VM: lend `lend` (0 none, 1 LB, 2 LB2), the references in r46..r59. */
static Out run(const char *src, int jit, int lend)
{
    size_t n; uint8_t *b = img_bytes(src, &n);
    TrineImage *img; TrineVM *vm; char err[160]; Out o; memset(&o, 0, sizeof o);
    if (trine_image_load(&img, b, n, err, sizeof err)) { printf("load: %s\n", err); exit(2); }
    TrineJit *j = jit ? trine_jit_build(img) : NULL;
    if (trine_vm_new(&vm, img, NULL, j, NULL)) { printf("vm\n"); exit(2); }
    int64_t dst = 0;
    trine_host_put(vm, NULL, 16, &dst);
    if (lend == 3) memcpy(LB, PRISTINE, sizeof LB);
    put(PDOK + 8, dst);
    if (lend == 1) { trine_vm_lend(vm, LB, NB); memcpy(BEFORE, LB, sizeof LB); }
    if (lend == 3) trine_vm_lend_rw(vm, LB, NB);
    if (lend == 2) trine_vm_lend(vm, LB2, sizeof LB2);
    int64_t regs[14] = { R(PA, 64) + ((int64_t)1 << 48), R(8, 8) - 4, R(PV[0], CHB), dst, R(PA, 64), R(PTS, NCH * 8),
                         R(PTF, 2 * NCH * 8), R(PTG, 2 * NCH * 8), R(PPR, 32), R(PDOK, 64), R(PDRD, 64), R(PDRO, 16),
                         R(PEND, 8), R(PEND, 7) };
    for (int k = 0; k < 14; k++) trine_vm_set_reg(vm, 46 + k, regs[k]);
    trine_vm_set_reg(vm, 1, (int64_t)1 << 30);           /* SCAN_SRC's threshold */
    o.rc = trine_vm_call(vm, trine_image_entry(img), 0);
    o.trap = trine_vm_trap(vm); o.pc = trine_vm_pc(vm); o.steps = trine_vm_steps(vm);
    NATIVE = vm->native;
    for (int k = 0; k < 16; k++) o.r[k] = trine_vm_reg(vm, k);
    if (lend == 1) { c5_runs++; c5_changed += memcmp(BEFORE, LB, sizeof LB) != 0; }
    if (lend == 3) { memcpy(AFTER[jit], LB, sizeof LB); memcpy(LB, PRISTINE, sizeof LB); }
    trine_vm_free(vm); trine_jit_free(j); trine_image_free(img); free(b);
    return o;
}

/* Interpreted and compiled agree on everything; returns the interpreted run. */
static Out both(const char *name, const char *src, int lend)
{
    Out a = run(src, 0, lend), c = run(src, 1, lend);
    char what[200];
    snprintf(what, sizeof what, "%s: interpreted = compiled (trap %d at pc %u, %llu steps, %llu native)", name,
             a.trap, a.pc, (unsigned long long)a.steps, (unsigned long long)NATIVE);
    check(what, !memcmp(&a, &c, sizeof a) && (lend != 3 || !memcmp(AFTER[0], AFTER[1], sizeof LB)));
    return a;
}

/* After both(): the compiled run retired at least `min` steps natively. */
static void native(const char *name, uint64_t min)
{
    if (!trine_jit_supported()) { printf("        skip  %s: no code generator on this target\n", name); return; }
    char what[200];
    snprintf(what, sizeof what, "%s: compiled code ran it (%llu native steps, at least %llu)", name,
             (unsigned long long)NATIVE, (unsigned long long)min);
    check(what, NATIVE >= min);
}

#define HEAD ".mem 262144\n.entry main\nmain:\n"
static void expect_trap(const char *name, const char *body, int trap)
{
    char src[2048]; snprintf(src, sizeof src, HEAD "%shalt\n", body);
    Out o = both(name, src, 1);
    char what[200]; snprintf(what, sizeof what, "%s: traps %s", name, trine_trap_name(trap));
    check(what, o.trap == trap);
}

static int64_t sx(uint32_t at, int w)
{
    int64_t v = 0; memcpy(&v, LB + at, (size_t)w);
    if (w < 8 && (v >> (8 * w - 1) & 1)) v -= (int64_t)1 << (8 * w);
    return v;
}

static const char *SCAN_SRC = HEAD
    "    reset\n    li r10, 16\n    alloc.arena r11, r10\n    alloc.arena r12, r10\n    li r10, 64\n    alloc.arena r13, r10\n"
    "    li r14, 3\n    st.16 r13, r14, 0\n    li r14, 2\n    st.16 r13, r14, 2\n    ldc r14, 2048\n    st.32 r13, r14, 4\n"
    "    st.64 r13, r11, 8\n    st.64 r13, r51, 16\n    mov r14, r1\n    st.64 r13, r14, 32\n"
    "    li r14, 4\n    st.64 r13, r14, 40\n    ldc r14, 512\n    st.64 r13, r14, 48\n"
    "    vop r13\n    ld.64 r1, r11, 0\n    ld.64 r2, r11, 8\n"
    "    li r10, 32\n    alloc.arena r15, r10\n    li r16, 0\n    li r17, 4\n"
    "cp:\n    ldx.64 r30, r51, r16\n    li r31, 0\n    ldc r34, 4096\n    alloc.arena r32, r34\n    li r33, 0\n"
    "    copy r32, r30, r34\n    stx.64 r15, r32, r16\n    addi r16, r16, 8\n    addi r17, r17, -1\n    jnz r17, cp\n"
    "    st.64 r13, r12, 8\n    st.64 r13, r15, 16\n    vop r13\n    ld.64 r3, r12, 0\n    ld.64 r4, r12, 8\n    halt\n";

static void scan_ref(int64_t th, int64_t *cnt, int64_t *sum)
{
    *cnt = *sum = 0;
    for (int c = 0; c < NCH; c++) for (int r = 0; r < ROWS; r++) if (VAL[c][r] > th) { ++*cnt; *sum += VAL[c][r]; }
}

static void reads(void)
{
    /* The forms the JIT compiles first (ld.64, ldx.N: 11 steps), then the narrow ld.N, which it leaves to the
     * interpreter. */
    Out o = both("loads", HEAD
        "    li r20, 16\n    ldx.64 r5, r50, r20\n    li r20, 24\n    ldx.32 r6, r50, r20\n    li r20, 28\n"
        "    ldx.16 r7, r50, r20\n    li r20, 63\n    ldx.8 r8, r50, r20\n    ld.64 r1, r50, 0\n"
        "    li r20, 6\n    ldx.8 r12, r59, r20\n"
        "    ld.32 r2, r50, 8\n    ld.16 r3, r50, 12\n    ld.8 r4, r50, 14\n    ld.8 r9, r50, 63\n    rlen r10, r50\n"
        "    ld.32 r11, r59, 0\n    halt\n", 1);
    native("loads", 11);
    check("loads: every width, sign-extended, as C reads the same bytes; the last lent byte",
          o.trap == TRAP_NONE && o.r[1] == sx(PA, 8) && o.r[2] == sx(PA + 8, 4) && o.r[3] == sx(PA + 12, 2) &&
          o.r[4] == sx(PA + 14, 1) && o.r[5] == sx(PA + 16, 8) && o.r[6] == sx(PA + 24, 4) &&
          o.r[7] == sx(PA + 28, 2) && o.r[8] == sx(PA + 63, 1) && o.r[9] == o.r[8] && o.r[10] == 64 &&
          o.r[11] == sx(PEND, 4) && o.r[12] == sx(PEND + 6, 1));
    o = both("copy from lent bytes", HEAD
        "    mov r30, r50\n    li r31, 0\n    li r34, 64\n    alloc.arena r32, r34\n    li r33, 0\n"
        "    copy r32, r30, r34\n    ld.64 r1, r32, 0\n    ld.64 r2, r32, 56\n    halt\n", 1);
    native("copy from lent bytes", 3);
    check("copy from lent bytes: the VM's copy holds them", o.r[1] == sx(PA, 8) && o.r[2] == sx(PA + 56, 8));
    int64_t cnt, sum;
    scan_ref(1 << 30, &cnt, &sum);
    o = both("SCAN", SCAN_SRC, 1);
    native("SCAN's copy loop", 40);
    check("SCAN over a lent chunk table = over the VM's own copy = C", o.trap == TRAP_NONE && o.r[1] == cnt &&
          o.r[2] == sum && o.r[3] == cnt && o.r[4] == sum && cnt > 0);
    int64_t fc = 0, fs = 0;
    for (int c = 0; c < NCH; c++) for (int r = 0; r < ROWS; r++)
        if (VAL[c][r] > (1 << 30) && KEY[c][r] < 4) { fc++; fs += VAL[c][r]; }
    o = both("FSCAN", HEAD
        "    li r10, 16\n    alloc.arena r11, r10\n    li r10, 64\n    alloc.arena r13, r10\n"
        "    li r14, 4\n    st.16 r13, r14, 0\n    li r14, 2\n    st.16 r13, r14, 2\n    ldc r14, 4096\n    st.32 r13, r14, 4\n"
        "    st.64 r13, r11, 8\n    st.64 r13, r52, 16\n    st.64 r13, r54, 24\n    li r14, 2\n    st.64 r13, r14, 32\n"
        "    li r14, 4\n    st.64 r13, r14, 40\n    ldc r14, 512\n    st.64 r13, r14, 48\n"
        "    vop r13\n    ld.64 r1, r11, 0\n    ld.64 r2, r11, 8\n    halt\n", 1);
    check("FSCAN over lent columns, its predicates lent too = C", o.trap == TRAP_NONE && o.r[1] == fc && o.r[2] == fs);
    int64_t gc = 0, gs = 0;
    for (int c = 0; c < NCH; c++) for (int r = 0; r < ROWS; r++) { gc += KEY[c][r] + 1; gs += VAL[c][r] * (KEY[c][r] + 1); }
    o = both("GROUP", HEAD
        "    li r10, 128\n    alloc.arena r11, r10\n    li r10, 64\n    alloc.arena r13, r10\n"
        "    li r14, 5\n    st.16 r13, r14, 0\n    li r14, 2\n    st.16 r13, r14, 2\n    ldc r14, 2048\n    st.32 r13, r14, 4\n"
        "    st.64 r13, r11, 8\n    st.64 r13, r53, 16\n    li r14, 8\n    st.64 r13, r14, 32\n"
        "    li r14, 4\n    st.64 r13, r14, 40\n    ldc r14, 512\n    st.64 r13, r14, 48\n    vop r13\n"
        "    li r20, 0\n    li r21, 1\n    li r22, 8\n    li r1, 0\n    li r2, 0\n"
        "gl:\n    ldx.64 r23, r11, r20\n    addi r24, r20, 8\n    ldx.64 r25, r11, r24\n    mul r23, r23, r21\n"
        "    add r1, r1, r23\n    mul r25, r25, r21\n    add r2, r2, r25\n    addi r20, r20, 16\n    addi r21, r21, 1\n"
        "    addi r22, r22, -1\n    jnz r22, gl\n    halt\n", 1);
    check("GROUP over lent key and value chunks = C", o.trap == TRAP_NONE && o.r[1] == gc && o.r[2] == gs);
    o = both("a lent descriptor", HEAD "    vop r55\n    ld.64 r1, r49, 0\n    ld.64 r2, r49, 8\n    halt\n", 1);
    check("a descriptor in lent bytes, writing the VM's memory", o.trap == TRAP_NONE && o.r[1] == cnt && o.r[2] == sum);
    int64_t s0 = 0;
    for (int r = 0; r < ROWS; r++) s0 += VAL[0][r];
    o = both("a hoisted loop", HEAD
        "    li r1, 0\n    li r2, 0\n    ldc r3, 512\nlp:\n    ldx.64 r4, r48, r2\n    add r1, r1, r4\n"
        "    addi r2, r2, 8\n    addi r3, r3, -1\n    jnz r3, lp\n    halt\n", 1);
    native("a hoisted loop", 2560);
    check("a loop over a lent chunk = C", o.trap == TRAP_NONE && o.r[1] == s0);
    /* the 4-byte scans read lent bytes as the 8-byte forms do (the chunk's 512 words as 1,024
     * elements) */
    int64_t mn = INT64_MAX, mx = INT64_MIN, in = 0;
    for (int i = 0; i < 2 * ROWS; i++) {
        int32_t x; memcpy(&x, (const char *)VAL[0] + 4 * i, 4);
        if (x < mn) mn = x;
        if (x > mx) mx = x;
        in += x >= 1 && x <= (1 << 29);
    }
    o = both("the 4-byte scans", HEAD
        "    jmp go\ngo:\n    mov r10, r48\n    li r11, 0\n    ldc r3, 1024\n    vmin.i32 r1, r10, r3\n"
        "    vmax.i32 r2, r10, r3\n    li r4, 0\n    li r5, 0\n    ldc r6, 1024\n    li r7, 1\n"
        "    ldc r8, 536870912\n    vsel.i32 r4, r10, r6\n    li r10, 0\n    halt\n", 1);
    native("the 4-byte scans", 256);
    check("vmin.i32, vmax.i32 and vsel.i32 over a lent chunk = C",
          o.trap == TRAP_NONE && o.r[1] == mn && o.r[2] == mx && o.r[6] == in);
    /* ahead over lent bytes runs its block's lent half: inside them, across their
     * end, past it and before them; nothing changes and nothing faults */
    o = both("ahead of lent bytes", HEAD
        "    jmp go\ngo:\n    li r1, 0\n    ldc r2, 4096\n    ahead r48, r1, r2\n    ldc r1, 4000\n"
        "    ahead r48, r1, r2\n    ldc r1, 1000000\n    ahead r48, r1, r2\n    li r1, -64\n"
        "    ahead r48, r1, r2\n    li r2, -1\n    ahead r50, r1, r2\n    ld.64 r3, r48, 0\n    li r1, 0\n"
        "    li r2, 0\n    halt\n", 1);
    native("ahead of lent bytes", 10);
    check("ahead of lent bytes changes nothing, and the read after it = C",
          o.trap == TRAP_NONE && o.r[3] == VAL[0][0]);
}

static void refusals(void)
{
    static const char *W[4] = { "64", "32", "16", "8" };
    char name[64], body[256];
    for (int k = 0; k < 4; k++) {
        snprintf(name, sizeof name, "st.%s into lent bytes", W[k]);
        snprintf(body, sizeof body, "    li r1, 5\n    st.%s r50, r1, 0\n", W[k]);
        expect_trap(name, body, TRAP_READONLY);
        snprintf(name, sizeof name, "stx.%s into lent bytes", W[k]);
        snprintf(body, sizeof body, "    li r1, 5\n    li r2, 8\n    stx.%s r50, r1, r2\n", W[k]);
        expect_trap(name, body, TRAP_READONLY);
    }
    expect_trap("copy into lent bytes", "    li r34, 64\n    alloc.arena r30, r34\n    li r31, 0\n    mov r32, r50\n"
                "    li r33, 0\n    li r34, 8\n    copy r32, r30, r34\n", TRAP_READONLY);
    expect_trap("vmap into lent bytes", "    li r34, 64\n    alloc.arena r30, r34\n    li r31, 0\n    mov r32, r50\n"
                "    li r33, 0\n    li r34, 1\n    li r35, 0\n    li r36, 0\n    vmap.i64 r32, r30, r34\n", TRAP_READONLY);
    expect_trap("vzip into lent bytes", "    li r34, 64\n    alloc.arena r30, r34\n    li r31, 0\n    mov r32, r50\n"
                "    li r33, 0\n    li r34, 1\n    li r35, 0\n    vzip.i64 r32, r30, r34\n", TRAP_READONLY);
    /* vsel.i32's destination is checked as a store's */
    expect_trap("vsel.i32 into lent bytes", "    li r34, 64\n    alloc.arena r30, r34\n    li r31, 0\n"
                "    mov r32, r50\n    li r33, 0\n    li r34, 2\n    li r35, 0\n    li r36, 0\n"
                "    vsel.i32 r32, r30, r34\n", TRAP_READONLY);
    expect_trap("free of a lent object", "    free r50\n", TRAP_READONLY);
    expect_trap("free of a lent object, compiled", "    li r6, 40\n    li r3, 64\nlp:\n    alloc.pool r5, r6\n"
                "    free r5\n    addi r3, r3, -1\n    jnz r3, lp\n    free r50\n", TRAP_READONLY);
    native("free of a lent object, compiled (alloc.pool and free in compiled code)", 256);
    expect_trap("a lent descriptor writing lent bytes", "    vop r56\n", TRAP_READONLY);
    expect_trap("the VM's descriptor writing lent bytes", "    li r10, 64\n    alloc.arena r13, r10\n"
                "    li r14, 3\n    st.16 r13, r14, 0\n    li r14, 2\n    st.16 r13, r14, 2\n    ldc r14, 2048\n"
                "    st.32 r13, r14, 4\n    st.64 r13, r57, 8\n    st.64 r13, r51, 16\n    li r14, 4\n    st.64 r13, r14, 40\n"
                "    ldc r14, 512\n    st.64 r13, r14, 48\n    vop r13\n", TRAP_READONLY);
    expect_trap("a hoisted loop storing through a lent reference", "    li r2, 0\n    li r3, 4\n"
                "lp:\n    ldx.64 r4, r48, r2\n    stx.64 r48, r4, r2\n    addi r2, r2, 8\n    addi r3, r3, -1\n"
                "    jnz r3, lp\n", TRAP_READONLY);
    expect_trap("one byte past the lent bytes", "    ld.8 r1, r58, 0\n", TRAP_SPAN);
    expect_trap("an offset below 2^31 + 8", "    ld.8 r1, r47, 0\n", TRAP_SPAN);
    expect_trap("ldx's index past a lent object", "    ldc r2, 4096\n    ldx.64 r1, r48, r2\n", TRAP_SPAN);
    expect_trap("stx's index past a lent object (span before readonly)", "    ldc r2, 4096\n    stx.64 r48, r1, r2\n",
                TRAP_SPAN);
    expect_trap("a stale generation", "    ld.64 r1, r46, 0\n", TRAP_GEN);
    Out o = both("nothing lent", HEAD "    ld.64 r1, r50, 0\n    halt\n", 0);
    check("nothing lent: span", o.trap == TRAP_SPAN);
}

static void lends(void)
{
    const char *src = HEAD "    ld.64 r1, r50, 0\n    halt\n";
    Out a = both("the first lend", src, 1), b = both("a second lend", src, 2);
    check("a second lend replaces the first", a.trap == TRAP_NONE && b.trap == TRAP_NONE && a.r[1] == sx(PA, 8) &&
          b.r[1] != a.r[1]);
    size_t n; uint8_t *bytes = img_bytes(src, &n);
    TrineImage *img; TrineVM *vm; char err[160];
    if (trine_image_load(&img, bytes, n, err, sizeof err) || trine_vm_new(&vm, img, NULL, NULL, NULL)) exit(2);
    trine_vm_set_reg(vm, 50, R(PA, 64));
    int bad = trine_vm_lend(vm, LB, 7) == -1 && trine_vm_lend(vm, LB, (size_t)TRINE_LEND_MAX + 1) == -1 &&
              trine_vm_lend(NULL, LB, NB) == -1;
    check("lends under 8 bytes, over TRINE_LEND_MAX, or with no VM are refused", bad);
    trine_vm_lend(vm, LB, NB);
    void *p = NULL; uint32_t len = 0;
    check("trine_host_get on a lent reference reads the lent bytes",
          trine_host_get(vm, R(PA, 64), &p, &len) == 0 && p == LB + PA && len == 64);
    trine_vm_call(vm, trine_image_entry(img), 0);
    int was = trine_vm_trap(vm) == TRAP_NONE;
    trine_vm_lend(vm, NULL, 0);
    trine_vm_call(vm, trine_image_entry(img), 0);
    check("a withdrawn lend traps span", was && trine_vm_trap(vm) == TRAP_SPAN);
    trine_vm_free(vm); trine_image_free(img); free(bytes);
}

/* Twelve VMs, one lend: each item a SCAN at its own threshold. */
#define ITEMS 48
static uint8_t *SB; static size_t SN;
static int64_t GOT[ITEMS][2];
static void *m_open(void *c, uint32_t w)
{
    (void)c; (void)w;
    TrineImage *img; TrineVM *vm; char err[160];
    if (trine_image_load(&img, SB, SN, err, sizeof err)) return NULL;
    TrineJit *j = trine_jit_build(img);
    if (trine_vm_new(&vm, img, NULL, j, NULL)) return NULL;
    trine_vm_lend(vm, LB, NB);
    void **s = malloc(3 * sizeof *s); s[0] = img; s[1] = j; s[2] = vm;
    return s;
}
static void m_run(void *c, void *st, uint32_t i)
{
    (void)c;
    void **s = st;
    if (!s) return;
    TrineVM *vm = s[2];
    trine_vm_set_reg(vm, 51, R(PTS, NCH * 8));
    trine_vm_set_reg(vm, 1, (int64_t)i << 25);
    if (trine_vm_call(vm, trine_image_entry(s[0]), 0) == 0) { GOT[i][0] = trine_vm_reg(vm, 1); GOT[i][1] = trine_vm_reg(vm, 2); }
}
static void m_close(void *c, void *st)
{
    (void)c;
    void **s = st;
    if (s) { trine_vm_free(s[2]); trine_jit_free(s[1]); trine_image_free(s[0]); free(s); }
}

static void many(void)
{
    SB = img_bytes(SCAN_SRC, &SN);
    memset(GOT, 0xFF, sizeof GOT);
    TrinePool *p = trine_pool_create(12);
    TrineMany job = { m_open, m_run, m_close, NULL };
    int w = trine_run_many(p, ITEMS, &job);
    trine_pool_destroy(p);
    int ok = 1;
    for (int i = 0; i < ITEMS; i++) {
        int64_t cnt, sum; scan_ref((int64_t)i << 25, &cnt, &sum);
        ok = ok && GOT[i][0] == cnt && GOT[i][1] == sum;
    }
    char what[160];
    snprintf(what, sizeof what, "%d items on %d workers, every VM borrowing one lend: each equals C", ITEMS, w);
    check(what, ok && w >= 1);
    free(SB);
}

/* the bytes a writable-lend run should leave: PRISTINE, the VM's descriptor reference as run() put it,
 * then the writes. */
static uint8_t EXP[CAP + 64];
static void expect_from(void) { memcpy(EXP, PRISTINE, sizeof EXP); memcpy(EXP + PDOK + 8, AFTER[0] + PDOK + 8, 8); }
static void w64(uint32_t at, int64_t v, int w) { memcpy(EXP + at, &v, (size_t)w); }

static void writes(void)
{
    Out o = both("stores into a writable lend", HEAD
        "    li r1, -2\n    li r20, 16\n    stx.64 r50, r1, r20\n    li r20, 24\n    stx.32 r50, r1, r20\n"
        "    li r20, 28\n    stx.16 r50, r1, r20\n    li r20, 63\n    stx.8 r50, r1, r20\n    st.64 r50, r1, 0\n"
        "    st.32 r50, r1, 8\n    st.16 r50, r1, 12\n    st.8 r50, r1, 14\n    halt\n", 3);
    native("stores into a writable lend", 10);
    expect_from();
    w64(PA + 16, -2, 8); w64(PA + 24, -2, 4); w64(PA + 28, -2, 2); w64(PA + 63, -2, 1);
    w64(PA, -2, 8); w64(PA + 8, -2, 4); w64(PA + 12, -2, 2); w64(PA + 14, -2, 1);
    check("st and stx at every width reach the host's bytes, and nothing else changes",
          o.trap == TRAP_NONE && !memcmp(EXP, AFTER[0], sizeof EXP));
    o = both("copy into a writable lend", HEAD
        "    li r34, 64\n    alloc.arena r30, r34\n    ldc r1, 1234567\n    st.64 r30, r1, 0\n    li r31, 0\n"
        "    mov r32, r50\n    li r33, 0\n    li r34, 8\n    copy r32, r30, r34\n    halt\n", 3);
    native("copy into a writable lend", 3);
    expect_from(); w64(PA, 1234567, 8);
    check("copy's destination in a writable lend", o.trap == TRAP_NONE && !memcmp(EXP, AFTER[0], sizeof EXP));
    o = both("copy out of a writable lend", HEAD
        "    mov r30, r50\n    li r31, 0\n    li r34, 64\n    alloc.arena r32, r34\n    li r33, 0\n"
        "    copy r32, r30, r34\n    ld.64 r1, r32, 0\n    ld.64 r2, r32, 56\n    halt\n", 3);
    native("copy out of a writable lend", 3);
    expect_from();
    check("copy's source in a writable lend: the VM's copy holds its bytes, the lent bytes unchanged",
          o.trap == TRAP_NONE && o.r[1] == sx(PA, 8) && o.r[2] == sx(PA + 56, 8) && !memcmp(EXP, AFTER[0], sizeof EXP));
    int64_t cnt, sum;
    scan_ref(1 << 30, &cnt, &sum);
    o = both("a verb writing a writable lend", HEAD "    vop r56\n    halt\n", 3);
    expect_from(); w64(PDRO, cnt, 8); w64(PDRO + 8, sum, 8);
    check("a lent descriptor's SCAN writes its result into the lent bytes = C",
          o.trap == TRAP_NONE && !memcmp(EXP, AFTER[0], sizeof EXP));
    o = both("a hoisted store loop", HEAD
        "    li r2, 0\n    ldc r3, 512\nlp:\n    ldx.64 r4, r48, r2\n    addi r4, r4, 1\n    stx.64 r48, r4, r2\n"
        "    addi r2, r2, 8\n    addi r3, r3, -1\n    jnz r3, lp\n    halt\n", 3);
    native("a hoisted store loop", 3072);
    expect_from();
    for (int r = 0; r < ROWS; r++) w64(PV[0] + 8u * (uint32_t)r, VAL[0][r] + 1, 8);
    check("a loop adding 1 to each value of a lent chunk = C", o.trap == TRAP_NONE && !memcmp(EXP, AFTER[0], sizeof EXP));
    static const struct { const char *name, *body; int trap; } T[] = {
        { "free in a writable lend", "    free r50\n    halt\n", TRAP_READONLY },
        { "a store one byte past a writable lend", "    li r1, 1\n    st.8 r58, r1, 0\n    halt\n", TRAP_SPAN },
        { "a store with a stale generation", "    li r1, 1\n    st.64 r46, r1, 0\n    halt\n", TRAP_GEN },
    };
    for (int k = 0; k < 3; k++) {
        char src[512]; snprintf(src, sizeof src, HEAD "%s", T[k].body);
        o = both(T[k].name, src, 3);
        char what[160]; snprintf(what, sizeof what, "%s: traps %s, the bytes unchanged", T[k].name, trine_trap_name(T[k].trap));
        expect_from();
        check(what, o.trap == T[k].trap && !memcmp(EXP, AFTER[0], sizeof EXP));
    }
}

/* one VM, the same bytes lent writable, then read-only: every write form passes, then traps; and bad
 * lends. Each form writes the 8 bytes at PDRO (the second form at PDRO + 8). */
static const struct { const char *name, *body; } FORMS[] = {
    { "st", "    li r1, 77\n    st.64 r57, r1, 0\n" },
    { "stx", "    li r1, 77\n    li r2, 8\n    stx.8 r57, r1, r2\n" },
    { "copy", "    li r34, 64\n    alloc.arena r30, r34\n    li r1, 77\n    st.64 r30, r1, 0\n    li r31, 0\n"
              "    mov r32, r57\n    li r33, 0\n    li r34, 8\n    copy r32, r30, r34\n" },
    { "a verb", "    vop r56\n" },
};
static void relend(void)
{
    for (int f = 0; f < 4; f++) for (int jit = 0; jit < 2; jit++) {
        char src[512]; snprintf(src, sizeof src, HEAD "%s    halt\n", FORMS[f].body);
        size_t n; uint8_t *bytes = img_bytes(src, &n);
        TrineImage *img; TrineVM *vm; char err[160];
        if (trine_image_load(&img, bytes, n, err, sizeof err)) exit(2);
        TrineJit *j = jit ? trine_jit_build(img) : NULL;
        if (trine_vm_new(&vm, img, NULL, j, NULL)) exit(2);
        trine_vm_set_reg(vm, 56, R(PDRD, 64)); trine_vm_set_reg(vm, 57, R(PDRO, 16));
        trine_vm_set_reg(vm, 49, R(PDRO, 16)); trine_vm_set_reg(vm, 51, R(PTS, NCH * 8));
        memcpy(LB, PRISTINE, sizeof LB);
        trine_vm_lend_rw(vm, LB, NB);
        trine_vm_call(vm, trine_image_entry(img), 0);
        int first = trine_vm_trap(vm) == TRAP_NONE && memcmp(LB + PDRO, PRISTINE + PDRO, 16) != 0;
        memcpy(LB, PRISTINE, sizeof LB);
        trine_vm_lend(vm, LB, NB);
        trine_vm_call(vm, trine_image_entry(img), 0);
        char what[200];
        snprintf(what, sizeof what, "%s, %s: writes a writable lend, then traps readonly once the bytes are lent "
                 "read-only, leaving them unchanged", FORMS[f].name, jit ? "compiled" : "interpreted");
        check(what, first && trine_vm_trap(vm) == TRAP_READONLY && !memcmp(LB, PRISTINE, sizeof LB));
        trine_vm_free(vm); trine_jit_free(j); trine_image_free(img); free(bytes);
    }
    const char *src = HEAD "    halt\n";
    size_t n; uint8_t *bytes = img_bytes(src, &n);
    TrineImage *img; TrineVM *vm; char err[160];
    if (trine_image_load(&img, bytes, n, err, sizeof err) || trine_vm_new(&vm, img, NULL, NULL, NULL)) exit(2);
    check("writable lends under 8 bytes, over TRINE_LEND_MAX, or with no VM are refused",
          trine_vm_lend_rw(vm, LB, 7) == -1 && trine_vm_lend_rw(vm, LB, (size_t)TRINE_LEND_MAX + 1) == -1 &&
          trine_vm_lend_rw(NULL, LB, NB) == -1 && trine_vm_lend_rw(vm, NULL, 0) == 0);
    trine_vm_free(vm); trine_image_free(img); free(bytes);
}

/* reads, then a call to a hoisted store loop, through the same read-only lent reference. */
static void phase61(void)
{
    Out o = both("a read loop, then a call to a store loop, through a read-only lend", HEAD
        "    li r2, 0\n    ldc r3, 512\n    li r5, 0\nlp:\n    ldx.64 r4, r48, r2\n    add r5, r5, r4\n"
        "    addi r2, r2, 8\n    addi r3, r3, -1\n    jnz r3, lp\n    call wr\n    halt\n"
        "wr:\n    li r2, 0\n    li r3, 4\nwl:\n    ldx.64 r4, r48, r2\n    stx.64 r48, r4, r2\n    addi r2, r2, 8\n"
        "    addi r3, r3, -1\n    jnz r3, wl\n    ret\n", 1);
    native("a read loop over a read-only lend", 2560);
    int64_t sum = 0;
    for (int r = 0; r < ROWS; r++) sum += VAL[0][r];
    check("the read loop's sum = C, then the hoisted store traps readonly", o.trap == TRAP_READONLY && o.r[5] == sum);
}

int main(void)
{
    printf("lent memory\n");
    layout();
    memcpy(PRISTINE, LB, sizeof LB);
    reads();
    refusals();
    lends();
    many();
    writes();
    relend();
    phase61();
    char c5[120];
    snprintf(c5, sizeof c5, "C5: bytes lent read-only are unchanged after each of %d runs (%d changed)", c5_runs,
             c5_changed);
    check(c5, c5_runs > 0 && c5_changed == 0);
    printf("lend: %d checks, %d failures\n", checks, fails);
    return fails ? 1 : 0;
}
