/*
 * lnx_fuzz: a system-call fuzzer for the Linux personality (docs/reviews/2026-12-15-linux-abi.md), freestanding like the rest of this folder (lnx.h): it makes the
 * x86-64 Linux calls of kernel/linux/syscall.c's table with random and boundary arguments, from several processes and several threads in each, for a fixed time
 * and seed, and reports what a kernel in trouble shows to a program: a worker that a SIGKILL cannot end, a call that writes past the buffer it was given (canaries),
 * a result larger than the request. A panic, a lockup or a kernel warning is seen by the test from the serial log (tests/case_review_linuxabi.py).
 *
 *   lnx_fuzz [seed=N] [time=SECONDS] [workers=N] [threads=N] [only=W gen=G] [trace] [stuck=MS]
 *
 * The supervisor forks the workers and restarts any that dies (a worker may die of anything: a forged frame, a handler address the fuzzer chose, its own memory
 * unmapped). Each worker starts its own session (so that kill(0, ...) reaches only itself), points its standard descriptors at /dev/null (the console stays
 * the shell's), caps its address space and processes, builds a zoo (memory regions at fixed addresses: read-write, read-only, PROT_NONE, a page with nothing
 * after it; files, a directory, a FIFO and a socket in /tmp/lnxfuzz.PID; pipes, UNIX, UDP, TCP and IPv6 sockets, eventfd, epoll, timerfd, signalfd, pidfd,
 * memfd, a pty) and then calls in a loop. Every argument has a kind (a descriptor, a buffer, a length, a path, a structure ...) and each kind has its random
 * and its edge values: null, kernel-half, non-canonical and unaligned pointers, buffers that end where a mapping ends, lengths around 0, 2^31, 2^32 and 2^64,
 * iovecs and control messages with lengths one off, sockaddr lengths around sun_path's 108 bytes. Signals go only to the worker itself and its children,
 * execve only to paths that cannot run, clone, fork and vfork through a stub whose child leaves at once.
 *
 * Everything comes from the seed: "worker W gen G seed S" names a worker's run, and `only=W gen=G trace` replays that one alone with every call printed
 * first (threads make the order of their calls differ between runs; the calls of each thread do not).
 */
#include "lnx.h"

typedef unsigned short u16;
typedef short          s16;

#define L_rt_sigaction_   13
#define L_rt_sigprocmask  14
#define L_dup_            32
#define L_socket          41
#define L_connect         42
#define L_bind            49
#define L_listen          50
#define L_getsockname     51
#define L_socketpair      53
#define L_fcntl_          72
#define L_mkdir_          83
#define L_unlink_         87
#define L_symlink_        88
#define L_setsid_         112
#define L_mknod_          133
#define L_timer_create_   222
#define L_timer_settime_  223
#define L_epoll_ctl       233
#define L_timerfd_create  283
#define L_timerfd_settime 286
#define L_accept4         288
#define L_signalfd4       289
#define L_eventfd2        290
#define L_epoll_create1   291
#define L_pipe2           293
#define L_memfd_create    319
#define L_pidfd_open      434
#define USER_TOP_         0x0000800000000000UL

#define MAXW 8
#define MAXT 6
#define NRMAX 512

#define ZOO_RW     0x500000000000UL     /* 64 KiB, read-write, random bytes */
#define ZOO_RO     0x500000100000UL     /* one read-only page */
#define ZOO_NONE   0x500000200000UL     /* one PROT_NONE page */
#define ZOO_EDGE   0x500000300000UL     /* one read-write page with nothing mapped after it */
#define ZOO_PATHS  0x500000400000UL     /* 32 KiB of path strings */
#define ZOO_SHFUT  0x500000500000UL     /* a MAP_SHARED page for futex words */
#define ZOO_SCR    0x500001000000UL     /* + t * 1 MiB: each thread's 64 KiB for building structures */
#define ZOO_OUT    0x500002000000UL     /* + t * 1 MiB: each thread's 64 KiB for output buffers with canaries */
#define SHARED     0x510000000000UL     /* the supervisor's page shared with every worker */
#define FUZZ_AREA  0x600000000000UL     /* where the fuzzer's own mmap, mremap and munmap aim */

typedef struct { volatile u64 nr, a[6]; } Cur;

typedef struct {
    volatile u64 calls;
    volatile int pid, gen, viol, started;
    Cur cur[MAXT];
    char vmsg[160];
    volatile u32 count[NRMAX], ok[NRMAX];
} Slot;

typedef struct {
    volatile int stop;
    Slot slot[MAXW];
} Shared;

static Shared *const g_sh = (Shared *)SHARED;

/* ---------------------------------------------------------------- configuration and output */

static u64 g_seed = 1;
static int g_secs = 60, g_workers = 3, g_threads = 3, g_only = -1, g_gen0 = 0, g_trace, g_stuck_ms = 4000;

static void puts2(const char *a, const char *b) { lnx_puts(a); lnx_puts(b); }
static void putul(u64 v) {
    char b[24];
    int i = 23;
    b[i] = 0;
    do { b[--i] = (char)('0' + v % 10); v /= 10; } while (v);
    lnx_puts(b + i);
}

static u64 parse_u64(const char *s) {
    u64 v = 0;
    int base = 10;
    if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) { base = 16; s += 2; }
    for (; *s; s++) {
        int d = *s >= '0' && *s <= '9' ? *s - '0' : *s >= 'a' && *s <= 'f' ? *s - 'a' + 10 : *s >= 'A' && *s <= 'F' ? *s - 'A' + 10 : 99;
        if (d >= base) break;
        v = v * (u64)base + (u64)d;
    }
    return v;
}

static int starts(const char *s, const char *p) { while (*p) if (*s++ != *p++) return 0; return 1; }

static u64 now_ms(void) {
    struct { s64 sec, nsec; } ts;
    lnx_sys2(L_clock_gettime, 1, &ts);
    return (u64)ts.sec * 1000 + (u64)ts.nsec / 1000000;
}
static void sleep_ms(long ms) { struct { s64 sec, nsec; } ts = { ms / 1000, (ms % 1000) * 1000000 }; lnx_sys2(L_nanosleep, &ts, 0); }

/* ---------------------------------------------------------------- random numbers (splitmix64) */

typedef struct { u64 s; } Rng;
static u64 rnd(Rng *r) {
    u64 z = (r->s += 0x9E3779B97F4A7C15UL);
    z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9UL;
    z = (z ^ (z >> 27)) * 0x94D049BB133111EBUL;
    return z ^ (z >> 31);
}
static u64 below(Rng *r, u64 n) { return n ? rnd(r) % n : 0; }
static int pct(Rng *r, int p) { return (int)below(r, 100) < p; }
static u64 mix(u64 a, u64 b) { Rng r = { a * 0x9E3779B97F4A7C15UL + b + 0x632BE59BD9B4E019UL }; return rnd(&r); }
#define PICK(r, arr) ((arr)[below((r), sizeof(arr) / sizeof((arr)[0]))])

/* ---------------------------------------------------------------- the worker's zoo */

#define NFD 40
#define NPATH 40
#define NMAP 16

static struct {
    int slot, gen, pid, ppid, uid;
    int fd[NFD], nfd;
    u64 path[NPATH];
    int npath;
    u64 path_noexec[8];                         /* paths execve may get: none of them can run */
    int npath_noexec;
    u64 map[NMAP], maplen[NMAP];
    int nmap;
    volatile int tids[MAXT];
    int child[8];
    int console;
    int nthreads;
    u16 tcp_port, udp_port;                     /* (network order) the zoo's listener and UDP socket: addresses that reach something */
    int pidfd;
} Z;

typedef struct {
    Rng r;
    int t;
    u8 *scr;                                    /* structures are built from scr up */
    u64 scr_used;
    u8 *out;
    u64 last_n, last_alen;
    struct { u8 *p; u64 n; } guard[3];
    int nguard;
} Ctx;

static Ctx g_ctx[MAXT];

static void *scr_alloc(Ctx *c, u64 n) {
    n = (n + 15) & ~15UL;
    if (c->scr_used + n > 65536) c->scr_used = 0;
    void *p = c->scr + c->scr_used;
    c->scr_used += n;
    return p;
}

static long sys(long n, u64 a, u64 b, u64 cc, u64 d, u64 e, u64 f) { return lnx_sys6(n, (long)a, (long)b, (long)cc, (long)d, (long)e, (long)f); }

static void zfd(int fd) { if (fd >= 0 && Z.nfd < NFD) Z.fd[Z.nfd++] = fd; }

static u64 add_path(const char *dir, const char *leaf) {
    static u64 cursor;
    if (!cursor) cursor = ZOO_PATHS;
    char *p = (char *)cursor;
    u64 n = 0;
    if (dir) for (const char *s = dir; *s; s++) p[n++] = *s;
    if (leaf) for (const char *s = leaf; *s; s++) p[n++] = *s;
    p[n++] = 0;
    cursor += (n + 15) & ~15UL;
    if (Z.npath < NPATH) Z.path[Z.npath++] = (u64)p;
    return (u64)p;
}

static void map_fixed(u64 at, u64 len, int prot, int flags) { sys(L_mmap, at, len, (u64)prot, (u64)(flags | 0x10), (u64)-1, 0); }

static void zoo_memory(Rng *r) {
    map_fixed(ZOO_RW, 65536, 3, 0x22);
    for (u64 i = 0; i < 65536; i += 8) *(u64 *)(ZOO_RW + i) = rnd(r);
    map_fixed(ZOO_RO, 4096, 3, 0x22);
    for (u64 i = 0; i < 4096; i += 8) *(u64 *)(ZOO_RO + i) = rnd(r);
    sys(L_mprotect, ZOO_RO, 4096, 1, 0, 0, 0);
    map_fixed(ZOO_NONE, 4096, 0, 0x22);
    map_fixed(ZOO_EDGE, 4096, 3, 0x22);
    sys(L_munmap, ZOO_EDGE + 4096, 4096, 0, 0, 0, 0);
    memset((void *)ZOO_EDGE, 'a', 4096);                    /* a string with no end: it runs into the unmapped page */
    map_fixed(ZOO_PATHS, 32768, 3, 0x22);
    map_fixed(ZOO_SHFUT, 4096, 3, 0x21);                    /* MAP_SHARED|MAP_ANONYMOUS */
    for (int t = 0; t < MAXT; t++) {
        map_fixed(ZOO_SCR + (u64)t * 0x100000, 65536, 3, 0x22);
        map_fixed(ZOO_OUT + (u64)t * 0x100000, 65536, 3, 0x22);
    }
}

static char g_dir[64];

static void num_to(char *dst, u64 v) {
    char b[24];
    int i = 23;
    b[i] = 0;
    do { b[--i] = (char)('0' + v % 10); v /= 10; } while (v);
    int k = 0;
    while (b[i]) dst[k++] = b[i++];
    dst[k] = 0;
}

