#!/usr/bin/env python3
"""The layout of docs/UNIFIED_ROOT.md (phase 1A) in the sources: no C file of the kernel or of user space names a program by a conventional path
(/bin/NAME, /sbin/NAME, /usr/bin/NAME, /usr/lib/...), which belong to a Linux distribution now, and no TouhouOS-only setting is read from /etc; the image
puts nothing under the conventional names and only the shared files into /etc.

    python -m unittest discover -s tests/host -p "test_layout_paths.py" -v

Plain unittest over the source tree and tools/build.py's tables: no QEMU, no build. Not part of tests/run_all.py (tests/case_layout.py checks the running system).
"""
import re
import sys
import unittest
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent.parent
sys.path.insert(0, str(REPO / "tools"))

# A string literal that starts with a conventional directory of programs, or a TouhouOS-only setting under /etc.
PROGRAM = re.compile(r'"/(bin|sbin|usr/bin|usr/sbin|usr/lib|usr/share)/')
OWN_SETTING = re.compile(r'"/etc/(profile|sudoers|timezone|network\.conf|update\.conf|update/|ssh/|ssh_host|ssl/|hakurei/|vnc\.passwd)')
# Files that name the conventional paths on purpose: the header of system paths (the two fallbacks for scripts), the migration of a passwd kept before
# the move, and the Linux root (a distribution's /bin, phase 1B's business); the desktop session, which looks for the distribution's Wayland library
# before it starts the bridge (docs/WAYLAND.md, "State: W1": no client to serve without it).
ALLOWED = {"shared/syspaths.h", "user/libc/src/etcstore.c", "user/bin/kappabox/linux.c", "user/bin/hakurei-session/main.c"}
ALLOWED_DIRS = ("kernel/linux/", "user/linuxtest/")
# A string literal that starts with one of TouhouOS's own places. The kernel and libgap take those from shared/syspaths.h (2026-12-01); etcstore.c
# follows when its owner of that round is done with it, the programs in a later round.
OWN_PLACE = re.compile(r'"/(ScarletDevilMansion|Hakurei)[/"]')
HEADER = REPO / "shared" / "syspaths.h"
NOT_YET_THROUGH_THE_HEADER = {"user/libc/src/etcstore.c", "user/libc/include/etcstore.h"}


def header_paths():
    """The macros of shared/syspaths.h with their values: each is a row of string literals and earlier macros, joined as C joins them."""
    out = {}
    for name, value in re.findall(r"^#define (GAP_\w+) +(.+?)(?: +/\*.*)?$", HEADER.read_text(encoding="utf-8"), re.M):
        out[name] = "".join(tok[1:-1] if tok.startswith('"') else out[tok] for tok in re.findall(r'"[^"]*"|\w+', value))
    return out


def sources():
    for top in ("kernel", "user", "shared"):
        for p in sorted((REPO / top).rglob("*")):
            if p.suffix in (".c", ".h", ".inc") and p.is_file():
                rel = p.relative_to(REPO).as_posix()
                if rel not in ALLOWED and not rel.startswith(ALLOWED_DIRS):
                    yield rel, p.read_text(encoding="utf-8", errors="replace")


