/* Dispatch — strategy selection, the persistent worker pool, and calibration. */
#include "trine_int.h"
#include <pthread.h>

/* ---- the barrier ----
 * POSIX barriers are an OPTIONAL feature and macOS never implemented them, so
 * `pthread_barrier_t` does not exist there at all. Dispatch is built entirely
 * on one -- workers park on a barrier and that is what makes the pool
 * persistent -- so this is not a corner to paper over. */
/* macOS has no pthread_barrier_t at all; elsewhere it exists and is good. */
#if defined(__APPLE__) || (defined(_POSIX_BARRIERS) && _POSIX_BARRIERS <= 0)
#define TRINE_NO_SYS_BARRIER 1
#endif

/* A pause hints the core that this is a spin loop: it drops the pipeline's
 * speculation and, on x86, yields to the SMT sibling. Without it a spin loop
 * starves the very thread it is waiting for. */
#if defined(__x86_64__) || defined(__i386__)
#define TRINE_PAUSE() __builtin_ia32_pause()
#elif defined(__aarch64__) || defined(__arm__)
#define TRINE_PAUSE() __asm__ __volatile__("yield" ::: "memory")
#else
#define TRINE_PAUSE() ((void)0)
#endif

/* Iterations before parking. Override with -DTRINE_BAR_SPINS=N. */
#ifndef TRINE_BAR_SPINS
#define TRINE_BAR_SPINS 512u
#endif

static int cpu_count(void);          /* defined below; bar_init needs it */

/* Spin when the pool is at most half the machine, use the system barrier otherwise. */
typedef struct {
    int             own;             /* 1 = mutex/condvar, 0 = pthread_barrier */
    unsigned        spins;           /* 0 = park immediately                   */
    pthread_mutex_t m;
    pthread_cond_t  c;
    unsigned        n, count, gen;
#ifndef TRINE_NO_SYS_BARRIER
    pthread_barrier_t pb;
#endif
} TrineBar;

static int bar_init(TrineBar *b, unsigned n)
{
    int want_spin = 0;
#ifndef TRINE_NO_SPIN
    want_spin = ((int)n * 2 <= cpu_count());
#endif
    b->n = n; b->count = 0; b->gen = 0;
    b->spins = want_spin ? TRINE_BAR_SPINS : 0u;
#ifdef TRINE_NO_SYS_BARRIER
    b->own = 1;                      /* no system barrier exists here */
#else
    b->own = want_spin;              /* the system one is better when parking */
#endif
    if (b->own) {
        if (pthread_mutex_init(&b->m, NULL)) return 1;
        if (pthread_cond_init(&b->c, NULL)) {
            pthread_mutex_destroy(&b->m); return 1;
        }
        return 0;
    }
#ifndef TRINE_NO_SYS_BARRIER
    return pthread_barrier_init(&b->pb, NULL, n);
#else
    return 1;
#endif
}

static void bar_wait(TrineBar *b)
{
    if (!b->own) {
#ifndef TRINE_NO_SYS_BARRIER
        pthread_barrier_wait(&b->pb);
#endif
        return;
    }
    pthread_mutex_lock(&b->m);
    unsigned g = b->gen;
    if (++b->count == b->n) {
        /* Last in: release everyone. Stored atomically because the spinners
         * below read it WITHOUT the mutex. */
        b->count = 0;
        __atomic_store_n(&b->gen, g + 1u, __ATOMIC_RELEASE);
        pthread_cond_broadcast(&b->c);
        pthread_mutex_unlock(&b->m);
        return;
    }
    pthread_mutex_unlock(&b->m);

    for (unsigned i = 0; i < b->spins; i++) {
        if (__atomic_load_n(&b->gen, __ATOMIC_ACQUIRE) != g) return;
        TRINE_PAUSE();
    }

    /* Spun out: park. The generation is re-tested UNDER the mutex because it
     * can change between the last spin and acquiring the lock -- without that
     * re-test a worker would sleep through the wake it was waiting for. */
    pthread_mutex_lock(&b->m);
    while (g == __atomic_load_n(&b->gen, __ATOMIC_ACQUIRE))
        pthread_cond_wait(&b->c, &b->m);
    pthread_mutex_unlock(&b->m);
}

