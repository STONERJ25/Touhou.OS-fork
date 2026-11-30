/*
 * Which blocking calls a signal handler installed with SA_RESTART restarts, and which fail with EINTR anyway (signal(7), "Interruption of system calls and
 * library functions by signal handlers"), through a statically linked C library. Every case runs twice, once with a handler without SA_RESTART and once with
 * SA_RESTART: the main thread blocks in the call, a helper thread interrupts it with SIGUSR1 after 300 ms and 300 ms later does what lets the call finish
 * (writes to the pipe, sends the datagram, connects, wakes the futex ...). A restarted call therefore succeeds; one that is not restarted has failed with EINTR
 * before that. Also: a transfer that had moved some bytes returns their count, and the time limits of SO_RCVTIMEO and SO_SNDTIMEO (a socket with one is never
 * restarted, and one that runs out is EAGAIN). Prints only what signal(7) promises and a real Linux shows (tools/linux-oracle.py); tests/case_linux_net2.py compares.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/futex.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define FIFO "/tmp/net2_restart.fifo"
#define USRV "/tmp/net2_restart.sock"

static volatile sig_atomic_t g_hits;
static void on_sig(int s) { (void)s; g_hits++; }

static void msleep(int ms) {
    struct timespec ts = { ms / 1000, (long)(ms % 1000) * 1000000L };
    while (nanosleep(&ts, &ts) != 0 && errno == EINTR) { }
}

static void install(int restart) {
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_sig;
    sa.sa_flags = restart ? SA_RESTART : 0;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGUSR1, &sa, NULL);
}

/* ---- the helper: interrupt, then finish */

typedef void (*Then)(long);
typedef struct { pthread_t target; Then then; long arg; } Job;

static void *helper(void *p) {
    Job *j = p;
    msleep(300);
    pthread_kill(j->target, SIGUSR1);
    msleep(300);
    if (j->then) j->then(j->arg);
    return NULL;
}

static pthread_t g_thr;
static Job g_job;

static void start(Then then, long arg) {
    g_hits = 0;
    g_job.target = pthread_self();
    g_job.then = then;
    g_job.arg = arg;
    pthread_create(&g_thr, NULL, helper, &g_job);
}

static void finish(const char *what, int restart, long r, int err) {
    pthread_join(g_thr, NULL);
    printf("%s, %s: ", what, restart ? "SA_RESTART" : "no SA_RESTART");
    if (r >= 0) printf("%ld", r);
    else if (err == EINTR) printf("-1 EINTR");
    else if (err == EAGAIN) printf("-1 EAGAIN");
    else printf("-1 errno %d", err);
    printf(" (handler ran %d)\n", (int)g_hits);
}

/* ---- what the helper does to let a call finish */

static int g_fd;                                       /* the descriptor the helper writes to, connects to ... */
static struct sockaddr_in g_in;
static struct sockaddr_un g_un;
static int g_futex;

static void then_write(long fd) { write((int)fd, "x", 1); }
static void then_read(long fd) {                      /* empties the queue: Linux wakes a UNIX stream writer only once a quarter of its buffer is left */
    static char b[65536];
    fcntl((int)fd, F_SETFL, fcntl((int)fd, F_GETFL) | O_NONBLOCK);
    while (read((int)fd, b, sizeof b) > 0) { }
}
static void then_udp(long fd) { sendto((int)fd, "dgram", 5, 0, (struct sockaddr *)&g_in, sizeof g_in); }
static void then_tcp(long unused) { (void)unused; int c = socket(AF_INET, SOCK_STREAM, 0); connect(c, (struct sockaddr *)&g_in, sizeof g_in); g_fd = c; }
static void then_unix(long unused) { (void)unused; int c = socket(AF_UNIX, SOCK_STREAM, 0); connect(c, (struct sockaddr *)&g_un, sizeof g_un); g_fd = c; }
static void then_futex(long unused) { (void)unused; g_futex = 1; syscall(SYS_futex, &g_futex, FUTEX_WAKE, 1, NULL, NULL, 0); }
static void then_event(long fd) { unsigned long long one = 1; write((int)fd, &one, sizeof one); }
static void then_fifo(long unused) { (void)unused; int w = open(FIFO, O_WRONLY | O_NONBLOCK); g_fd = w; }

/* ---- the cases */

static int udp_bound(void) {
    int u = socket(AF_INET, SOCK_DGRAM, 0);
    memset(&g_in, 0, sizeof g_in);
    g_in.sin_family = AF_INET;
    g_in.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    bind(u, (struct sockaddr *)&g_in, sizeof g_in);
    socklen_t l = sizeof g_in;
    getsockname(u, (struct sockaddr *)&g_in, &l);
    return u;
}

