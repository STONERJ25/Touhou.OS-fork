/* apt_calls: the system calls dpkg and apt make that the other probes leave out, and only what their manual pages promise (phase 4 of docs/UNIFIED_ROOT.md;
 * tests/case_linux_apt.py). What a real Linux printed is tests/linux/golden/apt_calls.txt (tools/linux-oracle.py).
 *
 * sync_file_range(2): dpkg asks for the write-back of every file it unpacks before it calls fsync, and ignores the answer. A descriptor that is not open is
 * EBADF before anything else; unknown flags, a negative offset or length and a range past the largest offset are EINVAL; a file that is not a regular file, a
 * directory, a block device or a symbolic link is ESPIPE; anything else succeeds, whatever the descriptor's access mode. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static void show(const char *what, int rc) {
    if (rc == 0) { printf("sync_file_range, %s: 0\n", what); return; }
    const char *name = errno == EINVAL ? "EINVAL" : errno == EBADF ? "EBADF" : errno == ESPIPE ? "ESPIPE" : NULL;
    if (name) printf("sync_file_range, %s: %s\n", what, name);
    else printf("sync_file_range, %s: errno %d\n", what, errno);
}

int main(void) {
    const unsigned w = SYNC_FILE_RANGE_WRITE, all = SYNC_FILE_RANGE_WAIT_BEFORE | SYNC_FILE_RANGE_WRITE | SYNC_FILE_RANGE_WAIT_AFTER;
    char path[] = "/tmp/apt_calls_XXXXXX";
    int fd = mkstemp(path);
    if (fd < 0 || write(fd, "what dpkg unpacked\n", 19) != 19) { perror("apt_calls: a file in /tmp"); return 1; }
    show("a written file", sync_file_range(fd, 0, 0, w));
    show("every flag", sync_file_range(fd, 0, 0, all));
    show("no flag", sync_file_range(fd, 0, 0, 0));
    show("a part of the file", sync_file_range(fd, 4, 6, w));
    show("past its end", sync_file_range(fd, 1 << 20, 4096, w));
    show("an unknown flag", sync_file_range(fd, 0, 0, 8));
    show("a negative offset", sync_file_range(fd, -1, 0, w));
    show("a negative length", sync_file_range(fd, 0, -1, w));
    show("a range past the largest offset", sync_file_range(fd, INT64_MAX, 1, w));
    show("the largest offset to the end", sync_file_range(fd, INT64_MAX, 0, w));
    int ro = open(path, O_RDONLY);
    show("a read-only descriptor", sync_file_range(ro, 0, 0, w));
    close(ro);
    unlink(path);
    show("a file without a name", sync_file_range(fd, 0, 0, w));
    close(fd);
    show("a closed descriptor", sync_file_range(fd, 0, 0, w));
    show("a closed descriptor and an unknown flag", sync_file_range(fd, 0, 0, 8));
    int dir = open("/tmp", O_RDONLY | O_DIRECTORY);
    show("a directory", sync_file_range(dir, 0, 0, w));
    close(dir);
    int p[2];
    if (pipe(p) != 0) { perror("apt_calls: pipe"); return 1; }
    show("a pipe", sync_file_range(p[1], 0, 0, w));
    show("a pipe and an unknown flag", sync_file_range(p[1], 0, 0, 8));
    close(p[0]);
    close(p[1]);
    int s[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, s) != 0) { perror("apt_calls: socketpair"); return 1; }
    show("a socket", sync_file_range(s[0], 0, 0, w));
    close(s[0]);
    close(s[1]);
    int null = open("/dev/null", O_WRONLY);
    show("a character device", sync_file_range(null, 0, 0, w));
    close(null);
    return 0;
}
