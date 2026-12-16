/* System call table and implementations. Handlers read their arguments straight from the TrapFrame. */
#include "process.h"
#include "kernel.h"
#include "cpu.h"
#include "arch.h"
#include "ktime.h"
#include "random.h"
#include "tty.h"
#include "irq.h"
#include "cpuinfo.h"
#include "bootlog.h"
#include "fb.h"
#include "tcowdt.h"
#include "linux.h"
#include "pollq.h"
#include "pagecache.h"
#include "filelock.h"
#include "spinlock.h"

extern void syscall_entry(void);
void machine_poweroff(void);
void machine_reboot(int via);

typedef long (*SyscallFn)(TrapFrame *tf);

#define A0(tf) ((tf)->rdi)
#define A1(tf) ((tf)->rsi)
#define A2(tf) ((tf)->rdx)
#define A3(tf) ((tf)->r10)
#define A4(tf) ((tf)->r8)
#define A5(tf) ((tf)->r9)

#define IO_CHUNK 65536

static inline Process *me(void) { return current->proc; }

/* Copies a user path into a kernel buffer. */
static int get_path(u64 uptr, char *buf) {
    int n = strncpy_from_user(buf, (const char *)uptr, PATH_MAX);
    return n < 0 ? n : (n == 0 ? -ENOENT : 0);
}

/* ------------------------------------------------------------------ process control */

static long sys_exit(TrapFrame *tf) { process_exit((int)((A0(tf) & 0xFF) << 8)); }

static long sys_fork(TrapFrame *tf) { return process_fork(tf); }

static long sys_getpid(TrapFrame *tf) { (void)tf; return me()->pid; }
static long sys_getppid(TrapFrame *tf) { (void)tf; return me()->ppid; }
static long sys_getuid(TrapFrame *tf) { (void)tf; return me()->ruid; }
static long sys_getgid(TrapFrame *tf) { (void)tf; return me()->rgid; }

/* root (effective) sets real and effective ids at once; anyone else may only re-assert one of their own ids */
static long sys_setuid(TrapFrame *tf) {
    Process *p = me();
    u32 u = (u32)A0(tf);
    if (p->cred.uid == 0) { p->cred.uid = p->ruid = u; return 0; }
    if (u == p->ruid || u == p->cred.uid) { p->cred.uid = u; return 0; }
    return -EPERM;
}

static long sys_setgid(TrapFrame *tf) {
    Process *p = me();
    u32 g = (u32)A0(tf);
    if (p->cred.uid == 0) { p->cred.gid = p->rgid = g; return 0; }
    if (g == p->rgid || g == p->cred.gid) { p->cred.gid = g; return 0; }
    return -EPERM;
}

static long sys_umask(TrapFrame *tf) {
    u32 old = me()->umask;
    me()->umask = (u32)A0(tf) & 0777;
    return old;
}

/* A copy of a user's argv or envp: each string allocated at its real length, the pointer array NULL-terminated. */
typedef struct ExecVec {
    char **v;
    int n, cap;
} ExecVec;

static void execvec_free(ExecVec *e) {
    for (int i = 0; i < e->n; i++) kfree(e->v[i]);
    kfree(e->v);
    e->v = NULL;
    e->n = e->cap = 0;
}

/* Copies the NULL-terminated vector of strings at uvec (0 = empty). `strings` and `nptrs` run across both vectors: together with
 * the pointers and a fixed overhead they must stay within EXEC_MAX_TOTAL, one string within EXEC_MAX_STRING, one vector within
 * EXEC_MAX_ARGS entries (-E2BIG). All sizes are bounded before they are added, so nothing here can overflow. */
static long execvec_copy(ExecVec *e, u64 uvec, size_t *strings, size_t *nptrs) {
    e->v = NULL;
    e->n = e->cap = 0;
    for (;;) {
        if (e->n + 1 >= e->cap) {                       /* room for this entry and the closing NULL */
            int ncap = e->cap ? e->cap * 2 : 32;
            if (ncap > EXEC_MAX_ARGS + 1) ncap = EXEC_MAX_ARGS + 1;
            char **nv = krealloc(e->v, (size_t)ncap * sizeof(char *));
            if (!nv) return -ENOMEM;
            e->v = nv;
            e->cap = ncap;
        }
        e->v[e->n] = NULL;
        if (!uvec) return 0;
        u64 sp;
        if (copy_from_user(&sp, (const u64 *)uvec + e->n, sizeof sp)) return -EFAULT;
        if (!sp) return 0;
        if (e->n >= EXEC_MAX_ARGS) return -E2BIG;
        size_t used = exec_footprint(*strings, *nptrs + 1);          /* this entry's pointer counted, its string not yet */
        if (used >= EXEC_MAX_TOTAL) return -E2BIG;
        size_t room = MIN((size_t)EXEC_MAX_STRING, EXEC_MAX_TOTAL - used);     /* bytes the string may take, NUL included */
        long len = strnlen_user((const char *)sp, room);
        if (len == -ENAMETOOLONG) return -E2BIG;
        if (len < 0) return len;
        char *s = kmalloc((size_t)len + 1);
        if (!s) return -ENOMEM;
        if (copy_from_user(s, (const void *)sp, (size_t)len)) { kfree(s); return -EFAULT; }
        s[len] = 0;                                     /* the string may have changed since it was measured: stop where we decided */
        e->v[e->n++] = s;
        e->v[e->n] = NULL;
        *strings += (size_t)len + 1;
        *nptrs += 1;
    }
}

static long sys_execve(TrapFrame *tf) {
    char *path = kmalloc(PATH_MAX);
    if (!path) return -ENOMEM;
    long rc = get_path(A0(tf), path);
    ExecVec argv = { 0 }, envp = { 0 };
    size_t strings = 0, nptrs = 0;

    if (!rc) rc = execvec_copy(&argv, A1(tf), &strings, &nptrs);
    if (!rc) rc = execvec_copy(&envp, A2(tf), &strings, &nptrs);
    if (!rc && exec_footprint(strings, nptrs) > EXEC_MAX_TOTAL) rc = -E2BIG;

    if (!rc) {
        TrapFrame ntf;
        rc = process_exec(me(), path, argv.v, envp.v, &ntf);
        if (rc == 0) *tf = ntf;
        me()->exec_abi = 0;                 /* a setabi() request is for one execve only, whether it worked or not */
        me()->exec_noroot = false;
    }
    execvec_free(&argv);
    execvec_free(&envp);
    kfree(path);
    if (rc == EXEC_THREAD_LEAVES) thread_leave();                /* another thread is ending the process; nothing we hold is left */
    return rc == 0 ? 0 : rc;
}

/* setabi(abi): the next successful execve of this process starts its program under that system call personality (docs/COMPAT.md). The request is for one
 * execve only, and it wins over the markers in the file. Without it the file decides (exec.c, docs/COMPAT.md "The personality is chosen by the file"); a file with no marker
 * keeps the personality the process already has: a Linux program that execs one of the freestanding test programs stays a Linux program. */
