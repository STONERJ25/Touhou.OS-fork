"""Phase 4 of docs/UNIFIED_ROOT.md: the root on disk. The Linux distribution lives on its own ext4 volume, OUTSIDEWORLD (a GPT partition of type "Linux filesystem
data" with that name, holding an ext4 filesystem with that label), which the kernel mounts on /.boundary/OutsideWorld when it is clean; its usr, var, opt, srv and etc
are bind mounts on /usr, /var, /opt, /srv and /etc, made before init starts (usr ... srv before the initrd's files arrive, etc once TouhouOS's files are in it
and read back: kernel/fs/mountpolicy.c, the bind mounts in kernel/fs/vfs.c; init merges the accounts, user/sbin/init.c). linuxroot installs onto it, apt and dpkg
write into it, and it all outlives a restart. What a crafted or damaged volume does at boot is tests/case_review_phase4.py's.

The test volume is made on the host by WSL's mkfs.ext4 with its own defaults (a journal, metadata checksums, 64bit ...: phase 3b writes them), 4 KiB blocks, on a
disk image with a HUMANVILLAGE partition beside it; after each guest WSL's e2fsck reads it (recovering its journal first, as Linux's mount would: TouhouOS's poweroff
syncs but does not unmount, so the volume still says needs_recovery). The test of a volume that was not shut down cleanly uses one without a journal, which the
next start leaves alone; the power cut on a journaled one is replayed by the next start. A way to make the volume on TouhouOS itself comes later.

    python tools/qemu-slot.py --slots 3 -- python tests/run_all.py phase4_
"""
import contextlib
import os
import re
import sys
import tarfile
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
sys.path.insert(0, str(Path(__file__).resolve().parent / "host"))
from harness import test, Qemu
import mkdisk
from case_storage import Image, hv_part, MIB
from case_linux import Inputs, TRACE
from case_linux_dyn import root_run, fetch_root, ROOT_PROMPT, skip_reason, tar_bytes, testix
from case_linux_apt import build_apt_inputs, APT_ROOT

OW_SIZE = 384 * MIB
OW = "/.boundary/OutsideWorld"
PLACES = ("/usr", "/var", "/opt", "/srv", "/etc")


def ow_image(name, files=None, journal=True):
    """A disk with HUMANVILLAGE (FAT, 64 MiB, holding FILES) and OUTSIDEWORLD (384 MiB, ext4 from mkfs.ext4 with its defaults and 4 KiB blocks, as the "ext4" profile
    of the ext4 tests; journal=False: without the journal). Returns (image, offset, length) of the ext4 partition."""
    import ext4img
    img = Image(name, 64 * MIB + OW_SIZE + 4 * MIB, [hv_part(files, size=64 * MIB), dict(name="OUTSIDEWORLD", kind="raw", size="rest", type=mkdisk.GPT_TYPE_LINUX)])
    _, parts = mkdisk.partitions(img.path)
    p = [x for x in parts if x["index"] == 2][0]
    off, length = p["offset"], p["length"]
    ext4img.linux(f"mke2fs -q -F -t ext4 -b 4096 {'' if journal else '-O ^has_journal '}-L OUTSIDEWORLD -E offset={off},root_owner=0:0 "
                  f"{ext4img.sh_quote(ext4img.lpath(img.path))} {length // 4096}", capture_output=True, timeout=600)
    return img, off, length


