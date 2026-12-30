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

typedef struct { int wd; char *rel; unsigned walk; } Dir;          /* walk: the last walk that met it */
struct TshWatch {
    TshPend pend; int fd; char *root; Dir *d; size_t nd, capd; unsigned walk;
    int owed;                   /* the next drain walks first: 1 to say `*` in any case, 2 once a walk succeeds again */
    int away;                   /* the grant's path leads to no directory now */
    dev_t dev; ino_t ino;       /* the directory it led to when last walked */
    int late;                   /* The tree was walked and the queue not empty since: `*`, and no names */
    int lame;                   /* the last walk of the tree, or one since, left something unwatched */
    unsigned drops;             /* watches taken away */
    int *up; size_t nup;        /* The watches of the directories above the grant; -1: not watched */
    uint64_t above;             /* and when those that are not last changed (above) */
};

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

static int gone(int e) { return e == ENOENT || e == ENOTDIR; }

/* A walk that failed at `rel` for want of descriptors or memory, not of permission or watches, is tried
 * again; at the grant itself whatever the reason, for then nothing would ever be heard again. */
static int lacking(TshWatch *w, const char *rel, int e)
{
    w->lame = 1;
    if (!w->owed && (!*rel || e == EMFILE || e == ENFILE || e == ENOMEM)) w->owed = 2;
    return -1;
}

/* Watch `rel` and every directory below it (links are not followed). -1 if one
 * could not be watched (the system's limit on watches, or memory); one that is
 * gone by now is no failure: its parent's events say so. A directory
 * is closed before the ones in it are opened: one descriptor, however deep. */
static int add_tree(TshWatch *w, const char *rel)
{
    char *path = *rel ? tsh_join(w->root, rel) : rel_join("", w->root, strlen(w->root));
    char *copy = rel_join("", rel, strlen(rel));
    int wd = path && copy ? inotify_add_watch(w->fd, path, MASK | IN_ONLYDIR | IN_DONT_FOLLOW) : -1;
    if (wd < 0) {
        int e = path && copy ? errno : ENOMEM;
        free(path); free(copy);
        return *rel && gone(e) ? 0 : lacking(w, rel, e);
    }
    Dir *d = dir_of(w, wd);
    if (d) { free(d->rel); d->rel = copy; d->walk = w->walk; }
    else {
        if (w->nd == w->capd) {
            size_t c = w->capd ? w->capd * 2 : 16;
            Dir *g = realloc(w->d, c * sizeof *g);
            if (!g) { free(copy); free(path); return lacking(w, rel, ENOMEM); }
            w->d = g; w->capd = c;
        }
        w->d[w->nd++] = (Dir){ wd, copy, w->walk };
    }
    DIR *dp = opendir(path);
    int rc = dp || gone(errno) ? 0 : lacking(w, rel, errno);   /* What is in it is not known */
    struct dirent *de;
    char **sub = NULL;
    size_t n = 0, cap = 0;
    while (dp && (de = readdir(dp)) != NULL) {
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
        char *child = tsh_join(path, de->d_name);
        struct stat st;
        if (!child) rc = lacking(w, rel, ENOMEM);
        else if (lstat(child, &st)) {                          /* Perhaps a directory; WATCH lets it pass */
            if (w->walk && !gone(errno) && errno != ENAMETOOLONG) rc = lacking(w, rel, errno);
        } else if (S_ISDIR(st.st_mode)) {
            if (n == cap) {
                char **g = realloc(sub, (cap ? cap * 2 : 16) * sizeof *g);
                if (g) { sub = g; cap = cap ? cap * 2 : 16; }
            }
            char *crel = n < cap ? rel_join(rel, de->d_name, strlen(de->d_name)) : NULL;
            if (crel) sub[n++] = crel;
            else rc = lacking(w, rel, ENOMEM);
        }
        free(child);
    }
    if (dp) closedir(dp);
    free(path);
    for (size_t i = 0; i < n; i++) { if (add_tree(w, sub[i])) rc = -1; free(sub[i]); }
    free(sub);
    return rc;
}

/* Of the directories watched at `rel` and below it, those the last walk did not
 * meet are watched no longer. A watch follows the directory, not its name: one moved out of the grant would go on being
 * reported, under the path it had. What the queue still holds of a watch taken away names no directory: dropped. */
