/* Process table, descriptors, fork, exit, wait, and the fault hooks that tie user mode into the trap path. */
#include "process.h"
#include "kernel.h"
#include "cpu.h"
#include "tty.h"
#include "ktime.h"
#include "arch.h"
#include "irq.h"
#include "cmdline.h"
#include "filelock.h"
#include "syspaths.h"

extern bool (*g_user_fault_hook)(TrapFrame *tf, u64 cr2);
extern bool (*g_pagefault_hook)(TrapFrame *tf, u64 cr2);
extern char __uaccess_start[], __uaccess_end[];
void __uaccess_fault(void);

static Process *g_procs;
static int g_next_pid = 1;
static int g_nprocs;
Process *g_init_proc;

/* ------------------------------------------------------------------ table */

static Process *process_alloc(void) {
    if (g_nprocs >= MAX_PROCS) return NULL;
    Process *p = kzalloc(sizeof *p);
    if (!p) return NULL;
    wq_init(&p->wait_wq);
    wq_init(&p->thread_wq);
    wq_init(&p->stop_wq);
    p->umask = 022;
    p->fds = p->fd_small;                           /* the descriptor table starts inline (fd_reserve grows it) */
    p->fd_flags = p->fd_small_flags;
    p->fd_cap = FD_INLINE;
    rlimit_defaults(&p->rlim);                      /* fork overwrites them with the parent's */
    p->start_ms = uptime_ms();
    u64 f = irq_save();
    p->pid = g_next_pid++;
    p->all_next = g_procs;
    g_procs = p;
    g_nprocs++;
    irq_restore(f);
    return p;
}

/* ---- /proc/<pid>/exe: the running program's path, whole ----
 * Linux keeps the path up to PATH_MAX; the Process has room for one such path already (cwd_path) and stays within its two pages, so this one lives on the heap
 * at its own length (exec's full path, at most PATH_MAX - 1 bytes). It never changes once made: fork shares it (a reference), execve makes a new one and lets the
 * old one go. Taking, swapping and reading happen under irq_save (Giant), so a reader on another CPU never meets one an execve has just freed. */
typedef struct ExePath { u32 refs; char path[]; } ExePath;

static void exe_put(ExePath *e) {
    if (!e) return;
    u64 f = irq_save();
    bool last = --e->refs == 0;
    irq_restore(f);
    if (last) kfree(e);
}

void process_set_exe(Process *p, const char *path) {
    size_t n = strnlen(path, PATH_MAX - 1);
    ExePath *e = kmalloc(sizeof *e + n + 1);
    if (e) {
        e->refs = 1;
        memcpy(e->path, path, n);
        e->path[n] = 0;
    }
    u64 f = irq_save();
    ExePath *old = p->exe;
    p->exe = e;
    irq_restore(f);
    exe_put(old);
}

size_t process_exe(const Process *p, char *buf, size_t cap) {
    u64 f = irq_save();
    size_t n = strlcpy(buf, p->exe ? p->exe->path : "", cap);
    irq_restore(f);
    return n;
}

bool process_exe_is(const Process *p, const char *path) {
    u64 f = irq_save();
    bool same = p->exe && !strcmp(p->exe->path, path);
    irq_restore(f);
    return same;
}

static void process_free(Process *p) {
    signal_process_exit(p);                         /* signals queued after process_finalize purged them (it marks the process a zombie only later) go back to
                                                     * the pool: before 2026-12-15 they were lost with the Process (review-linux-abi, finding 23) */
    u64 f = irq_save();
    for (Process **pp = &g_procs; *pp; pp = &(*pp)->all_next) {
        if (*pp == p) { *pp = p->all_next; break; }
    }
    g_nprocs--;
    irq_restore(f);
    exe_put(p->exe);
    cred_drop_groups(&p->cred);
    if (p->fds != p->fd_small) kfree((void **)p->fds - 1);      /* a grown descriptor table (its link and flags share the block) */
    for (void **b = p->fd_retired; b;) { void **n = *b; kfree(b); b = n; }      /* and the tables it replaced (fd_reserve) */
    kfree(p);
}

/* Process ids and thread ids come from one counter, so a thread id never equals the pid of another process. */
int process_alloc_id(void) {
    u64 f = irq_save();
    int id = g_next_pid++;
    irq_restore(f);
    return id;
}

Process *process_by_pid(int pid) {
    Process *found = NULL;
    u64 f = irq_save();
    for (Process *p = g_procs; p; p = p->all_next)
        if (p->pid == pid) { found = p; break; }
    irq_restore(f);
    return found;
}

void process_for_each(void (*fn)(Process *p, void *ctx), void *ctx) {
    u64 f = irq_save();
    for (Process *p = g_procs; p; p = p->all_next) fn(p, ctx);
    irq_restore(f);
}

int process_count(void) { return g_nprocs; }

int g_alarms_armed;

static void alarm_cb(Process *p, void *ctx) {
    u64 now = *(u64 *)ctx;
    if (p->alarm_at && now >= p->alarm_at && p->state == PROC_RUNNING) {
        if (p->alarm_interval) {                    /* setitimer(ITIMER_REAL) with an interval: the next expiry, on the same beat, skipping any the tick missed */
            p->alarm_at += (((now - p->alarm_at) / p->alarm_interval) + 1) * p->alarm_interval;
        } else {
            p->alarm_at = 0;
            g_alarms_armed--;
        }
        signal_send(p, SIGALRM);
    }
}

void alarm_tick(u64 now) { process_for_each(alarm_cb, &now); }

/* ------------------------------------------------------------------ descriptors */

/* The descriptor table is shared by every thread: scans and updates run with interrupts disabled (its lock).
 *
 * It starts as the FD_INLINE slots inside the Process; fd_reserve swaps in a heap table twice as long (again and again, up to FD_HARD_MAX) when a descriptor beyond
 * the end is wanted: by fd_install when every slot below the soft limit is taken, by dup2 and F_DUPFD to a high number, by fork for a child of a parent with a large
 * table. A table never shrinks while the process lives (Linux does the same). The flags live in the same block, behind the pointers, and one pointer in front of them
 * links the block into the process's list of retired tables.
 *
 * A replaced table is NOT freed until the process is (process_free): the kernel is preemptive, and code all over it loads p->fds or p->fd_flags and indexes it with
 * interrupts on (fd_get, the F_GETFD/F_SETFD and FD_CLOEXEC lines of the system calls, /proc, the OOM killer's count). A thread preempted between the load and the
 * access, while a sibling grows the table, would otherwise read or WRITE freed heap memory (docs/FDS_REVIEW.md, finding 1). A stale table is still a correct
 * snapshot of the moment it was replaced, so the reader gets an answer that was true an instant ago, as it would have without the growth. The cost is bounded: the
 * tables double, so all the retired ones together are smaller than the live one (at most 36 KiB for a process that reached 4096 slots). */
