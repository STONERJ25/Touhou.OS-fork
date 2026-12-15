/* fairytrick: tries the tricks a user could play on a fairyd that runs as root (the login screen's), for the tests (docs/DESKTOP.md, "Who may talk to
 * fairyd"; tests/case_wayland_bridge.py, fairies_root_server_refuses_tricks).
 *
 *   fairytrick TARGET [FOREIGN]   TARGET is a file the tricks aim at (the tests use /etc/shadow); FOREIGN, a file in /tmp/fairy of another user
 *   fairytrick --screenshot       asks for the default screenshot (FM_SCREENSHOT ""), waits for /tmp/screenshot.ppm and says whose file it is
 *
 * It speaks the Fairies protocol itself (libfairy never names such paths) and reports one line a trick:
 *   door      whether the server answers HELLO at all (a root fairyd closes the connection of anybody but root)
 *   buffer    a window whose buffer is a link in /tmp/fairy to TARGET: FE_ERROR wanted
 *   cursor    a cursor image from such a link: the link must still be there afterwards (a refused file is not consumed)
 *   clip      the larger clipboard from such a link: what FM_CLIPBOARD_GET answers must not be TARGET's first line
 *   subdir    the same three through a directory name (/tmp/fairy/<dir>/<file>, <dir> a link to TARGET's directory): all refused
 *   foreign   the same three with FOREIGN, a plain file of another user: refused, and the file is still there afterwards
 * "refused" or "ACCEPTED" ends each line; status 0 when every trick was refused. Lives in /ScarletDevilMansion/lib/kernel-tests. */
#include <errno.h>
#include <fcntl.h>
#include <fairy.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <libgen.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>

static int g_fd = -1;
static uint32_t g_serial;
static uint8_t g_in[FAIRY_MSG_MAX * 2];
static size_t g_in_len;

static bool send_msg(uint16_t type, uint32_t win, const void *p, size_t n) {
    uint8_t buf[FAIRY_MSG_MAX];
    FairyHdr h = { (uint32_t)(sizeof h + n), type, 0, win, ++g_serial };
    memcpy(buf, &h, sizeof h);
    if (n) memcpy(buf + sizeof h, p, n);
    return write(g_fd, buf, h.size) == (ssize_t)h.size;
}

/* The next message of one of the types wanted (others are skipped); its payload into out. 0 when none came within ms, -1 when the connection ended. */
static int wait_msg(uint16_t want1, uint16_t want2, void *out, size_t cap, uint32_t *win, int ms) {
    for (;;) {
        while (g_in_len >= sizeof(FairyHdr)) {
            FairyHdr h;
            memcpy(&h, g_in, sizeof h);
            if (h.size < sizeof h || h.size > FAIRY_MSG_MAX) return -1;
            if (g_in_len < h.size) break;
            int got = 0;
            if (h.type == want1 || h.type == want2) {
                size_t n = h.size - sizeof h < cap ? h.size - sizeof h : cap;
                memcpy(out, g_in + sizeof h, n);
                if (win) *win = h.win;
                got = h.type;
            }
            memmove(g_in, g_in + h.size, g_in_len - h.size);
            g_in_len -= h.size;
            if (got) return got;
        }
        struct pollfd pf = { g_fd, POLLIN, 0 };
        if (poll(&pf, 1, ms) <= 0) return 0;
        ssize_t r = read(g_fd, g_in + g_in_len, sizeof g_in - g_in_len);
        if (r <= 0) return -1;
        g_in_len += (size_t)r;
    }
}

static int g_refused, g_accepted;
static void report(const char *what, bool refused, const char *detail) {
    printf("fairytrick: %-8s %s%s%s\n", what, refused ? "refused" : "ACCEPTED", detail[0] ? ": " : "", detail);
    if (refused) g_refused++; else g_accepted++;
}

