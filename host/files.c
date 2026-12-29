/* The standard host, part 2 (SPEC §11.9): files inside a granted
 * directory, with every way out refused.
 *
 * Two layers. The PATH RULES are pure byte checks, identical on every platform,
 * so a program gets the same answer everywhere: no `..`, no absolute path, no
 * backslash or colon, no Windows device name. Then RESOLUTION, per platform:
 * the file's real location (links followed) must lie below the grant's real
 * location, and nothing is ever written through a link. Paths are UTF-8 bytes on
 * every platform: Windows converts them to UTF-16 for its wide calls (§11.11). */
#include "stdhost_int.h"
#include <ctype.h>
#include <stdlib.h>
#include <string.h>
#if defined(_WIN32)
#include <windows.h>
#include <io.h>
#include <fcntl.h>
#define SEP '\\'
#else
#include <errno.h>
#include <limits.h>
#include <sys/stat.h>
#define SEP '/'
#endif

static int ieq(const char *a, const char *b, size_t n)
{
    for (size_t i = 0; i < n; i++)
        if (tolower((unsigned char)a[i]) != tolower((unsigned char)b[i])) return 0;
    return 1;
}

/* A Windows device name, refused everywhere. */
static int device_name(const uint8_t *c, size_t n)
{
    size_t stem = 0;
    while (stem < n && c[stem] != '.') stem++;
    while (stem > 0 && c[stem - 1] == ' ') stem--;
    const char *s = (const char *)c;
    int port = stem >= 4 && (ieq(s, "com", 3) || ieq(s, "lpt", 3));
    if (stem == 3)
        return ieq(s, "con", 3) || ieq(s, "prn", 3) || ieq(s, "aux", 3) || ieq(s, "nul", 3);
    if (stem == 4 && port) return c[3] >= '0' && c[3] <= '9';
    if (stem == 5 && port) return c[3] == 0xC2 && (c[4] == 0xB9 || c[4] == 0xB2 || c[4] == 0xB3);
    if (stem == 6) return ieq(s, "conin$", 6) || ieq(s, "clock$", 6);
    if (stem == 7) return ieq(s, "conout$", 7);
    return 0;
}

/* UTF-8 as Unicode defines it. No 0xC0, 0xC1 or 0xF5 to 0xFF, no
 * overlong form, no surrogate, nothing above U+10FFFF, no sequence cut short. Windows could not turn other bytes
 * into a name (IO) and Linux took them as they came: a different answer on each. */
#ifndef TRINE_HOST_CTL_OLDNAMES
static int utf8_ok(const uint8_t *p, size_t n)
{
    for (size_t i = 0; i < n; ) {
        uint8_t b = p[i++], lo = 0x80, hi = 0xBF;
        int more;
        if (b < 0x80) continue;
        if (b >= 0xC2 && b <= 0xDF) more = 1;
        else if (b >= 0xE0 && b <= 0xEF) { more = 2; if (b == 0xE0) lo = 0xA0; if (b == 0xED) hi = 0x9F; }
        else if (b >= 0xF0 && b <= 0xF4) { more = 3; if (b == 0xF0) lo = 0x90; if (b == 0xF4) hi = 0x8F; }
        else return 0;
        for (; more; more--, i++, lo = 0x80, hi = 0xBF)
            if (i >= n || p[i] < lo || p[i] > hi) return 0;
    }
    return 1;
}
#endif

/* The characters Windows cannot hold in a name, with '\\' and ':' and the bytes below 0x20. */
static int no_name_char(uint8_t c)
{
#ifndef TRINE_HOST_CTL_OLDNAMES
    if (c == '<' || c == '>' || c == '"' || c == '|' || c == '?' || c == '*') return 1;
#endif
    return c < 0x20 || c == '\\' || c == ':';
}

