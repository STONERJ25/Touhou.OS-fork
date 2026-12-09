"""L2 of docs/COMPAT.md: position-independent and dynamically linked Linux programs, run from a Linux distribution that the user provides; and the rules by which
`linuxroot` puts that distribution into the system's own root (docs/UNIFIED_ROOT.md, phase 1B).

The programs are ordinary C built with gcc on a real Linux (tests/linux/src, tools/linux-oracle.py): the test downloads them into the guest from a host HTTP server. What a real
Linux prints for them is stored in tests/linux/golden and compared line by line. The distribution is built from the Ubuntu in WSL by tools/make-linux-root.py, downloaded as a tar
archive, and unpacked by `linuxroot` into / itself, next to TouhouOS's own files: a Linux program runs in the real root like a native one. Nothing of the Linux side (the programs,
the C library, the archive) is committed: it is all built under build/linux-inputs at run time, and without WSL (or a Linux with gcc) these tests print SKIP and pass (the tests
of the unpacking rules make their small archives themselves and always run).

    python tools/qemu-slot.py -- python tests/run_all.py linux_dyn
    LINUX_ONLY=dyn_hello,dyn_dlopen python tests/run_all.py linux_dyn_loader      limits the programs; LINUX_TRACE=1 logs every call; LINUX_LIMIT=300 sets the time limit
"""
import contextlib
import difflib
import io
import os
import re
import shutil
import subprocess
import sys
import tarfile
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import test_shell
from harness import test, Qemu, BUILD, scaled
from case_linux import Inputs, build_inputs, fetch, run, compare_with_linux, TRACE, INPUTS, GOLDEN

ROOT_PROMPT = r"root@gensokyo \S+ # "
TOOLS = Path(__file__).resolve().parent.parent / "tools"


def skip_reason():
    """Why the Linux side cannot be built here (None when it can)."""
    if sys.platform == "win32":
        if not shutil.which("wsl.exe"):
            return "WSL is not installed: the test programs and the Linux root are built with gcc on a Linux"
    elif not shutil.which("gcc"):
        return "gcc is not installed"
    return None


def build_root():
    """build/linux-inputs/linux-root.tar from the Ubuntu in WSL (tools/make-linux-root.py), unless it is newer than the script."""
    tar = INPUTS / "linux-root.tar"
    script = TOOLS / "make-linux-root.py"
    if tar.exists() and tar.stat().st_mtime > script.stat().st_mtime:
        return tar
    r = subprocess.run([sys.executable, str(script)], capture_output=True, text=True)
    assert r.returncode == 0 and tar.exists(), f"building the Linux root failed:\n{r.stdout}\n{r.stderr}"
    return tar


def root_run(vm, cmd, timeout=90):
    """One command line in the guest's root shell: (output, status)."""
    out, rc = test_shell.run(vm, cmd, timeout=timeout, prompt=ROOT_PROMPT)
    return out.replace("\r", ""), rc


def fetch_root(vm, port, name):
    """Downloads build/linux-inputs/NAME into /tmp of the guest (the network comes up a little after the prompt, so it retries) and makes it executable."""
    deadline = time.time() + scaled(180)
    while True:
        out, rc = root_run(vm, f"fetch -q -O /tmp/{name} http://10.0.2.2:{port}/{name}", timeout=180)
        if rc == 0:
            break
        assert time.time() < deadline, f"could not download {name}: {out!r}"
        time.sleep(3)
    root_run(vm, f"chmod +x /tmp/{name}")


class World:
    """A guest booted as root with a network card, the programs downloaded into /tmp and (root=True) the distribution unpacked into / by `linuxroot`.

        with World("t-linux-x", ["dyn_hello"]) as w:
            out, rc = w.run("linux /tmp/dyn_hello")
    """

    def __init__(self, name, files=(), root=True, mem="1G", cmdline="text user=root", extra_files=()):
        self.name, self.files, self.root, self.mem, self.cmdline = name, list(files), root, mem, cmdline
        self.extra = list(extra_files)

    def __enter__(self):
        build_inputs()
        if self.root:
            build_root()
        self.stack = contextlib.ExitStack()
        try:
            self.srv = self.stack.enter_context(Inputs())
            self.vm = self.stack.enter_context(Qemu(cmdline=self.cmdline + TRACE, name=self.name, net="virtio-net-pci", mem=self.mem))
            self.vm.expect(ROOT_PROMPT, timeout=300)
            for n in self.files + self.extra:
                fetch_root(self.vm, self.srv.port, n)
            if self.root:
                fetch_root(self.vm, self.srv.port, "linux-root.tar")
                t0 = time.time()
                out, rc = root_run(self.vm, "linuxroot /tmp/linux-root.tar", timeout=300)
                assert rc == 0, f"linuxroot failed ({rc}): {out}"
                self.unpack_seconds, self.unpack_output = time.time() - t0, out
                root_run(self.vm, "rm /tmp/linux-root.tar")                 # the archive in RAM is not needed any more
        except BaseException:
            self.stack.close()
            raise
        return self

    def __exit__(self, *exc):
        self.stack.close()
        return False

    def run(self, cmd, timeout=90):
        return root_run(self.vm, cmd, timeout=int(os.environ.get("LINUX_LIMIT", timeout)))


def selected(names):
    only = os.environ.get("LINUX_ONLY")
    return [n for n in names if not only or n in only.split(",")]


def compare_all(w, cases, failures):
    """cases: golden name -> (command line, time limit). Runs each and compares it with the stored output of a real Linux."""
    for n in selected(cases):
        cmd, limit = cases[n]
        out, rc = w.run(cmd, timeout=limit)
        try:
            compare_with_linux(n, out, rc)
        except AssertionError as e:
            failures.append(str(e))


# ---------------------------------------------------------------------------------------------------------------------------------------------------------------------
# the loader

@test
def linux_dyn_static_pie():
    """A static-PIE executable (ET_DYN with no interpreter) is mapped at a base of the kernel's choosing, relocates itself, and sees the program headers, the thread-local
    template and the relocated pointers it should: the same output as on a real Linux"""
    if skip_reason():
        print("SKIP:", skip_reason())
        return
    failures = []
    with World("t-linux-spie", ["dyn_hello_spie"], root=False, cmdline="text user=root") as w:
        compare_all(w, {"dyn_hello_spie": ("FOO=bar linux /tmp/dyn_hello_spie alpha beta", 90)}, failures)
    assert not failures, "\n\n".join(failures)


