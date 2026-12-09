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
       ("noread", r"disconnected")]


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
        cx, cy = cascade_content(7)                              # seven of the bad ones had a window first
        ok, got = quadrants_at(vm.screen_ppm(), vm, cx, cy, 320, 200, QUAD)
        assert ok and bridge_alive(g), f"the bridge after eight bad clients: {got}"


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
