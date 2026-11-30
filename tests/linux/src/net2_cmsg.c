/*
 * Control messages of recvmsg and sendmsg through a statically linked C library (cmsg(3), ip(7), ipv6(7), unix(7)): UDP over 127.0.0.1 with IP_PKTINFO,
 * IP_RECVTTL and IP_RECVTOS (each alone and all together, in Linux's order), the TTL and TOS of the sender's socket and of one datagram (IP_TTL and IP_TOS
 * in sendmsg), a source address named by IP_PKTINFO, a control buffer that is too short (MSG_CTRUNC, a message cut to the room, no buffer at all); UDP over ::1
 * with IPV6_RECVPKTINFO, IPV6_RECVHOPLIMIT and IPV6_RECVTCLASS, IPV6_HOPLIMIT, IPV6_TCLASS and IPV6_PKTINFO in sendmsg and their errors; which control messages
 * an Internet socket ignores and which are EINVAL; and on UNIX sockets SCM_CREDENTIALS sent explicitly, cut short, and the levels a UNIX socket ignores.
 * Prints only what the manual pages promise and a real Linux shows (tools/linux-oracle.py); tests/case_linux_net2.py compares.
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

static void wait_in(int fd) {
    struct pollfd p = { fd, POLLIN, 0 };
    poll(&p, 1, 5000);
}

/* The loopback's interface index as /proc/net/if_inet6 gives it (the second field of the line of lo): the numbers themselves belong to the machine (Linux
 * always makes lo 1, another system counts its cards in another order), so the program prints whether a control message names that interface. */
static int lo_index(void) {
    static int idx = -1;
    if (idx >= 0) return idx;
    idx = 0;
    FILE *f = fopen("/proc/net/if_inet6", "r");
    if (!f) return idx;
    char addr[64], name[32];
    unsigned ifi, plen, scope, flags;
    while (fscanf(f, "%63s %x %x %x %x %31s", addr, &ifi, &plen, &scope, &flags, name) == 6)
        if (!strcmp(name, "lo")) { idx = (int)ifi; break; }
    fclose(f);
    return idx;
}

static const char *ifname(int i) {
    static char b[32];
    if (i > 0 && i == lo_index()) return "lo";
    snprintf(b, sizeof b, "%d", i);
    return b;
}

/* receives one datagram with a control buffer of `room` bytes (or none for room < 0) and prints what came: the control messages and the flags */
static void recv_show(const char *what, int fd, int room) {
    char data[64], ctl[512];
    memset(ctl, 0, sizeof ctl);
    struct iovec iov = { data, sizeof data };
    struct sockaddr_storage from;
    struct msghdr mh;
    memset(&mh, 0, sizeof mh);
    mh.msg_name = &from;
    mh.msg_namelen = sizeof from;
    mh.msg_iov = &iov;
    mh.msg_iovlen = 1;
    mh.msg_control = room >= 0 ? ctl : NULL;
    mh.msg_controllen = room >= 0 ? (size_t)room : 0;
    wait_in(fd);
    ssize_t r = recvmsg(fd, &mh, 0);
    printf("%s: %zd bytes, controllen %zu, MSG_CTRUNC %d\n", what, r, (size_t)mh.msg_controllen, (mh.msg_flags & MSG_CTRUNC) != 0);
    if (room < 0) return;
    for (struct cmsghdr *c = CMSG_FIRSTHDR(&mh); c; c = CMSG_NXTHDR(&mh, c)) {
        size_t dl = c->cmsg_len - CMSG_LEN(0);
        printf("  level %d type %d len %zu:", c->cmsg_level, c->cmsg_type, (size_t)c->cmsg_len);
        char a[64], b[64];
        if (c->cmsg_level == IPPROTO_IP && c->cmsg_type == IP_PKTINFO && dl >= sizeof(struct in_pktinfo)) {
            struct in_pktinfo pi;
            memcpy(&pi, CMSG_DATA(c), sizeof pi);
            printf(" ifindex %s spec_dst %s addr %s", ifname(pi.ipi_ifindex), inet_ntop(AF_INET, &pi.ipi_spec_dst, a, sizeof a), inet_ntop(AF_INET, &pi.ipi_addr, b, sizeof b));
        } else if (c->cmsg_level == IPPROTO_IP && c->cmsg_type == IP_TTL && dl >= sizeof(int)) {
            int v;
            memcpy(&v, CMSG_DATA(c), sizeof v);
            printf(" ttl %d", v);
        } else if (c->cmsg_level == IPPROTO_IP && c->cmsg_type == IP_TOS && dl >= 1) {
            printf(" tos 0x%02x", *(unsigned char *)CMSG_DATA(c));
        } else if (c->cmsg_level == IPPROTO_IPV6 && c->cmsg_type == IPV6_PKTINFO && dl >= sizeof(struct in6_pktinfo)) {
            struct in6_pktinfo pi;
            memcpy(&pi, CMSG_DATA(c), sizeof pi);
            printf(" addr %s ifindex %s", inet_ntop(AF_INET6, &pi.ipi6_addr, a, sizeof a), ifname(pi.ipi6_ifindex));
        } else if (c->cmsg_level == IPPROTO_IPV6 && (c->cmsg_type == IPV6_HOPLIMIT || c->cmsg_type == IPV6_TCLASS) && dl >= sizeof(int)) {
            int v;
            memcpy(&v, CMSG_DATA(c), sizeof v);
            printf(" %s %d", c->cmsg_type == IPV6_HOPLIMIT ? "hoplimit" : "tclass", v);
        } else if (c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_CREDENTIALS && dl >= sizeof(struct ucred)) {
            struct ucred uc;
            memcpy(&uc, CMSG_DATA(c), sizeof uc);
            printf(" credentials of this process %d", uc.pid == getpid() && uc.uid == getuid() && uc.gid == getgid());
        } else {
            printf(" %zu bytes of data", dl);
        }
        printf("\n");
    }
}

