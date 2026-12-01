/* ext4ops_run: the operation scripts of tests/host/ext4ops.py, done through the system calls (docs/EXT4.md "Writing").
 *
 * The host tests give a script to `ext4tool --rw ops`, which calls the writer directly. This program is the same script's other road: a static Linux program that
 * TouhouOS runs with its Linux personality, so every operation goes through the system call, the VFS, the ext4 driver's glue and then the writer, on a volume
 * mounted -o rw (tests/case_ext4.py, ext4_write_randomized_through_system_calls). ext4ops.py --guest-prepare builds it (gcc -static, in WSL) and puts it on
 * a small ext4 volume with the script, the pool and Linux's answers.
 *
 *   ext4ops_run BASE SCRIPT POOL [EXPECTED]
 *
 * BASE is put before every path of the script (the mount point). One line per operation on stdout, "N ANSWER" (0, a byte count or -errno, as ext4tool prints);
 * with EXPECTED (one line per operation: what Linux answered, and where a running TouhouOS is known to answer otherwise for a reason outside the ext4 driver,
 * that answer or "fails": ext4ops.py writes it) only the operations whose answer differs are printed, then a summary line, and the status is 1 when any differed. The operations and their meaning are ext4ops.Model.apply's: create (O_CREAT|O_EXCL, then the mode), mkdir (then the mode),
 * symlink, link (the link itself, not what it points to), unlink, rmdir, rename, write (open, pwrite, close), truncate, chmod, chown (lchown), utime (seconds),
 * open/writeh/close (a descriptor kept between lines, by handle), sync and remount (here: sync). Written from the system calls' manual pages. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#define MAXF 8
#define HANDLES 64

static const char *base;
static unsigned char *pool;
static long pool_n;
static int fds[HANDLES];

static const char *at(const char *p, char *buf, size_t n) {
    snprintf(buf, n, "%s%s", base, p);
    return buf;
}

static long err(void) { return -(long)errno; }

static long do_op(char **a, int na) {
    static char b1[16384], b2[16384];
    const char *op = a[0];
    if (!strcmp(op, "create") && na >= 3) {
        int fd = open(at(a[1], b1, sizeof b1), O_CREAT | O_EXCL | O_WRONLY, 0644);
        if (fd < 0) return err();
        long r = fchmod(fd, (mode_t)(strtoul(a[2], NULL, 8) & 07777)) ? err() : 0;
        close(fd);
        return r;
    }
    if (!strcmp(op, "mkdir") && na >= 3) {
        if (mkdir(at(a[1], b1, sizeof b1), 0755)) return err();
        return chmod(b1, (mode_t)(strtoul(a[2], NULL, 8) & 07777)) ? err() : 0;
    }
    if (!strcmp(op, "symlink") && na >= 3) return symlink(a[1], at(a[2], b1, sizeof b1)) ? err() : 0;
    if (!strcmp(op, "link") && na >= 3) return linkat(AT_FDCWD, at(a[1], b1, sizeof b1), AT_FDCWD, at(a[2], b2, sizeof b2), 0) ? err() : 0;
    if (!strcmp(op, "unlink") && na >= 2) return unlink(at(a[1], b1, sizeof b1)) ? err() : 0;
    if (!strcmp(op, "rmdir") && na >= 2) return rmdir(at(a[1], b1, sizeof b1)) ? err() : 0;
    if (!strcmp(op, "rename") && na >= 3) return rename(at(a[1], b1, sizeof b1), at(a[2], b2, sizeof b2)) ? err() : 0;
    if ((!strcmp(op, "write") || !strcmp(op, "writeh")) && na >= 5) {
        long off = strtol(a[2], NULL, 10), n = strtol(a[3], NULL, 10), po = strtol(a[4], NULL, 10);
        if (po < 0 || n < 0 || po + n > pool_n) return -EINVAL;
        if (op[5] == 'h') {
            int h = atoi(a[1]);
            if (h < 0 || h >= HANDLES || fds[h] < 0) return -EBADF;
            ssize_t r = pwrite(fds[h], pool + po, (size_t)n, off);
            return r < 0 ? err() : (long)r;
        }
        int fd = open(at(a[1], b1, sizeof b1), O_WRONLY);
        if (fd < 0) return err();
        ssize_t r = pwrite(fd, pool + po, (size_t)n, off);
        long rv = r < 0 ? err() : (long)r;
        close(fd);
        return rv;
    }
    if (!strcmp(op, "truncate") && na >= 3) return truncate(at(a[1], b1, sizeof b1), strtoll(a[2], NULL, 10)) ? err() : 0;
    if (!strcmp(op, "chmod") && na >= 3) return chmod(at(a[1], b1, sizeof b1), (mode_t)(strtoul(a[2], NULL, 8) & 07777)) ? err() : 0;
    if (!strcmp(op, "chown") && na >= 4) return lchown(at(a[1], b1, sizeof b1), (uid_t)strtoul(a[2], NULL, 10), (gid_t)strtoul(a[3], NULL, 10)) ? err() : 0;
    if (!strcmp(op, "utime") && na >= 4) {
        struct timespec t[2] = {{strtoll(a[2], NULL, 10), 0}, {strtoll(a[3], NULL, 10), 0}};
        return utimensat(AT_FDCWD, at(a[1], b1, sizeof b1), t, 0) ? err() : 0;
    }
    if (!strcmp(op, "open") && na >= 3) {
        int h = atoi(a[1]);
        if (h < 0 || h >= HANDLES) return -EINVAL;
        int fd = open(at(a[2], b1, sizeof b1), O_RDWR);
        if (fd < 0) return err();
        if (fds[h] >= 0) close(fds[h]);
        fds[h] = fd;
        return 0;
    }
    if (!strcmp(op, "close") && na >= 2) {
        int h = atoi(a[1]);
        if (h < 0 || h >= HANDLES || fds[h] < 0) return -EBADF;
        close(fds[h]);
        fds[h] = -1;
        return 0;
    }
    if (!strcmp(op, "sync") || !strcmp(op, "remount")) {
        sync();
        return 0;
    }
    fprintf(stderr, "ext4ops_run: unknown operation %s\n", op);
    exit(2);
}

int main(int argc, char **argv) {
    if (argc != 4 && argc != 5) {
        fprintf(stderr, "usage: ext4ops_run BASE SCRIPT POOL [EXPECTED]\n");
        return 2;
    }
    base = argv[1];
    FILE *pf = fopen(argv[3], "rb");
    if (!pf) { perror(argv[3]); return 2; }
    fseek(pf, 0, SEEK_END);
    pool_n = ftell(pf);
    fseek(pf, 0, SEEK_SET);
    pool = malloc(pool_n ? (size_t)pool_n : 1);
    if (!pool || fread(pool, 1, (size_t)pool_n, pf) != (size_t)pool_n) { fprintf(stderr, "ext4ops_run: cannot read the pool\n"); return 2; }
    fclose(pf);
    FILE *sf = fopen(argv[2], "rb");
    if (!sf) { perror(argv[2]); return 2; }
    FILE *ef = argc == 5 ? fopen(argv[4], "rb") : NULL;
    if (argc == 5 && !ef) { perror(argv[4]); return 2; }
    for (int i = 0; i < HANDLES; i++) fds[i] = -1;
    static char line[65536], shown[65536];
    long n = 0, differ = 0, known = 0;
    while (fgets(line, sizeof line, sf)) {
        size_t len = strlen(line);
        if (len && line[len - 1] == '\n') line[--len] = 0;
        if (!len) continue;
        n++;
        memcpy(shown, line, len + 1);
        char *a[MAXF];
        int na = 0;
        for (char *s = line; na < MAXF; ) {
            a[na++] = s;
            char *t = strchr(s, '\t');
            if (!t) break;
            *t = 0;
            s = t + 1;
        }
        long r = do_op(a, na);
        if (!ef) {
            printf("%ld %ld\n", n, r);
            continue;
        }
        char eline[128], alt[32] = "";
        long want;
        int k = fgets(eline, sizeof eline, ef) ? sscanf(eline, "%ld %31s", &want, alt) : 0;
        if (k < 1) { fprintf(stderr, "ext4ops_run: EXPECTED ends at operation %ld\n", n); return 2; }
        if (r == want) continue;
        if (k == 2 && (!strcmp(alt, "fails") ? r < 0 : r == strtol(alt, NULL, 10))) {     /* where the VFS is known to answer otherwise (ext4ops.vfs_difference) */
            known++;
            continue;
        }
        if (differ < 40) {
            for (char *c = shown; *c; c++) if (*c == '\t') *c = ' ';
            printf("operation %ld (%.200s): %ld, Linux %ld\n", n, shown, r, want);
        }
        differ++;
    }
    if (ef) printf("ext4ops_run: %ld operations, %ld answers differ from Linux's (and %ld where the VFS is known to answer otherwise)\n", n, differ, known);
    return differ ? 1 : 0;
}
