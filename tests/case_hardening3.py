"""Kernel hardening, third round (docs/HARDENING.md): descriptor references, allocation failures on purpose, per-user limits on threads and on the memory of pipes and sockets.
The guest programs live in user/test/ and are installed in /ScarletDevilMansion/lib/kernel-tests. Run with `python tools/qemu-slot.py --slots 3 -- python tests/run_all.py hardening3_`."""
import re

import test_shell
from harness import test, Qemu

PROMPT = test_shell.PROMPT
TESTS_DIR = "/ScarletDevilMansion/lib/kernel-tests"


def kerneltest(name, program, extra, ktargs="", mem="512M", timeout=240, done=None):
    """Boots with `kerneltest=PROGRAM`: init runs it as root and powers off with its exit status. Returns (status, serial text)."""
    cmdline = f"text kerneltest={program}" + (f" ktargs={ktargs}" if ktargs else "") + (" " + extra if extra else "")
    with Qemu(cmdline=cmdline, mem=mem, name=name) as vm:
        try:
            vm.expect(done or rf"{program.upper()} (PASS|FAIL)|INCIDENT: KERNEL PANIC", timeout=timeout)
        except RuntimeError:
            pass                                    # powered off before the last line reached the log: the status still tells
        rc = vm.wait_exit(60)
        return rc, vm.text()


# ------------------------------------------------------------------------------------------------ allocation failures on purpose

def check_allocfail(rc, text):
    assert "INCIDENT: KERNEL PANIC" not in text, "the kernel panicked:\n" + text[-4000:]
    tail = text.split("allocfail: allocation failures on purpose begin", 1)[-1]
    assert "[WARNING]" not in text, "the kernel warned:\n" + text[text.find("[WARNING]") - 400:][:3000]
    assert "ALLOCFAIL PASS" in tail and rc == 0, f"status {rc}:\n" + tail[-4000:]
    rates = re.findall(r"allocfail: rate 1/(\d+): (\d+) allocations of the workers, (\d+) failed on purpose", tail)
    assert rates and all(int(f) > 0 for _, _, f in rates), tail[-3000:]
    return rates


@test
def hardening3_allocfail():
    """failalloc: workers that run fork, execve, threads, pipes, AF_UNIX pairs, an AF_INET socket, files, mappings and a growing descriptor table while every Nth
    of their kernel allocations fails (N = 2, 3, 5, 7, 11, 17, 31, 67): every call works or says ENOMEM (EAGAIN, ENOBUFS, ENOSPC where its manual names them), no
    panic, no warning, and the files, vnodes, pipes, sockets, processes, threads, kernel stacks and free memory come back."""
    rc, text = kerneltest("t-h3-allocfail", "allocfail", "failalloc=every:7,uid:5000 oom=off heapdebug", timeout=600)
    check_allocfail(rc, text)


@test
def hardening3_allocfail_word():
    """The command line word alone (failalloc=every:3,after:20,count:400,uid:5000) arms the failures from the start; /proc/failalloc shows the rule and the counts, and
    only root may change it (the shell's user cannot switch it off). allocfail (run as root) writes its rules there."""
    with Qemu(cmdline="text failalloc=every:3,after:20,count:400,uid:5000", name="t-h3-failalloc-word") as vm:
        vm.expect(PROMPT, timeout=60)
        out, st = test_shell.run(vm, "cat /proc/failalloc; dmesg | grep failalloc")
        assert st == 0 and "state: on" in out and "every: 3" in out and "after: 20" in out and "count: 400" in out and "uid: 5000" in out, out
        assert "fails after the first 20 (400 times at most" in out and "the processes of user 5000" in out, out
        out, st = test_shell.run(vm, "echo off > /proc/failalloc; echo rc=$?; head -1 /proc/failalloc")
        assert "Permission denied" in out and "rc=1" in out and "state: on" in out, out


# ------------------------------------------------------------------------------------------------ per-user limits