/* What the helper sent after a call had already failed must not serve the next case. The datagram may still be on its way (a loopback that hands packets to
 * another thread), so a call that failed waits for it before it empties the queue. */
static void drain(int fd, long r) {
    char b[256];
    if (r < 0) {
        struct pollfd p = { fd, POLLIN, 0 };
        poll(&p, 1, 2000);
    }
    while (recv(fd, b, sizeof b, MSG_DONTWAIT) >= 0) { }
}

static void set_timeo(int fd, int opt, int ms) {
    struct timeval tv = { ms / 1000, (ms % 1000) * 1000 };
    setsockopt(fd, SOL_SOCKET, opt, &tv, sizeof tv);
}

static void fill_nonblocking(int fd) {
    static char b[4096];
    int fl = fcntl(fd, F_GETFL);
    fcntl(fd, F_SETFL, fl | O_NONBLOCK);
    while (write(fd, b, sizeof b) > 0) { }
    while (write(fd, b, 1) > 0) { }
    fcntl(fd, F_SETFL, fl);
}

static void restartable_calls(int rs) {
    char buf[256];
    long r;
    int p[2], sv[2];

    install(rs);
    pipe(p);
    start(then_write, p[1]);
    r = read(p[0], buf, sizeof buf);
    finish("read of an empty pipe", rs, r, errno);
    close(p[0]); close(p[1]);

    pipe(p);
    fill_nonblocking(p[1]);
    start(then_read, p[0]);
    r = write(p[1], "y", 1);
    finish("write of one byte to a full pipe", rs, r, errno);
    close(p[0]); close(p[1]);

    socketpair(AF_UNIX, SOCK_STREAM, 0, sv);
    start(then_write, sv[1]);
    r = read(sv[0], buf, sizeof buf);
    finish("read of a UNIX stream socket", rs, r, errno);
    close(sv[0]); close(sv[1]);

    socketpair(AF_UNIX, SOCK_DGRAM, 0, sv);
    start(then_write, sv[1]);
    r = recv(sv[0], buf, sizeof buf, 0);
    finish("recv of a UNIX datagram socket", rs, r, errno);
    close(sv[0]); close(sv[1]);

    socketpair(AF_UNIX, SOCK_SEQPACKET, 0, sv);
    start(then_write, sv[1]);
    struct iovec iov = { buf, sizeof buf };
    struct msghdr mh;
    memset(&mh, 0, sizeof mh);
    mh.msg_iov = &iov;
    mh.msg_iovlen = 1;
    r = recvmsg(sv[0], &mh, 0);
    finish("recvmsg of a UNIX SOCK_SEQPACKET socket", rs, r, errno);
    close(sv[0]); close(sv[1]);

    socketpair(AF_UNIX, SOCK_STREAM, 0, sv);
    fill_nonblocking(sv[0]);
    start(then_read, sv[1]);
    r = send(sv[0], "z", 1, 0);
    finish("send of one byte to a full UNIX stream socket", rs, r, errno);
    close(sv[0]); close(sv[1]);

    int u = udp_bound(), o = socket(AF_INET, SOCK_DGRAM, 0);
    start(then_udp, o);
    r = recvfrom(u, buf, sizeof buf, 0, NULL, NULL);
    finish("recvfrom of a UDP socket", rs, r, errno);
    drain(u, r);
    start(then_udp, o);
    mh.msg_controllen = 0;
    r = recvmsg(u, &mh, 0);
    finish("recvmsg of a UDP socket", rs, r, errno);
    drain(u, r);
    struct mmsghdr mm;
    memset(&mm, 0, sizeof mm);
    mm.msg_hdr.msg_iov = &iov;
    mm.msg_hdr.msg_iovlen = 1;
    start(then_udp, o);
    r = recvmmsg(u, &mm, 1, 0, NULL);
    finish("recvmmsg of a UDP socket", rs, r, errno);
    drain(u, r);
    struct timespec lim = { 5, 0 };
    start(then_udp, o);
    r = recvmmsg(u, &mm, 1, 0, &lim);
    finish("recvmmsg of a UDP socket with a timeout argument", rs, r, errno);
    drain(u, r);
    close(u); close(o);

    int l = socket(AF_INET, SOCK_STREAM, 0);
    int one = 1;
    setsockopt(l, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    memset(&g_in, 0, sizeof g_in);
    g_in.sin_family = AF_INET;
    g_in.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    bind(l, (struct sockaddr *)&g_in, sizeof g_in);
    socklen_t al = sizeof g_in;
    getsockname(l, (struct sockaddr *)&g_in, &al);
    listen(l, 5);
    g_fd = -1;
    start(then_tcp, 0);
    r = accept(l, NULL, NULL);
    finish("accept of a TCP listener", rs, r >= 0 ? 0 : r, errno);
    if (r >= 0) close((int)r);
    if (g_fd >= 0) close(g_fd);
    close(l);

    unlink(USRV);
    l = socket(AF_UNIX, SOCK_STREAM, 0);
    memset(&g_un, 0, sizeof g_un);
    g_un.sun_family = AF_UNIX;
    strcpy(g_un.sun_path, USRV);
    bind(l, (struct sockaddr *)&g_un, sizeof g_un);
    listen(l, 5);
    g_fd = -1;
    start(then_unix, 0);
    r = accept(l, NULL, NULL);
    finish("accept of a UNIX listener", rs, r >= 0 ? 0 : r, errno);
    if (r >= 0) close((int)r);
    if (g_fd >= 0) close(g_fd);
    close(l);
    unlink(USRV);

    pid_t child = fork();
    if (child == 0) { msleep(600); _exit(7); }
    start(NULL, 0);
    int st = 0;
    r = waitpid(child, &st, 0);
    finish("waitpid for a child that exits later", rs, r == child ? 0 : r, errno);
    if (r != child) waitpid(child, &st, 0);

    g_futex = 0;
    start(then_futex, 0);
    r = syscall(SYS_futex, &g_futex, FUTEX_WAIT, 0, NULL, NULL, 0);
    finish("futex FUTEX_WAIT without a time limit", rs, r, errno);

    int e = eventfd(0, 0);
    start(then_event, e);
    unsigned long long v = 0;
    r = read(e, &v, sizeof v);
    finish("read of an eventfd", rs, r, errno);
    close(e);

    unlink(FIFO);
    mkfifo(FIFO, 0600);
    g_fd = -1;
    start(then_fifo, 0);
    r = open(FIFO, O_RDONLY);
    finish("open of a FIFO for reading", rs, r >= 0 ? 0 : r, errno);
    if (r >= 0) close((int)r);
    if (g_fd >= 0) close(g_fd);
    unlink(FIFO);
}

static void never_restarted(int rs) {
    char buf[256];
    long r;
    int p[2], sv[2];
    install(rs);

    pipe(p);
    start(then_write, p[1]);
    struct pollfd pf = { p[0], POLLIN, 0 };
    r = poll(&pf, 1, 5000);
    finish("poll", rs, r, errno);
    close(p[0]); close(p[1]);

    pipe(p);
    start(then_write, p[1]);
    fd_set rd;
    FD_ZERO(&rd);
    FD_SET(p[0], &rd);
    struct timeval tv = { 5, 0 };
    r = select(p[0] + 1, &rd, NULL, NULL, &tv);
    finish("select", rs, r, errno);
    close(p[0]); close(p[1]);

    pipe(p);
    int ep = epoll_create1(0);
    struct epoll_event ev = { EPOLLIN, { 0 } };
    epoll_ctl(ep, EPOLL_CTL_ADD, p[0], &ev);
    start(then_write, p[1]);
    r = epoll_wait(ep, &ev, 1, 5000);
    finish("epoll_wait", rs, r, errno);
    close(ep); close(p[0]); close(p[1]);

    start(NULL, 0);
    struct timespec ts = { 2, 0 };
    r = nanosleep(&ts, &ts);
    finish("nanosleep", rs, r, errno);

    start(NULL, 0);
    r = pause();
    finish("pause", rs, r, errno);

    sigset_t none;
    sigemptyset(&none);
    start(NULL, 0);
    r = sigsuspend(&none);
    finish("sigsuspend", rs, r, errno);

    sigset_t two;
    sigemptyset(&two);
    sigaddset(&two, SIGUSR2);
    sigprocmask(SIG_BLOCK, &two, NULL);
    struct timespec w = { 5, 0 };
    start(NULL, 0);
    r = sigtimedwait(&two, NULL, &w);
    finish("sigtimedwait for another signal", rs, r, errno);
    sigprocmask(SIG_UNBLOCK, &two, NULL);

    g_futex = 0;
    struct timespec ft = { 5, 0 };
    start(then_futex, 0);
    r = syscall(SYS_futex, &g_futex, FUTEX_WAIT, 0, &ft, NULL, 0);
    finish("futex FUTEX_WAIT with a time limit", rs, r, errno);

    int u = udp_bound(), o = socket(AF_INET, SOCK_DGRAM, 0);
    set_timeo(u, SO_RCVTIMEO, 5000);
    start(then_udp, o);
    r = recv(u, buf, sizeof buf, 0);
    finish("recv of a UDP socket with SO_RCVTIMEO", rs, r, errno);
    drain(u, r);
    start(then_udp, o);
    r = read(u, buf, sizeof buf);
    finish("read of a UDP socket with SO_RCVTIMEO", rs, r, errno);
    drain(u, r);
    close(u); close(o);

    socketpair(AF_UNIX, SOCK_STREAM, 0, sv);
    set_timeo(sv[0], SO_RCVTIMEO, 5000);
    start(then_write, sv[1]);
    r = recv(sv[0], buf, sizeof buf, 0);
    finish("recv of a UNIX stream socket with SO_RCVTIMEO", rs, r, errno);
    close(sv[0]); close(sv[1]);

    socketpair(AF_UNIX, SOCK_STREAM, 0, sv);
    set_timeo(sv[0], SO_SNDTIMEO, 5000);
    fill_nonblocking(sv[0]);
    start(then_read, sv[1]);
    r = send(sv[0], "z", 1, 0);
    finish("send to a full UNIX stream socket with SO_SNDTIMEO", rs, r, errno);
    close(sv[0]); close(sv[1]);

    socketpair(AF_UNIX, SOCK_STREAM, 0, sv);
    set_timeo(sv[0], SO_SNDTIMEO, 5000);
    start(then_write, sv[1]);
    r = recv(sv[0], buf, sizeof buf, 0);
    finish("recv of a UNIX stream socket with only SO_SNDTIMEO", rs, r, errno);
    close(sv[0]); close(sv[1]);

    int l = socket(AF_INET, SOCK_STREAM, 0);
    int one = 1;
    setsockopt(l, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    memset(&g_in, 0, sizeof g_in);
    g_in.sin_family = AF_INET;
    g_in.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    bind(l, (struct sockaddr *)&g_in, sizeof g_in);
    socklen_t al = sizeof g_in;
    getsockname(l, (struct sockaddr *)&g_in, &al);
    listen(l, 5);
    set_timeo(l, SO_RCVTIMEO, 5000);
    g_fd = -1;
    start(then_tcp, 0);
    r = accept(l, NULL, NULL);
    finish("accept of a TCP listener with SO_RCVTIMEO", rs, r >= 0 ? 0 : r, errno);
    if (r >= 0) close((int)r);
    if (g_fd >= 0) close(g_fd);
    close(l);
}

int main(void) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    printf("-- calls that SA_RESTART restarts\n");
    restartable_calls(0);
    restartable_calls(1);
    printf("-- calls that are never restarted\n");
    never_restarted(0);
    never_restarted(1);

    printf("-- what else signal(7) says\n");
    install(1);
    int p[2];
    pipe(p);
    static char big[300000];
    start(NULL, 0);
    long r = write(p[1], big, sizeof big);
    pthread_join(g_thr, NULL);
    printf("a write to a pipe interrupted after some bytes went in returns their count: %d (handler ran %d)\n", r > 0 && r < (long)sizeof big, (int)g_hits);
    close(p[0]); close(p[1]);

    int sv[2];
    socketpair(AF_UNIX, SOCK_STREAM, 0, sv);
    set_timeo(sv[0], SO_RCVTIMEO, 200);
    struct timeval tv;
    socklen_t tl = sizeof tv;
    getsockopt(sv[0], SOL_SOCKET, SO_RCVTIMEO, &tv, &tl);
    printf("SO_RCVTIMEO of a UNIX socket reads back as %ld.%06ld\n", (long)tv.tv_sec, (long)tv.tv_usec);
    char b;
    errno = 0;
    r = recv(sv[0], &b, 1, 0);
    printf("it runs out: %ld errno %s\n", r, errno == EAGAIN ? "EAGAIN" : "other");
    close(sv[0]); close(sv[1]);
    int l = socket(AF_UNIX, SOCK_STREAM, 0);
    unlink(USRV);
    struct sockaddr_un a;
    memset(&a, 0, sizeof a);
    a.sun_family = AF_UNIX;
    strcpy(a.sun_path, USRV);
    bind(l, (struct sockaddr *)&a, sizeof a);
    listen(l, 1);
    set_timeo(l, SO_RCVTIMEO, 200);
    errno = 0;
    r = accept(l, NULL, NULL);
    printf("accept of a UNIX listener with SO_RCVTIMEO runs out: %ld errno %s\n", r, errno == EAGAIN ? "EAGAIN" : "other");
    close(l);
    unlink(USRV);
    printf("done\n");
    return 0;
}
