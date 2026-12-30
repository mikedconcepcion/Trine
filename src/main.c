#include "trine_int.h"
#include "../host/stdhost.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#if defined(_WIN32)
#include <fcntl.h>
#include <io.h>
#include <windows.h>
#endif

/* The dump is a REPRODUCIBLE artefact: the same image must produce the same
 * bytes on every platform, or "deterministic execution" stops at the edge of
 * the process. Windows' text mode silently rewrites '\n' to "\r\n", so stdout
 * is put in binary mode and the tool emits LF everywhere.
 */
static void stdout_binary(void)
{
#if defined(_WIN32)
    (void)_setmode(_fileno(stdout), _O_BINARY);
    (void)_setmode(_fileno(stderr), _O_BINARY);  /* A guest's bytes, as an executable writes them */
    (void)_setmode(_fileno(stdin), _O_BINARY);   /* the host's READ is bytes too */
#endif
}

/* §11.6: one --grant word; a directory grant (§11.9) is collected in g_dirs[]. */
#define MAX_DIRS 16
static const char *g_dirs[MAX_DIRS];
static int g_dirrw[MAX_DIRS], g_ndirs;
static char g_dirbuf[MAX_DIRS][1024];
static int parse_grant(const char *s, unsigned *g, uint64_t *seed)
{
    if (strncmp(s, "dir:", 4) == 0 && s[4]) {   /* dir:PATH or dir:PATH:rw; a Windows PATH has ':' too */
        size_t n = strlen(s + 4);
        int rw = n > 3 && strcmp(s + 4 + n - 3, ":rw") == 0;
        if (rw) n -= 3;
        if (g_ndirs >= MAX_DIRS || n == 0 || n >= sizeof g_dirbuf[0]) return 1;
        memcpy(g_dirbuf[g_ndirs], s + 4, n);
        g_dirbuf[g_ndirs][n] = 0;
        g_dirs[g_ndirs] = g_dirbuf[g_ndirs];
        g_dirrw[g_ndirs++] = rw;
        return 0;
    }
    if (strcmp(s, "stdin") == 0) *g |= TSH_G_STDIN;
    else if (strcmp(s, "stdout") == 0) *g |= TSH_G_STDOUT;
    else if (strcmp(s, "stderr") == 0) *g |= TSH_G_STDERR;
    else if (strcmp(s, "clock") == 0) *g |= TSH_G_CLOCK;
    else if (strncmp(s, "random:", 7) == 0 && s[7]) {
        char *end;
        *seed = strtoull(s + 7, &end, 0);
        if (*end) return 1;
        *g |= TSH_G_RANDOM;
    }
    else return 1;
    return 0;
}

static int read_file(const char *path, uint8_t **out, size_t *len)
{
    FILE *f = fopen(path, "rb");
    if (!f) return 1;
    if (fseek(f, 0, SEEK_END)) { fclose(f); return 1; }
    long n = ftell(f);
    if (n < 0) { fclose(f); return 1; }
    rewind(f);
    uint8_t *buf = malloc((size_t)n + 1);
    if (!buf) { fclose(f); return 1; }
    size_t got = fread(buf, 1, (size_t)n, f);
    fclose(f);
    buf[got] = 0;
    *out = buf; *len = got;
    return 0;
}

static int cmd_asm(int argc, char **argv)
{
    const char *in = NULL, *out = NULL;
    for (int i = 0; i < argc; i++) {
        if (strcmp(argv[i], "-o") == 0 && i + 1 < argc) out = argv[++i];
        else if (!in) in = argv[i];
        else { fprintf(stderr, "trine asm: unexpected '%s'\n", argv[i]); return 1; }
    }
    if (!in || !out) {
        fprintf(stderr, "usage: trine asm <in.tasm> -o <out.tbin>\n"); return 1;
    }
    uint8_t *src; size_t slen;
    if (read_file(in, &src, &slen)) {
        fprintf(stderr, "trine asm: cannot read %s\n", in); return 1;
    }
    uint8_t *img; size_t ilen; char err[256];
    if (trine_assemble((const char *)src, slen, &img, &ilen, err, sizeof err)) {
        fprintf(stderr, "%s: %s\n", in, err); free(src); return 1;
    }
    free(src);
    FILE *f = fopen(out, "wb");
    if (!f) { fprintf(stderr, "trine asm: cannot write %s\n", out);
              free(img); return 1; }
    size_t wrote = fwrite(img, 1, ilen, f);
    int ferr = ferror(f) || fclose(f);
    free(img);
    if (wrote != ilen || ferr) {
        fprintf(stderr, "trine asm: short write to %s\n", out); return 1;
    }
    return 0;
}

