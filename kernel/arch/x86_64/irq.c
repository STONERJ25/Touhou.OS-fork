/*
 * Interrupt lines and vectors: the legacy 8259 PIC, the move of the legacy lines to the I/O APIC, the device vectors that MSI and MSI-X use, the
 * counts of /proc/interrupts, and IrqWait, the wait a driver thread uses instead of polling (SMP phase E, docs/SMP.md "Interrupts: the I/O APIC and
 * MSI").
 *
 * The four legacy lines this kernel uses (the PIT on IRQ0, the PS/2 keyboard and mouse on IRQ1 and IRQ12, COM1 on IRQ4) come in through the 8259
 * pair at first, remapped to vectors 32..47 and wired to the boot processor's LINT0 (the "virtual wire", lapic.c), as they always did. Once the PIT
 * has been seen to tick (timer_verify), irq_route_legacy() moves them to the I/O APIC: each line gets a vector from the device range, its global
 * system interrupt and its polarity and trigger mode from the MADT's interrupt source overrides (ACPI 6.5 5.2.12.5: IRQ0 is GSI 2 on QEMU and,
 * presumably, on the Dell; without an override an ISA line is the GSI of its own number, active high and edge triggered), destination CPU 0;
 * then both PICs are masked completely and so is LINT0. If the PIT's tick does not arrive through the I/O APIC within 200 ms, everything goes back
 * to the PIC as it was (a lost tick would stop every sleeper; a log line says so). The ACPI SCI is not routed: it needs AML.
 *
 * MSI and MSI-X messages (kernel/drivers/pci.c) need no controller at all: a device writes the vector straight into CPU 0's local APIC. Both kinds,
 * and the legacy lines on the I/O APIC, take a vector from 0x50..0xEF here (irq_vector_alloc) and come back through irq_vector_dispatch, which
 * counts the interrupt for the CPU it arrived on, sends the local APIC its end-of-interrupt (first for an edge-triggered source, after the handler
 * for a level-triggered one, so that a line still held does not fire again at once) and calls the handler. A handler only acknowledges its device
 * and wakes the driver's thread (IrqWait below); when the CPU was idle it asks for a reschedule on the way out, so the thread runs now and not at
 * the next tick.
 *
 * Switches: "irq=poll" (everything as before phase E: the PIC for the legacy lines, every device polled), "msi=off" (the I/O APIC, but devices
 * polled), "ioapic=off" (the PIC for the legacy lines, MSI for devices).
 */
#include "irq.h"
#include "kernel.h"
#include "cpu.h"
#include "acpi.h"
#include "cmdline.h"
#include "percpu.h"
#include "smp.h"

#define PIC1_CMD  0x20
#define PIC1_DATA 0x21
#define PIC2_CMD  0xA0
#define PIC2_DATA 0xA1

enum { ROUTE_PIC, ROUTE_IOAPIC };

static struct {
    irq_handler_t fn;
    void *ctx;
    u64 count[SMP_MAX_CPUS];            /* per CPU (in phase E every device interrupt goes to CPU 0) */
    int vector;                         /* on the I/O APIC: its vector (0: not routed there) */
    u32 gsi;
    bool level, low;
} g_irq[16];

static u16 g_mask = 0xFFFF;             /* what the drivers asked for (bit set: masked); the PIC's own mask while the PIC carries the lines */
static int g_route = ROUTE_PIC;
static bool g_poll_only, g_msi_off;
static u64 g_pic_stray;                 /* PIC vectors after the move (none expected: the PIC and LINT0 are masked) */

/* ---------------------------------------------------------------- the 8259 pair */

static void pic_write_mask(void) {
    outb(PIC1_DATA, g_mask & 0xFF);
    outb(PIC2_DATA, g_mask >> 8);
}

void pic_init(void) {
    outb(PIC1_CMD, 0x11); io_wait();            /* ICW1: init, expect ICW4 */
    outb(PIC2_CMD, 0x11); io_wait();
    outb(PIC1_DATA, IRQ_VECTOR_BASE); io_wait();        /* ICW2: vector offsets */
    outb(PIC2_DATA, IRQ_VECTOR_BASE + 8); io_wait();
    outb(PIC1_DATA, 4); io_wait();              /* ICW3: slave on IRQ2 */
    outb(PIC2_DATA, 2); io_wait();
    outb(PIC1_DATA, 1); io_wait();              /* ICW4: 8086 mode */
    outb(PIC2_DATA, 1); io_wait();
    g_mask = 0xFFFF & ~(1 << 2);                /* everything masked except the cascade */
    pic_write_mask();
}

