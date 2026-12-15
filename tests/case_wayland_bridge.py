"""Phase W1 of docs/WAYLAND.md: the bridge (user/bin/wayland-bridge, log tag Parsee) with our own raw client (user/test/wl_raw.c).

* `wayland_raw_window`: wl_raw's window is on the screen with its pattern (pixels), in a HakureiDE frame titled as it asked; keys reach it with their evdev
  codes and modifiers, a click lands at the right surface coordinates, the wheel is an axis event, dragging the frame gives a configure with the new size,
  a size the client chooses itself is followed by the Fairies window, 60 frames go through frame callbacks at the 60 Hz clock, and the close button ends it.
* `wayland_shadow_and_scale`: a client that draws a transparent margin and sets its window geometry is cut to it; a client at buffer scale 2 on a scale-1
  screen is shown at its logical size; a client without decorations gets no frame.
* `wayland_two_clients`: two windows at once; the keyboard goes to the one that has the focus, and moves with a click.
* `wayland_bad_clients`: a request to an unknown object, an unknown opcode, a buffer outside its pool, a 1 GiB sparse pool, a message of 6 bytes, a string
  without its zero, a buffer before the first configure, and a client that never reads: each is disconnected with its error, and the bridge serves the next.

    python tools/qemu-slot.py --slots 3 -- python tests/run_all.py wayland_raw wayland_shadow wayland_two wayland_bad
"""
import re
import sys
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from harness import test, Qemu, scaled
from guitools import Gui, FIRST_WINDOW_CONTENT, near

WL_RAW = "/ScarletDevilMansion/lib/kernel-tests/wl_raw"
QUAD = [(0xE0, 0x40, 0x40), (0x40, 0xC0, 0x40), (0x40, 0x60, 0xE0), (0xE0, 0xE0, 0x40)]   # wl_raw's quadrants: top left, top right, bottom left, bottom right
QUAD2 = [(0xC0, 0x40, 0xC0), (0x40, 0xC0, 0xC0), (0xC0, 0x80, 0x40), (0x80, 0x80, 0x80)]  # after the key c
BORDER = (0x10, 0x10, 0x10)


def cascade_content(k):
    """Where fairyd puts the content of the k-th decorated window (0 first): it cascades by 30 pixels from (40, 30), inside a 4-pixel border and
    under a 22-pixel title."""
    return 40 + (k * 30) % 240 + 4, 30 + (k * 30) % 180 + 26


def bridge_alive(g):
    out = g.sh("ls /run/user/1000/")
    return "wayland-0" in out and "Parsee] stopping" not in g.vm.text()


def wait_log(vm, pattern, start, timeout=30):
    """The first match of pattern in the serial output after offset start (the bridge and wl_raw log there; the shell's markers do not move this)."""
    rx = re.compile(pattern, re.S)
    end = time.time() + scaled(timeout)
    while True:
        m = rx.search(vm.text(), start)
        if m:
            return m
        if time.time() > end:
            raise TimeoutError(f"no /{pattern}/ in the serial output; its tail:\n" + vm.text()[-2500:])
        time.sleep(0.1)


def start_bridge(g):
    vm = g.vm
    mark = len(vm.text())
    g.sh("wayland-bridge > /tmp/bridge.out 2>&1 &")
    return wait_log(vm, r"\[Parsee\] listening on (\S+) \(screen (\d+)x(\d+), scale (\d+)\)", mark)


def start_raw(g, args, expect_size=None):
    vm = g.vm
    mark = len(vm.text())
    g.sh(f"{WL_RAW} {args} > /tmp/raw.log 2>&1 &")
    m = wait_log(vm, r"\[wl_raw\] window (\d+)x(\d+) shown", mark)
    time.sleep(scaled(1.0))
    return mark, m


def quadrants_at(shot, vm, x0, y0, w, h, colours, tol=24):
    pts = [(x0 + 12, y0 + 12), (x0 + w - 12, y0 + 12), (x0 + 12, y0 + h - 12), (x0 + w - 12, y0 + h - 12)]
    got = [vm.pixel(x, y, shot) for x, y in pts]
    return all(near(a, b, tol) for a, b in zip(got, colours)), got


