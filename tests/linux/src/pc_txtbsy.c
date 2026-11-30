/* Running programs and writers (ETXTBSY; docs/PAGECACHE.md): which opens, truncations and executions of a running program's file Linux refuses, from open(2),
 * truncate(2), execve(2) and mmap(2). What a real Linux prints is tests/linux/golden/pc_txtbsy.txt.
 *     pc_txtbsy            the facts
 *     pc_txtbsy run FD     (what the children exec) writes one byte to FD, then runs until its standard input closes
 *     pc_txtbsy X.sh       (a script's interpreter) exits 0 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

static const char *prog = "/tmp/pc_txtbsy.prog", *other = "/tmp/pc_txtbsy.other", *spare = "/tmp/pc_txtbsy.new", *script = "/tmp/pc_txtbsy.sh";

static const char *res(int ok) {
    if (ok) return "ok";
    switch (errno) {
    case ETXTBSY: return "ETXTBSY";
    case EACCES: return "EACCES";
    case ENOENT: return "ENOENT";
    case EINVAL: return "EINVAL";
    case EBADF: return "EBADF";
    case ENOEXEC: return "ENOEXEC";
    default: return "other";
    }
}
static void fact(const char *what, const char *v) { printf("%s: %s\n", what, v); fflush(stdout); }
static const char *try_open(const char *path, int flags) {
    int fd = open(path, flags);
    const char *r = res(fd >= 0);
    if (fd >= 0) close(fd);
    return r;
}

static int copy(const char *from, const char *to) {
    int in = open(from, O_RDONLY), out = open(to, O_WRONLY | O_CREAT | O_TRUNC, 0755);
    char buf[65536];
    ssize_t n;
    if (in < 0 || out < 0) return -1;
    while ((n = read(in, buf, sizeof buf)) > 0)
        if (write(out, buf, (size_t)n) != n) return -1;
    close(in);
    close(out);
    return n < 0 ? -1 : 0;
}

/* Starts `path run FD`: its pid once it runs (it wrote its byte), with *in_w the write end of its standard input; -1 with errno when the execve failed. */
static pid_t start(const char *path, int *in_w) {
    int ready[2], in[2];
    if (pipe(ready) || pipe(in)) return -1;
    pid_t pid = fork();
    if (pid == 0) {
        dup2(in[0], 0);
        close(in[1]);
        close(ready[0]);
        char fd[16];
        snprintf(fd, sizeof fd, "%d", ready[1]);
        char *args[] = { (char *)path, "run", fd, NULL };
        execv(path, args);
        _exit(100 + errno);
    }
    close(ready[1]);
    close(in[0]);
    char c;
    ssize_t n = read(ready[0], &c, 1);
    close(ready[0]);
    *in_w = in[1];
    if (n == 1) return pid;
    int st = 0;
    waitpid(pid, &st, 0);
    close(in[1]);
    errno = WIFEXITED(st) && WEXITSTATUS(st) >= 100 ? WEXITSTATUS(st) - 100 : 0;
    return -1;
}
static void stop(pid_t pid, int in_w) {
    int st;
    close(in_w);
    waitpid(pid, &st, 0);
}
static const char *exec_once(const char *path) {                /* start and stop: "ok" or the execve's error */
    int in_w;
    pid_t pid = start(path, &in_w);
    if (pid < 0) return res(0);
    stop(pid, in_w);
    return "ok";
}
static const char *run_status(const char *path) {               /* a plain fork + execve + wait: "ok" when it exited 0, else the execve's error */
    pid_t pid = fork();
    if (pid == 0) {
        char *args[] = { (char *)path, NULL };
        execv(path, args);
        _exit(100 + errno);
    }
    int st = 0;
    waitpid(pid, &st, 0);
    if (WIFEXITED(st) && WEXITSTATUS(st) == 0) return "ok";
    errno = WIFEXITED(st) && WEXITSTATUS(st) >= 100 ? WEXITSTATUS(st) - 100 : 0;
    return res(0);
}

