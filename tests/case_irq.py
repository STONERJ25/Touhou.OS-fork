"""SMP phase E (docs/SMP.md, "Interrupts: the I/O APIC and MSI"): the legacy lines through the I/O APIC with the 8259 PICs and LINT0 masked, MSI and
MSI-X for the PCI devices QEMU can show, the switches irq=poll, msi=off and ioapic=off, and /proc/interrupts.

/proc/interrupts (kernel/arch/x86_64/irq.c) has Linux's layout plus a vector column:
        CPU0
  0:    1234  IO-APIC    2-edge      0x50  timer
 81:      99  PCI-MSI-X  00:04.0-0   0x54  nvme0
and summary lines ("route: ioapic ...", "msi: on")."""
import re
import time

import test_shell
from harness import test, Qemu, scaled
from case_blockdev import Guest, nvme_ctrl, sata_disk, pattern_image, pattern_slice, check_reads, must, sha, q, MiB, PROMPT as ROOT_PROMPT
from case_usb import wait_count, KBD, MOUSE, KBD_UP, MOUSE_UP
from case_net import Guest as NetGuest, serve, _Server, _Http, BIG
import hashlib

ROW = re.compile(r"^\s*(\w+):((?:\s+\d+)+)\s+(XT-PIC|IO-APIC|PCI-MSI-X|PCI-MSI)\s+(\S+)\s+(0x[0-9a-f]+)\s+(\S+)\s*$", re.M)


def interrupts(vm, prompt=test_shell.PROMPT):
    """/proc/interrupts as a list of rows, dict(line, counts, total, ctl, src, vector, name), and the whole text."""
    out, rc = test_shell.run(vm, "cat /proc/interrupts", prompt=prompt)
    assert rc == 0, out
    rows = []
    for m in ROW.finditer(out):
        counts = [int(x) for x in m.group(2).split()]
        rows.append(dict(line=m.group(1), counts=counts, total=sum(counts), ctl=m.group(3), src=m.group(4), vector=int(m.group(5), 16), name=m.group(6)))
    return rows, out


def row(rows, name=None, line=None, ctl=None):
    for r in rows:
        if (name is None or r["name"] == name) and (line is None or r["line"] == str(line)) and (ctl is None or r["ctl"] == ctl):
            return r
    return None


def check_legacy_on_ioapic(vm, pit=True):
    """The legacy lines on the I/O APIC (the log line and /proc/interrupts), the shell answers over the serial port (IRQ4) and through the PS/2
    keyboard (IRQ1); with the PIT, its tick (IRQ0 -> GSI 2) arrives through the I/O APIC and keeps arriving."""
    log = vm.text()
    m = re.search(r"irq: the legacy lines go through the I/O APIC to CPU 0 \(APIC 0\): IRQ0->GSI (\d+) edge vector (0x[0-9a-f]+).*?, IRQ1->GSI 1 edge vector.*?, "
                  r"IRQ4->GSI 4 edge vector.*?, IRQ12->GSI 12 edge vector.*?; the 8259 PICs and LINT0 are masked", log)
    assert m, log[-4000:]
    assert m.group(1) == "2", m.group(0)                        # QEMU's override: IRQ0 -> GSI 2
    rows, out = interrupts(vm)
    assert "route: ioapic" in out, out
    assert not row(rows, ctl="XT-PIC"), out                     # nothing left on the PIC
    ser = row(rows, line=4, ctl="IO-APIC")
    assert ser and ser["src"] == "4-edge" and ser["total"] > 0, out          # the commands typed over the serial port so far
    t1 = row(rows, line=0, ctl="IO-APIC")
    assert t1 and t1["src"] == "2-edge", out
    if pit:
        assert t1["total"] > 100, out
        assert "the PIT ticks through it" in log, log[-3000:]
    else:
        assert t1["total"] == 0 and "LOC:" in out, out
    assert re.search(r"^PIC:\s+0\s", out, re.M), out            # no 8259 interrupt after the move
    assert re.search(r"^ERR:\s+0\s", out, re.M), out            # and no interrupt on a vector nobody owns
    kb = row(rows, line=1, ctl="IO-APIC")
    before = kb["total"] if kb else 0
    vm.type("echo kbd-$((6*7))\n")                              # through the PS/2 keyboard: IRQ1 on GSI 1
    vm.expect(r"\nkbd-42", timeout=60)
    vm.expect(test_shell.PROMPT, timeout=30)
    rows2, out2 = interrupts(vm)
    kb = row(rows2, line=1, ctl="IO-APIC")
    assert kb and kb["total"] >= before + 2 * len("echo kbd-$((6*7))"), out2     # a make and a break code per key (shifted keys more)
    if pit:
        t2 = row(rows2, line=0, ctl="IO-APIC")
        assert t2["total"] > t1["total"], (out, out2)
    return rows2, out2


