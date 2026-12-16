"""The independent review of the Linux system-call surface (review-linux-abi, 2026-12-15; docs/reviews/2026-12-15-linux-abi.md): memory safety first.

Each test runs one case of user/linuxtest/lnx_review.c (a freestanding Linux program in the image, /ScarletDevilMansion/share/linux-tests) that makes the calls of
one finding, and asserts what SHOULD happen: the case ends with "verdict: ok" and the serial log shows no panic, exception, lockup or kernel warning. A test marked
@xfail shows a finding that still stands, in a file another agent owns today; the others were fixed on the branch agent/review-linux-abi and pass. Findings in
races cannot be shown on demand: their tests run the race for a few seconds and fail only if the window is found (a panic, a warning, or the case's own count).
The fuzzer (user/linuxtest/lnx_fuzz.c) has its own test at the end, a short run; tools/linuxfuzz.py runs it at length.

    python tools/qemu-slot.py --slots 3 -- python tests/run_all.py review_linuxabi_
"""
import contextlib
import os
import re
import struct
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import test_shell
from harness import test, xfail, Qemu, BUILD, scaled

TESTS = "/ScarletDevilMansion/share/linux-tests"
PROG = f"{TESTS}/lnx_review"
# what a kernel in trouble writes to the serial console (kernel/panic.c, trap.c, the soft-lockup watchdog, warn.c, main.c)
KERNEL_FAULT = re.compile(r"KERNEL PANIC|a second incident|EXCEPTION \d+:|soft lockup:|\[WARNING\]|\[Alice\] no init")


def faults(vm):
    return [l for l in vm.text().splitlines() if KERNEL_FAULT.search(l)]


# the end of a command line's output, or the first sign of a kernel in trouble (so that a test of a finding that still stands ends in seconds, not at its time-out)
END_OR_FAULT = r"\n__BEGIN__\n(.*?)__END__(\d+)\n|KERNEL PANIC|a second incident|EXCEPTION \d+:|soft lockup:"


def run_cmd(vm, cmd, timeout):
    """test_shell.run, but a panic, an exception or a lockup on the serial console ends the wait at once with what the kernel said."""
    vm.send(f"echo __BE''GIN__; {cmd}; echo __EN''D__$?\n")
    try:
        m = vm.expect(END_OR_FAULT, timeout=timeout)
    except Exception as e:
        raise AssertionError(f"{cmd}: no answer ({e.__class__.__name__}); the kernel log says: {faults(vm)[:6] or vm.text()[-1500:]}") from None
    if m.group(2) is None:
        import time
        time.sleep(2)                                       # (the rest of the report)
        raise AssertionError(f"{cmd}: the kernel faulted: {faults(vm)[:8]}")
    vm.expect(test_shell.PROMPT, timeout=30)
    return m.group(1).replace("\r", ""), int(m.group(2))


@contextlib.contextmanager
def guest(name, cmdline="text", mem="512M"):
    """A guest at the shell's prompt (the user reimu); afterwards its serial log must show no kernel fault. LNXFUZZ_TRACE_INT=1 has QEMU log every interrupt
    and exception (-d int, build/NAME-qemu.log: gigabytes in minutes; for finding a triple fault's last exceptions)."""
    with Qemu(cmdline=cmdline, name=name, mem=mem, trace_int=bool(os.environ.get("LNXFUZZ_TRACE_INT"))) as vm:
        vm.expect(test_shell.PROMPT, timeout=scaled(300))
        yield vm
        bad = faults(vm)
        assert not bad, f"{name}: the kernel faulted: {bad[:6]}"


def case(vm, args, timeout=120):
    """Runs one case; a kernel that stops on the way is reported as such rather than as a time-out of the shell."""
    out, rc = run_cmd(vm, f"linux {PROG} {args}", timeout)     # (a file with no marker keeps the caller's personality: `linux` asks for Linux)
    assert "verdict: ok" in out and rc == 0, f"lnx_review {args}: status {rc}\n{out}"
    return out


