/*
 * The file-system and process calls that coreutils, a shell and the dynamic linker make beyond the first levels' set (docs/COMPAT.md, L2): statfs, fchdir, fchmod and
 * fchown and their *at forms, utimensat, linkat, the extended-attribute calls (answered "not supported"), advice and flushing hints, a few process queries and the fcntl commands
 * a shell uses. Written from the manual pages (section 2); the behaviour was checked against a real Linux through the differential tests of tests/case_linux_dyn.py.
 */
#include "linux.h"
#include "kernel.h"
#include "cpu.h"
#include "calls.h"
#include "numbers.h"
#include "netabi.h"
#include "ext4.h"
#include "filelock.h"

static inline Process *me(void) { return current->proc; }

/* ------------------------------------------------------------------ statfs */

/* struct statfs of x86-64 Linux (statfs(2); 120 bytes). */
struct lnx_statfs {
    s64 f_type, f_bsize;
    u64 f_blocks, f_bfree, f_bavail, f_files, f_ffree;
    s32 f_fsid[2];
    s64 f_namelen, f_frsize, f_flags;
    s64 f_spare[4];
};
_Static_assert(sizeof(struct lnx_statfs) == 120 && __builtin_offsetof(struct lnx_statfs, f_fsid) == 56 && __builtin_offsetof(struct lnx_statfs, f_namelen) == 64,
               "struct statfs of x86-64 Linux");

#define LNX_ST_RDONLY 1

static long put_statfs(const struct gstatfs *g, u64 ubuf) {
    struct lnx_statfs l;
    memset(&l, 0, sizeof l);
    l.f_type = (s64)g->f_type;
    l.f_bsize = (s64)g->f_bsize;
    l.f_blocks = g->f_blocks;
    l.f_bfree = g->f_bfree;
    l.f_bavail = g->f_bavail;
    l.f_files = g->f_files;
    l.f_ffree = g->f_ffree;
    l.f_fsid[0] = (s32)g->f_fsid;
    l.f_namelen = (s64)g->f_namelen;
    l.f_frsize = (s64)g->f_bsize;
    l.f_flags = (g->f_flags & MNT_RDONLY) ? LNX_ST_RDONLY : 0;
    return copy_to_user((void *)ubuf, &l, sizeof l);
}

long lnx_statfs(TrapFrame *tf) {
    char *path = kmalloc(PATH_MAX);
    if (!path) return -ENOMEM;
    struct gstatfs g;
    int n = strncpy_from_user(path, (const char *)A0(tf), PATH_MAX);
    long rc = n < 0 ? n : (n == 0 ? -ENOENT : vfs_statfs(path, me()->cwd, &me()->cred, &g));
    kfree(path);
    return rc ? rc : put_statfs(&g, A1(tf));
}

long lnx_fstatfs(TrapFrame *tf) {
    File *f = fd_get_ref(me(), (int)A0(tf));
    if (!f) return -EBADF;
    struct gstatfs g;
    memset(&g, 0, sizeof g);
    g.f_bsize = PAGE_SIZE;
    g.f_namelen = GNAME_MAX;
    Mount *m = f->vn ? f->vn->mount : NULL;
    if (m) {
        g.f_fsid = m->id;
        g.f_flags = m->flags & MNT_RDONLY;
        if (m->type->statfs) m->type->statfs(m, &g);
    }
    file_put(f);
    return put_statfs(&g, A1(tf));
}

/* ------------------------------------------------------------------ working directory */

/* fchdir(fd): the directory the descriptor names becomes the working directory; its path (for getcwd) is the one the descriptor was opened by. */
long lnx_fchdir(TrapFrame *tf) {
    File *f = fd_get_ref(me(), (int)A0(tf));
    if (!f) return -EBADF;
    long rc = 0;
    if (!f->vn || !S_ISDIR(f->vn->mode)) rc = -ENOTDIR;
    else if (vfs_access(f->vn, &me()->cred, X_OK)) rc = -EACCES;
    else {
        vnode_get(f->vn);
        process_set_cwd(me(), f->vn, f->path ? f->path : me()->cwd_path);
    }
    file_put(f);
    return rc;
}

