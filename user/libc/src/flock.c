/* flock(2) of the native personality (SYS_flock; kernel/fs/filelock.c). fcntl's record locks need no wrapper of their own: fcntl() passes the struct flock. */
#include "syscall_priv.h"
#include <sys/file.h>

int flock(int fd, int operation) { return (int)__ret(__sc2(SYS_flock, fd, operation)); }
