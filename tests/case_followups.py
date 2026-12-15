"""The lead's follow-ups of 2026-12-15 (the project's internal briefs): small fixes the earlier waves left, each with a test that failed before its fix.

  * followups_resolv_conf_never_through_a_link (1): the kernel's DHCP client and the router advertisements' RDNSS (kernel/net/dhcp.c, ndp.c; dhcp6.c the same
    way) write /etc/resolv.conf as a new file renamed over the name: a link root put there is replaced, never followed, and the file it named is not read.
  * followups_humanvillage_of_two_neither, followups_humanvillage_named_by_blk_rw_on_a_dell (2): of two internal HUMANVILLAGE volumes neither is used unless
    blk.rw= names one (kernel/fs/mountpolicy.c, find_humanvillage; the rule F7 of docs/reviews/2026-12-08-phase4.md gave OUTSIDEWORLD).
  * followups_mkoutside_names_a_second_candidate (3): mkoutside says when the volume it makes would be a second OUTSIDEWORLD candidate, and what to put on the
    command line; the kernel then says the same.
  * followups_proc_exe_keeps_the_whole_path (6): /proc/<pid>/exe of a program in a directory deeper than 127 bytes.
  * followups_a_password_set_elsewhere_is_kept (7): a password written into /etc/shadow by anything but TouhouOS's passwd (the distribution's passwd) is kept
    on the HUMANVILLAGE volume by init, and logs in after a restart.
  * net_udp_responder_port (8, no QEMU): a UDP responder of the network tests binds a port Windows allows (tests/case_net.py, serve).

The Linux ones (4, 5: kill's permission and setgroups beyond 16 groups) compare with a real Linux: tests/case_followups_linux.py.

    python tools/qemu-slot.py --slots 3 -- python tests/run_all.py followups_,net_udp_responder_port
"""
import re
import time

import mkdisk
from case_storage import Image, boot, hv_part, MIB
from case_net import Guest as NetGuest
from case_etc import boot as etc_boot, read_kept, gap_hash, login_as, KEPT
from harness import test, scaled


def gpt_guid(path, index):
    """The unique GUID (text, lower case) of GPT entry `index` (1-based) of an image of 512-byte sectors: what blk.rw= and outsideworld= name."""
    import uuid
    with open(path, "rb") as f:
        f.seek(512)
        hdr = f.read(92)
        lba, esz = int.from_bytes(hdr[72:80], "little"), int.from_bytes(hdr[84:88], "little")
        f.seek(lba * 512 + (index - 1) * esz)
        e = f.read(esz)
    return str(uuid.UUID(bytes_le=e[16:32]))


def keine(vm):
    return "\n".join(l for l in vm.text().splitlines() if "[Keine]" in l)


KLOG_LINE = re.compile(r"^\[[A-Z][A-Za-z]+\] .*(\n|$)", re.M)


def quiet(text):
    """A command's output without the kernel's log lines, which the console may put between its lines."""
    return KLOG_LINE.sub("", text)


def virtio(ident, path):
    return ["-drive", f"if=none,id={ident},format=raw,file={path}", "-device", f"virtio-blk-pci,drive={ident}"]


# ------------------------------------------------------------------------------------------------------------ 1. resolv.conf

