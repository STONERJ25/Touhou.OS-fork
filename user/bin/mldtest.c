/*
 * mldtest: the in-guest half of tests/case_net2.py for MLD (kernel/net/mld.c) and the multicast memberships of sockets. It needs eth0 with its link-local address and root
 * (frames are made here and handed to the stack through /proc/net/inject_dev, as if a router or a sender on the link had sent them).
 *
 *   mldtest sockopts            the option errors and limits (EINVAL, ENODEV, EADDRINUSE, EADDRNOTAVAIL, EPROTO, ENOMEM), each as a real Linux answers it
 *   mldtest deliver             a datagram to a group reaches the sockets that joined it (IPV6_JOIN_GROUP and MCAST_JOIN_GROUP) and nothing after the leave or the close
 *   mldtest hold GROUP MS       joins GROUP on eth0, waits MS milliseconds, closes the socket (the reports of a join and a leave)
 *   mldtest query KIND [GROUP] [hop=N] [noalert=1]    injects a query from fe80::99: v2 (general, or about GROUP), v1 (likewise); a maximum response delay of 300 ms
 *                                                     (mrd=MS changes it); KIND report1: another listener's MLDv1 report for GROUP instead
 *   mldtest dhcp6 STATE advertise|reply [...]         plays a DHCPv6 server for the kernel's client (kernel/net/dhcp6.c): waits for STATE, answers its transaction
 *
 * Each command prints "MLDTEST <name> PASS" or "MLDTEST <name> FAIL" (with the failed check) at the end.
 * Written from RFC 3810 section 5.1 (the query), RFC 2710 section 3, RFC 2711, RFC 8200 section 8.1 (the checksums) and RFC 3493 / RFC 3678 (the socket options).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <time.h>
#include <sys/socket.h>
#include <net/if.h>
#include <netinet/in.h>
#include <arpa/inet.h>

#ifndef EPROTO
#define EPROTO 71                                                            /* Linux's number, which the kernel returns (kernel/net/mld.c) */
#endif

static int g_failed;
static const char *g_name = "";