static void zoo_paths(void) {
    memcpy(g_dir, "/tmp/lnxfuzz.", 13);
    num_to(g_dir + 13, (u64)Z.pid);
    sys(L_mkdir_, (u64)g_dir, 0700, 0, 0, 0, 0);
    char d[80];
    int n = 0;
    for (const char *s = g_dir; *s; s++) d[n++] = *s;
    d[n++] = '/';
    d[n] = 0;
    u64 dir = add_path(g_dir, 0);
    u64 f0 = add_path(d, "f0"), f1 = add_path(d, "f1"), d0 = add_path(d, "d0");
    add_path(d, "d0/sub");
    u64 fifo = add_path(d, "fifo"), sock = add_path(d, "sock"), link = add_path(d, "link");
    u64 none = add_path(d, "nonexistent");
    add_path(d, "f0/notadir");
    add_path(0, "/proc/self/status");
    add_path(0, "/proc/self/maps");
    add_path(0, "/proc/self/smaps");
    add_path(0, "/proc/self/stat");
    add_path(0, "/proc/self/statm");
    add_path(0, "/proc/self/cmdline");
    add_path(0, "/proc/self/environ");
    add_path(0, "/proc/self/fd");
    add_path(0, "/proc/self/fd/3");
    add_path(0, "/proc/self/fdinfo/3");
    add_path(0, "/proc/self/task");
    add_path(0, "/proc/self/exe");
    add_path(0, "/proc/self/cwd");
    add_path(0, "/proc/self/mountinfo");
    add_path(0, "/proc/meminfo");
    add_path(0, "/proc/stat");
    add_path(0, "/proc/cpuinfo");
    add_path(0, "/proc/1/status");
    add_path(0, "/dev/null");
    add_path(0, "/dev/zero");
    add_path(0, "/dev/ptmx");
    add_path(0, "/");
    add_path(0, ".");
    add_path(0, "..");
    add_path(0, "");
    /* one path of 4095 bytes, one of 4096 (PATH_MAX with its NUL is 4096), both made of real directories as far as they go */
    static char lp[4200];
    int k = 0;
    for (const char *s = d; *s; s++) lp[k++] = *s;
    while (k < 4095) { lp[k] = (k % 7) ? 'x' : '/'; k++; }
    lp[4095] = 0;
    add_path(0, lp);
    lp[4095] = 'y';
    lp[4096] = 0;
    add_path(0, lp);
    /* what execve gets: names no other call of the fuzzer can turn into a program (procfs makes no files; the directories stay directories) */
    Z.npath_noexec = 0;
    Z.path_noexec[Z.npath_noexec++] = (u64)"/proc/self/nonexistent";
    Z.path_noexec[Z.npath_noexec++] = (u64)"/proc";
    Z.path_noexec[Z.npath_noexec++] = (u64)"/";
    Z.path_noexec[Z.npath_noexec++] = 0;
    Z.path_noexec[Z.npath_noexec++] = ZOO_EDGE + 4096 - 40;      /* no NUL before the end of the mapping */
    Z.path_noexec[Z.npath_noexec++] = 0xffff800000001000UL;
    Z.path_noexec[Z.npath_noexec++] = add_path(0, "");
    (void)f0; (void)f1; (void)fifo; (void)sock; (void)link; (void)none; (void)dir; (void)d0;
    /* the files themselves */
    int fd = (int)sys(L_open, f0, 0102, 0600, 0, 0, 0);       /* O_RDWR|O_CREAT */
    if (fd >= 0) { sys(L_write, (u64)fd, ZOO_RW, 9000, 0, 0, 0); sys(L_close, (u64)fd, 0, 0, 0, 0, 0); }
    fd = (int)sys(L_open, f1, 0101, 0644, 0, 0, 0);
    if (fd >= 0) { sys(L_write, (u64)fd, ZOO_RW + 100, 300, 0, 0, 0); sys(L_close, (u64)fd, 0, 0, 0, 0, 0); }
    sys(L_mkdir_, d0, 0755, 0, 0, 0, 0);
    sys(L_mknod_, fifo, 0010600, 0, 0, 0, 0);                    /* S_IFIFO|0600 */
    sys(L_symlink_, f0, link, 0, 0, 0, 0);
}

struct sin { u16 fam, port; u32 addr; u8 zero[8]; };

static void zoo_fds(void) {
    Z.nfd = 0;
    int sv[2];
    zfd((int)sys(L_open, Z.path[1], 02, 0, 0, 0, 0));          /* f0 O_RDWR */
    zfd((int)sys(L_open, Z.path[2], 00, 0, 0, 0, 0));          /* f1 O_RDONLY */
    zfd((int)sys(L_open, Z.path[3], 0200000, 0, 0, 0, 0));     /* d0 O_DIRECTORY */
    zfd((int)sys(L_open, Z.path[5], 04002, 0, 0, 0, 0));       /* the FIFO, O_RDWR|O_NONBLOCK */
    zfd((int)sys(L_open, (u64)"/dev/null", 02, 0, 0, 0, 0));
    zfd((int)sys(L_open, (u64)"/proc/self/status", 0, 0, 0, 0, 0));
    zfd((int)sys(L_open, (u64)"/proc/self/maps", 0, 0, 0, 0, 0));
    zfd((int)sys(L_open, (u64)"/dev/ptmx", 0402, 0, 0, 0, 0));  /* O_RDWR|O_NOCTTY */
    if (sys(L_pipe2, (u64)sv, 04000, 0, 0, 0, 0) == 0) { zfd(sv[0]); zfd(sv[1]); }
    if (sys(L_socketpair, 1, 1 | 04000, 0, (u64)sv, 0, 0) == 0) { zfd(sv[0]); zfd(sv[1]); }
    if (sys(L_socketpair, 1, 2 | 04000, 0, (u64)sv, 0, 0) == 0) { zfd(sv[0]); zfd(sv[1]); }
    if (sys(L_socketpair, 1, 5 | 04000, 0, (u64)sv, 0, 0) == 0) { zfd(sv[0]); zfd(sv[1]); }
    struct sin a = { 2, 0, 0x0100007f, { 0 } };                  /* 127.0.0.1, any port */
    int u = (int)sys(L_socket, 2, 2 | 04000, 0, 0, 0, 0);
    if (u >= 0) {
        sys(L_bind, (u64)u, (u64)&a, 16, 0, 0, 0);
        struct sin got;
        u32 gl = sizeof got;
        if (sys(L_getsockname, (u64)u, (u64)&got, (u64)&gl, 0, 0, 0) == 0) Z.udp_port = got.port;
        zfd(u);
    }
    int l = (int)sys(L_socket, 2, 1 | 04000, 0, 0, 0, 0);
    if (l >= 0) {
        sys(L_bind, (u64)l, (u64)&a, 16, 0, 0, 0);
        sys(L_listen, (u64)l, 8, 0, 0, 0, 0);
        struct sin got;
        u32 gl = sizeof got;
        sys(L_getsockname, (u64)l, (u64)&got, (u64)&gl, 0, 0, 0);
        Z.tcp_port = got.port;
        int cl = (int)sys(L_socket, 2, 1 | 04000, 0, 0, 0, 0);
        if (cl >= 0) {
            sys(L_connect, (u64)cl, (u64)&got, 16, 0, 0, 0);
            for (int i = 0; i < 20; i++) {
                long s = sys(L_accept4, (u64)l, 0, 0, 04000, 0, 0);
                if (s >= 0) { zfd((int)s); break; }
                lnx_sys0(24);
            }
            zfd(cl);
        }
        zfd(l);
    }
    zfd((int)sys(L_socket, 10, 2 | 04000, 0, 0, 0, 0));        /* AF_INET6 UDP */
    int us = (int)sys(L_socket, 1, 1 | 04000, 0, 0, 0, 0);
    if (us >= 0) {
        struct { u16 fam; char path[108]; } sa;
        memset(&sa, 0, sizeof sa);
        sa.fam = 1;
        const char *p = (const char *)Z.path[6];
        for (int i = 0; p[i] && i < 107; i++) sa.path[i] = p[i];
        sys(L_unlink_, Z.path[6], 0, 0, 0, 0, 0);
        sys(L_bind, (u64)us, (u64)&sa, sizeof sa, 0, 0, 0);
        sys(L_listen, (u64)us, 4, 0, 0, 0, 0);
        zfd(us);
    }
    int ev = (int)sys(L_eventfd2, 3, 04000, 0, 0, 0, 0);
    zfd(ev);
    int ep = (int)sys(L_epoll_create1, 0, 0, 0, 0, 0, 0);
    if (ep >= 0) {
        struct { u32 e; u64 d; } __attribute__((packed)) epe = { 1 | 4, 7 };
        for (int i = 0; i < Z.nfd; i += 3) sys(L_epoll_ctl, (u64)ep, 1, (u64)Z.fd[i], (u64)&epe, 0, 0);
        zfd(ep);
    }
    int tfd = (int)sys(L_timerfd_create, 1, 04000, 0, 0, 0, 0);
    if (tfd >= 0) {
        struct { s64 a, b, c, d; } its = { 0, 10000000, 0, 10000000 };
        sys(L_timerfd_settime, (u64)tfd, 0, (u64)&its, 0, 0, 0);
        zfd(tfd);
    }
    u64 m = 1UL << 11;                                          /* SIGUSR2 */
    zfd((int)sys(L_signalfd4, (u64)-1, (u64)&m, 8, 04000, 0, 0));
    Z.pidfd = (int)sys(L_pidfd_open, (u64)Z.pid, 0, 0, 0, 0, 0);
    zfd(Z.pidfd);
    zfd((int)sys(L_memfd_create, (u64)"lnxfuzz", 0, 0, 0, 0, 0));
    zfd((int)sys(L_dup_, 0, 0, 0, 0, 0, 0));
}

/* ---------------------------------------------------------------- argument kinds */

enum {
    K_NONE, K_FD, K_DIRFD, K_BUF, K_OUT, K_LEN, K_SLEN, K_FLAGS, K_INT, K_SINT, K_PATH, K_MODE, K_ADDR, K_MLEN, K_PROT, K_MFLAGS, K_PID, K_SIG, K_OFF,
    K_OFFP, K_IOV, K_IOVN, K_MSG, K_MMSG, K_VLEN, K_SADDR, K_SALEN, K_ALENP, K_POLLS, K_NFDS, K_FDSET, K_SELN, K_TS, K_ITS, K_TIMEOUT, K_SIGACT,
    K_SSET, K_SSZ, K_STK, K_SEV, K_RLIM, K_RES, K_CAPH, K_FUTX, K_FUTOP, K_EPEV, K_EPOP, K_IOCTL, K_PRCTL, K_ARCH, K_CLOCK, K_TIMERID, K_DOM,
    K_STYPE, K_LEVEL, K_OPT, K_WHENCE, K_WFLAGS, K_HOW, K_NAME, K_UID, K_IDTYPE, K_SEL6, K_UTS, K_FCNTL, K_PRIOWHICH, K_RLHEAD,
};

static const u64 g_lens[] = { 0, 1, 2, 3, 4, 7, 8, 12, 15, 16, 17, 20, 24, 28, 31, 32, 48, 63, 64, 100, 107, 108, 109, 110, 111, 112, 127, 128, 255, 256,
                              511, 512, 1023, 1024, 4095, 4096, 4097, 8191, 8192, 16384, 65535, 65536, 65537, 1UL << 20, 0x7ffff000, 0x7fffffff,
                              0x80000000, 0xffffffff, 0x100000000UL, 0x7fffffffffffffffUL, 0x8000000000000000UL, 0xfffffffffffff000UL, ~0UL };
static const u64 g_ints[] = { 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 15, 16, 17, 31, 32, 33, 63, 64, 65, 100, 127, 128, 255, 256, 1023, 1024, 1025, 4096,
                              65535, 65536, 0x7fffffff, 0x80000000, 0xffffffff, 0xfffffffe, 0x100000000UL, ~0UL, ~1UL, (u64)-4095, (u64)-4096,
                              0x8000000000000000UL, 0x7fffffffffffffffUL };
static const u64 g_bad_ptrs[] = { 0, 1, 8, 0xfff, 0x1000, 0x7ffffffff000UL, 0x7ffffffffff8UL, 0x7fffffffffffUL, 0x800000000000UL, 0xffff800000000000UL,
                                  0xffffffff80000000UL, 0xffffffff80100000UL, 0xfffffffffffff000UL, ~0UL, 0x8000000000000000UL, 0xdeadbeef,
                                  ZOO_NONE, ZOO_NONE + 4095, ZOO_RO, ZOO_EDGE + 4096, ZOO_EDGE + 4095, ZOO_EDGE + 4088 };

static u64 g_restorer_addr, g_handler_addr;

static int some_fd(Ctx *c) {
    u64 x = below(&c->r, 100);
    if (x < 75 && Z.nfd) return Z.fd[below(&c->r, (u64)Z.nfd)];
    if (x < 85) return (int)below(&c->r, 3);
    if (x < 90) return -1;
    if (x < 97) return (int)below(&c->r, 1100);
    return (int)PICK(&c->r, g_ints);
}

/* A readable buffer: mostly somewhere in the read-write region, sometimes a pointer that is wrong in one of the ways a kernel must survive. */
static u64 some_buf(Ctx *c) {
    u64 x = below(&c->r, 100);
    if (x < 55) return ZOO_RW + below(&c->r, 65536);
    if (x < 65) return ZOO_EDGE + 4096 - below(&c->r, 300);
    if (x < 72) return ZOO_RO + below(&c->r, 4096);
    if (x < 80) return Z.npath ? Z.path[below(&c->r, (u64)Z.npath)] : ZOO_RW;
    if (x < 85) return ZOO_SHFUT + below(&c->r, 4096);
    return PICK(&c->r, g_bad_ptrs) + (pct(&c->r, 20) ? below(&c->r, 16) : 0);
}

/* An output buffer: mostly in this thread's canary region (the caller may put a guard after it), else like some_buf. */
static u64 some_out(Ctx *c) {
    if (pct(&c->r, 70)) return (u64)c->out + 64 * below(&c->r, 64) + (pct(&c->r, 20) ? below(&c->r, 8) : 0);
    return some_buf(c);
}

