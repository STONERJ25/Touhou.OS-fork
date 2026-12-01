/*
 * File locks: one table for every kind (docs/UNIFIED_ROOT.md, rule 5: "one table for every kind of file lock (fcntl, flock, Windows' LockFileEx)"; docs/COMPAT.md,
 * "File locks"). Written from the manual pages fcntl(2) ("Advisory record locking", "Open file description locks"), flock(2) and proc(5) (/proc/locks), and the
 * POSIX description of fcntl; no implementation was read.
 *
 * Three kinds of owner share the table:
 *   - a process (FL_POSIX: fcntl F_SETLK, F_SETLKW): byte ranges. Every lock the process has on a file goes when the process closes ANY descriptor of that file
 *     (filelock_closed, from fd_close and dup2's replacement) and so at its exit; fork does not hand them on, execve keeps them.
 *   - an open file description (FL_OFD: F_OFD_SETLK, F_OFD_SETLKW): byte ranges as above, owned by the open file, which dup and fork share; they go when its last
 *     reference does (filelock_released, from file_put).
 *   - an open file description (FL_FLOCK: flock(2)): the whole file, shared or exclusive; they go with the open file too.
 * POSIX and OFD locks share one space of byte ranges: two locks conflict when their ranges overlap, one of them is a write lock and their owners differ (a process's
 * POSIX lock and an OFD lock it took through some open file are two owners). flock locks live in a space of their own, as on Linux: a flock lock never meets a
 * record lock. An owner's own locks never conflict: setting a lock over them changes them (a read lock becomes a write lock, a range is split or merged).
 *
 * Both personalities use these functions (filelock_fcntl and filelock_flock), with Linux's numbers and struct flock in both (shared/abi.h): a native tool sees the
 * lock dpkg holds on /var/lib/dpkg/lock-frontend, and the reverse.
 *
 * The table is one list of FileLock records, walked with interrupts off (this kernel's lock for short critical sections; it is short: a lock per owner and range,
 * and an owner's adjacent ranges of one type are merged). A waiter sleeps on one queue that every release wakes, and looks again. F_SETLKW between processes is
 * checked for deadlock the way fcntl(2) describes it: a process that would wait for a lock whose owner already waits (directly or through others) for one of its own
 * gets EDEADLK instead. Each record holds a reference to the vnode, so a locked file outlives the names it had.
 */
#include "filelock.h"
#include "kernel.h"
#include "cpu.h"
#include "process.h"
#include "initcall.h"

static FileLock *g_locks;                       /* every lock of the system, oldest first */
static WaitQueue g_lock_wq;                     /* all zero is an empty queue (wq_init): every waiter sleeps here */

typedef struct Waiter { struct Waiter *next; const void *owner; const void *blocked_by; } Waiter;
static Waiter *g_waiters;                       /* owners asleep in a lock call, and the owner of the lock in their way (for EDEADLK) */

static bool overlaps(const FileLock *l, u64 s, u64 e) { return !(l->end < s || l->start > e); }

/* The first lock of another owner in the same space that a lock of `type` on [s, e] would meet. Interrupts off. */
static FileLock *conflict(VNode *vn, int kind, const void *owner, int type, u64 s, u64 e) {
    bool fl = kind == FL_FLOCK;
    for (FileLock *l = g_locks; l; l = l->next) {
        if (l->vn != vn || (l->kind == FL_FLOCK) != fl || (l->kind == kind && l->owner == owner) || !overlaps(l, s, e)) continue;
        if (type == FL_WRITE || l->type == FL_WRITE) return l;
    }
    return NULL;
}

/* Would `me` wait for itself? The chain of waiters that starts at the owner of the lock in its way, followed for a while. Interrupts off. */
static bool deadlock(const void *me, const void *blocker) {
    for (int hops = 0; hops < 32 && blocker; hops++) {
        if (blocker == me) return true;
        const Waiter *w = NULL;
        for (const Waiter *x = g_waiters; x && !w; x = x->next) if (x->owner == blocker) w = x;
        if (!w) return false;
        blocker = w->blocked_by;
    }
    return false;
}

