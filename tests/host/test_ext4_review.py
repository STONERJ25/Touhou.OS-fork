"""The review of the ext4 writer (review-ext4, 2026-12-01; the findings are in docs/reviews/2026-12-01-ext4.md). Host tests, no QEMU:

  python tools/hosttest.py discover -s tests/host -p "test_ext4_review.py"            (WSL's Ubuntu on Windows: gcc, mke2fs, debugfs, e2fsck)
  python3 tests/host/test_ext4_review.py sweep WORKDIR [--kind alloc|read] [--steps N] [--seed S] [--mkfs ...] [--sample N]   (a longer sweep by hand)

kernel/fs/ext4_write.c promises (ext4_priv.h): "Every call below returns 0 (or a count) or -errno, and leaves the volume consistent when it fails: what was
allocated is given back"; and docs/EXT4.md: a volume that says "clean" passes e2fsck. These tests hold the writer to that where the randomized tests of
test_ext4.py cannot reach: an allocation of the driver that fails (the kernel's kmalloc returning NULL, as `failalloc=` makes it) or a device read that fails
once (a disk or stick that answers one request with an error) in the middle of an operation. tests/host/ext4review.c is ext4tool with those faults injected at
a chosen point (RV_OP, RV_FAIL_ALLOC, RV_FAIL_READ); after the script the tool unmounts the volume as the kernel would, and then a volume that says "clean"
must pass `e2fsck -fn`. A write that fails is different by design (the volume then stays "not clean" for good), and is checked for exactly that.

Each test names the finding it shows; a test that fails is a finding still open (they are expected to fail until the writer is fixed).
"""
import os
import random
import re
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent.parent
sys.path.insert(0, str(HERE))
import ext4ops  # noqa: E402

BUILD = Path(os.environ.get("TOUHOU_EXT4_REVIEW_BUILD", ROOT / "build" / "host-ext4-review"))
RV = BUILD / "ext4review"                    # the kernel's cache size (1 MiB)
RV8 = BUILD / "ext4review8"                  # eight cache slots: blocks share slots all the time
SRC = HERE / "ext4review.c"
DEPS = [SRC, HERE / "ext4tool.c", ROOT / "kernel/fs/ext4_core.c", ROOT / "kernel/fs/ext4_write.c", ROOT / "kernel/fs/ext4_journal.c", ROOT / "kernel/fs/ext4_priv.h"]
HAVE_TOOLS = shutil.which("gcc") is not None and shutil.which("mkfs.ext4") is not None and shutil.which("e2fsck") is not None
WORK = Path(os.environ.get("TOUHOU_EXT4_REVIEW", Path(tempfile.gettempdir()) / "touhou-ext4-review"))
ENV = dict(os.environ, ASAN_OPTIONS="detect_leaks=0:abort_on_error=0:exitcode=77", UBSAN_OPTIONS="print_stacktrace=1:halt_on_error=1")


def build():
    """The fault-injecting tool, twice: with the kernel's cache and with eight slots (once per run; again when a source is newer)."""
    newest = max(p.stat().st_mtime for p in DEPS)
    if RV.exists() and RV8.exists() and min(RV.stat().st_mtime, RV8.stat().st_mtime) >= newest:
        return
    BUILD.mkdir(parents=True, exist_ok=True)
    flags = ["-O1", "-g", "-fsanitize=address,undefined", "-fno-sanitize-recover=undefined", "-DEXT4_HOST", "-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter",
             "-Wno-sign-compare", "-iquote", str(ROOT / "kernel/fs"), "-iquote", str(ROOT / "kernel/include"), "-iquote", str(HERE)]
    for out, extra in ((RV, []), (RV8, ["-DRV_CACHE_BYTES=1"])):
        objs = []
        for part in (1, 2, 3, 4):
            o = BUILD / f"{out.name}-{part}.o"
            r = subprocess.run(["gcc", *flags, *extra, f"-DRV_PART={part}", "-c", str(SRC), "-o", str(o)], capture_output=True, text=True)
            if r.returncode:
                raise RuntimeError(f"cannot build {SRC.name} part {part}:\n{r.stdout}{r.stderr}")
            objs.append(str(o))
        r = subprocess.run(["gcc", "-fsanitize=address,undefined", *objs, "-o", str(out)], capture_output=True, text=True)
        if r.returncode:
            raise RuntimeError(f"cannot link {out.name}:\n{r.stdout}{r.stderr}")


def mkfs(img, block=4096, opts=("-O", "^has_journal"), size_mb=16, inodes=None):
    cmd = ["mkfs.ext4", "-q", "-F", "-b", str(block), *opts]
    if inodes:
        cmd += ["-N", str(inodes)]
    r = subprocess.run(cmd + [str(img), f"{size_mb}M"], capture_output=True, text=True)
    if r.returncode:
        raise RuntimeError(f"mkfs.ext4 {' '.join(opts)}: {r.stdout}{r.stderr}")


