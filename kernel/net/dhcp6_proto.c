/*
 * DHCPv6, the half that needs no machine (kernel/include/dhcp6.h): the client's messages are built here and the servers' messages read. Nothing here allocates, reads a clock
 * or touches a card; kernel/net/dhcp6.c hands in bytes, and tests/host/test_dhcp6.py does the same from Python (built with gcc, driven through ctypes).
 *
 * Written from RFC 8415: the message format (section 8), the DUID-LL (section 11.4), the options of section 21 (Client and Server Identifier, IA_NA and IA Address with
 * their lifetimes and status codes, Option Request, Preference, Elapsed Time, Status Code, DNS servers and the domain search list of RFC 3646, the Information Refresh Time,
 * SOL_MAX_RT and INF_MAX_RT), and which options go into which message (Appendix B), and RFC 1035 section 3.1 for the names of the search list (no compression: RFC 8415
 * section 10).
 */
#include "dhcp6.h"

#define CP(d, s, n)  __builtin_memcpy((d), (s), (n))
#define SET(d, c, n) __builtin_memset((d), (c), (n))

static inline u16 g16(const u8 *p) { return (u16)(p[0] << 8 | p[1]); }
static inline u32 g32(const u8 *p) { return (u32)p[0] << 24 | (u32)p[1] << 16 | (u32)p[2] << 8 | p[3]; }
static inline void p16(u8 *p, u32 v) { p[0] = (u8)(v >> 8); p[1] = (u8)v; }
static inline void p32(u8 *p, u32 v) { p[0] = (u8)(v >> 24); p[1] = (u8)(v >> 16); p[2] = (u8)(v >> 8); p[3] = (u8)v; }

size_t d6_duid_ll(u8 *out, const u8 mac[6]) {
    p16(out, 3);                                                           /* DUID-LL */
    p16(out + 2, 1);                                                       /* hardware type 1: Ethernet */
    CP(out + 4, mac, 6);
    return 10;
}

typedef struct { u8 *p; size_t n, cap; bool full; } Out;

static u8 *opt(Out *o, u16 code, size_t len) {
    if (o->full || o->n + 4 + len > o->cap) { o->full = true; return NULL; }
    u8 *h = o->p + o->n;
    p16(h, code);
    p16(h + 2, (u32)len);
    o->n += 4 + len;
    return h + 4;
}

size_t d6_build(u8 *buf, size_t cap, u8 type, u32 xid, const u8 *duid, size_t duid_len, const u8 *server_id, size_t sid_len, u16 elapsed_cs, u32 iaid,
                const In6 *addr, u32 pref_lt, u32 valid_lt) {
    if (cap < 4 || duid_len == 0 || duid_len > D6_MAX_DUID) return 0;
    Out o = { buf, 4, cap, false };
    buf[0] = type;
    buf[1] = (u8)(xid >> 16); buf[2] = (u8)(xid >> 8); buf[3] = (u8)xid;   /* a 24-bit transaction id */
    u8 *v = opt(&o, D6O_CLIENTID, duid_len);
    if (v) CP(v, duid, duid_len);
    bool with_server = type == D6_REQUEST || type == D6_RENEW || type == D6_DECLINE || type == D6_RELEASE;
    if (with_server) {
        if (!server_id || !sid_len || sid_len > D6_MAX_DUID) return 0;
        if ((v = opt(&o, D6O_SERVERID, sid_len))) CP(v, server_id, sid_len);
    }
    if ((v = opt(&o, D6O_ELAPSED_TIME, 2))) p16(v, elapsed_cs);           /* section 21.9: in every message the client sends */
    if (type != D6_DECLINE && type != D6_RELEASE) {                        /* the options it asks for (Appendix B: not in Decline or Release) */
        static const u16 oro_ia[] = { D6O_DNS_SERVERS, D6O_DOMAIN_LIST, D6O_SOL_MAX_RT };
        static const u16 oro_info[] = { D6O_DNS_SERVERS, D6O_DOMAIN_LIST, D6O_INFORMATION_REFRESH_TIME, D6O_INF_MAX_RT };
        const u16 *list = type == D6_INFORMATION_REQUEST ? oro_info : oro_ia;
        size_t nl = type == D6_INFORMATION_REQUEST ? 4 : 3;
        if ((v = opt(&o, D6O_ORO, nl * 2))) for (size_t i = 0; i < nl; i++) p16(v + 2 * i, list[i]);
    }
    if (type != D6_INFORMATION_REQUEST) {                                  /* the IA_NA: T1 and T2 are 0 (the server decides, section 18.2) */
        size_t ia_len = 12 + (addr ? 4 + 24 : 0);
        if ((v = opt(&o, D6O_IA_NA, ia_len))) {
            p32(v, iaid);
            p32(v + 4, 0);
            p32(v + 8, 0);
            if (addr) {
                p16(v + 12, D6O_IAADDR);
                p16(v + 14, 24);
                CP(v + 16, addr->b, 16);
                p32(v + 32, type == D6_DECLINE || type == D6_RELEASE ? 0 : pref_lt);
                p32(v + 36, type == D6_DECLINE || type == D6_RELEASE ? 0 : valid_lt);
            }
        }
    }
    return o.full ? 0 : o.n;
}

/* The search list (RFC 3646 section 4, names as RFC 1035 section 3.1 writes them, uncompressed) as "a.example b.example". Names that hold anything but letters, digits, '-'
 * and '_' in their labels are skipped: they go into /etc/resolv.conf, a text file, so a space or a newline must never come through. */