/* `keep` (may be NULL) receives the image's bytes, for the run log's digest. */
static int load_or_die(const char *path, TrineImage **img, uint8_t **keep, size_t *keepn)
{
    uint8_t *bytes; size_t n;
    if (read_file(path, &bytes, &n)) {
        fprintf(stderr, "trine: cannot read %s\n", path); return 1;
    }
    char err[256];
    int rc = trine_image_load(img, bytes, n, err, sizeof err);
    if (keep && !rc) { *keep = bytes; *keepn = n; } else free(bytes);
    if (rc) { fprintf(stderr, "trine: %s rejected: %s\n", path, err); return 1; }
    return 0;
}

/* Wall time is taken around trine_run only — loading is not execution. */
static double now_sec(void)
{
#if defined(_WIN32)
    static LARGE_INTEGER f; static int init = 0;
    LARGE_INTEGER t;
    if (!init) { QueryPerformanceFrequency(&f); init = 1; }
    QueryPerformanceCounter(&t);
    return (double)t.QuadPart / (double)f.QuadPart;
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
#endif
}

/* `--replies a,b,c` makes the CLI a recorded host. Each `host K`
 * stop gets the next value in r0 and is resumed; when the list runs out the
 * run ends at that stop, inspectable. The CLI interprets no K: a recorded
 * reply replays the same bytes whatever was asked, which is what makes a
 * host conversation a test. */
static int parse_replies(const char *s, int64_t **out, int *n)
{
    int cap = 1;
    for (const char *p = s; *p; p++) cap += *p == ',';
    int64_t *v = malloc((size_t)cap * sizeof *v);
    if (!v) return 1;
    *n = 0;
    for (const char *p = s;;) {
        char *end;
        errno = 0;
        long long x = strtoll(p, &end, 0);
        if (end == p || errno || (*end && *end != ',')) { free(v); return 1; }
        v[(*n)++] = (int64_t)x;
        if (!*end) break;
        p = end + 1;
    }
    *out = v;
    return 0;
}

/* an option's number, whole, or the run does not start. Read as C reads
 * one with base 0 (0x10 is 16, 010 is 8), as --replies and the seed are; no sign, no blank, nothing after the
 * digits, nothing outside lo to hi. Before, `--max-steps abc` was 0, which is no budget at all. */
static int num_arg(const char *opt, const char *s, uint64_t lo, uint64_t hi, uint64_t *out)
{
#ifdef TRINE_CLI_CTL_NUM
    (void)opt; (void)lo; (void)hi;
    *out = strtoull(s, NULL, 0);
    return 0;
#else
    char *end = NULL;
    unsigned long long v = 0;
    errno = 0;
    if (*s >= '0' && *s <= '9') v = strtoull(s, &end, 0);
    if (!end || *end || errno || v < lo || v > hi) {
        fprintf(stderr, "trine run: %s wants a number from %llu to %llu, got '%s'\n", opt,
                (unsigned long long)lo, (unsigned long long)hi, s);
        return 1;
    }
    *out = v;
    return 0;
#endif
}

/* a tool that cannot write its whole output ends non-zero. 1 when what `cmd` printed to
 * standard output did not arrive. */