static void drop_unmet(TshWatch *w, const char *rel)
{
#ifdef TRINE_HOST_CTL_WATCHSTAY     /* CONTROL ONLY when defined: a directory moved away stays watched, as before */
    (void)w; (void)rel;
#else
    size_t len = strlen(rel);
    for (size_t i = w->nd; i-- > 0; ) {
        const char *r = w->d[i].rel;
        if (w->d[i].walk == w->walk || strncmp(r, rel, len) || (len && r[len] && r[len] != '/')) continue;
        inotify_rm_watch(w->fd, w->d[i].wd);        /* refused when the directory is gone, and its watch with it */
        free(w->d[i].rel);
        w->d[i] = w->d[--w->nd];
        w->drops++;
    }
#endif
}

/* Is every part of `path` from its '/' at i on a directory now, and none of them a link? The system follows a link in
 * the middle of a path whatever is asked of it, and what is behind one is not the grant's. 1, and `st` the whole
 * path's; 0 if not; -1 if that may not be known (a directory above it that may not be searched). */
static int all_dirs(char *path, size_t i, struct stat *st)
{
    for (;;) {
        i++;                                                   /* past the '/' */
        while (path[i] && path[i] != '/') i++;
        char c = path[i];
        path[i] = 0;
        int ok = lstat(path, st) == 0 ? S_ISDIR(st->st_mode) : gone(errno) ? 0 : -1;
        path[i] = c;
        if (ok <= 0 || !c) return ok;
    }
}

/* Something happened to the directory `rel` (""; the grant): made, gone, moved, exchanged, or not known. An
 * event says what was; what is there now is what is watched. So: walked if it is there, each directory met keeping the
 * watch it has or getting one, and after that (taking a watch away puts an event on the queue, and all of a
 * large tree's would fill it again) those not met watched no longer. Their places may be the ones the walk lacked, so
 * after a failure it walks once more. -1 if a directory there now is not watched. Of one that `left`, the
 * watches go first, also if it is back: the queue may hold what happened to it elsewhere. And of the whole tree: what
 * the queue holds may be from before, so nothing is named until it has been empty (tsh_watch_ready). */
static int resync(TshWatch *w, const char *rel, int left)
{
    int rc = 0;
    char *path = *rel ? tsh_join(w->root, rel) : NULL;
    w->walk++;
    if (left) drop_unmet(w, rel);
    if (!*rel) { w->late = 1; w->lame = 0; }
    for (int pass = 0; pass < 2; pass++) {
        struct stat st;
        int there = path ? all_dirs(path, strlen(w->root), &st) : *rel ? lacking(w, rel, ENOMEM) : 1;
        rc = there > 0 ? add_tree(w, rel) : there;
        if (pass == 0) drop_unmet(w, rel);
        if (!rc) break;
    }
    free(path);
    return rc;
}

/* The directories above the grant, each watched for its own move and nothing else: one that is moved away
 * and back between two drains leaves no other trace, and what was made in the grant meanwhile would be named. A walk
 * follows, which gives one that a bind mount shows below the grant too its own events again. */
static void watch_up(TshWatch *w)
{
#ifndef TRINE_HOST_CTL_WATCHSTAY    /* CONTROL ONLY when defined: nothing above the grant is watched, as before */
    size_t n = 0, cap = 1, was = w->nup;
    for (const char *p = w->root; *p; p++) cap += *p == '/';
    int *up = malloc(cap * sizeof *up), *old = w->up;
    if (!up) return;                                           /* the ones there are stay */
    for (char *p = w->root + 1; *p; p++) {
        if (*p != '/') continue;
        *p = 0;
        up[n++] = inotify_add_watch(w->fd, w->root, IN_MOVE_SELF | IN_ONLYDIR | IN_DONT_FOLLOW);
        *p = '/';
    }
    w->up = up; w->nup = n;
    for (size_t i = 0; i < was; i++) {
        size_t k = 0;
        while (k < n && up[k] != old[i]) k++;
        if (k == n && !dir_of(w, old[i])) inotify_rm_watch(w->fd, old[i]);
    }
    free(old);
#else
    (void)w;
#endif
}

/* One that the user may not read, or past the system's watches, is not watched. Its move changes its ctime, and so does
 * what is made in it: any change of those is taken for a move. 0 if all are watched. */
