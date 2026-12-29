/* The standard host, part 3 (SPEC §11.11): a guest that serves.
 *
 * Two pieces live here. READ on standard input returns as soon as one byte has
 * arrived, so a program can answer a request line without waiting for a full
 * buffer. And WAIT sleeps until the first of several handles is ready, or a
 * timeout passes. "Ready" means a READ would not block: standard input has bytes
 * or has ended, a watch has lines, and a file or a listing always is. Earlier
 * positions win when several are ready, so the answer depends on readiness, never
 * on the order the operating system happened to report it. */
#include "stdhost_int.h"
#include <stdlib.h>
#include <string.h>
#if defined(_WIN32)
#include <windows.h>
#include <io.h>
#else
#include <errno.h>
#include <poll.h>
#include <time.h>
#include <unistd.h>
#endif

static int64_t now_ms(void)
{
#if defined(_WIN32)
    return (int64_t)GetTickCount64();
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
#endif
}

#if defined(_WIN32)
/* Once it runs, nothing else touches the pipe handle (a synchronous handle with a read pending in another
 * thread can block other calls on it). */
#define RD_CAP 65536u
static struct {
    CRITICAL_SECTION cs;
    CONDITION_VARIABLE more, room;
    HANDLE ready;                  /* manual reset: set while bytes are buffered or the input has ended */
    uint8_t buf[RD_CAP];
    size_t head, len;
    int ended, failed;
} rd;
static INIT_ONCE rd_once = INIT_ONCE_STATIC_INIT;
static int rd_on;

static DWORD WINAPI rd_thread(LPVOID arg)
{
    uint8_t chunk[4096];
    for (;;) {
        EnterCriticalSection(&rd.cs);
        while (rd.len == RD_CAP) SleepConditionVariableCS(&rd.room, &rd.cs, INFINITE);
        size_t room = RD_CAP - rd.len;
        LeaveCriticalSection(&rd.cs);
        DWORD got = 0;
        BOOL ok = ReadFile((HANDLE)arg, chunk, (DWORD)(room < sizeof chunk ? room : sizeof chunk), &got, NULL);
        DWORD e = ok ? 0 : GetLastError();
        EnterCriticalSection(&rd.cs);
        for (DWORD i = 0; i < got; i++) rd.buf[(rd.head + rd.len + i) % RD_CAP] = chunk[i];
        rd.len += got;
        if (!ok) { rd.ended = 1; rd.failed = e != ERROR_BROKEN_PIPE; }    /* the writer closing is the end */
        if (rd.len || rd.ended) SetEvent(rd.ready);
        WakeAllConditionVariable(&rd.more);
        int stop = rd.ended;
        LeaveCriticalSection(&rd.cs);
        if (stop) return 0;
    }
}

static BOOL CALLBACK rd_start(PINIT_ONCE once, PVOID param, PVOID *ctx)
{
    (void)once; (void)param; (void)ctx;
    HANDLE in = GetStdHandle(STD_INPUT_HANDLE);
    if (GetFileType(in) != FILE_TYPE_PIPE) return TRUE;                 /* a console or a file: no thread */
    InitializeCriticalSection(&rd.cs);
    InitializeConditionVariable(&rd.more);
    InitializeConditionVariable(&rd.room);
    if (!(rd.ready = CreateEventW(NULL, TRUE, FALSE, NULL))) return TRUE;
    HANDLE t = CreateThread(NULL, 0, rd_thread, in, 0, NULL);
    if (!t) { CloseHandle(rd.ready); return TRUE; }                     /* no thread: the old polling */
    CloseHandle(t);
    rd_on = 1;
    return TRUE;
}

/* Standard input is a pipe and the reader serves it. */
static int rd_active(void)
{
    InitOnceExecuteOnce(&rd_once, rd_start, NULL, NULL);
    return rd_on;
}
#endif

int64_t tsh_stdin_read(uint8_t *p, size_t n)
{
    if (n == 0) return 0;
#if defined(_WIN32)
    if (rd_active()) {                            /* what has arrived, at least one byte, or the end */
        EnterCriticalSection(&rd.cs);
        while (rd.len == 0 && !rd.ended) SleepConditionVariableCS(&rd.more, &rd.cs, INFINITE);
        size_t c = n < rd.len ? n : rd.len;
        for (size_t i = 0; i < c; i++) p[i] = rd.buf[(rd.head + i) % RD_CAP];
        rd.head = (rd.head + c) % RD_CAP;
        rd.len -= c;
        if (rd.len == 0 && !rd.ended) ResetEvent(rd.ready);
        int64_t r = c ? (int64_t)c : rd.failed ? TSH_IO : 0;
        WakeConditionVariable(&rd.room);
        LeaveCriticalSection(&rd.cs);
        return r;
    }
    int got = _read(0, p, (unsigned)n);           /* a pipe returns what has arrived */
    return got < 0 ? TSH_IO : got;
#else
    ssize_t got;
    do got = read(0, p, n); while (got < 0 && errno == EINTR);
    return got < 0 ? TSH_IO : (int64_t)got;
#endif
}

#if defined(_WIN32)
/* a console is ready when a READ would not wait. Its handle is signalled by anything pending (one key, a key
 * let go, the mouse, the window's focus), and a READ in line mode waits for the line's end: so the pending
 * records are looked at. Line mode: a key-down of Enter. Otherwise: a key-down with a character. */
