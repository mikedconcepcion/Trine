/* a sequence fuzzer for the allocator. */
#include "../src/trine_int.h"                      /* the VM's memory, and the opcode a run stopped at */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint64_t rng;
static uint64_t next64(void)
{
    uint64_t z = (rng += 0x9E3779B97F4A7C15ull);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
    return z ^ (z >> 31);
}
static unsigned pick(unsigned n) { return (unsigned)(next64() % n); }

static const unsigned SIZES[] = { 1, 7, 8, 15, 16, 17, 31, 32, 33, 48, 64, 100, 1000, 65534 };
static const int64_t FORGE[] = {
    (int64_t)1 << 48, (int64_t)2 << 48, -((int64_t)1 << 48),        /* a generation bumped         */
    (int64_t)1 << 32, (int64_t)16 << 32, -((int64_t)1 << 32),       /* a length widened or shrunk  */
    8, -8, 16, -16, 7, 65536, -65536,                               /* an offset shifted           */
};
static const uint64_t POISON[] = {
    0x7FFFFFF8u, 0x80000000u, 0xFFFFFFF0u, 0xFFFFFFFFu, 65512, 65528, 65535, 65536, 65537, 8, 0, 1,
    0x10001BEEFull, 0xBEEF000101FFFFFFull,                           /* a forged header, a top ref  */
};

static char src[1 << 18];
static int kept;
static unsigned fake;                              /* registers that may name a forged header (a bitmask) */
#ifdef FUZZ_NO_FORGE       /* CONTROL ONLY when defined: no forged header */
#define FORGE_HDR 0
#else
#define FORGE_HDR 1
#endif

static size_t zero_check(size_t at, unsigned d, unsigned size)
{
#define EMITZ(...) at += (size_t)snprintf(src + at, sizeof src - at, __VA_ARGS__)
    if (size / 8)
        EMITZ("mov r10, r%u\nli r11, 0\nli r12, %u\nvmin.i64 r15, r10, r12\njnz r15, zbad\n"
              "vmax.i64 r15, r10, r12\njnz r15, zbad\n", d, size / 8);
    for (unsigned k = size / 8 * 8; k < size; k++)          /* ldx: an immediate offset stops at 4,095 */
        EMITZ("li r14, %u\nldx.8 r15, r%u, r14\njnz r15, zbad\n", k, d);
#undef EMITZ
    return at;
}

/* a header written into r<d>'s payload and named by r<x>, loads, an allocation into r<d>, loads. The parent is
 * given up by a reset (an arena object; the allocation starts again from the bottom and may cover it) or a
 * free (a pool object, of a size no other move uses, so the next allocation of that size reuses it), or kept,
 * and then the header must survive. Half the resets come after another one, so that the parent lies at the
 * bottom. */
static size_t header(size_t at, unsigned d, unsigned x)
{
#define EMITH(...) at += (size_t)snprintf(src + at, sizeof src - at, __VA_ARGS__)
    static const unsigned PS[] = { 80, 128 }, AS[] = { 48, 100, 200, 1000 };
    unsigned pool = pick(2), size = PS[pick(2)], k = 40 + 8 * pick(2), len = 8 * (1 + pick(3));
    unsigned give = pick(4) != 0, before = 1 + pick(6), after = 1 + pick(6);
    if (!pool && give && pick(2)) EMITH("reset\n");
    EMITH("li r20, 0\nli r1, %u\nalloc.%s r%u, r1\n", size, pool ? "pool" : "arena", d);
    EMITH("ldc r9, %lld\nst.64 r%u, r9, %u\n", (long long)TH_MAKE(1, TRINE_POOL_EPOCH, len, TRINE_DISC_POOL), d, k);
    EMITH("ldc r9, 4294967295\nand r%u, r%u, r9\nldc r9, %lld\nadd r%u, r%u, r9\nmov r21, r%u\n", x, d,
          (long long)TR_MAKE(k + 8, len, 1), x, x, x);
    if (give) { if (pool) EMITH("free r%u\n", d); else EMITH("reset\n"); }
    for (unsigned i = 0; i < before; i++) EMITH("ld.64 r8, r%u, %u\n", x, 8 * pick(len / 8));
    if (pool && pick(4))  EMITH("li r1, %u\nalloc.pool r%u, r1\n", size, d);
    else                  EMITH("li r1, %u\nalloc.%s r%u, r1\n", AS[pick(4)], pick(4) ? "arena" : "pool", d);
    EMITH("li r20, 1\n");
    for (unsigned i = 0; i < after; i++) EMITH("ld.64 r8, r%u, %u\n", x, 8 * pick(len / 8));
    if (pick(4) == 0) EMITH("st.64 r%u, r1, 0\n", x);      /* a store must not reach what the allocation took */
#undef EMITH
    fake = (fake & ~(1u << d)) | 1u << x;
    return at;
}

