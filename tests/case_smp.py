"""SMP phase A (docs/SMP.md): the other processors start through the trampoline and INIT-SIPI-SIPI, check themselves (MTRRs, PAT, TSC) and park; NMIs and
machine checks on a parked processor are logged and survived; smp=off, maxcpus=, a processor that never answers; power off and restart with parked
processors; the PCI capability listing of lspci -v/-vv (for phase E's MSI question).

The other groups run with parked processors too: TOUHOU_SMP=4 python tests/run_all.py selftest,utest,clock_,threads_,power_ (tools/qemu.py's smp=)."""
import re
import time

import test_shell
from harness import test, Qemu, scaled

ROW = re.compile(r"^(\d+)\s+(\d+)\s+(\w+)\s+(\S+)\s+(\S+)\s+(\S+)\s+(\S+)\s+(\S+)\s+(\S+)\s+(\S+)\s*$", re.M)


def cpus(vm):
    """/proc/cpus as a list of dicts (one per CPU row) and the whole text."""
    out, rc = test_shell.run(vm, "cat /proc/cpus")
    assert rc == 0, out
    rows = [dict(zip(("cpu", "apic", "state", "arrived", "tsc_offset", "tsc_window", "tsc_adjust", "mtrr", "nmi", "mce"), m.groups()))
            for m in ROW.finditer(out)]
    return rows, out


def arrived_ms(row):
    m = re.fullmatch(r"(\d+)\.(\d+)ms", row["arrived"])
    assert m, row
    return int(m.group(1)) + int(m.group(2)) / 1000


def check_parked(vm, n):
    """n processors: CPU 0 runs, the others parked with APIC ids 1..n-1, arrived in under 100 ms, TSC offset 0, MTRRs equal to CPU 0's."""
    rows, out = cpus(vm)
    assert len(rows) == n, out
    assert rows[0]["state"] == "running" and rows[0]["apic"] == "0", out
    for i, r in enumerate(rows[1:], 1):
        assert r["state"] == "parked" and r["apic"] == str(i), out
        assert arrived_ms(r) < 100, out
        assert r["tsc_offset"] == "0", out
        assert r["mtrr"] == "same" or r["mtrr"].startswith("copied("), out
    log = vm.text()
    for i in range(1, n):
        assert re.search(rf"smp: CPU {i} \(APIC {i}\) arrived [\d.]+ ms after its start-up IPI.* and parked after [\d.]+ ms: TSC 0 counts behind CPU 0 \(10000 rounds", log), log[-3000:]
    assert f"smp: {n - 1} of {n - 1} other processor{'s' if n > 2 else ''} parked in" in log, log[-3000:]
    return rows, out


@test
def smp_cores_start_and_park():
    """-smp 4: the three others arrive in under 100 ms, their TSCs agree with CPU 0's, their MTRRs are CPU 0's, they park; the shell still works"""
    with Qemu(cmdline="text", name="t-smp4", smp=4) as vm:
        vm.expect(test_shell.PROMPT, timeout=120)
        rows, out = check_parked(vm, 4)
        assert "others: 3 parked, 0 missing, 0 off" in out, out
        log = vm.text()
        assert "local APIC: 3 other processors sent to wait-for-SIPI (they are started and parked later in the boot" in log, log[-3000:]
        out, rc = test_shell.run(vm, "cat /proc/acpi /proc/hwinfo | grep -i processors")
        assert "processors:  4 (the boot processor runs the kernel, 3 parked" in out and "interrupts.processors: 4 in the MADT, 3 parked" in out, out
        out, rc = test_shell.run(vm, "echo smp-$((6*7))")
        assert "smp-42" in out


@test
def smp_two_processors():
    """-smp 2: one other processor, parked"""
    with Qemu(cmdline="text", name="t-smp2", smp=2) as vm:
        vm.expect(test_shell.PROMPT, timeout=120)
        check_parked(vm, 2)


@test
def smp_one_processor_says_so():
    """-smp 1: nothing to start, and the log says so; /proc/cpus lists CPU 0 alone"""
    with Qemu(cmdline="text", name="t-smp1", smp=1) as vm:
        vm.expect(test_shell.PROMPT, timeout=120)
        assert "smp: the MADT lists no processor besides the boot processor: there is nothing to start" in vm.text(), vm.text()[-3000:]
        rows, out = cpus(vm)
        assert len(rows) == 1 and rows[0]["state"] == "running", out


