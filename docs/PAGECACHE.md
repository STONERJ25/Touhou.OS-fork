# The page cache and the shared zero page

Until 2026-11-29 a private file mapping was read in full at the moment it was made: every process that mapped `libc.so.6` paid
2 MB and the time to read it, and every native program paid its whole file data at each `exec` (a living `/ScarletDevilMansion/bin/sleep`, the kappabox
multicall binary that is most of the commands, cost 2.2 MB). Now a mapping only remembers its file, and a page is read when it is first touched;
every mapping of the same page of the same file maps the same physical page, read-only and marked copy-on-write, and the first write
gives the writer a copy of its own (the copy-on-write machinery of [COW.md](COW.md)). Reading untouched anonymous memory maps one
global page of zeros. The code is `kernel/mm/pagecache.c` (header `kernel/include/pagecache.h`) and the not-present branch of
`uvm_fault_locked` in `kernel/sys/uvm.c`. Sources: the Intel SDM vol. 3A (4.5, the page-table entry), POSIX `mmap`, and what a real
Linux shows (`tests/linux/src/pc_map.c`, compared line by line); no code from other systems.

The kernel command-line words **`pagecache=off`** (private file mappings and the ELF loaders read the file when the mapping is made,
as before) and **`zeropage=off`** (a read of untouched memory gets a page of its own) keep the old behaviour; each is read once.

## Measurements (QEMU, 256 MiB guest; `tests/case_pagecache.py` prints them on every run)

