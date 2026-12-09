"""Keine's records: files of /etc and /Hakurei/etc kept on the HUMANVILLAGE volume (docs/PERSISTENT_ETC.md).

Each test builds a disk image with tools/mkdisk.py (see case_storage.py), changes something in the guest, powers off, boots the
same image again and looks whether the change is still there; or it puts files into /.system/etc on the image from the host and
checks what init makes of them. After the guest is gone the image is checked with mkdisk's independent FAT checker.

Run just these with:  python tests/run_all.py etc_,accounts_persist
"""
import contextlib
import hashlib
import re

import mkdisk
from case_storage import Image, Guest, hv_part, MIB
from case_usbstorage import XHCI, stick
from harness import test, Qemu

KEPT = "/HumanVillage/.system/etc"
KLOG_LINE = re.compile(r"^\[[A-Z][A-Za-z]+\] .*(\n|$)", re.M)


@contextlib.contextmanager
def boot(img, user="root", host="gensokyo", cmdline="", name="t-etc", login=False, extra=()):
    """Boots the image in text mode: a root shell (user=root), reimu's shell, or the login prompt (login=True)."""
    cl = "text bootlog=off " + cmdline
    if login:
        cl += " login"
    elif user == "root":
        cl += " user=root"
    with Qemu(cmdline=cl.strip(), disk=img.path if img else None, name=name, mem="512M", extra=list(extra)) as vm:
        g = Guest(vm, user == "root")
        if not login:
            vm.expect(rf"{user}@{host} \S+ [#$] ", timeout=90)
        g.prompt = rf"{user}@\S+ \S+ [#$] "                 # the host name may change during the test
        yield g, vm


def say(g, cmd, timeout=60):
    """What a command printed, without kernel log lines the console may interleave with it."""
    return KLOG_LINE.sub("", g.ok(cmd, timeout)).strip()


def read_kept(img, name):
    vol = img.volume(1)
    try:
        return vol.read_file(f"/.system/etc/{name}")
    except mkdisk.MkdiskError:
        return None
    finally:
        vol.close()


def hv_image(name, files=None):
    return Image(name, 64 * MIB, [hv_part(files)])


@test
def accounts_persist_password():
    """reimu sets a password with passwd; after a restart the login prompt wants exactly that password."""
    with hv_image("etc-password") as img:
        with boot(img, user="reimu", name="t-etc-pw1") as (g, vm):
            vm.send("passwd\n")
            vm.expect(r"New password: ", timeout=40)
            vm.send("kagura\n")
            vm.expect(r"Retype new password: ", timeout=30)
            vm.send("kagura\n")
            out = vm.expect(r"password updated for reimu(.*?)" + g.prompt, timeout=60).group(1)
            assert "lasts only until" not in out, out
            g.poweroff()                                   # reimu may not power off: sync, then pull the plug
        img.check()
        shadow = read_kept(img, "shadow")
        assert shadow and re.search(rb"^reimu:\$6\$[A-Za-z0-9./]{1,16}\$[A-Za-z0-9./]{86}:", shadow, re.M), shadow     # SHA-512 crypt since 2026-12-08
        assert b"kagura" not in shadow

        with boot(img, login=True, name="t-etc-pw2") as (g, vm):
            vm.expect(r"/etc restored from the Human Village's records \(/HumanVillage/\.system/etc\): shadow", timeout=90)
            vm.expect(r"gensokyo login: ", timeout=90)
            vm.send("reimu\n")
            vm.expect(r"Password: ", timeout=40)
            vm.send("\n")                                  # the old empty password no longer works
            vm.expect(r"Login incorrect", timeout=40)
            vm.expect(r"gensokyo login: ", timeout=40)
            vm.send("reimu\n")
            vm.expect(r"Password: ", timeout=40)
            vm.send("kagura\n")
            g.prompt = r"reimu@gensokyo \S+ \$ "
            vm.expect(g.prompt, timeout=40)
            assert say(g, "whoami") == "reimu"
            out = say(g, "ls -l /etc/shadow")
            assert out.startswith("-rw-------") and " root " in out, out