@test
def smp_off_keeps_the_old_way():
    """smp=off: the others stay in wait-for-SIPI with today's log line; /proc/cpus lists them as off"""
    with Qemu(cmdline="text smp=off", name="t-smp-off", smp=4) as vm:
        vm.expect(test_shell.PROMPT, timeout=120)
        log = vm.text()
        assert "local APIC: 3 other processors sent to wait-for-SIPI (only the boot processor is used; the spare puppets stay in their box)" in log, log[-3000:]
        assert "smp: off (smp=off on the command line): the 3 other processors stay in wait-for-SIPI" in log, log[-3000:]
        assert "arrived" not in log and "trampoline" not in log, log[-3000:]
        rows, out = cpus(vm)
        assert [r["state"] for r in rows] == ["running", "off", "off", "off"], out
    with Qemu(cmdline="text nosmp", name="t-nosmp", smp=2) as vm:
        vm.expect(test_shell.PROMPT, timeout=120)
        assert "the spare puppets stay in their box" in vm.text() and "arrived" not in vm.text()


@test
def smp_maxcpus_two():
    """maxcpus=2 starts one other processor; the rest stay off"""
    with Qemu(cmdline="text maxcpus=2", name="t-smp-max2", smp=4) as vm:
        vm.expect(test_shell.PROMPT, timeout=120)
        rows, out = cpus(vm)
        assert [r["state"] for r in rows] == ["running", "parked", "off", "off"], out
        assert "CPU 2: maxcpus" in out and "others: 1 parked, 0 missing, 2 off" in out, out
        assert "smp: 1 of 1 other processor parked in" in vm.text()


@test
def smp_missing_processor_is_left_out():
    """A processor the MADT would list but nobody answers for (smp.phantom=9 pretends): logged and left out after 100 ms, never a hang; the real one parks"""
    with Qemu(cmdline="text smp.phantom=9", name="t-smp-phantom", smp=2) as vm:
        vm.expect(test_shell.PROMPT, timeout=120)
        log = vm.text()
        assert re.search(r"smp: CPU 2 \(APIC 9\) did not arrive \(its trampoline never ran; two start-up IPIs sent\): left out, and sent an INIT again", log), log[-3000:]
        assert "smp: 1 of 2 other processors parked in" in log, log[-3000:]
        rows, out = cpus(vm)
        assert [r["state"] for r in rows] == ["running", "parked", "missing"] and rows[2]["apic"] == "9", out


@test
def smp_nmi_on_parked_processors():
    """An NMI to every processor (QMP inject-nmi): CPU 0 logs it as before, each parked one counts it, the watcher logs it, all park again and the system goes on"""
    with Qemu(cmdline="text", name="t-smp-nmi", smp=4) as vm:
        vm.expect(test_shell.PROMPT, timeout=120)
        vm.qmp("inject-nmi")
        for i in (1, 2, 3):
            vm.expect(rf"smp: CPU {i} \(APIC {i}\) took 1 NMI while parked \(the last at rip 0x[0-9a-f]+\); parked again", timeout=30)
        assert "NMI received" in vm.text()
        rows, out = cpus(vm)
        assert all(r["nmi"] == "1" and r["state"] == "parked" for r in rows[1:]), out
        vm.qmp("inject-nmi")
        vm.expect(r"smp: CPU 3 \(APIC 3\) took 1 NMI while parked", timeout=30)
        rows, out = cpus(vm)
        assert all(r["nmi"] == "2" for r in rows[1:]), out
        out, rc = test_shell.run(vm, "echo after-nmi-$((6*7))")
        assert "after-nmi-42" in out