@test
def linux_dyn_loader():
    """Dynamically linked programs from the Linux root: a position-independent executable and a non-PIE executable with an interpreter (ld.so is mapped, relocates itself, maps
    libc.so.6 from the root and hands over), dlopen of a library through LD_LIBRARY_PATH and from the system directories with constructors, destructors and thread-local
    storage, fork + exec and posix_spawn of another dynamic program, system() and popen(): the same output as on a real Linux"""
    if skip_reason():
        print("SKIP:", skip_reason())
        return
    failures = []
    cases = {
        "dyn_hello": ("FOO=bar linux /tmp/dyn_hello alpha beta", 90),
        "dyn_hello_nopie": ("FOO=bar linux /tmp/dyn_hello_nopie alpha beta", 90),
        "dyn_dlopen": ("LD_LIBRARY_PATH=/tmp linux /tmp/dyn_dlopen", 120),
        "dyn_spawn": ("linux /tmp/dyn_spawn", 180),
    }
    with World("t-linux-loader", ["dyn_hello", "dyn_hello_nopie", "dyn_dlopen", "dyn_spawn", "libdynplug.so"]) as w:
        compare_all(w, cases, failures)
    assert not failures, "\n\n".join(failures)


@test
def linux_dyn_ld_debug_shape():
    """LD_DEBUG=libs makes the dynamic linker say what it does: it looks for libc.so.6 in the system directories of the root, initializes it, then the program, and hands
    control over (the lines have the shape of a real Linux's, without the numbers)"""
    if skip_reason():
        print("SKIP:", skip_reason())
        return
    with World("t-linux-lddebug", ["dyn_hello"]) as w:
        out, rc = w.run("LD_DEBUG=libs linux /tmp/dyn_hello 2>&1", timeout=120)
        assert rc == 3, f"status {rc}\n{out}"
        text = re.sub(r"^\s*\d+:\t", "", out, flags=re.M)
        want = ["find library=libc.so.6 [0]; searching", "trying file=/lib/x86_64-linux-gnu/libc.so.6", "calling init: /lib/x86_64-linux-gnu/libc.so.6",
                "initialize program: /tmp/dyn_hello", "transferring control: /tmp/dyn_hello", "calling fini:"]
        at = 0
        for line in want:
            found = text.find(line, at)
            assert found >= 0, f"LD_DEBUG=libs lacks {line!r} (after offset {at}):\n{out}"
            at = found + len(line)
        assert "hello from a dynamic PIE program" in out, out


# ---------------------------------------------------------------------------------------------------------------------------------------------------------------------
# the C library corpus again, dynamically linked

@test
def linux_dyn_glibc_corpus():
    """The programs of the L1 corpus (a tour of the C library, directories, system information), built as dynamically linked PIEs and run from the Linux root: the same output
    as the static ones give on a real Linux"""
    if skip_reason():
        print("SKIP:", skip_reason())
        return
    failures = []
    cases = {"dyn_libc": ("FOO=bar linux /tmp/dyn_libc alpha beta", 180), "dyn_dir": ("linux /tmp/dyn_dir", 180), "dyn_sys": ("linux /tmp/dyn_sys", 180)}
    with World("t-linux-corpus", ["dyn_libc", "dyn_dir", "dyn_sys"]) as w:
        compare_all(w, cases, failures)
    assert not failures, "\n\n".join(failures)


@test
def linux_dyn_signals_and_threads():
    """Signals and POSIX threads through the dynamically linked C library (handlers and frames, the alternate stack, SA_RESTART, pthread_create with dynamic TLS, futexes,
    tgkill): the same output as on a real Linux"""
    if skip_reason():
        print("SKIP:", skip_reason())
        return
    failures = []
    cases = {"dyn_signals": ("linux /tmp/dyn_signals", 300), "dyn_threads": ("linux /tmp/dyn_threads", 300)}
    with World("t-linux-sigthr", ["dyn_signals", "dyn_threads"]) as w:
        for n in selected(cases):
            cmd, limit = cases[n]
            out, rc = w.run(cmd, timeout=limit)
            try:
                kernel = compare_with_linux(n, out, rc, ("[Eiki]",) if n == "dyn_signals" else ())
                if n == "dyn_signals":
                    for what in ("crossed the Boundary at 0x10", "was exorcised by signal 15", "was exorcised by signal 6"):
                        assert any(what in l for l in kernel), f"{n}: the kernel log lacks {what!r}; it had {kernel}"
            except AssertionError as e:
                failures.append(str(e))
    assert not failures, "\n\n".join(failures)


# ---------------------------------------------------------------------------------------------------------------------------------------------------------------------
# memory mapping

@test
def linux_dyn_mmap_tour():
    """The mapping calls of a dynamic linker one by one: private file mappings at offsets, a PROT_NONE reservation filled with MAP_FIXED, partial munmap, mprotect, the flags a
    loader passes, madvise(MADV_DONTNEED) and mremap, and the errors of bad arguments: the same output as on a real Linux"""
    if skip_reason():
        print("SKIP:", skip_reason())
        return
    failures = []
    with World("t-linux-mmap", ["map_tour"], root=False) as w:
        compare_all(w, {"map_tour": ("linux /tmp/map_tour", 120)}, failures)
    assert not failures, "\n\n".join(failures)


# ---------------------------------------------------------------------------------------------------------------------------------------------------------------------
# the shell and the tools of the root, against a real Linux

SCRIPTS = {
    "sh_files": ("files and directories: ls, cp, mv, ln, rm, mkdir, touch, chmod, stat, readlink, cat, dd, od", 180),
    "sh_pipes": ("pipelines, here-documents, redirection, arithmetic, loops, functions, exit statuses, the text tools", 180),
    "sh_env": ("the environment, /proc/self/fd, /dev, /etc/os-release, the paths of the root", 180),
}


