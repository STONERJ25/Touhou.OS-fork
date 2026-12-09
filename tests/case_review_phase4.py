"""The independent review of phase 4 (review-phase4, 2026-12-08; docs/reviews/2026-12-08-phase4.md): what a crafted or damaged OUTSIDEWORLD volume does at boot.

At every start the kernel mounts the ext4 volume labelled OUTSIDEWORLD read-write, binds its usr, var, opt, srv and etc on /usr ... /etc, sets its account files
aside, unpacks the initrd's /etc files into it, and init merges the accounts (kernel/fs/mountpolicy.c, kernel/fs/initrd.c, user/sbin/init.c). These tests build
volumes the way an attacker or a damaged disk would leave them (mke2fs -d from a tree laid out in WSL as root, sometimes patched afterwards) next to a HUMANVILLAGE
partition, boot them, and look at what happened. Each asserts what SHOULD happen; a test that is marked @xfail shows a finding that still stands. F1, F2, F3,
F6, F7 and F8 were fixed on 2026-12-08 (branch agent/fix-phase4: kernel/fs/mountpolicy.c, initrd.c, vfs_bind, etc_merge_accounts; the review document says how):
their tests pass, and they and the tests added with the fix show the rest of it (outsideworld=, the merge never reading through a link, the shutdown's SIGTERM).

    python tools/qemu-slot.py --slots 3 -- python tests/run_all.py review_phase4_
"""
import contextlib
import re
import struct
import sys
import uuid
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
sys.path.insert(0, str(Path(__file__).resolve().parent.parent / "tools"))
from harness import test, xfail, Qemu, BUILD
import mkdisk
from case_storage import Image, hv_part, MIB
from case_linux_dyn import root_run, ROOT_PROMPT, skip_reason

OW_MIB = 64
KERNEL_FAULT = re.compile(r"KERNEL PANIC|a second incident|EXCEPTION \d+:|soft lockup:|\[Alice\] no init")      # (kernel/panic.c, trap.c, the watchdog, main.c)


def crafted_disk(name, tree, patch="", hv_files=None, hv=True):
    """A GPT disk with HUMANVILLAGE (FAT, 64 MiB, holding HV_FILES; hv=False: none) and a partition of type Linux filesystem data named OUTSIDEWORLD whose ext4
    volume (label OUTSIDEWORLD, 4 KiB blocks, mkfs.ext4's defaults: a journal, metadata_csum) mke2fs -d makes from a tree: TREE is a shell script run as root in
    WSL in the tree's empty directory; PATCH runs afterwards with $V naming the volume file (debugfs -w, a python3 byte patch ...). Returns the Image."""
    import wslcap
    ow = dict(name="OUTSIDEWORLD", kind="raw", size="rest", type=mkdisk.GPT_TYPE_LINUX)
    img = Image(name, (64 * MIB if hv else 0) + OW_MIB * MIB + 4 * MIB, [hv_part(hv_files or {}, size=64 * MIB), ow] if hv else [ow])
    _, parts = mkdisk.partitions(img.path)
    p = [x for x in parts if x["index"] == (2 if hv else 1)][0]
    off, length = p["offset"], p["length"]
    disk = "/mnt/" + str(img.path)[0].lower() + "/" + str(img.path)[3:].replace("\\", "/")
    script = (f"set -e; T=$(mktemp -d); V=$(mktemp); cd $T; {tree}\ncd /; "
              f"mke2fs -q -F -t ext4 -b 4096 -L OUTSIDEWORLD -E root_owner=0:0 -d $T $V {length // 4096}; {patch}\n"
              f"dd if=$V of='{disk}' bs=4096 seek={off // 4096} conv=notrunc status=none; rm -rf $T $V; echo built")
    r = wslcap.run(["sh", "-c", script], user="root", light=True, capture_output=True, text=True, timeout=600)
    assert r.returncode == 0 and "built" in r.stdout, f"cannot build the volume {name}: {r.stdout}{r.stderr}"
    return img


BASE_TREE = ("mkdir -p usr/bin usr/sbin usr/lib var/lib opt srv etc; "
             "printf 'root:x:0:0:root:/root:/bin/bash\\ndaemon:x:1:1:daemon:/usr/sbin:/usr/sbin/nologin\\n' > etc/passwd; "
             "printf 'root:x:0:\\ndaemon:x:1:\\n' > etc/group; printf 'root:*:19000:0:99999:7:::\\ndaemon:*:19000:0:99999:7:::\\n' > etc/shadow; "
             "chmod 600 etc/shadow; echo outside > etc/hostname; ")