@test
def wayland_raw_window():
    """wl_raw in a frame: pattern, keys, modifiers, a click, the wheel, a drag of the frame, a size of its own, 60 frames, the close button."""
    with Qemu(cmdline="text", name="t-wl-raw", mem="768M") as vm:
        g = Gui(vm)
        g.start_desktop()
        m = start_bridge(g)
        assert m.group(1) == "/run/user/1000/wayland-0", m.group(0)
        mark, m = start_raw(g, "--title 'W1 raw'")
        assert m.groups() == ("320", "200"), m.group(0)
        log = vm.text()[mark:]
        for want in (r"\[Parsee\] client 1 connected \(pid \d+, user 1000\)", r"\[Parsee\] client 1: window \d+ \"W1 raw\", 320x200, with a frame",
                     r"\[wl_raw\] decoration mode 2", r"\[wl_raw\] configure 0x0", r"\[wl_raw\] keymap format 1, 9051 bytes, an XKB keymap",
                     r"\[wl_raw\] repeat rate 30 delay 500", r"\[wl_raw\] output mode \d+x\d+", r"\[wl_raw\] surface enters the output"):
            assert re.search(want, log), f"missing /{want}/ in:\n{log[-3000:]}"
        wait_log(vm, r"\[wl_raw\] keyboard enter", mark)
        wait_log(vm, r"\[wl_raw\] configure 320x200 activated", mark)
        cx, cy = FIRST_WINDOW_CONTENT
        shot = vm.screen_ppm()
        ok, got = quadrants_at(shot, vm, cx, cy, 320, 200, QUAD)
        assert ok, f"the pattern at the first window's place: {got}"
        assert near(vm.pixel(cx, cy, shot), BORDER, 20) and near(vm.pixel(cx + 319, cy + 199, shot), BORDER, 20), "the 2-pixel border is not at the content's edge"

        # keys: c changes the colours; Shift+x comes with the modifiers
        mark = len(vm.text())
        g.type("c")
        wait_log(vm, r"\[wl_raw\] key 46 down", mark)
        wait_log(vm, r"\[wl_raw\] key 46 up", mark)
        time.sleep(scaled(0.8))
        ok, got = quadrants_at(vm.screen_ppm(), vm, cx, cy, 320, 200, QUAD2)
        assert ok, f"after c the pattern has the second colours: {got}"
        mark = len(vm.text())
        g.key("x", shift=True)
        wait_log(vm, r"\[wl_raw\] key 42 down.*?modifiers depressed 1 latched 0 locked 16.*?key 45 down.*?key 45 up.*?key 42 up.*?modifiers depressed 0", mark)

        # a click at content (50, 40) is surface (50, 40); the wheel is an axis event of 10 and a discrete step
        mark = len(vm.text())
        g.click(cx + 50, cy + 40)
        m = wait_log(vm, r"\[wl_raw\] button 0x110 down at (\d+),(\d+)", mark)
        assert m.groups() == ("50", "40"), m.group(0)
        time.sleep(scaled(0.6))
        assert near(vm.pixel(cx + 47, cy + 37), (0, 0, 0), 12), "the click's black square"     # its top-left corner: the arrow covers the rest
        mark = len(vm.text())
        vm.mouse_button("wheel-down", True)
        vm.mouse_button("wheel-down", False)
        wait_log(vm, r"\[wl_raw\] axis_discrete 0 1", mark)
        wait_log(vm, r"\[wl_raw\] axis 0 value 10", mark)

        # the frame's bottom-right corner dragged by (60, 40): a configure of 380x240
        ox, oy, ow, oh = cx - 4, cy - 26, 320 + 8, 200 + 30
        mark = len(vm.text())
        g.drag(ox + ow - 2, oy + oh - 2, ox + ow - 2 + 60, oy + oh - 2 + 40, steps=4)
        wait_log(vm, r"\[wl_raw\] configure 380x240", mark)
        time.sleep(scaled(1.0))
        ok, got = quadrants_at(vm.screen_ppm(), vm, cx, cy, 380, 240, QUAD2)
        assert ok, f"after the drag the pattern fills 380x240: {got}"

        # g: the client grows itself by 40x30, and the Fairies window follows
        mark = len(vm.text())
        g.type("g")
        wait_log(vm, r"\[wl_raw\] grew to 420x270", mark)
        wait_log(vm, r"\[Parsee\] client 1: the window \"W1 raw\" takes the size the client chose, 420x270", mark)
        time.sleep(scaled(1.0))
        ok, got = quadrants_at(vm.screen_ppm(), vm, cx, cy, 420, 270, QUAD2)
        assert ok, f"after g the window is 420x270: {got}"

        # a: 60 frames through frame callbacks, at the bridge's 60 Hz clock
        mark = len(vm.text())
        g.type("a")
        m = wait_log(vm, r"\[wl_raw\] 60 frames in (\d+) ms", mark, timeout=60)
        ms = int(m.group(1))
        print(f"wayland_raw_window: 60 frames in {ms} ms")
        assert 900 <= ms <= scaled(8000), f"60 frame callbacks took {ms} ms"

        # the close button: xdg_toplevel.close, and the client leaves
        mark = len(vm.text())
        ow = 420 + 8
        g.click(ox + ow - 18, oy + 15)
        wait_log(vm, r"\[wl_raw\] closed by the compositor after \d+ commits, \d+ frame callbacks, \d+ releases", mark)
        wait_log(vm, r"\[Parsee\] client 1 \(pid \d+\) left: it hung up", mark)
        assert bridge_alive(g), "the bridge ended"


@test
def wayland_shadow_and_scale():
    """A transparent 12-pixel margin cut away by the window geometry; buffer scale 2 on a scale-1 screen; no decorations asked: no frame."""
    with Qemu(cmdline="text", name="t-wl-shadow", mem="768M") as vm:
        g = Gui(vm)
        g.start_desktop()
        start_bridge(g)
        mark, m = start_raw(g, "--title shadow --shadow 12")
        wait_log(vm, r"\[Parsee\] client 1: the first frame of \"shadow\": buffer 344x224 at scale 1, window geometry 12,12 320x200", mark)
        cx, cy = FIRST_WINDOW_CONTENT
        shot = vm.screen_ppm()
        ok, got = quadrants_at(shot, vm, cx, cy, 320, 200, QUAD)
        assert ok, f"the pattern without its margin: {got}"
        assert near(vm.pixel(cx, cy, shot), BORDER, 20), "the content starts with the pattern's border, not the transparent margin"
        mark = len(vm.text())
        g.click(cx + 30, cy + 20)
        m = wait_log(vm, r"\[wl_raw\] button 0x110 down at (\d+),(\d+)", mark)
        assert m.groups() == ("42", "32"), f"surface coordinates include the margin: {m.group(0)}"
        g.key("q")
        wait_log(vm, r"\[wl_raw\] quit by key", mark)
        g.move_to(700, 600)                                      # the arrow away from the pixels looked at below
        mark, m = start_raw(g, "--title scaled --scale 2 --size 200x150")
        wait_log(vm, r"\[Parsee\] client 2: the first frame of \"scaled\": buffer 400x300 at scale 2, window geometry 0,0 200x150", mark)
        shot = vm.screen_ppm()
        cx, cy = cascade_content(1)
        ok, got = quadrants_at(shot, vm, cx, cy, 200, 150, QUAD)
        assert ok, f"a scale-2 buffer at its logical size: {got}"
        g.key("q")
        wait_log(vm, r"\[wl_raw\] quit by key", mark)
        mark, m = start_raw(g, "--title bare --no-deco")
        wait_log(vm, r"\[Parsee\] client 3: window \d+ \"bare\", 320x200, without a frame", mark)
        shot = vm.screen_ppm()
        assert near(vm.pixel(0, 0, shot), BORDER, 12) and near(vm.pixel(12, 12, shot), QUAD[0], 24),             f"an undecorated window is put at (0, 0) without a frame: {vm.pixel(0, 0, shot)} {vm.pixel(12, 12, shot)}"


