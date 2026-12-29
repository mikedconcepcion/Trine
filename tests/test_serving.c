/* the standard host's part 3 (SPEC §11.11), request by request.
 *
 * Each request is made exactly as a guest makes it: the VM stops at `host K` with
 * arguments in r1-r4, and trine_stdhost_answer answers in r0. Expected values are
 * written by hand from the spec. Listings use files whose times are set, so the
 * whole text is known; watches are judged by what must appear, since operating
 * systems may also report a path that did not change. Standard input and short
 * reads are tested through the CLI with a pipe that stays open (tests/run.sh). */
#include "../src/trine_int.h"     /* to fake a host stop (req) */
#include "../host/stdhost.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#if defined(_WIN32)
#include <windows.h>
#include <fcntl.h>
#include <io.h>
#else
#include <sys/stat.h>
#include <unistd.h>
#include <utime.h>
#endif

static int fails, checks;
static void check(const char *what, int ok)
{
    checks++;
    if (!ok) { fails++; printf("  FAIL  %s\n", what); }
}

static TrineVM *vm = NULL;
static TrineImage *img = NULL;
static uint8_t *img_bytes;

static int64_t req(TrineStdHost *h, uint32_t k, int64_t r1, int64_t r2, int64_t r3, int64_t r4)
{
    vm->trap = TRAP_HOST; vm->trap_arg = k;      /* a stop, faked: this tests the host alone */
    trine_vm_set_reg(vm, 1, r1); trine_vm_set_reg(vm, 2, r2); trine_vm_set_reg(vm, 3, r3); trine_vm_set_reg(vm, 4, r4);
    int a = trine_stdhost_answer(h, vm);
    return a == 0 ? trine_vm_reg(vm, 0) : (a < 0 ? -1000 : -1001);
}

static int64_t put(const void *p, uint32_t n)
{
    int64_t ref = 0;
    if (trine_host_put(vm, p, n, &ref)) { printf("  FAIL  guest memory\n"); exit(1); }
    return ref;
}

static uint8_t *bytes(int64_t ref) { void *p; uint32_t n; return trine_host_get(vm, ref, &p, &n) ? NULL : p; }

/* ---- a scratch tree, with its times pinned ------------------------------- */
static char root[1024];
#define T0 1700000000LL                /* every pinned time, in seconds */

static void path_of(char *out, const char *rel) { snprintf(out, 1100, "%s/%s", root, rel); }

