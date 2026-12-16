/*
 * The cases of the Linux system-call review of 2026-12-15 (docs/reviews/2026-12-15-linux-abi.md): each subcommand makes the calls one finding is about and prints
 * what happened, ending with "verdict: ok" or "verdict: FAIL ...". While a finding stands, its case either says FAIL or never gets that far: the kernel stops
 * (a panic, a lockup) and tests/case_review_linuxabi.py sees that in the serial log. Freestanding, like the rest of this folder (lnx.h): x86-64 Linux system calls
 * only, numbers and structure layouts from the manual pages and the System V psABI.
 *
 *   lnx_review CASE [ARGUMENTS]     (no CASE: the list)
 *
 * The races (timer, epollcycle, kill, prlimit, chdir, procfd) run for the seconds given as their argument and count what they saw; they cannot prove a race
 * gone, only show that the window was not found in that time.
 */
#include "lnx.h"

#define L_sched_yield     24
#define L_mremap          25
#define L_getpid_         39
#define L_socket          41
#define L_connect         42
#define L_accept          43
#define L_sendto          44
#define L_recvfrom        45
#define L_bind            49
#define L_listen          50
#define L_getsockname     51
#define L_clone           56
#define L_unlink          87
#define L_chdir           80
#define L_mkdir           83
#define L_rmdir           84
#define L_rt_sigaction    13
#define L_rt_sigprocmask  14
#define L_rt_sigreturn    15
#define L_setuid          105
#define L_timer_create    222
#define L_timer_settime   223
#define L_timer_delete    226
#define L_epoll_wait      232
#define L_epoll_ctl       233
#define L_tgkill          234
#define L_waitid          247
#define L_openat          257
#define L_signalfd4       289
#define L_eventfd2        290
#define L_epoll_create1   291
#define L_pidfd_send_signal 424
#define L_pidfd_open      434

#define CLONE_VM       0x100
#define CLONE_FS       0x200
#define CLONE_FILES    0x400
#define CLONE_SIGHAND  0x800
#define CLONE_THREAD   0x10000
#define CLONE_SYSVSEM  0x40000
#define CLONE_SETTLS   0x80000
#define CLONE_CHILD_SETTID 0x1000000
#define THREAD_FLAGS   (CLONE_VM | CLONE_FS | CLONE_FILES | CLONE_SIGHAND | CLONE_THREAD | CLONE_SYSVSEM)
#define SIGCHLD_       17

#define PROT_RW        3
#define MAP_PRIVATE_   2
#define MAP_SHARED_    1
#define MAP_FIXED_     0x10
#define MAP_ANON_      0x20
#define MAP_NORESERVE_ 0x4000

static const char *g_case;
static int g_fail;

/* ---------------------------------------------------------------- small helpers */

static void put2(const char *a, const char *b) { lnx_puts(a); lnx_puts(b); }
static void fail(const char *why) { put2("FAIL: ", why); lnx_puts("\n"); g_fail = 1; }
static void verdict(void) { lnx_puts(g_fail ? "verdict: FAIL\n" : "verdict: ok\n"); lnx_exit(g_fail); }

static u64 now_ms(void) {
    struct { s64 sec, nsec; } ts;
    lnx_sys2(L_clock_gettime, 1, &ts);                      /* CLOCK_MONOTONIC */
    return (u64)ts.sec * 1000 + (u64)ts.nsec / 1000000;
}
static void sleep_ms(long ms) { struct { s64 sec, nsec; } ts = { ms / 1000, (ms % 1000) * 1000000 }; lnx_sys2(L_nanosleep, &ts, 0); }

static long parse_num(const char *s) {
    long v = 0;
    int base = 10;
    if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) { base = 16; s += 2; }
    for (; *s; s++) {
        int d = *s >= '0' && *s <= '9' ? *s - '0' : *s >= 'a' && *s <= 'f' ? *s - 'a' + 10 : *s >= 'A' && *s <= 'F' ? *s - 'A' + 10 : 99;
        if (d >= base) break;
        v = v * base + d;
    }
    return v;
}

static void *map_anon(u64 len) {
    long r = lnx_sys6(L_mmap, 0, (long)len, PROT_RW, MAP_PRIVATE_ | MAP_ANON_, -1, 0);
    return r < 0 && r > -4096 ? (void *)0 : (void *)r;
}

/* A wait status as words: "exited N" or "killed by signal N". */
static void put_status(const char *what, int st) {
    lnx_puts(what);
    if ((st & 0x7f) == 0) { lnx_puts(": exited "); lnx_putl((st >> 8) & 0xff); }
    else { lnx_puts(": killed by signal "); lnx_putl(st & 0x7f); }
    lnx_puts("\n");
}

/* fork, run fn in the child (which exits with fn's result), wait: the child's wait status. */
static int in_child(int (*fn)(void)) {
    long pid = lnx_sys0(L_fork);
    if (pid == 0) lnx_exit(fn());
    if (pid < 0) { fail("fork"); return -1; }
    int st = 0;
    lnx_sys4(L_wait4, pid, &st, 0, 0);
    return st;
}

/* A thread of this process (clone with the flags pthread_create uses), running fn(arg) on a stack of its own and leaving with exit(2), which ends only that
 * thread. The child starts after the syscall instruction with the new stack pointer and pops what was put there for it. */
static long spawn_flags(long flags, void (*fn)(void *), void *arg) {
    u8 *stack = map_anon(65536);
    if (!stack) return -12;
    u64 *top = (u64 *)(stack + 65536);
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
                     : "a"(L_clone), "D"(flags), "S"(top), "d"(0), "r"(r10), "r"(r8)
                     : "rcx", "r11", "memory");
    return ret;
}

static long spawn(void (*fn)(void *), void *arg) { return spawn_flags(THREAD_FLAGS, fn, arg); }

static volatile int g_stop;
static volatile long g_count[4];

/* ---------------------------------------------------------------- finding 1: clone(CLONE_SETTLS) with a TLS base outside the user half */

