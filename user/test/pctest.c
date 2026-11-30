/* The page cache and the zero page from a native program (docs/PAGECACHE.md; tests/case_pagecache.py). Numbers go to stdout as "PCTEST name=value" lines.
 *     pctest file PATH       maps PATH privately, reads every page, maps it again and compares, writes a private copy and checks the file did not change
 *     pctest pressure EXTRA  takes all the free memory above the reserve plus EXTRA pages (written, so each is a page of its own) and lets go again: the EXTRA pages
 *                            must come from cached pages nobody maps (pagecache_shrink), not from the OOM killer
 *     pctest zero MIB        maps MIB MiB of fresh anonymous memory and reads every page: what that costs in free memory
 *     pctest hold PATH SECS  reads PATH through a mapping, unmaps it and keeps the file open for SECS seconds (its pages stay cached, mapped by nobody)
 * Each mode prints "PCTEST <mode> ok" when everything it checks held. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/wait.h>

#define PG 4096

/* "key: N" or "key N" in a /proc file; -1 when it is not there. */
static long procval(const char *file, const char *key) {
    int fd = open(file, O_RDONLY);
    if (fd < 0) return -1;
    static char buf[8192];
    ssize_t n = read(fd, buf, sizeof buf - 1);
    close(fd);
    if (n <= 0) return -1;
    buf[n] = 0;
    size_t kl = strlen(key);
    for (char *p = buf; p && *p; p = strchr(p, '\n') ? strchr(p, '\n') + 1 : NULL) {
        if (strncmp(p, key, kl)) continue;
        char *q = p + kl;
        if (*q == ':') q++;
        if (*q != ' ' && *q != '\t') continue;
        return strtol(q, NULL, 10);
    }
    return -1;
}

static long free_pages(void) { return procval("/proc/oom", "free_pages"); }

static int mode_file(const char *path) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) { printf("PCTEST file: cannot open %s\n", path); return 1; }
    off_t size = lseek(fd, 0, SEEK_END);
    if (size <= 0) { printf("PCTEST file: empty\n"); return 1; }
    size_t len = (size_t)size, pages = (len + PG - 1) / PG;
    long fills0 = procval("/proc/pagecache", "fills"), hits0 = procval("/proc/pagecache", "hits");
    unsigned long sum[2] = { 0, 0 };
    for (int round = 0; round < 2; round++) {
        unsigned char *m = mmap(NULL, len, PROT_READ, MAP_PRIVATE, fd, 0);
        if (m == MAP_FAILED) { printf("PCTEST file: mmap failed\n"); return 1; }
        for (size_t o = 0; o < len; o += 64) sum[round] = sum[round] * 31 + m[o];
        munmap(m, len);
    }
    long fills1 = procval("/proc/pagecache", "fills"), hits1 = procval("/proc/pagecache", "hits");
    unsigned char first = 0, back = 0;
    lseek(fd, 0, SEEK_SET);
    if (read(fd, &first, 1) != 1) return 1;
    unsigned char *w = mmap(NULL, PG, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0);
    if (w == MAP_FAILED) { printf("PCTEST file: writable private mapping failed\n"); return 1; }
    w[0] = (unsigned char)(first + 1);
    lseek(fd, 0, SEEK_SET);
    if (read(fd, &back, 1) != 1) return 1;
    int ok = sum[0] == sum[1] && back == first && w[0] == (unsigned char)(first + 1);
    munmap(w, PG);
    close(fd);
    printf("PCTEST file pages=%lu fills=%ld hits=%ld same_sum=%d file_unchanged=%d\n", (unsigned long)pages, fills1 - fills0, hits1 - hits0, sum[0] == sum[1],
           back == first);
    if (ok) printf("PCTEST file ok\n");
    return ok ? 0 : 1;
}

/* Reads every page of PATH through a private mapping, unmaps it and keeps the file open for SECONDS: the pages stay in the cache (nobody maps them) as long as the
 * file is in use (docs/PAGECACHE.md: the cache of a file on a disk lives with its vnode). */