@test
def wayland_two_clients():
    """Two wl_raw windows: keys go to the focused one; a click moves the focus and the keyboard with it."""
    with Qemu(cmdline="text", name="t-wl-two", mem="768M") as vm:
        g = Gui(vm)
        g.start_desktop()
        start_bridge(g)
        start_raw(g, "--title one --size 300x180")
        mark = len(vm.text())
        g.sh(f"{WL_RAW} --title two --size 300x180 > /tmp/raw2.log 2>&1 &")
        wait_log(vm, r"\[wl_raw\] window 300x180 shown", mark)
        wait_log(vm, r"\[Parsee\] client 2: window \d+ \"two\"", mark)
        time.sleep(scaled(1.5))
        mark = len(vm.text())
        g.type("x")
        wait_log(vm, r"\[wl_raw\] key 45 down", mark)
        log = vm.text()[mark:]
        assert log.count("key 45 down") == 1, f"one client heard the key: {log}"
        cx, cy = FIRST_WINDOW_CONTENT                            # the first window's content, partly under the second (cascaded)
        mark = len(vm.text())
        g.click(cx + 10, cy + 170)
        wait_log(vm, r"\[wl_raw\] keyboard enter", mark)
        wait_log(vm, r"\[wl_raw\] keyboard leave", mark)
        mark = len(vm.text())
        g.type("q")
        wait_log(vm, r"\[wl_raw\] quit by key", mark)
        wait_log(vm, r"\[Parsee\] client 1 \(pid \d+\) left", mark)
        mark = len(vm.text())
        g.click(cx + 150, cy + 100)
        g.type("q")
        wait_log(vm, r"\[Parsee\] client 2 \(pid \d+\) left", mark)


BAD = [("object", r"error object 1 code 0: invalid object 999"),
       ("opcode", r"error object 4 code 1: invalid method 50 of wl_compositor@4"),
       ("pool", r"error object \d+ code 1: a buffer 100x100, stride 400, at 0 is not inside the pool of 4096 bytes"),
       ("huge", r"error object \d+ code 2: a pool of 1073741824 bytes is over the bridge's limit of 256 MiB"),
       ("garbage", r"error object 1 code 1: a message of 6 bytes"),
       ("string", r"error object \d+ code 1: xdg_toplevel.set_title: a string that is not terminated"),
       ("unconfigured", r"error object \d+ code 3: a buffer was attached before the first configure"),
       ("noread", r"disconnected"),
       ("positioner", r"error object \d+ code 5: a positioner without a size or an anchor rectangle"),     # W2's interfaces
       ("subself", r"error object \d+ code 0: wl_surface@\d+ cannot become a subsurface"),
       ("shape", r"error object \d+ code 1: shape 99"),
       ("edge", r"error object \d+ code 0: resize edge 3")]


@test
def wayland_bad_clients():
    """Each broken client is disconnected with its error; the bridge lives on and shows a good client afterwards."""
    with Qemu(cmdline="text", name="t-wl-bad", mem="768M") as vm:
        g = Gui(vm)
        g.start_desktop()
        start_bridge(g)
        for n, (kind, want) in enumerate(BAD, 1):
            mark = len(vm.text())
            g.sh(f"{WL_RAW} --title bad-{kind} --bad {kind} > /tmp/bad.log 2>&1; echo BADRC=$?")
            m = wait_log(vm, r"BADRC=(\d+)", mark, timeout=60)
            assert m.group(1) == "3", f"{kind}: wl_raw ended with {m.group(1)}:\n{vm.text()[mark:][-1500:]}"
            wait_log(vm, r"\[wl_raw\] " + want, mark)
            if kind == "noread":
                wait_log(vm, rf"\[Parsee\] client {n} \(pid \d+\) left: it does not read its messages", mark)
            else:
                wait_log(vm, rf"\[Parsee\] client {n} \(pid \d+\): protocol error", mark)
                wait_log(vm, rf"\[Parsee\] client {n} \(pid \d+\) left", mark)
        mark, m = start_raw(g, "--title after")
        cx, cy = cascade_content(11)                             # eleven of the bad ones had a window first
        ok, got = quadrants_at(vm.screen_ppm(), vm, cx, cy, 320, 200, QUAD)
        assert ok and bridge_alive(g), f"the bridge after twelve bad clients: {got}"


