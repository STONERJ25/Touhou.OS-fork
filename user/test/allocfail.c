/* allocfail: a mix of system calls under allocation failures made on purpose (docs/HARDENING.md, third round, "Allocation failures on purpose").
 *
 * Run as kerneltest=allocfail with `failalloc=every:N,uid:5000 oom=off` on the kernel command line (tests/case_hardening3.py). The supervisor stays root, so its own
 * calls never fail; for each rate of its list it writes the rule `every:R,uid:5000` to /proc/failalloc (the kernel's switch, kernel/mm/failalloc.c), starts workers
 * that become user 5000 and run rounds of fork, execve, thread creation, pipes, AF_UNIX stream and datagram pairs, an AF_INET socket, files (open, write, read back,
 * lseek, fstat, ftruncate, unlink), anonymous and file mappings, a descriptor table that has to grow, and a directory listing. Every call must either work (and then
 * do its job: the bytes come back, the child's status is right) or fail with an error that says "no memory" (ENOMEM, and where the call's manual page names it for
 * that case: EAGAIN for fork and thread creation, ENOBUFS for sockets, ENOSPC and a short count for a tmpfs write). After the last round the rule is switched off,
 * the workers are collected, and /proc/kstats must be back where it was: the same files, vnodes, pipes, AF_UNIX sockets, processes, tasks, threads and kernel
 * stacks, no new warning, and the free memory back within a small tolerance (the slabs never give pages back; that part is accounted for).
 *
 * Configuration (ktargs=k:v,...): rates:R1/R2/... (default 2/3/5/7/11/17/31/67), rounds:N per worker (default 12), workers:W at a time (default 2), verbose.
 * Prints ALLOCFAIL PASS or ALLOCFAIL FAIL; exit status 0 or 1 (2 if it could not set itself up). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <pthread.h>
#include <time.h>
#include <dirent.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <netinet/in.h>
#include <poll.h>
#include <pty.h>

#define WORKER_UID 5000
#define MAXRATES 16

static int g_rates[MAXRATES], g_nrates;
static int g_rounds = 12, g_workers = 2, g_verbose;

static long now_ms(void) {
    struct timespec ts;
    clock_gettime(1, &ts);
    return ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void sleep_ms(long ms) {
    struct timespec ts = { ms / 1000, (ms % 1000) * 1000000 };
    nanosleep(&ts, NULL);
}

/* ---------------------------------------------------------------- the worker */

static int w_bad;                       /* calls that failed in a way that is not "no memory", or did their job wrong */
static long w_ok, w_nomem;
static char w_dir[64];

/* What every kind of call did, summed over all workers: a page of a tmpfs file that the supervisor maps shared before it forks (the workers' own output may be lost:
 * a write to the console can fail on purpose too). */
#define NKINDS 40
typedef struct { char name[24]; long ok, nomem, bad; } Kind;
static Kind *g_kinds;

static Kind *kind(const char *what) {
    if (!g_kinds) return NULL;
    for (int i = 0; i < NKINDS; i++) {
        if (!g_kinds[i].name[0]) { strncpy(g_kinds[i].name, what, sizeof g_kinds[i].name - 1); return &g_kinds[i]; }
        if (!strncmp(g_kinds[i].name, what, sizeof g_kinds[i].name - 1)) return &g_kinds[i];
    }
    return NULL;
}

/* errno values that mean "no memory" for the call at hand. */
static int nomem(int e, const char *also) {
    if (e == ENOMEM) return 1;
    if (also && strchr(also, 'A') && e == EAGAIN) return 1;
    if (also && strchr(also, 'B') && e == ENOBUFS) return 1;
    if (also && strchr(also, 'S') && e == ENOSPC) return 1;
    return 0;
}

/* One call's result: rc < 0 with errno. Returns 1 when it worked. */
static int check(const char *what, long rc, const char *also) {
    int e = errno;
    Kind *k = kind(what);                                           /* the counts are only statistics: a rare race between two workers naming a slot is harmless */
    if (rc >= 0) { w_ok++; if (k) __atomic_fetch_add(&k->ok, 1, __ATOMIC_RELAXED); return 1; }
    if (nomem(e, also)) { w_nomem++; if (k) __atomic_fetch_add(&k->nomem, 1, __ATOMIC_RELAXED); return 0; }
    w_bad++;
    if (k) __atomic_fetch_add(&k->bad, 1, __ATOMIC_RELAXED);
    printf("  allocfail: worker %d: %s failed with errno %d (%s)\n", getpid(), what, e, strerror(e));
    fflush(stdout);
    return 0;
}

