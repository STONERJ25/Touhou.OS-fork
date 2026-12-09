/*
 * cred_probe: the credential calls of Linux, as their manual pages describe them (setuid(2), setreuid(2), setresuid(2), setfsuid(2), setgroups(2), capget(2),
 * prctl(2) PR_SET_DUMPABLE and PR_SET_NO_NEW_PRIVS, execve(2) and credentials(7) for a set-user-ID program, getauxval(3) AT_SECURE, proc(5) for /proc/<pid>
 * of a process that is not dumpable). Run as root; it prints facts and no number that differs between machines, so a real Linux's output is the specification
 * (tools/linux-oracle.py runs it as root, tests/case_linux_privileges.py on TouhouOS).
 *
 * "cred_probe" alone runs the parts in children (each one changes its own ids); "cred_probe helper WHAT" is the program again, started through a set-user-ID-root
 * copy of itself in /tmp, and says what it was given.
 *
 * The parts that a kernel without capability sets cannot do the same way are left out on purpose (docs/COMPAT.md): root's setfsuid to another id, and a capset
 * that drops part of root's capabilities.
 */
#define _GNU_SOURCE
#pragma GCC diagnostic ignored "-Wunused-result"        /* the calls whose results matter are printed; the others only set the stage */
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/auxv.h>
#include <sys/fsuid.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#include <linux/capability.h>

static void ids(const char *label) {
    uid_t r, e, s;
    gid_t gr, ge, gs;
    getresuid(&r, &e, &s);
    getresgid(&gr, &ge, &gs);
    printf("%s: uid %u %u %u, gid %u %u %u\n", label, (unsigned)r, (unsigned)e, (unsigned)s, (unsigned)gr, (unsigned)ge, (unsigned)gs);
}

static void said(const char *what, int rc) {
    if (rc == 0) printf("%s: ok\n", what);
    else printf("%s: %s\n", what, strerrorname_np(errno));
}

static const char *dumpable_word(int v) { return v == 1 ? "yes" : v == 0 || v == 2 ? "no" : "?"; }

/* the capability words: "all" (every capability up to the last one this Linux has), "none", or something else */
static const char *capword(unsigned lo, unsigned hi) {
    if (lo == 0 && hi == 0) return "none";
    if (lo == 0xFFFFFFFFu && hi == 0x1FFu) return "all";
    return "some";
}

static void caps(const char *label) {
    struct __user_cap_header_struct h = { _LINUX_CAPABILITY_VERSION_3, 0 };
    struct __user_cap_data_struct d[2];
    memset(d, 0, sizeof d);
    if (syscall(SYS_capget, &h, d) != 0) { printf("%s: capget: %s\n", label, strerrorname_np(errno)); return; }
    printf("%s: capabilities effective %s, permitted %s, inheritable %s\n", label, capword(d[0].effective, d[1].effective), capword(d[0].permitted, d[1].permitted),
           capword(d[0].inheritable, d[1].inheritable));
}

static void status_ids(const char *label) {
    FILE *f = fopen("/proc/self/status", "r");
    char line[256];
    while (f && fgets(line, sizeof line, f))
        if (!strncmp(line, "Uid:", 4) || !strncmp(line, "Gid:", 4)) {
            for (char *c = line; *c; c++) if (*c == '\t') *c = ' ';
            printf("%s: /proc/self/status %s", label, line);
        }
    if (f) fclose(f);
}

static int run(void (*part)(void)) {
    fflush(stdout);
    pid_t p = fork();
    if (p == 0) { part(); fflush(stdout); _exit(0); }
    int st;
    waitpid(p, &st, 0);
    return st;
}

/* ---- the id calls ---- */
static void part_setuid(void) {
    ids("root");
    said("setresuid(1000, 1000, 0)", setresuid(1000, 1000, 0));
    ids("  then");
    said("setuid(0) back to the saved id", setuid(0));
    ids("  then");
    said("setuid(1000) as root", setuid(1000));
    ids("  then");
    said("setuid(0) with nothing left", setuid(0));
    said("seteuid(0)", seteuid(0));
    said("setuid(-1)", setuid((uid_t)-1));
}