def e2fsck(img, off, length):
    """WSL's dumpe2fs -h and e2fsck -fn of the ext4 partition (copied out of the image first: e2fsck takes no offset), with no replay of the journal. (status of the
    check, what it said beyond its passes, "" or dumpe2fs's "Journal start" line when the volume says needs_recovery)."""
    import ext4img
    q = ext4img.sh_quote
    r = ext4img.linux(f"T=$(mktemp); dd if={q(ext4img.lpath(img.path))} of=$T bs=4096 skip={off // 4096} count={length // 4096} status=none; "
                      f"if dumpe2fs -h $T 2>/dev/null | grep -q '^Filesystem features:.*needs_recovery'; then "
                      f"dumpe2fs -h $T 2>/dev/null | grep '^Journal start:' | sed 's/^/JOURNAL needs_recovery, /'; fi; "
                      f"e2fsck -fn $T; s=$?; rm -f $T; exit $s", check=False, capture_output=True, text=True, errors="replace", timeout=900)
    lines = (r.stdout + r.stderr).splitlines()
    journal = " ".join(l[8:].split()) if (l := next((x for x in lines if x.startswith("JOURNAL ")), "")) else ""
    said = [l for l in lines if l and not l.startswith(("e2fsck 1.", "Pass ", "JOURNAL ")) and not (" files (" in l and " blocks" in l)]
    return r.returncode, said, journal


def replayed(img, off, length):
    """The ext4 partition replayed by WSL's e2fsck (`e2fsck -y -E journal_only` on a copy: the journal and the orphan list, no repair), then e2fsck -fn of it:
    (status of the check, what it said beyond its passes)."""
    import ext4img
    q = ext4img.sh_quote
    keep = Path(__file__).resolve().parent.parent / "build" / "phase4-cut-volume.img"            # (the cut volume as it was, for a look when this fails)
    r = ext4img.linux(f"T=$(mktemp); dd if={q(ext4img.lpath(img.path))} of=$T bs=4096 skip={off // 4096} count={length // 4096} status=none; "
                      f"cp --sparse=always $T {q(ext4img.lpath(keep))}; "
                      f"e2fsck -y -E journal_only $T >/dev/null 2>&1; e2fsck -fn $T; s=$?; rm -f $T; exit $s", check=False, capture_output=True, text=True,
                      errors="replace", timeout=900)
    said = [l for l in (r.stdout + r.stderr).splitlines() if l and not l.startswith(("e2fsck 1.", "Pass ")) and not (" files (" in l and " blocks" in l)]
    return r.returncode, said


def checked(img, off, length, when):
    """After a clean poweroff: the volume does not say needs_recovery (the shutdown unmounted it: storage_shutdown) and e2fsck -fn, with no replay, is clean."""
    rc, said, journal = e2fsck(img, off, length)
    print(f"     e2fsck -fn {when}: status {rc}" + (f" ({journal})" if journal else ", no needs_recovery") + ("" if not said else ": " + " | ".join(said[:8])))
    assert not journal, f"a clean poweroff left the volume saying needs_recovery ({journal}) {when}"
    assert rc == 0 and not said, f"e2fsck -fn {when}: {rc} {said[:20]}"


@contextlib.contextmanager
def guest(img, name, mem="1536M", words=""):
    """A guest booted as root with the image as its disk and a network card for the inputs server (words: more for the kernel's command line)."""
    with Inputs() as srv, Qemu(cmdline="text bootlog=off user=root" + TRACE + (" " + words if words else ""), name=name, net="virtio-net-pci", mem=mem,
                               disk=img.path) as vm:
        vm.expect(ROOT_PROMPT, timeout=300)
        yield srv, vm


def run(vm, cmd, timeout=180):
    return root_run(vm, cmd, timeout=timeout)


def poweroff(vm, timeout=120):
    """The poweroff applet: sync, the volumes clean, the machine stops."""
    vm.send("poweroff\n")
    assert vm.wait_exit(timeout) is not None, "the guest did not power off:\n" + vm.text()[-1500:]


def volume_taken(vm):
    """The kernel's line that it took the volume; the partition's name (vda2)."""
    said = re.search(r"\[Keine\] the Outside World is on (\S+) [^\n]*", vm.text())
    assert said, "the kernel did not take the OUTSIDEWORLD volume: " + "\n".join(l for l in vm.text().splitlines() if "Keine" in l or "ext4" in l)[-2000:]
    print("     " + said.group(0).strip())
    return said.group(1)