@test
def followups_resolv_conf_never_through_a_link():
    """Root puts a symbolic link at /etc/resolv.conf (to a file of secrets), and a new DHCP lease comes (`ifconfig eth0 dhcp`). SHOULD: the file the link names
    is neither written nor read; /etc/resolv.conf becomes a regular file with the lease's name server. Before the fix the client opened the name with O_TRUNC and
    wrote through the link. Then the same with the router advertisements' half-minute rewrite (RDNSS, ndp.c), which used to read through the link too and put the
    file's lines back: the link is replaced, the secret never appears in resolv.conf, and the DHCP client's line comes back beside the router's."""
    with NetGuest("t-fu-resolv", net="virtio-net-pci", root=True) as g:
        g.run("echo 'secret of the shrine' > /tmp/victim; echo 'second secret' > /tmp/victim2; chmod 600 /tmp/victim /tmp/victim2")

        def wait_for(victim, want, limit):
            """Until the victim changed or resolv.conf is a file again that says `want`: (resolv.conf's kind, its text, the victim's text)."""
            deadline = time.time() + scaled(limit)
            while True:
                kind = quiet(g.out("test -L /etc/resolv.conf && echo link || echo notlink")).strip().splitlines()[-1]
                text = quiet(g.out("cat /etc/resolv.conf"))
                vict = quiet(g.out(f"cat {victim}"))
                if vict.strip() not in ("secret of the shrine", "second secret") or (kind == "notlink" and all(w in text for w in want)) or time.time() > deadline:
                    return kind, text, vict
                time.sleep(1)

        g.run("rm -f /etc/resolv.conf; ln -s /tmp/victim /etc/resolv.conf; ifconfig eth0 dhcp")
        kind, text, vict = wait_for("/tmp/victim", ["nameserver 10.0.2.3"], 90)
        print(f"     a new lease with a link at the name: resolv.conf is {'a link still' if kind == 'link' else 'a file'}: {text.strip()!r}; the victim: {vict.strip()!r}")
        assert vict.strip() == "secret of the shrine", f"the DHCP client wrote through the link into the file it names: {vict!r}"
        assert kind == "notlink" and "nameserver 10.0.2.3" in text and "secret" not in text, f"resolv.conf should be a file of its own: {kind} {text!r}"
        log = g.out("dmesg | grep 'resolv.conf was'")
        assert "/etc/resolv.conf was a symbolic link to /tmp/victim: the name servers went into a file of its own" in log, log

        g.run("rm -f /etc/resolv.conf; ln -s /tmp/victim2 /etc/resolv.conf")
        kind, text, vict = wait_for("/tmp/victim2", ["fec0::3", "nameserver 10.0.2.3"], 120)                    # the routers' servers are looked at every 30 s
        print(f"     RDNSS's rewrite with a link at the name: {kind}: {text.strip()!r}; the victim: {vict.strip()!r}")
        assert vict.strip() == "second secret", f"the RDNSS rewrite wrote through the link: {vict!r}"
        assert kind == "notlink" and "secret" not in text, f"the RDNSS rewrite read the file the link named, or left the link: {kind} {text!r}"
        assert "nameserver fec0::3 # RDNSS" in text and "nameserver 10.0.2.3" in text, f"both the router's and the lease's servers belong in the file: {text!r}"
        out = quiet(g.out("ls -l /etc/resolv.conf /etc/resolv.conf.new 2>&1"))
        assert re.search(r"^-rw-r--r-- .* root .*/etc/resolv\.conf$", out, re.M) and re.search(r"resolv\.conf\.new.*No such file", out), out    # 0644, root's; no leftover


# ------------------------------------------------------------------------------------------------------------ 2. HUMANVILLAGE of two

@test
def followups_humanvillage_of_two_neither():
    """Two virtio disks, each with a partition named HUMANVILLAGE holding a FAT volume labelled HUMANVILLAG (the second a lookalike of the first). SHOULD: neither
    is used (the homes stay in RAM, neither disk is written), with one line that names both with their partition GUIDs; with blk.rw= naming the second, that one
    is /HumanVillage and the first is left alone with a line. Before the fix the first one found was mounted, also when blk.rw= named the other."""
    with Image("fu-hv-a", 64 * MIB, [hv_part({"/reimu/which.txt": b"first\n"})]) as a, Image("fu-hv-b", 64 * MIB, [hv_part({"/reimu/which.txt": b"second\n"})], seed=2) as b:
        ha, hb = a.sha(), b.sha()
        ga, gb = gpt_guid(a.path, 1), gpt_guid(b.path, 1)
        assert ga != gb, "the two images need partition GUIDs of their own (mkdisk's seed)"
        with boot(a, root=True, name="t-fu-hv-two", extra=virtio("d1", b.path)) as (g, vm):
            mounts = g.ok("mount")
            print("     " + keine(vm).replace("\n", "\n     ")[:700])
            assert " on /HumanVillage " not in mounts, f"one of two HUMANVILLAGE volumes was mounted:\n{mounts}"
            assert f"2 HUMANVILLAGE volumes: vda1 ({ga}), vdb1 ({gb}). None is used" in vm.text(), keine(vm)
            g.ok("sync")
            g.poweroff()
        assert a.sha() == ha and b.sha() == hb, "a HUMANVILLAGE volume of two was written to"
        with boot(a, root=True, cmdline=f"blk.rw={gb.upper()}", name="t-fu-hv-named", extra=virtio("d1", b.path)) as (g, vm):
            mounts = g.ok("mount")
            print("     blk.rw=" + gb + ": " + keine(vm).replace("\n", " | ")[:500])
            assert re.search(r"^/dev/vdb1 on /HumanVillage type fat32", mounts, re.M), f"the volume blk.rw= names is used:\n{mounts}"
            assert re.search(r"^/dev/vdb1 /HumanVillage fat32 rw", g.ok("cat /proc/mounts"), re.M), g.ok("cat /proc/mounts")
            assert g.ok("cat /HumanVillage/reimu/which.txt").strip() == "second"
            assert f"ignoring the HUMANVILLAGE volume on vda1 (partition GUID {ga}): blk.rw= on the command line names another one" in vm.text(), keine(vm)
            g.ok("echo kept > /HumanVillage/reimu/after.txt; sync")
            g.poweroff()
        assert a.sha() == ha, "the volume blk.rw= does not name was written to"
        b.check()
        vb = b.volume(1)
        try:
            assert vb.read_file("/reimu/after.txt") == b"kept\n"
        finally:
            vb.close()


