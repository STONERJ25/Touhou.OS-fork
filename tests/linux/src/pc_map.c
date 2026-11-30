/* The page cache (docs/PAGECACHE.md): what a private file mapping shows when the file changes under it (write(), a MAP_SHARED writer, a truncation), what a write to
 * it changes for the file, another mapping and a forked child, that a program's initialized data comes from the file for every process that runs it, that fork,
 * exec and munmap in a loop leave nothing behind, and that fresh anonymous memory reads as zeros. Written from mmap(2), fork(2), execve(2), ftruncate(2); what a real
 * Linux prints for it is tests/linux/golden/pc_map.txt.
 *     pc_map          the facts (compared with a real Linux)
 *     pc_map child    exits with 7 when its initialized data is what the file says (what the children exec)
 * With PC_STATS=1 in the environment it also prints "PCSTAT name=value" lines (free memory around a read of fresh memory: numbers, not compared). */
#define _GNU_SOURCE
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#define PG 4096
static const char *path = "/tmp/pc_map.dat";
static int initialized = 42;                    /* .data: every process that runs this file starts with 42 */

static void fact(const char *what, long v) { printf("%s: %ld\n", what, v); fflush(stdout); }
static void factc(const char *what, char c) { printf("%s: %c\n", what, c ? c : '0'); fflush(stdout); }
static long reap(pid_t pid) {
    int st = 0;
    if (waitpid(pid, &st, 0) != pid) return -1;
    return WIFEXITED(st) ? WEXITSTATUS(st) : 1000 + WTERMSIG(st);
}
static char at(int fd, off_t off) { char c = 0; return pread(fd, &c, 1, off) == 1 ? c : '?'; }
static long memfree_kb(void) {
    FILE *f = fopen("/proc/meminfo", "r");
    char line[128];
    long v = -1;
    while (f && fgets(line, sizeof line, f))
        if (!strncmp(line, "MemFree:", 8)) { v = strtol(line + 8, NULL, 10); break; }
    if (f) fclose(f);
    return v;
}

static int make_file(void) {
    unlink(path);
    int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);
    char buf[PG];
    if (fd < 0) return -1;
    memset(buf, 'A', PG);
    if (write(fd, buf, PG) != PG) return -1;
    memset(buf, 'B', PG);
    if (write(fd, buf, PG) != PG) return -1;
    memset(buf, 'C', 100);
    if (write(fd, buf, 100) != 100) return -1;  /* 8292 bytes: two whole pages and the start of a third */
    return fd;
}