def places_are_mount_points(vm, dev):
    """/usr ... /etc are directories (no links), each a mount of the volume's directory, as /proc/mounts lists them, and so is the volume's own mount point."""
    out, rc = run(vm, "for p in " + " ".join(PLACES) + "; do readlink $p 2>/dev/null || echo dir; done; readlink /usr/bin/sh")
    assert out.split() == ["dir"] * 5 + ["/ScarletDevilMansion/bin/gapsh"], f"the places are mount points (no links), the fallback sh on the volume: {out!r}"
    out, rc = run(vm, f"grep '^/dev/{dev} ' /proc/mounts")
    lines = [re.sub(r" rw(,relatime)? 0 0$", " rw 0 0", l) for l in out.split("\n") if l]
    assert sorted(lines) == sorted(f"/dev/{dev} {p} ext4 rw 0 0" for p in (OW,) + PLACES), f"/proc/mounts: {out!r}"


@test
def phase4_apt_install_survives_a_restart():
    """The done-when of phase 4: the kernel mounts the OUTSIDEWORLD volume and binds its usr, var, opt, srv and etc on /usr ... /etc before init starts
    (TouhouOS's shared files are written into the volume's etc, and so is the DHCP's resolv.conf); linuxroot installs the apt root onto the volume, and a
    Linux program sees a Linux-shaped root (/proc/mounts and mountinfo as mount(8) reads them, /usr/.. is /, realpath and /proc/self/exe say /usr/...; the volume
    cannot be unmounted under its binds); apt-get installs two packages from a local repository; after a poweroff WSL's e2fsck -fn finds the volume clean; after a
    restart the packages are there and run (a program, its configuration file in /etc, dpkg's database), the accounts have their two keepers (a resident added
    before the restart comes back from HUMANVILLAGE, whose copy holds no system account, the distribution's accounts from the volume, with their shadow lines),
    and linuxroot says what is installed; linuxroot -d then takes the distribution off the volume again (what dpkg installed stays: it is not linuxroot's), and
    the volume is clean once more"""
    if skip_reason():
        print("SKIP:", skip_reason())
        return
    build_apt_inputs()
    img, off, length = ow_image("phase4-root")
    with img:
        with guest(img, "t-phase4-1") as (srv, vm):
            dev = volume_taken(vm)
            places_are_mount_points(vm, dev)
            out, rc = run(vm, f"grep -c ^root: /etc/passwd; cat /etc/hostname; ls -a /etc | grep -c outside; ls {OW}/etc/hostname")
            assert out.split() == ["1", "gensokyo", "0", f"{OW}/etc/hostname"], f"/etc is the volume's, with TouhouOS's shared files: {out!r}"
            fetch_root(vm, srv.port, APT_ROOT)
            out, rc = run(vm, f"grep -c '^nameserver 10.0.2.3$' /etc/resolv.conf; cmp /etc/resolv.conf {OW}/etc/resolv.conf && echo same")
            assert out.split() == ["1", "same"], f"the DHCP's resolv.conf is in the volume's /etc: {out!r}"
            run(vm, "mkdir -p /tmp/apt/repo")
            for n in ("apt/repo/hello-gensokyo_1.0_all.deb", "apt/repo/shrine-bell_1.0_all.deb", "apt/repo/Packages", "apt/repo/Packages.gz"):
                fetch_root(vm, srv.port, n)
            t0 = time.time()
            out, rc = run(vm, f"linuxroot /tmp/{APT_ROOT} 2>&1", timeout=900)
            print(f"     (linuxroot onto the volume: {time.time() - t0:.1f} s)")
            assert rc == 0 and "on the OUTSIDEWORLD volume: it outlives a restart" in out, f"linuxroot onto the volume: {rc} {out!r}"
            run(vm, f"rm /tmp/{APT_ROOT}")
            # what a Linux program sees: mount(8)'s /proc/mounts, mountinfo with the bound directory as the root of each place, one device for the volume's files
            out, rc = run(vm, f"/usr/bin/cat /proc/mounts | grep '^/dev/{dev} '")
            assert sorted(out.split("\n")[:-1]) == sorted(f"/dev/{dev} {p} ext4 rw,relatime 0 0" for p in (OW,) + PLACES), f"a Linux program's /proc/mounts: {out!r}"
            out, rc = run(vm, f"/usr/bin/cat /proc/self/mountinfo | grep ' - ext4 /dev/{dev} '")
            info = {f[4]: (f[2], f[3]) for f in (l.split() for l in out.split("\n") if l)}
            devs = {d for d, _ in info.values()}
            assert {p: r for p, (_, r) in info.items()} == {OW: "/", "/usr": "/usr", "/var": "/var", "/opt": "/opt", "/srv": "/srv", "/etc": "/etc"} and len(devs) == 1, \
                f"mountinfo: the root of each bind mount is its directory on the volume, one device: {out!r}"
            out, rc = run(vm, f"/usr/bin/stat -c '%d %i' / /usr/.. /usr/bin/../.. /etc/..; /usr/bin/stat -c '0:%d' /usr /etc {OW} /usr/bin/bash")
            st = out.split("\n")[:-1]
            assert len(set(st[:4])) == 1 and set(st[4:]) == devs and len(st) == 8, f"/usr/.. is /, and the volume's files have the device mountinfo names: {out!r} {devs}"
            out, rc = run(vm, "/usr/bin/realpath /bin/bash /usr/bin/../bin/bash /lib64; /usr/bin/readlink /proc/self/exe; "
                              "bash -c 'cd -P /usr/bin/../.. && /usr/bin/ls -d ScarletDevilMansion && pwd -P'")
            assert out == "/usr/bin/bash\n/usr/bin/bash\n/usr/lib64\n/usr/bin/readlink\nScarletDevilMansion\n/\n", f"realpath, /proc/self/exe and `..` from /usr: {out!r}"
            out, rc = run(vm, f"umount {OW} 2>&1; echo rc=$?")
            assert "busy" in out and out.rstrip().endswith("rc=1"), f"the volume cannot be unmounted under its binds: {out!r}"
            out, rc = run(vm, "printf '#!/bin/sh\\nexit 101\\n' > /usr/sbin/policy-rc.d; chmod 755 /usr/sbin/policy-rc.d; "
                              "echo 'deb [trusted=yes] file:/tmp/apt/repo ./' > /etc/apt/sources.list.d/local.list; apt-get update 2>&1 | tail -n 1", timeout=600)
            assert "Reading package lists" in out, f"apt-get update: {rc} {out!r}"
            t0 = time.time()
            out, rc = run(vm, "apt-get install -y shrine-bell 2>&1", timeout=900)
            print(f"     (apt-get install -y shrine-bell onto the volume: {time.time() - t0:.1f} s)")
            assert rc == 0 and "Setting up shrine-bell (1.0) ..." in out, f"apt-get install: {rc} {out!r}"
            out, rc = run(vm, f"hello-gensokyo; ls -l {OW}/usr/bin/hello-gensokyo | wc -l")
            assert out == "hello from a package; greeting: Reimu\n1\n", f"the package is on the volume: {out!r}"
            # a resident added now is kept on HUMANVILLAGE (root and the people only), the distribution's accounts on the volume
            out, rc = run(vm, "adduser -L youmu 2>&1; grep -c -E '^(_apt|daemon):' /HumanVillage/.system/etc/passwd; grep -c ^youmu: /HumanVillage/.system/etc/passwd")
            assert "youmu joins the Human Village" in out and out.rstrip().endswith("0\n1"), f"adduser with the root on disk: {out!r}"
            poweroff(vm)
            ended = re.search(r"\[Keine\] the Outside World's session ended[^\n]*", vm.text())
            assert ended, "the shutdown did not end the volume's session: " + "\n".join(l for l in vm.text().splitlines() if "Keine" in l or "ext4" in l)[-1500:]
            print("     " + ended.group(0).strip())
        checked(img, off, length, "after the first start")

        with guest(img, "t-phase4-2") as (srv, vm):
            assert "the Outside World is on" in vm.text(), "the volume was not taken at the second start"
            assert not re.search(r"ext4: \S+ (needed journal recovery|was not unmounted cleanly)", vm.text()), "the start after a clean poweroff took it for a crash"
            assert "the Outside World: /etc is the volume's, its accounts merged with root's and the people's" in vm.text(), "init merged the accounts"
            out, rc = run(vm, "ls -a /etc | grep -c outside; hello-gensokyo; cat /etc/hello-gensokyo.conf; dpkg -l shrine-bell hello-gensokyo | grep -c '^ii'; dpkg --audit; "
                              "echo audit=$?")
            assert out.startswith("0\n"), f"the accounts set aside for the merge are gone: {out!r}"
            out = out[2:]
            assert out == "hello from a package; greeting: Reimu\nReimu\n2\naudit=0\n", f"after a restart the packages are there: {out!r}"
            out, rc = run(vm, "grep -c -E '^(_apt|daemon|nobody):' /etc/passwd; grep -c -E '^(root|reimu|marisa|youmu):' /etc/passwd; grep -c ^youmu: /etc/shadow; "
                              "grep -c ^_apt: /etc/shadow; linuxroot; bash -c 'echo bash runs'")
            assert out.startswith("3\n4\n1\n1\n") and "on the OUTSIDEWORLD volume" in out and out.rstrip().endswith("bash runs"), \
                f"the accounts of both keepers (youmu from HUMANVILLAGE, the distribution's from the volume) and linuxroot after a restart: {out!r}"
            assert "/etc restored from the Human Village's records" in vm.text(), "Keine's records were restored (merged) at the second start"
            out, rc = run(vm, "linuxroot -d 2>&1", timeout=600)
            print("     " + "\n     ".join(l for l in out.splitlines() if l.startswith("linuxroot: removed") or l.startswith("linuxroot: kept")))
            assert rc == 0 and "linuxroot: removed" in out, f"linuxroot -d on the volume: {rc} {out!r}"
            out, rc = run(vm, "readlink /usr/bin/sh; ls /usr/bin/bash 2>&1; grep -c -E '^(_apt|daemon):' /etc/passwd; linuxroot")
            assert out.startswith("/ScarletDevilMansion/bin/gapsh\n") and "No such file" in out and "\n0\n" in out and "no Linux root" in out, f"after -d: {out!r}"
            poweroff(vm)
        checked(img, off, length, "after linuxroot -d")