/* ------------------------------------------------------------------ modes, owners, times */

static long chmod_vnode(VNode *v, u32 mode) {
    const Cred *c = &me()->cred;
    if (c->uid != 0 && c->uid != v->uid) return -EPERM;
    u32 nm = (v->mode & S_IFMT) | (mode & 07777);
    int rc = v->ops->chmod ? v->ops->chmod(v, nm) : 0;              /* a filesystem may refuse (FAT cannot store most modes) */
    if (rc == 0) { v->mode = nm; v->ctime = time_now_sec(); }
    return rc;
}

static long chown_vnode(VNode *v, u32 uid, u32 gid) {
    if (!vfs_chown_allowed(&me()->cred, v, uid, gid)) return -EPERM;        /* the same rule as the native chown (kernel/fs/vfs.c) */
    u32 nu = uid != (u32)-1 ? uid : v->uid, ng = gid != (u32)-1 ? gid : v->gid;
    int rc = v->ops->chown ? v->ops->chown(v, nu, ng) : 0;
    if (rc == 0) { v->uid = nu; v->gid = ng; v->ctime = time_now_sec(); }
    return rc;
}

/* The file a descriptor names (fchmod, fchown, futimens): -EBADF when it is not open or has no vnode (a pipe). */
static long with_fd_vnode(int fd, long (*fn)(VNode *v, void *arg), void *arg) {
    File *f = fd_get_ref(me(), fd);
    if (!f) return -EBADF;
    long rc = f->vn ? fn(f->vn, arg) : -EINVAL;
    file_put(f);
    return rc;
}

/* The file (dirfd, path) names, followed through a final symlink unless nofollow; fn runs on it. */
static long with_path_vnode(int dirfd, u64 upath, bool nofollow, long (*fn)(VNode *v, void *arg), void *arg) {
    char *path;
    VNode *base, *v;
    File *hold;
    long rc = at_path(dirfd, upath, &path, &base, &hold);
    if (rc) return rc;
    rc = vfs_lookup(path, base, &me()->cred, nofollow ? LOOKUP_NOFOLLOW : 0, &v);
    if (rc == 0) {
        rc = fn(v, arg);
        vnode_put(v);
    }
    at_done(path, hold);
    return rc;
}

static long do_chmod(VNode *v, void *arg) { return chmod_vnode(v, *(u32 *)arg); }
static long do_chmod_not_a_link(VNode *v, void *arg) { return S_ISLNK(v->mode) ? -EOPNOTSUPP : chmod_vnode(v, *(u32 *)arg); }   /* a link has no mode of its own */
static long do_chown(VNode *v, void *arg) { u32 *ids = arg; return chown_vnode(v, ids[0], ids[1]); }

long lnx_fchmod(TrapFrame *tf) { u32 mode = (u32)A1(tf); return with_fd_vnode((int)A0(tf), do_chmod, &mode); }
long lnx_fchmodat(TrapFrame *tf) { u32 mode = (u32)A2(tf); return with_path_vnode((int)A0(tf), A1(tf), false, do_chmod, &mode); }
/* fchmodat2(dirfd, path, mode, flags) (L3: the C library's fchmodat asks it for AT_SYMLINK_NOFOLLOW, and Python's os.chmod(follow_symlinks=False) went through it): fchmodat with the
 * flags that fchmodat lacks. Changing the mode of a link itself is EOPNOTSUPP. */
