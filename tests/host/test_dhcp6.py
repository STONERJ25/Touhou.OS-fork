#!/usr/bin/env python3
"""Host tests for the DHCPv6 client's messages (kernel/net/dhcp6_proto.c): what each message the client builds holds, option by option, against RFC 8415 (section 8 for the
format, section 21 for the options, Appendix B for which options go into which message), and how the servers' messages are read: Advertise and Reply with an IA_NA, its
addresses, lifetimes and status codes, the preference, the name servers and the search list (RFC 3646), the refresh time; the rules that throw a part away (preferred >
valid, T1 > T2, another IAID, a client identifier that is not ours) and the lengths that make the whole message malformed; and 20000 mutated messages that must never make
the parser read outside them. The C file is built as a shared library with gcc (UBSan on, -Werror) and driven through ctypes; every expected value is computed here from the
RFC, never from the C code. QEMU's user network answers only Information-request (tests/case_net2.py); this is where the stateful half is checked.

    python tools/hosttest.py discover -s tests/host -p "test_dhcp6.py" -v
"""
import ctypes
import ipaddress
import random
import shutil
import struct
import subprocess
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent.parent
OUT = REPO / "build" / "host-dhcp6"


def build():
    OUT.mkdir(parents=True, exist_ok=True)
    so = OUT / "dhcp6_proto.so"
    deps = [REPO / "kernel" / "net" / "dhcp6_proto.c", REPO / "kernel" / "include" / "dhcp6.h", REPO / "kernel" / "include" / "net6.h", REPO / "kernel" / "include" / "types.h"]
    if so.exists() and all(d.stat().st_mtime <= so.stat().st_mtime for d in deps):
        return so
    cc = shutil.which("gcc") or shutil.which("clang")
    if not cc:
        raise unittest.SkipTest("no C compiler")
    cmd = [cc, "-shared", "-fPIC", "-O1", "-g", "-std=gnu17", "-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter", "-Wno-sign-compare",
           "-fsanitize=undefined", "-fno-sanitize-recover=undefined", "-I", str(REPO / "kernel" / "include"), str(deps[0]), "-o", str(so)]
    r = subprocess.run(cmd, capture_output=True, text=True)
    if r.returncode != 0:
        raise RuntimeError("build of dhcp6_proto.c failed:\n" + r.stdout + r.stderr)
    return so


U8, U16, U32 = ctypes.c_uint8, ctypes.c_uint16, ctypes.c_uint32


class D6Msg(ctypes.Structure):
    _fields_ = [("type", U8), ("xid", U32), ("server_id", U8 * 130), ("server_id_len", U16), ("client_id_ok", ctypes.c_bool), ("have_status", ctypes.c_bool),
                ("status", U16), ("pref", U8), ("have_ia", ctypes.c_bool), ("t1", U32), ("t2", U32), ("ia_status", U16), ("naddr", ctypes.c_int),
                ("addr", (U8 * 16) * 4), ("pref_lt", U32 * 4), ("valid_lt", U32 * 4), ("ndns", ctypes.c_int), ("dns", (U8 * 16) * 3), ("search", ctypes.c_char * 200),
                ("refresh", U32), ("sol_max_rt", U32), ("inf_max_rt", U32)]


MAC = bytes.fromhex("525400123456")
DUID = struct.pack(">HH", 3, 1) + MAC                       # DUID-LL (RFC 8415 section 11.4)
SERVER = struct.pack(">HHI", 1, 1, 0x12345678) + bytes.fromhex("0a0b0c0d0e0f")     # a DUID-LLT
IAID = 0x00123456
A1, A2 = ipaddress.IPv6Address("2001:db8::5"), ipaddress.IPv6Address("2001:db8::6")


def opt(code, data):
    return struct.pack(">HH", code, len(data)) + data


def ia_na(iaid, t1, t2, *subs):
    return opt(3, struct.pack(">III", iaid, t1, t2) + b"".join(subs))


def iaaddr(a, pref, valid, *subs):
    return opt(5, ipaddress.IPv6Address(a).packed + struct.pack(">II", pref, valid) + b"".join(subs))


def status(code, text=b""):
    return opt(13, struct.pack(">H", code) + text)


def names(*ns):
    out = b""
    for n in ns:
        for label in n.split("."):
            out += bytes([len(label)]) + label.encode()
        out += b"\0"
    return out


def msg(mtype, xid, *opts):
    return bytes([mtype]) + xid.to_bytes(3, "big") + b"".join(opts)