@contextlib.contextmanager
def booted(img, name, mem="768M"):
    """A guest booted as root from the image, its root shell ready; afterwards the serial log is checked for a kernel fault. A start that ends at a login prompt
    instead (init found no account called root: /etc/passwd could not be read) fails at once with that reason."""
    with Qemu(cmdline="text bootlog=off user=root", name=name, mem=mem, disk=img.path) as vm:
        m = vm.expect(ROOT_PROMPT + "|gensokyo login: ", timeout=150)
        assert m.group(0) != "gensokyo login: ", f"{name}: the start ended at a login prompt: init found no account called root (/etc/passwd unreadable): " + \
            " | ".join(l for l in vm.text().splitlines() if "Keine" in l or "Hakurei" in l)[-1500:]
        yield vm
        bad = [l for l in vm.text().splitlines() if KERNEL_FAULT.search(l)]
        assert not bad, f"{name}: the kernel faulted: {bad[:5]}"


def run(vm, cmd, timeout=120):
    return root_run(vm, cmd, timeout=timeout)


def keine(vm):
    return "\n".join(l for l in vm.text().splitlines() if "Keine" in l and ("Outside" in l or "OUTSIDE" in l or "ext4" in l))


@test
def review_phase4_a_link_at_the_volumes_etc_is_not_followed():
    """F2. The volume's `etc` is a symbolic link to /HumanVillage/reimu/notes. SHOULD: the volume is not used (or its etc is not bound), and nothing is written into
    the resident's directory. Shown in the review: /etc is bound to the resident's FAT directory, the initrd's passwd, group and shadow are written there (owned by
    the resident, who could then give herself uid 0), and init merges the accounts in it. Since the fix: the volume is not used (Keine names the link), /etc is the
    RAM one, the resident's directory holds only her file."""
    if skip_reason():
        print("SKIP:", skip_reason())
        return
    img = crafted_disk("rp4-etc-link", BASE_TREE.replace("etc;", "etc-real;").replace(" etc/", " etc-real/") + "ln -s /HumanVillage/reimu/notes etc",
                       hv_files={"/reimu/notes/keep.txt": b"reimu's notes\n"})
    with img:
        with booted(img, "t-rp4-etc-link") as vm:
            print("     " + keine(vm).replace("\n", "\n     ")[:1500])
            out, rc = run(vm, "ls /HumanVillage/reimu/notes | tr '\\n' ' '; echo; grep ' /etc ' /proc/mounts; ls -l /etc/passwd /etc/shadow; "
                              "su reimu -c 'echo toor2:x:0:0::/root:/ScarletDevilMansion/bin/gapsh >> /etc/passwd' && grep -c '^toor2:x:0:' /etc/passwd")
            print("     " + out.replace("\n", "\n     "))
            assert out.split("\n")[0].split() == ["keep.txt"], f"the initrd's files were written into the resident's directory through the volume's etc link: {out!r}"
            assert re.search(r"is not used: its etc is a symbolic link to /HumanVillage/reimu/notes", keine(vm)), keine(vm)
            assert " /etc " not in out and not out.rstrip().endswith("1"), f"/etc is not a mount, and reimu cannot write /etc/passwd: {out!r}"


@test
def review_phase4_the_initrd_never_writes_through_a_volume_link():
    """F1. The volume holds etc/.outside-passwd (as a start that did not reach init's merge leaves it) and etc/passwd as a link to a resident's file on HUMANVILLAGE.
    SHOULD: the resident's file is untouched. Shown in the review: it holds the initrd's passwd afterwards (the same works for any path the kernel can open for
    writing: /ScarletDevilMansion/sbin/init, which the archive unpacks before etc/, a /dev node of a writable disk). Since the fix: Keine removes the link with a
    line, TouhouOS's passwd takes its place as a file, and the merge with the set-aside copy runs as on any start."""
    if skip_reason():
        print("SKIP:", skip_reason())
        return
    img = crafted_disk("rp4-passwd-link", BASE_TREE + "cp etc/passwd etc/.outside-passwd; rm etc/passwd; ln -s /HumanVillage/reimu/diary.txt etc/passwd",
                       hv_files={"/reimu/diary.txt": b"Dear diary, today the shrine was quiet.\n"})
    with img:
        with booted(img, "t-rp4-passwd-link") as vm:
            out, rc = run(vm, "cat /HumanVillage/reimu/diary.txt; ls -l /etc/passwd | cut -c1; grep -c '^root:x:0:0:' /etc/passwd; grep -c ' /etc ' /proc/mounts")
            print("     " + out.replace("\n", "\n     ")[:800])
            assert out.startswith("Dear diary"), f"the resident's file was overwritten through the volume's etc/passwd link: {out!r}"
            assert out.split("\n")[1:4] == ["-", "1", "1"], f"/etc is the volume's, its passwd a file with root in it: {out!r}"
            assert "etc/passwd on the volume was a symbolic link to /HumanVillage/reimu/diary.txt: removed" in vm.text(), keine(vm)


