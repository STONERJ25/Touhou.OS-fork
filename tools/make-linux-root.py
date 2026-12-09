#!/usr/bin/env python3
"""Builds the archive of a Linux distribution for TouhouOS (docs/COMPAT.md, "The Linux root"; docs/UNIFIED_ROOT.md, phase 1B) from the Ubuntu in WSL (or any Linux with
the same programs):

    python tools/make-linux-root.py                     -> build/linux-inputs/linux-root.tar        (runs itself inside WSL on Windows)
    python tools/make-linux-root.py --gzip              -> build/linux-inputs/linux-root.tar.gz     (`linuxroot` reads both; the gzip one is about a third of the size)
    python tools/make-linux-root.py --out DIR           -> the archive and linux-root.txt (the file list) in DIR
    python tools/make-linux-root.py --programs ls,cat   -> only these programs (and the libraries they need)
    python tools/make-linux-root.py --python            -> build/linux-inputs/linux-root-python.tar (the default root plus Python, see below; --gzip works as above)
    python tools/make-linux-root.py --gcc               -> build/linux-inputs/linux-root-gcc.tar    (the default root plus the C compiler; --python --gcc: linux-root-python-gcc.tar)
    python tools/make-linux-root.py --apt               -> build/linux-inputs/linux-root-apt.tar    (the default root plus dpkg and apt, see below; combines with the others)
    python tools/make-linux-root.py --gui               -> build/linux-inputs/linux-root-gui.tar    (the default root plus GTK 3 and the Wayland client libraries, see below)
    python tools/make-linux-root.py --mesa              -> build/linux-inputs/linux-root-mesa.tar   (plus EGL and OpenGL ES through Mesa's llvmpipe; --gui --mesa: linux-root-gui-mesa.tar)
    python tools/make-linux-root.py --auth              -> build/linux-inputs/linux-root-auth.tar   (the default root plus su, sudo, passwd and PAM: see AUTH_* below)

The archive holds a small distribution tree: the dynamic linker, the C library and the libraries the chosen programs need (found with ldd), bash, dash as /bin/sh and a set of
coreutils and friends, the usr-merge symlinks (/bin -> usr/bin ...), a few files under /etc, and empty mount points. On the Dell the archive lives on the Human Village volume
(/HumanVillage/linux-root.tar) and `sudo linuxroot /HumanVillage/linux-root.tar` unpacks it into the system's own root, next to TouhouOS's files, the first time a Linux
program is wanted after a start (by hand: nothing does it by itself). Of /etc only the distribution's own files are unpacked: passwd, group, shadow, hostname, hosts,
resolv.conf, motd and os-release are TouhouOS's (rule 4 of UNIFIED_ROOT.md), and the system accounts in this archive's passwd and group (root and the ids below 1000 of the
machine it is made on, never its people) are merged into TouhouOS's where their names and ids are free. The archive's copies of the shared files are for a root of its own:
the same tree as a read-only ext4 volume mounted on /linux (docs/EXT4.md), where it is all a Linux program sees.

--python (L3, docs/COMPAT.md "State: L3") adds the interpreter of this machine (/usr/bin/python3.12 and the python3 link), its standard library (/usr/lib/python3.12 without the
test suite, idlelib, tkinter, turtledemo, ensurepip, the pydoc topics and every __pycache__: Python compiles what it imports and, as root, writes the result back into the
tree) and the extension modules of lib-dynload that do not drag in a large tree, together with the shared libraries ldd names for them. The archive is its own file, so
the default root does not change. What was left out, and why, is printed at the end of a run and written in the file list.

--gcc (L3) adds the C compiler of this machine: the driver (gcc, cc), the compiler proper (cc1), the assembler and the linker (as, ld) with collect2, the plug-in and wrapper the
link step passes to ld, the start-up files and libraries a dynamically linked program is built with (crt1.o, crti.o, libgcc.a, the linker scripts of libc.so and libm.so ...), and the
headers a C file includes (/usr/include without the C++ and driver trees, and the compiler's own). `gcc -c hello.c` gives the same object file as the same gcc on the machine the
archive was made on. --python and --gcc can be combined (linux-root-python-gcc.tar). Not included: g++ and the C++ library, the static C library (libc.a: no `gcc -static`), the
sanitizers, the Fortran, OpenMP and LTO compilers.

--apt (docs/UNIFIED_ROOT.md, phase 4) adds the package tools of this machine: dpkg and its helpers (dpkg-deb, dpkg-query, dpkg-divert, dpkg-trigger, dpkg-split,
dpkg-statoverride, dpkg-maintscript-helper, update-alternatives), apt (apt, apt-get, apt-cache, apt-config, apt-mark) with the methods a local repository needs (file, copy,
store, gpgv, rred), gpgv, invoke-rc.d, the account tools a maintainer script runs (useradd, groupadd, userdel, groupdel, with /etc/login.defs and /etc/default/useradd),
and the directories and configuration they expect (/var/lib/dpkg, /etc/dpkg, /etc/apt, /var/lib/apt, /var/cache/apt, /var/log/apt).
The dpkg database is made to tell the truth about the archive: /var/lib/dpkg/status holds the stanzas of exactly the packages that the archive's files come from
(dpkg-query -S), with the dependency fields left out (the archive holds parts of those packages and nothing of what they depend on: with the fields apt would call the
system broken and refuse to install anything), /var/lib/dpkg/info/PACKAGE.list lists each one's files that are in the archive (PACKAGE:ARCH.list for a Multi-Arch:
same package, the layout /var/lib/dpkg/info/format declares) and PACKAGE.md5sums their checksums (this machine's lines for those files). Also there: ldconfig, start-stop-daemon, tar, gzip, find, xargs, diff, cmp and which (dpkg runs them by
name) and /usr/share/dpkg (apt reads its cputable). No repository is configured: a test writes its own sources line.

--gui (docs/WAYLAND.md, phase W0) adds GTK 3 for windowed programs: a GTK program of this machine (gtk-query-settings, which opens the display and prints the settings)
with every library ldd names for it (GTK, GLib, Pango, Cairo, fontconfig, FreeType, libwayland-client and friends, libxkbcommon ...), gdk-pixbuf's loaders without the SVG
one, the DejaVu fonts with fontconfig's configuration, the GSettings schemas, the XKB data, the Adwaita and hicolor icon themes (with Adwaita's cursors) and the C.UTF-8
locale. --mesa (phase W3) adds EGL and OpenGL ES through Mesa's software renderer, llvmpipe: GLVND's libEGL and its vendor file, libEGL_mesa and what ldd names for it
(libgallium, libLLVM: about 220 MB), and the DRI loader's names of the software driver. Neither needs a package that is not already on the machine it is made on.

The files are third-party data (GNU, glibc, Ubuntu): they are never committed and never go into an image; everything this script makes is under build/, which git ignores. Every
file is stored as a plain regular file or symlink owned by root (there are no hard links, so any tar reader can unpack it); the times are fixed so that the same programs give
the same archive.
"""
import argparse
import hashlib
import io
import os
import shutil
import subprocess
import sys
import tarfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent

