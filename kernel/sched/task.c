/* Round-robin preemptive scheduler. All tasks live on one circular list (for /proc, the sleeper scan and the lookups); the READY ones also wait in
 * one FIFO, the run queue, from which every processor that runs tasks takes the oldest one it may run (SMP phase C, docs/SMP.md "The scheduler").
 * Critical sections are interrupt-disabled regions, which also hold Giant (kernel/include/cpu.h, docs/SMP.md); the run queue is Giant's too. What
 * used to be the scheduler's globals (the running task, the idle task, the reap list, need_resched, the tick's flags, the loaded FS and user GS bases)
 * lives in the CPU's own record (kernel/include/percpu.h).
 *
 * Several processors (phase C, "smp=run"): a switch holds Giant from the moment the old task decides to stop until the new one runs, and the new one
 * lets go of it (the xv6 way): another processor can take the old task from the queue only once its registers are saved. Each task says on which
 * processor it runs (on_cpu): a task that is picked while it runs elsewhere is a bug the queue reports and steps around. Each processor has its own idle
 * task and its own reap list; kernel threads run on CPU 0 only (cpu_mask: the drivers' threads were written for one processor), the kernel halves of
 * user processes anywhere. CPU 0 keeps the global tick work (sched_tick: the sleepers, alarms, POSIX timers); every processor's own tick charges its
 * task and counts its slice down (sched_ap_tick); an idle processor looks at the queue at its next tick (the reschedule IPI is phase D's). */
#include "task.h"
#include "kernel.h"
#include "cpu.h"
#include "mm.h"
#include "irq.h"
#include "process.h"
#include "percpu.h"
#include "spinlock.h"
#include "smp.h"

extern char boot_stack_top[];

bool (*g_signal_pending_hook)(void);
static Task g_boot_task;
static Task *g_list;
static int g_next_tid = 1;
static int g_nuser_threads;             /* Tasks that belong to a Process (all user threads, in every process) */
static u8 g_fpu_default[512] ALIGNED(16);
static Task *g_rq_head, *g_rq_tail;     /* the run queue: READY tasks, oldest first (Giant) */
static u64 g_rq_len;
static u32 g_twice_reports;             /* tasks found READY in the queue while they still ran on another processor (a wake-up outside Giant) */

#define CPU_ALL  0xFFFFFFFFu
#define CPU_BIT(i) (1u << (i))

static inline void fpu_save(u8 *area) { __asm__ volatile ("fxsave (%0)" : : "r"(area) : "memory"); }
static inline void fpu_restore(const u8 *area) { __asm__ volatile ("fxrstor (%0)" : : "r"(area) : "memory"); }

static void list_add(Task *t) {
    if (!g_list) {
        t->next = t;
        g_list = t;
    } else {
        t->next = g_list->next;
        g_list->next = t;
    }
}

static void list_remove(Task *t) {
    Task *p = g_list;
    while (p->next != t) p = p->next;
    if (p == t) {
        g_list = NULL;
    } else {
        p->next = t->next;
        if (g_list == t) g_list = p;
    }
}

/* ---- the run queue (Giant) ---- */

static void rq_add(Task *t) {
    if (t->on_rq) return;
    t->on_rq = true;
    t->rq_next = NULL;
    if (g_rq_tail) g_rq_tail->rq_next = t;
    else g_rq_head = t;
    g_rq_tail = t;
    g_rq_len++;
}

static void rq_unlink(Task *prev, Task *t) {
    if (prev) prev->rq_next = t->rq_next;
    else g_rq_head = t->rq_next;
    if (g_rq_tail == t) g_rq_tail = prev;
    t->rq_next = NULL;
    t->on_rq = false;
    g_rq_len--;
}

/* The oldest READY task this processor may run. A task that is no longer READY is dropped on the way (its state is the truth, the queue only the order);
 * one that runs on another processor at this moment stays where it is (it can only be there after a wake-up that did not hold Giant: reported once). */