static void part_setreuid(void) {
    said("setreuid(1000, 2000) as root", setreuid(1000, 2000));
    ids("  then");
    said("setreuid(-1, 1000): the effective id to the real one", setreuid((uid_t)-1, 1000));
    ids("  then");
    said("setreuid(-1, 2000): back to the saved id", setreuid((uid_t)-1, 2000));
    ids("  then");
    said("setreuid(3000, -1): an id it does not have", setreuid(3000, (uid_t)-1));
    said("setreuid(2000, 1000): swap", setreuid(2000, 1000));
    ids("  then");
}

static void part_setresuid(void) {
    said("setresuid(1000, 2000, 3000) as root", setresuid(1000, 2000, 3000));
    ids("  then");
    said("setresuid(3000, 1000, 2000): a permutation", setresuid(3000, 1000, 2000));
    ids("  then");
    said("setresuid(-1, 4000, -1): a new id", setresuid((uid_t)-1, 4000, (uid_t)-1));
    said("setresuid(-1, -1, -1)", setresuid((uid_t)-1, (uid_t)-1, (uid_t)-1));
    ids("  then");
}

static void part_gids(void) {
    said("setresgid(100, 200, 300) as root", setresgid(100, 200, 300));
    said("setregid(300, -1)", setregid(300, (gid_t)-1));
    ids("  then");
    said("setgid(500) as root", setgid(500));
    ids("  then");
    gid_t g[2] = { 10, 20 }, back[8];
    said("setgroups(2, {10, 20}) as root", setgroups(2, g));
    int n = getgroups(8, back);
    printf("  getgroups: %d:", n);
    for (int i = 0; i < n; i++) printf(" %u", (unsigned)back[i]);
    printf("\n");
    said("getgroups(1, ...) with two", getgroups(1, back) < 0 ? -1 : 0);
    said("setresuid(1000, 1000, 1000)", setresuid(1000, 1000, 1000));
    said("setgid(500) as a user with it", setgid(500));
    said("setgid(600) as a user", setgid(600));
    said("setgroups(0, NULL) as a user", setgroups(0, NULL));
    said("setresgid(500, 500, 500) as a user who has 500", setresgid(500, 500, 500));
    ids("  then");
}

static void part_fsuid(void) {
    printf("setfsuid(-1) as root: %d\n", setfsuid((uid_t)-1));
    printf("setfsgid(-1) as root: %d\n", setfsgid((gid_t)-1));
    setresuid(1000, 1000, 1000);
    printf("setfsuid(-1) as 1000: %d\n", setfsuid((uid_t)-1));
    printf("setfsuid(0) as 1000 (refused, the old one): %d\n", setfsuid(0));
    printf("setfsuid(-1) after it: %d\n", setfsuid((uid_t)-1));
    printf("setfsuid(1000) as 1000: %d\n", setfsuid(1000));
}

