/* a paged region's layout. */
#include "../src/trine_int.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define FUNCS 110
#define TURNS 3
/* each function adds its number TURNS times: TURNS * (1 + 2 + ... + FUNCS) = 3 * 110 * 111 / 2 */
#define SUM 18315

static int checks = 0, fails = 0;
static void check(const char *what, int ok)
{
    checks++;
    if (!ok) { fails++; printf("  FAIL  %s\n", what); }
}

/* the program's text: `funcs` functions, then `pad` instructions nothing reaches */
static char *program(int funcs, int pad)
{
    size_t cap = 4096 + (size_t)funcs * 400 + (size_t)pad * 24, n = 0;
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
    for (int k = 0; k < pad; k++) n += (size_t)snprintf(s + n, cap - n, "        mov  r16, r16\n");
    return s;
}

typedef struct { TrineImage *img; TrineJit *jit; uint8_t *bytes; } Built;

static Built build(int funcs, int pad)
{
    Built b = { NULL, NULL, NULL };
    char *src = program(funcs, pad), err[256] = "";
    size_t nb = 0;
    if (trine_assemble(src, strlen(src), &b.bytes, &nb, err, sizeof err)) { printf("assemble: %s\n", err); exit(2); }
    if (trine_image_load(&b.img, b.bytes, nb, err, sizeof err)) { printf("load: %s\n", err); exit(2); }
    b.jit = trine_jit_build(b.img);
    free(src);
    return b;
}
static void drop(Built *b) { trine_jit_free(b->jit); trine_image_free(b->img); free(b->bytes); }

static int64_t run(const Built *b, int compiled, int *trap)
{
    TrineVM *vm;
    if (trine_vm_new(&vm, b->img, NULL, compiled ? b->jit : NULL, NULL)) { *trap = -1; return 0; }
    *trap = trine_vm_call(vm, trine_image_entry(b->img), 10000000ull);
    int64_t r = trine_vm_reg(vm, 0);
    trine_vm_free(vm);
    return r;
}

/* a paged region's six places: multiples of 4,096, the start first, each part at or after the one before */
static int paged(const size_t *p)
{
    for (int k = 0; k < 6; k++) if (p[k] & 4095) return 0;
    for (int k = 1; k < 6; k++) if (p[k] < p[k - 1]) return 0;
    return p[1] > p[0];
}
static int none(const size_t *p)
{
    for (int k = 0; k < 6; k++) if (p[k]) return 0;
    return 1;
}
/* the longest run of int3 in the compiled code */
static size_t longest_fill(const Built *b)
{
    size_t used = 0, run = 0, most = 0;
    trine_jit_stats(b->jit, NULL, &used);
    const uint8_t *c = trine_jit_dbg_code(b->jit);
    for (size_t i = 0; i < used; i++) {
        run = c[i] == 0xCC ? run + 1 : 0;
        if (run > most) most = run;
    }
    return most;
}

int main(void)
{
    if (!trine_jit_supported()) {
        printf("test_place: no code generator for this machine: nothing compared; 0 checks, 0 failed\n");
        return 0;
    }
    static const int PADS[] = { 0, 1, 7, 100, 293, 1000 };
    enum { NP = 6 };
    Built b[NP];
    char what[160];
    for (int k = 0; k < NP; k++) {
        b[k] = build(FUNCS, PADS[k]);
        int trap = -1;
        int64_t r = run(&b[k], 0, &trap);
        snprintf(what, sizeof what, "%d instructions added: interpreted, it halts with the sum", PADS[k]);
        check(what, trap == TRAP_NONE && r == SUM);
        snprintf(what, sizeof what, "%d instructions added: it is compiled, one region", PADS[k]);
        uint32_t regions = 0;
        trine_jit_stats(b[k].jit, &regions, NULL);
        check(what, b[k].jit && trine_jit_available(b[k].jit) && regions == 1);
        if (!b[k].jit || !trine_jit_available(b[k].jit)) continue;
        r = run(&b[k], 1, &trap);
        snprintf(what, sizeof what, "%d instructions added: compiled, it halts with the sum", PADS[k]);
        check(what, trap == TRAP_NONE && r == SUM);
        snprintf(what, sizeof what, "%d instructions added: the region and its parts start pages", PADS[k]);
        check(what, paged(trine_jit_dbg_place(b[k].jit, 0)));
        snprintf(what, sizeof what, "%d instructions added: its twin and the twin's parts start pages", PADS[k]);
        check(what, paged(trine_jit_dbg_place(b[k].jit, 1)));
    }
    /* every door of the shortest: the same address modulo 4,096 in all six */
    const uint32_t *e0 = trine_jit_entry_table(b[0].jit);
    uint32_t n0 = b[0].img->n_code, doors = 0;
    for (int k = 1; k < NP && e0; k++) {
        const uint32_t *ek = trine_jit_entry_table(b[k].jit);
        uint32_t moved = 0, gone = 0;
        doors = 0;
        for (uint32_t pc = 0; ek && pc < n0; pc++) {
            if (!e0[pc]) continue;
            doors++;
            if (!ek[pc]) gone++;
            else if (((ek[pc] - 1) ^ (e0[pc] - 1)) & 4095) moved++;
        }
        snprintf(what, sizeof what, "%d instructions added: no door of the shortest moved modulo 4,096 (%u moved, "
                 "%u gone, of %u)", PADS[k], (unsigned)moved, (unsigned)gone, (unsigned)doors);
        check(what, ek && moved == 0 && gone == 0);
    }
    check("the shortest has more than 300 doors (the calls' return points, the functions, the loops)", doors > 300);
    for (int k = 0; k < NP; k++) drop(&b[k]);

    /* the bound itself: 1,024 instructions paged, 1,023 not */
    Built s = build(90, 0);
    int base = (int)s.img->n_code;
    drop(&s);
    check("ninety functions make fewer than 1,023 instructions", base < 1023);
    if (base < 1023) {
        Built at = build(90, 1024 - base), under = build(90, 1023 - base);
        check("a region of 1,024 instructions", at.img->n_code == 1024 && under.img->n_code == 1023);
        check("a region of 1,024 instructions is paged, and its twin",
              paged(trine_jit_dbg_place(at.jit, 0)) && paged(trine_jit_dbg_place(at.jit, 1)));
        check("a region of 1,023 instructions is not paged, nor its twin",
              none(trine_jit_dbg_place(under.jit, 0)) && none(trine_jit_dbg_place(under.jit, 1)));
        check("its code holds no run of 16 int3s (no filling)", longest_fill(&under) < 16);
        int trap = -1;
        int64_t r = run(&under, 1, &trap);
        check("it runs compiled to its sum (3 * 90 * 91 / 2)", trap == TRAP_NONE && r == 12285);
        drop(&at); drop(&under);
    }
    printf("test_place: %d checks, %d failed\n", checks, fails);
    return fails ? 1 : 0;
}
