"""Linux privileges (docs/UNIFIED_ROOT.md, "State: Linux privileges"): the credential calls of the Linux personality as a real Linux answers them, set-user-ID programs
of the distribution, and passwords both sides check.

  * linux_privileges_creds_match_linux: tests/linux/src/cred_probe.c, run as root, prints what Linux's credential calls do (saved ids, setreuid's rules, setfsuid,
    capget and capset, prctl's dumpable and no_new_privs, /proc/<pid> of a process that is not dumpable, and a set-user-ID-root copy of itself run by a user: AT_SECURE,
    what it keeps and what it loses); TouhouOS must print the stored output of a real Linux (tools/linux-oracle.py, run as root) line for line.
  * linux_privileges_su_sudo_passwd: the distribution's own su, sudo (with its own /etc/sudoers) and passwd, unpacked by linuxroot with their set-user-ID bits,
    run by a resident: su to root with root's password, sudo with the resident's password, passwd changing it; the hashes in the shared /etc/shadow are SHA-512
    crypt ($6$) whichever side wrote them, and TouhouOS's own pwcheck accepts the password the distribution's passwd set; sudo leaves the console as it found
    it (the Linux personality gives back the terminal settings a program set), so a passwd after it reads whole lines.
  * linux_privileges_set_id_by_personality: where set-id bits count (F12 of docs/reviews/2026-12-08-phase4.md): a native program's only on the root tmpfs (the
    initrd's), a Linux program's wherever it lives (the OUTSIDEWORLD volume too), as on Linux.

    python tools/qemu-slot.py --slots 3 -- python tests/run_all.py linux_privileges
"""
import re
import subprocess
import sys
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from harness import test, Qemu
import test_shell
from case_linux import Inputs, INPUTS, TRACE
from case_linux_dyn import root_run, fetch_root, ROOT_PROMPT, skip_reason, TOOLS, World
from case_linux_exec import golden_run

AUTH_ROOT = "linux-root-auth.tar.gz"
REIMU_PROMPT = r"reimu@gensokyo \S+ \$ "
ROOT_PW, REIMU_PW, REIMU_NEW = "Hakurei-Barrier-7", "Yin-Yang-Orb-42", "Fantasy-Seal-2026"


def build_auth_root():
    """build/linux-inputs/linux-root-auth.tar.gz (make-linux-root.py --auth, which runs as root in WSL: sudoers is root's to read), unless it is newer than the script."""
    tar = INPUTS / AUTH_ROOT
    script = TOOLS / "make-linux-root.py"
    if tar.exists() and tar.stat().st_mtime > script.stat().st_mtime:
        return tar
    r = subprocess.run([sys.executable, str(script), "--auth", "--gzip"], capture_output=True, text=True)
    assert r.returncode == 0 and tar.exists(), f"building the auth root failed:\n{r.stdout}\n{r.stderr}"
    return tar


def answer(vm, cmd, answers, prompt, timeout=60):
    """Types cmd, answers each (pattern, text) in turn as it appears, and waits for the shell's prompt again: the console text in between. An answer waits a
    moment after its prompt, as a person would: a program that turns echo off after printing the prompt does it with tcsetattr(TCSAFLUSH), which throws away
    what was typed before (Linux-PAM's misc_conv does), so an answer typed at once may be lost on any system."""
    start = len(vm.text())
    vm.send(cmd + "\n")
    for pat, text in answers:
        vm.expect(pat, timeout=timeout)
        time.sleep(1.0)
        vm.send(text + "\n")
    vm.expect(prompt, timeout=timeout)
    return vm.text()[start:].replace("\r", "")


@test
def linux_privileges_creds_match_linux():
    """The credential calls, a set-user-ID-root program and /proc of an undumpable process print what a real Linux prints (cred_probe, run as root)"""
    if skip_reason():
        print("SKIP:", skip_reason())
        return
    with World("t-linux-creds", ["cred_probe"], root=False) as w:            # a static program: no distribution needed
        golden_run(w, "cred_probe", "/tmp/cred_probe", timeout=240)