static u16 pic_read_isr(void) {
    outb(PIC1_CMD, 0x0B);
    outb(PIC2_CMD, 0x0B);
    return (u16)(inb(PIC2_CMD) << 8 | inb(PIC1_CMD));
}

/* ---------------------------------------------------------------- the lines, on either controller */

void irq_register(int irq, irq_handler_t handler, void *ctx) {
    g_irq[irq].fn = handler;
    g_irq[irq].ctx = ctx;
}

static bool route_line(int irq);

static void apply_mask(int irq) {
    if (g_route == ROUTE_PIC) { pic_write_mask(); return; }
    if (irq == 2) return;                                           /* the cascade is not a line of its own */
    bool masked = (g_mask >> irq) & 1;
    if (!masked && !g_irq[irq].vector && !route_line(irq)) {
        klog("Gensokyo", "irq: IRQ%d cannot be routed through the I/O APIC (GSI %u has no input): it stays masked", irq, g_irq[irq].gsi);
        return;
    }
    if (g_irq[irq].vector) ioapic_mask(g_irq[irq].gsi, masked);
}

void irq_mask(int irq) {
    u64 f = irq_save();
    g_mask |= (u16)(1 << irq);
    apply_mask(irq);
    irq_restore(f);
}

void irq_unmask(int irq) {
    u64 f = irq_save();
    g_mask &= (u16)~(1 << irq);
    apply_mask(irq);
    irq_restore(f);
}

static void count_line(int irq) {
    u32 cpu = this_cpu()->index;
    g_irq[irq].count[cpu < SMP_MAX_CPUS ? cpu : 0]++;
}

/* The idle task was interrupted and the handler may have woken a driver's thread: switch on the way out instead of at the next tick. The idle task
 * has nothing to lose, and pick_next() returns it again when nothing is ready. */
static void wake_from_idle(void) {
    Cpu *c = this_cpu();
    if (c->cur_task == c->idle) c->need_resched = true;
}

void irq_dispatch(int irq, TrapFrame *tf) {
    (void)tf;
    if (g_route == ROUTE_IOAPIC) {                  /* the PIC is masked and off the wire: nothing should come this way; acknowledge it and count it */
        g_pic_stray++;
        if (irq >= 8) outb(PIC2_CMD, 0x20);
        outb(PIC1_CMD, 0x20);
        return;
    }
    if (irq == 7 || irq == 15) {                /* possibly spurious: the ISR bit is clear if so */
        if (!(pic_read_isr() & (1 << irq))) {
            if (irq == 15) outb(PIC1_CMD, 0x20);
            return;
        }
    }
    if (irq >= 8) outb(PIC2_CMD, 0x20);
    outb(PIC1_CMD, 0x20);                       /* EOI first: the handler may end up switching tasks */
    count_line(irq);
    if (g_irq[irq].fn) g_irq[irq].fn(irq, g_irq[irq].ctx);
    wake_from_idle();
}

u64 irq_count(int irq) {
    if (irq < 0 || irq >= 16) return 0;
    u64 n = 0;
    for (int c = 0; c < SMP_MAX_CPUS; c++) n += g_irq[irq].count[c];
    return n;
}

bool irq_ioapic_active(void) { return g_route == ROUTE_IOAPIC; }
bool irq_poll_only(void) { return g_poll_only; }

/* ---------------------------------------------------------------- device vectors */

#define NVEC (IRQ_DEV_LAST - IRQ_DEV_FIRST + 1)

enum { VEC_FREE, VEC_LINE, VEC_DEVICE };

typedef struct {
    u8  kind;
    u8  line;                           /* VEC_LINE: the ISA IRQ */
    irq_vec_handler_t fn;
    void *ctx;
    char name[24];                      /* the driver's name for it ("nvme0", "xhci0", ...) */
    char source[32];                    /* where it comes from ("IO-APIC 2-edge", "PCI-MSI-X 01:00.0-0") */
    u64 count[SMP_MAX_CPUS];
} Vec;