def build_python_gui_root():
    """build/linux-inputs/linux-root-python-gui.tar (tools/make-linux-root.py --python --gui, from the Ubuntu in WSL), unless it is newer than the script."""
    import subprocess
    from case_linux import INPUTS
    tar = INPUTS / "linux-root-python-gui.tar"
    script = Path(__file__).resolve().parent.parent / "tools" / "make-linux-root.py"
    if not (tar.exists() and tar.stat().st_mtime > script.stat().st_mtime):
        r = subprocess.run([sys.executable, str(script), "--python", "--gui"], capture_output=True, text=True)
        assert r.returncode == 0 and tar.exists(), f"building the root failed:\n{r.stdout}\n{r.stderr}"
    return tar


@test
def wayland_gtk3_window_in_the_guest():
    """The probe's GTK 3 window (tools/wayland-probe.py --as-client gtk3: Python's ctypes and the distribution's GTK 3, from the Linux root with --python
    --gui) in the guest, on the bridge that hakurei-session started by itself because the root has libwayland-client: a window in a frame, its first
    frame on the screen, "Hi" typed into its entry, Alt+F4 ends it. Needs WSL."""
    import shutil
    from case_linux import Inputs, INPUTS
    from case_linux_dyn import skip_reason, fetch_root, root_run, ROOT_PROMPT
    from guitools import START_BUTTON, SHRINE_RED
    reason = skip_reason()
    if reason:
        print(f"SKIP wayland_gtk3_window_in_the_guest: {reason}")
        return
    build_python_gui_root()
    shutil.copy(Path(__file__).resolve().parent.parent / "tools" / "wayland-probe.py", INPUTS / "wayland-probe.py")
    with Inputs() as srv, Qemu(cmdline="text user=root", name="t-wl-gtk3win", net="virtio-net-pci", mem="2G") as vm:
        vm.expect(ROOT_PROMPT, timeout=300)
        fetch_root(vm, srv.port, "linux-root-python-gui.tar")
        out, rc = root_run(vm, "linuxroot /tmp/linux-root-python-gui.tar", timeout=600)
        assert rc == 0, f"linuxroot: {rc} {out}"
        root_run(vm, "rm /tmp/linux-root-python-gui.tar")
        fetch_root(vm, srv.port, "wayland-probe.py")
        mark = len(vm.text())
        root_run(vm, "hakurei-session > /tmp/session.out 2>&1 & true")   # the desktop as init starts it: it starts the bridge, the root has libwayland
        wait_log(vm, r"\[Parsee\] listening on /run/user/0/wayland-0", mark, timeout=60)
        deadline = time.time() + scaled(60)
        while not near(vm.pixel(*START_BUTTON), SHRINE_RED, 60):
            assert time.time() < deadline, "the panel never appeared"
            time.sleep(0.5)
        mark = len(vm.text())
        t0 = time.time()
        root_run(vm, "WAYLAND_DISPLAY=wayland-0 WAYLAND_PROBE_CLIENT_SECONDS=90 python3 /tmp/wayland-probe.py --as-client gtk3 > /tmp/gtk.out 2>&1 & true")
        m = wait_log(vm, r"\[Parsee\] client \d+: window \d+ \"Probe window\", (\d+)x(\d+), with a frame", mark, timeout=180)
        wait_log(vm, r"\[Parsee\] client \d+: the first frame of \"Probe window\"", mark, timeout=60)
        took = time.time() - t0
        time.sleep(scaled(1.5))
        vm.screenshot(Path(__file__).resolve().parent.parent / "build" / "t-wl-gtk3win-window.png")
        vm.type("Hi")
        deadline = time.time() + scaled(20)
        while "ENTRY-TEXT 'Hi'" not in root_run(vm, "cat /tmp/gtk.out")[0]:
            assert time.time() < deadline, "the text never reached the entry: " + root_run(vm, "cat /tmp/gtk.out")[0]
            time.sleep(1)
        vm.screenshot(Path(__file__).resolve().parent.parent / "build" / "t-wl-gtk3win-typed.png")
        cx, cy = FIRST_WINDOW_CONTENT
        w, h = int(m.group(1)), int(m.group(2))
        shot = vm.screen_ppm()
        bg = vm.pixel(cx + w - 6, cy + h - 6, shot)
        assert all(c >= 0xE0 for c in bg), f"GTK's light background at the window's bottom-right corner: {bg}"
        vm.key("f4", alt=True)
        wait_log(vm, r"\[Parsee\] client \d+ \(pid \d+\) left", mark, timeout=30)
        print(f"wayland_gtk3_window_in_the_guest: {w}x{h}, first frame {took:.1f} s after the start; output:\n" + root_run(vm, "cat /tmp/gtk.out")[0])


FAIRYCLIP = "/ScarletDevilMansion/lib/kernel-tests/fairyclip"