@test
def linux_privileges_su_sudo_passwd():
    """Ubuntu's su, sudo and passwd from the distribution's archive, run by a resident (reimu) on TouhouOS: linuxroot keeps their set-user-ID bits and makes the
    distribution write SHA-512 crypt hashes; TouhouOS's passwd writes $6$ for root and reimu; reimu, in the distribution's group sudo, gets root with su (root's
    password) and with sudo (her own, checked against the distribution's /etc/sudoers), changes her password with the distribution's passwd (a $6$ hash again),
    and TouhouOS's pwcheck accepts the new one. sudo puts the console back as it found it (stty -a), stty reads back the flags it set that the native terminal
    does not have, and passwd works again after su, a wrong su and sudo. A Linux cat of /proc/self/stat straight to the screen is one whole line each time (one
    text per open file)"""
    if skip_reason():
        print("SKIP:", skip_reason())
        return
    build_auth_root()
    with Inputs() as srv, Qemu(cmdline="text bootlog=off user=root" + TRACE, name="t-linux-sudo", net="virtio-net-pci", mem="1024M") as vm:
        vm.expect(ROOT_PROMPT, timeout=300)
        fetch_root(vm, srv.port, AUTH_ROOT)
        out, rc = root_run(vm, f"linuxroot /tmp/{AUTH_ROOT} 2>&1", timeout=600)
        print("     " + "\n     ".join(l for l in out.splitlines() if "set-id" in l or "SHA-512" in l or "accounts added" in l)[:600])
        assert rc == 0 and "writes SHA-512 crypt hashes ($6$)" in out, f"linuxroot: {rc} {out!r}"
        assert re.search(r"set-id files kept: [1-9]", out), out
        out, rc = root_run(vm, "ls -l /usr/bin/su /usr/bin/sudo /usr/bin/passwd /etc/sudoers | cut -c1-10; grep -c 'pam_unix.so obscure sha512' /etc/pam.d/common-password; "
                               "grep '^ENCRYPT_METHOD' /etc/login.defs")
        assert out == "-r--r-----\n-rwsr-xr-x\n-rwsr-xr-x\n-rwsr-xr-x\n1\nENCRYPT_METHOD SHA512\n", f"the set-user-ID programs and the hash settings: {out!r}"   # (ls sorts)
        # TouhouOS's passwd sets root's and reimu's passwords: SHA-512 crypt now
        for user, pw in (("root", ROOT_PW), ("reimu", REIMU_PW)):
            said = answer(vm, f"/ScarletDevilMansion/bin/passwd {user}", [("New password: ", pw), ("Retype new password: ", pw)], ROOT_PROMPT)
            assert f"password updated for {user}" in said, said
        out, rc = root_run(vm, r"grep -c -E '^(root|reimu):\$6\$[A-Za-z0-9./]{1,16}\$[A-Za-z0-9./]{86}:' /etc/shadow")
        assert out.strip() == "2", f"TouhouOS's passwd writes SHA-512 crypt: {out!r}"
        # reimu joins the distribution's group sudo (its /etc/sudoers: %sudo ALL=(ALL:ALL) ALL)
        out, rc = root_run(vm, r"sed -i 's/^sudo:x:\([0-9]*\):$/sudo:x:\1:reimu/' /etc/group; grep -c '^sudo:x:[0-9]*:reimu$' /etc/group; grep -c '^%sudo' /etc/sudoers")
        assert out == "1\n1\n", f"reimu in the group sudo of the distribution's sudoers: {out!r}"

        # as reimu: the distribution's passwd, then su and sudo with the new password, then passwd again
        vm.send("su reimu\n")
        vm.expect(REIMU_PROMPT, timeout=60)
        said = answer(vm, "/usr/bin/passwd", [("Current password: ", REIMU_PW), ("New password: ", REIMU_NEW), ("Retype new password: ", REIMU_NEW)], REIMU_PROMPT)
        print("     passwd: " + " | ".join(l for l in said.splitlines()[1:] if l.strip())[:200])
        assert "password updated successfully" in said, f"Ubuntu's passwd: {said!r}"
        out, rc = test_shell.run(vm, f"echo {REIMU_NEW} | /ScarletDevilMansion/sbin/pwcheck; echo new=$?; echo {REIMU_PW} | /ScarletDevilMansion/sbin/pwcheck; echo old=$?",
                                 timeout=120, prompt=REIMU_PROMPT)
        assert "new=0" in out and "old=1" in out, f"TouhouOS's pwcheck and the password the distribution's passwd set: {out!r}"
        said = answer(vm, "/usr/bin/su -c 'id -u; id -un' root", [("Password: ", ROOT_PW)], REIMU_PROMPT)
        print("     su: " + " | ".join(l for l in said.splitlines()[1:] if l.strip())[:200])
        assert "\n0\nroot\n" in said, f"Ubuntu's su with root's password: {said!r}"
        said = answer(vm, "/usr/bin/su -c 'id -u' root", [("Password: ", "not-the-password")], REIMU_PROMPT)
        assert "Authentication failure" in said and "\n0\n" not in said, f"su with a wrong password: {said!r}"
        said = answer(vm, "/usr/bin/sudo -k; /usr/bin/sudo id -u", [(r"\[sudo\] password for reimu: ", REIMU_NEW)], REIMU_PROMPT, timeout=90)   # (`sudo` alone is TouhouOS's eiki)
        print("     sudo: " + " | ".join(l for l in said.splitlines()[1:] if l.strip())[:200])
        assert re.search(r"\n0\n", said), f"Ubuntu's sudo with reimu's new password: {said!r}"
        # sudo put the console back as it found it: it does only when the settings it reads back are the ones it set (docs/UNIFIED_ROOT.md, "State: Linux
        # privileges"); until 2026-12-08 they were not, the console stayed raw, and a passwd after it could read a password in two pieces
        modes = "/usr/bin/stty -a | tr ' ;' '\\n\\n' | grep -x -e {} | sort | tr '\\n' ' '"
        out, rc = test_shell.run(vm, modes.format("icanon -e -icanon -e isig -e -isig -e echo -e -echo -e icrnl -e -icrnl"), timeout=60, prompt=REIMU_PROMPT)
        assert out.split() == ["echo", "icanon", "icrnl", "isig"], f"the console after Ubuntu's sudo: {out!r}"
        out, rc = test_shell.run(vm, "/usr/bin/stty -ixon -iexten; echo rc=$?; " + modes.format("ixon -e -ixon -e iexten -e -iexten") + "; /usr/bin/stty ixon iexten",
                                 timeout=60, prompt=REIMU_PROMPT)
        assert out.split() == ["rc=0", "-iexten", "-ixon"], f"stty reads back what it set (flags the native terminal does not have): {out!r}"
        out, rc = test_shell.run(vm, "for i in 1 2 3 4 5; do /usr/bin/cat /proc/self/stat; done", timeout=120, prompt=REIMU_PROMPT)
        lines = out.replace("\r", "").split("\n")[:-1]
        assert len(lines) == 5 and all(len(l.split()) == 52 for l in lines), f"a Linux cat of /proc/self/stat to the screen: {out!r}"
        said = answer(vm, "/usr/bin/passwd", [("Current password: ", REIMU_NEW), ("New password: ", REIMU_PW), ("Retype new password: ", REIMU_PW)], REIMU_PROMPT)
        print("     passwd after su, a wrong su and sudo: " + " | ".join(l for l in said.splitlines()[-3:] if l.strip())[:200])
        assert "password updated successfully" in said, f"Ubuntu's passwd after su, a wrong su and sudo: {said!r}"
        vm.send("exit\n")
        vm.expect(ROOT_PROMPT, timeout=60)
        out, rc = root_run(vm, r"grep -c -E '^reimu:\$6\$[A-Za-z0-9./]{1,16}\$[A-Za-z0-9./]{86}:' /etc/shadow")
        assert out.strip() == "1", f"the distribution's passwd wrote SHA-512 crypt: {out!r}"


