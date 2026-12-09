/* fdpass: what a native Wayland compositor asks of the kernel besides plain sockets (docs/WAYLAND.md, phase W0), checked from a native program.
 *
 *   fdpass                 every check below; one line each, then "fdpass: all N checks passed" (status 0), or "FAIL ..." lines (status 1)
 *   fdpass listen PATH     listens on the AF_UNIX socket PATH, takes one connection, prints the header of the first message it reads as a Wayland
 *                          message (object, opcode, size) and closes it: what a client that asks for a display sends first (tests/case_wayland.py)
 *
 * The checks: open files travel in SCM_RIGHTS over a stream and a datagram socketpair, alone and three at a time, to this process and to a child; a tmpfs file
 * that travelled is the same pages on both sides (mapped MAP_SHARED, a child's store seen by the parent); MSG_CMSG_CLOEXEC; MSG_CTRUNC when the control buffer
 * is short (the descriptors that did not fit are not left open); a bad descriptor is EBADF; SCM_CREDENTIALS to a socket with SO_PASSCRED; poll over 200
 * descriptors and the RLIMIT_NOFILE limit; a negative descriptor is POLLNVAL for a native program; ppoll's time limit and its signal mask.
 * Lives in /ScarletDevilMansion/lib/kernel-tests (in nobody's PATH). Written from the manual pages sendmsg(2), recvmsg(2), cmsg(3), unix(7), poll(2), ppoll(2).
 * The same file builds on a Linux with glibc (gcc -D_GNU_SOURCE user/test/fdpass.c) and passes there, which is how its expectations were checked against a
 * real Linux (WSL, 2026-12-08); the two places where the personalities differ on purpose are marked __linux__. */
#ifdef __linux__
#define _GNU_SOURCE
#endif
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>

static int g_checks, g_failed;

static void check(int ok, const char *what) {
    g_checks++;
    if (ok) printf("ok: %s\n", what);
    else { printf("FAIL: %s (errno %d)\n", what, errno); g_failed++; }
}

static long now_ms(void) {
    struct timespec ts;
    clock_gettime(1, &ts);                                  /* CLOCK_MONOTONIC */
    return ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* Sends one byte with the descriptors fds[0..n) attached. */
static ssize_t send_fds(int sock, const int *fds, int n) {
    char byte = 'w';
    struct iovec iov = { &byte, 1 };
    char ctl[CMSG_SPACE(sizeof(int) * 8)];
    memset(ctl, 0, sizeof ctl);
    struct msghdr m;
    memset(&m, 0, sizeof m);
    m.msg_iov = &iov;
    m.msg_iovlen = 1;
    if (n) {
        m.msg_control = ctl;
        m.msg_controllen = CMSG_SPACE(sizeof(int) * (size_t)n);
        struct cmsghdr *c = CMSG_FIRSTHDR(&m);
        c->cmsg_level = SOL_SOCKET;
        c->cmsg_type = SCM_RIGHTS;
        c->cmsg_len = CMSG_LEN(sizeof(int) * (size_t)n);
        memcpy(CMSG_DATA(c), fds, sizeof(int) * (size_t)n);
    }
    return sendmsg(sock, &m, 0);
}

/* The same with msg_controllen = CMSG_LEN, the padding of the last control message left out: what libwayland sends (20 bytes for one descriptor). */
static ssize_t send_fds_unpadded(int sock, const int *fds, int n) {
    char byte = 'u';
    struct iovec iov = { &byte, 1 };
    char ctl[CMSG_SPACE(sizeof(int) * 8)];
    memset(ctl, 0, sizeof ctl);
    struct msghdr m;
    memset(&m, 0, sizeof m);
    m.msg_iov = &iov;
    m.msg_iovlen = 1;
    m.msg_control = ctl;
    m.msg_controllen = CMSG_LEN(sizeof(int) * (size_t)n);
    struct cmsghdr *c = CMSG_FIRSTHDR(&m);
    c->cmsg_level = SOL_SOCKET;
    c->cmsg_type = SCM_RIGHTS;
    c->cmsg_len = CMSG_LEN(sizeof(int) * (size_t)n);
    memcpy(CMSG_DATA(c), fds, sizeof(int) * (size_t)n);
    return sendmsg(sock, &m, 0);
}

/* Receives one byte and up to `room` descriptors into fds; *got is how many came, *flags the msg_flags. */
static ssize_t recv_fds(int sock, int *fds, int room, int *got, int *flags, int rflags) {
    char byte;
    struct iovec iov = { &byte, 1 };
    char ctl[CMSG_SPACE(sizeof(int) * 8)];
    struct msghdr m;
    memset(&m, 0, sizeof m);
    m.msg_iov = &iov;
    m.msg_iovlen = 1;
    m.msg_control = ctl;
    m.msg_controllen = CMSG_SPACE(sizeof(int) * (size_t)room);
    *got = 0;
    ssize_t r = recvmsg(sock, &m, rflags);
    if (r < 0) return r;
    *flags = m.msg_flags;
    for (struct cmsghdr *c = CMSG_FIRSTHDR(&m); c; c = CMSG_NXTHDR(&m, c)) {
        if (c->cmsg_level != SOL_SOCKET || c->cmsg_type != SCM_RIGHTS) continue;
        int n = (int)((c->cmsg_len - CMSG_LEN(0)) / sizeof(int));
        for (int i = 0; i < n && *got < 8; i++) memcpy(&fds[(*got)++], CMSG_DATA(c) + i * sizeof(int), sizeof(int));
    }
    return r;
}

/* An unlinked file in the tmpfs /tmp, one page long: what a Wayland client's memfd is on TouhouOS. */
static int tmp_page(const char *tag) {
    char path[64];
    snprintf(path, sizeof path, "/tmp/fdpass-%d-%s", (int)getpid(), tag);
    int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) return -1;
    unlink(path);
    if (ftruncate(fd, 4096) < 0) { close(fd); return -1; }
    return fd;
}