@test
def smp_machine_check_on_parked_processor():
    """A machine check on a parked processor (HMP mce): logged with its bank, status and address, and the processor parks again instead of resetting the
    machine (with CR4.MCE clear, which is what a processor in wait-for-SIPI has, QEMU resets the whole machine)"""
    with Qemu(cmdline="text", name="t-smp-mce", smp=2) as vm:
        vm.expect(test_shell.PROMPT, timeout=120)
        vm.qmp("human-monitor-command", **{"command-line": "mce 1 1 0xb400000000000000 0x5 0x1234000 0x0"})     # VAL UC EN ADDRV; RIPV MCIP
        vm.expect(r"smp: CPU 1 \(APIC 1\) machine check while parked: bank 1 status 0xb400000000000000 address 0x1234000, MCG_STATUS 0x5 at rip 0x[0-9a-f]+; parked again",
                  timeout=30)
        time.sleep(1)
        assert vm.alive()
        rows, out = cpus(vm)
        assert rows[1]["mce"] == "1" and rows[1]["state"] == "parked", out
        vm.qmp("human-monitor-command", **{"command-line": "mce 1 1 0xb400000000000000 0x5 0x5678000 0x0"})     # a second one: MCIP was cleared
        vm.expect(r"machine check while parked: bank 1 status 0xb400000000000000 address 0x5678000", timeout=30)
        out, rc = test_shell.run(vm, "echo after-mce-$((6*7))")
        assert "after-mce-42" in out and vm.alive()


@test
def smp_selftest():
    """selftest at -smp 4: the processor list over made-up MADTs, the TSC verdict, the trampoline layout; then the real start, an NMI through the ICR to
    each parked processor and a processor that never answers"""
    with Qemu(cmdline="selftest", name="t-smp-selftest", smp=4) as vm:
        vm.expect(r"SELFTEST (PASS|FAIL)", timeout=120)
        text = vm.text()
        assert "SELFTEST PASS" in text, text[-2500:]
        for i in (1, 2, 3):
            assert re.search(rf"smp: CPU {i} \(APIC {i}\) parked, took the NMI in \d+ ms", text), text[-2500:]
        assert re.search(r"smp: APIC \d+ \(nobody\) was left out after \d+ ms: its trampoline never ran", text), text[-2500:]
        assert vm.wait_exit(10) == 0


@test
def smp_power_off_with_parked_processors():
    """poweroff with three parked processors: the machine goes off at once (nothing waits for them)"""
    with Qemu(cmdline="text", name="t-smp-poweroff", smp=4) as vm:
        vm.expect(test_shell.PROMPT, timeout=120)
        assert "3 of 3 other processors parked" in vm.text()
        t0 = time.time()
        vm.send("poweroff\n")
        assert vm.wait_exit(60) is not None, "the machine did not power off"
        assert time.time() - t0 < scaled(30)


@test
def smp_restart_starts_them_again():
    """reboot with three parked processors (QEMU allowed to reset): the reset takes all four, the firmware boots on the boot processor alone, and the next
    kernel starts and parks the three again"""
    with Qemu(cmdline="text", name="t-smp-restart", smp=4, no_reboot=False) as vm:
        vm.expect(r"smp: 3 of 3 other processors parked in", timeout=120)
        vm.expect(test_shell.PROMPT, timeout=120)
        vm.send("reboot\n")
        vm.expect(r"restart, way 1: ", timeout=60)
        vm.expect(r"kernel .* starting", timeout=120)                    # the second boot
        vm.expect(r"local APIC: 3 other processors sent to wait-for-SIPI", timeout=60)
        vm.expect(r"smp: 3 of 3 other processors parked in", timeout=120)
        vm.expect(test_shell.PROMPT, timeout=120)
        rows, out = cpus(vm)
        assert [r["state"] for r in rows] == ["running", "parked", "parked", "parked"], out
        vm.send("poweroff\n")
        assert vm.wait_exit(60) is not None


