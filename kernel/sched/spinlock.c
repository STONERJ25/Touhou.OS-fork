/*
 * Spinlocks, Giant and the lock checker (kernel/include/spinlock.h; SMP phase B, docs/SMP.md "Locks"). Written from the design in docs/SMP.md:
 * a ticket lock (one locked xadd to draw a ticket, a plain store to serve the next), Giant as a recursive per-CPU hold whose depth the running
 * task owns, and the checker's rules. Atomics are the compiler's __atomic builtins (lock-prefixed instructions on x86-64).
 */
#include "spinlock.h"
#include "smp.h"
#include "kernel.h"
#include "cpu.h"
#include "percpu.h"
#include "task.h"
#include "irq.h"
#include "vfs.h"
#include "initcall.h"
#include "arch.h"
#include "seqcount.h"
#include "cmdline.h"

static Spinlock g_giant = SPINLOCK_INIT("giant", LOCK_RANK_GIANT);
static Spinlock *volatile g_locks;      /* every spinlock taken so far (and Giant), newest first, for /proc/lock_stat */

static u64 tsc_per_ms(void) { u64 m = timer_tsc_mhz(); return m ? m * 1000 : 0; }

static void register_lock(Spinlock *l) {
    if (__atomic_load_n(&l->registered, __ATOMIC_RELAXED)) return;                          /* (the usual case: no locked instruction) */
    if (__atomic_exchange_n(&l->registered, 1, __ATOMIC_ACQ_REL)) return;
    Spinlock *head = __atomic_load_n(&g_locks, __ATOMIC_ACQUIRE);
    do l->chain = head;
    while (!__atomic_compare_exchange_n(&g_locks, &head, l, false, __ATOMIC_RELEASE, __ATOMIC_ACQUIRE));
}

/* A report: a KWARN with the lock's name and place. Whatever locks the report itself takes (klog takes Giant) are not checked meanwhile, and the time it
 * takes to write (a backtrace on a 115 200 baud line: milliseconds) is not counted against the spinlocks this CPU holds. */
static void excuse(Cpu *c, u64 dt) {
    for (u32 i = 0; i < c->nheld && i < LOCKCHECK_DEPTH; i++) c->held[i]->since += dt;
}
#define REPORT(c, ...) do { if (!(c)->lockcheck_busy) { (c)->lockcheck_busy = 1; u64 _t0 = rdtsc(); KWARN(__VA_ARGS__); excuse((c), rdtsc() - _t0); \
                                                         (c)->lockcheck_busy = 0; } } while (0)

/* The rank rule, as a pure function for the self test: may a CPU that holds `held` (n of them, innermost last) and Giant (giant) take `l`? Returns the
 * lock that is in the way, or NULL. Giant itself never stands in the way of a spinlock (it is outermost). */
static const Spinlock *rank_conflict(Spinlock *const *held, u32 n, const Spinlock *l) {
    for (u32 i = 0; i < n; i++)
        if (held[i] == l || held[i]->rank >= l->rank) return held[i];
    return NULL;
}

static void check_acquire(Cpu *c, Spinlock *l, void *caller) {
    if (c->lockcheck_busy) return;
    if (read_rflags() & RFLAGS_IF)
        REPORT(c, "lock checker: spinlock %s taken with interrupts on (at %p)", l->name, caller);
    const Spinlock *in_way = rank_conflict(c->held, c->nheld, l);
    if (in_way == l)
        REPORT(c, "lock checker: spinlock %s taken again by the CPU that holds it (at %p, first at %p): a deadlock", l->name, caller, l->caller);
    else if (in_way)
        REPORT(c, "lock checker: lock order: %s (rank %u) taken at %p while %s (rank %u, taken at %p) is held", l->name, l->rank, caller, in_way->name,
               in_way->rank, in_way->caller);
}

