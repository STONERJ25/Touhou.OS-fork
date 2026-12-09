#!/usr/bin/env python3
"""Runs the checks of the Linux personality, the Linux root and the machine's own state on a real TouhouOS machine over ssh, and writes a report.

  python tools/dell-check.py --host ADDRESS --fingerprint SHA256:...            all stages
  python tools/dell-check.py --host 127.0.0.1 --port 2222 --trust-first-use      a QEMU guest with sshd (its host key changes at every start)
  python tools/dell-check.py --host H --fingerprint F --only state,free,static   some stages (state free static root scripts dynamic volume)
  python tools/dell-check.py --list                                              what would run, nothing else
  python tools/dell-check.py --remote                                            from far away, through the jump host of ~/.touhou-os/remote.json (docs/REMOTE_UPDATE.md)
  python tools/remote-update.py check --off-after                                the same, after waking the machine, and switch it off at the end

It is the real-machine twin of tests/case_linux*.py: the same programs, the same arguments, the same stored outputs of a real Linux (tests/linux/golden), but the machine is
reached over ssh as `marisa` (docs/SSH.md, the dev key, sudo) and the outputs come back through a pipe, which is exactly how tools/linux-oracle.py captured them. The programs come
from build/linux-inputs (python tools/make-linux-root.py and `wsl.exe -e python3 tools/linux-oracle.py --inputs` make them); the machine must be running a build that has the
Linux personality. The stages, in the order of rising risk:

  state     read-only: uname, /proc/cmdline, update status, watchdog, fatcheck, usbstorage, DHCP, memory, the whole kernel log (kept in the report)
  free      the freestanding programs of the initrd (user/linuxtest): hello, exit statuses, args, a probe of fifty-odd calls
  static    the statically linked glibc programs (files, directories, signals, threads, real-time signals, timers, cancel, set-id, SIGSYS, sockets over loopback)
  root      `linuxroot` installs the Linux distribution into / itself (docs/UNIFIED_ROOT.md, phase 1B; a build from before 1B unpacks it into /linux, and the report
            says so in capitals); ls, the two os-release files, the manifest, bash by name, the accounts in RAM only, a shell
  scripts   three shell scripts run by dash and by bash in the root, compared with a real Linux
  dynamic   the dynamically linked programs (PIE, non-PIE, static-PIE, dlopen, spawn, the C library tour again) from the root
  volume    the root's archive is copied onto the Human Village volume (a real FAT write) and read back

The report goes to docs/logs/ (not published: logs of the real machine). The host key is pinned: the tool refuses a machine whose ed25519 key does not have the fingerprint given
with --fingerprint (--trust-first-use is for a QEMU guest only). Only the standard library and the ssh, scp, ssh-keyscan and ssh-keygen clients are needed.

--via [USER@]HOST[:PORT] (with --via-key and --via-option) reaches the machine through a jump host, as tools/push-update.py does (docs/REMOTE_UPDATE.md): the machine's host key is then fetched
through the jump host, checked against --fingerprint and kept in --known-hosts under an alias (--host-key-alias, default touhou-machine), and every ssh and scp goes through it. --remote
takes all of that from ~/.touhou-os/remote.json (or --remote FILE), the file tools/remote-update.py writes; options on the command line win.
Exit status: 0 everything compared equal, 1 a difference or a failure, 2 bad arguments or the machine could not be reached.
"""
import argparse
import difflib
import hashlib
import importlib.util
import json
import os
import re
import subprocess
import sys
import tempfile
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import sshvia  # noqa: E402

ROOT = Path(__file__).resolve().parent.parent
GOLDEN = ROOT / "tests" / "linux" / "golden"
INPUTS = ROOT / "build" / "linux-inputs"
SCRIPTS_DIR = ROOT / "tests" / "linux" / "scripts"
LOGS = ROOT / "docs" / "logs"
TESTS_DIR = "/ScarletDevilMansion/share/linux-tests"
STAGES = ["state", "free", "static", "root", "scripts", "dynamic", "volume", "kernel", "windows", "ipv6"]
OPTIONAL_STAGES = ["python", "gcc"]                            # only with --only: the Python root is 16 MB to copy; a distribution already in / is removed first (a build from before 1B needs a fresh start)
SELECTED = None                                         # --programs: only these programs (None: all)
DEFAULT_LIMIT = 300                                     # seconds per program (the QEMU tests allow up to 300 for the slow ones)
STATE_COMMANDS = ["uname -a", "cat /proc/cmdline", "sudo update status", "cat /proc/watchdog", "cat /proc/fatcheck", "cat /proc/usbstorage", "cat /proc/net/dhcp",
                  "cat /proc/meminfo", "ifconfig", "ls -l /HumanVillage/.system/etc"]


def load_oracle():
    spec = importlib.util.spec_from_file_location("linux_oracle", ROOT / "tools" / "linux-oracle.py")
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def wanted(name):
    return SELECTED is None or name in SELECTED


def env_prefix(env):
    return "".join(f"{k}={v} " for k, v in env.items())


class Report:
    def __init__(self, path):
        self.path = path
        self.lines = []
        self.passed, self.failed = [], []

    def say(self, text="", echo=True):
        self.lines.append(text)
        if echo:
            print(text, flush=True)

    def section(self, title):
        self.say(f"\n=== {title}")

    def result(self, name, ok, detail="", seconds=None):
        (self.passed if ok else self.failed).append(name)
        t = f"  {seconds:.1f} s" if seconds is not None else ""
        self.say(f"{'PASS' if ok else 'FAIL'} {name}{t}")
        if detail and not ok:
            self.say(detail)

    def save(self):
        self.path.parent.mkdir(parents=True, exist_ok=True)
        self.path.write_text("\n".join(self.lines) + "\n", encoding="utf-8", newline="\n")


