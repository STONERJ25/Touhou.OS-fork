"""Self-hosting milestone M5 (docs/SELFHOST.md): the kernel built by TouhouOS's own mcc, mas and mld boots.

  selfhost_kernel_mld        clang's and NASM's objects of the normal build linked by mld with user/bin/mcc/kernel.layout (the linker alone):
                             the backtrace table mld writes is byte for byte the one tools/build.py makes from ld.lld's kernel, and the kernel
                             passes `selftest`
  selfhost_kernel_mcc        every C file of kernel/ and shared/ compiled by mcc (-mgeneral-regs-only), the .asm files by mas (but the two it
                             cannot do yet: NASM's objects, docs/SELFHOST.md), linked by mld: the kernel boots, passes `selftest` and `utest`,
                             and the backtrace of a deliberate fault (`crash=pf`) names its functions from mld's table
  selfhost_kernel_guest      the same build inside a TouhouOS guest (the sources in its initrd, the guest's own mcc, mas, mld and make): the
                             kernel it writes is the host's byte for byte, and a second guest boots it and passes `selftest`
  selfhost_kernel_mixed      half the kernel by mcc, half by clang, linked by mld: the two compilers' objects interoperate (`utest`)

The kernels are built by tools/mcc_kernel.py into build/mcc-kernel-TAG (the host toolchain runs in WSL); a test builds one only when it is
missing or older than the compiler or the kernel, so building them first keeps the QEMU slot short:
  python tools/mcc_kernel.py --epoch 1765843200 --guest-tree --out build/mcc-kernel-mcc
  python tools/mcc_kernel.py --mcc none --asm nasm --out build/mcc-kernel-mld
  python tools/mcc_kernel.py --mcc kernel/fs,kernel/net,kernel/linux,kernel/sys,kernel/lib --out build/mcc-kernel-mixed
  python tools/qemu-slot.py --slots 3 -- python tests/run_all.py selfhost_kernel_
"""
import shutil
import subprocess
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from harness import test, Qemu, BUILD  # noqa: E402

ROOT = Path(__file__).resolve().parent.parent
TOOL = ROOT / "tools" / "mcc_kernel.py"
MCC_SRC = ROOT / "user" / "bin" / "mcc"


def newest_source():
    """The newest of what decides the kernel's bytes: the compiler, its layout, the kernel's sources (not the tool that drives them)."""
    srcs = list(MCC_SRC.glob("*.inc")) + list(MCC_SRC.glob("*.[ch]")) + [MCC_SRC / "kernel.layout"]
    srcs += list((ROOT / "kernel").glob("**/*.[ch]")) + list((ROOT / "kernel").glob("**/*.asm")) + list((ROOT / "shared").glob("*.[ch]"))
    return max(p.stat().st_mtime for p in srcs)


def build(args, tag):
    """Runs tools/mcc_kernel.py ARGS --out build/mcc-kernel-TAG unless that folder holds a kernel made with the same arguments after the
    compiler and the kernel last changed (a run of the tool before the test, with the same arguments, is reused).  Returns the folder:
    esp/ boots its kernel, report.json says how it was made."""
    import json
    out = BUILD / f"mcc-kernel-{tag}"
    full = [*args, "--out", str(out)]
    try:
        last = json.loads((out / "report.json").read_text())
        fresh = last.get("args") == list(args) and (out / "esp" / "kernel.elf").stat().st_mtime >= newest_source()
    except (OSError, ValueError):
        fresh = False
    if not fresh:
        r = subprocess.run([sys.executable, str(TOOL), *full], cwd=ROOT, capture_output=True, text=True, errors="replace")
        assert r.returncode == 0, f"mcc_kernel.py {' '.join(full)} failed:\n{r.stdout[-3000:]}{r.stderr[-2000:]}"
    return out


@test
def selfhost_kernel_mld():
    """mld --layout links clang's kernel objects: the same backtrace table as ld.lld's kernel, and selftest passes."""
    out = build(["--mcc", "none", "--asm", "nasm"], "mld")
    sys.path.insert(0, str(ROOT / "tools"))
    import build as B                                       # tools/build.py: its nm-based table of the lld kernel
    mine = (out / "gen" / "ksyms-second.bin").read_bytes()
    assert mine == B.kernel_symbols(BUILD / "kernel.elf"), "mld's backtrace table differs from the one of ld.lld's kernel"
    with Qemu(cmdline="selftest", name="t-selfhost-kernel-mld", esp=out / "esp") as vm:
        vm.expect(r"SELFTEST (PASS|FAIL)", timeout=90)
        assert "SELFTEST PASS" in vm.text(), vm.text()[-1500:]
        assert vm.wait_exit(10) == 0


MIXED = ["--mcc", "kernel/fs,kernel/net,kernel/linux,kernel/sys,kernel/lib"]


@test
def selfhost_kernel_mixed():
    """Half the kernel by mcc (fs, net, linux, sys, lib), half by clang (arch, drivers, mm, sched, gfx, the rest): the two compilers' objects
    call each other and share structures across every subsystem boundary, so a difference in the ABI or a struct layout shows here."""
    out = build(MIXED, "mixed")
    with Qemu(cmdline="utest", name="t-selfhost-kernel-mixed", esp=out / "esp") as vm:
        vm.expect(r"UTEST (PASS|FAIL)", timeout=300)
        assert "UTEST PASS" in vm.text(), vm.text()[-3000:]
        assert vm.wait_exit(10) == 0


