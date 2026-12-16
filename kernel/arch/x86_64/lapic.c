/*
 * The local APIC: the legacy interrupt controller's wire, the tick when the PIT is silent, and the interprocessor interrupts that start the
 * other processors; with smp=run (SMP phase C) also their own ticks and the IPIs of the shootdown and the stop (ipi.c).
 *
 * This kernel takes its interrupts from the old 8259 PIC (the timer, keyboard, mouse and serial port) and polls
 * everything else, so the first thing the local APIC has to do is let the PIC's wire reach the boot processor: "virtual
 * wire" mode, LINT0 = ExtINT and unmasked. QEMU's firmware leaves it that way; real firmware does not always, and an
 * unmasked-or-not LINT0 is the difference between a machine that boots and one that never sees its first timer tick.
 * If the APIC is globally disabled the PIC is wired straight to the CPU and nothing needs doing.
 *
 * Two more jobs, for machines where the 8254 PIT (the system tick) never delivers an interrupt: the APIC timer can take over
 * as the tick (lapic_timer_start), which needs the end-of-interrupt register and a vector that is not a PIC one.
 * And whatever the firmware left half done in the APIC is cleaned up first: a raised task priority, vectors still marked
 * "in service" and local interrupt sources (thermal, performance counters, error, a timer it armed) that would otherwise fire
 * at vectors this kernel never expects, and, being in service and never acknowledged, block every lower priority interrupt.
 *
 * The SMP start (smp.c, docs/SMP.md) sends INIT and start-up IPIs through the interrupt command register (Intel SDM vol. 3A 10.6.1) and
 * has each application processor set up its own local APIC here (lapic_ap_setup): enabled, every local source masked, LINT0 too (only the
 * boot processor takes the PIC's wire), LINT1 the NMI input where the MADT says so.
 */
#include "kernel.h"
#include "cpu.h"
#include "mm.h"
#include "irq.h"
#include "acpi.h"
#include "smp.h"

#define IA32_APIC_BASE   0x1B
#define APIC_BASE_X2APIC (1UL << 10)
#define APIC_BASE_ENABLE (1UL << 11)

#define LAPIC_VERSION    0x030
#define LAPIC_TPR        0x080
#define LAPIC_EOI        0x0B0
#define LAPIC_SVR        0x0F0              /* spurious interrupt vector register */
#define LAPIC_ISR        0x100              /* eight 32-bit registers, 0x10 apart */
#define LAPIC_LVT_CMCI   0x2F0
#define LAPIC_LVT_TIMER  0x320
#define LAPIC_LVT_THERM  0x330
#define LAPIC_LVT_PERF   0x340
#define LAPIC_LINT0      0x350
#define LAPIC_LINT1      0x360
#define LAPIC_LVT_ERROR  0x370
#define LAPIC_TIMER_INIT 0x380
#define LAPIC_TIMER_CUR  0x390
#define LAPIC_TIMER_DIV  0x3E0
#define SVR_ENABLE       0x100
#define LINT_EXTINT      0x700              /* delivery mode ExtINT, edge triggered, not masked */
#define LVT_MASKED       0x10000
#define LVT_PERIODIC     0x20000

static volatile u32 *g_lapic;               /* xAPIC register window (NULL in x2APIC mode or without an APIC) */
static u64 g_lapic_phys;                    /* its physical address: every processor's own APIC answers there */
static bool g_x2apic, g_present;

static u32 lapic_rd(u32 off) { return g_x2apic ? (u32)rdmsr(0x800 + off / 16) : g_lapic[off / 4]; }
static void lapic_wr(u32 off, u32 v) { if (g_x2apic) wrmsr(0x800 + off / 16, v); else g_lapic[off / 4] = v; }

bool lapic_present(void) { return g_present; }

void lapic_eoi(void) { if (g_present) lapic_wr(LAPIC_EOI, 0); }

static void lvt_mask(u32 reg) { lapic_wr(reg, lapic_rd(reg) | LVT_MASKED); }

