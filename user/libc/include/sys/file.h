#ifndef _SYS_FILE_H
#define _SYS_FILE_H
#include <abi.h>

/* flock(fd, LOCK_SH | LOCK_EX | LOCK_UN, with LOCK_NB not to wait): an advisory lock on the whole file, owned by the open file (dup and fork share it), in the
 * table of every kind of file lock (kernel/fs/filelock.c): the flock of a Linux program meets it. 0, or -1 with errno (EWOULDBLOCK, EINTR, EBADF, EINVAL). */
int flock(int fd, int operation);

#endif