class Machine:
    """The machine over ssh: run() a command (stdout and stderr apart, no input), put() files into its /tmp."""

    def __init__(self, a, known_hosts, hop=None, alias=None):
        self.host, self.user, self.port = a.host, a.user, str(a.port)
        self.opts = ["-i", a.key, "-o", "IdentitiesOnly=yes", "-o", "BatchMode=yes", "-o", f"UserKnownHostsFile={Path(known_hosts).resolve().as_posix()}",
                     "-o", "StrictHostKeyChecking=" + ("accept-new" if a.trust_first_use else "yes"), "-o", "ConnectTimeout=" + ("30" if hop else "25"), "-o", "ServerAliveInterval=20"]
        if alias:
            self.opts += ["-o", f"HostKeyAlias={alias}"]                 # (the key is kept under a name, not the address: the address may change, and the file may be shared)
        if hop:
            self.opts += hop.ssh_args() + ["-o", hop.proxy_jump()]
        # ssh keeps its error text (it says which hop refused); scp stays quiet (its progress meter would be noise)
        self.marker = hop.path.name if hop and hop.path else None        # (names the jump host's temporary config file: what finds a ssh that outlived its parent)
        self.ssh_opts = self.opts + ["-o", "LogLevel=ERROR"]
        self.scp_opts = self.opts + ["-q"]
        self.ssh, self.scp = a.ssh, a.scp

    def run(self, cmd, timeout=120):
        rc, out, err = sshvia.run_capture([self.ssh, *self.ssh_opts, "-p", self.port, "-n", f"{self.user}@{self.host}", cmd], timeout, marker=self.marker)
        if rc is None:
            return 124, "", f"(no answer within {timeout} s)"
        return rc, out.decode("utf-8", "replace").replace("\r", ""), err.decode("utf-8", "replace").replace("\r", "")

    def put(self, files, remote_dir="/tmp", timeout=600):
        cmd = [self.scp, *self.scp_opts, "-P", self.port, *[str(f) for f in files], f"{self.user}@{self.host}:{remote_dir}/"]
        rc, _, err = sshvia.run_capture(cmd, timeout, marker=self.marker)
        if rc is None:
            return False, f"scp: no answer within {timeout} s"
        return rc == 0, err.decode("utf-8", "replace")


def pin_through(a, path, hop, alias):
    """Fetches the machine's host key through the jump host (no login is tried), checks its fingerprint against --fingerprint and appends it to the known_hosts file under `alias`."""
    lines, shown, err = sshvia.fetch_host_key(a.ssh, a.user, a.host, a.port, alias, hop=hop, keygen=a.ssh_keygen)
    if not lines:
        return False, err
    if a.trust_first_use:
        good = lines
    else:
        if not a.fingerprint:
            return False, "give --fingerprint SHA256:... (the pinned ed25519 host key), or --trust-first-use for a QEMU guest"
        good = sshvia.matching_keys(lines, shown, a.fingerprint)
        if not good:
            return False, f"the host key of {a.host} is {shown.strip()!r}, not {a.fingerprint}: refusing to go on"
    p = Path(path)
    have = set(p.read_text(encoding="utf-8").splitlines()) if p.is_file() else set()
    new = [ln for ln in good if ln not in have]
    if new:
        p.parent.mkdir(parents=True, exist_ok=True)
        with open(p, "a", encoding="utf-8", newline="\n") as f:
            f.write("\n".join(new) + "\n")
    return True, (f"host key {a.fingerprint} (pinned, fetched through {a.via})" if a.fingerprint else f"host key accepted on first use (fetched through {a.via})")


def pin_host_key(a, path, hop=None, alias=None):
    """Writes known_hosts with the machine's ed25519 key after checking its fingerprint against --fingerprint (or accepting it, with --trust-first-use)."""
    if hop:
        return pin_through(a, path, hop, alias)
    if a.trust_first_use:
        return True, "host key accepted on first use (a QEMU guest)"
    if not a.fingerprint:
        return False, "give --fingerprint SHA256:... (the pinned ed25519 host key), or --trust-first-use for a QEMU guest"
    host = a.host if a.port == 22 else f"[{a.host}]:{a.port}"
    scan = subprocess.run([a.ssh_keyscan, "-p", str(a.port), "-t", "ed25519", a.host], capture_output=True, timeout=60)
    keys = [l for l in scan.stdout.decode("utf-8", "replace").splitlines() if l and not l.startswith("#")]
    if not keys:
        return False, "ssh-keyscan got no ed25519 key from the machine (is it up? is sshd running?)"
    Path(path).write_text("\n".join(keys) + "\n", encoding="utf-8", newline="\n")
    fp = subprocess.run([a.ssh_keygen, "-lf", str(path)], capture_output=True, timeout=30).stdout.decode("utf-8", "replace")
    if a.fingerprint not in fp:
        return False, f"the host key of {host} is {fp.strip()!r}, not {a.fingerprint}: refusing to go on"
    return True, f"host key {a.fingerprint} (pinned)"


def compare(name, out, rc):
    """None when the machine printed what the stored output of a real Linux says and ended with the same status, else the difference."""
    want = (GOLDEN / f"{name}.txt").read_text(encoding="utf-8")
    got = out + f"exit status: {rc}\n"
    if got == want:
        return None
    return "\n".join(difflib.unified_diff(want.splitlines(), got.splitlines(), "real Linux", "this machine", lineterm="", n=1))


def run_compared(m, rep, name, cmd, timeout):
    t0 = time.time()
    rc, out, err = m.run("cd /tmp && " + cmd, timeout)        # from /tmp, as the QEMU tests ran from a home on tmpfs: a FAT home has no symbolic links, hard links or modes
    dt = time.time() - t0
    if rc == 124 and not out:
        rep.result(name, False, f"      {err}", dt)
        return False
    diff = compare(name, out, rc)
    rep.result(name, diff is None, "\n".join("      " + l for l in (diff or "").splitlines()[:40]) + (f"\n      stderr: {err.strip()[:300]}" if err.strip() and diff else ""), dt)
    return diff is None


