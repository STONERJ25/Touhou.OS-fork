/*
 * SMP phase A: the other processors start, check themselves and park (docs/SMP.md, "Starting the other cores"); phase C lets them run tasks (below).
 *
 * Written from the Intel SDM vol. 3A: 8.4 (MP initialization; the INIT-SIPI-SIPI sequence of 8.4.4.1), 9.8.5 (IA-32e mode), 10.6.1 (the
 * interrupt command register), 11.11.7.2 and 11.11.8 (changing MTRRs, and keeping them equal on every processor), 11.12.4 (the PAT), 15.8
 * (machine-check initialization) and vol. 3B 17.17.3 (IA32_TSC_ADJUST); the processor list is the ACPI MADT's (ACPI 6.5 5.2.12).
 *
 * What happens: the firmware's processors other than the boot one were sent an INIT early in the boot (lapic.c) and wait for a start-up IPI.
 * Late in kmain (after fb_tune, so the MTRRs are final) smp_start() copies the trampoline (trampoline.asm) to a free page below 1 MiB, builds a
 * temporary PML4 below 4 GiB for it, and starts the processors one at a time: INIT, 10 ms, a start-up IPI, 200 us, a second one only if the
 * first did not take, then at most 100 ms for the processor to arrive in ap_main. A processor that does not arrive is logged and left out (it
 * gets another INIT, so it cannot wake later inside a trampoline that is already somebody else's); the boot goes on either way.
 *
 * ap_main, on the new processor: its own GDT and TSS (with its own stacks for NMI, #DF and #MC) and an IDT of its own (below), the boot
 * processor's CR0 and CR4 (with CR4.MCE, so a machine check is an exception and not a shutdown), the FPU, the PAT and the MTRRs copied from
 * the boot processor with the SDM's sequence, the SYSCALL MSRs, IA32_TSC_ADJUST set to the boot processor's value, its local APIC enabled
 * with every local source masked and LINT1 as the NMI input; then the TSC check with the boot processor (below) and the park: interrupts off,
 * `hlt` in a loop. In phase A nothing wakes it but an NMI or a machine check, and both are counted, logged (by the boot processor's watcher
 * thread: a parked processor never prints, the console has no lock across processors yet) and followed by the park again.
 *
 * A parked processor's IDT is not the kernel's: every vector goes to ap_trap(), which knows only this file's records. Since phase B each processor's
 * per-CPU record (percpu.h's Cpu) holds its GDT, TSS and GS base.
 *
 * Phase C (smp=run, the default since 2026-12-15, when it had passed on the Dell: the on-device check, smpstress for 600 s, four busy loops at once;
 * smp=park keeps phase B's park, smp=off starts nothing): a processor that passed its TSC check waits
 * for the boot processor's go instead of parking. The boot processor measures the local APIC timer once (10 ms), makes each one's idle task record
 * (the context it waits in) and says go; each loads the kernel's IDT (trap_handler, the shootdown IPI, the stop NMI), starts its timer at 1 kHz and
 * idles until the run queue holds a task it may run (kernel/sched/task.c). /proc/cpus then says running or idle for it, and "phase: C".
 *
 * The TSC check: the boot processor and the new one take turns 10 000 times each. Each turn reads the other's last published reading,
 * reads its own TSC (between two LFENCEs, so the read cannot move ahead of the load that saw the turn) and publishes it. If the two TSCs
 * agree, no reading is ever smaller than the other's last one; the smallest difference each side saw bounds how far apart they can be.
 * TSC offset 0 means no reading went backwards; the window says where the true offset lies (from minus what CPU 0 saw to plus what the
 * new processor saw).
 */
#include "kernel.h"
#include "arch.h"
#include "cpu.h"
#include "cpuinfo.h"
#include "cmdline.h"
#include "irq.h"
#include "mm.h"
#include "task.h"
#include "vfs.h"
#include "initcall.h"
#include "acpi.h"
#include "process.h"
#include "msrsafe.h"
#include "percpu.h"
#include "smp.h"

/* ------------------------------------------------------------------ layouts */

typedef struct PACKED {
    u16 off_lo;
    u16 sel;
    u8  ist;
    u8  type;
    u16 off_mid;
    u32 off_hi;
    u32 zero;
} IdtGate;

typedef struct PACKED {
    u16 limit;
    u64 base;
} DescPtr;

/* trampoline.asm's data block, field for field. */
typedef struct PACKED {
    u64 gdt[4];
    u16 gdtr_limit;
    u32 gdtr_base;
    u16 pad0;
    u32 pm_off;
    u16 pm_sel, pad1;
    u32 lm_off;
    u16 lm_sel, pad2;
    u32 started;
    u32 cr3;
    u32 efer;
    u32 pad3;
    u64 stack;
    u64 arg;
    u64 kernel_cr3;
    u64 entry;
} TrampData;
_Static_assert(sizeof(TrampData) == 104, "trampoline.asm's data block");

extern char ap_tramp_start[], ap_tramp_pm[], ap_tramp_lm[], ap_tramp_data[], ap_tramp_end[];
extern char ap_entry[];
extern const u64 ap_trap_stubs[33];
extern const u64 ap_msr_fixups[];
int ap_rdmsr_safe(u32 msr, u64 *out);
int ap_wrmsr_safe(u32 msr, u64 value);
NORETURN void ap_main(u64 index);
void ap_trap(TrapFrame *tf);

/* ------------------------------------------------------------------ the records */

enum { CPU_OFF, CPU_RUNNING, CPU_STARTING, CPU_PARKED, CPU_MISSING, CPU_STOPPED, CPU_SCHED };
static const char *const g_state_name[] = { "off", "running", "starting", "parked", "missing", "stopped", "running" };     /* CPU_SCHED: "running" or "idle" (gen_cpus) */

enum { STAGE_NONE, STAGE_ENTERED, STAGE_TSC, STAGE_PARKED };            /* how far a starting processor got, written by itself */
enum { MTRR_UNCHECKED, MTRR_NONE, MTRR_SAME, MTRR_COPIED, MTRR_DIFFERENT };

#define SMP_TSC_ROUNDS  10000
#define ARRIVE_US       100000          /* from the first start-up IPI to ap_main */
#define SETUP_US        500000          /* from ap_main to the TSC check: MTRRs and caches, the APIC */
#define TURN_US         100000          /* one turn of the TSC check, at most */

typedef struct ApCpu {
    Cpu *pc;                            /* its per-CPU record (percpu.h): GDT, TSS, GS base */
    int index;
    u32 apic_id, uid;
    int lint1_nmi;                      /* the MADT's NMI entry for its UID names LINT1 */
    u16 nmi_flags;                      /* that entry's MPS INTI flags (polarity) */
    u8  state;                          /* CPU_* */
    const char *why;                    /* off or missing: why */
    volatile u32 stage;                 /* STAGE_*, written by the processor itself while it starts */
    u64 stack, ist;                     /* its stack (16 KiB, the trampoline's rsp) and the one its NMI, #DF and #MC handlers share */

    /* measured by the boot processor, in ns after the first start-up IPI */
    u64 started_ns, arrived_ns, parked_ns;
    bool second_sipi;

    /* found by the processor itself */
    u32 apic_seen;                      /* the id in its own local APIC */
    u8  mtrr;                           /* MTRR_* */
    u32 mtrr_diff, mtrr_diff_after;     /* registers that differed from CPU 0's before the copy, and after it */
    bool pat_set;
    bool has_tsc_adjust;
    u64 tsc_adjust_before, tsc_adjust_after;
    s64 tsc_min_ap, tsc_min_bsp;        /* the smallest (own reading - the other's last) of each side; negative: a step backwards */
    u32 tsc_rounds;                     /* turns each side completed */
    u64 cr4_dropped;                    /* bits of CPU 0's CR4 that were not copied */
    u32 mce_stale, mce_stale_bank;      /* valid machine-check banks found at the start (logged, then cleared) */
    u64 mce_stale_status;

    /* while parked: counted by its handlers, logged by the watcher */
    volatile u32 nmis, mces, faults, strays;
    u64 nmi_rip;
    u64 mce_status, mce_addr, mce_mcg, mce_rip;
    u32 mce_bank;
    u64 fault_vector, fault_rip, fault_error, fault_cr2;
    u32 seen_nmis, seen_mces, seen_faults, seen_strays;

    struct Task *idle;                  /* phase C (smp=run): the record of its idle task, made by the boot processor before the go */
} ALIGNED(64) ApCpu;

