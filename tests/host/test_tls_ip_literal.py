#!/usr/bin/env python3
"""Host tests for https to address literals, IPv6 above all (`https://[2001:db8::1]/`): libtls takes a bracket-free IPv6 literal as
its host, sends no server_name extension for an address (RFC 6066 section 3) and checks the certificate against the iPAddress
entries of its subjectAltName (RFC 5280 4.2.1.6: 4 octets for IPv4, 16 for IPv6), never against a dNSName.

    python tools/hosttest.py discover -s tests/host -p "test_tls_ip_literal.py" -v

The certificates are made here (the `cryptography` module, that is OpenSSL, as in test_tls_vectors.py) under a test root that the
client is given as its trust store. The live part needs an IPv6 loopback (::1) on the machine and is skipped without one.
"""
import socket
import ssl
import tempfile
import threading
import unittest
from pathlib import Path

import test_tls_vectors as tv

T = tv.T


def matches(cert, host):
    return int(T().one(f"name {cert.der.hex()} {host}")) == 0


@unittest.skipUnless(tv.HAVE_CRYPTO, "needs cryptography")
class IpNames(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        tv.build_tool()

    def test_ipv6_and_ipv4_subject_alternative_names(self):
        c = tv.issue("addr.example", tv.cached_key("ec256"), sans=["addr.example"], ips=["2001:db8::1", "::1", "192.0.2.7", "fe80::2"])
        table = [
            ("2001:db8::1", True), ("2001:DB8::1", True), ("2001:db8:0:0:0:0:0:1", True), ("2001:0db8::0001", True),
            ("2001:db8::2", False), ("2001:db8::", False),
            ("::1", True), ("0:0:0:0:0:0:0:1", True), ("::", False),
            ("192.0.2.7", True), ("192.0.2.8", False),
            ("::ffff:192.0.2.7", False),                # a 16-byte address: not the 4-byte entry, whatever it maps to
            ("fe80::2%eth0", True),                     # the zone is this machine's business, not the certificate's
            ("fe80::2%", False),
            ("[2001:db8::1]", False),                   # brackets are URL syntax
            ("2001:db8:::1", False), ("2001::db8::1", False), ("2001:db8::1:", False), (":2001:db8::1", False),
            ("2001:db8:0:0:0:0:0:0:1", False), ("2001:db8::12345", False), ("2001:db8::g", False),
            ("1:2:3:4:5:6:7::8", False),                # "::" must stand for at least one group
            ("addr.example", True),
        ]
        for host, want in table:
            self.assertEqual(matches(c, host), want, host)

    def test_an_embedded_ipv4_tail(self):
        c = tv.issue("addr.example", tv.cached_key("ec256"), sans=[], ips=["::ffff:192.0.2.7", "64:ff9b::c000:207"])
        for host, want in (("::ffff:192.0.2.7", True), ("::ffff:c000:207", True), ("64:ff9b::192.0.2.7", True), ("192.0.2.7", False),
                           ("::ffff:192.0.2", False), ("::192.0.2.7:1", False), ("1:2:3:4:5:6:7:192.0.2.7", False)):
            self.assertEqual(matches(c, host), want, host)

    def test_a_literal_never_matches_a_dns_name(self):
        """A certificate whose dNSName spells an address names nothing that an address can match."""
        try:
            c = tv.issue("x.example", tv.cached_key("ec256"), sans=["2001:db8::1", "192.0.2.7", "*"])
        except Exception as e:  # noqa: BLE001
            self.skipTest(f"cryptography refuses such a dNSName: {e}")
        for host in ("2001:db8::1", "192.0.2.7", "::1"):
            self.assertFalse(matches(c, host), host)

    def test_the_names_line_shows_ipv6_entries(self):
        c = tv.issue("addr.example", tv.cached_key("ec256"), sans=["addr.example"], ips=["2001:db8::1", "::1", "192.0.2.7", "2001:db8:0:0:1::"])
        out = T().cmd(f"cert {c.der.hex()}")
        names = next(ln for ln in out if ln.startswith("names "))
        self.assertEqual(names, "names addr.example, 2001:db8::1, ::1, 192.0.2.7, 2001:db8:0:0:1::")

    def test_ipv6_name_constraints(self):
        """An iPAddress constraint of 32 octets (address and mask) holds for 16-byte entries (they went unchecked before)."""
        import ipaddress
        from cryptography import x509
        key = tv.cached_key("ec256")
        root = tv.issue("NC Root", tv.cached_key("ec256", 40), ca=True)
        try:
            nc = x509.NameConstraints(permitted_subtrees=[x509.IPAddress(ipaddress.ip_network("2001:db8::/32")), x509.DNSName("example")], excluded_subtrees=None)
            ca = tv.issue("NC CA", tv.cached_key("ec256", 41), issuer=root, ca=True, extra=[(nc, True)])
        except TypeError:
            self.skipTest("issue() takes no extra extensions here")
        inside = tv.issue("in", key, issuer=ca, sans=[], ips=["2001:db8::1"])
        outside = tv.issue("out", key, issuer=ca, sans=[], ips=["2001:db9::1"])
        T().cmd("trust_reset")
        self.assertTrue(T().cmd(f"trust_add {root.der.hex()}"))
        ok = T().cmd(f"verify {tv.NOW_TS} 2001:db8::1 {inside.der.hex()} {ca.der.hex()}")
        bad = T().cmd(f"verify {tv.NOW_TS} 2001:db9::1 {outside.der.hex()} {ca.der.hex()}")
        T().cmd("trust_reset")
        self.assertEqual(ok[0].split()[0], "0", ok)
        self.assertEqual(bad[0].split()[0], "-41", bad)                              # TLS_E_CERT_CONSTRAINTS


class V6Https(threading.Thread):
    """An https server on [::1] that remembers the server_name of every ClientHello (None when the extension was absent)."""

    def __init__(self, cert, key):
        super().__init__(daemon=True)
        self.ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        self.ctx.load_cert_chain(cert, key)
        self.names = []
        self.ctx.sni_callback = lambda sock, name, ctx: self.names.append(name)
        self.sock = socket.socket(socket.AF_INET6)
        self.sock.bind(("::1", 0))
        self.sock.listen(8)
        self.sock.settimeout(0.5)
        self.port = self.sock.getsockname()[1]
        self.stop = False
        self.start()

    def run(self):
        while not self.stop:
            try:
                c, _ = self.sock.accept()
            except (socket.timeout, OSError):
                continue
            try:
                c.settimeout(5)
                c = self.ctx.wrap_socket(c, server_side=True)
                req = b""
                while b"\r\n\r\n" not in req:
                    d = c.recv(4096)
                    if not d:
                        break
                    req += d
                host = next((ln for ln in req.split(b"\r\n") if ln.lower().startswith(b"host:")), b"Host: ?")
                c.sendall(b"HTTP/1.1 200 OK\r\nContent-Length: %d\r\n\r\n" % len(host) + host)
                c = c.unwrap()
            except Exception:  # noqa: BLE001
                pass
            finally:
                try:
                    c.close()
                except Exception:  # noqa: BLE001
                    pass

    def close(self):
        self.stop = True
        self.join(5)
        self.sock.close()


def have_v6_loopback():
    try:
        s = socket.socket(socket.AF_INET6)
        s.bind(("::1", 0))
        s.close()
        return True
    except OSError:
        return False


@unittest.skipUnless(tv.HAVE_CRYPTO, "needs cryptography")
@unittest.skipUnless(have_v6_loopback(), "no IPv6 loopback on this machine")
class HttpsToAnIpv6Literal(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        tv.build_tool()
        cls.tmp = tempfile.TemporaryDirectory()
        d = Path(cls.tmp.name)
        cls.root = tv.issue("Literal Root", tv.cached_key("ec256", 50), ca=True)
        cls.ca = str(d / "ca.pem")
        Path(cls.ca).write_bytes(cls.root.pem)

        def leaf(name, **kw):
            c = tv.issue("leaf", tv.cached_key("ec256", 51), issuer=cls.root, **kw)
            (d / f"{name}.pem").write_bytes(c.pem)
            (d / f"{name}.key").write_bytes(c.key_pem())
            return V6Https(str(d / f"{name}.pem"), str(d / f"{name}.key"))

        cls.good = leaf("good", sans=["localhost"], ips=["::1"])
        cls.other = leaf("other", sans=["localhost"], ips=["::2", "127.0.0.1"])       # a certificate for other addresses and for the name

    @classmethod
    def tearDownClass(cls):
        cls.good.close()
        cls.other.close()
        cls.tmp.cleanup()

    def get(self, srv, host="[::1]"):
        return tv.http_get(f"https://{host}:{srv.port}/", ca=self.ca, time=tv.NOW_TS, timeout=10000)

    def test_the_address_is_verified_and_no_server_name_is_sent(self):
        self.good.names.clear()
        r = self.get(self.good)
        self.assertEqual((r["rc"], r["status"], r["tls"]), (0, 200, 1), r)
        self.assertEqual(self.good.names, [None], "an address went into the server_name extension")
        self.assertEqual(r["body_sha"], tv.sha(b"Host: [::1]:%d" % self.good.port))   # the Host header keeps the brackets
        self.assertTrue(any("verified" in e and "NOT" not in e for e in r["events"]), r["events"])

    def test_the_long_spelling_is_the_same_address(self):
        r = self.get(self.good, "[0:0:0:0:0:0:0:1]")
        self.assertEqual((r["rc"], r["status"]), (0, 200), r)

    def test_a_certificate_for_other_addresses_is_refused(self):
        r = self.get(self.other)
        self.assertEqual(r["rc"], -103, r)                                           # HTTP_E_TLS
        self.assertIn("not valid for ::1", r["error"])
        self.assertIn("::2", r["error"])                                             # the message names what the certificate is for


if __name__ == "__main__":
    unittest.main()