@test
def irq_ioapic_legacy():
    """The PIT (GSI 2 through the override), the PS/2 keyboard and COM1 arrive through the I/O APIC, the PICs and LINT0 masked; sleeping works"""
    with Qemu(cmdline="text", name="t-irq-legacy") as vm:
        vm.expect(test_shell.PROMPT, timeout=120)
        check_legacy_on_ioapic(vm, pit=True)
        t0 = time.time()
        out, rc = test_shell.run(vm, "sleep 1; echo slept")
        assert rc == 0 and "slept" in out, out
        assert time.time() - t0 < scaled(20)
        out, rc = test_shell.run(vm, "cat /proc/hwinfo | grep interrupts.")
        assert "interrupts.controller: I/O APIC" in out, out
        print("    " + tick_share(vm, "I/O APIC"))


def tick_share(vm, route):
    """/proc/clock's ticks counted against ticks due, for the log of a test run: QEMU's TCG loses PIT ticks on a busy host (docs/SMP.md)."""
    out, rc = test_shell.run(vm, "cat /proc/clock | grep '^ticks:'")
    m = re.search(r"ticks: (\d+) counted, (\d+) due", out)
    assert m, out
    counted, due = int(m.group(1)), int(m.group(2))
    return f"PIT ticks through the {route}: {counted} of {due} due ({100 * counted // max(due, 1)} %)"


@test
def irq_ioapic_legacy_without_pit():
    """pit=off: the local APIC timer is the tick, the keyboard and COM1 still arrive through the I/O APIC"""
    with Qemu(cmdline="text", name="t-irq-nopit", extra=["-machine", "q35,pit=off"]) as vm:
        vm.expect(test_shell.PROMPT, timeout=120)
        assert "the local APIC timer is the system tick now" in vm.text(), vm.text()[-3000:]
        check_legacy_on_ioapic(vm, pit=False)


@test
def irq_interrupts_per_cpu():
    """-smp 2: /proc/interrupts has a column per CPU; every device interrupt goes to CPU 0 (phase E routes nothing to the others, also now that they run user processes by default)"""
    with Qemu(cmdline="text", name="t-irq-smp2", smp=2) as vm:
        vm.expect(test_shell.PROMPT, timeout=120)
        rows, out = interrupts(vm)
        assert re.search(r"^\s+CPU0\s+CPU1\s*$", out, re.M), out
        assert rows and all(len(r["counts"]) == 2 and r["counts"][1] == 0 for r in rows), out
        assert row(rows, line=0, ctl="IO-APIC")["counts"][0] > 100, out


@test
def irq_poll_keeps_the_old_way():
    """irq=poll: the legacy lines stay on the 8259 PIC through LINT0, no device gets MSI; ioapic=off keeps the PIC but allows MSI; msi=off the reverse"""
    with Qemu(cmdline="text irq=poll", name="t-irq-poll", extra=["-device", "nvme,drive=nv0,serial=irqpoll", "-drive", "if=none,id=nv0,format=raw,file=" + blank_image("irq-poll")]) as vm:
        vm.expect(test_shell.PROMPT, timeout=120)
        log = vm.text()
        assert "irq: irq=poll: the legacy lines stay on the 8259 PIC and every device is polled" in log, log[-3000:]
        assert "interrupts by MSI" not in log, log[-3000:]
        rows, out = interrupts(vm)
        assert "route: pic (irq=poll" in out and "msi: off (irq=poll)" in out, out
        assert not row(rows, ctl="IO-APIC") and not row(rows, ctl="PCI-MSI-X") and not row(rows, ctl="PCI-MSI"), out
        t = row(rows, line=0, ctl="XT-PIC")
        assert t and t["total"] > 100, out
        print("    " + tick_share(vm, "8259 PIC"))
        vm.type("echo pic-$((6*7))\n")
        vm.expect(r"\npic-42", timeout=60)
        vm.expect(test_shell.PROMPT, timeout=30)
        out, rc = test_shell.run(vm, "cat /proc/nvme")
        assert "polled" in out, out
    nvme = ["-device", "nvme,drive=nv0,serial=irqpoll", "-drive", "if=none,id=nv0,format=raw,file=" + blank_image("irq-poll")]
    with Qemu(cmdline="text ioapic=off", name="t-irq-noioapic", extra=nvme) as vm:
        vm.expect(test_shell.PROMPT, timeout=120)
        assert "irq: ioapic=off: the legacy lines stay on the 8259 PIC (MSI still used)" in vm.text(), vm.text()[-3000:]
        assert re.search(r"nvme0 interrupts by MSI-X", vm.text()), vm.text()[-3000:]
        rows, out = interrupts(vm)
        assert "route: pic (the legacy lines" in out and "msi: on" in out, out
        assert row(rows, line=0, ctl="XT-PIC")["total"] > 100 and row(rows, name="nvme0", ctl="PCI-MSI-X"), out
    with Qemu(cmdline="text msi=off", name="t-irq-nomsi", extra=nvme) as vm:
        vm.expect(test_shell.PROMPT, timeout=120)
        assert "irq: the legacy lines go through the I/O APIC" in vm.text() and "interrupts by MSI" not in vm.text(), vm.text()[-3000:]
        rows, out = interrupts(vm)
        assert "route: ioapic" in out and "msi: off (msi=off)" in out and not row(rows, ctl="PCI-MSI-X"), out
        out, rc = test_shell.run(vm, "cat /proc/nvme")
        assert "irq polled" in out, out


