# Self-hosting: TouhouOS builds TouhouOS

The aim: the system rebuilds itself without a host PC. The host today (`tools/build.py`) uses LLVM, NASM and Python; this page records how far
the system's own tools have come: a C compiler (`mcc`, with `mld` and `mar`), a `make` (`mmake`) and an assembler (`mas`). Written 2026-11-03 by
the self-hosting agent; the compiler itself is described in [MCC.md](MCC.md).

## Where it stands

| Stage | State | Proof (test, how to run) |
|-------|-------|--------------------------|
| M1 mcc on today's tree | done: the parked branch (squashed) builds and its tests pass in QEMU | `mcc_corpus mcc_on_guest mcc_selfhost mcc_kappabox mld_relinks_clang mld_got_relocations mcc_libgap manual`; host: `mcc_preprocessor mcc_diagnostics mcc_object_files mcc_driver_options mcc_fuzz` |
| M2 userland built by mcc | done but for the calculator (80-bit `long double`); the 12 failed GUI tests of the parked branch pass | `python tools/mcc_userland.py`, then `python tools/mcc_userland_suites.py notebook,sketchbook` (28 of 28 pass); wider run below |
| M3 the OS rebuilds its userland on itself | done: `make` in a guest rebuilds libgap, kappabox, mmake, mcc and mas, the result runs and a second guest boots with the rebuilt kappabox | `selfhost_rebuild_userland`, `selfhost_mmake_guest`, `selfhost_touch_fat` |
| M4 an assembler | done: `mas` writes the very same ELF objects as NASM 3.02 for the nine `.asm` files and for a 12-file corpus | `python tools/hosttest.py discover -s tests/host -p "test_mas.py"`, `selfhost_mas_guest` |
| M5 the kernel by mcc + mas + mld | done but for two `.asm` files mas cannot assemble (NASM's objects stand in): all 156 C files by mcc, 9 of 11 `.asm` by mas, linked by `mld --layout`; boots, passes `selftest` and `utest`; a guest builds the same kernel byte for byte | `python tools/mcc_kernel.py`, `selfhost_kernel_mld selfhost_kernel_mcc selfhost_kernel_guest`; host: `test_mcc_kernel.py` (section M5 below) |

## Reproducing each stage (Windows PC with WSL's Ubuntu, as `the project's internal briefs` describes)

```
python tools/build.py                                   # the normal (LLVM) build; the initrd now carries /ScarletDevilMansion/src
python tools/mcc_userland.py                            # the whole userland by the host mcc (about 10 s): build/mcc-user/{bin,sbin}, report.json
python tools/qemu-slot.py -- python tests/run_all.py mcc_,mld_,selfhost_            # the guest tests
python tools/qemu-slot.py -- python tools/mcc_userland_suites.py notebook,sketchbook  # any suites against the mcc-built programs (--none: the clang baseline)
python tools/mcc_compare.py shell,utest                 # both, one after the other, and a table of where they differ
python tools/hosttest.py discover -s tests/host -p "test_mmake.py"   # mmake against GNU make (66 Makefiles)
python tools/hosttest.py discover -s tests/host -p "test_mas.py"     # mas against NASM
python tools/hosttest.py discover -s tests/host -p "test_mcc_kasm.py"
wsl.exe -e bash tools/mcc_bench.sh                      # speed of mcc's code against gcc
wsl.exe -e bash tools/mcc_kernel.sh                     # which kernel files mcc can compile (one by one; tools/mcc_kernel.py builds and links the kernel)
python tools/mcc_kernel.py                              # the kernel by mcc + mas + mld: build/mcc-kernel/{kernel.elf,esp,report.json} (M5 below)
```

Inside a TouhouOS guest (nothing here needs the host):

```
cd /ScarletDevilMansion/src
make OUT=/tmp/build            # libgap, kappabox, mmake, mcc, mas: about a minute in QEMU without KVM
make OUT=/tmp/build install DESTDIR=/tmp/newroot   # to /tmp/newroot/ScarletDevilMansion/bin (BINDIR, where the system's programs live)
make -n                        # what would be rebuilt
mas -o crt0.o libc/crt0.asm    # the assembly sources are built by mas when /ScarletDevilMansion/bin/mas exists
```

`/ScarletDevilMansion/src` holds the sources of libgap (`libc/`), kappabox, mmake, mas and mcc, the `Makefile` (from `user/bin/mmake/selfhost.mk`) and
`gen-applets.awk` (which writes the applet table that `tools/build.py` writes on the host). The libraries other than libgap (`libkappa.a`, `libfairy.a`, ...)
and the headers come from the system root next to it; rebuilding them is the same recipe as the host tool's (`tools/mcc_userland.py`), they are not in the
guest Makefile because the command-line system does not need them.

## The tools

- **mcc / mld / mar** ([MCC.md](MCC.md)): C11 subset to static ELF, linker, archiver.
- **mmake** (`user/bin/mmake/mmake.c`, manual `mmake(1)`, linked as `make`): variables with all assignment flavours, `$(...)` functions, conditionals,
  `define`, `include`, pattern and static pattern rules, `.PHONY`, order-only prerequisites, automatic variables, `-f -C -n -s -k -i -B -j`. 66 Makefiles run through
  GNU make 4.3 and mmake give the same output and files (`tests/host/test_mmake.py`, with AddressSanitizer). Left out: parallel jobs, suffix rules, target-specific
  variables, `vpath`, `$(eval)`, secondary expansion, deletion of intermediate files. Differences found on the way and kept: a command without shell syntax is
  started directly, as GNU make does (the kernel limits one `exec` argument to about a kilobyte, so `sh -c "<a link line with 50 objects>"` fails with
  E2BIG); a missing program falls back to TouhouOS's shell, `/ScarletDevilMansion/bin/gapsh`.
- **mas** (`user/bin/mas`, manual `mas(1)`): NASM-syntax x86-64 assembler: preprocessor (`%macro %rep %assign %define %if %include`, `%+`, `%%labels`), expressions,
  sections and attributes, `global/extern/equ/db..dq/resb../incbin/align/times`, the integer instruction set of insn.inc with NASM's encoding choices
  (branch relaxation, `83 /r` immediates, accumulator forms, `mov r32, imm32`). The output is NASM's layout byte for byte (ELF header, section
  headers, `.symtab` with locals before globals, `.strtab` in symbol creation order, `.rela.*`, padding to 16). `-g -F dwarf` are accepted and ignored (no debug sections).
  The names of `%%labels` are NASM's too (`..@N.name` is in `.symtab`): N counts every macro call and also each directive that NASM implements as a standard macro (one
  number for `bits default cpu section segment extern global common static incbin absolute`, two for `align` and `alignb`; probed with NASM 3.02,
  `tests/mas/numbering.asm`); a lone word on a line is a label unless it is an instruction without operands (`stac` and `clac` were missing from that list when the
  kernel started to use them, and `selfhost_mas_guest` caught it on 2026-11-17).
  Left out: floating point, SSE/AVX, segment and control registers, `bits 16/32`, `org`, other object formats.