static u64 some_len(Ctx *c) {
    u64 x = below(&c->r, 100);
    if (x < 45) return PICK(&c->r, g_lens);
    if (x < 85) return below(&c->r, 4200);
    if (x < 95) return below(&c->r, 70000);
    return rnd(&c->r);
}

static u64 some_flags(Ctx *c) {
    u64 x = below(&c->r, 100);
    if (x < 25) return 0;
    if (x < 55) return 1UL << below(&c->r, 32);
    if (x < 80) return (1UL << below(&c->r, 32)) | (1UL << below(&c->r, 32)) | (1UL << below(&c->r, 12));
    if (x < 90) return rnd(&c->r) & 0xffffffff;
    return PICK(&c->r, g_ints);
}

static u64 some_int(Ctx *c) {
    u64 x = below(&c->r, 100);
    if (x < 55) return PICK(&c->r, g_ints);
    if (x < 85) return below(&c->r, 300);
    if (x < 92) return some_buf(c);                             /* calls that take a pointer in an integer slot (prctl, fcntl, ioctl) */
    return rnd(&c->r);
}

static u64 some_path(Ctx *c) {
    if (pct(&c->r, 88) && Z.npath) return Z.path[below(&c->r, (u64)Z.npath)];
    return some_buf(c);
}

/* A process id: this worker, its threads and children, init (root's: EPERM), nobody (999999), 0, -1, out-of-range values. Never another process of the
 * user: the supervisor and the shell share the uid, and prlimit64, pidfd_open with pidfd_send_signal or pidfd_getfd, setpriority aimed at them would take
 * the test apart (seen in the first runs: a worker lowered the supervisor's RLIMIT_AS through a small number in g_ints, and every later worker died at once). */
static u64 some_pid(Ctx *c) {
    u64 v;
    switch (below(&c->r, 12)) {
    case 0: case 1: case 2: return (u64)Z.pid;
    case 3: return (u64)Z.tids[below(&c->r, MAXT)];
    case 4: case 5: return 0;
    case 6: return (u64)Z.child[below(&c->r, 8)];
    case 7: return 999999;
    case 8: return 1;
    case 9: return (u64)-1;
    case 10: return 0x80000000UL + below(&c->r, 4);
    default:
        v = PICK(&c->r, g_ints);
        return (s64)v > 1 && v < 999999 ? (u64)Z.pid : v;
    }
}

static int some_sig(Ctx *c) {
    u64 x = below(&c->r, 100);
    if (x < 70) return (int)below(&c->r, 65);
    if (x < 90) return (int)PICK(&c->r, g_ints);
    return 10 + (int)below(&c->r, 3);
}

static u64 some_off(Ctx *c) {
    u64 x = below(&c->r, 100);
    if (x < 30) return 0;
    if (x < 60) return below(&c->r, 20000);
    if (x < 70) return 4096 * below(&c->r, 64);
    if (x < 80) return (u64)-1 - below(&c->r, 4096);             /* negative offsets */
    if (x < 90) return PICK(&c->r, g_ints);
    return below(&c->r, 16UL << 20);                            /* up to 16 MiB: files stay small (tmpfs is memory) */
}

/* A page-aligned address for the memory calls: mostly the fuzzer's own mappings or its area, never the program's code, stack or the supervisor's page. */
static u64 some_addr(Ctx *c) {
    u64 x = below(&c->r, 100);
    if (x < 45 && Z.nmap) { int i = (int)below(&c->r, (u64)Z.nmap); return Z.map[i] + 4096 * below(&c->r, (Z.maplen[i] >> 12) + 1); }
    if (x < 75) return FUZZ_AREA + 4096 * below(&c->r, 1UL << 20);
    if (x < 80) return ZOO_RW + 4096 * below(&c->r, 16);
    if (x < 83) return ZOO_RO;
    if (x < 86) return ZOO_NONE;
    if (x < 90) return 0;
    static const u64 sp[] = { 0x1000, 0x800000000000UL, 0xffff800000000000UL, 0xfffffffffffff000UL, 0x10000,      /* (not the stack's top pages: they are the program's) */
                              FUZZ_AREA + 1, FUZZ_AREA + 0xfff, 0x7ffffffff001UL };
    return PICK(&c->r, sp);
}

static u64 some_mlen(Ctx *c) {
    u64 x = below(&c->r, 100);
    if (x < 70) return 4096 * (1 + below(&c->r, 32));
    if (x < 80) return 1 + below(&c->r, 9000);
    return PICK(&c->r, g_lens);
}

static u64 some_mflags(Ctx *c) {
    static const u64 base[] = { 0x22, 0x21, 0x02, 0x01, 0x32, 0x31, 0x12, 0x4022, 0x8022, 0x100022, 0x22 | 0x10000, 0x20, 0x03 };
    u64 f = PICK(&c->r, base);
    if (pct(&c->r, 15)) f |= 1UL << below(&c->r, 24);
    if (pct(&c->r, 5)) f = rnd(&c->r) & 0xffffffff;
    return f;
}

/* ---- structures, built in the thread's scratch area */

struct iov { u64 base, len; };

static u64 build_iov(Ctx *c, int out) {
    u64 n;
    u64 x = below(&c->r, 100);
    if (x < 60) n = below(&c->r, 5);
    else if (x < 85) n = below(&c->r, 40);
    else n = PICK(&c->r, g_lens) & 0x7ff;                       /* up to 2047 entries: past IOV_MAX (1024) too */
    if (n > 1100) n = 1100;
    struct iov *v = scr_alloc(c, n * sizeof *v + 16);
    for (u64 i = 0; i < n; i++) {
        v[i].base = out ? some_out(c) : some_buf(c);
        v[i].len = pct(&c->r, 80) ? below(&c->r, 600) : some_len(c);
    }
    c->last_n = n;
    return (u64)v;
}

static u64 build_sockaddr(Ctx *c) {
    u8 *b = scr_alloc(c, 160);
    for (int i = 0; i < 160; i += 8) *(u64 *)(b + i) = rnd(&c->r);
    u64 fam = PICK(&c->r, ((const u64[]){ 1, 1, 1, 2, 2, 10, 16, 17, 0, 0xffff }));
    *(u16 *)b = (u16)fam;
    u64 alen;
    if (fam == 1) {
        u64 x = below(&c->r, 5);
        if (x == 0 && Z.npath) {                                /* a path in the zoo: half of the time the zoo's listening socket */
            const char *p = (const char *)Z.path[pct(&c->r, 50) ? 6 : below(&c->r, (u64)Z.npath)];
            int i = 0;
            for (; p[i] && i < 107; i++) b[2 + i] = (u8)p[i];
            b[2 + i] = 0;
            alen = 2 + (u64)i + 1;
        } else if (x == 1) {                                    /* abstract */
            b[2] = 0;
            alen = 2 + 1 + below(&c->r, 107);
        } else if (x == 2) {                                    /* a full sun_path with no NUL */
            memcpy(b + 2, "/tmp/", 5);
            for (int i = 7; i < 110; i++) b[i] = 'z';
            alen = 110;
        } else {
            alen = PICK(&c->r, ((const u64[]){ 0, 1, 2, 3, 16, 108, 109, 110, 111, 112, 128, 0xffffffff, 0x80000000 }));
        }
    } else if (fam == 2) {
        u64 y = below(&c->r, 6);
        *(u16 *)(b + 2) = y < 2 ? Z.tcp_port : y < 4 ? Z.udp_port : (u16)PICK(&c->r, ((const u64[]){ 0, 7, 80, 0xffff }));     /* mostly the zoo's own */
        *(u32 *)(b + 4) = (u32)(y < 4 || pct(&c->r, 50) ? 0x0100007f : PICK(&c->r, ((const u64[]){ 0, 0xffffffff, 0x0a00020f })));
        alen = PICK(&c->r, ((const u64[]){ 16, 16, 16, 15, 0, 8, 28, 128, 0xffffffff }));
    } else {
        alen = PICK(&c->r, ((const u64[]){ 28, 28, 24, 16, 0, 110, 128 }));
    }
    c->last_alen = alen;
    return pct(&c->r, 92) ? (u64)b : some_buf(c);
}

/* Control messages: SCM_RIGHTS with zoo descriptors, SCM_CREDENTIALS, IP options, and headers whose cmsg_len is one off in either direction. */
static u64 build_control(Ctx *c, u64 *clen) {
    u8 *b = scr_alloc(c, 1200);
    u64 used = 0;
    int n = (int)below(&c->r, 4);
    for (int k = 0; k < n && used + 64 < 1100; k++) {
        u64 *len = (u64 *)(b + used);
        int *lv = (int *)(b + used + 8), *ty = (int *)(b + used + 12);
        u64 x = below(&c->r, 6);
        u64 dlen;
        if (x <= 2) { *lv = 1; *ty = 1; dlen = 4 * (1 + below(&c->r, 6)); for (u64 i = 0; i < dlen; i += 4) *(int *)(b + used + 16 + i) = some_fd(c); }
        else if (x == 3) { *lv = 1; *ty = 2; dlen = 12; *(int *)(b + used + 16) = Z.pid; *(u32 *)(b + used + 20) = (u32)Z.uid; *(u32 *)(b + used + 24) = (u32)Z.uid; }
        else if (x == 4) { *lv = (int)PICK(&c->r, ((const u64[]){ 0, 41, 6, 17 })); *ty = (int)below(&c->r, 80); dlen = below(&c->r, 40); }
        else { *lv = (int)rnd(&c->r); *ty = (int)rnd(&c->r); dlen = below(&c->r, 64); }
        for (u64 i = (x <= 3 ? dlen : 0); i < dlen; i++) b[used + 16 + i] = (u8)rnd(&c->r);
        u64 l = 16 + dlen;
        u64 y = below(&c->r, 10);
        if (y == 0) l = PICK(&c->r, ((const u64[]){ 0, 1, 15, 16, 17, 0xffffffff, ~0UL, 0x8000000000000000UL }));
        else if (y == 1) l += 1 + below(&c->r, 8);
        else if (y == 2 && l > 16) l -= 1 + below(&c->r, 4);
        *len = l;
        used += (16 + dlen + 7) & ~7UL;
    }
    u64 t = used;
    u64 z = below(&c->r, 10);
    if (z == 0 && t >= 4) t -= 4;                               /* the last message is CMSG_LEN long, not CMSG_SPACE (the bug of 2026-12-08) */
    else if (z == 1) t = PICK(&c->r, g_lens);
    else if (z == 2) t += below(&c->r, 24);
    *clen = t;
    return n || pct(&c->r, 50) ? (u64)b : 0;
}

struct msghdr_ { u64 name; u32 namelen, pad; u64 iov, iovlen, control, controllen; int flags, pad2; };

static void fill_msghdr(Ctx *c, struct msghdr_ *m, int out) {
    memset(m, 0, sizeof *m);
    if (pct(&c->r, 40)) { m->name = out ? some_out(c) : build_sockaddr(c); m->namelen = (u32)(out ? PICK(&c->r, g_lens) : c->last_alen); }
    m->iov = pct(&c->r, 90) ? build_iov(c, out) : some_buf(c);
    m->iovlen = pct(&c->r, 85) ? c->last_n : PICK(&c->r, g_lens);
    if (out) { m->control = pct(&c->r, 60) ? some_out(c) : 0; m->controllen = PICK(&c->r, g_lens) & (pct(&c->r, 80) ? 0x3ff : ~0UL); }
    else if (pct(&c->r, 55)) m->control = build_control(c, &m->controllen);
    m->flags = (int)some_flags(c);
}

static u64 build_msg(Ctx *c, int out) {
    struct msghdr_ *m = scr_alloc(c, sizeof *m);
    fill_msghdr(c, m, out);
    return pct(&c->r, 95) ? (u64)m : some_buf(c);
}

static u64 build_mmsg(Ctx *c, int out) {
    u64 n = pct(&c->r, 80) ? below(&c->r, 5) : PICK(&c->r, g_lens) & 0x7ff;
    if (n > 40) n = 40;                                         /* the structures, not the count, are what is checked; the count argument varies on its own */
    struct { struct msghdr_ h; u32 len, pad; } *v = scr_alloc(c, n * 64 + 64);
    for (u64 i = 0; i < n; i++) { fill_msghdr(c, &v[i].h, out); v[i].len = (u32)rnd(&c->r); }
    c->last_n = n;
    return (u64)v;
}