static void lock_ticket(Spinlock *l, void *caller) {
    Cpu *c = this_cpu();
    register_lock(l);
    check_acquire(c, l, caller);
    u16 me = __atomic_fetch_add(&l->next, 1, __ATOMIC_ACQUIRE);
    if (__atomic_load_n(&l->owner, __ATOMIC_ACQUIRE) != me) {
        l->contended++;
        u64 t0 = rdtsc(), second = tsc_per_ms() * 1000;
        bool said = false;
        while (__atomic_load_n(&l->owner, __ATOMIC_ACQUIRE) != me) {
            cpu_relax_serving(c);                                       /* a shootdown that waits for this CPU is answered meanwhile (ipi.c) */
            if (!said && second && rdtsc() - t0 > second) {
                said = true;
                REPORT(c, "lock checker: CPU %u has waited a second for %s, held by CPU %d since it was taken at %p", c->index, l->name, (int)l->holder - 1, l->caller);
            }
        }
    }
    l->holder = (u16)(c->index + 1);
    l->caller = caller;
    l->since = rdtsc();
    l->acquisitions++;
}

static void unlock_ticket(Spinlock *l) {
    u64 held = rdtsc() - l->since;
    if (held > l->longest) { l->longest = held; l->longest_caller = l->caller; }
    l->holder = 0;
    __atomic_store_n(&l->owner, (u16)(l->owner + 1), __ATOMIC_RELEASE);
}

void spin_lock(Spinlock *l) {
    void *caller = __builtin_return_address(0);
    Cpu *c = this_cpu();
    lock_ticket(l, caller);
    if (c->nheld < LOCKCHECK_DEPTH) c->held[c->nheld] = l;
    c->nheld++;
}