long lnx_fchmodat2(TrapFrame *tf) {
    int flags = (int)A3(tf);
    u32 mode = (u32)A2(tf);
    if (flags & ~(LNX_AT_SYMLINK_NOFOLLOW | LNX_AT_EMPTY_PATH)) return -EINVAL;
    if ((flags & LNX_AT_EMPTY_PATH) && A1(tf)) {
        char c;
        if (copy_from_user(&c, (void *)A1(tf), 1)) return -EFAULT;
        if (!c) return with_fd_vnode((int)A0(tf), do_chmod, &mode);
    }
    bool nofollow = (flags & LNX_AT_SYMLINK_NOFOLLOW) != 0;
    return with_path_vnode((int)A0(tf), A1(tf), nofollow, nofollow ? do_chmod_not_a_link : do_chmod, &mode);
}

/* close_range(first, last, flags) (L3: Python's subprocess closes every descriptor above the ones it passes with it in the child; without this call it lists /proc/self/fd): closes
 * the descriptors from first to last, or with CLOSE_RANGE_CLOEXEC only sets their close-on-exec flag. CLOSE_RANGE_UNSHARE has nothing to do here: a process owns its table. */
#define LNX_CLOSE_RANGE_UNSHARE 2u
#define LNX_CLOSE_RANGE_CLOEXEC 4u

long lnx_close_range(TrapFrame *tf) {
    u64 first = A0(tf), last = A1(tf);
    u32 flags = (u32)A2(tf);
    if (flags & ~(LNX_CLOSE_RANGE_UNSHARE | LNX_CLOSE_RANGE_CLOEXEC)) return -EINVAL;
    if (first > last) return -EINVAL;
    if (last >= (u64)fd_slots(me())) last = (u64)fd_slots(me()) - 1;           /* nothing is open beyond the table */
    for (u64 fd = first; fd <= last && fd < (u64)fd_slots(me()); fd++) {
        if (!fd_get(me(), (int)fd)) continue;
        if (flags & LNX_CLOSE_RANGE_CLOEXEC) fd_setflags(me(), (int)fd, FD_CLOEXEC, 0);
        else fd_close(me(), (int)fd);
    }
    return 0;
}

long lnx_fchown(TrapFrame *tf) { u32 ids[2] = { (u32)A1(tf), (u32)A2(tf) }; return with_fd_vnode((int)A0(tf), do_chown, ids); }
long lnx_lchown(TrapFrame *tf) {
    u32 ids[2] = { (u32)A1(tf), (u32)A2(tf) };
    return with_path_vnode(AT_FDCWD, A0(tf), true, do_chown, ids);
}
long lnx_fchownat(TrapFrame *tf) {
    u32 ids[2] = { (u32)A2(tf), (u32)A3(tf) };
    int flags = (int)A4(tf);
    if (flags & ~(LNX_AT_SYMLINK_NOFOLLOW | LNX_AT_EMPTY_PATH)) return -EINVAL;
    if ((flags & LNX_AT_EMPTY_PATH) && A1(tf)) {                    /* fchownat(fd, "", ..., AT_EMPTY_PATH) is fchown(fd) */
        char c;
        if (copy_from_user(&c, (void *)A1(tf), 1)) return -EFAULT;
        if (!c) return with_fd_vnode((int)A0(tf), do_chown, ids);
    }
    return with_path_vnode((int)A0(tf), A1(tf), (flags & LNX_AT_SYMLINK_NOFOLLOW) != 0, do_chown, ids);
}

typedef struct { struct gtimespec ts[2]; bool have; } TimesArg;

#define LNX_UTIME_NOW  0x3fffffff
#define LNX_UTIME_OMIT 0x3ffffffe

