/*
 * The system tick, the TSC and the uptime clock.
 *
 * The tick is the 8254 PIT (IRQ0 through the 8259 PIC). The TSC rate is measured against the PIT's own counter (channel 2),
 * with the ACPI power-management timer as a second reference and the "@ 3.40GHz" in the CPU's brand string as a third; none
 * of them may be allowed to hang the boot, because on a PC there is no way to see where it stopped: every wait here is bounded.
 *
 * If the PIT's interrupt never reaches the CPU (a chipset without the legacy timer, an interrupt route the firmware left
 * different from what the 8259 expects) the boot would freeze at the first sleep. timer_verify() notices, and the local APIC
 * timer takes over as the tick. QEMU's `-machine q35,pit=off` is that situation.
 *
 * The uptime (uptime_ns, uptime_ms: what every sleep, timeout and time stamp counts in) is read from the TSC since 2026-11-29. It used to be
 * the number of ticks, and a tick that never arrived was time the machine never saw. Real hardware loses none, but QEMU without acceleration
 * delivers the PIT's interrupts only as often as its own main loop wakes up: on 2026-11-29 a guest on Windows kept one tick in ten, and still
 * about two in three once QEMU had its 1 ms timer back (docs/POWER_AND_TIME.md, "The system tick and the TSC"). Now the tick only decides when
 * sleepers are looked at; a late one finds the right time and wakes everybody whose deadline has passed.
 *
 * The rate the clock uses is the one measured at boot, then refined by the ACPI PM timer, a free-running 3.579545 MHz counter that cannot lose
 * counts: in segments of 1, 2, 4 ... 256 seconds the TSC is measured against it, every finished segment refines the rate (from the boot
 * measurement's tens of parts per million to well under one), and a segment whose rate is more than 2 % away from the one in use hands the uptime
 * back to the tick count for good (a TSC that changes its rate with the CPU's clock: CPUs older than about 2008). Without a PM timer the TSC is
 * used only when the CPU says it is invariant (CPUID 0x80000007, EDX bit 8); without a measured rate (only the brand string, or nothing) not at
 * all. "clock=ticks" on the kernel command line keeps the tick count from the start. /proc/clock shows which clock runs, its rate, the watch
 * and how many ticks arrived against how many should have.
 *
 * The clock's fields change only on CPU 0, with interrupts off (in its tick, or before interrupts are on), inside a sequence count (SMP phase B,
 * kernel/include/seqcount.h): a reader on any CPU reads them without turning anything off and reads again if a change was under way, so it
 * never sees half an update. Code that runs inside a change (the tick's own watch) reads them directly.
 */
#include "irq.h"
#include "kernel.h"
#include "cpu.h"
#include "cpuinfo.h"
#include "task.h"
#include "input.h"
#include "acpi.h"
#include "cmdline.h"
#include "vfs.h"
#include "initcall.h"
#include "seqcount.h"

#define PIT_CH0  0x40
#define PIT_CMD  0x43
#define PIT_FREQ 1193182UL
#define ACPI_TIMER_HZ 3579545ULL
#define SPIN_LIMIT 3000000              /* port reads before a calibration gives up (each is about a microsecond on a PC) */
#define NS_PER_TICK (1000000000ULL / TIMER_HZ)
#define WATCH_STEP_DIV 4                /* the PM timer is read at most every 1/4 s of TSC time (one port read or three) */
#define WATCH_SEG_MAX (256 * ACPI_TIMER_HZ)
#define WATCH_SUM_MAX (1ULL << 40)      /* PM counts (3.5 days) after which the refined rate stays as it is (and muldiv cannot overflow) */
#define WATCH_LIMIT_PPM 20000           /* a segment 2 % away from the rate in use: the TSC does not keep one rate */

static volatile u64 g_ticks;
static u64 g_tsc_per_us = 2000;         /* MHz; refined by calibration */
static u64 g_tsc_hz;                    /* the boot measurement in Hz (0: none) */
static const char *g_tsc_how = "assumed";
static bool g_tick_lapic;               /* the local APIC timer is the tick (the PIT never answered) */
static u32 g_pit_divisor = 1;
static u64 g_irq_on_ns;                 /* the uptime when interrupts came on (timer_verify): ticks are due from then (the TSC counts the start before it, no tick can) */