@test
def phase4_binds_and_top_links():
    """The bind mounts by hand and the links at the top. mount -t bind shows a directory at a second place (a bind of the bind on /usr shows the volume's usr) and
    umount takes it away; /usr itself can be unmounted (the RAM root's /usr is seen again, the volume keeps its files) and bound again; a directory walk goes up out
    of a bind to /; the volume cannot be unmounted while a bind shows one of its directories. linuxroot writes the archive's link at the top (lib32 -> usr/lib32) on
    the volume's top as well as in RAM and lists both; the kernel makes the RAM root's link again from the volume's at the next start, the distribution's accounts
    come back from the volume (init's merge), etckeep says they are kept on the OUTSIDEWORLD volume, and linuxroot -d takes both links away"""
    if skip_reason():
        print("SKIP:", skip_reason())
        return
    img, off, length = ow_image("phase4-binds", {"/testix.tar.gz": tar_bytes(testix(), True, tarfile.PAX_FORMAT)})
    with img:
        with guest(img, "t-phase4-binds", mem="768M") as (srv, vm):
            dev = volume_taken(vm)
            places_are_mount_points(vm, dev)
            out, rc = run(vm, "mkdir /BambooForest/b; mount -t bind /usr /BambooForest/b; readlink /BambooForest/b/bin/sh; grep -c ' /BambooForest/b ext4 ' /proc/mounts; "
                              "umount /BambooForest/b; ls -A /BambooForest/b | wc -l")
            assert out == "/ScarletDevilMansion/bin/gapsh\n1\n0\n", f"a bind of the bind on /usr, and its umount: {out!r}"
            out, rc = run(vm, f"touch /usr/.mark; umount /usr; ls /usr/.mark 2>&1; ls {OW}/usr/.mark; readlink /usr/bin/sh; "
                              f"mount -t bind {OW}/usr /usr; ls /usr/.mark; rm /usr/.mark")
            assert "No such file" in out and out.endswith(f"{OW}/usr/.mark\n/ScarletDevilMansion/bin/gapsh\n/usr/.mark\n"), f"umount /usr and bind it again: {out!r}"
            out, rc = run(vm, "cd /usr/bin; cd ../..; ls -d ScarletDevilMansion; cd /etc/..; ls -d Hakurei; cd /")
            assert out == "ScarletDevilMansion\nHakurei\n", f"up out of a bind: {out!r}"
            out, rc = run(vm, f"umount {OW} 2>&1; echo rc=$?")
            assert "busy" in out and out.rstrip().endswith("rc=1"), f"the volume cannot be unmounted under its binds: {out!r}"

            out, rc = run(vm, "linuxroot /HumanVillage/testix.tar.gz 2>&1", timeout=300)
            assert rc == 0 and "on the OUTSIDEWORLD volume: it outlives a restart" in out and "accounts added on the OUTSIDEWORLD volume" in out, out
            out, rc = run(vm, f"readlink /lib32 {OW}/lib32; grep -E '^link (/lib32|{OW}/lib32)$' /var/lib/touhouos/linuxroot.manifest")
            assert out == f"usr/lib32\nusr/lib32\nlink /lib32\nlink {OW}/lib32\n", f"the link at the top, in RAM and on the volume, both listed: {out!r}"
            out, rc = run(vm, "etckeep save passwd")
            assert out.strip() == "etckeep: /etc/passwd is kept on the volume, without the Linux distribution's 3 accounts (on the OUTSIDEWORLD volume)", out
            out, rc = run(vm, "etckeep status | grep '^passwd '")
            assert "same as the live file but for the Linux distribution's 3 accounts, kept on the OUTSIDEWORLD volume" in out, out
            poweroff(vm)
        checked(img, off, length, "after the install")

        with guest(img, "t-phase4-binds2", mem="768M") as (srv, vm):
            volume_taken(vm)
            assert "the Outside World: /etc is the volume's, its accounts merged with root's and the people's" in vm.text(), "init merged the accounts"
            out, rc = run(vm, "readlink /lib32; ls -d /lib32/; grep -c -E '^(daemon|bin|nobody):' /etc/passwd; grep -c -E '^(daemon|bin|nobody):' /etc/shadow; "
                              "grep -c -E '^(audio|nogroup):' /etc/group; grep -c '^reimu:' /etc/passwd; ls -a /etc | grep -c outside")
            assert out == "usr/lib32\n/lib32/\n3\n3\n2\n1\n0\n", f"after a restart: the link at the top again, the distribution's accounts from the volume: {out!r}"
            out, rc = run(vm, "linuxroot -d 2>&1", timeout=300)
            assert rc == 0 and "linuxroot: removed" in out, out
            out, rc = run(vm, f"ls -d /lib32 {OW}/lib32 2>&1 | grep -c 'No such file'; grep -c -E '^(daemon|bin|nobody):' /etc/passwd")
            assert out == "2\n0\n", f"linuxroot -d took both links and the accounts away: {out!r}"
            poweroff(vm)
        checked(img, off, length, "after -d")