static long sys_setabi(TrapFrame *tf) {
    u64 abi = A0(tf);
    bool noroot = (abi & ABI_NOROOT) != 0;                  /* a Linux program normally runs in the Linux root when there is one; ABI_NOROOT keeps it in the real root */
    abi &= ~(u64)ABI_NOROOT;
    if (abi != ABI_NATIVE && abi != ABI_LINUX) return -EINVAL;
    me()->exec_abi = (u8)(abi + 1);
    me()->exec_noroot = noroot;
    return 0;
}

/* namecase(flags): NAMECASE_FOLD makes every lookup of this process also find a name that differs from the asked one only in case, as a Windows program expects
 * (winrun asks at its start; docs/UNIFIED_ROOT.md, phase 2, and kernel/fs/vfs.c dir_lookup); 0 turns it off; -1 only asks. The result is the setting before. */
static long sys_namecase(TrapFrame *tf) {
    long flags = (long)A0(tf);
    Process *p = me();
    long was = p->nocase ? NAMECASE_FOLD : 0;
    if (flags == -1) return was;
    if (flags & ~(long)NAMECASE_FOLD) return -EINVAL;
    p->nocase = (flags & NAMECASE_FOLD) != 0;
    return was;
}

/* sigaltstack(sp, size): the calling thread's alternate signal stack, where a handler with SA_NATIVE_ONSTACK gets its frame (kernel/sys/signal.c); size 0
 * removes it. winrun gives every Windows thread one, so that STATUS_STACK_OVERFLOW can be raised on a stack that has run out (2026-12-01, docs/WINDOWS.md).
 * The Linux personality has its own call (kernel/linux/signal.c); both set the same two fields, which exec clears. */
static long sys_sigaltstack(TrapFrame *tf) {
    u64 sp = A0(tf), size = A1(tf);
    if (size && (size < 4096 || sp >= USER_TOP || size > USER_TOP - sp)) return -EINVAL;
    current->alt_sp = size ? sp : 0;
    current->alt_size = size;
    return 0;
}

/* alarm(seconds): SIGALRM once, that many seconds from now (0 cancels the alarm); the result is what was left of the previous alarm, in whole seconds rounded up. */
static long sys_alarm(TrapFrame *tf) {
    Process *p = me();
    u64 now = uptime_ms_ceil(), secs = A0(tf);          /* (rounded up: the alarm never comes early, kernel/drivers/timer.c) */
    u64 f = irq_save();
    u64 prev = p->alarm_at;
    long left = prev ? (long)(((prev > now ? prev - now : 0) + 999) / 1000) : 0;
    p->alarm_at = secs ? now + secs * 1000 : 0;
    p->alarm_interval = 0;                          /* alarm() and setitimer(ITIMER_REAL) are one timer (docs/COMPAT.md): the alarm replaces an interval as well */
    if (!prev && p->alarm_at) g_alarms_armed++;
    else if (prev && !p->alarm_at) g_alarms_armed--;
    irq_restore(f);
    return left;
}

static long sys_waitpid(TrapFrame *tf) {
    int status = 0;
    long r = process_wait((int)A0(tf), &status, (int)A2(tf));
    if (r > 0 && A1(tf) && copy_to_user((void *)A1(tf), &status, sizeof status)) return -EFAULT;
    return r;
}

static long sys_kill(TrapFrame *tf) {
    long pid = (long)A0(tf);
    int sig = (int)A1(tf);
    if (A1(tf) >= NSIG || sig < 0 || sig >= NSIG || sig == SIGCANCEL) return -EINVAL;      /* SIGCANCEL is thread-directed only (tgkill) */
    return signal_kill(me(), pid, sig);                                 /* kernel/sys/signal.c: shared with the Linux personality's kill */
}

static long sys_setpgid(TrapFrame *tf) {
    if ((s64)A0(tf) < 0 || A0(tf) > 0x7fffffffUL || (s64)A1(tf) < 0 || A1(tf) > 0x7fffffffUL) return -EINVAL;
    int pid = (int)A0(tf), pg = (int)A1(tf);
    /* the lookup and every use of the target in one stretch under Giant: a child reaped meanwhile would be freed memory (a Process has no reference count;
     * review-linux-abi, 2026-12-15, finding 15) */
    u64 f = irq_save();
    Process *t = pid ? process_by_pid(pid) : me();
    long rc = 0;
    if (!t || t->state == PROC_ZOMBIE) rc = -ESRCH;
    else if (t != me() && t->ppid != me()->pid) rc = -EPERM;
    else if (t->sid == t->pid) rc = -EPERM;                             /* a session leader keeps its group */
    else if (t->sid != me()->sid) rc = -EPERM;
    else if (pg && pg != t->pid && !pgrp_in_session(pg, t->sid)) rc = -EPERM;  /* only a group of the same session may be joined */
    if (!rc) {
        int old_pgid = t->pgid;
        t->pgid = pg ? pg : t->pid;
        if (old_pgid != t->pgid) pgrp_check_orphaned(old_pgid);    /* leaving may have orphaned the old group (job control) */
    }
    irq_restore(f);
    return rc;
}

static long sys_getpgid(TrapFrame *tf) {
    if (A0(tf) > 0x7fffffffUL) return -ESRCH;
    u64 f = irq_save();                                                 /* (the same reason as setpgid's) */
    Process *t = A0(tf) ? process_by_pid((int)A0(tf)) : me();
    long rc = t ? t->pgid : -ESRCH;
    irq_restore(f);
    return rc;
}

static long sys_setsid(TrapFrame *tf) {
    (void)tf;
    int old_pgid = me()->pgid;
    me()->sid = me()->pgid = me()->pid;
    if (old_pgid != me()->pgid) pgrp_check_orphaned(old_pgid);
    me()->ctty = NULL;                      /* a new session starts without a controlling terminal */
    return me()->sid;
}

static long sys_tcsetpgrp(TrapFrame *tf) {                              /* legacy: libgap uses ioctl(TIOCSPGRP) on the descriptor, which has the checks */
    return -ENOSYS;
}

static long sys_yield(TrapFrame *tf) { (void)tf; task_yield(); return 0; }

static long sys_pause(TrapFrame *tf) {
    (void)tf;
    u64 f = irq_save();
    while (!signal_pending_now(me())) {
        current->intr = true;
        current->state = TASK_SLEEPING;
        current->wake_ms = ~0ULL;
        schedule();
        current->intr = false;
    }
    irq_restore(f);
    return -EINTR;
}

static long sys_nanosleep(TrapFrame *tf) {
    u64 end;
    long rc = deadline_from_timespec((void *)A0(tf), &end);
    if (rc) return rc;
    u64 f = irq_save();
    while (uptime_ms() < end) {
        if (signal_pending_now(me())) { irq_restore(f); return -EINTR; }
        current->intr = true;
        current->wake_ms = end;
        current->state = TASK_SLEEPING;
        schedule();
        current->intr = false;
    }
    irq_restore(f);
    return 0;
}