#define CHECK(cond)                                                                                                    \
    do {                                                                                                               \
        if (!(cond)) {                                                                                                 \
            printf("  FAIL %s: %s (line %d, errno %d: %s)\n", g_name, #cond, __LINE__, errno, strerror(errno));       \
            g_failed++;                                                                                                \
            return;                                                                                                    \
        }                                                                                                              \
    } while (0)

static const unsigned char MAC_ROUTER[6] = { 0x52, 0x56, 0x00, 0x00, 0x00, 0x99 };

static void ip6(unsigned char *out, const char *text) { inet_pton(AF_INET6, text, out); }

/* The Internet checksum over the IPv6 pseudo-header and the message (RFC 8200 section 8.1), big-endian arithmetic. */
static unsigned short csum6(const unsigned char *src, const unsigned char *dst, unsigned char nh, const unsigned char *m, size_t len) {
    unsigned long sum = 0;
    for (int i = 0; i < 16; i += 2) sum += (unsigned)(src[i] << 8 | src[i + 1]) + (unsigned)(dst[i] << 8 | dst[i + 1]);
    sum += (unsigned)(len >> 16) + (unsigned)(len & 0xFFFF) + nh;
    for (size_t i = 0; i + 1 < len; i += 2) sum += (unsigned)(m[i] << 8 | m[i + 1]);
    if (len & 1) sum += (unsigned)m[len - 1] << 8;
    while (sum >> 16) sum = (sum & 0xFFFF) + (sum >> 16);
    return (unsigned short)~sum;
}

static const unsigned char *g_unicast_mac;                                   /* set: the frame goes to this card address (a unicast destination) */

/* An Ethernet frame with an IPv6 packet: [hop-by-hop with the router alert] + the upper-layer message (its checksum filled in at csum_at, -1: none). */
static size_t frame6(unsigned char *f, const unsigned char *src, const unsigned char *dst, int hop, int alert, unsigned char proto, unsigned char *msg, size_t len, int csum_at) {
    unsigned char dmac[6] = { 0x33, 0x33, dst[12], dst[13], dst[14], dst[15] };
    memcpy(f, g_unicast_mac ? g_unicast_mac : dmac, 6);
    memcpy(f + 6, MAC_ROUTER, 6);
    f[12] = 0x86; f[13] = 0xDD;
    unsigned char *ip = f + 14;
    size_t ext = alert ? 8 : 0;
    memset(ip, 0, 40);
    ip[0] = 0x60;
    ip[4] = (unsigned char)((ext + len) >> 8);
    ip[5] = (unsigned char)(ext + len);
    ip[6] = alert ? 0 : proto;
    ip[7] = (unsigned char)hop;
    memcpy(ip + 8, src, 16);
    memcpy(ip + 24, dst, 16);
    if (alert) {
        unsigned char h[8] = { proto, 0, 5, 2, 0, 0, 1, 0 };
        memcpy(ip + 40, h, 8);
    }
    if (csum_at >= 0) {
        msg[csum_at] = msg[csum_at + 1] = 0;
        unsigned short c = csum6(src, dst, proto, msg, len);
        msg[csum_at] = (unsigned char)(c >> 8);
        msg[csum_at + 1] = (unsigned char)c;
    }
    memcpy(ip + 40 + ext, msg, len);
    return 14 + 40 + ext + len;
}

static int inject(const unsigned char *frame, size_t n) {
    int fd = open("/proc/net/inject_dev", O_WRONLY);
    if (fd < 0) return -1;
    unsigned char buf[2000];
    memset(buf, 0, 16);
    strcpy((char *)buf, "eth0");
    memcpy(buf + 16, frame, n);
    int rc = write(fd, buf, 16 + n) == (ssize_t)(16 + n) ? 0 : -1;
    close(fd);
    return rc;
}

/* A UDP datagram from fe80::99 port 4000 to [group]:port, as if a sender on the link had sent it. */
static int inject_udp(const char *group, unsigned port, const char *text) {
    unsigned char src[16], dst[16], m[200], f[400];
    ip6(src, "fe80::99");
    ip6(dst, group);
    size_t n = strlen(text);
    m[0] = 4000 >> 8; m[1] = 4000 & 0xFF;
    m[2] = (unsigned char)(port >> 8); m[3] = (unsigned char)port;
    m[4] = (unsigned char)((8 + n) >> 8); m[5] = (unsigned char)(8 + n);
    memcpy(m + 8, text, n);
    return inject(f, frame6(f, src, dst, 1, 0, 17, m, 8 + n, 6));
}

static int udp6(unsigned port, const char *bind_to) {
    int fd = socket(AF_INET6, SOCK_DGRAM, 0);
    if (fd < 0) return -1;
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    struct sockaddr_in6 a;
    memset(&a, 0, sizeof a);
    a.sin6_family = AF_INET6;
    a.sin6_port = htons((unsigned short)port);
    if (bind_to) inet_pton(AF_INET6, bind_to, &a.sin6_addr);
    if (bind_to && IN6_IS_ADDR_MULTICAST(&a.sin6_addr) && (a.sin6_addr.s6_addr[1] & 0x0F) <= 2) a.sin6_scope_id = if_nametoindex("eth0");   /* a link-scope group needs its card */
    if (bind(fd, (struct sockaddr *)&a, sizeof a) != 0) { close(fd); return -1; }
    return fd;
}

static int join(int fd, const char *group, unsigned ifindex, int how) {
    if (how == 0) {
        struct ipv6_mreq r;
        memset(&r, 0, sizeof r);
        inet_pton(AF_INET6, group, &r.ipv6mr_multiaddr);
        r.ipv6mr_interface = ifindex;
        return setsockopt(fd, IPPROTO_IPV6, IPV6_JOIN_GROUP, &r, sizeof r);
    }
    struct group_req g;
    memset(&g, 0, sizeof g);
    g.gr_interface = ifindex;
    struct sockaddr_in6 *s = (struct sockaddr_in6 *)&g.gr_group;
    s->sin6_family = AF_INET6;
    inet_pton(AF_INET6, group, &s->sin6_addr);
    return setsockopt(fd, IPPROTO_IPV6, MCAST_JOIN_GROUP, &g, sizeof g);
}

static int leave(int fd, const char *group, unsigned ifindex) {
    struct ipv6_mreq r;
    memset(&r, 0, sizeof r);
    inet_pton(AF_INET6, group, &r.ipv6mr_multiaddr);
    r.ipv6mr_interface = ifindex;
    return setsockopt(fd, IPPROTO_IPV6, IPV6_LEAVE_GROUP, &r, sizeof r);
}

/* What arrives within ms milliseconds ("" when nothing). */
static const char *recv_text(int fd, int ms) {
    static char buf[256];
    struct pollfd p = { fd, POLLIN, 0 };
    buf[0] = 0;
    if (poll(&p, 1, ms) <= 0) return buf;
    ssize_t n = recv(fd, buf, sizeof buf - 1, MSG_DONTWAIT);
    buf[n > 0 ? n : 0] = 0;
    return buf;
}

static int igmp6_has(const char *hex) {
    FILE *f = fopen("/proc/net/igmp6", "r");
    if (!f) return -1;
    char line[200];
    int found = 0;
    while (fgets(line, sizeof line, f)) if (strstr(line, hex) && strstr(line, "eth0")) found = 1;
    fclose(f);
    return found;
}

static void t_sockopts(void) {
    g_name = "sockopts";
    unsigned eth0 = if_nametoindex("eth0");
    CHECK(eth0 > 0);
    int u = udp6(0, NULL);
    CHECK(u >= 0);
    errno = 0;
    CHECK(join(u, "fec0::1", eth0, 0) < 0 && errno == EINVAL);              /* not a group */
    struct ipv6_mreq r;
    memset(&r, 0, sizeof r);
    inet_pton(AF_INET6, "ff12::77", &r.ipv6mr_multiaddr);
    CHECK(setsockopt(u, IPPROTO_IPV6, IPV6_JOIN_GROUP, &r, 16) < 0 && errno == EINVAL);   /* too short */
    CHECK(join(u, "ff12::77", 99, 0) < 0 && errno == ENODEV);               /* no such card */
    CHECK(join(u, "ff12::77", eth0, 0) == 0);
    CHECK(join(u, "ff12::77", eth0, 0) < 0 && errno == EADDRINUSE);         /* twice */
    CHECK(join(u, "ff12::77", eth0, 1) < 0 && errno == EADDRINUSE);         /* the other option says the same */
    CHECK(join(u, "ff12::78", 0, 0) == 0);                                  /* 0: the card the route takes (the only one) */
    CHECK(leave(u, "ff12::77", eth0) == 0);
    CHECK(leave(u, "ff12::77", eth0) < 0 && errno == EADDRNOTAVAIL);        /* not joined any more */
    CHECK(leave(u, "ff12::78", 99) < 0 && errno == EADDRNOTAVAIL);          /* not joined on that card (there is none): not ENODEV, as on Linux */
    CHECK(leave(u, "ff12::78", 0) == 0);                                    /* 0: on whichever card it was joined */
    CHECK(leave(u, "fec0::1", eth0) < 0 && errno == EINVAL);
    struct group_req g;
    memset(&g, 0, sizeof g);
    g.gr_interface = eth0;
    g.gr_group.ss_family = AF_INET;
    CHECK(setsockopt(u, IPPROTO_IPV6, MCAST_JOIN_GROUP, &g, sizeof g) < 0 && errno == EADDRNOTAVAIL);   /* an IPv4 group on an IPv6 socket */
    CHECK(setsockopt(u, IPPROTO_IPV6, MCAST_JOIN_GROUP, &g, 20) < 0 && errno == EINVAL);                /* too short */
    int n = 0;
    char grp[64];
    for (int i = 0; i < 140; i++) {
        snprintf(grp, sizeof grp, "ff12::1:%x", i);
        if (join(u, grp, eth0, i & 1) == 0) n++;
        else { CHECK(errno == ENOMEM); break; }
    }
    CHECK(n == 128);                                                         /* 128 memberships a socket (Linux: what its option memory holds) */
    close(u);
    CHECK(igmp6_has("ff120000000000000000000000010000") == 0);             /* the close ended them all */
    int t = socket(AF_INET6, SOCK_STREAM, 0);
    CHECK(t >= 0);
    CHECK(join(t, "ff12::77", eth0, 0) < 0 && errno == EPROTO);             /* IPV6_JOIN_GROUP on a stream: refused, as on Linux */
    CHECK(join(t, "ff12::7a", eth0, 1) == 0);                               /* MCAST_JOIN_GROUP is not (Linux lets it through too) */
    close(t);
    int v4 = socket(AF_INET, SOCK_DGRAM, 0);
    CHECK(v4 >= 0);
    CHECK(join(v4, "ff12::77", eth0, 0) < 0 && errno == ENOPROTOOPT);       /* level IPPROTO_IPV6 needs an IPv6 socket */
    close(v4);
    int b = socket(AF_INET6, SOCK_DGRAM, 0);                                 /* binding to a group: one of link scope needs its card, as on Linux */
    struct sockaddr_in6 ga;
    memset(&ga, 0, sizeof ga);
    ga.sin6_family = AF_INET6;
    inet_pton(AF_INET6, "ff12::77", &ga.sin6_addr);
    CHECK(b >= 0 && bind(b, (struct sockaddr *)&ga, sizeof ga) < 0 && errno == EINVAL);
    ga.sin6_scope_id = eth0;
    CHECK(bind(b, (struct sockaddr *)&ga, sizeof ga) == 0);
    close(b);
    b = socket(AF_INET6, SOCK_DGRAM, 0);
    ga.sin6_scope_id = 0;
    inet_pton(AF_INET6, "ff05::77", &ga.sin6_addr);
    CHECK(b >= 0 && bind(b, (struct sockaddr *)&ga, sizeof ga) == 0);       /* a site-scope group does not */
    close(b);
    int t2 = socket(AF_INET6, SOCK_STREAM, 0);
    CHECK(t2 >= 0 && bind(t2, (struct sockaddr *)&ga, sizeof ga) < 0 && errno == EINVAL);   /* a stream never binds to a group */
    close(t2);
}

static void t_deliver(void) {
    g_name = "deliver";
    unsigned eth0 = if_nametoindex("eth0");
    CHECK(eth0 > 0);
    int a = udp6(5555, NULL), b = udp6(5555, "ff12::4242"), c = udp6(5556, NULL), d = udp6(5555, "ff12::4343");
    CHECK(a >= 0 && b >= 0 && c >= 0 && d >= 0);
    CHECK(inject_udp("ff12::4242", 5555, "before") == 0);
    CHECK(recv_text(a, 300)[0] == 0 && recv_text(b, 50)[0] == 0);           /* nobody joined: the host does not listen to the group */
    CHECK(join(a, "ff12::4242", eth0, 0) == 0);
    CHECK(igmp6_has("ff120000000000000000000000004242") == 1);
    CHECK(inject_udp("ff12::4242", 5555, "one") == 0);
    CHECK(!strcmp(recv_text(a, 2000), "one"));                               /* the socket that joined */
    CHECK(!strcmp(recv_text(b, 2000), "one"));                               /* a socket bound to the group and its port */
    CHECK(recv_text(c, 200)[0] == 0 && recv_text(d, 50)[0] == 0);           /* another port; another group */
    CHECK(inject_udp("ff12::4343", 5555, "other") == 0);
    CHECK(recv_text(a, 300)[0] == 0 && recv_text(d, 50)[0] == 0);           /* a group nobody joined stays out, even for a socket bound to it */
    CHECK(leave(a, "ff12::4242", eth0) == 0);
    CHECK(igmp6_has("ff120000000000000000000000004242") == 0);
    CHECK(inject_udp("ff12::4242", 5555, "two") == 0);
    CHECK(recv_text(a, 300)[0] == 0 && recv_text(b, 50)[0] == 0);           /* after the leave: out again */
    CHECK(join(c, "ff12::4242", eth0, 1) == 0);                              /* MCAST_JOIN_GROUP, by another socket: the group is in for all of the port's sockets */
    CHECK(inject_udp("ff12::4242", 5555, "three") == 0);
    CHECK(!strcmp(recv_text(a, 2000), "three"));
    close(c);                                                                /* the close ends the membership */
    CHECK(igmp6_has("ff120000000000000000000000004242") == 0);
    CHECK(inject_udp("ff12::4242", 5555, "four") == 0);
    CHECK(recv_text(a, 300)[0] == 0);
    struct sockaddr_in6 to;                                                  /* a socket bound to a group sends from an address of ours */
    memset(&to, 0, sizeof to);
    to.sin6_family = AF_INET6;
    to.sin6_port = htons(9);
    inet_pton(AF_INET6, "fec0::2", &to.sin6_addr);
    CHECK(sendto(b, "x", 1, 0, (struct sockaddr *)&to, sizeof to) == 1);
    close(a); close(b); close(d);
}

static void t_hold(const char *group, int ms) {
    g_name = "hold";
    int u = udp6(0, NULL);
    CHECK(u >= 0);
    CHECK(join(u, group, if_nametoindex("eth0"), 0) == 0);
    usleep((useconds_t)ms * 1000);
    close(u);
}

/* query v2|v1 [GROUP] [hop=N] [noalert=1] [mrd=MS] */
static void t_query(int argc, char **argv) {
    g_name = "query";
    CHECK(argc >= 3);
    int v1 = !strcmp(argv[2], "v1"), hop = 1, alert = 1, mrd = 300;
    const char *group = "::";
    for (int i = 3; i < argc; i++) {
        if (!strncmp(argv[i], "hop=", 4)) hop = atoi(argv[i] + 4);
        else if (!strcmp(argv[i], "noalert=1")) alert = 0;
        else if (!strncmp(argv[i], "mrd=", 4)) mrd = atoi(argv[i] + 4);
        else group = argv[i];
    }
    unsigned char src[16], dst[16], g[16], m[28], f[200];
    ip6(src, "fe80::99");
    ip6(g, group);
    if (!strcmp(group, "::")) ip6(dst, "ff02::1"); else memcpy(dst, g, 16);  /* a general query to all nodes, one about a group to the group */
    memset(m, 0, sizeof m);
    m[0] = !strcmp(argv[2], "report1") ? 131 : 130;                        /* report1: another listener's MLDv1 report for GROUP (to the group) */
    if (m[0] == 131) { v1 = 1; mrd = 0; }
    m[4] = (unsigned char)(mrd >> 8);
    m[5] = (unsigned char)mrd;
    memcpy(m + 8, g, 16);
    m[24] = 2;                                                               /* QRV 2 */
    m[25] = 125;                                                             /* QQIC: 125 s */
    CHECK(inject(f, frame6(f, src, dst, hop, alert, 58, m, v1 ? 24 : 28, 2)) == 0);
}

/* The kernel's DHCPv6 client on eth0 as /proc/net/dhcp6 shows it: its state and the transaction id it waits on. 0, or -1. */
static int client6(char *state, size_t sn, unsigned *xid, unsigned *sent) {
    FILE *f = fopen("/proc/net/dhcp6", "r");
    if (!f) return -1;
    char line[600];
    int rc = -1;
    while (fgets(line, sizeof line, f)) {
        char st[32];
        const char *x = strstr(line, " xid "), *s = strstr(line, " sent ");
        if (strncmp(line, "eth0 state ", 11) || !x || !s || sscanf(line + 11, "%31s", st) != 1) continue;
        snprintf(state, sn, "%s", st);
        *xid = (unsigned)strtoul(x + 5, NULL, 16);
        *sent = (unsigned)strtoul(s + 6, NULL, 10);
        rc = 0;
    }
    fclose(f);
    return rc;
}

static size_t d6opt(unsigned char *p, unsigned code, const void *data, size_t n) {
    p[0] = (unsigned char)(code >> 8); p[1] = (unsigned char)code;
    p[2] = (unsigned char)(n >> 8); p[3] = (unsigned char)n;
    memcpy(p + 4, data, n);
    return 4 + n;
}

static void put32(unsigned char *p, unsigned v) { p[0] = (unsigned char)(v >> 24); p[1] = (unsigned char)(v >> 16); p[2] = (unsigned char)(v >> 8); p[3] = (unsigned char)v; }

/* dhcp6 STATE advertise|reply [t1=S] [t2=S] [pref=S] [valid=S] [preference=N]: waits until the client is in STATE, then answers its transaction as a DHCPv6 server on the
 * link would (from fe80::99 port 547 to the client's link-local address, port 546; RFC 8415 sections 18.3.9 and 18.3.10): Server and Client Identifier, the IA_NA of the
 * client's IAID with fec0::d6:1, the name server 2001:db8::53 and the search list "dhcp6.test". The client's DUID-LL and IAID come from QEMU's default MAC address. */
static void t_dhcp6(int argc, char **argv) {
    static const unsigned char guest_mac[6] = { 0x52, 0x54, 0x00, 0x12, 0x34, 0x56 };
    g_name = "dhcp6";
    CHECK(argc >= 4);
    const char *want = argv[2];
    int adv = !strcmp(argv[3], "advertise");
    unsigned t1 = 3, t2 = 6, pref = 30, valid = 60, preference = 255;
    for (int i = 4; i < argc; i++) {
        if (!strncmp(argv[i], "t1=", 3)) t1 = (unsigned)atoi(argv[i] + 3);
        else if (!strncmp(argv[i], "t2=", 3)) t2 = (unsigned)atoi(argv[i] + 3);
        else if (!strncmp(argv[i], "pref=", 5)) pref = (unsigned)atoi(argv[i] + 5);
        else if (!strncmp(argv[i], "valid=", 6)) valid = (unsigned)atoi(argv[i] + 6);
        else if (!strncmp(argv[i], "preference=", 11)) preference = (unsigned)atoi(argv[i] + 11);
    }
    char st[32] = "";
    unsigned xid = 0, sent = 0;
    int ok = 0;
    for (int k = 0; k < 600 && !ok; k++) {                                   /* up to 30 s: in the state, and the client has spoken */
        if (client6(st, sizeof st, &xid, &sent) == 0 && !strcmp(st, want) && sent > 0) ok = 1;
        else usleep(50000);
    }
    printf("  the client is in state %s, transaction %06x\n", st, xid);
    CHECK(ok);
    unsigned char m[300], f[500], *p = m + 8;                                /* the UDP header first */
    unsigned char *d = p;
    *d++ = adv ? 2 : 7;                                                      /* Advertise / Reply */
    *d++ = (unsigned char)(xid >> 16); *d++ = (unsigned char)(xid >> 8); *d++ = (unsigned char)xid;
    unsigned char sid[10] = { 0, 3, 0, 1, 0x52, 0x56, 0, 0, 0, 0x99 }, cid[10] = { 0, 3, 0, 1 };
    memcpy(cid + 4, guest_mac, 6);
    d += d6opt(d, 2, sid, sizeof sid);
    d += d6opt(d, 1, cid, sizeof cid);
    if (adv) { unsigned char pr = (unsigned char)preference; d += d6opt(d, 7, &pr, 1); }
    unsigned char ia[12 + 28];
    put32(ia, 0x00123456);                                                   /* the IAID: the last four bytes of the MAC address */
    put32(ia + 4, t1);
    put32(ia + 8, t2);
    ia[12] = 0; ia[13] = 5; ia[14] = 0; ia[15] = 24;                         /* IA Address */
    ip6(ia + 16, "fec0::d6:1");
    put32(ia + 32, pref);
    put32(ia + 36, valid);
    d += d6opt(d, 3, ia, sizeof ia);
    unsigned char dns[16];
    ip6(dns, "2001:db8::53");
    d += d6opt(d, 23, dns, 16);
    static const unsigned char dom[] = { 5, 'd', 'h', 'c', 'p', '6', 4, 't', 'e', 's', 't', 0 };
    d += d6opt(d, 24, dom, sizeof dom);
    size_t n = (size_t)(d - m);
    m[0] = 547 >> 8; m[1] = 547 & 0xFF; m[2] = 546 >> 8; m[3] = 546 & 0xFF;
    m[4] = (unsigned char)(n >> 8); m[5] = (unsigned char)n;
    unsigned char src[16], dst[16];
    ip6(src, "fe80::99");
    ip6(dst, "fe80::5054:ff:fe12:3456");
    g_unicast_mac = guest_mac;
    CHECK(inject(f, frame6(f, src, dst, 64, 0, 17, m, n, 6)) == 0);
    g_unicast_mac = NULL;
}

int main(int argc, char **argv) {
    const char *cmd = argc > 1 ? argv[1] : "";
    if (!strcmp(cmd, "sockopts")) t_sockopts();
    else if (!strcmp(cmd, "deliver")) t_deliver();
    else if (!strcmp(cmd, "hold") && argc > 3) t_hold(argv[2], atoi(argv[3]));
    else if (!strcmp(cmd, "query")) t_query(argc, argv);
    else if (!strcmp(cmd, "dhcp6")) t_dhcp6(argc, argv);
    else { fprintf(stderr, "usage: mldtest sockopts|deliver|hold GROUP MS|query v1|v2 [GROUP] [hop=N] [noalert=1] [mrd=MS]|dhcp6 STATE advertise|reply [t1= t2= pref= valid= preference=]\n"); return 2; }
    printf("MLDTEST %s %s\n", cmd, g_failed ? "FAIL" : "PASS");
    return g_failed ? 1 : 0;
}