def stage_state(m, rep, a):
    rep.section("state")
    for cmd in STATE_COMMANDS:
        rc, out, err = m.run(cmd, 60)
        rep.say(f"$ {cmd}   (exit {rc})\n{out.rstrip()}" + (f"\n[stderr] {err.rstrip()}" if err.strip() else ""))
    rc, out, err = m.run("dmesg", 120)
    rep.say(f"\n--- kernel log ({len(out.splitlines())} lines)\n{out.rstrip()}", echo=False)
    rep.say(f"(the kernel log, {len(out.splitlines())} lines, is in the report file)")
    return out


def stage_free(m, rep, orc):
    rep.section("free: the freestanding programs of the initrd")
    for n, (args, env) in orc.FREE_PROGRAMS.items():
        if wanted(n):
            run_compared(m, rep, n, f"{env_prefix(env)}linux -r {TESTS_DIR}/{n} {' '.join(args)}".strip(), 180)
    for arg, want in (("", 42), ("3", 3)) if wanted("lnx_exit") else ():
        rc, out, err = m.run(f"cd /tmp && linux -r {TESTS_DIR}/lnx_exit {arg}".strip(), 60)
        rep.result(f"lnx_exit {arg}".strip() + f" ends with status {want}", rc == want, f"      status {rc}, output {out!r}")


def push_programs(m, rep, names):
    paths = [INPUTS / n for n in names if (INPUTS / n).is_file()]
    missing = [n for n in names if not (INPUTS / n).is_file()]
    if missing:
        rep.say(f"(not built, skipped: {', '.join(missing)}; run wsl.exe -e python3 tools/linux-oracle.py --inputs)")
    if paths:
        ok, err = m.put(paths)
        if not ok:
            rep.say(f"scp failed: {err}")
            return []
        m.run("chmod +x " + " ".join(f"/tmp/{p.name}" for p in paths), 60)
    return [p.name for p in paths]


def stage_static(m, rep, orc):
    rep.section("static: statically linked glibc programs")
    names = [n for n in orc.HOSTED_PROGRAMS if not n.startswith("dyn_") and n != "map_tour" and n not in orc.NO_RUN and wanted(n)]
    have = push_programs(m, rep, names)
    for n in names:
        if n in have:
            args, env = orc.HOSTED_PROGRAMS[n]
            root = "sudo " if n in getattr(orc, "ROOT_ONLY", ()) else ""        # cred_probe: the oracle ran it as root, so it runs as root here too
            run_compared(m, rep, n, f"{root}{env_prefix(env)}linux -r /tmp/{n} {' '.join(args)}".strip(), DEFAULT_LIMIT)


MANIFEST = "/var/lib/touhouos/linuxroot.manifest"


def root_kind(m):
    """What `linuxroot` of the machine's build does: "unified" (phase 1B of docs/UNIFIED_ROOT.md: the distribution goes into / with a manifest) or "old" (a build from
    before 1B: a tmpfs on /linux), read from what `linuxroot` alone says; and whether something is installed or mounted already."""
    rc, out, _ = m.run("linuxroot 2>&1", 30)
    old = "/linux is not mounted" in out or ("mounted on /linux" in out and "volume" not in out)
    return ("old" if old else "unified"), rc == 0, out.strip()


def stage_root(m, rep):
    rep.section("root: the Linux distribution (docs/UNIFIED_ROOT.md, phase 1B: unpacked into / itself)")
    tar = INPUTS / "linux-root.tar"
    if not tar.is_file():
        rep.result("linux-root.tar exists", False, "      python tools/make-linux-root.py")
        return False
    kind, present, said = root_kind(m)
    if kind == "old":
        rep.say("(THIS MACHINE RUNS A BUILD FROM BEFORE PHASE 1B: its linuxroot unpacks into a tmpfs on /linux, and a Linux program runs in that tree as its root;\n"
                " the checks below are the old ones. Update the machine to check the unified root.)")
    if present:
        rep.say(f"(something is installed already: {said!r}; restart the machine, or `sudo linuxroot -d` it, to check an installation from the start)")
        return kind == "unified" and "installed in /" in said
    ok, err = m.put([tar])
    rep.result("copy linux-root.tar to /tmp", ok, f"      {err}")
    if not ok:
        return False
    t0 = time.time()
    rc, out, err = m.run("sudo linuxroot /tmp/linux-root.tar 2>&1", 300)
    rep.result("linuxroot unpacks the archive" + (" into /" if kind == "unified" else " into /linux"), rc == 0 and ("unpacked into /:" in out) == (kind == "unified"),
               f"      status {rc}: {out.strip()[:600]}", time.time() - t0)
    if rc:
        return False
    rep.say("  " + out.strip().replace("\n", "\n  "))
    m.run("rm -f /tmp/linux-root.tar", 60)
    rc, out, _ = m.run("linux /bin/ls /", 120)
    one_tree = kind == "old" or ("HumanVillage" in out.split() and "ScarletDevilMansion" in out.split())
    rep.result("linux /bin/ls /" + (" (one tree: TouhouOS's directories are there)" if kind == "unified" else ""),
               rc == 0 and "usr" in out.split() and "lib64" in out.split() and one_tree, f"      status {rc}: {out[:300]!r}")
    if kind == "unified":
        rc, out, _ = m.run("linux /bin/cat /usr/lib/os-release", 60)
        rep.result("the distribution's identity, /usr/lib/os-release: Ubuntu", rc == 0 and out.startswith('PRETTY_NAME="Ubuntu'), f"      status {rc}: {out[:200]!r}")
        rc, out, _ = m.run("linux /bin/cat /etc/os-release", 60)
        rep.result("/etc/os-release is TouhouOS's (rule 4: the archive's copy is never unpacked)", rc == 0 and "\nID=touhouos\n" in out, f"      status {rc}: {out[:200]!r}")
        rc, out, _ = m.run(f"linuxroot; tail -n 1 {MANIFEST}", 60)
        rep.result("linuxroot says what is installed; the manifest is complete", rc == 0 and "installed in /" in out and "\ndone " in out, f"      status {rc}: {out[:400]!r}")
        rc, out, _ = m.run("which bash; bash -c 'echo bash ${BASH_VERSINFO[0]}'", 60)
        rep.result("bash typed by name in the native shell is /usr/bin/bash", rc == 0 and out.startswith("/usr/bin/bash\nbash "), f"      status {rc}: {out!r}")
        rc, out, _ = m.run("grep -c '^daemon:' /etc/passwd; sudo cat /HumanVillage/.system/etc/passwd 2>/dev/null | grep -c '^daemon:'", 60)
        counts = out.split()
        rep.result("the distribution's accounts are in /etc/passwd and not in the copy kept on the volume", counts[:1] == ["1"] and counts[1:2] in (["0"], []),
                   f"      status {rc}: {out!r}")
    else:
        rc, out, _ = m.run("linux /bin/cat /etc/os-release", 60)
        rep.result("linux /bin/cat /etc/os-release", rc == 0 and out.startswith('PRETTY_NAME="Ubuntu'), f"      status {rc}: {out[:200]!r}")
    rc, out, _ = m.run("linux /bin/sh -c 'echo $((1+2))'", 60)
    rep.result("linux /bin/sh -c 'echo $((1+2))'", rc == 0 and out == "3\n", f"      status {rc}: {out!r}")
    rc, out, _ = m.run("linux /usr/bin/id", 60)
    rep.say(f"  id: {out.strip()}  (status {rc})")
    rc, out, _ = m.run("linux /usr/bin/uname -a", 60)
    rep.say(f"  uname: {out.strip()}  (status {rc})")
    return True