int64_t tsh_path_check(const uint8_t *p, size_t n)
{
    if (n == 0 || n > 1024 || p[0] == '/') return TSH_BAD_REQUEST;
#ifndef TRINE_HOST_CTL_OLDNAMES
    if (!utf8_ok(p, n)) return TSH_BAD_REQUEST;
#endif
    size_t start = 0;
    for (size_t i = 0; i <= n; i++) {
        if (i < n && p[i] != '/') {
            if (no_name_char(p[i])) return TSH_BAD_REQUEST;
            continue;
        }
        size_t len = i - start;                       /* one component */
        const uint8_t *c = p + start;
        if (len == 0 || len > 255) return TSH_BAD_REQUEST;          /* "//", trailing "/" */
        if ((len == 1 && c[0] == '.') || (len == 2 && c[0] == '.' && c[1] == '.'))
            return TSH_BAD_REQUEST;
        if (c[len - 1] == '.' || c[len - 1] == ' ') return TSH_BAD_REQUEST;
        if (device_name(c, len)) return TSH_BAD_REQUEST;
        start = i + 1;
    }
    return 0;
}

/* `real` equals `dir`, or lies below it. Windows paths compare case-blind. */
int tsh_below(const char *real, const char *dir, int allow_equal)
{
    size_t n = strlen(dir);
#if defined(_WIN32)
    if (!ieq(real, dir, n)) return 0;
#else
    if (strncmp(real, dir, n) != 0) return 0;
#endif
    if (real[n] == 0) return allow_equal;
    return real[n] == SEP || (n > 0 && dir[n - 1] == SEP);
}

char *tsh_join(const char *dir, const char *rel)
{
    size_t a = strlen(dir), b = strlen(rel);
    char *s = malloc(a + b + 2);
    if (!s) return NULL;
    memcpy(s, dir, a);
    s[a] = SEP;
    for (size_t i = 0; i < b; i++) s[a + 1 + i] = rel[i] == '/' ? SEP : rel[i];
    s[a + b + 1] = 0;
    return s;
}

#if defined(_WIN32)
wchar_t *tsh_wide(const char *utf8)
{
    int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8, -1, NULL, 0);
    wchar_t *w = n > 0 ? malloc((size_t)n * sizeof *w) : NULL;
    if (w && MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8, -1, w, n) != n) { free(w); w = NULL; }
    return w;
}

char *tsh_utf8(const wchar_t *w, int len)
{
    int n = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, w, len, NULL, 0, NULL, NULL);
    char *s = n > 0 || len == 0 ? malloc((size_t)n + 1) : NULL;
    if (s && n && WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, w, len, s, n, NULL, NULL) != n) { free(s); s = NULL; }
    if (s) s[n] = 0;
    return s;
}

/* The final path of an open handle, with every link and junction resolved. */
char *tsh_final_path(void *h)
{
    wchar_t buf[4096];
    DWORD n = GetFinalPathNameByHandleW((HANDLE)h, buf, 4096, FILE_NAME_NORMALIZED);
    if (n == 0 || n >= 4096) return NULL;
    return tsh_utf8(buf, (int)n);
}

static HANDLE open_w(const char *utf8, DWORD access, DWORD share, DWORD disp, DWORD flags)
{
    wchar_t *w = tsh_wide(utf8);
    HANDLE h = w ? CreateFileW(w, access, share, NULL, disp, flags, NULL) : INVALID_HANDLE_VALUE;
    if (!w) SetLastError(ERROR_INVALID_NAME);
    free(w);
    return h;
}

DWORD tsh_attrs(const char *utf8)
{
    wchar_t *w = tsh_wide(utf8);
    DWORD a = w ? GetFileAttributesW(w) : INVALID_FILE_ATTRIBUTES;
    free(w);
    return a;
}

char *tsh_realdir(const char *path)
{
    HANDLE h = open_w(path, 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, OPEN_EXISTING,
                      FILE_FLAG_BACKUP_SEMANTICS);
    if (h == INVALID_HANDLE_VALUE) return NULL;
    char *real = tsh_final_path(h);
    CloseHandle(h);
    DWORD a = real ? tsh_attrs(path) : INVALID_FILE_ATTRIBUTES;
    if (a == INVALID_FILE_ATTRIBUTES || !(a & FILE_ATTRIBUTE_DIRECTORY)) { free(real); return NULL; }
    return real;
}

static int64_t map_err(DWORD e)
{
    return (e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND) ? TSH_NOT_FOUND : TSH_IO;
}

/* a file may be open more than once, to read and to write, as on Linux. */
#define SHARE_ALL (FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE)