# ---------------------------------------------------------------------------------------------------------------------------------------------------------------------
# What goes in. Edit these tables to change the root.

# programs, by name: taken from /usr/bin (the usr-merged /bin) of this machine
PROGRAMS = ["bash", "dash", "ls", "cat", "echo", "env", "uname", "grep", "sed", "sort", "wc", "head", "tail", "tr", "cut", "printf", "true", "false", "id", "ln", "mkdir",
            "rm", "cp", "mv", "stat", "date", "sleep",
            # a few more that scripts and the tests use
            "basename", "dirname", "tee", "readlink", "touch", "chmod", "rmdir", "test", "[", "seq", "expr", "pwd", "whoami", "hostname", "uniq", "tac", "od", "mktemp",
            "realpath", "dd", "printenv",
            # the programs that read /proc (docs/COMPAT.md, "A Linux-shaped /proc"): procps (libproc2 and, for the sake of `ps -o unit`, libsystemd with its libraries) and util-linux's lscpu
            "ps", "free", "uptime", "pidof", "pgrep", "pkill", "top", "vmstat", "nproc", "lscpu", "kill"]
# the C library and its run-time companions: always present, whether or not ldd names them (the C library loads the nss ones by itself, with dlopen)
LIBRARIES = ["ld-linux-x86-64.so.2", "libc.so.6", "libm.so.6", "libdl.so.2", "libpthread.so.0", "librt.so.1", "libresolv.so.2", "libnss_files.so.2", "libnss_dns.so.2",
             "libutil.so.1", "libgcc_s.so.1"]
# the usr-merge links of a current Ubuntu
SYMLINKS = {"bin": "usr/bin", "sbin": "usr/sbin", "lib": "usr/lib", "lib64": "usr/lib64"}
USR_MERGED = ("bin", "sbin", "lib", "lib64")
# empty directories: (path, mode)
DIRECTORIES = [("proc", 0o755), ("dev", 0o755), ("sys", 0o755), ("run", 0o755), ("tmp", 0o1777), ("root", 0o700), ("home", 0o755), ("mnt", 0o755), ("opt", 0o755),
               ("srv", 0o755), ("var", 0o755), ("var/tmp", 0o1777), ("var/log", 0o755), ("etc", 0o755), ("usr/bin", 0o755), ("usr/sbin", 0o755), ("usr/lib", 0o755),
               ("usr/lib64", 0o755), ("usr/local", 0o755), ("usr/local/bin", 0o755), ("usr/share", 0o755), ("usr/lib/x86_64-linux-gnu", 0o755)]
# files that are made up, not copied: path -> content. passwd and group are the system accounts of this machine (system_accounts below).
ETC = {
    "etc/nsswitch.conf": "passwd: files\ngroup: files\nshadow: files\nhosts: files dns\nnetworks: files\nprotocols: files\nservices: files\n",
    # hosts, hostname and resolv.conf are TouhouOS's once the archive is unpacked into / (linuxroot never writes them: /etc/resolv.conf is what the kernel's DHCP and router
    # advertisements learned); these copies are for the tree as a root of its own (an ext4 volume on /linux), where an archive cannot know the network it will run on
    "etc/hosts": "127.0.0.1 localhost\n::1 localhost\n",
    "etc/hostname": "gensokyo\n",
    "etc/shells": "/bin/sh\n/bin/bash\n/bin/dash\n",
    "etc/resolv.conf": "nameserver 10.0.2.3\n",
}
SYSTEM_IDS = 1000                 # a system account has an id below this (Debian's policy), or is nobody / nogroup
# files copied from the machine the archive is made on: path -> source (read through symlinks, stored as plain files)
COPIES = {"etc/os-release": "/etc/os-release", "usr/lib/os-release": "/etc/os-release",
          # the terminal descriptions top (ncurses) looks for in /usr/share/terminfo
          "usr/share/terminfo/d/dumb": "/usr/share/terminfo/d/dumb", "usr/share/terminfo/l/linux": "/usr/share/terminfo/l/linux",
          "usr/share/terminfo/x/xterm": "/usr/share/terminfo/x/xterm", "usr/share/terminfo/v/vt100": "/usr/share/terminfo/v/vt100"}

FIXED_TIME = 1767225600           # 2026-01-01: the archive does not depend on when it was made

# --python: what is taken from the Python of this machine (Ubuntu 24.04: python3.12, a static interpreter with the common modules built in, a standard library in
# /usr/lib/python3.12 and the extension modules in its lib-dynload)
PYTHON_PRUNE_ANYWHERE = {"__pycache__", "test", "tests", "idle_test"}                  # directories never copied, at any depth
PYTHON_PRUNE_TOP = {"idlelib", "tkinter", "turtledemo", "ensurepip", "config-3.12-x86_64-linux-gnu", "pydoc_data"}      # in the top directory of the library only
PYTHON_PRUNE_FILES = {"turtle.py", "sitecustomize.py"}                                  # turtle needs tkinter; sitecustomize is a link into /etc/python3.12 (Debian's, empty of use)
# extension modules left out, by name prefix: the test modules, tkinter (X11 and Tk: tens of libraries), curses (ncurses and the terminfo database), the Berkeley and GNU dbm
# bindings (libdb is 2 MB and nothing here uses it; dbm falls back to its pure Python module), the sound card binding
PYTHON_DYNLOAD_SKIP = ("_test", "_xx", "xx", "_ctypes_test", "_tkinter", "_curses", "_dbm", "_gdbm", "ossaudiodev")
# directories a Python on Ubuntu puts on sys.path and that are absent here: empty, so that site.py finds them where it looks
PYTHON_EMPTY_DIRS = ["usr/lib/python3/dist-packages", "usr/local/lib/python3.12/dist-packages"]
# data a program may want and a base system always has: the C.UTF-8 locale (Python switches the C locale to it, PEP 538; 400 KB) and the time zone database (zoneinfo, 630 KB; the
# two names that are links into /etc, which the root does not have, are left out)
PYTHON_DATA_DIRS = ["/usr/lib/locale/C.utf8", "/usr/share/zoneinfo"]
PYTHON_DATA_SKIP = {"localtime", "posixrules"}

