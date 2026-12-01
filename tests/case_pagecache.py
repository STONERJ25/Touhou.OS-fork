"""The page cache and the shared zero page (docs/PAGECACHE.md). Guest programs: user/test/pctest.c (/ScarletDevilMansion/lib/kernel-tests, native) and tests/linux/src/pc_map.c
(a static glibc program compared with what a real Linux prints, tests/linux/golden/pc_map.txt).
Run with `python tools/qemu-slot.py --slots 2 -- python tests/run_all.py pagecache_`.

What fails without the cache: the memory a living copy of a program costs (pagecache_native_copies_share_text, pagecache_linux_dynamic_copies: every copy reads its own
text and libc.so.6 with pagecache=off), a read of fresh memory that costs nothing (pagecache_zero_page, zeropage=off), the fills and hits of a FAT file and the pages a
full machine gets back from it (pagecache_fat_file_and_pressure), and what a private mapping shows after write() and a MAP_SHARED writer (pagecache_linux_facts: a
mapping filled when it was made keeps the old bytes, a real Linux shows the new ones). pagecache_python_start measures the start of the real Python both ways.
The tests of the Linux root (dynamic copies, Python) need WSL for the root and print SKIP without it."""
import re
import time

import test_shell
from harness import test, Qemu

PROMPT = test_shell.PROMPT
ROOT_PROMPT = r"root@gensokyo \S+ # "
TESTS_DIR = "/ScarletDevilMansion/lib/kernel-tests"


def kstats(vm, prompt=PROMPT):
    out, st = test_shell.run(vm, "cat /proc/kstats", prompt=prompt)
    assert st == 0, out
    return {m.group(1): int(m.group(2)) for m in re.finditer(r"^(\w+) (\d+)$", out, re.M)}


def procfile(vm, name, prompt=PROMPT):
    out, st = test_shell.run(vm, f"cat /proc/{name}", prompt=prompt)
    assert st == 0, out
    return {m.group(1): int(m.group(2)) for m in re.finditer(r"^(\w+): (\d+)", out, re.M)}


def pctest(vm, args, timeout=240, prompt=PROMPT):
    out, st = test_shell.run(vm, f"{TESTS_DIR}/pctest {args}", timeout=timeout, prompt=prompt)
    nums = {m.group(1): int(m.group(2)) for m in re.finditer(r"(\w+)=(-?\d+)", out)}
    return out, st, nums


# ---------------------------------------------------------------------------------------------------------------------------------------------------------------------
# the zero page

def zero_scan(cmdline, name):
    with Qemu(cmdline=cmdline, mem="256M", name=name) as vm:
        vm.expect(PROMPT, timeout=90)
        out, st, nums = pctest(vm, "zero 64")
        assert st == 0 and "PCTEST zero ok" in out, out
        assert kstats(vm)["warnings"] == 0
        return nums["cost_kb"]


@test
def pagecache_zero_page():
    """A read of every page of 64 MiB of fresh anonymous memory sees zeros and costs almost nothing (the shared zero page; the page tables are what is left); a write to
    one page gets a page of its own. With zeropage=off the same read costs the whole 64 MiB."""
    on = zero_scan("text", "t-pc-zero-on")
    off = zero_scan("text zeropage=off", "t-pc-zero-off")
    print(f"    reading 64 MiB of fresh memory: {on} kB with the zero page, {off} kB without")
    assert on < 1024 <= 60 * 1024 <= off, (on, off)


# ---------------------------------------------------------------------------------------------------------------------------------------------------------------------
# native programs: the text of a program is shared by every process that runs it

def copies_cost(cmdline, name, n=8):
    """Free memory that one living copy of a native program costs (kappabox `sleep`), measured over n copies at once."""
    with Qemu(cmdline=cmdline, mem="256M", name=name) as vm:
        vm.expect(PROMPT, timeout=90)
        test_shell.run(vm, "/ScarletDevilMansion/bin/sleep 0")                                          # once, so that the first copy finds what a later run would
        f0 = procfile(vm, "oom")["free_pages"]
        test_shell.run(vm, "/ScarletDevilMansion/bin/sleep 120 & true")
        time.sleep(1)
        f1 = procfile(vm, "oom")["free_pages"]
        for _ in range(n - 1):
            test_shell.run(vm, "/ScarletDevilMansion/bin/sleep 120 & true")
        time.sleep(2)
        f2 = procfile(vm, "oom")["free_pages"]
        pc = procfile(vm, "pagecache")
        assert kstats(vm)["warnings"] == 0
        return (f0 - f1) * 4, (f1 - f2) * 4 // (n - 1), pc