@test
def linux_dyn_shell_and_tools():
    """/bin/sh (dash) and /bin/bash with the coreutils, grep and sed of the root run three scripts (files and directories; pipelines and the shell language; the environment,
    /proc and /dev) in a directory the test makes: every line is what the same script prints on a real Linux. A user without privileges can run Linux programs too"""
    if skip_reason():
        print("SKIP:", skip_reason())
        return
    failures = []
    names = selected(SCRIPTS)
    with World("t-linux-shell", [s + ".sh" for s in names], extra_files=["root_paths"]) as w:
        t0 = time.time()
        out, rc = w.run("linux /bin/ls /", timeout=120)
        first_ls = time.time() - t0
        assert rc == 0 and "usr" in out.split() and "lib64" in out.split(), f"linux /bin/ls /: {rc} {out!r}"
        print(f"     (linux /bin/ls /: {first_ls:.1f} s, including the shell round trip; unpacking the root took {w.unpack_seconds:.1f} s)")
        # the distribution's identity is its own /usr/lib/os-release; /etc/os-release is TouhouOS's (rule 4 of docs/UNIFIED_ROOT.md: the archive's copy is never unpacked)
        out, rc = w.run("linux /bin/cat /usr/lib/os-release", timeout=60)
        assert rc == 0 and out.startswith('PRETTY_NAME="Ubuntu'), f"cat /usr/lib/os-release: {rc} {out!r}"
        out, rc = w.run("linux /bin/cat /etc/os-release", timeout=60)
        assert rc == 0 and "\nID=touhouos\n" in out, f"/etc/os-release is the system's: {rc} {out!r}"
        out, rc = w.run("linux /bin/sh -c 'echo $((1+2))'", timeout=60)
        assert rc == 0 and out == "3\n", f"sh -c: {rc} {out!r}"
        for shell in ("/bin/sh", "/bin/bash"):
            for n in names:
                # through a pipe, as the oracle runs it: ls prints one name per line only when its output is not a terminal. The kernel names a call it lacks once on the console
                # ("[Outside World] ... is not implemented", e.g. the socket that the name service switch tries): those lines are set aside.
                cmd = f"rm -rf /tmp/wk; mkdir /tmp/wk; (cd /tmp/wk && linux /usr/bin/env -i PATH=/usr/bin:/bin {shell} /tmp/{n}.sh 2>&1 | cat)"
                out, rc = w.run(cmd, timeout=SCRIPTS[n][1])
                try:
                    compare_with_linux(n, out, rc, ("[Outside World]",))
                except AssertionError as e:
                    failures.append(f"({shell}) {e}")
        # an unprivileged user: the distribution's files are owned by root and readable, /tmp is shared, the user and group names come from the one /etc of the system
        out, rc = w.run("su reimu -c 'linux /usr/bin/id'", timeout=60)
        assert rc == 0 and out.startswith("uid=1000(reimu) gid=1000(reimu)"), f"id as reimu: {rc} {out!r}"
        out, rc = w.run("su reimu -c 'linux /bin/sh -c \"echo x > /etc/passwd\"' 2>&1", timeout=60)
        assert rc != 0 and "ermission denied" in out, f"a user must not write root's /etc/passwd: {rc} {out!r}"
        out, rc = w.run("su reimu -c 'linux /bin/sh -c \"cd /tmp && echo made by reimu > rp_user && ls -l rp_user\"'; ls -l /tmp/rp_user", timeout=60)
        assert rc == 0 and out.count("reimu") >= 2, f"{rc} {out!r}"
    assert not failures, "\n\n".join(failures)


@test
def linux_dyn_interactive_bash():
    """An interactive bash from the Linux root, typed to over the console: readline switches the terminal to its own settings with Linux's struct termios (translated to the
    native one by the Linux personality), echoes what is typed once, edits the line (a backspace takes the last character back), runs the command and gives the prompt back"""
    if skip_reason():
        print("SKIP:", skip_reason())
        return
    with World("t-linux-bash", []) as w:
        vm = w.vm
        vm.send("linux /bin/bash --norc --noprofile\n")
        vm.expect(r"bash-5\.\d+# ", timeout=120)
        mark = len(vm.text())
        vm.send("echo interactive-$((6*7))\n")
        vm.expect(r"\ninteractive-42\r?\n", timeout=60)
        vm.expect(r"bash-5\.\d+# ", timeout=60)
        typed = vm.text()[mark:]
        assert typed.count("echo interactive-") == 1, f"the command line should be echoed once (readline's echo), not twice:\n{typed!r}"
        vm.send("echo abcX\x7fY\n")                             # a backspace (DEL) takes the X back
        vm.expect(r"\nabcY\r?\n", timeout=60)
        vm.expect(r"bash-5\.\d+# ", timeout=60)
        vm.send("exit\n")
        vm.expect(ROOT_PROMPT, timeout=60)


# ---------------------------------------------------------------------------------------------------------------------------------------------------------------------
# the root itself

# What root_paths (tests/linux/src/root_paths.c) prints in the unified root: one tree, the same paths as a native program's. Until phase 1B a Linux program ran in a tree of
# its own on /linux (chroot-like, with five of the machine's directories laid over it); this is the test of the rules that replaced that overlay.
ROOT_RULES = """--- where '..' leads
/.. is the same directory as /
/tmp/.. is the same directory as /
/dev/.. is the same directory as /
/proc/.. is the same directory as /
/etc/../.. is the same directory as /
/usr/bin/../.. is the same directory as /
/tmp/../etc is the same directory as /etc
--- one tree: the distribution's files and TouhouOS's side by side
/usr/bin/ls: exists
/lib64/ld-linux-x86-64.so.2: exists
/HumanVillage: exists
/Hakurei/etc: exists
/ScarletDevilMansion/bin: exists
/BambooForest: exists
/linux: No such file or directory
/dev/null: exists
/proc/self: exists
/bin: a symbolic link to usr/bin
/lib64: a symbolic link to usr/lib64
/home: a directory
/tmp: a directory
/tmp is the same directory as /BambooForest
/home/reimu is the same directory as /HumanVillage/reimu
--- /etc is shared: TouhouOS's files there, the distribution's identity in /usr/lib
/etc/os-release: ID=touhouos
/usr/lib/os-release: ID=ubuntu
/etc/passwd has the people (Reimu Hakurei): yes
/etc/passwd has the distribution's system accounts (daemon): yes
--- the working directory
getcwd at the start: /tmp
/proc/self/cwd: /tmp
after chdir(/etc): /etc
after chdir(..): /
after chdir(../../..): /
after chdir(/HumanVillage/reimu): /HumanVillage/reimu
a relative path: libc.so.6 is here
--- symbolic links are the system's
/tmp/rp_link -> /etc/passwd starts with: root:x:0:0:
--- the machine's own directories
created /tmp/rp_marker: yes
/dev/zero gives 4 bytes
/proc/self/exe: /tmp/root_paths
/proc/uptime can be read: yes
uname: Linux x86_64
"""
# (/tmp and /home are links in the one tree, to /BambooForest and /HumanVillage, and a native program sees them so; a Linux program sees the directories themselves, as on
# Linux and as it saw /tmp in the tree on /linux (kernel/fs/vfs.c, is_shared_place), so getcwd, realpath and /proc/self/exe agree on /tmp/...)


