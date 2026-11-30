#!/usr/bin/env python3
"""Host tests for the resolver's parallel A and AAAA questions (user/libc/src/dnspair.c, RFC 8305 section 3). The file uses only POSIX
calls, so it is built here as a shared library and driven through ctypes; the name server is a UDP socket in this process that
answers, delays or drops each kind of question as the test says.

    python tools/hosttest.py discover -s tests/host -p "test_dnspair.py" -v

What is measured is the time until the lookup returns, that is, until the program could start to connect: a server that never
answers AAAA cost the whole resolver timeout (3 s, twice) with one query after the other.
"""
import ctypes
import shutil
import socket
import struct
import subprocess
import threading
import time
import unittest
from pathlib import Path

import x86ref

REPO = Path(__file__).resolve().parent.parent.parent
OUT = REPO / "build" / ("host-dnspair-wsl" if "wsl" in str(x86ref.OUT) else "host-dnspair")
A, AAAA = 1, 28


def build():
    OUT.mkdir(parents=True, exist_ok=True)
    so = OUT / "dnspair.so"
    cc = shutil.which("gcc") or shutil.which("clang")
    if not cc:
        raise unittest.SkipTest("no C compiler")
    r = subprocess.run([cc, "-shared", "-fPIC", "-O1", "-g", "-std=gnu17", "-D_GNU_SOURCE", "-Wall", "-Wextra", "-Werror", "-fsanitize=undefined",
                        "-fno-sanitize-recover=undefined", str(REPO / "user/libc/src/dnspair.c"), "-o", str(so)], capture_output=True, text=True)
    if r.returncode != 0:
        raise RuntimeError("build failed:\n" + r.stdout + r.stderr)
    return ctypes.CDLL(str(so), use_errno=True)


def query(qid, qtype, name="host.example"):
    q = struct.pack(">HHHHHH", qid, 0x0100, 1, 0, 0, 0)
    for label in name.split("."):
        q += bytes([len(label)]) + label.encode()
    return q + b"\0" + struct.pack(">HH", qtype, 1)


def answer(q, rdata=None, rcode=0):
    """The question echoed, with one record (rdata) or none."""
    qid = q[:2]
    question = q[12:]
    msg = qid + struct.pack(">HHHHH", 0x8180 | rcode, 1, 1 if rdata else 0, 0, 0) + question
    if rdata:
        qtype = struct.unpack(">H", question[-4:-2])[0]
        msg += b"\xc0\x0c" + struct.pack(">HHIH", qtype, 1, 60, len(rdata)) + rdata
    return msg


class Dns(threading.Thread):
    """plan[qtype] = (delay in seconds or None for "never", rdata or None, rcode). Counts the questions of each kind."""

    def __init__(self, plan):
        super().__init__(daemon=True)
        self.plan = plan
        self.sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.sock.bind(("127.0.0.1", 0))
        self.sock.settimeout(0.2)
        self.port = self.sock.getsockname()[1]
        self.seen = {A: 0, AAAA: 0}
        self.arrival = []
        self.stop = False
        self.start()

    def run(self):
        while not self.stop:
            try:
                q, peer = self.sock.recvfrom(1500)
            except (socket.timeout, OSError):
                continue
            qtype = struct.unpack(">H", q[-4:-2])[0]
            self.seen[qtype] += 1
            self.arrival.append((qtype, time.monotonic()))
            delay, rdata, rcode = self.plan[qtype]
            if delay is None:
                continue
            threading.Timer(delay, lambda q=q, peer=peer, rdata=rdata, rcode=rcode: self.send(answer(q, rdata, rcode), peer)).start()

    def send(self, msg, peer):
        try:
            self.sock.sendto(msg, peer)
        except OSError:
            pass

    def close(self):
        self.stop = True
        self.join(2)
        self.sock.close()


V4 = bytes([192, 0, 2, 7])
V6 = bytes.fromhex("20010db8000000000000000000000001")


