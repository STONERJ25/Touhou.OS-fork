#!/usr/bin/env python3
"""The security review of Kyouko's browser (2026-12-08, docs/reviews/2026-12-08-browser.md): one test per finding, each written as
the browser SHOULD behave and marked expected to fail while the finding stands. A test that starts to pass ("unexpected success")
means the finding was fixed: remove its expected_failure then. REVIEW_SHOW=1 in the environment runs them as plain tests, so
that each failure prints what the browser did.

Two local servers stand for two sites, as in test_browser_net.py: A (http://127.0.0.1:port) is the attacker's page and B
(http://localhost:port) the victim, another site with its own cookies. Both record every request, so the tests say what went over
the wire. Everything runs through tests/host/browsertool.c, built by test_browser.py with AddressSanitizer and UBSan.

    python tools/hosttest.py discover -s tests/host -p "test_browser_review.py" -v
"""
import os
import subprocess
import sys
import tempfile
import time
import unittest
from pathlib import Path
from urllib.parse import parse_qs, urlparse

sys.path.insert(0, str(Path(__file__).resolve().parent))

from test_browser import build, env, session, answers, last  # noqa: E402
from test_browser_net import Site, routes_a, as_json, echo  # noqa: E402


def js(lines):
    return answers(lines, "js")


# REVIEW_SHOW=1 runs the tests as plain tests, so that each failure prints what the browser did
expected_failure = (lambda f: f) if os.environ.get("REVIEW_SHOW") else unittest.expectedFailure


def goto307(seen):
    """/goto307?to=URL: a redirect that keeps the method, the body and the headers (what an open redirect, or the attacker's own
    server, answers)"""
    return 307, [("Location", parse_qs(urlparse(seen["path"]).query).get("to", ["/"])[0])], b""


def attacker_routes():
    r = routes_a()
    r["/goto307"] = goto307
    return r


VICTIM_HOME = b"<!doctype html><html><head><title>Victim home</title></head><body><p id=v>the victim's own page</p></body></html>"


def victim_routes():
    def slow_home(s):
        time.sleep(3)
        return 200, [("Content-Type", "text/html")], VICTIM_HOME

    def api(s):
        if s["method"] == "OPTIONS":                                    # the victim allows no other origin: a preflight is refused
            return 204, [], b""
        return as_json({"done": s["method"]})

    return {
        "/login": lambda s: (200, [("Content-Type", "text/html"), ("Set-Cookie", "sid=victim-session; SameSite=Strict; Path=/"),
                                   ("Set-Cookie", "nc=1; SameSite=None; Secure; Path=/")], b"<title>Logged in</title>"),
        "/home.html": lambda s: (200, [("Content-Type", "text/html")], VICTIM_HOME),
        "/bounce": lambda s: (302, [("Location", "/home.html")], b""),             # (what a site does for a visitor who is not logged in)
        "/slow-home.html": slow_home,
        "/transfer": lambda s: (200, [("Content-Type", "text/html")], b"<title>Transferred</title><p>done"),
        "/api": api,
        "/echo": echo,
    }