def copy_image(src, dst):
    """A copy that stays sparse (a 2 GiB volume is a few MiB of metadata)."""
    if subprocess.run(["cp", "--sparse=always", str(src), str(dst)], capture_output=True).returncode:
        shutil.copyfile(src, dst)


def write_script(path, ops):
    Path(path).write_text("".join("\t".join([op] + [str(x) for x in a]) + "\n" for op, a in ops), encoding="utf-8")


def rv_run(tool, img, script, pool, env=None, timeout=600):
    """One run of the tool's `ops` on img. Returns (answers {line: rc}, stdout, stderr). A sanitizer report is an error of its own."""
    e = dict(ENV, **(env or {}))
    r = subprocess.run([str(tool), str(img), "--rw", "ops", str(script), str(pool)], capture_output=True, env=e, timeout=timeout)
    out = r.stdout.decode("utf-8", "replace")
    err = r.stderr.decode("utf-8", "replace")
    if r.returncode not in (0, 1) or "runtime error" in err or "Sanitizer" in err:
        raise AssertionError(f"{tool.name} ops with {env}: status {r.returncode}\n{out[-1500:]}\n{err[-5000:]}")
    answers = {}
    for line in out.splitlines():
        p = line.split()
        if len(p) == 2 and p[0].isdigit():
            answers[int(p[0])] = int(p[1])
    return answers, out, err


def op_counts(out):
    """{line: (allocs, reads, writes)} from a run with RV_COUNT=1."""
    c = {}
    for m in re.finditer(r"^rv op (\d+) allocs (\d+) reads (\d+) writes (\d+)$", out, re.M):
        c[int(m.group(1))] = (int(m.group(2)), int(m.group(3)), int(m.group(4)))
    return c


def fsck(img):
    return ext4ops.fsck(img)


def state(img):
    return ext4ops.fs_state(img)


def where(err):
    """The driver's frames of the stack printed at the injected failure (function names and lines in kernel/fs)."""
    frames = []
    for line in err.splitlines():
        m = re.search(r"#\d+ 0x[0-9a-f]+ in (\w+) (\S+)", line)
        if m and "kernel/fs/" in m.group(2):
            frames.append(f"{m.group(1)} ({m.group(2).rsplit('/', 1)[-1]})")
    return frames


class Fault:
    """One injected fault and what came of it."""

    def __init__(self, op_line, op, kind, n, answer, st, problems, frames):
        self.op_line, self.op, self.kind, self.n, self.answer, self.state, self.problems, self.frames = op_line, op, kind, n, answer, st, problems, frames

    def bad(self):
        return self.state == "clean" and bool(self.problems)

    def __str__(self):
        return (f"op {self.op_line} {self.op[0]} {' '.join(map(str, self.op[1][:3]))}: {self.kind} {self.n} failed, the op answered {self.answer}, "
                f"state {self.state!r}, e2fsck -fn: {'; '.join(self.problems[:6]) or 'clean'}\n      at {' <- '.join(self.frames[:10])}")


def sweep(workdir, ops, pool, mkfs_args, kinds=("alloc", "read"), targets=None, sample=None, seed=1, tool=None, log=None, hot=0, stop=False):
    """Every op of `ops` in `targets` (line numbers; None: all; hot=K: the K ops that allocate most), every fault point of each kind in it (or `sample` of them at
    random): a fresh copy of the volume, the script with that one fault, the unmount; then the volume's state and e2fsck. Returns [Fault] (.bad(): the findings)."""
    tool = tool or RV
    workdir = Path(workdir)
    workdir.mkdir(parents=True, exist_ok=True)
    base, img, script, poolp = workdir / "base.img", workdir / "work.img", workdir / "sweep.ops", workdir / "pool.bin"
    mkfs(base, **mkfs_args)
    write_script(script, ops)
    poolp.write_bytes(pool)
    copy_image(base, img)
    answers, out, err = rv_run(tool, img, script, poolp, {"RV_COUNT": "1"})
    counts = op_counts(out)
    rnd = random.Random(seed)
    results = []
    lines = targets if targets is not None else sorted(counts)
    if hot:
        lines = sorted(sorted(counts, key=lambda k: -counts[k][0])[:hot])
        if log:
            log(f"the {hot} ops that allocate most: " + ", ".join(f"{k} {ops[k - 1][0] if k <= len(ops) else 'unmount'} ({counts[k][0]} allocs, {counts[k][1]} reads)" for k in lines))
    for line in lines:
        if line not in counts:
            continue
        for kind in kinds:
            k = {"alloc": 0, "read": 1, "write": 2}[kind]
            total = counts[line][k]
            points = list(range(1, total + 1))
            if sample and len(points) > sample:
                points = sorted(rnd.sample(points, sample))
            for n in points:
                copy_image(base, img)
                ans, o, e = rv_run(tool, img, script, poolp, {"RV_OP": str(line), f"RV_FAIL_{kind.upper()}": str(n)})
                st = state(img)
                problems = []
                if st == "clean" or kind == "write":
                    rc, problems = fsck(img)
                    if rc and not problems:
                        problems = [f"e2fsck status {rc}"]
                op = ops[line - 1] if line <= len(ops) else ("unmount", [])
                f = Fault(line, op, kind, n, ans.get(line), st, problems, where(e))
                results.append(f)
                if log and (f.bad() or (kind == "write" and st == "clean")):
                    log(str(f))
                if stop and f.bad() and (stop is True or stop(f)):
                    return results
    return results


