"""Host tests of the read-only ext2/ext3/ext4 driver (kernel/fs/ext4_core.c), without QEMU.

  python tools/hosttest.py discover -s tests/host -p "test_ext4.py"             (on Windows this runs in WSL's Ubuntu: it needs gcc, mke2fs, debugfs, e2fsck)
  python tools/hosttest.py discover -s tests/host -p "test_ext4.py" -k Fuzz      (one group; TOUHOU_EXT4_FUZZ=N sets the cases per image, 1500 by default)

The parser is built for the host by tests/host/ext4tool.c with AddressSanitizer and UndefinedBehaviorSanitizer (build/host-ext4/ext4tool) and checked against images that
tests/host/ext4img.py makes with `mke2fs -d` from generated source trees. The oracle is the host: the manifest (type, mode, owner, size, crc32 of the content, link target, hard links)
is computed from the *source tree* that was handed to mke2fs, and e2fsprogs' own programs say what they see (`dumpe2fs` for the geometry and every group, `debugfs stat` and `ex` for
the inodes and their extents). The generator and the parser are written to the same reading of the on-disk document; docs/EXT4.md lists where that could hide an error that none of
this finds.
"""
import hashlib
import os
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest
import zlib
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent.parent
sys.path.insert(0, str(HERE))
import ext4img  # noqa: E402
from ext4img import MIB, GIB  # noqa: E402

TOOL = ROOT / "build" / "host-ext4" / "ext4tool"
IMGDIR = Path(os.environ.get("TOUHOU_EXT4_IMAGES", Path(tempfile.gettempdir()) / "touhou-ext4-host"))
WORK = IMGDIR / "damaged"
SOURCES = [ROOT / "tests/host/ext4tool.c", ROOT / "kernel/fs/ext4_core.c", ROOT / "kernel/fs/ext4_write.c", ROOT / "kernel/fs/ext4_journal.c"]
HEADERS = [ROOT / "kernel/fs/ext4_priv.h"]
HAVE_TOOLS = shutil.which("gcc") is not None and ext4img.have_tools()

ENV = dict(os.environ, ASAN_OPTIONS="detect_leaks=1:abort_on_error=0:exitcode=77", UBSAN_OPTIONS="print_stacktrace=1:halt_on_error=1")


def build_tool():
    """Compiles the parser for the host with the sanitizers (once per run, again when a source is newer than the binary)."""
    newest = max(p.stat().st_mtime for p in SOURCES + HEADERS)
    if TOOL.exists() and TOOL.stat().st_mtime >= newest:
        return
    TOOL.parent.mkdir(parents=True, exist_ok=True)
    cmd = ["gcc", "-O1", "-g", "-fsanitize=address,undefined", "-fno-sanitize-recover=undefined", "-DEXT4_HOST", "-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter",
           "-Wno-sign-compare", "-iquote", str(ROOT / "kernel/fs"), "-iquote", str(ROOT / "kernel/include"), *map(str, SOURCES), "-o", str(TOOL)]
    r = subprocess.run(cmd, capture_output=True, text=True)
    if r.returncode:
        raise RuntimeError("cannot build tests/host/ext4tool.c:\n" + r.stdout + r.stderr)


_MANIFESTS = {}


def images(*profiles):
    """The manifests of the named profiles; the images are made on first use (and again when ext4img.py changes)."""
    need = [p for p in profiles if p not in _MANIFESTS]
    if need:
        _MANIFESTS.update(ext4img.ensure(IMGDIR, need))
    return {p: _MANIFESTS[p] for p in profiles}


def image_path(profile):
    return IMGDIR / f"{profile}.img"


_CRC32C = []
for _i in range(256):
    _c = _i
    for _k in range(8):
        _c = (_c >> 1) ^ 0x82F63B78 if _c & 1 else _c >> 1
    _CRC32C.append(_c)


def crc32c(crc, data):
    """crc32c as ext4 keeps it: no inversion before or after (the superblock's is crc32c(0xFFFFFFFF, its first 1020 bytes))."""
    for b in data:
        crc = _CRC32C[(crc ^ b) & 0xFF] ^ (crc >> 8)
    return crc


def csum_seed(img):
    """The metadata_csum seed of an image (bytes of the whole volume): s_checksum_seed with metadata_csum_seed, else crc32c of the uuid; None without metadata_csum."""
    sb = img[1024:2048]
    if not int.from_bytes(sb[0x64:0x68], "little") & 0x400:
        return None
    if int.from_bytes(sb[0x60:0x64], "little") & 0x2000:
        return int.from_bytes(sb[0x270:0x274], "little")
    return crc32c(0xFFFFFFFF, sb[0x68:0x78])


def inode_seed(seed, ino, gen):
    return crc32c(crc32c(seed, ino.to_bytes(4, "little")), gen.to_bytes(4, "little"))


def fix_inode_csum(img, off, ino):
    """A hand-made change to inode `ino` (at img[off]) gets the checksum the writer would give it (metadata_csum; nothing without)."""
    seed = csum_seed(img)
    if seed is None:
        return
    isz = int.from_bytes(img[1024 + 0x58:1024 + 0x5A], "little")
    raw = bytearray(img[off:off + isz])
    hi = isz > 128 and 128 + int.from_bytes(raw[0x80:0x82], "little") >= 0x84
    raw[0x7C:0x7E] = bytes(2)
    if hi:
        raw[0x82:0x84] = bytes(2)
    c = crc32c(inode_seed(seed, ino, int.from_bytes(raw[0x64:0x68], "little")), raw)
    img[off + 0x7C:off + 0x7E] = (c & 0xFFFF).to_bytes(2, "little")
    if hi:
        img[off + 0x82:off + 0x84] = (c >> 16).to_bytes(2, "little")


def fix_extent_csum(img, off, bs, ino, gen):
    """A hand-made extent block (at img[off]) of inode `ino` gets its tail's checksum (after eh_max entries)."""
    seed = csum_seed(img)
    end = 12 + 12 * int.from_bytes(img[off + 4:off + 6], "little")
    if seed is not None and end + 4 <= bs:
        img[off + end:off + end + 4] = crc32c(inode_seed(seed, ino, gen), img[off:off + end]).to_bytes(4, "little")


def tool(image, *args, chunk=None, timeout=600):
    """Runs ext4tool on an image. Returns (exit status, stdout bytes, stderr text). A sanitizer report, a hang or a signal is a test failure on its own."""
    argv = [str(TOOL), str(image)]
    if chunk:
        argv += ["--chunk", str(chunk)]
    argv += map(str, args)
    r = subprocess.run(argv, capture_output=True, timeout=timeout, env=ENV)
    err = r.stderr.decode("utf-8", "replace")
    if r.returncode < 0 or r.returncode >= 77 or "runtime error" in err or "AddressSanitizer" in err or "LeakSanitizer" in err:
        raise AssertionError(f"ext4tool {' '.join(map(str, args))}: status {r.returncode}\n{err[-3000:]}")
    return r.returncode, r.stdout, err


def parse_walk(out):
    rows = {}
    for line in out.decode("utf-8", "replace").splitlines():
        parts = line.split("\t")
        if len(parts) >= 12:
            rows[parts[1]] = dict(kind=parts[0], size=int(parts[2]), mode=int(parts[3], 8), uid=int(parts[4]), gid=int(parts[5]), nlink=int(parts[6]), ino=int(parts[7]),
                                  mtime=int(parts[8]), mtime_ns=int(parts[9]), rdev=int(parts[10]), tail="\t".join(parts[11:]))
        elif parts[0] == "E":
            rows[parts[1]] = dict(kind="E", err=parts[2])
    return rows


def info(image):
    rc, out, err = tool(image, "info")
    assert rc == 0, out
    return dict(line.split("=", 1) for line in out.decode().splitlines() if "=" in line)


def assert_matches(tc, manifest, rows, ignore=("/lost+found",)):
    """The C walk of a volume against what mke2fs was given."""
    files = manifest["files"]
    seen_group = {}
    for path, exp in files.items():
        row = rows.get(path)
        tc.assertIsNotNone(row, f"{path} is missing from the walk")
        tc.assertNotEqual(row["kind"], "E", f"{path}: {row}")
        tc.assertEqual(row["kind"], exp["kind"], path)
        tc.assertEqual(row["mode"], exp["mode"], f"{path}: mode {row['mode']:o} against {exp['mode']:o}")
        tc.assertEqual(row["uid"], exp["uid"], path)
        tc.assertEqual(row["gid"], exp["gid"], path)
        if exp.get("mtime") is not None:
            tc.assertEqual(row["mtime"], exp["mtime"], path)
        if "mtime_ns" in exp:
            tc.assertEqual(row["mtime_ns"], exp["mtime_ns"], path)
        if exp["kind"] == "f":
            tc.assertEqual(row["size"], exp["size"], path)
            tc.assertEqual(row["tail"], "%08x" % exp["crc"], f"{path}: the content differs")
            tc.assertEqual(row["nlink"], exp["nlink"], f"{path}: link count")
        elif exp["kind"] == "l":
            tc.assertEqual(row["size"], exp["size"], path)
            tc.assertEqual(row["tail"], exp["target"], path)
        elif exp["kind"] in "cb":
            tc.assertEqual(row["rdev"], exp["rdev"], path)
        if exp["kind"] != "d" and exp.get("group") is not None:         # hard links: the same source inode is the same image inode, and no other one is
            g = exp["group"]
            if g in seen_group:
                tc.assertEqual(row["ino"], seen_group[g], f"{path}: not the same inode as its hard link")
            else:
                seen_group[g] = row["ino"]
    inos = list(seen_group.values())
    tc.assertEqual(len(inos), len(set(inos)), "two different source files share an inode")
    extra = {p for p in rows if p not in files and not any(p == i or p.startswith(i + "/") for i in ignore)}
    tc.assertEqual(extra, set(), "paths the source tree did not have")


def debugfs_batch(img, cmds):
    """One debugfs run for many commands: {command: output}."""
    with tempfile.NamedTemporaryFile("w", suffix=".cmd", delete=False) as t:
        t.write("\n".join(cmds) + "\n")
    try:
        r = subprocess.run(["debugfs", "-f", t.name, str(img)], capture_output=True, text=True, errors="replace", env=dict(os.environ, PAGER="cat", DEBUGFS_PAGER="cat"))
    finally:
        os.unlink(t.name)
    out = {}
    cur = None
    for line in r.stdout.splitlines(keepends=True):
        if line.startswith("debugfs: "):
            cur = line[len("debugfs: "):].strip()
            out[cur] = ""
        elif cur is not None:
            out[cur] += line
    return out