class ReviewBase(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.a = Site(attacker_routes(), "127.0.0.1")
        cls.b = Site(victim_routes(), "localhost")
        for site in (cls.a, cls.b):                                     # a slow answer the browser stopped waiting for is no error here
            site.httpd.handle_error = lambda request, address: None

    @classmethod
    def tearDownClass(cls):
        cls.a.close()
        cls.b.close()

    def run_page(self, steps, login=False, **extra_env):
        """the attacker's page (after a visit to the victim's /login when login: B's cookies are in the jar), then the steps"""
        head = "size 800 600\n"
        if login:
            head += "go %s/login\nwait 10\n" % self.b.base
        script = head + "go %s/page.html\nwait 10\n%s\n" % (self.a.base, steps.replace("@B@", self.b.base).replace("@A@", self.a.base))
        return session(script, **extra_env)

    def b_requests(self, before, method=None, path=None):
        return [s for s in self.b.seen[before:] if (method is None or s["method"] == method) and (path is None or s["path"].split("?")[0] == path)]


# ============================================================================================ 1. a deferred navigation changes pages

class DeferredNavigation(ReviewBase):
    def test_a_form_post_deferred_by_one_page_is_sent_as_the_next_page(self):
        """F3 (high): brc_navigate_post defers a POST that a script starts (core.c) and brc_pump replays it after the loader's events,
        reading rq.site and Origin from c->page at that moment. When the page that asked was replaced in the same pump (its fetch
        answer ran first, then the next page's headers committed), the attacker's POST goes out as the victim's own: Origin is the
        victim's and its SameSite=Strict cookie goes along. CSRF with a forged Origin."""
        before = len(self.b.seen)
        out = self.run_page("""js var f = document.createElement("form"); f.method = "post"; f.action = "@B@/transfer"; var i = document.createElement("input"); i.name = "to"; i.value = "mallory"; f.appendChild(i); document.body.appendChild(f); var a = document.createElement("a"); a.href = "@B@/home.html"; a.textContent = "go"; document.body.appendChild(a); a.click(); "navigating"
js fetch("/data.json").then(function () { f.submit(); }); "armed"
pause 1500
run 1000
wait 10
url""", login=True)
        posts = self.b_requests(before, "POST", "/transfer")
        forged = [p["headers"] for p in posts if p["headers"].get("origin") == self.b.base or "sid=" in p["headers"].get("cookie", "")]
        self.assertEqual(forged, [], "the attacker's POST went to the victim as the victim's own page: %r\n%s" % (forged, "\n".join(out)))


# ============================================================================================ 2. requests that skip the CORS preflight

class Preflight(ReviewBase):
    def test_a_redirect_from_the_own_origin_skips_the_preflight(self):
        """F5 (high): a request to the page's own origin needs no preflight; libhttp then follows a 307 to another origin with the
        same method, body and headers (net.c judges only the final answer). A PUT with a JSON body, a custom header and the victim's
        SameSite=None cookie reaches the victim without the preflight that would have refused it."""
        before = len(self.b.seen)
        out = self.run_page("""js fetch("/goto307?to=" + encodeURIComponent("@B@/api"), {method: "PUT", credentials: "include", headers: {"Content-Type": "application/json", "X-Kyouko": "csrf"}, body: JSON.stringify({amount: 1000})}).then(function (r) { window.r1 = "read " + r.status; }, function (e) { window.r1 = e.name; }); "sent"
run 1500
js r1""", login=True)
        puts = self.b_requests(before, "PUT", "/api")
        self.assertEqual([(p["headers"].get("x-kyouko"), p["headers"].get("cookie"), p["body"]) for p in puts], [],
                         "a non-simple request reached another origin without a preflight\n" + "\n".join(out))

    def test_a_mode_inherited_from_object_prototype_skips_the_preflight(self):
        """F6 (high): Request checks `mode in MODES`, and MODES is a plain object: "constructor" (or anything a page puts on
        Object.prototype) passes, MODES[mode] is not 0, 1 or 2, and brs_net_start then treats the cross-origin request as neither
        cors nor no-cors: no preflight, no no-cors limits, every header kept."""
        before = len(self.b.seen)
        out = self.run_page("""js fetch("@B@/api", {mode: "constructor", method: "PUT", credentials: "include", headers: {"X-Kyouko": "csrf", "Content-Type": "application/json"}, body: "{}"}).then(function () { window.m1 = "read"; }, function (e) { window.m1 = e.name; }); "sent"
run 1500
js m1""", login=True)
        b = self.b_requests(before)
        self.assertNotIn(("PUT", "/api"), [(s["method"], s["path"]) for s in b], "a PUT went to another origin with no preflight\n" + "\n".join(out))


# ============================================================================================ 3. the C side trusts the prelude

class ForbiddenHeaders(ReviewBase):
    def test_a_page_that_rewrites_the_prelude_sends_forbidden_headers(self):
        """F7 (high): the forbidden request headers (Cookie, Host, Origin, Content-Length, Transfer-Encoding, ...) are refused only in
        the prelude (Headers._may), which runs in the page's own realm; net.c sends whatever header lines it is handed. A page that
        replaces Headers.prototype._lines sends a Cookie header of its choice to another site (here through the redirect of F2)."""
        before = len(self.b.seen)
        out = self.run_page("""js Headers.prototype._lines = function () { return "Cookie: sid=attacker-chosen\\r\\nX-Forwarded-For: 192.168.1.1\\r\\n"; }; fetch("/goto307?to=" + encodeURIComponent("@B@/echo"), {method: "POST", body: "x"}).catch(function () {}); "sent"
run 1500""")
        seen = [s["headers"].get("cookie", "") for s in self.b_requests(before, path="/echo")]
        self.assertFalse(any("attacker-chosen" in c for c in seen), "a page chose the Cookie header of a request to another site: %r\n%s" % (seen, "\n".join(out)))

    def test_twelve_kilobytes_of_safelisted_headers_end_the_header_block_in_the_body(self):
        """F4 (high): libhttp copies the caller's header lines into extra[12000] with strncat (client.c), cutting the last line, and
        the Content-Length, Cookie and Origin lines that come after it no longer fit; the request then has no blank line after its
        header fields, so the server reads the page's body as more header fields. A no-cors POST to another site needs only
        CORS-safelisted headers (net.c checks each Accept value, 128 bytes, but not their total: the Fetch standard's 1024 bytes), so
        any page can send any header (Cookie, Host, Authorization, Transfer-Encoding) to any site, without an Origin header."""
        before = len(self.b.seen)
        out = self.run_page("""js var h = new Headers(); for (var k = 0; k < 87; k++) h.append("accept", "a".repeat(128)); fetch("@B@/echo", {method: "POST", mode: "no-cors", headers: h, body: "Cookie: sid=injected-by-page\\r\\nX-Injected: yes\\r\\nContent-Length: 2\\r\\n\\r\\nok"}).then(function (r) { window.n1 = r.type; }, function (e) { window.n1 = e.name; }); "sent"
run 1500
js n1""")
        seen = [(s["headers"].get("x-injected"), s["headers"].get("cookie"), s["headers"].get("origin")) for s in self.b_requests(before, path="/echo")]
        self.assertFalse(any(x == "yes" or (c or "").find("injected") >= 0 for x, c, o in seen),
                         "the page's body became header fields of a request to another site: %r\n%s" % (seen, "\n".join(out)))


class NativeChecks(ReviewBase):
    """F7 (fixed): the rules that protect another site are checked in C, whatever the prelude hands N.netStart. browsertool's
    `netstart` calls those checks with the arguments a page that rewrote the prelude could pass (the method, the URL, the header
    lines with \\r \\n written so, the body, the mode and the credentials as numbers)."""

    def test_the_c_side_refuses_what_a_rewritten_prelude_could_hand_it(self):
        accept = "Accept: " + "a" * 128 + "\\r\\n"
        cases = [
            ("0 1 GET|@B@/echo|Cookie: sid=1\\r\\n|", "a header a page may not set"),
            ("0 1 GET|@B@/echo|host: evil.example\\r\\n|", "a header a page may not set"),
            ("2 1 POST|@B@/echo|Content-Length: 2\\r\\n|ok", "a header a page may not set"),
            ("0 1 GET|@B@/echo|Proxy-Authorization: x\\r\\n|", "a header a page may not set"),
            ("0 1 GET|@B@/echo|X-Ok: a\\nInjected: 1\\r\\n|", "CR, LF or NUL"),
            ("0 1 GET|@B@/echo|X-Ok: a\\rInjected: 1\\r\\n|", "CR, LF or NUL"),
            ("0 1 GET|@B@/echo|Bad Name: 1\\r\\n|", "not a header name"),
            ("0 1 GET|@B@/echo|: empty\\r\\n|", "not \"name: value\""),
            ("0 1 POST\\r\\nX-Evil: 1|@B@/echo||", "not a method"),
            ("0 1 GET /x HTTP/1.1|@B@/echo||", "not a method"),
            ("0 1 TRACE|@B@/echo||", "forbidden"),
            ("7 1 GET|@B@/echo||", "mode or credentials"),
            ("-1 1 GET|@B@/echo||", "mode or credentials"),
            ("0 9 GET|@B@/echo||", "mode or credentials"),
            ("2 1 PUT|@B@/echo||", "may only GET, HEAD or POST"),
            ("2 1 POST|@B@/echo|" + accept * 9 + "|x", "longer than 1024 bytes"),
            ("0 1 GET|@B@/echo|" + "X-A: b\\r\\n" * 101 + "|", "more than 100"),
        ]
        before = len(self.b.seen)
        out = self.run_page("\n".join("netstart " + c for c, _ in cases) + "\nnetstart 0 1 GET|@B@/cors.json|X-Ok: yes\\r\\n|\nrun 1000")
        got = answers(out, "netstart")
        for (case, why), answer in zip(cases, got):
            self.assertTrue(answer.startswith("refused") and why in answer, (case[:80], why, answer))
        self.assertEqual(got[-1], "started", out)                                          # an ordinary one still goes (with its preflight)
        seen = [(s["method"], s["path"], s["headers"].get("cookie"), s["headers"].get("injected"), s["headers"].get("x-evil")) for s in self.b.seen[before:]]
        self.assertTrue(all(m in ("OPTIONS", "GET") and p != "/echo" for m, p, c, i, e in seen), seen)

    def test_a_preflight_asks_for_every_header_it_must(self):
        """Fetch 2.2.2: more than 1024 bytes of safelisted values make a cors request need a preflight, and the preflight asks for those
        names too (else the other site never agreed to them); and however many names there are, none is left out of the question"""
        accept = "Accept: " + "a" * 128 + "\\r\\n"
        long_names = "".join("X-%s: 1\\r\\n" % (("n%02d" % i) * 20) for i in range(40))
        before = len(self.b.seen)
        out = self.run_page("netstart 0 1 GET|@B@/api|" + accept * 9 + "X-Mine: 1\\r\\n|\nnetstart 0 1 GET|@B@/api|" + long_names + "|\nrun 1500")
        self.assertEqual(answers(out, "netstart"), ["started", "started"], out)
        pre = [s for s in self.b.seen[before:] if s["method"] == "OPTIONS"]
        self.assertEqual(len(pre), 2, out)
        asked = sorted(s["headers"].get("access-control-request-headers", "") for s in pre)
        self.assertIn("accept,x-mine", asked, asked)
        self.assertIn(",".join(sorted("x-" + ("n%02d" % i) * 20 for i in range(40))), asked, asked)
        self.assertFalse([s for s in self.b.seen[before:] if s["method"] == "GET"], out)  # (B allowed nothing: neither request went)

    def test_a_request_whose_method_a_page_overwrote(self):
        """the Request object's method is a property the page can write: what reaches N.netStart then is checked in C"""
        out = self.run_page("""js var rq = new Request("@B@/echo", {method: "POST", body: "x", mode: "no-cors"}); rq.method = "POST /x HTTP/1.1\\r\\nX-Evil: 1\\r\\nY"; fetch(rq).then(function () { window.m = "sent"; }, function (e) { window.m = e.name; }); "asked"
run 1000
js m
console""")
        self.assertEqual(js(out)[-1], "TypeError", out)
        self.assertIn("is not a method", last(out, "console"), out)


# ============================================================================================ 4. cookies

class Cookies(ReviewBase):
    def test_a_script_cannot_evict_and_replace_an_http_only_cookie(self):
        """F8 (medium): document.cookie cannot set or replace an HttpOnly cookie, but the jar evicts the oldest cookie of a domain
        past 50 (cookie.c), HttpOnly or not. 60 cookies from a script push secret=2 (HttpOnly) out, and then the script plants its
        own secret=..., which the server receives as if it were its session cookie."""
        out = session("""size 800 600
go %s/set-cookies
wait 10
go %s/page.html
wait 10
js for (var k = 0; k < 60; k++) document.cookie = "filler" + k + "=1; Path=/"; document.cookie = "secret=planted-by-script; Path=/"; "planted"
js fetch("/echo").then(function (r) { return r.json(); }).then(function (j) { window.ck = j.cookie; })
run 1500
js ck""" % (self.a.base, self.a.base))
        jar = js(out)[-1]
        self.assertIn("secret=2", jar, "the HttpOnly cookie was evicted by a script\n" + "\n".join(out))
        self.assertNotIn("planted-by-script", jar, "a script replaced an HttpOnly cookie\n" + "\n".join(out))


# ============================================================================================ 5. the browser's own interface

class Interface(ReviewBase):
    def test_the_address_shows_the_page_on_screen_while_a_script_navigation_waits(self):
        """F9 (medium): brc_url returns the incoming page's address as soon as a navigation starts, and the window's address field
        shows it, while the old page stays on screen with its scripts running (and its lock). A page clicks a link to a slow page of
        the victim and keeps drawing a copy of the victim's login under the victim's address."""
        out = self.run_page("""js var a = document.createElement("a"); a.href = "@B@/slow-home.html"; document.body.appendChild(a); a.click(); "clicked"
run 300
url
js location.href + " | " + document.title""")
        shown = last(out, "url")
        self.assertTrue(shown.startswith(self.a.base), "the address field shows %r while the attacker's page (%s) is on screen" % (shown, js(out)[-1]))

    def test_a_web_page_cannot_open_the_computers_files(self):
        """F10 (medium): core_fetch keeps file: subresources away from web pages, but a navigation is not checked: a script's click on
        a file: link opens any local file (and a file: page may then load every other file as a subresource)."""
        secret = Path(tempfile.mkdtemp(prefix="kyouko-review-")) / "private.txt"
        secret.write_text("the owner's private notes")
        out = self.run_page("""js var a = document.createElement("a"); a.href = "file://%s"; document.body.appendChild(a); a.click(); "clicked"
wait 10
url
html""" % secret)
        self.assertFalse(last(out, "url").startswith("file:"), "a web page navigated the browser to a local file:\n" + "\n".join(out))


class Leaks(ReviewBase):
    def test_an_opaque_response_does_not_say_whether_it_was_redirected(self):
        """F17 (low): deliver() (net.c) passes `redirected` for every answer, opaque ones too; the Fetch standard's opaque filtered
        response has an empty URL list, so redirected is false. A page learns whether another site redirected a request with its
        cookies (the usual "is this person logged in there" probe)."""
        out = self.run_page("""js fetch("@B@/bounce", {mode: "no-cors"}).then(function (r) { window.o1 = r.type + " " + r.redirected; }); "sent"
run 1500
js o1""")
        self.assertEqual(js(out)[-1], "opaque false", out)


class Hardening(ReviewBase):
    def test_the_cookie_prefixes_are_matched_without_case(self):
        """F19 (low): http_jar_set_ctx compares "__Secure-" and "__Host-" with strncmp (cookie.c 207-208); RFC 6265bis matches the
        prefixes case-insensitively, so that a server that folds names never takes "__SECURE-x" (set without Secure) for its own."""
        out = self.run_page("""js document.cookie = "__SECURE-x=1; Path=/"; document.cookie = "__host-y=2; Path=/"; document.cookie""")
        self.assertNotIn("x=1", js(out)[-1], out)
        self.assertNotIn("y=2", js(out)[-1], out)

    def test_a_page_cannot_make_the_top_level_a_data_document(self):
        """F20 (low): a page's click on <a href="data:text/html,..."> makes the top-level document a data: one whose address can be
        dressed up as another site's (browsers refuse top-level data: navigations that pages start)."""
        out = self.run_page("""js var a = document.createElement("a"); a.href = "data:text/html,<title>https://bank.example/login</title><p>Sign in"; document.body.appendChild(a); a.click(); "clicked"
wait 5
url
title""")
        self.assertFalse(last(out, "url").startswith("data:"), out)


class StorageAcrossOrigins(unittest.TestCase):
    def test_the_stores_together_have_a_quota(self):
        """F21 (low): the quota of localStorage is per origin, and every port and subdomain is another origin, each kept in memory for
        the browser's life (and on disk): a page that walks a1.evil.example, a2.evil.example, ... fills both. The stores together now
        have a quota of ten origins' worth (BR_STORAGE_ORIGINS). Six servers, each as 127.0.0.1 and as localhost: twelve origins, each
        storing 900 bytes under a per-origin quota of 1000 (so 10 000 together): the twelfth is refused."""
        page = b"<!doctype html><title>Store</title><p>store"
        sites = [Site({"/s.html": lambda s: (200, [("Content-Type", "text/html")], page)}, "127.0.0.1") for _ in range(6)]
        try:
            bases = []
            for site in sites:
                port = site.base.rsplit(":", 1)[1]
                bases += ["http://127.0.0.1:" + port, "http://localhost:" + port]
            steps = "".join('go %s/s.html\nwait 10\njs try { localStorage.setItem("k", "x".repeat(449)); "stored" } catch (e) { e.name }\n' % b for b in bases)
            out = session("size 800 600\n" + steps, BROWSER_STORAGE_QUOTA="1000", BROWSER_STORAGE_DIR=tempfile.mkdtemp(prefix="kyouko-review-store-"))
        finally:
            for site in sites:
                site.close()
        self.assertEqual(js(out), ["stored"] * 11 + ["QuotaExceededError"], out)


class MixedContent(unittest.TestCase):
    """An https page and a plain http server (the network attacker's place)."""

    @classmethod
    def setUpClass(cls):
        try:
            import cryptography  # noqa: F401
        except ImportError:
            raise unittest.SkipTest("python3 cryptography is needed to make test certificates")
        import http.server
        import ssl
        import threading
        from test_browser import REPO, make_certs
        from test_browser_net import Recorder
        cls.certs = make_certs(REPO / "build" / "browser-review-tls", ["127.0.0.1"])
        cls.plain = Site({"/mixed.js": lambda s: (200, [("Content-Type", "text/javascript")], b"window.mixed = 'ran, over plain http';")}, "127.0.0.1")
        page = ('<!doctype html><html><head><title>Secure page</title><script src="%s/mixed.js"></script></head><body><p>secure</p></body></html>'
                % cls.plain.base).encode()
        cls.httpd = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Recorder)
        cls.httpd.daemon_threads = True
        cls.httpd.routes = {"/secure.html": lambda s: (200, [("Content-Type", "text/html")], page)}
        cls.httpd.seen = []
        ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        ctx.load_cert_chain(str(cls.certs[1]), str(cls.certs[2]))
        cls.httpd.socket = ctx.wrap_socket(cls.httpd.socket, server_side=True)
        cls.base = "https://127.0.0.1:%d" % cls.httpd.server_address[1]
        threading.Thread(target=cls.httpd.serve_forever, daemon=True).start()

    @classmethod
    def tearDownClass(cls):
        cls.plain.close()
        cls.httpd.shutdown()
        cls.httpd.server_close()

    def test_an_https_page_does_not_run_a_script_that_came_over_plain_http(self):
        """F15 (medium): core_fetch (core.c) and brs_net_start (net.c) compare nothing between the page's scheme and the request's,
        so an https page runs a script fetched over plain http (and reads http answers with fetch): whoever is on the network path
        writes code into the https page, and the lock stays. docs/BROWSER.md allows mixed content for pictures; scripts are new."""
        out = session("size 800 600\ngo %s/secure.html\nwait 20\nlock\njs String(window.mixed)\n" % self.base, SSL_CERT_FILE=str(self.certs[0]))
        self.assertTrue(last(out, "lock").startswith("secure"), out)
        self.assertEqual(js(out)[-1], "undefined", "an http script ran in an https page under the lock\n" + "\n".join(out))