def blank_image(name, mib=16):
    """A zero-filled raw image under build/ (reused when it exists); its path for -drive."""
    from harness import BUILD
    p = BUILD / f"{name}.img"
    if not p.exists() or p.stat().st_size != mib << 20:
        with open(p, "wb") as f:
            f.truncate(mib << 20)
    return str(p).replace("\\", "/")


# ------------------------------------------------------------------------------------------------ NVMe (MSI-X)

NVME_IRQ = re.compile(r"irq (MSI-X|MSI) vector (0x[0-9a-f]+) interrupts (\d+) waits (\d+) woken (\d+) safetynet (\d+) reads4k (\d+) avg_us (\d+) max_us (\d+)")
NVME_POLL = re.compile(r"irq polled sleeps (\d+) reads4k (\d+) avg_us (\d+) max_us (\d+)")


def nvme_load(g, size):
    """Every read check of case_blockdev, 500 single 4 KiB reads, then two readers of the whole namespace at once (both must see the image)."""
    check_reads(g, "nvme0n1", size)
    g.ok("dd if=/dev/nvme0n1 of=/dev/null bs=4096 count=500 status=none")
    out = g.ok("sha256sum /dev/nvme0n1 > /tmp/h1 & sha256sum /dev/nvme0n1 > /tmp/h2 & wait; cat /tmp/h1 /tmp/h2", timeout=180)
    assert out.count(sha(pattern_slice(0, size))) == 2, out


@test
def irq_msi_nvme():
    """NVMe by MSI-X: the reads are right (also two readers at once), every wait ends by the interrupt and none by the safety net, a 4 KiB read takes
    well under a millisecond; nvme.irq=poll measured the same way for comparison"""
    size = 4 * MiB
    img = pattern_image("irq-nvme", 4)
    extra = nvme_ctrl("nvme-a", "IRQNVME1", [(img, 1)])
    res = {}
    for mode, cmdline in (("msix", ""), ("poll", "nvme.irq=poll")):
        with Guest(f"t-irq-nvme-{mode}", extra, cmdline=cmdline) as g:
            log = g.log()
            if mode == "msix":
                m = must(log, r"pci 00:\w\w\.\d 1b36:0010: nvme0 interrupts by MSI-X, vector (0x[0-9a-f]+) to CPU 0")
                vector = int(m.group(1), 16)
            else:
                assert "nvme0 interrupts by" not in log, log[-3000:]
            nvme_load(g, size)
            st = g.ok("cat /proc/nvme")
            if mode == "msix":
                m = must(st, NVME_IRQ)
                kind, vec, ints, waits, woken, net, n4k, avg, mx = m.groups()
                assert kind == "MSI-X" and int(vec, 16) == vector, st
                assert int(ints) > 500 and int(woken) > 100 and int(net) == 0, st
                res[mode] = dict(ints=int(ints), waits=int(waits), woken=int(woken), n4k=int(n4k), avg=int(avg), max=int(mx))
                rows, out = interrupts(g.vm, ROOT_PROMPT)
                r = row(rows, name="nvme0", ctl="PCI-MSI-X")
                assert r and r["vector"] == vector and r["total"] >= int(ints), out
            else:
                m = must(st, NVME_POLL)
                res[mode] = dict(sleeps=int(m.group(1)), n4k=int(m.group(2)), avg=int(m.group(3)), max=int(m.group(4)))
    print(f"    nvme 4 KiB reads: MSI-X avg {res['msix']['avg']} us (max {res['msix']['max']}, {res['msix']['n4k']} reads, {res['msix']['ints']} interrupts, "
          f"{res['msix']['woken']} waits ended by them); polled avg {res['poll']['avg']} us (max {res['poll']['max']}, {res['poll']['sleeps']} sleeps of 1 ms)")
    assert res["msix"]["avg"] < 1000, res