@test
def phase4_power_cut_during_apt_install_replays():
    """The power goes in the middle of an apt install on the journaled volume, at a point that always leaves a transaction to replay: the first start runs with
    `ext4.stopcommit=.dpkg-new` (docs/EXT4.md, "A stop point for tests"), so the ext4 driver freezes the volume right after the first commit that follows a name
    with .dpkg-new in it (dpkg unpacking the first file of hello-gensokyo, and its fsync of it): from then on nothing reaches the disk, and QEMU is stopped once the
    kernel says so. The volume then says needs_recovery and its journal holds that commit; a copy replayed by WSL's e2fsck is clean (the committed state is whole:
    this check found the first per-file fsync committing blocks without the inodes that own them). The next start's read-write mount replays it (the log says how many
    transactions), so the volume is used: the distribution is there (bash runs, dpkg reads its database), dpkg finishes what it was doing (dpkg --configure -a,
    then apt-get install again), the package runs and dpkg's audit is clean; after a poweroff WSL's e2fsck finds the volume clean. (Until lazy checkpointing the
    cut fell at a random moment of a write-and-sync loop, and the next start often found the journal empty: a replay was likely, not certain.)"""
    if skip_reason():
        print("SKIP:", skip_reason())
        return
    build_apt_inputs()
    repo = ("apt/repo/hello-gensokyo_1.0_all.deb", "apt/repo/shrine-bell_1.0_all.deb", "apt/repo/Packages", "apt/repo/Packages.gz")
    img, off, length = ow_image("phase4-cut")
    with img:
        with guest(img, "t-phase4-cut1", words=("ext4.stopcommit=.dpkg-new " + os.environ.get("TOUHOU_EXT4_WORDS", "")).strip()) as (srv, vm):   # (more words for a look: ext4.eager)
            volume_taken(vm)
            assert re.search(r"ext4: \S+: the test stop point is set \(ext4\.stopcommit=\.dpkg-new\)", vm.text()), "the kernel did not take the stop point word"
            fetch_root(vm, srv.port, APT_ROOT)
            run(vm, "mkdir -p /tmp/apt/repo")
            for n in repo:
                fetch_root(vm, srv.port, n)
            out, rc = run(vm, f"linuxroot /tmp/{APT_ROOT} 2>&1", timeout=900)
            assert rc == 0 and "on the OUTSIDEWORLD volume" in out, f"linuxroot onto the volume: {rc} {out!r}"
            out, rc = run(vm, "printf '#!/bin/sh\\nexit 101\\n' > /usr/sbin/policy-rc.d; chmod 755 /usr/sbin/policy-rc.d; "
                              "echo 'deb [trusted=yes] file:/tmp/apt/repo ./' > /etc/apt/sources.list.d/local.list; apt-get update 2>&1 | tail -n 1; sync", timeout=600)
            assert "Reading package lists" in out, f"apt-get update: {rc} {out!r}"
            assert "the test stop point (ext4.stopcommit)" not in vm.text(), "the stop point came before the install"
            vm.send("apt-get install -y shrine-bell 2>&1\n")
            stop = vm.expect(r"ext4: the test stop point \(ext4\.stopcommit\): transaction (\d+) is committed in the journal", timeout=600)
            print("     " + re.search(r"ext4: the test stop point[^\n]*", vm.text()).group(0).strip())
            # the power goes now: dpkg was unpacking hello-gensokyo, and the disk stopped right after the commit of its fsync
        rc, said, journal = e2fsck(img, off, length)
        print(f"     (after the power cut the volume says: {journal or 'no needs_recovery'})")
        start = re.search(r"Journal start:\s*(\d+)", journal)
        assert start and int(start.group(1)) > 0, f"the stop point must leave a committed transaction in the journal: {journal!r}"
        rc, said = replayed(img, off, length)
        print(f"     (the cut image replayed by e2fsck, then e2fsck -fn: status {rc}{': ' + ' | '.join(said[:6]) if said else ''})")
        assert rc == 0 and not said, f"the committed state at the stop point, replayed by e2fsck, is not clean: {rc} {said[:20]}"
        with guest(img, "t-phase4-cut2") as (srv, vm):
            volume_taken(vm)
            rec = re.search(r"ext4: \S+ needed journal recovery[^\n]*", vm.text())
            assert rec, "the next start did not replay the journal: " + "\n".join(l for l in vm.text().splitlines() if "ext4" in l or "Outside" in l)[-2000:]
            said = re.search(r"(\d+) committed transactions of its journal were written to their places \((\d+) blocks\)", rec.group(0))
            assert said and int(said.group(1)) >= 1, rec.group(0)
            print(f"     (after the power cut: {said.group(1)} transaction(s) of {said.group(2)} blocks replayed by the mount)")
            out, rc = run(vm, "bash -c 'echo bash runs'; dpkg-query -W -f='${Package} ${Status}\\n' hello-gensokyo shrine-bell 2>&1")
            assert out.startswith("bash runs\n"), f"the distribution after the power cut: {out!r}"
            print("     (dpkg after the cut: " + "; ".join(out.splitlines()[1:]) + ")")
            run(vm, "mkdir -p /tmp/apt/repo")
            for n in repo:                                                      # (the repository was in RAM)
                fetch_root(vm, srv.port, n)
            out, rc = run(vm, "dpkg --configure -a 2>&1 | tail -n 2; apt-get install -y shrine-bell 2>&1 | tail -n 2", timeout=900)
            out, rc = run(vm, "hello-gensokyo; cat /etc/hello-gensokyo.conf; dpkg -l shrine-bell hello-gensokyo | grep -c '^ii'; dpkg --audit; echo audit=$?")
            assert out == "hello from a package; greeting: Reimu\nReimu\n2\naudit=0\n", f"the install finished after the power cut: {out!r}"
            poweroff(vm)
        checked(img, off, length, "after the power cut and the finished install")