static void wrong(const char *what) {
    w_bad++;
    Kind *k = kind(what);
    if (k) k->bad++;
    printf("  allocfail: worker %d: %s did the wrong thing\n", getpid(), what);
    fflush(stdout);
}

static void do_fork(void) {
    pid_t pid = fork();
    if (!check("fork", pid, "A")) return;
    if (pid == 0) _exit(7);
    int st = 0;
    if (waitpid(pid, &st, 0) != pid) { wrong("waitpid after fork"); return; }
    if (!WIFEXITED(st) || WEXITSTATUS(st) != 7) wrong("the forked child's status");
}

static void do_exec(void) {
    pid_t pid = fork();
    if (!check("fork for exec", pid, "A")) return;
    if (pid == 0) {
        char *argv[] = { "true", "a", "b", NULL }, *envp[] = { "X=1", NULL };
        execve("/ScarletDevilMansion/bin/true", argv, envp);
        _exit(errno == ENOMEM ? 100 : 101);
    }
    int st = 0;
    if (waitpid(pid, &st, 0) != pid) { wrong("waitpid after exec"); return; }
    if (WIFEXITED(st) && WEXITSTATUS(st) == 0) { w_ok++; return; }                   /* true ran */
    if (WIFEXITED(st) && WEXITSTATUS(st) == 100) { w_nomem++; return; }              /* execve said ENOMEM and the old image went on */
    if (WIFSIGNALED(st) && (WTERMSIG(st) == SIGKILL || WTERMSIG(st) == SIGSEGV)) { w_nomem++; return; }     /* past the point of no return: the process cannot go on */
    w_bad++;
    printf("  allocfail: worker %d: execve child status %#x\n", getpid(), st);
}

static void *thread_body(void *arg) { return (void *)((long)arg + 1); }

static void do_thread(void) {
    pthread_t t;
    int e = pthread_create(&t, NULL, thread_body, (void *)41L);
    errno = e;
    if (!check("pthread_create", e ? -1 : 0, "A")) return;
    void *ret = NULL;
    if (pthread_join(t, &ret) || (long)ret != 42) wrong("the thread's join");
}

/* write and read back n bytes through a pair of descriptors */
static void roundtrip(const char *what, int wfd, int rfd, size_t n, const char *also) {
    char out[512], in[512];
    for (size_t i = 0; i < n; i++) out[i] = (char)(i * 13 + 1);
    long w = write(wfd, out, n);
    if (!check(what, w, also)) return;
    size_t got = 0;
    while (got < (size_t)w) {
        long r = read(rfd, in + got, (size_t)w - got);
        if (r <= 0) { if (r < 0) check(what, r, also); else wrong(what); return; }
        got += (size_t)r;
    }
    if (memcmp(in, out, (size_t)w)) wrong(what);
}

static void do_pipe(void) {
    int p[2];
    if (!check("pipe", pipe(p), NULL)) return;
    roundtrip("pipe write/read", p[1], p[0], 300, NULL);
    close(p[0]);
    close(p[1]);
}

static void do_unix(int type) {
    int sv[2];
    if (!check(type == SOCK_STREAM ? "socketpair stream" : "socketpair dgram", socketpair(AF_UNIX, type, 0, sv), "B")) return;
    roundtrip(type == SOCK_STREAM ? "unix stream" : "unix dgram", sv[0], sv[1], 200, "B");
    close(sv[0]);
    close(sv[1]);
}

static void do_inet(void) {
    int s = socket(AF_INET, SOCK_STREAM, 0);
    if (!check("socket AF_INET", s, "B")) return;
    close(s);
}

static void do_file(int round) {
    char path[96];
    snprintf(path, sizeof path, "%s/f%d", w_dir, round);
    int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600);
    if (!check("open O_CREAT", fd, NULL)) { unlink(path); return; }
    static char buf[8192], back[8192];
    for (size_t i = 0; i < sizeof buf; i++) buf[i] = (char)(i ^ (size_t)round);
    long w = write(fd, buf, sizeof buf);
    if (check("write file", w, "S")) {
        if (lseek(fd, 0, SEEK_SET) != 0) wrong("lseek");
        long r = read(fd, back, sizeof back);
        if (check("read file", r, NULL) && (r != w || memcmp(buf, back, (size_t)w))) wrong("the file's bytes");
        struct stat st;
        if (check("fstat", fstat(fd, &st), NULL) && st.st_size != w) wrong("fstat's size");
        if (w == (long)sizeof buf) {
            void *m = mmap(NULL, sizeof buf, PROT_READ, MAP_PRIVATE, fd, 0);
            if (check("mmap file", m == MAP_FAILED ? -1 : 0, NULL)) {
                if (memcmp(m, buf, sizeof buf)) wrong("the file mapping's bytes");
                munmap(m, sizeof buf);
            }
        }
        check("ftruncate", ftruncate(fd, 100), "S");
    }
    close(fd);
    if (unlink(path) < 0 && errno != ENOENT) check("unlink", -1, NULL);
}