# --gcc: the C compiler of this machine (Ubuntu 24.04: gcc 13.3 and binutils 2.42). Programs from /usr/bin (the links gcc and cc lead to the driver, as and ld to the GNU ones), the
# parts of the compiler in /usr/libexec/gcc/<triplet>/<version>, the compiler's own files and headers in /usr/lib/gcc/<triplet>/<version>, the start-up files and the libraries
# of a dynamic link in /usr/lib/<triplet>, and the headers a C file includes in /usr/include.
GCC_PROGRAMS = ["gcc", "cc", "as", "ld", "ld.bfd"]
GCC_LIBEXEC = ["cc1", "collect2", "lto-wrapper", "liblto_plugin.so"]
GCC_LIB_FILES = ["crtbegin.o", "crtbeginS.o", "crtbeginT.o", "crtend.o", "crtendS.o", "libgcc.a", "libgcc_eh.a", "libgcc_s.so"]
GCC_ARCH_FILES = ["crt1.o", "crti.o", "crtn.o", "Scrt1.o", "rcrt1.o", "libc.so", "libc_nonshared.a", "libm.so", "libm.a", "libmvec.so", "libmvec.so.1", "libpthread.a", "libdl.a",
                  "librt.a", "libutil.a", "libanl.a"]
# the headers: whole directories of /usr/include (the top-level files are copied too); the C++ headers (12 MB), the driver, sound and rdma trees and Python's are not a C file's business
GCC_INCLUDE_DIRS = ["x86_64-linux-gnu", "linux", "asm-generic", "arpa", "net", "netinet", "protocols", "rpcsvc"]

# --apt: the package tools of this machine (Ubuntu 24.04: dpkg 1.22, apt 2.8). Programs by path; the libraries come from ldd as for every program.
APT_PROGRAMS = ["/usr/bin/dpkg", "/usr/bin/dpkg-deb", "/usr/bin/dpkg-query", "/usr/bin/dpkg-divert", "/usr/bin/dpkg-trigger", "/usr/bin/dpkg-split",
                "/usr/bin/dpkg-statoverride", "/usr/bin/dpkg-maintscript-helper", "/usr/bin/update-alternatives", "/usr/bin/apt", "/usr/bin/apt-get",
                "/usr/bin/apt-cache", "/usr/bin/apt-config", "/usr/bin/apt-mark", "/usr/bin/gpgv", "/usr/sbin/invoke-rc.d",
                # dpkg refuses to start without these two in PATH ("2 expected programs not found"); ldconfig is Ubuntu's wrapper script around ldconfig.real
                "/usr/sbin/ldconfig", "/usr/sbin/ldconfig.real", "/usr/sbin/start-stop-daemon",
                # what maintainer scripts and dpkg itself run besides the default root's tools
                "/usr/bin/find", "/usr/bin/xargs", "/usr/bin/diff", "/usr/bin/cmp", "/usr/bin/which", "/usr/bin/gzip", "/usr/bin/tar",
                # the accounts a package's maintainer script adds (shadow's useradd, as `adduser --system` runs it), with its settings below
                "/usr/sbin/useradd", "/usr/sbin/groupadd", "/usr/sbin/userdel", "/usr/sbin/groupdel"]
APT_SETTINGS = ["/etc/login.defs", "/etc/default/useradd"]             # files of the machine's packages, owned by them in the dpkg database
APT_METHODS = ["file", "copy", "store", "gpgv", "rred"]                 # /usr/lib/apt/methods: what a file: repository needs
# empty directories the tools expect: (path, mode)
APT_DIRS = [("var/lib/dpkg/info", 0o755), ("var/lib/dpkg/updates", 0o755), ("var/lib/dpkg/triggers", 0o755), ("var/lib/dpkg/alternatives", 0o755),
            ("var/lib/dpkg/parts", 0o700), ("etc/dpkg/dpkg.cfg.d", 0o755), ("etc/alternatives", 0o755), ("etc/apt/apt.conf.d", 0o755),
            ("etc/apt/preferences.d", 0o755), ("etc/apt/sources.list.d", 0o755), ("etc/apt/trusted.gpg.d", 0o755), ("etc/apt/keyrings", 0o755),
            ("etc/apt/auth.conf.d", 0o755), ("var/lib/apt/lists/partial", 0o700), ("var/cache/apt/archives/partial", 0o700), ("var/log/apt", 0o755),
            ("etc/init.d", 0o755), ("usr/share/doc", 0o755)]
# empty files the database consists of beside the status file
APT_EMPTY = ["var/lib/dpkg/available", "var/lib/dpkg/diversions", "var/lib/dpkg/statoverride", "var/lib/dpkg/lock", "var/lib/dpkg/lock-frontend",
             "var/lib/dpkg/triggers/Unincorp", "var/lib/dpkg/triggers/File", "var/log/dpkg.log", "etc/apt/sources.list"]
APT_COPIES = {"etc/dpkg/dpkg.cfg": "/etc/dpkg/dpkg.cfg"}
APT_DATA_DIRS = ["/usr/share/dpkg"]          # the architecture tables (cputable, ostable, tupletable): without them apt stops with "Error reading the CPU table"
# dependency fields left out of the status stanzas (see the docstring: the archive holds parts of packages, nothing of their dependencies)
DPKG_DROP_FIELDS = {"Depends", "Pre-Depends", "Recommends", "Suggests", "Enhances", "Breaks", "Conflicts", "Replaces"}