static ApCpu g_cpus[SMP_MAX_CPUS + 1];   /* one spare entry: the self test's processor that does not exist */
static int g_ncpus;                     /* listed, CPU 0 included */
static int g_maxcpus = SMP_MAX_CPUS;
static bool g_listed, g_started;
static paddr_t g_tramp_page;
static u64 g_total_ms;
static ApCpu g_lost;                      /* ap_trap on a processor it cannot find (never expected): records go here */

static IdtGate g_ap_idt[256] ALIGNED(16);
static u64 g_tsc_per_us;                /* timer_tsc_mhz(), read once for the processors that cannot ask */

/* Phase C: with smp=run a started processor waits after its TSC check until the boot processor says go (each has its idle task's record and the tick's
 * count by then), and joins the scheduler; GO_PARK sends it to the park after all (no tick could be measured). */
enum { GO_WAIT, GO_RUN, GO_PARK };
static bool g_run;
static volatile u32 g_go;
static u32 g_tick_count;

/* What every application processor copies: the boot processor's state, taken just before the first start. */
#define MTRR_NFIXED 11
typedef struct {
    bool present, fixed;
    u32 vcnt;
    u64 def;
    u64 base[16], mask[16];
    u64 fix[MTRR_NFIXED];
} MtrrSnap;

static const u32 g_mtrr_fixed_msr[MTRR_NFIXED] = { 0x250, 0x258, 0x259, 0x268, 0x269, 0x26A, 0x26B, 0x26C, 0x26D, 0x26E, 0x26F };

static struct {
    u64 cr0, cr4, efer, pat, xcr0, tsc_adjust;
    bool has_pat, has_xcr0, has_tsc_adjust, has_mce, has_mca;
    MtrrSnap mtrr;
} g_bsp;

#define CR0_NW          BIT(29)
#define CR0_CD          BIT(30)
#define CR4_PAE         BIT(5)
#define CR4_MCE         BIT(6)
#define CR4_PGE         BIT(7)
#define CR4_OSXSAVE     BIT(18)
/* The CR4 bits an application processor takes over from the boot processor: debugging extensions, PSE, PAE, PGE, RDPMC from ring 3,
 * FXSR/SSE and its exceptions, UMIP, XSAVE (with XCR0), SMEP, SMAP. Left out (and shown in /proc/cpus if CPU 0 has them): virtual-8086
 * extensions, TSD, VMX and SMX (they need more set-up than a bit), LA57 (cannot change in long mode), PCID, protection keys, CET, and FSGSBASE,
 * which must stay off everywhere (a program with WRGSBASE could fool the sign test of isr.asm). */
#define CR4_COPIED      (BIT(3) | BIT(4) | CR4_PAE | CR4_MCE | CR4_PGE | BIT(8) | BIT(9) | BIT(10) | BIT(11) | CR4_OSXSAVE | BIT(20) | BIT(21))
#define MSR_MTRRCAP     0xFE
#define MSR_MTRR_DEF    0x2FF
#define MSR_TSC_ADJUST  0x3B
#define MSR_MCG_CAP     0x179
#define MSR_MCG_STATUS  0x17A
#define MSR_MC0_STATUS  0x401
#define MCI_VAL         BIT(63)
#define MCI_ADDRV       BIT(58)

static inline void wbinvd(void) { __asm__ volatile ("wbinvd" ::: "memory"); }

static inline u64 rdtsc_fenced(void) {
    u32 lo, hi;
    __asm__ volatile ("lfence; rdtsc; lfence" : "=a"(lo), "=d"(hi) : : "memory");
    return ((u64)hi << 32) | lo;
}

/* XGETBV/XSETBV as bytes: the kernel is built without the XSAVE feature, and these two only run where CR4.OSXSAVE says they exist. */
static inline u64 xgetbv0(void) {
    u32 lo, hi;
    __asm__ volatile (".byte 0x0f, 0x01, 0xd0" : "=a"(lo), "=d"(hi) : "c"(0));
    return ((u64)hi << 32) | lo;
}
static inline void xsetbv0(u64 v) { __asm__ volatile (".byte 0x0f, 0x01, 0xd1" : : "a"((u32)v), "d"((u32)(v >> 32)), "c"(0) : "memory"); }

static u64 ns_since(u64 t0, u64 t) { return g_tsc_per_us ? (t - t0) * 1000 / g_tsc_per_us : 0; }

/* ------------------------------------------------------------------ the processor list */

/* CPU 0 is the boot processor (its own APIC id); then every enabled MADT entry in table order, each APIC id once, at most `max` in all. A boot
 * processor the table forgot is CPU 0 all the same. Pure: the self test feeds it made-up tables. */
static int build_list(const AcpiLapic *e, int n, u32 bsp, u32 *ids, u32 *uids, int max) {
    int k = 0;
    ids[k] = bsp;
    uids[k] = 0xFFFFFFFFu;
    k++;
    for (int i = 0; i < n; i++)
        if ((e[i].flags & 1) && e[i].apic_id == bsp) { uids[0] = e[i].uid; break; }
    for (int i = 0; i < n && k < max; i++) {
        if (!(e[i].flags & 1)) continue;                                /* disabled, or only a hot-plug slot */
        bool dup = false;
        for (int j = 0; j < k; j++) dup |= ids[j] == e[i].apic_id;
        if (dup) continue;
        ids[k] = e[i].apic_id;
        uids[k] = e[i].uid;
        k++;
    }
    return k;
}

static void list_processors(void) {
    if (g_listed) return;
    g_listed = true;
    static AcpiLapic e[64];
    int n = acpi_lapic_entries(e, 64);
    if (n > 64) n = 64;
    u32 ids[SMP_MAX_CPUS], uids[SMP_MAX_CPUS];
    u32 bsp = lapic_present() ? lapic_id() : (n ? e[0].apic_id : 0);
    g_ncpus = build_list(e, n, bsp, ids, uids, SMP_MAX_CPUS);
    long mc = cmdline_int("maxcpus", SMP_MAX_CPUS);
    g_maxcpus = mc < 1 ? 1 : mc > SMP_MAX_CPUS ? SMP_MAX_CPUS : (int)mc;
    long ph = cmdline_int("smp.phantom", -1);                           /* a test's processor that does not exist: it must be left out after 100 ms */
    if (ph >= 0 && g_ncpus < SMP_MAX_CPUS) { ids[g_ncpus] = (u32)ph; uids[g_ncpus] = 0xFFFFFFFEu; g_ncpus++; }
    for (int i = 0; i < g_ncpus; i++) {
        ApCpu *c = &g_cpus[i];
        c->index = i;
        c->apic_id = ids[i];
        c->uid = uids[i];
        c->state = i == 0 ? CPU_RUNNING : CPU_OFF;
        if (i >= g_maxcpus) c->why = "maxcpus";
    }
}

bool smp_wanted(void) {
    char v[8];
    if (cmdline_flag("nosmp")) return false;
    if (cmdline_value("smp", v, sizeof v) && (!strcmp(v, "off") || !strcmp(v, "0") || !strcmp(v, "no"))) return false;
    return cmdline_int("maxcpus", SMP_MAX_CPUS) > 1;
}

int smp_cpu_count(void) { list_processors(); return g_ncpus; }

int smp_parked_count(void) {
    int n = 0;
    for (int i = 1; i < g_ncpus; i++) n += g_cpus[i].state == CPU_PARKED;
    return n;
}

/* ------------------------------------------------------------------ what the boot processor prepares */

/* The trampoline's page: the highest page below 0x9F000 that the firmware's map calls free (the page allocator never hands out the first MiB,
 * pmm.c, so nobody else uses it), or failing that one of the loader's and the firmware's boot-time pages (free since ExitBootServices). Its
 * page number is the start-up IPI's vector; page 0 and the area from 0xA0000 up are never taken. */
static paddr_t find_low_page(void) {
    u32 n;
    const BootMemRegion *r = boot_mmap(&n);
    paddr_t best = 0;
    for (int pass = 0; pass < 2 && !best; pass++) {
        for (u32 i = 0; i < n; i++) {
            if (r[i].type != (pass == 0 ? BOOTMEM_USABLE : BOOTMEM_BOOT_RECLAIMABLE)) continue;
            u64 lo = ALIGN_UP(r[i].base, PAGE_SIZE), hi = ALIGN_DOWN(r[i].base + r[i].length, PAGE_SIZE);
            if (lo < 0x1000) lo = 0x1000;
            if (hi > 0x9F000) hi = 0x9F000;
            if (hi >= lo + PAGE_SIZE && hi - PAGE_SIZE > best) best = hi - PAGE_SIZE;
        }
    }
    return best;
}

/* The temporary PML4 (below 4 GiB): the first 2 MiB mapped 1:1 with one large page, which covers the trampoline's page, and the kernel's half
 * shared (the same entries 256-511 as the kernel's own PML4, as vmm_new_user_pml4 does). Kept after the start: three pages. */