int fd_reserve(Process *p, int fd) {
    if (fd < 0 || fd >= FD_HARD_MAX) return -EMFILE;
    for (;;) {
        int cap = p->fd_cap;
        if (fd < cap) return 0;
        int ncap = cap;
        while (ncap <= fd) ncap *= 2;
        if (ncap > FD_HARD_MAX) ncap = FD_HARD_MAX;
        void **blk = kzalloc(sizeof(void *) + (size_t)ncap * (sizeof(File *) + 1));       /* [link][ncap pointers][ncap flag bytes] */
        if (!blk) return -ENOMEM;
        File **nt = (File **)(blk + 1);
        u8 *nf = (u8 *)(nt + ncap);
        u64 fl = irq_save();
        if (p->fd_cap == cap) {                     /* nobody else grew it meanwhile */
            memcpy(nt, p->fds, (size_t)cap * sizeof(File *));
            memcpy(nf, p->fd_flags, (size_t)cap);
            if (p->fds != p->fd_small) {            /* retire the old heap table: freed with the process, see above */
                void **ob = (void **)p->fds - 1;
                *ob = p->fd_retired;
                p->fd_retired = ob;
            }
            p->fds = nt;
            p->fd_flags = nf;
            p->fd_cap = ncap;
            blk = NULL;
        }
        irq_restore(fl);
        if (blk) kfree(blk);                        /* lost the race: the other table is used (and checked again) */
    }
}

int fd_install(Process *p, File *f, int minfd, int flags) {
    int nfd = rlimit_nofile(p);                     /* RLIMIT_NOFILE: the soft limit */
    int i = minfd < 0 ? 0 : minfd;
    for (;;) {
        u64 fl = irq_save();
        int end = nfd < p->fd_cap ? nfd : p->fd_cap;
        for (; i < end; i++) {
            if (!p->fds[i]) {
                p->fds[i] = f;
                p->fd_flags[i] = (u8)flags;
                irq_restore(fl);
                return i;
            }
        }
        irq_restore(fl);
        if (i >= nfd) return -EMFILE;
        int rc = fd_reserve(p, i);                  /* every slot of the table is taken but the limit allows more */
        if (rc) return rc;
    }
}

/* dup2's half: f (a reference the caller gives up) at slot fd, whatever was there closed first. */
int fd_place(Process *p, int fd, File *f, int flags) {
    if (fd < 0 || fd >= rlimit_nofile(p)) { file_put(f); return -EBADF; }
    int rc = fd_reserve(p, fd);
    if (rc) { file_put(f); return rc; }
    u64 fl = irq_save();
    File *old = p->fds[fd];
    p->fds[fd] = f;
    p->fd_flags[fd] = (u8)flags;
    irq_restore(fl);
    if (old) { filelock_closed(p, old->vn); file_put(old); }          /* a closed descriptor takes the process's record locks on its file along (fcntl(2)) */
    return fd;
}

/* Sets and clears descriptor flags (FD_CLOEXEC) of an open descriptor under the table lock; -EBADF when it is not open. */
int fd_setflags(Process *p, int fd, int set, int clear) {
    u64 fl = irq_save();
    int rc = -EBADF;
    if (fd >= 0 && fd < p->fd_cap && p->fds[fd]) { p->fd_flags[fd] = (u8)((p->fd_flags[fd] & ~clear) | set); rc = 0; }
    irq_restore(fl);
    return rc;
}

/* The descriptor flags of an open descriptor, read under the table lock; -EBADF when it is not open. */
int fd_getflags(Process *p, int fd) {
    u64 fl = irq_save();
    int rc = fd >= 0 && fd < p->fd_cap && p->fds[fd] ? p->fd_flags[fd] : -EBADF;
    irq_restore(fl);
    return rc;
}

/* "fdrace=N" on the kernel command line (docs/HARDENING.md, third round: "Descriptor references"): a test knob, off by default. A lookup of descriptor N by a thread of
 * a process that has more than one thread stops after it has found the File and before it hands it to its caller, and waits (1 ms steps, at most 2 s) until another
 * thread has closed the descriptor. That is the interleaving a preemptive kernel allows at any instruction and that no test hits by chance: with a borrowed pointer
 * (fd_get) the close frees the File under the caller, with a reference (fd_get_ref) the File lives until the caller's file_put. When the wait ends the knob says what
 * it saw, and warns when the File it hands out has been freed (heap_object_freed): the use after free is reported before it happens. user/test/fdrace.c is the test. */
static int g_fdrace = -2;                           /* -2: not read yet, -1: off */
static bool g_fdrace_borrow;                        /* "fdrace=N,borrow": fd_get_ref drops its reference for the window, as the calls did before they took one */

static int fdrace_fd(void) {
    if (g_fdrace == -2) {
        char v[24];
        int n = -1;
        if (cmdline_value("fdrace", v, sizeof v) && v[0] >= '0' && v[0] <= '9') {
            const char *s = v;
            for (n = 0; *s >= '0' && *s <= '9' && n < FD_HARD_MAX; s++) n = n * 10 + (*s - '0');
            g_fdrace_borrow = !strcmp(s, ",borrow");
        }
        g_fdrace = n;
    }
    return g_fdrace;
}