static int open_count(void) {
    int n = 0;
    for (int fd = 0; fd < 256; fd++) if (fcntl(fd, F_GETFD) >= 0) n++;
    return n;
}

static void fd_passing(void) {
    int sv[2];
    check(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0, "socketpair(AF_UNIX, SOCK_STREAM)");
    int page = tmp_page("a");
    check(page >= 0, "a one-page file in /tmp");
    check(send_fds(sv[0], &page, 1) == 1, "sendmsg with SCM_RIGHTS (one descriptor)");
    int got[8], n = 0, flags = 0;
    check(recv_fds(sv[1], got, 1, &n, &flags, MSG_CMSG_CLOEXEC) == 1 && n == 1 && got[0] != page, "recvmsg gives a new descriptor");
    struct stat a, b;
    check(n == 1 && fstat(page, &a) == 0 && fstat(got[0], &b) == 0 && a.st_ino == b.st_ino && a.st_dev == b.st_dev, "it is the same file (device and inode)");
    check(n == 1 && (fcntl(got[0], F_GETFD) & FD_CLOEXEC), "MSG_CMSG_CLOEXEC made it close-on-exec");
    char *m1 = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, page, 0);
    char *m2 = n == 1 ? mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, got[0], 0) : MAP_FAILED;
    check(m1 != MAP_FAILED && m2 != MAP_FAILED, "both descriptors map MAP_SHARED");
    if (m1 != MAP_FAILED && m2 != MAP_FAILED) {
        strcpy(m1, "a pixel");
        check(strcmp(m2, "a pixel") == 0, "a store through one mapping is seen through the other");
    }
    if (n == 1) close(got[0]);

    /* without MSG_CMSG_CLOEXEC */
    check(send_fds(sv[0], &page, 1) == 1 && recv_fds(sv[1], got, 1, &n, &flags, 0) == 1 && n == 1 && !(fcntl(got[0], F_GETFD) & FD_CLOEXEC),
          "without MSG_CMSG_CLOEXEC the descriptor stays open across exec");
    if (n == 1) close(got[0]);

    /* to a child: it maps what it got and writes; the parent sees the store (the shm pool of a Wayland client and its compositor) */
    pid_t pid = fork();
    if (pid == 0) {
        int fds[8], k = 0, fl = 0;
        if (recv_fds(sv[1], fds, 1, &k, &fl, 0) != 1 || k != 1) _exit(2);
        char *m = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fds[0], 0);
        if (m == MAP_FAILED) _exit(3);
        strcpy(m + 100, "from the child");
        _exit(0);
    }
    check(send_fds(sv[0], &page, 1) == 1, "sendmsg to a child");
    int st = -1;
    waitpid(pid, &st, 0);
    check(WIFEXITED(st) && WEXITSTATUS(st) == 0 && m1 != MAP_FAILED && strcmp(m1 + 100, "from the child") == 0, "the child's store through its mapping is the parent's page");

    /* three at once: a pipe's two ends and the file */
    int p[2];
    check(pipe(p) == 0, "pipe");
    int three[3] = { p[0], p[1], page };
    check(send_fds(sv[0], three, 3) == 1 && recv_fds(sv[1], got, 3, &n, &flags, 0) == 1 && n == 3, "three descriptors in one message");
    if (n == 3) {
        char c = 0;
        check(write(got[1], "x", 1) == 1 && read(got[0], &c, 1) == 1 && c == 'x', "the pipe works through the received ends");
        for (int i = 0; i < 3; i++) close(got[i]);
    }

    /* MSG_CTRUNC: CMSG_SPACE(sizeof(int)) has room for two of the three (the space is padded to 8 bytes; Linux fills it the same way); the third is not left open */
    int before = open_count();
    check(send_fds(sv[0], three, 3) == 1 && recv_fds(sv[1], got, 1, &n, &flags, 0) == 1 && n == 2 && (flags & MSG_CTRUNC),
          "a short control buffer: the descriptors that fit, and MSG_CTRUNC");
    for (int i = 0; i < n; i++) close(got[i]);
    check(open_count() == before, "the descriptor that did not fit was closed");

    /* a descriptor that is not open */
    int bad = 200;
    close(bad);
    errno = 0;
    check(send_fds(sv[0], &bad, 1) < 0 && errno == EBADF, "SCM_RIGHTS with a closed descriptor: EBADF");

    /* SCM_CREDENTIALS to a socket with SO_PASSCRED */
    int one = 1;
    check(setsockopt(sv[1], SOL_SOCKET, SO_PASSCRED, &one, sizeof one) == 0, "SO_PASSCRED");
    char byte = 'c', in = 0;
    struct iovec iov = { &byte, 1 };
    struct msghdr m;
    memset(&m, 0, sizeof m);
    m.msg_iov = &iov;
    m.msg_iovlen = 1;
    check(sendmsg(sv[0], &m, 0) == 1, "sendmsg without control data");
    char ctl[CMSG_SPACE(sizeof(struct ucred))];
    struct iovec iov2 = { &in, 1 };
    memset(&m, 0, sizeof m);
    m.msg_iov = &iov2;
    m.msg_iovlen = 1;
    m.msg_control = ctl;
    m.msg_controllen = sizeof ctl;
    struct ucred cr = { 0, 0, 0 };
    int have = 0;
    if (recvmsg(sv[1], &m, 0) == 1)
        for (struct cmsghdr *c = CMSG_FIRSTHDR(&m); c; c = CMSG_NXTHDR(&m, c))
            if (c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_CREDENTIALS) { memcpy(&cr, CMSG_DATA(c), sizeof cr); have = 1; }
    check(have && cr.pid == getpid() && cr.uid == getuid() && cr.gid == getgid(), "SCM_CREDENTIALS names the sender");
    close(sv[0]);
    close(sv[1]);

    /* msg_controllen = CMSG_LEN (libwayland's way): until 2026-12-08 the kernel stepped past the end of the control data and read a header from
     * beyond its buffer (EINVAL, or a kernel #GP in memcpy when GTK 3 sent its first wl_shm.create_pool); 20 times, with one and with three */
    check(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0, "socketpair for CMSG_LEN-sized control data");
    int okay = 0;
    for (int i = 0; i < 20; i++) {
        int k = (i & 1) ? 3 : 1, arr[3] = { page, page, page };
        n = 0;
        if (send_fds_unpadded(sv[0], arr, k) == 1 && recv_fds(sv[1], got, 3, &n, &flags, 0) == 1 && n == k) okay++;
        for (int j = 0; j < n; j++) close(got[j]);
    }
    check(okay == 20, "SCM_RIGHTS with msg_controllen = CMSG_LEN (no padding at the end, as libwayland sends it), 20 times");
    close(sv[0]);
    close(sv[1]);

    /* a datagram pair */
    check(socketpair(AF_UNIX, SOCK_DGRAM, 0, sv) == 0, "socketpair(AF_UNIX, SOCK_DGRAM)");
    check(send_fds(sv[0], &page, 1) == 1 && recv_fds(sv[1], got, 1, &n, &flags, 0) == 1 && n == 1, "a descriptor in a datagram");
    if (n == 1) close(got[0]);
    close(sv[0]);
    close(sv[1]);
    close(p[0]);
    close(p[1]);
    close(page);
}

