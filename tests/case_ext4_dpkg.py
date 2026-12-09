"""What dpkg's and apt's fsyncs cost on ext4 (docs/EXT4.md, "Lazy checkpointing"): `dpkg -i` of a package and `apt-get install` of another that depends on it, on
phase 4's OUTSIDEWORLD test volume (mkfs.ext4's defaults: a journal, metadata checksums, 4 KiB blocks), three rounds, each ended by a purge of both. For every
command: the elapsed time and QEMU's own count of the data disk's write requests, written bytes and flushes (its block statistics, so the guest's own counting
cannot fool the numbers). dpkg calls fsync for every file it unpacks and for its database files; each fsync was a whole-volume commit with a checkpoint (four
flushes and every changed metadata block written twice) before lazy checkpointing and per-file fsync.

    python tools/qemu-slot.py --slots 3 -- python tests/run_all.py ext4dpkg_
"""
import statistics
import time

from harness import test
from case_phase4 import ow_image, guest, run, poweroff, volume_taken, checked
from case_linux_dyn import fetch_root, skip_reason
from case_linux_apt import build_apt_inputs, APT_ROOT

REPO = ("apt/repo/hello-gensokyo_1.0_all.deb", "apt/repo/shrine-bell_1.0_all.deb", "apt/repo/Packages", "apt/repo/Packages.gz")


def disk_stats(vm):
    """(write requests, bytes written, flushes) QEMU has completed for the data disk (its drive is data0, tools/qemu.py)."""
    for d in vm.qmp("query-blockstats"):
        if d.get("device") == "data0" or d.get("node-name") == "data0":
            s = d["stats"]
            return s["wr_operations"], s["wr_bytes"], s["flush_operations"]
    raise AssertionError("the data disk is not among QEMU's block devices")


@test
def ext4dpkg_fsync_costs_of_dpkg_and_apt():
    """dpkg -i and apt-get install on the journaled OUTSIDEWORLD volume, three rounds: every command succeeds, the packages run, the volume is clean after the
    poweroff; the medians of the time, the writes and the flushes of each command are printed (the numbers EXT4.md quotes before and after lazy checkpointing)."""
    if skip_reason():
        print("SKIP:", skip_reason())
        return
    build_apt_inputs()
    img, off, length = ow_image("ext4-dpkg")
    rows = {"dpkg -i": [], "apt-get install": [], "purge": []}
    with img:
        with guest(img, "t-ext4-dpkg") as (srv, vm):
            volume_taken(vm)
            fetch_root(vm, srv.port, APT_ROOT)
            run(vm, "mkdir -p /tmp/apt/repo")
            for n in REPO:
                fetch_root(vm, srv.port, n)
            out, rc = run(vm, f"linuxroot /tmp/{APT_ROOT} 2>&1", timeout=900)
            assert rc == 0 and "on the OUTSIDEWORLD volume" in out, f"linuxroot onto the volume: {rc} {out!r}"
            run(vm, f"rm /tmp/{APT_ROOT}")
            out, rc = run(vm, "printf '#!/bin/sh\\nexit 101\\n' > /usr/sbin/policy-rc.d; chmod 755 /usr/sbin/policy-rc.d; "
                              "echo 'deb [trusted=yes] file:/tmp/apt/repo ./' > /etc/apt/sources.list.d/local.list; apt-get update 2>&1 | tail -n 1; sync", timeout=600)
            assert "Reading package lists" in out, f"apt-get update: {rc} {out!r}"
            time.sleep(3)                                                       # (the flusher's last word on what came before)
            for rnd in range(3):
                for name, cmd, want in (("dpkg -i", "dpkg -i /tmp/apt/repo/hello-gensokyo_1.0_all.deb", "Setting up hello-gensokyo (1.0) ..."),
                                        ("apt-get install", "apt-get install -y shrine-bell", "Setting up shrine-bell (1.0) ..."),
                                        ("purge", "apt-get purge -y shrine-bell hello-gensokyo", "Removing hello-gensokyo (1.0) ...")):
                    w0, b0, f0 = disk_stats(vm)
                    t0 = time.time()
                    out, rc = run(vm, cmd + " 2>&1", timeout=900)
                    dt = time.time() - t0
                    w1, b1, f1 = disk_stats(vm)
                    assert rc == 0 and want in out, f"round {rnd + 1}, {name}: {rc} {out[-1500:]!r}"
                    rows[name].append((dt, w1 - w0, (b1 - b0) >> 10, f1 - f0))
                    if name == "apt-get install":
                        out, rc = run(vm, "hello-gensokyo; dpkg -l shrine-bell hello-gensokyo | grep -c '^ii'")
                        assert out == "hello from a package; greeting: Reimu\n2\n", f"round {rnd + 1}: the packages after the install: {out!r}"
            poweroff(vm)
        checked(img, off, length, "after three rounds of dpkg -i, apt-get install and purge")
    for name, r in rows.items():
        med = [statistics.median(x[k] for x in r) for k in range(4)]
        print(f"     {name}: {med[0]:.2f} s, {med[1]:.0f} writes of {med[2]:.0f} KiB, {med[3]:.0f} flushes (median of 3; each round: "
              + ", ".join(f"{t:.2f} s/{w}/{f}" for t, w, _, f in r) + ")")