static paddr_t build_temp_pml4(void) {
    paddr_t p[3];
    for (int i = 0; i < 3; i++) {
        p[i] = pmm_alloc_below(0, 1ULL << 32);
        if (!p[i]) return 0;
        memset(phys_to_virt(p[i]), 0, PAGE_SIZE);
    }
    u64 *l4 = phys_to_virt(p[0]), *l3 = phys_to_virt(p[1]), *l2 = phys_to_virt(p[2]);
    const u64 *k = phys_to_virt(vmm_kernel_pml4());
    for (int i = 256; i < 512; i++) l4[i] = k[i];
    l4[0] = p[1] | PTE_P | PTE_W;
    l3[0] = p[2] | PTE_P | PTE_W;
    l2[0] = 0 | PTE_P | PTE_W | PTE_PS;
    return p[0];
}

static void mtrr_snap(MtrrSnap *s) {
    memset(s, 0, sizeof *s);
    if (!(g_cpu.feat_edx & (1U << 12))) return;                         /* CPUID.1:EDX.MTRR */
    s->present = true;
    u64 cap = rdmsr(MSR_MTRRCAP);
    s->vcnt = (u32)(cap & 0xFF);
    if (s->vcnt > 16) s->vcnt = 16;
    s->fixed = (cap >> 8) & 1;
    s->def = rdmsr(MSR_MTRR_DEF);
    for (u32 i = 0; i < s->vcnt; i++) {
        s->base[i] = rdmsr(0x200 + 2 * i);
        s->mask[i] = rdmsr(0x201 + 2 * i);
    }
    if (s->fixed)
        for (int i = 0; i < MTRR_NFIXED; i++) s->fix[i] = rdmsr(g_mtrr_fixed_msr[i]);
}

/* Registers that differ (the default type, each base and mask, each fixed range). */
static u32 mtrr_diff(const MtrrSnap *a, const MtrrSnap *b) {
    if (a->present != b->present || a->vcnt != b->vcnt || a->fixed != b->fixed) return 1;
    u32 d = a->def != b->def;
    for (u32 i = 0; i < a->vcnt; i++) d += (a->base[i] != b->base[i]) + (a->mask[i] != b->mask[i]);
    if (a->fixed)
        for (int i = 0; i < MTRR_NFIXED; i++) d += a->fix[i] != b->fix[i];
    return d;
}

static void snapshot_bsp(void) {
    g_bsp.cr0 = read_cr0();
    g_bsp.cr4 = read_cr4();
    g_bsp.efer = rdmsr(MSR_EFER);
    g_bsp.has_pat = CPU_HAS_PAT != 0;
    if (g_bsp.has_pat) g_bsp.pat = rdmsr(MSR_PAT);
    g_bsp.has_xcr0 = (g_bsp.cr4 & CR4_OSXSAVE) != 0;
    if (g_bsp.has_xcr0) g_bsp.xcr0 = xgetbv0();
    if (g_cpu.feat7_ebx & (1U << 1)) {                                  /* CPUID.(7,0):EBX[1]: IA32_TSC_ADJUST exists (guarded all the same where the guard is installed) */
        if (msrsafe_ready()) g_bsp.has_tsc_adjust = msr_read_safe(MSR_TSC_ADJUST, &g_bsp.tsc_adjust) == 0;
        else { g_bsp.tsc_adjust = rdmsr(MSR_TSC_ADJUST); g_bsp.has_tsc_adjust = true; }
    }
    g_bsp.has_mce = (g_cpu.feat_edx & (1U << 7)) != 0;                 /* CPUID.1:EDX.MCE */
    g_bsp.has_mca = (g_cpu.feat_edx & (1U << 14)) != 0;                /* CPUID.1:EDX.MCA */
    mtrr_snap(&g_bsp.mtrr);
}

static void build_ap_idt(void) {
    for (int v = 0; v < 256; v++) {
        u64 h = ap_trap_stubs[v < 32 ? v : 32];
        IdtGate *g = &g_ap_idt[v];
        g->off_lo = (u16)h;
        g->sel = KERNEL_CS;
        g->ist = v == 8 ? 1 : v == 2 ? 2 : v == 18 ? 3 : 0;             /* the kernel's numbering (idt.c): #DF 1, NMI 2, #MC 3 */
        g->type = 0x8E;                                                 /* present, DPL 0, interrupt gate */
        g->off_mid = (u16)(h >> 16);
        g->off_hi = (u32)(h >> 32);
        g->zero = 0;
    }
}

/* Its GDT (gdt.c's layout, so the selectors in STAR and the kernel's code mean the same on it) and TSS: no I/O bitmap, the three IST stacks
 * carved from one kernel stack: #DF the lowest 4 KiB, #MC the next 4, NMI the upper 8. */
static void build_tables(ApCpu *c) {
    c->pc = &g_percpu[c->index];
    memset(c->pc, 0, sizeof *c->pc);
    c->pc->self = c->pc;
    c->pc->index = (u32)c->index;
    c->pc->apic_id = c->apic_id;
    gdt_build(c->pc, c->ist + 4096, c->ist + KSTACK_SIZE, c->ist + 8192);
}

/* ------------------------------------------------------------------ the TSC check (both sides) */

static volatile u64 g_pp_tsc;           /* the last reading published */
static volatile u32 g_pp_turn;          /* 2r: CPU 0's turn of round r, 2r + 1: the other's */
static volatile u32 g_pp_abort;

/* One side's turns (side 0: the boot processor, side 1: the starting one). Each turn waits at most TURN_US; a timeout on either side ends both.
 * *min_step is the smallest (own reading - the other's last one) this side saw (INT64_MAX when it saw none). Returns the turns completed. */
static u32 tsc_turns(int side, u32 rounds, s64 *min_step) {
    s64 best = INT64_MAX;
    u64 limit = TURN_US * g_tsc_per_us;
    u32 r = 0;
    for (; r < rounds; r++) {
        u32 want = 2 * r + (u32)side;
        u64 t0 = rdtsc();
        while (__atomic_load_n(&g_pp_turn, __ATOMIC_ACQUIRE) != want) {
            if (g_pp_abort || rdtsc() - t0 > limit) { g_pp_abort = 1; goto out; }
            pause();
        }
        u64 other = g_pp_tsc;
        u64 now = rdtsc_fenced();
        if (want) {
            s64 d = (s64)(now - other);
            if (d < best) best = d;
        }
        g_pp_tsc = now;
        __atomic_store_n(&g_pp_turn, want + 1, __ATOMIC_RELEASE);
    }
out:
    *min_step = best;
    return r;
}

/* The verdict: counts the processor is behind CPU 0 (negative: ahead); 0 when no reading of either went backwards. */
static s64 tsc_offset(s64 min_ap, s64 min_bsp) {
    if (min_ap < 0 && (min_bsp >= 0 || -min_ap >= -min_bsp)) return -min_ap;
    if (min_bsp < 0) return min_bsp;
    return 0;
}

/* ------------------------------------------------------------------ on the application processor */

static u32 cpuid_apic_id(void) {
    u32 a, b, c, d;
    if (g_cpu.max_leaf >= 0xB) {
        cpuid(0xB, 0, &a, &b, &c, &d);
        if (b) return d;                                                /* the x2APIC id (leaf 0xB exists when EBX is not 0) */
    }
    cpuid(1, 0, &a, &b, &c, &d);
    return b >> 24;                                                     /* the initial APIC id */
}

/* The record of the processor that runs this. By its APIC id from CPUID: that works before anything else is set up. */
static ApCpu *ap_self(void) {
    u32 id = cpuid_apic_id();
    for (int i = 1; i <= g_ncpus && i <= SMP_MAX_CPUS; i++)
        if (g_cpus[i].apic_id == id && g_cpus[i].state != CPU_OFF) return &g_cpus[i];
    return &g_lost;
}

static void load_tables(ApCpu *c) {
    gdt_load(c->pc);
    percpu_ap_enter(c->pc);                                             /* its GS base: its own record (after the selector loads, which could clear it) */
    DescPtr i = { sizeof g_ap_idt - 1, (u64)g_ap_idt };
    __asm__ volatile ("lidt %0" : : "m"(i) : "memory");
}

/* The per-processor part of cpu_init (cpu.c) as the boot processor ended up with it: CR0 (an INIT leaves the caches off, CD and NW set), the CR4
 * bits of CR4_COPIED plus MCE, XCR0 when XSAVE is on, the FPU's reset state and default MXCSR, task priority 0. EFER got LME, NXE and SCE in the
 * trampoline; anything else the boot processor has there is copied too. */
