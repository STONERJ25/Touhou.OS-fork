#!/usr/bin/env python3
"""Host tests of the browser's scripts (user/bin/browser/script.c, domapi.c, dom_prelude.h: Kosuzu bound to Hatate's documents), through the
whole core in tests/host/browsertool.c, built with AddressSanitizer and UBSan by tests/host/test_browser.py's build(). The pages are the files
tests/browser/js-*.html (the QEMU tests in tests/case_browser.py serve the same ones over HTTP).

    python tools/hosttest.py discover -s tests/host -p "test_browser_js.py" -v
"""
import re
import sys
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))

from test_browser import session, answers, last  # noqa: E402


def console(lines):
    """every log line of the session, in order (the console command prints the new ones joined by " | ")"""
    out = []
    for a in answers(lines, "console"):
        out += [x for x in a.split(" | ") if x]
    return out


def js(lines):
    return answers(lines, "js")


class Pages(unittest.TestCase):
    """the test pages, driven like a person would (clicks, typing, keys) and checked through their DOM"""

    def test_counter_button(self):
        out = session("""size 800 600
go @FIX@/js-counter.html
wait 5
js document.getElementById("count").textContent
click @inc
click @inc
click @inc
js document.getElementById("count").textContent + " " + document.getElementById("box").style.background
title
console
js document.getElementById("noscript")
where @noscript
click @say
js document.getElementById("box").style.background
js confirm("Sure?")
console
""")
        r = js(out)
        self.assertEqual(r[0], "0")
        self.assertEqual(r[1], "3 #00aa00", out)
        self.assertEqual(r[2], "null", "with scripts on, <noscript> holds text, not elements")
        self.assertEqual(last(out, "where"), "-1 -1")
        self.assertEqual(r[3], "#0000cc", out)
        self.assertIn("alert: Counter is 3", console(out))
        self.assertEqual(r[4], "false", "confirm() without a dialog answers Cancel")
        self.assertIn("confirm: Sure? -> Cancel", console(out))
        self.assertEqual(last(out, "title"), "Counter 3")
        log = console(out)
        self.assertIn("clicked 1 click inc", log)
        self.assertIn("clicked 3 click inc", log)

    def test_noscript_shows_noscript_content(self):
        out = session("""noscript
go @FIX@/js-counter.html
wait 5
where @noscript
click @inc
title
js 1
""")
        self.assertNotEqual(last(out, "where"), "-1 -1", "the <noscript> paragraph is not laid out")
        self.assertEqual(last(out, "title"), "Counter 0", "a click ran a script")
        self.assertEqual(js(out)[0], "(no scripts on this page)")

    def test_todo_list(self):
        out = session("""size 800 600
go @FIX@/js-todo.html
wait 5
js list.children.length
click @what
type Make tea
key enter
js Array.from(document.querySelectorAll("#list span"), s => s.textContent).join("/") + " " + document.getElementById("what").value + "|"
js document.getElementById("left").textContent
click 30 84
js document.querySelector("#list li").className
click 390 117
js Array.from(document.querySelectorAll("#list span"), s => s.textContent).join("/")
console
""")
        r = js(out)
        self.assertEqual(r[0], "2")
        self.assertEqual(r[1], "Buy tea/Feed the cat/Make tea |", out)
        self.assertEqual(r[2], "3 left")
        self.assertEqual(r[3], "item done", out)
        self.assertEqual(r[4], "Buy tea/Make tea", out)
        self.assertIn("items 3 Buy tea/Feed the cat/Make tea", console(out))

    def test_form_checked_by_a_script(self):
        out = session("""size 800 600
go @FIX@/js-form.html
wait 5
click 70 155
js msg.textContent + "/" + msg.className
url
click @name
type Reimu
js document.getElementById("live").textContent
click @send
js msg.textContent
click @agree
js document.getElementById("agree").checked
click @plan
key down
key enter
js document.getElementById("plan").value + " " + log.join(" ")
click @send
wait 5
url
title
js document.getElementById("where").textContent
""")
        r = js(out)
        self.assertEqual(r[0], "Please give your name/bad", out)
        self.assertTrue(answers(out, "url")[0].endswith("js-form.html"), out)
        self.assertEqual(r[1], "typing Reimu", out)
        self.assertEqual(r[2], "Please agree first", out)
        self.assertEqual(r[3], "true")
        self.assertEqual(r[4], "coffee agree=true plan=coffee", out)
        self.assertEqual(last(out, "title"), "Form sent", out)
        self.assertEqual(r[5], "?name=Reimu&email=&plan=coffee&agree=on", out)

    def test_animation_with_timers_and_frames(self):
        out = session("""size 800 600
go @FIX@/js-anim.html
wait 5
js document.getElementById("box").style.left
run 2000
js document.getElementById("box").style.left + " " + document.getElementById("ticks").textContent
title
console
pixel 325 65
pixel 25 65
""")
        r = js(out)
        self.assertNotEqual(r[0], "300px", out)                                     # (timers may have run a few steps while the page loaded)
        self.assertEqual(r[1], "300px 30", out)
        self.assertTrue(last(out, "title").startswith("Moved in "), out)
        log = console(out)
        self.assertIn("animation done 30 10", log)
        self.assertIn("interval stopped", log)
        self.assertEqual(answers(out, "pixel")[0], "325 65 0000cc", out)
        self.assertEqual(answers(out, "pixel")[1], "25 65 ffffff", out)

    def test_scripts_that_throw(self):
        out = session("""size 800 600
go @FIX@/js-throw.html
wait 5
run 100
js document.getElementById("before").textContent + "/" + document.getElementById("after").textContent
click @after
console
pixel 350 70
""")
        self.assertEqual(js(out)[0], "first script ran/second script ran", out)
        log = console(out)
        joined = "\n".join(log)
        self.assertRegex(joined, r"Uncaught Error: boom from the page \(at deeper \(.*js-throw\.html#script1:\d+")
        self.assertRegex(joined, r"Uncaught ReferenceError: .*undefinedFunction")
        self.assertIn("Uncaught (in promise) TypeError: nobody catches this", joined)
        self.assertRegex(joined, r"Uncaught TypeError: .*null")
        self.assertEqual(last(out, "pixel"), "350 70 00aa00")

    def test_a_script_that_loops_for_ever(self):
        out = session("""size 800 600
go @FIX@/js-loop.html
wait 10
html
status
console
pixel 350 70
js 1 + 1
go @FIX@/js-counter.html
wait 5
click @inc
js document.getElementById("count").textContent
""", BROWSER_SCRIPT_MS="700")
        text = last(out, "html")
        self.assertIn("looping", text)
        self.assertNotIn("a later script ran", text)
        self.assertIn("the end of the page", text)
        log = "\n".join(console(out))
        self.assertIn("A script ran for more than 700 ms and was stopped", log)
        self.assertNotIn("caught:", log)
        self.assertIn("A script on this page was stopped", last(out, "status"))
        self.assertEqual(answers(out, "pixel")[0], "350 70 0000cc", out)
        self.assertEqual(js(out)[0], "(scripts are off for this page)")
        self.assertEqual(js(out)[1], "1", "the next page does not run its scripts")

    def test_runaway_timer_and_microtask_flood(self):
        page = ("<!doctype html><title>t</title><body><p id=p>x</p><script>"
                "setTimeout(function () { document.getElementById('p').textContent = 'timer'; for (;;) {} }, 10);"
                "</script>")
        out = session("""size 800 600
go data:text/html,%s
wait 5
run 1500
console
go data:text/html,<title>m</title><script>function f(){Promise.resolve().then(f)}f()</script><p>after</p>
wait 5
console
html
""" % page.replace(" ", "%20"), BROWSER_SCRIPT_MS="500")
        logs = console(out)
        self.assertTrue(any("ran for more than 500 ms" in l for l in logs), out)
        self.assertIn("after", last(out, "html"))

    def test_memory_limit(self):
        out = session("""size 800 600
go data:text/html,<title>m</title><p id=p>x</p><script>try{var a=[];for(;;)a.push(new Array(10000).fill(7))}catch(e){document.getElementById("p").textContent="caught "+e.name}</script>
wait 10
html
js 2 * 21
""", BROWSER_SCRIPT_MEMORY=str(32 << 20))
        self.assertIn("caught RangeError", last(out, "html"))
        self.assertEqual(js(out)[0], "42")

    def test_dom_api_checks(self):
        out = session("""size 800 600
go @FIX@/js-dom.html
wait 5
run 300
console
js document.getElementById("out").textContent
""")
        log = console(out)
        fails = [l for l in log if "FAIL" in l]
        self.assertEqual(fails, [], "\n".join(log))
        self.assertTrue(js(out)[0].startswith("PASSED "), out)
        self.assertTrue(any(l.startswith("DOM checks: all ") for l in log), log)

    def test_events_keys_links_and_script_order(self):
        out = session("""size 800 600
go @FIX@/js-events.html
wait 5
js order.join(",")
click @nav
url
key a
key down
keyup a
js keys.join(" ")
scrolly
click 400 130
js clicks.join(" ")
click 400 85
js clicks.join(" ")
click @jslink
js document.getElementById("keys").textContent
click @plain
wait 5
title
""")
        r = js(out)
        order = r[0].split(",")                                                    # an async script runs whenever it arrives: anywhere after the head's inline one
        self.assertIn("async", order, out)
        order.remove("async")
        self.assertEqual(order, ["head inline", "blocking:true:js-ext-blocking.js", "body inline", "defer:true", "DOMContentLoaded", "load"], out)
        self.assertTrue(answers(out, "url")[0].endswith("js-events.html"), "a prevented link navigated")
        self.assertEqual(r[1], "a:KeyA:65 ArrowDown:ArrowDown:40 up:a", out)
        self.assertEqual(last(out, "scrolly"), "0", "a prevented ArrowDown scrolled")
        self.assertEqual(r[2], "down:0:1 up inner@400,130:true outer<inner>", out)
        self.assertEqual(r[3], "down:0:1 up inner@400,130:true outer<inner> outer<outer>", out)
        self.assertEqual(r[4], "from a javascript link", out)
        self.assertEqual(last(out, "title"), "Form sent", "a plain link did not navigate")


    def test_scripts_that_scripts_insert(self):
        out = session("""size 800 600
go @FIX@/js-dynamic.html
wait 5
run 200
js ran.join(",")
""")
        ran = js(out)[0].split(",")
        self.assertEqual(ran[:3], ["inline:true", "after inline", "after external"], out)
        self.assertIn("external ran:true", ran)
        self.assertLess(ran.index("external ran:true"), ran.index("onload"), out)
        self.assertIn("error event", ran)
        self.assertNotIn("innerHTML script ran", ran)
        self.assertNotIn("a data block ran", ran)

    def test_hostile_scripts(self):
        """what careless or hostile pages do (recursion, cycles in the tree, recursion through click() and dispatchEvent, nodes removed during
        their own event, a deep tree, too many timers, garbage styles and handlers, two submissions): errors where the standard has them, the
        page goes on, the browser stays (under AddressSanitizer), and of the two submissions one navigation happens"""
        out = session("""size 800 600
go @FIX@/js-hostile.html
wait 10
console
url
title
""")
        log = console(out)
        results = [l for l in log if l.startswith("recursion:")]
        self.assertEqual(results, ["recursion:RangeError cycle:HierarchyRequestError self:HierarchyRequestError document child:HierarchyRequestError "
                                   "bad tag:InvalidCharacterError bad selector:SyntaxError not a node:TypeError wrong this:TypeError "
                                   "illegal constructor:TypeError click recursion:ok dispatch recursion:ok remove during dispatch:ok big innerHTML:ok "
                                   "deep tree:HierarchyRequestError deep layout:ok removed element:ok many timers:ok submit twice:ok style garbage:ok "
                                   "attribute garbage:ok end"], "\n".join(log))
        self.assertTrue(last(out, "url").endswith("js-form-done.html?x=1"), out)
        self.assertEqual(last(out, "title"), "Form sent")

    def test_javascript_address(self):
        out = session("""size 800 600
go @FIX@/js-counter.html
wait 5
go javascript:bump(5)
js count
""")
        self.assertEqual(js(out)[0], "5", out)


class Speed(unittest.TestCase):
    def test_a_thousand_elements(self):
        out = session("""size 800 600
go @FIX@/js-build.html
wait 5
console
js document.querySelectorAll(".cell").length
elapsed for (var i = 0; i < 1000; i++) grid.appendChild(document.createElement("div")).textContent = i; grid.children.length
""")
        log = console(out)
        built = [l for l in log if l.startswith("build 1000 elements")]
        self.assertTrue(built, log)
        self.assertEqual(js(out)[0], "1000")
        print("\n  " + built[0] + "\n  " + last(out, "elapsed"))


if __name__ == "__main__":
    unittest.main()
