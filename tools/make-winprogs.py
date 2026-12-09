#!/usr/bin/env python3
"""Builds the Windows test programs of winrun (docs/WINDOWS.md) with the LLVM tools: tests/win/src/*.c -> build/winprogs/*.exe.

    python tools/make-winprogs.py          (on Windows, or inside WSL: then the Windows LLVM under /mnt/c is used)

Each program is freestanding C for --target=x86_64-pc-windows-msvc (no C runtime, no system headers: tests/win/src/win.h declares what they call), linked
by lld-link against import libraries that llvm-dlltool makes from tests/win/*.def. The outputs are never committed (tests/host/test_machine_tools.py fails
when an .exe is tracked). Prints the paths it built, one per line. The tools run with the repository as working directory and relative paths, which works
for the Windows executables both natively and through WSL's interop.
"""
import os
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
SRC = Path("tests/win/src")
OUT = Path("build/winprogs")

# program -> (image base, extra import libraries)
PROGRAMS = {
    "hello": (0x140000000, []),
    "exitcode": (0x140000000, []),
    "args": (0x140000000, []),
    "heap": (0x140000000, []),
    "unused_import": (0x140000000, []),
    "called_import": (0x140000000, []),
    "reloc": (0x140000000, []),
    "reloc_low": (0x400000, []),          # reloc.c again, at the address of winrun's own program: winrun has to move it
    "otherdll": (0x140000000, ["gdi32"]),
    "files": (0x140000000, []),
    "mscrt": (0x140000000, ["msvcrt"]),  # windows-proc: msvcrt.dll as MinGW programs call it (the system's on Windows, the built-in one under winrun)
}
SOURCE = {"reloc_low": "reloc"}
CRT = Path("tests/win/crt")
CRT_SRC = Path("tests/win/crtsrc")
CRT_PROGRAMS = ["fizzbuzz", "sort", "strings", "deep", "checksum", "teb", "fsops", "threads", "sysfiles"]
# W4: programs with more than the mini C runtime: name -> (extra objects of tests/win/crt, extra import libraries)
W4_PROGRAMS = {
    "tls": (["tlssup"], []),
    "seh": ([], ["ntdll"]),
    "dlltest": (["tlssup"], ["helper"]),
    "paths": ([], ["shell32", "ole32"]),
    "view": ([], []),
    "moves": ([], []),
    "console": ([], ["ntdll"]),           # windows-console: the C runtime's kernel32 calls, RtlUnwindEx's consolidation and longjmp, the stack overflow
    "spawn": ([], []),                    # windows-proc: CreateProcessW, pipes, exit codes, jobs
}
# W4: the test DLLs (tests/win/dllsrc, freestanding, DllMain is the entry): name -> (base, extra objects of tests/win/crt, more lld-link options). All at
# one base: whichever is loaded second has to be moved. lld-link writes the import library NAME.lib next to NAME.dll.
DLL_SRC = Path("tests/win/dllsrc")
DLLS = {
    "helper": (0x180000000, ["tlssup"], ["/export:helper_secret,@7,NONAME"]),
    "dynamic": (0x180000000, ["tlssup"], ["/export:dynamic_ordinal,@3,NONAME"]),
    "fail": (0x180000000, [], []),
}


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
    sys.exit(f"make-winprogs: cannot find {name} (install LLVM or set LLVM_DIR)")


def run(cmd):
    r = subprocess.run(cmd, cwd=ROOT, capture_output=True, text=True)
    if r.returncode:
        sys.exit("make-winprogs: failed: " + " ".join(cmd) + "\n" + r.stdout + r.stderr)


def stale(out, deps):
    o = ROOT / out
    return not o.exists() or any((ROOT / d).stat().st_mtime > o.stat().st_mtime for d in deps)


