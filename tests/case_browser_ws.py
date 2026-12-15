"""WebSockets in Kyouko's browser in the guest (docs/BROWSER.md "WebSocket"): a page served by the host over QEMU's user networking opens
WebSockets to the tests' own server on the host (tests/host/wsserver.py: Python's standard library only), through the real window, the
real network stack and libtls: echo of text and binary, a message the server sends in fragments with a ping between them, a long
message both ways, a close code from the server, a broken frame (the browser fails the connection with 1007), a slow server, and wss:
with a certificate the guest is given. The page logs one line per check ("ws NAME ok ...") and turns its box green when all passed.

The host half (the protocol against RFC 6455's examples, the API's details, the budget) is tests/host/test_websocket.py and
tests/host/test_browser_ws.py.
"""
import sys
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent / "host"))

from harness import test, scaled  # noqa: E402
from case_browser import guest, start_browser, wait_log, wait_pixel, GREEN  # noqa: E402
import test_browser_net as tbn  # noqa: E402
from wsserver import WsServer  # noqa: E402

WS_DEMO = """<!doctype html><html><head><meta charset="utf-8"><title>WS demo</title>
<style>body{margin:0} #box{position:absolute;left:300px;top:20px;width:100px;height:100px;background:#c8102e}</style></head><body>
<div id="box"></div>
<script>
var base = "ws://" + location.hostname + ":@PORT@", left = 6, bad = 0;
function done(name, ok, detail) {
  console.log("ws " + name + " " + (ok ? "ok" : "FAIL") + " " + detail);
  if (!ok) bad++;
  if (--left === 0 && !bad) { document.getElementById("box").style.background = "#00aa00"; console.log("ws all passed"); }
}
var e = new WebSocket(base + "/echo"), got = [];
e.binaryType = "arraybuffer";
e.onopen = function () { e.send("hello from the guest"); e.send(new Uint8Array([1, 2, 3, 250]).buffer); };
e.onmessage = function (m) {
  got.push(typeof m.data === "string" ? m.data : Array.from(new Uint8Array(m.data)).join(","));
  if (got.length === 2) e.close(1000, "done");
};
e.onclose = function (c) { done("echo", got.join("|") === "hello from the guest|1,2,3,250" && c.code === 1000 && c.wasClean, got.join("|") + " " + c.code + " " + c.wasClean); };
var f = new WebSocket(base + "/frag");
f.onmessage = function (m) { done("fragments", m.data === "Hello, Gensokyo", JSON.stringify(m.data)); f.close(); };
var big = new WebSocket(base + "/echo"), sent = new Uint8Array(300000);
for (var i = 0; i < sent.length; i++) sent[i] = (i * 7) & 255;
big.binaryType = "arraybuffer";
var tl = 0;
big.onopen = function () { tl = Date.now(); big.send(sent); };
big.onmessage = function (m) {
  var a = new Uint8Array(m.data), same = a.length === sent.length;
  for (var k = 0; same && k < a.length; k += 997) if (a[k] !== sent[k]) same = false;
  done("long", same, a.length + " bytes there and back in " + (Date.now() - tl) + " ms");
  big.close();
};
var c = new WebSocket(base + "/close?code=4001&reason=the%20shrine%20closes");
c.onclose = function (ev) { done("server-close", ev.code === 4001 && ev.reason === "the shrine closes" && ev.wasClean, ev.code + " " + ev.reason + " " + ev.wasClean); };
var b = new WebSocket(base + "/broken?kind=badutf8"), berr = false;
b.onerror = function () { berr = true; };
b.onclose = function (ev) { done("broken", berr && ev.code === 1006 && !ev.wasClean, berr + " " + ev.code); };
var s = new WebSocket(base + "/slow?delay=2"), t0 = Date.now();
s.onopen = function () { s.send("late"); };
s.onmessage = function (m) { done("slow", m.data === "late" && Date.now() - t0 >= 1500, Date.now() - t0); s.close(); };
</script></body></html>"""

WSS_DEMO = """<!doctype html><html><head><meta charset="utf-8"><title>WSS demo</title></head><body><script>
var w = new WebSocket("wss://10.0.2.2:@PORT@/echo");
w.onopen = function () { w.send("over tls"); };
w.onmessage = function (m) { console.log("wss " + m.data + " " + m.origin); w.close(); };
w.onerror = function () { console.log("wss error"); };
</script></body></html>"""


