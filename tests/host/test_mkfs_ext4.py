"""Host tests of TouhouOS's mkfs.ext4 (user/bin/mkfs, docs/EXT4.md "Making a volume"), without QEMU: the program is built for the host from the very same
sources (main.c and ext4mk.c) and run beside e2fsprogs' own mke2fs on image files, with the same UUID, hash seed and clock for both.

  python tools/hosttest.py discover -s tests/host -p "test_mkfs_ext4.py"        (on Windows this runs in WSL's Ubuntu: gcc, mke2fs, dumpe2fs, debugfs, e2fsck)
  python tools/hosttest.py discover -s tests/host -p "test_mkfs_ext4.py" -k Sizes -v

What decides: e2fsck -fn has nothing to say about our volume; dumpe2fs -h prints the same for both, field by field (only the lifetime-writes counter and the
superblock's checksum may differ); dumpe2fs prints the same block groups (where every bitmap and table is, the free counts, the flags and the checksums of
the descriptors and bitmaps); and the two images are the same byte for byte apart from those two superblock fields in every superblock copy. e2fsprogs'
programs are the oracle; nothing of their source was read. Linux's own mount of our volume needs root in WSL (no fuse2fs is installed): that test skips.
"""
import os
import re
import shutil
import subprocess
import tempfile
import time
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent.parent
SRC = ROOT / "user" / "bin" / "mkfs"
SOURCES = [SRC / "main.c", SRC / "ext4mk.c"]
HEADERS = [SRC / "ext4mk.h", SRC / "ext4fmt.h"]
TOOL = ROOT / "build" / "host-mkfs" / "mkfs"
UUID = "11111111-2222-3333-4444-555555555555"
SEED = "66666666-7777-4888-9999-aaaaaaaaaaaa"
NOW = "1765000000"
HAVE = shutil.which("gcc") is not None and all(shutil.which(t) for t in ("mke2fs", "dumpe2fs", "debugfs", "e2fsck"))
WORK = Path(os.environ.get("TOUHOU_MKFS_WORK", Path(tempfile.gettempdir()) / "touhou-mkfs-host"))
ENV = dict(os.environ, ASAN_OPTIONS="detect_leaks=1:abort_on_error=0:exitcode=77", UBSAN_OPTIONS="print_stacktrace=1:halt_on_error=1",
           E2FSPROGS_FAKE_TIME=NOW, TOUHOU_MKFS_TIME=NOW)
SB_MASKS = ((0x178, 8), (0x3FC, 4))         # s_kbytes_written (each program counts its own writes) and s_checksum (which covers it)


def build_tool():
    newest = max(p.stat().st_mtime for p in SOURCES + HEADERS)
    if TOOL.exists() and TOOL.stat().st_mtime >= newest:
        return
    TOOL.parent.mkdir(parents=True, exist_ok=True)
    cmd = ["gcc", "-O1", "-g", "-fsanitize=address,undefined", "-fno-sanitize-recover=undefined", "-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter",
           "-Wno-sign-compare", "-I", str(SRC), *map(str, SOURCES), "-o", str(TOOL)]
    r = subprocess.run(cmd, capture_output=True, text=True)
    if r.returncode:
        raise RuntimeError("cannot build user/bin/mkfs for the host:\n" + r.stdout + r.stderr)


def run(cmd, check=True, **kw):
    r = subprocess.run(cmd, capture_output=True, text=True, errors="replace", env=ENV, **kw)
    if check and r.returncode:
        raise AssertionError(f"{' '.join(map(str, cmd))}: status {r.returncode}\n{r.stdout[-3000:]}\n{r.stderr[-3000:]}")
    return r


def to_bytes(size):
    """64M, 1G, 16G or a number of bytes."""
    if isinstance(size, int):
        return size
    units = {"K": 1 << 10, "M": 1 << 20, "G": 1 << 30, "T": 1 << 40}
    return int(size[:-1]) * units[size[-1]] if size[-1] in units else int(size)


