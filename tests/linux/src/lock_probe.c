/*
 * File locks as fcntl(2) and flock(2) describe them: the record locks of processes (what F_GETLK reports, how ranges split and merge, what closing a descriptor
 * releases, a lock to the end of the file), a waiting F_SETLKW that gets its lock when the holder lets go, one a signal ends, the deadlock of two waiters, the
 * open file description locks, the whole-file flock locks (shared by dup and fork, apart from the record locks), and the errors. Every line is a fact the manual
 * pages promise. Only the parent prints: a child sends its answers through a pipe, so the order of the lines is fixed. The stored output is what a real Linux
 * printed (tools/linux-oracle.py); tests/case_linux_locks.py compares it with TouhouOS's.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static const char *PATH = "/tmp/lock_probe.dat";
static int g_out = -1;                              /* in a child: the pipe its lines go to */

static const char *ename(int e) {
    switch (e) {
    case 0: return "0";
    case EAGAIN: return "EAGAIN";
    case EACCES: return "EACCES";
    case EBADF: return "EBADF";
    case EINVAL: return "EINVAL";
    case EINTR: return "EINTR";
    case EDEADLK: return "EDEADLK";
    default: { static char b[24]; snprintf(b, sizeof b, "errno %d", e); return b; }
    }
}

/* A line: printed by the parent, sent up the pipe by a child ("child: ..."). */
static void say(const char *fmt, ...) {
    char b[256];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    if (g_out >= 0) dprintf(g_out, "child: %s\n", b);
    else printf("%s\n", b);
    fflush(stdout);
}

static int lk(int fd, int cmd, short type, off_t start, off_t len) {
    struct flock l = { .l_type = type, .l_whence = SEEK_SET, .l_start = start, .l_len = len };
    return fcntl(fd, cmd, &l) == 0 ? 0 : errno;
}

/* What F_GETLK (or F_OFD_GETLK) says about a lock of `type` on [start, start + len): "unlocked", or the lock in the way. */
static const char *getlk(int fd, int cmd, short type, off_t start, off_t len, pid_t holder) {
    static char b[96];
    struct flock l = { .l_type = type, .l_whence = SEEK_SET, .l_start = start, .l_len = len };
    if (fcntl(fd, cmd, &l)) { snprintf(b, sizeof b, "error %s", ename(errno)); return b; }
    if (l.l_type == F_UNLCK) return "unlocked";
    snprintf(b, sizeof b, "a %s lock, start %ld, len %ld, pid %s", l.l_type == F_WRLCK ? "write" : "read", (long)l.l_start, (long)l.l_len,
             l.l_pid == holder ? "of the holder" : l.l_pid == -1 ? "-1" : "of someone else");
    return b;
}

static void msleep(int ms) { struct timespec t = { ms / 1000, (ms % 1000) * 1000000L }; nanosleep(&t, NULL); }

/* Runs fn in a child with a descriptor of its own (O_RDWR) and prints what it says; returns when it has ended. sync: a pipe whose write end the child gets (to say
 * "I am about to wait") and whose read end the parent may read; NULL for none. */
static pid_t start_child(void (*fn)(int fd, int sync), int *sync_rd, int *lines_rd) {
    int lines[2], sync[2];
    pipe(lines);
    pipe(sync);
    fflush(stdout);
    pid_t pid = fork();
    if (pid == 0) {
        close(lines[0]);
        close(sync[0]);
        g_out = lines[1];
        int fd = open(PATH, O_RDWR);
        fn(fd, sync[1]);
        _exit(0);
    }
    close(lines[1]);
    close(sync[1]);
    *sync_rd = sync[0];
    *lines_rd = lines[0];
    return pid;
}

static void finish_child(pid_t pid, int sync_rd, int lines_rd) {
    char b[4096];
    ssize_t n, used = 0;
    while ((n = read(lines_rd, b + used, sizeof b - 1 - (size_t)used)) > 0) used += n;
    b[used] = 0;
    fputs(b, stdout);
    fflush(stdout);
    close(lines_rd);
    close(sync_rd);
    waitpid(pid, NULL, 0);
}