static uint64_t above(TshWatch *w)
{
    uint64_t s = 0;
    size_t k = 0;
    for (char *p = w->root + 1; *p && k < w->nup; p++) {
        struct stat st;
        if (*p != '/' || w->up[k++] >= 0) continue;
        *p = 0;
        if (lstat(w->root, &st) == 0) s = (s + (uint64_t)st.st_ctim.tv_sec) * 1000003u + (uint64_t)st.st_ctim.tv_nsec;
        *p = '/';
    }
    return s;
}

static int is_up(const TshWatch *w, int wd)
{
    for (size_t i = 0; i < w->nup; i++) if (w->up[i] == wd) return 1;
    return 0;
}

/* Does the grant's path still lead to the directory that is watched? inotify tells of a directory that it
 * was moved or deleted, but not of its parent's move, and never of what has taken its place. So each drain looks, and
 * once more, when the queue is empty, if the directory said so itself (`told`: a new one may have got the old one's
 * number; what is on the queue until then is of no use: a whole walk follows). Nothing there: a
 * `*`, and until there is, nothing is named; the watches stay, so that one that comes back wakes a WAIT. A
 * link anywhere in the path leads elsewhere (the path was the real one), and a drain that read anything looks again at
 * its end, before a name is given. */
static void look(TshWatch *w, int told)
{
    struct stat st;
    if (all_dirs(w->root, 0, &st) <= 0) {
        if (!w->away) tsh_pend_over(&w->pend);
        w->away = 1;
        return;
    }
    if (!told && !w->away && st.st_dev == w->dev && st.st_ino == w->ino && above(w) == w->above) return;
    watch_up(w);                                               /* before the walk: a move from now on is told */
    w->above = above(w);
    w->dev = st.st_dev; w->ino = st.st_ino;
    w->away = w->owed = 0;
    tsh_pend_over(&w->pend);
    resync(w, "", 0);
}

int64_t tsh_watch_open(const char *real, TshWatch **out)
{
    TshWatch *w = calloc(1, sizeof *w);
    if (!w) return TSH_IO;
    w->fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    w->root = rel_join("", real, strlen(real));
    if (w->fd < 0 || !w->root) { tsh_watch_close(w); return TSH_IO; }
    watch_up(w);
    w->above = above(w);
    struct stat st;
    if (lstat(w->root, &st) == 0) { w->dev = st.st_dev; w->ino = st.st_ino; }
    if (add_tree(w, "")) { tsh_watch_close(w); return TSH_LIMIT; }   /* past the system's watches */
    *out = w;
    return 0;
}

void tsh_watch_close(TshWatch *w)
{
    if (!w) return;
    if (w->fd >= 0) close(w->fd);
    for (size_t i = 0; i < w->nd; i++) free(w->d[i].rel);
    free(w->d); free(w->root); free(w->up);
    tsh_pend_free(&w->pend);
    free(w);
}

