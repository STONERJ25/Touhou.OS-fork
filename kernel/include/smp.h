/*
 * The other processors (docs/SMP.md). Phase A: they are started one at a time through a trampoline below 1 MiB and INIT-SIPI-SIPI, set
 * themselves up like the boot processor (GDT, TSS, CR0/CR4/EFER, PAT, MTRRs, SYSCALL MSRs, TSC_ADJUST, the local APIC), compare their TSC
 * with the boot processor's, and park: interrupts off, `hlt` in a loop. They run nothing more yet; every program runs on CPU 0.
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
#define ICR_INIT    0x00004500u                         /* INIT, level assert, edge (Intel SDM vol. 3A 10.6.1) */
#define ICR_STARTUP 0x00004600u                         /* start-up IPI: OR the vector (the trampoline's page number) */
#define ICR_NMI     0x00004400u                         /* NMI */
u32  lapic_ap_setup(int lint1_nmi, u16 nmi_flags);      /* on an application processor: enable its local APIC like the boot processor's but with every local source
                                                           masked, LINT1 the NMI input when lint1_nmi; returns its APIC id */

/* The boot processor's side. */
void smp_start(void);                   /* starts and parks the others (late in kmain, after fb_tune; "smp=off" / "nosmp" / "maxcpus=1" start none) */
bool smp_wanted(void);                  /* the command line lets the others be started */
int  smp_cpu_count(void);               /* processors known (CPU 0 included) */
int  smp_parked_count(void);            /* application processors that arrived and are parked */
int  smp_selftest(void);                /* "selftest": the MADT list, the TSC verdict, the trampoline layout, then a real start, NMIs to the parked processors and a
                                           processor that never answers; returns the failures */

#endif
