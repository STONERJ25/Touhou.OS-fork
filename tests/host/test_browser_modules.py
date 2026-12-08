#!/usr/bin/env python3
"""Host tests of script modules in Kyouko's browser (user/bin/browser/modules.c): <script type=module>, inline and external, what they
import (declarations, export ... from, import()), import maps with scopes, import.meta.url, the order against classic scripts,
DOMContentLoaded and load, nomodule, modules that scripts insert, and the failures (a missing module, a syntax error, an unmapped bare
specifier).

The modules come from a local server that records every request: the scan of each module must ask for what it imports and nothing
else (not what its comments, strings or regular expressions mention).

    python tools/hosttest.py discover -s tests/host -p "test_browser_modules.py" -v
"""
import sys
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))

from test_browser import session, answers, last  # noqa: E402
from test_browser_net import Site  # noqa: E402

PAGE = """<!doctype html><html><head><meta charset="utf-8"><title>Modules</title>
<script type="importmap">{"imports": {"lib": "/m/lib/index.js", "lib/": "/m/lib/"}, "scopes": {"/m/scoped/": {"lib": "/m/lib/other.js"}}}</script>
<script>window.order = ["classic"]; document.addEventListener("DOMContentLoaded", function () { order.push("DCL"); }); addEventListener("load", function () { order.push("load"); });</script>
<script type="module" src="/m/main.js"></script>
<script type="module">import { add } from "./lib/math.js"; order.push("inline " + add(2, 3)); window.inlineMeta = import.meta.url;</script>
<script nomodule>window.nomodule = "ran";</script>
</head><body><p id="out">waiting</p></body></html>"""

MODULES = {
    "/m/main.js": """import { add } from "./lib/math.js";
import lib from "lib";
import { name } from "lib/extra.js";
import * as ns from "./scoped/use.js";
export { add as plus } from "./lib/math.js";
order.push("main " + add(1, 1) + " " + lib + " " + name + " " + ns.which);
document.getElementById("out").textContent = "ran";
window.mainMeta = import.meta.url;
window.later = () => import("./dyn.js");
""",
    "/m/lib/math.js": """/* import "./nope.js" (only a comment) */
// import "./nope2.js"
const s = "import './nope3.js'", t = `from "./nope4.js" ${1 + 1}`, r = /import "\\.\\/nope5.js"/, q = 4 / 2 / 1;
export function add(a, b) { return a + b; }
""",
    "/m/lib/index.js": 'export default "lib-default";\n',
    "/m/lib/extra.js": 'export const name = "extra";\n',
    "/m/scoped/use.js": 'import other from "lib";\nexport const which = other;\n',
    "/m/lib/other.js": 'export default "other";\n',
    "/m/dyn.js": "export const value = 42;\n",
    "/m/computed.js": "export const value = 7;\n",
    "/m/cycle-a.js": 'import { b } from "./cycle-b.js";\nexport const a = "A";\nwindow.cycle = "a sees " + b;\n',
    "/m/cycle-b.js": 'import { a } from "./cycle-a.js";\nexport const b = "B";\nexport function readA() { return a; }\n',
    "/m/bad-syntax.js": "export const = ;\n",
    "/m/bare.js": 'import x from "unmapped-package";\n',
    "/m/uses-missing.js": 'import "./missing.js";\nwindow.notRun = true;\n',
}


def routes():
    r = {"/m/page.html": lambda s: (200, [("Content-Type", "text/html; charset=utf-8")], PAGE.encode())}
    for path, text in MODULES.items():
        r[path] = (lambda t: lambda s: (200, [("Content-Type", "text/javascript")], t.encode()))(text)
    r["/m/errors.html"] = lambda s: (200, [("Content-Type", "text/html; charset=utf-8")], b"""<!doctype html><title>Errors</title>
<script>window.events = [];</script>
<script type="module" src="/m/bad-syntax.js" onerror="events.push('error syntax')"></script>
<script type="module" src="/m/bare.js"></script>
<script type="module" src="/m/uses-missing.js"></script>
<script type="module">import "./cycle-a.js"; events.push("after the others");</script>""")
    return r


def js(lines):
    return answers(lines, "js")