LID_C = r'''#include <stdio.h>
#include <unistd.h>
int main(void) { printf("linux %d %d\n", (int)getuid(), (int)geteuid()); return 0; }
'''


@test
def linux_privileges_set_id_by_personality():
    """Where set-id bits count (F12 of docs/reviews/2026-12-08-phase4.md, decided in exec.c's set-id step): an OUTSIDEWORLD volume holds two programs, root's,
    mode 4755: TouhouOS's own kappabox (native) as /usr/bin/id and a static Linux program (gcc -static in WSL) as /usr/bin/lid, which prints its real and
    effective uid. Run by reimu, the native one runs with her ids (TouhouOS's set-id programs come from the initrd, unpacked into the root tmpfs: a native
    program's bits count there only), the Linux one as root (Linux's rule: the bits count unless no_new_privs or a nosuid mount). The same kappabox copied by
    root with mode 4755 runs as root from /mnt (the root tmpfs) and with reimu's ids from /tmp (a link to /BambooForest, a tmpfs of its own)."""
    if skip_reason():
        print("SKIP:", skip_reason())
        return
    from harness import BUILD
    from case_review_phase4 import crafted_disk, booted, BASE_TREE
    kb = BUILD / "user-stripped" / "bin" / "kappabox"
    kbw = "/mnt/" + str(kb)[0].lower() + "/" + str(kb)[3:].replace("\\", "/")
    tree = (BASE_TREE + f"cp '{kbw}' usr/bin/id; chmod 4755 usr/bin/id; S=$(mktemp -d); cat > $S/lid.c <<'EOF'\n{LID_C}EOF\n"
            "gcc -static -O1 -o usr/bin/lid $S/lid.c; rm -rf $S; chmod 4755 usr/bin/lid; ")
    img = crafted_disk("priv-setid", tree)
    with img:
        with booted(img, "t-priv-setid") as vm:
            out, rc = root_run(vm, "for d in /mnt /tmp; do cp /usr/bin/id $d/id; chmod 4755 $d/id; done; ls -l /usr/bin/id /usr/bin/lid /mnt/id /tmp/id; "
                                   "su reimu -c '/usr/bin/id -u; /usr/bin/lid; /mnt/id -u; /tmp/id -u'", timeout=120)
            print("     " + out.replace("\n", "\n     "))
            said = [l for l in out.split("\n") if l and not l.startswith("-")]          # (the ls -l lines)
            assert said[-4:] == ["1000", "linux 1000 0", "0", "1000"], \
                f"native on the volume: reimu's ids; Linux on the volume: root's effective id; native on the root tmpfs: root's; native in /tmp: reimu's: {out!r}"