static long sys_clock_gettime(TrapFrame *tf) {
    struct gtimespec ts;
    u64 ns = A0(tf) == CLOCK_MONOTONIC ? uptime_ns() : time_now_ns();          /* (to the nanosecond since the uptime counts the TSC) */
    ts.tv_sec = (s64)(ns / 1000000000ULL);
    ts.tv_nsec = (s64)(ns % 1000000000ULL);
    return copy_to_user((void *)A1(tf), &ts, sizeof ts);
}

static long sys_gettime_ms(TrapFrame *tf) { (void)tf; return (long)time_now_ms(); }

static long sys_setname(TrapFrame *tf) {
    char name[32];
    int n = strncpy_from_user(name, (const char *)A0(tf), sizeof name);
    if (n < 0 && n != -ENAMETOOLONG) return n;
    name[sizeof name - 1] = 0;
    strlcpy(me()->name, name, sizeof me()->name);
    return 0;
}

static long sys_debuglog(TrapFrame *tf) {
    char line[200];
    int n = strncpy_from_user(line, (const char *)A0(tf), sizeof line);
    if (n < 0 && n != -ENAMETOOLONG) return n;
    line[sizeof line - 1] = 0;
    klog(me()->name, "%s", line);
    return 0;
}

/* ------------------------------------------------------------------ files */

static long sys_open(TrapFrame *tf) {
    char *path = kmalloc(PATH_MAX);
    if (!path) return -ENOMEM;
    long rc = get_path(A0(tf), path);
    if (rc == 0) {
        Process *p = me();
        int flags = (int)A1(tf);
        File *f;
        rc = vfs_open(path, flags, (u32)A2(tf) & ~p->umask, &p->cred, p->cwd, &f);
        if (rc == 0) {
            char *abs = kmalloc(PATH_MAX);                              /* (not on the kernel stack: PATH_MAX is 4096) */
            if (abs && path_normalize(p->cwd_path, path, abs, PATH_MAX) == 0) file_set_path(f, abs);   /* /proc/<pid>/fd/N shows this (and fchdir takes it) */
            kfree(abs);
            rc = fd_install(p, f, 0, (flags & O_CLOEXEC) ? FD_CLOEXEC : 0);
            if (rc < 0) file_put(f);
        }
    }
    kfree(path);
    return rc;
}

static long sys_close(TrapFrame *tf) { return fd_close(me(), (int)A0(tf)); }

static long sys_read(TrapFrame *tf) {
    File *f = fd_get_ref(me(), (int)A0(tf));          /* a reference, taken under the table lock: another thread may close the fd */
    if (!f) return -EBADF;
    size_t n = A2(tf), total = 0;
    u8 *ubuf = (u8 *)A1(tf);
    if (!user_range_ok(ubuf, n)) { file_put(f); return -EFAULT; }
    size_t chunk = MIN(n, (size_t)IO_CHUNK);
    u8 *kbuf = kmalloc(chunk ? chunk : 1);
    if (!kbuf) { file_put(f); return -ENOMEM; }
    long rc = 0;
    while (total < n) {
        size_t want = MIN(n - total, chunk);
        ssize_t r = vfs_read(f, kbuf, want);
        if (r < 0) { rc = total ? (long)total : r; break; }
        if (r == 0) { rc = (long)total; break; }
        if (copy_to_user(ubuf + total, kbuf, (size_t)r)) { rc = total ? (long)total : -EFAULT; break; }
        total += (size_t)r;
        rc = (long)total;
        if ((size_t)r < want) break;
    }
    file_put(f);
    kfree(kbuf);
    return rc;
}

static long sys_write(TrapFrame *tf) {
    File *f = fd_get_ref(me(), (int)A0(tf));
    if (!f) return -EBADF;
    size_t n = A2(tf), total = 0;
    const u8 *ubuf = (const u8 *)A1(tf);
    if (!user_range_ok(ubuf, n)) { file_put(f); return -EFAULT; }
    size_t chunk = MIN(n, (size_t)IO_CHUNK);
    u8 *kbuf = kmalloc(chunk ? chunk : 1);
    if (!kbuf) { file_put(f); return -ENOMEM; }
    long rc = 0;
    while (total < n) {
        size_t want = MIN(n - total, chunk);
        if (copy_from_user(kbuf, ubuf + total, want)) { rc = total ? (long)total : -EFAULT; break; }
        ssize_t w = vfs_write(f, kbuf, want);
        if (w < 0) { rc = total ? (long)total : w; break; }
        total += (size_t)w;
        rc = (long)total;
        if ((size_t)w < want) break;
    }
    file_put(f);
    kfree(kbuf);
    return rc;
}

/* Every call that uses the File of a descriptor holds a reference for as long as it does (fd_get_ref ... file_put): the kernel is preemptive, and a sibling thread
 * that closes the descriptor meanwhile would otherwise free the File under the call (docs/HARDENING.md, third round, "Descriptor references"). */
static long sys_lseek(TrapFrame *tf) {
    File *f = fd_get_ref(me(), (int)A0(tf));
    if (!f) return -EBADF;
    long rc = vfs_lseek(f, (s64)A1(tf), (int)A2(tf));
    file_put(f);
    return rc;
}

static void file_stat(File *f, struct gstat *st) {
    if (f->vn) vnode_stat(f->vn, st);
    else { memset(st, 0, sizeof *st); st->st_mode = S_IFIFO | 0600; }
}

static long do_stat(TrapFrame *tf, int flags) {
    char *path = kmalloc(PATH_MAX);
    if (!path) return -ENOMEM;
    struct gstat st;
    long rc = get_path(A0(tf), path);
    if (rc == 0) rc = vfs_stat(path, me()->cwd, &me()->cred, flags, &st);
    kfree(path);
    if (rc) return rc;
    return copy_to_user((void *)A1(tf), &st, sizeof st);
}

static long sys_stat(TrapFrame *tf) { return do_stat(tf, 0); }
static long sys_lstat(TrapFrame *tf) { return do_stat(tf, LOOKUP_NOFOLLOW); }

static long sys_fstat(TrapFrame *tf) {
    File *f = fd_get_ref(me(), (int)A0(tf));
    if (!f) return -EBADF;
    struct gstat st;
    file_stat(f, &st);
    file_put(f);
    return copy_to_user((void *)A1(tf), &st, sizeof st);
}

static long sys_readdir(TrapFrame *tf) {
    File *f = fd_get_ref(me(), (int)A0(tf));
    if (!f) return -EBADF;
    size_t count = A2(tf), done = 0;
    struct gdirent de;
    long rc = 0;
    while (done < count) {
        int r = vfs_readdir(f, &de);
        if (r < 0) { rc = done ? (long)done : r; break; }
        if (r == 0) { rc = (long)done; break; }
        if (copy_to_user((struct gdirent *)A1(tf) + done, &de, sizeof de)) { rc = -EFAULT; break; }
        done++;
        rc = (long)done;
    }
    file_put(f);
    return rc;
}