/* A name that is a link whose real place is outside the grant, or nowhere. OPEN denies it and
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
    int walks = 0, seen = 0, told = 0;                     /* told: the grant's own directory says that it moved */
    if (w->late) tsh_pend_over(&w->pend);
    look(w, 0);
    if (w->owed && !w->away) {
        int said = w->owed == 2;
        unsigned was = w->drops;
        w->owed = 0; walks = 1;                                /* said before, owed again, and nothing lost: silence */
        if (!resync(w, "", 0) || !w->owed || !said || w->drops != was) tsh_pend_over(&w->pend);
    }
    for (int reads = 0; reads < 64; reads++) {             /* A writer that goes on is no reason to stay */
        ssize_t got = read(w->fd, buf, sizeof buf);
        if (got <= 0 && !told) { w->late = 0; break; }         /* EAGAIN: drained */
        if (got <= 0) {                                        /* one look, however often it moved */
            if (++walks > 2) break;
            told = 0;
            look(w, 1);
            continue;
        }
        seen = 1;
        for (char *p = buf; p < buf + got && !told; ) {
            struct inotify_event *ev = (struct inotify_event *)p;
            p += sizeof *ev + ev->len;
            if (ev->mask & IN_Q_OVERFLOW) {
                if (w->away) continue;
                tsh_pend_over(&w->pend);
#ifndef TRINE_HOST_CTL_NOREWALK    /* CONTROL ONLY when defined: the tree is not walked again */
                /* A directory made meanwhile is watched, one that left is not.
                 * a third time in one READ, the writer outruns the walk: `*` now, and the next READ walks */
                if (++walks > 2) { w->owed = 1; goto out; }
                resync(w, "", 0);
#endif
                continue;
            }
            Dir *d = dir_of(w, ev->wd);
            if ((ev->mask & IN_MOVE_SELF) && is_up(w, ev->wd)) { told = 1; continue; }
            if (!d) continue;
            int top = !d->rel[0];
            if (ev->mask & IN_IGNORED) { free(d->rel); *d = w->d[--w->nd]; if (top) told = 1; continue; }
            if (top && (ev->mask & (IN_DELETE_SELF | IN_MOVE_SELF))) { told = 1; continue; }
            if (w->away) continue;
            if (ev->len && ev->name[0]) {
                char *rel = rel_join(d->rel, ev->name, strlen(ev->name));
                if (!rel) { tsh_pend_over(&w->pend); continue; }
                /* A directory that is gone is named whatever has its name now, which may be a link to where
                 * it went. And what is watched is what is there now */
                int dir = (ev->mask & IN_ISDIR) != 0, left = dir && (ev->mask & (IN_MOVED_FROM | IN_DELETE));
                if (left || !link_out(w, rel)) tsh_pend_add(&w->pend, rel, strlen(rel));
                unsigned walk = IN_CREATE | IN_DELETE | IN_MOVED_FROM | IN_MOVED_TO | (w->lame ? IN_ATTRIB : 0);
                if (dir && (ev->mask & walk) && resync(w, rel, left))
                    tsh_pend_over(&w->pend);           /* a new directory past the limit: rescan */
                free(rel);
            } else if (ev->mask & (IN_DELETE_SELF | IN_MOVE_SELF)) {
                tsh_pend_add(&w->pend, d->rel, strlen(d->rel));
#ifndef TRINE_HOST_CTL_WATCHSTAY
                /* It moved, and is still watched: a walk met it in a new directory before its move was read.
                 * It may have been outside since: its watches, and those below it, hold what happened there */
                if (!(ev->mask & IN_MOVE_SELF)) continue;
                char *rel = rel_join("", d->rel, strlen(d->rel));
                if (!rel || resync(w, rel, 1)) tsh_pend_over(&w->pend);
                free(rel);
#endif
            }
        }
    }
out:
    if (seen) look(w, told);                               /* told: no look was left for it in the loop */
    return tsh_pend_has(&w->pend);
}

int64_t tsh_watch_read(TshWatch *w, uint8_t *p, size_t n) { tsh_watch_ready(w); return tsh_pend_read(&w->pend, p, n); }
int tsh_watch_fd(TshWatch *w) { return w->fd; }

/* ---- Windows: ReadDirectoryChangesW over the whole tree -------------------- */
#elif defined(_WIN32)
#include <windows.h>

#define FILTER (FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_DIR_NAME | FILE_NOTIFY_CHANGE_SIZE | \
                FILE_NOTIFY_CHANGE_LAST_WRITE | FILE_NOTIFY_CHANGE_CREATION)

/* Windows ties a watch to the directory, not to its name, and says nothing when that directory is moved
 * itself. So its parent is watched too, for the names of directories alone (`up`), and every drain asks where the open
 * directory is now: its final path must be what it was (`now`: the grant's path, but for the case of its letters).
 * While a directory is open the system lets no directory above it be renamed. */
struct TshWatch {
    TshPend pend; HANDLE dir, up, ev;
    OVERLAPPED ov, upov; int armed, uparmed;
    int away;                          /* the grant's path leads to no directory of its own now: `dir` is not open */
    int blind;                         /* the parent is not watched: a move out and back would not be seen: `*` alone */
    char *root, *now;
    DWORD buf[16384], upbuf[4096];
};

/* A name that is a link (a junction, a symbolic link) whose real place is outside the grant, or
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

/* One event serves both reads, and arming either clears it: a drain that armed one looks at both again before it
 * ends. */
static int arm(TshWatch *w)
{
    ResetEvent(w->ev);
    memset(&w->ov, 0, sizeof w->ov);
    w->ov.hEvent = w->ev;
    return w->armed = ReadDirectoryChangesW(w->dir, w->buf, sizeof w->buf, TRUE, FILTER, NULL, &w->ov, NULL) != 0;
}