@test
def pagecache_native_copies_share_text():
    """Eight copies of a native program (/ScarletDevilMansion/bin/sleep: the kappabox multicall binary, several MiB of text) alive at once: with the page cache a copy costs its stack,
    its data and its page tables, the text is the file's pages shared by all of them; with pagecache=off every copy reads the whole program again."""
    first_on, extra_on, pc = copies_cost("text", "t-pc-copies-on")
    first_off, extra_off, _ = copies_cost("text pagecache=off", "t-pc-copies-off")
    print(f"    a copy of /ScarletDevilMansion/bin/sleep: first {first_on} kB, each extra {extra_on} kB with the page cache; first {first_off} kB, each extra {extra_off} kB with pagecache=off")
    assert pc["fs_pages"] > 0, pc                                                    # the text came from tmpfs's own pages
    assert extra_on * 4 < extra_off, (extra_on, extra_off)


# ---------------------------------------------------------------------------------------------------------------------------------------------------------------------
# a file system without pages of its own (FAT): the per-file table, and what memory pressure takes back

@test
def pagecache_fat_file_and_pressure():
    """The boot ESP (FAT, read-only) holds initrd.img (about 11 MB): a private mapping of it fills the cache through the FAT driver's read, a second mapping finds every
    page there (hits), a private write does not reach the file. The pages stay cached when nobody maps them; then a program takes all the free memory above the reserve
    and 1500 pages more: those come from the cache (pagecache_shrink), nobody is killed, and the cached pages that are left are still right."""
    P = ROOT_PROMPT
    with Qemu(cmdline="text user=root", mem="256M", name="t-pc-fat") as vm:
        vm.expect(P, timeout=90)
        out, st = test_shell.run(vm, "mkdir -p /tmp/esp && mount -t fat32 -r /dev/sda1 /tmp/esp || mount -t fat32 -r /dev/sda /tmp/esp; ls -l /tmp/esp", prompt=P)
        assert "initrd.img" in out, out
        out, st, nums = pctest(vm, "file /tmp/esp/initrd.img", timeout=300, prompt=P)
        assert st == 0 and "PCTEST file ok" in out, out
        assert nums["fills"] >= nums["pages"] - 2 and nums["hits"] >= nums["pages"] - 2, nums
        assert procfile(vm, "pagecache", prompt=P)["files"] == 0                     # the cache of a file on a disk goes with its last open or mapping
        test_shell.run(vm, f"{TESTS_DIR}/pctest hold /tmp/esp/initrd.img 600 & true", prompt=P)
        deadline = time.time() + 120
        while True:
            pc = procfile(vm, "pagecache", prompt=P)
            if pc["cached_pages"] >= 2500 or time.time() > deadline:
                break
            time.sleep(1)
        assert pc["cached_pages"] >= 2500 and pc["unmapped_pages"] >= 2500, pc
        before = kstats(vm, prompt=P)
        out, st, nums = pctest(vm, "pressure 1500", timeout=300, prompt=P)
        after = kstats(vm, prompt=P)
        print(f"    FAT file: {pc['cached_pages']} pages cached; the full machine took {nums.get('shrunk')} of them back")
        assert st == 0 and "PCTEST pressure ok" in out, out
        assert nums["shrunk"] >= 1500, nums
        assert after["oom_kills"] == before["oom_kills"] and after["warnings"] == 0, (before, after)
        out, st, nums = pctest(vm, "file /tmp/esp/initrd.img", timeout=300, prompt=P)    # what is left of the cache and what is read again agree
        assert st == 0 and "PCTEST file ok" in out, out
        test_shell.run(vm, "umount /tmp/esp", prompt=P)