#if defined(_WIN32)
static wchar_t *wide(const char *s)
{
    static wchar_t w[2048];
    MultiByteToWideChar(CP_UTF8, 0, s, -1, w, 2048);
    for (wchar_t *c = w; *c; c++) if (*c == L'/') *c = L'\\';
    return w;
}
static void mk_dir(const char *rel) { char p[1100]; path_of(p, rel); CreateDirectoryW(wide(p), NULL); }
static void rm_file(const char *rel) { char p[1100]; path_of(p, rel); DeleteFileW(wide(p)); }
static void rm_dir(const char *rel) { char p[1100]; path_of(p, rel); RemoveDirectoryW(wide(p)); }
static void mv(const char *a, const char *b)
{
    char p[1100], q[1100]; path_of(p, a); path_of(q, b);
    wchar_t wp[2048]; wcscpy(wp, wide(p));
    MoveFileW(wp, wide(q));
}
static void write_file(const char *rel, const char *text, int append)
{
    char p[1100]; path_of(p, rel);
    FILE *f = _wfopen(wide(p), append ? L"ab" : L"wb");
    if (f) { fputs(text, f); fclose(f); }
}
static void pin(const char *rel)
{
    char p[1100]; path_of(p, rel);
    HANDLE h = CreateFileW(wide(p), FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
    ULONGLONG t = (ULONGLONG)T0 * 10000000ULL + 116444736000000000ULL;
    FILETIME ft = { (DWORD)t, (DWORD)(t >> 32) };
    SetFileTime(h, NULL, NULL, &ft);
    CloseHandle(h);
}
static void make_root(void)
{
    char tmp[MAX_PATH];
    GetTempPathA(MAX_PATH, tmp);
    snprintf(root, sizeof root, "%strine-serving-%lu", tmp, (unsigned long)GetCurrentProcessId());
    CreateDirectoryA(root, NULL);
}
#else
static void mk_dir(const char *rel) { char p[1100]; path_of(p, rel); mkdir(p, 0755); }
static void rm_file(const char *rel) { char p[1100]; path_of(p, rel); unlink(p); }
static void rm_dir(const char *rel) { char p[1100]; path_of(p, rel); rmdir(p); }
static void mv(const char *a, const char *b) { char p[1100], q[1100]; path_of(p, a); path_of(q, b); rename(p, q); }
static void write_file(const char *rel, const char *text, int append)
{
    char p[1100]; path_of(p, rel);
    FILE *f = fopen(p, append ? "ab" : "wb");
    if (f) { fputs(text, f); fclose(f); }
}
static void pin(const char *rel)
{
    char p[1100]; path_of(p, rel);
    struct utimbuf u = { (time_t)T0, (time_t)T0 };
    utime(p, &u);
}
static void make_root(void)
{
    const char *t = getenv("TMPDIR");
    snprintf(root, sizeof root, "%s/trine-serving-XXXXXX", t && *t ? t : "/tmp");
    if (!mkdtemp(root)) { printf("  FAIL  mkdtemp\n"); exit(1); }
}
#endif

/* ---- the checks ---------------------------------------------------------- */

static int64_t text_ref(const char *s) { return put(s, (uint32_t)(strlen(s) ? strlen(s) : 1)); }

/* A listing's whole text, or NULL. */
static char *listing(TrineStdHost *h, int64_t dirh, const char *rel)
{
    int64_t hd = req(h, TSH_OPEN, dirh, text_ref(rel), (int64_t)strlen(rel), 2);
    if (hd < 0) return NULL;
    int64_t size = req(h, TSH_SIZE, hd, 0, 0, 0);
    int64_t buf = put(NULL, 4096);
    int64_t got = req(h, TSH_READ, hd, buf, 4096, 0);
    int64_t again = req(h, TSH_READ, hd, buf, 4096, 0);
    req(h, TSH_CLOSE, hd, 0, 0, 0);
    if (got != size || again != 0 || got < 0) return NULL;
    static char out[4097];
    memcpy(out, bytes(buf), (size_t)got);
    out[got] = 0;
    return out;
}

static void listing_checks(TrineStdHost *h, int64_t dirh)
{
    const char *want_root = "f 4 1700000000000000000 B.txt\nf 3 1700000000000000000 a.txt\n"
                            "d 0 1700000000000000000 b\n"
                            "f 2 1700000000000000000 z\xc3\xa9.txt\n";
    char *got = listing(h, dirh, "");
    check("a listing of the grant: sorted lines, kinds, sizes, times and a UTF-8 name", got && !strcmp(got, want_root));
    if (got && strcmp(got, want_root)) printf("        got: %s", got);
    got = listing(h, dirh, "b");
    check("a listing below the grant", got && !strcmp(got, "f 5 1700000000000000000 c.txt\n"));
    check("a listing of a file is BAD_REQUEST",
          req(h, TSH_OPEN, dirh, text_ref("a.txt"), 5, 2) == TSH_BAD_REQUEST);
    check("a listing of nothing is NOT_FOUND", req(h, TSH_OPEN, dirh, text_ref("nope"), 4, 2) == TSH_NOT_FOUND);
    check("a listing keeps the path rules", req(h, TSH_OPEN, dirh, text_ref("b/../b"), 6, 2) == TSH_BAD_REQUEST);
    check("a mode past 2 is BAD_REQUEST", req(h, TSH_OPEN, dirh, text_ref("b"), 1, 3) == TSH_BAD_REQUEST);
    int64_t f = req(h, TSH_OPEN, dirh, text_ref("z\xc3\xa9.txt"), 7, 0);
    int64_t buf = put(NULL, 8);
    check("a UTF-8 name opens and reads on every platform",
          f > 0 && req(h, TSH_READ, f, buf, 8, 0) == 2 && !memcmp(bytes(buf), "hi", 2));
    if (f > 0) req(h, TSH_CLOSE, f, 0, 0, 0);
#if !defined(_WIN32)
    char p[1100], q[1100];
    path_of(p, "in");
    path_of(q, "out");
    int linked = symlink("a.txt", p) == 0 && symlink("..", q) == 0;
    got = listing(h, dirh, "");
    check("a link inside the grant is listed as its target; one leading out is not",
          linked && got && strstr(got, "f 3 1700000000000000000 in\n") && !strstr(got, " out\n"));
    unlink(p); unlink(q);
#endif
}

/* Read a watch until every name in `want` has appeared, or 10 s pass. */
static int saw_all(TrineStdHost *h, int64_t w, const char *const *want, int n, int *sorted)
{
    static char seen[65536];
    size_t at = 0;
    seen[0] = 0;
    int64_t list = put(&w, 8), buf = put(NULL, 4096);
    time_t start = time(NULL);                 /* wall time: WAIT sleeps, so CPU time would barely move */
    *sorted = 1;
    for (;;) {
        int all = 1;
        for (int i = 0; i < n; i++) {
            char line[1100];
            snprintf(line, sizeof line, "\n%s\n", want[i]);
            if (!strstr(seen, line)) all = 0;
        }
        if (all) return 1;
        if (time(NULL) - start > 10) return 0;
        if (req(h, TSH_WAIT, list, 1, 500, 0) != 0) continue;
        int64_t got = req(h, TSH_READ, w, buf, 4096, 0);
        if (got <= 0 || at + (size_t)got + 2 >= sizeof seen) continue;
        const char *b = (const char *)bytes(buf);
        const char *prev = NULL;
        size_t plen = 0;
        for (int64_t i = 0, s0 = 0; i < got; i++) {    /* each READ: sorted bytewise, no repeats */
            if (b[i] != '\n') continue;
            const char *line = b + s0;
            size_t len = (size_t)(i - s0);
            if (prev) {
                int c = memcmp(prev, line, plen < len ? plen : len);
                if (c > 0 || (c == 0 && plen >= len)) *sorted = 0;
            }
            prev = line; plen = len; s0 = i + 1;
        }
        seen[at++] = '\n';
        memcpy(seen + at, b, (size_t)got);
        at += (size_t)got;
        seen[at] = 0;
    }
}

static void watch_checks(TrineStdHost *h, int64_t dirh)
{
    int64_t w = req(h, TSH_WATCH, dirh, 0, 0, 0);
    if (w == TSH_UNSUPPORTED) { printf("  skip  WATCH: no watcher on this platform\n"); return; }
    check("WATCH gives a handle above the grants", w >= 4);
    int64_t list = put(&w, 8), buf = put(NULL, 4096);
    /* A watch may also name paths changed just before it started (macOS's FSEvents assigns its events late):
     * the contract is "may have changed", so drain those first. Then nothing is ready, and a WAIT times out. */
    int timed_out = 0;
    for (int i = 0; i < 30 && !timed_out; i++) {
        if (req(h, TSH_WAIT, list, 1, 100, 0) == 1) timed_out = 1;
        else req(h, TSH_READ, w, buf, 4096, 0);
    }
    check("WAIT with nothing ready times out with the list's length", timed_out);
    check("with nothing ready, READ gives 0 at once", req(h, TSH_READ, w, buf, 4096, 0) == 0);
    int sorted, all_sorted = 1;
    write_file("new.txt", "n", 0);
    const char *w1[] = { "new.txt" };
    check("a new file is seen", saw_all(h, w, w1, 1, &sorted)); all_sorted &= sorted;
    write_file("a.txt", "more", 1);
    const char *w2[] = { "a.txt" };
    check("a changed file is seen", saw_all(h, w, w2, 1, &sorted)); all_sorted &= sorted;
    rm_file("new.txt");
    check("a deleted file is seen", saw_all(h, w, w1, 1, &sorted)); all_sorted &= sorted;
    mv("a.txt", "a2.txt");
    const char *w3[] = { "a.txt", "a2.txt" };
    check("a rename is seen at both names", saw_all(h, w, w3, 2, &sorted)); all_sorted &= sorted;
    mk_dir("d2");
    write_file("d2/x.txt", "x", 0);
    const char *w4[] = { "d2" };
    check("a new directory is seen (a directory path: anything below it may have changed)",
          saw_all(h, w, w4, 1, &sorted)); all_sorted &= sorted;
    write_file("m3.txt", "3", 0); write_file("m1.txt", "1", 0); write_file("m2.txt", "2", 0);
    write_file("m3.txt", "33", 0);             /* out of order, and one twice: the set must sort and merge */
    req(h, TSH_WAIT, list, 1, 5000, 0);
#if defined(_WIN32)
    Sleep(500);                                /* let every change arrive before the one READ */
#else
    { struct timespec ts = { 0, 500000000 }; nanosleep(&ts, NULL); }
#endif
    int64_t got = req(h, TSH_READ, w, buf, 4096, 0);
    const char *b = got > 0 ? (const char *)bytes(buf) : "";
    const char *p1 = got > 0 ? strstr(b, "m1.txt\n") : NULL, *p2 = got > 0 ? strstr(b, "m2.txt\n") : NULL;
    const char *p3 = got > 0 ? strstr(b, "m3.txt\n") : NULL;
    check("several changes at once come back as one sorted READ, each once",
          p1 && p2 && p3 && p1 < p2 && p2 < p3 && !strstr(p3 + 1, "m3.txt\n"));
    rm_file("m1.txt"); rm_file("m2.txt"); rm_file("m3.txt");
    check("every READ of a watch is sorted, without repeats", all_sorted);
    write_file("b/c.txt", "again", 0);
    req(h, TSH_WAIT, list, 1, 5000, 0);
    check("a READ too small for one line is BAD_REQUEST", req(h, TSH_READ, w, buf, 1, 0) == TSH_BAD_REQUEST);
    check("CLOSE ends a watch", req(h, TSH_CLOSE, w, 0, 0, 0) == 0);
    check("a closed watch is BAD_HANDLE", req(h, TSH_READ, w, buf, 4096, 0) == TSH_BAD_HANDLE);
    check("WATCH needs a directory handle", req(h, TSH_WATCH, 1, 0, 0, 0) == TSH_BAD_HANDLE);
    rm_file("d2/x.txt"); rm_dir("d2"); mv("a2.txt", "a.txt");
}

static void wait_checks(TrineStdHost *h, int64_t dirh)
{
    int64_t f = req(h, TSH_OPEN, dirh, text_ref("b/c.txt"), 7, 0);
    int64_t pair[2] = { 1, f }, one[1] = { f }, in[1] = { 0 };
    check("a file is always ready", req(h, TSH_WAIT, put(one, 8), 1, -1, 0) == 0);
    int64_t g = req(h, TSH_OPEN, dirh, text_ref("a.txt"), 5, 0), both[2] = { g, f };
    check("when several are ready, the earliest position wins", req(h, TSH_WAIT, put(both, 16), 2, -1, 0) == 0);
    req(h, TSH_CLOSE, g, 0, 0, 0);
    check("standard output cannot be waited on", req(h, TSH_WAIT, put(pair, 16), 2, 0, 0) == TSH_BAD_HANDLE);
    check("standard input not granted is DENIED", req(h, TSH_WAIT, put(in, 8), 1, 0, 0) == TSH_DENIED);
    check("a list longer than its buffer is BAD_REQUEST", req(h, TSH_WAIT, put(one, 8), 2, 0, 0) == TSH_BAD_REQUEST);
    check("65 handles is BAD_REQUEST", req(h, TSH_WAIT, put(NULL, 65 * 8), 65, 0, 0) == TSH_BAD_REQUEST);
    req(h, TSH_CLOSE, f, 0, 0, 0);
    const char *needs = NULL;
    check("reach names wait and watch",
          !strcmp(trine_stdhost_service(TSH_WAIT, &needs), "wait") && !strcmp(needs, "stdin|dir:PATH") &&
          !strcmp(trine_stdhost_service(TSH_WATCH, &needs), "watch") && !strcmp(needs, "dir:PATH"));
}

/* A run with a watch replays from its log, touching nothing; a changed WAIT list diverges. */
static void replay_checks(void)
{
    TrineStdHost *live = trine_stdhost_new();
    int64_t dirh = trine_stdhost_grant_dir(live, root, 0);
    int64_t w = req(live, TSH_WATCH, dirh, 0, 0, 0);
    if (w < 0) { trine_stdhost_free(live); return; }
    int64_t list = put(&w, 8), buf = put(NULL, 4096);
    write_file("r.txt", "r", 0);
    int64_t r1 = req(live, TSH_WAIT, list, 1, 5000, 0);
    int64_t r2 = req(live, TSH_READ, w, buf, 4096, 0);
    char first[4097] = { 0 };
    if (r2 > 0) memcpy(first, bytes(buf), (size_t)r2);
    size_t n; const uint8_t *lg = trine_stdhost_log(live, &n);
    uint8_t *log = malloc(n);
    memcpy(log, lg, n);
    trine_stdhost_free(live);
    rm_file("r.txt");

    TrineStdHost *again = trine_stdhost_new();             /* no grants: everything comes from the log */
    check("a log with WATCH and WAIT is accepted for replay", trine_stdhost_replay(again, log, n) == 0);
    memset(bytes(buf), 0, 4096);
    check("a replay gives the same answers and the same lines",
          req(again, TSH_WATCH, dirh, 0, 0, 0) == w && req(again, TSH_WAIT, list, 1, 5000, 0) == r1 &&
          req(again, TSH_READ, w, buf, 4096, 0) == r2 && !memcmp(bytes(buf), first, (size_t)(r2 > 0 ? r2 : 0)));
    trine_stdhost_free(again);

    TrineStdHost *diverge = trine_stdhost_new();
    trine_stdhost_replay(diverge, log, n);
    int64_t other = w + 1;                                  /* the same buffer, another handle: only d differs */
    memcpy(bytes(list), &other, 8);
    req(diverge, TSH_WATCH, dirh, 0, 0, 0);
    check("a WAIT on a different list diverges", req(diverge, TSH_WAIT, list, 1, 5000, 0) == -1000);
    trine_stdhost_free(diverge);
    free(log);
}

/* ---- WAIT on a piped standard input ----
 * Standard input becomes a pipe, and a thread writes one byte at a time at irregular moments (a busy wait, so
 * they fall anywhere between timer ticks). */
#define NWAKE 9
static int64_t wrote_ns[NWAKE];

static int64_t mono_ns(void)
{
#if defined(_WIN32)
    static LARGE_INTEGER f; LARGE_INTEGER t;
    if (!f.QuadPart) QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&t);
    return (int64_t)((double)t.QuadPart * 1e9 / (double)f.QuadPart);
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
#endif
}

