"""File locks (kernel/fs/filelock.c; docs/COMPAT.md, "File locks"; rule 5 of docs/UNIFIED_ROOT.md: one table for every kind of lock).

tests/linux/src/lock_probe.c (a static glibc program) walks the record locks of fcntl(2), the open file description locks and flock(2), and only facts the manual
pages promise; what a real Linux printed is stored in tests/linux/golden/lock_probe.txt (tools/linux-oracle.py) and compared line by line. Then a native program
(the kappabox `flock` command) and a Linux one meet in the same table, both ways, and /proc/locks lists what is held. Without WSL these tests print SKIP and pass.

    python tools/qemu-slot.py --slots 3 -- python tests/run_all.py linux_locks
"""
import re
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from harness import test, Qemu
import test_shell
from case_linux import Inputs, build_inputs, fetch, run, compare_with_linux, TRACE
from case_linux_dyn import skip_reason


@test
def linux_locks_match_linux():
    """lock_probe prints what a real Linux prints: F_GETLK reports the lock in the way and its owner, ranges split and merge, closing any descriptor of the file
    releases a process's record locks, F_SETLKW waits until the holder lets go and a signal ends it with EINTR, two processes that would wait for each other get
    EDEADLK, open file description locks belong to the open file (-1 for a pid), flock locks are shared by dup and fork and live apart from the record locks, and
    the errors are fcntl(2)'s"""
    if skip_reason():
        print("SKIP:", skip_reason())
        return
    build_inputs()
    with Inputs() as srv, Qemu(cmdline="text" + TRACE, name="t-linux-locks", net="virtio-net-pci") as vm:
        vm.expect(test_shell.PROMPT, timeout=300)
        fetch(vm, srv.port, "lock_probe")
        out, rc = run(vm, "linux /tmp/lock_probe", timeout=300)
        compare_with_linux("lock_probe", out, rc)


@test
def linux_locks_one_table_for_both():
    """A native program and a Linux program meet in one table of locks: the native `flock -F` holds an fcntl record lock that a Linux program's F_GETLK reports
    with the holder's pid and its F_SETLK cannot take, while the flock space stays free for it; the other way round a Linux program's record lock stops the native
    `flock -n -F`; two native `flock` commands take turns; and /proc/locks lists the locks held, with their kind, type and process"""
    if skip_reason():
        print("SKIP:", skip_reason())
        return
    build_inputs()
    with Inputs() as srv, Qemu(cmdline="text" + TRACE, name="t-linux-locks-both", net="virtio-net-pci") as vm:
        vm.expect(test_shell.PROMPT, timeout=300)
        fetch(vm, srv.port, "lock_probe")
        # native holds, Linux looks
        out, rc = run(vm, "touch /tmp/shared.lock; flock -F /tmp/shared.lock sleep 4 & holder=$!; sleep 1; linux /tmp/lock_probe try /tmp/shared.lock; "
                          "echo holder=$holder; cat /proc/locks; wait", timeout=60)
        holder = re.search(r"holder=(\d+)", out)
        assert holder and f"F_GETLK: a write lock of pid {holder.group(1)}\n" in out, f"a Linux F_GETLK sees the native lock and its owner: {out!r}"
        assert "F_SETLK: EAGAIN\n" in out and "flock: 0\n" in out, f"the record lock is taken, the flock space is free: {out!r}"
        assert re.search(rf"^1: POSIX +ADVISORY +WRITE {holder.group(1)} \S+ 0 EOF$", out, re.M), f"/proc/locks: {out!r}"
        # Linux holds, native looks
        out, rc = run(vm, "linux /tmp/lock_probe hold /tmp/shared.lock 4 & sleep 1; flock -n -F /tmp/shared.lock true; echo record=$?; "
                          "flock -n /tmp/shared.lock true; echo whole=$?; wait; flock -n -F /tmp/shared.lock true; echo after=$?", timeout=60)
        assert "hold: 0" in out and "record=1" in out and "whole=0" in out and "after=0" in out, f"the native flock meets the Linux lock: {out!r}"
        # two native commands take turns
        out, rc = run(vm, "flock /tmp/turns.lock sleep 3 & sleep 1; flock -n /tmp/turns.lock true; echo busy=$?; flock /tmp/turns.lock echo waited; wait; "
                          "cat /proc/locks | wc -l", timeout=60)
        assert "busy=1" in out and "waited" in out and out.strip().endswith("0"), f"two native flock commands: {out!r}"