bool spin_trylock(Spinlock *l) {
    u16 me = __atomic_load_n(&l->next, __ATOMIC_RELAXED);
    if (__atomic_load_n(&l->owner, __ATOMIC_ACQUIRE) != me) return false;
    u16 want = (u16)(me + 1);
    if (!__atomic_compare_exchange_n(&l->next, &me, want, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) return false;
    Cpu *c = this_cpu();
    register_lock(l);
    l->holder = (u16)(c->index + 1);
    l->caller = __builtin_return_address(0);
    l->since = rdtsc();
    l->acquisitions++;
    if (c->nheld < LOCKCHECK_DEPTH) c->held[c->nheld] = l;
    c->nheld++;
    return true;
}

void spin_unlock(Spinlock *l) {
    Cpu *c = this_cpu();
    u32 n = c->nheld < LOCKCHECK_DEPTH ? c->nheld : LOCKCHECK_DEPTH;
    for (u32 i = n; i-- > 0;)                                           /* (usually the innermost) */
        if (c->held[i] == l) {
            for (u32 j = i; j + 1 < n; j++) c->held[j] = c->held[j + 1];
            break;
        }
    if (c->nheld) c->nheld--;
    u64 ms = tsc_per_ms();
    if (ms && rdtsc() - l->since > 10 * ms)
        REPORT(c, "lock checker: spinlock %s held for %lu ms (taken at %p)", l->name, (unsigned long)((rdtsc() - l->since) / ms), l->caller);
    unlock_ticket(l);
}

u64 spin_lock_irqsave(Spinlock *l) {
    u64 f = read_rflags();
    cli();
    void *caller = __builtin_return_address(0);
    Cpu *c = this_cpu();
    lock_ticket(l, caller);
    if (c->nheld < LOCKCHECK_DEPTH) c->held[c->nheld] = l;
    c->nheld++;
    return f;
}

void spin_unlock_irqrestore(Spinlock *l, u64 flags) {
    spin_unlock(l);
    if (flags & RFLAGS_IF) sti();
}

/* ------------------------------------------------------------------ Giant */

/* Giant is taken at every irq_save of depth 0, thousands of times a second: its path is kept to what it must do (one locked xadd, the holder, the place)
 * and the checker's one rule about it (no spinlock may be held: Giant comes first). Its hold times cost two TSC reads per hold and are measured only with
 * "lockstat" on the command line (/proc/lock_stat says so); the 10 ms rule is not applied to it (a long interrupts-off section is a measurement here). */
static bool g_lockstat;

static NOINLINE void giant_wait(Cpu *c, u16 me) {
    g_giant.contended++;
    u64 t0 = rdtsc(), second = tsc_per_ms() * 1000;
    bool said = false;
    while (__atomic_load_n(&g_giant.owner, __ATOMIC_ACQUIRE) != me) {
        cpu_relax_serving(c);                                           /* the holder may be waiting for this CPU's answer to a shootdown (ipi.c) */
        if (!said && second && rdtsc() - t0 > second) {
            said = true;
            REPORT(c, "lock checker: CPU %u has waited a second for Giant, held by CPU %d since it was taken at %p", c->index, (int)g_giant.holder - 1, g_giant.caller);
        }
    }
}

void giant_lock_slow(Cpu *c) {
    void *caller = __builtin_return_address(0);                         /* irq_save is inline: this is where it was called */
    if (unlikely(c->nheld) && !c->lockcheck_busy)
        REPORT(c, "lock checker: Giant taken at %p while spinlock %s is held (Giant comes first)", caller, c->held[c->nheld - 1]->name);
    u16 me = __atomic_fetch_add(&g_giant.next, 1, __ATOMIC_ACQUIRE);
    if (unlikely(__atomic_load_n(&g_giant.owner, __ATOMIC_ACQUIRE) != me)) giant_wait(c, me);
    g_giant.holder = (u16)(c->index + 1);
    g_giant.caller = caller;
    g_giant.acquisitions++;
    c->giant_caller = caller;
    if (unlikely(g_lockstat)) g_giant.since = c->giant_since = rdtsc();
}

void giant_unlock_slow(Cpu *c) {
    (void)c;
    if (unlikely(g_lockstat)) {
        u64 held = rdtsc() - g_giant.since;
        if (held > g_giant.longest) { g_giant.longest = held; g_giant.longest_caller = g_giant.caller; }
    }
    g_giant.holder = 0;
    __atomic_store_n(&g_giant.owner, (u16)(g_giant.owner + 1), __ATOMIC_RELEASE);
}

void giant_underflow(void) {
    Cpu *c = this_cpu();
    REPORT(c, "lock checker: irq_restore without an irq_save (Giant's depth is already 0) at %p", __builtin_return_address(0));
}

bool giant_held(void) { return this_cpu()->giant_depth != 0; }

/* The panic, once the other processors are stopped (or did not answer within its wait): Giant becomes this CPU's whoever held it, so that the panic's
 * log lines (printk takes Giant) cannot wait for a processor that will never let go. A ticket of its own, served at once; the stopped processors'
 * tickets are skipped for good. Nothing gives it back: the panic never returns. */
void giant_panic_take(void) {
    Cpu *c = this_cpu();
    if (c->giant_depth) return;
    u16 t = __atomic_fetch_add(&g_giant.next, 1, __ATOMIC_ACQ_REL);
    __atomic_store_n(&g_giant.owner, t, __ATOMIC_RELEASE);
    g_giant.holder = (u16)(c->index + 1);
    c->giant_depth = 1;
}

u32 giant_release_all(void) {
    Cpu *c = this_cpu();
    u32 d = c->giant_depth;
    if (d) { c->giant_depth = 0; giant_unlock_slow(c); }
    return d;
}

void giant_reacquire(u32 depth) {
    if (!depth) return;
    Cpu *c = this_cpu();
    if (c->giant_depth++ == 0) giant_lock_slow(c);
    c->giant_depth += depth - 1;
}

void giant_task_start(void) { giant_release_all(); }

void giant_check_user_return_slow(void) {
    Cpu *c = this_cpu();
    if (c->giant_depth) REPORT(c, "lock checker: going back to user mode with Giant held (depth %u, taken at %p)", c->giant_depth, c->giant_caller);
    if (c->nheld) REPORT(c, "lock checker: going back to user mode with spinlock %s held", c->held[0]->name);
    giant_release_all();                                                /* (go on as if it had been given back: the report counts) */
}

void lockcheck_schedule(void) {
    Cpu *c = this_cpu();
    if (unlikely(c->nheld)) REPORT(c, "lock checker: schedule() with spinlock %s held (taken at %p)", c->held[c->nheld - 1]->name, c->held[c->nheld - 1]->caller);
}

/* ------------------------------------------------------------------ crash=lockorder */

static Spinlock g_test_a = SPINLOCK_INIT("test-a", LOCK_RANK_TEST_A);
static Spinlock g_test_b = SPINLOCK_INIT("test-b", LOCK_RANK_TEST_B);

bool lockcheck_crash(const char *kind) {
    if (strcmp(kind, "lockorder")) return false;
    klog("Eiki", "crash=lockorder: taking test-b (rank %u), then test-a (rank %u): the lock checker must object", LOCK_RANK_TEST_B, LOCK_RANK_TEST_A);
    u64 f = spin_lock_irqsave(&g_test_b);
    spin_lock(&g_test_a);
    spin_unlock(&g_test_a);
    spin_unlock_irqrestore(&g_test_b, f);
    klog("Eiki", "crash=lockorder: both released; the kernel goes on");
    return true;
}

/* ------------------------------------------------------------------ /proc/lock_stat */

static size_t gen_locks(char *b, size_t cap) {
    u64 ms = tsc_per_ms();
    size_t n = (size_t)snprintf(b, cap, "%-16s %4s %12s %10s %12s  %s\n", "LOCK", "RANK", "ACQUIRED", "CONTENDED", "LONGEST_US", "LONGEST_AT");
    register_lock(&g_giant);
    for (Spinlock *l = __atomic_load_n(&g_locks, __ATOMIC_ACQUIRE); l && n + 100 < cap; l = l->chain) {
        u64 us = ms ? l->longest * 1000 / ms : 0;
        u64 off = 0;
        const char *sym = l->longest_caller ? ksym_lookup((u64)l->longest_caller, &off) : NULL;
        char where[64];
        if (sym) snprintf(where, sizeof where, "%s+%#lx", sym, (unsigned long)off);
        else snprintf(where, sizeof where, "%p", l->longest_caller);
        n += (size_t)snprintf(b + n, cap - n, "%-16s %4u %12lu %10lu %12lu  %s\n", l->name, l->rank, (unsigned long)l->acquisitions, (unsigned long)l->contended,
                              (unsigned long)us, where);
    }
    u32 depth = 0, held = 0;
    for (int i = 0; i < SMP_MAX_CPUS; i++) if (g_percpu[i].online) { depth += g_percpu[i].giant_depth; held += g_percpu[i].nheld; }
    n += (size_t)snprintf(b + n, cap - n, "giant: held by CPU %d now (the reader's own section), %u spinlocks held; lock checker reports: %lu (in /proc/kstats); "
                          "Giant's hold times are %s\n", (int)g_giant.holder - 1, held, (unsigned long)kwarn_count(),
                          g_lockstat ? "measured (lockstat)" : "not measured (lockstat on the command line measures them: two TSC reads per hold)");
    (void)depth;
    return n;
}

/* (/proc/locks is the file locks', as on Linux: kernel/fs/filelock.c. These statistics are /proc/lock_stat, Linux's name for its own.) */
static void locks_init(void) {
    g_lockstat = cmdline_flag("lockstat");
    procfs_register("lock_stat", gen_locks);
}
INITCALL(locks_init);

/* ------------------------------------------------------------------ self test */

#define LCHECK(cond) do { if (!(cond)) { fails++; printk("  FAIL spinlock.c:%d: %s\n", __LINE__, #cond); } } while (0)

static volatile u32 g_st_depth_seen;
static volatile int g_st_phase;

/* A task that holds Giant twice (depth 2) while it sleeps: the depth must come back to it, and the others must run at their own depth meanwhile. */
static void depth_sleeper(void *arg) {
    (void)arg;
    u64 a = irq_save();
    u64 b = irq_save();
    g_st_phase = 1;
    task_sleep_ms(20);                                                  /* schedule() inside a section of depth 2 (task_sleep_ms adds its own: 3) */
    g_st_depth_seen = this_cpu()->giant_depth;
    irq_restore(b);
    irq_restore(a);
    g_st_phase = 2;
}

int spinlock_selftest(void) {
    int fails = 0;
    klog("selftest", "spinlock: tickets, the rank rule, Giant's depth across schedule(), the clock's sequence count");

    /* tickets: drawn in order, served in order, wrap-around at 16 bits */
    static Spinlock t = SPINLOCK_INIT("st-ticket", LOCK_RANK_TEST_A);          /* (static: /proc/lock_stat keeps every lock ever taken) */
    t.owner = t.next = 0xFFFE;
    u64 f = spin_lock_irqsave(&t);
    LCHECK(t.next == 0xFFFF && t.owner == 0xFFFE && t.holder == 1);
    LCHECK(!spin_trylock(&t));
    spin_unlock_irqrestore(&t, f);
    LCHECK(t.owner == 0xFFFF && t.holder == 0);
    f = read_rflags();
    cli();
    LCHECK(spin_trylock(&t) && t.next == 0 && t.owner == 0xFFFF);      /* the counters wrapped */
    spin_unlock(&t);
    LCHECK(t.owner == 0 && this_cpu()->nheld == 0);
    if (f & RFLAGS_IF) sti();

    /* the rank rule */
    static Spinlock a = SPINLOCK_INIT("st-a", LOCK_RANK_TEST_A), b = SPINLOCK_INIT("st-b", LOCK_RANK_TEST_B);
    Spinlock *held1[] = { &a };
    Spinlock *held2[] = { &b };
    LCHECK(rank_conflict(held1, 1, &b) == NULL);                        /* a then b: right */
    LCHECK(rank_conflict(held2, 1, &a) == &b);                          /* b then a: wrong */
    LCHECK(rank_conflict(held1, 1, &a) == &a);                          /* a twice: a deadlock */
    LCHECK(rank_conflict(NULL, 0, &a) == NULL);

    /* Giant: nested, and the depth travels with the task */
    u32 d0 = this_cpu()->giant_depth;
    u64 x = irq_save();
    u64 y = irq_save();
    LCHECK(this_cpu()->giant_depth == d0 + 2 && giant_held());
    irq_restore(y);
    irq_restore(x);
    LCHECK(this_cpu()->giant_depth == d0);
    g_st_phase = 0;
    g_st_depth_seen = 0;
    Task *s = task_create_detached("st-giant", depth_sleeper, NULL);
    LCHECK(s != NULL);
    for (int i = 0; i < 2000 && g_st_phase != 1; i++) task_sleep_ms(1);
    LCHECK(g_st_phase == 1);
    LCHECK(this_cpu()->giant_depth == d0);                              /* the sleeper's depth did not come along */
    for (int i = 0; i < 2000 && g_st_phase != 2; i++) task_sleep_ms(1);
    LCHECK(g_st_phase == 2 && g_st_depth_seen == 2);
    LCHECK(this_cpu()->giant_depth == d0);
    klog("selftest", "spinlock: the sleeper came back at depth %u (2 expected); this task is at %u", g_st_depth_seen, this_cpu()->giant_depth);

    /* the sequence count: a reader sees a write in progress and one that happened meanwhile, and nothing when nothing happened */
    SeqCount sc = { 0 };
    u32 s0 = seq_read_begin(&sc);
    LCHECK(!seq_read_retry(&sc, s0));
    seq_write_begin(&sc);
    LCHECK(seq_read_retry(&sc, s0));                                    /* odd: a writer is inside */
    seq_write_end(&sc);
    LCHECK(seq_read_retry(&sc, s0));                                    /* even again, but not the same */
    u32 s1 = seq_read_begin(&sc);
    LCHECK(!seq_read_retry(&sc, s1) && s1 == 2);
    u64 u1 = uptime_ns(), u2 = uptime_ns();
    LCHECK(u2 >= u1);

    klog("selftest", "spinlock: %s", fails ? "FAIL" : "ok");
    return fails;
}