# ---------------------------------------------------------------------------------------------------------------------------------------------------------------------
# against a real Linux (static glibc program, tests/linux/src/pc_map.c)

def pc_map_run(cmdline, name):
    """pc_map twice in one guest (the first warms the slabs up): the second run's output, status, the kstats around it and its PCSTAT numbers."""
    from case_linux import Inputs, build_inputs, fetch, run
    build_inputs()
    with Inputs() as srv, Qemu(cmdline=cmdline, mem="256M", name=name, net="virtio-net-pci") as vm:
        vm.expect(PROMPT, timeout=300)
        fetch(vm, srv.port, "pc_map")
        run(vm, "PC_STATS=1 linux /tmp/pc_map", timeout=300)
        before = kstats(vm)
        out, rc = run(vm, "PC_STATS=1 linux /tmp/pc_map", timeout=300)
        after = kstats(vm)
        stats = {m.group(1): int(m.group(2)) for m in re.finditer(r"^PCSTAT (\w+)=(-?\d+)$", out, re.M)}
        return out, rc, before, after, stats


@test
def pagecache_linux_facts():
    """pc_map (Linux, glibc): a private file mapping shows what write() and a MAP_SHARED writer put into the file until it writes the page itself, a new mapping sees
    the new bytes, the mapping's own write reaches neither the file nor another mapping nor a forked child's new mapping, a truncation zeroes the rest of the last page,
    an exec of the program starts from the file's data, 200 rounds of map, fork, exec and unmap leave the free memory where it was, fresh memory reads as zeros (and,
    measured here only, costs nothing): as on a real Linux"""
    from case_linux import compare_with_linux
    out, rc, before, after, stats = pc_map_run("text", "t-pc-linux")
    compare_with_linux("pc_map", out, rc, ("PCSTAT", "[Eiki]"))
    print(f"    pc_map: reading 64 MiB of fresh memory cost {stats.get('zero_scan_kb')} kB")
    assert stats["zero_scan_kb"] < 1024, stats
    assert after["warnings"] == 0 and after["processes"] == before["processes"], (before, after)
    assert abs(after["free_pages"] - before["free_pages"]) < 300, (before["free_pages"], after["free_pages"])


@test
def pagecache_linux_facts_without_the_cache():
    """pagecache=off: a private file mapping is the copy made when it was mapped, so pc_map's lines about write() and the MAP_SHARED writer differ from a real Linux
    (what pagecache_linux_facts would catch), and nothing else does."""
    import difflib
    from case_linux import GOLDEN
    out, rc, before, after, stats = pc_map_run("text pagecache=off", "t-pc-linux-off")
    got = [l for l in out.splitlines() if not l.startswith(("PCSTAT", "[Eiki]"))]
    want = (GOLDEN / "pc_map.txt").read_text(encoding="utf-8").splitlines()[:-1]
    changed = [l for l in difflib.unified_diff(want, got, lineterm="", n=0) if l.startswith("-") and not l.startswith("---")]
    assert rc == 0 and "done: 1" in got, out[-2000:]
    want_changed = {                                                                # a copy made at mmap time keeps the old bytes where Linux shows the file's new ones
        "-a[0] after write() to the file (page read before): X",
        "-a[4096] after write() to the file (page not touched before): Y",
        "-parent: a[4096] after the child wrote its copy: Y",
        "-b[0] after another write() (still the file's page): Z",
        "-b[1] after a MAP_SHARED write: S",
        "-b[4116] (after the new end) is 0: 1",
        "-a[4116] (after the new end) is 0: 1",
    }
    assert set(changed) == want_changed, changed


# ---------------------------------------------------------------------------------------------------------------------------------------------------------------------
# dynamic Linux programs from the Linux root (libc.so.6 and ld.so shared by every process), and the start of the real Python