@test
def linux_dyn_root_rules():
    """The unified root as a Linux program sees it (docs/UNIFIED_ROOT.md, phase 1B): one tree, the same as a native program's: ".." at the top is the top, /tmp and /home lead
    into the thematic directories (as directories, the way Linux has them, where a native program sees links), TouhouOS's directories are there, /etc/os-release and /etc/passwd are TouhouOS's (with the distribution's system accounts merged in)
    and the distribution's identity is /usr/lib/os-release, the working directory is kept whatever it is; a native path names the same file for a Linux program; a second
    distribution is refused; and `linuxroot -d` while a program of the distribution runs removes its files, the program goes on to its end, and what starts afterwards is gone"""
    if skip_reason():
        print("SKIP:", skip_reason())
        return
    with World("t-linux-rules", ["root_paths"]) as w:
        print("     " + "\n     ".join(l for l in w.unpack_output.splitlines() if l.startswith("linuxroot: ")))
        out, rc = w.run("cd /tmp && linux /tmp/root_paths", timeout=60)
        assert rc == 0, f"root_paths: {rc}\n{out}"
        if out != ROOT_RULES:
            diff = "\n".join(difflib.unified_diff(ROOT_RULES.splitlines(), out.splitlines(), "the rules", "TouhouOS", lineterm="", n=0))
            raise AssertionError(f"root_paths differs from the rules of the unified root:\n{diff}")
        out, rc = w.run("cat /tmp/rp_marker; ls /HumanVillage /Hakurei | head -3", timeout=30)
        assert rc == 0 and "made by a Linux program" in out and "reimu" in out, f"a native program sees the file the Linux program made in /tmp, and its own directories: {out!r}"
        # the working directory is kept, whatever it is: there is no other tree to move into
        out, rc = w.run("cd /HumanVillage/reimu && linux /bin/pwd", timeout=30)
        assert rc == 0 and out == "/HumanVillage/reimu\n", f"pwd from a native directory: {rc} {out!r}"
        out, rc = w.run("cd /tmp && linux /bin/pwd", timeout=30)
        assert rc == 0 and out == "/tmp\n", f"pwd from /tmp: {rc} {out!r}"
        # a native path is a path for a Linux program too (in the tree on /linux it did not exist); -r changes nothing without a volume on /linux
        out, rc = w.run("linux /ScarletDevilMansion/share/linux-tests/lnx_hello", timeout=30)
        assert rc == 0 and "hello from a Linux program" in out, f"a native path from a Linux program: {rc} {out!r}"
        out, rc = w.run("linux -r /ScarletDevilMansion/share/linux-tests/lnx_hello", timeout=30)
        assert rc == 0 and "hello from a Linux program" in out, f"linux -r: {rc} {out!r}"
        # one distribution at a time
        out, rc = w.run("linuxroot /tmp/nothing.tar", timeout=30)
        assert rc != 0 and "already holds" in out, f"{rc} {out!r}"
        out, rc = w.run("linuxroot", timeout=30)
        assert rc == 0 and "is installed in / from /tmp/linux-root.tar" in out, f"linuxroot says what is installed: {rc} {out!r}"
        # -d while a program of the distribution runs: its files go (as a package removal on Linux), the running dash and sleep keep what they have mapped and end normally,
        # and the next program of the distribution is not found
        out, rc = w.run("linux /bin/sh -c '/bin/sleep 6; echo sleep-ended-with=$?' & sleep 3; linuxroot -d; wait", timeout=90)
        assert "removed" in out and "is gone" in out and "sleep-ended-with=0" in out, f"linuxroot -d while a program runs: {out!r}"
        out, rc = w.run("linuxroot; ls /usr/bin; readlink /usr/bin/sh", timeout=60)
        assert "no Linux root" in out and out.split()[-3:] == ["env", "sh", "/ScarletDevilMansion/bin/gapsh"], f"after linuxroot -d: {out!r}"
        out, rc = w.run("linux /bin/ls /", timeout=30)
        assert rc != 0, f"without a distribution there is no /bin/ls (the native one is TouhouOS's, in /ScarletDevilMansion/bin): {rc} {out!r}"
        out, rc = w.run("grep -c '^daemon:' /etc/passwd", timeout=30)
        assert out.strip() == "0", f"the distribution's accounts went with it: {out!r}"