## File times (the "check utimes and the clock" item)

- `touch` did not touch: the old applet ignored every option and never changed an existing file's time, so `make` could not be told that a file changed.
  It now calls `utimes()`: `-c -a -m -t [[CC]YY]MMDDhhmm[.ss] -d DATE -r FILE`, and plain `touch f` sets the modification time to now (`user/bin/kappabox/fileops.c`, the one
  applet changed outside the self-hosting files).
- `utimes` works on tmpfs and on FAT (`selfhost_touch_fat` reads the directory entries back with the host's FAT reader: FAT keeps even seconds, 1980-2107).
- Times are whole seconds everywhere. mmake rebuilds when a prerequisite is **newer** (greater), so a file edited in the same second its target was built looks
  unchanged: tests use `touch -t` with explicit times instead of relying on the clock, and the manual page says so. Targets built in one run are always newer than
  their inputs whatever the clock says. With a stale clock (the Dell's RTC says 2025) objects get a time older than the sources' mtimes from the image, so the
  next `make` rebuilds everything once more: wasteful, never wrong.

## mcc against the LLVM build

- **Size** (stripped, 45 programs of user/bin and user/sbin, the calculator excluded from the ratio's meaning because it is the clang build): 13.3 MB against 7.8 MB, **1.71 times**;
  `kappabox` 1.25 MB against 0.73 MB.
- **Speed** (`tools/mcc_bench.sh`, host-native, checksums identical in all compilers; ms, lower is better):

  | kernel | mcc | gcc -O0 | gcc -O2 | mcc / -O2 |
  |--------|-----|---------|---------|-----------|
  | quicksort 1.5 M ints | 300 | 166 | 98 | 3.1 |
  | sieve to 20 M | 190 | 138 | 73 | 2.6 |
  | SHA-256 of 24 MiB | 1637 | 214 | 63 | 26 |
  | Mandelbrot 400x300 | 115 | 28 | 10 | 11.5 |
  | hash table, 400 k formatted keys | 60 | 58 | 42 | 1.4 |

  The accumulator code generator keeps every operand on the stack and never inlines (`rotr` is a call): fine for most programs, painful for hot arithmetic loops.
- **Compile speed**: the host build of the whole userland (700 files) takes 10 s on 14 threads; in a guest (QEMU, no KVM) libgap + kappabox + mmake + mcc + mas rebuild in about a minute.
- **Tests**: the parked branch's 12 failed GUI tests (8 notebook, 4 sketchbook) pass: `notebook` and `sketchbook` 28 of 28 with the mcc-built programs. See "Wider run" for the rest.

## What was found and fixed on the way

| Where | Finding |
|-------|---------|
| `tests/case_mcc.py` | `mcc_selfhost` compared an executable with a file it never wrote; the compiler's stage 2 = stage 3 claim itself holds in QEMU (also with the newest edits) |
| mcc | `const struct S *p` (or a typedef name, or `volatile`) written before `struct S` is defined kept an incomplete copy of the type: `p->ops->lookup(...)` was "member access in an incomplete type" (six kernel files, `vfs.h`). Fixed, test `tests/mcc/incomplete.c` |
| mcc | inline assembly: SSE moves/operations and x87 with the `t`/`u` constraints (libm, the compositor's copy loop); `fldt`/`fstpt` stay refused on purpose (mcc's `long double` is a double) |
| gcc vs x87 asm | `fscale` with a `"st(1)"` clobber leaks an x87 stack slot per call under gcc (NaN after eight calls); mcc empties the FPU stack after each statement that touches it and does not |
| kappabox `touch` | see "File times" |
| kernel `exec` | one argument longer than about 1 KB fails (`Argument list too long`): the hardening branch raises the limits; mmake works around it |

## Known gaps of the toolchain

- mcc: no VLAs, `_Complex`, `alloca`, computed `goto`, K&R definitions; `long double` is a double (the calculator needs the real 80-bit type and x87 code generation,
  `fldt`/`fstpt` in asm are refused); no register allocation; diagnostics stop at the first error; `-S` is not supported; `#pragma pack` is ignored.
- The calculator (`user/bin/calculator`) is the one program still built by clang, and so is the code of two libraries: libtls (`unsigned __int128`) and **libjs** (added by the JavaScript engine's merge on 2026-11-03: its headers use `__builtin_signbit`,
  which mcc does not know, and `vm.c` dispatches with computed `goto`, which mcc does not have; a `switch` fallback under `#ifdef __MCC__` in vm.c would do). `mcc_userland` lists both as allowed fallbacks.
- mmake and mas: see above.
- The host tools (`mcc_userland.py`, the tests) need WSL or Linux with gcc, because the host mcc is a Linux program.

## M5: the kernel by mcc + mas + mld (2026-12-15)

**State:** every C file of `kernel/` and `shared/` (156) is compiled by mcc with `-mgeneral-regs-only`, nine of the eleven `.asm` files are
assembled by mas, and mld links the lot with the kernel's layout; the kernel boots in QEMU and passes `selftest` and `utest`
(`selfhost_kernel_mcc`). The same build runs inside a guest, from the sources on its disk with the guest's own mcc, mas, mld and make, in
16 to 18 s, and gives the very same bytes as the host's build; a second guest boots that kernel and passes `selftest` (`selfhost_kernel_guest`).
Two `.asm` files are still NASM's objects (below).

```
python tools/build.py                                    # clang's objects (for any mix), the ESP, the guest's toolchain in the initrd
python tools/mcc_kernel.py                               # build/mcc-kernel/kernel.elf and esp/ (all by mcc + mas + mld), report.json
python tools/mcc_kernel.py --mcc kernel/lib,kernel/mm    # only those directories by mcc, the rest clang's objects: localises a failure
python tools/mcc_kernel.py --mcc none --asm nasm         # clang's and NASM's objects linked by mld: the linker alone
python tools/mcc_kernel.py --epoch 1765843200 --guest-tree   # __DATE__ fixed (SOURCE_DATE_EPOCH); the tree a guest builds from
python tools/qemu-slot.py --slots 3 -- python tests/run_all.py selfhost_kernel_         # the four QEMU tests below (each builds its kernel
                                                                                        # into build/mcc-kernel-TAG unless one is fresh)
python tools/hosttest.py discover -s tests/host -p "test_mcc_kernel.py" -v              # 14 host tests
python tools/qemu-slot.py --slots 3 -- python tools/mcc_kernel_suites.py crash_,cow_   # any suite of tests/run_all.py with the mcc kernel
                                                                                        # in build/esp for the run (the clang one goes back after)
```

The host build is one script (`build/mcc-kernel/build.sh`) in one WSL call, so it waits once for `tools/wslcap.py`'s lock; `report.json`
has what was built by what, the `.asm` files that fell back to NASM, and the seconds each phase took inside WSL.

| Test | What it proves |
|------|----------------|
| `selfhost_kernel_mld` | clang's and NASM's objects linked by `mld --layout`: the backtrace table is byte for byte the one of ld.lld's kernel (every text symbol at the same address), `selftest` passes: the linker alone |
| `selfhost_kernel_mcc` | everything by mcc + mas (+ the two NASM objects) + mld: `selftest`, `utest`, and `crash=pf` gives a panic whose backtrace walks mcc's frames and names `crash_test` and `kmain` from mld's table |
| `selfhost_kernel_mixed` | fs, net, linux, sys and lib by mcc, the rest by clang: the two compilers' objects call each other across every subsystem boundary; `utest` |
| `selfhost_kernel_guest` | a guest with the sources in its initrd runs `make` (mmake) with its own mcc, mas and mld: 156 compiles, 10 assemblies, 2 links in 16 to 18 s; the kernel is the host's byte for byte; a second guest boots it, `selftest` |
| `tools/mcc_kernel_suites.py crash_,cow_` | other suites with the mcc kernel: the nine `crash_` tests (every deliberate fault gives its diagnosable panic) and the four `cow_` tests of the native fork pass (2026-12-15; the four `cow_linux_*` were not run: building their Linux programs waited too long on the shared WSL) |
| `test_mcc_kernel.py` (host) | sections and `used`, attributes after declarators, `-mgeneral-regs-only`, `cleanup`, the builtins and frame walks against gcc, the refusals, `mld --layout`/`--ksyms`, `kernel.layout` in step with `kernel/linker.ld`, and the code model on eight kernel files (nothing below `%rsp`, no `R_X86_64_32`/`32S`, no `%xmm`) |

In a guest whose initrd holds that tree (`selfhost_kernel_guest` puts it at `/kernel-src`):
`cd /kernel-src && export SOURCE_DATE_EPOCH=1765843200 && make OUT=/tmp/kbuild` writes `/tmp/kbuild/kernel.elf`.

What it took, step by step (the brief's order):

1. **Named sections.** `__attribute__((section(...)))` reaches the object file for variables and functions, `used` keeps a static nothing
   refers to (the `INITCALL` entries are exactly that), and mld places any named input section. The attributes after a declarator
   used to be dropped altogether, so `static u64 g_early_pdpt[512] ALIGNED(4096)` (kernel/gfx/fb.c) would have been an unaligned page
   table: they count now, on struct members too.
2. **`-mgeneral-regs-only`**: no `%xmm` saves in variadic prologues, and any floating point the code generator would emit is an error
   (the kernel has none: it compiles).
3. **The kernel link mode**: `mld --layout user/bin/mcc/kernel.layout` (a 45-line spec of mld's own, kernel/linker.ld in its words: MCC.md,
   "Objects and the linker") and `--ksyms` for the backtrace table; `tools/mcc_kernel.py` links twice as `tools/build.py` does. Proof
   of the linker alone: clang's own objects linked by mld give byte for byte the backtrace table of ld.lld's kernel (so every text
   symbol is at the same address) and pass `selftest` (`selfhost_kernel_mld`).
4. **The code model** needed nothing: mcc never stores below `%rsp` (every temporary is pushed: no red zone), and its references are
   RIP-relative or 64-bit absolute, which reach the top 2 GiB; no `R_X86_64_32`/`32S` comes out of mcc. Frames: the biggest are like
   clang's (about 1.9 KiB, `initrd_unpack`), but 4,312 functions have a frame against clang's 934, so deep paths use more of the 16 KiB
   kernel stacks; `utest` and the full boot do not overflow them.
5. **What the kernel needed from mcc besides** (each found by compiling or booting it): several function declarators in one declaration
   (`kernel/linux/calls.h`), `__builtin_memcmp`/`memcpy`/`memset` without a declaration (`net6.h`, `inflate.c`), `__builtin_add_overflow`
   (`ntfs_core.c`), `sidt`/`sgdt` in inline assembly (`msrsafe.c`), `cleanup` (`FILE_REF` in `do_mmap`: without it every mapped file kept
   a reference), and one code generation bug: **a statement expression's locals gave their stack slots back while the expression around
   them still had a live temporary there**. `x += MIN(a, b)` is `tmp = &x, *tmp = *tmp + ({ _a = a; ... })`, tmp was made after the
   statement expression was parsed, got `_a`'s slot, and `_a = 0x1000` overwrote the pointer: the first mcc kernel passed `selftest`
   and panicked in `phys_run` (ahci.c) on a full boot, with a backtrace from mld's own table. The slots now stay reserved until the end
   of the enclosing statement (userland code with the same pattern was affected as well). Also fixed on the way: `__builtin_return_address(N)`
   and `__builtin_frame_address(N)` ignored N (the kernel only asks for 0).

**Test results of 2026-12-15** (the final compiler of this branch, through `tools/qemu-slot.py`): `selfhost_kernel_mcc`,
`selfhost_kernel_guest`, `selfhost_kernel_mixed` and `selfhost_kernel_mld` pass. `selfhost_kernel_mld` failed twice in a row with
`SELFTEST FAIL` in the scheduler test's timing (`sleeper=1` and `5` where 15 are expected in 400 ms) while the PC was loaded by ten
agents, and passed right after in one run with the plain `selftest` of the clang build and `selfhost_kernel_mcc`: the byte-identical
kernel had passed at 14:17, so this is the guest losing ticks, not mld. The mcc kernel is slower and comes closer to that limit
(`sleeper=17` in the same run); with the mcc kernel `crash_` 9 of 9 and the native `cow_` 4 of 4; the existing `mcc_preprocessor mcc_diagnostics
mcc_object_files mcc_driver_options mcc_fuzz mcc_corpus mcc_on_guest mcc_selfhost mcc_kappabox mcc_libgap mld_relinks_clang
mld_got_relocations selfhost_mmake_guest selfhost_rebuild_userland selfhost_mas_guest selfhost_touch_fat` pass; the host tests of
`test_mcc_kernel.py` (14) pass, and so does `mcc_userland` (the whole userland built by mcc boots the desktop, `utest`, the shell table).

**Measured** (2026-12-15, QEMU TCG on the development PC; the PC was shared with nine other agents, so the times are rough):

| | clang -O2 + NASM + ld.lld | mcc + mas + mld |
|---|---|---|
| `.text` | 1,077,248 bytes | 2,129,920 bytes (1.98 times) |
| `.rodata` / `.data` / `.bss` | 233,472 / 3,304 / 1,634,304 | 221,184 / 3,576 / 1,634,304 |
| backtrace table (`.ksyms`) | 2,808 symbols, 80,832 bytes | 4,977 symbols (statics clang inlined), 137,064 bytes |
| kernel.elf as loaded (no debug sections) | 1,532,976 bytes (llvm-objcopy of the build) | 2,709,704 bytes |
| functions with a stack frame / the largest | 934 / 1,896 bytes (`initrd_unpack`) | 4,312 / 1,952 bytes (`initrd_unpack`) |
| compile of the 156 C files, one after the other, host CPU | 252 s with `-O2 -g`, 86 s with `-O0` (Windows clang, the busy PC) | 2.3 s (the Linux build of mcc on WSL's own file system) |
| the same in the WSL build over `/mnt/c` (two runs) | 77 s for the whole OS by `tools/build.py` | 65 to 115 s (6 jobs) + 9 s mas + 2 links of 25 to 38 s: the 9P file system and the load, not the tools (a link uses 0.03 s of CPU) |
| the whole kernel built inside a guest (1 CPU, no KVM) | (no clang in the guest) | 16 to 18 s (two runs): 156 `mcc`, 10 `mas`, 2 `mld` |
| the same commands on both kernels (the clang-built userland; guest seconds from `/proc/uptime`, the better of two runs): boot to the shell prompt | 1.4 s | 5.2 s (3.7 times: the initrd's gzip is inflated by mcc's code) |
| `dd if=/dev/zero of=/dev/null bs=512 count=100000` (system calls) | 1.31 s | 2.20 s (1.7 times) |
| `cp -r` of the compiler sources twice on tmpfs | 0.43 s | 0.86 s (2.0 times) |
| 100 runs of `true` (fork, exec, exit) | 0.51 s | 1.06 s (2.1 times) |
| 4 MiB through two `cat`s (pipes) | 0.58 s | 1.49 s (2.6 times) |

**Not done / approximated:**

- `kernel/arch/x86_64/trampoline.asm` (the AP start-up code) and `kernel/arch/x86_64/msrsafe.asm` are beyond mas, which does 64-bit code
  without segment or control registers. Both come from NASM (the normal build's objects; the guest gets them as prebuilt files in its
  tree; `tools/mcc_kernel.py` reports them as `asm_fallback` and `--strict` refuses them). What mas needs (it is not one of this
  milestone's files): `mov Sreg, r16` (`8E /r`; `mov es, ax` is `8E C0`) and `mov r16, Sreg` (`8C /r`) for msrsafe.asm; for the
  trampoline `bits 16` and `bits 32` (the operand- and address-size defaults, so `66`/`67` prefixes flip), `mov` to and from
  `cr0`/`cr3`/`cr4` (`0F 22 /r`, `0F 20 /r`), `mov` between segment registers and r16, `o32 lgdt [m]`, `jmp far dword [m]`
  (`FF /5`, with `66` in 16-bit code), `jmp far [r32 + disp]`, `rdmsr`, `wrmsr`, `wbinvd`, and 32-bit addressing (`[ebx + disp]`).
- The lock checker of `kernel/sched/spinlock.c` takes `__builtin_return_address(0)` in `giant_lock_slow`, which `irq_save` (an inline
  function of `cpu.h`) calls: clang inlines `irq_save`, so the address is where `irq_save` was called; mcc does not inline, so the
  address is always inside `irq_save`. Only that diagnostic's text differs (`__builtin_return_address(1)` under `#ifdef __MCC__` would
  name the caller; a kernel change, not made).
- The tests boot one processor (the suite's default). One manual run with four (`TOUHOU_SMP=4`, `selftest`): the three others start
  through the (NASM) trampoline into mcc's `ap_main`, park and take their NMIs; `SELFTEST PASS`. Not a test, and phases C and E were
  not in this tree.
- Unverified on hardware (the Dell): only QEMU.
- `cleanup` with `goto` is refused (the kernel's one use has none); `__builtin_add_overflow` for mixed 64-bit signedness is refused.
- Header dependencies are not tracked by the guest's Makefile (a full build each time).

**Next, by value:** (a) mas: `bits 16`/`bits 32` and the segment and control registers, so that the trampoline and msrsafe.asm come from
mas too and no object of the kernel is NASM's (the list above); (b) the speed of mcc's kernel code (twice as big, two to four times
slower: the inflate of the initrd at boot shows it most): keep locals in callee-saved registers, inline `static inline` one-liners;
(c) the guest installs the kernel it built on its ESP and restarts into it (the update path of docs/UPDATE.md), so that TouhouOS
rebuilds and boots itself without the host; (d) `tools/mccroot.py` could ship `kernel.layout` with the compiler's sources
(`/ScarletDevilMansion/src/mcc`), and the guest tree could become part of the initrd's `/ScarletDevilMansion/src`.

## What the last runs showed (2026-11-03, on `agent/selfhost` merged with `main` at 50e4985)

| Run | Result |
|-----|--------|
| core, QEMU through the limiter: `mcc_ mld_ selfhost_ manual` | all 16 `mcc_`, `mld_`, `selfhost_` tests PASS (two needed their own test fixed first: `mcc_corpus`, whose x87 test relied on `f2xm1` out of range, and `mcc_kappabox`, whose library list predated libtls/libhttp). `manual` FAILS on `main`'s `vncd.pw:14` (verbatim line 102 columns, limit 78), not on anything of this branch (my `mas.pw` had the same problem and is fixed) |
| `mcc_userland`: the whole userland built by mcc (45 programs but the calculator; libgap's `crt0.o`/`setjmp.o` from mas) boots the desktop, passes `utest` and the 95-line shell table | PASS (58 s) |
| `mcc_libgap`: libgap compiled by mcc links with `utest` and passes the OS's own user-space suite | PASS |
| `notebook` + `sketchbook` (28 GUI tests) with the mcc-built programs (before the merge of `main`) | 28 of 28 PASS; the parked branch had failed 12 of them |
| the focused comparison on the merged tree (`notebook sketchbook vi awk bc diff` with the mcc-built programs, `tools/mcc_userland_suites.py`) | at the time of writing: `bc_language`, `bc_mathlib` (libm by mcc's x87 asm), `awk_big_input`, `diff_formats`, `diff_dirs` PASS; `awk_checks` and `bc_dc_manual_pages` fail only because of the two over-wide manual lines above (`patchouli --check-all`); the GUI part of the run had not finished, see the log in `build/logs/final-compare-mcc.log` if it is still on disk |
| host: `test_mmake` (66 Makefiles against GNU make 4.3), `test_mas` (9 project files + 12 corpus files byte-identical with NASM 3.02), `test_mcc_kasm` (60 statements byte-identical with gcc), `mcc_preprocessor mcc_diagnostics mcc_object_files mcc_driver_options mcc_fuzz` | all PASS |
| `bash tools/mcc_kernel.sh` | 90 of 90 C files of `kernel/` and `shared/` compile |

**Not compared**: the other ~120 userland tests (explorer, media, games, danmaku, accounts, ssh, audio ...) were not run against the mcc-built programs on the merged tree. A first slice of that
wide run (12 tests: accounts, apps, audio) passed before it was stopped to merge `main`. The command is above (`tools/mcc_compare.py FILTER`); the whole thing is about two hours on a loaded PC.

A fix that came from the merge of `main`: the new library **libtls** uses `unsigned __int128` (in `tlsint.h` and for real in `bn.c`), which mcc does not have, so its 17 files stay clang objects in the mcc
userland (`report.json`: `fallback`). Only `bn.c` needs the type for arithmetic; the other 16 would compile if mcc accepted the typedef and refused the arithmetic (an incomplete type named `__int128`: ten lines in `declspec`).

## State when paused / how to resume

State: branch `agent/selfhost` holds everything above, committed and merged with `main` (50e4985). Nothing is half-done on disk. The parked branch's claim (stage 2 = stage 3) holds; its newest edits
ran in QEMU for the first time here and passed; the old GUI failures were the merged string literals and the inline `mem*` expansion, both already in that branch.

To resume, in this order:

1. `python tools/build.py`, then `python tools/mcc_userland.py` (10 s) and look at `build/mcc-user/report.json`: `fallback` should list `bin/calculator` and the `user/lib/tls/src` files only.
2. `python tools/qemu-slot.py -- python tests/run_all.py mcc_,mld_,selfhost_,manual` (about 10 minutes): all pass. (`mcc_corpus` and `mcc_kappabox` were fixed after the core run of the merged tree: the first for an x87 test that
   depended on QEMU's handling of `f2xm1` out of range, the second for a hard-coded list of libraries; rerun them first.)
3. The wide comparison: `python tools/mcc_compare.py "notebook,sketchbook,explorer,media,diff,jobctl,accounts,login,pnote,image,bc,vi,threads,snake,kshell,desktop,danmaku,awk,apps,utest,shell,patch,pager,minesweeper,lock,games,dc,shrine,hidpi,audio,sshcrypto,etc_,time_" --retry-failed`.
   A test that fails with mcc and passes with clang is a compiler bug until proved otherwise; the harness overrides a test's own ESP (`tools/mcc_userland_suites.py` replaces `esp=` for every guest), so
   tests that bring their own initrd files (media, some ssh) fail in both columns and mean nothing there: change it to leave a test's own `esp` alone.
4. Then, by value: (a) `__int128` as a refused type so that libtls compiles (above); (b) the calculator needs a real 80-bit `long double`; (c) the speed of mcc's code (SHA-256 is 26 times slower than gcc -O2): keep scalars in
   callee-saved registers, inline `static` one-liners like `rotr`; (d) M5, in the order of the list above (named sections first); (e) build the other libraries inside the guest (`libkappa`, `libfairy`, ...: the same recipe as the
   host tool) so that the whole userland, not only the command-line part, rebuilds on the OS; (f) `mmake`: parallel jobs would help on a machine with KVM.
5. Things to tell the owner: `touch` was a no-op for existing files (fixed in `user/bin/kappabox/fileops.c`, the one applet changed outside the self-hosting files); one `exec` argument is limited to about 1 KB in the kernel on `main`
   (mmake avoids `sh -c` for plain commands because of it); the Dell's stale clock makes `make` rebuild everything once after each boot's first build (never wrong).
