/* run many.
 *
 * - Every item runs exactly once, at n = 0, 1, 7, 64 and 1,000, on a NULL pool and on pools of 1, 2, 3 and 12.
 * - Each item is a real program with a SCAN verb in it, in a VM that uses THE SAME POOL, forced parallel: while
 *   trine_run_many runs, that verb must run serially on the item's thread. Every result equals the serial run's.
 * - open and close run once for each worker that ran an item, and their count is what trine_run_many returns.
 * - Worker numbers are below the pool's thread count, and stable: worker w is the same thread on the next call.
 * - A trine_run_many from inside an item runs its items on that thread, in order, and completes. */
#include "../src/trine.h"
#include <pthread.h>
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

/* One item: a column of 16 chunks x 512 rows from an LCG seeded by the item (r1), then one SCAN verb over it:
 * COUNT and SUM where v > 2^30. The arena is reset first, so a VM can run item after item. */
static const char *GUEST =
    ".mem 1048576\n.entry main\n"
    "main:\n    reset\n    li r22, 33\n    ldc r20, 6364136223846793005\n    addi r21, r1, 1\n"
    "    ldc r3, 4096\n    ldc r30, 16\n    ldc r31, 128\n    alloc.arena r2, r31\n    li r5, 0\n    mov r4, r30\n"
    "fill_chunks:\n    alloc.arena r6, r3\n    stx.64 r2, r6, r5\n    li r7, 0\n    ldc r8, 512\n"
    "fillrow:\n    mul r21, r21, r20\n    shr r9, r21, r22\n    stx.64 r6, r9, r7\n    addi r7, r7, 8\n"
    "    addi r8, r8, -1\n    jnz r8, fillrow\n    addi r5, r5, 8\n    addi r4, r4, -1\n    jnz r4, fill_chunks\n"
    "    li r10, 16\n    alloc.arena r11, r10\n    li r10, 64\n    alloc.arena r12, r10\n"
    "    li r13, 3\n    st.16 r12, r13, 0\n    li r13, 2\n    st.16 r12, r13, 2\n    ldc r13, 8192\n    st.32 r12, r13, 4\n"
    "    st.64 r12, r11, 8\n    st.64 r12, r2, 16\n    ldc r13, 1073741824\n    st.64 r12, r13, 32\n"
    "    ldc r13, 16\n    st.64 r12, r13, 40\n    ldc r13, 512\n    st.64 r12, r13, 48\n"
    "    vop r12\n    ld.64 r15, r11, 0\n    ld.64 r16, r11, 8\n    halt\n";

static uint8_t *BYTES;
static size_t NBYTES;

#define MAXN 1000
#define MAXW 64

typedef struct { int64_t count, sum; } Res;

typedef struct {
    TrinePool *pool;                /* the pool the item VMs use: the one running them */
    int jit;
    Res *out;                       /* slot per item */
    int *runs;                      /* times each item ran */
    int opens, closes, bad_worker, nested_ok, nest;
    uint32_t threads;
    pthread_t who[MAXW];            /* the thread that was worker w */
    int seen[MAXW];
} Ctx;

typedef struct { TrineImage *img; TrineJit *jit; TrineVM *vm; uint32_t w; } State;

static void *open_w(void *c, uint32_t w)
{
    Ctx *x = c;
    __atomic_fetch_add(&x->opens, 1, __ATOMIC_RELAXED);
    if (w >= x->threads || w >= MAXW) { __atomic_store_n(&x->bad_worker, 1, __ATOMIC_RELAXED); return NULL; }
    x->who[w] = pthread_self();
    x->seen[w] = 1;
    State *s = calloc(1, sizeof *s);
    char err[160];
    if (!s || trine_image_load(&s->img, BYTES, NBYTES, err, sizeof err)) { free(s); return NULL; }
    s->jit = x->jit ? trine_jit_build(s->img) : NULL;
    if (trine_vm_new(&s->vm, s->img, x->pool, s->jit, NULL)) { trine_jit_free(s->jit); trine_image_free(s->img); free(s); return NULL; }
    s->w = w;
    return s;
}

static Res one(TrineVM *vm, TrineImage *img, uint32_t item)
{
    trine_vm_set_reg(vm, 1, (int64_t)item);
    Res r = { -1, -1 };
    if (trine_vm_call(vm, trine_image_entry(img), 0) == 0) { r.count = trine_vm_reg(vm, 15); r.sum = trine_vm_reg(vm, 16); }
    return r;
}

/* A nested job: five items, on whatever thread calls it. */
typedef struct { Res out[5]; int runs[5]; uint32_t max_w; } Inner;
static void *in_open(void *c, uint32_t w) { Inner *in = c; if (w > in->max_w) in->max_w = w; return NULL; }
static void in_run(void *c, void *s, uint32_t i)
{
    (void)s;
    Inner *in = c;
    TrineImage *img = NULL; TrineVM *vm = NULL; char err[160];
    if (trine_image_load(&img, BYTES, NBYTES, err, sizeof err) || trine_vm_new(&vm, img, NULL, NULL, NULL)) return;
    in->out[i] = one(vm, img, 100000u + i);
    in->runs[i]++;
    trine_vm_free(vm); trine_image_free(img);
}

static void run_w(void *c, void *st, uint32_t item)
{
    Ctx *x = c;
    State *s = st;
    __atomic_fetch_add(&x->runs[item], 1, __ATOMIC_RELAXED);
    if (!s) return;
    x->out[item] = one(s->vm, s->img, item);
    if (x->nest && item == 3) {             /* run many from inside an item */
        Inner in; memset(&in, 0, sizeof in);
        TrineMany j = { in_open, in_run, NULL, &in };
        int got = trine_run_many(x->pool, 5, &j);
        int ok = got == 1 && in.max_w == 0;
        for (int i = 0; i < 5; i++) ok = ok && in.runs[i] == 1 && in.out[i].count >= 0;
        x->nested_ok = ok;
    }
}

