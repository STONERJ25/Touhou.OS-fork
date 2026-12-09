"""Phase 4 of docs/UNIFIED_ROOT.md, the reconnaissance: dpkg and apt of the Ubuntu in WSL run in the unified root and install, list and remove packages.

The root is tools/make-linux-root.py --apt (the default root plus dpkg 1.22 and apt 2.8 with their libraries and methods, and a dpkg database that describes the
archive's own packages, 49 on 2026-12-01); the packages are built from tests/linux/deb by tests/linux/deb/build-debs.sh with the dpkg-deb of WSL, with a flat repository of them
(dpkg-scanpackages) that apt reads through a `file:` source. Nothing of it is committed but the package sources; without WSL the tests print SKIP and pass.

    python tools/qemu-slot.py --slots 3 -- python tests/run_all.py linux_apt
"""
import contextlib
import os
import re
import subprocess
import sys
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from harness import test, Qemu
import test_shell
from case_linux import Inputs, INPUTS, TRACE, build_inputs, fetch, run, compare_with_linux
from case_linux_dyn import root_run, fetch_root, ROOT_PROMPT, skip_reason, TOOLS

APT_ROOT = "linux-root-apt.tar.gz"
DEB_SRC = Path(__file__).resolve().parent / "linux" / "deb"
DEBS = INPUTS / "apt"


def wsl_path(p):
    p = Path(p).resolve()
    return "/mnt/" + p.drive[0].lower() + "/" + "/".join(p.parts[1:])


def build_apt_inputs():
    """build/linux-inputs/linux-root-apt.tar.gz (unless it is newer than tools/make-linux-root.py) and the test packages with their repository (always: two small
    dpkg-deb runs)."""
    tar = INPUTS / APT_ROOT
    script = TOOLS / "make-linux-root.py"
    if not (tar.exists() and tar.stat().st_mtime > script.stat().st_mtime):
        r = subprocess.run([sys.executable, str(script), "--apt", "--gzip"], capture_output=True, text=True)
        assert r.returncode == 0 and tar.exists(), f"building the apt root failed:\n{r.stdout}\n{r.stderr}"
    DEBS.mkdir(parents=True, exist_ok=True)
    cmd = ["sh", wsl_path(DEB_SRC / "build-debs.sh"), wsl_path(DEBS)]
    if sys.platform == "win32":
        sys.path.insert(0, str(TOOLS))
        import wslcap                                       # (a capped scope; two small dpkg-deb runs need no lock)
        r = wslcap.run(cmd, light=True, capture_output=True, text=True)
    else:
        r = subprocess.run(["sh", str(DEB_SRC / "build-debs.sh"), str(DEBS)], capture_output=True, text=True)
    assert r.returncode == 0 and (DEBS / "repo" / "Packages.gz").exists(), f"building the test packages failed:\n{r.stdout}\n{r.stderr}"


