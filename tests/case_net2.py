"""The network's second round (docs/NETWORK.md, "MLD" and "DHCPv6"): MLD listener reports on the wire, the multicast memberships of sockets, and the DHCPv6 client against
what QEMU's user-mode network answers (an Information-request, nothing else) and against a server that user/bin/mldtest.c plays in the guest (the stateful half).

The MLD reports are read from a packet capture (the harness's TOUHOU_PCAP, tools/pcapdump.py's reader): every frame the guest sends is checked to be well formed (the
hop-by-hop header with the router alert, hop limit 1, the link-local source or ::, the checksum, the records), and the windows between the test's steps say which report
answered what. The queries are made in the guest by user/bin/mldtest.c and handed to the stack through /proc/net/inject_dev, as if a router had sent them: QEMU's user
network has no MLD querier. The firmware (OVMF) sends reports of its own before the kernel runs; the checks that count reports look at windows after the boot."""
import os
import re
import struct
import time

from harness import test, BUILD, scaled
from case_net import Guest
from case_net6 import wait_ready

GUEST_MAC = bytes.fromhex("525400123456")
LL = bytes.fromhex("fe80000000000000505400fffe123456")
SOLICITED = bytes.fromhex("ff0200000000000000000001ff123456")       # ff02::1:ff12:3456, the solicited-node group of both addresses
ALL_NODES = bytes.fromhex("ff020000000000000000000000000001")
V2_ROUTERS = bytes.fromhex("ff020000000000000000000000000016")
ALL_ROUTERS = bytes.fromhex("ff020000000000000000000000000002")


def g6(text):
    import ipaddress
    return ipaddress.IPv6Address(text).packed


def csum(data):
    if len(data) & 1:
        data += b"\0"
    s = sum(struct.unpack(f">{len(data) // 2}H", data))
    while s >> 16:
        s = (s & 0xFFFF) + (s >> 16)
    return s


def mld_frames(path):
    """(time, kind, src, dst, records or group) for every MLD message the guest sent; AssertionError for one that is not well formed (RFC 3810 section 5, RFC 2710 section 3)."""
    import pcapdump
    out = []
    for t, f in pcapdump.frames(path):
        if len(f) < 54 or f[6:12] != GUEST_MAC or f[12:14] != b"\x86\xdd":
            continue
        ip = f[14:]
        nh, hop, src, dst = ip[6], ip[7], ip[8:24], ip[24:40]
        plen = struct.unpack(">H", ip[4:6])[0]
        if nh == 58 and len(ip) >= 41 and ip[40] in (130, 131, 132, 143):
            raise AssertionError(f"an MLD message without the hop-by-hop header at {t}: {f.hex()}")
        if nh != 0:
            continue
        hbh = ip[40:48]
        if hbh[0] != 58:
            continue
        m = ip[48:40 + plen]
        if not m or m[0] not in (130, 131, 132, 143):
            continue
        what = f"frame at {t:.3f} ({f.hex()})"
        assert hbh[1] == 0 and b"\x05\x02\x00\x00" in hbh[2:], "no router alert: " + what
        assert hop == 1, "hop limit %d: %s" % (hop, what)
        assert src in (LL, bytes(16)), "source %s: %s" % (src.hex(), what)
        assert f[0:6] == b"\x33\x33" + dst[12:16], "the Ethernet destination is not the group's: " + what
        pseudo = src + dst + struct.pack(">IxxxB", len(m), 58)
        assert csum(pseudo + m) == 0xFFFF, "bad checksum: " + what
        if m[0] == 143:
            assert dst == V2_ROUTERS, "an MLDv2 report not to ff02::16: " + what
            n = struct.unpack(">H", m[6:8])[0]
            assert len(m) == 8 + 20 * n, "length and record count disagree: " + what
            recs = []
            for i in range(n):
                r = m[8 + 20 * i: 28 + 20 * i]
                assert r[1] == 0 and r[2:4] == b"\0\0", "aux data or sources in a record: " + what
                assert 1 <= r[0] <= 6, "record type %d: %s" % (r[0], what)
                grp = r[4:20]
                assert grp[0] == 0xFF and (grp[1] & 0x0F) >= 2 and grp != ALL_NODES, "a group that is never reported: " + what
                recs.append((r[0], grp))
            out.append((t, "v2", src, dst, recs))
        elif m[0] in (131, 132):
            assert len(m) == 24, "an MLDv1 message of %d bytes: %s" % (len(m), what)
            grp = m[8:24]
            assert grp != ALL_NODES and (grp[1] & 0x0F) >= 2, "a group that is never reported: " + what
            if m[0] == 131:
                assert dst == grp, "an MLDv1 report not to its group: " + what
            else:
                assert dst == ALL_ROUTERS, "an MLDv1 done not to ff02::2: " + what
            out.append((t, "report1" if m[0] == 131 else "done1", src, dst, grp))
    return out


