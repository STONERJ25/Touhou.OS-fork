#ifndef _SYS_SOCKET_H
#define _SYS_SOCKET_H
#include <sys/types.h>
#include <sys/uio.h>
#include <abi.h>

typedef unsigned int socklen_t;
typedef unsigned short sa_family_t;

struct sockaddr {
    sa_family_t sa_family;
    char sa_data[108];
};

struct sockaddr_storage {                       /* 128 bytes, aligned for any of the address structures (sockaddr_in6 has 32-bit fields) */
    sa_family_t ss_family;
    char __pad[118];
    unsigned long __ss_align;
};

#define SOMAXCONN 128

/* sendmsg and recvmsg (POSIX's members; the System V x86-64 layout, which is Linux's: the kernel serves both personalities with one handler, shared/syscall.h).
 * On an AF_UNIX socket the control data carries open files (SCM_RIGHTS: an array of int; at most 253 in a message) and the sender's credentials (SCM_CREDENTIALS,
 * to a socket with SO_PASSCRED). MSG_CMSG_CLOEXEC makes the descriptors that arrive close-on-exec; MSG_CTRUNC in msg_flags says some did not fit. */
struct msghdr {
    void         *msg_name;             /* the address of a datagram (sendmsg: its destination, recvmsg: its sender) or NULL */
    socklen_t     msg_namelen;
    struct iovec *msg_iov;
    size_t        msg_iovlen;
    void         *msg_control;          /* control messages: a sequence of struct cmsghdr, each followed by its data */
    size_t        msg_controllen;
    int           msg_flags;            /* recvmsg: MSG_TRUNC, MSG_CTRUNC */
};

struct cmsghdr {
    size_t cmsg_len;                    /* the header and the data, without the padding after it */
    int    cmsg_level;                  /* SOL_SOCKET */
    int    cmsg_type;                   /* SCM_RIGHTS, SCM_CREDENTIALS */
};

struct ucred { int32_t pid; uint32_t uid, gid; };      /* the data of SCM_CREDENTIALS (struct gpeercred's layout) */

#define CMSG_ALIGN(len)   (((len) + sizeof(size_t) - 1) & ~(sizeof(size_t) - 1))
#define CMSG_DATA(c)      ((unsigned char *)((struct cmsghdr *)(c) + 1))
#define CMSG_SPACE(len)   (sizeof(struct cmsghdr) + CMSG_ALIGN(len))
#define CMSG_LEN(len)     (sizeof(struct cmsghdr) + (len))
#define CMSG_FIRSTHDR(m)  ((size_t)(m)->msg_controllen >= sizeof(struct cmsghdr) ? (struct cmsghdr *)(m)->msg_control : (struct cmsghdr *)0)
#define CMSG_NXTHDR(m, c) __cmsg_nxthdr((m), (c))
static inline struct cmsghdr *__cmsg_nxthdr(struct msghdr *m, struct cmsghdr *c) {
    if (c->cmsg_len < sizeof(struct cmsghdr)) return (struct cmsghdr *)0;
    unsigned char *next = (unsigned char *)c + CMSG_ALIGN(c->cmsg_len);
    unsigned char *end = (unsigned char *)m->msg_control + m->msg_controllen;
    if (next + sizeof(struct cmsghdr) > end || next + CMSG_ALIGN(((struct cmsghdr *)next)->cmsg_len) > end) return (struct cmsghdr *)0;
    return (struct cmsghdr *)next;
}

ssize_t sendmsg(int fd, const struct msghdr *msg, int flags);
ssize_t recvmsg(int fd, struct msghdr *msg, int flags);

int socket(int domain, int type, int protocol);
int bind(int fd, const struct sockaddr *addr, socklen_t len);
int listen(int fd, int backlog);
int accept(int fd, struct sockaddr *addr, socklen_t *len);
int connect(int fd, const struct sockaddr *addr, socklen_t len);
int shutdown(int fd, int how);
int socketpair(int domain, int type, int protocol, int sv[2]);
ssize_t send(int fd, const void *buf, size_t n, int flags);
ssize_t recv(int fd, void *buf, size_t n, int flags);
ssize_t sendto(int fd, const void *buf, size_t n, int flags, const struct sockaddr *to, socklen_t tolen);
ssize_t recvfrom(int fd, void *buf, size_t n, int flags, struct sockaddr *from, socklen_t *fromlen);
int getsockname(int fd, struct sockaddr *addr, socklen_t *len);
int getpeername(int fd, struct sockaddr *addr, socklen_t *len);
int setsockopt(int fd, int level, int name, const void *val, socklen_t len);
int getsockopt(int fd, int level, int name, void *val, socklen_t *len);
int getpeercred(int fd, struct gpeercred *cred);        /* Gensokyo: pid/uid/gid of the process at the other end */

#endif