static void domains(const u8 *p, size_t n, char *out, size_t cap) {
    size_t w = 0, i = 0;
    int count = 0;
    out[0] = 0;
    while (i < n && count < 6) {
        char name[256];
        size_t nl = 0;
        bool ok = true;
        for (;;) {
            if (i >= n) { ok = false; break; }
            u8 l = p[i++];
            if (l == 0) break;
            if (l > 63 || i + l > n || nl + l + 1 >= sizeof name) { ok = false; i = n; break; }
            if (nl) name[nl++] = '.';
            for (u8 k = 0; k < l; k++) {
                u8 ch = p[i + k];
                bool good = (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') || ch == '-' || ch == '_';
                if (!good) ok = false;
                name[nl++] = (char)ch;
            }
            i += l;
        }
        if (!ok || nl == 0) continue;
        if (w + nl + 2 > cap) break;
        if (w) out[w++] = ' ';
        CP(out + w, name, nl);
        w += nl;
        out[w] = 0;
        count++;
    }
}

/* Inside an IA_NA (section 21.4): the IA Address options and a status code. */
static int read_ia(const u8 *p, size_t n, D6Msg *m) {
    m->t1 = g32(p + 4);
    m->t2 = g32(p + 8);
    m->ia_status = D6S_SUCCESS;
    m->naddr = 0;
    for (size_t i = 12; i < n;) {
        if (i + 4 > n) return -1;
        u16 code = g16(p + i), len = g16(p + i + 2);
        const u8 *v = p + i + 4;
        if (i + 4 + len > n) return -1;
        if (code == D6O_IAADDR) {
            if (len < 24) return -1;
            u32 pl = g32(v + 16), vl = g32(v + 20);
            u16 st = D6S_SUCCESS;
            for (size_t j = 24; j + 4 <= len;) {                           /* its own options: a status code */
                u16 c2 = g16(v + j), l2 = g16(v + j + 2);
                if (j + 4 + l2 > len) return -1;
                if (c2 == D6O_STATUS_CODE && l2 >= 2) st = g16(v + j + 4);
                j += 4 + (size_t)l2;
            }
            if (pl <= vl && st == D6S_SUCCESS && m->naddr < D6_MAX_ADDRS) {   /* section 21.6: preferred > valid is discarded */
                CP(m->addr[m->naddr].b, v, 16);
                m->pref_lt[m->naddr] = pl;
                m->valid_lt[m->naddr] = vl;
                m->naddr++;
            }
        } else if (code == D6O_STATUS_CODE && len >= 2) {
            m->ia_status = g16(v);
        }
        i += 4 + (size_t)len;
    }
    return 0;
}

int d6_parse(const u8 *msg, size_t len, const u8 *duid, size_t duid_len, u32 iaid, D6Msg *m) {
    SET(m, 0, sizeof *m);
    if (len < 4) return -1;
    m->type = msg[0];
    m->xid = (u32)msg[1] << 16 | (u32)msg[2] << 8 | msg[3];
    if (m->type != D6_ADVERTISE && m->type != D6_REPLY && m->type != D6_RECONFIGURE) return -1;   /* a server's message to a client */
    m->status = D6S_SUCCESS;
    bool seen_ia = false;
    for (size_t i = 4; i < len;) {
        if (i + 4 > len) return -1;
        u16 code = g16(msg + i), olen = g16(msg + i + 2);
        const u8 *v = msg + i + 4;
        if (i + 4 + olen > len) return -1;
        switch (code) {
        case D6O_CLIENTID:
            m->client_id_ok = olen == duid_len && duid && !__builtin_memcmp(v, duid, duid_len);
            break;
        case D6O_SERVERID:
            if (olen == 0 || olen > D6_MAX_DUID) return -1;
            CP(m->server_id, v, olen);
            m->server_id_len = olen;
            break;
        case D6O_STATUS_CODE:
            if (olen < 2) return -1;
            m->have_status = true;
            m->status = g16(v);
            break;
        case D6O_PREFERENCE:
            if (olen != 1) return -1;
            m->pref = v[0];
            break;
        case D6O_IA_NA: {
            if (olen < 12) return -1;
            if (g32(v) != iaid || seen_ia) break;                          /* another IA, or a second one of ours: only the first counts */
            D6Msg tmp = *m;
            if (read_ia(v, olen, &tmp) != 0) return -1;
            if (tmp.t1 && tmp.t2 && tmp.t1 > tmp.t2) break;                /* section 21.4: T1 > T2 discards the IA_NA, the rest of the message stays */
            *m = tmp;
            m->have_ia = true;
            seen_ia = true;
            break;
        }
        case D6O_DNS_SERVERS:                                              /* RFC 3646 section 3: a list of 16-byte addresses */
            if (olen % 16) return -1;
            for (size_t k = 0; k + 16 <= olen && m->ndns < D6_MAX_DNS; k += 16) {
                const In6 *a = (const In6 *)(v + k);
                if (in6_is_any(a) || in6_is_mcast(a) || in6_is_loopback(a)) continue;
                m->dns[m->ndns++] = *a;
            }
            break;
        case D6O_DOMAIN_LIST:
            domains(v, olen, m->search, sizeof m->search);
            break;
        case D6O_INFORMATION_REFRESH_TIME:
            if (olen != 4) return -1;
            m->refresh = g32(v);
            break;
        case D6O_SOL_MAX_RT:
            if (olen != 4) return -1;
            m->sol_max_rt = g32(v);
            break;
        case D6O_INF_MAX_RT:
            if (olen != 4) return -1;
            m->inf_max_rt = g32(v);
            break;
        default:
            break;                                                         /* options this client does not use are skipped (section 16) */
        }
        i += 4 + (size_t)olen;
    }
    return 0;
}
