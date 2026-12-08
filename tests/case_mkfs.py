"""mkfs.ext4 and mkoutside on TouhouOS (user/bin/mkfs; docs/EXT4.md, "Making a volume"): the guest makes the volumes with its own tool, the kernel's ext4
driver mounts them read-write and writes into them, and WSL's e2fsck and debugfs read them after the guest is gone. The host tests
(tests/host/test_mkfs_ext4.py) show that the same code makes the same volume as e2fsprogs' mke2fs; these show it on the running system, through the block
layer and its write rules, and that the kernel takes an OUTSIDEWORLD volume the guest made for itself (docs/UNIFIED_ROOT.md, phase 4).

    python tools/qemu-slot.py --slots 3 -- python tests/run_all.py mkfs_,phase4_outside_world_made_by_mkoutside
"""
import os
import re
import subprocess
import sys
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
sys.path.insert(0, str(Path(__file__).resolve().parent / "host"))
from harness import test, BUILD, scaled  # noqa: E402
import mkdisk  # noqa: E402
from case_storage import Image, MIB  # noqa: E402
from case_ext4 import boot, virtio, nvme, sha, ROOT_PROMPT, W  # noqa: E402
import ext4img  # noqa: E402

WORK = BUILD / "mkfs-qemu"
GIB = 1 << 30


def linux(cmd, **kw):
    """A short check in WSL's Ubuntu (e2fsck -fn, dumpe2fs, debugfs of one image: seconds and little memory). It runs in tools/wslcap.py's capped scope but
    without the lock of the heavy jobs (wslcap's light mode): a guest holding a QEMU slot does not wait on another worktree's long job for it."""
    if os.name == "nt":
        tools = str(Path(__file__).resolve().parent.parent / "tools")
        if tools not in sys.path:
            sys.path.insert(0, tools)
        import wslcap
        return wslcap.run(["sh", "-c", cmd], os.environ.get("TOUHOU_WSL_DISTRO", "Ubuntu"), light=True, **kw)
    return subprocess.run(["sh", "-c", cmd], **kw)


_SKIP = None


def skip_reason():
    global _SKIP
    if _SKIP is None:
        try:
            r = linux("command -v mke2fs debugfs e2fsck dumpe2fs >/dev/null", capture_output=True, timeout=120)
            _SKIP = "" if r.returncode == 0 else "no WSL with e2fsprogs (e2fsck, dumpe2fs, debugfs) to check the volumes"
        except (OSError, subprocess.SubprocessError) as e:
            _SKIP = f"WSL did not answer: {e}"
    return _SKIP


def host_fsck_and_debugfs(img, cmds):
    """After the guest: e2fsck -fn of the image (its status and whatever it said beyond its passes) and one debugfs run of `cmds` ({command: output})."""
    q = ext4img.sh_quote
    lp = ext4img.lpath(img)
    r = linux(f"e2fsck -fn {q(lp)} </dev/null", capture_output=True, text=True, errors="replace", timeout=900)
    said = [l for l in (r.stdout + r.stderr).splitlines() if l and not l.startswith(("e2fsck 1.", "Pass ")) and not (" files (" in l and " blocks" in l)]
    cf = Path(img).with_suffix(".cmd")
    cf.write_text("\n".join(cmds) + "\n", encoding="utf-8")
    d = linux(f"PAGER=cat DEBUGFS_PAGER=cat debugfs -f {q(ext4img.lpath(cf))} {q(lp)} </dev/null", capture_output=True, text=True, errors="replace", timeout=900)
    cf.unlink()
    out, cur = {}, None
    for line in d.stdout.splitlines(keepends=True):
        if line.startswith("debugfs: "):
            cur = line[len("debugfs: "):].strip()
            out[cur] = ""
        elif cur is not None:
            out[cur] += line
    return r.returncode, said, out


def sparse(path, size):
    path.parent.mkdir(parents=True, exist_ok=True)
    if path.exists():
        path.unlink()
    with open(path, "wb") as f:
        f.truncate(size)
    return path