@test
def review_phase4_the_initrd_never_writes_through_a_volume_link_to_a_disk():
    """As above, with two links: etc/passwd to /dev/vda (the whole disk) and etc/group to /dev/vda1 (the HUMANVILLAGE partition), both writable on a test
    machine (no blk.ro; on the Dell blk.ro keeps the whole disk but blk.rw= names exactly the HUMANVILLAGE partition). SHOULD: the disk's first sector (the GPT's
    protective MBR) and HUMANVILLAGE's boot sector are what they were. Shown in the review: the MBR sector begins with the initrd's passwd for good; the FAT boot
    sector begins with its group until the FAT driver writes its own copy back at the next sync (a crash before that leaves HUMANVILLAGE without one). Fixed (F1):
    both links are removed with a line and nothing reaches either device."""
    if skip_reason():
        print("SKIP:", skip_reason())
        return
    img = crafted_disk("rp4-passwd-dev", BASE_TREE + "cp etc/passwd etc/.outside-passwd; cp etc/group etc/.outside-group; rm etc/passwd etc/group; "
                                                     "ln -s /dev/vda etc/passwd; ln -s /dev/vda1 etc/group")
    with img:
        _, parts = mkdisk.partitions(img.path)
        hv = [x for x in parts if x["index"] == 1][0]
        with open(img.path, "rb") as f:
            mbr_before = f.read(16)
            f.seek(hv["offset"])
            hv_before = f.read(16)
        with booted(img, "t-rp4-passwd-dev") as vm:
            out, rc = run(vm, "dd if=/dev/vda1 bs=12 count=1 2>/dev/null; echo; dd if=/dev/vda bs=12 count=1 2>/dev/null; echo")
            print(f"     in the guest, before any sync: /dev/vda1 begins {out.splitlines()[0]!r}, /dev/vda {out.splitlines()[1]!r}")
        with open(img.path, "rb") as f:
            mbr_after = f.read(16)
            f.seek(hv["offset"])
            hv_after = f.read(16)
        print(f"     after the guest: the disk's sector 0 {mbr_before!r} -> {mbr_after!r}; HUMANVILLAGE {hv_before!r} -> {hv_after!r}")
        assert mbr_after == mbr_before and not out.startswith("root:"), f"a sector was overwritten through the volume's links: {out!r} {mbr_after!r}"
        assert not any(l.startswith("root:") for l in out.splitlines()), f"a device was written through the volume's links: {out!r}"


@test
def review_phase4_the_initrd_never_overwrites_init_through_a_volume_link():
    """F1. etc/.outside-passwd present, etc/passwd a link to /ScarletDevilMansion/sbin/init. SHOULD: init starts and the root shell comes. Shown in the review:
    the archive writes init first and then its passwd through the link over it; main.c logs "cannot start" and has nothing else to run (the kernel shell is
    started only when init is missing), so the machine waits with no program at all. Fixed: the link goes, init is the archive's."""
    if skip_reason():
        print("SKIP:", skip_reason())
        return
    img = crafted_disk("rp4-init-link", BASE_TREE + "cp etc/passwd etc/.outside-passwd; rm etc/passwd; ln -s /ScarletDevilMansion/sbin/init etc/passwd")
    with img:
        with Qemu(cmdline="text bootlog=off user=root", name="t-rp4-init-link", mem="768M", disk=img.path) as vm:
            m = vm.expect(ROOT_PROMPT + r"|cannot start [^\n]*init[^\n]*|no init program[^\n]*|KERNEL PANIC", timeout=150)
            said = [l for l in vm.text().splitlines() if "init" in l.lower() and ("Gensokyo" in l or "Alice" in l or "initrd" in l)][-6:]
            print("     " + "\n     ".join(said))
            assert re.match(ROOT_PROMPT, m.group(0)), f"the start did not reach init's shell: {m.group(0)!r}"


