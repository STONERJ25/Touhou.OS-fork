"""Hostile OUTSIDEWORLD volumes for the ext4 driver (review-phase4, 2026-12-08; the findings are in docs/reviews/2026-12-08-phase4.md). Host tests, no QEMU:

  python tools/hosttest.py discover -s tests/host -p "test_ext4_fuzz.py"          (WSL's Ubuntu on Windows: gcc, mke2fs, e2fsck, debugfs)
  TOUHOU_EXT4_HFUZZ=N                                                              damaged copies per seed volume in test_hostile_volumes (default 300)
  python3 tests/host/test_ext4_fuzz.py fuzz WORKDIR SECONDS [SEED] [JOBS]          a long run by hand (inside WSL, through tools/wslcap.py), seed after seed
  TOUHOU_EXT4_HFUZZ_TOOL=build/host-ext4/ext4fuzz-patched                          ... with the findings mended (tests/host/ext4fuzz_patched.py builds it)

Phase 4 (docs/UNIFIED_ROOT.md) mounts an ext4 volume labelled OUTSIDEWORLD read-write at every start, before the initrd is unpacked: whatever is on it meets the
driver's read-write mount (the replay of its journal written to the disk, its orphan list freed) and then the boot's own steps on its etc/ (mountpolicy.c's
ow_switch_places, the initrd's files, init's merge of the accounts). tests/host/ext4fuzz.c damages copies of six seed volumes (4 KiB blocks with metadata_csum and
a csum-v3 journal; 1 KiB without checksums; 2 KiB 32-bit; 4 KiB without a journal; 1 KiB meta_bg; 64 KiB blocks) and of the journaled ones as a power cut inside a
commit leaves them (needs_recovery, a committed transaction in the journal), and runs each copy through those steps under AddressSanitizer and UBSan.

A test that names a finding (F4, F5, F10) failed while the finding stood; the ext4 agent fixed them on 2026-12-08 and they are ordinary tests now.
"""
import os
import random
import shutil
import subprocess
import sys
import tempfile
import time
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent.parent
TOOL_REAL = ROOT / "build" / "host-ext4" / "ext4fuzz"            # the driver as it is in kernel/fs (the findings' tests use this one)
TOOL = TOOL_REAL
TOOL_OVERRIDE = os.environ.get("TOUHOU_EXT4_HFUZZ_TOOL")   # e.g. build/host-ext4/ext4fuzz-patched (tests/host/ext4fuzz_patched.py): fuzzing past known findings
if TOOL_OVERRIDE:
    TOOL = Path(TOOL_OVERRIDE).resolve()
EXT4TOOL = ROOT / "build" / "host-ext4" / "ext4tool"
SRC = [HERE / "ext4fuzz.c", ROOT / "kernel/fs/ext4_core.c", ROOT / "kernel/fs/ext4_write.c", ROOT / "kernel/fs/ext4_journal.c"]
DEPS = SRC + [HERE / "ext4tool.c", ROOT / "kernel/fs/ext4_priv.h"]
HAVE_TOOLS = shutil.which("gcc") is not None and shutil.which("mke2fs") is not None and shutil.which("e2fsck") is not None
WORK = Path(os.environ.get("TOUHOU_EXT4_HFUZZ_DIR", Path(tempfile.gettempdir()) / "touhou-ext4-hfuzz"))
ENV = dict(os.environ, ASAN_OPTIONS="detect_leaks=0:abort_on_error=0:exitcode=77:allocator_may_return_null=0:max_allocation_size_mb=48",
           UBSAN_OPTIONS="print_stacktrace=1:halt_on_error=1")
# (an allocation over 48 MiB is a report: the driver's own ceilings are 8 MiB (a name index), 4 MiB (a replay's table, the groups' states), 12 MiB (an extent
# tree repacked); one that a volume's numbers can drive past that is a way for a hostile volume to take the kernel's memory. The harness's own copies of an
# image are as big as the image: the seeds stay at 32 MiB or less)
UUID = "5e1f7a11-0d15-4c0f-9e00-0075a1de0000"