| | before (`pagecache=off`, `zeropage=off`) | now |
|---|---|---|
| free memory a living copy of a native program costs (`/ScarletDevilMansion/bin/sleep`, eight at once) | 2236 kB | 156 kB |
| the same for a dynamic Linux program (`/bin/sleep` of the Linux root: `ld.so`, `libc.so.6`; 1 GiB guest) | 2509 kB | 217 kB |
| reading every page of 64 MiB of fresh anonymous memory | 65664 kB | 128 kB (the page tables) |
| a FAT file of 11 MB mapped twice by one process | read twice | 2762 fills, then 2763 hits |
| a program that wants 1500 pages more than are free, while 2762 cached pages are mapped by nobody | the OOM killer | 1560 cached pages given back, nobody killed |
| `vfork` + `execve` + `wait` of the 800 KiB static glibc test program (`cow_vfork bench`, 64 MiB parent) | 9.8 ms ([COW.md](COW.md)) | 1.7 ms |
| `fork` + `execve` + `wait` of the same | 13.2 ms | 11.0 ms |
| `python3 -c pass` (the real Python 3.12 of the Linux root, 1.5 GiB guest; from the shell's command to its prompt, median of five; two runs) | 0.82 / 0.96 s | 0.31 / 0.31 s |
| a dynamic `/usr/bin/true` of the Linux root, the same way | 0.16 / 0.22 s | 0.10 / 0.12 s |
| 200 x `fork` + `exec` of `/ScarletDevilMansion/bin/true` (`forkbench`) | 442 ms ([COW.md](COW.md)) | 250 ms |

(The start times include the round trip through the native shell, which the dynamic `/usr/bin/true` shows. Before, Python's start
read the whole 8 MB interpreter and every library it maps; now it touches the pages it runs.)

## Where the pages come from

A `Vma` (`kernel/include/process.h`) has two new fields: `mfile`, a reference to the `File` the mapping was made from, and
`file_vend`, the virtual address where the file's pages end. A not-present fault below `file_vend` asks `pagecache_get` for the page
at file offset `file_off + (va - start)`:

* **A file system that keeps file data in pages of its own** and hands them out for `MAP_SHARED` (tmpfs: `VNodeOps.mmap_phys`): those
  pages *are* the cache. Nothing is read or copied. `write()` changes the very page a private mapping shows (until it writes the page
  itself), and so does a `MAP_SHARED` writer: one copy of the file, which is what Linux shows. The root, `/tmp`, the native programs
  of the initrd and the Linux root are all tmpfs, so this is the common case.
* **Any other file system** (ext4, FAT, NTFS): one `PageCache` per vnode (`VNode.pcache`, the one hook in `vfs.h`), a table of pages
  indexed by the page number in the file, filled on first use through the file system's `read` operation and holding one reference
  on each page. The vnode is the file's identity: ext4 keeps one vnode per live inode and FAT one per node, and a mapping holds a
  `File` (so the vnode) for as long as it exists. `/proc` files are made up at each read and are never mapped through the cache
  (`pagecache_lazy_ok`): their private mappings are still the copy made at `mmap`.

The page goes into the entry read-only with `PTE_COW` and the reference `pagecache_get` took. A write fault on a page that is not
there yet takes the copy at once (one fault, not two). Beyond the end of the file the mapping reads zeros, as before (Linux sends
`SIGBUS`).

**ELF segments** (`elf_map` in `kernel/sys/exec.c`, used by the native loader and by the Linux loader for the program and its
interpreter): the whole pages of a segment's file data come from the cache; the page where the data ends and the `.bss` begins is
still filled at `exec`, as a page of its own, because its tail must read as zeros; the `.bss` beyond is demand-zero as before. A
segment whose file offset and address differ modulo the page size (no linker makes one) is read as before. A program's data is
copied at its first write (the relocations of `ld.so`, RELRO before its `mprotect`), its text is never copied.

**Private `mmap` of a file** (`do_mmap` in `kernel/sys/syscalls.c`): the mapping is made with the rights asked for and nothing is read.

**`MAP_SHARED` of a file** behaves exactly as before: a tmpfs file maps its own pages (`VMA_IO`, writes reach the file and every
mapper); a file of a file system without `mmap_phys` (FAT, ext4, NTFS) gets a private mapping, which is now one through the cache
(writes stay in the process, as they did; the file's later changes show in the pages the process has not written).

## Coherence with write() and truncation

* `vfs_write` calls `pagecache_wrote` after the file system has the bytes: they are copied into the cached pages, so every mapping
  that has not written its copy sees them, and a mapping made later reads them. tmpfs needs nothing (the cached page is the file's).
  Since 2026-12-01 both happen under the vnode's write lock (`VNode.wlock`, which truncations take too), so two writers of one page
  leave the cached copy with the bytes the file system kept (the ext4 review's F14: before, the second writer could finish both
  steps between the first one's two).
* A fill that read the file while a write was on its way could put old bytes into the table: the table has a generation number that
  every write and truncation changes, and a fill that sees it changed reads again (after four tries the page is handed out
  uncached).
* A truncation (`ftruncate`, `truncate`, `O_TRUNC`; the three call sites in `vfs.c` call `pagecache_truncated`) drops the cached pages
  beyond the new end and zeroes the rest of the last one, as tmpfs does with its own pages. A mapping keeps the pages it maps (Linux
  would take the pages beyond the end away and send `SIGBUS` at the next touch).

What Linux shows, from `pc_map` (static glibc, `tests/linux/golden/pc_map.txt`): a private mapping that has not written a page shows
`write()`s and a `MAP_SHARED` writer's stores to it, whether it had read the page before or not; once it writes the page, the file's
later changes no longer show there; its own write reaches neither the file nor another mapping nor a forked child's new mapping;
after a truncation the rest of the last page reads as zeros. This kernel prints the same lines; with `pagecache=off` the lines about
`write()`, the `MAP_SHARED` writer and the truncation differ and nothing else does.

## Running programs and writers (ETXTBSY)

A running program's pages come from its file as they are touched, so the file must not change under it. The rule is Linux's
(open(2), truncate(2), execve(2): `ETXTBSY`, "Text file busy"), in both personalities: a regular file is either open for writing or
run as a program, never both. `VNode.writecount` counts the open files that may write it (> 0) or the address spaces that run it
(< 0); `vfs_get_write_access` / `vfs_deny_write_access` in `kernel/fs/vfs.c` refuse the other side.

* `open` with `O_WRONLY` or `O_RDWR` takes write access for the file's life (`File.writer`, given back by the last `file_put`);
  `O_TRUNC` (also with `O_RDONLY`) and `truncate(2)` take it for the truncation only.
* `execve` denies write access to the program it runs from the moment it opens it: `AddrSpace.exe_deny` keeps the denial while the
  address space runs it, `fork` copies it, `uvm_destroy` (the next `execve`, the exit) lets go. A `#!` script is denied only during
  the `execve` (the interpreter is the program). Libraries that `ld.so` maps and the interpreter itself are not protected (Linux
  protects only the program since 5.15; pc_txtbsy does not check this, it is a static program).
* A `MAP_SHARED` mapping of a regular file keeps its `File` (`Vma.mfile`, no page comes from the cache: `file_vend` is its start), so
  a writable one keeps a writer after `close`, as Linux's mapping keeps its file.
* `unlink` and `rename` over a running program are allowed: the running processes keep their file; replacing a program by writing
  a new file and renaming it over the old one (what installers do) works while it runs. `cp new /bin/x` while `x` runs is refused.

What a real Linux says (`tests/linux/src/pc_txtbsy.c`, `tests/linux/golden/pc_txtbsy.txt`, this kernel prints the same): `execve` of
a file open for writing in this process, in another process, through a writable `MAP_SHARED` mapping whose descriptor is closed, and
of a `#!` script open for writing: `ETXTBSY`; with a read-only `MAP_SHARED` mapping, after `munmap` and after the writers closed it:
it runs. While it runs: `open` `O_WRONLY`, `O_RDWR`, `O_WRONLY|O_APPEND`, `O_RDONLY|O_TRUNC` and `truncate`: `ETXTBSY`; `O_RDONLY`,
a second run beside it, `rename` of another file over it and `unlink`: allowed. After it ended: an ordinary file.

## Memory pressure

A cached page that no mapping holds any more has reference count 1 (the table's own). The page allocator calls `pagecache_shrink`
(`pmm_set_reclaim`, the one hook in `kernel/mm/pmm.c`) when an allocation would take the free pages below what it needs plus the
reserve plus 32: such pages go back to the free list before an allocation fails, and so before the OOM killer is asked. The reserve
itself is untouched (cache pages are user pages, `oom_alloc_user_page`), and the killer still runs when the cached pages are all
mapped. tmpfs pages are file data, not cache, and are never given back.

## Locking

The tables are read and changed with interrupts off (one CPU runs kernel code, as [COW.md](COW.md) says), and nothing that sleeps
happens inside: the file system's read and the allocation of a page happen between two such sections. That is what lets the
allocator call `pagecache_shrink` from anywhere. The fault handler holds the address space's lock and turns interrupts on while the
file is read (the existing order `as->lock` then the file system's lock: `do_mmap` already read files under it).

## The zero page

A read fault on untouched anonymous memory (heap, stack, anonymous `mmap`, a `.bss`, a private file mapping beyond the end of the file)
maps one global page of zeros, read-only and marked copy-on-write. A write fault on a page that is not there gets a fresh zeroed page
as before; a write to the zero page breaks the sharing (`uvm_cow_break` copies it). The zero page keeps a reference of its own
forever, so its count never reaches 1 and it is never made writable in place. Fork shares it like any marked page (also with
`cow=off`: a page that is marked already is shared whatever the switch says). It is not counted in RSS (`/proc/<pid>/status`,
`statm`), as on Linux.

## Accounting

* `/proc/meminfo`: `Cached` is the page cache plus what tmpfs holds (Linux counts shmem in it too), `MemAvailable` is `MemFree` plus the
  cached pages that nobody maps, `AnonPages` is what is left. The native `free` reads these lines.
* `/proc/<pid>/statm` shared column and `RssFile` of `status`: the resident pages of file mappings that are still the file's pages
  (marked copy-on-write); a page the process has written is its own, anonymous, as on Linux.
* `/proc/pagecache`: files with a table, cached pages, those nobody maps, fills, hits, pages taken from tmpfs, pages handed out uncached,
  pages given back, how often the zero page was mapped and its reference count.
* The OOM killer's badness still counts every mapped page (a shared text page counts in each process; a zero-page mapping too).

## Tests

`python tools/qemu-slot.py --slots 2 -- python tests/run_all.py pagecache_` (`tests/case_pagecache.py`; guest programs
`user/test/pctest.c` and `tests/linux/src/pc_map.c`):

* `pagecache_zero_page`: 64 MiB of fresh memory read: under 1 MiB with the zero page, the whole 64 MiB with `zeropage=off`.
* `pagecache_native_copies_share_text`: eight copies of `/ScarletDevilMansion/bin/sleep` at once; an extra copy costs less than a quarter of what it costs
  with `pagecache=off`.
* `pagecache_fat_file_and_pressure`: the boot ESP mounted read-only, `initrd.img` mapped (fills, then hits; a private write does not
  reach the file), its pages kept cached by a process that holds the file open, then a program that takes 1500 pages more than are
  free: they come from the cache, nobody is killed, the file still reads right.
* `pagecache_exec_from_fat`: `pctest` run from the same FAT volume: its segments come in through the FAT vnode's table (fills), and
  while one copy lives the next finds them there (hits).
* `pagecache_linux_dynamic_copies`, `pagecache_python_start`: the two Linux-root numbers of the table above, both ways.
* `pagecache_text_busy_linux` (`pc_txtbsy` against a real Linux) and `pagecache_text_busy_native` (`pctest txtbsy`, and the shell's
  `cp` refused over a running copy): the `ETXTBSY` cases above. The `selfhost_` and `mcc_` guest tests, which rebuild and install
  programs, pass with it.
* `pagecache_linux_facts`: `pc_map` against a real Linux (above), 200 rounds of map, fork, exec and unmap with no drift of the free
  memory, fresh memory reads as zeros and costs nothing; `pagecache_linux_facts_without_the_cache`: with `pagecache=off` exactly the
  coherence lines differ.

The `cow_`, `linux_dyn_`, `hardening2_` and `selftest` tests exercise the same paths (every exec maps through the cache now).

## Not done

* **The cache of a file on a disk lives with its vnode**: when the last descriptor and the last mapping of an ext4, FAT or NTFS file
  are gone, so are its cached pages; the next process reads them again. Keeping them would need the cache to hold the vnode and a way
  to let go of it at `umount` and under pressure.
* **The `MAP_SHARED` path of `do_mmap` takes tmpfs's page and its reference in two steps** (`mmap_phys`, then `pmm_get_page`): a
  truncation by another thread in between could free the page first. It has had that window since it was written. The page cache
  uses `VNodeOps.cache_page` (tmpfs: `tmp_cache_page`), which takes the reference under tmpfs's lock; `do_mmap` could use it too.
* A mapping holds its `File` (Linux's VMA holds its file too), so a program that runs from a FAT, ext4 or NTFS volume, or a file
  mapped from one, keeps that volume busy for `umount` while it lives; before, the file was closed once it had been read.
* No read-ahead (every page is one fault and one read), no `madvise(MADV_DONTNEED)` of file mappings (left as they are, as before),
  `MAP_POPULATE` is accepted and ignored, `mremap` growing a file mapping in place grows it with demand-zero memory.
* `Pss`, the badness of the OOM killer for shared pages, `/proc/<pid>/smaps` with `Shared_Clean` and friends.
* More than one CPU: the tables are guarded by interrupts being off.