static int out_lost(const char *cmd)
{
#ifdef TRINE_CLI_CTL_OUT
    (void)cmd;
    return 0;
#else
    if (fflush(stdout) == 0 && !ferror(stdout)) return 0;
    fprintf(stderr, "trine %s: cannot write to standard output\n", cmd);
    return 1;
#endif
}

static int cmd_run(int argc, char **argv)
{
    const char *path = NULL; int dump = 0, timeit = 0; uint64_t max_steps = 0;
    TrineOptions vopt = TRINE_OPTIONS_INIT;   /* --depth */
    int repeat = 1, workers = 0, serial = 0, split = 0, showcal = 0, usejit = 0;
    int64_t *replies = NULL; int n_replies = 0;
    /* §11: the standard host answers only when asked for, so a bare `trine run`
     * stays the bare engine and a request stops the run. */
    int use_host = 0, pargc = 0; unsigned grants = 0; uint64_t seed = 0;
    const char *recf = NULL, *repf = NULL; char **pargv = NULL;
    const char *entry_name = NULL;    /* --entry NAME, an export */
    for (int i = 0; i < argc; i++) {
        if (strcmp(argv[i], "--") == 0) { pargv = argv + i + 1; pargc = argc - i - 1; use_host = 1; break; }
        else if (strcmp(argv[i], "--host") == 0) use_host = 1;
        else if (strcmp(argv[i], "--grant") == 0 && i + 1 < argc) {
            if (parse_grant(argv[++i], &grants, &seed)) {
                fprintf(stderr, "trine run: --grant wants stdin, stdout, stderr, clock, random:SEED or dir:PATH[:rw], "
                                "got '%s'\n", argv[i]);
                free(replies); return 1;
            }
            use_host = 1;
        }
        else if (strcmp(argv[i], "--record") == 0 && i + 1 < argc) { recf = argv[++i]; use_host = 1; }
        else if (strcmp(argv[i], "--replay") == 0 && i + 1 < argc) { repf = argv[++i]; use_host = 1; }
        else if (strcmp(argv[i], "--dump") == 0) dump = 1;
        else if (strcmp(argv[i], "--replies") == 0 && i + 1 < argc) {
            free(replies);
            if (parse_replies(argv[++i], &replies, &n_replies)) {
                fprintf(stderr, "trine run: --replies wants integers separated "
                                "by commas, got '%s'\n", argv[i]);
                return 1;
            }
        }
        else if (strcmp(argv[i], "--time") == 0) timeit = 1;
        else if (strcmp(argv[i], "--jit") == 0) usejit = 1;
        else if (strcmp(argv[i], "--serial") == 0) serial = 1;
        else if (strcmp(argv[i], "--split") == 0) split = 1;
        else if (strcmp(argv[i], "--calibrate") == 0) showcal = 1;
        else if (i + 1 < argc && (strcmp(argv[i], "--workers") == 0 || strcmp(argv[i], "--repeat") == 0 ||
                                  strcmp(argv[i], "--max-steps") == 0 || strcmp(argv[i], "--depth") == 0)) {
            const char *o = argv[i] + 2;
            uint64_t v, lo = *o == 'r' || *o == 'd', hi = *o == 'w' ? 4096 : *o == 'r' ? 1000000 :
                                                           *o == 'd' ? TRINE_MAX_DEPTH : UINT64_MAX;
            if (num_arg(argv[i], argv[i + 1], lo, hi, &v)) { free(replies); return 1; }
            if (*o == 'w') workers = (int)v;
            else if (*o == 'r') repeat = (int)v;
            else if (*o == 'd') vopt.depth = (uint32_t)v;
            else max_steps = v;
            i++;
        }
        else if (strcmp(argv[i], "--entry") == 0 && i + 1 < argc) entry_name = argv[++i];
        else if (!path) path = argv[i];
        else { fprintf(stderr, "trine run: unexpected '%s'\n", argv[i]); return 1; }
    }
    if (!path) { fprintf(stderr, "usage: trine run <img> [--dump] [--time] "
                                 "[--repeat N] [--max-steps N] [--depth N]\n"
                                 "           [--workers N] [--serial | --split] "
                                 "[--calibrate] [--jit] [--replies a,b,...]\n"
                                 "           [--entry NAME] [--grant G] [--record F] [--replay F] [-- ARGS]\n");
                 free(replies); return 1; }
    if (repeat < 1) repeat = 1;
    if (serial && split) {
        fprintf(stderr, "trine run: --serial and --split are two answers to one question\n");
        free(replies); return 1;
    }
    if (use_host && replies) {
        fprintf(stderr, "trine run: --replies is a test host; it cannot be combined with the standard host\n");
        free(replies); return 1;
    }
    uint8_t *replay_buf = NULL; size_t replay_len = 0;
    if (repf && read_file(repf, &replay_buf, &replay_len)) {
        fprintf(stderr, "trine run: cannot read '%s'\n", repf);
        return 1;
    }
    TrineImage *img = NULL;
    uint8_t *img_bytes = NULL; size_t img_len = 0;
    if (load_or_die(path, &img, &img_bytes, &img_len)) { free(replies); free(replay_buf); return 1; }
    uint32_t entry = trine_image_entry(img);
    if (entry_name && trine_image_lookup(img, entry_name, &entry)) {
        fprintf(stderr, "trine run: the image exports no '%s'\n", entry_name);
        trine_image_free(img); free(img_bytes); free(replies); free(replay_buf); return 1;
    }

    /* The pool outlives every run, which is the point: workers are created once and parked on a barrier. */
    TrineJit *jit = usejit ? trine_jit_build(img) : NULL;
    /* NULL means the target has no code generator. A handle whose `available`
     * is 0 means the image simply held no native-able region — which is normal
     * for a program that is all traps and calls, and must not print a warning
     * saying the platform is at fault. */
    if (usejit && !jit)
        fprintf(stderr, "trine: no code generator on this target; "
                        "running interpreted\n");

    TrinePool *pool = trine_pool_create(workers);
    if (pool && serial) trine_pool_force_serial(pool, 1);
    /* A result may not depend on the strategy; the determinism gates run both. */
    if (pool && split) trine_pool_force_serial(pool, -1);
    if (pool && showcal) trine_calibration_report(pool, stderr);

    TrineVM *vm = NULL;
    int trap;
    double best = 1e300;
    TrineStdHost *sh = NULL;
    int diverged = 0;
    for (int i = 0; i < repeat; i++) {
        if (use_host) {                /* a fresh host per run: its log is that run's */
            trine_stdhost_free(sh);
            sh = trine_stdhost_new();
            if (!sh) { fprintf(stderr, "trine run: out of memory\n"); return 1; }
            trine_stdhost_grant(sh, grants, seed);
            for (int d = 0; d < g_ndirs; d++)
                if (trine_stdhost_grant_dir(sh, g_dirs[d], g_dirrw[d]) < 0) {
                    fprintf(stderr, "trine run: --grant dir: '%s' is not a directory\n", g_dirs[d]);
                    trine_stdhost_free(sh); free(replay_buf); trine_image_free(img); free(img_bytes); return 1;
                }
            trine_stdhost_args(sh, pargc, pargv);
            trine_stdhost_image(sh, img_bytes, img_len);      /* §11.7: the log names it */
            if (replay_buf && trine_stdhost_replay(sh, replay_buf, replay_len)) {
                fprintf(stderr, "trine run: '%s': %s\n", repf, trine_stdhost_error(sh));
                trine_stdhost_free(sh); free(replay_buf); trine_image_free(img); free(img_bytes); return 1;
            }
        }
        double t0 = now_sec();
        trine_vm_free(vm);            /* each repeat starts from a fresh VM */
        trap = trine_vm_new(&vm, img, pool, jit, &vopt);
        if (trap) {
            fprintf(stderr, "trine: cannot create the VM: %s\n",
                    trap == TRAP_ALLOC ? "out of memory" : "refused");
            trine_stdhost_free(sh); free(replay_buf); trine_image_free(img); free(img_bytes); return 1;
        }
        trap = trine_vm_call(vm, entry, max_steps);
        for (int k = 0; trap == TRAP_HOST && k < n_replies; k++) {
            trine_vm_set_reg(vm, 0, replies[k]);      /* --max-steps is per entry, as in the API */
            trap = trine_vm_resume(vm, max_steps);
        }
        while (sh && trap == TRAP_HOST) {
            int rc = trine_stdhost_answer(sh, vm);
            if (rc == 1) break;        /* an embedder's number (>= 4096): nobody here answers it */
            if (rc < 0) { fprintf(stderr, "trine: %s\n", trine_stdhost_error(sh)); diverged = 1; break; }
            trap = trine_vm_resume(vm, max_steps);
        }
        double el = now_sec() - t0;
        if (el < best) best = el;
    }
    if (timeit && jit) {
        uint32_t rg; size_t by;
        trine_jit_stats(jit, &rg, &by);
        fprintf(stderr, "jit %u regions, %zu bytes\n", rg, by);
#ifdef TRINE_JIT_PROFILE
        {
            const TrineJitProfile *P = &trine_jit_prof;
            uint64_t in = 0;
            for (int k = 0; k < 256; k++) in += P->interp[k];
            fprintf(stderr, "prof steps native %llu  interpreted %llu (%.1f%%)  entries %llu, %llu retired nothing\n",
                    (unsigned long long)P->native, (unsigned long long)in,
                    (P->native + in) ? 100.0 * (double)in / (double)(P->native + in) : 0.0,
                    (unsigned long long)P->entries, (unsigned long long)P->empty);
            for (int pass = 0; pass < 2; pass++) {
                const uint64_t *h = pass ? P->exit_op : P->interp;
                int shown[256] = {0};
                fprintf(stderr, "prof %s:", pass ? "native code hands back at" : "interpreted, by op");
                for (int n = 0; n < 10; n++) {
                    int top = -1;
                    for (int k = 0; k < 256; k++)
                        if (!shown[k] && h[k] && (top < 0 || h[k] > h[top])) top = k;
                    if (top < 0) break;
                    shown[top] = 1;
                    fprintf(stderr, "  %s %llu", trine_ops[top].name ? trine_ops[top].name : "?",
                            (unsigned long long)h[top]);
                }
                fprintf(stderr, "\n");
            }
        }
#endif
    }
    if (timeit)
        fprintf(stderr, "time %.6fs  steps %llu  %.3f ns/step\n", best,
                (unsigned long long)trine_vm_steps(vm),
                trine_vm_steps(vm) ? best * 1e9 / (double)trine_vm_steps(vm) : 0.0);

    int lost = 0;                       /* the dump or the record did not arrive */
    if (dump) {
        clearerr(stdout);               /* what the guest could not write there was answered to the guest */
        printf("trap %d %s\n", trap, trine_trap_name(trap));
        if (trap == TRAP_USER || trap == TRAP_HOST)
            printf("code %lld\n", (long long)trine_vm_trap_arg(vm));
        printf("pc %u\n", trine_vm_pc(vm));
        printf("steps %llu\n", (unsigned long long)trine_vm_steps(vm));
        for (int i = 0; i < TRINE_NREG; i++)
            if (trine_vm_reg(vm, i)) printf("r%d %lld\n", i, (long long)trine_vm_reg(vm, i));
        lost = out_lost("run");
    } else if (trap != TRAP_NONE) {
        fprintf(stderr, "trine: trap %d (%s) at pc %u\n",
                trap, trine_trap_name(trap), trine_vm_pc(vm));
    }
    trine_vm_free(vm);
    trine_pool_destroy(pool);
    trine_jit_free(jit);
    trine_image_free(img);
    free(img_bytes);
    free(replies);
    if (sh && recf) {                  /* §11.7: save the run, replayable with --replay */
        size_t n; const uint8_t *log = trine_stdhost_log(sh, &n);
        FILE *f = fopen(recf, "wb");
        int bad = !f || fwrite(log, 1, n, f) != n;
        if (f && fclose(f)) bad = 1;
        if (bad) {
            fprintf(stderr, "trine run: cannot write '%s'\n", recf);
#ifndef TRINE_CLI_CTL_OUT
            lost = 1;
#endif
        }
    }
    trine_stdhost_free(sh);
    free(replay_buf);
    if (diverged) return 3;
    return trap != TRAP_NONE ? 2 : lost;
}