def gen_ops(seed, steps, big_dir=True):
    """A random sequence of operations made against a Linux directory (tests/host/ext4ops.py), and its pool."""
    rnd = random.Random(seed)
    pool = random.Random(seed ^ 0x5EED).randbytes(ext4ops.POOL_SIZE)
    mroot = Path(tempfile.mkdtemp(prefix="rv-model-"))
    try:
        model = ext4ops.Model(mroot)
        gen = ext4ops.Gen(rnd, model)
        first = [("mkdir", ["/big", "755"]), ("mkdir", ["/small", "700"])]
        seq = [(op, a) for op, a in first]
        for op, a in first:
            model.apply(op, a, pool)
        seq += [(op, a) for op, a, _ in gen.sequence(steps, pool)]
    finally:
        for fd in model.fds.values():
            os.close(fd)
        subprocess.run(["chmod", "-R", "u+rwX", str(mroot)], capture_output=True)
        shutil.rmtree(mroot, ignore_errors=True)
    return [(op, a) for op, a in seq if op not in ("remount", "crash")], pool


def hash_seed(img):
    """The volume's directory hash: (version as the driver numbers it, the seed as four words)."""
    out = subprocess.run(["dumpe2fs", "-h", str(img)], capture_output=True, text=True).stdout
    alg = re.search(r"Default directory hash:\s+(\S+)", out).group(1)
    uuid = re.search(r"Directory Hash Seed:\s+(\S+)", out).group(1).replace("-", "")
    b = bytes.fromhex(uuid)
    words = [int.from_bytes(b[4 * k:4 * k + 4], "little") for k in range(4)]
    version = {"legacy": 0, "half_md4": 1, "tea": 2}[alg]
    if "unsigned_directory_hash" in out:
        version += 3
    return version, words


def colliding_pairs(tool, img, pairs):
    """`pairs` pairs of names that share their directory hash on this volume (ext4review collide)."""
    version, words = hash_seed(img)
    r = subprocess.run([str(tool), "collide", str(version), ",".join(f"{w:x}" for w in words), str(pairs)], capture_output=True, text=True)
    if r.returncode:
        raise RuntimeError(f"collide: {r.returncode} {r.stderr[-500:]}")
    return [tuple(line.split()[1:3]) for line in r.stdout.splitlines() if line.strip()]


def scripted_on(tool, workdir, img, rounds, pool, log=None):
    """ext4ops.scripted() on a volume made beforehand: each round applied to a Linux directory and to the image, then the answers, e2fsck -fn and debugfs compared."""
    workdir = Path(workdir)
    pool_path = workdir / "pool.bin"
    pool_path.write_bytes(pool)
    mroot = Path(tempfile.mkdtemp(prefix="rv-model-", dir=workdir))
    model = ext4ops.Model(mroot)
    try:
        for k, ops in enumerate(rounds):
            expect = [model.apply(op, a, pool) for op, a in ops]
            answers, err = ext4ops.run_tool(tool, img, ops, pool_path, workdir)
            for i, (op, a) in enumerate(ops):
                if answers.get(i + 1) != expect[i]:
                    raise AssertionError(f"round {k}: operation {i + 1} {op} {a[:3]}: the tool answered {answers.get(i + 1)}, Linux {expect[i]}")
            rc, problems = ext4ops.fsck(img)
            if rc != 0 or problems:
                raise AssertionError(f"e2fsck -fn after round {k}: status {rc}\n" + "\n".join(problems[:40]))
            bad = ext4ops.compare(img, model, workdir / "dump")
            if bad:
                raise AssertionError(f"after round {k} the image differs from the model:\n" + "\n".join(bad[:30]))
            if log:
                log(f"  round {k}: {len(ops)} operations, e2fsck clean, debugfs equals the model")
    finally:
        subprocess.run(["chmod", "-R", "u+rwX", str(mroot)], capture_output=True)
        shutil.rmtree(mroot, ignore_errors=True)