static void case_tls(void) {
    u64 *top = (u64 *)((u8 *)map_anon(65536) + 65536);
    long ret;
    register long r10 __asm__("r10") = 0;
    register long r8 __asm__("r8") = (long)0x8000000000000000UL;      /* non-canonical on every x86-64 */
    __asm__ volatile("syscall\n\t"
                     "test %%rax, %%rax\n\t"
                     "jnz 1f\n\t"
                     "mov $60, %%eax\n\t"                       /* (the new thread, if one were made, leaves at once) */
                     "xor %%edi, %%edi\n\t"
                     "syscall\n\t"
                     "ud2\n"
                     "1:\n\t"
                     : "=a"(ret)
                     : "a"(L_clone), "D"((long)(THREAD_FLAGS | CLONE_SETTLS)), "S"(top), "d"(0), "r"(r10), "r"(r8)
                     : "rcx", "r11", "memory");
    lnx_line("clone with a non-canonical TLS base", ret);
    for (int i = 0; i < 20; i++) lnx_sys0(L_sched_yield);       /* a thread made anyway would be switched to here */
    if (ret != -1) fail("the TLS base was not refused with EPERM");
    lnx_line("arch_prctl(ARCH_SET_FS) with the same base", lnx_sys2(L_arch_prctl, 0x1002, 0x8000000000000000UL));
}

/* ---------------------------------------------------------------- finding 2: clone(CLONE_CHILD_SETTID) with an address outside the user half */

static void put_release(void) {
    struct { char f[6][65]; } u;
    memset(&u, 0, sizeof u);
    lnx_sys1(L_uname, &u);
    put2("release: ", u.f[2]);
    lnx_puts("\n");
}

static void case_settid(int argc, char **argv) {
    put_release();
    for (int i = 2; i < argc; i++) {
        u64 a = (u64)parse_num(argv[i]);
        long pid = lnx_sys6(L_clone, SIGCHLD_ | CLONE_CHILD_SETTID, 0, 0, (long)a, 0, 0);
        if (pid == 0) lnx_exit(0);
        int st = 0;
        if (pid > 0) lnx_sys4(L_wait4, pid, &st, 0, 0);
        lnx_puts("clone(CLONE_CHILD_SETTID) with the address ");
        lnx_puthex(a);
        lnx_puts(pid > 0 ? ": made a child\n" : ": refused\n");
    }
    /* an ordinary one still works: the child finds its id at the address */
    static volatile int tid_word = -1;
    long pid = lnx_sys6(L_clone, SIGCHLD_ | CLONE_CHILD_SETTID, 0, 0, (long)&tid_word, 0, 0);
    if (pid == 0) lnx_exit(tid_word == lnx_sys0(L_getpid_) ? 0 : 1);
    int st = 0;
    lnx_sys4(L_wait4, pid, &st, 0, 0);
    put_status("a child_tid in the program's memory", st);
    if (st != 0) fail("the child did not find its id");
    put_release();
}

/* ---------------------------------------------------------------- findings 3 and 4: returning to a non-canonical rip */

static int forged_sigreturn(void) {
    static u8 frame[2048] __attribute__((aligned(64)));
    memset(frame, 0, sizeof frame);
    u8 *b = frame + 64;                                     /* struct rt_sigframe: pretcode, then the ucontext (uc_mcontext at +48: rsp +168, rip +176, eflags +184, fpstate +232) */
    *(u64 *)(b + 168) = (u64)(frame + 1536);
    *(u64 *)(b + 176) = 0x0000800000000000UL;
    *(u64 *)(b + 184) = 0x202;
    __asm__ volatile("mov %0, %%rsp\n\tmov $15, %%eax\n\tsyscall\n\tud2" : : "r"(b + 8) : "memory");
    return 0;
}

static int syscall_in_last_page(void) {
    long r = lnx_sys6(L_mmap, 0x7ffffffff000L, 4096, 7, MAP_PRIVATE_ | MAP_FIXED_ | MAP_ANON_, -1, 0);
    if (r != 0x7ffffffff000L) { lnx_line("mmap of the last page of the user half", r); return 3; }
    u8 *p = (u8 *)0x7ffffffffffeUL;
    p[0] = 0x0f;                                            /* syscall: the next instruction would be at 0x800000000000 */
    p[1] = 0x05;
    __asm__ volatile("jmp *%1" : : "a"(39L), "r"(0x7ffffffffffeUL) : "memory");    /* (rax is an input: the jump's register cannot be rax) */
    return 0;
}

static int syscall_with_bad_rsp(void) {
    __asm__ volatile("mov $0x8000000000000000, %%rsp\n\tmov $39, %%eax\n\tsyscall\n\tud2" : : : "memory");
    return 0;
}

static void case_rip(void) {
    int st = in_child(forged_sigreturn);
    put_status("rt_sigreturn to a non-canonical rip", st);
    if ((st & 0x7f) != 11) fail("the process was not ended with SIGSEGV");
    st = in_child(syscall_in_last_page);
    put_status("a syscall in the last two bytes of the user half", st);
    if ((st & 0x7f) != 11 && st != (3 << 8)) fail("the process was not ended with SIGSEGV (nor was the mapping refused)");
    st = in_child(syscall_with_bad_rsp);
    put_status("a syscall with a non-canonical stack pointer", st);
    if ((st & 0x7f) == 0) fail("the process went on");
}

/* ---------------------------------------------------------------- findings 5 and 6: epoll sets nested without a depth limit; the loop check's race */

struct epev { u32 events; u64 data; } __attribute__((packed));

static void case_epolldepth(void) {
    enum { N = 600 };
    static int ep[N];
    struct epev ev = { 1, 0 };                              /* EPOLLIN */
    for (int i = 0; i < N; i++) {
        ep[i] = (int)lnx_sys1(L_epoll_create1, 0);
        if (ep[i] < 0) { lnx_line("epoll_create1", ep[i]); fail("no epoll set"); return; }
    }
    int accepted = 0, first_refused = -1;
    long first_err = 0;
    for (int i = 0; i + 1 < N; i++) {                       /* built from the top: each set is added to the one above it while it is still empty */
        long r = lnx_sys4(L_epoll_ctl, ep[i], 1, ep[i + 1], &ev);
        if (r == 0) accepted++;
        else if (first_refused < 0) { first_refused = i; first_err = r; }
    }
    lnx_line("links accepted", accepted);
    lnx_line("the first refused link", first_refused);
    lnx_line("its error", first_err);
    int efd = (int)lnx_sys2(L_eventfd2, 1, 0);              /* readable at once: adding it wakes every set above it */
    lnx_line("adding a readable eventfd at the bottom", lnx_sys4(L_epoll_ctl, ep[N - 1], 1, efd, &ev));
    u64 one = 1;
    lnx_line("writing to it", lnx_sys3(L_write, efd, &one, 8));
    struct epev out[4];
    lnx_line("epoll_wait on the top set", lnx_sys4(L_epoll_wait, ep[0], out, 4, 0));
    if (first_refused != 4) fail("a chain of more than five sets was accepted");
}

static int g_epa, g_epb;

