/* The standard host, part 3 (SPEC §11.11): WATCH, the paths below a grant
 * that may have changed.
 *
 * A watch does not report what happened, only where to look. Linux, Windows and
 * macOS each report changes differently (separate events, coalesced ones, renames
 * in two halves), but every one of them can say "this path may have changed", so
 * that is the whole contract. A READ gives the set as sorted, deduplicated lines;
 * "*" alone means too much changed to list, and the program rescans. A path that
 * names a directory means anything below it may have changed. Paths a guest could
 * not open (§11.9) are left out, and nothing is seen through a link that leaves the
 * grant, because no watcher here follows links.
 *
 * Linux and Windows live here; macOS (FSEvents) is in watch_mac.c. */
#include "stdhost_int.h"
#include <stdlib.h>
#include <string.h>

#define PEND_MAX 65536u

/* ---- the set ------------------------------------------------------------ */

void tsh_pend_add(TshPend *s, const char *rel, size_t len)
{
    if (s->over || len == 0) return;
    if (tsh_path_check((const uint8_t *)rel, len)) return;      /* a guest could not open it */
    if (s->n == PEND_MAX) { tsh_pend_over(s); return; }
    if (s->n == s->cap) {
        size_t c = s->cap ? s->cap * 2 : 64;
        char **g = realloc(s->p, c * sizeof *g);
        if (!g) { tsh_pend_over(s); return; }
        s->p = g; s->cap = c;
    }
    char *copy = malloc(len + 1);
    if (!copy) { tsh_pend_over(s); return; }
    memcpy(copy, rel, len);
    copy[len] = 0;
    s->p[s->n++] = copy;
}

void tsh_pend_over(TshPend *s)
{
    for (size_t i = 0; i < s->n; i++) free(s->p[i]);
    s->n = 0;
    s->over = 1;                       /* a rescan covers every path */
}

int tsh_pend_has(const TshPend *s) { return s->over || s->n > 0; }

void tsh_pend_free(TshPend *s)
{
    for (size_t i = 0; i < s->n; i++) free(s->p[i]);
    free(s->p);
    memset(s, 0, sizeof *s);
}

static int by_bytes(const void *a, const void *b) { return strcmp(*(char *const *)a, *(char *const *)b); }

int64_t tsh_pend_read(TshPend *s, uint8_t *out, size_t n)
{
    if (s->over) {
        if (n < 2) return TSH_BAD_REQUEST;
        memcpy(out, "*\n", 2);
        s->over = 0;
        return 2;
    }
    if (s->n == 0) return 0;
    qsort(s->p, s->n, sizeof *s->p, by_bytes);
    size_t m = 0;                      /* deduplicate */
    for (size_t i = 0; i < s->n; i++) {
        if (m && !strcmp(s->p[m - 1], s->p[i])) { free(s->p[i]); continue; }
        s->p[m++] = s->p[i];
    }
    s->n = m;
    size_t at = 0, k = 0;
    while (k < s->n) {
        size_t len = strlen(s->p[k]);
        if (at + len + 1 > n) break;
        memcpy(out + at, s->p[k], len);
        out[at + len] = '\n';
        at += len + 1;
        free(s->p[k++]);
    }
    if (k == 0) return TSH_BAD_REQUEST;            /* not even one line fits: 1,026 bytes always do */
    memmove(s->p, s->p + k, (s->n - k) * sizeof *s->p);
    s->n -= k;
    return (int64_t)at;
}

/* ---- Linux: inotify, one watch per directory ------------------------------ */
#if defined(__linux__)
#include <dirent.h>
#include <errno.h>
#include <sys/inotify.h>
#include <sys/stat.h>
#include <unistd.h>

#define MASK (IN_CREATE | IN_DELETE | IN_MODIFY | IN_CLOSE_WRITE | IN_MOVED_FROM | IN_MOVED_TO | IN_ATTRIB | \
              IN_DELETE_SELF | IN_MOVE_SELF)

typedef struct { int wd; char *rel; } Dir;
struct TshWatch { TshPend pend; int fd; char *root; Dir *d; size_t nd, capd; };

static char *rel_join(const char *a, const char *b, size_t blen)
{
    size_t alen = strlen(a);
    char *s = malloc(alen + blen + 2);
    if (!s) return NULL;
    memcpy(s, a, alen);
    size_t at = alen;
    if (alen) s[at++] = '/';
    memcpy(s + at, b, blen);
    s[at + blen] = 0;
    return s;
}

static Dir *dir_of(TshWatch *w, int wd)
{
    for (size_t i = 0; i < w->nd; i++) if (w->d[i].wd == wd) return &w->d[i];
    return NULL;
}

/* Watch `rel` and every directory below it (links are not followed). -1 if one
 * could not be watched (the system's limit on watches, or memory). */
