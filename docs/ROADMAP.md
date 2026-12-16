# Roadmap

Release names follow the Touhou game order (see THEMING.md). Checked items are in the tree and tested; the unchecked ones
are what is left, roughly in the order they matter. (The areas that were once parked on `parked/<area>` branches are all merged
since 2026-11-03; see the project notes.)

## 0.1 Story of Eastern Wonderland -- the kernel boots, runs processes, has a shell
- [x] UEFI loader, higher-half ELF kernel, framebuffer console, serial
- [x] GDT/IDT/exceptions, symbolised panics, PMM, VMM, heap, PIT, preemptive scheduler
- [x] keyboard + mouse (PS/2 and USB HID), TTY with line discipline
- [x] VFS: tmpfs root, devfs, procfs, initrd; themed directory layout
- [x] syscalls, ring 3, ELF loader, fork/exec/wait, pipes, signals
- [x] libgap (libc), init, gapsh, coreutils (kappabox), manual pages
- [x] PCI, virtio-blk, AHCI, NVMe, FAT32/FAT16 (persistent `/HumanVillage`, one labelled volume, never anything else)

## 0.2 Phantasmagoria of Dim.Dream -- graphics
- [x] framebuffer device, window server + compositor (Fairies), mouse cursor
- [x] HakureiDE desktop: panel, launcher, windows, wallpaper, icons, login screen, screen lock
- [x] terminal emulator (pty)
- [ ] hi-dpi scaling for 4K screens (everything is drawn at 1x)

## 0.3 Lotus Land Story -- applications
- [x] terminal, text editor (pnote), manual viewer, pager
- [x] Ran's Calculator, Sakuya's Pocket Watch, Spell Manager, Kappa Control Panel, Bunbunmaru News
- [x] Patchouli's Notebook, Sketchbook, danmaku shooter, Minesweeper, Snake
- [x] Gensokyo Explorer (file manager; see `docs/APPS.md` and the notes in `docs/EXPLORER.md`)
- [x] image viewer (the Gensokyo Gallery, docs/MEDIA.md)
- [x] music player: Reimu's Jukebox, original songs and a `.mod` player (docs/AUDIO.md)

