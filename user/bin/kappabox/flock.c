/* flock: run a command while holding a lock on a file (the shape of util-linux's flock(1), written from its manual page), in the kernel's one table of file locks
 * (kernel/fs/filelock.c): the locks of Linux programs (dpkg's on /var/lib/dpkg/lock-frontend, apt's) and these meet.
 *
 *   flock [-s|-x] [-n] [-F] FILE COMMAND [ARGUMENT...]
 *   flock [-s|-x] [-n] [-F] FILE -c COMMAND-LINE
 *
 * -s shared, -x exclusive (the default), -n do not wait (status 1 when the lock is taken), -F an fcntl(2) record lock on the whole file instead of flock(2): the
 * kind dpkg and apt take, owned by this process, which waits for the command and holds the lock until it ends. */
#include "kappabox.h"
#include <sys/file.h>

APPLET(flock) {
    int shared = 0, nowait = 0, record = 0, i = 1;
    for (; i < argc && argv[i][0] == '-' && argv[i][1] && strcmp(argv[i], "-c"); i++) {
        for (const char *o = argv[i] + 1; *o; o++) {
            if (*o == 's') shared = 1;
            else if (*o == 'x') shared = 0;
            else if (*o == 'n') nowait = 1;
            else if (*o == 'F') record = 1;
            else { kb_error("unknown option -%c (usage: flock [-s|-x] [-n] [-F] FILE COMMAND [ARGUMENT...] | flock ... FILE -c COMMAND-LINE)", *o); return 64; }
        }
    }
    if (argc - i < 2 || (!strcmp(argv[i + 1], "-c") && argc - i < 3)) {
        kb_error("usage: flock [-s|-x] [-n] [-F] FILE COMMAND [ARGUMENT...] | flock [-s|-x] [-n] [-F] FILE -c COMMAND-LINE");
        return 64;
    }
    const char *file = argv[i];
    int fd = open(file, (record && !shared ? O_RDWR : O_RDONLY) | O_CREAT | O_NOCTTY, 0666);
    if (fd < 0 && errno == EISDIR) fd = open(file, O_RDONLY);
    if (fd < 0) { kb_error("cannot open %s: %s", file, strerror(errno)); return 66; }
    int rc;
    if (record) {
        struct flock l = { .l_type = shared ? F_RDLCK : F_WRLCK, .l_whence = SEEK_SET, .l_start = 0, .l_len = 0 };
        while ((rc = fcntl(fd, nowait ? F_SETLK : F_SETLKW, &l)) < 0 && errno == EINTR) {}
    } else {
        while ((rc = flock(fd, (shared ? LOCK_SH : LOCK_EX) | (nowait ? LOCK_NB : 0))) < 0 && errno == EINTR) {}
    }
    if (rc < 0) {
        if (errno == EAGAIN) return 1;                                  /* taken, and -n: no message, as util-linux's flock */
        kb_error("cannot lock %s: %s", file, strerror(errno));
        return 1;
    }
    pid_t pid = fork();
    if (pid < 0) { kb_error("fork: %s", strerror(errno)); return 71; }
    if (pid == 0) {
        if (!strcmp(argv[i + 1], "-c")) execl("/ScarletDevilMansion/bin/gapsh", "gapsh", "-c", argv[i + 2], (char *)NULL);
        else execvp(argv[i + 1], &argv[i + 1]);
        kb_error("cannot run %s: %s", argv[i + 1], strerror(errno));
        _exit(errno == ENOENT ? 127 : 126);
    }
    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    close(fd);                                                          /* the lock goes with the descriptor */
    return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
}