class AptWorld:
    """A guest booted as root with a network card, the apt root installed into / by linuxroot, the test packages in /tmp/apt and the repository in /tmp/apt/repo.
    volume=True: with a HUMANVILLAGE volume on a disk, so that etcstore keeps copies of /etc's accounts there."""

    def __init__(self, name, mem="1536M", cmdline="text user=root", volume=False):
        self.name, self.mem, self.cmdline, self.volume = name, mem, cmdline, volume

    def __enter__(self):
        build_apt_inputs()
        self.stack = contextlib.ExitStack()
        try:
            self.srv = self.stack.enter_context(Inputs())
            disk = None
            if self.volume:
                from case_storage import Image, hv_part, MIB
                disk = self.stack.enter_context(Image(self.name, 64 * MIB, [hv_part()])).path
            self.vm = self.stack.enter_context(Qemu(cmdline=self.cmdline + TRACE, name=self.name, net="virtio-net-pci", mem=self.mem, disk=disk))
            self.vm.expect(ROOT_PROMPT, timeout=300)
            fetch_root(self.vm, self.srv.port, APT_ROOT)
            t0 = time.time()
            out, rc = root_run(self.vm, f"linuxroot /tmp/{APT_ROOT}", timeout=600)
            assert rc == 0, f"linuxroot failed ({rc}): {out}"
            self.unpack_seconds, self.unpack_output = time.time() - t0, out
            root_run(self.vm, f"rm /tmp/{APT_ROOT}; mkdir -p /tmp/apt/repo")
            for n in ("apt/hello-gensokyo_1.0_all.deb", "apt/suid-probe_1.0_amd64.deb", "apt/kappa-daemon_1.0_all.deb", "apt/repo/hello-gensokyo_1.0_all.deb",
                      "apt/repo/shrine-bell_1.0_all.deb", "apt/repo/Packages", "apt/repo/Packages.gz"):
                fetch_root(self.vm, self.srv.port, n)
        except BaseException:
            self.stack.close()
            raise
        return self

    def __exit__(self, *exc):
        self.stack.close()
        return False

    def run(self, cmd, timeout=180):
        return root_run(self.vm, cmd, timeout=int(os.environ.get("LINUX_LIMIT", timeout)))


@test
def linux_apt_calls_match_linux():
    """apt_calls prints what a real Linux prints for the calls dpkg and apt make that the other probes leave out: sync_file_range's answers, in Linux's order
    (EBADF first, then EINVAL for flags, offsets and lengths, then ESPIPE for a pipe, a socket or a character device)"""
    if skip_reason():
        print("SKIP:", skip_reason())
        return
    build_inputs()
    with Inputs() as srv, Qemu(cmdline="text" + TRACE, name="t-linux-apt-calls", net="virtio-net-pci") as vm:
        vm.expect(test_shell.PROMPT, timeout=300)
        fetch(vm, srv.port, "apt_calls")
        out, rc = run(vm, "linux /tmp/apt_calls", timeout=120)
        compare_with_linux("apt_calls", out, rc)


def archive_packages():
    """The number of packages the apt root's dpkg database describes: its info/PACKAGE.list files in the archive's file list (make-linux-root.py writes one for each)."""
    listing = (INPUTS / APT_ROOT.replace(".tar.gz", ".txt")).read_text().splitlines()
    return sum(1 for line in listing if re.search(r" var/lib/dpkg/info/[^/]+\.list$", line))


# The PATH a root login on Ubuntu has, and the one apt gives dpkg (its DPkg::Path). Until the owner's PATH rule (2026-12-01) dpkg started from the native shell inherited
# TouhouOS's PATH, found TouhouOS's own tar before the distribution's, and dpkg-deb's `tar --warning=no-timestamp` failed; now the kernel puts TouhouOS's directories
# last for a Linux program, and dpkg typed in the native shell works (linux_apt_dpkg). The later steps keep LPATH: a Linux login's PATH works as well.
LPATH = "env PATH=/usr/sbin:/usr/bin:/sbin:/bin"