EPOCH = 1765843200      # SOURCE_DATE_EPOCH of the builds below (2025-12-16 00:00 UTC): __DATE__ and __TIME__ in the kernel
MCC_ARGS = ["--epoch", str(EPOCH), "--guest-tree"]      # one build serves selfhost_kernel_mcc and selfhost_kernel_guest


@test
def selfhost_kernel_mcc():
    """The kernel compiled by mcc (every C file), assembled by mas and linked by mld boots and passes selftest and utest."""
    esp = build(MCC_ARGS, "mcc") / "esp"
    with Qemu(cmdline="selftest", name="t-selfhost-kernel-mcc", esp=esp) as vm:
        vm.expect(r"SELFTEST (PASS|FAIL)", timeout=180)
        assert "SELFTEST PASS" in vm.text(), vm.text()[-3000:]
        assert vm.wait_exit(10) == 0
    with Qemu(cmdline="utest", name="t-selfhost-kernel-mcc-u", esp=esp) as vm:
        vm.expect(r"UTEST (PASS|FAIL)", timeout=300)
        assert "UTEST PASS" in vm.text(), vm.text()[-3000:]
        assert vm.wait_exit(10) == 0
    # a deliberate fault: the panic's backtrace walks mcc's frames (every function keeps %rbp) and names them from mld's table (--ksyms)
    with Qemu(cmdline="crash=pf", name="t-selfhost-kernel-mcc-crash", esp=esp) as vm:
        vm.expect(r"INCIDENT: KERNEL PANIC", timeout=60)
        vm.expect(r"backtrace:\n(.*\n){3}", timeout=10)
        text = vm.text()
        assert "BOUNDARY VIOLATION: not-present page on write of 0xdead0000 by kernel" in text, text[-1500:]
        assert "crash_test" in text and "kmain" in text, "the backtrace should name the kernel's functions:\n" + text[-1500:]


@test
def selfhost_kernel_guest():
    """A guest builds the kernel with its own mcc, mas, mld and make from the sources on its disk; the result is the host's mcc kernel
    byte for byte, and a second guest boots it and passes selftest."""
    import json
    import time
    import mcc_util as U
    from case_selfhost import Sh, ReportingQemu, ROOT_PROMPT
    from case_storage import Image, hv_part, MIB
    out = build(MCC_ARGS, "mcc")
    tree = out / "guest-tree"
    rep = json.loads((out / "report.json").read_text())
    files = {"kernel-src/" + str(p.relative_to(tree)).replace("\\", "/"): p for p in sorted(tree.rglob("*")) if p.is_file()}
    esp = U.make_esp("t-selfhost-kernel-guest", files)
    timing = {}
    with Image("kernel-guest", 64 * MIB, [hv_part({})]) as img:
        with ReportingQemu(cmdline="text user=root bootlog=off", disk=img.path, esp=esp, name="t-selfhost-kernel-guest", mem="1024M") as vm:
            vm.expect(ROOT_PROMPT, timeout=300)
            sh = Sh(vm, root=True)
            txt = sh.ok("cd /kernel-src && ls && mcc --version && mas --version")
            assert "Makefile" in txt and "mcc 0.1" in txt, txt
            t = time.time()
            txt = sh.ok(f"cd /kernel-src && export SOURCE_DATE_EPOCH={EPOCH} && make OUT=/tmp/kbuild > /tmp/kmake.log 2>&1; echo make-rc=$?; "
                        "tail -4 /tmp/kmake.log | awk '{print substr($0, 1, 300)}'", timeout=5400)
            timing["guest_build_s"] = round(time.time() - t, 1)
            assert "make-rc=0" in txt, txt
            txt = sh.ok("grep -c '^mcc ' /tmp/kmake.log; grep -c '^mas ' /tmp/kmake.log; grep -c '^mld ' /tmp/kmake.log; ls -l /tmp/kbuild/kernel.elf")
            counts = [int(x) for x in txt.split()[:3]]
            timing["guest_commands"] = counts
            sh.ok("cp /tmp/kbuild/kernel.elf /HumanVillage/kernel.elf && sync")
            vm.send("poweroff\n")
            assert vm.wait_exit(60) is not None, "the guest did not power off:\n" + vm.text()[-1500:]
        img.check()
        vol = img.volume(1)
        try:
            guest_kernel = vol.read_file("/kernel.elf")
        finally:
            vol.close()
    (out / "guest-kernel.elf").write_bytes(guest_kernel)
    timing["host_wsl_seconds"] = rep.get("wsl_seconds")
    timing["kernel_bytes"] = len(guest_kernel)
    (out / "guest-report.json").write_text(json.dumps(timing, indent=1))
    print(f"selfhost_kernel_guest: {timing}")
    host_kernel = (out / "kernel.elf").read_bytes()
    assert guest_kernel == host_kernel, (f"the guest's kernel ({len(guest_kernel)} bytes) differs from the host's ({len(host_kernel)} bytes): "
                                         f"compare {out / 'guest-kernel.elf'} with {out / 'kernel.elf'}")
    esp_b = BUILD / "mcc-kernel-guest-esp"
    if esp_b.exists():
        shutil.rmtree(esp_b)
    shutil.copytree(BUILD / "esp", esp_b)
    (esp_b / "kernel.elf").write_bytes(guest_kernel)
    with Qemu(cmdline="selftest", name="t-selfhost-kernel-guest-b", esp=esp_b) as vm:
        vm.expect(r"SELFTEST (PASS|FAIL)", timeout=180)
        assert "SELFTEST PASS" in vm.text(), vm.text()[-3000:]
        assert vm.wait_exit(10) == 0