/* True when the File was freed during the window. */
static bool fdrace_window(Process *p, int fd, File *f, bool referenced) {
    klog("Hardening", "fdrace: tid %d looked up descriptor %d (%s); waiting for another thread to close it", current->utid, fd, referenced ? "with a reference" : "borrowed");
    int waited = 0;
    while (waited < 2000 && fd < p->fd_cap && p->fds[fd] == f) { task_sleep_ms(1); waited++; }       /* a stale table is still valid memory (fd_reserve) */
    bool closed = !(fd < p->fd_cap && p->fds[fd] == f);
    bool freed = heap_object_freed(f);
    klog("Hardening", "fdrace: descriptor %d %s after %d ms; the caller's File is %s", fd, closed ? "was closed by another thread" : "was not closed", waited, freed ? "FREED" : "alive");
    if (freed) KWARN("fdrace: the File of descriptor %d was freed while tid %d held it without a reference (use after free)", fd, current->utid);
    return freed;
}

/* A borrowed pointer: valid only as long as nothing can close the descriptor (no other thread, or interrupts off). A system call that uses the File takes fd_get_ref. */
File *fd_get(Process *p, int fd) {
    if (fd < 0 || fd >= p->fd_cap) return NULL;
    File *f = p->fds[fd];
    if (unlikely(f && fd == fdrace_fd() && p->nthreads > 1)) fdrace_window(p, fd, f, false);
    return f;
}

/* Like fd_get, but takes a reference under the table lock: safe against another thread closing the descriptor. */
File *fd_get_ref(Process *p, int fd) {
    u64 fl = irq_save();
    File *f = fd >= 0 && fd < p->fd_cap ? p->fds[fd] : NULL;
    if (f) file_get(f);
    irq_restore(fl);
    if (unlikely(f && fd == fdrace_fd() && p->nthreads > 1)) {
        if (g_fdrace_borrow) file_put(f);           /* the old rule, to show what the window does to a borrowed pointer: the table's reference is all that keeps f */
        bool freed = fdrace_window(p, fd, f, !g_fdrace_borrow);
        if (g_fdrace_borrow) {
            if (freed) return NULL;                 /* reported above; the call answers EBADF instead of touching freed memory */
            file_get(f);
        }
    }
    return f;
}

int fd_close(Process *p, int fd) {
    u64 fl = irq_save();
    if (fd < 0 || fd >= p->fd_cap) { irq_restore(fl); return -EBADF; }
    File *f = p->fds[fd];
    p->fds[fd] = NULL;
    p->fd_flags[fd] = 0;
    irq_restore(fl);
    if (!f) return -EBADF;
    filelock_closed(p, f->vn);                      /* every record lock the process has on the file goes, whichever descriptor took it (fcntl(2); kernel/fs/filelock.c) */
    file_put(f);
    return 0;
}

/* ------------------------------------------------------------------ paths */

/* The components of s appended to the normalized path out (*o bytes so far, n in all): "." is dropped, ".." takes the last component away (none above "/"). */
static int normalize_into(char *out, size_t n, size_t *o, const char *s) {
    while (*s) {
        while (*s == '/') s++;
        if (!*s) break;
        const char *e = s;
        while (*e && *e != '/') e++;
        size_t len = (size_t)(e - s);
        if (len == 2 && s[0] == '.' && s[1] == '.') {
            while (*o > 0 && out[*o - 1] != '/') (*o)--;           /* the last component, then its slash */
            if (*o > 0) (*o)--;
            out[*o] = 0;
        } else if (!(len == 1 && s[0] == '.')) {
            if (*o + 1 + len >= n) return -ENAMETOOLONG;
            out[(*o)++] = '/';
            memcpy(out + *o, s, len);
            *o += len;
            out[*o] = 0;
        }
        s = e;
    }
    return 0;
}

/* Lexically joins base + path (path alone when it is absolute) into out (n bytes) and removes "." and ".." components; no lookup is made, so links stay names
 * (path_canonical in exec.c replaces them). 0, or -ENAMETOOLONG when the result does not fit: out is then "/" and the caller decides (chdir refuses; a name that
 * /proc only shows is left out). Built in out itself: the old version took a PATH_MAX buffer and 128 component pointers from the kernel stack (5 KiB once
 * PATH_MAX was 4096) and cut a longer result without saying so. */
int path_normalize(const char *base, const char *path, char *out, size_t n) {
    size_t o = 0;
    if (n < 2) return -ENAMETOOLONG;
    out[0] = 0;
    int rc = path[0] == '/' ? 0 : normalize_into(out, n, &o, base);
    if (rc == 0) rc = normalize_into(out, n, &o, path);
    if (rc || o == 0) strcpy(out, "/");
    return rc;
}

/* ------------------------------------------------------------------ fork / exit / wait */

/* fork with the two extras of Linux's clone(2): settid_addr (CLONE_CHILD_SETTID) is a word in the child's copy of memory that receives its thread id, and cleartid_addr
 * (CLONE_CHILD_CLEARTID) the word that is zeroed and futex-woken when the child exits. Either may be 0. The child is given both before it can run. */
static int fork_common(TrapFrame *tf, u64 settid_addr, u64 cleartid_addr, bool lend);
int process_fork_ex(TrapFrame *tf, u64 settid_addr, u64 cleartid_addr) { return fork_common(tf, settid_addr, cleartid_addr, false); }

/* vfork (POSIX: obsolescent but specified; Linux's clone(CLONE_VM|CLONE_VFORK)), docs/COW.md "vfork". The child is a process of its own (pid, descriptors,
 * signal actions) that RUNS ON THE PARENT'S ADDRESS SPACE: nothing is cloned, no page becomes copy-on-write, and what the child stores the parent finds. The
 * AddrSpace is a member of the Process, so "sharing" is a loan: the parent's `as` is copied into the child's, the parent keeps as.lock (readers of
 * /proc/<pid>/maps wait) and sleeps, and execve or exit of the child copies the address space back with whatever the child changed and wakes the parent. The
 * sleep cannot be interrupted, as on Linux, where only a fatal signal ends it; here not even that: a signal for the parent waits until the child lets go.
 * A parent with more than one thread cannot lend (its other threads keep running on the address space), nor can a child that is itself on a loan: both get an
 * ordinary copy-on-write fork, as every vfork did before. "vfork=off" on the kernel command line makes that the rule. */
static int g_vfork = -1;
static bool vfork_enabled(void) {
    if (g_vfork < 0) {
        char v[8];
        g_vfork = PROCESS_VFORK_DEFAULT;
        if (cmdline_value("vfork", v, sizeof v)) g_vfork = strcmp(v, "off") == 0 ? 0 : strcmp(v, "on") == 0 ? 1 : PROCESS_VFORK_DEFAULT;
    }
    return g_vfork != 0;
}

