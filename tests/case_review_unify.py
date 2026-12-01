"""An independent review of phases 1A and 1B of the unified root (docs/UNIFIED_ROOT.md; findings in docs/reviews/2026-12-01-unify.md).

Each test shows a finding (review_unify_odd_archives several of them, one boot) with a concrete input: a small archive made here (as hostile as the review could
make it) or a volume kept on the HUMANVILLAGE partition. They assert what SHOULD happen; a test was marked @xfail while its findings stood, and the marker went
when they were fixed (2026-12-01, branch agent/apt-recon: F1, F3 to F12, F15, F16; the fixes added checks of their own). F2 (sshd) is still open. The tests
collect what they saw before asserting and print it as FOUND: lines, so a failure tells the whole story, not only its first symptom (run_all.py shows one line
of an expected failure).

    python tools/qemu-slot.py --slots 3 -- python tests/run_all.py review_unify

None of them needs WSL; review_unify_ssh_key_of_added_account needs the host's OpenSSH client (as tests/case_ssh.py does).
"""
import gzip
import io
import re
import tarfile

from harness import test, xfail

MTIME = 1700000000
HV_SHADOW = "/HumanVillage/.system/etc/shadow"


def member(name, kind=tarfile.REGTYPE, data=b"", mode=0o644, link="", uid=0, gid=0):
    ti = tarfile.TarInfo(name)
    ti.type, ti.mode, ti.mtime, ti.linkname, ti.uid, ti.gid = kind, mode, MTIME, link, uid, gid
    ti.size = len(data) if kind == tarfile.REGTYPE else 0
    return ti, data


def tar_of(members, fmt=tarfile.GNU_FORMAT):
    buf = io.BytesIO()
    with tarfile.open(fileobj=buf, mode="w", format=fmt) as tf:
        for ti, data in members:
            tf.addfile(ti, io.BytesIO(data) if ti.size else None)
    return buf.getvalue()


def merged():
    """The four links at the top that every archive must have to pass linuxroot's first pass (merged /usr)."""
    return [member(n, tarfile.SYMTYPE, link="usr/" + n) for n in ("bin", "sbin", "lib", "lib64")]


def accounts(home="/nonexistent", shell="/usr/sbin/nologin"):
    """etc/passwd and etc/group with one system account, review (uid and gid 997, free in TouhouOS), which linuxroot adds."""
    return [member("etc/passwd", data=f"root:x:0:0:root:/root:/bin/bash\nreview:x:997:997:review:{home}:{shell}\n".encode()),
            member("etc/group", data=b"root:x:0:\nreview:x:997:\n")]


def lines(text):
    return "\n     ".join(text.splitlines())


def report(problems):
    """Prints every problem (run_all.py shows only the first line of an expected failure) and fails when there is one."""
    for p in problems:
        print("     FOUND: " + p)
    assert not problems, f"{len(problems)} problem(s): " + " | ".join(problems)


# ---------------------------------------------------------------------------------------------------------------------------------------------------------------------
# F1: a symbolic link etc/NAME.new in the archive (NAME one of passwd, group, shadow, hostname) is where etc_write_atomic writes the next version of
# /etc/NAME. linuxroot's own account merge (etc_commit_ram) runs right after the files are unpacked, follows the link as root, overwrites whatever it names with
# the account text, chmods it, and renames the link over /etc/NAME.