@test
def fairies_clipboard_large_and_events():
    """The larger Fairies clipboard (phase W2): 5 000 bytes set through a file come back whole (FM_CLIPBOARD_GET_FILE), the old message carries the
    first 1024; a subscriber hears every change and whether it was its own (FE_CLIPBOARD_CHANGED)."""
    with Qemu(cmdline="text", name="t-fairy-clip", mem="768M") as vm:
        g = Gui(vm)
        g.start_desktop()
        out = g.sh(f"{FAIRYCLIP} setn 5000")
        assert "set 5000 bytes, the server has 5000, the same" in out, out
        out = g.sh(f"{FAIRYCLIP} setn 1048576")
        m = re.search(r"set 1048576 bytes, the server has 1048576, the same \(set and fetched back in (\d+) ms\)", out)
        assert m, out
        print(f"fairies_clipboard_large_and_events: 1 MiB set and fetched back in {m.group(1)} ms")
        out = g.sh(f"{FAIRYCLIP} short | tail -1")
        assert "fairyclip: 1024 bytes" in out, out
        g.sh(f"{FAIRYCLIP} watch 8 > /tmp/watch.out 2>&1 &")
        time.sleep(scaled(1.5))
        g.sh(f"{FAIRYCLIP} set 'hello from the console'")
        time.sleep(scaled(1))
        out = g.sh(f"{FAIRYCLIP} get")
        assert "hello from the console" in out and "fairyclip: 22 bytes" in out, out
        time.sleep(scaled(8))
        out = g.sh("cat /tmp/watch.out")
        assert "fairyclip: watching" in out and "changed, 22 bytes, by another client" in out, out


@test
def wayland_raw_w2_cases():
    """wl_raw's W2 cases on the native bridge: its 16x16 green pointer image; a right click's 120x80 popup (green) at the click, with the keyboard,
    a click in it, closed by a click on the desktop (popup_done); the magenta subsurface and the pointer on it; y copies into the Fairies clipboard
    (fairyclip reads it) and p pastes what fairyclip put there."""
    with Qemu(cmdline="text", name="t-wl-raw-w2", mem="768M") as vm:
        g = Gui(vm)
        g.start_desktop()
        start_bridge(g)
        mark, m = start_raw(g, "--title 'W2 raw' --popup --sub --copy 'copied by wl_raw' --cursor")
        cx, cy = FIRST_WINDOW_CONTENT
        shot = vm.screen_ppm()
        assert near(vm.pixel(cx + 40, cy + 40, shot), (0xFF, 0x00, 0xFF), 30), f"the subsurface's magenta: {vm.pixel(cx + 40, cy + 40, shot)}"
        assert near(vm.pixel(cx + 120, cy + 40, shot), QUAD[0], 24), "the window's own pattern beside the subsurface"
        mark = len(vm.text())
        g.move_to(cx + 200, cy + 150)
        wait_log(vm, r"\[wl_raw\] cursor set", mark)
        time.sleep(scaled(1.0))
        assert near(vm.pixel(cx + 208, cy + 158), (0x00, 0xFF, 0x00), 30), f"the pointer's own image: {vm.pixel(cx + 208, cy + 158)}"
        mark = len(vm.text())
        g.click(cx + 200, cy + 150, button="right")
        wait_log(vm, r"\[wl_raw\] popup configure 201,151 120x80", mark)
        wait_log(vm, r"\[wl_raw\] popup shown", mark)
        wait_log(vm, r"\[wl_raw\] keyboard enter popup", mark)
        wait_log(vm, r"\[Parsee\] client 1: popup \d+ at %d,%d \(201,151 from its parent\), 120x80, with a grab" % (cx + 201, cy + 151), mark)
        time.sleep(scaled(1.0))
        assert near(vm.pixel(cx + 201 + 60, cy + 151 + 50), (0x30, 0xC0, 0x30), 30), "the popup on the screen"
        g.click(cx + 201 + 20, cy + 151 + 20)
        wait_log(vm, r"\[wl_raw\] popup clicked at 20,20 \(button 0x110 down\)", mark)
        mark = len(vm.text())
        g.click(900, 600)                                        # the desktop: fairyd closes the popup
        wait_log(vm, r"\[wl_raw\] popup done", mark)
        wait_log(vm, r"\[Parsee\] client 1: popup \d+ dismissed", mark)
        mark = len(vm.text())
        g.move_to(cx + 40, cy + 40)
        wait_log(vm, r"\[wl_raw\] pointer enter subsurface at \d+,\d+", mark)     # where the path crossed into it
        g.click(cx + 250, cy + 100)                              # the keyboard back to the window
        mark = len(vm.text())
        g.type("y")
        wait_log(vm, r"\[wl_raw\] sent 16 bytes as text/plain;charset=utf-8", mark)
        wait_log(vm, r"\[Parsee\] client 1's selection: 16 bytes of text to the Fairies clipboard", mark)
        out = g.sh(f"{FAIRYCLIP} get")
        assert "copied by wl_raw" in out and "fairyclip: 16 bytes" in out, out
        mark = len(vm.text())
        g.sh(f"{FAIRYCLIP} set 'from the console'")
        wait_log(vm, r"\[Parsee\] the Fairies clipboard changed: 16 bytes offered", mark)
        wait_log(vm, r"\[wl_raw\] selection offered \(text\)", mark)
        g.type("p")
        wait_log(vm, r"\[wl_raw\] pasted 'from the console'", mark)


