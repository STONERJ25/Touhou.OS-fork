/* Exception handling, fault diagnostics and the common interrupt entry. */
#include "arch.h"
#include "kernel.h"
#include "cpu.h"
#include "irq.h"
#include "task.h"
#include "fbcon.h"
#include "panicrec.h"
#include "cpuinfo.h"
#include "process.h"                                                    /* USER_TOP */
#include "spinlock.h"
#include "smp.h"

static const char *const exc_name[32] = {
    "Divide Error (#DE)", "Debug (#DB)", "Non-Maskable Interrupt", "Breakpoint (#BP)",
    "Overflow (#OF)", "Bound Range Exceeded (#BR)", "Invalid Opcode (#UD)", "Device Not Available (#NM)",
    "Double Fault (#DF)", "Coprocessor Segment Overrun", "Invalid TSS (#TS)", "Segment Not Present (#NP)",
    "Stack-Segment Fault (#SS)", "General Protection Fault (#GP)", "Page Fault (#PF)", "Reserved",
    "x87 Floating-Point (#MF)", "Alignment Check (#AC)", "Machine Check (#MC)", "SIMD Floating-Point (#XM)",
    "Virtualization (#VE)", "Control Protection (#CP)", "Reserved", "Reserved",
    "Reserved", "Reserved", "Reserved", "Reserved", "Hypervisor Injection", "VMM Communication", "Security (#SX)", "Reserved",
};

/* Hooks installed by later subsystems (processes, demand paging). Return true if the fault was handled. */
bool (*g_user_fault_hook)(TrapFrame *tf, u64 cr2);
bool (*g_pagefault_hook)(TrapFrame *tf, u64 cr2);

extern char __kprobe_start[], __kprobe_end[], __kprobe_fault[];

void dump_trapframe(const TrapFrame *tf) {
    u64 off = 0;
    const char *sym = ksym_lookup(tf->rip, &off);
    printk("rip=%016lx", tf->rip);
    if (sym) printk(" <%s+%#lx>", sym, off);
    printk("  cs=%04lx ss=%04lx rflags=%016lx\n", tf->cs, tf->ss, tf->rflags);
    printk("rax=%016lx rbx=%016lx rcx=%016lx rdx=%016lx\n", tf->rax, tf->rbx, tf->rcx, tf->rdx);
    printk("rsi=%016lx rdi=%016lx rbp=%016lx rsp=%016lx\n", tf->rsi, tf->rdi, tf->rbp, tf->rsp);
    printk("r8 =%016lx r9 =%016lx r10=%016lx r11=%016lx\n", tf->r8, tf->r9, tf->r10, tf->r11);
    printk("r12=%016lx r13=%016lx r14=%016lx r15=%016lx\n", tf->r12, tf->r13, tf->r14, tf->r15);
    printk("cr2=%016lx cr3=%016lx vec=%lu err=%#lx\n", read_cr2(), read_cr3(), tf->vector, tf->error);
}

/* The record, the netconsole and the restart that follow are panic_end()'s (kernel/panic.c). */
NORETURN void panic_frame(const TrapFrame *tf, const char *fmt, ...) {
    int depth = panic_begin();
    va_list ap;
    va_start(ap, fmt);
    if (depth == 1) {
        printk("\n\x1b[1;31m*** INCIDENT: KERNEL PANIC ***\x1b[0m\n");
        vprintk(fmt, ap);
        printk("\n");
        printk("\x1b[90m%s\x1b[0m\n", incident_quip(tf->vector, read_cr2(), tf->error));
        task_print_current();
        dump_trapframe(tf);
        dump_backtrace(tf->rip, tf->rbp);
    } else if (depth == 2) {
        printk("\n*** a second incident while the first was being handled: ");
        vprintk(fmt, ap);
        printk("\n");
        dump_trapframe(tf);
    }
    va_end(ap);
    panic_end();
}