static void ap_cpu_setup(ApCpu *c) {
    write_cr0(g_bsp.cr0);
    u64 cr4 = (g_bsp.cr4 & CR4_COPIED) | CR4_PAE | (g_bsp.has_mce ? CR4_MCE : 0);
    c->cr4_dropped = g_bsp.cr4 & ~CR4_COPIED;
    write_cr4(cr4);
    if (cr4 & CR4_OSXSAVE) xsetbv0(g_bsp.xcr0);
    if (rdmsr(MSR_EFER) != g_bsp.efer) ap_wrmsr_safe(MSR_EFER, g_bsp.efer);
    __asm__ volatile ("fninit");
    static const u32 mxcsr_default = 0x1F80;
    __asm__ volatile ("ldmxcsr %0" : : "m"(mxcsr_default));
    write_cr8(0);
}

/* The PAT and the MTRRs, as the boot processor has them (SDM 11.11.8: every processor's MTRRs must be the same; 11.12.4: and the PAT). The
 * firmware gave every processor the same MTRRs, but fb_tune may have added a write-combining range on the boot processor since, and an INIT
 * left this one's PAT at its power-up value. The update sequence of 11.11.7.2, for this processor alone: caches into no-fill mode, write back and
 * invalidate, flush the TLB, MTRRs off, the registers, MTRRs on, flush again, caches back on. Skipped when nothing differs. */
static void ap_cache_setup(ApCpu *c) {
    MtrrSnap mine;
    mtrr_snap(&mine);
    u32 diff = g_bsp.mtrr.present ? mtrr_diff(&mine, &g_bsp.mtrr) : 0;
    bool pat = g_bsp.has_pat && rdmsr(MSR_PAT) != g_bsp.pat;
    c->mtrr_diff = diff;
    if (diff || pat) {
        u64 cr0 = read_cr0(), cr4 = read_cr4();
        write_cr0((cr0 | CR0_CD) & ~CR0_NW);
        wbinvd();
        if (cr4 & CR4_PGE) write_cr4(cr4 & ~CR4_PGE);
        else write_cr3(read_cr3());
        if (diff && mine.vcnt == g_bsp.mtrr.vcnt && mine.fixed == g_bsp.mtrr.fixed) {
            const MtrrSnap *s = &g_bsp.mtrr;
            wrmsr(MSR_MTRR_DEF, s->def & ~(BIT(11) | BIT(10)));        /* E and FE off: everything uncached while the ranges change */
            for (u32 i = 0; i < s->vcnt; i++) {
                wrmsr(0x200 + 2 * i, s->base[i]);
                wrmsr(0x201 + 2 * i, s->mask[i]);
            }
            if (s->fixed)
                for (int i = 0; i < MTRR_NFIXED; i++) wrmsr(g_mtrr_fixed_msr[i], s->fix[i]);
            wrmsr(MSR_MTRR_DEF, s->def);
        }
        if (pat) wrmsr(MSR_PAT, g_bsp.pat);
        wbinvd();
        write_cr3(read_cr3());
        write_cr0(cr0);
        if (cr4 & CR4_PGE) write_cr4(cr4);
    }
    c->pat_set = pat;
    if (!g_bsp.mtrr.present) { c->mtrr = MTRR_NONE; return; }
    mtrr_snap(&mine);
    c->mtrr_diff_after = mtrr_diff(&mine, &g_bsp.mtrr);
    c->mtrr = c->mtrr_diff_after ? MTRR_DIFFERENT : diff ? MTRR_COPIED : MTRR_SAME;
}

/* IA32_TSC_ADJUST: a firmware that wrote a single core's TSC left the difference here (SDM vol. 3B 17.17.3); the boot processor's value makes the
 * counters agree again. Guarded: a CPUID bit is no promise under an emulator. */
static void ap_tsc_adjust(ApCpu *c) {
    if (!g_bsp.has_tsc_adjust) return;
    u64 v;
    if (ap_rdmsr_safe(MSR_TSC_ADJUST, &v)) return;
    c->has_tsc_adjust = true;
    c->tsc_adjust_before = v;
    if (v != g_bsp.tsc_adjust) ap_wrmsr_safe(MSR_TSC_ADJUST, g_bsp.tsc_adjust);
    if (ap_rdmsr_safe(MSR_TSC_ADJUST, &v) == 0) c->tsc_adjust_after = v;
}

/* Machine-check banks that hold an error from before this processor was started (SDM 15.8: log, then clear): counted for the arrival line. */
static void ap_mca_scan(ApCpu *c) {
    if (!g_bsp.has_mca) return;
    u64 cap;
    if (ap_rdmsr_safe(MSR_MCG_CAP, &cap)) return;
    u32 banks = (u32)(cap & 0xFF);
    for (u32 b = 0; b < banks && b < 32; b++) {
        u64 st;
        if (ap_rdmsr_safe(MSR_MC0_STATUS + 4 * b, &st) || !(st & MCI_VAL)) continue;
        if (!c->mce_stale++) { c->mce_stale_bank = b; c->mce_stale_status = st; }
        ap_wrmsr_safe(MSR_MC0_STATUS + 4 * b, 0);
    }
}

/* Where an application processor stays: interrupts off, halted. An NMI or a machine check returns into the loop and it halts again. */
static NORETURN void park(void) {
    for (;;) {
        cli();
        hlt();
    }
}

NORETURN void ap_main(u64 index) {
    ApCpu *c = &g_cpus[index <= SMP_MAX_CPUS ? index : 0];
    load_tables(c);                                                     /* first: an exception now has a handler (in the trampoline's GDT 0x08 is 32-bit code) */
    __atomic_store_n(&c->stage, STAGE_ENTERED, __ATOMIC_RELEASE);
    ap_cpu_setup(c);
    ap_cache_setup(c);
    syscall_init();                                                     /* the SYSCALL MSRs (process.c's own function: the same values) */
    wrmsr(MSR_FS_BASE, 0);
    wrmsr(MSR_GS_BASE, (u64)c->pc);                                     /* (still its own record: this_cpu() and the NMI entry's sign test need it) */
    wrmsr(MSR_KERNEL_GS, 0);
    ap_tsc_adjust(c);
    ap_mca_scan(c);
    c->apic_seen = lapic_ap_setup(c->lint1_nmi, c->nmi_flags);
    __atomic_store_n(&c->stage, STAGE_TSC, __ATOMIC_RELEASE);
    s64 m;
    c->tsc_rounds = tsc_turns(1, SMP_TSC_ROUNDS, &m);
    c->tsc_min_ap = m;
    __atomic_store_n(&c->stage, STAGE_PARKED, __ATOMIC_RELEASE);
    if (g_run) {                                                        /* phase C: wait for the go, then the kernel's IDT and the scheduler */
        u32 go;
        while ((go = __atomic_load_n(&g_go, __ATOMIC_ACQUIRE)) == GO_WAIT) {
            if (c->pc->stop_req) smp_stop_here(0);
            pause();
        }
        if (go == GO_RUN && c->idle) {
            idt_load();
            sched_ap_enter(c->idle);
        }
    }
    park();
}

/* A machine check on a parked processor (SDM 15.10): the first valid bank is kept for the log, every valid one cleared, MCG_STATUS cleared (with
 * MCIP still set a second machine check would shut the processor down, which on a PC resets the whole machine). When RIPV says the interrupted
 * instruction can go on, it does (that is the park loop); otherwise the processor halts right here. */
static void ap_machine_check(ApCpu *c, TrapFrame *tf) {
    u64 mcg = 0, cap = 0;
    if (g_bsp.has_mca && !ap_rdmsr_safe(MSR_MCG_STATUS, &mcg) && !ap_rdmsr_safe(MSR_MCG_CAP, &cap)) {
        bool first = true;
        for (u32 b = 0; b < (cap & 0xFF) && b < 32; b++) {
            u64 st, addr = 0;
            if (ap_rdmsr_safe(MSR_MC0_STATUS + 4 * b, &st) || !(st & MCI_VAL)) continue;
            if (st & MCI_ADDRV) ap_rdmsr_safe(MSR_MC0_STATUS + 4 * b + 1, &addr);
            if (first) { c->mce_bank = b; c->mce_status = st; c->mce_addr = addr; first = false; }
            ap_wrmsr_safe(MSR_MC0_STATUS + 4 * b, 0);
        }
        ap_wrmsr_safe(MSR_MCG_STATUS, 0);
    }
    c->mce_mcg = mcg;
    c->mce_rip = tf->rip;
    __atomic_add_fetch(&c->mces, 1, __ATOMIC_RELEASE);
    if (!(mcg & 1)) park();                                             /* RIPV clear */
}

