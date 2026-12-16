/* smpstress: what a second processor that runs user processes must keep true (SMP phase C, docs/SMP.md; run by tests/case_smp.py from
 * /ScarletDevilMansion/lib/kernel-tests/smpstress).
 *
 *   smpstress calibrate MS       the iterations of the busy loop that take MS milliseconds alone: "calibrate: N iterations in M ms"
 *   smpstress busy N             N iterations of it: "busy: N iterations in M ms" (two at once end in about the time of one when both processors work)
 *   smpstress tlb MODE ROUNDS    MODE unmap, protect or write: a thread reads (write: writes) a page in a loop while the main thread unmaps it or takes the right
 *                                away; the thread must get SIGSEGV at once (within 10 ms), not go on through a stale TLB entry. One child process per round; a line
 *                                "tlb MODE: round R: SIGSEGV after U us (concurrent C)" each, or "... no SIGSEGV within 2 s"
 *   smpstress cow ROUNDS         a thread writes a counter page in a loop while the main thread forks: the child must see one value that never changes
 *                                (the parent's entries became read-only on the writer's processor too); "cow: round R: one value" or "... changed"
 *   smpstress stress SECONDS     threads on futexes (a mutex and a condition variable), pipes, fork/exec/wait, mmap/munmap/mprotect and writes to copy-on-write
 *                                pages, every result checked by a checksum; "smpstress: ..." with the counts, then SMPSTRESS PASS or SMPSTRESS FAIL
 *   smpstress forklock SECONDS   four threads take and give back one mutex in a loop while a fifth forks (each child exits at once): a thread that waits
 *                                for the mutex while a sibling forks must still be woken (the futex's page must not become shared between its look and the
 *                                parent's entry: uvm_clone). A thread that makes no progress for 5 s is a lost wake-up: "FORKLOCK STALL", exit 1
 *   smpstress child SEED         (stress's exec) prints nothing, exits with a checksum of SEED's stream
 *
 * Exit status 0 when every check held. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <signal.h>
#include <pthread.h>
#include <time.h>
#include <sys/mman.h>
#include <sys/wait.h>

#define PG 4096UL
#define SELF "/ScarletDevilMansion/lib/kernel-tests/smpstress"

static long long now_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
}

/* ---- busy ---- */

static volatile unsigned long g_sink;

static void spin(unsigned long n) {
    unsigned long x = 88172645463325252UL;
    for (unsigned long i = 0; i < n; i++) {
        x ^= x << 13;
        x ^= x >> 7;
        x ^= x << 17;
    }
    g_sink = x;
}

static int do_calibrate(long ms) {
    unsigned long n = 100000;
    long long t;
    for (;;) {
        long long t0 = now_us();
        spin(n);
        t = now_us() - t0;
        if (t >= 50000) break;
        n *= 2;
    }
    unsigned long want = (unsigned long)((double)n * (double)ms * 1000.0 / (double)t);
    long long t0 = now_us();
    spin(want);
    printf("calibrate: %lu iterations in %lld ms\n", want, (now_us() - t0) / 1000);
    return 0;
}

static int do_busy(unsigned long n) {
    long long t0 = now_us();
    spin(n);
    printf("busy: %lu iterations in %lld ms\n", n, (now_us() - t0) / 1000);
    return 0;
}

/* ---- tlb ---- */

static volatile unsigned long g_reads;
static volatile int *g_page;
static volatile long long g_before;
static int g_round, g_concurrent;
static const char *g_mode;

static void segv(int sig) {
    (void)sig;
    long long d = now_us() - g_before;
    char b[160];
    int n = snprintf(b, sizeof b, "tlb %s: round %d: SIGSEGV after %lld us (concurrent %d)\n", g_mode, g_round, d, g_concurrent);
    write(1, b, (size_t)n);
    _exit(d <= 10000 ? 0 : 2);
}

static void *reader(void *arg) {
    int writes = arg != NULL;
    for (;;) {
        if (writes) g_page[1] = (int)g_reads;
        else (void)g_page[0];
        g_reads++;
    }
    return NULL;
}

/* Has the reader moved on while this thread ran without a break? Then the two run on two processors at once. */
static int concurrent(void) {
    for (int tries = 0; tries < 50; tries++) {
        unsigned long r0 = g_reads;
        long long t0 = now_us();
        while (now_us() - t0 < 2000) {}
        if (g_reads != r0) return 1;
        sched_yield();
    }
    return 0;
}

