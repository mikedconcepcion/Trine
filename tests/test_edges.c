/*   mem   TrineOptions.mem must be a multiple of 8, as an image's is. 65,536 runs; 65,537, 65,540 and 65,543 are
 *         refused, with and without a JIT. Before, they were taken and the program's own `free` trapped 14.
 *   pool  trine_pool_create(8) when the 1st to the 7th thread does not start (built with TRINE_TEST_THREAD_FAIL,
 *         src/dispatch.c's hook): the pool has as many threads as started, with the caller; a verb dispatched
 *         through it, forced parallel, leaves the registers the one-thread pool leaves; trine_pool_destroy
 *         returns. Before, the barrier was made for 8 and the pool never came back: a watchdog ends this at 5 s
 *         with status 3.
 *   jit a JIT serves the image it was built from: trine_vm_new refuses another image's, takes its
 *         own and takes none. Before, it took any, and the VM ran the other program's code or fell off its table.
 *   items an image's data items are placed by trine_vm_new: the memory in use is theirs at once; a
 *         put that leaves them no room is the put's failure, and the call then runs; a put that fits leaves the
 *         items' references what they are without it. Before, they were placed at the first call, which
 *         answered `alloc` with one item placed.
 *   cal trine_calibrate, and trine_calibration_report, from inside a trine_run_many item do
 *         nothing: both runs finish every item and the pool is destroyed. Before, the pool was left short of
 *         workers and then hung: the watchdog. */
#include "../src/trine.h"
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

extern int trine_test_thread_fail;      /* src/dispatch.c: the n-th pthread_create from now fails once */

static int checks, fails;
#define CHECK(c, ...) do { checks++; if (!(c)) { fails++; printf("FAIL  " __VA_ARGS__); printf("\n"); } } while (0)

static TrineImage *image(const char *src, size_t len)
{
    uint8_t *bytes; size_t n; char err[200]; TrineImage *img;
    if (trine_assemble(src, len, &bytes, &n, err, sizeof err)) { printf("FAIL  asm: %s\n", err); exit(2); }
    if (trine_image_load(&img, bytes, n, err, sizeof err)) { printf("FAIL  load: %s\n", err); exit(2); }
    free(bytes);
    return img;
}

static void mem_edge(void)
{
    static const char src[] = ".mem 65536\n    li r1, 16\n    alloc.pool r2, r1\n    li r3, 7\n    st.64 r2, r3, 0\n"
                              "    ld.64 r4, r2, 0\n    free r2\n    li r5, 1\n    halt\n";
    static const uint32_t odd[] = { 65537, 65540, 65543 };
    TrineImage *img = image(src, sizeof src - 1);
    for (int usejit = 0; usejit < 2; usejit++) {
        TrineJit *jit = usejit ? trine_jit_build(img) : NULL;
        TrineOptions o = TRINE_OPTIONS_INIT;
        TrineVM *vm = NULL;
        o.mem = 65536;
        int rc = trine_vm_new(&vm, img, NULL, jit, &o);
        CHECK(rc == 0, "mem 65536 (jit %d): trine_vm_new gave %d", usejit, rc);
        if (rc == 0) {
            int t = trine_vm_call(vm, trine_image_entry(img), 1000);
            CHECK(t == 0 && trine_vm_reg(vm, 5) == 1, "mem 65536 (jit %d): trap %d, r5 %lld", usejit, t,
                  (long long)trine_vm_reg(vm, 5));
            trine_vm_free(vm);
        }
        for (int i = 0; i < 3; i++) {
            o.mem = odd[i]; vm = NULL;
            rc = trine_vm_new(&vm, img, NULL, jit, &o);
            CHECK(rc == TRINE_REFUSED && !vm, "mem %u (jit %d): trine_vm_new gave %d, wanted refused", odd[i],
                  usejit, rc);
            if (rc == 0) trine_vm_free(vm);
        }
        trine_jit_free(jit);
    }
    trine_image_free(img);
}

