/*
 * Sockets for the Linux personality (docs/COMPAT.md): socket, socketpair, accept4, sendmsg, recvmsg, sendmmsg, recvmmsg, sendfile, and the adaptations of
 * fcntl and ioctl that sockets need (F_DUPFD_CLOEXEC, FIONBIO). The calls whose arguments and results are the same as the native ones (bind, listen, connect,
 * accept, shutdown, getsockname, getpeername, sendto, recvfrom, setsockopt, getsockopt) are routed to the native handlers by the table in syscall.c; the
 * native sockets already use Linux's errno values, option numbers, flag values and sockaddr_in, which is why that is enough.
 *
 * AF_INET6 goes to the native handlers too (the structures are Linux's: sockaddr_in6, the IPV6_* option numbers; v4-mapped addresses and IPV6_V6ONLY work as on Linux).
 * The control messages of a UDP socket are made here from what the receive path kept with each datagram (IP_PKTINFO, IP_TTL, IP_TOS, IPV6_PKTINFO, IPV6_HOPLIMIT,
 * IPV6_TCLASS), and those of sendmsg are read here for one datagram (a source address, a TTL or hop limit, a TOS or traffic class). AF_NETLINK, AF_PACKET and
 * every other family answer EAFNOSUPPORT, and a C library falls back. Written from the manual pages socket(2), socketpair(2), accept(2), sendmsg(2), recvmsg(2),
 * sendmmsg(2), recvmmsg(2), sendfile(2), fcntl(2), ioctl_tty(2), cmsg(3), ip(7), ipv6(7), unix(7) and signal(7), RFC 3542 (the IPv6 control messages), and the
 * System V x86-64 ABI for the structure layouts (netabi.h); the behaviour is checked against a real Linux by tests/linux/src/net_*.c and net2_*.c.
 */
#include "linux.h"
#include "initcall.h"
#include "kernel.h"
#include "cpu.h"
#include "irq.h"
#include "numbers.h"
#include "netabi.h"
#include "calls.h"
#include "netsock.h"
#include "unixsock.h"
#include "pollq.h"

static inline Process *me(void) { return current->proc; }

#define SEND_CHUNK 65536                    /* bytes moved through a kernel buffer at a time */
#define UIO_MAXIOV 1024

static long native(int nr, TrapFrame *tf) {
    SyscallFn f = syscall_native(nr);
    return f ? f(tf) : -ENOSYS;
}

/* The file behind a descriptor that must be a socket (a reference to put back): EBADF, or ENOTSOCK for any other kind of file. */
static long socket_file(int fd, File **out) {
    File *f = fd_get_ref(me(), fd);
    if (!f) return -EBADF;
    if (f->fops != &g_inet_fops && !unix_is_sock(f)) { file_put(f); return -ENOTSOCK; }
    *out = f;
    return 0;
}

/* Has descriptor fd a time limit for the direction a call waits in: SO_SNDTIMEO for the sending calls and connect, SO_RCVTIMEO for the receiving ones and
 * accept? Linux's sock_intr_errno makes such a call EINTR when a handler interrupts it, SA_RESTART or not (signal(7)); signal.c asks before it restarts one.
 * False for a descriptor that is not a socket (or no longer open). */
bool lnx_sock_timed(int fd, bool sending) {
    File *f = fd_get_ref(me(), fd);
    if (!f) return false;
    bool timed = false;
    if (f->fops == &g_inet_fops) {
        net_lock();
        Sock *s = f->priv;
        timed = (sending ? s->sndtimeo : s->rcvtimeo) != 0;
        net_unlock();
    } else if (unix_is_sock(f)) {
        timed = unix_timeo(f, sending) != 0;
    }
    file_put(f);
    return timed;
}

/* ------------------------------------------------------------------ creating and accepting */

/* socket(domain, type, protocol): the type may carry SOCK_NONBLOCK and SOCK_CLOEXEC, which the native call understands too. */
long lnx_socket(TrapFrame *tf) {
    int domain = (int)A0(tf), type = (int)A1(tf), protocol = (int)A2(tf);
    if (type & ~(LNX_SOCK_TYPE_MASK | LNX_SOCK_NONBLOCK | LNX_SOCK_CLOEXEC)) return -EINVAL;
    if (domain == LNX_AF_UNIX) {
        if (protocol != 0 && protocol != LNX_AF_UNIX) return -EPROTONOSUPPORT;                  /* unix(7): the protocol is 0 (or PF_UNIX, which is 1) */
    } else if (domain != LNX_AF_INET && domain != LNX_AF_INET6) {
        return -EAFNOSUPPORT;                                  /* NETLINK, PACKET, ...: not here */
    }
    return native(SYS_socket, tf);
}