# ------------------------------------------------------------------------------------------------ xHCI (MSI-X)

def usb_rounds(vm):
    """usbd's rounds and naps so far (/proc/usbstat), read twice 3 s apart: the rounds per second at rest."""
    out, rc = test_shell.run(vm, "cat /proc/usbstat; sleep 3; cat /proc/usbstat", prompt=ROOT_PROMPT, timeout=60)
    assert rc == 0, out
    r = [int(x) for x in re.findall(r"^usbd_rounds: (\d+)", out, re.M)]
    n = [int(x) for x in re.findall(r"^usbd_naps: (\d+)", out, re.M)]
    i = re.findall(r"^usbd_interrupts: (\d)", out, re.M)
    assert len(r) == 2 and len(n) == 2 and i, out
    return (r[1] - r[0]) / 3.0, n[1] - n[0], i[0] == "1"


@test
def irq_msi_xhci():
    """xHCI by MSI-X: the USB keyboard types, a USB stick reads right (bulk transfers), the mouse binds; usbd naps between interrupts instead of
    waking every millisecond (its rounds per second at rest fall); xhci.irq=poll for comparison"""
    img = pattern_image("irq-stick", 4)
    devs = ["-device", "qemu-xhci,id=xhci"] + KBD + MOUSE + ["-drive", f"if=none,id=st0,format=raw,file={q(img)}", "-device", "usb-storage,drive=st0,bus=xhci.0"]
    want = sha(pattern_slice(0, 4 * MiB))
    res = {}
    for mode, cmdline in (("msix", ""), ("poll", "xhci.irq=poll")):
        with Qemu(cmdline=f"text user=root {cmdline}".strip(), name=f"t-irq-xhci-{mode}", extra=devs) as vm:
            vm.expect(ROOT_PROMPT, timeout=120)
            wait_count(vm, KBD_UP, 1, 60)
            wait_count(vm, MOUSE_UP, 1, 60)
            log = vm.text()
            if mode == "msix":
                m = re.search(r"pci 00:\w\w\.\d 1b36:000d: xhci0 interrupts by MSI-X, vector (0x[0-9a-f]+) to CPU 0", log)
                assert m, log[-4000:]
            else:
                assert "xhci0 interrupts by" not in log, log[-4000:]
            time.sleep(0.5)
            vm.type("echo usb-$((6*7))\n")
            vm.expect(r"\nusb-42", timeout=60)
            vm.expect(ROOT_PROMPT, timeout=30)
            out, rc = test_shell.run(vm, "grep usb-storage /proc/partitions", prompt=ROOT_PROMPT)
            dev = re.search(r"^(sd[a-z]+) 4194304 512", out, re.M)
            assert dev, out
            out, rc = test_shell.run(vm, f"sha256sum /dev/{dev.group(1)}", prompt=ROOT_PROMPT, timeout=120)
            assert want in out, out
            rate, naps, irq = usb_rounds(vm)
            res[mode] = rate
            if mode == "msix":
                assert irq and naps >= 10, (rate, naps)
                rows, text = interrupts(vm, ROOT_PROMPT)
                r = row(rows, name="xhci0", ctl="PCI-MSI-X")
                assert r and r["total"] > 20 and r["vector"] == int(m.group(1), 16), text
            else:
                assert not irq and naps == 0, (rate, naps)
    print(f"    usbd rounds per second at rest: MSI-X {res['msix']:.1f}, polled {res['poll']:.1f}")
    assert res["msix"] < 60 and res["msix"] * 5 < res["poll"], res


# ------------------------------------------------------------------------------------------------ network cards (MSI)

