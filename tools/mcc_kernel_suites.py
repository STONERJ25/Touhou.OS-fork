#!/usr/bin/env python3
"""Any of the repository's QEMU suites against the kernel built by mcc + mas + mld (self-hosting milestone M5, docs/SELFHOST.md).

  python tools/qemu-slot.py --slots 3 -- python tools/mcc_kernel_suites.py crash_,cow_,libc_       the mcc kernel (build/mcc-kernel-mcc)
  python tools/qemu-slot.py --slots 3 -- python tools/mcc_kernel_suites.py --kernel build/mcc-kernel-mixed/kernel.elf blk_
  python tools/mcc_kernel_suites.py --restore                                                     put the clang kernel back after a crash

Every test boots build/esp/kernel.elf (directly, or through a private ESP copied from it), so the tool puts the mcc-built kernel there for
the run and the clang build's kernel back afterwards (build/esp/kernel.elf.clang is the copy; --restore uses it if a run was killed).
Arguments after the filter go to tests/run_all.py (--retry-failed, --json FILE).  Build the kernel first: python tools/mcc_kernel.py
--epoch 1765843200 --guest-tree --out build/mcc-kernel-mcc (the kernel tests/case_selfhost_kernel.py boots).  One stream per checkout:
nothing else may use build/esp while this runs.
"""
import argparse
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
BUILD = ROOT / "build"
ESP_KERNEL = BUILD / "esp" / "kernel.elf"
SAVED = BUILD / "esp" / "kernel.elf.clang"


def restore():
    if SAVED.exists():
        shutil.copyfile(SAVED, ESP_KERNEL)
        SAVED.unlink()
        print("mcc_kernel_suites: build/esp/kernel.elf is the clang build's again")


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("filter", nargs="?", help="tests/run_all.py's filter (comma-separated prefixes)")
    ap.add_argument("--kernel", default=str(BUILD / "mcc-kernel-mcc" / "kernel.elf"), help="the kernel to test (default: build/mcc-kernel-mcc)")
    ap.add_argument("--restore", action="store_true", help="only put the clang kernel back")
    a, rest = ap.parse_known_args()
    if a.restore:
        restore()
        return 0
    if not a.filter:
        ap.error("a filter is needed")
    kernel = Path(a.kernel)
    if not kernel.exists():
        sys.exit(f"mcc_kernel_suites: no {kernel}: build it with tools/mcc_kernel.py")
    if SAVED.exists():
        sys.exit("mcc_kernel_suites: build/esp/kernel.elf.clang exists: an earlier run did not finish (--restore first)")
    shutil.copyfile(ESP_KERNEL, SAVED)
    try:
        shutil.copyfile(kernel, ESP_KERNEL)
        print(f"mcc_kernel_suites: build/esp/kernel.elf is {kernel} for this run", flush=True)
        return subprocess.call([sys.executable, str(ROOT / "tests" / "run_all.py"), *rest, a.filter], cwd=ROOT)
    finally:
        restore()


if __name__ == "__main__":
    sys.exit(main())
