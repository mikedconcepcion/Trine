/* The standard host, part 3 (SPEC §11.11): WATCH on macOS, through FSEvents.
 *
 * FSEvents delivers its events on a dispatch queue of its own, so the set of
 * changed paths is guarded by a lock, and a byte written to a pipe wakes a WAIT
 * that is polling. Everything else (the set, its lines, the contract) is shared
 * with Linux and Windows in watch.c. Empty on every other platform. */
#if defined(__APPLE__)
#include "stdhost_int.h"
#include <CoreServices/CoreServices.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

struct TshWatch {
    TshPend pend;
    pthread_mutex_t mu;
    int pipe[2];
    FSEventStreamRef s;
    dispatch_queue_t q;
    char *root;
    size_t rootlen;
};

static void on_events(ConstFSEventStreamRef s, void *info, size_t n, void *paths,
                      const FSEventStreamEventFlags fl[], const FSEventStreamEventId ids[])
{
    (void)s; (void)ids;
    TshWatch *w = info;
    char **p = paths;
    const FSEventStreamEventFlags lost = kFSEventStreamEventFlagMustScanSubDirs | kFSEventStreamEventFlagUserDropped |
                                         kFSEventStreamEventFlagKernelDropped | kFSEventStreamEventFlagRootChanged;
    pthread_mutex_lock(&w->mu);
    /* The grant is a real path (/private/var/...); an event may name it as /var/... */
    const char *alt = strncmp(w->root, "/private/", 9) ? NULL : w->root + 8;
    size_t altlen = alt ? w->rootlen - 8 : 0;
    for (size_t i = 0; i < n; i++) {
        if (fl[i] & lost) { tsh_pend_over(&w->pend); continue; }
        const char *rel;
        if (!strncmp(p[i], w->root, w->rootlen) && p[i][w->rootlen] == '/') rel = p[i] + w->rootlen + 1;
        else if (alt && !strncmp(p[i], alt, altlen) && p[i][altlen] == '/') rel = p[i] + altlen + 1;
        else continue;
        size_t len = strlen(rel);
        while (len && rel[len - 1] == '/') len--;
        tsh_pend_add(&w->pend, rel, len);
    }
    pthread_mutex_unlock(&w->mu);
    ssize_t r = write(w->pipe[1], "x", 1);            /* full pipe: a wake-up is already pending */
    (void)r;
}

int64_t tsh_watch_open(const char *real, TshWatch **out)
{
    TshWatch *w = calloc(1, sizeof *w);
    if (!w) return TSH_IO;
    w->pipe[0] = w->pipe[1] = -1;
    w->rootlen = strlen(real);
    w->root = malloc(w->rootlen + 1);
    if (!w->root || pipe(w->pipe) || pthread_mutex_init(&w->mu, NULL)) {
        if (w->pipe[0] >= 0) { close(w->pipe[0]); close(w->pipe[1]); }
        free(w->root); free(w);
        return TSH_IO;
    }
    memcpy(w->root, real, w->rootlen + 1);
    while (w->rootlen > 1 && w->root[w->rootlen - 1] == '/') w->root[--w->rootlen] = 0;
    fcntl(w->pipe[0], F_SETFL, O_NONBLOCK);
    fcntl(w->pipe[1], F_SETFL, O_NONBLOCK);
    CFStringRef path = CFStringCreateWithCString(NULL, w->root, kCFStringEncodingUTF8);
    CFArrayRef paths = path ? CFArrayCreate(NULL, (const void **)&path, 1, &kCFTypeArrayCallBacks) : NULL;
    FSEventStreamContext ctx = { 0, w, NULL, NULL, NULL };
    w->s = paths ? FSEventStreamCreate(NULL, on_events, &ctx, paths, kFSEventStreamEventIdSinceNow, 0.05,
                                       kFSEventStreamCreateFlagFileEvents | kFSEventStreamCreateFlagNoDefer |
                                       kFSEventStreamCreateFlagWatchRoot) : NULL;
    if (paths) CFRelease(paths);
    if (path) CFRelease(path);
    if (w->s) {
        w->q = dispatch_queue_create("trine.watch", NULL);
        FSEventStreamSetDispatchQueue(w->s, w->q);
    }
    if (!w->s || !FSEventStreamStart(w->s)) { tsh_watch_close(w); return TSH_IO; }
    *out = w;
    return 0;
}

void tsh_watch_close(TshWatch *w)
{
    if (!w) return;
    if (w->s) {
        FSEventStreamStop(w->s);
        FSEventStreamInvalidate(w->s);
        FSEventStreamRelease(w->s);
    }
    if (w->q) dispatch_release(w->q);
    close(w->pipe[0]); close(w->pipe[1]);
    pthread_mutex_destroy(&w->mu);
    tsh_pend_free(&w->pend);
    free(w->root);
    free(w);
}

int tsh_watch_ready(TshWatch *w)
{
    char buf[64];
    while (read(w->pipe[0], buf, sizeof buf) > 0) {}  /* drain the wake-ups */
    pthread_mutex_lock(&w->mu);
    int has = tsh_pend_has(&w->pend);
    pthread_mutex_unlock(&w->mu);
    return has;
}

int64_t tsh_watch_read(TshWatch *w, uint8_t *p, size_t n)
{
    tsh_watch_ready(w);
    pthread_mutex_lock(&w->mu);
    int64_t r = tsh_pend_read(&w->pend, p, n);
    pthread_mutex_unlock(&w->mu);
    return r;
}

int tsh_watch_fd(TshWatch *w) { return w->pipe[0]; }
#else
typedef int tsh_watch_mac_unused;   /* an empty translation unit is not allowed in ISO C */
#endif