def part_guid(path, index):
    """The unique GUID of GPT partition `index` of an image of 512-byte sectors (what blk.rw= names), as text."""
    import struct
    import uuid
    with open(path, "rb") as f:
        f.seek(512)
        h = f.read(92)
        lba, _n, esz = struct.unpack_from("<QII", h, 72)
        f.seek(lba * 512 + (index - 1) * esz)
        e = f.read(128)
    return str(uuid.UUID(bytes_le=e[16:32]))


def dumpe2fs_h(img, offset=0, length=None):
    """WSL's dumpe2fs -h of an image, or of the part of it at `offset` (copied out: dumpe2fs takes no offset)."""
    q = ext4img.sh_quote
    lp = q(ext4img.lpath(img))
    if offset or length:
        cmd = f"T=$(mktemp); dd if={lp} of=$T bs=4M iflag=skip_bytes,count_bytes skip={offset} count={length} status=none; dumpe2fs -h $T 2>/dev/null; rm -f $T"
    else:
        cmd = f"dumpe2fs -h {lp} 2>/dev/null"
    r = linux(cmd, check=False, capture_output=True, text=True, errors="replace", timeout=600)
    return {k.strip(): " ".join(v.split()) for k, v in (l.split(":", 1) for l in r.stdout.splitlines() if ":" in l)}


def e2fsck_part(img, offset, length):
    """WSL's e2fsck -fn of a partition of an image (copied out first): (status, what it said beyond its passes)."""
    q = ext4img.sh_quote
    r = linux(f"T=$(mktemp); dd if={q(ext4img.lpath(img))} of=$T bs=4M iflag=skip_bytes,count_bytes skip={offset} count={length} status=none; "
                      f"e2fsck -fn $T; s=$?; rm -f $T; exit $s", check=False, capture_output=True, text=True, errors="replace", timeout=900)
    said = [l for l in (r.stdout + r.stderr).splitlines() if l and not l.startswith(("e2fsck 1.", "Pass ")) and not (" files (" in l and " blocks" in l)]
    return r.returncode, said