int process_vfork(TrapFrame *tf, u64 settid_addr, u64 cleartid_addr) {
    Process *par = current->proc;
    if (!vfork_enabled() || par->nthreads > 1 || par->vfork_parent || par->execing) return fork_common(tf, settid_addr, cleartid_addr, false);
    int pid = fork_common(tf, settid_addr, cleartid_addr, true);
    if (pid <= 0) return pid;
    wait_event(par->wait_wq, !par->vfork_lent);     /* the child's execve or exit; it runs on our stack until then */
    mutex_unlock(&par->as.lock);
    return pid;
}

bool process_vfork_release(Process *c, AddrSpace *borrowed) {
    Process *par = c->vfork_parent;
    if (!par) return false;
    u64 f = irq_save();
    Mutex keep = par->as.lock;                      /* held by the sleeping parent, perhaps with readers queued: it stays as it is */
    par->as = *borrowed;                            /* the mappings as the child left them (a stack that grew, a page it touched) */
    par->as.lock = keep;
    c->vfork_parent = NULL;
    par->vfork_lent = false;
    irq_restore(f);
    wq_wake_all(&par->wait_wq);
    return true;
}

/* May the child's id be stored at a (CLONE_CHILD_SETTID)? uvm_write goes through the direct map, which ignores the page's rights and does not stop at the user
 * half (the kernel's half is in every address space's tables): so the word must lie in the user half, inside one mapping the program may write, and not on device
 * or shared-buffer pages (VMA_IO: those may be no RAM at all). Linux ignores a child_tid it cannot write, and so does this. (review-linux-abi, 2026-12-15, finding 2:
 * before, any address was written, the kernel's own text and data included.) */
static bool settid_writable(AddrSpace *as, u64 a) {
    if (!user_range_ok((void *)a, sizeof(u32))) return false;
    Vma *v = vma_find(as, a);
    return v && (v->prot & PROT_WRITE) && !(v->flags & VMA_IO) && a + sizeof(u32) <= v->end;
}

static int fork_common(TrapFrame *tf, u64 settid_addr, u64 cleartid_addr, bool lend) {
    Process *par = current->proc;
    if (rlimit_nproc_exceeded(par)) return -EAGAIN;        /* RLIMIT_NPROC: the real user has as many tasks (processes and threads) as the limit allows */
    Process *c = process_alloc();
    if (!c) return -EAGAIN;
    c->rlim = par->rlim;

    c->ppid = par->pid;
    c->pgid = par->pgid;
    c->sid = par->sid;
    c->ctty = par->ctty;
    cred_fork_groups(&c->cred, &par->cred);         /* the ids; a long list of supplementary groups is shared (kernel/sys/creds.c) */
    c->ruid = par->ruid;
    c->rgid = par->rgid;
    c->umask = par->umask;
    c->abi = par->abi;                              /* a child makes its system calls the way its parent does */
    c->nocase = par->nocase;                        /* and looks names up the way its parent does (SYS_namecase) */
    strlcpy(c->name, par->name, sizeof c->name);
    strlcpy(c->cwd_path, par->cwd_path, sizeof c->cwd_path);
    strlcpy(c->cmdline, par->cmdline, sizeof c->cmdline);
    u64 ef = irq_save();                            /* the program's path is shared (an execve on another thread replaces the parent's under irq_save) */
    if ((c->exe = par->exe)) c->exe->refs++;
    irq_restore(ef);
    c->arg_start = par->arg_start, c->arg_end = par->arg_end, c->env_start = par->env_start, c->env_end = par->env_end, c->start_stack = par->start_stack;   /* the copy of memory has the same layout: /proc/<pid>/cmdline */
    c->nice = par->nice;
    c->cwd = par->cwd;
    if (c->cwd) vnode_get(c->cwd);
    c->root = par->root;                            /* a child lives in the same Linux root as its parent (docs/COMPAT.md) */
    if (c->root) vnode_get(c->root);
    memcpy(c->sigact, par->sigact, sizeof c->sigact);
    u64 fl;
    for (;;) {                                      /* the child's table as long as the parent's: the whole table is inherited */
        if (fd_reserve(c, par->fd_cap - 1)) { if (c->cwd) vnode_put(c->cwd); if (c->root) vnode_put(c->root); process_free(c); return -ENOMEM; }
        fl = irq_save();                            /* the table is shared with the parent's other threads */
        if (c->fd_cap >= par->fd_cap) break;
        irq_restore(fl);                            /* a sibling thread grew it meanwhile */
    }
    for (int i = 0; i < par->fd_cap; i++) {
        if (par->fds[i]) {
            file_get(par->fds[i]);
            c->fds[i] = par->fds[i];
            c->fd_flags[i] = par->fd_flags[i];
        }
    }
    irq_restore(fl);

    int rc = 0;
    if (lend) {                                     /* vfork: the child takes the address space itself; the lock stays ours until it comes back */
        mutex_lock(&par->as.lock);
        c->as = par->as;
        mutex_init(&c->as.lock);
        c->vfork_parent = par;
        par->vfork_lent = true;
        par->as.vmas = NULL;                        /* the list is the child's to change now: /proc readers of the sleeping parent (which take no lock) find no mappings rather than stale ones; the page tables stay valid */
    } else {
        rc = uvm_new(&c->as);
        if (!rc) {
            mutex_lock(&par->as.lock);              /* a sibling thread must not change the mappings while they are copied */
            rc = uvm_clone(&c->as, &par->as);
            mutex_unlock(&par->as.lock);
        }
    }
    if (rc) {
        for (int i = 0; i < fd_slots(c); i++) if (c->fds[i]) file_put(c->fds[i]);
        if (c->cwd) vnode_put(c->cwd);
        if (c->root) vnode_put(c->root);
        uvm_destroy(&c->as);
        process_free(c);
        return rc;
    }

    u64 f = irq_save();
    c->parent = par;
    c->sibling = par->children;
    par->children = c;
    irq_restore(f);

    /* Only the calling thread survives in the child: it keeps its TLS base and signal mask, and becomes the child's first thread. */
    ThreadInit ti = { .utid = c->pid, .fs_base = current->fs_base, .gs_base = current->gs_base, .clear_tid = cleartid_addr, .sig_blocked = current->sig_blocked };
    if (settid_addr && settid_writable(&c->as, settid_addr)) {
        u32 tid = (u32)c->pid;
        uvm_write(&c->as, settid_addr, &tid, sizeof tid);
    }
    /* Once task_create_thread returns, the child is linked (thread_link sets c->task) and runnable: after a preemption here, or on another CPU, it may run, end
     * and be reaped by a sibling thread of ours (wait4) before the next line runs. So c is not touched after the call; its pid is read first. Before 2026-12-15
     * the Task was stored in c->task afterwards and c->pid read after that: a write to a freed Process (review-linux-abi, found by the fuzzer under pagedebug,
     * seed 5: "page ... was written while it was free" at the offset of Process.task, the value a Task's address). */
    int pid = c->pid;
    Task *ct = task_create_thread(c->name, tf, c, &ti);
    if (!ct) {                                      /* unwind: the child never ran */
        u64 g = irq_save();
        par->children = c->sibling;
        irq_restore(g);
        for (int i = 0; i < fd_slots(c); i++) if (c->fds[i]) file_put(c->fds[i]);
        if (c->cwd) vnode_put(c->cwd);
        if (c->root) vnode_put(c->root);
        if (lend) {                                 /* nothing was lent after all */
            c->vfork_parent = NULL;
            par->vfork_lent = false;
            par->as.vmas = c->as.vmas;
            c->as.pml4 = 0, c->as.vmas = NULL;
            mutex_unlock(&par->as.lock);
        }
        uvm_destroy(&c->as);
        process_free(c);
        return -ENOMEM;
    }
    return pid;
}