int main(int argc, char **argv) {
    if (argc > 2 && !strcmp(argv[1], "run")) {
        int fd = atoi(argv[2]);
        char c = 1, b;
        if (write(fd, &c, 1) != 1) return 1;
        close(fd);
        while (read(0, &b, 1) > 0) {}
        return 0;
    }
    if (argc == 2 && strstr(argv[1], ".sh")) return 0;
    unlink(prog); unlink(other); unlink(spare); unlink(script);
    fact("copy of this program", res(copy(argv[0], prog) == 0));

    /* execve of a file that is open for writing */
    int w = open(prog, O_WRONLY);
    fact("execve while this process has it open for writing", exec_once(prog));
    close(w);
    int opened[2], release[2];
    if (pipe(opened) || pipe(release)) return 1;
    pid_t holder = fork();
    if (holder == 0) {
        int fd = open(prog, O_WRONLY);
        char b = 1;
        close(release[1]);
        if (write(opened[1], &b, 1) != 1) _exit(1);
        if (read(release[0], &b, 1) < 0) _exit(1);
        close(fd);
        _exit(0);
    }
    char b;
    close(opened[1]);
    close(release[0]);
    if (read(opened[0], &b, 1) != 1) return 1;
    fact("execve while another process has it open for writing", exec_once(prog));
    close(release[1]);
    waitpid(holder, NULL, 0);
    fact("execve after the writers closed it", exec_once(prog));

    /* while it runs */
    int in_w;
    pid_t pid = start(prog, &in_w);
    fact("the copy runs", res(pid > 0));
    if (pid < 0) return 1;
    fact("open O_WRONLY", try_open(prog, O_WRONLY));
    fact("open O_RDWR", try_open(prog, O_RDWR));
    fact("open O_WRONLY|O_APPEND", try_open(prog, O_WRONLY | O_APPEND));
    fact("open O_RDONLY|O_TRUNC", try_open(prog, O_RDONLY | O_TRUNC));
    fact("open O_RDONLY", try_open(prog, O_RDONLY));
    fact("truncate", res(truncate(prog, 0) == 0));
    fact("a second copy runs beside it", exec_once(prog));
    int fd = open(spare, O_WRONLY | O_CREAT | O_TRUNC, 0755);
    if (fd < 0 || write(fd, "spare\n", 6) != 6) return 1;
    close(fd);
    fact("rename of another file over it", res(rename(spare, prog) == 0));
    fact("open O_WRONLY of the name now (the other file)", try_open(prog, O_WRONLY));
    stop(pid, in_w);

    fact("copy again", res(copy(argv[0], prog) == 0));
    pid = start(prog, &in_w);
    fact("unlink while it runs", res(unlink(prog) == 0));
    stop(pid, in_w);
    fact("copy once more", res(copy(argv[0], prog) == 0));
    fact("run it to the end", exec_once(prog));
    fact("open O_WRONLY after it ended", try_open(prog, O_WRONLY));
    fact("truncate after it ended", res(truncate(prog, 0) == 0));

    /* shared mappings */
    fact("another copy", res(copy(argv[0], other) == 0));
    fd = open(other, O_RDWR);
    void *m = fd < 0 ? MAP_FAILED : mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (fd >= 0) close(fd);
    fact("a writable MAP_SHARED mapping of it, descriptor closed", res(m != MAP_FAILED));
    fact("execve while that mapping exists", exec_once(other));
    if (m != MAP_FAILED) munmap(m, 4096);
    fact("execve after munmap", exec_once(other));
    fd = open(other, O_RDONLY);
    m = fd < 0 ? MAP_FAILED : mmap(NULL, 4096, PROT_READ, MAP_SHARED, fd, 0);
    if (fd >= 0) close(fd);
    fact("execve while a read-only MAP_SHARED mapping exists", exec_once(other));
    if (m != MAP_FAILED) munmap(m, 4096);

    /* a script: the script itself must not be open for writing either */
    fact("a copy for the script's interpreter", res(copy(argv[0], prog) == 0));
    fd = open(script, O_WRONLY | O_CREAT | O_TRUNC, 0755);
    char line[256];
    int len = snprintf(line, sizeof line, "#!%s\n", prog);
    if (fd < 0 || write(fd, line, (size_t)len) != len) return 1;
    fact("execve of a script while it is open for writing", run_status(script));
    close(fd);
    fact("execve of the script once it is closed", run_status(script));
    unlink(prog); unlink(other); unlink(script);
    fact("done", "ok");
    return 0;
}