# --gui (docs/WAYLAND.md, phase W0): GTK 3 and the Wayland client libraries of this machine, and what a GTK program reads besides its libraries. The program is a GTK
# program of the distribution that opens the display and prints, gtk-query-settings (libgtk-3-bin); every library GTK needs comes with it through ldd (67 of them on
# Ubuntu 24.04: GTK, GDK, GLib, Pango, Cairo, HarfBuzz, FreeType, fontconfig, libwayland-client, -cursor and -egl, libxkbcommon, libepoxy, the X11 libraries GDK's other
# back end links ...).
GUI_PROGRAMS = ["/usr/bin/gtk-query-settings"]
# data trees: fonts with fontconfig's configuration (DejaVu, the fontconfig default), the GSettings schemas, the XKB data (libxkbcommon compiles a default keymap
# from it before the compositor sends one), the Adwaita and hicolor icon themes (with the cursors libwayland-cursor loads), the C.UTF-8 locale
GUI_DATA_DIRS = ["/usr/share/fonts/truetype/dejavu", "/etc/fonts", "/usr/share/fontconfig", "/usr/share/glib-2.0/schemas", "/usr/share/X11/xkb",
                 "/usr/share/icons/Adwaita", "/usr/share/icons/hicolor", "/usr/share/icons/default", "/usr/lib/locale/C.utf8"]
# gdk-pixbuf's loaders (PNG and JPEG are built in); the SVG one is left out: it pulls in librsvg (about 10 MB) and only symbolic icons need it
GUI_PIXBUF_DIR = "/usr/lib/x86_64-linux-gnu/gdk-pixbuf-2.0/2.10.0"
GUI_PIXBUF_SKIP = ("libpixbufloader-svg",)

# --mesa (docs/WAYLAND.md, phase W3): OpenGL ES and EGL through Mesa's software renderer (llvmpipe): GLVND's libEGL, which finds Mesa's through the vendor file, and
# libEGL_mesa with everything ldd names for it (libgallium with the drivers, libLLVM: about 220 MB on Ubuntu 24.04), and the DRI loader's names for the software driver.
MESA_LIBRARIES = ["/usr/lib/x86_64-linux-gnu/libEGL.so.1", "/usr/lib/x86_64-linux-gnu/libEGL_mesa.so.0", "/usr/lib/x86_64-linux-gnu/libGLESv2.so.2",
                  "/usr/lib/x86_64-linux-gnu/libGLX_mesa.so.0", "/usr/lib/x86_64-linux-gnu/libGL.so.1"]
MESA_FILES = ["/usr/share/glvnd/egl_vendor.d/50_mesa.json", "/usr/lib/x86_64-linux-gnu/dri/swrast_dri.so", "/usr/lib/x86_64-linux-gnu/dri/kms_swrast_dri.so",
              "/usr/share/drirc.d/00-mesa-defaults.conf"]

# --auth (docs/UNIFIED_ROOT.md, "State: Linux privileges"): the distribution's own account tools, which run set-user-ID root and check passwords through PAM: su
# (util-linux), sudo with its plug-ins and its own /etc/sudoers, passwd (shadow), and pam_unix's helper unix_chkpwd (set-group-ID shadow). Every PAM module of this machine goes
# in (1.6 MB: the stacks in /etc/pam.d name a dozen of them, and an absent one fails the whole stack), with /etc/pam.d, /etc/security and the files pam_env reads. /etc/sudoers
# is readable by root only, so an --auth build runs as root in WSL (the script asks for that by itself).
AUTH_PROGRAMS = ["/usr/bin/su", "/usr/bin/sudo", "/usr/bin/sudoedit", "/usr/bin/passwd", "/usr/sbin/unix_chkpwd", "/usr/sbin/visudo", "/usr/bin/login", "/usr/bin/groups",
                 "/usr/bin/stty"]                     # (stty: the terminal modes sudo leaves behind, tests/case_linux_privileges.py)
AUTH_TREES = ["/etc/pam.d", "/etc/security", "/usr/lib/x86_64-linux-gnu/security", "/usr/libexec/sudo"]
AUTH_FILES = ["/etc/sudoers", "/etc/sudo.conf", "/etc/login.defs", "/etc/environment", "/etc/default/locale", "/etc/sudoers.d/README"]
AUTH_DIRS = [("etc/sudoers.d", 0o750), ("var/lib/sudo", 0o700)]

# ---------------------------------------------------------------------------------------------------------------------------------------------------------------------


def in_wsl():
    """Runs this script again inside WSL's Ubuntu when it was started on Windows. Returns its exit status."""
    wsl = shutil.which("wsl.exe") or shutil.which("wsl")
    if not wsl:
        sys.exit("make-linux-root: no wsl.exe; run this script on a Linux with the programs you want (or install WSL with an Ubuntu)")

    def wsl_path(p):
        p = Path(p).resolve()
        return f"/mnt/{p.drive[0].lower()}/" + "/".join(p.parts[1:])

    args = sys.argv[1:]
    for i, a in enumerate(args):
        if a == "--out" and i + 1 < len(args):
            args[i + 1] = wsl_path(args[i + 1])
    sys.path.insert(0, str(Path(__file__).resolve().parent))
    import wslcap                                           # (a capped scope, one heavy WSL job at a time, enough free memory: tools/wslcap.py)
    try:
        return wslcap.call(["python3", wsl_path(__file__), *args], user="root" if "--auth" in args else None)     # (sudoers is root's to read)
    except RuntimeError as e:
        sys.exit(f"make-linux-root: {e}")


def merged(path):
    """The usr-merged spelling of an absolute path: /lib/x86_64-linux-gnu/libc.so.6 is usr/lib/x86_64-linux-gnu/libc.so.6 in the archive."""
    p = path.lstrip("/")
    first = p.split("/", 1)[0]
    return "usr/" + p if first in USR_MERGED else p


