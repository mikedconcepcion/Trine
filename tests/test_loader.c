/* Loader/validator attack suite.
 *
 * The loader takes a byte buffer precisely so this file can hand it images no
 * assembler would ever emit. */
#include "../src/trine_int.h"
#include "../host/stdhost.h"
#include <stdio.h>
#if defined(_WIN32)
#include <direct.h>
#else
#include <sys/stat.h>
#include <unistd.h>
#endif
#include <stdlib.h>
#include <string.h>

static int fails = 0, checks = 0;

static void wr32(uint8_t *p, uint32_t v)
{ p[0]=(uint8_t)v; p[1]=(uint8_t)(v>>8); p[2]=(uint8_t)(v>>16); p[3]=(uint8_t)(v>>24); }
static void wr16(uint8_t *p, uint16_t v)
{ p[0]=(uint8_t)v; p[1]=(uint8_t)(v>>8); }
static void wr64(uint8_t *p, int64_t sv)
{ uint64_t v=(uint64_t)sv; for (int i=0;i<8;i++) p[i]=(uint8_t)(v>>(8*i)); }

/* build a well-formed image; caller may then corrupt it */
static uint8_t *mk(const uint32_t *code, uint32_t n_code,
                   const int64_t *cst, uint32_t n_cst,
                   uint32_t entry, size_t *out_len)
{
    size_t n = TRINE_HDR_BYTES + (size_t)n_code * 4 + (size_t)n_cst * 8;
    uint8_t *b = calloc(1, n ? n : 1);
    wr32(b + 0, TRINE_MAGIC);
    wr16(b + 4, TRINE_IMAGE_VERSION);
    wr16(b + 6, 0);
    wr32(b + 8, n_code);
    wr32(b + 12, n_cst);
    wr32(b + 16, 0);
    wr32(b + 20, entry);
    wr32(b + 24, 65536);      /* n_mem      */
    /* 28 n_items, 32 n_funcs, 36 reserved: zero (calloc) -- v3 */
    for (uint32_t i = 0; i < n_code; i++)
        wr32(b + TRINE_HDR_BYTES + i * 4, code[i]);
    for (uint32_t i = 0; i < n_cst; i++)
        wr64(b + TRINE_HDR_BYTES + (size_t)n_code * 4 + i * 8, cst[i]);
    *out_len = n;
    return b;
}

/* an image with a function table and data items. */
static uint8_t *mk3(const uint32_t *code, uint32_t n_code, const uint32_t *fn,
                    uint32_t n_fn, const uint32_t *isz, uint32_t n_it,
                    uint32_t n_data, uint32_t n_mem, size_t *out_len)
{
    size_t n = TRINE_HDR_BYTES + (size_t)n_code * 4 + (size_t)n_fn * 4
             + (size_t)n_it * 4 + n_data;
    uint8_t *b = calloc(1, n);
    wr32(b + 0, TRINE_MAGIC); wr16(b + 4, TRINE_IMAGE_VERSION); wr16(b + 6, 0);
    wr32(b + 8, n_code); wr32(b + 12, 0); wr32(b + 16, n_data); wr32(b + 20, 0);
    wr32(b + 24, n_mem); wr32(b + 28, n_it); wr32(b + 32, n_fn); wr32(b + 36, 0);
    uint8_t *q = b + TRINE_HDR_BYTES;
    for (uint32_t i = 0; i < n_code; i++) { wr32(q, code[i]); q += 4; }
    for (uint32_t i = 0; i < n_fn; i++)   { wr32(q, fn[i]);   q += 4; }
    for (uint32_t i = 0; i < n_it; i++)   { wr32(q, isz[i]);  q += 4; }
    for (uint32_t i = 0; i < n_data; i++) q[i] = (uint8_t)(i + 1);
    *out_len = n;
    return b;
}

static void expect(const char *what, const uint8_t *b, size_t n, int want_ok)
{
    TrineImage *img = NULL; char err[256];
    int rc = trine_image_load(&img, b, n, err, sizeof err);
    int got_ok = (rc == 0);
    checks++;
    if (got_ok != want_ok) {
        fails++;
        printf("  FAIL  %-46s expected %s, got %s%s%s\n", what,
               want_ok ? "ACCEPT" : "REJECT", got_ok ? "ACCEPT" : "REJECT",
               got_ok ? "" : " — ", got_ok ? "" : err);
    } else {
        printf("  ok    %-46s %s%s%s\n", what,
               want_ok ? "accepted" : "rejected",
               want_ok ? "" : ": ", want_ok ? "" : err);
    }
    if (got_ok) trine_image_free(img);
}

/* ---- host requests through the embedding API ----
 * Not a loader property, but this is the suite that links the engine and
 * builds images by hand, and resume's refusals are reachable only from C.
 * Every expected value is counted by hand from the listed code. */
static void check(const char *what, int ok)
{
    checks++;
    if (!ok) fails++;
    printf("  %s  %s\n", ok ? "ok  " : "FAIL", what);
}

static int run_new(TrineVM **vm, const TrineImage *img, uint64_t steps, TrinePool *pool)
{
    int t = trine_vm_new(vm, img, pool, NULL, NULL);
    return t ? t : trine_vm_call(*vm, trine_image_entry(img), steps);
}

static int open_prog(TrineImage **img, TrineVM **vm, const uint32_t *code,
                     uint32_t n_code)
{
    size_t n; char err[256];
    uint8_t *b = mk(code, n_code, NULL, 0, 0, &n);
    int rc = trine_image_load(img, b, n, err, sizeof err);
    free(b);
    if (rc) { checks++; fails++; printf("  FAIL  load: %s\n", err); return 1; }
    if (trine_vm_new(vm, *img, NULL, NULL, NULL)) { trine_image_free(*img); return 1; }
    return 0;
}