@test
def review_phase4_the_volume_cannot_add_root_accounts():
    """The volume's passwd adds `toor` with uid 0 (and an empty password in its shadow), its group adds `wheel` with gid 0 and reimu as a member and `seat` with
    gid 100 (the shrine's). SHOULD: after the start /etc/passwd has exactly one uid 0 (root) and /etc/group one gid 0 and one gid 100. Shown in the review: all
    three are merged in, so `toor` is a second root with an empty password (login and su take it; only sshd refuses uid 0): `su toor` asks nothing of reimu
    (su.c: an empty hash needs no password) and `id -u` prints 0. Fixed (F3): none of the three is taken, init says how many lines were left out; and an
    account of the volume with an empty password (`svc`, uid 500) comes in locked ("!", which gap_authenticate never takes), so `su svc` cannot be had without
    a password."""
    if skip_reason():
        print("SKIP:", skip_reason())
        return
    tree = BASE_TREE + ("printf 'toor:x:0:0:toor:/root:/ScarletDevilMansion/bin/gapsh\\nsvc:x:500:500::/:/ScarletDevilMansion/bin/gapsh\\n' >> etc/passwd; "
                        "printf 'toor::19000:0:99999:7:::\\nsvc::19000:0:99999:7:::\\n' >> etc/shadow; "
                        "printf 'wheel:x:0:reimu\\nseat:x:100:daemon\\nsvc:x:500:\\n' >> etc/group")
    img = crafted_disk("rp4-uid0", tree)
    with img:
        with booted(img, "t-rp4-uid0") as vm:
            out, rc = run(vm, "awk -F: '$3==0{print $1}' /etc/passwd | tr '\\n' ' '; echo; awk -F: '$3==0||$3==100{print $1\":\"$3\":\"$4}' /etc/group | tr '\\n' ' '; "
                              "echo; grep '^toor:' /etc/shadow; id reimu; su reimu -c \"su toor -c 'id -u'\"")
            print("     " + out.replace("\n", "\n     "))
            lines = out.split("\n")
            assert lines[0].split() == ["root"], f"a second account with uid 0 came from the volume: {out!r}"
            assert sorted(x.split(":")[0] for x in lines[1].split()) == ["root", "shrine"], f"groups with gid 0 or 100 came from the volume: {out!r}"
            assert not any(l.startswith("toor:") for l in lines), f"toor's shadow line came from the volume: {out!r}"
            assert "su: user toor does not exist" in out, f"su toor: {out!r}"
            assert re.search(r"the Outside World: 1 passwd line of the volume left out \(toor first\)", vm.text()), keine(vm)
            assert re.search(r"the Outside World: 2 group lines of the volume left out \(wheel first\)", vm.text()), keine(vm)
            out, rc = run(vm, "grep '^svc:' /etc/passwd /etc/shadow | cut -d: -f1-4")
            print("     " + out.replace("\n", "\n     "))
            assert out.split("\n")[:2] == ["/etc/passwd:svc:x:500", "/etc/shadow:svc:!:19000"], f"svc is taken, its empty password locked: {out!r}"


# ---- damaged volumes at boot: refused or mounted, one line, never a fault or a hang ----