#define CONS_PEEK 512
static int console_ready(HANDLE in, DWORD mode)
{
    static INPUT_RECORD rec[CONS_PEEK];
    DWORD got = 0;
    if (!PeekConsoleInputW(in, rec, CONS_PEEK, &got)) return 1;
    int line = (mode & ENABLE_LINE_INPUT) != 0;
#ifdef TRINE_HOST_CTL_CONSKEY      /* CONTROL ONLY when defined: any key with a character counts, in line mode too */
    line = 0;
#endif
    for (DWORD i = 0; i < got; i++) {
        if (rec[i].EventType != KEY_EVENT || !rec[i].Event.KeyEvent.bKeyDown) continue;
        WCHAR c = rec[i].Event.KeyEvent.uChar.UnicodeChar;
        if (line ? c == L'\r' : c != 0) return 1;
    }
    return got == CONS_PEEK;
}
#endif

/* Standard input has bytes, or has ended: a READ would not block. */
static int stdin_ready(void)
{
#if defined(_WIN32)
    if (rd_active()) {
        EnterCriticalSection(&rd.cs);
        int r = rd.len > 0 || rd.ended;
        LeaveCriticalSection(&rd.cs);
        return r;
    }
    HANDLE in = GetStdHandle(STD_INPUT_HANDLE);
    DWORD avail = 0;
    switch (GetFileType(in)) {
    case FILE_TYPE_PIPE:
        if (!PeekNamedPipe(in, NULL, 0, NULL, &avail, NULL)) return 1;   /* broken: the end */
        return avail > 0;
    case FILE_TYPE_CHAR: {
        DWORD mode;
        if (!GetConsoleMode(in, &mode)) return 1;                        /* NUL and the like: at the end */
        if (WaitForSingleObject(in, 0) != WAIT_OBJECT_0) return 0;       /* a console: nothing pending */
        return console_ready(in, mode);
    }
    default:
        return 1;                                                        /* a file, or nothing */
    }
#else
    struct pollfd fd = { 0, POLLIN, 0 };
    return poll(&fd, 1, 0) > 0;                   /* POLLHUP and POLLERR count: READ returns at once */
#endif
}

/* Ready now? -1 if the handle cannot be waited on (BAD_HANDLE, or DENIED for ungranted stdin). */
static int ready(TrineStdHost *h, int64_t hd)
{
    if (hd == 0) return (h->grants & TSH_G_STDIN) ? stdin_ready() : -2;
    if (hd < 3 || hd >= TSH_SLOTS) return -1;
    TshSlot *s = &h->slot[hd];
    switch (s->kind) {
    case SLOT_FREAD: case SLOT_LIST: return 1;
    case SLOT_WATCH: return tsh_watch_ready(s->w);
    default: return -1;
    }
}

/* Sleep until something on the list may have changed, or `ms` passes (-1: no limit). */
static void sleep_on(TrineStdHost *h, const int64_t *hs, int64_t n, int64_t ms)
{
#if defined(_WIN32)
    HANDLE ev[64];
    DWORD k = 0, slice = ms < 0 || ms > 0x7FFFFFFF ? INFINITE : (DWORD)ms;
    for (int64_t i = 0; i < n; i++) {
        if (hs[i] == 0) {
            /* a console is looked at again soon too. Its handle stays signalled while a key without
             * its Enter is pending, so sleeping on it would not sleep. */
            if (rd_active()) ev[k++] = rd.ready;  /* a pipe: the reader's event */
            else if (slice > 10) slice = 10;      /* no reader thread: look again soon */
        } else if (h->slot[hs[i]].kind == SLOT_WATCH) {
            ev[k++] = (HANDLE)tsh_watch_handle(h->slot[hs[i]].w);
        }
    }
    if (k) WaitForMultipleObjects(k, ev, FALSE, slice);
    else Sleep(slice == INFINITE ? 10 : slice);
#else
    struct pollfd fd[64];
    int k = 0;
    for (int64_t i = 0; i < n; i++) {
        if (hs[i] == 0) { fd[k].fd = 0; fd[k].events = POLLIN; fd[k++].revents = 0; }
        else if (h->slot[hs[i]].kind == SLOT_WATCH) {
            fd[k].fd = tsh_watch_fd(h->slot[hs[i]].w); fd[k].events = POLLIN; fd[k++].revents = 0;
        }
    }
    int t = ms < 0 || ms > 0x7FFFFFFF ? -1 : (int)ms;
    if (poll(fd, (nfds_t)k, t) < 0 && errno != EINTR) {
        struct timespec ts = { 0, 10000000 };    /* poll failed: do not spin */
        nanosleep(&ts, NULL);
    }
#endif
}

int64_t tsh_wait(TrineStdHost *h, const int64_t *hs, int64_t n, int64_t ms)
{
    for (int64_t i = 0; i < n; i++) {
        int r = ready(h, hs[i]);
        if (r == -2) return TSH_DENIED;
        if (r < 0) return TSH_BAD_HANDLE;
    }
    /* a timeout near 2^63 added to the clock overflowed, which is undefined in C
     * and a stop in the UB-trapping build. The deadline is the largest number when the sum does not fit. */
    int64_t deadline = -1, now = ms < 0 ? 0 : now_ms();
#ifndef TRINE_HOST_CTL_WAITADD
    if (ms >= 0) deadline = ms > INT64_MAX - now ? INT64_MAX : now + ms;
#else
    if (ms >= 0) deadline = now + ms;
#endif
    for (;;) {
        for (int64_t i = 0; i < n; i++)
            if (ready(h, hs[i]) > 0) return i;
        int64_t left = -1;
        if (deadline >= 0) {
            left = deadline - now_ms();
            if (left <= 0) return n;
        }
        sleep_on(h, hs, n, left);
    }
}