static u64 build_polls(Ctx *c) {
    u64 n = pct(&c->r, 85) ? below(&c->r, 12) : PICK(&c->r, g_lens) & 0x1fff;
    if (n > 4200) n = 4200;
    struct { int fd; short ev, rev; } *p = scr_alloc(c, n * 8 + 8);
    for (u64 i = 0; i < n; i++) { p[i].fd = some_fd(c); p[i].ev = (short)(pct(&c->r, 70) ? (1 | 4 | 0x2000) : rnd(&c->r)); p[i].rev = (short)rnd(&c->r); }
    c->last_n = n;
    return (u64)p;
}

static u64 build_fdset(Ctx *c) {
    if (pct(&c->r, 30)) return 0;
    u64 *s = scr_alloc(c, 136);
    for (int i = 0; i < 17; i++) s[i] = pct(&c->r, 50) ? 0 : rnd(&c->r);
    s[0] = 0;
    for (int k = 0; k < 4 && Z.nfd; k++) { int fd = Z.fd[below(&c->r, (u64)Z.nfd)]; if (fd >= 0 && fd < 1024) s[fd / 64] |= 1UL << (fd % 64); }
    return pct(&c->r, 93) ? (u64)s : some_buf(c);
}

static u64 build_ts(Ctx *c) {
    u64 x = below(&c->r, 100);
    if (x < 15) return 0;
    if (x < 20) return some_buf(c);
    s64 *t = scr_alloc(c, 16);
    if (x < 70) { t[0] = 0; t[1] = (s64)below(&c->r, 3000000); }
    else if (x < 80) { t[0] = 0; t[1] = 0; }
    else if (x < 88) { t[0] = (s64)PICK(&c->r, g_ints); t[1] = (s64)below(&c->r, 1000000000); }
    else { t[0] = (s64)rnd(&c->r); t[1] = (s64)PICK(&c->r, ((const u64[]){ 0, 999999999, 1000000000, ~0UL, 0x7fffffffffffffffUL })); }
    return (u64)t;
}

static u64 build_its(Ctx *c) {
    if (pct(&c->r, 10)) return pct(&c->r, 50) ? 0 : some_buf(c);
    s64 *t = scr_alloc(c, 32);
    for (int i = 0; i < 4; i++) t[i] = pct(&c->r, 60) ? (s64)below(&c->r, (i & 1) ? 50000000 : 2) : (s64)PICK(&c->r, g_ints);
    return (u64)t;
}

static u64 build_sigact(Ctx *c) {
    if (pct(&c->r, 15)) return pct(&c->r, 50) ? 0 : some_buf(c);
    u64 *a = scr_alloc(c, 32);
    static const u64 handlers[] = { 0, 1, 0, 1 };
    u64 x = below(&c->r, 10);
    a[0] = x < 4 ? handlers[x] : x < 8 ? g_handler_addr : x < 9 ? PICK(&c->r, g_bad_ptrs) : ZOO_RW + below(&c->r, 65536);
    a[1] = 0x04000000UL | (pct(&c->r, 60) ? (pct(&c->r, 50) ? 4 : 0) : (rnd(&c->r) & 0xfc000007UL));      /* SA_RESTORER, SA_SIGINFO, the rest at random */
    a[2] = pct(&c->r, 97) ? g_restorer_addr : PICK(&c->r, g_bad_ptrs);
    a[3] = pct(&c->r, 70) ? 0 : rnd(&c->r);
    return (u64)a;
}

static u64 build_sset(Ctx *c) {
    if (pct(&c->r, 10)) return pct(&c->r, 50) ? 0 : some_buf(c);
    u64 *s = scr_alloc(c, 16);
    u64 x = below(&c->r, 4);
    s[0] = x == 0 ? 0 : x == 1 ? ~0UL : x == 2 ? (1UL << below(&c->r, 64)) : rnd(&c->r);
    s[0] &= ~((1UL << (14 - 1)) | (1UL << (9 - 1)));            /* SIGALRM stays deliverable: it is what ends a blocking call */
    s[1] = rnd(&c->r);
    return (u64)s;
}

static u64 some_ssz(Ctx *c) { return pct(&c->r, 85) ? 8 : PICK(&c->r, ((const u64[]){ 0, 4, 7, 9, 16, 128, 0xffffffff, ~0UL })); }

static u64 build_stack(Ctx *c) {
    if (pct(&c->r, 15)) return pct(&c->r, 50) ? 0 : some_buf(c);
    u64 *s = scr_alloc(c, 24);
    u64 x = below(&c->r, 10);
    s[0] = x < 5 ? ZOO_RW + below(&c->r, 65536) : x < 7 ? ZOO_EDGE : PICK(&c->r, g_bad_ptrs);
    s[1] = PICK(&c->r, ((const u64[]){ 0, 0, 1, 2, 4, 0x80000000, 0x80000002, 0xffffffff }));     /* SS_ONSTACK, SS_DISABLE, SS_AUTODISARM */
    s[2] = PICK(&c->r, ((const u64[]){ 0, 1, 2047, 2048, 8192, 65536, 0x100000, ~0UL, 0x7fffffffffffffffUL, 0x800000000000UL }));
    return (u64)s;
}

static u64 build_sev(Ctx *c) {
    if (pct(&c->r, 15)) return pct(&c->r, 50) ? 0 : some_buf(c);
    u8 *e = scr_alloc(c, 64);
    for (int i = 0; i < 64; i += 8) *(u64 *)(e + i) = pct(&c->r, 50) ? 0 : rnd(&c->r);
    *(u64 *)e = rnd(&c->r);
    *(int *)(e + 8) = some_sig(c);
    *(int *)(e + 12) = (int)PICK(&c->r, ((const u64[]){ 0, 1, 2, 4, 3, 5, 0xffffffff }));
    *(int *)(e + 16) = (int)(pct(&c->r, 70) ? (u64)Z.tids[below(&c->r, MAXT)] : some_pid(c));
    return (u64)e;
}

static u64 build_rlim(Ctx *c) {
    if (pct(&c->r, 10)) return pct(&c->r, 50) ? 0 : some_buf(c);
    u64 *l = scr_alloc(c, 16);
    l[0] = pct(&c->r, 30) ? ~0UL : PICK(&c->r, g_lens);
    l[1] = pct(&c->r, 30) ? ~0UL : PICK(&c->r, g_lens);
    return (u64)l;
}

static u64 build_caph(Ctx *c) {
    if (pct(&c->r, 10)) return pct(&c->r, 50) ? 0 : some_buf(c);
    u32 *h = scr_alloc(c, 8);
    h[0] = (u32)PICK(&c->r, ((const u64[]){ 0x19980330, 0x20071026, 0x20080522, 0, 0xffffffff }));
    h[1] = (u32)some_pid(c);
    return (u64)h;
}

static u64 some_futex(Ctx *c) {
    u64 x = below(&c->r, 100);
    if (x < 40) return ZOO_RW + 4 * below(&c->r, 64);
    if (x < 60) return ZOO_SHFUT + 4 * below(&c->r, 64);
    if (x < 70) return ZOO_RW + 1 + below(&c->r, 3);            /* unaligned */
    if (x < 75) return ZOO_RO;
    return PICK(&c->r, g_bad_ptrs);
}

static u64 build_epev(Ctx *c) {
    if (pct(&c->r, 10)) return pct(&c->r, 50) ? 0 : some_buf(c);
    u8 *e = scr_alloc(c, 16);
    *(u32 *)e = (u32)(pct(&c->r, 60) ? (1 | 4 | 0x2000 | (pct(&c->r, 30) ? 0x80000000U : 0) | (pct(&c->r, 20) ? 0x40000000U : 0)) : rnd(&c->r));
    *(u64 *)(e + 4) = rnd(&c->r);
    return (u64)e;
}

static u64 build_sel6(Ctx *c) {
    if (pct(&c->r, 30)) return 0;
    u64 *s = scr_alloc(c, 16);
    s[0] = build_sset(c);
    s[1] = some_ssz(c);
    return pct(&c->r, 92) ? (u64)s : some_buf(c);
}

static u64 build_offp(Ctx *c) {
    if (pct(&c->r, 30)) return 0;
    if (pct(&c->r, 10)) return some_buf(c);
    u64 *o = scr_alloc(c, 8);
    *o = some_off(c);
    return (u64)o;
}

static u64 build_alenp(Ctx *c) {
    if (pct(&c->r, 8)) return pct(&c->r, 50) ? 0 : some_buf(c);
    u32 *l = scr_alloc(c, 8);
    *l = (u32)(pct(&c->r, 70) ? below(&c->r, 200) : PICK(&c->r, g_lens));
    return (u64)l;
}

static u64 build_rlhead(Ctx *c) {
    u64 *h = scr_alloc(c, 24);
    h[0] = pct(&c->r, 50) ? (u64)h : some_buf(c);
    h[1] = (u64)(s64)(int)below(&c->r, 64);
    h[2] = pct(&c->r, 50) ? 0 : some_futex(c);
    return (u64)h;
}

static u64 some_name(Ctx *c) {
    static const char *const n[] = { "user.lnxfuzz", "security.selinux", "trusted.x", "system.posix_acl_access", "", "user." };
    if (pct(&c->r, 85)) return (u64)n[below(&c->r, 6)];
    return some_buf(c);
}

static u64 some_ioctl(Ctx *c) {
    static const u64 req[] = { 0x5401, 0x5402, 0x5403, 0x5404, 0x5405, 0x5406, 0x540B, 0x540F, 0x5410, 0x5413, 0x5414, 0x541B, 0x5421, 0x5450, 0x5451, 0x5452,
                               0x80045430, 0x40045431, 0x80045432, 0x8912, 0x8913, 0x8915, 0x8927, 0x8933, 0x80081272, 0x1260, 0x4600, 0x4601, 0x5422,
                               0x540E, 0x5429, 0x541C, 0x5420, 0x5425 };
    if (pct(&c->r, 85)) return PICK(&c->r, req);
    u64 v = rnd(&c->r) & 0xffffffff;
    return v == 0x5412 ? 0x5413 : v;                            /* TIOCSTI never: it types into a terminal */
}

static u64 some_prctl(Ctx *c) {
    static const u64 op[] = { 1, 2, 3, 4, 8, 15, 16, 22, 23, 24, 29, 30, 36, 37, 38, 39, 47, 59, 0x59616d61 };
    return pct(&c->r, 85) ? PICK(&c->r, op) : below(&c->r, 80);
}

static u64 some_fcntl(Ctx *c) {
    static const u64 cmd[] = { 0, 1, 2, 3, 4, 5, 6, 7, 9, 10, 11, 1024, 1025, 1026, 1030, 1031, 1032, 1033, 1034, 36, 37, 38 };
    u64 v = pct(&c->r, 85) ? PICK(&c->r, cmd) : below(&c->r, 1100);
    return v == 8 || v == 15 ? 9 : v;                           /* F_SETOWN, F_SETOWN_EX never: SIGIO to another process */
}