@test
def review_unify_new_file_link_in_etc():
    """a distribution archive with etc/group.new -> the kept shadow on the volume and etc/passwd.new -> /Hakurei/etc/profile: installing it must not change
    either file, nor turn /etc/group and /etc/passwd into links (linuxroot leaves every etc/NAME.new out, as a shared file); after a restart marisa's kept
    password must still be wanted (and sudo with it)"""
    from case_etc import boot, say, read_kept, hv_image, gap_hash
    shadow = (f"root:!:19000:0:99999:7:::\nreimu::19000:0:99999:7:::\nmarisa:{gap_hash('kagura', 'reviewsalt')}:19000:0:99999:7:::\n"
              "sakuya::19000:0:99999:7:::\nsumireko::19000:0:99999:7:::\n").encode()
    plant = tar_of(merged() + accounts() + [
        member("etc/group.new", tarfile.SYMTYPE, link=HV_SHADOW),                     # the kept shadow on the HUMANVILLAGE volume
        member("etc/passwd.new", tarfile.SYMTYPE, link="/Hakurei/etc/profile"),        # one of TouhouOS's own settings
        member("usr/share/review/readme", data=b"an ordinary file\n"),
    ])
    problems = []
    with hv_image("review-unify-plant", {"/.system/etc/shadow": shadow, "/plant.tar": plant}) as img:
        with boot(img, name="t-review-plant1") as (g, vm):
            assert say(g, "grep ^marisa: /etc/shadow").startswith("marisa:$gap$reviewsalt$"), "the kept shadow was not restored"
            profile = say(g, "cat /Hakurei/etc/profile")
            out, rc = g.run("linuxroot /HumanVillage/plant.tar 2>&1", timeout=120)
            print("     linuxroot (exit %d):\n     %s" % (rc, lines(out)))
            shared = re.search(r"left out, shared with TouhouOS[^\n]*", out)
            if rc != 0 or not shared or "etc/group.new" not in shared.group(0) or "etc/passwd.new" not in shared.group(0):
                problems.append(f"linuxroot (exit {rc}) did not leave etc/group.new and etc/passwd.new out as shared files")
            seen = say(g, "ls -l /etc/group /etc/passwd; echo ---; head -2 /Hakurei/etc/profile; echo ---; head -2 " + HV_SHADOW)
            print("     after it:\n     " + lines(seen))
            if say(g, "cat /Hakurei/etc/profile") != profile:
                problems.append("/Hakurei/etc/profile was overwritten (with the passwd text) by linuxroot's account merge")
            for f in ("/etc/group", "/etc/passwd"):
                if say(g, f"ls -l {f}").startswith("l"):
                    problems.append(f"{f} is a symbolic link now: " + say(g, f"readlink {f}"))
            g.poweroff()
        img.check()
        kept = read_kept(img, "shadow")
        if kept != shadow:
            problems.append(f"the kept shadow on the volume changed; it begins {kept[:60]!r}")

        with boot(img, login=True, name="t-review-plant2") as (g, vm):
            vm.expect(r"gensokyo login: ", timeout=120)
            damaged = re.search(r"\[Keine\] [^\n]*shadow is damaged[^\n]*", vm.text())
            if damaged:
                problems.append("at the restart: " + damaged.group(0).strip())
            vm.send("marisa\n")
            vm.expect(r"Password: ", timeout=40)
            vm.send("\n")                                                               # no password at all
            m = vm.expect(r"(Login incorrect|marisa@gensokyo \S+ \$ )", timeout=60)
            if m.group(1) != "Login incorrect":
                g.prompt = r"marisa@gensokyo \S+ \$ "
                problems.append("after the restart marisa logs in with an EMPTY password (hers was 'kagura')")
                out, rc = g.run("sudo id -u", timeout=60)
                if out.strip().endswith("0"):
                    problems.append("and `sudo id -u` as marisa prints 0 without asking for a password: root at the console")
    report(problems)