void ap_trap(TrapFrame *tf) {
    u64 v = tf->vector;
    if (v == 13)                                                        /* a guarded MSR access (smp_traps.asm): carry on at its fixup */
        for (const u64 *f = ap_msr_fixups; f[0]; f += 2)
            if (tf->rip == f[0]) { tf->rip = f[1]; return; }
    ApCpu *c = ap_self();
    if (v == 2 && c->pc && c->pc->stop_req) smp_stop_here(tf->rip);     /* the stop request (ipi.c): recorded, halted for good */
    if (v == 2) {
        c->nmi_rip = tf->rip;
        __atomic_add_fetch(&c->nmis, 1, __ATOMIC_RELEASE);
        return;
    }
    if (v == 18) { ap_machine_check(c, tf); return; }
    if (v >= 32) {                                                      /* (interrupts are never on here: counted, nothing else) */
        __atomic_add_fetch(&c->strays, 1, __ATOMIC_RELEASE);
        return;
    }
    c->fault_vector = v;
    c->fault_rip = tf->rip;
    c->fault_error = tf->error;
    c->fault_cr2 = read_cr2();
    __atomic_add_fetch(&c->faults, 1, __ATOMIC_RELEASE);
    park();                                                             /* an exception is a bug in this file: stop here, the boot processor reports it */
}

/* ------------------------------------------------------------------ the boot processor's side of a start */

static volatile TrampData *g_td;        /* the data block in the trampoline's page (through the direct map) */
static u8 g_vector;

static bool wait_stage(ApCpu *c, u32 stage, u64 deadline) {
    while (__atomic_load_n(&c->stage, __ATOMIC_ACQUIRE) < stage) {
        if (__atomic_load_n(&c->faults, __ATOMIC_ACQUIRE) || rdtsc() > deadline) return false;
        pause();
    }
    return true;
}

/* INIT, 10 ms, a start-up IPI, 200 us, a second one only if the first did not take (SDM 8.4.4.1), at most ARRIVE_US for ap_main; then its set-up,
 * the TSC check with this processor and the park. Interrupts are off from the start-up IPI on (the turns of the TSC check need this processor's
 * full attention; normally a few milliseconds). A processor that did not get all the way is sent an INIT again. */
static void start_one(ApCpu *c) {
    c->state = CPU_STARTING;
    c->stage = STAGE_NONE;
    c->why = NULL;
    if (!c->stack) c->stack = (u64)kstack_alloc(KSTACK_SIZE);
    if (!c->ist) c->ist = (u64)kstack_alloc(KSTACK_SIZE);
    if (!c->stack || !c->ist) { c->state = CPU_MISSING; c->why = "no memory for its stacks"; return; }
    if (c->apic_id == lapic_id()) { c->state = CPU_MISSING; c->why = "the MADT gives it the boot processor's APIC id"; return; }
    if (!lapic_is_x2apic() && c->apic_id > 0xFE) { c->state = CPU_MISSING; c->why = "its APIC id needs x2APIC mode"; return; }
    build_tables(c);
    g_td->stack = c->stack + KSTACK_SIZE;
    g_td->arg = (u64)c->index;
    g_td->started = 0;
    g_pp_turn = 0;
    g_pp_abort = 0;
    g_pp_tsc = 0;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);

    lapic_send_ipi(c->apic_id, ICR_INIT);
    udelay(10000);

    u64 fl = irq_save();
    u64 t0 = rdtsc(), t_started = 0, t_entered = 0;
    lapic_send_ipi(c->apic_id, ICR_STARTUP | g_vector);
    for (;;) {
        u64 now = rdtsc();
        if (!t_started && g_td->started) t_started = now;
        if (__atomic_load_n(&c->stage, __ATOMIC_ACQUIRE) >= STAGE_ENTERED) { t_entered = now; break; }
        if (!c->second_sipi && !t_started && now - t0 > 200 * g_tsc_per_us) {
            c->second_sipi = true;
            lapic_send_ipi(c->apic_id, ICR_STARTUP | g_vector);
        }
        if (now - t0 > ARRIVE_US * g_tsc_per_us) break;
        pause();
    }
    c->started_ns = t_started ? ns_since(t0, t_started) : 0;
    c->arrived_ns = t_entered ? ns_since(t0, t_entered) : 0;
    bool ok = false;
    if (t_entered && wait_stage(c, STAGE_TSC, t_entered + SETUP_US * g_tsc_per_us)) {
        s64 m;
        tsc_turns(0, SMP_TSC_ROUNDS, &m);
        c->tsc_min_bsp = m;
        ok = wait_stage(c, STAGE_PARKED, rdtsc() + TURN_US * g_tsc_per_us);
    }
    c->parked_ns = ok ? ns_since(t0, rdtsc()) : 0;
    irq_restore(fl);

    if (ok) {
        c->state = CPU_PARKED;
        c->pc->online = 1;
        return;
    }
    lapic_send_ipi(c->apic_id, ICR_INIT);                              /* back to wait-for-SIPI: it must not wake later in a reused trampoline */
    c->state = c->faults ? CPU_STOPPED : CPU_MISSING;
    c->seen_faults = c->faults;                                         /* reported here, not again by the watcher */
    c->why = c->faults ? "an exception while it set itself up" : !t_started ? "its trampoline never ran" :
             !t_entered ? "it ran the trampoline but never reached the kernel" : "it arrived but did not finish its set-up in time";
}

static void mtrr_word(const ApCpu *c, char *out, size_t n) {
    switch (c->mtrr) {
    case MTRR_NONE: snprintf(out, n, "none"); break;
    case MTRR_SAME: snprintf(out, n, "same"); break;
    case MTRR_COPIED: snprintf(out, n, "copied(%u)", c->mtrr_diff); break;
    case MTRR_DIFFERENT: snprintf(out, n, "DIFFERENT(%u)", c->mtrr_diff_after); break;
    default: snprintf(out, n, "-"); break;
    }
}

static void tsc_window(const ApCpu *c, char *out, size_t n) {
    if (c->tsc_min_ap == INT64_MAX || c->tsc_min_bsp == INT64_MAX) snprintf(out, n, "-");
    else snprintf(out, n, "%ld..%+ld", (long)-c->tsc_min_bsp, (long)c->tsc_min_ap);
}

static void log_start(const ApCpu *c) {
    if (c->state != CPU_PARKED) {
        if (c->state == CPU_STOPPED)
            klog("Alice", "smp: CPU %d (APIC %u) stopped by exception %lu at rip %#lx (error %#lx, cr2 %#lx) while it set itself up: left out", c->index, c->apic_id,
                 (unsigned long)c->fault_vector, (unsigned long)c->fault_rip, (unsigned long)c->fault_error, (unsigned long)c->fault_cr2);
        else
            klog("Alice", "smp: CPU %d (APIC %u) did not arrive (%s; %s start-up IPI%s sent): left out, and sent an INIT again", c->index, c->apic_id,
                 c->why ? c->why : "?", c->second_sipi ? "two" : "one", c->second_sipi ? "s" : "");
        return;
    }
    char mt[24], win[48], extra[160] = "";
    size_t k = 0;
    mtrr_word(c, mt, sizeof mt);
    tsc_window(c, win, sizeof win);
    if (c->has_tsc_adjust)
        k += (size_t)snprintf(extra + k, sizeof extra - k, ", TSC_ADJUST %ld%s", (long)c->tsc_adjust_after,
                              c->tsc_adjust_before != c->tsc_adjust_after ? " (was different: equalized)" : "");
    if (c->apic_seen != c->apic_id) k += (size_t)snprintf(extra + k, sizeof extra - k, ", its APIC says id %u", c->apic_seen);
    if (c->mce_stale) k += (size_t)snprintf(extra + k, sizeof extra - k, ", %u machine-check bank%s held an old error (bank %u: %#lx; cleared)", c->mce_stale,
                                            c->mce_stale == 1 ? "" : "s", c->mce_stale_bank, (unsigned long)c->mce_stale_status);
    if (c->cr4_dropped) k += (size_t)snprintf(extra + k, sizeof extra - k, ", CR4 bits %#lx of CPU 0 not copied", (unsigned long)c->cr4_dropped);
    s64 off = tsc_offset(c->tsc_min_ap, c->tsc_min_bsp);
    klog("Alice", "smp: CPU %d (APIC %u) arrived %lu.%02lu ms after its start-up IPI%s and parked after %lu.%02lu ms: TSC %ld counts %s CPU 0 (%u rounds, window %s), "
         "MTRRs %s%s%s", c->index, c->apic_id, (unsigned long)(c->arrived_ns / 1000000), (unsigned long)(c->arrived_ns / 10000 % 100),
         c->second_sipi ? " (and a second one: nothing had run 200 us after the first)" : "", (unsigned long)(c->parked_ns / 1000000), (unsigned long)(c->parked_ns / 10000 % 100),
         (long)(off < 0 ? -off : off), off < 0 ? "ahead of" : "behind", c->tsc_rounds, win, mt, c->pat_set ? ", PAT set" : "", extra);
    if (c->tsc_rounds < SMP_TSC_ROUNDS)
        klog("Alice", "smp: CPU %d: the TSC check stopped after %u of %u rounds (the other side did not take its turn within %u ms)", c->index, c->tsc_rounds,
             SMP_TSC_ROUNDS, TURN_US / 1000);
    else if (off)
        klog("Alice", "smp: CPU %d's TSC disagrees with CPU 0's by %ld counts: a clock read on it would jump (it stays parked)", c->index, (long)off);
}