static u64 gen(Ctx *c, int kind) {
    switch (kind) {
    case K_NONE:    return pct(&c->r, 95) ? 0 : rnd(&c->r);
    case K_FD:      return (u64)(s64)some_fd(c);
    case K_DIRFD:   return pct(&c->r, 50) ? (u64)-100 : (u64)(s64)some_fd(c);
    case K_BUF:     return some_buf(c);
    case K_OUT:     return some_out(c);
    case K_LEN:     return some_len(c);
    case K_SLEN:    return pct(&c->r, 80) ? below(&c->r, 300) : PICK(&c->r, g_lens);
    case K_FLAGS:   return some_flags(c);
    case K_INT:     return some_int(c);
    case K_SINT:    return below(&c->r, 4);
    case K_PATH:    return some_path(c);
    case K_MODE:    return PICK(&c->r, ((const u64[]){ 0, 0600, 0644, 0755, 0777, 07777, 0010600, 0140600, 0020600, 0060600, 0100644, 0xffffffff }));
    case K_ADDR:    return some_addr(c);
    case K_MLEN:    return some_mlen(c);
    case K_PROT:    return pct(&c->r, 85) ? below(&c->r, 8) : some_flags(c);
    case K_MFLAGS:  return some_mflags(c);
    case K_PID:     return some_pid(c);
    case K_SIG:     return (u64)(s64)some_sig(c);
    case K_OFF:     return some_off(c);
    case K_OFFP:    return build_offp(c);
    case K_IOV:     return build_iov(c, (int)below(&c->r, 2));
    case K_IOVN:    return pct(&c->r, 85) ? c->last_n : PICK(&c->r, g_lens);
    case K_MSG:     return build_msg(c, (int)below(&c->r, 2));
    case K_MMSG:    return build_mmsg(c, (int)below(&c->r, 2));
    case K_VLEN:    return pct(&c->r, 80) ? c->last_n : PICK(&c->r, g_lens);
    case K_SADDR:   return build_sockaddr(c);
    case K_SALEN:   return pct(&c->r, 80) ? c->last_alen : PICK(&c->r, g_lens);
    case K_ALENP:   return build_alenp(c);
    case K_POLLS:   return build_polls(c);
    case K_NFDS:    return pct(&c->r, 85) ? c->last_n : PICK(&c->r, g_lens);
    case K_FDSET:   return build_fdset(c);
    case K_SELN:    return pct(&c->r, 70) ? below(&c->r, 1100) : PICK(&c->r, g_ints);
    case K_TS:      return build_ts(c);
    case K_ITS:     return build_its(c);
    case K_TIMEOUT: return pct(&c->r, 60) ? 0 : pct(&c->r, 60) ? below(&c->r, 4) : pct(&c->r, 50) ? (u64)-1 : PICK(&c->r, g_ints);
    case K_SIGACT:  return build_sigact(c);
    case K_SSET:    return build_sset(c);
    case K_SSZ:     return some_ssz(c);
    case K_STK:     return build_stack(c);
    case K_SEV:     return build_sev(c);
    case K_RLIM:    return build_rlim(c);
    case K_RES:     return pct(&c->r, 85) ? below(&c->r, 17) : PICK(&c->r, g_ints);
    case K_CAPH:    return build_caph(c);
    case K_FUTX:    return some_futex(c);
    case K_FUTOP:   return (pct(&c->r, 85) ? below(&c->r, 14) : below(&c->r, 64)) | (pct(&c->r, 50) ? 128 : 0) | (pct(&c->r, 10) ? 256 : 0);
    case K_EPEV:    return build_epev(c);
    case K_EPOP:    return pct(&c->r, 90) ? 1 + below(&c->r, 3) : PICK(&c->r, g_ints);
    case K_IOCTL:   return some_ioctl(c);
    case K_PRCTL:   return some_prctl(c);
    case K_ARCH:    return pct(&c->r, 85) ? PICK(&c->r, ((const u64[]){ 0x1001, 0x1002, 0x1003, 0x1004, 0x3001, 0x3002, 0x1011, 0x1012 })) : some_int(c);
    case K_CLOCK:   return pct(&c->r, 85) ? below(&c->r, 12) : PICK(&c->r, g_ints);
    case K_TIMERID: return pct(&c->r, 80) ? below(&c->r, 40) : PICK(&c->r, g_ints);
    case K_DOM:     return PICK(&c->r, ((const u64[]){ 1, 1, 2, 2, 10, 16, 17, 0, 3, 44, 0xffffffff }));
    case K_STYPE:   return PICK(&c->r, ((const u64[]){ 1, 2, 3, 5, 6, 10 })) | (pct(&c->r, 40) ? 04000 : 0) | (pct(&c->r, 20) ? 02000000 : 0) | (pct(&c->r, 5) ? rnd(&c->r) : 0);
    case K_LEVEL:   return PICK(&c->r, ((const u64[]){ 0, 1, 1, 1, 6, 17, 41, 58, 263, 0xffffffff }));
    case K_OPT:     return pct(&c->r, 90) ? below(&c->r, 70) : rnd(&c->r);
    case K_WHENCE:  return pct(&c->r, 90) ? below(&c->r, 5) : PICK(&c->r, g_ints);
    case K_WFLAGS:  return 1 | (pct(&c->r, 50) ? 0 : (pct(&c->r, 50) ? 0x40000000 : 0) | (pct(&c->r, 30) ? 4 : 0) | (pct(&c->r, 30) ? 8 : 0) | (pct(&c->r, 30) ? 2 : 0) | (pct(&c->r, 10) ? 0x1000000 : 0));
    case K_HOW:     return pct(&c->r, 90) ? below(&c->r, 3) : PICK(&c->r, g_ints);
    case K_NAME:    return some_name(c);
    case K_UID: {
        u64 x = below(&c->r, 6);
        return x < 2 ? (u64)Z.uid : x == 2 ? (u64)-1 : x == 3 ? 0 : x == 4 ? 65534 : PICK(&c->r, g_ints);
    }
    case K_IDTYPE:  return pct(&c->r, 90) ? below(&c->r, 4) : PICK(&c->r, g_ints);
    case K_SEL6:    return build_sel6(c);
    case K_UTS:     return pct(&c->r, 20) ? 0 : build_its(c);
    case K_FCNTL:   return some_fcntl(c);
    case K_PRIOWHICH: return below(&c->r, 2);                   /* PRIO_PROCESS or PRIO_PGRP: never PRIO_USER, which would reach the shell */
    case K_RLHEAD:  return build_rlhead(c);
    }
    return 0;
}

/* ---------------------------------------------------------------- the calls */

typedef struct { u16 nr; u8 k[6]; } Call;

static const Call g_calls[] = {
    { 0, { K_FD, K_OUT, K_LEN } }, { 1, { K_FD, K_BUF, K_LEN } }, { 2, { K_PATH, K_FLAGS, K_MODE } }, { 3, { K_FD } },
    { 4, { K_PATH, K_OUT } }, { 5, { K_FD, K_OUT } }, { 6, { K_PATH, K_OUT } }, { 7, { K_POLLS, K_NFDS, K_TIMEOUT } },
    { 8, { K_FD, K_OFF, K_WHENCE } }, { 9, { K_ADDR, K_MLEN, K_PROT, K_MFLAGS, K_FD, K_OFF } }, { 10, { K_ADDR, K_MLEN, K_PROT } },
    { 11, { K_ADDR, K_MLEN } }, { 12, { K_ADDR } }, { 13, { K_SIG, K_SIGACT, K_OUT, K_SSZ } }, { 14, { K_SINT, K_SSET, K_OUT, K_SSZ } },
    { 16, { K_FD, K_IOCTL, K_INT } }, { 17, { K_FD, K_OUT, K_LEN, K_OFF } }, { 18, { K_FD, K_BUF, K_LEN, K_OFF } },
    { 19, { K_FD, K_IOV, K_IOVN } }, { 20, { K_FD, K_IOV, K_IOVN } }, { 21, { K_PATH, K_INT } }, { 22, { K_OUT } },
    { 23, { K_SELN, K_FDSET, K_FDSET, K_FDSET, K_TS } }, { 24, { K_NONE } }, { 25, { K_ADDR, K_MLEN, K_MLEN, K_FLAGS, K_ADDR } },
    { 26, { K_ADDR, K_MLEN, K_FLAGS } }, { 27, { K_ADDR, K_MLEN, K_OUT } }, { 28, { K_ADDR, K_MLEN, K_INT } }, { 32, { K_FD } },
    { 33, { K_FD, K_FD } }, { 34, { K_NONE } }, { 35, { K_TS, K_OUT } }, { 36, { K_INT, K_OUT } }, { 37, { K_SINT } },
    { 38, { K_SINT, K_ITS, K_OUT } }, { 39, { K_NONE } }, { 40, { K_FD, K_FD, K_OFFP, K_LEN } }, { 41, { K_DOM, K_STYPE, K_INT } },
    { 42, { K_FD, K_SADDR, K_SALEN } }, { 43, { K_FD, K_OUT, K_ALENP } }, { 44, { K_FD, K_BUF, K_LEN, K_FLAGS, K_SADDR, K_SALEN } },
    { 45, { K_FD, K_OUT, K_LEN, K_FLAGS, K_OUT, K_ALENP } }, { 46, { K_FD, K_MSG, K_FLAGS } }, { 47, { K_FD, K_MSG, K_FLAGS } },
    { 48, { K_FD, K_HOW } }, { 49, { K_FD, K_SADDR, K_SALEN } }, { 50, { K_FD, K_INT } }, { 51, { K_FD, K_OUT, K_ALENP } },
    { 52, { K_FD, K_OUT, K_ALENP } }, { 53, { K_DOM, K_STYPE, K_INT, K_OUT } }, { 54, { K_FD, K_LEVEL, K_OPT, K_BUF, K_SLEN } },
    { 55, { K_FD, K_LEVEL, K_OPT, K_OUT, K_ALENP } }, { 61, { K_PID, K_OUT, K_WFLAGS, K_OUT } }, { 63, { K_OUT } },
    { 72, { K_FD, K_FCNTL, K_INT } }, { 73, { K_FD, K_INT } }, { 74, { K_FD } }, { 75, { K_FD } }, { 76, { K_PATH, K_OFF } },
    { 77, { K_FD, K_OFF } }, { 79, { K_OUT, K_LEN } }, { 80, { K_PATH } }, { 81, { K_FD } }, { 82, { K_PATH, K_PATH } },
    { 83, { K_PATH, K_MODE } }, { 84, { K_PATH } }, { 85, { K_PATH, K_MODE } }, { 86, { K_PATH, K_PATH } }, { 87, { K_PATH } },
    { 88, { K_PATH, K_PATH } }, { 89, { K_PATH, K_OUT, K_LEN } }, { 90, { K_PATH, K_MODE } }, { 91, { K_FD, K_MODE } },
    { 92, { K_PATH, K_UID, K_UID } }, { 93, { K_FD, K_UID, K_UID } }, { 94, { K_PATH, K_UID, K_UID } }, { 95, { K_MODE } },
    { 96, { K_OUT, K_OUT } }, { 97, { K_RES, K_OUT } }, { 98, { K_INT, K_OUT } }, { 99, { K_OUT } }, { 100, { K_OUT } },
    { 102, { K_NONE } }, { 104, { K_NONE } }, { 105, { K_UID } }, { 106, { K_UID } }, { 107, { K_NONE } }, { 108, { K_NONE } },
    { 109, { K_PID, K_PID } }, { 110, { K_NONE } }, { 111, { K_NONE } }, { 112, { K_NONE } }, { 113, { K_UID, K_UID } },
    { 114, { K_UID, K_UID } }, { 115, { K_INT, K_OUT } }, { 116, { K_INT, K_BUF } }, { 117, { K_UID, K_UID, K_UID } },
    { 118, { K_OUT, K_OUT, K_OUT } }, { 119, { K_UID, K_UID, K_UID } }, { 120, { K_OUT, K_OUT, K_OUT } }, { 121, { K_PID } },
    { 122, { K_UID } }, { 123, { K_UID } }, { 124, { K_PID } }, { 125, { K_CAPH, K_OUT } }, { 126, { K_CAPH, K_BUF } },
    { 127, { K_OUT, K_SSZ } }, { 128, { K_SSET, K_OUT, K_TS, K_SSZ } }, { 130, { K_SSET, K_SSZ } }, { 131, { K_STK, K_OUT } },
    { 133, { K_PATH, K_MODE, K_INT } }, { 137, { K_PATH, K_OUT } }, { 138, { K_FD, K_OUT } }, { 140, { K_PRIOWHICH, K_PID } },
    { 141, { K_PRIOWHICH, K_PID, K_INT } }, { 142, { K_PID, K_BUF } }, { 143, { K_PID, K_OUT } }, { 144, { K_PID, K_INT, K_BUF } },
    { 145, { K_PID } }, { 146, { K_INT } }, { 147, { K_INT } }, { 148, { K_PID, K_OUT } }, { 157, { K_PRCTL, K_INT, K_INT, K_INT, K_INT } },
    { 158, { K_ARCH, K_INT } }, { 160, { K_RES, K_RLIM } }, { 162, { K_NONE } }, { 186, { K_NONE } },
    { 188, { K_PATH, K_NAME, K_BUF, K_SLEN, K_FLAGS } }, { 189, { K_PATH, K_NAME, K_BUF, K_SLEN, K_FLAGS } }, { 190, { K_FD, K_NAME, K_BUF, K_SLEN, K_FLAGS } },
    { 191, { K_PATH, K_NAME, K_OUT, K_LEN } }, { 192, { K_PATH, K_NAME, K_OUT, K_LEN } }, { 193, { K_FD, K_NAME, K_OUT, K_LEN } },
    { 194, { K_PATH, K_OUT, K_LEN } }, { 195, { K_PATH, K_OUT, K_LEN } }, { 196, { K_FD, K_OUT, K_LEN } }, { 197, { K_PATH, K_NAME } },
    { 198, { K_PATH, K_NAME } }, { 199, { K_FD, K_NAME } }, { 201, { K_OUT } }, { 202, { K_FUTX, K_FUTOP, K_INT, K_TS, K_FUTX, K_INT } },
    { 203, { K_PID, K_SLEN, K_BUF } }, { 204, { K_PID, K_LEN, K_OUT } }, { 213, { K_INT } }, { 217, { K_FD, K_OUT, K_LEN } },
    { 218, { K_FUTX } }, { 221, { K_FD, K_OFF, K_OFF, K_INT } }, { 222, { K_CLOCK, K_SEV, K_OUT } }, { 223, { K_TIMERID, K_FLAGS, K_ITS, K_OUT } },
    { 224, { K_TIMERID, K_OUT } }, { 225, { K_TIMERID } }, { 226, { K_TIMERID } }, { 228, { K_CLOCK, K_OUT } }, { 229, { K_CLOCK, K_OUT } },
    { 230, { K_CLOCK, K_FLAGS, K_TS, K_OUT } }, { 232, { K_FD, K_OUT, K_INT, K_TIMEOUT } }, { 233, { K_FD, K_EPOP, K_FD, K_EPEV } },
    { 247, { K_IDTYPE, K_PID, K_OUT, K_WFLAGS, K_OUT } }, { 257, { K_DIRFD, K_PATH, K_FLAGS, K_MODE } }, { 258, { K_DIRFD, K_PATH, K_MODE } },
    { 259, { K_DIRFD, K_PATH, K_MODE, K_INT } }, { 260, { K_DIRFD, K_PATH, K_UID, K_UID, K_FLAGS } }, { 262, { K_DIRFD, K_PATH, K_OUT, K_FLAGS } },
    { 263, { K_DIRFD, K_PATH, K_FLAGS } }, { 264, { K_DIRFD, K_PATH, K_DIRFD, K_PATH } }, { 265, { K_DIRFD, K_PATH, K_DIRFD, K_PATH, K_FLAGS } },
    { 266, { K_PATH, K_DIRFD, K_PATH } }, { 267, { K_DIRFD, K_PATH, K_OUT, K_LEN } }, { 268, { K_DIRFD, K_PATH, K_MODE } },
    { 269, { K_DIRFD, K_PATH, K_INT } }, { 270, { K_SELN, K_FDSET, K_FDSET, K_FDSET, K_TS, K_SEL6 } }, { 271, { K_POLLS, K_NFDS, K_TS, K_SSET, K_SSZ } },
    { 273, { K_RLHEAD, K_LEN } }, { 274, { K_PID, K_OUT, K_OUT } }, { 275, { K_FD, K_OFFP, K_FD, K_OFFP, K_LEN, K_FLAGS } },
    { 277, { K_FD, K_OFF, K_OFF, K_FLAGS } }, { 280, { K_DIRFD, K_PATH, K_UTS, K_FLAGS } }, { 281, { K_FD, K_OUT, K_INT, K_TIMEOUT, K_SSET, K_SSZ } },
    { 282, { K_FD, K_SSET, K_SSZ } }, { 283, { K_CLOCK, K_FLAGS } }, { 284, { K_INT } }, { 285, { K_FD, K_INT, K_OFF, K_OFF } },
    { 286, { K_FD, K_FLAGS, K_ITS, K_OUT } }, { 287, { K_FD, K_OUT } }, { 288, { K_FD, K_OUT, K_ALENP, K_FLAGS } },
    { 289, { K_FD, K_SSET, K_SSZ, K_FLAGS } }, { 290, { K_INT, K_FLAGS } }, { 291, { K_FLAGS } }, { 292, { K_FD, K_FD, K_FLAGS } },
    { 293, { K_OUT, K_FLAGS } }, { 295, { K_FD, K_IOV, K_IOVN, K_OFF, K_OFF } }, { 296, { K_FD, K_IOV, K_IOVN, K_OFF, K_OFF } },
    { 299, { K_FD, K_MMSG, K_VLEN, K_FLAGS, K_TS } }, { 302, { K_PID, K_RES, K_RLIM, K_OUT } }, { 307, { K_FD, K_MMSG, K_VLEN, K_FLAGS } },
    { 309, { K_OUT, K_OUT, K_OUT } }, { 316, { K_DIRFD, K_PATH, K_DIRFD, K_PATH, K_FLAGS } }, { 318, { K_OUT, K_LEN, K_FLAGS } },
    { 319, { K_NAME, K_FLAGS } }, { 326, { K_FD, K_OFFP, K_FD, K_OFFP, K_LEN, K_FLAGS } }, { 327, { K_FD, K_IOV, K_IOVN, K_OFF, K_OFF, K_FLAGS } },
    { 328, { K_FD, K_IOV, K_IOVN, K_OFF, K_OFF, K_FLAGS } }, { 332, { K_DIRFD, K_PATH, K_FLAGS, K_INT, K_OUT } }, { 434, { K_PID, K_FLAGS } },
    { 436, { K_FD, K_FD, K_FLAGS } }, { 438, { K_FD, K_FD, K_FLAGS } }, { 439, { K_DIRFD, K_PATH, K_INT, K_FLAGS } },
    { 441, { K_FD, K_OUT, K_INT, K_TS, K_SSET, K_SSZ } }, { 452, { K_DIRFD, K_PATH, K_MODE, K_FLAGS } },
};
#define NCALLS ((int)(sizeof g_calls / sizeof g_calls[0]))