@test
def review_unify_new_file_link_gives_shadow_to_a_user():
    """a resident who is not a sudoer (reimu) makes /tmp/review-mine; root installs an archive with etc/shadow.new -> /tmp/review-mine: /etc/shadow must stay
    root's own file, reimu must read no password hash, and `su root` must still want root's password. Then the writer itself (etc_write_atomic): a link
    planted at /etc/group.new is not followed by adduser (the link goes, its target stays), and a directory at /etc/shadow.new makes adduser refuse before
    any file changed (F6: never a user without a shadow line)"""
    from case_etc import boot, say, hv_image
    own = tar_of(merged() + accounts() + [member("etc/shadow.new", tarfile.SYMTYPE, link="/tmp/review-mine")])
    take = b"echo 'root::19000:0:99999:7:::' > /tmp/review-mine\nsu -c 'id -u' root\n"      # what reimu does next: an empty password for root, then su
    problems = []
    with hv_image("review-unify-own", {"/own.tar": own, "/take.sh": take}) as img:
        with boot(img, name="t-review-own") as (g, vm):
            say(g, "su reimu -c 'touch /tmp/review-mine'; cp /HumanVillage/take.sh /tmp/take.sh; chmod 644 /tmp/take.sh")
            out, rc = g.run("linuxroot /HumanVillage/own.tar 2>&1", timeout=120)
            print("     linuxroot (exit %d):\n     %s" % (rc, lines(out)))
            seen = say(g, "ls -l /etc/shadow /tmp/review-mine")
            print("     after it:\n     " + lines(seen))
            if say(g, "ls -l /etc/shadow").startswith("l"):
                problems.append("/etc/shadow is now a link to " + say(g, "readlink /etc/shadow") + ", a file reimu owns")
                hashes, rc = g.run("su reimu -c 'cat /tmp/review-mine'")
                if "root:" in hashes:
                    problems.append("reimu reads every shadow line: " + " ".join(hashes.split())[:120])
                out, rc = g.run("su reimu -c 'sh /tmp/take.sh' 2>&1", timeout=60)
                print("     reimu runs take.sh (exit %d): %r" % (rc, out))
                if out.strip().splitlines() and out.strip().splitlines()[-1].strip() == "0":
                    problems.append("reimu writes an empty password for root into her file and `su -c 'id -u' root` prints 0: root without a password")
            g.run("linuxroot -d")
            # the writer: a link at NAME.new is replaced, never followed
            say(g, "echo untouched > /tmp/victim; chmod 644 /tmp/victim; ln -s /tmp/victim /etc/group.new")
            out, rc = g.run("adduser -L youmu 2>&1")
            after = say(g, "cat /tmp/victim; ls -l /etc/group | cut -c1; grep -c ^youmu: /etc/group; ls /etc/group.new 2>&1 | grep -c 'No such'")
            print(f"     adduser with a link at /etc/group.new (exit {rc}): {after!r}")
            if after.split() != ["untouched", "-", "1", "1"]:
                problems.append(f"etc_write_atomic and a link at /etc/group.new: (target, type of /etc/group, youmu in it, the link gone) = {after.split()}")
            g.run("deluser youmu")
            # a directory at NAME.new: refused, and nothing half added
            out, rc = g.run("mkdir /etc/shadow.new; adduser -L yuyuko 2>&1")
            half = say(g, "for f in passwd group shadow; do echo $f=$(grep -c ^yuyuko: /etc/$f); done")
            print(f"     adduser with a directory at /etc/shadow.new (exit {rc}): {out.strip()!r}; {half.split()}")
            if rc == 0 or half.split() != ["passwd=0", "group=0", "shadow=0"]:
                problems.append(f"adduser with a directory at /etc/shadow.new: exit {rc}, yuyuko's lines: {half.split()}")
            g.run("rmdir /etc/shadow.new")
    report(problems)


# ---------------------------------------------------------------------------------------------------------------------------------------------------------------------
# F2 (fixed in user/sbin/sshd/auth.c): an account linuxroot adds is locked in /etc/shadow and has a uid below 1000, and sshd now refuses both, whatever key
# the account's home (inside the distribution's own files) holds. F13 (fixed in forward.c): sshd keeps its slot files in /run/sshd and makes nothing in /var,
# so the distribution's var/run -> /run link is installed.

