/*
 * groups_probe: supplementary groups beyond a handful, as setgroups(2), getgroups(2) and proc(5) describe them: "NGROUPS_MAX ... The maximum number of supplementary
 * group IDs" (65536 since Linux 2.6.4), EINVAL for a larger list or a getgroups size smaller than the list, the list as getgroups gives it back (Linux sorts it),
 * /proc/self/status's Groups line, what fork and execve keep, and that a group far down a long list opens a file of that group. Run as root (setgroups needs it);
 * nothing printed differs between machines, so a real Linux's output is the specification (tools/linux-oracle.py runs it as root, tests/case_followups_linux.py on
 * TouhouOS).
 */
#define _GNU_SOURCE
#pragma GCC diagnostic ignored "-Wunused-result"
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#define BIG 65536

static gid_t g_set[BIG + 2], g_back[BIG + 2];

static void said(const char *what, int rc) {
    if (rc == 0) printf("%s: ok\n", what);
    else printf("%s: %s\n", what, strerrorname_np(errno));
}

/* setgroups(N) of N groups counted down from TOP (so a list that comes back ascending was sorted), then what getgroups says about it */
static void round_trip(int n, unsigned top) {
    for (int i = 0; i < n; i++) g_set[i] = top - (unsigned)i;
    char what[80];
    snprintf(what, sizeof what, "setgroups(%d) counting down from %u", n, top);
    if (setgroups((size_t)n, g_set) != 0) { said(what, -1); return; }
    said(what, 0);
    int count = getgroups(0, NULL);
    int got = getgroups(BIG + 2, g_back);
    int sorted = 1;
    for (int i = 1; i < got; i++) if (g_back[i - 1] > g_back[i]) sorted = 0;
    printf("  getgroups(0): %d; getgroups: %d", count, got);
    if (got > 0) printf(", first %u, last %u, %s", (unsigned)g_back[0], (unsigned)g_back[got - 1], sorted ? "ascending" : "in the order given");
    printf("\n");
}

static void status_groups(const char *label) {
    FILE *f = fopen("/proc/self/status", "r");
    char line[4096];
    while (f && fgets(line, sizeof line, f))
        if (!strncmp(line, "Groups:", 7)) printf("%s: %s", label, line);
    if (f) fclose(f);
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (argc == 2 && !strcmp(argv[1], "after-exec")) {          /* what execve kept */
        printf("after execve: getgroups(0) %d\n", getgroups(0, NULL));
        return 0;
    }
    if (geteuid() != 0) { printf("groups_probe: run me as root\n"); return 1; }

    printf("-- how many\n");
    round_trip(16, 5000);
    round_trip(17, 5000);
    round_trip(100, 5000);
    round_trip(1000, 70000);
    round_trip(BIG, 200000);
    for (int i = 0; i < BIG + 1; i++) g_set[i] = (gid_t)(300000 + i);
    said("setgroups(65537)", setgroups(BIG + 1, g_set) == 0 ? 0 : -1);
    printf("  getgroups(0) after it: %d\n", getgroups(0, NULL));
    said("setgroups(-1)", setgroups((size_t)-1, g_set) == 0 ? 0 : -1);
    said("getgroups(-1, ...)", getgroups(-1, g_back) < 0 ? -1 : 0);
    said("getgroups(10, ...) with 65536", getgroups(10, g_back) < 0 ? -1 : 0);

    printf("-- duplicates and order\n");
    gid_t dup[5] = { 30, 10, 30, 20, 10 };
    said("setgroups({30, 10, 30, 20, 10})", setgroups(5, dup));
    int got = getgroups(BIG, g_back);
    printf("  getgroups: %d:", got);
    for (int i = 0; i < got; i++) printf(" %u", (unsigned)g_back[i]);
    printf("\n");
    status_groups("  /proc/self/status");
    for (int i = 0; i < 40; i++) g_set[i] = (gid_t)(1000 + 40 - i);
    setgroups(40, g_set);
    status_groups("  /proc/self/status with 40");

    printf("-- what a long list does\n");
    for (int i = 0; i < 3000; i++) g_set[i] = (gid_t)(50000 + 3 * i);     /* 50000, 50003, ... 58997 */
    said("setgroups(3000)", setgroups(3000, g_set));
    const char *file = "/tmp/groups_probe.file";
    unlink(file);
    int fd = open(file, O_CREAT | O_WRONLY | O_TRUNC, 0040);
    if (fd >= 0) { write(fd, "x\n", 2); close(fd); }
    chown(file, 0, 58997);                                      /* the last group of the list */
    chmod(file, 0040);
    pid_t pid = fork();
    if (pid == 0) {
        printf("  a child: getgroups(0) %d\n", getgroups(0, NULL));
        if (setresgid(4242, 4242, 4242) || setresuid(4242, 4242, 4242)) { printf("  the child could not become 4242\n"); _exit(1); }
        int f1 = open(file, O_RDONLY);
        printf("  uid 4242 in the 3000th group opens a file of that group, mode 0040: %s\n", f1 >= 0 ? "ok" : strerrorname_np(errno));
        if (f1 >= 0) close(f1);
        said("  uid 4242 calls setgroups(0)", setgroups(0, NULL));
        _exit(0);
    }
    waitpid(pid, NULL, 0);
    chown(file, 0, 58998);                                      /* a group between two of the list */
    pid = fork();
    if (pid == 0) {
        if (setresgid(4242, 4242, 4242) || setresuid(4242, 4242, 4242)) _exit(1);
        int f1 = open(file, O_RDONLY);
        printf("  the same with a group that is not in the list: %s\n", f1 >= 0 ? "ok" : strerrorname_np(errno));
        _exit(0);
    }
    waitpid(pid, NULL, 0);
    unlink(file);
    fflush(stdout);
    pid = fork();
    if (pid == 0) {
        execl("/proc/self/exe", argv[0], "after-exec", (char *)NULL);
        printf("execve failed: %s\n", strerrorname_np(errno));
        _exit(1);
    }
    waitpid(pid, NULL, 0);
    said("setgroups(0)", setgroups(0, NULL));
    printf("  getgroups(0): %d\n", getgroups(0, NULL));
    return 0;
}