static void bar_destroy(TrineBar *b)
{
    if (b->own) {
        pthread_cond_destroy(&b->c); pthread_mutex_destroy(&b->m);
        return;
    }
#ifndef TRINE_NO_SYS_BARRIER
    pthread_barrier_destroy(&b->pb);
#endif
}

#include <stdlib.h>
#include <stdio.h>

#if defined(_WIN32)
  #include <windows.h>
#else
  #include <unistd.h>
  #include <time.h>
#endif

#define MAXW 64

typedef struct {
    trine_work_fn fn;
    void    *ctx;
    uint32_t n;
    uint32_t nw;
} Work;

struct TrinePool {
    int      nthreads;              /* participants, including the caller  */
    pthread_t th[MAXW];
    /* each worker's (pool, id) argument lives IN its pool. It was a
     * file-static array shared by every pool, so a second trine_pool_create
     * overwrote the first pool's entries before its threads read them, and
     * those threads then waited on the second pool's barrier: a deadlock. */
    void    *args[MAXW][2];
    TrineBar bar;
    volatile int stop;
    pthread_mutex_t start_m;         /* held while the threads are started */
    int      abandon;                /* under start_m: a thread did not start, the ones that did leave */
    Work     w;
    int      started;
    /* calibration */
    double   floor_ns;              /* barrier round trip                  */
    double   per_elem_ns[TV__COUNT];
    uint32_t thresh[TV__COUNT];     /* quantity at which threading pays    */
    int      calibrated;
    uint8_t  kind_done[TV__COUNT];
    int      forced_serial;
    int      probe_ok;
    /* graded, learned dispatch. cand[] are the worker counts a
     * learning pool chooses among (1, then 2/3/4/6 below n, then n); sub[i] is
     * the smaller pool that runs cand[i] workers, made the first time it is
     * chosen, so a 3-worker dispatch wakes and waits on three threads. */
    int      mode;                  /* TRINE_DISPATCH_LEARNED / _THRESHOLD   */
    int      ncand;
    uint32_t cand[TRINE_LN_MAXC];
    TrinePool *sub[TRINE_LN_MAXC];
    TrineLearn *learn;              /* made at the first learned dispatch    */
    int      in_many;               /* a trine_run_many is running */
};

/* Shared with verb_scan.c's SCAN probe: calibration must time the real kernel, and
 * a second timer implementation would be a second thing to get wrong. */
double trine_now_ns(void)
{
#if defined(_WIN32)
    static LARGE_INTEGER f; static int init = 0;
    LARGE_INTEGER t;
    if (!init) { QueryPerformanceFrequency(&f); init = 1; }
    QueryPerformanceCounter(&t);
    return (double)t.QuadPart * 1e9 / (double)f.QuadPart;
#else
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1e9 + (double)ts.tv_nsec;
#endif
}

static int cpu_count(void)
{
#if defined(_WIN32)
    SYSTEM_INFO si; GetSystemInfo(&si);
    return (int)si.dwNumberOfProcessors;
#else
    long n = sysconf(_SC_NPROCESSORS_ONLN);
    return n > 0 ? (int)n : 1;
#endif
}

/* Contiguous slices, so each worker writes a distinct range. */
static void slice_of(uint32_t n, uint32_t nw, uint32_t w,
                     uint32_t *lo, uint32_t *hi)
{
    uint64_t a = (uint64_t)n * w / nw, b = (uint64_t)n * (w + 1) / nw;
    *lo = (uint32_t)a; *hi = (uint32_t)b;
}

#ifdef TRINE_TEST_THREAD_FAIL      /* tests/test_edges.c ONLY: the n-th thread from now does not start */
int trine_test_thread_fail;
static int test_create(pthread_t *t, void *(*f)(void *), void *x)
{
    if (trine_test_thread_fail && --trine_test_thread_fail == 0) return 11;     /* EAGAIN */
    return pthread_create(t, NULL, f, x);
}
#define pthread_create(t, a, f, x) test_create(t, f, x)
#endif

