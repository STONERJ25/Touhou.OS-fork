#!/usr/bin/env python3
"""The Wayland bridge against real clients, on Linux (docs/WAYLAND.md, phase W1).

user/bin/wayland-bridge is built for Linux with gcc, with tests/host/wayland_bridge/ standing in for what only TouhouOS has: gensokyo.h's log, clock and
getpeercred (shim.c) and libfairy (fakefairy.c: windows are memory, requests are logged, input comes from a script). The same sources as the TouhouOS build,
not a copy. Then clients talk to it on a private XDG_RUNTIME_DIR:

* wl_raw (user/test/wl_raw.c, built the same way): the window and its frame, the keymap, keys and modifiers, the pointer and the wheel, a configure from
  "Fairies", a size of the client's own, the close request, and the pixels of the last frame.
* when the distribution has them (WSL's Ubuntu here): the probe's GTK 3 window (tools/wayland-probe.py --as-client gtk3, through ctypes) gets a frame and
  the text typed through the bridge; GTK 4 (--as-client gtk4), Qt 6 and SDL 2 (the probe's compiled clients) as far as they get, which the test prints.

    python tools/hosttest.py discover -s tests/host -p "test_wayland_bridge.py" -v        (on Windows: runs in WSL's Ubuntu)
"""
import os
import re
import shutil
import signal
import subprocess
import sys
import tempfile
import time
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent.parent
SHIM = REPO / "tests" / "host" / "wayland_bridge"
OUT = REPO / "build" / "wayland-host"
PROBE = REPO / "tools" / "wayland-probe.py"


def COMMON_FLAGS():
    return ["-O1", "-g", "-D_GNU_SOURCE", "-Wall", "-Wno-unused-function", "-include", str(SHIM / "gensokyo.h"), "-I", str(SHIM),
            "-I", str(REPO / "user" / "lib" / "fairy" / "include"), "-I", str(OUT / "inc")]


def build():
    gcc = shutil.which("gcc")
    if not gcc or not sys.platform.startswith("linux"):
        raise unittest.SkipTest("needs Linux with gcc")
    OUT.mkdir(parents=True, exist_ok=True)
    inc = OUT / "inc"
    inc.mkdir(exist_ok=True)
    shutil.copy(REPO / "shared" / "keys.h", inc / "keys.h")      # only this one: shared/ has names a system header could take for its own
    common = COMMON_FLAGS()
    bridge = sorted(str(p) for p in (REPO / "user" / "bin" / "wayland-bridge").glob("*.c"))
    subprocess.run([gcc, *common, "-o", str(OUT / "wayland-bridge"), *bridge, str(SHIM / "fakefairy.c"), str(SHIM / "shim.c")], check=True)
    subprocess.run([gcc, *common, "-o", str(OUT / "wl_raw"), str(REPO / "user" / "test" / "wl_raw.c"), str(SHIM / "shim.c")], check=True)


class Session:
    """A bridge on a private runtime directory with a fake-Fairies script; run(client) runs one client against it and returns its output."""

    def __init__(self, script, scale=1):
        self.tmp = tempfile.mkdtemp(prefix="wlbridge-")
        os.chmod(self.tmp, 0o700)
        self.dump = os.path.join(self.tmp, "dump")
        os.mkdir(self.dump)
        with open(os.path.join(self.tmp, "script"), "w") as f:
            f.write(script)
        self.env = dict(os.environ, XDG_RUNTIME_DIR=self.tmp, WAYLAND_DISPLAY="wayland-0", FAKEFAIRY_SCRIPT=os.path.join(self.tmp, "script"),
                        FAKEFAIRY_DUMP=self.dump, FAKEFAIRY_SCALE=str(scale), GDK_BACKEND="wayland", QT_QPA_PLATFORM="wayland",
                        SDL_VIDEODRIVER="wayland", NO_AT_BRIDGE="1", GTK_A11Y="none")
        self.env.pop("DISPLAY", None)
        self.log_path = os.path.join(self.tmp, "bridge.log")
        self.log = open(self.log_path, "w")
        self.proc = subprocess.Popen([str(OUT / "wayland-bridge")], env=self.env, stdout=self.log, stderr=subprocess.STDOUT)
        end = time.time() + 10
        while "listening on" not in self.bridge_log():
            if time.time() > end or self.proc.poll() is not None:
                raise AssertionError("the bridge did not start:\n" + self.bridge_log())
            time.sleep(0.05)

    def bridge_log(self):
        with open(self.log_path) as f:
            return f.read()

    def run(self, argv, timeout=40):
        try:
            r = subprocess.run(argv, env=self.env, capture_output=True, text=True, timeout=timeout)
            return r.returncode, r.stdout + r.stderr
        except subprocess.TimeoutExpired as e:
            out = (e.stdout or b"").decode() if isinstance(e.stdout, bytes) else (e.stdout or "")
            err = (e.stderr or b"").decode() if isinstance(e.stderr, bytes) else (e.stderr or "")
            return None, out + err

    def close(self):
        if self.proc.poll() is None:
            self.proc.send_signal(signal.SIGTERM)
            try:
                self.proc.wait(5)
            except subprocess.TimeoutExpired:
                self.proc.kill()
        self.log.close()
        return self.bridge_log()

    def ppm(self, name):
        with open(os.path.join(self.dump, name), "rb") as f:
            data = f.read()
        parts = data.split(b"\n", 3)
        w, h = map(int, parts[1].split())
        return w, h, parts[3]