static int arm_up(TshWatch *w)
{
    ResetEvent(w->ev);
    memset(&w->upov, 0, sizeof w->upov);
    w->upov.hEvent = w->ev;
    return w->uparmed = ReadDirectoryChangesW(w->up, w->upbuf, sizeof w->upbuf, FALSE, FILE_NOTIFY_CHANGE_DIR_NAME,
                                              NULL, &w->upov, NULL) != 0;
}

static HANDLE open_dir(const char *path)
{
    wchar_t *wide = tsh_wide(path);
    HANDLE h = !wide ? INVALID_HANDLE_VALUE :
        CreateFileW(wide, FILE_LIST_DIRECTORY, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                    OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED, NULL);
    free(wide);
    return h;
}

/* A read cancelled, and waited for: its buffer must not be written after it is freed or used again. The event may have
 * been set by the other read, so the read itself is asked (GetOverlappedResult would take the event's word). */
static void stop(TshWatch *w, HANDLE h, OVERLAPPED *ov)
{
    CancelIoEx(h, ov);
    while (!HasOverlappedIoCompleted(ov)) { WaitForSingleObject(w->ev, INFINITE); ResetEvent(w->ev); }
}

/* Both directories closed, and the event cleared: a WAIT must be able to sleep on it. */
static void shut(TshWatch *w)
{
    if (w->armed) stop(w, w->dir, &w->ov);
    if (w->uparmed) stop(w, w->up, &w->upov);
    if (w->dir != INVALID_HANDLE_VALUE) CloseHandle(w->dir);
    if (w->up != INVALID_HANDLE_VALUE) CloseHandle(w->up);
    w->dir = w->up = INVALID_HANDLE_VALUE;
    w->armed = w->uparmed = 0;
    free(w->now); w->now = NULL;
    if (w->ev) ResetEvent(w->ev);
}

/* The bytes of the grant's path up to its parent, with the '\\'; 0 for what has none: a drive's top, or a share's. */
static size_t parent(const char *root)
{
    size_t n = strlen(root), seps = 0;
    for (const char *p = root; *p; p++) seps += *p == '\\';
    if (n && root[n - 1] == '\\') return 0;
    if (!strncmp(root, "\\\\?\\UNC\\", 8) && seps == 5) return 0;
    while (n && root[n - 1] != '\\') n--;
    return n;
}

static void open_up(TshWatch *w)
{
    size_t n = parent(w->root);
    w->blind = n != 0;
    if (!n) return;
    char c = w->root[n];
    w->root[n] = 0;
    w->up = open_dir(w->root);
    w->root[n] = c;
    if (w->up != INVALID_HANDLE_VALUE && arm_up(w)) w->blind = 0;
}

/* Is the open directory the grant's own, not behind a link? Its final path, kept, or NULL. */
static char *own(TshWatch *w, HANDLE h)
{
    char *now = tsh_final_path(h);
    if (now && strlen(now) == strlen(w->root) && tsh_below(now, w->root, 1)) return now;
    free(now);
    return NULL;
}

/* The grant's directory opened by its path, and its parent, once that cannot be renamed any more; 1, or 0 and nothing
 * is open. The parent is armed before it is asked where the directory is, so a move from then on is told. */
static int open_own(TshWatch *w)
{
    w->dir = open_dir(w->root);
    if (w->dir == INVALID_HANDLE_VALUE) return 0;
    open_up(w);
    w->now = own(w, w->dir);
    if (w->now && arm(w)) return 1;
    shut(w);
    return 0;
}

/* The same; or 0, and the parent alone is open and armed, if it is there: what comes into it wakes a WAIT. The grant's
 * directory may have come before that was armed, so it is looked for once more. */
static int open_grant(TshWatch *w)
{
    for (int i = 0; i < 8; i++) {
        if (open_own(w)) return 1;
        open_up(w);
        HANDLE h = w->uparmed ? open_dir(w->root) : INVALID_HANDLE_VALUE;
        if (h == INVALID_HANDLE_VALUE) return 0;
        char *now = own(w, h);
        CloseHandle(h);
        if (!now) return 0;
        free(now);
        shut(w);
    }
    tsh_pend_over(&w->pend);           /* it comes and goes: the program asks again */
    return 0;
}