static void *worker_main(void *arg)
{
    TrinePool *p = ((void **)arg)[0];
    uint32_t   id = (uint32_t)(uintptr_t)((void **)arg)[1];
    /* not to the barrier before every thread has started. It is made for
     * all of them, and when one did not start the others waited on it for ever. */
    pthread_mutex_lock(&p->start_m);
    int leave = p->abandon;
    pthread_mutex_unlock(&p->start_m);
    if (leave) return NULL;
    for (;;) {
        bar_wait(&p->bar);
        if (p->stop) return NULL;
        if (id < p->w.nw) {
            uint32_t lo, hi;
            slice_of(p->w.n, p->w.nw, id, &lo, &hi);
            if (lo < hi) p->w.fn(p->w.ctx, lo, hi, id);
        }
        bar_wait(&p->bar);
    }
}

TrinePool *trine_pool_create(int nthreads)
{
    TrinePool *p = calloc(1, sizeof *p);
    if (!p) return NULL;
    if (nthreads <= 0) nthreads = cpu_count();
    if (nthreads > MAXW) nthreads = MAXW;
    p->nthreads = nthreads;
    p->floor_ns = 1e30;
    p->probe_ok = 1;
    static const uint32_t MID[4] = { 2, 3, 4, 6 };
    p->cand[p->ncand++] = 1;
    for (int i = 0; i < 4; i++) if ((int)MID[i] < nthreads) p->cand[p->ncand++] = MID[i];
    if (nthreads > 1) p->cand[p->ncand++] = (uint32_t)nthreads;
#ifdef TRINE_DISPATCH_CHAOS
    p->mode = TRINE_DISPATCH_LEARNED;   /* the chaos control must reach the learner, default or not */
#endif
    if (nthreads > 1) {
        if (bar_init(&p->bar, (unsigned)nthreads)) {
            free(p); return NULL;
        }
        if (pthread_mutex_init(&p->start_m, NULL)) { bar_destroy(&p->bar); free(p); return NULL; }
        pthread_mutex_lock(&p->start_m);
        int got = nthreads;
        for (int i = 1; i < nthreads; i++) {
            p->args[i][0] = p; p->args[i][1] = (void *)(uintptr_t)i;
            if (pthread_create(&p->th[i], NULL, worker_main, p->args[i])) { got = i; break; }
        }
#ifdef TRINE_POOL_CTL_SHORT
        if (got < nthreads) { p->nthreads = got; got = nthreads; }
#endif
        p->abandon = got < nthreads;
        pthread_mutex_unlock(&p->start_m);
        if (got < nthreads) {            /* a pool again, for the threads there are (1: the caller alone) */
            for (int i = 1; i < got; i++) pthread_join(p->th[i], NULL);
            pthread_mutex_destroy(&p->start_m); bar_destroy(&p->bar); free(p);
            return trine_pool_create(got);
        }
        p->started = 1;
    }
    return p;
}

void trine_pool_destroy(TrinePool *p)
{
    if (!p) return;
    for (int i = 0; i < TRINE_LN_MAXC; i++) trine_pool_destroy(p->sub[i]);
    trine_learn_free(p->learn);
    if (p->started && p->nthreads > 1) {
        p->stop = 1;
        bar_wait(&p->bar);
        for (int i = 1; i < p->nthreads; i++) pthread_join(p->th[i], NULL);
        bar_destroy(&p->bar);
        pthread_mutex_destroy(&p->start_m);
    }
    free(p);
}

void trine_pool_force_serial(TrinePool *p, int on) { if (p) p->forced_serial = on; }
void trine_pool_set_mode(TrinePool *p, int mode)
{ if (p) p->mode = mode == TRINE_DISPATCH_LEARNED ? TRINE_DISPATCH_LEARNED : TRINE_DISPATCH_THRESHOLD; }
int  trine_pool_threads(const TrinePool *p) { return p ? p->nthreads : 1; }