/* The uptime clock. */
static struct {
    bool tsc;                           /* the uptime counts the TSC; otherwise the ticks */
    u64 tsc0, ns0;                      /* TSC: the uptime was ns0 when the TSC read tsc0 */
    u64 ticks0;                         /* ticks: the uptime was ns0 at tick number ticks0 */
    u64 mult;                           /* nanoseconds per TSC count, 32.32 fixed point */
    u64 hz;                             /* the TSC rate in use */
    const char *why;                    /* ticks: why */
} C = { .why = "the timer is not set up yet" };
static SeqCount g_clock_seq;            /* around every change of C (CPU 0 only, interrupts off) */

/* The ACPI PM timer's watch over the TSC. */
static struct {
    bool on;
    u16 port;
    u32 mask;                           /* 24 or 32 bits */
    u32 pm_last;
    u64 tsc_last;
    u64 seg_pm, seg_tsc, seg_goal;      /* the segment being measured and the PM counts it needs */
    u64 sum_pm, sum_tsc;                /* every finished segment together: the rate the clock adopts */
    u32 segments, restarts;
    u64 last_seg_ms;
    s64 last_seg_ppm;                   /* the last segment's rate against the rate in use before it */
} W;

u64 timer_ticks(void) { return g_ticks; }

/* (a * m) >> 32 for a 32.32 fixed-point m, without a 128-bit type (the in-OS compiler has none): the four 32-bit partial products. */
static u64 mul_shr32(u64 a, u64 m) {
    u64 ah = a >> 32, al = a & 0xFFFFFFFFu, mh = m >> 32, ml = m & 0xFFFFFFFFu;
    return ((ah * mh) << 32) + ah * ml + al * mh + ((al * ml) >> 32);
}

/* a * b / c when a * b may not fit in 64 bits; needs c * b to fit */
static u64 muldiv(u64 a, u64 b, u64 c) { return a / c * b + a % c * b / c; }

static u64 mult_of(u64 hz) { return (1000000000ULL << 32) / hz; }

static u64 clock_ns_locked(void) {
    if (C.tsc) {
        u64 now = rdtsc();
        return C.ns0 + mul_shr32(now > C.tsc0 ? now - C.tsc0 : 0, C.mult);
    }
    return C.ns0 + (g_ticks - C.ticks0) * NS_PER_TICK;
}

u64 uptime_ns(void) {
    u32 seq;
    u64 v;
    do {
        seq = seq_read_begin(&g_clock_seq);
        v = clock_ns_locked();
    } while (seq_read_retry(&g_clock_seq, seq));
    return v;
}

u64 uptime_ms(void) { return uptime_ns() / 1000000; }

/* The uptime in milliseconds rounded UP: the base of a deadline that a program asked for. The checks compare the rounded-down uptime with the deadline, so
 * a sleep of N ms that starts 0.9 ms into a millisecond ends no earlier than N ms later by the nanosecond clocks; from the rounded-down uptime it ended up to a
 * millisecond early (the ShrineC session measured nanosleep(5 ms) returning after 4.49 ms on 2026-11-30, POSIX says never less than asked). */
u64 uptime_ms_ceil(void) { return (uptime_ns() + 999999) / 1000000; }

/* A new rate from now on: the uptime goes on from where it is, only its slope changes. Interrupts are off. */
static void clock_rebase(u64 hz) {
    seq_write_begin(&g_clock_seq);
    u64 now = rdtsc();
    C.ns0 += mul_shr32(now > C.tsc0 ? now - C.tsc0 : 0, C.mult);
    C.tsc0 = now;
    C.hz = hz;
    C.mult = mult_of(hz);
    seq_write_end(&g_clock_seq);
}

