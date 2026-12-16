/*
 * The I/O APIC (SMP phase E, docs/SMP.md "Interrupts: the I/O APIC and MSI").
 *
 * An I/O APIC turns interrupt lines into messages for the local APICs: each of its inputs (a global system interrupt, GSI, numbered from the base
 * the MADT gives the chip) has a 64-bit redirection entry that says which vector, how it is delivered, to which processor, the line's polarity
 * and trigger mode, and whether it is masked. This kernel routes the four legacy lines through it (irq.c, irq_route_legacy) and nothing else: a
 * PCI device's INTx line would need the firmware's _PRT routing, which is AML, and every device this kernel drives by interrupt has MSI, which
 * never touches the I/O APIC.
 *
 * Written from the Intel 82093AA I/O APIC datasheet (the register window: IOREGSEL at offset 0, IOWIN at offset 10h; IOAPICID 00h, IOAPICVER 01h
 * with the highest redirection entry in bits 23:16, IOREDTBL 10h + 2n with the low dword first; the entry's fields: vector 7:0, delivery mode
 * 10:8, destination mode 11, delivery status 12, polarity 13, remote IRR 14, trigger mode 15, mask 16, destination 63:56) and the ACPI 6.5 MADT
 * (5.2.12.3 the I/O APIC structure: id, address, GSI base). The PCH's I/O APIC of the Dell (Intel 200-series PCH, 120 inputs) and QEMU's (24)
 * follow the same layout.
 *
 * The window is two registers, so an access is a select and then a read or write: every access here runs inside irq_save(), which on this
 * kernel is also Giant (docs/SMP.md "Locks"), so two processors cannot interleave their selects.
 */
#include "kernel.h"
#include "cpu.h"
#include "mm.h"
#include "acpi.h"
#include "irq.h"

#define IOREGSEL        0x00
#define IOWIN           0x10
#define IOAPIC_ID       0x00
#define IOAPIC_VER      0x01
#define IOREDTBL(n)     (0x10u + 2u * (n))

#define RTE_MASKED      (1u << 16)
#define RTE_LEVEL       (1u << 15)
#define RTE_REMOTE_IRR  (1u << 14)
#define RTE_LOW         (1u << 13)
#define RTE_PENDING     (1u << 12)

#define MAX_IOAPICS 8

typedef struct {
    volatile u32 *mmio;
    u32 phys, gsi_base, inputs;
    u8  id;
} IoApic;

static IoApic g_io[MAX_IOAPICS];
static int g_nio = -1;                  /* -1: not looked at yet */

static u32 io_rd(const IoApic *a, u32 reg) {
    a->mmio[IOREGSEL / 4] = reg;
    return a->mmio[IOWIN / 4];
}

static void io_wr(const IoApic *a, u32 reg, u32 v) {
    a->mmio[IOREGSEL / 4] = reg;
    a->mmio[IOWIN / 4] = v;
}

/* Maps every I/O APIC the MADT lists (once) and reads how many inputs each has. A window that reads all ones or zero has nothing behind it and is
 * left out. Returns how many answer. */
int ioapic_init(void) {
    if (g_nio >= 0) return g_nio;
    g_nio = 0;
    u8 id;
    u32 addr, base;
    for (int i = 0; g_nio < MAX_IOAPICS && acpi_ioapic_info(i, &id, &addr, &base); i++) {
        volatile u32 *m = ioremap(addr, 0x1000, PTE_PCD);
        if (!m) continue;
        IoApic *a = &g_io[g_nio];
        a->mmio = m;
        u64 f = irq_save();
        u32 ver = io_rd(a, IOAPIC_VER);
        irq_restore(f);
        if (ver == 0xFFFFFFFFu || ver == 0) continue;
        a->phys = addr;
        a->gsi_base = base;
        a->inputs = ((ver >> 16) & 0xFF) + 1;
        a->id = id;
        g_nio++;
    }
    return g_nio;
}

static IoApic *chip_of(u32 gsi, u32 *pin) {
    for (int i = 0; i < g_nio; i++) {
        IoApic *a = &g_io[i];
        if (gsi >= a->gsi_base && gsi < a->gsi_base + a->inputs) { *pin = gsi - a->gsi_base; return a; }
    }
    return NULL;
}

bool ioapic_has_gsi(u32 gsi) {
    u32 pin;
    return ioapic_init() > 0 && chip_of(gsi, &pin) != NULL;
}

/* Programs the entry of `gsi`: fixed delivery of `vector` to the processor with APIC id `dest` (physical destination mode), the trigger mode and
 * polarity given, masked or not. The entry is masked while it changes (the high dword first, then the low one with the mask as asked), so the
 * line never fires into half an entry. False if no I/O APIC has that input. */