static void host_resume_checks(void)
{
    TrineImage *img = NULL; TrineVM *vm = NULL; int t;
    printf("\nhost requests (embedding API)\n");

    /* 0 li r1,7 | 1 host 42 | 2 li r2,9 | 3 halt */
    uint32_t a[] = { t_enc_ri(OP_LI, 1, 7), t_enc_ri(OP_HOST, 0, 42),
                     t_enc_ri(OP_LI, 2, 9), (uint32_t)OP_HALT };
    if (open_prog(&img, &vm, a, 4) == 0) {
        t = trine_vm_call(vm, 0, 0);
        check("host stops: trap host, code 42, pc 1, 2 steps",
              t == TRAP_HOST && trine_vm_trap_arg(vm) == 42 && trine_vm_pc(vm) == 1 &&
              trine_vm_steps(vm) == 2 && trine_vm_reg(vm, 1) == 7 && trine_vm_reg(vm, 2) == 0);
        vm->trap_pc = 0;                         /* a host that forges the pc */
        t = trine_vm_resume(vm, 0);
        check("resume at a forged pc (not a host) is refused",
              t == TRINE_REFUSED && trine_vm_steps(vm) == 2 && trine_vm_reg(vm, 2) == 0);
        vm->trap_pc = 1;
        t = trine_vm_resume(vm, 0);
        check("resume continues after host; steps accumulate to 4",
              t == TRAP_NONE && trine_vm_pc(vm) == 3 && trine_vm_steps(vm) == 4 && trine_vm_reg(vm, 2) == 9);
        t = trine_vm_resume(vm, 0);
        check("resume after halt is refused and changes nothing",
              t == TRINE_REFUSED && trine_vm_trap(vm) == TRAP_NONE && trine_vm_pc(vm) == 3 &&
              trine_vm_steps(vm) == 4);
        trine_vm_free(vm); vm = NULL;
        if (trine_vm_new(&vm, img, NULL, NULL, NULL) == 0) {
            t = trine_vm_resume(vm, 0);
            check("resume of a fresh VM is refused", t == TRINE_REFUSED);
            trine_vm_free(vm);
        }
        trine_image_free(img);
    }

    /* 0 trap 5 | 1 halt */
    uint32_t u[] = { t_enc_ri(OP_TRAP, 0, 5), (uint32_t)OP_HALT };
    if (open_prog(&img, &vm, u, 2) == 0) {
        t = trine_vm_resume(vm, 0);
        check("resume of a VM that never ran is refused", t == TRINE_REFUSED);
        t = trine_vm_call(vm, 0, 0);
        t = trine_vm_resume(vm, 0);
        check("resume after a user trap is refused; the trap stays",
              t == TRINE_REFUSED && trine_vm_trap(vm) == TRAP_USER &&
              trine_vm_trap_arg(vm) == 5 && trine_vm_pc(vm) == 0 && trine_vm_steps(vm) == 1);
        trine_vm_free(vm);
        trine_image_free(img);
    }

    /* 0 call 2 | 1 halt | 2 host 1 | 3 ret */
    uint32_t c[] = { t_enc_ri(OP_CALL, 0, 2), (uint32_t)OP_HALT,
                     t_enc_ri(OP_HOST, 0, 1), (uint32_t)OP_RET };
    if (open_prog(&img, &vm, c, 4) == 0) {
        t = trine_vm_call(vm, 0, 0);
        int first = t == TRAP_HOST && vm->csp == 1 && trine_vm_pc(vm) == 2;
        t = trine_vm_call(vm, 0, 0);     /* abandon the request */
        check("a new call after a host stop starts a fresh call stack",
              first && t == TRAP_HOST && vm->csp == 1 && trine_vm_steps(vm) == 4);
        t = trine_vm_resume(vm, 0);
        check("resume inside a call: ret finds its caller (6 steps)",
              t == TRAP_NONE && vm->csp == 0 && trine_vm_pc(vm) == 1 && trine_vm_steps(vm) == 6);
        trine_vm_free(vm);
        trine_image_free(img);
    }
}

/* ---- two thread pools in one process ----
 * The pools shared one file-static array of worker arguments, so creating a
 * second pool hijacked the first pool's threads and the first pool's next
 * parallel dispatch deadlocked. Run from the repository root (run.sh does). */
static void two_pools_check(void)
{
    printf("\ntwo thread pools (embedding API)\n");
    FILE *f = fopen("tests/conformance/scan_det.tasm", "rb");
    if (!f) { checks++; fails++; printf("  FAIL  cannot open tests/conformance/scan_det.tasm\n"); return; }
    static char src[1 << 16];
    size_t n = fread(src, 1, sizeof src - 1, f);
    fclose(f);
    src[n] = 0;
    uint8_t *b; size_t nb; char err[256]; TrineImage *img = NULL;
    if (trine_assemble(src, n, &b, &nb, err, sizeof err) || trine_image_load(&img, b, nb, err, sizeof err)) {
        checks++; fails++; printf("  FAIL  scan_det: %s\n", err); return;
    }
    TrinePool *pa = trine_pool_create(4), *pb = trine_pool_create(4);
    /* Forced parallel (-1), whatever calibration says. The first version of
     * this test relied on 262,144 rows being past the SCAN threshold, and on a
     * CI runner the calibrated threshold was 277,923: the scan ran serially and
     * the workers, the thing under test, never moved. */
    trine_pool_force_serial(pa, -1);
    trine_pool_force_serial(pb, -1);
    TrineVM *va = NULL, *vb = NULL;
    int ta = run_new(&va, img, 0, pa);     /* the FIRST pool: it hung */
    int tb = run_new(&vb, img, 0, pb);
    if (!va || !vb) { checks++; fails++; printf("  FAIL  two pools: no VM\n"); return; }
    check("a pool made before another still runs parallel work, same result",
          ta == TRAP_NONE && tb == TRAP_NONE && trine_vm_steps(va) == trine_vm_steps(vb) &&
          memcmp(va->R, vb->R, sizeof va->R) == 0);
    check("both pools have 4 threads and were forced parallel",
          trine_pool_threads(pa) == 4 && trine_pool_threads(pb) == 4);
    trine_vm_free(va); trine_vm_free(vb);
    trine_pool_destroy(pa); trine_pool_destroy(pb);
    trine_image_free(img); free(b);
}

