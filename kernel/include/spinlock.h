/*
 * Spinlocks, Giant and the lock checker (SMP phase B, docs/SMP.md "Locks").
 *
 * A spinlock is a ticket lock: two 16-bit counters, a locked xadd hands out the next ticket, the holder serves the next one with a plain store,
 * and the waiters spin with `pause`. It is always taken with interrupts off (spin_lock_irqsave), so no interrupt handler on the same CPU can
 * want it while it is held, and nothing needs to be told which data interrupt handlers touch.
 *
 * Giant is the big lock of phase B: irq_save() and irq_restore() (kernel/include/cpu.h) keep their meaning, "exclusive against everything else
 * that has interrupts off", and take and give back Giant, recursively per CPU. The depth belongs to the running task: schedule() keeps it in the
 * Task across the switch, a new task starts outside every section (task_first_run gives Giant back), and the way back to ring 3 checks that
 * nothing is held. With the others parked (phase B, the default) Giant is never contended; with smp=run (phase C) every CPU that runs tasks takes it,
 * /proc/lock_stat counts how often one had to wait, and every waiter answers TLB shootdowns while it spins (smp.h's cpu_relax_serving).
 *
 * The checker (on everywhere; a report is a KWARN, counted in /proc/kstats): spinlocks are taken in increasing rank (LOCK_RANK_*), never while
 * interrupts are on, never held into schedule(); a spinlock held for more than 10 ms and a wait of more than a second are reported with the
 * place that took it. /proc/lock_stat counts acquisitions, contended acquisitions and the longest hold of each lock, Giant's included (/proc/locks
 * is the file locks', as on Linux).
 */
#ifndef K_SPINLOCK_H
#define K_SPINLOCK_H

#include "types.h"
#include "percpu.h"

/* The order (outermost first). Sleeping locks (Mutex) come before all of these; Giant before every spinlock. */
#define LOCK_RANK_GIANT     10
#define LOCK_RANK_OBJECT    20          /* a pipe's, a socket's, a tty's, an epoll set's */
#define LOCK_RANK_WAITQ     30
#define LOCK_RANK_FUTEX     40
#define LOCK_RANK_RUNQ      50
#define LOCK_RANK_ALLOC     60
#define LOCK_RANK_TEST_A    70          /* the self test's and crash=lockorder's */
#define LOCK_RANK_TEST_B    80
#define LOCK_RANK_CONSOLE   90          /* innermost: anything may log */

typedef struct Spinlock {
    volatile u16 owner;                 /* the ticket being served */
    volatile u16 next;                  /* the next ticket handed out */
    u16 rank;
    volatile u16 holder;                /* CPU index + 1 of the holder, 0 when free */
    const char *name;
    void *caller;                       /* where the holder took it */
    u64 since;                          /* TSC at that moment */
    u64 acquisitions, contended;        /* /proc/lock_stat */
    u64 longest;                        /* the longest hold, TSC counts */
    void *longest_caller;
    struct Spinlock *chain;             /* every lock that was ever taken, for /proc/lock_stat */
    volatile u32 registered;
} Spinlock;

#define SPINLOCK_INIT(nm, rk) { .name = (nm), .rank = (rk) }

void spin_lock(Spinlock *l);            /* interrupts must be off */
bool spin_trylock(Spinlock *l);
void spin_unlock(Spinlock *l);
u64  spin_lock_irqsave(Spinlock *l);
void spin_unlock_irqrestore(Spinlock *l, u64 flags);

/* Giant (the inline halves are irq_save and irq_restore in cpu.h) */
u32  giant_release_all(void);           /* interrupts off: gives the CPU's whole depth back (the page-fault path before it turns interrupts on); returns it */
void giant_reacquire(u32 depth);        /* interrupts off: takes that depth again */
void giant_panic_take(void);            /* the panic, the others stopped: Giant is this CPU's from now on, whoever held it (never given back) */
void giant_check_user_return_slow(void);
static inline void giant_check_user_return(void) {      /* on the way back to ring 3: nothing may be held */
    Cpu *c = this_cpu();
    if (unlikely(c->giant_depth | c->nheld)) giant_check_user_return_slow();
}
void giant_task_start(void);            /* a new task's first instructions: it holds nothing */
bool giant_held(void);                  /* this CPU holds Giant */

void lockcheck_schedule(void);          /* schedule() is about to switch: no spinlock may be held */
bool lockcheck_crash(const char *kind); /* crash=lockorder: a deliberate wrong order, which the checker must report */
int  spinlock_selftest(void);           /* "selftest": tickets, the rank rule, Giant's depth across schedule(), the clock's sequence count */

#endif