def main():
    clang, lld, dlltool = tool("clang"), tool("lld-link"), tool("llvm-dlltool")
    (ROOT / OUT / "obj").mkdir(parents=True, exist_ok=True)
    for lib in ("kernel32", "gdi32", "ntdll", "shell32", "ole32", "msvcrt"):
        d, l = Path("tests/win") / f"{lib}.def", OUT / f"{lib}.lib"
        if stale(l, [d]):
            run([dlltool, "-m", "i386:x86-64", "-d", d.as_posix(), "-l", l.as_posix()])
    for name, (base, libs) in PROGRAMS.items():
        src = SRC / f"{SOURCE.get(name, name)}.c"
        obj = OUT / "obj" / f"{name}.obj"
        exe = OUT / f"{name}.exe"
        if stale(obj, [src, SRC / "win.h", Path("tools/make-winprogs.py")]):
            run([clang, "--target=x86_64-pc-windows-msvc", "-ffreestanding", "-nostdinc", "-fno-builtin", "-fno-stack-protector", "-mno-stack-arg-probe",
                 "-O1", "-Wall", "-Werror", "-c", src.as_posix(), "-o", obj.as_posix()])
        if stale(exe, [obj, OUT / "kernel32.lib"]):
            run([lld, "/nologo", "/nodefaultlib", "/entry:start", "/subsystem:console", f"/base:{base:#x}", "/fixed:no", "/dynamicbase",
                 f"/out:{exe.as_posix()}", obj.as_posix(), (OUT / "kernel32.lib").as_posix(), *[(OUT / f"{l}.lib").as_posix() for l in libs]])
        print(ROOT / exe)
    # W2: C programs with main(argc, argv) on the mini C runtime (tests/win/crt): the compiler's stack probes stay on (__chkstk is the runtime's).
    # W4: -fasynchronous-unwind-tables, because -ffreestanding turns clang's unwind tables off: without it only the functions with a __try get .pdata,
    # and every other frame looks like a leaf to an unwinder (Windows' own crashed in the seh test program that way). Every real x64 program has them.
    crt_obj = OUT / "obj" / "crt.obj"
    flags = ["--target=x86_64-pc-windows-msvc", "-ffreestanding", "-nostdinc", "-fno-builtin", "-fno-stack-protector", "-fasynchronous-unwind-tables", "-O1",
             "-Wall", "-Werror", "-I", CRT.as_posix()]
    if stale(crt_obj, [CRT / "crt.c", CRT / "crt.h", Path("tools/make-winprogs.py")]):
        run([clang, *flags, "-c", (CRT / "crt.c").as_posix(), "-o", crt_obj.as_posix()])

    def crt_extra(e):
        eo = OUT / "obj" / f"crt_{e}.obj"
        if stale(eo, [CRT / f"{e}.c", CRT / "crt.h", Path("tools/make-winprogs.py")]):
            run([clang, *flags, "-c", (CRT / f"{e}.c").as_posix(), "-o", eo.as_posix()])
        return eo

    for name, (base, extra, opts) in DLLS.items():
        src = DLL_SRC / f"{name}.c"
        obj = OUT / "obj" / f"dll_{name}.obj"
        dll = OUT / f"{name}.dll"
        extra_objs = [crt_extra(e) for e in extra]
        if stale(obj, [src, DLL_SRC / "dll.h", Path("tools/make-winprogs.py")]):
            run([clang, *flags, "-I", DLL_SRC.as_posix(), "-c", src.as_posix(), "-o", obj.as_posix()])
        if stale(dll, [obj, *extra_objs, OUT / "kernel32.lib"]):
            run([lld, "/nologo", "/nodefaultlib", "/dll", "/entry:DllMain", f"/base:{base:#x}", "/dynamicbase", *opts, f"/out:{dll.as_posix()}",
                 obj.as_posix(), *[o.as_posix() for o in extra_objs], (OUT / "kernel32.lib").as_posix()])
        print(ROOT / dll)

    for name in CRT_PROGRAMS + list(W4_PROGRAMS):
        extra, libs = W4_PROGRAMS.get(name, ([], []))
        src = CRT_SRC / f"{name}.c"
        obj = OUT / "obj" / f"crt_{name}.obj"
        exe = OUT / f"{name}.exe"
        extra_objs = [crt_extra(e) for e in extra]
        if stale(obj, [src, CRT / "crt.h", Path("tools/make-winprogs.py")]):
            run([clang, *flags, "-c", src.as_posix(), "-o", obj.as_posix()])
        libfiles = [OUT / "kernel32.lib", *[OUT / f"{l}.lib" for l in libs]]
        if stale(exe, [obj, crt_obj, *extra_objs, *libfiles]):
            run([lld, "/nologo", "/nodefaultlib", "/entry:mainCRTStartup", "/subsystem:console", "/base:0x140000000", "/dynamicbase",
                 f"/out:{exe.as_posix()}", obj.as_posix(), crt_obj.as_posix(), *[o.as_posix() for o in extra_objs], *[l.as_posix() for l in libfiles]])
        print(ROOT / exe)
    return 0


if __name__ == "__main__":
    sys.exit(main())