def root_free_for(m, rep, what):
    """Before the Python or gcc root is installed: True when nothing is installed (a distribution of the root stage is removed first on a unified build; a build from before
    1B fills /linux once per start, so it needs a restart)."""
    kind, present, said = root_kind(m)
    if not present:
        return True
    if kind == "unified" and "installed in /" in said:
        rc, out, _ = m.run("sudo linuxroot -d 2>&1", 300)
        rep.result(f"linuxroot -d removes the distribution of the root stage before the {what} one", rc == 0 and "is gone" in out, f"      status {rc}: {out.strip()[:400]}")
        return rc == 0
    rep.say(f"(a Linux root is there already ({said!r}) and this build cannot remove it: restart the machine and run only this stage: --only {what})")
    return False


def stage_scripts(m, rep, orc):
    rep.section("scripts: dash and bash in the Linux root")
    scripts = [SCRIPTS_DIR / s for s in orc.SCRIPTS.values()]
    ok, err = m.put(scripts)
    if not ok:
        rep.result("copy the scripts", False, f"      {err}")
        return
    for shell in ("/bin/sh", "/bin/bash"):
        for n, script in orc.SCRIPTS.items():
            if not wanted(n):
                continue
            cmd = f"rm -rf /tmp/wk; mkdir /tmp/wk; (cd /tmp/wk && linux /usr/bin/env -i PATH=/usr/bin:/bin {shell} /tmp/{script} 2>&1 | cat)"
            t0 = time.time()
            rc, out, err = m.run(cmd, 240)
            diff = compare(n, out, rc)
            rep.result(f"{n} ({shell})", diff is None, "\n".join("      " + l for l in (diff or "").splitlines()[:40]), time.time() - t0)


def stage_dynamic(m, rep, orc):
    rep.section("dynamic: dynamically linked programs from the root")
    names = [n for n in orc.HOSTED_PROGRAMS if (n.startswith("dyn_") or n == "map_tour") and wanted(n)]
    lib = INPUTS / "libdynplug.so"
    have = push_programs(m, rep, names)
    if lib.is_file():
        m.put([lib])
    for n in names:
        if n not in have:
            continue
        args, env = orc.HOSTED_PROGRAMS[n]
        env = {k: ("/tmp" if v == "@INPUTS@" else v) for k, v in env.items()}
        run_compared(m, rep, n, f"{env_prefix(env)}linux /tmp/{n} {' '.join(args)}".strip(), DEFAULT_LIMIT)


KERNEL_TESTS = "/ScarletDevilMansion/lib/kernel-tests"
WINPROGS = ROOT / "build" / "winprogs"
# (program, arguments, exit status or None, lines that must appear in its output): the programs of tests/case_windows.py (tools/make-winprogs.py builds them); the full expected
# outputs of the QEMU tests came from a real Windows, these are the lines that say the program ran and agreed with itself
WIN_CASES = [
    ("hello.exe", "", 0, ["Hello from a Windows program on TouhouOS!"]),
    ("exitcode.exe", "", 42, []),
    ("args.exe", "one 'two words'", None, ['cmdline: [args.exe one "two words"]', "wide: same", "module: ok"]),
    ("fizzbuzz.exe", "", 0, ["1", "Fizz", "4", "Buzz", "FizzBuzz"]),
    ("sort.exe", "", 0, ["sorted 20000 numbers: min 172 max 16776842 checksum 86319cc60f012e96"]),
    ("strings.exe", "a 'b c'", 7, ["argv[1] = [a]", "argv[2] = [b c]", "atexit: second registered, first run"]),
    ("deep.exe", "", 0, ["recursion: 5000", "64 KiB frame: 384"]),
    ("heap.exe", "", 0, ["heap ok: 4096 operations"]),
    ("reloc_low.exe", "", 0, ["reloc table ok", "loaded at a different base: consistent"]),
]


