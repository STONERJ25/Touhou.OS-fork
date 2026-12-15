#!/usr/bin/env python3
"""Randomized operation sequences for the ext4 writer (kernel/fs/ext4_write.c, docs/EXT4.md "Writing"), run on Linux (WSL's Ubuntu on Windows).

The same sequence of operations is applied twice: to a directory of the Linux file system (the model: Linux decides every answer, errno included) and, through
`ext4tool IMAGE --rw ops SCRIPT POOL` (tests/host/ext4tool.c, the very parser and writer of the kernel built for the host under AddressSanitizer), to an ext4 image that
mkfs.ext4 made. After every round:

  * every operation must have given the answer Linux gave (0, a byte count, or the same errno);
  * `e2fsck -fn` (e2fsprogs, a reference implementation) must find nothing wrong with the image;
  * what `debugfs` reads must equal the model: `rdump` of the whole tree (names, types, contents, link targets) and `ls -l` / `stat` of every inode (mode, owner,
    size, link count, which names share an inode).

Modes and owners are kept beside the model (keyed by its inode numbers, so that hard links share them) instead of being set on it: the model belongs to an ordinary user,
who could not chown, and a directory of mode 000 would lock the model out of its own tree. Nothing of e2fsprogs' source was read; its programs are the oracle.

Also here: scripted rounds (bigdir_rounds: a directory grown into a hash tree of two or three levels; fragment_rounds: an extent tree of depth 2 filled and cut
back) and crash_cuts (the device's write stream cut at random writes: "clean" must pass e2fsck -fn as it is, "not clean" must be repaired by e2fsck -fy).

  python3 tests/host/ext4ops.py TOOL WORKDIR [--steps N] [--seed S] [--block 4096] [--mkfs "-O ^has_journal"] [--round 500] [--size MB]
  python3 tests/host/ext4ops.py TOOL WORKDIR --bigdir N [--namelen A,B] | --fragment N | --cuts N [--steps N]
  python3 tests/host/ext4ops.py - WORKDIR --guest-prepare IMGDIR [--steps N] [--seed S] | --guest-check IMGDIR     (a guest in between: tests/case_ext4.py)

The guest's road (ext4_write_randomized_through_system_calls in tests/case_ext4.py): the same kind of sequence done by ext4ops_run.c, a static Linux program, in a
running TouhouOS through the system calls (the Linux personality, the VFS, the driver's glue, then the writer) on a volume mounted -o rw.
"""
import os
import pickle
import random
import re
import shutil
import stat
import subprocess
import sys
import tempfile
from pathlib import Path

POOL_SIZE = 4 << 20
EPOCH = 1767225600                                      # the tool's clock: the operation's line number after this

ALPHABET = "abcdefghijklmnopqrstuvwxyz0123456789-_.,+=@~ ABCDEFGHIJKLMNOPQRSTUVWXYZéüßフ€"


class Model:
    """The Linux side: a real directory, plus modes and owners by inode number."""

    def __init__(self, root):
        self.root = Path(root)
        self.meta = {}                                  # st_ino -> [mode, uid, gid]
        self.dirs = {"/"}                               # what exists, by image path (kept up to date by every successful operation)
        self.files = set()
        self.links = set()
        self.fds = {}                                   # handle -> fd

    def p(self, path):
        return str(self.root) + path

    def ino(self, path):
        return os.lstat(self.p(path)).st_ino

    def kind(self, path):
        if path in self.dirs:
            return "d"
        if path in self.files:
            return "f"
        if path in self.links:
            return "l"
        return None

    def _move(self, src, dst):
        """The sets after a successful rename of src to dst (dst, if it existed, is gone)."""
        for s in (self.files, self.links):
            s.discard(dst)
        if dst in self.dirs:
            self.dirs.discard(dst)
        k = self.kind(src)
        if k == "d":
            moved = [d for d in self.dirs if d == src or d.startswith(src + "/")]
            for d in moved:
                self.dirs.discard(d)
                self.dirs.add(dst + d[len(src):])
            for s in (self.files, self.links):
                inside = [x for x in s if x.startswith(src + "/")]
                for x in inside:
                    s.discard(x)
                    s.add(dst + x[len(src):])
        else:
            for s in (self.files, self.links):
                if src in s:
                    s.discard(src)
                    s.add(dst)

    def apply(self, op, a, pool):
        """Runs one operation on the model; returns what the tool must answer (0, a count, or -errno)."""
        try:
            if op == "create":
                fd = os.open(self.p(a[0]), os.O_CREAT | os.O_EXCL | os.O_WRONLY, 0o644)
                os.close(fd)
                self.meta[self.ino(a[0])] = [int(a[1], 8) & 0o7777, 0, 0]
                self.files.add(a[0])
                return 0
            if op == "mkdir":
                os.mkdir(self.p(a[0]), 0o755)
                self.meta[self.ino(a[0])] = [int(a[1], 8) & 0o7777, 0, 0]
                self.dirs.add(a[0])
                return 0
            if op == "symlink":
                os.symlink(a[0], self.p(a[1]))
                self.meta[self.ino(a[1])] = [0o777, 0, 0]
                self.links.add(a[1])
                return 0
            if op == "link":
                os.link(self.p(a[0]), self.p(a[1]), follow_symlinks=False)
                (self.links if a[0] in self.links else self.files).add(a[1])
                return 0
            if op == "unlink":
                os.unlink(self.p(a[0]))
                self.files.discard(a[0])
                self.links.discard(a[0])
                return 0
            if op == "rmdir":
                os.rmdir(self.p(a[0]))
                self.dirs.discard(a[0])
                return 0
            if op == "rename":
                os.rename(self.p(a[0]), self.p(a[1]))
                if a[0] != a[1]:
                    self._move(a[0], a[1])
                return 0
            if op in ("write", "writeh"):
                off, n, po = int(a[1]), int(a[2]), int(a[3])
                if op == "write":
                    fd = os.open(self.p(a[0]), os.O_WRONLY)
                    try:
                        return os.pwrite(fd, pool[po:po + n], off)
                    finally:
                        os.close(fd)
                if int(a[0]) not in self.fds:
                    return -9                               # EBADF: the open before it failed
                return os.pwrite(self.fds[int(a[0])], pool[po:po + n], off)
            if op == "truncate":
                os.truncate(self.p(a[0]), int(a[1]))
                return 0
            if op == "chmod":
                os.lstat(self.p(a[0]))
                self.meta[self.ino(a[0])][0] = int(a[1], 8) & 0o7777
                return 0
            if op == "chown":
                os.lstat(self.p(a[0]))
                self.meta[self.ino(a[0])][1:3] = [int(a[1]), int(a[2])]
                return 0
            if op == "utime":
                os.utime(self.p(a[0]), (int(a[1]), int(a[2])))
                return 0
            if op == "open":
                self.fds[int(a[0])] = os.open(self.p(a[1]), os.O_RDWR)
                return 0
            if op == "close":
                if int(a[0]) not in self.fds:
                    return -9
                os.close(self.fds.pop(int(a[0])))
                return 0
            if op in ("sync", "remount"):
                return 0
            if op == "fsyncp":                                  # (fsync of one file: no change; a path that is not there is ENOENT, as the tool's open says)
                return 0 if os.path.lexists(self.p(a[0])) else -2
        except OSError as e:
            return -e.errno
        raise ValueError(op)