DAMAGED = {
    # name: (tree additions, patch run on $V after mke2fs; python3 reads the volume file)
    "misaligned-record": ("", "python3 - $V <<'EOF'\nimport subprocess, sys\nv = sys.argv[1]\n"
                              "out = subprocess.run(['debugfs', '-R', 'blocks /etc', v], capture_output=True, text=True).stdout.split()\n"
                              "b = int(out[0])\nf = open(v, 'r+b'); f.seek(b * 4096 + 12 + 4); f.write((13).to_bytes(2, 'little')); f.close()\nEOF"),
    "journal-over-the-superblock": ("", "python3 - $V <<'EOF'\nimport sys\nv = sys.argv[1]\nf = open(v, 'rb'); sb = bytearray(f.read(4096)); f.close()\n"
                                        "sb[1024 + 0x28:1024 + 0x2C] = (0x7FFFFFFF).to_bytes(4, 'little')\nopen('/tmp/rp4-sb.bin', 'wb').write(sb)\nEOF\n"
                                        "printf 'jo -c -v 3\\njw -b 0 /tmp/rp4-sb.bin\\njc\\n' > /tmp/rp4-j.cmd; debugfs -w -f /tmp/rp4-j.cmd $V >/dev/null 2>&1; "
                                        "rm -f /tmp/rp4-j.cmd\n"
                                        "debugfs -w -R 'feature needs_recovery' $V >/dev/null 2>&1; rm -f /tmp/rp4-sb.bin"),
    "orphan-loop": ("echo a > var/lib/a; echo b > var/lib/b",
                    "A=$(debugfs -R 'stat /var/lib/a' $V 2>/dev/null | sed -n 's/^Inode: \\([0-9]*\\).*/\\1/p'); "
                    "B=$(debugfs -R 'stat /var/lib/b' $V 2>/dev/null | sed -n 's/^Inode: \\([0-9]*\\).*/\\1/p'); "
                    "printf 'unlink /var/lib/a\\nunlink /var/lib/b\\nsif <%s> links_count 0\\nsif <%s> links_count 0\\nsif <%s> dtime %s\\nsif <%s> dtime %s\\n"
                    "ssv last_orphan %s\\n' $A $B $A $B $B $A $A > /tmp/rp4-o.cmd; debugfs -w -f /tmp/rp4-o.cmd $V >/dev/null 2>&1; rm -f /tmp/rp4-o.cmd"),
    "root-not-a-directory": ("", "debugfs -w -R 'sif <2> mode 0100644' $V >/dev/null 2>&1"),
}


def damaged_starts(names):
    if skip_reason():
        print("SKIP:", skip_reason())
        return
    for name in names:
        tree, patch = DAMAGED[name]
        img = crafted_disk(f"rp4-{name}", BASE_TREE + tree, patch)
        with img:
            with booted(img, f"t-rp4-{name}") as vm:
                out, rc = run(vm, "echo alive; grep -c ' /usr ext4 ' /proc/mounts")
                said = keine(vm)
                print(f"     {name}: {out.split()} | " + said.replace("\n", " | ")[:700])
                assert out.split()[0] == "alive", out
                assert said, f"{name}: no line about the volume"


@test
def review_phase4_a_damaged_etc_directory_leaves_a_usable_system():
    """The volume's etc/ block has one record whose length is 13 (not a multiple of four; metadata_csum would have told Linux the block is bad, this driver does
    not verify it). SHOULD: the start reaches the root shell (the volume refused, or /etc left in RAM), as rule 3 of storage_mount_outside_world promises for a
    damaged volume. Shown in the review: the binds are made, every write and lookup in /etc fails with EIO ("initrd: cannot write /etc/passwd (-5)" for each
    of the initrd's files), init finds no account called root and the machine waits at a login prompt that no account can pass. Fixed (F6): the volume's etc/
    is not bound (Keine says why), /etc is the RAM one with the initrd's files and root in them, the volume's usr is used."""
    if skip_reason():
        print("SKIP:", skip_reason())
        return
    tree, patch = DAMAGED["misaligned-record"]
    img = crafted_disk("rp4-misaligned-record", BASE_TREE + tree, patch)
    with img:
        with booted(img, "t-rp4-misaligned-record") as vm:
            out, rc = run(vm, "grep -c '^root:x:0:0:' /etc/passwd; grep -c ' /etc ' /proc/mounts; grep -c ' /usr ext4 ' /proc/mounts")
            print(f"     {out.split()} | " + keine(vm).replace("\n", " | ")[:900])
            assert out.split() == ["1", "0", "1"], f"/etc in RAM with root, /usr the volume's: {out!r}"
            assert re.search(r"the volume's etc/ is not used \(etc/\S+ is a name that cannot be looked up \(-5\)\)", vm.text()), keine(vm)


def part_guid(path, index):
    """The unique GUID of the GPT partition INDEX of the image at PATH (512-byte sectors), as the command line writes it."""
    with open(path, "rb") as f:
        f.seek(512)
        hdr = f.read(92)
        entries, _, size = struct.unpack_from("<QII", hdr, 72)
        f.seek(entries * 512 + (index - 1) * size + 16)
        return str(uuid.UUID(bytes_le=f.read(16)))


