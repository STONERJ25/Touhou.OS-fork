# Networking: Yukari opens the gaps between machines

TouhouOS has a TCP/IP stack in the kernel, drivers for the network cards of QEMU and of common PCs, a DHCP client, a DNS
resolver in the C library, and the usual tools. Yukari Yakumo opens gaps between places; here she opens them between
machines (the kernel log tag is `[Yukari]`). It speaks IPv4 and IPv6 side by side; the cards are polled, except those with MSI (the e1000e family, modern virtio-net: SMP phase E, docs/SMP.md), which wake the Yukari thread by interrupt. The kernel carries bytes only; TLS is a library in user space
([TLS.md](TLS.md)) that `fetch`, `wget`, `https_get` and the Browser use for `https://`.

```
 tools (ifconfig ip route ping ping6 netstat ss nslookup host fetch wget nc sntp ntpdate httpd)   user/bin/kappabox/net_*.c
   |  libgap: sockets, getaddrinfo / gethostbyname / getservbyname, inet_*, select      user/libc/src/{socket,netdb,inet}.c
   v  system calls 70-76 (socket..socketpair, both families), 90-96 (sendto ... netctl), 125-126 (sendmsg, recvmsg)
 sockets: Sock, UDP, ICMP and ICMPv6 "ping" sockets, syscall glue                   kernel/net/{sock,sockcall}.c
 TCP: state machine, rings indexed by sequence number (over IPv4 and IPv6)          kernel/net/tcp.c
 IPv4 + ICMP + ARP + routing + fragments, the loopback, the Yukari thread          kernel/net/net.c
 IPv6 + ICMPv6 + neighbour discovery + SLAAC + routing + fragments                  kernel/net/{ip6,icmp6,ndp,net6ctl,ip6_proto}.c
 MLD (listener reports, socket multicast membership)                                kernel/net/mld.c
 DHCP client, DHCPv6 client                                                         kernel/net/dhcp.c, kernel/net/{dhcp6,dhcp6_proto}.c
 NetDev: name, MAC, MTU, tx(frame), poll() -> net_rx(frame)
   |- lo        (loopback, always)
   |- virtio_net.c   virtio-net, legacy and modern transport
   |- e1000.c        Intel e1000, e1000e, and the PCH parts I217 / I218 / I219
   |- rtl8139.c      Realtek RTL8139
   `- r8169.c        Realtek RTL8168 / RTL8111 / RTL8169
```

## Using it

* **Boot.** When a card reports a carrier, the kernel starts a DHCP client on it, in the background (the boot never waits).
  A lease sets the address, the default route and `/etc/resolv.conf`. Under QEMU's user-mode networking that is
  10.0.2.15/24 via 10.0.2.2 with the name server 10.0.2.3. Unplugging and re-plugging the cable restarts DHCP by itself.
  **The kernel never writes `resolv.conf` through a link** (since 2026-12-15; `net_resolv_write` and `net_resolv_read` in `kernel/net/dhcp.c`, which the DHCP client,
  RDNSS in `ndp.c` and DHCPv6 in `dhcp6.c` share): the file is written the way `etc_write_atomic` writes one, `resolv.conf.new` made anew (`O_CREAT | O_EXCL |
  O_NOFOLLOW`) and renamed over the name, so a symbolic link root put there (a distribution's resolver makes one to `/run/...`) is replaced by a file of its own
  instead of having whatever it names truncated and written as root; the merges of RDNSS and DHCPv6 read the old file only when it is a regular file (a link, a
  pipe or a device node reads as no file, and a pipe never stops the network thread), so a link to `/etc/shadow` cannot get its lines copied into a file everyone
  reads; the DHCP client then writes its lines again at its next tick, and Yukari says once what was replaced ("/etc/resolv.conf was a symbolic link to ...").
  `netconf` (user space) still writes the file with `fopen` (not changed here). Test: `followups_resolv_conf_never_through_a_link` (`tests/case_followups.py`).
  **A static card never asks.** `netconf` (run by init, after it has put the kept `network.conf` into `/Hakurei/etc`) gives a card its static address, but the DHCP client starts
  when the carrier comes, long before init, and a lease could arrive first (and a real DHCP server would have heard a machine that was told to be static). So the first card
  to register (`netdev_register`, after the Human Village is mounted) reads the copy of `network.conf` kept on the volume (`/HumanVillage/.system/etc/network.conf`); when
  it has a line whose second word is `static` (`static6` is another word: an IPv6 address by hand does not stop IPv4 from asking DHCP), the automatic starts of the client (a card appears, the carrier comes, a driver recovers) only mark the card as waiting
  (`held` in `/proc/net/dhcp`) until one of these happens: init says that netconf has run (`NETCTL_NETCONF_DONE`, sent by `run_netconf` in `user/sbin/init.c` whatever came
  of netconf), the boot finds that no init will run it (`init=kshell`, or init did not start), or `netconf.wait` seconds (20; `netconf.wait=0` turns the wait off) have passed
  since init started. Then every waiting card that has no address of its own asks; a card that netconf gave an address had its wish cancelled (`dhcp_stop`). `ifconfig eth0 dhcp`
  never waits. A boot whose kept file has no static line, or that has no such file, is not delayed at all. Limit: a Human Village that is mounted only after the cards (a
  USB stick) is not seen by this, and the old race remains there. Tests: `net_static_config_at_boot`, `net_dhcp_waits_for_netconf_then_asks`,
  `net_dhcp_hold_ends_at_the_limit_without_netconf`, `net_dhcp_asks_at_once_when_there_is_no_init`, `net_dhcp_wait_can_be_turned_off`.
  **IPv6 starts with the carrier too and waits for nothing**: the card gets its link-local address (`fe80::/64`, made from the MAC address), checks it for duplicates and asks for a router advertisement; the
  advertisement gives the global address (SLAAC), the default route and, in an RDNSS option, name servers, which are added to `/etc/resolv.conf`. A network without an IPv6 router just leaves the card with the
  link-local address (and `getaddrinfo` with `AI_ADDRCONFIG` does not ask for AAAA records then). When the advertisement sets the other-configuration or the managed flag, a DHCPv6 client asks
  for name servers and, with the managed flag, an address (see "DHCPv6"; QEMU's router sets neither). The packets this sends unasked (duplicate address detection, the router solicitation, the MLD
  reports of its groups; DHCPv6 only when a router asks for it, and a relay agent of the network may pass that on to its server) are link-local multicast:
  they do not leave the cable, so "nothing else phones home" below still holds. When an address is ready, was made from an advertisement or ran out of lifetime, the kernel log (`dmesg`,
  `/dev/kmsg`, the log file on the stick) says so, but the console does not (`klog_quiet`: the lines come a few seconds after the boot at a time nobody chooses and would break into the output
  of whatever runs on the console then; a test that compares a program's output with a guest that has a card found that out); a duplicate address and IPv6 being switched off on a card are on the console. The address made from a router's prefix contains the card's MAC address (EUI-64, see "Addresses on a card"): on a network
  with a global prefix that address is visible to every server the machine talks to. Under QEMU's user-mode networking the router is the host: `fec0::/64`, gateway `fec0::2`, name server `fec0::3`,
  so a guest gets `fec0::5054:ff:fe12:3456/64` (from QEMU's default MAC) and a default route via `fe80::2`; a connection to `fec0::2` reaches the host's `::1`. `static6` lines in `network.conf` set an address by hand (see
  [PERSISTENT_ETC.md](PERSISTENT_ETC.md)). `lo` has `::1`.
  The only other thing that sends a packet unasked is the clock: soon after the lease the kernel asks an NTP server for the time ([NTP.md](NTP.md); the lease's server, `ntp=` on the command line, or a built-in public one; `ntp=off` stops it). Nothing else phones home.
* **Tools** (all kappabox applets, each with a manual page; start with `man network`):

  | Tool | What |
  |------|------|
  | `ifconfig`, `ip`, `route` | show and set addresses, MTU, up/down, routes, the ARP cache; `ifconfig eth0 dhcp` restarts DHCP; `ip -6`, `ifconfig IF inet6 add`, `route -A inet6` and `ip -6 neigh` do the same for IPv6 (Linux's output forms) |
  | `ping`, `ping6` | ICMP echo through an ICMP datagram socket, any user; `ping` uses IPv4, or IPv6 when the name is an IPv6 address or has no A record; `-4` and `-6` choose, `ping6` is `ping -6` |
  | `nslookup`, `host` | raw DNS queries (A, AAAA, NS, CNAME, SOA, PTR, MX, TXT) against `/etc/resolv.conf` or a named server (IPv4 or IPv6); an address as the PTR name gets `in-addr.arpa` or `ip6.arpa` |
  | `fetch`, `wget` | HTTP/1.1 GET with redirects and chunked bodies, to stdout (`fetch`) or a file (`wget`); `http://[::1]:8080/` and names with AAAA records work |
  | `nc` | TCP and UDP, client and listener, `-z` port check; `-4` and `-6` |
  | `sntp`, `ntpdate` | NTP query; `-s` steps the clock through `SYS_settime`, `-w` writes the clock chip too (local time with `rtc=local`); `-S` shows what the kernel's own client did, `-n` makes it ask again ([NTP.md](NTP.md)) |
  | `httpd` | a tiny static file server, one process per connection; `-6` listens on `::` (both families) |
  | `netstat`, `ss` | sockets (tcp, udp, tcp6, udp6), routes and counters, read from `/proc/net` |
* **Names.** `getaddrinfo`/`gethostbyname` look in `/etc/hosts`, then in a 16-entry cache, then ask the servers of
  `/etc/resolv.conf` (`nameserver ADDR[#PORT]`, `search`, `domain`, `options ndots/timeout/attempts`), following CNAME chains.
  Both A and AAAA records are used, in the order of RFC 6724 (see "IPv6" below). `getservbyname` knows `/etc/services` and a built-in list of common ones.
