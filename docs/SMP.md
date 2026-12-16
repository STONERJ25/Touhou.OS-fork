# All four cores: the SMP plan (2026-12-01)

**The goal (the owner's priority 2 of 2026-11-30):** TouhouOS uses every core of the Dell's Core i5-7500 (four cores, no second thread per core), and
devices interrupt instead of being polled (the I/O APIC and MSI). On 2026-12-01 one core ran everything and the other three sat in the wait-for-SIPI
state from the first second of the boot to the last. This page is the plan the lead and the agents build from, the way [UNIFIED_ROOT.md](UNIFIED_ROOT.md) is;
each phase gets its state section here as it lands (**phase A is built: the others start, check themselves and park**, see "State" at the end). The
census script, `tools/smp-census.py`, counts what the plan has to change and is meant to be rerun after every phase (the numbers should fall).

The decisions the owner should make first are at the end ("Decisions"); the short form: **one big lock first, then split it where measurements say**;
**per-CPU data through GS with SWAPGS, the way Windows itself does it**; **one run queue**; **the I/O APIC only for the four legacy lines, MSI for
the PCI devices, no AML**.

## Where we start (read from the tree and from QEMU on 2026-12-01)

* **One processor runs.** `lapic_virtual_wire()` sends every other processor an INIT ("all excluding self",
  `kernel/arch/x86_64/lapic.c:63-79`) so that none of them keeps running firmware code in memory the kernel reuses. The MADT is parsed for a count only
  (`kernel/arch/x86_64/acpi.c:177-185`, `acpi_cpu_count()`); `/proc/hwinfo` decodes more of it (the processor entries counted, the NMI entries, the I/O
  APICs with their first GSI, the interrupt source overrides: `kernel/arch/x86_64/hwinfo.c:118-140`, `296-306`), but neither keeps a processor's APIC id.
* **Interrupts:** four sources only, all through the 8259 PIC and the local APIC's virtual wire (LINT0 = ExtINT): the PIT tick (IRQ0, or the local APIC
  timer when the PIT is silent: `timer_verify`), the PS/2 keyboard and mouse (IRQ1, IRQ12) and COM1 (IRQ4). Every I/O APIC input is masked at start-up
  (`lapic.c:89-108`). Every other device is polled by a kernel thread at 1 ms or spun on (ARCHITECTURE.md, "No interrupts, poll instead").
* **Locking:** "interrupts off" is the lock (`irq_save`/`irq_restore`, `kernel/include/cpu.h:50-58`); `Mutex`, `Semaphore` and `WaitQueue`
  (`kernel/sched/task.c:411-527`) are built on it and sleep through `schedule()`, which is called with interrupts off. The kernel is preemptive: the tick
  switches tasks wherever interrupts are on, so code outside the sections is already written for interleaving, but not for true simultaneity.
* **The Dell, from its logs** (`docs/logs/real-machine-2026-11-30.log`): the MADT lists 4 processors, the local APIC is in xAPIC mode with LINT0 already
  0x700, one I/O APIC at 0xfec00000 with 120 inputs (the firmware had left one unmasked), the TSC is invariant at 3408.0 MHz and steady to 0 ppm against
  the PM timer. The devices that would take MSI: NVMe 14a4:2200 at 01:00.0, xHCI 8086:a2af at 00:14.0, AHCI 8086:a282 at 00:17.0, HDA 8086:a2f0 at
  00:1f.3, the I219-LM 8086:15e3 at 00:1f.6. Their MSI and MSI-X capabilities are **not** in the tree yet (the `[pci]` lines of `/proc/hwinfo` say
  `msi=`/`msix=`; nobody has captured them on the Dell).
* **QEMU with `-smp 4`** (this round, `q35`, `-cpu max`, TCG, through `tools/qemu-slot.py`): the current build boots and parks the three others
  (`local APIC: 3 other processors sent to wait-for-SIPI`). `/proc/hwinfo`: `acpi.madt.lapics: 4 (4 enabled)`, one NMI entry, I/O APIC id 0 at
  0xfec00000 from GSI 0 with 24 inputs, five overrides: IRQ0 -> GSI 2 (flags 0), IRQ 5, 9, 10, 11 -> the same GSI, level, active high (flags 0xd).
  The QMP `info cpus` shows **four host threads, one per virtual CPU: QEMU runs multi-threaded TCG by default**, so races are real in QEMU too, not
  only on the Dell. `info lapic 1` after the kernel's INIT: APIC disabled, every LVT masked. In the same run the PIT delivered 7 814 of 14 774 ticks due
  (the known loss under TCG, harmless since the uptime counts the TSC). With the harness's `-cpu max` the guest sees `AuthenticAMD` and `QEMU TCG CPU`
  (`/proc/cpuinfo`) and `tsc_invariant: no` (`/proc/clock`); `TOUHOU_CPU=Skylake-Client-noTSX-IBRS` is the closer model of the Dell.

## The census

`python tools/smp-census.py` prints the table below; `--list CAT` gives every place of a category with its line, `--files CAT` the count per file,
`--sections` the interrupts-off sections that sleep or touch hardware, `--irq-context` the functions the interrupt handlers reach, `--json` all of it. Comments
and string contents are blanked before the code patterns are matched; the category `stated` reads the comments. It is a text census, not a compiler's
view: good for the size of the work and for watching it shrink, not a proof. Numbers of 2026-12-01 (`ac1e545`, 222 files, 66 941 lines of `kernel/`):

| group | category | places | files | what it counts |
|---|---|---:|---:|---|
| A interrupts off as the lock | `irq_save` | 339 | 60 | sections opened by `irq_save()` (338 with a variable; socket.c 27, process.c 26, epoll.c 18, task.c 18) |
| | sections that **sleep inside** | 41 | 21 | the check-then-block pattern: `wq_block`/`schedule()` with interrupts off, directly or through a helper (`sock_wait`, `tty_job_check`, `futex_wait_key`); listed at the end |
| | sections that **touch hardware** | 7 | 3 | port or MMIO access or busy waiting with interrupts off (pci.c 3, printk.c 3, random.c 1) |
| | sections over 15 lines | 36 | | the long ones (pipe.c:191-236, socket.c:920-971, procfs.c:171-229) |
| | `cli_sti` | 16 | 9 | bare `cli`/`sti` outside the pair (uvm.c 4, power.c 2, panic.c 2, syscalls.c 2, entry/switch/syscall.asm, main.c, task.c) |
| B global state that is per CPU | `current` | 270 | 54 | uses of `current`/`g_current`; all go through one macro (`kernel/include/task.h:85-86`) |
| | `sched_globals` | 32 | 1 | `g_need_resched`, `g_tick_pending`, `g_tick_charge`, `g_idle`, `g_reap`, `g_fs_loaded`, `g_gs_loaded` in task.c |
| | `cpu_tables` | 36 | 6 | the one GDT, TSS, IST stacks, syscall stack slot and boot stack |
| | `cpu_setup` | 16 | 3 | register state set once on the boot processor that every AP must repeat (CR0/CR4/CR8, EFER, PAT, STAR/LSTAR/SFMASK, MTRRs) |
| | `msr_this_cpu` | 28 | 6 | MSR reads that only see the CPU they run on (thermal.c 13: the core sensor; mtrr.c 7) |
| | `fpu_switch` | 6 | 1 | FXSAVE/FXRSTOR at the switch (eager: no FPU owner to track) |
| C page tables and TLB | `pte_change` | 25 | 8 | `vmm_map`/`vmm_unmap` outside vmm.c; **8 of them change or remove a live user entry** (below) |
| | `tlb_local` | 16 | 8 | `invlpg`, CR3 reloads: each reaches one CPU's TLB |
| | `refcount` | 24 | 9 | reference counts changed with plain `++`/`--` (socket.c 6, epoll.c 4, vfs.c 4, pmm.c 2) |
| D sleeping locks, wait queues | `mutex` | 99 | 24 | `mutex_lock` calls (tmpfs 14, fat32 12, vfs 12, blk_unlock 7, ext4 7, ntfs 7): right in meaning on SMP once `Mutex` is |
| | `waitqueue` | 94 | 18 | `wq_block`/`wq_wake_*` (socket.c 18, pipe.c 14, pty.c 8) |
| | `semaphore` | 11 | 4 | `sem_wait`/`sem_post` |
| | `state_write` | 17 | 6 | `->state = TASK_...` and `schedule()` outside the scheduler (syscalls.c, thread.c, futex.c, signal.c, linux/timers.c, linux/signal.c) |
| | `task_list` | 65 | 21 | walks of the one task list or the process table |
| E polling and busy waiting | `sleep_poll` | 50 | 24 | `task_sleep_ms()`: the polling loops (xhci.c 10, hda.c 6, ahci.c 3) |
| | `busy_wait` | 93 | 19 | `udelay`, `BLK_POLL`, `pause` loops (e1000.c 35, ahci.c 15, hda.c 7) |
| | `kthreads` | 24 | 18 | kernel threads started (usbd, Yukari, audio, acpi-button, Momiji, Aya, ntp, ext4-flush, fat-flush, ...) |
| F what programs are told | `cpu_count` | 15 | 8 | one processor in `/proc/cpuinfo`, `/proc/stat`, `/sys/devices/system/cpu`, `sched_getaffinity`, `getcpu` (plus winrun, outside `kernel/`) |
| G shared state | `globals` | 396 | 92 | file-scope mutable variables (net.c 26, fbcon.c 21, usb.c 18, keyboard.c 15, ahci.c 14, task.c 14) |
| | `fn_statics` | 25 | 17 | function-local statics (`static bool said`, `static u32 stray`, ...) |
| | `volatile` | 219 | 44 | volatile objects (mostly MMIO pointers; a few flags) |
| H already SMP-shaped | `atomics` | 16 | 6 | `__atomic_*` in the kernel (pagecache.c 5, vfs.c 4, mountpolicy.c 3, uvm.c 2) |
| I stated in words | `stated` | 30 | 20 | comments and messages that say "one CPU" (the list is the to-do list of comments to rewrite) |

**Interrupt context.** `--irq-context` follows the direct calls from the four handlers (`timer_irq`, `lapic_timer_irq`, `i8042_irq`, `serial_irq`):
**134 functions in 21 files** (a lower bound: calls through function pointers, such as the alarm callbacks of `process_for_each` and the poll observers
of `pollq_fire`, are not followed). Besides the clock and the scheduler's sleeper scan they reach the POSIX timers (`ktimers_tick`), the alarm, the signal
code with job control (Ctrl-C and Ctrl-Z in `tty_receive`), the tty line discipline **and its echo through the framebuffer console** (`fbcon_write` runs
inside the keyboard interrupt), `klog`, the input layer and the entropy pool. Everything they touch is shared with interrupt context and needs a lock that
also turns interrupts off.

### The important places, by the brief's list

**1. Interrupts off as mutual exclusion.** `kernel/include/cpu.h:50-58` is the whole mechanism: `irq_save` is `pushfq; cli`, `irq_restore` an `sti`
when the flag was on. It is used in 60 files. The 41 sections that sleep inside are the places that rely on "nothing else runs between my check and
my sleep": `sys_pause` and `sys_nanosleep` (`kernel/sys/syscalls.c:229-256`), `futex_wait_key` (`kernel/sys/futex.c:128-148`), `signal_wait`
(`kernel/sys/signal.c:596-620`), the thread joins (`kernel/sys/thread.c:83-132`), `wait_event` (`kernel/include/task.h:122-127`), `mutex_lock` and
`sem_wait` themselves (`task.c:475-520`), the pipes (`kernel/fs/pipe.c:55-96`, `191-236`), the sockets through `sock_wait` (`kernel/fs/socket.c:295-305`, called
from seven sections), the tty (`kernel/drivers/tty.c:194-221`), ptys, eventfd, timerfd, epoll and poll (`kernel/fs/pollq.c:112-121`), the network lock's
`net_wait` (`kernel/net/net.c:86-99`) and the Linux personality's `rt_sigtimedwait` and timers (`kernel/linux/signal.c:96-107`, `kernel/linux/timers.c:166-184`).
On SMP a waker on another CPU can come between the check and the sleep (a lost wake-up), and a task marked READY while it is still switching out on
its own CPU can be picked by a second CPU and run on a stack that is still in use. The bare `cli` places: `task_exit` (`task.c:359`), the syscall return
(`syscalls.c:929/938`), the page-fault path's two windows (`kernel/sys/uvm.c:332-334`, `370-372`), the panic (`kernel/panic.c:175`, `257`) and power
(`kernel/arch/x86_64/power.c:36`, `142`).

**2. Global state that is per CPU on SMP.**
* `current` (`task.h:85-86`, `g_current` in `task.c:12`) and the scheduler's own one-CPU variables (`task.c:15-24`: the idle task, `g_need_resched`,
  `g_tick_pending`, `g_tick_charge`, the reap list, the cached FS and GS bases).
* The GDT, the one TSS and the three IST stacks (`kernel/arch/x86_64/gdt.c:20-22`); `tss_set_rsp0` writes both the TSS and the SYSCALL stack slot
  (`gdt.c:63-66`). **The SYSCALL entry keeps the user stack pointer and finds its kernel stack in two global words** (`g_syscall_kstack`, `user_rsp_tmp`:
  `kernel/arch/x86_64/syscall.asm:14-26`): two CPUs entering at once would trade stacks. The boot stack (`entry.asm:22-28`) becomes CPU 0's only.
* **The GS base.** The kernel never uses `gs` (`task.h:53`, docs/WINDOWS.md "W2"): `SYS_gsbase` (`kernel/sys/thread.c:46-52`) writes `IA32_GS_BASE` and
  `schedule()` loads the next thread's (`task.c:94-99`, `179`) with a one-CPU cache (`g_gs_loaded`, `task.c:22`). The Windows layer's TEB lives there.
* The FPU/SSE state: eager FXSAVE/FXRSTOR at every switch (`task.c:180-181`), no lazy owner; the kernel itself has no FPU code (`-mgeneral-regs-only`).
  Nothing to change but the default image (`g_fpu_default`), which every CPU shares read-only.
* The tick: `sched_tick` (`task.c:232-254`) charges the one `g_current`, sets the one `g_tick_pending`, walks every task for sleepers; `tick_charge`'s
  last-tick time and carry (`kernel/drivers/timer.c:185-197`) belong to one CPU's tick.
