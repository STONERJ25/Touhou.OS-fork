#ifndef _FCNTL_H
#define _FCNTL_H
#include <sys/types.h>
#include <abi.h>
int open(const char *path, int flags, ...);
int creat(const char *path, mode_t mode);
int fcntl(int fd, int cmd, ...);

/* fcntl(fd, F_GETLK / F_SETLK / F_SETLKW, &lock): advisory record locks of the process (abi.h has the commands and types; the kernel's table is the one Linux
 * programs use, so a lock here and dpkg's lock meet). The same layout as struct gflock. */
struct flock {
    short l_type;               /* F_RDLCK, F_WRLCK, F_UNLCK */
    short l_whence;             /* SEEK_SET, SEEK_CUR, SEEK_END */
    off_t l_start;
    off_t l_len;                /* 0: to the end of the file */
    pid_t l_pid;                /* F_GETLK: the owner of the lock in the way (-1 for a lock of an open file) */
};
#endif