/*
 * The other processors were left by the firmware spinning or halted in code and stacks that live in firmware memory, memory this
 * kernel hands to its allocator later on: a core still looping in a page that has become somebody's heap executes garbage, and on
 * an Intel chipset a core that triple-faults resets the whole machine, seconds after the screen came up. An INIT to everyone else
 * puts them in the wait-for-SIPI state, where they run nothing and sit still until smp_start() (late in the boot) sends each its
 * own INIT and start-up IPIs; with "smp=off" they stay there for good.
 */
#define LAPIC_ICR_LO    0x300
#define LAPIC_ICR_HI    0x310
#define ICR_INIT_OTHERS 0x000C4500u         /* INIT, level assert, destination shorthand "all excluding self" (SDM 8.4.4.1) */
#define ICR_BUSY        (1u << 12)          /* delivery status: send pending (xAPIC only) */

static void park_other_processors(void) {
    if (acpi_cpu_count() <= 1) return;
    if (g_x2apic) {
        wrmsr(0x800 + LAPIC_ICR_LO / 16, ICR_INIT_OTHERS);
    } else {
        g_lapic[LAPIC_ICR_HI / 4] = 0;
        g_lapic[LAPIC_ICR_LO / 4] = ICR_INIT_OTHERS;
        for (int i = 0; i < 1000 && (g_lapic[LAPIC_ICR_LO / 4] & ICR_BUSY); i++) udelay(1);
    }
    udelay(200);
    if (smp_wanted())
        klog("Alice", "local APIC: %d other processor%s sent to wait-for-SIPI (they are started and parked later in the boot: /proc/cpus)",
             acpi_cpu_count() - 1, acpi_cpu_count() == 2 ? "" : "s");
    else
        klog("Alice", "local APIC: %d other processor%s sent to wait-for-SIPI (only the boot processor is used; the spare puppets stay in their box)",
             acpi_cpu_count() - 1, acpi_cpu_count() == 2 ? "" : "s");
}

/* ---------------------------------------------------------------- interprocessor interrupts and the other processors' own APICs */

u32 lapic_id(void) {
    if (!g_present) return (u32)-1;
    return g_x2apic ? (u32)rdmsr(0x802) : g_lapic[0x20 / 4] >> 24;          /* x2APIC: the whole 32-bit id; xAPIC: bits 31:24 of the ID register */
}

bool lapic_is_x2apic(void) { return g_x2apic; }

/* An IPI to a single destination (physical mode): in xAPIC mode the destination goes into ICR high and the write of ICR low sends it, after which the delivery status bit
 * says when the APIC has taken it; in x2APIC mode it is one 64-bit write (destination in bits 63:32) and there is no status to wait for. Interrupts are
 * off across the two writes. */
static bool send_ipi(u32 apic_id, u32 icr_low) {
    bool ok = true;
    if (g_x2apic) {
        wrmsr(0x800 + LAPIC_ICR_LO / 16, ((u64)apic_id << 32) | icr_low);
    } else {
        for (int i = 0; i < 1000 && (g_lapic[LAPIC_ICR_LO / 4] & ICR_BUSY); i++) udelay(1);
        g_lapic[LAPIC_ICR_HI / 4] = apic_id << 24;
        g_lapic[LAPIC_ICR_LO / 4] = icr_low;
        int i = 0;
        for (; i < 1000 && (g_lapic[LAPIC_ICR_LO / 4] & ICR_BUSY); i++) udelay(1);
        ok = i < 1000;
    }
    return ok;
}

bool lapic_send_ipi(u32 apic_id, u32 icr_low) {
    if (!g_present || (!g_x2apic && apic_id > 0xFE)) return false;          /* an xAPIC destination is 8 bits, and 0xFF means everybody */
    u64 fl = irq_save();
    bool ok = send_ipi(apic_id, icr_low);
    irq_restore(fl);
    return ok;
}

/* The same without Giant, for a caller that has interrupts off and must not wait for it (the stop NMI of a panic: the processor being stopped may hold it).
 * The ICR is this processor's own register, so nothing but an interrupt on this processor could come between the two writes. */
bool lapic_send_ipi_nolock(u32 apic_id, u32 icr_low) {
    if (!g_present || (!g_x2apic && apic_id > 0xFE)) return false;
    return send_ipi(apic_id, icr_low);
}