@test
def review_linuxabi_01_clone_tls_outside_the_user_half():
    """Finding 1. clone(CLONE_THREAD|CLONE_SETTLS) with the TLS base 0x8000000000000000: SHOULD be refused with EPERM, as arch_prctl(ARCH_SET_FS) is. Before
    the fix the thread was made, and the first switch to it ran WRMSR(FS_BASE) with a non-canonical value: a #GP in ring 0, a panic any program could cause."""
    with guest("t-rla-tls") as vm:
        out = case(vm, "tls")
        assert "clone with a non-canonical TLS base: -1" in out, out


def kernel_string_addresses(needle):
    """The virtual addresses of a byte string in the kernel's loaded sections (build/kernel.elf, ELF64 little-endian: the section headers say where each
    section is loaded)."""
    data = (BUILD / "kernel.elf").read_bytes()
    shoff, = struct.unpack_from("<Q", data, 0x28)
    shentsize, shnum = struct.unpack_from("<HH", data, 0x3A)
    found = []
    for i in range(shnum):
        sh_name, sh_type, sh_flags, sh_addr, sh_offset, sh_size = struct.unpack_from("<IIQQQQ", data, shoff + i * shentsize)
        if sh_type != 1 or not (sh_flags & 2) or not sh_addr:      # SHT_PROGBITS, SHF_ALLOC
            continue
        sec = data[sh_offset:sh_offset + sh_size]
        at = sec.find(needle)
        while at >= 0:
            found.append(sh_addr + at)
            at = sec.find(needle, at + 1)
    return found


@test
def review_linuxabi_02_clone_child_settid_into_the_kernel():
    """Finding 2. clone(SIGCHLD|CLONE_CHILD_SETTID) with child_tid pointing into the kernel's own image (at the release string uname reports): SHOULD be
    ignored, as Linux ignores a child_tid it cannot write. Before the fix the child's id was stored there through the direct map, read-only data and text included
    (uvm_write has no user-half check): a 4-byte write anywhere in the kernel, with a value a program can steer."""
    addrs = kernel_string_addresses(b"6.1.0-gensokyo\x00")
    assert addrs, "the release string is not in build/kernel.elf"
    with guest("t-rla-settid") as vm:
        out = case(vm, "settid " + " ".join(hex(a) for a in addrs[:4]))
        releases = [l for l in out.splitlines() if l.startswith("release: ")]
        assert releases == ["release: 6.1.0-gensokyo"] * 2, f"uname's release changed:\n{out}"


@test
def review_linuxabi_03_04_return_to_a_non_canonical_rip():
    """Findings 3 and 4. An rt_sigreturn frame whose rip is 0x800000000000, and a `syscall` in the last two bytes of the user half (the next instruction is
    USER_TOP): SHOULD end the process with SIGSEGV. Before the fix both left the kernel to iretq to a non-canonical address: a #GP in ring 0, a panic. A
    non-canonical stack pointer at a syscall is checked too (the iretq takes it; the program then dies of its own fault)."""
    with guest("t-rla-rip") as vm:
        out = case(vm, "rip")
        assert "rt_sigreturn to a non-canonical rip: killed by signal 11" in out, out
        # QEMU's TCG raises the iretq's #GP only after the switch to ring 3, so a kernel without the check survives this here and the program dies of a user
        # fault; an Intel CPU checks the new rip before it leaves ring 0 (SDM vol. 2, IRET), and a #GP on isr_return's iretq is a panic. So the kernel must
        # have caught both before the iretq, and said so:
        caught = vm.text().count("would return into the Boundary")
        assert caught >= 2, f"the kernel did not stop the return itself ({caught} of 2):\n{out}"