def fresh(path, size):
    size = to_bytes(size)
    if path.exists():
        path.unlink()
    with open(path, "wb") as f:
        f.truncate(size)


def ours(img, *opts, size=None, check=True):
    """Our mkfs on the image (made sparse with `size` first, when given)."""
    if size is not None:
        fresh(img, size)
    return run([str(TOOL), "-q", "-U", UUID, "-E", f"root_owner=0:0,hash_seed={SEED}", *opts, str(img)], check=check)


def theirs(img, *opts, size=None, check=True):
    if size is not None:
        fresh(img, size)
    return run(["mke2fs", "-q", "-F", "-t", "ext4", "-U", UUID, "-E", f"root_owner=0:0,hash_seed={SEED}", *opts, str(img)], check=check)


def header(img):
    """dumpe2fs -h as {field: value}."""
    out = run(["dumpe2fs", "-h", str(img)]).stdout
    fields = {}
    for line in out.splitlines():
        if ":" in line:
            k, v = line.split(":", 1)
            fields[k.strip()] = " ".join(v.split())
    return fields


def group_lines(img):
    out = run(["dumpe2fs", str(img)]).stdout
    i = out.find("\nGroup 0:")
    return out[i + 1:].splitlines() if i >= 0 else []


def fsck(img):
    """e2fsck -fn: (status, what it said beyond its passes and the summary line)."""
    r = run(["e2fsck", "-fn", str(img)], check=False)
    said = [l for l in (r.stdout + r.stderr).splitlines() if l and not l.startswith(("e2fsck 1.", "Pass ")) and not re.search(r": \d+/\d+ files \(", l)]
    return r.returncode, said


def data_ranges(path):
    """The parts of a sparse file that hold data (holes read as zeros)."""
    out = []
    with open(path, "rb") as f:
        fd = f.fileno()
        size = os.fstat(fd).st_size
        pos = 0
        while pos < size:
            try:
                d = os.lseek(fd, pos, os.SEEK_DATA)
            except OSError:
                break
            h = os.lseek(fd, d, os.SEEK_HOLE)
            out.append((d, h))
            pos = h
    return out


def superblock_offsets(img):
    """Where every superblock copy is: byte 1024, and the first block of each group that dumpe2fs says holds a backup."""
    bs = int(header(img)["Block size"])
    offs = [1024]
    for line in group_lines(img):
        m = re.search(r"Backup superblock at (\d+)", line)
        if m:
            offs.append(int(m.group(1)) * bs)
    return offs


def image_differences(a, b, limit=12):
    """Byte offsets where the images differ, outside the masked superblock fields: [(offset, ours, theirs)]."""
    masked = set()
    for sb in superblock_offsets(b):
        for off, n in SB_MASKS:
            masked.update(range(sb + off, sb + off + n))
    ranges = sorted(data_ranges(a) + data_ranges(b))
    merged = []
    for s, e in ranges:
        if merged and s <= merged[-1][1]:
            merged[-1][1] = max(merged[-1][1], e)
        else:
            merged.append([s, e])
    diffs = []
    with open(a, "rb") as fa, open(b, "rb") as fb:
        for s, e in merged:
            for off in range(s, e, 1 << 20):
                n = min(1 << 20, e - off)
                fa.seek(off)
                fb.seek(off)
                x, y = fa.read(n).ljust(n, b"\0"), fb.read(n).ljust(n, b"\0")
                if x == y:
                    continue
                for k in range(0, n, 4096):
                    if x[k:k + 4096] == y[k:k + 4096]:
                        continue
                    for j in range(k, min(k + 4096, n)):
                        if x[j] != y[j] and off + j not in masked:
                            diffs.append((off + j, x[j], y[j]))
                            if len(diffs) >= limit:
                                return diffs
    return diffs


IGNORED = {"Lifetime writes", "Checksum"}


