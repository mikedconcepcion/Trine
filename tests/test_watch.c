/* A watch (SPEC 11.11) when the granted directory itself is moved, deleted, replaced, or away and back
 * between two looks. No name of anything made in it outside its place may be given; what is made in it at its place
 * must be.
 * The host's own calls (stdhost_int.h) on a scratch tree, on every system: the one Windows, Linux and macOS share.
 *
 * Two answers are asked for: `*` (look again yourself), and a name. Systems report at different speeds, so each step
 * asks for up to 3 s until what must come has come; and a name that must never come is looked for in all that came.
 * WSL 1 lets no watched directory be moved: there the program says "refused" and ends with 0. On macOS only a name that
 * must not come is a failure: what else FSEvents says of these steps, and when, is not promised by its documents, and
 * where it differs a line "note" is printed. */
#include "../host/stdhost.h"
#include "../host/stdhost_int.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if defined(_WIN32)
#include <windows.h>
#include <direct.h>
#define MKDIR(p) _mkdir(p)
#define RMDIR(p) _rmdir(p)
static void nap(int ms) { Sleep((DWORD)ms); }
static int move(const char *a, const char *b) { return MoveFileExA(a, b, 0) ? 0 : -1; }
#else
#include <poll.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#define MKDIR(p) mkdir(p, 0777)
#define RMDIR(p) rmdir(p)
static void nap(int ms) { struct timespec t = { ms / 1000, (ms % 1000) * 1000000L }; nanosleep(&t, NULL); }
static int move(const char *a, const char *b) { return rename(a, b); }
#endif

static int fails, checks;
static void check(const char *what, int ok, const char *got)
{
    checks++;
    if (ok) return;
    fails++;
    printf("  FAIL  %s: '%.300s'\n", what, got);
}

/* What must come: a failure if it has not, but on macOS a note. */
static void comes(const char *what, int ok, const char *got)
{
#if defined(__APPLE__)
    checks++;
    if (!ok) printf("  note  %s: '%.300s'\n", what, got);
#else
    check(what, ok, got);
#endif
}

/* FSEvents may tell of an earlier change once more, and late: there an old name is no fault, only one that is new. */
#if defined(__APPLE__)
#define LATE 1
#else
#define LATE 0
#endif

static char root[600], all[65536];
static const char *at(const char *rel)
{
    static char b[4][700];
    static int k;
    k = (k + 1) & 3;
    snprintf(b[k], sizeof b[k], "%s/%s", root, rel);
    return b[k];
}
static void touch(const char *rel) { FILE *f = fopen(at(rel), "wb"); if (f) { fputc('x', f); fclose(f); } }

/* All the watch gives until `want` (a whole line) has come, or 3 s are over, or, with no `want`, for `ms`: in `all`. */
static int hear(TshWatch *w, const char *want, int ms)
{
    size_t n = 0;
    int found = 0;
    all[n++] = '\n'; all[n] = 0;
    for (int t = 0; t <= (want ? 3000 : ms) && !found; t += 20) {
        int64_t g;
        while (n < sizeof all - 5000 && (g = tsh_watch_read(w, (uint8_t *)all + n, 4096)) > 0) {
            n += (size_t)g;
            all[n] = 0;
        }
        if (want) {
            char line[200];
            snprintf(line, sizeof line, "\n%s\n", want);
            found = strstr(all, line) != NULL;
        }
        if (!found) nap(20);
    }
    return found;
}
/* What a WAIT sleeps on, once the watch has nothing more to say: 1 if it is woken within 3 s. */
static int wakes(TshWatch *w)
{
#if defined(_WIN32)
    return WaitForSingleObject((HANDLE)tsh_watch_handle(w), 3000) == WAIT_OBJECT_0;
#else
    struct pollfd p = { tsh_watch_fd(w), POLLIN, 0 };
    return poll(&p, 1, 3000) > 0;
#endif
}
static int named(const char *part) { return strstr(all, part) != NULL; }

/* Every file any step makes, wherever a move has taken it, and the directories: also what a run cut short left. */
static void clear(void)
{
    const char *files[] = { "IN", "N1", "N2", "N3", "N4", "N5", "OUT1", "OUT2", "OUT3", "OUT5", "SIDE" };
    const char *dirs[] = { "p2/g/sub", "p2/g", "p2", "p/g/sub", "p/g", "p/side", "p", "out/g/sub", "out/g",
                           "out/old/sub", "out/old", "out" };
    for (size_t d = 0; d < sizeof dirs / sizeof *dirs; d++) {
        for (size_t f = 0; f < sizeof files / sizeof *files; f++) {
            char rel[64];
            snprintf(rel, sizeof rel, "%s/%s", dirs[d], files[f]);
            remove(at(rel));
        }
        RMDIR(at(dirs[d]));
    }
}