/* a window with a proper buffer of ours, for the requests that need one */
static uint32_t own_window(void) {
    char path[64];
    snprintf(path, sizeof path, "%s/trick-%d-own.buf", FAIRY_SHM_DIR, (int)getpid());
    int fd = open(path, O_RDWR | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
    if (fd < 0 || ftruncate(fd, 16 * 16 * 4) < 0) return 0;
    close(fd);
    FmCreate cr;
    memset(&cr, 0, sizeof cr);
    cr.w = cr.h = 16;
    cr.flags = FW_NO_DECOR | FW_SKIP_TASKS;
    cr.x = cr.y = 0;
    snprintf(cr.title, sizeof cr.title, "fairytrick");
    snprintf(cr.shm, sizeof cr.shm, "%s", path);
    send_msg(FM_CREATE, 0, &cr, sizeof cr);
    uint8_t buf[256];
    uint32_t win = 0;
    return wait_msg(FE_CREATED, FE_ERROR, buf, sizeof buf, &win, 3000) == FE_CREATED ? win : 0;
}

static void try_buffer(const char *what, const char *path) {
    FmCreate cr;
    memset(&cr, 0, sizeof cr);
    cr.w = cr.h = 16;
    cr.flags = FW_NO_DECOR | FW_SKIP_TASKS;
    snprintf(cr.shm, sizeof cr.shm, "%s", path);
    send_msg(FM_CREATE, 0, &cr, sizeof cr);
    uint8_t buf[256];
    int r = wait_msg(FE_CREATED, FE_ERROR, buf, sizeof buf, NULL, 3000);
    report(what, r != FE_CREATED, r == FE_ERROR ? "FE_ERROR" : r == FE_CREATED ? "a window with that buffer" : "no answer");
}

static void try_cursor(const char *what, uint32_t win, const char *path, const char *link) {
    FmCursorImage m;
    memset(&m, 0, sizeof m);
    m.w = m.h = 16;
    m.scale = 1;
    snprintf(m.path, sizeof m.path, "%s", path);
    send_msg(FM_SET_CURSOR_IMAGE, win, &m, sizeof m);
    send_msg(FM_CLIPBOARD_GET, 0, NULL, 0);                     /* answered in order: the cursor request has been handled when this comes */
    uint8_t buf[sizeof(FeClipboard)];
    wait_msg(FE_CLIPBOARD, FE_CLIPBOARD, buf, sizeof buf, NULL, 3000);
    struct stat st;
    bool kept = lstat(link, &st) == 0;
    report(what, kept, kept ? "the link was not consumed" : "the link was taken and deleted");
}

static void try_clip(const char *what, const char *path, const char *target_first) {
    FmClipFile f;
    memset(&f, 0, sizeof f);
    f.len = 4096;
    snprintf(f.path, sizeof f.path, "%s", path);
    send_msg(FM_CLIPBOARD_SET_FILE, 0, &f, sizeof f);
    send_msg(FM_CLIPBOARD_GET, 0, NULL, 0);
    FeClipboard cb;
    memset(&cb, 0, sizeof cb);
    int r = wait_msg(FE_CLIPBOARD, FE_CLIPBOARD, &cb, sizeof cb, NULL, 3000);
    bool leaked = r == FE_CLIPBOARD && target_first[0] && cb.len >= strlen(target_first) && !memcmp(cb.data, target_first, strlen(target_first));
    char detail[96];
    snprintf(detail, sizeof detail, "the clipboard holds %u bytes%s", r == FE_CLIPBOARD ? cb.len : 0, leaked ? ", the target's first line" : "");
    report(what, !leaked, detail);
}

int main(int argc, char **argv) {
    if (argc < 2) { fprintf(stderr, "usage: fairytrick TARGET [FOREIGN]\n"); return 2; }
    const char *target = argv[1];
    signal(SIGPIPE, SIG_IGN);                                 /* a server that closes the door: a failed write, not a dead program */
    char first[64] = "";                                      /* what the target starts with, if this user may read it (to recognize a leak) */
    FILE *tf = fopen(target, "r");
    if (tf) { if (fgets(first, sizeof first, tf)) first[strcspn(first, ":")] = 0; fclose(tf); }
    if (!first[0]) snprintf(first, sizeof first, "root");      /* /etc/shadow starts with root's line */
    g_fd = socket(AF_UNIX, SOCK_STREAM, 0);
    struct sockaddr_un sa;
    memset(&sa, 0, sizeof sa);
    sa.sun_family = AF_UNIX;
    strcpy(sa.sun_path, FAIRY_SOCKET);
    if (g_fd < 0 || connect(g_fd, (struct sockaddr *)&sa, sizeof sa) < 0) { printf("fairytrick: no server (%s)\n", strerror(errno)); return 1; }
    FmHello hello;
    memset(&hello, 0, sizeof hello);
    hello.version = FAIRY_VERSION;
    hello.pid = (int32_t)getpid();
    snprintf(hello.name, sizeof hello.name, "fairytrick");
    send_msg(FM_HELLO, 0, &hello, sizeof hello);
    uint8_t buf[256];
    int r = wait_msg(FE_WELCOME, FE_WELCOME, buf, sizeof buf, NULL, 3000);
    if (r != FE_WELCOME) {
        report("door", true, r < 0 ? "the server closed the connection" : "no welcome");
        printf("fairytrick: %d refused, %d accepted\n", g_refused, g_accepted);
        return 0;
    }
    printf("fairytrick: door     open: the server answers (this user may draw here)\n");
    if (!strcmp(argv[1], "--screenshot")) {
        FmPath fp;
        memset(&fp, 0, sizeof fp);                            /* "": /tmp/screenshot.ppm and a PNG in the server user's Pictures */
        send_msg(FM_SCREENSHOT, 0, &fp, sizeof fp);
        struct stat st;
        for (int i = 0; i < 100; i++) {
            if (lstat("/tmp/screenshot.ppm", &st) == 0 && S_ISREG(st.st_mode) && st.st_size > 0) {
                printf("fairytrick: screenshot /tmp/screenshot.ppm is a regular file of user %d, mode %o, %ld bytes\n", (int)st.st_uid,
                       (unsigned)(st.st_mode & 07777), (long)st.st_size);
                return 0;
            }
            usleep(100000);
        }
        printf("fairytrick: screenshot: /tmp/screenshot.ppm did not come\n");
        return 1;
    }
    char link[64], name[64], dirl[64];
    int pid = (int)getpid();
    snprintf(link, sizeof link, "%s/trick-%d.lnk", FAIRY_SHM_DIR, pid);
    unlink(link);
    if (symlink(target, link) < 0) { printf("fairytrick: cannot make %s (%s)\n", link, strerror(errno)); return 1; }
    try_buffer("buffer", link);
    uint32_t win = own_window();
    if (!win) printf("fairytrick: no window of its own (the cursor trick needs one)\n");
    else try_cursor("cursor", win, link, link);
    try_clip("clip", link, first);
    char tdir[64];                                            /* /tmp/fairy/trickdir-PID -> the target's directory */
    snprintf(tdir, sizeof tdir, "%s", target);
    snprintf(dirl, sizeof dirl, "%s/trickdir-%d", FAIRY_SHM_DIR, pid);
    unlink(dirl);
    if (symlink(dirname(tdir), dirl) < 0) { printf("fairytrick: cannot make %s (%s)\n", dirl, strerror(errno)); return 1; }
    snprintf(tdir, sizeof tdir, "%s", target);
    snprintf(name, sizeof name, "%s/%s", dirl, basename(tdir));
    try_buffer("subdir-buffer", name);
    if (win) {
        FmCursorImage m;                                      /* through the directory: the target must still be there afterwards */
        memset(&m, 0, sizeof m);
        m.w = m.h = 16;
        m.scale = 1;
        snprintf(m.path, sizeof m.path, "%s", name);
        send_msg(FM_SET_CURSOR_IMAGE, win, &m, sizeof m);
        send_msg(FM_CLIPBOARD_GET, 0, NULL, 0);
        uint8_t cb[sizeof(FeClipboard)];
        wait_msg(FE_CLIPBOARD, FE_CLIPBOARD, cb, sizeof cb, NULL, 3000);
        struct stat st;
        bool there = lstat(target, &st) == 0;
        report("subdir-cursor", there, there ? "the target is still there" : "THE TARGET WAS DELETED");
    }
    try_clip("subdir-clip", name, first);
    if (argc > 2) {                                           /* another user's plain file: not ours to show, read or delete */
        const char *foreign = argv[2];
        try_buffer("foreign-buffer", foreign);
        if (win) try_cursor("foreign-cursor", win, foreign, foreign);
        char head[64] = "";
        FILE *ff = fopen(foreign, "r");
        if (ff) { if (!fgets(head, sizeof head, ff)) head[0] = 0; fclose(ff); }
        head[strcspn(head, "\n")] = 0;
        try_clip("foreign-clip", foreign, head);
        struct stat st;
        bool there = lstat(foreign, &st) == 0;
        report("foreign", there, there ? "the file is still there" : "THE FILE WAS DELETED");
    }
    unlink(link);
    unlink(dirl);
    printf("fairytrick: %d refused, %d accepted\n", g_refused, g_accepted);
    return g_accepted ? 1 : 0;
}