static volatile int g_usr1;
static void on_usr1(int sig) { (void)sig; g_usr1++; }

static void polling(void) {
    enum { PIPES = 100 };
    int r[PIPES], w[PIPES];
    int ok = 1;
    for (int i = 0; i < PIPES && ok; i++) {
        int p[2];
        if (pipe(p) < 0) ok = 0;
        else { r[i] = p[0]; w[i] = p[1]; }
    }
    check(ok, "100 pipes (200 descriptors)");
    if (!ok) return;
    struct pollfd *v = calloc(2 * PIPES, sizeof *v);
    for (int i = 0; i < PIPES; i++) {
        v[2 * i] = (struct pollfd){ r[i], POLLIN, 0 };
        v[2 * i + 1] = (struct pollfd){ w[i], POLLOUT, 0 };
    }
    int n = poll(v, 2 * PIPES, 0);
    check(n == PIPES, "poll of 200 descriptors: the 100 writing ends are ready (until 2026-12-08 more than 64 was EINVAL)");
    check(write(w[77], "!", 1) == 1, "a byte into pipe 77");
    n = poll(v, 2 * PIPES, 0);
    check(n == PIPES + 1 && (v[2 * 77].revents & POLLIN), "a byte in pipe 77: its reading end is ready too");
    struct rlimit rl;
    getrlimit(RLIMIT_NOFILE, &rl);
    struct pollfd *big = calloc(rl.rlim_cur + 1, sizeof *big);
    for (unsigned long i = 0; i <= rl.rlim_cur; i++) big[i] = (struct pollfd){ r[0], POLLIN, 0 };
    errno = 0;
    check(poll(big, rl.rlim_cur + 1, 0) < 0 && errno == EINVAL, "more entries than RLIMIT_NOFILE: EINVAL");
    check(poll(big, rl.rlim_cur, 0) == 0, "as many entries as RLIMIT_NOFILE (one descriptor named again and again) are taken");
    free(big);
    struct pollfd neg = { -1, POLLIN, 0 };
#ifdef __linux__
    check(poll(&neg, 1, 0) == 0 && neg.revents == 0, "a negative descriptor is ignored (POSIX; the native personality says POLLNVAL)");
#else
    check(poll(&neg, 1, 0) == 1 && (neg.revents & POLLNVAL), "a negative descriptor is POLLNVAL for a native program");
#endif

    /* ppoll: its time limit */
    struct pollfd quiet = { r[3], POLLIN, 0 };
    struct timespec ts = { 0, 60 * 1000000L };
    long t0 = now_ms();
    n = ppoll(&quiet, 1, &ts, NULL);
    long took = now_ms() - t0;
    check(n == 0 && took >= 60 && took < 2000, "ppoll with 60 ms and nothing ready: 0 after at least 60 ms");

    /* ppoll: its signal mask. SIGUSR1 is blocked and pending; ppoll with a mask that lets it through ends with EINTR after the handler, and the old mask is back */
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_usr1;
    sigaction(SIGUSR1, &sa, NULL);
    sigset_t block, empty, now;
    sigemptyset(&block);
    sigaddset(&block, SIGUSR1);
    sigemptyset(&empty);
    sigprocmask(SIG_BLOCK, &block, NULL);
    kill(getpid(), SIGUSR1);
    check(g_usr1 == 0, "SIGUSR1 blocked and pending");
    struct timespec long_ts = { 5, 0 };
    errno = 0;
    t0 = now_ms();
    n = ppoll(&quiet, 1, &long_ts, &empty);
    took = now_ms() - t0;
    check(n < 0 && errno == EINTR && g_usr1 == 1 && took < 2000, "ppoll with a mask that lets SIGUSR1 through: its handler, then EINTR at once");
    sigprocmask(SIG_BLOCK, NULL, &now);
#ifdef __linux__
    check(sigismember(&now, SIGUSR1) == 1, "after ppoll the old mask (SIGUSR1 blocked) is back");
#else
    check((now >> SIGUSR1) & 1, "after ppoll the old mask (SIGUSR1 blocked) is back");     /* (the native sigset_t is a word: bit n is signal n) */
#endif
    kill(getpid(), SIGUSR1);
    n = ppoll(&quiet, 1, &ts, NULL);
    check(n == 0 && g_usr1 == 1, "ppoll without a mask keeps SIGUSR1 blocked");
    sigprocmask(SIG_UNBLOCK, &block, NULL);
    check(g_usr1 == 2, "unblocked, the pending SIGUSR1 runs its handler");
    for (int i = 0; i < PIPES; i++) { close(r[i]); close(w[i]); }
    free(v);
}