/* ------------------------------------------------------------------ the watcher: a parked processor never prints */

static void report_events(ApCpu *c) {
    u32 n = __atomic_load_n(&c->nmis, __ATOMIC_ACQUIRE);
    if (n != c->seen_nmis) {
        klog("Alice", "smp: CPU %d (APIC %u) took %u NMI%s while parked (the last at rip %#lx); parked again", c->index, c->apic_id, n - c->seen_nmis,
             n - c->seen_nmis == 1 ? "" : "s", (unsigned long)c->nmi_rip);
        c->seen_nmis = n;
    }
    n = __atomic_load_n(&c->mces, __ATOMIC_ACQUIRE);
    if (n != c->seen_mces) {
        klog("Alice", "smp: CPU %d (APIC %u) machine check while parked: bank %u status %#lx address %#lx, MCG_STATUS %#lx at rip %#lx; %s", c->index, c->apic_id,
             c->mce_bank, (unsigned long)c->mce_status, (unsigned long)c->mce_addr, (unsigned long)c->mce_mcg, (unsigned long)c->mce_rip,
             (c->mce_mcg & 1) ? "parked again" : "halted where it was (the interrupted instruction cannot go on)");
        c->seen_mces = n;
    }
    n = __atomic_load_n(&c->faults, __ATOMIC_ACQUIRE);
    if (n != c->seen_faults) {
        klog("Alice", "smp: CPU %d (APIC %u) exception %lu at rip %#lx (error %#lx, cr2 %#lx): halted", c->index, c->apic_id, (unsigned long)c->fault_vector,
             (unsigned long)c->fault_rip, (unsigned long)c->fault_error, (unsigned long)c->fault_cr2);
        c->seen_faults = n;
        c->state = CPU_STOPPED;
    }
    n = __atomic_load_n(&c->strays, __ATOMIC_ACQUIRE);
    if (n != c->seen_strays) {
        klog("Alice", "smp: CPU %d (APIC %u) took %u interrupt%s with interrupts off (?)", c->index, c->apic_id, n - c->seen_strays, n - c->seen_strays == 1 ? "" : "s");
        c->seen_strays = n;
    }
}

/* The NMIs and machine checks of a processor that runs the kernel's IDT, CPU 0 and (phase C) the others that run tasks: trap.c's nmi_record and
 * mce_record write its per-CPU record and may not log themselves. */
static void report_bsp(int i) {
    Cpu *c = &g_percpu[i];
    u32 n = __atomic_load_n(&c->nmis, __ATOMIC_ACQUIRE);
    if (n != c->nmis_logged) {
        klog("Eiki", "NMI received on CPU %d (%u since the last report; the last at rip %#lx%s)", i, n - c->nmis_logged, (unsigned long)c->nmi_rip,
             c->nmi_user ? (c->nmi_gs_swapped ? ", in user mode: the program's GS base was swapped out and back in" : ", in user mode")
                         : (c->nmi_gs_swapped ? ", in the kernel while a user GS base was loaded" : ""));
        c->nmis_logged = n;
    }
    n = __atomic_load_n(&c->mces, __ATOMIC_ACQUIRE);
    if (n != c->mces_logged) {
        klog("Eiki", "machine check on CPU %d: bank %u status %#lx address %#lx, MCG_STATUS %#lx at rip %#lx; it went on", i, c->mce_bank, (unsigned long)c->mce_status,
             (unsigned long)c->mce_addr, (unsigned long)c->mce_mcg, (unsigned long)c->mce_rip);
        c->mces_logged = n;
    }
}

static void watch_thread(void *arg) {
    (void)arg;
    for (;;) {
        task_sleep_ms(500);
        report_bsp(0);
        for (int i = 1; i < g_ncpus; i++) {
            if (g_cpus[i].state == CPU_PARKED || g_cpus[i].state == CPU_STOPPED) report_events(&g_cpus[i]);
            else if (g_cpus[i].state == CPU_SCHED) report_bsp(i);
        }
    }
}

/* ------------------------------------------------------------------ the start */

/* The trampoline's page and tables, the boot processor's state and the IDT the others use; false (logged) when something is missing. */
static bool prepare(void) {
    g_tsc_per_us = timer_tsc_mhz();
    if (!g_tsc_per_us) { klog("Alice", "smp: the TSC rate is not known: no processor is started"); return false; }
    if (!lapic_present()) { klog("Alice", "smp: no local APIC: no processor is started"); return false; }
    size_t size = (size_t)(ap_tramp_end - ap_tramp_start), data = (size_t)(ap_tramp_data - ap_tramp_start);
    if (size > PAGE_SIZE || (size_t)(ap_tramp_end - ap_tramp_data) != sizeof(TrampData) || (data & 7)) {
        klog("Alice", "smp: the trampoline does not fit its data block (%zu bytes, data at %zu): no processor is started", size, data);
        return false;
    }
    g_tramp_page = find_low_page();
    if (!g_tramp_page) { klog("Alice", "smp: no free page below 1 MiB for the trampoline: no processor is started"); return false; }
    paddr_t pml4 = build_temp_pml4();
    if (!pml4) { klog("Alice", "smp: no memory below 4 GiB for the trampoline's page tables: no processor is started"); return false; }
    u8 *page = phys_to_virt(g_tramp_page);
    memcpy(page, ap_tramp_start, size);
    g_td = (volatile TrampData *)(page + data);
    u32 base = (u32)g_tramp_page;
    g_td->gdtr_base = base + (u32)data + (u32)offsetof(TrampData, gdt);
    g_td->pm_off = base + (u32)(ap_tramp_pm - ap_tramp_start);
    g_td->lm_off = base + (u32)(ap_tramp_lm - ap_tramp_start);
    g_td->cr3 = (u32)pml4;
    g_td->efer = (u32)((rdmsr(MSR_EFER) & (BIT(0) | BIT(11))) | BIT(8));  /* SCE and NXE as here, and LME */
    g_td->kernel_cr3 = vmm_kernel_pml4();
    g_td->entry = (u64)ap_entry;
    g_vector = (u8)(g_tramp_page >> 12);
    snapshot_bsp();
    for (int i = 1; i < g_ncpus; i++) {                                 /* which LINT pin carries the NMI, per processor (usually one entry for all) */
        u8 lint;
        u16 flags;
        g_cpus[i].lint1_nmi = acpi_lapic_nmi(g_cpus[i].uid, &lint, &flags) && lint == 1;
        g_cpus[i].nmi_flags = g_cpus[i].lint1_nmi ? flags : 0;
    }
    build_ap_idt();
    return true;
}

static void run_others(int parked, int todo);

/* Whether the started processors run user processes (phase C) or park (phase B). The owner's decision of 2026-12-08: SMP the default once phase C has
 * passed on the Dell, which it did on 2026-12-15; smp=park is phase B's park, for a machine where running them goes wrong. */
bool smp_run_wanted(void) {
    char v[8];
    if (!smp_wanted()) return false;
    return !(cmdline_value("smp", v, sizeof v) && !strcmp(v, "park"));
}

int smp_running_count(void) {
    int n = 0;
    for (int i = 1; i < g_ncpus; i++) n += g_cpus[i].state == CPU_SCHED;
    return n;
}