static void do_anon(void) {
    size_t len = 64 * 1024;
    unsigned char *m = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (!check("mmap anonymous", m == MAP_FAILED ? -1 : 0, NULL)) return;
    for (size_t o = 0; o < len; o += 4096) m[o] = (unsigned char)o;              /* page faults are never failed on purpose: these work or the process is killed */
    munmap(m, len);
}

static void do_bigtable(void) {
    int fd = dup2(0, 300);                                                      /* past the 64 slots a table starts with: the table must grow (fd_reserve) */
    if (!check("dup2 to 300", fd, NULL)) return;
    close(300);
}

static void do_dir(void) {
    DIR *d = opendir("/ScarletDevilMansion/lib/kernel-tests");
    if (!check("opendir", d ? 0 : -1, NULL)) return;
    int n = 0;
    while (readdir(d)) n++;
    closedir(d);
    if (n < 2) wrong("readdir");
}

/* A bound AF_UNIX stream server in the worker's directory: bind (a socket file), listen, connect, accept, a message each way, then everything closed. */
static void do_unix_server(int round) {
    char path[96];
    snprintf(path, sizeof path, "%s/s%d", w_dir, round);
    struct sockaddr_un a;
    memset(&a, 0, sizeof a);
    a.sun_family = AF_UNIX;
    strncpy(a.sun_path, path, sizeof a.sun_path - 1);
    int l = socket(AF_UNIX, SOCK_STREAM, 0);
    if (!check("socket AF_UNIX", l, "B")) return;
    if (check("bind AF_UNIX", bind(l, (struct sockaddr *)&a, sizeof a), "B") && check("listen", listen(l, 4), "B")) {
        int c = socket(AF_UNIX, SOCK_STREAM, 0);
        if (check("socket AF_UNIX", c, "B")) {
            if (check("connect AF_UNIX", connect(c, (struct sockaddr *)&a, sizeof a), "B")) {
                int s = accept(l, NULL, NULL);
                if (check("accept", s, "B")) {
                    roundtrip("unix accepted", c, s, 100, "B");
                    roundtrip("unix accepted", s, c, 100, "B");
                    close(s);
                }
            }
            close(c);
        }
    }
    close(l);
    unlink(path);
}

/* A pseudo-terminal pair: the master from ptyopen, the slave opened by its name, a line through it. */
static void do_pty(void) {
    char name[32];
    int m = ptyopen(name, sizeof name);
    if (!check("ptyopen", m, "AS")) return;                         /* ENOSPC: every pair in use; the kernel says so for a pair it could not make either */
    int s = open(name, O_RDWR | O_NOCTTY);
    if (check("open pty slave", s, NULL)) {
        long w = write(m, "hi\n", 3);
        if (check("pty write", w, NULL)) {
            struct pollfd p = { s, POLLIN, 0 };
            if (check("poll pty", poll(&p, 1, 1000), NULL)) {
                char b[8];
                long r = read(s, b, sizeof b);
                if (check("pty read", r, NULL) && (r < 2 || b[0] != 'h')) wrong("pty read");
            }
        }
        close(s);
    }
    close(m);
}

/* The cleanup of a round: an unlink may itself be told "no memory" (it copies its path and looks it up like any call: since PATH_MAX became 4096 on 2026-12-08 the
 * copy is a page, which the failures reach twice as often), so it is tried again; ENOENT means there was nothing to remove (a create that failed). */
static void remove_name(const char *p) {
    for (int i = 0; i < 64 && unlink(p) < 0 && errno == ENOMEM; i++) { }
}