/* One program: `.mem 65536`, then `ops` moves on reference registers r2-r7, then halt. A copy takes
 * its two references into r10 and r12, whose offsets r11 and r13 are set beside them; a span reduction
 * its one into r10, the offset into r11, the count into r12, the result into r15; built with floats, a dot product
 * its two into r10 and r12, the offsets into r11 and r13, the count into r15, the results r15 and r16;
 * vsel its destination into r10 (or 0: the count only), its source into r12, the offsets into r11 and
 * r13, the count and the bounds into r14-r16; vmap and vzip the same registers, the count, the operation
 * (now and then 8: verb) and vmap's operand in r14-r16, the two references at times one object (in place, or an
 * overlap: verb-alias). Built with floats, vgroup: its table in r30-r33 (the reference, the offset, the
 * slots, the groups), its keys and values in r34-r37 (the values at times the table itself: verb-alias), the count,
 * the op (now and then 4: verb), the least key and the first row in r38-r41; three times in four some keys and
 * values are stored first (whole numbers, a fraction, a -0, a NaN; values now and then any bits), so the rows are
 * taken, stopped at, or past the table; half the moves are plain (offsets 0, 2 or 3 slots, whole keys), so runs
 * of rows and changes of slot are counted and summed. ahead, before half the plain reads: whatever
 * the reference holds, an offset in r9 (inside, at the end, past it, below zero, at the lent bytes' base, the
 * largest) and a count in r10 (0, a line, 4,096, more, below zero): it must change nothing and never trap. */
