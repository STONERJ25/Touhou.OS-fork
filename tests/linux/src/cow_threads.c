/* fork from a program with several threads (docs/COW.md, "Tests"): only the thread that called fork exists in the child (fork(2), pthread_atfork(3)), with the
 * memory as it was at that instant: a mutex another thread held stays locked, the other threads' stacks are there as data but nobody runs on them, and the
 * child's writes do not reach the parent's threads, which keep running. Written from fork(2), pthreads(7), proc(5); the waits are bounded or have a partner. */
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define WORKERS 3
#define BIG (8 << 20)

static void fact(const char *what, long v) { printf("%s: %ld\n", what, v); fflush(stdout); }
static void nap(long ms) { struct timespec t = { ms / 1000, (ms % 1000) * 1000000L }; nanosleep(&t, NULL); }

static pthread_mutex_t held = PTHREAD_MUTEX_INITIALIZER;    /* a worker holds it for its whole life */
static pthread_mutex_t gate = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t gate_cv = PTHREAD_COND_INITIALIZER;
static int ready, stop;
static volatile long counter[WORKERS];                      /* each worker counts while it lives */
static volatile int shared_word = 7;
static char big[BIG];                                       /* touched before the fork: 2048 pages shared copy-on-write while threads write beside them */

static long threads_now(void) {                             /* the Threads: line of /proc/self/status */
    FILE *f = fopen("/proc/self/status", "r");
    char line[256];
    long n = -1;
    if (!f) return -1;
    while (fgets(line, sizeof line, f)) if (sscanf(line, "Threads: %ld", &n) == 1) break;
    fclose(f);
    return n;
}

static void *worker(void *arg) {
    long me = (long)arg;
    if (me == 0) pthread_mutex_lock(&held);
    pthread_mutex_lock(&gate);
    ready++;
    pthread_cond_broadcast(&gate_cv);
    pthread_mutex_unlock(&gate);
    while (!stop) {
        counter[me]++;
        big[(me + 1) * 4096 * 16] = (char)counter[me];     /* the parent's threads keep writing to pages the child shares */
        if ((counter[me] & 1023) == 0) nap(1);
    }
    if (me == 0) pthread_mutex_unlock(&held);
    return NULL;
}

static void *forker(void *arg) {                            /* fork from a thread that is not the first one */
    (void)arg;
    pid_t pid = fork();
    if (pid == 0) {
        long r = 0, before[WORKERS];
        if (syscall(SYS_gettid) == getpid()) r |= 1;        /* the surviving thread is the new process's first thread */
        if (threads_now() == 1) r |= 2;
        if (pthread_mutex_trylock(&held) == EBUSY) r |= 4;  /* locked by a thread that does not exist here */
        for (int i = 0; i < WORKERS; i++) before[i] = counter[i];
        nap(100);
        int frozen = 1;
        for (int i = 0; i < WORKERS; i++) if (counter[i] != before[i]) frozen = 0;
        if (frozen) r |= 8;                                 /* nobody counts in the child */
        shared_word = 99;
        memset(big, 'c', BIG);                              /* every shared page gets its copy, under the parent's running threads */
        int all = 1;
        for (size_t i = 0; i < BIG; i += 4096) if (big[i] != 'c') all = 0;
        if (all) r |= 16;
        _exit((int)r);
    }
    int st = 0;
    waitpid(pid, &st, 0);
    return (void *)(long)(WIFEXITED(st) ? WEXITSTATUS(st) : 1000 + WTERMSIG(st));
}

int main(void) {
    pthread_t w[WORKERS], f;
    void *res = NULL;
    memset(big, 'p', BIG);
    for (long i = 0; i < WORKERS; i++) pthread_create(&w[i], NULL, worker, (void *)i);
    pthread_mutex_lock(&gate);
    while (ready < WORKERS) pthread_cond_wait(&gate_cv, &gate);
    pthread_mutex_unlock(&gate);
    fact("threads before the fork", threads_now());
    for (int round = 0; round < 3; round++) {
        pthread_create(&f, NULL, forker, NULL);
        pthread_join(f, &res);
        fact("child (first thread 1, one thread 2, mutex stays locked 4, others frozen 8, own copies 16)", (long)res);
    }
    fact("parent's word untouched", shared_word == 7);
    int intact = 1;
    for (size_t i = 0; i < BIG; i += 4096) {
        int written = i == 4096 * 16 || i == 2 * 4096 * 16 || i == 3 * 4096 * 16;
        if (!written && big[i] != 'p') intact = 0;
    }
    fact("parent's pages untouched by the children", intact);
    long c0[WORKERS];
    for (int i = 0; i < WORKERS; i++) c0[i] = counter[i];
    nap(100);
    int alive = 1;
    for (int i = 0; i < WORKERS; i++) if (counter[i] == c0[i]) alive = 0;
    fact("parent's threads still run", alive);
    fact("threads after the forks", threads_now());
    stop = 1;
    for (int i = 0; i < WORKERS; i++) pthread_join(w[i], NULL);
    fact("mutex free after the join", pthread_mutex_trylock(&held) == 0);
    printf("done\n");
    return 0;
}
