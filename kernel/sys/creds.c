/* Supplementary groups: getgroups / setgroups, and the list itself (vfs.h, "Supplementary groups").
 *
 * Up to NGROUPS_INLINE groups live in the Cred, in the order they were given. A longer list (only the Linux personality's setgroups makes one: kernel/linux/ids.c,
 * up to Linux's NGROUPS_MAX of 65536) is a GroupList on the heap, sorted (as Linux keeps the list: getgroups gives it back ascending, tests/linux/src/groups_probe.c)
 * so that a permission check finds a group by binary search, shared by fork (a reference) and never changed once made: setgroups makes a new one and swaps it in
 * under irq_save, and every reader takes the pointer under irq_save too, so a list is never freed while a thread of the process (on another CPU, under SMP) is
 * reading it. A process grows by one pointer. */
#include "process.h"
#include "kernel.h"
#include "initcall.h"
#include "mm.h"
#include "cpu.h"

static void groups_put(GroupList *g) {
    if (!g) return;
    u64 f = irq_save();
    bool last = --g->refs == 0;
    irq_restore(f);
    if (last) kfree(g);
}

/* Heapsort, ascending: a list of 65536 groups is sorted in about a million steps, in place (the kernel has no sort of its own). */
static void sift(u32 *a, u32 root, u32 n) {
    for (;;) {
        u32 big = root, l = 2 * root + 1, r = l + 1;
        if (l < n && a[l] > a[big]) big = l;
        if (r < n && a[r] > a[big]) big = r;
        if (big == root) return;
        u32 t = a[root];
        a[root] = a[big];
        a[big] = t;
        root = big;
    }
}

static void sort_u32(u32 *a, u32 n) {
    if (n < 2) return;
    for (u32 i = n / 2; i-- > 0;) sift(a, i, n);
    for (u32 end = n - 1; end > 0; end--) {
        u32 t = a[0];
        a[0] = a[end];
        a[end] = t;
        sift(a, 0, end);
    }
}

bool cred_in_group_list(const Cred *c, u32 gid) {
    bool found = false;
    u64 f = irq_save();
    const GroupList *g = c->more;
    if (g) {
        u32 lo = 0, hi = g->n;
        while (lo < hi && !found) {
            u32 mid = lo + (hi - lo) / 2;
            if (g->gid[mid] == gid) found = true;
            else if (g->gid[mid] < gid) lo = mid + 1;
            else hi = mid;
        }
    } else {
        for (u32 i = 0; i < c->ngroups && i < NGROUPS_INLINE && !found; i++) found = c->groups[i] == gid;
    }
    irq_restore(f);
    return found;
}

long cred_groups_copy(const Cred *c, u32 **out) {
    *out = NULL;
    for (;;) {
        u64 f = irq_save();
        u32 n = c->ngroups;
        irq_restore(f);
        if (!n) return 0;
        u32 *buf = kmalloc(n * sizeof(u32));
        if (!buf) return -ENOMEM;
        f = irq_save();
        bool same = c->ngroups == n;                                    /* (a setgroups on another thread may have changed the length meanwhile) */
        if (same) memcpy(buf, c->more ? c->more->gid : c->groups, n * sizeof(u32));
        irq_restore(f);
        if (same) { *out = buf; return (long)n; }
        kfree(buf);
    }
}

int cred_set_groups(Cred *c, const u32 *gids, u32 n, bool sort) {
    GroupList *g = NULL;
    u32 inline_copy[NGROUPS_INLINE];
    if (n > NGROUPS_INLINE) {
        if (!(g = kmalloc(sizeof *g + n * sizeof(u32)))) return -ENOMEM;
        g->refs = 1;
        g->n = n;
        memcpy(g->gid, gids, n * sizeof(u32));
        sort_u32(g->gid, n);                                            /* (a long list is always sorted: cred_in_group_list searches it) */
    } else {
        memcpy(inline_copy, gids, n * sizeof(u32));
        if (sort) sort_u32(inline_copy, n);
    }
    u64 f = irq_save();
    GroupList *old = c->more;
    if (!g) memcpy(c->groups, inline_copy, n * sizeof(u32));
    c->more = g;
    c->ngroups = n;
    irq_restore(f);
    groups_put(old);
    return 0;
}

void cred_fork_groups(Cred *child, const Cred *parent) {
    u64 f = irq_save();
    *child = *parent;
    if (child->more) child->more->refs++;
    irq_restore(f);
}

void cred_drop_groups(Cred *c) {
    u64 f = irq_save();
    GroupList *g = c->more;
    c->more = NULL;
    c->ngroups = 0;
    irq_restore(f);
    groups_put(g);
}

/* The native calls: the list as it was given (up to NGROUPS_INLINE: TouhouOS's own programs never asked for more); getgroups also reads a longer list that a
 * Linux program set before it started a native one. */
static long sys_getgroups(TrapFrame *tf) {
    Cred *c = &current->proc->cred;
    long want = (long)A0(tf);
    u32 *g;
    long n = cred_groups_copy(c, &g), rc = n;
    if (n > 0 && want != 0 && want < n) rc = -EINVAL;
    else if (n > 0 && want != 0 && copy_to_user((void *)A1(tf), g, (size_t)n * sizeof(u32))) rc = -EFAULT;
    kfree(g);
    return rc;
}

static long sys_setgroups(TrapFrame *tf) {
    Cred *c = &current->proc->cred;
    if (c->uid != 0) return -EPERM;
    u64 n = A0(tf);
    if (n > NGROUPS_INLINE) return -EINVAL;
    u32 tmp[NGROUPS_INLINE];
    if (n && copy_from_user(tmp, (const void *)A1(tf), n * sizeof(u32))) return -EFAULT;
    return cred_set_groups(c, tmp, (u32)n, false);
}

static long sys_geteuid(TrapFrame *tf) { (void)tf; return current->proc->cred.uid; }
static long sys_getegid(TrapFrame *tf) { (void)tf; return current->proc->cred.gid; }

static void creds_init(void) {
    syscall_register(SYS_geteuid, sys_geteuid);
    syscall_register(SYS_getegid, sys_getegid);
    syscall_register(SYS_getgroups, sys_getgroups);
    syscall_register(SYS_setgroups, sys_setgroups);
}
INITCALL(creds_init);