#define PATH_CALL(name, expr)                                  \
    static long name(TrapFrame *tf) {                          \
        char *path = kmalloc(PATH_MAX);                        \
        if (!path) return -ENOMEM;                             \
        long rc = get_path(A0(tf), path);                      \
        if (rc == 0) rc = (expr);                              \
        kfree(path);                                           \
        return rc;                                             \
    }

PATH_CALL(sys_mkdir, vfs_mkdir(path, (u32)A1(tf) & ~me()->umask, &me()->cred, me()->cwd))
PATH_CALL(sys_unlink, vfs_unlink(path, &me()->cred, me()->cwd))
PATH_CALL(sys_rmdir, vfs_rmdir(path, &me()->cred, me()->cwd))
PATH_CALL(sys_truncate, vfs_truncate(path, A1(tf), &me()->cred, me()->cwd))
PATH_CALL(sys_chmod, vfs_chmod(path, (u32)A1(tf), &me()->cred, me()->cwd))
PATH_CALL(sys_chown, vfs_chown(path, (u32)A1(tf), (u32)A2(tf), &me()->cred, me()->cwd))

static long sys_access(TrapFrame *tf) {
    char *path = kmalloc(PATH_MAX);
    if (!path) return -ENOMEM;
    long rc = get_path(A0(tf), path);
    if (rc == 0) {
        VNode *v;
        rc = vfs_lookup(path, me()->cwd, &me()->cred, 0, &v);
        if (rc == 0) {
            rc = (A1(tf) & 7) ? vfs_access(v, &me()->cred, (int)(A1(tf) & 7)) : 0;
            vnode_put(v);
        }
    }
    kfree(path);
    return rc;
}

static long sys_rename(TrapFrame *tf) {
    char *a = kmalloc(PATH_MAX), *b = kmalloc(PATH_MAX);
    long rc = -ENOMEM;
    if (a && b) {
        rc = get_path(A0(tf), a);
        if (!rc) rc = get_path(A1(tf), b);
        if (!rc) rc = vfs_rename(a, b, &me()->cred, me()->cwd);
    }
    kfree(a);
    kfree(b);
    return rc;
}

static long sys_link(TrapFrame *tf) {
    char *a = kmalloc(PATH_MAX), *b = kmalloc(PATH_MAX);
    long rc = -ENOMEM;
    if (a && b) {
        rc = get_path(A0(tf), a);
        if (!rc) rc = get_path(A1(tf), b);
        if (!rc) rc = vfs_link(me()->cwd, a, me()->cwd, b, &me()->cred, false);         /* link(2) never follows the old name's final link */
    }
    kfree(a);
    kfree(b);
    return rc;
}

static long sys_symlink(TrapFrame *tf) {
    char *a = kmalloc(PATH_MAX), *b = kmalloc(PATH_MAX);
    long rc = -ENOMEM;
    if (a && b) {
        rc = get_path(A0(tf), a);
        if (!rc) rc = get_path(A1(tf), b);
        if (!rc) rc = vfs_symlink(a, b, &me()->cred, me()->cwd);
    }
    kfree(a);
    kfree(b);
    return rc;
}

static long sys_readlink(TrapFrame *tf) {
    char *path = kmalloc(PATH_MAX), *out = kmalloc(PATH_MAX);
    long rc = -ENOMEM;
    if (path && out) {
        rc = get_path(A0(tf), path);
        if (!rc) {
            ssize_t n = vfs_readlink(path, out, MIN(A2(tf), (u64)PATH_MAX), me()->cwd, &me()->cred);
            rc = n < 0 ? n : (copy_to_user((void *)A1(tf), out, (size_t)n) ? -EFAULT : n);
        }
    }
    kfree(path);
    kfree(out);
    return rc;
}

/* The working directory of p becomes v (a reference the process takes over); abs is its normalized absolute path. Another thread may be resolving a relative path against the
 * old directory right now, so a threaded process keeps the old reference in a small ring and drops the oldest one instead (everything is released at exit). */
void process_set_cwd(Process *p, VNode *v, const char *abs) {
    /* Reading the old directory, keeping it in the ring and storing the new one are one step under Giant: two threads that changed directory at once both
     * read the same old one and both put it in the ring (one reference, two entries: freed twice later), and the directory one of them had stored leaked
     * (before 2026-12-15: review-linux-abi, finding 17). The reference that drops out is given back afterwards, outside. */
    u64 f = irq_save();
    VNode *old = p->cwd;
    if (old && p->nthreads > 1) {
        VNode *drop = p->old_cwd[0];
        for (unsigned i = 0; i + 1 < ARRAY_SIZE(p->old_cwd); i++) p->old_cwd[i] = p->old_cwd[i + 1];
        p->old_cwd[ARRAY_SIZE(p->old_cwd) - 1] = old;
        old = drop;
    }
    p->cwd = v;
    strlcpy(p->cwd_path, abs, sizeof p->cwd_path);
    irq_restore(f);
    if (old) vnode_put(old);
}

static long sys_chdir(TrapFrame *tf) {
    char *path = kmalloc(PATH_MAX);
    if (!path) return -ENOMEM;
    long rc = get_path(A0(tf), path);
    if (rc == 0) {
        Process *p = me();
        VNode *v;
        rc = vfs_lookup(path, p->cwd, &p->cred, LOOKUP_DIR, &v);
        if (rc == 0 && (rc = vfs_access(v, &p->cred, X_OK)) != 0) vnode_put(v);
        if (rc == 0) {
            /* Process.cwd_path is PATH_MAX bytes since 2026-12-08 (it was 256, and a deeper directory's path was cut, so getcwd said something else). A directory
             * whose absolute path would not fit (a relative chdir from deep down) is refused with ENAMETOOLONG rather than entered under a path that names
             * another place. */
            char *norm = kmalloc(PATH_MAX);
            if (!norm) rc = -ENOMEM;
            else rc = path_normalize(p->cwd_path, path, norm, PATH_MAX);
            if (rc == 0) process_set_cwd(p, v, norm);
            else vnode_put(v);
            kfree(norm);
        }
    }
    kfree(path);
    return rc;
}

static long sys_getcwd(TrapFrame *tf) {
    const char *c = me()->cwd_path;
    size_t len = strlen(c) + 1;
    if (len > A1(tf)) return -ERANGE;
    return copy_to_user((void *)A0(tf), c, len) ? -EFAULT : (long)len;
}

static long sys_dup(TrapFrame *tf) {
    File *f = fd_get_ref(me(), (int)A0(tf));        /* the reference is taken under the table lock: a sibling thread's close cannot free the file first */
    if (!f) return -EBADF;
    long fd = fd_install(me(), f, 0, 0);
    if (fd < 0) file_put(f);
    return fd;
}

