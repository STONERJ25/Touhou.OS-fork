#!/usr/bin/env python3
"""Host tests of navigation from a page's scripts (user/bin/browser: core.c's history, domapi.c, the prelude's Location and History):
location.href, assign, replace, reload and the URL parts; fragment navigations with hashchange; history.pushState, replaceState,
back, forward and go with popstate; and a login flow as sites write it (a form sent with fetch, a cookie, then location.href).

The pages come from a local server that records every request, so the tests also say what went over the wire (a traversal within a
document must not ask for anything).

    python tools/hosttest.py discover -s tests/host -p "test_browser_nav.py" -v
"""
import json
import sys
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))

from test_browser import session, answers, last  # noqa: E402
from test_browser_net import Site, as_json  # noqa: E402

PAGE_A = """<!doctype html><html><head><meta charset="utf-8"><title>Page A</title></head><body>
<p id="here">A</p><a id="rel" href="sibling.html">sibling</a><p id="spot" style="margin-top:3000px">spot</p></body></html>"""

LOGIN = """<!doctype html><html><head><meta charset="utf-8"><title>Sign in</title></head><body>
<form id="f" action="/no-script-login" method="post"><input name="user" value="reimu"><input name="pass" type="password" value="donations">
<input type="submit" id="go" value="Sign in" style="width:120px;height:30px"></form><p id="msg"></p>
<script>
document.getElementById("f").addEventListener("submit", function (e) {
  e.preventDefault();
  fetch("/api/login", {method: "POST", body: new URLSearchParams(new FormData(e.target))}).then(function (r) { return r.json(); }).then(function (j) {
    if (j.ok) location.href = j.next;
    else document.getElementById("msg").textContent = "refused";
  });
});
</script></body></html>"""


def routes():
    def login(s):
        body = s["body"].decode()
        ok = body == "user=reimu&pass=donations"
        extra = [("Set-Cookie", "session=s3cret; HttpOnly; Path=/; SameSite=Lax")] if ok else []
        return as_json({"ok": ok, "next": "/home"}, extra)

    def home(s):
        who = "signed in" if "session=s3cret" in s["headers"].get("cookie", "") else "a stranger"
        return 200, [("Content-Type", "text/html; charset=utf-8")], ("<!doctype html><title>Home: %s</title><p>Welcome</p>" % who).encode()

    def page(title):
        return lambda s: (200, [("Content-Type", "text/html; charset=utf-8")], ("<!doctype html><title>%s</title><p>%s</p>" % (title, s["path"])).encode())

    return {
        "/a.html": lambda s: (200, [("Content-Type", "text/html; charset=utf-8")], PAGE_A.encode()),
        "/b.html": page("Page B"),
        "/c.html": page("Page C"),
        "/login.html": lambda s: (200, [("Content-Type", "text/html; charset=utf-8")], LOGIN.encode()),
        "/api/login": login,
        "/home": home,
    }


def js(lines):
    return answers(lines, "js")


