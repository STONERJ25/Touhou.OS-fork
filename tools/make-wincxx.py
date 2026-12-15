#!/usr/bin/env python3
"""Builds the C++ test programs of winrun (docs/WINDOWS.md, "C++ exceptions and RTTI") and records what Windows prints for them.

    python tools/make-wincxx.py              builds tests/win/cxxsrc/*.cpp -> build/wincxx/*.exe (never committed)
    python tools/make-wincxx.py --record     builds, runs every case on this PC's Windows 11 (its own vcruntime140.dll, vcruntime140_1.dll and
                                             ucrtbase.dll in C:\\Windows\\System32) and writes tests/win/cxxsrc/expected.json
    python tools/make-wincxx.py --check      builds, runs every case on Windows and compares with expected.json; then the same cases of the version 4
                                             copies (NAME4.exe), whose differences it lists

The programs are C++ without a standard library for --target=x86_64-pc-windows-msvc (clang emits the MSVC ABI's exception tables for
__CxxFrameHandler3 and its RTTI), on the mini C runtime of tests/win/crt and tests/win/cxxsrc/cxxsup.cpp, linked by lld-link against import libraries
that llvm-dlltool makes from tests/win/*.def. Each program is also written a second time with FH4 tables (NAME4.exe): tools/fh4conv.py turns clang's
FuncInfo into the compressed form of __CxxFrameHandler4 (vcruntime140_1.dll), which clang does not emit, so that Windows' own handler checks the
conversion and winrun's handler is tested with tables of that form: the same program, so the same expected output (expected.json has the version 3
runs only; --check shows that Windows 11's vcruntime140_1.dll prints exactly that for every case). NAME4c.exe is the same with catch funclets that return
the index of their continuation address, which the handler entry holds, as MSVC's do (fh4conv.py --continuations). Prints the paths it built, one per
line.
"""
import json
import os
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
SRC = Path("tests/win/cxxsrc")
CRT = Path("tests/win/crt")
OUT = Path("build/wincxx")
EXPECTED = SRC / "expected.json"
PROGRAMS = ["eh", "rtti"]
LIBS = ["kernel32", "vcruntime140", "vcruntime140_1", "ucrtbase"]
# every case: (name in expected.json, program, arguments)
RUNS = [("eh", "eh", []), ("rtti", "rtti", [])] + [(f"eh-{a}", "eh", [a]) for a in ("dtor", "noexcept", "direct", "returns", "unhandled", "rethrow")]


def tool(name):
    """The LLVM tool NAME: $LLVM_DIR, the usual Windows install (natively or under /mnt/c in WSL), then PATH."""
    cands = []
    if os.environ.get("LLVM_DIR"):
        cands.append(Path(os.environ["LLVM_DIR"]))
    cands += [Path(r"C:\Program Files\LLVM\bin"), Path("/mnt/c/Program Files/LLVM/bin")]
    for d in cands:
        for n in (name + ".exe", name):
            if (d / n).is_file():
                return str(d / n)
    p = shutil.which(name) or shutil.which(name + ".exe")
    if p:
        return p
    sys.exit(f"make-wincxx: cannot find {name} (install LLVM or set LLVM_DIR)")


def run(cmd):
    r = subprocess.run(cmd, cwd=ROOT, capture_output=True, text=True)
    if r.returncode:
        sys.exit("make-wincxx: failed: " + " ".join(str(c) for c in cmd) + "\n" + r.stdout + r.stderr)


def stale(out, deps):
    o = ROOT / out
    return not o.exists() or any((ROOT / d).stat().st_mtime > o.stat().st_mtime for d in deps)