def stage_kernel(m, rep):
    rep.section("kernel: descriptors, named pipes, copy-on-write fork (docs/COMPAT.md, docs/COW.md)")
    rc, out, err = m.run("ulimit -n", 30)
    rep.result("ulimit -n is the soft limit 1024", rc == 0 and out.strip() == "1024", f"      got {out.strip()!r} {err.strip()!r}")
    rc, out, err = m.run("rm -f /tmp/dc_fifo; mkfifo /tmp/dc_fifo && (cat /tmp/dc_fifo & echo fifo-works > /tmp/dc_fifo; wait); ls -l /tmp/dc_fifo | cut -c1-1; rm -f /tmp/dc_fifo", 60)
    rep.result("mkfifo makes a named pipe a reader and a writer can use", rc == 0 and "fifo-works" in out and out.rstrip().endswith("p"), f"      status {rc}, output {out!r} {err.strip()!r}")
    t0 = time.time()
    rc, out, err = m.run(f"cd {KERNEL_TESTS} && ./cow_test 2>&1 | tail -n 40", 300)
    rep.result("cow_test: every copy-on-write check passes", "COWTEST PASS" in out, out[-800:], time.time() - t0)
    t0 = time.time()
    rc, out, err = m.run(f"cd {KERNEL_TESTS} && ./forkbench 2>&1", 600)
    nums = dict(re.findall(r"FORKBENCH (\w+)=(\d+)", out))
    ok = ("FORKBENCH done" in out and nums and all(v == "0" for k, v in nums.items() if k.startswith("failed_") or k == "fork_exec_bad")
          and int(nums.get("fork_wait_64mib_us", "999999999")) < 50000)
    rep.result("forkbench: no fork fails and a 64 MiB process forks in under 50 ms", bool(ok), out[-800:], time.time() - t0)
    rep.say("  forkbench: " + ", ".join(f"{k}={v}" for k, v in nums.items()))


def stage_windows(m, rep):
    rep.section("windows: PE32+ console programs under winrun (docs/WINDOWS.md)")
    names = [c[0] for c in WIN_CASES] + ["teb.exe"]
    if not all((WINPROGS / n).is_file() for n in names + ["fsops.exe", "threads.exe", "sysfiles.exe"]):          # (the three more are compared exactly below)
        r = subprocess.run([sys.executable, str(ROOT / "tools" / "make-winprogs.py")], capture_output=True, text=True)
        if r.returncode != 0 or not all((WINPROGS / n).is_file() for n in names):
            rep.say(f"(the Windows test programs could not be built, stage skipped: {(r.stdout + r.stderr).strip()[-300:]})")
            return
    ok, err = m.put([WINPROGS / n for n in names])
    if not ok:
        rep.say(f"scp failed: {err}")
        return
    m.run("chmod +x " + " ".join(f"/tmp/{n}" for n in names), 60)
    for prog, args, want_rc, lines in WIN_CASES:
        t0 = time.time()
        rc, out, err = m.run(f"cd /tmp && winrun {prog} {args}; echo \"[exit $?]\"", 120)
        got_rc = int(re.findall(r"\[exit (\d+)\]", out)[-1]) if re.search(r"\[exit \d+\]", out) else None
        missing = [l for l in lines if l not in out.splitlines()]
        rep.result(f"winrun {prog}", (want_rc is None or got_rc == want_rc) and not missing, f"      exit {got_rc} (want {want_rc}), missing lines {missing}, output {out[-500:]!r}", time.time() - t0)
    rc, out, err = m.run("cd /tmp && ./teb.exe 2>&1; echo \"[exit $?]\"", 120)
    oks = [l for l in out.splitlines() if l.endswith(": ok")]
    bad = [l for l in out.splitlines() if "FAIL" in l or "not ok" in l]
    rep.result("./teb.exe (execve of a file that starts with MZ): the TEB and PEB checks all ok", len(oks) >= 14 and not bad and "[exit 0]" in out, f"      {len(oks)} ok lines, bad {bad}, tail {out[-400:]!r}")
    # the programs whose whole output was first produced by a real Windows 11 (tests/case_windows.py keeps the texts): compared exactly
    sys.path.insert(0, str(ROOT / "tests"))
    try:
        import case_windows as cw
        exact = [("fsops.exe", "fsdir", 0, cw.FSOPS, "cd /tmp && "), ("threads.exe", "", 0, cw.THREADS, ""), ("sysfiles.exe", "sysdir", 0, cw.SYSFILES, "cd /tmp && ")]
    except Exception as e:  # noqa: BLE001
        rep.say(f"(the expected texts of tests/case_windows.py could not be loaded: {e})")
        return
    extra = [n for n, *_ in exact if (WINPROGS / n).is_file()]
    ok, err = m.put([WINPROGS / n for n in extra])
    m.run("chmod +x " + " ".join(f"/tmp/{n}" for n in extra), 60)
    for prog, args, want_rc, want_out, pre in exact:
        if prog not in extra:
            rep.say(f"(not built, skipped: {prog})")
            continue
        t0 = time.time()
        rc, out, err = m.run(f"{pre}winrun /tmp/{prog} {args}".strip() if not pre else f"{pre}winrun {prog} {args}".strip(), 300)
        rep.result(f"winrun {prog} {args}".strip() + ": the output a real Windows 11 gave", rc == want_rc and out == want_out, f"      status {rc}, output {out[-600:]!r}", time.time() - t0)
    rc, out, err = m.run("winrun /tmp/threads.exe exit", 120)
    rep.result("ExitProcess(7) from a thread while another sleeps ends the process with 7", rc == 7 and out == "", f"      status {rc}, output {out!r}")


