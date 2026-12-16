"""mcc and mld for the kernel (self-hosting milestone M5, docs/SELFHOST.md): host tests, WSL or Linux.

  python tools/hosttest.py discover -s tests/host -p "test_mcc_kernel.py" -v

  NamedSections       __attribute__((section(...))) and used reach the object file (the kernel's INITCALL table), attributes written after a
                      declarator count (aligned(4096) page tables, aligned members), gcc's "section type conflict" is an error
  GeneralRegsOnly     -mgeneral-regs-only: a variadic prologue saves no %xmm register, floating point is an error, integer code is unchanged
  Differential        cleanup(fn) at block end, return, break, continue and in for-init clauses; __builtin_add/sub_overflow; __builtin_memcmp
                      and friends without a declaration; several function declarators in one declaration; member alignment: mcc's objects
                      linked against glibc print what gcc's build of the same file prints
  Refused             goto and statement expressions in the scope of a cleanup variable, local alignment above 16: clear errors
  LayoutLink          mld --layout: segments, section order and addresses, the layout's symbols, the entry, --ksyms (sorted, one per address,
                      the format kernel/ksyms.c reads), orphan sections and bad directives refused
  KernelLayoutInStep  user/bin/mcc/kernel.layout says what kernel/linker.ld says: the same symbols at the same places, the same inputs in the
                      same order, the same segments
"""
import os
import re
import shutil
import struct
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent.parent
MCC = ROOT / "build" / "host" / "mcc"
MLD = ROOT / "build" / "host" / "mld"
GCC = shutil.which("gcc")
ENV = dict(os.environ, MCC_ROOT=str(ROOT / "build" / "mcc-root"))
KFLAGS = ["-nostdinc", "-DKERNEL=1", "-mgeneral-regs-only", "-I", str(ROOT / "user" / "bin" / "mcc" / "include")]


def mcc(args, cwd):
    return subprocess.run([str(MCC), *map(str, args)], cwd=cwd, capture_output=True, text=True, env=ENV)


def mld(args, cwd):
    return subprocess.run([str(MLD), *map(str, args)], cwd=cwd, capture_output=True, text=True, env=ENV)


# ---- a small ELF64 reader (sections, symbols, relocations, program headers)

