/*
 * MLD: Multicast Listener Discovery, the host side (docs/NETWORK.md, "MLD"). A switch that snoops MLD forwards a multicast group only to the ports whose hosts said
 * that they listen to it, and a router learns from the same reports which groups have listeners on a link; a host that never reports may stop hearing the neighbour
 * solicitations for its own addresses on such a network. This file reports every group the host listens to on a card: the solicited-node group of each address (the
 * stack's own) and the groups that sockets joined. The link-scope all-nodes group ff02::1 and the groups of scope 0 and 1 are never reported (RFC 3810 section 6).
 *
 * Written from RFC 3810 (MLDv2: the message formats of section 5, the host's behaviour of section 6, the timers of section 9, the compatibility with MLDv1 queriers
 * of section 8), RFC 2710 (MLDv1: the query, report and done messages and the host's state machine of section 4), RFC 3590 (the source address: the card's
 * link-local address, or :: while it is still tentative), RFC 2711 (the router alert option) and RFC 4862 section 5.4.2 (a node joins the solicited-node group of a
 * tentative address before it probes for it). The socket options follow RFC 3493 section 5.2 (IPV6_JOIN_GROUP, IPV6_LEAVE_GROUP), RFC 3678 section 5.1
 * (MCAST_JOIN_GROUP, MCAST_LEAVE_GROUP) and the layout of Linux's structures (ipv6(7)).
 *
 * What this does, briefly: a group that the host starts to listen to gets a state change report at once and [Robustness Variable] - 1 more at random intervals of
 * at most a second (MLDv1: reports, ten seconds apart at most); one it stops listening to gets the same number of "change to include {}" reports (MLDv1: one done
 * message to ff02::2). A query is answered after a random delay up to its maximum response delay: a general query with one report that lists every group, a
 * multicast address specific query with a report for that group if the host listens to it. Every group is "exclude {}", any source: the host never filters
 * sources, so a multicast address and source specific query is answered like an address specific one (the whole state of the group, which is a correct answer to
 * it, only more than was asked). An MLDv1 query switches the card to MLDv1 for the Older Version Querier Present Timeout (robustness x query interval + query
 * response interval, 260 s by default), as RFC 3810 section 8.2.1 says; another node's MLDv1 report then suppresses ours for the same group (RFC 2710 section 4).
 */
#include "mld.h"
#include "netsock.h"
#include "kernel.h"
#include "process.h"
#include "random.h"
#include "vfs.h"

#ifndef EPROTO
#define EPROTO 71
#endif

#define MLD_QUERY       130
#define MLD_V1_REPORT   131
#define MLD_V1_DONE     132
#define MLD_V2_REPORT   143

#define MODE_IS_EXCLUDE         2           /* the record types of RFC 3810 section 5.2.12 */
#define CHANGE_TO_INCLUDE_MODE  3
#define CHANGE_TO_EXCLUDE_MODE  4

#define MLD_MAX_IF       8                  /* cards */
#define MLD_MAX_GROUPS   16                 /* groups on one card: the solicited-node groups of up to 8 addresses and what sockets joined */
#define MLD_MAX_MEMB     256                /* memberships of all sockets together */
#define MLD_SOCK_MAX     128                /* memberships of one socket (Linux: as many as the socket's option memory holds, a few hundred) */
#define MLD_ROBUSTNESS   2                  /* RFC 3810 section 9.1 */
#define MLD_QI_MS        125000             /* section 9.2, Query Interval */
#define MLD_QRI_MS       10000              /* section 9.3, Query Response Interval */
#define MLD_V2_URI_MS    1000               /* section 9.11, Unsolicited Report Interval */
#define MLD_V1_URI_MS    10000              /* RFC 2710 section 7.10 */

typedef struct MldGroup {
    bool used;
    In6  addr;
    bool sys;                               /* the stack listens to it (the solicited-node group of an address of the card) */
    u16  socks;                             /* memberships of sockets */
    bool seen;                              /* sync_sys: an address still wants it */
    bool leaving;                           /* the pending state change reports say "no longer"; the slot goes when they have gone */
    u8   left;                              /* state change reports still to send */
    u64  change_at;                         /* when the next one goes (0: none) */
    u64  query_at;                          /* a pending answer to a query about this group (0: none) */
} MldGroup;