def stage_ipv6(m, rep):
    rep.section("ipv6: a name with AAAA records only (needs a global IPv6 address and the internet)")
    rc, out, err = m.run("ifconfig 2>&1 | grep -c 'scopeid 0x0<global>'", 30)
    if out.strip() in ("", "0"):
        rep.say("(the machine has no global IPv6 address: stage skipped)")
        return
    t0 = time.time()
    rc, out, err = m.run("ping6 -c 2 ipv6.google.com 2>&1 | tail -n 3", 60)
    rep.result("ping6 ipv6.google.com: both packets answered", "2 received" in out, out[-300:], time.time() - t0)
    t0 = time.time()
    rc, out, err = m.run("fetch -i -T 20 -O /dev/null https://ipv6.google.com/ 2>&1 | head -n 4", 90)
    rep.result("fetch https://ipv6.google.com/ (AAAA only) over TLS: 200 OK", "200 OK" in out and "certificate verified" in out, out[-400:], time.time() - t0)


PYROOT = ROOT / "build" / "linux-inputs" / "linux-root-python.tar.gz"
PYDIR = ROOT / "tests" / "linux" / "py"
PY_ENV = "PATH=/usr/bin:/bin LC_ALL=C.UTF-8 PYTHONHASHSEED=0 PYTHONUNBUFFERED=1 HOME=/tmp TZ=UTC"      # the environment tools/linux-oracle.py and tests/case_linux_py.py use
PY_SCRIPTS = ["hello", "arith", "strfmt", "jsonre", "dates", "rng", "hashing", "compress", "unittests", "ffi", "sqldb", "osops", "oscalls", "signals", "clock", "mmaps", "threads", "subproc",
              "procs", "sockets", "polling", "aio"]


def stage_python(m, rep):
    rep.section("python: the real Python 3.12 of the Ubuntu root (docs/COMPAT.md, L3), the scripts of tests/linux/py against the stored outputs of a real Linux")
    if not PYROOT.is_file():
        rep.say(f"(not built, stage skipped: {PYROOT.name}; run python tools/make-linux-root.py --python --gzip)")
        return
    if not root_free_for(m, rep, "python"):
        return
    names = [n for n in PY_SCRIPTS if wanted("py_" + n) and (PYDIR / f"{n}.py").is_file()]
    t0 = time.time()
    ok, err = m.put([PYROOT] + [PYDIR / f"{n}.py" for n in names])
    rep.result("copy the Python root and the scripts to /tmp", ok, f"      {err}", time.time() - t0)
    if not ok:
        return
    m.run("mkdir -p /tmp/py && mv /tmp/*.py /tmp/py/", 60)
    t0 = time.time()
    rc, out, err = m.run(f"sudo linuxroot /tmp/{PYROOT.name} 2>&1", 600)
    rep.result("linuxroot unpacks the Python root", rc == 0, f"      status {rc}: {out.strip()[:400]}", time.time() - t0)
    if rc:
        return
    m.run(f"rm -f /tmp/{PYROOT.name}", 60)
    rc, out, err = m.run("linux /usr/bin/python3 -c 'import sys; print(sys.version_info[:3])' 2>&1", 120)
    rep.result("python3 starts (3.12)", rc == 0 and "(3, 12," in out, f"      status {rc}: {out[:300]!r}")
    for n in names:                                         # the wrapper prints "exit status: N" itself, as the oracle does: the output is compared as it is
        cmd = (f"cd /tmp && linux /bin/sh -c 'rm -rf /tmp/wk; mkdir /tmp/wk; cd /tmp/wk; /usr/bin/env -i {PY_ENV} /usr/bin/python3 /tmp/py/{n}.py 2>&1 </dev/null; "
               f"echo \"exit status: $?\"' | cat")
        t0 = time.time()
        rc, out, err = m.run(cmd, 400)
        got = "".join(l + "\n" for l in out.splitlines() if not l.startswith(("[Outside World]", "[Eiki]")))     # (the kernel's own lines share the console)
        want = (GOLDEN / f"py_{n}.txt").read_text(encoding="utf-8")
        diff = None if got == want else "\n".join(difflib.unified_diff(want.splitlines(), got.splitlines(), "real Linux", "this machine", lineterm="", n=1))
        rep.result(f"py_{n}", diff is None, "\n".join("      " + l for l in (diff or f"(no answer: {err.strip()[:200]})").splitlines()[:40]), time.time() - t0)


GCCROOT = ROOT / "build" / "linux-inputs" / "linux-root-gcc.tar.gz"
GCC_CASES = ["gcc_hello_object", "gcc_calc_object", "gcc_calc_assembly", "gcc_hello_program", "gcc_calc_program"]
GCC_SOURCES = ["cc_hello.c", "cc_calc.c"]


