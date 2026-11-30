/* limits3: the per-user limits of the third round (docs/HARDENING.md, third round, "Limits"), run as kerneltest=limits3 with `usermem=1024` (tests/case_hardening3.py).
 *
 * RLIMIT_NPROC counts threads, as Linux does. The lines that start with "nproc:" are what Linux 6.18 printed for the same steps (a program run in a fresh user
 * namespace, where the count starts empty, with the limit at 5): the main thread and four more fill the limit, the next thread and a fork fail with EAGAIN, and once
 * the threads are gone four children can be forked and the fifth cannot. Root is exempt.
 *
 * The memory pipes and AF_UNIX sockets hold is limited per user (here to 1 MiB by usermem=1024): pipes until ENFILE, stream pairs until ENOBUFS, datagrams until
 * ENOBUFS; /proc/usermem shows the user's bytes, everything comes back when the descriptors are closed, and root is exempt.
 *
 * Prints LIMITS3 PASS or LIMITS3 FAIL; exit status 0 or 1. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <time.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/wait.h>

#define USER 5000

static int g_fails;

static void expect(int ok, const char *what) {
    printf("  %s: %s\n", what, ok ? "ok" : "FAIL");
    if (!ok) g_fails++;
}

static void *sleeper(void *a) { (void)a; struct timespec ts = { 0, 300000000 }; nanosleep(&ts, NULL); return NULL; }

/* The oracle's steps (see the header); returns the number of failures. */
static void nproc_steps(int as_root) {
    struct rlimit r = { 5, 5 };
    if (setrlimit(RLIMIT_NPROC, &r)) { printf("  setrlimit: errno %d\n", errno); g_fails++; return; }
    pthread_t t[16];
    int n = 0, e = 0;
    for (; n < 16; n++) { e = pthread_create(&t[n], NULL, sleeper, NULL); if (e) break; }
    printf("nproc: threads created besides the main one: %d, then %s\n", n, e ? strerror(e) : "no error");
    pid_t p = fork();
    if (p == 0) _exit(0);
    printf("nproc: fork with %d tasks alive: %s\n", n + 1, p < 0 ? strerror(errno) : "worked");
    if (p > 0) waitpid(p, NULL, 0);
    for (int i = 0; i < n; i++) pthread_join(t[i], NULL);
    struct timespec settle = { 0, 50000000 };
    nanosleep(&settle, NULL);                                       /* a joined thread's task may still be on its way out for a moment (its tid word is cleared first) */
    pid_t kids[8];
    int k = 0;
    for (; k < 8; k++) {
        kids[k] = fork();
        if (kids[k] == 0) { struct timespec ts = { 0, 300000000 }; nanosleep(&ts, NULL); _exit(0); }
        if (kids[k] < 0) break;
    }
    printf("nproc: after the threads are gone: %d children forked, then %s\n", k, k < 8 ? strerror(errno) : "no error");
    for (int i = 0; i < k; i++) waitpid(kids[i], NULL, 0);
    if (as_root) expect(n == 16 && k == 8, "root is not limited by RLIMIT_NPROC");
    else expect(n == 4 && e == EAGAIN && k == 4, "RLIMIT_NPROC counts threads (4 threads, EAGAIN, 4 children, EAGAIN: as on Linux)");
}

static long held(int uid) {
    char buf[1024];
    int fd = open("/proc/usermem", O_RDONLY);
    if (fd < 0) return -1;
    long n = read(fd, buf, sizeof buf - 1);
    close(fd);
    if (n <= 0) return -1;
    buf[n] = 0;
    char key[32];
    snprintf(key, sizeof key, "uid %d ", uid);
    char *s = strstr(buf, key);
    return s ? strtol(s + strlen(key), NULL, 10) : 0;
}