/* sends "hello" to `to` with one control message (level, type, data of dlen bytes; level < 0: none) and returns what sendmsg returned */
static long send_ctl(int fd, const void *to, socklen_t tolen, int level, int type, const void *data, size_t dlen) {
    char ctl[CMSG_SPACE(64)];
    memset(ctl, 0, sizeof ctl);
    struct iovec iov = { "hello", 5 };
    struct msghdr mh;
    memset(&mh, 0, sizeof mh);
    mh.msg_name = (void *)to;
    mh.msg_namelen = tolen;
    mh.msg_iov = &iov;
    mh.msg_iovlen = 1;
    if (level >= 0) {
        mh.msg_control = ctl;
        mh.msg_controllen = CMSG_SPACE(dlen);
        struct cmsghdr *c = CMSG_FIRSTHDR(&mh);
        c->cmsg_level = level;
        c->cmsg_type = type;
        c->cmsg_len = CMSG_LEN(dlen);
        memcpy(CMSG_DATA(c), data, dlen);
    }
    errno = 0;
    long r = sendmsg(fd, &mh, 0);
    return r < 0 ? -errno : r;
}

static void drain(int fd) {
    char b[64];
    while (recv(fd, b, sizeof b, MSG_DONTWAIT) >= 0) { }
}

static void ipv4(void) {
    int on = 1;
    int r = socket(AF_INET, SOCK_DGRAM, 0), s = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_ANY);
    bind(r, (struct sockaddr *)&a, sizeof a);
    socklen_t al = sizeof a;
    getsockname(r, (struct sockaddr *)&a, &al);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

    printf("-- IPv4\n");
    send_ctl(s, &a, sizeof a, -1, 0, NULL, 0);
    recv_show("no options", r, 256);
    printf("setsockopt IP_PKTINFO %d", setsockopt(r, IPPROTO_IP, IP_PKTINFO, &on, sizeof on));
    int v = 0;
    socklen_t vl = sizeof v;
    getsockopt(r, IPPROTO_IP, IP_PKTINFO, &v, &vl);
    printf(", reads back %d\n", v);
    send_ctl(s, &a, sizeof a, -1, 0, NULL, 0);
    recv_show("IP_PKTINFO", r, 256);
    printf("setsockopt IP_RECVTTL %d, IP_RECVTOS %d\n", setsockopt(r, IPPROTO_IP, IP_RECVTTL, &on, sizeof on), setsockopt(r, IPPROTO_IP, IP_RECVTOS, &on, sizeof on));
    send_ctl(s, &a, sizeof a, -1, 0, NULL, 0);
    recv_show("all three, the sender's defaults", r, 256);
    int ttl = 7, tos = 0x10;
    setsockopt(s, IPPROTO_IP, IP_TTL, &ttl, sizeof ttl);
    setsockopt(s, IPPROTO_IP, IP_TOS, &tos, sizeof tos);
    send_ctl(s, &a, sizeof a, -1, 0, NULL, 0);
    recv_show("the sender's socket has IP_TTL 7 and IP_TOS 0x10", r, 256);
    int t9 = 9;
    printf("sendmsg with IP_TTL 9: %ld\n", send_ctl(s, &a, sizeof a, IPPROTO_IP, IP_TTL, &t9, sizeof t9));
    recv_show("one datagram with IP_TTL 9", r, 256);
    int t20 = 0x20;
    printf("sendmsg with IP_TOS 0x20 as an int: %ld\n", send_ctl(s, &a, sizeof a, IPPROTO_IP, IP_TOS, &t20, sizeof t20));
    recv_show("one datagram with IP_TOS 0x20", r, 256);
    unsigned char t28 = 0x28;
    printf("sendmsg with IP_TOS 0x28 as a byte: %ld\n", send_ctl(s, &a, sizeof a, IPPROTO_IP, IP_TOS, &t28, 1));
    recv_show("one datagram with IP_TOS 0x28", r, 256);
    int t0 = 0, t256 = 256;
    printf("sendmsg with IP_TTL 0: %ld, with IP_TTL 256: %ld, with IP_TTL of 1 byte: %ld\n", send_ctl(s, &a, sizeof a, IPPROTO_IP, IP_TTL, &t0, sizeof t0),
           send_ctl(s, &a, sizeof a, IPPROTO_IP, IP_TTL, &t256, sizeof t256), send_ctl(s, &a, sizeof a, IPPROTO_IP, IP_TTL, &t28, 1));
    printf("sendmsg with IP_RECVERR as a control message: %ld, an unknown SOL_SOCKET type: %ld\n", send_ctl(s, &a, sizeof a, IPPROTO_IP, IP_RECVERR, &on, sizeof on),
           send_ctl(s, &a, sizeof a, SOL_SOCKET, 99, &on, sizeof on));
    long sr = send_ctl(s, &a, sizeof a, SOL_SOCKET, SCM_RIGHTS, &s, sizeof s);
    printf("SCM_RIGHTS on a UDP socket is ignored: %ld\n", sr);
    recv_show("what it sent", r, 256);
    int hl = 3;
    printf("an IPv6 control message on an IPv4 socket is ignored: %ld\n", send_ctl(s, &a, sizeof a, IPPROTO_IPV6, IPV6_HOPLIMIT, &hl, sizeof hl));
    recv_show("what it sent", r, 256);

    /* a source address of this host that is not the loopback: the one a route to a documentation address would take (a UDP connect sends nothing) */
    int probe = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in doc;
    memset(&doc, 0, sizeof doc);
    doc.sin_family = AF_INET;
    doc.sin_port = htons(9);
    inet_pton(AF_INET, "192.0.2.1", &doc.sin_addr);
    struct sockaddr_in mine;
    socklen_t ml = sizeof mine;
    int have = connect(probe, (struct sockaddr *)&doc, sizeof doc) == 0 && getsockname(probe, (struct sockaddr *)&mine, &ml) == 0 && mine.sin_addr.s_addr != 0;
    close(probe);
    printf("this host has an address that is not the loopback: %d\n", have);
    if (have) {
        struct in_pktinfo pi;
        memset(&pi, 0, sizeof pi);
        pi.ipi_spec_dst = mine.sin_addr;
        printf("sendmsg with IP_PKTINFO naming it as the source: %ld\n", send_ctl(s, &a, sizeof a, IPPROTO_IP, IP_PKTINFO, &pi, sizeof pi));
        char data[16];
        struct sockaddr_in from;
        socklen_t fl = sizeof from;
        wait_in(r);
        ssize_t n = recvfrom(r, data, sizeof data, 0, (struct sockaddr *)&from, &fl);
        printf("the receiver gets %zd bytes from the address named: %d\n", n, from.sin_addr.s_addr == mine.sin_addr.s_addr);
    }
    struct in_pktinfo bad;
    memset(&bad, 0, sizeof bad);
    inet_pton(AF_INET, "192.0.2.99", &bad.ipi_spec_dst);
    printf("IP_PKTINFO naming an address of another host: %ld\n", send_ctl(s, &a, sizeof a, IPPROTO_IP, IP_PKTINFO, &bad, sizeof bad));
    printf("IP_PKTINFO of the wrong length: %ld\n", send_ctl(s, &a, sizeof a, IPPROTO_IP, IP_PKTINFO, &bad, 8));
    drain(r);

    /* a control buffer that is too short */
    send_ctl(s, &a, sizeof a, -1, 0, NULL, 0);
    recv_show("room for IP_PKTINFO only", r, (int)CMSG_SPACE(sizeof(struct in_pktinfo)));
    send_ctl(s, &a, sizeof a, -1, 0, NULL, 0);
    recv_show("room for a header and 4 bytes", r, (int)CMSG_LEN(4));
    send_ctl(s, &a, sizeof a, -1, 0, NULL, 0);
    recv_show("room for less than a header", r, 8);
    send_ctl(s, &a, sizeof a, -1, 0, NULL, 0);
    recv_show("no control buffer", r, -1);
    on = 0;
    setsockopt(r, IPPROTO_IP, IP_PKTINFO, &on, sizeof on);
    setsockopt(r, IPPROTO_IP, IP_RECVTOS, &on, sizeof on);
    send_ctl(s, &a, sizeof a, -1, 0, NULL, 0);
    recv_show("only IP_RECVTTL left on", r, 256);
    close(r);
    close(s);
}