static int tlb_round(const char *mode, int round) {
    g_mode = mode;
    g_round = round;
    int *p = mmap(NULL, PG, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) { printf("tlb %s: round %d: mmap failed\n", mode, round); return 1; }
    p[0] = 42;
    g_page = p;
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = segv;
    sa.sa_flags = SA_NATIVE_FAULTS;                             /* a native program takes its own faults only when it says so (kernel/sys/signal.c) */
    sigaction(SIGSEGV, &sa, NULL);
    pthread_t t;
    if (pthread_create(&t, NULL, reader, !strcmp(mode, "write") ? (void *)1 : NULL)) { printf("tlb %s: round %d: no thread\n", mode, round); return 1; }
    while (g_reads < 1000) sched_yield();
    g_concurrent = concurrent();
    g_before = now_us();
    int rc = !strcmp(mode, "unmap") ? munmap(p, PG) : mprotect(p, PG, !strcmp(mode, "write") ? PROT_READ : PROT_NONE);
    if (rc) { printf("tlb %s: round %d: the call failed\n", mode, round); return 1; }
    long long t0 = now_us();
    while (now_us() - t0 < 2000000) sched_yield();
    printf("tlb %s: round %d: no SIGSEGV within 2 s (%lu reads after the call; concurrent %d)\n", mode, round, g_reads, g_concurrent);
    return 3;
}

static int do_tlb(const char *mode, int rounds) {
    int bad = 0;
    for (int r = 0; r < rounds; r++) {
        fflush(stdout);
        pid_t pid = fork();
        if (pid == 0) _exit(tlb_round(mode, r));
        int st = 0;
        waitpid(pid, &st, 0);
        if (!WIFEXITED(st) || WEXITSTATUS(st)) { bad++; printf("tlb %s: round %d: FAILED (status %#x)\n", mode, r, st); }
    }
    printf("tlb %s: %d of %d rounds %s\n", mode, rounds - bad, rounds, bad ? "FAILED" : "ok");
    return bad != 0;
}

/* ---- cow ---- */

static volatile unsigned long *g_counter;
static volatile int g_stop;

static void *writer(void *arg) {
    (void)arg;
    while (!g_stop) (*g_counter)++;
    return NULL;
}

