/* The standard host, part 3 (SPEC §11.11): a directory as lines.
 *
 * OPEN with mode 2 lists a directory below a grant. Each entry a guest could
 * itself open is one line, "f SIZE MTIME_NS NAME" or "d 0 MTIME_NS NAME", sorted
 * bytewise by name, so the same tree lists the same way on every platform. An
 * entry is left out if its name breaks §11.9's rules, if it resolves outside the
 * grant (links are followed, as a read follows them), or if it is neither a file
 * nor a directory. Names are UTF-8. */
#include "stdhost_int.h"
#include <inttypes.h>
#include <stdlib.h>
#include <string.h>
#if defined(_WIN32)
#include <windows.h>
#else
#include <dirent.h>
#include <errno.h>
#include <sys/stat.h>
#endif

typedef struct { char *name; char kind; uint64_t size; int64_t mtime; } Ent;

static int by_name(const void *a, const void *b)
{
    return strcmp(((const Ent *)a)->name, ((const Ent *)b)->name);     /* bytewise: strcmp is unsigned */
}

static int keep(const char *name)
{
    if (!strcmp(name, ".") || !strcmp(name, "..")) return 0;
    return tsh_path_check((const uint8_t *)name, strlen(name)) == 0;
}

/* The listing text from `e[0..n)`, freeing the names. */
static int64_t render(Ent *e, size_t n, uint8_t **out, size_t *len)
{
    qsort(e, n, sizeof *e, by_name);
    size_t cap = 64, at = 0;
    for (size_t i = 0; i < n; i++) cap += strlen(e[i].name) + 64;
    char *s = malloc(cap);
    int64_t rc = s ? 0 : TSH_IO;
    for (size_t i = 0; i < n; i++) {
        if (s) at += (size_t)snprintf(s + at, cap - at, "%c %" PRIu64 " %" PRId64 " %s\n", e[i].kind,
                                      e[i].size, e[i].mtime, e[i].name);
        free(e[i].name);
    }
    free(e);
    *out = (uint8_t *)s; *len = at;
    return rc;
}

static int push(Ent **e, size_t *n, size_t *cap, const char *name, char kind, uint64_t size, int64_t mtime)
{
    if (*n == *cap) {
        size_t c = *cap ? *cap * 2 : 64;
        Ent *g = realloc(*e, c * sizeof *g);
        if (!g) return -1;
        *e = g; *cap = c;
    }
    char *copy = malloc(strlen(name) + 1);
    if (!copy) return -1;
    strcpy(copy, name);
    (*e)[(*n)++] = (Ent){ copy, kind, size, mtime };
    return 0;
}

#if defined(_WIN32)
static int64_t ft_ns(FILETIME ft)
{
    uint64_t t = ((uint64_t)ft.dwHighDateTime << 32) | ft.dwLowDateTime;
    return (int64_t)(t - 116444736000000000ull) * 100;
}