/* socketpair(domain, type, protocol, sv): the native call takes (type, sv). Only UNIX-domain pairs exist. */
long lnx_socketpair(TrapFrame *tf) {
    int domain = (int)A0(tf), type = (int)A1(tf), protocol = (int)A2(tf);
    if (type & ~(LNX_SOCK_TYPE_MASK | LNX_SOCK_NONBLOCK | LNX_SOCK_CLOEXEC)) return -EINVAL;
    if (domain != LNX_AF_UNIX) return domain == LNX_AF_INET || domain == LNX_AF_INET6 ? -EOPNOTSUPP : -EAFNOSUPPORT;
    if (protocol != 0 && protocol != LNX_AF_UNIX) return -EPROTONOSUPPORT;
    TrapFrame t = *tf;
    t.rdi = (u64)(long)type;
    t.rsi = A3(tf);
    return native(SYS_socketpair, &t);
}

/* accept4(fd, addr, addrlen, flags): accept, and the new descriptor may be made non-blocking and close-on-exec at once. */
long lnx_accept4(TrapFrame *tf) {
    int flags = (int)A3(tf);
    if (flags & ~(LNX_SOCK_NONBLOCK | LNX_SOCK_CLOEXEC)) return -EINVAL;
    long fd = native(SYS_accept, tf);
    if (fd >= 0 && flags) {
        File *nf = fd_get_ref(me(), (int)fd);                  /* (a reference: a sibling may close the new descriptor at once; review-linux-abi, finding 26) */
        if (nf && (flags & LNX_SOCK_NONBLOCK)) nf->flags |= O_NONBLOCK;
        if (nf) file_put(nf);
        if (flags & LNX_SOCK_CLOEXEC) fd_setflags(me(), (int)fd, FD_CLOEXEC, 0);
    }
    return fd;
}

/* ------------------------------------------------------------------ vectored messages */

/* The program's iovec array, copied in (kmalloc; the caller frees it). At most UIO_MAXIOV elements; the lengths add up to *total (EINVAL if that overflows). */
static long iov_load(u64 uiov, u64 cnt, struct lnx_iov **out, size_t *total) {
    *out = NULL;
    *total = 0;
    if (cnt > UIO_MAXIOV) return -EMSGSIZE;
    struct lnx_iov *v = kmalloc(cnt ? cnt * sizeof *v : 1);
    if (!v) return -ENOMEM;
    if (cnt && copy_from_user(v, (const void *)uiov, cnt * sizeof *v)) { kfree(v); return -EFAULT; }
    u64 sum = 0;
    for (u64 i = 0; i < cnt; i++) {
        if (v[i].iov_len > 0x7ffff000UL || sum + v[i].iov_len > 0x7ffff000UL) { kfree(v); return -EINVAL; }
        sum += v[i].iov_len;
    }
    *out = v;
    *total = (size_t)sum;
    return 0;
}

typedef struct IovCur { const struct lnx_iov *v; u64 cnt, i, off; } IovCur;

/* Copies up to n bytes from the user buffers at the cursor into dst; *got says how many arrived (fewer only at the end of the vector). */
static long iov_gather(IovCur *c, u8 *dst, size_t n, size_t *got) {
    size_t done = 0;
    while (done < n && c->i < c->cnt) {
        u64 room = c->v[c->i].iov_len - c->off;
        size_t take = (size_t)MIN((u64)(n - done), room);
        if (take && copy_from_user(dst + done, (const u8 *)c->v[c->i].iov_base + c->off, take)) return -EFAULT;
        done += take;
        c->off += take;
        if (c->off >= c->v[c->i].iov_len) { c->i++; c->off = 0; }
    }
    *got = done;
    return 0;
}

/* The other direction: spreads src over the user buffers at the cursor. */
static long iov_scatter(IovCur *c, const u8 *src, size_t n) {
    size_t done = 0;
    while (done < n && c->i < c->cnt) {
        u64 room = c->v[c->i].iov_len - c->off;
        size_t take = (size_t)MIN((u64)(n - done), room);
        if (take && copy_to_user((u8 *)c->v[c->i].iov_base + c->off, src + done, take)) return -EFAULT;
        done += take;
        c->off += take;
        if (c->off >= c->v[c->i].iov_len) { c->i++; c->off = 0; }
    }
    return 0;
}

/* ---- control messages: SCM_RIGHTS (open files) and SCM_CREDENTIALS travel with a message on a UNIX socket */

#define OPTMEM_MAX 20480                    /* the most control data one sendmsg may carry (Linux's optmem_max) */

static void files_put_all(File **fds, int n) {
    for (int i = 0; i < n; i++) file_put(fds[i]);
    kfree(fds);
}

struct lnx_in_pktinfo { s32 ipi_ifindex; u32 ipi_spec_dst, ipi_addr; };       /* IP_PKTINFO (12 bytes; the addresses in network order) */
struct lnx_in6_pktinfo { u8 ipi6_addr[16]; s32 ipi6_ifindex; };               /* IPV6_PKTINFO (20 bytes) */

/* An SCM_CREDENTIALS a program sends must name itself: its process, one of its user ids and one of its group ids; root may name anybody (Linux's
 * scm_check_creds asks for CAP_SYS_ADMIN, CAP_SETUID and CAP_SETGID). EPERM otherwise. */