def window(frames, t0, t1):
    return [x for x in frames if t0 <= x[0] < t1]


def clock_offset(path, started):
    """QEMU's filter-dump on this Windows PC stamps frames with the local time as if it were UTC (five hours ahead in winter): the offset between the capture's clock and
    time.time(), rounded to the quarter hours that time zones come in, from the first frame (which comes seconds after the start)."""
    import pcapdump
    for t, _ in pcapdump.frames(path):
        return round((t - started) / 900) * 900
    return 0


@test
def net2_dhcp6_information_from_qemu():
    """DHCPv6 against QEMU's user network: its router advertisement sets neither the managed nor the other-configuration flag (so by default nothing is asked: see
    net2_mld_socket_membership), and with dhcp6=info the client sends an Information-request from the link-local address to ff02::1:2 (captured: the options of RFC 8415
    Appendix B, a checksum) and uses the Reply's name server fec0::3, which is in resolv.conf already from the RDNSS option and so is not written twice"""
    import pcapdump
    pcap = BUILD / "t-net2-dhcp6.pcap"
    pcap.unlink(missing_ok=True)
    before = os.environ.get("TOUHOU_PCAP")
    os.environ["TOUHOU_PCAP"] = str(pcap)
    try:
        with Guest("t-net2-dhcp6", net="virtio-net-pci", root=True, cmdline="dhcp6=info") as g:
            wait_ready(g)
            deadline = time.time() + scaled(40)
            while True:
                st = g.out("cat /proc/net/dhcp6")
                if "state informed" in st or time.time() > deadline:
                    break
                time.sleep(1)
            deadline = time.time() + scaled(20)
            while True:                                                                    # (the RDNSS line may come after ours: ours then goes)
                resolv = g.out("cat /etc/resolv.conf")
                if resolv.count("fec0::3") == 1 and "RDNSS" in resolv or time.time() > deadline:
                    break
                time.sleep(1)
            log = g.out("dmesg | grep -i dhcpv6")
    finally:
        if before is None:
            os.environ.pop("TOUHOU_PCAP", None)
        else:
            os.environ["TOUHOU_PCAP"] = before
    print("     /proc/net/dhcp6: " + st.strip().replace("\n", " | "))
    assert re.search(r"eth0 state informed managed 0 other 0 mode info .*dns fec0::3 .*received [1-9]", st), st + "\n" + log
    assert resolv.count("fec0::3") == 1, resolv                                            # the RDNSS line, and no second one
    sent = []
    for _, f in pcapdump.frames(pcap):
        if len(f) < 62 or f[6:12] != GUEST_MAC or f[12:14] != b"\x86\xdd" or f[14 + 6] != 17:
            continue
        ip = f[14:]
        udp = ip[40:]
        sport, dport, ulen = struct.unpack(">HHH", udp[:6])
        if dport != 547:
            continue
        assert sport == 546 and ip[8:24] == LL and ip[24:40] == g6("ff02::1:2"), f.hex()
        assert csum(ip[8:40] + struct.pack(">IxxxB", ulen, 17) + udp[:ulen]) == 0xFFFF, "bad UDP checksum: " + f.hex()
        msg = udp[8:ulen]
        opts, i = {}, 4
        while i + 4 <= len(msg):
            code, olen = struct.unpack(">HH", msg[i:i + 4])
            opts[code] = msg[i + 4:i + 4 + olen]
            i += 4 + olen
        assert i == len(msg), "options do not end with the message: " + msg.hex()
        sent.append((msg[0], opts))
    assert sent and all(t == 11 for t, _ in sent), sent                                     # Information-request only: the router did not say "managed"
    t, opts = sent[0]
    assert opts[1] == bytes.fromhex("00030001") + GUEST_MAC, opts                           # Client Identifier: a DUID-LL of the MAC address
    assert opts[8] == b"\0\0", opts                                                         # Elapsed Time: 0 in the first message
    oro = struct.unpack(f">{len(opts[6]) // 2}H", opts[6])
    assert set(oro) >= {23, 24, 32, 83}, oro                                                # DNS servers, search list, refresh time, INF_MAX_RT
    assert 2 not in opts and 3 not in opts, opts                                            # no Server Identifier, no IA_NA
    print(f"     {len(sent)} Information-request(s) on the wire, the options {sorted(opts)}, asking for {list(oro)}")


