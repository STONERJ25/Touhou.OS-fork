"""The lead's follow-ups of 2026-12-15 that a real Linux decides (the project's internal briefs, items 4 and 5): static programs built and run by the oracle
(tools/linux-oracle.py, as root in WSL) print what Linux does; TouhouOS must print the same, line for line, run as root in the guest.

  * followups_linux_kill_permission (4): tests/linux/src/kill_perm.c: kill, tgkill and kill(-pgid) with signal 0 between pairs of credentials. kill(2)'s rule is
    the sender's real or effective uid against the target's real or saved uid (kernel/linux/signal.c, lnx_signal_permitted); the native rule it used before let a
    resident signal a process that had only taken her effective id and refused a set-user-ID program's saved owner.
  * followups_linux_setgroups_beyond_16 (5): tests/linux/src/groups_probe.c: setgroups of 17, 100, 1000 and 65536 groups (EINVAL beyond), the list sorted as
    Linux sorts it, /proc/self/status, fork and execve, a file of the 3000th group. The kernel took 16 before (kernel/linux/ids.c, kernel/sys/creds.c).

    python tools/qemu-slot.py --slots 3 -- python tests/run_all.py followups_linux_
"""
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from harness import test  # noqa: E402
from case_linux_dyn import skip_reason, World  # noqa: E402
from case_linux_exec import golden_run  # noqa: E402
from case_linux import compare_with_linux  # noqa: E402


@test
def followups_linux_kill_permission():
    """kill(2)'s permission for a Linux sender, against a real Linux (kill_perm, run as root: 19 pairs of real, effective and saved user ids)"""
    if skip_reason():
        print("SKIP:", skip_reason())
        return
    with World("t-fu-killperm", ["kill_perm"], root=False) as w:
        golden_run(w, "kill_perm", "/tmp/kill_perm", timeout=240)


@test
def followups_linux_setgroups_beyond_16():
    """setgroups and getgroups of the Linux personality up to NGROUPS_MAX (65536), against a real Linux (groups_probe, run as root)"""
    if skip_reason():
        print("SKIP:", skip_reason())
        return
    with World("t-fu-groups", ["groups_probe"], root=False) as w:
        golden_run(w, "groups_probe", "/tmp/groups_probe", timeout=240)


@test
def followups_linux_signal_frames_outside_the_user_half():
    """A handler that writes an address ring 3 cannot run into the rip of its context (the kernel half, USER_TOP itself, an address that is not canonical), and
    sigaction with a handler at such an address, against a real Linux (sigframe_probe): the return to it is a SIGSEGV the program can catch, SEGV_MAPERR with
    the address for the kernel half, SI_KERNEL with none for an address that is not canonical, the bad address as the rip of the handler's context; sigaction
    answers 0; without a SIGSEGV handler the child ends by signal 11. Before the fix (finding 13 of docs/reviews/2026-12-15-linux-abi.md and the open part of
    its findings 3 and 4) the kernel ended every such process at once, a SIGSEGV handler or not, and a handler at a bad address was killed before its frame."""
    if skip_reason():
        print("SKIP:", skip_reason())
        return
    with World("t-fu-sigframe", ["sigframe_probe"], root=False) as w:
        out, rc = w.run("/tmp/sigframe_probe", timeout=240)
    kernel = compare_with_linux("sigframe_probe", out, rc, ("[Eiki]",))       # (the kernel's lines share the console with the program's)
    said = lambda what: sum(what in line for line in kernel)
    assert said("would return into the Boundary from a signal handler") == 4 and said("would run its handler of signal 10 in the Boundary") == 8, \
        "the kernel should say what it did instead of each return:\n" + "\n".join(kernel)
