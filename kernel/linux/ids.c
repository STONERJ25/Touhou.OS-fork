/*
 * The credential calls of the Linux personality (docs/COMPAT.md), written from the manual pages setuid(2), setgid(2), setreuid(2), setresuid(2), setfsuid(2),
 * capget(2), credentials(7) and capabilities(7): setuid, setgid, setreuid, setregid, setresuid, getresuid, setresgid, getresgid, setfsuid, setfsgid, capget and
 * capset, setgroups and getgroups (setgroups(2), since 2026-12-15). getuid, geteuid, getgid and getegid are the native calls.
 *
 * A process has a real, an effective and a saved set-user-ID (Process.ruid, Cred.uid, Cred.suid), and the same three group ids. execve sets the saved ids to the
 * effective ones after the set-id step (kernel/sys/exec.c), so a set-user-ID-root program run by a resident starts with real 1000, effective 0, saved 0, and may
 * step down to 1000 and back up to 0 (seteuid), as sudo does. "Privileged" is what capabilities(7) calls CAP_SETUID and CAP_SETGID: this kernel has no capability
 * sets, and a process has every capability exactly when its effective user id is 0.
 *
 * The file system ids of Linux are the effective ones here (Linux keeps them equal unless setfsuid parts them): setfsuid and setfsgid report them and accept no
 * other value, which is how Linux answers a change it refuses; a program that checks (setfsuid(-1) gives the id now in force) sees that nothing changed.
 *
 * A change of the effective user or group id makes the process undumpable (prctl(2), PR_SET_DUMPABLE: suid_dumpable is 0): its /proc/<pid> becomes root's.
 *
 * A Linux thread has credentials of its own, and the C library keeps them equal by sending its internal signal 33 to every thread, each of which makes the system
 * call itself (the set-id broadcast of glibc: tests/linux/src/glibc_setxid.c). Here the credentials belong to the process, so the calls act once and the
 * broadcast finds nothing left to do.
 */
#include "linux.h"
#include "kernel.h"
#include "cpu.h"
#include "numbers.h"
#include "calls.h"

#define KEEP ((u32)-1)                                  /* "leave this id alone" */

static inline Process *me(void) { return current->proc; }

static bool privileged(const Process *p) { return p->cred.uid == 0; }

static bool one_of(u32 id, u32 a, u32 b, u32 c) { return id == a || id == b || id == c; }

/* The ids change: the effective ones may have moved, which makes the process undumpable (prctl(2)). */
static void changed(Process *p, u32 old_euid, u32 old_egid) {
    if (p->cred.uid != old_euid || p->cred.gid != old_egid) p->cred.undumpable = true;
}

/* setresuid(r, e, s): root sets anything; anybody else sets each id to one of its current real, effective or saved user ids (setresuid(2)). */
static long set_res_uids(u32 r, u32 e, u32 s) {
    Process *p = me();
    u32 eu = p->cred.uid, eg = p->cred.gid;
    if (!privileged(p)) {
        u32 want[3] = { r, e, s };
        for (int i = 0; i < 3; i++)
            if (want[i] != KEEP && !one_of(want[i], p->ruid, p->cred.uid, p->cred.suid)) return -EPERM;
    }
    if (r != KEEP) p->ruid = r;
    if (e != KEEP) p->cred.uid = e;
    if (s != KEEP) p->cred.suid = s;
    changed(p, eu, eg);
    return 0;
}

static long set_res_gids(u32 r, u32 e, u32 s) {
    Process *p = me();
    u32 eu = p->cred.uid, eg = p->cred.gid;
    if (!privileged(p)) {                               /* the right to change group ids is the right of root (CAP_SETGID), not a matter of the group id itself */
        u32 want[3] = { r, e, s };
        for (int i = 0; i < 3; i++)
            if (want[i] != KEEP && !one_of(want[i], p->rgid, p->cred.gid, p->cred.sgid)) return -EPERM;
    }
    if (r != KEEP) p->rgid = r;
    if (e != KEEP) p->cred.gid = e;
    if (s != KEEP) p->cred.sgid = s;
    changed(p, eu, eg);
    return 0;
}

/* setreuid(r, e) (setreuid(2)): an unprivileged process sets the real id to its real or effective id, and the effective id to its real, effective or saved
 * id. The saved id follows the new effective id when the real id is set, or when the effective id is set to something other than the previous real id. */
static long set_re_uids(u32 r, u32 e) {
    Process *p = me();
    u32 eu = p->cred.uid, eg = p->cred.gid, old_r = p->ruid;
    if (!privileged(p)) {
        if (r != KEEP && r != p->ruid && r != p->cred.uid) return -EPERM;
        if (e != KEEP && !one_of(e, p->ruid, p->cred.uid, p->cred.suid)) return -EPERM;
    }
    if (r != KEEP) p->ruid = r;
    if (e != KEEP) p->cred.uid = e;
    if (r != KEEP || (e != KEEP && e != old_r)) p->cred.suid = p->cred.uid;
    changed(p, eu, eg);
    return 0;
}