class Tree:
    """The archive being assembled: path (no leading slash) -> ("d", mode) | ("f", mode, bytes) | ("l", target)."""

    def __init__(self):
        self.entries = {}
        self.host_paths = set()                                     # every path of this machine a file or link was taken from (for the dpkg database of --apt)

    def _parents(self, path):
        parts = path.split("/")
        for i in range(1, len(parts)):
            self.entries.setdefault("/".join(parts[:i]), ("d", 0o755))

    def dir(self, path, mode=0o755):
        path = path.strip("/")
        self._parents(path)
        self.entries[path] = ("d", mode)

    def file(self, path, data, mode):
        path = path.strip("/")
        self._parents(path)
        self.entries[path] = ("f", mode, data)

    def link(self, path, target):
        path = path.strip("/")
        self._parents(path)
        self.entries[path] = ("l", target)

    def add_host_file(self, host_path):
        """Copies a file of this machine to the same place in the tree (usr-merged), with the symlinks along its name as symlinks: libfoo.so.1 -> libfoo.so.1.2.3 stays one."""
        cur = host_path
        for _ in range(10):
            self.host_paths.add(cur)
            at = merged(cur)
            if not os.path.islink(cur):
                break
            target = os.readlink(cur)
            self.link(at, target)
            cur = target if os.path.isabs(target) else os.path.normpath(os.path.join(os.path.dirname(cur), target))
        real = os.path.realpath(cur)
        self.host_paths.add(real)
        mode = os.stat(real).st_mode & 0o7777 & ~0o022              # nobody writes to the system files but root
        self.file(merged(cur), Path(real).read_bytes(), mode)


def system_accounts():
    """etc/passwd and etc/group of the archive: root and the system accounts of this machine (Ubuntu's base accounts and the ones its packages made: daemon, bin, sys,
    ..., _apt, messagebus, nobody), the accounts `linuxroot` merges into TouhouOS's. The people of this machine (ids from 1000 on) are left out, and so is every member of
    a group that is not one of the accounts kept: the archive says nothing about whoever made it."""
    users, groups = [], []
    for line in Path("/etc/passwd").read_text(encoding="utf-8").splitlines():
        f = line.split(":")
        if len(f) == 7 and f[2].isdigit() and (f[0] in ("root", "nobody") or int(f[2]) < SYSTEM_IDS):
            users.append(line)
    names = {u.split(":")[0] for u in users}
    for line in Path("/etc/group").read_text(encoding="utf-8").splitlines():
        f = line.split(":")
        if len(f) == 4 and f[2].isdigit() and (f[0] in ("root", "nogroup") or int(f[2]) < SYSTEM_IDS):
            f[3] = ",".join(m for m in f[3].split(",") if m in names)
            groups.append(":".join(f))
    return "".join(u + "\n" for u in users), "".join(g + "\n" for g in groups)


def ldd(path):
    """The libraries a program needs, as the dynamic linker of this machine resolves them: {soname: path}."""
    r = subprocess.run(["ldd", path], capture_output=True, text=True)
    libs = {}
    for line in r.stdout.splitlines():
        line = line.strip()
        if "=>" in line:
            name, _, rest = line.partition("=>")
            if rest.strip().startswith("/"):
                libs[name.strip()] = rest.strip().split(" ")[0]
        elif line.startswith("/"):                                  # the dynamic linker itself: "/lib64/ld-linux-x86-64.so.2 (0x...)"
            p = line.split(" ")[0]
            libs[os.path.basename(p)] = p
    return libs


def find_library(name):
    for d in ("/lib/x86_64-linux-gnu", "/usr/lib/x86_64-linux-gnu", "/lib64", "/usr/lib64"):
        p = os.path.join(d, name)
        if os.path.exists(p):
            return p
    return None


def add_python(t, libs, left_out):
    """--python: the interpreter, its standard library and the extension modules of this machine. The shared libraries that ldd names for the interpreter and for each
    module that went in are added to `libs` (soname -> path; build_tree copies them), and what was left out is appended to `left_out` as text."""
    exe = os.path.realpath("/usr/bin/python3")
    if not os.path.isfile(exe):
        sys.exit("make-linux-root: --python: /usr/bin/python3 is not here (apt install python3 on the machine the archive is made on)")
    lib = "/usr/lib/" + os.path.basename(exe)                       # /usr/lib/python3.12
    t.add_host_file("/usr/bin/python3")                              # the link python3 -> python3.12 and the interpreter itself
    libs.update(ldd(exe))
    skipped_dirs, skipped_mods, skipped_bytes = set(), [], 0
    for dirpath, dirnames, filenames in os.walk(lib):
        rel = os.path.relpath(dirpath, lib)
        top = rel == "."
        keep = []
        for d in sorted(dirnames):
            if d in PYTHON_PRUNE_ANYWHERE or (top and d in PYTHON_PRUNE_TOP):
                skipped_dirs.add(d)
                skipped_bytes += sum(os.path.getsize(os.path.join(a, b)) for a, _, bs in os.walk(os.path.join(dirpath, d)) for b in bs if os.path.isfile(os.path.join(a, b)))
            elif os.path.islink(os.path.join(dirpath, d)):
                t.link(os.path.join(dirpath, d).lstrip("/"), os.readlink(os.path.join(dirpath, d)))
            else:
                keep.append(d)
        dirnames[:] = keep
        t.dir(dirpath.lstrip("/"), 0o755)
        for f in sorted(filenames):
            full = os.path.join(dirpath, f)
            at = full.lstrip("/")
            if f.endswith((".pyc", ".pyo")) or (top and f in PYTHON_PRUNE_FILES):
                if top and f in PYTHON_PRUNE_FILES:
                    skipped_mods.append(f)
                continue
            if rel == "lib-dynload" and f.startswith(PYTHON_DYNLOAD_SKIP):
                skipped_mods.append(f.split(".")[0])
                continue
            if os.path.islink(full):
                target = os.readlink(full)
                resolved = target if os.path.isabs(target) else os.path.normpath(os.path.join(dirpath, target))
                if resolved.startswith(lib + "/") and os.path.exists(resolved):
                    t.link(at, target)                              # a link inside the library (the sysconfig data under its other name)
                else:
                    skipped_mods.append(f)
                continue
            if not os.path.isfile(full):
                continue
            t.file(at, Path(full).read_bytes(), os.stat(full).st_mode & 0o7777 & ~0o022)
            if rel == "lib-dynload":
                libs.update(ldd(full))
    for d in PYTHON_EMPTY_DIRS:
        t.dir(d)
    for d in PYTHON_DATA_DIRS:
        for dirpath, dirnames, filenames in os.walk(d):
            dirnames.sort()
            t.dir(merged(dirpath), 0o755)
            for f in sorted(filenames):
                if f not in PYTHON_DATA_SKIP:
                    t.add_host_file(os.path.join(dirpath, f))
    for f in ("/etc/services", "/etc/protocols"):                  # socket.getservbyname("http"), getprotobyname("tcp"): the netbase tables (16 KB)
        if os.path.exists(f):
            t.file(f.lstrip("/"), Path(os.path.realpath(f)).read_bytes(), 0o644)
    left_out.append(f"directories {', '.join(sorted(skipped_dirs))} of the standard library ({skipped_bytes / 1e6:.1f} MB)")
    left_out.append(f"extension modules and files {', '.join(sorted(set(skipped_mods)))}")


