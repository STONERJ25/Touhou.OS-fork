/*
 * The interprocessor interrupts of SMP phase C (docs/SMP.md "TLB shootdowns (phase C)" and "The panic, the watchdogs, power off and restart"):
 * the TLB shootdown through a mailbox in every processor's Cpu record and IPI 0xF1, and the stop request, which travels as an NMI.
 *
 * Why a shootdown at all (Intel SDM vol. 3A 4.10.4, "Invalidation of TLBs and Paging-Structure Caches"): a processor caches translations, and a change
 * to a paging entry reaches only the TLB of the processor that makes it (vmm.c's invlpg). When two threads of one process run on two processors, a
 * page that munmap takes away from one of them can still be read and written by the other through its TLB, after the kernel has given the page to
 * somebody else. So every change that removes or narrows a live user entry (munmap, mprotect, madvise, mremap, the copy-on-write break to a new page,
 * fork making the parent's entries read-only) asks every other processor that has the address space loaded to invalidate the range, and waits for
 * each to answer before the pages are freed or the call returns. Widening an entry (demand paging, a copy-on-write break in place) needs nothing: a
 * stale narrower entry only faults, and the fault finds the new entry and retries (uvm.c).
 *
 * The protocol. The initiator holds Giant from the choice of the targets to the last answer: one shootdown at a time (a processor has one mailbox),
 * and no processor switches address spaces meanwhile (schedule() runs under Giant), so the set of targets cannot change under it. For each target it
 * writes the address space, the range and a new request number into the target's mailbox and sends IPI 0xF1; the target invalidates (invlpg page by
 * page, a CR3 reload past TLB_FULL_PAGES pages or with tlb=all) when the address space is the one in its CR3 (otherwise its TLB holds nothing of it:
 * no PCID, no global pages, and a CR3 load empties the rest) and writes the number back. A target with interrupts off would never take the IPI: so
 * every waiter serves its own mailbox while it spins (the initiator while it waits for the answers, a processor waiting for Giant or for a spinlock:
 * cpu_relax_serving in smp.h). Kernel code that runs with interrupts off and is not spinning holds Giant, which the initiator has, so it cannot exist
 * at that moment; the few instructions on the way in and out of the kernel are no exception for long. A target that has not answered after a second
 * is a panic that names it and where its last tick found it.
 *
 * The stop (panic, power off, restart, the firmware's reset): each other processor gets an NMI with its record's stop_req set; its NMI handler
 * writes where it was, sets `stopped` and halts with interrupts off, inside the handler, so no later NMI can wake it either (the NMI blocking of the
 * SDM's 6.7.1 lasts until an IRET that never comes).
 */
#include "kernel.h"
#include "cpu.h"
#include "smp.h"
#include "task.h"
#include "irq.h"
#include "cmdline.h"

volatile u32 g_smp_others_running;

static int g_tlb_all = -1;              /* tlb=all: every shootdown flushes everything everywhere (a range bug looks different from a missing shootdown) */
static u64 g_tlb_requests, g_tlb_full, g_tlb_waits;

u64 tlb_stat_requests(void) { return g_tlb_requests; }

static bool tlb_all(void) {
    if (g_tlb_all < 0) {
        char v[8];
        g_tlb_all = cmdline_value("tlb", v, sizeof v) && !strcmp(v, "all");
    }
    return g_tlb_all;
}

static void flush_local(u64 start, u64 end) {
    if (!end || end <= start || (end - start) / PAGE_SIZE > TLB_FULL_PAGES || tlb_all()) {
        write_cr3(read_cr3());                                          /* every entry that is not global; this kernel has no global pages */
        return;
    }
    for (u64 va = start & ~(u64)(PAGE_SIZE - 1); va < end; va += PAGE_SIZE) invlpg((void *)va);
}

/* The target's side, from the IPI or from any of its spin loops: interrupts are off. */
void tlb_serve(Cpu *c) {
    u32 req = __atomic_load_n(&c->tlb_req, __ATOMIC_ACQUIRE);
    if (req == c->tlb_ack) return;
    u64 pml4 = c->tlb_pml4;
    if (!pml4 || read_cr3() == pml4 || tlb_all()) flush_local(c->tlb_start, c->tlb_end);
    c->tlb_served++;
    __atomic_store_n(&c->tlb_ack, req, __ATOMIC_RELEASE);
}

/* Does processor c have pml4 loaded (or is about to)? Its CR3 follows its running task's PML4 except in two short windows, both covered: exec sets
 * the task's PML4 first and then loads it (the task's field says so), process exit loads the kernel's first (loaded_pml4 still says the old one: an
 * answer more than needed). */
static bool has_loaded(const Cpu *c, u64 pml4) {
    if (!pml4) return true;
    if (c->loaded_pml4 == pml4) return true;
    const Task *t = c->cur_task;
    return t && t->pml4 == pml4;
}