def dynamic_copies_cost(cmdline, name, n=8):
    """Free memory one living copy of a dynamic Linux program costs (/bin/sleep of the Linux root: ld.so, libc.so.6), over n copies at once."""
    from case_linux_dyn import World, skip_reason
    with World(name, [], cmdline=cmdline) as w:
        w.run("linux /bin/sleep 0")                                                 # once, so that the first copy finds what a later run would
        f0 = procfile(w.vm, "oom", prompt=ROOT_PROMPT)["free_pages"]
        w.run("linux /bin/sleep 120 & true")
        time.sleep(2)
        f1 = procfile(w.vm, "oom", prompt=ROOT_PROMPT)["free_pages"]
        for _ in range(n - 1):
            w.run("linux /bin/sleep 120 & true")
        time.sleep(3)
        f2 = procfile(w.vm, "oom", prompt=ROOT_PROMPT)["free_pages"]
        out, _ = w.run("ps -e | grep -c sleep")
        return (f0 - f1) * 4, (f1 - f2) * 4 // (n - 1), out.strip()


@test
def pagecache_linux_dynamic_copies():
    """Eight copies of a dynamically linked program of the Linux root (/bin/sleep: ld.so maps libc.so.6 and relocates) alive at once: with the page cache an extra
    copy costs its own pages (stack, data, the relocated pages, page tables) and shares the libraries' text; with pagecache=off every copy reads ld.so and libc.so.6 again."""
    from case_linux_dyn import skip_reason
    if skip_reason():
        print("SKIP:", skip_reason())
        return
    first_on, extra_on, n_on = dynamic_copies_cost("text user=root", "t-pc-dyn-on")
    first_off, extra_off, n_off = dynamic_copies_cost("text user=root pagecache=off", "t-pc-dyn-off")
    print(f"    a copy of the Linux root's /bin/sleep: first {first_on} kB, each extra {extra_on} kB with the page cache; first {first_off} kB, each extra {extra_off} kB "
          f"with pagecache=off ({n_on} and {n_off} sleeping)")
    assert extra_on * 3 < extra_off, (extra_on, extra_off)


