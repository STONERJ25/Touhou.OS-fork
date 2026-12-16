/* Tasks (kernel threads and the kernel half of user processes), scheduler, wait queues, locks. */
#ifndef K_TASK_H
#define K_TASK_H

#include "types.h"
#include "arch.h"
#include "abi.h"
#include "siginfo.h"
#include "percpu.h"

#define KSTACK_SIZE  (16 * 1024)
#define SCHED_SLICE  10         /* ticks (ms) */

typedef enum {
    TASK_READY,
    TASK_RUNNING,
    TASK_BLOCKED,
    TASK_SLEEPING,
    TASK_ZOMBIE,
} TaskState;

struct Process;
struct WaitQueue;

typedef struct Task {
    u64  rsp;                   /* saved kernel stack pointer; first member, used by switch.asm */
    struct Task *next;          /* circular list of all tasks */
    struct Task *wq_next;       /* wait queue link */
    struct WaitQueue *wq;       /* queue this task is blocked on, if any */
    int  tid;
    char name[24];
    TaskState state;
    u8  *kstack;                /* low address of the kernel stack */
    u64  kstack_top;
    u64  wake_ms;               /* for SLEEPING, and for BLOCKED with a timeout */
    bool timed;
    bool timed_out;
    bool intr;                  /* blocked in an interruptible wait: signals may wake it */
    int  exit_code;
    u64  cpu_ticks;
    int  slice;
    bool detached;              /* kernel thread that frees itself on exit */
    paddr_t pml4;
    struct Process *proc;       /* NULL for pure kernel threads */
    u8  *fpu;                   /* 512-byte FXSAVE area for tasks that run user code */
    void (*entry)(void *);
    void *arg;
    /* user threads (see docs/THREADS.md): one Task per thread, all threads of a process share its Process */
    struct Task *thread_next;   /* next thread of the same process (list head: Process.threads) */
    int  nice;                  /* -20 .. 19: scales the time slice (set through the Process; threads copy it) */
    int  utid;                  /* thread id seen by user space (gettid); the first thread's id is the pid */
    int  tgid;                  /* pid of the process this thread belongs to (0 for kernel threads); stays valid after the Process is gone */
    u64  fs_base;               /* TLS base, loaded into IA32_FS_BASE when this thread runs */
    u64  gs_base;               /* user GS base (SYS_gsbase): in IA32_KERNEL_GS_BASE while this thread is in the kernel, IA32_GS_BASE in ring 3 (SWAPGS, percpu.h) */
    u64  clear_tid;             /* user address that is zeroed and futex-woken when the thread exits (0 = none) */
    u64  sig_blocked;           /* per-thread signal mask (a set: signal n is bit n, signal 64 is bit 0; see siginfo.h) */
    u64  sig_pending;           /* signals aimed at this thread (tgkill, synchronous faults) */
    u64  sigwait_set;           /* signals this thread is waiting to accept in sigtimedwait (they may be blocked) */
    u64  saved_mask;            /* sigsuspend: the mask to bring back once a handler has run */
    bool saved_mask_valid;
    bool ignore_cancel;         /* inside a futex wait that is not a cancellation point: a pending cancel does not interrupt it */
    /* Linux personality signals (kernel/linux/signal.c): the alternate signal stack, and what the synchronous fault that raised a signal looked like (siginfo) */
    u64  alt_sp, alt_size;
    u64  fault_addr;
    int  fault_code;            /* si_code of the signal a fault raised (SEGV_MAPERR, ...), 0 when the signal was sent */
    SigList sigl;               /* queued siginfo behind sig_pending (Linux personality: kernel/sys/signal.c) */
    u64  utime_ticks;           /* the part of cpu_ticks that interrupted user mode (setitimer, CPU clocks: kernel/sched/task.c) */
    u32  kspin;                 /* ticks that found this task in the kernel since it last slept, yielded, was seen in user mode or was touched: the soft-lockup detector's count (kernel/sched/watchdog.c) */
    u32  giant_depth;           /* Giant's depth while the task is switched out (schedule() saves the CPU's and gives it back: kernel/include/spinlock.h) */
    /* SMP phase C (kernel/sched/task.c, docs/SMP.md "The scheduler") */
    struct Task *rq_next;       /* the run queue (READY tasks, oldest first) */
    bool on_rq;
    volatile u32 on_cpu;        /* index + 1 of the CPU it runs on, 0 when it runs nowhere: a READY task found with it set is a bug the scheduler reports and steps around */
    u32  cpu_mask;              /* the CPUs it may run on (bit n: CPU n); kernel threads stay on CPU 0 in phase C */
} Task;