static FileLock *take(FileLock **spare) {
    for (int i = 0; i < 2; i++) if (spare[i]) { FileLock *l = spare[i]; spare[i] = NULL; return l; }
    return NULL;                                /* cannot happen: an operation needs at most two records */
}

static void append(FileLock *n) {
    FileLock **pp = &g_locks;
    while (*pp) pp = &(*pp)->next;
    n->next = NULL;
    *pp = n;
}

/* Makes the locks of (kind, owner) on vn say `type` for [s, e]: what they said there goes (a lock that covers more keeps the rest, split in two if need be), then,
 * unless type is FL_UNLOCK, one lock covers [s, e] and absorbs the owner's locks of the same type that touch it. Interrupts off. spare holds two records that carry a
 * vnode reference each; the ones used are taken out of it, records no longer needed go to *gone. True when the owner gave anything up (a waiter may move on). */
static bool apply(VNode *vn, int kind, const void *owner, int pid, int type, u64 s, u64 e, FileLock **spare, FileLock **gone) {
    bool released = false;
    for (FileLock **pp = &g_locks; *pp;) {
        FileLock *l = *pp;
        if (l->vn != vn || l->kind != kind || l->owner != owner || !overlaps(l, s, e)) { pp = &l->next; continue; }
        released = released || type == FL_UNLOCK || l->type == FL_WRITE || l->start < s || l->end > e;
        if (l->start < s && l->end > e) {                               /* [s, e] lies inside: the head stays, the tail gets a record of its own */
            FileLock *tail = take(spare);
            VNode *v = tail->vn;
            *tail = *l;
            tail->vn = v;
            tail->start = e + 1;
            l->end = s - 1;
            tail->next = l->next;
            l->next = tail;
            pp = &tail->next;
        } else if (l->start < s) {                                      /* it overlaps the start of [s, e] */
            l->end = s - 1;
            pp = &l->next;
        } else if (l->end > e) {                                        /* it overlaps the end */
            l->start = e + 1;
            pp = &l->next;
        } else {                                                        /* inside [s, e]: gone */
            *pp = l->next;
            l->next = *gone;
            *gone = l;
        }
    }
    if (type == FL_UNLOCK) return released;
    if (kind != FL_FLOCK) {
        for (FileLock **pp = &g_locks; *pp;) {                          /* the owner's ranges of the same type that touch [s, e] become one */
            FileLock *l = *pp;
            bool touches = l->vn == vn && l->kind == kind && l->owner == owner && l->type == type &&
                           ((e != FL_EOF && l->start == e + 1) || (s != 0 && l->end == s - 1));
            if (!touches) { pp = &l->next; continue; }
            if (l->start < s) s = l->start;
            if (l->end > e) e = l->end;
            *pp = l->next;
            l->next = *gone;
            *gone = l;
        }
    }
    FileLock *n = take(spare);
    VNode *v = n->vn;
    *n = (FileLock){ .vn = v, .start = s, .end = e, .type = (u8)type, .kind = (u8)kind, .owner = owner, .pid = pid };
    append(n);
    return released;
}

static void free_records(FileLock **spare, FileLock *gone) {
    for (int i = 0; spare && i < 2; i++) if (spare[i]) { vnode_put(spare[i]->vn); kfree(spare[i]); }
    while (gone) {
        FileLock *n = gone->next;
        vnode_put(gone->vn);
        kfree(gone);
        gone = n;
    }
}

