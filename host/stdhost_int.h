/* The standard host's insides, shared by stdhost.c (requests, recording) and
 * files.c (paths and opening, SPEC §11.9). Not part of the API. */
#ifndef TRINE_STDHOST_INT_H
#define TRINE_STDHOST_INT_H

#include "stdhost.h"
#include <stdio.h>

#define TSH_SLOTS 64                 /* every handle, streams included (§11.4) */
enum { SLOT_FREE = 0, SLOT_DIR, SLOT_FREAD, SLOT_FWRITE, SLOT_LIST, SLOT_WATCH };

typedef struct TshWatch TshWatch;    /* watch.c                               */

typedef struct {
    int   kind;
    int   rw;                        /* a directory: writing granted          */
    FILE *f;                         /* a file                                */
    char *real;                      /* a directory: its resolved real path   */
    uint8_t *buf;                    /* a listing: its text (§11.11)          */
    size_t blen, bpos;               /*   its length, and how much was read   */
    TshWatch *w;                     /* a watch (§11.11)                      */
} TshSlot;

struct TrineStdHost {
    unsigned grants;
    uint64_t rng;
    int argc;
    char **argv;
    uint8_t *log; size_t len, cap; int truncated;
    const uint8_t *rp; size_t rlen, rpos; int replaying;
    uint64_t seed;                   /* RANDOM's, as granted                   */
    uint8_t  digest[32];             /* the image's SHA-256, if given          */
    int      have_digest;
    uint32_t mem;                    /* the VM's memory, at the first request  */
    uint64_t nreq;
    TshSlot slot[TSH_SLOTS];         /* 0-2 the streams (never stored here)   */
    int ndirs;
    char err[160];
};

/* SHA-256 of n bytes (sha256.c). */
void tsh_sha256(const uint8_t *p, size_t n, uint8_t out[32]);

/* §11.9: a guest path's verdict, 0 or TSH_BAD_REQUEST. */
int64_t tsh_path_check(const uint8_t *p, size_t n);
/* A granted directory's resolved real path (malloc'd), or NULL. */
char *tsh_realdir(const char *path);
/* OPEN: resolve `rel` (already checked) below directory slot `d`; on success a
 * FILE* in *out. Returns 0 or a §11.3 error. */
int64_t tsh_open_file(const TshSlot *d, const char *rel, int write, FILE **out);
int64_t tsh_reach(const TshSlot *d, const char *full, int64_t rc);   /* outside is DENIED */
int64_t tsh_reach_root(const char *groot, const char *full, int64_t rc);
/* `rel` below directory `dir` (a real path), with '/' turned into the platform's
 * separator (malloc'd). */
char *tsh_join(const char *dir, const char *rel);
/* `real` lies below `dir` (or equals it, when allow_equal). */
int tsh_below(const char *real, const char *dir, int allow_equal);

/* §11.11, serve.c: READ on standard input, returning as soon as one byte has
 * arrived (0 at the end, TSH_IO on failure); and WAIT over `n` handles, giving
 * the position of the first that is ready, `n` on timeout, or an error. */
int64_t tsh_stdin_read(uint8_t *p, size_t n);
int64_t tsh_wait(TrineStdHost *h, const int64_t *hs, int64_t n, int64_t ms);

/* §11.11, listing.c: directory `rel` (empty: the grant itself) below `d`, as
 * sorted lines "f SIZE MTIME_NS NAME" or "d 0 MTIME_NS NAME" in *out (malloc'd). */
int64_t tsh_list(const TshSlot *d, const char *rel, uint8_t **out, size_t *len);

/* §11.11, watch.c: the paths that may have changed, as a set. Not thread-safe:
 * macOS's watcher, whose events arrive on another thread, holds a lock around it. */
typedef struct { char **p; size_t n, cap; int over; } TshPend;
void    tsh_pend_add(TshPend *s, const char *rel, size_t len);   /* past 65,536 paths: overflow */
void    tsh_pend_over(TshPend *s);
int     tsh_pend_has(const TshPend *s);
int64_t tsh_pend_read(TshPend *s, uint8_t *out, size_t n);       /* sorted whole lines, "*" first */
void    tsh_pend_free(TshPend *s);

/* §11.11, watch.c: the paths below a grant that may have changed. */
int64_t tsh_watch_open(const char *real, TshWatch **out);  /* 0, TSH_UNSUPPORTED, TSH_IO */
void    tsh_watch_close(TshWatch *w);
int     tsh_watch_ready(TshWatch *w);       /* takes in what the OS has queued; 1 if a READ would give lines */
int64_t tsh_watch_read(TshWatch *w, uint8_t *p, size_t n);   /* whole lines; 0 if none */
#if defined(_WIN32)
#include <wchar.h>
wchar_t *tsh_wide(const char *utf8);               /* files.c: UTF-8 to UTF-16 (malloc'd), or NULL */
char    *tsh_utf8(const wchar_t *w, int len);      /* and back (malloc'd), or NULL */
char    *tsh_final_path(void *h);                  /* a HANDLE's real path, links resolved, UTF-8 */
unsigned long tsh_attrs(const char *utf8);         /* GetFileAttributesW of a UTF-8 path */
void   *tsh_watch_handle(TshWatch *w);      /* an event to wait on */
#else
int     tsh_watch_fd(TshWatch *w);          /* a descriptor to poll */
#endif

#endif /* TRINE_STDHOST_INT_H */
