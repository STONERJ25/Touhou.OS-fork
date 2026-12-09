/* Round-robin preemptive scheduler. All tasks live on one circular list; blocked/sleeping tasks are skipped by state. Critical sections are
 * interrupt-disabled regions, which also hold Giant (kernel/include/cpu.h, docs/SMP.md). What used to be the scheduler's globals (the running
 * task, the idle task, the reap list, need_resched, the tick's flags, the loaded FS and user GS bases) lives in the CPU's own record
 * (kernel/include/percpu.h); in SMP phase B one processor still runs every task and the others are parked. */
#include "task.h"
#include "kernel.h"
#include "cpu.h"
#include "mm.h"
#include "irq.h"
#include "process.h"
#include "percpu.h"
#include "spinlock.h"

extern char boot_stack_top[];

bool (*g_signal_pending_hook)(void);
static Task g_boot_task;
static Task *g_list;
static int g_next_tid = 1;
static int g_nuser_threads;             /* Tasks that belong to a Process (all user threads, in every process) */
static u8 g_fpu_default[512] ALIGNED(16);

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

static Task *task_create_common(const char *name, void (*entry)(void *), void *arg, bool detached, Process *proc);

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
    this_cpu()->cur_task = &g_boot_task;
    list_add(&g_boot_task);
    fpu_save(g_fpu_default);
    tss_set_rsp0((u64)boot_stack_top);

    this_cpu()->idle = task_create_common("idle", idle_loop, NULL, false, NULL);
    if (!this_cpu()->idle) panic("cannot create the idle task");
}

void task_print_current(void) {
    Task *t = this_cpu()->cur_task;
    if (t) printk("task: %s (tid %d)\n", t->name, t->tid);
}

/* Frees the stacks of dead detached tasks this CPU has left (never the stack it runs on). */
static void reap_dead(void) {
    Cpu *c = this_cpu();
    Task *z = c->reap;
    c->reap = NULL;
    while (z) {
        Task *n = z->wq_next;
        list_remove(z);
        kstack_free(z->kstack, KSTACK_SIZE);
        kfree(z->fpu);
        kfree(z);
        z = n;
    }
}

static void reap(void) {
    if (this_cpu()->reap) reap_dead();
}

/* Runs on a new task's own stack right before its entry function (task_entry_trampoline) or its first return to ring 3 (fork_child_start). It came out
 * of the schedule() of whatever ran before it, inside that schedule()'s section: it starts outside every section, so Giant is given back. */
void task_first_run(void) {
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

static Task *pick_next(Task *prev, Task *idle) {
    Task *t = prev;
    do {
        t = t->next;
        if (t != idle && t->state == TASK_READY) return t;
    } while (t != prev);
    if (prev != idle && prev->state == TASK_RUNNING) return prev;
    return idle;
}

void schedule(void) {
    u64 f = irq_save();
    Cpu *c = this_cpu();
    Task *prev = c->cur_task;
    if (prev->state != TASK_RUNNING) prev->kspin = 0;           /* it chose to sleep, block or end: not a task that never gives the CPU up (the lockup detector) */
    Task *next = pick_next(prev, c->idle);
    if (next != prev) {
        if (prev->state == TASK_RUNNING) prev->state = TASK_READY;
        next->state = TASK_RUNNING;
        next->slice = slice_for(next->nice);
        c->cur_task = next;
        tss_set_rsp0(next->kstack_top);
        if (next->pml4 != prev->pml4) vmm_switch(next->pml4);
        if (next->proc && next->fs_base != c->fs_loaded) { wrmsr(MSR_FS_BASE, next->fs_base); c->fs_loaded = next->fs_base; }
        if (next->proc && next->gs_base != c->user_gs_loaded) { wrmsr(MSR_KERNEL_GS, next->gs_base); c->user_gs_loaded = next->gs_base; }
        if (prev->fpu) fpu_save(prev->fpu);
        if (next->fpu) fpu_restore(next->fpu);
        lockcheck_schedule();                   /* (no spinlock may be held into a switch; Giant may: its depth goes with the task) */
        prev->giant_depth = c->giant_depth;
        context_switch(&prev->rsp, next->rsp);
        this_cpu()->giant_depth = prev->giant_depth;    /* this task again (on whichever CPU picked it): its own depth */
        reap();
    } else {
        prev->slice = slice_for(prev->nice);
    }
    irq_restore(f);
}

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
        t->state = TASK_READY;
    }
    irq_restore(f);
}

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
                t->state = TASK_READY;
            }
            t = t->next;
        } while (t != g_list);
    }
    Cpu *c = this_cpu();
    Task *cur = c->cur_task;
    cur->cpu_ticks += charge;                       /* the ticks of real time since the previous one (kernel/drivers/timer.c, tick_charge): usually 1 */
    c->tick_charge = charge;
    c->tick_pending = true;
    if (cur == c->idle) c->need_resched = true;
    else if (--cur->slice <= 0) c->need_resched = true;
}

static Task *task_create_common(const char *name, void (*entry)(void *), void *arg, bool detached, Process *proc) {
    Task *t = kzalloc(sizeof(Task));
    if (!t) return NULL;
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

    u64 f = irq_save();
    t->tid = g_next_tid++;
    if (proc) { t->utid = proc->pid; t->nice = proc->nice; thread_link(proc, t); }
    t->state = TASK_READY;
    list_add(t);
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
    t->state = TASK_READY;
    list_add(t);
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
        if (t->state == TASK_BLOCKED) t->state = TASK_READY;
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
        if (t->state == TASK_BLOCKED) t->state = TASK_READY;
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