static int listen_once(const char *path) {
    int s = socket(AF_UNIX, SOCK_STREAM, 0);
    struct sockaddr_un a;
    memset(&a, 0, sizeof a);
    a.sun_family = AF_UNIX;
    snprintf(a.sun_path, sizeof a.sun_path, "%s", path);
    unlink(path);
    if (s < 0 || bind(s, (struct sockaddr *)&a, sizeof a) < 0 || listen(s, 4) < 0) { printf("fdpass: cannot listen on %s (errno %d)\n", path, errno); return 1; }
    printf("fdpass: listening on %s\n", path);
    fflush(stdout);
    struct pollfd pf = { s, POLLIN, 0 };
    if (poll(&pf, 1, 120000) <= 0) { printf("fdpass: nobody connected\n"); return 1; }
    int c = accept(s, NULL, NULL);
    unsigned char buf[64];
    size_t got = 0;
    long t0 = now_ms();
    while (got < 8 && now_ms() - t0 < 10000) {
        struct pollfd cp = { c, POLLIN, 0 };
        if (poll(&cp, 1, 500) <= 0) continue;
        ssize_t r = read(c, buf + got, sizeof buf - got);
        if (r <= 0) break;
        got += (size_t)r;
    }
    if (got >= 8) {
        unsigned obj = buf[0] | buf[1] << 8 | buf[2] << 16 | (unsigned)buf[3] << 24;
        unsigned op = buf[4] | buf[5] << 8, size = buf[6] | buf[7] << 8;
        printf("fdpass: a client connected; its first message: object %u, opcode %u, size %u%s\n", obj, op, size,
               obj == 1 && op == 1 ? " (wl_display.get_registry)" : obj == 1 && op == 0 ? " (wl_display.sync)" : "");
    } else {
        printf("fdpass: a client connected and sent %zu bytes\n", got);
    }
    close(c);
    close(s);
    unlink(path);
    return 0;
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (argc == 3 && !strcmp(argv[1], "listen")) return listen_once(argv[2]);
    fd_passing();
    polling();
    if (g_failed) printf("fdpass: %d of %d checks FAILED\n", g_failed, g_checks);
    else printf("fdpass: all %d checks passed\n", g_checks);
    return g_failed ? 1 : 0;
}