static int mode_hold(const char *path, long seconds) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) { printf("PCTEST hold: cannot open %s\n", path); return 1; }
    off_t size = lseek(fd, 0, SEEK_END);
    unsigned char *m = size > 0 ? mmap(NULL, (size_t)size, PROT_READ, MAP_PRIVATE, fd, 0) : MAP_FAILED;
    if (m == MAP_FAILED) { printf("PCTEST hold: mmap failed\n"); return 1; }
    unsigned long sum = 0;
    for (off_t o = 0; o < size; o += PG) sum += m[o];
    munmap(m, (size_t)size);
    printf("PCTEST hold ready sum=%lu\n", sum);
    fflush(stdout);
    sleep((unsigned)seconds);
    close(fd);
    return 0;
}

static int mode_pressure(long extra) {
    long freep = free_pages(), reserve = procval("/proc/oom", "reserve_pages"), cached = procval("/proc/pagecache", "cached_pages");
    long shrunk0 = procval("/proc/pagecache", "shrunk");
    if (freep < 0 || reserve < 0) { printf("PCTEST pressure: no /proc/oom\n"); return 1; }
    long want = freep - reserve + extra - 64;                     /* the 64: page tables and the kernel's own small needs come from the reserve */
    printf("PCTEST pressure free=%ld reserve=%ld cached=%ld want=%ld\n", freep, reserve, cached, want);
    if (want <= 0) return 1;
    size_t n = (size_t)want * PG;
    unsigned char *m = mmap(NULL, n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (m == MAP_FAILED) { printf("PCTEST pressure: mmap failed\n"); return 1; }
    for (size_t o = 0; o < n; o += PG) m[o] = (unsigned char)(o >> 12);
    long shrunk1 = procval("/proc/pagecache", "shrunk");
    int ok = 1;
    for (size_t o = 0; o < n; o += PG) if (m[o] != (unsigned char)(o >> 12)) ok = 0;
    munmap(m, n);
    printf("PCTEST pressure shrunk=%ld cached_after=%ld\n", shrunk1 - shrunk0, procval("/proc/pagecache", "cached_pages"));
    if (ok) printf("PCTEST pressure ok\n");
    return ok ? 0 : 1;
}

static int mode_zero(long mib) {
    size_t n = (size_t)mib << 20;
    long f0 = free_pages();
    unsigned char *m = mmap(NULL, n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (m == MAP_FAILED) { printf("PCTEST zero: mmap failed\n"); return 1; }
    unsigned long sum = 0;
    for (size_t o = 0; o < n; o += PG) sum += ((volatile unsigned char *)m)[o];
    long f1 = free_pages();
    m[PG] = 5;
    int ok = sum == 0 && m[PG] == 5 && m[0] == 0 && m[2 * PG] == 0;
    munmap(m, n);
    printf("PCTEST zero mib=%ld cost_kb=%ld sum=%lu\n", mib, (f0 - f1) * 4, sum);
    if (ok) printf("PCTEST zero ok\n");
    return ok ? 0 : 1;
}

/* ETXTBSY from the native personality (docs/PAGECACHE.md): a copy of this program at /tmp/pctest.busy is run while it is open for writing (refused), then runs (pctest
 * hold on itself), and meanwhile cannot be opened for writing or truncated; unlink and rename stay allowed; after it ends the file is an ordinary one again. */
static int err_of(int rc) { return rc < 0 ? errno : 0; }
static int open_err(const char *path, int flags) {
    int fd = open(path, flags);
    if (fd >= 0) { close(fd); return 0; }
    return errno;
}
static int copy_self(const char *self, const char *to) {
    int in = open(self, O_RDONLY), out = open(to, O_WRONLY | O_CREAT | O_TRUNC, 0755);
    static char buf[16384];
    ssize_t n;
    if (in < 0 || out < 0) return -1;
    while ((n = read(in, buf, sizeof buf)) > 0)
        if (write(out, buf, (size_t)n) != n) return -1;
    close(in);
    close(out);
    return 0;
}
static int spawn_status(const char *path, char *const args[]) {      /* the exit status, or 100 + errno when the execve failed */
    pid_t pid = fork();
    if (pid == 0) { execv(path, args); _exit(100 + errno); }
    int st = 0;
    waitpid(pid, &st, 0);
    return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

static int mode_txtbsy(const char *self) {
    const char *busy = "/tmp/pctest.busy", *spare = "/tmp/pctest.spare";
    unlink(busy);
    if (copy_self(self, busy)) { printf("PCTEST txtbsy: cannot copy %s\n", self); return 1; }
    char *zero[] = { (char *)busy, "zero", "1", NULL };
    int w = open(busy, O_WRONLY);
    int exec_while_open = spawn_status(busy, zero);                  /* 100 + ETXTBSY */
    close(w);
    int exec_after = spawn_status(busy, zero);                       /* 0 */
    pid_t pid = fork();
    if (pid == 0) { char *hold[] = { (char *)busy, "hold", (char *)busy, "30", NULL }; execv(busy, hold); _exit(100 + errno); }
    sleep(1);                                                        /* it runs (and holds its own file) */
    int wr = open_err(busy, O_WRONLY), rdwr = open_err(busy, O_RDWR), trunc = open_err(busy, O_RDONLY | O_TRUNC), rd = open_err(busy, O_RDONLY);
    int tr = err_of(truncate(busy, 0));
    int fd = open(spare, O_WRONLY | O_CREAT | O_TRUNC, 0755);
    if (fd >= 0) { if (write(fd, "x", 1) != 1) {} close(fd); }
    int ren = err_of(rename(spare, busy));                           /* allowed: the running copy keeps its file */
    int wr_new = open_err(busy, O_WRONLY);
    kill(pid, SIGKILL);
    waitpid(pid, NULL, 0);
    copy_self(self, busy);
    int un = 0;
    pid = fork();
    if (pid == 0) { char *hold[] = { (char *)busy, "hold", (char *)busy, "30", NULL }; execv(busy, hold); _exit(100 + errno); }
    sleep(1);
    un = err_of(unlink(busy));
    kill(pid, SIGKILL);
    waitpid(pid, NULL, 0);
    copy_self(self, busy);
    int wr_after = open_err(busy, O_WRONLY);
    unlink(busy);
    printf("PCTEST txtbsy exec_while_open=%d exec_after=%d open_wronly=%d open_rdwr=%d open_trunc=%d open_rdonly=%d truncate=%d rename=%d open_renamed=%d unlink=%d "
           "open_after=%d\n", exec_while_open - 100, exec_after, wr, rdwr, trunc, rd, tr, ren, wr_new, un, wr_after);
    int ok = exec_while_open == 100 + ETXTBSY && exec_after == 0 && wr == ETXTBSY && rdwr == ETXTBSY && trunc == ETXTBSY && rd == 0 && tr == ETXTBSY && ren == 0 &&
             wr_new == 0 && un == 0 && wr_after == 0;
    if (ok) printf("PCTEST txtbsy ok\n");
    return ok ? 0 : 1;
}

int main(int argc, char **argv) {
    if (argc >= 2 && !strcmp(argv[1], "txtbsy")) return mode_txtbsy(argv[0]);
    if (argc >= 3 && !strcmp(argv[1], "file")) return mode_file(argv[2]);
    if (argc >= 3 && !strcmp(argv[1], "pressure")) return mode_pressure(strtol(argv[2], NULL, 10));
    if (argc >= 4 && !strcmp(argv[1], "hold")) return mode_hold(argv[2], strtol(argv[3], NULL, 10));
    if (argc >= 3 && !strcmp(argv[1], "zero")) return mode_zero(strtol(argv[2], NULL, 10));
    fprintf(stderr, "usage: pctest file PATH | pressure EXTRA | zero MIB\n");
    return 2;
}
