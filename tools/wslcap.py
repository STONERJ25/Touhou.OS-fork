#!/usr/bin/env python3
"""Heavy work in WSL, kept from filling it (2026-11-30).

WSL on this PC is shared with other sessions of the owner: one keeps its only connection to a compute cluster in it, and every WSL restart costs the owner a
new two-factor login. On the night of 2026-11-29 another project's runaway process tree filled WSL's memory three times, every wsl.exe call hung, and the
restarts that followed cut that connection each time. So every heavy job the TouhouOS tools start in WSL goes through here:

  * it runs in a systemd scope of its own with a cap on tasks and memory (systemd-run --user --scope -p TasksMax=512 -p MemoryMax=8G): a runaway of ours
    fails by itself (a fork past the cap fails, memory past it is reclaimed or the scope ends) instead of taking WSL down for everybody;
  * at most two at a time across every checkout and worktree of this repository, through two lock files next to the QEMU slots (build/qemu-slots/ in the
    main checkout), each taken over only when its holder's process is gone (not by its age: after the PC slept a live holder's file is hours old); a child
    of a holder does not lock again. The first slot (wsl-heavy.lock) is the one there always was. **The second (wsl-heavy-2.lock) is taken only while the
    first is busy and WSL has at least 10 GB available at that moment**, asked again with the slot in hand: the condition the session with the cluster
    connection set when it agreed to two jobs at once (2026-11-30; its ssh master lives in WSL and dies when WSL reaches its 20 GB limit, which ShrineC's
    capped runs share). A copy of this file from before that knows only the first slot and keeps working. TOUHOU_WSLCAP_SLOTS=1 goes back to one slot;
  * only while WSL has at least 4 GB available: it waits until it has (and says so), and gives up after half an hour of waiting (the hours a PC sleeps
    do not count: on 2026-11-30 they made two waiting tests fail);
  * never by restarting WSL: when WSL does not answer, the job stops with that message. Tell the owner; do not run `wsl --shutdown`.

  python tools/wslcap.py [--light] [--distro NAME] [--user USER] -- CMD ARGS...     CMD inside WSL that way (--light: the cap only, no lock and no wait)
  python tools/wslcap.py --status                                                   whether systemd scopes work, the slots' holders, WSL's available memory

Library (tools/ is on the path of the tests): wsl_argv(argv) is the command line, run(argv, **kw) and call(argv, **kw) are subprocess.run and subprocess.call
through the lock (light=True: without it), heavy() is the lock as a context manager. TOUHOU_WSLCAP=off: plain `wsl.exe -e CMD`, no cap, no lock.
"""
import argparse
import os
import shutil
import subprocess
import sys
import threading
import time
from contextlib import contextmanager
from pathlib import Path

TASKS_MAX = 512
MEMORY_MAX = "8G"
NEED_AVAILABLE_MB = 4000
SECOND_SLOT_MB = 10240                      # the second slot only with this much available when it is taken (the cluster session's condition, 2026-11-30)
SLOTS = 1 if os.environ.get("TOUHOU_WSLCAP_SLOTS", "").strip() == "1" else 2
WAIT_LIMIT_S = 1800
HELD_ENV = "TOUHOU_WSLCAP_HELD"
DISTRO = os.environ.get("TOUHOU_WSL_DISTRO", "Ubuntu")
_scope_ok = {}
_depth = 0


def enabled():
    return os.name == "nt" and os.environ.get("TOUHOU_WSLCAP", "").lower() != "off"


def wsl_exe():
    return shutil.which("wsl.exe") or shutil.which("wsl") or "wsl.exe"


def _probe(argv, timeout, user=None):
    try:
        return subprocess.run([wsl_exe(), "-d", DISTRO, *(["-u", user] if user else []), "-e", *argv], capture_output=True, text=True, timeout=timeout)
    except subprocess.TimeoutExpired:
        raise RuntimeError(f"WSL did not answer within {timeout} s: it may be stuck. Tell the owner; do not restart WSL (wsl --shutdown cuts other sessions' connections).")


def _scope_words(user):
    return ["systemd-run"] + ([] if user == "root" else ["--user"]) + ["--scope", "--quiet"]


def scope_ok(user=None):
    """Can this WSL run a command of this user in a systemd scope (a user scope; root's in the system manager)? Asked once per process and user."""
    if user not in _scope_ok:
        r = _probe(_scope_words(user) + ["-p", "TasksMax=8", "true"], 60, user)
        _scope_ok[user] = r.returncode == 0
        if not _scope_ok[user]:
            print(f"wslcap: a systemd scope does not work in this WSL for {user or 'the default user'} ({(r.stderr or r.stdout).strip()[:200]}): "
                  "jobs run without the cap", file=sys.stderr)
    return _scope_ok[user]


