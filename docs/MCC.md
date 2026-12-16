# mcc: Marisa's compiler (with mld and mar)

TouhouOS can compile programs for itself. `mcc` is a C compiler that runs on the system and produces static x86-64
TouhouOS executables, `mld` is the linker it calls, `mar` the archiver. The source (`user/bin/mcc/`) is plain C that
`mcc` itself accepts, so the system can rebuild its own compiler, and the result is byte for byte the program that built it.

| Command | Where | What |
|---------|-------|------|
| `mcc`, `cc` | `/ScarletDevilMansion/bin/mcc`, `/ScarletDevilMansion/bin/cc` | driver: preprocess, compile, link (`-c`, `-E`, `-o`, `-I`, `-D`, `-U`, `-l`, `-L`, `-s`, `-M`...) |
| `mld` | `/ScarletDevilMansion/bin/mld` | linker: objects and archives to an executable with the layout of `user/user.ld` |
| `mar` | `/ScarletDevilMansion/bin/mar` | archiver: `mar rcs libx.a a.o b.o`, `t`, `x`, `d` |
| manuals | `mcc(1)` (also `cc`), `mld(1)`, `mar(1)` | `man mcc` |

All three are one program (`mcc`) that looks at `argv[0]`; `/ScarletDevilMansion/bin/cc`, `/ScarletDevilMansion/bin/mld` and `/ScarletDevilMansion/bin/mar` are links (`EXTRA_LINKS` in
`tools/build.py`). On a host without links: `mcc --mld ...` and `mcc --mar ...`.

## Using it

```
reimu@gensokyo ~ $ cat hello.c
#include <stdio.h>
int main(void) { puts("Hello from Gensokyo!"); return 0; }
reimu@gensokyo ~ $ mcc hello.c -o hello && ./hello
Hello from Gensokyo!
reimu@gensokyo ~ $ cd /ScarletDevilMansion/src/mcc && mcc main.c -o /tmp/mcc2 && /tmp/mcc2 --version
mcc 0.1 -- Marisa Kirisame's compiler, a C11 subset for x86-64 TouhouOS (ze!)
```

A compile error is `file:line: error: text`, the source line, a caret and a remark in Marisa's voice (the plain message
stays first, see THEMING.md); compilation stops at the first error and no object is written.

## The pipeline

```
 file.c --tokenize--> tokens --preprocess--> tokens --parse--> AST (typed) --codegen--> machine code + relocations
                                                                                          |
                          crt0.o, libgap.a, libkappa.a ... --mld--+-- ELF .o in memory --+--> static ELF executable
```

Everything is one translation unit: `user/bin/mcc/main.c` includes the `.inc` files in this order.

| File | Role |
|------|------|
| `mcc.h` | shared types: `Token`, `Type`, `Node`, `Obj`, ELF structures |
| `util.inc` | allocation, byte buffers, hash map, file reading |
| `type.inc` | the type objects, `add_type` (types of expressions, usual arithmetic conversions) |
| `lex.inc` | diagnostics, the tokenizer, number and string literals, `mcc_strtod` (the same result in every build of mcc) |
| `pp.inc` | the preprocessor: Prosser's hide sets, `#`/`##`, `__VA_ARGS__` and `__VA_OPT__`, `#include`/`#include_next`/`#pragma once`, `#if` in 64-bit arithmetic (the unevaluated side of `&&`, `||`, `?:` may divide by zero, `__has_include`), predefined macros, `-E` output |
| `parse.inc`, `expr.inc` | declarations, struct layout, initializers, constant folding, expressions, statements, builtins, atomics |
| `x86.inc` | output sections, relocations and the instruction encoder (`mov`, `lea`, ALU, SSE, jumps) |
| `asm.inc` | inline assembly: constraint handling and the small AT&T assembler |
| `gen.inc` | the code generator: AST to machine code, the System V calling convention, `va_arg`, atomics |
| `obj.inc` | data emission and the ELF64 relocatable object writer |
| `ld.inc` | `mld` |
| `ar.inc` | `mar` |
| `main.c` | the drivers `mcc`, `mld`, `mar` |
| `include/` | the freestanding headers that belong to the compiler (`stddef.h`, `stdarg.h`, `stdint.h`, `limits.h`, `float.h`, `stdbool.h`...) |

### Code generation

