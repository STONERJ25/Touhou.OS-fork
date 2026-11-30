/*
 * MLD, the host side of Multicast Listener Discovery (kernel/net/mld.c; docs/NETWORK.md, "MLD"): the reports for the groups this host listens to, the answers to
 * a router's queries, and the multicast memberships of sockets (IPV6_JOIN_GROUP, MCAST_JOIN_GROUP and their leave options). Everything here runs with the net
 * lock held.
 */
#ifndef K_MLD_H
#define K_MLD_H

#include "net6k.h"

struct Sock;

void   mld_tick(u64 now);                                                  /* from ip6_tick: the stack's own groups follow the addresses, due reports go out */
void   mld_input(NetDev *d, const u8 *pkt, size_t pktlen, u32 uoff);       /* from icmp6_input: queries (130), other nodes' reports (131, 143) and done (132) */
bool   mld_joined(NetDev *d, const In6 *group);                            /* a socket joined this group on this card (ip6_mcast_for_us) */
bool   mld_sockopt(int name);                                              /* one of the membership options of level IPPROTO_IPV6 */
long   mld_setsockopt(struct Sock *s, int name, const void *uval, u64 len); /* the option's value is read from user memory here: the structures are bigger than an int */
void   mld_sock_closed(struct Sock *s);                                    /* sock_unlink_free: the socket's memberships end */
void   mld_proc_init(void);                                                /* /proc/net/igmp6 (Linux's format) and /proc/net/mld (the state of each card) */

#endif
