"""A copy of the ext4 driver with the findings of docs/reviews/2026-12-08-phase4.md mended in the smallest way, for fuzzing past them (review-phase4, 2026-12-08).

A fuzzer that stops at the first report of a known bug never reaches the code behind it. This script copies kernel/fs/ext4_*.c and ext4_priv.h into
build/host-ext4/patched/, applies the replacements below (each one names its finding; each must match exactly once, so a changed driver makes this fail loudly
instead of fuzzing something else), and builds build/host-ext4/ext4fuzz-patched from them. Nothing in kernel/fs is changed: the real fixes are the ext4 agent's
and the lead's, and may well look different.

  python3 tests/host/ext4fuzz_patched.py            (in WSL; then TOUHOU_EXT4_HFUZZ_TOOL=build/host-ext4/ext4fuzz-patched for test_ext4_fuzz.py's fuzz)
"""
import shutil
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
ROOT = HERE.parent.parent
OUT = ROOT / "build" / "host-ext4" / "patched"
TOOL = ROOT / "build" / "host-ext4" / "ext4fuzz-patched"

PATCHES = [
    # F4: blk_find walks records without blk_check's rules (a length that is a multiple of 4, room for the header and the name): it reads past the block.
    ("ext4_write.c",
     "    for (u32 o = 0; o < space;) {\n        u32 rl = rec_get(v, b + o);\n        if (rl < 8 || o + rl > space) return -EIO;\n",
     "    for (u32 o = 0; o < space;) {\n        if (o + 8 > space) return -EIO;\n        u32 rl = rec_get(v, b + o);\n"
     "        if (rl < 8 || (rl & 3) || o + rl > space || (e4_le32(b + o) && 8 + b[o + 6] > rl)) return -EIO;\n"),
    # F4 (the same walk in blk_check): the last record's length is read before o + 8 <= space is known.
    ("ext4_write.c",
     "    for (u32 k = 0; o < space && k < 65536; k++) {\n        u32 rl = rec_get(v, b + o);\n",
     "    for (u32 k = 0; o < space && k < 65536; k++) {\n        if (o + 8 > space) return -EIO;\n        u32 rl = rec_get(v, b + o);\n"),
]


def main():
    inputs = [ROOT / "kernel/fs" / n for n in ("ext4_core.c", "ext4_write.c", "ext4_journal.c", "ext4_priv.h")] + [HERE / "ext4fuzz.c", HERE / "ext4tool.c", Path(__file__)]
    if TOOL.exists() and TOOL.stat().st_mtime >= max(p.stat().st_mtime for p in inputs):
        print(f"{TOOL} is up to date")                          # (a long fuzz may be running it: it is not built again under it)
        return
    OUT.mkdir(parents=True, exist_ok=True)
    for name in ("ext4_core.c", "ext4_write.c", "ext4_journal.c", "ext4_priv.h"):
        shutil.copyfile(ROOT / "kernel/fs" / name, OUT / name)
    for name, old, new in PATCHES:
        p = OUT / name
        text = p.read_text()
        n = text.count(old)
        if n != 1:
            sys.exit(f"{name}: the text to replace occurs {n} times (the driver changed): {old[:80]!r}")
        p.write_text(text.replace(old, new))
    cmd = ["gcc", "-O1", "-g", "-fsanitize=address,undefined", "-fno-sanitize-recover=undefined", "-DEXT4_HOST", "-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter",
           "-Wno-sign-compare", "-iquote", str(OUT), "-iquote", str(ROOT / "kernel/include"), "-iquote", str(HERE), str(HERE / "ext4fuzz.c"),
           str(OUT / "ext4_core.c"), str(OUT / "ext4_write.c"), str(OUT / "ext4_journal.c"), "-o", str(TOOL)]
    r = subprocess.run(cmd, capture_output=True, text=True)
    if r.returncode:
        sys.exit(r.stdout + r.stderr)
    print(f"built {TOOL} with {len(PATCHES)} replacements")


if __name__ == "__main__":
    main()