@test
def followups_humanvillage_named_by_blk_rw_on_a_dell():
    """The Dell's command line (blk.ro, blk.rw= naming its HUMANVILLAGE partition on the NVMe drive) with a second disk that carries a lookalike (a virtio disk here,
    which blk.ro does not cover, as a USB-to-SATA disk of someone's would not be either): the NVMe partition is /HumanVillage, read-write, and the lookalike is left
    alone with a line and is not written. Without blk.rw= neither would be used (followups_humanvillage_of_two_neither)."""
    from case_blockdev import nvme_ctrl
    with Image("fu-hv-nvme", 64 * MIB, [hv_part({"/reimu/which.txt": b"nvme\n"})]) as n, Image("fu-hv-look", 64 * MIB, [hv_part({"/reimu/which.txt": b"lookalike\n"})], seed=2) as look:
        hl = look.sha()
        gn, gl = gpt_guid(n.path, 1), gpt_guid(look.path, 1)
        with boot(look, root=True, cmdline=f"blk.ro blk.rw={gn}", name="t-fu-hv-dell", extra=nvme_ctrl("nv", "FUHV", [(n.path, 1)])) as (g, vm):
            mounts = g.ok("mount")
            print("     " + keine(vm).replace("\n", " | ")[:600])
            assert re.search(r"^/dev/nvme0n1p1 on /HumanVillage type fat32", mounts, re.M), f"the NVMe partition blk.rw= names is used:\n{mounts}"
            assert re.search(r"^/dev/nvme0n1p1 /HumanVillage fat32 rw", g.ok("cat /proc/mounts"), re.M), g.ok("cat /proc/mounts")      # read-write under blk.ro
            assert g.ok("cat /HumanVillage/reimu/which.txt").strip() == "nvme"
            assert f"ignoring the HUMANVILLAGE volume on vda1 (partition GUID {gl}): blk.rw= on the command line names another one" in vm.text(), keine(vm)
            g.ok("echo kept > /HumanVillage/reimu/after.txt; sync")
            g.poweroff()
        assert look.sha() == hl, "the lookalike was written to"
        n.check()


# ------------------------------------------------------------------------------------------------------------ 3. mkoutside and a second candidate