static int name_kind(const char *path)          /* 0 nothing there, 1 a name, 2 a link (not followed) */
{
    DWORD a = tsh_attrs(path);
    return a == INVALID_FILE_ATTRIBUTES ? 0 : (a & FILE_ATTRIBUTE_REPARSE_POINT) ? 2 : 1;
}

static char *real_any(const char *path)         /* where a name really is, links followed, or NULL */
{
    HANDLE h = open_w(path, 0, SHARE_ALL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS);
    if (h == INVALID_HANDLE_VALUE) return NULL;
    char *real = tsh_final_path(h);
    CloseHandle(h);
    return real;
}

/* a file with more than one name. Writing it would change a file that may have a name outside
 * the grant, and nothing says where the other name is. */
static int more_names(const char *full)
{
#ifdef TRINE_HOST_CTL_HARDLINK     /* CONTROL ONLY when defined: the count is not looked at */
    (void)full;
    return 0;
#else
    HANDLE h = open_w(full, FILE_READ_ATTRIBUTES, SHARE_ALL, OPEN_EXISTING,
                      FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT);
    if (h == INVALID_HANDLE_VALUE) return 0;    /* nothing there to look at: the open answers */
    BY_HANDLE_FILE_INFORMATION bi;
    int more = GetFileInformationByHandle(h, &bi) && bi.nNumberOfLinks > 1;
    CloseHandle(h);
    return more;
#endif
}

int64_t tsh_open_file(const TshSlot *d, const char *rel, int write, FILE **out)
{
    char *full = tsh_join(d->real, rel);
    if (!full) return TSH_IO;
    int64_t rc = 0;
    DWORD attr = tsh_attrs(full);
    if (!write) {
        if (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY)) {
            rc = tsh_reach(d, full, TSH_BAD_REQUEST); goto done;
        }
        HANDLE h = open_w(full, GENERIC_READ, SHARE_ALL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL);
        if (h == INVALID_HANDLE_VALUE) { rc = map_err(GetLastError()); rc = tsh_reach(d, full, rc); goto done; }
        char *real = tsh_final_path(h);
        if (!real || !tsh_below(real, d->real, 0) || GetFileType(h) != FILE_TYPE_DISK) {
            rc = real && tsh_below(real, d->real, 0) ? TSH_BAD_REQUEST : TSH_DENIED;
            free(real); CloseHandle(h); goto done;
        }
        free(real);
        int fd = _open_osfhandle((intptr_t)h, _O_RDONLY | _O_BINARY);
        if (fd < 0 || !(*out = _fdopen(fd, "rb"))) { rc = TSH_IO; goto done; }
    } else {
        if (attr != INVALID_FILE_ATTRIBUTES) {
            if (attr & FILE_ATTRIBUTE_REPARSE_POINT) { rc = TSH_DENIED; goto done; }   /* a link */
            if (attr & FILE_ATTRIBUTE_DIRECTORY) { rc = tsh_reach(d, full, TSH_BAD_REQUEST); goto done; }
        }
        char *slash = strrchr(full, SEP);             /* the parent must resolve below */
        *slash = 0;
        char *preal = tsh_realdir(full);
        *slash = SEP;
        if (!preal) { rc = tsh_reach(d, full, TSH_NOT_FOUND); goto done; }
        int ok = tsh_below(preal, d->real, 1);
        free(preal);
        if (!ok) { rc = TSH_DENIED; goto done; }
        if (more_names(full)) { rc = TSH_DENIED; goto done; }
        HANDLE h = open_w(full, GENERIC_WRITE, SHARE_ALL, CREATE_ALWAYS,
                          FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT);
        if (h == INVALID_HANDLE_VALUE) { rc = map_err(GetLastError()); goto done; }
        if (GetFileType(h) != FILE_TYPE_DISK) {        /* a device the name rules missed */
            CloseHandle(h); rc = TSH_BAD_REQUEST; goto done;
        }
        int fd = _open_osfhandle((intptr_t)h, _O_WRONLY | _O_BINARY);
        if (fd < 0 || !(*out = _fdopen(fd, "wb"))) { rc = TSH_IO; goto done; }
    }