/* jit: each image with each JIT. A VM that took another image's JIT (the control) is freed, never run. */
static void jit_edge(void)
{
    static const char a[] = "    li r2, 111\n    li r3, 5\n    li r4, 9\n    halt\n";
    static const char b[] = "    li r2, 7\n    halt\n";
    if (!trine_jit_supported()) { printf("note  jit: no code generator here, not checked\n"); return; }
    TrineImage *ia = image(a, sizeof a - 1), *ib = image(b, sizeof b - 1);
    TrineJit *ja = trine_jit_build(ia), *jb = trine_jit_build(ib);
    struct { const TrineImage *img; const TrineJit *jit; int want; int64_t r2; const char *what; } c[] = {
        { ia, ja, 0, 111, "A with its own" }, { ib, jb, 0, 7, "B with its own" },
        { ib, ja, TRINE_REFUSED, 0, "B with A's" }, { ia, jb, TRINE_REFUSED, 0, "A with B's" },
        { ib, NULL, 0, 7, "B with none" } };
    CHECK(ja && jb, "jit: trine_jit_build gave no JIT");
    for (unsigned i = 0; ja && jb && i < sizeof c / sizeof *c; i++) {
        TrineVM *vm = NULL;
        int rc = trine_vm_new(&vm, c[i].img, NULL, c[i].jit, NULL);
        CHECK(rc == c[i].want && (rc ? !vm : vm != NULL), "jit %s: trine_vm_new gave %d, wanted %d", c[i].what, rc,
              c[i].want);
        if (rc == 0 && c[i].want == 0) {
            int t = trine_vm_call(vm, trine_image_entry(c[i].img), 100);
            CHECK(t == 0 && trine_vm_reg(vm, 2) == c[i].r2, "jit %s: trap %d, r2 %lld", c[i].what, t,
                  (long long)trine_vm_reg(vm, 2));
        }
        if (vm) trine_vm_free(vm);
    }
    trine_jit_free(ja); trine_jit_free(jb);
    trine_image_free(ia); trine_image_free(ib);
}

/* items: two 20,000-byte data items in 64 KiB. `put` bytes are put before the first call (0: none); the call's trap
 * and the items' references come back. */
static int items_run(const TrineImage *img, uint32_t put, int *put_rc, uint32_t *used0, int64_t ref[2])
{
    TrineVM *vm = NULL;
    int64_t r;
    if (trine_vm_new(&vm, img, NULL, NULL, NULL)) return -99;
    *used0 = trine_vm_mem_used(vm);
    *put_rc = put ? trine_host_put(vm, NULL, put, &r) : 0;
    int t = trine_vm_call(vm, trine_image_entry(img), 100);
    ref[0] = trine_vm_reg(vm, 1); ref[1] = trine_vm_reg(vm, 2);
    if (t == 0 && trine_vm_reg(vm, 5) != 1) t = -98;
    trine_vm_free(vm);
    return t;
}

static void items_edge(void)
{
    static const char src[] = ".mem 65536\n.data a\n.zero 20000\n.data b\n.zero 20000\n    ldd r1, a\n"
                              "    ldd r2, b\n    ld.64 r3, r2, 0\n    li r5, 1\n    halt\n";
    TrineImage *img = image(src, sizeof src - 1);
    int64_t none[2], fits[2], full[2];
    uint32_t used; int prc;
    int t = items_run(img, 0, &prc, &used, none);
    CHECK(t == 0, "items, no put: the call's trap %d", t);
    CHECK(used >= 40000, "items: %u bytes in use after trine_vm_new, wanted the items' 40,000 and more", used);
    t = items_run(img, 10000, &prc, &used, fits);
    CHECK(prc == 0 && t == 0, "items, a put of 10,000 that fits: the put %d, the call's trap %d", prc, t);
    CHECK(fits[0] == none[0] && fits[1] == none[1], "items: a put before the first call moved the items");
    t = items_run(img, 30000, &prc, &used, full);
    CHECK(prc == TRAP_ALLOC, "items, a put of 30,000 with 40,000 placed in 65,536: the put gave %d, wanted alloc",
          prc);
    CHECK(t == 0 && full[0] == none[0] && full[1] == none[1], "items, after the refused put: the call's trap %d, "
          "or other references", t);
    trine_image_free(img);
}

static void *watchdog(void *x)
{
    (void)x;
    sleep(5);
    printf("FAIL  HANG: the pool did not come back in 5 s\n");
    fflush(stdout);
    _exit(3);
}

