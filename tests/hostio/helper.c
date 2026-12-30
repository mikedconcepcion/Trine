/* tests/hostio/helper.c: what tests/hostio/move.sh has no command for (Linux, x86-64).
 *   helper xchg A B                 A and B exchanged in one step (renameat2, RENAME_EXCHANGE)
 *   helper once HOOK COMMAND...     COMMAND, and HOOK (a script) once, between its first read of an inotify queue that
 *                                   gave more than 60,000 bytes and its next step
 *   helper every HOOK COMMAND...    the same after every read of an inotify queue: a writer that never rests
 *   helper as UID COMMAND...        COMMAND as the user UID
 *   helper files PID N              the process PID may open N files from now on (prlimit)
 *   helper moves DIR DIR2 LOG N     N times: DIR renamed DIR2, a letter written to the file LOG in it, DIR2 renamed DIR
 * The two in the middle by ptrace, so that `trine run` and an executable are tried alike. */
#define _GNU_SOURCE
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ptrace.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/user.h>
#include <sys/wait.h>
#include <unistd.h>

static int on_inotify(pid_t p, long fd)
{
    char at[64], to[64];
    snprintf(at, sizeof at, "/proc/%d/fd/%ld", (int)p, fd);
    ssize_t n = readlink(at, to, sizeof to - 1);
    if (n < 0) return 0;
    to[n] = 0;
    return strstr(to, "inotify") != NULL;
}

int main(int argc, char **argv)
{
    if (argc == 4 && !strcmp(argv[1], "xchg")) {
        if (syscall(SYS_renameat2, AT_FDCWD, argv[2], AT_FDCWD, argv[3], 2 /* RENAME_EXCHANGE */) == 0) return 0;
        perror("helper: xchg"); return 1;
    }
    if (argc >= 4 && !strcmp(argv[1], "as")) {
        if (setgid((gid_t)atoi(argv[2])) || setuid((uid_t)atoi(argv[2]))) { perror("helper: as"); return 1; }
        execvp(argv[3], argv + 3); perror(argv[3]); return 127;
    }
    if (argc == 4 && !strcmp(argv[1], "files")) {
        struct rlimit was, now;
        if (prlimit(atoi(argv[2]), RLIMIT_NOFILE, NULL, &was)) { perror("helper: files"); return 1; }
        now.rlim_cur = (rlim_t)atoi(argv[3]); now.rlim_max = was.rlim_max;
        return prlimit(atoi(argv[2]), RLIMIT_NOFILE, &now, NULL) ? perror("helper: files"), 1 : 0;
    }
    if (argc == 6 && !strcmp(argv[1], "moves")) {
        char log[512];
        snprintf(log, sizeof log, "%s/%s", argv[3], argv[4]);
        for (int i = atoi(argv[5]); i > 0; i--) {
            if (rename(argv[2], argv[3])) { perror("helper: moves"); return 1; }
            int f = open(log, O_WRONLY | O_CREAT | O_APPEND, 0644);
            if (f < 0 || write(f, "x", 1) != 1 || close(f) || rename(argv[3], argv[2])) {
                perror("helper: moves"); return 1;
            }
        }
        return 0;
    }
    int once = argc >= 4 && !strcmp(argv[1], "once");
    if (!once && !(argc >= 4 && !strcmp(argv[1], "every"))) {
        fprintf(stderr, "helper: see its first lines\n"); return 2;
    }
    char hook[512];
    snprintf(hook, sizeof hook, "sh %s < /dev/null > /dev/null 2>&1", argv[2]);
    pid_t p = fork();
    if (p == 0) { ptrace(PTRACE_TRACEME, 0, 0, 0); raise(SIGSTOP); execvp(argv[3], argv + 3); _exit(127); }
    int st, leaving = 0;
    long sig = 0;
    waitpid(p, &st, 0);
    ptrace(PTRACE_SETOPTIONS, p, 0, PTRACE_O_TRACESYSGOOD | PTRACE_O_EXITKILL);
    for (;;) {
        ptrace(PTRACE_SYSCALL, p, 0, sig);
        sig = 0;
        if (waitpid(p, &st, 0) < 0 || WIFEXITED(st) || WIFSIGNALED(st)) return WIFEXITED(st) ? WEXITSTATUS(st) : 1;
        if (WSTOPSIG(st) != (SIGTRAP | 0x80)) { sig = WSTOPSIG(st) == SIGTRAP ? 0 : WSTOPSIG(st); continue; }
        leaving = !leaving;                         /* each call stops twice: going in, coming out */
        struct user_regs_struct r;
        if (leaving || ptrace(PTRACE_GETREGS, p, 0, &r) || r.orig_rax != SYS_read) continue;
        if ((long)r.rax <= (once ? 60000 : 0) || !on_inotify(p, (long)r.rdi)) continue;
        if (system(hook)) { fprintf(stderr, "helper: the hook failed\n"); return 3; }
        if (once) { ptrace(PTRACE_DETACH, p, 0, 0); waitpid(p, &st, 0); return WIFEXITED(st) ? WEXITSTATUS(st) : 1; }
    }
}