/* ---- capget, capset ---- */
static void part_caps(void) {
    struct __user_cap_header_struct h = { 0, 0 };
    struct __user_cap_data_struct probe[2];
    long rc = syscall(SYS_capget, &h, NULL);
    printf("capget with version 0 and no data: %s, version now %#x\n", rc ? strerrorname_np(errno) : "ok", h.version);
    h.version = 0;
    rc = syscall(SYS_capget, &h, probe);
    printf("capget with version 0 and data: %s, version now %#x\n", rc ? strerrorname_np(errno) : "ok", h.version);
    h.version = _LINUX_CAPABILITY_VERSION_3;
    printf("capget probe (no data): %s\n", syscall(SYS_capget, &h, NULL) ? strerrorname_np(errno) : "ok");
    caps("root");
    struct __user_cap_data_struct d[2];
    memset(d, 0, sizeof d);
    syscall(SYS_capget, &h, d);
    printf("capset of the same sets: %s\n", syscall(SYS_capset, &h, d) ? strerrorname_np(errno) : "ok");
    h.pid = getppid();
    printf("capset of another process: %s\n", syscall(SYS_capset, &h, d) ? strerrorname_np(errno) : "ok");
    h.pid = 0;
    setresuid(1000, 1000, 0);
    caps("euid 1000, saved 0");
    seteuid(0);
    caps("back to euid 0");
    setresuid(1000, 1000, 1000);
    caps("1000 1000 1000");
    struct __user_cap_data_struct all[2] = { { 0xFFFFFFFFu, 0xFFFFFFFFu, 0 }, { 0x1FFu, 0x1FFu, 0 } };
    printf("capset raising everything as a user: %s\n", syscall(SYS_capset, &h, all) ? strerrorname_np(errno) : "ok");
}

/* ---- prctl: dumpable, no_new_privs ---- */
static void part_prctl(void) {
    printf("dumpable at the start: %s\n", dumpable_word(prctl(PR_GET_DUMPABLE)));
    said("PR_SET_DUMPABLE 0", prctl(PR_SET_DUMPABLE, 0));
    printf("  dumpable: %s\n", dumpable_word(prctl(PR_GET_DUMPABLE)));
    said("PR_SET_DUMPABLE 2", prctl(PR_SET_DUMPABLE, 2));
    said("PR_SET_DUMPABLE 1", prctl(PR_SET_DUMPABLE, 1));
    printf("  dumpable: %s\n", dumpable_word(prctl(PR_GET_DUMPABLE)));
    setresuid(0, 1000, 0);
    printf("dumpable after the effective id changed: %s\n", dumpable_word(prctl(PR_GET_DUMPABLE)));
    seteuid(0);
    prctl(PR_SET_DUMPABLE, 1);
    printf("no_new_privs at the start: %d\n", prctl(PR_GET_NO_NEW_PRIVS, 0, 0, 0, 0));
    said("PR_SET_NO_NEW_PRIVS 0", prctl(PR_SET_NO_NEW_PRIVS, 0, 0, 0, 0));
    said("PR_SET_NO_NEW_PRIVS 1 with a stray argument", prctl(PR_SET_NO_NEW_PRIVS, 1, 1, 0, 0));
    said("PR_SET_NO_NEW_PRIVS 1", prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0));
    printf("  no_new_privs: %d\n", prctl(PR_GET_NO_NEW_PRIVS, 0, 0, 0, 0));
    pid_t c = fork();
    if (c == 0) { printf("  in a child: %d\n", prctl(PR_GET_NO_NEW_PRIVS, 0, 0, 0, 0)); fflush(stdout); _exit(0); }
    waitpid(c, NULL, 0);
}