def stage_gcc(m, rep):
    rep.section("gcc: the real gcc 13 of the Ubuntu root (docs/COMPAT.md, L3): the object files and assembly it makes are those of a real Linux, byte for byte")
    srcdir = ROOT / "build" / "linux-inputs" / "cc"
    if not GCCROOT.is_file() or not all((srcdir / n).is_file() for n in GCC_SOURCES):
        rep.say(f"(not built, stage skipped: {GCCROOT.name} and the sources in build/linux-inputs/cc; run python tools/make-linux-root.py --gcc --gzip and the QEMU test linux_py_gcc_compiles once)")
        return
    if not root_free_for(m, rep, "gcc"):
        return
    t0 = time.time()
    ok, err = m.put([GCCROOT] + [srcdir / n for n in GCC_SOURCES])
    rep.result("copy the gcc root and the sources to /tmp", ok, f"      {err}", time.time() - t0)
    if not ok:
        return
    t0 = time.time()
    rc, out, err = m.run(f"sudo linuxroot /tmp/{GCCROOT.name} 2>&1", 900)
    rep.result("linuxroot unpacks the gcc root", rc == 0, f"      status {rc}: {out.strip()[:400]}", time.time() - t0)
    if rc:
        return
    m.run(f"rm -f /tmp/{GCCROOT.name}", 60)
    rc, out, err = m.run("linux /usr/bin/gcc --version 2>&1 | head -n 1", 300)
    rep.result("gcc --version", rc == 0 and "gcc (Ubuntu" in out, f"      status {rc}: {out[:200]!r}")
    for n in GCC_CASES:
        want = (GOLDEN / f"{n}.txt").read_text(encoding="utf-8")
        lines = want.splitlines()
        args = lines[0][len("$ gcc "):]
        produced = next((l.split(":")[0] for l in lines if " bytes, sha256 " in l), None)
        run_line = next((l[2:] for l in lines if l.startswith("$ ./")), None)
        t0 = time.time()
        m.run("rm -rf /tmp/ccw; mkdir /tmp/ccw; cp /tmp/cc_hello.c /tmp/cc_calc.c /tmp/ccw", 60)
        rc, out, err = m.run(f"cd /tmp/ccw && linux /usr/bin/env -i PATH=/usr/bin:/bin LC_ALL=C /usr/bin/gcc {args} > log 2>&1; echo status: $?; cat log", 900)
        got = [f"$ gcc {args}"] + [l for l in out.splitlines() if not l.startswith(("[Outside World]", "[Eiki]"))]
        if produced:
            rc1, size, _ = m.run(f"wc -c < /tmp/ccw/{produced}", 60)
            rc2, digest, _ = m.run(f"sha256sum /tmp/ccw/{produced}", 120)
            if rc1 == 0 and rc2 == 0 and digest.split():
                got.append(f"{produced}: {size.strip()} bytes, sha256 {digest.split()[0]}")
            if run_line:
                m.run(f"chmod +x /tmp/ccw/{produced}", 30)
                rc3, out3, _ = m.run(f"cd /tmp/ccw && linux {run_line} 2>&1; echo exit status: $?", 300)
                got.append(f"$ {run_line}")
                got += [l for l in out3.splitlines() if not l.startswith(("[Outside World]", "[Eiki]"))]
        text = "\n".join(got) + "\n"
        diff = None if text == want else "\n".join(difflib.unified_diff(want.splitlines(), text.splitlines(), "real Linux", "this machine", lineterm="", n=1))
        rep.result(n, diff is None, "\n".join("      " + l for l in (diff or "").splitlines()[:40]), time.time() - t0)