@test
def wayland_raw_csd_move():
    """A window without a frame (at 0,0) moves itself: a press in its top 24 pixels asks for it (xdg_toplevel.move), fairyd drags it with the
    pointer (FM_BEGIN_MOVE), and it lands 100 pixels right and 80 down."""
    with Qemu(cmdline="text", name="t-wl-csd", mem="768M") as vm:
        g = Gui(vm)
        g.start_desktop()
        start_bridge(g)
        start_raw(g, "--title csd --csd")
        shot = vm.screen_ppm()
        assert near(vm.pixel(0, 0, shot), BORDER, 12) and near(vm.pixel(12, 30, shot), QUAD[0], 24), "the window at (0, 0) first"
        mark = len(vm.text())
        g.move_to(50, 10)
        g.press()
        wait_log(vm, r"\[wl_raw\] move asked", mark)
        time.sleep(scaled(0.6))
        for i in range(1, 7):
            g.move_to(50 + 100 * i // 6, 10 + 80 * i // 6)
        g.release()
        time.sleep(scaled(1.0))
        shot = vm.screen_ppm()
        assert near(vm.pixel(100, 80, shot), BORDER, 12) and near(vm.pixel(112, 110, shot), QUAD[0], 24), \
            f"the window at (100, 80) after the drag: {vm.pixel(100, 80, shot)} {vm.pixel(112, 110, shot)}"
        g.move_to(300, 300)
        mark = len(vm.text())
        g.type("x")
        wait_log(vm, r"\[wl_raw\] key 45 down", mark)          # it still has the keyboard and hears it


def gtk3_guest(vm, srv, scale_note=""):
    """The guest with the Python and GTK 3 root, hakurei-session (which starts the bridge) and the probe's GTK 3 window; returns (mark, w, h)."""
    import shutil
    from case_linux import INPUTS
    from case_linux_dyn import fetch_root, root_run, ROOT_PROMPT
    from guitools import START_BUTTON, SHRINE_RED
    build_python_gui_root()
    shutil.copy(Path(__file__).resolve().parent.parent / "tools" / "wayland-probe.py", INPUTS / "wayland-probe.py")
    vm.expect(ROOT_PROMPT, timeout=300)
    fetch_root(vm, srv.port, "linux-root-python-gui.tar")
    out, rc = root_run(vm, "linuxroot /tmp/linux-root-python-gui.tar", timeout=600)
    assert rc == 0, f"linuxroot: {rc} {out}"
    root_run(vm, "rm /tmp/linux-root-python-gui.tar")
    fetch_root(vm, srv.port, "wayland-probe.py")
    mark = len(vm.text())
    root_run(vm, "hakurei-session > /tmp/session.out 2>&1 & true")
    wait_log(vm, r"\[Parsee\] listening on /run/user/0/wayland-0", mark, timeout=60)
    deadline = time.time() + scaled(60)
    while not near(vm.pixel(*[c * (2 if scale_note else 1) for c in START_BUTTON]), SHRINE_RED, 60):
        assert time.time() < deadline, "the panel never appeared"
        time.sleep(0.5)
    mark = len(vm.text())
    root_run(vm, "sh -c 'WAYLAND_DISPLAY=wayland-0 WAYLAND_PROBE_CLIENT_SECONDS=150 python3 /tmp/wayland-probe.py --as-client gtk3; echo GTKRC=$?' "
                 "> /tmp/gtk.out 2>&1 & true")
    m = wait_log(vm, r"\[Parsee\] client \d+: window \d+ \"Probe window\", (\d+)x(\d+), with a frame", mark, timeout=180)
    wait_log(vm, r"\[Parsee\] client \d+: the first frame of \"Probe window\"", mark, timeout=60)
    time.sleep(scaled(2))
    return mark, int(m.group(1)), int(m.group(2))


@test
def wayland_gtk3_window():
    """Row W2's test, GTK 3 from the Linux root in the guest: Fairies' frame and the label's pixels; typed text arrives; Ctrl+C puts the text on the
    Fairies clipboard (fairyclip reads it) and a text the console put there pastes into GTK; a right click opens the menu at the click as a popup and
    a click elsewhere closes it; the close button ends the program with status 0. Needs WSL."""
    from case_linux import Inputs
    from case_linux_dyn import skip_reason, root_run
    reason = skip_reason()
    if reason:
        print(f"SKIP wayland_gtk3_window: {reason}")
        return
    with Inputs() as srv, Qemu(cmdline="text user=root", name="t-wl-gtk3w2", net="virtio-net-pci", mem="2G") as vm:
        mark, w, h = gtk3_guest(vm, srv)
        g = Gui(vm)
        cx, cy = FIRST_WINDOW_CONTENT
        shot = vm.screen_ppm()
        title = vm.pixel(cx + 60, cy - 14, shot)
        assert title[0] > 120 and title[1] < 110, f"HakureiDE's red title bar above the content: {title}"
        dark = sum(1 for x in range(cx + 100, cx + 260) for y in range(cy + 2, cy + 20) if sum(vm.pixel(x, y, shot)) < 300)
        assert dark > 30, f"the label's dark text in its row: {dark} dark pixels"
        vm.type("Hi")
        deadline = time.time() + scaled(20)
        while "ENTRY-TEXT 'Hi'" not in root_run(vm, "cat /tmp/gtk.out")[0]:
            assert time.time() < deadline, "the text never reached the entry"
            time.sleep(1)
        m2 = len(vm.text())
        vm.key("a", ctrl=True)
        time.sleep(0.3)
        vm.key("c", ctrl=True)
        wait_log(vm, r"\[Parsee\] client \d+'s selection: 2 bytes of text to the Fairies clipboard", m2)
        out, rc = root_run(vm, f"{FAIRYCLIP} get")
        assert "Hi" in out and "fairyclip: 2 bytes" in out, f"Ctrl+C in GTK: {out}"
        m2 = len(vm.text())
        root_run(vm, f"{FAIRYCLIP} set 'from the terminal'")
        wait_log(vm, r"\[Parsee\] the Fairies clipboard changed: 17 bytes offered", m2)
        vm.key("a", ctrl=True)
        time.sleep(0.3)
        vm.key("v", ctrl=True)
        deadline = time.time() + scaled(20)
        while "ENTRY-TEXT 'from the terminal'" not in root_run(vm, "cat /tmp/gtk.out")[0]:
            assert time.time() < deadline, "the native text never reached the entry: " + root_run(vm, "cat /tmp/gtk.out")[0]
            time.sleep(1)
        m2 = len(vm.text())
        g.click(cx + 100, cy + 40, button="right")
        pm = wait_log(vm, r"\[Parsee\] client \d+: popup \d+ at (\d+),(\d+) \((-?\d+),(-?\d+) from its parent\), (\d+)x(\d+), with a grab", m2, timeout=30)
        px, py = int(pm.group(1)), int(pm.group(2))
        assert abs(px - (cx + 100)) <= 4 and abs(py - (cy + 40)) <= 4, f"the menu at the click ({cx + 100},{cy + 40}): {pm.group(0)}"
        time.sleep(scaled(1.5))
        vm.screenshot(Path(__file__).resolve().parent.parent / "build" / "t-wl-gtk3w2-menu.png")
        menu = vm.pixel(px + int(pm.group(5)) // 2, py + int(pm.group(6)) - 8)
        assert sum(menu) > 600, f"the menu's light background on the screen: {menu}"
        m2 = len(vm.text())
        g.click(900, 600)
        wait_log(vm, r"\[Parsee\] client \d+: popup \d+ dismissed", m2)
        m2 = len(vm.text())
        ox, oy, ow = cx - 4, cy - 26, w + 8
        g.click(ox + ow - 18, oy + 15)
        wait_log(vm, r"\[Parsee\] client \d+ \(pid \d+\) left", m2, timeout=30)
        deadline = time.time() + scaled(20)
        while "GTKRC=" not in root_run(vm, "cat /tmp/gtk.out")[0]:
            assert time.time() < deadline, "the program did not end"
            time.sleep(1)
        out = root_run(vm, "cat /tmp/gtk.out")[0]
        assert "GTKRC=0" in out, f"the close button ends it with status 0: {out}"
        print(f"wayland_gtk3_window: {w}x{h}, menu {pm.group(5)}x{pm.group(6)} at {px},{py}")


@test
def wayland_gtk3_window_scale2():
    """GTK 3 at ui.scale=2 (2048x1536): the window is FW_HIDPI and its buffers are twice the size (720x320 for 360x160), drawn pixel for pixel.
    Needs WSL."""
    from case_linux import Inputs
    from case_linux_dyn import skip_reason
    reason = skip_reason()
    if reason:
        print(f"SKIP wayland_gtk3_window_scale2: {reason}")
        return
    with Inputs() as srv, Qemu(cmdline="text user=root ui.scale=2", name="t-wl-gtk3s2", net="virtio-net-pci", mem="2G", video="2048x1536") as vm:
        mark, w, h = gtk3_guest(vm, srv, scale_note="2")
        text = vm.text()[mark:]
        assert re.search(r"\[Parsee\] client \d+: window \d+ \"Probe window\", 360x160, with a frame, hi-dpi", text), text[-3000:]
        assert re.search(r"\[Parsee\] client \d+: the first frame of \"Probe window\": buffer 720x320 at scale 2, window geometry 0,0 360x160", text), \
            text[-3000:]
        vm.screenshot(Path(__file__).resolve().parent.parent / "build" / "t-wl-gtk3s2-window.png")
        cx, cy = FIRST_WINDOW_CONTENT
        shot = vm.screen_ppm()
        dark = sum(1 for x in range(2 * (cx + 100), 2 * (cx + 260), 2) for y in range(2 * (cy + 2), 2 * (cy + 20)) if sum(vm.pixel(x, y, shot)) < 300)
        assert dark > 60, f"the label's text at twice the size: {dark} dark pixels"


FAIRYTRICK = "/ScarletDevilMansion/lib/kernel-tests/fairytrick"


def root_fairyd_with_greeter(vm, plant):
    """A text boot as root: `plant` run as reimu first (what a resident left in /tmp), then the login screen's session (`hakurei-session --greeter`:
    root's fairyd and the greeter), and the login card on the screen. Returns /etc/shadow's listing and checksum from before, and the log mark."""
    from case_linux_dyn import root_run, ROOT_PROMPT
    from case_login import CARD_STRIPE
    vm.expect(ROOT_PROMPT, timeout=300)
    before = root_run(vm, "ls -l /etc/shadow; md5sum /etc/shadow")[0]
    assert "/etc/shadow" in before and "-rw-------" in before, before
    if plant:
        out, rc = root_run(vm, f"su reimu -c '{plant}'")
        assert rc == 0, f"planting: {out}"
    mark = len(vm.text())
    root_run(vm, "hakurei-session --greeter > /tmp/greeter.out 2>&1 & true")
    deadline = time.time() + scaled(60)
    while not near(vm.pixel(*CARD_STRIPE[:2]), CARD_STRIPE[2], 50):
        assert time.time() < deadline, "the login card never appeared: " + vm.text()[mark:][-2000:]
        time.sleep(0.5)
    return before, mark


@test
def fairies_root_server_refuses_tricks():
    """The login screen's fairyd runs as root. A resident made /tmp/fairy a link to /etc first: it is moved aside and root's own sticky directory made.
    The resident's tricks end at the door (a root fairyd serves root only); the same tricks from a root client (a link in /tmp/fairy to /etc/shadow
    offered as a window buffer, a cursor image and a clipboard file, and the same through a directory name that leads to /etc) are each refused.
    /etc/shadow keeps its owner, mode and contents."""
    from case_linux_dyn import root_run
    with Qemu(cmdline="text user=root", name="t-fairy-root", mem="768M") as vm:
        before, mark = root_fairyd_with_greeter(vm, "ln -s /etc /tmp/fairy")
        wait_log(vm, r"\[fairyd\] /tmp/fairy was a link of user 1000: moved aside to /tmp/fairy\.moved-\d+", mark)
        out = root_run(vm, "ls -ld /tmp/fairy; ls -ld /tmp/fairy.moved-*")[0]
        lines = out.splitlines()
        assert any(l.startswith("drwxrwxrwt") and " root " in l and l.rstrip().endswith("/tmp/fairy") for l in lines), out
        assert any(l.startswith("l") and " reimu " in l and "fairy.moved-" in l and l.rstrip().endswith("-> /etc") for l in lines), out
        out = root_run(vm, f"su reimu -c '{FAIRYTRICK} /etc/shadow'")[0]
        assert "door     refused: the server closed the connection" in out, out
        wait_log(vm, r"\[fairyd\] refused a client of user 1000 \(pid \d+\): this server runs as root and serves root only", mark)
        out, rc = root_run(vm, "su reimu -c 'umask 022; echo reimus-own-words > /tmp/fairy/reimu-1.buf; truncate -s 4096 /tmp/fairy/reimu-1.buf'")
        assert rc == 0, out
        out = root_run(vm, f"{FAIRYTRICK} /etc/shadow /tmp/fairy/reimu-1.buf")[0]
        for trick in ("buffer", "cursor", "clip", "subdir-buffer", "subdir-cursor", "subdir-clip", "foreign-buffer", "foreign-cursor", "foreign-clip",
                      "foreign"):
            assert re.search(rf"fairytrick: {trick}\s+refused", out), f"{trick}: {out}"
        assert "ACCEPTED" not in out and "0 accepted" in out, out
        after = root_run(vm, "ls -l /etc/shadow; md5sum /etc/shadow")[0]
        assert after == before, f"/etc/shadow changed:\n{before}\n{after}"


@test
def fairies_root_server_writes_no_link_in_tmp():
    """Root's fairyd writes files of its own in /tmp: /tmp/fairyd.stat every two seconds and the default screenshot /tmp/screenshot.ppm. A resident
    left links there to /etc/shadow first (and at the old temporary name, screenshot.ppm.part): fairyd writes new files of its own and renames them
    over the links, never through them; /etc/shadow is untouched."""
    from case_linux_dyn import root_run
    with Qemu(cmdline="text user=root", name="t-fairy-root-tmp", mem="768M") as vm:
        before, mark = root_fairyd_with_greeter(vm, "ln -s /etc/shadow /tmp/fairyd.stat; ln -s /etc/shadow /tmp/screenshot.ppm; "
                                                    "ln -s /etc/shadow /tmp/screenshot.ppm.part")
        g = Gui(vm)
        for x, y in ((300, 300), (600, 420), (320, 310)):           # frames, so the statistics are written (every two seconds)
            g.move_to(x, y)
            time.sleep(2.5)
        out = root_run(vm, f"{FAIRYTRICK} --screenshot; ls -l /tmp/fairyd.stat /tmp/screenshot.ppm; head -c 60 /tmp/fairyd.stat; echo")[0]
        assert re.search(r"screenshot /tmp/screenshot\.ppm is a regular file of user 0, mode 600, \d+ bytes", out), out
        lines = out.splitlines()
        for name in ("/tmp/fairyd.stat", "/tmp/screenshot.ppm"):
            assert any(l.startswith("-rw") and " root " in l and l.rstrip().endswith(name) for l in lines), f"{name} is not root's own file: {out}"
        assert "screen " in out, f"no statistics in /tmp/fairyd.stat: {out}"
        after = root_run(vm, "ls -l /etc/shadow; md5sum /etc/shadow")[0]
        assert after == before, f"/etc/shadow changed:\n{before}\n{after}"


@test
def fairies_root_server_moves_a_residents_directory_aside():
    """A resident made /tmp/fairy a directory of theirs, with links in it to /etc/shadow (one at the socket's name): root's fairyd moves it aside
    whole (nothing in it is followed or deleted), makes its own, and the greeter works; /etc/shadow is untouched."""
    from case_linux_dyn import root_run
    with Qemu(cmdline="text user=root", name="t-fairy-root-dir", mem="768M") as vm:
        before, mark = root_fairyd_with_greeter(vm, "mkdir /tmp/fairy; chmod 777 /tmp/fairy; ln -s /etc/shadow /tmp/fairy/fairyd.sock; "
                                                    "ln -s /etc/shadow /tmp/fairy/1-0.buf")
        wait_log(vm, r"\[fairyd\] /tmp/fairy was a directory of user 1000: moved aside to /tmp/fairy\.moved-\d+", mark)
        out = root_run(vm, "ls -ld /tmp/fairy; ls -l /tmp/fairy.moved-*/")[0]
        assert any(l.startswith("drwxrwxrwt") and " root " in l for l in out.splitlines()), out
        assert "fairyd.sock -> /etc/shadow" in out and "1-0.buf -> /etc/shadow" in out, f"the resident's links stay where they were: {out}"
        after = root_run(vm, "ls -l /etc/shadow; md5sum /etc/shadow")[0]
        assert after == before, f"/etc/shadow changed:\n{before}\n{after}"
