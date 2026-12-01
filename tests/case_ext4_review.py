"""The review of the ext4 writer (review-ext4, 2026-12-01; docs/reviews/2026-12-01-ext4.md): what two processes do to one read-write ext4 volume at once.

The writer is serialised by one mutex per mount (kernel/fs/ext4.c) and holds it while it sleeps on the disk, so two processes never meet inside the parser. What the
mutex does not cover is the VFS around it: vfs_write() takes the offset of an O_APPEND write from the vnode's size before it calls the file system
(kernel/fs/vfs.c), and that size is brought up to date only when the writer that holds the mutex returns. A second appender that reads the size while the first
one sleeps on the disk writes at the same offset: the first one's bytes are overwritten. These tests are named review_ (not ext4_) so that a run of the ext4_
prefix does not pick up a test that is expected to fail until the finding is fixed.

  python tools/qemu-slot.py --slots 3 -- python tests/run_all.py review_ext4
"""
import os
import shutil
import subprocess

from harness import test

import case_ext4 as ce
import ext4img  # noqa: E402  (case_ext4 put tests/host on the path)

W = ce.W


def light(cmd, timeout=600):
    """A short command in Linux (WSL's Ubuntu on Windows) without the heavy slots of tools/wslcap.py: the tool check and an e2fsck of one image need no lock
    (case_ext4's skip_reason() and host_fsck_and_debugfs() take it, and then a test that holds a QEMU slot waits for another agent's WSL job)."""
    if os.name != "nt":
        return subprocess.run(["sh", "-c", cmd], capture_output=True, text=True, errors="replace", timeout=timeout)
    import wslcap
    return wslcap.run(["sh", "-c", cmd], light=True, capture_output=True, text=True, errors="replace", timeout=timeout)


_SKIP = None


def skip_reason():
    global _SKIP
    if _SKIP is None:
        try:
            ok = light("command -v mke2fs debugfs e2fsck >/dev/null && command -v python3 >/dev/null", timeout=60).returncode == 0
        except (OSError, subprocess.SubprocessError):
            ok = False
        _SKIP = "" if ok else "no WSL with mke2fs, debugfs and e2fsck (the images are made by e2fsprogs)"
    return _SKIP


def fsck(img):
    """e2fsck -fn of an image: (status, what it said beyond its passes)."""
    r = light(f"e2fsck -fn {ext4img.sh_quote(ext4img.lpath(img))} </dev/null")
    said = [l for l in (r.stdout + r.stderr).splitlines() if l and not l.startswith(("e2fsck 1.", "Pass ")) and not (" files (" in l and " blocks" in l)]
    return r.returncode, said


@test
def review_ext4_two_appenders_keep_every_line():
    """F7: two shells append 400 lines of 1.5 KB each to one file with O_APPEND at the same time, first each through one descriptor it keeps (the subshell's
    standard output, as a logging program does), then with `>>` for every line; every line of both must be in the file, whole. Linux takes the offset of an
    O_APPEND write under the inode's lock; here vfs_write() reads v->size before the file system's mutex, so a line is overwritten when the other writer is
    inside its write (holding the mutex, waiting for the disk or preempted) at that moment. With `>>` for every line the open's lookup takes the mutex first,
    which narrows the window (the first run of this test, 200 short lines per writer that way, lost none)."""
    if skip_reason():
        print("SKIP:", skip_reason())
        return
    ext4img.ensure(ce.WORK, ["w_ext4"])
    img = ce.WORK / "rv-append.img"
    shutil.copyfile(ce.WORK / "w_ext4.img", img)
    pad = "x" * 1500
    n = 400
    results = []
    with ce.boot("t-review-ext4-append", disk=img) as (g, vm):
        g.ok(f"mkdir -p {W} && mount -t ext4 -o rw /dev/vda {W}")
        # each writer keeps one O_APPEND descriptor (the subshell's standard output), as a logging program does; then each opens the file for every line (`>>`)
        for name, redirect_each in (("kept", False), ("each", True)):
            log = f"{W}/log-{name}"
            if redirect_each:
                cmd = " & ".join(f"(i=0; while [ $i -lt {n} ]; do echo {t}$i-{pad} >> {log}; i=$((i+1)); done)" for t in "AB") + " & wait"
            else:
                cmd = " & ".join(f"(i=0; while [ $i -lt {n} ]; do echo {t}$i-{pad}; i=$((i+1)); done) >> {log}" for t in "AB") + " & wait"
            g.ok(cmd, timeout=900)
            # one short line per line of the log (its length and its tag): the serial console is slow
            rows = [r.split() for r in g.ok(f"awk '{{ k = index($0, \"-\"); print length($0), substr($0, 1, k - 1) }}' {log}", timeout=300).splitlines()]
            size = g.ok(f"wc -c < {log}").strip()
            whole = [r[1] for r in rows if len(r) == 2 and int(r[0]) == len(r[1]) + 1 + len(pad) and r[1][:1] in "AB"]
            a = {t for t in whole if t.startswith("A")}
            b = {t for t in whole if t.startswith("B")}
            results.append((name, len(a), len(b), len(rows), len(rows) - len(whole), size))
        g.ok(f"umount {W}")
        g.poweroff()
    rc, said = fsck(img)
    assert rc == 0 and not said, f"e2fsck -fn: {rc}\n" + "\n".join(said[:20])
    report = "; ".join(f"{name}: {a} of {n} A and {b} of {n} B lines whole ({lines} lines, {damaged} damaged, {size} bytes)" for name, a, b, lines, damaged, size in results)
    print("     " + report)
    assert all(a == n and b == n for _, a, b, _, _, _ in results), f"two appenders lost lines: {report}"