/* The access and modification times: the caller must own the file (or be root); "now" for both only needs write permission, as in POSIX. */
static long do_times(VNode *v, void *arg) {
    const TimesArg *t = arg;
    u64 now = time_now_sec();
    const Cred *c = &me()->cred;
    bool want_now = !t->have || (t->ts[0].tv_nsec == LNX_UTIME_NOW && t->ts[1].tv_nsec == LNX_UTIME_NOW);
    long rc = 0;
    if (c->uid != 0 && c->uid != v->uid) rc = want_now ? vfs_access(v, c, W_OK) : -EPERM;
    if (rc) return rc;
    u64 old_atime = v->atime, old_mtime = v->mtime, old_ctime = v->ctime;
    if (!t->have) {
        v->atime = v->mtime = now;
    } else {
        for (int i = 0; i < 2; i++) {
            u64 *dst = i == 0 ? &v->atime : &v->mtime;
            if (t->ts[i].tv_nsec == LNX_UTIME_OMIT) continue;
            *dst = t->ts[i].tv_nsec == LNX_UTIME_NOW ? now : (t->ts[i].tv_sec < 0 ? 0 : (u64)t->ts[i].tv_sec);
        }
    }
    v->ctime = now;
    if (v->ops->settimes) {
        rc = v->ops->settimes(v, v->atime, v->mtime);
        if (rc) { v->atime = old_atime; v->mtime = old_mtime; v->ctime = old_ctime; }      /* it did not stick (a read-only volume) */
    }
    return rc;
}

/* utimensat(dirfd, path, times[2], flags); a null path means the descriptor itself (futimens). */
long lnx_utimensat(TrapFrame *tf) {
    int flags = (int)A3(tf);
    if (flags & ~LNX_AT_SYMLINK_NOFOLLOW) return -EINVAL;
    TimesArg t;
    memset(&t, 0, sizeof t);
    t.have = A2(tf) != 0;
    if (t.have) {
        if (copy_from_user(t.ts, (void *)A2(tf), sizeof t.ts)) return -EFAULT;
        for (int i = 0; i < 2; i++)
            if (t.ts[i].tv_nsec != LNX_UTIME_NOW && t.ts[i].tv_nsec != LNX_UTIME_OMIT && (t.ts[i].tv_nsec < 0 || t.ts[i].tv_nsec >= 1000000000)) return -EINVAL;
    }
    if (!A1(tf)) return with_fd_vnode((int)A0(tf), do_times, &t);
    return with_path_vnode((int)A0(tf), A1(tf), (flags & LNX_AT_SYMLINK_NOFOLLOW) != 0, do_times, &t);
}

/* linkat(olddirfd, old, newdirfd, new, flags): a hard link, each name taken from its own directory; with AT_SYMLINK_FOLLOW a final symbolic link of old is followed
 * and the file it leads to is linked (both were missing until 2026-12-08: two different directories answered ENOSYS and the flag was ignored). An empty old with
 * AT_EMPTY_PATH is ENOENT here (at_path): linking an open file by its descriptor is not done. */
long lnx_linkat(TrapFrame *tf) {
    int flags = (int)A4(tf);
    if (flags & ~(LNX_AT_SYMLINK_FOLLOW | LNX_AT_EMPTY_PATH)) return -EINVAL;
    char *a, *b;
    VNode *ba, *bb;
    File *ha, *hb;
    long rc = at_path((int)A0(tf), A1(tf), &a, &ba, &ha);
    if (rc) return rc;
    rc = at_path((int)A2(tf), A3(tf), &b, &bb, &hb);
    if (rc) { at_done(a, ha); return rc; }
    rc = vfs_link(ba, a, bb, b, &me()->cred, (flags & LNX_AT_SYMLINK_FOLLOW) != 0);
    at_done(a, ha);
    at_done(b, hb);
    return rc;
}

/* ------------------------------------------------------------------ /proc/PID/fd/N, /dev/fd/N, /dev/stdout */