@test
def linux_dyn_one_tree():
    """What one tree means for a user (docs/UNIFIED_ROOT.md, phase 1B): a program of the distribution typed by name in the native shell is found in /usr/bin and runs; a file
    bash writes in ~ is the file the native cat reads there and the reverse (as reimu, whose ~ is /HumanVillage/reimu = /home/reimu); `ls` in the native shell is TouhouOS's
    and in a bash with the PATH a Linux login gives it is the distribution's; a bash started from the native shell finds the distribution's ls first too, because the kernel
    puts TouhouOS's directories at the end of its PATH (the owner's PATH rule of 2026-12-01; linux_dyn_path_follows_the_personality has the details); and a `#!/bin/sh`
    script run by the native shell runs under the distribution's /bin/sh, with the distribution's tools first"""
    if skip_reason():
        print("SKIP:", skip_reason())
        return
    with World("t-linux-onetree", []) as w:
        out, rc = w.run("which bash; bash -c 'echo bash ${BASH_VERSINFO[0]} runs'", timeout=60)
        assert rc == 0 and out == "/usr/bin/bash\nbash 5 runs\n", f"bash typed by name in the native shell: {rc} {out!r}"
        # ~ is one folder for both
        out, rc = w.run("su reimu -c 'bash -c \"cd; pwd; echo written by bash > from_bash.txt\"'; cat /HumanVillage/reimu/from_bash.txt /home/reimu/from_bash.txt", timeout=60)
        assert out == "/HumanVillage/reimu\nwritten by bash\nwritten by bash\n", f"a file bash writes in ~, read by the native cat: {rc} {out!r}"
        out, rc = w.run("su reimu -c 'echo written by gapsh > ~/from_gapsh.txt'; su reimu -c 'bash -c \"cat ~/from_gapsh.txt; /usr/bin/stat -c %U ~/from_gapsh.txt\"'", timeout=60)
        assert out == "written by gapsh\nreimu\n", f"a file the native shell writes in ~, read by bash: {rc} {out!r}"
        # ls: TouhouOS's in the native shell, the distribution's in bash with a Linux PATH
        out, rc = w.run("which ls; ls -d /usr", timeout=30)
        assert out == "/ScarletDevilMansion/bin/ls\n/usr\n", f"ls in the native shell: {rc} {out!r}"
        out, rc = w.run("env -i PATH=/usr/bin:/bin bash -c 'type -P ls; ls --version | head -1'", timeout=60)
        assert out.startswith("/usr/bin/ls\nls (GNU coreutils) "), f"ls in bash with a Linux PATH: {rc} {out!r}"
        out, rc = w.run("bash -c 'echo \"$PATH\"; type -P ls'", timeout=60)
        print(f"     (PATH of a bash started from the native shell: {out.splitlines()[0] if out else '?'})")
        assert out == "/usr/bin:/usr/sbin:/ScarletDevilMansion/bin:/ScarletDevilMansion/sbin\n/usr/bin/ls\n", \
            f"a bash started from the native shell gets the distribution's directories first (the PATH rule, UNIFIED_ROOT.md): {rc} {out!r}"
        # #!/bin/sh is the distribution's dash now: the shell reads /proc/self/stat itself and sees the Linux format "PID (s_who.sh) ..." (a script's comm is its own name, as
        # on Linux); the fallback, TouhouOS's shell, would see the native format, whose second field is a number
        w.run("printf '#!/bin/sh\\nread -r a b c < /proc/self/stat; echo \"$b\"\\n' > /tmp/s_who.sh && chmod +x /tmp/s_who.sh")
        out, rc = w.run("/tmp/s_who.sh", timeout=60)
        assert (out, rc) == ("(s_who.sh)\n", 0), f"a #!/bin/sh script run by the native shell: {rc} {out!r}"
        # ... and the dash that runs it has the distribution's directories first in its PATH (the interpreter decides the personality, and so the PATH): a command by name is
        # the distribution's, as it is with a Linux PATH (before the owner's PATH rule the first line said Gensokyo)
        w.run("printf '#!/bin/sh\\nuname -s\\n/bin/uname -s\\n' > /tmp/s_uname.sh && chmod +x /tmp/s_uname.sh")
        out, rc = w.run("/tmp/s_uname.sh; env -i PATH=/usr/bin:/bin /tmp/s_uname.sh", timeout=60)
        assert (out, rc) == ("Linux\nLinux\nLinux\nLinux\n", 0), f"a #!/bin/sh script's uname, with the native PATH and with a Linux one: {rc} {out!r}"


@test
def linux_dyn_path_follows_the_personality():
    """The owner's PATH rule of 2026-12-01 (docs/UNIFIED_ROOT.md, the one exception to rule 5; docs/COMPAT.md): when execve changes the personality the kernel reorders the
    first PATH= of the new program's environment, TouhouOS's own directories (/ScarletDevilMansion/bin and sbin) to the end for a Linux program and to the front for a
    native one, every other entry keeping its order; same-personality execs, a PATH without those directories and the rest of the environment are untouched; a script
    follows its interpreter, and `linux PROGRAM` (a setabi switch) counts the same"""
    if skip_reason():
        print("SKIP:", skip_reason())
        return
    native, linux = "PATH=/ScarletDevilMansion/bin:/ScarletDevilMansion/sbin:/usr/bin:/usr/sbin", "PATH=/usr/bin:/usr/sbin:/ScarletDevilMansion/bin:/ScarletDevilMansion/sbin"
    with World("t-linux-path", []) as w:
        cases = [
            ("env | grep ^PATH=", native, "native to native (TouhouOS's env): untouched"),
            ("/usr/bin/env | grep ^PATH=", linux, "native to Linux (GNU env): TouhouOS's directories at the end"),
            ("linux /usr/bin/env | grep ^PATH=", linux, "`linux PROGRAM` (setabi) counts the same"),
            ("bash -c '/ScarletDevilMansion/bin/env' | grep ^PATH=", native, "bash running a native tool gives it TouhouOS's directories first again"),
            ("bash -c 'PATH=/usr/bin:/ScarletDevilMansion/bin:/bin; /ScarletDevilMansion/bin/env' | grep ^PATH=", "PATH=/ScarletDevilMansion/bin:/usr/bin:/bin",
             "Linux to native: TouhouOS's directories to the front, the rest in their order"),
            ("bash -c 'gapsh -c \"echo PATH=\\$PATH\"'", native, "a native program bash finds by name"),
            ("bash -c 'PATH=/ScarletDevilMansion/bin:/usr/bin; /usr/bin/env' | grep ^PATH=", "PATH=/ScarletDevilMansion/bin:/usr/bin", "Linux to Linux: untouched"),
            ("env PATH=/usr/bin:/bin /usr/bin/env | grep ^PATH=", "PATH=/usr/bin:/bin", "a PATH without TouhouOS's directories: untouched"),
            ("env PATH=/ScarletDevilMansion/bin/:/opt/x::/usr/bin /usr/bin/env | grep ^PATH=", "PATH=/opt/x::/usr/bin:/ScarletDevilMansion/bin/",
             "an empty entry and a trailing slash: the same entries, the same length"),
            ("printf '#!/bin/sh\\necho PATH=$PATH\\n' > /tmp/p.sh; chmod +x /tmp/p.sh; /tmp/p.sh", linux, "a #!/bin/sh script follows its interpreter (dash)"),
            ("printf '#!/ScarletDevilMansion/bin/gapsh\\necho PATH=$PATH\\n' > /tmp/n.sh; chmod +x /tmp/n.sh; bash -c /tmp/n.sh", native,
             "a native script started by bash follows its interpreter (gapsh)"),
            ("env | grep -v ^PATH= | grep -v ^_= | sort > /tmp/e1; /usr/bin/env | grep -v ^PATH= | grep -v ^_= | sort > /tmp/e2; diff /tmp/e1 /tmp/e2 && "
             "echo the rest is the same", "the rest is the same", "nothing else in the environment changes"),
        ]
        problems = []
        for cmd, want, what in cases:
            out, rc = w.run(cmd, timeout=60)
            got = out.strip().splitlines()[-1] if out.strip() else ""
            print(f"     {what}: {got}")
            if got != want:
                problems.append(f"{what}: {cmd!r} gave {out!r}, wanted {want!r}")
        assert not problems, "\n".join(problems)