typedef struct MldIf {
    NetDev  *dev;
    bool     up;                            /* the card was up, had a carrier and IPv6 at the last tick */
    MldGroup g[MLD_MAX_GROUPS];
    u64      general_at;                    /* a pending answer to a general MLDv2 query (0: none) */
    u64      v1_until;                      /* an MLDv1 querier was heard: MLDv1 until then (0: MLDv2) */
    u8       qrv;                           /* the robustness variable: 2, or what the querier said */
    u32      qi_ms, qri_ms;                 /* the querier's query interval and query response interval */
    u64      in_queries, in_v1_queries, in_bad, out_reports, out_v1_reports, out_done, suppressed;
} MldIf;

static MldIf g_mif[MLD_MAX_IF];
static struct { Sock *s; NetDev *d; In6 group; } g_memb[MLD_MAX_MEMB];

/* ------------------------------------------------------------------ groups */

static MldIf *mif_get(NetDev *d, bool make) {
    MldIf *free_slot = NULL;
    for (int i = 0; i < MLD_MAX_IF; i++) {
        if (g_mif[i].dev == d) return &g_mif[i];
        if (!g_mif[i].dev && !free_slot) free_slot = &g_mif[i];
    }
    if (!make || !free_slot) return NULL;
    memset(free_slot, 0, sizeof *free_slot);
    free_slot->dev = d;
    free_slot->qrv = MLD_ROBUSTNESS;
    free_slot->qi_ms = MLD_QI_MS;
    free_slot->qri_ms = MLD_QRI_MS;
    return free_slot;
}

static MldGroup *grp_find(MldIf *m, const In6 *a) {
    for (int i = 0; i < MLD_MAX_GROUPS; i++) if (m->g[i].used && in6_eq(&m->g[i].addr, a)) return &m->g[i];
    return NULL;
}

static MldGroup *grp_new(MldIf *m, const In6 *a) {
    for (int i = 0; i < MLD_MAX_GROUPS; i++) {
        if (m->g[i].used) continue;
        memset(&m->g[i], 0, sizeof m->g[i]);
        m->g[i].used = true;
        m->g[i].addr = *a;
        return &m->g[i];
    }
    return NULL;
}

static bool member(const MldGroup *g) { return g->sys || g->socks > 0; }

/* RFC 3810 section 6: no message is ever sent about ff02::1, nor about a group of scope 0 (reserved) or 1 (interface-local). */
static bool reportable(const In6 *a) {
    static const u8 all_nodes[16] = { 0xFF, 0x02, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1 };
    if ((a->b[1] & 0x0F) <= 1) return false;
    return memcmp(a->b, all_nodes, 16) != 0;
}

static bool v1_mode(const MldIf *m) { return m->v1_until != 0; }

/* The host starts to listen: a state change report at once, [Robustness Variable] in all (RFC 3810 section 6.1; RFC 2710 section 4: "immediately ... and repeat"). */
static void joined(MldIf *m, MldGroup *g, u64 now) {
    g->leaving = false;
    if (!reportable(&g->addr) || !m->up) { g->left = 0; g->change_at = 0; return; }
    g->left = m->qrv ? m->qrv : MLD_ROBUSTNESS;
    g->change_at = now;
}

/* The host stops listening: "change to include {}" the same number of times (MLDv1: one done message), then the slot is free. A card that is down sends nothing. */
static void left(MldIf *m, MldGroup *g, u64 now) {
    g->query_at = 0;
    if (!reportable(&g->addr) || !m->up) { g->used = false; return; }
    g->leaving = true;
    g->left = v1_mode(m) ? 1 : (m->qrv ? m->qrv : MLD_ROBUSTNESS);
    g->change_at = now;
}

static void ref(MldIf *m, const In6 *a, bool sys, int delta, u64 now) {
    MldGroup *g = grp_find(m, a);
    if (!g) {
        if (delta < 0) return;
        if (!(g = grp_new(m, a))) return;                                  /* full: the group is still heard (ip6_mcast_for_us), only not reported */
    }
    bool was = member(g) && !g->leaving;
    if (sys) g->sys = delta > 0;
    else if (delta > 0) g->socks++;
    else if (g->socks) g->socks--;
    bool is = member(g);
    if (is && (!was || g->leaving)) joined(m, g, now);
    else if (!is && was) left(m, g, now);
    else if (!is && !g->leaving) g->used = false;
}