@test
def accounts_persist_adduser():
    """adduser on the volume: the account, its group, its seat and its own home are all still there after a restart."""
    with hv_image("etc-adduser") as img:
        with boot(img, name="t-etc-add1") as (g, vm):
            assert "youmu joins the Human Village (uid 1004)" in say(g, "adduser -L -c 'Youmu Konpaku' youmu")
            out = say(g, "ls -ld /HumanVillage/youmu")
            assert re.search(r"^drwx------ .* youmu +youmu ", out), out    # hers at once, not root's
            g.poweroff()
        img.check()
        assert b"youmu:x:1004:1004:Youmu Konpaku:/HumanVillage/youmu:/bin/gapsh" in read_kept(img, "passwd")       # the spelling an older build reads
        assert b"youmu:!:" in read_kept(img, "shadow")

        with boot(img, name="t-etc-add2") as (g, vm):
            assert "youmu:x:1004:1004:Youmu Konpaku" in say(g, "grep ^youmu /etc/passwd")
            assert "youmu" in say(g, "grep ^shrine /etc/group")
            assert "youmu:!:" in say(g, "grep ^youmu /etc/shadow")
            out = say(g, "ls -ld /HumanVillage/youmu")
            assert re.search(r"^drwx------ .* youmu +youmu ", out), out
            assert "uid=1004(youmu)" in say(g, "su youmu -c id")
            assert "youmu has left the Human Village" in say(g, "deluser youmu")
            g.poweroff()
        img.check()
        assert b"youmu" not in read_kept(img, "passwd") and b"youmu" not in read_kept(img, "group")


@test
def etc_timezone_hostname():
    """timezone and hostname set by root are kept: after a restart the clock shows JST and the prompt the new name."""
    with hv_image("etc-tz") as img:
        with boot(img, name="t-etc-tz1") as (g, vm):
            assert "the shrine now keeps JST-9 time" in say(g, "timezone JST-9")
            assert say(g, "hostname hakugyokurou") == ""
            assert say(g, "date +%Z") == "JST"
            assert say(g, "hostname") == "hakugyokurou"
            assert "JST-9" in say(g, "su reimu -c timezone")
            g.fails("su reimu -c 'timezone UTC'", "only root may set the time zone")
            g.poweroff()
        img.check()
        assert read_kept(img, "timezone") == b"JST-9\n"
        assert read_kept(img, "hostname") == b"hakugyokurou\n"

        with boot(img, host="hakugyokurou", name="t-etc-tz2") as (g, vm):
            assert say(g, "cat /Hakurei/etc/timezone") == "JST-9"
            assert say(g, "date +%Z") == "JST"
            assert say(g, "uname -n") == "hakugyokurou"
            assert "JST-9 (JST, UTC+09:00)" in say(g, "timezone")
            out = say(g, "etckeep")
            assert re.search(r"timezone +/Hakurei/etc/timezone +kept on the volume, same as the live file", out), out
            assert re.search(r"hostname +/etc/hostname +kept on the volume, same as the live file", out), out
            assert re.search(r"passwd +/etc/passwd +not kept", out), out
            # a time zone the libc cannot read is refused instead of quietly meaning UTC
            g.fails("timezone Asia/Tokyo", "cannot understand")
            g.poweroff()