static Task *rq_take(Cpu *c) {
    Task *prev = NULL;
    for (Task *t = g_rq_head, *n; t; t = n) {
        n = t->rq_next;
        if (t->state != TASK_READY) { rq_unlink(prev, t); continue; }
        if (!(t->cpu_mask & CPU_BIT(c->index))) { prev = t; continue; }
        if (t->on_cpu && t != c->cur_task) {
            if (!g_twice_reports++) KWARN("scheduler: '%s' (tid %d) is READY in the queue while it runs on CPU %u: left there", t->name, t->tid, t->on_cpu - 1);
            prev = t;
            continue;
        }
        rq_unlink(prev, t);
        return t;
    }
    return NULL;
}

void task_make_ready(Task *t) {
    t->state = TASK_READY;
    rq_add(t);
}

u64 sched_queue_length(void) { return g_rq_len; }

static Task *task_create_common(const char *name, void (*entry)(void *), void *arg, bool detached, Process *proc);
static Task *task_build(const char *name, void (*entry)(void *), void *arg, bool detached, Process *proc);

/* Threads of a process hang off Process.threads. Both helpers run with interrupts disabled (the lock of this data). */
static void thread_link(Process *p, Task *t) {
    t->tgid = p->pid;
    t->thread_next = p->threads;
    p->threads = t;
    p->nthreads++;
    if (!p->task) p->task = t;
    g_nuser_threads++;
}

void thread_unlink(Process *p, Task *t) {
    for (Task **pp = &p->threads; *pp; pp = &(*pp)->thread_next)
        if (*pp == t) { *pp = t->thread_next; break; }
    t->thread_next = NULL;
    p->dead_ticks += t->cpu_ticks;                  /* the CPU time of the process keeps what this thread used */
    p->dead_utime += t->utime_ticks;
    p->nthreads--;
    g_nuser_threads--;
    if (p->task == t) p->task = p->threads;
}

int thread_count(void) { return g_nuser_threads; }

/* The CPU time a process has used, in timer ticks (TIMER_HZ per second): `user` is the part that interrupted user mode, `total` adds the kernel's work for it.
 * The living threads are added to what the dead ones left behind. The ticks are sampled: a tick is charged to whoever runs when it arrives. */
void process_cpu_ticks(const Process *p, u64 *user, u64 *total) {
    u64 f = irq_save();
    u64 u = p->dead_utime, t = p->dead_ticks;
    for (const Task *th = p->threads; th; th = th->thread_next) { u += th->utime_ticks; t += th->cpu_ticks; }
    irq_restore(f);
    if (user) *user = u;
    if (total) *total = t;
}

void task_set_fs_base(Task *t, u64 base) {
    u64 f = irq_save();
    Cpu *c = this_cpu();
    t->fs_base = base;
    if (t == c->cur_task && t->proc && base != c->fs_loaded) { wrmsr(MSR_FS_BASE, base); c->fs_loaded = base; }
    irq_restore(f);
}

/* The user GS base waits in IA32_KERNEL_GS_BASE while the kernel runs (IA32_GS_BASE is the CPU's record); the SWAPGS on the way back to ring 3
 * makes it the program's GS base (isr.asm, syscall.asm). */
void task_set_gs_base(Task *t, u64 base) {
    u64 f = irq_save();
    Cpu *c = this_cpu();
    t->gs_base = base;
    if (t == c->cur_task && t->proc && base != c->user_gs_loaded) { wrmsr(MSR_KERNEL_GS, base); c->user_gs_loaded = base; }
    irq_restore(f);
}

static void idle_loop(void *arg) {
    (void)arg;
    for (;;) hlt();
}