@test
def review_linuxabi_05_epoll_sets_nested_without_limit():
    """Finding 5. Six hundred epoll sets, each added to the one above it while it is still empty, then a readable eventfd at the bottom: SHOULD stop at five
    sets in a chain (the depth epoll(7) allows), counting the sets above as well as below. Before the fix only the depth below was counted, every link was
    accepted, and the wake-up at the bottom recursed through item_wake six hundred levels deep: the kernel stack overflowed (a double fault, a panic)."""
    with guest("t-rla-epdepth") as vm:
        out = case(vm, "epolldepth")
        assert "the first refused link: 4" in out, out


@test
def review_linuxabi_06_epoll_loop_check_race():
    """Finding 6. Two threads keep adding epoll set A to B and B to A: SHOULD never make both links (a loop). Before the fix the loop check and the link were
    not one step (the lock was dropped before the item was allocated and linked), so both could pass; the next wake-up recursed for ever. A race: twelve seconds."""
    with guest("t-rla-epcycle") as vm:
        out = case(vm, "epollcycle 12", timeout=90)
        assert "loops of two epoll sets made: 0" in out and "both threads ran" in out, out


@test
def review_linuxabi_07_resident_pages_of_a_huge_reservation():
    """Finding 7. A 64 TiB PROT_NONE reservation (nothing behind it, no limit refuses it), then /proc/self/statm, stat, status and smaps and the native ps -l:
    SHOULD answer at once. Before the fix every page of every mapping was looked up one by one, with interrupts off: 2^34 page-table walks per read, a machine
    that stops (any user could do it to any reader, ps of root included)."""
    with guest("t-rla-bigmap") as vm:
        out = case(vm, "bigmap", timeout=120)
        assert "it answered quickly" in out, out


@test
@xfail(reason="finding 7b stands: kernel/sys/uvm.c is phase C's file today (uvm_clone, uvm_unmap and uvm_protect visit every page of a mapping)", strict=False)
def review_linuxabi_07b_fork_and_munmap_of_a_large_reservation():
    """Finding 7b (the same walk, in the address-space code). A 512 GiB PROT_NONE reservation, then fork and munmap: SHOULD take no time (nothing is behind
    it). uvm_clone, uvm_unmap and uvm_protect call vmm_translate or vmm_unmap once per page, 134 million times here (seconds each); with the 64 TiB of
    finding 7 a fork runs in the kernel for hours, and SIGKILL waits for it (the soft-lockup detector reports it every 20 s)."""
    with guest("t-rla-bigfork") as vm:
        case(vm, "bigfork", timeout=240)

@test
def review_linuxabi_08_cmdline_over_device_memory():
    """Finding 8. The framebuffer mapped (MAP_FIXED) over a page of the program's own arguments, then /proc/self/cmdline: SHOULD read up to the device page.
    Before the fix the reader followed the page tables to the framebuffer's physical address and read it through the direct map, which holds only RAM: a page
    fault in the kernel, a panic (reimu is in the shrine group and may open /dev/fb0)."""
    with guest("t-rla-cmdline") as vm:
        out = case(vm, f"cmdline", timeout=60)
        assert "cmdline read stops before the device page: 1" in out or "skipped: no framebuffer" in out, out


@test
def review_linuxabi_09_native_proc_names_of_ten_digits():
    """Finding 9. /proc/4294967297/maps from a Linux program: SHOULD be no such file. Before the fix the native /proc summed the digits into an int, which
    wrapped to 1: the directory of init, without the Linux view's owner checks (maps, status, the cwd and exe links of any process)."""
    with guest("t-rla-procname") as vm:
        out = case(vm, "procname")
        assert "open /proc/4294967297/maps: -2" in out, out


@test
def review_linuxabi_10_unix_names_that_fill_sun_path():
    """Finding 10. UNIX sockets bound to names of 108 bytes with no NUL (addrlen 110), then getsockname, recvfrom and accept: SHOULD report 111 bytes ending in
    the NUL, and write nothing past that. Before the fix every copy of a name was 108 bytes long and the NUL went one byte past the end of buffers on the kernel
    stack (getsockname, accept, recvmsg), and 111 bytes were copied out of a 110-byte structure."""
    with guest("t-rla-unixname") as vm:
        out = case(vm, "unixname")
        assert out.count("the byte after the path is the NUL: 1") == 3, out