int filelock_set(VNode *vn, int kind, const void *owner, int pid, int type, u64 start, u64 end, bool wait) {
    if (!vn || start > end) return -EINVAL;
    FileLock *spare[2] = { NULL, NULL }, *gone = NULL;
    for (int i = 0; i < 2; i++) {
        spare[i] = kzalloc(sizeof(FileLock));
        if (!spare[i]) { free_records(spare, NULL); return -ENOLCK; }
        vnode_get(vn);
        spare[i]->vn = vn;
    }
    Waiter me = { .owner = owner };
    bool released = false;
    int rc = 0;
    u64 fl = irq_save();
    if (kind == FL_FLOCK && type != FL_UNLOCK && conflict(vn, kind, owner, type, start, end)) {
        /* flock(2): converting a lock is not atomic; the old one goes first, and a waiter may get in between (as on Linux and in BSD before it) */
        released = apply(vn, kind, owner, pid, FL_UNLOCK, start, end, spare, &gone);
    }
    for (;;) {
        FileLock *c = type == FL_UNLOCK ? NULL : conflict(vn, kind, owner, type, start, end);
        if (!c) { released = apply(vn, kind, owner, pid, type, start, end, spare, &gone) || released; break; }
        if (!wait) { rc = -EAGAIN; break; }
        if (kind == FL_POSIX && c->kind == FL_POSIX && deadlock(owner, c->owner)) { rc = -EDEADLK; break; }
        if (signal_pending()) { rc = -EINTR; break; }
        if (released) { wq_wake_all(&g_lock_wq); released = false; }
        me.blocked_by = c->owner;
        me.next = g_waiters;
        g_waiters = &me;
        current->intr = true;
        wq_block(&g_lock_wq);
        current->intr = false;
        for (Waiter **pp = &g_waiters; *pp; pp = &(*pp)->next) if (*pp == &me) { *pp = me.next; break; }
    }
    if (released) wq_wake_all(&g_lock_wq);
    irq_restore(fl);
    free_records(spare, gone);
    return rc;
}

bool filelock_test(VNode *vn, int kind, const void *owner, int type, u64 start, u64 end, FileLock *out) {
    u64 fl = irq_save();
    FileLock *c = conflict(vn, kind, owner, type, start, end);
    if (c) *out = *c;
    irq_restore(fl);
    return c != NULL;
}

/* Takes out every record `match` says yes to; wakes the waiters when it took any. */
static void drop_where(bool (*match)(const FileLock *l, const void *a, const void *b), const void *a, const void *b) {
    if (!g_locks) return;                       /* the common case: no lock anywhere, and this runs at every close */
    FileLock *gone = NULL;
    u64 fl = irq_save();
    for (FileLock **pp = &g_locks; *pp;) {
        FileLock *l = *pp;
        if (!match(l, a, b)) { pp = &l->next; continue; }
        *pp = l->next;
        l->next = gone;
        gone = l;
    }
    if (gone) wq_wake_all(&g_lock_wq);
    irq_restore(fl);
    free_records(NULL, gone);
}

static bool posix_of(const FileLock *l, const void *p, const void *vn) { return l->kind == FL_POSIX && l->owner == p && l->vn == vn; }
static bool of_file(const FileLock *l, const void *f, const void *unused) { (void)unused; return l->kind != FL_POSIX && l->owner == f; }

void filelock_closed(const void *p, VNode *vn) { if (vn) drop_where(posix_of, p, vn); }
void filelock_released(const void *file) { drop_where(of_file, file, NULL); }

/* ------------------------------------------------------------------ the system calls */