/* ---- /proc/<pid> of a process that is not dumpable ---- */
static void part_proc(void) {
    int go[2], done[2];
    pipe(go);
    pipe(done);
    pid_t a = fork();
    if (a == 0) {                                       /* a user's process that makes itself undumpable, then dumpable again */
        setresgid(1000, 1000, 1000);
        setresuid(1000, 1000, 1000);
        char b;
        prctl(PR_SET_DUMPABLE, 0);
        write(done[1], "u", 1);
        read(go[0], &b, 1);
        prctl(PR_SET_DUMPABLE, 1);
        write(done[1], "d", 1);
        read(go[0], &b, 1);
        _exit(0);
    }
    char b, path[64], envp[64];
    read(done[0], &b, 1);
    snprintf(path, sizeof path, "/proc/%d", (int)a);
    snprintf(envp, sizeof envp, "/proc/%d/environ", (int)a);
    struct stat st;
    stat(path, &st);
    printf("/proc/<pid> of an undumpable process of 1000 belongs to: %u\n", (unsigned)st.st_uid);
    pid_t peek = fork();
    if (peek == 0) {                                    /* another process of the same user looks */
        setresgid(1000, 1000, 1000);
        setresuid(1000, 1000, 1000);
        int fd = open(envp, O_RDONLY);
        printf("  its environ, read by another process of 1000: %s\n", fd < 0 ? strerrorname_np(errno) : "readable");
        snprintf(path, sizeof path, "/proc/%d/stat", (int)a);
        fd = open(path, O_RDONLY);
        printf("  its stat, read by another process of 1000: %s\n", fd < 0 ? strerrorname_np(errno) : "readable");
        fflush(stdout);
        _exit(0);
    }
    waitpid(peek, NULL, 0);
    write(go[1], "x", 1);
    read(done[0], &b, 1);
    snprintf(path, sizeof path, "/proc/%d", (int)a);
    stat(path, &st);
    printf("after PR_SET_DUMPABLE 1 it belongs to: %u\n", (unsigned)st.st_uid);
    peek = fork();
    if (peek == 0) {
        setresgid(1000, 1000, 1000);
        setresuid(1000, 1000, 1000);
        int fd = open(envp, O_RDONLY);
        printf("  its environ, read by another process of 1000: %s\n", fd < 0 ? strerrorname_np(errno) : "readable");
        fflush(stdout);
        _exit(0);
    }
    waitpid(peek, NULL, 0);
    write(go[1], "x", 1);
    waitpid(a, NULL, 0);
}

/* ---- a set-user-ID program (execve(2), credentials(7), getauxval(3)) ---- */
static char g_copy[64];
static int g_nnp;

static void handler(int s) { (void)s; }

static void part_exec(void) {
    struct rlimit rl;
    getrlimit(RLIMIT_STACK, &rl);
    rl.rlim_cur = 16u << 20;
    if (rl.rlim_max != RLIM_INFINITY && rl.rlim_max < rl.rlim_cur) rl.rlim_cur = rl.rlim_max;
    setrlimit(RLIMIT_STACK, &rl);
    signal(SIGUSR1, SIG_IGN);
    signal(SIGUSR2, handler);
    sigset_t m;
    sigemptyset(&m);
    sigaddset(&m, SIGTERM);
    sigprocmask(SIG_BLOCK, &m, NULL);
    int keep = open("/dev/null", O_RDONLY), gone = open("/dev/null", O_RDONLY | O_CLOEXEC);
    dup2(keep, 7);
    dup2(gone, 8);
    fcntl(8, F_SETFD, FD_CLOEXEC);
    setresgid(1000, 1000, 1000);
    setgroups(0, NULL);
    setresuid(1000, 1000, 1000);
    if (g_nnp) prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0);
    char *argv[] = { "cred_probe", "helper", g_nnp ? "no-new-privs" : "set-user-ID", NULL };
    char *envp[] = { "LD_PRELOAD=/nonexistent/libnone.so", "LD_LIBRARY_PATH=/nonexistent", "PATH=/usr/bin:/bin", "FOO=bar", NULL };
    fflush(stdout);
    execve(g_copy, argv, envp);
    printf("execve: %s\n", strerrorname_np(errno));
}

static void part_exec_root(void) {                     /* root runs the set-user-ID-root copy: nothing changes, nothing is secure */
    char *argv[] = { "cred_probe", "helper", "root", NULL };
    char *envp[] = { "PATH=/usr/bin:/bin", NULL };
    fflush(stdout);
    execve(g_copy, argv, envp);
    printf("execve: %s\n", strerrorname_np(errno));
}