/* The stack's own groups follow the addresses of the card: the solicited-node group of each address, tentative ones included (RFC 4862 section 5.4.2). */
static void sync_sys(MldIf *m, NetDev *d, u64 now) {
    Ip6If *f = d->ip6;
    for (int i = 0; i < MLD_MAX_GROUPS; i++) m->g[i].seen = false;
    for (int i = 0; f && !f->off && i < IP6_MAX_ADDRS; i++) {
        const Addr6 *a = &f->a[i];
        if (!a->state || a->state == A6_DUPLICATE) continue;
        In6 sn;
        in6_solicited_node(&sn, &a->addr);
        MldGroup *g = grp_find(m, &sn);
        if (!g || !g->sys) {
            ref(m, &sn, true, +1, now);
            g = grp_find(m, &sn);
        }
        if (g) g->seen = true;
    }
    for (int i = 0; i < MLD_MAX_GROUPS; i++) {
        MldGroup *g = &m->g[i];
        if (g->used && g->sys && !g->seen) ref(m, &g->addr, true, -1, now);
    }
}

/* ------------------------------------------------------------------ sending */

/* The source of every MLD message is the card's link-local address, or :: while there is none that may be used (RFC 3590). */
static void mld_src(NetDev *d, In6 *src) {
    Ip6If *f = d->ip6;
    in6_zero(src);
    for (int pass = 0; pass < 2; pass++)
        for (int i = 0; f && i < IP6_MAX_ADDRS; i++) {
            const Addr6 *a = &f->a[i];
            if ((a->state != A6_PREFERRED && a->state != A6_DEPRECATED) || !in6_is_linklocal(&a->addr)) continue;
            if (pass == 0 && !(a->flags & A6F_LINKLOCAL)) continue;          /* the one made from the MAC address first */
            *src = a->addr;
            return;
        }
}

/* One message, hop limit 1, behind a hop-by-hop header with the router alert option (value 0: MLD) that every MLD message carries (RFC 3810 section 5, RFC 2711). */
static void mld_send(NetDev *d, const In6 *dst, u8 *msg, size_t len) {
    In6 src;
    mld_src(d, &src);
    NetBuf *nb = nb_alloc();
    if (!nb) return;
    if (8 + len + 64 > nb_room(nb)) { nb_free(nb); return; }
    u8 *p = nb_put(nb, 8 + len);
    p[0] = IP6P_ICMPV6;                                                    /* next header */
    p[1] = 0;                                                              /* 8 bytes in all */
    p[2] = 5; p[3] = 2; p[4] = 0; p[5] = 0;                                /* router alert, MLD */
    p[6] = 1; p[7] = 0;                                                    /* PadN, two bytes */
    msg[2] = msg[3] = 0;
    u16 c = ip6_l4_csum(&src, dst, IP6P_ICMPV6, msg, len);
    memcpy(msg + 2, &c, 2);
    memcpy(p + 8, msg, len);
    g_ip6_stats.icmp_out_msgs++;
    ip6_send_on(d, &src, dst, NULL, IP6P_HOPOPTS, 1, nb);
}

static const In6 k_all_routers = { { 0xFF, 0x02, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 2 } };
static const In6 k_v2_routers = { { 0xFF, 0x02, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x16 } };

/* MLDv1 (RFC 2710 section 3): a report goes to the group itself, a done message to all routers. */
static void send_v1(MldIf *m, u8 type, const In6 *group) {
    u8 msg[24];
    memset(msg, 0, sizeof msg);
    msg[0] = type;
    memcpy(msg + 8, group->b, 16);
    if (type == MLD_V1_REPORT) m->out_v1_reports++; else m->out_done++;
    mld_send(m->dev, type == MLD_V1_DONE ? &k_all_routers : group, msg, sizeof msg);
}

/* MLDv2 (RFC 3810 section 5.2): a report to ff02::16 with one record per group, no sources: what this host does is always "exclude {}". With g: that group only
 * (a state change, or the answer to a query about it); without: every group the card listens to (the answer to a general query). */
static void send_v2(MldIf *m, u8 rtype, const MldGroup *g) {
    u8 msg[8 + MLD_MAX_GROUPS * 20];
    memset(msg, 0, 8);
    msg[0] = MLD_V2_REPORT;
    size_t n = 0;
    for (int i = 0; i < MLD_MAX_GROUPS; i++) {
        const MldGroup *x = g ? g : &m->g[i];
        if (g ? i > 0 : (!x->used || !member(x) || x->leaving || !reportable(&x->addr))) continue;
        u8 *r = msg + 8 + n * 20;
        r[0] = rtype;                                                      /* record type */
        r[1] = 0;                                                          /* no auxiliary data */
        r[2] = r[3] = 0;                                                   /* no sources */
        memcpy(r + 4, x->addr.b, 16);
        n++;
    }
    if (!n) return;
    wr16(msg + 6, (u16)n);
    m->out_reports++;
    mld_send(m->dev, &k_v2_routers, msg, 8 + n * 20);
}

