/* fdrace: the deterministic test of descriptor references (docs/HARDENING.md, third round, "Descriptor references").
 *
 * Booted with `fdrace=100 heapdebug` (tests/case_hardening3.py runs it as kerneltest=fdrace), the kernel stops every lookup of descriptor 100 made by a process with
 * more than one thread after it has found the File, and waits until another thread has closed the descriptor (kernel/sys/process.c, fdrace_window). This program
 * makes each system call that uses a descriptor's File on descriptor 100 while its second thread closes descriptor 100 inside that window: the interleaving a
 * preemptive kernel allows at any instruction, made certain. A call that holds a reference (fd_get_ref ... file_put) finishes on the File it found and answers as if
 * the close had come a moment later; a call that only borrowed the pointer would go on with a freed File, which the knob reports as a kernel warning before it
 * happens. So the program checks the answers, and the test checks the kernel's log: one "was closed by another thread ... alive" line per call, no "FREED", no warning.
 *
 * `--config expect:borrowed` is the control: with `fdrace=100,borrow` the kernel drops the reference for the window, as the calls did before the third round. Then
 * every call must find its File freed (the kernel refuses it with EBADF instead of using it), which shows that the window does what it is meant to.
 *
 * Exit status 0 and FDRACE PASS when every call answered as it should. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <time.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <abi.h>
#include <syscall.h>

#define VICTIM 100
#define DIR_PATH "/tmp/fdrace.d"
#define FILE_PATH "/tmp/fdrace.d/file"

static int g_borrowed;                  /* expect:borrowed */
static int g_fails;

static long sc3(long nr, long a, long b, long c) {
    long r;
    __asm__ volatile ("syscall" : "=a"(r) : "a"(nr), "D"(a), "S"(b), "d"(c) : "rcx", "r11", "memory");
    return r;
}

static void sleep_ms(long ms) {
    struct timespec ts = { ms / 1000, (ms % 1000) * 1000000 };
    nanosleep(&ts, NULL);
}

static int closer_rc;

/* Is another thread of this process asleep? /proc/self/threads has one line per thread, "tid state ticks name"; the thread that reads is running, so a sleeper
 * is the main thread, waiting in the kernel's window. */
static int other_thread_sleeps(void) {
    static char buf[512];                       /* not on the stack: a new thread's first stack page is the only one mapped, and a fault in another page would wait
                                                   for the address-space lock that the main thread holds while it sleeps in mmap's window */
    int fd = open("/proc/self/threads", O_RDONLY);
    if (fd < 0) return 0;
    long n = read(fd, buf, sizeof buf - 1);
    close(fd);
    if (n <= 0) return 0;
    buf[n] = 0;
    return strstr(buf, " S ") != NULL;
}

static volatile int g_calling;          /* the main thread is about to make the call */

/* The sibling: waits until the main thread is about to make its call, then until it is seen asleep inside the window (it wakes every millisecond to look, so it
 * is not always seen; after 100 ms it is in there anyway), then closes the descriptor under it. A host that stalls the guest between the two threads' steps
 * cannot make it close before the lookup. */
static void *closer(void *arg) {
    (void)arg;
    for (int i = 0; i < 2000 && !g_calling; i++) sleep_ms(1);
    sleep_ms(10);
    for (int i = 0; i < 50 && !other_thread_sleeps(); i++) sleep_ms(2);
    closer_rc = close(VICTIM) == 0 ? 0 : errno;
    return NULL;
}

/* Puts a fresh open of path at descriptor VICTIM. */
static int victim(const char *path, int flags) {
    int fd = open(path, flags);
    if (fd < 0) { printf("  FAIL: open %s: errno %d\n", path, errno); g_fails++; return -1; }
    if (dup2(fd, VICTIM) != VICTIM) { printf("  FAIL: dup2: errno %d\n", errno); g_fails++; close(fd); return -1; }
    close(fd);
    return 0;
}

typedef long (*Call)(void);

static long c_lseek(void) { long r = lseek(VICTIM, 5, SEEK_SET); return r < 0 ? -errno : r; }
static long c_fstat(void) { struct stat st; return fstat(VICTIM, &st) < 0 ? -errno : (long)st.st_size; }
static long c_readdir(void) { struct gdirent de[4]; long r = sc3(SYS_readdir, VICTIM, (long)de, 4); return r; }
static long c_ftruncate(void) { return ftruncate(VICTIM, 1000) < 0 ? -errno : 0; }
static long c_ioctl(void) { int n = 0; return ioctl(VICTIM, FIONREAD, &n) < 0 ? -errno : n; }
static long c_mmap(void) {
    unsigned char *p = mmap(NULL, 4096, PROT_READ, MAP_PRIVATE, VICTIM, 0);
    if (p == MAP_FAILED) return -errno;
    long v = p[0] == 'f' && p[4095] == 'z' ? 1 : -1000;          /* the file's first and last byte */
    munmap(p, 4096);
    return v;
}
static long c_read(void) { char b[8]; long r = read(VICTIM, b, sizeof b); return r < 0 ? -errno : r; }
static long c_write(void) { long r = write(VICTIM, "abc", 3); return r < 0 ? -errno : r; }
static long c_fcntl(void) { long r = fcntl(VICTIM, F_GETFL); return r < 0 ? -errno : (r & O_ACCMODE); }
static long c_dup(void) { long r = dup(VICTIM); if (r >= 0) { close((int)r); return 1; } return -errno; }