@test
def review_linuxabi_11_timer_create_publishes_early():
    """Finding 11. One thread keeps making POSIX timers whose id cannot be stored (EFAULT), another arms the timer with the id just before its own: SHOULD never
    find the first thread's timer. Before the fix it was in the process's list before the id was stored, and freed again after; one armed meanwhile stayed on
    the armed list, freed, and the next tick followed it. A race: ten seconds."""
    with guest("t-rla-timer") as vm:
        out = case(vm, "timer 10", timeout=90)
        assert "timers of the other thread armed while being taken back: 0" in out and "both threads ran" in out, out


@test
def review_linuxabi_12_signalfd_read_by_a_native_program():
    """Finding 12. A signalfd handed to a native program (cat) that reads a signal from it: SHOULD give a record with nothing but the signal number and the code.
    Before the fix the native reader's siginfo was never filled in, and up to 36 bytes of kernel stack went out in the record."""
    with guest("t-rla-sigfd") as vm:
        out = case(vm, "sigfd", timeout=60)
        assert "ssi_signo: 10" in out and "the rest of the record is zero: 1" in out, out


@test
def review_linuxabi_13_signal_frame_fxsave_area():
    """Finding 13. A handler looks at bytes 464..511 of the FXSAVE area in its frame, which FXSAVE never writes: SHOULD be zero. linux_signal_frame copied a
    512-byte buffer on the kernel stack that nothing cleared, so those bytes were whatever the stack held. Fixed (follow-ups, 2026-12-15): the buffer is
    cleared before the FXSAVE."""
    with guest("t-rla-fxarea") as vm:
        out = case(vm, "fxarea")
        assert "are zero: 1" in out, out


@test
def review_linuxabi_14_17_process_lookups_and_directory_races():
    """Findings 14 to 17. kill, prlimit64, getpgid, pidfd_send_signal and opening /proc/PID/fd/0 aimed at children that another thread reaps at once, and two
    threads changing the working directory together: SHOULD never touch a freed process or directory. Before the fixes the lookup (process_by_pid) and the use
    were apart and a Process has no reference count; chdir read and replaced the old directory in two steps. Races: a few seconds each, with heapdebug, which
    makes a write to freed memory a warning."""
    with guest("t-rla-lookups", cmdline="text heapdebug") as vm:
        case(vm, "lookups 8", timeout=90)
        case(vm, "procfd 6", timeout=90)
        case(vm, "chdir 6", timeout=90)


@test
def review_linuxabi_22_shared_mapping_while_the_file_is_truncated():
    """Finding 22. One thread maps a 64-page tmpfs file MAP_SHARED, touches it and unmaps it, another truncates the file to nothing and back: SHOULD never map
    a page that is free. Before the fix do_mmap asked mmap_phys for each page (no reference) and took its reference afterwards, with the file system's lock
    given back in between: a truncation there freed the page first, and the mapping showed a free page. A race: eight seconds, with heapdebug."""
    with guest("t-rla-mmaptrunc", cmdline="text heapdebug") as vm:
        case(vm, "mmaptrunc 8", timeout=90)


@test
def review_linuxabi_19_shared_writable_mapping_of_a_read_only_file():
    """Finding 19 (not memory safety, but found on the way and fixed with the rest). /etc/passwd (root's, 0644, on the tmpfs root) opened read-only and mapped
    MAP_SHARED with PROT_WRITE, or mapped PROT_READ and then mprotect'ed to PROT_WRITE: SHOULD be EACCES (mmap(2), mprotect(2)); a write-only descriptor maps
    nothing. Before the fix both succeeded and the pages were the file's own: any user could rewrite root's files, set-uid programs included."""
    with guest("t-rla-sharedwrite") as vm:
        out = case(vm, "sharedwrite")
        assert "mmap MAP_SHARED, PROT_READ|PROT_WRITE: -13" in out and "mmap MAP_SHARED of a write-only descriptor: -13" in out, out