@test
def mkfs_ext4_in_the_guest_mounts_rw_and_e2fsck_agrees():
    """The guest's mkfs.ext4: refused on an NVMe disk that blk.ro keeps read-only (the image is unchanged; mkoutside names the blk.rw= that would let its
    OUTSIDEWORLD partition be written), on a whole disk that holds partitions and on a mounted partition; -n says what it would make and writes nothing; a wrong name typed back writes nothing; the right one makes a 16 GiB volume (the time
    is printed). The kernel mounts it -o rw (a journaled volume with metadata_csum, 64bit, flex_bg: the defaults), the guest writes files, a 64 MiB file, a
    symbolic link and a directory of 300 names, a read-only mount reads them back after the unmount. Then the host: e2fsck -fn has nothing to say, dumpe2fs
    shows the label and a clean state, debugfs reads the files."""
    if skip_reason():
        print("SKIP:", skip_reason())
        return
    big = sparse(WORK / "big16g.img", 16 * GIB)
    ronv = Image("mkfs-ronvme", 40 * MIB, [dict(name="OUTSIDEWORLD", kind="raw", size="rest", type=mkdisk.GPT_TYPE_LINUX)])
    ro = ronv.path
    parted = Image("mkfs-parted", 40 * MIB, [dict(name="OTHERDATA", kind="fat32", size="rest", label="OTHERDATA", files={"/note.txt": b"stay\n"})])
    before = {ro: sha(ro), parted.path: sha(parted.path)}
    extra = nvme("n1", ro) + virtio("d2", parted.path)
    with parted, ronv:
        with boot("t-mkfs-ext4", disk=big, extra=extra, cmdline="text bootlog=off user=root blk.ro", mem="768M") as (g, vm):
            # what the kernel does not let be written, and what is in use, is refused before anything is written
            out = g.fails("mkfs.ext4 -F /dev/nvme0n1p1 2>&1", r"read-only for the kernel \(blk\.ro is on the command line and blk\.rw= does not name it\)")
            print("     " + out.strip().splitlines()[-1][:160])
            out = g.fails("mkoutside -F /dev/nvme0n1p1 2>&1", r"read-only for the kernel")
            assert f"only when the command line names it: blk.rw={part_guid(ro, 1)} " in out, out
            g.fails("mkfs.ext4 -F /dev/vdb 2>&1", r"whole disk that holds partitions \(vdb1")
            g.ok("mkdir -p /mnt/o && mount -t fat32 -o ro /dev/vdb1 /mnt/o")
            g.fails("mkfs.ext4 -F /dev/vdb1 2>&1", r"is in use \(/dev/vdb1 on /mnt/o\)")
            g.ok("umount /mnt/o")
            g.fails("mkoutside -n /dev/vda 2>&1", r"vda is a whole disk: the OUTSIDEWORLD volume must be a partition of a disk with a GPT partition table")
            out = g.ok("mkfs.ext4 -n /dev/vda 2>&1")
            assert "would make an ext4 volume on /dev/vda (16 GiB, a block device): 4194304 blocks of 4096 bytes, 1048576 inodes, 128 block groups" in out, out
            assert "journal: 32768 blocks (128 MiB)" in out and "-n: nothing was written" in out and "holds nothing" in out, out
            # the question: a wrong name stops it, the right one goes on
            vm.send("mkfs.ext4 -L SCRATCH /dev/vda\n")
            vm.expect(r"Type the device's name \(vda\) to go on, anything else stops: ", timeout=scaled(30))
            vm.send("vdz\n")
            vm.expect(r"you typed 'vdz', not 'vda': nothing was written", timeout=scaled(30))
            vm.expect(ROOT_PROMPT, timeout=scaled(20))
            vm.send("mkfs.ext4 -L SCRATCH /dev/vda\n")
            vm.expect(r"Type the device's name \(vda\) to go on, anything else stops: ", timeout=scaled(30))
            t0 = time.time()
            vm.send("vda\n")
            m = vm.expect(r"done in ([0-9.]+) s: (\d+) KiB written; (\d+) blocks and (\d+) inodes free", timeout=scaled(900))
            wall = time.time() - t0
            vm.expect(ROOT_PROMPT, timeout=scaled(20))
            print(f"     mkfs.ext4 of 16 GiB in the guest: {m.group(1)} s by its own clock, {wall:.1f} s from the typed name to the prompt; "
                  f"{int(m.group(2)) // 1024} MiB written; {m.group(3)} blocks and {m.group(4)} inodes free")
            assert m.group(3) == "4084441" and m.group(4) == "1048565", m.group(0)
            # the kernel's driver takes it read-write, the guest writes
            g.ok(f"mkdir -p {W} && mount -t ext4 -o rw /dev/vda {W}")
            assert re.search(r"/dev/vda /mnt/w ext4 rw", g.ok("cat /proc/mounts")), g.ok("cat /proc/mounts")
            g.ok(f"mkdir -p {W}/a/b {W}/many && echo 'hello from the workshop' > {W}/a/b/hello.txt && ln -s a/b/hello.txt {W}/link")
            t0 = time.time()
            g.ok(f"dd if=/dev/zero of={W}/zeros bs=1M count=64 2>&1", timeout=300)
            print(f"     dd of 64 MiB onto the new volume: {time.time() - t0:.1f} s")
            g.ok(f"i=0; while [ $i -lt 300 ]; do echo $i > {W}/many/name-with-some-length-$i; i=$((i+1)); done", timeout=300)
            g.ok(f"cp /ScarletDevilMansion/bin/mkfs {W}/mkfs.copy && md5sum /ScarletDevilMansion/bin/mkfs {W}/mkfs.copy > /tmp/md5", timeout=120)
            g.ok("sync")
            g.ok(f"umount {W}")
            g.ok(f"mount -t ext4 -o ro /dev/vda {W}")
            out = g.ok(f"cat {W}/link; ls {W}/many | wc -l; md5sum {W}/mkfs.copy; cat /tmp/md5")
            lines = out.split("\n")
            assert lines[0] == "hello from the workshop" and lines[1].strip() == "300", out
            assert lines[2].split()[0] == lines[3].split()[0] == lines[4].split()[0], out
            g.ok(f"umount {W}")
            assert "mkfs.ext4" not in g.ok("dmesg | grep -i 'refusing a read-write' || true"), "the new volume was refused read-write"
            g.poweroff()
        assert sha(parted.path) == before[parted.path], "mkfs wrote to the partitioned disk it refused (or the read-only FAT mount did)"
        assert sha(ro) == before[ro], "blk.ro: mkfs or mkoutside wrote to the read-only NVMe disk"
    rc, said, dbg = host_fsck_and_debugfs(big, ["ls -l /", "stat /zeros", "cat /a/b/hello.txt", "stat /link", "ls /many"])
    print(f"     e2fsck -fn of the guest's 16 GiB volume after the writes: status {rc}" + ("" if not said else ": " + " | ".join(said[:8])))
    assert rc == 0 and not said, f"e2fsck -fn: {rc} {said[:20]}"
    assert dbg["cat /a/b/hello.txt"] == "hello from the workshop\n", dbg
    assert "Size: 67108864" in dbg["stat /zeros"], dbg["stat /zeros"]
    assert "Fast link dest: \"a/b/hello.txt\"" in dbg["stat /link"], dbg["stat /link"]
    assert len([w for w in dbg["ls /many"].split() if w.startswith("name-with-some-length-")]) == 300, dbg["ls /many"][:400]
    h = dumpe2fs_h(big)
    assert h["Filesystem volume name"] == "SCRATCH" and h["Filesystem state"] == "clean" and "needs_recovery" not in h["Filesystem features"], h
    big.unlink()