# ---------------------------------------------------------------------------------------------------------------------------------------------------------------------
# the unpacking rules (docs/UNIFIED_ROOT.md, phase 1B), with a small distribution made here: no WSL needed

MTIME = 1767225600
D, L, H, C = tarfile.DIRTYPE, tarfile.SYMTYPE, tarfile.LNKTYPE, tarfile.CHRTYPE
# the accounts of the small distribution, and what becomes of each against TouhouOS's (root, reimu..sumireko 1000-1003; groups root, shrine 100, one per person)
DIST_PASSWD = (b"root:x:0:0:root:/root:/bin/bash\n"                                    # root is TouhouOS's
               b"daemon:x:1:1:daemon:/usr/sbin:/usr/sbin/nologin\n"                    # added
               b"bin:x:2:2:bin:/bin:/usr/sbin/nologin\n"                               # added
               b"reimu:x:3:3:a name TouhouOS has:/nonexistent:/usr/sbin/nologin\n"     # skipped: the name is TouhouOS's
               b"lurker:x:7:100:in group 100:/nonexistent:/usr/sbin/nologin\n"         # skipped: its group, gid 100, is TouhouOS's shrine
               b"person:x:1000:1000:a person:/home/person:/bin/bash\n"                 # not a system account (and uid 1000 is reimu's)
               b"nobody:x:65534:65534:nobody:/nonexistent:/usr/sbin/nologin\n")        # added
DIST_GROUP = (b"root:x:0:\ndaemon:x:1:\nbin:x:2:\n"
              b"reimu:x:3:\n"                                                          # skipped: the name is TouhouOS's
              b"audio:x:29:daemon,reimu,nobody\n"                                      # added with the members that come with it: daemon,nobody
              b"users:x:100:person\n"                                                  # skipped: gid 100 is shrine's
              b"nogroup:x:65534:\nperson:x:1000:\n")


def entry(name, type_=tarfile.REGTYPE, data=b"", mode=0o644, link="", uid=0, gid=0):
    return (name, type_, data, mode, link, uid, gid)


def tar_bytes(entries, gz, fmt=tarfile.GNU_FORMAT):
    """A tar archive (GNU format unless fmt says otherwise; gzip-compressed with gz) of entries made by entry()."""
    buf = io.BytesIO()
    with tarfile.open(fileobj=buf, mode="w:gz" if gz else "w", format=fmt) as tf:
        for name, type_, data, mode, link, uid, gid in entries:
            ti = tarfile.TarInfo(name)
            ti.type, ti.mode, ti.mtime, ti.size, ti.linkname, ti.uid, ti.gid = type_, mode, MTIME, len(data), link, uid, gid
            tf.addfile(ti, io.BytesIO(data) if data else None)
    return buf.getvalue()


LONG = "usr/lib/" + "d" * 90 + "/" + "f" * 90


def testix(merged=True):
    """A small distribution, "testix", with an entry of every kind the rules decide about. merged=False: /bin is a directory in it, as before the usr merge."""
    top = [entry(n, L, link="usr/" + n) for n in ("bin", "sbin", "lib", "lib64")] if merged else [entry("bin/", D, mode=0o755), entry("bin/ls", data=b"x\n", mode=0o755)]
    return top + [
        entry("lib32", L, link="usr/lib32"),                                           # a link at the top into usr/: the distribution's
        entry("usr/", D, mode=0o755), entry("usr/bin/", D, mode=0o755),
        entry("usr/bin/tool", data=b"#!/bin/sh\necho tool\n", mode=0o755),
        entry("usr/bin/tool-link", L, link="tool"),
        entry("usr/bin/tool-hard", H, link="usr/bin/tool"),
        entry("usr/bin/dash", data=b"not a shell\n", mode=0o755),
        entry("usr/bin/sh", L, link="dash"),                                           # replaces TouhouOS's fallback /usr/bin/sh
        entry("usr/bin/env", data=b"not env\n", mode=0o755),                           # replaces the fallback /usr/bin/env
        entry("usr/bin/suid-tool", data=b"x\n", mode=0o4755),
        entry("usr/bin/sgid-tool", data=b"x\n", mode=0o2755),
        entry("usr/lib32/", D, mode=0o755),
        entry("usr/lib/os-release", data=b'NAME="Testix"\nID=testix\n'),
        entry(LONG, data=b"a long name\n", mode=0o600),
        entry("usr/share/private/", D, mode=0o750),
        entry("usr/share/private/daemons-file", data=b"daemon's\n", mode=0o640, uid=1, gid=1),
        entry("usr/share/peoples-file", data=b"1000's\n", mode=0o6644, uid=1000, gid=1000),   # uid 1000 is "person" here and reimu in TouhouOS: root's, and
                                                                                       # so its set-id bits go (a clash of numbers never makes a set-user-ID root file)
        entry("./usr/share/dotted", data=b"a name as `tar -C DIR .` writes it\n"),
        entry("usr/zero", C, mode=0o666),
        entry("etc/", D, mode=0o755),
        entry("etc/passwd", data=DIST_PASSWD), entry("etc/group", data=DIST_GROUP), entry("etc/shadow", data=b"root:*:20000:0:99999:7:::\n", mode=0o640),
        entry("etc/hostname", data=b"testix\n"), entry("etc/hosts", data=b"127.0.0.1 testix\n"), entry("etc/resolv.conf", data=b"nameserver 1.2.3.4\n"),
        entry("etc/os-release", L, link="../usr/lib/os-release"), entry("etc/motd", data=b"welcome to testix\n"),
        entry("etc/nsswitch.conf", data=b"passwd: files\n"), entry("etc/profile", data=b"# testix profile\n"),
        entry("var/lib/dpkg/status", data=b"Package: testix\n"), entry("var/tmp/", D, mode=0o1777),
        entry("opt/app/run", data=b"opt\n", mode=0o755), entry("srv/", D, mode=0o755),
        # never written
        entry("home/reimu/planted", data=b"planted\n"), entry("root/.profile", data=b"planted\n"), entry("tmp/planted", data=b"planted\n"),
        entry("dev/null", C, mode=0o666), entry("proc/", D, mode=0o555), entry("run/", D), entry("boot/vmlinuz", data=b"kernel\n"), entry("mnt/", D),
        entry("media/", D), entry("HumanVillage/reimu/planted", data=b"planted\n"), entry("Hakurei/etc/sudoers", data=b"ALL ALL=(ALL) NOPASSWD: ALL\n"),
        entry("ScarletDevilMansion/bin/ls", data=b"planted\n", mode=0o755), entry("init", data=b"planted\n", mode=0o755),
    ]