def options(m):
    """The top-level options of a message, in order: [(code, data)]; AssertionError if they do not tile it exactly."""
    out, i = [], 4
    while i < len(m):
        assert i + 4 <= len(m), m.hex()
        code, n = struct.unpack(">HH", m[i:i + 4])
        assert i + 4 + n <= len(m), m.hex()
        out.append((code, m[i + 4:i + 4 + n]))
        i += 4 + n
    return out


class Dhcp6(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.lib = ctypes.CDLL(str(build()))
        cls.lib.d6_build.restype = ctypes.c_size_t
        cls.lib.d6_build.argtypes = [ctypes.c_char_p, ctypes.c_size_t, U8, U32, ctypes.c_char_p, ctypes.c_size_t, ctypes.c_char_p, ctypes.c_size_t, U16, U32,
                                     ctypes.c_char_p, U32, U32]
        cls.lib.d6_parse.restype = ctypes.c_int
        cls.lib.d6_parse.argtypes = [ctypes.c_char_p, ctypes.c_size_t, ctypes.c_char_p, ctypes.c_size_t, U32, ctypes.POINTER(D6Msg)]
        cls.lib.d6_duid_ll.restype = ctypes.c_size_t

    def build_msg(self, mtype, xid=0xABCDEF, server=SERVER, elapsed=0, addr=None, pref=3600, valid=7200, cap=1500):
        buf = ctypes.create_string_buffer(cap)
        a = ipaddress.IPv6Address(addr).packed if addr else None
        n = self.lib.d6_build(buf, cap, mtype, xid, DUID, len(DUID), server, len(server) if server else 0, elapsed, IAID, a, pref, valid)
        return buf.raw[:n]

    def parse(self, m, duid=DUID, iaid=IAID):
        out = D6Msg()
        rc = self.lib.d6_parse(m, len(m), duid, len(duid), iaid, ctypes.byref(out))
        return rc, out

    # ---------------------------------------------------------------- building

    def test_duid_ll(self):
        buf = ctypes.create_string_buffer(16)
        self.assertEqual(self.lib.d6_duid_ll(buf, MAC), 10)
        self.assertEqual(buf.raw[:10], DUID)

    def check_common(self, m, mtype, xid):
        self.assertEqual(m[0], mtype)
        self.assertEqual(int.from_bytes(m[1:4], "big"), xid)
        o = options(m)
        d = dict(o)
        self.assertEqual(len(d), len(o), "an option twice")
        self.assertEqual(d[1], DUID)                                         # Client Identifier in every message (Appendix B)
        self.assertEqual(len(d[8]), 2)                                       # Elapsed Time (section 21.9)
        return d

    def test_solicit(self):
        m = self.build_msg(1, xid=0x123456, server=None, elapsed=250)
        d = self.check_common(m, 1, 0x123456)
        self.assertEqual(struct.unpack(">H", d[8])[0], 250)
        self.assertNotIn(2, d)                                               # no Server Identifier in a Solicit
        self.assertEqual(set(struct.unpack(">3H", d[6])), {23, 24, 82})      # the ORO must ask for SOL_MAX_RT (section 21.24)
        self.assertEqual(d[3], struct.pack(">III", IAID, 0, 0))              # an IA_NA without addresses, T1 = T2 = 0 (section 18.2.1)

    def test_request_renew_rebind(self):
        for mtype in (3, 5, 6):
            with self.subTest(mtype=mtype):
                m = self.build_msg(mtype, addr=str(A1), pref=1000, valid=2000)
                d = self.check_common(m, mtype, 0xABCDEF)
                if mtype == 6:
                    self.assertNotIn(2, d)                                   # Rebind goes to any server
                else:
                    self.assertEqual(d[2], SERVER)
                self.assertIn(23, struct.unpack(f">{len(d[6]) // 2}H", d[6]))
                ia = d[3]
                self.assertEqual(ia[:12], struct.pack(">III", IAID, 0, 0))
                self.assertEqual(ia[12:], opt(5, A1.packed + struct.pack(">II", 1000, 2000)))

    def test_request_needs_a_server(self):
        self.assertEqual(self.build_msg(3, server=None, addr=str(A1)), b"")
        self.assertEqual(self.build_msg(5, server=None, addr=str(A1)), b"")

    def test_information_request(self):
        m = self.build_msg(11, server=None)
        d = self.check_common(m, 11, 0xABCDEF)
        self.assertNotIn(2, d)
        self.assertNotIn(3, d)                                               # no IA in an Information-request (section 18.2.6)
        self.assertEqual(set(struct.unpack(">4H", d[6])), {23, 24, 32, 83})  # ... and the refresh time and INF_MAX_RT are asked for (21.23, 21.25)

    def test_decline_and_release(self):
        for mtype in (9, 8):
            with self.subTest(mtype=mtype):
                m = self.build_msg(mtype, addr=str(A2))
                d = self.check_common(m, mtype, 0xABCDEF)
                self.assertEqual(d[2], SERVER)
                self.assertNotIn(6, d)                                       # no ORO (Appendix B)
                self.assertEqual(d[3][12:], opt(5, A2.packed + struct.pack(">II", 0, 0)))

    def test_too_small(self):
        full = len(self.build_msg(3, addr=str(A1)))
        for cap in (0, 3, 4, 20, full - 1):
            self.assertEqual(self.build_msg(3, addr=str(A1), cap=cap), b"", cap)
        self.assertEqual(len(self.build_msg(3, addr=str(A1), cap=full)), full)

    # ---------------------------------------------------------------- reading

    def reply(self, *extra, mtype=7, xid=0xABCDEF, client=DUID):
        return msg(mtype, xid, opt(2, SERVER), *([opt(1, client)] if client is not None else []), *extra)

    def test_a_full_reply(self):
        m = self.reply(ia_na(IAID, 1800, 2880, iaaddr(A1, 3600, 7200)), opt(23, A1.packed + ipaddress.IPv6Address("2001:db8::54").packed),
                       opt(24, names("example.org", "lab.example")), opt(32, struct.pack(">I", 7200)), opt(82, struct.pack(">I", 600)))
        rc, r = self.parse(m)
        self.assertEqual(rc, 0)
        self.assertEqual((r.type, r.xid, bytes(r.server_id[:r.server_id_len]), r.client_id_ok), (7, 0xABCDEF, SERVER, True))
        self.assertEqual((r.have_ia, r.t1, r.t2, r.ia_status, r.naddr), (True, 1800, 2880, 0, 1))
        self.assertEqual((bytes(r.addr[0]), r.pref_lt[0], r.valid_lt[0]), (A1.packed, 3600, 7200))
        self.assertEqual([bytes(r.dns[i]) for i in range(r.ndns)], [A1.packed, ipaddress.IPv6Address("2001:db8::54").packed])
        self.assertEqual(r.search, b"example.org lab.example")
        self.assertEqual((r.refresh, r.sol_max_rt, r.have_status, r.status), (7200, 600, False, 0))

    def test_advertise_preference_and_status(self):
        rc, r = self.parse(self.reply(opt(7, b"\xff"), ia_na(IAID, 0, 0, iaaddr(A1, 1, 2)), mtype=2))
        self.assertEqual((rc, r.type, r.pref, r.naddr), (0, 2, 255, 1))
        rc, r = self.parse(self.reply(status(2, b"no addresses"), mtype=2))
        self.assertEqual((rc, r.have_status, r.status, r.have_ia), (0, True, 2, False))
        rc, r = self.parse(self.reply(ia_na(IAID, 0, 0, status(3, b"no binding"))))
        self.assertEqual((rc, r.have_ia, r.ia_status, r.naddr), (0, True, 3, 0))

    def test_addresses_that_are_thrown_away(self):
        m = self.reply(ia_na(IAID, 0, 0, iaaddr(A1, 7200, 3600), iaaddr(A2, 10, 20, status(2)), iaaddr("2001:db8::7", 30, 40)))
        rc, r = self.parse(m)
        self.assertEqual(rc, 0)
        self.assertEqual([bytes(r.addr[i]) for i in range(r.naddr)], [ipaddress.IPv6Address("2001:db8::7").packed])   # preferred > valid (21.6), a failed one

    def test_ia_rules(self):
        rc, r = self.parse(self.reply(ia_na(IAID + 1, 10, 20, iaaddr(A1, 30, 40))))
        self.assertEqual((rc, r.have_ia), (0, False))                       # another IAID
        rc, r = self.parse(self.reply(ia_na(IAID, 30, 20, iaaddr(A1, 30, 40)), opt(23, A2.packed)))
        self.assertEqual((rc, r.have_ia, r.ndns), (0, False, 1))            # T1 > T2: the IA_NA goes, the rest stays (21.4)
        rc, r = self.parse(self.reply(ia_na(IAID, 10, 20, iaaddr(A1, 30, 40)), ia_na(IAID, 1, 2, iaaddr(A2, 3, 4))))
        self.assertEqual((rc, bytes(r.addr[0]), r.t1), (0, A1.packed, 10))   # only the first IA_NA of ours

    def test_client_identifier(self):
        self.assertFalse(self.parse(self.reply(client=None))[1].client_id_ok)
        self.assertFalse(self.parse(self.reply(client=DUID[:-1] + b"\0"))[1].client_id_ok)
        self.assertTrue(self.parse(self.reply())[1].client_id_ok)

    def test_malformed(self):
        good = self.reply(ia_na(IAID, 10, 20, iaaddr(A1, 30, 40)))
        self.assertEqual(self.parse(good)[0], 0)
        self.assertEqual(self.parse(good[:-1])[0], -1)                      # the last option runs past the end
        self.assertEqual(self.parse(good[:3])[0], -1)                       # no whole header
        self.assertEqual(self.parse(msg(1, 1, opt(1, DUID)))[0], -1)        # a Solicit is a client's message
        self.assertEqual(self.parse(self.reply(opt(23, b"\0" * 17)))[0], -1)            # name servers: a multiple of 16 bytes
        self.assertEqual(self.parse(self.reply(opt(7, b"\x01\x02")))[0], -1)            # preference: one byte
        self.assertEqual(self.parse(self.reply(opt(3, b"\0" * 11)))[0], -1)             # an IA_NA shorter than its fixed part
        self.assertEqual(self.parse(self.reply(ia_na(IAID, 1, 2, opt(5, b"\0" * 23))))[0], -1)   # an IA Address shorter than 24
        self.assertEqual(self.parse(msg(7, 1, opt(2, b"")))[0], -1)        # an empty server DUID

    def test_name_servers_and_search_list(self):
        bad = [ipaddress.IPv6Address(a).packed for a in ("::", "ff02::1", "::1")]
        rc, r = self.parse(self.reply(opt(23, b"".join(bad) + A1.packed + A2.packed + ipaddress.IPv6Address("2001:db8::8").packed + A1.packed)))
        self.assertEqual([bytes(r.dns[i]) for i in range(r.ndns)], [A1.packed, A2.packed, ipaddress.IPv6Address("2001:db8::8").packed])   # three at most, no junk
        weird = b"\x03a b\x07example\x00" + names("good.example") + b"\x05x\ny z\x00" + b"\xc0\x0c" + names("late.example")
        rc, r = self.parse(self.reply(opt(24, weird)))
        self.assertEqual(rc, 0)
        self.assertEqual(r.search, b"good.example")                          # a space or a newline never reaches resolv.conf; a compression pointer ends the list
        rc, r = self.parse(self.reply(opt(24, names(*[f"d{i}.example" for i in range(9)]))))
        self.assertEqual(r.search.split(), [f"d{i}.example".encode() for i in range(6)])   # six at most

    def test_mutations_never_read_outside(self):
        rnd = random.Random(8415)
        base = self.reply(opt(7, b"\x05"), ia_na(IAID, 10, 20, iaaddr(A1, 30, 40, status(0, b"ok")), status(0)), opt(23, A1.packed), opt(24, names("a.example")),
                          opt(32, b"\0\0\x0e\x10"), mtype=2)
        results = {0: 0, -1: 0}
        import mmap
        libc = ctypes.CDLL(None, use_errno=True)
        page = mmap.PAGESIZE
        area = mmap.mmap(-1, 2 * page)                                      # a page that can be read, then one that cannot: a message ends at the boundary
        base_addr = ctypes.addressof(ctypes.c_char.from_buffer(area))
        self.assertEqual(libc.mprotect(ctypes.c_void_p(base_addr + page), ctypes.c_size_t(page), 0), 0)
        for i in range(20000):
            m = bytearray(base)
            for _ in range(rnd.randint(1, 6)):
                k = rnd.randrange(4)
                if k == 0 and m:
                    m[rnd.randrange(len(m))] = rnd.randrange(256)
                elif k == 1 and len(m) > 4:
                    del m[rnd.randrange(4, len(m)):]
                elif k == 2:
                    p = rnd.randrange(len(m) + 1)
                    m[p:p] = bytes(rnd.randrange(256) for _ in range(rnd.randint(1, 8)))
                else:
                    p = rnd.randrange(4, len(m)) if len(m) > 6 else 4
                    m[p:p + 2] = struct.pack(">H", rnd.choice((0, 1, 2, 15, 16, 24, 0xFFFF)))
            m = bytes(m[:page])
            at = base_addr + page - len(m)                                  # the last byte of the message is the last readable byte
            ctypes.memmove(at, m, len(m))
            r = D6Msg()
            rc = self.lib.d6_parse(ctypes.cast(at, ctypes.c_char_p), len(m), DUID, len(DUID), IAID, ctypes.byref(r))
            self.assertIn(rc, (0, -1))
            results[rc] += 1
            if rc == 0:
                self.assertLessEqual(r.naddr, 4)
                self.assertLessEqual(r.ndns, 3)
                self.assertNotIn(b" ", r.search.replace(b" ", b"", 0))
        print(f"     20000 mutated Advertises: {results[0]} read, {results[-1]} refused as malformed")


if __name__ == "__main__":
    unittest.main()