#ifdef TRINE_FLOAT
#define NMOVE 136u
#else
#define NMOVE 124u
#endif
static void make(int ops)
{
    size_t at = (size_t)snprintf(src, sizeof src, ".mem 65536\n");
    kept = 0; fake = 0;
#define EMIT(...) at += (size_t)snprintf(src + at, sizeof src - at, __VA_ARGS__)
    for (unsigned r = 2; r <= 7; r++)              /* every reference register starts live */
        EMIT("li r1, %u\nalloc.%s r%u, r1\n", 16u * (1 + pick(4)), pick(5) ? "pool" : "arena", r);
    int due = -1;
    int forge = pick(4) == 0 && FORGE_HDR ? (int)pick(6) : -1;         /* the move that is a forged header */
    for (int i = 0; i < ops; i++) {
        if (i == due) { EMIT("li r18, 1\nld.8 r8, r17, 0\n"); break; }
        unsigned d = 2 + pick(6), x = 2 + pick(6), w = pick(NMOVE);
        if (i == forge) { at = header(at, d, d == x ? 2 + (x - 1) % 6 : x); continue; }
        if (w < 25) {
            unsigned size = SIZES[pick(14)];
            EMIT("li r1, %u\nalloc.pool r%u, r1\n", size, d);
            if (pick(2)) { at = zero_check(at, d, size); EMIT("addi r19, r19, 1\n"); }
        }
        else if (w < 30) {
            if (pick(2) && !kept && !(fake >> x & 1u)) {
                EMIT("mov r17, r%u\n", x); kept = 1; due = i + 1 + (int)pick(6);
            }
            EMIT("free r%u\n", x);
        }
        else if (w < 38) {                         /* the attacker's move: keep a reference past the free */
            unsigned y = d == x ? 2 + (x - 1) % 6 : d;
            fake |= (fake >> x & 1u) << y;
            EMIT("ldc r9, %lld\nadd r%u, r%u, r9\nfree r%u\n", (long long)((int64_t)1 << 48), y, x, x);
        }
        else if (w < 53) {
            fake |= (fake >> x & 1u) << d;
            EMIT("ldc r9, %lld\nadd r%u, r%u, r9\n", (long long)FORGE[pick(13)], d, x);
        }
        else if (w < 78) {
            uint64_t v = pick(4) ? POISON[pick(14)] : next64();
            static const unsigned OFF[] = { 0, 0, 0, 4, 8, 7, 16 };   /* mostly where a link lives */
            static const char *const WIDTH[] = { "32", "64", "32", "64", "8", "16" };       /* 8 and 16 */
            EMIT("ldc r9, %lld\nst.%s r%u, r9, %u\n", (long long)v, WIDTH[pick(6)], x, OFF[pick(7)]);
        }
        else if (w < 80) { EMIT("ldc r%u, %lld\n", d, (long long)next64()); }   /* rare: a whole forgery */
        else if (w < 83) { EMIT("reset\n"); }
        else if (w < 92) { EMIT("li r1, %u\nalloc.arena r%u, r1\n", SIZES[pick(13)], d); }
        else if (w < 100) {
            if (pick(2)) {                         /* ahead of whatever a reference holds, then the read */
                static const long long AOFF[] = { 0, 0, 8, 63, 64, 65535, 65536, -1, 2147483648ll, 2147483656ll,
                                                  4294967295ll, -0x7FFFFFFFFFFFFFFFll - 1 };
                static const long long AN[] = { 0, 1, 64, 65, 4096, 4097, -1, 0x7FFFFFFFFFFFFFFFll };
                EMIT("ldc r9, %lld\nldc r10, %lld\nahead r%u, r9, r10\n", AOFF[pick(12)], AN[pick(8)], x);
            }
            EMIT("ld.64 r8, r%u, 0\n", x);
        }
        else if (w < 106) {                        /* copy between whatever two references hold now */
            static const unsigned COFF[] = { 0, 0, 1, 7, 8, 15, 16, 31, 65534, 65535 };
            static const unsigned CN[] = { 0, 1, 7, 8, 9, 15, 16, 17, 64, 65, 1000, 65534, 65535 };
            EMIT("mov r10, r%u\nli r11, %u\nmov r12, r%u\nli r13, %u\nli r14, %u\ncopy r10, r12, r14\n",
                 d, COFF[pick(10)], x, COFF[pick(10)], CN[pick(13)]);
        }
        else if (w < 112) {                        /* a span reduction over whatever a reference holds now */
            static const unsigned SOFF[] = { 0, 0, 1, 7, 8, 15, 16, 65534, 65535 };
            static const unsigned SN[] = { 0, 1, 2, 7, 15, 16, 17, 33, 1000, 8191, 8192, 16383, 16384 };
            static const char *const SOP[] = { "vsum.i64", "vmin.i64", "vmax.i64", "vmin.f64", "vmax.f64",
                                               "vmin.i32", "vmax.i32" };
            EMIT("mov r10, r%u\nli r11, %u\nli r12, %u\n%s r15, r10, r12\n", x, SOFF[pick(9)], SN[pick(13)], SOP[pick(7)]);
        }
        else if (w < 118) {                        /* vsel from whatever one reference holds into another */
            static const unsigned DOFF[] = { 0, 0, 1, 4, 8, 15, 16, 65532, 65535 };
            static const unsigned SOFF[] = { 0, 0, 1, 7, 8, 15, 16, 65534, 65535 };
            static const unsigned SN[] = { 0, 1, 2, 3, 4, 7, 15, 16, 17, 33, 1000, 8191, 8192, 16383, 16384 };
            static const long long BND[][2] = { { -0x7FFFFFFFFFFFFFFFll - 1, 0x7FFFFFFFFFFFFFFFll }, { 0, 0 },
                                                { 1, 0x7FFFFFFFFFFFFFFFll }, { -0x7FFFFFFFFFFFFFFFll - 1, -1 },
                                                { 5, 4 }, { -1000, 1000 },
                                                /* at and past the ends of 32 bits */
                                                { -2147483648ll, 2147483647ll }, { 2147483648ll, 4294967296ll },
                                                { 4294967286ll, 4294967316ll } };
            static const char *const VOP[] = { "vsel.i64", "vsel.f64", "vsel.i32" };
            unsigned k = pick(9);
            if (pick(4)) EMIT("mov r10, r%u\n", d); else EMIT("li r10, 0\n");
            EMIT("li r11, %u\nmov r12, r%u\nli r13, %u\nli r14, %u\nldc r15, %lld\nldc r16, %lld\n%s r10, r12, r14\n",
                 DOFF[pick(9)], x, SOFF[pick(9)], SN[pick(15)], BND[k][0], BND[k][1], VOP[pick(3)]);
        }
        else if (w < 124) {                        /* vmap, vzip from one reference into another (or itself) */
            static const unsigned MOFF[] = { 0, 0, 1, 8, 15, 16, 24, 65528, 65535 };
            static const unsigned MN[] = { 0, 1, 2, 3, 7, 8, 9, 15, 16, 17, 33, 1000, 8191, 8192 };
            unsigned o1 = MOFF[pick(9)];
#ifdef TRINE_FLOAT                                  /* vi2f.i32 takes the same registers (r15, r16 unread) */
            const char *mop = pick(3) ? (pick(2) ? "vmap.i64" : "vzip.i64") : "vi2f.i32";
#else
            const char *mop = pick(2) ? "vmap.i64" : "vzip.i64";
#endif
            EMIT("mov r10, r%u\nli r11, %u\nmov r12, r%u\nli r13, %u\nli r14, %u\nli r15, %u\nldc r16, %lld\n%s r10, r12, r14\n",
                 d, o1, pick(3) ? x : d, pick(2) ? o1 : MOFF[pick(9)], MN[pick(14)], pick(12) ? pick(8) : 8,
                 (long long)next64(), mop);
        }
#ifdef TRINE_FLOAT
        else if (w >= 130) {                       /* vgroup into one reference from two others */
            static const unsigned GS[] = { 0, 1, 1, 2, 2, 3, 4, 3277 }, GN[] = { 0, 1, 2, 2, 3, 3, 4, 7, 8, 8192 };
            static const unsigned GOFF[] = { 0, 0, 0, 8, 1, 16 };
            static const long long GK[] = { 0, 0x3FF0000000000000ll, 0x4000000000000000ll, 0x4008000000000000ll,
                                            -0x4010000000000000ll, 0x3FE0000000000000ll, -0x7FFFFFFFFFFFFFFFll - 1,
                                            0x7FF8000000000001ll };   /* 0, 1, 2, 3, -1, 0.5, -0, a NaN */
            static const long long GF[] = { 0, 7, 4294967295ll, -1 };
            unsigned y = pick(4) ? 2 + pick(6) : d, plain = pick(2), m = plain ? 1 + pick(3) : pick(4);
            for (unsigned k = 0; k < m; k++)
                EMIT("ldc r9, %lld\nst.64 r%u, r9, %u\nldc r9, %lld\nst.64 r%u, r9, %u\n", GK[pick(plain ? 5 : 8)], x,
                     8 * k, pick(3) ? GK[pick(8)] : (long long)next64(), y, 8 * k);
            if (plain) {                           /* half the time rows that are taken: 2 or 3 slots from -1 or 0 */
                EMIT("mov r30, r%u\nli r31, 0\nli r32, %u\nli r33, 0\n"
                     "mov r34, r%u\nli r35, 0\nmov r36, r%u\nli r37, 0\n"
                     "li r38, %u\nli r39, %u\nli r40, %d\nli r41, %u\nvgroup.f64 r30, r34, r38\n",
                     d, 2 + pick(2), x, y, m, pick(4), -(int)pick(2), pick(100));
                continue;
            }
            EMIT("mov r30, r%u\nli r31, %u\nli r32, %u\nli r33, %u\n"
                 "mov r34, r%u\nli r35, %u\nmov r36, r%u\nli r37, %u\n",
                 d, GOFF[pick(6)], GS[pick(8)], pick(4) ? 0 : pick(6), x, GOFF[pick(6)], y, GOFF[pick(6)]);
            EMIT("li r38, %u\nli r39, %u\nli r40, %d\nldc r41, %lld\nvgroup.f64 r30, r34, r38\n",
                 GN[pick(10)], pick(12) ? pick(4) : 4, (int)pick(4) - 2, GF[pick(4)]);
        }
        else {                                     /* a dot product over whatever two references hold now */
            static const unsigned VOFF[] = { 0, 0, 4, 8, 16, 60, 64, 65532, 65535 };
            static const unsigned VN[] = { 0, 1, 2, 7, 15, 16, 17, 33, 1000, 16383, 16384 };
            static const char *const VOP[] = { "vdot.f32", "vdot.f32x16", "vdot2.f32", "vdot2.f32x16" };
            if (!pick(3)) {                        /* the rows of one reference against another's y into
                                                    * a third (or one of the two: verb-alias, or apart) */
                static const unsigned ND[] = { 0, 1, 2, 7, 15, 16, 17, 33, 100, 16383, 16384 };
                static const unsigned NN[] = { 0, 1, 1, 2, 3, 5, 42, 4095, 16384 };
                EMIT("mov r30, r%u\nli r31, %u\nmov r32, r%u\nli r33, %u\nmov r34, r%u\nli r35, %u\nli r36, %u\n"
                     "li r37, %u\nvdot2n.f32x16 r30, r32, r34\n", d, VOFF[pick(9)], x, VOFF[pick(9)],
                     pick(3) ? 2 + pick(6) : x, VOFF[pick(9)], ND[pick(11)], NN[pick(9)]);
                continue;
            }
            EMIT("mov r10, r%u\nli r11, %u\nmov r12, r%u\nli r13, %u\nli r15, %u\n%s r15, r10, r12\n",
                 d, VOFF[pick(9)], x, VOFF[pick(9)], VN[pick(11)], VOP[pick(4)]);
        }
#endif
    }
    if (kept && due >= ops) EMIT("li r18, 1\nld.8 r8, r17, 0\n");
    EMIT("halt\nzbad: trap 7701\n");
#undef EMIT
}

