#!/usr/bin/env python3
"""Host tests of a page's WebSockets in Kyouko's browser (the WHATWG WebSockets standard over libhttp's RFC 6455 client: the prelude's
WebSocket class, user/bin/browser/websocket.c and wsconn.c): the events and their order, text, ArrayBuffer, typed arrays and Blobs
both ways, binaryType, bufferedAmount, subprotocols, close codes and reasons, failures (error before close), the cookies of the
handshake by the jar's rules, its Origin, mixed content, and the page's budget (connections, a message too big, a flood).

The pages come from a local HTTP server (A, http://127.0.0.1:port), the WebSockets from the tests' own server (tests/host/wsserver.py,
Python's standard library only), which records what went over the wire. Everything runs through tests/host/browsertool.c, built by
test_browser.py with AddressSanitizer and UBSan.

    python tools/hosttest.py discover -s tests/host -p "test_browser_ws.py" -v
"""
import json
import socket
import ssl
import sys
import time
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))

from test_browser import session, answers, last, REPO, make_certs  # noqa: E402
from test_browser_net import Site  # noqa: E402
from wsserver import WsServer  # noqa: E402

PAGE = b"<!doctype html><html><head><meta charset='utf-8'><title>WS page</title></head><body><p id=out>waiting</p></body></html>"


def js(lines):
    return answers(lines, "js")


def routes():
    return {
        "/ws.html": lambda s: (200, [("Content-Type", "text/html; charset=utf-8")], PAGE),
        "/cookies.html": lambda s: (200, [("Content-Type", "text/html; charset=utf-8"), ("Set-Cookie", "sid=1; Path=/"),
                                          ("Set-Cookie", "strict=2; SameSite=Strict; Path=/"), ("Set-Cookie", "hidden=3; HttpOnly; Path=/")], PAGE),
    }