int main(int argc, char **argv) {
    char *self = argv[0], *args[] = { self, "child", NULL };
    if (argc > 1 && !strcmp(argv[1], "child")) return initialized == 42 ? 7 : 8;
    int stats = getenv("PC_STATS") != NULL;
    int fd = make_file();
    fact("file made", fd >= 0);
    if (fd < 0) return 1;

    /* a private mapping, then write() under it */
    char *a = mmap(NULL, 3 * PG, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0);
    fact("private mapping", a != MAP_FAILED);
    if (a == MAP_FAILED) return 1;
    factc("a[0] before any write", a[0]);
    fact("a[8292] (after the end, in the last page) is 0", a[2 * PG + 100] == 0);
    factc("a[8192]", a[2 * PG]);
    pwrite(fd, "X", 1, 0);
    pwrite(fd, "Y", 1, PG);
    factc("a[0] after write() to the file (page read before)", a[0]);
    factc("a[4096] after write() to the file (page not touched before)", a[PG]);
    char *b = mmap(NULL, 2 * PG, PROT_READ, MAP_PRIVATE, fd, 0);
    factc("b[0] (a mapping made after the write)", b[0]);
    factc("b[4096]", b[PG]);

    /* a write to the private mapping is seen by nobody else */
    a[0] = 'P';
    factc("a[0] after the mapping's own write", a[0]);
    factc("the file at 0 after the mapping's write", at(fd, 0));
    factc("b[0] after a's write", b[0]);
    fflush(stdout);
    pid_t pid = fork();
    if (pid == 0) {
        char *c = mmap(NULL, PG, PROT_READ, MAP_PRIVATE, fd, 0);
        factc("child: a[0] (the parent's write before the fork)", a[0]);
        factc("child: a new mapping of the file at 0", c == MAP_FAILED ? '?' : c[0]);
        a[PG] = 'Q';
        factc("child: a[4096] after its own write", a[PG]);
        _exit(0);
    }
    fact("child status", reap(pid));
    factc("parent: a[4096] after the child wrote its copy", a[PG]);
    factc("the file at 4096 after the child's write", at(fd, PG));
    pwrite(fd, "Z", 1, 0);
    factc("a[0] after another write() (the page is the mapping's own now)", a[0]);
    factc("b[0] after another write() (still the file's page)", b[0]);

    /* a MAP_SHARED writer and a private reader of the same page */
    char *s = mmap(NULL, PG, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    fact("shared mapping", s != MAP_FAILED);
    if (s == MAP_FAILED) return 1;
    s[1] = 'S';
    factc("b[1] after a MAP_SHARED write", b[1]);
    factc("the file at 1 after the MAP_SHARED write", at(fd, 1));
    factc("a[1] (the page a wrote before)", a[1]);

    /* a truncation: the rest of the last page reads as zeros */
    fact("ftruncate to 4106", ftruncate(fd, PG + 10) == 0);
    factc("b[4096] after the truncation", b[PG]);
    fact("b[4116] (after the new end) is 0", b[PG + 20] == 0);
    fact("a[4116] (after the new end) is 0", a[PG + 20] == 0);
    munmap(s, PG);
    munmap(b, 2 * PG);
    munmap(a, 3 * PG);
    close(fd);

    /* the program's initialized data comes from the file in every process that runs it */
    initialized = 43;
    fflush(stdout);
    pid = fork();
    if (pid == 0) { execv(self, args); _exit(99); }
    fact("an exec of this program after the parent changed its data: status", reap(pid));
    fact("the parent keeps its own value", initialized);

    /* map, fork, exec and unmap 200 times (the free memory around it is checked by the test) */
    long bad = 0;
    for (int i = 0; i < 200; i++) {
        fd = make_file();
        char *m = fd < 0 ? MAP_FAILED : mmap(NULL, 3 * PG, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0);
        if (m == MAP_FAILED) { bad++; if (fd >= 0) close(fd); continue; }
        volatile char sum = m[0] + m[PG] + m[2 * PG];
        (void)sum;
        m[PG] = 'w';
        pid = fork();
        if (pid == 0) { execv(self, args); _exit(99); }
        if (m[0] != 'A' || m[PG] != 'w') bad++;
        munmap(m, 3 * PG);
        close(fd);
        if (reap(pid) != 7) bad++;
    }
    fact("200 rounds of map, fork, exec and unmap: failures", bad);
    unlink(path);

    /* fresh anonymous memory: a read of every page sees zeros, a write is the writer's */
    size_t n = 64UL << 20;
    long free0 = memfree_kb();
    unsigned char *z = mmap(NULL, n, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    fact("64 MiB anonymous mapping", z != MAP_FAILED);
    if (z == MAP_FAILED) return 1;
    unsigned long total = 0;
    for (size_t o = 0; o < n; o += PG) total += ((volatile unsigned char *)z)[o];
    long free1 = memfree_kb();
    fact("a read of every page of it: the sum", (long)total);
    z[PG * 5] = 9;
    fact("a write to one page, read back", z[PG * 5]);
    fact("its neighbours are still 0", z[PG * 4] + z[PG * 6]);
    pid = fork();
    if (pid == 0) { z[PG * 6] = 4; _exit(z[PG * 5] + z[PG * 6] + z[PG * 7]); }
    fact("a child's writes and reads: status", reap(pid));
    fact("the parent's page after the child's write", z[PG * 6]);
    if (stats) printf("PCSTAT zero_scan_kb=%ld\n", free0 - free1);
    munmap(z, n);
    fact("done", 1);
    return 0;
}