def yukari_rate(g):
    """Yukari's rounds per second at rest (/proc/net/yukari read twice, 3 s apart) and whether a card is still polled."""
    out = g.out("cat /proc/net/yukari; sleep 3; cat /proc/net/yukari", timeout=60)
    r = [int(x) for x in re.findall(r"^rounds (\d+)", out, re.M)]
    p = re.findall(r"^polled (\d)", out, re.M)
    assert len(r) == 2 and p, out
    return (r[1] - r[0]) / 3.0, p[-1] == "1", out


def ping_times(out):
    return [int(x) for x in re.findall(r"time=(\d+) ms", out)]


@test
def irq_msi_e1000e():
    """e1000e (QEMU's 82574L) by MSI: DHCP, ping, a 200 KB download with the right checksum, Yukari wakes about a hundred times a second at rest instead of
    a thousand; e1000.irq=poll and QEMU's e1000 (82540EM, no MSI capability: /proc/pcicaps) stay polled"""
    srv, port = serve(_Server, _Http)
    try:
        res = {}
        for mode, net, cmdline in (("msi", "e1000e", ""), ("poll", "e1000e", "e1000.irq=poll"), ("e1000", "e1000", "")):
            with NetGuest(f"t-irq-net-{mode}", net=net, cmdline=cmdline) as g:
                log = g.vm.text()
                got = re.search(r"pci 00:\w\w\.\d 8086:\w+: e1000:eth0 interrupts by MSI, vector (0x[0-9a-f]+) to CPU 0", log)
                assert bool(got) == (mode == "msi"), log[-4000:]
                out, rc = g.run("ping -c 5 10.0.2.2")
                assert rc == 0 and "5 packets transmitted, 5 received" in out, out
                times = ping_times(out)
                out, rc = g.run(f"fetch -q -O /tmp/big http://10.0.2.2:{port}/big; md5sum /tmp/big", timeout=300)
                assert hashlib.md5(BIG).hexdigest() in out, out
                rate, polled, text = yukari_rate(g)
                res[mode] = (rate, times)
                assert polled == (mode != "msi"), text
                if mode == "msi":
                    assert re.search(r"^eth0 e1000e interrupts$", text, re.M), text
                    rows, itext = interrupts(g.vm)
                    r = row(rows, name="e1000:eth0", ctl="PCI-MSI")
                    assert r and r["total"] > 50 and r["vector"] == int(got.group(1), 16), itext
                if mode == "e1000":
                    out, rc = g.run("grep 8086:100e /proc/pcicaps")
                    assert "msi=no msix=no" in out, out
    finally:
        srv.shutdown()
    print(f"    Yukari rounds per second at rest: e1000e MSI {res['msi'][0]:.0f}, e1000e polled {res['poll'][0]:.0f}, e1000 (no MSI) {res['e1000'][0]:.0f}; "
          f"ping times (ms) MSI {res['msi'][1]}, polled {res['poll'][1]}")
    assert res["msi"][0] < 150 and res["poll"][0] > 3 * res["msi"][0], res


# ------------------------------------------------------------------------------------------------ AHCI (MSI)

AHCI_IRQ = re.compile(r"irq MSI vector (0x[0-9a-f]+) interrupts (\d+) waits (\d+) woken (\d+)")


@test
def irq_msi_ahci():
    """AHCI (QEMU's ICH9) by MSI: the boot disk and a second SATA disk read right (also two readers at once), the waits end by the interrupt;
    ahci.irq=poll for comparison"""
    size = 4 * MiB
    img = pattern_image("irq-sata", 4)
    extra = sata_disk("d0", img, "ide.1", model="IRQ-SATA")
    for mode, cmdline in (("msi", ""), ("poll", "ahci.irq=poll")):
        with Guest(f"t-irq-ahci-{mode}", extra, cmdline=cmdline) as g:
            log = g.log()
            m = re.search(r"pci 00:1f\.2 8086:2922: ahci0 interrupts by MSI, vector (0x[0-9a-f]+) to CPU 0", log)
            assert bool(m) == (mode == "msi"), log[-4000:]
            parts = g.partitions()
            dev = [n for n, r in parts.items() if r["model"] == "IRQ-SATA" and r["parent"] == "-"]
            assert len(dev) == 1, parts
            check_reads(g, dev[0], size)
            out = g.ok(f"sha256sum /dev/{dev[0]} > /tmp/h1 & sha256sum /dev/{dev[0]} > /tmp/h2 & wait; cat /tmp/h1 /tmp/h2", timeout=180)
            assert out.count(sha(pattern_slice(0, size))) == 2, out
            st = g.ok("cat /proc/ahci")
            if mode == "msi":
                a = must(st, AHCI_IRQ)
                assert int(a.group(1), 16) == int(m.group(1), 16) and int(a.group(2)) > 100 and int(a.group(4)) > 10, st
                rows, text = interrupts(g.vm, ROOT_PROMPT)
                r = row(rows, name="ahci0", ctl="PCI-MSI")
                assert r and r["total"] >= int(a.group(2)), text
            else:
                assert "  irq polled" in st, st


