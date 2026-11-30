/* vfork and clone(CLONE_VM|CLONE_VFORK) (docs/COW.md, "vfork"): the child runs on the parent's memory and the parent does not run until the child has called
 * execve or _exit. A plain fork in vfork's place fails the "parent sees the child's store" lines. Written from vfork(2), clone(2), posix_spawn(3); the child
 * does only what vfork allows, plus stores the parent reads afterwards (which Linux defines by sharing the memory).
 *     cow_vfork            the facts (compared with a real Linux)
 *     cow_vfork child      exits with 33 (what the children exec)
 *     cow_vfork bench      fork+exec+wait against vfork+exec+wait in a process with 64 MiB of touched memory (numbers, not compared) */
#define _GNU_SOURCE
#include <errno.h>
#include <sched.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

extern char **environ;
static volatile int word;
static volatile int handled;
static volatile pid_t seen_pid, seen_ppid;

static void fact(const char *what, long v) { printf("%s: %ld\n", what, v); fflush(stdout); }
static long reap(pid_t pid) {
    int st = 0;
    if (waitpid(pid, &st, 0) != pid) return -1;
    return WIFEXITED(st) ? WEXITSTATUS(st) : 1000 + WTERMSIG(st);
}
static void nap(long ms) { struct timespec t = { ms / 1000, (ms % 1000) * 1000000L }; nanosleep(&t, NULL); }
static void on_usr1(int sig) { (void)sig; handled++; }
static int clone_fn(void *arg) { word = (int)(long)arg; return 14; }
static long now_us(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1000000L + t.tv_nsec / 1000; }

static int bench(char *self) {
    size_t n = 64 << 20;
    char *m = malloc(n);
    char *args[] = { self, "child", NULL };
    if (!m) return 1;
    memset(m, 1, n);
    for (int kind = 0; kind < 2; kind++) {
        long t0 = now_us();
        for (int i = 0; i < 50; i++) {
            pid_t pid = kind ? vfork() : fork();
            if (pid == 0) { execv(self, args); _exit(99); }
            if (reap(pid) != 33) return 1;
        }
        printf("%s_exec_wait_us=%ld\n", kind ? "vfork" : "fork", (now_us() - t0) / 50);
    }
    return 0;
}

int main(int argc, char **argv) {
    char *self = argv[0];
    char *args[] = { self, "child", NULL }, *none[] = { "/no/such/program", NULL };
    pid_t pid, me = getpid();
    if (argc > 1 && !strcmp(argv[1], "child")) return 33;
    if (argc > 1 && !strcmp(argv[1], "bench")) return bench(self);

    word = 1;
    pid = vfork();
    if (pid == 0) { word = 2; seen_pid = syscall(SYS_getpid); seen_ppid = syscall(SYS_getppid); _exit(11); }
    fact("exit: parent sees the child's store", word == 2);
    fact("exit: the child was another process", seen_pid == pid && seen_pid != me && seen_ppid == me);
    fact("exit: status", reap(pid));

    pid = vfork();
    if (pid == 0) { nap(150); word = 3; _exit(12); }
    fact("wait: the parent ran only after the child had ended", word == 3);
    fact("wait: status", reap(pid));

    pid = vfork();
    if (pid == 0) { word = 4; execv(self, args); _exit(99); }
    fact("exec: parent sees the store made before the exec", word == 4);
    fact("exec: status of the new program", reap(pid));

    pid = vfork();
    if (pid == 0) { execv(none[0], none); word = errno == ENOENT ? 5 : -1; _exit(13); }
    fact("failed exec: the child went on and the parent sees it", word == 5);
    fact("failed exec: status", reap(pid));

    pid = vfork();
    if (pid == 0) { word = 6; syscall(SYS_kill, syscall(SYS_getpid), SIGKILL); for (;;) ; }
    fact("killed: parent resumed", word == 6);
    fact("killed: status", reap(pid));

    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_usr1;
    sigaction(SIGUSR1, &sa, NULL);
    pid = vfork();
    if (pid == 0) { syscall(SYS_kill, syscall(SYS_getpid), SIGUSR1); _exit(15); }       /* the handler runs in the child, on the stack both use */
    fact("handler in the child ran once", handled == 1);
    fact("handler: status", reap(pid));
    kill(me, SIGUSR1);
    fact("handler still the parent's", handled == 2);

    volatile char *heap = malloc(1 << 20);                  /* volatile: the compiler must not assume that a vfork child's stores cannot be seen here */
    memset((char *)heap, 'h', 1 << 20);
    pid = vfork();
    if (pid == 0) { heap[0] = 'v'; heap[(1 << 20) - 1] = 'v'; _exit(16); }
    fact("heap: parent sees the child's stores", heap[0] == 'v' && heap[(1 << 20) - 1] == 'v' && heap[4096] == 'h');
    fact("heap: status", reap(pid));

    char *stack = malloc(256 << 10);
    pid = clone(clone_fn, stack + (256 << 10), CLONE_VM | CLONE_VFORK | SIGCHLD, (void *)7L);
    fact("clone(CLONE_VM|CLONE_VFORK): parent sees the store", word == 7);
    fact("clone: status", reap(pid));

    pid_t sp = 0;
    fact("posix_spawn", posix_spawn(&sp, self, NULL, NULL, args, environ));
    fact("posix_spawn: status", reap(sp));
    fact("posix_spawn of a missing program is ENOENT", posix_spawn(&sp, none[0], NULL, NULL, none, environ) == ENOENT);

    /* vfork inside a process whose pages a fork shares copy-on-write: the vfork child's stores are its parent's, and stay out of the grandparent */
    word = 20;
    pid = fork();
    if (pid == 0) {
        pid_t v = vfork();
        if (v == 0) { word = 21; heap[1] = 'w'; _exit(17); }
        _exit(reap(v) == 17 && word == 21 && heap[1] == 'w' ? 18 : 1);
    }
    fact("vfork after fork: status", reap(pid));
    fact("vfork after fork: the first process keeps its pages", word == 20 && heap[1] == 'h');

    int ok = 1;
    for (int i = 0; i < 200; i++) {
        word = -1;
        pid = vfork();
        if (pid == 0) { word = i; if (i & 1) execv(self, args); _exit(19); }
        if (word != i || reap(pid) != ((i & 1) ? 33 : 19)) ok = 0;
    }
    fact("200 vforks", ok);
    printf("done\n");
    return 0;
}