/* Run `fn` over [0,n) — serially, or across the pool. The caller is worker 0,
 * so the pool never idles a core waiting for the thread that asked. */
static void run_over(TrinePool *p, trine_work_fn fn, void *ctx,
                     uint32_t n, uint32_t nw)
{
    if (nw <= 1 || !p->started) { fn(ctx, 0, n, 0); return; }
    p->w.fn = fn; p->w.ctx = ctx; p->w.n = n; p->w.nw = nw;
    bar_wait(&p->bar);
    uint32_t lo, hi;
    slice_of(n, nw, 0, &lo, &hi);
    if (lo < hi) fn(ctx, lo, hi, 0);
    bar_wait(&p->bar);
}

/* ---- calibration ------------------------------------------------------- */

static void noop_work(void *ctx, uint32_t lo, uint32_t hi, uint32_t w)
{ (void)ctx; (void)lo; (void)hi; (void)w; }

/* Prices one element on this machine by running the SHAPE the kernel runs —
 * a load, a multiply-add and a store over real memory. */
static void cal_elem(void *ctx, uint32_t lo, uint32_t hi, uint32_t w)
{
    (void)w;
    int64_t *buf = (int64_t *)ctx;
    for (uint32_t i = lo; i < hi; i++)
        buf[i] = (int64_t)((uint64_t)buf[i] + (uint64_t)buf[i] * 3u);
}

/* One MAC probe pass, so it can be interleaved with the floor. */
static double mac_probe_once(int8_t *pa, int8_t *pb, int32_t *pc,
                             uint32_t PM, uint32_t PK, uint32_t PN)
{
    double t0 = trine_now_ns();
    for (uint32_t i = 0; i < PM; i++)
        for (uint32_t k = 0; k < PK; k++) {
            int32_t av = pa[(size_t)i * PK + k];
            for (uint32_t j = 0; j < PN; j++)
                pc[(size_t)i * PN + j] = (int32_t)
                    ((uint32_t)pc[(size_t)i * PN + j]
                     + (uint32_t)(av * pb[(size_t)k * PN + j]));
        }
    return trine_now_ns() - t0;
}

/* ---- calibration, stabilised ----
 * A threshold is a RATIO -- the dispatch floor over a per-unit cost -- so THE TWO TERMS MUST BE MEASURED UNDER
 * THE SAME MACHINE STATE. */
#define CAL_WARM   8
#define CAL_ROUNDS 60