static long creds_check(const struct lnx_ucred *c) {
    Process *p = me();
    if (p->cred.uid == 0) return 0;
    if (c->pid != p->pid) return -EPERM;
    if (c->uid != p->cred.uid && c->uid != p->ruid) return -EPERM;
    if (c->gid != p->cred.gid && c->gid != p->rgid) return -EPERM;
    return 0;
}

/* One control message of an Internet socket's sendmsg at the level of its family (ip_cmsg_send, ip6_datagram_send_ctl): the source address, the TTL or hop
 * limit, the TOS byte or traffic class of this datagram; the lengths and ranges Linux checks, EINVAL for anything else at that level. */
static long cmsg_inet(bool v6, const struct lnx_cmsghdr *h, const u8 *data, size_t dlen, SendOpts *o) {
    int iv = 0;
    if (dlen >= sizeof iv) memcpy(&iv, data, sizeof iv);
    if (!v6) {
        switch (h->cmsg_type) {
        case LNX_IP_PKTINFO: {
            if (h->cmsg_len != LNX_CMSG_LEN(sizeof(struct lnx_in_pktinfo))) return -EINVAL;
            struct lnx_in_pktinfo pi;
            memcpy(&pi, data, sizeof pi);
            if (pi.ipi_ifindex && (pi.ipi_ifindex < 0 || !netdev_by_index(pi.ipi_ifindex - 1))) return -ENODEV;
            o->have_src = pi.ipi_spec_dst != 0;                                 /* 0.0.0.0: the source the route picks */
            o->src4 = ntoh32(pi.ipi_spec_dst);
            return 0;
        }
        case LNX_IP_TTL:
            if (h->cmsg_len != LNX_CMSG_LEN(sizeof(int)) || iv < 1 || iv > 255) return -EINVAL;
            o->ttl = iv;
            return 0;
        case LNX_IP_TOS:
            if (h->cmsg_len == LNX_CMSG_LEN(1)) iv = data[0];
            else if (h->cmsg_len != LNX_CMSG_LEN(sizeof(int))) return -EINVAL;
            if (iv < 0 || iv > 255) return -EINVAL;
            o->tos = iv;
            return 0;
        default:
            return -EINVAL;
        }
    }
    switch (h->cmsg_type) {
    case LNX_IPV6_PKTINFO: {
        if (h->cmsg_len < LNX_CMSG_LEN(sizeof(struct lnx_in6_pktinfo))) return -EINVAL;
        struct lnx_in6_pktinfo pi;
        memcpy(&pi, data, sizeof pi);
        if (pi.ipi6_ifindex && (pi.ipi6_ifindex < 0 || !netdev_by_index(pi.ipi6_ifindex - 1))) return -ENODEV;
        In6 a;
        memcpy(a.b, pi.ipi6_addr, 16);
        if (!in6_is_any(&a)) {
            if (in6_is_linklocal(&a) && !pi.ipi6_ifindex) return -EINVAL;   /* a link-local source needs its card */
            o->have_src = true;
            o->src6 = a;
        }
        return 0;
    }
    case LNX_IPV6_HOPLIMIT:
    case LNX_IPV6_TCLASS:
        if (h->cmsg_len != LNX_CMSG_LEN(sizeof(int)) || iv < -1 || iv > 255) return -EINVAL;
        if (h->cmsg_type == LNX_IPV6_HOPLIMIT) o->ttl = iv; else o->tos = iv;      /* -1: the socket's own */
        return 0;
    default:
        return -EINVAL;
    }
}

/* Reads the control messages of a sendmsg as Linux's __scm_send, ip_cmsg_send and ip6_datagram_send_ctl do (cmsg(3), unix(7), ip(7), ipv6(7)).
 * A UNIX socket: each SCM_RIGHTS gives the open files its descriptors name (references; *fds is a kmalloc'd array of *nfds files); an SCM_CREDENTIALS must be
 * well formed and name the caller (creds_check) -- the credentials that travel are the caller's own either way --; any other type at SOL_SOCKET is EINVAL and
 * the other levels are ignored. An Internet socket: SCM_RIGHTS and SCM_CREDENTIALS mean nothing there and are ignored, any other SOL_SOCKET type is EINVAL;
 * at the level of the socket's family (SOL_IP for AF_INET, SOL_IPV6 for AF_INET6) cmsg_inet fills *o, and the other levels are ignored. */