int process_fork(TrapFrame *tf) { return process_fork_ex(tf, 0, 0); }

/* The last thread out: releases everything the process owned and turns it into a zombie for the parent. */
void pidfd_notify(void);
static NORETURN void process_finalize(Process *p, int status) {
    if (p == g_init_proc) panic("init (pid 1) exited with status %#x: the shrine has no maiden", status);

    u64 af = irq_save();
    if (p->alarm_at) { p->alarm_at = 0; g_alarms_armed--; }                  /* a dead process gets no SIGALRM */
    irq_restore(af);
    signal_process_exit(p);                                                  /* the queued signals go back to the pool */
    ktimers_process_exit(p);                                                 /* and the POSIX timers are dropped */
    for (int i = 0; i < fd_slots(p); i++) if (p->fds[i]) fd_close(p, i);
    if (p->cwd) { vnode_put(p->cwd); p->cwd = NULL; }
    if (p->root) { vnode_put(p->root); p->root = NULL; }
    for (unsigned i = 0; i < ARRAY_SIZE(p->old_cwd); i++) if (p->old_cwd[i]) { vnode_put(p->old_cwd[i]); p->old_cwd[i] = NULL; }

    /* Leave the dying address space before freeing it: the Task's page tables first, then CR3, in one step with interrupts off. schedule() loads CR3 from
     * Task.pml4 whenever it switches back to a task. In the other order, a preemption between the two lines (the timer's interrupt, which QEMU delivers
     * right after a CR3 write) switched this task out with Task.pml4 still naming the process's PML4, and switched it back in on that PML4: the
     * uvm_destroy below then freed the page tables the CPU was walking, and once the frame was given out again (or filled by pagedebug) the next TLB miss
     * could not be translated, nor could the #PF or the #DF be delivered: a triple fault, nothing printed. From 2026-10-23 to 2026-12-15 (review-linux-abi,
     * finding 25; caught with pagedebug and QEMU's -d int: a reserved-bit #PF in process_finalize with CR3 on the freed PML4). */
    u64 sw = irq_save();
    current->pml4 = vmm_kernel_pml4();
    vmm_switch(vmm_kernel_pml4());
    irq_restore(sw);
    if (process_vfork_release(p, &p->as)) p->as.pml4 = 0, p->as.vmas = NULL;      /* a vfork child that ends without an execve: the address space goes back to the parent */
    else {
        /* The mappings leave the process under Giant first and are freed afterwards: /proc readers walk p->as under Giant and without its lock, and
         * uvm_destroy frees the Vmas one by one with interrupts on (before 2026-12-15 a reader preempted into that walk read freed Vmas: review-linux-abi). */
        AddrSpace dying;
        u64 g = irq_save();
        dying = p->as;
        p->as.vmas = NULL;
        p->as.pml4 = 0;
        p->as.exe_deny = NULL;
        irq_restore(g);
        uvm_destroy(&dying);
    }

    u64 f = irq_save();
    bool wake_init = false;
    int kids_groups[16], nkids = 0;                 /* groups of our children that we were the link to (same session, other group) */
    for (Process *c = p->children; c; ) {
        Process *next = c->sibling;
        if (c->pgid != p->pgid && c->sid == p->sid && c->state != PROC_ZOMBIE) {
            bool seen = false;
            for (int i = 0; i < nkids; i++) if (kids_groups[i] == c->pgid) seen = true;
            if (!seen && nkids < 16) kids_groups[nkids++] = c->pgid;
        }
        c->parent = g_init_proc;
        c->ppid = g_init_proc->pid;
        c->sibling = g_init_proc->children;
        g_init_proc->children = c;
        if (c->state == PROC_ZOMBIE) wake_init = true;
        c = next;
    }
    p->children = NULL;
    p->exit_status = status;
    p->state = PROC_ZOMBIE;
    p->task = NULL;                                 /* the Task is about to be reaped; zombies keep only their status */
    /* This thread lets go of the Process too: once the parent is told it may reap it (p is freed), while this thread still runs the lines below with
     * interrupts on, and the timer's tick charges the running task's process (task_on_trap_return: ktimers_cpu_tick wrote to itimer_prof of the freed
     * Process; found by the fuzzer under pagedebug, 2026-12-15). From here on it is a kernel thread on its way out (Task.tgid still names the process). */
    current->proc = NULL;
    Process *parent = p->parent;
    int my_pgid = p->pgid;
    /* The parent is told before Giant is given back: from then on it may reap this process (p is freed), and nothing holds a reference on the parent
     * either (it may exit and be reaped itself). Before 2026-12-15 both were used after irq_restore (review-linux-abi); signal_send_info is called with
     * interrupts off elsewhere too (the alarm and the POSIX timers). */
    if (wake_init) wq_wake_all(&g_init_proc->wait_wq);
    if (parent) {
        if (parent->abi == ABI_LINUX) {                 /* its handler (or sigwaitinfo) is told who died, how, and how long it ran */
            SigInfo ci;
            bool exited = (status & 0x7f) == 0;
            signal_child_info(&ci, p, exited ? CLD_EXITED : CLD_KILLED, exited ? (status >> 8) & 0xff : status & 0x7f);
            signal_send_info(parent, SIGCHLD, &ci);
        } else {
            signal_send(parent, SIGCHLD);
        }
        wq_wake_all(&parent->wait_wq);
    }
    irq_restore(f);
    pidfd_notify();                                 /* a pidfd of this process polls readable from now on (kernel/fs/pidfd.c) */
    /* Our leaving can orphan process groups; a group that is orphaned and holds a stopped member gets SIGHUP and SIGCONT,
     * because nobody is left who could continue it (POSIX 2.2.2.52). */
    pgrp_check_orphaned(my_pgid);
    for (int i = 0; i < nkids; i++) pgrp_check_orphaned(kids_groups[i]);
    task_exit(status);
}