static u64 rnd(u32 max_ms) { return max_ms ? random_u64() % ((u64)max_ms + 1) : 0; }

static void cancel_all(MldIf *m) {
    m->general_at = 0;
    for (int i = 0; i < MLD_MAX_GROUPS; i++) {
        MldGroup *g = &m->g[i];
        if (!g->used) continue;
        g->query_at = 0;
        g->change_at = 0;
        g->left = 0;
        if (g->leaving || !member(g)) g->used = false;
    }
}

static void run_timers(MldIf *m, u64 now) {
    if (m->v1_until && now >= m->v1_until) {
        m->v1_until = 0;
        klog_quiet("Yukari", "%s: no MLDv1 querier heard for a while: MLDv2 again", m->dev->name);
    }
    if (m->general_at && now >= m->general_at) {
        m->general_at = 0;
        if (!v1_mode(m)) send_v2(m, MODE_IS_EXCLUDE, NULL);
    }
    for (int i = 0; i < MLD_MAX_GROUPS; i++) {
        MldGroup *g = &m->g[i];
        if (!g->used) continue;
        if (g->query_at && now >= g->query_at) {
            g->query_at = 0;
            if (member(g) && !g->leaving && reportable(&g->addr)) {
                if (v1_mode(m)) send_v1(m, MLD_V1_REPORT, &g->addr); else send_v2(m, MODE_IS_EXCLUDE, g);
            }
        }
        if (g->change_at && now >= g->change_at) {
            if (v1_mode(m)) {
                send_v1(m, g->leaving ? MLD_V1_DONE : MLD_V1_REPORT, &g->addr);
                if (g->leaving) g->left = 1;                               /* one done message is enough */
            } else {
                send_v2(m, g->leaving ? CHANGE_TO_INCLUDE_MODE : CHANGE_TO_EXCLUDE_MODE, g);
            }
            if (g->left > 1) {
                g->left--;
                g->change_at = now + 1 + rnd(v1_mode(m) ? MLD_V1_URI_MS : MLD_V2_URI_MS);
            } else {
                g->left = 0;
                g->change_at = 0;
                if (g->leaving) g->used = false;
            }
        }
    }
}

void mld_tick(u64 now) {
    NetDev *d;
    for (int k = 0; (d = netdev_by_index(k)) != NULL; k++) {
        if (d->flags & NDF_LOOPBACK) continue;
        MldIf *m = mif_get(d, d->ip6 != NULL);
        if (!m) continue;
        bool up = d->ip6 && !d->ip6->off && (d->flags & NDF_UP) && (d->flags & NDF_LINK);
        if (!up) {
            if (m->up) {                                                   /* a card that went down forgets the querier and sends nothing */
                m->up = false;
                cancel_all(m);
                m->v1_until = 0;
            }
            sync_sys(m, d, now);
            continue;
        }
        if (!m->up) {                                                      /* (re)initialised: every group is reported again, to an MLDv2 router until one says otherwise */
            m->up = true;
            m->v1_until = 0;
            m->qrv = MLD_ROBUSTNESS;
            m->qi_ms = MLD_QI_MS;
            m->qri_ms = MLD_QRI_MS;
            cancel_all(m);
            for (int i = 0; i < MLD_MAX_GROUPS; i++) if (m->g[i].used && member(&m->g[i])) joined(m, &m->g[i], now);
        }
        sync_sys(m, d, now);
        run_timers(m, now);
    }
}

/* ------------------------------------------------------------------ receiving */

/* The router alert option with the value 0 (MLD) in a hop-by-hop header right after the fixed header (RFC 3810 section 5: every MLD message has one). */
static bool router_alert(const u8 *pkt, size_t pktlen, u32 uoff) {
    if (pkt[6] != IP6P_HOPOPTS || pktlen < IP6_HLEN + 8) return false;
    size_t end = IP6_HLEN + ((size_t)pkt[IP6_HLEN + 1] + 1) * 8;
    if (end > uoff || end > pktlen) return false;
    for (size_t o = IP6_HLEN + 2; o < end;) {
        u8 t = pkt[o];
        if (t == 0) { o++; continue; }                                     /* Pad1 */
        if (o + 2 > end || o + 2 + pkt[o + 1] > end) return false;
        if (t == 5 && pkt[o + 1] == 2 && pkt[o + 2] == 0 && pkt[o + 3] == 0) return true;
        o += 2 + (size_t)pkt[o + 1];
    }
    return false;
}

