# TouhouOS

A Touhou-themed operating system for x86-64 PCs, written from scratch in C and a little assembly: UEFI loader, kernel, C library, shell, window system, desktop, a web browser, and its own TLS, TrueType and JavaScript engines. Every part was written for this project from public specifications (RFCs, the Intel manuals, the ELF and TrueType specifications, the WHATWG and ECMA standards).

> **Status, December 2026.** TouhouOS is **installed on a real PC** (a Dell OptiPlex with a Core i5-7500, next to Windows on its NVMe disk), where it **updates itself**: a new kernel is pushed over ssh or pulled as an ECDSA-signed update, tried on its next start and kept only once it has come up (otherwise the previous one returns by itself), and an on-device check of 98 items passes there. It can build its own kernel: TouhouOS's C compiler, assembler and linker produce a kernel that boots, and the OS rebuilds it byte for byte. It **runs real Linux programs** (bash, the coreutils, the real Python 3.12 and GCC 13, dpkg and apt of an Ubuntu system you supply) and **64-bit Windows console programs** (real tools such as LLVM's, Graphviz's, OpenSSL and Git for Windows among them), each checked line by line against what a real Linux or a real Windows 11 prints, and **all three kinds of program share one tree**: a Linux distribution is installed into the system's own root, Windows programs see that root as `C:\`, and `apt-get install` onto TouhouOS's own ext4 volume survives a restart ([docs/UNIFIED_ROOT.md](docs/UNIFIED_ROOT.md)). And its **PC-98 emulator plays the five original Touhou games** on its 386 model: TH01's first stage plays, TH02, TH04 and TH05 reach their first stage, TH03 its versus screen, with the FM music synthesized by an OPNA model ([docs/PC98_APP.md](docs/PC98_APP.md)). **No game data is included or ever will be**: you bring your own copies of the disk images ([docs/PC98.md](docs/PC98.md)).

<p>
<img src="docs/images/desktop-start-menu.png" width="49%" alt="The HakureiDE desktop with the start menu open">
<img src="docs/images/desktop-explorer.png" width="49%" alt="The Explorer file manager">
</p>

Screenshots of the real thing, taken from a Dell OptiPlex (Core i5-7500) over the system's own VNC server. Everything is themed (the trash is the Netherworld, processes are "spells", a page fault is a boundary violation), but the plain technical fact always stays readable next to the joke: see [docs/THEMING.md](docs/THEMING.md).

## What is in it

| Area | What exists |
|---|---|
| **Boot and kernel** | A UEFI loader and a higher-half x86-64 kernel ("Gensokyo"): preemptive scheduler, virtual memory with a copy-on-write `fork`, a page cache that shares programs' and files' pages between processes, ring-3 processes, threads, signals, pipes, ptys, sockets, a VFS. Time comes from the CPU's TSC, measured against the PIT and refined by the ACPI timer, with clocks to the nanosecond. Updates: a new kernel is pushed over ssh (also from far away, through a jump host) or pulled by the machine itself as an ECDSA-signed update; it is tried on the next start, and the previous one returns by itself if the new one does not come up; a hardware watchdog; wake on LAN. Hardening: SMEP and SMAP, resource limits (processes and threads, descriptors, the memory of pipes and sockets), an out-of-memory killer, a soft-lockup detector, and allocation-failure injection for testing. |
| **Drivers** | PCI, SATA (AHCI), NVMe, virtio, xHCI USB (hubs, keyboards, mice, sticks), PS/2, Intel HD Audio and AC'97, several network cards (virtio, e1000/e1000e and the Intel PCH cards, Realtek), framebuffer. |
| **Storage** | FAT32 (read-write, with a check at mount and a power-cut-safe write order), NTFS (read-only, BitLocker with a clear key), ext2/3/4 (**read-write with a jbd2 journal**: every crash cut replays to the last commit, checked against Linux's own `e2fsck`; hash-tree directories, extended attributes and ACLs), tmpfs, procfs, devfs, bind mounts. It writes only the volumes it was made for (`HUMANVILLAGE` for the homes, an `OUTSIDEWORLD` ext4 partition for a Linux distribution); every other disk stays read-only. It installs next to Windows without touching its partitions. |
| **Network** | TCP/IP in the kernel (IPv4, and IPv6 with SLAAC, MLD, DHCPv6 and dual-stack sockets), DHCP, DNS, SNTP, an ssh server and client (sftp, scp, forwarding), a VNC server, **TLS 1.3 and 1.2 with its own cryptography**, an HTTP/HTTPS client (IPv6 too, with deadlines for connecting, the TLS handshake and the headers). |
| **Linux programs** | x86-64 Linux executables run by name, static and dynamically linked, with a distribution you supply installed into the system's own root by `linuxroot` (in memory, or on the `OUTSIDEWORLD` ext4 volume where it survives restarts; no Linux files are part of this repository): bash, the coreutils, the real Python 3.12 and GCC 13, **dpkg and apt** (with real file locks shared with native programs). One tree: TouhouOS's own programs live in `/ScarletDevilMansion`, the distribution's in `/usr`, the homes are shared, and a change of personality puts that world's tools first in `PATH`. The personality is chosen per program from its ELF file; files and directories, a Linux-shaped `/proc`, signals and real-time signals, threads, `vfork`, POSIX timers, sockets (with `SOCK_SEQPACKET` and control messages), `epoll`, FIFOs, `signalfd` and `pidfd`. Written from the manual pages and checked line by line against a real Linux ([docs/COMPAT.md](docs/COMPAT.md)). On the real PC, the official jq 1.8.2 release, downloaded there by the system's own `fetch` over HTTPS and checked against its published SHA-256, runs as is. **Linux programs with windows** get them through `wayland-bridge`, a Wayland server of its own that shows each toplevel as a window of the desktop: GTK 3 from Ubuntu opens its window, takes typing, opens its menus and copies and pastes both ways ([docs/WAYLAND.md](docs/WAYLAND.md)). |
| **Windows programs** | `winrun PROGRAM.EXE` runs 64-bit Windows console programs (PE32+): a clean-room loader and Win32 layer (files, threads with their own TEBs, events, mutexes and the other waits, heaps, wide-character calls), static TLS, structured exception handling through the programs' unwind tables, C++ exceptions and RTTI as MSVC compiles them, and the DLLs a program brings with it. The test programs print exactly what they print on a real Windows 11 ([docs/WINDOWS.md](docs/WINDOWS.md)), and so do real console programs built by others (LLVM's `clang-format`, `llvm-objcopy` and friends, Graphviz's `dot`, OpenSSL, xz, and Git for Windows, whose `gc` starts its eight children through `CreateProcessW` with pipes, as on Windows). Windows programs see the system's root as `C:\` and their home as `C:\Users\NAME`, with names looked up without case. Graphical programs are not supported yet. |
| **Userland** | Its own C library (`libgap`), shell (`gapsh`), about 140 command-line tools in one multicall binary (`kappabox`) with manual pages, `vi`, `awk`, `diff`, `bc`, and its own C compiler, linker, archiver, assembler and `make` (it can rebuild its own userland on itself). |
| **Desktop** | The Fairies window server, the Kappa toolkit, the HakureiDE desktop, a login screen, and applications: Explorer, Notebook, Sketchbook, Gallery, Calculator, Pocket Watch, Spell Manager (task manager), Control Panel, a terminal, Reimu's Jukebox (MP3, WAV, AIFF, AU, FLAC and MOD files), and a few games. Text is set in a TrueType rasteriser written for the project. |
| **Web** | **Kyouko's browser** over *Hatate*, a from-scratch HTML5/CSS engine (block, inline, flex, grid and table layout, forms, images) and *Kosuzu*, a from-scratch JavaScript engine (ES2024) that **runs pages' scripts**: a DOM binding, events and timers, `fetch` and `XMLHttpRequest` with the same-origin rule and CORS, WebSocket, script modules, navigation and history, cookies that persist, `localStorage`, file uploads, all within a time and memory budget per page. It loads real HTTPS pages and refuses bad certificates with no "continue anyway". |
| **PC-98 emulation** | A freestanding 386/486 model checked against 1.76 million single-step test vectors, a high-level BIOS, the graphics display, an FM sound model; the five games run as described above, and the emulator is a desktop application. |

Tested by about 700 scripted QEMU tests and several hundred host-side tests, and by an on-device check of 87 items on the real PC. It boots to the desktop on real hardware too; what was checked on the first machine, and what that showed, is in [docs/HARDWARE_AUDIT.md](docs/HARDWARE_AUDIT.md).

## Where it is going

The one tree on the real PC (its own `OUTSIDEWORLD` partition, so a Linux distribution with `apt` lives on its disk); then all the CPU cores (user programs already run on several in QEMU, and devices interrupt through the I/O APIC and MSI instead of being polled; next: the real PC, then finer locks: [docs/SMP.md](docs/SMP.md)); more of the Wayland bridge (OpenGL through Mesa's software renderer, dialogs and fullscreen, X11 programs through Xwayland); more of Windows (graphical programs), benchmarked on Windows-era games; bigger hardware coverage (more drivers, the bootable ISO tested on real machines: [docs/HARDWARE_BREADTH.md](docs/HARDWARE_BREADTH.md)); and more of the web (WebSocket compression, server-sent events). [docs/ROADMAP.md](docs/ROADMAP.md) and [docs/STATUS.md](docs/STATUS.md) have the detail.

## Using it

[docs/USER_GUIDE.md](docs/USER_GUIDE.md) is the guide for someone in front of the desktop: the applications, the keyboard shortcuts, the terminal and the shell, where files live (and what survives a restart), accounts and logging in, shutting down, and the boot options. On the system itself, `man gensokyo` is the map and every command has a manual page.

## Building

Needs LLVM/Clang (`clang`, `ld.lld`, `lld-link`, `llvm-objcopy`, `llvm-ar`), NASM, QEMU with the OVMF UEFI firmware, and Python 3 (3.11 or newer) with Pillow and numpy.

```powershell
python tools/build.py          # loader + kernel + userland + initrd -> build/esp   (or .\tools\build.ps1)
```

The tooling was written on Windows (PowerShell, LLVM, NASM and QEMU in their default install places). For building on Linux, see [docs/LINUX.md](docs/LINUX.md).

## Running it in QEMU

```powershell
python tools/qemu.py run                         # a QEMU window; the kernel log goes to this terminal (or .\tools\run-qemu.ps1)
python tools/qemu.py run --cmdline "text"        # a text console instead of the desktop
python tools/qemu.py boot --until "REGEX" --shot build/shot.png    # headless: wait for a log line, save a screenshot
```

Without a disk everything, the home folders included, lives in memory and is gone when QEMU stops. For a home that persists, make a data disk with a `HUMANVILLAGE` volume; `tools/qemu.py` attaches `build/disk.img` when it exists:

```powershell
python tools/mkdisk.py build/disk.img --size 300M --no-esp
```

## Running it on a real PC

Read [docs/REAL_HARDWARE.md](docs/REAL_HARDWARE.md) first. `python tools/mkimage.py --zip` builds a GPT disk image with a small boot partition and a FAT32 partition labelled `HUMANVILLAGE` that holds the home folders, to be written to a USB stick. Secure Boot has to be off. **The OS never writes to a disk it was not told to**: its default command line makes every SATA and NVMe disk read-only. A **bootable ISO** (`python tools/mkiso.py`, [docs/ISO.md](docs/ISO.md)) runs from memory and touches no disk; it is tested in QEMU as a CD and as a USB disk, not yet on real firmware. `hwreport` writes a hardware report with serial numbers and addresses redacted, to send along when something does not work ([docs/HARDWARE_DB.md](docs/HARDWARE_DB.md)).

## Tests

```powershell
python tests/run_all.py [name-prefix]            # the scripted QEMU tests; python tools/suite.py runs them in parallel groups
python tools/hosttest.py discover -s tests/host -p "test_*.py"     # host-side tests of the libraries and tools (they run in WSL or on Linux)
```

## Documentation

[docs/ARCHITECTURE.md](docs/ARCHITECTURE.md) is the map and [docs/STATUS.md](docs/STATUS.md) the state of every area; each subsystem has its own page in [docs/](docs/): [the one tree for native, Linux and Windows programs](docs/UNIFIED_ROOT.md), [Linux programs](docs/COMPAT.md), [Windows programs](docs/WINDOWS.md), [copy-on-write fork](docs/COW.md), [the page cache](docs/PAGECACHE.md), [kernel hardening](docs/HARDENING.md), [time, power and the clock](docs/POWER_AND_TIME.md), [ext4](docs/EXT4.md), [the plan for the other cores](docs/SMP.md), [network](docs/NETWORK.md), [TLS](docs/TLS.md), [ssh](docs/SSH.md), [VNC](docs/VNC.md), [updates](docs/UPDATE.md) and [updates from far away](docs/REMOTE_UPDATE.md), [the desktop](docs/DESKTOP.md), [TrueType text](docs/TTF.md), [the web engine](docs/WEB.md), [the browser](docs/BROWSER.md), [the JavaScript engine](docs/JS.md), [NTFS](docs/NTFS.md), [the compiler](docs/MCC.md) and its [self-hosting](docs/SELFHOST.md), and the PC-98 emulator ([CPU and machine](docs/PC98.md), [BIOS](docs/PC98_BIOS.md), [graphics](docs/PC98_GFX.md), [sound](docs/PC98_SOUND.md)).

## Notes

* **No game data, ROMs or BIOS images** are in this repository or ever will be. The PC-98 work needs your own, legally obtained disk images, and a font ROM you supply, read at run time.
* **License:** the code, the documentation and the original assets are under the [MIT License](LICENSE). The few third-party items (the bitmap font data derives from DejaVu) and everything that is deliberately *not* here are listed in [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md), and [docs/LICENSING.md](docs/LICENSING.md) explains the rules in one page. Every image built from this tree carries those files.
* The project's own typefaces (Gensokyo Sans, Mono and seven display faces) are under the SIL Open Font License 1.1, not the MIT License: see [assets/fonts/OFL.txt](assets/fonts/OFL.txt). In a build from a tree that does not hold the font files the desktop falls back to the built-in bitmap font.
* Touhou Project is the work of ZUN / Team Shanghai Alice. This is an unofficial fan project, not affiliated with or endorsed by them.