# ------------------------------------------------------------------------------------------------ virtio (MSI-X, modern transport)

@test
def irq_msi_virtio():
    """virtio-blk and virtio-net on the modern transport by MSI-X: the disk reads right (also two readers at once) with its waits ended by the interrupt,
    the card gets a lease, answers ping and downloads 200 KB right while Yukari rounds about a hundred times a second; virtio-blk.irq=poll and the legacy
    virtio-net (QEMU's default) stay polled"""
    size = 4 * MiB
    img = pattern_image("irq-virtio", 4)
    disk = ["-drive", f"if=none,id=vd0,format=raw,file={q(img)}", "-device", "virtio-blk-pci,drive=vd0,disable-legacy=on"]
    srv, port = serve(_Server, _Http)
    try:
        for mode, cmdline, net in (("msix", "", "virtio-net-pci,disable-legacy=on"), ("poll", "virtio-blk.irq=poll", "virtio-net-pci")):
            with Qemu(cmdline=f"text user=root {cmdline}".strip(), name=f"t-irq-virtio-{mode}", net=net, extra=disk) as vm:
                vm.expect(ROOT_PROMPT, timeout=120)
                deadline = time.time() + scaled(120)
                while not re.search(r"\[Yukari\] eth0: lease 10\.0\.2\.15", vm.text()) and time.time() < deadline:
                    time.sleep(0.2)
                log = vm.text()
                blk = re.search(r"virtio-blk 00:\w\w\.\d: modern transport, queue \d+, flush, (completions by MSI-X|polled)", log)
                assert blk and blk.group(1) == ("completions by MSI-X" if mode == "msix" else "polled"), log[-4000:]
                vnet = re.search(r"pci 00:\w\w\.\d 1af4:1041: virtio-net interrupts by MSI-X, vector (0x[0-9a-f]+)", log)
                assert bool(vnet) == (mode == "msix"), log[-4000:]
                run = lambda cmd, timeout=120: test_shell.run(vm, cmd, timeout=timeout, prompt=ROOT_PROMPT)
                out, rc = run("sha256sum /dev/vda > /tmp/h1 & sha256sum /dev/vda > /tmp/h2 & wait; cat /tmp/h1 /tmp/h2; dd if=/dev/vda bs=512 skip=3 count=5 status=none | sha256sum")
                assert out.count(sha(pattern_slice(0, size))) == 2 and sha(pattern_slice(1536, 2560)) in out, out
                out, rc = run("ping -c 3 10.0.2.2")
                assert rc == 0 and "3 packets transmitted, 3 received" in out, out
                out, rc = run(f"fetch -q -O /tmp/big http://10.0.2.2:{port}/big; md5sum /tmp/big", timeout=300)
                assert hashlib.md5(BIG).hexdigest() in out, out
                out, rc = run("cat /proc/net/yukari; sleep 3; cat /proc/net/yukari", timeout=60)
                r = [int(x) for x in re.findall(r"^rounds (\d+)", out, re.M)]
                rate = (r[1] - r[0]) / 3.0
                rows, text = interrupts(vm, ROOT_PROMPT)
                if mode == "msix":
                    assert re.search(r"^eth0 virtio-net interrupts$", out, re.M) and rate < 150, (rate, out)
                    rb = row(rows, name="virtio-blk0", ctl="PCI-MSI-X")
                    rn = row(rows, name="virtio-net", ctl="PCI-MSI-X")
                    assert rb and rb["total"] > 50 and rn and rn["total"] > 10, text
                else:
                    assert re.search(r"^eth0 virtio-net\(l\) polled$", out, re.M), out
                    assert not row(rows, ctl="PCI-MSI-X", name="virtio-blk0"), text
                print(f"    virtio {mode}: Yukari {rate:.0f} rounds a second at rest")
    finally:
        srv.shutdown()
