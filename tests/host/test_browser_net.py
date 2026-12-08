#!/usr/bin/env python3
"""Host tests of what a page's scripts do with the network and storage (user/bin/browser/net.c, storage.c, the loader's cookie jar and
libhttp's methods and cookie.c): fetch() and XMLHttpRequest (GET, POST, headers, JSON, forms, abort, errors, redirects), the CORS rules
(refusals, simple requests, preflights, exposed headers, the request modes), cookies (RFC 6265: HttpOnly hidden from document.cookie,
SameSite, credentials) and localStorage/sessionStorage (persistence across a restart of the browser, the quota, opaque origins).

Two local servers stand for two sites: A (http://127.0.0.1:port, the page's origin) and B (http://localhost:port, another site). They
record every request, headers and body included, so the tests can say what went over the wire. Everything runs through
tests/host/browsertool.c, built by test_browser.py with AddressSanitizer and UBSan.

    python tools/hosttest.py discover -s tests/host -p "test_browser_net.py" -v
"""
import hashlib
import http.server
import json
import re
import shutil
import sys
import tempfile
import threading
import time
import unittest
from pathlib import Path
from urllib.parse import parse_qs, urlparse

sys.path.insert(0, str(Path(__file__).resolve().parent))

from test_browser import session, answers, last  # noqa: E402

PAGE = """<!doctype html><html><head><meta charset="utf-8"><title>Net page</title></head><body>
<form id="f"><input name="who" value="Reimu Hakurei"><input name="role" value="shrine maiden"><input type="checkbox" name="tea" checked>
<input type="checkbox" name="coffee"><select name="drink"><option>green</option><option selected>barley</option></select>
<textarea name="note">two
lines</textarea><input type="submit" name="go" value="Send"></form>
<form id="pf" method="post" action="/echo" style="position:absolute;left:400px;top:300px"><input name="who" value="Reimu &amp; Marisa">
<input type="submit" id="ps" value="Post it" style="width:100px;height:30px"></form>
<p id="out">waiting</p></body></html>"""


class Recorder(http.server.BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def log_message(self, *args):
        pass

    def _any(self):
        n = int(self.headers.get("Content-Length") or 0)
        body = self.rfile.read(n) if n else b""
        seen = {"method": self.command, "path": self.path, "headers": {k.lower(): v for k, v in self.headers.items()}, "body": body}
        self.server.seen.append(seen)
        route = self.server.routes.get(self.path.split("?")[0])
        status, hdrs, data = (404, [("Content-Type", "text/plain")], b"no such thing") if route is None else route(seen)
        self.send_response(status)
        for k, v in hdrs:
            self.send_header(k, v)
        self.send_header("Content-Length", str(len(data)))
        self.send_header("Connection", "close")
        self.end_headers()
        if self.command != "HEAD":
            self.wfile.write(data)

    do_GET = do_POST = do_PUT = do_OPTIONS = do_DELETE = do_HEAD = _any


class Site:
    def __init__(self, routes, host):
        self.httpd = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Recorder)
        self.httpd.daemon_threads = True
        self.httpd.routes = routes
        self.httpd.seen = []
        self.base = "http://%s:%d" % (host, self.httpd.server_address[1])
        threading.Thread(target=self.httpd.serve_forever, daemon=True).start()

    @property
    def seen(self):
        return self.httpd.seen

    def close(self):
        self.httpd.shutdown()
        self.httpd.server_close()


def as_json(obj, extra=()):
    return 200, [("Content-Type", "application/json")] + list(extra), json.dumps(obj).encode()


def echo(seen, extra=()):
    h = seen["headers"]
    return as_json({"method": seen["method"], "body": seen["body"].decode("utf-8", "replace"), "type": h.get("content-type", ""),
                    "cookie": h.get("cookie", ""), "origin": h.get("origin", ""), "xok": h.get("x-ok", ""), "kyouko": h.get("x-kyouko", "")}, extra)


def slow(seen):
    time.sleep(3)
    return 200, [("Content-Type", "text/plain")], b"late"


def goto(seen):
    """/goto?to=URL: a redirect to anywhere (what an open redirect on the page's own origin does)"""
    return 302, [("Location", parse_qs(urlparse(seen["path"]).query).get("to", ["/"])[0])], b""


def routes_a():
    return {
        "/page.html": lambda s: (200, [("Content-Type", "text/html; charset=utf-8")], PAGE.encode()),
        "/data.json": lambda s: as_json({"name": "Reimu", "count": 3}, [("X-Secret", "s")]),
        "/echo": echo,
        "/set-cookies": lambda s: (200, [("Content-Type", "text/html"), ("Set-Cookie", "plain=1; Path=/"), ("Set-Cookie", "secret=2; HttpOnly; Path=/"),
                                         ("Set-Cookie", "strict=3; SameSite=Strict; Path=/")], b"<title>Cookies set</title>"),
        "/redirect-post": lambda s: (303, [("Location", "/echo")], b""),
        "/goto": goto,
        "/slow": slow,
        "/missing": lambda s: (404, [("Content-Type", "text/plain")], b"gone"),
    }


