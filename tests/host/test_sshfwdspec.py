#!/usr/bin/env python3
"""Host tests for the text of ssh's forwardings (user/bin/ssh/fwdspec.c): -L, -R and -D with IPv6 addresses in brackets, and which
addresses a local listener binds (both loopbacks when none is given). The file is strings only, built here as a shared library.

    python tools/hosttest.py discover -s tests/host -p "test_sshfwdspec.py" -v
"""
import ctypes
import shutil
import subprocess
import unittest
from pathlib import Path

import x86ref

REPO = Path(__file__).resolve().parent.parent.parent
OUT = REPO / "build" / ("host-sshfwd-wsl" if "wsl" in str(x86ref.OUT) else "host-sshfwd")


def build():
    OUT.mkdir(parents=True, exist_ok=True)
    so = OUT / "fwdspec.so"
    cc = shutil.which("gcc") or shutil.which("clang")
    if not cc:
        raise unittest.SkipTest("no C compiler")
    r = subprocess.run([cc, "-shared", "-fPIC", "-O1", "-g", "-std=gnu17", "-Wall", "-Wextra", "-Werror", "-fsanitize=undefined,address",
                        "-fno-sanitize-recover=undefined", str(REPO / "user/bin/ssh/fwdspec.c"), "-o", str(so)], capture_output=True, text=True)
    if r.returncode != 0:
        raise RuntimeError("build failed:\n" + r.stdout + r.stderr)
    return so


TOOL = r'''
import ctypes, sys, json
lib = ctypes.CDLL(sys.argv[1])
lib.ssh_fwd_parse.restype = ctypes.c_bool
out = []
for line in sys.stdin.read().splitlines():
    kind, spec = line[0], line[2:]
    addr, host = ctypes.create_string_buffer(64), ctypes.create_string_buffer(256)
    port, hostport = ctypes.c_int(-1), ctypes.c_int(-1)
    ok = lib.ssh_fwd_parse(spec.encode(), ctypes.c_char(kind.encode()), addr, ctypes.byref(port), host, ctypes.byref(hostport))
    binds = []
    if ok and kind != "R":
        arr = (ctypes.c_char_p * 2)()
        n = lib.ssh_fwd_bind_addrs(addr, arr)
        binds = [arr[i].decode() for i in range(n)]
    out.append([ok, addr.value.decode(), port.value, host.value.decode(), hostport.value, binds] if ok else None)
print(json.dumps(out))
'''


def parse_all(so, items):
    """The library is built with AddressSanitizer, which must be the first library of its process: a child python with LD_PRELOAD."""
    import json
    import sys
    asan = subprocess.run(["gcc", "-print-file-name=libasan.so"], capture_output=True, text=True).stdout.strip()
    r = subprocess.run([sys.executable, "-c", TOOL, str(so)], input="\n".join(f"{k} {s}" for k, s in items), capture_output=True, text=True,
                       env={"LD_PRELOAD": asan, "ASAN_OPTIONS": "detect_leaks=0", "PATH": "/usr/bin:/bin"})
    if r.returncode != 0:
        raise RuntimeError(r.stderr)
    return json.loads(r.stdout)


class FwdSpec(unittest.TestCase):
    GOOD = [
        # (kind, text, addr, port, host, hostport, addresses bound)
        ("L", "8080:host:80", "localhost", 8080, "host", 80, ["127.0.0.1", "::1"]),                      # no address: both loopbacks
        ("L", "localhost:8080:host:80", "localhost", 8080, "host", 80, ["127.0.0.1", "::1"]),
        ("L", "127.0.0.1:8080:host:80", "127.0.0.1", 8080, "host", 80, ["127.0.0.1"]),
        ("L", "[::1]:8080:host:80", "::1", 8080, "host", 80, ["::1"]),
        ("L", "[::1]:8080:[2001:db8::1]:80", "::1", 8080, "2001:db8::1", 80, ["::1"]),
        ("L", "8080:[2001:db8::1]:80", "localhost", 8080, "2001:db8::1", 80, ["127.0.0.1", "::1"]),
        ("L", "*:8080:host:80", "*", 8080, "host", 80, ["0.0.0.0", "::"]),
        ("L", ":8080:host:80", "*", 8080, "host", 80, ["0.0.0.0", "::"]),
        ("L", "[::]:8080:host:80", "::", 8080, "host", 80, ["::"]),
        ("L", "0.0.0.0:8080:10.0.2.2:80", "0.0.0.0", 8080, "10.0.2.2", 80, ["0.0.0.0"]),
        ("L", "[fe80::1%eth0]:8080:host:80", "fe80::1%eth0", 8080, "host", 80, ["fe80::1%eth0"]),
        ("D", "1080", "localhost", 1080, "", -1, ["127.0.0.1", "::1"]),
        ("D", "[::1]:1080", "::1", 1080, "", -1, ["::1"]),
        ("D", "*:1080", "*", 1080, "", -1, ["0.0.0.0", "::"]),
        ("D", "10.0.2.15:1080", "10.0.2.15", 1080, "", -1, ["10.0.2.15"]),
        ("R", "8080:host:80", "localhost", 8080, "host", 80, []),
        ("R", "0:[::1]:22", "localhost", 0, "::1", 22, []),                                              # the server chooses the port
        ("R", "*:8080:host:80", "", 8080, "host", 80, []),
        ("R", ":8080:host:80", "", 8080, "host", 80, []),
        ("R", "[::]:8080:[2001:db8::7]:80", "::", 8080, "2001:db8::7", 80, []),
        ("R", "[::1]:8080:localhost:80", "::1", 8080, "localhost", 80, []),
    ]
    BAD = [
        ("L", "8080"), ("L", "8080:host"), ("L", "a:b:8080:host:80"), ("L", "::1:8080:host:80"),          # an IPv6 address without brackets
        ("L", "[::1:8080:host:80"), ("L", "[::1]8080:host:80"), ("L", "8080:2001:db8::1:80"), ("L", "0:host:80"),
        ("L", "8080:host:0"), ("L", "8080:host:65536"), ("L", "65536:host:80"), ("L", "80x:host:80"), ("L", "8080:host:80x"),
        ("L", "8080::80"), ("L", "[host]:8080:host:80"), ("L", "8080:[host]:80"), ("L", "[::1]:[::1]:host:80"), ("L", "8080:host:[80]"),
        ("L", "8080:ho[st:80"), ("L", "-1:host:80"), ("L", ""), ("L", "x" * 500),
        ("D", ""), ("D", "0"), ("D", "host:port"), ("D", "1080:host:80"), ("D", "[::1]"), ("D", "::1:1080"),
        ("R", "8080:host"), ("R", "8080:[::1]"), ("R", "[::1]:8080"),
    ]

    @classmethod
    def setUpClass(cls):
        cls.so = build()

    def test_good_specifications(self):
        got = parse_all(self.so, [(k, s) for k, s, *_ in self.GOOD])
        for (kind, spec, addr, port, host, hostport, binds), g in zip(self.GOOD, got):
            self.assertIsNotNone(g, (kind, spec))
            self.assertEqual((g[1], g[2], g[5]), (addr, port, binds), (kind, spec))
            if kind != "D":
                self.assertEqual((g[3], g[4]), (host, hostport), (kind, spec))

    def test_bad_specifications(self):
        got = parse_all(self.so, self.BAD)
        for (kind, spec), g in zip(self.BAD, got):
            self.assertIsNone(g, (kind, spec[:40]))


if __name__ == "__main__":
    unittest.main()