/* Calls a random number must not reach: they end the worker, run another program, signal other processes or reach memory the fuzzer has to keep. */
static int forbidden(u64 nr) {
    switch (nr) {
    case 9: case 10: case 11: case 12: case 25: case 26: case 28: case 15: case 56: case 57: case 58: case 59: case 60: case 62: case 129: case 141:
    case 157: case 160: case 169: case 200: case 218: case 231: case 234: case 297: case 302: case 322: case 424: case 435: case 72: case 16:
    case 434: case 438: case 310: case 311: case 109: case 140: case 142: case 144: case 203: case 101:
        return 1;
    }
    return 0;
}

/* syscall through a stub whose child, if one is made (clone, fork, vfork), leaves at once without touching memory: whatever stack and flags the call had */
static long sys_child_exits(long n, u64 a, u64 b, u64 cc, u64 d, u64 e, u64 f) {
    register long r10 __asm__("r10") = (long)d;
    register long r8 __asm__("r8") = (long)e;
    register long r9 __asm__("r9") = (long)f;
    long ret;
    __asm__ volatile("syscall\n\t"
                     "test %%rax, %%rax\n\t"
                     "jnz 1f\n\t"
                     "mov $60, %%eax\n\t"
                     "xor %%edi, %%edi\n\t"
                     "syscall\n\t"
                     "ud2\n"
                     "1:\n\t"
                     : "=a"(ret) : "a"(n), "D"(a), "S"(b), "d"(cc), "r"(r10), "r"(r8), "r"(r9) : "rcx", "r11", "memory");
    return ret;
}

static void guard(Ctx *c, u64 p, u64 n) {
    u64 lo = (u64)c->out, hi = lo + 65536;
    if (p < lo || p >= hi || n > 16384 || p + n + 32 > hi || c->nguard >= 3) return;
    memset((void *)(p + n), 0xCC, 32);
    c->guard[c->nguard].p = (u8 *)p;
    c->guard[c->nguard].n = n;
    c->nguard++;
}

/* Most of the time an output buffer whose length the call is given is moved to a place of its own in this thread's region (the first or the second half,
 * so that two outputs of one call never overlap) with 32 bytes of 0xCC after it: a kernel that writes past the length it was given is caught. */
static void place_guarded(Ctx *c, u64 *p, u64 n, int second) {
    if (n > 16000 || !pct(&c->r, 75)) return;
    *p = (u64)c->out + (second ? 32768 : 0) + below(&c->r, 256);
    guard(c, *p, n);
}

static int in_scr(u64 p) { return p >= ZOO_SCR && p + 4 <= ZOO_SCR + MAXT * 0x100000UL; }

static void violation(Ctx *c, const char *what, u64 nr) {
    Slot *s = &g_sh->slot[Z.slot];
    if (s->viol) return;
    s->viol = 1;
    char *m = s->vmsg;
    int k = 0;
    for (const char *p = what; *p && k < 100; p++) m[k++] = *p;
    for (const char *p = " in call "; *p; p++) m[k++] = *p;
    char num[24];
    num_to(num, nr);
    for (const char *p = num; *p; p++) m[k++] = *p;
    m[k] = 0;
    (void)c;
}

static void trace_call(Ctx *c, u64 nr, const u64 *a) {
    if (!g_trace) return;
    char line[256];
    int k = 0;
    line[k++] = 'w'; line[k++] = (char)('0' + Z.slot); line[k++] = 't'; line[k++] = (char)('0' + c->t); line[k++] = ' ';
    char num[24];
    num_to(num, nr);
    for (const char *p = num; *p; p++) line[k++] = *p;
    line[k++] = '(';
    for (int i = 0; i < 6; i++) {
        u64 v = a[i];
        line[k++] = '0'; line[k++] = 'x';
        int started = 0;
        for (int sh = 60; sh >= 0; sh -= 4) {
            int d = (int)((v >> sh) & 15);
            if (d || started || sh == 0) { line[k++] = "0123456789abcdef"[d]; started = 1; }
        }
        if (i < 5) { line[k++] = ','; line[k++] = ' '; }
    }
    line[k++] = ')';
    line[k++] = '\n';
    lnx_sys3(L_write, Z.console, line, k);
}

static long do_call(Ctx *c, u64 nr, u64 *a, int child_stub) {
    Slot *s = &g_sh->slot[Z.slot];
    Cur *cur = &s->cur[c->t];
    for (int i = 0; i < 6; i++) cur->a[i] = a[i];
    cur->nr = nr;
    trace_call(c, nr, a);
    long r = child_stub ? sys_child_exits((long)nr, a[0], a[1], a[2], a[3], a[4], a[5]) : sys((long)nr, a[0], a[1], a[2], a[3], a[4], a[5]);
    cur->nr = ~0UL;
    if (nr < NRMAX) { s->count[nr]++; if (r >= 0) s->ok[nr]++; }
    s->calls++;
    return r;
}

/* The signal senders reach only this worker, its threads and its children (and init and nobody, which answer EPERM and ESRCH). */
static void call_signals(Ctx *c) {
    int sig = some_sig(c);
    /* the signals whose default ends or stops the worker (and the fault signals, which have no handler here) mostly become SIGUSR1: a worker that dies
     * is a worker that starts its zoo again instead of calling */
    if ((sig == 9 || sig == 19 || sig == 20 || sig == 21 || sig == 22 || (sig >= 4 && sig <= 8) || sig == 11) && pct(&c->r, 98)) sig = 10;
    u64 pid = PICK(&c->r, ((const u64[]){ 0, 1, 2, 3, 4 }));
    pid = pid == 0 ? (u64)Z.pid : pid == 1 ? (u64)Z.child[below(&c->r, 8)] : pid == 2 ? 1 : pid == 3 ? 999999 : 0;
    u64 tid = pct(&c->r, 80) ? (u64)Z.tids[below(&c->r, MAXT)] : 999999;
    u8 *si = scr_alloc(c, 128);
    for (int i = 0; i < 128; i += 8) *(u64 *)(si + i) = rnd(&c->r);
    *(int *)si = sig;
    *(int *)(si + 8) = (int)PICK(&c->r, ((const u64[]){ (u64)-1, (u64)-2, (u64)-6, 0, 0x80, (u64)-60, 1, (u64)-4 }));
    u64 a[6] = { 0 };
    u64 nr;
    switch (below(&c->r, 6)) {
    case 0: nr = 62; a[0] = pid; a[1] = (u64)sig; break;
    case 1: nr = 200; a[0] = tid; a[1] = (u64)sig; break;
    case 2: nr = 234; a[0] = (u64)Z.pid; a[1] = tid; a[2] = (u64)sig; break;
    case 3: nr = 129; a[0] = pct(&c->r, 80) ? (u64)Z.pid : pid; a[1] = (u64)sig; a[2] = pct(&c->r, 90) ? (u64)si : some_buf(c); break;
    case 4: nr = 297; a[0] = (u64)Z.pid; a[1] = tid; a[2] = (u64)sig; a[3] = (u64)si; break;
    default:
        nr = 424;
        a[0] = pct(&c->r, 85) ? (u64)(s64)Z.pidfd : (u64)(s64)(int)PICK(&c->r, g_ints);      /* its own pidfd (or none): never one the fuzz opened on another process */
        a[1] = (u64)sig;
        a[2] = pct(&c->r, 50) ? 0 : (u64)si;
        a[3] = pct(&c->r, 90) ? 0 : some_flags(c);
        break;
    }
    if (nr == 62 && (s64)a[0] <= 0) a[0] = (u64)Z.pid;          /* never 0 or -1 or a group */
    do_call(c, nr, a, 0);
}