static void run_child(void (*fn)(int fd, int sync)) {
    int s, l;
    pid_t pid = start_child(fn, &s, &l);
    finish_child(pid, s, l);
}

/* ---- the children */

static void c_meets_parent(int fd, int sync) {
    (void)sync;
    pid_t parent = getppid();
    say("F_GETLK for a write lock on byte 0: %s", getlk(fd, F_GETLK, F_WRLCK, 0, 1, parent));
    say("F_SETLK of a read lock on bytes 5..9: %s", ename(lk(fd, F_SETLK, F_RDLCK, 5, 5)));
    say("F_SETLK of a write lock on bytes 10..19, next to it: %s", ename(lk(fd, F_SETLK, F_WRLCK, 10, 10)));
    say("F_GETLK for a read lock on all 100 bytes: %s", getlk(fd, F_GETLK, F_RDLCK, 0, 100, parent));
}

static void c_after_split(int fd, int sync) {
    (void)sync;
    pid_t parent = getppid();
    say("byte 45 (in the hole): %s", getlk(fd, F_GETLK, F_WRLCK, 45, 1, parent));
    say("byte 10: %s", getlk(fd, F_GETLK, F_WRLCK, 10, 1, parent));
    say("byte 70: %s", getlk(fd, F_GETLK, F_WRLCK, 70, 1, parent));
}

static void c_after_merge(int fd, int sync) {
    (void)sync;
    pid_t parent = getppid();
    say("a write lock on byte 5 meets: %s", getlk(fd, F_GETLK, F_WRLCK, 5, 1, parent));
    say("F_SETLK of a read lock on bytes 0..19 beside the parent's: %s", ename(lk(fd, F_SETLK, F_RDLCK, 0, 20)));
}

static void c_query_upgrade(int fd, int sync) {
    (void)sync;
    say("a read lock on byte 0 meets: %s", getlk(fd, F_GETLK, F_RDLCK, 0, 1, getppid()));
}

static void c_query_all(int fd, int sync) {
    (void)sync;
    say("a write lock on all 100 bytes meets: %s", getlk(fd, F_GETLK, F_WRLCK, 0, 100, getppid()));
}

static void c_query_far(int fd, int sync) {
    (void)sync;
    say("a write lock on byte 1000 meets: %s", getlk(fd, F_GETLK, F_WRLCK, 1000, 1, getppid()));
}

static void c_waits(int fd, int sync) {
    write(sync, "W", 1);
    int r = lk(fd, F_SETLKW, F_WRLCK, 0, 10);
    say("F_SETLKW of a write lock on bytes 0..9, while the parent held them: %s", ename(r));
}

static void on_alarm(int sig) { (void)sig; }

static void c_interrupted(int fd, int sync) {
    (void)sync;
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_alarm;                       /* no SA_RESTART */
    sigaction(SIGALRM, &sa, NULL);
    alarm(1);
    int r = lk(fd, F_SETLKW, F_WRLCK, 0, 10);
    say("F_SETLKW that SIGALRM ends: %s", ename(r));
}

static void c_deadlock(int fd, int sync) {
    say("F_SETLK of a write lock on byte 1: %s", ename(lk(fd, F_SETLK, F_WRLCK, 1, 1)));
    write(sync, "H", 1);
    int r = lk(fd, F_SETLKW, F_WRLCK, 0, 1);                           /* waits for the parent, who will ask for byte 1 */
    say("F_SETLKW of byte 0, after the parent let go: %s", ename(r));
}

static int g_fdA = -1;
static void c_flock_unlock(int fd, int sync) {
    (void)fd;
    (void)sync;
    say("flock(LOCK_UN) on the inherited descriptor: %s", ename(flock(g_fdA, LOCK_UN) ? errno : 0));
}

/* Two modes the oracle does not run, for TouhouOS's tests of one table for both personalities:
 *   lock_probe try FILE           what a Linux program finds on FILE: F_GETLK of a write lock on all of it, F_SETLK of one, flock(LOCK_EX | LOCK_NB)
 *   lock_probe hold FILE SECONDS  holds an fcntl write lock on all of FILE for a while */
