/* Prints the facts of the message structures and constants that the native personality shares with Linux (docs/WAYLAND.md, phase W0): built once against
 * glibc's headers and once against the project's own (user/libc/include, shared), the two outputs must be equal (tests/host/test_msghdr_abi.py). */
#ifdef __linux__
#define _GNU_SOURCE
#endif
#include <stddef.h>
#include <stdio.h>
#include <sys/socket.h>
#include <sys/uio.h>

#define F(s, m) printf("offsetof(%s, %s) = %zu\n", #s, #m, offsetof(struct s, m))

int main(void) {
    printf("sizeof(struct msghdr) = %zu\n", sizeof(struct msghdr));
    F(msghdr, msg_name); F(msghdr, msg_namelen); F(msghdr, msg_iov); F(msghdr, msg_iovlen);
    F(msghdr, msg_control); F(msghdr, msg_controllen); F(msghdr, msg_flags);
    printf("sizeof(struct cmsghdr) = %zu\n", sizeof(struct cmsghdr));
    F(cmsghdr, cmsg_len); F(cmsghdr, cmsg_level); F(cmsghdr, cmsg_type);
    printf("sizeof(struct iovec) = %zu\n", sizeof(struct iovec));
    F(iovec, iov_base); F(iovec, iov_len);
    printf("sizeof(struct ucred) = %zu\n", sizeof(struct ucred));
    F(ucred, pid); F(ucred, uid); F(ucred, gid);
    for (size_t n = 0; n <= 17; n++) printf("CMSG_LEN(%zu) = %zu, CMSG_SPACE(%zu) = %zu\n", n, (size_t)CMSG_LEN(n), n, (size_t)CMSG_SPACE(n));
    printf("SOL_SOCKET = %d, SCM_RIGHTS = %d, SCM_CREDENTIALS = %d, SO_PASSCRED = %d\n", SOL_SOCKET, SCM_RIGHTS, SCM_CREDENTIALS, SO_PASSCRED);
    printf("MSG_PEEK = %#x, MSG_CTRUNC = %#x, MSG_TRUNC = %#x, MSG_DONTWAIT = %#x, MSG_WAITALL = %#x, MSG_NOSIGNAL = %#x, MSG_CMSG_CLOEXEC = %#x\n",
           MSG_PEEK, MSG_CTRUNC, MSG_TRUNC, MSG_DONTWAIT, MSG_WAITALL, MSG_NOSIGNAL, (unsigned)MSG_CMSG_CLOEXEC);
    /* a control buffer with two messages: CMSG_FIRSTHDR and CMSG_NXTHDR walk it the same way */
    union { char buf[CMSG_SPACE(sizeof(int)) + CMSG_SPACE(3 * sizeof(int))]; struct cmsghdr align; } u;
    struct msghdr m = { 0 };
    m.msg_control = u.buf;
    m.msg_controllen = sizeof u.buf;
    struct cmsghdr *c = CMSG_FIRSTHDR(&m);
    c->cmsg_len = CMSG_LEN(sizeof(int));
    c = CMSG_NXTHDR(&m, c);
    printf("second header at %td\n", c ? (char *)c - u.buf : -1);
    if (c) {
        c->cmsg_len = CMSG_LEN(3 * sizeof(int));
        c = CMSG_NXTHDR(&m, c);
        printf("third header: %s\n", c ? "present" : "none");
    }
    return 0;
}