static long set_re_gids(u32 r, u32 e) {
    Process *p = me();
    u32 eu = p->cred.uid, eg = p->cred.gid, old_r = p->rgid;
    if (!privileged(p)) {
        if (r != KEEP && r != p->rgid && r != p->cred.gid) return -EPERM;
        if (e != KEEP && !one_of(e, p->rgid, p->cred.gid, p->cred.sgid)) return -EPERM;
    }
    if (r != KEEP) p->rgid = r;
    if (e != KEEP) p->cred.gid = e;
    if (r != KEEP || (e != KEEP && e != old_r)) p->cred.sgid = p->cred.gid;
    changed(p, eu, eg);
    return 0;
}

long lnx_setresuid(TrapFrame *tf) { return set_res_uids((u32)A0(tf), (u32)A1(tf), (u32)A2(tf)); }
long lnx_setreuid(TrapFrame *tf) { return set_re_uids((u32)A0(tf), (u32)A1(tf)); }
long lnx_setresgid(TrapFrame *tf) { return set_res_gids((u32)A0(tf), (u32)A1(tf), (u32)A2(tf)); }
long lnx_setregid(TrapFrame *tf) { return set_re_gids((u32)A0(tf), (u32)A1(tf)); }

/* setuid(u) (setuid(2)): a privileged process sets all three ids (so a root daemon that becomes a user cannot come back); anybody else sets the effective id to
 * its real or saved id. -1 is not an id (EINVAL). setgid(g) the same with the group ids. */
long lnx_setuid(TrapFrame *tf) {
    Process *p = me();
    u32 u = (u32)A0(tf), eu = p->cred.uid, eg = p->cred.gid;
    if (u == KEEP) return -EINVAL;
    if (privileged(p)) p->ruid = p->cred.uid = p->cred.suid = u;
    else if (u == p->ruid || u == p->cred.suid) p->cred.uid = u;
    else return -EPERM;
    changed(p, eu, eg);
    return 0;
}

long lnx_setgid(TrapFrame *tf) {
    Process *p = me();
    u32 g = (u32)A0(tf), eu = p->cred.uid, eg = p->cred.gid;
    if (g == KEEP) return -EINVAL;
    if (privileged(p)) p->rgid = p->cred.gid = p->cred.sgid = g;
    else if (g == p->rgid || g == p->cred.sgid) p->cred.gid = g;
    else return -EPERM;
    changed(p, eu, eg);
    return 0;
}

/* getresuid(&r, &e, &s) and getresgid. */
static long get_ids(TrapFrame *tf, u32 real, u32 effective, u32 saved) {
    u32 v[3] = { real, effective, saved };
    for (int i = 0; i < 3; i++)
        if (copy_to_user((void *)(i == 0 ? A0(tf) : i == 1 ? A1(tf) : A2(tf)), &v[i], sizeof v[i])) return -EFAULT;
    return 0;
}

long lnx_getresuid(TrapFrame *tf) { return get_ids(tf, me()->ruid, me()->cred.uid, me()->cred.suid); }
long lnx_getresgid(TrapFrame *tf) { return get_ids(tf, me()->rgid, me()->cred.gid, me()->cred.sgid); }

/* setfsuid(u) and setfsgid(g): the previous file system id (the effective one), and no change unless U is that id already (see the top of the file). */
long lnx_setfsuid(TrapFrame *tf) { (void)tf; return me()->cred.uid; }
long lnx_setfsgid(TrapFrame *tf) { (void)tf; return me()->cred.gid; }

/* ---- setgroups and getgroups (setgroups(2), getgroups(2)) ----
 * Up to NGROUPS_MAX (65536, Linux's) supplementary groups, set by a privileged process (CAP_SETGID: an effective uid of 0) and handed back in ascending order with
 * duplicates kept, as Linux sorts the list it is given. Until 2026-12-15 these were the native calls, which take 16 at most (EINVAL beyond): a process in more
 * groups than that (a user of many projects, or what initgroups(3) finds in a large /etc/group) could not be made. The list itself is kernel/sys/creds.c's: 16
 * in the process, a longer one shared on the heap (vfs.h, "Supplementary groups"). tests/linux/src/groups_probe.c against a real Linux. */
long lnx_setgroups(TrapFrame *tf) {
    long size = (long)(int)A0(tf);
    if (!privileged(me())) return -EPERM;
    if (size < 0 || size > NGROUPS_MAX) return -EINVAL;
    u32 *g = size ? kmalloc((size_t)size * sizeof(u32)) : NULL;
    if (size && !g) return -ENOMEM;
    if (size && copy_from_user(g, (const void *)A1(tf), (size_t)size * sizeof(u32))) { kfree(g); return -EFAULT; }
    int rc = cred_set_groups(&me()->cred, g, (u32)size, true);
    kfree(g);
    return rc;
}