def wsl_argv(argv, distro=None, user=None, cap=True):
    """The wsl.exe command line that runs argv in WSL, inside a capped scope when that works (root gets a system scope: it has no user manager)."""
    a = [wsl_exe(), "-d", distro or DISTRO]
    if user:
        a += ["-u", user]
    a.append("-e")
    if cap and enabled() and scope_ok(user):
        a += _scope_words(user) + ["-p", f"TasksMax={TASKS_MAX}", "-p", f"MemoryMax={MEMORY_MAX}", "--"]
    return a + [str(x) for x in argv]


def slots_dir():
    here = Path(__file__).resolve().parent
    try:
        common = subprocess.run(["git", "rev-parse", "--git-common-dir"], capture_output=True, text=True, cwd=here).stdout.strip()
        base = (here / common).resolve().parent if common else here.parent
    except OSError:
        base = here.parent
    d = base / "build" / "qemu-slots"
    d.mkdir(parents=True, exist_ok=True)
    return d


def available_mb():
    r = _probe(["awk", "/MemAvailable/ {print int($2 / 1024)}", "/proc/meminfo"], 60)
    try:
        return int(r.stdout.strip())
    except ValueError:
        raise RuntimeError(f"wslcap: cannot read WSL's available memory: {(r.stderr or r.stdout).strip()[:200]}")


def _say(*a):
    print(time.strftime("%H:%M:%S"), "wslcap:", *a, file=sys.stderr, flush=True)


def _alive(pid):
    """Is the process with this pid still running? (Windows: OpenProcess and its exit code; elsewhere: signal 0.) Unknown counts as alive."""
    try:
        pid = int(pid)
    except (TypeError, ValueError):
        return False
    if os.name == "nt":
        import ctypes
        from ctypes import wintypes
        k32 = ctypes.WinDLL("kernel32", use_last_error=True)
        k32.OpenProcess.argtypes = [wintypes.DWORD, wintypes.BOOL, wintypes.DWORD]
        k32.OpenProcess.restype = wintypes.HANDLE
        k32.GetExitCodeProcess.argtypes = [wintypes.HANDLE, ctypes.POINTER(wintypes.DWORD)]
        k32.CloseHandle.argtypes = [wintypes.HANDLE]
        h = k32.OpenProcess(0x1000, False, pid)                     # PROCESS_QUERY_LIMITED_INFORMATION
        if not h:
            return ctypes.get_last_error() == 5                     # access denied: it exists
        try:
            code = wintypes.DWORD()
            return not k32.GetExitCodeProcess(h, ctypes.byref(code)) or code.value == 259      # STILL_ACTIVE
        finally:
            k32.CloseHandle(h)
    try:
        os.kill(pid, 0)
        return True
    except ProcessLookupError:
        return False
    except OSError:
        return True


def _stale(lock):
    """A lock whose holder is gone. Not its age alone: after the PC slept, a live holder's file is hours old until its next refresh (2026-11-30)."""
    try:
        pid = lock.read_text().split()[0]
    except (OSError, IndexError):
        return lock.exists() and time.time() - lock.stat().st_mtime > 90
    return not _alive(pid)


def slot_locks():
    """The lock files of the heavy-job slots: the first one always, the second unless TOUHOU_WSLCAP_SLOTS=1."""
    d = slots_dir()
    return [d / "wsl-heavy.lock", d / "wsl-heavy-2.lock"][:SLOTS]


def _take(lock, label):
    """Takes a slot's lock file if it is free or its holder is gone; True when it is this process's now."""
    try:
        if lock.exists() and _stale(lock):
            lock.unlink()                                           # a holder that died
        fd = os.open(lock, os.O_CREAT | os.O_EXCL | os.O_WRONLY)
    except OSError:                                                 # FileExistsError: somebody holds it (or took it a moment ago)
        return False
    try:
        os.write(fd, f"{os.getpid()} {time.strftime('%H:%M:%S')} {label}\n".encode())
    finally:
        os.close(fd)
    return True


def _drop(lock):
    try:
        lock.unlink()
    except OSError:
        pass


def _holder(lock):
    try:
        return lock.read_text().strip() if lock.exists() else "free"
    except OSError:
        return "?"