class Modules(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.a = Site(routes(), "127.0.0.1")

    @classmethod
    def tearDownClass(cls):
        cls.a.close()

    def go(self, path, steps):
        return session("size 800 600\ngo %s%s\nwait 10\nrun 300\n%s\n" % (self.a.base, path, steps))

    def test_a_graph_in_order_with_the_import_map(self):
        before = len(self.a.seen)
        out = self.go("/m/page.html", """js order.join(" | ")
js [typeof nomodule, document.getElementById("out").textContent, mainMeta.split("/").slice(-2).join("/"), inlineMeta === location.href].join(" ")
console""")
        r = js(out)
        self.assertEqual(r[0], "classic | main 2 lib-default extra other | inline 5 | DCL | load", out)
        self.assertEqual(r[1], "undefined ran m/main.js true", out)
        paths = [s["path"] for s in self.a.seen[before:]]
        for p in ("/m/main.js", "/m/lib/math.js", "/m/lib/index.js", "/m/lib/extra.js", "/m/scoped/use.js", "/m/lib/other.js"):
            self.assertEqual(paths.count(p), 1, (p, paths))                              # each module once
        self.assertFalse([p for p in paths if "nope" in p], paths)                       # not what comments, strings and regexes say
        self.assertIn("/m/dyn.js", paths)                                                 # import("./dyn.js") was fetched ahead of its use

    def test_dynamic_imports(self):
        before = len(self.a.seen)
        out = self.go("/m/page.html", """js later().then(m => window.dv = m.value); var which = "computed"; import("/m/" + which + ".js").then(m => window.cv = m.value); import("/m/nothing-here.js").catch(e => window.de = e.message); "asked"
run 500
js [dv, cv, de.indexOf("nothing-here.js") >= 0].join(" ")""")
        self.assertEqual(js(out)[-1], "42 7 true", out)
        paths = [s["path"] for s in self.a.seen[before:]]
        self.assertEqual(paths.count("/m/dyn.js"), 1, paths)                             # fetched ahead, not again

    def test_failures_and_a_cycle(self):
        out = self.go("/m/errors.html", """js events.join(" | ") + " || " + window.cycle + " || " + typeof window.notRun
console""")
        r = js(out)
        self.assertIn("a sees B", r[0], out)
        self.assertIn("after the others", r[0], out)
        self.assertTrue(r[0].endswith("undefined"), out)                                 # a module whose import is missing does not run
        log = last(out, "console")
        self.assertIn("unmapped-package", log)
        self.assertIn("is not in an import map", log)
        self.assertIn("missing.js", log)
        self.assertIn("SyntaxError", log)

    def test_modules_that_scripts_insert(self):
        out = self.go("/m/page.html", """js var e = document.createElement("script"); e.type = "module"; e.textContent = 'import x from "lib"; window.ins = x + " " + import.meta.url.endsWith("page.html");'; document.head.appendChild(e); var f = document.createElement("script"); f.type = "module"; f.src = "/m/lib/extra.js"; f.onload = () => window.fl = "loaded"; document.head.appendChild(f); typeof window.ins
run 500
js [ins, fl].join(" ")""")
        r = js(out)
        self.assertEqual(r[0], "undefined", out)                                         # it runs after the script that inserted it
        self.assertEqual(r[-1], "lib-default true loaded", out)


def js_answer(text, extra=()):
    return lambda s: (200, [("Content-Type", "text/javascript")] + list(extra), text.encode())


class ModuleRules(unittest.TestCase):
    """HTML 8.1.3.2: a module is fetched in mode cors (another origin's must allow this page with Access-Control-Allow-Origin, and
    its request goes with an Origin header and without cookies), and only a JavaScript MIME type runs. A is the page's origin
    (127.0.0.1), B another one (localhost)."""

    @classmethod
    def setUpClass(cls):
        cls.b = Site({
            "/r/nocors.js": js_answer('window.ran.push("nocors");'),
            "/r/cors.js": js_answer('window.ran.push("cors"); export const v = "cors";', [("Access-Control-Allow-Origin", "*")]),
            "/r/nocors-import.js": js_answer('window.ran.push("nocors-import"); export const v = 1;'),
            "/r/nocors-dyn.js": js_answer("export const v = 2;"),
        }, "localhost")
        page = """<!doctype html><title>Module rules</title><script>window.ran = [];</script>
<script type="module" src="/r/plain.js"></script>
<script type="module" src="@B@/r/nocors.js"></script>
<script type="module" src="@B@/r/cors.js"></script>
<script type="module">import { v } from "@B@/r/cors.js"; window.ran.push("imports cors " + v);</script>
<script type="module">import "@B@/r/nocors-import.js"; window.ran.push("imports nocors");</script>
<script type="module">import "/r/uses-plain.js"; window.ran.push("imports plain");</script>""".replace("@B@", cls.b.base)
        cls.a = Site({
            "/r/page.html": lambda s: (200, [("Content-Type", "text/html; charset=utf-8")], page.encode()),
            "/r/plain.js": lambda s: (200, [("Content-Type", "text/plain")], b'window.ran.push("plain");'),
            "/r/uses-plain.js": js_answer('import "./plain-import.js"; window.ran.push("uses-plain");'),
            "/r/plain-import.js": lambda s: (200, [("Content-Type", "application/octet-stream")], b"export const x = 1;"),
            "/r/ok.js": js_answer('window.ran.push("ok"); export const v = 3;'),
        }, "127.0.0.1")

    @classmethod
    def tearDownClass(cls):
        cls.a.close()
        cls.b.close()

    def test_cors_and_the_mime_type(self):
        before = len(self.b.seen)
        out = session("size 800 600\ngo %s/r/page.html\nwait 10\nrun 500\njs window.ran.slice().sort().join(\" | \")\nconsole\n" % self.a.base)
        self.assertEqual(js(out)[-1], "cors | imports cors cors", out)
        log = last(out, "console")
        self.assertIn("plain.js was not run: it came as \"text/plain\"", log)            # the engine's own fetch of <script type=module src>
        self.assertIn("nocors.js was not run: it is of another origin", log)
        self.assertIn("Access-Control-Allow-Origin", log)
        self.assertIn("nocors-import.js: it is of another origin", log)                    # in a graph
        self.assertIn("application/octet-stream", log)
        mine = [s for s in self.b.seen[before:] if s["path"].startswith("/r/")]
        self.assertTrue(mine, out)
        for s in mine:                                                                     # mode cors: an Origin header, no cookies
            self.assertEqual(s["headers"].get("origin"), self.a.base, s)
            self.assertNotIn("cookie", s["headers"], s)

    def test_import_of_another_origin(self):
        out = session("""size 800 600
go %s/r/page.html
wait 10
run 300
js import("%s/r/cors.js").then(m => window.d1 = m.v); import("%s/r/nocors-dyn.js").then(() => window.d2 = "ran", e => window.d2 = e.message); import("/r/ok.js").then(m => window.d3 = m.v); "asked"
run 500
js [d1, d2.indexOf("another origin") >= 0, d3].join(" ")
""" % (self.a.base, self.b.base, self.b.base))
        self.assertEqual(js(out)[-1], "cors true 3", out)


if __name__ == "__main__":
    unittest.main()