/* The tick count again, from the uptime the TSC had reached. Interrupts are off. */
static void clock_to_ticks(const char *why) {
    seq_write_begin(&g_clock_seq);
    C.ns0 = clock_ns_locked();
    C.ticks0 = g_ticks;
    C.tsc = false;
    C.why = why;
    seq_write_end(&g_clock_seq);
    W.on = false;
}

/* Two reads a moment apart that agree: some old chipsets' PM counters return a wrong value now and then while they count. */
static u32 pm_read(void) {
    u32 a = inl(W.port) & W.mask, b = inl(W.port) & W.mask;
    if (((b - a) & W.mask) < 256) return b;
    return inl(W.port) & W.mask;
}

/* From the tick, interrupts off: measure the TSC against the PM timer and refine the clock's rate, or stop believing the TSC. */
static void clock_watch(void) {
    u64 now = rdtsc(), dt = now - W.tsc_last;
    if (dt < C.hz / WATCH_STEP_DIV) return;
    u32 pm = pm_read();
    u32 dpm = (pm - W.pm_last) & W.mask;
    W.pm_last = pm;
    W.tsc_last = now;
    if (muldiv(dt, ACPI_TIMER_HZ, C.hz) > W.mask / 2) {            /* a gap the counter cannot span (it wraps every 4.7 s at 24 bits): the machine was stopped by its host, */
        W.seg_pm = W.seg_tsc = 0;                                   /* or interrupts were off for seconds; what was measured of this segment is dropped */
        W.restarts++;
        return;
    }
    W.seg_pm += dpm;
    W.seg_tsc += dt;
    if (W.seg_pm < W.seg_goal) return;
    bool absurd = W.seg_tsc / W.seg_pm > 10000;                     /* over 35 GHz: a PM timer that hardly counts (and muldiv would overflow) */
    u64 seg_hz = absurd ? ~0ULL : muldiv(W.seg_tsc, ACPI_TIMER_HZ, W.seg_pm);
    u64 diff = seg_hz > C.hz ? seg_hz - C.hz : C.hz - seg_hz;
    W.last_seg_ppm = diff >= C.hz ? (seg_hz >= C.hz ? 1000000 : -1000000) : (s64)(diff * 1000000 / C.hz) * (seg_hz >= C.hz ? 1 : -1);
    W.last_seg_ms = W.seg_pm * 1000 / ACPI_TIMER_HZ;
    W.segments++;
    if (absurd || diff > C.hz / (1000000 / WATCH_LIMIT_PPM)) {
        clock_to_ticks("the ACPI PM timer found the TSC changing its rate");
        klog("Sakuya", "the TSC counted %lu.%03lu MHz over the last %lu ms against the ACPI PM timer, %ld ppm away from %lu.%03lu MHz: it does not keep one rate, "
                       "and the uptime counts the ticks from now on", (unsigned long)(seg_hz / 1000000), (unsigned long)(seg_hz / 1000 % 1000),
             (unsigned long)W.last_seg_ms, (long)W.last_seg_ppm, (unsigned long)(C.hz / 1000000), (unsigned long)(C.hz / 1000 % 1000));
        return;
    }
    if (W.sum_pm < WATCH_SUM_MAX) {
        W.sum_pm += W.seg_pm;
        W.sum_tsc += W.seg_tsc;
        clock_rebase(muldiv(W.sum_tsc, ACPI_TIMER_HZ, W.sum_pm));
    }
    W.seg_pm = W.seg_tsc = 0;
    if (W.seg_goal < WATCH_SEG_MAX) W.seg_goal *= 2;
}

/* How many ticks of CPU time this tick stands for: the time since the previous tick in whole ticks, as the uptime clock measured it (the fraction carried to
 * the next one, so the sum is exact). Always one when the uptime counts the ticks. When QEMU drops ticks the task that was running is charged for the ones that
 * never came, so the CPU-time clocks, times(), getrusage and the virtual and profiling timers keep pace with the real-time clocks: linux_rt_timers_match_linux
 * caught a thread that computed for 200 ms by CLOCK_MONOTONIC being charged far less (2026-11-30). A gap over a second (a machine its host stopped) counts as one. */