/* lseek, fstat, readdir, ftruncate, ioctl and mmap were changed in the third round; read, write, fcntl and dup held references already (the controls). */
static const struct { const char *name; Call call; const char *path; int flags; long want; } g_cases[] = {
    { "lseek", c_lseek, FILE_PATH, O_RDONLY, 5 },
    { "fstat", c_fstat, FILE_PATH, O_RDONLY, 4096 },
    { "readdir", c_readdir, DIR_PATH, O_RDONLY | O_DIRECTORY, 4 },
    { "ftruncate", c_ftruncate, FILE_PATH, O_RDWR, 0 },
    { "ioctl", c_ioctl, FILE_PATH, O_RDONLY, -ENOTTY },
    { "mmap", c_mmap, FILE_PATH, O_RDONLY, 1 },
    { "read", c_read, FILE_PATH, O_RDONLY, 8 },
    { "write", c_write, FILE_PATH, O_WRONLY, 3 },
    { "fcntl", c_fcntl, FILE_PATH, O_RDWR, O_RDWR },
    { "dup", c_dup, FILE_PATH, O_RDONLY, 1 },
};

/* The file is 4096 bytes long, starts with 'f' and ends with 'z'; ftruncate cuts it, so it is made again before each case. The directory has the file and three more. */
static void prepare(void) {
    mkdir(DIR_PATH, 0755);
    int fd = open(FILE_PATH, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    static char buf[4096];
    memset(buf, 'x', sizeof buf);
    buf[0] = 'f';
    buf[4095] = 'z';
    if (fd < 0 || write(fd, buf, sizeof buf) != (long)sizeof buf) { printf("  FAIL: cannot make %s\n", FILE_PATH); g_fails++; }
    if (fd >= 0) close(fd);
    for (int i = 0; i < 3; i++) {
        char p[64];
        snprintf(p, sizeof p, DIR_PATH "/more%d", i);
        int f = open(p, O_WRONLY | O_CREAT, 0644);
        if (f >= 0) close(f);
    }
}

static void config(int argc, char **argv) {
    for (int i = 1; i + 1 < argc; i++)
        if (!strcmp(argv[i], "--config") && strstr(argv[i + 1], "expect:borrowed")) g_borrowed = 1;
}

int main(int argc, char **argv) {
    config(argc, argv);
    printf("fdrace: descriptor references begin (%s)\n", g_borrowed ? "control: the kernel borrows, every File must be found freed" : "every call must hold its File");
    fflush(stdout);
    int n = (int)(sizeof g_cases / sizeof g_cases[0]);
    for (int i = 0; i < n; i++) {
        prepare();
        if (victim(g_cases[i].path, g_cases[i].flags)) continue;
        long plain = g_cases[i].call();                         /* the answer without a sibling: one thread, no window */
        if (victim(g_cases[i].path, g_cases[i].flags)) continue;
        if (!strcmp(g_cases[i].name, "ftruncate")) prepare();   /* the plain call cut the file */
        printf("fdrace: %s on descriptor %d while another thread closes it\n", g_cases[i].name, VICTIM);
        fflush(stdout);
        pthread_t t;
        closer_rc = -1;
        g_calling = 0;
        if (pthread_create(&t, NULL, closer, NULL)) { printf("  FAIL: pthread_create\n"); g_fails++; continue; }
        g_calling = 1;
        long got = g_cases[i].call();                           /* the kernel's lookup waits in the window until the closer has closed the descriptor */
        pthread_join(t, NULL);
        long want = g_borrowed ? -EBADF : g_cases[i].want;
        int ok = got == want && (g_borrowed || plain == g_cases[i].want) && closer_rc == 0;
        if (ok && !g_borrowed && !strcmp(g_cases[i].name, "ftruncate")) {
            struct stat st;
            ok = stat(FILE_PATH, &st) == 0 && st.st_size == 1000;          /* the cut reached the file through the File the call held */
        }
        if (fcntl(VICTIM, F_GETFD) >= 0) { printf("  FAIL: descriptor %d is still open after the close\n", VICTIM); ok = 0; close(VICTIM); }
        printf("  %s: %s (answer %ld, wanted %ld; without the race %ld; the close: %d)\n", g_cases[i].name, ok ? "ok" : "FAIL", got, want, plain, closer_rc);
        fflush(stdout);
        if (!ok) g_fails++;
    }
    for (int i = 0; i < 3; i++) {
        char p[64];
        snprintf(p, sizeof p, DIR_PATH "/more%d", i);
        unlink(p);
    }
    unlink(FILE_PATH);
    rmdir(DIR_PATH);
    if (g_fails) printf("FDRACE FAIL (%d)\n", g_fails);
    else printf("FDRACE PASS\n");
    fflush(stdout);
    return g_fails ? 1 : 0;
}