void sched_init(void) {
    /* The context kmain is running in becomes an ordinary task; a dedicated idle thread runs only when nothing else can. */
    memset(&g_boot_task, 0, sizeof g_boot_task);
    strlcpy(g_boot_task.name, "kmain", sizeof g_boot_task.name);
    g_boot_task.tid = g_next_tid++;
    g_boot_task.state = TASK_RUNNING;
    g_boot_task.kstack_top = (u64)boot_stack_top;
    g_boot_task.pml4 = vmm_kernel_pml4();
    g_boot_task.slice = SCHED_SLICE;
    g_boot_task.cpu_mask = CPU_BIT(0);
    g_boot_task.on_cpu = 1;
    this_cpu()->cur_task = &g_boot_task;
    this_cpu()->loaded_pml4 = g_boot_task.pml4;
    this_cpu()->scheduling = 1;
    list_add(&g_boot_task);
    fpu_save(g_fpu_default);
    tss_set_rsp0((u64)boot_stack_top);

    Task *idle = task_build("idle", idle_loop, NULL, false, NULL);     /* never in the run queue: a processor runs its own idle task when the queue has nothing for it */
    if (!idle) panic("cannot create the idle task");
    u64 f = irq_save();
    idle->tid = g_next_tid++;
    idle->state = TASK_READY;
    list_add(idle);
    irq_restore(f);
    this_cpu()->idle = idle;
}

/* An application processor's idle task is the context it starts in (smp.c's ap_main, on its start stack): only a record is needed. Not on the list of
 * tasks (/proc shows CPU 0's idle task as the machine's), never in the run queue. */
Task *sched_idle_create(u32 cpu, u64 stack_top) {
    Task *t = kzalloc(sizeof(Task));
    if (!t) return NULL;
    strlcpy(t->name, "idle", sizeof t->name);
    t->kstack_top = stack_top;
    t->pml4 = vmm_kernel_pml4();
    t->cpu_mask = CPU_BIT(cpu);
    t->state = TASK_RUNNING;
    t->on_cpu = cpu + 1;
    t->slice = SCHED_SLICE;
    u64 f = irq_save();
    t->tid = g_next_tid++;
    irq_restore(f);
    return t;
}

NORETURN void sched_ap_enter(Task *idle) {
    Cpu *c = this_cpu();
    c->cur_task = idle;
    c->idle = idle;
    c->loaded_pml4 = read_cr3();
    tss_set_rsp0(idle->kstack_top);
    __atomic_store_n(&c->scheduling, 1, __ATOMIC_RELEASE);
    __atomic_add_fetch(&g_smp_others_running, 1, __ATOMIC_ACQ_REL);
    lapic_timer_ap_start();
    for (;;) {
        sti();
        hlt();
    }
}

void task_print_current(void) {
    Task *t = this_cpu()->cur_task;
    if (t) printk("task: %s (tid %d)\n", t->name, t->tid);
}

/* Frees the stacks of dead detached tasks this CPU has left (never the stack it runs on). Giant is held (inside the switch). With other processors
 * running, a stack's translations may sit in their TLBs too (it ran there, or they wrote its first frame): kstack_free unmaps it here only, so the
 * range is shot down on the others before anything can be given the slot or its pages again (Giant keeps kstack_alloc and the allocators out meanwhile). */
static void reap_dead(void) {
    Cpu *c = this_cpu();
    Task *z = c->reap;
    c->reap = NULL;
    while (z) {
        Task *n = z->wq_next;
        list_remove(z);
        kstack_free(z->kstack, KSTACK_SIZE);
        tlb_shootdown_kernel((u64)z->kstack, (u64)z->kstack + KSTACK_SIZE);
        kfree(z->fpu);
        kfree(z);
        z = n;
    }
}

/* The other side of a switch, on whichever processor this task now runs: the task the processor left is no longer running anywhere. */
static inline void finish_switch(void) {
    Cpu *c = this_cpu();
    Task *left = c->switch_prev;
    c->switch_prev = NULL;
    if (left) __atomic_store_n(&left->on_cpu, 0, __ATOMIC_RELEASE);
}