static u64 g_tick_last_ns, g_tick_carry_ns;

static u32 tick_charge(void) {
    if (!C.tsc) return 1;
    u64 now = clock_ns_locked();
    if (!g_tick_last_ns || now < g_tick_last_ns) { g_tick_last_ns = now; return 1; }
    u64 d = now - g_tick_last_ns + g_tick_carry_ns;
    g_tick_last_ns = now;
    if (d > 1000000000ULL) { g_tick_carry_ns = 0; return 1; }
    u64 n = d / NS_PER_TICK;
    g_tick_carry_ns = d - n * NS_PER_TICK;
    return (u32)n;
}

static void tick(void) {
    if (W.on) clock_watch();
    u32 charge = tick_charge();
    g_ticks++;
    input_tick();
    sched_tick(charge);
}

static void timer_irq(int irq, void *ctx) {
    (void)irq; (void)ctx;
    tick();
}

/* Entry from trap.c for LAPIC_TIMER_VECTOR. The end-of-interrupt comes first: the handler may end up switching tasks. */
void lapic_timer_irq(void) {
    lapic_eoi();
    tick();
}

/* Measure the TSC against the PIT's own counter: channel 2 in mode 0 with the speaker gate, 20 ms. Returns Hz, or 0 if the PIT
 * is missing (OUT2 never rises) or the answer is nonsense (OUT2 already high: no 8254 behind the port). In mode 0 OUT2 rises N + 1
 * clock pulses after the count N is written, and the first pulse comes up to one period after the write: N + 1/2 periods on average. */
static u64 tsc_hz_pit(void) {
    u16 count = (u16)(PIT_FREQ / 50);
    u8 gate = inb(0x61);
    outb(0x61, (gate & ~0x02) | 0x01);              /* gate on, speaker off */
    outb(PIT_CMD, 0xB0);                            /* ch2, lobyte/hibyte, mode 0 */
    outb(0x42, count & 0xFF);
    outb(0x42, count >> 8);
    u64 t0 = rdtsc();
    int spins = 0;
    while (!(inb(0x61) & 0x20) && spins < SPIN_LIMIT) spins++;     /* OUT2 goes high at terminal count */
    u64 t1 = rdtsc();
    outb(0x61, gate);
    if (spins >= SPIN_LIMIT) return 0;
    u64 hz = (t1 - t0) * 2 * PIT_FREQ / (2 * (u64)count + 1);
    return hz >= 100000000ULL && hz <= 20000000000ULL ? hz : 0;
}

/* The ACPI power-management timer: 3.579545 MHz, 24 or 32 bits, present on every ACPI PC. Read for 20 ms. Returns Hz or 0. */
static u64 tsc_hz_acpi_timer(void) {
    u16 port;
    bool wide;
    if (!acpi_pm_timer(&port, &wide)) return 0;
    u32 mask = wide ? 0xFFFFFFFFu : 0x00FFFFFFu;
    u32 start = inl(port) & mask, now = start;
    u64 want = ACPI_TIMER_HZ / 50;
    u64 t0 = rdtsc();
    int spins = 0;
    while (((now - start) & mask) < want && spins < SPIN_LIMIT) { now = inl(port) & mask; spins++; }
    u64 t1 = rdtsc();
    u64 ticks = (now - start) & mask;
    if (spins >= SPIN_LIMIT || ticks < want) return 0;
    u64 hz = (t1 - t0) * ACPI_TIMER_HZ / ticks;
    return hz >= 100000000ULL && hz <= 20000000000ULL ? hz : 0;
}

static bool close_enough(u32 a, u32 b) {            /* within 25 % */
    u32 d = a > b ? a - b : b - a;
    return (u64)d * 4 <= b;
}