static void shoot(u64 pml4, u64 start, u64 end) {
    if (!__atomic_load_n(&g_smp_others_running, __ATOMIC_ACQUIRE)) return;
    u64 f = irq_save();                                                 /* Giant: see the header */
    Cpu *me = this_cpu();
    if (tlb_all() && (!pml4 || read_cr3() == pml4)) flush_local(0, 0);
    u32 sent = 0;
    for (u32 i = 0; i < SMP_MAX_CPUS; i++) {
        Cpu *c = &g_percpu[i];
        if (c == me || !c->scheduling || !has_loaded(c, pml4)) continue;
        c->tlb_pml4 = pml4;
        c->tlb_start = start;
        c->tlb_end = end;
        __atomic_store_n(&c->tlb_req, c->tlb_req + 1, __ATOMIC_RELEASE);
        lapic_send_ipi(c->apic_id, ICR_ASSERT | IPI_TLB);                /* fixed delivery, physical destination (lapic_send_ipi nests inside this section) */
        sent |= 1u << i;
    }
    if (sent) {
        g_tlb_requests++;
        if (!end || (end - start) / PAGE_SIZE > TLB_FULL_PAGES) g_tlb_full++;
        u64 per_ms = timer_tsc_mhz() * 1000, t0 = rdtsc();
        for (u32 i = 0; i < SMP_MAX_CPUS; i++) {
            if (!(sent & (1u << i))) continue;
            Cpu *c = &g_percpu[i];
            bool waited = false;
            while (__atomic_load_n(&c->tlb_ack, __ATOMIC_ACQUIRE) != c->tlb_req) {
                waited = true;
                cpu_relax_serving(me);
                if (per_ms && rdtsc() - t0 > 1000 * per_ms)
                    panic("TLB shootdown: CPU %u did not answer within a second (request %u for %s %#lx-%#lx; its last tick found it at rip %#lx)", i, c->tlb_req,
                          pml4 ? "the address space" : "the kernel half", (unsigned long)start, (unsigned long)end, (unsigned long)c->last_rip);
            }
            if (waited) g_tlb_waits++;
        }
    }
    irq_restore(f);
}

void tlb_shootdown(u64 pml4, u64 start, u64 end) { if (pml4) shoot(pml4, start, end); }
void tlb_shootdown_kernel(u64 start, u64 end) { shoot(0, start, end); }

/* trap.c, for the IPI vectors (before Giant: a target must answer while the initiator holds it). */
void smp_ipi(u64 vector) {
    Cpu *c = this_cpu();
    if (vector == IPI_TLB) tlb_serve(c);
    lapic_eoi();
}

/* ------------------------------------------------------------------ the stop */

NORETURN void smp_stop_here(u64 rip) {
    Cpu *c = this_cpu();
    c->stop_rip = rip;
    __atomic_store_n(&c->stopped, 1, __ATOMIC_RELEASE);
    for (;;) { cli(); hlt(); }
}

/* Interrupts are off (the panic, the power paths). The NMI goes out through the ICR without Giant: a stopped processor may hold it, and the caller
 * takes it over afterwards (giant_panic_take) or holds it already. */
int smp_stop_others(const char *why, u32 wait_ms) {
    (void)why;
    Cpu *me = this_cpu();
    u32 asked = 0;
    for (u32 i = 0; i < SMP_MAX_CPUS; i++) {
        Cpu *c = &g_percpu[i];
        if (c == me || !c->online || c->stopped) continue;
        __atomic_store_n(&c->stop_req, 1, __ATOMIC_RELEASE);
        __atomic_store_n(&c->scheduling, 0, __ATOMIC_RELEASE);          /* no more shootdowns for it: a stopped processor runs nothing */
        lapic_send_ipi_nolock(c->apic_id, ICR_NMI);
        asked |= 1u << i;
    }
    __atomic_store_n(&g_smp_others_running, 0, __ATOMIC_RELEASE);
    if (!asked) return 0;
    u64 per_us = timer_tsc_mhz(), t0 = rdtsc();
    int late = 0;
    for (u32 i = 0; i < SMP_MAX_CPUS; i++) {
        if (!(asked & (1u << i))) continue;
        Cpu *c = &g_percpu[i];
        while (!__atomic_load_n(&c->stopped, __ATOMIC_ACQUIRE) && per_us && rdtsc() - t0 < (u64)wait_ms * 1000 * per_us) pause();
        if (!c->stopped) late++;
    }
    return late;
}

/* "CPU 1 stopped at rip 0x...; CPU 2 did not answer" (the other processors that were online). */
void smp_stop_report(char *out, size_t n) {
    Cpu *me = this_cpu();
    size_t o = 0;
    out[0] = 0;
    for (u32 i = 0; i < SMP_MAX_CPUS && o + 64 < n; i++) {
        Cpu *c = &g_percpu[i];
        if (c == me || !c->online) continue;
        if (c->stopped) o += (size_t)snprintf(out + o, n - o, "%sCPU %u stopped at rip %#lx", o ? "; " : "", i, (unsigned long)c->stop_rip);
        else if (c->stop_req) o += (size_t)snprintf(out + o, n - o, "%sCPU %u did not answer the stop NMI", o ? "; " : "", i);
    }
}
