/*
 * DHCPv6 client (RFC 8415), run from ip6_tick for every card (docs/NETWORK.md, "DHCPv6"). It follows the flags of the router advertisement (RFC 4861 section 4.2):
 *
 *   other-configuration (O) only   stateless: an Information-request (section 18.2.6), the Reply's name servers and search list go into /etc/resolv.conf; asked again after
 *                                  the Information Refresh Time (section 21.23: 86400 s without one, never below 600 s)
 *   managed (M)                    stateful: Solicit, Advertise, Request, Reply (section 18.2.1, 18.2.2) for one IA_NA; the address goes on the card as a /128 (the prefix
 *                                  and whether it is on the link are the router advertisement's business), duplicate address detection runs on it (a duplicate is
 *                                  declined, section 18.2.8), it is renewed at T1 with the server that gave it (Renew) and at T2 with any server (Rebind), and it goes
 *                                  when its valid lifetime ends; the Reply's name servers are used as in the stateless case
 *   neither, or no advertisement   nothing is sent; what the client had is taken back (the address, the resolv.conf lines)
 *
 * Retransmission follows section 15 (RT = 2 RTprev + RAND RTprev, RAND in [-0.1, 0.1], capped at MRT), with the constants of section 7.6; the first Solicit and the first
 * Information-request wait a random time up to a second (SOL_MAX_DELAY, INF_MAX_DELAY). Advertises are collected until the first timeout ends, the best preference wins, and
 * one with preference 255 is taken at once (section 18.2.1). Not done: rapid commit, prefix delegation (IA_PD), temporary addresses (IA_TA), Confirm after a link change
 * (a new Solicit is made instead), Release at shutdown, Reconfigure, authentication, relays.
 *
 * The client's identity is a DUID-LL (section 11.4) made from the MAC address of the first card, the IAID is the last four bytes of the card's MAC address: both stay the
 * same across restarts, which section 11 and 12 ask for. The messages are built and read by dhcp6_proto.c.
 */
#include "net6k.h"
#include "dhcp6.h"
#include "kernel.h"
#include "cmdline.h"
#include "mm.h"
#include "process.h"
#include "random.h"
#include "vfs.h"

enum { C6_OFF = 0, C6_INFO, C6_INFO_DONE, C6_SOLICIT, C6_REQUEST, C6_BOUND, C6_RENEW, C6_REBIND, C6_DECLINE };
static const char *const k_state[] = { "off", "information-request", "informed", "solicit", "request", "bound", "renew", "rebind", "decline" };

#define SOL_MAX_DELAY  1000                 /* section 7.6, milliseconds */
#define SOL_TIMEOUT    1000
#define SOL_MAX_RT     3600000
#define REQ_TIMEOUT    1000
#define REQ_MAX_RT     30000
#define REQ_MAX_RC     10
#define REN_TIMEOUT    10000
#define REN_MAX_RT     600000
#define REB_TIMEOUT    10000
#define REB_MAX_RT     600000
#define INF_MAX_DELAY  1000
#define INF_TIMEOUT    1000
#define INF_MAX_RT     3600000
#define DEC_TIMEOUT    1000
#define DEC_MAX_RC     5
#define IRT_DEFAULT    86400                /* seconds (section 21.23) */
#define IRT_MINIMUM    600
#define D6_MAX_IF      8