/* ---- the standard host records, and a replay reproduces ----
 * SPEC §11.7: a live run is recorded; replaying its log with NO grants
 * gives identical registers and steps (the clock value included); a different
 * program, a log that runs out, and a truncated log are refused. */
static int stdhost_run(const char *src, TrineStdHost *h, TrineVM **vmp, int *ans)
{
    uint8_t *b; size_t nb; char err[256]; TrineImage *img = NULL;
    *vmp = NULL; *ans = 0;
    if (trine_assemble(src, strlen(src), &b, &nb, err, sizeof err) ||
        trine_image_load(&img, b, nb, err, sizeof err)) { printf("  FAIL  asm: %s\n", err); exit(1); }
    free(b);
    if (trine_vm_new(vmp, img, NULL, NULL, NULL)) { printf("  FAIL  no VM\n"); exit(1); }
    TrineVM *vm = *vmp;
    int t = trine_vm_call(vm, trine_image_entry(img), 0);
    while (t == TRAP_HOST && (*ans = trine_stdhost_answer(h, vm)) == 0)
        t = trine_vm_resume(vm, 0);
    return t;
}

/* A VM from stdhost_run, and the image it borrows. */
static void vm_done(TrineVM *vm)
{
    if (!vm) return;
    TrineImage *img = (TrineImage *)vm->img;
    trine_vm_free(vm);
    trine_image_free(img);
}

static void stdhost_checks(void)
{
    static const char *prog =
        ".data buf\n        .zero 8\n"
        "        host 6\n        mov r10, r0\n"           /* RANDOM */
        "        host 3\n        mov r11, r0\n"           /* ARGC   */
        "        li r1, 0\n        ldd r2, buf\n        li r3, 8\n"
        "        host 4\n        ld.64 r12, r2, 0\n"      /* ARG 0  */
        "        li r1, 0\n        host 5\n        mov r13, r0\n"   /* CLOCK */
        "        li r2, 0\n        halt\n";
    static const char *other = "        host 3\n        halt\n";
    static const char *longer =
        ".data buf\n        .zero 8\n"
        "        host 6\n        host 3\n        li r1, 0\n        ldd r2, buf\n        li r3, 8\n"
        "        host 4\n        li r1, 0\n        host 5\n        host 6\n        halt\n";
    static char *args[] = { (char *)"xyz" };
    printf("\nthe standard host: record and replay (embedding API)\n");
    TrineVM *live = NULL, *rep = NULL; int ans;
    TrineStdHost *h = trine_stdhost_new();
    trine_stdhost_grant(h, TSH_G_RANDOM | TSH_G_CLOCK, 42);
    trine_stdhost_args(h, 1, args);
    int tl = stdhost_run(prog, h, &live, &ans);
    size_t n; const uint8_t *lg = trine_stdhost_log(h, &n);
    uint8_t *log = malloc(n); memcpy(log, lg, n);
    check("a live run: random, argc 1, \"xyz\", a clock reading",
          tl == TRAP_NONE && trine_vm_reg(live, 10) == 6839728766377637706LL && trine_vm_reg(live, 11) == 1 &&
          trine_vm_reg(live, 12) == 0x7a7978 && trine_vm_reg(live, 13) > 0);
    TrineStdHost *r = trine_stdhost_new();           /* no grants at all */
    check("a complete log is accepted for replay", trine_stdhost_replay(r, log, n) == 0);
    int tr = stdhost_run(prog, r, &rep, &ans);
    check("the replay reproduces registers and steps, the clock included",
          tr == TRAP_NONE && ans == 0 && trine_vm_steps(rep) == trine_vm_steps(live) &&
          memcmp(rep->R, live->R, sizeof rep->R) == 0);
    trine_stdhost_free(r); vm_done(rep);
    r = trine_stdhost_new(); trine_stdhost_replay(r, log, n);
    tr = stdhost_run(other, r, &rep, &ans);
    check("a different program diverges at request 1, VM left at the stop",
          tr == TRAP_HOST && ans == -1 && strstr(trine_stdhost_error(r), "request 1") != NULL);
    trine_stdhost_free(r); vm_done(rep);
    r = trine_stdhost_new(); trine_stdhost_replay(r, log, n);
    tr = stdhost_run(longer, r, &rep, &ans);
    check("a request past the end of the log is refused (request 5)",
          tr == TRAP_HOST && ans == -1 && strstr(trine_stdhost_error(r), "request 5") != NULL);
    trine_stdhost_free(r); vm_done(rep);
    log[12] |= 1;                                      /* the truncated flag */
    r = trine_stdhost_new();
    check("a truncated log is refused", trine_stdhost_replay(r, log, n) == -1);
    trine_stdhost_free(r);
    free(log); trine_stdhost_free(h); vm_done(live);
}

/* ---- files in a granted directory (SPEC §11.9) ---- */
#define RW_DIR "build/hostfs_rw"