class NavBase(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.a = Site(routes(), "127.0.0.1")
        cls.b = Site(routes(), "localhost")

    @classmethod
    def tearDownClass(cls):
        cls.a.close()
        cls.b.close()

    def run_session(self, steps):
        script = "size 800 600\ngo %s/a.html\nwait 10\n%s\n" % (self.a.base, steps.replace("@A@", self.a.base).replace("@B@", self.b.base))
        return session(script)

    def gets(self, path, since=0):
        return [s for s in self.a.seen[since:] if s["method"] == "GET" and s["path"].split("?")[0] == path]


class Location(NavBase):
    def test_href_assign_replace_reload(self):
        before = len(self.a.seen)
        out = self.run_session("""js location.href = "/b.html"; "after the assignment the page is still " + document.title
wait 10
title
js history.length
js location.assign("c.html")
wait 10
title
js history.length + " " + location.pathname
js location.replace("/b.html?x=1")
wait 10
js history.length + " " + location.search
back
wait 10
title
js location.reload(); "reloading"
wait 10
title""")
        r = js(out)
        self.assertEqual(r[0], "after the assignment the page is still Page A", out)    # the navigation waits for the script
        self.assertEqual(answers(out, "title")[:2], ["Page B", "Page C"], out)
        self.assertEqual(r[1], "2", out)
        self.assertEqual(r[3], "3 /c.html", out)
        self.assertEqual(r[5], "3 ?x=1", out)                                          # replace: no new entry
        self.assertEqual(answers(out, "title")[2:], ["Page B", "Page B"], out)          # back skips the replaced c.html
        self.assertEqual(len(self.gets("/b.html", before)), 4, [s["path"] for s in self.a.seen[before:]])   # b, b?x=1, back to b, the reload

    def test_url_parts_and_window_location(self):
        out = self.run_session("""js location.search = "q=kyouko"; "set"
wait 10
url
js window.location = "/b.html#top"; "set"
wait 10
url
js document.location = "c.html"; "set"
wait 10
url""")
        u = answers(out, "url")
        self.assertTrue(u[0].endswith("/a.html?q=kyouko"), out)
        self.assertTrue(u[1].endswith("/b.html#top"), out)
        self.assertTrue(u[2].endswith("/c.html"), out)


class Fragments(NavBase):
    def test_hash_changes_and_back(self):
        before = len(self.a.seen)
        out = self.run_session("""js window.ev = []; addEventListener("hashchange", e => ev.push("hash " + e.oldURL.split("/").pop() + ">" + e.newURL.split("/").pop())); addEventListener("popstate", e => ev.push("pop " + e.state)); location.hash = "spot"; location.hash
run 300
js [location.hash, history.length, scrollY > 1000].join(" ")
back
run 300
js [location.hash === "", history.length, ev.join(", ")].join(" | ")""")
        r = js(out)
        self.assertEqual(r[0], "#spot", out)                                           # the URL changes at once (same document)
        self.assertEqual(r[1], "#spot 2 true", out)                                    # a new entry, and the page scrolled there
        self.assertEqual(r[2], "true | 2 | hash a.html>a.html#spot, pop null, hash a.html#spot>a.html", out)
        self.assertEqual(len(self.gets("/a.html", before)), 1, "a fragment navigation or its traversal loaded the page again")


class History(NavBase):
    def test_push_replace_and_popstate(self):
        before = len(self.a.seen)
        out = self.run_session("""js window.pops = []; addEventListener("popstate", e => pops.push(JSON.stringify(e.state) + " " + location.pathname)); history.pushState({n: 1}, "", "/app/one"); [location.pathname, history.state.n, history.length, document.title].join(" ")
js history.pushState({n: 2, list: [1, 2]}, "", "two"); [location.pathname, history.state.list.length, history.length].join(" ")
js document.getElementById("rel").href
js history.replaceState({n: 3}, ""); [location.pathname, history.state.n, history.length].join(" ")
back
js pops.join(", ") + " | " + JSON.stringify(history.state)
back
js pops.join(", ")
forward
js pops.join(", ") + " | " + history.state.n
js history.go(1); pops.length
run 200
js pops.join(", ")
js history.back(); "queued"
run 200
js pops[pops.length - 1]""")
        r = js(out)
        self.assertEqual(r[0], "/app/one 1 2 Page A", out)
        self.assertEqual(r[1], "/app/two 2 3", out)
        self.assertTrue(r[2].endswith("/app/sibling.html"), out)                       # links resolve against the new URL
        self.assertEqual(r[3], "/app/two 3 3", out)                                     # replaceState: the entry, not a new one
        self.assertEqual(r[4], '{"n":1} /app/one | {"n":1}', out)
        self.assertEqual(r[5], '{"n":1} /app/one, null /a.html', out)
        self.assertEqual(r[6], '{"n":1} /app/one, null /a.html, {"n":1} /app/one | 1', out)
        self.assertEqual(r[7], "3", out)                                                # history.go waits for the script
        self.assertEqual(r[8].split(", ")[-1], '{"n":3} /app/two', out)
        self.assertEqual(r[10], '{"n":1} /app/one', out)
        self.assertEqual([s["path"] for s in self.a.seen[before:]], ["/a.html"], "a traversal within the document asked the server")

    def test_state_survives_a_reload_and_refusals(self):
        out = self.run_session("""js history.pushState({kept: "yes"}, "", "/a.html?s=1"); "pushed"
js location.reload(); "reloading"
wait 10
js [location.search, history.state && history.state.kept].join(" ")
js try { history.pushState(null, "", "@B@/a.html"); "allowed" } catch (e) { e.name }
js try { history.pushState(function () {}, ""); "kept " + history.state } catch (e) { e.name }
js try { history.pushState({c: 1, d: null}, "", "http://[x"); "allowed" } catch (e) { e.name }
js var n = 0; try { for (var i = 0; i < 300; i++) { history.replaceState({i: i}, ""); n++ } } catch (e) { n + " " + e.name }""")
        r = js(out)
        self.assertEqual(r[2], "?s=1 yes", out)
        self.assertEqual(r[3], "SecurityError", out)                                   # another origin
        self.assertEqual(r[4], "kept null", out)                                       # a function is not data: null, as JSON says
        self.assertEqual(r[5], "SecurityError", out)                                   # (no origin can be read from it)
        self.assertEqual(r[6], "197 SecurityError", out)                               # 200 calls in 10 s (three were made above)


class Login(NavBase):
    def test_a_login_flow_with_fetch_then_location(self):
        out = self.run_session("""go @A@/login.html
wait 10
click @go
wait 10
run 500
wait 10
title
url
back
wait 10
title""")
        titles = answers(out, "title")
        self.assertEqual(titles[0], "Home: signed in", out)                            # the cookie came with the fetch and went with the navigation
        self.assertTrue(answers(out, "url")[0].endswith("/home"), out)
        self.assertEqual(titles[1], "Sign in", out)
        posts = [s for s in self.a.seen if s["path"] == "/api/login"]
        self.assertTrue(posts and posts[-1]["body"] == b"user=reimu&pass=donations", posts)
        self.assertFalse([s for s in self.a.seen if s["path"] == "/no-script-login"], "the form was sent although the script prevented it")


if __name__ == "__main__":
    unittest.main()