@test
def etc_corrupt_fallback():
    """Damaged files on the volume fall back to the initrd default, one Keine line each; good ones are still used."""
    files = {
        "/.system/etc/passwd": b"root:x:0:0:Yukari Yakumo:/root:/bin/gapsh\nreimu:x:1000\n",          # a line cut short
        "/.system/etc/shadow": b"root:!:19000:0:99999:7:::\nreimu:$gap$abc$1234",                   # no newline at the end
        "/.system/etc/hostname": b"bad host name\n",
        "/.system/etc/network.conf": b"eth0 static 10.0.2.15/24 gateway 192.168.9.1\n",            # gateway outside the network
        "/.system/etc/update.conf": b"url=http://10.0.2.2:8080/\nkey=00112233aabbccdd\n",
        "/.system/etc/timezone": b"EST5EDT,M3.2.0,M11.1.0\n",
        # a power cut between "sync" and "rename" on a FAT driver that freed the old clusters first: the complete .new wins
        "/.system/etc/group": b"root:x:0:root\nreimu:x:10",
        "/.system/etc/group.new": b"root:x:0:root\nreimu:x:1000:reimu\nshrine:x:100:reimu\nyoumu:x:1004:youmu\n",
    }
    with hv_image("etc-corrupt", files) as img:
        with boot(img, name="t-etc-corrupt") as (g, vm):
            log = vm.text()
            for name, why in (("passwd", r"line 2: 3 fields, a passwd line has 7"), ("shadow", r"the last line is cut short"),
                              ("hostname", r"line 1: a host name has only letters"), ("network.conf", r"line 1: the gateway 192\.168\.9\.1")):
                rx = rf"\[Keine\] {re.escape(KEPT)}/{re.escape(name)} is damaged \({why}.*?\): Keine falls back to the initrd default"
                assert len(re.findall(rx, log)) == 1, f"expected one fallback line for {name}:\n" + log[-3000:]
            assert re.search(r"/etc restored from the Human Village's records \(/HumanVillage/\.system/etc\): group timezone update\.conf", log), log[-3000:]
            assert re.search(rf"\[Keine\] {re.escape(KEPT)}/group is damaged \(the last line is cut short.*?\): the complete group\.new written just before is used", log), log[-3000:]
            assert "youmu:x:1004:youmu" in say(g, "grep ^youmu /etc/group")
            assert "reimu:x:1000:1000:Reimu Hakurei" in say(g, "grep ^reimu /etc/passwd")
            assert "reimu::" in say(g, "grep ^reimu /etc/shadow")
            assert say(g, "hostname") == "gensokyo"
            assert say(g, "cat /Hakurei/etc/timezone") == "EST5EDT,M3.2.0,M11.1.0"
            assert "key=00112233aabbccdd" in say(g, "cat /Hakurei/etc/update.conf")
            assert "dhcp" in say(g, "cat /Hakurei/etc/network.conf")           # the initrd's comments
            g.fails("ls /etc/timezone /etc/update.conf /etc/network.conf", "No such file")      # TouhouOS's own settings are not in /etc any more
            out = say(g, "etckeep check passwd update.conf; true")
            assert re.search(r"/HumanVillage/\.system/etc/passwd: damaged: line 2", out), out
            assert "/etc/passwd: fine" in out and "/Hakurei/etc/update.conf: fine" in out and "/HumanVillage/.system/etc/update.conf: fine" in out, out
            # a damaged text is refused by the tools before it reaches /etc or the volume
            g.fails("hostname 'not ok'", "not a host name")
            g.fails("timezone '9JST'", "")
            g.poweroff()


@test
def etc_shadow_permissions():
    """The kept shadow file is root's: a resident can neither list .system nor read the file, nor read the raw partition."""
    files = {"/.system/etc/shadow": b"root:!:19000:0:99999:7:::\nreimu::19000:0:99999:7:::\nmarisa::19000:0:99999:7:::\n"
                                    b"sakuya::19000:0:99999:7:::\nsumireko::19000:0:99999:7:::\n"}
    with hv_image("etc-perm", files) as img:
        with boot(img, user="reimu", name="t-etc-perm") as (g, vm):
            out = say(g, "ls -ld /HumanVillage/.system")
            assert re.search(r"^drwx------ .* root +root ", out), out
            g.fails(f"cat {KEPT}/shadow", "Permission denied")
            g.fails(f"ls {KEPT}", "Permission denied")
            g.fails("head -c 512 /dev/vda1 > /dev/null", "Permission denied")
            g.fails("cat /etc/shadow", "Permission denied")
            assert "(only root can look)" in say(g, "etckeep")
            # root (through marisa's sudo) sees the file, mode 0600 and root's
            out = say(g, f"su marisa -c 'sudo ls -l {KEPT}/shadow'")
            assert out.startswith("-rw-------") and " root " in out, out
            g.poweroff()