/* used by the link and junction checks */
static int64_t open_once(const char *rel, int mode, int rw)
{
    char src[512];
    snprintf(src, sizeof src,
             ".data p\n        .ascii \"%s\"\n        li r1, 3\n        ldd r2, p\n        li r3, %d\n"
             "        li r4, %d\n        host 7\n        li r2, 0\n        halt\n", rel, (int)strlen(rel), mode);
    TrineStdHost *h = trine_stdhost_new();
    trine_stdhost_grant_dir(h, RW_DIR, rw);
    TrineVM *vm = NULL; int ans;
    stdhost_run(src, h, &vm, &ans);
    int64_t r0 = trine_vm_reg(vm, 0);
    trine_stdhost_free(h); vm_done(vm);
    return r0;
}

static void files_checks(void)
{
    static const char *wr =
        ".data path\n        .ascii \"out.txt\"\n.data msg\n        .ascii \"data\"\n.data buf\n        .zero 8\n"
        "        li r1, 3\n        ldd r2, path\n        li r3, 7\n        li r4, 1\n        host 7\n"
        "        mov r1, r0\n        ldd r2, msg\n        li r3, 4\n        host 2\n        mov r10, r0\n"
        "        host 8\n        li r1, 3\n        ldd r2, path\n        li r3, 7\n        li r4, 0\n"
        "        host 7\n        mov r1, r0\n        host 9\n        mov r11, r0\n        ldd r2, buf\n"
        "        li r3, 8\n        host 1\n        ld.32 r12, r2, 0\n        host 8\n        li r2, 0\n        halt\n";
    static const char *rd =
        ".data path\n        .ascii \"%s\"\n.data buf\n        .zero 8\n"
        "        li r1, 3\n        ldd r2, path\n        li r3, 7\n        li r4, 0\n        host 7\n"
        "        mov r1, r0\n        ldd r2, buf\n        li r3, 8\n        host 1\n        ld.32 r12, r2, 0\n"
        "        host 8\n        li r2, 0\n        halt\n";
    printf("\nthe standard host: files in a granted directory (embedding API)\n");
#if defined(_WIN32)
    _mkdir("build"); _mkdir(RW_DIR);
#else
    mkdir("build", 0777); mkdir(RW_DIR, 0777);
#endif
    remove(RW_DIR "/out.txt");
    TrineStdHost *h = trine_stdhost_new();
    check("a read-write directory grant takes handle 3", trine_stdhost_grant_dir(h, RW_DIR, 1) == 3);
    TrineVM *vm = NULL; int ans;
    int t = stdhost_run(wr, h, &vm, &ans);
    FILE *f = fopen(RW_DIR "/out.txt", "rb");
    char got[8] = {0};
    size_t gn = f ? fread(got, 1, sizeof got, f) : 0;
    if (f) fclose(f);
    check("write a file, read it back: 4 bytes, size 4, \"data\"",
          t == TRAP_NONE && trine_vm_reg(vm, 10) == 4 && trine_vm_reg(vm, 11) == 4 && trine_vm_reg(vm, 12) == 1635017060 &&
          gn == 4 && memcmp(got, "data", 4) == 0);
    trine_stdhost_free(h); vm_done(vm);

    char src[1024];
    snprintf(src, sizeof src, rd, "out.txt");
    h = trine_stdhost_new();
    trine_stdhost_grant_dir(h, RW_DIR, 0);
    TrineVM *live = NULL; t = stdhost_run(src, h, &live, &ans);
    size_t n; const uint8_t *lg = trine_stdhost_log(h, &n);
    uint8_t *log = malloc(n); memcpy(log, lg, n);
    trine_stdhost_free(h);
    remove(RW_DIR "/out.txt");                          /* the replay must not need it */
    TrineStdHost *r = trine_stdhost_new();
    trine_stdhost_replay(r, log, n);
    TrineVM *rep = NULL; int tr = stdhost_run(src, r, &rep, &ans);
    check("a file run replays with the file deleted and no grant",
          t == TRAP_NONE && trine_vm_reg(live, 12) == 1635017060 && tr == TRAP_NONE && ans == 0 &&
          trine_vm_steps(rep) == trine_vm_steps(live) && memcmp(rep->R, live->R, sizeof rep->R) == 0);
    trine_stdhost_free(r); vm_done(rep);
    snprintf(src, sizeof src, rd, "out.tx2");           /* same length, same buffer */
    r = trine_stdhost_new();
    trine_stdhost_replay(r, log, n);
    tr = stdhost_run(src, r, &rep, &ans);
    check("a different path of the same length diverges (the input digest)",
          tr == TRAP_HOST && ans == -1 && strstr(trine_stdhost_error(r), "request 1") != NULL);
    trine_stdhost_free(r); vm_done(rep); vm_done(live);
    free(log);
#if defined(_WIN32)
    printf("  skip  symlinks (creating them needs a privilege on Windows); junctions instead\n");
    {   /* A directory junction needs no privilege: one inside the grant pointing
         * at the repository root, which is outside it. */
        char root[1024], cmd[2600];
        if (_fullpath(root, ".", sizeof root)) {
            system("rmdir build\\hostfs_rw\\jx >NUL 2>&1");
            snprintf(cmd, sizeof cmd, "mklink /J build\\hostfs_rw\\jx \"%s\" >NUL 2>&1", root);
            int made = system(cmd) == 0;
            check("reading through a junction out of the grant is DENIED",
                  made && open_once("jx/README.md", 0, 1) == TSH_DENIED);
            check("writing into a junction out of the grant is DENIED",
                  made && open_once("jx/new.txt", 1, 1) == TSH_DENIED);
            system("rmdir build\\hostfs_rw\\jx >NUL 2>&1");
        }
    }
#else
    f = fopen(RW_DIR "/in.txt", "wb");
    if (f) { fputs("in", f); fclose(f); }
    remove(RW_DIR "/link_out"); remove(RW_DIR "/link_in");
    int ok1 = symlink("../../README.md", RW_DIR "/link_out") == 0;
    int ok2 = symlink("in.txt", RW_DIR "/link_in") == 0;
    check("a link out of the grant is DENIED", ok1 && open_once("link_out", 0, 1) == TSH_DENIED);
    check("a link inside the grant reads", ok2 && open_once("link_in", 0, 1) == 4);
    check("writing through a link is DENIED", ok2 && open_once("link_in", 1, 1) == TSH_DENIED);
    remove(RW_DIR "/link_out"); remove(RW_DIR "/link_in"); remove(RW_DIR "/in.txt");
#endif
}

