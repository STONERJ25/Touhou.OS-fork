/* What a fork shares and what it does not, for the calls that change mappings afterwards (docs/COW.md, "Tests"): MAP_SHARED|MAP_ANONYMOUS memory is one memory
 * for parent, child and grandchild; mremap (grow by moving), mprotect (read-only, then writable again) and munmap of the middle of a range act on the caller's
 * copy only while the pages are still shared; a futex word in shared memory wakes a waiter in the other process, a word in private memory does not.
 * Written from fork(2), mmap(2), mremap(2), mprotect(2) and futex(2); every wait is bounded or has its partner guaranteed. Only facts the manual pages promise
 * are printed, so the output of a real Linux is the specification (tools/linux-oracle.py). */
#define _GNU_SOURCE
#include <errno.h>
#include <linux/futex.h>
#include <setjmp.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define PG 4096

static void fact(const char *what, long v) { printf("%s: %ld\n", what, v); fflush(stdout); }
static long reap(pid_t pid) {                               /* the exit status, or 1000 + the signal */
    int st = 0;
    if (waitpid(pid, &st, 0) != pid) return -1;
    return WIFEXITED(st) ? WEXITSTATUS(st) : 1000 + WTERMSIG(st);
}
static void nap(long ms) { struct timespec t = { ms / 1000, (ms % 1000) * 1000000L }; nanosleep(&t, NULL); }
static char *anon(size_t pages, int flags) {
    char *p = mmap(NULL, pages * PG, PROT_READ | PROT_WRITE, flags | MAP_ANONYMOUS, -1, 0);
    return p == MAP_FAILED ? NULL : p;
}

static sigjmp_buf fault_jmp;
static void on_segv(int sig) { (void)sig; siglongjmp(fault_jmp, 1); }
static int write_faults(volatile char *p, char c) {         /* 1 when storing c at p raises SIGSEGV */
    if (sigsetjmp(fault_jmp, 1)) return 1;
    *p = c;
    return 0;
}
static int read_faults(volatile char *p) {
    if (sigsetjmp(fault_jmp, 1)) return 1;
    char c = *p;
    (void)c;
    return 0;
}
static int holds(const char *p, size_t n, char c) {
    for (size_t i = 0; i < n; i++) if (p[i] != c) return 0;
    return 1;
}

/* MAP_SHARED|MAP_ANONYMOUS: writes cross the fork in both directions, and reach a grandchild */
static void shared_anon(void) {
    char *s = anon(2, MAP_SHARED);
    int to_child[2], to_parent[2];
    char b;
    if (!s || pipe(to_child) || pipe(to_parent)) { fact("shared setup", -1); return; }
    s[0] = 'p';
    pid_t pid = fork();
    if (pid == 0) {
        int ok = s[0] == 'p';
        s[0] = 'c';                                         /* the parent must see this */
        s[PG] = 'd';                                        /* a page nobody had touched before the fork */
        write(to_parent[1], "x", 1);
        read(to_child[0], &b, 1);
        ok = ok && s[1] == 'P';                             /* the parent's answer */
        pid_t g = fork();
        if (g == 0) { s[2] = 'g'; _exit(s[1] == 'P' ? 0 : 1); }
        ok = ok && reap(g) == 0 && s[2] == 'g';
        _exit(ok ? 21 : 1);
    }
    read(to_parent[0], &b, 1);
    fact("shared: parent sees the child's write", s[0] == 'c');
    fact("shared: parent sees the child's first touch", s[PG] == 'd');
    s[1] = 'P';
    write(to_child[1], "x", 1);
    fact("shared: child status", reap(pid));
    fact("shared: parent sees the grandchild's write", s[2] == 'g');
    close(to_child[0]); close(to_child[1]); close(to_parent[0]); close(to_parent[1]);
    munmap(s, 2 * PG);
}

/* mremap of four pages that cannot grow in place (the fifth page of the same mapping follows them): the mapping moves with its contents, in the child while
 * the pages are shared with the parent, and then in the parent */
static long remap_grow(char *m, char fill, char mark) {
    char *n = mremap(m, 4 * PG, 8 * PG, MREMAP_MAYMOVE);
    if (n == MAP_FAILED) return -1;
    long r = 0;
    if (n != m) r |= 1;
    if (holds(n, 4 * PG, fill)) r |= 2;
    if (holds(n + 4 * PG, 4 * PG, 0)) r |= 4;
    memset(n, mark, 8 * PG);
    if (holds(n, 8 * PG, mark)) r |= 8;
    if (m[4 * PG] == 'k') r |= 16;                          /* the page that was in the way stays */
    if (n != m && read_faults(m)) r |= 32;                  /* the old place is gone */
    return r;
}
static void remap(void) {
    char *m = anon(5, MAP_PRIVATE), *q = anon(4, MAP_PRIVATE);
    if (!m || !q) { fact("mremap setup", -1); return; }
    memset(m, 'a', 4 * PG);
    m[4 * PG] = 'k';
    memset(q, 'q', 4 * PG);
    pid_t pid = fork();
    if (pid == 0) {
        long r = remap_grow(m, 'a', 'b');
        char *t = mremap(q, 4 * PG, PG, 0);                 /* shrinking in place */
        _exit((int)r + (t == q && q[0] == 'q' && read_faults(q + PG) ? 64 : 0));
    }
    fact("mremap: child (moved 1, contents 2, zero tail 4, writable 8, neighbour 16, old gone 32, shrink 64)", reap(pid));
    fact("mremap: parent's pages untouched by the child", holds(m, 4 * PG, 'a') && holds(q, 4 * PG, 'q'));
    pid = fork();                                           /* now the parent moves while a child still shares the pages */
    if (pid == 0) { nap(150); _exit(holds(m, 4 * PG, 'a') && m[4 * PG] == 'k' ? 22 : 1); }
    fact("mremap: parent", remap_grow(m, 'a', 'c'));
    fact("mremap: child that kept the old pages", reap(pid));
}