static long sys_dup2(TrapFrame *tf) {
    int oldfd = (int)A0(tf), newfd = (int)A1(tf);
    File *f = fd_get_ref(me(), oldfd);                                 /* referenced under the table lock (docs/FDS_REVIEW.md, finding 3) */
    if (!f) return -EBADF;
    if (newfd < 0 || newfd >= rlimit_nofile(me())) { file_put(f); return -EBADF; }      /* RLIMIT_NOFILE */
    if (oldfd == newfd) { file_put(f); return newfd; }
    return fd_place(me(), newfd, f, 0);                                /* grows the table when newfd is beyond it */
}

static long sys_pipe(TrapFrame *tf) {
    File *r, *w;
    int rc = vfs_pipe(&r, &w);
    if (rc) return rc;
    int fds[2];
    fds[0] = fd_install(me(), r, 0, 0);
    fds[1] = fds[0] >= 0 ? fd_install(me(), w, 0, 0) : -EMFILE;
    if (fds[0] < 0 || fds[1] < 0) {
        int err = fds[0] < 0 ? fds[0] : fds[1];                     /* EMFILE at the limit, ENOMEM when the table could not grow (it said EMFILE for both) */
        if (fds[0] >= 0) fd_close(me(), fds[0]); else file_put(r);
        file_put(w);
        return err;
    }
    if (copy_to_user((void *)A0(tf), fds, sizeof fds)) {
        fd_close(me(), fds[0]);
        fd_close(me(), fds[1]);
        return -EFAULT;
    }
    return 0;
}

static long sys_fcntl(TrapFrame *tf) {
    Process *p = me();
    int fd = (int)A0(tf);
    File *f = fd_get_ref(p, fd);                    /* held for the whole call: a sibling thread may close fd meanwhile (docs/FDS_REVIEW.md, finding 3) */
    if (!f) return -EBADF;
    long rc;
    switch (A1(tf)) {
    case F_DUPFD:
        if ((int)A2(tf) < 0 || (int)A2(tf) >= rlimit_nofile(p)) { rc = -EINVAL; break; }      /* fcntl(2): the lowest number asked for is beyond RLIMIT_NOFILE */
        rc = fd_install(p, f, (int)A2(tf), 0);     /* the table takes over the reference */
        if (rc >= 0) return rc;
        break;
    case F_GETFD: rc = fd_getflags(p, fd); break;   /* the flags are read and written under the table lock (finding 2) */
    case F_SETFD: rc = fd_setflags(p, fd, (u8)A2(tf), 0xff); break;
    case F_GETFL: rc = f->flags; break;
    case F_SETFL: f->flags = (f->flags & O_ACCMODE) | ((int)A2(tf) & (O_APPEND | O_NONBLOCK)); rc = 0; break;
    case F_GETLK: case F_SETLK: case F_SETLKW: rc = filelock_fcntl(p, fd, (int)A1(tf), false, A2(tf)); break;     /* the record locks Linux programs share (kernel/fs/filelock.c) */
    default: rc = -EINVAL;
    }
    file_put(f);
    return rc;
}

static long sys_ftruncate(TrapFrame *tf) {
    File *f = fd_get_ref(me(), (int)A0(tf));
    if (!f) return -EBADF;
    long rc = vfs_ftruncate(f, A1(tf));
    file_put(f);
    return rc;
}

static long sys_ioctl(TrapFrame *tf) {
    File *f = fd_get_ref(me(), (int)A0(tf));
    if (!f) return -EBADF;
    u8 buf[256];
    memset(buf, 0, sizeof buf);
    if (A2(tf) && user_range_ok((void *)A2(tf), sizeof buf) == false) { file_put(f); return -EFAULT; }
    if (A2(tf)) copy_from_user(buf, (void *)A2(tf), sizeof buf);       /* best effort: short mappings just read less */
    long rc = vfs_ioctl(f, A1(tf), buf);
    file_put(f);
    if (rc >= 0 && A2(tf)) copy_to_user((void *)A2(tf), buf, sizeof buf);
    return rc;
}

/* poll(fds, nfds, timeout): kernel/fs/pollq.c waits on the wait queues of the descriptors (include/pollq.h), so a change is noticed at once; a descriptor whose
 * file type has no queue is looked at again every 2 ms, as this call always did. A descriptor that is not open (a negative one too) answers POLLNVAL and counts as
 * ready. Up to RLIMIT_NOFILE entries (until 2026-12-08: 64), the same code as the Linux personality's poll. */
static long sys_poll(TrapFrame *tf) {
    long timeout = (long)A2(tf);
    u64 nowms = uptime_ms_ceil();                                       /* (rounded up: never early, kernel/drivers/timer.c) */
    u64 deadline = timeout < 0 || (u64)timeout >= ~0ULL - nowms ? ~0ULL : nowms + (u64)timeout;
    return pollq_poll_user(A0(tf), A1(tf), deadline, 0);
}

/* ppoll(fds, nfds, timeout, mask), written from ppoll(2) and POSIX's pselect: poll with a struct gtimespec as the time limit (NULL: none; it is not written back,
 * as POSIX has it) and, when mask is not NULL, the thread's signal mask replaced by *mask while the call waits, the way sigsuspend replaces it (Task.saved_mask):
 * a signal the mask lets through ends the wait with EINTR, its handler runs under the temporary mask and returns to the old one, and without a handler the old mask
 * is back when the call returns (signal_deliver). The race it closes: a program that blocks SIGCHLD, checks its children and then waits misses no SIGCHLD. */
static long sys_ppoll(TrapFrame *tf) {
    u64 deadline = ~0ULL;
    if (A2(tf)) {
        long rc = deadline_from_timespec((const void *)A2(tf), &deadline);
        if (rc) return rc;
    }
    if (A3(tf)) {
        u32 mask;
        if (copy_from_user(&mask, (const void *)A3(tf), sizeof mask)) return -EFAULT;
        Task *t = current;
        u64 f = irq_save();
        t->saved_mask = t->sig_blocked;
        t->saved_mask_valid = true;
        t->sig_blocked = mask & ~((1U << SIGKILL) | (1U << SIGSTOP));
        irq_restore(f);
    }
    return pollq_poll_user(A0(tf), A1(tf), deadline, 0);
}

/* ------------------------------------------------------------------ memory */

static long do_brk(TrapFrame *tf) {
    AddrSpace *as = &me()->as;
    u64 want = A0(tf);
    if (want == 0 || want < as->brk_start || want > as->brk_start + (1UL << 30)) return (long)as->brk;
    u64 nb = ALIGN_UP(want, PAGE_SIZE), ob = ALIGN_UP(as->brk, PAGE_SIZE);
    if (nb > ob) {
        if (uvm_map(as, ob, nb - ob, PROT_READ | PROT_WRITE, VMA_HEAP)) return (long)as->brk;
    } else if (nb < ob) {
        uvm_unmap(as, nb, ob - nb);
    }
    as->brk = want;
    return (long)want;
}

