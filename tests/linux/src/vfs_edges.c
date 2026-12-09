/*
 * open(2) with O_CREAT and O_EXCL, and link(2), where the answer depends on the order of the checks.
 *
 * POSIX (open, "O_EXCL"): with O_CREAT and O_EXCL set, a name that is a symbolic link fails with EEXIST "regardless of the contents of the symbolic link". So a
 * dangling link's target is not created, and a link whose target cannot be looked up at all (a name longer than NAME_MAX, a loop, a path through a file) is
 * EEXIST too, not the error that following it would give. Without O_EXCL the link is followed: a dangling link creates the file it names.
 *
 * link(2) of a directory: Linux looks at the new name before it refuses the directory, so EEXIST, ENOENT and ENOTDIR come first where they apply and EPERM only
 * for a new name that could be made. link(2) itself never follows a final link of the old name (the new name is a second name for the link).
 *
 * The open that creates a file has the access it asked for, whatever mode the new file gets (POSIX open; added 2026-12-08): O_CREAT|O_RDWR with 0444 writes,
 * and only the next open for writing is EACCES.
 *
 * The program runs as an ordinary user both in the guest (reimu) and under the oracle: the last section depends on that. A real Linux prints the same lines
 * (tools/linux-oracle.py); tests/case_vfs_conformance.py compares.
 */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define T "/tmp/lnx_vfs_edges"

static const char *err(int e) {
    static const struct { int e; const char *name; } names[] = {
        { EEXIST, "EEXIST" }, { ENOENT, "ENOENT" }, { ENOTDIR, "ENOTDIR" }, { EPERM, "EPERM" }, { ELOOP, "ELOOP" }, { ENAMETOOLONG, "ENAMETOOLONG" },
        { EISDIR, "EISDIR" }, { EACCES, "EACCES" }, { EXDEV, "EXDEV" }, { EINVAL, "EINVAL" },
    };
    static char other[32];
    for (unsigned i = 0; i < sizeof names / sizeof names[0]; i++)
        if (names[i].e == e) return names[i].name;
    snprintf(other, sizeof other, "errno %d", e);
    return other;
}

static void at(char *p, size_t n, const char *name) { snprintf(p, n, "%s/%s", T, name); }

/* What a name is now, without following a final link. */
static const char *what(const char *name) {
    char p[128];
    struct stat st;
    at(p, sizeof p, name);
    if (lstat(p, &st) != 0) return "nothing";
    return S_ISREG(st.st_mode) ? "a file" : S_ISDIR(st.st_mode) ? "a directory" : S_ISLNK(st.st_mode) ? "a symbolic link" : "something else";
}

static void show(const char *name) { printf("  %s is %s\n", name, what(name)); }

static void try_open(const char *how, int flags, const char *name) {
    char p[128];
    at(p, sizeof p, name);
    errno = 0;
    int fd = open(p, flags, 0644);
    printf("open %s with %s: %s\n", name, how, fd >= 0 ? "ok" : err(errno));
    if (fd >= 0) close(fd);
}

static void try_link(const char *from, const char *to) {
    char a[128], b[128];
    at(a, sizeof a, from);
    at(b, sizeof b, to);
    errno = 0;
    int r = link(a, b);
    printf("link %s as %s: %s\n", from, to, r == 0 ? "ok" : err(errno));
}

static void make_link(const char *target, const char *name) {
    char p[128];
    at(p, sizeof p, name);
    if (symlink(target, p) != 0) printf("symlink %s: %s\n", name, err(errno));
}