/* A process group is orphaned when no member has a parent that is in another group of the same session. init does not count as
 * such a parent: it only collects the pieces, it never does job control (and in a text login it shares the shell's session). */
bool pgrp_orphaned(int pgid) {
    bool orphan = true;
    u64 f = irq_save();
    for (Process *q = g_procs; q && orphan; q = q->all_next) {
        if (q->pgid != pgid || q->state == PROC_ZOMBIE) continue;
        Process *par = q->parent;
        if (par && par != g_init_proc && par->state != PROC_ZOMBIE && par->pgid != pgid && par->sid == q->sid) orphan = false;
    }
    irq_restore(f);
    return orphan;
}

bool pgrp_in_session(int pgid, int sid) {
    bool found = false;
    u64 f = irq_save();
    for (Process *q = g_procs; q && !found; q = q->all_next)
        if (q->pgid == pgid && q->sid == sid && q->state != PROC_ZOMBIE) found = true;
    irq_restore(f);
    return found;
}

static bool pgrp_has_stopped(int pgid) {
    bool found = false;
    u64 f = irq_save();
    for (Process *q = g_procs; q && !found; q = q->all_next)
        if (q->pgid == pgid && q->state != PROC_ZOMBIE && q->stopped) found = true;
    irq_restore(f);
    return found;
}

void pgrp_check_orphaned(int pgid) {
    if (pgid <= 1) return;
    if (pgrp_orphaned(pgid) && pgrp_has_stopped(pgid)) {
        klog("Eiki", "process group %d is orphaned with stopped members: SIGHUP, then SIGCONT", pgid);
        signal_pgrp(pgid, SIGHUP);
        signal_pgrp(pgid, SIGCONT);
    }
}

/* One thread leaves. Its tid word is zeroed and woken (that is how pthread_join learns it is gone), it unlinks itself, and
 * the last thread out finishes the process: with the status exit_group chose, or 0 when the last thread simply ran out. */
NORETURN void thread_leave(void) {
    Task *t = current;
    Process *p = t->proc;
    if (!p) task_exit(0);
    if (t->clear_tid) {
        u64 addr = t->clear_tid;
        t->clear_tid = 0;
        clear_user((void *)addr, sizeof(u32));
        futex_wake_all_at(addr);
    }
    signal_thread_exit(t);                          /* its private queue of signals goes back to the pool */
    u64 f = irq_save();
    thread_unlink(p, t);
    bool last = p->nthreads == 0;
    int status = p->exiting ? p->exit_status : 0;
    if (!last) {
        /* Once it is no longer counted, the thread must be done with the process before Giant is given back. From then on the last thread may
         * finish the process at any moment (process_finalize frees the page tables, the parent reaps and frees the Process), and so may an
         * execve that waited for the others to go (uvm_destroy of the old address space): on another CPU, or on this one while this thread is
         * preempted between here and task_exit. So the thread moves to the kernel's page tables now, and the wake-up of a waiting execve is
         * done now as well. Before 2026-12-15 both came after irq_restore: a thread preempted in that window came back with CR3 set to the
         * process's freed PML4 (schedule() loads Task.pml4). Its frame, given out again as a page table or as data, had no kernel half: the
         * next instruction fetch could not be translated, neither could the #PF or #DF be delivered, and the machine reset with a triple
         * fault and nothing printed. If the frame had become another process's PML4, the thread ran on through wq_wake_all on the freed
         * Process (review-linux-abi, finding 25; process_finalize had the same fault, see there). Task.pml4 first, then CR3, as everywhere. */
        t->pml4 = vmm_kernel_pml4();
        vmm_switch(vmm_kernel_pml4());
        wq_wake_all(&p->thread_wq);                 /* an execve may be waiting for the others to go */
        t->proc = NULL;                             /* and the tick must not charge the process from here on (see process_finalize) */
        irq_restore(f);
        task_exit(0);                               /* touches only this Task and the CPU */
    }
    irq_restore(f);
    wq_wake_all(&p->thread_wq);
    process_finalize(p, status);
}

/* exit_group: the status is a wait() word. Every other thread is woken and leaves at its next trip toward user mode. */
NORETURN void process_exit(int status) {
    Task *self = current;
    Process *p = self->proc;
    if (!p) task_exit(status);
    u64 f = irq_save();
    if (!p->exiting) {
        p->exiting = true;
        p->exit_status = status;
        for (Task *t = p->threads; t; t = t->thread_next)
            if (t != self) task_interrupt(t);
    }
    irq_restore(f);
    thread_leave();
}

/* A parent that collects a child also collects the CPU time it and its own waited-for children used (times(2), getrusage(RUSAGE_CHILDREN)). irq off. */
static void reap_cpu_time(Process *parent, const Process *child) {
    parent->child_ticks += child->dead_ticks + child->child_ticks;
    parent->child_utime += child->dead_utime + child->child_utime;
}