@test
def review_unify_ssh_key_of_added_account():
    """a distribution archive adds the system account review (uid 997, home /var/lib/review, shell /bin/sh) and brings
    /var/lib/review/.ssh/authorized_keys with a key: after `linuxroot` that key does not log in as review (the log says why) and marisa's key still does;
    the archive's var/run -> /run is installed (sshd keeps its slots in /run/sshd)"""
    from case_storage import Image, hv_part, MIB
    from case_ssh import VolumeGuest, make_key
    pub = make_key("review-unify")[1]
    arc = tar_of(merged() + accounts(home="/var/lib/review", shell="/bin/sh") + [
        member("var/lib/review/", tarfile.DIRTYPE, mode=0o755, uid=997, gid=997),
        member("var/lib/review/.ssh/", tarfile.DIRTYPE, mode=0o700, uid=997, gid=997),
        member("var/lib/review/.ssh/authorized_keys", data=(pub + "\n").encode(), mode=0o600, uid=997, gid=997),
        member("var/run", tarfile.SYMTYPE, link="/run"),                               # Ubuntu's
    ])
    with Image("review-unify-sshkey", 64 * MIB, [hv_part({"/sshkey.tar": arc})]) as img:
        with VolumeGuest(img, "t-review-sshkey") as g:
            g.install_keys("marisa", ["main"])
            r = g.ssh("id -un", user="review", key="review-unify")
            assert r.returncode == 255, ("review could log in before the archive was installed", r.returncode, r.stdout, r.stderr)
            assert g.out("ls -ld /run/sshd").startswith("drwx------"), "sshd keeps its slot files in /run/sshd, root's and 0700"
            out, rc = g.run("ls -ld /var/run 2>&1")
            assert rc != 0 and "No such file" in out, f"nothing of sshd's in /var: {out!r}"
            out = g.out("linuxroot /HumanVillage/sshkey.tar 2>&1", timeout=120)
            print("     linuxroot:\n     " + lines(out))
            assert "kept /var/run" not in out and g.out("readlink /var/run").strip() == "/run", out
            assert g.out("ls -ld /var/run/sshd").startswith("drwx------"), "through the distribution's link, /var/run/sshd is sshd's directory"
            assert g.out("grep ^review: /etc/shadow").startswith("review:!:")            # added, and locked
            r = g.ssh("id -un; id -u", user="review", key="review-unify")
            log = g.out("dmesg | grep 'failed publickey for review ' | tail -1")
            print("     ssh review@guest: exit %d, stdout %r\n     %s" % (r.returncode, r.stdout, lines(log)))
            assert r.returncode == 255 and b"review" not in r.stdout, f"a key the archive brought logs in as review: exit {r.returncode}, {r.stdout!r}\n{log}"
            assert re.search(r"failed publickey for review from \S+ port \d+ \(uid 997 is a system account's, not a resident's \(1000 to 59999\)\)", log), log
            r = g.ssh("id -un", user="marisa", key="main")
            assert r.returncode == 0 and r.stdout.strip() == b"marisa", ("marisa's key must still work", r.returncode, r.stdout, r.stderr)


# Each rule of sshd's lookup_account, one account each (lines added to /etc/passwd and /etc/shadow by hand; the keys are root's, in
# /Hakurei/etc/ssh/authorized_keys), and the shell rule seen from su as well: an account whose shell is false gets nothing from su either.
WHO_PASSWD = ["lockedx:x:1010:1010:locked:/HumanVillage/lockedx:/ScarletDevilMansion/bin/gapsh",
              "starred:x:1011:1011:starred:/HumanVillage/starred:/ScarletDevilMansion/bin/gapsh",
              "noshadow:x:1012:1012:no shadow line:/HumanVillage/noshadow:/ScarletDevilMansion/bin/gapsh",
              "falsesh:x:1013:1013:shell false:/HumanVillage/falsesh:/ScarletDevilMansion/bin/false",
              "dirsh:x:1014:1014:shell a directory:/HumanVillage/dirsh:/usr",
              "lowuid:x:500:500:system:/HumanVillage/lowuid:/ScarletDevilMansion/bin/gapsh",
              "highuid:x:65000:65000:high:/HumanVillage/highuid:/ScarletDevilMansion/bin/gapsh",
              "fine:x:1015:1015:a resident:/HumanVillage/fine:/ScarletDevilMansion/bin/gapsh"]
WHO_SHADOW = ["lockedx:!:19000:0:99999:7:::", "starred:*:19000:0:99999:7:::", "falsesh::19000:0:99999:7:::", "dirsh::19000:0:99999:7:::",
              "lowuid::19000:0:99999:7:::", "highuid::19000:0:99999:7:::", "fine::19000:0:99999:7:::"]
