"""Phase W0 of docs/WAYLAND.md: what the Wayland bridge will stand on.

* Native descriptor passing, poll and ppoll (`wayland_native_fd_passing`): user/test/fdpass.c, a native program, passes open files over AF_UNIX sockets with
  sendmsg and recvmsg (SCM_RIGHTS, MSG_CMSG_CLOEXEC, MSG_CTRUNC, SCM_CREDENTIALS), maps a passed tmpfs file MAP_SHARED in two processes, polls 200 descriptors
  and uses ppoll's time limit and signal mask.
* The session's run-time directory (`wayland_session_runtime_dir`, `wayland_text_login_runtime_dir`, `wayland_desktop_session_environment`): /run/user/UID,
  mode 0700 and the user's, made when a session begins and gone when it ends, and XDG_RUNTIME_DIR, XDG_SESSION_TYPE and WAYLAND_DISPLAY in the session.
* A GTK program of the distribution (`wayland_gtk3_asks_for_a_display`): the GUI Linux root (tools/make-linux-root.py --gui, from the Ubuntu in WSL) unpacked
  by linuxroot; gtk-query-settings fails as on a real Linux when there is no compositor ("cannot open display:", status 1), and when a socket is there its first
  message is wl_display.get_registry (object 1, opcode 1, 12 bytes), as a real Linux sends it. Needs WSL; without it the test says SKIP.

    python tools/qemu-slot.py --slots 3 -- python tests/run_all.py wayland_
"""
import subprocess
import sys
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import test_shell
from harness import test, Qemu, scaled
from case_linux import Inputs, INPUTS
from case_linux_dyn import skip_reason, fetch_root, root_run, ROOT_PROMPT

TOOLS = Path(__file__).resolve().parent.parent / "tools"
FDPASS = "/ScarletDevilMansion/lib/kernel-tests/fdpass"
REIMU = r"reimu@gensokyo \S+ \$ "
MARISA = r"marisa@gensokyo \S+ \$ "


@test
def wayland_native_fd_passing():
    """sendmsg/recvmsg with descriptors, poll over 200 descriptors and ppoll, from a native program (user/test/fdpass.c)."""
    with Qemu(cmdline="text", name="t-wl-fdpass") as vm:
        vm.expect(REIMU, timeout=90)
        out, rc = test_shell.run(vm, FDPASS, timeout=120)
        assert rc == 0 and "fdpass: all" in out and "FAIL" not in out, f"fdpass: {rc}\n{out}"


@test
def wayland_session_runtime_dir():
    """The console session of reimu: /run/user/1000 (0700, reimu's), XDG_RUNTIME_DIR and XDG_SESSION_TYPE=tty without WAYLAND_DISPLAY; gone when the session ends
    (a file left in it does not survive into the next session)."""
    with Qemu(cmdline="text", name="t-wl-rundir") as vm:
        vm.expect(REIMU, timeout=90)
        out, _ = test_shell.run(vm, 'echo "[$XDG_RUNTIME_DIR|$XDG_SESSION_TYPE|$WAYLAND_DISPLAY]"')
        assert "[/run/user/1000|tty|]" in out, f"the session's variables: {out!r}"
        out, rc = test_shell.run(vm, "ls -ld /run/user/1000 /run/user")
        lines = {l.split()[-1]: l for l in out.strip().splitlines() if l.strip()}
        assert rc == 0 and lines.get("/run/user/1000", "").startswith("drwx------") and "reimu" in lines["/run/user/1000"], f"/run/user/1000: {out!r}"
        assert lines.get("/run/user", "").startswith("drwxr-xr-x") and "root" in lines["/run/user"], f"/run/user: {out!r}"
        out, rc = test_shell.run(vm, "touch /run/user/1000/left-behind && ls /run/user/1000")
        assert rc == 0 and "left-behind" in out, out
        vm.send("exit\n")
        vm.expect(r"reimu left the shrine", timeout=30)
        vm.expect(REIMU, timeout=60)                                    # init opens the next session at once
        time.sleep(1)
        out, rc = test_shell.run(vm, "ls -A /run/user/1000; ls -ld /run/user/1000")
        assert "left-behind" not in out and "drwx------" in out, f"the directory of the ended session should be gone and a fresh one made: {out!r}"
        assert "stays: a process of that user" not in vm.text(), "init kept /run/user/1000"