class Elf:
    def __init__(self, path):
        self.b = Path(path).read_bytes()
        b = self.b
        assert b[:4] == b"\x7fELF"
        (self.type, _, _, self.entry, self.phoff, self.shoff, _, _, self.phentsize, self.phnum, self.shentsize, self.shnum,
         self.shstrndx) = struct.unpack_from("<HHIQQQIHHHHHH", b, 16)
        self.sh = [struct.unpack_from("<IIQQQQIIQQ", b, self.shoff + i * 64) for i in range(self.shnum)]
        names = self.sh[self.shstrndx]
        self.names = [self._str(names[4] + s[0]) for s in self.sh]
        self.ph = [struct.unpack_from("<IIQQQQQQ", b, self.phoff + i * 56) for i in range(self.phnum)]

    def _str(self, off):
        return self.b[off:self.b.index(b"\0", off)].decode()

    def section(self, name):
        i = self.names.index(name)
        s = self.sh[i]
        return {"index": i, "type": s[1], "flags": s[2], "addr": s[3], "offset": s[4], "size": s[5], "align": s[8]}

    def has(self, name):
        return name in self.names

    def symbols(self):
        out = []
        for i, s in enumerate(self.sh):
            if s[1] != 2:
                continue
            strtab = self.sh[s[6]][4]
            for k in range(s[5] // 24):
                name, info, other, shndx, value, size = struct.unpack_from("<IBBHQQ", self.b, s[4] + k * 24)
                out.append({"name": self._str(strtab + name), "bind": info >> 4, "type": info & 15, "shndx": shndx, "value": value, "size": size})
        return out

    def sym(self, name):
        for s in self.symbols():
            if s["name"] == name:
                return s
        raise KeyError(name)

    def relocs(self, target):
        """[(offset, type, symbol name, addend)] of the RELA section that applies to `target`."""
        syms = self.symbols()
        ti = self.names.index(target)
        out = []
        for s in self.sh:
            if s[1] != 4 or s[7] != ti:
                continue
            for k in range(s[5] // 24):
                off, info, add = struct.unpack_from("<QQq", self.b, s[4] + k * 24)
                sym = syms[info >> 32]
                name = sym["name"] or self.names[sym["shndx"]]
                out.append((off, info & 0xffffffff, name, add))
        return out


SHF_WRITE, SHF_ALLOC, SHF_EXEC = 1, 2, 4
R_64 = 1


@unittest.skipUnless(MCC.exists(), "needs the host mcc (tools/mcc_host.sh)")
class Base(unittest.TestCase):
    def setUp(self):
        self.tmp = Path(tempfile.mkdtemp(prefix="mcc-kernel-"))

    def tearDown(self):
        shutil.rmtree(self.tmp, ignore_errors=True)

    def compile(self, src, *flags, name="t"):
        (self.tmp / f"{name}.c").write_text(src, newline="\n")
        r = mcc(["-c", *flags, f"{name}.c", "-o", f"{name}.o"], self.tmp)
        self.assertEqual(r.returncode, 0, r.stderr)
        return Elf(self.tmp / f"{name}.o")

    def refuse(self, src, *flags, want):
        (self.tmp / "bad.c").write_text(src, newline="\n")
        r = mcc(["-c", *flags, "bad.c", "-o", "bad.o"], self.tmp)
        self.assertNotEqual(r.returncode, 0, f"mcc accepted:\n{src}")
        self.assertIn(want, r.stderr)
        self.assertFalse((self.tmp / "bad.o").exists(), "a failed compile left an object")


INITCALL_SRC = r"""
typedef void (*initcall_t)(void);
#define INITCALL(fn) static const initcall_t __initcall_##fn __attribute__((used, section(".initcall"))) = fn
static int counter;
static void a_init(void) { counter += 1; }
static void b_init(void) { counter += 10; }
INITCALL(a_init);
INITCALL(b_init);
static int unused_static = 3;
static unsigned long long pt[512] __attribute__((aligned(4096)));
static char tail_byte;
__attribute__((section(".text.boot"))) int boot_fn(int x) { return x + 1; }
int other(void) __attribute__((section(".text.boot")));
int other(void) { return 7; }
__attribute__((section(".mydata"))) int md = 5;
const int ro __attribute__((section(".myro"))) = 9;
int zz __attribute__((section(".bss.zz")));
int filled __attribute__((section(".zeroed")));
struct S { char c; unsigned char fx[32] __attribute__((aligned(16))); };
struct S s_global;
int use(void) { return (int)pt[3] + counter + md + zz + ro + filled + tail_byte; }
"""


class NamedSections(Base):
    def test_initcall_table(self):
        e = self.compile(INITCALL_SRC, *KFLAGS)
        ic = e.section(".initcall")
        self.assertEqual(ic["flags"], SHF_ALLOC)
        self.assertEqual(ic["size"], 16)
        self.assertEqual(sorted((o, t, n) for o, t, n, a in e.relocs(".initcall")), [(0, R_64, "a_init"), (8, R_64, "b_init")])
        names = {s["name"] for s in e.symbols()}
        self.assertIn("__initcall_a_init", names, "used kept the static that nothing refers to")
        self.assertNotIn("unused_static", names, "an unused static without `used` is still dropped")

    def test_sections_and_flags(self):
        e = self.compile(INITCALL_SRC, *KFLAGS)
        tb = e.section(".text.boot")
        self.assertEqual(tb["flags"], SHF_ALLOC | SHF_EXEC)
        self.assertEqual({s["name"] for s in e.symbols() if s["shndx"] == tb["index"] and s["type"] == 2}, {"boot_fn", "other"})
        self.assertEqual(e.section(".mydata")["flags"], SHF_ALLOC | SHF_WRITE)
        self.assertEqual(e.section(".myro")["flags"], SHF_ALLOC)
        self.assertEqual(e.section(".bss.zz")["type"], 8, ".bss.* without an initializer is NOBITS")
        z = e.section(".zeroed")
        self.assertEqual((z["type"], z["size"]), (1, 4), "another name holds the zeros in the file")
        self.assertEqual(e.sym("md")["shndx"], e.section(".mydata")["index"])

    def test_alignment_after_declarators(self):
        e = self.compile(INITCALL_SRC, *KFLAGS)
        pt = e.sym("pt")
        self.assertEqual(pt["value"] % 4096, 0)
        self.assertGreaterEqual(e.section(".bss")["align"], 4096)
        self.assertEqual(e.sym("s_global")["size"], 48, "aligned(16) on a member moves it to offset 16")

    def test_section_type_conflict(self):
        self.refuse('__attribute__((section(".x"))) int v = 1;\n__attribute__((section(".x"))) int f(void) { return 0; }\n',
                    want="section type conflict")
        self.refuse('__attribute__((section(".y"))) int v = 1;\n__attribute__((section(".y"))) const int w = 2;\n', want="section type conflict")


VARIADIC = r"""
typedef __builtin_va_list va_list;
long sum(int n, ...) { va_list ap; __builtin_va_start(ap, n); long s = 0; for (int i = 0; i < n; i++) s += __builtin_va_arg(ap, long);
                       __builtin_va_end(ap); return s; }
"""


@unittest.skipUnless(shutil.which("objdump"), "needs objdump")
class GeneralRegsOnly(Base):
    def disasm(self, obj):
        return subprocess.run(["objdump", "-d", "-w", str(obj)], capture_output=True, text=True).stdout

    def test_variadic_prologue(self):
        self.compile(VARIADIC, name="plain")
        self.compile(VARIADIC, "-mgeneral-regs-only", name="kern")
        self.assertIn("movups", self.disasm(self.tmp / "plain.o"))
        d = self.disasm(self.tmp / "kern.o")
        self.assertNotIn("xmm", d)
        self.assertEqual(len(re.findall(r"mov\s+%r(di|si|dx|cx|8|9),-?0x[0-9a-f]+\(%rbp\)", d)), 6, d)

    def test_floating_point_refused(self):
        for src in ("double f(double x) { return x * 2; }\n", "int g(int i) { float f = i; return (int)f; }\n",
                    "void h(double); void k(void) { h(1.0); }\n"):
            self.refuse(src, "-mgeneral-regs-only", want="floating point is not allowed with -mgeneral-regs-only")
        # constant folding is not code: allowed
        self.compile("int sz = sizeof(double); int q = (int)(2.5 * 4);\nint f(void) { return (int)(1.5 * 2); }\n", "-mgeneral-regs-only")

    def test_integer_code_unchanged(self):
        src = "int f(int a, int b) { int s = 0; for (int i = a; i < b; i++) s += i * 3; return s; }\n"
        (self.tmp / "p").mkdir()
        (self.tmp / "k").mkdir()
        (self.tmp / "p" / "t.c").write_text(src, newline="\n")
        (self.tmp / "k" / "t.c").write_text(src, newline="\n")
        self.assertEqual(mcc(["-c", "t.c", "-o", "t.o"], self.tmp / "p").returncode, 0)
        self.assertEqual(mcc(["-c", "-mgeneral-regs-only", "t.c", "-o", "t.o"], self.tmp / "k").returncode, 0)
        self.assertEqual((self.tmp / "p" / "t.o").read_bytes(), (self.tmp / "k" / "t.o").read_bytes())


DIFF_SRC = r"""
#include <stdio.h>
#include <stddef.h>
static int depth;
static void bye(int *p) { printf("bye %d at depth %d\n", *p, depth); }
static void close_it(char **p) { printf("close %s\n", *p); }
static int f(int k) {
    int a __attribute__((cleanup(bye))) = 1;
    depth++;
    {
        int b __attribute__((cleanup(bye))) = 2;
        if (k == 0) return b * 10 + a;          /* the value first, then the cleanups: b, then a */
    }
    for (int i = 0; i < 4; i++) {
        int c __attribute__((cleanup(bye))) = 100 + i;
        if (i == 1) continue;
        if (i == 3) break;
        printf("loop %d\n", i);
    }
    for (int j __attribute__((cleanup(bye))) = 50; j < 52; j++) printf("for %d\n", j);
    switch (k) {
    case 2: {
        int d __attribute__((cleanup(bye))) = 7;
        printf("case 2\n");
        break;
    }
    default:
        break;
    }
    depth--;
    return a + k;
}
static void g(void) {
    char *name __attribute__((cleanup(close_it))) = "file";
    printf("in g\n");
}
long f1(int), f2(int), v3 = 5;
long f1(int x) { return x + v3; }
long f2(int x) { return x * 2; }
struct M { char c; unsigned char fx[32] __attribute__((aligned(16))); int tail; };
/* __builtin_frame_address/return_address(N) walk N saved frame pointers (gcc -O0 keeps them too) */
__attribute__((noinline)) static int walk(void) {
    void **f0 = __builtin_frame_address(0), **f1 = __builtin_frame_address(1);
    return (f1 == (void **)f0[0]) + 2 * (__builtin_return_address(0) == f0[1]) + 4 * (__builtin_return_address(1) == f1[1]);
}
__attribute__((noinline)) static int walk_outer(void) { return walk(); }
int main(void) {
    printf("f(0) = %d\n", f(0));
    printf("f(2) = %d\n", f(2));
    g();
    long r;
    int o;                                     /* (the flag first: the order a call evaluates its arguments in is unspecified) */
    o = __builtin_add_overflow(0x7fffffffffffffffL, 1L, &r); printf("%d %ld\n", o, r);
    o = __builtin_add_overflow(-5L, 3L, &r); printf("%d %ld\n", o, r);
    o = __builtin_sub_overflow((long)(-0x7fffffffffffffffL - 1), 1L, &r); printf("%d %ld\n", o, r);
    o = __builtin_sub_overflow(-3L, -5L, &r); printf("%d %ld\n", o, r);
    unsigned long u;
    o = __builtin_add_overflow(0xfffffffffffffff0UL, 0x20UL, &u); printf("%d %lu\n", o, u);
    o = __builtin_sub_overflow(3UL, 5UL, &u); printf("%d %lu\n", o, u);
    o = __builtin_add_overflow(3UL, 5UL, &u); printf("%d %lu\n", o, u);
    int i32;
    o = __builtin_add_overflow(2000000000, 2000000000, &i32); printf("%d %d\n", o, i32);
    o = __builtin_sub_overflow(-2000000000, 2000000000, &i32); printf("%d %d\n", o, i32);
    unsigned char uc;
    o = __builtin_add_overflow(200, 100, &uc); printf("%d %d\n", o, uc);
    o = __builtin_sub_overflow(1, 2, &uc); printf("%d %d\n", o, uc);
    o = __builtin_add_overflow(100, 100, &uc); printf("%d %d\n", o, uc);
    char a[16] = "gensokyo", b[16] = "gensokyo";
    printf("%d %d\n", __builtin_memcmp(a, b, 16) == 0, __builtin_memcmp(a, "gensokyp", 8) < 0);
    __builtin_memset(a, 'x', 3);
    printf("%.8s %d\n", a, (int)__builtin_strlen(b));
    printf("%ld %ld %zu %zu\n", f1(1), f2(4), offsetof(struct M, fx), sizeof(struct M));
    printf("frame walk %d\n", walk_outer());
    return 0;
}
"""


@unittest.skipUnless(MCC.exists() and GCC, "needs the host mcc and gcc")
class Differential(Base):
    def test_against_gcc(self):
        (self.tmp / "d.c").write_text(DIFF_SRC, newline="\n")
        inc = ["-I", str(ROOT / "user" / "libc" / "include"), "-I", str(ROOT / "user" / "bin" / "mcc" / "include")]
        r = mcc(["-c", *inc, "d.c", "-o", "d.o"], self.tmp)
        self.assertEqual(r.returncode, 0, r.stderr)
        r = subprocess.run([GCC, "-no-pie", "-o", "d.mcc", "d.o"], cwd=self.tmp, capture_output=True, text=True)
        self.assertEqual(r.returncode, 0, r.stderr)
        r = subprocess.run([GCC, "-w", "-O0", "-o", "d.gcc", "d.c"], cwd=self.tmp, capture_output=True, text=True)
        self.assertEqual(r.returncode, 0, r.stderr)
        a = subprocess.run([str(self.tmp / "d.mcc")], capture_output=True, text=True, timeout=20)
        b = subprocess.run([str(self.tmp / "d.gcc")], capture_output=True, text=True, timeout=20)
        self.assertEqual((a.returncode, a.stdout), (b.returncode, b.stdout))
        self.assertIn("bye 2 at depth 1\nbye 1 at depth 1\nf(0) = 21", a.stdout)


class Refused(Base):
    def test_cleanup_limits(self):
        self.refuse("void c(int *p);\nint f(int k) { int a __attribute__((cleanup(c))) = 1; if (k) goto out; a++; out: return a; }\n",
                    want="goto in the scope of a variable with a cleanup attribute")
        self.refuse("void c(int *p);\nint f(void) { return ({ int a __attribute__((cleanup(c))) = 1; a; }); }\n",
                    want="cleanup attribute in a statement expression")
        self.refuse("int f(void) { int a __attribute__((cleanup(nosuch))) = 1; return a; }\n", want="cleanup argument is not a function")

    def test_local_alignment(self):
        self.refuse("int f(void) { char b[64] __attribute__((aligned(64))); b[0] = 1; return b[0]; }\n", want="alignment of a local variable above 16")
        self.compile("int f(void) { char b[64] __attribute__((aligned(16))); b[0] = 1; return b[0]; }\n")


LAYOUT = """# a test layout
entry  go
base   0xFFFFFFFF80000000
symbol img_start
segment text rx
section .text 4096
symbol t_start
input  .text .text.*
align  4096
symbol t_end
segment ro r
section .rodata 4096
input  .rodata .rodata.*
align  8
symbol tab_start
input  .tab
symbol tab_end
segment rw rw
section .data 4096
input  .data
section .bss
symbol b_start
input  .bss COMMON
align  4096
symbol b_end
symbol img_end
"""

OBJ_A = r"""
typedef void (*fn_t)(void);
void helper(void);
static void one(void) { }
static const fn_t tab_one __attribute__((used, section(".tab"))) = one;
extern char t_start[], t_end[], tab_start[], tab_end[], b_start[], b_end[], img_end[];
int counter = 3;
static char big[10000];
const char *msg = "hello";
void go(void) { helper(); counter += (int)(tab_end - tab_start) + big[5]; }
"""
OBJ_B = r"""
typedef void (*fn_t)(void);
static void two(void) { }
static const fn_t tab_two __attribute__((used, section(".tab"))) = two;
void helper(void) { }
long other_data[3] = {1, 2, 3};
"""


@unittest.skipUnless(MLD.exists(), "needs the host mld")
class LayoutLink(Base):
    def build(self, layout=LAYOUT, extra=()):
        (self.tmp / "k.layout").write_text(layout, newline="\n")
        (self.tmp / "a.c").write_text(OBJ_A, newline="\n")
        (self.tmp / "b.c").write_text(OBJ_B, newline="\n")
        for n in ("a", "b"):
            r = mcc(["-c", *KFLAGS, f"{n}.c", "-o", f"{n}.o"], self.tmp)
            self.assertEqual(r.returncode, 0, r.stderr)
        return mld(["--layout", "k.layout", "--ksyms", "k.ksyms", "-o", "k.elf", "a.o", "b.o", *extra], self.tmp)

    def test_layout(self):
        r = self.build()
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        e = Elf(self.tmp / "k.elf")
        base = 0xFFFFFFFF80000000
        self.assertEqual(e.type, 2)
        self.assertEqual(e.entry, e.sym("go")["value"])
        loads = [p for p in e.ph if p[0] == 1]
        self.assertEqual([p[1] for p in loads], [5, 4, 6], "R-X, R--, RW-")
        for p in loads:
            self.assertEqual(p[3] % 4096, 0)
            self.assertEqual(p[2] % 4096, p[3] % 4096, "file offset congruent with the address")
        text, ro, data, bss = (e.section(n) for n in (".text", ".rodata", ".data", ".bss"))
        self.assertEqual(text["addr"], base)
        self.assertEqual(e.sym("img_start")["value"], base)
        self.assertEqual(e.sym("t_start")["value"], base)
        self.assertEqual(e.sym("t_end")["value"], ro["addr"])
        self.assertEqual(e.sym("t_end")["value"] % 4096, 0)
        self.assertEqual(e.sym("tab_end")["value"] - e.sym("tab_start")["value"], 16, "both .tab entries, a.o's first")
        self.assertEqual(bss["type"], 8)
        self.assertEqual(loads[2][5], data["size"], "file size: .data only")
        self.assertEqual(loads[2][6], bss["addr"] + bss["size"] - data["addr"], "memory size: .data and .bss")
        self.assertEqual(e.sym("b_end")["value"] % 4096, 0)
        self.assertEqual(e.sym("img_end")["value"], e.sym("b_end")["value"])
        self.assertTrue(e.sym("b_start")["value"] <= e.sym("big")["value"] < e.sym("b_end")["value"])
        # the .tab words point at one and two, in object order
        tab = e.sym("tab_start")["value"]
        off = ro["offset"] + (tab - ro["addr"])
        p1, p2 = struct.unpack_from("<QQ", e.b, off)
        self.assertEqual((p1, p2), (e.sym("one")["value"], e.sym("two")["value"]))
        # --ksyms: code symbols, sorted, one per address
        blob = (self.tmp / "k.ksyms").read_bytes()
        n = struct.unpack_from("<I", blob)[0]
        ents = [struct.unpack_from("<QII", blob, 8 + 16 * i) for i in range(n)]
        names = blob[8 + 16 * n:]
        got = [(a, names[o:names.index(b"\0", o)].decode()) for a, o, _ in ents]
        self.assertEqual([a for a, _ in got], sorted({a for a, _ in got}))
        byname = {nm: a for a, nm in got}
        for f in ("go", "helper", "two"):
            self.assertEqual(byname.get(f), e.sym(f)["value"], f)
        self.assertIn(e.sym("one")["value"], {a for a, _ in got}, "one (at the start of .text, where img_start wins the name)")
        self.assertNotIn("counter", byname)
        self.assertEqual(got[0], (base, "img_start"), "a layout symbol right before .text counts as text, and wins its address by name")

    def test_orphans_and_mistakes(self):
        r = self.build(LAYOUT.replace("input  .tab\n", ""))
        self.assertNotEqual(r.returncode, 0)
        self.assertIn("section .tab is not placed by the layout", r.stderr)
        r = self.build(LAYOUT.replace("segment ro r", "segment ro rq"))
        self.assertNotEqual(r.returncode, 0)
        self.assertIn("k.layout:11: not a layout directive", r.stderr)
        r = self.build(LAYOUT + "symbol counter\n")
        self.assertNotEqual(r.returncode, 0)
        self.assertIn("'counter' is defined by the layout and by", r.stderr)


KERNEL_SAMPLE = ["kernel/lib/printf.c", "kernel/lib/string.c", "kernel/mm/heap.c", "kernel/drivers/ahci.c", "kernel/sys/syscalls.c",
                 "kernel/arch/x86_64/trap.c", "kernel/fs/ntfs_core.c", "kernel/net/ip6_proto.c"]


@unittest.skipUnless(MCC.exists() and shutil.which("objdump"), "needs the host mcc and objdump")
class CodeModel(Base):
    """What the kernel's code model and -mno-red-zone ask of mcc's code, checked on real kernel files: nothing is stored below %rsp (an
    interrupt on the same stack would overwrite it), no relocation needs the low 2 GiB (R_X86_64_32/32S: the kernel lives in the top 2 GiB,
    mcc is RIP-relative or 64-bit absolute), and no %xmm register is touched."""

    def test_kernel_files(self):
        bad = []
        for src in KERNEL_SAMPLE:
            obj = self.tmp / (Path(src).name + ".o")
            r = mcc(["-c", "-nostdinc", "-DKERNEL=1", "-mgeneral-regs-only", "-I", "kernel/include", "-I", "shared", "-I", "user/bin/mcc/include",
                     src, "-o", str(obj)], ROOT)
            self.assertEqual(r.returncode, 0, f"{src}: {r.stderr}")
            d = subprocess.run(["objdump", "-d", "-w", "-r", str(obj)], capture_output=True, text=True).stdout
            for line in d.splitlines():
                if re.search(r"-0x[0-9a-f]+\(%rsp\)", line):
                    bad.append(f"{src}: below %rsp: {line.strip()}")
                if re.search(r"R_X86_64_(32|32S|16|8)\b", line):
                    bad.append(f"{src}: low-2-GiB relocation: {line.strip()}")
                if "%xmm" in line or "%st" in line:
                    bad.append(f"{src}: floating point register: {line.strip()}")
        self.assertFalse(bad, "\n".join(bad[:20]))


class KernelLayoutInStep(unittest.TestCase):
    """kernel/linker.ld and user/bin/mcc/kernel.layout describe the same image: the symbols the script assigns, the inputs it takes, the
    segments, in the same order."""

    @staticmethod
    def from_linker_ld():
        text = (ROOT / "kernel" / "linker.ld").read_text()
        text = re.sub(r"/\*.*?\*/", "", text, flags=re.S)
        body = text[text.index("SECTIONS"):text.index("/DISCARD/")]  # (what the script throws away mld drops by itself)
        events = []
        for m in re.finditer(r"(\w+)\s*=\s*\.\s*;|KEEP\(\*\(([^)]*)\)\)|\*\(([^)]*)\)|\}\s*:(\w+)", body):
            if m.group(1):
                events.append(("symbol", m.group(1)))
            elif m.group(2) or m.group(3):
                pats = (m.group(2) or m.group(3)).split()
                if events and events[-1][0] == "input" and "COMMON" in pats:
                    events[-1] = ("input", events[-1][1] + tuple(pats))
                else:
                    events.append(("input", tuple(pats)))
        segs = re.findall(r"(\w+)\s+PT_LOAD\s+FLAGS\((\d)\)", text)
        return events, segs, re.search(r"ENTRY\((\w+)\)", text).group(1)

    @staticmethod
    def from_layout():
        events, segs, entry = [], [], None
        for line in (ROOT / "user" / "bin" / "mcc" / "kernel.layout").read_text().splitlines():
            w = line.split("#")[0].split()
            if not w:
                continue
            if w[0] == "symbol":
                events.append(("symbol", w[1]))
            elif w[0] == "input":
                events.append(("input", tuple(w[1:])))
            elif w[0] == "segment":
                segs.append((w[1], str((4 if "r" in w[2] else 0) | (2 if "w" in w[2] else 0) | (1 if "x" in w[2] else 0))))
            elif w[0] == "entry":
                entry = w[1]
        return events, segs, entry

    def test_in_step(self):
        a, b = self.from_linker_ld(), self.from_layout()
        self.assertEqual(a[2], b[2], "entry")
        self.assertEqual(a[1], b[1], "segments and their flags")
        self.assertEqual(a[0], b[0], "symbols and inputs, in order")


if __name__ == "__main__":
    unittest.main()