WHO_REFUSED = {"lockedx": r"the account is locked", "starred": r"the account is locked", "noshadow": r"it has no entry in /etc/shadow",
               "falsesh": r"its shell /ScarletDevilMansion/bin/false refuses logins", "dirsh": r"its shell /usr does not exist or cannot be run",
               "lowuid": r"uid 500 is a system account's", "highuid": r"uid 65000 is a system account's", "root": r"root never logs in by ssh"}


@test
def review_unify_sshd_who_may_log_in():
    """sshd lets in only a resident who could log in at the console: a locked account ('!' or '*'), one without a shadow line, one whose shell is false or a
    directory, a uid below 1000 or above 59999, and root are refused with their reason in the log, although each has a listed key; a new resident with a
    real shell and marisa come in; su gives the account whose shell is false nothing either"""
    from case_ssh import SshGuest
    with SshGuest("t-review-who", cmdline_extra="sshd.throttle=0") as g:                # (nine refusals in a row from one address)
        for line in WHO_PASSWD:
            g.run(f"echo '{line}' >> /etc/passwd")
        for line in WHO_SHADOW:
            g.run(f"echo '{line}' >> /etc/shadow")
        assert g.out("grep ^lockedx: /etc/shadow").strip().startswith("lockedx:!:") and g.out("grep ^starred: /etc/shadow").strip().startswith("starred:*:"), \
            g.out("tail -8 /etc/shadow")
        for name in list(WHO_REFUSED) + ["fine"]:
            g.install_keys(name, ["main"])
        for name, why in WHO_REFUSED.items():
            r = g.ssh("id -un", user=name, key="main")
            assert r.returncode == 255 and not r.stdout, (name, r.returncode, r.stdout, r.stderr)
            log = g.out(f"dmesg | grep 'failed publickey for {name} ' | tail -1")
            assert re.search(rf"failed publickey for {name} from \S+ port \d+ \({why}", log), (name, log)
            print(f"     {name}: refused (" + log.strip().split(" (", 1)[-1])
        for name in ("fine", "marisa"):
            r = g.ssh("id -un", user=name, key="main")
            assert r.returncode == 0 and r.stdout.strip() == name.encode(), (name, r.returncode, r.stdout, r.stderr)
        out, rc = g.run("su reimu -c \"su falsesh -c 'echo in-as-falsesh'\" 2>&1")
        assert "in-as-falsesh" not in out, f"su starts the shell, and false gives nothing: {out!r}"


# ---------------------------------------------------------------------------------------------------------------------------------------------------------------------
# F3: etc_migrate rewrites every /bin/NAME and /sbin/NAME shell of the kept passwd at every boot, but since phase 1B /bin/bash is a real shell (the
# distribution's, Ubuntu's own spelling); the kept copy is never rewritten, so the account gets a shell that does not exist after every restart.

@test
def review_unify_bin_bash_shell_kept():
    """`adduser -s /bin/bash kogasa` on this system (the shell Ubuntu names, /bin -> usr/bin): after a restart /etc/passwd still says /bin/bash (F3). And the
    two spellings of TouhouOS's own shell (F4, the lead's rule): the volume keeps nue's /ScarletDevilMansion/bin/gapsh as /bin/gapsh, which a build from
    before phase 1A reads, and the restart reads it back as /ScarletDevilMansion/bin/gapsh, with which nue's login works"""
    from case_etc import boot, say, read_kept, hv_image
    with hv_image("review-unify-bash") as img:
        with boot(img, name="t-review-bash1") as (g, vm):
            print("     " + say(g, "adduser -L -s /bin/bash kogasa"))
            print("     " + say(g, "adduser -L nue"))
            assert say(g, "grep ^kogasa: /etc/passwd").endswith(":/bin/bash")
            assert say(g, "grep ^nue: /etc/passwd").endswith(":/ScarletDevilMansion/bin/gapsh")      # the live file has the new spelling
            g.poweroff()
        img.check()
        kept = read_kept(img, "passwd")
        print("     kept on the volume:\n     " + lines(kept.decode()))
        assert b"kogasa:x:1004:1004:Kogasa:/HumanVillage/kogasa:/bin/bash\n" in kept, kept
        assert b"nue:x:1005:1005:Nue:/HumanVillage/nue:/bin/gapsh\n" in kept and b"root:x:0:0:Yukari Yakumo:/root:/bin/gapsh\n" in kept, kept
        assert b"/ScarletDevilMansion/" not in kept, f"every TouhouOS shell is kept in the old spelling: {kept!r}"
        with boot(img, name="t-review-bash2") as (g, vm):
            line = say(g, "grep ^kogasa: /etc/passwd")
            told = re.search(r"\[Keine\] [^\n]*of TouhouOS's shells as /bin/NAME[^\n]*", vm.text())
            print("     after the restart: " + line + ("\n     " + told.group(0).strip() if told else ""))
            nue = say(g, "grep ^nue: /etc/passwd")
            shell = say(g, "su nue -c 'echo $SHELL; readlink /proc/$$/exe'")
            root = say(g, "grep ^root: /etc/passwd")
            g.poweroff()
        assert line.endswith(":/bin/bash"), f"the shell kogasa chose was rewritten at boot: {line}"
        assert nue.endswith(":/ScarletDevilMansion/bin/gapsh") and root.endswith(":/ScarletDevilMansion/bin/gapsh"), (nue, root)
        assert shell.split() == ["/ScarletDevilMansion/bin/gapsh", "/ScarletDevilMansion/bin/gapsh"], shell
        assert told, "the restart names the shells it read in the old spelling"