@test
def etc_nohumanvillage():
    """nohumanvillage: the kept files are ignored and changes stay in RAM; the disk is not touched."""
    files = {"/.system/etc/hostname": b"hakugyokurou\n", "/.system/etc/timezone": b"JST-9\n"}
    with hv_image("etc-novolume", files) as img:
        before = img.sha()
        with boot(img, cmdline="nohumanvillage", name="t-etc-novol") as (g, vm):
            assert "/etc restored" not in vm.text() and "no records kept" not in vm.text()
            assert say(g, "hostname") == "gensokyo"
            assert say(g, "cat /Hakurei/etc/timezone") == "UTC"
            assert "No HUMANVILLAGE volume is mounted" in say(g, "etckeep")
            out = say(g, "timezone JST-9")
            assert "the shrine now keeps JST-9 time" in out and "lasts only" not in out, out
            assert say(g, "date +%Z") == "JST"
            g.poweroff()
        assert img.sha() == before, "the disk changed although nohumanvillage was given"


@test
def etc_usb_stick():
    """HUMANVILLAGE on a USB stick (the owner's setup): the records are back before the first session starts."""
    files = {"/.system/etc/hostname": b"hakugyokurou\n", "/.system/etc/timezone": b"JST-9\n"}
    with hv_image("etc-stick", files) as img:
        with boot(None, host="hakugyokurou", extra=XHCI + stick(img), name="t-etc-stick") as (g, vm):
            assert re.search(r"\[Keine\] /etc restored from the Human Village's records \(/HumanVillage/\.system/etc\): hostname timezone", vm.text())
            assert re.search(r"Keine's records: /HumanVillage/\.system/etc on /dev/sd[a-z]1 \(read-write\)", say(g, "etckeep"))
            assert say(g, "date +%Z") == "JST"
            assert "hakugyokurou" in say(g, "su marisa -c 'sudo hostname'")
            g.poweroff()
        img.check()


# ---------------------------------------------------------------------------------------------------------------------------------------------------------------------
# A volume kept by a system from before phase 1A of docs/UNIFIED_ROOT.md: its passwd names the shells in /bin, which is a distribution's now

OLD_PASSWD = (b"root:x:0:0:Yukari Yakumo:/root:/bin/gapsh\n"
              b"reimu:x:1000:1000:Reimu Hakurei:/HumanVillage/reimu:/bin/gapsh\n"
              b"marisa:x:1001:1001:Marisa Kirisame:/HumanVillage/marisa:/bin/sh\n"          # /bin/sh was a link to gapsh
              b"sakuya:x:1002:1002:Sakuya Izayoi:/HumanVillage/sakuya:/bin/gapsh\n"
              b"sumireko:x:1003:1003:Sumireko Usami:/HumanVillage/sumireko:/bin/gapsh\n")


def gap_hash(password, salt):
    """The shadow hash of user/libc/src/crypto.c (gap_hash_password): SHA-256 over salt and password, then 3000 rounds over the digest, salt and password."""
    d = hashlib.sha256(salt.encode() + password.encode()).digest()
    for _ in range(3000):
        d = hashlib.sha256(d + salt.encode() + password.encode()).digest()
    return f"$gap${salt}${d.hex()}"


def login_as(vm, g, user, password, host="gensokyo"):
    vm.expect(rf"{host} login: ", timeout=90)
    vm.send(f"{user}\n")
    vm.expect(r"Password: ", timeout=40)
    vm.send(f"{password}\n")
    g.prompt = rf"{user}@{host} \S+ \$ "
    vm.expect(g.prompt, timeout=60)