@test
def linux_privileges_volume_groups_name_no_resident():
    """Group memberships the OUTSIDEWORLD volume gives (the lead, 2026-12-08, after F3 of docs/reviews/2026-12-08-phase4.md): its /etc/group says
    `sudo:x:27:reimu,daemon`, `disk:x:6:sakuya` and `adm:x:4:root,daemon,marisa`. With the distribution's set-user-ID sudo honoured, the first would hand reimu
    root through sudoers' %sudo (disk and adm give as much by other roads). After the start the volume's group lines keep their own members only (sudo: daemon;
    disk: none; adm: daemon), and `id reimu` shows neither group; root still puts a resident in a group of the distribution at run time (until the next start)."""
    if skip_reason():
        print("SKIP:", skip_reason())
        return
    from case_review_phase4 import crafted_disk, booted, BASE_TREE
    img = crafted_disk("priv-groups", BASE_TREE + "printf 'sudo:x:27:reimu,daemon\\ndisk:x:6:sakuya\\nadm:x:4:root,daemon,marisa\\n' >> etc/group; ")
    with img:
        with booted(img, "t-priv-groups") as vm:
            out, rc = root_run(vm, "grep -E '^(sudo|disk|adm):' /etc/group | sort | tr '\\n' ' '; echo; id reimu; id sakuya; "
                                   "sed -i 's/^sudo:x:27:daemon$/sudo:x:27:daemon,reimu/' /etc/group; id reimu", timeout=120)
            print("     " + out.replace("\n", "\n     "))
            lines = out.split("\n")
            assert lines[0].split() == ["adm:x:4:daemon", "disk:x:6:", "sudo:x:27:daemon"], f"the volume's groups after the merge: {out!r}"
            assert "(sudo)" not in lines[1] and "(adm)" not in lines[1] and "(disk)" not in lines[2], f"a resident in a group of the volume: {out!r}"
            assert "27(sudo)" in lines[3], f"root adds reimu to the distribution's group sudo at run time: {out!r}"