typedef struct Dhcp6 {
    NetDev *dev;
    int  state;
    u32  xid;
    u64  start;                             /* the first transmission of this exchange (the elapsed time counts from it) */
    bool started;
    u64  next;                              /* when the next transmission goes */
    u32  rt;                                /* the retransmission timeout, milliseconds */
    int  tries;
    u32  iaid;
    /* Solicit: the best Advertise so far */
    bool adv;
    u8   adv_pref;
    u8   adv_sid[D6_MAX_DUID];
    u16  adv_sid_len;
    In6  adv_addr;
    /* the lease */
    u8   sid[D6_MAX_DUID];
    u16  sid_len;
    bool have_addr;
    In6  addr;
    u64  t1_at, t2_at, valid_at;            /* net_now() deadlines, 0 = never */
    u32  valid_s, pref_s;
    /* configuration */
    int  ndns;
    In6  dns[D6_MAX_DNS];
    char search[D6_MAX_SEARCH];
    u64  refresh_at;
    u32  sol_max_rt, inf_max_rt;            /* what a server said, milliseconds (0: the default) */
    u64  resolv_check;
    bool resolv_dirty;
    u64  sent, received, ignored;
    char last[120];                         /* what happened last, for /proc/net/dhcp6 */
} Dhcp6;

static Dhcp6 g_c6[D6_MAX_IF];
static u8 g_duid[16];
static size_t g_duid_len;

static const In6 k_servers = { { 0xFF, 0x02, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 0, 2 } };   /* All_DHCP_Relay_Agents_and_Servers */

static void make_duid(void);

static Dhcp6 *c6_get(NetDev *d) {
    Dhcp6 *free_slot = NULL;
    for (int i = 0; i < D6_MAX_IF; i++) {
        if (g_c6[i].dev == d) return &g_c6[i];
        if (!g_c6[i].dev && !free_slot) free_slot = &g_c6[i];
    }
    if (!free_slot) return NULL;
    memset(free_slot, 0, sizeof *free_slot);
    free_slot->dev = d;
    free_slot->iaid = (u32)d->mac[2] << 24 | (u32)d->mac[3] << 16 | (u32)d->mac[4] << 8 | d->mac[5];
    make_duid();                                                           /* (an answer can only be checked against it once it exists) */
    return free_slot;
}