long process_wait(int pid, int *status, int options) {
    Process *p = current->proc;
    u64 f = irq_save();
    for (;;) {
        bool have_child = false;
        for (Process *c = p->children; c; c = c->sibling) {
            if (pid > 0 && c->pid != pid) continue;
            if (pid == 0 && c->pgid != p->pgid) continue;
            if (pid < -1 && c->pgid != -pid) continue;
            have_child = true;
            if (c->state != PROC_ZOMBIE) {
                /* WUNTRACED / WCONTINUED: a child that stopped or continued is reported once per change (docs/JOBCONTROL.md) */
                if ((options & WUNTRACED) && c->stopped && c->stop_unreported) {
                    int spid = c->pid;
                    if (status) *status = (c->stop_sig << 8) | 0x7f;
                    c->stop_unreported = false;
                    irq_restore(f);
                    return spid;
                }
                if ((options & WCONTINUED) && c->continued_unreported) {
                    int cpid2 = c->pid;
                    if (status) *status = 0xffff;
                    c->continued_unreported = false;
                    irq_restore(f);
                    return cpid2;
                }
                continue;
            }
            int cpid = c->pid;
            if (status) *status = c->exit_status;
            for (Process **pp = &p->children; *pp; pp = &(*pp)->sibling)
                if (*pp == c) { *pp = c->sibling; break; }
            reap_cpu_time(p, c);
            irq_restore(f);
            process_free(c);
            return cpid;
        }
        if (!have_child) { irq_restore(f); return -ECHILD; }
        if (options & WNOHANG) { irq_restore(f); return 0; }
        if (signal_pending_now(p)) { irq_restore(f); return -EINTR; }
        current->intr = true;
        wq_block(&p->wait_wq);
        current->intr = false;
    }
}

/* waitid(2): like process_wait, but it names the event (exited, killed, stopped, continued) instead of building a status word, it can look without consuming
 * (WNOWAIT), and it selects children by pid, by process group or all of them. A child that has exited is only reported with WEXITED, a stop with WSTOPPED, a
 * continue with WCONTINUED. With WNOHANG and nothing to report, out->pid is 0. */
long process_waitid(int idtype, int id, int options, WaitInfo *out) {
    Process *p = current->proc;
    u64 f = irq_save();
    for (;;) {
        bool have_child = false;
        for (Process *c = p->children; c; c = c->sibling) {
            if (idtype == WAITID_PID && c->pid != id) continue;
            if (idtype == WAITID_PGID && c->pgid != (id ? id : p->pgid)) continue;
            have_child = true;
            int code, status;
            if (c->state != PROC_ZOMBIE) {
                if ((options & WAITID_STOPPED) && c->stopped && c->stop_unreported) {
                    code = CLD_STOPPED;
                    status = c->stop_sig;
                    if (!(options & WAITID_NOWAIT)) c->stop_unreported = false;
                } else if ((options & WAITID_CONTINUED) && c->continued_unreported) {
                    code = CLD_CONTINUED;
                    status = SIGCONT;
                    if (!(options & WAITID_NOWAIT)) c->continued_unreported = false;
                } else {
                    continue;
                }
            } else if (options & WAITID_EXITED) {
                bool exited = (c->exit_status & 0x7f) == 0;
                code = exited ? CLD_EXITED : CLD_KILLED;
                status = exited ? (c->exit_status >> 8) & 0xff : c->exit_status & 0x7f;
            } else {
                continue;
            }
            u64 user, total;
            process_cpu_ticks(c, &user, &total);
            out->pid = c->pid;
            out->uid = c->ruid;
            out->code = code;
            out->status = status;
            out->utime = (s64)(user * 100 / TIMER_HZ);              /* in 1/100 s, the unit of times(2) */
            out->stime = (s64)((total - user) * 100 / TIMER_HZ);
            if (c->state == PROC_ZOMBIE && !(options & WAITID_NOWAIT)) {
                for (Process **pp = &p->children; *pp; pp = &(*pp)->sibling)
                    if (*pp == c) { *pp = c->sibling; break; }
                reap_cpu_time(p, c);
                irq_restore(f);
                process_free(c);
                return 0;
            }
            irq_restore(f);
            return 0;
        }
        if (!have_child) { irq_restore(f); return -ECHILD; }
        if (options & WAITID_NOHANG) { memset(out, 0, sizeof *out); irq_restore(f); return 0; }
        if (signal_pending_now(p)) { irq_restore(f); return -EINTR; }
        current->intr = true;
        wq_block(&p->wait_wq);
        current->intr = false;
    }
}

/* ------------------------------------------------------------------ spawning PID 1 */

static void init_entry(void *arg) {
    char **argv = arg;
    Process *p = current->proc;
    static char *envp[] = { "HOME=/root", "PATH=" GAP_DEFAULT_PATH, "TERM=xterm", "USER=root", "HOSTNAME=gensokyo", NULL };
    TrapFrame tf;
    int rc = process_exec(p, argv[0], argv, envp, &tf);
    if (rc) {
        klog("Gensokyo", "cannot start %s (%d): the shrine is empty", argv[0], rc);
        process_exit(1 << 8);
    }
    enter_user(&tf);
}

int process_spawn_init(const char *path, char *const argv[]) {
    static char *init_argv[2];
    static char init_path[128];
    strlcpy(init_path, path, sizeof init_path);
    init_argv[0] = init_path;
    init_argv[1] = NULL;
    (void)argv;

    Process *p = process_alloc();
    if (!p) return -ENOMEM;
    p->ppid = 0;
    p->pgid = p->sid = p->pid;
    strlcpy(p->name, "init", sizeof p->name);
    strlcpy(p->cwd_path, "/", sizeof p->cwd_path);
    VNode *root = vfs_root();
    vnode_get(root);
    p->cwd = root;
    p->cred.uid = p->cred.gid = 0;
    g_init_proc = p;

    for (int i = 0; i < 3; i++) {
        File *f;
        int rc = vfs_open("/dev/console", i == 0 ? O_RDONLY : O_WRONLY, 0, NULL, NULL, &f);
        if (rc) { klog("Gensokyo", "no /dev/console for init (%d)", rc); return rc; }
        file_set_path(f, "/dev/console");
        fd_install(p, f, i, 0);
    }
    p->task = task_create_user("init", init_entry, init_argv, p);
    return p->task ? 0 : -ENOMEM;
}