static long do_mmap(TrapFrame *tf) {
    AddrSpace *as = &me()->as;
    u64 addr = A0(tf), len = A1(tf);
    u32 prot = (u32)A2(tf);
    int flags = (int)A3(tf), fd = (int)A4(tf);
    u64 off = A5(tf);
    if (!len) return -EINVAL;
    if (len > USER_TOP) return -ENOMEM;                     /* more than the user half (a page multiple near 2^64 included, which ALIGN_UP would wrap to 0): Linux's ENOMEM */
    len = ALIGN_UP(len, PAGE_SIZE);
    File *f FILE_REF = NULL;                                /* held for the whole call and put on every return (FILE_REF, vfs.h): the copy below reads it and may sleep */
    if (!(flags & MAP_ANONYMOUS)) {                         /* what can be refused is refused before anything already mapped at a fixed address is replaced */
        f = fd_get_ref(me(), fd);
        if (!f || !f->vn) return -EBADF;
        /* mmap(2)'s EACCES: every file mapping reads the file, so a descriptor open for writing only maps nothing; and a shared mapping that may be written
         * writes the file, so it needs a descriptor open for reading and writing. Before 2026-12-15 a shared mapping took the caller's prot whatever the
         * descriptor allowed, and the pages of a tmpfs file are the file itself: a root-owned file anybody may read (/etc/passwd, a set-uid program) could be
         * written through it (review-linux-abi, finding 19; do_mprotect keeps the mapping that way). */
        if ((f->flags & O_ACCMODE) == O_WRONLY) return -EACCES;
        if ((flags & MAP_SHARED) && (prot & PROT_WRITE) && (f->flags & O_ACCMODE) != O_RDWR) return -EACCES;
        if (off & (PAGE_SIZE - 1)) return -EINVAL;
    }
    if (flags & MAP_FIXED) {
        if (addr > USER_TOP - len) return -ENOMEM;          /* the range runs past the user half: refused before anything is unmapped (it took the stack with it) */
        if (addr & (PAGE_SIZE - 1)) return -EINVAL;
        uvm_unmap(as, addr, len);
    } else {
        addr = uvm_find_free(as, len);
        if (!addr) return -ENOMEM;
    }

    if (!f) {
        int rc = uvm_map(as, addr, len, prot, 0);
        return rc ? rc : (long)addr;
    }

    VNode *v = f->vn;
    /* Device memory (framebuffer) and shared buffers (tmpfs files mapped MAP_SHARED, e.g. window contents). RAM pages are
     * reference counted and mapped write-back; anything else (MMIO, framebuffer) is write-combining. */
    if (v->ops && v->ops->mmap_phys && ((flags & MAP_SHARED) || !S_ISREG(v->mode))) {
        if (off & (PAGE_SIZE - 1)) return -EINVAL;
        int rc = uvm_map(as, addr, len, prot, VMA_IO);
        if (rc) return rc;
        Vma *vma = vma_find(as, addr);
        for (u64 o = 0; o < len; o += PAGE_SIZE) {
            paddr_t pa;
            bool ram;
            if (S_ISREG(v->mode) && v->ops->cache_page) {
                /* a file's own page, its reference taken under the file system's lock: mmap_phys hands the page out without one, and a truncation
                 * between it and the pmm_get_page below freed the page first; the mapping then showed a free page (taken for device memory, or with a
                 * reference on a page already given to somebody else). Before 2026-12-15: review-linux-abi, finding 22. */
                if (v->ops->cache_page(v, off + o, &pa)) { uvm_unmap(as, addr, len); return -EINVAL; }
                ram = true;
            } else {
                if (v->ops->mmap_phys(v, off + o, &pa)) { uvm_unmap(as, addr, len); return -EINVAL; }
                ram = pmm_page_managed(pa);
                if (ram) pmm_get_page(pa);
            }
            if (!ram && vma) vma->flags |= VMA_WC;
            if (vmm_map(as->pml4, addr + o, pa, pte_flags_for(prot, ram ? 0 : VMA_WC))) {
                if (ram) pmm_free_page(pa);
                uvm_unmap(as, addr, len);
                return -ENOMEM;
            }
        }
        if (S_ISREG(v->mode)) uvm_attach_file(as, addr, f, off, addr);  /* the mapping keeps its file (and a writer's write access: execve gives ETXTBSY meanwhile, as on Linux); no page comes from the cache (file_vend = start) */
        return (long)addr;
    }
    /* A file that only looks regular, with no file system behind it (signalfd, pidfd), has nothing to map: Linux's ENODEV. Before 2026-12-15 it was "read"
     * page by page below, with the address-space lock held: a signalfd's read waits for a signal, and the process's other threads then waited for the lock
     * in mmap and in page faults, where nothing woke them (review-linux-abi, finding 25: one way to the worker that SIGKILL did not end). */
    if (!S_ISREG(v->mode) || !v->mount) return -ENODEV;
    if (pagecache_enabled() && pagecache_lazy_ok(v)) {      /* the page cache (docs/PAGECACHE.md): nothing is read now; each page is the file's shared page until this mapping writes it */
        int rc = uvm_map(as, addr, len, prot, VMA_FILE);
        if (!rc) uvm_set_file(as, addr, len, f->path, false, v->mount ? v->mount->id : 0, v->ino, off);
        if (!rc) uvm_attach_file(as, addr, f, off, addr + len);
        return rc ? rc : (long)addr;
    }
    int rc = uvm_map(as, addr, len, prot | PROT_WRITE, VMA_FILE);   /* private copy: fill now, then drop write if not requested */
    if (!rc) uvm_set_file(as, addr, len, f->path, false, v->mount ? v->mount->id : 0, v->ino, off);        /* what /proc/<pid>/maps names the mapping */
    if (!rc) rc = uvm_populate(as, addr, len);
    if (rc) return rc;
    u64 save = f->off;
    for (u64 o = 0; o < len; o += PAGE_SIZE) {
        paddr_t pa = vmm_translate(as->pml4, addr + o, NULL);
        f->off = off + o;
        vfs_read(f, phys_to_virt(pa), PAGE_SIZE);
    }
    f->off = save;
    if (!(prot & PROT_WRITE)) uvm_protect(as, addr, len, prot);
    return (long)addr;
}

static long do_munmap(TrapFrame *tf) {
    u64 addr = A0(tf), len = A1(tf);
    if (addr & (PAGE_SIZE - 1) || !len || addr > USER_TOP || len > USER_TOP - addr) return -EINVAL;     /* Linux's rule: a range past the user half is refused whole */
    len = ALIGN_UP(len, PAGE_SIZE);
    return uvm_unmap(&me()->as, addr, len);
}

static long do_mprotect(TrapFrame *tf) {
    u64 addr = A0(tf), len = ALIGN_UP(A1(tf), PAGE_SIZE);
    u32 prot = (u32)A2(tf);
    if (addr & (PAGE_SIZE - 1)) return -EINVAL;
    /* mprotect(2)'s EACCES: write access to a shared mapping of a file that was not opened for reading and writing (the check do_mmap makes, which mprotect
     * would otherwise undo). The shared file mappings are the VMA_IO ones that keep their File (uvm_attach_file). */
    if ((prot & PROT_WRITE) && len <= USER_TOP && addr <= USER_TOP - len) {
        for (const Vma *v = me()->as.vmas; v; v = v->next)
            if (v->start < addr + len && v->end > addr && (v->flags & VMA_IO) && v->mfile && (v->mfile->flags & O_ACCMODE) != O_RDWR) return -EACCES;
    }
    return uvm_protect(&me()->as, addr, len, prot);
}