class WsBase(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.a = Site(routes(), "127.0.0.1")
        cls.ws = WsServer()
        cls.wsb = "ws://127.0.0.1:%d" % cls.ws.port

    @classmethod
    def tearDownClass(cls):
        cls.a.close()
        cls.ws.close()

    def run_page(self, steps, page="/ws.html", **env):
        script = "size 400 300\ngo %s%s\nwait 10\n%s\n" % (self.a.base, page, steps.replace("@WS@", self.wsb).replace("@A@", self.a.base))
        return session(script, **env)

    def rec(self, path, before):
        return [r for r in self.ws.records[before:] if r["path"] == path]


class Api(WsBase):
    def test_messages_both_ways_and_the_order_of_events(self):
        before = len(self.ws.records)
        out = self.run_page("""js var log = []; var ws = new WebSocket("@WS@/echo"); log.push(ws.readyState, ws.url, ws.binaryType, JSON.stringify(ws.protocol), ws.bufferedAmount, WebSocket.OPEN, ws.CLOSED); "ok"
js ws.onopen = e => { log.push("open " + ws.readyState + " " + e.isTrusted + " " + (e instanceof Event)); ws.send("Hello, Gensokyo \\u5e7b"); ws.send(new Uint8Array([1, 2, 255]).buffer); ws.send(new Uint8Array([9, 8, 7, 6]).subarray(1, 3)); ws.send(new Blob(["blob!"])); ws.send(""); }; "set"
js var n = 0; ws.addEventListener("message", e => { n++; var d = e.data; log.push(n + ":" + (typeof d === "string" ? "text " + d + " " + d.length : d instanceof Blob ? "blob " + d.size : d instanceof ArrayBuffer ? "ab " + Array.from(new Uint8Array(d)).join(",") : "?") + " " + e.origin + " " + (e instanceof MessageEvent)); if (n === 2) ws.binaryType = "arraybuffer"; if (n === 5) ws.close(1000, "sayonara"); }); "set"
js ws.onclose = e => log.push("close " + e.code + " " + JSON.stringify(e.reason) + " " + e.wasClean + " " + ws.readyState + " " + (e instanceof CloseEvent)); ws.onerror = () => log.push("error"); "set"
run 3000
js log.join(" | ")""")
        r = js(out)[-1].split(" | ")
        self.assertEqual(r[:7], ["0", self.wsb + "/echo", "blob", '""', "0", "1", "3"], out)
        self.assertEqual(r[7], "open 1 true true")
        o = self.wsb.replace("ws://", "ws://")
        self.assertEqual(r[8], "1:text Hello, Gensokyo 幻 17 %s true" % o)
        self.assertEqual(r[9], "2:blob 3 %s true" % o)
        self.assertEqual(r[10], "3:ab 8,7 %s true" % o)
        self.assertEqual(r[11], "4:ab 98,108,111,98,33 %s true" % o)
        self.assertEqual(r[12], "5:text  0 %s true" % o)
        self.assertEqual(r[13], 'close 1000 "" true 3 true')                       # the server echoes the code, without a reason
        self.assertEqual(len(r), 14, r)
        rec = self.rec("/echo", before)[0]
        self.assertEqual(rec["headers"]["origin"], self.a.base)
        self.assertEqual(rec["close"], (1000, "sayonara"))
        self.assertFalse(rec["unmasked"])
        self.assertEqual([m[1] for m in rec["messages"]], ["Hello, Gensokyo 幻".encode(), b"\x01\x02\xff", b"\x08\x07", b"blob!", b""])

    def test_url_protocols_and_the_exceptions_the_standard_names(self):
        out = self.run_page("""js var t = []; function err(f) { try { f(); return "no error"; } catch (e) { return e.name; } }
js t.push(err(() => new WebSocket("ftp://127.0.0.1/")), err(() => new WebSocket("@WS@/echo#x")), err(() => new WebSocket("@WS@/echo", ["a", "a"])), err(() => new WebSocket("@WS@/echo", "a b")), err(() => new WebSocket("@WS@/echo", ["ok", "a;b"])), err(() => new WebSocket())); "ok"
js var p = new WebSocket("@WS@/proto", ["chat", "superchat"]); p.onopen = () => { t.push("proto " + p.protocol); p.close(); }; "ok"
js var h = new WebSocket("@WS@/echo".replace("ws:", "http:")); t.push(h.url.slice(0, 5)); h.onopen = () => { t.push("http mapped open"); h.close(); }; "ok"
js var none = new WebSocket("@WS@/proto?none=1", "chat"); none.onerror = () => t.push("none error"); none.onclose = e => t.push("none close " + e.code + " " + e.wasClean); "ok"
js var c = new WebSocket("@WS@/slow?delay=1"); t.push(err(() => c.send("too soon")), c.readyState); "ok"
run 2500
js t.push(err(() => p.close(999)), err(() => p.close(1000, "x".repeat(124))), err(() => p.close(2999)), err(() => p.close(5000)), err(() => p.close(1000, "\\u5e7b".repeat(42))), err(() => p.close(3000.5, "\\u5e7b".repeat(41)))); t.join(" | ")
console""")
        r = js(out)[-1].split(" | ")
        self.assertEqual(r[:6], ["SyntaxError"] * 5 + ["TypeError"], out)
        self.assertEqual(r[6], "ws://")
        self.assertEqual(r[7:9], ["InvalidStateError", "0"])
        self.assertIn("proto chat", r)
        self.assertIn("http mapped open", r)
        self.assertIn("none error", r)
        self.assertIn("none close 1006 false", r)
        self.assertEqual(r[-6:], ["InvalidAccessError", "SyntaxError", "InvalidAccessError", "InvalidAccessError", "SyntaxError", "no error"])
        self.assertIn("chose none of the subprotocols offered", last(out, "console"))

    def test_close_codes_failures_and_errors_before_close(self):
        before = len(self.ws.records)
        s = socket.socket()                                              # a port nobody listens on (port 1 would be a bad port: Ports)
        s.bind(("127.0.0.1", 0))
        closed = s.getsockname()[1]
        s.close()
        out = self.run_page("""js var ev = []; function watch(name, url) { var w = new WebSocket(url); ["open", "error", "close"].forEach(t => w.addEventListener(t, e => ev.push(name + " " + t + (t === "close" ? " " + e.code + " " + JSON.stringify(e.reason) + " " + e.wasClean : "")))); return w; }
js watch("server", "@WS@/close?code=4001&reason=the%20shrine%20closes"); watch("utf8", "@WS@/broken?kind=badutf8"); watch("reject", "@WS@/reject"); watch("drop", "@WS@/drop"); watch("nobody", "ws://127.0.0.1:@CLOSED@/"); "ok"
js var early = watch("early", "@WS@/slow?delay=2"); early.close(); ev.push("early state " + early.readyState); "ok"
run 4000
js ev.sort().join(" | ")
console""".replace("@CLOSED@", str(closed)))
        r = js(out)[-1].split(" | ")
        self.assertIn("server open", r)
        self.assertIn('server close 4001 "the shrine closes" true', r)
        self.assertNotIn("server error", r)
        for name in ("utf8", "reject", "drop", "nobody", "early"):
            self.assertIn(name + " error", r, (name, r))
            self.assertIn(name + ' close 1006 "" false', r, (name, r))
        self.assertIn("early state 2", r)
        self.assertNotIn("reject open", r)
        log = last(out, "console")
        self.assertIn("failed", log)
        self.assertIn("not UTF-8", log)
        self.assertIn("status 403 instead of 101", log)
        time.sleep(0.5)
        self.assertEqual(self.rec("/broken", before)[0]["close"], (1007, ""))       # the browser failed it with 1007
        self.assertEqual(self.rec("/close", before)[0]["close"], (4001, ""))        # ... and answered the server's Close with its code

    def test_buffered_amount(self):
        out = self.run_page("""js var b = []; var ws = new WebSocket("@WS@/echo"); ws.onopen = () => { ws.send("x".repeat(100000)); ws.send(new Uint8Array(1000)); b.push(ws.bufferedAmount); b.push(ws.bufferedAmount); }; ws.onmessage = () => {}; "ok"
run 1500
js b.push(ws.bufferedAmount); ws.close(); "ok"
run 1500
js b.push(ws.readyState, ws.bufferedAmount); ws.send("abc"); ws.send(new Uint8Array(7)); b.push(ws.bufferedAmount); b.join(" ")""")
        self.assertEqual(js(out)[-1], "101000 101000 0 3 0 10", out)        # grows at once, goes down at a later turn, grows for ever after the close

    def test_navigation_closes_with_going_away(self):
        before = len(self.ws.records)
        out = self.run_page("""js var ws = new WebSocket("@WS@/echo"); ws.onopen = () => ws.send("here"); "ok"
run 1500
go @A@/ws.html
wait 10
run 1000""")
        time.sleep(1)
        rec = self.rec("/echo", before)[0]
        self.assertEqual(rec["messages"], [("text", b"here")], out)
        self.assertEqual(rec["close"], (1001, ""), out)


class Cookies(WsBase):
    def test_the_handshake_carries_the_jars_cookies_and_the_answers_are_kept(self):
        out = self.run_page("""js var hd = null; var ws = new WebSocket("@WS@/headers"); ws.onmessage = e => { hd = JSON.parse(e.data); ws.close(); }; "ok"
js var ck = new WebSocket("@WS@/cookie?set=" + encodeURIComponent("fromws=4; Path=/")); ck.onopen = () => ck.close(); "ok"
js var cross = null; var x = new WebSocket("@WS@/headers".replace("127.0.0.1", "localhost")); x.onmessage = e => { cross = JSON.parse(e.data); x.close(); }; "ok"
run 2500
js [hd.cookie, hd.origin, hd["sec-websocket-version"], cross.cookie === undefined ? "(none)" : cross.cookie, cross.origin].join(" | ")
js document.cookie""", page="/cookies.html")
        r = js(out)
        cookie, origin, version, cross, xorigin = r[-2].split(" | ")
        self.assertEqual(sorted(cookie.split("; ")), ["hidden=3", "sid=1", "strict=2"], out)     # same site: HttpOnly and Strict ones go too
        self.assertEqual(origin, self.a.base)
        self.assertEqual(version, "13")
        self.assertEqual(cross, "(none)", out)                                                    # another site: none of 127.0.0.1's
        self.assertEqual(xorigin, self.a.base)
        self.assertIn("fromws=4", r[-1])                                                          # the 101's Set-Cookie went into the jar
        self.assertNotIn("hidden", r[-1])


class Ports(WsBase):
    def test_the_ports_of_other_protocols_are_never_asked(self):
        # the Fetch standard's bad ports (2.9): a WebSocket's handshake or a no-cors POST of text/plain to an SMTP or IRC port would be
        # read there as commands; nothing is connected, and a navigation there is an error page of its own
        out = self.run_page("""js var r = []; try { new WebSocket("ws://127.0.0.1:25/"); r.push("opened"); } catch (e) { r.push(e.name); } fetch("http://127.0.0.1:25/x", {mode: "no-cors", method: "POST", body: "HELO shrine"}).then(() => r.push("sent"), e => r.push(e.name)); "ok"
run 1500
js r.join(" ")
wsopen ws://127.0.0.1:6667/
console
go http://127.0.0.1:25/
wait 10
title""")
        self.assertEqual(js(out)[-1], "SecurityError TypeError", out)
        self.assertTrue(last(out, "wsopen").startswith("refused: SecurityError: port 6667 belongs to another protocol"), out)
        self.assertIn("port 25 belongs to another protocol", last(out, "console"))
        self.assertEqual(last(out, "title"), "That gate belongs to another shrine")


class Security(unittest.TestCase):
    """An https page (TLS with a test CA): ws: is refused (mixed content), wss: works; the C checks hold without the prelude."""

    @classmethod
    def setUpClass(cls):
        try:
            import cryptography  # noqa: F401
        except ImportError:
            raise unittest.SkipTest("python3 cryptography is needed to make test certificates")
        import http.server
        import threading
        from test_browser_net import Recorder
        cls.certs = make_certs(REPO / "build" / "browser-ws-tls", ["127.0.0.1"])
        cls.httpd = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Recorder)
        cls.httpd.daemon_threads = True
        cls.httpd.routes = {"/secure.html": lambda s: (200, [("Content-Type", "text/html")], PAGE)}
        cls.httpd.seen = []
        ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        ctx.load_cert_chain(str(cls.certs[1]), str(cls.certs[2]))
        cls.httpd.socket = ctx.wrap_socket(cls.httpd.socket, server_side=True)
        cls.base = "https://127.0.0.1:%d" % cls.httpd.server_address[1]
        threading.Thread(target=cls.httpd.serve_forever, daemon=True).start()
        wctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        wctx.load_cert_chain(str(cls.certs[1]), str(cls.certs[2]))
        cls.wss = WsServer(wctx)
        cls.ws = WsServer()
        cls.plain_site = Site(routes(), "127.0.0.1")

    @classmethod
    def tearDownClass(cls):
        cls.httpd.shutdown()
        cls.httpd.server_close()
        cls.wss.close()
        cls.ws.close()
        cls.plain_site.close()

    def test_mixed_content_is_refused_and_wss_works(self):
        before = len(self.ws.records)
        out = session("""size 400 300
go %s/secure.html
wait 20
lock
js var r = []; try { new WebSocket("ws://127.0.0.1:%d/echo"); r.push("opened"); } catch (e) { r.push(e.name); } "ok"
js var s = new WebSocket("wss://127.0.0.1:%d/echo"); s.onopen = () => s.send("secret"); s.onmessage = e => { r.push("wss " + e.data + " " + e.origin); s.close(); }; s.onclose = e => r.push("closed " + e.wasClean); "ok"
run 3000
js r.join(" | ")
wsopen ws://127.0.0.1:%d/echo
wsopen wss://127.0.0.1:%d/echo#frag
wsopen ftp://127.0.0.1/
wsopen wss://127.0.0.1:%d/echo a a
console""" % (self.base, self.ws.port, self.wss.port, self.ws.port, self.wss.port, self.wss.port), SSL_CERT_FILE=str(self.certs[0]))
        self.assertTrue(last(out, "lock").startswith("secure"), out)
        self.assertEqual(js(out)[-1], "SecurityError | wss secret wss://127.0.0.1:%d | closed true" % self.wss.port, out)
        w = answers(out, "wsopen")
        self.assertTrue(w[0].startswith("refused: SecurityError: ") and "mixed content" in w[0], w)   # the C side, without the prelude
        self.assertTrue(w[1].startswith("refused: SyntaxError: ") and "fragment" in w[1], w)
        self.assertTrue(w[2].startswith("refused: SyntaxError: "), w)
        self.assertTrue(w[3].startswith("refused: SyntaxError: ") and "distinct tokens" in w[3], w)
        time.sleep(0.3)
        self.assertEqual(len([r for r in self.ws.records[before:] if r["path"] == "/echo"]), 0, "no ws: connection was made from the https page")

    def test_a_certificate_the_roots_do_not_know_fails_the_connection(self):
        other = make_certs(REPO / "build" / "browser-ws-tls-other", ["127.0.0.1"], ca_name="Another CA")
        out = session("""size 400 300
go %s/ws.html
wait 10
js var r = []; var s = new WebSocket("wss://127.0.0.1:%d/echo"); s.onopen = () => r.push("open"); s.onerror = () => r.push("error"); s.onclose = e => r.push("close " + e.code); "ok"
run 3000
js r.join(" | ")
console""" % (self.plain_site.base, self.wss.port), SSL_CERT_FILE=str(other[0]))
        self.assertEqual(js(out)[-1], "error | close 1006", out)
        self.assertIn("certificate", last(out, "console"))


