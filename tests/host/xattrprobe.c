/*
 * xattrprobe: the extended-attribute calls of Linux (getxattr(2), lgetxattr, fgetxattr, listxattr(2), llistxattr, flistxattr), one line of output per call, for
 * tests/case_ext4.py. It is built in WSL as a static Linux program (gcc -static) and runs in the TouhouOS guest through `linux`, and the same binary runs on WSL's Linux, the oracle.
 *
 *   xattrprobe OP PATH [NAME] [OP PATH [NAME]] ...
 *     get lget fget PATH NAME     the value (a buffer of 65536 bytes)        -> "OP PATH NAME = LENGTH HEX" or "OP PATH NAME = -1 errno N"
 *     getsize PATH NAME           getxattr with size 0 (the value's length)
 *     getsmall PATH NAME          getxattr with a buffer of 1 byte (ERANGE when the value is longer)
 *     list llist flist PATH       the names, sorted, comma-separated          -> "OP PATH = LENGTH name1,name2,..." or "OP PATH = -1 errno N"
 *     listsize PATH               listxattr with size 0
 */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/xattr.h>
#include <unistd.h>

static char buf[65536];

static int cmp(const void *a, const void *b) { return strcmp(*(char *const *)a, *(char *const *)b); }

int main(int argc, char **argv) {
    int i = 1;
    while (i + 1 < argc) {
        const char *op = argv[i], *path = argv[i + 1];
        ssize_t n;
        if (!strncmp(op, "get", 3) || !strcmp(op, "lget") || !strcmp(op, "fget")) {
            if (i + 2 >= argc) return 2;
            const char *name = argv[i + 2];
            i += 3;
            if (!strcmp(op, "get")) n = getxattr(path, name, buf, sizeof buf);
            else if (!strcmp(op, "lget")) n = lgetxattr(path, name, buf, sizeof buf);
            else if (!strcmp(op, "getsize")) n = getxattr(path, name, NULL, 0);
            else if (!strcmp(op, "getsmall")) n = getxattr(path, name, buf, 1);
            else {
                int fd = open(path, O_RDONLY);
                n = fd < 0 ? -1 : fgetxattr(fd, name, buf, sizeof buf);
                if (fd >= 0) { int e = errno; close(fd); errno = e; }
            }
            if (n < 0) { printf("%s %s %s = -1 errno %d\n", op, path, name, errno); continue; }
            printf("%s %s %s = %zd ", op, path, name, n);
            if (strcmp(op, "getsize")) for (ssize_t k = 0; k < n; k++) printf("%02x", (unsigned char)buf[k]);
            printf("\n");
        } else {
            i += 2;
            if (!strcmp(op, "list")) n = listxattr(path, buf, sizeof buf);
            else if (!strcmp(op, "llist")) n = llistxattr(path, buf, sizeof buf);
            else if (!strcmp(op, "listsize")) n = listxattr(path, NULL, 0);
            else {
                int fd = open(path, O_RDONLY);
                n = fd < 0 ? -1 : flistxattr(fd, buf, sizeof buf);
                if (fd >= 0) { int e = errno; close(fd); errno = e; }
            }
            if (n < 0) { printf("%s %s = -1 errno %d\n", op, path, errno); continue; }
            printf("%s %s = %zd ", op, path, n);
            if (strcmp(op, "listsize")) {
                char *names[4096];
                int k = 0;
                for (ssize_t o = 0; o < n && k < 4096; o += (ssize_t)strlen(buf + o) + 1) names[k++] = buf + o;
                qsort(names, (size_t)k, sizeof *names, cmp);
                for (int j = 0; j < k; j++) printf("%s%s", j ? "," : "", names[j]);
            }
            printf("\n");
        }
    }
    fflush(stdout);
    return 0;
}