static long cmsg_collect(const struct lnx_msghdr *mh, File *sf, File ***fds, int *nfds, SendOpts *o) {
    *fds = NULL;
    *nfds = 0;
    memset(o, 0, sizeof *o);
    o->ttl = o->tos = -1;
    bool inet = sf->fops == &g_inet_fops, v6 = false;
    if (inet) {
        net_lock();
        v6 = ((Sock *)sf->priv)->family == AF_INET6;                            /* (the family never changes after socket()) */
        net_unlock();
    }
    size_t total = (size_t)mh->msg_controllen;
    if (!mh->msg_control || !total) return 0;
    if (total > OPTMEM_MAX) return -ENOBUFS;
    u8 *ctl = kmalloc(total);
    if (!ctl) return -ENOMEM;
    if (copy_from_user(ctl, (const void *)mh->msg_control, total)) { kfree(ctl); return -EFAULT; }
    long rc = 0;
    File **files = NULL;
    int n = 0;
    size_t off = 0;
    while (!rc && total - off >= sizeof(struct lnx_cmsghdr)) {
        struct lnx_cmsghdr h;
        memcpy(&h, ctl + off, sizeof h);
        if (h.cmsg_len < sizeof h || h.cmsg_len > total - off) { rc = -EINVAL; break; }
        size_t dlen = (size_t)h.cmsg_len - sizeof h;
        const u8 *data = ctl + off + sizeof h;
        if (h.cmsg_level == LNX_SOL_SOCKET && h.cmsg_type == LNX_SCM_RIGHTS) {
            if (!inet) {
                int count = (int)(dlen / 4);
                if (dlen % 4 || n + count > UNIX_MAX_FDS) { rc = -EINVAL; break; }
                if (!files && count) {
                    files = kmalloc(UNIX_MAX_FDS * sizeof *files);
                    if (!files) { rc = -ENOMEM; break; }
                }
                for (int i = 0; i < count; i++) {
                    int fd;
                    memcpy(&fd, data + 4 * i, sizeof fd);
                    File *f = fd_get_ref(me(), fd);
                    if (!f) { rc = -EBADF; break; }
                    files[n++] = f;
                }
            }
        } else if (h.cmsg_level == LNX_SOL_SOCKET && h.cmsg_type == LNX_SCM_CREDENTIALS) {
            if (!inet) {
                struct lnx_ucred c;
                if (dlen != sizeof c) rc = -EINVAL;
                else { memcpy(&c, data, sizeof c); rc = creds_check(&c); }
            }
        } else if (h.cmsg_level == LNX_SOL_SOCKET) {
            rc = -EINVAL;
        } else if (inet && h.cmsg_level == (v6 ? LNX_SOL_IPV6 : LNX_SOL_IP)) {
            rc = cmsg_inet(v6, &h, data, dlen, o);
        }
        /* The last message's padding may lie beyond msg_controllen: libwayland sends CMSG_LEN, not CMSG_SPACE, of its descriptors (20 bytes for
         * one). Stepping past the end would make total - off wrap and the next header be read from beyond the buffer: a kernel #GP in memcpy
         * (GTK 3's first wl_shm.create_pool did it, 2026-12-08). Linux's CMSG_NXTHDR ends the walk there too. */
        size_t step = LNX_CMSG_ALIGN((size_t)h.cmsg_len);
        if (step > total - off) break;
        off += step;
    }
    kfree(ctl);
    if (rc) {
        if (files) files_put_all(files, n);
        return rc;
    }
    *fds = files;
    *nfds = n;
    return 0;
}

/* sendmsg for one message: the iovec elements are gathered into kernel buffers and sent; a stream goes out in pieces of SEND_CHUNK (the files of a control
 * message go with the first), a datagram as one. */
static long msg_send(File *f, const struct lnx_msghdr *mh, int flags) {
    struct lnx_iov *iov;
    size_t total;
    long rc = iov_load(mh->msg_iov, mh->msg_iovlen, &iov, &total);
    if (rc) return rc;
    bool inet = f->fops == &g_inet_fops;
    bool dgram = inet ? ((Sock *)f->priv)->kind != SK_TCP : unix_is_dgram(f);       /* the kind never changes after socket() */
    File **fds;
    int nfds;
    SendOpts opts;
    rc = cmsg_collect(mh, f, &fds, &nfds, &opts);
    if (rc) { kfree(iov); return rc; }
    SockAddr to;
    bool have = false;
    if (mh->msg_name && mh->msg_namelen && inet) {
        net_lock();
        u8 fam = ((Sock *)f->priv)->family;                                     /* (the family never changes after socket()) */
        net_unlock();
        rc = sk_get_addr_fam(fam, mh->msg_name, mh->msg_namelen, &to);
        if (rc) { kfree(iov); if (fds) files_put_all(fds, nfds); return rc; }
        have = true;
    }
    size_t chunk = dgram ? total : MIN(total, (size_t)SEND_CHUNK);
    u8 *k = (dgram && total > (inet ? 65507u : 130000u)) ? NULL : kmalloc(chunk ? chunk : 1);
    if (!k) {
        kfree(iov);
        if (fds) files_put_all(fds, nfds);
        return dgram && total > (inet ? 65507u : 130000u) ? -EMSGSIZE : -ENOMEM;
    }
    IovCur cur = { iov, mh->msg_iovlen, 0, 0 };
    size_t sent = 0;
    rc = 0;
    do {
        size_t want = MIN(total - sent, chunk), got = 0;
        long e = iov_gather(&cur, k, want, &got);
        if (e) { rc = sent ? (long)sent : e; break; }
        ssize_t w;
        if (inet) {
            w = sk_send_opts(f, k, want, flags, have ? &to : NULL, &opts);
        } else {
            File **mine = fds;                                              /* handed over: the callee puts them if the send fails */
            int nmine = nfds;
            fds = NULL;
            nfds = 0;
            w = unix_send_msg(f, k, want, flags, mh->msg_name && mh->msg_namelen ? mh->msg_name : 0, mh->msg_namelen, mine, nmine);
        }
        if (w < 0) { rc = sent ? (long)sent : w; break; }
        sent += (size_t)w;
        rc = (long)sent;
        if ((size_t)w < want) break;
    } while (sent < total);
    if (fds) files_put_all(fds, nfds);                                      /* never handed over (an Internet socket, or the loop did not get there) */
    kfree(k);
    kfree(iov);
    return rc;
}