@contextmanager
def heavy(label=None):
    """Holds a heavy-WSL-job slot and waits for WSL's memory; a no-op outside Windows, with TOUHOU_WSLCAP=off, or inside a holder."""
    global _depth
    if not enabled() or os.environ.get(HELD_ENV) or _depth:
        _depth += 1
        try:
            yield
        finally:
            _depth -= 1
        return
    label = label or " ".join(sys.argv)[:120]
    locks = slot_locks()
    lock = None
    waited, said, asked = 0, -60, -15                               # seconds this process spent waiting: a PC that sleeps does not count as waiting (2026-11-30)
    while lock is None:
        if _take(locks[0], label):
            lock = locks[0]
            break
        if len(locks) > 1 and waited - asked >= 15:                 # the first slot is busy: the second, if WSL has the room for it right now
            asked = waited
            try:
                room = available_mb()
            except RuntimeError:
                room = 0
            if room >= SECOND_SLOT_MB and _take(locks[1], label):
                try:
                    room = available_mb()                           # "at that moment": asked again with the slot in hand
                except RuntimeError:
                    _drop(locks[1])
                    raise
                if room >= SECOND_SLOT_MB:
                    lock = locks[1]
                    break
                _drop(locks[1])
        if waited > WAIT_LIMIT_S:
            raise RuntimeError(f"wslcap: the heavy WSL slots have been busy for {WAIT_LIMIT_S} s ({', '.join(str(p) for p in locks)})")
        if waited - said >= 60:
            note = "" if len(locks) < 2 else f"; second slot: {_holder(locks[1])} (taken only with {SECOND_SLOT_MB} MB available)"
            _say(f"waiting for the heavy WSL job of {_holder(locks[0])}{note}")
            said = waited
        time.sleep(3)
        waited += 3
    stop = threading.Event()

    def refresh():
        while not stop.wait(15):
            try:
                os.utime(lock)
            except OSError:
                pass
    threading.Thread(target=refresh, daemon=True).start()
    old = os.environ.get(HELD_ENV)
    os.environ[HELD_ENV] = str(os.getpid())
    _depth += 1
    try:
        waited, said = 0, -60
        while (mb := available_mb()) < NEED_AVAILABLE_MB:
            if waited > WAIT_LIMIT_S:
                raise RuntimeError(f"wslcap: WSL has had less than {NEED_AVAILABLE_MB} MB available for {WAIT_LIMIT_S} s (now {mb} MB): not starting")
            if waited - said >= 60:
                _say(f"WSL has {mb} MB available, waiting for {NEED_AVAILABLE_MB}")
                said = waited
            time.sleep(15)
            waited += 15
        yield
    finally:
        _depth -= 1
        if old is None:
            os.environ.pop(HELD_ENV, None)
        else:
            os.environ[HELD_ENV] = old
        stop.set()
        _drop(lock)


def run(argv, distro=None, user=None, light=False, **kw):
    """subprocess.run of argv inside WSL: capped, and (unless light) through the lock."""
    if light:
        return subprocess.run(wsl_argv(argv, distro, user), **kw)
    with heavy():
        return subprocess.run(wsl_argv(argv, distro, user), **kw)


def call(argv, distro=None, user=None, light=False, **kw):
    if light:
        return subprocess.call(wsl_argv(argv, distro, user), **kw)
    with heavy():
        return subprocess.call(wsl_argv(argv, distro, user), **kw)


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--light", action="store_true", help="the cap only: no lock, no waiting for memory")
    ap.add_argument("--distro")
    ap.add_argument("--user")
    ap.add_argument("--status", action="store_true")
    ap.add_argument("cmd", nargs=argparse.REMAINDER)
    a = ap.parse_args(argv)
    try:
        if a.status:
            print("systemd scopes:", "yes" if scope_ok() else "no")
            for i, lock in enumerate(slot_locks()):
                print(f"slot {i + 1}:", _holder(lock) + ("" if i == 0 else f"  (taken only with {SECOND_SLOT_MB} MB available)"))
            print("available:", available_mb(), "MB")
            return 0
        cmd = a.cmd[1:] if a.cmd[:1] == ["--"] else a.cmd
        if not cmd:
            ap.error("no command")
        if os.name != "nt":
            return subprocess.call(cmd)
        return call(cmd, a.distro, a.user, light=a.light)
    except RuntimeError as e:
        print(e, file=sys.stderr)
        return 75


if __name__ == "__main__":
    sys.exit(main())