int main(int argc, char **argv)
{
    snprintf(root, sizeof root, "%s", argc > 1 ? argv[1] : "build/watch-test");
    clear();
    MKDIR(root); MKDIR(at("p")); MKDIR(at("p/g")); MKDIR(at("p/g/sub")); MKDIR(at("out"));
    char *real = tsh_realdir(at("p/g"));
    TshWatch *w = NULL;
    if (!real || tsh_watch_open(real, &w)) { printf("  FAIL  no watch on the scratch tree\n"); return 1; }
    nap(300);                                                  /* macOS reports late what was made just before */
    hear(w, NULL, 200);
    touch("p/g/sub/IN");
    check("a file below the grant is named", hear(w, "sub/IN", 0), all);

    if (move(at("p/g"), at("out/g"))) { printf("refused\n"); tsh_watch_close(w); free(real); return 0; }
    comes("the grant moved away: *", hear(w, "*", 0), all);
    touch("out/g/OUT1"); touch("out/g/sub/OUT1");
    hear(w, NULL, 400);
    check("what is made in it there is named by nobody", !named("OUT") && (LATE || !named("sub")), all);
    remove(at("out/g/sub/OUT1"));
    move(at("out/g"), at("p/g"));
    comes("a WAIT that sleeps is woken when it is back", wakes(w), "");
    comes("moved back: *", hear(w, "*", 0), all);
    hear(w, NULL, 200);
    touch("p/g/N1");
    comes("and heard again", hear(w, "N1", 0), all);

    hear(w, NULL, 200);
    move(at("p/g"), at("out/g")); touch("out/g/OUT2"); remove(at("out/g/OUT2")); move(at("out/g"), at("p/g"));
    comes("away and back between two looks: *", hear(w, "*", 0), all);
    int early = named("OUT");
    hear(w, NULL, 400);
    check("a file made and removed there is named by nobody", !early && !named("OUT"), all);
    touch("p/g/N2");
    comes("and heard after that", hear(w, "N2", 0), all);

    hear(w, NULL, 200);
    if (!move(at("p"), at("p2"))) {                            /* Windows refuses: a directory below it is open */
        touch("p2/g/OUT5"); remove(at("p2/g/OUT5")); move(at("p2"), at("p"));
        comes("the directory above it away and back: *", hear(w, "*", 0), all);
        early = named("OUT");
        hear(w, NULL, 400);
        check("a file made and removed in the grant meanwhile is named by nobody", !early && !named("OUT"), all);
        touch("p/g/N5");
        comes("and heard after that too", hear(w, "N5", 0), all);
    }

    hear(w, NULL, 200);
    move(at("p/g"), at("out/old"));
    comes("moved away again: *", hear(w, "*", 0), all);
    hear(w, NULL, 200);
    MKDIR(at("p/g"));
#if defined(_WIN32)                                            /* on Linux it does not: SPEC 11.11 */
    check("a WAIT that sleeps is woken by another directory in its place", wakes(w), "");
#endif
    comes("another directory in its place: *", hear(w, "*", 0), all);
    hear(w, NULL, 200);
    touch("out/old/OUT3"); touch("p/g/N3");
    comes("a file in the new one is named", hear(w, "N3", 0), all);
    early = named("OUT");
    hear(w, NULL, 400);
    check("one in the old one is not", !early && !named("OUT"), all);

    remove(at("p/g/N3"));
    hear(w, NULL, 200);
    RMDIR(at("p/g"));
    comes("the grant deleted: *", hear(w, "*", 0), all);
    MKDIR(at("p/g"));
    comes("made anew: *", hear(w, "*", 0), all);
    hear(w, NULL, 200);
    touch("p/g/N4");
    comes("a file in it is named", hear(w, "N4", 0), all);

    hear(w, NULL, 200);
    MKDIR(at("p/side")); touch("p/SIDE");                      /* beside the grant: not the program's to know */
    hear(w, NULL, 400);
    check("nothing beside the grant is told", LATE ? !named("side") && !named("SIDE") : !strcmp(all, "\n"), all);
    remove(at("p/SIDE"));

    tsh_watch_close(w);
    free(real);
    clear();
    RMDIR(root);
    printf("%d checks, %d failed\n", checks, fails);
    return fails != 0;
}