static void cycle_adder(void *arg) {
    (void)arg;
    struct epev ev = { 1, 0 };
    while (!g_stop) {
        if (lnx_sys4(L_epoll_ctl, g_epb, 1, g_epa, &ev) == 0) {
            for (int i = 0; i < 3; i++) lnx_sys0(L_sched_yield);
            lnx_sys4(L_epoll_ctl, g_epb, 2, g_epa, 0);
        }
        g_count[1]++;
    }
    g_count[3] = 1;
}

static void case_epollcycle(int secs) {
    struct epev ev = { 1, 0 };
    g_epa = (int)lnx_sys1(L_epoll_create1, 0);
    g_epb = (int)lnx_sys1(L_epoll_create1, 0);
    spawn(cycle_adder, 0);
    u64 end = now_ms() + (u64)secs * 1000;
    long cycles = 0;
    while (now_ms() < end) {
        if (lnx_sys4(L_epoll_ctl, g_epa, 1, g_epb, &ev) == 0) {
            if (lnx_sys4(L_epoll_ctl, g_epb, 3, g_epa, &ev) == 0) cycles++;      /* A holds B and B holds A: a loop */
            lnx_sys4(L_epoll_ctl, g_epa, 2, g_epb, 0);
        }
        g_count[0]++;
    }
    g_stop = 1;
    while (!g_count[3]) lnx_sys0(L_sched_yield);
    lnx_line("loops of two epoll sets made", cycles);
    lnx_puts(g_count[0] > 0 && g_count[1] > 0 ? "both threads ran\n" : "a thread did not run\n");
    if (cycles) fail("A and B were each added to the other");
}

/* ---------------------------------------------------------------- finding 7: the resident-page count of a huge reservation */

static long read_file(const char *path, char *buf, long n) {
    int fd = (int)lnx_sys4(L_openat, -100, path, 0, 0);
    if (fd < 0) return fd;
    long got = 0, r;
    while (got < n - 1 && (r = lnx_sys3(L_read, fd, buf + got, n - 1 - got)) > 0) got += r;
    lnx_sys1(L_close, fd);
    buf[got] = 0;
    return got;
}

static void run_ps(void *arg) {
    (void)arg;
    static char *const av[] = { "ps", "-l", 0 };
    static char *const ev[] = { "PATH=/ScarletDevilMansion/bin", 0 };
    int null = (int)lnx_sys4(L_openat, -100, "/dev/null", 1, 0);
    if (null >= 0) lnx_sys2(L_dup2, null, 1);
    lnx_sys3(L_execve, "/ScarletDevilMansion/bin/ps", av, ev);
    lnx_exit(127);
}

/* finding 7b: fork and munmap of a large reservation (512 GiB here: the old way takes seconds for each, not hours) */
static void case_bigfork(void) {
    u64 len = 512UL << 30;
    long m = lnx_sys6(L_mmap, 0, (long)len, 0, MAP_PRIVATE_ | MAP_ANON_ | MAP_NORESERVE_, -1, 0);
    lnx_line("a 512 GiB PROT_NONE reservation", m > 0 ? 0 : m);
    if (m <= 0) { fail("the reservation was refused"); return; }
    u64 t0 = now_ms();
    long pid = lnx_sys0(L_fork);
    if (pid == 0) lnx_exit(0);
    int st = 0;
    lnx_sys4(L_wait4, pid, &st, 0, 0);
    u64 dt = now_ms() - t0;
    lnx_line("fork took (ms)", (long)dt);
    if (dt >= 1000) fail("fork walked the reservation page by page");
    t0 = now_ms();
    lnx_line("munmap", lnx_sys2(L_munmap, m, len));
    dt = now_ms() - t0;
    lnx_line("munmap took (ms)", (long)dt);
    if (dt >= 1000) fail("munmap walked the reservation page by page");
}

static void case_bigmap(void) {
    long m = lnx_sys6(L_mmap, 0, 1L << 46, 0, MAP_PRIVATE_ | MAP_ANON_ | MAP_NORESERVE_, -1, 0);       /* 64 TiB, PROT_NONE */
    lnx_line("a 64 TiB PROT_NONE reservation", m > 0 ? 0 : m);
    if (m <= 0) { fail("the reservation was refused"); return; }
    static char buf[65536];
    static const char *const files[] = { "/proc/self/statm", "/proc/self/stat", "/proc/self/status", "/proc/self/smaps" };
    for (int i = 0; i < 4; i++) {
        u64 t0 = now_ms();
        long n = read_file(files[i], buf, sizeof buf);
        u64 dt = now_ms() - t0;
        put2(files[i], n > 0 ? ": read" : ": not read");
        lnx_puts(dt < 2000 ? " quickly\n" : " slowly\n");
        if (dt >= 2000) fail("a /proc file took seconds");
    }
    /* the native view of the same process: ps -l reads /proc/PID/status of every process. Started with vfork on a stack of its own (a fork would copy the
     * reservation page by page: finding 7b, case bigfork) */
    u64 t0 = now_ms();
    long pid = spawn_flags(CLONE_VM | 0x4000 | SIGCHLD_, run_ps, 0);
    int st = 0;
    lnx_sys4(L_wait4, pid, &st, 0, 0);
    u64 dt = now_ms() - t0;
    put_status("the native ps -l", st);
    lnx_puts(dt < 5000 ? "it answered quickly\n" : "it answered slowly\n");
    if (dt >= 5000) fail("ps took seconds");
}

/* ---------------------------------------------------------------- finding 8: /proc/PID/cmdline over device memory */

static void case_cmdline(int argc, char **argv) {
    if (argc < 4) {                                         /* first run: start again with a long argument, so that it covers whole pages */
        static char big[9000];
        memset(big, 'A', 8999);
        big[8999] = 0;
        char *av[] = { argv[0], "cmdline", big, "again", 0 };
        char *ev[] = { 0 };
        long r = lnx_sys3(L_execve, argv[0], av, ev);
        lnx_line("execve", r);
        fail("could not start again");
        return;
    }
    int fb = (int)lnx_sys4(L_openat, -100, "/dev/fb0", 2, 0);
    if (fb < 0) { lnx_line("open /dev/fb0", fb); lnx_puts("skipped: no framebuffer to map\nverdict: ok\n"); lnx_exit(0); }
    u64 page = ((u64)argv[2] + 4096) & ~4095UL;
    long m = lnx_sys6(L_mmap, (long)page, 4096, 1, MAP_SHARED_ | MAP_FIXED_, fb, 0);
    lnx_line("the framebuffer mapped over the argument", m == (long)page);
    static char buf[16384];
    long n = read_file("/proc/self/cmdline", buf, sizeof buf);
    lnx_line("cmdline read stops before the device page", n > 0 && (u64)n < 9000);
    if (n <= 0) fail("cmdline could not be read");
}