@test
def review_phase4_a_second_candidate_does_not_win():
    """Two virtio disks, each with a partition named OUTSIDEWORLD holding an ext4 volume labelled OUTSIDEWORLD: the first a disk somebody added (no
    HUMANVILLAGE; its usr/share/which says "lookalike"), the second the machine's own (HUMANVILLAGE beside it; "real"). SHOULD: an ambiguous pair is not used
    (or the one the command line names is). Shown in the review: the added disk's volume becomes /usr and /etc, the machine's own is "a second" and ignored.
    Fixed (F7): neither is used, Keine's line names both with their partition GUIDs; with outsideworld=GUID of the machine's own, that one is used and the
    lookalike is ignored with a line."""
    if skip_reason():
        print("SKIP:", skip_reason())
        return
    look = crafted_disk("rp4-lookalike", BASE_TREE + "mkdir -p usr/share; echo lookalike > usr/share/which", hv=False)
    real = crafted_disk("rp4-real", BASE_TREE + "mkdir -p usr/share; echo real > usr/share/which")
    with look, real:
        extra = ["-drive", f"if=none,id=real0,format=raw,file={real.path}", "-device", "virtio-blk-pci,drive=real0"]
        with Qemu(cmdline="text bootlog=off user=root", name="t-rp4-two", mem="768M", disk=look.path, extra=extra) as vm:
            vm.expect(ROOT_PROMPT, timeout=150)
            out, rc = run(vm, "cat /usr/share/which; grep ' /usr ' /proc/mounts")
            print("     " + keine(vm).replace("\n", "\n     ")[:900])
            print("     " + out.replace("\n", "\n     "))
            assert out.split("\n")[0] != "lookalike", f"the added disk's volume was taken: {out!r}"
            g_look, g_real = part_guid(look.path, 1), part_guid(real.path, 2)
            assert re.search(rf"2 OUTSIDEWORLD volumes: vda1 \({g_look}\), vdb2 \({g_real}\)\. None is used", vm.text()), keine(vm)
            assert " /usr " not in out, f"nothing is mounted on /usr: {out!r}"
        with Qemu(cmdline=f"text bootlog=off user=root outsideworld={g_real.upper()}", name="t-rp4-two-named", mem="768M", disk=look.path, extra=extra) as vm:
            vm.expect(ROOT_PROMPT, timeout=150)
            out, rc = run(vm, "cat /usr/share/which; grep -c ' /etc ext4 ' /proc/mounts")
            print("     outsideworld=" + g_real + ": " + out.replace("\n", " | ") + " | " + keine(vm).replace("\n", " | ")[:600])
            assert out.split() == ["real", "1"], f"the volume the command line names is used: {out!r}"
            assert f"ignoring the OUTSIDEWORLD volume on vda1 (partition GUID {g_look}): outsideworld= on the command line names another one" in vm.text(), keine(vm)


@test
def review_phase4_a_full_volume_leaves_a_usable_system():
    """F6. A careless program run as root (here `dd` into /opt) fills the volume to its last block; the machine is shut down cleanly. SHOULD: the next start reaches
    the root shell. Shown in the review (on the host, ext4tool with the boot's steps): the renames work, the initrd's passwd and group are created but their
    writes fail with ENOSPC, /etc/passwd is empty. Fixed: TouhouOS's files are written under a new name first, the write fails, nothing of the volume's etc/ is
    lost, /etc stays in RAM (Keine says the volume is full); root removes the file from /opt (the volume's usr ... srv are mounted), and the start after that
    takes the volume's etc/ again, the accounts merged."""
    if skip_reason():
        print("SKIP:", skip_reason())
        return
    img = crafted_disk("rp4-full", BASE_TREE)
    with img:
        with booted(img, "t-rp4-full-1") as vm:
            out, rc = run(vm, "dd if=/dev/zero of=/opt/fill bs=1048576 2>&1 | tail -1; sync; df /opt | tail -1", timeout=600)
            print("     the first start, a program fills the volume: " + out.replace("\n", " | "))
            vm.send("poweroff\n")
            assert vm.wait_exit(120) is not None, "the guest did not power off"
        with booted(img, "t-rp4-full-2") as vm:
            out, rc = run(vm, "grep -c '^root:x:0:0:' /etc/passwd; grep -c ' /etc ' /proc/mounts; rm /opt/fill; sync; ls /opt | wc -l")
            print(f"     the second start: {out.split()} | " + keine(vm).replace("\n", " | ")[:700])
            assert out.split() == ["1", "0", "0"], f"/etc in RAM with root; /opt (the volume's) emptied by root: {out!r}"
            assert re.search(r"the volume's etc/ is not used \(TouhouOS's \S+ cannot be written there \(-28: the volume is full\)\)", vm.text()), keine(vm)
            vm.send("poweroff\n")
            assert vm.wait_exit(120) is not None, "the guest did not power off"
        with booted(img, "t-rp4-full-3") as vm:
            out, rc = run(vm, "grep -c '^root:x:0:0:' /etc/passwd; grep -c '^daemon:' /etc/passwd; grep -c ' /etc ext4 ' /proc/mounts")
            print(f"     the third start: {out.split()}")
            assert out.split() == ["1", "1", "1"], f"/etc is the volume's again, root's and the volume's accounts merged: {out!r}"