@test
def review_linuxabi_18_futex_timeout_too_long_to_count():
    """Finding 18 (a wrong result, not memory). FUTEX_WAIT with a relative timeout of 2^63-1 seconds while the word matches: SHOULD wait (here until an
    alarm interrupts it: EINTR). Before the fix the seconds times 1000 wrapped and the deadline was in the past: ETIMEDOUT at once."""
    with guest("t-rla-futex") as vm:
        out = case(vm, "futexwait")
        assert "FUTEX_WAIT with a timeout of 2^63-1 seconds: -4" in out, out


@test
def review_linuxabi_20_proc_vnodes_line_past_the_buffer():
    """Finding 20. Six hundred files (half of them open), then /proc/vnodes read sixty times, with heapdebug: SHOULD give text and nothing else. Before the
    fix a line that started less than its own length from the end of the 16 KiB buffer was written past it (the margin was 200 bytes, a line with four
    symbol names is longer, and snprintf's would-be length made `cap - n` wrap)."""
    with guest("t-rla-vnodes", cmdline="text heapdebug") as vm:
        case(vm, "vnodes", timeout=120)


@test
@xfail(reason="finding 21 stands: kernel/linux/mem.c is phase C's file today (lnx_mremap grows a mapping in place without rlimit_vm_check)", strict=False)
def review_linuxabi_21_mremap_past_rlimit_as():
    """Finding 21 (a limit, not memory safety). A page mapped under a 64 MiB RLIMIT_AS and mremap'ed to 1 GiB: SHOULD be ENOMEM, as mmap of 1 GiB is. The
    growth in place sets the mapping's end without asking the limit."""
    with guest("t-rla-mremap") as vm:
        out = case(vm, "mremaplimit")
        assert "mremap of the page to 1 GiB: -12" in out, out


@test
def review_linuxabi_26_socket_calls_while_the_descriptor_is_replaced():
    """Finding 26 (found by the fuzzer: seed 4 panicked in unix_send_msg on the heap's poison). One thread calls sendto, recvfrom, getsockname,
    getsockopt and setsockopt on descriptor 200 while another keeps putting a new socket there with dup2 (which drops the old one's last reference): SHOULD
    never touch a freed socket. Before the fix these calls borrowed the File (fd_get, no reference) for the whole call. A race: ten seconds, with heapdebug."""
    with guest("t-rla-sockclose", cmdline="text heapdebug") as vm:
        case(vm, "sockclose 10", timeout=90)


@test
def review_linuxabi_25_fuzzer_under_pagedebug():
    """Finding 25 (found by the fuzzer: seeds 3, 4 and 5 reset the guest with a triple fault, nothing printed, after one to four minutes, or a panic's own
    report faulted). The fuzzer, seed 1 for 20 s, under pagedebug (a freed page is filled with 0x6B at once, so page tables used after they were freed fail
    at once): the kernel SHOULD stay alive and quiet (the shell answers, no panic, exception or warning). Before the fix the last thread of a process
    (process_finalize) switched CR3 to the kernel's page tables and only then set Task.pml4: the timer's interrupt, which QEMU delivers right after a CR3
    write, preempted it in between, and schedule() switched it back in on the process's PML4, which it then freed and went on running on. QEMU's -d int
    showed a reserved-bit #PF in process_finalize with CR3 on the freed PML4, the #PF's delivery failing on the IDT, then #DF and the triple fault. Under
    pagedebug the old kernel reset within seconds in 6 runs of 6 (seed 1 three times, two of them traced; seeds 3 and 4; seed 5's warm-up run). The kernel objects are not
    compared here: that is review_linuxabi_fuzz's part (and finding 28's)."""
    with guest("t-rla-f25", cmdline="text heapdebug pagedebug", mem="2G") as vm:
        out, rc = run_cmd(vm, f"linux {FUZZ} seed=1 time=20 workers=3 threads=3", 220)
        assert "lnx_fuzz: done" in out and rc == 0, f"lnx_fuzz seed=1: status {rc}\n{out[-3000:]}"
        alive, _ = run_cmd(vm, "echo the shell still answers", 60)
        assert "the shell still answers" in alive, alive