static void calibrate_kind(TrinePool *p, uint16_t kind)
{
    if (!p || kind >= TV__COUNT || p->kind_done[kind]) return;
    p->kind_done[kind] = 1;      /* set first: a probe must not recurse here */

    const uint32_t NE = 1u << 16;     /* elementwise probe                  */
    const uint32_t NS = 1u << 17;     /* scan probe: 1 MB, not L1-resident  */
    const uint32_t PM = 32, PK = 32, PN = 32;

    int64_t *buf = NULL; int8_t *pa = NULL, *pb = NULL; int32_t *pc = NULL;
    int64_t *buf2 = NULL, *gacc = NULL;
    uint8_t *chunks[2];
    uint8_t *gi[1], *gd[1];
    const uint32_t PG = 16;                        /* probe group count */
    /* FSCAN and GROUP were probed through the SCAN kernel on the argument that a predicate scan is "the same
     * shape, same memory pattern". The shape is; the memory pattern is not. SCAN streams ONE column; FSCAN streams
     * ncols concurrently and ANDs the masks, GROUP streams two and does a read-modify-write per row. */
    uint32_t n = (kind == TV_SCAN || kind == TV_FSCAN || kind == TV_GROUP
               || kind == TV_GATHER || kind == TV_FUSE) ? NS
               : (kind == TV_MAC ? 0 : NE);
    if (n) {
        buf = malloc((size_t)n * sizeof *buf);
        if (buf) for (uint32_t i = 0; i < n; i++)
            buf[i] = (kind == TV_SCAN || kind == TV_FSCAN || kind == TV_GROUP)
                   ? (int64_t)(i * 2654435761u) : (int64_t)i;
        if (kind == TV_FUSE && buf) {
            buf2 = malloc((size_t)n * sizeof *buf2);
            if (buf2) {
                for (uint32_t i = 0; i < n; i++)
                    buf2[i] = (int64_t)(i * 40503u);
                chunks[0] = (uint8_t *)buf; chunks[1] = (uint8_t *)buf2;
            }
        }
        if (kind == TV_GATHER && buf) {
            /* Probe scattered indices over the same span the verb will see. */
            buf2 = malloc((size_t)n * sizeof *buf2);
            if (buf2) {
                for (uint32_t i = 0; i < n; i++)
                    buf2[i] = (int64_t)((i * 2654435761u) & (n - 1u));
                gi[0] = (uint8_t *)buf2; gd[0] = (uint8_t *)buf;
            }
        }
        if (kind == TV_FSCAN || kind == TV_GROUP) {
            buf2 = malloc((size_t)n * sizeof *buf2);
            if (buf2) for (uint32_t i = 0; i < n; i++)
                buf2[i] = kind == TV_GROUP
                        ? (int64_t)(i % PG)            /* keys in range     */
                        : (int64_t)(i * 40503u);
            if (kind == TV_GROUP) {
                /* GROUP's keys come first, then its values. */
                gacc = calloc((size_t)PG * 2u, sizeof *gacc);
                chunks[0] = (uint8_t *)buf2; chunks[1] = (uint8_t *)buf;
            } else {
                chunks[0] = (uint8_t *)buf; chunks[1] = (uint8_t *)buf2;
            }
        }
    } else {
        pa = malloc((size_t)PM * PK); pb = malloc((size_t)PK * PN);
        pc = malloc((size_t)PM * PN * sizeof *pc);
        if (pa && pb && pc) {
            for (uint32_t i = 0; i < PM * PK; i++) pa[i] = (int8_t)(i | 1u);
            for (uint32_t i = 0; i < PK * PN; i++) pb[i] = (int8_t)(i | 1u);
            for (uint32_t i = 0; i < PM * PN; i++) pc[i] = 0;
        }
    }

    double fs[CAL_ROUNDS]; int nf = 0;
    double floor_ns = 1e30, unit_ns = 1e30;
    for (int r = -CAL_WARM; r < CAL_ROUNDS; r++) {
        int keep = (r >= 0);
        double t0 = trine_now_ns();
        run_over(p, noop_work, NULL, (uint32_t)p->nthreads,
                 (uint32_t)p->nthreads);
        double d = trine_now_ns() - t0;
        if (keep) fs[nf++] = d;

        if (kind == TV_FUSE && buf && buf2) {
            /* per PREDICATE EVALUATION: the probe runs two filters */
            d = trine_fuse_probe_once(chunks, n) / (2.0 * (double)n);
        } else if (kind == TV_GATHER && buf && buf2) {
            uint32_t sh = 0; while ((1u << sh) < n) sh++;
            d = trine_gather_probe_once(gi, gd, n, sh, n - 1u) / (double)n;
        } else if (kind == TV_FSCAN && buf && buf2) {
            /* per PREDICATE EVALUATION: 2 columns x n rows */
            d = trine_fscan_probe_once(chunks, n) / (2.0 * (double)n);
        } else if (kind == TV_GROUP && buf && buf2 && gacc) {
            d = trine_group_probe_once(chunks, gacc, n, PG) / (double)n;
        } else if (kind == TV_SCAN && buf) {
            d = trine_scan_probe_once(buf, n) / (double)n;
        } else if (kind == TV_MAC && pa && pb && pc) {
            d = mac_probe_once(pa, pb, pc, PM, PK, PN) / ((double)PM * PK * PN);
        } else if (buf) {
            t0 = trine_now_ns(); cal_elem(buf, 0, n, 0);
            d = (trine_now_ns() - t0) / (double)n;
        } else continue;
        if (keep && d < unit_ns) unit_ns = d;
    }
    free(buf); free(buf2); free(gacc); free(pa); free(pb); free(pc);

    if (nf) {                                   /* median of the floor */
        for (int a = 1; a < nf; a++) {          /* insertion sort, nf<=60 */
            double v = fs[a]; int b = a - 1;
            while (b >= 0 && fs[b] > v) { fs[b+1] = fs[b]; b--; }
            fs[b+1] = v;
        }
        floor_ns = fs[nf / 2];
    }
    if (p->nthreads > 1 && floor_ns < p->floor_ns) p->floor_ns = floor_ns;

    if (!(unit_ns > 0.001 && unit_ns < 1000.0)) { unit_ns = 0.5; p->probe_ok = 0; }
    p->per_elem_ns[kind] = unit_ns;

    double W = (double)p->nthreads;
    double eff = W > 1.0 ? (1.0 - 1.0 / W) : 1.0;
    if (p->nthreads <= 1) p->thresh[kind] = UINT32_MAX;
    else {
        double q = p->floor_ns / (unit_ns * eff);
        p->thresh[kind] = q >= (double)UINT32_MAX ? UINT32_MAX : (uint32_t)q;
    }
    p->calibrated = 1;
}

