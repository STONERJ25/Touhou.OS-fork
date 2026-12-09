/* The per-user run-time directory /run/user/UID and the variables that name it (docs/WAYLAND.md, phase W0).
 *
 * The XDG Base Directory Specification describes XDG_RUNTIME_DIR: a directory owned by the user with mode 0700, on a file system in memory, made when the user's
 * first session begins and removed when the last one ends, where programs keep their sockets and other run-time files. A Wayland compositor makes its socket there
 * (wayland-0), and libwayland-client finds it through XDG_RUNTIME_DIR and WAYLAND_DISPLAY. On TouhouOS /run is a directory of the RAM root (kernel/fs/layout.c), so
 * the directory is in memory as the specification wants and AF_UNIX sockets can be made in it.
 *
 * Who calls what: whoever starts a session as root, before it becomes the user (init for the console and the desktop, login for the text door, sshd for a remote
 * session), calls gap_rundir_make and then gap_session_env. When a session has ended, init and sshd call gap_rundir_release for its user: the directory goes once
 * no process of that user is left (init's send_home has just ended every process of a resident whose console session closed, so that one goes within moments; a
 * user whose ssh session is still open keeps it). After the text door's session init does not know who it was and sweeps (gap_rundir_sweep: every user without a
 * process). A session of the same user that starts in the microseconds between another's mkdir and its setuid could lose its fresh directory to a sweep or a
 * release; nothing on TouhouOS starts sessions that close together. Written from the XDG Base Directory Specification (0.8) and the POSIX calls it uses. */
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <dirent.h>
#include <fcntl.h>
#include <unistd.h>
#include <time.h>
#include <sys/stat.h>
#include <gensokyo.h>

#define RUNDIR_BASE "/run/user"

static bool all_digits(const char *s) {
    if (!*s) return false;
    for (; *s; s++) if (*s < '0' || *s > '9') return false;
    return true;
}

int gap_rundir_make(unsigned uid, unsigned gid, char *path, unsigned long n) {
    struct stat st;
    if (mkdir(RUNDIR_BASE, 0755) < 0 && errno != EEXIST) return -1;
    if (lstat(RUNDIR_BASE, &st) < 0 || !S_ISDIR(st.st_mode) || st.st_uid != 0) { errno = ENOTDIR; return -1; }    /* only root's own directory will do */
    if ((st.st_mode & 07777) != 0755 && chmod(RUNDIR_BASE, 0755) < 0) return -1;     /* every user passes through it to their own (whatever the umask was) */
    char p[64];
    snprintf(p, sizeof p, RUNDIR_BASE "/%u", uid);
    if (lstat(p, &st) == 0 && !S_ISDIR(st.st_mode)) unlink(p);                /* a file or a link in its place (only root can put one there): not the user's directory */
    if (mkdir(p, 0700) < 0 && errno != EEXIST) return -1;
    if (lstat(p, &st) < 0 || !S_ISDIR(st.st_mode)) { errno = ENOTDIR; return -1; }
    if ((st.st_uid != uid || st.st_gid != gid) && chown(p, uid, gid) < 0) return -1;     /* a second session of the same user keeps what is in it */
    if ((st.st_mode & 07777) != 0700 && chmod(p, 0700) < 0) return -1;
    if (path && n) snprintf(path, n, "%s", p);
    return 0;
}

/* Removes the tree at path without following a symbolic link anywhere (a link is removed, never what it names). depth: how far down it may still go. */
static void remove_tree(const char *path, int depth) {
    struct stat st;
    if (lstat(path, &st) < 0) return;
    if (!S_ISDIR(st.st_mode) || depth <= 0) {
        unlink(path);
        return;
    }
    DIR *d = opendir(path);
    if (d) {
        struct dirent *e;
        while ((e = readdir(d))) {
            if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
            char sub[512];
            if (snprintf(sub, sizeof sub, "%s/%s", path, e->d_name) >= (int)sizeof sub) continue;
            remove_tree(sub, depth - 1);
        }
        closedir(d);
    }
    rmdir(path);
}