/* ---------------------------------------------------------------- finding 9: native /proc names of ten digits */

static void case_procname(void) {
    long a = lnx_sys4(L_openat, -100, "/proc/4294967297/maps", 0, 0);
    long b = lnx_sys4(L_openat, -100, "/proc/4294967297/status", 0, 0);
    long c = lnx_sys4(L_openat, -100, "/proc/0000000001/status", 0, 0);
    lnx_line("open /proc/4294967297/maps", a < 0 ? a : 0);
    lnx_line("open /proc/4294967297/status", b < 0 ? b : 0);
    lnx_line("open /proc/0000000001/status", c < 0 ? c : 0);
    if (a >= 0 || b >= 0) fail("a ten-digit name reached a process");
}

/* ---------------------------------------------------------------- finding 10: UNIX socket names that fill sun_path */

struct sun { unsigned short fam; char path[108]; };

static void case_unixname(void) {
    static struct sun a, b;
    static char pa[109], pb[109];
    a.fam = b.fam = 1;
    memcpy(a.path, "/tmp/", 5);
    memset(a.path + 5, 'a', 103);                           /* 108 bytes, no NUL */
    memcpy(b.path, "/tmp/", 5);
    memset(b.path + 5, 'b', 103);
    memcpy(pa, a.path, 108);                                /* the same paths as strings, for unlink */
    memcpy(pb, b.path, 108);
    lnx_sys1(L_unlink, pa);
    lnx_sys1(L_unlink, pb);
    int s = (int)lnx_sys3(L_socket, 1, 2, 0);               /* AF_UNIX, SOCK_DGRAM */
    int t = (int)lnx_sys3(L_socket, 1, 2, 0);
    lnx_line("bind a name of 108 bytes", lnx_sys3(L_bind, s, &a, 110));
    lnx_line("bind the other", lnx_sys3(L_bind, t, &b, 110));
    u8 out[160];
    memset(out, 0xAA, sizeof out);
    u32 len = 150;
    lnx_line("getsockname", lnx_sys3(L_getsockname, s, out, &len));
    lnx_line("its length", len);
    lnx_line("the byte after the path is the NUL", out[110] == 0);
    lnx_line("nothing written past the length", out[111] == 0xAA);
    if (out[110] != 0 || out[111] != 0xAA) fail("getsockname");
    lnx_line("sendto the other", lnx_sys6(L_sendto, s, (long)"x", 1, 0, (long)&b, 110));
    memset(out, 0xAA, sizeof out);
    len = 150;
    char c;
    lnx_line("recvfrom", lnx_sys6(L_recvfrom, t, (long)&c, 1, 0, (long)out, (long)&len));
    lnx_line("the sender's name length", len);
    lnx_line("the byte after the path is the NUL", out[110] == 0);
    if (out[110] != 0 || out[111] != 0xAA) fail("recvfrom");
    /* the stream side: accept reports the client's name */
    int l = (int)lnx_sys3(L_socket, 1, 1, 0), cl = (int)lnx_sys3(L_socket, 1, 1, 0);
    static struct sun srv;
    static char ps[109];
    srv.fam = 1;
    memcpy(srv.path, "/tmp/", 5);
    memset(srv.path + 5, 's', 103);
    memcpy(ps, srv.path, 108);
    lnx_sys1(L_unlink, ps);
    lnx_sys1(L_close, s);
    lnx_sys1(L_unlink, pa);
    lnx_line("bind the listener", lnx_sys3(L_bind, l, &srv, 110));
    lnx_line("listen", lnx_sys2(L_listen, l, 4));
    lnx_line("bind the client", lnx_sys3(L_bind, cl, &a, 110));
    lnx_line("connect", lnx_sys3(L_connect, cl, &srv, 110));
    memset(out, 0xAA, sizeof out);
    len = 150;
    long fd = lnx_sys3(L_accept, l, out, &len);
    lnx_line("accept", fd >= 0);
    lnx_line("the client's name length", len);
    lnx_line("the byte after the path is the NUL", out[110] == 0);
    if (fd < 0 || out[110] != 0 || out[111] != 0xAA) fail("accept");
    lnx_sys1(L_close, (int)fd);
    lnx_sys1(L_close, cl);
    lnx_sys1(L_close, l);
    lnx_sys1(L_close, t);
    lnx_sys1(L_unlink, pa);
    lnx_sys1(L_unlink, pb);
    lnx_sys1(L_unlink, ps);
}

/* ---------------------------------------------------------------- finding 11: timer_create's failed copy freeing a timer another thread armed */

static void timer_spoiler(void *arg) {
    (void)arg;
    while (!g_stop) { lnx_sys3(L_timer_create, 1, 0, 0x10); g_count[1]++; }      /* the id cannot be stored: EFAULT */
    g_count[3] = 1;
}

static void case_timer(int secs) {
    spawn(timer_spoiler, 0);
    struct { u64 value; int signo, notify; int tid; int pad[11]; } sev;
    memset(&sev, 0, sizeof sev);
    sev.notify = 1;                                         /* SIGEV_NONE */
    struct { s64 a, b, c, d; } spec = { 0, 0, 100, 0 };     /* it_value 100 s */
    long armed = 0;
    u64 end = now_ms() + (u64)secs * 1000;
    while (now_ms() < end) {
        int y = -1;
        if (lnx_sys3(L_timer_create, 1, &sev, &y) != 0) { lnx_sys0(L_sched_yield); continue; }
        if (lnx_sys4(L_timer_settime, y - 1, 0, &spec, 0) == 0) armed++;   /* the other thread's timer, while its creation was failing */
        lnx_sys1(L_timer_delete, y);
        lnx_sys1(L_timer_delete, y - 1);
        g_count[0]++;
    }
    g_stop = 1;
    while (!g_count[3]) lnx_sys0(L_sched_yield);
    sleep_ms(50);                                           /* a freed timer left on the armed list would be followed by the next ticks */
    lnx_line("timers of the other thread armed while being taken back", armed);
    lnx_puts(g_count[0] > 0 && g_count[1] > 0 ? "both threads ran\n" : "a thread did not run\n");
    if (armed) fail("a timer whose creation failed was visible to another thread");
}

/* ---------------------------------------------------------------- finding 12: a signalfd read by a native program */