SEEDS = {
    # name: (size in MiB, mke2fs options)
    "ow4k": (24, ["-t", "ext4", "-b", "4096", "-N", "2048"]),                                  # mkfs.ext4's defaults: metadata_csum, 64bit, a journal (csum v3 once written)
    "ow1k": (16, ["-t", "ext4", "-b", "1024", "-N", "2048", "-O", "^metadata_csum"]),           # a journal without checksums, 64-bit tags
    "ow2k32": (16, ["-t", "ext4", "-b", "2048", "-N", "1024", "-O", "^64bit,^metadata_csum"]),  # 32-bit tags, 32-byte descriptors
    "ownj": (16, ["-t", "ext4", "-b", "4096", "-N", "1024", "-O", "^has_journal"]),            # no journal (phase 4 takes these too)
    "owmeta": (32, ["-t", "ext4", "-b", "1024", "-N", "2048", "-O", "meta_bg,^resize_inode"]),  # meta_bg: descriptors in each meta group's first group, four groups
    "ow64k": (32, ["-t", "ext4", "-b", "65536", "-N", "1024", "-O", "^has_journal"]),         # 64 KiB blocks: record lengths 0 and 65535 mean the whole block
                                                                                              # (no journal: mke2fs's smallest is 1024 blocks, 64 MiB here)
}


def build():
    newest = max(p.stat().st_mtime for p in DEPS)
    if TOOL_REAL.exists() and TOOL_REAL.stat().st_mtime >= newest:
        return
    TOOL_REAL.parent.mkdir(parents=True, exist_ok=True)
    cmd = ["gcc", "-O1", "-g", "-fsanitize=address,undefined", "-fno-sanitize-recover=undefined", "-DEXT4_HOST", "-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter",
           "-Wno-sign-compare", "-iquote", str(ROOT / "kernel/fs"), "-iquote", str(ROOT / "kernel/include"), "-iquote", str(HERE), *map(str, SRC), "-o", str(TOOL_REAL)]
    r = subprocess.run(cmd, capture_output=True, text=True)
    if r.returncode:
        raise RuntimeError("cannot build tests/host/ext4fuzz.c:\n" + r.stdout + r.stderr)


def make_tree(root, rnd):
    """A distribution's shape in small: usr/bin, a library, a directory big enough for a hash tree, etc/ with the account files and the links Debian keeps there,
    var/lib/dpkg, a sparse file in opt/, a link at the top."""
    def put(rel, data):
        p = root / rel
        p.parent.mkdir(parents=True, exist_ok=True)
        p.write_bytes(data)
    put("usr/bin/bash", rnd.randbytes(65536))
    put("usr/bin/env", rnd.randbytes(9000))
    put("usr/bin/ls", rnd.randbytes(20000))
    put("usr/lib/x86_64-linux-gnu/libc.so.6", rnd.randbytes(300000))
    put("usr/lib/os-release", b'PRETTY_NAME="Ubuntu 24.04"\nID=ubuntu\n')
    for k in range(400):
        put(f"usr/share/doc/many/package-{k:04d}-with-a-longer-name", rnd.randbytes(rnd.choice((0, 10, 100, 3000))))
    (root / "usr/sbin").mkdir(parents=True, exist_ok=True)
    (root / "usr/lib32").mkdir(parents=True, exist_ok=True)
    put("etc/passwd", b"root:x:0:0:root:/root:/bin/bash\ndaemon:x:1:1:daemon:/usr/sbin:/usr/sbin/nologin\n_apt:x:42:65534::/nonexistent:/usr/sbin/nologin\n")
    put("etc/group", b"root:x:0:\ndaemon:x:1:\nnogroup:x:65534:\n")
    put("etc/shadow", b"root:*:19000:0:99999:7:::\ndaemon:*:19000:0:99999:7:::\n_apt:*:19000:0:99999:7:::\n")
    put("etc/hostname", b"outside\n")
    put("etc/apt/sources.list", b"deb file:/srv/repo ./\n")
    os.symlink("../usr/lib/os-release", root / "etc/os-release")
    os.symlink("../run/systemd/resolve/stub-resolv.conf", root / "etc/resolv.conf")
    put("var/lib/dpkg/status", rnd.randbytes(100000))
    for k in range(60):
        put(f"var/lib/dpkg/info/pkg{k:02d}.list", rnd.randbytes(rnd.choice((50, 700, 5000))))
    (root / "opt").mkdir(parents=True, exist_ok=True)
    with open(root / "opt/big.bin", "wb") as f:                   # holes, two runs of data
        f.seek(3 << 20)
        f.write(rnd.randbytes(4096))
        f.seek(1 << 20)
        f.write(rnd.randbytes(70000))
    (root / "srv").mkdir(parents=True, exist_ok=True)
    os.symlink("usr/lib32", root / "lib32")