/* RFC 3810 section 5.1.3: the Maximum Response Code of an MLDv2 query is milliseconds below 32768, else a floating-point value. */
static u32 v2_mrd(u16 code) {
    if (code < 32768) return code;
    return ((u32)(code & 0x0FFF) | 0x1000) << (((code >> 12) & 7) + 3);
}

/* Section 5.1.9: the Querier's Query Interval Code, seconds below 128, else a floating-point value. */
static u32 v2_qqi(u8 code) {
    if (code < 128) return code;
    return ((u32)(code & 0x0F) | 0x10) << (((code >> 4) & 7) + 3);
}

/* An MLDv1 querier (or an MLDv2 query while in MLDv1 mode): each group asked about gets a report after a random delay up to the maximum response delay; a running
 * timer is reset only if the new delay is shorter than what it has left (RFC 2710 section 4). */
static void v1_answer(MldIf *m, const In6 *group, u32 mrd, u64 now) {
    for (int i = 0; i < MLD_MAX_GROUPS; i++) {
        MldGroup *g = &m->g[i];
        if (!g->used || !member(g) || g->leaving || !reportable(&g->addr)) continue;
        if (!in6_is_any(group) && !in6_eq(group, &g->addr)) continue;
        if (!g->query_at || g->query_at - now > mrd) g->query_at = now + rnd(mrd);
    }
}

void mld_input(NetDev *d, const u8 *pkt, size_t pktlen, u32 uoff) {
    MldIf *m = mif_get(d, false);
    if (!m || !m->up || uoff >= pktlen) return;
    const u8 *msg = pkt + uoff;
    size_t len = pktlen - uoff;
    const In6 *src = (const In6 *)(pkt + 8);
    u64 now = net_now();
    if (len < 24 || pkt[7] != 1 || !router_alert(pkt, pktlen, uoff)) { m->in_bad++; return; }   /* hop limit 1 and the router alert, or it is not MLD (RFC 3810 section 6.2) */
    const In6 *group = (const In6 *)(msg + 8);
    switch (msg[0]) {
    case MLD_QUERY: {
        if (!in6_is_linklocal(src) || (!in6_is_any(group) && !in6_is_mcast(group))) { m->in_bad++; return; }      /* a query comes from a router on the link */
        if (len == 24) {                                                   /* MLDv1 (RFC 3810 section 8.1: the length tells the versions apart) */
            m->in_v1_queries++;
            if (!m->v1_until) {
                cancel_all(m);                                             /* section 8.2.1: a change of mode cancels every pending answer and retransmission */
                klog_quiet("Yukari", "%s: an MLDv1 querier is on the link: MLDv1 reports", d->name);
            }
            m->v1_until = now + (u64)m->qrv * m->qi_ms + m->qri_ms;
            v1_answer(m, group, rd16(msg + 4), now);
            return;
        }
        if (len < 28 || len < 28 + 16 * (size_t)rd16(msg + 26)) { m->in_bad++; return; }
        m->in_queries++;
        u32 mrd = v2_mrd(rd16(msg + 4));
        if (v1_mode(m)) { v1_answer(m, group, mrd, now); return; }
        if (msg[24] & 7) m->qrv = msg[24] & 7;                             /* the querier's robustness variable and intervals (section 5.1.8, 5.1.9) */
        u32 qqi = v2_qqi(msg[25]);
        if (qqi) m->qi_ms = qqi * 1000;
        m->qri_ms = mrd;
        u64 at = now + rnd(mrd);
        if (m->general_at && m->general_at <= at) return;                  /* section 6.2, rule 1: an answer to everything goes sooner anyway */
        if (in6_is_any(group)) { m->general_at = at; return; }             /* rule 2 */
        MldGroup *g = grp_find(m, group);
        if (!g || !member(g) || g->leaving) return;                        /* not a listener: nothing to say */
        if (!g->query_at || g->query_at > at) g->query_at = at;           /* rules 3 and 4 (no source lists: the answer is the whole state of the group) */
        return;
    }
    case MLD_V1_REPORT: {                                                  /* another listener spoke for the group: in MLDv1 our own report is not needed (RFC 2710 section 4) */
        if (!v1_mode(m)) return;
        MldGroup *g = grp_find(m, group);
        if (!g || g->leaving) return;
        if (g->query_at || g->change_at) m->suppressed++;
        g->query_at = 0;
        g->change_at = 0;
        g->left = 0;
        return;
    }
    default:                                                               /* done messages and MLDv2 reports are for routers */
        return;
    }
}

