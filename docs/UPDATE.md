# Updates over the network: Yukari's delivery gap

The owner's goal: stop reflashing the stick for every new build. Once TouhouOS is installed on the PC's disk, a new kernel and
initrd travel over the LAN, are swapped on the EFI System Partition (ESP) in a way that survives a power cut, and the machine
goes back to the previous kernel by itself when the new one does not come up.

There are two ways in, and both are built. **Pushing over ssh** needs the development PC connected from the restart to the confirmation; **pulling** ("upload and forget", since 2026-11-24) lets the machine fetch a signed build from any web server when it is on, install it on trial and confirm itself.

| | Push over ssh | Pull from a server |
|---|---|---|
| Who starts it | the development PC: `python tools/push-update.py --host ADDRESS` | the OS: `update pull URL`, or by itself with `update.pull=URL` on its command line ([below](#pulling-from-a-server)) |
| Transport | the OS's own SSH server ([SSH.md](SSH.md)): encrypted, and only a listed key gets in | HTTP or HTTPS from any web server: `tools/serve-update.py serve`, or the folder `serve-update.py export DIR` writes |
| What makes it trustworthy | the login key; every file is also checked against the hash that was sent with it | an ECDSA P-256 signature over the manifest, checked with the public key in the image (`/Hakurei/etc/update/pubkey`), and the anti-rollback number `issued` |
| State | **done**, QEMU-tested with the real OpenSSH client | **done** in QEMU (`update_pull_`); not tried on the Dell yet |
| Loader fallback to the previous kernel | **done** (`boot/update.c`) | the same |
| Writing the ESP safely | **done** (the ESP write grant, `espgrant.h`) | the same |

Both need the machine's network card to work in the OS (see [NETWORK.md](NETWORK.md) for the state on the Dell). The "plan B" at the
end of this page is for the case that it does not: the loader fetches the update over the firmware's network driver.

## Pushing over ssh

```
python tools/build.py                                          # the new build is in build/esp
python tools/push-update.py --host ADDRESS                     # sends it, restarts the machine, waits, confirms
```

`ADDRESS` is the machine's address or name; the login is `marisa` with `~/.ssh/touhou_ed25519` ([SSH.md](SSH.md) has the key and what to do
on a new PC). **From another network** the same push goes through a jump host that also switches the machine on (`--via`, `tools/remote-update.py`): [REMOTE_UPDATE.md](REMOTE_UPDATE.md).
The script prints what the machine says, line by line:

```
push-update: version 6df1c46, 2 files, 8589717 bytes for marisa@192.168.1.20
  kernel.elf                 899096 bytes  465c4df3e0d4d6da
  initrd.img                7690240 bytes  a281921e1ea4558c
  update: received kernel.elf (899096 bytes, hash ok)
  update: received initrd.img (7690240 bytes, hash ok)
  update: version 6df1c46: 2 files, 8589336 bytes, all hashes match
  update: the ESP (/dev/nvme0n1p1) is mounted read-write for this update
  update: writing 2 files (on trial)
  update: staging kernel.elf ... staged ... synced ... verified ... kept ... armed update.try ... replacing ... replaced ... done
  update: done. The new files are on trial: confirm them (update confirm) within 5 minutes of the restart, or ...
  update: restarting in 3 seconds
push-update: waiting for the machine to restart ...
push-update: the machine is back after 74 seconds:
  update: this start: the new files, on trial (start 1 of 2); `update confirm` if they work
  ...
  update: confirmed: the new files are the installed system from now on
push-update: done.
```

Options: `--cmdline TEXT` (also replace `cmdline.txt`, the whole line; it must not carry the loader's own words `update.loader`, `update.trial`,
`update.fellback`, and is at most 200 characters), `--loader` (also replace the loader), `--no-reboot` (install and stop; the machine runs the
new files after its next restart, on trial), `--no-confirm`, `--no-trial` (not on trial: refused while an earlier push is still on trial),
`--replace-trial` (an earlier push is still on trial: put this one over it; the previous set that is kept stays the one from before the earlier
push), `--force` (mount the ESP although it was not cleanly unmounted, after a power cut), `--send-timeout S`, `--dry-run`, `--src DIR` (default
`build/esp`), `--version V` (default `git describe`). The exit status says how it ended: 0 done, 1 the machine refused or ssh failed, 2 bad
arguments, 3 the machine came back on the **previous** files, 4 it did not come back in time, 130 interrupted (Ctrl+C does **not** interrupt the
update on the machine: its ESP phase runs there in a process of its own, in a session of its own, which finishes).

The script confirms only when the machine reports a start **on trial** and the version it installed is the one that was sent here; a machine that
comes back in any other state is reported and left for a person to look at. It takes "installed" or "unchanged" from the explicit
`update: result:` line, not from guessing at the text.

**A restart is proved by a token in `/tmp`, never by port 22 or the uptime.** Before the push the script leaves a random token in the machine's `/tmp` (a login;
`/tmp` is RAM, empty at every start); afterwards it logs in every few seconds, takes the machine for restarted when the token is gone, and only then asks
`update status` about "this start". Looking at the port instead (connect, read the banner, go away) is what went wrong on 2026-10-25: the machine's sshd turns
an address away for a minute after five connections that ended without a login ([SSH.md](SSH.md)), so the poll made a running machine look "down", the old
start answered next, and its `update status` (which then said "the new files, on trial", because the command line of that start had said so) got the push
confirmed before the files had ever run. The uptime is no better: a virtual machine on a busy host loses clock ticks, so its uptime lags behind real time
and "uptime lower than expected" fires without a restart (the first version of the check did exactly that in the test suite). Anything else that watches a
machine for a restart (a watcher script, a monitor) must prove it the same way, or at least by ICMP ping plus the token, never by connecting to port 22 without logging in.

### What happens, in order

1. `push-update.py` runs `sudo update recv` on the machine ([update(8)](../initrd/ScarletDevilMansion/share/patchouli/8/update.pw), the `update`
   applet in `user/bin/kappabox/update.c`) and writes a header and the files to its standard input:

   ```
   touhou-push 1
   version VERSION
   file kernel.elf SIZE SHA256
   file initrd.img SIZE SHA256
   end
   (the bytes of the files)
   ```

   Names may only be `kernel.elf`, `initrd.img`, `cmdline.txt` and `EFI/BOOT/BOOTX64.EFI`; the loader only with `--loader` on both sides.