static int cmd_dis(int argc, char **argv)
{
    if (argc != 1) { fprintf(stderr, "usage: trine dis <img>\n"); return 1; }
    TrineImage *img = NULL;
    if (load_or_die(argv[0], &img, NULL, NULL)) return 1;

    printf("; %u words, %u constants, entry %u\n",
           img->n_code, img->n_consts, img->entry);
    for (uint32_t i = 0, pc; i < trine_image_exports(img); i++) {
        const char *name = trine_image_export(img, i, &pc);
        printf("; export %s = %u\n", name, pc);
    }
    for (uint32_t i = 0; i < img->n_consts; i++)
        printf("; const[%u] = %lld\n", i, (long long)img->consts[i]);
    for (uint32_t i = 0; i < img->n_code; i++) {
        uint32_t w = img->code[i];
        const TrineOpInfo *oi = &trine_ops[T_OP(w)];
        printf("%6u: %08x  %-5s", i, w, oi->name ? oi->name : "?");
        switch (oi->form) {
        case F_NONE: break;
        case F_RR:   printf(" r%u, r%u", T_A(w), T_B(w)); break;
        case F_RRR:  printf(" r%u, r%u, r%u", T_A(w), T_B(w), T_C(w)); break;
        case F_RI:   printf(" r%u, %lld", T_A(w), (long long)t_s18(w)); break;
        case F_RRI:  printf(" r%u, r%u, %lld", T_A(w), T_B(w),
                            (long long)t_s12(w)); break;
        case F_TARGET:  printf(" %u", t_target(w, i)); break;
        case F_RTARGET: printf(" r%u, %u", T_A(w), t_target(w, i)); break;
        case F_CONST:   printf(" r%u, const[%u] = %lld", T_A(w), T_U18(w),
                               (long long)img->consts[T_U18(w)]); break;
        case F_IMM:     printf(" %u", T_U18(w)); break;
        case F_DATA:    printf(" r%u, data[%u]", T_A(w), T_U18(w)); break;
        default: break;
        }
        putchar('\n');
    }
    trine_image_free(img);
    return 0;
}