* Register state each AP must repeat: `cpu_init` (`kernel/arch/x86_64/cpu.c:87-125`: CR0, CR4 with SMEP/SMAP, EFER, the PAT, MXCSR, CR8),
  `syscall_init` (`syscalls.c:941-944`), `gdt_init`/`idt_init`, the local APIC set-up (`lapic.c:110-148`) and the MTRRs: `fbtune.c` adds a
  write-combining range for the framebuffer at boot (`kernel/arch/x86_64/mtrr.c:199-225`; the comment at `kernel/gfx/fbtune.c:21-22` already says that
  an SMP start must copy them: Intel SDM vol. 3A 11.11.8 wants every processor's MTRRs identical).
* MSRs that only describe the CPU reading them: the thermal code reads core 0's sensor (`kernel/arch/x86_64/thermal.c:80`, and `/proc/thermal` says so at
  `thermal.c:179`).

**3. Code that assumes nothing else runs while it sleeps or polls.**
* The power-off path: `machine_prepare_poweroff()` (`power.c:21-31`) arms the network cards "with interrupts off: the network thread polls the cards, and a
  poll in the middle of the card's register sequence would be a second user of it"; `netdev_shutdown_all()` takes no lock for the same reason
  (`kernel/net/net.c:197-205`). On SMP the network thread may be running on another core: the other CPUs must be stopped first.
* PCI configuration space through the 0xCF8/0xCFC pair (`kernel/drivers/pci.c:18-29`, `123-129`): two CPUs interleaving the address and the data port read
  each other's registers. Under a lock, or through ECAM (the MCFG table) later.
* The console: `klog` and `printk` write the ring, the serial port (a polled 16550: about 87 us per character at 115 200 baud on real hardware) and the
  framebuffer console with interrupts off (`kernel/printk.c:42-55`, `114-123`). One lock for every CPU's log lines; the panic path must be able to break it.
* The kernel threads that poll (24 started; `task_sleep_ms` 50 times, busy waits 93 times): usbd (xHCI at 1 ms), Yukari (the network cards and timers
  under the one network `Mutex`: `kernel/include/net.h:5-7`, `net.c:79-106`), audio, acpi-button (200 ms), the flushers, ntp, the watchdog feeder. The
  network design is SMP-safe in meaning (one sleeping lock; drivers only entered with it held). `kernel/drivers/usb/storage.c:226`, `1267` read usbd's list
  "with interrupts off (one CPU)".
* `/proc/<pid>` readers walk another process's tables and threads with interrupts off "so nothing else runs" (`kernel/linux/procfs.c:414-415`, `882`), as does
  the OOM killer (`kernel/mm/oom.c:56-57`).

