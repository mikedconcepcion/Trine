/* the run log, version 2 (SPEC §11.7), request by request.
 *
 * Version 2 records r1-r7, as the calling convention passes them (§4.6), and a
 * header naming the run: the image's SHA-256, the engine release, the grants,
 * RANDOM's seed and the VM's memory. A replay refuses a log from another image
 * or another memory size before it starts, and one whose r4-r7 differ at the
 * request where they differ. Every expected value is worked out by hand. */
#include "../host/stdhost_int.h"    /* tsh_sha256, for the vectors */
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

static uint32_t rd32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
static uint64_t rd64(const uint8_t *p) { return rd32(p) | (uint64_t)rd32(p + 4) << 32; }

static int is_hex(const uint8_t d[32], const char *hex)
{
    char s[65];
    for (int i = 0; i < 32; i++) snprintf(s + 2 * i, 3, "%02x", d[i]);
    return strcmp(s, hex) == 0;
}

/* One run: the image (kept: the VM borrows it), the VM, and how it stopped. */
typedef struct { uint8_t *bytes; size_t n; TrineImage *img; TrineVM *vm; int trap, ans; } Run;

static void run(Run *r, const char *src, TrineStdHost *h, int give_image, uint32_t mem)
{
    char err[256];
    memset(r, 0, sizeof *r);
    if (trine_assemble(src, strlen(src), &r->bytes, &r->n, err, sizeof err) ||
        trine_image_load(&r->img, r->bytes, r->n, err, sizeof err)) {
        printf("  FAIL  asm: %s\n", err); exit(1);
    }
    if (give_image && trine_stdhost_image(h, r->bytes, r->n)) { r->ans = -2; return; }
    TrineOptions o = TRINE_OPTIONS_INIT;
    o.mem = mem;
    if (trine_vm_new(&r->vm, r->img, NULL, NULL, &o)) { printf("  FAIL  no VM\n"); exit(1); }
    r->trap = trine_vm_call(r->vm, trine_image_entry(r->img), 0);
    while (r->trap == TRAP_HOST && (r->ans = trine_stdhost_answer(h, r->vm)) == 0)
        r->trap = trine_vm_resume(r->vm, 0);
}

static void done(Run *r) { trine_vm_free(r->vm); trine_image_free(r->img); free(r->bytes); }

/* ARGC (3) with r5 set: no grant needed, and r5 is past what version 1 kept. */
static const char *P1 = "        li r5, 1\n        host 3\n        halt\n";
static const char *P2 = "        li r5, 2\n        host 3\n        halt\n";
/* ARG (4) number 0 into a 16-byte buffer, at most 4 bytes of it asked for;
 * the buffer's first word in r7. */
static const char *P3 = "        li r1, 16\n        alloc.arena r6, r1\n        li r1, 0\n        mov r2, r6\n"
                        "        li r3, 4\n        host 4\n        ld.64 r7, r6, 0\n        halt\n";