/* every request the image can make, read from its
 * code, and the grants that can answer each. Asked before a run, so an operator
 * grants what a program needs and sees what it could ask for. */
static int cmd_reach(int argc, char **argv)
{
    if (argc != 1) { fprintf(stderr, "usage: trine reach <img>\n"); return 1; }
    TrineImage *img = NULL;
    if (load_or_die(argv[0], &img, NULL, NULL)) return 1;
    uint32_t total = 0, kinds = 0, n, k;
    for (k = trine_image_host_next(img, 0, &n); k != TRINE_NO_HOST; k = trine_image_host_next(img, k + 1, &n)) {
        total += n; kinds++;
    }
    if (!total) printf("; no host instructions: this program can make no host request\n");
    else printf("; %u host instruction%s naming %u request number%s\n", total, total == 1 ? "" : "s",
                kinds, kinds == 1 ? "" : "s");
    for (k = trine_image_host_next(img, 0, &n); k != TRINE_NO_HOST; k = trine_image_host_next(img, k + 1, &n)) {
        const char *needs, *name = trine_stdhost_service(k, &needs);
        if (k >= TSH_K_PRIVATE) { name = "embedder"; needs = "-"; }
        else if (!name) name = "unassigned";
        printf("host %u %s sites %u needs %s\n", k, name, n, needs);
    }
    trine_image_free(img);
    return 0;
}

