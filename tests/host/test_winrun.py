#!/usr/bin/env python3
"""Host tests for winrun's PE32+ parser (user/bin/winrun/pe.c, docs/WINDOWS.md): the parser is built with gcc and the address and undefined-behaviour
sanitizers into tests/win/petool.c, run on the Windows test programs that tools/make-winprogs.py builds with the LLVM tools, and cross-checked against
llvm-readobj (headers, sections, imports, relocations). Then damaged copies: truncated, bit-flipped and overwritten files with fixed seeds (repeatable),
every one refused or loaded without a crash, and hand-made edge cases (an import table outside the image, a section over the headers, ...), each refused
with its own reason. The edge cases are made here from the layout in Microsoft's "PE Format" specification, not from the C code.

    python tools/hosttest.py discover -s tests/host -p "test_winrun.py" -v
"""
import re
import shutil
import struct
import subprocess
import sys
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent.parent
OUT = REPO / "build" / "host-winrun"
PROGS = REPO / "build" / "winprogs"
NAMES = ["hello", "exitcode", "args", "heap", "unused_import", "called_import", "reloc", "reloc_low", "otherdll", "files", "tls", "seh", "dlltest"]

sys.path.insert(0, str(REPO / "tools"))


def llvm(name):
    import importlib.util
    spec = importlib.util.spec_from_file_location("make_winprogs", REPO / "tools" / "make-winprogs.py")
    m = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(m)
    return m.tool(name)


def build_programs():
    r = subprocess.run([sys.executable, str(REPO / "tools" / "make-winprogs.py")], capture_output=True, text=True)
    if r.returncode:
        raise unittest.SkipTest("cannot build the Windows test programs: " + r.stdout + r.stderr)