static int do_cow(int rounds) {
    int bad = 0;
    for (int r = 0; r < rounds; r++) {
        unsigned long *page = mmap(NULL, PG, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (page == MAP_FAILED) { printf("cow: mmap failed\n"); return 1; }
        g_counter = page;
        *g_counter = 0;
        g_stop = 0;
        g_reads = 0;
        pthread_t t;
        if (pthread_create(&t, NULL, writer, NULL)) { printf("cow: no thread\n"); return 1; }
        while (*g_counter < 1000) sched_yield();
        fflush(stdout);
        pid_t pid = fork();
        if (pid == 0) {
            unsigned long v = *g_counter;
            long long t0 = now_us();
            unsigned long reads = 0;
            while (now_us() - t0 < 20000) {
                for (int i = 0; i < 1000; i++, reads++)
                    if (*g_counter != v) {
                        printf("cow: round %d: the child saw the counter change from %lu to %lu\n", r, v, *g_counter);
                        _exit(1);
                    }
            }
            _exit(0);
        }
        int st = 0;
        waitpid(pid, &st, 0);
        g_stop = 1;
        pthread_join(t, NULL);
        unsigned long after = *g_counter;
        munmap(page, PG);
        if (!WIFEXITED(st) || WEXITSTATUS(st)) bad++;
        else printf("cow: round %d: one value in the child (the writer went on to %lu)\n", r, after);
    }
    printf("cow: %d of %d rounds %s\n", rounds - bad, rounds, bad ? "FAILED" : "ok");
    return bad != 0;
}

/* ---- stress ---- */

static long long g_deadline;
static volatile int g_fail;
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_cond = PTHREAD_COND_INITIALIZER;
static unsigned long g_shared, g_turn;
static unsigned long g_n_futex, g_n_ping, g_n_pipe, g_pipe_kb, g_n_exec, g_n_mmap, g_n_cow;

#define FAIL(...) do { printf("smpstress: FAIL " __VA_ARGS__); printf("\n"); fflush(stdout); g_fail = 1; } while (0)

static unsigned long stream(unsigned long *s) {                 /* xorshift64 */
    unsigned long x = *s;
    x ^= x << 13;
    x ^= x >> 7;
    x ^= x << 17;
    return *s = x;
}

static unsigned long checksum_of(unsigned long seed, unsigned long words) {
    unsigned long s = seed | 1, sum = 0;
    for (unsigned long i = 0; i < words; i++) sum = sum * 31 + stream(&s);
    return sum;
}

static void *t_futex(void *arg) {
    unsigned long mine = 0;
    (void)arg;
    while (now_us() < g_deadline && !g_fail) {
        for (int i = 0; i < 1000; i++) {
            pthread_mutex_lock(&g_lock);
            g_shared++;
            pthread_mutex_unlock(&g_lock);
            mine++;
        }
    }
    return (void *)mine;
}

static void *t_ping(void *arg) {                                /* two threads hand a turn to each other through the condition variable */
    unsigned long me = (unsigned long)arg;
    while (!g_fail) {
        pthread_mutex_lock(&g_lock);
        while (g_turn % 2 != me && g_turn != ~0UL) pthread_cond_wait(&g_cond, &g_lock);
        if (g_turn == ~0UL) { pthread_mutex_unlock(&g_lock); break; }
        if (now_us() >= g_deadline) g_turn = ~0UL;
        else { g_turn++; g_n_ping++; }
        pthread_cond_broadcast(&g_cond);
        pthread_mutex_unlock(&g_lock);
    }
    return NULL;
}

static void *t_pipe(void *arg) {
    (void)arg;
    unsigned long seed = 7;
    while (now_us() < g_deadline && !g_fail) {
        int fd[2];
        if (pipe(fd)) { FAIL("pipe"); break; }
        seed++;
        const unsigned long words = 16384;                      /* 128 KiB a round */
        pid_t pid = fork();
        if (pid == 0) {
            close(fd[0]);
            unsigned long s = seed | 1, buf[512];
            for (unsigned long i = 0; i < words; i += 512) {
                for (int j = 0; j < 512; j++) buf[j] = stream(&s);
                for (size_t off = 0; off < sizeof buf;) {
                    ssize_t w = write(fd[1], (char *)buf + off, sizeof buf - off);
                    if (w <= 0) _exit(2);
                    off += (size_t)w;
                }
            }
            _exit(0);
        }
        close(fd[1]);
        unsigned long sum = 0, got = 0, buf[512];
        size_t have = 0;
        for (;;) {
            ssize_t r = read(fd[0], (char *)buf + have, sizeof buf - have);
            if (r <= 0) break;
            have += (size_t)r;
            size_t whole = have / sizeof(unsigned long);
            for (size_t j = 0; j < whole; j++) sum = sum * 31 + buf[j];
            got += whole;
            size_t rest = have - whole * sizeof(unsigned long);
            memmove(buf, (char *)buf + whole * sizeof(unsigned long), rest);
            have = rest;
        }
        close(fd[0]);
        int st = 0;
        waitpid(pid, &st, 0);
        if (got != words || sum != checksum_of(seed, words) || !WIFEXITED(st) || WEXITSTATUS(st)) { FAIL("pipe: %lu words, checksum %s, status %#x", got, sum == checksum_of(seed, words) ? "ok" : "wrong", st); break; }
        g_n_pipe++;
        g_pipe_kb += words * sizeof(unsigned long) / 1024;
    }
    return NULL;
}

static void *t_exec(void *arg) {
    (void)arg;
    unsigned long seed = 1000;
    while (now_us() < g_deadline && !g_fail) {
        seed++;
        char s[24];
        snprintf(s, sizeof s, "%lu", seed);
        pid_t pid = fork();
        if (pid == 0) {
            char *argv[] = { "smpstress", "child", s, NULL };
            execv(SELF, argv);
            _exit(127);
        }
        int st = 0;
        waitpid(pid, &st, 0);
        int want = (int)(checksum_of(seed, 4096) & 0x7f);
        if (!WIFEXITED(st) || WEXITSTATUS(st) != want) { FAIL("exec: status %#x, wanted exit %d", st, want); break; }
        g_n_exec++;
    }
    return NULL;
}

static void *t_mmap(void *arg) {
    (void)arg;
    unsigned long round = 0;
    while (now_us() < g_deadline && !g_fail) {
        round++;
        size_t len = 16 * PG;
        unsigned char *p = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (p == MAP_FAILED) { FAIL("mmap"); break; }
        for (size_t i = 0; i < len; i++) p[i] = (unsigned char)(i * 7 + round);
        if (mprotect(p, len, PROT_READ)) { FAIL("mprotect"); break; }
        for (size_t i = 0; i < len; i++) if (p[i] != (unsigned char)(i * 7 + round)) { FAIL("mmap: byte %zu after mprotect", i); break; }
        if (munmap(p + 4 * PG, 4 * PG)) { FAIL("munmap (middle)"); break; }                  /* a hole: the rest stays */
        for (size_t i = 0; i < 4 * PG; i++) if (p[i] != (unsigned char)(i * 7 + round)) { FAIL("mmap: byte %zu before the hole", i); break; }
        for (size_t i = 8 * PG; i < len; i++) if (p[i] != (unsigned char)(i * 7 + round)) { FAIL("mmap: byte %zu after the hole", i); break; }
        munmap(p, len);
        g_n_mmap++;
    }
    return NULL;
}

static void *t_cow(void *arg) {
    (void)arg;
    size_t len = 32 * PG;
    unsigned long *buf = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (buf == MAP_FAILED) { FAIL("cow: mmap"); return NULL; }
    size_t words = len / sizeof *buf;
    unsigned long round = 0;
    while (now_us() < g_deadline && !g_fail) {
        round++;
        for (size_t i = 0; i < words; i++) buf[i] = round * 1000003 + i;
        pid_t pid = fork();
        if (pid == 0) {
            for (size_t i = 0; i < words; i += 2) buf[i] = ~(round + i);             /* the child's half of the writes */
            for (size_t i = 0; i < words; i++) {
                unsigned long want = (i % 2 == 0) ? ~(round + i) : round * 1000003 + i;
                if (buf[i] != want) _exit(1);
            }
            _exit(0);
        }
        for (size_t i = 1; i < words; i += 2) buf[i] = round + i;                      /* the parent's, meanwhile, on the other half */
        int st = 0;
        waitpid(pid, &st, 0);
        for (size_t i = 0; i < words; i++) {
            unsigned long want = (i % 2 == 1) ? round + i : round * 1000003 + i;
            if (buf[i] != want) { FAIL("cow: parent word %zu is %#lx, wanted %#lx", i, buf[i], want); break; }
        }
        if (!WIFEXITED(st) || WEXITSTATUS(st)) { FAIL("cow: child status %#x", st); break; }
        g_n_cow++;
    }
    munmap(buf, len);
    return NULL;
}

/* Every 10 s a line with the counts so far, and a part that has not counted for 20 s (before the deadline) is a stall: named, and the whole program ends with
 * status 3 (its stalled thread would keep the joins below waiting for good). */
static void *t_progress(void *arg) {
    (void)arg;
    static const char *const name[] = { "mutex", "hand-overs", "pipe", "exec", "mmap", "cow" };
    long long start = now_us(), next = start + 10000000;
    unsigned long last[6] = { 0 };
    long long moved[6];
    for (int i = 0; i < 6; i++) moved[i] = start;
    while (!g_fail) {
        long long now = now_us();
        if (now >= g_deadline + 1000000) break;
        if (now < next) { struct timespec ts = { 0, 100000000 }; nanosleep(&ts, NULL); continue; }
        unsigned long cur[6] = { g_shared, g_n_ping, g_n_pipe, g_n_exec, g_n_mmap, g_n_cow };
        printf("smpstress: %lld s: mutex %lu, hand-overs %lu, pipe %lu, exec %lu, mmap %lu, cow %lu\n", (now - start) / 1000000, cur[0], cur[1], cur[2], cur[3], cur[4],
               cur[5]);
        for (int i = 0; i < 6; i++) {
            if (cur[i] != last[i]) { last[i] = cur[i]; moved[i] = now; }
            else if (now - moved[i] >= 20000000 && now < g_deadline) {
                printf("smpstress: STALL: %s has not moved for %lld s\nSMPSTRESS FAIL\n", name[i], (now - moved[i]) / 1000000);
                fflush(stdout);
                _exit(3);
            }
        }
        fflush(stdout);
        next += 10000000;
    }
    return NULL;
}

static int do_stress(int secs) {
    g_deadline = now_us() + (long long)secs * 1000000;
    printf("smpstress: %d s of futexes, pipes, fork/exec/wait, mmap/munmap/mprotect and copy-on-write, checked by checksums\n", secs);
    fflush(stdout);
    pthread_t t[10];
    int n = 0;
    for (int i = 0; i < 3; i++) pthread_create(&t[n++], NULL, t_futex, NULL);
    pthread_create(&t[n++], NULL, t_ping, (void *)0);
    pthread_create(&t[n++], NULL, t_ping, (void *)1);
    pthread_create(&t[n++], NULL, t_pipe, NULL);
    pthread_create(&t[n++], NULL, t_exec, NULL);
    pthread_create(&t[n++], NULL, t_mmap, NULL);
    pthread_create(&t[n++], NULL, t_cow, NULL);
    pthread_create(&t[n++], NULL, t_progress, NULL);
    unsigned long futex_sum = 0;
    for (int i = 0; i < n; i++) {
        void *r = NULL;
        pthread_join(t[i], &r);
        if (i < 3) futex_sum += (unsigned long)r;
    }
    g_n_futex = futex_sum;
    if (g_shared != futex_sum) FAIL("futex: the shared counter is %lu, the threads counted %lu", g_shared, futex_sum);
    printf("smpstress: futex %lu increments, %lu hand-overs, pipe %lu rounds (%lu KiB), exec %lu, mmap %lu, cow %lu\n", g_n_futex, g_n_ping, g_n_pipe, g_pipe_kb,
           g_n_exec, g_n_mmap, g_n_cow);
    if (!g_n_pipe || !g_n_exec || !g_n_mmap || !g_n_cow || !g_n_ping) FAIL("a part never completed a round");
    printf("SMPSTRESS %s\n", g_fail ? "FAIL" : "PASS");
    return g_fail;
}

/* ---- forklock ---- */

static pthread_mutex_t g_fl_lock = PTHREAD_MUTEX_INITIALIZER;
static volatile unsigned long g_fl_count[4];
static volatile unsigned long g_fl_forks;
static volatile int g_fl_stop;

static void *fl_locker(void *arg) {
    unsigned long me = (unsigned long)arg;
    while (!g_fl_stop) {
        pthread_mutex_lock(&g_fl_lock);
        g_fl_count[me]++;
        pthread_mutex_unlock(&g_fl_lock);
    }
    return NULL;
}

static void *fl_forker(void *arg) {
    (void)arg;
    while (!g_fl_stop) {
        pid_t pid = fork();
        if (pid == 0) _exit(0);
        if (pid > 0) waitpid(pid, NULL, 0);
        g_fl_forks++;
    }
    return NULL;
}

static int do_forklock(int secs) {
    pthread_t t[5];
    for (unsigned long i = 0; i < 4; i++) pthread_create(&t[i], NULL, fl_locker, (void *)i);
    pthread_create(&t[4], NULL, fl_forker, NULL);
    unsigned long last[4] = { 0 };
    long long seen[4], start = now_us();
    for (int i = 0; i < 4; i++) seen[i] = start;
    int stall = -1;
    while (now_us() - start < (long long)secs * 1000000 && stall < 0) {
        struct timespec ts = { 0, 100000000 };
        nanosleep(&ts, NULL);
        long long now = now_us();
        for (int i = 0; i < 4; i++) {
            if (g_fl_count[i] != last[i]) { last[i] = g_fl_count[i]; seen[i] = now; }
            else if (now - seen[i] > 5000000) stall = i;
        }
    }
    if (stall >= 0) {
        printf("FORKLOCK STALL: thread %d made no progress for 5 s (counts %lu %lu %lu %lu, %lu forks)\n", stall, g_fl_count[0], g_fl_count[1], g_fl_count[2],
               g_fl_count[3], g_fl_forks);
        fflush(stdout);
        _exit(1);                                               /* (the stalled thread would never let a join return) */
    }
    g_fl_stop = 1;
    for (int i = 0; i < 5; i++) pthread_join(t[i], NULL);
    printf("forklock: %lu %lu %lu %lu locks, %lu forks in %d s, no thread stalled\n", g_fl_count[0], g_fl_count[1], g_fl_count[2], g_fl_count[3], g_fl_forks, secs);
    return 0;
}

int main(int argc, char **argv) {
    const char *m = argc > 1 ? argv[1] : "";
    if (!strcmp(m, "calibrate")) return do_calibrate(argc > 2 ? atol(argv[2]) : 2000);
    if (!strcmp(m, "busy")) return do_busy(argc > 2 ? strtoul(argv[2], NULL, 10) : 100000000UL);
    if (!strcmp(m, "tlb")) return do_tlb(argc > 2 ? argv[2] : "unmap", argc > 3 ? atoi(argv[3]) : 10);
    if (!strcmp(m, "cow")) return do_cow(argc > 2 ? atoi(argv[2]) : 10);
    if (!strcmp(m, "stress")) return do_stress(argc > 2 ? atoi(argv[2]) : 60);
    if (!strcmp(m, "forklock")) return do_forklock(argc > 2 ? atoi(argv[2]) : 20);
    if (!strcmp(m, "child")) return (int)(checksum_of(argc > 2 ? strtoul(argv[2], NULL, 10) : 0, 4096) & 0x7f);
    fprintf(stderr, "usage: smpstress calibrate MS | busy N | tlb unmap|protect|write ROUNDS | cow ROUNDS | stress SECONDS | forklock SECONDS\n");
    return 2;
}