int64_t tsh_list(const TshSlot *d, const char *rel, uint8_t **out, size_t *len)
{
    char *full = *rel ? tsh_join(d->real, rel) : NULL;
    const char *dir = *rel ? full : d->real;
    if (*rel && !full) return TSH_IO;
    char *real = tsh_realdir(dir);
    int64_t rc = 0;
    if (!real) {
        DWORD a = tsh_attrs(dir);
        rc = a == INVALID_FILE_ATTRIBUTES ? TSH_NOT_FOUND : TSH_BAD_REQUEST;
        if (full) rc = tsh_reach(d, full, rc);              /* outside is DENIED first */
    }
    else if (!tsh_below(real, d->real, 1)) rc = TSH_DENIED;
    char *pattern = rc ? NULL : tsh_join(real, "*");
    wchar_t *wp = pattern ? tsh_wide(pattern) : NULL;
    free(pattern);
    if (!rc && !wp) rc = TSH_IO;
    Ent *e = NULL; size_t n = 0, cap = 0;
    WIN32_FIND_DATAW fd;
    HANDLE f = rc ? INVALID_HANDLE_VALUE : FindFirstFileW(wp, &fd);
    if (!rc && f == INVALID_HANDLE_VALUE && GetLastError() != ERROR_FILE_NOT_FOUND) rc = TSH_IO;
    for (int more = f != INVALID_HANDLE_VALUE; more && !rc; more = FindNextFileW(f, &fd)) {
        char *name = tsh_utf8(fd.cFileName, (int)wcslen(fd.cFileName));
        if (!name || !keep(name)) { free(name); continue; }
        char *path = tsh_join(real, name);
        DWORD attr = fd.dwFileAttributes;
        uint64_t size = ((uint64_t)fd.nFileSizeHigh << 32) | fd.nFileSizeLow;
        int64_t mt = ft_ns(fd.ftLastWriteTime);
        int ok = path != NULL;
        if (ok && (attr & FILE_ATTRIBUTE_REPARSE_POINT)) {           /* a link: judge where it leads */
            wchar_t *w = tsh_wide(path);
            HANDLE h = w ? CreateFileW(w, 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                                       OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL) : INVALID_HANDLE_VALUE;
            free(w);
            char *target = h != INVALID_HANDLE_VALUE ? tsh_final_path(h) : NULL;
            BY_HANDLE_FILE_INFORMATION bi;
            ok = target && tsh_below(target, d->real, 0) && GetFileInformationByHandle(h, &bi);
            if (ok) {
                attr = bi.dwFileAttributes;
                size = ((uint64_t)bi.nFileSizeHigh << 32) | bi.nFileSizeLow;
                mt = ft_ns(bi.ftLastWriteTime);
            }
            free(target);
            if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
        }
        if (ok && (attr & FILE_ATTRIBUTE_DEVICE)) ok = 0;
        if (ok && push(&e, &n, &cap, name, (attr & FILE_ATTRIBUTE_DIRECTORY) ? 'd' : 'f',
                       (attr & FILE_ATTRIBUTE_DIRECTORY) ? 0 : size, mt)) rc = TSH_IO;
        free(path); free(name);
    }
    if (f != INVALID_HANDLE_VALUE) FindClose(f);
    free(wp); free(real); free(full);
    if (rc) { for (size_t i = 0; i < n; i++) free(e[i].name); free(e); return rc; }
    return render(e, n, out, len);
}
#else
#if defined(__APPLE__)
#define MTIME_NS(st) ((int64_t)(st).st_mtimespec.tv_sec * 1000000000 + (st).st_mtimespec.tv_nsec)
#else
#define MTIME_NS(st) ((int64_t)(st).st_mtim.tv_sec * 1000000000 + (st).st_mtim.tv_nsec)
#endif

int64_t tsh_list(const TshSlot *d, const char *rel, uint8_t **out, size_t *len)
{
    char *full = *rel ? tsh_join(d->real, rel) : NULL;
    const char *dir = *rel ? full : d->real;
    if (*rel && !full) return TSH_IO;
    int64_t rc = 0;
    char *real = realpath(dir, NULL);
    struct stat st;
    if (!real) {
        rc = (errno == ENOENT || errno == ENOTDIR) ? TSH_NOT_FOUND : TSH_IO;
        if (full) rc = tsh_reach(d, full, rc);              /* outside is DENIED first */
    }
    else if (!tsh_below(real, d->real, 1)) rc = TSH_DENIED;
    else if (stat(real, &st) != 0 || !S_ISDIR(st.st_mode)) rc = TSH_BAD_REQUEST;
    DIR *dp = rc ? NULL : opendir(real);
    if (!rc && !dp) rc = TSH_IO;
    Ent *e = NULL; size_t n = 0, cap = 0;
    struct dirent *de;
    while (!rc && (de = readdir(dp)) != NULL) {
        if (!keep(de->d_name)) continue;
        char *path = tsh_join(real, de->d_name);
        char *target = path ? realpath(path, NULL) : NULL;   /* links followed, as a read does */
        if (target && tsh_below(target, d->real, 0) && stat(target, &st) == 0 &&
            (S_ISREG(st.st_mode) || S_ISDIR(st.st_mode)) &&
            push(&e, &n, &cap, de->d_name, S_ISDIR(st.st_mode) ? 'd' : 'f',
                 S_ISDIR(st.st_mode) ? 0 : (uint64_t)st.st_size, MTIME_NS(st)))
            rc = TSH_IO;
        free(target); free(path);
    }
    if (dp) closedir(dp);
    free(real); free(full);
    if (rc) { for (size_t i = 0; i < n; i++) free(e[i].name); free(e); return rc; }
    return render(e, n, out, len);
}
#endif