/* ------------------------------------------------------------------ hooks into the trap path */

static bool process_pagefault(TrapFrame *tf, u64 cr2) {
    if (cr2 >= USER_TOP) return false;
    Process *p = current->proc;
    if (p && uvm_fault(&p->as, tf, cr2)) return true;
    if (!(tf->cs & 3) && tf->rip >= (u64)__uaccess_start && tf->rip < (u64)__uaccess_end) {
        tf->rip = (u64)__uaccess_fault;                     /* the copy routine reports a short copy */
        return true;
    }
    return false;
}

static bool process_user_fault(TrapFrame *tf, u64 cr2) {
    Process *p = current->proc;
    if (!p) return false;
    int sig;
    const char *what;
    switch (tf->vector) {
    case 0: case 16: case 19: sig = SIGFPE;  what = "did arithmetic the Boundary does not allow"; break;
    case 6:                   sig = SIGILL;  what = "cast an unknown spell card (illegal instruction)"; break;
    case 3:                   sig = SIGTRAP; what = "hit a breakpoint"; break;
    case 17:                  sig = SIGBUS;  what = "misaligned a spell"; break;
    case 14:                  sig = SIGSEGV; what = "crossed the Boundary"; break;
    default:                  sig = SIGSEGV; what = "violated the Boundary"; break;
    }
    /* A native program that takes its own faults (SA_NATIVE_FAULTS, a handler, the signal not blocked: winrun's structured exception handling) gets no line:
     * a Windows program that handles an exception is not failing (2026-12-01, docs/WINDOWS.md). Everything else is announced as before. */
    struct gsigaction *act = &p->sigact[sig];
    bool handled = p->abi != ABI_LINUX && (act->flags & SA_NATIVE_FAULTS) && act->handler > SIG_IGN && !(current->sig_blocked & sigbit(sig));
    /* At most ten lines a second for one process. A program that faults in a loop (a handler that faults again under SA_NODEFER, or on a stack that never
     * runs out) filled the console otherwise, and every line goes to the serial port while the CPU waits: two such loops slowed the fuzzer's whole guest
     * until its run ran out of time (2026-12-15). How many were held back is said before the next line that is shown. */
    bool quiet = handled;
    if (!quiet) {
        u64 sec = uptime_ms() / 1000;
        u32 held = 0;
        u64 lf = irq_save();
        if (p->fault_log_sec != sec) { p->fault_log_sec = sec; p->fault_log_n = 0; }
        if (++p->fault_log_n > 10) { p->fault_log_held++; quiet = true; }
        else { held = p->fault_log_held; p->fault_log_held = 0; }
        irq_restore(lf);
        if (held) klog("Eiki", "'%s' (pid %d): %u more faults were not shown", p->name, p->pid, held);
    }
    if (!quiet && tf->vector == 14)
        klog("Eiki", "BOUNDARY VIOLATION: '%s' (pid %d) %s at %#lx (rip %#lx, err %#lx) -- sent to the Netherworld (signal %d)",
             p->name, p->pid, what, (unsigned long)cr2, (unsigned long)tf->rip, (unsigned long)tf->error, sig);
    else if (!quiet)
        klog("Eiki", "incident: '%s' (pid %d) %s (vector %lu, rip %#lx) -- signal %d", p->name, p->pid, what,
             (unsigned long)tf->vector, (unsigned long)tf->rip, sig);
    current->fault_addr = tf->vector == 14 ? cr2 : tf->rip;       /* siginfo's si_addr, for a handler of the Linux personality */
    switch (tf->vector) {
    case 14: current->fault_code = (tf->error & 1) ? 2 : 1; break;        /* SEGV_ACCERR : SEGV_MAPERR */
    case 0:  current->fault_code = 1; break;                              /* FPE_INTDIV */
    case 16: case 19: current->fault_code = 7; break;                     /* FPE_FLTINV */
    case 6:  current->fault_code = 2; break;                              /* ILL_ILLOPN */
    case 3:  current->fault_code = 1; break;                              /* TRAP_BRKPT */
    case 17: current->fault_code = 1; break;                              /* BUS_ADRALN */
    default: current->fault_code = 0x80; break;                           /* SI_KERNEL */
    }
    signal_force(p, sig);
    return true;
}

static bool process_sigpending_hook(void) {
    Process *p = current->proc;
    return p && signal_pending_now(p);
}

static void tty_signal(int pgid, int sig) { signal_pgrp(pgid, sig); }

static void signal_self(int sig) {                  /* SIGPIPE and friends: aimed at the thread that caused them */
    Process *p = current->proc;
    if (!p) return;
    if (sig == SIGPIPE && p->abi == ABI_LINUX) {    /* Linux sends it with no siginfo of its own, which makes it look like kill(2) from the process itself */
        SigInfo si;
        siginfo_clear(&si, sig, SI_USER);
        siginfo_sender(&si, p->pid, p->ruid);
        signal_send_thread_info(current, sig, &si);
        return;
    }
    signal_send_thread(current, sig);
}

/* execve: ask every other thread to leave and wait until none is left. False if the process is already being torn down
 * (exit_group, or another thread's execve got there first): the caller must then leave too. */
bool thread_kill_others(Process *p) {
    u64 f = irq_save();
    if (p->exiting || (p->execing && p->execing != current)) { irq_restore(f); return false; }
    if (p->nthreads > 1) {
        p->execing = current;
        for (Task *t = p->threads; t; t = t->thread_next)
            if (t != current) task_interrupt(t);
        while (p->nthreads > 1) wq_block(&p->thread_wq);
        p->execing = NULL;
    }
    irq_restore(f);
    return true;
}

extern void (*g_signal_self_hook)(int sig);

void process_init(void) {
    g_pagefault_hook = process_pagefault;
    g_user_fault_hook = process_user_fault;
    g_signal_pending_hook = process_sigpending_hook;
    g_tty_signal_hook = tty_signal;
    g_signal_self_hook = signal_self;
    syscall_init();
    klog("Alice", "process manager online: puppets may now be strung up in user mode");
}