static void case_sigfd(void) {
    u64 mask = 1UL << (10 - 1);                             /* SIGUSR1 */
    lnx_sys4(L_rt_sigprocmask, 0, &mask, 0, 8);             /* blocked: it stays pending for the signalfd (and across execve) */
    int sfd = (int)lnx_sys4(L_signalfd4, -1, &mask, 8, 0);
    int p[2];
    lnx_sys1(L_pipe, p);
    long pid = lnx_sys0(L_fork);
    if (pid == 0) {
        lnx_sys2(L_dup2, sfd, 0);
        lnx_sys2(L_dup2, p[1], 1);
        static char *const av[] = { "cat", 0 };
        static char *const ev[] = { 0 };
        lnx_sys3(L_execve, "/ScarletDevilMansion/bin/cat", av, ev);
        lnx_exit(127);
    }
    lnx_sys1(L_close, p[1]);
    sleep_ms(300);                                          /* let it start and block in read */
    lnx_sys2(L_kill, pid, 10);
    u8 rec[128];
    memset(rec, 0x55, sizeof rec);
    long got = 0, r;
    while (got < 128 && (r = lnx_sys3(L_read, p[0], rec + got, 128 - got)) > 0) got += r;
    lnx_sys2(L_kill, pid, 9);
    int st;
    lnx_sys4(L_wait4, pid, &st, 0, 0);
    lnx_line("bytes the native reader got", got);
    if (got != 128) { lnx_puts("skipped: the native reader did not pass the record on\n"); return; }
    u32 signo = *(u32 *)rec;
    lnx_line("ssi_signo", signo);
    int dirty = 0;
    for (int i = 12; i < 128; i++) if (rec[i]) dirty = 1;   /* after signo, errno, code: a native reader has no sender, value or address */
    lnx_line("the rest of the record is zero", !dirty);
    if (signo != 10 || dirty) fail("the record carried bytes nobody wrote");
}

/* ---------------------------------------------------------------- finding 13: the floating-point area of a signal frame */

static volatile int g_fx_dirty = -1;

static void fx_handler(int sig, void *info, void *uc) {
    (void)sig; (void)info;
    const u8 *fp = *(const u8 *const *)((const u8 *)uc + 40 + 184);   /* uc_mcontext.fpstate: ucontext +40, sigcontext +184 */
    int dirty = 0;
    if (fp) for (int i = 464; i < 512; i++) if (fp[i]) dirty = 1;   /* FXSAVE never writes these bytes (Intel SDM: "available") */
    g_fx_dirty = fp ? dirty : -2;
}
__asm__(".text\n.globl lnx_review_restorer\nlnx_review_restorer:\n\tmov $15, %eax\n\tsyscall\n\tud2\n");
void lnx_review_restorer(void);

static void case_fxarea(void) {
    struct { void *handler; u64 flags; void *restorer; u64 mask; } act = { (void *)fx_handler, 0x04000004, (void *)lnx_review_restorer, 0 };     /* SA_SIGINFO|SA_RESTORER */
    lnx_sys4(L_rt_sigaction, 10, &act, 0, 8);
    static char junk[8192];
    for (int i = 0; i < 20; i++) read_file("/proc/self/status", junk, sizeof junk);       /* leave something on the kernel stack */
    lnx_sys3(L_tgkill, lnx_sys0(L_getpid_), lnx_sys0(L_gettid), 10);
    lnx_line("bytes 464..511 of the frame's FXSAVE area are zero", g_fx_dirty == 0);
    if (g_fx_dirty != 0) fail("the frame carried kernel stack bytes");
}

/* ---------------------------------------------------------------- the process-lookup races (findings 14 to 18) */

static int child_exits(void) { return 0; }

/* kill and prlimit64 aimed at children that exit and are reaped at once by another thread: the target's Process must not be used after it is freed */
static volatile long g_target;

static void reaper(void *arg) {
    (void)arg;
    while (!g_stop) {
        long pid = lnx_sys0(L_fork);
        if (pid == 0) lnx_exit(child_exits());
        g_target = pid;
        int st;
        lnx_sys4(L_wait4, pid, &st, 0, 0);
        g_count[1]++;
    }
    g_count[3] = 1;
}

static void case_lookups(int secs) {
    spawn(reaper, 0);
    struct { u64 cur, max; } lim = { 0, 0 }, old;
    u64 end = now_ms() + (u64)secs * 1000;
    while (now_ms() < end) {
        long t = g_target;
        if (t <= 0) { lnx_sys0(L_sched_yield); continue; }
        lnx_sys2(L_kill, t, 0);
        lnx_sys4(302, t, 4, &lim, &old);                    /* prlimit64(RLIMIT_CORE) */
        lnx_sys2(L_kill, t, 18);                            /* SIGCONT */
        lnx_sys1(121, t);                                   /* getpgid */
        int pfd = (int)lnx_sys2(L_pidfd_open, t, 0);
        if (pfd >= 0) { lnx_sys4(L_pidfd_send_signal, pfd, 0, 0, 0); lnx_sys1(L_close, pfd); }
        g_count[0]++;
    }
    g_stop = 1;
    while (!g_count[3]) lnx_sys0(L_sched_yield);
    lnx_puts(g_count[0] > 0 && g_count[1] > 0 ? "both threads ran\n" : "a thread did not run\n");
}

/* two threads changing the working directory at once */
static void chdir_flipper(void *arg) {
    (void)arg;
    while (!g_stop) { lnx_sys1(L_chdir, "/tmp/lnx_review_a"); lnx_sys1(L_chdir, "/tmp/lnx_review_b"); g_count[1]++; }
    g_count[3] = 1;
}

static void case_chdir(int secs) {
    lnx_sys2(L_mkdir, "/tmp/lnx_review_a", 0755);
    lnx_sys2(L_mkdir, "/tmp/lnx_review_b", 0755);
    spawn(chdir_flipper, 0);
    u64 end = now_ms() + (u64)secs * 1000;
    while (now_ms() < end) { lnx_sys1(L_chdir, "/tmp/lnx_review_b"); lnx_sys1(L_chdir, "/tmp/lnx_review_a"); g_count[0]++; }
    g_stop = 1;
    while (!g_count[3]) lnx_sys0(L_sched_yield);
    lnx_sys1(L_chdir, "/");
    lnx_line("rmdir a", lnx_sys1(L_rmdir, "/tmp/lnx_review_a"));
    lnx_line("rmdir b", lnx_sys1(L_rmdir, "/tmp/lnx_review_b"));
    lnx_puts(g_count[0] > 0 && g_count[1] > 0 ? "both threads ran\n" : "a thread did not run\n");
}