#if defined(_WIN32)
static HANDLE pipe_w;
static void put_byte(void) { DWORD n; WriteFile(pipe_w, "x", 1, &n, NULL); }
static void end_pipe(void) { CloseHandle(pipe_w); }
#else
#include <pthread.h>
static int pipe_w;
static void put_byte(void) { if (write(pipe_w, "x", 1) != 1) printf("  FAIL  pipe write\n"); }
static void end_pipe(void) { close(pipe_w); }
#endif

static void writer_body(void)
{
    for (int i = 0; i < NWAKE; i++) {
        int64_t until = mono_ns() + 30000000 + (int64_t)i * 3700000;
        while (mono_ns() < until) { }
        wrote_ns[i] = mono_ns();
        put_byte();
    }
}
#if defined(_WIN32)
static DWORD WINAPI writer(LPVOID a) { (void)a; writer_body(); return 0; }
#else
static void *writer(void *a) { (void)a; writer_body(); return NULL; }
#endif

static int cmp64(const void *a, const void *b)
{ int64_t x = *(const int64_t *)a, y = *(const int64_t *)b; return (x > y) - (x < y); }

static void stdin_pipe_checks(void)
{
#if defined(_WIN32)
    HANDLE r;                                    /* the C runtime's descriptor 0 too, then the handle it holds */
    int fd0 = CreatePipe(&r, &pipe_w, NULL, 0) ? _open_osfhandle((intptr_t)r, _O_RDONLY | _O_BINARY) : -1;
    if (fd0 < 0 || _dup2(fd0, 0) || !SetStdHandle(STD_INPUT_HANDLE, (HANDLE)_get_osfhandle(0))) {
        check("a pipe", 0);
        return;
    }
    _close(fd0);
#else
    int fd[2];
    if (pipe(fd) || dup2(fd[0], 0) < 0) { check("a pipe", 0); return; }
    close(fd[0]);
    pipe_w = fd[1];
#endif
    TrineStdHost *h = trine_stdhost_new();
    trine_stdhost_grant(h, TSH_G_STDIN, 0);
    int64_t in = 0, list = put(&in, 8), buf = put(NULL, 64), woke[NWAKE], lat[NWAKE];
    int ok;
#if defined(_WIN32)
    HANDLE t = CreateThread(NULL, 0, writer, NULL, 0, NULL);
#else
    pthread_t t;
    pthread_create(&t, NULL, writer, NULL);
#endif
    /* One byte per READ, and a READ only when WAIT says a byte is there. A reader that falls behind gets two bytes
     * at once. */
    int n = 0;
    while (n < NWAKE && req(h, TSH_WAIT, list, 1, 5000, 0) == 0) {
        woke[n] = mono_ns();
        if (req(h, TSH_READ, 0, buf, 1, 0) != 1) break;
        n++;
    }
    ok = n == NWAKE;
#if defined(_WIN32)
    WaitForSingleObject(t, INFINITE); CloseHandle(t);
#else
    pthread_join(t, NULL);
#endif
    for (int i = 0; i < n; i++) lat[i] = woke[i] - wrote_ns[i];
    qsort(lat, (size_t)n, sizeof lat[0], cmp64);
    if (ok) printf("  WAIT on a pipe: wake latency median %.3f ms, worst %.3f ms\n", lat[NWAKE / 2] / 1e6, lat[NWAKE - 1] / 1e6);
    check("WAIT on a piped standard input wakes for each byte, which READ then gives", ok);
    check("WAIT on a pipe wakes when the byte arrives (median latency under 2 ms)", ok && lat[NWAKE / 2] < 2000000);
    end_pipe();
    check("a closed pipe is ready at once, and READ gives 0: the end",
          req(h, TSH_WAIT, list, 1, 5000, 0) == 0 && req(h, TSH_READ, 0, buf, 64, 0) == 0);
    trine_stdhost_free(h);
}