/* The control data of a received message, written at msg_control as Linux's put_cmsg does: a message that does not fit whole is cut to the room that is left
 * (its cmsg_len says how much was stored) and MSG_CTRUNC is set; with less room than a header nothing is stored, and MSG_CTRUNC too. */
typedef struct CmsgOut { u64 base; size_t room, used; u32 *flags; long err; } CmsgOut;

static void put_cmsg(CmsgOut *o, int level, int type, const void *data, size_t len) {
    size_t left = o->room - o->used;
    if (!o->base || left < sizeof(struct lnx_cmsghdr)) { *o->flags |= LNX_MSG_CTRUNC; return; }
    size_t cmlen = LNX_CMSG_LEN(len);
    if (left < cmlen) { *o->flags |= LNX_MSG_CTRUNC; cmlen = left; }
    struct lnx_cmsghdr h = { cmlen, level, type };
    u8 *at = (u8 *)o->base + o->used;
    if (copy_to_user(at, &h, sizeof h) || copy_to_user(at + sizeof h, data, cmlen - sizeof h)) o->err = -EFAULT;
    o->used += MIN(LNX_CMSG_SPACE(len), left);
}

/* Builds the control data of a received message at msg_control: the sender's credentials for a socket that asked (SO_PASSCRED), then the descriptors, which
 * become descriptors of this process. What does not fit is dropped and MSG_CTRUNC says so. Sets msg_controllen to the bytes used. */
static long cmsg_build(struct lnx_msghdr *mh, UnixCtl *ctl, int rflags, u32 *out_flags) {
    size_t room = mh->msg_control ? (size_t)mh->msg_controllen : 0, used = 0;
    long rc = 0;
    if (ctl->have_cred) {
        struct lnx_ucred c = { ctl->pid, ctl->uid, ctl->gid };
        CmsgOut o = { mh->msg_control, room, used, out_flags, 0 };
        put_cmsg(&o, LNX_SOL_SOCKET, LNX_SCM_CREDENTIALS, &c, sizeof c);
        used = o.used;
        rc = o.err;
    }
    if (ctl->nfds) {
        int fit = 0;
        if (ctl->fds && room - used >= LNX_CMSG_LEN(sizeof(int)))
            fit = (int)MIN((u64)ctl->nfds, (room - used - sizeof(struct lnx_cmsghdr)) / sizeof(int));
        if (fit < ctl->nfds) *out_flags |= LNX_MSG_CTRUNC;
        int fdnums[UNIX_MAX_FDS], made = 0;
        for (int i = 0; ctl->fds && i < ctl->nfds; i++) {
            if (i < fit) {
                long fd = fd_install(me(), ctl->fds[i], 0, (rflags & LNX_MSG_CMSG_CLOEXEC) ? FD_CLOEXEC : 0);
                if (fd >= 0) { fdnums[made++] = (int)fd; continue; }
                *out_flags |= LNX_MSG_CTRUNC;
            }
            file_put(ctl->fds[i]);                                           /* no room for it, or no free descriptor */
        }
        kfree(ctl->fds);
        ctl->fds = NULL;
        if (made) {
            struct lnx_cmsghdr h = { LNX_CMSG_LEN((size_t)made * sizeof(int)), LNX_SOL_SOCKET, LNX_SCM_RIGHTS };
            if (copy_to_user((u8 *)mh->msg_control + used, &h, sizeof h) || copy_to_user((u8 *)mh->msg_control + used + sizeof h, fdnums, (size_t)made * sizeof(int)))
                rc = -EFAULT;
            used += MIN(LNX_CMSG_SPACE((size_t)made * sizeof(int)), room - used);
        }
    }
    mh->msg_controllen = used;
    return rc;
}