/* Start-up state of a user thread, set before the Task can first run. */
typedef struct ThreadInit {
    int  utid;
    u64  fs_base;
    u64  gs_base;
    u64  clear_tid;
    u64  sig_blocked;
} ThreadInit;

typedef struct WaitQueue {
    Task *head;
    Task *tail;
    struct PollWaiter *pw;      /* observers (poll, select, epoll) told on every wake-up: kernel/fs/pollq.c, include/pollq.h */
} WaitQueue;

/* The running task: one gs-relative load (kernel/include/percpu.h). */
#define current ((Task *)cpu_current())

void  sched_init(void);
void  sched_start_idle(void);                       /* turns the boot context into the idle task */
void  sched_tick(u32 charge);                       /* from the timer interrupt; charge: ticks of CPU time it stands for (timer.c) */
void  schedule(void);
void  task_on_trap_return(TrapFrame *tf);
void  task_print_current(void);
void  lockup_arm(void);                             /* the boot is complete: the soft-lockup detector starts to count (kernel/sched/watchdog.c) */
void  lockup_touch(void);                           /* the running task is alive although it has been in the kernel for long: a loop that makes request after request to a device */
void  lockup_tick(Task *c, const TrapFrame *tf, bool idle);     /* from the timer tick's return path */

Task *task_create(const char *name, void (*entry)(void *), void *arg);   /* kernel thread; starts READY */
Task *task_create_detached(const char *name, void (*entry)(void *), void *arg);
NORETURN void task_exit(int code);
void  task_yield(void);
void  task_sleep_ms(u64 ms);
void  task_for_each(void (*fn)(Task *t, void *ctx), void *ctx);
void  task_interrupt(Task *t);                      /* wake a task blocked in an interruptible wait */
void  task_make_ready(Task *t);                     /* a sleeping or blocked task becomes READY and joins the run queue; Giant held (irq_save) */
void  sched_ap_tick(const TrapFrame *tf);           /* (trap.c) an application processor's local APIC tick */
Task *sched_idle_create(u32 cpu, u64 stack_top);    /* (smp.c, on CPU 0) the record of an application processor's idle task: the context it starts in */
NORETURN void sched_ap_enter(Task *idle);           /* (smp.c's ap_main) the processor joins the scheduler: its timer starts and it idles until a task is READY */
void  sched_move_to_cpu0(void);                     /* the running task moves to CPU 0 for good (power off, restart); interrupts on */
u32   sched_pin_cpu0(void);                         /* ... until sched_unpin(the mask it returned): a look at core 0's own registers */
void  sched_unpin(u32 old_mask);
u64   sched_queue_length(void);                     /* READY tasks waiting in the run queue (/proc/cpus) */
void  task_set_fs_base(Task *t, u64 base);          /* TLS base; takes effect at once when t is the running task */
void  task_set_gs_base(Task *t, u64 base);          /* the user GS base (docs/WINDOWS.md); the same rules */

/* Set by the process layer: true if the current task has a deliverable signal. */
extern bool (*g_signal_pending_hook)(void);
static inline bool signal_pending(void) { return g_signal_pending_hook && g_signal_pending_hook(); }
int   task_count(void);
Task *task_by_tid(int tid);

void  wq_init(WaitQueue *wq);
void  wq_block(WaitQueue *wq);                      /* call with IRQs disabled; returns when woken */
bool  wq_block_timeout(WaitQueue *wq, u64 ms);      /* false if the timeout expired */
void  wq_wake_one(WaitQueue *wq);
void  wq_wake_all(WaitQueue *wq);
void  pollq_fire(WaitQueue *wq);                    /* kernel/fs/pollq.c: runs the observers of wq; called by wq_wake_one and wq_wake_all with IRQs off */

/* Sleep until cond is true. cond is evaluated with IRQs disabled. */
#define wait_event(wq, cond)                                      \
    do {                                                          \
        u64 _f = irq_save();                                      \
        while (!(cond)) wq_block(&(wq));                          \
        irq_restore(_f);                                          \
    } while (0)

typedef struct { volatile int locked; WaitQueue wq; } Mutex;
void mutex_init(Mutex *m);
void mutex_lock(Mutex *m);
void mutex_unlock(Mutex *m);
bool mutex_trylock(Mutex *m);

typedef struct { volatile int count; WaitQueue wq; } Semaphore;
void sem_init(Semaphore *s, int count);
void sem_wait(Semaphore *s);
bool sem_wait_timeout(Semaphore *s, u64 ms);
void sem_post(Semaphore *s);

void context_switch(u64 *old_rsp, u64 new_rsp);
void task_entry_trampoline(void);

#endif