def pixel(img, x, y):
    w, h, rgb = img
    i = (y * w + x) * 3
    return tuple(rgb[i:i + 3])


def near(p, q, tol=8):
    return all(abs(a - b) <= tol for a, b in zip(p, q))


RAW_SCRIPT = """\
300 enter 30 40
400 move 50 60
500 press 1
560 release 1
700 type xY
900 wheel -1
1100 configure 400 250
1800 key 0x22 1
1850 key 0x22 0
2600 dump raw
2700 close
"""


class Bridge(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        build()

    def test_wl_raw(self):
        s = Session(RAW_SCRIPT)
        try:
            rc, out = s.run([str(OUT / "wl_raw"), "--title", "host raw"])
        finally:
            log = s.close()
        both = out + "\n" + log
        self.assertEqual(rc, 0, both)
        for want in [r"window 320x200 shown", r"decoration mode 2", r"configure 0x0", r"keymap format 1, 9051 bytes, an XKB keymap",
                     r"repeat rate 30 delay 500", r"keyboard enter", r"pointer enter at 30,40", r"button 0x110 down at 50,60", r"button 0x110 up",
                     r"key 45 down", r"key 42 down", r"modifiers depressed 1 latched 0 locked 16", r"key 21 down", r"modifiers depressed 0",
                     r"axis_discrete 0 1", r"axis 0 value 10", r"configure 400x250 activated", r"grew to 440x280",
                     r"closed by the compositor after \d+ commits"]:
            self.assertRegex(out, want, both)
        for want in [r"\[Parsee\] client 1 connected", r"\[Parsee\] client 1: window 1 \"host raw\", 320x200, with a frame",
                     r"\[fairy\] window 1 created 320x200 \"host raw\" flags 0x1", r"\[fairy\] window 1 buffer 400x250",
                     r"\[Parsee\] client 1: the window \"host raw\" takes the size the client chose, 440x280",
                     r"\[fairy\] window 1 moved to 40,30 with content 440x280", r"\[Parsee\] client 1 \(pid \d+\) left: it hung up"]:
            self.assertRegex(log, want, both)
        img = s.ppm("raw-1.ppm")
        self.assertEqual(img[:2], (440, 280))
        self.assertTrue(near(pixel(img, 0, 0), (0x10, 0x10, 0x10)), pixel(img, 0, 0))
        for (x, y), want in [((12, 12), (0xE0, 0x40, 0x40)), ((428, 12), (0x40, 0xC0, 0x40)), ((12, 268), (0x40, 0x60, 0xE0)), ((428, 268), (0xE0, 0xE0, 0x40)),
                             ((50, 60), (0, 0, 0))]:
            self.assertTrue(near(pixel(img, x, y), want), f"({x}, {y}): {pixel(img, x, y)}, want {want}")

    def test_many_clients_and_bad_ones(self):
        """Twenty wl_raw windows at once, and the eight broken clients of wl_raw --bad among them: each broken one gets its error and leaves, the others
        draw to the end."""
        s = Session("")
        bad = ["object", "opcode", "pool", "huge", "garbage", "string", "unconfigured", "noread"]
        try:
            procs = [subprocess.Popen([str(OUT / "wl_raw"), "--title", f"many {i}", "--seconds", "4"], env=s.env, stdout=subprocess.PIPE,
                                      stderr=subprocess.STDOUT, text=True) for i in range(20)]
            procs += [subprocess.Popen([str(OUT / "wl_raw"), "--title", f"bad {k}", "--bad", k], env=s.env, stdout=subprocess.PIPE,
                                       stderr=subprocess.STDOUT, text=True) for k in bad]
            outs = [p.communicate(timeout=60)[0] for p in procs]
        finally:
            log = s.close()
        for i, (p, out) in enumerate(zip(procs[:20], outs[:20])):
            self.assertEqual(p.returncode, 0, f"client {i}:\n{out}\n{log[-3000:]}")
            self.assertIn("window 320x200 shown", out)
            self.assertRegex(out, r"time is up after \d+ commits")
        want = {"object": r"error object 1 code 0: invalid object 999",
                "opcode": r"error object 4 code 1: invalid method 50 of wl_compositor@4",
                "pool": r"error object \d+ code 1: a buffer 100x100, stride 400, at 0 is not inside the pool of 4096 bytes",
                "huge": r"error object \d+ code 2: a pool of 1073741824 bytes is over the bridge's limit of 256 MiB",
                "garbage": r"error object 1 code 1: a message of 6 bytes",
                "string": r"error object \d+ code 1: xdg_toplevel.set_title: a string that is not terminated",
                "unconfigured": r"error object \d+ code 3: a buffer was attached before the first configure",
                "noread": r"disconnected"}                         # the same as tests/case_wayland_bridge.py's BAD
        for k, p, out in zip(bad, procs[20:], outs[20:]):
            self.assertEqual(p.returncode, 3, f"--bad {k}:\n{out}")
            self.assertRegex(out, want[k], f"--bad {k}:\n{out}")
        self.assertEqual(len(re.findall(r"\[Parsee\] client \d+ connected", log)), 28, log[-3000:])
        self.assertEqual(len(re.findall(r"\[Parsee\] client \d+ \(pid \d+\): protocol error", log)), 7, log[-3000:])
        self.assertEqual(len(re.findall(r"left: it does not read its messages", log)), 1, log[-3000:])
        self.assertEqual(len(re.findall(r"\[fairy\] window \d+ created", log)), 27, log[-3000:])   # every one but "unconfigured"
        self.assertEqual(len(re.findall(r"\[fairy\] window \d+ destroyed", log)), 27, log[-3000:])

    # W2: copy, paste from the native side, a right click's menu as a popup, closed by a click elsewhere (fairyd's FE_CLOSE)
    W2_SCRIPT = ("600 enter 100 40\n700 move 120 40\n1500 type Hi\n2000 ctrl a\n2300 ctrl c\n3000 clip Yo\n3300 ctrl a\n3500 ctrl v\n"
                 "4200 move 120 40\n4300 press 2\n4360 release 2\n5200 dump popup\n5600 closepopups\n6200 dump after\n6600 close\n")

    def w2_checks(self, name, out, log):
        """What every toolkit should do with W2_SCRIPT; returns the facts for the print."""
        facts = {
            "copy": bool(re.search(r"\[fairy\] clipboard set, 2 bytes: 'Hi'", log)),
            "paste": "ENTRY-TEXT 'Yo'" in out,
            "popup": bool(re.search(r"\[Parsee\] client \d+: popup \d+ at", log)),
            "popup_done": bool(re.search(r"\[Parsee\] client \d+: popup \d+ dismissed", log)),
            "cursor_image": bool(re.search(r"\[fairy\] window \d+ cursor image \d+x\d+", log)),
        }
        print(f"{name}: {facts}")
        return facts

    def test_gtk3_clipboard_and_popup(self):
        if subprocess.run(["python3", "-c", "import ctypes; ctypes.CDLL('libgtk-3.so.0')"], capture_output=True).returncode:
            raise unittest.SkipTest("no GTK 3")
        s, rc, out, log = self.gtk_session("gtk3", self.W2_SCRIPT, timeout=60)
        both = out + "\n" + log
        print("\n--- GTK 3, W2 ---\n" + both[-5000:])
        facts = self.w2_checks("GTK 3", out, log)
        self.assertTrue(facts["copy"], f"Ctrl+C did not reach the Fairies clipboard:\n{both}")
        self.assertTrue(facts["paste"], f"the native text was not pasted:\n{both}")
        self.assertTrue(facts["popup"] and facts["popup_done"], f"no context menu popup, or it was not dismissed:\n{both}")
        self.assertEqual(rc, 0, both)

    def test_gtk4_clipboard_and_popup(self):
        if subprocess.run(["python3", "-c", "import ctypes; ctypes.CDLL('libgtk-4.so.1')"], capture_output=True).returncode:
            raise unittest.SkipTest("no GTK 4")
        rc, out, log = self.other_client("GTK 4, W2", ["python3", str(PROBE), "--as-client", "gtk4"], self.W2_SCRIPT)
        facts = self.w2_checks("GTK 4", out, log)
        self.assertTrue(facts["copy"] and facts["paste"], f"GTK 4's clipboard:\n{out}\n{log[-4000:]}")

    def test_qt6_clipboard_and_popup(self):
        exe = self.compiled("qt6-client", "QT6_SOURCE", "g++", "Qt6Widgets")
        rc, out, log = self.other_client("Qt 6, W2", [exe], self.W2_SCRIPT.replace("120 40", "120 100"))
        facts = self.w2_checks("Qt 6", out, log)
        self.assertTrue(facts["copy"] and facts["paste"], f"Qt 6's clipboard:\n{out}\n{log[-4000:]}")

    RAW_W2_SCRIPT = ("300 enter 200 120\n400 move 200 120\n500 press 2\n560 release 2\n1200 key 0x18 1\n1250 key 0x18 0\n1500 pmove 10 10\n"
                     "1600 ppress 1\n1660 prelease 1\n2000 closepopups\n2500 move 40 40\n2700 key 0x15 1\n2750 key 0x15 0\n3200 clip from fairies\n"
                     "3600 key 0x19 1\n3650 key 0x19 0\n4200 dump w2\n4600 close\n")

    def test_wl_raw_w2(self):
        """wl_raw's W2 cases: a popup at a right click with a grab (the keyboard goes to it, a click in it, popup_done), a subsurface composited
        into the window (its pixels, the pointer reported on it), copy into Fairies and paste from it, a pointer image."""
        s = Session(self.RAW_W2_SCRIPT)
        try:
            rc, out = s.run([str(OUT / "wl_raw"), "--title", "w2", "--popup", "--sub", "--copy", "copied by wl_raw", "--cursor"])
        finally:
            log = s.close()
        both = out + "\n" + log
        print("\n--- wl_raw W2 ---\n" + both[-6000:])
        self.assertEqual(rc, 0, both)
        for want in [r"subsurface at 30,30, 60x40", r"pointer enter subsurface at 10,10", r"cursor set", r"popup asked at 200,120",
                     r"popup configure 201,121 120x80", r"popup shown", r"keyboard enter popup", r"key 24 down", r"pointer enter popup at 10,10",
                     r"popup clicked at 10,10", r"popup done", r"selection set to 'copied by wl_raw'", r"sent \d+ bytes as text/plain;charset=utf-8",
                     r"selection offered \(text\)", r"pasted 'from fairies'"]:
            self.assertRegex(out, want, both)
        for want in [r"\[fairy\] popup \d+ created at 245,177 120x80", r"\[Parsee\] client 1: popup \d+ at 245,177 \(201,121 from its parent\), 120x80, with a grab",
                     r"\[fairy\] clipboard set, 16 bytes: 'copied by wl_raw'", r"\[fairy\] window 1 cursor image 16x16, hot spot 0,0, scale 1, 256 pixels"]:
            self.assertRegex(log, want, both)
        img = s.ppm("w2-1.ppm")
        self.assertTrue(near(pixel(img, 30 + 10, 30 + 10), (0xFF, 0x00, 0xFF)), f"the subsurface's magenta: {pixel(img, 40, 40)}")
        self.assertTrue(near(pixel(img, 30 + 70, 30 + 10), (0xE0, 0x40, 0x40)), f"the window's own pattern beside it: {pixel(img, 100, 40)}")

    def test_wl_raw_submenu_and_tooltip(self):
        """A submenu (a popup whose parent is a popup, with its own grab: the keyboard goes up to it) and its dismissal topmost first; a tooltip
        (a popup without a grab: the keyboard stays where it was)."""
        script = ("300 enter 200 120\n400 move 200 120\n500 press 2\n560 release 2\n1200 key 0x1f 1\n1250 key 0x1f 0\n2000 closepopups\n"
                  "2600 key 0x14 1\n2650 key 0x14 0\n3400 dump tip\n3600 close\n")
        s = Session(script)
        try:
            rc, out = s.run([str(OUT / "wl_raw"), "--title", "menus", "--popup"])
        finally:
            log = s.close()
        both = out + "\n" + log
        print("\n--- wl_raw submenu and tooltip ---\n" + out[-2500:])
        self.assertEqual(rc, 0, both)
        for want in [r"submenu configure 120,4 100x60", r"submenu shown", r"keyboard enter submenu", r"submenu done[\s\S]*popup done",
                     r"tooltip configure -25,30 90x24", r"tooltip shown"]:
            self.assertRegex(out, want, both)
        self.assertNotRegex(out, r"keyboard enter tooltip", both)
        self.assertRegex(log, r"\[Parsee\] client 1: popup \d+ at \d+,\d+ \(120,4 from its parent\), 100x60, with a grab", both)

    def test_wl_raw_w2_bad(self):
        """The new interfaces' broken requests: each client gets its error and leaves."""
        want = {"positioner": r"error object \d+ code 5: a positioner without a size or an anchor rectangle",
                "subself": r"error object \d+ code 0: wl_surface@\d+ cannot become a subsurface",
                "shape": r"error object \d+ code 1: shape 99",
                "edge": r"error object \d+ code 0: resize edge 3"}
        s = Session("")
        try:
            outs = {k: s.run([str(OUT / "wl_raw"), "--title", k, "--bad", k], timeout=30) for k in want}
        finally:
            log = s.close()
        for k, (rc, out) in outs.items():
            self.assertEqual(rc, 3, f"--bad {k}:\n{out}")
            self.assertRegex(out, want[k], f"--bad {k}:\n{out}\n{log[-2000:]}")

    def test_core_tables_match_libwayland(self):
        """The hand-written tables of the core interfaces against the ones libwayland-client exports (compiled from wayland.xml): every request and event
        of the version the bridge offers, in order, with the same signature and the same interface for a new object."""
        import ctypes
        try:
            lib = ctypes.CDLL("libwayland-client.so.0")
        except OSError:
            raise unittest.SkipTest("no libwayland-client")
        exe = OUT / "tables_dump"
        subprocess.run(["gcc", *COMMON_FLAGS(), "-I", str(REPO / "user" / "bin" / "wayland-bridge"), "-o", str(exe), str(SHIM / "tables_dump.c"),
                        str(REPO / "user" / "bin" / "wayland-bridge" / "proto.c")], check=True)
        ours = {}
        for line in subprocess.run([str(exe)], capture_output=True, text=True, check=True).stdout.splitlines():
            iface, ver, kind, name, sig, typ = line.split()
            t = ours.setdefault(iface, {"version": int(ver), "req": [], "ev": []})
            t[kind].append((name, "" if sig == "-" else sig, None if typ == "-" else typ))

        class Msg(ctypes.Structure):
            _fields_ = [("name", ctypes.c_char_p), ("signature", ctypes.c_char_p), ("types", ctypes.c_void_p)]

        class Iface(ctypes.Structure):
            pass
        Iface._fields_ = [("name", ctypes.c_char_p), ("version", ctypes.c_int), ("method_count", ctypes.c_int), ("methods", ctypes.POINTER(Msg)),
                          ("event_count", ctypes.c_int), ("events", ctypes.POINTER(Msg))]

        def messages(arr, count):
            out = []
            for k in range(count):
                m = arr[k]
                sig = m.signature.decode()
                since = int(re.match(r"\d*", sig).group(0) or 1)
                sig = sig.lstrip("0123456789")
                types = ctypes.cast(m.types, ctypes.POINTER(ctypes.c_void_p))
                newtype, arg = None, 0
                for ch in sig:
                    if ch == "?":
                        continue
                    if ch == "n" and types and types[arg]:
                        newtype = ctypes.cast(types[arg], ctypes.POINTER(Iface)).contents.name.decode()
                    arg += 1
                out.append((m.name.decode(), sig, newtype, since))
            return out

        checked = []
        for name, t in ours.items():
            try:
                sym = Iface.in_dll(lib, name + "_interface")
            except ValueError:
                continue                                         # xdg-shell and the decorations: not in libwayland; real clients pin them
            self.assertLessEqual(t["version"], sym.version, name)
            for kind, theirs in (("req", messages(sym.methods, sym.method_count)), ("ev", messages(sym.events, sym.event_count))):
                wanted = [(n, s, ty) for n, s, ty, since in theirs if since <= t["version"]]
                self.assertEqual(t[kind][:len(wanted)], wanted, f"{name} {kind}")
                self.assertEqual(len(t[kind]), len(wanted), f"{name} {kind}: messages beyond version {t['version']}")
            checked.append(name)
        print(f"\nthe tables of {len(checked)} core interfaces agree with libwayland-client's: {', '.join(sorted(checked))}")
        self.assertGreaterEqual(len(checked), 18)

    def gtk_session(self, client, script, timeout=60):
        if not shutil.which("python3"):
            raise unittest.SkipTest("no python3")
        s = Session(script)
        try:
            rc, out = s.run(["python3", str(PROBE), "--as-client", client], timeout=timeout)
        finally:
            log = s.close()
        return s, rc, out, log

    def test_gtk3_window(self):
        probe = subprocess.run(["python3", "-c", "import ctypes; ctypes.CDLL('libgtk-3.so.0')"], capture_output=True)
        if probe.returncode:
            raise unittest.SkipTest("no GTK 3")
        script = "600 enter 100 60\n700 move 120 70\n1500 type Hi\n3000 dump gtk3\n3300 close\n"
        s, rc, out, log = self.gtk_session("gtk3", script)
        both = out + "\n" + log
        print("\n--- GTK 3 ---\n" + both[-4000:])
        self.assertRegex(log, r"\[Parsee\] client 1: window 1 \"Probe window\", \d+x\d+, with a frame", both)
        self.assertRegex(out, r"ENTRY-TEXT 'Hi'", both)
        self.assertEqual(rc, 0, both)

    def other_client(self, name, argv, script):
        s = Session(script)
        try:
            rc, out = s.run(argv, timeout=60)
        finally:
            log = s.close()
        both = out + "\n" + log
        print(f"\n--- {name} (status {rc}) ---\n" + both[-3500:])
        self.assertIn("[Parsee] stopping", log, f"{name}: the bridge did not end by itself\n{both}")
        self.assertNotRegex(log, r"protocol error", f"{name}: the bridge refused it\n{both}")
        return rc, out, log

    def compiled(self, name, attr, compiler, pkg):
        import importlib.util
        spec = importlib.util.spec_from_file_location("wayland_probe", PROBE)
        probe = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(probe)
        if subprocess.run(["pkg-config", "--exists", pkg]).returncode:
            raise unittest.SkipTest(f"no {pkg}")
        return probe.compiled_client(name, getattr(probe, attr), compiler, pkg)

    TYPE_SCRIPT = "600 enter 100 60\n700 move 110 70\n1500 type Hi\n3000 dump shot\n3300 close\n"

    def test_gtk4_window(self):
        if subprocess.run(["python3", "-c", "import ctypes; ctypes.CDLL('libgtk-4.so.1')"], capture_output=True).returncode:
            raise unittest.SkipTest("no GTK 4")
        rc, out, log = self.other_client("GTK 4", ["python3", str(PROBE), "--as-client", "gtk4"], self.TYPE_SCRIPT)
        self.assertRegex(log, r"\[Parsee\] client 1: window 1 ", out + log)

    def test_qt6_window(self):
        exe = self.compiled("qt6-client", "QT6_SOURCE", "g++", "Qt6Widgets")
        rc, out, log = self.other_client("Qt 6", [exe], self.TYPE_SCRIPT)
        self.assertRegex(log, r"\[Parsee\] client 1: window 1 ", out + log)

    def test_sdl2_window(self):
        exe = self.compiled("sdl2-client", "SDL2_SOURCE", "gcc", "sdl2")
        rc, out, log = self.other_client("SDL 2", [exe, "software"], self.TYPE_SCRIPT)
        self.assertRegex(log, r"\[Parsee\] client 1: window 1 ", out + log)


if __name__ == "__main__":
    unittest.main()
