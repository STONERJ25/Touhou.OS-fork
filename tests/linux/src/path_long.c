/*
 * Long paths, as a real Linux takes them: PATH_MAX is 4096 there (a path with its NUL fits in 4096 bytes; a longer one is ENAMETOOLONG), and here since
 * 2026-12-08. A tree of nineteen directories with names of 200 bytes is made by absolute paths that grow to 3837 bytes; a file at the bottom (a path of 3989
 * bytes) is written, read and stat'ed; getcwd gives the whole path at every level, and ERANGE for a buffer one byte short; a path of 4095 bytes is looked up
 * (ENOENT: its last names do not exist) and one of 4096 is ENAMETOOLONG; symbolic links with targets of 2832 and 4095 bytes are made, read back whole and
 * followed. Then linkat: without AT_SYMLINK_FOLLOW a final link is linked itself, with it the file it leads to (a dangling link is ENOENT, a link to a
 * directory EPERM), and the two names may start from two different directory descriptors. Only counts, lengths and errno names are printed. A real Linux prints
 * the same lines (tools/linux-oracle.py); tests/case_vfs_conformance.py compares.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define BASE    "/tmp/lnx_path_long"
#define LEVELS  19
#define NAMELEN 200

static char g_path[LEVELS + 1][4200];                  /* g_path[i]: the directory of level i (g_path[0] is BASE) */
static char g_file[4200];

static const char *err(int e) {
    static const struct { int e; const char *name; } names[] = {
        { ENOENT, "ENOENT" }, { ENAMETOOLONG, "ENAMETOOLONG" }, { ERANGE, "ERANGE" }, { EPERM, "EPERM" }, { EEXIST, "EEXIST" }, { ENOTDIR, "ENOTDIR" },
        { EINVAL, "EINVAL" }, { ENOSYS, "ENOSYS" }, { ELOOP, "ELOOP" }, { EXDEV, "EXDEV" }, { EBADF, "EBADF" },
    };
    static char other[32];
    for (unsigned i = 0; i < sizeof names / sizeof names[0]; i++)
        if (names[i].e == e) return names[i].name;
    snprintf(other, sizeof other, "errno %d", e);
    return other;
}

static const char *kind(const char *path) {
    struct stat st;
    if (lstat(path, &st) != 0) return err(errno);
    return S_ISREG(st.st_mode) ? "a file" : S_ISDIR(st.st_mode) ? "a directory" : S_ISLNK(st.st_mode) ? "a symbolic link" : "something else";
}

/* A path of exactly len bytes that starts with the deepest directory and goes on with names that do not exist (none longer than 200 bytes). */
static void make_long(char *out, size_t len) {
    strcpy(out, g_path[LEVELS]);
    size_t o = strlen(out);
    while (o < len) {
        size_t take = len - o - 1 > NAMELEN ? NAMELEN : len - o - 1;
        if (take == 0) { out[o - 1] = 'q'; break; }        /* (never happens for the lengths used) */
        out[o++] = '/';
        memset(out + o, 'n', take);
        o += take;
    }
    out[len] = 0;
}

static char g_e[NAMELEN + 1], g_g[NAMELEN + 1];      /* the two directories below the bottom, made by relative names */

static void clean(void) {
    char p[4400];
    if (chdir(g_path[LEVELS]) == 0 && chdir(g_e) == 0) {     /* (their absolute paths are too long to name them) */
        char x[NAMELEN + 3];
        snprintf(x, sizeof x, "%s/x", g_g);
        unlink(x);
        rmdir(g_g);
        if (chdir("..") == 0) rmdir(g_e);
    }
    if (chdir("/") != 0) return;
    const char *names[] = { "lnk_long", "lnk_4095", "lnk_file", "lnk_dir", "lnk_dangling", "lnk_bottom", "lnk_deepfile", "lnk_toolong", "hard_link", "hard_file",
                            "a/file", "b/file2", "file", NULL };
    for (int i = 0; names[i]; i++) { snprintf(p, sizeof p, "%s/%s", BASE, names[i]); unlink(p); }
    snprintf(p, sizeof p, "%s/a", BASE); rmdir(p);
    snprintf(p, sizeof p, "%s/b", BASE); rmdir(p);
    snprintf(p, sizeof p, "%s/dir", BASE); rmdir(p);
    if (g_file[0]) unlink(g_file);
    for (int i = LEVELS; i >= 1; i--) if (g_path[i][0]) rmdir(g_path[i]);
    rmdir(BASE);
}