long lnx_getgroups(TrapFrame *tf) {
    long size = (long)(int)A0(tf);
    if (size < 0) return -EINVAL;
    u32 *g;
    long n = cred_groups_copy(&me()->cred, &g), rc = n;
    if (n > 0 && size && size < n) rc = -EINVAL;
    else if (n > 0 && size && copy_to_user((void *)A1(tf), g, (size_t)n * sizeof(u32))) rc = -EFAULT;
    kfree(g);
    return rc;
}

/* ---- capget and capset (capget(2), capabilities(7)) ----
 * What is honest for a kernel without capability sets: a process has every capability while its effective user id is 0, and none otherwise, so that is what
 * capget reports, with the rules of capabilities(7) for user id changes applied to the sets a root process starts with: effective = all while the effective id
 * is 0; permitted = all while one of the real, effective or saved ids is 0 (a set-user-ID-root program that stepped down to its user may step back up);
 * inheritable and ambient = none. capset accepts the sets the process already has and nothing else (EPERM): a set it would drop to cannot be held here, and a
 * program told that it dropped a capability it still has would be worse off than one told no. */
#define LNX_CAP_V1 0x19980330u                          /* one 32-bit word per set */
#define LNX_CAP_V2 0x20071026u                          /* two words (deprecated; the same layout as version 3) */
#define LNX_CAP_V3 0x20080522u
#define LNX_CAP_LAST 40                                 /* CAP_CHECKPOINT_RESTORE: the last capability of the Linux this personality follows */

struct lnx_cap_header { u32 version; int pid; };
struct lnx_cap_data { u32 effective, permitted, inheritable; };

/* Reads the header: the number of data words (1 or 2), or -EINVAL after writing the version this kernel prefers back, as capget(2) describes. */
static long cap_header(u64 uhdr, struct lnx_cap_header *h) {
    if (copy_from_user(h, (const void *)uhdr, sizeof *h)) return -EFAULT;
    if (h->version == LNX_CAP_V1) return 1;
    if (h->version == LNX_CAP_V2 || h->version == LNX_CAP_V3) return 2;
    u32 v = LNX_CAP_V3;
    if (copy_to_user((void *)uhdr, &v, sizeof v)) return -EFAULT;
    return -EINVAL;
}

static void cap_sets(const Process *p, struct lnx_cap_data d[2]) {
    bool eff = p->cred.uid == 0, perm = p->ruid == 0 || p->cred.uid == 0 || p->cred.suid == 0;
    const u32 all[2] = { 0xFFFFFFFFu, (u32)((1ull << (LNX_CAP_LAST - 31)) - 1) };
    for (int i = 0; i < 2; i++) {
        d[i].effective = eff ? all[i] : 0;
        d[i].permitted = perm ? all[i] : 0;
        d[i].inheritable = 0;
    }
}

long lnx_capget(TrapFrame *tf) {
    struct lnx_cap_header h;
    long words = cap_header(A0(tf), &h);
    if (!A1(tf)) return words == -EFAULT ? words : 0;   /* a probe of the version: answered by the header (the preferred version written back), no error */
    if (words < 0) return words;
    if (h.pid < 0) return -EINVAL;
    u64 fl = irq_save();
    Process *p = h.pid == 0 ? me() : process_by_pid(h.pid);
    struct lnx_cap_data d[2];
    if (p) cap_sets(p, d);
    irq_restore(fl);
    if (!p) return -ESRCH;
    return copy_to_user((void *)A1(tf), d, (size_t)words * sizeof d[0]) ? -EFAULT : 0;
}

long lnx_capset(TrapFrame *tf) {
    struct lnx_cap_header h;
    long words = cap_header(A0(tf), &h);
    if (words < 0) return words;
    if (h.pid != 0 && h.pid != me()->pid) return -EPERM;     /* only one's own sets */
    struct lnx_cap_data want[2] = { { 0, 0, 0 }, { 0, 0, 0 } }, have[2];
    if (copy_from_user(want, (const void *)A1(tf), (size_t)words * sizeof want[0])) return -EFAULT;
    cap_sets(me(), have);
    for (int i = 0; i < words; i++)
        if (want[i].effective != have[i].effective || want[i].permitted != have[i].permitted || want[i].inheritable != have[i].inheritable) return -EPERM;
    return 0;
}

/* ---- who may look into another process (proc(5): maps, smaps, environ, the descriptors; ptrace(2), "Ptrace access mode checking") ----
 * The process itself, root, or a caller whose effective ids equal the target's real, effective and saved user ids and the same three group ids, and only while
 * the target is dumpable. */
bool may_inspect(const Process *caller, const Process *p) {
    if (caller == p || caller->cred.uid == 0) return true;
    if (p->cred.undumpable) return false;
    u32 u = caller->cred.uid, g = caller->cred.gid;
    return u == p->ruid && u == p->cred.uid && u == p->cred.suid && g == p->rgid && g == p->cred.gid && g == p->cred.sgid;
}
