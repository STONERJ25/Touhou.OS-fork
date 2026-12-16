#ifndef K_IRQ_H
#define K_IRQ_H

#include "types.h"
#include "arch.h"
#include "task.h"

#define IRQ_VECTOR_BASE 32

typedef void (*irq_handler_t)(int irq, void *ctx);

void pic_init(void);
void lapic_virtual_wire(void);       /* make sure the local APIC passes the PIC's interrupts to the boot processor */
bool lapic_present(void);            /* the local APIC is enabled and mapped */
void lapic_eoi(void);                /* end of interrupt for a vector the local APIC delivered (not for 8259 ExtINT vectors) */
void lapic_lint0_mask(bool masked);  /* the boot processor's LINT0, the PIC's wire: masked once the I/O APIC carries the legacy lines (SMP phase E) */
#define LAPIC_TIMER_VECTOR 0x40      /* the tick when the PIT does not deliver one (see timer_verify) */
bool lapic_timer_start(u32 vector, u32 hz);
void lapic_timer_irq(void);          /* trap.c calls this for LAPIC_TIMER_VECTOR */

/* The legacy lines (ISA IRQ 0-15): through the 8259 PIC at vectors 32..47 until irq_route_legacy() moves the four this kernel uses (the PIT, the PS/2
 * keyboard and mouse, COM1) to the I/O APIC; irq_register, irq_mask and irq_unmask work the same before and after (kernel/arch/x86_64/irq.c). */
void irq_register(int irq, irq_handler_t handler, void *ctx);
void irq_mask(int irq);
void irq_unmask(int irq);
void irq_dispatch(int irq, TrapFrame *tf);      /* trap.c: vectors 32..47 (the PIC) */
u64  irq_count(int irq);
void irq_route_legacy(void);         /* kmain, after timer_verify(): the legacy lines move to the I/O APIC, the PICs and LINT0 are masked (not with irq=poll or ioapic=off) */
bool irq_ioapic_active(void);        /* the legacy lines arrive through the I/O APIC */

/* Device vectors (SMP phase E, docs/SMP.md): 0x50..0xEF, handed out one at a time to the legacy lines on the I/O APIC and to the MSI and MSI-X
 * messages of PCI devices (kernel/drivers/pci.c). A handler runs with interrupts off and Giant held, after the end-of-interrupt for an
 * edge-triggered source (every MSI is one): it acknowledges its device and wakes the driver's thread, nothing more. */
#define IRQ_DEV_FIRST 0x50
#define IRQ_DEV_LAST  0xEF
typedef void (*irq_vec_handler_t)(void *ctx);
int  irq_vector_alloc(const char *name, const char *source, irq_vec_handler_t fn, void *ctx);   /* a free device vector, or -1; source: "PCI-MSI-X 00:04.0-0" ... */
void irq_vector_free(int vector);
void irq_vector_dispatch(u32 vector, TrapFrame *tf);    /* trap.c: vectors IRQ_DEV_FIRST..IRQ_DEV_LAST */
u64  irq_vector_count(int vector);                      /* interrupts taken on that vector, every CPU */
bool irq_msi_allowed(void);          /* MSI and MSI-X may be used: there is a local APIC, and neither "irq=poll" nor "msi=off" is on the command line */
bool irq_poll_only(void);            /* "irq=poll": everything polled, the PIC for the legacy lines (the behaviour before phase E) */
u32  irq_msi_dest(void);             /* the APIC id device interrupts go to (CPU 0's) */
size_t irq_proc_interrupts(char *b, size_t cap);        /* /proc/interrupts */
int  irq_selftest(void);             /* "selftest": the vector allocator, the I/O APIC entries, IrqWait */

/* An interrupt-driven wait with a safety net. A driver thread reads the sequence before it looks at its device and sleeps only if no interrupt came
 * since: a wake-up between the look and the sleep is never lost, any number of threads may wait, and posts do not pile up.
 *     for (;;) { u32 seen = irqwait_seq(&w); if (done()) break; irqwait_sleep(&w, seen, 100); }
 * The handler calls irqwait_post(&w). The timeout is what makes a lost interrupt cost latency instead of a hang. */
typedef struct IrqWait { volatile u32 seq; u32 posts; WaitQueue wq; } IrqWait;
void irqwait_init(IrqWait *w);
void irqwait_post(IrqWait *w);                          /* from a handler (or anywhere): every sleeper wakes */
static inline u32 irqwait_seq(const IrqWait *w) { return __atomic_load_n(&w->seq, __ATOMIC_ACQUIRE); }
bool irqwait_sleep(IrqWait *w, u32 seen, u64 ms);       /* sleeps unless posted since `seen`, at most ms; true if it was posted */

/* The I/O APIC (kernel/arch/x86_64/ioapic.c): the inputs of every chip the MADT lists, by global system interrupt (GSI). */
int  ioapic_init(void);                                 /* maps the chips (once); how many answer */
bool ioapic_has_gsi(u32 gsi);
bool ioapic_route(u32 gsi, u8 vector, bool level, bool active_low, u32 dest_apic, bool masked);
void ioapic_mask(u32 gsi, bool masked);
u64  ioapic_entry(u32 gsi);                             /* the redirection entry, ~0 without one */
size_t ioapic_describe(char *b, size_t cap);
int  ioapic_selftest(void);

/* PIT-driven system tick */
#define TIMER_HZ 1000
void     timer_init(void);
void     timer_verify(void);             /* with interrupts on: no tick from the PIT within 200 ms -> switch to the local APIC timer */
bool     timer_is_lapic(void);
u64      timer_tsc_mhz(void);            /* TSC ticks per microsecond */
u64      timer_ticks(void);
u64      uptime_ms(void);                /* since the timer was set up; from the TSC when it can be trusted (kernel/drivers/timer.c), else from the ticks */
u64      uptime_ns(void);
u64      uptime_ms_ceil(void);           /* rounded up: the base of every deadline a program asks for (checks compare uptime_ms with it) */
bool     timer_clock_is_tsc(void);       /* the uptime counts the TSC ("clock=ticks" on the command line: never) */
void     udelay(u32 us);                 /* busy wait, calibrated against the TSC after timer_init */

#endif