int main(void) {
    strcpy(g_path[0], BASE);
    for (int i = 1; i <= LEVELS; i++) {
        char name[NAMELEN + 1];
        snprintf(name, sizeof name, "%02d", i);
        memset(name + 2, 'd', NAMELEN - 2);
        name[NAMELEN] = 0;
        snprintf(g_path[i], sizeof g_path[i], "%s/%s", g_path[i - 1], name);
    }
    char fname[160];
    memset(fname, 'f', 151);
    fname[151] = 0;
    snprintf(g_file, sizeof g_file, "%s/%s", g_path[LEVELS], fname);
    memset(g_e, 'e', NAMELEN);
    memset(g_g, 'g', NAMELEN);
    clean();

    /* the tree, by absolute paths */
    int made = 0, first_bad = 0, bad_errno = 0;
    if (mkdir(BASE, 0755) == 0) made++;
    for (int i = 1; i <= LEVELS; i++) {
        if (mkdir(g_path[i], 0755) == 0) made++;
        else if (!first_bad) { first_bad = i; bad_errno = errno; }
    }
    printf("mkdir by absolute path: %d of %d made; the deepest is %zu bytes long", made, LEVELS + 1, strlen(g_path[LEVELS]));
    if (first_bad) printf(" (level %d: %s)", first_bad, err(bad_errno));
    printf("\n");

    int fd = open(g_file, O_RDWR | O_CREAT | O_TRUNC, 0644);
    printf("a file at %zu bytes: open %s", strlen(g_file), fd >= 0 ? "ok" : err(errno));
    if (fd >= 0) {
        ssize_t w = write(fd, "deep down\n", 10);
        close(fd);
        struct stat st;
        int s = stat(g_file, &st);
        char back[32] = "";
        fd = open(g_file, O_RDONLY);
        ssize_t r = fd >= 0 ? read(fd, back, sizeof back - 1) : -1;
        if (fd >= 0) close(fd);
        back[r > 0 ? r : 0] = 0;
        printf(", wrote %zd, stat %s size %lld, read back %s", w, s == 0 ? "ok" : err(errno), s == 0 ? (long long)st.st_size : -1LL,
               !strcmp(back, "deep down\n") ? "the same" : "something else");
    }
    printf("\n");

    /* getcwd at every level */
    int same = 0, tried = 0;
    char cwd[4200];
    for (int i = 0; i <= LEVELS; i++) {
        if (chdir(g_path[i]) != 0) { printf("chdir to level %d: %s\n", i, err(errno)); break; }
        tried++;
        if (getcwd(cwd, sizeof cwd) && !strcmp(cwd, g_path[i])) same++;
    }
    printf("chdir by absolute path and getcwd at %d levels: %d gave the whole path\n", tried, same);
    errno = 0;
    char *g = getcwd(cwd, strlen(g_path[LEVELS]));            /* one byte short: no room for the NUL */
    printf("getcwd into a buffer one byte short: %s\n", g ? "ok" : err(errno));
    if (chdir(g_path[LEVELS]) == 0 && chdir("..") == 0) {
        g = getcwd(cwd, sizeof cwd);
        printf("chdir .. from the bottom: getcwd %s\n", g && !strcmp(cwd, g_path[LEVELS - 1]) ? "gives the level above" : g ? "gives something else" : err(errno));
    }
    printf("chdir by a relative name, down again: %s", chdir(g_path[LEVELS] + strlen(g_path[LEVELS - 1]) + 1) == 0 ? "ok" : err(errno));
    g = getcwd(cwd, sizeof cwd);
    printf(", getcwd %s\n", g && !strcmp(cwd, g_path[LEVELS]) ? "gives the bottom" : g ? "gives something else" : err(errno));
    ssize_t cl = readlink("/proc/self/cwd", cwd, sizeof cwd - 1);             /* (added 2026-12-08: TouhouOS's /proc cut the link at 259 bytes) */
    if (cl >= 0) cwd[cl] = 0;
    printf("readlink /proc/self/cwd there: %s\n", cl < 0 ? err(errno) : !strcmp(cwd, g_path[LEVELS]) ? "the whole path" : "something else");
    printf("open of the file by its own name there: %s\n", (fd = open(fname, O_RDONLY)) >= 0 ? "ok" : err(errno));
    if (fd >= 0) close(fd);
    chdir("/");

    /* the limit */
    char *p4095 = malloc(4200), *p4096 = malloc(4200);
    make_long(p4095, 4095);
    make_long(p4096, 4096);
    struct stat st;
    errno = 0;
    printf("stat of a path of %zu bytes: %s\n", strlen(p4095), stat(p4095, &st) == 0 ? "ok" : err(errno));
    errno = 0;
    printf("stat of a path of %zu bytes: %s\n", strlen(p4096), stat(p4096, &st) == 0 ? "ok" : err(errno));
    errno = 0;
    printf("open with O_CREAT of a path of %zu bytes: %s\n", strlen(p4096), open(p4096, O_WRONLY | O_CREAT, 0644) >= 0 ? "ok" : err(errno));

    /* symbolic links with long targets */
    char lnk[256], *back = malloc(8192);
    snprintf(lnk, sizeof lnk, "%s/lnk_long", BASE);
    int r = symlink(g_path[14], lnk);
    ssize_t n = readlink(lnk, back, 8192);
    printf("a link to the directory of level 14 (%zu bytes): symlink %s, readlink %zd bytes, %s\n", strlen(g_path[14]), r == 0 ? "ok" : err(errno), n,
           n > 0 && (size_t)n == strlen(g_path[14]) && !memcmp(back, g_path[14], (size_t)n) ? "the same text" : "another text");
    lstat(lnk, &st);
    printf("  lstat: %s of %lld bytes", kind(lnk), (long long)st.st_size);
    char via[4400];
    snprintf(via, sizeof via, "%s%s", lnk, g_file + strlen(g_path[14]));
    fd = open(via, O_RDONLY);
    char text[32] = "";
    if (fd >= 0) { ssize_t k = read(fd, text, sizeof text - 1); text[k > 0 ? k : 0] = 0; close(fd); }
    printf("; the file through it (a path of %zu bytes): %s\n", strlen(via), fd >= 0 ? (!strcmp(text, "deep down\n") ? "read, the same" : "read, another text") : err(errno));
    struct stat sd;
    printf("  stat of the link and of the directory: %s\n", stat(lnk, &st) == 0 && stat(g_path[14], &sd) == 0 && st.st_ino == sd.st_ino ? "the same inode" :
           "different");

    snprintf(lnk, sizeof lnk, "%s/lnk_4095", BASE);
    r = symlink(p4095, lnk);
    n = readlink(lnk, back, 8192);
    printf("a link whose target is %zu bytes: symlink %s, readlink %zd bytes (%s)", strlen(p4095), r == 0 ? "ok" : err(errno), n,
           n == 4095 && !memcmp(back, p4095, 4095) ? "the same text" : "another text");
    lstat(lnk, &st);
    errno = 0;
    printf(", lstat size %lld, stat through it %s\n", (long long)st.st_size, stat(lnk, &sd) == 0 ? "ok" : err(errno));
    errno = 0;
    n = readlink(lnk, back, 100);
    printf("  readlink into 100 bytes: %zd (%s)\n", n, n == 100 && !memcmp(back, p4095, 100) ? "the start of the target" : "something else");
    errno = 0;
    printf("  a target of 4096 bytes: symlink %s\n", symlink(p4096, BASE "/lnk_toolong") == 0 ? "ok" : err(errno));

    /* Below the bottom, by relative names: directories whose absolute paths pass 4096 bytes. PATH_MAX limits the path a call is given and each link's target,
     * not where a walk through links leads: a short path through a link to the bottom reaches them. */
    const char *e = g_e, *gname = g_g;
    char *viae = malloc(8192);
    int deep = chdir(g_path[LEVELS]) == 0 && mkdir(e, 0755) == 0 && chdir(e) == 0 && mkdir(gname, 0755) == 0;
    g = getcwd(cwd, sizeof cwd);
    char *expect = malloc(8192);
    snprintf(expect, 8192, "%s/%s", g_path[LEVELS], e);
    printf("two directories below the bottom by relative names (absolute paths of %zu and %zu bytes): %s, getcwd in the first: %s\n",
           strlen(g_path[LEVELS]) + 1 + NAMELEN, strlen(g_path[LEVELS]) + 2 + 2 * NAMELEN, deep ? "made" : err(errno),
           g ? (!strcmp(cwd, expect) ? "the whole path" : "another path") : err(errno));
    free(expect);
    chdir("/");
    symlink(g_path[LEVELS], BASE "/lnk_bottom");
    snprintf(viae, 8192, "%s/lnk_bottom/%s/%s", BASE, e, gname);
    errno = 0;
    printf("through a link to the bottom (a path of %zu bytes that leads %zu bytes deep): stat %s", strlen(viae), strlen(g_path[LEVELS]) + 2 + 2 * NAMELEN,
           stat(viae, &st) == 0 ? (S_ISDIR(st.st_mode) ? "a directory" : "something else") : err(errno));
    strcat(viae, "/x");
    errno = 0;
    fd = open(viae, O_WRONLY | O_CREAT, 0644);
    printf(", a file made in it: %s", fd >= 0 ? "ok" : err(errno));
    if (fd >= 0) close(fd);
    errno = 0;
    printf(", removed: %s", unlink(viae) == 0 ? "ok" : err(errno));
    viae[strlen(viae) - 2] = 0;
    errno = 0;
    printf(", the directory removed through the link: %s\n", rmdir(viae) == 0 ? "ok" : err(errno));
    snprintf(viae, 8192, "%s/lnk_bottom/%s", BASE, e);
    rmdir(viae);
    unlink(BASE "/lnk_bottom");

    /* a slash after a link: the target must be a directory */
    errno = 0;
    printf("a link to a directory with a slash after it: stat %s", stat(BASE "/lnk_long/", &st) == 0 ? "ok" : err(errno));
    symlink(g_file, BASE "/lnk_deepfile");
    errno = 0;
    printf("; a link to a file with a slash: stat %s", stat(BASE "/lnk_deepfile/", &st) == 0 ? "ok" : err(errno));
    errno = 0;
    printf(", lstat %s\n", lstat(BASE "/lnk_deepfile/", &st) == 0 ? "ok" : err(errno));
    unlink(BASE "/lnk_deepfile");
    free(viae);

    /* linkat */
    char file[256], dir[256], a[256], b[256];
    snprintf(file, sizeof file, "%s/file", BASE);
    snprintf(dir, sizeof dir, "%s/dir", BASE);
    close(open(file, O_WRONLY | O_CREAT, 0644));
    mkdir(dir, 0755);
    chdir(BASE);
    symlink("file", "lnk_file");
    symlink("dir", "lnk_dir");
    symlink("missing", "lnk_dangling");
    errno = 0;
    printf("linkat of a link to a file, no flag: %s", linkat(AT_FDCWD, "lnk_file", AT_FDCWD, "hard_link", 0) == 0 ? "ok" : err(errno));
    printf(", the new name is %s\n", kind("hard_link"));
    errno = 0;
    printf("linkat of a link to a file, AT_SYMLINK_FOLLOW: %s", linkat(AT_FDCWD, "lnk_file", AT_FDCWD, "hard_file", AT_SYMLINK_FOLLOW) == 0 ? "ok" : err(errno));
    struct stat sf;
    stat("file", &sf);
    lstat("hard_file", &st);
    printf(", the new name is %s, %s, the file has %d names\n", kind("hard_file"), st.st_ino == sf.st_ino ? "the file itself" : "another inode", (int)sf.st_nlink);
    errno = 0;
    printf("linkat of a dangling link, AT_SYMLINK_FOLLOW: %s\n", linkat(AT_FDCWD, "lnk_dangling", AT_FDCWD, "h3", AT_SYMLINK_FOLLOW) == 0 ? "ok" : err(errno));
    errno = 0;
    printf("linkat of a link to a directory, AT_SYMLINK_FOLLOW: %s\n", linkat(AT_FDCWD, "lnk_dir", AT_FDCWD, "h4", AT_SYMLINK_FOLLOW) == 0 ? "ok" : err(errno));
    errno = 0;
    printf("linkat with an unknown flag: %s\n", linkat(AT_FDCWD, "file", AT_FDCWD, "h5", 0x1) == 0 ? "ok" : err(errno));
    snprintf(a, sizeof a, "%s/a", BASE);
    snprintf(b, sizeof b, "%s/b", BASE);
    mkdir(a, 0755);
    mkdir(b, 0755);
    close(open(BASE "/a/file", O_WRONLY | O_CREAT, 0644));
    int da = open(a, O_RDONLY | O_DIRECTORY), db = open(b, O_RDONLY | O_DIRECTORY);
    errno = 0;
    printf("linkat between two directory descriptors: %s", linkat(da, "file", db, "file2", 0) == 0 ? "ok" : err(errno));
    stat(BASE "/a/file", &sf);
    printf(", b/file2 is %s, a/file has %d names\n", kind(BASE "/b/file2"), (int)sf.st_nlink);
    errno = 0;
    printf("linkat of a missing name between them: %s\n", linkat(da, "missing", db, "x", 0) == 0 ? "ok" : err(errno));
    close(da);
    close(db);
    chdir("/");

    unlink(BASE "/lnk_toolong");
    clean();
    errno = 0;
    printf("cleaned: %s\n", lstat(BASE, &st) != 0 && errno == ENOENT ? "yes" : "no");
    free(p4095);
    free(p4096);
    free(back);
    return 0;
}