void trine_calibrate(TrinePool *p)
{
    if (!p) return;
#ifndef TRINE_POOL_CTL_CALIN
    /* The pool's verbs run serially there (trine_dispatch), so nothing inside an item reads a calibration: it is
     * left for outside. */
    if (p->in_many) return;
#endif
    for (uint16_t k = 1; k < TV__COUNT; k++) calibrate_kind(p, k);
}

uint32_t trine_pool_threshold(const TrinePool *p, uint16_t kind)
{
    if (!p || kind >= TV__COUNT) return 0;
    return p->thresh[kind];
}

void trine_calibration_report(TrinePool *p, FILE *out)
{
    trine_calibrate(p);
    fprintf(out, "workers          %d\n", p->nthreads);
    if (p->in_many && !p->calibrated) {
        fprintf(out, "calibration      n/a (inside a trine_run_many item; calibrate before it)\n");
        return;
    }
    if (p->nthreads > 1)
        fprintf(out, "dispatch floor   %.3f us\n", p->floor_ns / 1000.0);
    else
        fprintf(out, "dispatch floor   n/a (single worker: no barrier)\n");
    fprintf(out, "per element      %.3f ns\n", p->per_elem_ns[TV_ELEMENTWISE]);
    fprintf(out, "per MAC          %.3f ns\n", p->per_elem_ns[TV_MAC]);
    fprintf(out, "threshold ELEMENTWISE  %u elements\n", p->thresh[TV_ELEMENTWISE]);
    fprintf(out, "threshold MAC          %u MACs\n", p->thresh[TV_MAC]);
    fprintf(out, "per scanned row  %.3f ns\n", p->per_elem_ns[TV_SCAN]);
    fprintf(out, "threshold SCAN         %u rows\n", p->thresh[TV_SCAN]);
    /* Every kind that has a threshold now prints it. */
    fprintf(out, "per predicate    %.3f ns\n", p->per_elem_ns[TV_FSCAN]);
    fprintf(out, "threshold FSCAN        %u predicate evaluations\n",
            p->thresh[TV_FSCAN]);
    fprintf(out, "per grouped row  %.3f ns\n", p->per_elem_ns[TV_GROUP]);
    fprintf(out, "threshold GROUP        %u rows\n", p->thresh[TV_GROUP]);
    fprintf(out, "per gather       %.3f ns\n", p->per_elem_ns[TV_GATHER]);
    fprintf(out, "threshold GATHER       %u gathers\n", p->thresh[TV_GATHER]);
    if (!p->probe_ok)
        fprintf(out, "WARNING: the per-element probe could not be timed on "
                     "this machine;\n         thresholds fall back to the "
                     "refit's measured figure.\n");
}

/* ---- the decision, learned -----------------------------------
 *
 * learn.c picks a candidate; the call runs on the pool that has exactly that
 * many workers, and its time goes back to learn.c. Nothing here can change a
 * result: the count fixes the slices, and every kind gives the same bytes at
 * any count. If a smaller pool cannot be made, the pool itself runs that many
 * of its workers (the same slices, the larger barrier). */