int main(void)
{
    printf("the run log, version 2\n");
    uint8_t d[32];
    tsh_sha256((const uint8_t *)"", 0, d);
    int ok = is_hex(d, "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
    tsh_sha256((const uint8_t *)"abc", 3, d);
    ok = ok && is_hex(d, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    static const char *v56 = "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq";
    tsh_sha256((const uint8_t *)v56, 56, d);
    ok = ok && is_hex(d, "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1");
    check("SHA-256: the FIPS 180-4 vectors (empty, abc, the 56-byte two-block one)", ok);

    /* ---- record ---- */
    TrineStdHost *h = trine_stdhost_new();
    trine_stdhost_grant(h, TSH_G_RANDOM, 42);
    int dirh = trine_stdhost_grant_dir(h, "build", 1);
    Run live;
    run(&live, P1, h, 1, 0);
    size_t n; const uint8_t *lg = trine_stdhost_log(h, &n);
    uint8_t *log = malloc(n); memcpy(log, lg, n);
    check("a live run of one request: halted, a 96-byte header and one 80-byte entry",
          live.trap == TRAP_NONE && live.ans == 0 && dirh == 3 && n == 96 + 80);
    tsh_sha256(live.bytes, live.n, d);
    ok = memcmp(log, "TRINEREC", 8) == 0 && rd32(log + 8) == 2 && rd32(log + 12) == 0;
    ok = ok && memcmp(log + 16, d, 32) == 0;
    ok = ok && strncmp((const char *)log + 48, trine_release(), 16) == 0;
    ok = ok && rd32(log + 64) == TSH_G_RANDOM && rd32(log + 68) == 1 && rd64(log + 72) == 1;
    ok = ok && rd64(log + 80) == 42 && rd32(log + 88) == 65536 && rd32(log + 92) == 0;
    check("the header: version 2, the image's SHA-256, the release, random, one rw dir, seed 42, 64 KB", ok);
    const uint8_t *e = log + 96;
    ok = rd32(e) == 3 && rd32(e + 4) == 0 && rd64(e + 8 * 5) == 1 && rd64(e + 64) == 0;
    ok = ok && rd64(e + 8) == 0 && rd32(e + 72) == 0 && rd32(e + 76) == 0;
    check("the entry: K 3, r5 = 1 kept, r1 = 0, the reply 0 (no arguments), no payload", ok);

    /* ---- replay ---- */
    TrineStdHost *r = trine_stdhost_new();
    Run rep;
    ok = trine_stdhost_replay(r, log, n) == 0;
    run(&rep, P1, r, 1, 0);
    check("replaying it on the same image reproduces the run",
          ok && rep.trap == TRAP_NONE && rep.ans == 0 && trine_vm_steps(rep.vm) == trine_vm_steps(live.vm) &&
          trine_vm_reg(rep.vm, 5) == 1);
    done(&rep); trine_stdhost_free(r);

    r = trine_stdhost_new();
    trine_stdhost_replay(r, log, n);
    run(&rep, P2, r, 1, 0);
    check("a replay given another image's bytes is refused before it runs",
          rep.ans == -2 && strstr(trine_stdhost_error(r), "different image") != NULL);
    done(&rep); trine_stdhost_free(r);

    r = trine_stdhost_new();
    trine_stdhost_replay(r, log, n);
    run(&rep, P2, r, 0, 0);
    check("without the image, r5 = 2 against the log's 1 diverges at request 1",
          rep.trap == TRAP_HOST && rep.ans == -1 && strstr(trine_stdhost_error(r), "request 1") != NULL);
    done(&rep); trine_stdhost_free(r);

    r = trine_stdhost_new();
    trine_stdhost_replay(r, log, n);
    run(&rep, P1, r, 1, 2 * 65536);
    check("a VM with other memory than the log's is refused at its first request",
          rep.trap == TRAP_HOST && rep.ans == -1 && strstr(trine_stdhost_error(r), "memory") != NULL);
    done(&rep); trine_stdhost_free(r);

    uint8_t v1[16] = { 'T', 'R', 'I', 'N', 'E', 'R', 'E', 'C', 1, 0, 0, 0, 0, 0, 0, 0 };
    r = trine_stdhost_new();
    ok = trine_stdhost_replay(r, v1, sizeof v1) == -1 && strstr(trine_stdhost_error(r), "version 1") != NULL;
    trine_stdhost_free(r);
    r = trine_stdhost_new();
    ok = ok && trine_stdhost_replay(r, (const uint8_t *)"not a log at all", 16) == -1 &&
         strstr(trine_stdhost_error(r), "not a Trine run log") != NULL;
    trine_stdhost_free(r);
    check("a version-1 log and a non-log are refused, each with its reason", ok);

    done(&live); trine_stdhost_free(h); free(log);

    /* ---- a log that answers with more bytes than the request asked for ---- */
    static char a0[] = "abcdefgh";
    char *av[] = { a0 };
    h = trine_stdhost_new();
    trine_stdhost_args(h, 1, av);
    run(&live, P3, h, 1, 0);
    lg = trine_stdhost_log(h, &n);
    ok = live.trap == TRAP_NONE && live.ans == 0 && n == 96 + 80 + 4 && rd32(lg + 96 + 72) == 4 &&
         memcmp(lg + 96 + 80, "abcd", 4) == 0 && trine_vm_reg(live.vm, 7) == 0x64636261;
    check("ARG with r3 = 4 of an 8-byte argument: 4 bytes in the buffer and in the log", ok);
    uint8_t *more = malloc(n + 4);
    memcpy(more, lg, n);
    more[96 + 72] = 8;                              /* the entry now answers 8 bytes ... */
    memcpy(more + 96 + 80, "abcdWXYZ", 8);          /* ... and brings them */
    r = trine_stdhost_new();
    ok = trine_stdhost_replay(r, lg, n) == 0;
    run(&rep, P3, r, 1, 0);
    check("the log as recorded replays: the same 4 bytes",
          ok && rep.trap == TRAP_NONE && rep.ans == 0 && trine_vm_reg(rep.vm, 7) == 0x64636261);
    done(&rep); trine_stdhost_free(r);
    r = trine_stdhost_new();
    trine_stdhost_replay(r, more, n + 4);
    run(&rep, P3, r, 1, 0);
    check("altered to answer 8 bytes where 4 were asked for, it is refused at request 1",
          rep.trap == TRAP_HOST && rep.ans == -1 && strstr(trine_stdhost_error(r), "request 1") != NULL &&
          strstr(trine_stdhost_error(r), "more than the 4 asked for") != NULL);
    done(&rep); trine_stdhost_free(r);
    free(more); done(&live); trine_stdhost_free(h);

    printf("log: %d checks, %d failures\n", checks, fails);
    return fails ? 1 : 0;
}