def build():
    clang, lld, dlltool = tool("clang"), tool("lld-link"), tool("llvm-dlltool")
    (ROOT / OUT / "obj").mkdir(parents=True, exist_ok=True)
    me = Path("tools/make-wincxx.py")
    for lib in LIBS:
        d, l = Path("tests/win") / f"{lib}.def", OUT / f"{lib}.lib"
        if stale(l, [d]):
            run([dlltool, "-m", "i386:x86-64", "-d", d.as_posix(), "-l", l.as_posix()])
    cflags = ["--target=x86_64-pc-windows-msvc", "-ffreestanding", "-nostdinc", "-fno-builtin", "-fno-stack-protector", "-fasynchronous-unwind-tables",
              "-O1", "-Wall", "-Werror", "-I", CRT.as_posix()]
    crt = OUT / "obj" / "crt.obj"
    if stale(crt, [CRT / "crt.c", CRT / "crt.h", me]):
        run([clang, *cflags, "-c", (CRT / "crt.c").as_posix(), "-o", crt.as_posix()])
    cxxflags = ["--target=x86_64-pc-windows-msvc", "-x", "c++", "-std=c++17", "-ffreestanding", "-nostdinc", "-fno-builtin",
                "-fno-stack-protector", "-fasynchronous-unwind-tables", "-fexceptions", "-fcxx-exceptions", "-frtti", "-fno-threadsafe-statics", "-O1", "-Wall", "-Werror",
                "-Wno-unused-private-field", "-I", CRT.as_posix(), "-I", SRC.as_posix()]
    objs = {}
    for name in ["cxxsup"] + PROGRAMS:
        src, obj = SRC / f"{name}.cpp", OUT / "obj" / f"{name}.obj"
        if stale(obj, [src, SRC / "cxx.h", CRT / "crt.h", me]):
            run([clang, *cxxflags, "-c", src.as_posix(), "-o", obj.as_posix()])
        objs[name] = obj
    libs = [(OUT / f"{l}.lib").as_posix() for l in LIBS]
    built = []
    for name in PROGRAMS:
        exe = OUT / f"{name}.exe"
        if stale(exe, [objs[name], objs["cxxsup"], crt, *[OUT / f"{l}.lib" for l in LIBS]]):
            run([lld, "/nologo", "/nodefaultlib", "/entry:mainCRTStartup", "/subsystem:console", "/base:0x140000000", "/dynamicbase",
                 f"/out:{exe.as_posix()}", f"/map:{(OUT / 'obj' / (name + '.map')).as_posix()}", objs[name].as_posix(), objs["cxxsup"].as_posix(),
                 crt.as_posix(), *libs])
        built.append(exe)
        print(ROOT / exe)
        conv = Path("tools/fh4conv.py")
        for suffix, opts in (("4", []), ("4c", ["--continuations"])):     # 4c: catch funclets return an index of the continuations, as MSVC's do
            exe4 = OUT / f"{name}{suffix}.exe"
            if stale(exe4, [exe, conv]):
                run([sys.executable, conv.as_posix(), *opts, exe.as_posix(), (OUT / "obj" / f"{name}.map").as_posix(), exe4.as_posix()])
            built.append(exe4)
            print(ROOT / exe4)
    return built


def run_native(prog, args):
    """Runs a case on this PC's Windows: (standard output with LF line ends, the 32-bit exit code)"""
    r = subprocess.run([prog + ".exe", *args], executable=str(ROOT / OUT / f"{prog}.exe"), cwd=ROOT / OUT, capture_output=True, timeout=120)
    return r.stdout.decode("utf-8", "replace").replace("\r\n", "\n"), r.returncode & 0xFFFFFFFF


def main():
    build()
    if "--record" in sys.argv or "--check" in sys.argv:
        if sys.platform != "win32":
            sys.exit("make-wincxx: --record and --check run the programs on Windows")
        got = {}
        for name, prog, args in RUNS:
            out, code = run_native(prog, args)
            got[name] = {"program": prog, "args": args, "status": code, "stdout": out.split("\n")}
        if "--record" in sys.argv:
            (ROOT / EXPECTED).write_bytes((json.dumps(got, indent=1) + "\n").encode("utf-8"))
            print(f"recorded {len(got)} cases in {EXPECTED}")
        else:
            want = json.loads((ROOT / EXPECTED).read_text(encoding="utf-8"))
            bad = [n for n in got if got[n] != want.get(n)]
            for n in bad:
                print(f"{n}: differs from {EXPECTED}")
            print(f"{len(got) - len(bad)} of {len(got)} cases as recorded")
            for name, prog, args in [(n, p + v, a) for v in ("4", "4c") for n, p, a in RUNS]:     # the version 4 copies, against the same expectation
                out, code = run_native(prog, args)
                w = want[name]
                if out.split("\n") != w["stdout"] or code != w["status"]:
                    import difflib
                    bad.append(prog)
                    print(f"{prog} {' '.join(args)}: status {code:#x} (expected {w['status']:#x})")
                    for line in difflib.unified_diff(w["stdout"], out.split("\n"), "expected", f"{prog} on Windows", n=0, lineterm=""):
                        print("  " + line)
                else:
                    print(f"{prog} {' '.join(args)}: as expected")
            return 1 if bad else 0
    return 0


if __name__ == "__main__":
    sys.exit(main())