/* Names in tmpfs: a directory, a file in it, a hard link, a symbolic link and its target, a rename, everything removed again. */
static void do_names(int round) {
    char d[96], f[128], h[128], l[128], r[128], t[128];
    snprintf(d, sizeof d, "%s/d%d", w_dir, round);
    snprintf(f, sizeof f, "%s/f", d);
    snprintf(h, sizeof h, "%s/h", d);
    snprintf(l, sizeof l, "%s/l", d);
    snprintf(r, sizeof r, "%s/r", d);
    if (!check("mkdir", mkdir(d, 0700), NULL)) return;
    int fd = open(f, O_WRONLY | O_CREAT, 0600);
    if (check("open O_CREAT", fd, NULL)) {
        close(fd);
        if (check("link", link(f, h), NULL)) remove_name(h);
        if (check("symlink", symlink(f, l), NULL)) {
            long n = readlink(l, t, sizeof t - 1);
            if (check("readlink", n, NULL) && (n != (long)strlen(f) || strncmp(t, f, (size_t)n))) wrong("readlink");
            remove_name(l);
        }
        if (check("rename", rename(f, r), NULL)) remove_name(r); else remove_name(f);
    } else {
        remove_name(f);                                                 /* the create can have made the name before the open ran out of memory */
    }
    if (rmdir(d) < 0) check("rmdir", -1, NULL);
}

static char g_ops[160];                 /* ops:NAME/NAME/...: only these kinds of calls (default all) */

static int op(const char *name) {
    if (!g_ops[0]) return 1;
    size_t n = strlen(name);
    for (const char *s = g_ops; (s = strstr(s, name)); s += n)
        if ((s == g_ops || s[-1] == '/') && (s[n] == '/' || s[n] == 0 || s[n] == ',')) return 1;
    return 0;
}

static int worker(int rate, int index) {
    snprintf(w_dir, sizeof w_dir, "/tmp/allocfail.%d", getpid());
    mkdir(w_dir, 0777);
    chown(w_dir, WORKER_UID, WORKER_UID);
    if (setgid(WORKER_UID) || setuid(WORKER_UID)) { printf("  allocfail: setuid failed\n"); return 2; }
    for (int r = 0; r < g_rounds; r++) {
        if (op("fork")) do_fork();
        if (op("exec")) do_exec();
        if (op("thread")) do_thread();
        if (op("pipe")) do_pipe();
        if (op("unix")) { do_unix(SOCK_STREAM); do_unix(SOCK_DGRAM); }
        if (op("inet")) do_inet();
        if (op("file")) do_file(r);
        if (op("anon")) do_anon();
        if (op("table")) do_bigtable();
        if (op("dir")) do_dir();
        if (op("server")) do_unix_server(r);
        if (op("pty")) do_pty();
        if (op("names")) do_names(r);
    }
    if (g_verbose || w_bad) printf("  allocfail: worker %d (rate %d, #%d): %ld calls worked, %ld said no memory, %d wrong\n", getpid(), rate, index, w_ok, w_nomem, w_bad);
    fflush(stdout);
    rmdir(w_dir);                                                       /* empty unless a name could not be removed: then the supervisor sweeps it */
    return w_bad ? 1 : 0;
}

/* ---------------------------------------------------------------- the supervisor */

typedef struct { const char *name; long v; } Stat;
static const char *g_keys[] = { "free_pages", "heap_bytes", "slab_pages", "tmpfs_pages", "files", "vnodes", "pipes", "unix_sockets", "processes", "user_threads",
                                "kstacks", "tasks", "warnings" };
#define NKEYS (int)(sizeof g_keys / sizeof g_keys[0])

static int read_text(const char *path, char *buf, size_t n) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return -1;
    long got = 0, r;
    while ((r = read(fd, buf + got, n - 1 - (size_t)got)) > 0) got += r;
    close(fd);
    buf[got] = 0;
    return 0;
}

static int kstats(long out[NKEYS]) {
    char buf[2048];
    if (read_text("/proc/kstats", buf, sizeof buf)) return -1;
    for (int i = 0; i < NKEYS; i++) {
        out[i] = -1;
        size_t kl = strlen(g_keys[i]);
        for (char *s = buf; (s = strstr(s, g_keys[i])); s += kl)
            if ((s == buf || s[-1] == '\n') && s[kl] == ' ') { out[i] = strtol(s + kl + 1, NULL, 10); break; }
    }
    return 0;
}

static long kv(const long st[NKEYS], const char *key) {
    for (int i = 0; i < NKEYS; i++) if (!strcmp(g_keys[i], key)) return st[i];
    return -1;
}

