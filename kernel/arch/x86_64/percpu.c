/*
 * The per-CPU records (kernel/include/percpu.h; SMP phase B, docs/SMP.md). CPU 0's GS base is set in _start (entry.asm), before kmain and so
 * before the first irq_save, klog or use of `current`; an application processor sets its own in ap_main (smp.c) before anything else.
 */
#include "percpu.h"
#include "cpu.h"
#include "kernel.h"

Cpu g_percpu[SMP_MAX_CPUS];

_Static_assert(offsetof(Cpu, self) == CPU_SELF, "percpu.h: CPU_SELF");
_Static_assert(offsetof(Cpu, cur_task) == CPU_CURRENT, "percpu.h: CPU_CURRENT");
_Static_assert(offsetof(Cpu, kstack_top) == CPU_KSTACK, "percpu.h: CPU_KSTACK");
_Static_assert(offsetof(Cpu, user_rsp) == CPU_USER_RSP, "percpu.h: CPU_USER_RSP");

void percpu_bsp_init(void) {
    Cpu *c = &g_percpu[0];
    c->self = c;
    c->index = 0;
    c->online = 1;
    wrmsr(MSR_GS_BASE, (u64)c);                 /* (entry.asm did this already; again in case anything loaded a selector into gs since) */
    wrmsr(MSR_KERNEL_GS, 0);                    /* the user GS base: none yet */
}

void percpu_ap_enter(Cpu *c) {
    c->self = c;
    wrmsr(MSR_GS_BASE, (u64)c);
    wrmsr(MSR_KERNEL_GS, 0);
}