def add_gcc(t, libs, left_out):
    """--gcc: the C compiler of this machine and everything `gcc -c` and a dynamic `gcc hello.c -o hello` need (see GCC_* above). The shared libraries ldd names for each program are
    added to `libs`; what could not be found is appended to `left_out`."""
    driver = os.path.realpath("/usr/bin/gcc")
    if not os.path.isfile(driver):
        sys.exit("make-linux-root: --gcc: /usr/bin/gcc is not here (apt install gcc on the machine the archive is made on)")
    version = subprocess.run(["gcc", "-dumpfullversion"], capture_output=True, text=True).stdout.strip().split(".")[0]          # 13
    triplet = subprocess.run(["gcc", "-dumpmachine"], capture_output=True, text=True).stdout.strip()                           # x86_64-linux-gnu
    libexec = f"/usr/libexec/gcc/{triplet}/{version}"
    gcclib = f"/usr/lib/gcc/{triplet}/{version}"
    archlib = f"/usr/lib/{triplet}"
    missing = []
    for name in GCC_PROGRAMS:
        p = os.path.join("/usr/bin", name)
        if not os.path.exists(p):
            missing.append(name)
            continue
        t.add_host_file(p)
        libs.update(ldd(os.path.realpath(p)))
    for name in GCC_LIBEXEC:
        p = os.path.join(libexec, name)
        if not os.path.exists(p):
            missing.append(p)
            continue
        t.add_host_file(p)
        libs.update(ldd(os.path.realpath(p)))
    for base, names in ((gcclib, GCC_LIB_FILES), (archlib, GCC_ARCH_FILES)):
        for name in names:
            p = os.path.join(base, name)
            if os.path.exists(p):
                t.add_host_file(p)
            else:
                missing.append(p)
    n_headers = 0
    for dirpath, dirnames, filenames in os.walk(os.path.join(gcclib, "include")):               # the compiler's own headers: stddef.h, stdarg.h, the *intrin.h files
        dirnames[:] = sorted(dirnames)
        for f in sorted(filenames):
            t.add_host_file(os.path.join(dirpath, f))
            n_headers += 1
    for f in sorted(os.listdir("/usr/include")):                                                  # /usr/include/*.h
        p = os.path.join("/usr/include", f)
        if os.path.isfile(p):
            t.add_host_file(p)
            n_headers += 1
    for d in GCC_INCLUDE_DIRS:
        for dirpath, dirnames, filenames in os.walk(os.path.join("/usr/include", d)):
            dirnames[:] = sorted(dirnames)
            for f in sorted(filenames):
                t.add_host_file(os.path.join(dirpath, f))
                n_headers += 1
    t.dir("usr/local/include")
    t.dir("usr/local/lib")
    left_out.append(f"gcc {version} for {triplet}: {n_headers} headers; not included: g++ and the C++ headers and library, libc.a (no `gcc -static`), the sanitizers, the Fortran, OpenMP and LTO compilers")
    if missing:
        left_out.append("gcc files that were not found on this machine: " + ", ".join(missing))


def add_apt(t, libs, left_out):
    """--apt: dpkg, apt and what they expect around them (APT_* above). The shared libraries ldd names for each program and method are added to `libs`."""
    missing = []
    for p in APT_PROGRAMS + [f"/usr/lib/apt/methods/{m}" for m in APT_METHODS]:
        if not os.path.exists(p):
            missing.append(p)
            continue
        t.add_host_file(p)
        libs.update(ldd(os.path.realpath(p)))
    for p in APT_SETTINGS:
        if os.path.exists(p):
            t.add_host_file(p)
        else:
            missing.append(p)
    for path, mode in APT_DIRS:
        t.dir(path, mode)
    for path in APT_EMPTY:
        t.file(path, b"", 0o644)
    for at, src in APT_COPIES.items():
        if os.path.exists(src):
            t.file(at, Path(os.path.realpath(src)).read_bytes(), 0o644)
    for d in APT_DATA_DIRS:
        for dirpath, dirnames, filenames in os.walk(d):
            dirnames.sort()
            t.dir(merged(dirpath), 0o755)
            for f in sorted(filenames):
                t.add_host_file(os.path.join(dirpath, f))
    if missing:
        left_out.append("package tools not found on this machine: " + ", ".join(missing))


def add_auth(t, libs, left_out):
    """--auth: su, sudo, passwd, PAM and their configuration (AUTH_* above). The libraries ldd names for each program and every module and plug-in go into `libs`."""
    missing = []
    for p in AUTH_PROGRAMS:
        if not os.path.exists(p):
            missing.append(p)
            continue
        t.add_host_file(p)                                              # (the modes come along: su, sudo and passwd 4755, unix_chkpwd 2755)
        libs.update(ldd(os.path.realpath(p)))
    for d in AUTH_TREES:
        for dirpath, dirnames, filenames in os.walk(d):
            dirnames.sort()
            t.dir(merged(dirpath), os.stat(dirpath).st_mode & 0o7777)
            for f in sorted(filenames):
                full = os.path.join(dirpath, f)
                t.add_host_file(full)
                if f.endswith(".so") or ".so." in f:
                    libs.update(ldd(os.path.realpath(full)))
    for p in AUTH_FILES:
        if os.path.exists(p):
            t.add_host_file(p)
        else:
            missing.append(p)
    for path, mode in AUTH_DIRS:
        t.dir(path, mode)
    # every file of the archive is root's (write_tar), so unix_chkpwd's set-group-ID bit would make it set-group-ID root instead of shadow: it is dropped. su, sudo and
    # passwd run as root and read /etc/shadow themselves; only a caller that is not root (a screen locker) needs the helper.
    e = t.entries.get("usr/sbin/unix_chkpwd")
    if e and e[0] == "f":
        t.entries["usr/sbin/unix_chkpwd"] = ("f", e[1] & ~0o2000, e[2])
        left_out.append("the set-group-ID bit of unix_chkpwd (its group would be root in the archive)")
    if missing:
        left_out.append("account tools not found on this machine: " + ", ".join(missing))