# ============================================================================================ 6. the limits of a page's scripts

class Limits(ReviewBase):
    def test_timers_each_get_a_budget_of_their_own(self):
        """F11 (medium): the budget is per entry into JavaScript (brs_enter arms it at depth 0), and brs_run_timers runs up to 128 due
        timers in one pump, each a new entry. Twelve timers that each stay under the budget hold the browser's only thread for ten
        budgets in one pump, and nothing stops the page (with 128 intervals of 4.9 s: ten minutes per pump, for ever)."""
        out = self.run_page("""js window.ran = 0; window.t0 = performance.now(); for (var k = 0; k < 12; k++) setTimeout(function () { var t = performance.now(); while (performance.now() - t < 250) {} ran++; }, 0); "armed"
run 50
js [ran, Math.round(performance.now() - t0)].join(" ")
console""", BROWSER_SCRIPT_MS="300")
        self.assertIn("was stopped", last(out, "console"), "timers kept the browser busy for %s ms (ran, ms) and the page was not stopped" % js(out)[-1])

    def test_a_long_native_loop_meets_the_budget(self):
        """F11 (medium): the budget is enforced by Kosuzu's interrupt handler, which the engine polls in its interpreter loop and in
        a few natives (join, JSON, regular expressions, BigInt), but not in the generic array methods: indexOf, lastIndexOf,
        includes, reverse, copyWithin (and join over holes) on an array-like walk up to 2^53 indexes without a look at the clock.
        With length 2**53 - 1 the browser's only thread never comes back; here 2**27 indexes take many budgets."""
        out = self.run_page("""elapsed Array.prototype.indexOf.call({length: 2 ** 27}, 1)
console""", BROWSER_SCRIPT_MS="300")
        ms = int(last(out, "elapsed").split()[0])
        self.assertLess(ms, 1500, "one call ran %d ms with a 300 ms budget\n%s" % (ms, "\n".join(out)))

    def test_a_page_without_scripts_cannot_hang_the_style_engine(self):
        """F11 (medium): no budget covers styling and layout, which run on the window's thread in brc_render. Selector matching
        backtracks over every ancestor at each descendant combinator (user/lib/web/src/selector.c match_from, CB_DESCENDANT), so
        a rule that fails only at its leftmost compound costs C(depth, combinators) per element: eight combinators over 150 nested
        divs is about 10^13 steps. A static page (scripts off changes nothing) freezes the browser."""
        page = "<!doctype html><title>Selectors</title><style>nothing div div div div div div div div { color: red }</style>" + "<div>" * 150 + "deep"
        d = Path(tempfile.mkdtemp(prefix="kyouko-review-"))
        (d / "selectors.html").write_text(page)
        t0 = time.time()
        try:
            out = session("size 800 600\nnoscript\ngo file://%s/selectors.html\nwait 10\ntitle\n" % d, timeout=60)
        except subprocess.TimeoutExpired:
            self.fail("styling one static page took more than 60 s (the browser's window would be frozen)")
        self.assertLess(time.time() - t0, 30, out)

    def test_console_lines_count_against_the_memory_limit(self):
        """F12 (medium): the 64 MiB limit is the JavaScript heap's; what a page makes the browser copy into its own heap is not counted.
        core_log keeps the last 256 log lines whole (strdup of the full text): one 2 MiB string logged 256 times holds 512 MiB of the
        browser's memory with a 16 MiB script limit (fetch bodies are another such way: 64 requests in flight, each copied twice)."""
        exe = build()
        e = env(BROWSER_SCRIPT_MEMORY=str(16 << 20))
        p = subprocess.Popen([str(exe), "session"], stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, env=e)

        def say(line):
            p.stdin.write(line + "\n")
            p.stdin.flush()
            return p.stdout.readline().strip()

        def rss_mb():
            for l in Path("/proc/%d/status" % p.pid).read_text().splitlines():
                if l.startswith("VmRSS:"):
                    return int(l.split()[1]) // 1024
            return -1

        try:
            say("size 800 600")
            say("go %s/page.html" % self.a.base)
            say("wait 10")
            say('js var s = "x".repeat(2 << 20); "made"')
            base = rss_mb()
            answer = say('js for (var k = 0; k < 256; k++) console.log(s); s = null; "logged"')
            grown = rss_mb() - base
        finally:
            p.stdin.close()
            p.wait(timeout=120)
        self.assertLess(grown, 100, "a page with a 16 MiB script limit made the browser hold %d MiB more (%s)" % (grown, answer))


