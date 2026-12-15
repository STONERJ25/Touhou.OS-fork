#!/usr/bin/env python3
"""Host tests for libhttp's WebSocket client (user/lib/http/src/ws.c, httpws.h), through tests/host/wstool.c built with gcc,
AddressSanitizer and UBSan, against RFC 6455's own examples and a WebSocket server of the tests' own (tests/host/wsserver.py, Python's
standard library only): the accept value of 1.3, the frames of 5.7, the client's checks of the answer (4.1), the parser's refusals,
UTF-8 against Python's decoder, and whole connections (echo, fragmentation both ways, ping and pong, close codes, broken frames, slow
and silent servers, wss: with test certificates).

    python tools/hosttest.py discover -s tests/host -p "test_websocket.py" -v
"""
import base64
import concurrent.futures
import hashlib
import json
import os
import random
import ssl
import subprocess
import sys
import time
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import x86ref  # noqa: E402  (REPO, find_cc, the WSL build directory convention)
from wsserver import WsServer, accept_of  # noqa: E402

REPO = x86ref.REPO
OUT = REPO / "build" / ("host-ws-wsl" if "wsl" in str(x86ref.OUT) else "host-ws")
LIB = REPO / "user" / "lib"
_EXE = None


def build():
    """wstool with libhttp, libtls (and the three sshcrypto files it needs), libz and libc's netconn.c: objects rebuilt when they change."""
    global _EXE
    if _EXE:
        return _EXE
    cc = x86ref.find_cc()
    if not cc:
        raise unittest.SkipTest("no C compiler")
    OUT.mkdir(parents=True, exist_ok=True)
    hostinc = OUT / "inc"
    hostinc.mkdir(exist_ok=True)
    nh = REPO / "user" / "libc" / "include" / "netconn.h"
    if not (hostinc / "netconn.h").exists() or (hostinc / "netconn.h").read_bytes() != nh.read_bytes():
        (hostinc / "netconn.h").write_bytes(nh.read_bytes())
    srcs = [(HERE / "wstool.c", True)]
    srcs += [(s, s.parent.parent.name == "http") for lib in ("http", "tls", "z") for s in sorted((LIB / lib / "src").glob("*.c"))]
    srcs += [(LIB / "sshcrypto" / "src" / (n + ".c"), False) for n in ("curve25519", "sha512", "chachapoly")]
    srcs.append((REPO / "user" / "libc" / "src" / "netconn.c", False))
    inc = []
    for d in (LIB / "http" / "include", LIB / "tls" / "include", LIB / "tls" / "src", LIB / "z" / "include", LIB / "sshcrypto" / "include", hostinc):
        inc += ["-I", str(d)]
    headers = [p for lib in ("http", "tls", "z", "sshcrypto") for p in (LIB / lib).rglob("*.h")] + [hostinc / "netconn.h"]
    newest = max(h.stat().st_mtime for h in headers)
    san = ["-O1", "-g", "-fsanitize=address,undefined", "-fno-sanitize-recover=undefined"]
    strict = ["-std=gnu17", "-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter", "-Wno-sign-compare", "-D_GNU_SOURCE"]
    lax = ["-std=gnu17", "-w", "-D_GNU_SOURCE"]
    (OUT / "obj").mkdir(exist_ok=True)

    def obj_of(src):
        return OUT / "obj" / (src.parent.parent.name + "_" + src.parent.name + "_" + src.stem + ".o")

    def one(item):
        src, mine = item
        obj = obj_of(src)
        if obj.exists() and obj.stat().st_mtime >= max(src.stat().st_mtime, newest):
            return None
        extra = ["-fno-sanitize=shift-base"] if "sshcrypto" in src.parts else []
        r = subprocess.run([cc, *san, *(strict if mine else lax), *extra, *inc, "-c", str(src), "-o", str(obj)], capture_output=True, text=True)
        return None if r.returncode == 0 else "%s:\n%s%s" % (src.name, r.stdout, r.stderr)

    with concurrent.futures.ThreadPoolExecutor(max_workers=max(2, (os.cpu_count() or 4) // 2)) as ex:
        errors = [e for e in ex.map(one, srcs) if e]
    if errors:
        raise RuntimeError("build of wstool failed:\n" + "\n".join(errors))
    exe = OUT / "wstool"
    objs = [obj_of(s) for s, _ in srcs]
    if not exe.exists() or any(o.stat().st_mtime > exe.stat().st_mtime for o in objs):
        r = subprocess.run([cc, *san, *map(str, objs), "-lm", "-lpthread", "-o", str(exe)], capture_output=True, text=True)
        if r.returncode != 0:
            raise RuntimeError("link of wstool failed:\n" + r.stdout + r.stderr)
    _EXE = exe
    return exe


def wstool(*args, timeout=120):
    r = subprocess.run([str(build()), *map(str, args)], capture_output=True, text=True, timeout=timeout,
                       env=dict(os.environ, ASAN_OPTIONS="detect_leaks=1"))
    if r.returncode != 0 or "AddressSanitizer" in r.stderr or "runtime error" in r.stderr:
        raise RuntimeError("wstool %s failed (%d):\n%s\n%s" % (" ".join(map(str, args))[:300], r.returncode, r.stdout[-3000:], r.stderr[-3000:]))
    return r.stdout.splitlines()


def one(*args):
    out = wstool(*args)
    assert len(out) == 1, out
    return out[0]


def field(line, name):
    """the value of name=... in an event line (up to the next " word=")"""
    import re
    m = re.search(r"\b%s=(.*?)(?= \w+=|$)" % name, line)
    return m.group(1) if m else None


# ================================================================================================================ RFC 6455's examples

class Rfc6455(unittest.TestCase):
    def test_the_accept_value_of_section_1_3(self):
        self.assertEqual(one("accept", "dGhlIHNhbXBsZSBub25jZQ=="), "s3pPLMBiTxaQ9kYGzzhZRbK+xOo=")
        for _ in range(20):                                           # and SHA-1 + base64 against Python's, for keys of every length
            key = base64.b64encode(os.urandom(random.randint(1, 60))).decode()
            self.assertEqual(one("accept", key), accept_of(key), key)

    def test_a_key_is_sixteen_fresh_random_bytes(self):
        keys = [one("key") for _ in range(4)]
        for k in keys:
            self.assertEqual(len(base64.b64decode(k, validate=True)), 16, k)
            self.assertEqual(len(k), 24)
        self.assertEqual(len(set(keys)), 4)

    def test_the_frames_of_section_5_7(self):
        hello = "Hello".encode().hex()
        self.assertEqual(one("frame", 1, 1, hello), "810548656c6c6f")                           # a single-frame unmasked text message
        self.assertEqual(one("frame", 1, 1, hello, "37fa213d"), "818537fa213d7f9f4d5158")         # ... masked
        self.assertEqual(one("frame", 0, 1, "48656c"), "010348656c")                             # a fragmented unmasked text message
        self.assertEqual(one("frame", 1, 0, "6c6f"), "80026c6f")
        self.assertEqual(one("frame", 1, 9, hello), "890548656c6c6f")                           # unmasked Ping
        self.assertEqual(one("frame", 1, 10, hello, "37fa213d"), "8a8537fa213d7f9f4d5158")       # masked Pong
        self.assertEqual(one("header", 1, 2, 256), "827e0100")                                  # 256 bytes binary in a single unmasked frame
        self.assertEqual(one("header", 1, 2, 65536), "827f0000000000010000")                    # 64 KiB
        self.assertEqual(one("header", 1, 2, 125), "827d")                                      # the shortest forms at the edges
        self.assertEqual(one("header", 1, 2, 126), "827e007e")
        self.assertEqual(one("header", 1, 2, 65535), "827effff")
        self.assertEqual(one("header", 1, 2, 2 ** 40, "01020304"), "82ff000001000000000001020304")

    def test_the_parser_on_the_examples(self):
        self.assertEqual(wstool("parse", "810548656c6c6f"), ["data 1 1 48656c6c6f", "end"])
        self.assertEqual(wstool("parse", "client", "818537fa213d7f9f4d5158"), ["data 1 1 48656c6c6f", "end"])
        self.assertEqual(wstool("parse", "010348656c80026c6f"), ["data 1 0 48656c", "data 1 1 6c6f", "end"])
        # byte by byte, with a ping between the fragments (5.4: control frames may come in the middle of a message)
        out = wstool("parse", "chunk=1", "010348656c" + "890548656c6c6f" + "80026c6f")
        self.assertEqual(out, ["data 1 0 48", "data 1 0 65", "data 1 0 6c", "control 9 48656c6c6f", "data 1 0 6c", "data 1 1 6f", "end"])
        self.assertEqual(wstool("parse", "827e0100" + "ab" * 256)[0], "data 2 1 " + "ab" * 256)
        self.assertEqual(wstool("parse", "8100" + "8800" + "880203e8" + "8a00"),
                         ["data 1 1 -", "control 8 -", "control 8 03e8", "control 10 -", "end"])   # empty text, Close without and with a code, Pong

    def test_the_parser_refuses_what_a_client_must_refuse(self):
        cases = [
            ("818537fa213d7f9f4d5158", 1002, "masked"),                    # a server's frame must not be masked
            ("c10548656c6c6f", 1002, "RSV"),                                # no extension agreed on
            ("830548656c6c6f", 1002, "opcode 3"),
            ("8b00", 1002, "opcode 11"),
            ("09024869", 1002, "fragmented control"),
            ("897e007e" + "00" * 126, 1002, "longer than 125"),
            ("80026c6f", 1002, "without a message"),
            ("0103486565" + "810141", 1002, "new message"),
            ("817e0005" + "48656c6c6f", 1002, "shortest form"),
            ("827f000000000000ffff" + "00" * 0, 1002, "shortest form"),
            ("827f8000000000000001", 1002, "most significant"),
            ("880103", 1002, "one byte"),
            ("880203ed", 1002, "1005"),                                    # 1005 and 1006 are never sent
            ("880203ee", 1002, "1006"),
            ("880203f7", 1002, "1015"),
            ("880403e8ffff", 1007, "reason is not UTF-8"),
            ("8104636166c3", 1007, "not UTF-8"),                           # a sequence cut at the end of the message
            ("8103eda080", 1007, "not UTF-8"),                             # a surrogate
            ("8102c080", 1007, "not UTF-8"),                               # an overlong NUL
        ]
        for frames, code, words in cases:
            out = wstool("parse", frames)
            self.assertTrue(out[-1].startswith("error %d " % code), (frames, out))
            self.assertIn(words, out[-1], (frames, out))
        out = wstool("parse", "max=10", "010641414141414100054141414141")            # 1009: the message, not each frame, is too long
        self.assertEqual(out[0], "data 1 0 414141414141")
        self.assertTrue(out[-1].startswith("error 1009 "), out)
        out = wstool("parse", "max=10", "827f0000000100000000")                       # refused at the header, before any payload
        self.assertEqual(out, ["error 1009 a message longer than the 10 bytes this side takes"])
        self.assertEqual(wstool("parse", "880203e8")[-1], "end")                     # (1000 is fine)
        self.assertEqual(wstool("parse", "88020bb8")[-1], "end")                     # (3000 is fine)

    def test_the_parser_under_random_and_broken_streams(self):
        # 12 000 streams of frames of every kind, broken at random and fed in random pieces, under AddressSanitizer and UBSan: what the
        # parser hands on keeps its promises (wstool's fuzz checks them and fails at the first broken one)
        for seed in (1, 2, 3, 4):
            out = one("fuzz", seed, 3000)
            self.assertTrue(out.startswith("fuzz rounds=3000 "), out)
            self.assertGreater(int(field(out, "refused")), 300, out)
            self.assertGreater(int(field(out, "parsed")), 300, out)

    def test_utf8_in_pieces_against_python(self):
        samples = [b"", b"plain", "Gensokyo \u5e7b\u60f3\u90f7 \U0001F338".encode(), b"\xc0\x80", b"\xe0\x80\x80", b"\xed\xa0\x80", b"\xed\x9f\xbf",
                   b"\xf4\x8f\xbf\xbf", b"\xf4\x90\x80\x80", b"\xf0\x8f\xbf\xbf", b"\xf0\x90\x80\x80", b"\x80", b"\xbf", b"\xc2", b"\xe2\x82",
                   b"\xf5\x80\x80\x80", b"\xff", b"caf\xc3\xa9", b"\xc3\xa9\xc3"]
        rnd = random.Random(6455)
        for _ in range(60):
            samples.append(bytes(rnd.choice([0x41, 0x80, 0xbf, 0xc2, 0xc3, 0xe0, 0xe2, 0xed, 0xf0, 0xf4, 0x9f, 0xa0, 0x90]) for _ in range(rnd.randint(1, 8))))
        for s in samples:
            try:
                s.decode("utf-8")
                valid = True
            except UnicodeDecodeError:
                valid = False
            for cut in sorted({0, len(s) // 2, len(s)}):
                states = one("utf8", s[:cut].hex() or "-", s[cut:].hex() or "-").split()
                ok = states[-1] == "0"
                self.assertEqual(ok, valid, (s, cut, states))

    def test_the_request_of_section_4_1(self):
        out = wstool("request", "http://server.example.com:8080/chat?room=1", "dGhlIHNhbXBsZSBub25jZQ==", "http://example.com", "chat, superchat")
        self.assertEqual(out[0], "GET /chat?room=1 HTTP/1.1")
        lines = set(out[1:])
        for want in ("Host: server.example.com:8080", "Upgrade: websocket", "Connection: Upgrade", "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==",
                     "Sec-WebSocket-Version: 13", "Origin: http://example.com", "Sec-WebSocket-Protocol: chat, superchat"):
            self.assertIn(want, lines)
        self.assertEqual(out[-1], "")
        out = wstool("request", "https://example.org/", "a2V5a2V5a2V5a2V5a2V5aw==", "-", "-")
        self.assertIn("Host: example.org", out)
        self.assertFalse([l for l in out if l.startswith("Origin") or l.startswith("Sec-WebSocket-Protocol")], out)

    def test_the_clients_checks_of_the_answer(self):
        key = "dGhlIHNhbXBsZSBub25jZQ=="
        good = ["Upgrade: websocket", "Connection: Upgrade", "Sec-WebSocket-Accept: s3pPLMBiTxaQ9kYGzzhZRbK+xOo="]
        self.assertEqual(one("check", 101, key, "-", 0, *good), "ok")
        self.assertEqual(one("check", 101, key, "-", 0, "Upgrade: WebSocket", "Connection: keep-alive, upgrade", good[2]), "ok")   # case and lists
        self.assertEqual(one("check", 101, key, "chat, superchat", 1, *good, "Sec-WebSocket-Protocol: superchat"), "ok")
        self.assertEqual(one("check", 101, key, "chat", 0, *good), "ok")                        # RFC 6455: a server may choose none
        refusals = [
            ((200, key, "-", 0, *good), "status 200"),
            ((101, key, "-", 0, good[1], good[2]), "no \"Upgrade: websocket\""),
            ((101, key, "-", 0, "Upgrade: h2c", good[1], good[2]), "no \"Upgrade: websocket\""),
            ((101, key, "-", 0, good[0], "Connection: keep-alive", good[2]), "does not name Upgrade"),
            ((101, key, "-", 0, good[0], good[1]), "no Sec-WebSocket-Accept"),
            ((101, key, "-", 0, good[0], good[1], "Sec-WebSocket-Accept: s3pPLMBiTxaQ9kYGzzhZRbK+xOx="), "not s3pPLMBiTxaQ9kYGzzhZRbK+xOo="),
            ((101, key, "-", 0, *good, good[2]), "(several)"),
            ((101, key, "-", 0, *good, "Sec-WebSocket-Extensions: permessage-deflate"), "extension \"permessage-deflate\""),
            ((101, key, "chat", 0, *good, "Sec-WebSocket-Protocol: superchat"), "which was not offered"),
            ((101, key, "-", 0, *good, "Sec-WebSocket-Protocol: chat"), "none was offered"),
            ((101, key, "chat, superchat", 1, *good), "chose none of the subprotocols"),            # the WHATWG rule, when asked for
            ((101, key, "chat, superchat", 1, *good, "Sec-WebSocket-Protocol: chat, superchat"), "which was not offered"),
        ]
        for args, words in refusals:
            out = one("check", *args)
            self.assertTrue(out.startswith("fail: "), (args, out))
            self.assertIn(words, out, args)

    def test_the_subprotocol_lists_a_client_may_offer(self):
        for ok in ("", "chat", "chat, superchat", "chat,superchat", "v1.json.example.org", "a!#$%&'*+-.^_`|~"):
            self.assertEqual(one("protocols", ok), "1", ok)
        for bad in ("chat, chat", "a b", "a;b", "a\"b", "a(b)", "a/b", "caf\xe9"):
            self.assertEqual(one("protocols", bad), "0", bad)


# ================================================================================================================ connections

class Connections(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.srv = WsServer()

    @classmethod
    def tearDownClass(cls):
        cls.srv.close()

    def client(self, path, *steps, timeout=120):
        return wstool("client", self.srv.url(path), *steps, timeout=timeout)

    def closed(self, out):
        lines = [l for l in out if l.startswith("close ")]
        self.assertEqual(len(lines), 1, out)
        return lines[0]

    def test_echo_of_text_binary_and_a_long_message_in_fragments(self):
        before = len(self.srv.records)
        out = self.client("/echo", "send:Hello, Gensokyo", "bin:00ff10", "send:", "big:200000", "expect:4", "close:1000:done", "end")
        self.assertTrue(out[0].startswith("open protocol=- status=101"), out)
        msgs = [l for l in out if l.startswith("message ")]
        self.assertEqual(msgs[0], "message text 15 Hello, Gensokyo")
        self.assertTrue(msgs[1].startswith("message binary 3 ") and msgs[1].endswith(" 00ff10"), msgs)
        self.assertEqual(msgs[2], "message text 0 ")
        big = [l for l in out if l.startswith("send 0 200000 ")][0]
        self.assertEqual(field(msgs[3], "sum"), field(big, "sum"), out)                                  # the long one came back whole
        self.assertIn("buffered=200018", big)                                                         # (all four queued: counted until they are on the wire)
        self.assertIn("close code=1000 clean=1 failed=0 sent=1000", self.closed(out))
        rec = self.srv.records[before]
        self.assertEqual(rec["close"], (1000, "done"))
        self.assertFalse(rec["unmasked"], "every frame of the client is masked")
        frames = [f for f in rec["frames"] if f[0] in (0, 2) and f[2] > 1000]
        self.assertEqual([(f[0], f[1]) for f in frames], [(2, 0), (0, 0), (0, 0), (0, 1)])        # 200000 bytes: 64 KiB fragments
        self.assertEqual(rec["headers"]["sec-websocket-version"], "13")
        self.assertEqual(rec["headers"]["upgrade"], "websocket")

    def test_fragments_and_a_ping_from_the_server(self):
        before = len(self.srv.records)
        out = self.client("/frag", "expect:2", "close:1000", "end")
        msgs = [l for l in out if l.startswith("message ")]
        self.assertEqual(msgs[0], "message text 15 Hello, Gensokyo")
        self.assertTrue(msgs[1].startswith("message binary 6 ") and msgs[1].endswith(" 000102fdfeff"), msgs)
        self.assertEqual(self.srv.records[before]["pongs"], [b"in-between"])                      # answered between the fragments

    def test_ping_and_pong(self):
        before = len(self.srv.records)
        out = self.client("/ping?data=marisa", "expect:1", "ping:reimu", "send:after", "expect:2", "close:1000", "end")
        msgs = [l for l in out if l.startswith("message ")]
        self.assertEqual(msgs[:2], ["message text 14 pong ok marisa", "message text 5 after"])
        self.assertEqual(self.srv.records[before]["pings"], [b"reimu"])

    def test_close_codes_both_ways(self):
        out = self.client("/echo", "close:4000:sayonara", "end")
        self.assertIn("close code=4000 clean=1 failed=0 sent=4000 reason=-", self.closed(out))   # the server echoed the code, no reason
        out = self.client("/close?code=4001&reason=the%20shrine%20closes", "end")
        self.assertIn("closing 4001 the shrine closes", out)
        self.assertIn("close code=4001 clean=1 failed=0 sent=4001 reason=the shrine closes", self.closed(out))
        before = len(self.srv.records)
        out = self.client("/close", "end")                                                         # an empty Close: 1005, answered with an empty one
        self.assertIn("close code=1005 clean=1 failed=0 sent=1005", self.closed(out))
        self.assertEqual(self.srv.records[before]["close"], (None, ""))
        out = self.client("/close?after=1&code=1001", "send:one", "end")
        self.assertIn("message text 3 one", out)
        self.assertIn("close code=1001 clean=1", self.closed(out))

    def test_broken_frames_fail_the_connection_with_the_right_code(self):
        want = {"masked": 1002, "rsv": 1002, "opcode": 1002, "badutf8": 1007, "badutf8frag": 1007, "longcontrol": 1002, "fragcontrol": 1002,
                "closeone": 1002, "closecode": 1002, "closeutf8": 1007, "nonminimal": 1002, "topbit": 1002, "cont": 1002, "newmsg": 1002}
        for kind, code in want.items():
            before = len(self.srv.records)
            out = self.client("/broken?kind=" + kind, "end")
            self.assertIn("message text 6 before", out, kind)
            line = self.closed(out)
            self.assertIn("close code=1006 clean=0 failed=1 sent=%d" % code, line, (kind, out))
            time.sleep(0.2)
            self.assertEqual(self.srv.records[before]["close"], (code, ""), kind)
        out = self.client("/broken?kind=big&n=70000", "--max=65536", "end")
        self.assertIn("sent=1009", self.closed(out))
        self.assertIn("longer than the 65536 bytes", self.closed(out))

    def test_refused_handshakes(self):
        out = self.client("/reject?status=403", "end")
        self.assertIn("status 403 instead of 101", self.closed(out))
        self.assertIn("failed=1", self.closed(out))
        for kind, words in (("accept", "Sec-WebSocket-Accept is"), ("noupgrade", "no \"Upgrade: websocket\""), ("noconnection", "does not name Upgrade"),
                            ("ext", "extension \"permessage-deflate\""), ("proto", "\"nobody-asked\""), ("twoaccept", "(several)")):
            out = self.client("/bad?kind=" + kind, "end")
            self.assertFalse([l for l in out if l.startswith("open")], (kind, out))
            self.assertIn(words, self.closed(out), kind)
        out = self.client("/proto", "--protocols=chat, superchat", "expect:1", "close:1000", "end")
        self.assertTrue(out[0].startswith("open protocol=chat "), out)
        out = self.client("/proto?none=1", "--protocols=chat", "--require", "end")
        self.assertIn("chose none of the subprotocols offered (chat)", self.closed(out))
        out = self.client("/proto?pick=xmpp", "--protocols=chat", "end")
        self.assertIn("\"xmpp\", which was not offered", self.closed(out))
        out = wstool("client", "ws://127.0.0.1:1/echo", "end")                                     # nobody listens
        self.assertTrue(out[0].startswith("refused -102 "), out)
        out = wstool("client", "ws://no-such-host.invalid/echo", "end")
        self.assertTrue(out[0].startswith("refused -101 "), out)
        out = wstool("client", "ftp://127.0.0.1/", "end")
        self.assertTrue(out[0].startswith("refused -100 "), out)
        out = wstool("client", self.srv.url("/echo#frag"), "end")
        self.assertIn("no fragment", out[0])
        out = wstool("client", self.srv.url("/echo"), "--protocols=a, a", "end")
        self.assertIn("not distinct tokens", out[0])

    def test_slow_and_silent_servers(self):
        t0 = time.time()
        out = self.client("/slow?never=1&delay=20", "--hs-timeout=1500", "end")
        self.assertIn("did not complete the WebSocket handshake within 1 s", self.closed(out))
        self.assertLess(time.time() - t0, 10)
        t0 = time.time()
        out = self.client("/slow?trickle=1", "--hs-timeout=2000", "end")                           # a byte every 0.2 s: the deadline is the whole header's
        self.assertIn("within 2 s", self.closed(out))
        self.assertLess(time.time() - t0, 10)
        out = self.client("/slow?delay=1", "send:late but fine", "expect:1", "close:1000", "end")
        self.assertIn("message text 13 late but fine", out)
        t0 = time.time()
        out = self.client("/noclose", "--close-timeout=1000", "send:x", "expect:1", "close:1000", "end")
        line = self.closed(out)
        self.assertIn("close code=1006 clean=0 failed=0 sent=1000", line)                           # no answer to the Close: not clean, not failed
        self.assertIn("closing handshake did not finish within 1000 ms", line)
        self.assertLess(time.time() - t0, 10)
        out = self.client("/drop?after=1", "send:bye", "end")
        self.assertIn("close code=1006 clean=0 failed=1", self.closed(out))
        self.assertIn("without a closing handshake", self.closed(out))

    def test_origin_and_extra_header_lines(self):
        out = self.client("/headers", "--origin=http://shrine.test", "--header=Cookie: sid=1", "expect:1", "close:1000", "end")
        msg = [l for l in out if l.startswith("message text ")][0]
        h = json.loads(msg.split(" ", 3)[3])
        self.assertEqual(h["origin"], "http://shrine.test")
        self.assertEqual(h["cookie"], "sid=1")
        self.assertEqual(h["connection"], "Upgrade")
        self.assertEqual(len(base64.b64decode(h["sec-websocket-key"])), 16)
        out = self.client("/headers", "--header=Bad Name: x", "end")
        self.assertIn("malformed", out[0])

    def test_wss_with_a_checked_certificate(self):
        try:
            from test_browser import make_certs
            good = make_certs(REPO / "build" / "ws-tls" / "good", ["127.0.0.1"])
            other = make_certs(REPO / "build" / "ws-tls" / "other", ["127.0.0.1"], ca_name="Another CA")
        except ImportError:
            self.skipTest("python3 cryptography is needed to make test certificates")
        ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        ctx.load_cert_chain(good[1], good[2])
        srv = WsServer(ctx)
        try:
            out = wstool("client", srv.url("/echo", "wss"), "--ca=%s" % good[0], "send:secret", "big:100000", "expect:2", "close:1000", "end")
            self.assertTrue(out[0].startswith("open protocol=- status=101 tls=1"), out)
            self.assertIn("message text 6 secret", out)
            big = [l for l in out if l.startswith("send 0 100000 ")][0]
            self.assertEqual(field(big, "sum"), [field(l, "sum") for l in out if l.startswith("message binary 100000")][0])
            self.assertIn("close code=1000 clean=1", self.closed(out))
            out = wstool("client", srv.url("/echo", "wss"), "--ca=%s" % other[0], "end")
            self.assertFalse([l for l in out if l.startswith("open")], out)
            self.assertIn("certificate", self.closed(out))
        finally:
            srv.close()


if __name__ == "__main__":
    unittest.main()