static int set_rule(const char *rule) {
    int fd = open("/proc/failalloc", O_WRONLY);
    if (fd < 0) return -1;
    long w = write(fd, rule, strlen(rule));
    close(fd);
    return w == (long)strlen(rule) ? 0 : -1;
}

static void config(int argc, char **argv) {
    const char *def = "2/3/5/7/11/17/31/67";
    const char *cfg = "";
    for (int i = 1; i + 1 < argc; i++) if (!strcmp(argv[i], "--config")) cfg = argv[i + 1];
    const char *r = strstr(cfg, "rates:");
    const char *rates = r ? r + 6 : def;
    for (const char *s = rates; *s >= '0' && *s <= '9' && g_nrates < MAXRATES; ) {
        g_rates[g_nrates++] = (int)strtol(s, (char **)&s, 10);
        if (*s == '/') s++;
    }
    const char *v;
    if ((v = strstr(cfg, "rounds:"))) g_rounds = (int)strtol(v + 7, NULL, 10);
    if ((v = strstr(cfg, "workers:"))) g_workers = (int)strtol(v + 8, NULL, 10);
    if (strstr(cfg, "verbose")) g_verbose = 1;
    if ((v = strstr(cfg, "ops:"))) {
        strncpy(g_ops, v + 4, sizeof g_ops - 1);
        char *c = strchr(g_ops, ',');
        if (c) *c = 0;
    }
    if (g_workers < 1) g_workers = 1;
    if (g_workers > 4) g_workers = 4;
    if (g_rounds < 1) g_rounds = 1;
}

/* Waits for one worker for at most ms; kills it when it takes longer. Returns its status, or -1 when it would not die. */
static int collect(pid_t pid, long ms) {
    long end = now_ms() + ms;
    int st = 0;
    for (;;) {
        pid_t r = waitpid(pid, &st, WNOHANG);
        if (r == pid) return st;
        if (now_ms() > end) break;
        sleep_ms(20);
    }
    printf("  allocfail: worker %d is stuck after %ld ms: killed\n", pid, ms);
    kill(pid, SIGKILL);
    for (int i = 0; i < 250; i++) {
        if (waitpid(pid, &st, WNOHANG) == pid) return 0x100;          /* counted as a failure by the caller */
        sleep_ms(20);
    }
    printf("  allocfail: worker %d UNKILLABLE\n", pid);
    return -1;
}

/* Removes the entries of dir whose names start with prefix, and what is inside them, depth levels down. */
static void remove_tree(const char *dir, const char *prefix, int depth) {
    DIR *d = opendir(dir);
    if (!d) return;
    char names[64][64];
    int n = 0;
    struct dirent *e;
    while ((e = readdir(d)) && n < 64)
        if (e->d_name[0] != '.' && (!prefix || !strncmp(e->d_name, prefix, strlen(prefix)))) strncpy(names[n++], e->d_name, 63);
    closedir(d);
    for (int i = 0; i < n; i++) {
        char p[256];
        snprintf(p, sizeof p, "%s/%s", dir, names[i]);
        if (unlink(p) == 0) continue;
        if (depth > 0) remove_tree(p, NULL, depth - 1);
        rmdir(p);
    }
}

#define STATS "/tmp/.allocfail-stats"

