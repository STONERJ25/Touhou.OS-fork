"""Copy-on-write fork (docs/COW.md). The guest programs are user/test/cow_test.c and user/test/forkbench.c (/ScarletDevilMansion/lib/kernel-tests).
Run with `python tools/qemu-slot.py -- python tests/run_all.py cow_`.

cow_test's checks of what each side sees pass with the eager copy too (cow_off_gives_the_same_results runs them that way): they fail on a copy-on-write that shares too
much. What fails WITHOUT copy-on-write is the cost: a living child of a 32 MiB process takes a few hundred kB instead of 32 MiB (cow_fork_shares_pages), and a process
that holds 60% of the free memory can fork at all (cow_fork_under_memory_pressure)."""
import re

import test_shell
from harness import test, Qemu

PROMPT = test_shell.PROMPT
TESTS_DIR = "/ScarletDevilMansion/lib/kernel-tests"


def guest_program(vm, cmd, timeout=240):
    vm.send(f"{cmd}; echo __DO''NE__$?\n")
    m = vm.expect(r"__DONE__(\d+)\n", timeout=timeout)
    return vm.text(), int(m.group(1))


def kstats(vm):
    out, st = test_shell.run(vm, "cat /proc/kstats")
    assert st == 0, out
    return {m.group(1): int(m.group(2)) for m in re.finditer(r"^(\w+) (\d+)$", out, re.M)}


def run_cow_test(cmdline, name):
    with Qemu(cmdline=cmdline, mem="256M", name=name) as vm:
        vm.expect(PROMPT, timeout=90)
        before = kstats(vm)
        out, rc = guest_program(vm, f"{TESTS_DIR}/cow_test", timeout=300)
        tail = out.split("COW isolate_data", 1)[-1]
        assert rc == 0 and "COWTEST PASS" in tail and " FAIL" not in tail, out[-3000:]
        for check in ("isolate_bss", "isolate_heap", "isolate_stack", "isolate_mmap", "parent_writes_first", "chain", "many_children_one_page", "kernel_writes",
                      "threads_and_futex", "map_shared", "mprotect_munmap", "fork_exec_100", "leak_200_forks", "share_cost"):
            assert f"COW {check} ok" in out, (check, out[-3000:])
        vm.expect(PROMPT, timeout=30)
        after = kstats(vm)
        assert after["warnings"] == 0, after
        assert after["processes"] == before["processes"], (before, after)
        assert abs(after["free_pages"] - before["free_pages"]) < 300, (before["free_pages"], after["free_pages"])       # nothing leaked, nothing freed twice
        return int(re.search(r"COW share_kb=(-?\d+)", out).group(1))


@test
def cow_fork_shares_pages():
    """cow_test on the default kernel: every check passes, and a living child of a process with 32 MiB of touched memory costs less than 1 MiB of free memory."""
    share_kb = run_cow_test("text", "t-cow-on")
    assert 0 <= share_kb < 1024, share_kb


@test
def cow_off_gives_the_same_results():
    """cow=off: the same checks pass with the eager copy, and the same child costs the whole 32 MiB."""
    share_kb = run_cow_test("text cow=off", "t-cow-off")
    assert share_kb >= 32 * 1024, share_kb


@test
def cow_fork_under_memory_pressure():
    """A process with 60% of the free memory forks (impossible for an eager copy) and the child writes to every page: the copies run out of memory, the OOM killer ends one of the two, the system lives and the pages come back."""
    with Qemu(cmdline="text", mem="128M", name="t-cow-pressure") as vm:
        vm.expect(PROMPT, timeout=90)
        before = kstats(vm)
        out, rc = guest_program(vm, f"{TESTS_DIR}/cow_test pressure", timeout=300)
        assert "COW pressure forked" in out, out[-2000:]
        assert re.search(r"out of memory: killed 'cow_test' \(pid \d+\)", out), out[-2000:]
        assert "KERNEL PANIC" not in out, out[-2000:]
        vm.send("\n")
        vm.expect(PROMPT, timeout=60)
        test_shell.run(vm, "sleep 1")
        after = kstats(vm)
        assert after["oom_kills"] >= before["oom_kills"] + 1 and after["warnings"] == 0, (before, after)
        assert after["processes"] == before["processes"], (before, after)
        assert abs(after["free_pages"] - before["free_pages"]) < 600, (before["free_pages"], after["free_pages"])
        out, st = test_shell.run(vm, "echo alive")
        assert st == 0 and "alive" in out


def forkbench(cmdline, name):
    with Qemu(cmdline=cmdline, mem="512M", name=name) as vm:
        vm.expect(PROMPT, timeout=90)
        out, rc = guest_program(vm, f"{TESTS_DIR}/forkbench", timeout=600)
        assert rc == 0 and "FORKBENCH done" in out, out[-2000:]
        nums = {m.group(1): int(m.group(2)) for m in re.finditer(r"FORKBENCH (\w+)=(-?\d+)", out)}
        print(f"    forkbench [{cmdline}]: " + ", ".join(f"{k}={v}" for k, v in nums.items()))
        return nums