# ============================================================================================ 7. memory safety

class MemorySafety(ReviewBase):
    def test_inner_html_cannot_make_the_tree_deeper_than_the_limit(self):
        """F13 (medium): N.insert refuses trees deeper than 2048 levels, but innerHTML (and template contents, which count from their
        own fragment) do not go through it: each innerHTML adds up to 512 levels at the deepest node. At 500 000 levels cloneNode(true)
        (web_node_clone recurses once per level) overflows the stack: the browser dies (AddressSanitizer: stack-overflow)."""
        try:
            out = self.run_page("""js var n = document.body; for (var k = 0; k < 1000; k++) { n.innerHTML = "<div>".repeat(500); n = n.querySelector("div:empty"); } "built " + k
js document.body.cloneNode(true) ? "cloned" : "no clone"
js 1 + 1""", BROWSER_SCRIPT_MS="60000")
        except RuntimeError as e:
            self.fail("the browser died: %s" % str(e)[-600:])
        self.assertEqual(js(out)[-1], "2", out)

    def test_a_click_on_an_about_link_does_not_use_the_page_it_freed(self):
        """F1 (high): core_action (forms.c) calls brc_navigate and then web_free(p->doc, a->url). For about: addresses and unknown
        schemes the navigation is synchronous (show_about / show_info -> show_html -> commit_next -> page_free): the page and its
        document are freed before core_action reads p->doc and calls web_raw_free on the freed document's budget (a function
        pointer in freed memory). A person's click on <a href="about:blank"> (or foo:x, or a form whose action is one) is enough;
        no script is needed."""
        try:
            out = self.run_page("""js var a = document.createElement("a"); a.id = "ab"; a.href = "about:blank"; a.textContent = "the blank page"; a.style.display = "block"; a.style.fontSize = "40px"; document.body.prepend(a); "made"
click @ab
wait 2
url""")
        except RuntimeError as e:
            self.fail("the browser used freed memory: %s" % str(e)[-1500:])
        self.assertEqual(last(out, "url"), "about:blank", out)

    def test_the_caret_of_a_field_whose_value_shrank_stays_inside_the_text(self):
        """F14 (medium): the painter measures the focused field's text up to the caret and the selection (paint.c draw_field,
        text_w(txt, caret)) without clamping them to the text it was given. A script that shortens the value behind the caret's
        back (setAttribute("value") of a field nobody typed into; a password field shows at most 256 bullets, so any longer password
        does it too) makes run_width read thousands of bytes past the string: here the empty string literal of control_text."""
        try:
            out = self.run_page("""js var f = document.createElement("input"); f.setAttribute("value", "x".repeat(3000)); document.body.prepend(f); f.focus(); "focused"
key a ctrl
js f.setAttribute("value", ""); "shortened"
wait 1
js 1 + 1""")
        except RuntimeError as e:
            self.fail("the browser died: %s" % str(e)[-1500:])
        self.assertEqual(js(out)[-1], "2", out)

    def test_page_code_cannot_run_inside_the_engines_own_tree_changes(self):
        """F2 (high): with a MutationObserver registered, Hatate calls host_mutation from inside its tree operations (dom.c), and
        the prelude's moQueue calls Array.prototype.push, which the page may replace: the page's code runs in the middle of
        web_node_insert_before's loop over a fragment's children. Removing the reference node there makes the next
        dom_insert_before link a child before a node that is no longer in the tree: body.firstChild skips the old children, which
        still name body as their parent and keep box pointers into a layout arena that the next layout frees."""
        try:
            out = self.run_page("""js var body = document.body, ref = document.createElement("p"), victim = document.createElement("div"); victim.textContent = "victim"; body.appendChild(ref); body.insertBefore(victim, ref); victim.getBoundingClientRect(); "ready"
js new MutationObserver(function () {}).observe(body, {childList: true}); var frag = document.createDocumentFragment(); frag.appendChild(document.createElement("i")); frag.appendChild(document.createElement("b")); var armed = true, push = Array.prototype.push; Array.prototype.push = function () { if (armed) { armed = false; ref.remove(); } return push.apply(this, arguments); }; try { body.insertBefore(frag, ref); } catch (e) {} Array.prototype.push = push; "inserted"
js var fw = [], bw = []; for (var k = body.firstChild; k && fw.length < 50; k = k.nextSibling) fw.push(k.nodeName); for (var k = body.lastChild; k && bw.length < 50; k = k.previousSibling) bw.push(k.nodeName); [fw.length, bw.length, victim.parentNode === body, ref.parentNode === null, fw.indexOf("DIV")].join(" ")
js document.body.style.width = "300px"; document.body.getBoundingClientRect(); var r = victim.getBoundingClientRect(); [r.x, r.y, r.width, r.height, getComputedStyle(victim).display].join(" ")
wait 2
js 1 + 1""")
        except RuntimeError as e:
            self.fail("the browser died: %s" % str(e)[-1500:])
        shape = js(out)[2].split()
        self.assertEqual(shape[0], shape[1], "the children of body differ forwards and backwards: %s\n%s" % (js(out)[2], "\n".join(out)))
        self.assertNotEqual(shape[4], "-1", "body.firstChild no longer reaches a child whose parentNode is body\n" + "\n".join(out))


if __name__ == "__main__":
    unittest.main()