/* Does an entry of the parent's name the grant's own directory? It may give a short name (SHORTN~1), and its letters in
 * another case: what cannot be told apart from the grant's name is taken for it. That costs a `*`. */
static int own_name(const wchar_t *nm, size_t n, const wchar_t *own, size_t nown)
{
    for (size_t i = 0; i < n && n <= 12; i++) if (nm[i] == L'~') return 1;
    if (n != nown) return 0;
    for (size_t i = 0; i < n; i++) {
        wchar_t a = nm[i], b = own[i];
        if (a >= L'A' && a <= L'Z') a += 32;
        if (b >= L'A' && b <= L'Z') b += 32;
        if (a != b && a < 128 && b < 128) return 0;
    }
    return 1;
}

static int up_tells(TshWatch *w, DWORD got)
{
    const char *base = strrchr(w->root, '\\');
    wchar_t *own = got ? tsh_wide(base + 1) : NULL;
    int tells = !own;                  /* overflowed, or no memory: not known */
    for (const uint8_t *p = (const uint8_t *)w->upbuf; !tells; ) {
        const FILE_NOTIFY_INFORMATION *fi = (const FILE_NOTIFY_INFORMATION *)p;
        tells = own_name(fi->FileName, fi->FileNameLength / sizeof(WCHAR), own, wcslen(own));
        if (!fi->NextEntryOffset) break;
        p += fi->NextEntryOffset;
    }
    free(own);
    return tells;
}

int64_t tsh_watch_open(const char *real, TshWatch **out)
{
    TshWatch *w = calloc(1, sizeof *w);
    if (!w) return TSH_IO;
    w->dir = w->up = INVALID_HANDLE_VALUE;
    w->root = malloc(strlen(real) + 1);
    if (w->root) strcpy(w->root, real);
    w->ev = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (!w->root || !w->ev || !open_grant(w)) { tsh_watch_close(w); return TSH_IO; }
    *out = w;
    return 0;
}

void tsh_watch_close(TshWatch *w)
{
    if (!w) return;
    shut(w);
    if (w->ev) CloseHandle(w->ev);
    tsh_pend_free(&w->pend);
    free(w->root);
    free(w);
}

/* A read that has finished: 1, and its bytes; 0 while it waits; -1 if it failed (its directory is deleted). */
static int done(HANDLE h, OVERLAPPED *ov, DWORD *got)
{
    *got = 0;
    if (GetOverlappedResult(h, ov, got, FALSE)) return 1;
    return GetLastError() == ERROR_IO_INCOMPLETE ? 0 : -1;
}

static void take(TshWatch *w, DWORD got)
{
    if (got == 0 || w->blind) { tsh_pend_over(&w->pend); return; }     /* overflowed, or whose it is is not known */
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

/* Both reads taken until neither has anything (the parent's after the grant's: a move is told before what
 * happened after it), then the look at where the directory is. If it moved, or that is not known, no name collected so
 * far is given: `*`, and the grant's path opened anew. */
int tsh_watch_ready(TshWatch *w)
{
    int told = 0, any = 1;
    if (w->away) {
        shut(w);
        if (open_grant(w)) { w->away = 0; tsh_pend_over(&w->pend); }
        return tsh_pend_has(&w->pend);
    }
    for (int pass = 0; any && !told; pass++) {
        DWORD got;
        int r = done(w->dir, &w->ov, &got);
        any = r != 0;
        if (r > 0) take(w, got);
        if (r < 0 || (r > 0 && !arm(w))) { w->armed = 0; told = 1; }
        r = w->uparmed ? done(w->up, &w->upov, &got) : 0;
        any |= r != 0;
        if (r < 0) w->uparmed = 0;
        if (r < 0 || (r > 0 && (up_tells(w, got) || !arm_up(w)))) told = 1;
        if (pass == 63) { tsh_pend_over(&w->pend); break; }    /* a writer that goes on is no reason to stay */
    }
    char *now = told ? NULL : tsh_final_path(w->dir);
#ifdef TRINE_HOST_CTL_WATCHSTAY     /* CONTROL ONLY when defined: the directory is followed where it goes, as before */
    free(now);
    return tsh_pend_has(&w->pend);
#endif
    if (!now || strcmp(now, w->now)) {
        tsh_pend_over(&w->pend);
        shut(w);
        w->away = !open_grant(w);
    }
    free(now);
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