/* opening /proc/PID/fd/0 of children that come and go */
static void case_procfd(int secs) {
    spawn(reaper, 0);
    char path[64];
    u64 end = now_ms() + (u64)secs * 1000;
    while (now_ms() < end) {
        long t = g_target;
        if (t <= 0) { lnx_sys0(L_sched_yield); continue; }
        char num[24];
        int i = 23;
        num[i] = 0;
        do { num[--i] = (char)('0' + t % 10); t /= 10; } while (t);
        int n = 0;
        for (const char *s = "/proc/"; *s; s++) path[n++] = *s;
        for (const char *s = num + i; *s; s++) path[n++] = *s;
        for (const char *s = "/fd/0"; *s; s++) path[n++] = *s;
        path[n] = 0;
        long fd = lnx_sys4(L_openat, -100, path, 0, 0);
        if (fd >= 0) lnx_sys1(L_close, fd);
        g_count[0]++;
    }
    g_stop = 1;
    while (!g_count[3]) lnx_sys0(L_sched_yield);
    lnx_puts(g_count[0] > 0 && g_count[1] > 0 ? "both threads ran\n" : "a thread did not run\n");
}

/* ---------------------------------------------------------------- finding 19: a shared writable mapping of a file opened read-only */

static void case_sharedwrite(void) {
    int fd = (int)lnx_sys4(L_openat, -100, "/etc/passwd", 0, 0);           /* root's, 0644, on the tmpfs root: readable by everybody */
    lnx_line("open /etc/passwd read-only", fd >= 0);
    if (fd < 0) { fail("no /etc/passwd"); return; }
    long m = lnx_sys6(L_mmap, 0, 4096, PROT_RW, MAP_SHARED_, fd, 0);
    lnx_line("mmap MAP_SHARED, PROT_READ|PROT_WRITE", m < 0 && m > -4096 ? m : 0);
    if (!(m < 0 && m > -4096)) { fail("a read-only descriptor gave a writable shared mapping"); lnx_sys2(L_munmap, m, 4096); }
    m = lnx_sys6(L_mmap, 0, 4096, 1, MAP_SHARED_, fd, 0);
    lnx_line("mmap MAP_SHARED, PROT_READ", m < 0 && m > -4096 ? m : 0);
    if (m > 0 || m < -4096) {
        long r = lnx_sys3(L_mprotect, m, 4096, PROT_RW);
        lnx_line("mprotect it to PROT_READ|PROT_WRITE", r);
        if (r == 0) fail("mprotect made a read-only file's shared mapping writable");
        lnx_sys2(L_munmap, m, 4096);
    }
    lnx_line("mmap MAP_PRIVATE, PROT_READ|PROT_WRITE (a private copy)", lnx_sys6(L_mmap, 0, 4096, PROT_RW, MAP_PRIVATE_, fd, 0) > 0);
    lnx_sys1(L_close, fd);
    int w = (int)lnx_sys4(L_openat, -100, "/tmp/lnx_review_wo", 0101 | 01000, 0600);    /* O_WRONLY|O_CREAT|O_TRUNC */
    lnx_sys3(L_write, w, "secret\n", 7);
    long r = lnx_sys6(L_mmap, 0, 4096, 1, MAP_SHARED_, w, 0);
    lnx_line("mmap MAP_SHARED of a write-only descriptor", r < 0 && r > -4096 ? r : 0);
    if (!(r < 0 && r > -4096)) fail("a write-only descriptor could be read through a mapping");
    lnx_sys1(L_close, w);
    lnx_sys1(L_unlink, "/tmp/lnx_review_wo");
}

/* ---------------------------------------------------------------- finding 18: a relative futex timeout too long to count in milliseconds */

static void on_alarm(int sig) { (void)sig; }

static void case_futexwait(void) {
    struct { void *handler; u64 flags; void *restorer; u64 mask; } act = { (void *)on_alarm, 0x04000000, (void *)lnx_review_restorer, 0 };   /* no SA_RESTART */
    lnx_sys4(L_rt_sigaction, 14, &act, 0, 8);
    static volatile int word;
    struct { s64 sec, nsec; } ts = { 0x7fffffffffffffffL, 0 };
    lnx_sys1(37, 1);                                        /* alarm(1): the wait SHOULD last until then */
    u64 t0 = now_ms();
    long r = lnx_sys6(202, (long)&word, 0, 0, (long)&ts, 0, 0);       /* FUTEX_WAIT while the word is 0 */
    u64 dt = now_ms() - t0;
    lnx_line("FUTEX_WAIT with a timeout of 2^63-1 seconds", r);
    lnx_puts(dt >= 500 ? "it waited for the alarm\n" : "it returned at once\n");
    if (r != -4) fail("the timeout wrapped into the past");
}

/* ---------------------------------------------------------------- finding 21: mremap growing a mapping past RLIMIT_AS */

static void case_mremaplimit(void) {
    struct { u64 cur, max; } lim = { 64UL << 20, 64UL << 20 };
    lnx_sys4(302, 0, 9, &lim, 0);                           /* prlimit64(self, RLIMIT_AS, 64 MiB) */
    long m = lnx_sys6(L_mmap, 0, 4096, PROT_RW, MAP_PRIVATE_ | MAP_ANON_, -1, 0);
    lnx_line("a page under a 64 MiB RLIMIT_AS", m > 0);
    long big = lnx_sys6(L_mmap, 0, 1L << 30, PROT_RW, MAP_PRIVATE_ | MAP_ANON_, -1, 0);
    lnx_line("mmap of 1 GiB", big < 0 && big > -4096 ? big : 0);
    long r = lnx_sys6(L_mremap, m, 4096, 1L << 30, 1, 0, 0);          /* MREMAP_MAYMOVE */
    lnx_line("mremap of the page to 1 GiB", r < 0 && r > -4096 ? r : 0);
    if (!(r < 0 && r > -4096)) fail("mremap grew a mapping past RLIMIT_AS");
}

/* ---------------------------------------------------------------- finding 20: /proc/vnodes with many vnodes */