@test
def linux_apt_dpkg():
    """dpkg 1.22 of the Ubuntu in WSL in the unified root: its database lists the archive's own packages and is consistent (dpkg --audit); dpkg -i installs a
    package (its maintainer scripts run, its program runs, -s, -L and -S know it, its postinst registers an alternative with update-alternatives); a native
    `flock -F` on /var/lib/dpkg/lock-frontend keeps dpkg out with the holder's pid (the fcntl lock table is one for both personalities); dpkg -r removes it (the
    alternative goes) and keeps the configuration file, dpkg -P purges it. A package's setuid and setgid program is installed with both bits, and runs with
    root's effective ids, as on Linux (since 2026-12-08). dpkg -i is typed in the native shell: with the owner's PATH rule the kernel gives
    dpkg the distribution's directories first, and dpkg-deb finds the distribution's tar (before the rule it found TouhouOS's and failed)"""
    if skip_reason():
        print("SKIP:", skip_reason())
        return
    with AptWorld("t-linux-apt-dpkg") as w:
        print(f"     (the apt root unpacked in {w.unpack_seconds:.1f} s)")
        out, rc = w.run("dpkg -l | grep -c '^ii '; dpkg --audit; echo audit=$?")
        assert out.split() == [str(archive_packages()), "audit=0"], f"the archive's own packages, consistent: {rc} {out!r}"
        t0 = time.time()
        out, rc = w.run("dpkg -i /tmp/apt/hello-gensokyo_1.0_all.deb 2>&1", timeout=300)       # typed in the native shell, with its PATH
        print(f"     (dpkg -i from the native shell: {time.time() - t0:.1f} s)")
        assert rc == 0 and "Setting up hello-gensokyo (1.0) ..." in out and "hello-gensokyo postinst: configure" in out and "unknown option" not in out, \
            f"dpkg -i typed in the native shell (the PATH rule): {rc} {out!r}"
        out, rc = w.run("hello-gensokyo; dpkg -s hello-gensokyo | grep ^Status; dpkg -L hello-gensokyo | grep -c gensokyo; dpkg -S /usr/bin/hello-gensokyo")
        assert out == ("hello from a package; greeting: Reimu\nStatus: install ok installed\n2\nhello-gensokyo: /usr/bin/hello-gensokyo\n"), f"the package installed: {out!r}"
        # the postinst registered an alternative: update-alternatives made both links and keeps its own record
        out, rc = w.run("/usr/bin/readlink /usr/bin/gensokyo-greeting /etc/alternatives/gensokyo-greeting; gensokyo-greeting; "
                        "update-alternatives --query gensokyo-greeting | /usr/bin/grep -E '^(Status|Value):'")
        assert out == ("/etc/alternatives/gensokyo-greeting\n/usr/bin/hello-gensokyo\nhello from a package; greeting: Reimu\nStatus: auto\n"
                       "Value: /usr/bin/hello-gensokyo\n"), f"update-alternatives: {out!r}"
        # the native flock -F takes the record lock dpkg takes: dpkg sees it and who holds it
        out, rc = w.run(f"flock -F /var/lib/dpkg/lock-frontend sleep 6 & holder=$!; sleep 1; {LPATH} dpkg -r hello-gensokyo 2>&1; echo status=$? holder=$holder; wait",
                        timeout=120)
        holder = re.search(r"holder=(\d+)", out)
        assert holder and f"locked by another process with pid {holder.group(1)}" in out and "status=2" in out, f"dpkg and a native lock: {out!r}"
        out, rc = w.run(f"{LPATH} dpkg -r hello-gensokyo 2>&1; dpkg -l hello-gensokyo | tail -n 1; ls /usr/bin/hello-gensokyo /etc/hello-gensokyo.conf 2>&1; "
                        "ls /usr/bin/gensokyo-greeting 2>&1", timeout=300)
        assert "hello-gensokyo prerm: remove" in out and "hello-gensokyo postrm: remove" in out and re.search(r"^rc  hello-gensokyo", out, re.M), f"dpkg -r: {out!r}"
        assert "cannot access '/usr/bin/hello-gensokyo'" in out and "\n/etc/hello-gensokyo.conf\n" in out, f"dpkg -r keeps the configuration file: {out!r}"
        assert "cannot access '/usr/bin/gensokyo-greeting'" in out, f"the prerm took the alternative away: {out!r}"
        out, rc = w.run(f"{LPATH} dpkg -P hello-gensokyo 2>&1; ls /etc/hello-gensokyo.conf 2>&1; dpkg -l hello-gensokyo 2>&1", timeout=300)
        assert "hello-gensokyo postrm: purge" in out and "cannot access '/etc/hello-gensokyo.conf'" in out and "no packages found" in out, f"dpkg -P: {out!r}"
        # A package's set-id program: dpkg sets a file's mode itself (the file is 6755 root:root), and since 2026-12-08 the kernel honours both bits for a program
        # under the Linux personality as for a native one (UNIFIED_ROOT.md, "State: Linux privileges"): the id(1) of WSL, run by daemon through the native sudo,
        # says what Linux's says for it, root's effective ids. (From 2026-12-01 to 2026-12-08 it kept daemon's ids: the bits were not honoured then.)
        out, rc = w.run(f"{LPATH} dpkg -i /tmp/apt/suid-probe_1.0_amd64.deb >/dev/null 2>&1; echo installed=$?; /usr/bin/stat -c '%a %U:%G' /usr/bin/suid-probe; "
                        f"sudo -u daemon /usr/bin/suid-probe; {LPATH} dpkg -P suid-probe >/dev/null 2>&1; echo purged=$?; ls /usr/bin/suid-probe 2>&1", timeout=300)
        print(f"     (a package's set-id program, run by daemon: {out.splitlines()[2:3]})")
        assert "installed=0\n6755 root:root\nuid=1(daemon) gid=1(daemon) euid=0(root) egid=0(root) groups=0(root),1(daemon)\n" in out and "purged=0" in out and \
            "cannot access '/usr/bin/suid-probe'" in out, f"a package's set-id program runs with its owner's ids: {out!r}"