@test
def smp_lspci_capabilities():
    """lspci -v lists each function's capabilities from configuration space (MSI with its vector count and 64-bit and masking bits, MSI-X with its table
    size, PCI Express, power management); -vv adds the details (the MSI-X table's BAR and offset)"""
    with Qemu(cmdline="text", name="t-lspci-caps", net="e1000e", audio="hda") as vm:
        vm.expect(test_shell.PROMPT, timeout=120)
        out, rc = test_shell.run(vm, "lspci -v")
        assert rc == 0, out
        e1000e = out[out.index("8086:10d3"):]
        e1000e = e1000e[:e1000e.index("\n00:", 1)] if "\n00:" in e1000e else e1000e
        assert re.search(r"\tCapabilities: \[[0-9a-f]{2}\] MSI: Enable- Count=1/1 Maskable- 64bit\+", e1000e), out
        assert re.search(r"\tCapabilities: \[[0-9a-f]{2}\] MSI-X: Enable- Count=5 Masked-", e1000e), out
        assert re.search(r"\tCapabilities: \[[0-9a-f]{2}\] Express \(v\d\) Root Complex Integrated Endpoint", e1000e), out
        assert re.search(r"\tCapabilities: \[[0-9a-f]{2}\] Power Management version \d", e1000e), out
        assert "Vector table" not in out, out
        assert re.search(r"8086:2668 Audio device.*\n(    bar.*\n)*\tCapabilities: \[[0-9a-f]{2}\] MSI: ", out), out
        out, rc = test_shell.run(vm, "lspci -vv")
        assert re.search(r"\t\tVector table: BAR=\d offset=[0-9a-f]{8}  PBA: BAR=\d offset=[0-9a-f]{8}", out), out
        assert re.search(r"\t\tFlags: D1[+-] D2[+-] PME\(", out), out
        out, rc = test_shell.run(vm, "lspci")
        assert "Capabilities" not in out and "8086:10d3" in out, out
        out, rc = test_shell.run(vm, "hwreport | grep 8086:10d3", timeout=120)
        assert "msi=yes msix=yes pcie=yes link=2.5GT/s:x1" in out, out     # the report still reads the summary lines of /proc/pcicaps


# ---------------------------------------------------------------------------------------------- phase B: per-CPU data, GS, Giant, the checker

GSSPIN = "/ScarletDevilMansion/lib/kernel-tests/gsspin"


def kwarns(vm):
    out, rc = test_shell.run(vm, "cat /proc/kstats | grep -i warn")
    m = re.search(r"(\d+)", out)
    return int(m.group(1)) if m else -1


@test
def smp_b_nmi_in_user_mode_with_a_teb():
    """NMIs (QMP inject-nmi, to every CPU) while a program spins in ring 3 with a TEB behind gs: and makes system calls now and then: the NMI entry swaps
    the kernel's GS base in only when a user value is loaded and swaps the program's back, so the program reads its two words millions of times without
    a wrong one, CPU 0 logs the NMIs (in user mode, GS swapped), the parked processors count theirs, and nothing warns"""
    with Qemu(cmdline="text", name="t-smp-nmi-teb", smp=4) as vm:
        vm.expect(test_shell.PROMPT, timeout=120)
        before = kwarns(vm)
        vm.send(f"{GSSPIN} 8; echo gsspin-rc=$?\n")
        vm.expect(r"gsspin: spinning for 8 s", timeout=60)
        time.sleep(1)
        for _ in range(12):
            vm.qmp("inject-nmi")
            time.sleep(0.4)
        m = vm.expect(r"gsspin: (\d+) reads, (\d+) system calls, base intact\s+gsspin-rc=(\d+)", timeout=120)
        assert m.group(3) == "0" and int(m.group(1)) > 100000, m.group(0)
        vm.expect(test_shell.PROMPT, timeout=30)
        time.sleep(1.5)                                                 # the watcher reports every 500 ms
        log = vm.text()
        assert "FAILED" not in log, log[-3000:]
        assert re.search(r"NMI received on CPU 0 \(\d+ since the last report; the last at rip 0x[0-9a-f]+, in user mode: the program's GS base was swapped out and back in\)", log), log[-3000:]
        rows, out = cpus(vm)
        assert all(int(r["nmi"]) >= 1 and r["state"] == "parked" for r in rows[1:]), out
        assert kwarns(vm) == before, "a warning during the NMIs:\n" + log[-3000:]
        out, rc = test_shell.run(vm, f"{GSSPIN} 1")
        assert rc == 0 and "base intact" in out, out


@test
def smp_b_nmi_while_the_kernel_works():
    """NMIs while CPU 0 is busy in the kernel (a copy of 300 MB through pipes and /dev/zero: system calls all the time): the NMI path neither schedules nor
    logs nor takes a lock, so the copy finishes, CPU 0 logs the NMIs afterwards, and nothing warns"""
    with Qemu(cmdline="text", name="t-smp-nmi-kernel", smp=2) as vm:
        vm.expect(test_shell.PROMPT, timeout=120)
        before = kwarns(vm)
        vm.send("dd if=/dev/zero bs=65536 count=4800 | wc -c; echo dd-rc=$?\n")
        time.sleep(1)
        for _ in range(10):
            vm.qmp("inject-nmi")
            time.sleep(0.2)
        vm.expect(r"314572800\s+dd-rc=0", timeout=300)
        vm.expect(test_shell.PROMPT, timeout=30)
        time.sleep(1.5)
        assert re.search(r"NMI received on CPU 0 \(\d+ since the last report", vm.text()), vm.text()[-3000:]
        assert kwarns(vm) == before, vm.text()[-3000:]