/* ---- reach (SPEC §11.10) ----
 * Images built word by word, so the scan is tested apart from the assembler.
 * HOSTW(9) is 0x00024007; the constant pool holds that same number and must
 * not count, nor must `trap 9`, which names 9 in the same immediate field. */
#define HOSTW(k) ((uint32_t)OP_HOST | ((uint32_t)(k) << 14))
static int reach_load(TrineImage **img, const uint32_t *code, uint32_t n, const int64_t *c, uint32_t nc)
{
    size_t nb; char err[256];
    uint8_t *b = mk(code, n, c, nc, 0, &nb);
    int rc = trine_image_load(img, b, nb, err, sizeof err);
    free(b);
    if (rc) { checks++; fails++; printf("  FAIL  reach load: %s\n", err); }
    return rc;
}

static void reach_checks(void)
{
    TrineImage *img = NULL; uint32_t s;
    static const uint32_t pure[] = { OP_HALT, (uint32_t)OP_TRAP | (9u << 14) };
    static const int64_t pc[] = { 0x00024007 };
    if (!reach_load(&img, pure, 2, pc, 1)) {
        s = 7;
        check("reach: no host instruction, though a constant and a trap name 9",
              trine_image_host_next(img, 0, &s) == TRINE_NO_HOST && s == 0);
        trine_image_free(img);
    }
    static const uint32_t mix[] = { HOSTW(5), HOSTW(1), HOSTW(5), OP_HALT,
                                    HOSTW(4096), HOSTW(0), HOSTW(262143) };
    if (!reach_load(&img, mix, 7, NULL, 0)) {
        int ok = trine_image_host_next(img, 0, &s) == 0 && s == 1;
        ok = ok && trine_image_host_next(img, 1, &s) == 1 && s == 1;
        ok = ok && trine_image_host_next(img, 2, &s) == 5 && s == 2;
        ok = ok && trine_image_host_next(img, 6, &s) == 4096 && s == 1;
        ok = ok && trine_image_host_next(img, 4097, &s) == 262143 && s == 1;
        check("reach: ascending, each K once with its site count, after halt too", ok);
        check("reach: nothing past the last K, nor from 2^32-1",
              trine_image_host_next(img, 262144, &s) == TRINE_NO_HOST && s == 0 &&
              trine_image_host_next(img, 0xFFFFFFFFu, NULL) == TRINE_NO_HOST);
        check("reach: sites may be NULL", trine_image_host_next(img, 3, NULL) == 5);
        trine_image_free(img);
    }
    static const char *names[] = { "read", "write", "argc", "arg", "clock", "random", "open", "close", "size" };
    int ok = 1; const char *needs = NULL;
    for (uint32_t k = 1; k <= 9; k++) {
        const char *nm = trine_stdhost_service(k, NULL);
        ok = ok && nm && strcmp(nm, names[k - 1]) == 0;
    }
    ok = ok && trine_stdhost_service(1, &needs) && strcmp(needs, "stdin|dir:PATH") == 0;
    ok = ok && trine_stdhost_service(6, &needs) && strcmp(needs, "random:SEED") == 0;
    check("reach: services 1-9 named, with the grants that answer them", ok);
    ok = 1;
    static const uint32_t none[] = { 0, 100, 4095, 4096, 0xFFFFFFFFu };
    for (int i = 0; i < 5; i++) {
        needs = NULL;
        ok = ok && trine_stdhost_service(none[i], &needs) == NULL && needs && strcmp(needs, "-") == 0;
    }
    check("reach: 0, unassigned, private and huge K are no standard service", ok);
}