@test
def review_linuxabi_25b_mmap_of_a_signalfd_and_sigkill():
    """Finding 25, the worker SIGKILL could not end (seed 5, seen with a report of every task that should die and stays: the holder of the address-space
    lock asleep in a signalfd's read, two siblings waiting for the lock). A child maps a signalfd and a pidfd MAP_PRIVATE while a second thread makes a
    mapping of its own; the parent sends SIGKILL after 1.5 s: both mappings SHOULD be refused with ENODEV, as on Linux, and the child SHOULD end. Before the
    fixes the signalfd was read page by page with the lock held (its read waits for a signal), the second thread waited for the lock without being
    interruptible, and SIGKILL woke only the first thread of the process (that one): the child never ended."""
    with guest("t-rla-fdmap") as vm:
        case(vm, "fdmap", timeout=60)


@test
@xfail(reason="finding 28 stands: a unix socket whose own descriptor waits in its receive queue is never freed (nothing collects such cycles)", strict=False)
def review_linuxabi_28_unix_socket_holding_its_own_descriptor():
    """Finding 28 (found by the fuzzer: files, pipes and unix sockets that never came back after seeds 3 and 4). Twenty socket pairs, each sends the second
    end's own descriptor to the second end (SCM_RIGHTS) and both ends are closed: the unix sockets and files counted in /proc/kstats SHOULD come back, as
    on Linux, whose garbage collector frees descriptors in flight that nothing outside the queues can reach. Here a message holds a reference to each file it
    carries until it is received or thrown away, and a socket that holds its own descriptor is never thrown away: it is kept for good, with everything in
    its queue (more sockets, pipes, files). Any user can do it, without limit."""
    with guest("t-rla-scmcycle") as vm:
        case(vm, "scmcycle", timeout=60)


FUZZ = f"{TESTS}/lnx_fuzz"


# the kernel objects that must all come back once the fuzzer's processes are gone (/proc/kstats, kernel/warn.c); files and vnodes in /tmp/lnxfuzz.* stay,
# so the tmpfs and vnode counts are not compared, and a TCP connection may sit in TIME_WAIT for a while, hence the wait
KSTATS_BACK = ("tasks", "processes", "user_threads", "kstacks", "files", "pipes", "unix_sockets", "inet_sockets", "ptys")


def task_names(vm):
    """The tasks /proc/tasks lists (kernel threads included), without their tick counts: "tid state name" lines."""
    out, _ = run_cmd(vm, "cat /proc/tasks", 60)
    return sorted(" ".join(l.split()[:3]) for l in out.splitlines() if l.strip())


def kstats(vm):
    out, _ = run_cmd(vm, "cat /proc/kstats", 60)
    return {k: int(v) for k, v in re.findall(r"^(\w+) (\d+)$", out, re.M)}


def user_pids(vm):
    """The process ids /proc/tasks lists for user threads ("pid=N tid=M"), the reader's own `cat` left out."""
    out, _ = run_cmd(vm, "cat /proc/tasks", 60)
    return sorted({int(m.group(2)) for m in re.finditer(r"^\s*\d+\s+\S+\s+(\S+).*?\bpid=(\d+)", out, re.M) if m.group(1) != "cat"})