/* Is abs one of the paths that name an open descriptor of a process: /proc/self/fd/N, /proc/PID/fd/N, /dev/fd/N, /dev/stdin, /dev/stdout, /dev/stderr? */
static bool fd_path(const char *abs, int *pid, int *fd) {
    const char *p = abs;
    *pid = 0;
    if (!strncmp(p, "/dev/", 5)) {
        p += 5;
        if (!strcmp(p, "stdin")) { *fd = 0; return true; }
        if (!strcmp(p, "stdout")) { *fd = 1; return true; }
        if (!strcmp(p, "stderr")) { *fd = 2; return true; }
        if (strncmp(p, "fd/", 3)) return false;
        p += 3;
    } else if (!strncmp(p, "/proc/", 6)) {
        p += 6;
        if (!strncmp(p, "self/fd/", 8)) p += 8;
        else if (!strncmp(p, "thread-self/fd/", 15)) p += 15;
        else if (*p >= '0' && *p <= '9') {
            int n = 0;
            while (*p >= '0' && *p <= '9' && n < 10000000) n = n * 10 + (*p++ - '0');
            if (strncmp(p, "/fd/", 4)) return false;
            *pid = n;
            p += 4;
        } else return false;
    } else return false;
    if (*p < '0' || *p > '9') return false;
    int n = 0;
    while (*p >= '0' && *p <= '9' && n < 1000000) n = n * 10 + (*p++ - '0');
    if (*p) return false;
    *fd = n;
    return true;
}

/* open() of such a path gives a new descriptor for the open file itself, whatever it is (a pipe, a terminal, a socket, a file whose name is gone). Reading the link and opening the
 * name does not do that: a pipe has no name. The new descriptor shares the file position with the old one (a real Linux makes a new open file for a regular file; for a pipe or a
 * terminal there is no difference). -ENOSYS means: not a path of that kind. */
long lnx_open_via_proc(const char *abs, int flags) {
    int pid, fd;
    if (!fd_path(abs, &pid, &fd)) return -ENOSYS;
    /* the lookup, the check and the fetch in one stretch under Giant: a target reaped in between would be freed memory, its descriptor table too (a Process
     * has no reference count; review-linux-abi, 2026-12-15, finding 16) */
    u64 fl = irq_save();
    Process *self = me(), *t = pid ? process_by_pid(pid) : self;
    if (!t || t->state == PROC_ZOMBIE) { irq_restore(fl); return -ENOENT; }
    if (t != self && self->cred.uid != 0 && t->cred.uid != self->cred.uid) { irq_restore(fl); return -EACCES; }      /* /proc/PID/fd is for the owner and root */
    File *f = fd >= 0 && fd < fd_slots(t) ? t->fds[fd] : NULL;
    if (f) file_get(f);
    irq_restore(fl);
    if (!f) return -ENOENT;
    long n = fd_install(self, f, 0, (flags & O_CLOEXEC) ? FD_CLOEXEC : 0);        /* the table takes over the reference */
    if (n < 0) file_put(f);
    return n;
}

/* ------------------------------------------------------------------ things that need no work, and things that are not supported */

/* The extended-attribute calls that would change something (setxattr, removexattr and their l and f forms): no file system here keeps attributes it could change, which is
 * what "not supported" says. ls, cp and mv ask and carry on. */
long lnx_noxattr(TrapFrame *tf) { (void)tf; return -ENOTSUP; }

/* ------------------------------------------------------------------ reading extended attributes (getxattr(2), listxattr(2), xattr(7)) */

/* The attributes of files on ext2/3/4 volumes are the volume's own (kernel/fs/ext4.c, docs/EXT4.md "Extended attributes"). Every other file system answers what its Linux
 * counterpart answers when it holds no attributes, as the oracle (WSL's Linux 6, 2026-11-30, tmpfs, procfs, sysfs, a pipe, ext4) showed: first the namespaces' own rules of
 * xattr(7) (user.* belongs to regular files and directories, else ENODATA, and needs read permission; trusted.* is root's, else ENODATA), then an unknown namespace is
 * EOPNOTSUPP; tmpfs, devtmpfs and ntfs3 keep attributes, so a name there is "no data" (ENODATA; a prefix alone EINVAL; ACLs ENODATA on tmpfs and devfs); vfat, procfs,
 * pipes and sockets keep none: EOPNOTSUPP. A listing is empty on all of them. */
