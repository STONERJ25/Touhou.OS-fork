"""The uptime clock (kernel/drivers/timer.c, docs/POWER_AND_TIME.md "The system tick and the TSC"): since 2026-11-29 the uptime counts the TSC, watched
and refined by the ACPI PM timer, so a guest keeps time even when most of its ticks never arrive; "clock=ticks" keeps the old tick count.

  python tests/run_all.py clock_
"""
import os
import re
import time

import qemu
import test_shell
from harness import test, Qemu

PROMPT = test_shell.PROMPT


def clock(vm):
    out = test_shell.run(vm, "cat /proc/clock", timeout=60)[0]
    fields = dict(re.findall(r"^(\w+): (.*)$", out, re.M))
    fields["ns"] = int(fields["uptime_ns"])
    return fields, out


def timed_sleep(vm, seconds):
    a = time.time()
    test_shell.run(vm, f"sleep {seconds}", timeout=300)
    return time.time() - a


def guest_against_host(vm, host_seconds=15):
    """(guest seconds, host seconds) over a stretch of host time; each reading costs the same console round trip, so the two nearly cancel."""
    f0, _ = clock(vm)
    h0 = time.time()
    time.sleep(host_seconds)
    f1, out = clock(vm)
    h1 = time.time()
    return (f1["ns"] - f0["ns"]) / 1e9, h1 - h0, out


@test
def clock_counts_the_tsc_and_keeps_time_when_ticks_are_lost():
    """The uptime counts the TSC and the PM timer refines its rate; then Windows' throttling is switched ON for the QEMU process (on this PC it makes QEMU deliver
    about one tick in ten, as it did by accident on 2026-11-29): a guest `sleep 5` still takes five seconds and the guest's uptime keeps pace with the host's"""
    with Qemu(cmdline="text", name="t-clock") as vm:
        vm.expect(r"the uptime counts the TSC: \d+\.\d{3} MHz \((?:PIT|ACPI timer)\)", timeout=60)
        vm.expect(PROMPT, timeout=120)
        deadline = time.time() + 120
        while True:                                                 # the first segments of the watch: 1 s, then 2 s, ... of PM-timer time
            f, out = clock(vm)
            if int(re.match(r"(\d+)", f["watch_segments"]).group(1)) >= 2 or time.time() > deadline:
                break
            time.sleep(2)
        assert f["source"] == "tsc" and f["watch"].startswith("ACPI PM timer"), out
        assert int(re.match(r"(\d+)", f["watch_segments"]).group(1)) >= 2, out
        hz, boot = int(f["tsc_hz"]), int(f["tsc_boot_hz"].split()[0])
        assert abs(hz - boot) * 100 < boot, f"the refined rate is within 1 % of the boot measurement: {out}"
        took = timed_sleep(vm, 5)
        assert 4.5 < took < 8, f"sleep 5 took {took:.1f} s of host time"
        guest, host, out = guest_against_host(vm)
        assert abs(guest - host) < 0.05 * host + 0.5, f"guest {guest:.2f} s against host {host:.2f} s\n{out}"
        if os.name == "nt" and qemu.power_throttling(vm.proc.pid, True):
            try:
                time.sleep(2)
                took = timed_sleep(vm, 5)
                guest, host, out = guest_against_host(vm)
            finally:
                qemu.power_throttling(vm.proc.pid, False)
            print(f"  throttled: sleep 5 took {took:.1f} s; guest {guest:.2f} s against host {host:.2f} s; {re.search(r'ticks: .*', out).group(0)}")
            assert 4.5 < took < 9, f"sleep 5 took {took:.1f} s of host time while QEMU was throttled"
            assert abs(guest - host) < 0.05 * host + 0.5, f"throttled: guest {guest:.2f} s against host {host:.2f} s\n{out}"
            f, out = clock(vm)
            assert f["source"] == "tsc", f"the watch must not have given up on the TSC: {out}"


@test
def clock_ticks_word_keeps_the_tick_count():
    """clock=ticks: the uptime is the tick count as before 2026-11-29 (sleeping still works); /proc/clock says why"""
    with Qemu(cmdline="text clock=ticks", name="t-clock-ticks") as vm:
        vm.expect(r"the uptime counts the ticks \(clock=ticks\)", timeout=60)
        vm.expect(PROMPT, timeout=120)
        f, out = clock(vm)
        assert f["source"] == "ticks (clock=ticks)", out
        took = timed_sleep(vm, 1)
        assert took < 60, f"sleep 1 took {took:.1f} s"


@test
def clock_without_a_pit_counts_the_tsc():
    """No 8254 (QEMU pit=off): the rate comes from the ACPI timer, the local APIC timer is the tick, and the uptime still counts the TSC"""
    with Qemu(cmdline="text", name="t-clock-nopit", extra=["-machine", "q35,pit=off"]) as vm:
        vm.expect(r"the uptime counts the TSC: \d+\.\d{3} MHz \(ACPI timer\)", timeout=60)
        vm.expect(r"the local APIC timer is the system tick now", timeout=30)
        vm.expect(PROMPT, timeout=120)
        f, out = clock(vm)
        assert f["source"] == "tsc" and f["tick"] == "local APIC timer", out
        took = timed_sleep(vm, 3)
        assert 2.5 < took < 6, f"sleep 3 took {took:.1f} s of host time"