@test
def accounts_persist_before_the_move():
    """A passwd and shadow kept by a system from before the programs moved to /ScarletDevilMansion (shells /bin/gapsh and /bin/sh): /bin/gapsh, which no longer
    exists, is read as /ScarletDevilMansion/bin/gapsh in /etc/passwd with one Keine line, /bin/sh (which exists: the fallback, gapsh) stays as written (the
    lead's rule of 2026-12-01, docs/reviews/2026-12-01-unify.md F3 and F4), the kept copy is left as the older system wrote it, the kept password still logs in,
    and a password changed now survives a restart"""
    shadow = (f"root:!:19000:0:99999:7:::\nreimu:{gap_hash('kagura', 'oldsalt')}:19000:0:99999:7:::\nmarisa::19000:0:99999:7:::\n"
              "sakuya::19000:0:99999:7:::\nsumireko::19000:0:99999:7:::\n").encode()
    with hv_image("etc-before-move", {"/.system/etc/passwd": OLD_PASSWD, "/.system/etc/shadow": shadow}) as img:
        with boot(img, login=True, name="t-etc-move1") as (g, vm):
            vm.expect(rf"\[Keine\] {re.escape(KEPT)}/passwd names 4 of TouhouOS's shells as /bin/NAME, the spelling an older build reads: /etc/passwd has them in "
                      r"/ScarletDevilMansion", timeout=90)
            vm.expect(r"/etc restored from the Human Village's records \(/HumanVillage/\.system/etc\): passwd shadow", timeout=30)
            login_as(vm, g, "reimu", "kagura")                       # the shell from the kept passwd exists: the login works
            assert say(g, "grep ^reimu /etc/passwd") == "reimu:x:1000:1000:Reimu Hakurei:/HumanVillage/reimu:/ScarletDevilMansion/bin/gapsh"
            assert say(g, "grep ^marisa /etc/passwd").endswith(":/bin/sh")       # /bin/sh exists (the fallback, gapsh): as written
            assert say(g, "grep -c ':/bin/' /etc/passwd; true") == "1"
            assert say(g, "echo $SHELL") == "/ScarletDevilMansion/bin/gapsh"
            out = say(g, "su marisa -c 'sudo etckeep'")
            # the kept copy is exactly what the volume keeps of the live file (etc_volume_text: TouhouOS's shells as /bin/NAME), so the status says plainly "same"
            assert re.search(r"passwd +/etc/passwd +kept on the volume, same as the live file$", out, re.M), out
            assert re.search(r"shadow +/etc/shadow +kept on the volume, same as the live file", out), out
            vm.send("passwd\n")                                          # a password changed after the update
            vm.expect(r"Current password: ", timeout=40)
            vm.send("kagura\n")
            vm.expect(r"New password: ", timeout=40)
            vm.send("shimenawa\n")
            vm.expect(r"Retype new password: ", timeout=30)
            vm.send("shimenawa\n")
            out = vm.expect(r"password updated for reimu(.*?)" + g.prompt, timeout=60).group(1)
            assert "lasts only until" not in out, out
            g.poweroff()
        img.check()
        assert read_kept(img, "passwd") == OLD_PASSWD, "the kept passwd must stay as the older system wrote it (a rolled-back update still finds its shells)"
        kept_shadow = read_kept(img, "shadow")
        assert re.search(rb"^reimu:\$6\$[^:]+:", kept_shadow, re.M) and b"oldsalt" not in kept_shadow, kept_shadow     # the new one is SHA-512 crypt (2026-12-08)

        with boot(img, login=True, name="t-etc-move2") as (g, vm):
            vm.expect(rf"\[Keine\] {re.escape(KEPT)}/passwd names 4 of TouhouOS's shells as /bin/NAME", timeout=90)
            vm.expect(r"gensokyo login: ", timeout=90)
            vm.send("reimu\n")
            vm.expect(r"Password: ", timeout=40)
            vm.send("kagura\n")                                          # the old password no longer works
            vm.expect(r"Login incorrect", timeout=40)
            login_as(vm, g, "reimu", "shimenawa")
            assert say(g, "whoami") == "reimu"
            assert say(g, "readlink /proc/$$/exe") == "/ScarletDevilMansion/bin/gapsh"
            g.poweroff()
        img.check()