/* The control messages of a datagram that a UDP socket received, for the options it set, in Linux's order (udp_recvmsg, udpv6_recvmsg): an AF_INET socket gets
 * IP_PKTINFO (the card, the local address a reply would come from, the destination of the packet), IP_TTL and IP_TOS; an AF_INET6 socket gets IPV6_PKTINFO
 * (the destination, v4-mapped for an IPv4 packet, and the card), then for an IPv6 packet IPV6_HOPLIMIT and IPV6_TCLASS, for an IPv4 one the IP_ messages it
 * asked for at the IP level. A stream and the other kinds deliver none. Sets msg_controllen to the bytes used. */
static long inet_cmsg_build(File *f, struct lnx_msghdr *mh, const SockAddr *from, const RecvMeta *mt, u32 *out_flags) {
    Sock *s = f->priv;
    net_lock();
    bool udp = s->kind == SK_UDP, v6sock = s->family == AF_INET6;
    bool pk4 = s->pktinfo4, ttl4 = s->recvttl, tos4 = s->recvtos, pk6 = s->recvpktinfo, hl6 = s->recvhoplimit, tc6 = s->recvtclass;
    u32 devaddr = 0;
    if (udp && (mt->dst4 == 0xFFFFFFFFu || (mt->dst4 >> 28) == 14) && mt->ifindex) {            /* broadcast or multicast: a reply comes from the card's address */
        NetDev *d = netdev_by_index((int)mt->ifindex - 1);
        devaddr = d ? d->addr : 0;
    }
    net_unlock();
    CmsgOut o = { mh->msg_control, mh->msg_control ? (size_t)mh->msg_controllen : 0, 0, out_flags, 0 };
    if (udp) {
        bool pkt6 = from->fam == AF_INET6;
        if (v6sock && pk6) {
            struct lnx_in6_pktinfo pi;
            memset(&pi, 0, sizeof pi);
            if (pkt6) memcpy(pi.ipi6_addr, mt->dst6.b, 16);
            else { In6 m; in6_set_v4mapped(&m, mt->dst4); memcpy(pi.ipi6_addr, m.b, 16); }
            pi.ipi6_ifindex = (s32)mt->ifindex;
            put_cmsg(&o, LNX_SOL_IPV6, LNX_IPV6_PKTINFO, &pi, sizeof pi);
        }
        if (!pkt6) {
            if (pk4) {
                struct lnx_in_pktinfo pi = { (s32)mt->ifindex, hton32(devaddr ? devaddr : mt->dst4), hton32(mt->dst4) };
                put_cmsg(&o, LNX_SOL_IP, LNX_IP_PKTINFO, &pi, sizeof pi);
            }
            if (ttl4) { int v = mt->ttl; put_cmsg(&o, LNX_SOL_IP, LNX_IP_TTL, &v, sizeof v); }
            if (tos4) { u8 v = mt->tos; put_cmsg(&o, LNX_SOL_IP, LNX_IP_TOS, &v, sizeof v); }
        } else {
            if (hl6) { int v = mt->ttl; put_cmsg(&o, LNX_SOL_IPV6, LNX_IPV6_HOPLIMIT, &v, sizeof v); }
            if (tc6) { int v = mt->tos; put_cmsg(&o, LNX_SOL_IPV6, LNX_IPV6_TCLASS, &v, sizeof v); }
        }
    }
    mh->msg_controllen = o.used;
    return o.err;
}

/* recvmsg for one message. A stream gets up to the room in the vector (all of it with MSG_WAITALL); a datagram is one message, cut to the room with MSG_TRUNC set
 * in msg_flags if it was longer (and with MSG_TRUNC given, the result is the real length). The sender's address is stored for a datagram socket, and the control
 * messages (files, credentials) of a UNIX socket in msg_control. */