static void case_vnodes(void) {
    static char path[64], buf[70000];
    lnx_sys2(L_mkdir, "/tmp/lnx_review_v", 0700);
    int made = 0;
    for (int i = 0; i < 600; i++) {
        int n = 0;
        for (const char *p = "/tmp/lnx_review_v/f"; *p; p++) path[n++] = *p;
        int v = i, k = n;
        do { path[n++] = (char)('0' + v % 10); v /= 10; } while (v);
        path[n] = 0;
        for (int a = k, b = n - 1; a < b; a++, b--) { char t = path[a]; path[a] = path[b]; path[b] = t; }
        long fd = lnx_sys4(L_openat, -100, path, 0101, 0600);         /* O_WRONLY|O_CREAT */
        if (fd >= 0) { made++; if (i % 2) lnx_sys1(L_close, fd); }    /* half stay open */
    }
    lnx_line("files made", made >= 600);
    long reads = 0;
    for (int r = 0; r < 60; r++) {
        long n = read_file("/proc/vnodes", buf, (long)sizeof buf);
        if (n > 0) reads++;
    }
    lnx_line("reads of /proc/vnodes that gave text", reads == 60);
    if (reads != 60) fail("/proc/vnodes could not be read");
}

/* ---------------------------------------------------------------- finding 22: MAP_SHARED of a tmpfs file while another thread truncates it */

static volatile int g_mt_fd;

static void truncater(void *arg) {
    (void)arg;
    while (!g_stop) { lnx_sys2(77, g_mt_fd, 0); lnx_sys2(77, g_mt_fd, 64 * 4096); g_count[1]++; }       /* ftruncate */
    g_count[3] = 1;
}

static void case_mmaptrunc(int secs) {
    g_mt_fd = (int)lnx_sys4(L_openat, -100, "/tmp/lnx_review_mt", 0102 | 01000, 0600);     /* O_RDWR|O_CREAT|O_TRUNC */
    lnx_sys2(77, g_mt_fd, 64 * 4096);
    spawn(truncater, 0);
    u64 end = now_ms() + (u64)secs * 1000;
    long maps = 0;
    while (now_ms() < end) {
        long m = lnx_sys6(L_mmap, 0, 64 * 4096, PROT_RW, MAP_SHARED_, g_mt_fd, 0);
        if (m > 0 || m < -4096) {
            for (int i = 0; i < 64; i += 7) ((volatile u8 *)m)[i * 4096] = 1;   /* (beyond the end of the file now and then: SIGBUS is not raised here, the pages stay) */
            lnx_sys2(L_munmap, m, 64 * 4096);
            maps++;
        }
        g_count[0]++;
    }
    g_stop = 1;
    while (!g_count[3]) lnx_sys0(L_sched_yield);
    lnx_sys1(L_close, g_mt_fd);
    lnx_sys1(L_unlink, "/tmp/lnx_review_mt");
    lnx_line("shared mappings made", maps > 0);
    lnx_puts(g_count[0] > 0 && g_count[1] > 0 ? "both threads ran\n" : "a thread did not run\n");
}

/* ---------------------------------------------------------------- finding 26: socket calls on a descriptor another thread replaces */

#define SOCK_FD 200

static void sock_swapper(void *arg) {
    (void)arg;
    while (!g_stop) {
        int n = (int)lnx_sys3(L_socket, (g_count[1] & 1) ? 2 : 1, 2, 0);   /* a UDP or a UNIX datagram socket, by turns */
        if (n >= 0) { lnx_sys2(L_dup2, n, SOCK_FD); lnx_sys1(L_close, n); }   /* dup2 drops the old socket: its last reference */
        g_count[1]++;
    }
    g_count[3] = 1;
}

static void case_sockclose(int secs) {
    int n = (int)lnx_sys3(L_socket, 1, 2, 0);
    lnx_sys2(L_dup2, n, SOCK_FD);
    lnx_sys1(L_close, n);
    spawn(sock_swapper, 0);
    struct sun to;
    memset(&to, 0, sizeof to);
    to.fam = 1;
    memcpy(to.path, "/tmp/lnx_review_nobody", 22);
    struct { unsigned short fam, port; u32 addr; u8 z[8]; } to4 = { 2, 0x3930, 0x0100007f, { 0 } };       /* 127.0.0.1:12345 */
    u8 buf[64];
    u32 len;
    int one = 1;
    u64 end = now_ms() + (u64)secs * 1000;
    while (now_ms() < end) {
        lnx_sys6(L_sendto, SOCK_FD, (long)"x", 1, 0x40, (g_count[0] & 1) ? (long)&to4 : (long)&to, (g_count[0] & 1) ? 16 : 24);   /* MSG_DONTWAIT */
        len = sizeof buf;
        lnx_sys6(L_recvfrom, SOCK_FD, (long)buf, sizeof buf, 0x40, (long)buf, (long)&len);
        len = sizeof buf;
        lnx_sys3(L_getsockname, SOCK_FD, buf, &len);
        len = sizeof buf;
        lnx_sys6(55, SOCK_FD, 1, 3, (long)buf, (long)&len, 0);                 /* getsockopt(SOL_SOCKET, SO_TYPE) */
        lnx_sys6(54, SOCK_FD, 1, 2, (long)&one, 4, 0);                        /* setsockopt(SOL_SOCKET, SO_REUSEADDR) */
        g_count[0]++;
    }
    g_stop = 1;
    while (!g_count[3]) lnx_sys0(L_sched_yield);
    lnx_sys1(L_close, SOCK_FD);
    lnx_puts(g_count[0] > 0 && g_count[1] > 0 ? "both threads ran\n" : "a thread did not run\n");
}

/* finding 25, the worker SIGKILL could not end: mmap of a signalfd (or a pidfd: regular files to look at, with no file system behind them). Linux answers
 * ENODEV. Before the fix the mapping was "read" page by page with the address-space lock held, and a signalfd's read waits for a signal: the thread slept
 * there, a sibling that wanted the lock (an mmap of its own, or a page fault) waited for it without being interruptible, and SIGKILL told only that sibling,
 * the first thread of the process: nobody woke, and the child could not be ended. The child here maps both; the parent ends it after a second and a half
 * and waits five seconds for it. */
static void lock_wanter(void *arg) { (void)arg; sleep_ms(300); u8 *m = map_anon(4096); if (m) m[0] = 1; }

static int fd_mapper(void) {
    u64 mask = 1UL << (10 - 1);                             /* SIGUSR1: never sent */
    int sfd = (int)lnx_sys4(L_signalfd4, -1, &mask, 8, 0);
    int pfd = (int)lnx_sys2(L_pidfd_open, lnx_sys0(L_getpid), 0);
    spawn(lock_wanter, 0);                                  /* (the newest thread is the first of the process) */
    long a = lnx_sys6(L_mmap, 0, 8192, 1, MAP_PRIVATE_, sfd, 0);                /* PROT_READ */
    long b = lnx_sys6(L_mmap, 0, 8192, 1, MAP_PRIVATE_, pfd, 0);
    sleep_ms(500);                                          /* the other thread's mapping is made meanwhile */
    return (a == -19 ? 0 : 1) | (b == -19 ? 0 : 2);         /* ENODEV both */
}