def collision_rounds(pairs, seed=17):
    """A directory filled with names that come in pairs of one hash (random order), a third removed, pairs renamed out and in under other colliding names, refilled."""
    r = random.Random(seed)
    names = [n for p in pairs for n in p]
    order = names[:]
    r.shuffle(order)
    half = len(pairs) // 2
    first, rest = order[: len(order) * 3 // 4], order[len(order) * 3 // 4:]
    grow = [("mkdir", ["/d", "755"]), ("mkdir", ["/e", "755"])] + [("create", ["/d/" + n, "644"]) for n in first]
    shrink = [("unlink", ["/d/" + n]) for n in first[::3]]
    moves = [("rename", ["/d/" + n, "/e/" + n]) for n in first[1::5]] + [("rename", ["/e/" + n, "/d/" + m]) for n, m in zip(first[1::5], rest[: half // 4])]
    regrow = [("create", ["/d/" + n, "600"]) for n in rest[half // 4:]] + [("create", ["/d/" + n, "600"]) for n in first[::3]]
    return [grow, shrink + moves, regrow]


def randomized_variant(tool, workdir, steps, seed, block, mkfs_opts, size_mb, round_len=2500, post=(), log=print):
    """ext4ops.randomized() on a volume that `post` changes right after mkfs.ext4 made it (each a command line with {img}: tune2fs -E hash_alg=tea, debugfs -w -R
    "ssv flags 2" for the unsigned hash, tune2fs -U for a volume whose checksums use the stored seed ...)."""
    real = ext4ops.run

    def run(cmd, **kw):
        r = real(cmd, **kw)
        if cmd and cmd[0] == "mkfs.ext4" and not r.returncode:
            img = cmd[-2]
            for p in post:
                pr = subprocess.run(["sh", "-c", p.replace("{img}", img)], capture_output=True, text=True)
                if pr.returncode:
                    raise RuntimeError(f"{p}: {pr.stdout}{pr.stderr}")
        return r
    ext4ops.run = run
    try:
        return ext4ops.randomized(tool, workdir, steps, seed, block, mkfs_opts, size_mb, round_len, log=log)
    finally:
        ext4ops.run = real


POOL = random.Random(99).randbytes(1 << 16)


@unittest.skipUnless(HAVE_TOOLS, "needs gcc, mkfs.ext4, debugfs and e2fsck (WSL's Ubuntu on Windows)")
class Review(unittest.TestCase):
    """One test per finding of docs/reviews/2026-12-01-ext4.md that a host test can show. A failing test is a finding that is still open."""

    @classmethod
    def setUpClass(cls):
        build()
        WORK.mkdir(parents=True, exist_ok=True)

    def assert_no_bad(self, name, ops, kinds, targets=None, hot=0, tool=None, at=None, pool=None, **mk):
        """No fault of `kinds` in the ops `targets` leaves a volume that says clean and fails e2fsck -fn (at: only faults whose stack has this function)."""
        mkfs_args = dict(block=mk.get("block", 4096), opts=mk.get("opts", ("-O", "^has_journal")), size_mb=mk.get("size_mb", 16))
        match = (lambda f: any(fr.startswith(at + " ") for fr in f.frames)) if at else True
        res = sweep(WORK / name, ops, pool or POOL, mkfs_args, kinds=kinds, targets=targets, hot=hot, tool=tool or RV, stop=match)
        bad = [f for f in res if f.bad() and (match is True or match(f))]
        self.assertTrue(res, "no fault point was swept")
        self.assertEqual([], [str(f) for f in bad], f"{len(res)} faults injected: a volume that says clean fails e2fsck -fn")

    def test_f1_an_unlink_whose_release_fails_leaves_a_clean_volume_with_a_lost_inode(self):
        """F1: ext4_file_close() frees the Ext4File even when e4_inode_release() failed (ext_cut's buffer, a bitmap read): the inode keeps its bitmap bit and its
        blocks with links 0, nothing remembers it, and the next sync marks the volume clean. e2fsck -fn: inode and block bitmap differences."""
        ops = [("create", ["/f", "644"])] + [("write", ["/f", str(k * 8192), "4096", str(k)]) for k in range(12)] + [("unlink", ["/f"])]
        self.assert_no_bad("f1", ops, ("alloc",), targets=[len(ops)])

    def test_f2_a_create_whose_directory_flush_fails_leaves_an_entry_to_a_free_inode(self):
        """F2: ext4_create() adds the name, then ext4_inode_flush(dir) fails (a read of the directory's inode table block or of its group descriptor), and
        undo_inode() frees the new inode while the name stays: an entry pointing at a free inode, which the next create hands out again (two names, one link)."""
        ops = [("mkdir", ["/d", "755"])] + [("create", [f"/d/file-{k:03d}", "644"]) for k in range(40)] + [("create", ["/d/after", "644"])]
        self.assert_no_bad("f2", ops, ("read",), targets=list(range(30, 42)), tool=RV8, block=1024)

    def test_f2_a_link_whose_inode_flush_fails_keeps_one_link_for_two_names(self):
        """F2, by another road: ext4_link() adds the name, raises the count in memory (nlink_inc and stamp do not set idirty) and flushes the inode; when that flush
        fails nothing marks the inode changed, the raised count is never written, and two names share an inode whose link count is 1."""
        # /b is a linear directory of several blocks (no dir_index): dir_add reads them all, which pushes f's inode table block out of the eight slots, so the
        # flush that follows reads it again
        ops = [("mkdir", ["/a", "755"]), ("mkdir", ["/b", "755"]), ("create", ["/a/f", "644"])] + \
              [("create", [f"/b/x{k:03d}", "644"]) for k in range(300)] + [("link", ["/a/f", f"/b/l{k}"]) for k in range(6)]
        self.assert_no_bad("f2link", ops, ("read",), targets=list(range(304, 310)), tool=RV8, block=1024, at="ext4_link",
                           opts=("-O", "^has_journal,^dir_index"))

    def test_f3_a_hash_leaf_split_that_fails_halfway_corrupts_the_directory(self):
        """F3: dx_split_leaf() grows the directory first (dir_grow: the block is mapped) and fills the new leaf afterwards; an allocation that fails in between
        leaves a block of whatever the disk held inside the directory ("directory corrupted"); a read that fails in dx_insert_slot() after both leaves were
        rewritten leaves the upper half of the names in a leaf the index does not reach (lookups miss them, and the same name can be created twice)."""
        names = [f"name-{k:04d}-" + "x" * 30 for k in range(240)]
        ops = [("mkdir", ["/d", "755"])] + [("create", ["/d/" + n, "644"]) for n in names]
        self.assert_no_bad("f3", ops, ("alloc", "read"), hot=12, tool=RV8, block=1024, size_mb=16)

    def test_f4_truncating_a_file_whose_extent_root_says_too_many_entries_overruns_the_root(self):
        """F4: ext_truncate() checks the root's magic and depth but not its entry count; ext_cut() then walks EH_ENT entries of a 60-byte copy. A volume that is
        "clean" but damaged (one changed byte in an inode) makes truncate and unlink read and write past the buffer (in the kernel: other heap memory, and
        free_blocks() of whatever block numbers lie there)."""
        w = WORK / "f4"
        w.mkdir(parents=True, exist_ok=True)
        img, script, poolp = w / "a.img", w / "mk.ops", w / "pool.bin"
        mkfs(img)
        poolp.write_bytes(POOL)
        write_script(script, [("create", ["/f", "644"])] + [("write", ["/f", str(k * 16384), "4096", "0"]) for k in range(3)])
        rv_run(RV, img, script, poolp)
        r = subprocess.run(["debugfs", "-w", "-R", "sif /f block[0] 0x0014f30a", str(img)], capture_output=True, text=True)
        self.assertEqual(r.returncode, 0, r.stderr)
        for op in (("truncate", ["/f", "100"]), ("unlink", ["/f"])):
            work = w / "b.img"
            copy_image(img, work)
            write_script(script, [op])
            e = dict(ENV)
            r = subprocess.run([str(RV), str(work), "--rw", "ops", str(script), str(poolp)], capture_output=True, env=e, timeout=120)
            err = r.stderr.decode("utf-8", "replace")
            self.assertNotIn("runtime error", err, f"{op[0]} of a file whose extent root says 20 entries:\n{err[-1500:]}")
            self.assertNotIn("Sanitizer", err, f"{op[0]}:\n{err[-1500:]}")

    def test_f5_a_new_inode_that_cannot_be_opened_is_left_with_a_mode_and_no_deletion_time(self):
        """F5: new_inode() writes the whole inode, then ext4_file_open() fails (no memory) and only the bitmap bit is given back: e2fsck -fn "Deleted inode N has
        zero dtime" on a volume that says clean."""
        ops = [("mkdir", ["/d", "755"]), ("create", ["/d/x", "644"]), ("symlink", ["../" + "t" * 100, "/d/l"])]
        self.assert_no_bad("f5", ops, ("alloc",), targets=[2, 3])

    def test_f6_a_rename_that_fails_after_adding_the_new_name_leaves_two_names_and_one_link(self):
        """F6: ext4_rename() adds the new name (or points the old one's place at the source), then looks the old name up again and removes it; when that lookup or
        the removal fails (a read), both names stay and the link count says one: unlinking either frees the inode under the other."""
        ops = [("mkdir", ["/a", "755"]), ("mkdir", ["/b", "755"])] + [("create", [f"/a/f{k:03d}", "644"]) for k in range(30)] + \
              [("rename", [f"/a/f{k:03d}", f"/b/g{k:03d}"]) for k in range(0, 30, 3)]
        self.assert_no_bad("f6", ops, ("read",), targets=list(range(33, 43)), tool=RV8, block=1024)

    def test_f9_a_failed_flush_at_the_last_close_loses_what_was_written(self):
        """F9: ext4_file_close() flushes a changed inode and ignores the answer (ext4_core.c, `else if (f->idirty) ext4_inode_flush(f)`), then frees the Ext4File;
        ext4_sync() ignores it too. When the inode table block has left the cache and reading it again fails, the new size and extent root are gone: write() and
        close() both said yes, the blocks stay allocated with no file pointing at them, and the volume is marked clean (e2fsck: block bitmap differences)."""
        ops = [("mkdir", ["/d", "755"]), ("create", ["/f", "644"]), ("open", ["0", "/f"]), ("writeh", ["0", "0", "3000", "0"])] + \
              [("create", [f"/d/g{k:02d}", "644"]) for k in range(40)] + [("close", ["0"])]
        self.assert_no_bad("f9", ops, ("read",), targets=[len(ops)], tool=RV8, block=1024)

    def test_f11_an_allocation_whose_descriptor_update_fails_keeps_its_bits(self):
        """F11: alloc_blocks() sets the bits, then bitmap_done() rewrites the group descriptor (counts, bitmap checksum); when that block has to be read again and
        the read fails, the error goes back with the bits still set: blocks no file owns, the descriptor's count and checksum stale (free_blocks(), alloc_inode()
        and free_inode_bit() have the same two steps)."""
        ops = [("create", ["/f", "644"])] + [("write", ["/f", str(k * 2048), "1024", str(k)]) for k in range(60)] + [("write", ["/f", "1024", "1024", "7"])]
        self.assert_no_bad("f11", ops, ("read",), targets=[len(ops)], tool=RV8, block=1024, at="alloc_blocks")

    def test_f12_an_extent_split_whose_parent_cannot_be_read_loses_extents(self):
        """F12: ext_split() stores the shortened node and the new one, then reads the parent to link the new one in; when that read fails, the moved extents are in
        no tree any more: the file's data in them is gone, its blocks are allocated to nobody (the fragment rounds of ext4ops.py on 1 KiB blocks)."""
        rounds = ext4ops.fragment_rounds(1500, 1024, seed=1)
        ops = [x for r in rounds for x in r]
        self.assert_no_bad("f12", ops, ("read",), targets=[1508], tool=RV8, block=1024, size_mb=32, at="ext_split",
                           pool=random.Random(13).randbytes(ext4ops.POOL_SIZE))

    def test_f8_a_listing_returns_untouched_names_twice_when_a_leaf_splits(self):
        """F8: ext4_dir_next() walks a hash-tree directory block by block, and dx_split_leaf() moves the upper half of a leaf to a new block at the end: a listing
        that is half done when names are added sees names it has already returned again (Linux lists such a directory in hash order, with the hash as the
        cookie). POSIX leaves only the names added or removed meanwhile unspecified."""
        w = WORK / "f8"
        w.mkdir(parents=True, exist_ok=True)
        img, script, poolp = w / "a.img", w / "mk.ops", w / "pool.bin"
        mkfs(img)
        poolp.write_bytes(POOL)
        write_script(script, [("mkdir", ["/d", "755"])] + [("create", [f"/d/old-name-{k:04d}", "644"]) for k in range(400)])
        rv_run(RV, img, script, poolp)
        r = subprocess.run([str(RV), "readdir-split", str(img), "/d", "800"], capture_output=True, text=True, env=ENV, timeout=300)
        m = re.search(r"(\d+) of the old names returned twice, (\d+) never", r.stdout)
        self.assertIsNotNone(m, r.stdout + r.stderr[-2000:])
        self.assertEqual((m.group(1), m.group(2)), ("0", "0"), r.stdout)

    def test_f10_damage_the_writer_notices_is_not_recorded(self):
        """F10: the writer notices some damage (a block freed twice: free_blocks(); a bitmap that contradicts its descriptor: alloc_blocks(), bitmap_w(); an inode
        whose release failed: e4_inode_release()) and only logs it; no path sets the superblock's error state (s_state bit 1), so the next sync writes "clean" and
        the next mount takes the volume read-write without a check. A file whose block a damaged bitmap calls free is removed here: e2fsck would complain either
        way, but the writer saw it and the volume must not say "clean" afterwards."""
        w = WORK / "f10"
        w.mkdir(parents=True, exist_ok=True)
        img, script, poolp = w / "a.img", w / "mk.ops", w / "pool.bin"
        mkfs(img)
        poolp.write_bytes(POOL)
        write_script(script, [("create", ["/f", "644"]), ("write", ["/f", "0", "4096", "0"])])
        rv_run(RV, img, script, poolp)
        bm = subprocess.run(["debugfs", "-R", "bmap /f 0", str(img)], capture_output=True, text=True).stdout.strip()
        self.assertTrue(bm.isdigit(), bm)
        subprocess.run(["debugfs", "-w", "-R", f"freeb {bm}", str(img)], capture_output=True, text=True, check=True)
        write_script(script, [("unlink", ["/f"])])
        ans, out, err = rv_run(RV, img, script, poolp)
        self.assertIn("needs e2fsck", err, "the writer did not notice the block that was already free")
        self.assertNotEqual(state(img), "clean", "the writer logged damage and then marked the volume clean")

    def test_a_failed_device_write_never_leaves_the_volume_clean(self):
        """No finding: a device write that fails (once, anywhere in 60 random operations or the unmount) leaves the volume "not clean" (wr_err is sticky), so the next
        mount refuses -o rw and e2fsck repairs it, as docs/EXT4.md says."""
        ops, pool = gen_ops(7, 60)
        res = sweep(WORK / "wfault", ops, pool, dict(block=4096, opts=("-O", "^has_journal"), size_mb=32), kinds=("write",), sample=3, seed=7)
        self.assertTrue(res)
        clean = [str(f) for f in res if f.state == "clean"]
        self.assertEqual([], clean, f"{len(res)} write faults: the volume said clean after a failed write")

    def test_rename_and_link_edge_cases_answer_as_linux(self):
        """No finding: the rename and link cases of the brief one by one, each against Linux (answer, then e2fsck -fn and debugfs after the round): onto itself, onto
        another name of the same inode (in the same and in another directory: nothing happens), a directory below itself, onto its own parent, over a non-empty and
        an empty directory (in the same and in another parent), file onto directory and back, a file onto another file's hard link, then a loop of create and
        remove of one name, in a linear directory and in a hash tree."""
        w = WORK / "rename"
        w.mkdir(parents=True, exist_ok=True)
        img = w / "r.img"
        mkfs(img, block=1024, size_mb=16)
        setup = [("mkdir", ["/a", "755"]), ("mkdir", ["/b", "755"]), ("create", ["/a/f", "644"]), ("write", ["/a/f", "0", "5000", "1"]),
                 ("link", ["/a/f", "/a/g"]), ("link", ["/a/f", "/b/h"]), ("mkdir", ["/d1", "755"]), ("mkdir", ["/d1/d2", "755"]), ("mkdir", ["/d1/d2/d3", "755"]),
                 ("mkdir", ["/e1", "700"]), ("mkdir", ["/e2", "755"]), ("mkdir", ["/p1", "755"]), ("mkdir", ["/p2", "755"]), ("mkdir", ["/p1/c", "755"]),
                 ("mkdir", ["/p1/c2", "755"]), ("mkdir", ["/p2/c3", "755"]), ("create", ["/x", "600"]), ("create", ["/y", "600"]), ("link", ["/y", "/b/yy"]),
                 ("mkdir", ["/big", "755"])] + [("create", [f"/big/n{k:03d}-" + "q" * 40, "644"]) for k in range(120)]
        cases = [("rename", ["/a/f", "/a/f"]), ("rename", ["/a/f", "/a/g"]), ("rename", ["/a/g", "/b/h"]), ("rename", ["/d1", "/d1/d2/d3/x"]),
                 ("rename", ["/d1/d2", "/d1/d2/d3"]), ("rename", ["/d1/d2/d3", "/d1"]), ("rename", ["/d1/d2", "/e2"]), ("rename", ["/e1", "/e2"]),
                 ("rename", ["/x", "/d1"]), ("rename", ["/d1", "/x"]), ("rename", ["/p1/c", "/p2/c"]), ("rename", ["/p1/c2", "/p2/c3"]),
                 ("rename", ["/x", "/b/yy"]), ("rename", ["/p2/c", "/p2/c/inside"]), ("rename", ["/p2", "/p1/p2"]), ("link", ["/p1", "/p1/l"]),
                 ("rename", ["/b/h", "/big/hh"]), ("unlink", ["/a/f"]), ("rename", ["/big/hh", "/a/f"])]
        loop = []
        for k in range(400):
            loop += [("create", ["/big/again", "644"]), ("rename", ["/big/again", "/big/n000-" + "q" * 40]), ("create", ["/a/z", "644"]), ("link", ["/a/z", "/big/zz"]),
                     ("unlink", ["/a/z"]), ("unlink", ["/big/zz"])]
        scripted_on(RV, w, img, [setup, cases, loop], POOL)

    def test_hash_collisions_continue_across_leaves(self):
        """No finding: a 1 KiB-block directory of 2000 names in pairs that share their hash (a leaf split between two of them sets the continuation bit) is grown,
        thinned, renamed in and out of and grown again; every answer is Linux's, e2fsck -fn is silent and debugfs equals the model after each round, and every name
        is found through the tree (2026-12-01 by hand: 8000 names, 56 of 320 index entries with the continuation bit, a two-level tree)."""
        w = WORK / "coll"
        w.mkdir(parents=True, exist_ok=True)
        img = w / "coll.img"
        mkfs(img, block=1024, size_mb=32)
        pairs = colliding_pairs(RV, img, 1000)
        self.assertEqual(len(pairs), 1000)
        scripted_on(RV, w, img, collision_rounds(pairs), POOL)
        r = subprocess.run([str(RV), str(img), "lookups", "/d"], capture_output=True, text=True)
        m = re.search(r"names=(\d+) found=(\d+).* dx_fallback=(\d+)", r.stdout)
        self.assertIsNotNone(m, r.stdout)
        self.assertEqual(m.group(1), m.group(2))
        self.assertEqual(m.group(3), "0")


def main(argv):
    import argparse
    ap = argparse.ArgumentParser()
    ap.add_argument("cmd", choices=["sweep", "collide", "variant"])
    ap.add_argument("--post", action="append", default=[], help="variant: a command run on {img} right after mkfs.ext4")
    ap.add_argument("--round", type=int, default=2500)
    ap.add_argument("--pairs", type=int, default=3000)
    ap.add_argument("workdir")
    ap.add_argument("--kind", default="alloc,read")
    ap.add_argument("--steps", type=int, default=200)
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--block", type=int, default=4096)
    ap.add_argument("--mkfs", default="-O ^has_journal")
    ap.add_argument("--size", type=int, default=32)
    ap.add_argument("--sample", type=int, default=0, help="fault points per op and kind (0: all)")
    ap.add_argument("--ops", default="", help="only these op lines (comma separated)")
    ap.add_argument("--small-cache", action="store_true")
    ap.add_argument("--hot", type=int, default=0, help="sweep only the K ops that allocate most")
    ap.add_argument("--script", default="random", help="random, bigdir, fragment, or a file of ops (tab-separated, as ext4tool reads them)")
    ap.add_argument("--n", type=int, default=600, help="--script bigdir: names; fragment: extents")
    o = ap.parse_args(argv)
    build()
    if o.cmd == "variant":
        n = randomized_variant(RV8 if o.small_cache else RV, o.workdir, o.steps, o.seed, o.block, o.mkfs.split(), o.size, o.round, post=o.post,
                               log=lambda s: print(s, flush=True))
        print(f"{n} operations: every answer as Linux's, e2fsck clean and debugfs equal to the model after every round")
        return 0
    if o.cmd == "collide":
        w = Path(o.workdir)
        w.mkdir(parents=True, exist_ok=True)
        img = w / "coll.img"
        mkfs(img, block=o.block, opts=tuple(o.mkfs.split()), size_mb=o.size)
        pairs = colliding_pairs(RV, img, o.pairs)
        print(f"{len(pairs)} pairs of names with one hash; first {pairs[:2]}", flush=True)
        scripted_on(RV8 if o.small_cache else RV, w, img, collision_rounds(pairs, o.seed), random.Random(o.seed).randbytes(1 << 16), log=lambda s: print(s, flush=True))
        r = subprocess.run([str(RV), str(img), "dxinfo", "/d"], capture_output=True, text=True)
        print(r.stdout.strip())
        r = subprocess.run([str(RV), str(img), "lookups", "/d"], capture_output=True, text=True)
        print(r.stdout.strip())
        return 0
    if o.script == "random":
        ops, pool = gen_ops(o.seed, o.steps)
    elif o.script not in ("bigdir", "fragment"):
        ops = [(l.split("\t")[0], l.split("\t")[1:]) for l in Path(o.script).read_text(encoding="utf-8").splitlines() if l.strip()]
        pool = POOL
    else:
        rounds = ext4ops.bigdir_rounds(o.n, seed=o.seed) if o.script == "bigdir" else ext4ops.fragment_rounds(o.n, o.block, seed=o.seed)
        ops = [x for r in rounds for x in r]
        pool = random.Random(o.seed).randbytes(ext4ops.POOL_SIZE)
    targets = [int(x) for x in o.ops.split(",")] if o.ops else None
    res = sweep(o.workdir, ops, pool, dict(block=o.block, opts=tuple(o.mkfs.split()), size_mb=o.size), kinds=tuple(o.kind.split(",")), targets=targets,
                sample=o.sample or None, seed=o.seed, tool=RV8 if o.small_cache else RV, log=lambda s: print(s, flush=True), hot=o.hot)
    bad = [f for f in res if f.bad()]
    print(f"{len(res)} faults injected, {sum(1 for f in res if f.state == 'clean')} left the volume clean, {len(bad)} of those failed e2fsck -fn")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