static void calibrate_tsc(void) {
    u32 brand = g_cpu.brand_mhz;
    u64 pit_hz = tsc_hz_pit(), acpi_hz = 0, hz = 0;
    u32 pit = (u32)((pit_hz + 500000) / 1000000), acpi = 0, mhz = 0;          /* (whole MHz, rounded, for the comparisons and the log) */
    const char *how = NULL;
    if (pit && (!brand || close_enough(pit, brand))) {
        hz = pit_hz; how = "PIT";
    } else {
        acpi_hz = tsc_hz_acpi_timer();
        acpi = (u32)((acpi_hz + 500000) / 1000000);
        if (acpi && (!brand || close_enough(acpi, brand))) { hz = acpi_hz; how = "ACPI timer"; }
        else if (brand) { hz = (u64)brand * 1000000; how = "CPU brand string"; }
        else if (pit) { hz = pit_hz; how = "PIT"; }
        else if (acpi) { hz = acpi_hz; how = "ACPI timer"; }
    }
    mhz = (u32)((hz + 500000) / 1000000);
    if (pit != mhz || acpi || brand)
        klog("Sakuya", "TSC references: PIT %u MHz, ACPI timer %u MHz, brand string %u MHz (0 = unavailable)", pit, acpi, brand);
    if (hz) { g_tsc_hz = hz; g_tsc_per_us = mhz; g_tsc_how = how; }
}

/* Which clock the uptime counts (the comment at the top). Interrupts are still off: no tick has come, the uptime is 0 either way. */
static void clock_start(void) {
    char v[8];
    u16 port = 0;
    bool wide = false;
    bool pm = acpi_pm_timer(&port, &wide);
    bool measured = g_tsc_hz && (!strcmp(g_tsc_how, "PIT") || !strcmp(g_tsc_how, "ACPI timer"));
    const char *no = NULL;
    if (cmdline_value("clock", v, sizeof v) && !strcmp(v, "ticks")) no = "clock=ticks";
    else if (!CPU_HAS_TSC) no = "the CPU has no TSC";
    else if (!measured) no = "the TSC's rate could not be measured";
    else if (!g_cpu.tsc_invariant && !pm) no = "the TSC is not invariant and there is no ACPI PM timer to watch it";
    C.hz = g_tsc_hz;
    if (no) {
        C.why = no;
        klog("Sakuya", "the uptime counts the ticks (%s)", no);
        return;
    }
    seq_write_begin(&g_clock_seq);
    C.ns0 = clock_ns_locked();
    C.tsc0 = rdtsc();
    C.mult = mult_of(C.hz);
    C.tsc = true;
    seq_write_end(&g_clock_seq);
    if (pm) {
        W.port = port;
        W.mask = wide ? 0xFFFFFFFFu : 0x00FFFFFFu;
        W.pm_last = pm_read();
        W.tsc_last = C.tsc0;
        W.seg_goal = ACPI_TIMER_HZ;
        W.on = true;
    }
    klog("Sakuya", "the uptime counts the TSC: %lu.%03lu MHz (%s)%s%s", (unsigned long)(C.hz / 1000000), (unsigned long)(C.hz / 1000 % 1000), g_tsc_how,
         g_cpu.tsc_invariant ? ", invariant" : "", pm ? ", watched by the ACPI PM timer" : "");
}

void timer_init(void) {
    calibrate_tsc();
    u32 divisor = (u32)(PIT_FREQ / TIMER_HZ);
    g_pit_divisor = divisor;
    outb(PIT_CMD, 0x34);                            /* ch0, lobyte/hibyte, mode 2 (rate generator) */
    outb(PIT_CH0, divisor & 0xFF);
    outb(PIT_CH0, divisor >> 8);
    irq_register(0, timer_irq, NULL);
    irq_unmask(0);
    klog("Sakuya", "PIT online at %d Hz, TSC ~%lu MHz (%s)", TIMER_HZ, (unsigned long)g_tsc_per_us, g_tsc_how);
    clock_start();
}

/* Called once with interrupts enabled: did a tick arrive? If not the PIT's interrupt is not reaching the CPU and the local APIC
 * timer replaces it. A kernel that cannot sleep cannot boot, and a PC gives no other sign of why it froze. */