static Vec g_vec[NVEC];
static u64 g_vec_stray;

static Vec *vec_of(u32 v) { return v >= IRQ_DEV_FIRST && v <= IRQ_DEV_LAST ? &g_vec[v - IRQ_DEV_FIRST] : NULL; }

static int vec_take(void) {
    for (int i = 0; i < NVEC; i++) if (g_vec[i].kind == VEC_FREE) return IRQ_DEV_FIRST + i;
    return -1;
}

int irq_vector_alloc(const char *name, const char *source, irq_vec_handler_t fn, void *ctx) {
    if (!fn) return -1;
    u64 f = irq_save();
    int v = vec_take();
    if (v >= 0) {
        Vec *e = vec_of((u32)v);
        memset(e, 0, sizeof *e);
        e->kind = VEC_DEVICE;
        e->fn = fn;
        e->ctx = ctx;
        strlcpy(e->name, name ? name : "?", sizeof e->name);
        strlcpy(e->source, source ? source : "?", sizeof e->source);
    }
    irq_restore(f);
    return v;
}

void irq_vector_free(int vector) {
    Vec *e = vec_of((u32)vector);
    if (!e) return;
    u64 f = irq_save();
    e->kind = VEC_FREE;
    e->fn = NULL;
    e->ctx = NULL;
    irq_restore(f);
}

u64 irq_vector_count(int vector) {
    Vec *e = vec_of((u32)vector);
    if (!e) return 0;
    u64 n = 0;
    for (int c = 0; c < SMP_MAX_CPUS; c++) n += e->count[c];
    return n;
}

void irq_vector_dispatch(u32 v, TrapFrame *tf) {
    (void)tf;
    Vec *e = vec_of(v);
    if (!e || e->kind == VEC_FREE) {                /* a vector nobody owns (a device that kept an old message address?): acknowledged, counted, a few logged */
        if (g_vec_stray++ < 5) klog("Eiki", "irq: interrupt on vector %#x, which no driver owns", v);
        lapic_eoi();
        return;
    }
    u32 cpu = this_cpu()->index;
    e->count[cpu < SMP_MAX_CPUS ? cpu : 0]++;
    if (e->kind == VEC_LINE) {
        int irq = e->line;
        bool level = g_irq[irq].level;
        if (!level) lapic_eoi();
        count_line(irq);
        if (g_irq[irq].fn) g_irq[irq].fn(irq, g_irq[irq].ctx);
        if (level) lapic_eoi();
    } else {
        lapic_eoi();                                /* MSI is always edge triggered */
        e->fn(e->ctx);
    }
    wake_from_idle();
}

/* ---------------------------------------------------------------- the move to the I/O APIC */

static u32 g_dest = 0xFFFFFFFFu;

/* CPU 0's APIC id, read on CPU 0 the first time (every caller in phase E runs there: kmain and the drivers' set-up). */
u32 irq_msi_dest(void) {
    if (g_dest == 0xFFFFFFFFu) g_dest = lapic_present() ? lapic_id() : 0;
    return g_dest;
}

static void read_switches(void);

bool irq_msi_allowed(void) {
    read_switches();
    return !g_poll_only && !g_msi_off && lapic_present();
}

static void read_switches(void) {
    static bool done;
    if (done) return;
    done = true;
    char v[16];
    if (cmdline_value("irq", v, sizeof v) && !strcmp(v, "poll")) g_poll_only = true;
    if (cmdline_value("msi", v, sizeof v) && (!strcmp(v, "off") || !strcmp(v, "0") || !strcmp(v, "no"))) g_msi_off = true;
}

static bool ioapic_off_asked(void) {
    char v[16];
    return cmdline_value("ioapic", v, sizeof v) && (!strcmp(v, "off") || !strcmp(v, "0") || !strcmp(v, "no"));
}

/* The MPS INTI flags of an override (ACPI 6.5 table 5.26): polarity in bits 1:0 (01 high, 11 low, 00 the bus's: high for ISA), trigger in bits
 * 3:2 (01 edge, 11 level, 00 the bus's: edge for ISA). */
static void line_mode(int irq) {
    u32 gsi;
    u16 fl;
    acpi_isa_irq((u8)irq, &gsi, &fl);
    g_irq[irq].gsi = gsi;
    g_irq[irq].low = (fl & 3) == 3;
    g_irq[irq].level = ((fl >> 2) & 3) == 3;
}