static void call_clone(Ctx *c) {
    static const u64 fl[] = { 17, 17 | 0x100 | 0x4000, 17 | 0x100000, 17 | 0x1000000, 17 | 0x200000, 17 | 0x1000000 | 0x200000,
                              0x100 | 0x200 | 0x400 | 0x800 | 0x10000 | 0x40000, 0x100 | 0x200 | 0x400 | 0x800 | 0x10000 | 0x40000 | 0x80000 | 0x100000 | 0x200000,
                              0x10000, 0x100 | 0x10000, 0 };
    u64 a[6];
    a[0] = PICK(&c->r, fl);
    if (pct(&c->r, 10)) a[0] |= 1UL << below(&c->r, 40);
    if (pct(&c->r, 3)) a[0] = rnd(&c->r);
    a[1] = pct(&c->r, 50) ? 0 : pct(&c->r, 60) ? ZOO_RW + 4096 + below(&c->r, 32768) : PICK(&c->r, g_bad_ptrs);
    a[2] = some_futex(c);
    a[3] = some_futex(c);
    a[4] = pct(&c->r, 60) ? ZOO_RW : PICK(&c->r, g_bad_ptrs);
    a[5] = 0;
    u64 nr = 56;
    u64 x = below(&c->r, 10);
    if (x == 0) nr = 57;
    else if (x == 1) nr = 58;
    long r = do_call(c, nr, a, 1);
    if (r > 0) Z.child[below(&c->r, 8)] = (int)r;
}

static void call_execve(Ctx *c) {
    u64 a[6] = { 0 };
    a[0] = Z.path_noexec[below(&c->r, (u64)Z.npath_noexec)];
    for (int k = 1; k <= 2; k++) {
        u64 x = below(&c->r, 6);
        if (x == 0) a[k] = 0;
        else if (x == 1) a[k] = PICK(&c->r, g_bad_ptrs);
        else {
            u64 n = PICK(&c->r, ((const u64[]){ 0, 1, 2, 3, 30, 300, 3000 }));
            u64 *v = scr_alloc(c, (n + 1) * 8);
            for (u64 i = 0; i < n; i++) v[i] = pct(&c->r, 90) ? some_path(c) : PICK(&c->r, g_bad_ptrs);
            v[n] = pct(&c->r, 90) ? 0 : ZOO_RW;
            a[k] = (u64)v;
        }
    }
    do_call(c, 59, a, 1);
}

static void call_random(Ctx *c) {
    u64 nr = below(&c->r, 470);
    if (forbidden(nr)) return;
    u64 a[6];
    for (int i = 0; i < 6; i++) {
        u64 x = below(&c->r, 5);
        a[i] = x == 0 ? some_int(c) : x == 1 ? some_buf(c) : x == 2 ? some_out(c) : x == 3 ? some_len(c) : (u64)(s64)some_fd(c);
    }
    do_call(c, nr, a, 0);
}

static void remember_map(u64 addr, u64 len) {
    if ((s64)addr < 0 || addr < FUZZ_AREA) return;
    int i = Z.nmap < NMAP ? Z.nmap++ : (int)(addr / 4096 % NMAP);
    Z.map[i] = addr;
    Z.maplen[i] = (len + 4095) & ~4095UL;
}

static void one_call(Ctx *c) {
    u64 x = below(&c->r, 1000);
    if (x < 25) { call_signals(c); return; }
    if (x < 33) { call_clone(c); return; }
    if (x < 36) { call_execve(c); return; }
    if (x < 60) { call_random(c); return; }
    const Call *k = &g_calls[below(&c->r, NCALLS)];
    u64 a[6];
    c->nguard = 0;
    c->last_n = 0;
    c->last_alen = 16;
    for (int i = 0; i < 6; i++) a[i] = gen(c, k->k[i]);
    u64 nr = k->nr;
    /* fixed-up pairs: an output buffer and its length get a canary after them */
    switch (nr) {
    case 0: case 17: case 217: place_guarded(c, &a[1], a[2], 0); break;
    case 318: place_guarded(c, &a[0], a[1], 0); break;                    /* getrandom(buf, len, flags) */
    case 45: {
        /* Two outputs. The address length is read by the kernel when the call ends (as on Linux), so the guard's length is a private copy here, not a
         * word another thread's call may rewrite while recvfrom waits. */
        u64 data0 = a[1], addr0 = a[4], lo = (u64)c->out, hi = lo + 65536;
        place_guarded(c, &a[1], a[2], 0);
        if (in_scr(a[5])) {
            u32 *lp = (u32 *)(hi - 64);
            *lp = *(u32 *)a[5];
            a[5] = (u64)lp;
            place_guarded(c, &a[4], *lp, 1);
        }
        /* An output that got no guard keeps a pointer that may lie in the guarded region (some_out: the first 4 KiB), and its length may be anything
         * (a data buffer of 40,000 bytes reaches from the first half over the second half's guard): while this call has a guard, such an output goes to
         * the read-write zoo instead. Before, the kernel's correct writes there were reported as overruns (seed 3, 2026-12-15). */
        if (c->nguard && a[1] == data0 && a[1] >= lo && a[1] < hi) a[1] = ZOO_RW + (a[1] & 0x7fff);
        if (c->nguard && a[4] == addr0 && a[4] >= lo && a[4] < hi) a[4] = ZOO_RW + 0x8000 + (a[4] & 0x7fff);
        break;
    }
    case 79: place_guarded(c, &a[0], a[1], 0); break;
    case 89: case 194: case 195: case 196: place_guarded(c, &a[1], a[2], 0); break;
    case 267: case 191: case 192: case 193: place_guarded(c, &a[2], a[3], 0); break;
    case 204: place_guarded(c, &a[2], a[1], 0); break;
    case 43: case 51: case 52: case 288: if (in_scr(a[2])) place_guarded(c, &a[1], *(u32 *)a[2], 0); break;
    case 55: if (in_scr(a[4])) place_guarded(c, &a[3], *(u32 *)a[4], 0); break;
    case 72: if (a[1] == 5 || a[1] == 6 || a[1] == 7 || a[1] == 36 || a[1] == 37 || a[1] == 38) {     /* the record locks take a struct flock */
            s16 *fl = scr_alloc(c, 32);
            fl[0] = (s16)below(&c->r, 4); fl[1] = (s16)below(&c->r, 3);
            *(s64 *)(fl + 4) = (s64)some_off(c); *(s64 *)(fl + 8) = (s64)some_off(c); *(int *)(fl + 12) = (int)rnd(&c->r);
            a[2] = pct(&c->r, 90) ? (u64)fl : some_buf(c);
        }
        break;
    case 157:
        if (a[0] == 15) a[1] = some_buf(c);
        else if (a[0] == 16) { a[1] = some_out(c); place_guarded(c, &a[1], 16, 0); }        /* PR_GET_NAME writes 16 bytes */
        break;
    case 141: if ((s64)a[1] == -1) a[1] = (u64)Z.pid; break;
    case 13: if (a[0] == 14 && pct(&c->r, 90)) a[1] = 0; break;       /* SIGALRM is what ends blocking calls: its handler mostly stays (the query still runs) */
    case 109: if (a[0] == 1) a[0] = (u64)Z.pid; break;
    }
    if (nr == 9 && (a[3] & 0x10) && (a[0] < FUZZ_AREA || a[0] >= FUZZ_AREA + (1UL << 40)) && pct(&c->r, 90)) a[0] = FUZZ_AREA + 4096 * below(&c->r, 1UL << 20);
    if ((nr == 11 || nr == 25) && a[0] < FUZZ_AREA && pct(&c->r, 95)) a[0] = FUZZ_AREA + 4096 * below(&c->r, 1UL << 20);
    if (nr == 25 && (a[3] & 2) && a[4] < FUZZ_AREA) a[4] = FUZZ_AREA + 4096 * below(&c->r, 1UL << 20);
    long r = do_call(c, nr, a, 0);
    for (int i = 0; i < c->nguard; i++) {
        const u8 *g = c->guard[i].p + c->guard[i].n;
        for (int j = 0; j < 32; j++) if (g[j] != 0xCC) { violation(c, "a call wrote past the end of its buffer", nr); break; }
    }
    if (r > 0 && (nr == 0 || nr == 17 || nr == 217 || nr == 318 || nr == 89 || nr == 267) && (u64)r > (nr == 267 ? a[3] : nr == 318 ? a[1] : a[2]))
        violation(c, "a call returned more bytes than it was asked for", nr);
    if (nr == 9 && r > 0) remember_map((u64)r, a[1]);
    if (nr == 25 && r > 0) remember_map((u64)r, a[2]);
}

/* ---------------------------------------------------------------- signal handling of a worker */

static void on_signal(int sig) { (void)sig; }
__asm__(".text\n.globl lnx_fuzz_restorer\nlnx_fuzz_restorer:\n\tmov $15, %eax\n\tsyscall\n\tud2\n");
void lnx_fuzz_restorer(void);

static void set_handler(int sig, u64 handler) {
    u64 act[4] = { handler, 0x04000000UL, (u64)lnx_fuzz_restorer, 0 };      /* SA_RESTORER, no SA_RESTART: a blocking call ends with EINTR */
    lnx_sys4(L_rt_sigaction_, sig, act, 0, 8);
}

static void worker_signals(void) {
    for (int s = 1; s <= 64; s++) {
        if (s == 9 || s == 19 || s == 11 || s == 7 || s == 4 || s == 8 || s == 6 || s == 5) continue;      /* SIGKILL, SIGSTOP; the faults end the worker */
        if (s == 13 || s == 25 || s == 21 || s == 22 || s == 29 || s == 20) set_handler(s, 1);              /* SIGPIPE, SIGXFSZ, SIGTTIN, SIGTTOU, SIGIO, SIGTSTP: ignored */
        else set_handler(s, (u64)on_signal);
    }
}

/* A POSIX timer per thread (SIGEV_THREAD_ID): every 20 ms a SIGALRM ends whatever that thread is blocked in. */
static int g_alarm_id[MAXT];

static void thread_alarm(int t) {
    struct { u64 value; int signo, notify, tid, pad[11]; } sev;
    memset(&sev, 0, sizeof sev);
    sev.signo = 14;
    sev.notify = 4;
    sev.tid = (int)lnx_sys0(L_gettid);
    int id = -1;
    if (g_alarm_id[t] > 0) lnx_sys1(226, g_alarm_id[t] - 1);    /* timer_delete of the last one (whatever the fuzzer did to it) */
    if (lnx_sys3(L_timer_create_, 1, &sev, &id) == 0) {
        struct { s64 a, b, c, d; } its = { 0, 20000000, 0, 20000000 };
        lnx_sys4(L_timer_settime_, id, 0, &its, 0);
        g_alarm_id[t] = id + 1;
    }
}

/* ---------------------------------------------------------------- the worker */

/* Every thread makes its alarm again now and then: the fuzzer's own timer_delete, timer_settime and rt_sigaction calls take it away. */
static void rearm(int t) {
    set_handler(14, (u64)on_signal);
    u64 m = 1UL << 13;
    lnx_sys4(L_rt_sigprocmask, 1, &m, 0, 8);                   /* SIG_UNBLOCK SIGALRM */
    thread_alarm(t);
}

static void thread_main(void *arg) {
    Ctx *c = arg;
    Z.tids[c->t] = (int)lnx_sys0(L_gettid);
    thread_alarm(c->t);
    u64 n = 0;
    while (!g_sh->stop) {
        one_call(c);
        if ((++n & 255) == 0) rearm(c->t);
    }
    lnx_sys1(L_exit, 0);
}