static TrinePool *pool_for(TrinePool *p, int ci)
{
    uint32_t c = p->cand[ci];
    if (c <= 1 || (int)c >= p->nthreads) return p;
    if (!p->sub[ci]) {
        TrinePool *s = trine_pool_create((int)c);
        if (s && (!s->started || s->nthreads != (int)c)) { trine_pool_destroy(s); s = NULL; }
        p->sub[ci] = s;
    }
    return p->sub[ci] ? p->sub[ci] : p;
}

static void learned(TrinePool *p, uint16_t kind, uint32_t quantity,
                    trine_work_fn fn, void *ctx, uint32_t items)
{
    int ci = trine_learn_choose(p->learn, kind, quantity);
    uint32_t nw = p->cand[ci];
    if (nw > items) nw = items;
    TrinePool *q = pool_for(p, ci);          /* made before the clock starts */
    double t0 = trine_now_ns();
    run_over(q, fn, ctx, items, nw);
    trine_learn_record(p->learn, kind, quantity, ci, trine_now_ns() - t0);
}

/* fn once on every worker, worker 0 the caller. While it
 * runs, the pool's verbs run serially on whichever thread calls them, so a VM
 * inside an item may use this pool. Returns the workers, or 0 when the pool
 * cannot (NULL, one worker, not started, or already running one); the caller
 * then runs the work on its own thread. in_many is written only outside the
 * barriers, so every worker reads it settled. */
int trine_pool_run_each(TrinePool *p, trine_work_fn fn, void *ctx)
{
    if (!p || !p->started || p->nthreads <= 1 || p->in_many) return 0;
    p->in_many = 1;
    run_over(p, fn, ctx, (uint32_t)p->nthreads, (uint32_t)p->nthreads);
    p->in_many = 0;
    return p->nthreads;
}

size_t trine_pool_save(const TrinePool *p, void *buf, size_t cap)
{
    if (!p || !p->learn) return 0;
    return trine_learn_save(p->learn, (uint32_t)p->nthreads, (uint32_t)cpu_count(), buf, cap);
}

int trine_pool_load(TrinePool *p, const void *buf, size_t n)
{
    if (!p || p->nthreads <= 1) return -1;
    if (!p->learn) p->learn = trine_learn_new(p->cand, p->ncand);
    if (!p->learn) return -1;
    return trine_learn_load(p->learn, (uint32_t)p->nthreads, (uint32_t)cpu_count(), buf, n);
}

void trine_dispatch_report(const TrinePool *p, FILE *out)
{
    trine_learn_report(p && p->mode == TRINE_DISPATCH_LEARNED ? p->learn : NULL, out);
}

/* ---- the decision ------------------------------------------------------ */

void trine_dispatch(TrinePool *p, uint16_t kind, uint32_t quantity,
                    trine_work_fn fn, void *ctx, uint32_t items)
{
    /* in_many: the pool's threads are running trine_run_many's items, and this
     * verb is inside one of them -- it runs here, on that item's thread. */
    if (!p || !p->started || p->forced_serial > 0 || p->in_many) { fn(ctx, 0, items, 0); return; }
    if (p->mode == TRINE_DISPATCH_LEARNED && p->forced_serial == 0 && kind < TV__COUNT) {
        if (!p->learn) p->learn = trine_learn_new(p->cand, p->ncand);
        if (p->learn) { learned(p, kind, quantity, fn, ctx, items); return; }
    }
    calibrate_kind(p, kind);   /* only the kind being dispatched */

    uint32_t nw = 1;
    if (p->forced_serial < 0 || (kind < TV__COUNT && quantity >= p->thresh[kind])) {
        /* ALL workers, and this is a KNOWN INEFFICIENCY rather than an oversight. */
        nw = (uint32_t)p->nthreads;
        /* Never hand a worker nothing: a slice smaller than one item wastes a
         * barrier round trip on an empty range. */
        if (nw > items) nw = items;
    }
    run_over(p, fn, ctx, items, nw);
}