static void close_w(void *c, void *st)
{
    Ctx *x = c;
    State *s = st;
    __atomic_fetch_add(&x->closes, 1, __ATOMIC_RELAXED);
    if (s) { trine_vm_free(s->vm); trine_jit_free(s->jit); trine_image_free(s->img); free(s); }
}

static Res REF[MAXN];

static void reference(void)
{
    TrineImage *img = NULL; TrineVM *vm = NULL; char err[160];
    if (trine_image_load(&img, BYTES, NBYTES, err, sizeof err) || trine_vm_new(&vm, img, NULL, NULL, NULL)) {
        printf("reference: %s\n", err); exit(2);
    }
    for (uint32_t i = 0; i < MAXN; i++) REF[i] = one(vm, img, i);
    trine_vm_free(vm); trine_image_free(img);
}

static void case_of(int threads, uint32_t n, int jit, int nest)
{
    TrinePool *p = threads ? trine_pool_create(threads) : NULL;
    if (p) trine_pool_force_serial(p, -1);     /* a verb on this pool would go parallel, if it were not guarded */
    Ctx x; memset(&x, 0, sizeof x);
    x.pool = p; x.jit = jit; x.nest = nest;
    x.threads = p ? (uint32_t)trine_pool_threads(p) : 1u;
    x.out = calloc(n ? n : 1, sizeof *x.out);
    x.runs = calloc(n ? n : 1, sizeof *x.runs);
    TrineMany job = { open_w, run_w, close_w, &x };
    int got = trine_run_many(p, n, &job);
    int once = 1, same = 1;
    for (uint32_t i = 0; i < n; i++) {
        once = once && x.runs[i] == 1;
        same = same && x.out[i].count == REF[i].count && x.out[i].sum == REF[i].sum;
    }
    char what[160];
    snprintf(what, sizeof what, "pool %2d, n %4u%s%s: every item once, results as serial, open = close = %d workers",
             threads, n, jit ? ", JIT" : "", nest ? ", nested" : "", got);
    check(what, once && same && got == x.opens && x.opens == x.closes && !x.bad_worker &&
                (n ? got >= 1 && (uint32_t)got <= x.threads : got == 0) && (!nest || x.nested_ok));
    if (p && n >= 64 && x.threads > 1) {       /* stable worker numbers: the same threads again */
        Ctx y; memset(&y, 0, sizeof y);
        y.pool = p; y.threads = x.threads;
        y.out = calloc(n, sizeof *y.out); y.runs = calloc(n, sizeof *y.runs);
        TrineMany j2 = { open_w, run_w, close_w, &y };
        /* what trine_run_many promises. Pool thread w is always worker w, and the calling thread is worker 0; `both`
         * keeps it from passing having compared nothing. With fewer cores than threads the two calls may have no worker
         * in common, which breaks no promise: then the second is made again. */
        int stable = 1, both = 0, zero_ok = 1;
        pthread_t self = pthread_self();
        for (int again = 0; again < 100 && !both; again++) {
            memset(y.seen, 0, sizeof y.seen);
            trine_run_many(p, n, &j2);
            for (uint32_t w = 0; w < x.threads && w < MAXW; w++)
                if (x.seen[w] && y.seen[w]) { both++; if (!pthread_equal(x.who[w], y.who[w])) stable = 0; }
            zero_ok = zero_ok && (!x.seen[0] || pthread_equal(x.who[0], self)) &&
                      (!y.seen[0] || pthread_equal(y.who[0], self));
        }
#ifdef TEST_MANY_CTL_SEEN0   /* CONTROL ONLY when defined: the old check, which asked worker 0 to run an item */
        zero_ok = zero_ok && y.seen[0];
#endif
        snprintf(what, sizeof what, "pool %2d, n %4u: worker numbers name the same threads on the next call", threads, n);
        check(what, stable && zero_ok && both >= 1);
        free(y.out); free(y.runs);
    }
    free(x.out); free(x.runs);
    trine_pool_destroy(p);
}

int main(void)
{
    printf("run many\n");
    char err[256];
    if (trine_assemble(GUEST, strlen(GUEST), &BYTES, &NBYTES, err, sizeof err)) { printf("assemble: %s\n", err); return 2; }
    reference();
    check("the guest's items differ from one another (so a swapped slot would show)",
          REF[0].sum != REF[1].sum && REF[0].count > 0 && REF[0].count < 8192);
    static const int POOLS[] = { 0, 1, 2, 3, 12 };
    static const uint32_t NS[] = { 0, 1, 7, 64, MAXN };
    for (int a = 0; a < 5; a++)
        for (int b = 0; b < 5; b++) case_of(POOLS[a], NS[b], 0, 0);
    case_of(3, 64, 1, 0);
    case_of(12, 64, 0, 1);
    case_of(0, 7, 0, 1);
    TrineMany none = { NULL, NULL, NULL, NULL };
    check("a job with no run, or no job, is refused (-1)", trine_run_many(NULL, 3, &none) == -1 &&
                                                          trine_run_many(NULL, 3, NULL) == -1);
    int c = trine_cores();
    snprintf(err, sizeof err, "trine_cores() = %d: at least 1", c);
    check(err, c >= 1);
    printf("many: %d checks, %d failures\n", checks, fails);
    return fails ? 1 : 0;
}