def boot_script():
    """What a start does to the volume (mountpolicy.c's ow_switch_places, the initrd's files written into the bound etc/, init's merge), then what a package manager
    does (dpkg's NAME.dpkg-new, sync, rename; many names in one directory; a file open without a name; a truncation), a remount, and a little more."""
    ops = [("mkdir", p, "755") for p in ("/usr", "/usr/bin", "/usr/sbin", "/usr/lib", "/usr/lib64", "/var", "/opt", "/srv", "/etc")]
    ops += [("symlink", "/ScarletDevilMansion/bin/gapsh", "/usr/bin/sh"), ("symlink", "/ScarletDevilMansion/bin/env", "/usr/bin/env")]
    for a in ("passwd", "group", "shadow"):
        ops += [("rename", f"/etc/{a}", f"/etc/.outside-{a}")]
    ops += [("unlink", "/etc/os-release"), ("unlink", "/etc/resolv.conf")]
    for k, name in enumerate(("passwd", "group", "shadow", "hostname", "hosts", "motd", "os-release", "resolv.conf")):
        ops += [("create", f"/etc/{name}", "644"), ("write", f"/etc/{name}", 0, 200 + 50 * k, 1000 * k)]
    ops += [("sync",)]
    for a in ("passwd", "group", "shadow"):                       # init's merge: a new file, renamed over, the copy set aside removed
        ops += [("create", f"/etc/.{a}.merge", "600"), ("write", f"/etc/.{a}.merge", 0, 400, 7000), ("rename", f"/etc/.{a}.merge", f"/etc/{a}"), ("unlink", f"/etc/.outside-{a}")]
    ops += [("sync",)]
    ops += [("create", "/var/lib/dpkg/status-new", "644"), ("write", "/var/lib/dpkg/status-new", 0, 120000, 3), ("sync",), ("rename", "/var/lib/dpkg/status-new", "/var/lib/dpkg/status")]
    ops += [("create", f"/usr/share/doc/many/new-{k:03d}-entry", "644") for k in range(120)]
    ops += [("unlink", f"/usr/share/doc/many/package-{k:04d}-with-a-longer-name") for k in range(0, 400, 7)]
    ops += [("create", "/var/lib/dpkg/info/x.list", "644"), ("open", 1, "/var/lib/dpkg/info/x.list"), ("unlink", "/var/lib/dpkg/info/x.list"),
            ("writeh", 1, 0, 50000, 11), ("sync",)]
    ops += [("truncate", "/opt/big.bin", 1500000), ("write", "/opt/big.bin", 5000000, 8192, 17), ("mkdir", "/var/cache", "755"), ("mkdir", "/var/cache/apt", "755"),
            ("create", "/var/cache/apt/pkgcache.bin", "644"), ("write", "/var/cache/apt/pkgcache.bin", 0, 200000, 99), ("rmdir", "/srv"),
            ("link", "/usr/bin/bash", "/usr/bin/rbash"), ("rename", "/usr/bin/rbash", "/usr/sbin/rbash"), ("chmod", "/usr/bin/ls", "4755"), ("chown", "/usr/bin/ls", 0, 0),
            ("symlink", "usr/lib64", "/lib64-test"), ("close", 1), ("sync",), ("remount",)]
    ops += [("create", f"/var/lib/dpkg/info/after-{k}.list", "644") for k in range(20)] + [("unlink", "/var/cache/apt/pkgcache.bin"), ("rmdir", "/var/cache/apt"), ("sync",)]
    return "".join("\t".join(map(str, o)) + "\n" for o in ops)


