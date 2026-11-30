/*
 * DHCPv6 (RFC 8415), the client: kernel/net/dhcp6.c runs it (net lock held, from ip6_tick), kernel/net/dhcp6_proto.c builds and reads the messages and needs no machine
 * (tests/host/test_dhcp6.py drives it from Python). docs/NETWORK.md, "DHCPv6".
 */
#ifndef K_DHCP6_H
#define K_DHCP6_H

#include "net6.h"

#define D6_CLIENT_PORT   546
#define D6_SERVER_PORT   547

enum {                                      /* message types (RFC 8415 section 7.3) */
    D6_SOLICIT = 1, D6_ADVERTISE = 2, D6_REQUEST = 3, D6_CONFIRM = 4, D6_RENEW = 5, D6_REBIND = 6, D6_REPLY = 7, D6_RELEASE = 8, D6_DECLINE = 9,
    D6_RECONFIGURE = 10, D6_INFORMATION_REQUEST = 11,
};

enum {                                      /* options (section 21) */
    D6O_CLIENTID = 1, D6O_SERVERID = 2, D6O_IA_NA = 3, D6O_IAADDR = 5, D6O_ORO = 6, D6O_PREFERENCE = 7, D6O_ELAPSED_TIME = 8, D6O_STATUS_CODE = 13,
    D6O_RAPID_COMMIT = 14, D6O_DNS_SERVERS = 23, D6O_DOMAIN_LIST = 24, D6O_INFORMATION_REFRESH_TIME = 32, D6O_SOL_MAX_RT = 82, D6O_INF_MAX_RT = 83,
};

enum { D6S_SUCCESS = 0, D6S_UNSPEC_FAIL = 1, D6S_NO_ADDRS_AVAIL = 2, D6S_NO_BINDING = 3, D6S_NOT_ON_LINK = 4, D6S_USE_MULTICAST = 5 };   /* status codes (section 21.13) */

#define D6_MAX_DUID   130                   /* a DUID is at most 128 bytes (section 11.1), and 2 for good measure */
#define D6_MAX_ADDRS  4                     /* addresses of one IA_NA that are kept */
#define D6_MAX_DNS    3
#define D6_MAX_SEARCH 200                   /* the search list as text: "a.example b.example" */

typedef struct D6Msg {                      /* what a server's Advertise or Reply said, as far as this client uses it */
    u8   type;
    u32  xid;
    u8   server_id[D6_MAX_DUID];
    u16  server_id_len;                     /* 0: no Server Identifier */
    bool client_id_ok;                      /* a Client Identifier that is ours */
    bool have_status;
    u16  status;                            /* the message's own status code (success when there is none) */
    u8   pref;                              /* the Preference option, 0 without one */
    bool have_ia;                           /* an IA_NA with our IAID, and valid (T1 <= T2) */
    u32  t1, t2;
    u16  ia_status;                         /* the IA_NA's status code (success when there is none) */
    int  naddr;
    In6  addr[D6_MAX_ADDRS];
    u32  pref_lt[D6_MAX_ADDRS], valid_lt[D6_MAX_ADDRS];
    int  ndns;
    In6  dns[D6_MAX_DNS];
    char search[D6_MAX_SEARCH];
    u32  refresh;                           /* Information Refresh Time, 0 without one */
    u32  sol_max_rt, inf_max_rt;            /* 0 without them */
} D6Msg;

/* A DUID-LL (section 11.4): type 3, hardware type 1 (Ethernet), the MAC address. 10 bytes. */
size_t d6_duid_ll(u8 *out, const u8 mac[6]);

/* Builds a client message: the header, the Client Identifier, the Elapsed Time (in hundredths of a second), the Option Request option, and by type:
 * Solicit an empty IA_NA, Request / Renew / Decline / Release the Server Identifier and the IA_NA with `addr` (NULL: none), Rebind the IA_NA without a server,
 * Information-request no IA. Returns the length, 0 if it does not fit. */
size_t d6_build(u8 *buf, size_t cap, u8 type, u32 xid, const u8 *duid, size_t duid_len, const u8 *server_id, size_t sid_len, u16 elapsed_cs, u32 iaid,
                const In6 *addr, u32 pref_lt, u32 valid_lt);

/* Reads a server's message. 0, or -1 when it is malformed (a length that runs past its container, a truncated header) or not from a server to a client. */
int d6_parse(const u8 *msg, size_t len, const u8 *duid, size_t duid_len, u32 iaid, D6Msg *out);

/* The client, in kernel/net/dhcp6.c */
#ifdef K_NET6K_H
void   dhcp6_tick(u64 now);                                                /* from ip6_tick: starts and stops with what the router advertisement says */
bool   dhcp6_input(NetDev *d, const u8 *msg, size_t len, const In6 *src, const In6 *dst);   /* a UDP datagram to port 546 (sock.c): true if the client took it
                                                                                                  (it runs on the card), false to hand it to the sockets */
void   dhcp6_proc_init(void);                                              /* /proc/net/dhcp6 */
#endif

#endif