long filelock_fcntl(Process *p, int fd, int cmd, bool ofd, u64 uarg) {
    File *f = fd_get_ref(p, fd);
    if (!f) return -EBADF;
    struct gflock l;
    long rc = 0;
    if (copy_from_user(&l, (const void *)uarg, sizeof l)) { rc = -EFAULT; goto out; }
    int type = l.l_type == F_RDLCK ? FL_READ : l.l_type == F_WRLCK ? FL_WRITE : l.l_type == F_UNLCK ? FL_UNLOCK : -1;
    if (type < 0 || l.l_whence < SEEK_SET || l.l_whence > SEEK_END || (ofd && l.l_pid != 0)) { rc = -EINVAL; goto out; }
    if (!f->vn) { rc = -EINVAL; goto out; }
    s64 base = l.l_whence == SEEK_SET ? 0 : l.l_whence == SEEK_CUR ? (s64)f->off : (s64)f->vn->size;
    s64 s = base + l.l_start;
    u64 start, end;
    if (s < 0 || (l.l_start > 0 && s < base)) { rc = l.l_start > 0 ? -EOVERFLOW : -EINVAL; goto out; }
    if (l.l_len > 0) {                                                  /* l_len bytes from l_start */
        if (s + (l.l_len - 1) < s) { rc = -EOVERFLOW; goto out; }
        start = (u64)s;
        end = (u64)(s + l.l_len - 1);
    } else if (l.l_len == 0) {                                          /* from l_start to the end of the file, however it grows */
        start = (u64)s;
        end = FL_EOF;
    } else {                                                            /* -l_len bytes before l_start (POSIX.1-2001) */
        if (s + l.l_len < 0) { rc = -EINVAL; goto out; }
        start = (u64)(s + l.l_len);
        end = (u64)(s - 1);
    }
    int kind = ofd ? FL_OFD : FL_POSIX;
    const void *owner = ofd ? (const void *)f : (const void *)p;
    if (cmd == F_GETLK) {
        FileLock c;
        if (type == FL_UNLOCK) { rc = -EINVAL; goto out; }
        if (filelock_test(f->vn, kind, owner, type, start, end, &c)) {
            l.l_type = c.type == FL_WRITE ? F_WRLCK : F_RDLCK;
            l.l_whence = SEEK_SET;
            l.l_start = (s64)c.start;
            l.l_len = c.end == FL_EOF ? 0 : (s64)(c.end - c.start + 1);
            l.l_pid = c.kind == FL_POSIX ? c.pid : -1;                  /* an open file's lock belongs to no process */
        } else {
            l.l_type = F_UNLCK;
        }
        rc = copy_to_user((void *)uarg, &l, sizeof l) ? -EFAULT : 0;
        goto out;
    }
    int acc = f->flags & O_ACCMODE;
    if ((type == FL_READ && acc == O_WRONLY) || (type == FL_WRITE && acc == O_RDONLY)) { rc = -EBADF; goto out; }      /* fcntl(2): the descriptor must allow it */
    rc = filelock_set(f->vn, kind, owner, p->pid, type, start, end, cmd == F_SETLKW);
out:
    file_put(f);
    return rc;
}

long filelock_flock(Process *p, int fd, int op) {
    File *f = fd_get_ref(p, fd);
    if (!f) return -EBADF;
    int what = op & ~LOCK_NB;
    int type = what == LOCK_SH ? FL_READ : what == LOCK_EX ? FL_WRITE : what == LOCK_UN ? FL_UNLOCK : -1;
    long rc = type < 0 || !f->vn ? -EINVAL : filelock_set(f->vn, FL_FLOCK, f, p->pid, type, 0, FL_EOF, !(op & LOCK_NB));
    file_put(f);
    return rc;                                                          /* -EAGAIN is EWOULDBLOCK */
}

/* ------------------------------------------------------------------ /proc/locks */

size_t filelock_describe(char *buf, size_t cap) {
    size_t n = 0;
    int i = 0;
    u64 fl = irq_save();
    for (FileLock *l = g_locks; l && n + 120 < cap; l = l->next) {
        char end[24];
        if (l->end == FL_EOF) strlcpy(end, "EOF", sizeof end);
        else snprintf(end, sizeof end, "%lu", (unsigned long)l->end);
        n += (size_t)snprintf(buf + n, cap - n, "%d: %-6s ADVISORY  %-5s %d 00:%02x:%lu %lu %s\n", ++i,
                              l->kind == FL_POSIX ? "POSIX" : l->kind == FL_OFD ? "OFDLCK" : "FLOCK", l->type == FL_WRITE ? "WRITE" : "READ",
                              l->kind == FL_POSIX ? l->pid : l->kind == FL_OFD ? -1 : l->pid, l->vn->mount ? (unsigned)l->vn->mount->id : 0u,
                              (unsigned long)l->vn->ino, (unsigned long)l->start, end);
    }
    irq_restore(fl);
    return n;
}

int procfs_register(const char *name, size_t (*gen)(char *buf, size_t cap));

/* The native flock(fd, op) (SYS_flock); the native fcntl's lock commands are in sys_fcntl (kernel/sys/syscalls.c), the Linux personality's in kernel/linux/fsops.c. */
static long sys_flock(TrapFrame *tf) { return filelock_flock(current->proc, (int)tf->rdi, (int)tf->rsi); }

static void filelock_init(void) {
    procfs_register("locks", filelock_describe);
    syscall_register(SYS_flock, sys_flock);
}
INITCALL(filelock_init);