static void ipv6(void) {
    int on = 1;
    int r = socket(AF_INET6, SOCK_DGRAM, 0), s = socket(AF_INET6, SOCK_DGRAM, 0);
    struct sockaddr_in6 a;
    memset(&a, 0, sizeof a);
    a.sin6_family = AF_INET6;
    a.sin6_addr = in6addr_loopback;
    bind(r, (struct sockaddr *)&a, sizeof a);
    socklen_t al = sizeof a;
    getsockname(r, (struct sockaddr *)&a, &al);

    printf("-- IPv6\n");
    send_ctl(s, &a, sizeof a, -1, 0, NULL, 0);
    recv_show("no options", r, 256);
    printf("setsockopt IPV6_RECVPKTINFO %d\n", setsockopt(r, IPPROTO_IPV6, IPV6_RECVPKTINFO, &on, sizeof on));
    send_ctl(s, &a, sizeof a, -1, 0, NULL, 0);
    recv_show("IPV6_RECVPKTINFO", r, 256);
    printf("setsockopt IPV6_RECVHOPLIMIT %d, IPV6_RECVTCLASS %d\n", setsockopt(r, IPPROTO_IPV6, IPV6_RECVHOPLIMIT, &on, sizeof on),
           setsockopt(r, IPPROTO_IPV6, IPV6_RECVTCLASS, &on, sizeof on));
    send_ctl(s, &a, sizeof a, -1, 0, NULL, 0);
    recv_show("all three, the sender's defaults", r, 256);
    int hops = 5, tc = 0x28;
    setsockopt(s, IPPROTO_IPV6, IPV6_UNICAST_HOPS, &hops, sizeof hops);
    setsockopt(s, IPPROTO_IPV6, IPV6_TCLASS, &tc, sizeof tc);
    send_ctl(s, &a, sizeof a, -1, 0, NULL, 0);
    recv_show("the sender's socket has IPV6_UNICAST_HOPS 5 and IPV6_TCLASS 0x28", r, 256);
    int h3 = 3, hm = -1, h256 = 256, t48 = 0x48;
    printf("sendmsg with IPV6_HOPLIMIT 3: %ld\n", send_ctl(s, &a, sizeof a, IPPROTO_IPV6, IPV6_HOPLIMIT, &h3, sizeof h3));
    recv_show("one datagram with IPV6_HOPLIMIT 3", r, 256);
    printf("sendmsg with IPV6_HOPLIMIT -1: %ld\n", send_ctl(s, &a, sizeof a, IPPROTO_IPV6, IPV6_HOPLIMIT, &hm, sizeof hm));
    recv_show("one datagram with IPV6_HOPLIMIT -1 (the socket's)", r, 256);
    printf("sendmsg with IPV6_TCLASS 0x48: %ld\n", send_ctl(s, &a, sizeof a, IPPROTO_IPV6, IPV6_TCLASS, &t48, sizeof t48));
    recv_show("one datagram with IPV6_TCLASS 0x48", r, 256);
    printf("IPV6_HOPLIMIT 256: %ld, IPV6_TCLASS 256: %ld, IPV6_HOPLIMIT of 1 byte: %ld\n", send_ctl(s, &a, sizeof a, IPPROTO_IPV6, IPV6_HOPLIMIT, &h256, sizeof h256),
           send_ctl(s, &a, sizeof a, IPPROTO_IPV6, IPV6_TCLASS, &h256, sizeof h256), send_ctl(s, &a, sizeof a, IPPROTO_IPV6, IPV6_HOPLIMIT, &h3, 1));
    struct in6_pktinfo pi;
    memset(&pi, 0, sizeof pi);
    pi.ipi6_addr = in6addr_loopback;
    printf("sendmsg with IPV6_PKTINFO naming ::1: %ld\n", send_ctl(s, &a, sizeof a, IPPROTO_IPV6, IPV6_PKTINFO, &pi, sizeof pi));
    recv_show("what it sent", r, 256);
    inet_pton(AF_INET6, "2001:db8::1", &pi.ipi6_addr);
    printf("IPV6_PKTINFO naming an address of another host: %ld\n", send_ctl(s, &a, sizeof a, IPPROTO_IPV6, IPV6_PKTINFO, &pi, sizeof pi));
    printf("IPV6_PKTINFO that is too short: %ld\n", send_ctl(s, &a, sizeof a, IPPROTO_IPV6, IPV6_PKTINFO, &pi, 16));
    printf("an unknown IPv6 control message: %ld\n", send_ctl(s, &a, sizeof a, IPPROTO_IPV6, IPV6_RECVPKTINFO, &on, sizeof on));
    int t7 = 7;
    printf("an IPv4 control message on an IPv6 socket is ignored: %ld\n", send_ctl(s, &a, sizeof a, IPPROTO_IP, IP_TTL, &t7, sizeof t7));
    recv_show("what it sent", r, 256);
    drain(r);
    send_ctl(s, &a, sizeof a, -1, 0, NULL, 0);
    recv_show("room for IPV6_PKTINFO and 4 bytes more", r, (int)(CMSG_SPACE(sizeof(struct in6_pktinfo)) + 4));
    close(r);
    close(s);
}