static void reap(void) {
    if (this_cpu()->reap) reap_dead();
}

/* Runs on a new task's own stack right before its entry function (task_entry_trampoline) or its first return to ring 3 (fork_child_start). It came out
 * of the schedule() of whatever ran before it, inside that schedule()'s section: it starts outside every section, so Giant is given back. */
void task_first_run(void) {
    finish_switch();
    reap_dead();
    giant_task_start();
}

/* The time slice, in ticks, for a nice value: SCHED_SLICE at 0, 1 tick at 19, 110 at -20. The round robin itself is unchanged, so
 * two busy threads share the CPU in proportion to their slices (a nice-19 thread gets about a tenth of a nice-0 one). */
static int slice_for(int nice) {
    if (nice > 0) {
        int s = SCHED_SLICE - (nice * (SCHED_SLICE - 1) + 18) / 19;
        return s < 1 ? 1 : s;
    }
    return SCHED_SLICE + (-nice) * 5;
}

void schedule(void) {
    u64 f = irq_save();
    Cpu *c = this_cpu();
    Task *prev = c->cur_task;
    if (prev->state != TASK_RUNNING) prev->kspin = 0;           /* it chose to sleep, block or end: not a task that never gives the CPU up (the lockup detector) */
    bool keep = prev != c->idle && prev->state == TASK_RUNNING && (prev->cpu_mask & CPU_BIT(c->index));
    Task *next = rq_take(c);
    if (!next) next = keep ? prev : c->idle;
    if (next != prev) {
        if (prev->state == TASK_RUNNING) {
            prev->state = TASK_READY;
            if (prev != c->idle) rq_add(prev);                  /* the end of the queue: round robin */
        }
        next->state = TASK_RUNNING;
        next->slice = slice_for(next->nice);
        __atomic_store_n(&next->on_cpu, c->index + 1, __ATOMIC_RELAXED);
        c->cur_task = next;
        tss_set_rsp0(next->kstack_top);
        if (next->pml4 != prev->pml4 || next->pml4 != c->loaded_pml4) {
            c->loaded_pml4 = next->pml4;                        /* first: a shootdown chooses its targets by it (ipi.c) */
            vmm_switch(next->pml4);
        }
        if (next->proc && next->fs_base != c->fs_loaded) { wrmsr(MSR_FS_BASE, next->fs_base); c->fs_loaded = next->fs_base; }
        if (next->proc && next->gs_base != c->user_gs_loaded) { wrmsr(MSR_KERNEL_GS, next->gs_base); c->user_gs_loaded = next->gs_base; }
        if (prev->fpu) fpu_save(prev->fpu);
        if (next->fpu) fpu_restore(next->fpu);
        lockcheck_schedule();                   /* (no spinlock may be held into a switch; Giant may: its depth goes with the task) */
        prev->giant_depth = c->giant_depth;
        c->switch_prev = prev;
        context_switch(&prev->rsp, next->rsp);
        this_cpu()->giant_depth = prev->giant_depth;    /* this task again (on whichever CPU picked it): its own depth */
        finish_switch();
        reap();
    } else {
        if (prev->state == TASK_READY) prev->state = TASK_RUNNING;     /* (taken from the queue by itself: see rq_take) */
        prev->slice = slice_for(prev->nice);
    }
    irq_restore(f);
}

/* The running task goes to CPU 0 and stays there until sched_unpin: a look at a register of core 0 (thermal.c), power off and restart (the firmware's reset
 * call and the chipset's registers are expected from the boot processor; Linux moves there too). The next schedule() puts it in the queue, where only
 * CPU 0 takes it. Interrupts on (it may switch); returns the mask it had. */
u32 sched_pin_cpu0(void) {
    u64 f = irq_save();
    u32 old = current->cpu_mask;
    current->cpu_mask = CPU_BIT(0);
    while (this_cpu()->index != 0) schedule();
    irq_restore(f);
    return old;
}