@test
def net2_dhcp6_solicit_gets_no_answer_from_qemu():
    """with dhcp6=managed the client solicits (a Solicit with an empty IA_NA, retransmitted with the growing timeout of RFC 8415 section 15) and QEMU's user network never answers:
    it has no stateful DHCPv6, which is why the IA_NA half is tested on the host (tests/host/test_dhcp6.py); no address appears"""
    with Guest("t-net2-dhcp6m", net="virtio-net-pci", root=True, cmdline="dhcp6=managed") as g:
        wait_ready(g)
        deadline = time.time() + scaled(30)
        while True:
            st = g.out("cat /proc/net/dhcp6")
            m = re.search(r"sent (\d+) received (\d+)", st)
            if (m and int(m.group(1)) >= 3) or time.time() > deadline:
                break
            time.sleep(1)
        addrs = g.out("cat /proc/net/if_inet6")
    print("     /proc/net/dhcp6: " + st.strip())
    assert re.search(r"eth0 state solicit managed 0 other 0 mode managed xid [0-9a-f]{6} sent [3-9]\d* received 0 ", st), st
    assert len([ln for ln in addrs.splitlines() if ln.endswith("eth0")]) == 2, addrs         # the link-local and the SLAAC address, nothing leased


@test
def net2_dhcp6_stateful_with_a_server_on_the_link():
    """the stateful half end to end: a server played in the guest by `mldtest dhcp6` (frames injected as if a DHCPv6 server on the link had sent them, answering the
    transaction id /proc/net/dhcp6 shows): an Advertise with preference 255 is taken at once and the client requests; the Reply's address fec0::d6:1 appears as a /128
    (duplicate address detection, then usable) with its lifetimes, its name server and search list go into resolv.conf; at T1 the client renews and a Reply with longer
    lifetimes keeps the address; a Reply with a valid lifetime of 0 takes it away and the client solicits again; a card that goes down loses the leased address and the
    name server lines, and solicits again when it comes back"""
    def state(g, want, timeout=40):
        deadline = time.time() + scaled(timeout)
        while True:
            st = g.out("cat /proc/net/dhcp6")
            if re.search(want, st) or time.time() > deadline:
                return st
            time.sleep(0.5)

    with Guest("t-net2-dhcp6s", net="virtio-net-pci", root=True, cmdline="dhcp6=managed") as g:
        wait_ready(g)
        out, rc = g.run("mldtest dhcp6 solicit advertise", timeout=60)
        assert "MLDTEST dhcp6 PASS" in out, out
        out, rc = g.run("mldtest dhcp6 request reply t1=10 t2=20 pref=30 valid=60", timeout=60)
        assert "MLDTEST dhcp6 PASS" in out, out
        st = state(g, r"state bound .*address fec0::d6:1 valid 60 ")
        assert re.search(r"eth0 state bound .*address fec0::d6:1 valid 60 .*server 00030001525600000099 .*dns 2001:db8::53 search dhcp6.test", st), st
        deadline = time.time() + scaled(30)
        while True:
            addrs = g.out("cat /proc/net/if_inet6")
            m = re.search(r"^fec00000000000000000000000d60001 \S+ 80 40 (\S\S)\s+eth0$", addrs, re.M)
            if (m and not int(m.group(1), 16) & 0x40) or time.time() > deadline:
                break
            time.sleep(1)
        assert m and not int(m.group(1), 16) & 0x40, "the leased address never became usable:\n" + addrs
        resolv = g.out("cat /etc/resolv.conf")
        assert "nameserver 2001:db8::53 # DHCPv6" in resolv and "search dhcp6.test # DHCPv6" in resolv, resolv
        out, rc = g.run("mldtest dhcp6 renew reply t1=10 t2=20 pref=40 valid=80", timeout=60)     # T1 (10 s) passes: the client renews
        assert "MLDTEST dhcp6 PASS" in out, out
        st = state(g, r"state bound .*valid 80 ")
        assert "state bound" in st and "valid 80" in st, st
        out, rc = g.run("mldtest dhcp6 renew reply t1=10 t2=20 pref=0 valid=0", timeout=60)
        assert "MLDTEST dhcp6 PASS" in out, out
        st = state(g, r"state solicit")
        assert "state solicit" in st and " address fec0::d6:1" not in st, st
        addrs = g.out("cat /proc/net/if_inet6")
        assert "fec00000000000000000000000d60001" not in addrs, addrs
        # a new lease, then the card goes down: the address and the name server go with it, and the client starts again when it comes back
        out, rc = g.run("mldtest dhcp6 solicit advertise && mldtest dhcp6 request reply t1=100 t2=200 pref=300 valid=600", timeout=90)
        assert out.count("MLDTEST dhcp6 PASS") == 2, out
        st = state(g, r"state bound .*valid 600 ")
        assert "state bound" in st, st
        g.out("ifconfig eth0 down; sleep 1")
        st = g.out("cat /proc/net/dhcp6")
        addrs = g.out("cat /proc/net/if_inet6")
        resolv = g.out("cat /etc/resolv.conf")
        assert "state off" in st and "fec00000000000000000000000d60001" not in addrs, st + addrs
        assert "# DHCPv6" not in resolv, resolv
        g.out("ifconfig eth0 up")
        st = state(g, r"state solicit .*sent [1-9]")
        assert "state solicit" in st, st
        log = g.out("dmesg | grep -i dhcpv6")
    print("     " + log.strip().replace("\n", " | "))