/* Gives a line a vector and writes its I/O APIC entry, masked. Interrupts off (the callers hold irq_save). */
static bool route_line(int irq) {
    if (g_irq[irq].vector) return true;
    line_mode(irq);
    if (!ioapic_has_gsi(g_irq[irq].gsi)) return false;
    int v = vec_take();
    if (v < 0) return false;
    Vec *e = vec_of((u32)v);
    memset(e, 0, sizeof *e);
    e->kind = VEC_LINE;
    e->line = (u8)irq;
    static const char *const names[16] = { "timer", "i8042", 0, 0, "serial", 0, 0, 0, "rtc", "acpi", 0, 0, "i8042", 0, 0, 0 };
    strlcpy(e->name, names[irq] ? names[irq] : "isa", sizeof e->name);
    snprintf(e->source, sizeof e->source, "IO-APIC %u-%s", g_irq[irq].gsi, g_irq[irq].level ? "level" : "edge");
    if (!ioapic_route(g_irq[irq].gsi, (u8)v, g_irq[irq].level, g_irq[irq].low, irq_msi_dest(), true)) { e->kind = VEC_FREE; return false; }
    g_irq[irq].vector = v;
    return true;
}

static void unroute_all(void) {
    for (int irq = 0; irq < 16; irq++) {
        if (!g_irq[irq].vector) continue;
        ioapic_mask(g_irq[irq].gsi, true);
        vec_of((u32)g_irq[irq].vector)->kind = VEC_FREE;
        g_irq[irq].vector = 0;
    }
}

static void back_to_pic(void) {
    u64 f = irq_save();
    unroute_all();
    g_route = ROUTE_PIC;
    lapic_lint0_mask(false);
    pic_write_mask();
    irq_restore(f);
}

void irq_route_legacy(void) {
    read_switches();
    if (g_poll_only) { klog("Gensokyo", "irq: irq=poll: the legacy lines stay on the 8259 PIC and every device is polled (as before SMP phase E)"); return; }
    if (ioapic_off_asked()) { klog("Gensokyo", "irq: ioapic=off: the legacy lines stay on the 8259 PIC%s", g_msi_off ? "" : " (MSI still used)"); return; }
    if (!lapic_present()) { klog("Gensokyo", "irq: no local APIC: the legacy lines stay on the 8259 PIC and devices are polled"); return; }
    if (ioapic_init() <= 0) { klog("Gensokyo", "irq: no I/O APIC answers: the legacy lines stay on the 8259 PIC"); return; }

    static const int lines[] = { 0, 1, 4, 12 };
    u64 f = irq_save();
    bool ok = true;
    for (size_t i = 0; i < ARRAY_SIZE(lines) && ok; i++) ok = route_line(lines[i]);
    for (int irq = 0; irq < 16 && ok; irq++)                        /* and any other line a driver has asked for */
        if (irq != 2 && !((g_mask >> irq) & 1)) ok = route_line(irq);
    if (!ok) {
        unroute_all();
        irq_restore(f);
        klog("Gensokyo", "irq: the I/O APIC has no input for one of the legacy lines (IRQ0 -> GSI %u): they stay on the 8259 PIC", g_irq[0].gsi);
        return;
    }
    outb(PIC1_DATA, 0xFF);                                          /* both PICs silent, and off the boot processor's wire */
    outb(PIC2_DATA, 0xFF);
    lapic_lint0_mask(true);
    g_route = ROUTE_IOAPIC;
    for (int irq = 0; irq < 16; irq++)
        if (g_irq[irq].vector && !((g_mask >> irq) & 1)) ioapic_mask(g_irq[irq].gsi, false);
    irq_restore(f);

    /* The tick decides whether anything sleeps and wakes again: when the PIT is the tick, it must arrive through the new route. */
    bool pit = !timer_is_lapic() && !((g_mask >> 0) & 1);
    if (pit) {
        u64 c0 = irq_count(0);
        for (int i = 0; i < 400 && irq_count(0) == c0; i++) udelay(500);
        if (irq_count(0) == c0) {
            int v0 = g_irq[0].vector;
            back_to_pic();
            klog("Gensokyo", "irq: the PIT's tick did not arrive through the I/O APIC (GSI %u, vector %#x) within 200 ms: the legacy lines are back on the 8259 PIC",
                 g_irq[0].gsi, v0);
            return;
        }
    }
    char lst[160];
    size_t n = 0;
    lst[0] = 0;
    for (size_t i = 0; i < ARRAY_SIZE(lines); i++) {
        int irq = lines[i];
        n += (size_t)snprintf(lst + n, sizeof lst - n, "%sIRQ%d->GSI %u %s%s vector %#x%s", i ? ", " : "", irq, g_irq[irq].gsi, g_irq[irq].level ? "level" : "edge",
                              g_irq[irq].low ? "/low" : "", g_irq[irq].vector, ((g_mask >> irq) & 1) ? " (masked)" : "");
        if (n >= sizeof lst) n = sizeof lst - 1;
    }
    klog("Gensokyo", "irq: the legacy lines go through the I/O APIC to CPU 0 (APIC %u): %s; the 8259 PICs and LINT0 are masked%s", irq_msi_dest(), lst,
         pit ? ", the PIT ticks through it" : "");
}