# ---------------------------------------------------------------------------------------------------------------------------------------------------------------------
# F5 to F10: archives that are legal or merely odd, and what linuxroot and linuxroot -d make of them (one boot, one archive after the other)

def odd_archives():
    """name -> archive bytes for review_unify_odd_archives"""
    arcs = {}
    # F5: `linuxroot -d` removes a path the manifest lists by its name: when a directory above it has become a link meanwhile, the file at the link's target goes
    arcs["/d-parent.tar"] = tar_of(merged() + [member("usr/lib/review-d/", tarfile.DIRTYPE, mode=0o755),
                                                 member("usr/lib/review-d/precious", data=b"the distribution's\n")])
    # F6: etc/shadow.new as a directory: the account merge stops half way (passwd and group have the account, shadow has no line for it) and, while the
    #    distribution is installed, nobody's password can be changed and no resident added
    arcs["/shadow-dir.tar"] = tar_of(merged() + accounts() + [member("etc/shadow.new/", tarfile.DIRTYPE, mode=0o755),
                                                              member("etc/shadow.new/inside", data=b"would make the directory\n")])     # (added with the fix)
    # F7: a file named twice, the second time as a hard link to its own name (a legal tar entry): the unpacking stops, the file is lost
    arcs["/self-link.tar"] = tar_of(merged() + [member("usr/share/review-s/", tarfile.DIRTYPE, mode=0o755),
                                                  member("usr/share/review-s/twice", data=b"named twice\n"),
                                                  member("usr/share/review-s/twice", tarfile.LNKTYPE, link="usr/share/review-s/twice")])
    # F8: links at the top: media/ is "never written" by the plan, and /opt may lead into TouhouOS's own programs
    arcs["/top-links.tar"] = tar_of(merged() + [member("media", tarfile.SYMTYPE, link="usr/share/media"),
                                                  member("opt", tarfile.SYMTYPE, link="/ScarletDevilMansion")])
    # F9: an archive cut short at a member's header (an interrupted copy): the end-of-archive blocks are missing, and so is the C library
    full = tar_of(merged() + [member("usr/lib/review-t/", tarfile.DIRTYPE, mode=0o755),
                              member("usr/lib/review-t/first", data=b"first\n"),
                              member("usr/lib/review-t/libc.so.6", data=b"the C library\n" * 100),
                              member("usr/lib/review-t/last", data=b"last\n")])
    with tarfile.open(fileobj=io.BytesIO(full)) as tf:
        cut = {m.name: m.offset for m in tf.getmembers()}["usr/lib/review-t/libc.so.6"]
    arcs["/truncated.tar"] = full[:cut]
    # F10: a name longer than the kernel takes (a component over 255 bytes; linuxroot's own buffers take 4095): the whole unpacking stops at it, while a
    #      directory part that is too long only skips its member
    arcs["/long-name.tar"] = tar_of(merged() + [member("usr/share/review-l/", tarfile.DIRTYPE, mode=0o755),
                                                  member("usr/share/review-l/" + "n" * 300, data=b"a long name\n"),
                                                  member("usr/share/review-l/after", data=b"after\n")])
    # F9, compressed (added with the fix): the cut tar in a whole gzip stream, and the whole tar in a gzip stream without its trailer (CRC and length)
    arcs["/truncated.tar.gz"] = gzip.compress(full[:cut], mtime=0)
    arcs["/no-trailer.tar.gz"] = gzip.compress(full, mtime=0)[:-8]
    # F15 and F16 (added with the fix): a system account games (uid 5, no group of its own) that is added, and review0 whose primary group is gid 0, which
    #   the archive also calls root
    arcs["/accounts.tar"] = tar_of(merged() + [
        member("etc/passwd", data=b"root:x:0:0:root:/root:/bin/bash\ngames:x:5:5:games:/usr/games:/usr/sbin/nologin\n"
                                  b"review0:x:996:0:gid 0:/nonexistent:/usr/sbin/nologin\n"),
        member("etc/group", data=b"root:x:0:\n")])
    return arcs