/* ------------------------------------------------------------------ sockets */

bool mld_joined(NetDev *d, const In6 *group) {
    for (int i = 0; i < MLD_MAX_MEMB; i++) if (g_memb[i].s && g_memb[i].d == d && in6_eq(&g_memb[i].group, group)) return true;
    return false;
}

bool mld_sockopt(int name) {
    return name == IPV6_ADD_MEMBERSHIP || name == IPV6_DROP_MEMBERSHIP || name == MCAST_JOIN_GROUP || name == MCAST_LEAVE_GROUP;
}

static void memb_ref(NetDev *d, const In6 *group, int delta) {
    if (d->flags & NDF_LOOPBACK) return;                                   /* nothing is reported on lo */
    MldIf *m = mif_get(d, true);
    if (m) ref(m, group, false, delta, net_now());
    net_kick();
}

/* struct ipv6_mreq { struct in6_addr ipv6mr_multiaddr; unsigned ipv6mr_interface; } (20 bytes) for IPV6_ADD/DROP_MEMBERSHIP (= IPV6_JOIN/LEAVE_GROUP);
 * struct group_req { uint32_t gr_interface; struct sockaddr_storage gr_group; } (136 bytes: the storage is aligned to 8) for MCAST_JOIN/LEAVE_GROUP. The interface is
 * a scope id (if_nametoindex); 0 lets the route to the group choose the card for a join, and for a leave means "on whichever card it was joined".
 * The answers are those of a real Linux (a probe program on WSL's kernel, 2026-11-30): the order of the checks, EPROTO for the IPV6_* pair on a stream socket while
 * MCAST_JOIN_GROUP lets one join, EADDRNOTAVAIL for a group_req whose address is not AF_INET6, ENOMEM when the socket has no room for more (Linux's limit is the
 * socket's option memory, a few hundred groups; here 128 a socket and 256 in all). */
long mld_setsockopt(Sock *s, int name, const void *uval, u64 len) {
    u8 buf[136];
    In6 group;
    u32 ifindex;
    if (s->family != AF_INET6) return -ENOPROTOOPT;                        /* level IPPROTO_IPV6 is an IPv6 socket's */
    if (name == IPV6_ADD_MEMBERSHIP || name == IPV6_DROP_MEMBERSHIP) {
        if (len < 20) return -EINVAL;
        if (s->kind == SK_TCP) return -EPROTO;                             /* a stream is never multicast */
        if (!uval || copy_from_user(buf, uval, 20)) return -EFAULT;
        memcpy(group.b, buf, 16);
        memcpy(&ifindex, buf + 16, 4);
    } else {
        if (len < 136) return -EINVAL;
        if (!uval || copy_from_user(buf, uval, 136)) return -EFAULT;
        memcpy(&ifindex, buf, 4);
        u16 fam;
        memcpy(&fam, buf + 8, 2);
        if (fam != AF_INET6) return -EADDRNOTAVAIL;
        memcpy(group.b, buf + 16, 16);                                     /* sockaddr_in6: family, port, flow information, then the address */
    }
    bool join = name == IPV6_ADD_MEMBERSHIP || name == MCAST_JOIN_GROUP;
    if (!in6_is_mcast(&group)) return -EINVAL;
    net_lock();
    long rc = 0;
    if (join) {
        NetDev *d = NULL;
        if (ifindex) {
            d = ip6_scope_dev(ifindex);
        } else {
            Pick6 p;
            if (ip6_pick(NULL, &group, 0, &p) == 0) d = p.dev;
        }
        int mine = 0, slot = -1, found = -1;
        for (int i = 0; d && i < MLD_MAX_MEMB; i++) {
            if (!g_memb[i].s) { if (slot < 0) slot = i; continue; }
            if (g_memb[i].s != s) continue;
            mine++;
            if (g_memb[i].d == d && in6_eq(&g_memb[i].group, &group)) found = i;
        }
        if (!d) rc = -ENODEV;
        else if (found >= 0) rc = -EADDRINUSE;
        else if (mine >= MLD_SOCK_MAX || slot < 0) rc = -ENOMEM;
        else {
            g_memb[slot].s = s;
            g_memb[slot].d = d;
            g_memb[slot].group = group;
            memb_ref(d, &group, +1);
        }
    } else {
        int found = -1;
        for (int i = 0; i < MLD_MAX_MEMB && found < 0; i++)
            if (g_memb[i].s == s && in6_eq(&g_memb[i].group, &group) && (!ifindex || ip6_dev_scope(g_memb[i].d) == ifindex)) found = i;
        if (found < 0) rc = -EADDRNOTAVAIL;
        else {
            g_memb[found].s = NULL;
            memb_ref(g_memb[found].d, &group, -1);
        }
    }
    net_unlock();
    return rc;
}

