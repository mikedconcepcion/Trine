/* trine_assemble, which runs the assembler written in Trine, against the C reference (tests/asm_ref.c).
 *
 * They share the seed's image and JIT, and race for the one VM kept between calls. Exit 0 only if both hold;
 * the last line says what ran. */
#include "../src/trine.h"
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int trine_assemble_ref(const char *src, size_t srclen, uint8_t **out_bytes, size_t *out_len,
                       char *err, size_t errsz);

enum { THREADS = 8, ERRMAX = 4096 };
static int ROUNDS = 20;

typedef struct { char *src; size_t n; int rc; uint8_t *img; size_t len; char err[ERRMAX]; } Case;
static Case *C;
static int NC;

static char *slurp(const char *path, size_t *n)
{
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END); long z = ftell(f); fseek(f, 0, SEEK_SET);
    char *p = malloc((size_t)z + 1);
    *n = p ? fread(p, 1, (size_t)z, f) : 0;
    fclose(f);
    return p;
}

/* 1 if trine_assemble gives case k's reference answer. */
static int same(int k)
{
    uint8_t *img = NULL; size_t len = 0; char err[ERRMAX];
    int rc = trine_assemble(C[k].src, C[k].n, &img, &len, err, sizeof err);
    int ok = rc == C[k].rc && (rc ? !strcmp(err, C[k].err) : len == C[k].len && !memcmp(img, C[k].img, len));
    free(img);
    return ok;
}

static long bad[THREADS];
static void *worker(void *arg)
{
    long t = (long)(size_t)arg;
    for (int r = 0; r < ROUNDS; r++)
        for (int i = 0; i < NC; i++)
            if (!same((int)((i * 7 + t * 13 + r) % NC))) bad[t]++;
    return NULL;
}

int main(int argc, char **argv)
{
    int a0 = 1;
    if (argc > 2 && !strcmp(argv[1], "--rounds")) { ROUNDS = atoi(argv[2]); a0 = 3; }
    if (argc <= a0 || ROUNDS < 1) { fprintf(stderr, "usage: test_asm [--rounds N] FILE...\n"); return 2; }
    C = calloc((size_t)argc, sizeof *C);
    for (int a = a0; a < argc; a++) {
        Case *c = &C[NC];
        if (!(c->src = slurp(argv[a], &c->n))) { printf("FAIL cannot read %s\n", argv[a]); return 1; }
        c->rc = trine_assemble_ref(c->src, c->n, &c->img, &c->len, c->err, sizeof c->err);
        NC++;
    }
    int fails = 0, images = 0;
    for (int k = 0; k < NC; k++) C[k].rc ? fails++ : images++;

    pthread_t th[THREADS];
    for (long t = 0; t < THREADS; t++)
        if (pthread_create(&th[t], NULL, worker, (void *)(size_t)t)) { printf("FAIL no thread\n"); return 1; }
    long wrong = 0;
    for (int t = 0; t < THREADS; t++) { pthread_join(th[t], NULL); wrong += bad[t]; }
    if (wrong) printf("FAIL G4: %ld of %ld assemblies differ from the reference\n", wrong, (long)THREADS * ROUNDS * NC);

    static const size_t SZ[] = { 0, 1, 2, 10, 40 };
    long short_bad = 0, short_runs = 0;
    for (int k = 0, used = 0; k < NC && used < 20; k++) {
        if (!C[k].rc) continue;
        used++;
        for (size_t s = 0; s < sizeof SZ / sizeof SZ[0]; s++) {
            char a[64], b[64];
            uint8_t *ia = NULL, *ib = NULL; size_t la, lb;
            memset(a, 0xAA, sizeof a); memset(b, 0xAA, sizeof b);
            int ra = trine_assemble(C[k].src, C[k].n, &ia, &la, a, SZ[s]);
            int rb = trine_assemble_ref(C[k].src, C[k].n, &ib, &lb, b, SZ[s]);
            short_runs++;
            if (ra != rb || memcmp(a, b, sizeof a)) {
                short_bad++;
                printf("FAIL G5: %s with errsz %zu: '%.*s' against '%.*s'\n", argv[k + a0], SZ[s],
                       (int)SZ[s], a, (int)SZ[s], b);
            }
            free(ia); free(ib);
        }
        uint8_t *ia = NULL; size_t la;
        if (!trine_assemble(C[k].src, C[k].n, &ia, &la, NULL, 0)) { short_bad++; printf("FAIL G5: err NULL\n"); }
        free(ia);
    }
    for (int k = 0; k < NC; k++) { free(C[k].src); free(C[k].img); }
    free(C);
    printf("test_asm: %d files (%d images, %d failures); %d threads x %d rounds, %ld differ; "
           "%ld short-err runs, %ld differ\n", NC, images, fails, THREADS, ROUNDS, wrong, short_runs, short_bad);
    return wrong || short_bad;
}