@test
def browser_websocket_echo_fragments_close_and_errors():
    """WebSockets from a page in the guest to the tests' own server on the host: echo, fragments and a ping, a long message, the
    server's close code, a broken frame failed with 1007, a slow server; the box turns green when every check passed"""
    ws = WsServer()
    routes = tbn.routes_a()
    routes["/ws.html"] = lambda s: (200, [("Content-Type", "text/html; charset=utf-8")], WS_DEMO.replace("@PORT@", str(ws.port)).encode())
    site = tbn.Site(routes, "127.0.0.1")
    try:
        with guest("t-browser-ws") as (vm, g):
            start_browser(g, "http://10.0.2.2:%d/ws.html" % site.httpd.server_address[1])
            wait_log(g, r'browser: loaded .*"WS demo"', what="(the page did not load)")
            log = wait_log(g, r"browser: console log: ws all passed|ws \w+ FAIL", timeout=120, what="(the WebSocket checks did not finish)")
            for name in ("echo", "fragments", "long", "server-close", "broken", "slow"):
                assert "ws %s ok" % name in log, "the check %s did not pass:\n%s" % (name, log[-2000:])
            print("\n".join(l for l in log.splitlines() if "console log: ws " in l))
            assert wait_pixel(g, 350, 70, GREEN), "the page did not turn its box green"
            g.shot("ws-done")
            time.sleep(scaled(1))
            echo = [r for r in ws.records if r["path"] == "/echo" and r["messages"] and r["messages"][0][0] == "text"]
            assert echo and echo[0]["close"] == (1000, "done") and not echo[0]["unmasked"], [r["close"] for r in ws.records]
            assert echo[0]["headers"].get("origin") == "http://10.0.2.2:%d" % site.httpd.server_address[1], echo[0]["headers"]
            broken = [r for r in ws.records if r["path"] == "/broken"]
            assert broken and broken[0]["close"] == (1007, ""), [r["close"] for r in broken]
            assert [r for r in ws.records if r["path"] == "/frag"][0]["pongs"] == [b"in-between"]
    finally:
        site.close()
        ws.close()


@test
def browser_websocket_wss_with_the_guests_roots():
    """wss: from the guest: the certificate is checked against a root store the guest is given (SSL_CERT_FILE), and refused without it"""
    import ssl
    try:
        import cryptography  # noqa: F401
    except ImportError:
        print("skipped: the Python cryptography package is needed to make test certificates")
        return
    from case_browser import BUILD
    from test_browser import make_certs
    certs = make_certs(BUILD / "ws-guest-tls", ["10.0.2.2", "127.0.0.1"])
    ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    ctx.load_cert_chain(str(certs[1]), str(certs[2]))
    wss = WsServer(ctx)
    routes = tbn.routes_a()
    routes["/wss.html"] = lambda s: (200, [("Content-Type", "text/html; charset=utf-8")], WSS_DEMO.replace("@PORT@", str(wss.port)).encode())
    routes["/ca.pem"] = lambda s: (200, [("Content-Type", "application/x-pem-file")], Path(certs[0]).read_bytes())
    site = tbn.Site(routes, "127.0.0.1")
    port = site.httpd.server_address[1]
    try:
        with guest("t-browser-wss") as (vm, g):
            g.sh("fetch -q -O /tmp/ca.pem http://10.0.2.2:%d/ca.pem" % port, timeout=60)
            start_browser(g, "http://10.0.2.2:%d/wss.html" % port, env="SSL_CERT_FILE=/tmp/ca.pem")
            log = wait_log(g, r"browser: console log: wss (over tls|error)", timeout=90, what="(the wss: connection did not finish)")
            assert "browser: console log: wss over tls wss://10.0.2.2:%d" % wss.port in log, log[-1500:]
            g.key("q", ctrl=True)
            time.sleep(2)
            start_browser(g, "http://10.0.2.2:%d/wss.html" % port, env="SSL_CERT_FILE=/nonexistent.pem")
            log = wait_log(g, r"browser: console log: wss (over tls|error)", timeout=90, what="(the refused wss: connection did not end)")
            assert "browser: console log: wss error" in log, log[-1500:]
            assert "no usable bundle" in log or "trusted" in log, log[-1500:]
    finally:
        site.close()
        wss.close()