def unmount_writes(dmesg, dev="vda"):
    """The device writes of the last unmount of dev, from its log line ("... unmounted (R device reads, H metadata cache hits, W writes of K KiB), clean")."""
    import re
    m = re.findall(rf"{dev} unmounted \(\d+ device reads, \d+ metadata cache hits, (\d+) writes of", dmesg)
    assert m, dmesg[-2000:]
    return int(m[-1])


def write_ops(vm):
    """The write requests QEMU has completed for the data disk (its drive is data0, tools/qemu.py)."""
    for d in vm.qmp("query-blockstats"):
        if d.get("device") == "data0" or d.get("node-name") == "data0":
            return d["stats"]["wr_operations"]
    raise AssertionError("the data disk is not among QEMU's block devices")


@test
def review_ext4_an_idle_volume_is_left_alone():
    """F15: ten seconds with nothing to do, once plainly and once while a process holds a removed file open, on a volume without a journal (w_ext4) and on a
    journaled one (ext4). Without a journal the volume with the open file stays "in use" (by design: the inode is freed at the last close), and the flusher looked
    at it once a second; before the fix each look wrote the superblock and flushed the device although nothing had changed. QEMU counts the device writes of the
    idle window (after a sync): there must be none. The first version of this test compared the unmount lines' totals instead (at most 3 more writes with the open
    file: 10 plainly, 20 held open after the fix), which counts more than idleness: with the file held open the volume has three rounds of changes, each written
    on its own (the file made, which the flusher writes during the second before the rm; removed; freed at the last close: its bitmaps, group descriptor, inode
    table block and the superblock once more), where the plain run has one. The totals are still printed."""
    if skip_reason():
        print("SKIP:", skip_reason())
        return
    ext4img.ensure(ce.WORK, ["w_ext4", "ext4"])
    rows, idle_writes = [], []
    for kind in ("w_ext4", "ext4"):
        img = ce.WORK / f"rv-idle-{kind}.img"
        shutil.copyfile(ce.WORK / f"{kind}.img", img)
        with ce.boot(f"t-review-ext4-idle-{kind}", disk=img) as (g, vm):
            g.ok(f"mkdir -p {W}")
            for held in (False, True):
                g.ok(f"mount -t ext4 -o rw /dev/vda {W}")
                g.ok(f"echo x > {W}/tmpfile")
                if held:
                    g.ok(f"(sleep 15 < {W}/tmpfile) &")
                    g.ok("sleep 1")
                g.ok(f"rm {W}/tmpfile")
                g.ok("sync")
                base = write_ops(vm)
                g.ok("sleep 10")
                idle = write_ops(vm) - base
                if held:
                    g.ok("wait")                                    # the holder is gone: its last close frees the inode
                g.ok(f"umount {W}")
                total = unmount_writes(g.ok("dmesg"))
                idle_writes.append(idle)
                rows.append(f"{kind} {'held open' if held else 'plainly'}: {idle} in the idle 10 s, {total} by the unmount")
            g.poweroff()
        rc, said = fsck(img)
        assert rc == 0 and not said, f"e2fsck -fn of {kind}: {rc}\n" + "\n".join(said[:20])
    print("     device writes: " + "; ".join(rows))
    assert not any(idle_writes), "an idle volume was written: " + "; ".join(rows)