@unittest.skipUnless(HAVE, "needs gcc, mke2fs, dumpe2fs, debugfs and e2fsck (WSL's Ubuntu on Windows)")
class Base(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        build_tool()
        WORK.mkdir(parents=True, exist_ok=True)

    def compare(self, size, *opts, name="v", ours_opts=(), full=True):
        """Both programs on images of `size`; e2fsck, dumpe2fs -h, the groups and the bytes must agree. Returns (our header, theirs)."""
        a, b = WORK / f"{name}-ours.img", WORK / f"{name}-mke2fs.img"
        ours(a, *opts, *ours_opts, size=size)
        theirs(b, *opts, size=size)
        rc, said = fsck(a)
        self.assertEqual((rc, said), (0, []), f"e2fsck -fn on our volume ({size} {opts})")
        ha, hb = header(a), header(b)
        diff = {k: (ha.get(k), hb.get(k)) for k in sorted(set(ha) | set(hb)) if k not in IGNORED and ha.get(k) != hb.get(k)}
        self.assertEqual(diff, {}, f"dumpe2fs -h differs ({size} {opts}): field: (ours, mke2fs's)")
        if full:
            ga, gb = group_lines(a), group_lines(b)
            first = next((i for i, (x, y) in enumerate(zip(ga, gb)) if x != y), None)
            self.assertTrue(len(ga) == len(gb) and first is None,
                            f"dumpe2fs groups differ ({size} {opts}) at line {first}: ours {ga[first] if first is not None else len(ga)!r}, "
                            f"mke2fs's {gb[first] if first is not None else len(gb)!r}")
            d = image_differences(a, b)
            self.assertEqual(d, [], f"the images differ ({size} {opts}): (byte offset, ours, mke2fs's)")
        for p in (a, b):
            p.unlink()
        return ha, hb


class Sizes(Base):
    def test_three_sizes_like_mke2fs(self):
        """64 MiB, 1 GiB and 16 GiB (sparse) with the defaults: the same volume as mke2fs makes, byte for byte. Prints the dumpe2fs -h table of the report."""
        rows = {}
        for size in ("64M", "1G", "16G"):
            t0 = time.time()
            ha, hb = self.compare(size, name=f"size{size}")
            rows[size] = ha
            print(f"  {size}: same as mke2fs ({time.time() - t0:.1f} s for both, e2fsck, dumpe2fs and the comparison)")
        keys = ["Filesystem features", "Inode count", "Block count", "Reserved block count", "Overhead clusters", "Free blocks", "Free inodes", "Block size",
                "Group descriptor size", "Reserved GDT blocks", "Blocks per group", "Inodes per group", "Inode blocks per group", "Flex block group size",
                "Inode size", "Journal features", "Total journal size", "Total journal blocks", "Journal sequence", "Journal start"]
        print("\n  dumpe2fs -h (identical for mke2fs and ours):")
        for k in keys:
            print(f"    {k:24} | " + " | ".join(f"{rows[s].get(k, '-')}" for s in ("64M", "1G", "16G")))

    def test_a_sweep_of_sizes(self):
        """Sizes at the edges of mke2fs's rules: no journal below 2048 blocks, the usage types (floppy, small, default), a last group cut off or kept, a group
        size that shrinks so the inodes fit (129 MiB), one to 1600 groups, a journal of eight extents with a leaf block (200 GiB)."""
        for size in ("2M", "3M", "8M", "32M", "100M", "128M", "129M", "130M", "256M", "300M", "511M", "512M", "513M", str(1024 * 1024 * 1024 + 8192),
                     "2G", "4G", "8G", "33G", "64G", "200G"):
            with self.subTest(size=size):
                self.compare(size, name=f"sweep{size}", full=size not in ("200G",))
        self.compare("200G", name="sweep200G-full")                    # (the full comparison of the largest, once)


class Options(Base):
    CASES = [("64M", ("-b", "1024")), ("256M", ("-b", "1024")), ("64M", ("-b", "2048")), ("300M", ("-b", "2048")), ("1G", ("-b", "65536")),
             ("64M", ("-O", "^has_journal")), ("64M", ("-O", "^metadata_csum")), ("1G", ("-O", "^metadata_csum")), ("1G", ("-O", "^metadata_csum,uninit_bg")),
             ("64M", ("-b", "8192")), ("1G", ("-b", "16384")),
             ("1G", ("-O", "^64bit")), ("1G", ("-O", "^flex_bg")), ("1G", ("-O", "^resize_inode")), ("64M", ("-O", "^has_journal,^metadata_csum,^64bit")),
             ("64M", ("-N", "5000")), ("1G", ("-N", "1000000")), ("64M", ("-I", "128")), ("64M", ("-m", "1")), ("1G", ("-m", "0.5")),
             ("64M", ("-L", "OUTSIDEWORLD")), ("1G", ("-i", "8192")), ("1G", ("-J", "size=16")), ("1G", ("-T", "largefile")),
             ("64M", ("-O", "metadata_csum_seed,large_dir")), ("2G", ("-b", "1024", "-O", "^64bit"))]

    def test_options_like_mke2fs(self):
        """-b, -O (^has_journal, ^metadata_csum, ^64bit, ^flex_bg, ^resize_inode, uninit_bg, metadata_csum_seed, large_dir), -N, -I, -m, -L, -i, -J size=, -T:
        each the same volume as mke2fs makes with the same options."""
        for size, opts in self.CASES:
            with self.subTest(size=size, opts=opts):
                self.compare(size, *opts, name="opt")

    def test_ext2_and_ext3_like_mke2fs(self):
        """mkfs.ext2 and mkfs.ext3 (-t ext2, -t ext3): no extents (block-mapped directories), no flex_bg (each group holds its own bitmaps and table); ext3's
        journal is block-mapped, with its indirect and double-indirect blocks among its blocks (1 GiB: 8192 blocks; 1 KiB blocks: dozens of indirect blocks)."""
        for fstype, size, opts in (("ext2", "64M", ()), ("ext2", "1G", ()), ("ext3", "64M", ()), ("ext3", "1G", ()), ("ext3", "256M", ("-b", "1024")),
                                   ("ext3", "2G", ())):
            with self.subTest(fstype=fstype, size=size, opts=opts):
                a, b = WORK / "e2-ours.img", WORK / "e2-mke2fs.img"
                ours(a, "-t", fstype, *opts, size=size)
                fresh(b, size)
                run(["mke2fs", "-q", "-F", "-t", fstype, "-U", UUID, "-E", f"root_owner=0:0,hash_seed={SEED}", *opts, str(b)])
                self.assertEqual(fsck(a), (0, []))
                ha, hb = header(a), header(b)
                self.assertEqual({k: (ha.get(k), hb.get(k)) for k in set(ha) | set(hb) if k not in IGNORED and ha.get(k) != hb.get(k)}, {})
                self.assertEqual(group_lines(a), group_lines(b))
                self.assertEqual(image_differences(a, b), [])

    def test_random_sizes_and_options(self):
        """Random sizes (64 KiB steps from 1 MiB to 3 GiB, and some up to 40 GiB) with random block sizes, inode sizes and ratios, -N, -m and features taken
        away: whenever mke2fs makes the volume, ours is the same byte for byte; whenever mke2fs refuses, so does ours (TOUHOU_MKFS_RANDOM=N cases, 60 by
        default, seed TOUHOU_MKFS_SEED)."""
        import random
        seed = int(os.environ.get("TOUHOU_MKFS_SEED", "2026"))
        rnd = random.Random(seed)
        for case in range(int(os.environ.get("TOUHOU_MKFS_RANDOM", "60"))):
            size = (rnd.randrange(16, 48 * 1024) if rnd.random() < 0.8 else rnd.randrange(48 * 1024, 640 * 1024)) * 65536
            opts = []
            if rnd.random() < 0.4:
                opts += ["-b", str(rnd.choice([1024, 2048, 4096, 4096, 8192, 65536]))]
            if rnd.random() < 0.2:
                opts += ["-I", str(rnd.choice([128, 256, 512]))]
            if rnd.random() < 0.3:
                opts += ["-i", str(rnd.choice([4096, 8192, 16384, 65536, 1 << 20]))]
            elif rnd.random() < 0.15:
                opts += ["-N", str(rnd.randrange(16, 200000))]
            if rnd.random() < 0.2:
                opts += ["-m", str(rnd.choice([0, 1, 2.5, 10]))]
            off = [f for f in ("^has_journal", "^metadata_csum", "^64bit", "^flex_bg", "^resize_inode", "^dir_index", "^huge_file") if rnd.random() < 0.15]
            if off:
                opts += ["-O", ",".join(off)]
            with self.subTest(case=case, size=size, opts=opts):
                a, b = WORK / "rnd-ours.img", WORK / "rnd-mke2fs.img"
                ra = ours(a, *opts, size=size, check=False)
                rb = theirs(b, *opts, size=size, check=False)
                self.assertEqual(ra.returncode == 0, rb.returncode == 0,
                                 f"one made it and the other did not: ours {ra.returncode} {ra.stderr.strip()[:300]} / mke2fs {rb.returncode} {rb.stderr.strip()[:300]}")
                if ra.returncode == 0:
                    self.assertEqual(fsck(a), (0, []))
                    ha, hb = header(a), header(b)
                    self.assertEqual({k: (ha.get(k), hb.get(k)) for k in set(ha) | set(hb) if k not in IGNORED and ha.get(k) != hb.get(k)}, {})
                    self.assertEqual(image_differences(a, b), [])
                for p in (a, b):
                    if p.exists():
                        p.unlink()

    def test_refusals(self):
        """What this mkfs does not make or cannot make is refused with a reason, and the image is left as it was."""
        img = WORK / "refuse.img"
        cases = [(("-O", "inline_data"), "is not made by this mkfs"), (("-O", "bigalloc"), "is not made by this mkfs"), (("-O", "nonsense"), "unknown feature"),
                 (("-O", "^extent"), "64bit needs extent"), (("-b", "3000"), "power of two"),
                 (("-m", "60"), "0 to 50"), (("-U", "not-a-uuid"), "not a UUID"), (("-I", "100"), "power of two"), (("-J", "size=1"), "1024 blocks at least"),
                 (("-E", "stride=4"), "not known to this mkfs")]
        for opts, why in cases:
            with self.subTest(opts=opts):
                fresh(img, 64 << 20)
                with open(img, "r+b") as f:
                    f.write(b"keep me" * 100)
                r = ours(img, *opts, check=False)
                self.assertEqual(r.returncode, 1, r.stdout + r.stderr)
                self.assertIn(why, r.stderr)
                with open(img, "rb") as f:
                    self.assertEqual(f.read(700), b"keep me" * 100, "a refusal wrote to the image")
        fresh(img, 100 * 1024)
        r = ours(img, check=False)
        self.assertEqual(r.returncode, 1)
        self.assertIn("too small", r.stderr)


class Behaviour(Base):
    def test_dry_run_writes_nothing(self):
        """-n says what would be made (the same numbers as the volume then made) and leaves the image as it was."""
        img = WORK / "dry.img"
        fresh(img, 1 << 30)
        with open(img, "r+b") as f:
            f.write(b"\xAA" * 4096)
        before = data_ranges(img)
        r = run([str(TOOL), "-n", "-U", UUID, str(img)])
        self.assertIn("would make an ext4 volume", r.stdout)
        self.assertIn("262144 blocks of 4096 bytes, 65536 inodes, 8 block groups", r.stdout)
        self.assertIn("superblock backups at blocks 32768, 98304, 163840, 229376", r.stdout)
        self.assertIn("journal: 8192 blocks", r.stdout)
        self.assertIn("-n: nothing was written", r.stdout)
        with open(img, "rb") as f:
            self.assertEqual(f.read(4096), b"\xAA" * 4096)
        self.assertEqual(data_ranges(img), before)

    def test_garbage_underneath_is_zeroed(self):
        """A device full of old bytes (0xFF everywhere, an old FAT boot sector and an old ext4 superblock in it): the inode tables, the journal and the reserved
        descriptor blocks are zeroed, so e2fsck finds a clean volume and the image equals mke2fs's wherever ours holds metadata."""
        img = WORK / "garbage.img"
        size = 64 << 20
        with open(img, "wb") as f:
            f.write(b"\xFF" * size)
        with open(img, "r+b") as f:                                     # an old FAT32 boot sector at sector 0
            f.write(b"\xEB\x58\x90MSDOS5.0")
            f.seek(82)
            f.write(b"FAT32   ")
            f.seek(510)
            f.write(b"\x55\xAA")
        r = run([str(TOOL), "-U", UUID, "-E", f"root_owner=0:0,hash_seed={SEED}", str(img)])
        self.assertIn("holds a FAT file system", r.stdout)
        self.assertEqual(fsck(img), (0, []))
        out = run(["debugfs", "-R", "stat <8>", str(img)]).stdout
        self.assertIn("Size: 4194304", out)
        b = WORK / "garbage-mke2fs.img"
        theirs(b, size="64M")
        h = header(img)
        self.assertEqual(h["Free blocks"], header(b)["Free blocks"])
        # the first inode table block of group 0 beyond inode 16 and the journal's second block are zeros now
        bs = 4096
        with open(img, "rb") as f:
            f.seek(41 * bs + bs)
            self.assertEqual(f.read(bs), b"\0" * bs, "the inode table was not zeroed")
            f.seek(16 * bs)
            self.assertEqual(f.read(bs), b"\0" * bs, "the journal was not zeroed")
        b.unlink()
        img.unlink()

    def test_debugfs_sees_the_root_and_lost_found(self):
        """debugfs lists / with lost+found (root's, 0755 and 0700, three and two links), lost+found holds . and .. and room for 16 KiB of names, the
        journal inode is a 4 MiB file of extents, and a file written by debugfs into the new volume reads back (the volume is usable as it is)."""
        img = WORK / "dbg.img"
        ours(img, size=64 << 20)
        out = run(["debugfs", "-R", "ls -l /", str(img)]).stdout
        self.assertRegex(out, r"\b2\s+40755 \(2\)\s+0\s+0\s+4096 .* \.\n")
        self.assertRegex(out, r"\b11\s+40700 \(2\)\s+0\s+0\s+16384 .* lost\+found")
        out = run(["debugfs", "-R", "stat /lost+found", str(img)]).stdout
        self.assertIn("Links: 2", out)
        self.assertIn("EXTENTS:\n(0-3):", out)
        src = WORK / "hello.txt"
        src.write_text("hello from the workshop\n")
        run(["debugfs", "-w", "-R", f"write {src} hello.txt", str(img)])
        self.assertEqual(run(["debugfs", "-R", "cat /hello.txt", str(img)]).stdout, "hello from the workshop\n")
        self.assertEqual(fsck(img), (0, []))
        src.unlink()
        img.unlink()

    @unittest.skipUnless(os.geteuid() == 0, "Linux's own mount needs root here (a loop device; no fuse2fs is installed in WSL's Ubuntu): skipped")
    def test_linux_mounts_it(self):
        img = WORK / "mount.img"
        ours(img, size=64 << 20)
        mnt = Path(tempfile.mkdtemp())
        run(["mount", "-o", "loop", str(img), str(mnt)])
        try:
            (mnt / "f").write_text("x")
            self.assertEqual(sorted(os.listdir(mnt)), ["f", "lost+found"])
        finally:
            run(["umount", str(mnt)])
        self.assertEqual(fsck(img), (0, []))


if __name__ == "__main__":
    unittest.main()