@test
def review_unify_odd_archives():
    """archives: -d through a directory that became a link (F5); etc/shadow.new as a directory (F6); a file given twice, a hard link to itself (F7); links
    at the top, media and opt (F8); archives cut short between two members, plain and compressed, and one without its gzip trailer (F9); a name too long for
    the kernel (F10); the archive's path with a newline in it (F11); a resident who takes the name of a distribution's account keeps the shadow line the
    volume holds (F15); an account whose primary group is gid 0 (F16). What linuxroot and -d should do with each is in the assertion message"""
    from case_etc import boot, say, hv_image
    problems = []

    def install(g, name):
        out, rc = g.run(f"linuxroot /HumanVillage/{name} 2>&1", timeout=120)
        print(f"     linuxroot {name} (exit {rc}):\n     " + lines(out))
        return out, rc

    def remove(g):
        out, rc = g.run("linuxroot -d 2>&1", timeout=120)
        print(f"     linuxroot -d (exit {rc}):\n     " + lines(out))
        g.run("rm -f /var/lib/touhouos/linuxroot.manifest")
        return out, rc

    with hv_image("review-unify-odd", odd_archives()) as img:
        with boot(img, name="t-review-odd") as (g, vm):
            # F5
            install(g, "d-parent.tar")
            say(g, "mkdir -p /ScarletDevilMansion/review-victim; echo TouhouOS-own > /ScarletDevilMansion/review-victim/precious; "
                   "rm -r /usr/lib/review-d; ln -s /ScarletDevilMansion/review-victim /usr/lib/review-d")
            dout, drc = remove(g)
            out, rc = g.run("cat /ScarletDevilMansion/review-victim/precious 2>&1")
            if rc != 0:
                problems.append("F5: `linuxroot -d` removed /ScarletDevilMansion/review-victim/precious through /usr/lib/review-d, which had become a link to it")
            if "lead through a symbolic link now" not in dout:
                problems.append(f"F5: `linuxroot -d` does not say that it left the paths behind the link alone: {dout!r}")
            g.run("rm -rf /ScarletDevilMansion/review-victim /usr/lib/review-d")

            # F6
            out, rc = install(g, "shadow-dir.tar")
            pw, _ = g.run("grep ^review: /etc/passwd")
            sh, _ = g.run("grep ^review: /etc/shadow")
            if pw.strip() and not sh.strip():
                problems.append("F6: after the archive with etc/shadow.new/ review is in /etc/passwd but has no line in /etc/shadow (linuxroot exit %d)" % rc)
            if say(g, "ls -d /etc/shadow.new 2>&1 | grep -c 'No such'; true") != "1":
                problems.append("F6: /etc/shadow.new was made (by the member etc/shadow.new/inside or the directory itself)")
            out, rc = g.run("adduser -L youmu 2>&1")
            if rc != 0:
                problems.append("F6: while it is installed adduser fails: " + out.strip().splitlines()[-1])
            g.run("deluser youmu")
            remove(g)

            # F7
            out, rc = install(g, "self-link.tar")
            data, drc = g.run("cat /usr/share/review-s/twice 2>&1")
            if rc != 0 or data.strip() != "named twice":
                problems.append(f"F7: a file given twice (the second a hard link to itself): exit {rc}, the file: {data.strip()!r}")
            remove(g)

            # F8
            out, rc = install(g, "top-links.tar")
            for top in ("media", "opt"):
                t, trc = g.run(f"readlink /{top}")
                if trc == 0:
                    problems.append(f"F8: /{top} is now a link to {t.strip()}" + (" (the plan says media/ is never written)" if top == "media" else
                                                                                  " (TouhouOS's programs; phase 2 puts C:\\Program Files under /opt)"))
            remove(g)

            # F9
            out, rc = install(g, "truncated.tar")
            man, _ = g.run("tail -1 /var/lib/touhouos/linuxroot.manifest")
            if rc == 0:
                problems.append(f"F9: an archive cut short between two members (no end-of-archive blocks, no libc.so.6, no 'last') is installed with exit 0; "
                                f"the manifest ends {man.strip()!r}")
            remove(g)

            # F10
            out, rc = install(g, "long-name.tar")
            after, arc_ = g.run("cat /usr/share/review-l/after 2>&1")
            if arc_ != 0:
                problems.append(f"F10: one name of 300 bytes stops the unpacking (exit {rc}): " + (out.strip().splitlines() or [""])[-1][:160] +
                                "; the member after it is not there")
            elif rc != 0 or "longer than the system takes (255 bytes)" not in out:
                problems.append(f"F10: the long name is not skipped with a line (exit {rc})")
            remove(g)

            # F9, compressed: refused before anything is written
            for name in ("truncated.tar.gz", "no-trailer.tar.gz"):
                out, rc = install(g, name)
                there, _ = g.run("ls /var/lib/touhouos/linuxroot.manifest 2>&1")
                if rc == 0 or "nothing was written" not in out or "No such" not in there:
                    problems.append(f"F9: {name} (cut short) gives exit {rc}; the manifest: {there.strip()!r}")
                remove(g)

            # F11: a newline in the archive's path would add a line to the manifest
            out, rc = g.run("f=$(printf '/tmp/a\\nuser root 0\\n.tar'); cp /HumanVillage/d-parent.tar \"$f\"; linuxroot \"$f\" 2>&1; echo rc=$?; rm -f \"$f\"")
            print(f"     linuxroot with a newline in the archive's path:\n     " + lines(out))
            there, _ = g.run("ls /var/lib/touhouos/linuxroot.manifest 2>&1")
            if "rc=1" not in out or "has a newline in it" not in out or "No such" not in there:
                problems.append(f"F11: an archive whose path has a newline: {out.strip()!r}; the manifest: {there.strip()!r}")
            remove(g)

            # F16 and F15
            out, rc = install(g, "accounts.tar")
            if "user review0 (its group is root's, gid 0)" not in out or say(g, "grep -c ^review0: /etc/passwd; true") != "0":
                problems.append("F16: an account whose primary group is gid 0 is added (or not named as skipped)")
            if say(g, "grep -c ^games: /etc/passwd; true") != "1":
                problems.append("F15: the archive's games was not added (the test needs it)")
            out, rc = g.run("deluser --force games 2>&1; adduser -L games 2>&1", timeout=60)
            print("     " + lines(out))
            kept_pw = say(g, "grep ^games: /HumanVillage/.system/etc/passwd; true")
            kept_sh = say(g, "grep -c ^games: /HumanVillage/.system/etc/shadow; true")
            print(f"     kept on the volume: {kept_pw!r}, shadow lines of games: {kept_sh}")
            if not kept_pw.startswith("games:x:10") or kept_sh != "1":
                problems.append(f"F15: the resident games is kept as {kept_pw!r} with {kept_sh} shadow line(s) on the volume (a login after a restart needs one)")
            g.run("deluser games")
            remove(g)
            g.poweroff()
        img.check()
    report(problems)
