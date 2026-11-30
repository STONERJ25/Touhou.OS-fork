/*
 * UNIX-domain SOCK_SEQPACKET sockets through a statically linked C library (unix(7), socket(2), recv(2), send(2)): a socketpair and a bound listener with
 * accept and connect, record boundaries (also through read and write, and with a record of no bytes), a record cut to a short buffer (the rest is lost, MSG_TRUNC
 * in msg_flags, and the full length with MSG_TRUNC given), MSG_PEEK, MSG_WAITALL that does not join records, FIONREAD, the sender's name for recvfrom, a
 * destination address that is ignored, descriptors (SCM_RIGHTS) and credentials (SO_PASSCRED) that travel with a record, poll, shutdown, end of file when the
 * peer closes, EPIPE (and whether SIGPIPE comes), ECONNRESET when the peer closed with records it never read (and the same for a stream, with SO_ERROR, and a
 * stream listener that closes before accept), the errors of a socket that is not connected and of a socket of another type. Prints only what the manual pages promise and a real Linux shows (tools/linux-oracle.py); tests/case_linux_net2.py compares.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#define SRV "/tmp/net2_seq_srv.sock"
#define STR "/tmp/net2_seq_stream.sock"

static volatile sig_atomic_t g_pipes;
static void on_pipe(int sig) { (void)sig; g_pipes++; }

static socklen_t make_addr(struct sockaddr_un *sa, const char *path) {
    memset(sa, 0, sizeof *sa);
    sa->sun_family = AF_UNIX;
    strcpy(sa->sun_path, path);
    return (socklen_t)(offsetof(struct sockaddr_un, sun_path) + strlen(path) + 1);
}

static const char *pollbits(short r) {
    static char b[96];
    b[0] = 0;
    if (r & POLLIN) strcat(b, "IN ");
    if (r & POLLOUT) strcat(b, "OUT ");
    if (r & POLLERR) strcat(b, "ERR ");
    if (r & POLLHUP) strcat(b, "HUP ");
    if (r & POLLRDHUP) strcat(b, "RDHUP ");
    if (!b[0]) strcpy(b, "none ");
    b[strlen(b) - 1] = 0;
    return b;
}

static const char *pollof(int fd) {
    struct pollfd p = { fd, POLLIN | POLLOUT | POLLRDHUP, 0 };
    poll(&p, 1, 0);
    return pollbits(p.revents);
}

static void show(const char *what, ssize_t r) {
    if (r < 0) printf("%s: -1 errno %d\n", what, errno);
    else printf("%s: %zd\n", what, r);
}

int main(void) {
    char buf[256];
    signal(SIGPIPE, on_pipe);
    unlink(SRV);
    unlink(STR);

    /* a pair: record boundaries */
    int sv[2];
    printf("socketpair(SOCK_SEQPACKET): %d\n", socketpair(AF_UNIX, SOCK_SEQPACKET, 0, sv));
    int type = 0;
    socklen_t tl = sizeof type;
    getsockopt(sv[0], SOL_SOCKET, SO_TYPE, &type, &tl);
    printf("SO_TYPE %d (SOCK_SEQPACKET %d)\n", type, SOCK_SEQPACKET);
    printf("poll of an idle end: %s\n", pollof(sv[1]));
    ssize_t s1 = send(sv[0], "one", 3, 0);
    ssize_t s2 = send(sv[0], "second", 6, 0);
    ssize_t s3 = send(sv[0], "", 0, 0);
    printf("send 'one': %zd, send 'second': %zd, send of no bytes: %zd\n", s1, s2, s3);
    int inq = -1;
    printf("FIONREAD: %d (every queued record together)\n", ioctl(sv[1], FIONREAD, &inq) == 0 ? inq : -1);
    printf("poll with records queued: %s\n", pollof(sv[1]));
    memset(buf, 0, sizeof buf);
    ssize_t r = recv(sv[1], buf, sizeof buf, 0);
    printf("first record: %zd '%s'", r, buf);
    memset(buf, 0, sizeof buf);
    r = recv(sv[1], buf, sizeof buf, 0);
    printf(", second: %zd '%s'", r, buf);
    r = recv(sv[1], buf, sizeof buf, 0);
    printf(", the empty one: %zd\n", r);
    errno = 0;
    show("nothing queued, MSG_DONTWAIT", recv(sv[1], buf, sizeof buf, MSG_DONTWAIT));

    /* truncation */
    send(sv[0], "0123456789", 10, 0);
    send(sv[0], "next", 4, 0);
    printf("peek with MSG_TRUNC and no room: %zd (the record's length)\n", recv(sv[1], buf, 0, MSG_PEEK | MSG_TRUNC));
    memset(buf, 0, sizeof buf);
    r = recv(sv[1], buf, 4, MSG_PEEK);
    printf("peek 4: %zd '%s'", r, buf);
    memset(buf, 0, sizeof buf);
    struct iovec iov = { buf, 4 };
    struct msghdr mh;
    memset(&mh, 0, sizeof mh);
    mh.msg_iov = &iov;
    mh.msg_iovlen = 1;
    r = recvmsg(sv[1], &mh, 0);
    printf(", recvmsg into 4: %zd '%s' MSG_TRUNC %d", r, buf, (mh.msg_flags & MSG_TRUNC) != 0);
    memset(buf, 0, sizeof buf);
    r = recv(sv[1], buf, sizeof buf, 0);
    printf(", then the next record: %zd '%s'\n", r, buf);
    send(sv[0], "abcdefgh", 8, 0);
    memset(buf, 0, sizeof buf);
    r = recv(sv[1], buf, 3, MSG_TRUNC);
    printf("recv of 3 with MSG_TRUNC: %zd (the full length), stored '%s'\n", r, buf);
    send(sv[0], "abc", 3, 0);
    send(sv[0], "defg", 4, 0);
    memset(buf, 0, sizeof buf);
    r = recv(sv[1], buf, 10, MSG_WAITALL);
    printf("MSG_WAITALL for 10 with two records queued: %zd '%s'\n", r, buf);
    memset(buf, 0, sizeof buf);
    r = recv(sv[1], buf, sizeof buf, 0);
    printf("and the other: %zd '%s'\n", r, buf);

    /* write and read keep the boundaries too */
    s1 = write(sv[1], "xyz", 3);
    s2 = write(sv[1], "uvw12", 5);
    printf("write 'xyz': %zd, write 'uvw12': %zd", s1, s2);
    memset(buf, 0, sizeof buf);
    r = read(sv[0], buf, sizeof buf);
    printf(", read: %zd '%s'", r, buf);
    memset(buf, 0, sizeof buf);
    r = read(sv[0], buf, sizeof buf);
    printf(", read: %zd '%s'\n", r, buf);

    /* a large record, and one that is too large */
    size_t big = 50000;
    char *b1 = malloc(300000), *b2 = malloc(300000);
    for (size_t i = 0; i < big; i++) b1[i] = (char)(i * 7 + 3);
    r = send(sv[0], b1, big, 0);
    printf("a record of %zu bytes: %zd", big, r);
    memset(b2, 0, big);
    r = recv(sv[1], b2, 300000, 0);
    printf(", received %zd, the same bytes %d\n", r, r == (ssize_t)big && memcmp(b1, b2, big) == 0);
    errno = 0;
    show("a record of 300000 bytes", send(sv[0], b1, 300000, 0));
    errno = 0;
    show("MSG_OOB", send(sv[0], "x", 1, MSG_OOB));

    /* descriptors and credentials travel with a record */
    int pfd[2];
    pipe(pfd);
    write(pfd[1], "through the pipe", 16);
    char ctl[CMSG_SPACE(sizeof(int))];
    memset(ctl, 0, sizeof ctl);
    struct iovec siov = { "fd!", 3 };
    struct msghdr smh;
    memset(&smh, 0, sizeof smh);
    smh.msg_iov = &siov;
    smh.msg_iovlen = 1;
    smh.msg_control = ctl;
    smh.msg_controllen = sizeof ctl;
    struct cmsghdr *c = CMSG_FIRSTHDR(&smh);
    c->cmsg_level = SOL_SOCKET;
    c->cmsg_type = SCM_RIGHTS;
    c->cmsg_len = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(c), &pfd[0], sizeof(int));
    printf("sendmsg with a pipe: %zd", sendmsg(sv[0], &smh, 0));
    close(pfd[0]);
    close(pfd[1]);
    send(sv[0], "plain", 5, 0);
    char rctl[CMSG_SPACE(sizeof(int)) + CMSG_SPACE(sizeof(struct ucred))];
    memset(rctl, 0, sizeof rctl);
    memset(buf, 0, sizeof buf);
    struct iovec riov = { buf, sizeof buf };
    struct msghdr rmh;
    memset(&rmh, 0, sizeof rmh);
    rmh.msg_iov = &riov;
    rmh.msg_iovlen = 1;
    rmh.msg_control = rctl;
    rmh.msg_controllen = sizeof rctl;
    r = recvmsg(sv[1], &rmh, 0);
    int got = -1;
    for (struct cmsghdr *h = CMSG_FIRSTHDR(&rmh); h; h = CMSG_NXTHDR(&rmh, h))
        if (h->cmsg_level == SOL_SOCKET && h->cmsg_type == SCM_RIGHTS) memcpy(&got, CMSG_DATA(h), sizeof got);
    char pb[32];
    memset(pb, 0, sizeof pb);
    ssize_t pr = got >= 0 ? read(got, pb, sizeof pb - 1) : -1;
    printf(", received %zd '%s' with a descriptor %d that reads '%s'\n", r, buf, got >= 0, pr > 0 ? pb : "");
    if (got >= 0) close(got);
    memset(buf, 0, sizeof buf);
    rmh.msg_controllen = sizeof rctl;
    r = recvmsg(sv[1], &rmh, 0);
    printf("the next record has no control data: %zd '%s' controllen %zu\n", r, buf, (size_t)rmh.msg_controllen);
    int one = 1;
    setsockopt(sv[1], SOL_SOCKET, SO_PASSCRED, &one, sizeof one);
    send(sv[0], "cred", 4, 0);
    memset(rctl, 0, sizeof rctl);
    rmh.msg_controllen = sizeof rctl;
    r = recvmsg(sv[1], &rmh, 0);
    int credok = 0;
    for (struct cmsghdr *h = CMSG_FIRSTHDR(&rmh); h; h = CMSG_NXTHDR(&rmh, h))
        if (h->cmsg_level == SOL_SOCKET && h->cmsg_type == SCM_CREDENTIALS) {
            struct ucred uc;
            memcpy(&uc, CMSG_DATA(h), sizeof uc);
            credok = uc.pid == getpid() && uc.uid == getuid() && uc.gid == getgid();
        }
    printf("SO_PASSCRED: %zd bytes, SCM_CREDENTIALS of this process %d\n", r, credok);

    /* shutdown, end of file, EPIPE */
    send(sv[0], "last", 4, 0);
    printf("shutdown(SHUT_WR): %d", shutdown(sv[0], SHUT_WR));
    printf(", poll of the reader: %s", pollof(sv[1]));
    memset(buf, 0, sizeof buf);
    r = recv(sv[1], buf, sizeof buf, 0);
    printf(", it reads %zd '%s'", r, buf);
    r = recv(sv[1], buf, sizeof buf, 0);
    printf(", then %zd (end of file)\n", r);
    errno = 0;
    g_pipes = 0;
    show("send after SHUT_WR", send(sv[0], "x", 1, 0));
    printf("SIGPIPE raised: %d\n", (int)g_pipes);
    printf("the other way still works: %zd\n", send(sv[1], "back", 4, 0));
    close(sv[1]);
    memset(buf, 0, sizeof buf);
    r = recv(sv[0], buf, sizeof buf, 0);
    printf("after the peer closed, what it sent: %zd '%s'", r, buf);
    r = recv(sv[0], buf, sizeof buf, 0);
    printf(", then end of file %zd", r);
    r = recv(sv[0], buf, sizeof buf, MSG_DONTWAIT);
    printf(", also with MSG_DONTWAIT %zd\n", r);
    printf("poll after the peer closed: %s\n", pollof(sv[0]));
    close(sv[0]);

    /* a pair where one end closes with records it never read */
    socketpair(AF_UNIX, SOCK_SEQPACKET, 0, sv);
    send(sv[0], "unread", 6, 0);
    send(sv[1], "for the survivor", 16, 0);
    close(sv[1]);
    printf("the peer closed with a record unread: poll %s\n", pollof(sv[0]));
    errno = 0;
    show("first recv", recv(sv[0], buf, sizeof buf, 0));
    memset(buf, 0, sizeof buf);
    r = recv(sv[0], buf, sizeof buf, 0);
    printf("second recv: %zd '%s'\n", r, buf);
    show("third recv", recv(sv[0], buf, sizeof buf, 0));
    errno = 0;
    g_pipes = 0;
    show("send to the closed peer", send(sv[0], "x", 1, 0));
    printf("SIGPIPE raised: %d\n", (int)g_pipes);
    close(sv[0]);

    /* the same for a stream: the data that was sent first, then ECONNRESET once, then end of file; SO_ERROR reads the error and clears it */
    socketpair(AF_UNIX, SOCK_STREAM, 0, sv);
    send(sv[0], "unread", 6, 0);
    send(sv[1], "for the survivor", 16, 0);
    close(sv[1]);
    printf("a stream whose peer closed with data unread: poll %s\n", pollof(sv[0]));
    memset(buf, 0, sizeof buf);
    r = recv(sv[0], buf, sizeof buf, 0);
    printf("first recv: %zd '%s'\n", r, buf);
    errno = 0;
    show("second recv", recv(sv[0], buf, sizeof buf, 0));
    show("third recv", recv(sv[0], buf, sizeof buf, 0));
    printf("poll then: %s\n", pollof(sv[0]));
    close(sv[0]);
    socketpair(AF_UNIX, SOCK_STREAM, 0, sv);
    send(sv[0], "x", 1, 0);
    close(sv[1]);
    int soe = -1;
    socklen_t soel = sizeof soe;
    getsockopt(sv[0], SOL_SOCKET, SO_ERROR, &soe, &soel);
    printf("SO_ERROR of such a stream: %d (ECONNRESET %d)", soe, ECONNRESET);
    soe = -1;
    getsockopt(sv[0], SOL_SOCKET, SO_ERROR, &soe, &soel);
    printf(", read again: %d, then recv: %zd\n", soe, recv(sv[0], buf, sizeof buf, 0));
    close(sv[0]);
    socketpair(AF_UNIX, SOCK_STREAM, 0, sv);
    send(sv[1], "all read", 8, 0);
    recv(sv[0], buf, sizeof buf, 0);
    close(sv[0]);
    errno = 0;
    show("a stream whose peer read everything before it closed: recv", recv(sv[1], buf, sizeof buf, 0));
    close(sv[1]);

    /* a listener, accept and connect */
    int l = socket(AF_UNIX, SOCK_SEQPACKET, 0);
    struct sockaddr_un sa;
    socklen_t sl = make_addr(&sa, SRV);
    errno = 0;
    show("listen before bind", listen(l, 5));
    int bi = bind(l, (struct sockaddr *)&sa, sl);
    printf("bind: %d, listen: %d\n", bi, listen(l, 5));
    printf("poll of the listener: %s\n", pollof(l));
    int cl = socket(AF_UNIX, SOCK_SEQPACKET, 0);
    printf("poll of a new socket: %s\n", pollof(cl));
    errno = 0;
    show("send before connect", send(cl, "x", 1, 0));
    errno = 0;
    show("recv before connect", recv(cl, buf, sizeof buf, MSG_DONTWAIT));
    printf("connect: %d\n", connect(cl, (struct sockaddr *)&sa, sl));
    printf("a record before accept: %zd\n", send(cl, "early", 5, 0));
    printf("poll of the listener: %s\n", pollof(l));
    struct sockaddr_un peer;
    socklen_t pl = sizeof peer;
    int a = accept4(l, (struct sockaddr *)&peer, &pl, SOCK_NONBLOCK);
    printf("accept4: %d, the client's address length %d\n", a >= 0, (int)pl);
    tl = sizeof type;
    getsockopt(a, SOL_SOCKET, SO_TYPE, &type, &tl);
    printf("the accepted socket's SO_TYPE %d\n", type);
    struct ucred pc;
    socklen_t pcl = sizeof pc;
    getsockopt(cl, SOL_SOCKET, SO_PEERCRED, &pc, &pcl);
    printf("SO_PEERCRED of the client names this process: %d\n", pc.pid == getpid());
    struct sockaddr_un from;
    socklen_t fl = sizeof from;
    memset(buf, 0, sizeof buf);
    r = recvfrom(a, buf, sizeof buf, 0, (struct sockaddr *)&from, &fl);
    printf("the server reads %zd '%s', the sender's address length %d\n", r, buf, (int)fl);
    errno = 0;
    show("nothing more, non-blocking", recv(a, buf, sizeof buf, 0));
    struct sockaddr_un other;
    socklen_t ol = make_addr(&other, "/tmp/net2_nobody.sock");
    printf("sendto with an address on a connected socket: %zd\n", sendto(a, "reply", 5, 0, (struct sockaddr *)&other, ol));
    memset(&from, 0, sizeof from);
    fl = sizeof from;
    memset(buf, 0, sizeof buf);
    r = recvfrom(cl, buf, sizeof buf, 0, (struct sockaddr *)&from, &fl);
    printf("the client reads %zd '%s' from '%s'\n", r, buf, fl > offsetof(struct sockaddr_un, sun_path) ? from.sun_path : "");
    char nb[sizeof(struct sockaddr_un)];
    socklen_t nl = sizeof nb;
    getpeername(cl, (struct sockaddr *)nb, &nl);
    printf("getpeername of the client: '%s'\n", ((struct sockaddr_un *)nb)->sun_path);
    close(a);
    r = recv(cl, buf, sizeof buf, 0);
    printf("the server closed: the client reads %zd\n", r);
    close(cl);

    /* a client whose connection is never accepted */
    cl = socket(AF_UNIX, SOCK_SEQPACKET, 0);
    connect(cl, (struct sockaddr *)&sa, sl);
    close(l);
    errno = 0;
    show("the listener closed before accept: recv", recv(cl, buf, sizeof buf, 0));
    show("and again", recv(cl, buf, sizeof buf, 0));
    close(cl);
    unlink(SRV);

    /* sockets of another type */
    int ls = socket(AF_UNIX, SOCK_STREAM, 0);
    struct sockaddr_un ss;
    socklen_t ssl = make_addr(&ss, STR);
    bind(ls, (struct sockaddr *)&ss, ssl);
    listen(ls, 5);
    cl = socket(AF_UNIX, SOCK_SEQPACKET, 0);
    errno = 0;
    show("a SOCK_SEQPACKET socket connects to a stream listener", connect(cl, (struct sockaddr *)&ss, ssl));
    close(cl);
    cl = socket(AF_UNIX, SOCK_STREAM, 0);
    connect(cl, (struct sockaddr *)&ss, ssl);
    close(ls);
    errno = 0;
    show("a stream listener closed before accept: the client's recv", recv(cl, buf, sizeof buf, 0));
    show("and again", recv(cl, buf, sizeof buf, 0));
    close(cl);
    unlink(STR);
    l = socket(AF_UNIX, SOCK_SEQPACKET, 0);
    bind(l, (struct sockaddr *)&sa, sl);
    listen(l, 5);
    cl = socket(AF_UNIX, SOCK_STREAM, 0);
    errno = 0;
    show("a stream socket connects to a SOCK_SEQPACKET listener", connect(cl, (struct sockaddr *)&sa, sl));
    close(cl);
    int d = socket(AF_UNIX, SOCK_DGRAM, 0);
    errno = 0;
    show("a datagram socket connects to it", connect(d, (struct sockaddr *)&sa, sl));
    close(d);
    close(l);
    unlink(SRV);
    free(b1);
    free(b2);
    printf("done\n");
    return 0;
}