def routes_b():
    def allow(s, extra=()):
        return [("Access-Control-Allow-Origin", s["headers"].get("origin", ""))] + list(extra)

    def cors_put(s):
        if s["method"] == "OPTIONS":
            return 204, allow(s, [("Access-Control-Allow-Methods", "PUT"), ("Access-Control-Allow-Headers", "X-Kyouko")]), b""
        return echo(s, allow(s))

    def cors_deny(s):
        if s["method"] == "OPTIONS":
            return 204, allow(s), b""
        return echo(s, allow(s))

    def cors_cred(s):
        return echo(s, allow(s, [("Access-Control-Allow-Credentials", "true"), ("Set-Cookie", "b=1; SameSite=None; Secure; Path=/"),
                                 ("Set-Cookie", "lax=1; SameSite=Lax; Path=/")]))

    return {
        "/nocors.json": lambda s: as_json({"from": "B"}),
        "/cors.json": lambda s: as_json({"from": "B"}, allow(s, [("X-Hidden", "1"), ("X-Shown", "2"), ("Access-Control-Expose-Headers", "X-Shown")])),
        "/cors-star.json": lambda s: as_json({"from": "B"}, [("Access-Control-Allow-Origin", "*")]),
        "/echo-star": lambda s: echo(s, [("Access-Control-Allow-Origin", "*")]),
        "/cors-put": cors_put,
        "/cors-deny": cors_deny,
        "/cors-cred.json": cors_cred,
    }


def js(lines):
    return answers(lines, "js")