class Gen:
    """Random operations over what the model holds: mostly ones that work, and the usual mistakes (a name that exists, a directory that is not empty, a directory
    moved below itself ...), in a few small directories and a big one."""

    def __init__(self, rnd, model, big_dir="/big", long_names=True, max_path=None):
        self.r = rnd
        self.m = model
        self.big = big_dir
        self.long = long_names
        self.handle = 0
        self.max_path = max_path        # a guest run: no operation names a path longer than this (bytes; guest_max_path); None: any

    def fits(self, p):
        return self.max_path is None or len(p.encode()) <= self.max_path

    def name(self):
        r = self.r
        k = r.choice((1, 2, 3, 5, 8, 12, 20, 40) if not self.long or r.random() > 0.03 else (100, 200, 250))
        s = "".join(r.choice(ALPHABET) for _ in range(k))
        while len(s.encode()) > 255:
            s = s[:-1]
        if s[0] == " " or s in (".", ".."):                # (debugfs's listing cannot show a leading space)
            s = "x" + s[1:]
        return s

    def any_dir(self):
        return self.r.choice(sorted(self.m.dirs))

    def new_path(self, big_bias=0.0):
        d = self.big if (self.big in self.m.dirs and self.r.random() < big_bias) else self.any_dir()
        base = d if d != "/" else ""
        if self.r.random() < 0.15:                       # a name that may already be there (EEXIST, or a rename over it)
            existing = [p for p in self.any_existing_list() if p.rsplit("/", 1)[0] == base and self.fits(p)]
            if existing:
                return self.r.choice(existing)
        p = base + "/" + self.name()
        return p if self.fits(p) else "/" + self.name()

    def any_existing_list(self):
        return sorted(self.m.files | self.m.links | (self.m.dirs - {"/"}))

    def existing(self, kinds="fld"):
        pool = []
        if "f" in kinds:
            pool += sorted(self.m.files)
        if "l" in kinds:
            pool += sorted(self.m.links)
        if "d" in kinds:
            pool += sorted(self.m.dirs - {"/"})
        if self.max_path is not None:
            pool = [p for p in pool if self.fits(p)]
        return self.r.choice(pool) if pool else None

    def write_args(self, size_hint):
        r = self.r
        n = r.choice((1, 100, 4095, 4096, 5000, 30000, 70000, 200000)) if r.random() > 0.05 else r.randint(300000, 1 << 20)
        off = r.choice((0, size_hint, r.randint(0, size_hint + 1), r.randint(0, 3 << 20), r.randint(0, 64) * 4096))
        return off, n, r.randint(0, POOL_SIZE - n)

    def op(self):
        r, m = self.r, self.m
        x = r.random()
        if x < 0.20:
            return "create", [self.new_path(0.5), r.choice(("644", "600", "755", "4755", "0"))]
        if x < 0.27:
            return "mkdir", [self.new_path(0.1), r.choice(("755", "700", "1777", "2755"))]
        if x < 0.31:
            tl = r.choice((1, 10, 59, 60, 61, 100, 300, 500))
            return "symlink", [("../" + "t" * tl)[:tl] if tl > 1 else "t", self.new_path(0.2)]
        if x < 0.36:
            src = self.existing("fld")
            return ("link", [src, self.new_path(0.3)]) if src else ("sync", [])
        if x < 0.46:
            t = self.existing("fld")
            return ("unlink", [t]) if t else ("sync", [])
        if x < 0.50:
            t = self.existing("dfl")
            return ("rmdir", [t]) if t else ("sync", [])
        if x < 0.63:
            src = self.existing("fld")
            if not src:
                return "sync", []
            if r.random() < 0.3:                          # into a directory below (EINVAL for a directory moved below itself) or over something
                dst = self.new_path(0.2)
            else:
                dst = self.new_path(0.2)
            return "rename", [src, dst]
        if x < 0.83:
            t = self.existing("f")
            if not t:
                return "sync", []
            size = os.lstat(m.p(t)).st_size
            off, n, po = self.write_args(size)
            return "write", [t, str(off), str(n), str(po)]
        if x < 0.89:
            t = self.existing("f")
            if not t:
                return "sync", []
            size = os.lstat(m.p(t)).st_size
            return "truncate", [t, str(r.choice((0, size // 2, size + 1, size + 70000, r.randint(0, size + 1), r.randint(0, 4 << 20))))]
        if x < 0.92:
            t = self.existing("fd")
            return ("chmod", [t, r.choice(("600", "644", "755", "4711", "0", "1777"))]) if t else ("sync", [])
        if x < 0.94:
            t = self.existing("fd")
            return ("chown", [t, str(r.choice((0, 1000, 70000, 4000000))), str(r.choice((0, 100, 1000, 3000000)))]) if t else ("sync", [])
        if x < 0.96:
            t = self.existing("fd")
            return ("utime", [t, str(r.randint(0, 2_000_000_000)), str(r.randint(0, 2_000_000_000))]) if t else ("sync", [])
        if x < 0.985:
            return "sync", []
        return "remount", []

    def deep(self, pool):
        """For a guest run: a chain of directories as deep as max_path lets a path be (names of 246 bytes), and at its bottom a file made, written, linked,
        renamed and chmod'ed, a symbolic link, a directory that is not empty refused by rmdir and a name one byte too long refused by both kernels (ENAMETOOLONG
        for a name of 256 bytes, in the first directory of the chain); then all of it removed again, bottom up, so that the tree the host compares afterwards is
        the random walk's. A random
        walk seldom goes deeper than 800 bytes, and the paths of more than 1024 bytes are the ones TouhouOS could not take before PATH_MAX became 4096.
        Returns [(op, args, the model's answer)]."""
        ops, d, k = [], "", 0
        while self.max_path is not None and len((d + "/" + "x" * 246 + "/" + "f" * 40).encode()) <= self.max_path:
            d += "/" + f"deep{k:02d}" + "q" * 240
            ops.append(("mkdir", [d, "755"]))
            k += 1
        if not d:
            return []
        f, g, h = d + "/" + "f" * 40, d + "/" + "g" * 40, d + "/" + "h" * 40
        ops += [("create", [f, "644"]), ("write", [f, "0", "70000", "123"]), ("link", [f, h]), ("rename", [f, g]), ("chmod", [g, "600"]),
                ("symlink", ["../" + "t" * 40, d + "/" + "l" * 40]), ("rmdir", [d]), ("create", [d.split("/", 2)[1].join(("/", "/")) + "n" * 256, "644"]),
                ("unlink", [d + "/" + "l" * 40]), ("unlink", [g]), ("unlink", [h])]
        while d:
            ops.append(("rmdir", [d]))
            d = d.rsplit("/", 1)[0]
        return [(op, a, self.m.apply(op, a, pool)) for op, a in ops]

    def sequence(self, n, pool):
        """n operations, each applied to the model as soon as it is made (the next one is chosen from what is there then); now and then an open file whose name
        goes (it lives on until its close). Returns [(op, args, the model's answer)]."""
        out = []
        for _ in range(n):
            if self.r.random() < 0.01 and self.m.files:
                t = self.existing("f")
                h = str(self.handle % 60)
                self.handle += 1
                off, cnt, po = self.write_args(0)
                group = [("open", [h, t]), ("unlink", [t]), ("writeh", [h, str(off), str(min(cnt, 300000)), str(po)]), ("close", [h])]
            else:
                group = [self.op()]
            for op, a in group:
                out.append((op, a, self.m.apply(op, a, pool)))
        return out


def run(cmd, **kw):
    return subprocess.run(cmd, capture_output=True, text=True, errors="replace", **kw)


def debugfs(img, cmds):
    """One debugfs run: {command: output}."""
    with tempfile.NamedTemporaryFile("w", suffix=".cmd", delete=False, encoding="utf-8") as t:
        t.write("\n".join(cmds) + "\n")
    try:
        r = run(["debugfs", "-f", t.name, str(img)], env=dict(os.environ, PAGER="cat", DEBUGFS_PAGER="cat"))
    finally:
        os.unlink(t.name)
    out, cur = {}, None
    for line in r.stdout.splitlines(keepends=True):
        if line.startswith("debugfs: "):
            cur = line[len("debugfs: "):].strip()
            out[cur] = ""
        elif cur is not None:
            out[cur] += line
    return out


def image_view(img):
    """What debugfs says the image holds: {path: (kind, ino, mode, uid, gid, size)} through `ls -l <ino>` level by level, and {ino: links} from `stat`."""
    view, todo = {}, [("", 2)]
    while todo:
        outs = debugfs(img, [f"ls -l <{ino}>" for _, ino in todo])
        nxt = []
        for base, ino in todo:
            for line in outs.get(f"ls -l <{ino}>", "").splitlines():
                parts = line.split(None, 8)
                if len(parts) < 9 or not parts[0].isdigit():
                    continue
                name = parts[8]                         # debugfs shows a byte above 0x7f as \xNN: back to the name's bytes, then UTF-8
                name = re.sub(rb"\\x([0-9a-f]{2})", lambda m: bytes([int(m.group(1), 16)]), name.encode("latin-1", "replace")).decode("utf-8", "surrogateescape")
                if name in (".", "..") or (base == "" and name == "lost+found"):
                    continue
                e_ino, mode = int(parts[0]), int(parts[1], 8)
                kind = {stat.S_IFDIR: "d", stat.S_IFREG: "f", stat.S_IFLNK: "l"}.get(stat.S_IFMT(mode), "?")
                path = base + "/" + name
                view[path] = (kind, e_ino, mode & 0o7777, int(parts[3]), int(parts[4]), int(parts[5]))
                if kind == "d":
                    nxt.append((path, e_ino))
        todo = nxt
    links = {}
    inos = sorted({v[1] for v in view.values()})
    outs = debugfs(img, [f"stat <{i}>" for i in inos])
    for i in inos:
        for line in outs.get(f"stat <{i}>", "").splitlines():
            if line.startswith("Links:"):
                links[i] = int(line.split()[1])
    return view, links


def model_view(model):
    view = {}
    for dirpath, dirnames, filenames in os.walk(model.root):
        for n in dirnames + filenames:
            full = os.path.join(dirpath, n)
            path = "/" + os.path.relpath(full, model.root).replace(os.sep, "/")
            st = os.lstat(full)
            kind = "d" if stat.S_ISDIR(st.st_mode) else "l" if stat.S_ISLNK(st.st_mode) else "f"
            meta = model.meta.get(st.st_ino, [None, None, None])
            view[path] = (kind, st.st_ino, meta[0], meta[1], meta[2], st.st_size if kind != "d" else None, st.st_nlink)
    return view


def compare(img, model, dumpdir):
    """The image as debugfs sees it against the model; returns a list of differences."""
    bad = []
    iv, links = image_view(img)
    mv = model_view(model)
    for p in sorted(set(iv) | set(mv)):
        if p not in iv:
            bad.append(f"{p}: in the model, not in the image")
            continue
        if p not in mv:
            bad.append(f"{p}: in the image, not in the model")
            continue
        k, ino, mode, uid, gid, size = iv[p]
        mk, mino, mmode, muid, mgid, msize, mnlink = mv[p]
        if k != mk:
            bad.append(f"{p}: kind {k} against {mk}")
            continue
        if (mode, uid, gid) != (mmode, muid, mgid):
            bad.append(f"{p}: mode/owner {mode:o} {uid} {gid} against {mmode:o} {muid} {mgid}")
        if k != "d" and size != msize:
            bad.append(f"{p}: size {size} against {msize}")
        if links.get(ino) != mnlink:
            bad.append(f"{p}: {links.get(ino)} links against {mnlink}")
    groups_i, groups_m = {}, {}
    for p in iv:
        if p in mv:
            groups_i.setdefault(iv[p][1], set()).add(p)
            groups_m.setdefault(mv[p][1], set()).add(p)
    if sorted(map(sorted, groups_i.values())) != sorted(map(sorted, groups_m.values())):
        bad.append("the names that share an inode differ")
    # the contents, through rdump (a dump left by a run that was stopped halfway may still have the modes of the model: no rights to remove it)
    if os.path.isdir(dumpdir):
        run(["chmod", "-R", "u+rwX", str(dumpdir)])
    shutil.rmtree(dumpdir, ignore_errors=True)
    os.makedirs(dumpdir)
    run(["debugfs", "-R", f"rdump / {dumpdir}", str(img)])
    run(["chmod", "-R", "u+rwX", str(dumpdir)])
    for p, e in mv.items():
        q = str(dumpdir) + p
        if e[0] == "f":
            try:
                a = Path(q).read_bytes()
            except OSError as x:
                bad.append(f"{p}: rdump has no such file ({x})")
                continue
            if a != Path(model.p(p)).read_bytes():
                bad.append(f"{p}: the content differs ({len(a)} bytes against {e[5]})")
        elif e[0] == "l":
            try:
                if os.readlink(q) != os.readlink(model.p(p)):
                    bad.append(f"{p}: link target differs")
            except OSError as x:
                bad.append(f"{p}: rdump has no such link ({x})")
    return bad


def fsck(img):
    r = run(["e2fsck", "-fn", str(img)])
    lines = [l for l in (r.stdout + r.stderr).splitlines() if l and not l.startswith(("e2fsck 1.", "Pass ")) and ": " not in l[:0]]
    problems = [l for l in lines if not (" files (" in l and " blocks" in l)]
    return r.returncode, problems


def run_tool(tool, img, script_lines, pool_path, workdir):
    sp = Path(workdir) / "round.ops"
    sp.write_text("".join("\t".join([op] + a) + "\n" for op, a in script_lines), encoding="utf-8")
    env = dict(os.environ, ASAN_OPTIONS="detect_leaks=1:abort_on_error=0:exitcode=77", UBSAN_OPTIONS="print_stacktrace=1:halt_on_error=1")
    r = subprocess.run([str(tool), str(img), "--rw", "ops", str(sp), str(pool_path)], capture_output=True, env=env, timeout=3600)
    err = r.stderr.decode("utf-8", "replace")
    if r.returncode != 0 or "runtime error" in err or "Sanitizer" in err:
        raise AssertionError(f"ext4tool --rw ops: status {r.returncode}\n{r.stdout.decode('utf-8', 'replace')[-2000:]}\n{err[-4000:]}")
    answers = {}
    for line in r.stdout.decode().splitlines():
        parts = line.split()
        if len(parts) == 2 and parts[0].isdigit():
            answers[int(parts[0])] = int(parts[1])
    return answers, err


def randomized(tool, workdir, steps=2000, seed=1, block=4096, mkfs=("-O", "^has_journal"), size_mb=64, round_len=500, inodes=None, log=print):
    """A whole run: mkfs, then rounds of `round_len` operations, each followed by e2fsck and the comparison. Returns the number of operations done; raises on the first
    difference (with the round's script kept in workdir)."""
    workdir = Path(workdir)
    workdir.mkdir(parents=True, exist_ok=True)
    rnd = random.Random(seed)
    pool = random.Random(seed ^ 0x5EED).randbytes(POOL_SIZE)
    pool_path = workdir / "pool.bin"
    pool_path.write_bytes(pool)
    img = workdir / "rnd.img"
    if img.exists():
        img.unlink()
    cmd = ["mkfs.ext4", "-q", "-F", "-b", str(block), *mkfs]
    if inodes:
        cmd += ["-N", str(inodes)]
    r = run(cmd + [str(img), f"{size_mb}M"])
    if r.returncode:
        raise RuntimeError(f"mkfs.ext4 failed: {r.stdout}{r.stderr}")
    mroot = Path(tempfile.mkdtemp(prefix="e4model-", dir=workdir))
    model = Model(mroot)
    gen = Gen(rnd, model)
    first = [("mkdir", ["/big", "755"]), ("mkdir", ["/small", "700"])]
    done = 0
    try:
        while done < steps:
            seq = [(op, a, model.apply(op, a, pool)) for op, a in (first if done == 0 else [])]
            seq += gen.sequence(min(round_len, steps - done), pool)        # the model first: its answers are what the tool must give
            expect = [x[2] for x in seq]
            seq = [(op, a) for op, a, _ in seq]
            answers, err = run_tool(tool, img, seq, pool_path, workdir)
            for k, (op, a) in enumerate(seq):
                got = answers.get(k + 1)
                if got != expect[k]:
                    raise AssertionError(f"round at step {done}: operation {k + 1} {op} {a[:3]}: the tool answered {got}, Linux {expect[k]} (script: {workdir / 'round.ops'})")
            rc, problems = fsck(img)
            if rc != 0 or problems:
                raise AssertionError(f"e2fsck -fn after step {done + len(seq)}: status {rc}\n" + "\n".join(problems[:40]))
            bad = compare(img, model, workdir / "dump")
            if bad:
                raise AssertionError(f"after step {done + len(seq)} the image differs from the model:\n" + "\n".join(bad[:30]))
            done += len(seq)
            log(f"  {done} operations: e2fsck clean, debugfs equals the model ({len(model.files)} files, {len(model.dirs)} directories, {len(model.links)} links)")
    finally:
        for fd in model.fds.values():
            os.close(fd)
        shutil.rmtree(mroot, ignore_errors=True)
    return done


def scripted(tool, workdir, rounds, block=4096, mkfs=("-O", "^has_journal"), size_mb=64, seed=7, image=None, log=print):
    """Given rounds of operations (lists of (op, args)): each round is applied to the model and the image, then checked as randomized() checks. Returns the image."""
    workdir = Path(workdir)
    workdir.mkdir(parents=True, exist_ok=True)
    pool = random.Random(seed).randbytes(POOL_SIZE)
    pool_path = workdir / "pool.bin"
    pool_path.write_bytes(pool)
    img = workdir / "scripted.img"
    if img.exists():
        img.unlink()
    r = run(["mkfs.ext4", "-q", "-F", "-b", str(block), *mkfs, str(img), f"{size_mb}M"])
    if r.returncode:
        raise RuntimeError(f"mkfs.ext4 failed: {r.stdout}{r.stderr}")
    mroot = Path(tempfile.mkdtemp(prefix="e4model-", dir=workdir))
    model = Model(mroot)
    try:
        for k, ops in enumerate(rounds):
            expect = [model.apply(op, a, pool) for op, a in ops]
            answers, err = run_tool(tool, img, ops, pool_path, workdir)
            for i, (op, a) in enumerate(ops):
                if answers.get(i + 1) != expect[i]:
                    raise AssertionError(f"round {k}: operation {i + 1} {op} {a[:3]}: the tool answered {answers.get(i + 1)}, Linux {expect[i]}")
            rc, problems = fsck(img)
            if rc != 0 or problems:
                raise AssertionError(f"e2fsck -fn after round {k}: status {rc}\n" + "\n".join(problems[:40]))
            bad = compare(img, model, workdir / "dump")
            if bad:
                raise AssertionError(f"after round {k} the image differs from the model:\n" + "\n".join(bad[:30]))
            depth = ""
            if "/frag" in model.files:                      # the extent tree's depth, as debugfs's `ex` shows its levels
                ex = run(["debugfs", "-R", "ex /frag", str(img)]).stdout.splitlines()
                levels = [int(l.split("/")[0]) for l in ex if re.match(r"\s*\d+/\s*\d+\s", l)]
                depth = f", /frag: extent tree of depth {max(levels) if levels else 0}, {sum(1 for l in ex if re.match(r'\s*(\d+)/\s*\1\s', l))} leaf entries"
            log(f"  round {k}: {len(ops)} operations, e2fsck clean, debugfs equals the model{depth}")
    finally:
        shutil.rmtree(mroot, ignore_errors=True)
    return img


def bigdir_rounds(n, seed=11, namelen=(4, 40)):
    """A directory that grows to n names (a hash tree, with a second level when n is large enough), then loses a third of them, gets renames in and out, and grows again."""
    r = random.Random(seed)
    names = []
    seen = set()
    while len(names) < n:
        s = "".join(r.choice("abcdefghijklmnopqrstuvwxyz0123456789-_.") for _ in range(r.randint(*namelen)))
        if s not in seen and s not in (".", ".."):
            seen.add(s)
            names.append(s)
    grow = [("mkdir", ["/big", "755"]), ("mkdir", ["/other", "755"])] + [("create", ["/big/" + s, "644"]) for s in names]
    shrink = [("unlink", ["/big/" + s]) for s in names[::3]]
    moves = [("rename", ["/big/" + s, "/other/" + s]) for s in names[1::7]] + [("rename", ["/other/" + s, "/big/x" + s]) for s in names[1::14]]
    regrow = [("create", ["/big/again-" + s, "600"]) for s in names[::5]] + [("mkdir", ["/big/sub-" + s, "755"]) for s in names[:50]]
    return [grow, shrink + moves, regrow]


def fragment_rounds(n, block, seed=13):
    """A file of n extents (one block written at every other block: depth 2 on 1 KiB blocks for n in the thousands), the holes then filled from the middle (extents
    inserted inside full leaves), the file cut back in steps (the tree shrinks: nodes freed, the root takes its child's entries back), and a second file that grows
    behind it in big writes."""
    r = random.Random(seed)
    mk = [("create", ["/frag", "644"]), ("create", ["/seq", "644"])]
    sparse = [("write", ["/frag", str(2 * k * block), str(block), str(r.randint(0, POOL_SIZE - block))]) for k in range(n)]
    order = list(range(n // 3, 2 * n // 3))
    r.shuffle(order)
    fill = [("write", ["/frag", str((2 * k + 1) * block), str(block), str(r.randint(0, POOL_SIZE - block))]) for k in order[: n // 4]]
    seqw = [("write", ["/seq", str(k * 300000), "300000", str(r.randint(0, POOL_SIZE - 300000))]) for k in range(20)]
    cuts = [("truncate", ["/frag", str(int(2 * n * block * f) + 77)]) for f in (0.9, 0.7, 0.45, 0.2, 0.05)] + [("truncate", ["/frag", "0"]), ("truncate", ["/seq", "1000"])]
    return [mk + sparse, fill + seqw, cuts]


def fs_state(img):
    r = run(["dumpe2fs", "-h", str(img)])
    for line in r.stdout.splitlines():
        if line.startswith("Filesystem state:"):
            return line.split(":", 1)[1].strip()
    return None


def crash_cuts(tool, workdir, ops_n=400, cuts=40, seed=5, block=4096, mkfs=("-O", "^has_journal"), size_mb=64, log=print):
    """What a crash costs without a journal. A random sequence is run once whole (its device writes counted), then again from the same start with the power going
    at `cuts` random writes (ext4tool --cut: the process ends at that write, every write before it is in the file). After each cut: a volume that says "clean" must be
    clean for e2fsck -fn as it is (the state is written "clean" only after a sync wrote everything); one that says "not clean" must be repaired by e2fsck -fy
    (status below 4) and then be clean for e2fsck -fn. Returns (writes of the whole run, cuts that left it clean, cuts that e2fsck had to repair)."""
    workdir = Path(workdir)
    workdir.mkdir(parents=True, exist_ok=True)
    rnd = random.Random(seed)
    pool = random.Random(seed ^ 0x5EED).randbytes(POOL_SIZE)
    pool_path = workdir / "pool.bin"
    pool_path.write_bytes(pool)
    base = workdir / "cut-base.img"
    r = run(["mkfs.ext4", "-q", "-F", "-b", str(block), *mkfs, str(base), f"{size_mb}M"])
    if r.returncode:
        raise RuntimeError(f"mkfs.ext4 failed: {r.stdout}{r.stderr}")
    mroot = Path(tempfile.mkdtemp(prefix="e4model-", dir=workdir))
    try:
        model = Model(mroot)
        gen = Gen(rnd, model)
        seq = [(op, a) for op, a in (("mkdir", ["/big", "755"]), ("mkdir", ["/small", "700"]))]
        for op, a in seq:
            model.apply(op, a, pool)
        seq += [(op, a) for op, a, _ in gen.sequence(ops_n, pool)]
        seq = [(op, a) for op, a in seq if op not in ("remount", "crash")]
    finally:
        for fd in model.fds.values():
            os.close(fd)
        shutil.rmtree(mroot, ignore_errors=True)
    sp = workdir / "cut.ops"
    sp.write_text("".join("\t".join([op] + a) + "\n" for op, a in seq), encoding="utf-8")
    env = dict(os.environ, ASAN_OPTIONS="detect_leaks=0:abort_on_error=0:exitcode=77", UBSAN_OPTIONS="print_stacktrace=1:halt_on_error=1")
    img = workdir / "cut.img"
    shutil.copyfile(base, img)
    r = subprocess.run([str(tool), str(img), "--rw", "ops", str(sp), str(pool_path)], capture_output=True, text=True, errors="replace", env=env)
    m = re.search(r"device_writes=(\d+)", r.stderr)
    if r.returncode or not m:
        raise AssertionError(f"the whole run failed: {r.returncode}\n{r.stderr[-2000:]}")
    total = int(m.group(1))
    clean_cuts = repaired = 0
    for k in range(cuts):
        c = rnd.randint(1, total)
        shutil.copyfile(base, img)
        r = subprocess.run([str(tool), str(img), "--rw", "--cut", str(c), "ops", str(sp), str(pool_path)], capture_output=True, text=True, errors="replace", env=env)
        if r.returncode or "runtime error" in r.stderr or "Sanitizer" in r.stderr:
            raise AssertionError(f"cut at {c}: the tool failed: {r.returncode}\n{r.stderr[-2000:]}")
        state = fs_state(img)
        if state == "clean":
            rc, problems = fsck(img)
            if rc or problems:
                raise AssertionError(f"cut at write {c} of {total}: the volume says clean, but e2fsck -fn: {rc}\n" + "\n".join(problems[:30]))
            clean_cuts += 1
            continue
        if state != "not clean":
            raise AssertionError(f"cut at write {c}: the superblock's state is {state!r}")
        fy = run(["e2fsck", "-fy", str(img)])
        if fy.returncode >= 4:
            raise AssertionError(f"cut at write {c} of {total}: e2fsck -fy could not repair it ({fy.returncode}):\n{fy.stdout[-3000:]}")
        rc, problems = fsck(img)
        if rc or problems:
            raise AssertionError(f"cut at write {c}: after e2fsck -fy, e2fsck -fn: {rc}\n" + "\n".join(problems[:30]))
        repaired += 1
    log(f"  {cuts} cuts in a run of {len(seq)} operations and {total} device writes: {clean_cuts} left a clean volume, {repaired} were repaired by e2fsck -fy")
    return total, clean_cuts, repaired


def journal_start(img):
    r = run(["dumpe2fs", "-h", str(img)])
    m = re.search(r"^Journal start:\s+(\d+)", r.stdout, re.M)
    return int(m.group(1)) if m else None


def meta_of_image(img):
    """{path: (kind, mode, uid, gid, size (None for a directory), links)} as debugfs reads the image: what a commit makes durable (file contents are not: in ordered
    mode an overwrite of a block that is already the file's reaches the disk at once, committed or not)."""
    iv, links = image_view(img)
    return {p: (k, mode, uid, gid, size if k != "d" else None, links.get(ino)) for p, (k, ino, mode, uid, gid, size) in iv.items()}


def meta_of_model(model):
    return {p: (k, mode, uid, gid, size, nlink) for p, (k, ino, mode, uid, gid, size, nlink) in model_view(model).items()}


def with_fsyncs(seq, rnd):
    """dpkg's pattern: a file written and then fsynced alone while other files' writes wait for a commit. Every sync becomes an fsync of the file written last,
    and a third of the writes are followed by an fsync of another file written before."""
    out, written = [], []
    for op, a in seq:
        if op == "sync" and written:
            out.append(("fsyncp", [written[-1]]))
            continue
        out.append((op, a))
        if op == "write":
            written.append(a[0])
            if len(written) > 1 and rnd.random() < 1 / 3:
                out.append(("fsyncp", [rnd.choice(written[:-1])]))
    return out


def journal_cuts(tool, workdir, ops_n=400, cuts=40, seed=5, block=4096, mkfs=("-t", "ext4"), size_mb=128, log=print, fallback=False, fsyncs=False):
    """What a crash costs with the journal: nothing that was committed. A random sequence (with syncs, an open file losing its last name ...) is run once whole on a
    journaled volume, each operation's device writes and commits traced (EXT4TOOL_TRACE), then again from the same start with the power going at `cuts` random writes.
    After each cut the image is replayed twice, by Linux's e2fsck (`e2fsck -y -E journal_only`: the journal and the orphan list, nothing else) and by this driver (a
    read-write mount and its unmount), and each result must be clean for e2fsck -fn, with no repair at all, and hold exactly the names, kinds, modes, owners, sizes and
    link counts of the model at a commit: the last one completed before the cut, or the one the cut fell into. Returns (writes of the whole run, cuts after which the
    journal held a transaction to replay). fallback: transactions bigger than the journal are expected (EXT4TOOL_JCAP); a cut inside one leaves "not clean", which
    this driver refuses to mount and e2fsck -fy must repair (what a crash costs without the journal), every other cut is held to the rule above."""
    workdir = Path(workdir)
    workdir.mkdir(parents=True, exist_ok=True)
    rnd = random.Random(seed)
    pool = random.Random(seed ^ 0x5EED).randbytes(POOL_SIZE)
    pool_path = workdir / "pool.bin"
    pool_path.write_bytes(pool)
    base = workdir / "jcut-base.img"
    r = run(["mkfs.ext4", "-q", "-F", "-b", str(block), *mkfs, str(base), f"{size_mb}M"])
    if r.returncode:
        raise RuntimeError(f"mkfs.ext4 failed: {r.stdout}{r.stderr}")
    first = [("mkdir", ["/big", "755"]), ("mkdir", ["/small", "700"])]
    mroot = Path(tempfile.mkdtemp(prefix="e4model-", dir=workdir))
    try:                                                        # the sequence, made against one model
        model = Model(mroot)
        for op, a in first:
            model.apply(op, a, pool)
        seq = first + [(op, a) for op, a, _ in Gen(rnd, model).sequence(ops_n, pool)]
        seq = [(op, a) for op, a in seq if op not in ("remount", "crash")]
    finally:
        for fd in model.fds.values():
            os.close(fd)
        shutil.rmtree(mroot, ignore_errors=True)
    if fsyncs:
        seq = with_fsyncs(seq, rnd)
    mroot = Path(tempfile.mkdtemp(prefix="e4model-", dir=workdir))
    try:                                                        # ... and the state after every operation, from a second model that does it again
        model = Model(mroot)
        snaps = [meta_of_model(model)]
        for op, a in seq:
            model.apply(op, a, pool)
            snaps.append(meta_of_model(model))
    finally:
        for fd in model.fds.values():
            os.close(fd)
        shutil.rmtree(mroot, ignore_errors=True)
    sp = workdir / "jcut.ops"
    sp.write_text("".join("\t".join([op] + a) + "\n" for op, a in seq), encoding="utf-8")
    empty = workdir / "empty.ops"
    empty.write_text("")
    env = dict(os.environ, ASAN_OPTIONS="detect_leaks=0:abort_on_error=0:exitcode=77", UBSAN_OPTIONS="print_stacktrace=1:halt_on_error=1", EXT4TOOL_TRACE="1")
    img = workdir / "jcut.img"
    shutil.copyfile(base, img)
    r = subprocess.run([str(tool), str(img), "--rw", "ops", str(sp), str(pool_path)], capture_output=True, text=True, errors="replace", env=env)
    m = re.search(r"device_writes=(\d+)", r.stderr)
    if r.returncode or not m:
        raise AssertionError(f"the whole run failed: {r.returncode}\n{r.stderr[-2000:]}")
    total = int(m.group(1))
    ops = {}                                                    # line -> (writes before, after, commits before, after)
    end = None
    for line in r.stderr.splitlines():
        t = line.split()
        if len(t) == 6 and t[0] == "trace" and t[1].isdigit():
            ops[int(t[1])] = tuple(map(int, t[2:]))
        elif len(t) == 6 and t[:2] == ["trace", "end"]:
            end = tuple(map(int, t[2:]))
    if len(ops) != len(seq) or end is None:
        raise AssertionError(f"the trace has {len(ops)} operations of {len(seq)}")
    rc, problems = fsck(img)
    if rc or problems:
        raise AssertionError(f"the whole run: e2fsck -fn {rc}\n" + "\n".join(problems[:30]))
    if meta_of_image(img) != snaps[-1]:
        raise AssertionError("the whole run: the image is not the model")

    def candidates(c):
        """The model states a cut at write c may leave: index into snaps."""
        last = 0                                                # before any commit: the empty volume
        for i in range(1, len(seq) + 1):
            w0, w1, k0, k1 = ops[i]
            if c <= w0:
                return {last}
            if c <= w1:                                         # the cut fell into operation i
                return {last, i - 1} if k1 > k0 else {last}
            if k1 > k0:
                last = i - 1                                    # (a commit at the operation's start, or a sync: the state before it, which a sync does not change)
        w0, w1, k0, k1 = end
        return {last, len(seq)} if c > w0 and k1 > k0 else {last}

    replayed = repaired = 0
    for k in range(cuts):
        c = rnd.randint(1, total)
        shutil.copyfile(base, img)
        r = subprocess.run([str(tool), str(img), "--rw", "--cut", str(c), "ops", str(sp), str(pool_path)], capture_output=True, text=True, errors="replace", env=env)
        if r.returncode or "runtime error" in r.stderr or "Sanitizer" in r.stderr:
            raise AssertionError(f"cut at {c}: the tool failed: {r.returncode}\n{r.stderr[-2000:]}")
        if journal_start(img):
            replayed += 1
        want = candidates(c)
        a, b = workdir / "jcut-linux.img", workdir / "jcut-ours.img"
        shutil.copyfile(img, a)
        shutil.copyfile(img, b)
        fy = run(["e2fsck", "-y", "-E", "journal_only", str(a)])
        if fy.returncode >= 4:
            raise AssertionError(f"cut at write {c} of {total}: e2fsck could not replay the journal ({fy.returncode}):\n{fy.stdout[-3000:]}{fy.stderr[-1000:]}")
        if fallback and fs_state(a) != "clean":                 # a cut inside a transaction written without the journal: e2fsck -fy's to repair, this driver refuses it
            r2 = subprocess.run([str(tool), str(b), "--rw", "rwcheck"], capture_output=True, text=True, errors="replace", env=env)
            if "rw=-30" not in r2.stdout or "not unmounted cleanly" not in r2.stdout:
                raise AssertionError(f"cut at write {c}: a volume left not clean must be refused read-write:\n{r2.stdout}")
            fy = run(["e2fsck", "-fy", str(a)])
            if fy.returncode >= 4:
                raise AssertionError(f"cut at write {c}: e2fsck -fy could not repair a cut inside a write without the journal ({fy.returncode}):\n{fy.stdout[-3000:]}")
            rc, problems = fsck(a)
            if rc or problems:
                raise AssertionError(f"cut at write {c}: after e2fsck -fy, e2fsck -fn: {rc}\n" + "\n".join(problems[:30]))
            repaired += 1
            continue
        r2 = subprocess.run([str(tool), str(b), "--rw", "ops", str(empty), str(pool_path)], capture_output=True, text=True, errors="replace", env=env)
        if r2.returncode or "runtime error" in r2.stderr or "Sanitizer" in r2.stderr:
            raise AssertionError(f"cut at write {c}: this driver's replay failed: {r2.returncode}\n{r2.stdout[-1000:]}{r2.stderr[-2000:]}")
        for who, im in (("e2fsck's replay", a), ("this driver's replay", b)):
            rc, problems = fsck(im)
            if rc or problems:
                raise AssertionError(f"cut at write {c} of {total}, after {who}: e2fsck -fn {rc}\n" + "\n".join(problems[:30]))
            got = meta_of_image(im)
            if not any(got == snaps[i] for i in want):
                i = max(want)
                diff = sorted(set(got.items()) ^ set(snaps[i].items()))[:12]
                raise AssertionError(f"cut at write {c} of {total}, after {who}: the volume is no committed state of the model (expected the state after operation "
                                     f"{sorted(want)}):\n" + "\n".join(map(str, diff)))
    log(f"  {cuts} cuts in a run of {len(seq)} operations, {total} device writes and {end[3]} commits: {replayed} left a transaction in the journal; after "
        f"e2fsck's replay and after this driver's, every one clean and a committed state of the model" +
        (f" (but {repaired} cut inside a write without the journal, refused read-write and repaired by e2fsck -fy)" if fallback else ""))
    return (total, replayed, repaired) if fallback else (total, replayed)


RUNNER_SRC = Path(__file__).resolve().parent / "ext4ops_run.c"
PATH_MAX = 4096             # with the NUL: Linux's, and TouhouOS's since 2026-12-08 (kernel/include/vfs.h; 1024 before, when a guest run named 1000 bytes at most)
GUEST_BASE = "/mnt/w"       # where tests/case_ext4.py mounts the volume in the guest: the runner puts it before every path


def guest_max_path(model_root, guest_base=GUEST_BASE):
    """The longest path (bytes) an operation of a guest run may name: PATH_MAX without its NUL, less the longer of the two prefixes the path gets on its way, the
    model's directory on the Linux side (WORKDIR/model: Linux's answers come from there, and a path it makes too long is ENAMETOOLONG there alone) and the guest's
    mount point. Both sides then see every path whole, and a long one tells the two kernels apart only if they differ."""
    return PATH_MAX - 1 - max(len(str(model_root).encode()), len(guest_base.encode()))


def vfs_difference(model, op, a):
    """Where a running TouhouOS answers differently from Linux for a reason outside the ext4 driver (kernel/fs/vfs.c: told to the lead), judged before `op` runs on
    the model: None, or what the guest may answer instead ("fails": any error; both fail, so the trees stay equal). Found by the first guest run (2026-11-30)."""
    if op == "create" and model.kind(a[0]) == "l":
        return "fails"      # vfs_open_root: O_CREAT|O_EXCL follows a final symbolic link (Linux: EEXIST without following it; here what the target's lookup says)
    if op == "link" and model.kind(a[0]) == "d":
        return -1           # vfs_link: a directory as the source is EPERM before the new name is looked at (Linux: EEXIST or ENOENT first where they apply)
    return None


class GuestModel(Model):
    """The model of a guest run: notes before each operation where the guest may answer otherwise (vfs_difference)."""

    def __init__(self, root):
        super().__init__(root)
        self.alts = []

    def apply(self, op, a, pool):
        self.alts.append(vfs_difference(self, op, a))
        return super().apply(op, a, pool)


def _fresh(d):
    d = Path(d)
    if d.exists():
        run(["chmod", "-R", "u+rwX", str(d)])
        shutil.rmtree(d)
    d.mkdir(parents=True)
    return d


def guest_prepare(workdir, imgdir, steps, seed=61, block=4096, size_mb=256, mkfs=("-O", "^has_journal"), log=print):
    """The host's half before the guest (tests/case_ext4.py, ext4_write_randomized_through_system_calls): a fresh volume IMGDIR/g-rand.img; `steps` random
    operations applied to the model (in WORKDIR, a Linux directory: names a Windows directory could not hold), which is kept for guest_check; and
    IMGDIR/g-carrier.img, an ext4 volume with the runner (ext4ops_run.c built static), the script, the pool and Linux's answers. Returns the number of operations."""
    workdir, imgdir = _fresh(workdir), Path(imgdir)
    imgdir.mkdir(parents=True, exist_ok=True)
    rnd = random.Random(seed)
    pool = random.Random(seed ^ 0x5EED).randbytes(POOL_SIZE)
    (workdir / "model").mkdir()
    model = GuestModel(workdir / "model")
    seq = [(op, a, model.apply(op, a, pool)) for op, a in (("mkdir", ["/big", "755"]), ("mkdir", ["/small", "700"]))]
    max_path = guest_max_path(workdir / "model")
    gen = Gen(rnd, model, max_path=max_path)
    seq += gen.sequence(steps, pool)
    seq += gen.deep(pool)                                               # paths up to max_path: the random walk seldom passes 800 bytes
    assert len(model.alts) == len(seq)
    carrier = workdir / "carrier"
    carrier.mkdir()
    (carrier / "round.ops").write_text("".join("\t".join([op] + a) + "\n" for op, a, _ in seq), encoding="utf-8")
    (carrier / "expected.txt").write_text("".join(f"{x}\n" if alt is None else f"{x} {alt}\n" for (_, _, x), alt in zip(seq, model.alts)))
    (carrier / "pool.bin").write_bytes(pool)
    r = run(["gcc", "-static", "-O1", "-Wall", "-Werror", "-o", str(carrier / "ext4ops-run"), str(RUNNER_SRC)])
    if r.returncode:
        raise RuntimeError(f"gcc {RUNNER_SRC.name}: {r.stdout}{r.stderr}")
    r = run(["mkfs.ext4", "-q", "-F", "-b", str(block), *mkfs, str(imgdir / "g-rand.img"), f"{size_mb}M"])
    if r.returncode:
        raise RuntimeError(f"mkfs.ext4 failed: {r.stdout}{r.stderr}")
    r = run(["mke2fs", "-q", "-F", "-t", "ext4", "-O", "^has_journal", "-d", str(carrier), str(imgdir / "g-carrier.img"), "24M"])
    if r.returncode:
        raise RuntimeError(f"mke2fs -d failed: {r.stdout}{r.stderr}")
    with open(workdir / "model.pickle", "wb") as f:
        pickle.dump(model, f)
    longest = max(len(a.encode()) for _, args, _ in seq for a in args if a.startswith("/"))
    log(f"{len(seq)} operations for the guest ({sum(1 for x in seq if x[2] < 0)} of them fail on Linux); the longest path {longest} bytes of {max_path} allowed")
    return len(seq)


def guest_check(workdir, imgdir, log=print):
    """After the guest: e2fsck -fn of IMGDIR/g-rand.img must find nothing, and debugfs must read back the model guest_prepare left in WORKDIR."""
    workdir = Path(workdir)
    with open(workdir / "model.pickle", "rb") as f:
        model = pickle.load(f)
    img = Path(imgdir) / "g-rand.img"
    rc, problems = fsck(img)
    if rc != 0 or problems:
        raise AssertionError(f"e2fsck -fn after the guest: status {rc}\n" + "\n".join(problems[:40]))
    bad = compare(img, model, workdir / "dump")
    if bad:
        raise AssertionError("the image differs from the model:\n" + "\n".join(bad[:30]))
    log(f"e2fsck clean, debugfs equals the model ({len(model.files)} files, {len(model.dirs)} directories, {len(model.links)} links)")


def main(argv):
    import argparse
    ap = argparse.ArgumentParser()
    ap.add_argument("tool")
    ap.add_argument("workdir")
    ap.add_argument("--steps", type=int, default=2000)
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--block", type=int, default=4096)
    ap.add_argument("--mkfs", default="-O ^has_journal")
    ap.add_argument("--size", type=int, default=64)
    ap.add_argument("--round", type=int, default=500)
    ap.add_argument("--inodes", type=int, default=None)
    ap.add_argument("--bigdir", type=int, default=0, help="instead: one directory grown to this many names, shrunk, regrown")
    ap.add_argument("--fragment", type=int, default=0, help="instead: one file of this many extents, filled in, cut back")
    ap.add_argument("--cuts", type=int, default=0, help="instead: a run of --steps operations cut at this many random device writes")
    ap.add_argument("--namelen", default="4,40", help="--bigdir: the shortest and longest name")
    ap.add_argument("--guest-prepare", metavar="IMGDIR", help="instead: the volume, the model and the carrier for a guest run of --steps operations (TOOL is not used)")
    ap.add_argument("--guest-check", metavar="IMGDIR", help="instead: after the guest, e2fsck and debugfs against the model guest-prepare left in WORKDIR")
    ap.add_argument("--jcuts", type=int, default=0, help="instead: a run of --steps operations on a journaled volume cut at this many writes, each replayed by e2fsck and "
                                                       "by the driver (--mkfs defaults to mkfs.ext4's own features then)")
    o = ap.parse_args(argv)
    if o.jcuts:
        mk = ["-t", "ext4"] if o.mkfs == "-O ^has_journal" else o.mkfs.split()
        journal_cuts(o.tool, o.workdir, o.steps, o.jcuts, o.seed, o.block, mk, o.size)
        return 0
    if o.guest_prepare:
        guest_prepare(o.workdir, o.guest_prepare, o.steps, o.seed, o.block, o.size, o.mkfs.split())
        return 0
    if o.guest_check:
        guest_check(o.workdir, o.guest_check)
        return 0
    if o.cuts:
        crash_cuts(o.tool, o.workdir, o.steps, o.cuts, o.seed, o.block, o.mkfs.split(), o.size)
        return 0
    if o.fragment:
        img = scripted(o.tool, o.workdir, fragment_rounds(o.fragment, o.block), o.block, o.mkfs.split(), o.size)
        return 0
    if o.bigdir:
        img = scripted(o.tool, o.workdir, bigdir_rounds(o.bigdir, namelen=tuple(map(int, o.namelen.split(",")))), o.block, o.mkfs.split(), o.size)
        print(run([o.tool, str(img), "dxinfo", "/big"]).stdout.strip())
        return 0
    n = randomized(o.tool, o.workdir, o.steps, o.seed, o.block, o.mkfs.split(), o.size, o.round, o.inodes)
    print(f"{n} operations: every answer as Linux's, e2fsck clean and debugfs equal to the model after every round")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