@test
def phase4_outside_world_made_by_mkoutside():
    """Phase 4's volume made on TouhouOS itself: a disk with HUMANVILLAGE and an empty GPT partition of type "Linux filesystem data" named OUTSIDEWORLD (as
    phase 5 will make on the Dell), and two that are not right (named otherwise; named OUTSIDEWORLD with the type "basic data"). mkoutside refuses the
    wrong two with their reasons and writes nothing to them, -n says what it would make, and it makes the volume on the right one; after a restart the
    kernel takes it (the Outside World is on vda2: /usr, /var, /opt, /srv and /etc are bound from it), the guest writes into /usr and /var, poweroff; the
    host's e2fsck -fn finds the volume clean both after mkoutside and after the guest used it."""
    if skip_reason():
        print("SKIP:", skip_reason())
        return
    img = Image("mkoutside", 64 * MIB + 256 * MIB + 32 * MIB + 4 * MIB,
                [dict(name="HUMANVILLAGE", kind="fat32", size=64 * MIB, label="HUMANVILLAGE", files={}),
                 dict(name="OUTSIDEWORLD", kind="raw", size=256 * MIB, type=mkdisk.GPT_TYPE_LINUX),
                 dict(name="LINUXDATA", kind="raw", size=16 * MIB, type=mkdisk.GPT_TYPE_LINUX),
                 dict(name="OUTSIDEWORLD", kind="raw", size="rest", type=mkdisk.GPT_TYPE_BASIC)])
    _, parts = mkdisk.partitions(img.path)
    where = {p["index"]: (p["offset"], p["length"]) for p in parts}
    wrong = {i: img.part_hash(i) for i in (3, 4)}
    with img:
        with boot("t-mkoutside-1", disk=img.path, mem="768M") as (g, vm):
            assert "the Outside World is on" not in vm.text(), "a volume was taken before mkoutside made one"
            out = g.fails("mkoutside -F /dev/vda3 2>&1", r"vda3 is named 'LINUXDATA' in the GPT: the kernel takes OUTSIDEWORLD only from a partition named OUTSIDEWORLD")
            assert "never changes a partition table" in out, out
            out = g.fails("mkoutside -F /dev/vda4 2>&1", r"vda4 has the partition type EBD0A0A2-B9E5-4433-87C0-68B6B72699C7: the kernel takes OUTSIDEWORLD only from a "
                                                        r"partition of the type \"Linux filesystem data\"")
            g.fails("mkoutside -F /dev/vda 2>&1", r"/dev/vda is in use \(/dev/vda1 on /HumanVillage\)")      # (the whole disk: its HUMANVILLAGE is mounted)
            g.fails("mkoutside -F /dev/vda1 2>&1", r"in use \(/dev/vda1 on /HumanVillage\)")
            g.fails("mkoutside -L OTHER /dev/vda2 2>&1", r"always labels the volume OUTSIDEWORLD")
            out = g.ok("mkoutside -n /dev/vda2 2>&1")
            assert "would make an ext4 volume on /dev/vda2 (256 MiB, a block device)" in out and "label 'OUTSIDEWORLD'" in out, out
            assert f"the partition's GPT GUID is {part_guid(img.path, 2)} " in out, out
            t0 = time.time()
            out = g.ok("mkoutside -F /dev/vda2 2>&1", timeout=300)
            print(f"     mkoutside of 256 MiB: {time.time() - t0:.1f} s; " + next(l for l in out.splitlines() if "done in" in l).strip()[:140])
            assert "the kernel takes the OUTSIDEWORLD volume on /dev/vda2 at the next start" in out, out
            g.poweroff()
        rc, said = e2fsck_part(img.path, *where[2])
        print(f"     e2fsck -fn of the volume mkoutside made: status {rc}" + ("" if not said else ": " + " | ".join(said[:8])))
        assert rc == 0 and not said, f"e2fsck -fn after mkoutside: {rc} {said[:20]}"
        h = dumpe2fs_h(img.path, *where[2])
        assert h.get("Filesystem volume name") == "OUTSIDEWORLD" and "has_journal" in h.get("Filesystem features", ""), h
        assert {i: img.part_hash(i) for i in (3, 4)} == wrong, "mkoutside wrote to a partition it refused"

        with boot("t-mkoutside-2", disk=img.path, mem="768M") as (g, vm):
            said = re.search(r"\[Keine\] the Outside World is on (\S+) [^\n]*", vm.text())
            assert said and said.group(1) == "vda2", "the kernel did not take the volume mkoutside made: " + \
                "\n".join(l for l in vm.text().splitlines() if "Keine" in l or "ext4" in l)[-2000:]
            print("     " + said.group(0).strip()[:160])
            out = g.ok("grep '^/dev/vda2 ' /proc/mounts | cut -d' ' -f2 | sort | tr '\\n' ' '")
            assert out.split() == sorted(["/.boundary/OutsideWorld", "/usr", "/var", "/opt", "/srv", "/etc"]), out
            g.ok("mkdir -p /usr/share/mkoutside-test && echo made-by-mkoutside > /usr/share/mkoutside-test/hello && echo log > /var/mkoutside.log && sync")
            assert g.ok("cat /.boundary/OutsideWorld/usr/share/mkoutside-test/hello").strip() == "made-by-mkoutside"
            g.poweroff()
        rc, said = e2fsck_part(img.path, *where[2])
        print(f"     e2fsck -fn after the guest used the volume: status {rc}" + ("" if not said else ": " + " | ".join(said[:8])))
        assert rc == 0 and not said, f"e2fsck -fn after the second start: {rc} {said[:20]}"
        h = dumpe2fs_h(img.path, *where[2])
        assert "needs_recovery" not in h.get("Filesystem features", ""), "a clean poweroff left the volume needing recovery"