static long msg_recv(File *f, struct lnx_msghdr *mh, int flags) {
    struct lnx_iov *iov;
    size_t cap;
    long rc = iov_load(mh->msg_iov, mh->msg_iovlen, &iov, &cap);
    if (rc) return rc;
    bool inet = f->fops == &g_inet_fops;
    bool dgram = inet ? ((Sock *)f->priv)->kind != SK_TCP : unix_is_dgram(f);
    size_t chunk = dgram ? MIN(cap, inet ? (size_t)65536 : (size_t)130000) : MIN(cap, (size_t)SEND_CHUNK);
    u8 *k = kmalloc(chunk ? chunk : 1);
    if (!k) { kfree(iov); return -ENOMEM; }
    IovCur cur = { iov, mh->msg_iovlen, 0, 0 };
    size_t got_total = 0, full = 0;
    SockAddr from;
    memset(&from, 0, sizeof from);
    u32 out_flags = 0;
    UnixCtl uctl;
    memset(&uctl, 0, sizeof uctl);
    uctl.want_fds = mh->msg_control && mh->msg_controllen;
    RecvMeta meta;
    memset(&meta, 0, sizeof meta);
    rc = 0;
    for (;;) {
        size_t want = MIN(cap - got_total, chunk);
        ssize_t r = inet ? sk_recv_meta(f, k, want, flags & ~LNX_MSG_TRUNC, &from, &full, &meta)
                         : unix_recv_msg(f, k, want, flags & ~LNX_MSG_TRUNC, &uctl);
        if (r < 0) { rc = got_total ? (long)got_total : r; break; }
        long e = iov_scatter(&cur, k, (size_t)r);
        if (e) { rc = got_total ? (long)got_total : e; break; }
        got_total += (size_t)r;
        rc = (long)got_total;
        if (!inet && dgram) full = uctl.full;
        if (dgram) {
            if (full > (size_t)r) out_flags |= LNX_MSG_TRUNC;
            if (flags & LNX_MSG_TRUNC) rc = (long)full;
            break;
        }
        if (r == 0 || !(flags & LNX_MSG_WAITALL) || got_total >= cap || (size_t)r < want) break;
        if (!inet && uctl.nfds) break;                                      /* the files of the next message start another call */
    }
    kfree(k);
    kfree(iov);
    if (rc < 0) {
        if (uctl.fds) files_put_all(uctl.fds, uctl.nfds);
        return rc;
    }
    long ce = 0;
    if (!inet) ce = cmsg_build(mh, &uctl, flags, &out_flags);
    else if (dgram) ce = inet_cmsg_build(f, mh, &from, &meta, &out_flags);
    else mh->msg_controllen = 0;                                            /* a TCP stream delivers no control messages */
    mh->msg_flags = out_flags;
    if (ce) return ce;
    if (mh->msg_name && mh->msg_namelen) {
        if (inet && dgram) {
            u8 sa[sizeof(struct gsockaddr_in6)];
            net_lock();
            u8 fam = ((Sock *)f->priv)->family;
            net_unlock();
            size_t sl = sk_addr_bytes(fam, &from, sa);                          /* a sockaddr_in, or a sockaddr_in6 for an AF_INET6 socket */
            size_t n = MIN((size_t)mh->msg_namelen, sl);
            if (copy_to_user((void *)mh->msg_name, sa, n)) return -EFAULT;
            mh->msg_namelen = (u32)sl;
        } else if (!inet && dgram && uctl.fromlen) {
            struct { u16 sun_family; char sun_path[UNIX_NAME_MAX]; } sun;     /* a full sun_path and the NUL the kernel added: 111 bytes (unixsock.h) */
            memset(&sun, 0, sizeof sun);
            sun.sun_family = LNX_AF_UNIX;
            memcpy(sun.sun_path, uctl.from, uctl.fromlen);
            size_t full_len = sizeof(u16) + uctl.fromlen;
            if (copy_to_user((void *)mh->msg_name, &sun, MIN((size_t)mh->msg_namelen, full_len))) return -EFAULT;
            mh->msg_namelen = (u32)full_len;
        } else {
            mh->msg_namelen = 0;                                            /* a connected stream, or a sender without a name, has no address to report */
        }
    } else {
        mh->msg_namelen = 0;
    }
    return rc;
}

long lnx_sendmsg(TrapFrame *tf) {
    File *f;
    long rc = socket_file((int)A0(tf), &f);
    if (rc) return rc;
    struct lnx_msghdr mh;
    if (copy_from_user(&mh, (const void *)A1(tf), sizeof mh)) rc = -EFAULT;
    else rc = msg_send(f, &mh, (int)A2(tf));
    file_put(f);
    return rc;
}

long lnx_recvmsg(TrapFrame *tf) {
    File *f;
    long rc = socket_file((int)A0(tf), &f);
    if (rc) return rc;
    struct lnx_msghdr mh;
    if (copy_from_user(&mh, (const void *)A1(tf), sizeof mh)) { file_put(f); return -EFAULT; }
    rc = msg_recv(f, &mh, (int)A2(tf));
    if (rc >= 0 && copy_to_user((void *)A1(tf), &mh, sizeof mh)) rc = -EFAULT;       /* msg_namelen, msg_controllen and msg_flags have changed */
    file_put(f);
    return rc;
}

/* The native personality's sendmsg and recvmsg (SYS_sendmsg, SYS_recvmsg, 2026-12-08: the descriptor passing a Wayland bridge needs, docs/WAYLAND.md phase W0) are
 * these same two handlers, not a second copy: the native struct msghdr, struct cmsghdr, struct iovec and struct ucred (user/libc/include/sys/socket.h) have Linux's
 * layout, and SOL_SOCKET, SCM_RIGHTS, SCM_CREDENTIALS, SO_PASSCRED and the MSG_ flags have Linux's values (shared/netabi.h), as the native sockets' other numbers
 * always had. What a personality changes is decided further down by the caller's own ABI, as for recv (unix_recv_msg: a stream whose peer closed with data unread
 * gives a Linux program ECONNRESET once, a native one end of file). Registered here, as l3.c registers the native mknod, because the work is here. */
static void native_msg_init(void) {
    syscall_register(SYS_sendmsg, lnx_sendmsg);
    syscall_register(SYS_recvmsg, lnx_recvmsg);
}
INITCALL(native_msg_init);