class DnsPair(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.lib = build()

    def lookup(self, plan, timeout_ms=3000, grace_ms=50, port=None):
        srv = Dns(plan) if port is None else None
        try:
            sa = struct.pack("=H", socket.AF_INET) + struct.pack(">H", port or srv.port) + socket.inet_aton("127.0.0.1") + bytes(8)
            q4, q6 = query(0x1234, A), query(0x1235, AAAA)
            b4, b6 = ctypes.create_string_buffer(1200), ctypes.create_string_buffer(1200)
            n4, n6 = ctypes.c_int(-9), ctypes.c_int(-9)
            t0 = time.monotonic()
            rc = self.lib.gap_dns_query_pair(sa, len(sa), q4, len(q4), q6, len(q6), b4, 1200, ctypes.byref(n4), b6, 1200, ctypes.byref(n6), timeout_ms, grace_ms)
            took = time.monotonic() - t0
            return rc, n4.value, n6.value, took, srv, (b4.raw[:max(n4.value, 0)], b6.raw[:max(n6.value, 0)])
        finally:
            if srv:
                srv.close()

    def test_both_answers_in_one_round_trip(self):
        rc, n4, n6, took, srv, (m4, m6) = self.lookup({A: (0.02, V4, 0), AAAA: (0.03, V6, 0)})
        self.assertEqual(rc, 0)
        self.assertTrue(m4.endswith(V4) and m6.endswith(V6), (n4, n6))
        self.assertLess(took, 0.5)
        self.assertEqual(srv.seen, {A: 1, AAAA: 1})
        (_, ta), (_, tb) = srv.arrival
        self.assertLess(abs(ta - tb), 0.05, "the two questions were not sent together")

    def test_aaaa_never_answered_costs_the_grace_not_the_timeout(self):
        rc, n4, n6, took, srv, (m4, _) = self.lookup({A: (0, V4, 0), AAAA: (None, None, 0)})
        self.assertEqual((rc, n6), (0, -1))
        self.assertTrue(m4.endswith(V4))
        self.assertGreaterEqual(took, 0.045)                       # the resolution delay was waited
        self.assertLess(took, 1.0, "the connection could not start within a second")
        print(f"     AAAA never answered: the lookup returned after {took * 1000:.0f} ms")
        self.assertEqual(srv.seen[AAAA], 1)                        # and the AAAA question was not sent again

    def test_a_never_answered_and_aaaa_at_once(self):
        """The reverse: IPv6 addresses are enough to start, the A answer is not waited for at all."""
        rc, n4, n6, took, srv, (_, m6) = self.lookup({A: (None, None, 0), AAAA: (0, V6, 0)})
        self.assertEqual((rc, n4), (0, -1))
        self.assertTrue(m6.endswith(V6))
        self.assertLess(took, 0.5)
        print(f"     A never answered, AAAA at once: the lookup returned after {took * 1000:.1f} ms")

    def test_aaaa_inside_the_grace_is_taken(self):
        rc, n4, n6, took, srv, (m4, m6) = self.lookup({A: (0, V4, 0), AAAA: (0.1, V6, 0)}, grace_ms=400)
        self.assertEqual(rc, 0)
        self.assertTrue(m4.endswith(V4) and m6.endswith(V6), (n4, n6))
        self.assertLess(took, 0.4)

    def test_an_empty_aaaa_answer_waits_for_a(self):
        """"No data" for AAAA says nothing about A: the lookup waits for the A answer (here 300 ms), up to the timeout."""
        rc, n4, n6, took, srv, (m4, m6) = self.lookup({A: (0.3, V4, 0), AAAA: (0, None, 0)})
        self.assertEqual(rc, 0)
        self.assertTrue(m4.endswith(V4))
        self.assertGreater(n6, 0)
        self.assertGreater(took, 0.25)

    def test_nxdomain_ends_the_lookup_at_once(self):
        rc, n4, n6, took, srv, (m4, _) = self.lookup({A: (0, None, 3), AAAA: (None, None, 0)})
        self.assertEqual((rc, n6), (0, -1))
        self.assertEqual(m4[3] & 15, 3)
        self.assertLess(took, 0.5)

    def test_a_silent_server_is_asked_twice_then_given_up(self):
        rc, n4, n6, took, srv, _ = self.lookup({A: (None, None, 0), AAAA: (None, None, 0)}, timeout_ms=300)
        self.assertEqual((rc, n4, n6), (-1, -1, -1))
        self.assertEqual(srv.seen, {A: 2, AAAA: 2})
        self.assertGreater(took, 0.55)
        self.assertLess(took, 1.5)

    def test_a_closed_port_fails_at_once(self):
        s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        s.bind(("127.0.0.1", 0))
        port = s.getsockname()[1]
        s.close()
        rc, n4, n6, took, _, _ = self.lookup({}, port=port)
        self.assertEqual(rc, -1)
        self.assertLess(took, 1.0)

    def test_a_late_answer_to_another_question_is_ignored(self):
        """An answer with an id that is neither question's does not end the wait."""
        class Liar(Dns):
            def send(self, msg, peer):
                Dns.send(self, bytes([0x99, 0x99]) + msg[2:], peer)
                Dns.send(self, msg, peer)
        srv = Liar({A: (0, V4, 0), AAAA: (0.02, V6, 0)})                 # A first, AAAA inside the grace (AAAA first would end the wait without A)
        try:
            rc, n4, n6, took, _, (m4, m6) = self.lookup({}, port=srv.port)
        finally:
            srv.close()
        self.assertEqual(rc, 0)
        self.assertEqual((m4[:2], m6[:2]), (b"\x12\x34", b"\x12\x35"))


if __name__ == "__main__":
    unittest.main()