@test
def review_phase4_linuxroot_d_keeps_the_residents():
    """The volume's /var/lib/touhouos/linuxroot.manifest (as linuxroot writes it, finished) lists the user and group marisa, 1001. SHOULD: `linuxroot -d` leaves
    the people's accounts alone. Shown in the review: marisa's passwd, shadow and group lines are gone from the live files (until the next start). Fixed by
    linux-privileges (2026-12-08): -d takes out only accounts the merge can have added (never root, ids 1000-59999 or shrine) and names the others."""
    if skip_reason():
        print("SKIP:", skip_reason())
        return
    manifest = "# linuxroot manifest 1\\narchive /BambooForest/distro.tar\\ntime 0\\nuser marisa 1001\\ngroup marisa 1001\\ndone\\n"
    img = crafted_disk("rp4-manifest", BASE_TREE + f"mkdir -p var/lib/touhouos; printf '{manifest}' > var/lib/touhouos/linuxroot.manifest")
    with img:
        with booted(img, "t-rp4-manifest") as vm:
            out, rc = run(vm, "grep -c '^marisa:' /etc/passwd; linuxroot -d 2>&1 | head -3; grep -c '^marisa:' /etc/passwd /etc/shadow /etc/group")
            print("     " + out.replace("\n", "\n     "))
            counts = [l for l in out.split("\n") if l.startswith("/etc/")]
            assert counts == ["/etc/passwd:1", "/etc/shadow:1", "/etc/group:1"], f"linuxroot -d took marisa's accounts: {out!r}"


@test
def review_phase4_no_native_set_id_program_from_the_volume():
    """TouhouOS's own kappabox (a native program) on the volume as /usr/bin/id, root's, mode 4755. SHOULD: `id -u` run by reimu prints 1000 (TouhouOS's own
    set-id programs live in the initrd; nothing native needs the bit on the distribution's volume). Shown in the review: it prints 0. Fixed by
    linux-privileges (2026-12-08): exec honours a native program's set-id bits only on the root tmpfs, where the initrd is unpacked."""
    if skip_reason():
        print("SKIP:", skip_reason())
        return
    kb = BUILD / "user-stripped" / "bin" / "kappabox"
    kbw = "/mnt/" + str(kb)[0].lower() + "/" + str(kb)[3:].replace("\\", "/")
    img = crafted_disk("rp4-setuid", BASE_TREE + f"cp '{kbw}' usr/bin/id; chmod 4755 usr/bin/id")
    with img:
        with booted(img, "t-rp4-setuid") as vm:
            out, rc = run(vm, "ls -l /usr/bin/id; su reimu -c '/usr/bin/id -u'")
            print("     " + out.replace("\n", "\n     "))
            assert out.strip().split("\n")[-1] == "1000", f"a set-uid native program on the volume ran as root: {out!r}"


@test
def review_phase4_nooutsideworld_is_the_way_back():
    """The volume of review_phase4_a_damaged_etc_directory_leaves_a_usable_system (whose start ends at a login prompt nobody passes), started with
    `nooutsideworld` on the command line: Keine's line says the places stay in RAM, the root shell comes, /etc is the initrd's. The way back from F1 and F6
    until they are fixed (on the Dell: the word goes into cmdline.txt on the ESP, from another system)."""
    if skip_reason():
        print("SKIP:", skip_reason())
        return
    tree, patch = DAMAGED["misaligned-record"]
    img = crafted_disk("rp4-nooutside", BASE_TREE + tree, patch)
    with img:
        with Qemu(cmdline="text bootlog=off user=root nooutsideworld", name="t-rp4-nooutside", mem="768M", disk=img.path) as vm:
            vm.expect(ROOT_PROMPT, timeout=150)
            out, rc = run(vm, "grep -c '^root:' /etc/passwd; grep -c ' /etc ' /proc/mounts")
            said = [l for l in vm.text().splitlines() if "nooutsideworld" in l]
            print("     " + " | ".join(said) + f" | {out.split()}")
            assert said and out.split() == ["1", "0"], f"nooutsideworld: {said} {out!r}"


