#!/usr/bin/env python3
"""The kernel built by TouhouOS's own toolchain: mcc compiles the C files, mas assembles the .asm files, mld links them with the layout
user/bin/mcc/kernel.layout (kernel/linker.ld in mld's words).  Self-hosting milestone M5 (docs/SELFHOST.md).

  python tools/mcc_kernel.py                          everything by mcc, mas and mld  -> build/mcc-kernel/kernel.elf (+ esp/ to boot it)
  python tools/mcc_kernel.py --mcc kernel/lib,kernel/mm   only those directories by mcc; the other C files are clang's objects of the
                                                      normal build (build/obj/kernel), so a kernel that fails shows where
  python tools/mcc_kernel.py --mcc none --asm nasm    clang's and NASM's objects linked by mld: the linker alone
  python tools/mcc_kernel.py --list                   what would be built by what, nothing else
  python tools/mcc_kernel.py --epoch 1765843200       __DATE__/__TIME__ of that moment (SOURCE_DATE_EPOCH): the same sources give the same bytes
  python tools/mcc_kernel.py --out build/k2           another output folder (default build/mcc-kernel)
  python tools/mcc_kernel.py --guest-tree [DIR]       also write what a TouhouOS guest needs to build the same kernel itself: the sources, a
                                                      Makefile for its make (mmake), and NASM's objects for the .asm files mas cannot do yet

The host tools are the Linux build of mcc/mas (tools/mcc_host.sh, through WSL on Windows: tools/wslcap.py), so `python tools/build.py`
must have run first (clang's objects, the ESP, the system root).  The link is done twice, as tools/build.py does it: the first link
writes the backtrace table (mld --ksyms), ksyms.asm includes it (incbin), the second link embeds it; .ksyms is the last section, so
nothing moves, and the tool checks that the second link's table equals the first's.

Results in build/mcc-kernel/ (or --out): kernel.elf, esp/ (a copy of build/esp with that kernel: tests/case_selfhost_kernel.py boots it),
report.json (what was built by what, sizes, times inside WSL), obj/, gen/, build.sh (the one script WSL runs: one wait for tools/wslcap.py's
lock).
"""
import argparse
import json
import os
import shutil
import struct
import sys
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "tools"))
sys.path.insert(0, str(ROOT / "tests"))
import mcc_util as U  # noqa: E402

BUILD = ROOT / "build"
OUT = BUILD / "mcc-kernel"
LAYOUT = ROOT / "user" / "bin" / "mcc" / "kernel.layout"
CLANG_OBJ = BUILD / "obj" / "kernel"

# The kernel's flags in mcc's terms (tools/build.py KERNEL_CFLAGS): no default headers but the compiler's own (stddef.h, stdarg.h ...),
# no SSE.  -mno-red-zone, -mcmodel=kernel and -ffreestanding need nothing from mcc and are passed for the record.
MCC_FLAGS = ["-c", "-nostdinc", "-DKERNEL=1", "-mgeneral-regs-only", "-mno-red-zone", "-mcmodel=kernel", "-ffreestanding",
             "-I", "kernel/include", "-I", "shared", "-I", "user/bin/mcc/include"]


def rel(p):
    return str(Path(p).resolve().relative_to(ROOT)).replace("\\", "/")


def sources():
    """The kernel's sources in the order tools/build.py links them: kernel/**/*.c, shared/*.c, then kernel/**/*.asm."""
    c = sorted((ROOT / "kernel").glob("**/*.c")) + sorted((ROOT / "shared").glob("*.c"))
    a = sorted((ROOT / "kernel").glob("**/*.asm"))
    return c, a


def wanted(src, dirs):
    """Is this C file compiled by mcc?  dirs: None = all, [] = none, else directory prefixes (kernel/lib, kernel/mm/heap.c ...)."""
    if dirs is None:
        return True
    r = rel(src)
    return any(r == d or r.startswith(d.rstrip("/") + "/") for d in dirs)


def run_wsl(args, **kw):
    import wslcap
    return wslcap.run(args, cwd=ROOT, capture_output=True, text=True, errors="replace", **kw)


def obj_of(src):
    return OUT / "obj" / (rel(src) + ".o")


def clang_obj_of(src):
    return CLANG_OBJ / (rel(src) + ".o")


def mld_line(objs, out, ksyms):
    return ["build/host/mld", "--layout", rel(LAYOUT), "--ksyms", rel(ksyms), "-o", rel(out)] + [rel(o) for o in objs]



GUEST_OUT = "/tmp/kbuild"