/*
 * Interrupts reach this kernel through the 8259 PIC. The firmware may also have left I/O APIC inputs unmasked, aimed at vectors this
 * kernel never asked for (a device could then interrupt twice, once through each controller, or at a vector with no handler).
 * Every I/O APIC the MADT lists gets all its inputs masked, as Linux does before it takes the I/O APIC over.
 */
#define IOAPIC_REGSEL 0x00
#define IOAPIC_WIN    0x10

static void mask_ioapics(void) {
    u32 addr[8];
    int n = acpi_ioapics(addr, 8);
    for (int i = 0; i < n; i++) {
        volatile u32 *io = ioremap(addr[i], 0x1000, PTE_PCD);
        if (!io) continue;
        io[IOAPIC_REGSEL / 4] = 1;                                  /* version register: bits 23:16 = highest input */
        u32 ver = io[IOAPIC_WIN / 4];
        if (ver == 0xFFFFFFFFu || ver == 0) continue;               /* nothing answers at this address */
        int inputs = (int)((ver >> 16) & 0xFF) + 1, unmasked = 0;
        for (int e = 0; e < inputs; e++) {
            io[IOAPIC_REGSEL / 4] = 0x10 + 2 * (u32)e;               /* redirection entry, low dword */
            u32 lo = io[IOAPIC_WIN / 4];
            if (lo & LVT_MASKED) continue;
            unmasked++;
            io[IOAPIC_WIN / 4] = lo | LVT_MASKED;
        }
        klog("Gensokyo", "I/O APIC at %#x: %d inputs, %d had been left unmasked by the firmware%s", addr[i], inputs, unmasked, unmasked ? " (masked now)" : "");
    }
}

void lapic_virtual_wire(void) {
    u64 base = rdmsr(IA32_APIC_BASE);
    if (!(base & APIC_BASE_ENABLE)) {
        klog("Gensokyo", "local APIC: globally disabled by the firmware; the PIC is wired straight to the CPU");
        return;
    }
    g_x2apic = (base & APIC_BASE_X2APIC) != 0;
    if (!g_x2apic) {
        g_lapic_phys = base & 0x000FFFFFFFFFF000UL;
        g_lapic = ioremap(g_lapic_phys, 0x1000, PTE_PCD);
        if (!g_lapic) { klog("Gensokyo", "local APIC: cannot map its registers at %#lx", (unsigned long)(base & ~0xFFFUL)); return; }
    }
    g_present = true;

    u32 maxlvt = (lapic_rd(LAPIC_VERSION) >> 16) & 0xFF;
    lapic_wr(LAPIC_TPR, 0);                                          /* a raised task priority would hold back every interrupt below it */
    u32 svr = lapic_rd(LAPIC_SVR);
    lapic_wr(LAPIC_SVR, (svr & ~0xFFu) | SVR_ENABLE | 0xFF);        /* enabled, spurious vector 0xFF (trap.c knows it needs no EOI) */

    /* Interrupts the firmware took and never finished: every set bit in the in-service registers gets its end-of-interrupt. */
    int stuck = 0;
    for (int r = 7; r >= 0; r--) {
        for (int guard = 0; guard < 64 && lapic_rd(LAPIC_ISR + 0x10 * (u32)r); guard++) { lapic_wr(LAPIC_EOI, 0); stuck++; }
    }

    /* Local interrupt sources this kernel does not use stay quiet. LINT0 becomes the PIC's wire; LINT1 (NMI) is left alone. */
    lvt_mask(LAPIC_LVT_TIMER);
    lvt_mask(LAPIC_LVT_ERROR);
    if (maxlvt >= 4) lvt_mask(LAPIC_LVT_PERF);
    if (maxlvt >= 5) lvt_mask(LAPIC_LVT_THERM);
    if (maxlvt >= 6) lvt_mask(LAPIC_LVT_CMCI);
    lapic_wr(LAPIC_TIMER_INIT, 0);

    u32 lint0 = lapic_rd(LAPIC_LINT0);
    if ((lint0 & 0x107FF) != LINT_EXTINT) lapic_wr(LAPIC_LINT0, LINT_EXTINT);
    /* LINT1: the NMI input where the MADT says so (SMP phase B: every processor the same way; lapic_ap_setup does it for the others), so that an NMI
     * from the chipset, or QEMU's (which comes in through LINT1 once the APIC is on), reaches this one too. Without such an entry it stays as the
     * firmware left it. */
    u32 me = lapic_id(), uid = 0xFFFFFFFFu, lint1 = lapic_rd(LAPIC_LINT1);
    AcpiLapic ents[64];
    int nents = acpi_lapic_entries(ents, 64);
    for (int i = 0; i < nents && i < 64; i++) if (ents[i].apic_id == me && (ents[i].flags & 1)) uid = ents[i].uid;
    u8 nmi_pin;
    u16 nmi_flags;
    bool nmi = acpi_lapic_nmi(uid, &nmi_pin, &nmi_flags) && nmi_pin == 1;
    if (nmi) lapic_wr(LAPIC_LINT1, 0x400u | ((nmi_flags & 3) == 3 ? (1u << 13) : 0));
    klog("Gensokyo", "local APIC: %s mode, LINT0 was %#x, now ExtINT (the PIC reaches the boot processor); LINT1 was %#x%s%s", g_x2apic ? "x2APIC" : "xAPIC", lint0,
         lint1, nmi ? ", now the NMI input (MADT)" : ", left as it was (no MADT entry names it)",
         stuck ? " (the firmware had left interrupts in service; they were acknowledged)" : "");
    park_other_processors();
    mask_ioapics();
}