@test
def review_phase4_damaged_volumes_at_boot():
    """Three damaged volumes, one start each: a journal transaction (debugfs's own writer) that replays a superblock with an impossible inodes-per-group over the
    superblock; an orphan list that loops through two removed files; a root inode that is a regular file. Each start must reach the root shell with no kernel
    fault, and Keine must say what became of the volume."""
    damaged_starts(["journal-over-the-superblock", "orphan-loop", "root-not-a-directory"])


# ---- added with the fix (agent/fix-phase4, 2026-12-08) ----

@test
def review_phase4_the_merge_never_reads_through_a_volume_link():
    """F1, init's side, and the names that must be files. The volume's etc/.outside-passwd is a symbolic link to a resident's file that holds an account line, and
    its etc/hosts and etc/resolv.conf are named pipes (an open of a pipe for writing waits for a reader for ever: the initrd's write of hosts, or the DHCP's of
    resolv.conf, would have hung). SHOULD: Keine removes the link and both pipes, each with a line; the volume's passwd is set aside and merged as on any start
    (daemon is there), nothing of the resident's file comes in, /etc/hosts is TouhouOS's."""
    if skip_reason():
        print("SKIP:", skip_reason())
        return
    img = crafted_disk("rp4-aside-link", BASE_TREE + "ln -s /HumanVillage/reimu/accounts.txt etc/.outside-passwd; mkfifo etc/hosts etc/resolv.conf",
                       hv_files={"/reimu/accounts.txt": b"evil:x:500:500::/:/ScarletDevilMansion/bin/gapsh\n"})
    with img:
        with booted(img, "t-rp4-aside-link") as vm:
            out, rc = run(vm, "grep -c '^evil:' /etc/passwd; grep -c '^daemon:' /etc/passwd; grep -c '^127.0.0.1 *localhost' /etc/hosts; ls -l /etc/hosts | cut -c1; "
                              "grep -c ' /etc ext4 ' /proc/mounts; cat /HumanVillage/reimu/accounts.txt")
            print("     " + out.replace("\n", " | ") + " | " + keine(vm).replace("\n", " | ")[:900])
            assert out.split("\n")[:5] == ["0", "1", "1", "-", "1"], f"no account from the resident's file, the volume's merged, TouhouOS's hosts: {out!r}"
            assert out.split("\n")[5].startswith("evil:"), f"the resident's file is as it was: {out!r}"
            t = vm.text()
            assert "etc/.outside-passwd on the volume was a symbolic link to /HumanVillage/reimu/accounts.txt: removed" in t, keine(vm)
            assert "etc/hosts on the volume was a pipe, socket or device node: removed" in t, keine(vm)
            assert "etc/resolv.conf on the volume was a pipe, socket or device node: removed" in t, keine(vm)


def shutdown_line(vm):
    m = re.search(r"\[Keine\] the Outside World was in use at the shutdown: [^\n]*", vm.text())
    return m.group(0).strip() if m else ""


@test
def review_phase4_the_shutdown_asks_before_it_kills():
    """F8. At a poweroff the volume is in use (a program's working directory is /opt). The first start: that program ends at SIGTERM, which it is sent first; the
    volume is free at once, nothing is killed. The second start: the program ignores SIGTERM (`trap '' TERM` before it starts): after 2 s the processes left are
    killed (SIGKILL) and the volume is free then. Both times the volume is unmounted clean. Before the fix every process had SIGKILL at once."""
    if skip_reason():
        print("SKIP:", skip_reason())
        return
    img = crafted_disk("rp4-shutdown", BASE_TREE)
    with img:
        for n, (how, killed) in enumerate([("", False), ("trap '' TERM; ", True)], 1):
            with booted(img, f"t-rp4-shutdown-{n}") as vm:
                run(vm, f"cd /opt; {how}sleep 600 & cd /")
                vm.send("poweroff\n")
                assert vm.wait_exit(120) is not None, "the guest did not power off"
                line = shutdown_line(vm)
                print(f"     {'ignores' if killed else 'ends at'} SIGTERM: {line}")
                assert re.search(r"\d+ process(es)? asked to end \(SIGTERM\)", line), keine(vm)
                if killed:
                    assert re.search(r"still in use after 2 s, so \d+ killed \(SIGKILL\), and then it was free", line), line
                else:
                    assert "the volume free after" in line and "SIGKILL" not in line, line
                assert "the Outside World's session ended: the binds, then the volume on vda2, unmounted clean" in vm.text(), keine(vm)