@test
def wayland_text_login_runtime_dir():
    """The text door (login): marisa's /run/user/1001 and XDG_RUNTIME_DIR; after she leaves, init sweeps it away."""
    with Qemu(cmdline="text login", name="t-wl-login") as vm:
        for round_ in (1, 2):
            vm.expect(r"gensokyo login: ", timeout=90)
            vm.send("marisa\n")
            vm.expect(r"Password: ", timeout=40)
            vm.send("\n")
            vm.expect(MARISA, timeout=30)
            out, _ = test_shell.run(vm, 'echo "[$XDG_RUNTIME_DIR|$XDG_SESSION_TYPE]"; ls -A /run/user/1001; ls -ld /run/user/1001', prompt=MARISA)
            assert "[/run/user/1001|tty]" in out and "drwx------" in out and "marisa" in out, f"round {round_}: {out!r}"
            if round_ == 1:
                test_shell.run(vm, "touch /run/user/1001/left-behind", prompt=MARISA)
            else:
                assert "left-behind" not in out, f"the first session's directory survived the logout: {out!r}"
            vm.send("exit\n")


@test
def wayland_desktop_session_environment():
    """The desktop session: a terminal opened with Ctrl+Alt+T has XDG_SESSION_TYPE=wayland, WAYLAND_DISPLAY=wayland-0 and XDG_RUNTIME_DIR=/run/user/1000 (0700);
    it reports them on the serial console through logger."""
    with Qemu(cmdline="", name="t-wl-desktop", mem="768M") as vm:
        vm.expect(r"opening the desktop for reimu", timeout=90)
        time.sleep(scaled(7))
        vm.key("t", ctrl=True, alt=True)
        time.sleep(scaled(4))
        vm.type("logger W0ENV $XDG_SESSION_TYPE $WAYLAND_DISPLAY $XDG_RUNTIME_DIR $(ls -ld $XDG_RUNTIME_DIR)\n")
        m = vm.expect(r"W0ENV (\S+) (\S+) (\S+) (\S+)", timeout=40)
        assert m.groups()[:3] == ("wayland", "wayland-0", "/run/user/1000") and m.group(4).startswith("drwx------"), f"the desktop's variables: {m.group(0)!r}"


def build_gui_root():
    """build/linux-inputs/linux-root-gui.tar from the Ubuntu in WSL (tools/make-linux-root.py --gui), unless it is newer than the script."""
    tar = INPUTS / "linux-root-gui.tar"
    script = TOOLS / "make-linux-root.py"
    if tar.exists() and tar.stat().st_mtime > script.stat().st_mtime:
        return tar
    r = subprocess.run([sys.executable, str(script), "--gui"], capture_output=True, text=True)
    assert r.returncode == 0 and tar.exists(), f"building the GUI root failed:\n{r.stdout}\n{r.stderr}"
    return tar


@test
def wayland_gtk3_asks_for_a_display():
    """GTK 3 from the distribution (the GUI root): with no compositor it says "cannot open display:" and ends with status 1, as on a real Linux; with a socket
    at $XDG_RUNTIME_DIR/wayland-0 its first message is wl_display.get_registry, and when the socket closes it gives up the same way."""
    reason = skip_reason()
    if reason:
        print(f"SKIP wayland_gtk3_asks_for_a_display: {reason}")
        return
    build_gui_root()
    with Inputs() as srv, Qemu(cmdline="text user=root", name="t-wl-gtk", net="virtio-net-pci", mem="1G") as vm:
        vm.expect(ROOT_PROMPT, timeout=300)
        fetch_root(vm, srv.port, "linux-root-gui.tar")
        out, rc = root_run(vm, "linuxroot /tmp/linux-root-gui.tar", timeout=300)
        assert rc == 0, f"linuxroot: {rc} {out}"
        root_run(vm, "rm /tmp/linux-root-gui.tar")
        out, rc = root_run(vm, 'echo "[$XDG_RUNTIME_DIR]"; ls -ld /run/user/0')
        assert "[/run/user/0]" in out and "drwx------" in out, f"root's session: {out!r}"
        t0 = time.time()
        out, rc = root_run(vm, "WAYLAND_DISPLAY=wayland-0 gtk-query-settings", timeout=180)
        took = time.time() - t0
        assert rc == 1 and "cannot open display" in out and "Segmentation" not in out, f"no compositor: {rc} {out!r}"
        root_run(vm, f"{FDPASS} listen /run/user/0/wayland-0 > /tmp/listen.log 2>&1 & true")      # (the harness appends "; echo ...": "& ;" would not parse)
        deadline = time.time() + scaled(30)
        while "listening" not in root_run(vm, "cat /tmp/listen.log")[0]:
            assert time.time() < deadline, "the listener did not start"
            time.sleep(1)
        out, rc = root_run(vm, "WAYLAND_DISPLAY=wayland-0 gtk-query-settings", timeout=180)
        assert rc == 1 and "cannot open display" in out, f"a socket that closes: {rc} {out!r}"
        log, _ = root_run(vm, "cat /tmp/listen.log")
        assert "its first message: object 1, opcode 1, size 12 (wl_display.get_registry)" in log, f"what GTK sent: {log!r}"
        print(f"wayland_gtk3_asks_for_a_display: gtk-query-settings without a compositor took {took:.1f} s")