class TestSourcePaths(unittest.TestCase):
    def test_no_program_by_a_conventional_path(self):
        bad = [f"{rel}:{i}: {line.strip()[:120]}" for rel, text in sources() for i, line in enumerate(text.split("\n"), 1) if PROGRAM.search(line)]
        self.assertEqual(bad, [], "TouhouOS's programs live in /ScarletDevilMansion/bin and sbin (docs/UNIFIED_ROOT.md, phase 1A):\n" + "\n".join(bad))

    def test_no_own_setting_in_etc(self):
        bad = [f"{rel}:{i}: {line.strip()[:120]}" for rel, text in sources() for i, line in enumerate(text.split("\n"), 1) if OWN_SETTING.search(line)]
        self.assertEqual(bad, [], "TouhouOS's own settings live in /Hakurei/etc (docs/UNIFIED_ROOT.md, rule 4):\n" + "\n".join(bad))

    def test_the_lint_sees_what_it_should(self):
        self.assertTrue(PROGRAM.search('execl("/bin/gapsh", "gapsh", NULL);') and PROGRAM.search('"/usr/lib/kernel-tests/x"'))
        self.assertFalse(PROGRAM.search('execl("/ScarletDevilMansion/bin/gapsh", "gapsh", NULL);') or PROGRAM.search('put(p, "#!/bin/sh\\n", 10)'))
        self.assertTrue(OWN_SETTING.search('fopen("/etc/sudoers", "r")') and not OWN_SETTING.search('fopen("/etc/passwd", "r")'))
        self.assertTrue(OWN_PLACE.search('execl("/ScarletDevilMansion/bin/gapsh", "gapsh", NULL);') and OWN_PLACE.search('mk("/Hakurei", 0755)'))
        self.assertFalse(OWN_PLACE.search('execl(GAP_SHELL, "gapsh", NULL);') or OWN_PLACE.search('"#!/ScarletDevilMansion/bin/winrun"'))

    def test_kernel_and_libgap_take_own_places_from_the_header(self):
        bad = []
        for top in ("kernel", "user/libc"):
            for p in sorted((REPO / top).rglob("*")):
                rel = p.relative_to(REPO).as_posix()
                if p.suffix in (".c", ".h") and p.is_file() and rel not in NOT_YET_THROUGH_THE_HEADER:
                    bad += [f"{rel}:{i}: {line.strip()[:120]}" for i, line in enumerate(p.read_text(encoding="utf-8", errors="replace").split("\n"), 1)
                            if OWN_PLACE.search(line)]
        self.assertEqual(bad, [], "the kernel and libgap name TouhouOS's places through shared/syspaths.h (GAP_BIN, GAP_SHELL, GAP_SETTINGS ...):\n" + "\n".join(bad))

    def test_header_values(self):
        h = header_paths()
        self.assertEqual((h["GAP_BIN"], h["GAP_SBIN"], h["GAP_SHELL"], h["GAP_INIT"], h["GAP_WINRUN"], h["GAP_TIMEZONE"]),
                         ("/ScarletDevilMansion/bin", "/ScarletDevilMansion/sbin", "/ScarletDevilMansion/bin/gapsh", "/ScarletDevilMansion/sbin/init",
                          "/ScarletDevilMansion/bin/winrun", "/Hakurei/etc/timezone"))
        self.assertEqual(h["GAP_DEFAULT_PATH"], "/ScarletDevilMansion/bin:/ScarletDevilMansion/sbin:/usr/bin:/usr/sbin")
        self.assertEqual((h["GAP_FALLBACK_SH"], h["GAP_FALLBACK_ENV"]), ("/usr/bin/sh", "/usr/bin/env"))


CONVENTIONAL = ("bin/", "sbin/", "usr/", "lib/", "lib64/")                                  # a distribution's names: the image ships nothing there
SHARED_ETC = {"passwd", "group", "shadow", "hostname", "hosts", "motd", "os-release"}        # what the image ships in /etc (resolv.conf is the kernel's)


def load_build():
    """tools/build.py looks for LLVM and NASM when it is imported: where they are missing (WSL) the tests that read its tables are skipped."""
    try:
        import build
    except SystemExit as e:
        raise unittest.SkipTest(f"tools/build.py cannot be imported here: {e}")
    return build


class TestImage(unittest.TestCase):
    def test_build_tables(self):
        build = load_build()
        self.assertEqual((build.BIN, build.SBIN), ("ScarletDevilMansion/bin", "ScarletDevilMansion/sbin"))
        h = header_paths()                                  # the image puts the programs where the kernel and libgap look for them
        self.assertEqual(("/" + build.BIN, "/" + build.SBIN), (h["GAP_BIN"], h["GAP_SBIN"]))
        self.assertEqual((tuple(build.CONVENTIONAL), set(build.SHARED_ETC)), (CONVENTIONAL, SHARED_ETC))
        for arc in list(build.SPECIAL_MODES) + [a for a, _ in build.EXTRA_LINKS]:
            self.assertFalse(arc.startswith(CONVENTIONAL), arc)
            if arc.startswith("etc/"):
                self.assertIn(arc[4:], SHARED_ETC)

    def test_initrd_tree(self):
        tree = REPO / "initrd"
        for p in tree.rglob("*"):
            if p.is_file():
                arc = p.relative_to(tree).as_posix()
                self.assertFalse(arc.startswith(CONVENTIONAL), f"initrd/{arc}: a distribution's name")
                if arc.startswith("etc/"):
                    self.assertIn(arc[4:], SHARED_ETC, f"initrd/{arc}: TouhouOS's own settings go to initrd/Hakurei/etc")

    def test_shipped_accounts_use_the_new_shell(self):
        for line in (REPO / "initrd" / "etc" / "passwd").read_text().splitlines():
            self.assertTrue(line.endswith(":/ScarletDevilMansion/bin/gapsh"), line)


if __name__ == "__main__":
    unittest.main()