int main(void)
{
    printf("Trine loader — hostile image suite\n\n");

    /* halt at 0 */
    uint32_t good[] = { (uint32_t)OP_HALT };
    size_t n; uint8_t *b;

    b = mk(good, 1, NULL, 0, 0, &n);
    expect("well-formed minimal image", b, n, 1);

    /* ---- header ---- */
    for (size_t k = 0; k < TRINE_HDR_BYTES; k += 8) {
        char nm[64]; snprintf(nm, sizeof nm, "truncated to %zu bytes", k);
        expect(nm, b, k, 0);
    }
    {
        uint8_t *c = malloc(n); memcpy(c, b, n);
        wr32(c + 0, 0xDEADBEEF);
        expect("bad magic", c, n, 0);
        memcpy(c, b, n); wr16(c + 4, 999);
        expect("unknown version", c, n, 0);
        memcpy(c, b, n); wr16(c + 6, 0x0001);
        expect("unknown flag bit (must not be ignored)", c, n, 0);
        memcpy(c, b, n); wr32(c + 8, 0);
        expect("empty code section", c, n, 0);
        memcpy(c, b, n); wr32(c + 8, TRINE_MAX_CODE + 1);
        expect("code beyond 18-bit addressable range", c, n, 0);
        memcpy(c, b, n); wr32(c + 12, TRINE_MAX_CONSTS + 1);
        expect("const pool beyond addressable range", c, n, 0);
        memcpy(c, b, n); wr32(c + 16, 1);
        expect("data bytes but no data items", c, n, 0);
        memcpy(c, b, n); wr32(c + 20, 1);
        expect("entry outside code", c, n, 0);
        memcpy(c, b, n); wr32(c + 24, 0);
        expect("memory size zero", c, n, 0);
        memcpy(c, b, n); wr32(c + 24, TRINE_MAX_MEM + 8u);
        expect("memory size beyond the cap", c, n, 0);
        memcpy(c, b, n); wr32(c + 24, 65537);
        expect("memory size not a multiple of 8", c, n, 0);
        memcpy(c, b, n); wr32(c + 28, 1);
        expect("data items but no data bytes", c, n, 0);
        memcpy(c, b, n); wr32(c + 36, 1);
        expect("reserved header word non-zero", c, n, 0);
        memcpy(c, b, n); wr32(c + 28, TRINE_MAX_CONSTS + 1);
        expect("data items beyond 18-bit indexing", c, n, 0);
        memcpy(c, b, n); wr32(c + 32, TRINE_MAX_CODE + 1);
        expect("function table beyond the code limit", c, n, 0);
        memcpy(c, b, n); wr32(c + 16, TRINE_MAX_MEM + 1); wr32(c + 28, 1);
        expect("data bytes beyond the memory cap", c, n, 0);
        memcpy(c, b, n); wr32(c + 8, 2);
        expect("header claims more code than bytes present", c, n, 0);
        memcpy(c, b, n); wr32(c + 12, 1);
        expect("header claims consts that are not there", c, n, 0);
        free(c);
    }
    {   /* trailing bytes: the header is honest but the file is not */
        uint8_t *c = malloc(n + 8); memcpy(c, b, n); memset(c + n, 0xAA, 8);
        expect("trailing bytes after declared sections", c, n + 8, 0);
        free(c);
    }
    free(b);

    /* ---- per-instruction proof ---- */
    {
        uint32_t code[] = { 0x000000EE, (uint32_t)OP_HALT };   /* opcode 0xEE */
        b = mk(code, 2, NULL, 0, 0, &n);
        expect("unassigned opcode", b, n, 0);
        free(b);
    }
    {
        uint32_t code[] = { (uint32_t)OP_SENTINEL, (uint32_t)OP_HALT };
        b = mk(code, 2, NULL, 0, 0, &n);
        expect("loader-only sentinel opcode in user code", b, n, 0);
        free(b);
    }
    {   /* reserved encoding bits must be zero, per form */
        uint32_t code[] = { t_enc_rrr(OP_ADD, 1, 2, 3, 0x3F),
                            (uint32_t)OP_HALT };
        b = mk(code, 2, NULL, 0, 0, &n);
        expect("RRR with a non-zero reserved f field", b, n, 0);
        free(b);
    }
    {
        uint32_t code[] = { (uint32_t)OP_HALT | (1u << 8), (uint32_t)OP_HALT };
        b = mk(code, 2, NULL, 0, 0, &n);
        expect("no-operand op with junk in the register field", b, n, 0);
        free(b);
    }
    {
        uint32_t code[] = { t_enc_ri(OP_JMP, 0, 2), (uint32_t)OP_HALT };
        b = mk(code, 2, NULL, 0, 0, &n);
        expect("jmp one past the last word", b, n, 0);
        free(b);
    }
    {
        uint32_t code[] = { t_enc_ri(OP_JZ, 3, 0x3FFFF), (uint32_t)OP_HALT };
        b = mk(code, 2, NULL, 0, 0, &n);
        expect("jz to the far end of the 18-bit space", b, n, 0);
        free(b);
    }
    {
        uint32_t code[] = { t_enc_ri(OP_CALL, 0, 99), (uint32_t)OP_HALT };
        b = mk(code, 2, NULL, 0, 0, &n);
        expect("call target outside code", b, n, 0);
        free(b);
    }
    {   /* data items and the function table */
        uint32_t code[] = { t_enc_ri(OP_LDD, 1, 0), (uint32_t)OP_HALT };
        uint32_t one3[] = { 3 }, big[] = { TRINE_MAX_OBJ + 1 };
        uint32_t two[] = { 2, 2 }, f_ok[] = { 1 }, f_bad[] = { 2 }, sixty[] = { 60 };
        b = mk3(code, 2, NULL, 0, one3, 1, 3, 65536, &n);
        expect("one 3-byte data item and an ldd of it", b, n, 1); free(b);
        uint32_t zero3[] = { 0, 3 };
        b = mk3(code, 2, NULL, 0, zero3, 2, 3, 65536, &n);
        expect("a data item of 0 bytes", b, n, 0); free(b);
        b = mk3(code, 2, NULL, 0, big, 1, TRINE_MAX_OBJ + 1, 1u << 20, &n);
        expect("a data item over the object cap", b, n, 0); free(b);
        b = mk3(code, 2, NULL, 0, two, 2, 5, 65536, &n);
        expect("item sizes that do not sum to the data bytes", b, n, 0); free(b);
        b = mk3(code, 2, NULL, 0, sixty, 1, 60, 64, &n);
        expect("data that cannot fit the image's memory", b, n, 0); free(b);
        uint32_t code2[] = { t_enc_ri(OP_LDD, 1, 1), (uint32_t)OP_HALT };
        b = mk3(code2, 2, NULL, 0, one3, 1, 3, 65536, &n);
        expect("ldd of an item that does not exist", b, n, 0); free(b);
        uint32_t code3[] = { (uint32_t)OP_HALT, (uint32_t)OP_HALT };
        b = mk3(code3, 2, f_ok, 1, NULL, 0, 0, 65536, &n);
        expect("a function table entry inside the code", b, n, 1); free(b);
        b = mk3(code3, 2, f_bad, 1, NULL, 0, 0, 65536, &n);
        expect("a function table entry past the code", b, n, 0); free(b);
    }
    {   /* a tail target is proved in range like any other */
        uint32_t code[] = { t_enc_ri(OP_TAIL, 0, 2), (uint32_t)OP_HALT };
        b = mk(code, 2, NULL, 0, 0, &n);
        expect("tail one past the last word", b, n, 0);
        free(b);
    }
    {   /* save names a range, and an empty one is proved absent */
        uint32_t code[] = { t_enc_rrr(OP_SAVE, 5, 3, 0, 0), (uint32_t)OP_HALT };
        b = mk(code, 2, NULL, 0, 0, &n);
        expect("save with its first register above its second", b, n, 0);
        free(b);
    }
    {
        uint32_t code[] = { t_enc_rrr(OP_SAVE, 3, 3, 0, 0), (uint32_t)OP_HALT };
        b = mk(code, 2, NULL, 0, 0, &n);
        expect("save of one register (a == b) is well-formed", b, n, 1);
        free(b);
    }
    {   /* a span reduction reads the pair rB, rB+1, so rB = r63 is refused; rA = r63 is an ordinary result */
        uint32_t code[] = { t_enc_rrr(OP_VMAXF, 1, 63, 2, 0), (uint32_t)OP_HALT };
        b = mk(code, 2, NULL, 0, 0, &n);
        expect("vmax.f64 whose pair starts at r63", b, n, 0);
        free(b);
        uint32_t ok[] = { t_enc_rrr(OP_VSUM64, 63, 62, 63, 0), (uint32_t)OP_HALT };
        b = mk(ok, 2, NULL, 0, 0, &n);
        expect("vsum.i64 r63, r62, r63 is well-formed", b, n, 1);
        free(b);
    }
    {   /* a dot product reads the pairs rB, rB+1 and rC, rC+1; vdot2 writes rA and rA+1. An engine
         * without floats refuses every dot product at load. */
        uint32_t c1[] = { t_enc_rrr(OP_VDOT, 1, 2, 63, 0), (uint32_t)OP_HALT };
        b = mk(c1, 2, NULL, 0, 0, &n);
        expect("vdot.f32 whose second pair starts at r63", b, n, 0);
        free(b);
        uint32_t c2[] = { t_enc_rrr(OP_VDOT2X, 63, 2, 4, 0), (uint32_t)OP_HALT };
        b = mk(c2, 2, NULL, 0, 0, &n);
        expect("vdot2.f32x16 r63 (it would write r64)", b, n, 0);
        free(b);
        uint32_t ok[] = { t_enc_rrr(OP_VDOTX, 63, 62, 61, 0), (uint32_t)OP_HALT };
        b = mk(ok, 2, NULL, 0, 0, &n);
#ifdef TRINE_FLOAT
        expect("vdot.f32x16 r63, r62, r61 is well-formed", b, n, 1);
#else
        expect("vdot.f32x16 on an engine without floats is refused at load", b, n, 0);
#endif
        free(b);
    }
    {   /* vsel names the pairs rA, rA+1 and rB, rB+1 and the triple rC, rC+1, rC+2, on every engine */
        static const struct { uint8_t op; unsigned a, b, c; int good; const char *what; } V[] = {
            { OP_VSEL64, 63, 2, 4, 0, "vsel.i64 whose destination pair starts at r63" },
            { OP_VSELF,  1, 63, 4, 0, "vsel.f64 whose source pair starts at r63" },
            { OP_VSEL64, 1, 3, 62, 0, "vsel.i64 whose triple starts at r62" },
            { OP_VSELF,  1, 3, 63, 0, "vsel.f64 whose triple starts at r63" },
            { OP_VSEL64, 62, 62, 61, 1, "vsel.i64 r62, r62, r61 is well-formed" },
            /* vmap names two pairs and a triple, vzip three pairs */
            { OP_VMAP64, 63, 2, 4, 0, "vmap.i64 whose destination pair starts at r63" },
            { OP_VMAP64, 1, 63, 4, 0, "vmap.i64 whose source pair starts at r63" },
            { OP_VMAP64, 1, 3, 62, 0, "vmap.i64 whose triple starts at r62" },
            { OP_VMAP64, 62, 62, 61, 1, "vmap.i64 r62, r62, r61 is well-formed" },
            { OP_VZIP64, 63, 2, 4, 0, "vzip.i64 whose destination pair starts at r63" },
            { OP_VZIP64, 1, 63, 4, 0, "vzip.i64 whose source pair starts at r63" },
            { OP_VZIP64, 1, 3, 63, 0, "vzip.i64 whose count-and-operation pair starts at r63" },
            { OP_VZIP64, 62, 62, 62, 1, "vzip.i64 r62, r62, r62 is well-formed" },
            /* the 4-byte forms keep the 8-byte forms' rules; vi2f.i32 keeps vzip's and needs floats */
            { OP_VMIN32, 1, 63, 2, 0, "vmin.i32 whose pair starts at r63" },
            { OP_VMAX32, 63, 62, 63, 1, "vmax.i32 r63, r62, r63 is well-formed" },
            { OP_VSEL32, 63, 2, 4, 0, "vsel.i32 whose destination pair starts at r63" },
            { OP_VSEL32, 1, 3, 62, 0, "vsel.i32 whose triple starts at r62" },
            { OP_VSEL32, 62, 62, 61, 1, "vsel.i32 r62, r62, r61 is well-formed" },
            { OP_VI2F32, 63, 2, 4, 0, "vi2f.i32 whose destination pair starts at r63" },
            { OP_VI2F32, 1, 63, 4, 0, "vi2f.i32 whose source pair starts at r63" },
            { OP_VI2F32, 1, 3, 63, 0, "vi2f.i32 whose count is r63" },
#ifdef TRINE_FLOAT
            { OP_VI2F32, 62, 62, 62, 1, "vi2f.i32 r62, r62, r62 is well-formed" },
#else
            { OP_VI2F32, 62, 62, 62, 0, "vi2f.i32 on an engine without floats is refused at load" },
#endif
        };
        for (unsigned k = 0; k < sizeof V / sizeof V[0]; k++) {
            uint32_t code[] = { t_enc_rrr(V[k].op, V[k].a, V[k].b, V[k].c, 0), (uint32_t)OP_HALT };
            b = mk(code, 2, NULL, 0, 0, &n);
            expect(V[k].what, b, n, V[k].good);
            free(b);
        }
    }
    {   /* vgroup names four registers from each operand, and needs floating point */
        static const struct { unsigned a, b, c; int good; const char *what; } G[] = {
            { 61, 2, 6, 0, "vgroup.f64 whose table's four start at r61" },
            { 1, 61, 6, 0, "vgroup.f64 whose spans' four start at r61" },
            { 1, 5, 63, 0, "vgroup.f64 whose last four start at r63" },
#ifdef TRINE_FLOAT
            { 60, 60, 60, 1, "vgroup.f64 r60, r60, r60 is well-formed" },
#else
            { 60, 60, 60, 0, "vgroup.f64 on an engine without floats is refused at load" },
#endif
        };
        for (unsigned k = 0; k < sizeof G / sizeof G[0]; k++) {
            uint32_t code[] = { t_enc_rrr(OP_VGROUP, G[k].a, G[k].b, G[k].c, 0), (uint32_t)OP_HALT };
            b = mk(code, 2, NULL, 0, 0, &n);
            expect(G[k].what, b, n, G[k].good);
            free(b);
        }
    }
    {   /* vdot2n.f32x16 keeps vgroup's rule (four from rC, pairs from the others), and needs floats */
        static const struct { unsigned a, b, c; int good; const char *what; } G[] = {
            { 61, 2, 6, 0, "vdot2n.f32x16 whose destination pair starts at r61" },
            { 1, 61, 6, 0, "vdot2n.f32x16 whose rows' pair starts at r61" },
            { 1, 5, 61, 0, "vdot2n.f32x16 whose last four start at r61" },
#ifdef TRINE_FLOAT
            { 60, 60, 60, 1, "vdot2n.f32x16 r60, r60, r60 is well-formed" },
#else
            { 60, 60, 60, 0, "vdot2n.f32x16 on an engine without floats is refused at load" },
#endif
        };
        for (unsigned k = 0; k < sizeof G / sizeof G[0]; k++) {
            uint32_t code[] = { t_enc_rrr(OP_VDOT2N, G[k].a, G[k].b, G[k].c, 0), (uint32_t)OP_HALT };
            b = mk(code, 2, NULL, 0, 0, &n);
            expect(G[k].what, b, n, G[k].good);
            free(b);
        }
    }
    {   /* ahead takes any three registers, on every engine */
        uint32_t code[] = { t_enc_rrr(OP_AHEAD, 63, 63, 63, 0), t_enc_rrr(OP_AHEAD, 0, 1, 2, 0), (uint32_t)OP_HALT };
        b = mk(code, 3, NULL, 0, 0, &n);
        expect("ahead r63, r63, r63 is well-formed", b, n, 1);
        free(b);
    }
    {
        uint32_t code[] = { t_enc_ri(OP_LDC, 1, 0), (uint32_t)OP_HALT };
        b = mk(code, 2, NULL, 0, 0, &n);
        expect("ldc from an empty constant pool", b, n, 0);
        free(b);
    }
    {
        int64_t cst[] = { 42 };
        uint32_t code[] = { t_enc_ri(OP_LDC, 1, 1), (uint32_t)OP_HALT };
        b = mk(code, 2, cst, 1, 0, &n);
        expect("ldc index one past the pool", b, n, 0);
        free(b);
    }

    /* ---- accepted, and the sentinel is installed ---- */
    {
        int64_t cst[] = { -1, 0x7FFFFFFFFFFFFFFFLL };
        uint32_t code[] = { t_enc_ri(OP_LDC, 1, 1), t_enc_ri(OP_JMP, 0, 0),
                            (uint32_t)OP_HALT };
        b = mk(code, 3, cst, 2, 2, &n);
        expect("valid image with consts, backward jmp, entry at 2", b, n, 1);

        TrineImage *img = NULL; char err[256];
        checks++;
        if (trine_image_load(&img, b, n, err, sizeof err) != 0) {
            fails++; printf("  FAIL  reload for sentinel check: %s\n", err);
        } else {
            if (T_OP(img->code[img->n_code]) != OP_SENTINEL) {
                fails++;
                printf("  FAIL  %-46s sentinel not installed at code[%u]\n",
                       "sentinel word appended by the loader", img->n_code);
            } else if (img->consts[1] != 0x7FFFFFFFFFFFFFFFLL
                       || img->consts[0] != -1) {
                fails++;
                printf("  FAIL  %-46s constants round-tripped wrong\n",
                       "64-bit constants survive the loader");
            } else {
                printf("  ok    %-46s installed; constants exact\n",
                       "sentinel word appended by the loader");
            }
            trine_image_free(img);
        }
        free(b);
    }

    host_resume_checks();
    two_pools_check();
    stdhost_checks();
    files_checks();
    reach_checks();

    printf("\n%d checks, %d failures\n", checks, fails);
    return fails ? 1 : 0;
}