/* The mappings of a process are shared by all its threads: every call that changes them (and fork's copy, and the page
 * fault handler) holds the address space lock, a sleeping mutex, for its whole duration. */
#define MM_LOCKED(name, impl)                                  \
    static long name(TrapFrame *tf) {                          \
        AddrSpace *as = &me()->as;                             \
        mutex_lock(&as->lock);                                 \
        long r = impl(tf);                                     \
        mutex_unlock(&as->lock);                               \
        return r;                                              \
    }

MM_LOCKED(sys_brk, do_brk)
MM_LOCKED(sys_mmap, do_mmap)
MM_LOCKED(sys_munmap, do_munmap)
MM_LOCKED(sys_mprotect, do_mprotect)

/* ------------------------------------------------------------------ system */

static long sys_uname(TrapFrame *tf) {
    struct guname u;
    memset(&u, 0, sizeof u);
    strlcpy(u.sysname, "Gensokyo", sizeof u.sysname);
    strlcpy(u.nodename, "gensokyo", sizeof u.nodename);
    strlcpy(u.release, KERNEL_VERSION, sizeof u.release);
    strlcpy(u.version, "TouhouOS fan build", sizeof u.version);
    strlcpy(u.machine, "x86_64", sizeof u.machine);
    strlcpy(u.codename, KERNEL_CODENAME, sizeof u.codename);
    return copy_to_user((void *)A0(tf), &u, sizeof u);
}

static long sys_sysinfo(TrapFrame *tf) {
    struct gsysinfo si;
    memset(&si, 0, sizeof si);
    si.uptime_ms = uptime_ms();
    si.total_ram = pmm_total_pages() * PAGE_SIZE;
    si.free_ram = pmm_free_pages_count() * PAGE_SIZE;
    si.heap_used = heap_bytes_in_use();
    si.nprocs = (u32)process_count();
    si.ntasks = (u32)task_count();
    si.ticks = timer_ticks();
    for (int i = 0; i < 16; i++) si.irqs += irq_count(i);
    si.fb_width = g_fb.width;
    si.fb_height = g_fb.height;
    strlcpy(si.cpu_brand, g_cpu.brand, sizeof si.cpu_brand);
    return copy_to_user((void *)A0(tf), &si, sizeof si);
}

static long sys_reboot(TrapFrame *tf) {
    /* root, or anyone sitting at the machine: members of the shrine group may close it up (the desktop's Shut down button) */
    if (me()->cred.uid != 0 && !cred_in_group(&me()->cred, GID_SHRINE)) return -EPERM;
    u64 how = A0(tf);
    int via = 0;
    if ((how & 0xFF00) == 0x200) {                                          /* REBOOT_VIA(way): a restart that starts with one chosen way */
        via = (int)(how & 0xFF);
        if (via > RESET_LAST) return -EINVAL;
        how = REBOOT_RESTART;
    }
    if (how == REBOOT_CHECK) return 0;
    tcowdt_shutdown();                                                      /* the watchdog gives the shutdown time of its own; the panic record says "shut down" */
    if (how == REBOOT_POWEROFF) machine_prepare_poweroff();                 /* Wake on LAN: armed first, so that what it logs reaches the disk below */
    bootlog_shutdown();                                                     /* the kernel log on the stick gets its last lines first */
    vfs_sync_all();                                                         /* never leave the shrine with unwritten records */
    storage_shutdown();                                                     /* the OUTSIDEWORLD volume's binds, then the volume, unmounted: clean (kernel/fs/mountpolicy.c) */
    if ((how & 0xFF00) == 0x100) qemu_exit((int)(how & 0xFF));            /* test harness: leave QEMU with a status */
    klog("Gensokyo", "%s requested by '%s'", how == REBOOT_POWEROFF ? "poweroff" : "restart", me()->name);
    if (how == REBOOT_POWEROFF) machine_poweroff();
    machine_reboot(via);
}

static long sys_mount(TrapFrame *tf) {
    if (me()->cred.uid != 0) return -EPERM;
    char src[64], dst[MOUNT_PATH_MAX], type[16], opts[160] = "";
    int n = strncpy_from_user(src, (const char *)A0(tf), sizeof src);
    if (n < 0) return n;
    n = strncpy_from_user(dst, (const char *)A1(tf), sizeof dst);
    if (n < 0) return n;
    n = strncpy_from_user(type, (const char *)A2(tf), sizeof type);
    if (n < 0) return n;
    u32 flags = (u32)A3(tf);
    if (flags & MNT_OPTS) {                                 /* the fifth argument (r8) is an option string */
        n = strncpy_from_user(opts, (const char *)A4(tf), sizeof opts);
        if (n < 0) return n;
        flags &= ~(u32)MNT_OPTS;
    }
    return vfs_mount_opts(type, src, dst, flags, opts);
}

static long sys_umount(TrapFrame *tf) {
    if (me()->cred.uid != 0) return -EPERM;
    char dst[MOUNT_PATH_MAX];
    int n = strncpy_from_user(dst, (const char *)A0(tf), sizeof dst);
    return n < 0 ? n : vfs_umount(dst);
}

static long sys_sync(TrapFrame *tf) {
    (void)tf;
    return vfs_sync_all();                                  /* the first write-back error (EIO from a failing disk), so `sync` can say so */
}

static long sys_statfs(TrapFrame *tf) {
    char *path = kmalloc(PATH_MAX);
    if (!path) return -ENOMEM;
    struct gstatfs st;
    long rc = get_path(A0(tf), path);
    if (rc == 0) rc = vfs_statfs(path, me()->cwd, &me()->cred, &st);
    kfree(path);
    if (rc) return rc;
    return copy_to_user((void *)A1(tf), &st, sizeof st);
}

static long sys_getrandom(TrapFrame *tf) {
    size_t n = MIN(A1(tf), (u64)4096);
    u8 buf[256];
    size_t done = 0;
    while (done < n) {
        size_t c = MIN(n - done, sizeof buf);
        random_fill(buf, c);
        if (copy_to_user((u8 *)A0(tf) + done, buf, c)) return -EFAULT;
        done += c;
    }
    return (long)n;
}

/* ------------------------------------------------------------------ signals */

static long sys_sigaction(TrapFrame *tf) {
    int sig = (int)A0(tf);
    if (sig <= 0 || sig >= NSIG || sig == SIGKILL || sig == SIGSTOP) return -EINVAL;
    Process *p = me();
    if (A2(tf) && copy_to_user((void *)A2(tf), &p->sigact[sig], sizeof(struct gsigaction))) return -EFAULT;
    if (A1(tf)) {
        struct gsigaction a;
        if (copy_from_user(&a, (void *)A1(tf), sizeof a)) return -EFAULT;
        if ((a.handler > SIG_IGN && a.handler >= USER_TOP) || a.restorer >= USER_TOP) return -EINVAL;     /* returning to such an address would fault in the kernel */
        p->sigact[sig] = a;
        if (a.handler == SIG_IGN) p->sig_pending &= ~(1U << sig);
    }
    return 0;
}