void smp_start(void) {
    if (g_started) return;
    g_started = true;
    list_processors();
    if (lapic_present()) g_percpu[0].apic_id = lapic_id();             /* (where a processor that panics sends CPU 0 its stop NMI: ipi.c) */
    task_create_detached("smp-watch", watch_thread, NULL);              /* the log lines of NMIs and machine checks, CPU 0's too: on every machine */
    if (g_ncpus <= 1) {
        klog("Alice", "smp: the MADT lists %s: there is nothing to start", acpi_cpu_count() ? "no processor besides the boot processor" : "no processors");
        return;
    }
    if (!smp_wanted()) {
        for (int i = 1; i < g_ncpus; i++) g_cpus[i].why = cmdline_flag("nosmp") ? "nosmp" : cmdline_int("maxcpus", 2) <= 1 ? "maxcpus=1" : "smp=off";
        klog("Alice", "smp: off (%s on the command line): the %d other processor%s stay%s in wait-for-SIPI", g_cpus[1].why, g_ncpus - 1, g_ncpus == 2 ? "" : "s",
             g_ncpus == 2 ? "s" : "");
        return;
    }
    if (!prepare()) {
        for (int i = 1; i < g_ncpus; i++) if (i < g_maxcpus) { g_cpus[i].state = CPU_MISSING; g_cpus[i].why = "the start could not be prepared"; }
        return;
    }
    int todo = g_ncpus < g_maxcpus ? g_ncpus - 1 : g_maxcpus - 1;
    klog("Alice", "smp: starting %d other processor%s one at a time (trampoline at %#lx, start-up vector %#x; at most %d ms each to arrive)%s", todo,
         todo == 1 ? "" : "s", (unsigned long)g_tramp_page, g_vector, ARRIVE_US / 1000,
         g_ncpus > g_maxcpus ? " (maxcpus leaves the rest off)" : "");
    g_run = smp_run_wanted();
    u64 t0 = uptime_ms();
    for (int i = 1; i < g_ncpus && i < g_maxcpus; i++) {
        start_one(&g_cpus[i]);
        log_start(&g_cpus[i]);
    }
    g_total_ms = uptime_ms() - t0;
    int parked = smp_parked_count();
    if (!g_run) {
        klog("Alice", "smp: %d of %d other processor%s parked in %lu ms (halted with interrupts off; the boot processor runs everything: phase B, as smp=park asks; "
             "without it they run user processes)", parked, todo, todo == 1 ? "" : "s", (unsigned long)g_total_ms);
        return;
    }
    run_others(parked, todo);
}

/* Phase C (smp=run): every processor that parked gets its idle task's record, the tick's count is measured (10 ms), and the go; each loads the kernel's IDT,
 * starts its local APIC timer and takes tasks from the run queue. Without a count they all park after all. */
static void run_others(int parked, int todo) {
    g_tick_count = lapic_timer_count();
    for (int i = 1; i < g_ncpus; i++) {
        ApCpu *c = &g_cpus[i];
        if (c->state == CPU_PARKED && g_tick_count) c->idle = sched_idle_create((u32)i, c->stack + KSTACK_SIZE);
    }
    __atomic_store_n(&g_go, g_tick_count ? GO_RUN : GO_PARK, __ATOMIC_RELEASE);
    if (!g_tick_count) {
        klog("Alice", "smp: %d of %d other processor%s parked in %lu ms: the local APIC timer could not be measured, so they cannot tick (smp=run asked them to run "
             "user processes)", parked, todo, todo == 1 ? "" : "s", (unsigned long)g_total_ms);
        return;
    }
    u64 t = uptime_ms();
    int running = 0;
    for (int i = 1; i < g_ncpus; i++) {
        ApCpu *c = &g_cpus[i];
        if (c->state != CPU_PARKED) continue;
        if (!c->idle) { c->why = "no memory for its idle task: parked"; continue; }
        while (!__atomic_load_n(&c->pc->scheduling, __ATOMIC_ACQUIRE) && uptime_ms() - t < 100) task_yield();
        if (c->pc->scheduling) { c->state = CPU_SCHED; running++; }
        else c->why = "did not join the scheduler within 100 ms";
    }
    klog("Alice", "smp: %d of %d other processor%s run user processes (phase C, smp=run): started in %lu ms; one run queue under Giant, kernel threads on CPU 0, "
         "a local APIC tick of %u counts on each, TLB shootdowns through IPI %#x", running, todo, todo == 1 ? "" : "s", (unsigned long)g_total_ms, g_tick_count, IPI_TLB);
    u32 a, bx, cx, dx;                                                  /* CPUID.06H:EAX[2] ARAT: the local APIC timer runs in every C-state (SDM vol. 3A 10.5.4) */
    cpuid(0, 0, &a, &bx, &cx, &dx);
    bool arat = false;
    if (a >= 6) { cpuid(6, 0, &a, &bx, &cx, &dx); arat = (a & BIT(2)) != 0; }
    if (!arat) klog("Alice", "smp: CPUID does not promise an always-running APIC timer (ARAT): an idle processor's tick may stop in a deep C-state "
                    "(/proc/cpus counts each one's ticks)");
}

/* ------------------------------------------------------------------ /proc/cpus */

static size_t gen_cpus(char *b, size_t cap) {
    list_processors();
    size_t n = 0;
    n += (size_t)snprintf(b + n, cap - n, "%-4s %-5s %-8s %-9s %-10s %-14s %-10s %-11s %-4s %-4s\n", "CPU", "APIC", "STATE", "ARRIVED", "TSC_OFFSET", "TSC_WINDOW",
                          "TSC_ADJUST", "MTRR", "NMI", "MCE");
    for (int i = 0; i < g_ncpus && n + 160 < cap; i++) {
        const ApCpu *c = &g_cpus[i];
        char arr[16] = "-", off[24] = "-", win[48] = "-", adj[24] = "-", mt[24] = "-", nmi[12] = "-", mce[12] = "-";
        const char *state = g_state_name[c->state];
        if (i == 0) {
            snprintf(off, sizeof off, "0");
            if (g_bsp.has_tsc_adjust) snprintf(adj, sizeof adj, "%ld", (long)g_bsp.tsc_adjust);
            snprintf(mt, sizeof mt, "%s", g_started && g_tramp_page ? "reference" : "-");
            if (smp_running_count()) state = g_percpu[0].cur_task == g_percpu[0].idle ? "idle" : "running";
        } else if (c->state == CPU_PARKED || c->state == CPU_STOPPED || c->state == CPU_SCHED) {
            snprintf(arr, sizeof arr, "%lu.%03lums", (unsigned long)(c->arrived_ns / 1000000), (unsigned long)(c->arrived_ns / 1000 % 1000));
            if (c->tsc_rounds == SMP_TSC_ROUNDS) snprintf(off, sizeof off, "%ld", (long)tsc_offset(c->tsc_min_ap, c->tsc_min_bsp));
            else snprintf(off, sizeof off, "incomplete");
            tsc_window(c, win, sizeof win);
            if (c->has_tsc_adjust) snprintf(adj, sizeof adj, "%ld", (long)c->tsc_adjust_after);
            mtrr_word(c, mt, sizeof mt);
            snprintf(nmi, sizeof nmi, "%u", c->state == CPU_SCHED ? c->pc->nmis : c->nmis);       /* (running the kernel's IDT, its record counts them: trap.c) */
            snprintf(mce, sizeof mce, "%u", c->state == CPU_SCHED ? c->pc->mces : c->mces);
            if (c->state == CPU_SCHED) state = c->pc->stopped ? "stopped" : c->pc->cur_task == c->pc->idle ? "idle" : "running";
        }
        n += (size_t)snprintf(b + n, cap - n, "%-4d %-5u %-8s %-9s %-10s %-14s %-10s %-11s %-4s %-4s\n", i, c->apic_id, state, arr, off, win, adj, mt,
                              nmi, mce);
    }
    int parked = smp_parked_count(), running = smp_running_count(), missing = 0, off = 0;
    for (int i = 1; i < g_ncpus; i++) { missing += g_cpus[i].state == CPU_MISSING || g_cpus[i].state == CPU_STOPPED; off += g_cpus[i].state == CPU_OFF; }
    n += (size_t)snprintf(b + n, cap - n, "processors: %d enabled in the MADT%s; CPU 0 is the boot processor (APIC %u)\n", acpi_cpu_count(),
                          acpi_cpu_count() > SMP_MAX_CPUS ? " (only the first 16 are listed)" : "", g_ncpus ? g_cpus[0].apic_id : 0);
    if (running) n += (size_t)snprintf(b + n, cap - n, "others: %d running tasks, %d parked, %d missing, %d off (smp=run, maxcpus %d)", running, parked, missing, off,
                                       g_maxcpus);
    else n += (size_t)snprintf(b + n, cap - n, "others: %d parked, %d missing, %d off (%s, maxcpus %d)", parked, missing, off, smp_wanted() ? "smp on" : "smp off",
                               g_maxcpus);
    for (int i = 1; i < g_ncpus; i++)
        if (g_cpus[i].why && n + 80 < cap) n += (size_t)snprintf(b + n, cap - n, "; CPU %d: %s", i, g_cpus[i].why);
    n += (size_t)snprintf(b + n, cap - n, "\n");
    if (g_tramp_page)
        n += (size_t)snprintf(b + n, cap - n, "start: trampoline page %#lx (start-up vector %#x), %lu ms for all\n", (unsigned long)g_tramp_page, g_vector,
                              (unsigned long)g_total_ms);
    n += (size_t)snprintf(b + n, cap - n, "tsc: %d rounds each way; TSC_OFFSET counts behind CPU 0 (negative: ahead; 0: no reading ever went backwards), "
                          "TSC_WINDOW where the true offset lies\n", SMP_TSC_ROUNDS);
    if (running) {
        n += (size_t)snprintf(b + n, cap - n, "phase: C (smp=run: the others take user processes from one run queue under Giant; kernel threads stay on CPU 0; "
                              "each ticks with its local APIC timer, %u counts; TLB shootdowns through IPI %#x)\n", g_tick_count, IPI_TLB);
        n += (size_t)snprintf(b + n, cap - n, "queue: %lu READY; shootdowns: %lu sent", (unsigned long)sched_queue_length(), (unsigned long)tlb_stat_requests());
        for (int i = 0; i < g_ncpus && n + 64 < cap; i++)
            if (!i || g_cpus[i].state == CPU_SCHED)
                n += (size_t)snprintf(b + n, cap - n, "; CPU %d: %lu ticks, %lu served", i, (unsigned long)(i ? g_percpu[i].ticks : timer_ticks()),
                                      (unsigned long)g_percpu[i].tlb_served);
        n += (size_t)snprintf(b + n, cap - n, "\n");
    } else {
        n += (size_t)snprintf(b + n, cap - n, "phase: B (parked processors are halted with interrupts off; nothing but an NMI or a machine check reaches them; smp=park "
                              "asked for it: without it they run user processes)\n");
    }
    return n;
}

