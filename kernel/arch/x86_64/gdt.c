/* GDT with kernel/user flat segments and the TSS; layout chosen so SYSCALL/SYSRET can use it (see STAR). One GDT and one TSS per CPU, in its
 * per-CPU record (kernel/include/percpu.h; SMP phase B, docs/SMP.md): the TSS holds the CPU's own kernel stack pointer for ring 3 -> ring 0 and
 * its own stacks for #DF, NMI and #MC (the IST entries idt.c names: 1, 2, 3). */
#include "arch.h"
#include "kernel.h"
#include "percpu.h"

typedef struct PACKED {
    u16 limit;
    u64 base;
} DescPtr;

static u8 g_ist_stacks[3][8192] ALIGNED(16);    /* CPU 0's #DF, NMI, #MC stacks (the others' come from kstack_alloc: smp.c) */

void gdt_build(Cpu *c, u64 ist_df, u64 ist_nmi, u64 ist_mc) {
    c->gdt[0] = 0;
    c->gdt[1] = 0x00AF9A000000FFFFULL;          /* kernel code, 64-bit */
    c->gdt[2] = 0x00CF92000000FFFFULL;          /* kernel data */
    c->gdt[3] = 0x00CFF2000000FFFFULL;          /* user data */
    c->gdt[4] = 0x00AFFA000000FFFFULL;          /* user code, 64-bit */

    u64 base = (u64)&c->tss;
    u64 limit = sizeof(Tss) - 1;
    c->gdt[5] = (limit & 0xFFFF) | ((base & 0xFFFFFF) << 16) | (0x89ULL << 40) |
                (((limit >> 16) & 0xF) << 48) | (((base >> 24) & 0xFF) << 56);
    c->gdt[6] = base >> 32;

    memset(&c->tss, 0, sizeof c->tss);
    c->tss.iopb = sizeof(Tss);                  /* no I/O bitmap: user mode may not touch ports */
    c->tss.ist[0] = ist_df;
    c->tss.ist[1] = ist_nmi;
    c->tss.ist[2] = ist_mc;
}

/* The GDT, the segment registers and the task register. gs is not loaded: a selector load can clear the GS base (it does on Intel), and the GS
 * base is the CPU's pointer to its own record. fs gets the null selector (its base is the FS_BASE MSR's business, set per task). */
void gdt_load(Cpu *c) {
    DescPtr p = { sizeof c->gdt - 1, (u64)c->gdt };
    __asm__ volatile ("lgdt %0" : : "m"(p) : "memory");
    __asm__ volatile (
        "pushq $%c[cs]\n\t"
        "leaq 1f(%%rip), %%rax\n\t"
        "pushq %%rax\n\t"
        "lretq\n\t"
        "1:\n\t"
        "movw $%c[ds], %%ax\n\t"
        "movw %%ax, %%ds\n\t"
        "movw %%ax, %%es\n\t"
        "movw %%ax, %%ss\n\t"
        "xorl %%eax, %%eax\n\t"
        "movw %%ax, %%fs\n\t"
        : : [cs] "i"(KERNEL_CS), [ds] "i"(KERNEL_DS) : "rax", "memory");
    __asm__ volatile ("ltr %0" : : "r"((u16)TSS_SEL));
}

void gdt_init(void) {
    Cpu *c = &g_percpu[0];
    gdt_build(c, (u64)g_ist_stacks[0] + sizeof g_ist_stacks[0], (u64)g_ist_stacks[1] + sizeof g_ist_stacks[1],
              (u64)g_ist_stacks[2] + sizeof g_ist_stacks[2]);
    gdt_load(c);
}

/* The running task's kernel stack top: where an interrupt from ring 3 lands (the TSS) and where SYSCALL switches to (gs:CPU_KSTACK, syscall.asm). */
void tss_set_rsp0(u64 rsp0) {
    Cpu *c = this_cpu();
    c->tss.rsp[0] = rsp0;
    c->kstack_top = rsp0;
}