static void note(Dhcp6 *c, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void note(Dhcp6 *c, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(c->last, sizeof c->last, fmt, ap);
    va_end(ap);
}

/* ------------------------------------------------------------------ timers (section 15) */

static s64 rand_permille(void) { return (s64)(random_u64() % 201) - 100; }  /* RAND in [-0.1, 0.1], in thousandths */

static u32 rt_first(u32 irt, bool positive) {
    s64 r = positive ? (s64)(1 + random_u64() % 100) : rand_permille();     /* the first Solicit: RAND strictly greater than 0 (section 18.2.1) */
    return (u32)((s64)irt + (s64)irt * r / 1000);
}

static u32 rt_next(u32 rt, u32 mrt) {
    s64 r = rand_permille();
    s64 n = 2 * (s64)rt + (s64)rt * r / 1000;
    if (mrt && n > (s64)mrt) n = (s64)mrt + (s64)mrt * r / 1000;
    return (u32)n;
}

static void begin(Dhcp6 *c, int state, u64 now, u32 delay_max, u32 irt) {
    c->state = state;
    c->xid = (u32)random_u64() & 0xFFFFFF;
    c->started = false;
    c->tries = 0;
    c->adv = false;
    c->next = now + (delay_max ? random_u64() % delay_max : 0);
    c->rt = rt_first(irt, state == C6_SOLICIT);
}

/* ------------------------------------------------------------------ sending */

static bool link_local(NetDev *d, In6 *out) {
    Ip6If *f = d->ip6;
    for (int i = 0; f && i < IP6_MAX_ADDRS; i++)
        if ((f->a[i].flags & A6F_LINKLOCAL) && (f->a[i].state == A6_PREFERRED || f->a[i].state == A6_DEPRECATED)) { *out = f->a[i].addr; return true; }
    return false;
}

static void make_duid(void) {
    if (g_duid_len) return;
    NetDev *d;
    for (int k = 0; (d = netdev_by_index(k)) != NULL; k++)
        if (!(d->flags & NDF_LOOPBACK)) { g_duid_len = d6_duid_ll(g_duid, d->mac); return; }
}

static void send_msg(Dhcp6 *c, u8 type, u64 now, const In6 *addr) {
    NetDev *d = c->dev;
    In6 src;
    if (!link_local(d, &src)) return;
    make_duid();
    if (!c->started) { c->start = now; c->started = true; }
    u64 el = (now - c->start) / 10;                                        /* hundredths of a second, 0xFFFF at most (section 21.9) */
    NetBuf *nb = nb_alloc();
    if (!nb) return;
    size_t room = nb_room(nb) - 64;
    u8 *u = nb_put(nb, 0);
    const u8 *sid = type == D6_REQUEST ? c->adv_sid : c->sid;
    size_t sid_len = type == D6_REQUEST ? c->adv_sid_len : c->sid_len;
    size_t n = d6_build(u + 8, room - 8, type, c->xid, g_duid, g_duid_len, sid, sid_len, (u16)(el > 0xFFFF ? 0xFFFF : el), c->iaid, addr,
                        c->pref_s, c->valid_s);
    if (!n) { nb_free(nb); return; }
    nb_put(nb, 8 + n);
    wr16(u, D6_CLIENT_PORT);
    wr16(u + 2, D6_SERVER_PORT);
    wr16(u + 4, (u16)(8 + n));
    u[6] = u[7] = 0;
    u16 cs = ip6_l4_csum(&src, &k_servers, IP6P_UDP, u, 8 + n);
    if (cs == 0) cs = 0xFFFF;                                              /* UDP over IPv6 never carries a zero checksum */
    memcpy(u + 6, &cs, 2);
    g_ip6_stats.udp_out_datagrams++;
    c->sent++;
    c->tries++;
    ip6_send_on(d, &src, &k_servers, NULL, IP6P_UDP, 1, nb);
}

/* ------------------------------------------------------------------ the address and the name servers */

static void drop_addr(Dhcp6 *c) {
    if (c->have_addr) {
        Addr6 *a = ip6_addr_on(c->dev, &c->addr);
        if (a && (a->flags & A6F_DHCP6)) ip6_addr_del(c->dev, &c->addr);
    }
    c->have_addr = false;
    c->t1_at = c->t2_at = c->valid_at = 0;
}

static void forget_config(Dhcp6 *c) {
    if (c->ndns || c->search[0]) c->resolv_dirty = true;
    c->ndns = 0;
    c->search[0] = 0;
}

static void take_config(Dhcp6 *c, const D6Msg *m) {
    bool changed = m->ndns != c->ndns || strcmp(m->search, c->search) != 0;
    for (int i = 0; !changed && i < m->ndns; i++) if (!in6_eq(&m->dns[i], &c->dns[i])) changed = true;
    c->ndns = m->ndns;
    for (int i = 0; i < m->ndns; i++) c->dns[i] = m->dns[i];
    strlcpy(c->search, m->search, sizeof c->search);
    if (changed) c->resolv_dirty = true;
}

#define RESOLV_MARK " # DHCPv6"

/* /etc/resolv.conf with the servers and the search list of every card's DHCPv6 in it: the lines this code wrote before are replaced, the others stay; a server that is in the
 * file already (the router advertisement's RDNSS, say) is not written twice. The file is read and written as dhcp.c says ("never through a link"): a link at the name
 * reads as no file and is replaced by one, and a file too large to be a list of name servers is left alone. */
static void resolv_update(void) {
    char *old = NULL;
    size_t olen = 0;
    int rrc = net_resolv_read(&old, &olen);
    if (rrc && rrc != -ENOENT && rrc != -EINVAL) return;
    char *out = kmalloc(olen + D6_MAX_IF * (D6_MAX_DNS * 70 + D6_MAX_SEARCH + 20) + 8);
    if (!out) { kfree(old); return; }
    size_t n = 0;
    for (size_t pos = 0; pos < olen;) {
        size_t e = pos;
        while (e < olen && old[e] != '\n') e++;
        size_t ll = e - pos;
        bool ours = false;
        for (size_t k = 0; k + sizeof RESOLV_MARK - 1 <= ll; k++) if (!memcmp(old + pos + k, RESOLV_MARK, sizeof RESOLV_MARK - 1)) ours = true;
        if (!ours) { memcpy(out + n, old + pos, ll); n += ll; out[n++] = '\n'; }
        pos = e < olen ? e + 1 : e;
    }
    size_t kept = n;
    In6 ra[4];
    size_t nra = net6_dns_servers(ra, 4);                                  /* the routers' (RDNSS): ndp.c writes those, now or within half a minute */
    for (int i = 0; i < D6_MAX_IF; i++) {
        Dhcp6 *c = &g_c6[i];
        if (!c->dev) continue;
        for (int k = 0; k < c->ndns; k++) {
            char t[48], line[80];
            in6_str(&c->dns[k], t, sizeof t);
            int ll = snprintf(line, sizeof line, "nameserver %s", t);
            bool dup = false;                                              /* the same server on a line of its own already, or one the router announces */
            for (size_t r = 0; r < nra; r++) if (in6_eq(&ra[r], &c->dns[k])) dup = true;
            for (size_t p = 0; p + (size_t)ll <= n && !dup; p++)
                if ((p == 0 || out[p - 1] == '\n') && !memcmp(out + p, line, (size_t)ll) && (p + ll == n || out[p + ll] == ' ' || out[p + ll] == '\n' || out[p + ll] == '\t')) dup = true;
            if (!dup) n += (size_t)snprintf(out + n, 90, "%s%s\n", line, RESOLV_MARK);
        }
        if (c->search[0]) n += (size_t)snprintf(out + n, D6_MAX_SEARCH + 20, "search %s%s\n", c->search, RESOLV_MARK);
    }
    bool ours_now = n > kept;
    bool same = old && n == olen && !memcmp(out, old, n);
    if (!same && (ours_now || old)) net_resolv_write(out, n);
    kfree(out);
    kfree(old);
}

/* ------------------------------------------------------------------ receiving */

static void bound(Dhcp6 *c, const D6Msg *m, u64 now) {
    int k = 0;
    for (int i = 0; i < m->naddr; i++) if (c->have_addr && in6_eq(&m->addr[i], &c->addr)) k = i;   /* the address we had, if it is still offered */
    const In6 *a = &m->addr[k];
    u32 valid = m->valid_lt[k], pref = m->pref_lt[k];
    if (valid == 0) {                                                      /* section 18.2.10.1: a valid lifetime of 0: the address may not be used */
        drop_addr(c);
        note(c, "the server took the address back");
        begin(c, C6_SOLICIT, now, SOL_MAX_DELAY, SOL_TIMEOUT);
        return;
    }
    if (c->have_addr && !in6_eq(a, &c->addr)) drop_addr(c);
    Addr6 *x = ip6_addr_on(c->dev, a);
    if (!x) {
        int rc = ip6_addr_add(c->dev, a, 128, A6F_DHCP6, valid, pref);
        if (rc) { note(c, "the address could not be added (%d)", rc); begin(c, C6_SOLICIT, now, SOL_MAX_DELAY, SOL_TIMEOUT); return; }
        char t[48];
        in6_str(a, t, sizeof t);
        klog_quiet("Yukari", "%s: DHCPv6 address %s/128 (valid %u s, preferred %u s)", c->dev->name, t, valid, pref);
    } else if (x->flags & A6F_DHCP6) {                                     /* a renewal: the new lifetimes */
        x->valid_end = valid == IP6_INFINITE ? 0 : now + (u64)valid * 1000;
        x->pref_end = pref == IP6_INFINITE ? 0 : now + (u64)pref * 1000;
        if (x->state == A6_DEPRECATED && (!x->pref_end || now < x->pref_end)) x->state = A6_PREFERRED;
    }
    c->addr = *a;
    c->have_addr = true;
    c->valid_s = valid;
    c->pref_s = pref;
    u32 t1 = m->t1, t2 = m->t2;
    if (!t1 || !t2) {                                                      /* the server left them to the client: half and four fifths of the preferred lifetime */
        t1 = pref == IP6_INFINITE ? IP6_INFINITE : pref / 2;
        t2 = pref == IP6_INFINITE ? IP6_INFINITE : pref / 5 * 4;
    }
    c->t1_at = t1 == IP6_INFINITE ? 0 : now + (u64)t1 * 1000;
    c->t2_at = t2 == IP6_INFINITE ? 0 : now + (u64)t2 * 1000;
    c->valid_at = valid == IP6_INFINITE ? 0 : now + (u64)valid * 1000;
    memcpy(c->sid, m->server_id, m->server_id_len);
    c->sid_len = m->server_id_len;
    take_config(c, m);
    c->state = C6_BOUND;
    note(c, "bound (T1 %u s, T2 %u s)", t1, t2);
}

/* Servers answer from any port (RFC 8415 section 7.2 only says where clients and servers listen; QEMU's answers come from a random one), so the port the datagram came
 * from is not checked. A Reply must carry a Server Identifier (section 16.10), except here the Reply to an Information-request: libslirp (QEMU's user network) sends
 * none, and nothing is ever sent to that server afterwards, so there is nothing the identifier would be needed for. */
static void dhcp6_take(Dhcp6 *c, const D6Msg *mp);

bool dhcp6_input(NetDev *d, const u8 *msg, size_t len, const In6 *src, const In6 *dst) {
    (void)src;
    (void)dst;
    Dhcp6 *c = NULL;
    for (int i = 0; i < D6_MAX_IF; i++) if (g_c6[i].dev == d) c = &g_c6[i];
    if (!c || c->state == C6_OFF || !g_duid_len) return false;
    D6Msg m;
    if (d6_parse(msg, len, g_duid, g_duid_len, c->iaid, &m) != 0 || m.xid != c->xid || !m.client_id_ok) { c->ignored++; return true; }
    if (!m.server_id_len && !(c->state == C6_INFO && m.type == D6_REPLY)) { c->ignored++; return true; }
    dhcp6_take(c, &m);
    return true;
}

static void dhcp6_take(Dhcp6 *c, const D6Msg *mp) {
    NetDev *d = c->dev;
    D6Msg m = *mp;
    c->received++;
    u64 now = net_now();
    if (m.sol_max_rt >= 60 && m.sol_max_rt <= 86400) c->sol_max_rt = m.sol_max_rt * 1000;     /* section 21.24, 21.25: only values in range */
    if (m.inf_max_rt >= 60 && m.inf_max_rt <= 86400) c->inf_max_rt = m.inf_max_rt * 1000;
    if (m.have_status && m.status == D6S_USE_MULTICAST) { c->ignored++; return; }               /* this client only ever multicasts */
    switch (c->state) {
    case C6_INFO:
        if (m.type != D6_REPLY) return;
        take_config(c, &m);
        u32 irt = m.refresh ? (m.refresh < IRT_MINIMUM ? IRT_MINIMUM : m.refresh) : IRT_DEFAULT;
        c->refresh_at = m.refresh == IP6_INFINITE ? 0 : now + (u64)irt * 1000;
        c->state = C6_INFO_DONE;
        note(c, "informed: %d name servers%s%s, again in %u s", m.ndns, m.search[0] ? ", search " : "", m.search, irt);
        klog_quiet("Yukari", "%s: DHCPv6 information: %d name servers%s%s", d->name, m.ndns, m.search[0] ? ", search " : "", m.search);
        return;
    case C6_SOLICIT:
        if (m.type != D6_ADVERTISE) return;
        if ((m.have_status && m.status != D6S_SUCCESS) || !m.have_ia || m.ia_status != D6S_SUCCESS || m.naddr == 0) { c->ignored++; return; }   /* section 18.2.9 */
        if (!c->adv || m.pref > c->adv_pref) {
            c->adv = true;
            c->adv_pref = m.pref;
            memcpy(c->adv_sid, m.server_id, m.server_id_len);
            c->adv_sid_len = m.server_id_len;
            c->adv_addr = m.addr[0];
        }
        if (m.pref == 255 || c->tries > 1) c->next = now;                 /* the best there is, or the first timeout has passed: go on at once */
        return;
    case C6_REQUEST: case C6_RENEW: case C6_REBIND:
        if (m.type != D6_REPLY) return;
        if (m.have_status && m.status != D6S_SUCCESS) { c->ignored++; return; }                  /* UnspecFail and the like: the retransmission tries again */
        if (!m.have_ia) return;
        if (m.ia_status == D6S_NO_BINDING && c->state != C6_REQUEST) {       /* the server forgot us: ask for the address again (section 18.2.10.1) */
            memcpy(c->adv_sid, m.server_id, m.server_id_len);
            c->adv_sid_len = m.server_id_len;
            c->adv_addr = c->addr;
            begin(c, C6_REQUEST, now, 0, REQ_TIMEOUT);
            return;
        }
        if (m.ia_status != D6S_SUCCESS || m.naddr == 0) {
            if (c->state == C6_REQUEST) { note(c, "the Request was refused (status %u)", m.ia_status); begin(c, C6_SOLICIT, now, SOL_MAX_DELAY, SOL_TIMEOUT); }
            return;
        }
        bound(c, &m, now);
        return;
    case C6_DECLINE:
        if (m.type == D6_REPLY) begin(c, C6_SOLICIT, now, 0, SOL_TIMEOUT);
        return;
    default:
        return;
    }
}

/* ------------------------------------------------------------------ the clock */

static void stop(Dhcp6 *c, const char *why) {
    if (c->state == C6_OFF) return;
    drop_addr(c);
    forget_config(c);
    c->state = C6_OFF;
    note(c, "%s", why);
}

/* "dhcp6=" on the kernel command line: auto (the default: what the router advertisement says), off, info (an Information-request whatever the router says, also
 * without one), managed (Solicit whatever the router says). For networks whose router does not set the flags it should, and for the tests. */
enum { M6_AUTO, M6_OFF, M6_INFO, M6_MANAGED };
static int g_mode = -1;

static void step(Dhcp6 *c, u64 now) {
    NetDev *d = c->dev;
    Ip6If *f = d->ip6;
    if (g_mode < 0) {
        char v[16] = "";
        cmdline_value("dhcp6", v, sizeof v);
        g_mode = !strcmp(v, "off") ? M6_OFF : !strcmp(v, "info") ? M6_INFO : !strcmp(v, "managed") ? M6_MANAGED : M6_AUTO;
    }
    bool up = f && !f->off && (d->flags & NDF_UP) && (d->flags & NDF_LINK);
    bool managed = up && f->ra_seen && f->managed, other = up && f->ra_seen && f->other;
    if (g_mode == M6_OFF) managed = other = false;
    else if (g_mode == M6_INFO) { managed = false; other = up; }
    else if (g_mode == M6_MANAGED) managed = up;
    if (!managed && !other) { stop(c, up ? "the router asks for no DHCPv6" : "the card is down"); return; }
    if (managed && (c->state == C6_OFF || c->state == C6_INFO || c->state == C6_INFO_DONE)) {
        forget_config(c);
        begin(c, C6_SOLICIT, now, SOL_MAX_DELAY, SOL_TIMEOUT);
        note(c, "the router says: managed");
    } else if (!managed && c->state != C6_INFO && c->state != C6_INFO_DONE) {
        drop_addr(c);
        begin(c, C6_INFO, now, INF_MAX_DELAY, INF_TIMEOUT);
        note(c, "the router says: other configuration");
    }
    In6 ll;
    if (!link_local(d, &ll)) return;                                       /* nothing goes out before the link-local address may be used */
    if (c->have_addr && c->state >= C6_BOUND && c->state <= C6_REBIND) {
        Addr6 *a = ip6_addr_on(d, &c->addr);
        if (a && a->state == A6_DUPLICATE) {                               /* duplicate address detection: someone has it (section 18.2.8) */
            In6 dup = c->addr;
            drop_addr(c);
            c->addr = dup;
            begin(c, C6_DECLINE, now, 0, DEC_TIMEOUT);
            note(c, "the address is a duplicate: declined");
        } else if (!a) {
            c->have_addr = false;
            note(c, "the address ran out");
            begin(c, C6_SOLICIT, now, SOL_MAX_DELAY, SOL_TIMEOUT);
        }
    }
    switch (c->state) {
    case C6_INFO:
        if (now < c->next) break;
        send_msg(c, D6_INFORMATION_REQUEST, now, NULL);
        c->next = now + c->rt;
        c->rt = rt_next(c->rt, c->inf_max_rt ? c->inf_max_rt : INF_MAX_RT);
        break;
    case C6_INFO_DONE:
        if (c->refresh_at && now >= c->refresh_at) begin(c, C6_INFO, now, 0, INF_TIMEOUT);
        break;
    case C6_SOLICIT:
        if (now < c->next) break;
        if (c->adv) {                                                      /* the first timeout is over and an Advertise came: Request from that server */
            begin(c, C6_REQUEST, now, 0, REQ_TIMEOUT);
            c->adv = true;
            note(c, "advertised: requesting");
            break;
        }
        send_msg(c, D6_SOLICIT, now, NULL);
        c->next = now + c->rt;
        c->rt = rt_next(c->rt, c->sol_max_rt ? c->sol_max_rt : SOL_MAX_RT);
        break;
    case C6_REQUEST:
        if (now < c->next) break;
        if (c->tries >= REQ_MAX_RC) { note(c, "no Reply to the Request"); begin(c, C6_SOLICIT, now, SOL_MAX_DELAY, SOL_TIMEOUT); break; }
        send_msg(c, D6_REQUEST, now, &c->adv_addr);
        c->next = now + c->rt;
        c->rt = rt_next(c->rt, REQ_MAX_RT);
        break;
    case C6_BOUND:
        if (c->t1_at && now >= c->t1_at) { begin(c, C6_RENEW, now, 0, REN_TIMEOUT); note(c, "renewing"); }
        break;
    case C6_RENEW:
        if (c->t2_at && now >= c->t2_at) { begin(c, C6_REBIND, now, 0, REB_TIMEOUT); note(c, "rebinding"); break; }
        if (now < c->next) break;
        send_msg(c, D6_RENEW, now, &c->addr);
        c->next = now + c->rt;
        if (c->t2_at && c->next > c->t2_at) c->next = c->t2_at;
        c->rt = rt_next(c->rt, REN_MAX_RT);
        break;
    case C6_REBIND:
        if (c->valid_at && now >= c->valid_at) { drop_addr(c); note(c, "the lease ran out"); begin(c, C6_SOLICIT, now, SOL_MAX_DELAY, SOL_TIMEOUT); break; }
        if (now < c->next) break;
        send_msg(c, D6_REBIND, now, &c->addr);
        c->next = now + c->rt;
        if (c->valid_at && c->next > c->valid_at) c->next = c->valid_at;
        c->rt = rt_next(c->rt, REB_MAX_RT);
        break;
    case C6_DECLINE:
        if (now < c->next) break;
        if (c->tries >= DEC_MAX_RC) { begin(c, C6_SOLICIT, now, SOL_MAX_DELAY, SOL_TIMEOUT); break; }
        memcpy(c->adv_sid, c->sid, c->sid_len);
        send_msg(c, D6_DECLINE, now, &c->addr);
        c->next = now + c->rt;
        c->rt = rt_next(c->rt, 0);
        break;
    default:
        break;
    }
}

void dhcp6_tick(u64 now) {
    NetDev *d;
    for (int k = 0; (d = netdev_by_index(k)) != NULL; k++) {
        if ((d->flags & NDF_LOOPBACK) || !d->ip6) continue;
        Dhcp6 *c = c6_get(d);
        if (c) step(c, now);
    }
    bool any = false;
    for (int i = 0; i < D6_MAX_IF; i++) if (g_c6[i].dev && (g_c6[i].ndns || g_c6[i].search[0])) any = true;
    static u64 last_check;
    static In6 last_ra[4];
    static size_t last_nra;
    bool dirty = false;
    for (int i = 0; i < D6_MAX_IF; i++) if (g_c6[i].resolv_dirty) dirty = true;
    In6 ra[4];
    size_t nra = any ? net6_dns_servers(ra, 4) : 0;                        /* a router's servers came or went: a line of ours may have to go or come back */
    if (any && (nra != last_nra || memcmp(ra, last_ra, nra * sizeof ra[0]))) {
        dirty = true;
        last_nra = nra;
        memcpy(last_ra, ra, nra * sizeof ra[0]);
    }
    if (!g_init_proc || !(dirty || (any && now - last_check >= 30000))) return;   /* the DHCP client rewrites the file: our lines go back within half a minute */
    last_check = now;
    for (int i = 0; i < D6_MAX_IF; i++) g_c6[i].resolv_dirty = false;
    resolv_update();
}

/* /proc/net/dhcp6: one line per card. */
static size_t gen_dhcp6(char *b, size_t cap) {
    size_t n = 0;
    u64 now = net_now();
    for (int i = 0; i < D6_MAX_IF && n + 600 < cap; i++) {
        Dhcp6 *c = &g_c6[i];
        if (!c->dev) continue;
        Ip6If *f = c->dev->ip6;
        n += (size_t)snprintf(b + n, cap - n, "%s state %s managed %d other %d mode %s xid %06x", c->dev->name, k_state[c->state], f && f->managed, f && f->other,
                              g_mode == M6_OFF ? "off" : g_mode == M6_INFO ? "info" : g_mode == M6_MANAGED ? "managed" : "auto", c->xid);
        if (c->have_addr) {
            char t[48];
            in6_str(&c->addr, t, sizeof t);
            n += (size_t)snprintf(b + n, cap - n, " address %s valid %u t1 %llu t2 %llu", t, c->valid_s,
                                  (unsigned long long)(c->t1_at > now ? (c->t1_at - now) / 1000 : 0), (unsigned long long)(c->t2_at > now ? (c->t2_at - now) / 1000 : 0));
        }
        if (c->sid_len) {
            n += (size_t)snprintf(b + n, cap - n, " server ");
            for (int k = 0; k < c->sid_len && n + 3 < cap; k++) n += (size_t)snprintf(b + n, cap - n, "%02x", c->sid[k]);
        }
        for (int k = 0; k < c->ndns; k++) {
            char t[48];
            in6_str(&c->dns[k], t, sizeof t);
            n += (size_t)snprintf(b + n, cap - n, " dns %s", t);
        }
        if (c->search[0]) n += (size_t)snprintf(b + n, cap - n, " search %s", c->search);
        if (c->state == C6_INFO_DONE && c->refresh_at)
            n += (size_t)snprintf(b + n, cap - n, " refresh %llu", (unsigned long long)(c->refresh_at > now ? (c->refresh_at - now) / 1000 : 0));
        n += (size_t)snprintf(b + n, cap - n, " sent %llu received %llu ignored %llu last \"%s\"\n", (unsigned long long)c->sent,
                              (unsigned long long)c->received, (unsigned long long)c->ignored, c->last);
    }
    return n;
}

void dhcp6_proc_init(void) { procfs_register("net/dhcp6", gen_dhcp6); }