def dpkg_database(t):
    """--apt: /var/lib/dpkg/status and info/PACKAGE.list for exactly the packages the archive's files come from (dpkg-query -S of every path taken from this machine).
    The stanzas are this machine's, without the dependency fields (DPKG_DROP_FIELDS). Returns the number of packages and a note for the file list."""
    owners = {}
    paths = sorted(p for p in t.host_paths if not any(c in p for c in "*?[]\\"))        # a path with a glob character would be read as a pattern
    for i in range(0, len(paths), 200):
        r = subprocess.run(["dpkg-query", "-S", *paths[i:i + 200]], capture_output=True, text=True)
        for line in r.stdout.splitlines():
            pkgs, sep, path = line.partition(": ")
            if not sep or not path.startswith("/") or pkgs.startswith("diversion "):
                continue
            for pkg in pkgs.split(", "):                                   # a path two packages share: "pkg1, pkg2: /path"
                owners.setdefault(pkg.strip(), set()).add(path.strip())
    names = sorted(owners)
    r = subprocess.run(["dpkg-query", "--status", *names], capture_output=True, text=True)
    stanzas = []
    for st in r.stdout.strip().split("\n\n"):
        lines, skip = [], False
        for line in st.splitlines():
            if line[:1] in (" ", "\t"):                                  # a continuation line belongs to the field above
                if not skip:
                    lines.append(line)
                continue
            skip = line.split(":", 1)[0] in DPKG_DROP_FIELDS
            if not skip:
                lines.append(line)
        if lines:
            stanzas.append("\n".join(lines))
    t.file("var/lib/dpkg/status", ("\n\n".join(stanzas) + "\n").encode(), 0o644)
    t.file("var/lib/dpkg/info/format", b"1\n", 0o644)     # the multiarch layout: a Multi-Arch: same package's files are in PKG:ARCH.list (without this file dpkg looks for PKG.list)
    for pkg in names:
        t.file(f"var/lib/dpkg/info/{pkg}.list", "".join(p + "\n" for p in sorted(owners[pkg])).encode(), 0o644)
        # PKG.md5sums: this machine's lines for the files the archive holds (dpkg --audit calls a package without one broken; dpkg --verify reads it)
        sums = []
        try:
            for line in Path(f"/var/lib/dpkg/info/{pkg}.md5sums").read_text(encoding="utf-8", errors="replace").splitlines():
                digest, sep, rel = line.partition("  ")
                if sep and "/" + rel in owners[pkg]:
                    sums.append(line + "\n")
        except OSError:
            pass
        t.file(f"var/lib/dpkg/info/{pkg}.md5sums", "".join(sums).encode(), 0o644)
    return len(names), f"dpkg database: {len(names)} packages whose files are in the archive ({', '.join(n.split(':')[0] for n in names)})"


def add_tree(t, top, skip=()):
    """Every file and symbolic link under the directory `top` of this machine, at the same place in the tree (a link keeps its target, and a target outside the
    directory comes along as a file); names that start with one of `skip` are left out. Returns the bytes added."""
    added = 0
    if not os.path.isdir(top):
        return 0
    for dirpath, dirnames, filenames in os.walk(top):
        dirnames.sort()
        t.dir(merged(dirpath), 0o755)
        for f in sorted(filenames) + sorted(d for d in dirnames if os.path.islink(os.path.join(dirpath, d))):
            if f.startswith(skip):
                continue
            full = os.path.join(dirpath, f)
            if os.path.islink(full) and not os.path.isfile(full):
                t.link(merged(full), os.readlink(full))             # a link to a directory, or one that leads nowhere: the link itself (os.walk does not go in)
            elif os.path.isfile(full):
                t.add_host_file(full)
                added += os.path.getsize(os.path.realpath(full))
    return added


def add_gui(t, libs, left_out):
    """--gui: GTK 3, its libraries (ldd of the GTK program) and the data a GTK program reads (GUI_DATA_DIRS), gdk-pixbuf's loaders and their cache."""
    for prog in GUI_PROGRAMS:
        if not os.path.exists(prog):
            sys.exit(f"make-linux-root: --gui: {prog} is not here (apt install libgtk-3-bin on the machine the archive is made on)")
        t.add_host_file(prog)
        libs.update(ldd(os.path.realpath(prog)))
    data = 0
    for d in GUI_DATA_DIRS:
        data += add_tree(t, d)
    loaders = os.path.join(GUI_PIXBUF_DIR, "loaders")
    if os.path.isdir(loaders):
        for f in sorted(os.listdir(loaders)):
            if f.endswith(".so") and not f.startswith(GUI_PIXBUF_SKIP):
                t.add_host_file(os.path.join(loaders, f))
                libs.update(ldd(os.path.join(loaders, f)))
        cache = os.path.join(GUI_PIXBUF_DIR, "loaders.cache")
        if os.path.exists(cache):                                  # the cache names every loader: the ones left out must not be in it
            blocks = Path(cache).read_text(encoding="utf-8").split("\n\n")
            kept = [b for b in blocks if not any(s in b for s in GUI_PIXBUF_SKIP)]
            t.file(merged(cache), "\n\n".join(kept).encode(), 0o644)
    left_out.append(f"GUI data: {data / 1e6:.1f} MB of fonts, icons, schemas and XKB data; gdk-pixbuf's SVG loader (librsvg) left out")