/* SMP phase E (irq.c): once the I/O APIC carries the legacy lines, the PIC's wire is masked; it is ExtINT again if they go back to the PIC. */
void lapic_lint0_mask(bool masked) {
    if (g_present) lapic_wr(LAPIC_LINT0, masked ? (LINT_EXTINT | LVT_MASKED) : LINT_EXTINT);
}

/*
 * Takes over the system tick when the PIT's interrupt never arrives. The timer counts the bus clock / 16; its rate is measured
 * against the TSC (udelay) for 10 ms, then it runs periodic at `hz` on `vector`. False if there is no APIC or the count is
 * implausible.
 */
static u64 g_per_10ms;                       /* timer counts (bus clock / 16) in 10 ms, measured once */

static u64 timer_measure(void) {
    if (g_per_10ms) return g_per_10ms;
    lapic_wr(LAPIC_TIMER_DIV, 0x3);                                  /* divide by 16 */
    lapic_wr(LAPIC_LVT_TIMER, LVT_MASKED | LAPIC_TIMER_VECTOR);      /* one-shot, masked: only counting */
    lapic_wr(LAPIC_TIMER_INIT, 0xFFFFFFFFu);
    udelay(10000);
    u32 left = lapic_rd(LAPIC_TIMER_CUR);
    lapic_wr(LAPIC_TIMER_INIT, 0);
    u64 per_10ms = 0xFFFFFFFFull - left;
    if (per_10ms >= 1000) g_per_10ms = per_10ms;
    return g_per_10ms;
}

bool lapic_timer_start(u32 vector, u32 hz) {
    if (!g_present || hz == 0 || hz > 10000) return false;
    u64 per_10ms = timer_measure();
    u64 count = per_10ms * 100 / hz;                                 /* counts per tick */
    if (per_10ms < 1000 || count == 0 || count > 0xFFFFFFFFull) return false;
    lapic_wr(LAPIC_TIMER_DIV, 0x3);
    lapic_wr(LAPIC_LVT_TIMER, LVT_PERIODIC | vector);
    lapic_wr(LAPIC_TIMER_INIT, (u32)count);
    klog("Sakuya", "local APIC timer: %lu counts per 10 ms, ticking every %lu counts", (unsigned long)per_10ms, (unsigned long)count);
    return true;
}

/* SMP phase C: the count of one tick at TIMER_HZ, measured on the boot processor (once; every processor's APIC timer runs from the same clock), for
 * the application processors' own ticks. 0 when there is no APIC or the measurement made no sense. */
u32 lapic_timer_count(void) {
    if (!g_present) return 0;
    u64 per_10ms = timer_measure();
    u64 count = per_10ms * 100 / TIMER_HZ;
    return per_10ms >= 1000 && count && count <= 0xFFFFFFFFull ? (u32)count : 0;
}