#define LNX_XATTR_NAME_MAX 255
#define LNX_XATTR_SIZE_MAX 65536

static long xattr_elsewhere(VNode *v, const char *name) {
    bool user = !strncmp(name, "user.", 5), trusted = !strncmp(name, "trusted.", 8), security = !strncmp(name, "security.", 9), system = !strncmp(name, "system.", 7);
    if (user && !S_ISREG(v->mode) && !S_ISDIR(v->mode)) return -ENODATA;
    if (user && vfs_access(v, &me()->cred, R_OK)) return -EACCES;
    if (trusted && me()->cred.uid != 0) return -ENODATA;
    const char *t = v->mount && v->mount->type ? v->mount->type->name : "";
    bool tmp = !strcmp(t, "tmpfs") || !strcmp(t, "devfs"), keeps = tmp || !strcmp(t, "ntfs");
    if ((!user && !trusted && !security && !system) || !keeps) return -EOPNOTSUPP;
    if (system) return tmp && (!strcmp(name, "system.posix_acl_access") || !strcmp(name, "system.posix_acl_default")) ? -ENODATA : -EOPNOTSUPP;
    if ((user && !name[5]) || (trusted && !name[8]) || (security && !name[9])) return -EINVAL;
    return -ENODATA;
}

typedef struct { const char *name; u64 uval; size_t size; } XattrArg;

static long do_getxattr(VNode *v, void *arg) {
    XattrArg *a = arg;
    void *kbuf = a->size ? kmalloc(a->size) : NULL;
    if (a->size && !kbuf) return -ENOMEM;
    long rc = ext4_vn_getxattr(v, &me()->cred, a->name, kbuf, a->size);
    if (rc == -ENOSYS) rc = xattr_elsewhere(v, a->name);
    if (rc > 0 && a->size && copy_to_user((void *)a->uval, kbuf, (size_t)rc)) rc = -EFAULT;
    kfree(kbuf);
    return rc;
}

static long do_listxattr(VNode *v, void *arg) {
    XattrArg *a = arg;
    char *kbuf = a->size ? kmalloc(a->size) : NULL;
    if (a->size && !kbuf) return -ENOMEM;
    long rc = ext4_vn_listxattr(v, &me()->cred, kbuf, a->size);
    if (rc == -ENOSYS) rc = 0;
    if (rc > 0 && a->size && copy_to_user((void *)a->uval, kbuf, (size_t)rc)) rc = -EFAULT;
    kfree(kbuf);
    return rc;
}

/* The name argument: at most 255 bytes, not empty (ERANGE otherwise, as Linux says). */
static long xattr_name(u64 uname, char *name) {
    long n = strncpy_from_user(name, (const char *)uname, LNX_XATTR_NAME_MAX + 1);
    if (n == -ENAMETOOLONG) return -ERANGE;
    if (n < 0) return n;
    if (n == 0 || n > LNX_XATTR_NAME_MAX) return -ERANGE;
    name[n] = 0;
    return 0;
}

static long getxattr_at(int fd, u64 upath, bool nofollow, u64 uname, u64 uval, u64 size) {
    char *name = kmalloc(LNX_XATTR_NAME_MAX + 2);
    if (!name) return -ENOMEM;
    long rc = xattr_name(uname, name);
    XattrArg a = { name, uval, size > LNX_XATTR_SIZE_MAX ? LNX_XATTR_SIZE_MAX : (size_t)size };
    if (!rc) rc = fd >= 0 ? with_fd_vnode(fd, do_getxattr, &a) : with_path_vnode(AT_FDCWD, upath, nofollow, do_getxattr, &a);
    kfree(name);
    return rc;
}

static long listxattr_at(int fd, u64 upath, bool nofollow, u64 ulist, u64 size) {
    XattrArg a = { NULL, ulist, size > LNX_XATTR_SIZE_MAX ? LNX_XATTR_SIZE_MAX : (size_t)size };
    return fd >= 0 ? with_fd_vnode(fd, do_listxattr, &a) : with_path_vnode(AT_FDCWD, upath, nofollow, do_listxattr, &a);
}

