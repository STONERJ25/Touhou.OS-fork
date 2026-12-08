# One tree for every personality: the unified root (plan, 2026-11-30)

**The goal (the owner, 2026-11-30):** "My goal is that Linux 'root' and Windows directories will actually be our root and home directories", all under one
filesystem, with the translation done in the kernel or in the operating system, whichever is more feasible. A Linux program's `/`, a Windows program's `C:\` and a
native program's `/` are the same tree; `~` is the same folder for all three. This page is the plan; each phase gets its state section here as it lands, the way
[COMPAT.md](COMPAT.md) grew from a plan into the description of what runs.

## Where we start (read from the tree on 2026-11-30)

* The root is a tmpfs that `kernel/fs/layout.c` makes at every start and the initrd fills. **Thematic directories are real and the conventional names are links into
  them** ([THEMING.md](THEMING.md)): `/etc -> Hakurei/etc`, `/home -> HumanVillage`, `/tmp -> BambooForest`, `/usr -> ScarletDevilMansion`. `/bin` and `/sbin` are real
  directories with TouhouOS's own programs (`tools/build.py` puts them there; the `kappabox` applets are links to one binary).
* **A Linux distribution lives apart.** `linuxroot FILE.tar` unpacks the user's archive into a tmpfs on `/linux`, and a Linux program started from the native shell runs
  with that tree as its `/`, the way `chroot(2)` works, seeing five real directories through it (`/proc`, `/dev`, `/tmp`, `/sys`, `/run`; `kernel/linux/root.c`). A
  read-only ext4 volume can be mounted on `/linux` instead. Nothing of it survives a restart.
* **`/proc` is already one directory with two views**: `kernel/linux/procfs.c` answers a Linux process with the formats of proc(5), a native one with the native files.
* **Accounts** are `/etc/passwd` and `/etc/group` in the usual seven- and four-field formats and `/etc/shadow` with TouhouOS's own hash (`$gap$<salt>$<sha256 hex>`,
  [ACCOUNTS.md](ACCOUNTS.md)). Seven files are kept on the HUMANVILLAGE volume under `.system/etc` and put back at every start (`etc_kept_names` in
  `user/libc/src/etcstore.c`: `passwd`, `shadow`, `group`, `hostname`, `timezone`, `network.conf`, `update.conf`).
* **The only persistent volume is FAT32** (HUMANVILLAGE: the homes). FAT32 has no symbolic links, no permissions or owners, no hard links, compares names without case
  and holds no file over 4 GiB, so no Linux tree can live on it. On the Dell it is partition 5 of the NVMe disk and took all the free space (186 292 MiB; Windows is
  partition 3, 57 213 MiB).
* Windows programs (`winrun`, [WINDOWS.md](WINDOWS.md)) see native paths with forward slashes; there is no drive letter yet.

## The picture

Every file exists once. The three kinds of program write its path differently:

```
/                          C:\ to Windows programs
├── usr/ etc/ var/ opt/    Linux's, laid out as Ubuntu lays them out; apt installs here
│                          (bin -> usr/bin, sbin -> usr/sbin, lib -> usr/lib, lib64 -> usr/lib64)
├── ScarletDevilMansion/   TouhouOS's own programs, libraries, manuals, fonts (today's /bin, /sbin and /usr)
│   └── windows/           C:\Windows: the layer's DLLs, fonts, its temporary files
├── Hakurei/etc/           TouhouOS-only settings (the native shell's profile, eiki's sudoers, network, updates, time zone)
├── HumanVillage/marisa/   /home/marisa = C:\Users\marisa (Desktop, Documents, AppData\ inside, ~/.config beside them)
├── BambooForest/          /tmp
├── Netherworld/           the trash, the same for all three
└── proc/ dev/ sys/ run/   made by the kernel; a Linux process sees the Linux-shaped /proc
```

## The rules

1. **One file, one place.** No copies kept in step, no per-personality trees. What differs between the personalities is how a path is written and a few generated
   directories (`/proc`, later `/sys` and `/dev`), never which file a name means.
2. **The thematic names are TouhouOS's own; the conventional names belong to Linux.** This reverses half of THEMING.md's rule: `/usr`, `/etc`, `/bin`, `/sbin`,
   `/lib`, `/lib64`, `/var`, `/opt` become what a distribution expects (Ubuntu's merged-`/usr` layout), and TouhouOS's files move into the thematic directories, where
   no distribution ever writes. `/home -> HumanVillage` and `/tmp -> BambooForest` stay links: those two places are shared, not owned. A native program is never
   found in `/usr/bin`, so a distribution's `ls` cannot replace TouhouOS's, and the reverse.
3. **TouhouOS is complete without a distribution.** With nothing installed, `/usr` holds two links that scripts need, `/usr/bin/sh` and `/usr/bin/env` (to TouhouOS's
   shell and `env`); a distribution's own files replace them when it is installed and removing it brings them back.
4. **A shared file has one owner.** The files every program reads are kept in `/etc` in the formats of Linux, written by TouhouOS and read by its C library and by
   glibc alike: `passwd`, `group`, `shadow`, `hostname`, `hosts`, `resolv.conf` (the kernel's DHCP and router advertisements write it today), `motd`, `os-release`
   (the system is TouhouOS: `ID=touhouos`). A distribution's copies of those files are never installed over them; its system accounts are merged into TouhouOS's.
   Everything else in `/etc` belongs to the distribution.
5. **Meaning in the kernel, spelling in user space.** Whatever two processes must agree on is the kernel's: one VFS and page cache, the per-personality views of the
   generated directories, case-insensitive lookups for Windows processes, one table for every kind of file lock (`fcntl`, `flock`, Windows' `LockFileEx`), who has a
   file open with which access (Windows' sharing modes), and the disk filesystem. How a path is written is the business of the personality's own layer: drive letters,
   backslashes, Windows' known folders, reserved names such as `NUL` and `CON` and the registry live in `winrun`.
   **The one exception: `PATH` at a change of personality** (the owner's decision of 2026-12-01, "Yes, kernel reorders"). The kernel touches one environment
   variable, and only when `execve` changes the personality: in the first `PATH=` of the new program's environment, TouhouOS's own directories (`GAP_BIN` and
   `GAP_SBIN` of `shared/syspaths.h`: `/ScarletDevilMansion/bin`, `/ScarletDevilMansion/sbin`) move to the end for a Linux program and to the front for a native one,
   every other entry keeping its order. Nothing changes when the personality stays, when `PATH` has none of those entries, or when there is no `PATH`; nothing else
   in the environment is touched, and the length stays the same. A script follows its interpreter (the file that decides the personality); `linux PROGRAM` and the
   other setabi switches count the same; a Windows program runs inside `winrun`, a native program. So `bash` or `dpkg` typed in the native shell finds the
   distribution's tools first, and a native tool that bash starts finds TouhouOS's (`path_for_personality` in `kernel/sys/exec.c`; COMPAT.md, "PATH across a
   change of personality").
6. **Contents are never translated.** Only names and metadata (modes, attributes, times) are. No line-ending conversion, no character-set conversion of file data:
   Cygwin's text mode is the warning.

## The phases

Each phase is done when its tests pass in QEMU, the whole suite with them, and (from phase 1 on) the on-device check on the Dell.

### Phase 1: the layout, in memory

Nothing new is written to a disk: the root stays a tmpfs, so a mistake costs a restart.

**1A. TouhouOS's own files leave the conventional names.**

| Today | Phase 1 |
|---|---|
| `/bin/*` (programs and the `kappabox` links) | `/ScarletDevilMansion/bin/*` |
| `/sbin/*` (`init`, `login`, `sshd`, `pwcheck`) | `/ScarletDevilMansion/sbin/*` |
| `/bin`, `/sbin` (real directories) | links `bin -> usr/bin`, `sbin -> usr/sbin`, and `lib -> usr/lib`, `lib64 -> usr/lib64` |
| `/usr -> ScarletDevilMansion` | a real directory, empty but for `/usr/bin/sh` and `/usr/bin/env` |
| `/etc -> Hakurei/etc` | a real directory with the shared files of rule 4 |
| `/etc/profile`, `/etc/sudoers` | `/Hakurei/etc/profile`, `/Hakurei/etc/sudoers` (a distribution's `profile` is for `sh` and `bash`, its `sudoers` has another format) |
| `/etc/timezone`, `/etc/network.conf`, `/etc/update.conf` | `/Hakurei/etc/` (TouhouOS-only; Debian's `/etc/timezone` is a zone name its `tzdata` package rewrites) |

* Every hard-coded path follows: the kernel starts `/ScarletDevilMansion/sbin/init` and runs `MZ` files through `/ScarletDevilMansion/bin/winrun`; `system()` and
  `popen()` of libgap run TouhouOS's shell by its own path, never `/bin/sh`; `init`, the session, the desktop, `sshd`, the update tools and the tests use the new
  places (about 40 source files and 40 test and tool references name `/bin`, `/sbin`, `/usr` or `/etc` today).
* The native `PATH` is `/ScarletDevilMansion/bin:/ScarletDevilMansion/sbin:/usr/bin:/usr/sbin`: TouhouOS's tools first, a distribution's after them.
* The kept files on HUMANVILLAGE go back to their new homes, and a kept `passwd` from before the move gets its shells rewritten (`/bin/gapsh` becomes
  `/ScarletDevilMansion/bin/gapsh`), so the Dell keeps its passwords and settings across the update.
* THEMING.md, ACCOUNTS.md, the user guide and the manual pages say where things are now.

**1B. The Linux root is `/`.**

* `linuxroot FILE.tar` unpacks into `/` itself: `usr/`, `var/`, `opt/`, `srv/` and `etc/` except the shared files of rule 4. The distribution's system accounts
  (`daemon`, `bin`, ..., `_apt`, `nobody`) are added to `passwd`, `group` and `shadow` (locked) where their names and ids are free. Never written: `home/`, `root/`,
  `tmp/`, `proc/`, `sys/`, `dev/`, `run/`, `boot/`, `mnt/`, `media/`, anything thematic. An archive that is not laid out with merged `/usr` links is refused.
* **Setuid and setgid bits are dropped** while unpacking: root comes from TouhouOS's `sudo` until phase 4 has tested the credential calls a setuid program makes.
* A manifest (`/var/lib/touhouos/linuxroot.manifest`) lists what was written; `linuxroot -d` removes exactly that and puts the two links of rule 3 back.
* A Linux program runs in the real root: no root switch, no overlay of five directories. `/proc` keeps answering per process. The `/linux` mount of a read-only
  ext4 disk stays as it is until phase 4 replaces it.
* **Done when:** the existing tests of bash, the coreutils, Python 3.12 and gcc 13 pass from the real root; `python3` typed in the native shell runs the
  distribution's Python from `/usr/bin`; a file a Linux program writes in `~` is the same file for `cat` in the native shell; the static and dynamic oracle tests still
  match a real Linux line for line.

### Phase 2: the Windows view

* `winrun` maps drive `C:` to `/` with a small table of redirections: `C:\Users` to `/HumanVillage`, `C:\Windows` to `/ScarletDevilMansion/windows`, `C:\Program Files`
  and `C:\Program Files (x86)` to directories under `/opt`, the known folders (Desktop, Documents, Downloads, AppData\Local and Roaming, Temp) to their places in the home.
* The kernel learns a case-insensitive lookup for Windows processes: the exact name first, then a name that differs only in case (the exact match always wins; two
  candidates without an exact one are an error, never a guess).
* A name Windows cannot write (one with `:` `*` `?` `"` `<` `>` `|` or a trailing dot or space, made by a Linux or native program) is shown with those characters
  moved into the private-use area (U+F000 plus the character), the convention WSL and Cygwin use; names beginning with a dot get the hidden attribute.
* **Done when:** a Windows test program writes `C:\Users\NAME\x.txt` and the native `cat ~/x.txt` reads it; `CreateFile` finds `README` as `readme.TXT` only where
  that is the one candidate; the test programs still print what they print on Windows 11.

### Phase 3: ext4 that writes

The unified root needs a disk filesystem with links, owners, modes and case-sensitive names. **ext4**, because the read side exists ([EXT4.md](EXT4.md): extents,
hash-tree directories, the journal replayed in memory, extended attributes) and because a real Linux can check every image we write: `e2fsck` and `debugfs` in WSL
(and, once phase 1 is in, the distribution's own `e2fsck` running on TouhouOS) are the oracle, as WSL's kernel is for the Linux personality.

* **3a, without a journal:** block and inode allocation (bitmaps, group descriptors, their checksums and `metadata_csum`), extent trees that grow and split,
  hash-tree directories that grow and split, create, write, truncate, link, unlink, rename, symbolic links, mode, owner and time changes, `fsync`. A crash costs an
  `e2fsck`. Checked by randomized operation sequences, each followed by `e2fsck -fn` and a comparison of the tree with what WSL's kernel reads.
* **3b, the journal** (JBD2, metadata in ordered mode): a cut at any write leaves an image that replays to a consistent one. Checked by cutting the write stream at
  random points.
* **3c, case-insensitive directories** (ext4's `casefold` feature) for the Windows parts of the tree.

### Phase 4: the root on disk

* The system still starts from the signed initrd, which stays read-only and is updated as today; then it finds **its ext4 volume** (by partition GUID and label, under
  the same kind of safety rule as HUMANVILLAGE's), checks it and mounts it for `/usr`, `/var`, `/opt`, the distribution's part of `/etc` and the homes. A damaged
  or missing volume leaves a working in-memory system: a filesystem bug can lose data, but it cannot stop the machine from starting. (Decided on 2026-12-01: the
  volume is **OUTSIDEWORLD**; `/etc` has two owners; the homes stay on HUMANVILLAGE. Since the same evening the volume is mounted on `/.boundary/OutsideWorld` and
  its `usr var opt srv etc` are bind mounts on `/usr /var /opt /srv /etc`, which were links into `/OutsideWorld` before. See "State: phase 4, the root on disk" and
  "State: bind mounts" at the end.)
* `apt` and `dpkg` run: a `policy-rc.d` that forbids starting services (the way container images run Ubuntu without its init), real `fcntl` and `flock` locks, and
  whatever else dpkg's maintainer scripts turn out to need. Setuid comes back for the distribution's programs; passwords move to SHA-512 crypt (`$6$`, which
  glibc's `crypt` and the native C library can both check), so the distribution's `su`, `sudo` and `login` work with the same accounts.
* **Done when:** `apt install` of a package survives a restart in QEMU, and the volume passes `e2fsck` after it.

### Phase 5: the Dell

Only with the owner's go, because it changes the partition table: copy what HUMANVILLAGE holds to the laptop, then either convert partition 5 to ext4 (simplest) or
shrink it and put an ext4 partition behind it (keeps a FAT32 area that Windows can read). Windows' partitions are never touched.

* **The volume is made on the Dell itself** (since 2026-12-08, branch `agent/mkfs-ext4`): once the partition exists with the GPT type "Linux filesystem data" and the
  name OUTSIDEWORLD, `mkoutside /dev/nvme0n1pN` checks that the kernel will take it (GPT, internal disk, type, name: each mismatch is said and nothing is written; it
  never changes the partition table) and makes the ext4 volume with mke2fs's defaults and the label OUTSIDEWORLD; the next start takes it. Under `blk.ro` the
  partition must be named by `blk.rw=` first (mkoutside never lifts the kernel's write rules; it says the GUID to name). What phase 5 still needs: the partition itself (a GPT editor, or
  `install`'s free-space code taught to add a Linux partition), and `blk.rw=` for it in the Dell's `cmdline.txt`. [EXT4.md](EXT4.md), "Making a volume";
  `phase4_outside_world_made_by_mkoutside` shows it in QEMU.

## The risks, and what shortens the rope

| Risk | What keeps it small |
|---|---|
| A filesystem bug damages the root | phases 1 and 2 never write a disk; the read-only initrd base of phase 4; `e2fsck` as the oracle in every test; the journal before anything precious lives there |
| A distribution's package scripts expect systemd and real hardware | `policy-rc.d`; the experience of container images, which run Ubuntu's userland without its init |
| Two programs read one file in two formats (`/etc/profile`, `sudoers`, an ssh server's configuration) | rule 4: every shared file has one owner; TouhouOS's own settings move to `/Hakurei/etc` |
| A distribution's setuid programs run as root through credential calls nobody has tested | setuid and setgid dropped until phase 4 |
| Windows programs see two names that differ only in case | the exact name wins; an ambiguous lookup is an error |
| A program downloaded for one personality reaches every file of its user | that is the point of one tree, and it is also why there is no sandbox to lean on: a hostile download is as dangerous as a native program |
| The move of `/bin` breaks a path nobody remembered | the whole suite (about 700 tests) and the on-device check run after 1A, before anything else builds on it |

## Open questions, decided on evidence

* **`PATH` across personalities: decided on 2026-12-01.** A Linux script started from the native shell inherited TouhouOS's `PATH` and found TouhouOS's `ls` before
  the distribution's; phase 4's reconnaissance found the case that breaks (`dpkg -i` typed in the native shell runs TouhouOS's `tar`), and the owner decided: "Yes,
  kernel reorders". The rule is the one exception to rule 5 above.
* **`os-release`:** whether `ID_LIKE="ubuntu debian"` is added while a distribution is installed (some installers look for it), decided when `apt` runs in phase 4.
* **What `/usr/bin/sh` is without a distribution:** TouhouOS's shell is close to POSIX `sh` but not the same; the fallback is for scripts that name `/bin/sh`, not a
  promise of dash's behaviour.
* **Memory:** until phase 4 a distribution lives in RAM, as it does on `/linux` today (the Dell has 7.7 GiB).

## What this replaces

* THEMING.md's rule "thematic directories are real; conventional POSIX names are symlinks to them" (for `/usr` and `/etc`), with phase 1A.
* COMPAT.md's "The Linux root" (the tree on `/linux` and its overlay of five directories), with phase 1B.
* The ext2-image idea of the same day (a separate writable Linux root in a file on HUMANVILLAGE): the whole root goes on ext4 instead.

## State: phase 1A (2026-11-30, branch `agent/unify-layout`)

**Done in QEMU; not yet on the Dell.** TouhouOS's own files have left the conventional names:

| What | Before | Now |
|---|---|---|
| programs, `kappabox` links, `sudo`, `sh`, `cc`, `make` ... | `/bin`, `/sbin` (real directories) | `/ScarletDevilMansion/bin`, `/ScarletDevilMansion/sbin` (`tools/build.py`, `BIN`/`SBIN`) |
| kernel tests | `/usr/lib/kernel-tests` (through `/usr -> ScarletDevilMansion`) | `/ScarletDevilMansion/lib/kernel-tests` (where they always were) |
| `/bin`, `/sbin`, `/lib`, `/lib64` | real directories / missing | links to `usr/bin`, `usr/sbin`, `usr/lib`, `usr/lib64` |
| `/usr` | link to `ScarletDevilMansion` | a real directory: `bin` (only `sh -> /ScarletDevilMansion/bin/gapsh` and `env -> /ScarletDevilMansion/bin/env`), empty `sbin`, `lib`, `lib64` |
| `/etc` | link to `Hakurei/etc` | a real directory: `passwd`, `group`, `shadow`, `hostname`, `hosts`, `motd`, `os-release` (from `initrd/etc`) and `resolv.conf` (the kernel's DHCP and router advertisements) |
| `profile`, `sudoers`, `timezone`, `network.conf`, `update.conf` | `/etc` | `/Hakurei/etc` (from `initrd/Hakurei/etc`) |
| `ssh/authorized_keys/NAME`, `ssl/cacert.pem`, `update/pubkey`, sshd's RAM host key, `vnc.passwd`, `hakurei/sounds`, `hakurei/wallpaper`, `ssh/ssh_config`, `ssh/ssh_known_hosts` | `/etc` | `/Hakurei/etc`: TouhouOS-only by rule 4, although they were not among the five named in the table above (the initrd always carried the first three under `Hakurei/etc`, so the laptop's tools that look inside an image need no change) |
| `PATH` (kernel's environment for init, `init`, `login`, `sshd`, the profile, `gapsh`'s default, the C library's `execvp` default, `which`) | `/bin:/sbin:/usr/bin` (`execvp`: `/bin:/sbin`) | `/ScarletDevilMansion/bin:/ScarletDevilMansion/sbin:/usr/bin:/usr/sbin` |

* **Where the links are made: `kernel/fs/layout.c`**, with the directories, and none by the initrd. The skeleton is then the same at every start whatever archive
  is unpacked over it (the initrd only brings files, below directories that exist by then), and the paths the kernel names itself
  (`/ScarletDevilMansion/sbin/init` in `main.c`, `init=PATH` still wins; `/ScarletDevilMansion/bin/winrun` for `MZ` files in `sys/exec.c`) sit next to the
  targets of the two fallbacks. Phase 1B's `linuxroot -d` has to put the two fallbacks back itself; it can copy the two lines.
* **One header names the places (2026-12-01)**: `shared/syspaths.h` defines `GAP_BIN`, `GAP_SBIN`, `GAP_SHELL`, `GAP_ENV`, `GAP_INIT`, `GAP_WINRUN`,
  `GAP_DEFAULT_PATH`, `GAP_SETTINGS`, `GAP_TIMEZONE`, the two fallbacks and a few more, as string literals that join (`GAP_BIN "/ls"`). The kernel (`layout.c`,
  `main.c`, `exec.c`, `process.c`, `ntp.c`) and libgap (`execvp`, `system`, `popen`, the time zone) take every path of TouhouOS's own from it; the header reaches
  the mcc sysroot like the other shared headers, so programs can include `<syspaths.h>`. Not yet converted: `etcstore.c` and the programs (81 literals in 44 files
  of `user/bin`, `user/lib` and `user/test` on 2026-12-01: a later round, file by file while nobody else edits them). `tests/host/test_layout_paths.py` fails when the kernel or libgap spells such a path out
  again, and when `tools/build.py`'s `BIN`/`SBIN` (the image's layout) disagree with the header.
* **Our programs name each other by the thematic path**: `system()` and `popen()` of libgap, awk's pipes, `vi`'s `:!`, `patchouli`'s pager, `gapterm`, `mmake`
  (recipes and `SHELL`) run `/ScarletDevilMansion/bin/gapsh`; `init`, the session, greeter, lock, panel, desktop icons, Explorer, Control Panel, `sshd` (`sftp-server`),
  `less`/`more`/`man`, `vim` and the kernel-test runner use full thematic paths. `initrd/ScarletDevilMansion/bin/firstlook` (our one shipped script) starts with
  `#!/ScarletDevilMansion/bin/gapsh`. `sh` stays a link to `gapsh` in `/ScarletDevilMansion/bin`, so `sh` typed in TouhouOS is TouhouOS's shell even when a
  distribution brings its own `/usr/bin/sh`. No compatibility links for old native paths.
* **The kept files on HUMANVILLAGE** keep their seven names in `/HumanVillage/.system/etc`; `etc_live_path()` (`user/libc/src/etcstore.c`) puts each back at its
  new home (`/etc` or `/Hakurei/etc`), and `etckeep` shows the live path. A kept `passwd` from before the move has its shells rewritten (`/bin/sh` becomes
  `/ScarletDevilMansion/bin/gapsh`, `/bin/NAME` and `/sbin/NAME` get the `/ScarletDevilMansion` prefix) **in `/etc/passwd` only**, with one Keine line; the kept
  copy stays as the older system wrote it, so an update that is rolled back still finds its own shells. This matters more than it looks: `sshd` refuses an
  account whose shell does not exist, so an unmigrated `passwd` would have locked every resident out of ssh. The kernel's DHCP still reads the kept
  `network.conf` on the volume directly (`/HumanVillage/.system/etc/network.conf`), unchanged.
* **The laptop's tools work with an old and a new Dell**: `remote-update.py`, `push-update.py`, `machine-watch.py`, `dell-check.py` and `run-in-guest.py` run
  commands by name (`sudo update ...`, `which runstatus`) or with paths that exist on both (`/ScarletDevilMansion/share/linux-tests`, `.../lib/kernel-tests`,
  `/HumanVillage/.system/etc`); the image checks read `Hakurei/etc/ssh/authorized_keys/` and `Hakurei/etc/update/pubkey` inside the initrd, names that did not
  change. Only docstrings changed. The update protocol names no program path.
* **Tests:** `tests/case_layout.py` (`layout`: the links, `/usr`, `/etc` and `/Hakurei/etc`, `PATH`, `which`, init's path in the log, `#!/bin/sh` and
  `#!/usr/bin/env` scripts through the fallbacks, `system()`, awk's pipes, the `execvp` default); `accounts_persist_before_the_move` in `tests/case_etc.py`
  (a volume with a `passwd` and `shadow` kept before the move: the rewrite and its log line, the kept copy untouched, the kept password logs in, a new password
  survives a restart); every test that named an old path follows (archive members `ScarletDevilMansion/bin/NAME` for the private initrds of the mcc and
  self-hosting tests, `init=/ScarletDevilMansion/bin/cat`, `/Hakurei/etc/...` for the ssh keys, trust store, update key and marker, VNC password).
  **Guards against a relapse:** `tools/build.py` stops when the image would put a file under `bin/`, `sbin/`, `usr/`, `lib/` or `lib64/`, or a file into
  `etc/` that is not one of the shared ones; `tests/host/test_layout_paths.py` (no QEMU: `python -m unittest discover -s tests/host -p test_layout_paths.py`)
  fails when a C source of the kernel or of user space names a program by a conventional path (`"/bin/...`, `"/usr/lib/...`) or reads a TouhouOS-only
  setting from `/etc`, and checks the build's tables and the initrd tree (on `a62a534` it fails: 3 failures, 2 errors).
* **Run in QEMU on 2026-11-30** (`python tools/qemu-slot.py --slots 2 -- python tests/run_all.py ...` on this branch): 197 tests in the groups the census points
  at, 196 passing: `layout`, `selftest`, `utest`, `shell`, `kshell_serial`, `accounts*`, `etc_*`, `login_*`, `lock_screen`, `autologin_option`, `power_needs_a_seat`,
  `desktop_*`, `apps_*`, `hidpi_auto_2560`, `explorer_*` (3), `notebook_paths_and_windows`, `media_gallery`, `media_panel_wallpaper`, `audio_jukebox`,
  `audio_desktop_sounds`, `jobctl*`, `js_*`, `games_selftests`, `initrd_*` (2), `license_*`, `manual`, `time_*` (2), `hwreport_reference_machine`,
  `usbstor_boot_from_stick`, `install_nvme_boots_desktop`, `install_alongside_windows`, `espgrant_*` (2), `cow_*`, `hardening_exec`, `hardening2_limits`,
  `hardening2_oom_kills_the_hog`, `hardening3_allocfail*`, `pagecache_native_copies_share_text`, `rig_*`, `linux_exec_*`, `linux_static_*`, `linux_dyn_root_rules`,
  `windows_*`, `net_*`, `net6_*`, `net2_*`, `net6apps_*`, `tls_guest_refusals`, `tls_guest_downloads`, `vnc_password_kept`, `ssh_*`, `sshclient_*`, `update_*`
  (13, the push, the jump host and the pull with its self-confirmation among them), `selfhost_*`, `mcc_corpus`, `mcc_on_guest`, `mcc_selfhost`, `mcc_kappabox`,
  `mcc_libgap`, `mld_*`. The one that fails, `ssh_forward_remote`, fails the same way on `a62a534` (built in a separate worktree): this PC's OpenSSH for Windows
  9.5 stops at its `ControlMaster` ("getsockname failed: Bad file descriptor") before it reaches the guest. Not run: `mcc_userland` (a parallel build of the
  whole userland in WSL; its change here is the archive names of the programs it puts into the initrd, the same helper the other mcc tests use) and the
  rest of the suite (the lead's run). Host: `test_layout_paths.py` (on Windows and in WSL), `test_push_update.py`, `test_remote_update.py`,
  `test_run_in_guest.py`, `test_inflate_tools.py`, `test_serve_update.py`.
* **The census** (the starting commit `a62a534`, every mention of `/bin`, `/sbin`, `/usr`, `/etc`, `/lib`, `/lib64` outside binary files, classified by a script
  and checked by hand where it mattered): about 1290 mentions; about 540 moved with TouhouOS (200 in C sources, 110 in tests, 65 in manual pages, 140 in docs, 20 in the initrd and tools),
  about 260 are shared files that stay in `/etc`, about 480 belong to a Linux distribution (the Linux root's own `/bin/ls`, `/usr/bin/python3`, the oracle and
  its golden files: untouched), about 15 are the host's (WSL's `/usr/include`, OVMF). What surprised: the initrd had a script in `initrd/bin` (`firstlook`,
  which would now have landed in `/usr/bin` through the link); about 35 manual-page examples said `/Hakurei/etc/passwd` and friends (true only while `/etc`
  was a link); the Control Panel said the host name was kept in `/Hakurei/etc/hostname`; the Explorer built `/bin/NAME` in a 32-byte buffer (the new path did not
  fit: 64 now); `sshd`'s shell check above; `mmake` ran its recipes through `/bin/sh`; `selfhost.mk` installed to `/bin`.

**Left for phase 1B** (not touched here, by the brief): the Linux root (`/linux`, `kernel/linux/root.c`, the Linux part of `user/bin/kappabox/linux.c`,
`tools/make-linux-root.py`, whose comment still says the real `resolv.conf` is `/Hakurei/etc/resolv.conf`: it is `/etc/resolv.conf` now), COMPAT.md and
LINUX.md's descriptions of it, and the questions of rule 4 that only an installed distribution answers (`/etc/services` and `/etc/protocols` are read by the
C library when present and would be the distribution's; its `/etc/ssh/ssh_config` is not read by TouhouOS's `ssh`, which reads `/Hakurei/etc/ssh/ssh_config`).

## State: phase 1B (2026-11-30, branch `agent/unify-linux`)

**Done in QEMU; not yet on the Dell.** The Linux distribution is in the system's own root: `linuxroot FILE.tar[.gz]` unpacks it into `/`, a Linux program runs in
the real root like any other, and `linuxroot -d` takes away exactly what was unpacked.

* **`linuxroot`** (`user/bin/kappabox/linux.c`, with a tar reader of its own, because the rules are decided member by member) reads the archive twice. The first pass
  writes nothing: it refuses an archive that is not laid out with merged `/usr` (`bin`, `sbin`, `lib`, `lib64` must be links to `usr/bin` ... as the system's are, and
  `bin` must be there; `bin/` as a directory is "not laid out with merged /usr (bin is a directory in it) ... nothing was written") and reads the archive's `passwd` and
  `group`. The second writes `usr/`, `var/`, `opt/`, `srv/`, `etc/` but for the shared files of rule 4 (`passwd`, `group`, `shadow`, `gshadow`, `hostname`, `hosts`,
  `resolv.conf`, `motd`, `os-release`), and a link at the top into `usr/` (`lib32`); everything else is never written, and the summary names it. A file that is there
  already is kept with a line, except the two fallbacks of rule 3, which the distribution's own `/usr/bin/sh` and `/usr/bin/env` replace; nothing is written through a
  symbolic link; device nodes and pipes are skipped with a line; a hard link in the archive becomes a hard link (the tar applet made a copy), and only to a file of
  the same archive. **Setuid and setgid bits are dropped**, counted in the last line.
* **Accounts**: the archive's system accounts (ids below 1000 other than root, and `nobody`/`nogroup`) are added where name and id are both free, checked by
  `etc_validate` and written by a new `etc_commit_ram` (`user/libc/src/etcstore.c`, the small change in libgap the brief allowed): the live file only. A user whose group id
  is a TouhouOS group of another name is skipped as well, so no account of the distribution lands in `shrine`; an added group keeps only the members that came with
  the distribution; a file whose owner's id does not mean the same account on both sides belongs to root. **Never kept on HUMANVILLAGE**: every copy `etc_commit` and
  `etc_save` keep on the volume leaves out the accounts the manifest lists (`without_ram_accounts`), so `adduser`, `passwd` or `etckeep save` while a distribution is
  installed keep TouhouOS's people only (tested). (Since 2026-12-01 by id, not by the manifest: the volume keeps root and uids 1000 to 59999 only, whatever wrote
  the live file; see phase 4's state below.) `tools/make-linux-root.py` now puts the system accounts of the machine it runs on into the archive (root and the ids
  below 1000; never its people, nor them as members of a group) instead of a copy of TouhouOS's people. With the WSL Ubuntu 24.04 the default root and the Python root
  add the same 26 users (`daemon bin sys sync games man lp mail news uucp proxy www-data backup list irc _apt nobody systemd-network systemd-timesync dhcpcd messagebus
  syslog systemd-resolve uuidd landscape polkitd`) and 53 groups, and skip one: **`users` (gid 100 is `shrine`'s)**.
* **The manifest** `/var/lib/touhouos/linuxroot.manifest` (text, written line by line as the files are, so a run that is cut short still lists what it wrote):
  `# linuxroot manifest 1`, `archive PATH`, `time SECONDS`, `dir PATH` (a directory linuxroot made: never `/usr`, `/etc`, `/var`), `file PATH` (a hard link too),
  `link PATH`, `fallback PATH` (a fallback the distribution replaced), `group NAME GID`, `user NAME UID`, and last `done FILES LINKS DIRS USERS GROUPS`. The path is
  the rest of the line, so it may hold spaces; a member whose name holds a newline is never unpacked. `linuxroot` alone reads it ("a Linux distribution is installed in
  / from ARCHIVE (time): N files and links, M directories, U users and G groups added").
* **`linuxroot -d`** removes the files and links the manifest lists (newest first), takes the accounts out by name and id (a user's shadow line goes with its passwd
  line), puts the fallbacks back, removes the manifest and then the directories it made, deepest first, keeping and naming one that holds something it did not unpack;
  it refuses to remove any path outside the places a distribution is unpacked to, whatever the manifest says. If the accounts cannot be taken out, the manifest stays and
  `-d` can be run again. **While a program of the distribution still runs**, `-d` goes ahead, as a package removal does on Linux: tested with a dash that runs a
  `sleep`, both keep what they have mapped and end normally (`sleep-ended-with=0`), and the next program of the distribution is not found. The alternative, refusing,
  would need a native program to know which processes have the distribution's files mapped, and the native `/proc` does not say.
* **A Linux program in the real root.** `linux_exec_root` gives no root of its own when nothing is mounted on `/linux`, the working-directory rule only acts when a root
  changes, `/proc/mounts` and `/proc/PID/root` only treat `/linux` specially for a process that has a root (`kernel/linux/root.c` got a comment that says so). Two things the
  tree on `/linux` had given Linux programs had to come with them, both found by the Python corpus against a real Linux: **`/tmp` and `/home` are directories to a Linux
  program** (they are links in the real root, to `/BambooForest` and `/HumanVillage`; the overlay of the old tree showed `/tmp` as the directory itself, because SQLite and
  Python resolve every component of a path: with the link visible, `os.path.realpath` gave `/BambooForest/wk/x` where `getcwd` said `/tmp/wk`, and tarfile's data filter
  refused every member as "outside the destination"). `resolve()` in `kernel/fs/vfs.c` follows the two links at the top even where a link itself is asked for (`lstat`,
  `readlink`) when the lookup is a Linux process's in the real root (`is_shared_place`; since 2026-12-01 `vfs_readdir` follows the same rule, so `getdents` of `/` says
  `DT_DIR` for them too, as `lstat` does: review finding F14, test `vfs_conformance_root_listing_agrees_with_lstat`), and `path_canonical` in `kernel/sys/exec.c` leaves the two names as written, so
  `/proc/self/exe` and the names in maps say `/tmp/...` whichever personality started the program; native programs see the links as before. And **`/run`** exists: the
  kernel makes it with the other machine directories (`kernel/fs/layout.c`, one line; the old tree brought its own, and Python's `os` script looks at it). A canonical
  `getcwd` (Linux's own rule) was tried first and dropped: the stored outputs of `glibc_dir` and `dyn_dir` say `getcwd: /tmp/lnx_dir_test`, and with `/tmp` a directory
  to Linux programs the path a directory was entered by is the canonical one there. **The `/linux` mount of a read-only ext4 disk keeps its behaviour**: `linuxroot` says
  it is mounted, refuses to install a distribution while it is, and `-d` refuses on it with the old message.
* **Where the root comes from on the Dell**: by hand. The archive waits on the Human Village volume (`/HumanVillage/linux-root.tar`) and `sudo linuxroot
  /HumanVillage/linux-root.tar` installs it, once per start, when a Linux program is wanted; nothing starts it by itself (no code ever did: "the first time a Linux program
  is wanted" was always the owner typing it). Unpacking straight from the FAT volume is what `linux_dyn_linuxroot_rules` does.
* **`PATH` across personalities: what was seen.** The native shell's `PATH` is `/ScarletDevilMansion/bin:/ScarletDevilMansion/sbin:/usr/bin:/usr/sbin`, and every Linux
  program started from it inherits that, exactly (`bash -c 'echo "$PATH"'` prints it). So a `bash` typed in the native shell finds TouhouOS's `ls`, and since `/bin/sh`
  is the distribution's dash now, so does every `#!/bin/sh` script the native shell starts: its `uname -s` prints Gensokyo and its `/bin/uname -s` Linux (the same script
  under `env -i PATH=/usr/bin:/bin` prints Linux twice). Two tests met it while being converted: the procps test's shell would have found TouhouOS's `pidof`, `sleep`
  and `pkill` before procps's, and the old `#!/bin/sh` test of `linux_exec` (whose `uname -s` printed Linux in the tree on `/linux`) would print Gensokyo. The stored
  outputs of a real Linux are not affected: the oracle's scripts and the Python and gcc runs set their own `PATH`, and the C program that runs a shell (`dyn_spawn`:
  `tr`, `wc`) prints the same with TouhouOS's tools. Nothing was changed: the tests of the distribution's own tools now give their shell the `PATH` a Linux login has
  (`env PATH=/usr/bin:/bin`), and `linux_dyn_one_tree` pins the behaviour (native `ls` TouhouOS's, `ls` in a bash with a Linux `PATH` the distribution's, a bash started
  from the native shell with TouhouOS's). The fix, if one is wanted, has a natural place: the native shell could start a program whose file is a Linux one with `/usr/bin` first, which is the
  smallest rule that gives `bash` the distribution's tools without changing what the native shell finds; it needs a real script that breaks to decide it. (Decided
  on 2026-12-01 after phase 4's `dpkg -i` case: the kernel reorders `PATH` at every change of personality, the one exception to rule 5.)
* **Tests** (`python tools/qemu-slot.py --slots 2 -- python tests/run_all.py ...`; the runs are the last item of this list).
  - `linux_dyn_linuxroot_rules` (new; no WSL: a small distribution made by the test and kept on a HUMANVILLAGE volume): the refusal of an archive without merged
    `/usr`, nothing written; every rule of the unpacking (modes, a hard link, a long name, a link at the top, the fallbacks replaced, setuid and setgid dropped, a device
    node skipped, the shared files, TouhouOS's settings and everything outside the distribution's places untouched); accounts added and skipped with their reasons,
    group members and owners; the manifest; `adduser` and `etckeep save` keep no distribution account on the volume; `-d` leaves the system exactly as it was (a
    listing of `/`, `/usr`, `/etc`, `/var` and more, and the shared files byte for byte), keeping and naming a directory with a file of someone else's.
  - `linux_dyn_root_rules` (rewritten): `root_paths.c` prints the rules of the one tree; a native path from a Linux program; a second distribution refused; `-d` while
    a program runs. `linux_dyn_one_tree` (new): `bash` by name, a file bash writes in `~` read by the native `cat` and the reverse, `ls` and `PATH` as above, a
    `#!/bin/sh` script run by dash. `linux_py_first_program`: `python3` typed in the native shell is `/usr/bin/python3`, a file Python writes in `~` is the native
    `cat`'s, glibc reads the merged accounts.
  - Converted, the stored outputs of a real Linux unchanged: `linux_dyn_*`, `linux_exec_*` (the overlay tests became tests of the unified rules: `/usr` is the same
    directory for a native tool, `#!/bin/sh` is dash for everyone, shown by the shell reading its own `/proc/self/stat`), `linux_proc_*`, `linux_py_*`, `pagecache_*`.
    `tests/linux/scripts/sh_env.sh` reads the identity from `/usr/lib/os-release` (Ubuntu's `/etc/os-release` is a link to it, so the stored output did not change:
    the oracle says "same").
  - **Runs** (QEMU on this branch, 2026-11-30, with the last kernel change): `linux_,cow_linux,pagecache_linux,pagecache_python,pagecache_text_busy_linux,
    hardening2_oom_kills_a_linux,ext4_linux_root,manual`, 63 tests (every Linux test of the suite: the static and dynamic oracle tests, bash and the coreutils, the
    Python corpus, gcc, the ext4 disk root), passed but for two that were then fixed and passed run again: the rules test still counted `/run` among the paths never
    written, and `linuxroot(8)`'s description was longer than patchouli allows. Before the kernel change, also `layout`, `accounts_persist_*` (3) and `etc_*` (5),
    for `etcstore`. One run of the rules test once timed out at QEMU's start (an empty serial log after 4 s, the PC busy with other guests) and passed alone. Host:
    `tests/host/test_layout_paths.py`; `ORACLE_ONLY=sh_env python3 tools/linux-oracle.py --check` in WSL ("same"). **Measured:** unpacking the default root (19.5
    MB, 92 files written, 6 shared ones left out) takes 0.3 s, the Python root (41 MB) 2.7 s, the gcc root (74 MB) 6.2 s, both passes counted; `python3 -c pass`
    0.16 s with the page cache.
* **`tools/dell-check.py`**: the root stage checks the unified root (`ls /` shows the thematic directories, `/usr/lib/os-release` is Ubuntu's and `/etc/os-release`
  TouhouOS's, the manifest is complete, `bash` typed by name, the accounts in `/etc/passwd` and not in the copy kept on the volume) and says in capitals when the machine
  runs a build from before 1B (it then runs the old checks); the Python and gcc stages remove the root stage's distribution with `-d` instead of asking for a restart.
* **Not done, or found on the way:** `etckeep status` said "kept, but the live file differs" for `passwd`, `group` and `shadow` while a distribution is installed,
  which was true but alarming (since 2026-12-01 it compares without the RAM-only accounts and says how many there are). `getcwd` gives the path a directory was entered by, as before 1B: after `cd /bin` a Linux
  program's `getcwd` says `/bin` where Linux says `/usr/bin` (the shared places are the exception that matters, see above). The other top-level links of the merged
  `/usr` are links to Linux programs too, as on Ubuntu. A Linux `rm /tmp` as root would remove the native link (Linux would refuse a directory); nothing does that.
  `kernel/include/process.h` described `Process.root` as "the tmpfs mounted on /linux" (corrected on 2026-12-01).
* **After the review** ([reviews/2026-12-01-unify.md](reviews/2026-12-01-unify.md); fixed on 2026-12-01 in `agent/apt-recon`, its expected-to-fail tests now
  ordinary ones): `etc/NAME.new` is never unpacked (shared, like the files beside it) and `etc_write_atomic` makes `NAME.new` anew with `O_EXCL | O_NOFOLLOW`
  after removing what is there (F1, F6: a planted link gave root's account merge a target of the archive's choosing); `-d` walks to every path without
  following a link and leaves what lies behind one alone (F5); at the top only `NAME -> usr/NAME` links are written, `usr var opt srv etc` only as directories
  (F8: `media`, `opt -> /ScarletDevilMansion`); a hard link to its own name is the file itself, a hard link is looked at before its path is cleared, no copy
  replaces a failed link (F7); an archive without its end-of-archive block or its gzip trailer is refused before anything is written (F9); a name the kernel
  cannot take is skipped with a line (F10); an archive path with a newline is refused (F11); a failed shell migration is logged (F12); a shadow line goes
  with the passwd line of its name, not with the name alone (F15); no account is added with gid 0 (F16); `add_accounts` writes `shadow` before `passwd`. The
  shells: the lead's rule (F3, F4) is in [PERSISTENT_ETC.md](PERSISTENT_ETC.md). Open: F2 (sshd and an added account's key), F13 (sshd's `/var/run`), F14
  (`getdents` of the shared places).

## State: phase 2 (2026-12-01, branch `agent/windows-view`)

**Done in QEMU; not yet on the Dell.** A Windows program sees the one tree as drive C: ([WINDOWS.md](WINDOWS.md), "Phase 2: the Windows view").

* **The mapping is winrun's** (`user/bin/winrun/paths.c`, rule 5: spelling in user space): `C:\` is `/`; `C:\Users` is `/HumanVillage`, `C:\Windows`
  `/ScarletDevilMansion/windows`, `C:\ProgramData` `/ScarletDevilMansion/windows/ProgramData`, `C:\Program Files` and `C:\Program Files (x86)` `/opt/program-files` and
  `/opt/program-files-x86`; everything else is the native path with backslashes, and a native path given to a Windows call is a rooted Windows path that names the same
  file. `GetFullPathName`, the current directory, `GetModuleFileName` and the search functions speak Windows paths; `NUL`, `CON`, `CONIN$`, `CONOUT$` are devices (only
  as bare names, as on Windows 11), the ports are missing; the profile's and the system's variables (`USERPROFILE`, `APPDATA`, `LOCALAPPDATA`, `TEMP`, `PROGRAMDATA`,
  `SystemRoot` ...) and the known folders (`SHGetKnownFolderPath`, `SHGetFolderPath`) put Desktop, Documents, Downloads, AppData and Temp in the home, where `AppData`
  is a real directory beside `~/.config`.
* **Names Windows cannot write** are shown at U+F000 plus the character and turned back on the way in; **dot names are hidden**.
* **The case-insensitive lookup is the kernel's** (rule 5: meaning in the kernel): `SYS_namecase` (88) marks the calling process, and `kernel/fs/vfs.c` (`dir_lookup`
  for every component, the parent lookup's last name in `resolve`) then takes the exact name first and the one name that differs only in ASCII case after it; two such
  names and no exact one are `ENOTUNIQ` (76, new in `shared/abi.h`). **Touched in the kernel:** `kernel/fs/vfs.c` (the lookup path only: `folds_case`,
  `ascii_casecmp`, `fold_lookup`, `dir_lookup`, the `want_parent` branch of `resolve`; `vfs_open_root`'s `O_CREAT` branch and `vfs_link` are not touched: the first
  lookup of an open with `O_CREAT` already goes through `dir_lookup`), `kernel/sys/syscalls.c` (`sys_namecase`, one table entry), `kernel/include/process.h`
  (`Process.nocase`), `kernel/sys/process.c` (fork copies it), `kernel/sys/exec.c` (execve clears it), `shared/syscall.h`, `shared/abi.h`, and `kernel/fs/layout.c`
  (`/ScarletDevilMansion/windows`, its `system32` and `ProgramData`; not `/opt`, which stays a distribution's: phase 1B's test counts it among what `linuxroot` makes).
* **Done when, as the plan says it:** `windows_view_one_tree`: a Windows program writes `C:\Users\NAME\x.txt` and the native `cat ~/x.txt` reads it;
  `CreateFile("README.TXT")` finds `readme.TXT` only where it is the one candidate (two are error 2, an exact one wins); `windows_view_paths`: `paths.exe`
  prints on TouhouOS what it prints on this PC's Windows 11; the earlier test programs still print what they print there (all nine `windows_` tests pass).
* **Found on the way:** on Windows 11 a reserved name is a device only bare (`nul`; `NUL.txt` and `C:\dir\aux` are files, which older Windows treated as devices);
  `GetSystemDirectory` says `system32` in lower case, so the native directory is spelt that way; `CONOUT$` writes to the console, not to a redirected standard output,
  so the comparison runs with the output in a file on both systems; `GetFullPathName("C:")` is the current directory without a backslash; an unknown known-folder id
  is `0x80070002`, an unknown CSIDL `0x80070057`.
* **Renames** (`MoveFile`, `MoveFileEx`) follow Windows 11 (`moves.exe` prints the same text): a rename that changes only the case of a name goes through a
  temporary name, because the folded lookup would otherwise find the existing name for the target.
* **Host tests** of the mapping (`tests/host/test_winrun.py`, `WindowsView`, under the sanitizers): Windows 11's 25 `GetFullPathName` cases, both directions, every
  byte value in a name, random round trips and random input.
* **Not yet:** Unicode case folding beyond ASCII (Windows folds all of it; ext4's `casefold`, phase 3c, would answer it in the filesystem), other drive letters,
  `PATH` in Windows form, `C:\Program Files` before `/opt/program-files` exists, a Windows program starting another. A native directory at the top named like a
  redirection (`/windows`) is out of a Windows program's reach.

## State: phase 3a (2026-11-30, branch `agent/ext4-write`)

**ext4 writes volumes without a journal** ([EXT4.md](EXT4.md), "Writing"): `kernel/fs/ext4_write.c` beside the reader, built for the host too. `mount -t ext4 -o rw` by root, on a device the block layer lets write,
of a volume whose every feature the writer takes (what `mkfs.ext4 -O ^has_journal` makes, with or without `metadata_csum`, 64-bit descriptors and `flex_bg`, with `meta_bg`; 1, 2, 4 and 64 KiB blocks tested); anything else is
refused read-write with its reason and mounts read-only as before.

* **Written:** the superblock's state ("not clean" from a change to the next sync; a flusher syncs every 5 s, or after a second of quiet), counts and checksum; block and inode allocation with their bitmaps, descriptors and checksums (uninitialised groups made at first use); inodes with the four times in
  nanoseconds and their checksums; extent trees that grow, split, shrink and are kept as narrow and short as `e2fsck` wants them; linear directories and hash trees (a linear directory becomes a tree at its second block, leaves and
  index nodes split, a second index level); create, mkdir, symlink (fast and in a block), link, unlink, rmdir, rename (every case of rename(2)), write with holes, truncate, chmod, chown, utimes, sync, fsync; a file that loses its
  last name while open is freed at its last close; existing extended attributes survive every rewrite.
* **Checked:** randomized operation sequences (creates, writes with holes, truncations, renames over anything, links, removals, an open file without a name, remounts) where every answer must be the one Linux gives for the same
  operation, and after every round of 500 `e2fsck -fn` must say nothing and `debugfs` (`rdump`, `ls -l`, `stat`) must read the model back; on seven kinds of volume. The device's write stream cut at random writes: a volume
  that says "clean" is clean for `e2fsck -fn`, any other is repaired by `e2fsck -fy`. In QEMU the native tools (`cp`, `mkdir`, `mv`, `rm`, `ln -s`, `dd` of 100 MB at about 100 MB/s) write a volume that the host's `e2fsck -fn`
  calls clean and whose every change `debugfs` reads; a poweroff without `umount` leaves it clean, a power loss while a process writes leaves it "not clean". The randomized sequences also run through
  the system calls of the running kernel (a static Linux program does them on a volume mounted `-o rw`): Linux's answers, `e2fsck` clean, `debugfs` equal; the two answers that differed are the VFS's (EXT4.md, "State").
* **Not yet:** the journal (3b), case-insensitive directories (3c), the orphan list, new extended attributes, device nodes, `fallocate`. A crash in the middle of changes costs an `e2fsck` (the next `-o rw` refuses until then).

**What phase 3b needs from this:** the block cache's dirty slots are a transaction's blocks already: 3b must keep them from going home before their transaction is committed to the journal (today `e4_slot_writeback` writes a
dirty slot whenever its slot is wanted, and `ext4_sync` writes all of them), so the cache needs pinned dirty slots or a dirty set bounded by the journal's size; the commit points are there (`ext4_sync`, and the glue's flusher
every 5 s); file data is written before the metadata that points at it already (ordered mode's rule), and must reach the disk before the commit block; `cache_forget` (a freed metadata block) is where a revoke record belongs; the
superblock's `needs_recovery` replaces the "not clean" state (`mark_in_use` is where it is set today); the replay that exists in memory (`journal_replay` in ext4_core.c) becomes a replay on the disk at a read-write mount; the
orphan list (or `orphan_file`) makes an open file without a name survive a crash; and the crash test is ready: `ext4tool --cut N` ends the process at the N-th device write (`tests/host/ext4ops.py`, `crash_cuts`), and with a
journal every cut must replay to a volume `e2fsck -fn` calls clean, no `-fy` allowed.

## State: phase 4, the reconnaissance (2026-12-01, branch `agent/apt-recon`)

**dpkg and apt run in the unified root, in QEMU, from RAM.** Nothing is on a disk yet and nothing was tried on the Dell: the point was to find what phase 4 needs
before it builds the volume. Nothing was downloaded; everything comes from the Ubuntu 24.04 in WSL.

* **The root:** `tools/make-linux-root.py --apt` (`linux-root-apt.tar.gz`) is the default root plus dpkg 1.22.6 and apt 2.8 with their libraries: `dpkg`, `dpkg-deb`,
  `dpkg-query`, `dpkg-divert`, `dpkg-trigger`, `dpkg-split`, `dpkg-statoverride`, `dpkg-maintscript-helper`, `update-alternatives`, `apt`, `apt-get`, `apt-cache`,
  `apt-config`, `apt-mark`, `gpgv`, apt's `file`, `copy`, `store`, `gpgv` and `rred` methods, what dpkg runs by name (`ldconfig`, `start-stop-daemon`, `invoke-rc.d`,
  `tar`, `gzip`, `find`, `xargs`, `diff`, `cmp`, `which`), `/usr/share/dpkg` (without its `cputable` apt stops at "Error reading the CPU table"), the directories and
  empty files dpkg and apt expect, and **a dpkg database that describes exactly the archive's own packages**: `dpkg-query -S` of every file taken from the machine
  names 49 packages; `status` holds their stanzas without the dependency fields (a root of a few hundred files cannot satisfy them, and apt would call the system broken),
  `info/PKG.list` lists their files in the archive, `info/PKG.md5sums` holds the machine's checksums of those files (without them `dpkg --audit` calls every
  package broken), and `info/format` says `1`, the multiarch layout (without it dpkg looks for `libacl1.list` where the list is `libacl1:amd64.list`, and
  `dpkg --audit` calls the 28 `Multi-Arch: same` packages broken). WSL's own dpkg agrees: `dpkg --admindir=ROOT/var/lib/dpkg --audit` says nothing and
  `--verify` finds no difference in the unpacked archive (267 files, 29 MB, 12 MB compressed).
* **Test packages** (`tests/linux/deb`; `build-debs.sh` builds them with WSL's `dpkg-deb --root-owner-group` and indexes them with `dpkg-scanpackages` into a flat
  repository; nothing built is committed): `hello-gensokyo` (a program, a configuration file, maintainer scripts that say how they were called, an alternative
  its `postinst` registers with `update-alternatives` and its `prerm` takes away), `shrine-bell` (depends on it; an init script whose start writes a file,
  started from its `postinst` through `invoke-rc.d`), `suid-probe` (WSL's `id` as `/usr/bin/suid-probe`, setuid and setgid root; `dpkg -i` only) and
  `kappa-daemon` (its `postinst` adds the system user `kappad` with `useradd`; `dpkg -i` only).
* **What works** (`python tools/qemu-slot.py --slots 3 -- python tests/run_all.py linux_apt`):
  - `linux_apt_dpkg`: `dpkg -l` lists the 49 packages and `dpkg --audit` finds nothing; `dpkg -i` installs (the maintainer scripts run, the program runs, `-s`, `-L`
    and `-S` know it, `update-alternatives` makes `/usr/bin/gensokyo-greeting -> /etc/alternatives/gensokyo-greeting -> /usr/bin/hello-gensokyo` and
    `--query` says `auto`); a native `flock -F` on `/var/lib/dpkg/lock-frontend` keeps dpkg out ("locked by another process with pid N", the holder's pid,
    status 2); `dpkg -r` leaves the package in state `rc` with its configuration file and takes the alternative away, `dpkg -P` purges the rest. `suid-probe`
    is installed `6755 root:root`, and run by `daemon` through the native `sudo -u` it prints `uid=1(daemon) gid=1(daemon) groups=1(daemon)`: see 4 below.
  - `linux_apt_package_accounts_stay_in_ram`: shadow's `useradd` in a `postinst` adds a system user; the volume keeps none (see 8 below).
  - `linux_apt_install`: a `policy-rc.d` that exits 101 and a `deb [trusted=yes] file:/tmp/apt/repo ./` source; `apt-get update`, `apt-cache policy` and `depends`; a
    native `flock -F` keeps `apt-get` out ("Could not get lock /var/lib/dpkg/lock-frontend. It is held by process N", status 100); `apt-get install -y shrine-bell`
    pulls in `hello-gensokyo`, runs both packages' scripts, and `invoke-rc.d` says "policy-rc.d denied execution of start." (the service's file is never written);
    `apt-get check`, `apt-mark showauto` (the dependency is marked automatic), `apt-get remove` and `autoremove` take both away (the alternative goes with
    the `prerm`, as under dpkg).
  - `linux_apt_calls_match_linux`: `sync_file_range` against a real Linux (below).
  - **Measured** (QEMU on this PC, shared with other guests): `linuxroot` of the apt root (12 MB compressed, 49 packages' files) 3 to 6.6 s; `dpkg -i` of
    `hello-gensokyo` 0.8 s; `apt-get update` from the local source 1.0 to 1.2 s; `apt-get install -y` of the two packages, maintainer scripts included, 1.4 s.
  - **Runs** (2026-12-01, this branch): `linux_apt` (4), `linux_locks` (2), `review_unify` (4 pass, F2 xfail), `accounts_`, `etc_`, `shell`, `layout`, `manual`,
    `linux_dyn_` (11), `linux_exec_` (4), `linux_py_first_program`: all pass; after the two decisions below (items 4 and 8) `linux_apt`, `accounts_`, `etc_`,
    `review_unify`, `linux_dyn_linuxroot_rules` and `linux_exec_` again: 24 tests, none failed, F2 expected. Not run here: the rest of the suite and anything on
    the Dell.
* **Fixed on the way:**
  - **File locks.** Every lock call of the Linux personality used to succeed, so two package tools at once would both have held the database. `kernel/fs/filelock.c`
    is one table for the record, open-file and `flock` locks of both personalities (rule 5), described in COMPAT.md, "File locks"; the native side got `fcntl`
    locks, `flock(2)`, the `flock` command and `/proc/locks`. `linux_locks_match_linux` (58 lines equal to a real Linux's) and `linux_locks_one_table_for_both`.
  - **`sync_file_range`** (277): dpkg calls it for every file it unpacks and ignores the answer (it was `ENOSYS`, the only call of dpkg's and apt's that the kernel
    log named); the answers are Linux's (`linux_apt_calls_match_linux`, `tests/linux/src/apt_calls.c`), and then it is a hint, as `fsync` is today.
  - **The native shell's `-c`** skips a `--` after it, as POSIX `sh` does: `dpkg-query` runs its pager as `sh -c -- CMD`, `sh` found by name, and the native shell
    took `--` for the command ("--: command not found").
  - The root itself: `ldconfig` and `start-stop-daemon` (dpkg refuses to start without them in `PATH`), the CPU table, `info/format`.
* **The `PATH` question, the case it waited for, and the owner's answer.** Started from the native shell, `dpkg -i` failed: `dpkg-deb` runs `tar` by name with GNU
  options and found TouhouOS's ("tar: unknown option '--warning=no-timestamp'"), and every `sh -c` of dpkg's was the native shell. With the `PATH` of a Linux login
  (`env PATH=/usr/sbin:/usr/bin:/sbin:/bin dpkg -i ...`) everything worked, and `apt-get` worked from the native shell as it was, because apt gives dpkg a `PATH` of
  its own (`DPkg::Path`). The owner decided on 2026-12-01 that the kernel reorders `PATH` at a change of personality (rule 5's one exception, above; branch
  `agent/path-reorder`): `dpkg -i` typed in the native shell now works (`linux_apt_dpkg`), and `linux_dyn_path_follows_the_personality` pins the rule.
* **What phase 4 still needs**, in the order it would bite:
  1. **The root on disk.** Whatever apt installs lives in RAM, the dpkg database with it, and is gone at the next start: this is phase 4's "done when".
  2. **An `fsync` that means something** (ext4-journal's work). dpkg writes every file as `NAME.dpkg-new`, syncs it and renames it, and rewrites `status` the same
     way; with today's hints a crash during an install on disk can leave a database that disagrees with the files. It needs the journal of 3b as well.
  3. **A base made of packages, not of files.** The database here is an approximation (the archive's packages without their dependency fields). A root for phase 4
     should be the whole closure of `apt` and the essential set (what `debootstrap --variant=minbase` installs) with its database as it is, so that `apt-get check`
     means something and a package that depends on `libc6 (>= 2.34)` or `perl-base` resolves. Real packages' maintainer scripts lean on Perl (`debconf`,
     `deb-systemd-helper`, `deb-systemd-invoke`) and `adduser`; only `update-alternatives` is in this root. Ubuntu's links `/var/run -> /run` and
     `/var/lock -> /run/lock` (from `base-files`) are missing too; init scripts keep their pid files there.
  4. **Setuid: decided (the lead, 2026-12-01, from the plan the owner approved).** `linuxroot` drops the setuid and setgid bits, but dpkg sets a package's modes
     itself, both bits included, and the kernel honoured them for a Linux image: `linux_apt_dpkg` installed WSL's `id` setuid root with `dpkg -i`, and run by
     `daemon` it said `euid=0(root)`. **Until phase 4 the kernel honours neither bit for a program it starts under the Linux personality**, however the file got
     its mode (dpkg, `cp`, `linuxroot`): the credential step of `execve` (`kernel/sys/exec.c`) clears both from the mode it acts on when the file chose the Linux
     personality, so the ids stay the caller's and `AT_SECURE` is 0. TouhouOS's own set-id programs (`eiki`/`sudo`, `su`, `passwd`, `pwcheck`) are native and
     stay as they are. The file keeps its mode (`stat` says 6755). Tested by `linux_apt_dpkg`: `/usr/bin/suid-probe` (WSL's `id`, setuid and setgid root), run
     by `daemon` through the native `sudo -u`, prints `uid=1(daemon) gid=1(daemon) groups=1(daemon)`. Phase 4 lifts this once the credential calls of the
     distribution's `su`, `sudo` and `passwd` are tested.
  5. **Signed repositories and the network.** Only a `[trusted=yes]` `file:` source was used. A mirror needs apt's `http` method (not in this root), `gpgv` with
     Ubuntu's archive keyring (`/usr/share/keyrings`, `/etc/apt/trusted.gpg.d`), the CA certificates for `https`, and memory: the indexes of `main` and `universe`
     are tens of MB, parsed into `/var/lib/apt/lists` and apt's caches.
  6. **Services.** There is no init system for a package's services and no runlevel or `utmp`: `invoke-rc.d` says it "could not determine current runlevel" and asks
     `policy-rc.d` anyway, which is what keeps this working. Whether a package's services ever start (a small service runner, or never) is phase 4's decision.
  7. **Noise.** apt ends its methods with `SIGINT` when it is done with them, and the kernel logs "[Eiki] '...' (pid N) was exorcised by signal 2" on the console for
     each, as for any process a signal ends (`SIGPIPE` is already exempt). A Linux program that its parent ends with `SIGINT` or `SIGTERM` is ordinary.
  8. **Rule 4 against package scripts: the accounts decided (the lead, 2026-12-01).** `linuxroot` never writes the shared files, but a package's maintainer
     scripts run as root with the distribution's own tools: `useradd` (from `adduser --system` in a `postinst`) edits `/etc/passwd`, `group` and `shadow` itself,
     with its own lock and temporary files (`/etc/.pwd.lock`, `/etc/passwd.lock`, `/etc/passwd+`, the backups `/etc/passwd-` ...), and Ubuntu's `resolvconf` or
     `systemd-resolved` turn `/etc/resolv.conf` into a link. Such an account was not in the manifest, so the next `adduser` would have kept it on the volume.
     **The copies etcstore keeps on HUMANVILLAGE now hold root and uids 1000 to 59999 only** (groups: root's, that range, and TouhouOS's seat group `shrine`;
     shadow: the lines of the users kept); every other account lives in RAM only, wherever it came from. This replaces matching the manifest by name
     (`without_ram_accounts` in `user/libc/src/etcstore.c`; `etc_volume_text()` in `etcstore.h` says what the volume keeps, for `etckeep`). The apt root carries
     shadow's `useradd`, `groupadd`, `userdel`, `groupdel`, `/etc/login.defs` and `/etc/default/useradd`; `linux_apt_package_accounts_stay_in_ram`: the test
     package `kappa-daemon` adds `kappad` from its `postinst`, then `adduser` adds a resident, and the kept `passwd`, `group` and `shadow` hold no system account
     while the live files keep `kappad`. shadow's `useradd` works on TouhouOS as it is (its `lckpwdf` record lock, its hard-link lock file, `passwd+` and the
     rename): it made `kappad:x:999:989::/nonexistent:/usr/sbin/nologin`, warning only that `/usr/sbin/nologin` is not in this root. The volume then kept
     `root reimu marisa sakuya sumireko youmu` and nothing else. `resolv.conf` as a link stays open.
  9. **`os-release`:** nothing in these runs asked for `ID_LIKE`; the question stays open.

## State: phase 4, the root on disk (2026-12-01, branch `agent/phase4-root`)

**Done in QEMU: an `apt install` survives a restart, and the volume passes `e2fsck` after it.** Nothing was tried on the Dell (that is phase 5, with the owner's go).

* **The volume, and why it is named so.** The distribution lives on **OUTSIDEWORLD**: a partition of an internal disk (virtio, SATA, NVMe; never a USB stick, never
  a disk without a partition table) whose GPT entry has the type "Linux filesystem data" (`0FC63DAF-...`) **and** the name `OUTSIDEWORLD`, holding an ext4
  filesystem whose own label is `OUTSIDEWORLD` (`kernel/fs/mountpolicy.c`, `storage_mount_outside_world`). Two markers in two places, the partition table and the
  filesystem: a Linux partition of another system on the owner's disks never matches unless someone named both, and the block layer already reads both without
  writing (`BlockDev.label`, `fstype`, `fslabel`). The first one found is used and a second is named in a line; `nooutsideworld` on the kernel command line skips
  it. The name is the Linux personality's own in the kernel log ("Outside World": the distribution comes from outside Gensokyo), with the shape of HUMANVILLAGE,
  the people's volume; both fit a GPT name and an ext4 label (16 bytes). It is mounted on `/OutsideWorld`, a thematic name, since the mount point is TouhouOS's.
* **The boot order.** The signed initrd stays the base: the kernel lays out the RAM root, mounts HUMANVILLAGE, runs the initcalls (which register ext4), and then,
  before the initrd's files arrive, looks for OUTSIDEWORLD (one line in `kernel/main.c`). **The check is the ext4 driver's read-write mount**: a volume that is not
  clean (a crash, or a machine that lost power: `e2fsck` first), marked with errors, or has a feature the writer does not take is not used at all, nothing is
  written to it, and the system runs from RAM exactly as without one, with one line from Keine ("the OUTSIDEWORLD volume on vda2 cannot be used ...", after the
  driver's own line with the reason); a partition named OUTSIDEWORLD without that ext4 volume gets a line too. When it is used, `/usr`, `/var`, `/opt` and `/srv` of
  the RAM root become links into `/OutsideWorld` (the merged-`/usr` links `bin -> usr/bin` ... stay as they are; the two fallbacks of rule 3 move onto the volume
  when it has neither the distribution's `sh` and `env` nor ours). The initrd brings nothing below those places, only `/etc` and the thematic directories, so
  nothing of it lands on the volume. `/etc` follows when init starts (next point), then Keine's records are restored.
* **`/etc` with two owners: the volume keeps the distribution's `/etc`, and TouhouOS writes its shared files into it at every start** (`outside_world_etc` in
  `user/sbin/init.c`, before Keine's records): the volume's `etc/` becomes `/etc`; `hostname`, `hosts`, `motd`, `os-release` (and `resolv.conf`, when the kernel's
  DHCP wrote one already) are written into it from the initrd as they are; `passwd`, `group` and `shadow` are merged (`etc_merge_accounts` in etcstore): root and the
  people from the initrd, and then from the copies on HUMANVILLAGE (`etc_restore` now merges the same way instead of replacing the file), every other account from
  the volume. So every account has exactly one keeper: root and the people HUMANVILLAGE (whose copies hold nothing else since this morning's rule), the accounts of
  the distribution and of its packages' `useradd` the OUTSIDEWORLD volume, on which they outlive a restart. Why this way round: the other way (the RAM `/etc` with
  links into the volume) loses every file a package adds at the top of `/etc` (a conffile, `/etc/alternatives/...`); here every file of the distribution is on the
  volume, and the shared ones are rewritten from TouhouOS's own sources at each start, so whatever a package script wrote into them is replaced, as rule 4 wants.
* **Links, not mounts.** The VFS has no bind mounts, and one volume is mounted once, so the places are links. What that changes: `lstat("/usr")` says link, and a
  Linux program's canonical paths name the volume (`/proc/self/exe` is `/OutsideWorld/usr/bin/python3`); dpkg, apt, Python and bash do not mind (the tests). Bind
  mounts in the VFS (a `..` that knows its mount) would make `/usr` a mount point again, if a program ever minds.
* **linuxroot onto the volume** (`user/bin/kappabox/linux.c`): when `/usr` is the link to `OutsideWorld/usr`, linuxroot writes the volume's own paths
  (`/OutsideWorld/usr/bin/ls`), so `parents()` meets no link and `-d` walks real directories; the manifest is on the volume too (`/var/lib/touhouos/`), so after a
  restart `linuxroot` says what is installed ("... on the OUTSIDEWORLD volume") and `-d` removes it there. The plan's rules are decided on the path below the
  volume. The accounts it merges go into the volume's `/etc` and stay there. A link at the top (`lib32 -> usr/lib32`) would live in RAM only, so it is left out
  with a line for now; what dpkg installs is dpkg's, and `-d` leaves it (and the directories that hold it) as it always did.
* **The homes stay on HUMANVILLAGE**: the people's files, which Windows can read, apart from the distribution's.
* **How a test volume is made** (`tests/case_phase4.py`): `mkdisk` lays out a GPT disk with HUMANVILLAGE (FAT, 64 MiB) and a raw partition of type Linux
  filesystem named OUTSIDEWORLD (384 MiB); WSL's `mke2fs -t ext4 -b 4096 -O ^has_journal -L OUTSIDEWORLD -E offset=...,root_owner=0:0` makes the filesystem in place
  (what the writer of phase 3a takes); after each guest the partition is copied out and WSL's `e2fsck -fn` reads it. A way to make the volume on TouhouOS itself
  (an `mkfs.ext4` of its own, or the installer) comes later.
* **Tests** (`python tools/qemu-slot.py --slots 3 -- python tests/run_all.py phase4_`):
  - `phase4_apt_install_survives_a_restart`: the kernel takes the volume and links the places, init makes `/etc` the volume's (with `gensokyo` as the hostname and
    root in `passwd`); `linuxroot` of the apt root onto the volume (3.5 s); `apt-get update` and `apt-get install -y shrine-bell` from the local repository (2.6 s);
    poweroff; **`e2fsck -fn` clean**; restart: `hello-gensokyo` runs and reads its configuration file in `/etc`, dpkg knows both packages and `--audit` is clean, the
    distribution's accounts (`_apt`, `daemon`, `nobody`) are in `/etc/passwd` beside root and the people, `linuxroot` says it is installed on the volume, bash
    runs; `linuxroot -d` takes it off the volume again (316 files and links, 26 directories, 26 users, 53 groups; the directories that hold dpkg's files stay and
    are named), the fallbacks come back; poweroff; **`e2fsck -fn` clean** again.
  - `phase4_unclean_volume_leaves_ram`: a guest is stopped while it writes to the volume (no sync): the next start says it cannot use it and runs with `/usr` and
    `/etc` in RAM, the fallbacks in place; a partition named OUTSIDEWORLD that holds no ext4 volume of that label is not used either, with its line.
  - Also in `phase4_apt_install_survives_a_restart`: a resident added before the restart (`adduser`) is kept on HUMANVILLAGE (whose copy holds no system account)
    and comes back from there, the distribution's accounts and their shadow lines from the volume, through `etc_restore`'s merge.
  - **Runs** (QEMU, 2026-12-01): `phase4_` with `etc_`, `accounts_`, `review_unify`, `linux_dyn_linuxroot_rules`, `linux_dyn_one_tree`, `linux_dyn_root_rules`,
    `linux_apt`, `layout` and `shell` (nothing changes without the volume): 28 tests, none failed; `manual` after the page changes. Measured: `linuxroot` of the apt
    root onto the volume 3.0 to 3.5 s, `apt-get install -y shrine-bell` onto it 2.6 to 2.8 s, the whole test with its three starts and two `e2fsck` runs 77 to 160 s.
* **What the ext4 writer did** (ext4-journal is fixing it at the same time, from its review: failures in the middle of an operation can leave a "clean" volume that
  `e2fsck` rejects): in these runs nothing failed in the middle, and `e2fsck -fn` found nothing after a `linuxroot` of 289 files, an `apt-get` install with its
  maintainer scripts and dpkg's renames, and a `-d` of 316 entries. A power cut while writing leaves the volume "not clean", and the next start leaves it alone,
  which is the safe side: without the journal of 3b a crash costs an `e2fsck` on another machine before the distribution is back.
* **Not yet:** the journal (3b), so a crash means `e2fsck` elsewhere; an `e2fsck` and an `mkfs.ext4` of TouhouOS's own; links at the top of the distribution;
  bind mounts; the moment between the old `/etc` going and the link coming, in which a DHCP write of `resolv.conf` would be lost (the next renewal writes it again);
  `etckeep` compares the copies on HUMANVILLAGE with the live files as before (the distribution's accounts count as RAM-only there, which they are not with the volume);
  the Dell (phase 5). (The links at the top, the bind mounts, `resolv.conf` and etckeep's wording were done the same evening: "State: bind mounts" below.)

## State: phase 3b (2026-12-01, branch `agent/ext4-journal`)

**ext4 writes journaled volumes through their journal** ([EXT4.md](EXT4.md), "The journal, written"): `kernel/fs/ext4_journal.c` beside the writer, built for the host too. `mount -t ext4 -o rw` now takes what
`mkfs.ext4` makes by default (`has_journal`, `metadata_csum`, `64bit` ...); a crash at any write costs nothing but the changes after the last commit.

* **Done:** the list phase 3a left. Dirty metadata blocks are the running transaction's (a dirty slot, or the transaction's own table once its slot is wanted): nothing reaches its place before the commit. Commits at
  `sync(2)`, `fsync`/`fdatasync`, the flusher's sync (5 s, or a second of quiet), the unmount, and before an operation when the transaction passes a quarter of the journal; each commit is checkpointed and the journal
  emptied before it returns (four flushes), so no revoke record is ever needed (the replay honours Linux's). Ordered mode (data at `write()`, flushed before the commit block; blocks freed in the running transaction
  not reused before its commit). `needs_recovery` from the read-write mount to the unmount instead of "not clean"; the replay written to the disk by a read-write mount; the orphan list (an open file without a name
  survives a crash: the next mount or `e2fsck` frees it). The journal gets checksums v3 and 64-bit tags as Linux gives them.
* **Linux's `fsync` and `fdatasync`** call the file's `VNodeOps.sync` (`kernel/linux/fsops.c`, `lnx_fsync`; the two table entries in `syscall.c`): an ext4 commit, FAT's write-back of the file; EBADF and EINVAL as Linux.
* **The review of 2026-12-01** (`docs/reviews/2026-12-01-ext4.md`) found the writer calling a volume clean after an operation failed halfway (one bad read or allocation: 69 of 1967 read faults on a
  2 GiB volume). Fixed by an error state: damage noticed, or a call that fails after its first change, marks the volume with errors and stops all writing; with the journal the running
  transaction is dropped, so the disk stays at the last commit (consistent) and the failed operation leaves no trace. Also: extent roots checked (a memory overrun on a damaged inode), hash-tree
  directories listed in hash order (names came twice when a leaf split during a listing), an idle volume is left alone (QEMU counts no device write in ten idle seconds, also while a removed
  file is held open: the flusher used to rewrite the superblock every second then), and the flusher now commits journaled volumes by itself. The review's 15 host tests pass, and its
  sweeps, run again (12 065 injected faults, and 1162 more on a journaled volume, where they first found six no-memory paths of the journal itself, now fixed), leave no volume called
  clean that `e2fsck -fn` rejects. Its F7, F14 and F16 are the VFS's and the Linux personality's (vfs-conformance).
* **Checked:** every crash cut replays, by Linux's `e2fsck -E journal_only` and by this driver's mount, to a volume that `e2fsck -fn` calls clean **with no repair**, and whose metadata is the model's at the last commit
  (host tests `JournalWrite`; hundreds of cuts by hand on 4 KiB and 1 KiB volumes, with and without checksums, 32-bit, the smallest journal); randomized sequences on journaled volumes match Linux and pass `e2fsck -fn`
  after every unmount; a journal that e2fsprogs wrote is replayed on the disk exactly as `e2fsck` recovers it; a copy this driver had to escape (a bitmap beginning with the journal's magic) comes back
  whole from both replays. QEMU: power loss while writing, replayed by the next mount and by `e2fsck`; a Linux `dd conv=fsync` survives the power going right after it; the randomized run through the
  system calls on a journaled volume; all 17 `ext4_` tests pass together on the final code.
* **Not yet:** lazy checkpointing (each commit writes metadata twice and flushes four times: simple and safe, not fast for an `fsync` storm); `orphan_file`, fast commits, asynchronous commits; a transaction larger
  than the journal is written without it (logged; a crash then costs an `e2fsck`); nothing of phase 3b ran on the Dell, and no Linux kernel has mounted a volume this driver wrote (e2fsprogs only).

**What phase 4 needs from this:** a volume for the root made by `mkfs.ext4` with its defaults is now writable and crash-safe; `dpkg`'s `fsync` storms work but cost four flushes each (lazy checkpointing is the
remedy if it hurts); the three VFS differences the guest runs found (EXT4.md, "State" of phase 3a) are worth fixing before `apt` runs.

## State: bind mounts (2026-12-01, branch `agent/bind-mounts`)

**`/usr`, `/var`, `/opt`, `/srv` and `/etc` are mount points of the volume's directories again, so a Linux program sees a Linux-shaped root.** Tried in QEMU only.

* **Bind mounts in the VFS** (`kernel/fs/vfs.c`, "bind mounts"; `vfs_bind`, or `mount -t bind DIR TARGET`). A bind mount's root is the bound directory's own vnode,
  which keeps its mount (the volume's): `st_dev`, `statfs` and the filesystem's operations are the volume's, as on Linux. What makes it a mount: the directory it
  covers leads to it, `..` from its root goes to the covered directory's parent (`resolve`'s `..` climbs out of a bind root as out of a mount's root: `/usr/..` is
  `/`), and it is listed with the volume's type and source (`/proc/mounts`: `/dev/vda2 /usr ext4 rw,relatime 0 0`, mount(8)'s format) and, in `mountinfo`, with the
  bound directory as its root (`... 0:6 /usr /usr rw,relatime - ext4 /dev/vda2 rw`; the `0:N` of every mount is now the `st_dev` that `stat` gives its files, which
  for a bind is its filesystem's). A bind of a bind shows the same directory. **The umount order:** a bind goes when nothing holds its root; the volume's own mount
  is refused (`EBUSY`) while a bind shows one of its directories, so the binds go first. Known differences from Linux: a bind can be unmounted while files below its
  root are open (they stay open on the volume, whose mount is still there; Linux says `EBUSY`); and a vnode is the same whichever way it was reached, so `..` from
  `/.boundary/OutsideWorld/usr` (root's only) leads to `/` as well.
* **The volume** is mounted on `/.boundary/OutsideWorld` (under `/.boundary`, root's, 0700: hidden system metadata) instead of `/OutsideWorld`, and its `usr var opt
  srv etc` are bound on `/usr /var /opt /srv /etc` (the RAM root's directories stay underneath: unmount `/usr` and its two fallbacks are seen again). With the
  places real directories, `realpath` and `/proc/self/exe` say `/usr/bin/...`, and linuxroot writes the plain paths (`find_volume` compares `st_dev`; no prefix).
* **`/etc` is bound by the kernel too, before the initrd is unpacked** (it was init's switch). The initrd's `/etc` files are then written straight into the volume's
  `etc/`. The volume's `passwd`, `group` and `shadow` are set aside first (`etc/.outside-NAME`, unless an earlier start left one there that was not merged yet),
  because the initrd's land on theirs; init merges the two (`outside_world_accounts`, the same rule as before: root and the people from the initrd, every other
  account from the volume) and removes the copies. A file that cannot be merged keeps its copy for the next start, and the initrd's is used until then. A link the
  distribution keeps at one of TouhouOS's shared names (Debian's `os-release -> ../usr/lib/os-release`) is removed first, so that the initrd's file is not written
  through it into a package's file.
* **`resolv.conf` cannot be lost** (the lead's item 4; the choice: the swap before the network, not a retrying writer). The DHCP client (`dhcp.c`), the router
  advertisements (`ndp.c`) and DHCPv6 (`dhcp6.c`) write `/etc/resolv.conf` only once init exists (`g_init_proc`), and the kernel binds `/etc` before the initrd is
  unpacked and init is started (`kernel/main.c`: the volume right after the initcalls, then the initrd, then init). So every write lands in the one `/etc` it will
  ever be, and nothing moves `/etc` afterwards. Why not a retrying writer: a retry fixes one writer, and `netconf` or a package could write the file in the same
  moment; with no moment at all there is nothing to retry. A link at `resolv.conf` (`resolvconf`, `systemd-resolved`) is removed at the same time as `os-release`'s,
  so the kernel writes the file itself instead of following the link to `/run/...`, which TouhouOS does not have (the write would fail every time).
* **Links at the top of the archive** (`lib32 -> usr/lib32`): linuxroot makes them in the RAM root and on the volume's top (`/.boundary/OutsideWorld/lib32`), and the
  manifest lists both (`-d` removes both); at every start the kernel makes the RAM root's again from the volume's (`ow_top_links`: only `NAME -> usr/NAME`, and only
  where the RAM root has no such name).
* **etckeep with the volume:** the accounts the HUMANVILLAGE copies leave out are "kept on the OUTSIDEWORLD volume", not "in RAM only", when `/etc` is the volume's
  (`statfs("/etc")` names `/.boundary/OutsideWorld`).
* **A clean shutdown ends the volume's session** (`storage_shutdown` in `kernel/fs/mountpolicy.c`, called by every shutdown path after its last sync: the reboot
  call in `kernel/sys/syscalls.c`, the power button in `kernel/arch/x86_64/acpi.c`, the kernel shell's `reboot` and `poweroff`; one line in each). With phase 3b
  a journaled volume says `needs_recovery` from its read-write mount to its unmount, and the shutdown used to sync only, so every start looked like one after a
  crash. Now the binds go first (`etc srv opt var usr`), then the volume is unmounted, which writes everything and clears `needs_recovery`. A volume still in use
  (a Linux program running from `/usr`, a file open on it) cannot be unmounted: the other user processes are then ended (SIGKILL, init and the caller excepted,
  as Linux's init does before it unmounts; up to 3 s), the caller is moved to `/`, and it is tried again; if it still fails, a line says so and the volume keeps
  `needs_recovery` with an empty journal, the safe side. A power cut still leaves `needs_recovery`, and the next start's mount replays the journal.
* **The native `/proc` keeps one text per open file** (`text_read` in `kernel/fs/procfs.c`; COMPAT.md, "The mechanism"): the first read of an open file makes
  the text, and so does a read at offset 0; the other reads are served from that copy, as Linux's seq files serve a reader that reads in parts. Changed: every
  native table file (`version uptime meminfo cpuinfo mounts interrupts tasks cmdline loadavg pci partitions` and every file a driver registers, `/proc/net/tune`
  among them: `proc_read`) and the per-process files (`stat status cmdline threads maps`: `pidfile_read`). Not changed: the Linux view's readers in
  `kernel/linux/procfs.c` (`lp_file_read`, `fdinfo_read`, `sysfile_read`), which have the same pattern.
* **Tests** (`python tools/qemu-slot.py --slots 3 -- python tests/run_all.py phase4_`):
  - `phase4_apt_install_survives_a_restart` now also checks: the places are directories and mount points (`/proc/mounts` natively and as a Linux `cat` reads it),
    `mountinfo`'s root fields and one device for the volume's files, `stat` of `/`, `/usr/..`, `/usr/bin/../..` and `/etc/..` the same, `realpath /bin/bash` and
    `/proc/self/exe` with `/usr/bin/...`, bash's `cd -P /usr/bin/../..`, `umount /.boundary/OutsideWorld` refused, the DHCP's `resolv.conf` in the volume's `/etc`,
    and after the restart init's merge line and no copy left over.
  - `phase4_binds_and_top_links`: `mount -t bind /usr /BambooForest/b` and its umount; `umount /usr` (the RAM root's `/usr` is seen) and `mount -t bind` it again;
    `cd ../..` up out of `/usr/bin`; testix's `lib32` link in RAM and on the volume, both in the manifest; `etckeep save` and `status` wording; after a restart the
    link is back, the distribution's accounts (with their shadow lines and groups) come from the volume; `-d` takes both links; `e2fsck -fn` clean twice.
  - `phase4_unclean_volume_leaves_ram`: a volume without a journal (`-O ^has_journal`) cut while written is left alone at the next start, as before, and nothing
    is mounted on the places then.
  - The test volumes are journaled now, from mkfs.ext4's defaults (`mke2fs -t ext4 -b 4096`, as the ext4 tests' "ext4" profile). After every clean poweroff the
    copy is checked with `dumpe2fs -h` (no `needs_recovery`) and `e2fsck -fn` (clean, with no replay); the next start must not log a recovery; the shutdown's
    line ("the Outside World's session ended ... unmounted clean") is checked.
  - `phase4_power_cut_during_apt_install_replays`: the power goes as dpkg says "Unpacking" (QEMU quits: no sync, no unmount); the copy says `needs_recovery`;
    the next start's mount recovers it (the log says how many transactions it wrote, or that the journal held nothing when the cut fell between commits), bash
    and dpkg work, dpkg shows the package half-installed, `dpkg --configure -a` and `apt-get install` finish it, `dpkg --audit` is clean, and after a poweroff
    the volume is clean.
  - **Runs** (QEMU, 2026-12-01, after the merge of main with phase 3b): `phase4_`, `etc_`, `accounts_`, `linux_proc_`, `linux_apt`, `layout` and `shell`
    together: 24 tests, none failed (the apt test 105 s, the binds test 78 s, the power cut 79 s); `linux_proc_native_view_is_untouched` alone 5 times: 5 passes.
    In every power-cut run so far the cut fell between two commits: the volume said `needs_recovery` with an empty journal ("Journal start: 0"), the next start's
    mount recovered it with nothing to write, and dpkg's own state showed the half-done install (`hello-gensokyo` half-installed), which dpkg and apt finished.
    Phase 3b empties the journal at the end of every commit, so only a cut inside a commit leaves transactions to write; the test runs a write-and-sync loop
    during the cut to make that likelier, and prints which case it met. Earlier, on volumes without a journal and before the `/proc` fix, 30 of 31 had passed:
    `linux_proc_native_view_is_untouched` failed by the race above (older than this branch: the merge base showed it in 1 of 5 console reads, this build in 5
    of 5 because the kernel grew by 8 KiB and QEMU's TCG ran moved code differently; 2 KiB of padding brought it back to 1 in 5).