def guest_tree(fallback, out=GUEST_OUT):
    """What a guest needs to build this kernel with its own mcc, mas, mld and make: {path in the tree: bytes}.  The tree's root plays the
    checkout's root (the same relative paths, so __FILE__ and the objects come out as on the host); `make OUT=...` in it writes
    OUT/kernel.elf.  `fallback`: the .asm files mas cannot assemble yet, shipped as NASM's objects (prebuilt/...)."""
    csrc, asrc = sources()
    files = {}
    for base, pats in (("kernel", ("**/*.c", "**/*.h", "**/*.asm", "**/*.inc")), ("shared", ("*.c", "*.h")), ("user/bin/mcc/include", ("*.h",))):
        for pat in pats:
            for p in sorted((ROOT / base).glob(pat)):
                files[rel(p)] = p.read_bytes()
    files[rel(LAYOUT)] = LAYOUT.read_bytes()
    files["empty-ksyms.bin"] = struct.pack("<II", 0, 0)
    fb = {rel(s) for s in fallback}
    for s in fallback:
        files["prebuilt/" + rel(s) + ".o"] = clang_obj_of(s).read_bytes()
    objs = [f"$(OUT)/{rel(s)}.o" for s in csrc + asrc]
    dirs = sorted({str(Path(rel(s)).parent).replace(chr(92), "/") for s in csrc + asrc})
    mk = ["# The kernel built by TouhouOS's own mcc, mas and mld (written by tools/mcc_kernel.py --guest-tree; docs/SELFHOST.md, M5).",
          "#   cd <this tree> && make OUT=/tmp/kbuild          -> /tmp/kbuild/kernel.elf (export SOURCE_DATE_EPOCH for a reproducible __DATE__)",
          f"OUT = {out}", "CC = mcc", "AS = mas", "LD = mld",
          "CFLAGS = " + " ".join(MCC_FLAGS),
          "LAYOUT = " + rel(LAYOUT),
          "OBJS = " + " ".join(objs), "",
          "all: $(OUT)/kernel.elf", "",
          "$(OUT)/.dirs:",
          "	mkdir -p $(OUT)/gen " + " ".join(f"$(OUT)/{d}" for d in dirs),
          "	cp empty-ksyms.bin $(OUT)/gen/ksyms.bin",
          "	touch $(OUT)/.dirs", ""]
    for s in csrc:
        r = rel(s)
        mk += [f"$(OUT)/{r}.o: {r} $(OUT)/.dirs", f"	$(CC) $(CFLAGS) {r} -o $(OUT)/{r}.o", ""]
    for s in asrc:
        r = rel(s)
        if r in fb:
            mk += [f"$(OUT)/{r}.o: prebuilt/{r}.o $(OUT)/.dirs", f"	cp prebuilt/{r}.o $(OUT)/{r}.o", ""]
        else:
            mk += [f"$(OUT)/{r}.o: {r} $(OUT)/.dirs",
                   f"	$(AS) -f elf64 -I {rel(s.parent)}/ -I kernel/include/ -I $(OUT)/gen/ {r} -o $(OUT)/{r}.o", ""]
    ks = [rel(s) for s in asrc if s.name == "ksyms.asm"][0]
    mk += ["# twice, as tools/build.py does it: the first link writes the backtrace table, ksyms.asm includes it, the second link embeds it",
           "$(OUT)/kernel.elf: $(OBJS)",
           "	$(LD) --layout $(LAYOUT) --ksyms $(OUT)/gen/ksyms-first.bin -o $(OUT)/kernel.elf $(OBJS)",
           "	cp $(OUT)/gen/ksyms-first.bin $(OUT)/gen/ksyms.bin",
           f"	$(AS) -f elf64 -I {str(Path(ks).parent).replace(chr(92), '/')}/ -I kernel/include/ -I $(OUT)/gen/ {ks} -o $(OUT)/{ks}.o",
           "	$(LD) --layout $(LAYOUT) --ksyms $(OUT)/gen/ksyms-second.bin -o $(OUT)/kernel.elf $(OBJS)",
           "	cmp $(OUT)/gen/ksyms-first.bin $(OUT)/gen/ksyms-second.bin", "",
           "clean:", "	rm -rf $(OUT)", "", ".PHONY: all clean", ""]
    files["Makefile"] = "\n".join(mk).encode()
    return files


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("--mcc", default="all", help="comma-separated directories or files compiled by mcc (all, none, or kernel/lib,...)")
    ap.add_argument("--asm", choices=("mas", "nasm"), default="mas", help="mas: assemble with mas; nasm: use the normal build's NASM objects")
    ap.add_argument("--jobs", type=int, default=6, help="parallel compiles inside WSL (default 6)")
    ap.add_argument("--list", action="store_true", help="only say what would be built by what")
    ap.add_argument("--no-esp", action="store_true", help="do not make build/mcc-kernel/esp")
    ap.add_argument("--strict", action="store_true", help="fail when an .asm file had to fall back to NASM's object")
    ap.add_argument("--epoch", type=int, help="SOURCE_DATE_EPOCH for the compiles: __DATE__ and __TIME__ of that moment")
    ap.add_argument("--guest-tree", nargs="?", const="",
                    help="also write the tree a guest builds the same kernel from to this directory (default OUT/guest-tree)")
    ap.add_argument("--out", help="where everything goes (default build/mcc-kernel; the tests keep one per kind of build)")
    a = ap.parse_args()
    global OUT
    if a.out:
        OUT = Path(a.out).resolve()
    if a.guest_tree == "":
        a.guest_tree = str(OUT / "guest-tree")
    dirs = None if a.mcc == "all" else ([] if a.mcc == "none" else [d.strip().replace("\\", "/") for d in a.mcc.split(",") if d.strip()])

    csrc, asrc = sources()
    by_mcc = [s for s in csrc if wanted(s, dirs)]
    by_clang = [s for s in csrc if not wanted(s, dirs)]
    if a.list:
        for s in csrc:
            print(("mcc   " if s in by_mcc else "clang ") + rel(s))
        for s in asrc:
            print(("mas   " if a.asm == "mas" else "nasm  ") + rel(s))
        return 0

    for s in by_clang + (asrc if a.asm == "nasm" else []):
        if not clang_obj_of(s).exists():
            sys.exit(f"mcc_kernel: no clang object for {rel(s)}: run python tools/build.py first")
    t0 = time.time()
    (OUT / "gen").mkdir(parents=True, exist_ok=True)
    for s in by_mcc + asrc:
        obj_of(s).parent.mkdir(parents=True, exist_ok=True)
    argv = sys.argv[1:]
    if "--out" in argv:                                     # (the folder is where the report lives; the tests compare the rest)
        k = argv.index("--out")
        argv = argv[:k] + argv[k + 2:]
    argv = [x for x in argv if not x.startswith("--out=")]
    report = {"args": argv, "out": str(OUT), "mcc": [rel(s) for s in by_mcc], "clang": [rel(s) for s in by_clang], "asm": a.asm, "failed": [], "epoch": a.epoch}

    # The whole host build is one script in one WSL call, so it waits once for tools/wslcap.py's lock (the agents of a wave share two):
    # the host tools if their sources changed, the C files in parallel (tools/mcc_jobs.sh), the .asm files (a file mas cannot assemble
    # yet falls back to NASM's object of the normal build, unless --strict), then the two links.  Lines starting with "M5 " report to us.
    env = f"SOURCE_DATE_EPOCH={a.epoch} " if a.epoch is not None else ""
    (OUT / "cc.jobs").write_bytes("".join(env + " ".join(["build/host/mcc", *MCC_FLAGS, rel(s), "-o", rel(obj_of(s))]) + "\n" for s in by_mcc).encode())
    gen = rel(OUT / "gen")
    ksyms_src = [s for s in asrc if s.name == "ksyms.asm"][0]

    def mas_cmd(s):
        return " ".join(["build/host/mas", "-f", "elf64", "-I", rel(s.parent) + "/", "-I", "kernel/include/", "-I", gen + "/", rel(s), "-o", rel(obj_of(s))])

    def objects(fallback):
        objs = [obj_of(s) if s in by_mcc else clang_obj_of(s) for s in csrc]
        objs += [obj_of(s) if (a.asm == "mas" and s not in fallback) or s == ksyms_src else clang_obj_of(s) for s in asrc]
        return objs

    # (which .asm files fall back is only known in WSL: both link lists name every object, and a fallback copies NASM's object to ours)
    elf = OUT / "kernel.elf"
    first, second = OUT / "gen" / "ksyms-first.bin", OUT / "gen" / "ksyms-second.bin"
    (OUT / "gen" / "link1.rsp").write_bytes(("\n".join(mld_line(objects([]), elf, first)[1:]) + "\n").encode())
    (OUT / "gen" / "link2.rsp").write_bytes(("\n".join(mld_line(objects([]), elf, second)[1:]) + "\n").encode())
    srcs = list((ROOT / "user" / "bin" / "mcc").glob("*.[ch]")) + list((ROOT / "user" / "bin" / "mcc").glob("*.inc"))
    srcs += list((ROOT / "user" / "bin" / "mas").glob("*.[ch]")) + list((ROOT / "user" / "bin" / "mas").glob("*.inc"))
    host = BUILD / "host" / "mcc"
    rebuild_host = not (host.exists() and (BUILD / "host" / "mas").exists() and host.stat().st_mtime >= max(p.stat().st_mtime for p in srcs))
    sh = ["#!/bin/bash", "# written by tools/mcc_kernel.py: the kernel by mcc + mas + mld, in one WSL call", "now() { date +%s.%N; }", "t=$(now)"]
    if rebuild_host:
        sh += ['bash tools/mcc_host.sh > /dev/null || { echo "M5 host-tools-failed"; exit 1; }', 'echo "M5 time host_tools $t $(now)"; t=$(now)']
    if by_mcc:
        sh += [f'bash tools/mcc_jobs.sh {rel(OUT / "cc.jobs")} {a.jobs} || {{ echo "M5 compile-failed"; exit 1; }}']
    sh += ['echo "M5 time compile $t $(now)"; t=$(now)']
    for s in asrc:
        if a.asm == "nasm" and s != ksyms_src:
            continue
        nasm = rel(clang_obj_of(s))
        if s == ksyms_src or a.strict or not clang_obj_of(s).exists():
            sh.append(f'{mas_cmd(s)} || {{ echo "M5 asm-failed {rel(s)}"; exit 1; }}')
        else:
            sh.append(f'{mas_cmd(s)} 2> {gen}/mas.err || {{ echo "M5 asm-fallback {rel(s)} $(head -1 {gen}/mas.err)"; cp {nasm} {rel(obj_of(s))}; }}')
    sh += ['echo "M5 time assemble $t $(now)"; t=$(now)',
           f'build/host/mld @{gen}/link1.rsp || {{ echo "M5 link-failed first"; exit 1; }}',
           f'echo "M5 time link_first $t $(now)"; t=$(now)',
           f"cp {gen}/ksyms-first.bin {gen}/ksyms.bin",
           f'{mas_cmd(ksyms_src)} || {{ echo "M5 asm-failed {rel(ksyms_src)}"; exit 1; }}',
           f'build/host/mld @{gen}/link2.rsp || {{ echo "M5 link-failed second"; exit 1; }}',
           'echo "M5 time link_second $t $(now)"', ""]
    (OUT / "build.sh").write_bytes("\n".join(sh).encode())
    (OUT / "gen" / "ksyms.bin").write_bytes(struct.pack("<II", 0, 0))    # ksyms.asm includes it: an empty table for the first link
    r = run_wsl(["bash", rel(OUT / "build.sh")])
    out = r.stdout + r.stderr
    fallback, times = [], {}
    for ln in out.splitlines():
        w = ln.split()
        if ln.startswith("M5 time "):
            times[w[2]] = round(float(w[4]) - float(w[3]), 2)
        elif ln.startswith("M5 asm-fallback "):
            fallback.append(ROOT / w[2])
            print(f"mcc_kernel: mas could not assemble {w[2]}: NASM's object of the normal build is used ({' '.join(w[3:])})")
    report["wsl_seconds"] = times                            # inside WSL: without the wait for the lock
    report["asm_fallback"] = [rel(s) for s in fallback]
    if r.returncode:
        print("\n".join(ln for ln in out.splitlines() if not ln.startswith("M5 time ")))
        report["failed"] = [ln[6:] for ln in out.splitlines() if ln.startswith("FAIL: ")]
        (OUT / "report.json").write_text(json.dumps(report, indent=1))
        print("mcc_kernel: the build failed" + (f": {len(report['failed'])} of {len(by_mcc)} C files did not compile" if report["failed"] else ""))
        return 1
    if second.read_bytes() != first.read_bytes():
        print("mcc_kernel: warning: symbol addresses moved after embedding ksyms")
        report["ksyms_moved"] = True
    report["kernel_bytes"] = elf.stat().st_size
    report["ksyms_count"] = struct.unpack_from("<I", first.read_bytes())[0]
    report["total_s"] = round(time.time() - t0, 1)

    if a.guest_tree:
        dest = Path(a.guest_tree)
        if dest.exists():
            shutil.rmtree(dest)
        for name, data in guest_tree(fallback).items():
            (dest / name).parent.mkdir(parents=True, exist_ok=True)
            (dest / name).write_bytes(data)
        report["guest_tree"] = str(dest)
    report["asm_fallback_objects"] = [rel(clang_obj_of(s)) for s in fallback]
    if not a.no_esp:
        esp = OUT / "esp"
        if esp.exists():
            shutil.rmtree(esp)
        shutil.copytree(BUILD / "esp", esp)
        shutil.copyfile(elf, esp / "kernel.elf")
        report["esp"] = rel(esp)
    (OUT / "report.json").write_text(json.dumps(report, indent=1))
    print(f"mcc_kernel: {rel(elf)}: {report['kernel_bytes']} bytes; {len(by_mcc)} C files by mcc, {len(by_clang)} by clang, "
          f"{len(asrc) - len(fallback)} .asm by {a.asm}" + (f", {len(fallback)} by NASM" if fallback else "") +
          f"; {report['ksyms_count']} symbols; {report['total_s']} s (in WSL: {times})")
    return 0


if __name__ == "__main__":
    sys.exit(main())