/* the verb program on pool `p`, forced parallel: its trap and its registers */
static int run_on(const TrineImage *img, TrinePool *p, int64_t reg[TRINE_NREG])
{
    TrineVM *vm;
    if (trine_vm_new(&vm, img, p, NULL, NULL)) return -99;
    int t = trine_vm_call(vm, trine_image_entry(img), 0);
    for (int i = 0; i < TRINE_NREG; i++) reg[i] = trine_vm_reg(vm, i);
    trine_vm_free(vm);
    return t;
}

static void pool_edge(void)
{
    static char src[1 << 16];
    FILE *f = fopen("tests/conformance/scan_det.tasm", "rb");
    if (!f) { printf("FAIL  tests/conformance/scan_det.tasm: run from the repository's top\n"); exit(2); }
    size_t n = fread(src, 1, sizeof src, f);
    fclose(f);
    TrineImage *img = image(src, n);
    int64_t want[TRINE_NREG], got[TRINE_NREG];
    TrinePool *one = trine_pool_create(1);
    int wt = run_on(img, one, want);
    trine_pool_destroy(one);
    pthread_t w;
    if (pthread_create(&w, NULL, watchdog, NULL)) { printf("FAIL  no watchdog\n"); exit(2); }
    for (int k = 1; k <= 7; k++) {
        trine_test_thread_fail = k;                 /* the k-th thread of the 7 does not start */
        TrinePool *p = trine_pool_create(8);
        CHECK(p != NULL, "thread %d failing: no pool", k);
        if (!p) continue;
        CHECK(trine_pool_threads(p) == k, "thread %d failing: %d threads, wanted %d", k, trine_pool_threads(p), k);
        trine_pool_force_serial(p, -1);
        int t = run_on(img, p, got);
        CHECK(t == wt && !memcmp(got, want, sizeof want), "thread %d failing: trap %d (one thread: %d), or other "
              "registers", k, t, wt);
        trine_pool_destroy(p);
    }
    trine_test_thread_fail = 0;
    TrinePool *p = trine_pool_create(8);            /* and all of them start */
    CHECK(p && trine_pool_threads(p) == 8, "no thread failing: %d threads", p ? trine_pool_threads(p) : -1);
    trine_pool_destroy(p);
    trine_image_free(img);
}

/* cal: item 0 of a trine_run_many calibrates the pool it runs in (mode 0) or asks for its report (mode 1) */
static TrinePool *cal_pool;
static int cal_mode;
static atomic_int cal_ran;
static void cal_item(void *ctx, void *state, uint32_t item)
{
    (void)ctx; (void)state;
    if (item == 0) {
        if (cal_mode == 0) trine_calibrate(cal_pool);
        else {
#ifdef _WIN32
            FILE *f = fopen("NUL", "w");
#else
            FILE *f = fopen("/dev/null", "w");
#endif
            if (f) { trine_calibration_report(cal_pool, f); fclose(f); }
        }
    }
    atomic_fetch_add(&cal_ran, 1);
}

static void cal_edge(void)      /* under pool_edge's watchdog */
{
    for (cal_mode = 0; cal_mode < 2; cal_mode++) {
        TrineMany job = { NULL, cal_item, NULL, NULL };
        cal_pool = trine_pool_create(4);
        CHECK(cal_pool && trine_pool_threads(cal_pool) == 4, "cal %d: no pool of 4", cal_mode);
        if (!cal_pool) continue;
        for (int round = 1; round <= 2; round++) {
            atomic_store(&cal_ran, 0);
            int w = trine_run_many(cal_pool, 64, &job);
            CHECK(w >= 1 && w <= 4 && atomic_load(&cal_ran) == 64, "cal %d, run %d: trine_run_many gave %d with "
                  "%d of 64 items run", cal_mode, round, w, atomic_load(&cal_ran));
        }
        trine_pool_destroy(cal_pool);
    }
}

int main(void)
{
    mem_edge();
    jit_edge();
    items_edge();
    pool_edge();
    cal_edge();
    printf("test_edges: %d checks, %d failures\n", checks, fails);
    return fails != 0;
}