class Budget(WsBase):
    def test_connections_a_message_too_big_and_a_flood(self):
        out = self.run_page("""js var st = {open: 0, error: 0, close: 0}; var socks = []; for (var i = 0; i < 20; i++) { var w = new WebSocket("@WS@/echo"); ["open", "error", "close"].forEach(t => w.addEventListener(t, () => st[t]++)); socks.push(w); } "ok"
run 2500
js [st.open, st.error, st.close].join(" ")
js socks.forEach(w => w.close()); "ok"
run 1500
js [st.close, socks.filter(w => w.readyState === 3).length].join(" ")
js var big = []; var bw = new WebSocket("@WS@/big?n=9000000"); bw.onmessage = () => big.push("message"); bw.onerror = () => big.push("error"); bw.onclose = e => big.push("close " + e.code + " " + e.wasClean); "ok"
js var count = 0, last = -1, order = true; var fl = new WebSocket("@WS@/flood?n=3000&size=20"); fl.onmessage = e => { var k = parseInt(e.data, 10); if (k !== last + 1) order = false; last = k; count++; }; "ok"
run 6000
js big.join(",")
js [count, order].join(" ")
console""")
        r = js(out)
        self.assertEqual(r[1], "16 4 4", out)                             # 16 open (the browser's limit), 4 failed at once
        self.assertEqual(r[3], "20 20", out)                              # all closed: the page may open new ones
        self.assertEqual(r[-2], "error,close 1006 false", out)            # 9 MB > 8 MiB: failed (with 1009: test_websocket.py sees the code)
        self.assertEqual(r[-1], "3000 true", out)                         # a flood arrives whole and in order
        log = last(out, "console")
        self.assertIn("has 16 WebSockets open already", log)
        self.assertIn("longer than the 8388608 bytes", log)

    def test_a_flood_for_a_slow_handler_is_handed_over_in_slices(self):
        # 200 messages at once for a handler that takes 30 ms each: 6 s of handlers, more than one turn of the loop may give a page (its
        # 5 s budget); handed over 100 ms at a time, all of them run and the page's scripts are not stopped. (The default budget: a
        # shorter one is spent by a loaded PC's parsing and painting of the page's first turn, before any script runs.)
        out = self.run_page("""js var count = 0, turns = 0; var fl = new WebSocket("@WS@/flood?n=200&size=10"); fl.onmessage = e => { var t = Date.now(); while (Date.now() - t < 30) {} count++; }; setInterval(() => turns++, 10); "ok"
run 40000
js [count, turns > 20].join(" ")
console""")
        self.assertEqual(js(out)[-1], "200 true", out)
        self.assertNotIn("was stopped", last(out, "console"))


if __name__ == "__main__":
    unittest.main()