def make_seeds(work):
    """The seed volumes of SEEDS (mke2fs -d, then e2fsck -fyD for the hash trees), the script, the pool, and copies cut inside commits (ext4fuzz jseed)."""
    work.mkdir(parents=True, exist_ok=True)
    (work / "boot.ops").write_text(boot_script())
    pool = work / "pool.bin"
    if not pool.exists():
        pool.write_bytes(random.Random(0x5EED).randbytes(1 << 20))
    out = {}
    for name, (mib, opts) in SEEDS.items():
        img = work / f"{name}.img"
        if not img.exists():
            src = Path(tempfile.mkdtemp(prefix="hfuzz-tree-"))
            try:
                make_tree(src, random.Random(name))
                subprocess.run(["mke2fs", "-q", "-F", *opts, "-L", "OUTSIDEWORLD", "-U", UUID, "-E", "root_owner=0:0", "-d", str(src), str(img), f"{mib}M"],
                               check=True, capture_output=True)
            finally:
                shutil.rmtree(src, ignore_errors=True)
            r = subprocess.run(["e2fsck", "-fyD", str(img)], capture_output=True, text=True)
            if r.returncode > 2:
                raise RuntimeError(f"e2fsck -D on {name}: {r.stdout}{r.stderr}")
        out[name] = img
        if "has_journal" not in " ".join(opts):
            cut0 = work / f"{name}-cut.0.img"
            if not cut0.exists():
                subprocess.run([str(TOOL), "jseed", str(img), str(work / "boot.ops"), str(pool), str(work / f"{name}-cut"), "4"], env=ENV, capture_output=True)
            for k in range(4):
                c = work / f"{name}-cut.{k}.img"
                if c.exists():
                    out[f"{name}-cut.{k}"] = c
    return out


def fuzz(img, seed, count, kinds="gjosid", dump=None, timeout=None, tool=None):
    dump = dump or (WORK / "kept")
    dump.mkdir(parents=True, exist_ok=True)
    argv = [str(tool or TOOL), "run", str(img), str(WORK / "boot.ops"), str(WORK / "pool.bin"), str(seed), str(count), "--kinds", kinds, "--dump", str(dump)]
    return subprocess.run(argv, capture_output=True, text=True, env=ENV, timeout=timeout)


def patched_tool():
    """build/host-ext4/ext4fuzz-patched (tests/host/ext4fuzz_patched.py: the findings mended in the smallest way, so that a fuzz gets past them) when its
    replacements still apply; None when the driver has changed there (presumably mended for real: then the real driver is the one to fuzz)."""
    r = subprocess.run([sys.executable, str(HERE / "ext4fuzz_patched.py")], capture_output=True, text=True)
    return ROOT / "build" / "host-ext4" / "ext4fuzz-patched" if r.returncode == 0 else None


def sanitizer_said(err):
    return any(k in err for k in ("AddressSanitizer", "runtime error", "LeakSanitizer"))