int main(void)
{
    const char *src = ".mem 4194304\n        halt\n";
    size_t nb; char err[256];
    if (trine_assemble(src, strlen(src), &img_bytes, &nb, err, sizeof err) ||
        trine_image_load(&img, img_bytes, nb, err, sizeof err) || trine_vm_new(&vm, img, NULL, NULL, NULL)) {
        printf("  FAIL  setup: %s\n", err);
        return 1;
    }
    make_root();
    write_file("a.txt", "abc", 0);
    write_file("B.txt", "1234", 0);              /* bytewise first, case-blind second: the sort shows */
    mk_dir("b");
    write_file("b/c.txt", "hello", 0);
    write_file("z\xc3\xa9.txt", "hi", 0);
    pin("a.txt"); pin("B.txt"); pin("b/c.txt"); pin("z\xc3\xa9.txt"); pin("b");

    TrineStdHost *h = trine_stdhost_new();
    int64_t dirh = trine_stdhost_grant_dir(h, root, 0);
    check("the scratch directory is granted", dirh == 3);
    listing_checks(h, dirh);
    wait_checks(h, dirh);
    watch_checks(h, dirh);
    trine_stdhost_free(h);
    replay_checks();
    stdin_pipe_checks();                         /* last: standard input stays a pipe for the process */

    write_file("b/c.txt", "", 0);
    rm_file("b/c.txt"); rm_dir("b"); rm_file("a.txt"); rm_file("B.txt"); rm_file("z\xc3\xa9.txt");
#if defined(_WIN32)
    RemoveDirectoryA(root);
#else
    rmdir(root);
#endif
    trine_vm_free(vm);
    trine_image_free(img);
    free(img_bytes);
    printf("serving: %d checks, %d failures\n", checks, fails);
    return fails ? 1 : 0;
}