@unittest.skipUnless(HAVE_TOOLS, "needs gcc, mke2fs, debugfs and e2fsck (WSL's Ubuntu on Windows)")
class Base(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        build_tool()
        WORK.mkdir(parents=True, exist_ok=True)


# The profiles the functional tests walk (the small fz_ images and the big ones are used by other groups)
FUNCTIONAL = ["ext2_1k", "ext3", "ext4", "ext4_1k", "ext4_64k", "ext4_nojournal", "ext4_inline", "ext4_inline_128", "ext4_names", "ext4_metabg", "ext4_metabg64",
              "ext4_bigalloc", "ext4_flex_off", "ext2_nofiletype", "ext2_nosparse", "ext4_sparse2", "ext4_isize1024", "ext4_featuremix", "ext2_bigdir"]


class Generator(Base):
    def test_every_image_is_clean_under_e2fsck(self):
        """The generator's own check: e2fsck -fn (a reference implementation) finds nothing wrong with any image, so a difference below is the driver's."""
        for name, m in images(*FUNCTIONAL, "ext4_bigdir", "ext4_big", "ext2_big", "fz_ext2", "fz_ext3", "fz_ext4", "fz_ext4_1k", "fz_inline", "fz_metabg").items():
            self.assertEqual(m["fsck_status"], 0, f"{name}:\n{m['fsck_output'][-1500:]}")

    def test_the_crc_of_holes(self):
        """crc32_zeros, which makes the expected crc of a 5 GiB file with holes, against zlib on small cases."""
        for first in (b"", b"abc", os.urandom(1000)):
            for n in (0, 1, 7, 4096, 65536, 100000):
                self.assertEqual(ext4img.crc32_zeros(zlib.crc32(first), n), zlib.crc32(first + bytes(n)), (len(first), n))


class Walk(Base):
    def test_the_walk_equals_the_source_tree(self):
        """Every kind of image: type, mode, uid, gid, size, link count, content crc and link target of every file against the tree mke2fs was given; hard links share an inode."""
        ms = images(*FUNCTIONAL)
        for name in FUNCTIONAL:
            for chunk in (65536, 4096):              # whole-file reads and the small-read window
                with self.subTest(image=name, chunk=chunk):
                    rc, out, err = tool(image_path(name), "walk", chunk=chunk)
                    self.assertEqual(rc, 0, err)
                    assert_matches(self, ms[name], parse_walk(out))

    def test_a_directory_of_twenty_thousand_files(self):
        """One directory of 20000 entries (linear: mke2fs -d makes no hash tree; the trees are the Hashed group's) read block by block, and every name looked up again (the walk does that for each entry)."""
        m = images("ext4_bigdir")["ext4_bigdir"]
        self.assertGreater(len(m["files"]), 20000)
        import time
        t0 = time.time()
        rc, out, err = tool(image_path("ext4_bigdir"), "walk")
        dt = time.time() - t0
        self.assertEqual(rc, 0, err)
        assert_matches(self, m, parse_walk(out))
        print(f"\n  ext4_bigdir: {len(m['files'])} entries walked, looked up and read in {dt:.1f} s under the sanitizers", file=sys.stderr)
        rc, out, err = tool(image_path("ext4_bigdir"), "ls", "/many")
        self.assertEqual(len(out.decode().splitlines()), 20000)

    def test_the_name_index_of_a_big_directory(self):
        """A directory of 128 KiB or more gets a name index at its first lookup: every name is found in any order (here: the walk, which looks each one up, and a random order), and a name that
        is not there (a prefix, a suffix, one letter different, a longer one, the empty string) is not found. 1 KiB, 4 KiB and 64 KiB blocks."""
        for name, d in (("fz_bigdir", "/many"), ("fz_bigdir_64k", "/many"), ("ext2_bigdir", "/many"), ("ext4_bigdir", "/many")):
            with self.subTest(image=name):
                m = images(name)[name]
                rc, out, err = tool(image_path(name), "walk")
                self.assertEqual(rc, 0, err)
                assert_matches(self, m, parse_walk(out))
                rc, out, err = tool(image_path(name), "lookups", d, 7)
                self.assertEqual(rc, 0, err)
                mm = re.search(r"names=(\d+) found=(\d+)", out.decode())
                self.assertEqual(mm.group(1), mm.group(2), out)
                self.assertGreater(int(mm.group(1)), 5000)
                present = sorted(p for p in m["files"] if p.startswith(d + "/"))[0]
                for bad in (present + "x", present[:-1], present[:-5] + "9.dat", d + "/f", present[:-4] + "DAT", d + "/" + "n" * 255):
                    rc, out, err = tool(image_path(name), "stat", bad)
                    self.assertIn("error", out.decode(), bad)

    def test_a_file_of_five_gib_with_holes(self):
        """Sizes beyond 4 GiB (the high word), extents with gaps, ext2's triple indirect range with 4 KiB blocks; the content crc (zeros are cheap) and a few reads at the edges."""
        for name in ("ext4_big", "ext2_big"):
            with self.subTest(image=name):
                m = images(name)[name]
                rc, out, err = tool(image_path(name), "walk")
                self.assertEqual(rc, 0, err)
                rows = parse_walk(out)
                assert_matches(self, m, rows)
                self.assertEqual(rows["/big5g.bin"]["size"], 5 * GIB + 9000)
                self.assertEqual(rows["/just-over-4g.bin"]["size"], 4 * GIB + 1)
                for off, want in ((0, b"START"), (2 * GIB + 12345, b"MIDDLE"), (5 * GIB, b"END"), (3 * GIB, bytes(8)), (5 * GIB - 8, bytes(8))):
                    rc, out, err = tool(image_path(name), "cat", "/big5g.bin", off, 6 if want != bytes(8) else 8)
                    self.assertEqual(out[:len(want)], want, (name, off))

    def test_sizes_and_times_match_debugfs(self):
        """What debugfs prints for every inode (mode, owner, size, links, blocks, flags and the time stamps with their extra bits) against what the parser decoded."""
        for name in ("ext4", "ext2_1k", "ext4_inline", "ext4_inline_128"):
            with self.subTest(image=name):
                m = images(name)[name]
                paths = [p for p in m["files"]]
                paths = paths[:400]
                dbg = debugfs_batch(image_path(name), [f"stat \"{p}\"" for p in paths])
                for p in paths:
                    text = dbg[f"stat \"{p}\""]
                    rc, out, err = tool(image_path(name), "stat", p)
                    st = dict(line.split("=", 1) for line in out.decode().splitlines())
                    mm = re.search(r"Mode:\s+(\d+)\s+Flags: (0x[0-9a-f]+)", text)
                    self.assertIsNotNone(mm, text)
                    self.assertEqual(int(mm.group(1), 8), int(st["mode"], 8), p)
                    self.assertEqual(int(mm.group(2), 16), int(st["flags"], 16), p)
                    mm = re.search(r"User:\s+(\d+)\s+Group:\s+(\d+).*?Size: (\d+)", text)
                    self.assertEqual((int(mm.group(1)), int(mm.group(2))), (int(st["uid"]), int(st["gid"])), p)
                    if st["kind"] != "d":
                        self.assertEqual(int(mm.group(3)), int(st["size"]), p)
                    mm = re.search(r"Links: (\d+)\s+Blockcount: (\d+)", text)
                    self.assertEqual(int(mm.group(1)), int(st["nlink"]), p)
                    self.assertEqual(int(mm.group(2)), int(st["blocks512"]), p)
                    for key in ("ctime", "atime", "mtime", "crtime"):
                        mm = re.search(rf"{key}: 0x([0-9a-f]+)(?::([0-9a-f]+))?", text)
                        if not mm:
                            continue
                        lo = int(mm.group(1), 16)
                        extra = int(mm.group(2), 16) if mm.group(2) else 0
                        sec = (lo - (1 << 32) if lo >= 1 << 31 else lo) + ((extra & 3) << 32)
                        self.assertEqual(sec, int(st[key]), f"{p} {key}")
                        self.assertEqual(extra >> 2, int(st[key + "_ns"]), f"{p} {key} ns")


class Geometry(Base):
    def test_geometry_and_every_group_against_dumpe2fs(self):
        """The superblock fields and the inode table, free blocks and free inodes of every block group (meta_bg, flex_bg, 32- and 64-byte descriptors, 1 KiB to 64 KiB blocks, bigalloc)."""
        ms = images(*FUNCTIONAL, "ext4_big")
        for name in FUNCTIONAL + ["ext4_big"]:
            with self.subTest(image=name):
                inf = info(image_path(name))
                h = subprocess.run(["dumpe2fs", "-h", str(image_path(name))], capture_output=True, text=True).stdout

                def field(label):
                    m = re.search(rf"^{re.escape(label)}:\s+(.*)$", h, re.M)
                    return m.group(1).strip() if m else None

                self.assertEqual(int(inf["block_size"]), int(field("Block size")))
                self.assertEqual(int(inf["blocks"]), int(field("Block count")))
                self.assertEqual(int(inf["inodes"]), int(field("Inode count")))
                self.assertEqual(int(inf["inode_size"]), int(field("Inode size")))
                self.assertEqual(int(inf["blocks_per_group"]), int(field("Blocks per group")))
                self.assertEqual(int(inf["inodes_per_group"]), int(field("Inodes per group")))
                self.assertEqual(int(inf["first_data_block"]), int(field("First block")))
                self.assertEqual(int(inf["reserved_blocks"]), int(field("Reserved block count")))
                self.assertEqual(int(inf["first_ino"]), int(field("First inode")))
                self.assertEqual(inf["label"], ms[name]["mkfs"][ms[name]["mkfs"].index("-L") + 1])
                self.assertEqual(inf["uuid"], ext4img.UUID)
                # the feature names that e2fsprogs prints are the ones the parser prints (the order differs between the three words, which both group by)
                feats = set(field("Filesystem features").split())
                mine = set(inf["features"].split())
                self.assertEqual(mine - {"uninit_bg"}, feats - {"uninit_bg"})
                self.assertEqual(inf["flavour"], {"ext2_1k": "ext2", "ext3": "ext3", "ext2_nofiletype": "ext2", "ext2_nosparse": "ext2", "ext2_bigdir": "ext2"}.get(name, "ext4"), name)
                g = subprocess.run(["dumpe2fs", str(image_path(name))], capture_output=True, text=True).stdout
                theirs = []
                for sec in re.split(r"^Group \d+:", g, flags=re.M)[1:]:
                    it = re.search(r"Inode table at (\d+)-(\d+)", sec)
                    fr = re.search(r"(\d+) free (?:blocks?|clusters?), (\d+) free inodes", sec)
                    theirs.append((int(it.group(1)), int(fr.group(1)), int(fr.group(2))))
                rc, out, err = tool(image_path(name), "groups")
                self.assertEqual(rc, 0, err)
                mine_g = [tuple(map(int, line.split()))[1:] for line in out.decode().splitlines()]
                self.assertEqual(mine_g, theirs, name)
                self.assertEqual(len(theirs), int(inf["groups"]))

    def test_statfs_is_the_sum_of_the_groups(self):
        """statfs sums the group descriptors; on a clean volume that is what the superblock says too (dumpe2fs prints the superblock's counts)."""
        for name in ("ext4_big", "ext4_nojournal", "ext4_bigalloc"):
            with self.subTest(image=name):
                images(name)
                rc, out, err = tool(image_path(name), "statfs")
                self.assertEqual(rc, 0, err)
                st = dict(kv.split("=") for kv in out.decode().split())
                inf = info(image_path(name))
                h = subprocess.run(["dumpe2fs", "-h", str(image_path(name))], capture_output=True, text=True).stdout
                self.assertEqual(int(st["files"]), int(inf["inodes"]))
                self.assertEqual(int(st["bfree"]), int(re.search(r"^Free blocks:\s+(\d+)", h, re.M).group(1)))
                self.assertEqual(int(st["ffree"]), int(re.search(r"^Free inodes:\s+(\d+)", h, re.M).group(1)))
                self.assertEqual(int(st["bavail"]), int(st["bfree"]) - int(inf["reserved_blocks"]))
                self.assertLessEqual(int(st["bfree"]), int(st["blocks"]))


class Mapping(Base):
    def test_extents_against_debugfs(self):
        """The mapping of a file's blocks (extent leaves, holes) against `debugfs ex`, on files with one extent, with many extents (index and leaf blocks) and with holes."""
        for name, paths in (("ext4", ["/data.bin", "/holes.bin", "/islands.bin", "/text.txt"]), ("ext4_1k", ["/islands.bin", "/data.bin", "/holes.bin"])):
            with self.subTest(image=name):
                images(name)
                dbg = debugfs_batch(image_path(name), [f"ex {p}" for p in paths])
                for p in paths:
                    theirs = []
                    for line in dbg[f"ex {p}"].splitlines():
                        m = re.match(r"\s*(\d+)/\s*(\d+)\s+\d+/\s*\d+\s+(\d+)\s+-\s+(\d+)\s+(\d+)\s+-\s+(\d+)\s+(\d+)\s*(Uninit)?", line)
                        if m and m.group(1) == m.group(2):                 # leaf level
                            theirs.append((int(m.group(3)), int(m.group(5)), int(m.group(7)), "unwritten" if m.group(8) else "mapped"))
                    rc, out, err = tool(image_path(name), "map", p)
                    self.assertEqual(rc, 0, out)
                    mine = []
                    for line in out.decode().splitlines():
                        l, kind, pb, run = line.split()
                        if kind != "hole":
                            mine.append((int(l), int(pb), int(run), kind))
                    self.assertEqual(mine, theirs, f"{name} {p}")
                    self.assertGreater(len(theirs), 0)
        rc, out, err = tool(image_path("ext4"), "map", "/islands.bin")
        self.assertGreater(len(out.decode().splitlines()), 1000, "the file with 1200 islands has an extent tree with index blocks")

    def test_block_maps_against_debugfs(self):
        """ext2's direct, single, double and triple indirect blocks: every mapped block of a dense file and of a sparse one against `debugfs stat` (which prints the ranges)."""
        images("ext2_1k")
        for p in ("/ind-dense.bin", "/ind.bin", "/data.bin", "/holes.bin"):
            text = debugfs_batch(image_path("ext2_1k"), [f"stat {p}"])[f"stat {p}"]
            theirs = {}
            body = text.split("BLOCKS:", 1)[1].split("TOTAL:", 1)[0]
            for item in re.finditer(r"\((\w+|\d+(?:-\d+)?)\):(\d+)(?:-(\d+))?", body):
                lg = item.group(1)
                if not lg[0].isdigit():                                       # (IND), (DIND), (TIND): the map blocks themselves
                    continue
                a, _, b = lg.partition("-")
                a, b = int(a), int(b or a)
                ps = int(item.group(2))
                for k in range(b - a + 1):
                    theirs[a + k] = ps + k
            rc, out, err = tool(image_path("ext2_1k"), "map", p)
            self.assertEqual(rc, 0, out)
            mine = {}
            for line in out.decode().splitlines():
                l, kind, pb, run = line.split()
                if kind == "mapped":
                    for k in range(int(run)):
                        mine[int(l) + k] = int(pb) + k
            self.assertEqual(mine, theirs, p)
        rc, out, err = tool(image_path("ext2_1k"), "map", "/ind.bin")
        starts = [int(line.split()[0]) for line in out.decode().splitlines() if line.split()[1] == "mapped"]
        self.assertGreater(max(starts), 12 + 256 + 256 * 256, "the file reaches the triple indirect range")
        self.assertIn("hole", out.decode())


class Features(Base):
    def test_inline_data(self):
        """Files of 0 to 5000 bytes, small directories, long links: the first 60 bytes in i_block and the rest in system.data; `debugfs` agrees that the inodes are inline."""
        m = images("ext4_inline")["ext4_inline"]
        rc, out, err = tool(image_path("ext4_inline"), "walk")
        self.assertEqual(rc, 0, err)
        rows = parse_walk(out)
        assert_matches(self, m, rows)
        st = {}
        for p in ("/f0059", "/f0100", "/f0150", "/f5000", "/d1", "/d5", "/ln100"):
            rc, out, err = tool(image_path("ext4_inline"), "stat", p)
            st[p] = dict(line.split("=", 1) for line in out.decode().splitlines())
        self.assertEqual(st["/f0059"]["inline"], "1")
        self.assertEqual(st["/f0100"]["inline"], "1")
        self.assertEqual(st["/f5000"]["inline"], "0", "a file that no longer fits is a file with blocks")
        self.assertEqual(st["/d1"]["inline"], "1")
        self.assertEqual(st["/ln100"]["inline"], "1")

    def test_special_files(self):
        """Device nodes (the old and the new encoding of the number), a fifo and a socket: mode, rdev, and that they show in listings with the right type."""
        m = images("ext4")["ext4"]
        rc, out, err = tool(image_path("ext4"), "walk")
        rows = parse_walk(out)
        assert_matches(self, m, rows)
        self.assertEqual(rows["/chardev"]["rdev"], os.makedev(4, 66))
        self.assertEqual(rows["/blkdev"]["rdev"], os.makedev(259, 1))
        self.assertEqual(rows["/chardev2"]["rdev"], os.makedev(300, 5000))
        self.assertEqual(rows["/fifo"]["kind"], "p")
        self.assertEqual(rows["/sock"]["kind"], "s")
        self.assertEqual(rows["/fifo"]["mode"], 0o640)

    def test_symbolic_links_of_every_length(self):
        m = images("ext4", "ext3")["ext4"]
        for name in ("ext4", "ext3", "ext4_inline"):
            rc, out, err = tool(image_path(name), "walk")
            rows = parse_walk(out)
            for n in (1, 10, 58, 59, 60, 61, 100, 255, 1000, 4000):
                if f"/link{n:04d}" in rows:
                    self.assertEqual(len(rows[f"/link{n:04d}"]["tail"]), n, (name, n))
                    self.assertEqual(rows[f"/link{n:04d}"]["size"], n)
        rc, out, err = tool(image_path("ext4"), "stat", "/link0059")
        self.assertIn("fast_link=1", out.decode())
        rc, out, err = tool(image_path("ext4"), "stat", "/link0060")
        self.assertIn("fast_link=0", out.decode(), "60 bytes is the first target that needs a block")

    def test_names_of_255_bytes(self):
        m = images("ext4_names")["ext4_names"]
        rc, out, err = tool(image_path("ext4_names"), "walk")
        rows = parse_walk(out)
        assert_matches(self, m, rows)
        self.assertIn("/names/" + "z" * 255, rows)
        self.assertIn("/names/" + "d" * 255 + "/inside", rows)

    def test_unwritten_extents_read_as_zeros(self):
        """debugfs allocates blocks as uninitialised extents; the volume's old bytes in them must not show through."""
        name = "fz_ext4"
        images(name)
        img = WORK / "unwritten.img"
        shutil.copyfile(image_path(name), img)
        r = subprocess.run(["debugfs", "-w", "-f", "/dev/stdin", str(img)], input="write /dev/null falloc.bin\nfallocate /falloc.bin 0 7\nset_inode_field /falloc.bin size 32768\n",
                           capture_output=True, text=True)
        ex = debugfs_batch(img, ["ex /falloc.bin"])["ex /falloc.bin"]
        m = re.search(r"\s+0\s+-\s+7\s+(\d+)\s+-\s+(\d+)\s+8\s+Uninit", ex)
        self.assertIsNotNone(m, ex + r.stdout + r.stderr)
        first = int(m.group(1))
        bs = int(info(img)["block_size"])
        data = bytearray(img.read_bytes())
        for b in range(first, first + 8):
            data[b * bs:(b + 1) * bs] = b"\xAA" * bs                          # stale bytes where the unwritten extent points
        img.write_bytes(data)
        rc, out, err = tool(img, "cat", "/falloc.bin")
        self.assertEqual(out, bytes(32768))
        rc, out, err = tool(img, "map", "/falloc.bin")
        self.assertIn("unwritten", out.decode())

    def test_an_extent_tree_of_depth_five(self):
        """A hand-made tree with five levels of index blocks (no volume this small has one): the data is found; six levels, a wrong depth in a node and a loop are errors."""
        name = "fz_ext4_1k"
        images(name)
        bs = 1024
        base = bytearray(image_path(name).read_bytes())
        probe = WORK / "probe-src.img"
        shutil.copyfile(image_path(name), probe)
        subprocess.run(["debugfs", "-w", "-f", "/dev/stdin", str(probe)], input="write /dev/null probe.bin\n", capture_output=True, text=True)
        content = bytes(range(256)) * 4
        # a one-block file with content: make it with debugfs from a real file
        src = WORK / "probe.bin"
        src.write_bytes(content)
        subprocess.run(["debugfs", "-w", "-f", "/dev/stdin", str(probe)], input=f"rm /probe.bin\nwrite {src} probe.bin\n", capture_output=True, text=True)
        ex = debugfs_batch(probe, ["ex /probe.bin", "imap /probe.bin"])
        m = re.search(r"\s+0\s+-\s+0\s+(\d+)\s+-\s+(\d+)\s+1", ex["ex /probe.bin"])
        self.assertIsNotNone(m, ex)
        data_blk = int(m.group(1))
        im = re.search(r"located at block (\d+), offset (0x[0-9a-f]+)", ex["imap /probe.bin"])
        self.assertIsNotNone(im, ex)
        inode_off = int(im.group(1)) * bs + int(im.group(2), 16)
        ino = int(re.search(r"Inode (\d+) is part", ex["imap /probe.bin"]).group(1))
        gen = int.from_bytes(probe.read_bytes()[inode_off + 0x64:inode_off + 0x68], "little")
        total = len(base) // bs
        spare = list(range(total - 40, total - 40 + 8))
        for b in spare:                                                       # they must be free for this to be a fair test
            self.assertIn("not in use", debugfs_batch(probe, [f"testb {b}"])[f"testb {b}"])

        def node(depth, entries, child_or_start, leaf=False, ee_len=1, max_entries=84):
            n = bytearray(bs)
            n[0:2] = (0xF30A).to_bytes(2, "little")
            n[2:4] = entries.to_bytes(2, "little")
            n[4:6] = max_entries.to_bytes(2, "little")
            n[6:8] = depth.to_bytes(2, "little")
            if entries:
                if leaf:
                    n[12:16] = (0).to_bytes(4, "little")
                    n[16:18] = ee_len.to_bytes(2, "little")
                    n[18:20] = (child_or_start >> 32).to_bytes(2, "little")
                    n[20:24] = (child_or_start & 0xFFFFFFFF).to_bytes(4, "little")
                else:
                    n[12:16] = (0).to_bytes(4, "little")
                    n[16:20] = (child_or_start & 0xFFFFFFFF).to_bytes(4, "little")
                    n[20:22] = (child_or_start >> 32).to_bytes(2, "little")
            return n

        def build(levels, tweak=None):
            """An image whose probe.bin has an extent tree with `levels` index levels above the leaf (the root in the inode counts as one)."""
            img = bytearray(probe.read_bytes())
            blocks = spare[:levels]                                          # blocks[0] holds depth levels-1, ..., blocks[levels-1] is the leaf
            root = bytearray(60)
            root[0:2] = (0xF30A).to_bytes(2, "little")
            root[2:4] = (1).to_bytes(2, "little")
            root[4:6] = (4).to_bytes(2, "little")
            root[6:8] = levels.to_bytes(2, "little")
            root[12:16] = bytes(4)
            root[16:20] = blocks[0].to_bytes(4, "little")
            for i, b in enumerate(blocks):
                depth = levels - 1 - i
                if depth == 0:
                    n = node(0, 1, data_blk, leaf=True)
                else:
                    n = node(depth, 1, blocks[i + 1])
                if tweak:
                    n = tweak(i, depth, n) or n
                img[b * bs:(b + 1) * bs] = n
                fix_extent_csum(img, b * bs, bs, ino, gen)                # (metadata_csum: the volume verifies them)
            img[inode_off + 0x28:inode_off + 0x28 + 60] = root
            fix_inode_csum(img, inode_off, ino)
            return img

        for levels in (1, 2, 3, 4, 5):
            p = WORK / f"depth{levels}.img"
            p.write_bytes(build(levels))
            rc, out, err = tool(p, "cat", "/probe.bin")
            self.assertEqual(out, content, f"depth {levels}")
        p = WORK / "depth6.img"
        p.write_bytes(build(6))
        rc, out, err = tool(p, "cat", "/probe.bin")
        self.assertNotEqual(out, content, "six levels is more than the format allows")
        self.assertNotEqual(rc, 0)
        p = WORK / "depth-wrong.img"
        p.write_bytes(build(4, tweak=lambda i, depth, n: n.__setitem__(slice(6, 8), (depth + 1).to_bytes(2, "little")) if i == 2 else None))
        rc, out, err = tool(p, "cat", "/probe.bin")
        self.assertNotEqual(rc, 0, "a node must say one level less than its parent")
        p = WORK / "loop.img"
        img = build(3)
        loop_blk = spare[1]                                                    # the second node points back at the first
        img[loop_blk * bs + 16:loop_blk * bs + 20] = spare[0].to_bytes(4, "little")
        fix_extent_csum(img, loop_blk * bs, bs, ino, gen)                    # (the loop, not its checksum, must end it)
        p.write_bytes(img)
        rc, out, err = tool(p, "cat", "/probe.bin")
        self.assertNotEqual(rc, 0, "a loop in the tree ends in an error")


class Hostile(Base):
    """Damage made by hand to a small volume. Each case must end in an error or a partial listing, never in a crash, a hang or a sanitizer report (tool() fails on those)."""

    def damaged(self, name, mutate):
        images("fz_ext4")
        data = bytearray(image_path("fz_ext4").read_bytes())
        mutate(data)
        p = WORK / f"{name}.img"
        p.write_bytes(data)
        return p

    def test_superblock_fields(self):
        sb = 1024
        cases = {
            "magic": (0x38, b"\x00\x00"),
            "block-size-7": (0x18, (7).to_bytes(4, "little")),
            "block-size-huge": (0x18, (0xFFFFFFFF).to_bytes(4, "little")),
            "blocks-huge": (0x04, (0xFFFFFFFF).to_bytes(4, "little")),
            "blocks-zero": (0x04, bytes(4)),
            "inodes-zero": (0x00, bytes(4)),
            "inodes-huge": (0x00, (0xFFFFFFFF).to_bytes(4, "little")),
            "ipg-zero": (0x28, bytes(4)),
            "ipg-huge": (0x28, (0xFFFFFFFF).to_bytes(4, "little")),
            "bpg-zero": (0x20, bytes(4)),
            "bpg-huge": (0x20, (0xFFFFFFFF).to_bytes(4, "little")),
            "inode-size-0": (0x58, bytes(2)),
            "inode-size-100": (0x58, (100).to_bytes(2, "little")),
            "inode-size-3000": (0x58, (3000).to_bytes(2, "little")),
            "inode-size-65535": (0x58, (65535).to_bytes(2, "little")),
            "first-ino-1": (0x54, (1).to_bytes(4, "little")),
            "revision-2": (0x4C, (2).to_bytes(4, "little")),
            "incompat-unknown": (0x60, (0x80000000 | 0x2 | 0x40 | 0x200 | 0x80).to_bytes(4, "little")),
            "incompat-compression": (0x60, (0x1 | 0x2 | 0x40 | 0x200 | 0x80).to_bytes(4, "little")),
            "incompat-journal-dev": (0x60, (0x8 | 0x2).to_bytes(4, "little")),
            "desc-size-0": (0xFE, bytes(2)),
            "desc-size-3": (0xFE, (3).to_bytes(2, "little")),
            "desc-size-60000": (0xFE, (60000).to_bytes(2, "little")),
            "first-data-block": (0x14, (5).to_bytes(4, "little")),
            "log-cluster": (0x1C, (30).to_bytes(4, "little")),
            "ro-bigalloc": (0x64, (0x200).to_bytes(4, "little")),
        }
        for name, (off, val) in cases.items():
            with self.subTest(case=name):
                p = self.damaged(f"sb-{name}", lambda d: d.__setitem__(slice(sb + off, sb + off + len(val)), val))
                rc, out, err = tool(p, "walk")
                self.assertIn(rc, (0, 1), (out, err))

    def test_unusable_volumes_are_refused_with_a_reason(self):
        for name, mut, text in (("magic", lambda d: d.__setitem__(slice(1024 + 0x38, 1024 + 0x3A), b"\0\0"), "0xEF53"),
                                ("unknown", lambda d: d.__setitem__(slice(1024 + 0x60, 1024 + 0x64), (0x80000000 | 0x2 | 0x40 | 0x200 | 0x80).to_bytes(4, "little")), "incompatible"),
                                ("journal-dev", lambda d: d.__setitem__(slice(1024 + 0x60, 1024 + 0x64), (0x8).to_bytes(4, "little")), "journal_dev")):
            p = self.damaged(f"refuse-{name}", mut)
            rc, out, err = tool(p, "info")
            self.assertEqual(rc, 1)
            self.assertIn("open failed", out.decode())
            self.assertIn(text, out.decode(), name)

    def test_a_volume_cut_short_is_refused(self):
        p = self.damaged("short", lambda d: None)
        with open(p, "r+b") as f:
            f.truncate(p.stat().st_size // 2)
        rc, out, err = tool(p, "info")
        self.assertEqual(rc, 1)
        self.assertIn("holds only", out.decode())

    def test_group_descriptors_and_inodes(self):
        images("fz_ext4")
        inf = info(image_path("fz_ext4"))
        bs = int(inf["block_size"])
        rc, out, err = tool(image_path("fz_ext4"), "groups")
        itable = int(out.decode().split()[1])
        for name, off, val in (("itable-zero", 0x08, bytes(4)), ("itable-huge", 0x08, (0xFFFFFFF0).to_bytes(4, "little")), ("itable-hi", 0x28, (0x7FFF).to_bytes(4, "little"))):
            with self.subTest(case=name):
                gdt = bs * (int(inf["first_data_block"]) + 1)
                p = self.damaged(f"gd-{name}", lambda d: d.__setitem__(slice(gdt + off, gdt + off + len(val)), val))
                rc, out, err = tool(p, "walk")
                self.assertIn(rc, (0, 1))
        # inode fields of one file and of the root directory
        rc, out, err = tool(image_path("fz_ext4"), "stat", "/data.bin")
        ino = int(dict(line.split("=") for line in out.decode().splitlines())["ino"])
        ipg = int(inf["inodes_per_group"])
        isz = int(inf["inode_size"])
        base = (itable * bs) + ((ino - 1) % ipg) * isz
        root = (itable * bs) + 1 * isz
        for name, off, val in (("mode-0", 0, bytes(2)), ("mode-dir", 0, (0x41ED).to_bytes(2, "little")), ("size-huge", 4, (0xFFFFFFFF).to_bytes(4, "little")),
                               ("size-hi", 0x6C, (0xFFFFFFFF).to_bytes(4, "little")), ("flags-inline", 0x20, (0x10000000).to_bytes(4, "little")),
                               ("flags-both", 0x20, (0x10080000).to_bytes(4, "little")), ("flags-blockmap", 0x20, bytes(4)), ("extra-isize", 0x80, (0xFFFF).to_bytes(2, "little")),
                               ("extra-isize-odd", 0x80, (7).to_bytes(2, "little")), ("iblock-garbage", 0x28, bytes(range(60))), ("iblock-depth", 0x2E, (9).to_bytes(2, "little")),
                               ("iblock-entries", 0x2A, (60000).to_bytes(2, "little")), ("iblock-len-0", 0x3C, bytes(2)), ("iblock-start-huge", 0x40, (0xFFFFFFFF).to_bytes(4, "little"))):
            for where, tag in ((base, "file"), (root, "root")):
                with self.subTest(case=f"{tag}-{name}"):
                    p = self.damaged(f"ino-{tag}-{name}", lambda d: d.__setitem__(slice(where + off, where + off + len(val)), val))
                    rc, out, err = tool(p, "walk")
                    self.assertIn(rc, (0, 1))
                    rc, out, err = tool(p, "cat", "/data.bin")
                    self.assertIn(rc, (0, 1))

    def test_directory_blocks(self):
        images("fz_ext4")
        inf = info(image_path("fz_ext4"))
        bs = int(inf["block_size"])
        rc, out, err = tool(image_path("fz_ext4"), "map", "/dir")
        rows = [line.split() for line in out.decode().splitlines()]
        blk = int(rows[0][2])
        for name, off, val in (("rec-len-0", 4, bytes(2)), ("rec-len-3", 4, (3).to_bytes(2, "little")), ("rec-len-huge", 4, (0xFFFF).to_bytes(2, "little")),
                               ("rec-len-small", 4, (8).to_bytes(2, "little")), ("name-len-255", 6, bytes([255])), ("name-len-0", 6, bytes([0])), ("inode-huge", 0, (0xFFFFFFFF).to_bytes(4, "little")),
                               ("inode-1", 0, (1).to_bytes(4, "little")), ("inode-8", 0, (8).to_bytes(4, "little")), ("second-rec-len", 16, (0xFFFC).to_bytes(2, "little")),
                               ("slash-in-name", 24, b"/"), ("nul-in-name", 24, b"\0")):
            with self.subTest(case=name):
                p = self.damaged(f"dir-{name}", lambda d: d.__setitem__(slice(blk * bs + off, blk * bs + off + len(val)), val))
                rc, out, err = tool(p, "walk")
                self.assertIn(rc, (0, 1))
                rc, out, err = tool(p, "ls", "/dir")
                self.assertIn(rc, (0, 1))

    def test_a_directory_block_of_zeros_and_a_cycle(self):
        images("fz_ext4")
        inf = info(image_path("fz_ext4"))
        bs = int(inf["block_size"])
        rc, out, err = tool(image_path("fz_ext4"), "map", "/dir")
        blk = int(out.decode().splitlines()[0].split()[2])
        p = self.damaged("dir-zeros", lambda d: d.__setitem__(slice(blk * bs, (blk + 1) * bs), bytes(bs)))
        rc, out, err = tool(p, "walk")
        self.assertEqual(rc, 1, "a block of zeros is a directory block that cannot be what it claims")
        rc, out, err = tool(image_path("fz_ext4"), "stat", "/dir")
        dino = int(dict(line.split("=") for line in out.decode().splitlines())["ino"])
        # an entry of /dir that names the root directory: the walk follows it down to its depth limit and stops
        p = self.damaged("dir-cycle", lambda d: d.__setitem__(slice(blk * bs, blk * bs + 4), (2).to_bytes(4, "little")))
        rc, out, err = tool(p, "walk")
        self.assertIn(rc, (0, 1))

    def test_symbolic_links(self):
        images("fz_ext4")
        inf = info(image_path("fz_ext4"))
        bs = int(inf["block_size"])
        rc, out, err = tool(image_path("fz_ext4"), "groups")
        itable = int(out.decode().split()[1])
        isz = int(inf["inode_size"])
        ipg = int(inf["inodes_per_group"])
        for path in ("/link0059", "/link4000", "/rel-link"):
            rc, out, err = tool(image_path("fz_ext4"), "stat", path)
            ino = int(dict(line.split("=") for line in out.decode().splitlines())["ino"])
            base = itable * bs + ((ino - 1) % ipg) * isz
            for name, off, val in (("size-0", 4, bytes(4)), ("size-5000", 4, (5000).to_bytes(4, "little")), ("size-huge", 4, (0xFFFFFFF0).to_bytes(4, "little")),
                                   ("nul", 0x2C, b"\0"), ("blocks", 0x1C, (1000).to_bytes(4, "little"))):
                with self.subTest(case=f"{path}-{name}"):
                    p = self.damaged(f"ln-{path[1:]}-{name}", lambda d: d.__setitem__(slice(base + off, base + off + len(val)), val))
                    rc, out, err = tool(p, "readlink", path)
                    self.assertIn(rc, (0, 1))
                    rc, out, err = tool(p, "walk")
                    self.assertIn(rc, (0, 1))


HASH_PROFILES = {"hash_legacy": (0, False), "hash_halfmd4": (1, False), "hash_tea": (2, False), "hash_legacy_u": (0, True), "hash_halfmd4_u": (1, True), "hash_tea_u": (2, True)}
HASH_ALGS = ["legacy", "half_md4", "tea", "legacy_unsigned", "half_md4_unsigned", "tea_unsigned"]


def lookups(image, d, seed=7):
    rc, out, err = tool(image, "lookups", d, seed)
    assert rc == 0, (out, err)
    return {k: int(v) for k, v in re.findall(r"(\w+)=(-?\d+)", out.decode())}, err


class Hashed(Base):
    """The hash tree of big directories (dir_index): the six hash functions against `debugfs dx_hash`, lookups through trees made with each of them (e2fsck -D rebuilds the index with
    the superblock's default hash and signedness), the fallback to a scan when a tree is damaged, and what a lookup in 100 000 entries costs."""

    def test_the_hash_functions_against_debugfs(self):
        rnd = __import__("random").Random(5)
        names = [n.encode() for n in ext4img.HASH_NAMES if " " not in n and '"' not in n]
        for _ in range(150):
            k = rnd.choice((1, 2, 3, 4, 5, 15, 16, 17, 31, 32, 33, 63, 64, 65, 100, 200, 255))
            names.append(bytes(rnd.choice(b"abcxyz0189-_.\x80\xa9\xc3\xe3\xff\x7f") for _ in range(k)))
        names = [n for n in dict.fromkeys(names) if n not in (b".", b"..") and b'"' not in n and b" " not in n and not n.startswith(b"-")]     # (debugfs would read "-x" as an option)
        for seed in (ext4img.UUID, "00000000-0000-0000-0000-000000000000", "deadbeef-0123-4567-89ab-cdef01234567"):
            for v, alg in enumerate(HASH_ALGS):
                with self.subTest(seed=seed, alg=alg):
                    with tempfile.NamedTemporaryFile("wb", suffix=".cmd", delete=False) as t:
                        t.write(b"".join(b'dx_hash -h %d -s %s "%s"\n' % (v, seed.encode(), n) for n in names))     # by number: debugfs has names for 0..2 only
                    try:
                        r = subprocess.run(["debugfs", "-f", t.name], capture_output=True)
                    finally:
                        os.unlink(t.name)
                    theirs = [(int(a, 16), int(b, 16)) for a, b in re.findall(rb"Hash of .*? is 0x([0-9a-f]+) \(minor 0x([0-9a-f]+)\)", r.stdout)]
                    self.assertEqual(len(theirs), len(names), r.stdout[-500:] + r.stderr[-500:])
                    out = subprocess.run([str(TOOL), "-", "dxhash", str(v), seed, *names], capture_output=True, env=ENV).stdout
                    mine = [(int(line.split()[0], 16), int(line.split()[1], 16)) for line in out.splitlines()]
                    for n, a, b in zip(names, mine, theirs):
                        self.assertEqual(a[0], b[0], f"{alg} {seed} {n!r}: hash {a[0]:08x} against {b[0]:08x}")
                        if v % 3:                                               # the legacy hash has no minor hash (debugfs prints 0)
                            self.assertEqual(a[1], b[1], f"{alg} {seed} {n!r}: minor {a[1]:08x} against {b[1]:08x}")

    def test_lookups_through_trees_of_every_hash(self):
        """Each image: the directory's root says which hash (and the superblock which signedness); every name of the source tree is found through the tree (the walk looks each one up,
        `lookups` once more in a random order) with no fallback; names that are not there are not found."""
        for name, (version, unsigned) in HASH_PROFILES.items():
            with self.subTest(image=name):
                m = images(name)[name]
                self.assertEqual(m["fsck_status"], 0, m["fsck_output"][-800:])
                rc, out, err = tool(image_path(name), "dxinfo", "/h")
                self.assertIn(f"dx=0 version={version} levels=1 unsigned={int(unsigned)}", out.decode())
                rc, out, err = tool(image_path(name), "walk")
                self.assertEqual(rc, 0, err)
                assert_matches(self, m, parse_walk(out))
                st, err = lookups(image_path(name), "/h")
                self.assertEqual(st["names"], 3000)
                self.assertEqual(st["found"], 3000, st)
                self.assertGreaterEqual(st["dx"], 3001, st)
                self.assertEqual(st["dx_fallback"], 0, err)
                self.assertNotIn("hash tree", err)
                present = sorted(p for p in m["files"] if p.startswith("/h/"))
                for bad in (present[0] + "x", present[5][:-1] or "q", "/h/" + "n" * 255, "/h/zzzzzzzz-not-there", "/h/" + "é" * 3):
                    if bad in m["files"]:
                        continue
                    rc, out, err = tool(image_path(name), "stat", bad)
                    self.assertIn("error -2", out.decode(), bad)

    def test_a_damaged_tree_falls_back_to_the_scan(self):
        """The root's info length, its count, its depth, an interior node's limit, a child out of the directory: the tree is given up with one log line, and every name is still found
        by reading the blocks."""
        name = "hash_halfmd4"
        m = images(name)[name]
        rc, out, err = tool(image_path(name), "map", "/h")
        rows = [line.split() for line in out.decode().splitlines()]
        bs = 1024
        first = int(rows[0][2])                                            # the directory's block 0 (the root of the tree) and, from the root, the first interior node
        data = image_path(name).read_bytes()
        root = data[first * bs:(first + 1) * bs]
        node_l = struct.unpack_from("<I", root, 0x24)[0]
        lmap = {}
        for l, kind, pb, run in rows:
            for k in range(int(run)):
                lmap[int(l) + k] = int(pb) + k
        node = lmap[node_l]
        for case, off, val in (("info-length", first * bs + 0x1D, b"\x07"), ("count-0", first * bs + 0x22, b"\0\0"), ("levels-3", first * bs + 0x1E, b"\x03"),
                               ("node-limit", node * bs + 8, b"\x05\x00"), ("child-far", first * bs + 0x24, struct.pack("<I", 999999))):
            with self.subTest(case=case):
                d = bytearray(data)
                d[off:off + len(val)] = val
                p = WORK / f"dx-{case}.img"
                p.write_bytes(d)
                st, err = lookups(p, "/h")
                self.assertEqual(st["found"], 3000, (st, err))
                self.assertEqual(st["dx_fallback"], 1, (st, err))
                self.assertEqual(err.count("hash tree is damaged"), 1, err)

    def test_a_lookup_in_a_directory_of_100000_entries(self):
        """The measurement of docs/EXT4.md: the first lookup in a directory opened afresh (nothing in the cache), and all 100 000 names in a random order, through the tree, against
        the same directory without one (mke2fs -d makes it linear: the scan and the name index, what the driver did before for every directory). The tree is made on a copy by
        `e2fsck -fyD`. Printed; the tree's first lookup must read at most 6 blocks, the scan's reads the whole directory."""
        name = "ext4_dir100k"
        images(name)
        tree = WORK / "dir100k-tree.img"
        shutil.copyfile(image_path(name), tree)
        subprocess.run(["e2fsck", "-fyD", str(tree)], capture_output=True)
        self.assertEqual(subprocess.run(["e2fsck", "-fn", str(tree)], capture_output=True).returncode, 0)
        rc, out, err = tool(tree, "dxinfo", "/many")
        self.assertIn("dx=0 version=1 levels=1", out.decode())
        st, err = lookups(tree, "/many")
        self.assertEqual(st["found"], 100000, st)
        self.assertLessEqual(st["first_reads"], 6, st)
        self.assertEqual(st["dx_fallback"], 0, err)
        st2, err3 = lookups(image_path(name), "/many")
        self.assertEqual(st2["found"], 100000, st2)
        self.assertGreater(st2["first_reads"], 1000, st2)
        print(f"\n  100 000 entries (sanitizer build): first lookup {st['first_us']} us, {st['first_reads']} reads with the tree; {st2['first_us']} us, {st2['first_reads']} reads "
              f"without it; all names: {st['ms']} ms / {st2['ms']} ms", file=sys.stderr)
        tree.unlink()


JBD_MAGIC = ext4img.JBD_MAGIC


class Journal(Base):
    """Journal replay in memory. debugfs's journal commands (e2fsprogs' own jbd2 writer) put transactions into the journal of a copy of an image: a committed one that changes the first
    block of /hello.txt (its new content starts with the journal's magic number, so the copy is stored escaped), a committed one that changes /text.txt and a later one that revokes
    that block (so it must not be replayed), and one that is never committed (/dir/f05.txt: not replayed either). Then the parser's view of the volume, replayed in memory, must be
    e2fsck's: a second copy that `e2fsck -fy` recovered (the reference implementation writes the transactions to their places) is walked without any journal, and the two walks must be
    the same; with --noreplay the walk is the volume as it was before the journal was written. 32-bit tags (ext3, no 64bit) and 64-bit tags, without checksums and with checksums v2 and
    v3 (the tag sizes 8, 10, 12, 14 and 16 bytes)."""

    def journaled(self, profile, csum, tag):
        images(profile)
        base = image_path(profile)
        bs = int(info(base)["block_size"])
        img = WORK / f"jr-{profile}-{tag}.img"
        shutil.copyfile(base, img)
        ext4img.add_transactions(img, csum, tag)
        h = subprocess.run(["dumpe2fs", "-h", str(img)], capture_output=True, text=True).stdout
        ref = WORK / f"jr-{profile}-{tag}-recovered.img"
        shutil.copyfile(img, ref)
        r = subprocess.run(["e2fsck", "-fy", str(ref)], capture_output=True, text=True)
        self.assertLessEqual(r.returncode, 1, r.stdout + r.stderr)
        return img, ref, base, bs, h

    def test_replay_equals_e2fsck(self):
        """On ext3 (no metadata_csum) debugfs's `jo -c` makes a journal with version 1's crc32 whatever version is asked for, and the crc32 it writes into the commit block of a
        transaction that only revokes is not the one the recovery expects: e2fsck (and this parser, which checks it the same way) end the log there, so two transactions are
        replayed and the revoke is not. With metadata_csum the journal gets checksums v2 or v3 as asked."""
        for profile, csum, feature, trans in (("fz_ext3", "none", "journal_incompat_revoke", 3), ("fz_ext3", "v3", "journal_checksum ", 2),
                                              ("fz_ext4_1k", "none", "journal_64bit", 3), ("fz_ext4_1k", "v2", "journal_checksum_v2", 3), ("fz_ext4_1k", "v3", "journal_checksum_v3", 3)):
            with self.subTest(image=profile, checksums=csum):
                img, ref, base, bs, h = self.journaled(profile, csum, csum)
                self.assertIn(feature, re.search(r"Journal features:(.*)", h).group(1) + " ", h)
                rc, out, err = tool(img, "journal")
                text = out.decode()
                self.assertIn(f"needs_recovery=1 replayed=1 transactions={trans} ", text, text + h)
                self.assertRegex(text, r"revoked=[1-9]" if trans == 3 else r"revoked=0", text)
                self.assertIn("badsum=0", text)
                self.assertIn(" escaped", text, "the copy that began with the magic number is stored escaped")
                rc, out, err = tool(img, "cat", "/hello.txt")
                self.assertTrue(out.startswith(JBD_MAGIC + b" hello from the journal"), out[:60])
                mine = parse_walk(tool(img, "walk")[1])
                theirs = parse_walk(tool(ref, "walk")[1])
                self.assertEqual(mine, theirs, "the volume replayed in memory differs from what e2fsck recovered")
                before = parse_walk(tool(base, "walk")[1])
                self.assertEqual(parse_walk(tool(img, "--noreplay", "walk")[1]), before, "--noreplay shows the volume as the disk has it")
                self.assertNotEqual(mine["/hello.txt"]["tail"], before["/hello.txt"]["tail"])
                if trans == 3:
                    self.assertEqual(mine["/text.txt"]["tail"], before["/text.txt"]["tail"], "a revoked block is not replayed")
                else:
                    self.assertNotEqual(mine["/text.txt"]["tail"], before["/text.txt"]["tail"], "the revoke's transaction is not complete: the copy is replayed")
                self.assertEqual(mine["/dir/f05.txt"]["tail"], before["/dir/f05.txt"]["tail"], "an uncommitted transaction is not replayed")

    def test_a_damaged_journal_is_left_alone(self):
        """A journal superblock with a wrong magic number or an unknown feature: the volume is shown as on the disk, with the reason; a data block whose tag checksum is wrong is left out."""
        img, ref, base, bs, h = self.journaled("fz_ext4_1k", "v3", "dmg")
        rc, out, err = tool(img, "stat", "/")
        jino = 8
        r = subprocess.run(["debugfs", "-R", f"bmap <{jino}> 0", str(img)], capture_output=True, text=True)
        jsb = int(r.stdout.split()[-1]) * bs
        data = bytearray(img.read_bytes())
        before = parse_walk(tool(base, "walk")[1])
        for case, off, val, why in (("magic", jsb, b"\0\0\0\0", "no superblock"), ("feature", jsb + 0x28, struct.pack(">I", 0x80 | 0x10 | 0x2), "features this driver does not know"),
                                    ("fast-commit", jsb + 0x28, struct.pack(">I", 0x20 | 0x10 | 0x2), "fast commits")):
            with self.subTest(case=case):
                d = bytearray(data)
                d[off:off + len(val)] = val
                p = WORK / f"jr-dmg-{case}.img"
                p.write_bytes(d)
                rc, out, err = tool(p, "journal")
                self.assertIn("replayed=0", out.decode())
                self.assertIn(why, out.decode())
                self.assertEqual(parse_walk(tool(p, "walk")[1]), before)


XATTR_PREFIX = {1: "user.", 4: "trusted.", 6: "security.", 2: "system.posix_acl_access", 3: "system.posix_acl_default"}


def stored_xattrs(image, path):
    """{full name: value hex} of what the parser finds stored for a path; the two ACLs as getxattr hands them out (the attribute format, version 2)."""
    rc, out, err = tool(image, "xattrs", path)
    assert rc == 0, (out, err)
    found = {}
    for line in out.decode("utf-8", "replace").splitlines():
        idx, name, val = line.split("\t")
        idx = int(idx)
        if idx in (2, 3):
            rc, o2, e2 = tool(image, "acl", path, idx)
            val = o2.decode().strip()
        if idx in XATTR_PREFIX:
            found[XATTR_PREFIX[idx] + name] = val
        else:
            found[f"<{idx}>{name}"] = val
    return found


class Xattrs(Base):
    """Extended attributes: what Linux's getxattr gave for every file of the source tree (user.* values in the inode and in the attribute block, 40 attributes on one file, a directory's,
    the two POSIX ACLs in the attribute format) plus what debugfs set afterwards (trusted.*, security.*) is what the parser finds; 256- and 128-byte inodes (no room in the inode: all in
    blocks). An inline-data volume's system.data is there too, and hidden from the names a program sees (the QEMU test)."""

    def test_attributes_equal_the_source_tree(self):
        for name in ("ext4_xattr", "ext4_xattr_128"):
            with self.subTest(image=name):
                m = images(name)[name]
                self.assertEqual(m["fsck_status"], 0, m["fsck_output"][-800:])
                with_attrs = [p for p, e in m["files"].items() if e.get("xattrs")]
                self.assertGreaterEqual(len(with_attrs), 7, with_attrs)
                for path, e in m["files"].items():
                    self.assertEqual(stored_xattrs(image_path(name), path), e.get("xattrs", {}), path)
                rc, out, err = tool(image_path(name), "walk")
                assert_matches(self, m, parse_walk(out))

    def test_acl_decoding(self):
        """The ACL of /acl (user::rw-, user:1234:r--, group::r--, group:2345:rw-, mask::rw-, other::---) entry by entry, and a damaged ACL value is an error, not a crash."""
        images("ext4_xattr")
        rc, out, err = tool(image_path("ext4_xattr"), "acl", "/acl", 2)
        raw = bytes.fromhex(out.decode().strip())
        self.assertEqual(struct.unpack_from("<I", raw)[0], 2)
        ents = [struct.unpack_from("<HHI", raw, 4 + 8 * k) for k in range((len(raw) - 4) // 8)]
        self.assertEqual(ents, [(1, 6, 0xFFFFFFFF), (2, 4, 1234), (4, 4, 0xFFFFFFFF), (8, 6, 2345), (0x10, 6, 0xFFFFFFFF), (0x20, 0, 0xFFFFFFFF)])
        rc, out, err = tool(image_path("ext4_xattr"), "acl", "/acldir", 3)
        self.assertEqual(out.decode().strip(), m_acl_default_hex())
        rc, out, err = tool(image_path("ext4_xattr"), "acl", "/plain", 2)
        self.assertIn("error -61", out.decode(), "no ACL: ENODATA")


def m_acl_default_hex():
    return (struct.pack("<I", 2) + b"".join(struct.pack("<HHI", t, perm, i) for t, perm, i in ((1, 7, 0xFFFFFFFF), (4, 5, 0xFFFFFFFF), (0x20, 5, 0xFFFFFFFF)))).hex()


class Fuzz(Base):
    """Thousands of random mutations of whole volumes: bit flips, bytes and fields set to extremes, copies of one place over another and (rarely) truncation, three quarters of them in
    the superblock, the group descriptors and the blocks the walk of the intact volume read as inode tables, directories, extent trees and indirect blocks. Each damaged volume is
    opened and walked (every file read, every name looked up, directories read from positions that are not entry boundaries) under AddressSanitizer and UBSan, with a time limit."""

    def run_fuzz(self, name, seed, cases, mutations):
        images(name)
        rc, out, err = tool(image_path(name), "fuzz", seed, cases, mutations, timeout=3600)
        self.assertEqual(rc, 0, err)
        text = out.decode()
        m = re.search(r"fuzz: (\d+) iterations, (\d+) mounted, (\d+) refused", text)
        self.assertIsNotNone(m, text)
        self.assertEqual(int(m.group(1)), cases)
        print(f"\n  {name}: {text.strip()}", file=sys.stderr)
        return text

    def test_fuzz(self):
        n = int(os.environ.get("TOUHOU_EXT4_FUZZ", "1500"))
        for k, name in enumerate(("fz_ext4", "fz_ext4_1k", "fz_ext2", "fz_ext3", "fz_inline", "fz_metabg", "fz_bigdir", "fz_bigdir_64k", "fz_nofiletype", "ext2_bigdir")):
            with self.subTest(image=name):
                self.run_fuzz(name, 1000 + k, n, 4)
        with self.subTest(image="fz_ext4 with many mutations"):
            self.run_fuzz("fz_ext4", 99, max(n // 3, 100), 40)
        # the second round: a hash tree of two levels, attributes in inodes and blocks with ACLs, and a journal that holds transactions (its blocks are damaged too)
        for k, name in enumerate(("hash_halfmd4_u", "ext4_xattr", "ext4_xattr_128")):
            with self.subTest(image=name):
                self.run_fuzz(name, 2000 + k, n, 4)
        with self.subTest(image="a journal with transactions"):
            images("fz_ext4_1k")
            img = WORK / "fuzz-journal.img"
            shutil.copyfile(image_path("fz_ext4_1k"), img)
            ext4img.add_transactions(img, "v3", "fz")
            rc, out, err = tool(img, "fuzz", 3000, n, 4, timeout=3600)
            self.assertEqual(rc, 0, err)
            self.assertIn(f"fuzz: {n} iterations", out.decode())
            print(f"\n  journal: {out.decode().strip()}", file=sys.stderr)


import ext4ops  # noqa: E402

WRITE_WORK = IMGDIR / "write"


class Write(Base):
    """The writer (kernel/fs/ext4_write.c, docs/EXT4.md "Writing"): randomized operation sequences whose every answer must be Linux's, after which e2fsck -fn must find
    nothing and debugfs must read the model back (tests/host/ext4ops.py); hash trees and extent trees driven to their deeper shapes; the refusals; a read-only open never
    writes; times, owners and attributes of existing files survive."""

    def log(self, s):
        print(s, file=sys.stderr)

    def randomized(self, name, steps, block, mkfs="-O ^has_journal", size=128, seed=1):
        n = ext4ops.randomized(TOOL, WRITE_WORK / name, steps=steps, seed=seed, block=block, mkfs=mkfs.split(), size_mb=size, round_len=500, log=self.log)
        self.assertGreaterEqual(n, steps)

    def test_randomized_4k_default_features(self):
        """mkfs.ext4 -O ^has_journal (metadata_csum, 64bit, flex_bg, dir_index, extents, 256-byte inodes), 4 KiB blocks, 2500 operations."""
        self.randomized("r4k", int(os.environ.get("TOUHOU_EXT4_STEPS", "2500")), 4096, seed=21)

    def test_randomized_1k_blocks(self):
        """1 KiB blocks: more extents per file, deeper trees, directory blocks that fill fast."""
        self.randomized("r1k", 1500, 1024, size=96, seed=22)

    def test_randomized_gdt_csum_without_metadata_csum(self):
        """The older descriptor checksum (crc16 of uninit_bg) instead of metadata_csum."""
        self.randomized("rgdt", 1000, 4096, "-O ^has_journal,^metadata_csum,uninit_bg", seed=23)

    def test_randomized_32_byte_descriptors_no_flex_bg(self):
        """No 64bit (32-byte group descriptors), no flex_bg (every group's bitmaps and table in the group itself), no checksums at all, 2 KiB blocks."""
        self.randomized("rold", 1000, 2048, "-O ^has_journal,^64bit,^flex_bg,^metadata_csum,^uninit_bg", seed=24)

    def test_randomized_128_byte_inodes(self):
        """Inodes without extra fields: times in seconds only, no creation time, a 16-bit inode checksum."""
        self.randomized("ri128", 1000, 4096, "-O ^has_journal -I 128", seed=25)

    def test_randomized_meta_bg(self):
        """meta_bg (the descriptors of each meta group in its first, second and last group) without resize_inode, 1 KiB blocks."""
        self.randomized("rmeta", 1000, 1024, "-O ^has_journal,meta_bg,^resize_inode", seed=26)

    def test_randomized_64k_blocks(self):
        """Blocks of 64 KiB: directory records of 65536 bytes (stored as 65535), extent nodes of 5459 entries, hash-tree nodes of 8187 slots."""
        self.randomized("r64k", 800, 65536, size=512, seed=27)

    def test_a_directory_becomes_a_two_level_hash_tree(self):
        """6000 names in one directory on 1 KiB blocks: linear, then a tree (leaf splits), then an index of two levels; a third removed, renames out and in, grown again."""
        img = ext4ops.scripted(TOOL, WRITE_WORK / "bigdir", ext4ops.bigdir_rounds(6000), block=1024, size_mb=64, log=self.log)
        rc, out, err = tool(img, "dxinfo", "/big")
        self.assertIn("dx=0 version=1 levels=1", out.decode())
        rc, out, err = tool(img, "lookups", "/big")
        self.assertRegex(out.decode(), r"dx_fallback=0\b")

    def test_large_dir_a_third_index_level(self):
        """large_dir: 40000 names of 240 to 248 bytes in one directory on 1 KiB blocks (three to a leaf) need an index of three levels; a third removed, renames, grown again.
        About a minute."""
        img = ext4ops.scripted(TOOL, WRITE_WORK / "largedir", ext4ops.bigdir_rounds(40000, namelen=(240, 248)), block=1024, size_mb=256,
                               mkfs=("-O", "^has_journal,large_dir", "-N", "50000"), log=self.log)
        rc, out, err = tool(img, "dxinfo", "/big")
        self.assertIn("dx=0 version=1 levels=2", out.decode())

    def test_extent_trees_grow_split_and_shrink(self):
        """A file of 3000 extents on 1 KiB blocks (a tree of depth 2), 750 more written into its holes (splits inside full leaves, the tree packed again), then cut back to
        nothing in six steps; and a file growing behind it in big writes."""
        ext4ops.scripted(TOOL, WRITE_WORK / "frag", ext4ops.fragment_rounds(3000, 1024), block=1024, size_mb=64, log=self.log)

    def test_refusals_with_their_reasons(self):
        """Features this driver does not write, block maps, a volume not unmounted cleanly or marked with errors: refused read-write, with the reason. (A journal is
        written since phase 3b: mkfs.ext4's default volume is taken; the journals it is not are JournalWrite's.)"""
        images("ext4", "ext4_inline", "ext2_1k", "ext4_nojournal")
        cases = {image_path("ext4_inline"): r"does not write correctly: .*inline_data", image_path("ext2_1k"): r"block maps"}
        rc, out, err = tool(image_path("ext4"), "--rw", "rwcheck")
        self.assertIn("rw=0 why=", out.decode(), "a journaled volume of mkfs.ext4's defaults is written")
        WRITE_WORK.mkdir(parents=True, exist_ok=True)
        for feat, why in (("bigalloc", "bigalloc"), ("mmp", "mmp"), ("quota", "quota"), ("encrypt", "encrypt"), ("casefold", "casefold"), ("orphan_file", "orphan_file"),
                          ("project", "project"), ("ea_inode", "ea_inode")):
            img = WRITE_WORK / f"feat-{feat}.img"
            r = subprocess.run(["mkfs.ext4", "-q", "-F", "-O", f"^has_journal,{feat}", *(["-C", "16384"] if feat == "bigalloc" else []), str(img), "16M"], capture_output=True)
            if r.returncode:
                self.log(f"  (mkfs.ext4 cannot make a volume with {feat} alone: not checked)")
                continue
            cases[img] = r"does not write correctly: .*" + why
        for img, why in cases.items():
            rc, out, err = tool(img, "--rw", "rwcheck")
            self.assertRegex(out.decode(), r"rw=-30 why=.*" + why, str(img))
            rc, out, err = tool(img, "--rw", "ops", "/dev/null")
            self.assertEqual(rc, 3, f"{img}: the writer must not start")
        rc, out, err = tool(image_path("ext4_nojournal"), "--rw", "rwcheck")
        self.assertIn("rw=0 why=", out.decode())
        img = WORK / "unknown-rocompat.img"                             # a ro_compat bit nobody knows yet: a reader may ignore it, a writer may not
        shutil.copyfile(image_path("ext4_nojournal"), img)
        with open(img, "r+b") as f:
            f.seek(1024 + 0x64)
            ro = struct.unpack("<I", f.read(4))[0]
            f.seek(1024 + 0x64)
            f.write(struct.pack("<I", ro | 0x40000000))
        rc, out, err = tool(img, "walk")
        self.assertEqual(rc, 0, "the reader still reads it")
        rc, out, err = tool(img, "--rw", "rwcheck")
        self.assertRegex(out.decode(), r"rw=-30 why=.*does not write correctly: 0x40000000")
        for state, why in ((0, "not unmounted cleanly"), (3, "marked as having errors")):
            img = WORK / f"state{state}.img"
            shutil.copyfile(image_path("ext4_nojournal"), img)
            subprocess.run(["debugfs", "-w", "-R", f"ssv state {state}", str(img)], capture_output=True, check=True)
            rc, out, err = tool(img, "--rw", "rwcheck")
            self.assertRegex(out.decode(), r"rw=-30 why=.*" + why)

    def test_a_read_only_open_never_writes(self):
        """Without --rw there is no write callback: a whole walk of a volume the writer could take writes nothing, and the image is unchanged."""
        images("ext4_nojournal")
        img = WORK / "ro-check.img"
        shutil.copyfile(image_path("ext4_nojournal"), img)
        h = hashlib.sha256(img.read_bytes()).hexdigest()
        for args in (("walk",), ("--rw", "walk"), ("--rw", "rwcheck")):
            rc, out, err = tool(img, *args)
            self.assertIn("device_writes=0", err, args)
        self.assertEqual(hashlib.sha256(img.read_bytes()).hexdigest(), h)

    def run_ops(self, img, lines, pool=None):
        WRITE_WORK.mkdir(parents=True, exist_ok=True)
        sp = WRITE_WORK / "one.ops"
        sp.write_text("".join("\t".join(map(str, l)) + "\n" for l in lines), encoding="utf-8")
        pool = pool or (WRITE_WORK / "pool.bin")
        if not pool.exists():
            pool.write_bytes(os.urandom(ext4ops.POOL_SIZE))
        rc, out, err = tool(img, "--rw", "ops", sp, pool)
        self.assertEqual(rc, 0, out.decode() + err)
        return [int(l.split()[1]) for l in out.decode().splitlines() if len(l.split()) == 2 and l.split()[0].isdigit()]

    def fsck_clean(self, img):
        rc, problems = ext4ops.fsck(img)
        self.assertEqual((rc, problems), (0, []), f"e2fsck -fn: {problems}")

    def test_times_owners_and_an_open_file_without_a_name(self):
        """The four times with nanoseconds (the creation time too), owners above 16 bits; a file that loses its last name while open is freed at its close (the free
        counts come back)."""
        img = WRITE_WORK / "times.img"
        WRITE_WORK.mkdir(parents=True, exist_ok=True)
        subprocess.run(["mkfs.ext4", "-q", "-F", "-O", "^has_journal", str(img), "32M"], check=True, capture_output=True)
        rc, out, err = tool(img, "statfs")
        free0 = out.decode().split()
        got = self.run_ops(img, [("create", "/t", "640"), ("utime", "/t", 1234567890, 2000000000, 111, 999999999), ("chown", "/t", 70000, 3000000),
                                 ("create", "/o", "644"), ("write", "/o", 0, 1000000, 0), ("open", 1, "/o"), ("unlink", "/o"), ("writeh", 1, 1000000, 500000, 7),
                                 ("sync",), ("close", 1), ("unlink", "/t")])
        self.assertEqual(got, [0, 0, 0, 0, 1000000, 0, 0, 500000, 0, 0, 0])
        self.fsck_clean(img)
        rc, out, err = tool(img, "statfs")
        self.assertEqual(out.decode().split(), free0, "the blocks and the inodes came back (the open file's at its close)")
        got = self.run_ops(img, [("create", "/t", "640"), ("utime", "/t", 1234567890, 2000000000, 111, 999999999), ("chown", "/t", 70000, 3000000)])
        o = debugfs_batch(img, ["stat /t"])["stat /t"]
        self.assertRegex(o, r"User:\s+70000\s+Group:\s+3000000")
        self.assertRegex(o, r"atime: 0x499602d2:000001bc")             # 1234567890 s, 111 ns (<< 2)
        self.assertRegex(o, r"mtime: 0x77359400:ee6b27fc")             # 2000000000 s, 999999999 ns (<< 2)
        self.assertRegex(o, r"crtime: 0x[0-9a-f]{8}:[0-9a-f]{8}")
        self.assertRegex(o, r"Mode:\s+0640")
        self.fsck_clean(img)

    def test_a_full_volume(self):
        """Writing until the volume is full gives a short write, then ENOSPC; the last inode, then ENOSPC; the volume stays consistent, and everything comes back when the
        files go."""
        img = WRITE_WORK / "full.img"
        WRITE_WORK.mkdir(parents=True, exist_ok=True)
        subprocess.run(["mkfs.ext4", "-q", "-F", "-O", "^has_journal", "-N", "64", str(img), "8M"], check=True, capture_output=True)
        rc, out, err = tool(img, "statfs")
        free0 = out.decode().split()
        ops = [("create", "/big", "644")] + [("write", "/big", k * 2000000, 2000000, 0) for k in range(6)]
        ops += [("create", f"/f{k}", "644") for k in range(60)] + [("mkdir", "/d", "755"), ("symlink", "x" * 200, "/longlink")]
        got = self.run_ops(img, ops)
        self.assertEqual(got[0], 0)
        written = [x for x in got[1:7]]
        self.assertTrue(any(0 < x < 2000000 for x in written) and written[-1] == -28, f"a short write, then ENOSPC: {written}")
        self.assertIn(-28, got[7:], "the inodes ran out")
        self.fsck_clean(img)
        names = ["/big"] + [f"/f{k}" for k in range(60)] + ["/longlink"]
        got = self.run_ops(img, [("unlink", n) for n in names] + [("rmdir", "/d")])
        self.fsck_clean(img)
        rc, out, err = tool(img, "statfs")
        self.assertEqual(out.decode().split(), free0, "every block and inode came back")

    def test_one_write_of_150_mib(self):
        """One write call bigger than an extent can be (32768 blocks of 4 KiB = 128 MiB): it is recorded as two extents; e2fsck clean, debugfs reads it back."""
        img = WRITE_WORK / "bigwrite.img"
        WRITE_WORK.mkdir(parents=True, exist_ok=True)
        subprocess.run(["mkfs.ext4", "-q", "-F", "-O", "^has_journal", str(img), "256M"], check=True, capture_output=True)
        n = 150 << 20
        got = self.run_ops(img, [("create", "/big", "644"), ("fill", "/big", 4096, n, 0xA5)])
        self.assertEqual(got, [0, n])
        self.fsck_clean(img)
        rc, out, err = tool(img, "map", "/big")
        rows = [l.split() for l in out.decode().splitlines()]
        self.assertEqual(rows[0][:2], ["0", "hole"])
        self.assertEqual(sum(int(r[3]) for r in rows if r[1] == "mapped"), n // 4096)
        h = hashlib.md5()
        h.update(bytes(4096))
        h.update(b"\xa5" * n)
        r = subprocess.run(f"debugfs -R 'dump /big /dev/stdout' {img} 2>/dev/null | md5sum", shell=True, capture_output=True, text=True)
        self.assertEqual(r.stdout.split()[0], h.hexdigest())

    def test_link_counts_at_their_limit(self):
        """65 000 links at most, as the format says: a directory with 64 998 subdirectories has 65 000 links, with one more it says 1 ("not known": dir_nlink), and
        e2fsck agrees with both; a file takes its 65 000th name and refuses the next (EMLINK), and so does a directory on a volume without dir_nlink. About half a
        minute."""
        WRITE_WORK.mkdir(parents=True, exist_ok=True)

        def links(img, p):
            return int(re.search(r"Links:\s+(\d+)", debugfs_batch(img, [f"stat {p}"])[f"stat {p}"]).group(1))

        img = WRITE_WORK / "nlink.img"
        subprocess.run(["mkfs.ext4", "-q", "-F", "-b", "1024", "-O", "^has_journal", "-N", "70000", str(img), "160M"], check=True, capture_output=True)
        got = self.run_ops(img, [("mkdir", "/p", "755")] + [("mkdir", f"/p/d{k:05d}", "755") for k in range(64998)])
        self.assertEqual(set(got), {0})
        self.assertEqual(links(img, "/p"), 65000)
        self.fsck_clean(img)
        self.assertEqual(self.run_ops(img, [("mkdir", "/p/one-more", "755")]), [0])
        self.assertEqual(links(img, "/p"), 1)
        self.fsck_clean(img)
        # just below the limit by debugfs (e2fsck would count the real links): a file, and a directory without dir_nlink
        img = WRITE_WORK / "nlink-small.img"
        subprocess.run(["mkfs.ext4", "-q", "-F", "-O", "^has_journal,^dir_nlink", str(img), "8M"], check=True, capture_output=True)
        self.assertEqual(self.run_ops(img, [("create", "/f", "644"), ("mkdir", "/d", "755")]), [0, 0])
        for p in ("/f", "/d"):
            subprocess.run(["debugfs", "-w", "-R", f"sif {p} links_count 64999", str(img)], check=True, capture_output=True)
        got = self.run_ops(img, [("link", "/f", "/f2"), ("link", "/f", "/f3"), ("mkdir", "/d/a", "755"), ("mkdir", "/d/b", "755"), ("rename", "/d/a", "/d2"),
                                 ("rename", "/d2", "/d/c")])
        self.assertEqual(got, [0, -31, 0, -31, 0, 0], "65 000 links, then EMLINK; a directory moved out and back in")
        self.assertEqual((links(img, "/f"), links(img, "/d")), (65000, 65000))
        self.assertEqual(self.run_ops(img, [("mkdir", "/d2", "755"), ("rename", "/d2", "/d/e")]), [0, -31], "a directory moved in past the limit: EMLINK")

    def test_a_crash_at_any_write(self):
        """The power cut at 40 random device writes of a run of 400 operations (4 KiB blocks) and at 30 of a run on 1 KiB blocks: a volume that says "clean" is clean
        for e2fsck -fn as it is, one that says "not clean" is repaired by e2fsck -fy and is clean after it. What a crash costs without a journal, and nothing more."""
        total, clean, repaired = ext4ops.crash_cuts(TOOL, WRITE_WORK / "cut4k", ops_n=400, cuts=40, seed=41, block=4096, size_mb=64, log=self.log)
        self.assertEqual(clean + repaired, 40)
        total, clean, repaired = ext4ops.crash_cuts(TOOL, WRITE_WORK / "cut1k", ops_n=300, cuts=30, seed=42, block=1024, size_mb=48, log=self.log)
        self.assertEqual(clean + repaired, 30)

    def test_clean_after_a_sync_in_use_after_a_change(self):
        """The state on the disk: a crash right after a sync leaves a clean volume (e2fsck finds nothing, the writer takes it again); a crash after a change that was not
        synced leaves it "not clean", and the writer refuses it until e2fsck has been run."""
        img = WRITE_WORK / "crash.img"
        WRITE_WORK.mkdir(parents=True, exist_ok=True)
        subprocess.run(["mkfs.ext4", "-q", "-F", "-O", "^has_journal", str(img), "16M"], check=True, capture_output=True)
        got = self.run_ops(img, [("mkdir", "/d", "755"), ("create", "/d/a", "644"), ("write", "/d/a", 0, 300000, 5), ("sync",), ("crash",)])
        self.assertEqual(got, [0, 0, 300000, 0, 0])
        self.fsck_clean(img)
        rc, out, err = tool(img, "--rw", "rwcheck")
        self.assertIn("rw=0 why=", out.decode(), "synced, then the crash: clean")
        got = self.run_ops(img, [("create", "/d/b", "644"), ("write", "/d/b", 0, 5000, 9), ("crash",)])
        rc, out, err = tool(img, "--rw", "rwcheck")
        self.assertRegex(out.decode(), r"rw=-30 why=.*not unmounted cleanly", "a change, then the crash: in use")
        r = subprocess.run(["e2fsck", "-fy", str(img)], capture_output=True, text=True)
        self.assertLess(r.returncode, 4, r.stdout)
        rc, out, err = tool(img, "--rw", "rwcheck")
        self.assertIn("rw=0 why=", out.decode(), "e2fsck made it clean again")
        self.fsck_clean(img)
        # an open file without a name at the sync: on the disk a free inode that still holds blocks, so the volume stays "in use" until the close
        got = self.run_ops(img, [("open", 2, "/d/a"), ("unlink", "/d/a"), ("sync",), ("crash",)])
        self.assertEqual(got, [0, 0, 0, 0])
        self.assertEqual(ext4ops.fs_state(img), "not clean")
        r = subprocess.run(["e2fsck", "-fy", str(img)], capture_output=True, text=True)
        self.assertLess(r.returncode, 4, r.stdout)
        self.fsck_clean(img)
        got = self.run_ops(img, [("create", "/d/c", "644"), ("open", 3, "/d/c"), ("unlink", "/d/c"), ("sync",), ("close", 3), ("sync",), ("crash",)])
        self.assertEqual(ext4ops.fs_state(img), "clean", "after its close and a sync")
        self.fsck_clean(img)

    def test_the_writer_on_damaged_volumes(self):
        """The writer is no more trusting than the reader: copies of a writable volume damaged in memory (four changes each, three quarters in its metadata) are opened
        read-write and given a script of 180 operations (writes into a file of 1200 extents, renames, links, 150 new names in one directory, removals, truncations); each
        must be refused or end in errors, never in a crash, an overrun or a hang (AddressSanitizer, UBSan, 20 s per volume). TOUHOU_EXT4_WFUZZ sets the count per image."""
        images("fz_ext4", "fz_bigdir")
        WRITE_WORK.mkdir(parents=True, exist_ok=True)
        pool = WRITE_WORK / "pool.bin"
        if not pool.exists():
            pool.write_bytes(os.urandom(ext4ops.POOL_SIZE))
        n = int(os.environ.get("TOUHOU_EXT4_WFUZZ", "300"))
        common = [("create", "/new1", "644"), ("write", "/new1", 0, 100000, 0), ("mkdir", "/nd", "755"), ("rename", "/dir/sub", "/nd/sub"), ("rename", "/hello.txt", "/nd/hello"),
                  ("unlink", "/hard1"), ("link", "/data.bin", "/nd/data-link"), ("symlink", "x" * 300, "/nd/sym"), ("unlink", "/dir/f05.txt"), ("rmdir", "/emptydir"),
                  ("truncate", "/data.bin", 100), ("write", "/holes.bin", 200000, 50000, 7), ("chmod", "/text.txt", "600"), ("chown", "/text.txt", 70000, 7)]
        scripts = {
            "fz_ext4": common + [("write", "/islands.bin", k * 4096, 4096, k * 13) for k in (1, 2, 4, 5, 7, 8, 100, 101, 400)] + [("truncate", "/islands.bin", 2000000)]
                       + [("create", f"/dir/n{k:03d}-with-a-longer-name", "644") for k in range(150)] + [("unlink", f"/dir/n{k:03d}-with-a-longer-name") for k in range(0, 150, 3)]
                       + [("sync",)],
            "fz_bigdir": common + [("create", f"/many/x{k:03d}", "644") for k in range(100)]
                         + [("unlink", f"/many/file-{i:05d}-{(i * 2654435761) % 1000003:06d}.dat") for i in range(0, 3000, 50)] + [("rename", "/many", "/many2"), ("sync",)],
        }
        for prof, ops in scripts.items():
            sp = WRITE_WORK / f"wfuzz-{prof}.ops"
            sp.write_text("".join("\t".join(map(str, o)) + "\n" for o in ops), encoding="utf-8")
            rc, out, err = tool(image_path(prof), "wfuzz", 4000 + len(prof), n, 4, sp, pool, timeout=3600)
            self.assertEqual(rc, 0, err)
            self.assertIn(f"wfuzz: {n} iterations", out.decode())
            self.log(f"  {prof}: {out.decode().strip()}")

    def test_existing_files_keep_their_attributes(self):
        """A volume of mke2fs -d with extended attributes: files renamed, re-moded and rewritten keep their attributes (in the inode and in a block); e2fsck stays clean."""
        images("ext4_xattr")
        img = WORK / "xattr-rw.img"
        shutil.copyfile(image_path("ext4_xattr"), img)
        before = {p: tool(img, "xattrs", p)[1] for p in ("/small", "/big", "/many", "/acl")}
        got = self.run_ops(img, [("rename", "/small", "/small-moved"), ("chmod", "/big", "600"), ("write", "/many", 5, 100, 0), ("truncate", "/acl", 3),
                                 ("chown", "/big", 1000, 1000), ("unlink", "/plain"), ("mkdir", "/adir/sub", "755")])
        self.assertEqual(got, [0, 0, 100, 0, 0, 0, 0])
        self.fsck_clean(img)
        after = {p: tool(img, "xattrs", p if p != "/small" else "/small-moved")[1] for p in before}
        self.assertEqual(after, before, "the attributes of every changed file are as they were")


class Checksums(Base):
    """metadata_csum verified (docs/EXT4.md, "Checksums"; the review of 2026-12-08, F11): on mkfs.ext4's own 4 KiB volume, one byte of a structure changed where it
    means nothing (a reserved field, the slack of a directory block, an unused extent slot) and its checksum left as it was. The superblock, a group descriptor, the
    journal's superblock: no read-write mount, with the reason; the volume reads read only. An inode, a directory block, an extent block: that file answers EIO
    (said once in the log), and on a read-write mount the next change marks the volume with errors, after which nothing is written. A hash-tree block: the reader
    gives the tree up and still finds the names, the writer's insert answers EIO. An attribute block: its file's attributes answer EIO, removing the file marks the
    volume. A block bitmap: the first allocation in its group marks the volume."""

    def volume(self, name):
        img = WRITE_WORK / f"csum-{name}.img"
        WRITE_WORK.mkdir(parents=True, exist_ok=True)
        subprocess.run(["mkfs.ext4", "-q", "-F", "-b", "4096", str(img), "64M"], check=True, capture_output=True)
        ops = [("create", "/a", "644"), ("write", "/a", 0, 5000, 1), ("mkdir", "/d", "755")] + [("create", f"/d/n{i}", "644") for i in range(10)]
        ops += [("create", "/frag", "644")] + [("write", "/frag", 2 * i * 4096, 4096, i) for i in range(8)]     # eight extents: a tree of depth 1
        self.assertEqual(Write.run_ops(self, img, ops), [0, 5000, 0] + [0] * 10 + [0] + [4096] * 8)
        rc, problems = ext4ops.fsck(img)
        self.assertEqual((rc, problems), (0, []))
        return img

    def poke(self, img, off):
        with open(img, "r+b") as f:
            f.seek(off)
            b = f.read(1)
            f.seek(off)
            f.write(bytes([b[0] ^ 0x5A]))

    def state(self, img):
        return re.search(r"Filesystem state:\s+(.*)", self.dumpe2fs_h(img)).group(1).strip()

    def dumpe2fs_h(self, img):
        return subprocess.run(["dumpe2fs", "-h", str(img)], capture_output=True, text=True).stdout

    def test_the_superblock_a_descriptor_and_the_journal_superblock(self):
        """No read-write mount over a wrong checksum of the volume's own description; read only, the files are there."""
        cases = {
            "superblock": (lambda img: 1024 + 0x78, "its superblock fails its checksum"),                              # s_volume_name[0]
            "descriptor": (lambda img: 4096 + 0x3C, "the descriptor of group 0 fails its checksum"),                  # bg_reserved of group 0
            "journal": (lambda img: int(subprocess.run(["debugfs", "-R", "bmap <8> 0", str(img)], capture_output=True, text=True).stdout.split()[-1]) * 4096 + 0x200,
                        "journal's superblock fails its checksum"),                                                  # an unused s_users slot
        }
        for name, (where, why) in cases.items():
            with self.subTest(structure=name):
                img = self.volume(name)
                self.poke(img, where(img))
                rc, out, err = tool(img, "--rw", "rwcheck")
                self.assertRegex(out.decode(), r"rw=-30 why=.*" + why)
                rc, out, err = tool(img, "cat", "/a")
                self.assertEqual((rc, len(out)), (0, 5000), err)

    def test_an_inode_a_directory_block_and_an_extent_block(self):
        """EIO for the damaged file read only; on a read-write mount that EIO, then the volume marked: the next call answers EROFS, the state says errors."""
        def inode_a(img):
            out = subprocess.run(["debugfs", "-R", "imap /a", str(img)], capture_output=True, text=True).stdout
            m = re.search(r"located at block (\d+), offset (0x[0-9a-f]+)", out)
            return int(m.group(1)) * 4096 + int(m.group(2), 16) + 0x7E                                               # l_i_reserved
        def dir_d(img):
            return int(subprocess.run(["debugfs", "-R", "blocks /d", str(img)], capture_output=True, text=True).stdout.split()[0]) * 4096 + 4096 - 13   # slack before the tail
        def ext_frag(img):
            out = subprocess.run(["debugfs", "-R", "stat /frag", str(img)], capture_output=True, text=True).stdout
            return int(re.search(r"\(ETB0\):(\d+)", out).group(1)) * 4096 + 12 + 12 * 300                             # an unused slot of the leaf
        cases = {"inode": (inode_a, "/a", ("write", "/a", 0, 10, 0)), "directory block": (dir_d, "/d/n3", ("create", "/d/new", "644")),
                 "extent block": (ext_frag, "/frag", ("write", "/frag", 0, 10, 0))}
        for name, (where, path, change) in cases.items():
            with self.subTest(structure=name):
                img = self.volume(name.replace(" ", "-"))
                self.poke(img, where(img))
                rc, out, err = tool(img, "cat", path)
                self.assertNotEqual(rc, 0, f"{path} read through a wrong checksum")
                self.assertIn("fails its checksum", err)
                WRITE_WORK.mkdir(parents=True, exist_ok=True)
                sp = WRITE_WORK / "csum.ops"
                sp.write_text("\t".join(map(str, change)) + "\ncreate\t/later\t644\n", encoding="utf-8")
                rc, out, err = tool(img, "--rw", "ops", sp, WRITE_WORK / "pool.bin")
                answers = [int(l.split()[1]) for l in out.decode().splitlines() if len(l.split()) == 2 and l.split()[0].isdigit()]
                self.assertEqual(answers, [-5, -30], out.decode() + err)
                self.assertIn("with errors", self.state(img))

    def test_a_hash_tree_block(self):
        """One byte of a hash-tree root that means nothing (its unused flags) changed: the reader gives the tree up (said in the log) and finds the names block by
        block, each leaf verified; on a read-write mount the insert through the tree answers EIO, and the next change EROFS."""
        img = self.volume("dx")
        names = [f"/h/{i:03d}" + "x" * 56 for i in range(150)]
        self.assertEqual(Write.run_ops(self, img, [("mkdir", "/h", "755")] + [("create", n, "644") for n in names]), [0] * 151)
        rc, out, err = tool(img, "dxinfo", "/h")
        self.assertRegex(out.decode(), r"dx=0 version=\d+ levels=0")
        blk = int(subprocess.run(["debugfs", "-R", "blocks /h", str(img)], capture_output=True, text=True).stdout.split()[0])
        self.poke(img, blk * 4096 + 0x1F)
        rc, out, err = tool(img, "dxinfo", "/h")
        self.assertIn("dx=-5", out.decode())
        self.assertIn("hash-tree block of directory inode", err)
        rc, out, err = tool(img, "cat", names[77])
        self.assertEqual((rc, out), (0, b""), err)
        WRITE_WORK.mkdir(parents=True, exist_ok=True)
        sp = WRITE_WORK / "csum.ops"
        sp.write_text("create\t/h/new\t644\ncreate\t/later\t644\n", encoding="utf-8")
        rc, out, err = tool(img, "--rw", "ops", sp, WRITE_WORK / "pool.bin")
        answers = [int(l.split()[1]) for l in out.decode().splitlines() if len(l.split()) == 2 and l.split()[0].isdigit()]
        self.assertEqual(answers, [-5, -30], out.decode() + err)
        self.assertIn("with errors", self.state(img))

    def test_an_attribute_block(self):
        """A value too big for the inode (debugfs puts it in an attribute block) and one byte of the block header's reserved words changed: the reader's listing
        answers EIO. On a read-write mount the removal of the file's last name answers 0 and freeing the inode fails (the block's reference count is not
        believed), as Linux's eviction would: the volume is marked, the running transaction dropped, so the disk keeps the name and the next change is EROFS."""
        img = self.volume("xattr")
        val = WRITE_WORK / "xattr-value.bin"
        val.write_bytes(b"v" * 1000)
        r = subprocess.run(["debugfs", "-w", "-R", f"ea_set -f {val} /a user.big", str(img)], capture_output=True, text=True)
        m = re.search(r"File ACL: (\d+)", subprocess.run(["debugfs", "-R", "stat /a", str(img)], capture_output=True, text=True).stdout)
        self.assertTrue(m and int(m.group(1)), r.stdout + r.stderr)
        rc, out, err = tool(img, "xattrs", "/a")
        self.assertEqual(rc, 0, out.decode() + err)
        self.assertIn("big", out.decode())
        self.poke(img, int(m.group(1)) * 4096 + 0x18)                                                     # h_reserved
        rc, out, err = tool(img, "xattrs", "/a")
        self.assertEqual(rc, 1, out.decode() + err)
        self.assertIn("attribute block", err)
        WRITE_WORK.mkdir(parents=True, exist_ok=True)
        sp = WRITE_WORK / "csum.ops"
        sp.write_text("unlink\t/a\ncreate\t/later\t644\n", encoding="utf-8")
        rc, out, err = tool(img, "--rw", "ops", sp, WRITE_WORK / "pool.bin")
        answers = [int(l.split()[1]) for l in out.decode().splitlines() if len(l.split()) == 2 and l.split()[0].isdigit()]
        self.assertEqual(answers, [0, -30], out.decode() + err)
        self.assertIn("attribute block", err)
        self.assertIn("with errors", self.state(img))
        rc, out, err = tool(img, "stat", "/a")
        self.assertEqual(rc, 0, "the unlink was in the transaction the error dropped: " + out.decode() + err)

    def test_a_block_bitmap(self):
        """A bit of group 0's block bitmap changed (eight free blocks shown in use): the mount is taken (bitmaps are verified when the writer takes one), the first
        allocation in the group fails and marks the volume."""
        img = self.volume("bitmap")
        out = subprocess.run(["dumpe2fs", str(img)], capture_output=True, text=True).stdout
        bb = int(re.search(r"Group 0:.*?Block bitmap at (\d+)", out, re.S).group(1))
        self.poke(img, bb * 4096 + 16000 // 8)
        WRITE_WORK.mkdir(parents=True, exist_ok=True)
        sp = WRITE_WORK / "csum.ops"
        sp.write_text("create\t/new\t644\nwrite\t/new\t0\t8192\t0\ncreate\t/later\t644\n", encoding="utf-8")
        rc, out, err = tool(img, "--rw", "ops", sp, WRITE_WORK / "pool.bin")
        answers = [int(l.split()[1]) for l in out.decode().splitlines() if len(l.split()) == 2 and l.split()[0].isdigit()]
        self.assertEqual(answers, [0, -5, -30], out.decode() + err)
        self.assertIn("block bitmap of group 0 fails its checksum", err)
        self.assertIn("with errors", self.state(img))


class JournalWrite(Base):
    """The journal this driver writes (kernel/fs/ext4_journal.c, docs/EXT4.md "The journal", phase 3b): the randomized sequences on journaled volumes, the power cut at
    random writes and every cut replayed by e2fsck and by the driver into a committed state of the model, a journal that e2fsprogs wrote replayed on the disk, the
    orphan list, and the journals it refuses."""

    def log(self, s):
        print(s, file=sys.stderr)

    def dumpe2fs(self, img):
        return subprocess.run(["dumpe2fs", "-h", str(img)], capture_output=True, text=True).stdout

    def empty_run(self, img):
        """A read-write mount and its unmount, nothing else (the replay on the disk and the orphans happen at the mount)."""
        WRITE_WORK.mkdir(parents=True, exist_ok=True)
        empty, pool = WRITE_WORK / "empty.ops", WRITE_WORK / "pool.bin"
        empty.write_text("")
        if not pool.exists():
            pool.write_bytes(os.urandom(ext4ops.POOL_SIZE))
        return tool(img, "--rw", "ops", empty, pool)

    def fsck_clean(self, img):
        rc, problems = ext4ops.fsck(img)
        self.assertEqual((rc, problems), (0, []), f"e2fsck -fn: {problems}")

    def test_the_superblock_the_replay_will_leave_is_checked_first(self):
        """The review of 2026-12-08, F5 and F10: a journal (debugfs's jbd2 writer) whose copy of block 0 holds a superblock of another shape (s_inodes_per_group
        doubled, its checksum right) is refused with the reason before anything is written; one whose copy only adds a bit Linux sets by itself while it has a
        volume mounted (dir_nlink, on a volume made without it) is replayed, the volume keeps the bit, e2fsck finds nothing."""
        WRITE_WORK.mkdir(parents=True, exist_ok=True)
        for case in ("shape", "dir_nlink"):
            with self.subTest(case=case):
                img = WRITE_WORK / f"jsb-{case}.img"
                subprocess.run(["mkfs.ext4", "-q", "-F", "-b", "4096"] + (["-O", "^dir_nlink"] if case == "dir_nlink" else []) + [str(img), "64M"],
                               check=True, capture_output=True)
                data = bytearray(img.read_bytes()[:4096])
                sb = data[1024:2048]
                if case == "shape":
                    sb[0x28:0x2C] = (2 * int.from_bytes(sb[0x28:0x2C], "little")).to_bytes(4, "little")
                else:
                    self.assertNotRegex(self.dumpe2fs(img), r"Filesystem features:.*dir_nlink")
                    sb[0x64:0x68] = (int.from_bytes(sb[0x64:0x68], "little") | 0x20).to_bytes(4, "little")
                sb[0x3FC:0x400] = crc32c(0xFFFFFFFF, sb[:0x3FC]).to_bytes(4, "little")
                data[1024:2048] = sb
                blk, cmd = WRITE_WORK / f"jsb-{case}.bin", WRITE_WORK / f"jsb-{case}.cmd"
                blk.write_bytes(bytes(data))
                cmd.write_text(f"jo -c -v 3\njw -b 0 {blk}\njc\n")
                r = subprocess.run(["debugfs", "-w", "-f", str(cmd), str(img)], capture_output=True, text=True)
                if "needs_recovery" not in self.dumpe2fs(img):
                    subprocess.run(["debugfs", "-w", "-R", "feature needs_recovery", str(img)], check=True, capture_output=True)
                self.assertRegex(self.dumpe2fs(img), r"Journal start:\s+[1-9]", r.stdout + r.stderr)
                before = img.read_bytes()
                rc, out, err = self.empty_run(img)
                if case == "shape":
                    self.assertEqual(rc, 3, out.decode() + err)
                    self.assertIn("its journal holds a superblock of another shape (its byte 0x28 differs)", out.decode())
                    self.assertEqual(img.read_bytes(), before, "a refused mount wrote the volume")
                else:
                    self.assertEqual(rc, 0, out.decode() + err)
                    h = self.dumpe2fs(img)
                    self.assertRegex(h, r"Filesystem features:.*dir_nlink")
                    self.assertRegex(h, r"Journal start:\s+0\n")
                    self.fsck_clean(img)

    def test_randomized_on_journaled_volumes(self):
        """mkfs.ext4's own features on 4 KiB blocks (has_journal and metadata_csum: the journal gets checksums v3 and 64-bit tags, as Linux sets them) and 1 KiB blocks
        without metadata_csum (a journal without checksums): every answer Linux's, and after every round of 500 (each ends with the unmount) e2fsck -fn says nothing and
        debugfs reads the model back; the journal is empty and needs_recovery cleared after the unmount."""
        n = ext4ops.randomized(TOOL, WRITE_WORK / "jr4k", steps=1500, seed=51, block=4096, mkfs=("-t", "ext4"), size_mb=128, round_len=500, log=self.log)
        self.assertGreaterEqual(n, 1500)
        h = self.dumpe2fs(WRITE_WORK / "jr4k" / "rnd.img")
        self.assertRegex(h, r"Journal features:.*journal_64bit.*journal_checksum_v3")
        self.assertRegex(h, r"Journal start:\s+0\n")
        self.assertNotIn("needs_recovery", re.search(r"Filesystem features:(.*)", h).group(1))
        self.assertRegex(h, r"Filesystem state:\s+clean\n")
        n = ext4ops.randomized(TOOL, WRITE_WORK / "jr1k", steps=1000, seed=52, block=1024, mkfs=("-t", "ext4", "-O", "^metadata_csum"), size_mb=64, round_len=500,
                               log=self.log)
        self.assertGreaterEqual(n, 1000)
        self.assertNotIn("checksum", re.search(r"Journal features:(.*)", self.dumpe2fs(WRITE_WORK / "jr1k" / "rnd.img")).group(1))

    def test_a_crash_at_any_write_replays_to_a_committed_state(self):
        """The power cut at 40 random device writes of a run of 400 operations (4 KiB blocks, checksums) and at 30 of a run of 300 (1 KiB, no checksums): after each,
        e2fsck's own replay (`e2fsck -y -E journal_only`: the journal and the orphan list, no repair) and this driver's (a read-write mount) each leave a volume that
        e2fsck -fn calls clean as it is, and whose names, kinds, modes, owners, sizes and link counts are the model's at the last commit before the cut (or at the
        commit the cut fell into). Without a journal (Write.test_a_crash_at_any_write) a cut costs an e2fsck -fy."""
        total, replayed = ext4ops.journal_cuts(TOOL, WRITE_WORK / "jc4k", ops_n=400, cuts=40, seed=53, block=4096, mkfs=("-t", "ext4"), size_mb=128, log=self.log)
        self.assertGreater(replayed, 0, "some cuts must leave a committed transaction for the replay")
        total, replayed = ext4ops.journal_cuts(TOOL, WRITE_WORK / "jc1k", ops_n=300, cuts=30, seed=54, block=1024, mkfs=("-t", "ext4", "-O", "^metadata_csum"),
                                               size_mb=64, log=self.log)
        self.assertGreater(replayed, 0)

    def test_a_journal_that_e2fsprogs_wrote_is_replayed_on_the_disk(self):
        """Transactions written by debugfs's journal writer (e2fsprogs' own jbd2 code: an escaped block, a revoked one, an uncommitted transaction; no checksums,
        checksums v2 and v3): the read-write mount writes the committed copies to their places and empties the journal, and the volume is then exactly what e2fsck's
        recovery makes of it; e2fsck -fn finds nothing, needs_recovery is gone after the unmount."""
        for csum in ("none", "v2", "v3"):
            with self.subTest(checksums=csum):
                img, ref, base, bs, h = Journal.journaled(self, "fz_ext4_1k", csum, "w" + csum)
                rc, out, err = self.empty_run(img)
                self.assertEqual(rc, 0, out.decode() + err)
                self.assertEqual(parse_walk(tool(img, "walk")[1]), parse_walk(tool(ref, "walk")[1]), "the replay on the disk differs from e2fsck's recovery")
                self.fsck_clean(img)
                h = self.dumpe2fs(img)
                self.assertRegex(h, r"Journal start:\s+0\n")
                self.assertNotIn("needs_recovery", re.search(r"Filesystem features:(.*)", h).group(1))
                rc, out, err = tool(img, "cat", "/hello.txt")
                self.assertTrue(out.startswith(JBD_MAGIC + b" hello from the journal"), "the escaped copy got its magic number back")

    def test_an_open_file_without_a_name_survives_a_crash(self):
        """The orphan list: a file written, opened, unlinked, written again and the volume synced, then the power goes with the file still open. The superblock names it
        as the first orphan; e2fsck's replay frees it ("Clearing orphaned inode"), and so does this driver's next read-write mount; either way e2fsck -fn finds nothing
        and every block and inode is back."""
        WRITE_WORK.mkdir(parents=True, exist_ok=True)
        img = WRITE_WORK / "orphan.img"
        subprocess.run(["mkfs.ext4", "-q", "-F", "-b", "4096", str(img), "64M"], check=True, capture_output=True)
        def counts(im):
            return dict(kv.split("=") for kv in tool(im, "statfs")[1].decode().split())

        free0 = counts(img)
        got = Write.run_ops(self, img, [("create", "/keep", "644"), ("create", "/o", "644"), ("write", "/o", 0, 1000000, 0), ("open", 1, "/o"), ("unlink", "/o"),
                                         ("writeh", 1, 1000000, 300000, 7), ("sync",), ("crash",)])
        self.assertEqual(got[:7], [0, 0, 1000000, 0, 0, 300000, 0])
        h = self.dumpe2fs(img)
        self.assertRegex(h, r"Journal start:\s+[1-9]\d*\n", "the sync's commit is in the log (lazy checkpointing: the superblock that names the orphan is there too)")
        self.assertIn("needs_recovery", re.search(r"Filesystem features:(.*)", h).group(1))
        a, b = WRITE_WORK / "orphan-linux.img", WRITE_WORK / "orphan-ours.img"
        shutil.copyfile(img, a)
        shutil.copyfile(img, b)
        r = subprocess.run(["e2fsck", "-y", "-E", "journal_only", str(a)], capture_output=True, text=True)
        self.assertLess(r.returncode, 4, r.stdout + r.stderr)
        self.assertIn("Clearing orphaned inode", r.stdout + r.stderr)
        rc, out, err = self.empty_run(b)
        self.assertEqual(rc, 0, out.decode() + err)
        self.assertIn("orphan list", err)
        self.assertIn("1 inode freed", err)
        for im in (a, b):
            self.fsck_clean(im)
            self.assertNotIn("First orphan inode", self.dumpe2fs(im))
            c = counts(im)
            self.assertEqual((int(c["bfree"]), int(c["ffree"])), (int(free0["bfree"]), int(free0["ffree"]) - 1),
                             "the orphan's blocks and inode are back: only /keep's inode is in use")
            self.assertIn("Inode:", debugfs_batch(im, ["stat /keep"])["stat /keep"])

    def test_a_copy_that_starts_with_the_journals_magic_is_escaped(self):
        """A metadata block whose first four bytes are the journal's magic number is stored escaped (zeros there, the escape flag in its tag, the checksum over the
        stored copy) and must come back whole from either replay. No ordinary metadata block of a volume this size starts so (a directory block would name an inode
        above 2.5 billion, an inode table an invalid file type), but a bitmap can: here the inode bitmap of a group is made to begin with C0 3B 39 98 (a directory and
        31 files fill the first 32 inodes of an empty group, 14 files move to the root, the rest and the directory are removed), that transaction is committed, and the
        power is cut at every device write from the commit to the end of the unmount (whose checkpoint writes the log's blocks to their places). After each cut,
        e2fsck's replay and this driver's leave a volume that e2fsck -fn calls clean, with the bitmap as before the commit (all 32 in use) or beginning with the magic,
        both replays alike; some cuts are of the second kind."""
        WRITE_WORK.mkdir(parents=True, exist_ok=True)
        base, img, a, b = (WRITE_WORK / f"escape-{n}.img" for n in ("base", "run", "linux", "ours"))
        subprocess.run(["mkfs.ext4", "-q", "-F", "-b", "1024", str(base), "64M"], check=True, capture_output=True)
        pool = WRITE_WORK / "pool.bin"
        if not pool.exists():
            pool.write_bytes(os.urandom(ext4ops.POOL_SIZE))
        keep = (6, 7, 8, 9, 11, 12, 13, 16, 19, 20, 21, 27, 28, 31)               # the bits of C0 3B 39 98, each byte's lowest bit first
        assert sum(1 << k for k in keep).to_bytes(4, "little") == JBD_MAGIC
        first = [("mkdir", "/d", "755")] + [("create", f"/d/f{i:02d}", "644") for i in range(1, 32)] + [("sync",)]
        second = ([("rename", f"/d/f{i:02d}", f"/f{i:02d}") for i in keep] + [("unlink", f"/d/f{i:02d}") for i in range(1, 32) if i not in keep] +
                  [("rmdir", "/d"), ("sync",)])
        shutil.copyfile(base, img)
        self.assertEqual(Write.run_ops(self, img, first), [0] * len(first))
        ipg = int(re.search(r"Inodes per group:\s+(\d+)", self.dumpe2fs(img)).group(1))
        inos = {p: r["ino"] for p, r in parse_walk(tool(img, "walk")[1]).items() if p.startswith("/d")}
        g = (inos["/d"] - 1) // ipg
        self.assertEqual({p: i - g * ipg - 1 for p, i in inos.items()}, {"/d": 0, **{f"/d/f{i:02d}": i for i in range(1, 32)}},
                         "the construction expects the directory first in an empty group and its files right behind it (alloc_inode)")
        groups = re.split(r"(?m)^Group (\d+):", subprocess.run(["dumpe2fs", str(img)], capture_output=True, text=True).stdout)
        bm = next(int(re.search(r"Inode bitmap at (\d+)", groups[i + 1]).group(1)) for i in range(1, len(groups), 2) if int(groups[i]) == g)

        def head(im):
            with open(im, "rb") as f:
                f.seek(bm * 1024)
                return f.read(4)

        self.assertEqual(head(img), b"\xff" * 4)
        sp = WRITE_WORK / "escape.ops"
        sp.write_text("".join("\t".join(map(str, l)) + "\n" for l in first + second), encoding="utf-8")
        env = dict(ENV, EXT4TOOL_TRACE="1")
        shutil.copyfile(base, img)
        r = subprocess.run([str(TOOL), str(img), "--rw", "ops", str(sp), str(pool)], capture_output=True, text=True, errors="replace", env=env)
        self.assertEqual(r.returncode, 0, r.stderr[-2000:])
        trace = {int(t[1]): tuple(map(int, t[2:])) for t in (l.split() for l in r.stderr.splitlines()) if len(t) == 6 and t[0] == "trace" and t[1].isdigit()}
        end = next(tuple(map(int, t[2:])) for t in (l.split() for l in r.stderr.splitlines()) if len(t) == 6 and t[:2] == ["trace", "end"])
        w0, w1, k0, k1 = trace[len(first) + len(second)]
        self.assertEqual(k1, k0 + 1, "the last sync commits once")
        self.assertEqual(head(img), JBD_MAGIC, "the bitmap begins with the journal's magic after the run")
        self.fsck_clean(img)
        kinds = {}
        for c in range(w0 + 1, end[1] + 1):
            shutil.copyfile(base, img)
            r = subprocess.run([str(TOOL), str(img), "--rw", "--cut", str(c), "ops", str(sp), str(pool)], capture_output=True, text=True, errors="replace", env=env)
            self.assertIn(f"cut at write {c}", r.stdout, r.stderr[-2000:])
            shutil.copyfile(img, a)
            shutil.copyfile(img, b)
            fy = subprocess.run(["e2fsck", "-y", "-E", "journal_only", str(a)], capture_output=True, text=True)
            self.assertLess(fy.returncode, 4, f"cut at write {c}: {fy.stdout}{fy.stderr}")
            self.assertNotRegex(fy.stdout + fy.stderr, r"(?i)checksum|corrupt|abort", f"cut at write {c}: e2fsck's replay")
            rc, out, err = self.empty_run(b)
            self.assertEqual(rc, 0, f"cut at write {c}: {out.decode()}{err}")
            for im in (a, b):
                self.fsck_clean(im)
            self.assertEqual(head(a), head(b), f"cut at write {c}: the two replays differ")
            self.assertIn(head(a), (b"\xff" * 4, JBD_MAGIC), f"cut at write {c}")
            kinds[c] = head(a) == JBD_MAGIC
        self.log(f"  the escaped bitmap: {len(kinds)} cuts in the writes {w0 + 1}..{end[1]} (the commit, then the unmount), {sum(kinds.values())} replayed it")
        self.assertTrue(any(kinds.values()) and not all(kinds.values()), kinds)

    def traced(self, img, lines, env=None, cut=None):
        """The tool's ops on img with EXT4TOOL_TRACE: (each op's answer, {line: (writes before, after, commits before, after)}, the same for the unmount, the run's
        totals: device_writes, device_flushes, commits, checkpoints)."""
        WRITE_WORK.mkdir(parents=True, exist_ok=True)
        sp = WRITE_WORK / "traced.ops"
        sp.write_text("".join("\t".join(map(str, l)) + "\n" for l in lines), encoding="utf-8")
        pool = WRITE_WORK / "pool.bin"
        if not pool.exists():
            pool.write_bytes(os.urandom(ext4ops.POOL_SIZE))
        argv = [str(TOOL), str(img), "--rw"] + (["--cut", str(cut)] if cut else []) + ["ops", str(sp), str(pool)]
        r = subprocess.run(argv, capture_output=True, text=True, errors="replace", env=dict(ENV, EXT4TOOL_TRACE="1", **(env or {})))
        if cut:
            self.assertIn(f"cut at write {cut}", r.stdout, r.stderr[-2000:])
        else:
            self.assertEqual(r.returncode, 0, r.stdout[-1000:] + r.stderr[-2000:])
        answers = [int(l.split()[1]) for l in r.stdout.splitlines() if len(l.split()) == 2 and l.split()[0].isdigit()]
        trace, end = {}, None
        for t in (l.split() for l in r.stderr.splitlines()):
            if len(t) == 6 and t[0] == "trace" and t[1].isdigit():
                trace[int(t[1])] = tuple(map(int, t[2:]))
            elif len(t) == 6 and t[:2] == ["trace", "end"]:
                end = tuple(map(int, t[2:]))
        totals = {k: int(n) for k, n in re.findall(r"(device_writes|device_flushes|commits|checkpoints)=(\d+)", r.stderr)}
        return answers, trace, end, totals

    def replays(self, img, tag):
        """Both replays of a cut image (e2fsck -y -E journal_only, this driver's read-write mount): the two images, each clean for e2fsck -fn."""
        a, b = WRITE_WORK / f"{tag}-linux.img", WRITE_WORK / f"{tag}-ours.img"
        shutil.copyfile(img, a)
        shutil.copyfile(img, b)
        fy = subprocess.run(["e2fsck", "-y", "-E", "journal_only", str(a)], capture_output=True, text=True)
        self.assertLess(fy.returncode, 4, f"{tag}: {fy.stdout}{fy.stderr}")
        rc, out, err = self.empty_run(b)
        self.assertEqual(rc, 0, f"{tag}: {out.decode()}{err}")
        for im in (a, b):
            self.fsck_clean(im)
        return a, b

    def test_fsync_writes_the_log_and_only_for_a_file_that_changed(self):
        """Lazy checkpointing and fsync of one file (docs/EXT4.md, "Lazy checkpointing"): forty rounds of a 4 KiB write and an fsync of one file are forty commits of
        two flushes each, written into the log only (the one checkpoint is the unmount's); the file reads back and e2fsck -fn is clean. An fsync of a file whose
        changes are committed already commits and writes nothing; fdatasync after a change of the times only commits nothing, fsync then does."""
        img = WRITE_WORK / "fsync.img"
        WRITE_WORK.mkdir(parents=True, exist_ok=True)
        subprocess.run(["mkfs.ext4", "-q", "-F", "-b", "4096", str(img), "64M"], check=True, capture_output=True)
        lines = [("create", "/a", "644"), ("open", 1, "/a")]
        for i in range(40):
            lines += [("writeh", 1, i * 4096, 4096, i * 4096), ("fsync", 1)]
        again = len(lines) + 1
        lines += [("fsync", 1), ("fsync", 1), ("utime", "/a", 1000, 2000), ("fdatasync", 1), ("fsync", 1), ("close", 1)]
        fresh = len(lines) + 3                                  # a file written and closed, then opened again only to be fsynced (no record of its own)
        lines += [("create", "/b", "644"), ("write", "/b", 0, 5000, 7), ("fsyncp", "/b"), ("fsyncp", "/b")]
        answers, trace, end, tot = self.traced(img, lines)
        self.assertTrue(all(a >= 0 for a in answers), answers)
        rounds = [n for n, l in enumerate(lines, 1) if l[0] == "fsync" and n < again]
        self.assertEqual([trace[n][3] - trace[n][2] for n in rounds], [1] * 40, "each fsync of a changed file commits once")
        self.assertEqual([(trace[n][1] - trace[n][0], trace[n][3] - trace[n][2]) for n in (again, again + 1)], [(0, 0), (0, 0)],
                         "an fsync with nothing new writes and commits nothing")
        self.assertEqual(trace[again + 3][3] - trace[again + 3][2], 0, "fdatasync after a change of the times only commits nothing")
        self.assertEqual(trace[again + 4][3] - trace[again + 4][2], 1, "fsync after it does")
        self.assertEqual([trace[n][3] - trace[n][2] for n in (fresh, fresh + 1)], [1, 0], "a file opened again only for the fsync: its changes are committed once")
        self.assertEqual(tot["checkpoints"], 1, f"the unmount's checkpoint is the only one: {tot}")
        self.assertLessEqual(tot["device_flushes"], 2 * tot["commits"] + 6, f"two flushes a commit: {tot}")
        self.log(f"  forty write+fsync rounds: {tot}")
        self.fsck_clean(img)
        rc, out, err = tool(img, "cat", "/a")
        self.assertEqual(out, (WRITE_WORK / "pool.bin").read_bytes()[:40 * 4096], "the file reads back")

    def test_a_freed_block_the_log_holds_is_not_handed_out_before_the_checkpoint(self):
        """A directory's blocks are committed (copies in the log), the directory is emptied and removed (its blocks free on the disk, the copies still in the log),
        then a file is written on the one-group volume, where the allocator looks first at exactly those blocks. The power goes before the checkpoint: both replays
        write the log's copies, the directory's old blocks among them, to their places. The file's blocks are not those (busy until the checkpoint), so it reads back
        whole; with that rule switched off (EXT4TOOL_NOCBUSY, host only) the file takes them and the replay writes directory blocks over its data."""
        WRITE_WORK.mkdir(parents=True, exist_ok=True)
        base, img = WRITE_WORK / "cbusy-base.img", WRITE_WORK / "cbusy.img"
        subprocess.run(["mkfs.ext4", "-q", "-F", "-b", "1024", str(base), "8M"], check=True, capture_output=True)
        self.assertIn("Block count:              8192", self.dumpe2fs(base))
        names = [f"/d/{'n' * 40}{i:03d}" for i in range(120)]
        first = [("mkdir", "/d", "755")] + [("create", n, "644") for n in names] + [("sync",)]
        lines = first + [("unlink", n) for n in names] + [("rmdir", "/d"), ("sync",), ("create", "/f", "644"), ("write", "/f", 0, 65536, 12345), ("sync",)]
        shutil.copyfile(base, img)
        self.traced(img, first)
        dblocks = set(map(int, debugfs_batch(img, ["blocks /d"])["blocks /d"].split()))
        self.assertGreater(len(dblocks), 4, "the directory spans several blocks")
        want = (WRITE_WORK / "pool.bin").read_bytes()[12345:12345 + 65536]
        seen = {}
        for label, env in (("rule", None), ("no rule", {"EXT4TOOL_NOCBUSY": "1"})):
            shutil.copyfile(base, img)
            answers, trace, end, tot = self.traced(img, lines, env=env)
            self.assertTrue(all(a >= 0 for a in answers), answers)
            fblocks = set(map(int, debugfs_batch(img, ["blocks /f"])["blocks /f"].split()))
            shutil.copyfile(base, img)
            self.traced(img, lines, env=env, cut=end[0] + 1)          # the power goes as the unmount begins: the log holds everything
            a, b = self.replays(img, "cbusy")
            got = [tool(im, "cat", "/f")[1] for im in (a, b)]
            seen[label] = (len(fblocks & dblocks), [g == want for g in got])
        self.log(f"  a freed directory's blocks and a new file: {seen}")
        self.assertEqual(seen["rule"], (0, [True, True]), "with the rule the file keeps out of the directory's old blocks and survives the replay")
        self.assertGreater(seen["no rule"][0], 0, "(the test's own check: without the rule the file takes the directory's old blocks)")
        self.assertEqual(seen["no rule"][1], [False, False], "(... and the replay writes the directory over its data)")

    def test_a_crash_while_single_files_are_fsynced(self):
        """dpkg's pattern (ext4ops.with_fsyncs): files written and then fsynced one at a time, while other files' writes wait (a write leaves its inode in memory,
        its blocks allocated in the running transaction already). Every fsync's commit must hold whole operations: the power cut at 40 random writes of a run of
        400 operations, each cut replayed by e2fsck and by this driver into a committed state of the model, e2fsck -fn clean. (The first per-file fsync committed
        without the other files' inodes: blocks that nothing owned, found by the stop point in phase 4's power cut.)"""
        total, replayed = ext4ops.journal_cuts(TOOL, WRITE_WORK / "jfsync", ops_n=400, cuts=40, seed=58, block=4096, mkfs=("-t", "ext4"), size_mb=128,
                                               log=self.log, fsyncs=True)
        self.assertGreater(replayed, 0)

    def test_crash_cuts_across_checkpoints_of_a_full_log(self):
        """The log taken as 160 blocks (EXT4TOOL_JCAP), so that it fills every few commits and the commit that does not fit checkpoints the others first: a run
        of 300 operations cut at 40 random writes, each cut replayed by e2fsck and by this driver into a committed state of the model (cuts inside a transaction
        larger than the log are repaired by e2fsck -fy, what a crash costs without a journal)."""
        os.environ["EXT4TOOL_JCAP"] = "160"
        try:
            total, replayed, repaired = ext4ops.journal_cuts(TOOL, WRITE_WORK / "jfull", ops_n=300, cuts=40, seed=57, block=4096, mkfs=("-t", "ext4"), size_mb=64,
                                                             log=self.log, fallback=True)
            self.assertGreater(replayed, 0)
        finally:
            del os.environ["EXT4TOOL_JCAP"]

    def test_a_transaction_bigger_than_the_journal(self):
        """A transaction that does not fit the journal is written without it, between a "not clean" and a "clean" state on the disk (EXT4TOOL_JCAP=4: the journal taken as
        four blocks long, so most commits are too big; the smallest journal mkfs makes is 1024 blocks, and no other test meets this): every unmount leaves a volume e2fsck -fn
        calls clean, a cut inside such a write is refused read-write and repaired by e2fsck -fy (what a crash costs without a journal), every other cut replays to a
        committed state of the model."""
        os.environ["EXT4TOOL_JCAP"] = "4"
        try:
            n = ext4ops.randomized(TOOL, WRITE_WORK / "jbig", steps=600, seed=55, block=4096, mkfs=("-t", "ext4"), size_mb=64, round_len=300, log=self.log)
            self.assertGreaterEqual(n, 600)
            total, replayed, repaired = ext4ops.journal_cuts(TOOL, WRITE_WORK / "jbigcut", ops_n=200, cuts=24, seed=56, block=4096, mkfs=("-t", "ext4"), size_mb=64,
                                                             log=self.log, fallback=True)
            self.assertGreater(repaired, 0, "some cuts must fall inside a write without the journal")
        finally:
            del os.environ["EXT4TOOL_JCAP"]

    def test_journals_it_does_not_write_are_refused(self):
        """Read-write is refused, with the reason, for a journal with version 1's checksums, asynchronous commits, fast commits, an unknown feature, a recorded error,
        a version-1 superblock, transactions on a volume that does not say it needs recovery, and a volume that needs recovery opened with --noreplay (noload): the
        writer does not start and the image is unchanged."""
        WRITE_WORK.mkdir(parents=True, exist_ok=True)
        base = WRITE_WORK / "jrefuse.img"
        subprocess.run(["mkfs.ext4", "-q", "-F", "-b", "4096", str(base), "32M"], check=True, capture_output=True)
        r = subprocess.run(["debugfs", "-R", "bmap <8> 0", str(base)], capture_output=True, text=True)
        jsb = int(r.stdout.split()[-1]) * 4096
        for name, off, fn, why in (("v1sum", 0x24, lambda x: x | 1, "checksums of version 1"), ("async", 0x28, lambda x: x | 0x4, "asynchronous commits"),
                                   ("fast", 0x28, lambda x: x | 0x20, "fast commits"), ("unknown", 0x28, lambda x: x | 0x100, "features this driver does not know"),
                                   ("errno", 0x20, lambda x: 5, "recorded an error"), ("v1sb", 0x4, lambda x: 3, "version-1 superblock"),
                                   ("start", 0x1C, lambda x: 1, "does not say it needs recovery")):
            with self.subTest(case=name):
                img = WRITE_WORK / f"jrefuse-{name}.img"
                shutil.copyfile(base, img)
                with open(img, "r+b") as f:
                    f.seek(jsb + off)
                    x = struct.unpack(">I", f.read(4))[0]
                    f.seek(jsb + off)
                    f.write(struct.pack(">I", fn(x)))
                sha = hashlib.sha256(img.read_bytes()).hexdigest()
                rc, out, err = tool(img, "--rw", "rwcheck")
                self.assertRegex(out.decode(), r"rw=-30 why=.*" + why)
                rc, out, err = tool(img, "--rw", "ops", "/dev/null")
                self.assertEqual(rc, 3, "the writer must not start")
                self.assertEqual(hashlib.sha256(img.read_bytes()).hexdigest(), sha)
        img, ref, b2, bs, h = Journal.journaled(self, "fz_ext4_1k", "v3", "noload")
        rc, out, err = tool(img, "--noreplay", "--rw", "rwcheck")
        self.assertRegex(out.decode(), r"rw=-30 why=.*needs replaying first")


class Source(unittest.TestCase):
    def test_the_reader_has_no_way_to_write(self):
        """Writing is ext4_write.c's alone: the reader (ext4_core.c) mentions no function that writes to a device or a file, and calls the writer only for a block that the
        writer itself marked dirty and for the close of an inode the writer changed or emptied; the glue writes only through the callbacks a read-write mount gives the
        parser."""
        banned = [r"\bblk_write\b", r"\bblk_flush\b", r"\bblk_write_as\b", r"\bfwrite\b", r"->write\b", r"\bpwrite\b", r"\bdev_write\b"]
        p = ROOT / "kernel" / "fs" / "ext4_core.c"
        text = re.sub(r"/\*.*?\*/", "", p.read_text(), flags=re.S)
        for pat in banned:
            self.assertIsNone(re.search(pat, text), f"ext4_core.c: {pat}")
        calls = set(re.findall(r"\b(e4_slot_writeback|e4_inode_release|ext4_inode_flush)\s*\(", text))
        self.assertEqual(calls, {"e4_slot_writeback", "e4_inode_release", "ext4_inode_flush"})
        # the journal's tables (ext4_journal.c): a block of the running transaction comes back into a slot, a committed copy the log holds is read before the disk
        # (lazy checkpointing), and the journal is closed with the volume; none of them writes
        self.assertEqual(set(re.findall(r"\b(e4j_\w+)\s*\(", text)), {"e4j_take", "e4j_committed", "e4j_close"})
        for line in text.splitlines():
            if "e4j_take(" in line:
                self.assertIn("blk", line)
        for line in text.splitlines():
            if "e4_slot_writeback(" in line:
                self.assertIn("s->dirty", line)
            if "e4_inode_release(" in line or "ext4_inode_flush(" in line:
                self.assertTrue("f->doomed" in line or "f->idirty" in line, line)
        glue = re.sub(r"/\*.*?\*/", "", (ROOT / "kernel" / "fs" / "ext4.c").read_text(), flags=re.S)
        self.assertEqual(len(re.findall(r"\bblk_write\b", glue)), 2, "the glue writes in ext4_blk_wr only")
        self.assertRegex(glue, r"if \(o\.rw\) \{[^}]*ed\.write = ext4_blk_wr;", "only a read-write mount gets the write callback")


if __name__ == "__main__":
    unittest.main()