void sched_unpin(u32 old) {
    u64 f = irq_save();
    current->cpu_mask = old;
    irq_restore(f);
}

void sched_move_to_cpu0(void) { (void)sched_pin_cpu0(); }

void task_on_trap_return(TrapFrame *tf) {
    Cpu *cpu = this_cpu();
    if (cpu->tick_pending) {                    /* the interrupt that has just been handled was the timer's: its frame says what it interrupted */
        cpu->tick_pending = false;
        Task *c = cpu->cur_task;
        if (c->proc) {
            bool user = (tf->cs & 3) == 3;
            if (user) c->utime_ticks += cpu->tick_charge;
            if (c->proc->itimer_virt | c->proc->itimer_prof) ktimers_cpu_tick(c->proc, user, cpu->tick_charge);        /* setitimer(ITIMER_VIRTUAL, ITIMER_PROF) */
        }
        lockup_tick(c, tf, c == cpu->idle);                                                         /* the soft-lockup detector (kernel/sched/watchdog.c) */
    }
    if (cpu->need_resched) {
        cpu->need_resched = false;
        schedule();
    }
    if ((tf->cs & 3) == 3) signal_deliver(tf);
}

static void wq_unlink(Task *t) {
    WaitQueue *wq = t->wq;
    if (!wq) return;
    Task *prev = NULL;
    for (Task *p = wq->head; p; prev = p, p = p->wq_next) {
        if (p != t) continue;
        if (prev) prev->wq_next = p->wq_next;
        else wq->head = p->wq_next;
        if (wq->tail == p) wq->tail = prev;
        break;
    }
    t->wq = NULL;
    t->wq_next = NULL;
}

void task_interrupt(Task *t) {
    u64 f = irq_save();
    if (t->intr && (t->state == TASK_BLOCKED || t->state == TASK_SLEEPING)) {
        if (t->state == TASK_BLOCKED) wq_unlink(t);
        task_make_ready(t);
    }
    irq_restore(f);
}

/* Every processor's own part of a tick: the CPU time goes to its running task, its slice counts down, task_on_trap_return feeds the lockup detector
 * and the process's virtual and profiling timers. An idle processor looks at the queue (CPU 0 at every tick, as before; another one only when the
 * queue holds something). */
static void cpu_tick(Cpu *c, u32 charge) {
    Task *cur = c->cur_task;
    cur->cpu_ticks += charge;                       /* the ticks of real time since the previous one (kernel/drivers/timer.c, tick_charge): usually 1 */
    c->tick_charge = charge;
    c->tick_pending = true;
    if (cur == c->idle) {
        if (!c->index || g_rq_head) c->need_resched = true;
    } else if (--cur->slice <= 0) c->need_resched = true;
}

/* CPU 0's tick (timer.c): the global work, then its own part. */
void sched_tick(u32 charge) {
    u64 now = uptime_ms();
    if (g_alarms_armed) alarm_tick(now);
    if (g_ktimers_armed) ktimers_tick(now);         /* POSIX timers (kernel/linux/timers.c) */
    Task *t = g_list;
    if (t) {
        do {
            if ((t->state == TASK_SLEEPING || (t->state == TASK_BLOCKED && t->timed)) && now >= t->wake_ms) {
                if (t->state == TASK_BLOCKED) {
                    wq_unlink(t);
                    t->timed_out = true;
                }
                task_make_ready(t);
            }
            t = t->next;
        } while (t != g_list);
    }
    cpu_tick(this_cpu(), charge);
}

/* The CPU time an application processor's tick stands for, from the clock (timer.c's tick_charge does the same for CPU 0): usually 1. */
#define AP_NS_PER_TICK (1000000000ULL / TIMER_HZ)
static u32 ap_charge(Cpu *c) {
    u64 now = uptime_ns();
    if (!c->tick_last_ns || now < c->tick_last_ns) { c->tick_last_ns = now; return 1; }
    u64 d = now - c->tick_last_ns + c->tick_carry_ns;
    c->tick_last_ns = now;
    if (d > 1000000000ULL) { c->tick_carry_ns = 0; return 1; }
    u64 n = d / AP_NS_PER_TICK;
    c->tick_carry_ns = d - n * AP_NS_PER_TICK;
    return (u32)n;
}