static void helper(const char *how) {
    printf("-- the copy, started %s\n", how);
    ids("  ids");
    printf("  AT_SECURE: %lu\n", getauxval(AT_SECURE));
    printf("  dumpable: %s\n", dumpable_word(prctl(PR_GET_DUMPABLE)));
    status_ids("  ");
    struct stat st;
    stat("/proc/self", &st);
    printf("  /proc/self belongs to: %u\n", (unsigned)st.st_uid);
    printf("  LD_PRELOAD %s, LD_LIBRARY_PATH %s, FOO %s\n", getenv("LD_PRELOAD") ? "kept" : "removed", getenv("LD_LIBRARY_PATH") ? "kept" : "removed",
           getenv("FOO") ? "kept" : "removed");
    struct rlimit rl;
    getrlimit(RLIMIT_STACK, &rl);
    printf("  RLIMIT_STACK soft: %s\n", rl.rlim_cur == 16u << 20 ? "16 MiB (kept)" : rl.rlim_cur == 8u << 20 ? "8 MiB" : "other");
    struct sigaction sa;
    sigaction(SIGUSR1, NULL, &sa);
    printf("  SIGUSR1: %s\n", sa.sa_handler == SIG_IGN ? "ignored" : sa.sa_handler == SIG_DFL ? "default" : "a handler");
    sigaction(SIGUSR2, NULL, &sa);
    printf("  SIGUSR2: %s\n", sa.sa_handler == SIG_IGN ? "ignored" : sa.sa_handler == SIG_DFL ? "default" : "a handler");
    sigset_t m;
    sigprocmask(SIG_BLOCK, NULL, &m);
    printf("  SIGTERM blocked: %s\n", sigismember(&m, SIGTERM) ? "yes" : "no");
    printf("  descriptor 7: %s, descriptor 8 (close-on-exec): %s\n", fcntl(7, F_GETFD) >= 0 ? "open" : "closed", fcntl(8, F_GETFD) >= 0 ? "open" : "closed");
    caps("  ");
    if (geteuid() == 0 && getuid() != 0) {              /* step down to the user and back up, as sudo does */
        said("  seteuid(1000)", seteuid(1000));
        ids("    then");
        caps("    ");
        said("  seteuid(0) back", seteuid(0));
        ids("    then");
        said("  setuid(0): all three", setuid(0));
        ids("    then");
    }
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (argc >= 3 && !strcmp(argv[1], "helper")) { helper(argv[2]); return 0; }
    if (geteuid() != 0) { printf("cred_probe must run as root\n"); return 1; }
    printf("-- setuid and the saved id\n");
    run(part_setuid);
    printf("-- setreuid\n");
    run(part_setreuid);
    printf("-- setresuid\n");
    run(part_setresuid);
    printf("-- group ids and setgroups\n");
    run(part_gids);
    printf("-- setfsuid\n");
    run(part_fsuid);
    printf("-- capget, capset\n");
    run(part_caps);
    printf("-- prctl\n");
    run(part_prctl);
    printf("-- /proc/<pid>\n");
    run(part_proc);
    /* the set-user-ID-root copy of this program, in a directory of its own */
    char dir[] = "/tmp/credprobeXXXXXX";
    if (!mkdtemp(dir)) { printf("mkdtemp: %s\n", strerrorname_np(errno)); return 1; }
    chmod(dir, 0755);
    snprintf(g_copy, sizeof g_copy, "%s/copy", dir);
    int in = open("/proc/self/exe", O_RDONLY), out = open(g_copy, O_WRONLY | O_CREAT | O_EXCL, 0700);
    char buf[65536];
    ssize_t n;
    while (in >= 0 && out >= 0 && (n = read(in, buf, sizeof buf)) > 0) write(out, buf, (size_t)n);
    close(in);
    close(out);
    chown(g_copy, 0, 0);
    chmod(g_copy, 04755);
    printf("-- execve of a set-user-ID-root program by 1000\n");
    run(part_exec);
    g_nnp = 1;
    printf("-- the same after PR_SET_NO_NEW_PRIVS\n");
    run(part_exec);
    printf("-- the same by root\n");
    run(part_exec_root);
    unlink(g_copy);
    rmdir(dir);
    return 0;
}