@test
def etc_status_sets_linuxroot_accounts_apart():
    """While a Linux distribution is installed, its system accounts are in the live passwd, group and shadow and never in the copies on the volume (etcstore.h,
    "Accounts in RAM only"). Since 2026-12-01 the rule is etcstore's uid range, not linuxroot's manifest (the lead's decision: the volume keeps root and uids
    1000-59999, groups of root, that range and shrine), and etckeep compares the kept copy with etc_volume_text() of the live file, the one definition of what the
    volume keeps: so the status says "same as the live file but for the Linux distribution's 3 accounts" for the accounts linuxroot merged, counts a system
    account a package's useradd would add (no manifest lists it) the same way, still sees a real difference, etckeep save says what it left out, and after
    linuxroot -d the files are plainly the same again. (Before the switch etckeep matched the manifest by name and called the kept passwd's TouhouOS shells,
    which the volume keeps as /bin/NAME, a difference to be "moved at boot".)"""
    import tarfile
    from case_linux_dyn import tar_bytes, testix

    def states():
        out = say(g, "etckeep")
        return {m.group(1): m.group(2) for m in re.finditer(r"^(passwd|group|shadow) +/etc/\S+ +(.*)$", out, re.M)}

    same = "kept on the volume, same as the live file"
    with hv_image("etc-linuxroot", {"/testix.tar.gz": tar_bytes(testix(), True, tarfile.PAX_FORMAT)}) as img:
        with boot(img, name="t-etc-linuxroot") as (g, vm):
            say(g, "etckeep save passwd group shadow")
            assert states() == {"passwd": same, "group": same, "shadow": same}, states()
            out = say(g, "linuxroot /HumanVillage/testix.tar.gz 2>&1", timeout=120)
            assert "accounts added in RAM only (never kept on the HUMANVILLAGE volume): 3 users, daemon bin nobody; 4 groups" in out, out
            ram = same + " but for the Linux distribution's {} accounts, kept in RAM only"
            assert states() == {"passwd": ram.format(3), "group": ram.format(4), "shadow": ram.format(3)}, states()
            # an account no manifest lists, as a package's useradd writes it (uid and gid below 1000): in RAM only by the uid rule, so no difference either
            say(g, "cp /etc/passwd /tmp/passwd.before; cp /etc/group /tmp/group.before; "
                   "echo 'kappad:x:999:999::/nonexistent:/usr/sbin/nologin' >> /etc/passwd; echo 'kappad:x:999:' >> /etc/group")
            assert states() == {"passwd": ram.format(4), "group": ram.format(5), "shadow": ram.format(3)}, states()
            say(g, "cp /tmp/passwd.before /etc/passwd; cp /tmp/group.before /etc/group")
            # a difference of its own is still one, and saving it keeps the people only
            say(g, "echo 'kogasa:x:1010:1000:Kogasa Tatara:/HumanVillage/kogasa:/ScarletDevilMansion/bin/gapsh' >> /etc/passwd")
            assert states()["passwd"].startswith("kept, but the live file differs"), states()
            assert say(g, "etckeep save passwd") == "etckeep: /etc/passwd is kept on the volume, without the Linux distribution's 3 accounts (in RAM only)"
            assert states()["passwd"] == ram.format(3), states()
            kept = say(g, f"cat {KEPT}/passwd")
            assert re.search(r"^kogasa:x:1010:", kept, re.M) and not re.search(r"^(daemon|bin|nobody):", kept, re.M), kept
            out = say(g, "linuxroot -d 2>&1", timeout=120)
            assert "3 users and 4 groups" in out, out
            assert states() == {"passwd": same, "group": same, "shadow": same}, states()
            g.poweroff()
        img.check()