static void describe_page_fault(const TrapFrame *tf, u64 cr2, char *buf, size_t n) {
    u64 e = tf->error;
    snprintf(buf, n, "%s %s of %#lx by %s%s%s", (e & 1) ? "protection violation on" : "not-present page on",
             (e & 16) ? "instruction fetch" : (e & 2) ? "write" : "read", cr2, (e & 4) ? "user" : "kernel",
             (e & 8) ? ", reserved bit set" : "", cr2 < 4096 ? " (null pointer?)" : "");
}

static void handle_exception(TrapFrame *tf) {
    u64 v = tf->vector;
    bool from_user = (tf->cs & 3) == 3;

    if (v == 14 && !from_user && tf->rip >= (u64)__kprobe_start && tf->rip < (u64)__kprobe_end) {      /* a probe of memory that may not exist */
        tf->rip = (u64)__kprobe_fault;
        return;
    }
    if (v == 14) {
        u64 cr2 = read_cr2();
        /* SMEP and SMAP (docs/HARDENING.md): a protection fault taken in kernel mode on a user address is the kernel doing what it must never do. The copy routines of
         * uaccess.asm open the window (EFLAGS.AC = 1) for their one string instruction, so a present user page that faults with AC clear was reached around them, and a
         * fetch from a user page is a jump through a pointer a program could have planted. Both are named here, before the fault is offered to demand paging. A page that is
         * not present is left to the old path: a garbage or null pointer is still a "BOUNDARY VIOLATION: not-present page" (and a valid but untouched user page is mapped,
         * which makes the retry a present-page fault that lands here). */
        if (!from_user && cr2 < USER_TOP && (tf->error & 16) && (tf->error & 1) && g_cpu.smep_on)
            panic_frame(tf, "SMEP VIOLATION: the kernel tried to execute the user address %#lx (rip %#lx)", cr2, tf->rip);
        if (!from_user && cr2 < USER_TOP && (tf->error & 1) && !(tf->error & 16) && !(tf->rflags & RFLAGS_AC) && g_cpu.smap_on)
            panic_frame(tf, "SMAP VIOLATION: the kernel %s the user address %#lx outside the copy window (EFLAGS.AC clear)", (tf->error & 2) ? "wrote" : "read", cr2);
        if (g_pagefault_hook && g_pagefault_hook(tf, cr2)) return;
        if (from_user && g_user_fault_hook && g_user_fault_hook(tf, cr2)) return;
        char why[160];
        describe_page_fault(tf, cr2, why, sizeof why);
        panic_frame(tf, "BOUNDARY VIOLATION: %s", why);
    }
    if (from_user && g_user_fault_hook && g_user_fault_hook(tf, 0)) return;
    panic_frame(tf, "EXCEPTION %lu: %s%s", v, exc_name[v], from_user ? " in user mode" : " in kernel mode");
}

/*
 * NMI and machine check (SMP phase B, docs/SMP.md): they can arrive anywhere, inside any interrupts-off section, while this CPU writes the
 * console or holds a lock, and on the IST stack of isr_paranoid, where a task switch would be fatal. So their handlers only write the CPU's
 * own record (kernel/include/percpu.h) and return: no log line, no lock, no schedule(). The log lines are the watcher's (smp.c, every 500 ms,
 * for every CPU). isr_paranoid leaves in the frame's error word whether the entry had to SWAPGS (a user GS base was loaded).
 */
static void nmi_record(TrapFrame *tf) {
    Cpu *c = this_cpu();
    if (unlikely(c->stop_req)) smp_stop_here(tf->rip);                  /* the stop request of a panic or a power path (ipi.c): halt here for good */
    c->nmi_rip = tf->rip;
    c->nmi_user = (tf->cs & 3) == 3;
    c->nmi_gs_swapped = tf->error != 0;
    __atomic_add_fetch(&c->nmis, 1, __ATOMIC_RELEASE);
}

#define MSR_MCG_CAP     0x179
#define MSR_MCG_STATUS  0x17A
#define MSR_MC0_STATUS  0x401

/* A machine check (Intel SDM vol. 3B 15.10): the first valid bank kept for the log, every valid one cleared, then MCG_STATUS (with MCIP still set a
 * second machine check would shut the processor down, which on a PC resets the machine). It goes on where it was when RIPV says it can, and is a
 * panic otherwise (the CPU cannot resume the interrupted instruction). cpu_init turns CR4.MCE on, so this runs instead of a shutdown. */