void sched_ap_tick(const TrapFrame *tf) {
    lapic_eoi();                                    /* first: the handler may switch tasks */
    Cpu *c = this_cpu();
    c->ticks++;
    c->last_rip = tf->rip;
    cpu_tick(c, ap_charge(c));
}

/* A task's record, stack and first frame, not yet visible to the scheduler. Kernel threads run on CPU 0 only in phase C; the kernel half of a user
 * process (proc) anywhere. */
static Task *task_build(const char *name, void (*entry)(void *), void *arg, bool detached, Process *proc) {
    Task *t = kzalloc(sizeof(Task));
    if (!t) return NULL;
    t->cpu_mask = proc ? CPU_ALL : CPU_BIT(0);
    t->kstack = kstack_alloc(KSTACK_SIZE);
    if (!t->kstack) { kfree(t); return NULL; }
    t->kstack_top = (u64)t->kstack + KSTACK_SIZE;
    strlcpy(t->name, name, sizeof t->name);
    t->entry = entry;
    t->arg = arg;
    t->detached = detached;
    t->pml4 = vmm_kernel_pml4();
    if (proc) {
        t->proc = proc;
        t->fpu = kmalloc(512);
        if (!t->fpu) { kstack_free(t->kstack, KSTACK_SIZE); kfree(t); return NULL; }
        memcpy(t->fpu, g_fpu_default, 512);
    }

    u64 *frame = (u64 *)(t->kstack_top - 72);
    frame[0] = 0;                       /* r15 */
    frame[1] = 0;                       /* r14 */
    frame[2] = (u64)arg;                /* r13 */
    frame[3] = (u64)entry;              /* r12 */
    frame[4] = 0;                       /* rbx */
    frame[5] = 0;                       /* rbp */
    frame[6] = (u64)task_entry_trampoline;
    frame[7] = 0;
    t->rsp = (u64)frame;

    return t;
}

static Task *task_create_common(const char *name, void (*entry)(void *), void *arg, bool detached, Process *proc) {
    Task *t = task_build(name, entry, arg, detached, proc);
    if (!t) return NULL;
    u64 f = irq_save();
    t->tid = g_next_tid++;
    if (proc) { t->utid = proc->pid; t->nice = proc->nice; thread_link(proc, t); }
    list_add(t);
    task_make_ready(t);
    irq_restore(f);
    return t;
}

Task *task_create(const char *name, void (*entry)(void *), void *arg) {
    return task_create_common(name, entry, arg, false, NULL);
}

Task *task_create_detached(const char *name, void (*entry)(void *), void *arg) {
    return task_create_common(name, entry, arg, true, NULL);
}

/* The kernel half of a user process: starts in `entry` (which execs and drops to ring 3). */
Task *task_create_user(const char *name, void (*entry)(void *), void *arg, Process *proc) {
    return task_create_common(name, entry, arg, true, proc);
}

/* A forked child or a new thread: resumes from the given syscall frame with rax = 0 (see fork_child_start in syscall.asm).
 * `ti` (may be NULL) is applied before the Task is visible to the scheduler, and the Task is linked into proc->threads. */