## 0.4+ -- system depth
- [x] ACPI poweroff/reset/power button, RTC and time zones, APIC virtual wire
- [x] accounts, passwords, sudo, seats, sticky directories
- [x] real-hardware preparation: boot-from-stick image, read-only-disks switch, USB boot path tested in QEMU
- [x] USB mass storage, so `/HumanVillage` lives on the stick the OS booted from, plus `TOUHOU.LOG` on it for debugging a PC without serial (docs/USB.md, docs/REAL_HARDWARE.md)
- [x] real-hardware audit, rounds 1 and 2 (framebuffer write-combining and the MTRR fallback, xHCI/AHCI/NVMe/PCI/ACPI against the specs, the loader's memory types); the OS booted to the desktop on the target Dell on 2026-10-23 (docs/HARDWARE_AUDIT.md)
- [ ] real hardware, rest (the network link and the NVMe disk work on the Dell since 2026-10-25): its SATA disks (the controller is in RAID mode there), USB stick quirks (the soft fallbacks are written and tested in QEMU, merged on 2026-11-09, [USB](USB.md) "Sticks that misbehave"; no misbehaving real stick has been tried)
- [x] networking: NICs (virtio, e1000/e1000e, rtl8139 tested in QEMU; I217-I219 and rtl8168 written but never run on hardware), ARP/IP/UDP/TCP, DHCP/DNS, tools (docs/NETWORK.md)
- [x] IPv6 beside IPv4 (2026-11-17, checked in QEMU only: link-local and SLAAC addresses with duplicate address detection, router advertisements with RDNSS, neighbour discovery, fragments and path MTU, ICMPv6, dual-stack AF_INET6 sockets, `getaddrinfo` with AAAA, `ping6`, `static6`; docs/NETWORK.md "IPv6")
- [x] networking on the real PC: the Dell's I219 carries every update, ssh session and on-device check since 2026-10-25; IPv6 on the home LAN (2026-11-29: `fetch https://ipv6.google.com/`, `ping6`); IPv6 in libhttp (https to names and literals), ssh and the update tools ([NETWORK](NETWORK.md))
- [x] networking, second round (2026-11-30): MLD reports, DHCPv6 (bound on the Dell's home router), deadlines for the TLS handshake and the headers of a download
- [ ] networking, next: RTL8168 never run on hardware, SACK, IPv4 multicast, updates pulled as a stream, a Kappa network panel
- [x] audio core: Intel HDA / AC97, mixer, `play`, `beep`, `volume`
- [x] audio rest: generic HDA codec path walk, Jukebox, songs, `.mod` player, system sounds, panel volume (docs/AUDIO.md; the codec walk is verified in QEMU only)
- [x] sound file formats: a FLAC decoder (RFC 9639), WAV in all its kinds, RF64, AIFF, AIFF-C, Sun .au; tags, seeking, gapless albums in the Jukebox (docs/AUDIO.md "Sound file formats"; FLAC verified against Microsoft's decoder and reference libFLAC)
- [x] MP3 (Layer III, VBR, ID3 tags and covers), checked against Windows' own decoder (2026-12-15, [AUDIO](AUDIO.md))
- [ ] audio formats, next: Ogg Vorbis and Opus (nothing independent to check against yet), Ogg FLAC, S3M/XM/IT modules, recording
- [x] threads (clone, futex, pthreads)
- [x] gzip/tar/zip
- [x] PNG/JPEG/GIF/BMP/PNM/TGA decoders, PNG/BMP/PPM encoders, the Gallery viewer, wallpaper from a picture, PNG screenshots, thumbnails for file browsers (docs/MEDIA.md)
- [x] awk, diff, patch, bc, dc, a first vi
- [x] kernel job control (stopped state, Ctrl-Z), nice/renice, hard links on tmpfs, `/proc/<pid>/fd`
- [x] vi hardening (about 950 scripted checks), gapsh job control with `jobs`/`fg`/`bg` and Ctrl-Z
- [ ] the remaining small tools (not started)
- [x] C compiler `mcc` that runs on the OS and compiles itself (merged on `agent/selfhost`; see [SELFHOST.md](SELFHOST.md))
- [x] read-only ext2/ext3/ext4 (`mount -t ext4 -o ro`), so a Linux disk or stick can be read and the Linux root can live on a disk instead of in RAM (docs/EXT4.md; checked in QEMU on generated images and under AddressSanitizer on the host, not yet on a real Linux disk)
- [x] ext4, second round (2026-11-30): hash-tree lookups for huge directories, journal replay in memory (the disk untouched), extended attributes and ACLs read (docs/EXT4.md)
- [x] ext4 that writes, with a jbd2 journal (2026-12-01, phases 3a and 3b of [UNIFIED_ROOT](UNIFIED_ROOT.md)): randomized runs against Linux and e2fsck, crash cuts replayed to the last commit, an independent review fixed ([EXT4](EXT4.md))
- [x] ext4: lazy checkpoints and per-file `fsync`, a TouhouOS `mkfs.ext4` equal to `mke2fs` byte for byte, a fuzzing review fixed (2026-12-08, [EXT4](EXT4.md))
- [ ] ext4, next: casefold directories, ACLs in permission checks, a Linux kernel mounting our volumes, a real Linux stick on the Dell
- [x] consistency check of a dirty FAT volume at mount, an `fsck` tool (not yet run on real hardware) and a power-cut-safe FAT write order (docs/STORAGE.md)
- [x] kernel hardening: syscall fuzzer fixes and larger `exec` limits (docs/HARDENING.md)
- [x] kernel hardening, second round: SMAP, resource limits (`ulimit`), a reserve of pages and an OOM killer, a soft-lockup detector (docs/HARDENING.md; QEMU only, not yet on the Dell)
- [x] kernel hardening, third round (2026-11-30): failure injection for allocations (`failalloc=`), threads counted in a user's process limit, a per-user limit on the memory pipes and sockets pin, every descriptor held by a reference (docs/HARDENING.md)
- [ ] kernel hardening, next: a hard-lockup detector (an NMI from a performance counter), fuzzing under failure injection, the panic-screen cases that are left
- [x] install to an internal disk, so no stick is needed (the Dell's NVMe beside Windows, 2026-10-25, [INSTALL](INSTALL.md)); updates over the network with a fallback kernel: pushed ([UPDATE](UPDATE.md)), from far away through a jump host ([REMOTE_UPDATE](REMOTE_UPDATE.md)), and pulled by the machine itself from a signed folder (2026-11-29)
- [ ] package format and `gapget`, text editor syntax colours for more languages

## Long term
- [ ] **one tree for every personality**: a Linux distribution's root and Windows' `C:\` are the system's own root and homes, on an ext4 root that TouhouOS writes ([UNIFIED_ROOT](UNIFIED_ROOT.md); planned with the owner on 2026-11-30). Phases 1 to 4 done on 2026-12-01 in QEMU (the layout, the Windows view, ext4 with a journal, the OUTSIDEWORLD volume with bind mounts: `apt-get install` survives a restart); 1A and 1B also on the Dell; the phase-4 review's 12 findings fixed and the distribution's set-id programs reviewed and allowed (2026-12-08); `mkfs.ext4` and `mkoutside` exist; next: phase 5, the Dell's own OUTSIDEWORLD partition (the owner's go: convert p5, or shrink it and add p6)
- [ ] SMP, IOAPIC/MSI instead of polling ([SMP](SMP.md)): phases A (the cores start and park) and B (per-CPU data through GS, Giant, the lock checker, an NMI-safe trap path) done on 2026-12-08, also on the Dell; C (user processes on the other cores, behind `smp=run`) and E (the I/O APIC, MSI and MSI-X for five devices) done in QEMU on 2026-12-15; next: C and E on the Dell (then SMP the default, the owner's decision), D (the reschedule IPI, kernel threads anywhere, Giant split)
- [ ] Linux programs with windows ([WAYLAND](WAYLAND.md)): W0 and W1 done on 2026-12-08 (`wayland-bridge`: GTK 3 from Ubuntu in a TouhouOS window), W2 on 2026-12-15 (popups, the clipboard both ways, subsurfaces, the scale, cursor images; the window server's privilege boundary fixed); next: Mesa's llvmpipe (W3), dialogs and fullscreen (W4), Xwayland
- [ ] Japanese text (a double-width bitmap font for kana and common kanji)
- [x] self-hosting milestone M5: the kernel built by `mcc` + `mas` + `mld` boots, and the OS rebuilds it byte for byte (2026-12-15, [SELFHOST.md](SELFHOST.md))
- [ ] self-hosting, next: `mas` for the two 16/32-bit start-up files, register allocation in `mcc`, the libraries other than libgap
- [x] PC-98 emulator for the user's own game copies (see ASSETS.md): the five games run on its 386 model, TH01's first stage plays, and it is a desktop application ([PC98](PC98.md), [PC98_APP](PC98_APP.md)); next: the games played through on real hardware
- [x] dpkg and apt in the Linux root (2026-12-01), real file locks shared with native programs, the owner's PATH rule across personalities
- [ ] Linux programs, next: a page cache that outlives the last close for disk files, the remaining calls of [COMPAT](COMPAT.md) (done 2026-12-08: setuid for the distribution's programs after the review of the credential calls, `PATH_MAX` 4096)
- [x] Windows console programs built by others (2026-12-01): twelve real programs from the development PC run with Windows 11's output; C runtime start-up, consolidated unwinds, stack overflow ([WINDOWS](WINDOWS.md))
- [ ] Windows programs, next: graphical programs (user32 windows on the Fairies window server, gdi32) (done 2026-12-15: C++ exceptions and RTTI as MSVC compiles them; 2026-12-08: `CreateProcessW` with pipes and jobs, a built-in `msvcrt.dll`: Git for Windows and OpenSSL run)
- [x] JavaScript in the browser, `fetch`/XHR with CORS, cookies, `localStorage` (2026-12-01, [BROWSER](BROWSER.md)); modules, script navigation, persistent cookies and uploads followed on 2026-12-08 with a review's 21 findings fixed; WebSocket on 2026-12-15; next: WebSocket compression, `EventSource`