def stage_volume(m, rep):
    rep.section("volume: the archive onto the Human Village (a FAT write) and back")
    tar = INPUTS / "linux-root.tar"
    if not tar.is_file():
        rep.result("linux-root.tar exists", False)
        return
    want = hashlib.sha256(tar.read_bytes()).hexdigest()
    ok, err = m.put([tar])
    if not ok:
        rep.result("copy linux-root.tar to /tmp", False, f"      {err}")
        return
    t0 = time.time()
    rc, out, err = m.run("sudo cp /tmp/linux-root.tar /HumanVillage/linux-root.tar && sync && ls -l /HumanVillage/linux-root.tar", 300)
    rep.result("cp to /HumanVillage and sync", rc == 0, f"      status {rc}: {out.strip()} {err.strip()}", time.time() - t0)
    if rc:
        return
    rc, out, err = m.run("sha256sum /HumanVillage/linux-root.tar", 120)
    got = out.split()[0] if out.split() else ""
    rep.result("the copy on the volume has the archive's sha256", got == want, f"      wanted {want}, got {got or err.strip()!r}")


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--host")
    ap.add_argument("--port", type=int, default=None, help="default 22")
    ap.add_argument("--user", default=None, help="default marisa")
    ap.add_argument("--key", default=None, help="default ~/.ssh/touhou_ed25519")
    ap.add_argument("--via", default=None, metavar="[USER@]HOST[:PORT]", help="reach the machine through this jump host (ssh ProxyJump)")
    ap.add_argument("--via-key", default=None, metavar="FILE", help="the private key for the jump host")
    ap.add_argument("--via-option", action="append", default=None, metavar="OPT", help="an extra ssh option for the jump host only (repeatable)")
    ap.add_argument("--host-key-alias", default=None, help="the name the machine's host key is kept under (default touhou-machine with a jump host)")
    ap.add_argument("--remote", nargs="?", const="", default=None, metavar="FILE", help="take the machine, the jump host, the keys and the fingerprint from ~/.touhou-os/remote.json (or FILE); options given here win")
    ap.add_argument("--fingerprint", help="the pinned ed25519 host key, SHA256:...")
    ap.add_argument("--trust-first-use", action="store_true", help="accept whatever host key the machine shows (a QEMU guest only)")
    ap.add_argument("--known-hosts", help="where the pinned key is written (default: a temporary file)")
    ap.add_argument("--only", help="comma-separated stages: " + " ".join(STAGES) + " (and, only when asked for: " + " ".join(OPTIONAL_STAGES) + ")")
    ap.add_argument("--report", help="the report file (default: docs/logs/real-machine-DATE.log)")
    ap.add_argument("--programs", help="comma-separated program names: only these (lnx_hello, glibc_sigsys, dyn_hello, sh_files ...)")
    ap.add_argument("--list", action="store_true", help="show what would run and stop")
    ap.add_argument("--ssh", default="ssh")
    ap.add_argument("--scp", default="scp")
    ap.add_argument("--ssh-keyscan", default="ssh-keyscan")
    ap.add_argument("--ssh-keygen", default="ssh-keygen")
    a = ap.parse_args(argv)
    if a.remote is not None:
        cfg_path = Path(a.remote).expanduser() if a.remote else Path.home() / ".touhou-os" / "remote.json"
        try:
            cfg = json.loads(cfg_path.read_text(encoding="utf-8"))
        except (OSError, ValueError) as e:
            print(f"dell-check: cannot read {cfg_path}: {e} (tools/remote-update.py setup writes it)", file=sys.stderr)
            return 2
        for mine, theirs in (("host", "host"), ("user", "user"), ("port", "port"), ("key", "key"), ("via", "via"), ("via_key", "via_key"), ("fingerprint", "fingerprint"),
                             ("known_hosts", "known_hosts"), ("host_key_alias", "host_key_alias")):
            if getattr(a, mine) is None and cfg.get(theirs) is not None:
                setattr(a, mine, cfg[theirs])
        if a.via_option is None and cfg.get("via_options"):
            a.via_option = list(cfg["via_options"])
    a.port = a.port or 22
    a.user = a.user or "marisa"
    a.key = str(Path(a.key).expanduser()) if a.key else str(Path.home() / ".ssh" / "touhou_ed25519")
    if a.known_hosts:
        a.known_hosts = str(Path(a.known_hosts).expanduser())
    stages = [s for s in (a.only.split(",") if a.only else STAGES) if s]
    bad = [s for s in stages if s not in STAGES + OPTIONAL_STAGES]
    if bad:
        print(f"unknown stage(s): {', '.join(bad)}; the stages are {' '.join(STAGES + OPTIONAL_STAGES)}", file=sys.stderr)
        return 2
    global SELECTED
    SELECTED = set(a.programs.split(",")) if a.programs else None
    orc = load_oracle()
    if a.list:
        print("stages:", " ".join(stages))
        print("freestanding:", " ".join(orc.FREE_PROGRAMS))
        print("static glibc:", " ".join(n for n in orc.HOSTED_PROGRAMS if not n.startswith("dyn_") and n != "map_tour" and n not in orc.NO_RUN))
        print("dynamic:", " ".join(n for n in orc.HOSTED_PROGRAMS if n.startswith("dyn_") or n == "map_tour"))
        print("scripts:", " ".join(orc.SCRIPTS))
        return 0
    if not a.host:
        ap.error("--host is required")
    if not os.path.isfile(a.key):
        print(f"the key {a.key} does not exist", file=sys.stderr)
        return 2
    report_path = Path(a.report) if a.report else LOGS / f"real-machine-{time.strftime('%Y-%m-%d')}.log"
    rep = Report(report_path)
    hop = None
    if a.via:
        try:
            hop = sshvia.Hop(a.via, key=a.via_key, options=a.via_option or [])
        except ValueError as e:
            print(f"dell-check: {e}", file=sys.stderr)
            return 2
        hop.open()
    alias = a.host_key_alias or ("touhou-machine" if hop else None)
    tmp = None
    known = a.known_hosts
    if not known:
        tmp = tempfile.NamedTemporaryFile(prefix="dell-known-hosts-", suffix=".txt", delete=False)
        tmp.close()
        known = tmp.name
    try:
        ok, why = pin_host_key(a, known, hop, alias)
        rep.say(f"dell-check: {time.strftime('%Y-%m-%d %H:%M:%S')}, machine {a.host}:{a.port}" + (f" through {a.via}" if hop else "") + f", stages {' '.join(stages)}; {why}")
        if not ok:
            return 2
        m = Machine(a, known, hop, alias)
        rc, out, err = m.run("echo up", 60)
        if rc != 0 or out.strip() != "up":
            rep.say(f"cannot log in as {a.user}@{a.host}: status {rc}, {err.strip()[:300]}")
            return 2
        t_start = time.time()
        log_before = ""
        for s in stages:
            if s == "state":
                log_before = stage_state(m, rep, a)
            elif s == "free":
                stage_free(m, rep, orc)
            elif s == "static":
                stage_static(m, rep, orc)
            elif s == "root":
                if not stage_root(m, rep):
                    rep.say("(the root did not come up: the stages scripts and dynamic are skipped)")
                    stages = [x for x in stages if x not in ("scripts", "dynamic")]
            elif s == "scripts":
                stage_scripts(m, rep, orc)
            elif s == "dynamic":
                stage_dynamic(m, rep, orc)
            elif s == "volume":
                stage_volume(m, rep)
            elif s == "kernel":
                stage_kernel(m, rep)
            elif s == "windows":
                stage_windows(m, rep)
            elif s == "ipv6":
                stage_ipv6(m, rep)
            elif s == "python":
                stage_python(m, rep)
            elif s == "gcc":
                stage_gcc(m, rep)
            rep.save()
        rc, log_after, _ = m.run("dmesg", 120)
        if rc == 0:
            new = log_after.splitlines()[len(log_before.splitlines()):] if log_before else log_after.splitlines()
            flagged = [l for l in new if any(w in l for w in ("panic", "Panic", "PANIC", "Outside World", "was exorcised", "BUG", "oops", "Oops"))]
            rep.section("kernel log lines of this run that deserve a look")
            rep.say("\n".join(flagged[:60]) if flagged else "(none)")
            rep.say(f"\n--- kernel log at the end ({len(log_after.splitlines())} lines)\n{log_after.rstrip()}", echo=False)
        rep.section("summary")
        rep.say(f"{len(rep.passed)} passed, {len(rep.failed)} failed, {time.time() - t_start:.0f} s")
        if rep.failed:
            rep.say("failed: " + ", ".join(rep.failed))
        rep.say(f"report: {report_path}")
        rep.save()
        return 1 if rep.failed else 0
    finally:
        rep.save()
        if hop:
            hop.close()
        if tmp:
            try:
                os.unlink(tmp.name)
            except OSError:
                pass


if __name__ == "__main__":
    sys.exit(main())