static long limit_bytes(void) {
    char buf[256];
    int fd = open("/proc/usermem", O_RDONLY);
    if (fd < 0) return -1;
    long n = read(fd, buf, sizeof buf - 1);
    close(fd);
    if (n <= 0) return -1;
    buf[n] = 0;
    return strncmp(buf, "limit ", 6) ? -1 : strtol(buf + 6, NULL, 10);
}

/* Pipes, stream pairs and datagrams until the user's limit; returns how many pipes were made (root: all 100 it asks for). */
static void memory_steps(int as_root) {
    int uid = as_root ? 0 : USER;
    long lim = limit_bytes();
    static int fds[600];
    int n = 0, e = 0;
    while (n + 2 <= 200) {
        if (pipe(&fds[n])) { e = errno; break; }
        n += 2;
    }
    long h = held(uid);
    printf("usermem: %d pipes, then %s; uid %d holds %ld of %ld bytes\n", n / 2, e ? strerror(e) : "no error", uid, h, lim);
    if (as_root) expect(n == 200 && e == 0, "root makes 100 pipes beyond the limit");
    else expect(e == ENFILE && n / 2 >= 16 && h <= lim && h > lim - 64 * 1024, "pipes stop with ENFILE at the user's limit");
    for (int i = 0; i < n; i++) close(fds[i]);
    expect(held(uid) == 0, "closing the pipes gives the memory back");
    if (as_root) return;
    n = 0, e = 0;
    while (n + 2 <= 200) {
        if (socketpair(AF_UNIX, SOCK_STREAM, 0, &fds[n])) { e = errno; break; }
        n += 2;
    }
    printf("usermem: %d stream pairs, then %s; uid %d holds %ld bytes\n", n / 2, e ? strerror(e) : "no error", uid, held(uid));
    expect(e == ENOBUFS && n / 2 >= 8, "stream pairs stop with ENOBUFS at the user's limit");
    for (int i = 0; i < n; i++) close(fds[i]);
    expect(held(uid) == 0, "closing the pairs gives the memory back");
    int pairs = 0, sent = 0;
    e = 0;
    static char dgram[16384];
    for (; pairs < 8 && !e; pairs++) {
        if (socketpair(AF_UNIX, SOCK_DGRAM, 0, &fds[2 * pairs])) { e = errno; break; }
        fcntl(fds[2 * pairs], F_SETFL, O_NONBLOCK);
        for (;;) {
            long w = write(fds[2 * pairs], dgram, sizeof dgram);
            if (w < 0) { if (errno != EAGAIN) e = errno; break; }
            sent++;
        }
    }
    printf("usermem: %d datagrams of 16 KiB in %d pairs nobody reads, then %s; uid %d holds %ld bytes\n", sent, pairs, e ? strerror(e) : "no error", uid, held(uid));
    expect(e == ENOBUFS, "unread datagrams stop with ENOBUFS at the user's limit");
    for (int i = 0; i < 2 * pairs; i++) close(fds[i]);
    expect(held(uid) == 0, "closing the datagram pairs gives the memory back");
    int p[2];
    expect(pipe(p) == 0, "a pipe works again");
    close(p[0]);
    close(p[1]);
}

int main(void) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    printf("limits3: per-user limits begin\n");
    if (getuid() != 0) { printf("limits3: must start as root\nLIMITS3 FAIL\n"); return 1; }
    pid_t c = fork();
    if (c == 0) { nproc_steps(1); memory_steps(1); _exit(g_fails); }
    int st = 0;
    waitpid(c, &st, 0);
    g_fails += WIFEXITED(st) ? WEXITSTATUS(st) : 1;
    c = fork();
    if (c == 0) {
        if (setgid(USER) || setuid(USER)) _exit(99);
        nproc_steps(0);
        memory_steps(0);
        _exit(g_fails);
    }
    waitpid(c, &st, 0);
    g_fails += WIFEXITED(st) ? WEXITSTATUS(st) : 1;
    printf(g_fails ? "LIMITS3 FAIL\n" : "LIMITS3 PASS\n");
    return g_fails ? 1 : 0;
}