@test
def net2_mld_socket_membership():
    """IPV6_JOIN_GROUP and MCAST_JOIN_GROUP: the errors (each as a real Linux answers it: not a group, too short, no card, twice, not joined, an IPv4 group, a stream, an IPv4 socket, 128 a socket at most), a datagram to
    a group reaches the sockets of its port once one of them joined (and a socket bound to the group), never before and never after the leave or the close, and a group
    nobody joined stays out; /proc/net/igmp6 lists what is joined (mldtest)"""
    with Guest("t-net2-mldsock", net="virtio-net-pci", root=True) as g:
        wait_ready(g)
        for what in ("sockopts", "deliver"):
            out, rc = g.run(f"mldtest {what}", timeout=120)
            assert f"MLDTEST {what} PASS" in out and rc == 0, out
        out = g.out("cat /proc/net/igmp6")
        assert re.search(r"^\d+\s+eth0\s+ff0200000000000000000001ff123456\s+\d+ ", out, re.M), out       # the stack's own group
        assert re.search(r"^\d+\s+eth0\s+ff020000000000000000000000000001\s+1 ", out, re.M), out          # all nodes, as Linux lists it
        out = g.out("cat /proc/net/dhcp6")                                                                 # (DHCPv6: QEMU's router sets neither flag, so nothing is asked)
        assert re.search(r"eth0 state off managed 0 other 0 mode auto xid [0-9a-f]{6} sent 0 ", out), out