def fuzz_run(seed, secs, workers=3, threads=3, name="t-rla-fuzz"):
    """One run of the fuzzer in a fresh guest (2 GiB; heapdebug: a write to freed kernel memory becomes a warning; pagedebug: a freed page is filled with
    0x6B, so a page table or a page used after it was freed fails at once, and a write to a free page becomes a warning; LNXFUZZ_CMDLINE replaces the
    command line), as the user reimu; then the shell must still answer, the kernel objects counted in /proc/kstats must come back to what they were before,
    and the serial log must show no panic, exception, lockup or warning. Returns the fuzzer's output."""
    import time
    with guest(f"{name}-{seed}", cmdline=os.environ.get("LNXFUZZ_CMDLINE", "text heapdebug pagedebug"), mem="2G") as vm:
        # a short run first: what the kernel makes once and keeps (a kernel thread started on first use, a directory) belongs to the baseline
        run_cmd(vm, f"linux {FUZZ} seed={seed + 100000} time=4 workers=2 threads=2", 200)
        before, tasks_before, pids_before = kstats(vm), task_names(vm), user_pids(vm)
        cmd = f"linux {FUZZ} seed={seed} time={secs} workers={workers} threads={threads}"
        out, rc = run_cmd(vm, cmd, secs + 180)
        assert "lnx_fuzz: done" in out and rc == 0, f"lnx_fuzz seed={seed}: status {rc}\n{out[-3000:]}"
        alive, rc2 = run_cmd(vm, "echo the shell still answers", 60)
        assert "the shell still answers" in alive, alive
        # The fuzzer's own leftovers are user processes, not the kernel's: a worker's descendant that left the worker's process group (setsid, setpgid), or
        # one that loops on a fault in its own handler, outlives the supervisor, which ends only its workers. Each is ended here with SIGKILL, so that what is
        # compared below is the kernel's own objects; a process SIGKILL cannot end stays, and the comparison fails with it.
        leftovers = [p for p in user_pids(vm) if p not in pids_before]
        if leftovers:
            print(f"lnx_fuzz seed={seed}: leftover processes ended with SIGKILL: {leftovers}")
            run_cmd(vm, "kill -9 " + " ".join(map(str, leftovers)), 60)
        deadline = time.time() + scaled(90)
        while True:
            after = kstats(vm)
            lost = {k: (before.get(k), after.get(k)) for k in KSTATS_BACK if after.get(k, 0) > before.get(k, 0)}     # (fewer is fine: the warm-up's TCP sockets end their TIME_WAIT)
            if not lost or time.time() > deadline:
                break
            time.sleep(3)
        if lost:
            tasks_after = task_names(vm)
            new = [t for t in tasks_after if t not in tasks_before]
            raise AssertionError(f"lnx_fuzz seed={seed}: kernel objects did not come back (before, after): {lost}; tasks that are new: {new}; "
                                 f"leftover processes ended with SIGKILL: {leftovers}")
        return out


@test
@xfail(reason="finding 28 stands: long runs of some seeds (3 at 300 s) leave UNIX sockets that hold their own descriptors, with the pipes and files queued "
              "behind them, and the kernel objects do not come back; finding 25 is fixed (2026-12-15, second round); the default half minute of seed 1 passes",
       strict=False)
def review_linuxabi_fuzz():
    """The fuzzer for half a minute (three workers of three threads, seed 1; LNXFUZZ_SEEDS=1,2,3, LNXFUZZ_TIME=SECONDS, LNXFUZZ_WORKERS and LNXFUZZ_THREADS
    run it longer or wider, one fresh guest per seed): SHOULD end with "lnx_fuzz: done" (no worker that SIGKILL cannot end, no call that wrote past its buffer or returned more than it was asked for),
    and the kernel SHOULD stay quiet and alive."""
    seeds = [int(x) for x in os.environ.get("LNXFUZZ_SEEDS", "1").split(",") if x.strip()]
    secs = int(os.environ.get("LNXFUZZ_TIME", "30"))
    workers, threads = int(os.environ.get("LNXFUZZ_WORKERS", "3")), int(os.environ.get("LNXFUZZ_THREADS", "3"))
    for seed in seeds:
        out = fuzz_run(seed, secs, workers, threads)
        print("\n".join(l for l in out.splitlines() if l.startswith("lnx_fuzz: ")))