static int add_tree(TshWatch *w, const char *rel)
{
    char *path = *rel ? tsh_join(w->root, rel) : rel_join("", w->root, strlen(w->root));
    char *copy = rel_join("", rel, strlen(rel));
    int wd = path && copy ? inotify_add_watch(w->fd, path, MASK | IN_ONLYDIR | IN_DONT_FOLLOW) : -1;
    if (wd < 0) { free(path); free(copy); return -1; }
    Dir *d = dir_of(w, wd);
    if (d) { free(d->rel); d->rel = copy; }
    else {
        if (w->nd == w->capd) {
            size_t c = w->capd ? w->capd * 2 : 16;
            Dir *g = realloc(w->d, c * sizeof *g);
            if (!g) { free(copy); free(path); return -1; }
            w->d = g; w->capd = c;
        }
        w->d[w->nd++] = (Dir){ wd, copy };
    }
    int rc = 0;
    DIR *dp = opendir(path);
    struct dirent *de;
    while (dp && (de = readdir(dp)) != NULL) {
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
        char *child = tsh_join(path, de->d_name);
        struct stat st;
        if (child && lstat(child, &st) == 0 && S_ISDIR(st.st_mode)) {
            char *crel = rel_join(rel, de->d_name, strlen(de->d_name));
            if (!crel || add_tree(w, crel)) rc = -1;
            free(crel);
        }
        free(child);
    }
    if (dp) closedir(dp);
    free(path);
    return rc;
}

int64_t tsh_watch_open(const char *real, TshWatch **out)
{
    TshWatch *w = calloc(1, sizeof *w);
    if (!w) return TSH_IO;
    w->fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    w->root = rel_join("", real, strlen(real));
    if (w->fd < 0 || !w->root) { tsh_watch_close(w); return TSH_IO; }
    if (add_tree(w, "")) { tsh_watch_close(w); return TSH_LIMIT; }   /* past the system's watches */
    *out = w;
    return 0;
}

void tsh_watch_close(TshWatch *w)
{
    if (!w) return;
    if (w->fd >= 0) close(w->fd);
    for (size_t i = 0; i < w->nd; i++) free(w->d[i].rel);
    free(w->d); free(w->root);
    tsh_pend_free(&w->pend);
    free(w);
}

/* a name that is a link whose real place is outside the grant, or nowhere. OPEN denies it and
 * a listing hides it, so a watch does not name it. */
static int link_out(TshWatch *w, const char *rel)
{
#ifdef TRINE_HOST_CTL_WATCHLINK    /* CONTROL ONLY when defined: every name is named */
    (void)w; (void)rel;
    return 0;
#else
    char *full = tsh_join(w->root, rel);
    struct stat st;
    int out = full && lstat(full, &st) == 0 && S_ISLNK(st.st_mode) && tsh_reach_root(w->root, full, 0) == TSH_DENIED;
    free(full);
    return out;
#endif
}

int tsh_watch_ready(TshWatch *w)
{
    _Alignas(struct inotify_event) char buf[65536];
    for (;;) {
        ssize_t got = read(w->fd, buf, sizeof buf);
        if (got <= 0) break;                                   /* EAGAIN: drained */
        for (char *p = buf; p < buf + got; ) {
            struct inotify_event *ev = (struct inotify_event *)p;
            p += sizeof *ev + ev->len;
            if (ev->mask & IN_Q_OVERFLOW) {
                tsh_pend_over(&w->pend);
#ifndef TRINE_HOST_CTL_NOREWALK    /* CONTROL ONLY when defined: the tree is not walked again */
                add_tree(w, "");       /* a directory made while events were lost is watched */
#endif
                continue;
            }
            Dir *d = dir_of(w, ev->wd);
            if (!d) continue;
            if (ev->mask & IN_IGNORED) { free(d->rel); *d = w->d[--w->nd]; continue; }
            if (ev->len && ev->name[0]) {
                char *rel = rel_join(d->rel, ev->name, strlen(ev->name));
                if (!rel) { tsh_pend_over(&w->pend); continue; }
                if (link_out(w, rel)) { free(rel); continue; }
                tsh_pend_add(&w->pend, rel, strlen(rel));
                if ((ev->mask & IN_ISDIR) && (ev->mask & (IN_CREATE | IN_MOVED_TO)) && add_tree(w, rel))
                    tsh_pend_over(&w->pend);           /* a new directory past the limit: rescan */
                free(rel);
            } else if (ev->mask & (IN_DELETE_SELF | IN_MOVE_SELF)) {
                if (d->rel[0]) tsh_pend_add(&w->pend, d->rel, strlen(d->rel));
                else tsh_pend_over(&w->pend);                  /* the grant itself went away */
            }
        }
    }
    return tsh_pend_has(&w->pend);
}

int64_t tsh_watch_read(TshWatch *w, uint8_t *p, size_t n) { tsh_watch_ready(w); return tsh_pend_read(&w->pend, p, n); }
int tsh_watch_fd(TshWatch *w) { return w->fd; }

/* ---- Windows: ReadDirectoryChangesW over the whole tree -------------------- */
#elif defined(_WIN32)
#include <windows.h>