/* sendmmsg(fd, msgvec, vlen, flags): the messages one after the other; the result is how many went out, an error only if the first one failed. */
long lnx_sendmmsg(TrapFrame *tf) {
    File *f;
    long rc = socket_file((int)A0(tf), &f);
    if (rc) return rc;
    u64 vlen = MIN(A2(tf), (u64)UIO_MAXIOV);
    long sent = 0;
    for (u64 i = 0; i < vlen; i++) {
        struct lnx_mmsghdr mm;
        u64 at = A1(tf) + i * sizeof mm;
        if (copy_from_user(&mm, (const void *)at, sizeof mm)) { rc = -EFAULT; break; }
        rc = msg_send(f, &mm.msg_hdr, (int)A3(tf));
        if (rc < 0) break;
        mm.msg_len = (u32)rc;
        if (copy_to_user((u8 *)at + offsetof(struct lnx_mmsghdr, msg_len), &mm.msg_len, sizeof mm.msg_len)) { rc = -EFAULT; break; }
        sent++;
    }
    file_put(f);
    return sent ? sent : rc;
}

/* recvmmsg(fd, msgvec, vlen, flags, timeout): up to vlen messages; MSG_WAITFORONE makes everything after the first one non-blocking; the timeout is looked at
 * between messages, as the manual page admits. */
long lnx_recvmmsg(TrapFrame *tf) {
    File *f;
    long rc = socket_file((int)A0(tf), &f);
    if (rc) return rc;
    int flags = (int)A3(tf);
    u64 deadline = ~0ULL;
    if (A4(tf)) {
        rc = deadline_from_timespec((const void *)A4(tf), &deadline);
        if (rc) { file_put(f); return rc; }
    }
    u64 vlen = MIN(A2(tf), (u64)UIO_MAXIOV);
    long got = 0;
    rc = 0;
    for (u64 i = 0; i < vlen; i++) {
        struct lnx_mmsghdr mm;
        u64 at = A1(tf) + i * sizeof mm;
        if (copy_from_user(&mm, (const void *)at, sizeof mm)) { rc = -EFAULT; break; }
        rc = msg_recv(f, &mm.msg_hdr, flags & ~LNX_MSG_WAITFORONE);
        if (rc < 0) break;
        mm.msg_len = (u32)rc;
        if (copy_to_user((void *)at, &mm, sizeof mm)) { rc = -EFAULT; break; }
        got++;
        if (flags & LNX_MSG_WAITFORONE) flags |= LNX_MSG_DONTWAIT;
        if (deadline != ~0ULL && uptime_ms() >= deadline) break;
    }
    file_put(f);
    if (got) return got;
    return rc;
}

/* ------------------------------------------------------------------ sendfile */

/* sendfile(out_fd, in_fd, offset, count): copies from a regular file to any descriptor through a kernel buffer. With an offset the file position is left alone and
 * the offset advances; without one the file's position moves. A short result (the output is full, or the file ended) is not an error. */
long lnx_sendfile(TrapFrame *tf) {
    File *out = fd_get_ref(me(), (int)A0(tf)), *in = fd_get_ref(me(), (int)A1(tf));
    long rc = 0;
    if (!out || !in) { rc = -EBADF; goto done; }
    if ((in->flags & O_ACCMODE) == O_WRONLY || (out->flags & O_ACCMODE) == O_RDONLY) { rc = -EBADF; goto done; }
    if (!in->vn || !S_ISREG(in->vn->mode) || in->fops) { rc = -EINVAL; goto done; }             /* the input must be something that can be read at an offset */
    s64 off = (s64)in->off;
    if (A2(tf) && copy_from_user(&off, (const void *)A2(tf), sizeof off)) { rc = -EFAULT; goto done; }
    if (off < 0) { rc = -EINVAL; goto done; }
    u64 count = MIN(A3(tf), (u64)0x7ffff000);
    u8 *k = kmalloc(SEND_CHUNK);
    if (!k) { rc = -ENOMEM; goto done; }
    long total = 0;
    u64 saved = in->off;
    while ((u64)total < count) {
        size_t want = (size_t)MIN(count - (u64)total, (u64)SEND_CHUNK);
        in->off = (u64)off;
        ssize_t r = vfs_read(in, k, want);
        if (r < 0) { rc = total ? total : r; break; }
        if (r == 0) { rc = total; break; }
        ssize_t w = vfs_write(out, k, (size_t)r);
        if (w < 0) { rc = total ? total : w; break; }
        total += w;
        off += w;
        rc = total;
        if (w < r || (size_t)r < want) break;
    }
    in->off = saved;
    kfree(k);
    if (A2(tf)) { if (copy_to_user((void *)A2(tf), &off, sizeof off)) rc = -EFAULT; }
    else in->off = (u64)off;
done:
    if (out) file_put(out);
    if (in) file_put(in);
    return rc;
}

/* ------------------------------------------------------------------ fcntl and ioctl */