static int modes(int argc, char **argv) {
    if (argc > 2 && !strcmp(argv[1], "try")) {
        int fd = open(argv[2], O_RDWR);
        struct flock l = { .l_type = F_WRLCK, .l_whence = SEEK_SET, .l_start = 0, .l_len = 0 };
        if (fd < 0 || fcntl(fd, F_GETLK, &l)) { printf("cannot look: %s\n", ename(errno)); return 1; }
        if (l.l_type == F_UNLCK) printf("F_GETLK: unlocked\n");
        else printf("F_GETLK: a %s lock of pid %d\n", l.l_type == F_WRLCK ? "write" : "read", (int)l.l_pid);
        printf("F_SETLK: %s\n", ename(lk(fd, F_SETLK, F_WRLCK, 0, 0)));
        printf("flock: %s\n", ename(flock(fd, LOCK_EX | LOCK_NB) ? errno : 0));
        return 0;
    }
    if (argc > 3 && !strcmp(argv[1], "hold")) {
        int fd = open(argv[2], O_RDWR | O_CREAT, 0644);
        printf("hold: %s\n", ename(lk(fd, F_SETLK, F_WRLCK, 0, 0)));
        fflush(stdout);
        sleep((unsigned)atoi(argv[3]));
        return 0;
    }
    return -1;
}