@test
def net2_mld_reports_on_the_wire():
    """MLD on the wire (packet capture): every report is well formed (router alert, hop limit 1, link-local or :: source, checksum, records); a card that comes up reports its
    solicited-node group twice (the robustness variable); a socket's join and leave send two "change to exclude {}" and two "change to include {}"; a general query gets one
    report of the groups after the delay, a query about a group one record, a query about another group, a query with hop limit 64 and one without the router alert
    nothing; an MLDv1 query switches to MLDv1 reports to the group and a done message to ff02::2, and another listener's MLDv1 report suppresses ours; ff02::1 is never
    reported"""
    pcap = BUILD / "t-net2-mld.pcap"
    pcap.unlink(missing_ok=True)
    before = os.environ.get("TOUHOU_PCAP")
    os.environ["TOUHOU_PCAP"] = str(pcap)
    marks = {"start": time.time()}

    def mark(name):
        """A boundary between two steps, in the middle of four quiet seconds: the capture's clock and this one need not agree to the millisecond. (QEMU's
        filter-dump stamps a frame with its start time in whole seconds plus its virtual clock, so the capture runs up to a second early, and with one quiet second
        on each side a report sent right after a mark could be stamped before it: it happened on 2026-11-30, a join's first report 0.1 s before the mark.)"""
        time.sleep(2)
        marks[name] = time.time()
        time.sleep(2)
    try:
        with Guest("t-net2-mld", net="e1000", root=True) as g:
            wait_ready(g)
            mark("up")
            g.out("ifconfig eth0 down; sleep 1; ifconfig eth0 up; sleep 4")
            wait_ready(g)
            mark("hold")
            out, rc = g.run("mldtest hold ff05::1:3 1500; sleep 2")
            assert "MLDTEST hold PASS" in out, out
            mark("general")
            out, rc = g.run("mldtest query v2; sleep 1")
            assert "MLDTEST query PASS" in out, out
            mark("specific")
            g.out("mldtest query v2 ff02::1:ff12:3456; sleep 1")
            mark("other")
            g.out("mldtest query v2 ff05::9; mldtest query v2 hop=64; mldtest query v2 noalert=1; sleep 1")
            mld = g.out("cat /proc/net/mld")
            mark("v1")
            g.out("mldtest query v1; sleep 1")
            mld1 = g.out("cat /proc/net/mld")
            mark("suppress")
            g.out("mldtest query v1 mrd=60000; mldtest query report1 ff02::1:ff12:3456; sleep 1")
            mld2 = g.out("cat /proc/net/mld")
            mark("v1hold")
            g.out("mldtest hold ff05::1:4 500; sleep 1")
            mark("end")
            igmp6 = g.out("cat /proc/net/igmp6")
    finally:
        if before is None:
            os.environ.pop("TOUHOU_PCAP", None)
        else:
            os.environ["TOUHOU_PCAP"] = before
    off = clock_offset(pcap, marks["start"])
    frames = [(t - off, *rest) for t, *rest in mld_frames(pcap)]
    def show(r):
        return [(x[0], x[1].hex()) for x in r] if isinstance(r, list) else r.hex()
    dump = "\n".join(f"{t - marks['up']:8.3f} {k} {s.hex()} {d.hex()} {show(r)}" for t, k, s, d, r in frames) + "\nmarks " + \
        " ".join(f"{k}={v - marks['up']:.2f}" for k, v in marks.items())
    print(f"     {len(frames)} MLD messages from the guest, all well formed")
    (BUILD / "t-net2-mld.txt").write_text(dump + "\n")

    up = window(frames, marks["up"], marks["hold"])
    joins = [x for x in up if x[1] == "v2" and (4, SOLICITED) in x[4]]
    assert len(joins) >= 2, "the card came up without two reports of its solicited-node group:\n" + dump
    print(f"     after ifconfig up: {len(joins)} reports of the solicited-node group, from {sorted(set(x[2].hex() for x in joins))}")

    hold = window(frames, marks["hold"], marks["general"])
    grp = g6("ff05::1:3")
    to_ex = [x for x in hold if x[1] == "v2" and (4, grp) in x[4]]
    to_in = [x for x in hold if x[1] == "v2" and (3, grp) in x[4]]
    assert len(to_ex) == 2 and len(to_in) == 2, "join and leave of ff05::1:3:\n" + dump
    assert max(x[0] for x in to_ex) < min(x[0] for x in to_in), dump

    gen = [x for x in window(frames, marks["general"], marks["specific"]) if x[1] == "v2"]
    assert len(gen) == 1, "the answer to a general query:\n" + dump
    assert (2, SOLICITED) in gen[0][4] and all(r[0] == 2 for r in gen[0][4]), dump
    assert gen[0][2] == LL, "a report from :: although the link-local address is ready:\n" + dump
    delay = gen[0][0] - marks["general"]
    print(f"     the general query (maximum response delay 300 ms) was answered {delay:.2f} s after the step began, records {[(r[0], r[1].hex()) for r in gen[0][4]]}")

    spec = [x for x in window(frames, marks["specific"], marks["other"]) if x[1] == "v2"]
    assert len(spec) == 1 and spec[0][4] == [(2, SOLICITED)], "the answer to a query about the solicited-node group:\n" + dump
    assert not window(frames, marks["other"], marks["v1"]), "an answer to a query that wanted none:\n" + dump
    m = re.search(r"eth0 up mode MLDv2 .*queries (\d+) v1_queries 0 bad (\d+)", mld)
    assert m and int(m.group(1)) == 2 and int(m.group(2)) == 2, mld                       # the general one and the one about our group (the one about ff05::9 went to
                                                                                           # a group this host does not listen to: it never got past ip6_input); two refused

    v1 = window(frames, marks["v1"], marks["suppress"])
    assert [x[1] for x in v1] == ["report1"] and v1[0][4] == SOLICITED, "the answer to an MLDv1 query:\n" + dump
    assert "mode MLDv1" in mld1, mld1
    # another listener reports the group while our answer waits (up to 60 s): ours is not sent. (If our random delay was shorter than the moment the other report came,
    # about 3 in 1000 runs, ours went out first and there was nothing to suppress: that is right too.)
    sup = [x for x in window(frames, marks["suppress"], marks["v1hold"]) if x[1] == "report1" and x[4] == SOLICITED]
    n_sup = int(re.search(r"suppressed (\d+)", mld2).group(1)) - int(re.search(r"suppressed (\d+)", mld1).group(1))
    assert (n_sup == 1 and not sup) or (n_sup == 0 and len(sup) == 1), f"suppression: {n_sup} suppressed, {len(sup)} sent\n{mld2}\n{dump}"
    print(f"     another listener's MLDv1 report: {'ours was suppressed' if n_sup else 'ours had gone first'}")
    v1h = window(frames, marks["v1hold"], marks["end"] + 1)
    grp4 = g6("ff05::1:4")
    kinds = [(x[1], x[4]) for x in v1h if x[1] != "v2"]
    assert ("report1", grp4) in kinds and ("done1", grp4) in kinds, "MLDv1 join and leave of ff05::1:4:\n" + dump
    assert not [x for x in v1h if x[1] == "v2"], "MLDv2 reports in MLDv1 mode:\n" + dump
    assert "ff050000000000000000000000010004" not in igmp6, igmp6