Task *task_create_thread(const char *name, const TrapFrame *tf, Process *proc, const ThreadInit *ti) {
    Task *t = kzalloc(sizeof(Task));
    if (!t) return NULL;
    t->kstack = kstack_alloc(KSTACK_SIZE);
    t->fpu = kmalloc(512);
    if (!t->kstack || !t->fpu) {
        if (t->kstack) kstack_free(t->kstack, KSTACK_SIZE);
        kfree(t->fpu);
        kfree(t);
        return NULL;
    }
    t->kstack_top = (u64)t->kstack + KSTACK_SIZE;
    strlcpy(t->name, name, sizeof t->name);
    t->detached = true;
    t->proc = proc;
    t->cpu_mask = CPU_ALL;
    t->pml4 = proc->as.pml4;
    t->utid = proc->pid;
    t->nice = proc->nice;
    if (ti) {
        t->utid = ti->utid;
        t->fs_base = ti->fs_base;
        t->gs_base = ti->gs_base;
        t->clear_tid = ti->clear_tid;
        t->sig_blocked = ti->sig_blocked;
    }
    fpu_save(t->fpu);                           /* the child inherits the parent's live FPU/SSE state */

    TrapFrame *ctf = (TrapFrame *)(t->kstack_top - sizeof(TrapFrame));
    *ctf = *tf;
    ctf->rax = 0;
    u64 *frame = (u64 *)((u64)ctf - 72);
    memset(frame, 0, 72);
    frame[3] = (u64)ctf;                        /* r12 */
    frame[6] = (u64)fork_child_start;
    t->rsp = (u64)frame;

    u64 f = irq_save();
    t->tid = g_next_tid++;
    thread_link(proc, t);
    list_add(t);
    task_make_ready(t);
    irq_restore(f);
    return t;
}

Task *task_create_fork(const char *name, const TrapFrame *tf, Process *proc) {
    return task_create_thread(name, tf, proc, NULL);
}

NORETURN void task_exit(int code) {
    cli();
    Cpu *c = this_cpu();
    Task *t = c->cur_task;
    t->exit_code = code;
    t->state = TASK_ZOMBIE;
    if (t->detached) {
        t->wq_next = c->reap;
        c->reap = t;
    }
    schedule();
    panic("zombie task %s was scheduled again", t->name);
}

void task_exit_current(int code) { task_exit(code); }

void task_yield(void) {
    current->kspin = 0;                         /* a yield is the task giving the CPU up: not a lockup */
    schedule();
}

/* The kernel's relative waits (task_sleep_ms, wq_block_timeout, sem_wait_timeout) count from the rounded-DOWN uptime, the number sched_tick
 * compares wake_ms with: `ms` is `ms` tick boundaries, so a thread that sleeps 1 ms right after a tick is woken by the next one. Drivers count on
 * that: pollers wake once per tick (usbd, the network thread, BLK_POLL, the xHCI waits), and some waits are N sleeps of 1 ms for N milliseconds
 * (the audio codecs', the OOM killer's patience). A deadline a program asked for is never early all the same: its caller takes it from
 * uptime_ms_ceil() (nanosleep, poll/select/epoll, futex, timerfd, socket timeouts, kernel/drivers/timer.c) and passes what is left of it,
 * deadline - uptime_ms(), which comes out here as exactly that deadline. From the rounded-up uptime (2026-11-30 to 2026-12-01) a 1 ms step took
 * mostly two ticks, sem_wait_timeout(1) three (it rounded twice), usb_msleep (which counted its steps then) and with it the USB sticks' simulated
 * hangs twice their time, and three tests of the stick driver failed (docs/POWER_AND_TIME.md; kernel/selftest.c checks it). */
void task_sleep_ms(u64 ms) {
    if (!ms) { task_yield(); return; }
    u64 f = irq_save();
    current->wake_ms = uptime_ms() + ms;
    current->state = TASK_SLEEPING;
    schedule();
    irq_restore(f);
}

void task_for_each(void (*fn)(Task *t, void *ctx), void *ctx) {
    u64 f = irq_save();
    Task *t = g_list;
    if (t) {
        do {
            fn(t, ctx);
            t = t->next;
        } while (t != g_list);
    }
    irq_restore(f);
}

static void count_cb(Task *t, void *ctx) { (void)t; (*(int *)ctx)++; }
int task_count(void) { int n = 0; task_for_each(count_cb, &n); return n; }