int main(int argc, char **argv) {
    config(argc, argv);
    setvbuf(stdout, NULL, _IOLBF, 0);
    printf("allocfail: allocation failures on purpose begin (%d rates, %d workers of %d rounds each)\n", g_nrates, g_workers, g_rounds);
    if (getuid() != 0) { printf("allocfail: must start as root\n"); return 2; }
    int sfd = open(STATS, O_RDWR | O_CREAT | O_TRUNC, 0666);          /* the shared page of counts (see Kind) */
    if (sfd >= 0 && ftruncate(sfd, 4096) == 0) {
        void *m = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, sfd, 0);
        if (m != MAP_FAILED) { g_kinds = m; memset(g_kinds, 0, 4096); }
    }
    if (sfd >= 0) close(sfd);
    _Static_assert(NKINDS * sizeof(Kind) <= 4096, "the counts fit in a page");
    int fails = 0;
    long before[NKEYS], after[NKEYS];
    set_rule("off");                                                    /* one round with nothing failing first: what is made once and stays (/dev/pts) is there for both looks */
    int keep = g_rounds;
    g_rounds = 1;
    pid_t warm = fork();
    if (warm == 0) _exit(worker(0, 0));
    if (warm > 0) collect(warm, 120000);
    remove_tree("/tmp", "allocfail.", 2);
    g_rounds = keep;
    if (g_kinds) memset(g_kinds, 0, 4096);
    sleep_ms(300);                                                      /* what booting left behind settles (deferred frees, the last log lines) */
    if (kstats(before)) { printf("allocfail: no /proc/kstats\nALLOCFAIL FAIL\n"); return 2; }
    char rule[64], state[512];
    for (int k = 0; k < g_nrates; k++) {
        snprintf(rule, sizeof rule, "every:%d,uid:%d", g_rates[k], WORKER_UID);
        if (set_rule(rule)) { printf("allocfail: cannot write /proc/failalloc\nALLOCFAIL FAIL\n"); return 2; }
        pid_t kids[4];
        for (int i = 0; i < g_workers; i++) {
            kids[i] = fork();
            if (kids[i] == 0) _exit(worker(g_rates[k], i));
            if (kids[i] < 0) { printf("allocfail: the supervisor's fork failed: errno %d\n", errno); fails++; }
        }
        for (int i = 0; i < g_workers; i++) {
            if (kids[i] <= 0) continue;
            int st = collect(kids[i], 120000);
            if (st < 0) { fails++; continue; }
            if (!WIFEXITED(st) || WEXITSTATUS(st) != 0) {
                printf("  allocfail: rate %d worker %d ended with status %#x%s\n", g_rates[k], kids[i], st, WIFSIGNALED(st) ? " (a signal)" : "");
                fails++;
            }
        }
        read_text("/proc/failalloc", state, sizeof state);
        long seen = 0, failed = 0;
        char *s;
        if ((s = strstr(state, "seen: "))) seen = strtol(s + 6, NULL, 10);
        if ((s = strstr(state, "failed: "))) failed = strtol(s + 8, NULL, 10);
        printf("allocfail: rate 1/%d: %ld allocations of the workers, %ld failed on purpose\n", g_rates[k], seen, failed);
        if (failed == 0) { printf("  allocfail: nothing failed at rate %d: the rule did not reach the workers\n", g_rates[k]); fails++; }
    }
    set_rule("off");
    remove_tree("/tmp", "allocfail.", 2);                               /* what the workers left in /tmp (a worker that failed to make a name leaves its directory) */
    printf("allocfail: %-22s %8s %8s %6s\n", "call", "worked", "nomem", "wrong");
    for (int i = 0; g_kinds && i < NKINDS && g_kinds[i].name[0]; i++)
        printf("allocfail: %-22s %8ld %8ld %6ld\n", g_kinds[i].name, g_kinds[i].ok, g_kinds[i].nomem, g_kinds[i].bad);
    sleep_ms(500);
    kstats(after);                                                      /* with the file of counts still there, as it was for the first look */
    if (g_kinds) munmap(g_kinds, 4096);
    unlink(STATS);
    const char *same[] = { "files", "vnodes", "pipes", "unix_sockets", "processes", "user_threads", "kstacks", "tasks", "warnings" };
    for (unsigned i = 0; i < sizeof same / sizeof same[0]; i++) {
        long a = kv(before, same[i]), b = kv(after, same[i]);
        if (a != b) { printf("  allocfail: LEAK %s: %ld before, %ld after\n", same[i], a, b); fails++; }
    }
    long missing = (kv(before, "free_pages") - kv(after, "free_pages")) - (kv(after, "slab_pages") - kv(before, "slab_pages")) - (kv(after, "tmpfs_pages") - kv(before, "tmpfs_pages"));
    long heap = kv(after, "heap_bytes") - kv(before, "heap_bytes");
    printf("allocfail: free pages %ld -> %ld (slabs %+ld, tmpfs %+ld: %ld unaccounted), heap %+ld bytes\n", kv(before, "free_pages"), kv(after, "free_pages"),
           kv(after, "slab_pages") - kv(before, "slab_pages"), kv(after, "tmpfs_pages") - kv(before, "tmpfs_pages"), missing, heap);
    if (missing > 64) { printf("  allocfail: LEAK %ld pages\n", missing); fails++; }
    if (heap > 64 * 1024) { printf("  allocfail: LEAK %ld heap bytes\n", heap); fails++; }
    printf(fails ? "ALLOCFAIL FAIL\n" : "ALLOCFAIL PASS\n");
    fflush(stdout);
    sleep_ms(200);
    return fails ? 1 : 0;
}