A plain accumulator machine, as in chibicc (on which the parser design is modelled, written from scratch for this project): an
expression leaves its value in `rax` (integers, pointers, the address of a struct) or `xmm0` (`float`, `double`);
binary operators evaluate the right operand, push it, evaluate the left one and pop the right one into `rdi`. Cheap peepholes
avoid the push/pop when the right operand is a constant or a local variable, loads and stores of variables with a known `rbp`
or `rip` address use that address directly, comparisons feed `jcc` without materialising 0/1, a `jmp` to the label that follows
it is dropped again, and the stack slots of locals in sibling blocks (and the temporaries of finished statements) are shared,
which keeps recursive programs within the stack; the locals of a statement expression keep theirs until the enclosing statement
ends (an expression around it may hold a temporary across it: `x += MIN(a, b)`, a bug the mcc-built kernel found). Integer operations and casts whose operands are constants are folded when the
tree is typed (`add_type` and `new_cast` in `type.inc`, with the wrap-around of the target type), so `(char)300`, `1 << 12` or
`sizeof(x) * 4` cost no instructions. `long double` is `double`.

The compiler's own recursion (the parser, `add_type` and the code generator walk the tree recursively) is deep for generated
sources: the driver runs the whole compile on a 256 MiB pthread stack and falls back to the main thread (8 MiB) if the thread
cannot be made. A 4,000-term expression chain compiles.

Calls follow the System V AMD64 convention, so objects made by clang and by mcc mix: integer and SSE registers, structs up to
16 bytes classified per eightbyte, bigger ones in memory (and returned through a hidden pointer), `al` = number of vector registers
for variadic calls, `va_list` with the real 24-byte layout and 176-byte register save area. Thread-local variables use the
local-exec model (`mov rax, fs:0; lea rax, [rax + x@tpoff]`, `R_X86_64_TPOFF32`), which is what `user/libc/src/pthread.c` expects.

Unused `static` functions and variables, and `static inline` functions nobody calls, are not emitted. Strings and `const`
data go to `.rodata`; uninitialised data to `.bss` (tentative definitions are not COMMON). Identical string literals of a
translation unit are one object (`"" == ""`), as with gcc and clang; some programs depend on it.

`memcpy`, `memmove` and `memset` (and so `__builtin_memcpy` and friends) with a constant size are expanded in line when the
callee is the library function: `memcpy` and `memset` up to 64 bytes, `memmove` up to 32 (all loads before all stores), `memset`
only with a constant fill byte. libgap's versions are `rep movsb`, which costs hundreds of cycles to start on an emulated
machine, and portable code writes unaligned loads as `memcpy(&v, p, 8)`.

### Objects and the linker

`mcc` writes ordinary ELF64 `ET_REL` objects (`.text .data .rodata .bss .tdata .tbss`, `.rela.*`, `.symtab`, `.note.GNU-stack`)
with `R_X86_64_PC32`, `PLT32`, `64` and `TPOFF32` relocations. The driver keeps the objects in memory and hands them to the
linker; with `-c` it writes them. `__attribute__((section("name")))` adds named sections after the six (`x86.inc`, at most 58 per
file): a function's goes in an `AX` section, const data in `A`, other data in `AW`; an uninitialised variable takes no file space
only in a section whose name starts with `.bss`. Two kinds of object in one named section (a function and a variable, const and
writable data) are gcc's "section type conflict", an error.

`mld` reads relocatable objects and GNU/BSD `ar` archives (those of `llvm-ar` included, `libgap.a` is one) and lays the program
out like `user/user.ld`: text at 0x400000 (file offset 0x1000), then rodata, then data/tdata/bss each on its own page, a
PT_TLS segment, entry `_start`. Archive members are pulled in until no undefined symbol can be satisfied (the order of
libraries does not matter), weak and COMMON symbols are handled, `GOTPCREL(X)` and `GOTTPOFF` get a small GOT in the data
segment, `TPOFF32` uses the formula of libgap's thread start-up. It defines `__tls_*` for libgap. The output has a section table
and a symbol table (unless `-s`), so `llvm-objdump -d` works on the programs it makes. `@FILE` arguments are response files (the
words of FILE).