/* mprotect: read-only then writable again, on a page shared by the fork */
static long protect_cycle(char *p, char old, char new) {
    long r = 0;
    if (mprotect(p, PG, PROT_READ) == 0) r |= 1;
    if (write_faults(p, 'x')) r |= 2;
    if (*p == old) r |= 4;
    if (mprotect(p, PG, PROT_READ | PROT_WRITE) == 0) r |= 8;
    if (!write_faults(p, new) && *p == new) r |= 16;
    return r;
}
static void protect(void) {
    char *p = anon(1, MAP_PRIVATE);
    if (!p) { fact("mprotect setup", -1); return; }
    *p = 'A';
    pid_t pid = fork();
    if (pid == 0) _exit((int)protect_cycle(p, 'A', 'B'));
    fact("mprotect: child (ro 1, write faults 2, value kept 4, rw 8, write lands 16)", reap(pid));
    fact("mprotect: parent still reads its own byte", *p == 'A');
    pid = fork();
    if (pid == 0) { nap(150); _exit(*p == 'A' ? 23 : 1); }
    fact("mprotect: parent", protect_cycle(p, 'A', 'C'));
    fact("mprotect: child that kept the old page", reap(pid));
    mprotect(p, PG, PROT_NONE);                             /* PROT_NONE across a fork: the child inherits the protection, and the byte when it is lifted */
    pid = fork();
    if (pid == 0) {
        int f = read_faults(p);
        mprotect(p, PG, PROT_READ);
        _exit(f && *p == 'C' ? 24 : 1);
    }
    fact("mprotect: PROT_NONE inherited", reap(pid));
    munmap(p, PG);
}

/* munmap of the middle of a range that the fork shares */
static void unmap_middle(void) {
    char *m = anon(6, MAP_PRIVATE);
    if (!m) { fact("munmap setup", -1); return; }
    memset(m, 'm', 6 * PG);
    pid_t pid = fork();
    if (pid == 0) {
        long r = 0;
        if (munmap(m + 2 * PG, 2 * PG) == 0) r |= 1;
        if (holds(m, 2 * PG, 'm') && holds(m + 4 * PG, 2 * PG, 'm')) r |= 2;
        if (read_faults(m + 2 * PG) && read_faults(m + 3 * PG)) r |= 4;
        memset(m, 'n', 2 * PG);
        memset(m + 4 * PG, 'n', 2 * PG);
        if (holds(m + 4 * PG, 2 * PG, 'n')) r |= 8;
        _exit((int)r);
    }
    fact("munmap: child (unmapped 1, sides kept 2, middle faults 4, sides writable 8)", reap(pid));
    fact("munmap: parent keeps all six pages", holds(m, 6 * PG, 'm'));
    munmap(m, 6 * PG);
}

/* futex(2) by hand: a word in shared memory is one futex for both processes; a word in private memory is two */
static long futex(int *w, int op, int val, const struct timespec *t) { return syscall(SYS_futex, w, op, val, t, NULL, 0); }
static void futex_across(void) {
    int *sh = (int *)anon(1, MAP_SHARED), *pr = (int *)anon(1, MAP_PRIVATE);
    if (!sh || !pr) { fact("futex setup", -1); return; }
    *sh = 0;
    *pr = 0;                                                /* touched before the fork: the page is shared copy-on-write afterwards */
    pid_t pid = fork();
    if (pid == 0) {
        while (*sh == 0) futex(sh, FUTEX_WAIT, 0, NULL);
        _exit(*sh == 5 ? 25 : 1);
    }
    nap(100);                                               /* let the child reach its wait (it works without, the loop below covers a late child) */
    *sh = 5;
    int st = 0, woke = 0;
    for (int i = 0; i < 200; i++) {
        if (futex(sh, FUTEX_WAKE, 1, NULL) == 1) woke = 1;
        if (waitpid(pid, &st, WNOHANG) == pid) break;
        nap(10);
        if (i == 199) { kill(pid, SIGKILL); waitpid(pid, &st, 0); }
    }
    fact("futex shared: the child was woken at most once", woke <= 1);
    fact("futex shared: child status", WIFEXITED(st) ? WEXITSTATUS(st) : 1000 + WTERMSIG(st));

    int go[2];
    char b;
    if (pipe(go)) { fact("futex pipe", -1); return; }
    pid = fork();
    if (pid == 0) {
        struct timespec t = { 0, 400 * 1000000L };
        write(go[1], "x", 1);
        long r = futex(pr, FUTEX_WAIT, 0, &t);              /* nobody in this process wakes it: the parent's wake is for the parent's page */
        _exit(r == -1 && errno == ETIMEDOUT ? 26 : 1);
    }
    read(go[0], &b, 1);
    nap(100);
    fact("futex private: parent's wake finds no waiter", futex(pr, FUTEX_WAKE, 8, NULL));
    fact("futex private: child timed out", reap(pid));
    *pr = 1;                                                /* the parent's write changes nothing for a child that waits on the old value */
    pid = fork();
    if (pid == 0) _exit(futex(pr, FUTEX_WAIT, 0, NULL) == -1 && errno == EAGAIN ? 27 : 1);
    fact("futex private: value inherited", reap(pid));
    close(go[0]); close(go[1]);
}

int main(void) {
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_segv;
    sigaction(SIGSEGV, &sa, NULL);
    shared_anon();
    remap();
    protect();
    unmap_middle();
    futex_across();
    printf("done\n");
    return 0;
}