@test
def cow_forkbench_is_cheaper():
    """forkbench with and without cow=off (the numbers of docs/COW.md): the fork of a 64 MiB process is at least twice as fast and no fork fails."""
    off = forkbench("text cow=off", "t-cow-bench-off")
    on = forkbench("text", "t-cow-bench-on")
    assert on["fork_exec_bad"] == 0 and on["failed_64mib"] == 0, on
    assert on["child_cost_64mib_kb"] < 1024 <= off["child_cost_64mib_kb"], (on, off)
    assert on["fork_wait_64mib_us"] * 2 < off["fork_wait_64mib_us"], (on, off)


def run_linux_program(name, limit=300, cmdline="text", after_run=None):
    """A static glibc program (tests/linux/src/NAME.c) prints in the guest what it printed on a real Linux (tests/linux/golden/NAME.txt), and leaves nothing behind."""
    from case_linux import Inputs, build_inputs, compare_with_linux, fetch, run
    build_inputs()
    with Inputs() as srv, Qemu(cmdline=cmdline, mem="256M", name="t-" + name.replace("_", "-"), net="virtio-net-pci") as vm:
        vm.expect(PROMPT, timeout=300)
        fetch(vm, srv.port, name)
        run(vm, f"linux /tmp/{name}", timeout=limit)                                # once to warm up (slabs), then counted
        before = kstats(vm)
        out, rc = run(vm, f"linux /tmp/{name}", timeout=limit)
        after = kstats(vm)
        compare_with_linux(name, out, rc, ("[Eiki]",))                              # the kernel announces every SIGSEGV and every kill on the console, caught or not
        assert after["warnings"] == 0, after
        assert after["processes"] == before["processes"], (before, after)
        assert abs(after["free_pages"] - before["free_pages"]) < 300, (before["free_pages"], after["free_pages"])
        return after_run(vm, run) if after_run else None


@test
def cow_linux_mappings_after_fork():
    """cow_mem (Linux, glibc): MAP_SHARED|MAP_ANONYMOUS across fork in both directions and to a grandchild, mremap (move, shrink), mprotect (read-only, writable,
    PROT_NONE) and munmap of the middle on pages a fork shares, a raw futex wake across the fork (shared word: woken; private word: not): as on a real Linux"""
    run_linux_program("cow_mem")


@test
def cow_linux_fork_from_threads():
    """cow_threads (Linux, glibc): fork from a second thread while three others write beside 8 MiB of shared pages: one thread in the child, the held mutex stays
    locked, the child's copies and the parent's pages stay apart, the parent's threads keep running: as on a real Linux"""
    run_linux_program("cow_threads")


def vfork_bench(vm, run):
    out, rc = run(vm, "linux /tmp/cow_vfork bench", timeout=300)
    assert rc == 0, out
    return int(re.search(r"^fork_exec_wait_us=(\d+)", out, re.M).group(1)), int(re.search(r"^vfork_exec_wait_us=(\d+)", out, re.M).group(1))


@test
def cow_linux_vfork():
    """cow_vfork (Linux, glibc): vfork and clone(CLONE_VM|CLONE_VFORK) children run on the parent's memory (the parent sees their stores) and the parent sleeps
    until they exec, exit or are killed; a failed exec, a handler in the child, posix_spawn, vfork after fork, 200 in a row: as on a real Linux. Then the price:
    vfork+exec+wait in a process with 64 MiB of touched memory against fork+exec+wait."""
    fork_us, vfork_us = run_linux_program("cow_vfork", after_run=vfork_bench)
    print(f"  64 MiB process: fork+exec+wait {fork_us} us, vfork+exec+wait {vfork_us} us")
    assert vfork_us < fork_us, (fork_us, vfork_us)                                  # the exec of a 800 KiB static program is most of both; the clone of 64 MiB of page tables is the difference


@test
def cow_linux_vfork_off():
    """vfork=off: every vfork is a copy-on-write fork again; the program's lines about shared memory then differ from a real Linux, and nothing else does."""
    import difflib
    from case_linux import GOLDEN, Inputs, build_inputs, fetch, run
    build_inputs()
    with Inputs() as srv, Qemu(cmdline="text vfork=off", mem="256M", name="t-cow-vfork-off", net="virtio-net-pci") as vm:
        vm.expect(PROMPT, timeout=300)
        fetch(vm, srv.port, "cow_vfork")
        out, rc = run(vm, "linux /tmp/cow_vfork", timeout=300)
        got = [l for l in out.splitlines() if not l.startswith("[Eiki]")]
        want = (GOLDEN / "cow_vfork.txt").read_text(encoding="utf-8").splitlines()[:-1]
        changed = [l for l in difflib.unified_diff(want, got, lineterm="", n=0) if l.startswith("-") and not l.startswith("---")]
        assert rc == 0 and "done" in got, out[-2000:]
        assert "-exit: parent sees the child's store: 1" in changed and "-heap: parent sees the child's stores: 1" in changed, changed
        assert not [l for l in changed if ": status" in l and "vfork after fork" not in l], changed     # every child still ends the way it should
        assert kstats(vm)["warnings"] == 0