**The kernel link mode** (`mld --layout FILE [--ksyms OUT]`, self-hosting milestone M5, [SELFHOST.md](SELFHOST.md)): instead of
`user.ld`'s fixed layout, the image is laid out by a small spec of mld's own, not a linker-script parser. One directive per line:
`entry SYM`, `base ADDR`, `segment NAME rwx` (a new PT_LOAD on a new page), `section NAME [ALIGN]` (its start aligned to ALIGN and to
its inputs), `input PATTERN...` (input sections by name, `.text.*` as a prefix, `COMMON` for common symbols: object by object in
command-line order), `align N`, `symbol NAME` (`NAME = .;`). `user/bin/mcc/kernel.layout` is `kernel/linker.ld` in those words
(`tests/host/test_mcc_kernel.py` keeps the two in step). An allocated input section no `input` line takes is an error, and so are GOT
and thread-local relocations. A symbol defined between two sections belongs to the next one when it starts there (as `__kernel_start`
does for ld.lld). `--ksyms OUT` writes the kernel's backtrace table (`kernel/ksyms.c`): the symbols `llvm-nm` would call `T t W w`,
by address then name, one per address, the format `tools/build.py` makes from `llvm-nm -n`; linking clang's own kernel objects with
mld gives byte for byte the table of ld.lld's kernel (`selfhost_kernel_mld`).

## Language support

C11 without variable-length arrays and complex numbers. Everything of a normal program works: all declarators, structs, unions,
bit-fields, anonymous members, flexible array members, designated and nested initializers (also of automatic variables),
compound literals, statement expressions, case ranges, `_Generic`, `_Static_assert`, `typeof`, `_Alignas/_Alignof`, `_Bool`,
`long long`, `float`/`double`, `inline`, `restrict`, `_Thread_local`, `__func__`, `goto`, string and character literals including
wide ones, K&R-style calls to undeclared functions. The builtins are listed in `mcc(1)`: `__builtin_va_*`, `offsetof`,
`bswap`, `clz/ctz/popcount`, `__atomic_*`, `__sync_*`...

Not supported (a clear error, or documented ignoring): variable-length arrays, `_Complex`, computed `goto`, `alloca`, K&R
function definitions, x87/SSE inline assembly, `-S` (there is no assembly text; use `llvm-objdump -d`), shared objects. `__attribute__` is parsed; `packed`, `aligned`, `weak`, `used`, `section` and `cleanup` are honoured,
wherever they are written: before the declaration, after a declarator (`static u64 pt[512] __attribute__((aligned(4096)));`) and on
struct members. Until 2026-12-15 the attributes after a declarator were dropped, so such an `aligned(4096)` or `weak` had no effect.
`cleanup(fn)` calls `fn(&var)` when the variable's block ends and before a `return` (after its value is computed), a `break` or a
`continue` that leaves the block, also for variables of a `for` clause; a `goto` while such a variable is in scope and a cleanup
variable in a statement expression are refused. A local variable cannot ask for an alignment above 16 (the frame is 16-byte aligned):
an error. Several declarators in one declaration may be functions (`long f(int), g(int), x;` at file scope; in a block a
variable after a function declarator is refused). Warnings do not exist.