def python_start(cmdline, name, rounds=5):
    """Seconds from the shell's command to the prompt for `python3 -c pass` (the real Python 3.12 of the Linux root), the median of a few runs after a first one."""
    from case_linux_py import PyWorld
    with PyWorld(name, [], cmdline=cmdline) as w:
        out, rc = w.run("linux /usr/bin/python3 -c 'print(6 * 7)'", timeout=300)
        assert rc == 0 and "42" in out, out
        times = []
        for _ in range(rounds):
            t0 = time.time()
            out, rc = w.run("linux /usr/bin/python3 -c pass", timeout=300)
            times.append(time.time() - t0)
            assert rc == 0, out
        t0 = time.time()
        out, rc = w.run("linux /usr/bin/true", timeout=120)
        shell = time.time() - t0
        return sorted(times)[len(times) // 2], shell


@test
def pagecache_python_start():
    """The start of the real Python (python3 -c pass) with and without the page cache: a measurement (printed), checked only for not being slower with the cache."""
    from case_linux_py import py_skip_reason
    why = py_skip_reason()
    if why:
        print("SKIP:", why)
        return
    on, shell_on = python_start("text user=root", "t-pc-py-on")
    off, shell_off = python_start("text user=root pagecache=off", "t-pc-py-off")
    print(f"    python3 -c pass: {on:.2f} s with the page cache, {off:.2f} s with pagecache=off (a dynamic /usr/bin/true: {shell_on:.2f} s and {shell_off:.2f} s)")
    assert on < off * 1.2, (on, off)


# ---------------------------------------------------------------------------------------------------------------------------------------------------------------------
# a program run from a file system without pages of its own

def esp_with(name, files):
    """A copy of build/esp with more files at its top: the guest sees them on the FAT volume of the boot disk."""
    import shutil
    from harness import BUILD
    esp = BUILD / f"{name}-esp"
    if esp.exists():
        shutil.rmtree(esp)
    shutil.copytree(BUILD / "esp", esp)
    for dst, src in files.items():
        shutil.copyfile(src, esp / dst)
    return esp


@test
def pagecache_exec_from_fat():
    """A native program run from a FAT volume (pctest on the boot ESP, mounted read-only): its segments come in through the FAT vnode's table (fills) and it runs
    right; while one copy of it is alive, the next one finds the pages there (hits)."""
    from harness import BUILD
    P = ROOT_PROMPT
    esp = esp_with("t-pc-fatexec", {"pctest": BUILD / "user" / "test" / "pctest"})
    with Qemu(cmdline="text user=root", mem="256M", name="t-pc-fatexec", esp=esp) as vm:
        vm.expect(P, timeout=90)
        mnt = "mount -t fat32 -r -o fmask=022"                                      # FAT has no mode bits: the mount gives the files rwxr-xr-x
        out, st = test_shell.run(vm, f"mkdir -p /tmp/esp && ({mnt} /dev/sda1 /tmp/esp || {mnt} /dev/sda /tmp/esp); ls -l /tmp/esp", prompt=P)
        assert "pctest" in out and "rwx" in out, out
        before = procfile(vm, "pagecache", prompt=P)
        out, st = test_shell.run(vm, "/tmp/esp/pctest zero 8", prompt=P, timeout=120)
        assert st == 0 and "PCTEST zero ok" in out, out
        mid = procfile(vm, "pagecache", prompt=P)
        assert mid["fills"] > before["fills"], (before, mid)                       # the program's pages were read through FAT
        test_shell.run(vm, "/tmp/esp/pctest hold /tmp/esp/pctest 120 & true", prompt=P)
        time.sleep(3)
        out, st = test_shell.run(vm, "/tmp/esp/pctest zero 8", prompt=P, timeout=120)
        after = procfile(vm, "pagecache", prompt=P)
        print(f"    pctest from FAT: {mid['fills'] - before['fills']} pages read for the first run, {after['hits'] - mid['hits']} found in the table by the next")
        assert st == 0 and "PCTEST zero ok" in out, out
        assert after["hits"] > mid["hits"], (mid, after)                           # the next copy found the living copy's pages
        assert kstats(vm, prompt=P)["warnings"] == 0


# ---------------------------------------------------------------------------------------------------------------------------------------------------------------------
# running programs and writers (ETXTBSY): the file of a running program cannot be opened for writing or truncated, a file open for writing cannot be run

@test
def pagecache_text_busy_native():
    """From the native personality: a copy of pctest is refused (ETXTBSY) while it is open for writing; while it runs, open for writing (O_WRONLY, O_RDWR, O_TRUNC)
    and truncate are refused and a read-only open works; rename of another file over it and unlink work (the running copy keeps its file); afterwards it is an ordinary file."""
    with Qemu(cmdline="text", mem="256M", name="t-pc-txtbsy") as vm:
        vm.expect(PROMPT, timeout=90)
        out, st, nums = pctest(vm, "txtbsy", timeout=180)
        assert st == 0 and "PCTEST txtbsy ok" in out, out
        out, st = test_shell.run(vm, f"cp {TESTS_DIR}/pctest /tmp/pt && (/tmp/pt hold /tmp/pt 30 &) ; sleep 1; cp {TESTS_DIR}/pctest /tmp/pt; echo cp=$?")
        assert "cp=1" in out and "busy" in out.lower(), out                         # the shell's cp says why
        assert kstats(vm)["warnings"] == 0


@test
def pagecache_text_busy_linux():
    """pc_txtbsy (Linux, glibc): execve of a file open for writing (in this process, in another, through a writable MAP_SHARED mapping whose descriptor is closed, a
    #! script) is ETXTBSY; while the program runs, open O_WRONLY, O_RDWR, O_APPEND, O_RDONLY|O_TRUNC and truncate are ETXTBSY, O_RDONLY, a second run, rename over it
    and unlink work; after it ends the file is an ordinary one: as on a real Linux"""
    from case_linux import Inputs, build_inputs, compare_with_linux, fetch, run
    build_inputs()
    with Inputs() as srv, Qemu(cmdline="text", mem="256M", name="t-pc-txtbsy-linux", net="virtio-net-pci") as vm:
        vm.expect(PROMPT, timeout=300)
        fetch(vm, srv.port, "pc_txtbsy")
        out, rc = run(vm, "linux /tmp/pc_txtbsy", timeout=300)
        compare_with_linux("pc_txtbsy", out, rc, ("[Eiki]",))
        assert kstats(vm)["warnings"] == 0