typedef struct { int trap; uint32_t pc, n_mem; uint64_t steps; int64_t arg, R[TRINE_NREG]; uint8_t *mem; } Out;

static int run(const TrineImage *img, TrineJit *jit, Out *o)
{
    TrineVM *vm = NULL;
    if (trine_vm_new(&vm, img, NULL, jit, NULL)) return -1;
    o->trap = trine_vm_call(vm, trine_image_entry(img), 0);
    o->pc = trine_vm_pc(vm); o->steps = trine_vm_steps(vm); o->arg = trine_vm_trap_arg(vm);
    for (unsigned r = 0; r < TRINE_NREG; r++) o->R[r] = trine_vm_reg(vm, r);
    o->n_mem = vm->mem.n_mem;                      /* every byte of memory, as fuzz_ra */
    o->mem = malloc(o->n_mem ? o->n_mem : 1);
    if (o->mem) memcpy(o->mem, vm->mem.mem, o->n_mem);
    trine_vm_free(vm);
    return o->mem ? 0 : -1;
}

static int same(const Out *a, const Out *b)
{
    return a->trap == b->trap && a->pc == b->pc && a->steps == b->steps && !memcmp(a->R, b->R, sizeof a->R) &&
           a->n_mem == b->n_mem && !memcmp(a->mem, b->mem, a->n_mem);
}