`-mgeneral-regs-only` (the kernel's switch): the prologue of a variadic function saves no `%xmm` register, and any floating-point
code the compiler would generate is an error at its expression; a cast of a constant floating-point expression to an integer
(`(int)(1.5 * 2)`) is folded instead. `-mno-red-zone` needs nothing (mcc never stores below `%rsp`: every temporary is pushed),
and neither does `-mcmodel=kernel` (every reference is RIP-relative or a 64-bit absolute, which reaches the top 2 GiB).
`SOURCE_DATE_EPOCH` in the environment fixes `__DATE__` and `__TIME__` (reproducible builds, as gcc and clang do).
`__builtin_add_overflow` and `__builtin_sub_overflow` work for 64-bit operands and result of one signedness and for operands of up
to 32 bits; `__builtin_memcpy`, `memmove`, `memset`, `memcmp`, `strlen`, `strcmp`, `strncmp`, `strcpy`, `strncpy`, `strchr` and
`strrchr` work without a declaration of the library function (they call it, or expand it in line as above).
`__builtin_frame_address(N)` and `__builtin_return_address(N)` follow N saved frame pointers (N must be a constant; every mcc
function keeps `%rbp`, so the chain is always there).

## Tests

`python tools/build.py` first (the tests use `build/initrd.img` and the staged system root `build/mcc-root`), then
`python tests/run_all.py mcc` and `... mld`:

| Test | Where | What it proves |
|------|-------|----------------|
| `mcc_preprocessor` | host | `mcc -E` produces the token stream of `clang -E` for a macro torture file (`tests/mcc/pp1.c`) and every libgap header |
| `mcc_diagnostics` | host | 16 mistakes give `file:line: error: ...`, a caret, Marisa's remark, exit status 1 and no object |
| `mcc_object_files` | host | objects are valid ELF (`llvm-readobj`, `llvm-objdump`), `mar` archives are read by `llvm-ar` and `llvm-nm` |
| `mcc_corpus` | QEMU | the 16 programs of `tests/mcc` (arithmetic, pointers, structs, floats, varargs, control flow, statics and TLS, calls, declarators, preprocessor, algorithms, data structures, SHA-256/CRC32, atomics, inline assembly, memcpy/memmove/memset and string literals) compiled on the host print the expected text |
| `mcc_on_guest` | QEMU | `mcc` running on TouhouOS compiles and links `tests/mcc/guest/*.c` (stdio, libm, pthreads with TLS and atomics, loopback sockets, fork/pipe/exec/signals, inline assembly), error handling, `-c` followed by `mld` |
| `mcc_selfhost` | QEMU | stage 2 (the compiler built on the host by the gcc-built stage 1), the guest's stage 2 (built by the clang-built `/ScarletDevilMansion/bin/mcc`) and stage 3 (built by stage 2) are the same file; stage 3 compiles programs correctly and writes the same objects and executables as the clang-built compiler |
| `mcc_kappabox` | QEMU | all of kappabox (about 130 applets, 15,000 lines) compiled by mcc passes the 95-line shell test table |
| `mld_relinks_clang` | QEMU | programs relinked by `mld` from clang's objects run like the originals |
| `mld_got_relocations` | QEMU | an object made by `clang -fPIC` (so full of `GOTPCREL` relocations) is linked statically by `mld` and runs |
| `mcc_libgap` | QEMU | libgap itself (all of it but `math.c`, which uses x87, and `setjmp.asm`), compiled by mcc, links with `utest` compiled by mcc and passes the OS's own user-space suite (libc, fork/exec, signals, mmap, 22 thread sections) |
| `mcc_userland` | QEMU | libgap, the five libraries and 34 programs of `user/bin` and `user/sbin` (init, login, gapsh, the greeter, the compositor, the panel...) all built by mcc replace the clang builds in the initrd: the desktop comes up, `utest` passes, the shell test table passes |
| `mcc_driver_options` | host | `-D -U -I -include -E -o -c -s -M`, error exits, undefined and duplicate symbols |
| `mcc_fuzz` | host | 40 random programs (integer expressions over every type, compound assignments, floating point) print the same numbers when built by mcc and by gcc |
| `test_mcc_kernel.py` | host (`python tools/hosttest.py discover -s tests/host -p "test_mcc_kernel.py" -v`) | 14 tests of what the kernel needs: named sections and `used`, attributes after declarators, `-mgeneral-regs-only`, `cleanup`/overflow builtins/library builtins against gcc, the refusals, `mld --layout` and `--ksyms`, `kernel.layout` in step with `kernel/linker.ld`, and the code model on eight real kernel files |
| `selfhost_kernel_mld`, `selfhost_kernel_mcc`, `selfhost_kernel_guest` | QEMU | the kernel linked by mld from clang's objects, then compiled by mcc, then built inside a guest: see SELFHOST.md, M5 |

The expected output of the programs is the output of the same sources built by gcc against glibc (the corpus is portable C;
`tools/mcc_lintest.sh` does that comparison in WSL), so `.out` files are independent of mcc.

Beyond these test cases, the whole userland built by mcc (everything but the calculator, whose engine uses x87 assembly, and
libgap's `math.c` and `setjmp`) was run against the repository's other suites: put `build/mcc-user/{bin,sbin}/*` into a private
copy of the initrd (`U.make_esp` in `tests/mcc_util.py`) and point `tests/run_all.py` at it. That run (123 tests: apps, audio,
awk, bc, dc, diff, patch, games, image, kshell, vi, pnote, pager, shrine, notebook, sketchbook, selftests, crash, blk, usb, gui,
danmaku, sound) gave 111 PASS and 12 FAIL; all 12 are in the two newest GUI editors (8 `notebook_*`, 4 `sketchbook_*`). For
notebook two causes were found and fixed afterwards (see "State when paused"): `notebook --selftest` compares `""` with `""` and
needs merged string literals, and its `nb_memmove` is written with `__builtin_memcpy(&x, p, 8)`, which was a `rep movsb` library
call per 8 bytes (the editor's benchmark ran 25 times slower than the clang build). The sketchbook failures were not looked at.

### The host build

The Windows clang on the development machine has no C library, so the host copy of mcc is built with the Linux gcc of WSL:
`bash tools/mcc_host.sh` produces `build/host/{mcc,mld,mar}` (tests/mcc_util.py runs it). `MCC_ASAN=1 bash tools/mcc_host.sh`
builds `mcc-asan` with the address sanitizer. `tools/mcc_lintest.sh FILE.c...` compiles with mcc and gcc, links both against
glibc and compares what they print; `tools/mcc_compile_all.sh` compiles every C file of the OS tree and lists what mcc cannot
digest yet. The programs mcc makes are TouhouOS ELF files: they only run in QEMU (except the differential tests, which link the
objects against glibc).

| Tool | What |
|------|------|
| `tools/mcc_host.sh` | builds `build/host/{mcc,mld,mar}` with the gcc of WSL |
| `tools/mcc_lintest.sh` | one or more files: mcc and gcc, same output? (the differential test the `.out` files come from) |
| `tools/mcc_fuzz.py` | `--count N --seed S`: random integer and floating-point programs, mcc against gcc (a small Csmith without undefined behaviour) |
| `tools/mcc_stress.sh` | the same comparison, with timing, for whatever generated programs you put in `build/stress/` (many locals, many functions, big tables, odd struct shapes) |
| `tools/mcc_compile_all.sh` | compiles every C file of the OS tree, reports what fails |
| `tools/mcc_build_libgap.sh`, `tools/mcc_build_userland.sh` | libgap, or the whole userland, built by mcc into `build/mcc-libgap`, `build/mcc-user` (used by `mcc_libgap`, `mcc_userland`) |
| `tools/mcc_userland_suites.py` | runs suites of `tests/run_all.py` against an initrd whose programs are the mcc builds of `build/mcc-user` (`--none`: the clang baseline) |
| `tools/mccroot.py` | stages the system root (`include/`, `lib/`, `src/mcc/`) for the initrd and for the host tests |
| `tools/mcc_kernel.py` | the kernel by mcc + mas + mld (`--mcc DIRS` mixes in clang's objects, `--guest-tree` writes what a guest builds it from): SELFHOST.md, M5 |
| `tools/mcc_kernel_suites.py` | runs suites of `tests/run_all.py` with the mcc-built kernel in `build/esp` (and puts the clang one back) |

## The system root

`tools/mccroot.py` stages the tree the compiler expects under `$MCC_ROOT` (default `/ScarletDevilMansion`), copies it into the
initrd, and the host tests use `build/mcc-root`:

```
include/        libgap headers, shared/*.h, the headers of libkappa, libfairy, libz, libimg, libaudio
lib/mcc/include/  the compiler's own headers (stddef.h, stdarg.h, limits.h ...); libgap's limits.h uses #include_next to reach it
lib/            crt0.o  libgap.a  libkappa.a  libfairy.a  libaudio.a  libimg.a  libz.a
src/mcc/        the source of the compiler
```

`user/libc/include/errno.h` has one change for mcc: under `#ifdef __MCC__` it reads the thread pointer with
`__builtin_thread_pointer()` instead of inline assembly.

## Limits

- Inline assembly: GNU extended asm works (`asm.inc`): operands in registers, memory or immediates, the `a b c d S D` constraints,
  matching operands, named operands, register variables, numeric local labels, and a small AT&T assembler for the integer
  instructions programs use (see `mcc(1)`). x87 and SSE instructions are not understood, so `user/libc/src/math.c` and the
  calculator's engine still need clang; the rest of libgap is built by mcc in the `mcc_libgap` test. File-scope `asm` is
  ignored with a warning.
- Code quality: no register allocation, no constant propagation across statements; programs run perhaps 3 to 5 times slower than
  clang -O2 output, and code that leans on the optimiser (a byte loop clang turns into `memcpy`, tiny helpers it inlines) can be
  far slower: the notebook editor's benchmark was 25 times slower until `memcpy` of a constant size was expanded in line. The
  obvious next steps are keeping locals in callee-saved registers and a peephole pass over the byte buffer.
- Diagnostics stop at the first error; there are no warnings. The parser recovers from nothing. `#pragma pack` is ignored.
- `long double` is `double`; there is no x87 code.
- A Windows-native build of the host tools would need a small C runtime shim (no hosted headers are installed); WSL is used instead.
- To add a language feature: parser in `parse.inc`/`expr.inc`, type rules in `type.inc` (`add_type`), code in `gen.inc`, then a program
  in `tests/mcc/` (check it with `tools/mcc_lintest.sh`, then save gcc's output as `NAME.out`).

## State (2026-12-15, self-hosting milestone M5: the kernel)

mcc, mas and mld build the kernel, which boots and passes `selftest` and `utest`; a guest builds the same kernel byte for byte
(SELFHOST.md, M5). What changed in the compiler for it: named sections and `used`; `cleanup`; attributes after declarators and on
members (they were dropped); `-mgeneral-regs-only`; several function declarators in one declaration; the library builtins without a
declaration; `__builtin_add/sub_overflow`; `sidt`/`sgdt`; `SOURCE_DATE_EPOCH`; `__builtin_return_address(N)` with N > 0; mld's
`--layout`, `--ksyms` and `@FILE`. Code generation bug fixed: the locals of a statement expression shared their slots with a temporary
of the expression around it (`x += MIN(a, b)`). With the final compiler the host tests and `mcc_corpus mcc_on_guest mcc_selfhost
mcc_kappabox mcc_libgap mcc_userland mld_relinks_clang mld_got_relocations` and the `selfhost_` group pass (SELFHOST.md, M5, has the list);
`mcc_kappabox`'s host compile of kappabox took 8 of its allowed 10 minutes on a WSL loaded by other sessions (and timed out once).

## State (2026-11-03, after the self-hosting round: see [SELFHOST.md](SELFHOST.md))

The parked work was squash-merged onto the tree of 2026-11-03 and run for the first time since its newest edits. In QEMU `mcc_corpus`, `mcc_on_guest`, `mcc_selfhost`
(stage 2 = stage 3, the guest's too), `mcc_kappabox`, `mld_relinks_clang`, `mld_got_relocations`, `mcc_libgap` and `manual` pass; so do the host tests. Changes since:

- **Inline assembly** grew SSE (`movdqu movntdq pxor paddd pshufd movd movq ...` on `%xmm0-15`), x87 with the `"t"`/`"u"` constraints (the FPU stack is emptied after every statement that
  uses it), and the kernel's privileged instructions (`rdmsr wrmsr wbinvd lgdt lidt ltr invlpg clflush fxsave fxrstor ldmxcsr rdrand lretq`, `mov` to and from `%cr0-15` and the segment
  registers, `label(%rip)`, `%c`). `fldt`/`fstpt` stay refused: `long double` is a double here, so the calculator is still built by clang. Tests: `tests/mcc/inlineasm2.c`
  (against gcc), `tests/host/test_mcc_kasm.py` (60 statements, byte for byte against gcc).
- **Qualified copies of incomplete struct types** (`const struct S *` before `struct S {...}`) now join the definition (`tests/mcc/incomplete.c`).
- **The whole userland but the calculator** builds with `python tools/mcc_userland.py` (parallel, 10 s; libgap's `crt0.o` and `setjmp.o` come from `mas`, libm from mcc's x87 asm).
  The 12 GUI tests that failed with the parked branch pass: `notebook`, `sketchbook` 28 of 28 (the merged string literals and the inline `mem*` expansion were the causes).
- `tools/mcc_compare.py` runs any suites with the clang build and with the mcc build and prints where they differ; `tools/mcc_bench.sh` compares speed with gcc;
  `tools/mcc_kernel.sh` compiles the kernel's 90 C files (all pass).
- `mcc_userland` (tests/case_mcc.py) now uses `tools/mcc_userland.py` and requires that the calculator is the only fallback.

## How to resume

1. `python tools/build.py`, then the host tests (`python tests/run_all.py mcc_preprocessor,mcc_diagnostics,mcc_object_files,mcc_driver_options,mcc_fuzz` and
   `python tools/hosttest.py discover -s tests/host -p "test_mcc*.py"`).
2. The QEMU suites through the limiter: `python tools/qemu-slot.py -- python tests/run_all.py mcc,mld,selfhost_,manual`.
3. After a change of the compiler: `python tools/mcc_userland.py && python tools/mcc_compare.py notebook,sketchbook,shell,utest`.
4. Ideas, by value: keep locals in callee-saved registers and avoid the push/pop for simple operands (the biggest speed gain: SHA-256 is 26 times slower than gcc -O2 because every
   `rotr` is a call and every operand a stack slot); a real 80-bit `long double` (the calculator); `#pragma pack`; named sections and `-mgeneral-regs-only` for the kernel
   (SELFHOST.md, M5); a real `-S`.