long lnx_getxattr(TrapFrame *tf) { return getxattr_at(-1, A0(tf), false, A1(tf), A2(tf), A3(tf)); }
long lnx_lgetxattr(TrapFrame *tf) { return getxattr_at(-1, A0(tf), true, A1(tf), A2(tf), A3(tf)); }
long lnx_fgetxattr(TrapFrame *tf) { return (int)A0(tf) < 0 ? -EBADF : getxattr_at((int)A0(tf), 0, false, A1(tf), A2(tf), A3(tf)); }
long lnx_listxattr(TrapFrame *tf) { return listxattr_at(-1, A0(tf), false, A1(tf), A2(tf)); }
long lnx_llistxattr(TrapFrame *tf) { return listxattr_at(-1, A0(tf), true, A1(tf), A2(tf)); }
long lnx_flistxattr(TrapFrame *tf) { return (int)A0(tf) < 0 ? -EBADF : listxattr_at((int)A0(tf), 0, false, A1(tf), A2(tf)); }

/* posix_fadvise and msync are hints: the page cache and the write-back do not exist, so there is nothing to advise or flush. */
long lnx_hint(TrapFrame *tf) { (void)tf; return 0; }

/* fsync(fd) and fdatasync(fd) (fsync(2)): the filesystem of the file writes back what it holds for it (VNodeOps.sync: ext4 commits its journal when the file
 * changed in the running transaction; FAT writes the file's clusters and its directory entry); a filesystem without the operation keeps nothing back (tmpfs).
 * fdatasync asks VNodeOps.datasync when the filesystem has it (ext4: a file whose only change is its times needs no commit), else sync. EBADF for a descriptor
 * that is not open, EINVAL for one with no file behind it (a pipe or a socket), as Linux answers. */
static long fsync_common(TrapFrame *tf, bool datasync) {
    File *f = fd_get_ref(me(), (int)A0(tf));
    if (!f) return -EBADF;
    long rc = 0;
    if (!f->vn) rc = -EINVAL;
    else if (f->vn->ops && datasync && f->vn->ops->datasync) rc = f->vn->ops->datasync(f->vn);
    else if (f->vn->ops && f->vn->ops->sync) rc = f->vn->ops->sync(f->vn);
    file_put(f);
    return rc;
}

long lnx_fsync(TrapFrame *tf) { return fsync_common(tf, false); }
long lnx_fdatasync(TrapFrame *tf) { return fsync_common(tf, true); }

long lnx_getpgrp(TrapFrame *tf) { (void)tf; return me()->pgid; }

long lnx_getsid(TrapFrame *tf) {
    if (A0(tf) > 0x7fffffffUL) return -ESRCH;
    Process *t = A0(tf) ? process_by_pid((int)A0(tf)) : me();
    return t && t->state != PROC_ZOMBIE ? t->sid : -ESRCH;
}

/* flock(fd, op): the whole file for the open file (flock(2)), in the table the native flock uses too (kernel/fs/filelock.c). */
long lnx_flock(TrapFrame *tf) { return filelock_flock(me(), (int)A0(tf), (int)A1(tf)); }

/* sync_file_range(fd, offset, nbytes, flags): a hint about writing back part of a file, which dpkg gives for every file it unpacks before it calls fsync. The answers
 * are sync_file_range(2)'s, in Linux's order (tests/linux/src/apt_calls.c): a descriptor that is not open is EBADF before anything else; unknown flags, a negative
 * offset or length, or a range past the largest offset are EINVAL; a file that is not a regular file, a directory, a block device or a symbolic link (a pipe, a
 * socket, a character device) is ESPIPE. Then the call succeeds, as fsync does in this personality today: when fsync learns to wait for a volume (the ext4
 * journal's work), this hint should follow it. */