/* ---------------------------------------------------------------- IrqWait */

void irqwait_init(IrqWait *w) {
    w->seq = 0;
    w->posts = 0;
    wq_init(&w->wq);
}

/* A driver thread that was waiting for its device runs on the way out of the interrupt, also when a busy task had the CPU: it only looks at its
 * device, takes the completion and goes back to sleep or returns to its caller, and without this it would wait for the rest of the busy task's
 * slice (up to 10 ms: an NVMe read behind a checksum loop took 20). The busy task gets a whole slice again when it next runs. */
void irqwait_post(IrqWait *w) {
    u64 f = irq_save();
    __atomic_add_fetch(&w->seq, 1, __ATOMIC_RELEASE);
    w->posts++;
    if (w->wq.head) {
        wq_wake_all(&w->wq);
        this_cpu()->need_resched = true;
    }
    irq_restore(f);
}

bool irqwait_sleep(IrqWait *w, u32 seen, u64 ms) {
    u64 f = irq_save();
    if (__atomic_load_n(&w->seq, __ATOMIC_ACQUIRE) == seen && ms) wq_block_timeout(&w->wq, ms);
    bool posted = __atomic_load_n(&w->seq, __ATOMIC_ACQUIRE) != seen;
    irq_restore(f);
    return posted;
}

/* ---------------------------------------------------------------- /proc/interrupts */

/* Linux's layout (a header of CPU columns, one row per line or vector with a count per CPU, the controller, the source and the name), with the vector
 * in a column of its own: "  0:  1234  0  IO-APIC 2-edge  0x50  timer". Rows that never fired and own nothing are left out. */