/* On an application processor that joins the scheduler (interrupts off): its own timer, periodic, divide by 16, the boot processor's count. */
bool lapic_timer_ap_start(void) {
    if (!g_present || !g_per_10ms) return false;
    u64 count = g_per_10ms * 100 / TIMER_HZ;
    if (!count || count > 0xFFFFFFFFull) return false;
    lapic_wr(LAPIC_TIMER_DIV, 0x3);
    lapic_wr(LAPIC_LVT_TIMER, LVT_PERIODIC | LAPIC_TIMER_VECTOR);
    lapic_wr(LAPIC_TIMER_INIT, (u32)count);
    return true;
}

/*
 * On an application processor (smp.c's ap_main: interrupts off, nothing logged from here): its local APIC is set up like the boot
 * processor's in lapic_virtual_wire, in the same mode (xAPIC or x2APIC) at the same address, so that the register helpers above and the
 * mapping g_lapic work for it too (each processor reaches its own APIC through that window). Unlike the boot processor's, LINT0 is masked:
 * the PIC's wire must reach the boot processor alone. LINT1 is the NMI input when the MADT says that pin carries the NMI (Intel SDM vol. 3A 10.5.1:
 * delivery mode NMI, always edge; active low when the MPS INTI flags say so), masked otherwise; the timer and every other local source stay
 * masked (a parked processor has no tick; one that runs tasks starts its timer later: lapic_timer_ap_start). An INIT leaves the APIC in its power-up state, so nothing is in service; the loop is the boot
 * processor's, kept for an APIC a firmware handed over half used. Returns the APIC id the processor reads in its own ID register.
 */
u32 lapic_ap_setup(int lint1_nmi, u16 nmi_flags) {
    if (!g_present) return (u32)-1;
    u64 base = rdmsr(IA32_APIC_BASE);
    if (!g_x2apic && (base & 0x000FFFFFFFFFF000UL) != g_lapic_phys)
        base = (base & 0xFFFUL) | g_lapic_phys;                     /* (moved by a firmware: back to where the boot processor's window points) */
    if (g_x2apic) {
        if (!(base & APIC_BASE_X2APIC)) {
            if (!(base & APIC_BASE_ENABLE)) wrmsr(IA32_APIC_BASE, base | APIC_BASE_ENABLE);       /* disabled -> xAPIC -> x2APIC (SDM 10.12.5) */
            wrmsr(IA32_APIC_BASE, base | APIC_BASE_ENABLE | APIC_BASE_X2APIC);
        }
    } else {
        if (base & APIC_BASE_X2APIC) {                                                          /* x2APIC -> disabled -> xAPIC */
            base &= ~(APIC_BASE_ENABLE | APIC_BASE_X2APIC);
            wrmsr(IA32_APIC_BASE, base);
        }
        wrmsr(IA32_APIC_BASE, base | APIC_BASE_ENABLE);
    }

    u32 maxlvt = (lapic_rd(LAPIC_VERSION) >> 16) & 0xFF;
    lapic_wr(LAPIC_TPR, 0);
    lapic_wr(LAPIC_SVR, (lapic_rd(LAPIC_SVR) & ~0xFFu) | SVR_ENABLE | 0xFF);
    for (int r = 7; r >= 0; r--)
        for (int guard = 0; guard < 64 && lapic_rd(LAPIC_ISR + 0x10 * (u32)r); guard++) lapic_wr(LAPIC_EOI, 0);
    lapic_wr(LAPIC_TIMER_INIT, 0);
    lapic_wr(LAPIC_LVT_TIMER, LVT_MASKED | LAPIC_TIMER_VECTOR);
    lvt_mask(LAPIC_LVT_ERROR);
    if (maxlvt >= 4) lvt_mask(LAPIC_LVT_PERF);
    if (maxlvt >= 5) lvt_mask(LAPIC_LVT_THERM);
    if (maxlvt >= 6) lvt_mask(LAPIC_LVT_CMCI);
    lapic_wr(LAPIC_LINT0, LVT_MASKED);
    lapic_wr(LAPIC_LINT1, lint1_nmi ? (0x400u | ((nmi_flags & 3) == 3 ? (1u << 13) : 0)) : LVT_MASKED);
    return lapic_id();
}
