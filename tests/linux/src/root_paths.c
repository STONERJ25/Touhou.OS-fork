/*
 * What a Linux program sees of the file system on TouhouOS since the distribution is unpacked into the system's own root (docs/UNIFIED_ROOT.md, phase 1B): one tree,
 * the same paths a native program uses. ".." at the top is the top, /tmp and /home lead into the thematic directories (they are links there, which a Linux program sees
 * as the directories themselves, as on Linux), the merged-/usr names are links, TouhouOS's own directories are there, the shared files of /etc are TouhouOS's (os-release says touhouos, passwd has the people and the distribution's system accounts) while the
 * distribution's identity is its own /usr/lib/os-release, and the working directory is whatever the program was started in. A real Linux has no such tree, so this
 * program has no stored output: tests/case_linux_dyn.py compares what it prints with the lines the rules promise. Linked statically, so that it runs from /tmp
 * before and without any library of the distribution.
 *
 * Run from /tmp as:  root_paths      (it leaves /tmp/rp_marker behind, which the test looks for with a native program)
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <unistd.h>

static void same(const char *a, const char *b) {
    struct stat x, y;
    int ra = stat(a, &x), rb = stat(b, &y);
    if (ra || rb) { printf("%s and %s: %s\n", a, b, strerror(errno)); return; }
    printf("%s is %s %s\n", a, x.st_ino == y.st_ino && x.st_dev == y.st_dev ? "the same directory as" : "a different directory from", b);
}

static void exists(const char *path) {
    struct stat st;
    printf("%s: %s\n", path, stat(path, &st) ? strerror(errno) : "exists");
}

/* What lstat says PATH is (a symbolic link: and where it leads). */
static void kind_of(const char *path) {
    struct stat st;
    char buf[256];
    if (lstat(path, &st)) { printf("%s: %s\n", path, strerror(errno)); return; }
    if (S_ISLNK(st.st_mode)) {
        ssize_t l = readlink(path, buf, sizeof buf - 1);
        printf("%s: a symbolic link to %.*s\n", path, (int)(l < 0 ? 0 : l), buf);
    } else printf("%s: %s\n", path, S_ISDIR(st.st_mode) ? "a directory" : "something else");
}

/* The whole file (up to 8 KiB), NUL-terminated, or "(error)". */
static void slurp(const char *path, char *out, size_t n) {
    out[0] = 0;
    int fd = open(path, O_RDONLY);
    if (fd < 0) { snprintf(out, n, "(%s)", strerror(errno)); return; }
    ssize_t r = read(fd, out, n - 1);
    close(fd);
    out[r < 0 ? 0 : r] = 0;
}

/* The line of TEXT that starts with KEY ("ID="), without its newline. */
static void line_of(const char *text, const char *key, char *out, size_t n) {
    out[0] = 0;
    for (const char *p = text; p && *p; p = strchr(p, '\n') ? strchr(p, '\n') + 1 : NULL) {
        if (!strncmp(p, key, strlen(key))) {
            size_t l = strcspn(p, "\n");
            snprintf(out, n, "%.*s", (int)l, p);
            return;
        }
    }
    snprintf(out, n, "(no %s line)", key);
}

int main(void) {
    char buf[8192], line[256];
    printf("--- where '..' leads\n");
    same("/..", "/");
    same("/tmp/..", "/");
    same("/dev/..", "/");
    same("/proc/..", "/");
    same("/etc/../..", "/");
    same("/usr/bin/../..", "/");
    same("/tmp/../etc", "/etc");

    printf("--- one tree: the distribution's files and TouhouOS's side by side\n");
    exists("/usr/bin/ls");
    exists("/lib64/ld-linux-x86-64.so.2");
    exists("/HumanVillage");
    exists("/Hakurei/etc");
    exists("/ScarletDevilMansion/bin");
    exists("/BambooForest");
    exists("/linux");
    exists("/dev/null");
    exists("/proc/self");
    kind_of("/bin");
    kind_of("/lib64");
    kind_of("/home");
    kind_of("/tmp");
    same("/tmp", "/BambooForest");
    same("/home/reimu", "/HumanVillage/reimu");

    printf("--- /etc is shared: TouhouOS's files there, the distribution's identity in /usr/lib\n");
    slurp("/etc/os-release", buf, sizeof buf);
    line_of(buf, "ID=", line, sizeof line);
    printf("/etc/os-release: %s\n", line);
    slurp("/usr/lib/os-release", buf, sizeof buf);
    line_of(buf, "ID=", line, sizeof line);
    printf("/usr/lib/os-release: %s\n", line);
    slurp("/etc/passwd", buf, sizeof buf);
    printf("/etc/passwd has the people (Reimu Hakurei): %s\n", strstr(buf, "Reimu Hakurei") ? "yes" : "no");
    printf("/etc/passwd has the distribution's system accounts (daemon): %s\n", strstr(buf, "\ndaemon:") ? "yes" : "no");

    printf("--- the working directory\n");
    printf("getcwd at the start: %s\n", getcwd(buf, sizeof buf) ? buf : strerror(errno));
    ssize_t l = readlink("/proc/self/cwd", buf, sizeof buf - 1);
    printf("/proc/self/cwd: %.*s\n", (int)(l < 0 ? 0 : l), buf);
    chdir("/etc");
    printf("after chdir(/etc): %s\n", getcwd(buf, sizeof buf) ? buf : strerror(errno));
    chdir("..");
    printf("after chdir(..): %s\n", getcwd(buf, sizeof buf) ? buf : strerror(errno));
    chdir("../../..");
    printf("after chdir(../../..): %s\n", getcwd(buf, sizeof buf) ? buf : strerror(errno));
    chdir("/HumanVillage/reimu");
    printf("after chdir(/HumanVillage/reimu): %s\n", getcwd(buf, sizeof buf) ? buf : strerror(errno));
    chdir("/usr/lib/x86_64-linux-gnu");
    printf("a relative path: %s\n", access("libc.so.6", R_OK) == 0 ? "libc.so.6 is here" : strerror(errno));
    chdir("/tmp");

    printf("--- symbolic links are the system's\n");
    unlink("/tmp/rp_link");
    if (symlink("/etc/passwd", "/tmp/rp_link")) printf("symlink: %s\n", strerror(errno));
    slurp("/tmp/rp_link", buf, sizeof buf);
    printf("/tmp/rp_link -> /etc/passwd starts with: %.11s\n", buf);
    unlink("/tmp/rp_link");

    printf("--- the machine's own directories\n");
    int fd = open("/tmp/rp_marker", O_WRONLY | O_CREAT | O_TRUNC, 0644);
    printf("created /tmp/rp_marker: %s\n", fd >= 0 ? "yes" : strerror(errno));
    if (fd >= 0) { dprintf(fd, "made by a Linux program\n"); close(fd); }
    fd = open("/dev/zero", O_RDONLY);
    ssize_t r = fd >= 0 ? read(fd, buf, 4) : -1;
    printf("/dev/zero gives %zd bytes\n", r);
    if (fd >= 0) close(fd);
    l = readlink("/proc/self/exe", buf, sizeof buf - 1);
    printf("/proc/self/exe: %.*s\n", (int)(l < 0 ? 0 : l), buf);
    slurp("/proc/uptime", buf, sizeof buf);
    printf("/proc/uptime can be read: %s\n", buf[0] >= '0' && buf[0] <= '9' ? "yes" : "no");
    struct utsname u;
    uname(&u);
    printf("uname: %s %s\n", u.sysname, u.machine);
    return 0;
}