@test
def linux_apt_package_accounts_stay_in_ram():
    """A package's postinst adds the system user kappad with useradd (shadow's, the distribution's own tool, which writes /etc/passwd, group and shadow
    itself, beside etcstore), then a resident comes with adduser: the copies etcstore keeps on the HUMANVILLAGE volume hold root and the people (uids 1000 to
    59999) only, neither kappad nor the system accounts linuxroot merged, while the live files keep them all (the lead's rule of 2026-12-01, etcstore.h)"""
    if skip_reason():
        print("SKIP:", skip_reason())
        return
    with AptWorld("t-linux-apt-accounts", volume=True) as w:
        out, rc = w.run(f"{LPATH} dpkg -i /tmp/apt/kappa-daemon_1.0_all.deb 2>&1", timeout=300)
        print("     " + "\n     ".join(out.splitlines()[-3:]))
        m = re.search(r"kappa-daemon postinst: kappad:x:(\d+):(\d+):", out)
        assert rc == 0 and m and int(m.group(1)) < 1000, f"useradd in a postinst adds a system user: {rc} {out!r}"
        out, rc = w.run("adduser -L youmu 2>&1; for f in passwd group shadow; do echo $f=$(grep -c ^kappad: /etc/$f); done")
        assert "youmu joins the Human Village" in out and "passwd=1" in out and "group=1" in out and "shadow=1" in out, f"adduser, and kappad live: {out!r}"
        kept = {f: w.run(f"cat /HumanVillage/.system/etc/{f}")[0] for f in ("passwd", "group", "shadow")}
        print("     kept passwd: " + " ".join(line.split(":")[0] + "=" + line.split(":")[2] for line in kept["passwd"].splitlines() if line.count(":") >= 6))
        ids = {line.split(":")[0]: int(line.split(":")[2]) for line in kept["passwd"].splitlines() if line.count(":") >= 6}
        assert ids.get("root") == 0 and "youmu" in ids and all(i == 0 or 1000 <= i <= 59999 for i in ids.values()), f"the kept passwd: {kept['passwd']!r}"
        gids = {line.split(":")[0]: int(line.split(":")[2]) for line in kept["group"].splitlines() if line.count(":") >= 3}
        assert "shrine" in gids and "youmu" in gids and all(g == 0 or 1000 <= g <= 59999 or n == "shrine" for n, g in gids.items()), f"the kept group: {kept['group']!r}"
        names = [line.split(":")[0] for line in kept["shadow"].splitlines() if ":" in line]
        assert "root" in names and "youmu" in names and "kappad" not in names and "daemon" not in names, f"the kept shadow: {kept['shadow']!r}"
        assert not re.search(r"^(kappad|daemon|bin|nobody|nogroup|_apt):", "\n".join(kept.values()), re.M), f"a system account on the volume: {kept!r}"