void timer_verify(void) {
    g_irq_on_ns = uptime_ns();
    u64 t0 = g_ticks;
    for (int i = 0; i < 400 && g_ticks == t0; i++) udelay(500);         /* 200 ms: a tick every millisecond is expected */
    if (g_ticks != t0) return;
    klog("Sakuya", "no timer interrupt arrived in 200 ms: the PIT's IRQ0 is not reaching the CPU (no 8254, or the firmware's interrupt routing); "
                   "the pocket watch has stopped");
    irq_mask(0);
    if (!lapic_timer_start(LAPIC_TIMER_VECTOR, TIMER_HZ)) {
        klog("Sakuya", "and there is no usable local APIC timer either: nothing can ever wake a sleeping task, the boot will stop here");
        return;
    }
    t0 = g_ticks;
    for (int i = 0; i < 400 && g_ticks == t0; i++) udelay(500);
    if (g_ticks == t0) {
        klog("Sakuya", "the local APIC timer does not tick either: nothing can ever wake a sleeping task, the boot will stop here");
        return;
    }
    g_tick_lapic = true;
    klog("Sakuya", "the local APIC timer is the system tick now (Sakuya winds a spare pocket watch)");
}

bool timer_is_lapic(void) { return g_tick_lapic; }
bool timer_clock_is_tsc(void) { return C.tsc; }
u64 timer_tsc_mhz(void) { return g_tsc_per_us; }

void udelay(u32 us) {
    u64 end = rdtsc() + (u64)us * g_tsc_per_us;
    while (rdtsc() < end) pause();
}

/* /proc/clock: which clock the uptime counts and how well the ticks keep up with it. */
static size_t proc_clock(char *buf, size_t cap) {
    u64 f = irq_save();
    u64 ns = clock_ns_locked(), ticks = g_ticks;
    bool tsc = C.tsc;
    u64 hz = C.hz;
    const char *why = C.why;
    u32 segments = W.segments, restarts = W.restarts;
    u64 seg_ms = W.last_seg_ms, sum_ms = W.sum_pm * 1000 / ACPI_TIMER_HZ;
    s64 ppm = W.last_seg_ppm;
    irq_restore(f);
    u64 since = ns > g_irq_on_ns ? ns - g_irq_on_ns : 0;
    u64 expected = g_tick_lapic ? since / NS_PER_TICK : muldiv(since, PIT_FREQ, (u64)g_pit_divisor * 1000000000ULL);
    size_t n = 0;
    #define OUT(...) do { if (n < cap) n += (size_t)snprintf(buf + n, cap - n, __VA_ARGS__); } while (0)
    if (tsc) OUT("source: tsc\n");
    else OUT("source: ticks (%s)\n", why);
    OUT("uptime_ns: %lu\n", (unsigned long)ns);
    OUT("tsc_hz: %lu\n", (unsigned long)hz);
    OUT("tsc_boot_hz: %lu (%s)\n", (unsigned long)g_tsc_hz, g_tsc_how);
    OUT("tsc_invariant: %s\n", g_cpu.tsc_invariant ? "yes" : "no");
    if (W.port) OUT("watch: ACPI PM timer, %d bits%s\n", W.mask == 0xFFFFFFFFu ? 32 : 24, W.on ? "" : " (stopped)");
    else OUT("watch: none\n");
    OUT("watch_segments: %u, %lu ms measured in all, the last %lu ms at %ld ppm from the rate before it; %u dropped (gaps)\n",
        segments, (unsigned long)sum_ms, (unsigned long)seg_ms, (long)ppm, restarts);
    OUT("tick: %s\n", g_tick_lapic ? "local APIC timer" : "PIT");
    OUT("ticks: %lu counted, %lu due since interrupts came on, %lu ms into the uptime\n", (unsigned long)ticks, (unsigned long)expected,
        (unsigned long)(g_irq_on_ns / 1000000));
    #undef OUT
    return n < cap ? n : cap;
}

static void timer_late_init(void) {
    procfs_register("clock", proc_clock);
}
INITCALL(timer_late_init);
