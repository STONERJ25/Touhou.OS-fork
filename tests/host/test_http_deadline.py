#!/usr/bin/env python3
"""Host tests for libhttp's whole-request limits (docs/UPDATE_PULL_REVIEW.md, finding 7): the silence timeout starts again with
every byte, so a server that sends its response header one byte at a time kept a fetch alive for as long as it liked. http_get
now has a deadline for the whole header (HttpOptions.header_timeout_ms, 30 s by default) and a limit for its size
(max_header_bytes, 64 KiB by default); the tests make both small so that nothing waits a minute.

    python tools/hosttest.py discover -s tests/host -p "test_http_deadline.py" -v

The servers are threads in this process; the client is tests/host/tlstool.c (the same tool as test_tls_vectors.py).
"""
import socket
import threading
import time
import unittest

import test_tls_vectors as tv


class Server(threading.Thread):
    """Accepts connections, reads the request, then lets `behave(conn, stop)` send what the test wants."""

    def __init__(self, behave):
        super().__init__(daemon=True)
        self.behave = behave
        self.sock = socket.socket()
        self.sock.bind(("127.0.0.1", 0))
        self.sock.listen(4)
        self.sock.settimeout(0.5)
        self.port = self.sock.getsockname()[1]
        self.stop = threading.Event()
        self.sent = 0
        self.start()

    def run(self):
        while not self.stop.is_set():
            try:
                c, _ = self.sock.accept()
            except (socket.timeout, OSError):
                continue
            try:
                c.settimeout(5)
                req = b""
                while b"\r\n\r\n" not in req:
                    d = c.recv(4096)
                    if not d:
                        break
                    req += d
                self.behave(self, c)
            except OSError:
                pass
            finally:
                c.close()

    def close(self):
        self.stop.set()
        self.join(5)
        self.sock.close()


def trickle(srv, c):
    """One header byte every 200 ms, for ever: each byte is well inside the silence timeout."""
    data = b"HTTP/1.1 200 OK\r\nX-Slow: " + b"a" * 4000
    for b in data:
        if srv.stop.is_set():
            return
        c.sendall(bytes([b]))
        srv.sent += 1
        time.sleep(0.2)


def endless(srv, c):
    """Header fields as fast as the client takes them, and never the empty line."""
    c.sendall(b"HTTP/1.1 200 OK\r\n")
    n = 0
    while not srv.stop.is_set():
        c.sendall(b"X-Field-%d: %s\r\n" % (n, b"v" * 100))
        srv.sent += 120
        n += 1


def slow_body(srv, c):
    """The header at once, the body only after the header deadline: the deadline is for the header alone."""
    c.sendall(b"HTTP/1.1 200 OK\r\nContent-Length: 5\r\n\r\n")
    time.sleep(1.2)
    c.sendall(b"later")


class HttpDeadline(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        tv.build_tool()

    def fetch(self, behave, **kw):
        srv = Server(behave)
        try:
            t0 = time.monotonic()
            r = tv.http_get(f"http://127.0.0.1:{srv.port}/", **kw)
            return r, time.monotonic() - t0, srv
        finally:
            srv.close()

    def test_a_trickled_header_is_given_up_at_the_deadline(self):
        r, took, srv = self.fetch(trickle, timeout=10000, htimeout=1500)
        self.assertEqual(r["rc"], -105, r)                                   # HTTP_E_TIMEOUT
        self.assertIn("did not finish its response header within 1 s", r["error"])
        self.assertGreater(took, 1.4)
        self.assertLess(took, 3.5, "the fetch outlived its header deadline")
        print(f"     a header byte every 200 ms against a 1.5 s limit: given up after {took:.2f} s, {srv.sent} bytes had come")
        self.assertGreater(srv.sent, 3)                                      # bytes were arriving all the time: silence was never the reason

    def test_without_the_deadline_the_trickle_would_go_on(self):
        """The same server against a header deadline longer than the test's patience shows what the deadline is for: after 3 s the
        fetch is still alive (the silence timeout of 1 s never fires, a byte comes every 200 ms)."""
        r, took, _ = self.fetch(trickle, timeout=1000, htimeout=3000)
        self.assertEqual(r["rc"], -105, r)
        self.assertGreater(took, 2.9)
        self.assertIn("within 3 s", r["error"])

    def test_a_header_that_never_ends_is_refused_by_its_size(self):
        r, took, _ = self.fetch(endless, timeout=10000, htimeout=20000, maxheader=8192)
        self.assertEqual(r["rc"], -107, r)                                   # HTTP_E_TOO_BIG
        self.assertIn("larger than 8 KiB", r["error"])
        self.assertLess(took, 5)

    def test_the_default_limits_end_it_too(self):
        """With 120-byte fields the count limit (256 fields) comes before the default 64 KiB."""
        r, took, _ = self.fetch(endless, timeout=10000, htimeout=20000)
        self.assertEqual(r["rc"], -107, r)
        self.assertIn("256 header fields", r["error"])
        self.assertLess(took, 5)

    def test_the_deadline_does_not_cut_a_body(self):
        r, took, _ = self.fetch(slow_body, timeout=10000, htimeout=600)
        self.assertEqual((r["rc"], r["status"], r["body_len"]), (0, 200, 5), r)


if __name__ == "__main__":
    unittest.main()
