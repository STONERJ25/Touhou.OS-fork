#ifndef _SYS_UIO_H
#define _SYS_UIO_H
#include <sys/types.h>

/* One buffer of a vectored transfer (POSIX <sys/uio.h>); the layout is the System V x86-64 one, which the kernel's sendmsg and recvmsg read (shared/syscall.h). */
struct iovec {
    void  *iov_base;
    size_t iov_len;
};

#endif