static void mce_record(TrapFrame *tf) {
    Cpu *c = this_cpu();
    u64 mcg = 0;
    if (g_cpu.feat_edx & (1U << 14)) {                                  /* CPUID.1:EDX.MCA: the banks exist */
        u64 cap = rdmsr(MSR_MCG_CAP);
        mcg = rdmsr(MSR_MCG_STATUS);
        bool first = true;
        for (u32 b = 0; b < (cap & 0xFF) && b < 32; b++) {
            u64 st = rdmsr(MSR_MC0_STATUS + 4 * b);
            if (!(st & (1UL << 63))) continue;                          /* VAL */
            if (first) {
                c->mce_bank = b;
                c->mce_status = st;
                c->mce_addr = (st & (1UL << 58)) ? rdmsr(MSR_MC0_STATUS + 4 * b + 1) : 0;     /* ADDRV: MCi_ADDR */
                first = false;
            }
            wrmsr(MSR_MC0_STATUS + 4 * b, 0);
        }
        wrmsr(MSR_MCG_STATUS, 0);
    }
    c->mce_mcg = mcg;
    c->mce_rip = tf->rip;
    __atomic_add_fetch(&c->mces, 1, __ATOMIC_RELEASE);
    if (!(mcg & 1)) panic_frame(tf, "MACHINE CHECK: bank %u status %#lx address %#lx, MCG_STATUS %#lx: the interrupted instruction cannot go on", c->mce_bank,
                                (unsigned long)c->mce_status, (unsigned long)c->mce_addr, (unsigned long)mcg);
}

void trap_handler(TrapFrame *tf) {
    u64 v = tf->vector;
    if (v == 2) { nmi_record(tf); return; }                             /* (no task_on_trap_return below: see nmi_record) */
    if (v == 18) { mce_record(tf); return; }
    if (v >= IPI_RESCHEDULE && v <= IPI_CALL) { smp_ipi(v); return; }  /* SMP phase C: answered without Giant (the processor asking may hold it: ipi.c) */
    u64 giant = irq_save();                                             /* Giant: every way into the kernel with interrupts off takes it (docs/SMP.md); they stay off */
    Cpu *cpu = this_cpu();
    cpu->last_rip = tf->rip;
    if (g_smap_enabled && unlikely(read_rflags() & RFLAGS_AC)) {        /* isr.asm cleared it: a handler that runs with AC set has SMAP switched off (tests/case_hardening2.py sets AC in user mode and waits for ticks) */
        static bool said;
        if (!said) { said = true; KWARN("EFLAGS.AC is set inside the handler of vector %lu (rip %#lx)", v, tf->rip); }
    }
    if (v < 32) {
        handle_exception(tf);
    } else if (v < 48) {
        irq_dispatch((int)v - 32, tf);
    } else if (v == LAPIC_TIMER_VECTOR) {
        if (cpu->index) sched_ap_tick(tf);              /* an application processor's own tick (SMP phase C): its task, its slice; the global work stays on CPU 0 */
        else lapic_timer_irq();                         /* the tick, when the PIT could not provide one */
    } else if (v >= IRQ_DEV_FIRST && v <= IRQ_DEV_LAST) {
        irq_vector_dispatch((u32)v, tf);                /* the legacy lines on the I/O APIC, MSI and MSI-X (irq.c; SMP phase E) */
    } else if (v == 0xFF) {
        /* local APIC spurious vector: by definition no end-of-interrupt */
    } else {
        /* Something the firmware left armed (APIC local source, an IOAPIC line). It is in service until acknowledged, and an
         * unacknowledged vector at 48 or above would hold back the PIC's timer and keyboard (vectors 32..47) for good. */
        static u32 stray;
        if (stray++ < 5) klog("Eiki", "unexpected interrupt vector %lu at rip=%#lx", v, tf->rip);      /* a storm must not drown the log */
        lapic_eoi();
    }
    task_on_trap_return(tf);
    irq_restore(giant);
    if ((tf->cs & 3) == 3) giant_check_user_return();
}