# What Linux 6.18 printed for the same steps (tests/... oracle: a program run in a fresh user namespace, `unshare -U -r`, with RLIMIT_NPROC at 5; docs/HARDENING.md)
NPROC_LINUX = [
    "nproc: threads created besides the main one: 4, then Resource temporarily unavailable",
    "nproc: fork with 5 tasks alive: Resource temporarily unavailable",
    "nproc: after the threads are gone: 4 children forked, then Resource temporarily unavailable",
]


@test
def hardening3_limits():
    """RLIMIT_NPROC counts threads as Linux does (the same three lines as Linux for the same steps; root exempt), and the memory pipes and AF_UNIX sockets hold is
    limited per user (usermem=1024: pipes stop with ENFILE, stream pairs and unread datagrams with ENOBUFS; /proc/usermem shows it; it comes back; root exempt)."""
    rc, text = kerneltest("t-h3-limits", "limits3", "usermem=1024", mem="256M", timeout=180)
    assert "INCIDENT: KERNEL PANIC" not in text, text[-3000:]
    tail = text.split("limits3: per-user limits begin", 1)[-1]
    assert "LIMITS3 PASS" in tail and rc == 0, tail[-3500:]
    for line in NPROC_LINUX:
        assert line in tail, f"missing {line!r}:\n" + tail[-3000:]
    assert "[WARNING]" not in text, text[text.find("[WARNING]") - 300:][:2500]


# ------------------------------------------------------------------------------------------------ descriptor references

FDRACE_CALLS = ["lseek", "fstat", "readdir", "ftruncate", "ioctl", "mmap", "read", "write", "fcntl", "dup"]


@test
def hardening3_fd_race():
    """fdrace=100: every lookup of descriptor 100 waits until a sibling thread has closed it. Each system call that uses the File (lseek, fstat, readdir, ftruncate,
    ioctl, mmap, and the controls read, write, fcntl, dup) holds a reference across that close: the right answers, the File alive, no warning, no panic."""
    rc, text = kerneltest("t-h3-fdrace", "fdrace", "fdrace=100 heapdebug")
    assert "INCIDENT: KERNEL PANIC" not in text, text[-3000:]
    tail = text.split("fdrace: descriptor references begin", 1)[-1]
    assert "FDRACE PASS" in tail and rc == 0, tail[-3000:]
    closed = re.findall(r"fdrace: descriptor 100 was closed by another thread after \d+ ms; the caller's File is (\w+)", text)
    assert len(closed) == len(FDRACE_CALLS) and set(closed) == {"alive"}, f"{closed}\n" + tail[-3000:]
    assert not re.findall(r"looked up descriptor 100 \(borrowed\)", text), "a call looked the descriptor up without a reference:\n" + tail[-3000:]
    assert "[WARNING]" not in text, text[text.find("[WARNING]") - 300:][:2500]


@test
def hardening3_fd_race_control():
    """The control: with `fdrace=100,borrow` the kernel drops the reference for the window, as the calls did before the third round. Every one of the ten calls must
    then find its File freed (reported as a use-after-free warning, and refused with EBADF instead of used): the window does what it is meant to."""
    rc, text = kerneltest("t-h3-fdrace-ctl", "fdrace", "fdrace=100,borrow heapdebug", ktargs="expect:borrowed")
    assert "INCIDENT: KERNEL PANIC" not in text, text[-3000:]
    tail = text.split("fdrace: descriptor references begin", 1)[-1]
    assert "FDRACE PASS" in tail and rc == 0, tail[-3000:]
    freed = re.findall(r"fdrace: descriptor 100 was closed by another thread after \d+ ms; the caller's File is FREED", text)
    warned = re.findall(r"\[WARNING\].*fdrace: the File of descriptor 100 was freed while tid \d+ held it without a reference", text)
    assert len(freed) == len(FDRACE_CALLS) and len(warned) >= 1, f"{len(freed)} freed, {len(warned)} warnings\n" + tail[-3000:]
