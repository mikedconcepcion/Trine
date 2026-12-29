/* Differential mutation fuzzer: the loader, the interpreter and the JIT. */
#include "../src/trine_int.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint64_t rng;
static uint32_t rnd(void)
{
    rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17;
    return (uint32_t)rng;
}

static char *slurp(const char *path, size_t *n)
{
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long len = ftell(f);
    fseek(f, 0, SEEK_SET);
    char *b = malloc((size_t)len + 1);
    *n = fread(b, 1, (size_t)len, f);
    b[*n] = 0;
    fclose(f);
    return b;
}

/* *vm is NULL when the VM cannot be created. */
static int run_new(TrineVM **vm, const TrineImage *img, uint64_t steps, const TrineJit *jit)
{
    int t = trine_vm_new(vm, img, NULL, jit, NULL);
    return t ? t : trine_vm_call(*vm, trine_image_entry(img), steps);
}

static int cmp_name(const void *a, const void *b)
{
    return strcmp(*(char *const *)a, *(char *const *)b);
}

int main(int argc, char **argv)
{
    if (argc < 4) {
        fprintf(stderr, "usage: fuzz <iterations> <seed> <corpus.tasm ...>\n");
        return 1;
    }
    long iters = atol(argv[1]);
    rng = (uint64_t)atoll(argv[2]) * 2654435761u + 1;
    int nc = 0;
    static uint8_t *imgs[1024];
    static size_t lens[1024];
    static const char *names[1024];
    /* The corpus is taken in strcmp order, not the shell's: glob order follows
     * the locale, and a seed must name the same mutants on every platform. */
    qsort(argv + 3, (size_t)(argc - 3), sizeof argv[0], cmp_name);
    for (int i = 3; i < argc && nc < 1024; i++) {
        size_t n;
        char *s = slurp(argv[i], &n);
        if (!s) continue;
        uint8_t *b; size_t nb; char err[256];
        if (!trine_assemble(s, n, &b, &nb, err, sizeof err)) { imgs[nc] = b; lens[nc] = nb; names[nc] = argv[i]; nc++; }
        free(s);
    }
    if (nc == 0) { fprintf(stderr, "fuzz: no corpus image assembled\n"); return 1; }
    /* Two digests, so a run can be compared across platforms stage by stage:
     * the corpus as assembled (and its order), then every mutant's verdict.
     * The same seed must give the same digests everywhere; where they part,
     * the stage says why. FNV-1a 64. */
    uint64_t dcorp = 0xcbf29ce484222325ull, dverd = 0xcbf29ce484222325ull;
#define FNV(d, byte) ((d) = ((d) ^ (uint8_t)(byte)) * 0x100000001b3ull)
    for (int i = 0; i < nc; i++)
        for (size_t q = 0; q < lens[i]; q++) FNV(dcorp, imgs[i][q]);

    int have_jit = trine_jit_supported();
    long accepted = 0, rejected = 0, compared = 0, mismatches = 0, traps[32] = {0};
    TrineVM *a = NULL, *j = NULL;
    for (long it = 0; it < iters; it++) {
        int k = (int)(rnd() % (uint32_t)nc);
        size_t len = lens[k];
        uint8_t *m = malloc(len);
        memcpy(m, imgs[k], len);
        int flips = 1 + (int)(rnd() % 6);
        for (int f = 0; f < flips; f++) {
            size_t pos = (rnd() % 8 == 0) ? rnd() % len
                       : TRINE_HDR_BYTES + rnd() % (len > TRINE_HDR_BYTES ? len - TRINE_HDR_BYTES : 1);
            if (pos >= len) pos = len - 1;
            m[pos] = (rnd() % 2) ? (uint8_t)rnd() : (uint8_t)(m[pos] ^ (1u << (rnd() % 8)));
        }
        TrineImage *img = NULL; char err[256];
        if (trine_image_load(&img, m, len, err, sizeof err)) {
            rejected++; FNV(dverd, 'R'); free(m); continue;
        }
        if (trine_image_mem(img) > (1u << 20)) { FNV(dverd, 'S'); trine_image_free(img); free(m); continue; }   /* keep it fast */
        accepted++;
        int ta = run_new(&a, img, 200000, NULL);
        if (!a) { FNV(dverd, 'M'); trine_image_free(img); free(m); continue; }
        if (ta >= 0 && ta < 32) traps[ta]++;
        FNV(dverd, 'A'); FNV(dverd, ta);
        for (int q = 0; q < 8; q++) FNV(dverd, trine_vm_steps(a) >> (8 * q));
        if (have_jit) {      /* budgeted runs compare too; the JIT honours budgets */
            TrineJit *jit = trine_jit_build(img);
            int tj = run_new(&j, img, 200000, jit);  /* the same budget, the JIT on */
            if (!j) { trine_jit_free(jit); trine_vm_free(a); a = NULL; trine_image_free(img); free(m); continue; }
            compared++;
            if (ta != tj || trine_vm_pc(a) != trine_vm_pc(j) || trine_vm_steps(a) != trine_vm_steps(j) || memcmp(a->R, j->R, sizeof a->R)) {
                mismatches++;
                if (mismatches <= 5)
                    printf("MISMATCH it=%ld corpus=%s: interp trap %d pc %u steps %llu | jit trap %d pc %u steps %llu\n",
                           it, names[k], ta, trine_vm_pc(a), (unsigned long long)trine_vm_steps(a), tj, trine_vm_pc(j),
                           (unsigned long long)trine_vm_steps(j));
            }
            trine_vm_free(j); j = NULL;
            trine_jit_free(jit);
        }
        trine_vm_free(a); a = NULL;
        trine_image_free(img);
        free(m);
    }
    printf("fuzz: %d corpus images; %ld mutants: %ld rejected by the loader, %ld run; %ld compared "
           "interpreted against JIT (%s); %ld mismatches\n", nc, iters, rejected, accepted, compared,
           have_jit ? "the same 200,000-step budget, JIT on" : "no code generator here", mismatches);
    printf("fuzz: corpus digest %016llx, verdict digest %016llx\n",
           (unsigned long long)dcorp, (unsigned long long)dverd);
    printf("fuzz: traps:");
    for (int t = 0; t < TRAP__COUNT; t++)
        if (traps[t]) printf(" %s=%ld", trine_trap_name(t), traps[t]);
    printf("\n");
    if (mismatches) return 3;
    if (have_jit && compared == 0) { printf("fuzz: VACUOUS -- nothing compared\n"); return 4; }
    return 0;
}