@test
def phase4_unclean_volume_leaves_ram():
    """A volume without a journal that the power went out on while it was being written (QEMU stopped, no sync) says "not clean": the next start does not use it,
    the Linux distribution's places stay in RAM (/usr a directory with the two fallbacks, /etc the initrd's, nothing mounted on them) with one line from Keine saying
    why; a partition named OUTSIDEWORLD that holds no ext4 volume of that label is not used either, with a line. (A journaled volume is replayed instead:
    phase4_power_cut_during_apt_install_replays.)"""
    if skip_reason():
        print("SKIP:", skip_reason())
        return
    img, off, length = ow_image("phase4-unclean", journal=False)
    with img:
        with guest(img, "t-phase4-dirty", mem="512M") as (srv, vm):
            out, rc = run(vm, "grep -c ' /usr ext4 ' /proc/mounts")
            assert out.strip() == "1", out
            vm.send("while true; do echo busy >> /usr/busy; done &\n")
            time.sleep(1.5)                                                     # (the flusher writes after a second of quiet: there is none)
        with guest(img, "t-phase4-ram", mem="512M") as (srv, vm):
            line = re.search(r"\[Keine\] the OUTSIDEWORLD volume on \S+ cannot be used[^\n]*", vm.text())
            print("     " + (line.group(0).strip() if line else "(no line)"))
            assert line, "\n".join(l for l in vm.text().splitlines() if "Keine" in l)[-3000:]
            out, rc = run(vm, "readlink /usr 2>/dev/null; ls -d /usr; readlink /usr/bin/sh; readlink /etc 2>/dev/null; ls /etc/passwd; "
                              "grep -c -E ' /(usr|etc|\\.boundary/OutsideWorld) ' /proc/mounts")
            assert out == "/usr\n/ScarletDevilMansion/bin/gapsh\n/etc/passwd\n0\n", f"the places stay in RAM: {out!r}"
    # a partition named OUTSIDEWORLD without the ext4 volume of that label
    plain = Image("phase4-named", 64 * MIB + 64 * MIB + 4 * MIB, [hv_part(size=64 * MIB), dict(name="OUTSIDEWORLD", kind="raw", size="rest", type=mkdisk.GPT_TYPE_LINUX)])
    with plain:
        with guest(plain, "t-phase4-named", mem="512M") as (srv, vm):
            line = re.search(r"\[Keine\] the partition \S+ is named OUTSIDEWORLD but is not the Linux distribution's volume[^\n]*", vm.text())
            print("     " + (line.group(0).strip()[:160] if line else "(no line)"))
            assert line, "\n".join(l for l in vm.text().splitlines() if "Keine" in l)[-3000:]
            out, rc = run(vm, "ls -d /usr; readlink /usr/bin/sh")
            assert out == "/usr\n/ScarletDevilMansion/bin/gapsh\n", out