class NetBase(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.a = Site(routes_a(), "127.0.0.1")
        cls.b = Site(routes_b(), "localhost")

    @classmethod
    def tearDownClass(cls):
        cls.a.close()
        cls.b.close()

    def run_page(self, steps, wait_ms=2500, **env):
        script = "size 800 600\ngo %s/page.html\nwait 10\n%s\n" % (self.a.base, steps.replace("@B@", self.b.base).replace("@A@", self.a.base))
        return session(script, **env)


class Fetch(NetBase):
    def test_json_status_and_headers(self):
        out = self.run_page("""js fetch("/data.json").then(r => { window.st = [r.status, r.ok, r.type, r.headers.get("content-type"), r.headers.get("x-secret")].join("|"); return r.json(); }).then(j => window.v = j.name + j.count, e => window.v = "error " + e)
js fetch("/missing").then(r => r.text().then(t => window.m = [r.status, r.ok, r.statusText, t].join("|")))
run 2000
js st
js v
js m""")
        r = js(out)
        self.assertEqual(r[-3], "200|true|basic|application/json|s", out)
        self.assertEqual(r[-2], "Reimu3", out)
        self.assertEqual(r[-1], "404|false|Not Found|gone", out)

    def test_post_a_form_and_json_with_fetch(self):
        out = self.run_page("""js const f = document.getElementById("f"); fetch("/echo", {method: "POST", body: new FormData(f)}).then(r => r.json()).then(j => window.mp = j); fetch("/echo", {method: "POST", body: new URLSearchParams(new FormData(f))}).then(r => r.json()).then(j => window.ue = j); fetch("/echo", {method: "POST", headers: {"Content-Type": "application/json", "Cookie": "forged=1", "X-Ok": "yes"}, body: JSON.stringify({a: 1})}).then(r => r.json()).then(j => window.jj = j)
run 2000
js [mp.method, mp.type.split(";")[0], mp.body.indexOf('name="who"') >= 0, mp.body.indexOf("Reimu Hakurei") >= 0, mp.body.indexOf('name="coffee"') < 0].join("|")
js ue.type + "|" + ue.body
js [jj.type, jj.body, jj.cookie.indexOf("forged") < 0, jj.xok, jj.origin].join("|")""")
        r = js(out)
        self.assertEqual(r[-3], "POST|multipart/form-data|true|true|true", out)
        self.assertEqual(r[-2], "application/x-www-form-urlencoded;charset=UTF-8|who=Reimu+Hakurei&role=shrine+maiden&tea=on&drink=barley&note=two%0Alines", out)
        self.assertEqual(r[-1], 'application/json|{"a":1}|true|yes|' + self.a.base, out)          # a POST carries Origin even to its own origin
        posts = [s for s in self.a.seen if s["method"] == "POST" and s["path"] == "/echo"]
        self.assertTrue(any(s["headers"].get("content-type", "").startswith("multipart/form-data; boundary=") for s in posts), posts)
        self.assertFalse(any("forged" in s["headers"].get("cookie", "") for s in posts))

    def test_cross_origin_refusals_cors_and_preflight(self):
        before = len(self.b.seen)
        out = self.run_page("""js fetch("@B@/nocors.json").then(r => window.n1 = "allowed " + r.status, e => window.n1 = e.name)
js fetch("@B@/cors.json").then(r => { window.c1 = [r.type, r.headers.get("x-hidden"), r.headers.get("x-shown"), r.headers.get("content-type")].join("|"); return r.json(); }).then(j => window.c2 = j.from)
js fetch("@B@/cors-star.json").then(r => r.json()).then(j => window.c3 = j.from)
js fetch("@B@/cors-put", {method: "PUT", headers: {"X-Kyouko": "1"}, body: "hi"}).then(r => r.json()).then(j => window.p1 = j.method + " " + j.body + " " + j.kyouko, e => window.p1 = "refused")
js fetch("@B@/cors-deny", {method: "PUT", body: "no"}).then(r => window.d1 = "allowed", e => window.d1 = "refused")
js fetch("@B@/cors.json", {mode: "same-origin"}).then(r => window.s1 = "allowed", e => window.s1 = "refused")
js fetch("@B@/nocors.json", {mode: "no-cors"}).then(r => r.text().then(t => window.o1 = [r.type, r.status, t.length].join("|")), e => window.o1 = "error")
js fetch("@B@/cors-star.json", {credentials: "include"}).then(r => window.w1 = "allowed", e => window.w1 = "refused")
run 3000
js [n1, c1, c2, c3, p1, d1, s1, o1, w1].join(" / ")
console""")
        self.assertEqual(js(out)[-1], "TypeError / cors||2|application/json / B / B / PUT hi 1 / refused / refused / opaque|0|0 / refused", out)
        log = last(out, "console")
        self.assertIn("refused: the answer has no Access-Control-Allow-Origin header", log)
        self.assertIn("does not allow the method PUT", log)
        self.assertIn("a wildcard does not allow credentials", log)
        seen = [(s["method"], s["path"]) for s in self.b.seen[before:]]
        self.assertIn(("OPTIONS", "/cors-put"), seen)
        self.assertLess(seen.index(("OPTIONS", "/cors-put")), seen.index(("PUT", "/cors-put")))
        self.assertIn(("OPTIONS", "/cors-deny"), seen)
        self.assertNotIn(("PUT", "/cors-deny"), seen)                                     # the preflight said no: the request never went
        self.assertEqual(seen.count(("GET", "/cors.json")), 1, seen)                        # mode same-origin: refused before any request
        pre = [s for s in self.b.seen[before:] if s["method"] == "OPTIONS" and s["path"] == "/cors-put"][0]["headers"]
        self.assertEqual(pre.get("access-control-request-method"), "PUT")
        self.assertEqual(pre.get("access-control-request-headers"), "x-kyouko")
        self.assertEqual(pre.get("origin"), self.a.base)
        self.assertNotIn("cookie", pre)

    def test_abort_bad_schemes_and_redirects(self):
        out = self.run_page("""js var ac = new AbortController(); fetch("/slow", {signal: ac.signal}).then(r => window.a1 = "done", e => window.a1 = e.name); ac.abort()
js fetch("file:///etc/passwd").then(r => window.f1 = "read", e => window.f1 = e.name)
js fetch("/redirect-post", {method: "POST", body: "x"}).then(r => { window.rd = r.redirected + " " + r.url.split("/").pop(); return r.json(); }).then(j => window.r1 = j.method + "|" + j.body)
js fetch("data:application/json,%7B%22d%22%3A5%7D").then(r => r.json()).then(j => window.dd = j.d)
js try { new Request("/x", {method: "TRACE"}); window.t1 = "allowed" } catch (e) { window.t1 = e.name }
js [new TextEncoder().encode("\\u5e7b").length, new TextDecoder().decode(new TextEncoder().encode("Gensokyo \\u5e7b")) === "Gensokyo \\u5e7b"].join("|")
run 1500
js [a1, f1, rd, r1, dd, t1].join(" / ")""")
        r = js(out)
        self.assertEqual(r[-2], "3|true", out)
        self.assertEqual(r[-1], "AbortError / TypeError / true echo / GET| / 5 / TypeError", out)

    def test_redirects_to_another_origin(self):
        # A request to the page's own origin that a redirect leads to B is judged by where it ended (Fetch 4.4): an open redirect
        # on A must not let the page read B. Cookies: B's Lax cookie is in the jar (set by a navigation), b=1 is SameSite=None.
        before = len(self.b.seen)
        out = self.run_page("""js fetch("@B@/cors-cred.json", {credentials: "include"}).then(r => window.c0 = r.status)
run 1500
go @B@/cors-cred.json
wait 10
go @B@/cors-star.json
wait 10
go @A@/page.html
wait 10
js var to = u => "/goto?to=" + encodeURIComponent("@B@" + u); fetch(to("/nocors.json")).then(r => window.g1 = "read " + r.type, e => window.g1 = e.name)
js fetch(to("/echo-star")).then(r => r.json().then(j => window.g2 = [r.type, r.redirected, j.method, j.cookie, j.origin === "@A@"].join(",")), e => window.g2 = e.name)
js fetch(to("/nocors.json"), {mode: "same-origin"}).then(r => window.g3 = "read", e => window.g3 = e.name)
js fetch(to("/nocors.json"), {mode: "no-cors"}).then(r => window.g4 = r.type + " " + r.status, e => window.g4 = e.name)
js var gx = new XMLHttpRequest(); gx.onload = () => window.g5 = "load"; gx.onerror = () => window.g5 = "error"; gx.open("GET", to("/nocors.json")); gx.send()
js fetch(to("/cors-cred.json"), {credentials: "include"}).then(r => r.json().then(j => window.g6 = [r.type, j.cookie, j.origin === "@A@"].join(",")), e => window.g6 = e.name)
run 3000
js [g1, g2, g3, g4, g5, g6].join(" / ")
console""")
        self.assertEqual(js(out)[-1], "TypeError / cors,true,GET,,true / TypeError / opaque 0 / error / cors,b=1,true", out)
        log = last(out, "console")
        self.assertIn("a redirect to another origin, which this request may not follow", log)     # mode same-origin: refused before B is asked (review F5)
        nav = [s["headers"] for s in self.b.seen[before:] if s["path"] == "/cors-star.json"]
        self.assertIn("lax=1", nav[0].get("cookie", ""), nav)                     # the navigation: B's Lax cookie is in the jar
        hop = [s["headers"] for s in self.b.seen[before:] if s["path"] == "/echo-star"]
        self.assertNotIn("cookie", hop[0], hop)                                     # credentials same-origin: none on the hop to B
        self.assertEqual(hop[0].get("origin"), self.a.base, hop)                    # a CORS request from there on: it names its origin
        cred = [s["headers"] for s in self.b.seen[before:] if s["path"] == "/cors-cred.json"]
        self.assertEqual(cred[-1].get("cookie"), "b=1", cred)                      # include: b=1, not the Lax one (that hop is cross-site)


class Forms(NetBase):
    def test_a_form_that_posts(self):
        before = len(self.a.seen)
        out = self.run_page("""click @ps
wait 10
url
html
back
wait 10
js document.getElementById("pf").submit(); "submitted"
wait 10
html""")
        self.assertTrue(answers(out, "url")[0].endswith("/echo"), out)
        page = answers(out, "html")
        for text in (page[0], page[-1]):
            self.assertIn('"method": "POST"', text)
            self.assertIn("who=Reimu+%26+Marisa", text)
            self.assertIn('"type": "application/x-www-form-urlencoded"', text)
        posts = [s for s in self.a.seen[before:] if s["method"] == "POST" and s["path"] == "/echo"]
        self.assertEqual(len(posts), 2, [(s["method"], s["path"]) for s in self.a.seen[before:]])
        self.assertEqual(posts[0]["body"], b"who=Reimu+%26+Marisa")
        self.assertEqual(posts[0]["headers"].get("origin"), self.a.base)


class Xhr(NetBase):
    def test_xhr(self):
        out = self.run_page("""js var x = new XMLHttpRequest(); window.states = []; x.onreadystatechange = () => states.push(x.readyState); x.responseType = "json"; x.onload = () => window.xr = [x.status, x.response.name, x.getResponseHeader("Content-Type"), x.getAllResponseHeaders().indexOf("x-secret: s") >= 0].join("|"); x.open("GET", "/data.json"); x.send()
js var y = new XMLHttpRequest(); y.open("POST", "/echo"); y.setRequestHeader("X-Ok", "xhr"); y.setRequestHeader("Cookie", "no=1"); y.onload = () => { var j = JSON.parse(y.responseText); window.yr = [j.xok, j.body, j.type, j.cookie.indexOf("no=1") < 0].join("|"); }; y.send("payload")
js var z = new XMLHttpRequest(); window.zev = []; ["loadstart", "abort", "error", "load", "loadend"].forEach(t => z.addEventListener(t, () => zev.push(t))); z.open("GET", "/slow"); z.send(); z.abort(); window.zst = z.readyState
js var w = new XMLHttpRequest(); w.onerror = () => window.we = "error " + w.status; w.onload = () => window.we = "load"; w.open("GET", "@B@/nocors.json"); w.send()
js var v = new XMLHttpRequest(); v.timeout = 300; v.ontimeout = () => window.vt = "timeout"; v.open("GET", "/slow"); v.send()
js try { var s = new XMLHttpRequest(); s.open("GET", "/data.json", false); window.sync = "allowed" } catch (e) { window.sync = e.name }
run 2500
js [states.join(","), xr, yr, zev.join(","), zst, we, vt, sync].join(" / ")""")
        self.assertEqual(js(out)[-1], "1,2,3,4 / 200|Reimu|application/json|true / xhr|payload|text/plain;charset=UTF-8|true / loadstart,abort,loadend / 0 / "
                                      "error 0 / timeout / InvalidAccessError", out)


class Cookies(NetBase):
    def test_cookies_http_only_and_same_site(self):
        before_a = len(self.a.seen)
        out = session("""size 800 600
go %s/set-cookies
wait 10
go %s/page.html
wait 10
js document.cookie
js document.cookie = "js=4"; document.cookie = "evil=1; HttpOnly"; document.cookie = "secret=overwritten"; document.cookie
js fetch("/echo").then(r => r.json()).then(j => window.ck = j.cookie)
js fetch("%s/cors-cred.json", {credentials: "include"}).then(r => r.json()).then(j => { window.b1 = j.cookie; return fetch("%s/cors-cred.json", {credentials: "include"}); }).then(r => r.json()).then(j => window.b2 = j.cookie)
js fetch("%s/cors-star.json").then(r => window.b3 = r.status)
run 2500
js ck
js "[" + b1 + "] [" + b2 + "]"
""" % (self.a.base, self.a.base, self.b.base, self.b.base, self.b.base))
        r = js(out)
        self.assertEqual(r[0], "plain=1; strict=3", "document.cookie shows HttpOnly cookies")
        self.assertEqual(r[1], "plain=1; strict=3; js=4", "a script set an HttpOnly cookie or replaced one")
        jar = r[-2]
        for c in ("plain=1", "secret=2", "strict=3", "js=4"):
            self.assertIn(c, jar)
        self.assertNotIn("evil", jar)
        self.assertNotIn("overwritten", jar)
        self.assertEqual(r[-1], "[] [b=1]", "a cross-site fetch with credentials: b=1 (SameSite=None; Secure) kept, lax=1 refused, A's cookies not sent")
        nav = [s for s in self.a.seen[before_a:] if s["method"] == "GET" and s["path"] == "/page.html"]
        self.assertTrue(nav and "secret=2" in nav[-1]["headers"].get("cookie", ""), "the navigation did not carry the HttpOnly cookie")
        star = [s for s in self.b.seen if s["path"] == "/cors-star.json"]
        self.assertTrue(star and "b=1" not in star[-1]["headers"].get("cookie", ""), "credentials same-origin sent cookies to another origin")


class Hostile(NetBase):
    def test_floods_and_oversized_things(self):
        # under AddressSanitizer and UBSan: more requests than a page may have in flight, a thousand cookies from a script, a cookie
        # over the size limit, a big storage item that starts with a lone surrogate, a request cancelled while its preflight runs
        out = self.run_page("""js var ac = new AbortController(); fetch("@B@/cors-put", {method: "PUT", body: "x", signal: ac.signal}).catch(e => window.pa = e.name); ac.abort(); "aborted"
js window.errs = 0; window.done = 0; for (let i = 0; i < 100; i++) fetch("/data.json").then(() => done++, () => errs++); "started"
js for (let i = 0; i < 1000; i++) document.cookie = "c" + i + "=" + "v".repeat(100); document.cookie.split("; ").length
js document.cookie = "big=" + "x".repeat(5000); document.cookie.indexOf("big=")
js localStorage.setItem("k", "\\ud800" + "y".repeat(100000)); [localStorage.getItem("k").length, localStorage.getItem("k").charCodeAt(0).toString(16)].join(" ")
run 3000
js [done, errs, pa].join(" ")
js localStorage.clear(); localStorage.length""")
        r = js(out)
        self.assertEqual(r[-1], "0", out)                                           # (and an empty store leaves no file behind)
        r = r[:-1]
        self.assertEqual(r[2], "50", out)                                          # 50 cookies per domain; the oldest went
        self.assertEqual(r[3], "-1", out)                                           # name and value over 4096 bytes: refused
        self.assertEqual(r[4], "100001 fffd", out)                                  # (the lone surrogate comes back as U+FFFD)
        self.assertEqual(r[-1], "64 36 AbortError", out)                            # 64 in flight at most (the aborted one gave its place back)


UPLOAD_FORM = """<!doctype html><html><head><meta charset="utf-8"><title>Upload</title></head><body>
<form id="uf" method="post" action="/upload" enctype="multipart/form-data"><input name="title" value="Offering &amp; prayer">
<input type="file" name="doc" id="doc" style="position:absolute;left:10px;top:100px;width:200px;height:30px">
<input type="submit" id="send" value="Send" style="position:absolute;left:10px;top:200px;width:100px;height:30px"></form></body></html>"""


def parse_multipart(seen):
    """the parts of a multipart/form-data request: name, file name, type, size and a hash of the bytes (and the text of a field)"""
    ctype = seen["headers"].get("content-type", "")
    boundary = ctype.split("boundary=", 1)[1].encode() if "boundary=" in ctype else b"-"
    parts = []
    for chunk in seen["body"].split(b"--" + boundary)[1:]:
        if chunk.startswith(b"--"):
            break
        head, _, data = chunk[2:].partition(b"\r\n\r\n")
        data = data[:-2]
        h = head.decode("utf-8", "replace")
        name = re.search(r'; name="([^"]*)"', h).group(1)
        fn = re.search(r'filename="([^"]*)"', h)
        ct = re.search(r"Content-Type: ([^\r\n]*)", h)
        parts.append({"name": name, "filename": fn.group(1) if fn else None, "type": ct.group(1) if ct else None, "size": len(data),
                      "sha": hashlib.sha256(data).hexdigest()[:16], "text": None if fn else data.decode("utf-8", "replace")})
    return ctype.split(";")[0], parts


class Uploads(NetBase):
    """Blob, File and FormData uploads (the File API, HTML 4.10.21.8): from scripts, and from a form with enctype=multipart/form-data"""

    @classmethod
    def setUpClass(cls):
        super().setUpClass()
        cls.a.httpd.routes["/upload-form.html"] = lambda s: (200, [("Content-Type", "text/html; charset=utf-8")], UPLOAD_FORM.encode())
        cls.a.httpd.routes["/upload"] = lambda s: as_json({"ok": True})
        cls.a.httpd.routes["/blob.bin"] = lambda s: (200, [("Content-Type", "application/x-kyouko")], bytes(range(256)))
        cls.dir = Path(tempfile.mkdtemp(prefix="kyouko-upload-"))
        cls.data = bytes(range(256)) * 2
        cls.file = cls.dir / "shrine data.bin"
        cls.file.write_bytes(cls.data)

    @classmethod
    def tearDownClass(cls):
        super().tearDownClass()
        shutil.rmtree(cls.dir, ignore_errors=True)

    def uploads(self, since):
        return [parse_multipart(s) for s in self.a.seen[since:] if s["path"] == "/upload" and s["method"] == "POST"]

    def test_blob_and_file(self):
        out = self.run_page("""js var b = new Blob(["h\\u00e9llo", new Uint8Array([33]), new Blob(["?"])], {type: "Text/Plain"}); [b.size, b.type, b instanceof Blob, Object.prototype.toString.call(b)].join(" ")
js b.slice(1, 3).text().then(t => window.sl = t); b.slice(-2).arrayBuffer().then(a => window.tail = new Uint8Array(a).join(",")); "sliced"
js var f = new File(["x"], "a.txt", {type: "text/plain", lastModified: 5}); [f.name, f.size, f.lastModified, f instanceof Blob, f.slice(0, 1) instanceof File].join(" ")
js fetch("/blob.bin").then(r => r.blob()).then(x => window.rb = x.size + " " + x.type); var x = new XMLHttpRequest(); x.responseType = "blob"; x.onload = () => window.xb = x.response.size + " " + x.response.type; x.open("GET", "/blob.bin"); x.send(); "asked"
run 1500
js [sl, tail, rb, xb].join(" | ")""")
        r = js(out)
        self.assertEqual(r[0], "8 text/plain true [object Blob]", out)
        self.assertEqual(r[2], "a.txt 1 5 true false", out)
        self.assertEqual(r[-1], "é | 33,63 | 256 application/x-kyouko | 256 application/x-kyouko", out)

    def test_formdata_with_files_from_a_script(self):
        before = len(self.a.seen)
        out = self.run_page("""js var bytes = new Uint8Array(256); for (var i = 0; i < 256; i++) bytes[i] = i; var fd = new FormData(); fd.append("who", "Reimu"); fd.append("file", new File([bytes, bytes], "two\\"quotes\\".bin", {type: "application/octet-stream"})); fd.append("blob", new Blob(["plain words"], {type: "text/plain"})); fd.append("named", new Blob(["x"]), "chosen.txt"); [fd.get("file").name, fd.get("blob").name, fd.get("named").name].join(" ")
js fetch("/upload", {method: "POST", body: fd}).then(r => window.done = r.status); fetch("/upload", {method: "POST", body: new Blob(["{}"], {type: "application/json"})}); "sent"
run 1500
js done""")
        self.assertEqual(js(out)[0], 'two"quotes".bin blob chosen.txt', out)
        ups = [u for u in self.uploads(before) if u[0] == "multipart/form-data"]          # (the two requests may arrive in either order)
        ctype, parts = ups[0]
        self.assertEqual([(p["name"], p["filename"], p["type"], p["size"]) for p in parts],
                         [("who", None, None, 5), ("file", "two%22quotes%22.bin", "application/octet-stream", 512), ("blob", "blob", "text/plain", 11),
                          ("named", "chosen.txt", "application/octet-stream", 1)], parts)
        self.assertEqual(parts[1]["sha"], hashlib.sha256(self.data).hexdigest()[:16])   # the bytes, all 256 values, exactly
        blob_post = [s for s in self.a.seen[before:] if s["path"] == "/upload" and s["headers"].get("content-type") == "application/json"]
        self.assertTrue(blob_post and blob_post[0]["body"] == b"{}", "a Blob body did not go with its type")

    def test_a_form_that_sends_a_file(self):
        before = len(self.a.seen)
        out = session("""size 800 600
go %s/upload-form.html
wait 10
js window.ch = []; document.getElementById("doc").addEventListener("change", e => ch.push(e.target.files.length + " " + e.target.files[0].name + " " + e.target.files[0].size)); document.getElementById("doc").files.length
pick %s
click @doc
js ch.join()
js var fd = new FormData(document.getElementById("uf")); fetch("/upload", {method: "POST", body: fd}).then(r => window.sent = r.status); "sent"
run 1000
click @send
wait 10""" % (self.a.base, self.file))
        r = js(out)
        self.assertEqual(r[0], "0", out)                                                # nothing chosen yet
        self.assertEqual(r[1], "1 shrine data.bin 512", out)                           # the change event saw the file
        ups = self.uploads(before)
        self.assertEqual(len(ups), 2, ups)
        for ctype, parts in ups:                                                        # sent by a script, then by the form itself
            self.assertEqual(ctype, "multipart/form-data")
            self.assertEqual(parts[0]["name"], "title")
            self.assertEqual(parts[0]["text"], "Offering & prayer")
            f = [p for p in parts if p["name"] == "doc"][0]
            self.assertEqual((f["filename"], f["type"], f["size"], f["sha"]), ("shrine data.bin", "application/octet-stream", 512, hashlib.sha256(self.data).hexdigest()[:16]))

    def test_a_form_without_a_chosen_file(self):
        before = len(self.a.seen)
        out = session("size 800 600\ngo %s/upload-form.html\nwait 10\npick %s\njs document.getElementById(\"doc\").click(); document.getElementById(\"doc\").files.length\n"
                      "console\nclick @send\nwait 10\n" % (self.a.base, self.file))
        self.assertEqual(js(out)[0], "0", out)                                          # input.click() without the person's click: no dialog
        self.assertIn("without a click of the person: refused", last(out, "console"), out)
        ctype, parts = self.uploads(before)[0]
        self.assertEqual([(p["name"], p["filename"], p["type"], p["size"]) for p in parts],
                         [("title", None, None, 17), ("doc", "", "application/octet-stream", 0)], parts)


class CookieFile(unittest.TestCase):
    """the cookies that outlive the browser: kept in a file (loader.c), read back by the next start"""

    @classmethod
    def setUpClass(cls):
        routes = routes_a()
        routes["/keep"] = lambda s: (200, [("Content-Type", "text/html"), ("Set-Cookie", "keep=1; Max-Age=3600; Path=/"), ("Set-Cookie", "session=1; Path=/"),
                                           ("Set-Cookie", "gone=1; Max-Age=0"), ("Set-Cookie", "old=1; Expires=Wed, 21 Oct 2015 07:28:00 GMT"),
                                           ("Set-Cookie", "http=2; HttpOnly; Max-Age=3600; SameSite=Strict; Path=/"),
                                           ("Set-Cookie", "far=1; Max-Age=999999999; Path=/")], b"<title>Kept</title>")
        cls.a = Site(routes, "127.0.0.1")
        cls.dir = Path(tempfile.mkdtemp(prefix="kyouko-cookies-"))

    @classmethod
    def tearDownClass(cls):
        cls.a.close()
        shutil.rmtree(cls.dir, ignore_errors=True)

    def test_kept_across_restarts(self):
        f = self.dir / "sub" / "cookies.txt"
        out = session("""size 800 600
go %s/keep
wait 10
js document.cookie = "tab=a\\tb; Max-Age=600"; document.cookie
""" % self.a.base, BROWSER_COOKIE_FILE=str(f))
        self.assertIn("tab=a\tb", js(out)[0], out)
        text = f.read_text()
        lines = [l.split("\t") for l in text.splitlines() if not l.startswith("#")]
        names = {l[7]: l for l in lines}
        self.assertEqual(sorted(names), ["far", "http", "keep", "tab"], text)          # no session cookie, nothing expired
        self.assertEqual(names["http"][:7][3:6], ["0", "1", "strict"], text)          # (secure, http-only, same-site)
        self.assertEqual(names["tab"][8], "a\\tb", text)                               # a tab inside a field is written \t
        self.assertLessEqual(int(names["far"][6]), time.time() + 400 * 86400 + 60, text)   # at most 400 days away (RFC 6265bis)
        before = len(self.a.seen)
        session("size 800 600\ngo %s/echo\nwait 10\n" % self.a.base, BROWSER_COOKIE_FILE=str(f))
        sent = [s["headers"].get("cookie", "") for s in self.a.seen[before:] if s["path"] == "/echo"][0]
        self.assertEqual(sorted(sent.split("; ")), ["far=1", "http=2", "keep=1", "tab=a\tb"], sent)

    def test_a_damaged_or_hand_edited_file(self):
        f = self.dir / "edited.txt"
        f.write_text("# a comment\n127.0.0.1\t1\t/\t0\t0\tlax\t%d\tgood\tyes\n127.0.0.1\t1\t/\t0\t0\tlax\t1000\tstale\tx\n"
                     "not a cookie at all\n127.0.0.1\t1\t/\t0\t0\tlax\tsoon\tbad\tx\n" % (time.time() + 3600))
        before = len(self.a.seen)
        out = session("size 800 600\ngo %s/page.html\nwait 10\nconsole\njs document.cookie = \"new=1; Max-Age=60\"; document.cookie\n" % self.a.base,
                      BROWSER_COOKIE_FILE=str(f))
        sent = [s["headers"].get("cookie", "") for s in self.a.seen[before:] if s["path"] == "/page.html"][0]
        self.assertEqual(sent, "good=yes")                                             # the expired one is swept, the damaged ones skipped
        self.assertIn("2 lines of %s are not cookies" % f, " ".join(out), out)
        text = f.read_text()
        self.assertIn("\tgood\tyes", text)
        self.assertIn("\tnew\t1", text)
        self.assertNotIn("stale", text)                                                # the next write leaves the expired one out
        self.assertNotIn("not a cookie", text)


class Storage(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.a = Site(routes_a(), "127.0.0.1")
        cls.dir = Path(tempfile.mkdtemp(prefix="kyouko-storage-"))

    @classmethod
    def tearDownClass(cls):
        cls.a.close()
        shutil.rmtree(cls.dir, ignore_errors=True)

    def test_local_storage_counts_across_restarts(self):
        step = """size 800 600
go %s/page.html
wait 10
js localStorage.counter = Number(localStorage.getItem("counter") || 0) + 1; localStorage.setItem("greeting", "\\u5e7b\\u60f3\\u90f7 \\"quoted\\""); localStorage.counter
""" % self.a.base
        first = session(step, BROWSER_STORAGE_DIR=str(self.dir))
        second = session(step, BROWSER_STORAGE_DIR=str(self.dir))
        self.assertEqual(js(first)[0], "1", first)
        self.assertEqual(js(second)[0], "2", second)
        files = list(self.dir.glob("*.json"))
        self.assertEqual(len(files), 1, files)
        self.assertEqual(files[0].name, "http%3A%2F%2F127.0.0.1%3A%d.json".replace("%d", str(self.a.httpd.server_address[1])))
        data = json.loads(files[0].read_text())
        self.assertEqual(data, {"counter": "2", "greeting": "幻想郷 \"quoted\""})

    def test_session_storage_quota_and_opaque_origins(self):
        out = session("""size 800 600
go %s/page.html
wait 10
js sessionStorage.setItem("a", "1"); sessionStorage.b = "2"; [sessionStorage.length, sessionStorage.getItem("b"), sessionStorage.a, Object.keys(sessionStorage).join(","), "a" in sessionStorage, sessionStorage.key(5)].join("|")
js sessionStorage.removeItem("a"); delete sessionStorage.b; sessionStorage.length
js try { localStorage.setItem("big", "x".repeat(600)); window.q = "stored" } catch (e) { window.q = e.name + " " + e.code } q + " " + localStorage.length
js localStorage.setItem("small", "y".repeat(100)); localStorage.length
go data:text/html,<title>opaque</title><p>x
wait 5
js try { localStorage.length; "allowed" } catch (e) { e.name }
""" % self.a.base, BROWSER_STORAGE_DIR=str(self.dir / "quota"), BROWSER_STORAGE_QUOTA="1000")
        r = js(out)
        self.assertEqual(r[0], "2|2|1|a,b|true|", out)
        self.assertEqual(r[1], "0")
        self.assertEqual(r[2], "QuotaExceededError 22 0", out)
        self.assertEqual(r[3], "1")
        self.assertEqual(r[4], "SecurityError", out)


if __name__ == "__main__":
    unittest.main()