@unittest.skipUnless(HAVE_TOOLS, "needs gcc, mke2fs and e2fsck (WSL's Ubuntu on Windows)")
class Hostile(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        build()
        cls.seeds = make_seeds(WORK)

    def test_seeds_are_what_phase4_takes(self):
        """Every seed is clean for e2fsck and taken read-write by the driver; the copies cut inside a commit need recovery and replay to clean volumes."""
        for name, img in self.seeds.items():
            r = subprocess.run([str(TOOL), "replay", str(img), str(WORK / "boot.ops"), str(WORK / "pool.bin")], capture_output=True, text=True, env=ENV)
            self.assertEqual(r.returncode, 0, f"{name}: {r.stdout}{r.stderr[-3000:]}")
            self.assertIn("written 1", r.stdout, f"{name}: the boot's steps were not run: {r.stdout}")
            if "-cut." in name:
                c = WORK / f"check-{name}.img"
                shutil.copyfile(img, c)
                r = subprocess.run(["e2fsck", "-fy", str(c)], capture_output=True, text=True)
                self.assertLessEqual(r.returncode, 1, f"{name}: {r.stdout}")
                r = subprocess.run(["e2fsck", "-fn", str(c)], capture_output=True, text=True)
                self.assertEqual(r.returncode, 0, f"{name} after its replay: {r.stdout}")
            else:
                r = subprocess.run(["e2fsck", "-fn", str(img)], capture_output=True, text=True)
                self.assertEqual(r.returncode, 0, f"{name}: {r.stdout}")

    def test_hostile_volumes(self):
        """Damaged copies of every seed through the boot's steps: no sanitizer report, no hang, no access past the device (TOUHOU_EXT4_HFUZZ copies per seed). The
        findings below are known: while they stand this runs the patched build, so that it looks for new ones."""
        n = int(os.environ.get("TOUHOU_EXT4_HFUZZ", "300"))
        tool = patched_tool() or TOOL_REAL
        bad = []
        for k, (name, img) in enumerate(sorted(self.seeds.items())):
            r = fuzz(img, 1000 + k, n, timeout=3600, tool=tool)
            print(f"  {name} ({tool.name}): {r.stdout.strip().splitlines()[-1] if r.stdout.strip() else ''}", file=sys.stderr)
            if r.returncode:
                bad.append(f"{name}: status {r.returncode}\n{interesting(r.stderr)}")
        self.assertFalse(bad, "\n".join(bad))

    # (an expected failure until the ext4 agent fixed it, 2026-12-08)
    def test_f4_a_directory_record_one_byte_short_is_not_read_past_its_block(self):
        """F4 (docs/reviews/2026-12-08-phase4.md): the last record of /etc's block is one byte shorter than the block's end (a length that is not a multiple of
        four), on a volume without metadata_csum. The boot's first rename looks up .outside-passwd there; blk_find (ext4_write.c) reads the next record's
        length at the block's last byte, past the cache slot (AddressSanitizer: heap-buffer-overflow). SHOULD: -EIO, as blk_check and the reader say."""
        bad = WORK / "f4.img"
        shutil.copyfile(self.seeds["ow1k"], bad)
        blk = int(subprocess.run(["debugfs", "-R", "blocks /etc", str(bad)], capture_output=True, text=True).stdout.split()[0])
        with open(bad, "r+b") as f:
            f.seek(blk * 1024)
            b = bytearray(f.read(1024))
            o = 0
            while o < 1024:
                rl = int.from_bytes(b[o + 4:o + 6], "little")
                if o + rl >= 1024:
                    break
                o += rl
            b[o + 4:o + 6] = (1024 - o - 1).to_bytes(2, "little")
            f.seek(blk * 1024)
            f.write(b)
        r = subprocess.run([str(TOOL_REAL), "replay", str(bad), str(WORK / "boot.ops"), str(WORK / "pool.bin")], capture_output=True, text=True, env=ENV)
        self.assertFalse(sanitizer_said(r.stderr), interesting(r.stderr))
        self.assertEqual(r.returncode, 0, r.stdout)

    # (an expected failure until the ext4 agent fixed it, 2026-12-08)
    def test_f5_a_cut_after_the_orphan_is_freed_leaves_a_usable_volume(self):
        """F5, its other side: a file opened, unlinked, synced (on the orphan list, checkpointed), then closed and synced again, the power cut right after that
        commit block. SHOULD: the next read-write mount replays it and takes the volume, which e2fsck then calls clean. Today the superblock read before the
        replay still names the freed inode as the orphan list's head: "the orphan list is damaged at inode <its dtime>", the mount is refused, and at a start
        the distribution is gone until e2fsck has run elsewhere."""
        sys.path.insert(0, str(HERE))
        import test_ext4
        test_ext4.build_tool()
        script = WORK / "f5b.ops"
        script.write_text("create\t/x\t644\nwrite\t/x\t0\t50000\t0\nopen\t1\t/x\nunlink\t/x\nsync\nclose\t1\nsync\n")
        empty = WORK / "empty.ops"
        empty.write_text("")
        bad = []
        for name in ("ow1k", "ow4k"):
            prefix = WORK / f"f5b-{name}"
            subprocess.run([str(TOOL_REAL), "jseed", str(self.seeds[name]), str(script), str(WORK / "pool.bin"), str(prefix), "2"], capture_output=True, env=ENV)
            cut = Path(f"{prefix}.1.img")                          # right after the second commit block: the orphan freed, the checkpoint not begun
            self.assertTrue(cut.exists(), f"{name}: no copy cut inside the second commit")
            r = subprocess.run([str(test_ext4.TOOL), str(cut), "--rw", "ops", str(empty)], capture_output=True, text=True, env=ENV)
            if r.returncode:
                bad.append(f"{name}: the read-write mount refused the volume: {r.stdout.strip()} {r.stderr.strip()[-200:]}")
                continue
            f = subprocess.run(["e2fsck", "-fn", str(cut)], capture_output=True, text=True)
            if f.returncode:
                bad.append(f"{name}: e2fsck -fn after this driver's replay: {f.stdout[-300:]}")
        self.assertFalse(bad, "\n".join(bad))

    # (an expected failure until the ext4 agent fixed it, 2026-12-08)
    def test_f10_a_refused_read_write_mount_writes_nothing(self):
        """F10: an orphan list that loops through two removed files (debugfs: links 0, each one's i_dtime naming the other, the superblock's head on the first).
        The read-write mount refuses the volume ("the orphan list is damaged"); SHOULD: the image is byte for byte what it was. Today ext4_rw_begin has
        written the superblock (needs_recovery, mount count, time) and the journal's superblock before orphans_process looks at the list."""
        sys.path.insert(0, str(HERE))
        import test_ext4
        test_ext4.build_tool()
        img = WORK / "f10.img"
        shutil.copyfile(self.seeds["ow4k"], img)
        ino = {}
        for name in ("pkg01", "pkg02"):
            out = subprocess.run(["debugfs", "-R", f"stat /var/lib/dpkg/info/{name}.list", str(img)], capture_output=True, text=True).stdout
            ino[name] = int(out.split("Inode:")[1].split()[0])
        a, b = ino["pkg01"], ino["pkg02"]
        cmd = WORK / "f10.cmd"
        cmd.write_text(f"unlink /var/lib/dpkg/info/pkg01.list\nunlink /var/lib/dpkg/info/pkg02.list\nsif <{a}> links_count 0\nsif <{b}> links_count 0\n"
                       f"sif <{a}> dtime {b}\nsif <{b}> dtime {a}\nssv last_orphan {a}\n")
        subprocess.run(["debugfs", "-w", "-f", str(cmd), str(img)], capture_output=True, check=True)
        before = img.read_bytes()
        empty = WORK / "empty.ops"
        empty.write_text("")
        r = subprocess.run([str(test_ext4.TOOL), str(img), "--rw", "ops", str(empty)], capture_output=True, text=True, env=ENV)
        self.assertIn("rw refused", r.stdout, r.stdout + r.stderr)
        after = img.read_bytes()
        changed = sum(1 for x, y in zip(before, after) if x != y)
        self.assertEqual(changed, 0, f"the refused mount changed {changed} bytes of the volume")

    # (an expected failure until the ext4 agent fixed it, 2026-12-08)
    def test_f5_every_cut_replays_to_a_clean_volume_orphans_included(self):
        """F5: copies cut right after a commit block (the checkpoint not begun) are mounted read-write by this driver (its replay written to the disk) and
        unmounted; each must then pass `e2fsck -fn`. The commit that puts an open, unlinked file on the orphan list fails: e4j_replay_on_disk writes the
        journal's superblock, but ext4_rw_begin then writes the superblock it read before the replay (s_last_orphan 0) and frees no orphan, so the inode and its
        blocks leak on a volume that says clean ("Inode bitmap differences: -39"). e2fsck's own replay of the same copies is clean."""
        sys.path.insert(0, str(HERE))
        import test_ext4
        test_ext4.build_tool()
        empty = WORK / "empty.ops"
        empty.write_text("")
        bad = []
        for name, img in sorted(self.seeds.items()):
            if "-cut." not in name:
                continue
            c = WORK / f"f5-{name}.img"
            shutil.copyfile(img, c)
            r = subprocess.run([str(test_ext4.TOOL), str(c), "--rw", "ops", str(empty)], capture_output=True, text=True, env=ENV)
            if r.returncode or sanitizer_said(r.stderr):
                bad.append(f"{name}: the read-write mount: {r.stdout}{interesting(r.stderr)}")
                continue
            f = subprocess.run(["e2fsck", "-fn", str(c)], capture_output=True, text=True)
            if f.returncode:
                bad.append(f"{name}: e2fsck -fn after this driver's replay: " + " | ".join(l for l in f.stdout.splitlines() if l and not l.startswith(("Pass ", "e2fsck 1."))))
        self.assertFalse(bad, "\n".join(bad))


KEEP = ("FINDING", "AddressSanitizer", "runtime error", "ext4fuzz:", "SUMMARY", "    #", "READ of", "WRITE of", "located", "allocation-size", "requested allocation")


def interesting(err):
    """The lines of a run's stderr worth keeping (the driver's own log lines are thousands per run)."""
    keep = [line for line in err.splitlines() if any(k in line for k in KEEP)]
    return "\n".join(keep[-150:])


def main_fuzz(argv):
    """fuzz WORKDIR SECONDS [SEED] [JOBS]: rounds over every seed (2000 damaged copies per seed and round; the copies cut inside a commit alternate between every kind
    of damage and journal-heavy damage) until the time is up, JOBS at a time; one summary line per run, and the sanitizer's report when a run ended in one."""
    import threading
    global WORK
    WORK = Path(argv[0])
    seconds = float(argv[1])
    seed = int(argv[2]) if len(argv) > 2 else int(time.time())
    jobs = int(argv[3]) if len(argv) > 3 else 1
    build()
    seeds = sorted(make_seeds(WORK).items())
    end = time.time() + seconds
    lock = threading.Lock()
    counter = {"next": 0, "iters": 0, "fail": 0}

    def worker():
        while time.time() < end:
            with lock:
                n = counter["next"]
                counter["next"] += 1
            name, img = seeds[n % len(seeds)]
            rnd = n // len(seeds)
            kinds = ("gjosid" if rnd % 2 == 0 else "jjjjso") if "-cut." in name else "gosid"
            r = fuzz(img, seed * 100000 + n, 2000, kinds=kinds)
            with lock:
                counter["iters"] += 2000
                counter["fail"] += r.returncode != 0
                print(f"[{time.strftime('%H:%M:%S')}] run {n} {name} kinds={kinds} status {r.returncode}: {r.stdout.strip()}", flush=True)
                if r.returncode:
                    print(interesting(r.stderr), flush=True)

    threads = [threading.Thread(target=worker) for _ in range(jobs)]
    for t in threads:
        t.start()
    for t in threads:
        t.join()
    print(f"done: {counter['next']} runs, about {counter['iters']} damaged copies, {counter['fail']} runs ended in a report", flush=True)


if __name__ == "__main__":
    if len(sys.argv) > 1 and sys.argv[1] == "fuzz":
        main_fuzz(sys.argv[2:])
    else:
        unittest.main()