@test
def followups_mkoutside_names_a_second_candidate():
    """A disk with HUMANVILLAGE and two GPT partitions of type "Linux filesystem data" named OUTSIDEWORLD. mkoutside makes the volume on the first (nothing to say
    about another), then on the second: SHOULD say that the first holds the OUTSIDEWORLD volume already, so that the kernel would take neither at the next start,
    and what to put on the command line (outsideworld= with either partition's GUID); -n says the same and writes nothing. After a restart the kernel's line names
    the same two partitions with the same GUIDs and uses neither. Before the fix mkoutside said nothing in that session (and its old note, from /proc/blkfs, said
    that the kernel uses the first one it finds, which has not been true since F7)."""
    img = Image("fu-mkoutside", 64 * MIB + 2 * 48 * MIB + 4 * MIB,
                [dict(name="HUMANVILLAGE", kind="fat32", size=64 * MIB, label="HUMANVILLAGE", files={}),
                 dict(name="OUTSIDEWORLD", kind="raw", size=48 * MIB, type=mkdisk.GPT_TYPE_LINUX),
                 dict(name="OUTSIDEWORLD", kind="raw", size="rest", type=mkdisk.GPT_TYPE_LINUX)])
    with img:
        g2, g3 = gpt_guid(img.path, 2), gpt_guid(img.path, 3)
        with boot(img, root=True, name="t-fu-mkoutside-1", mem="768M") as (g, vm):
            out = g.ok("mkoutside -F /dev/vda2 2>&1", timeout=300)
            assert "the kernel takes the OUTSIDEWORLD volume on /dev/vda2 at the next start" in out and "second" not in out, out
            out = g.ok("mkoutside -n /dev/vda3 2>&1")
            print("     mkoutside -n /dev/vda3: " + " | ".join(l for l in out.splitlines() if "OUTSIDEWORLD" in l or "outsideworld=" in l)[:700])
            want = [f"/dev/vda2 (partition GUID {g2}) holds an OUTSIDEWORLD volume already", "the kernel would take neither at the next start",
                    f"outsideworld={g3}", f"outsideworld={g2}"]
            assert all(w in out for w in want), f"mkoutside -n must name the other candidate and the command line: {out!r}"
            out = g.ok("mkoutside -F /dev/vda3 2>&1", timeout=300)
            assert all(w in out for w in want), f"mkoutside must name the other candidate and the command line: {out!r}"
            assert "the kernel takes the OUTSIDEWORLD volume on /dev/vda3 at the next start" not in out, out
            g.poweroff()
        with boot(img, root=True, name="t-fu-mkoutside-2", mem="768M") as (g, vm):
            print("     the next start: " + keine(vm).replace("\n", " | ")[:600])
            assert f"2 OUTSIDEWORLD volumes: vda2 ({g2}), vda3 ({g3}). None is used" in vm.text(), keine(vm)
            g.poweroff()


# ------------------------------------------------------------------------------------------------------------ 6. /proc/<pid>/exe

@test
def followups_proc_exe_keeps_the_whole_path():
    """A program in a directory 800 bytes deep (four names of 200 letters; TouhouOS's own tools, cp among them, take paths up to 1023 bytes): /proc/self/exe and
    /proc/<pid>/exe give its whole path, as Linux does up to PATH_MAX.
    Before the fix the kernel kept 127 bytes of it (char exe[128] in the process), so the link named a file that does not exist."""
    with boot(None, root=True, name="t-fu-exe") as (g, vm):                   # (the shell stays in its directory: its prompt shows the whole working directory)
        g.ok("D=/tmp")
        for i in range(4):
            g.ok(f"D=$D/{'d' * 199}{i}")
        here = g.ok("mkdir -p $D && echo $D").strip().splitlines()[-1]
        assert len(here) == 4 + 4 * 201, here
        g.ok("cp /ScarletDevilMansion/bin/kappabox $D/readlink && cp /ScarletDevilMansion/bin/kappabox $D/sleep")
        out = g.ok("$D/readlink /proc/self/exe").strip().splitlines()[-1]
        print(f"     /proc/self/exe of a program {len(here) + 9} bytes deep: {len(out)} bytes back")
        assert out == here + "/readlink", f"/proc/self/exe is not the whole path ({len(out)} of {len(here) + 9} bytes): {out[:80]!r}..."
        out = g.ok("$D/sleep 20 & P=$!; sleep 1; readlink /proc/$P/exe; kill $P").strip().splitlines()      # (sleep 1: until the child has exec'd)
        assert out and out[-1] == here + "/sleep", f"/proc/<pid>/exe of another process: {[l[:60] + '...' for l in out]}"
        assert g.ok("readlink /proc/$$/exe").strip().splitlines()[-1] == "/ScarletDevilMansion/bin/gapsh"      # a short one is as before


# ------------------------------------------------------------------------------------------------------------ 7. a password set by the distribution