done:
    free(full);
    return rc;
}
#else
char *tsh_realdir(const char *path)
{
    char *real = realpath(path, NULL);
    struct stat st;
    if (!real || stat(real, &st) != 0 || !S_ISDIR(st.st_mode)) { free(real); return NULL; }
    return real;
}

static int name_kind(const char *path)          /* 0 nothing there, 1 a name, 2 a link (not followed) */
{
    struct stat st;
    return lstat(path, &st) != 0 ? 0 : S_ISLNK(st.st_mode) ? 2 : 1;
}

static char *real_any(const char *path) { return realpath(path, NULL); }

int64_t tsh_open_file(const TshSlot *d, const char *rel, int write, FILE **out)
{
    char *full = tsh_join(d->real, rel);
    if (!full) return TSH_IO;
    int64_t rc = 0;
    struct stat st;
    if (!write) {
        char *real = realpath(full, NULL);             /* every link followed */
        if (!real) {
            rc = (errno == ENOENT || errno == ENOTDIR) ? TSH_NOT_FOUND : TSH_IO;
            rc = tsh_reach(d, full, rc); goto done;
        }
        if (!tsh_below(real, d->real, 0)) rc = TSH_DENIED;
        else if (stat(real, &st) != 0 || !S_ISREG(st.st_mode)) rc = TSH_BAD_REQUEST;
        else if (!(*out = fopen(real, "rb"))) rc = TSH_IO;
        free(real);
    } else {
        char *slash = strrchr(full, SEP);             /* the parent must resolve below */
        *slash = 0;
        char *preal = tsh_realdir(full);              /* a directory, as on Windows */
        *slash = SEP;
        if (!preal) { rc = tsh_reach(d, full, TSH_NOT_FOUND); goto done; }
        int ok = tsh_below(preal, d->real, 1);
        char *target = ok ? tsh_join(preal, slash + 1) : NULL;
        free(preal);
        if (!ok) { rc = TSH_DENIED; goto done; }
        if (!target) { rc = TSH_IO; goto done; }
        if (lstat(target, &st) == 0) {
            if (S_ISLNK(st.st_mode)) rc = TSH_DENIED;             /* never write through a link */
            else if (!S_ISREG(st.st_mode)) rc = TSH_BAD_REQUEST;
#ifndef TRINE_HOST_CTL_HARDLINK    /* CONTROL ONLY when defined: the count is not looked at */
            else if (st.st_nlink > 1) rc = TSH_DENIED;            /* it has another name */
#endif
        }
        if (rc == 0 && !(*out = fopen(target, "wb"))) rc = TSH_IO;
        free(target);
    }
done:
    free(full);
    return rc;
}
#endif

/* what lies outside a grant is DENIED, whatever is there. Called when an
 * open is about to answer `rc`, something other than DENIED, for `full` (the grant's real path, a separator, the
 * path asked for). The deepest name on it that exists is resolved, links followed: if that is not the grant or
 * below it, or it is a link that resolves nowhere, the answer is DENIED and the caller's is not given, since it
 * would say what is at a place the guest may not look. A name that exists, is no link and does not resolve
 * leaves the question to the name above it. */
int64_t tsh_reach(const TshSlot *d, const char *full, int64_t rc) { return tsh_reach_root(d->real, full, rc); }

/* The same for a grant known by its real path (a watch). */
int64_t tsh_reach_root(const char *groot, const char *full, int64_t rc)
{
    size_t root = strlen(groot), len = strlen(full);
    char *p = malloc(len + 1);
    if (!p) return TSH_IO;
    memcpy(p, full, len + 1);
#ifdef TRINE_HOST_CTL_NOREACH      /* CONTROL ONLY when defined: no name is looked at, the caller's answer stands */
    len = 0;
#endif
    while (len > root + 1) {
        int kind = name_kind(p);
        char *real = kind ? real_any(p) : NULL;
        if (real || kind == 2) {
            if (!real || !tsh_below(real, groot, 1)) rc = TSH_DENIED;
            free(real);
            break;
        }
        while (len > root + 1 && p[len - 1] != SEP) len--;      /* the name above it */
        if (len <= root + 1) break;
        p[--len] = 0;
    }
    free(p);
    return rc;
}