int main(int argc, char **argv) {
    if (argc > 1) return modes(argc, argv);
    char data[100];
    memset(data, 'x', sizeof data);
    unlink(PATH);
    int fd = open(PATH, O_RDWR | O_CREAT | O_TRUNC, 0644);
    write(fd, data, sizeof data);
    pid_t me = getpid();
    int s, l;
    char c;

    say("--- record locks between two processes");
    say("F_GETLK on a file nobody locks: %s", getlk(fd, F_GETLK, F_WRLCK, 0, 100, me));
    say("F_SETLK of a write lock on bytes 0..9: %s", ename(lk(fd, F_SETLK, F_WRLCK, 0, 10)));
    run_child(c_meets_parent);
    say("the parent's own lock is no obstacle to it: %s", getlk(fd, F_GETLK, F_WRLCK, 0, 100, me));

    say("--- a range is split, and adjacent ranges of one kind merge");
    say("write lock on bytes 0..99: %s", ename(lk(fd, F_SETLK, F_WRLCK, 0, 100)));
    say("unlock bytes 40..59: %s", ename(lk(fd, F_SETLK, F_UNLCK, 40, 20)));
    run_child(c_after_split);
    lk(fd, F_SETLK, F_UNLCK, 0, 0);
    say("read locks on bytes 0..9 and 10..19: %s %s", ename(lk(fd, F_SETLK, F_RDLCK, 0, 10)), ename(lk(fd, F_SETLK, F_RDLCK, 10, 10)));
    run_child(c_after_merge);
    say("the read lock becomes a write lock, the child's read lock gone with it: %s", ename(lk(fd, F_SETLK, F_WRLCK, 0, 20)));
    run_child(c_query_upgrade);

    say("--- closing any descriptor of the file releases the process's locks");
    int fd2 = open(PATH, O_RDONLY);
    close(fd2);
    run_child(c_query_all);
    say("a write lock from byte 50 to the end of the file: %s", ename(lk(fd, F_SETLK, F_WRLCK, 50, 0)));
    run_child(c_query_far);
    lk(fd, F_SETLK, F_UNLCK, 0, 0);

    say("--- F_SETLKW waits");
    lk(fd, F_SETLK, F_WRLCK, 0, 10);
    pid_t pid = start_child(c_waits, &s, &l);
    read(s, &c, 1);
    msleep(300);
    say("the parent unlocks bytes 0..9: %s", ename(lk(fd, F_SETLK, F_UNLCK, 0, 10)));
    finish_child(pid, s, l);
    lk(fd, F_SETLK, F_WRLCK, 0, 10);
    run_child(c_interrupted);
    lk(fd, F_SETLK, F_UNLCK, 0, 0);

    say("--- two processes that would wait for each other");
    say("the parent locks byte 0: %s", ename(lk(fd, F_SETLK, F_WRLCK, 0, 1)));
    pid = start_child(c_deadlock, &s, &l);
    read(s, &c, 1);
    msleep(500);
    say("F_SETLKW of byte 1, held by the child that waits for byte 0: %s", ename(lk(fd, F_SETLKW, F_WRLCK, 1, 1)));
    say("the parent unlocks byte 0: %s", ename(lk(fd, F_SETLK, F_UNLCK, 0, 1)));
    finish_child(pid, s, l);

    say("--- open file description locks");
    int a = open(PATH, O_RDWR), b = open(PATH, O_RDWR);
    say("F_OFD_SETLK of a write lock on bytes 0..9 through one open file: %s", ename(lk(a, F_OFD_SETLK, F_WRLCK, 0, 10)));
    say("the same through another open file of the same process: %s", ename(lk(b, F_OFD_SETLK, F_WRLCK, 0, 10)));
    say("F_OFD_GETLK through the other: %s", getlk(b, F_OFD_GETLK, F_WRLCK, 0, 10, me));
    say("a process's F_SETLK meets it: %s", ename(lk(fd, F_SETLK, F_WRLCK, 0, 10)));
    struct flock bad = { .l_type = F_WRLCK, .l_whence = SEEK_SET, .l_start = 0, .l_len = 1, .l_pid = 1 };
    say("F_OFD_SETLK with l_pid not 0: %s", ename(fcntl(b, F_OFD_SETLK, &bad) ? errno : 0));
    close(a);
    say("after the first open file is closed, the other gets it: %s", ename(lk(b, F_OFD_SETLK, F_WRLCK, 0, 10)));
    close(b);

    say("--- flock");
    g_fdA = open(PATH, O_RDONLY);
    int fdB = open(PATH, O_RDONLY);
    say("LOCK_EX through one open file: %s", ename(flock(g_fdA, LOCK_EX) ? errno : 0));
    say("LOCK_EX | LOCK_NB through another: %s", ename(flock(fdB, LOCK_EX | LOCK_NB) ? errno : 0));
    say("LOCK_SH | LOCK_NB through another: %s", ename(flock(fdB, LOCK_SH | LOCK_NB) ? errno : 0));
    int dupA = dup(g_fdA);
    say("LOCK_EX | LOCK_NB through a dup of the first: %s", ename(flock(dupA, LOCK_EX | LOCK_NB) ? errno : 0));
    say("an fcntl write lock on the whole file beside it: %s", ename(lk(fd, F_SETLK, F_WRLCK, 0, 0)));
    lk(fd, F_SETLK, F_UNLCK, 0, 0);
    run_child(c_flock_unlock);
    say("after the child unlocked the shared open file, LOCK_EX | LOCK_NB through the other: %s", ename(flock(fdB, LOCK_EX | LOCK_NB) ? errno : 0));
    close(dupA);
    close(g_fdA);
    close(fdB);

    say("--- errors");
    int ro = open(PATH, O_RDONLY), wo = open(PATH, O_WRONLY);
    say("a write lock through a read-only descriptor: %s", ename(lk(ro, F_SETLK, F_WRLCK, 0, 1)));
    say("a read lock through a write-only descriptor: %s", ename(lk(wo, F_SETLK, F_RDLCK, 0, 1)));
    say("l_type 7: %s", ename(lk(fd, F_SETLK, 7, 0, 1)));
    say("F_GETLK of F_UNLCK: %s", getlk(fd, F_GETLK, F_UNLCK, 0, 1, me));
    say("l_start -1 from SEEK_SET: %s", ename(lk(fd, F_SETLK, F_WRLCK, -1, 1)));
    say("flock with no operation: %s", ename(flock(fd, 0) ? errno : 0));
    say("flock with LOCK_SH | LOCK_EX: %s", ename(flock(fd, LOCK_SH | LOCK_EX) ? errno : 0));
    close(ro);
    close(wo);
    int closed = dup(fd);
    close(closed);
    say("a closed descriptor: %s %s", ename(lk(closed, F_SETLK, F_WRLCK, 0, 1)), ename(flock(closed, LOCK_EX) ? errno : 0));
    close(fd);
    unlink(PATH);
    return 0;
}