2. **Everything is checked before the ESP is touched**: each file against its hash, the kernel for the ELF header (x86-64), the initrd for
   the tar mark (a gzip initrd is inflated, to nowhere, to see that the kernel will accept it: [The compressed initrd](#the-compressed-initrd)), the loader for `MZ`, the command line for printable ASCII. The kernel and the initrd always go as a pair, because a
   kernel only runs with the initrd of its own build; a push with one of them is refused. A push whose files are all installed already
   changes nothing. An update still on trial (below) blocks the next one unless `--replace-trial` says to put the new one over it, and a push
   that is not on trial (`--no-trial`) is refused while one is: it would end the trial of the other without anything having proved it. Either
   way the previous good set that is kept (`kernel.old`...) is not overwritten while a trial is open, and `--replace-trial` first checks that
   set against `update.old` (see below). A push whose loader (`update.loader` on the command line it was started with) does not count the starts
   of a trial is refused unless it is `--no-trial`: without the counter nothing would bring the previous files back.
3. **The ESP is written the way a power cut cannot hurt** (`esp_update()`, see [Writing the ESP](#writing-the-esp-task-10-the-esp-write-grant-and-a-power-cut-safe-order)): the ESP is mounted read-write for this one job through the ESP write grant; each
   file is written as `NAME.new`, flushed, read back from the disk after a remount and compared; the current kernel and initrd are copied to
   `kernel.old` and `initrd.old` (and `cmdline.txt` to `cmdline.old` when the push changes it, otherwise a stale `cmdline.old` is deleted:
   its presence means "the last update changed the command line"); each copy is itself written as `OLD.new`, read back and compared before it is
   renamed, and **`update.old`** lists the kept set with sizes and SHA-256 hashes (`update rollback` and `update status` check the files
   against it: a half-kept set is never taken for a fallback); **`update.try` is written** (always: it guards the renames, and a push that is
   not on trial removes it again afterwards); then each `NAME.new` is renamed over `NAME`, the loader last. A cut at any moment leaves every
   file whole, old or new.
4. `update.mf` records what was installed (shown by `update status`), the ESP is unmounted and the grant handed back. With `--reboot` the machine
   restarts a few seconds later, after ssh has the answer.
5. **The trial.** `update.try` is a file with the version and the time. The loader (`boot/update.c`) finds it and counts the starts in a
   non-volatile variable (`TouhouUpdateTry`: a hash of the file and a counter, so a new update starts at 1). Starts 1 and 2 use the new
   files and put `update.trial=N` on the kernel command line. Start 3 and later use `kernel.old`, `initrd.old` and `cmdline.old` and put
   `update.fellback` on the command line. Also: a missing or damaged `kernel.elf` with a `kernel.old` next to it (what a cut between the
   two renames of a pair would leave) takes the previous pair, and a pushed kernel the loader cannot even load restarts the machine at once
   instead of leaving it to the firmware, so that the start is counted. The loader is the only source of the words `update.loader=1`,
   `update.trial=N` and `update.fellback`: it strips any copy from `cmdline.txt` and adds its own. It also checks a kernel's program headers and
   segments against the file's size before it chooses it, so a kernel that was cut short falls back instead of failing in the middle of loading.
6. **Confirming.** On a trial start, init prints the message and starts `update watchdog` (300 seconds, or `update.watchdog=SECONDS` on the
   command line). `sudo update confirm` deletes `update.try`, which ends the trial, and tells the watchdog to stand down (by a file in `/tmp` that root
   creates exclusively after removing any other: the watchdog only believes a file that root owns). It refuses on a start that fell back
   (confirming then would make the files that failed the installed ones), on a start that is not the trial start (nothing has proved the files
   yet) and on a start that has itself received a push since it began (`update recv` leaves root's file `/tmp/.update-written`; the command line of such a
   start, `update.trial=1`, describes the files it began with, not the ones now on the ESP, and `update status` says "not the files that are on the ESP now"
   instead of "on trial"); `--anyway` overrides any of them. `push-update.py` runs it as soon as it has seen the machine restart and sees "the new files, on trial" with its own version. If nobody confirms, the watchdog restarts the machine, which
   is a counted start, and after the second the loader brings the previous set back.
7. After a fallback, `update status` says "the PREVIOUS kernel and initrd" and `sudo update rollback` makes them the installed files for good
   (restore from `.old` through the same safe sequence, delete `update.try`).

### What each failure leaves

| Failure | What the machine does | Needs a person |
|---|---|---|
| The transfer is damaged or cut | refuses with "arrived damaged" / "the input ended after ...", ESP untouched | no |
| Wrong kind of file, pair broken, loader without `--loader`, another update unconfirmed (without `--replace-trial`), a loader that does not count trial starts | refuses, ESP untouched | no |
| ssh dies or Ctrl+C in the middle of the ESP phase | the phase runs in its own session on the machine and finishes; `update status` says how it ended | no |
| Power cut while writing | each file old or new in full; the dirty ESP needs `--force` once (the check says what is left over); before the first rename the old system boots, after it the new one on trial | no |
| The new system starts but cannot be reached or confirmed | restarts after 5 minutes, again after 5; the third start is the previous system | no |
| The new kernel panics | restarts 30 s after the panic (`panic=`, the default on a trial start); the third start is the previous system, and it logs the panic from the record in RAM | no |
| The new kernel hangs, before init or later, or its user space hangs | the TCO watchdog restarts it (120 s, `wdt=`); the third start is the previous system and logs "the previous start ended in a watchdog reset" | no, with a loader that arms the watchdog on the ESP (BootInfo version 5, see below) |
| The new kernel cannot be loaded | the loader restarts at once, the same count | no |
| The new loader (`--loader`) is broken | the firmware cannot start it: boot the USB stick and put the loader back | yes |

**The hang gap is closed** by the hardware watchdog ([RELIABILITY.md](RELIABILITY.md)): the loader arms the Intel TCO timer as the last thing
before it jumps into a kernel that carries the feeder mark, the kernel feeds it until init's feeder takes over, and a hang anywhere after the
jump ends in a restart, which the loader counts like any failed start of the trial. A loader that predates the watchdog (BootInfo version 4:
the one installed on the Dell until it is pushed once with `--loader`) does not arm it; the new kernel then arms it in its init calls, which
covers everything after them but not a kernel that hangs before (`update_hung_kernel_falls_back` still presses QMP's reset for that case;
`reliability_wdt_hung_trial_kernel_falls_back` has the loader's watchdog do it). A panic ends the same way through `panic=` and the record of
it survives the restart, so the start that falls back can say why. Two things are not covered: a chipset whose firmware keeps the reset
back (`NO_REBOOT`; the kernel reports it), and a hang in the firmware's own start before the loader runs.

### Not covered

- The loader is not protected (above); push it rarely, and only with a working stick at hand.
- Someone with the login key can push anything. The key is a root-equivalent secret ([SSH.md](SSH.md)); there is no second signature on top.
- Rollback protection: a push of an older build is accepted (the version is informational). That is wanted while developing.
- Confidentiality of the files on the LAN: the connection is encrypted, so none is needed beyond that.
- The first install is not a push: the stick and `install` ([INSTALL.md](INSTALL.md)) put the first system on the disk. From then on the machine
  can be updated without the stick, as long as the network works and the kernel it runs has `sshd` and `update` (they are in every image built
  from this tree).

### The image must let the pushing key in

A machine that started on a new image is confirmed by a login (`push-update.py` looks for its token, then runs `update confirm`). An image that does not authorize the key the tool logs in with cannot be confirmed: after two unconfirmed starts the loader brings the previous set back (it did, on the Dell, on 2026-11-03 at 16:14-16:24: the image had been built in a git worktree, which has no `assets/local/ssh/*.pub` and no CA bundle, so sshd answered "Permission denied (publickey)"; `sudo update rollback` then cleaned up). `push-update.py` now reads the initrd it is about to send and refuses (exit 2) when none of the keys in `Hakurei/etc/ssh/authorized_keys/` matches the public half of `--key` (`KEY.pub`, else `ssh-keygen -y`); `--no-key-check` overrides it. **Build the image that goes to the Dell in the main checkout**, the one that has `assets/local`.

### Room on the ESP

The installed machine's ESP (`nvme0n1p4`) is 64 MiB. `update recv` stages the new files, keeps the current ones as `.old` (a copy, so that a whole set exists at every moment) and then replaces them, so it needs room for the new set **and** a copy of the
current one beside the current one. `espgrant.c` checks that before it writes anything: "not enough room on the ESP: N KiB needed, M KiB free (nothing was changed)", exit status 1 of `push-update.py`. Measured on the Dell on 2026-11-03: 44345 KiB needed
against 44187 KiB free when a 24 MB set was pushed over a 20 MB one (it was refused, nothing changed). So a set (`kernel.elf` + `initrd.img` + `cmdline.txt`) larger than about 21 MiB can never be pushed, and the limit drops if anything else lives on the ESP.
`tools/build.py` prints the size at the end of the build ("a push to the installed 64 MiB ESP needs three sets to fit") and says when it is close or too big.
The check counts the previous `.old` set as free, and when the copies need that room the whole previous set is removed before the copy is written (`drop_previous`;
until 2026-12-01 only the `.old` of the file being copied went, so an update the check had let through could still stop with "No space left on device" in the middle
of `initrd.old.new`: the update tests' pulls of plain-tar sets of 21 MiB did, `espgrant_kept_copies_take_the_whole_previous_generation` pins it).

What brought the image to the limit that day: the library archives of the system root carried their debug sections (11.8 MB of the initrd for 3.4 MB of code; `tools/mccroot.py` now strips them on their way into the image, the guest only links with them), and the
web and JavaScript engines ship in the initrd although no program uses them yet. **Since 2026-11-03 the initrd is compressed** ([below](#the-compressed-initrd)): the set
that was 17.9 MiB (kernel 0.76 MiB + initrd 17.1 MiB) is 8.1 MiB (initrd 7.3 MiB), so a set may grow by about 13 MiB of what compresses like the present image (executables, libraries,
fonts: 43%) before the limit is near again, or about 30 MiB of archive. Further ways out, if they are ever needed: leave out sources or fonts, or enlarge the partition (a GPT change on the
Dell's disk: not without the owner, and never on Windows' side).

### The compressed initrd

`initrd.img` on the ESP is **one gzip member** (RFC 1952) holding the ustar archive, unless the image was built with `TOUHOU_INITRD=plain`. Nothing but the two ends know: the loader
reads the file whole into pages and hands the kernel its address and size (`boot/main.c`, `read_file()`: it looks at neither the size nor the content, so it did not change), and
the kernel looks at the first two bytes: `1f 8b` is gzip, anything else must be a plain archive (its first header must say `ustar`, or the kernel panics: "initrd.img is not a tar archive").

**Making it.** `python tools/build.py` writes `build/initrd.tar` (the archive, as before) and `build/initrd.img` = that archive through zlib level 9 in a gzip member with a fixed header (modification time 0,
no file name, OS byte 255, the same on every platform: `tools/initrdpack.py`), so the same archive always gives the same bytes on a given zlib; it is compressed again only when the archive or `TOUHOU_INITRD`
changed, which takes about 3 seconds. `build/esp/initrd.img` is a copy of that. `TOUHOU_INITRD=plain python tools/build.py` makes `build/initrd.img` the plain archive instead (the build says so). The note at the end of the build shows the set and the ratio:

```
  GZIP build/initrd.img (17280 KiB -> 7344 KiB, 42.5%)
  size kernel.elf + initrd.img = 7.9 MiB (initrd.img is gzip: 7.2 MiB for a 16.9 MiB archive, 42.5%); a push to the installed 64 MiB ESP needs three sets to fit: fine
```

| 2026-11-03 | plain | gzip |
|---|---|---|
| `initrd.img`, the lead's build (fonts, keys) | 17,930,240 bytes | 7,650,316 bytes (42.7%) |
| `initrd.img`, a worktree build | 17,694,720 bytes | 7,519,932 bytes (42.5%) |
| the set (kernel.elf + initrd.img), the lead's build | 17.9 MiB | 8.1 MiB |
| unpacking at boot, QEMU (TCG, this PC) | 390-420 ms | 550-590 ms when the PC is idle (the inflate with its CRC-32 about 190 ms, the tar reader and the files about 365 ms), 0.9-1.5 s when it is busy |
| the inflate alone, native, gcc -O2 (`tests/host/inflatetool`) | | 0.105 s for the 17.9 MB (170 MB/s of output; Python's zlib: 0.083 s) |

**On the Dell** the kernel logs the time of every start, in the log (`dmesg`, `TOUHOU.LOG`, the netconsole): `[Keine] initrd.img was gzip-compressed: 7343 KiB -> 17280 KiB (42%), unpacked in
N ms: the inflate with its CRC-32 A ms, the files B ms`, and for a plain image `[Keine] initrd.img is a plain tar archive (17280 KiB), unpacked in N ms`. The milliseconds come from the TSC (the uptime clock
counts timer interrupts and falls behind in a virtual machine under load). Compare N between a gzip and a plain start of the same build to see what the compression costs on that machine; what it
saves is the loader's read of 10 MiB less from the disk (the loader's `initrd.img N bytes` line).

**What the kernel does** (`kernel/fs/initrd.c`, `kernel/lib/inflate.c`, `kernel/include/inflate.h`). The decoder is written from RFC 1951 and 1952 and shares no code with libz (that one streams in
small pieces and allocates; this one decodes from memory and allocates nothing). It writes into a window of the caller's work area (128 KiB from `kmalloc`, freed afterwards): DEFLATE looks back at
most 32 KiB, so when the window is full its content is handed to a callback, the last 32 KiB move to the start, and decoding goes on. The callback is a tar reader that takes bytes in pieces of any size and
writes each regular file to the file system as its bytes arrive (`vfs_open` once, `vfs_write` per piece); a plain archive goes through the same reader in one piece. So **nothing the size of the unpacked
archive is ever held**: the page allocator's largest block is 16 MiB (`PMM_MAX_ORDER`) and the archive is bigger than that, so "inflate into one run of pages" (the first idea) could not have worked, and
would only have got worse as the image grows. The compressed file is the one large buffer; `main.c` gives its pages back to the allocator after the unpack, as it always did.

What is checked, and what happens to a stream that fails: the header (magic, method 8, no reserved flag, the optional fields and their CRC-16 if the flag says so), every Huffman code set (an
over-subscribed or incomplete one is refused, as zlib does), every symbol and distance, the CRC-32 and the length in the trailer, and that **nothing follows the trailer** (one member is the format; a second member is
refused too), and the output may not exceed **256 MiB** (`INITRD_MAX_UNPACKED`; a few kilobytes of input per gigabyte of output are possible, so this is the only defence against a bomb, and since the output is
streamed it costs time, about 7 seconds in QEMU for the test bomb, and never memory). A failure is a `panic()` whose first line says why, for example `initrd.img is damaged: CRC-32 mismatch (the data is damaged) (a gzip
stream of 7519932 bytes, unusable at byte 7519932, after 17694720 bytes of output)`. The files that were unpacked until then are in the file system but no process has run. A panic is screen, serial, netconsole and the
record in RAM ([RELIABILITY.md](RELIABILITY.md)); **on a start under trial the machine restarts 30 seconds later by itself, the loader counts that start, and after the second one it brings the previous
kernel and initrd back** (the same road as any other failed trial). Only the CRC-32 and length are checked after the last byte, so the answer to a damaged stream comes after the files are written; that is
the reason it cannot be anything gentler than a halt.

**Pushing it.** `update recv` accepts a plain archive (the `ustar` mark at byte 257) or a gzip stream, which it inflates into a buffer it throws away (libz, 64 KiB at a time) and refuses for what the kernel would
refuse it for: damaged or cut short, bytes after the end, not holding a tar archive, unpacking to more than 256 MiB ("initrd.img is a gzip stream that ends too early", "...is a damaged gzip stream (checksum
mismatch ...)"). The same applies to the kept `initrd.old` (a rollback is as sound as a push). `push-update.py` looks into the initrd before it sends anything (the key guard needs the archive anyway):
it unpacks a gzip one with the same rules and refuses a damaged one with exit status 2, "Nothing was sent". The Python tools and tests that read the archive of a build with `tarfile.open(...)` (which
reads both forms) are `tests/mcc_util.py` (it now reads `build/initrd.tar`), `tests/case_media.py`, `tests/case_update.py`; what they write is a plain tar, which the kernel reads as before.

**The first push after this change has to be a plain archive.** The `update` applet that is installed on the Dell today does not know gzip: it refuses an initrd without the `ustar` mark ("is not a tar archive").
So the push that brings the new kernel (which can read both) is built with `TOUHOU_INITRD=plain python tools/build.py` in the main checkout and pushed as usual; from then on the installed `update` accepts
gzip, and the next builds (the default) are pushed compressed. A kernel from before this change cannot read a gzip initrd, and kernel and initrd always travel as a pair, so the kept previous pair
(`kernel.old` + `initrd.old`) is consistent whichever form it has.

**Tests.** `python tools/hosttest.py discover -s tests/host -p "test_inflate*.py" -v` (22 + 16 cases, about 60 s; the first file builds `tests/host/inflatetool.c` + `kernel/lib/inflate.c` with AddressSanitizer
and UBSan): zlib streams of every level and strategy, with flushes that make many small blocks, at five window sizes; an own encoder with random code sets up to 15 bits, the repeat codes, a lone
distance code, no distance codes, mixed stored/fixed/dynamic blocks; hand-made malformed streams with the reason expected for each (and zlib refusing the same streams); every prefix of six small streams; every bit
of five small streams flipped and some thousands of random multi-bit changes, compared with zlib's verdict and output; every header flag combination, the header and trailer faults, every bit of the trailer;
a bomb of 512 MiB in half a megabyte against an 8 MiB limit; a sink that fails; the real initrd of the build. `python tools/qemu-slot.py -- python tests/run_all.py initrd_` (5 tests): the default image and a plain one
boot with every file md5-checked in the guest; nine kinds of damaged stream (a flipped bit, cut short, wrong CRC, wrong length, bytes after the end, a second member, a gzip that holds no tar, neither gzip nor tar) each give the
panic line and a restart without a triple fault; the same damage in an update on trial panics at both starts, and the third start is the previous kernel and initrd, which report the panic; a 300 MiB bomb stops at the ceiling. The update tests: `update_push_and_confirm` pushes a gzip initrd with the real tool through ssh and the new system starts from it;
`update_refusals_and_rules` refuses five kinds of bad gzip initrd. A one-off differential fuzz that is not part of the suite (150 s, 512,000 mutated streams of the kinds above, 275,000 of which zlib still accepted) found no
case where the C code and zlib disagreed about a stream or about the bytes it decodes to, and no sanitizer report.

### Tests

`python tests/run_all.py update_` (needs the OpenSSH client; they build an installed NVMe image by running `install` once and copy it):

| Test | What it shows |
|---|---|
| `update_push_and_confirm` | the whole way with the real tool, the pushed initrd a gzip member: push, restart on trial, ssh again, confirm; the new kernel runs (size in the loader's line, `/Hakurei/etc/update-marker`), the ESP holds the new pair, `kernel.old` / `initrd.old` the old one, no `update.try`, clean file system |
| `update_unconfirmed_falls_back` | a pushed command line too (`update.watchdog=20`): the watchdog restarts twice, the third start is the previous kernel, initrd **and command line**; `update status` says so; `update rollback` makes it permanent and the next start is plain |
| `update_hung_kernel_falls_back` | a kernel that hangs in its first instruction: the reset button (QMP `system_reset`) twice and the previous system returns |
| `update_refusals_and_rules` | nine kinds of bad push (and five of bad gzip initrd: cut short, wrong CRC, a bit flipped, bytes after it, no tar inside) change nothing; an identical push does nothing; an update on trial blocks the next, `--no-trial` cannot end it, `confirm` without a restart is refused, `--replace-trial` puts a newer build over it and keeps the original previous set; the pair kept as `.old` is always the pair installed before |

The power-cut behaviour of the ESP sequence itself is `espgrant_power_cut` (`tests/case_espgrant.py`).

The pull: `python tools/qemu-slot.py -- python tests/run_all.py update_pull_` (`tests/case_update_pull.py`; serve-update.py's own server in the test process with a throwaway key, the guest at `10.0.2.2`):

| Test | What it shows |
|---|---|
| `update_pull_whole_way` | no key: refused; then pull, restart on trial, the self-confirmation (`update.autoconfirm=15`), `update status`; the ESP holds the new pair, the old as `.old`, `update.iss`, `update.mf` with `pulled URL`; the same manifest again is "nothing new", an older one is refused (rollback protection) |
| `update_pull_auto_words` | the automatic mode through the words alone (`update.pull=URL update.pull.delay=5 update.pull.interval=0 update.pull.then=poweroff update.autoconfirm=10`), nobody at the console: a start with a newer manifest pulls, restarts on trial, confirms itself, switches off; the next start says "nothing new" and switches off |
| `update_pull_hung_kernel_falls_back_and_is_not_pulled_again` | the automatic mode pulls a kernel that hangs: two counted starts, the previous set; that start does not pull (and refuses a pull by hand), stays on; after `update rollback` the failed manifest is "nothing new" and an older one is refused (rollback protection after a fallback) |
| `update_pull_number_survives_a_power_cut` | the plug is pulled right after "recorded issued N": `update.iss` has N, an older manifest is refused; the cut manifest is not "nothing new": it is fetched, verified and installed to its end (`done`) although the cut left the ESP dirty (the number without `done` explains it) |
| `update_pull_refusals` | a wrong signature, another key, a hash that does not match, a file larger than listed, a damaged (CRLF) manifest, a path outside the four, an unreachable server: each refused with its reason, the ESP unchanged; the installed files are "nothing to do" and `--power-off-after` switches the machine off |

`python tests/host/test_serve_update.py` has `export` (`TestExport`).

## Pulling from a server

**Built 2026-11-24** (`user/bin/kappabox/updpull.c`, the `update` applet). The machine fetches a signed manifest and the files it names from a web server, checks
everything, and hands the verified set to **the same code a push takes** (`install_detached()` in `update.c`: the power-cut-safe ESP sequence, the kept previous
set, `update.try`), then restarts on trial. The loader's count, the watchdog and the fallback are the push's, unchanged.

### Quick start (the owner, once)

```
python tools/serve-update.py keygen                                     # once, on the development PC: ~/.touhou-os/update-signing-key.pem (private; back it up)
python tools/serve-update.py pubkey --format hex --out assets/local/update/pubkey.hex   # the public half, for the image
python tools/build.py                                                   # the image now carries /Hakurei/etc/update/pubkey (build.py copies the file in)
python tools/push-update.py --host ADDRESS --cmdline "...the machine's line... update.pull=http://SERVER/touhou"   # once, the old way: an image with the key and the word
```

and then, for every new build, "upload and forget":

```
python tools/build.py
python tools/serve-update.py export OUTDIR --cmdline "...the same line, with update.pull=..."   # OUTDIR/manifest and OUTDIR/files/<path>
(copy OUTDIR to the web server, so that http://SERVER/touhou/manifest is the manifest)
```

`export` writes exactly what `serve` answers with (the same signing, `--src`, `--cmdline`, `--no-cmdline`, `--version`, `--issued`), each file under a temporary name and renamed,
the manifest last. Any static web server works (a PC on the LAN, a public file host that serves the bytes unchanged: no compression, no HTML wrapper); `serve` itself still works
for a quick test. **The image's key** comes from `$TOUHOU_UPDATE_PUBKEY_FILE`, else `assets/local/update/pubkey.hex` (130 hex digits, `04 || X || Y`); an image built without
either has no `/Hakurei/etc/update/pubkey` and pulls nothing ("no signing key in this image"): there is never a built-in key. `cmdline.txt` in the manifest replaces the installed command
line, so it must carry `update.pull=` itself, or the next start stops pulling; `--no-cmdline` leaves the installed one alone.

### `update pull URL [--now] [--no-reboot] [--power-off-after] [--loader]`

As root. In this order, and **nothing is written to the ESP before every byte is verified**:

1. Refused on a start that fell back (`update.fellback`). The image's key is read from `/Hakurei/etc/update/pubkey`.
2. `GET URL/manifest` (http or https; at most 4096 bytes, a larger answer is cut off and refused; 60 s for the whole fetch, 20 s of silence at most). Parsed strictly by the
   grammar below (any byte sequence `serve-update.py` would not write is refused); the `key` line must be this image's key id ("signed by key X, not by this image's key Y"),
   then ECDSA P-256 over SHA-256 of the body with libtls's `tlsc_ecdsa_verify`.
3. Every path must be one of `kernel.elf`, `initrd.img`, `cmdline.txt`, `EFI/BOOT/BOOTX64.EFI`, within its size limit (those of `update recv`).
4. The ESP is mounted read-only: **`update.iss`** holds the `issued` of the last pull that was begun here, and the word `done` when that install ran to its end
   ([below](#the-anti-rollback-number-and-a-power-cut)). A smaller `issued` is refused (rollback protection); an equal one that is `done` is
   "nothing new" (exit 0: the periodic check of an unchanged server, and the case of a pulled build that fell back, which must not be installed again); an equal one that is
   not `done` goes on to the comparison of the files (the install was cut short). Since 2026-11-29 the time of the last **push** counts as installed too (the `issued`
   of a pushed `update.mf`: the machine's own clock when it installed the push, which NTP sets at every start; `update status` shows it): a manifest published before a
   later push is older than what runs, so the next start does not replace a newer pushed build with it (a machine that is both pushed to and pulling:
   `remote-update.py push` while `update.pull=` is set). A machine clock far in the future at a push would hold pulls back until the publishing PC's clock passes it. Files whose installed
   copy has the listed size and hash are not fetched; the kernel and initrd go as a pair; a different loader is skipped (with a note) unless `--loader`.
5. Each file that is new: `GET URL/files/PATH` into memory, at most the listed size (more is refused: "more than the N bytes it may have"), hashed as it arrives, then checked
   for size, SHA-256 and kind (the push's checks: ELF, gzip/tar initrd, printable command line). The deadline is 120 s plus one second per 64 KiB.
6. The verified set goes to the push's code: **first `update.iss` with the manifest's number** ("recorded issued N in update.iss"), then `update.try` (with a line `pulled`,
   and the manifest's `issued`), the `.old` set, the renames; `update.mf` (with `pulled URL`) and `update.iss` once more, now with `done`, after. Then the restart, 3 s later (`--now`: at once; `--no-reboot`: not at all). An update still on trial blocks it, as it blocks a push.

Exit status: 0 installed or unchanged (`update: result: installed` / `result: unchanged`), 2 refused (signature, key, rollback, hash, size, path, a bad file), 1 could not
(no key, no network, server error, the ESP). `--power-off-after`: switch off when nothing was installed (refused, failed or unchanged).

### The automatic mode: command-line words

| Word | Default | What |
|---|---|---|
| `update.pull=URL` | (none: no automatic mode) | init starts `update auto` in the background (it never delays the desktop or the shell) |
| `update.pull.delay=SECONDS` | 90 | wait this long after the start before the first pull (the network comes up meanwhile) |
| `update.pull.interval=SECONDS` | 21600 | pull again this often; 0 = once per start |
| `update.pull.then=poweroff` | (stay on) | switch off after a pull that installed nothing, or after the self-confirmation: the "wake, check, sleep" life of a machine the home server wakes |
| `update.autoconfirm=SECONDS` | 180 when `update.pull` is set | on a pulled trial start, the self-confirmation runs after this long; `off` leaves it to a person |

`update auto` does nothing on a start that fell back (it stays on, for a person to look: no pull, no power-off); on a trial start it does only the self-confirmation; otherwise
it pulls. A number is decimal digits only, at most nine: an empty value, a sign or anything else keeps the default (so `update.autoconfirm=` is 180 s, not 0). An interval
between 1 and 59 is raised to 60 ("is raised to 60 seconds"). A redirect from `https` to plain `http` is refused. `update.autoconfirm` must stay below `update.watchdog`
(300 s by default), or the watchdog restarts the machine before the self-confirmation runs.

### The anti-rollback number and a power cut

*(2026-11-24, the second review: [UPDATE_PULL_REVIEW.md](UPDATE_PULL_REVIEW.md), findings 1 and 2.)* `issued` is a counter, not a time: the machine's clock plays no part, the
rule is only "never smaller than the last one begun here". `serve-update.py` writes the time of signing unless `--issued N` is given.

The number is kept in `update.iss` on the ESP and is written in two steps around the install, each through the power-cut-safe sequence (staged, compared, renamed):

1. **Before the first rename**: `issued N`. From this moment no file of manifest N can be on the ESP without its number, so no power cut leaves new files with an old number
   (which would let an older signed manifest in afterwards, and would stop the trial start from confirming itself, since it compares the two).
2. **After the last rename**, together with `update.mf`: `issued N` and the line `done`.

What a power cut at each point leaves, and what the next pull does:

| The cut | On the ESP | The next pull of manifest N | An older manifest |
|---|---|---|---|
| before step 1 | the old number, the old files | installs it | the old rule |
| after step 1, before the trial is armed | N without `done`, the old files | "was begun here and not finished: comparing the files", installs it | refused |
| during the renames (`update.try` armed) | N without `done`, files old or new, on trial | the trial decides first (the loader counts the starts; "an earlier update is still on trial") | refused |
| after the renames, before step 2 | N without `done`, the new files, on trial | the files are the installed ones: unchanged | refused |
| after step 2 | N, `done` | "nothing new" | refused |

**The dirty volume.** A power cut during the install leaves the ESP flagged "not cleanly unmounted", and a push refuses such a volume without `--force`. A volume that was not cleanly unmounted is mounted with force by `update pull` and `update auto` only when the ESP itself explains the dirt: `update.iss` has `issued N` without `done` (a pull of this machine was cut short) or `update.try` is there (a trial is open). The safe sequence copes with what its own cut left. Dirt that nothing explains (another system or a crash wrote there) is still refused, with a hint; the read-only look at the number and the hashes always works.

So the first step cannot lock a good manifest out (it only says "N was begun"), and the second cannot be forged by a cut (it comes last). The number that counts is the
**largest** of `update.iss`, `update.mf` (when it has a `pulled` line) and `update.try` (when it says `pulled`): one damaged or deleted file does not open the door.

Two things follow that the owner should know. **A manifest with a huge `issued` locks out every later one with a smaller number**, for good as far as the server is concerned:
only the owner's key can sign such a manifest, so it is a slip (`--issued` with a wrong number), and the way out is a person at the machine deleting `update.iss` and `update.mf`
from the ESP (or a push, which does not look at the number). Whether the machine should refuse numbers far in the future is left to the owner. And: if the power fails between
the renames and step 2, and that build then fails and is rolled back by hand, the next pull installs it once more (not `done`, files differ): one extra round, never a loop.

### The self-confirmation (the test of health)

On a trial start (`update.trial=N`, nothing written to the ESP since the start) whose `update.try` says `pulled`, after `update.autoconfirm` seconds, up to three tries 10 s apart:
fetch `URL/manifest` **again through this start's own network driver, TCP/IP, HTTP client (and TLS for https)**, verify it with **this start's** key and ECDSA/SHA-256 code, and
require that its `issued` is the one in `update.iss` and that its `kernel.elf` and `initrd.img` hashes are those of the files on the ESP (the ones this start runs). Then it runs
`update confirm` (which also tells the watchdog to stand down) and, with `update.pull.then=poweroff`, switches off. If any of it fails it does nothing: the watchdog restarts the
machine (a counted start) and after the second the loader brings the previous set back, exactly as for a push. A broken new system cannot pass by accident: it would have to bring
up its network, complete an HTTP exchange and verify a P-256 signature correctly, and a hung or panicking kernel never gets that far.

### What each pull failure leaves

| Failure | Message (exit status) | ESP |
|---|---|---|
| no key in the image | "no signing key in this image" (1) | untouched |
| server unreachable, stalls, answers non-200 | the URL and the reason, "nothing was changed" (1) | untouched |
| manifest larger than 4096 bytes, damaged, not canonical | "the manifest is refused: ..." (2) | untouched |
| signed by another key / wrong signature | "signed by key X, not by this image's key Y" / "the signature does not match" (2) | untouched |
| `issued` older than the last pull begun here | "... (rollback protection); nothing was changed" (2) | untouched |
| `update.iss` cannot be written | "cannot write update.iss (...): nothing else was changed" (1) | untouched |
| a redirect from https to http | "redirected from https to plain http, which an update does not follow" (2) | untouched |
| a path that is not one of the four, a size beyond the limits | "... is not a file an update may carry" (2) | untouched |
| a file larger than listed / its hash differs / wrong kind | "more than the N bytes it may have" / "arrived damaged" / the push's reason (2) | untouched |
| the ESP is dirty and neither `update.iss` (a number without `done`) nor `update.try` explains it | "... was not cleanly unmounted ... (nothing on the ESP explains it ...)" (1) | untouched |
| power cut, crash during the write | as for a push (the same sequence) | each file old or new; `update.iss` already has the number (the table above) |
| the new files do not come up, or cannot reach the server | no self-confirmation; the watchdog restarts; the third start is the previous set; `update auto` then does nothing ("fell back") and the same manifest is "nothing new" | previous set back |

### What is not done or not verified

- Not tried on the Dell.
- The refusal of a dirty ESP that nothing explains has no test of its own.
- (Closed 2026-11-29.) A fetch's own deadline is only looked at while body bytes arrive, and a server that trickled its headers could hold a pull for a long time. libhttp now
  gives up a response header that is not complete 30 s after the connection (and one larger than 64 KiB), whatever arrives: docs/TLS.md, "Deadlines and limits of a fetch".
- Files are still fetched into memory (the kernel and the initrd, about 12 MiB together). Streaming them to `/tmp` was looked at and left: `/tmp` is tmpfs, that is memory
  too, and the install step (`update.c`, `upd_install`) takes buffers, so the gain needs an install that reads files. Redirects to another host are followed (the signature decides what is installed).
  **Streaming them to the ESP** (looked at again on 2026-11-29, agent `net-2`, and left for want of time and because the change belongs to `espgrant.c`): `esp_update()` takes every file
  as a buffer three times over: it stages `NAME.new` from it, compares the staged copy with it after the remount, and reads the *current* file into memory to keep it as `.old` (so an
  install holds the new and the old set at once). A streamed pull needs `esp_update()` to accept a file the caller has staged as `NAME.new` already (an `EspFile` with no data, its size and
  SHA-256: after the remount the staged file is hashed and compared with that, instead of with a buffer) and to copy the kept `.old` files in pieces, compared by hash. `update pull` would then
  open the ESP session in its detached worker first, write each body into `NAME.new` through a sink that hashes as it writes (the size limit and the per-file deadline as now), remove every
  staged file and change nothing else on a wrong size or hash, and hand the staged entries to `esp_update()`: the order of `update.iss`, `update.try`, the kept set and the renames stays as it is.
- The self-confirmation proves the network stack, HTTP, SHA-256 and ECDSA of the new build and nothing else (a broken desktop confirms itself; the `.old` set stays for `update rollback`).
- The files are held in memory while they are fetched (not in `/tmp`, which is RAM as well): a 24 MB set needs that much free memory.
- HTTPS uses the image's trust store (`/Hakurei/etc/ssl/cacert.pem`); plain HTTP is as safe for integrity, since the signature covers everything.

Pulls go through libhttp, which since 2026-11-24 speaks IPv6 too: a server name with AAAA and A records is tried over both families with a fallback (docs/NETWORK.md, "Names and families in the programs"), and `http://[addr]:port/` URLs parse.

## The first pull design (2026-10-24, for the record)

The text from here to "Writing the ESP" is the first design, written before the push existed. Where it differs from the code (it says "task 5", names `update URL`,
writes `PATH.new` during the download, and asks for the confirmation by `espgrant rm update.try`), the code and the section above are right.

### The owner's key (2026-11-29)

The signing key of the owner's machine was made on the development PC on 2026-11-29 (`serve-update.py keygen`, with the owner's go): key id `33e0cd73ec421632`.
Its private half is `~/.touhou-os/update-signing-key.pem` on that PC (not encrypted, so that a build can be signed without a passphrase; back it up: without it
the machine accepts no pulled update until a push brings it another public key); its public half is `assets/local/update/pubkey.hex` (git-ignored, like all of
`assets/local`), which `tools/build.py` puts into every image as `/Hakurei/etc/update/pubkey`. The Dell carries it since the push of `16a8b9f`. Neither half is in the
repository or in the public export.

### Tried on the Dell (2026-11-29)

The first pull on the real machine, with the owner's key: the image of `16a8b9f` (which carries the public key) was pushed as usual; then the development PC, on the
same home network (192.168.1.15), served the next build with `serve-update.py serve --no-cmdline --port 8099` (`--no-cmdline`: the Dell's own `cmdline.txt`, with its
`blk.rw=` volume and its other words, stays as it is), and `sudo update pull http://192.168.1.15:8099/` on the Dell verified the signature with its key
(`33e0cd73ec421632`), fetched and checked the kernel and the initrd (the loader in the manifest was left alone, as without `--loader`), recorded the number in
`update.iss`, installed on trial and restarted; the new start ran the pulled files (start 1 of 2, `update status` named version `77fced8`) and `update confirm`
made them the installed system. The same manifest again: "nothing new". A folder written by `serve-update.py export --no-cmdline --issued 1700000000 DIR` and
served by a plain `python -m http.server`: refused ("issued at 1700000000, before the last pull installed here ... rollback protection"), nothing changed.
**The automatic mode, the same evening:** the Dell's command line got `update.pull=http://192.168.1.15:8090/` (by a push of its whole line plus the word);
`remote-update.py publish` signed build `ccc3099` into `~/TouhouOS-updates` and `remote-update.py host` served it; after a restart the Dell's own `update auto`
fetched the manifest and both files 90 s into the start (21:34:18), installed them on trial, restarted, fetched the manifest again 3 minutes into the new start
(21:37:43) and confirmed itself: nobody logged in between the restart and the confirmation. A second round with build `3c4b714` (published 22:37,
fetched 22:39:42, confirmation fetch 22:43:06) went the same way, and `update status` then said `installed by the last pull: version 3c4b714, 2026-11-30 03:37:34 UTC
(from http://192.168.1.15:8090/)`. Not tried there yet: a pull over https, a pull from outside the
home network, a pulled build that does not come up (QEMU: `update_pull_hung_kernel_falls_back_and_is_not_pulled_again`). Notes: Windows let the
PC's Python accept the connection from the LAN without a prompt (an inbound rule for it existed); `serve` writes its start lines through a buffer, so when its
output goes to a file the file stays empty until it ends (`python -u` shows them at once).

### Quick start for the pull server (on the development PC)

```
python tools/serve-update.py keygen                     # once: ~/.touhou-os/update-signing-key.pem (private; back it up)
python tools/serve-update.py pubkey --format c          # the public key as a C header, to bake into the image (task 5)
python tools/build.py                                   # build/esp/ holds what will be offered
python tools/serve-update.py serve                      # http://0.0.0.0:8080/ ; prints the LAN address to give the OS
python tools/serve-update.py check http://127.0.0.1:8080/   # from another terminal: fetch and verify everything, like the OS will
```

Other commands: `manifest --out FILE` (sign without serving), `verify FILE [--pub KEY] [--src DIR]` (check a manifest and,
with `--src`, the files in a directory). `serve` and `manifest` take `--src DIR` (default `build/esp`), `--cmdline TEXT`,
`--no-cmdline`, `--version V` (default `git describe --always --dirty --tags`), `--issued SECONDS`; `serve` takes `--bind`
(default `0.0.0.0`; an address with `:` listens on IPv6) and `--port` (default 8080, 0 picks a free one). The server reads
the files once at start and serves exactly those bytes, so rebuilding while it runs changes nothing: restart it to publish
a new version. It needs the Python package `cryptography` and runs on Linux and Windows.

**The private key.** `keygen` writes a PKCS#8 PEM file with mode 0600 (`--encrypt` adds a passphrase, which the other commands
ask for or take from `TOUHOU_UPDATE_KEY_PASSPHRASE`). The path is `--out`, else `$TOUHOU_UPDATE_KEY`, else
`~/.touhou-os/update-signing-key.pem`; every command looks for the key in the same order (`--key` overrides). It refuses a path
inside the repository that git does not ignore, and it never replaces an existing key (images carrying the old public key would
stop accepting updates). `.gitignore` also lists `*update-signing-key*` and `.touhou-os/` as a second fence. Losing the key, or
having it stolen, means building an image with a new public key and flashing it the old way once.

**`cmdline.txt`.** `build/esp/cmdline.txt` is rewritten by every test run, so with the default `--src` the manifest carries
the default command line of `tools/mkimage.py` (`video=native blk.ro`) instead. **This replaces the installed command line**,
including words like `tz=EST5EDT,M3.2.0,M11.1.0`: pass the full line with `--cmdline "..."`, or `--no-cmdline` to leave the
installed `cmdline.txt` alone. With another `--src`, its `cmdline.txt` is used as it is.

## The manifest, format 1

An example (the values are illustrative; `manifest` prints a real one):

```
touhou-update 1
version 6df1c46-dirty
issued 1792866567
key 059309b9949415bb
file EFI/BOOT/BOOTX64.EFI 61440 6e1dd1cea0838fd30330930f4f5793b22a4a81333002837a9e10949865d782d0
file cmdline.txt 20 fdffa0a2ed6bf1c5a20afd074c0271eb4fc6ce1cc1acceca8a7b9083a3e1308d
file initrd.img 9437184 8cb98da706b53095cd217273ff6979674c8a84be52cb0d6a3968c5b5025ce3c5
file kernel.elf 1048576 c7c7fa131758d2e97e2ca28c304f8e323c66a81b60d862e6f9b29eef63e058df
end
signature 7a834581720c02d73dc942b7cd499d7b16dd600a893202a1633a29bb36effc1ff537c10089e09e7c6337641745d84d3d46e8e14ce71794eb52d5102247d98446
```

Exactly one byte sequence is valid for a given content, so a parser on the OS can be strict and small:

- Printable ASCII (0x20-0x7E) and LF only; no CR, no tab, no empty line, single spaces between fields, no trailing space, the
  file ends with LF. At most 4096 bytes in all.
- Line 1 `touhou-update 1`. Line 2 `version V`, V matching `[A-Za-z0-9][A-Za-z0-9._+-]{0,63}` (informational, shown to the user).
  Line 3 `issued N`, Unix seconds in decimal without leading zeros (at most 16 digits): the anti-rollback number. Line 4
  `key K`, 16 lowercase hex digits: the first 8 bytes of SHA-256 over the 65-byte public key (below).
- Then 1 to 16 lines `file PATH SIZE SHA256`, **in strictly ascending byte order of PATH** (so no duplicates). PATH is 1 to 8
  components joined by `/`, each matching `[A-Za-z0-9_][A-Za-z0-9._-]{0,63}`, at most 128 bytes: no leading `/`, no `.` or `..`,
  no backslash, no empty component. SIZE is decimal without leading zeros, at most 12 digits. SHA256 is 64 lowercase hex digits.
  Today the four paths are always `EFI/BOOT/BOOTX64.EFI`, `cmdline.txt`, `initrd.img`, `kernel.elf` (three if `--no-cmdline`).
- Then the line `end`. **The body, the signed bytes, is everything from the first byte up to and including the LF after `end`.**
- The last line is `signature ` and 128 lowercase hex digits: ECDSA over P-256 (secp256r1) with SHA-256 of the body, the
  signature as `r || s`, each 32 bytes big-endian (not DER). Nothing may follow its LF.

**The public key** that goes into the image is the uncompressed point `04 || X || Y` (65 bytes): `pubkey --format hex` prints
it, `--format c` prints `touhou_update_pubkey[65]` and `TOUHOU_UPDATE_KEY_ID`. These fit the primitives that exist in `libtls`
in `user/lib/tls` (`src/tlsint.h`), so the client needs no new crypto:

```c
/* body, body_len: the bytes up to and including "end\n"; sig: the 64 bytes decoded from the signature line */
u8 h[32];
tlsc_hash_once(TLSC_SHA256, body, body_len, h);
if (tlsc_ecdsa_verify(TLSC_P256, touhou_update_pubkey, 65, h, 32, sig, 32, sig + 32, 32) != 0) refuse();
```

`tlsc_ecdsa_verify` takes `r` and `s` as plain big-endian bytes and rejects zero or out-of-range values, which is why the
signature is raw `r || s` rather than DER. Both low and high `s` are valid; nothing depends on the signature being unique.
The client compares the `key` line with its own key id first only to say "signed by another key" instead of "bad signature".

## The HTTP side

`GET` or `HEAD`, HTTP/1.0 (one request per connection), always a `Content-Length`:

| Path | Answer |
|------|--------|
| `/manifest` | the signed manifest, `text/plain; charset=us-ascii` |
| `/files/PATH` | the file, `application/octet-stream`, for a PATH that is in the manifest, compared byte for byte |
| `/` | a short plain-text index |
| anything else | 404 |

A query string is ignored. Nothing is percent-decoded or normalised, so `/files/../x`, `/files/%2e%2e/x` and files that
are in the source directory but not in the manifest can never be reached (the tests try a list of such paths). There are no
ranges and no compression: the files are small and the client should be simple. The server logs one line per request to
standard error.

## Threats this covers, and those it does not

The LAN is not trusted: anyone on it can read and change the traffic. The signature covers the list, sizes and hashes (and
with them the kernel command line, so `blk.ro` cannot be stripped in transit), and each file is checked against its hash
before it is used, so a changed byte anywhere is refused. Replaying an older signed manifest is refused by `issued` (the
client keeps the last one it installed). Not covered: someone withholding updates (the client only learns that the server
did not answer), confidentiality (nothing here is secret), a stolen signing key (reflash with a new key), and a broken build
that is correctly signed (that is what the fallback below is for). The key has no expiry and format 1 has one key; a later
format could carry a list of accepted key ids.

## The intended update protocol (the client, task 5)

The ESP is never mounted by the policy today (only `HUMANVILLAGE` is), so the client, run as root, mounts it read-write for the
update and unmounts it at the end; on an installed disk under `blk.ro` that takes the ESP write grant (task 10, "Writing the ESP" below).
The steps, with the reason for each (steps 4 and 5 as written here leave a moment without `kernel.elf`; "Writing the ESP" below has an
order without that moment, which the client should use):

1. **Fetch and verify the manifest** (at most 4096 bytes): strict parse, key id, signature. Compare `issued` with the installed
   manifest (`update.mf` on the ESP, written by the previous update; none on a fresh install): refuse an equal or older one
   unless `--force`. Nothing is written yet.
2. **Plan.** Files whose installed copy already has the listed size and SHA-256 are skipped. Check the free space: the worst case
   is the current files, the `.new` files and the `.old` files at once, and the ESP is 64 MiB. Not enough room: stop here.
3. **Download each changed file to `PATH.new`** (`kernel.elf.new`, `initrd.img.new`, `cmdline.txt.new`, `EFI/BOOT/BOOTX64.EFI.new`),
   reading at most SIZE bytes, then flush, then **read it back from the disk and check size and SHA-256 again** (this catches a bad
   write as well as a bad download). Any failure: delete the `.new` files and stop; the installed system is untouched.
4. **Keep the previous set**: delete old `kernel.old` / `initrd.old` / `cmdline.old`, rename `kernel.elf` to `kernel.old`, `initrd.img`
   to `initrd.old`, `cmdline.txt` to `cmdline.old` (only for files that change). The kernel and its initrd come from the same
   build (syscall numbers move between builds), so they are kept and restored as a pair, not the kernel alone. The `.old` names
   are 8.3 names, so the loader can open them through the firmware without long-name support.
5. **Rename each `PATH.new` to `PATH`**, the loader (`BOOTX64.EFI`) last. A power cut between steps 4 and 5 leaves `kernel.elf`
   missing and `kernel.old` present: the loader's fallback (below) boots the previous set.
6. **Arm the trial**: write `update.try` (one line: `issued` and `version` of the new manifest) and copy the new manifest to
   `update.mf`; flush, unmount the ESP, ask for a reboot.

**The loader cannot be protected this way.** The firmware always starts `EFI/BOOT/BOOTX64.EFI`, so a broken new loader means
booting from the stick once. The client should skip the loader when its hash did not change (the usual case) and could offer
`--no-loader`.

## Writing the ESP (task 10: the ESP write grant and a power-cut-safe order)

Under `blk.ro` an installed system's ESP is read-only; root gets it read-write for one mount through the **ESP write grant**
(`BLKESPGRANT` on the ESP's partition node, then `mount -o rw,espgrant`; rules, scope and release in [INSTALL.md](INSTALL.md), "The ESP
write grant"). The grant ends with the unmount or with the program, so a crashed updater leaves the ESP mounted read-only, not writable.
`user/bin/kappabox/espgrant.h` has the pieces for the client, and the `espgrant` applet uses them:

```c
EspSession s;
char err[400];
if (esp_open(&s, NULL, 0, err, sizeof err)) fail(err);          // root; the grant and a read-write mount on /BambooForest/espgrant.PID
EspFile f[] = { { "kernel.elf", k, klen }, { "initrd.img", i, ilen } };
if (esp_update(&s, f, 2, 1, say, err, sizeof err)) fail(err);    // the sequence below; 1 = keep the current files as .old
esp_close(&s);                                                   // sync, unmount, hand the grant back
```

**The sequence** (`esp_update()`; `espgrant [-k] put SRC NAME [SRC NAME]...` from the shell):

1. Check the free space: the new files, plus the `.old` copies with `-k`, next to the current files. Not enough: stop, nothing changed.
2. **Stage**: write every file as `NAME.new`, then `sync`. Data, FAT and directory entry reach the disk in that order (the FAT cache's
   flush classes), with a device cache flush between them.
3. **Compare from the disk**: unmount, take a fresh grant, mount again (the page cache is gone), and compare every `NAME.new` byte for
   byte with what it should hold. Any difference: delete the `.new` files and stop; nothing else changed. (The client compares the
   SHA-256 of the manifest here as well.)
4. **Keep** (`-k`): copy each current `NAME` to `OLD.new`, `sync`, rename `OLD.new` over `OLD` (`kernel.elf` -> `kernel.old`,
   `initrd.img` -> `initrd.old`, `cmdline.txt` -> `cmdline.old`, `EFI/BOOT/BOOTX64.EFI` -> `EFI/BOOT/BOOTX64.old`: the extension
   replaced, so the names stay 8.3), `sync`. A copy rather than a rename, so `NAME` exists at every moment.
5. **Replace**: for each file, the loader (`EFI/...`) last, rename `NAME.new` over `NAME` and `sync` before the next one.
6. Unmount, close the grant.

**The rename over an existing file** is what makes step 5 safe, and it needed a change in the FAT driver (`fatd_replace_file()` in
`kernel/fs/fat_dir.c`, called by `fat_rename()`). Before, the new entry went into free slots, the target's old entry was marked deleted
and its clusters freed, all in the cache, and the cache writes the FAT before the directory: a cut in between left `kernel.elf` pointing
at clusters the FAT already called free. Now, when the new entry set has as many slots as the replaced one (always, for the same name):
(1) the source's old entry is removed and everything the cache holds is flushed; (2) the target's entry is rewritten **in place** to point
at the source's clusters and flushed; (3) only then are the target's old clusters freed. A cut after (1) leaves the old file and the new
data as lost clusters; after (2) the new file and the old data as lost clusters; never a missing name, a cross-link or an entry that points
at free clusters. Names whose entry sets differ in size (a long name over a short one) take the old path.

What a cut leaves, step by step (checked by `espgrant_power_cut`, see Tests):

| Cut during | `NAME` on the ESP | Leftovers the checker may report | Boots |
|------------|-------------------|----------------------------------|-------|
| 2, writing or flushing `NAME.new` | old | a partial `NAME.new` or none, lost clusters, FAT copy 2 behind, stale FSInfo, the dirty flags | old |
| 3, comparing | old, `NAME.new` complete | (clean, or the dirty flags) | old |
| 4, keeping | old; `OLD` the previous copy or the new one | `OLD.new`, lost clusters | old |
| 5, inside the rename, before the in-place write | old, `NAME.new` gone | its clusters lost | old |
| 5, after the in-place write | new | the old clusters lost until freed, FSInfo stale | new |
| 5, after the rename | new | FAT copy 2 behind, stale FSInfo, the dirty flags | new |

With two files (kernel and initrd) a cut between their renames leaves a new kernel with the old initrd. Both are complete, so the
loader starts the kernel, but they belong to different builds; that is a failed trial for the fallback below. So the client should
**arm the trial (`update.try`) and keep the `.old` set before the first rename**, not after the last one as step 6 above says: then a cut
anywhere in step 5 boots on trial and falls back to the `.old` pair if the mix does not come up.

**After a cut the ESP is flagged dirty** (the flags are set before the first write and cleared by every `sync` that finds nothing left to
write). The loader does not care, but the next `espgrant` mount fails with "was not cleanly unmounted" until the volume has been checked
or `-f` is given (it then stays flagged). The client should run the dirty-volume check (`shared/fatck.c`, merged 2026-11-03) before it writes; given the table above, `-f` after a cut is safe in practice but leaves lost clusters behind.

The loader's **"confirm this boot"** step (fallback step 3 below) is `espgrant rm update.try` (or `esp_open()`, `unlink`, `esp_close()`).

## The fallback in the loader (task 5)

What the loader does at each start, using the NVRAM trick of `start_count()` in `boot/main.c` (a non-volatile variable counting
starts):

1. No `update.try` on the ESP: normal start (`kernel.elf`, `initrd.img`, `cmdline.txt`). If `kernel.elf` is missing or not a valid
   ELF (a cut between steps 4 and 5) and `kernel.old` exists, boot the old set and add `update.fellback` to the command line.
2. `update.try` exists: read one fixed-name variable (for example `TouhouUpdateTry`, holding a hash of the `update.try` contents
   and a count). A different hash means a new trial: count from 0. Increment and write it back. While the count is at most N
   (2 is a fair default; a word `update.tries=N` in `cmdline.txt` could change it), boot the new set with `update.trial=COUNT` added
   to the command line. Above N, boot `kernel.old` + `initrd.old` + `cmdline.old` and add `update.fellback`. One fixed variable
   name (instead of one name per update, as `start_count()` does per build) keeps NVRAM from filling up with dead counters.
   If the variable store refuses the write, do not trust the count: treat it as above N only if `kernel.old` exists, and log it.
3. **Confirming the boot** is the OS's job, since the kernel has no UEFI runtime services after the exit call: when the system is
   up (later than the kernel's own `boot complete` line: init has started and the login screen or desktop came up, so a broken
   initrd also counts as a failed update) and the command line has `update.trial`, a root step mounts the ESP, deletes `update.try`
   and unmounts (`espgrant rm update.try`, through the ESP write grant). A kernel that panics, hangs or reboots before that never confirms, and after N starts the loader takes the old set.
4. With `update.fellback` the OS tells the user (the `update` tool's status, and a kernel log line in the theme: the shrine's
   gap closed and Yukari brought the previous kernel back) and `update --rollback` renames the `.old` set back into place and deletes
   `update.try`, so the fallback is not repeated on every start.

## Tests

`python -m unittest discover -s tests/host -p "test_*.py" -v` (also `python tests/host/test_serve_update.py -v`), 31 cases, a few
seconds, no QEMU and no compiler; skipped without `cryptography`. They cover the exact canonical bytes, rejection of every
non-canonical variant (CRLF, tabs, double spaces, unsorted or duplicate files, `..` and absolute paths, upper-case hex, leading
zeros, a DER signature, trailing data), a sign/verify round trip and the OS-side check done independently, a changed byte at
every seventh position of the body, changed signatures (`r`/`s` swapped, zero, equal to the group order), a wrong key, changed,
truncated and extended files, key storage (mode 0600, no overwrite, encrypted keys, refusal inside the repository), and the
server on `127.0.0.1` port 0: files byte-exact, `HEAD`, the reference client, a server that sends a changed file, and 404 for
traversal attempts and unlisted files. The client tests in QEMU (good update, bad signature, bad hash, VM killed during the write)
belong to task 5 and will reach this server at `10.0.2.2` through QEMU's user-mode network.

The ESP side has its QEMU tests already (task 10, `python tests/run_all.py espgrant_`, `tests/case_espgrant.py`; INSTALL.md lists all
three). `espgrant_power_cut` is the "VM killed in the middle of the write" test for the sequence above: a copy of an installed NVMe disk
(`text user=root blk.ro`) boots alone, `/tmp/new.elf` is the installed kernel plus 400000 bytes (an ELF with trailing bytes still loads),
the disk's writes are throttled to 4 per second (QMP `block_set_io_throttle`), `espgrant put /tmp/new.elf kernel.elf` starts, and QMP
`quit` pulls the plug a random 0 to 2.5 s after a given step line. On the host: no checker error worse than lost clusters, a FAT copy 2
that lags, a stale FSInfo or a chain longer than its file (the dirty flags are warnings); `kernel.elf` byte for byte the old or the new
kernel; the other files unchanged; then the disk boots alone, the loader's `kernel.elf N bytes` line names that kernel, and `espgrant run
true` is refused on a dirty ESP and works on a clean one. `TOUHOU_ESP_CUT_RUNS` (default 4), `TOUHOU_ESP_CUT_SEED`, `TOUHOU_ESP_CUT_AT`
(a step: `staging`, `staged`, `synced`, `verified`, `replacing`, `replaced`) and `TOUHOU_ESP_CUT_IOPS` change it.

Results (Ubuntu 24.04, QEMU 8.2, TCG, `TOUHOU_TIMEOUT_SCALE=3`): 4 default runs (cuts after `replacing`, `staging`, `replacing`,
`verified`) pass; 16 runs cut after `replacing` (seeds 1000-1015) pass and cover every state of the table above: the old kernel with
the new data lost (seed 1012), the new kernel with the old clusters lost (1005, 1006, 1011), the new kernel with only FAT copy 2 or
FSInfo behind, and the old kernel untouched. **Control**: the same 10 seeds (1000-1009) with the in-place replacement switched off (the
FAT driver's old rename) failed once: seed 1006 left `/kernel.elf: chain runs into a free cluster` (the entry still pointed at the
old kernel, whose clusters the FAT had already freed), an ESP that does not boot.

## State when paused

*(Written before the push over ssh existed, about the pull design only; "Pushing over ssh" at the top is the current state.)*

Written on 2026-10-24, branch `cloud/update-server` (from `main` `6df1c46`).

- **Done:** `tools/serve-update.py` (keygen, pubkey, manifest, serve, verify, check), the format above, the host tests (all 31 pass
  on Linux with Python 3.13 and `cryptography` 50.0.1), `.gitignore` entries for signing keys, this page.
- **Not verified:** the tool on Windows (written for it: `pathlib`, no POSIX-only calls except the file mode, which Windows ignores);
  a real `build/esp` (the tests use made-up files; `python tools/build.py` could not run here before task 1); serving to another
  machine on a real LAN or to QEMU at `10.0.2.2`.
- **Not started:** everything on the OS side: the `update` tool, the baked-in public key, the loader fallback, the boot confirmation,
  the client's QEMU tests.
- **Task 10 (2026-10-24, branch `cloud/esp-grant`):** the ESP mount for the update exists: the ESP write grant, `espgrant` and
  `espgrant.h` (`esp_open`, `esp_update`, `esp_close`), the power-cut-safe sequence and the FAT rename order above, tested in QEMU
  (`espgrant_`). Not on real hardware.

## How to resume

1. (Done: libtls is in main.) The client needs `libtls`'s SHA-256 and `tlsc_ecdsa_verify`, which are internal
   (`tlsint.h`); expose the two calls (or link the client against the library's internals) rather than writing new crypto.
2. Generate the owner's key on the owner's PC (`keygen`), then `pubkey --format c --out shared/update_pubkey.h` (a public key may be
   committed; the build could also take it from an environment variable so that forks use their own).
3. Write the client following "The intended update protocol" and the loader part of "The fallback in the loader"; the parser must
   accept exactly what `parse_body`/`split_manifest` in `tools/serve-update.py` accept (port the cases of
   `tests/host/test_serve_update.py` to the client's own test). Write the ESP with `esp_open()` / `esp_update()` / `esp_close()` of
   `user/bin/kappabox/espgrant.h` (make `update` a kappabox applet next to it), in the order of "Writing the ESP": `update.try` and the
   `.old` copies before the first rename; the boot confirmation is `espgrant rm update.try`.
4. QEMU tests: run `serve-update.py serve --bind 127.0.0.1 --port 0` from the test (or `make_server()` in-process, as the host tests
   do), point the guest at `http://10.0.2.2:PORT/`, and cover a good update, a bad signature (sign with another key), a bad hash
   (`UpdateServer` with a changed file, as in `test_tampered_file_on_the_wire_refused`), and the VM killed in the middle of the write.

## Plan B: the loader updates the OS over the firmware's network stack (2026-10-24)

The OS's own driver for the Dell's I219 does not transmit yet (docs/NETWORK.md). The firmware's driver does the card well (it can PXE boot), and the loader has boot services until the kernel
starts, so the update can run there, before any OS driver is involved:

* `boot/netdiag.c` already has the plumbing: it finds the firmware's `EFI_SIMPLE_NETWORK_PROTOCOL`, initialises the adapter, waits for the link, sends a hand-built DHCP DISCOVER and reads the OFFER
  (`netdiag` on the kernel command line; the report lands in `TOUHOU.LOG`). It needs "Enable UEFI Network Stack" in the Dell's BIOS setup.
* The step after it: use the firmware's TCP4 and DHCP4 protocols (the safe floor of every UEFI network stack; `EFI_HTTP_PROTOCOL` where present) for `GET manifest` and the files from
  `serve-update.py`, check them with the same rules as the OS client (ECDSA P-256 over SHA-256, a manifest not older than the installed one, never the system clock), write `*.new` to the boot ESP
  through the firmware's own file system driver, rename, keep `kernel.old`/`initrd.old`. The primitives (SHA-256, P-256 verification) exist in `libtls` (`user/lib/tls`);
  they have to be made freestanding and shared (`shared/`) for the loader. Plan A (the OS client, task 5) needs the OS driver, plan B does not.
* Tests can use QEMU + OVMF (its network stack has SNP for virtio-net and e1000e: `net_loader_netdiag` already sends a DHCP exchange through it) and `serve-update.py` on the host.