int main(int argc, char **argv)
{
    long n = argc > 1 ? atol(argv[1]) : 20000;
    rng = argc > 2 ? strtoull(argv[2], NULL, 0) : 1;
    long ran = 0, deep = 0, mismatch = 0, traps[64] = { 0 }, c1 = 0, c1_run = 0, c2 = 0, c2_reached = 0;
    long named = 0, hit = 0;
    int jit_ok = trine_jit_supported();
    for (long i = 0; i < n; i++) {
        make(20 + (int)pick(60));
        uint8_t *bytes; size_t nb; char err[256];
        TrineImage *img = NULL;
        if (trine_assemble(src, strlen(src), &bytes, &nb, err, sizeof err)) {
            printf("FAIL: the generator wrote an unassemblable program: %s\n%s", err, src);
            return 1;
        }
        if (trine_image_load(&img, bytes, nb, err, sizeof err)) { free(bytes); continue; }
        Out a, b;
        if (run(img, NULL, &a)) { trine_image_free(img); free(bytes); continue; }
        ran++;
        if (a.steps > 30) deep++;                  /* it lived long enough to free and reuse */
        if (a.trap >= 0 && a.trap < 64) traps[a.trap]++;
        /* the contracts, on the interpreter's run (the JIT's must equal it, below) */
        c1_run += a.R[19];
        if (a.trap == TRAP_USER && a.arg == 7701) {
            if (++c1 <= 3) printf("CONTRACT C1 (a new payload reads zero) broken, interpreted:\n%s", src);
        }
        if (kept && a.R[18] == 1) {
            c2_reached++;
            if (a.trap != TRAP_GEN && ++c2 <= 3)
                printf("CONTRACT C2 (a freed reference traps gen) broken, interpreted (trap %s):\n%s",
                       trine_trap_name(a.trap), src);
        }
        if (a.R[20] == 1) {                        /* the allocation after a forged header's loads was reached */
            uint32_t w = img->code[a.pc];
            named++;
            if (a.trap == TRAP_GEN && T_OP(w) == OP_LD64 && a.R[T_B(w)] == a.R[21]) hit++;
        }
        if (jit_ok) {
            TrineJit *j = trine_jit_build(img);
            if (j && run(img, j, &b) == 0) {
                if (!same(&a, &b)) {
                    mismatch++;
                    if (mismatch <= 3) printf("MISMATCH interpreted/JIT (trap %d/%d, pc %u/%u, steps %llu/%llu):\n%s",
                                              a.trap, b.trap, a.pc, b.pc, (unsigned long long)a.steps,
                                              (unsigned long long)b.steps, src);
                }
                free(b.mem);
            }
            trine_jit_free(j);
        }
        free(a.mem);
        trine_image_free(img);
        free(bytes);
    }
    printf("fuzz_pool: %ld programs ran, %ld deep (more than 30 steps); traps:", ran, deep);
    for (int t = 0; t < 64; t++) if (traps[t]) printf(" %s %ld", trine_trap_name(t), traps[t]);
    printf("; %ld interpreted/JIT mismatches%s; contracts: C1 checks passed %ld, broken in %ld; C2 reached in %ld, broken in %ld\n",
           mismatch, jit_ok ? "" : " (no code generator here)", c1_run, c1, c2_reached, c2);
    printf("fuzz_pool: %ld programs allocated after loads through a forged header; in %ld the allocation took it (the "
           "next load trapped gen, interpreted)\n", named, hit);
    if (ran < n / 2 || deep < n / 20) { printf("FAIL: vacuous run\n"); return 1; }
    if (c2_reached < n / 100) { printf("FAIL: C2 reached too rarely\n"); return 1; }
    if (FORGE_HDR && hit < n / 50) { printf("FAIL: too few allocations took a forged header\n"); return 1; }
    return mismatch || c1 || c2 ? 1 : 0;
}