static void smp_proc_init(void) { procfs_register("cpus", gen_cpus); }
INITCALL(smp_proc_init);

/* ------------------------------------------------------------------ self test */

#define SCHECK(cond) do { if (!(cond)) { fails++; printk("  FAIL smp.c:%d: %s\n", __LINE__, #cond); } } while (0)

int smp_selftest(void) {
    int fails = 0;
    klog("selftest", "smp: the processor list, the TSC verdict, the trampoline's layout; then the real start");
    u32 ids[SMP_MAX_CPUS], uids[SMP_MAX_CPUS];
    static const AcpiLapic qemu[] = { { 0, 0, 1, 0 }, { 1, 1, 1, 0 }, { 2, 2, 1, 0 }, { 3, 3, 1, 0 } };
    SCHECK(build_list(qemu, 4, 0, ids, uids, SMP_MAX_CPUS) == 4 && ids[0] == 0 && ids[1] == 1 && ids[2] == 2 && ids[3] == 3);
    static const AcpiLapic dell[] = { { 0, 1, 1, 0 }, { 2, 2, 1, 0 }, { 4, 3, 1, 0 }, { 6, 4, 1, 0 } };        /* the i5-7500 is expected to say 0, 2, 4, 6 */
    SCHECK(build_list(dell, 4, 0, ids, uids, SMP_MAX_CPUS) == 4 && ids[1] == 2 && ids[2] == 4 && ids[3] == 6 && uids[0] == 1 && uids[3] == 4);
    SCHECK(build_list(dell, 4, 4, ids, uids, SMP_MAX_CPUS) == 4 && ids[0] == 4 && ids[1] == 0 && ids[2] == 2 && ids[3] == 6);    /* the boot one is not first */
    static const AcpiLapic odd[] = { { 0, 0, 1, 0 }, { 1, 1, 0, 0 }, { 2, 2, 2, 0 }, { 3, 3, 1, 0 }, { 3, 3, 1, 9 }, { 0x100, 7, 1, 9 } };
    SCHECK(build_list(odd, 6, 0, ids, uids, SMP_MAX_CPUS) == 3 && ids[1] == 3 && ids[2] == 0x100);   /* disabled, hot-plug slot, listed twice */
    SCHECK(build_list(qemu + 1, 3, 0, ids, uids, SMP_MAX_CPUS) == 4 && ids[0] == 0 && ids[1] == 1);  /* a boot processor the table forgot */
    AcpiLapic many[24];
    for (int i = 0; i < 24; i++) many[i] = (AcpiLapic){ (u32)i, (u32)i, 1, 0 };
    SCHECK(build_list(many, 24, 0, ids, uids, SMP_MAX_CPUS) == SMP_MAX_CPUS && ids[15] == 15);
    SCHECK(tsc_offset(120, 90) == 0);                                   /* no step backwards: 0 */
    SCHECK(tsc_offset(-50, 300) == 50);                                 /* the new one's reading went back 50 counts: it is behind */
    SCHECK(tsc_offset(400, -30) == -30);                                /* CPU 0's went back: the new one is ahead */
    SCHECK((size_t)(ap_tramp_end - ap_tramp_data) == sizeof(TrampData) && ap_tramp_end - ap_tramp_start <= (long)PAGE_SIZE);
    SCHECK(!((ap_tramp_data - ap_tramp_start) & 7));

    list_processors();
    if (g_ncpus > 1 && smp_wanted()) {
        smp_start();
        for (int i = 1; i < g_ncpus && i < g_maxcpus; i++) {
            ApCpu *c = &g_cpus[i];
            if (g_run && c->state == CPU_SCHED) {                       /* phase C: it runs the kernel's IDT; its record counts the NMI and it goes on */
                u32 before = c->pc->nmis;
                SCHECK(lapic_send_ipi(c->apic_id, ICR_NMI));
                u64 t = uptime_ms();
                while (__atomic_load_n(&c->pc->nmis, __ATOMIC_ACQUIRE) == before && uptime_ms() - t < 100) pause();
                SCHECK(c->pc->nmis == before + 1 && c->pc->scheduling && !c->pc->stopped);
                klog("selftest", "smp: CPU %d (APIC %u) runs tasks, took the NMI in %lu ms", i, c->apic_id, (unsigned long)(uptime_ms() - t));
                continue;
            }
            SCHECK(c->state == CPU_PARKED);
            SCHECK(c->arrived_ns && c->arrived_ns < ARRIVE_US * 1000ULL);
            SCHECK(c->tsc_rounds == SMP_TSC_ROUNDS && tsc_offset(c->tsc_min_ap, c->tsc_min_bsp) == 0);
            SCHECK(c->mtrr == MTRR_SAME || c->mtrr == MTRR_COPIED || c->mtrr == MTRR_NONE);
            SCHECK(c->apic_seen == c->apic_id);
            if (c->state != CPU_PARKED) continue;
            u32 before = c->nmis;                                       /* an NMI through the ICR: counted, and it parks again */
            SCHECK(lapic_send_ipi(c->apic_id, ICR_NMI));
            u64 t = uptime_ms();
            while (__atomic_load_n(&c->nmis, __ATOMIC_ACQUIRE) == before && uptime_ms() - t < 100) pause();
            SCHECK(c->nmis == before + 1 && !c->faults && c->state == CPU_PARKED);
            klog("selftest", "smp: CPU %d (APIC %u) parked, took the NMI in %lu ms", i, c->apic_id, (unsigned long)(uptime_ms() - t));
        }
        if (g_tramp_page && g_ncpus < SMP_MAX_CPUS) {                   /* a processor nobody answers for: left out after 100 ms, never a hang */
            ApCpu *g = &g_cpus[g_ncpus];
            memset(g, 0, sizeof *g);
            g->index = g_ncpus;
            g->apic_id = 0x7E;
            for (int i = 0; i < g_ncpus; i++) if (g_cpus[i].apic_id == g->apic_id) g->apic_id = 0x7D;
            u64 t = uptime_ms();
            start_one(g);
            u64 took = uptime_ms() - t;
            SCHECK(g->state == CPU_MISSING && took < 400);
            klog("selftest", "smp: APIC %u (nobody) was left out after %lu ms: %s", g->apic_id, (unsigned long)took, g->why ? g->why : "?");
            if (g->stack) kstack_free((void *)g->stack, KSTACK_SIZE);
            if (g->ist) kstack_free((void *)g->ist, KSTACK_SIZE);
            memset(g, 0, sizeof *g);
        }
    } else {
        klog("selftest", "smp: %s: the real start is skipped", g_ncpus > 1 ? "smp=off" : "no other processor");
    }
    klog("selftest", "smp: %s", fails ? "FAIL" : "ok");
    return fails;
}