static long sys_sigprocmask(TrapFrame *tf) {            /* the mask belongs to the calling thread */
    u32 old = current->sig_blocked;
    u32 set = (u32)A1(tf) & ~((1U << SIGKILL) | (1U << SIGSTOP));
    switch (A0(tf)) {
    case SIG_BLOCK: current->sig_blocked |= set; break;
    case SIG_UNBLOCK: current->sig_blocked &= ~set; break;
    case SIG_SETMASK: current->sig_blocked = set; break;
    default: return -EINVAL;
    }
    if (A2(tf) && copy_to_user((void *)A2(tf), &old, sizeof old)) return -EFAULT;
    return 0;
}

static long sys_sigreturn(TrapFrame *tf) { return sys_sigreturn_impl(tf); }

/* ------------------------------------------------------------------ dispatch */

static SyscallFn g_table[SYS_nsyscalls] = {
    [SYS_exit] = sys_exit, [SYS_read] = sys_read, [SYS_write] = sys_write, [SYS_open] = sys_open,
    [SYS_close] = sys_close, [SYS_lseek] = sys_lseek, [SYS_stat] = sys_stat, [SYS_fstat] = sys_fstat,
    [SYS_lstat] = sys_lstat, [SYS_readdir] = sys_readdir, [SYS_mkdir] = sys_mkdir, [SYS_unlink] = sys_unlink,
    [SYS_rmdir] = sys_rmdir, [SYS_rename] = sys_rename, [SYS_chdir] = sys_chdir, [SYS_getcwd] = sys_getcwd,
    [SYS_dup] = sys_dup, [SYS_dup2] = sys_dup2, [SYS_pipe] = sys_pipe, [SYS_fork] = sys_fork,
    [SYS_execve] = sys_execve, [SYS_waitpid] = sys_waitpid, [SYS_getpid] = sys_getpid, [SYS_getppid] = sys_getppid,
    [SYS_kill] = sys_kill, [SYS_brk] = sys_brk, [SYS_mmap] = sys_mmap, [SYS_munmap] = sys_munmap,
    [SYS_yield] = sys_yield, [SYS_nanosleep] = sys_nanosleep, [SYS_clock_gettime] = sys_clock_gettime,
    [SYS_ioctl] = sys_ioctl, [SYS_uname] = sys_uname, [SYS_sysinfo] = sys_sysinfo, [SYS_reboot] = sys_reboot,
    [SYS_mount] = sys_mount, [SYS_umount] = sys_umount, [SYS_sync] = sys_sync, [SYS_ftruncate] = sys_ftruncate,
    [SYS_getrandom] = sys_getrandom, [SYS_symlink] = sys_symlink, [SYS_link] = sys_link, [SYS_readlink] = sys_readlink,
    [SYS_chmod] = sys_chmod, [SYS_chown] = sys_chown, [SYS_getuid] = sys_getuid, [SYS_getgid] = sys_getgid,
    [SYS_setuid] = sys_setuid, [SYS_setgid] = sys_setgid, [SYS_umask] = sys_umask, [SYS_fcntl] = sys_fcntl,
    [SYS_poll] = sys_poll, [SYS_ppoll] = sys_ppoll, [SYS_setpgid] = sys_setpgid, [SYS_getpgid] = sys_getpgid, [SYS_sigaction] = sys_sigaction,
    [SYS_sigreturn] = sys_sigreturn, [SYS_sigprocmask] = sys_sigprocmask, [SYS_truncate] = sys_truncate,
    [SYS_access] = sys_access, [SYS_setsid] = sys_setsid, [SYS_mprotect] = sys_mprotect, [SYS_pause] = sys_pause,
    [SYS_setname] = sys_setname, [SYS_debuglog] = sys_debuglog, [SYS_gettime_ms] = sys_gettime_ms,
    [SYS_tcsetpgrp] = sys_tcsetpgrp, [SYS_statfs] = sys_statfs, [SYS_setabi] = sys_setabi, [SYS_alarm] = sys_alarm, [SYS_namecase] = sys_namecase,
    [SYS_sigaltstack] = sys_sigaltstack,
};

void syscall_register(int nr, SyscallFn fn) {
    if (nr >= 0 && nr < SYS_nsyscalls) g_table[nr] = fn;
}

SyscallFn syscall_native(int nr) { return nr >= 0 && nr < SYS_nsyscalls ? g_table[nr] : NULL; }

void syscall_dispatch(TrapFrame *tf) {
    sti();
    u64 nr = tf->rax;
    long ret = -ENOSYS;
    bool foreign = current->proc && current->proc->abi == ABI_LINUX;        /* the personality decides what rax means (kernel/linux/syscall.c) */
    if (foreign) { tf->error = nr; ret = linux_syscall(tf); }          /* error is unused for a syscall frame: it keeps the call number for SA_RESTART */
    else if (nr < SYS_nsyscalls && g_table[nr]) ret = g_table[nr](tf);
    if (ret == -EINTR && current->proc && signal_cancel_pending(current)) ret = -ECANCELED;      /* pthread_cancel: see signal.c */
    if (foreign || nr != SYS_sigreturn) tf->rax = (u64)ret;
    task_on_trap_return(tf);                /* reschedule if due, deliver signals */
    /* The way back is an iretq, and an iretq to a non-canonical address is a #GP in ring 0, which is a panic. A call can leave such an address behind: a forged
     * signal frame (rt_sigreturn), a handler changed by another thread while a frame was built, or a `syscall` in the last bytes of the user half (the next
     * instruction is USER_TOP itself). None of that is a reason to stop the machine: the process ends with SIGSEGV, as for a frame it cannot return to.
     * (review-linux-abi, 2026-12-15, findings 3 and 4.) */
    if ((tf->cs & 3) == 3 && tf->rip >= USER_TOP && current->proc) {
        klog("Eiki", "'%s' (pid %d) would return into the Boundary (rip %#lx, rsp %#lx) -- exorcised", current->proc->name, current->proc->pid,
             (unsigned long)tf->rip, (unsigned long)tf->rsp);
        process_exit(SIGSEGV);
    }
    giant_check_user_return();              /* nothing of Giant may be held on the way back to ring 3 (kernel/include/spinlock.h) */
    cli();
}

void syscall_init(void) {
    wrmsr(MSR_STAR, ((u64)0x10 << 48) | ((u64)KERNEL_CS << 32));
    wrmsr(MSR_LSTAR, (u64)syscall_entry);
    wrmsr(MSR_SFMASK, 0x47700);             /* clear IF, DF, TF, AC, NT, IOPL on entry */
}