**4. Page tables and the TLB.** `flush_one` (`kernel/mm/vmm.c:35-38`) invalidates the loaded CR3's entry on this CPU only. The live-entry changes that need
a shootdown once two threads of one process can run at the same time: `uvm_unmap` (`kernel/sys/uvm.c:131`, which also frees the page right after,
before any other TLB could have let go of it), `mprotect` (`uvm.c:180`), both kinds of copy-on-write break (`uvm.c:235` in place when the count is 1,
`uvm.c:247` to a new page), fork marking the parent's entries read-only (`uvm.c:290`: a parent thread on another core could go on writing into the page the
child now shares; docs/COW.md says so at its line 51), the Linux `madvise(MADV_DONTNEED)` (`kernel/linux/mem.c:72`) and `mremap` (`mem.c:127-128`). In the
kernel half: `kstack_free` unmaps a dead task's stack (`vmm.c:211-224`). Mapping a page that was not present needs no shootdown (x86 does not cache
not-present entries), which covers demand paging, `ioremap` and `kstack_alloc`. The global flushes by CR3 reload (`kernel/gfx/fb.c:55`, `mtrr.c:213/222`)
and the temporary CR3 of the firmware's reset call (`kernel/arch/x86_64/efireset.c:59-62`) happen at boot or at the very end, when the other CPUs must be
stopped. The page cache's tables are guarded by interrupts off (`kernel/mm/pagecache.c:22-23`); the shared zero page is never written and keeps one
reference of its own (safe as long as reference counts are atomic). The COW test `pg->refcount == 1` (`uvm.c:234`) must become an atomic read of a count
that only atomic operations change. No PCID, no global pages, no lazy TLB (a kernel thread loads the kernel's PML4, `task.c:177`): the simplest possible
starting point for shootdowns. `ioremap` moves `g_mmio_next` without any lock at all (`vmm.c:163-171`).

**5. The allocators.** The buddy allocator (`kernel/mm/pmm.c:14-16`, `alloc_keep` 174-195, `pmm_alloc_below` 210-232, `pmm_free` 234-263) and the slab
heap (`kernel/mm/heap.c:20-23`, `kmalloc` 62-112, `kfree` 128-168) are each one interrupts-off section around global free lists: correct under one lock,
hot under four CPUs. `Page.refcount` (`pmm.c:275-292`) is changed with plain `--`/`++` between a test and a free. The kernel-stack slot bitmap
(`vmm.c:176-224`) and `failalloc` are under `irq_save`.

**6. The VFS, the page cache and the ext4 writer.** Namespace operations take `g_ns` (`kernel/fs/vfs.c:14`); each tmpfs, FAT, ext4 and NTFS volume has its
own `Mutex` (`kernel/fs/ext4.c:49`, `64`; `fatfs.h:130`; `ntfs.c:40`; `tmpfs.c:30`), so the ext4 writer is serialized per volume and stays correct as soon
as `Mutex` is SMP-safe. The reference counts of vnodes and open files are plain (`vfs.c:56`, `63`, `476`, `483`; `ext4.c:254`, `287`; `ext4_core.c:556`,
`580`; `fat32.c:228`; `ntfs.c:112`), while the vnode and file totals are already atomic (`vfs.c:36`, `69`, `434`, `492`). The page cache: 11 sections, its
statistics atomic already.

**7. Signals and job control.** Pending sets are bits changed under `irq_save` (15 sections in `kernel/sys/signal.c`); delivery happens on the way back to
user mode (`task.c:205`). A thread that runs in user mode on another core sees a new signal at its next interrupt (at most a tick, once every core
ticks), or at once with a reschedule IPI. `SIGSTOP` parks threads at their next return (`job_park`). There is no `ptrace`, so no stopped-tracee state to
protect.

**8. Futexes and the Windows layer's waits.** One FIFO for every futex in the system (`kernel/sys/futex.c:21`), the user word compared and the waiter
queued in one section (`futex.c:131-133`); the word is read through the direct map at its physical address (`futex.c:132`), so the comparison can never
fault, which is exactly what a futex needs under a spinlock. The Linux personality uses the same code (`futex.c:211-223`). The Windows layer's
`WaitForMultipleObjects`, events, mutexes and critical sections are user space on top of the native pthread mutex and condition variable
(`user/bin/winrun/win32.c:987-1026`), which are futex-based with `__atomic` operations (`user/libc/src/pthread.c:63-92`, `472-531`): already SMP-safe.
winrun's `GetSystemInfo` says one processor (`win32.c:1423-1435`).

**9. The timer and `tick_charge`.** The uptime's fields (`timer.c:60-81`) change in the tick with interrupts off and readers turn interrupts off to read
them (`timer.c:104-109`); the file says a second CPU needs a sequence count (`timer.c:26-27`). `g_ticks` is one CPU's count, `tick_charge` one CPU's last
tick. The PM-timer watch (`clock_watch`, `timer.c:144-179`) must run on one CPU only.

**10. The watchdogs and the panic path.** The soft-lockup detector (`kernel/sched/watchdog.c:64-78`) works per task and is called from the tick's return
path: per CPU it needs nothing but a per-CPU tick. `panic_begin` (`panic.c:174-179`) turns this CPU's interrupts off and counts `g_depth` non-atomically;
the other CPUs would go on running (and could hold the console). `panic_end` halts this CPU only (`panic.c:240-258`). The hard-lockup detector is designed
but not built because QEMU has no performance-counter NMI (docs/HARDENING.md, "The hard-lockup detector"): with several CPUs a **buddy NMI** (one CPU sends
another an NMI IPI when its heartbeat stops) works in QEMU too.

**11. What programs and logs are told.** `/proc/cpuinfo` (`kernel/linux/procfs.c:226-227`: `processor 0`, `siblings 1`, `cpu cores 1`), `/proc/stat`
(`procfs.c:269`: one `cpu0` line), `/sys/devices/system/cpu/{online,possible,present}` = `0` (`procfs.c:1223-1235`), `sched_getaffinity` = CPU 0
(`kernel/linux/syscall.c:106-107`; `sched_setaffinity` returns 0 and does nothing, `syscall.c:761`), `getcpu` = 0 (`kernel/linux/l3.c:390-391`),
`/proc/acpi` and `/proc/hwinfo` "only the boot processor is used" (`acpi.c:370`, `hwinfo.c:313-322`), winrun's `GetSystemInfo` (one processor, mask 1),
and the native `/proc/cpuinfo`, one block (`kernel/fs/procfs.c:53-56`); the native libc has no call that counts processors.

## The design

### Starting the other cores (phase A)

* **The list of processors** from the MADT (ACPI 6.x, 5.2.12): processor local APIC entries (type 0) and x2APIC entries (type 9) whose flags have bit 0
  (enabled); online-capable-only entries (bit 1 without bit 0) are hot-plug slots and stay out. `parse_madt` keeps the APIC id and the ACPI uid of each,
  and the local APIC NMI entries (type 4: which LINT pin is the NMI). **The CPU index is not the APIC id**: QEMU numbers 0..3, an i5-7500 is expected to
  report 0, 2, 4, 6 (Intel leaves room for a second thread per core even on parts without one), and the MADT decides. CPU 0 is the boot processor (its
  own APIC id from the local APIC's ID register); the others follow in MADT order, up to `MAX_CPUS` (16) and `maxcpus=N`.
* **The trampoline:** one 4 KiB page below 1 MiB that the UEFI memory map calls usable or boot-services memory (the page allocator never hands out the
  first MiB, `pmm.c:123`, so any such page is free once the firmware's boot services are gone). The SIPI vector is its page number. The page gets a
  copy of a small NASM blob that runs in 16-bit real mode: `cli`, a temporary GDT, protected mode, PAE, CR3 = a **temporary PML4 below 4 GiB** (a 32-bit
  `mov cr3` cannot load more; the kernel's own PML4 may live higher on a 16 GiB machine) that maps the trampoline page 1:1 and shares the kernel's upper
  half (entries 256-511 copied, as `vmm_new_user_pml4` does), EFER.LME (and NXE, SCE), paging on, a far jump into 64-bit code, then a jump to `ap_entry`
  at its kernel address with the CPU's stack and index from the trampoline's data area, where the real kernel PML4 is loaded. Written from the Intel SDM vol. 3A 9.8.5 (initializing IA-32e mode) and 8.4 (MP
  initialization), in the numbering the tree's comments already use; no other kernel's code.
* **The sequence** (SDM vol. 3A 8.4.4.1; the "universal start-up algorithm"): the APs are in wait-for-SIPI already (the INIT at boot stays). For one AP at a
  time (they share the trampoline's data): INIT assert, 10 ms, SIPI, 200 us, a second SIPI only if the AP has not set its "arrived" flag, then up to 100 ms
  for "arrived". An AP that does not arrive is logged and left out; the boot goes on. The ICR is written as `lapic.c` already does for the INIT: in xAPIC
  mode (the Dell, QEMU) the destination into ICR high, then ICR low, then a bounded wait for "delivery status idle"; in x2APIC mode one 64-bit MSR write.
* **On the AP** (`ap_main`, C): its own GDT and TSS with its own three IST stacks, the shared IDT, the per-CPU part of `cpu_init` (CR0, CR4 with SMEP and
  SMAP, EFER, the PAT, MXCSR, CR8), the SYSCALL MSRs, **the boot processor's MTRRs copied** with the SDM 11.11.8 sequence (caches off, `wbinvd`, MTRRs off,
  the variable ranges and the default type, on again), **`IA32_TSC_ADJUST` set to the boot processor's value** when CPUID.(EAX=7,ECX=0):EBX[1] says the
  MSR exists, the local APIC (software enable, spurious vector 0xFF, TPR 0, LINT0 masked: only the boot processor takes the PIC's wire; LINT1 per the
  MADT NMI entry; its timer masked), the TSC check (below), then "arrived". In phase A it parks: `cli; hlt` in a loop (an NMI or an INIT is all that can
  move it). From phase C it enters the scheduler.
* **When:** late in `kmain`, after `fb_tune` (the MTRRs are final by then) and after `timer_verify`, just before `process_init`; the rest of the boot is
  unchanged. `smp=off` (also `nosmp`) keeps today's behaviour exactly; `maxcpus=N` starts N-1 APs; `/proc/cpus` lists every CPU: index, APIC id, state
  (parked, running, missing), how long it took to arrive, its TSC offset to CPU 0; in later phases its ticks, idle time and interrupts.

### Per-CPU data and the GS base (phase B)

Every CPU gets a `Cpu` structure (cache-line aligned, `g_cpus[MAX_CPUS]`): a pointer to itself, the index and APIC id, `current`, the idle task,
`need_resched`, the tick's pending flag and charge, the reap list, the cached FS and user GS bases, the kernel stack top for SYSCALL and a scratch word for
the user stack pointer, its TSS, GDT and IST stacks, the tick bookkeeping of `tick_charge`, the lock checker's stack of held locks, the IPI mailbox
(shootdown range, call-function request) and the statistics `/proc/stat` and `/proc/cpus` print (user, system, idle and interrupt ticks).

**How a CPU finds its own structure: through GS, with SWAPGS** (recommended). The kernel's GS base (`IA32_GS_BASE`) points at the CPU's `Cpu` while
kernel code runs; the user's GS base (the Windows layer's TEB) waits in `IA32_KERNEL_GS_BASE` and SWAPGS exchanges the two on every way in from ring 3
and every way out to it. That is exactly how Windows itself is built (the KPCR through `gs:` in kernel mode, the TEB through `gs:` in user mode), and how
Linux is. The places:

* `syscall_entry` always comes from ring 3: SWAPGS first, then `mov gs:[CPU_USER_RSP], rsp` and `mov rsp, gs:[CPU_KSTACK]` replace the two global words
  (`syscall.asm:14-26`); interrupts are off there (`IA32_FMASK`), so nothing can arrive in between except an NMI or a machine check.
* `isr_common` and `isr_return` (`kernel/arch/x86_64/isr.asm:24-69`) swap when the frame's CS has RPL 3; `enter_user` and `fork_child_start` leave through
  `isr_return` and inherit that rule.
* The three vectors on IST stacks (NMI, #DF, #MC: `idt.c:35-37`) can arrive anywhere, even between `syscall` and its SWAPGS: they read `IA32_GS_BASE` and
  swap only when it holds a user value. **That test is a sign test here**, because a user GS base is always below `0x800000000000` (`SYS_gsbase` refuses
  more, `thread.c:46-52`; `CR4.FSGSBASE` stays off, so `WRGSBASE` does not exist for programs) and `Cpu` lives in the kernel half.
* For the Windows layer nothing visible changes: `SYS_gsbase` writes `IA32_KERNEL_GS_BASE` for the calling thread (inside the kernel that is where the
  user's value is), `schedule()` loads the next thread's base into `IA32_KERNEL_GS_BASE` instead of `IA32_GS_BASE` (same cost, same per-CPU cache), and the
  rules of docs/WINDOWS.md (fork and threads inherit, exec clears, signals leave it alone) stay as they are. WINDOWS.md's sentence "the kernel itself never
  uses gs" and `task.h:53` change. `windows_gs_base_per_thread` is the test, plus a new one with NMIs injected (QMP `nmi`) while a program spins in user
  mode with a TEB in GS and while the kernel spins.
* `current` becomes one instruction, `mov rax, gs:[offsetof(Cpu, current)]`, by changing the macro at `task.h:85-86`; the 270 uses do not change.
* The boot processor's GS base is set in `_start` (`entry.asm:11-16`), before `kmain` and so before the first `irq_save` or `klog`, and `gdt_init` no
  longer loads a selector into `gs` (`gdt.c:55-56`: a selector load would zero the base it just got).

*The alternative* (if the owner wants the kernel to keep its hands off GS): a SYSCALL entry stub per CPU (`IA32_LSTAR` is per CPU, so each points at its own
copy with its own two words), `current` read from the base of the kernel stack (stacks aligned to their size), and the CPU from `current->cpu`. It works,
keeps the "user value stays loaded" property, and avoids SWAPGS's corner cases, but costs a stack-layout change, gives no cheap per-CPU variables, and
needs a third mechanism for NMIs. Not recommended.

Per-CPU data is touched only with interrupts off, or in one `gs:`-relative instruction (a task can move to another CPU at any point where interrupts are
on).

### Locks (phases B to D)

* **The spinlock.** A ticket lock (two 16-bit counters, `lock xadd` to take a ticket, a plain store to release, `pause` while waiting), **always taken with
  interrupts off** (`spin_lock_irqsave`/`spin_unlock_irqrestore`): no need to classify which data interrupt handlers touch, and no deadlock with a handler
  on the same CPU. While it spins it also serves the CPU's IPI mailbox (below). Debug fields: name, rank, owner CPU, the caller's address, the TSC at the
  acquisition.
* **The big lock first ("Giant").** `irq_save()` and `irq_restore()` keep their names and their meaning, "exclusive against everything else that has
  interrupts off", and change their implementation: `irq_save` = turn interrupts off and take Giant (recursive per CPU), `irq_restore` = give one level
  back and restore the flag. Every way into the kernel that arrives with interrupts off takes it too (`trap_handler` for exceptions and device interrupts;
  not the IPI vectors and never an NMI; the SYSCALL path turns interrupts on before it touches anything shared, `syscalls.c:929`), and the few places that
  turn interrupts on inside a handler (the page-fault path's two windows, `uvm.c:332-334`, `370-372`) give it back for the window. `schedule()` is always
  called holding it (it does `irq_save` itself, `task.c:167`); the depth is saved in the `Task` and the task that runs next continues with its own; a task's
  very first instructions (`task_entry_trampoline`, `fork_child_start`) and an idle loop let go of it entirely. The invariant is today's: **a CPU whose
  interrupts are off in kernel code holds Giant, so nothing else runs that part of the kernel.** All 339 sections, the 41 check-then-sleep patterns, the
  futex queue, the signal bits, the scheduler and the wake-up race are correct without being edited, and user code and the parts of system calls that run
  with interrupts on (most of their time) run in parallel. A section that sleeps on one CPU and wakes on another stays balanced, because the depth travels
  with the task. What Giant does not cover, and phase B fixes by hand: the plain read-modify-writes of shared counters outside any section (the 24 reference counts become
  `__atomic`; statistics may stay approximate), per-CPU state (above), the 16 bare `cli` places, and any code that holds Giant and waits for another CPU
  (shootdowns: the mailbox rule). One section leaves Giant in phase B already: the console (`printk.c`), which waits on the serial port with interrupts
  off; it gets its own spinlock, so a log line does not stop every other CPU's kernel work while a real UART drains.
* **How Giant moves with the tasks** (a sketch for the implementer; Giant belongs to a CPU, the depth to a task):

  ```c
  u64 irq_save(void) {                 /* today: pushfq; cli */
      u64 f = read_rflags(); cli();
      Cpu *c = this_cpu();
      if (c->giant_depth++ == 0) giant_spin_lock(c);     /* spins with interrupts off, serving c's IPI mailbox */
      return f;
  }
  void irq_restore(u64 f) {
      Cpu *c = this_cpu();
      if (--c->giant_depth == 0) giant_unlock();
      if (f & RFLAGS_IF) sti();
  }
  /* schedule(), inside its own irq_save:   prev->giant_depth = c->giant_depth;  context_switch(...);
   *                                         c = this_cpu(); c->giant_depth = current->giant_depth;
   * a new task (task_entry_trampoline, fork_child_start) and the idle loop: c->giant_depth = 0; giant_unlock(); then sti or iretq. */
  ```

  The lock is held without a break from the moment a task decides to block until the next task runs on that CPU, which is what makes the switch safe;
  a CPU that picks the blocked task later takes it over inside its own `schedule()`, already holding Giant. `current` itself may be cached by the compiler
  across a switch (a task is the same task on any CPU); every other per-CPU read is a `volatile` access.
* **Sleeping locks.** `Mutex`, `Semaphore` and `WaitQueue` keep their interfaces (99 + 11 + 94 call sites). In phase D each wait queue gets its own
  spinlock instead of Giant, and the check-then-block sites move to one helper, `wq_block_locked(wq, lock)`, which queues the task and marks it
  blocked under the object's lock, then gives the lock back and calls `schedule()`; a waker takes the same lock, so the wake-up cannot fall between the
  check and the sleep.
* **Order** (written down in `kernel/include/lock.h` with ranks the checker enforces): sleeping locks first, outermost to innermost: the namespace (`g_ns`),
  a volume's lock, the address-space lock, the network lock; then spinlocks: Giant (while it exists), an object's lock (pipe, socket, tty, epoll), a wait
  queue's, a futex bucket's, the run queue's, the allocators', the console's (innermost: anything may log). Never: sleep, or wait for another CPU, while
  holding a spinlock other than Giant.
* **The lock checker** (`lockcheck`, on in every QEMU test, a word away on the Dell): per CPU a stack of held spinlocks; a report through `KWARN` (counted in
  `/proc/kstats`) for an acquisition against the ranks, for `schedule()` with a spinlock held, for interrupts found on with a spinlock held, for a lock
  held longer than 10 ms (with the place that took it), and for a spin longer than one second (with the holder's CPU and place: a deadlock names itself).
  `/proc/locks` counts acquisitions, contended acquisitions and the longest hold per lock: the measurement that says which part of Giant to split next.
* **The clock** gets a sequence count (below); per-CPU counters need no lock.

### The scheduler (phases C and D)

* **One run queue first**: a FIFO of READY tasks next to today's list of all tasks (`task.c:16`), so `pick_next` no longer walks sleeping tasks. Under
  Giant in phase C, under its own spinlock in phase D. Each CPU picks from it; a task that last ran on this CPU is preferred (warm caches); every task has
  an allowed-CPU mask. In phase C kernel threads are allowed on CPU 0 only (the drivers' threads were written for one CPU and keep that world while user
  code spreads out); phase D lifts that after a review of the 24 thread starts.
* **The switch holds the lock across `context_switch`** and the task that comes out on the other side lets go of it (the xv6 approach): a task marked
  blocked cannot be picked by another CPU before its registers are saved. With Giant this is automatic; the run-queue lock of phase D keeps the rule, and a
  per-task `on_cpu` flag catches a mistake. Each CPU has its own idle task (`sti; hlt`) and its own reap list (a dead task's stack is freed by the CPU
  that switched away from it, `task.c:129-144`).
* **The tick:** CPU 0 keeps today's tick (the PIT through the PIC, or its local APIC timer when the PIT is silent); every AP ticks with its own local APIC
  timer at 1 kHz (the count measured once by `lapic_timer_start`, `lapic.c:155-170`, reused by the APs; the TSC-deadline mode is a later refinement).
  Every CPU's tick charges CPU time to its own task (`tick_charge` per CPU), counts down the slice, feeds the lockup detector and the
  process's virtual and profiling timers. **CPU 0 alone** keeps the global work: `g_ticks`, the PM-timer watch, the sleeper scan, alarms, POSIX timers, the
  key repeat. Phase D replaces the sleeper scan over every task (`task.c:236-248`) with a list sorted by deadline.
* **Waking an idle CPU:** in phase C a READY task waits for the next tick of an idle CPU (at most a millisecond); phase D adds the reschedule IPI (to an
  idle CPU, and to the CPU of a thread that just got a signal). Per-CPU run queues with stealing are not planned: four cores do not need them, and
  `/proc/locks` will say if the queue's lock ever gets hot.

### Interrupts: the I/O APIC and MSI (phase E)

* **The I/O APIC takes the four legacy lines only**: IRQ0 (the PIT, GSI 2 through the override on both QEMU and, presumably, the Dell), IRQ1 and IRQ12
  (PS/2), IRQ4 (COM1), with polarity and trigger from the MADT overrides (ISA default: edge, active high). Destination CPU 0 first; then the PICs are
  masked completely and LINT0 is masked. The ACPI SCI (GSI 9, level) stays unrouted: the power button is polled and GPE handling needs AML.
* **MSI and MSI-X for the PCI devices** (PCI Local Bus 3.0 6.8; PCIe base, MSI-X): `pci.c` already finds both capabilities (`/proc/hwinfo` prints them). A
  vector allocator hands out 0x50-0xEF; the message address is 0xFEE00000 with the destination APIC id in bits 19:12, the data the vector (fixed delivery,
  edge); INTx is switched off (command register bit 10); MSI-X tables are mapped from their BAR with `ioremap`.
* **No AML.** PCI INTx through the I/O APIC would need the `_PRT` methods, that is an AML interpreter; MSI never touches the I/O APIC, so devices that
  have MSI get interrupts and the rest stay polled, as today.
* **Drivers keep their threads.** The interrupt handler acknowledges the device and posts the driver's semaphore; the thread's `task_sleep_ms(1)` becomes
  `sem_wait_timeout(&irq_sem, 100)`, so a lost interrupt costs latency, never a hang. In this order: NVMe (`BLK_POLL` sleeps a whole millisecond after 96 us
  of spinning, `kernel/drivers/blkdrv_util.h:31-44`: an MSI-X completion ends that), xHCI (usbd), e1000e/I219 (Yukari), AHCI, HDA, virtio. `irq=poll`
  (also `msi=off`, `ioapic=off`) brings back today's polling.
* **What QEMU can test** (from `tests/host/hwreports/qemu-q35-full.txt`): e1000e MSI and MSI-X, intel-hda MSI, nvme MSI-X only, qemu-xhci MSI-X only,
  AHCI MSI; virtio-net MSI-X (the other reports). The harness's default `e1000` (QEMU's 82540EM) should offer neither and stay polled, so both paths keep
  running in the suite; no report in the tree lists that card yet, so check it with `/proc/hwinfo` first.
* **Vectors:** 0x20-0x2F the PIC (until phase E masks it), 0x40 the local APIC timer (today's `LAPIC_TIMER_VECTOR`), 0x50-0xEF devices, 0xF0
  reschedule, 0xF1 TLB shootdown, 0xF2 call-function (MTRR changes, reading another core's thermal sensor), the stop request as an NMI (delivery mode NMI:
  it reaches a CPU with interrupts off), 0xFF spurious.

### TLB shootdowns (phase C)

* Each address space keeps the set of CPUs that have its PML4 loaded (set and cleared where `schedule()` switches CR3, `task.c:177`). There is no lazy TLB:
  a CPU that runs a kernel thread has the kernel's PML4 loaded and holds no entries of the process it left.
* `tlb_shootdown(as, start, end)`: invalidate locally, write the range into each other member's mailbox, send IPI 0xF1, wait until each has acknowledged.
  More than 32 pages: a full flush (CR3 reload) instead of `invlpg` one by one.
* **No deadlock with interrupts off:** a CPU waiting for acknowledgements serves its own mailbox while it waits, and so does every CPU spinning for a
  spinlock (Giant included): a target that sits in a spin loop with interrupts off still acknowledges. A request that is not acknowledged within a second
  is a panic that names the CPU and its last RIP.
* **Free after the flush:** `uvm_unmap` collects the pages and frees them after the shootdown (`uvm.c:130-132` frees each at once today); the same for
  `madvise` (`kernel/linux/mem.c:72-73`).
* **Fork** marks every private entry of the parent read-only (`uvm.c:290`) and then shoots down the parent's whole address space once, before the call
  returns; `uvm_cow_break` flushes the one address on the other CPUs of the address space (`uvm.c:235`, `247`) and tests the count atomically.
* **The kernel half:** a dead task's stack slot keeps its pages mapped and is reused as it is (`vmm.c:211-224` unmaps today), so no kernel-half shootdown
  is ever needed; the boot-time flushes (`fb.c:55`, `mtrr.c`) run before the APs start; `efireset.c` runs only after the others are stopped.
* `tlb=all` (debug word): every shootdown flushes everything everywhere, to tell a range bug from a missing shootdown.

### One TSC clock across the cores (phases A and B)

* **The hardware:** the i5-7500's TSC is invariant and all cores leave reset together, so their TSCs agree unless the firmware wrote one of them;
  `IA32_TSC_ADJUST` (where CPUID offers it) is copied from CPU 0 to every AP at start-up (SDM vol. 3B 17.17.3), which undoes such a write. QEMU's TCG derives
  every virtual CPU's TSC from the same host clock.
* **The check:** at start-up CPU 0 and the AP take turns reading the TSC and publishing it through a shared word, 10 000 rounds; no reading may be
  smaller than the other CPU's last published one. The largest step backwards is logged (`smp: CPU 2 (APIC 4): TSC 0 counts behind CPU 0`) and shown in
  `/proc/cpus`. A CPU that fails is left parked unless `tsc=unstable` makes the uptime count the ticks (`clock=ticks`), which needs no TSC agreement.
* **The software:** the clock's fields (`timer.c:60-81`) get a sequence count: CPU 0's tick is the only writer (the PM-timer watch, `clock_rebase`,
  `clock_to_ticks`), readers retry instead of turning interrupts off (`uptime_ns`, `timer.c:104-109`, gets cheaper too); `tick_charge`'s two fields move into
  `Cpu`.

### The panic, the watchdogs, power off and restart (phases B and C)

* **Panic:** the first CPU to panic wins an atomic compare-and-swap (`panic_begin`, `panic.c:174-179`); a second CPU that panics at the same moment prints
  one line and halts. The winner sends every other CPU the stop NMI (they write their RIP into their `Cpu` for the record and halt with interrupts off),
  waits up to 10 ms, breaks the console lock and goes on as today (the record in RAM, the netconsole flush, the restart of `panic=`).
* **Soft lockups:** per CPU, as today, from every CPU's tick. **Hard lockups:** the buddy scheme: every CPU's tick bumps its heartbeat, CPU 0's tick (and
  one AP's, for CPU 0) checks the others; a heartbeat that stopped for `hardlockup.thresh` seconds gets an NMI and the stuck CPU prints its registers and
  backtrace. The handler, the words and the report are those of HARDENING.md's design ("The hard-lockup detector", steps 3 to 6); only the NMI's source
  differs, and this one works in QEMU (`crash=hardlock` becomes testable there with two CPUs or more; when every CPU is stuck, the TCO watchdog is still
  the last word).
* **Power off, restart, the firmware's reset:** the other CPUs are stopped first (the stop NMI, then a check that each has arrived), then today's
  sequence, which assumes nothing else polls the network cards (`power.c:21-31`, `net.c:197-205`).
* An observation to try on the Dell later: the SMI reset register froze the Dell, "presumably" because SMM waits for every processor and the APs were in
  INIT (docs/POWER_AND_TIME.md). With the APs started and halted, `reboot acpi` might work. It may also freeze the machine again (the TCO watchdog restarts
  it): only with the owner's yes.

### What programs are told (phase D)

`/proc/cpuinfo` gets one block per CPU (`processor`, `apicid`, `core id`, `cpu cores 4`, `siblings 4`), `/proc/stat` a `cpuN` line per CPU,
`/sys/devices/system/cpu/online` `0-3`, `sched_getaffinity` the online set and `sched_setaffinity` a real mask, `getcpu` the CPU from `gs:`, winrun's
`GetSystemInfo` the count and the active mask (`user/bin/winrun/win32.c:1423-1435`), `/proc/hwinfo`, `/proc/acpi` and `/proc/thermal` the truth
(`thermal.c` can read every core's sensor with a call-function IPI). `nproc`, Python's `os.cpu_count()` and `make -j` follow from these. `rseq` stays
unsupported (`kernel/linux/syscall.c:752`), so glibc's `sched_getcpu` asks `getcpu`; `membarrier` is not offered either.

## Phases

Each phase ends with its tests passing in QEMU at `-smp 1`, `-smp 2` and `-smp 4` (the harness puts `-smp 1` first and appends `extra`, and a later
`-smp` wins: `Qemu(extra=["-smp", "4"])` works today, as this round's look at QEMU did; a `smp=N` argument in `tools/qemu.py` would be cleaner, the
lead's file) and the whole suite passing at `-smp 1`. A size is in agent rounds (one agent, one brief, about a working day).

| phase | what | done in QEMU when | on the Dell | size |
|---|---|---|---|---|
| **A** start and park | the MADT list, the trampoline, INIT-SIPI-SIPI, `ap_main` (GDT/TSS/IST, `cpu_init`, SYSCALL MSRs, MTRR copy, TSC_ADJUST, local APIC), the TSC check, park; `smp=off`, `maxcpus=`, `/proc/cpus` | `smp_cores_start_and_park`: `/proc/cpus` lists 4 CPUs parked with APIC ids 0-3, each arrived in under 100 ms, TSC offset 0; `smp=off` gives today's log line; `maxcpus=2` starts one AP; `-smp 1` starts none and says so; the `power_` tests pass with parked APs | a pull or push on trial (the update system falls back by itself); `/proc/cpus` (expect APIC ids 0, 2, 4, 6 and TSC offsets of 0), the boot log's arrival times, `reboot pci`, power off and Wake on LAN, `dell-check.py` | 1 |
| **B** per-CPU data and locks, one CPU running | `Cpu`, GS and SWAPGS on every entry and exit, the per-CPU GDT/TSS/IST, SYSCALL through `gs:`, `current` through `gs:`; the spinlock, Giant behind `irq_save`, the lock checker, `/proc/locks`; the clock's sequence count; atomic reference counts; panic's atomic owner | the whole suite at `-smp 1` and at `-smp 4` with the APs parked; `windows_gs_base_per_thread`; new: the NMI-in-user-mode test (QMP `nmi` while a TEB is in GS), the lock checker reporting a deliberate wrong order (`crash=lockorder`), the self tests of the spinlock, Giant's depth across `schedule()` and the sequence count; `tools/smp-census.py` shows `sched_globals` and `refcount` at 0 and `cpu_tables` only in the per-CPU set-up | the full `dell-check.py` and the Windows programs (`teb.exe`, `seh.exe`, `threads.exe`) | 2 |
| **C** a second CPU runs user processes | APs enter the scheduler; one run queue under Giant; kernel threads on CPU 0; the local APIC tick on every CPU, the global work on CPU 0; TLB shootdowns with the mailbox; the stop NMI for panic, power off and restart | the whole suite at `-smp 2`; `smp_two_busy_processes` (two 2-second loops end within 3 s of wall time: both CPUs worked); `smp_stress` (a new user program: threads on futexes, pipes, fork/exec/wait, mmap/munmap/mprotect and writes to copy-on-write pages, checksums compared, 60 s, no `KWARN`); `smp_tlb_shootdown` (one thread reads a page in a loop, another unmaps it: SIGSEGV within 10 ms; the same with `mprotect`); `smp_cow_fork_while_writing` (a thread writes a counter page while another forks: the child sees one consistent value); `smp_panic_stops_others` (one incident text, all CPUs stopped) | `dell-check.py`, then `smp_stress` for 10 minutes and four Python processes at once | 2 |
| **D** all four, Giant split | `-smp 4`; kernel threads anywhere; the reschedule IPI; Giant split where `/proc/locks` says (run queue, wait queues with `wq_block_locked`, futex buckets, the allocators, the page fault under its address-space lock only, pipes and sockets); the sorted sleeper list; the views of programs (cpuinfo, stat, sysfs, affinity, getcpu, `GetSystemInfo`); every core's temperature | the whole suite at `-smp 4`; `smp_stress` for 10 minutes; four CPU-bound processes run 3.2 times as fast as one after another; gcc in the Linux root with `make -j4` faster than `-j1`; `nproc` says 4 and `os.cpu_count()` 4; `getcpu` differs between busy threads | the same, timed; `sensors`/`/proc/thermal` with four cores | 2-3 |
| **E** the I/O APIC and MSI | the legacy lines through the I/O APIC, the PICs masked; MSI/MSI-X with a vector allocator; NVMe, xHCI, e1000e, AHCI, HDA, virtio by interrupt with a 100 ms safety net; `irq=poll`; `/proc/interrupts` per CPU | `irq_ioapic_legacy` (keyboard, serial and the PIT through the I/O APIC; the PIC masked; also with `pit=off`); `irq_msi_<device>` for each of the six (the device's interrupt count grows, the polling thread's wake-ups fall); `irq=poll` gives today's behaviour; a 4 KiB NVMe read takes well under a millisecond | first, read-only: `cat /proc/hwinfo` for the `msi=`/`msix=` of the five devices; then the pull, `dell-check.py`, the USB keyboard and stick (xHCI), the network (I219), the disk (NVMe), sound | 2 |

The new tests live in `tests/case_smp.py` and `tests/case_irq.py` (each phase adds its own `@test` functions, nothing shared is edited), the stress program
in `user/test/smpstress.c`; the census is the progress meter:

| after | the census should show |
|---|---|
| A | `stated` without the lines of `lapic.c`, `acpi.c` and `hwinfo.c` that say only the boot processor runs |
| B | `sched_globals` 0, `refcount` 0, `cpu_tables` only in the per-CPU set-up, the 16 `cli_sti` places each reviewed (most stay: `cli` before `hlt`, the syscall return) |
| C | every one of the 8 live-entry changes followed by a shootdown (a new category `shootdown` counts them), `kthreads` with an affinity |
| D | `irq_save` down by the sections of the scheduler, the wait queues, the futex, the allocators and the pipes and sockets; `cpu_count` and `stated` 0 |
| E | `sleep_poll` and `busy_wait` down in `nvme.c`, `xhci.c`, `e1000.c`, `ahci.c`, `hda.c`, `virtio_*.c` |

**Size:** 9 to 10 agent rounds. A and B are sequential; C and E can run side by side after B (mostly different files: the scheduler and `uvm.c` against
`pci.c`, the I/O APIC and the drivers; both touch `trap.c` and `lapic.c`, small merges for the lead); D follows C. A first useful milestone is the end of C
(user programs on two cores), the owner's goal the end of D and E.

## Risks, and how each is kept small

| risk | how it would show | what keeps it small |
|---|---|---|
| A hang on the Dell at an AP's start | no `[Alice]` arrival line, a black screen | `smp=off` and `maxcpus=1` on the command line; one AP at a time with a 100 ms limit (a missing AP is logged and skipped); the update system's trial start falls back to the previous build by itself; the TCO watchdog restarts a frozen machine |
| A lock-order deadlock | a CPU that spins for ever | the lock checker's ranks (reported on the first wrong order, long before a deadlock), the one-second spin report naming the holder, the buddy NMI with a backtrace |
| A lost wake-up or a task run on two CPUs | a thread that never wakes; a corrupted kernel stack | Giant keeps today's semantics in phases B and C; `wq_block_locked` is the one way to sleep in phase D; the `on_cpu` check; `smp_stress` with futex ping-pong for 10 minutes |
| A missing TLB shootdown | memory corruption seen much later | `smp_tlb_shootdown`, `smp_cow_fork_while_writing`, `tlb=all`, and pages freed only after the flush |
| SWAPGS on a wrong path | a kernel that uses a program's GS as its `Cpu` (a crash or worse) | done in phase B while one CPU runs everything, so the whole suite checks every entry and exit; the sign test for NMI, #DF and #MC; the NMI test with a TEB in GS |
| TSCs that disagree | a clock that steps backwards between CPUs | `TSC_ADJUST` equalized, the start-up check with its logged skew, `tsc=unstable` |
| MTRRs that differ between cores | slow or wrong caching of the framebuffer | the copy at the AP's start (after `fb_tune`), read back and compared in `/proc/cpus` |
| Giant too hot | four cores not much faster than one | `/proc/locks` measures it; phase D splits it where it says; four cores spend most time in user code, which Giant never holds |
| One CPU gets slower | the whole suite slower at `-smp 1` | Giant costs one locked instruction per `irq_save` when nobody else wants it; `smp=off` starts no AP at all; phase B compares the suite's time before and after |
| A driver written for one CPU | a device that misbehaves when its thread moves | kernel threads stay on CPU 0 until phase D reviews each; the drivers keep their threads in phase E (the interrupt only wakes them) |
| A race QEMU does not show | trouble on the Dell only | QEMU runs multi-threaded TCG (real parallelism, observed this round); `smp_stress` on the Dell for 10 minutes per phase; `lockcheck` on the Dell too |
| A loaded test PC | `-smp 4` guests take four host threads each | the SMP tests run in the lead's QEMU slots (or count twice in `qemu-slot.py`); the everyday suite stays at `-smp 1` until the owner decides otherwise (decision 6) |
| An interrupt storm (level-triggered or a stuck MSI) | a CPU stuck in its handler | edge-only MSI, the legacy lines edge as the overrides say, `irq=poll`, and the handler counts in `/proc/interrupts` |

## Decisions for the owner (before phase A)

**Decided on 2026-12-08 by the owner: "Yes, as recommended".** That settles 1 to 5 as recommended below: one big lock first, split by
measurement; per-CPU data through GS with SWAPGS; one run queue; SMP the default once phase C passes on the Dell (`smp=off` stays); phase E beside C.
For 6, the `smp=N` argument of `tools/qemu.py` comes with phase A; whether the everyday suite moves to `-smp 2` is decided when phase C lands. For 7,
the read-only look happened on 2026-12-01 (`docs/logs/real-machine-2026-12-01-evening.log`, the project notes): the MADT lists 4 local APICs, all enabled, and one
I/O APIC (id 2 at `0xfec00000`, GSI base 0); TouhouOS's `lspci -v` prints no PCI capabilities, so phase A adds a capability listing and the devices'
`msi=`/`msix=` are read on the Dell with it.

1. **One big lock first (Giant behind `irq_save`), split later by measurement** (recommended), or fine-grained locks from the start (each of the 339
   sections analysed and given its own lock: several rounds more before anything runs on two cores, with more room for subtle mistakes).
2. **Per-CPU data through GS with SWAPGS** (recommended; the user GS base, the TEB, is kept in `IA32_KERNEL_GS_BASE` while the kernel runs, exactly as on
   Windows), or a kernel that never touches GS (per-CPU SYSCALL stubs and `current` from the stack).
3. **One run queue** (recommended for four cores), or per-CPU queues with stealing.
4. **When SMP becomes the default:** after phase C passes on the Dell (recommended), or only after D. `smp=off` stays on the command line for good either way.
5. **Phase E alongside C** (a second agent after B; recommended, it helps one core too), or after D.
6. **The test harness:** a `smp=N` argument in `tools/qemu.py` and whether the everyday suite moves to `-smp 2` once phase C lands (two host threads per
   guest; the lead's slots).
7. **A read-only look at the Dell before phase E** (`cat /proc/hwinfo` saved to `docs/logs/`, the lead's job): the `msi=`/`msix=` of the five devices, and
   the MADT's processor entries listed against enabled, its overrides and NMI entries. The APIC ids themselves first appear with phase A's `/proc/cpus`.

## Not in this plan

Hyperthreading (the i5-7500 has none), NUMA, CPU hot-plug, per-core frequency control, PCID and global pages (an optimization for later, which would
make shootdowns of the kernel half necessary), the x2APIC above 255 processors, PCI INTx routing (needs AML), the ACPI SCI and GPEs.

## State

### Phase C: a second CPU runs user processes (2026-12-15, branch `agent/smp-c`; opt-in with `smp=run`)

**Opt-in until the Dell has passed.** The default is still phase B's: the others start, check themselves and park. `smp=run` on the kernel command line
makes them run user processes (`maxcpus=N` still limits them, `smp=park` says the default explicitly, `smp=off` starts none); the lead flips the default
after the Dell check, as the owner decided. The harness: `TOUHOU_SMP=2 TOUHOU_SMP_MODE=run python tests/run_all.py GROUP` (or `Qemu(smp_mode="run")`)
adds `smp=run` to every command line that has no `smp=` word of its own (`tools/qemu.py`).

* **The start** (`smp.c`): with `smp=run` a processor that passed its TSC check does not park; it waits for the boot processor's go. The boot processor
  measures the local APIC timer once (10 ms against the TSC, `lapic_timer_count`; every core's timer runs from the same clock), makes each one's idle
  task record (the context it waits in: `sched_idle_create`), and says go; each loads the kernel's IDT, starts its timer periodic at 1 kHz with that count
  (`lapic_timer_ap_start`), and idles in `sti; hlt` until the run queue holds a task it may run (`sched_ap_enter`). Boot log: `smp: 3 of 3 other
  processors run user processes (phase C, smp=run): started in 242 ms; ... a local APIC tick of 63499 counts on each, TLB shootdowns through IPI 0xf1`.
  (A latent phase B slip went with it: `ap_main` cleared `IA32_GS_BASE` after setting it; harmless while the others only parked.)
* **The scheduler** (`kernel/sched/task.c`): one FIFO of READY tasks (`rq_next`, `on_rq`) beside the list of all tasks, under Giant; every way to READY
  goes through `task_make_ready` (the sleeper scan, the wait queues, `task_interrupt`, a new task, and one line in `futex.c`'s wake-up). `schedule()` takes
  the oldest task this processor may run (`cpu_mask`: kernel threads have CPU 0 only, the kernel halves of user processes every CPU), puts a preempted
  task at the end, and runs its own idle task when nothing fits. Giant is held across `context_switch` and let go by the task that comes out on the other
  side (the xv6 way, as phase B built it); `on_cpu` says where a task runs, cleared by the processor that switched away from it (`finish_switch`, also in
  `task_first_run`); a READY task found in the queue while it still runs elsewhere is reported once (a KWARN) and left there. A task's state is the truth,
  the queue only the order: a task that is no longer READY is dropped when it is met. Each processor has its own idle task (CPU 0's is on the task list,
  as before; the others' are records outside it, so `/proc`'s idle time is still CPU 0's) and its own reap list. Not done: preferring the processor a
  task ran on last (the queue is strict FIFO), the reschedule IPI (phase D: a READY task waits for an idle processor's next tick, at most 1 ms).
* **The tick on every CPU:** an AP's local APIC tick (`trap.c` sends `LAPIC_TIMER_VECTOR` on an AP to `sched_ap_tick`) charges its own task by the clock
  (`ap_charge`, as `timer.c`'s `tick_charge` does for CPU 0), counts the slice down and sets `tick_pending`, so `task_on_trap_return` feeds the lockup
  detector and the process's virtual and profiling timers on every CPU. CPU 0 alone runs `timer.c`'s `tick()`: `g_ticks`, the PM-timer watch, the key
  repeat, and `sched_tick`'s sleeper scan, alarms and POSIX timers. An idle AP looks at the queue at a tick only when the queue holds something.
* **TLB shootdowns** (`kernel/arch/x86_64/ipi.c`; the header explains the protocol): each CPU's record has a mailbox (`tlb_pml4`, the range,
  `tlb_req`/`tlb_ack`) and the PML4 it has loaded (`loaded_pml4`, written in `schedule()` before CR3; exec's window is covered by the running task's own
  PML4). `tlb_shootdown(pml4, start, end)` holds Giant, writes the request into every other running CPU that has the address space loaded, sends IPI
  0xF1 (handled before Giant in `trap_handler`), and waits; a target invalidates with `invlpg` (or a CR3 reload past 32 pages, or with `tlb=all`) only
  when the address space is in its CR3, and answers. Every waiter serves its own mailbox while it spins: the initiator, and every CPU spinning for Giant
  or a spinlock (`cpu_relax_serving` in `spinlock.c`'s two wait loops). No answer within a second is a panic naming the CPU and where its last tick found
  it. The shootdown points: `uvm_unmap` and `madvise(MADV_DONTNEED/FREE)` free their pages only after the shootdown (batches of 32), `uvm_protect`, the
  copy-on-write break to a new page (the old page is freed after it; the break in place only widens the rights, and a stale read-only entry elsewhere
  just faults once more: `uvm_fault`'s "another thread broke the sharing"), fork (the parent's whole address space once, after its entries became
  read-only, before fork returns), `mremap`'s old range, and the kernel half: a dead task's stack is shot down on every other running CPU right after
  `kstack_free` (the design kept the stack slots mapped instead; that needs `vmm.c`, which was not this round's file; Giant keeps `kstack_alloc` out
  meanwhile). The copy-on-write reference count is read atomically. `/proc/cpus` counts the requests sent and each CPU's served ones.
* **The stop NMI** (`ipi.c`, `trap.c`, `smp.c`'s `ap_trap` for a parked CPU): `smp_stop_others` sets each other online CPU's `stop_req` and sends it an
  NMI through the ICR without Giant (`lapic_send_ipi_nolock`); its NMI handler writes where it was and halts with interrupts off inside the handler.
  **Panic:** the winner of `panic_begin` stops the others (waits up to 10 ms), takes Giant over whoever held it (`giant_panic_take`: a ticket of its
  own, served at once) and writes the incident; the record gets one line more: `[Akyuu] panic on CPU 2: the other processors: CPU 0 stopped at rip
  0x...; CPU 1 stopped at rip 0x...; CPU 3 stopped at rip 0x...`. **Power off and restart** (`power.c`'s `stop_others`): the task moves to CPU 0
  (`sched_move_to_cpu0`; the firmware's reset call and the chipset are expected from the boot processor), takes Giant (no other CPU is then inside a
  section), stops the others (100 ms) and goes on as before; `efireset.c` runs inside the restart, after the stop.
* **`/proc/cpus`:** `STATE` is `running` or `idle` for a CPU that takes tasks (CPU 0 included once others run), `phase: C (...)` with the tick count,
  and a line `queue: N READY; shootdowns: N sent; CPU 0: N ticks, N served; ...`; without `smp=run` it says `phase: B` (it said `phase: A` before).
  `/proc/acpi` and `/proc/hwinfo` say how many run user processes. **`/proc/thermal`** reads core 0's registers on CPU 0 (`sched_pin_cpu0` for the
  look), so "core0" stays core 0 whichever CPU the reader runs on.
* **Small items:** the one-processor texts of `thermal.c`, `fbtune.c`, `hwinfo.c` and `acpi.c`; `KWARN` names its file without the Windows path
  (`warn.c` strips `\` too).

**Tests** (`tests/case_smp.py`; the program `user/test/smpstress.c`, installed in `/ScarletDevilMansion/lib/kernel-tests/`):

* `smp_c_others_run_user_processes` (-smp 4): the three join, `/proc/cpus` says phase C and counts every CPU's ticks, four busy loops at once take well
  under four times one alone, `/proc/acpi` and `/proc/hwinfo` say so, no warning.
* `smp_two_busy_processes` (-smp 2): two 2-second loops end within 3 s with `smp=run`; the same pair with `smp=park` takes about twice as long, so the
  check can tell (one run: alone 1927 ms, the pair 2320 ms with `smp=run`; alone 2065 ms, the pair 4014 ms parked; by hand earlier: 1880 against 1822
  and 1837 ms). With four at -smp 4 the four loops took 823 to 1116 ms against 1311 ms for one alone measured a moment earlier (this PC's load moves
  such numbers by a third).
* `smp_tlb_shootdown`: `smpstress tlb unmap|protect|write 10`: a thread reads (writes) a page in a loop while the main thread unmaps it or takes the right
  away; each round in its own process; at least half of the rounds must have had the two threads running at the same moment (the reader moved on
  while the main thread spun 2 ms without a break). The reader's SIGSEGV came 60 to 2000 us after the call began (the limit is 10 ms).
* `smp_cow_fork_while_writing`: `smpstress cow 20`: a thread increments a counter page while the main thread forks; the child reads the counter for
  20 ms and must see one value.
* `smp_stress` (60 s, `SMP_STRESS_SECONDS` to change it): `smpstress stress`: three threads on a mutex, two handing a turn over through a condition
  variable, a pipe pump with a checksum (a child writes 128 KiB of a known stream), fork + exec of itself with an exit status the parent can predict,
  mmap/mprotect/partial munmap with every byte checked, and copy-on-write rounds where parent and child write alternate words of a 128 KiB buffer
  after the fork and check each other's half is untouched. One run: 338 million mutex increments, 3 569 hand-overs, 535 pipe rounds (67 MiB), 3 614
  exec, 71 498 mmap rounds, 2 730 copy-on-write rounds, 279 695 shootdowns (served about evenly by the two CPUs), no warning. `/proc/lock_stat` after
  another run: Giant 12.6 million acquisitions, 1.25 million contended (10 %).
* `smp_panic_stops_others` (-smp 4, two busy programs and a printing loop running): `echo panic > /proc/panic`: one incident text, the line naming the
  three others stopped with their RIPs, nothing printed afterwards.
* `smp_c_power_off_and_restart`: poweroff with programs running on three others; reboot, and the next boot runs them again.
* `smp_c_selftest`: `selftest smp=run` at -smp 2 (the SMP part sends the running CPU an NMI through the ICR: its own record counts it, it goes on).
* `smp_c_maxcpus_still_limits` (`smp=run maxcpus=2` at -smp 4: one runs, two stay off, shootdowns and the stop reach only the one) and
  `smp_c_tlb_all_word` (`tlb=all`: the tlb, cow and stress checks pass with every shootdown flushing everything).
* The tests of phases A and B now say `smp=park`, so they keep testing the park when the default flips.

**At -smp 4** (`smpstress stress 120` with `smp=run`, by hand): SMPSTRESS PASS; 108 million mutex increments (the three threads now contend for real,
where at -smp 2 they mostly took turns), 26 328 hand-overs, 4 881 pipe rounds (610 MiB), 10 177 exec, 31 176 mmap rounds, 7 725 copy-on-write rounds,
287 764 shootdowns served about evenly by the four CPUs, no warning; Giant 18.5 million acquisitions, 6.7 million of them contended (36 %, against
10 % at -smp 2): the measurement phase D starts from. `tlb unmap 5` and `cow 5` passed after it.

**The shootdown tests fail without the shootdowns** (checked once by hand, with `tlb_shootdown` returning at once for user address spaces): the reader's
SIGSEGV came after 13 ms, 23 ms, 317 ms and 1.3 s, or not within 2 s at all; the copy-on-write child saw the counter change (455161, then 487351); a
moment later the guest reset itself (a triple fault): pages freed while another CPU still wrote through its TLB.

**The census after phase C** (`python tools/smp-census.py`): a new category `shootdown`, 8 places in 3 files: `uvm.c`'s `flush_run` (behind `uvm_unmap`
and `uvm_protect`), the copy-on-write break and fork's, `mem.c`'s two in `madvise` and two in `mremap`, and the reaper's for a dead task's stack
(`task.c`). Every one of the 8 live-entry changes of item 4 above is followed by one, except the copy-on-write break in place, which only adds a right
(the comment at `uvm_cow_break` says why). `kthreads` 26 in 20 files, each now on CPU 0 alone (`task_build`'s `cpu_mask`) until phase D reviews them.
`sched_globals` and `refcount` stay 0, `atomics` 108 (87 after phase B), `stated` 24: the remaining ones are what programs are told (phase D) and the
"interrupts off" comments, which Giant keeps true.

**Not done in phase C, or only approximated:** kernel threads anywhere and the reschedule IPI (phase D; a woken task waits at most a tick for an idle
CPU); preferring the CPU a task ran on last; `/proc/stat` and the load average count CPU 0's idle task only (the others' idle records are outside the task
list), and what programs are told about processors is still one (phase D); a dead task's stack is shot down at every exit instead of the slot staying
mapped (needs `vmm.c`); the hard-lockup buddy detector and `crash=hardlock` on two CPUs; `reboot acpi` with the APs stopped (the Dell's SMI question
above) is untried. (The MTRRs are written only before the APs start: the boot's `fb_tune` and the selftest's `fb_tune_selftest` both run earlier.)

**The one-CPU cost** (as phase B measured it: `sigbench` and two shell loops under `-icount shift=0,sleep=off` at `-smp 1`; `main` at `7b8806aa`, the
branch point, against this branch): no difference at all. `getpid` 169 ns, `kill` + handler + `sigreturn` 1 600 to 1 604, `tgkill` 1 762, `sigaction`
313, `sigprocmask` 198 on both; 80 MB through a pipe 5.58 s on both; 200 runs of `true` 0.10 s on both. Without another running CPU a shootdown is a load
and a test, the run queue costs what the walk of the task list did, and the tick, the trap path and the switch gained a few stores.

**For the Dell** (the lead's; the plan's row C says `dell-check.py`, then `smp_stress` for 10 minutes and four Python processes at once): a push on
trial with `smp=run` added to the command line (a hang falls back to the previous kernel by itself). Then: `/proc/cpus` (phase C, CPUs 1 to 3 at APIC
ids 2, 4, 6 running or idle, every CPU's tick count growing, no line about ARAT in the boot log: an i5-7500 has the always-running APIC timer, and without
it an idle core's tick could stop in a deep C-state); `dell-check.py`; `/ScarletDevilMansion/lib/kernel-tests/smpstress stress 600` (SMPSTRESS PASS,
`/proc/kstats` warnings 0, `/proc/lock_stat`'s Giant line for the contention); `smpstress tlb unmap 20`, `tlb protect 20`, `cow 20`; four Python
processes at once against one alone (about the same time when all four cores work: `smpstress calibrate 2000` and four `smpstress busy N &` do the same
without Python); poweroff and Wake on LAN, `reboot`, and `echo panic > /proc/panic` with `panic=5` (the record must name three stopped CPUs).

**The broad groups with two CPUs running them** (`TOUHOU_SMP=2 TOUHOU_SMP_MODE=run`, 2026-12-15 afternoon, while eight more agents started on this PC):
`selftest`, `utest`, `threads_`, `cow_`, `clock_`, `power_` 23 of 23 (the two `clock_` tests that time the guest against the host failed once during the
load spike, `clock_without_a_pit_counts_the_tsc` with a guest that stopped printing a second into its boot, before any SMP code had run; both passed
alone right after); `windows_` 14 of 14; `smp_` 28 of 28 in the end, with two harness effects worth knowing: the last lines of a
panic (all CPUs halted) reached the harness through QEMU's socket only when QEMU exited, twice in a row, so `smp_panic_stops_others` now restarts the
machine (`panic=2`) and reads QEMU's own copy of the serial output; and once `smp_stress`'s output stopped after its first line and never came back
(it passed alone right after). That one was a real bug: with the counts printed every 10 s, a second hang showed the copy-on-write part frozen while
every other part went on, and both CPUs idle (QMP `info registers -a`): a lost futex wake-up. Fork looked at a page's futex waiters (`uvm_clone` asks
`futex_page_has_waiters`) and marked the parent's entry copy-on-write a moment later, outside Giant; a sibling thread on the other CPU could join a
futex wait list in between, keyed by that page (futex keys are physical addresses), and the parent's next write to the page (the lock holder letting
go) copied the word away to a new page: the wake-up went there, and the waiter slept for good (here the copy-on-write part's own thread, which
forks, most likely waiting for one of the locks libc's `fork()` takes, its stdio and malloc locks, while a sibling forked). On one CPU the window
needed a preemption at exactly that point. The look and the mark are now one step under Giant (`uvm.c`), so a waiter joins either before the look
(the page stays the parent's) or after the mark (`futex_key` then finds the page shared and takes its own copy first).
`smpstress forklock` (four threads on one mutex while a fifth forks) did not hit the window in 90 s without the fix; `smp_stress` hung in 2 of 6 runs
before it and in none of 6 after it. `smpstress` now also names a part that stops counting for 20 s and ends with status 3, so a stall fails the test
at once instead of hanging it. Separately: `serial_putc` (`kernel/drivers/serial.c`) gives the port up for good after 200 000 polls without the
transmitter getting ready, which a stalled QEMU socket could cause (not seen to happen; the lead's to judge).

`linux_` with two CPUs (after the fix): 60 of 62 in the run, Python 3.12 and gcc from the Linux root among them; `linux_dyn_loader` passed alone (in
the run its guest stopped printing in the middle of a line during the AHCI start, before any SMP code runs, as the `clock_` one above);
`linux_privileges_volume_groups_name_no_resident` never booted: its disk image is built in WSL, and that step timed out after 600 s while other
sessions held both WSL slots. Both passed alone right after the run: 62 of 62.

### Phase E: the I/O APIC and MSI (2026-12-15, branch `agent/smp-e`)

**The rule of phase E holds:** the legacy lines come through the I/O APIC, the PCI devices that have MSI or MSI-X interrupt CPU 0, the drivers keep
their threads and wait on the interrupt with a 100 ms safety net, and every device without MSI is polled as before. Everything goes to CPU 0
(phase C's CPUs take no device interrupt yet).

* **The I/O APIC** (`kernel/arch/x86_64/ioapic.c`, new; the 82093AA datasheet's register window and redirection entries, ACPI 6.5 5.2.12.3 and .5):
  `acpi.c` now keeps each I/O APIC's id and first GSI and the interrupt source overrides (`acpi_ioapic_info`, `acpi_isa_irq`). `irq_route_legacy()`
  (`irq.c`, one call in `kmain` right after `timer_verify`) gives the PIT (IRQ0, GSI 2 through QEMU's override), the PS/2 keyboard and mouse
  (IRQ1, IRQ12) and COM1 (IRQ4) a vector each from the device range, polarity and trigger from the override (ISA default: high, edge), fixed
  delivery to CPU 0 in physical mode; then both 8259s get mask 0xFF and LINT0 is masked (`lapic_lint0_mask`, new in `lapic.c`). When the PIT is
  the tick, its tick must arrive through the new route within 200 ms, or everything goes back to the PIC (the route is undone, LINT0 is ExtINT
  again; a log line says so): a lost tick would stop every sleeper. With `pit=off` the local APIC timer ticks and the keyboard and COM1 still
  come through the I/O APIC. `irq_register`, `irq_mask` and `irq_unmask` work the same before and after; a line a driver unmasks later is routed
  then. The SCI is not routed (it needs AML).
* **Vectors** (`irq.c`): 0x50-0xEF are handed out one at a time (`irq_vector_alloc`) to the legacy lines and to MSI/MSI-X; `trap.c` sends them to
  `irq_vector_dispatch` (two lines), which counts the interrupt for the CPU it came to, sends the end-of-interrupt (before the handler for an
  edge source, after it for a level one) and calls the handler; a vector nobody owns is acknowledged and counted. `idt.c` needed no change (all
  256 vectors already had stubs and interrupt gates). The self test: a vector raised by a self IPI arrives and is counted, the allocator, IrqWait,
  an I/O APIC entry written and read back.
* **MSI and MSI-X** (`pci.c`, PCI Local Bus 3.0 6.8, Intel SDM vol. 3A 10.11): one vector per function, address 0xFEE00000 with CPU 0's APIC id in
  bits 19:12, data the vector (fixed, edge); INTx off. MSI-X: the table mapped from its BAR (`pci_map_bar`), the function masked while entry 0 is
  written, every other entry masked; MSI: one message, the per-vector mask cleared where the capability has it. `pci_irq_enable` prefers MSI-X,
  `pci_irq_enable_as` lets a driver say which kinds it can use; `pci_irq_mask`, `pci_irq_disable`.
* **IrqWait** (`irq.h`): an event count. The waiter reads the sequence, looks at its device, and sleeps only if no interrupt came since
  (`irqwait_sleep(w, seen, 100)`): no lost wake-up between the look and the sleep, any number of waiters, posts do not pile up. A handler that wakes
  a waiter, or interrupts the idle task, asks for a reschedule on the way out: the driver's thread runs now, not at the next tick (an NVMe read
  behind a busy checksum loop waited up to 20 ms for that loop's slice before).
* **The drivers** (in QEMU, TCG, `-smp 1`):

  | device | kind | handler | the waiting side | QEMU, polled | QEMU, by interrupt |
  |---|---|---|---|---|---|
  | NVMe (`nvme.c`) | MSI-X | wakes the waiter | the I/O completion queue created with IEN on vector 0 (the admin queue's); `wait_cqe` spins 24 us, then sleeps on the interrupt | a 4 KiB read 227 us on average (273 sleeps of 1 ms in the test); 252 us in a second run, 326 in a third on a busier PC | 122 us; every sleep ended by the interrupt, none by the safety net; 174 and 337 us in the other two runs (the polled and the interrupt run of each pair one after the other) |
  | xHCI (`xhci.c`, `usb.c`) | MSI-X | wakes the driver's waits and usbd | IMAN.IE, USBCMD.INTE, IMOD 40 us; commands, control and bulk transfers wait on the interrupt; usbd naps up to 100 ms when every controller interrupts and nothing is under way; every pass over the event ring clears ERDP.EHB | usbd 690 (and 989) rounds a second at rest | 10 (and 10) |
  | e1000e (`e1000.c`, `net.c`) | MSI | reads ICR (acknowledges every cause), kicks Yukari | IMS = RXT0, RXDMT0, RXO, TXDW, LSC; ITR 50 us; re-armed after a MAC reset; Yukari rounds every 10 ms (protocol timers) instead of 1 when every card interrupts | Yukari 564 (614) rounds a second at rest; ping 1 ms | 93 (96); ping 1 ms (whole milliseconds only) |
  | AHCI (`ahci.c`) | MSI | takes each port's PxIS (kept for the waiter, which reads errors from it), clears IS | PxIE = completions and errors, GHC.IE at the end of the probe; the command wait spins 24 us, then sleeps on the interrupt | | the boot disk and a data disk read right; waits ended by the interrupt |
  | virtio-blk (`virtio_blk.c`) | MSI-X, modern transport only | wakes the waiter | `queue_msix_vector` 0 (read back), no configuration vector, the avail ring asks for interrupts; a request not done after 256 spins sleeps on the interrupt | | reads right, two readers at once |
  | virtio-net (`virtio_net.c`) | MSI-X, modern transport only | kicks Yukari | the receive queue on entry 0, the transmit queue without interrupts | Yukari 633 rounds a second at rest (the legacy transport) | 96 |
  | HDA (`hda.c`) | none: polled | | not done: the audio core's 5 ms mixing period paces the thread, not the device (an IOC per BDL entry would come every 85 ms), and the codec commands are bounded spins of microseconds; nothing would fall | | |

  QEMU's e1000 (82540EM, the harness's default card) has no MSI capability (`/proc/pcicaps`: `msi=no msix=no`) and stays polled, so both paths
  keep running in the suite; so do the legacy virtio-net (QEMU's default `virtio-net-pci` is driven through the legacy transport, where MSI-X
  would move the device configuration by four bytes), rtl8139 and r8169.
* **Switches:** `irq=poll` (everything as before phase E: the PIC, every device polled; the one difference left is that an interrupt which
  finds the CPU idle switches to the task it woke at once instead of at the next tick), `msi=off` (the I/O APIC, devices polled), `ioapic=off`
  (the PIC for the legacy lines, MSI for the devices), `msix=off` (MSI where a device has both), `<driver>.irq=poll` for one driver (`nvme`,
  `xhci`, `e1000`, `ahci`, `virtio-blk`, `virtio-net`).
* **`/proc/interrupts`**: Linux's layout with a vector column: per line and vector one count per CPU, the controller (`XT-PIC`, `IO-APIC`,
  `PCI-MSI`, `PCI-MSI-X`), the source (`2-edge`, `01:00.0-0`), the vector and the name; then `LOC` (when the local APIC timer is the tick), the
  vectors nobody owns, the 8259 interrupts after the move (0 expected), the route and MSI in words, and one line per I/O APIC. `/proc/hwinfo`'s
  `interrupts.` lines say the same. The counters behind "the polling thread's wake-ups fall": `/proc/usbstat` (`usbd_rounds`, `usbd_naps`,
  `usbd_interrupts`), `/proc/net/yukari` (rounds, and each card polled or interrupting), the `irq` line of `/proc/nvme` and `/proc/ahci`.

**Tests** (`tests/case_irq.py`): `irq_ioapic_legacy` (the PIT through GSI 2, the PS/2 keyboard typing into the shell, COM1; no 8259 interrupt
after the move; `sleep` works), `irq_ioapic_legacy_without_pit` (`pit=off`), `irq_poll_keeps_the_old_way` (`irq=poll`; `ioapic=off` with MSI
on; `msi=off` with the I/O APIC on), `irq_msi_nvme`, `irq_msi_xhci` (a USB keyboard types, a USB stick reads right, the mouse binds; usbd's rounds at rest), `irq_msi_e1000e`
(lease, ping, a 200 KB download; Yukari's rounds; QEMU's e1000 has no MSI), `irq_msi_ahci`, `irq_msi_virtio`; each against the same work with
`<driver>.irq=poll`; `irq_interrupts_per_cpu` (-smp 2: a column per CPU, every device interrupt on CPU 0). The kernel self test runs
`irq_selftest`. **With interrupts on** (the default; `-smp 1`, 2026-12-15, on a PC shared with nine other agents): `irq_` 9 of 9;
`usb_` and `usbstor_` 64 of 64, one flaky (`usbstor_empty_lun_slots` timed out once: that guest's "boot complete" came at 300 s of uptime
while each step's own timing in its log was normal; alone it booted in 3 s and passed); `blk_` and `net_` 60 of 60; `storage_`, `smp_`,
`power_`, `crash_`, `kshell`, `sketchbook_draw_undo` (the PS/2 mouse) 65 of 66: **`smp_lspci_capabilities` fails by design**, it expects
the e1000e's MSI to be off (`MSI: Enable-`), and the driver now turns it on (the lead: `Enable[+-]` in its regex, `tests/case_smp.py`, which
phase C's agent owns today); `audio_`, `clock_`, `hwaudit_`, `hardening_`, `utest` 46 of 49 with two flaky (`hwaudit_cmdline_encodings` and
`hwaudit_missing_cmdline_means_read_only` stalled in the firmware or the loader, before the kernel ran, and passed alone) and one failure,
`audio_fmt_device` ("880 Hz: the output has a jump in it"), which fails the same way twice on `main` (`830fa7db`, built apart) and with
`irq=poll`: not phase E's. An earlier `audio_` run while the PC was at its busiest had five failures that passed when run again, and
`audio_mod_effects` failed twice with `irq=poll` and passed twice by default on the same build (the host's load, not the interrupts).
Over the 283 boots of these runs the legacy lines moved to the I/O APIC every time (no fallback to the PIC) and the guests took
their device interrupts by MSI or MSI-X (AHCI in 268 boots, xHCI 82, virtio-blk 40, NVMe 32, e1000e 22, virtio-net 2), with no interrupt on
a vector nobody owns and no warning but the one `crash=lockorder` asks for. In QEMU the PIT's tick came through the I/O APIC for 83 % of the
ticks due (3000 of 3613) and through the PIC for 59 % (1127 of 1892) on the same busy PC: TCG loses PIT ticks either way (the uptime counts the TSC), the I/O APIC no more than the PIC.

**What to try on the Dell** (the lead; every device there has MSI, `docs/logs/dell-cpus-lspci-2026-12-08.txt`): the boot log's
`irq: the legacy lines go through the I/O APIC to CPU 0 (APIC 0): IRQ0->GSI 2 ...; ... the PIT ticks through it` (or the line saying the
tick did not come and the lines went back to the PIC), and one `interrupts by MSI-X` / `by MSI` line each for `nvme0` (01:00.0, MSI-X with 19
entries, the table in BAR0 at 0x2000), `xhci0` (00:14.0, MSI), `e1000:eth0` (00:1f.6, MSI) and, if a SATA disk is attached, `ahci0` (00:17.0,
MSI). Then `cat /proc/interrupts` twice a minute apart (the rows of the USB keyboard's typing, the disk and the network rise; `ERR` and `PIC`
stay 0), `/proc/usbstat` (`usbd_interrupts: 1`; `usbd_rounds` grows by about 10 a second at rest), `/proc/net/yukari` (`eth0 e1000e(pch)
interrupts`), the `irq` line of `/proc/nvme` (`safetynet 0`), a download (`fetch` of a large file, the checksum), the NVMe under load (two
`sha256sum` of a large file at once) and the keyboard. If anything misbehaves: `irq=poll` brings back everything as before, one driver alone
with `nvme.irq=poll`, `xhci.irq=poll`, `e1000.irq=poll`, `ahci.irq=poll`; `ioapic=off` keeps the PIC for the legacy lines. The update's
trial start falls back to the previous build by itself.

**Not done, or only approximated:** HDA stays polled (above); the legacy virtio transport stays polled; the 82574L's MSI-X is not used
(MSI is); one vector per function, all to CPU 0 (spreading them over the CPUs belongs after phase C); `pci_irq_mask` exists but no driver
masks its vector at run time (each acknowledges its device instead); a USB keypress's latency was not measured (QEMU's input path and the
serial echo add milliseconds of jitter to a difference of at most one poll period, 1 ms, half of it on average); `ping` prints whole
milliseconds, and showed no difference (1 ms either way after the first).

**The census** (`python tools/smp-census.py --files sleep_poll|busy_wait`, `main` at `830fa7db` against this branch): it counts text, and the polled
path stays as the fallback (`irq=poll`, devices without MSI), so the counts do not fall: `sleep_poll` nvme.c 2 -> 3 (the polled branch of
`wait_cqe` is written out to count its sleeps), xhci.c 10 -> 9, ahci.c 3, hda.c 6, usb.c 2, virtio_blk.c 2; `busy_wait` nvme.c 5 -> 6 and ahci.c
15 -> 16 (the short spin before the interrupt wait), e1000.c 35, hda.c 7, xhci.c 2, virtio_net.c 3, virtio_blk.c 1, irq.c 2 (the self test and the
PIT check); in all, `sleep_poll` 56 -> 56 and `busy_wait` 102 -> 106. What fell is what runs: the counters above.

### Phase B: per-CPU data through GS, Giant, the lock checker (2026-12-08, branch `agent/smp-b`)

**The rule of phase B holds:** one CPU still runs everything; the others start, check themselves and park as in phase A. What changed is the
machinery phase C needs, and it runs on CPU 0 for every system call, interrupt and switch.

* **Per-CPU records** (`kernel/include/percpu.h`, `kernel/arch/x86_64/percpu.c`): `Cpu g_percpu[16]`, one cache-line-aligned record per CPU with its
  own address at `gs:0`, the running task at `gs:8`, the SYSCALL kernel stack at `gs:16` and the user stack scratch word at `gs:24`; Giant's depth and
  the lock checker's stack of held spinlocks; the scheduler's former globals (the idle task, the reap list, `need_resched`, the tick's flags, the
  loaded FS and user GS bases; `tools/smp-census.py` counts `sched_globals` 0); the NMI and machine-check records; the CPU's GDT and TSS (`gdt.c`
  builds and loads them for every CPU: `gdt_build`, `gdt_load`, which no longer loads a selector into `gs`, since that can clear the base).
  `current` is one `mov %gs:8` (`task.h`), deliberately not volatile: a task is the same task wherever it runs.
* **GS and SWAPGS** (`entry.asm`, `syscall.asm`, `isr.asm`): `_start` points `IA32_GS_BASE` at CPU 0's record before `kmain`; an application
  processor at its own in `ap_main`. `syscall_entry` starts with `swapgs` and switches stacks through `gs:`; `isr_common` swaps when
  `IA32_GS_BASE` holds a user value (a sign test: user GS bases are below `USER_TOP`, records are in the kernel half; this also covers a fault on
  `isr_return`'s `iretq`) and `isr_return` swaps back for a frame that returns to ring 3; NMI, #DF and #MC go through `isr_paranoid`, which undoes
  exactly what it did. The program's GS base (the Windows TEB) waits in `IA32_KERNEL_GS_BASE` while the kernel runs: `task_set_gs_base` and
  `schedule()` write that MSR now (docs/WINDOWS.md). `cpu_init` clears `CR4.FSGSBASE` (with it a program could load a kernel-half GS base and fool the
  sign test) and sets `CR4.MCE`.
* **The NMI-safe trap path** (`trap.c`): an NMI only counts itself in the CPU's record (with the RIP, whether it hit ring 3 and whether its entry had to
  swap GS) and returns; a machine check records the first valid bank, clears the banks and `MCG_STATUS` and goes on when RIPV allows (a panic
  otherwise). Neither logs, locks or schedules (before phase B the NMI path logged and could reach `schedule()` on its IST stack through
  `task_on_trap_return`). The `smp-watch` thread (now on every machine) writes the lines: `[Eiki] NMI received on CPU 0 (...)`, `machine check on
  CPU 0: ...`. CPU 0's LINT1 is the NMI input where the MADT says so, as the others' (phase A).
* **The spinlock and Giant** (`kernel/include/spinlock.h`, `kernel/sched/spinlock.c`): a ticket lock always taken with interrupts off; Giant behind
  `irq_save`/`irq_restore` (`cpu.h`: depth per CPU, the ticket lock at 0 -> 1 and 1 -> 0), saved in the `Task` by `schedule()` around the switch;
  a new task gives it back in `task_first_run`; `trap_handler` takes it for every exception and device interrupt (never for NMI or #MC); the page
  fault's two interrupts-on windows (`uvm.c`) give it back for the window; the way back to ring 3 checks that nothing is held.
* **The lock checker** (always on; a report is a KWARN): ranks (`LOCK_RANK_*`, Giant outermost, the console innermost), a spinlock taken with interrupts
  on or twice, Giant taken while a spinlock is held, a spinlock held into `schedule()`, a spinlock held over 10 ms, a wait over a second (with the
  holder's CPU and place), `irq_restore` without `irq_save`, Giant or a spinlock held on the way back to ring 3; the time a report takes to write is
  not counted against the locks held meanwhile. **`/proc/lock_stat`** (the plan's `/proc/locks` is taken: it lists file locks, as on Linux, whose own
  statistics file has this name): acquisitions, contended acquisitions and the longest hold of every lock taken so far, Giant's included.
  `crash=lockorder` takes two test locks in the wrong order.
* **The clock's sequence count** (`kernel/include/seqcount.h`, `timer.c`): CPU 0's tick and the start-up are the only writers; `uptime_ns` no longer
  turns interrupts off, it reads again when a change was under way.
* **Atomic reference counts:** the 24 places of the census (`vfs.c`, `socket.c`, `epoll.c`, `ext4.c`, `ext4_core.c`, `fat32.c`, `ntfs.c`, `pmm.c`,
  `tcowdt.c`) use `__atomic` operations; the census counts `refcount` 0.
* **Panic's atomic owner** (`panic.c`): the first CPU wins a compare-and-swap; a second one writes one line to the serial port and halts. Stopping the
  others with an NMI belongs to phase C.

**Tests** (`tests/case_smp.py`, new): `smp_b_nmi_in_user_mode_with_a_teb` (-smp 4: `user/test/gsspin.c` reads its two TEB words through `gs:` millions
of times and asks the kernel for its GS base now and then while QMP sends twelve NMIs to every CPU: no wrong word, CPU 0 logs NMIs "in user mode: the
program's GS base was swapped out and back in", the parked CPUs count theirs, no warning), `smp_b_nmi_while_the_kernel_works` (300 MB through a pipe
while NMIs arrive), `smp_b_machine_check_on_cpu0` (HMP `mce` on CPU 0: recorded, logged, the machine goes on; without CR4.MCE QEMU resets it),
`smp_b_crash_lockorder`, `smp_b_giant_and_locks` (`/proc/lock_stat`: thousands of Giant acquisitions, none contended; no warning after a boot and a
few programs), `smp_b_selftest` (the spinlock part: tickets with the 16-bit wrap, the rank rule, Giant nested and a task that sleeps at depth 2
coming back at depth 2 while the others run at theirs, the sequence count). All of phase A's `smp_` tests and the eleven `windows_` tests (above all
`windows_gs_base_per_thread`, TLS through `gs:[0x58]`, SEH) pass unchanged. The branch was merged with `main` three times on 2026-12-08
(mkfs.ext4; wayland-w0 and browser-fixes; linux-privileges, ext4-lazy and wayland-w1) and tested on each:
* first merge: at `-smp 1` the targeted set (`selftest`, `utest`, `windows_`, `smp_`, `threads_`, `clock_`, five hardening tests: 41 of 41) and
  `kshell_serial`, `shell`, `crash_`, `cow_` (19 of 19); at `-smp 4` (`TOUHOU_SMP=4`) `selftest`, `utest`, `shell`, `windows_`, `threads_`, `crash_`,
  `cow_`, all 58 `linux_` (Python, gcc, glibc's threads and signals), `power_`, `clock_`, `smp_`: 120 of 120;
* second merge: the targeted set (41, one flaky: in the scheduler self test the sleeper woke 6 times instead of the 15 it needs in 400 ms under
  this PC's load; it passed alone) and `wayland_`, `linux_net`, `hardening2_`, `hardening3_`, `jobctl_`, `libc_`, `net_`, `pagecache_`, `power_`
  (103: two flaky that passed alone, and `net_sntp_host`, which failed before it booted anything: its responder on the host could not bind its UDP
  port, WinError 10013);
* third merge (the branch's last state): at `-smp 1` the targeted set with `crash_` (50 of 50); at `-smp 4` `selftest`, `utest`, `shell`,
  `windows_`, `threads_`, `linux_privileges`, `wayland_`, `cow_` (41 of 41).

Not run: `ext4_` and `ntfs_` (their images need WSL, which other agents' ext4 work held all afternoon), the desktop, USB, storage, audio, update and
install groups.

**The one-CPU cost** (`user/test/sigbench.c` and two shell loops under QEMU's `-icount shift=0,sleep=off`, where a nanosecond is a guest instruction
and every run repeats to the digit; `main` at `17044b52` against this branch, the same command line):

| operation | main | phase B | first try | |
|---|---:|---:|---:|---|
| `getpid` (the system call floor) | 156 ns | 169 ns | 180 ns | SWAPGS twice, the stack through `gs:`, the inline user-return check |
| `kill` + handler + `sigreturn` | 1 333 | 1 600 | 1 831 | the delivery path takes and gives back Giant several times |
| `tgkill` | 1 479 | 1 762 | 1 951 | |
| `sigaction` | 300 | 313 | 324 | |
| `sigprocmask` (two calls) | 185 | 198 | 209 | |
| 80 MB through a pipe (`dd` into `wc -c`) | 5.55 s | 5.58 s | | +0.5 % |

The "first try" column is the branch before Giant's path was trimmed: it ran the general checker on Giant (two TSC reads per hold, the rank loop, a
locked exchange to register it) and asked the GS MSR on every interrupt; now Giant is a locked xadd plus a few stores (hold times only with
`lockstat`), and only an exception from kernel mode asks the MSR. What is left in a signal's delivery is the price of Giant's several takes and
releases (about 35 instructions each, uncontended); phase D makes that path take one finer lock instead. The suite's wall-clock time says nothing
at this scale: the 27 tests both runs share at `-smp 4` took 387 s on phase A's tree this morning and 271 s on phase B's this afternoon, the
difference being the load other agents put on this PC.

**The census after phase B** (`python tools/smp-census.py`, the merged tree): `sched_globals` 0 (32 before), `refcount` 0 (24), `cpu_tables` 14,
only in the per-CPU set-up (CPU 0's boot and IST stacks, `tss_set_rsp0` on the CPU's own record; 36 before), `current` 270 (282: `g_current` is gone),
`atomics` 87 (34), `stated` 26; `cli_sti` 25, each reviewed: the trampoline's and the start's, the park, the syscall return and `enter_user`, the
spinlock's own, the halts of power off and panic, `task_exit` before its `schedule()`, the page fault's windows (Giant given back), `kmain`'s first `sti`.

### Phase A on the Dell (2026-12-08, the lead; `docs/logs/dell-cpus-lspci-2026-12-08.txt`)

Pushed on trial (`984826c1`) and confirmed: the MADT's 4 enabled processors; CPUs 1-3 are APIC 2, 4 and 6 as the plan expected, each arrived 1.21 to
1.34 ms after its start-up IPI (each needed the second SIPI: nothing ran 200 us after the first) and parked after about 3.3 ms; all three in 107 ms;
TSC offset 0 with a window of about +-230 counts; MTRRs the same as CPU 0's; the restart that installed the build went through with parked processors.
The on-device check: 96 of 96. **Phase E's question is answered** (`lspci -vv`): every device it cares about has MSI: xHCI 8086:a2af (up to 8
vectors, 64-bit), NVMe 14a4:2200 (MSI, maskable, and MSI-X with 19 vectors), AHCI 8086:a282 (32-bit), HDA 8086:a2f0, the I219 8086:15e3 (64-bit).

### Phase A: the others start, check themselves and park (2026-12-08, branch `agent/smp-a`)

**What exists.** Every program still runs on CPU 0; the others are started late in the boot, set themselves up like CPU 0, compare their TSC with it
and halt with interrupts off for the rest of the boot. Files: `kernel/arch/x86_64/smp.c` (the start, the processor's own set-up, its traps, the
watcher, `/proc/cpus`, the self test), `trampoline.asm` (real mode to long mode), `smp_traps.asm` (a parked processor's IDT stubs and two guarded MSR
accesses), `kernel/include/smp.h`; the MADT part of `acpi.c`, the IPIs and an application processor's own APIC in `lapic.c`; the call in `kmain`.

* **The list.** `acpi.c` keeps every MADT processor entry (types 0 and 9: APIC id, UID, flags) and the local APIC NMI entries (types 4 and 10).
  CPU 0 is the boot processor (its own APIC id), the others are the *enabled* entries in table order, each APIC id once, at most 16
  (`SMP_MAX_CPUS`). `acpi_cpu_count()` now counts enabled entries once each, as `acpi.h` always said (it counted online-capable hot-plug slots and
  a processor listed as both type 0 and type 9 twice). `maxcpus=N` starts N-1; `smp=off` (also `nosmp`, `maxcpus=1`) starts none and keeps the old
  log line word for word ("... sent to wait-for-SIPI (only the boot processor is used; the spare puppets stay in their box)"). `smp.phantom=ID`
  (a test word) adds a processor nobody answers for.
* **The start** (`smp_start()`, just before `process_init`, after `fb_tune`): the trampoline is copied to the highest free page below 0x9F000 (the
  firmware's map says "free"; the page allocator never hands out the first MiB; QEMU: 0x9e000, start-up vector 0x9e); a temporary PML4 below 4 GiB
  (three pages, kept) maps the first 2 MiB 1:1 and shares the kernel's half. Per processor: INIT, 10 ms (`udelay`, interrupts on), a start-up IPI,
  a second one only when the trampoline's first instruction has not marked the page after 200 us, at most 100 ms to reach `ap_main`, 500 ms for its
  set-up, the TSC check, the park. CPU 0 has interrupts off from the start-up IPI to the park. A processor that does not get there is logged (which
  step it missed), gets another INIT (so it cannot wake inside a page that is reused) and is left out; the boot goes on.
* **On the processor** (`ap_main`): its own GDT (gdt.c's layout) and TSS with three IST stacks (#DF, NMI, #MC as in idt.c) carved from one kernel
  stack, an IDT of its own (every vector to `ap_trap`: the kernel's `trap_handler` works on CPU 0's current task and would run the scheduler), CPU 0's
  CR0 (an INIT leaves CD and NW set), CPU 0's CR4 bits of a known set (PAE, PGE, OSFXSR, OSXMMEXCPT, SMEP, SMAP, OSXSAVE with XCR0, FSGSBASE, UMIP,
  DE, PSE, PCE; any other bit of CPU 0's is reported, not copied) **plus CR4.MCE**, the FPU's reset state, the PAT and the MTRRs (variable, fixed and
  the default type) with the SDM 11.11.7.2 sequence when anything differs, `syscall_init()` (process.c's own function: the BSP calls it only in
  `process_init`, after the start, so copying CPU 0's MSRs would copy the firmware's), FS and GS bases 0, `IA32_TSC_ADJUST` set to CPU 0's (guarded),
  machine-check banks that hold an old error logged and cleared, the local APIC (`lapic_ap_setup`: enabled in CPU 0's mode, every LVT masked, LINT0
  too, LINT1 the NMI input when the MADT says so, timer masked); then the TSC check and `cli; hlt` in a loop.
* **The TSC check:** CPU 0 and the processor take turns, 10 000 rounds each way, each turn reading the other's last published TSC and its own
  (`lfence; rdtsc; lfence`). `TSC_OFFSET` is 0 when no reading ever went backwards, else the largest step back (counts behind CPU 0; negative: ahead);
  `TSC_WINDOW` is where the true offset must lie (minus the smallest step CPU 0 saw .. plus the smallest step the processor saw).
* **Parked:** an NMI is counted (`/proc/cpus`), logged by the `smp-watch` kernel thread (every 500 ms: a parked processor never prints, the console
  has no lock across processors yet) and the processor halts again; a machine check keeps its bank, status and address for the log, clears the banks
  and `MCG_STATUS` (so a second one is not a shutdown) and parks again, or halts on the spot when RIPV says it cannot go on; an exception (a bug here)
  stops it with its vector and address in the log. Power off and restart need nothing from them: S5 and every reset way take all processors.
* **`/proc/cpus`**, one row per processor (`CPU APIC STATE ARRIVED TSC_OFFSET TSC_WINDOW TSC_ADJUST MTRR NMI MCE`: states running, parked, missing,
  stopped, off; MTRR `same`, `copied(N)` with the number of registers that differed, `DIFFERENT(N)` if they still differ after the copy), then the
  summary lines. `/proc/acpi` ("processors: 4 (the boot processor runs the kernel, 3 parked: /proc/cpus)") and `/proc/hwinfo`
  (`interrupts.processors`, `acpi.madt.lapics` with enabled processors only) say the same. The boot log has one line per processor:
  `[Alice] smp: CPU 1 (APIC 1) arrived 0.77 ms after its start-up IPI ... and parked after 17.94 ms: TSC 0 counts behind CPU 0 (10000 rounds, window
  -607..+439), MTRRs copied(7), PAT set`.
* **The PCI capability listing for phase E:** `/proc/pcicaps` lists every capability of each function's standard list on lines of their own,
  `lspci -v` prints them in `lspci`'s words (`Capabilities: [d0] MSI: Enable- Count=1/1 Maskable- 64bit+`, `MSI-X: Enable- Count=5 Masked-`,
  `Express (v1) Root Complex Integrated Endpoint, MSI 00`, `Power Management version 2`, SATA, subsystem, vendor-specific, advanced features) and
  `lspci -vv` the details (the MSI address, data, mask and pending bits; the MSI-X table's and PBA's BAR and offset; DevCap and the link; the power
  states). Only the first 256 bytes are reachable through 0xCF8/0xCFC: the PCIe extended capabilities (AER, ...) need ECAM.
* **The harness:** `Qemu(smp=N)` in `tools/qemu.py` (default `TOUHOU_SMP`, else 1 as before; `--smp` for `run` and `boot`).

**Measured in QEMU** (11.1, TCG, `-cpu max`, this PC shared with other agents): `-smp 2`: the processor arrived 0.77 ms after its start-up IPI and
was parked after 18 ms, 36 ms in all. `-smp 4`: arrivals 0.18 to 1.14 ms, parked after 10 to 29 ms (most of it the 10 000 TSC rounds), 108 to 126
ms for all three (30 of them the INIT waits). TSC offset 0 every time, windows about -960..+720 counts. Under TCG the trampoline often had not run
200 us after the first start-up IPI (the virtual processor's thread wakes late), so the second one went out; harmless (a start-up IPI to a processor
that left wait-for-SIPI is ignored). In QEMU the others' MTRRs differ from CPU 0's in 7 registers when they start (unverified whether QEMU's INIT or
the firmware leaves them so; an INIT on real hardware keeps them), so every start in QEMU runs the copy; `-cpu max` offers no `TSC_ADJUST`.
With `TOUHOU_CPU=Skylake-Client-noTSX-IBRS` (GenuineIntel, family 6 model 94, the model closest to the Dell) the same: arrivals 0.25 to 0.93 ms,
parked after 12 to 22 ms, 105 ms for all, TSC offset 0, MTRRs copied(7), and no `TSC_ADJUST` under TCG either. QEMU's MADT: four type-0 entries
(APIC ids 0-3, enabled), one local APIC NMI entry (all processors, LINT1), one I/O APIC.

**What to expect on the Dell** (to try after the merge: `cat /proc/cpus`, `dmesg | grep smp:`, `lspci -vv`): the MADT lists four enabled
processors (log of 2026-12-01); the plan expects APIC ids 0, 2, 4, 6 (Intel leaves room for a second thread per core); TSC offsets 0 (invariant TSC,
`TSC_ADJUST` 0 on each, both to be confirmed); MTRRs `same` unless `fb_tune` added a write-combining range there (then `copied(2)`); arrivals well
under a millisecond; the whole start about 35 ms (three INIT waits of 10 ms). Then `lspci -vv` answers phase E's MSI question for the NVMe, xHCI, AHCI,
HDA and I219 functions. If the start hangs the machine, `smp=off` (or `maxcpus=1`) on the command line, and the update's trial start falls back by
itself. Worth one careful try later, only with the owner's yes: `reboot acpi` (the SMI reset register froze the Dell with the others in
wait-for-SIPI; parked in `hlt` they can answer an SMI).

**Tests** (`tests/case_smp.py`, all pass): `smp_cores_start_and_park` (-smp 4), `smp_two_processors`, `smp_one_processor_says_so` (-smp 1),
`smp_off_keeps_the_old_way` (also `nosmp`), `smp_maxcpus_two`, `smp_missing_processor_is_left_out` (`smp.phantom=9`: left out after 100 ms),
`smp_nmi_on_parked_processors` (QMP `inject-nmi`, twice), `smp_machine_check_on_parked_processor` (HMP `mce`, twice: without CR4.MCE QEMU resets the
machine), `smp_selftest` (-smp 4: the list over made-up MADTs, the TSC verdict, the trampoline's layout, the real start, an NMI through the ICR to each
parked processor, a processor nobody answers for), `smp_power_off_with_parked_processors`, `smp_restart_starts_them_again` (QEMU allowed to reset:
the next boot starts and parks them again), `smp_lspci_capabilities` (e1000e and HDA). With parked processors the other groups were run as
`TOUHOU_SMP=4 python tests/run_all.py smp_,selftest,utest,clock_,threads_,power_`: 27 tests, 0 failed, none flaky (2026-12-08; the `selftest` there
includes the SMP part's real start, so it runs with three parked processors too).

**What phase A showed for phase B:**
* `trap_handler` cannot be every processor's entry as it is: it ends in `task_on_trap_return` for every vector, the NMI included, and the NMI path
  logs through the console. Phase B's NMI path must not touch the scheduler or take the console lock (the plan's sign test for GS is not enough).
* The SYSCALL MSRs are set in `process_init`, after the start: phase B's per-CPU set-up should call the set-up functions on each processor (as
  `ap_main` calls `syscall_init`), not copy CPU 0's registers at an arbitrary moment.
* CPU 0's own CR4.MCE is whatever the firmware left (`cpu_init` does not set it), so a machine check on CPU 0 can still reset the machine; phase B
  should set it there too and give CPU 0 the same machine-check record as the others.
* QMP `inject-nmi` reaches a processor only through its LINT1 when its APIC is enabled (QEMU delivers it as LINT1): the plan's NMI test with a TEB in
  GS needs LINT1 programmed on every processor (done here for the others; CPU 0 keeps the firmware's).
* In QEMU the others start with MTRRs that differ from CPU 0's, so QEMU always exercises the copy; a `same` there would mean the copy was skipped.
* The per-processor record (`Cpu` in smp.c: its GDT, TSS, stacks, APIC id, counters) is the start of phase B's `Cpu`; `ap_self()` finds it by the
  CPUID APIC id, which GS replaces.

**The census after phase A** (`python tools/smp-census.py`; `main` at `04109d81`, the tree phase A started from, against `agent/smp-a`; 229 files,
70 592 lines of `kernel/`). The categories that moved, all from the new files:

| category | main | phase A | why |
|---|---:|---:|---|
| `stated` | 30 in 20 files | 26 in 18 | the lines of `lapic.c`, `acpi.c` and `hwinfo.c` that said only the boot processor is used are gone, but for the `smp=off` log line, kept word for word on purpose |
| `cpu_setup` | 16 in 3 | 27 in 5 | the application processor's set-up in smp.c (CR0, CR4, PAT, MTRRs, lgdt/lidt/ltr, FPU): the per-CPU set-up the plan wants there |
| `msr_this_cpu` | 28 in 6 | 42 in 7 | smp.c's MSRs (MTRRs, TSC_ADJUST, machine-check banks), the APIC base in lapic.c |
| `atomics` | 16 in 6 | 34 in 7 | the start's stages, the TSC turns and the parked processors' counters |
| `globals`, `volatile` | 401, 219 | 421, 236 | smp.c's records and the TSC turn words |
| `irq_save`, `cli_sti` | 345, 16 | 347, 19 | the IPI send and the start window; `cli; hlt` of the park and the trampoline |
| `busy_wait`, `tlb_local`, `kthreads`, `cpu_count` | 93, 16, 24, 15 | 100, 18, 25, 19 | the start's bounded waits, the MTRR sequence's flushes, `smp-watch`, the processor counts in the new messages |

Unchanged, as phase A leaves them to B: `sched_globals` 32, `cpu_tables` 36 (gdt.c's one GDT and TSS: the others' are smp.c's own), `current` 282,
`refcount` 24, `pte_change` 25.

## Appendix: the interrupts-off sections that sleep or touch hardware (2026-12-01, `--sections`)

The 41 that sleep inside (phase D turns each into `wq_block_locked` under the object's own lock; until then Giant keeps them right), by file under
`kernel/`, line ranges of the section:
`drivers/audio/audio.c` 295-297, 362-368; `drivers/inputdev.c` 47-53; `drivers/pty.c` 82-95, 171-180; `drivers/tty.c` 194-221; `fs/epoll.c` 239-248;
`fs/eventfd.c` 26-38, 49-59; `fs/pipe.c` 55-69, 77-96, 191-236; `fs/pollq.c` 112-121; `fs/socket.c` 449-490, 542-567, 610-641, 659-690, 722-742, 761-792,
1362-1375; `fs/timerfd.c` 72-81, 88-102; `include/task.h` 124-126 (`wait_event`); `linux/epoll.c` 395-401; `linux/signal.c` 96-107; `linux/timers.c`
166-184; `net/net.c` 88-95, 988-991; `sched/task.c` 380-384, 476-479, 500-503, 507-518; `sys/futex.c` 95-101, 131-146; `sys/process.c` 820-829;
`sys/signal.c` 345-351, 601-620; `sys/syscalls.c` 231-239, 247-256; `sys/thread.c` 83-94, 111-132.

The 7 that touch hardware with interrupts off: `drivers/pci.c` 18-21, 26-29, 123-129 (the configuration ports); `printk.c` 43-46, 50-54, 114-123 (the
serial port and the framebuffer console); `lib/random.c` 94-101 (`udelay` while gathering entropy).