/* Removes what an earlier run left, one entry at a time (a directory's entries are read again after every removal). */
static void remove_tree(const char *path) {
    struct stat st;
    if (lstat(path, &st) != 0) return;
    if (!S_ISDIR(st.st_mode)) { unlink(path); return; }
    for (;;) {
        DIR *d = opendir(path);
        if (!d) break;
        char sub[512] = "";
        struct dirent *e;
        while ((e = readdir(d)) != NULL)
            if (strcmp(e->d_name, ".") && strcmp(e->d_name, "..") && strlen(path) + strlen(e->d_name) + 2 <= sizeof sub) {
                snprintf(sub, sizeof sub, "%s/%s", path, e->d_name);
                break;
            }
        closedir(d);
        if (!sub[0]) break;
        remove_tree(sub);
        if (lstat(sub, &st) == 0) break;            /* it would not go: do not loop forever */
    }
    rmdir(path);
}

int main(void) {
    const int cx = O_WRONLY | O_CREAT | O_EXCL, c = O_WRONLY | O_CREAT;
    char p[128], q[128], longname[301];
    struct stat st;

    remove_tree(T);
    printf("setup: %d", mkdir(T, 0755));
    at(p, sizeof p, "dir");
    printf(" %d", mkdir(p, 0755));
    at(p, sizeof p, "dir2");
    printf(" %d", mkdir(p, 0755));
    at(p, sizeof p, "file");
    int fd = open(p, c, 0644);
    printf(" %d\n", fd >= 0 && write(fd, "x", 1) == 1 ? 0 : -1);
    close(fd);
    memset(longname, 'n', 300);
    longname[300] = 0;
    make_link("missing", "dangling");
    make_link("missing2", "dangling2");
    make_link(T "/missing_abs", "dangling_abs");
    make_link("file", "to_file");
    make_link("dir", "to_dir");
    make_link("loop_b", "loop_a");
    make_link("loop_a", "loop_b");
    make_link(longname, "to_long");                 /* one name of 300 bytes: longer than NAME_MAX */
    make_link("file/x", "through_file");
    make_link("nowhere/x", "into_nowhere");

    printf("-- O_CREAT|O_EXCL: EEXIST for every name that exists, whatever a symbolic link names\n");
    try_open("O_CREAT|O_EXCL", cx, "new");
    show("new");
    try_open("O_CREAT|O_EXCL", cx, "file");
    try_open("O_CREAT|O_EXCL", cx, "dir");
    try_open("O_CREAT|O_EXCL", cx, "dangling");
    show("missing");
    try_open("O_CREAT|O_EXCL", cx, "dangling_abs");
    show("missing_abs");
    try_open("O_CREAT|O_EXCL", cx, "to_file");
    try_open("O_CREAT|O_EXCL", cx, "to_dir");
    try_open("O_CREAT|O_EXCL", cx, "loop_a");
    try_open("O_CREAT|O_EXCL", cx, "to_long");
    try_open("O_CREAT|O_EXCL", cx, "through_file");
    try_open("O_CREAT|O_EXCL", cx, "into_nowhere");
    try_open("O_CREAT|O_EXCL|O_NOFOLLOW", cx | O_NOFOLLOW, "dangling");
    printf("-- O_CREAT|O_EXCL: a symbolic link before the last name is followed\n");
    try_open("O_CREAT|O_EXCL", cx, "to_dir/inside");
    show("dir/inside");
    try_open("O_CREAT|O_EXCL", cx, "file/x");
    try_open("O_CREAT|O_EXCL", cx, "nowhere/x");
    try_open("O_CREAT|O_EXCL", cx, "dangling/x");
    try_open("O_CREAT|O_EXCL", cx, "to_file/x");

    printf("-- O_CREAT without O_EXCL follows the link\n");
    try_open("O_CREAT", c, "to_long");
    try_open("O_CREAT", c, "loop_a");
    try_open("O_CREAT", c, "through_file");
    try_open("O_CREAT", c, "into_nowhere");
    try_open("O_CREAT", c, "to_dir");
    try_open("O_CREAT|O_NOFOLLOW", c | O_NOFOLLOW, "dangling");
    show("missing");
    try_open("O_CREAT", c, "dangling");
    show("missing");
    try_open("O_CREAT", c, "dangling_abs");
    show("missing_abs");
    try_open("O_CREAT|O_EXCL", cx, "dangling");

    printf("-- link of a directory: the new name is looked at first\n");
    try_link("dir", "file");
    try_link("dir", "dir2");
    try_link("dir", "to_dir");
    try_link("dir", "loop_a");
    try_link("dir", "nowhere/x");
    try_link("dir", "file/x");
    try_link("dir", "dangling2/x");
    try_link("dir", "to_dir/x");
    try_link("dir", "fresh");
    show("fresh");
    printf("-- link: the old name first, then the new one\n");
    try_link("no_such", "file");
    try_link("no_such", "fresh");
    try_link("no_such/x", "fresh");
    try_link("file/x", "fresh");
    try_link("file", "dir");
    try_link("file", "to_long");
    try_link("file", "file/x");
    try_link("file", "nowhere/x");
    try_link("file", "hard");
    at(p, sizeof p, "file");
    printf("  file has %d names\n", stat(p, &st) == 0 ? (int)st.st_nlink : -1);
    printf("-- link of a symbolic link makes a second name for the link itself\n");
    try_link("to_dir", "hard_to_dir");
    show("hard_to_dir");
    try_link("loop_a", "hard_loop");
    show("hard_loop");
    at(p, sizeof p, "hard_to_dir");
    at(q, sizeof q, "to_dir");
    struct stat a, b;
    printf("  the same link: %d\n", lstat(p, &a) == 0 && lstat(q, &b) == 0 && a.st_ino == b.st_ino && a.st_dev == b.st_dev);

    /* POSIX (open): the mode is the new file's, and it governs the opens that come after; the open that creates the file has the access it asked for. (Run as an
     * ordinary user: root's opens are never refused.) */
    printf("-- the open that creates a file has the access it asked for, whatever the file's mode\n");
    umask(022);
    at(p, sizeof p, "readonly");
    errno = 0;
    fd = open(p, O_CREAT | O_RDWR | O_EXCL, 0444);
    printf("open of a new name with O_CREAT|O_RDWR|O_EXCL and mode 0444: %s", fd >= 0 ? "ok" : err(errno));
    if (fd >= 0) {
        ssize_t w = write(fd, "data\n", 5);
        char back[8] = "";
        ssize_t r = pread(fd, back, sizeof back - 1, 0);
        printf(", write %zd, read back %zd", w, r);
        close(fd);
    }
    printf(", the file's mode %04o\n", stat(p, &st) == 0 ? (unsigned)(st.st_mode & 07777) : 0u);
    errno = 0;
    fd = open(p, O_WRONLY);
    printf("a second open for writing: %s\n", fd >= 0 ? "ok" : err(errno));
    if (fd >= 0) close(fd);
    errno = 0;
    fd = open(p, O_RDONLY);
    printf("a second open for reading: %s\n", fd >= 0 ? "ok" : err(errno));
    if (fd >= 0) close(fd);
    errno = 0;
    fd = open(p, O_CREAT | O_RDWR, 0644);
    printf("O_CREAT|O_RDWR of it now that it exists: %s\n", fd >= 0 ? "ok" : err(errno));
    if (fd >= 0) close(fd);
    at(p, sizeof p, "nomode");
    errno = 0;
    fd = open(p, O_CREAT | O_WRONLY | O_TRUNC, 0);
    printf("O_CREAT|O_WRONLY|O_TRUNC of a new name with mode 0: %s", fd >= 0 ? "ok" : err(errno));
    if (fd >= 0) { printf(", write %zd", write(fd, "x", 1)); close(fd); }
    printf(", the file's mode %04o\n", stat(p, &st) == 0 ? (unsigned)(st.st_mode & 07777) : 0u);

    remove_tree(T);
    printf("cleaned: %d\n", lstat(T, &st) != 0);
    return 0;
}