@test
def smp_b_machine_check_on_cpu0():
    """A machine check on CPU 0 itself (HMP mce on CPU 0, RIPV set): cpu_init turned CR4.MCE on, so it is an exception that trap.c records (bank, status,
    address) and the watcher logs, and the machine goes on (with CR4.MCE clear QEMU resets the whole machine)"""
    with Qemu(cmdline="text", name="t-smp-mce0", smp=2) as vm:
        vm.expect(test_shell.PROMPT, timeout=120)
        vm.qmp("human-monitor-command", **{"command-line": "mce 0 1 0xb400000000000000 0x5 0x2468000 0x0"})
        vm.expect(r"machine check on CPU 0: bank 1 status 0xb400000000000000 address 0x2468000, MCG_STATUS 0x5 at rip 0x[0-9a-f]+; it went on", timeout=30)
        out, rc = test_shell.run(vm, "echo after-mce0-$((6*7))")
        assert "after-mce0-42" in out and vm.alive()


@test
def smp_b_crash_lockorder():
    """crash=lockorder takes two test spinlocks in the wrong order: the lock checker reports it (a WARNING with both names, ranks and places, counted in
    /proc/kstats), the kernel goes on to the shell, and /proc/lock_stat lists both locks and Giant"""
    with Qemu(cmdline="text crash=lockorder", name="t-smp-lockorder", smp=2) as vm:
        vm.expect(r"crash=lockorder: both released; the kernel goes on", timeout=120)
        vm.expect(test_shell.PROMPT, timeout=120)
        log = vm.text()
        assert re.search(r"WARNING\] \S*spinlock\.c:\d+: lock checker: lock order: test-a \(rank 70\) taken at 0x[0-9a-f]+ while test-b \(rank 80, taken at 0x[0-9a-f]+\) is held", log), log[-3000:]
        assert kwarns(vm) >= 1
        assert "held for" not in log, log[-3000:]                       # the report's own time is not counted against the lock it was written under
        out, rc = test_shell.run(vm, "cat /proc/lock_stat")
        assert rc == 0 and re.search(r"^giant\s+10\s+\d+\s+0\s+\d+", out, re.M) and "test-a" in out and "test-b" in out, out


@test
def smp_b_giant_and_locks():
    """Giant behind irq_save: /proc/lock_stat counts its acquisitions (many) and contentions (none: one CPU runs everything in phase B); a boot to the shell and a
    few programs leave no warning (Giant is never held on the way back to ring 3, no irq_restore without an irq_save, no spinlock into schedule())"""
    with Qemu(cmdline="text", name="t-smp-giant", smp=4) as vm:
        vm.expect(test_shell.PROMPT, timeout=120)
        out, rc = test_shell.run(vm, "cat /proc/lock_stat")
        m = re.search(r"^giant\s+10\s+(\d+)\s+(\d+)\s+(\d+)", out, re.M)
        assert rc == 0 and m and int(m.group(1)) > 1000 and m.group(2) == "0", out
        out, rc = test_shell.run(vm, "ls / | wc -l; cat /proc/cpus | wc -l; echo giant-$((6*7))")
        assert "giant-42" in out
        assert kwarns(vm) == 0, vm.text()[-3000:]


@test
def smp_b_selftest():
    """selftest at -smp 2: the spinlock part (tickets with a 16-bit wrap, the rank rule, Giant nested and its depth across schedule(): a task that sleeps at
    depth 2 comes back at 2, the sequence count) and the SMP part pass"""
    with Qemu(cmdline="selftest", name="t-smp-b-selftest", smp=2) as vm:
        vm.expect(r"SELFTEST (PASS|FAIL)", timeout=120)
        text = vm.text()
        assert "SELFTEST PASS" in text, text[-2500:]
        assert "spinlock: the sleeper came back at depth 2 (2 expected)" in text and "spinlock: ok" in text, text[-2500:]
        assert vm.wait_exit(10) == 0