bool ioapic_route(u32 gsi, u8 vector, bool level, bool active_low, u32 dest, bool masked) {
    u32 pin;
    if (ioapic_init() <= 0) return false;
    IoApic *a = chip_of(gsi, &pin);
    if (!a) return false;
    u32 lo = vector | (level ? RTE_LEVEL : 0) | (active_low ? RTE_LOW : 0);
    u64 f = irq_save();
    io_wr(a, IOREDTBL(pin), io_rd(a, IOREDTBL(pin)) | RTE_MASKED);
    io_wr(a, IOREDTBL(pin) + 1, (dest & 0xFF) << 24);
    io_wr(a, IOREDTBL(pin), lo | (masked ? RTE_MASKED : 0));
    irq_restore(f);
    return true;
}

void ioapic_mask(u32 gsi, bool masked) {
    u32 pin;
    if (ioapic_init() <= 0) return;
    IoApic *a = chip_of(gsi, &pin);
    if (!a) return;
    u64 f = irq_save();
    u32 lo = io_rd(a, IOREDTBL(pin));
    io_wr(a, IOREDTBL(pin), masked ? lo | RTE_MASKED : lo & ~RTE_MASKED);
    irq_restore(f);
}

/* The whole entry (high dword in bits 63:32), ~0 if there is no such input: for /proc/interrupts and the tests. */
u64 ioapic_entry(u32 gsi) {
    u32 pin;
    if (ioapic_init() <= 0) return ~0ull;
    IoApic *a = chip_of(gsi, &pin);
    if (!a) return ~0ull;
    u64 f = irq_save();
    u64 v = io_rd(a, IOREDTBL(pin)) | (u64)io_rd(a, IOREDTBL(pin) + 1) << 32;
    irq_restore(f);
    return v;
}

/* One line per chip and one per unmasked input, for /proc/interrupts' tail ("IO-APIC 0 id 0 at 0xfec00000: GSI 0-23"). */
size_t ioapic_describe(char *b, size_t cap) {
    size_t n = 0;
    u32 listed[MAX_IOAPICS];
    if (ioapic_init() <= 0) return (size_t)snprintf(b, cap, "IO-APIC: none answers (the MADT lists %d)\n", acpi_ioapics(listed, MAX_IOAPICS));
    for (int i = 0; i < g_nio && n + 120 < cap; i++) {
        IoApic *a = &g_io[i];
        u64 f = irq_save();
        u32 idreg = io_rd(a, IOAPIC_ID), ver = io_rd(a, IOAPIC_VER);
        irq_restore(f);
        int live = 0;
        for (u32 p = 0; p < a->inputs; p++) if (!(ioapic_entry(a->gsi_base + p) & RTE_MASKED)) live++;
        n += (size_t)snprintf(b + n, cap - n, "IO-APIC %d: id %u (register %u) version %#x at %#x, GSI %u-%u, %d unmasked\n", i, a->id, (idreg >> 24) & 0xF,
                              ver & 0xFF, a->phys, a->gsi_base, a->gsi_base + a->inputs - 1, live);
    }
    return n;
}

/* "selftest": an entry written masked reads back as written (vector, trigger, polarity, destination) and the mask bit moves alone; the input is the
 * highest one of the first chip, which no legacy line uses, and it is left masked with vector 0 as it was found. */
int ioapic_selftest(void) {
    int fails = 0;
    if (ioapic_init() <= 0) { klog("selftest", "ioapic: no I/O APIC answers, skipped"); return 0; }
    IoApic *a = &g_io[0];
    u32 gsi = a->gsi_base + a->inputs - 1;
    u64 before = ioapic_entry(gsi);
    #define ICHECK(c) do { if (!(c)) { fails++; printk("  FAIL ioapic.c:%d: %s\n", __LINE__, #c); } } while (0)
    ICHECK(ioapic_route(gsi, 0xE7, true, true, 0x01, true));
    u64 e = ioapic_entry(gsi);
    ICHECK((e & 0xFF) == 0xE7);
    ICHECK((e & RTE_LEVEL) && (e & RTE_LOW) && (e & RTE_MASKED));
    ICHECK(((e >> 56) & 0xFF) == 0x01);
    ICHECK(((e >> 8) & 7) == 0 && !(e & (1u << 11)));      /* fixed delivery, physical destination */
    ioapic_mask(gsi, true);
    ICHECK(ioapic_entry(gsi) == e);
    ICHECK(!ioapic_route(0xFFFFFF, 0x60, false, false, 0, true));   /* no chip has that input */
    ICHECK(ioapic_route(gsi, 0, false, false, 0, true));
    ICHECK((ioapic_entry(gsi) & 0x1FFFF) == RTE_MASKED);
    #undef ICHECK
    klog("selftest", "ioapic: %d chip%s, GSI %u written and read back (entry was %#lx): %s", g_nio, g_nio == 1 ? "" : "s", gsi, (unsigned long)before,
         fails ? "FAIL" : "ok");
    return fails;
}