static void unix_side(void) {
    printf("-- UNIX\n");
    int sv[2], on = 1;
    socketpair(AF_UNIX, SOCK_DGRAM, 0, sv);
    setsockopt(sv[1], SOL_SOCKET, SO_PASSCRED, &on, sizeof on);
    struct ucred uc = { getpid(), getuid(), getgid() };
    printf("sendmsg with SCM_CREDENTIALS naming this process: %ld\n", send_ctl(sv[0], NULL, 0, SOL_SOCKET, SCM_CREDENTIALS, &uc, sizeof uc));
    recv_show("the receiver", sv[1], 256);
    printf("SCM_CREDENTIALS of the wrong length: %ld\n", send_ctl(sv[0], NULL, 0, SOL_SOCKET, SCM_CREDENTIALS, &uc, 8));
    send_ctl(sv[0], NULL, 0, -1, 0, NULL, 0);
    recv_show("credentials with room for a header and 8 bytes", sv[1], (int)CMSG_LEN(8));
    send_ctl(sv[0], NULL, 0, -1, 0, NULL, 0);
    recv_show("credentials and no control buffer", sv[1], -1);
    int ttl = 9;
    printf("an IP control message on a UNIX socket is ignored: %ld\n", send_ctl(sv[0], NULL, 0, IPPROTO_IP, IP_TTL, &ttl, sizeof ttl));
    recv_show("what it sent", sv[1], 256);
    printf("an unknown SOL_SOCKET type on a UNIX socket: %ld\n", send_ctl(sv[0], NULL, 0, SOL_SOCKET, 99, &ttl, sizeof ttl));
    close(sv[0]);
    close(sv[1]);
}

int main(void) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    ipv4();
    ipv6();
    unix_side();
    printf("done\n");
    return 0;
}