size_t irq_proc_interrupts(char *b, size_t cap) {
    int ncpu = smp_cpu_count();
    if (ncpu < 1) ncpu = 1;
    if (ncpu > SMP_MAX_CPUS) ncpu = SMP_MAX_CPUS;
    size_t n = 0;
    #define OUT(...) do { if (n < cap) { int _w = snprintf(b + n, cap - n, __VA_ARGS__); n += _w > 0 ? (size_t)_w : 0; if (n > cap) n = cap; } } while (0)
    OUT("    ");
    for (int c = 0; c < ncpu; c++) OUT("       CPU%-2d", c);
    OUT("\n");
    for (int irq = 0; irq < 16; irq++) {
        if (irq_count(irq) == 0 && !g_irq[irq].fn) continue;
        if (g_irq[irq].vector) continue;                            /* listed with its vector below */
        OUT("%3d:", irq);
        for (int c = 0; c < ncpu; c++) OUT(" %11lu", (unsigned long)g_irq[irq].count[c]);
        OUT("  XT-PIC     %-22s %#4x  %s\n", "8259", IRQ_VECTOR_BASE + irq, irq == 0 ? "timer" : irq == 1 || irq == 12 ? "i8042" : irq == 4 ? "serial" : "isa");
    }
    for (int i = 0; i < NVEC; i++) {
        Vec *e = &g_vec[i];
        if (e->kind == VEC_FREE) continue;
        if (e->kind == VEC_LINE) OUT("%3d:", e->line);
        else OUT("%3d:", IRQ_DEV_FIRST + i);
        for (int c = 0; c < ncpu; c++) OUT(" %11lu", (unsigned long)e->count[c]);
        const char *ctl = e->kind == VEC_LINE ? "IO-APIC" : !strncmp(e->source, "PCI-MSI-X", 9) ? "PCI-MSI-X" : "PCI-MSI";
        const char *src = e->source;
        if (!strncmp(src, ctl, strlen(ctl))) src += strlen(ctl);
        while (*src == ' ') src++;
        OUT("  %-10s %-22s %#4x  %s\n", ctl, src, IRQ_DEV_FIRST + i, e->name);
    }
    if (timer_is_lapic()) {
        OUT("LOC:");
        for (int c = 0; c < ncpu; c++) OUT(" %11lu", (unsigned long)(c == 0 ? timer_ticks() : 0));
        OUT("  Local timer interrupts (CPU 0's tick: the PIT is silent)\n");
    }
    OUT("ERR: %11lu  vectors 0x50-0xef that no driver owns\n", (unsigned long)g_vec_stray);
    OUT("PIC: %11lu  8259 interrupts after the move to the I/O APIC\n", (unsigned long)g_pic_stray);
    OUT("route: %s\n", g_route == ROUTE_IOAPIC ? "ioapic (the legacy lines through the I/O APIC, the 8259 PICs and LINT0 masked)"
                                               : g_poll_only ? "pic (irq=poll: devices polled)" : "pic (the legacy lines through the 8259 PIC and LINT0)");
    OUT("msi: %s\n", irq_msi_allowed() ? "on" : g_poll_only ? "off (irq=poll)" : g_msi_off ? "off (msi=off)" : "off (no local APIC)");
    if (n < cap) n += ioapic_describe(b + n, cap - n);
    #undef OUT
    return n < cap ? n : cap;
}

/* ---------------------------------------------------------------- self test */

static int g_st_hits;
static void st_handler(void *ctx) { (void)ctx; g_st_hits++; }

/* "selftest": the allocator hands out the device range and takes vectors back; a vector given to a handler and raised by a self IPI arrives, is
 * counted and acknowledged; IrqWait neither loses a post made before the sleep nor sleeps past its timeout; the I/O APIC's entries read back. */
int irq_selftest(void) {
    int fails = 0;
    #define QCHECK(c) do { if (!(c)) { fails++; printk("  FAIL irq.c:%d: %s\n", __LINE__, #c); } } while (0)
    read_switches();
    int v = irq_vector_alloc("selftest", "self IPI", st_handler, NULL);
    QCHECK(v >= IRQ_DEV_FIRST && v <= IRQ_DEV_LAST);
    int w = irq_vector_alloc("selftest2", "self IPI", st_handler, NULL);
    QCHECK(w > v);
    if (v >= 0 && lapic_present()) {
        g_st_hits = 0;
        u64 before = irq_vector_count(v);
        QCHECK(lapic_send_ipi(lapic_id(), (1u << 14) | (u32)v));    /* fixed delivery to itself, level "assert": the same path a device's message takes */
        for (int i = 0; i < 1000 && !g_st_hits; i++) udelay(10);
        QCHECK(g_st_hits == 1);
        QCHECK(irq_vector_count(v) == before + 1);
    }
    irq_vector_free(w);
    irq_vector_free(v);
    QCHECK(irq_vector_alloc("selftest3", "-", st_handler, NULL) == v);      /* the lowest free one again */
    irq_vector_free(v);
    QCHECK(irq_vector_alloc("nofn", "-", NULL, NULL) == -1);

    IrqWait iw;
    irqwait_init(&iw);
    u32 seen = irqwait_seq(&iw);
    irqwait_post(&iw);                                              /* before the sleep: must not be lost */
    u64 t0 = uptime_ms();
    QCHECK(irqwait_sleep(&iw, seen, 1000));
    QCHECK(uptime_ms() - t0 < 100);
    seen = irqwait_seq(&iw);
    t0 = uptime_ms();
    QCHECK(!irqwait_sleep(&iw, seen, 20));                          /* nobody posts: the safety net ends it */
    QCHECK(uptime_ms() - t0 >= 19);
    fails += ioapic_selftest();
    #undef QCHECK
    klog("selftest", "irq: vectors %#x.., self IPI, IrqWait: %s", IRQ_DEV_FIRST, fails ? "FAIL" : "ok");
    return fails;
}