void mld_sock_closed(Sock *s) {
    for (int i = 0; i < MLD_MAX_MEMB; i++) {
        if (g_memb[i].s != s) continue;
        g_memb[i].s = NULL;
        memb_ref(g_memb[i].d, &g_memb[i].group, -1);
    }
}

/* ------------------------------------------------------------------ /proc */

/* /proc/net/igmp6, the format of Linux's: card index, name, group, users, flags, time to the next report (here in milliseconds); ff02::1 and ff01::1 are always there. */
static size_t gen_igmp6(char *b, size_t cap) {
    size_t n = 0;
    u64 now = net_now();
    NetDev *d;
    static const In6 all1 = { { 0xFF, 0x01, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1 } }, all2 = { { 0xFF, 0x02, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1 } };
    for (int k = 0; (d = netdev_by_index(k)) != NULL && n + 200 < cap; k++) {
        if (!d->ip6) continue;
        char h[33];
        in6_hex(&all2, h);
        n += (size_t)snprintf(b + n, cap - n, "%-4u %-15s %s %5d %08X %d\n", ip6_dev_scope(d), d->name, h, 1, 0xC, 0);
        in6_hex(&all1, h);
        n += (size_t)snprintf(b + n, cap - n, "%-4u %-15s %s %5d %08X %d\n", ip6_dev_scope(d), d->name, h, 1, 0xC, 0);
        MldIf *m = mif_get(d, false);
        for (int i = 0; m && i < MLD_MAX_GROUPS && n + 120 < cap; i++) {
            const MldGroup *g = &m->g[i];
            if (!g->used || !member(g) || g->leaving) continue;
            u64 next = g->query_at && (!g->change_at || g->query_at < g->change_at) ? g->query_at : g->change_at;
            in6_hex(&g->addr, h);
            n += (size_t)snprintf(b + n, cap - n, "%-4u %-15s %s %5d %08X %llu\n", ip6_dev_scope(d), d->name, h, (int)g->sys + g->socks,
                                  next ? 0x5u : 0x4u, (unsigned long long)(next > now ? next - now : 0));
        }
    }
    return n;
}

/* /proc/net/mld: per card, the mode, the querier's values and the counters (for people and for the tests). */
static size_t gen_mld(char *b, size_t cap) {
    size_t n = 0;
    u64 now = net_now();
    for (int i = 0; i < MLD_MAX_IF && n + 300 < cap; i++) {
        const MldIf *m = &g_mif[i];
        if (!m->dev) continue;
        n += (size_t)snprintf(b + n, cap - n, "%s %s mode MLDv%d robustness %u query_interval %u response_interval %u v1_left %llu queries %llu v1_queries %llu bad %llu "
                              "reports %llu v1_reports %llu done %llu suppressed %llu\n", m->dev->name, m->up ? "up" : "down", v1_mode(m) ? 1 : 2, m->qrv,
                              m->qi_ms / 1000, m->qri_ms, (unsigned long long)(m->v1_until > now ? (m->v1_until - now) / 1000 : 0),
                              (unsigned long long)m->in_queries, (unsigned long long)m->in_v1_queries, (unsigned long long)m->in_bad,
                              (unsigned long long)m->out_reports, (unsigned long long)m->out_v1_reports, (unsigned long long)m->out_done,
                              (unsigned long long)m->suppressed);
    }
    return n;
}

void mld_proc_init(void) {
    procfs_register("net/igmp6", gen_igmp6);
    procfs_register("net/mld", gen_mld);
}