def add_mesa(t, libs, left_out):
    """--mesa: EGL and OpenGL ES through Mesa's llvmpipe (MESA_LIBRARIES with everything ldd names for them, MESA_FILES)."""
    missing = []
    for lib in MESA_LIBRARIES:
        if not os.path.exists(lib):
            missing.append(os.path.basename(lib))
            continue
        t.add_host_file(lib)
        libs.update(ldd(os.path.realpath(lib)))
    for f in MESA_FILES:
        if os.path.exists(f):
            t.add_host_file(f)
            if f.endswith(".so"):
                libs.update(ldd(os.path.realpath(f)))
        else:
            missing.append(f)
    if missing:
        left_out.append(f"Mesa files this machine does not have: {', '.join(missing)}")


def build_tree(programs, python=False, gcc=False, apt=False, gui=False, mesa=False, auth=False):
    t = Tree()
    for path, mode in DIRECTORIES:
        t.dir(path, mode)
    for path, target in SYMLINKS.items():
        t.link(path, target)
    skipped, libs, left_out = [], {}, []
    for name in programs:
        path = os.path.join("/usr/bin", name)
        if not os.path.exists(path):
            skipped.append(name)
            continue
        t.add_host_file(path)
        libs.update(ldd(os.path.realpath(path)))
    for name in LIBRARIES:
        p = find_library(name)
        if p:
            libs.setdefault(name, p)
        else:
            skipped.append(name)
    if python:
        add_python(t, libs, left_out)
    if gcc:
        add_gcc(t, libs, left_out)
    if apt:
        add_apt(t, libs, left_out)
    if gui:
        add_gui(t, libs, left_out)
    if mesa:
        add_mesa(t, libs, left_out)
    if auth:
        add_auth(t, libs, left_out)
    for path in sorted(set(libs.values())):
        t.add_host_file(path)
    if "dash" in programs and os.path.exists("/usr/bin/dash"):
        t.link("usr/bin/sh", "dash")                                # /bin/sh is dash, as on Ubuntu
    for path, content in ETC.items():
        t.file(path, content.encode(), 0o644)
    passwd, group = system_accounts()
    t.file("etc/passwd", passwd.encode(), 0o644)
    t.file("etc/group", group.encode(), 0o644)
    for at, src in COPIES.items():
        t.file(at, Path(os.path.realpath(src)).read_bytes(), 0o644)
    if apt:
        left_out.append(dpkg_database(t)[1])
    return t, skipped, left_out


def write_tar(tree, out, gzip):
    with tarfile.open(out, "w:gz" if gzip else "w", format=tarfile.GNU_FORMAT) as tf:
        for path in sorted(tree.entries):
            e = tree.entries[path]
            ti = tarfile.TarInfo(path)
            ti.mtime = FIXED_TIME
            ti.uid = ti.gid = 0
            ti.uname = ti.gname = "root"
            if e[0] == "d":
                ti.type, ti.mode = tarfile.DIRTYPE, e[1]
                tf.addfile(ti)
            elif e[0] == "l":
                ti.type, ti.mode, ti.linkname = tarfile.SYMTYPE, 0o777, e[1]
                tf.addfile(ti)
            else:
                ti.type, ti.mode, ti.size = tarfile.REGTYPE, e[1], len(e[2])
                tf.addfile(ti, io.BytesIO(e[2]))


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("--out", default=str(ROOT / "build" / "linux-inputs"), help="directory for linux-root.tar (default build/linux-inputs)")
    ap.add_argument("--gzip", action="store_true", help="compress the archive (linux-root.tar.gz)")
    ap.add_argument("--programs", help="comma-separated program names instead of the table at the top of this script")
    ap.add_argument("--python", action="store_true", help="add Python and its standard library (linux-root-python.tar)")
    ap.add_argument("--gcc", action="store_true", help="add the C compiler, the assembler, the linker and the headers (linux-root-gcc.tar)")
    ap.add_argument("--apt", action="store_true", help="add dpkg, apt and a dpkg database of the archive's own packages (linux-root-apt.tar)")
    ap.add_argument("--gui", action="store_true", help="add GTK 3, the Wayland client libraries, fonts, icons and schemas (linux-root-gui.tar)")
    ap.add_argument("--mesa", action="store_true", help="add EGL and OpenGL ES through Mesa's llvmpipe, about 220 MB (linux-root-mesa.tar; with --gui linux-root-gui-mesa.tar)")
    ap.add_argument("--auth", action="store_true", help="add su, sudo, passwd, PAM and sudoers (linux-root-auth.tar; runs as root in WSL)")
    args = ap.parse_args()
    if os.name == "nt":
        return in_wsl()
    programs = args.programs.split(",") if args.programs else PROGRAMS
    out = Path(args.out)
    out.mkdir(parents=True, exist_ok=True)
    tree, skipped, left_out = build_tree(programs, python=args.python, gcc=args.gcc, apt=args.apt, gui=args.gui, mesa=args.mesa, auth=args.auth)
    stem = ("linux-root" + ("-python" if args.python else "") + ("-gcc" if args.gcc else "") + ("-apt" if args.apt else "") + ("-gui" if args.gui else "")
            + ("-mesa" if args.mesa else "") + ("-auth" if args.auth else ""))      # each combination is an archive of its own: the default root stays what it was
    name = stem + (".tar.gz" if args.gzip else ".tar")
    write_tar(tree, out / name, args.gzip)
    total = sum(len(e[2]) for e in tree.entries.values() if e[0] == "f")
    files = sum(1 for e in tree.entries.values() if e[0] == "f")
    with open(out / (stem + ".txt"), "w", encoding="utf-8", newline="\n") as f:
        for path in sorted(tree.entries):
            e = tree.entries[path]
            f.write(f"{e[0]} {oct(e[1]) if e[0] != 'l' else '->'} {len(e[2]) if e[0] == 'f' else 0} {path}{' -> ' + e[1] if e[0] == 'l' else ''}\n")
        for line in left_out:
            f.write(f"# left out: {line}\n")
    digest = hashlib.sha256((out / name).read_bytes()).hexdigest()[:16]
    print(f"make-linux-root: {name}: {files} files, {len(tree.entries)} entries, {total / 1e6:.1f} MB of data, {(out / name).stat().st_size / 1e6:.1f} MB archive (sha256 {digest}...)")
    if skipped:
        print(f"make-linux-root: not found on this machine, left out: {', '.join(skipped)}")
    for line in left_out:
        print(f"make-linux-root: left out: {line}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