#define FILTER (FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_DIR_NAME | FILE_NOTIFY_CHANGE_SIZE | \
                FILE_NOTIFY_CHANGE_LAST_WRITE | FILE_NOTIFY_CHANGE_CREATION)

struct TshWatch { TshPend pend; HANDLE dir, ev; OVERLAPPED ov; int armed; char *root; DWORD buf[16384]; };

/* a name that is a link (a junction, a symbolic link) whose real place is outside the grant, or
 * nowhere. OPEN denies it and a listing hides it, so a watch does not name it. `rel` as Windows gave it. */
static int link_out(TshWatch *w, const char *rel)
{
#ifdef TRINE_HOST_CTL_WATCHLINK    /* CONTROL ONLY when defined: every name is named */
    (void)w; (void)rel;
    return 0;
#else
    char *full = w->root ? tsh_join(w->root, rel) : NULL;
    DWORD a = full ? tsh_attrs(full) : INVALID_FILE_ATTRIBUTES;
    int out = a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_REPARSE_POINT) &&
              tsh_reach_root(w->root, full, 0) == TSH_DENIED;
    free(full);
    return out;
#endif
}

static void arm(TshWatch *w)
{
    ResetEvent(w->ev);
    memset(&w->ov, 0, sizeof w->ov);
    w->ov.hEvent = w->ev;
    w->armed = ReadDirectoryChangesW(w->dir, w->buf, sizeof w->buf, TRUE, FILTER, NULL, &w->ov, NULL) != 0;
    if (!w->armed) tsh_pend_over(&w->pend);
}

int64_t tsh_watch_open(const char *real, TshWatch **out)
{
    TshWatch *w = calloc(1, sizeof *w);
    wchar_t *wide = tsh_wide(real);
    if (!w || !wide) { free(w); free(wide); return TSH_IO; }
    w->root = malloc(strlen(real) + 1);
    if (w->root) strcpy(w->root, real);
    w->dir = CreateFileW(wide, FILE_LIST_DIRECTORY, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                         OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED, NULL);
    free(wide);
    w->ev = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (w->dir == INVALID_HANDLE_VALUE || !w->ev) { tsh_watch_close(w); return TSH_IO; }
    arm(w);
    if (!w->armed) { tsh_watch_close(w); return TSH_IO; }
    *out = w;
    return 0;
}

void tsh_watch_close(TshWatch *w)
{
    if (!w) return;
    if (w->armed) {                    /* the buffer must not be written after it is freed */
        DWORD got;
        CancelIoEx(w->dir, &w->ov);
        GetOverlappedResult(w->dir, &w->ov, &got, TRUE);
    }
    if (w->dir && w->dir != INVALID_HANDLE_VALUE) CloseHandle(w->dir);
    if (w->ev) CloseHandle(w->ev);
    tsh_pend_free(&w->pend);
    free(w->root);
    free(w);
}

int tsh_watch_ready(TshWatch *w)
{
    while (w->armed && WaitForSingleObject(w->ev, 0) == WAIT_OBJECT_0) {
        DWORD got = 0;
        if (!GetOverlappedResult(w->dir, &w->ov, &got, FALSE) || got == 0) tsh_pend_over(&w->pend);  /* overflowed */
        else {
            const uint8_t *p = (const uint8_t *)w->buf;
            for (;;) {
                const FILE_NOTIFY_INFORMATION *fi = (const FILE_NOTIFY_INFORMATION *)p;
                char *rel = tsh_utf8(fi->FileName, (int)(fi->FileNameLength / sizeof(WCHAR)));
                if (rel) {
                    if (!link_out(w, rel)) {
                        for (char *c = rel; *c; c++) if (*c == '\\') *c = '/';
                        tsh_pend_add(&w->pend, rel, strlen(rel));
                    }
                    free(rel);
                }
                if (!fi->NextEntryOffset) break;
                p += fi->NextEntryOffset;
            }
        }
        arm(w);
    }
    return tsh_pend_has(&w->pend);
}

int64_t tsh_watch_read(TshWatch *w, uint8_t *p, size_t n) { tsh_watch_ready(w); return tsh_pend_read(&w->pend, p, n); }
void *tsh_watch_handle(TshWatch *w) { return w->ev; }

/* ---- elsewhere: no watcher (macOS has its own file) ------------------------ */
#elif !defined(__APPLE__)
struct TshWatch { TshPend pend; };
int64_t tsh_watch_open(const char *real, TshWatch **out) { (void)real; (void)out; return TSH_UNSUPPORTED; }
void tsh_watch_close(TshWatch *w) { (void)w; }
int tsh_watch_ready(TshWatch *w) { (void)w; return 0; }
int64_t tsh_watch_read(TshWatch *w, uint8_t *p, size_t n) { (void)w; (void)p; (void)n; return 0; }
int tsh_watch_fd(TshWatch *w) { (void)w; return -1; }
#endif