static void case_fdmap(void) {
    long pid = lnx_sys0(L_fork);
    if (pid == 0) lnx_exit(fd_mapper());
    if (pid < 0) { fail("fork"); return; }
    sleep_ms(1500);
    lnx_sys2(L_kill, pid, 9);
    int st = 0;
    long r = 0;
    for (int i = 0; i < 50 && r == 0; i++) { r = lnx_sys4(L_wait4, pid, &st, 1, 0); if (r == 0) sleep_ms(100); }     /* WNOHANG */
    if (r != pid) { fail("SIGKILL did not end the child in 5 s"); return; }
    put_status("the child", st);
    if (st != 0) fail("mmap of a signalfd or a pidfd was not ENODEV (bit 1: the signalfd, bit 2: the pidfd), or the child was killed while it waited");
}

/* finding 28: a unix socket whose own descriptor waits in its receive queue (SCM_RIGHTS) once the program has closed both ends. Nothing can ever receive it, so
 * it holds itself (and whatever else waits in its queue) for good; Linux collects such cycles (the garbage collector of unix(7) descriptors in flight). */
static long kstat(const char *key) {
    static char buf[4096];
    long n = read_file("/proc/kstats", buf, (long)sizeof buf - 1);
    if (n <= 0) return -1;
    buf[n] = 0;
    long kl = 0;
    while (key[kl]) kl++;
    for (long i = 0; i + kl < n; i++) {
        long m = 0;
        while (m < kl && buf[i + m] == key[m]) m++;
        if ((i == 0 || buf[i - 1] == '\n') && m == kl && (buf[i + kl] == ' ' || buf[i + kl] == ':')) {      /* "key value" (kernel/warn.c) */
            long v = 0, j = i + kl + 1;
            while (buf[j] == ' ') j++;
            while (buf[j] >= '0' && buf[j] <= '9') v = v * 10 + (buf[j++] - '0');
            return v;
        }
    }
    return -1;
}

static void case_scmcycle(void) {
    long s0 = kstat("unix_sockets"), f0 = kstat("files");
    for (int i = 0; i < 20; i++) {
        int sv[2];
        if (lnx_sys4(53, 1, 1, 0, (long)sv) < 0) { fail("socketpair"); return; }           /* AF_UNIX, SOCK_STREAM */
        struct { u64 len; int level, type; int fd; int pad; } cm = { 20, 1, 1, sv[1], 0 };   /* SOL_SOCKET, SCM_RIGHTS: the second end's own descriptor */
        struct { void *base; u64 len; } iov = { (void *)"x", 1 };
        struct { void *name; u32 namelen, pad; void *iov; u64 iovlen; void *control; u64 controllen; int flags, pad2; } msg = { 0, 0, 0, &iov, 1, &cm, 24, 0, 0 };
        if (lnx_sys3(46, sv[0], (long)&msg, 0) != 1) fail("sendmsg");                    /* it arrives in sv[1]'s queue */
        lnx_sys1(L_close, sv[0]);
        lnx_sys1(L_close, sv[1]);
    }
    sleep_ms(200);
    long s1 = kstat("unix_sockets"), f1 = kstat("files");
    lnx_puts("unix_sockets "); lnx_putl(s0); lnx_puts(" -> "); lnx_putl(s1); lnx_puts(", files "); lnx_putl(f0); lnx_puts(" -> "); lnx_putl(f1); lnx_puts("\n");
    if (s0 < 0 || s1 < 0) fail("/proc/kstats has no unix_sockets");
    else if (s1 > s0 || f1 > f0) fail("sockets that hold their own descriptors were never freed");
}

/* ---------------------------------------------------------------- main */

void lnx_main(long *sp) {
    int argc = (int)sp[0];
    char **argv = (char **)(sp + 1);
    if (argc < 2) {
        lnx_puts("usage: lnx_review tls|settid ADDR...|rip|epolldepth|epollcycle S|bigmap|cmdline|procname|unixname|timer S|sigfd|fxarea|lookups S|chdir S|procfd S|sharedwrite|futexwait|mremaplimit|vnodes|bigfork|mmaptrunc S|sockclose S|scmcycle|fdmap\n");
        lnx_exit(2);
    }
    g_case = argv[1];
    int secs = argc > 2 ? (int)parse_num(argv[2]) : 5;
    if (lnx_streq(g_case, "tls")) case_tls();
    else if (lnx_streq(g_case, "settid")) case_settid(argc, argv);
    else if (lnx_streq(g_case, "rip")) case_rip();
    else if (lnx_streq(g_case, "epolldepth")) case_epolldepth();
    else if (lnx_streq(g_case, "epollcycle")) case_epollcycle(secs);
    else if (lnx_streq(g_case, "bigmap")) case_bigmap();
    else if (lnx_streq(g_case, "bigfork")) case_bigfork();
    else if (lnx_streq(g_case, "mmaptrunc")) case_mmaptrunc(secs);
    else if (lnx_streq(g_case, "sockclose")) case_sockclose(secs);
    else if (lnx_streq(g_case, "cmdline")) case_cmdline(argc, argv);
    else if (lnx_streq(g_case, "procname")) case_procname();
    else if (lnx_streq(g_case, "unixname")) case_unixname();
    else if (lnx_streq(g_case, "timer")) case_timer(secs);
    else if (lnx_streq(g_case, "sigfd")) case_sigfd();
    else if (lnx_streq(g_case, "fxarea")) case_fxarea();
    else if (lnx_streq(g_case, "lookups")) case_lookups(secs);
    else if (lnx_streq(g_case, "chdir")) case_chdir(secs);
    else if (lnx_streq(g_case, "procfd")) case_procfd(secs);
    else if (lnx_streq(g_case, "sharedwrite")) case_sharedwrite();
    else if (lnx_streq(g_case, "futexwait")) case_futexwait();
    else if (lnx_streq(g_case, "mremaplimit")) case_mremaplimit();
    else if (lnx_streq(g_case, "vnodes")) case_vnodes();
    else if (lnx_streq(g_case, "scmcycle")) case_scmcycle();
    else if (lnx_streq(g_case, "fdmap")) case_fdmap();
    else { put2("unknown case ", g_case); lnx_puts("\n"); lnx_exit(2); }
    verdict();
}