def build_tool():
    OUT.mkdir(parents=True, exist_ok=True)
    exe = OUT / "petool"
    srcs = [REPO / "user" / "bin" / "winrun" / "pe.c", REPO / "user" / "bin" / "winrun" / "unwind.c", REPO / "tests" / "win" / "petool.c"]
    deps = srcs + [REPO / "user" / "bin" / "winrun" / "pe.h", REPO / "user" / "bin" / "winrun" / "unwind.h"]
    if exe.exists() and all(d.stat().st_mtime <= exe.stat().st_mtime for d in deps):
        return exe
    cc = shutil.which("gcc") or shutil.which("clang")
    if not cc:
        raise unittest.SkipTest("no C compiler")
    r = subprocess.run([cc, "-O1", "-g", "-std=gnu17", "-Wall", "-Wextra", "-Werror", "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                        "-I", str(REPO / "user" / "bin" / "winrun"), *map(str, srcs), "-o", str(exe)], capture_output=True, text=True)
    if r.returncode:
        raise RuntimeError("build of petool failed:\n" + r.stdout + r.stderr)
    return exe


def petool(*args):
    r = subprocess.run([str(build_tool()), *map(str, args)], capture_output=True, text=True, timeout=600)
    assert r.returncode == 0, f"petool {args} crashed (status {r.returncode}):\n{r.stdout[-2000:]}\n{r.stderr[-4000:]}"
    return r.stdout


def readobj(path):
    """What llvm-readobj says about a file: (image base, entry, size of image, [sections], [(dll, name)], number of DIR64 relocations)."""
    rel = Path(path).relative_to(REPO).as_posix()
    r = subprocess.run([llvm("llvm-readobj"), "--file-headers", "--sections", "--coff-imports", "--coff-basereloc", rel], cwd=REPO, capture_output=True, text=True)
    assert r.returncode == 0, r.stderr
    t = r.stdout
    num = lambda k: int(re.search(rf"^\s*{k}: (\S+)", t, re.M).group(1), 0)
    secs = []
    for m in re.finditer(r"Name: (\S+) \(.*?\)\n\s*VirtualSize: (\S+)\n\s*VirtualAddress: (\S+)\n\s*RawDataSize: (\S+)\n\s*PointerToRawData: (\S+)\n(?:.*\n)*?\s*Characteristics \[ \((\S+)\)", t):
        secs.append((m.group(1), *(int(m.group(i), 0) for i in range(3, 1, -1)), int(m.group(5), 0), int(m.group(4), 0), int(m.group(6), 0)))
    imps = []
    for block in re.finditer(r"Import \{\n\s*Name: (\S+)\n(.*?)\n\s*\}", t, re.S):
        for s in re.finditer(r"Symbol: (\S+)", block.group(2)):
            imps.append((block.group(1), s.group(1)))
    relocs = len(re.findall(r"Type: DIR64", t))
    return num("ImageBase"), num("AddressOfEntryPoint"), num("SizeOfImage"), secs, imps, relocs


def parse_petool(text):
    base = entry = size = None
    secs, imps, relocs = [], [], None
    for line in text.splitlines():
        w = line.split()
        if w[0] == "base":
            base, entry, size = int(w[1], 16), int(w[3], 16), int(w[5], 16)
        elif w[0] == "section":
            secs.append((w[1], int(w[2], 16), int(w[3], 16), int(w[4], 16), int(w[5], 16), int(w[6], 16)))
        elif w[0] == "import":
            imps.append((w[1], w[2]))
        elif w[0] == "relocs":
            relocs = int(w[1])
        elif w[0] == "refused:":
            raise AssertionError("refused a valid program: " + line)
    return base, entry, size, secs, imps, relocs


class Fixture(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        build_programs()
        build_tool()


class CrossCheck(Fixture):
    def test_every_program_matches_llvm_readobj(self):
        """Image base, entry point, SizeOfImage, every section (RVA, VirtualSize, raw offset and size, characteristics), every import and the number of
        DIR64 relocations: the parser's view and llvm-readobj's are the same"""
        for n in NAMES:
            with self.subTest(n):
                exe = PROGS / f"{n}.exe"
                mine = parse_petool(petool(exe))
                theirs = readobj(exe)
                self.assertEqual(mine[:3], theirs[:3])
                self.assertEqual(mine[3], theirs[3])
                self.assertEqual(sorted(mine[4]), sorted(theirs[4]))
                self.assertEqual(mine[5], theirs[5])
                self.assertTrue(mine[3] and mine[4], "a test program without sections or imports")

    def test_reloc_has_relocations(self):
        """The relocation test program has DIR64 relocations at both bases (the loader test depends on it)"""
        for n in ("reloc", "reloc_low"):
            self.assertGreaterEqual(parse_petool(petool(PROGS / f"{n}.exe"))[5], 5)


class Fuzz(Fixture):
    def test_damaged_files_never_crash(self):
        """3000 damaged copies of each of three programs, fixed seeds: refused or loaded, never a crash or a sanitizer report; W4: 2000 of the programs with
        TLS, unwind data and exports (the TLS directory, every UNWIND_INFO and every export are read too)"""
        for n, seed, count in (("hello.exe", 1, 3000), ("heap.exe", 2, 3000), ("reloc.exe", 3, 3000), ("seh.exe", 4, 2000), ("tls.exe", 5, 2000),
                               ("helper.dll", 6, 2000)):
            with self.subTest(n):
                out = petool("--fuzz", PROGS / n, seed, count)
                m = re.match(r"accepted (\d+) refused (\d+)", out)
                self.assertTrue(m, out)
                self.assertGreater(int(m.group(2)), count // 3, "most damaged files should be refused")


# ---------------------------------------------------------------------- W4: the TLS directory, the unwind data, the exports, against llvm-readobj

W4_FILES = ["tls.exe", "seh.exe", "dlltest.exe", "helper.dll", "dynamic.dll", "fail.dll"]


def readobj_text(path, *flags):
    r = subprocess.run([llvm("llvm-readobj"), *flags, Path(path).relative_to(REPO).as_posix()], cwd=REPO, capture_output=True, text=True)
    assert r.returncode == 0, r.stderr
    return r.stdout


def petool_of(name):
    return petool("--dll", PROGS / name) if name.endswith(".dll") else petool(PROGS / name)


def readobj_unwind(path):
    """[(start, end, unwind info, (version, flags, prolog, frame register, frame offset, slots, handler), [code lines])] as llvm-readobj prints them"""
    t = readobj_text(path, "--unwind")
    funcs = []
    for b in re.finditer(r"RuntimeFunction \{\n\s*StartAddress: [^(\n]*\((0x[0-9A-F]+)\)\n\s*EndAddress: [^(\n]*\((0x[0-9A-F]+)\)\n"
                         r"\s*UnwindInfoAddress: [^(\n]*\((0x[0-9A-F]+)\)\n\s*UnwindInfo \{\n(.*?)\n    \}\n  \}", t, re.S):
        body = b.group(4)
        reg = re.search(r"FrameRegister: (?:\S+ \((0x[0-9A-F]+)\)|-)", body)
        off = re.search(r"FrameOffset: (0x[0-9A-F]+|-)", body).group(1)
        handler = re.search(r"Handler: [^(\n]*\((0x[0-9A-F]+)\)", body)
        info = (int(re.search(r"Version: (\d+)", body).group(1)), int(re.search(r"Flags \[ \((0x[0-9A-F]+)\)", body).group(1), 16),
                int(re.search(r"PrologSize: (\d+)", body).group(1)), int(reg.group(1), 16) if reg.group(1) else 0, 0 if off == "-" else int(off, 16),
                int(re.search(r"UnwindCodeCount: (\d+)", body).group(1)), int(handler.group(1), 16) if handler else None)
        codes = [c.strip() for c in re.findall(r"^\s+(0x[0-9A-F]{2}: .*)$", body, re.M)]
        funcs.append((int(b.group(1), 16), int(b.group(2), 16), int(b.group(3), 16), info, codes))
    return funcs


def petool_unwind(text):
    funcs = []
    for line in text.splitlines():
        w = line.split()
        if w[0] == "func":
            funcs.append([int(w[1], 16), int(w[2], 16), int(w[3], 16), None, []])
        elif w[0] == "unwind":
            funcs[-1][3] = (int(w[1]), int(w[2], 16), int(w[3]), int(w[4]), int(w[5], 16), int(w[6]), int(w[8], 16) if len(w) > 8 else None)
        elif w[0] == "uwcode":
            funcs[-1][4].append(line[len("uwcode "):])
    return [tuple(f) for f in funcs]


class W4(Fixture):
    def test_tls_directory_matches_llvm_readobj(self):
        """The TLS directory (template, index, callbacks, zero fill, characteristics) as pe_tls reads it after a move, and as llvm-readobj does"""
        for n in ("tls.exe", "dlltest.exe", "helper.dll", "dynamic.dll"):
            with self.subTest(n):
                m = re.search(r"^tls (\S+) (\S+) (\S+) (\S+) (\S+) (\S+) (\d+)$", petool_of(n), re.M)
                self.assertTrue(m, n)
                t = readobj_text(PROGS / n, "--coff-tls-directory")
                want = [int(re.search(rf"{k}: (0x[0-9A-F]+)", t).group(1), 16)
                        for k in ("StartAddressOfRawData", "EndAddressOfRawData", "AddressOfIndex", "AddressOfCallBacks", "SizeOfZeroFill")]
                want.append(int(re.search(r"Characteristics \[ \((0x[0-9A-F]+)\)", t).group(1), 16))
                self.assertEqual([int(x, 16) for x in m.groups()[:6]], want)
                self.assertEqual(int(m.group(7)), 1 if n.endswith(".exe") else 0, "the programs have one TLS callback, the DLLs none")

    def test_unwind_info_matches_llvm_readobj(self):
        """Every RUNTIME_FUNCTION of .pdata and its UNWIND_INFO (version, flags, prologue size, frame register and offset, every unwind code with its
        operand, the handler): uw_decode's view and llvm-readobj's are the same"""
        total = 0
        for n in W4_FILES:
            with self.subTest(n):
                mine, theirs = petool_unwind(petool_of(n)), readobj_unwind(PROGS / n)
                self.assertTrue(theirs, f"{n} has no unwind data")
                self.assertEqual(mine, theirs)
                total += len(theirs)
        self.assertGreater(total, 50)

    def test_exports_match_llvm_readobj(self):
        """pe_export by every ordinal and by every name gives the RVAs llvm-readobj lists (helper.dll's NONAME ordinal 7 included)"""
        for n in ("helper.dll", "dynamic.dll", "fail.dll"):
            with self.subTest(n):
                out = petool_of(n)
                t = readobj_text(PROGS / n, "--coff-exports")
                theirs = [(int(o), name, int(r, 16)) for o, name, r in re.findall(r"Export \{\n\s*Ordinal: (\d+)\n\s*Name: (\S*)\n\s*RVA: (0x[0-9A-F]+)", t)]
                self.assertTrue(theirs)
                self.assertEqual({int(o): int(r, 16) for o, r in re.findall(r"^export #(\d+) (0x[0-9a-f]+)$", out, re.M)}, {o: r for o, _, r in theirs})
                self.assertEqual({k: int(r, 16) for k, r in re.findall(r"^export (\w+) (0x[0-9a-f]+)$", out, re.M)}, {k: r for _, k, r in theirs if k})
        self.assertIn(7, [int(o) for o in re.findall(r"^export #(\d+)", petool_of("helper.dll"), re.M)])

    def test_unwind_semantics_selftest(self):
        """uw_unwind on a function written down from the specification's tables: from its body after a dynamic allocation (the frame register gives the
        frame), from two points of its prologue (the operations not yet done are left out), through a chained entry; damaged unwind info refused"""
        self.assertEqual(petool("--unwind-selftest").strip(), "unwind ok")

    def test_damaged_tls_directory(self):
        """A TLS directory whose AddressOfIndex is 0 is refused with its own reason"""
        b = bytearray((PROGS / "tls.exe").read_bytes())
        h = headers(b)
        rva = struct.unpack_from("<I", b, h["dirs"] + 8 * 9)[0]
        for i in range(h["nsec"]):
            s = h["sect"] + 40 * i
            vs, va, rs, rp = struct.unpack_from("<IIII", b, s + 8)
            if va <= rva < va + max(vs, rs):
                struct.pack_into("<Q", b, rp + rva - va + 16, 0)
        p = OUT / "edge.exe"
        p.write_bytes(bytes(b))
        last = petool(p).splitlines()[-1]
        self.assertTrue(last.startswith("refused: ") and "TLS index" in last, last)


# ---------------------------------------------------------------------- hand-made damage, from the specification's layout

def headers(b):
    """Offsets of the parts of a PE32+ file (the specification: e_lfanew at 0x3C, COFF header after the signature, the optional header after it)."""
    lfanew = struct.unpack_from("<I", b, 0x3C)[0]
    coff = lfanew + 4
    nsec, optsize = struct.unpack_from("<H", b, coff + 2)[0], struct.unpack_from("<H", b, coff + 16)[0]
    opt = coff + 20
    return {"lfanew": lfanew, "coff": coff, "opt": opt, "sect": opt + optsize, "nsec": nsec, "dirs": opt + 112}


class EdgeCases(Fixture):
    def refused(self, b, why):
        p = OUT / "edge.exe"
        p.write_bytes(bytes(b))
        out = petool(p)
        last = out.splitlines()[-1] if out else ""
        self.assertTrue(last.startswith("refused: "), out)
        self.assertIn(why, last)

    def base(self, name="hello"):
        return bytearray((PROGS / f"{name}.exe").read_bytes())

    def test_not_mz(self):
        b = self.base(); b[0] = ord("X")
        self.refused(b, "no MZ header")

    def test_lfanew_outside(self):
        b = self.base(); struct.pack_into("<I", b, 0x3C, len(b) - 2)
        self.refused(b, "e_lfanew")

    def test_wrong_machine(self):
        b = self.base(); h = headers(b); struct.pack_into("<H", b, h["coff"], 0x14C)
        self.refused(b, "not x86-64")

    def test_pe32_magic(self):
        b = self.base(); h = headers(b); struct.pack_into("<H", b, h["opt"], 0x10B)
        self.refused(b, "not PE32+")

    def test_gui_subsystem(self):
        b = self.base(); h = headers(b); struct.pack_into("<H", b, h["opt"] + 68, 2)
        self.refused(b, "GUI")

    def test_import_table_outside_the_file(self):
        b = self.base(); h = headers(b); struct.pack_into("<I", b, h["dirs"] + 8, 0x7FFF0000)
        self.refused(b, "data directory 1")

    def test_import_name_runs_off_the_image(self):
        """The DLL name's RVA at the last byte of the image: no terminator inside it"""
        b = self.base(); h = headers(b)
        imp = struct.unpack_from("<I", b, h["dirs"] + 8)[0]
        size = struct.unpack_from("<I", b, h["opt"] + 56)[0]
        # the import directory's file offset: the section that holds its RVA
        for i in range(h["nsec"]):
            s = h["sect"] + 40 * i
            vs, va, rs, rp = struct.unpack_from("<IIII", b, s + 8)
            if va <= imp < va + max(vs, rs):
                struct.pack_into("<I", b, rp + imp - va + 12, size - 1)
        self.refused(b, "DLL name")

    def test_section_over_the_headers(self):
        b = self.base(); h = headers(b); struct.pack_into("<I", b, h["sect"] + 20, 0)       # first section's PointerToRawData = 0
        self.refused(b, "overlaps the headers")

    def test_overlapping_sections(self):
        b = self.base(); h = headers(b)
        va0 = struct.unpack_from("<I", b, h["sect"] + 12)[0]
        struct.pack_into("<I", b, h["sect"] + 40 + 12, va0)                                    # second section at the first one's RVA
        self.refused(b, "overlaps")

    def test_size_of_image_too_big_and_too_small(self):
        b = self.base(); h = headers(b); size = struct.unpack_from("<I", b, h["opt"] + 56)[0]
        struct.pack_into("<I", b, h["opt"] + 56, size + 0x1000)
        self.refused(b, "SizeOfImage")
        struct.pack_into("<I", b, h["opt"] + 56, size - 0x1000)
        self.refused(b, "past SizeOfImage")

    def test_truncated_section_table(self):
        b = self.base(); h = headers(b)
        self.refused(b[:h["sect"] + 20], "section table")

    def test_raw_data_past_the_end(self):
        b = self.base()
        self.refused(b[:len(b) - 512], "past the end of the file")

    def test_relocation_outside_the_image(self):
        b = self.base("reloc"); h = headers(b)
        rva = struct.unpack_from("<I", b, h["dirs"] + 40)[0]
        for i in range(h["nsec"]):
            s = h["sect"] + 40 * i
            vs, va, rs, rp = struct.unpack_from("<IIII", b, s + 8)
            if va <= rva < va + max(vs, rs):
                struct.pack_into("<I", b, rp + rva - va, 0x7FFF000)                               # the first block's page RVA
        self.refused(b, "outside the image")

    def test_entry_outside_code(self):
        b = self.base(); h = headers(b); struct.pack_into("<I", b, h["opt"] + 16, 0x10)
        self.refused(b, "entry point")


# ---------------------------------------------------------------------- phase 2 of docs/UNIFIED_ROOT.md: the Windows view (user/bin/winrun/paths.c)

def build_pathtool():
    OUT.mkdir(parents=True, exist_ok=True)
    exe = OUT / "pathtool"
    srcs = [REPO / "user" / "bin" / "winrun" / "paths.c", REPO / "tests" / "win" / "pathtool.c"]
    deps = srcs + [REPO / "user" / "bin" / "winrun" / "winrun.h", REPO / "user" / "bin" / "winrun" / "pe.h"]
    if exe.exists() and all(d.stat().st_mtime <= exe.stat().st_mtime for d in deps):
        return exe
    cc = shutil.which("gcc") or shutil.which("clang")
    if not cc:
        raise unittest.SkipTest("no C compiler")
    # (-Wno-format-truncation: paths.c cuts its outputs to the caller's sizes with snprintf on purpose)
    r = subprocess.run([cc, "-O1", "-g", "-std=gnu17", "-Wall", "-Wextra", "-Wno-unused-parameter", "-Wno-format-truncation", "-Werror", "-fsanitize=address,undefined",
                        "-fno-sanitize-recover=all", "-I", str(REPO / "user" / "bin" / "winrun"), *map(str, srcs), "-o", str(exe)], capture_output=True, text=True)
    if r.returncode:
        raise RuntimeError("build of pathtool failed:\n" + r.stdout + r.stderr)
    return exe


def pathtool(*args, cwd=None):
    r = subprocess.run([str(build_pathtool()), *map(str, args)], capture_output=True, text=True, timeout=600, cwd=cwd)
    assert r.returncode == 0, f"pathtool {args[:3]} failed (status {r.returncode}):\n{r.stdout[-3000:]}\n{r.stderr[-4000:]}"
    return r.stdout


class WindowsView(unittest.TestCase):
    """paths.c on the host, under the address and undefined-behaviour sanitizers: GetFullPathName's 25 cases of the paths test program against what Windows 11
    printed (the PATHS text of tests/case_windows.py), the two directions of the mapping, every byte value in a name, random round trips and random input"""

    def test_full_paths_are_windows_11s(self):
        import tempfile
        text = (REPO / "tests" / "case_windows.py").read_text(encoding="utf-8")
        block = re.search(r'\nPATHS = """(.*?)"""', text, re.S).group(1).encode("utf-8").decode("unicode_escape")
        cases = re.findall(r"^full \[(.*)\]: \[(.*)\] length ok 1, part \[(.*)\]$", block, re.M)
        self.assertEqual(len(cases), 25)
        with tempfile.TemporaryDirectory() as tmp:
            run_in = Path(tmp) / "pathsrun"                               # the directory's name is part of the output ("C:" gives its last component)
            run_in.mkdir()
            out = pathtool("full", *[c[0] for c in cases], cwd=run_in).splitlines()
            cwd = "C:" + str(run_in).replace("/", "\\")
            for (name, want, part), got in zip(cases, out):
                with self.subTest(name):
                    m = re.match(r"^\[(.*)\] part \[(.*)\]$", got)
                    self.assertTrue(m, got)
                    self.assertEqual((m.group(1).replace(cwd, "<cwd>", 1), m.group(2)), (want, part))

    def test_both_directions(self):
        pairs = [("/HumanVillage/reimu/x.txt", "C:\\Users\\reimu\\x.txt"), ("/ScarletDevilMansion/windows/ProgramData/a", "C:\\ProgramData\\a"),
                 ("/ScarletDevilMansion/windows/system32", "C:\\Windows\\system32"), ("/opt/program-files-x86/App", "C:\\Program Files (x86)\\App"),
                 ("/opt/program-files", "C:\\Program Files"), ("/opt/program-filesX", "C:\\opt\\program-filesX"), ("/", "C:\\"),
                 ("/tmp/a:b/c.", "C:\\tmp\\a\uf03ab\\c\uf02e"), ("/HumanVillage", "C:\\Users")]
        self.assertEqual(pathtool("win", *[p[0] for p in pairs]).splitlines(), [p[1] for p in pairs])
        self.assertEqual(pathtool("native", *[p[1] for p in pairs]).splitlines(), [p[0] for p in pairs])
        more = [("c:\\USERS\\Reimu", "/HumanVillage/Reimu"), ("C:/Program Files (x86)/a", "/opt/program-files-x86/a"), ("D:\\x", "error 3"),
                ("\\\\server\\share\\x", "error 3"), ("nul", "device nul"), ("\\\\.\\COM1", "device COM1"), ("C:\\a\\b\\..\\c.", "/a/c"),
                ("\\\\?\\C:\\Windows\\x", "/ScarletDevilMansion/windows/x"), ("/HumanVillage/reimu/../reimu/./n.txt", "/HumanVillage/reimu/n.txt")]
        self.assertEqual(pathtool("native", *[p[0] for p in more]).splitlines(), [p[1] for p in more])

    def test_every_byte_of_a_name(self):
        self.assertEqual(pathtool("names").strip(), "names ok")

    def test_random_round_trips(self):
        self.assertEqual(pathtool("roundtrip", 7, 20000).strip(), "roundtrip ok")

    def test_random_input_never_crashes(self):
        self.assertEqual(pathtool("fuzz", 11, 20000).strip(), "fuzz ok")


if __name__ == "__main__":
    unittest.main()