# what must come back exactly after `linuxroot -d`: the top and the directories a distribution writes into, the shared files and TouhouOS's own settings, the fallbacks
SNAPSHOT = ("ls -A / /usr /usr/bin /usr/lib /usr/lib64 /usr/sbin /etc /var /Hakurei/etc /ScarletDevilMansion/bin | md5sum; "
            "cat /etc/passwd /etc/group /etc/shadow /etc/hostname /etc/hosts /etc/os-release /etc/motd /Hakurei/etc/sudoers /Hakurei/etc/profile; "
            "readlink /usr/bin/sh /usr/bin/env /bin /lib64 /ScarletDevilMansion/bin/ls")
STAT = re.compile(r"File: (\S+)\n  Size: \d+\tBlocks: \d+\tInode: \d+\tLinks: (\d+)\n  Mode: \((\d{4})/\S+\)\tUid: \((\d+)/[^)]*\)\tGid: \((\d+)/")


@test
def linux_dyn_linuxroot_rules():
    """`linuxroot` by the rules of docs/UNIFIED_ROOT.md, phase 1B, with a small distribution made here and kept on the HUMANVILLAGE volume, as the Dell keeps its archive: an
    archive without merged /usr is refused before anything is written; the distribution's files land in usr/ var/ opt/ srv/ etc/ (modes, links, a hard link, a long name, a link
    at the top into usr/), the fallbacks are replaced, set-id bits stay on root's files and go on a file whose owner had to be replaced (since 2026-12-08: the kernel
    honours them for Linux programs too), a device node is skipped with a line, the shared files of /etc and everything outside
    the distribution's places (homes, /root, /tmp, /boot, the thematic directories, a file at the top) are untouched; the system accounts are merged where name and id are free
    (the skipped ones are named), with group members cut to the distribution's own and owners mapped to them; the manifest lists it all; the volume never keeps a
    distribution account (adduser and etckeep save write the people only); `linuxroot -d` takes away exactly that, keeps a directory that holds a file of someone else's,
    and leaves the system as it was, the fallbacks back"""
    from case_storage import Image, hv_part, MIB
    from case_etc import boot, say
    # the distribution in POSIX pax format (the long name travels in an extended header), the refused one in GNU format; the roots of make-linux-root.py are GNU ones
    archives = {"/testix.tar.gz": tar_bytes(testix(), True, tarfile.PAX_FORMAT), "/unmerged.tar": tar_bytes(testix(merged=False), False)}
    with Image("unify-linuxroot", 64 * MIB, [hv_part(archives)]) as img:
        with boot(img, name="t-linux-rootrules") as (g, vm):
            before = say(g, SNAPSHOT)
            g.fails("linuxroot", "no Linux root")
            # the archive without merged /usr: refused, nothing written
            out = g.fails("linuxroot /HumanVillage/unmerged.tar 2>&1", r"not laid out with merged /usr \(bin is a directory in it\)")
            assert "nothing was written" in out, out
            assert say(g, SNAPSHOT) == before, "the refused archive changed something"
            g.fails("ls /var/lib/touhouos")

            out = say(g, "linuxroot /HumanVillage/testix.tar.gz 2>&1", timeout=120)
            print("     " + "\n     ".join(out.splitlines()))
            for want in ("linuxroot: skipped usr/zero: a device node or a pipe cannot be unpacked",
                         "linuxroot: left out, shared with TouhouOS (docs/UNIFIED_ROOT.md, rule 4): etc/passwd etc/group etc/shadow etc/hostname etc/hosts etc/resolv.conf "
                         "etc/os-release etc/motd",
                         "linuxroot: left out, never written by a distribution: home root tmp dev proc run boot mnt media HumanVillage Hakurei ScarletDevilMansion init (13 entries)",
                         "linuxroot: /usr/bin/sh /usr/bin/env: the distribution's now",
                         "accounts added in RAM only (never kept on the HUMANVILLAGE volume): 3 users, daemon bin nobody; 4 groups, daemon bin audio nogroup",
                         "linuxroot: accounts skipped: group reimu (the name is TouhouOS's, gid 1000), group users (gid 100 is shrine's), user reimu (the name is TouhouOS's, "
                         "uid 1000), user lurker (its group, gid 100, is TouhouOS's shrine)",
                         "linuxroot: /HumanVillage/testix.tar.gz unpacked into /: 15 files, 3 symbolic links, 11 directories,",
                         "set-id files kept: 2, set-id bits dropped: 1"):
                assert want in out, f"the summary lacks {want!r}:\n{out}"
            # the files: modes, owners, links, the hard link (two links to one file), the long name
            st = {m[0]: m[1:] for m in STAT.findall(say(g, "stat /usr/bin/tool /usr/bin/tool-hard /usr/bin/suid-tool /usr/bin/sgid-tool /usr/share/private /var/tmp "
                                                          "/usr/share/private/daemons-file /usr/share/peoples-file /opt /opt/app/run"))}
            want = {"/usr/bin/tool": ("2", "0755", "0", "0"), "/usr/bin/tool-hard": ("2", "0755", "0", "0"), "/usr/bin/suid-tool": ("1", "4755", "0", "0"),
                    "/usr/bin/sgid-tool": ("1", "2755", "0", "0"), "/usr/share/private": ("2", "0750", "0", "0"), "/var/tmp": ("2", "1777", "0", "0"),
                    "/usr/share/private/daemons-file": ("1", "0640", "1", "1"), "/usr/share/peoples-file": ("1", "0644", "0", "0"), "/opt/app/run": ("1", "0755", "0", "0")}
            for p, w in want.items():
                assert st.get(p) == w, f"{p}: (links, mode, uid, gid) {st.get(p)}, wanted {w}"
            assert say(g, f"cat /usr/bin/tool-hard /{LONG} /usr/bin/env /usr/lib/os-release /etc/nsswitch.conf /etc/profile /var/lib/dpkg/status /usr/share/dotted") == \
                "#!/bin/sh\necho tool\na long name\nnot env\nNAME=\"Testix\"\nID=testix\npasswd: files\n# testix profile\nPackage: testix\na name as `tar -C DIR .` writes it"
            assert say(g, "readlink /usr/bin/tool-link; readlink /lib32; readlink /usr/bin/sh") == "tool\nusr/lib32\ndash"
            # untouched: the shared files, TouhouOS's own settings, everything outside the distribution's places
            out, rc = g.run("ls -d /usr/zero /home/reimu/planted /root/.profile /tmp/planted /boot /media /HumanVillage/reimu/planted /init 2>&1")
            assert rc != 0 and out.count("No such file") == 8, f"never written: {out!r}"
            run_entries = set(say(g, "ls -A /run").split())                       # since Wayland's W0 every session has its /run/user/UID (2026-12-08)
            assert run_entries <= {"user"}, f"/run is the kernel's own and the sessions', and the archive's run/ put nothing into it: {sorted(run_entries)}"
            shared = say(g, "cat /etc/hostname /etc/hosts /etc/os-release /etc/motd /Hakurei/etc/sudoers /Hakurei/etc/profile")
            assert "testix" not in shared and "NOPASSWD: ALL" not in shared and "ID=touhouos" in shared, shared
            out, rc = g.run("cat /etc/resolv.conf 2>&1")                              # (no network card here: the system has none, and the archive's is not written either)
            assert "1.2.3.4" not in out, f"resolv.conf is the system's: {out!r}"
            assert say(g, "readlink /ScarletDevilMansion/bin/ls") == before.split("\n")[-1], "TouhouOS's ls is untouched"
            # the accounts
            assert say(g, "grep -E '^(daemon|bin|reimu|lurker|person|nobody):' /etc/passwd") == (
                "reimu:x:1000:1000:Reimu Hakurei:/HumanVillage/reimu:/ScarletDevilMansion/bin/gapsh\n"
                "daemon:x:1:1:daemon:/usr/sbin:/usr/sbin/nologin\nbin:x:2:2:bin:/bin:/usr/sbin/nologin\nnobody:x:65534:65534:nobody:/nonexistent:/usr/sbin/nologin")
            assert say(g, "grep -E '^(daemon|bin|nobody):' /etc/shadow") == "daemon:!:19000:0:99999:7:::\nbin:!:19000:0:99999:7:::\nnobody:!:19000:0:99999:7:::"
            groups = say(g, "grep -E '^(daemon|bin|reimu|audio|users|nogroup|shrine):' /etc/group")
            assert groups == "reimu:x:1000:reimu\nshrine:x:100:reimu,marisa,sakuya\ndaemon:x:1:\nbin:x:2:\naudio:x:29:daemon,nobody\nnogroup:x:65534:", groups
            assert say(g, "ls -l /usr/share/private/daemons-file").split()[2:4] == ["daemon", "daemon"]
            # the manifest
            man = say(g, "cat /var/lib/touhouos/linuxroot.manifest")
            lines = man.split("\n")
            assert lines[0] == "# linuxroot manifest 1" and lines[-1] == "done 15 3 11 3 4", (lines[:3], lines[-3:])
            for want in ("archive /HumanVillage/testix.tar.gz", "link /lib32", "file /usr/bin/tool", "file /usr/bin/tool-hard", "file /usr/share/dotted", "fallback /usr/bin/sh", "fallback /usr/bin/env",
                         "link /usr/bin/sh", "file /usr/bin/env", "dir /opt", "dir /var/tmp", "dir /var/lib", "dir /var/lib/touhouos", f"file /{LONG}", "user daemon 1",
                         "user nobody 65534", "group audio 29", "group nogroup 65534"):
                assert want in lines, f"the manifest lacks {want!r}:\n{man}"
            listed = [l for l in lines if not l.startswith("archive ")]
            assert not [l for l in listed if any(s in l for s in ("/etc/passwd", "/etc/group", "/etc/hostname", "/home", "/HumanVillage", "planted", "/usr/zero", "reimu"))], man
            out = say(g, "linuxroot; su reimu -c linuxroot")
            assert out.count("a Linux distribution is installed in / from /HumanVillage/testix.tar.gz") == 2 and "3 users and 4 groups added" in out, out
            g.fails("linuxroot /HumanVillage/testix.tar.gz 2>&1", r"/ already holds a Linux distribution, from /HumanVillage/testix.tar.gz")
            g.fails("su reimu -c 'linuxroot -d' 2>&1", "only root may")
            # the volume never keeps a distribution account: adduser and etckeep save keep the people only, the live files keep both
            assert "youmu joins the Human Village" in say(g, "adduser -L -c 'Youmu Konpaku' youmu")
            say(g, "etckeep save group")
            kept = say(g, "cat /HumanVillage/.system/etc/passwd /HumanVillage/.system/etc/group /HumanVillage/.system/etc/shadow")
            assert "youmu:x:" in kept and "reimu:x:1000" in kept and not re.search(r"^(daemon|bin|nobody|audio|nogroup):", kept, re.M), f"kept on the volume:\n{kept}"
            assert re.search(r"^daemon:", say(g, "cat /etc/passwd"), re.M) and re.search(r"^youmu:", say(g, "cat /etc/passwd"), re.M)
            assert "youmu has left the Human Village" in say(g, "deluser youmu")
            say(g, "rm -rf /HumanVillage/youmu; echo mine > /usr/share/private/mine")

            # -d: exactly what the manifest lists, a directory that holds someone else's file stays
            out = say(g, "linuxroot -d 2>&1", timeout=120)
            print("     " + "\n     ".join(out.splitlines()))
            assert "removed 18 files and links, 9 directories, 3 users and 4 groups of /HumanVillage/testix.tar.gz" in out, out
            assert "kept, because they hold something linuxroot did not unpack: /usr/share/private /usr/share" in out, out
            assert say(g, "cat /usr/share/private/mine") == "mine"
            say(g, "rm /usr/share/private/mine; rmdir /usr/share/private /usr/share")
            assert say(g, SNAPSHOT) == before, "linuxroot -d did not bring the system back as it was"
            g.fails("linuxroot", "no Linux root")
            say(g, "printf '#!/bin/sh\\necho fallback-ok\\n' > /tmp/s.sh; chmod +x /tmp/s.sh")
            assert say(g, "/tmp/s.sh") == "fallback-ok", "a #!/bin/sh script runs TouhouOS's shell again"
            g.poweroff()
        img.check()