@test
def followups_a_password_set_elsewhere_is_kept():
    """A password written into /etc/shadow the way the distribution's passwd (shadow-utils, pam_unix) writes one: a new file renamed over /etc/shadow, never
    through TouhouOS's etc_commit. SHOULD: init keeps it on the HUMANVILLAGE volume within seconds, as TouhouOS's own passwd keeps one (Keine says so), and the
    password logs in after a restart. Before the fix the change lasted until the restart (docs/UNIFIED_ROOT.md, "State: Linux privileges", "Not yet")."""
    hashed = gap_hash("hatsumoude", "fusalt")
    with Image("fu-shadow", 64 * MIB, [hv_part()]) as img:
        with etc_boot(img, name="t-fu-shadow-1") as (g, vm):
            g.ok(f"sed 's|^reimu:[^:]*:|reimu:{hashed}:|' /etc/shadow > /etc/nshadow && chmod 600 /etc/nshadow && mv /etc/nshadow /etc/shadow")
            deadline = time.time() + scaled(30)
            while True:
                out, rc = g.run(f"grep -c '^reimu:{re.escape(hashed)}:' {KEPT}/shadow")
                if out.strip().endswith("1") or time.time() > deadline:
                    break
                time.sleep(1)
            said = [l for l in vm.text().splitlines() if "kept on the HUMANVILLAGE volume" in l]
            print("     " + (said[-1].strip() if said else "(init said nothing)"))
            assert out.strip().endswith("1"), f"the new password was not kept on the volume within 30 s: {out!r}"
            assert any("a password set outside TouhouOS's passwd (reimu)" in l for l in said), said
            g.poweroff()
        img.check()
        kept = read_kept(img, "shadow")
        assert kept and f"reimu:{hashed}:".encode() in kept, kept
        with etc_boot(img, login=True, name="t-fu-shadow-2") as (g, vm):
            login_as(vm, g, "reimu", "hatsumoude")
            assert g.ok("whoami").strip().splitlines()[-1] == "reimu"
            g.poweroff()


# ------------------------------------------------------------------------------------------------------------ 8. a UDP responder's port

@test
def net_udp_responder_port():
    """(no QEMU) The UDP responders of the network tests (net_sntp_host's NTP server, net_dns_host's DNS server) bind a port that Windows lets them have. Before the
    fix serve() picked the port with free_port(), a TCP probe, and a UDP bind to it failed with WinError 10013 whenever the port was in a range Windows reserves for
    UDP only (Hyper-V and WSL reserve ranges per protocol: `netsh int ipv4 show excludedportrange protocol=udp`); here free_port() is made to return such a port
    when this PC has one (a TCP-free port in a UDP-excluded range), and every responder must still come up and answer."""
    import socket
    import subprocess
    import case_net
    excluded = []
    try:
        r = subprocess.run(["netsh", "int", "ipv4", "show", "excludedportrange", "protocol=udp"], capture_output=True, text=True, timeout=30)
        excluded = [(int(a), int(b)) for a, b in re.findall(r"^\s*(\d+)\s+(\d+)", r.stdout, re.M)]
    except (OSError, subprocess.SubprocessError):
        pass
    def binds(kind, port):
        s = socket.socket(socket.AF_INET, kind)
        try:
            s.bind(("127.0.0.1", port))
            return True
        except OSError:
            return False
        finally:
            s.close()

    bad = None                                                                # free for TCP (what free_port() could hand out), refused for UDP
    for lo, hi in excluded:
        bad = next((p for p in range(lo, min(hi, lo + 20) + 1) if binds(socket.SOCK_STREAM, p) and not binds(socket.SOCK_DGRAM, p)), None)
        if bad:
            break
    print(f"     UDP-excluded ranges on this PC: {excluded[:6]}{' ...' if len(excluded) > 6 else ''}; a TCP-free port among them: {bad}")
    saved = case_net.free_port
    if bad:
        case_net.free_port = lambda: bad
    query = {case_net._NtpHandler: b"\x23" + b"\0" * 47,                                  # an NTP client request (version 4, mode 3)
             case_net._DnsHandler: bytes.fromhex("123401000001000000000000056b617070610867656e736f6b796f0000010001")}    # kappa.gensokyo, A
    try:
        for handler, q in query.items():
            srv, port = case_net.serve(case_net._UdpServer, handler)
            try:
                assert port != bad, f"{handler.__name__}: bound to {port}, a port Windows keeps from UDP"
                c = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
                c.settimeout(5)
                c.sendto(q, ("127.0.0.1", port))
                data, _ = c.recvfrom(512)
                c.close()
                assert data, handler.__name__
            finally:
                srv.shutdown()
                srv.server_close()
    finally:
        case_net.free_port = saved
