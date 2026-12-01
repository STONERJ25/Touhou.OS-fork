"""The layout of the root after phase 1A of docs/UNIFIED_ROOT.md: TouhouOS's programs in /ScarletDevilMansion/bin and sbin, its own settings in /Hakurei/etc,
the conventional names free for a Linux distribution (merged /usr: /bin, /sbin, /lib and /lib64 are links into /usr, which holds only the two fallbacks
/usr/bin/sh and /usr/bin/env), /etc a real directory with the shared files, and the native PATH with TouhouOS's directories first.

Run with:  python tools/qemu-slot.py --slots 2 -- python tests/run_all.py layout
"""
import test_shell
from harness import test, Qemu

PATH = "/ScarletDevilMansion/bin:/ScarletDevilMansion/sbin:/usr/bin:/usr/sbin"
SHARED = ("group", "hostname", "hosts", "motd", "os-release", "passwd", "shadow")          # rule 4: in /etc, in the formats of Linux
OWN = ("network.conf", "profile", "sudoers", "timezone", "update.conf")                    # TouhouOS's own settings: /Hakurei/etc

# (command, the whole output it must print, its exit status)
CHECKS = [
    ("readlink /bin /sbin /lib /lib64", "usr/bin\nusr/sbin\nusr/lib\nusr/lib64", 0),
    ("ls -ld /usr /etc /usr/bin | cut -c1", "d\nd\nd", 0),                                  # real directories, no longer links into the thematic ones
    ("ls -1 /usr/bin", "env\nsh", 0),                                                          # the two fallbacks and nothing else
    ("ls -A /usr/sbin /usr/lib /usr/lib64 | grep -c -v -e '^$' -e ':$'; true", "0", 0),
    ("readlink /usr/bin/sh /usr/bin/env", "/ScarletDevilMansion/bin/gapsh\n/ScarletDevilMansion/bin/env", 0),
    ("echo $PATH", PATH, 0),
    ("which ls gapsh sudo init login", "/ScarletDevilMansion/bin/ls\n/ScarletDevilMansion/bin/gapsh\n/ScarletDevilMansion/bin/sudo\n"
                                       "/ScarletDevilMansion/sbin/init\n/ScarletDevilMansion/sbin/login", 0),
    ("readlink /ScarletDevilMansion/bin/ls /ScarletDevilMansion/bin/sh", "kappabox\ngapsh", 0),
    ("ls -1 /ScarletDevilMansion/sbin", "init\nlogin\npwcheck\nsshd", 0),
    ("ls -1 /etc | grep -c -x -e " + " -e ".join(SHARED), str(len(SHARED)), 0),
    ("ls -1 /etc | grep -c -x -e " + " -e ".join(OWN) + "; true", "0", 0),
    ("ls -1 /Hakurei/etc | grep -c -x -e " + " -e ".join(OWN), str(len(OWN)), 0),
    ("grep ^ID= /etc/os-release", "ID=touhouos", 0),
    ("grep -c :/ScarletDevilMansion/bin/gapsh$ /etc/passwd", "5", 0),
    ("dmesg | grep -o 'init: /ScarletDevilMansion/sbin/init'", "init: /ScarletDevilMansion/sbin/init", 0),
    # scripts that name a conventional interpreter run through the fallbacks; our own name TouhouOS's shell by its path
    ("printf '#!/bin/sh\\necho via-bin-sh $0\\n' > /tmp/l1; chmod +x /tmp/l1; /tmp/l1", "via-bin-sh /tmp/l1", 0),
    ("printf '#!/usr/bin/env gapsh\\necho via-env\\n' > /tmp/l2; chmod +x /tmp/l2; /tmp/l2", "via-env", 0),
    ("printf '#!/ScarletDevilMansion/bin/gapsh\\necho direct\\n' > /tmp/l3; chmod +x /tmp/l3; /tmp/l3", "direct", 0),
    ("head -1 /ScarletDevilMansion/bin/firstlook", "#!/ScarletDevilMansion/bin/gapsh", 0),
    # system() of the C library (awk's system), awk's own pipes, and the C library's PATH search when there is no PATH (env -i)
    ("awk 'BEGIN { system(\"echo via-system\") }'", "via-system", 0),
    ("awk 'BEGIN { \"echo via-pipe\" | getline x; print x }'", "via-pipe", 0),
    ("env -i uname -s", "Gensokyo", 0),
]


@test
def layout():
    """The root after phase 1A: merged-/usr links, /usr empty but for the fallbacks sh and env, /etc real with the shared files, TouhouOS's own settings in
    /Hakurei/etc, its programs in /ScarletDevilMansion/bin and sbin (init started from there), PATH, and #! scripts through /bin/sh and /usr/bin/env"""
    failures = []
    with Qemu(cmdline="text", name="t-layout") as vm:
        vm.expect(test_shell.PROMPT, timeout=90)
        for cmd, want, status in CHECKS:
            out, rc = test_shell.run(vm, cmd)
            got = out.replace("\r", "").strip()
            if got != want or rc != status:
                failures.append(f"{cmd}\n    expected ({status}) {want!r}\n    got      ({rc}) {got!r}")
    assert not failures, f"{len(failures)} layout check(s) failed:\n" + "\n".join(failures)
