/*
 * The other processors (docs/SMP.md). Phase A: they are started one at a time through a trampoline below 1 MiB and INIT-SIPI-SIPI, set
 * themselves up like the boot processor (GDT, TSS, CR0/CR4/EFER, PAT, MTRRs, SYSCALL MSRs, TSC_ADJUST, the local APIC), compare their TSC
 * with the boot processor's, and park: interrupts off, `hlt` in a loop. Phase C ("smp=run"): instead of parking they join the scheduler and run user
 * processes; kernel threads stay on CPU 0.
 */
#ifndef K_SMP_H
#define K_SMP_H

#include "types.h"
#include "percpu.h"                     /* SMP_MAX_CPUS, the per-CPU record */

/* A processor entry of the MADT (ACPI 6.5 5.2.12.2 "Processor Local APIC", type 0; 5.2.12.12 "Processor Local x2APIC", type 9), in table order. */
typedef struct {
    u32 apic_id;
    u32 uid;                    /* ACPI processor UID */
    u32 flags;                  /* bit 0 enabled, bit 1 online capable (a hot-plug slot when bit 0 is clear) */
    u8  type;                   /* 0 or 9 */
} AcpiLapic;

int  acpi_lapic_entries(AcpiLapic *out, int max);        /* (acpi.c) the processor entries of the MADT, at most `max`; returns how many there are in all */
bool acpi_lapic_nmi(u32 uid, u8 *lint, u16 *flags);      /* (acpi.c) the local APIC NMI entry (types 4 and 10) for this UID or for all processors: which LINT pin, MPS INTI flags */

/* The local APIC beyond the virtual wire (lapic.c). */
u32  lapic_id(void);                                    /* this processor's APIC id */
bool lapic_is_x2apic(void);                             /* the boot processor's local APIC is in x2APIC mode */
bool lapic_send_ipi(u32 apic_id, u32 icr_low);          /* an IPI to a single destination (physical mode); false if the ICR stayed busy */
bool lapic_send_ipi_nolock(u32 apic_id, u32 icr_low);   /* the same without Giant: interrupts must be off (the stop NMI) */
#define ICR_INIT    0x00004500u                         /* INIT, level assert, edge (Intel SDM vol. 3A 10.6.1) */
#define ICR_STARTUP 0x00004600u                         /* start-up IPI: OR the vector (the trampoline's page number) */
#define ICR_NMI     0x00004400u                         /* NMI */
#define ICR_ASSERT  0x00004000u                         /* the level bit: 1 for every delivery mode but INIT's de-assert (SDM 10.6.1); OR a vector for a fixed IPI */
u32  lapic_ap_setup(int lint1_nmi, u16 nmi_flags);      /* on an application processor: enable its local APIC like the boot processor's but with every local source
                                                           masked, LINT1 the NMI input when lint1_nmi; returns its APIC id */

/* The boot processor's side. */
void smp_start(void);                   /* starts and parks the others (late in kmain, after fb_tune; "smp=off" / "nosmp" / "maxcpus=1" start none) */
bool smp_wanted(void);                  /* the command line lets the others be started */
int  smp_cpu_count(void);               /* processors known (CPU 0 included) */
int  smp_parked_count(void);            /* application processors that arrived and are parked */
int  smp_selftest(void);                /* "selftest": the MADT list, the TSC verdict, the trampoline layout, then a real start, NMIs to the parked processors and a
                                           processor that never answers; returns the failures */

/* ---- phase C: the others run user processes (docs/SMP.md "The scheduler", "TLB shootdowns", "The panic"); "smp=run" on the command line until the
 * Dell has passed, the APs park otherwise (phase B) ---- */
bool smp_run_wanted(void);              /* the command line asks the others to run tasks (smp=run) */
int  smp_running_count(void);           /* application processors that take tasks from the run queue */
u32  lapic_timer_count(void);           /* (lapic.c) the local APIC timer's count for one tick at TIMER_HZ, measured once (0: no APIC or no good measurement) */
bool lapic_timer_ap_start(void);        /* (lapic.c) on an application processor: its timer, periodic at TIMER_HZ on LAPIC_TIMER_VECTOR, with that count */
void idt_load(void);                    /* (idt.c) the kernel's IDT on this processor */

/* The interprocessor interrupts (vectors above every device's; the local APIC's priority classes 0xF0-0xFF are the highest). The stop request travels as an NMI. */
#define IPI_RESCHEDULE  0xF0            /* (phase D) */
#define IPI_TLB         0xF1            /* the TLB shootdown: serve the mailbox */
#define IPI_CALL        0xF2            /* (phase D) */

/* TLB shootdowns (kernel/arch/x86_64/ipi.c). Every processor that runs tasks has a mailbox in its Cpu record; a request names an address space (by its
 * PML4; 0 for the kernel half, which every processor shares) and a range. The other processors that have the address space loaded invalidate the range
 * (everything past TLB_FULL_PAGES pages, or with tlb=all) and answer; the call returns when all have. Without another running processor it costs a test. */
#define TLB_FULL_PAGES  32
extern volatile u32 g_smp_others_running;               /* processors besides CPU 0 that run tasks (0 in phases A and B, and with smp=park) */
void tlb_shootdown(u64 pml4, u64 start, u64 end);       /* [start, end) of pml4's address space on every other processor that has it loaded; end 0: all of it */
void tlb_shootdown_kernel(u64 start, u64 end);          /* the same for a range of the kernel half, on every other running processor */
void tlb_serve(Cpu *c);                                 /* a waiting processor serves its own mailbox (the spin loops, the IPI handler) */
static inline void cpu_relax_serving(Cpu *c) {          /* pause, and answer a shootdown that is waiting for this processor */
    __asm__ volatile ("pause" ::: "memory");
    if (__builtin_expect(c->tlb_req != c->tlb_ack, 0)) tlb_serve(c);
}
void smp_ipi(u64 vector);                               /* (ipi.c) trap.c's handler of the IPI vectors: no Giant, interrupts off */
u64  tlb_stat_requests(void);                           /* shootdowns sent, for /proc/cpus */

/* The stop request (an NMI): the processor records where it was and halts with interrupts off for good. */
int  smp_stop_others(const char *why, u32 wait_ms);     /* every other started processor; returns how many did not answer within wait_ms */
NORETURN void smp_stop_here(u64 rip);                   /* (trap.c's NMI path and the parked processors' when their stop is asked) */
void smp_stop_report(char *out, size_t n);              /* "CPU 1 at rip ...; CPU 2 ..." for the panic's text */

#endif
