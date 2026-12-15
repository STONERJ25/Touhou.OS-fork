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