/* What this build can actually do, on stdout, one `key value` per line.
 *
 * Exists because CI found the JIT suite reporting 69 passes on a target with no
 * code generator: --jit was accepted, the engine fell back to the interpreter,
 * and the suite re-ran the interpreted configuration under a JIT label. A
 * configuration that silently degrades to a weaker one and still reports
 * success is worse than one that fails, so the harness must be able to ask. */
static int cmd_caps(void)
{
    printf("jit %s\n", trine_jit_supported() ? "yes" : "no");
    /* Floats are optional and OFF by default, so "which engine am I
     * holding" is a question a harness must be able to ASK rather than
     * infer from a load failure. Same reason the jit line exists. */
#ifdef TRINE_FLOAT
    printf("float yes\n");
#else
    printf("float no\n");
#endif
    /* Reported for the same reason, plus one specific to Phase I: the float
     * reduction claims its answer is independent of the vector width, and
     * tests/floatwidth.sh checks that by diffing a SIMD build against a
     * no-SIMD one. If it could not ask which kernel each binary holds, it
     * could compare two identical engines and pass vacuously -- the failure
     * mode the JIT column already taught this suite once. */
    printf("simd %s\n", trine_simd_available() ? "yes" : "no");
    return 0;
}

int main(int argc, char **argv)
{
#ifdef TRINE_SAN_CTL_HEAP   /* CONTROL ONLY: a byte past a block; the address sanitizer stops it */
    { volatile char *over = malloc(8); over[8] = 1; free((void *)over); }
#endif
#ifdef TRINE_SAN_CTL_UB     /* CONTROL ONLY: a signed overflow; the UB sanitizer stops it */
    { volatile int top = 0x7fffffff; top = top + 1; }
#endif
    stdout_binary();
    int help = argc >= 2 && (strcmp(argv[1], "help") == 0 || strcmp(argv[1], "--help") == 0 ||
                             strcmp(argv[1], "-h") == 0);
    if (argc < 2 || help) {
        fprintf(help ? stdout : stderr,
            "trine " TRINE_RELEASE " -- a safe assembly language and the machine that runs it\n"
            "usage:\n"
            "  trine asm <in.tasm> -o <out.tbin>   assemble (docs/SYNTAX.md)\n"
            "  trine run <img> [--dump] [--jit] [--max-steps N] [--depth N] [--replies a,b,...]\n"
            "            [--workers N] [--serial | --split] [--time] [--repeat N] [--calibrate]\n"
            "            [--host] [--grant stdin|stdout|stderr|clock|random:SEED|dir:PATH[:rw]]...\n"
            "            [--record LOG] [--replay LOG] [-- program arguments]\n"
            "  trine dis <img>                      disassemble\n"
            "  trine reach <img>                    the host requests it can make, and their grants\n"
            "  trine caps                           what this engine has (jit, float, simd)\n"
            "  trine version                        the release\n");
        return help ? 0 : 1;
    }
    if (strcmp(argv[1], "version") == 0 || strcmp(argv[1], "--version") == 0) {
        printf("trine %s (image format %u)\n", TRINE_RELEASE, (unsigned)TRINE_IMAGE_VERSION);
        return out_lost("version");
    }
    int rc = -1;
    if (strcmp(argv[1], "caps") == 0) rc = cmd_caps();
    else if (strcmp(argv[1], "dis") == 0) rc = cmd_dis(argc - 2, argv + 2);
    else if (strcmp(argv[1], "reach") == 0) rc = cmd_reach(argc - 2, argv + 2);
    if (rc >= 0) return out_lost(argv[1]) && rc == 0 ? 1 : rc;
    if (strcmp(argv[1], "asm") == 0) return cmd_asm(argc - 2, argv + 2);
    if (strcmp(argv[1], "run") == 0) return cmd_run(argc - 2, argv + 2);
    fprintf(stderr, "trine: unknown command '%s'\n", argv[1]);
    return 1;
}