/* The user ids that have a process now (the native /proc/PID/status line "Uid:"), as a small set. A zombie does not count: it has ended and only waits for its
 * parent to collect its status (init, for the orphans of a closed session). */
static int live_uids(unsigned *uids, int max) {
    int n = 0;
    DIR *d = opendir("/proc");
    if (!d) return -1;
    struct dirent *e;
    while ((e = readdir(d))) {
        if (!all_digits(e->d_name)) continue;
        char path[64], buf[256];
        snprintf(path, sizeof path, "/proc/%s/status", e->d_name);
        int fd = open(path, O_RDONLY);
        if (fd < 0) continue;
        ssize_t r = read(fd, buf, sizeof buf - 1);
        close(fd);
        if (r <= 0) continue;
        buf[r] = 0;
        char *st = strstr(buf, "State:");
        if (st && strncmp(st + 6 + strspn(st + 6, " \t"), "Z", 1) == 0) continue;
        char *u = strstr(buf, "Uid:");
        if (!u) continue;
        unsigned uid = (unsigned)strtoul(u + 4, NULL, 10);
        bool known = false;
        for (int i = 0; i < n; i++) if (uids[i] == uid) known = true;
        if (!known && n < max) uids[n++] = uid;
    }
    closedir(d);
    return n;
}

static bool uid_live(unsigned uid) {
    unsigned uids[256];
    int n = live_uids(uids, 256);
    for (int i = 0; i < n; i++) if (uids[i] == uid) return true;
    return n < 0;                                                           /* no /proc to ask: keep it */
}

int gap_rundir_release(unsigned uid, int wait_ms) {
    char p[64];
    struct stat st;
    snprintf(p, sizeof p, RUNDIR_BASE "/%u", uid);
    if (lstat(p, &st) < 0) return 1;                                        /* nothing there: gone already */
    for (int waited = 0; uid_live(uid); waited += 20) {                     /* the processes a closed session was ended with take a moment to go */
        if (waited >= wait_ms) return 0;
        struct timespec ts = { 0, 20 * 1000000L };
        nanosleep(&ts, NULL);
    }
    remove_tree(p, 16);
    return 1;
}

int gap_rundir_sweep(void) {
    unsigned uids[256];
    int n = live_uids(uids, 256);
    if (n < 0) return -1;
    DIR *d = opendir(RUNDIR_BASE);
    if (!d) return 0;
    int removed = 0;
    struct dirent *e;
    while ((e = readdir(d))) {
        if (!all_digits(e->d_name)) continue;
        unsigned uid = (unsigned)strtoul(e->d_name, NULL, 10);
        bool live = false;
        for (int i = 0; i < n; i++) if (uids[i] == uid) live = true;
        if (live) continue;
        char p[64];
        snprintf(p, sizeof p, RUNDIR_BASE "/%s", e->d_name);
        remove_tree(p, 16);
        removed++;
    }
    closedir(d);
    return removed;
}

void gap_session_env(unsigned uid, const char *type) {
    char p[64];
    struct stat st;
    snprintf(p, sizeof p, RUNDIR_BASE "/%u", uid);
    if (lstat(p, &st) == 0 && S_ISDIR(st.st_mode) && st.st_uid == uid) setenv("XDG_RUNTIME_DIR", p, 1);
    else unsetenv("XDG_RUNTIME_DIR");                                       /* no directory, no variable: a program falls back as the specification says */
    setenv("XDG_SESSION_TYPE", type, 1);
    if (!strcmp(type, "wayland")) setenv("WAYLAND_DISPLAY", "wayland-0", 1);   /* the bridge's socket in that directory (docs/WAYLAND.md) */
    else unsetenv("WAYLAND_DISPLAY");
}
