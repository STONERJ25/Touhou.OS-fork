/*
 * Per-CPU data (SMP phase B, docs/SMP.md "Per-CPU data and the GS base").
 *
 * Every processor has a Cpu record. While kernel code runs, IA32_GS_BASE holds the address of the processor's own record, so `gs:0` is its
 * address and `gs:8` the running task; the user's GS base (the Windows layer's TEB, SYS_gsbase) waits in IA32_KERNEL_GS_BASE and SWAPGS exchanges
 * the two on every way in from ring 3 and every way out to it (syscall.asm, isr.asm). NMI, #DF and #MC can arrive anywhere, even between SYSCALL
 * and its SWAPGS: they look at IA32_GS_BASE and swap only when it holds a user value, which is a sign test here (a user GS base is always below
 * USER_TOP: SYS_gsbase refuses more and CR4.FSGSBASE stays off, so a program cannot write one; every Cpu lives in the kernel half).
 *
 * The record is touched with interrupts off, or in one gs-relative instruction: a task may move to another processor wherever interrupts are on
 * (from phase C on; in phase B one processor runs everything and the others are parked).
 */
#ifndef K_PERCPU_H
#define K_PERCPU_H

#include "types.h"

#define SMP_MAX_CPUS 16

/* The offsets the assembly uses (isr.asm, syscall.asm, entry.asm): keep them in step with the struct (checked by _Static_assert in percpu.c). */
#define CPU_SELF        0x00
#define CPU_CURRENT     0x08
#define CPU_KSTACK      0x10
#define CPU_USER_RSP    0x18

typedef struct PACKED {
    u32 reserved0;
    u64 rsp[3];
    u64 reserved1;
    u64 ist[7];
    u64 reserved2;
    u16 reserved3;
    u16 iopb;
} Tss;

struct Task;
struct Spinlock;

#define LOCKCHECK_DEPTH 8

typedef struct Cpu {
    struct Cpu *self;                   /* 0x00: this_cpu() */
    struct Task *cur_task;               /* 0x08: the task running here (the `current` macro) */
    u64 kstack_top;                     /* 0x10: the running task's kernel stack top, where SYSCALL switches to (tss_set_rsp0 sets both) */
    u64 user_rsp;                       /* 0x18: the user stack pointer while syscall_entry changes stacks */
    u32 index;                          /* CPU number: 0 is the boot processor */
    u32 apic_id;
    u32 giant_depth;                    /* how deep this processor holds Giant (the running task's depth: schedule() swaps it with the task's) */
    u32 online;                         /* the record is set up (CPU 0 from the start, the others when they arrive) */

    /* The scheduler's per-CPU state (kernel/sched/task.c). */
    struct Task *idle;                  /* runs when nothing else can */
    struct Task *reap;                  /* dead detached tasks whose stack this processor frees once it has left it */
    volatile bool need_resched;
    volatile bool tick_pending;         /* sched_tick ran in this interrupt: task_on_trap_return still has to say whether it interrupted user mode */
    u32 tick_charge;                    /* and how many ticks of CPU time that tick charged */
    u64 fs_loaded;                      /* what IA32_FS_BASE holds */
    u64 user_gs_loaded;                 /* what IA32_KERNEL_GS_BASE holds while the kernel runs: the user GS base the next return to ring 3 brings back */

    /* NMI and machine-check records (trap.c): written by the handlers, which may not log or schedule; the watcher thread logs them. */
    volatile u32 nmis, nmis_logged;
    u64 nmi_rip;
    u8  nmi_user;                       /* the last one interrupted ring 3 */
    u8  nmi_gs_swapped;                 /* and its entry had to SWAPGS (a user value was in IA32_GS_BASE) */
    volatile u32 mces, mces_logged;
    u64 mce_status, mce_addr, mce_mcg, mce_rip;
    u32 mce_bank;

    /* Giant and the lock checker (kernel/sched/spinlock.c): the spinlocks this processor holds, innermost last. */
    u64 giant_since;                    /* TSC when this CPU took Giant (depth 0 -> 1) */
    void *giant_caller;                 /* and where */
    struct Spinlock *held[LOCKCHECK_DEPTH];
    u32 nheld;
    u32 lockcheck_busy;                 /* a report is being written: the checker keeps quiet about the locks that takes */

    /* SMP phase C (docs/SMP.md "The scheduler", "TLB shootdowns", "The panic"): */
    volatile u32 scheduling;            /* this CPU takes tasks from the run queue (CPU 0 always; the others with smp=run) */
    struct Task *switch_prev;           /* the task this CPU is switching away from: the one that comes out on the other side clears its on_cpu */
    u64 tick_last_ns, tick_carry_ns;    /* the CPU time its tick charges (CPU 0 keeps timer.c's; the others these) */
    volatile u64 last_rip;              /* where its last tick found it (named when it does not answer a shootdown) */
    volatile u64 loaded_pml4;           /* the PML4 in its CR3 (a shootdown goes to every CPU that has the address space loaded) */
    volatile u64 tlb_pml4, tlb_start, tlb_end;      /* the shootdown mailbox: the request (tlb_end 0: the whole address space) */
    volatile u32 tlb_req, tlb_ack;      /* request number written by the initiator, the same number written back once done */
    u64 tlb_served;                     /* requests served (/proc/cpus) */
    volatile u32 stop_req, stopped;     /* the stop NMI: asked, and done (the CPU halts with interrupts off) */
    volatile u64 stop_rip;              /* where the stop found it */
    u64 ticks;                          /* its own ticks (CPU 0's are timer.c's g_ticks) */

    /* Its GDT (gdt.c's layout) and TSS. */
    u64 gdt[7];
    Tss tss;
} ALIGNED(64) Cpu;

extern Cpu g_percpu[SMP_MAX_CPUS];

static inline Cpu *this_cpu(void) {
    Cpu *c;
    __asm__ volatile ("movq %%gs:0, %0" : "=r"(c));
    return c;
}

/* The running task. Not volatile on purpose: a task stays the same task wherever it runs, so the compiler may keep it in a register across a
 * schedule(); only the scheduler, which changes it, reads this_cpu()->cur_task itself. */
static inline struct Task *cpu_current(void) {
    struct Task *t;
    __asm__ ("movq %%gs:8, %0" : "=r"(t));
    return t;
}

void percpu_bsp_init(void);             /* CPU 0's record: GS base (entry.asm set it already), index, APIC id later */
void percpu_ap_enter(Cpu *c);           /* on an application processor: its GS base and KERNEL_GS_BASE */
void gdt_build(Cpu *c, u64 ist_df, u64 ist_nmi, u64 ist_mc);    /* (gdt.c) its GDT and TSS, with the tops of its #DF, NMI and #MC stacks */
void gdt_load(Cpu *c);                  /* (gdt.c) lgdt, the segment registers but gs, ltr: on the CPU that owns the record */

#endif