* **`/proc/net/`**: `dev`, `route`, `arp`, `tcp`, `udp` in the Linux formats, and for IPv6 `if_inet6`, `ipv6_route`, `snmp6`, `tcp6`, `udp6` (Linux's formats) and `ndp` (the neighbour cache);
  `tune` (root can write `name value` lines, see below); `inject` (root: one raw Ethernet frame per `write()`, delivered as if it had arrived on `lo`); `inject_dev` (root: a frame for a named card).
* **Tunables** (`/proc/net/tune`): `lo_drop`, `lo_dup`, `lo_reorder`, `lo_corrupt` (percent of loopback frames),
  `rto_min_ms` (200), `syn_retries` (5), `data_retries` (10), `timewait_ms` (30000), `ip6_reasm_ms` (60000; 100 to 60000: how long IPv6 fragments wait for the rest). Reading the file also shows `ip_bad`,
  `ip6_bad`, `tcp_bad` (malformed packets rejected) and the number of packet buffers in use.

## Design

* **One lock.** The whole stack, including the drivers, runs under a single sleeping mutex (`net_lock`). System calls take it
  while they touch socket state and drop it while they sleep (`net_wait`); the `Yukari` kernel thread takes it to poll the
  cards, run the loopback queue and the timers. Drivers are therefore only entered with the lock held and need none of their
  own. The thread polls every 20 ms while only `lo` exists (loopback traffic and socket calls wake it at once) and every 1 ms
  once a real card is registered.
* **Packet buffers** are 2 KiB (`NetBuf`) with 80 bytes of headroom for the headers; at most 16384 exist at a time.
* **Rings indexed by sequence number.** A TCP connection has two 128 KiB rings addressed by `seq & (TCP_BUF - 1)`.
  Retransmission reads straight from the send ring; a segment that arrives out of order is copied to where it belongs and
  remembered as an interval (up to 8), and `rcv_nxt` jumps over the holes when they fill.
* **TCP** (`kernel/net/tcp.c`): the RFC 793 state machine with simultaneous open; MSS and window-scale options; RFC 6298
  retransmission timer with backoff; slow start, congestion avoidance, fast retransmit and NewReno recovery (initial window
  10 segments); delayed ACKs (every second segment or 40 ms); Nagle (`TCP_NODELAY` turns it off); zero-window probes; exact-match
  resets (RFC 5961); TIME_WAIT that a newer SYN may reopen; listen backlog; RST for data after `close()` and for unread data at
  `close()`. Not done: SACK, timestamps/PAWS, keepalive probes (`SO_KEEPALIVE` is stored), `SO_LINGER`, urgent data, path-MTU
  discovery (IPv6 has it: a "packet too big" lowers the segment size).
* **IP**: header checksums, TTL, longest-prefix routing (connected routes, default gateway, anything added by hand), output
  fragmentation, reassembly of up to four 16 KiB datagrams at a time with a 30 s timeout (overlap-safe), limited and directed
  broadcast. ARP keeps up to two packets per unresolved neighbour and asks three times, a second apart; when nobody answers, the TCP connect or connected UDP socket that was waiting fails with `EHOSTUNREACH` ("No route to host") instead of timing out after a minute. A host, not a router: packets for other addresses are dropped. ICMP: echo reply, destination unreachable, errors
  delivered to the sockets they belong to, everything rate limited (200 messages per second).
* **Addresses and ports are host byte order inside the kernel**, network order only in headers and in `sockaddr_in`.
* **Checksums** are summed as little-endian words and folded; the inverted sum is stored with a native 16-bit write (the
  ones-complement sum commutes with byte swapping). See `net_csum`.
* **Sockets**: `AF_INET` and `AF_INET6` (see "IPv6") `SOCK_STREAM`/`SOCK_DGRAM` (and `SOCK_DGRAM` with `IPPROTO_ICMP` or `IPPROTO_ICMPV6` for ping) through the existing
  calls; `bind`, `connect` and `accept` take a `sockaddr*` for both families (UNIX sockets used to get a bare path).
  Options: `SO_REUSEADDR SO_BROADCAST SO_ERROR SO_RCVTIMEO SO_SNDTIMEO SO_KEEPALIVE SO_TYPE SO_ACCEPTCONN TCP_NODELAY
  TCP_MAXSEG IP_TTL IP_TOS IP_PKTINFO IP_RECVTTL IP_RECVTOS` (the last three: control messages of a UDP socket's `recvmsg`, since 2026-11-30) (and, accepted without effect or kept so that a read-back answers, the others Linux programs set: [COMPAT](COMPAT.md#sockets-poll-and-event-descriptors-2026-11-08)). Blocking and `O_NONBLOCK`, `poll()`/`select()`, `MSG_PEEK/DONTWAIT/WAITALL/NOSIGNAL`, `EPIPE`
  with `SIGPIPE`, `ECONNREFUSED`, `ETIMEDOUT`, `ECONNRESET`. Ports below 1024 need root. A connect that outlives
  `SO_SNDTIMEO` fails with `ETIMEDOUT` and abandons the attempt.
* **Waiting for sockets.** `poll()` (and the Linux `select`, `ppoll`, `epoll_*`) do not spin: a socket's `FileOps.pollwq` names the one wait queue that every `sock_wake`
  (and so every state change of a TCP, UDP or ICMP socket) wakes, and a `PollWaiter` attached to that queue (`kernel/fs/pollq.c`, `kernel/include/pollq.h`) tells the
  waiting call. AF_UNIX sockets did the same with the queue of their connection (streams) or their own (datagrams); the contract for any file type is in [COMPAT](COMPAT.md#the-readiness-interface).
  Options for UNIX sockets: `SO_PEERCRED`, `SO_PASSCRED`, `SO_TYPE`, ...; a UNIX socket can be a datagram socket, can be bound to a path or to an abstract name and can carry open files in a message.
* **`sendmsg` and `recvmsg` for native programs** (2026-12-08, [WAYLAND.md](WAYLAND.md) phase W0: a Wayland compositor receives every client's buffers as open
  files). System calls 125 and 126 are the Linux personality's handlers (`kernel/linux/net.c`, registered for the native numbers there), not a second copy: the
  native `struct msghdr`, `struct cmsghdr`, `struct iovec` (`<sys/uio.h>`) and `struct ucred` in `<sys/socket.h>` have Linux's layout, and `SOL_SOCKET`,
  `SCM_RIGHTS`, `SCM_CREDENTIALS`, `SO_PASSCRED`, `MSG_CTRUNC` and `MSG_CMSG_CLOEXEC` Linux's values (`shared/netabi.h`), with the `CMSG_*` macros of POSIX. On an
  AF_UNIX socket a message carries up to 253 open files (`SCM_RIGHTS`) and the sender's credentials to a socket with `SO_PASSCRED` (`SCM_CREDENTIALS`); the
  descriptors that arrive become the receiver's (close-on-exec with `MSG_CMSG_CLOEXEC`), those that do not fit in the control buffer are closed and `MSG_CTRUNC`
  says so; an Internet socket takes the vectors and a destination. What differs between the personalities is decided by the caller's own ABI further down, as for
  `recv` (a stream whose peer closed with data unread gives a Linux program `ECONNRESET` once and a native one end of file). **`poll` takes any number of
  descriptors up to `RLIMIT_NOFILE`** (until then 64), through the same code as the Linux `poll` (`pollq_poll_user` in `kernel/fs/pollq.c`; a negative descriptor
  is still `POLLNVAL` for a native program), and **`ppoll`** (128) adds a `struct timespec` time limit and a signal mask for the wait, as `sigsuspend` sets one.
  Checked by `user/test/fdpass.c` (`wayland_native_fd_passing`).
* **`SYS_netctl`** (96) is how the tools read and change interfaces, routes and the ARP cache and restart DHCP (structures in
  `shared/netabi.h`); changing anything needs root.
* **libgap** also gained `htons/htonl/ntohs/ntohl`, `inet_aton/addr/ntoa/pton/ntop`, `select`, `sockaddr_in`, `netdb.h`,
  and `gap_dns_*` (the resolver one level down, used by `nslookup`).

## IPv6

IPv6 is added beside IPv4, not into it: the IPv4 code keeps its structures and its behaviour, the new code lives in its own files and meets the old at three places (the Ethernet type switch in
`net_rx`, the `Sock` object, the transport protocols' address matching). Sources, all public: RFC 8200 (the protocol, the extension headers, fragmentation, reassembly), 4291 (addressing), 4443
(ICMPv6), 4861 (neighbour discovery), 4862 (SLAAC and duplicate address detection), 8106 (the RDNSS option), 6724 (address selection, in a simplified form), 3493 (the sockets interface), 3596 (AAAA),
5095 (routing header type 0 is refused), 5722 and 6946 (overlapping fragments, atomic fragments), 1981 and 8201 (path MTU) and the manual pages of the Linux interfaces that the native structures copy
(`ipv6(7)`, `ip(8)`, `proc(5)`).

```
 tools    ping6  ping -6  ifconfig/ip (inet6)  route -A inet6  nc -6  httpd -6  fetch/wget http://[::1]:PORT/  nslookup -type=AAAA  host  netstat (tcp6 udp6)
 libgap   AF_INET6 sockets (sockaddr_in6 in Linux's layout), inet_pton/inet_ntop, getaddrinfo (A + AAAA, RFC 6724 order), gethostbyname2, if_nametoindex
 sockets  Sock has a family and an IPv4 and/or IPv6 binding (a socket bound to :: is dual-stack), v4-mapped addresses, scope ids       sock.c, sockcall.c, tcp.c
 IPv6     ip6.c       addresses, routes, source selection, send with fragmentation, reassembly (RFC 8200), the path MTU cache, ::1
          icmp6.c     echo, the four error messages (rate limited), the ICMPv6 "ping" sockets
          ndp.c       neighbour cache and its state machine, DAD, router solicitation and advertisement, SLAAC, RDNSS
          net6ctl.c   the netctl commands for the tools, /proc/net/{if_inet6,ipv6_route,snmp6,tcp6,udp6,ndp,inject_dev}
          ip6_proto.c the half that needs no machine: address text and prefix arithmetic, the extension header walker, the option parsers, the reassembly queue;
                      tests/host/test_net6.py builds it with gcc and checks it against Python's ipaddress and struct and against the C library
```

* **Addresses on a card.** Each `NetDev` has an `Ip6If` (allocated when the card first needs one): up to 8 addresses, each with prefix length, scope, state (tentative, preferred, deprecated,
  duplicate) and two deadlines (valid and preferred lifetime, 0 = for ever). `lo` has `::1/128` (permanent, never checked). A card gets its link-local address `fe80::IID/64` when the carrier comes
  (and again, checked again, whenever it comes back), and a global one for every prefix of a router advertisement that has the autonomous flag (a /64 only; at most 4 per card, so a neighbour cannot fill
  the table). The interface identifier is **EUI-64** from the MAC address: the address is predictable (a test computes it), which RFC 7217's opaque identifiers would not be, and they would only be worth
  their name with a secret that survives a reboot; temporary addresses (RFC 8981) are not made. A prefix with a valid lifetime of 0 makes none; a lifetime that an advertisement shortens is kept at
  two hours at least (RFC 4862 section 5.5.3 e). `ip -6 addr add ADDR/PLEN dev IF` (or `ifconfig IF inet6 add`, or a `static6` line of `network.conf`) adds one by hand (permanent, also checked first).
  A packet for a tentative address is accepted only if it is neighbour discovery. The scope id of a card is its index plus one; `lo` is 1 only when no card is registered before it (the drivers run
  first), which no program should depend on: `if_nametoindex` says.
  The stack listens to `ff02::1` and `ff01::1`, to the solicited-node group of each of its addresses (tentative ones too: duplicate address detection must hear the others) and to the groups
  sockets joined on the card; every one of them but `ff02::1` and the interface-local ones is reported with MLD (see "MLD" below), so a switch that filters multicast by snooping can forward
  the solicitations for the host's addresses to it.
* **Neighbour cache** (`ndp.c`): 64 entries for all cards, the states of RFC 4861 section 7.3 (INCOMPLETE, REACHABLE, STALE, DELAY, PROBE, and PERMANENT for `ip -6 neigh add`) with their timers
  (reachable time 30 s unless a router says otherwise, a solicitation every 1 s, 3 multicast probes, 5 s of delay, 3 unicast probes, a STALE entry that nobody uses goes after 10 minutes); up to 4 packets
  wait for an unresolved neighbour, and when nobody answers they are dropped and the connect or connected datagram socket that sent them gets `EHOSTUNREACH`. The table never grows: a free slot,
  else the oldest STALE entry, else (for our own traffic only) the oldest REACHABLE one; entries that only a received solicitation made are STALE, so a flood of them can only ever replace what it made
  itself, and a pending resolution is never evicted by a received packet. Advertisements in reply to solicitations are rate limited (100 a second).
* **Routes** (`ip6.c`): 32 entries, prefix lengths 0 to 128, longest prefix wins, then the lowest metric. Entries are connected (the prefix of an address, metric 256), static (`ip -6 route add`, metric
  1024 unless given) or learned from a router advertisement (the default route of a router, metric 512 / 1024 / 2048 by its preference, with its lifetime; on-link prefixes with their valid lifetime; at most 16
  learned entries). Expired entries are removed by the timer; a pulled cable removes what a router taught. A **path MTU cache** of 16 destinations (lowered by "packet too big" and never raised, 10
  minutes, never below 1280; TCP lowers its segment size and resends at once) sits beside it. The link MTU option of an advertisement (1280 up to the card's MTU) lowers the card's IPv6 MTU.
* **Source address selection** (RFC 6724 section 5, rules 1, 2, 3, 5 and 8, in that order): the destination itself if it is ours (the packet goes through `lo`); an address of the outgoing card (the weak
  host model, as in IPv4); the smaller scope that is still at least the destination's; not deprecated; the longest common prefix. A link-local or link-scope multicast destination needs a card: the scope id of the socket address,
  else the only card that is up, has a carrier and runs IPv6, else `EINVAL` (several cards: the program must say) or `ENETUNREACH` (none).
* **Receiving**: `net_rx` hands Ethernet type `0x86DD` to `ip6_input`. The walker (`ip6_walk`, pure, fuzzed) checks the header and follows at most 8 extension headers: hop-by-hop options only
  straight after the header (anywhere else: parameter problem, unrecognized next header), destination options, routing (with segments left every routing header is refused with a parameter problem pointing at
  the routing type: type 0 by RFC 5095, the others because none is implemented; with none left it is skipped), fragment, and the upper layers (ICMPv6, UDP, TCP; `No Next Header` ends the packet; anything
  else is "unrecognized next header", a parameter problem). Options are taken by the top two bits of their type (skip, discard, discard and parameter problem, the same unless the destination is
  multicast), so a pad, a router alert or a tunnel limit pass. Every malformed packet is counted (`ip6_bad` in `/proc/net/tune`, many more in `/proc/net/snmp6`) and thrown away; nothing can read past
  the buffer. A packet whose source is multicast or v4-mapped, a `::1` that came in off a wire, and what is not addressed to this host (a host, not a router) are dropped.
* **Reassembly** (RFC 8200 section 4.5): 4 queues, each at most 64 KiB of data and 64 fragments, 60 seconds from the first fragment (`ip6_reasm_ms` in `/proc/net/tune` shortens it for tests; "time
  exceeded", code 1, goes to the sender if the first fragment had arrived), at most 2 queues per source address, and when all are taken the oldest datagram loses. An exact duplicate fragment is dropped alone and
  **any other overlap discards the whole datagram** (RFC 5722); a fragment beyond the end that the last one announced does the same; a length that is no multiple of 8 (not the last) or a datagram that
  would pass 65535 bytes is a parameter problem; an atomic fragment (offset 0, no more) is an ordinary packet (RFC 6946). **Sending** fragments a datagram that does not fit the path MTU (UDP, ICMPv6;
  TCP never fragments: it follows the MTU with its MSS), 8 bytes at a time, with a random identification per datagram.
* **ICMPv6** (`icmp6.c`): echo request and reply (also for a multicast request, answered from a unicast source). The errors this host sends are the ones a host has cause to send: destination unreachable
  with code 4 (port unreachable) for a UDP datagram to a port nobody has open (TCP answers with a reset instead), parameter problem (a header or option that is wrong, an unrecognized next header, a routing
  header with segments left, a fragment that is not a multiple of 8 bytes), and time exceeded in reassembly (code 1, only if the first fragment had arrived). It does not forward, so it never says "no route" or
  "packet too big". No error is sent for an error (found by skipping the extension headers by their lengths: the packet may have been quoted because one of them was wrong), for a redirect, for a multicast
  destination (except a parameter problem about an option), or for a source that is not one host, and the errors are limited to 200 a second (RFC 4443 section 2.4 f). Echo replies are not errors
  and have a budget of their own, 1000 a second, so that a storm of malformed packets (whose errors use up the first budget) cannot silence a ping. All four kinds of error are received and handed to the socket that sent
  the quoted packet (UDP and TCP get the error; "packet too big" also lowers the path MTU and TCP resends in smaller segments). An ICMPv6 "ping" socket (`SOCK_DGRAM`, `IPPROTO_ICMPV6`) is open to any user,
  like the IPv4 one; it sends echo requests (the kernel sets the identifier and the checksum) and gets the ICMPv6 message, without the IPv6 header, for its own replies and for errors about its requests.
* **Neighbour discovery and autoconfiguration** (`ndp.c`): a message is accepted only with hop limit 255 (so it was not routed), code 0 and well-formed options (an option of length 0 discards it).
  Neighbour solicitation and advertisement with the flags (router, solicited, override); **duplicate address detection** for every address before it is used (one probe from `::` after a random delay of
  up to a second, a second to wait; a solicitation from `::` or an advertisement for the tentative address means "duplicate"; a duplicate link-local address switches IPv6 off on that card until the next
  carrier, a duplicate global one is not used; an ordinary solicitation for a tentative address is not answered); a router solicitation 0 to 1 s after the link-local address is ready, up to 3, 4 s apart,
  none once an advertisement came; **router advertisements** (the source must be link-local): hop limit, reachable and retransmit times, the default router with its lifetime (0 deletes it) and preference, the
  router's link-layer address, the MTU option, prefix information (on-link flag: a route; autonomous flag and /64: an address), and **RDNSS** (type 25): up to 3 servers with their lifetime, written into
  `/etc/resolv.conf` beside the IPv4 servers as `nameserver ADDR # RDNSS` lines (a link-local server is left out: the resolver has no scope for it; a DHCP rewrite or a `netconf` rewrite of the file is
  followed by the servers going back in, within half a minute). Redirects are not followed; the managed and other-configuration flags start the DHCPv6 client (see "DHCPv6" below).
* **The cards must let the frames through.** IPv6 neighbour discovery arrives on `33:33:xx:xx:xx:xx` multicast addresses. The e1000 driver accepted broadcast and its own address only (`RCTL.MPE`,
  multicast promiscuous, was set in the receive ladder's last variants only) and sets it in `rx_start` and in the transmit ladder's variant 7 now; the RTL8139 and RTL8168 accept multicast through
  a hash filter that is empty after a reset (QEMU's RTL8139 drops every group then) and get `MAR0..7` all ones; virtio-net negotiates no receive filter, so QEMU lets everything in. Nothing else about the
  drivers changes; the stack drops the groups it does not listen to. **Unverified on the Dell's I219** (only QEMU's cards were tried): if a round of hardware tests shows a change in how receive behaves, `RCTL_MPE`
  is the first thing to take out.
* **Sockets.** `Sock` has a `family` (what the program sees: `AF_INET` or `AF_INET6`) and a binding that matches IPv4 packets (with an address or any) and/or IPv6 packets (an address or `::`). An `AF_INET6`
  socket bound to `::` matches both (dual-stack, `IPV6_V6ONLY` off as on Linux; on, only IPv6); bound to `::ffff:a.b.c.d` it is an IPv4 socket whose addresses show mapped; bound to another address
  (one of ours that is not tentative) it is an IPv6 socket. A connection (TCP) or a connected datagram socket also carries which protocol it runs over; an IPv4 connection accepted by a dual-stack listener
  shows its peer as `::ffff:a.b.c.d`. `sendto` and `connect` choose by the destination; a v4-mapped destination of a `V6ONLY` socket is `ENETUNREACH`. `shared/netabi.h` holds `struct gsockaddr_in6` in Linux's layout
  (28 bytes), the Linux option numbers (`IPPROTO_IPV6` 41, `IPV6_UNICAST_HOPS` 16, `IPV6_V6ONLY` 26, ...) and `AF_INET6` 10, so the Linux personality uses the native handlers. Options: `IPV6_V6ONLY` (not
  after bind), `IPV6_UNICAST_HOPS`, `IPV6_TCLASS`, `IPV6_MULTICAST_HOPS` and `_LOOP` (kept), `IPV6_RECVPKTINFO`, `_RECVHOPLIMIT`, `_RECVTCLASS` (since 2026-11-30 a UDP socket's `recvmsg`
  delivers `IPV6_PKTINFO`, `IPV6_HOPLIMIT` and `IPV6_TCLASS` for them: a queued datagram keeps the destination, hop limit, traffic class and card of its packet, and `sendmsg` takes `IPV6_PKTINFO` (a source address of
  this host), `IPV6_HOPLIMIT` and `IPV6_TCLASS` for one datagram; the IPv4 side has `IP_PKTINFO`, `IP_RECVTTL`, `IP_RECVTOS` the same way; the rules are in [COMPAT](COMPAT.md), `recvmsg`),
  and some others accepted without effect (`IPV6_MTU_DISCOVER`, `_RECVERR`, `_DONTFRAG`, `_CHECKSUM`, the sticky `_PKTINFO` and `_HOPLIMIT` options, `_MULTICAST_IF`); the group memberships
  `IPV6_JOIN_GROUP`, `IPV6_LEAVE_GROUP`, `MCAST_JOIN_GROUP`, `MCAST_LEAVE_GROUP` (see "MLD"). TCP gets the pseudo-header, the IPv6 MSS (the path MTU
  minus 60 bytes of headers; 1220 when the peer names none) and the minimum MTU of 1280. UDP over IPv6 refuses a zero checksum. The 4096-socket limit, the 128 KiB rings and the UDP queue limit are shared; a UDP datagram is at most
  65527 bytes of data. A multicast datagram is let in only for a group the card listens to (a socket joined it there, see "MLD"), and then reaches every UDP socket of its port that is
  bound to `::` or to the group itself (a UDP socket may bind to a group address; it sends from an address of ours), as on Linux.
* **Names.** `getaddrinfo` asks A and AAAA (one query after the other; a family that is not configured, with `AI_ADDRCONFIG`, is not even asked for), honours `AI_ADDRCONFIG`, `AI_V4MAPPED` and `AI_ALL`, reads
  `::1 localhost` from `/etc/hosts`, understands a scope (`fe80::1%eth0`), and orders the answers by RFC 6724 section 6: the source address that a connected datagram socket picks tells whether a destination can be
  reached at all, its scope and its label; then rules 1, 2, 5, 6, 8, 9 and the order the servers gave (so an address of a global prefix beats IPv4, which beats `fec0::/10`, whose precedence is 1: QEMU's own prefix is the
  one that is tried last). `/etc/resolv.conf` may name IPv6 servers (`nameserver fec0::3`, `nameserver fec0::2#5353`; 3 at most); `nslookup` and `host` ask them over IPv6 and answer an address with its `ip6.arpa`
  name. The programs and what they do with both families are in "Names and families in the programs" below.
* **QEMU's user-mode network, as the tests see it** (observed, not documented by QEMU): the prefix is `fec0::/64` (site-local, scope `site`), the virtual router is `fe80::2` with the hardware address
  `52:56:00:00:00:02` and also answers as `fec0::2`, **which is the host: a TCP connection or UDP datagram to `fec0::2` reaches the host's own `::1`** (so the Python servers of the tests listen on `::1`);
  `fec0::3` is its name server. QEMU sends a router advertisement only in answer to a router solicitation (default router lifetime 1800 s, the prefix with the on-link and autonomous flags, an RDNSS option
  naming `fec0::3`), so a card that never asks never gets one: the card asks 0 to 1 s after its link-local address is ready. The guest's default address is `fec0::5054:ff:fe12:3456` (EUI-64 of the default
  MAC address 52:54:00:12:34:56). Things it does not do: it does not process fragmented IPv6 requests (a fragmented datagram to `fec0::2` is lost: the fragment tests use `::1` and hand-made frames),
  it answers an echo request to `ff02::1` with "no route", and a connection to a closed port of the host is not refused but times out. Nothing is sent to the real network. `-netdev user,ipv6=off`
  gives a network with no IPv6 router at all (the guest keeps only its link-local address: `net6_addrconfig_without_a_router`). The firmware (OVMF) does its own duplicate address detection and
  multicast listener reports before the kernel runs; the kernel starts from nothing and does not depend on them.
* **Limits that keep the tables bounded**: 8 addresses per card (4 from advertisements), 64 neighbours (4 queued packets each), 32 routes (16 learned), 16 path MTUs, 4 reassembly queues of at most 64 KiB and 64
  fragments, 8 extension headers per packet, 3 RDNSS servers, 200 ICMPv6 errors, 1000 echo replies and 100 neighbour advertisements a second. Every queue has a timer and every timer a limit.
* **Not done**: source-specific multicast (`MCAST_JOIN_SOURCE_GROUP`, MLDv2 source lists: every membership is "any source"), IGMP and `IP_ADD_MEMBERSHIP` for IPv4, DHCPv6 prefix delegation,
  temporary addresses, rapid commit, Confirm, Release and Reconfigure (see "DHCPv6"), redirects, temporary (RFC 8981) and opaque (RFC 7217)
  addresses, optimistic DAD, jumbograms, IPsec headers, forwarding, `SO_BINDTODEVICE`, raw IPv6 sockets, the control messages of extension headers
  (`IPV6_HOPOPTS`, `_RTHDR`, `_DSTOPTS`) and the interface choice of `ipi6_ifindex` in `sendmsg`,
  TCP selective acknowledgements (shared with IPv4), IPv6 over PPP or tunnels.

### MLD (2026-11-29, agent `net-2`)

`kernel/net/mld.c`, written from RFC 3810 (MLDv2), RFC 2710 (MLDv1), RFC 3590 (the source address) and RFC 2711 (the router alert). A switch that snoops MLD forwards a group
only to the ports whose hosts reported it; on such a network a host that never reports may stop hearing the neighbour solicitations for its own addresses (their solicited-node group).

* **What is reported**: per card, the solicited-node group of every address (the stack's own: they follow the addresses, joined in the same tick as an address appears, so the report goes
  before the duplicate address probe, RFC 4862 section 5.4.2) and every group a socket joined. Never `ff02::1`, never a group of scope 0 or 1 (RFC 3810 section 6). Up to 16 groups a card;
  a group beyond that is still heard, only not reported.
* **Messages**: every one goes out with hop limit 1, behind a hop-by-hop header with the router alert option (value 0), from the card's link-local address, or from `::` while it is still
  tentative. MLDv2 reports go to `ff02::16` with one record per group and no sources ("exclude {}": this host never filters sources). A join sends "change to exclude {}" at once and
  [Robustness Variable] - 1 more times at random intervals up to a second (2 in all by default); a leave the same number of "change to include {}". A general query is answered after a random
  delay up to its maximum response delay with one report listing every group ("is exclude {}"); a query about a group that the host listens to with a report for that group; a query about
  a group and sources is answered like one about the group (the whole state of the group: a correct answer, only more than was asked). The rules of RFC 3810 section 6.2 decide which pending
  answer a new query replaces. The querier's robustness variable and query interval are taken from its queries.
* **MLDv1**: a 24-byte query means an MLDv1 querier; the card then speaks MLDv1 for the Older Version Querier Present Timeout (robustness x query interval + query response interval, 260 s by
  default; RFC 3810 section 8): reports go to the group itself, a leave is one done message to `ff02::2`, a pending answer is suppressed when another node reports the same group (RFC 2710
  section 4). The change of mode cancels everything pending, as section 8.2.1 says.
* **Checks on what comes in**: hop limit 1 and the router alert, or the message is not MLD; a query must come from a link-local address and be 24 bytes or at least 28 plus its sources.
  Reports of other hosts (MLDv2 ones go to `ff02::16`, which a host does not listen to) and done messages are left to routers.
* **A card that comes up** (again) forgets the querier and reports every group anew; a card that goes down sends nothing.
* **Sockets**: `IPV6_JOIN_GROUP` / `IPV6_LEAVE_GROUP` (`IPV6_ADD_MEMBERSHIP` / `IPV6_DROP_MEMBERSHIP`, 20 and 21, with `struct ipv6_mreq`) and `MCAST_JOIN_GROUP` / `MCAST_LEAVE_GROUP`
  (42 and 45, `struct group_req` of 136 bytes, the group a `sockaddr_in6`) at level `IPPROTO_IPV6` on `AF_INET6` UDP sockets, in Linux's layout and numbers (so the Linux personality's
  `setsockopt`, which goes to the native one, needs nothing of its own). The interface is a scope id (`if_nametoindex`); 0 lets the route to the group choose the card for a join and means
  "on whichever card" for a leave. The answers are a real Linux's (a probe program run on WSL's kernel on 2026-11-30, every case below): not a group or a value too short `EINVAL`, no such card
  or no route for a join `ENODEV`, a second join of the same group on the same card `EADDRINUSE`, a leave of what was not joined (also on a card that does not exist) `EADDRNOTAVAIL`, a
  `group_req` whose address is not `AF_INET6` `EADDRNOTAVAIL`, `IPV6_JOIN_GROUP` on a stream socket `EPROTO` (while `MCAST_JOIN_GROUP` lets a stream join, as Linux does), an `AF_INET` socket
  `ENOPROTOOPT`, more than 128 memberships on one socket (Linux: what its option memory holds, a few hundred; here also 256 for the whole machine) `ENOMEM`. The memberships end with the socket.
  Binding to a group: a UDP socket only (a stream `EINVAL`), and a group of link scope or less only with its card in `sin6_scope_id` (`EINVAL` without), as on Linux.
* **`/proc/net/igmp6`** lists the groups of each card in Linux's format (index, card, group, users, flags, milliseconds to the next report; `ff02::1` and `ff01::1` always), **`/proc/net/mld`**
  the mode of each card, the querier's values and counters (queries, MLDv1 queries, refused messages, reports, MLDv1 reports, done messages, suppressed answers).
* **Seen on the wire** (`net2_mld_reports_on_the_wire`, QEMU's e1000, a capture): after `ifconfig eth0 up` two reports of `ff02::1:ff12:3456` from `::`, about a second apart; a socket's
  join and leave of `ff05::1:3` two "change to exclude" and two "change to include" from the link-local address; the answer to a general query with a 300 ms maximum response delay came
  within it; an injected MLDv1 query turned the next answer and a socket's join and leave into an MLDv1 report and a done message, and another listener's MLDv1 report (injected
  while our answer to a query with a 60 s delay waited) suppressed ours (`suppressed` in `/proc/net/mld`). The firmware (OVMF) sends an MLDv1 report of its own
  before the kernel runs. **Unverified on real switches and routers**: no MLD querier or snooping switch was available (QEMU's user network has neither); the queries of the tests are
  made by hand (`mldtest query`).

### DHCPv6 (2026-11-29, agent `net-2`)

`kernel/net/dhcp6.c` (the client, from `ip6_tick`) and `kernel/net/dhcp6_proto.c` (the messages, no machine needed), written from RFC 8415 and RFC 3646.

* **When**: it follows the flags of the router advertisement. Other-configuration only: an Information-request (stateless), its Reply's name servers and search list go into
  `/etc/resolv.conf` (`nameserver ADDR # DHCPv6`, `search a b # DHCPv6`; a server already in the file, from RDNSS say, is not written twice; the lines come back within half a minute after
  the IPv4 client rewrites the file), asked again after the Information Refresh Time (86400 s without one, never below 600 s). Managed: Solicit, Advertise (collected until the first
  timeout, the highest preference wins, 255 at once), Request, Reply for one IA_NA; the address goes on the card as a `/128` with its lifetimes (the prefix and whether it is on the link
  are the router advertisement's business) and passes duplicate address detection (a duplicate is declined); Renew at T1 with the server that gave it, Rebind at T2 with any (T1 and T2 of 0:
  half and four fifths of the preferred lifetime), the address goes when its valid lifetime ends and a new Solicit starts; a Reply with NoBinding to a Renew makes a Request. Neither flag,
  or no advertisement, or the card down: nothing is sent and what the client had is taken back. Retransmission as section 15 (doubling with a random tenth, capped by SOL_MAX_RT /
  INF_MAX_RT, which a server may change), the first Solicit and Information-request delayed by up to a second.
* **Identity**: a DUID-LL (type 3) of the first card's MAC address, the IAID the last four bytes of the card's MAC address: both the same after a restart.
* **`dhcp6=`** on the kernel command line: `auto` (the default), `off`, `info` (an Information-request whatever the router says), `managed` (a Solicit whatever the router says): for routers
  that do not set the flags they should, and for the tests. **`/proc/net/dhcp6`**: per card the state, the router's flags, the mode, the address with its lifetimes and T1/T2, the
  server's DUID, the name servers and search list, the counters and the last thing that happened; the kernel log says when an address or information arrived.
* **What QEMU's user network does** (libslirp, observed 2026-11-29): its router advertisement sets **neither** the managed nor the other-configuration flag, so with `dhcp6=auto` the client
  sends nothing (`net2_mld_socket_membership` checks `state off managed 0 other 0`). With `dhcp6=info` its Information-request is answered at once by a Reply **from `fec0::2`, from a
  random source port (8962 in the capture, not 547)**, holding the Client Identifier and the DNS servers option (`fec0::3`) and nothing else: **no Server Identifier** (RFC 8415 section
  16.10 says a client discards such a Reply; this client accepts it for an Information-request only, where nothing is ever sent to that server afterwards), no search list, no refresh time
  (so the default of 86400 s applies). The client therefore takes a datagram to port 546 from any source port. It does not answer a Solicit at all (no stateful service:
  `net2_dhcp6_solicit_gets_no_answer_from_qemu`), so the IA_NA half is tested two other ways: in the guest, `mldtest dhcp6` plays a server on the link (it reads the client's state and
  transaction id from `/proc/net/dhcp6` and injects the Advertise and the Replies through `/proc/net/inject_dev`: `net2_dhcp6_stateful_with_a_server_on_the_link`), and on the host
  `tests/host/test_dhcp6.py` builds every message and checks it option by option against RFC 8415 Appendix B, reads Advertises and Replies (addresses, lifetimes, status codes,
  preference, name servers, search list, refresh time, the rules that throw a part away), and parses 20000 mutated messages that end at a guard page.
* **Not done**: rapid commit, prefix delegation (IA_PD), temporary addresses (IA_TA), Confirm after a link change (a new Solicit instead), Release at shutdown, Reconfigure, authentication,
  more than one IA_NA or more than one address of it in use, relays. The stateful half has run against no real server, only against the stand-in of the test; Rebind and Decline have run
  against nothing (their messages are checked on the host).

### Names and families in the programs

Surveyed and changed on 2026-11-24 (agent `ipv6-apps`). Before: the resolver and `getaddrinfo` already asked A and AAAA, honoured `AI_ADDRCONFIG`,
sorted by RFC 6724 and read `::1` from `/etc/hosts`; `fetch`/`wget` used both families one address after the other (six seconds each); but libhttp
(`https_get`, `fetch https://`, `update pull`, the Browser), the ssh client library (`ssh`, `ssh-keyscan`, `ssh -L/-D/-R` targets) and `sntp` asked
for `AF_INET` only, libhttp refused `http://[...]/`, `ssh -6` said "IPv6 is not available", and `fetch` refused `https://[addr]/` up front.

| program | how it resolves | families now | IPv6 literals | fallback |
|---|---|---|---|---|
| resolver, `getaddrinfo` (`user/libc/src/netdb.c`) | `/etc/hosts`, cache, servers of `resolv.conf` (IPv4 or IPv6), A then AAAA | both; `AI_ADDRCONFIG`, `AI_V4MAPPED`, `AI_ALL`, `AI_NUMERICHOST`, `AI_PASSIVE`; RFC 6724 order | `::1`, `fe80::1%eth0` | - |
| `netconn` (`user/libc/src/netconn.c`, new) | `getaddrinfo` with `AI_ADDRCONFIG` (again without it when that leaves nothing) | both, interleaved by family (RFC 8305 section 4) | with or without `[...]` | next address after 250 ms, or at once when one fails; 2 s per attempt, the last ones the whole timeout |
| `fetch`, `wget` (plain http) | `netconn_tcp` | both | `http://[fec0::2]:8080/` | netconn |
| libhttp: `https_get`, `fetch https://`, `update pull`, Browser | `netconn_tcp` | both | `http://[addr]:port/` parsed (RFC 3986 3.2.2, zones as `%25`), `Host: [addr]:port`, redirects keep the brackets | netconn |
| libtls | - | - | an IPv6 literal (no brackets, as `HttpUrl.host` has it) is a host: no SNI, the certificate's 16-byte iPAddress entries are compared (2026-11-29, docs/TLS.md) | - |
| `ssh`, `ssh-keyscan`, forwarding targets (`sshc_tcp_connect`) | `getaddrinfo`, family from `AddressFamily` / `-4` / `-6` | both (`any`, the default), or one | `fec0::2`, `user@[fec0::2]`, `ssh://user@[fec0::2]:2222` | netconn |
| `ssh -L/-D/-R` listeners (`user/bin/ssh/fwdspec.c`, `forward.c`) | `inet_pton`, either family | both: no address binds `127.0.0.1` and `::1`, `*` binds `0.0.0.0` and `::` (2026-11-29) | `-L [::1]:8080:[2001:db8::1]:80`, `-D [::1]:1080`, `-R 9001:[::1]:80`; SOCKS5 IPv6 addresses | of a pair, the IPv6 listener may be missing on a machine without IPv6; any other bind failure fails the forwarding |
| `sntp`, `ntpdate` | `getaddrinfo` (UDP) with `AI_ADDRCONFIG` | both | `fec0::2`, `[fec0::2]` | the three tries go to the first three interleaved addresses in turn |
| `ping`, `ping6`, `nslookup`, `host`, `nc` | as before (already dual-stack, see "Using it") | both | yes | `ping` uses IPv6 when there is no A record |

What "fallback" costs: on the host (`tests/host/test_netaddr.py`, Linux loopback with an IPv6 port whose SYNs are dropped) the IPv4 address won after
250 ms; in QEMU (`net6apps_names_literals_fallback`: the first address an on-link `2001:db8::99` that nobody answers for) `fetch` and `https_get` must
finish within 3 s of the guest's clock. A refused IPv6 address (RST) costs nothing: the next attempt starts at once.
Not done: NAT64, remembering which family worked.

**A and AAAA in parallel (2026-11-29, agent `net-polish`).** `getaddrinfo` with an open family sends both questions at the same moment over one
socket (`user/libc/src/dnspair.c`, RFC 8305 section 3) and returns as soon as connecting can start: an AAAA answer with addresses ends the wait at
once; an A answer with addresses is followed by a "resolution delay" of 50 ms for the AAAA answer; NXDOMAIN ends it at once; an answer without
addresses waits for the other one up to the resolver's timeout. A question that is still open after the timeout is sent once more, as before.
Measured on the host (`tests/host/test_dnspair.py`, a name server in the test that drops one kind of question): AAAA never answered: the lookup
returns after 50 to 60 ms (it was the whole timeout twice: 6 s with the default 3 s); A never answered and AAAA at once: a few milliseconds; both
answered: one round trip and the two questions leave within 50 ms of each other. What it costs: the family that stayed silent is missing from that
answer (and from the cache entry, for at most the record's TTL and 300 s), so a late AAAA answer is not used for this connection (RFC 8305 would
add it to the list while connecting: not done). `AF_INET`-only and `AF_INET6`-only lookups ask one question as before.

## The cards

| Driver | Chips | State |
|--------|-------|-------|
| `virtio_net.c` | virtio-net, legacy (I/O port) and modern (PCI capabilities) | tested in QEMU, both transports |
| `e1000.c` | Intel 82540EM and relatives (QEMU `-device e1000`) | tested in QEMU |
| `e1000.c` | Intel 82574L (QEMU `-device e1000e`) | tested in QEMU |
| `e1000.c` | I217, I218, I219 (the Dell target's I219-LM5 `8086:15e3`, device ids 0x15B7..0x15E3 and the earlier PCH ids) | **run on the Dell once**: link and receive work, transmit hangs (see "The first contact with the Dell's I219-LM5" below); the code path is also exercised on QEMU's 82574L with `e1000.pch` on the kernel command line |
| `rtl8139.c` | Realtek RTL8139 (QEMU `-device rtl8139`) | tested in QEMU |
| `r8169.c` | Realtek RTL8168 / RTL8111 / RTL8169 (ids 0x8168, 0x8169, 0x8167, 0x8161) | **never run**: QEMU has no such device |

Every driver calls `pci_enable(dev, PCI_CMD_MEM | PCI_CMD_MASTER)` (plus I/O where it uses ports) first, because `pci_init()`
clears bus mastering of network devices. Each one registers a `NetDev` and follows the same rules: bounded waits, one log line and
hands off if anything looks wrong, link changes noticed by polling.

### What could not be verified on the real PC (Dell OptiPlex, Intel I219-LM)

The I219 driver was written from Linux's e1000e as remembered, without the hardware or its datasheet at hand, and QEMU's
82574L is not a PCH part. Specifically **unverified**:

1. The register offsets and bit values of the management-engine handshake (`H2ME` 0x5B50, `FWSM` 0x5B54, ULP bits) and of the
   software semaphore (`EXTCNF_CTRL.SWFLAG`), and MDIC/PHY addressing (PHY address 1, page select register 31). In QEMU the
   ME is absent (`FWSM` reads 0) and the PHY does not answer MDIC, so only the "nothing there" branches ran.
2. That skipping the global reset is right: the driver relies on the firmware having left the PHY and link working
   (UEFI network boot disabled or not), and programs the rings, `RXDCTL/TXDCTL`, `RFCTL`, `MRQC` explicitly instead. If the PHY
   is powered down, the driver clears `BMCR.PDOWN`; if the ME keeps it in ULP mode with no ME answer, nothing helps.
3. The SPT/KBL transmit errata bits (`IOSFPC`, `TARC0`) and the transmit-queue watchdog that restarts a stuck queue.
4. Autonegotiation time: link-up is polled every millisecond-tick and DHCP starts when `STATUS.LU` first reads 1, so a card
   that needs several seconds simply shows up later (the log says `link up, N Mb/s`); an unplugged cable costs nothing
   (no waits anywhere), and re-plugging restarts DHCP. DHCP itself retries in the background (DISCOVER at 1, 2, 4, 8, 8, 8 s, then
   a minute's pause, then again).
5. The RTL8168 driver (above) has the same status as the PCH path, only more so: nothing about it has run.
6. IPv6 (2026-11-17) has run only on QEMU's cards. For neighbour discovery the e1000 driver now always sets multicast promiscuous (`RCTL.MPE`) and the RTL8139 and RTL8168 drivers fill their
   multicast hash filter (`MAR0..7` all ones); nothing is known about how the Dell's I219 or a real router and switch (MLD snooping, router advertisement intervals) treat them (since
   2026-11-29 the host sends MLD reports for its groups, see "MLD", which is what a snooping switch needs; no snooping switch has seen them yet). If receive
   behaves differently after this change, `RCTL_MPE` in `rx_start` is the first thing to take out. See "IPv6" above.

If a first boot shows `[Yukari] ... did not answer sensibly; leaving it alone`, the card is left untouched and the rest of the
system is unaffected; `cat /proc/pci` lists the device and who claimed it.

### The first contact with the Dell's I219-LM5 (2026-10-24)

Device `8086:15e3` (Sunrise Point / Kaby Lake, "SPT" in Linux's e1000e), cable plugged in after the boot. What `ifconfig` showed: `eth0` UP,RUNNING, a link,
**receive worked** (32 frames, 20 of them dropped by the stack) and **every transmitted frame failed** (6 sent, 6 transmit errors, no DHCP address): the card
never completed a transmit descriptor. Receive writes to memory, transmit reads from it and from the descriptor ring, which points at a card whose DMA read
side (or the state the firmware left it in) is what is wrong. Everything below was added so that one more boot with the cable in answers the question:

* **Always on (probe, every reset, every link-up)**, taken from Linux: the second transmit queue is set up like the first (`TXDCTL(1)`, `TARC(1)`), the
  K1-off workaround of the SPT parts (`PCIEANACFG` bit 31 copied to `FEXTNVM6` bit 31: with K1 on at 1 Gb/s the MAC can miss DMA completions, which looks
  exactly like this), and `FEXTNVM11` "disable MULR fix".
* **A ladder of eight ways to start the transmit unit**, one per hang (the watchdog moves on after two seconds without progress while the link is up), the log
  names each (`[Yukari] eth0: transmit variant N: ...`): 0 plain restart, 1 transmit unit off and idle first, 2 MAC reset, 3 no errata bits, 4 descriptor
  ring flush (Linux's `e1000_flush_desc_rings`) then MAC reset, 5 MAC and PHY reset, 6 D3hot/D0 cycle then MAC reset, 7 receive stopped and transmit started
  first. `transmit works with variant N` says which one finally moved the ring. `e1000.txvar=N` starts at a variant, `e1000.txstall=N` pretends a hang
  until variant N (tests).
* **Register dumps**: `as the firmware left it` at probe (before this driver wrote anything), `stuck` with the power, link, second-queue and descriptor
  registers at each hang (`GPTC`/`TPT` count frames that really left the card; `TDH` where the transmit unit stopped; `pciE4` bit 8 is "descriptor rings
  must be flushed"; `LNKCTL`/`PMCSR` the PCIe and power state), and `after` once a variant has been applied.

`dmesg | grep -i -E 'yukari|eth0'` shows all of it; a photograph of that is what the next step needs.

#### What the first run on the Dell showed (2026-10-24, `first-look.txt`)

All eight variants, three rounds, 24 restarts, none made the card transmit: **TDH stayed 0, GPTC and TPT stayed 0, no descriptor ever got its done bit**, while receive kept
working (GPRC counted a few frames a second, the stack saw 33 frames in 90 s). The link was 1000 Mb/s full duplex, the ME was alive (`FWSM e001c25c`, bit 15), no ring flush was
asked for (`pciE4` 0), the card has no PCIe capability (an integrated function: no ASPM to switch), and the registers read back exactly what the driver wrote. After a PHY reset or
a D3 cycle the link came back at **10 Mb/s**, which says the PHY's advertisement was reset to something narrow. Two oddities in the dump:

* `RDH 0 RDT 255` in every dump although receive worked: the tail writes of `e_poll` do not seem to land, or these registers do not read back what is real on this part.
* The firmware had **TCTL.MULR (bit 28) and bit 29 set** (`TCTL 3003f0f8`); this driver wrote `TCTL = EN|PSP|CT|COLD` and so cleared both, and cleared them again after every MAC
  reset (whose default has MULR set: `TARC1` bit 28 follows it). Linux changes only the collision threshold and the pad bit.

The second round (this is what `touhou-os-look2` and later images contain):

* Every `TCTL` access is read-modify-write now (`tctl_set`, `tctl_off`); `TIPG` and `PBA` are left as the firmware or the reset made them (they were written before); `STATUS.PHYRA` is
  cleared after resets (Linux does).
* **The PCIm-to-PCI arbiter guard** of Linux's `__ew32_prepare()`: with the ME alive every register write first waits (at most 100 ms) until `FWSM` bit 24 says the arbiter is free,
  and every tail write (TDT, RDT) is read back and repeated if it did not hold (`"RDT did not hold: wrote N, reads M (the ME interfered)"` in the log, first six times).
* Four more variants: 8 the transmit registers exactly as the firmware had them (saved at probe), 9 the Linux reset path (MAC+PHY reset, `PBA` 26 KB, `EXTCNF` PHY-config gate
  cleared, transmitter switched on 1.5 s later), 10 the LANPHYPC pin toggled (the PHY power-cycled) then a MAC reset, 11 a plain `TXDCTL`. Twelve variants, two rounds.
* Rings and buffers are taken from below 4 GiB when the allocator has such memory, and their addresses are logged.
* The dumps grew: TIPG, MANC, FEXTNVM3/4, software view of the rings, arbiter waits, and the **PHY's registers** (BMCR, BMSR, ANAR, ANLPAR, GBCR, GBSR, extended status) and the Kumeran K1 config.
* **`netdiag`** (loader, `boot/netdiag.c`): with `netdiag` on the command line the loader drives the card with the *firmware's* network driver (SNP) for a few seconds: initialises it,
  sends a DHCP DISCOVER, waits for the OFFER, dumps the card's registers and the firmware's first transmit descriptors before and after, shuts the adapter down, and hands the text to
  the kernel (`BootInfo.report_*`), which logs it with a `[Hakurei]` tag. If the firmware's driver can send, those registers are what a working card looks like. It needs the BIOS setting
  "Enable UEFI Network Stack" (Dell); without it the report says there is no SNP.

#### What the second and third runs showed (2026-10-24, `look2` and `look3`)

* **The firmware's driver works, with every frame.** `netdiag` sends a DHCP DISCOVER in three shapes (the plain one, one with the UDP checksum filled in, one exactly like the kernel's own
  client sends it: client id, host name, six parameters, a nonzero IP id) and the router (192.168.1.1) answers all three with an OFFER of 192.168.1.185 (lease 172800 s, mask /24,
  router 192.168.1.1, DNS 203.0.113.53). So the cable, the router and the contents of the frames are not the problem.
* **Transmit works in the OS driver** since the second round: five or six DISCOVERs left the card, `GPTC` matched, `TDH` followed the ring, no transmit error, variant 0 was enough.
* **Receive is the problem.** In `look2` the OS saw 45 frames (24 dropped by the stack, 4 with error bits, no OFFER processed). In `look3` it saw **none**: the card's own
  counters said otherwise (`GPRC` 9, 23, 48 after 3, 8 and 20 s, mostly broadcast and multicast), with `CRC`, `align`, `symbol`, `rxerr`, `missed` and `no-buffer` all zero. Frames were
  accepted by the MAC and nothing reached the ring, nor was any lost for lack of room. `RDH` read 0 throughout, but it did in the very first run too, when receive worked: that register
  is no evidence on this part. The same receive code worked in `look2`, so what decides is state the code does not see: the card's idea of its ring, or the caches.
* A plausible reading: the firmware's driver leaves the receive queue **enabled** (`RXDCTL` 02010000) and the OS driver wrote new ring registers into a queue that stayed enabled, whereas the
  transmit queue (whose enable bit the firmware leaves off) is switched on by the OS driver, an edge, after its ring is programmed. Igb, ixgbe and i40e switch a queue off, wait for the bit
  to read 0, program the ring and switch it on again. The other candidate is the CPU's cache: if the card writes descriptors without snooping (GCR bits 0 to 5) a line still held by the CPU hides
  the write, and which lines get evicted depends on the ring's address (it was `0xb9b28000` in `look2` and `0xacbe8000` in `look3`).

Round 4 (`look4`) does not choose between the explanations; it tries them one after the other and records the evidence:

* **The receive unit is started by `rx_start()`** in one of twelve ways (the *receive ladder*, `g_rxvar`; this is the order of round 5, the first round-4 order is in the git history): 0 the start at probe (after the MAC reset of round 5) cycles the queue (off, wait,
  ring registers, on, wait) and uses the other receive registers (`RDTR`, `RADV`, `RFCTL`, `RXCSUM`, the thresholds in `RXDCTL`) as the firmware's driver had them (saved at probe); 1 a MAC reset, then the same with this driver's own
  thresholds; 2 the descriptor rings flushed the way Linux does it, then a MAC reset; 3 the queue cycled, own thresholds; 4 the receiver switched on before the ring is programmed; 5 the queue switched on last, after the tail pointer;
  6 how the earlier images did it (queue left enabled); 7 promiscuous; 8 management traffic passed to the host as well (`MANC2H`), in case the ME is keeping the frames; 9 D3hot and back, then a MAC reset; 10 a MAC and PHY reset;
  11 the PHY's power cycled (LANPHYPC toggle), then a MAC reset. The resets are the transmit ladder's variants 2, 4, 6, 5 and 10.
* **A receive watchdog** (`rx_watchdog`): with the link up, the card counting good frames and no receive descriptor ever completed (in round 5: no frame with contents), it takes the next step (3.5 s after link-up if the card has
  counted three frames, else 7 s; 5 s per step after that). The reset steps are taken only if the card has counted frames (a quiet network is not a dead card). The log says
  `no frame has reached memory for N s although the card counted M good frames`, then `receive step N: ...`, and finally `receive works with step N (...)`, at which point DHCP is started again at once.
  Only the PCH parts are watched (and a QEMU card with the test hook `e1000.rxstall=N`, which leaves the receive ring without descriptors until step N).
* **Caches**: the receive ring is written back and dropped (`clflush`) before the card owns it, a descriptor's line is dropped before the driver reads it and again after it is released, and the packet's
  buffer lines are dropped before the copy; the GCR no-snoop bits are cleared if the firmware left any set (and the log says so).
* **Evidence**: at +3 s, and again at each step that fails, `receive side:` lines give `RXDCTL`/`RCTL`/`RDBAL`/`RDLEN`/`RDH`/`RDT`/`RDTR`/`RADV`/`RFCTL`/`RXCSUM`, the **receive FIFO** pointers and packet count
  (`RDFPC`: frames the MAC has taken in that the DMA has not moved), the manageability filters (`MANC`, `MANC2H`, `MDEF0-3`: would the ME be keeping frames?), `FWSM`, `LTRV`, the interrupt causes seen, how many
  of the 256 descriptors say done, how many of the first 32 buffers hold data (a frame DMA'd without its descriptor being written back), and whether the **firmware's old ring** (a copy was taken at probe) has
  changed (a card still writing where the firmware's driver had it).
* **A register map to diff**: `regs OFFSET: ...` lines (`g_regmap` in `kernel/drivers/e1000.c`, the same table in `boot/netdiag.c`) with some 140 registers that do not clear when read: the loader prints it before the firmware's driver starts
  and again **while the firmware's driver is receiving frames**; the kernel prints it as the firmware left it, 3 s after link-up, and when the ladder is used up. Lay the firmware's working state next to the kernel's
  and every register where they differ, other than the pointers and counters, is a candidate.

How to read the next `TOUHOU.LOG`: `receive works with step N` (and the lease after it) says which way works; if no step does, the last `receive side:` / `ring:` / `old receive ring` lines say where the frames are
(FIFO packet count above 0: stuck in the card; buffers holding data without a done descriptor: written but not announced; the old ring changed: the card never switched to the new ring; nothing at all: the ME has them).

#### What the fourth run showed (2026-10-24, `look4`): the card had never let go of the firmware's rings

With the queue cycled (step 0) the receive descriptors started to complete (418 frames in three minutes, lengths and flags right: 359 bytes is a DHCP reply, status `73` is done, end of packet and the
checksum-valid bits that the firmware's `RXCSUM` 0x300 asks for), but **every buffer held zeros** (`0 of the first 32 buffers hold data`; all 100 traced frames read `000000000000 < 000000000000`), so the stack threw every frame away
("for another station") and DHCP never got its OFFER. The card also **rewrote the address field of the descriptors it wrote back**: slot 0 read `c5cbbc80` after the first lap and `c5cbc480` after the second. The firmware's driver had
its receive ring at `c5ca1000` (64 descriptors), its transmit ring at `c5ca1400` and its 2 KiB buffers from `c5ca1480` on; `c5ca1480 + 53 * 0x800 = c5cbbc80`, and 53 was the head index it left (`RDH 53` at probe). So **the card went on fetching descriptors
from the firmware's ring and writing the frames into the firmware's buffers**; only the write-back and the head pointer followed the registers this driver wrote. The same was true of the earlier runs: in `look2` the 24 "dropped" frames were these
blank frames, in `look3` the write-backs went to a place nobody looked at. The ladder of round 4 did not notice, because it counted completed descriptors; and the frames were landing in memory the kernel had already reclaimed (nothing visible broke in
three minutes; it is not a state to leave a machine in).

Round 5 (`look5`):

* **A clean slate**: on the PCH parts the MAC is reset before the rings are programmed (`e1000.noreset` leaves it out), after the descriptor-ring flush if the card asks for one (`pciE4` bit 8), exactly what every OS driver does at load; the station address is put back if
  the reset reloaded something else, and the transmit registers the firmware had tuned (`TIPG`, `TARC0/1`, `TXDCTL1`, `TCTL` without its enable bit) are written back, because transmit is known to work with them. If the link has not come back 12 s later, the PHY is power-cycled once.
* **A frame counts only with contents** (the Ethernet header is not all zeros): `blank` frames are counted and thrown away, and the ladder's success is a frame with contents. `e1000.rxgarbage=N` pretends blank frames until step N (tests).
* **The ladder starts with the cure**: step 1 MAC reset, step 2 ring flush and MAC reset, then the cheap variations (queue order, promiscuous, `MANC2H`), and the steps that touch the PHY or the power state last.
* **The loader switches the receiver and transmitter of the Intel Ethernet controllers off just before it leaves boot services** (`nic_quiesce`, always, not only with `netdiag`), so that a firmware driver that is still initialised cannot go on writing into memory the kernel reuses.
* The log says whether the queue-enable bit really cleared when the queue was switched off, how many buffers hold data (all 256 are looked at), and the firmware's old ring is mapped for the "did the card write there" check even where the kernel's direct map does not cover it.

## Tests

`python tests/run_all.py net` (everything below; the IPv6 ones alone: `net6_`). Tests that type into the serial shell use `text` on the command line. The checks of the pure half of the IPv6 code (address text, prefix arithmetic, the extension header
walker, option parsers, the reassembly queue, the library's `inet_pton`/`inet_ntop`) need no machine: `python tools/hosttest.py discover -s tests/host -p "test_net6.py"` builds them with gcc and compares them with Python's `ipaddress` and `struct` and with glibc.
The "internet" of the QEMU tests is a set of Python servers on the host's loopback, which user-mode networking maps to 10.0.2.2.

| Test | What it proves |
|------|----------------|
| `net_loopback` | in-guest `nettest`, no NIC: UDP incl. a 6000-byte fragmented datagram and ICMP port-unreachable refusal, TCP echo, a 5 MiB transfer with checksum between two processes, refused connections, non-blocking connect/accept with `poll`, orderly and abortive close (EPIPE, ECONNRESET), half-close, 24 simultaneous connections, socket options and timeouts, ping through an ICMP socket, a listen backlog of 2 holding back 5 connects, UDP broadcast with `SO_BROADCAST`, a 700 KB transfer to a reader that sleeps (the window closes and reopens); afterwards no packet buffer may be left over |
| `net_robust` | 3000 malformed frames through `/proc/net/inject` (truncated headers, bad checksums, absurd lengths, odd fragments, bogus TCP options and flags): the counters show they were rejected and the stack still works |
| `net_loss` | a 400 KB TCP transfer over a loopback that drops 5%, duplicates 3% and reorders 5% of the frames arrives intact |
| `net_names_local` | no NIC: `/etc/hosts` through `getaddrinfo`, `ifconfig`/`ip`/`route`/`netstat` on `lo`, the `/proc/net` listing, `nc` listening and connecting over TCP and UDP |
| `net_nic_virtio`, `_virtio_modern`, `_e1000`, `_e1000e`, `_rtl8139`, `_e1000e_pch` | each card: found, DHCP lease with gateway and DNS, the gateway answers ping, ARP and `/proc/net/dev` fill in |
| `net_e1000e_transmit_variants`, `net_e1000e_receive_ladder` | the PCH code path on QEMU's 82574L: every way of starting the transmit unit works and `e1000.txstall=N` walks the transmit ladder; `e1000.rxstall=N` leaves the receive ring empty until step N of the receive ladder, the watchdog takes the steps (with `rxstall=8` it resets the card on the way, steps 7 and 8) and the lease arrives |
| `net_nicdebug_trace` | `nicdebug`: the first frames in both directions are traced, the counter lines and the `receive side:` / register-map lines appear, a card that receives never walks the receive ladder |
| `net_tcp_host` | `nc` to a Python echo server on the host through 10.0.2.2, half-close included; a refused port; an unanswered ARP (10.0.2.77) ends in "No route to host" after about three seconds |
| `net_fetch_host` | `fetch`/`wget` against a Python HTTP server: redirects, chunked body, 200 KB with an md5 check, a 404 |
| `net_httpd_hostfwd` | the guest's `httpd` answers requests that enter through QEMU's `hostfwd` |
| `net_first_connection_that_speaks_first_is_not_delayed` | the first connection to a fresh guest's sshd from a client that writes at once gets the banner within 3 s; the capture of it (`TOUHOU_PCAP`) holds one ARP question for the gateway and no segment of the server twice ([the first-connection stall](#the-first-connection-stall)) |
| `net_dns_host` | `nslookup`/`host` (A, CNAME, MX, TXT, NS, PTR, NXDOMAIN), the search list, and getaddrinfo through a CNAME for `ping` and `fetch`, against a Python DNS responder |
| `net_sntp_host` | `sntp`/`ntpdate` against a Python NTP responder two hours ahead: offset measured, clock stepped by root, refused for others |
| `net_link_e1000`, `_virtio`, `_rtl8139` | QEMU's `set_link` pulls and re-plugs the cable: the link goes down without hanging anything, plugging in again brings a new DHCP lease and a working network |
| `net_ifconfig_set` | root changes address, mask, MTU, routes and neighbours with `ifconfig`, `ip` and `route` |
| `net_static_config_at_boot`, `net_dhcp_waits_for_netconf_then_asks`, `net_dhcp_hold_ends_at_the_limit_without_netconf`, `net_dhcp_asks_at_once_when_there_is_no_init`, `net_dhcp_wait_can_be_turned_off` | a static line in the kept `network.conf` gives the card its address before the first session and no lease ever shows; the DHCP client waits for init (the log says `DHCP waits until netconf has run`, then `DHCP may ask now: init has run netconf`) and then the card without a line gets its lease; with a pid 1 that never says so (`init=/bin/cat`, `netconf.wait=4`) the wait ends at its limit; with the kernel shell instead of init it ends at once; `netconf.wait=0` turns it off |
| `net6_loopback` | in-guest `nettest6`, no NIC: UDP over `::1` (fragments up to 65527 bytes), TCP echo, a 2 MiB transfer, refused connections, half-close and reset, the dual-stack socket (v4-mapped peers, `IPV6_V6ONLY`), v4-mapped destinations, options and address errors, an ICMPv6 ping socket; afterwards no packet buffer may be left over |
| `net6_loopback_tools` | no NIC: `::1` is an address of `lo` (`ifconfig`, `ip`, `/proc/net/if_inet6`, `ipv6_route`), `localhost` is in `/etc/hosts` for both families, `ping6` and `ping -6`, `nc -6` and `httpd -6` listen on `::` (tcp6 in `/proc/net` and `netstat`), `fetch` speaks to `http://[::1]:PORT/` |
| `net6_robust`, `net6_loss` | the IPv6 twins of `net_robust` and `net_loss`: 3000 malformed packets (truncated headers, bad lengths, odd extension header chains, fragments, ICMPv6 of every type, wrong checksums), counted and thrown away without a leaked buffer; a 300 KB TCP transfer over a loopback that drops, duplicates and reorders arrives intact, and fragmented datagrams arrive whole or not at all |
| `net6_nic_virtio`, `_e1000`, `_e1000e`, `_rtl8139`, `_e1000e_pch` | each card with QEMU's router: link-local address with duplicate address detection, the global address, default route and RDNSS server from the router advertisement, `ping6` of the router (link-local and global), the neighbour cache, a router's error message; the card lets neighbour discovery's multicast through |
| `net6_host_tcp_udp_http` | TCP, UDP and HTTP through the card to Python servers on the host's `::1`, which the guest reaches as `fec0::2`: `nc` echoes, a 200 KB download with a checksum, redirects and a 404 through `fetch` and `wget` |
| `net6_dns_host` | a Python DNS responder reached over IPv6: `nslookup` and `host` for AAAA, PTR under `ip6.arpa`, a CNAME to a name with only an AAAA record, `ping6` and `fetch` by such a name, `getaddrinfo`'s order by RFC 6724, `AI_V4MAPPED` and `AI_ALL`, and `fetch` going on to the third address when the first two fail |
| `net6apps_names_literals_fallback` (`tests/case_net6_apps.py`) | Python servers on both loopbacks that say which family reached them: `https_get` (libhttp) to `http://[fec0::2]:P/` (`Host: [fec0::2]:P`) and to a name with only an AAAA record; a name with both families goes to IPv4 while the only IPv6 address is site-local; with `2001:db8::5/64` added, a name whose AAAA address nobody answers falls back to IPv4 within 3 s in `fetch` and `https_get`; `sntp` to `fec0::2` and `[fec0::2]`; `ssh -6` and `ssh user@[fec0::2]` reach a host port over IPv6. The pure parts: `python tools/hosttest.py discover -s tests/host -p test_netaddr.py` (interleaving, staggered attempts over real sockets, URL literals) |
| `net6_addrconfig_without_a_router` | QEMU with `ipv6=off`: only the link-local address, `AI_ADDRCONFIG` leaves AAAA records out (they are not even asked for), and without the flag an address with no route sorts after the IPv4 one |
| `net6_reassembly_and_headers` | fragments made by hand: in order, backwards, repeated, overlapping (the whole datagram is thrown away), atomic, no multiple of 8, beyond 65535, more than 64, ten datagrams for four queues, the timeout with "time exceeded"; extension headers: options by the top two bits, router alert, routing header type 0 and the others, a hop-by-hop header in the wrong place, an unknown protocol, nine headers in a row; parameter problems checked by code and pointer |
| `net6_neighbour_discovery_robust` | duplicate address detection by hand (the address becomes a duplicate when another node answers or probes for it), 4000 solicitations from forged addresses (the cache holds at 64, the advertisements are rate limited), 3000 broken neighbour discovery messages, 2500 wild router advertisements (the tables stay bounded), a "packet too big" that lowers the fragment size and is never raised again |
| `net6_static_config_and_link` | `ip`, `ifconfig` and `route` set IPv6 addresses (checked first), routes and neighbours and show them in Linux's forms; a pulled cable removes what the router taught but not what was set by hand, which is checked again when the cable returns |
| `net6_static6_in_network_conf` | a `static6` line in the kept `network.conf`: `netconf` gives the card the address and the default route before the first session, DHCP still gives the IPv4 lease (a `static6` line holds nothing back), the address passes duplicate address detection, the router's advertisement does not turn the static route into one that expires, `ping6` works from it, `netconf -n` says what a line would do, a second run changes nothing, and the file's checks refuse each wrong form (no prefix, `::`, `::1`, multicast, link-local, a gateway that is neither link-local nor inside the prefix, two lines for one card, ...) |
| `linux_net_sockets_match_linux`, `linux_net_events_match_linux`, `linux_net_talks_to_the_host` | static glibc programs under the Linux personality: TCP, UDP and UNIX sockets (streams, datagrams, descriptors in messages), the errors, `poll`/`select`/`epoll`/`eventfd`/`timerfd`, ten TCP clients served by one thread, and a program that talks to Python servers on the host through 10.0.2.2 (TCP, UDP, a hand-made DNS query); the first two are compared line by line with the same programs on a real Linux (`tools/linux-oracle.py`) |
| `net2_mld_reports_on_the_wire` (`tests/case_net2.py`) | a packet capture of a guest on QEMU's e1000: every MLD message the guest sends is well formed (hop-by-hop header with the router alert, hop limit 1, link-local or `::` source, the Ethernet group address, the checksum, the records, never `ff02::1`); a card that comes up reports its solicited-node group twice; a socket's join and leave send two "change to exclude {}" and two "change to include {}"; a general query (made in the guest by `mldtest query` and injected through `/proc/net/inject_dev`) is answered with one report after the delay, a query about the solicited-node group with one record, a query about another group, one with hop limit 64 and one without the router alert get nothing; an MLDv1 query turns the answers and a join and leave into MLDv1 reports and a done message, and another listener's MLDv1 report suppresses a pending answer |
| `net2_mld_socket_membership` | `mldtest sockopts` and `mldtest deliver` in the guest: the errors of the membership options, a datagram to a group (injected as if a sender on the link had sent it) reaches the port's sockets once one joined, never before and never after the leave or the close, a socket bound to the group gets it too, a group nobody joined stays out; `/proc/net/igmp6`; DHCPv6 stays off under QEMU's router |
| `net2_dhcp6_information_from_qemu` | with `dhcp6=info`, an Information-request (captured and checked option by option) that QEMU's user network answers; the Reply's name server is used and not written into `resolv.conf` twice |
| `followups_resolv_conf_never_through_a_link` (`tests/case_followups.py`) | root puts a symbolic link at `/etc/resolv.conf`; a new DHCP lease and then RDNSS's half-minute rewrite replace it with a file of their own (`nameserver 10.0.2.3` and `fec0::3 # RDNSS`), the file it named is neither written nor read, and Yukari says what was replaced |
| `net2_dhcp6_solicit_gets_no_answer_from_qemu` | with `dhcp6=managed` the client solicits and retransmits; QEMU never answers and no address appears |
| `net2_dhcp6_stateful_with_a_server_on_the_link` | `mldtest dhcp6` plays the server: an Advertise with preference 255 is taken at once, the Reply's address becomes a usable `/128` with its lifetimes, the name server and search list reach `resolv.conf`, at T1 the client renews and a Reply with longer lifetimes keeps it, a Reply with a valid lifetime of 0 takes it away and the client solicits again. The messages themselves: `python tools/hosttest.py discover -s tests/host -p test_dhcp6.py` |
| `linux_net6_matches_linux` | the static glibc program `tests/linux/src/net_tcp6.c`: `AF_INET6` TCP and UDP over `::1`, the dual-stack socket, v4-mapped addresses, `IPV6_V6ONLY`, scope ids, the errors; compared line by line with a real Linux (`tests/linux/golden/net_tcp6.txt`) |

The guest clock can run several times slower than wall time, so no test sleeps and then expects an effect: they wait for
output with generous timeouts or retry.

## The first-connection stall

**The symptom (2026-11-18).** In a fresh QEMU guest the first connection to the sshd from a client that *speaks first* (every ssh client writes its version line at once) got the
server's banner only after 11 to 14 seconds; a client that stayed silent until the banner came did not see it, later connections were fast, and so was a first connection
made half a minute after the boot. `UpdateGuest` (tests/case_update.py) logged in once with a long limit to hide it. QEMU's user-mode network was the suspect.

**The cause was ours: the ARP entry for the gateway was forgotten the moment it was learned.** `net_poll_once()` read the clock, *then* let the card's driver hand over the
received frames, then ran the tick functions with the clock value from before. Handling an ARP answer stamps the entry with `net_now()`; when the millisecond turned during
the poll (the usual case the first time through this code under an emulator: nothing is translated yet), the stamp was one millisecond *newer* than the tick's `now`, and
`arp_tick()`'s unsigned `now - e->updated > 300000` (the five-minute expiry) was 2^64-1 > 300000: entry gone. The next segment had to ask again. While that second question
was out, segments waited in the entry's queue, which held **two** and dropped the oldest. A silent client makes the server send one segment (the banner) and wait: no loss.
A client that speaks first lets the sshd run straight through: banner, the ACK of the client's line, the KEXINIT: three segments, and the banner fell out of the queue. The
peer then saw data beyond a hole, and the banner only arrived with the retransmission timer.

**The evidence** (2026-11-24, `tools/net-stall-probe.py`, three boots before and four after; the frames of the second speak-first boot before the fix, `tools/pcapdump.py FILE --tcp 22`,
seconds since the first frame; 10.0.2.2 is QEMU, 10.0.2.15 the guest):

```
 3.544495  10.0.2.2:10096 > 10.0.2.15:22 [S]                      the client's SYN
 3.549329  ARP who-has 10.0.2.2 tell 10.0.2.15                    the SYN+ACK needs the gateway's address: first question
 3.549367  ARP 10.0.2.2 is-at 52:55:0a:00:02:02                   answered in 38 microseconds
 3.549660  10.0.2.15:22 > 10.0.2.2:10096 [S.]                     the queued SYN+ACK leaves
 3.549691  10.0.2.2 > 10.0.2.15 [.] ack=1                         handshake done
 3.549780  10.0.2.2 > 10.0.2.15 [.P] seq=1 len=15                 the client's line, right behind
 3.554077  ARP who-has 10.0.2.2 tell 10.0.2.15                    SECOND question, 5 ms after the first answer: the entry is gone
 3.554100  ARP 10.0.2.2 is-at 52:55:0a:00:02:02
 3.557977  10.0.2.15:22 > 10.0.2.2 [.] seq=21 ack=16              the ACK of the client's line: already numbered AFTER the banner (seq 1..20), which never left
 3.558013  10.0.2.15:22 > 10.0.2.2 [.P] seq=21 len=256            the KEXINIT; the two-packet queue dropped the banner when this was queued
 3.558018  10.0.2.2 > 10.0.2.15 [.] ack=1                         QEMU: "I am still waiting for byte 1"
 5.081244  10.0.2.15:22 > 10.0.2.2 [.P] seq=1 len=276             the retransmission timer, 1.5 s later: banner and KEXINIT together
```

Every capture before the fix (4 of 4, silent clients too) has the two questions; after it every capture has one (4 of 4) and no retransmission. Measured from `connect()` to the
banner: speak-first 0.00 s and **1.54 s** before (two boots), 0.00, 0.00, 0.01 s after; silent 0.00 and 0.01 s before. The 11 to 14 seconds of 2026-11-18 were **not** reproduced
on 2026-11-24 (the PC was faster that day: a guest listened 5 s after QEMU started): what was seen is one retransmission timeout. That evening the guests ran 2 to 6 times slower,
which makes the millisecond turn in more polls (each one forgets the entry again) and each timeout doubles the next (1.5 + 3 + 6 s is the size of it), but that part is an
inference, not a measurement. The other hypotheses: QEMU's user-mode network did everything right in every frame (it answered ARP in under 40 microseconds and never
retransmitted); data arriving with the handshake's ACK was accepted (acknowledged as 16 in the frames above); the sshd wrote its banner before it read; the card's receive
path delivered every frame within a millisecond (no frame waited for the next one).

**The fix** (`kernel/net/net.c`): the clock is read after the frames were handled, so no stamp is newer than the tick's `now` (this covers the IPv6 neighbour cache's
`now - e->used` too); `arp_tick()` checks `now > e->updated` before it subtracts; the queue of an unresolved address holds 8 packets instead of 2 (RFC 1122 2.3.2.2 asks for at
least the newest one). The warm-up login in `UpdateGuest` is gone. A real machine had the same bug with a smaller chance per answer (the millisecond has to turn inside one
poll), and every loss there costs a retransmission timeout on the first conversation with a neighbour: worth a look at the Dell's first login after a boot.

**The recipe, for the next mystery on the wire.** `TOUHOU_PCAP=build/x.pcap` in the environment of any QEMU test makes the harness (`tests/harness.py`) add
`-object filter-dump,id=pcap0,netdev=net0,file=...`: QEMU writes every frame between the guest's card and its user-mode network to a classic pcap file (`{name}` in the path
becomes the guest's name, for tests with several guests). `python tools/pcapdump.py build/x.pcap [--tcp PORT] [--abs]` prints one line per frame (time since the first frame
and since the line before, ARP, IPv4/IPv6, ICMP, UDP, TCP with flags, relative sequence numbers, window, payload length); Wireshark reads the same file.
`python tools/qemu-slot.py -- python tools/net-stall-probe.py --modes speak,silent,delayed --runs 2 --pcap build/stall` boots a guest per measurement and prints the time
from `connect()` to the sshd's banner for each kind of first connection.

Also seen in these captures and not looked into: after the client's FIN the guest sends about sixteen identical bare ACKs within a millisecond (probably one window update
per one-byte `read` of the sshd's line reader). Harmless here, but it is noise a real network would carry.

**The repeated bare ACKs after a FIN** (2026-11-24): every capture of an ssh login showed about 16 identical bare ACKs from the guest after the
client's FIN. The window-update rule in `tcp_read` compared the edge of the 128 KiB ring with the edge last advertised, but a connection without
window scaling (QEMU's slirp offers none) can advertise at most 65535 bytes, so once the ring was half empty every `read()` sent an ACK; after the
FIN nothing new was acknowledged and the window sat at 65535, so they were identical. Now the comparison uses the edge the header can carry, and no
window update is sent after the peer's FIN (it sends nothing more). `net6apps_no_repeated_acks_after_fin` counted 16 repeats before the fix.

## Limits and known problems

* No raw sockets, multicast group membership (IPv6: no MLD), VLANs, bridging or forwarding (the stack is a host, not a router); TLS is a library in user space ([TLS.md](TLS.md)), and `https://` to an IPv6 *literal* is refused by libtls (a name with an AAAA record works). The "Not done" list under "IPv6" says what else is missing there.
* One IPv4 address per interface (IPv6: up to 8); setting an IPv4 address drops that interface's IPv4 routes.
* A socket has fixed 128 KiB rings; `SO_SNDBUF`/`SO_RCVBUF` are accepted and ignored. At most 4096 sockets.
* UDP receive queues are capped at 128 KiB per socket; ICMP sockets deliver whole IP packets (header included), ICMPv6 sockets the ICMPv6 message without the IPv6 header (as Linux's do).
* The TCP out-of-order table holds 8 intervals; data beyond that is dropped and resent.
* TIME_WAIT lasts 30 s, not the traditional 60 to 120.
* The drivers copy every frame once (no zero-copy); the receive path allocates a 2 KiB buffer per packet.
* `nc`, `fetch`, `wget` and `httpd` are simple tools: no persistent connections, no ranges, no cookies, no authentication. `fetch` and `wget`
  speak `https://` too (libhttp and libtls, the certificate always checked, see "fetch and wget" in [TLS.md](TLS.md)); `nc` and `httpd` do not speak TLS.

## Files

`kernel/net/{net,tcp,sock,sockcall,dhcp}.c`, `kernel/include/{net,netsock}.h`, and for IPv6 `kernel/net/{ip6,ip6_proto,icmp6,ndp,net6ctl}.c`, `kernel/include/{net6,net6k}.h` (`ip6_proto.c` and `net6.h` need no kernel and are built by `tests/host/test_net6.py`), `kernel/drivers/{virtio_net,e1000,rtl8139,r8169}.c`,
`shared/netabi.h` (constants, errno values, `netctl` structures), `user/libc/src/{socket,inet,netdb}.c` and the headers
`sys/socket.h`, `sys/select.h`, `netinet/{in,tcp}.h`, `arpa/inet.h`, `netdb.h`, `user/bin/kappabox/net_*.c`,
`user/bin/nettest.c`, `user/bin/nettest6.c`, `initrd/etc/hosts`, the manual pages (`network(7)`, `resolv.conf(5)`, `hosts(5)` and one per tool),
`tests/case_net.py`, `tests/case_net6.py`, `tests/host/test_net6.py`; the readiness interface and the event descriptors are `kernel/fs/{pollq,epoll,eventfd,timerfd}.c`, `kernel/include/{pollq,evfd,unixsock}.h`, and the Linux calls around sockets `kernel/linux/{net,epoll}.c` with the tests `tests/case_linux_net.py` (`linux_net_*`, against a real Linux). `procfs` gained subdirectories (`procfs_register("net/dev", gen)`) and writable files
(`procfs_register_rw`) for `/proc/net`.