#define LNX_SYNC_FILE_RANGE_FLAGS 7u                /* WAIT_BEFORE 1, WRITE 2, WAIT_AFTER 4 */
long lnx_sync_file_range(TrapFrame *tf) {
    File *f = fd_get_ref(me(), (int)A0(tf));
    if (!f) return -EBADF;
    s64 off = (s64)A1(tf), n = (s64)A2(tf);
    u32 mode = f->vn ? f->vn->mode : 0;
    long rc = 0;
    if (((u32)A3(tf) & ~LNX_SYNC_FILE_RANGE_FLAGS) || off < 0 || n < 0 || (u64)off + (u64)n > 0x7fffffffffffffffull) rc = -EINVAL;     /* flags is an unsigned int */
    else if (!S_ISREG(mode) && !S_ISDIR(mode) && !S_ISBLK(mode) && !S_ISLNK(mode)) rc = -ESPIPE;
    file_put(f);
    return rc;
}

/* ------------------------------------------------------------------ fcntl */

#define LNX_F_GETLK  5                      /* the record locks: Linux's numbers and struct flock are the native ones (shared/abi.h), one table for both (kernel/fs/filelock.c) */
#define LNX_F_SETLK  6
#define LNX_F_SETLKW 7
#define LNX_F_OFD_GETLK  36                 /* open file description locks: owned by the open file, not the process */
#define LNX_F_OFD_SETLK  37
#define LNX_F_OFD_SETLKW 38
#define LNX_F_ADD_SEALS  1033               /* L3: memfd seals are accepted and not enforced; no seal is ever reported */
#define LNX_F_GET_SEALS  1034

/* fcntl(fd, cmd, arg): the native commands (duplicate, descriptor flags, status flags) and what a shell adds: a close-on-exec duplicate; and the advisory record locks of
 * fcntl(2), the process's and the open file's, in the table the native calls share (kernel/fs/filelock.c; until 2026-12-01 they always succeeded here, which dpkg's
 * locks of /var/lib/dpkg cannot live with once two programs meet there). */
long lnx_fcntl(TrapFrame *tf) {
    int fd = (int)A0(tf);
    switch ((int)A1(tf)) {
    case LNX_F_DUPFD_CLOEXEC: {
        File *f = fd_get_ref(me(), fd);
        if (!f) return -EBADF;
        if ((int)A2(tf) < 0 || (int)A2(tf) >= rlimit_nofile(me())) { file_put(f); return -EINVAL; }   /* fcntl(2): beyond RLIMIT_NOFILE */
        long n = fd_install(me(), f, (int)A2(tf), FD_CLOEXEC);     /* the descriptor table takes over the reference */
        if (n < 0) file_put(f);
        return n;
    }
    case LNX_F_GETLK: case LNX_F_SETLK: case LNX_F_SETLKW:
        return filelock_fcntl(me(), fd, (int)A1(tf), false, A2(tf));
    case LNX_F_OFD_GETLK: case LNX_F_OFD_SETLK: case LNX_F_OFD_SETLKW:
        return filelock_fcntl(me(), fd, (int)A1(tf) - LNX_F_OFD_GETLK + F_GETLK, true, A2(tf));
    case LNX_F_ADD_SEALS: case LNX_F_GET_SEALS:
        return fd_get(me(), fd) ? 0 : -EBADF;
    case LNX_F_GETPIPE_SZ: case LNX_F_SETPIPE_SZ: {                 /* a pipe holds 16 KiB and its size cannot change; anything else is not a pipe */
        File *f = fd_get_ref(me(), fd);                             /* a reference while the File is looked at: another thread may close fd */
        long rc = f && f->vn && S_ISFIFO(f->vn->mode) ? 16384 : -EBADF;
        file_put(f);
        return rc;
    }
    default: {
        SyscallFn f = syscall_native(SYS_fcntl);
        return f ? f(tf) : -ENOSYS;
    }
    }
}