Task *task_by_tid(int tid) {
    Task *found = NULL;
    u64 f = irq_save();
    Task *t = g_list;
    if (t) do { if (t->tid == tid) found = t; t = t->next; } while (t != g_list);
    irq_restore(f);
    return found;
}

/* ---- wait queues ---- */

void wq_init(WaitQueue *wq) { wq->head = wq->tail = NULL; wq->pw = NULL; }

static void wq_enqueue(WaitQueue *wq, Task *t) {
    t->wq = wq;
    t->wq_next = NULL;
    if (wq->tail) wq->tail->wq_next = t;
    else wq->head = t;
    wq->tail = t;
}

void wq_block(WaitQueue *wq) {
    Task *t = current;
    t->timed = false;
    wq_enqueue(wq, t);
    t->state = TASK_BLOCKED;
    schedule();
}

bool wq_block_timeout(WaitQueue *wq, u64 ms) {
    Task *t = current;
    t->timed = true;
    t->timed_out = false;
    t->wake_ms = uptime_ms() + ms;                  /* (rounded down: a relative wait, see task_sleep_ms; callers with a deadline pass deadline - uptime_ms()) */
    wq_enqueue(wq, t);
    t->state = TASK_BLOCKED;
    schedule();
    t->timed = false;
    return !t->timed_out;
}

void wq_wake_one(WaitQueue *wq) {
    u64 f = irq_save();
    Task *t = wq->head;
    if (t) {
        wq->head = t->wq_next;
        if (!wq->head) wq->tail = NULL;
        t->wq = NULL;
        t->wq_next = NULL;
        if (t->state == TASK_BLOCKED) task_make_ready(t);
    }
    if (wq->pw) pollq_fire(wq);
    irq_restore(f);
}

void wq_wake_all(WaitQueue *wq) {
    u64 f = irq_save();
    while (wq->head) {
        Task *t = wq->head;
        wq->head = t->wq_next;
        t->wq = NULL;
        t->wq_next = NULL;
        if (t->state == TASK_BLOCKED) task_make_ready(t);
    }
    wq->tail = NULL;
    if (wq->pw) pollq_fire(wq);
    irq_restore(f);
}

/* ---- mutex / semaphore ---- */

void mutex_init(Mutex *m) { m->locked = 0; wq_init(&m->wq); }

void mutex_lock(Mutex *m) {
    u64 f = irq_save();
    while (m->locked) wq_block(&m->wq);
    m->locked = 1;
    irq_restore(f);
}

bool mutex_trylock(Mutex *m) {
    u64 f = irq_save();
    bool ok = !m->locked;
    if (ok) m->locked = 1;
    irq_restore(f);
    return ok;
}

void mutex_unlock(Mutex *m) {
    u64 f = irq_save();
    m->locked = 0;
    wq_wake_one(&m->wq);
    irq_restore(f);
}

void sem_init(Semaphore *s, int count) { s->count = count; wq_init(&s->wq); }

void sem_wait(Semaphore *s) {
    u64 f = irq_save();
    while (s->count <= 0) wq_block(&s->wq);
    s->count--;
    irq_restore(f);
}

bool sem_wait_timeout(Semaphore *s, u64 ms) {
    u64 f = irq_save();
    u64 deadline = uptime_ms() + ms;                /* (a relative wait, see task_sleep_ms: wq_block_timeout below gets exactly what is left) */
    while (s->count <= 0) {
        u64 now = uptime_ms();
        if (now >= deadline || !wq_block_timeout(&s->wq, deadline - now)) {
            if (s->count > 0) break;
            irq_restore(f);
            return false;
        }
    }
    s->count--;
    irq_restore(f);
    return true;
}

void sem_post(Semaphore *s) {
    u64 f = irq_save();
    s->count++;
    wq_wake_one(&s->wq);
    irq_restore(f);
}