@test
def linux_apt_install():
    """apt 2.8 of the Ubuntu in WSL installs from a local repository: apt-get update reads a `deb [trusted=yes] file:` source, apt-cache knows the candidate, a
    native `flock -F` on dpkg's frontend lock keeps apt-get out and apt names the holder's pid, apt-get install pulls in the dependency, runs the maintainer
    scripts, and invoke-rc.d obeys the policy-rc.d that forbids starting services (the service is not started); apt-get check is content, apt-get remove and
    autoremove take both packages away again. apt runs dpkg with a PATH of its own, so apt-get works from the native shell as it is"""
    if skip_reason():
        print("SKIP:", skip_reason())
        return
    with AptWorld("t-linux-apt-install") as w:
        w.run("printf '#!/bin/sh\\nexit 101\\n' > /usr/sbin/policy-rc.d; chmod 755 /usr/sbin/policy-rc.d; "
              "echo 'deb [trusted=yes] file:/tmp/apt/repo ./' > /etc/apt/sources.list.d/local.list")
        t0 = time.time()
        out, rc = w.run("apt-get update 2>&1", timeout=600)
        print(f"     (apt-get update: {time.time() - t0:.1f} s)")
        assert rc == 0 and "Reading package lists... Done" in out, f"apt-get update: {rc} {out!r}"
        out, rc = w.run("apt-cache policy shrine-bell | grep Candidate; apt-cache depends shrine-bell | grep Depends")
        assert "Candidate: 1.0" in out and "Depends: hello-gensokyo" in out, f"apt-cache: {out!r}"
        out, rc = w.run("flock -F /var/lib/dpkg/lock-frontend sleep 6 & holder=$!; sleep 1; apt-get install -y shrine-bell 2>&1; echo status=$? holder=$holder; wait",
                        timeout=120)
        holder = re.search(r"holder=(\d+)", out)
        assert holder and "Could not get lock /var/lib/dpkg/lock-frontend" in out and f"held by process {holder.group(1)}" in out and "status=100" in out, \
            f"apt and a native lock: {out!r}"
        t0 = time.time()
        out, rc = w.run("apt-get install -y shrine-bell 2>&1", timeout=600)
        print(f"     (apt-get install -y shrine-bell: {time.time() - t0:.1f} s)")
        assert rc == 0 and "The following NEW packages will be installed:\n  hello-gensokyo shrine-bell" in out, f"apt-get install: {rc} {out!r}"
        assert "hello-gensokyo postinst: configure" in out and "policy-rc.d denied execution of start." in out, f"the scripts ran, the start was refused: {out!r}"
        out, rc = w.run("ls /tmp/shrine-bell-started 2>&1; dpkg -l shrine-bell hello-gensokyo | grep -c '^ii'; hello-gensokyo; apt-get check 2>&1 | tail -n 1; "
                        "apt-mark showauto")
        assert "cannot access '/tmp/shrine-bell-started'" in out and "\n2\n" in out and "greeting: Reimu" in out and "hello-gensokyo" in out.split()[-1:], \
            f"installed, the service not started, the dependency marked automatic: {out!r}"
        out, rc = w.run("apt-get remove -y shrine-bell 2>&1; apt-get autoremove -y 2>&1; dpkg -l shrine-bell hello-gensokyo 2>&1 | grep -c '^ii'", timeout=600)
        assert "Removing shrine-bell (1.0) ..." in out and "Removing hello-gensokyo (1.0) ..." in out and out.strip().endswith("0"), f"remove and autoremove: {out!r}"