static long spawn(void (*fn)(void *), void *arg) {
    u64 *top = (u64 *)(ZOO_SCR + 0x80000 + (u64)((Ctx *)arg)->t * 0x100000 + 0x40000);
    sys(L_mmap, (u64)top - 0x40000, 0x40000, 3, 0x32, (u64)-1, 0);         /* the thread's stack: 256 KiB, MAP_FIXED|MAP_PRIVATE|MAP_ANONYMOUS */
    *--top = (u64)arg;
    *--top = (u64)fn;
    long ret;
    register long r10 __asm__("r10") = 0;
    register long r8 __asm__("r8") = 0;
    __asm__ volatile("syscall\n\t"
                     "test %%rax, %%rax\n\t"
                     "jnz 1f\n\t"
                     "pop %%rax\n\t"
                     "pop %%rdi\n\t"
                     "and $-16, %%rsp\n\t"
                     "call *%%rax\n\t"
                     "mov $60, %%eax\n\t"
                     "xor %%edi, %%edi\n\t"
                     "syscall\n\t"
                     "ud2\n"
                     "1:\n\t"
                     : "=a"(ret)
                     : "a"(56L), "D"((long)(0x100 | 0x200 | 0x400 | 0x800 | 0x10000 | 0x40000)), "S"(top), "d"(0), "r"(r10), "r"(r8)
                     : "rcx", "r11", "memory");
    return ret;
}

static void worker_main(int slot, int gen) {
    Z.slot = slot;
    Z.gen = gen;
    Z.pid = (int)lnx_sys0(L_getpid);
    Z.ppid = (int)lnx_sys0(L_getppid);
    Z.uid = (int)lnx_sys0(L_getuid);
    Slot *s = &g_sh->slot[slot];
    s->pid = Z.pid;
    s->gen = gen;
    lnx_sys0(L_setsid_);                                        /* a session of its own: kill(0, ...) and the process-group calls stay inside it */
    struct { u64 cur, max; } lim;
    lim.cur = lim.max = 192UL << 20;                            /* RLIMIT_AS: what the fuzzer maps (and fills) stays small */
    lnx_sys4(L_prlimit64, 0, 9, &lim, 0);
    lim.cur = lim.max = 40;                                     /* RLIMIT_NPROC: room for the shell's own processes */
    lnx_sys4(L_prlimit64, 0, 6, &lim, 0);
    lim.cur = lim.max = 0;
    lnx_sys4(L_prlimit64, 0, 4, &lim, 0);                       /* RLIMIT_CORE */
    Z.console = g_trace ? (int)lnx_sys3(L_fcntl_, 1, 1030, 900) : -1;      /* F_DUPFD_CLOEXEC: the trace's way out, only when asked (a random ioctl could reach it) */
    int null = (int)lnx_sys2(L_open, "/dev/null", 2);
    for (int i = 0; i < 3; i++) lnx_sys2(L_dup2, null, i);      /* the console is the shell's: random ioctls and writes must not reach it */
    lnx_sys1(L_close, null);
    g_handler_addr = (u64)on_signal;
    g_restorer_addr = (u64)lnx_fuzz_restorer;
    worker_signals();
    Rng zr = { mix(g_seed, (u64)slot * 1000003 + (u64)gen) };
    zoo_memory(&zr);
    zoo_paths();
    zoo_fds();
    for (int t = 0; t < g_threads && t < MAXT; t++) {
        Ctx *c = &g_ctx[t];
        c->r.s = mix(mix(g_seed, (u64)slot * 1000003 + (u64)gen), (u64)t + 1);
        c->t = t;
        c->scr = (u8 *)(ZOO_SCR + (u64)t * 0x100000);
        c->out = (u8 *)(ZOO_OUT + (u64)t * 0x100000);
    }
    s->started = 1;
    for (int t = 1; t < g_threads && t < MAXT; t++) spawn(thread_main, &g_ctx[t]);
    Ctx *c = &g_ctx[0];
    Z.tids[0] = (int)lnx_sys0(L_gettid);
    thread_alarm(0);
    u64 n = 0;
    while (!g_sh->stop) {
        one_call(c);
        if ((++n & 511) == 0) {                                 /* housekeeping: children, and a fresh set of descriptors now and then */
            int st;
            for (int i = 0; i < 16 && lnx_sys4(L_wait4, -1, &st, 1 | 0x40000000, 0) > 0; i++) {}
            if ((n & 8191) == 0) { for (int i = 0; i < Z.nfd; i++) lnx_sys1(L_close, Z.fd[i]); zoo_fds(); }
            if ((n & 2047) == 0) worker_signals();
            rearm(0);
        }
    }
    lnx_sys1(L_exit_group, 0);
}

/* ---------------------------------------------------------------- the supervisor */

static int g_pid[MAXW], g_gen[MAXW];
static u64 g_last_calls[MAXW], g_last_progress[MAXW], g_killed_at[MAXW];
static u64 g_restarts, g_died[65];
static int g_fail;

static void start_worker(int w) {
    Slot *s = &g_sh->slot[w];
    s->started = 0;
    s->pid = 0;
    long pid = lnx_sys0(L_fork);
    if (pid == 0) worker_main(w, g_gen[w]);
    g_pid[w] = (int)pid;
    g_last_progress[w] = now_ms();
    g_killed_at[w] = 0;
    g_last_calls[w] = s->calls;
}

static void put_call(const Cur *c) {
    putul(c->nr);
    lnx_puts("(");
    for (int i = 0; i < 6; i++) { lnx_puthex(c->a[i]); if (i < 5) lnx_puts(", "); }
    lnx_puts(")");
}

static void report_worker(int w, const char *what) {
    Slot *s = &g_sh->slot[w];
    lnx_puts("lnx_fuzz: worker "); putul((u64)w); lnx_puts(" gen "); putul((u64)g_gen[w]); lnx_puts(" seed "); putul(g_seed);
    puts2(": ", what);
    lnx_puts("\n");
    for (int t = 0; t < g_threads && t < MAXT; t++) {
        if (s->cur[t].nr == ~0UL) continue;
        lnx_puts("  thread "); putul((u64)t); lnx_puts(" is in ");
        put_call(&s->cur[t]);
        lnx_puts("\n");
    }
}

static void supervisor_signals(void) {
    for (int s = 1; s <= 64; s++) {
        if (s == 9 || s == 19 || s == 17 || s == 2 || s == 11 || s == 7 || s == 4 || s == 8 || s == 6 || s == 5) continue;
        u64 act[4] = { 1, 0x04000000UL, (u64)lnx_fuzz_restorer, 0 };      /* SIG_IGN: a worker's F_SETOWN or a stray signal must not end the supervisor */
        lnx_sys4(L_rt_sigaction_, s, act, 0, 8);
    }
}

void lnx_main(long *sp) {
    int argc = (int)sp[0];
    char **argv = (char **)(sp + 1);
    (void)lnx_line;
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (starts(a, "seed=")) g_seed = parse_u64(a + 5);
        else if (starts(a, "time=")) g_secs = (int)parse_u64(a + 5);
        else if (starts(a, "workers=")) g_workers = (int)parse_u64(a + 8);
        else if (starts(a, "threads=")) g_threads = (int)parse_u64(a + 8);
        else if (starts(a, "only=")) g_only = (int)parse_u64(a + 5);
        else if (starts(a, "gen=")) g_gen0 = (int)parse_u64(a + 4);
        else if (starts(a, "stuck=")) g_stuck_ms = (int)parse_u64(a + 6);
        else if (lnx_streq(a, "trace")) g_trace = 1;
        else { lnx_puts("usage: lnx_fuzz [seed=N] [time=SECONDS] [workers=N] [threads=N] [only=W gen=G] [trace] [stuck=MS]\n"); lnx_exit(2); }
    }
    if (g_workers < 1) g_workers = 1;
    if (g_workers > MAXW) g_workers = MAXW;
    if (g_threads < 1) g_threads = 1;
    if (g_threads > MAXT) g_threads = MAXT;
    if (lnx_sys0(L_geteuid) == 0) { lnx_puts("lnx_fuzz: not as root (the calls would reach the whole system)\n"); lnx_exit(2); }
    if (lnx_sys6(L_mmap, (long)SHARED, (long)((sizeof(Shared) + 4095) & ~4095UL), 3, 0x31, -1, 0) != (long)SHARED) { lnx_puts("lnx_fuzz: no shared page\n"); lnx_exit(2); }
    memset(g_sh, 0, sizeof(Shared));
    supervisor_signals();
    lnx_puts("lnx_fuzz: seed "); putul(g_seed); lnx_puts(", "); putul((u64)g_secs); lnx_puts(" s, "); putul((u64)g_workers);
    lnx_puts(" workers of "); putul((u64)g_threads); lnx_puts(" threads\n");
    int first = g_only >= 0 ? g_only : 0, last = g_only >= 0 ? g_only : g_workers - 1;
    if (last >= MAXW) last = first = MAXW - 1;
    for (int w = first; w <= last; w++) { g_gen[w] = g_gen0; start_worker(w); }
    u64 end = now_ms() + (u64)g_secs * 1000, next_note = now_ms() + 60000;
    while (now_ms() < end) {
        sleep_ms(100);
        int st;
        long pid;
        while ((pid = lnx_sys4(L_wait4, -1, &st, 1, 0)) > 0) {
            for (int w = first; w <= last; w++) {
                if (g_pid[w] != pid) continue;
                if ((st & 0x7f) && (st & 0x7f) <= 64) g_died[st & 0x7f]++;
                g_restarts++;
                g_gen[w]++;
                g_pid[w] = 0;
                if (now_ms() < end) start_worker(w);
            }
        }
        u64 now = now_ms();
        for (int w = first; w <= last; w++) {
            Slot *s = &g_sh->slot[w];
            if (!g_pid[w]) continue;
            if (s->calls != g_last_calls[w] || !s->started) { g_last_calls[w] = s->calls; g_last_progress[w] = now; continue; }
            if (!g_killed_at[w] && now - g_last_progress[w] > (u64)g_stuck_ms) {
                report_worker(w, "made no progress: killed");
                lnx_sys2(L_kill, g_pid[w], 9);
                g_killed_at[w] = now;
            } else if (g_killed_at[w] && now - g_killed_at[w] > 10000) {
                report_worker(w, "UNKILLABLE: SIGKILL did not end it in 10 s");
                g_killed_at[w] = now;
                g_fail = 1;
            }
        }
        if (now > next_note) {
            u64 calls = 0;
            for (int w = first; w <= last; w++) calls += g_sh->slot[w].calls;
            lnx_puts("lnx_fuzz: "); putul(calls); lnx_puts(" calls, "); putul(g_restarts); lnx_puts(" restarts\n");
            next_note = now + 60000;
        }
    }
    g_sh->stop = 1;
    sleep_ms(300);
    for (int w = first; w <= last; w++) if (g_pid[w]) lnx_sys2(L_kill, g_pid[w], 9);
    u64 t0 = now_ms();
    for (;;) {
        int alive = 0, st;
        for (int w = first; w <= last; w++) {
            if (!g_pid[w]) continue;
            if (lnx_sys4(L_wait4, g_pid[w], &st, 1, 0) == g_pid[w]) g_pid[w] = 0;
            else alive++;
        }
        if (!alive) break;
        if (now_ms() - t0 > 15000) {
            for (int w = first; w <= last; w++) if (g_pid[w]) report_worker(w, "UNKILLABLE at the end");
            g_fail = 1;
            break;
        }
        sleep_ms(50);
    }
    /* what was covered */
    u64 calls = 0, distinct = 0, succeeded = 0;
    static u32 count[NRMAX], ok[NRMAX];
    for (int w = first; w <= last; w++) {
        Slot *s = &g_sh->slot[w];
        calls += s->calls;
        for (int i = 0; i < NRMAX; i++) { count[i] += s->count[i]; ok[i] += s->ok[i]; }
        if (s->viol) { lnx_puts("lnx_fuzz: VIOLATION in worker "); putul((u64)w); lnx_puts(" gen "); putul((u64)s->gen); puts2(": ", s->vmsg); lnx_puts("\n"); g_fail = 1; }
    }
    for (int i = 0; i < NRMAX; i++) { if (count[i]) distinct++; if (ok[i]) succeeded++; }
    lnx_puts("lnx_fuzz: "); putul(calls); lnx_puts(" calls of "); putul(distinct); lnx_puts(" numbers ("); putul(succeeded);
    lnx_puts(" succeeded at least once), "); putul(g_restarts); lnx_puts(" worker restarts\n");
    lnx_puts("lnx_fuzz: workers ended by signal:");
    for (int s = 1; s <= 64; s++) if (g_died[s]) { lnx_puts(" "); putul((u64)s); lnx_puts("x"); putul(g_died[s]); }
    lnx_puts("\nlnx_fuzz: never succeeded:");
    for (int i = 0; i < NRMAX; i++) if (count[i] && !ok[i]) { lnx_puts(" "); putul((u64)i); }
    lnx_puts("\n");
    lnx_puts(g_fail ? "lnx_fuzz: FAIL\n" : "lnx_fuzz: done\n");
    lnx_exit(g_fail);
}
