/*
 * ext2, ext3 and ext4 for Gensokyo: the VFS side. The parser (ext4_core.c) knows the format and the writer (ext4_write.c) changes it; this file turns them into vnodes,
 * mounts and unmounts volumes, and keeps the promises of docs/EXT4.md:
 *
 *   - writing is a choice, never a default: a volume is written only when root mounts it with `-o rw`, its device can be written under the block layer's rules
 *     (blk.ro, blk.rw=, a write-protected medium), and ext4_rw_check() accepts every feature it has (with a journal, ext4_journal.c's kind). Anything else is refused
 *     with the reason in the log, and mounts read-only as before. A read-only mount has no write callback at all, and every operation that would change something
 *     answers -EROFS. A journaled volume that needs recovery is replayed on the disk by its read-write mount (in memory by a read-only one);
 *   - nothing mounts by itself: the mount policy (mountpolicy.c) never reads these volumes, and the types are only used when root says `mount -t ext4` (or ext2, ext3:
 *     one driver under three names; the name only decides what /proc/mounts and df print);
 *   - owners and permissions are the real ones of each inode (FS_FIXED_OWNER is not set: the VFS checks uid, gid and mode as for any filesystem). `-o nosuid` clears the
 *     set-user-id and set-group-id bits of every file, which is what a stick from somewhere else deserves;
 *   - one vnode per inode (found again through a small hash by inode number), so that hard links, a mount point on a directory, ".." at the volume's root and the open
 *     files of a process all agree on what is the same file. The parser keeps one Ext4File per inode too, which the vnode holds a reference of.
 *
 * The VFS changes a vnode's owner, mode and times itself (the creator's ids after create, chmod's and utimes' fields, link's ctime): those are taken into the inode
 * before every operation on it, at sync, at its release and at the unmount (pull()); what the parser changed goes back into the vnodes it touched (push()).
 *
 * Locking: one mutex per mount covers every call into the parser (it has a cache, per-file windows and the inode registry). Releasing a vnode takes the mutex when it
 * can; when it cannot (another thread holds it, or the caller itself), the inode waits on a list that the next locked operation (or the unmount) finishes. An inode whose
 * last name went while it was open is freed there: at its last close.
 */
#include "ext4_priv.h"
#include "ext4.h"
#include "vfs.h"
#include "blk.h"
#include "cpu.h"
#include "initcall.h"
#include "ktime.h"
#include "irq.h"
#include "cmdline.h"

#define E4_HASH 64
#define E4_MAX_MOUNTS 8
#define E4_FLUSH_AGE_MS   5000                  /* changes are on the disk at most this long after they were made (Linux's ext4 commits every 5 s) */
#define E4_FLUSH_QUIET_MS 1000                  /* ... or once nobody has used the volume for this long */
#define E4_CKPT_QUIET_MS  30000                 /* a journaled volume quiet this long gets its log written to its places (lazy checkpointing): a crash then finds nothing to replay */

typedef struct Ext4Mnt Ext4Mnt;

typedef struct Ext4Inode {
    struct Ext4Inode *next;                     /* hash chain; on the dead list: that list */
    Ext4Mnt *mnt;
    Ext4File *f;
    VNode *vn;
    /* the vnode's fields at its release (it is freed before the inode may be written) */
    u32 mode, uid, gid;
    u64 atime, mtime, ctime;
} Ext4Inode;

struct Ext4Mnt {
    Mutex lock;
    Ext4Vol *vol;
    BlockDev *dev;
    Mount *mount;
    Ext4Inode *hash[E4_HASH];
    Ext4Inode *dead;                            /* released while the mutex was taken: finished by the next locked call */
    int nlive;                                  /* live vnodes, the root's included */
    bool nosuid;
    bool rw;                                    /* mounted read-write (ext4_rw_begin succeeded) */
    u32 skipped_logged;                         /* names left out so far that the log has been told about */
    u64 last_op_ms, dirty_since_ms;             /* the flusher: the last call while the volume had changes, and when they began (0: none) */
    u64 flush_err_ms;                           /* when a failed flush was last logged */
};

static Ext4Mnt *g_mnts[E4_MAX_MOUNTS];
static Mutex g_mnts_lock;                       /* g_mnts: mount, unmount and the flusher */
static bool g_flusher_started;
static void start_flusher(void);

static const VNodeOps ext4_dir_ops, ext4_file_ops, ext4_link_ops, ext4_special_ops;

/* ---------------------------------------------------------------------------------------------- the device */

/* The parser's read callback over a block device: any byte range, through a bounce buffer for the ragged ends. Reads only. */
static int ext4_blk_io(void *ctx, u64 off, void *buf, size_t len) {
    BlockDev *d = ctx;
    u32 ss = d->sector_size;
    u8 *out = buf;
    if (!len) return 0;
    if (off % ss == 0 && len % ss == 0) {
        while (len) {
            size_t n = len > (1u << 20) ? (1u << 20) : len;
            int rc = blk_read(d, off / ss, (u32)(n / ss), out);
            if (rc) return rc;
            off += n;
            out += n;
            len -= n;
        }
        return 0;
    }
    size_t cap = 65536 + 2 * (size_t)ss;
    u8 *bb = kmalloc(cap);
    if (!bb) return -ENOMEM;
    int rc = 0;
    while (len && !rc) {
        u64 start = off & ~(u64)(ss - 1);
        size_t head = (size_t)(off - start);
        size_t take = len < 65536 ? len : 65536;
        u64 end = (off + take + ss - 1) & ~(u64)(ss - 1);
        rc = blk_read(d, start / ss, (u32)((end - start) / ss), bb);
        if (rc) break;
        memcpy(out, bb + head, take);
        out += take;
        off += take;
        len -= take;
    }
    kfree(bb);
    return rc;
}

/* The writer's callback (read-write mounts only): any byte range, through a bounce buffer (read, change, write) for the ends that do not fill a sector. */
static int ext4_blk_wr(void *ctx, u64 off, const void *buf, size_t len) {
    BlockDev *d = ctx;
    u32 ss = d->sector_size;
    const u8 *in = buf;
    if (!len) return 0;
    if (off % ss == 0 && len % ss == 0) {
        while (len) {
            size_t n = len > (1u << 20) ? (1u << 20) : len;
            int rc = blk_write(d, off / ss, (u32)(n / ss), in);
            if (rc) return rc;
            off += n;
            in += n;
            len -= n;
        }
        return 0;
    }
    size_t cap = 65536 + 2 * (size_t)ss;
    u8 *bb = kmalloc(cap);
    if (!bb) return -ENOMEM;
    int rc = 0;
    while (len && !rc) {
        u64 start = off & ~(u64)(ss - 1);
        size_t head = (size_t)(off - start);
        size_t take = len < 65536 ? len : 65536;
        u64 end = (off + take + ss - 1) & ~(u64)(ss - 1);
        u32 count = (u32)((end - start) / ss);
        if (head || ((off + take) % ss)) rc = blk_read(d, start / ss, count, bb);
        if (rc) break;
        memcpy(bb + head, in, take);
        rc = blk_write(d, start / ss, count, bb);
        in += take;
        off += take;
        len -= take;
    }
    kfree(bb);
    return rc;
}

static int ext4_blk_flush(void *ctx) { return blk_flush(ctx); }

/* ---------------------------------------------------------------------------------------------- vnodes */

static u64 clamp_time(s64 t) { return t < 0 ? 0 : (u64)t; }       /* before 1970 the VFS has nothing to say: the epoch */

/* The vnode's view of the inode, from the parser's (after it changed something). */
static void fill_vnode(Ext4Mnt *m, VNode *vn, const Ext4File *f) {
    u32 mode = f->mode & 0177777;
    if (m->nosuid && S_ISREG(mode)) mode &= ~(u32)(S_ISUID | S_ISGID);
    vn->mode = mode;
    vn->uid = f->uid;
    vn->gid = f->gid;
    vn->nlink = f->nlink ? f->nlink : (f->doomed ? 0 : 1);
    vn->size = f->size;
    vn->atime = clamp_time(f->atime);
    vn->mtime = clamp_time(f->mtime);
    vn->ctime = clamp_time(f->ctime);
    vn->rdev = f->rdev;
}

/* What the VFS changed in a vnode (or in the copy kept at its release) goes into the parser's inode: owner, permission bits, times (a time whose seconds changed loses
 * its nanoseconds: the VFS keeps seconds). Mount lock held. */
static void pull_fields(Ext4Mnt *m, Ext4File *f, u32 mode, u32 uid, u32 gid, u64 at, u64 mt, u64 ct) {
    if (!m->rw) return;
    u32 perm = mode & 07777, fperm = f->mode & 07777;
    if (m->nosuid && S_ISREG(f->mode)) perm = (perm & ~(u32)(S_ISUID | S_ISGID)) | (fperm & (S_ISUID | S_ISGID));   /* the vnode hides these bits: the inode keeps its own */
    bool ch = false;
    if (perm != fperm) { f->mode = (f->mode & E4_S_IFMT) | perm; ch = true; }
    if (uid != f->uid) { f->uid = uid; ch = true; }
    if (gid != f->gid) { f->gid = gid; ch = true; }
    if (at != clamp_time(f->atime)) { f->atime = (s64)at; f->atime_ns = 0; ch = true; }
    if (mt != clamp_time(f->mtime)) { f->mtime = (s64)mt; f->mtime_ns = 0; ch = true; }
    if (ct != clamp_time(f->ctime)) { f->ctime = (s64)ct; f->ctime_ns = 0; ch = true; }
    if (ch) f->idirty = true;
}

static void pull(Ext4Inode *ni) {
    VNode *vn = ni->vn;
    if (vn) pull_fields(ni->mnt, ni->f, vn->mode, vn->uid, vn->gid, vn->atime, vn->mtime, vn->ctime);
}

/* The vnodes of the inodes the parser touched get its fields again. Mount lock held; the hash is walked with interrupts off. */
static void push(Ext4Mnt *m) {
    Ext4Vol *v = m->vol;
    bool all = v->ntouched > 16;
    u64 fl = irq_save();
    for (u32 h = 0; h < E4_HASH; h++) {
        for (Ext4Inode *i = m->hash[h]; i; i = i->next) {
            if (!i->vn) continue;
            bool hit = all;
            for (u32 k = 0; k < v->ntouched && k < 16 && !hit; k++) hit = v->touched[k] == i->f->ino;
            if (hit) fill_vnode(m, i->vn, i->f);
        }
    }
    irq_restore(fl);
    v->ntouched = 0;
}

/* The inode of a released vnode is closed (and freed, when it has no name left). Mount lock held. */
static void finish_release(Ext4Mnt *m, Ext4Inode *ni) {
    pull_fields(m, ni->f, ni->mode, ni->uid, ni->gid, ni->atime, ni->mtime, ni->ctime);
    ext4_file_close(ni->f);
    kfree(ni);
}

static void drain(Ext4Mnt *m) {
    for (;;) {
        u64 fl = irq_save();
        Ext4Inode *ni = m->dead;
        if (ni) m->dead = ni->next;
        irq_restore(fl);
        if (!ni) return;
        finish_release(m, ni);
    }
}

static void pull_all(Ext4Mnt *m);

/* Every call into the parser: the mount lock, the inodes released meanwhile, what the VFS changed in any live vnode since the last call (before the parser may touch
 * that inode and give its vnode the parser's fields back: `touch f; mv f g` must keep the creator's ids that the VFS stamped on f), the clock the writer stamps. */
static void enter(Ext4Mnt *m) {
    mutex_lock(&m->lock);
    drain(m);
    if (m->rw) pull_all(m);
    u64 ns = time_now_ns();
    m->vol->now_sec = ns / 1000000000ull;
    m->vol->now_ns = (u32)(ns % 1000000000ull);
}

static void leave(Ext4Mnt *m) {
    if (m->rw && m->vol->ntouched) push(m);
    if (m->rw && ext4_pending(m->vol)) {                    /* the volume has changes that are not on the disk yet: the flusher's clocks */
        u64 now = uptime_ms();
        m->last_op_ms = now;
        if (!m->dirty_since_ms) m->dirty_since_ms = now;
    }
    mutex_unlock(&m->lock);
}

/* The vnode of an inode the parser has open (f: a reference that the new vnode takes over, or that is closed when a vnode exists already). Mount lock held. */
static int wrap(Ext4Mnt *m, Ext4File *f, VNode **out) {
    u32 ino = f->ino, h = ino % E4_HASH;
    u64 fl = irq_save();
    for (Ext4Inode *i = m->hash[h]; i; i = i->next) {
        if (i->f->ino != ino || !i->vn || i->vn->refs <= 0) continue;       /* a vnode on its way out is not reused */
        __atomic_add_fetch(&i->vn->refs, 1, __ATOMIC_ACQ_REL);
        irq_restore(fl);
        ext4_file_close(f);                                                 /* (the vnode holds its own reference to the same Ext4File) */
        *out = i->vn;
        return 0;
    }
    irq_restore(fl);
    Ext4Inode *ni = kzalloc(sizeof *ni);
    if (!ni) { ext4_file_close(f); return -ENOMEM; }
    u32 mode = f->mode & 0177777;
    const VNodeOps *ops = S_ISDIR(mode) ? &ext4_dir_ops : S_ISREG(mode) ? &ext4_file_ops : S_ISLNK(mode) ? &ext4_link_ops : &ext4_special_ops;
    VNode *vn = vnode_alloc(ops, m->mount, mode);
    if (!vn) { kfree(ni); ext4_file_close(f); return -ENOMEM; }
    ni->mnt = m;
    ni->f = f;
    ni->vn = vn;
    vn->priv = ni;
    vn->ino = ino;
    fill_vnode(m, vn, f);
    fl = irq_save();
    ni->next = m->hash[h];
    m->hash[h] = ni;
    m->nlive++;
    irq_restore(fl);
    *out = vn;
    return 0;
}

static int iget(Ext4Mnt *m, u32 ino, VNode **out) {
    u32 h = ino % E4_HASH;
    u64 fl = irq_save();
    for (Ext4Inode *i = m->hash[h]; i; i = i->next) {
        if (i->f->ino != ino || !i->vn || i->vn->refs <= 0) continue;
        __atomic_add_fetch(&i->vn->refs, 1, __ATOMIC_ACQ_REL);
        irq_restore(fl);
        *out = i->vn;
        return 0;
    }
    irq_restore(fl);
    Ext4File *f;
    int rc = ext4_file_open(m->vol, ino, &f);
    if (rc) return rc;
    return wrap(m, f, out);
}

/* Last reference dropped: out of the hash at once (interrupts off); the inode itself is closed under the mount lock, now if the lock is free, else by the next locked
 * call (the dead list). What the VFS changed in the vnode is kept for that close, which writes it into the inode. */
static void ext4_release(VNode *vn) {
    Ext4Inode *ni = vn->priv;
    if (!ni) return;                                                    /* the root after the unmount */
    Ext4Mnt *m = ni->mnt;
    u32 h = ni->f->ino % E4_HASH;
    u64 fl = irq_save();
    for (Ext4Inode **pp = &m->hash[h]; *pp; pp = &(*pp)->next)
        if (*pp == ni) { *pp = ni->next; break; }
    m->nlive--;
    irq_restore(fl);
    vn->priv = NULL;
    ni->vn = NULL;
    ni->mode = vn->mode;
    ni->uid = vn->uid;
    ni->gid = vn->gid;
    ni->atime = vn->atime;
    ni->mtime = vn->mtime;
    ni->ctime = vn->ctime;
    if (mutex_trylock(&m->lock)) {
        u64 ns = time_now_ns();
        m->vol->now_sec = ns / 1000000000ull;
        m->vol->now_ns = (u32)(ns % 1000000000ull);
        finish_release(m, ni);
        leave(m);                                                       /* (what the close changed, a file without names freed, starts the flusher's clocks) */
        return;
    }
    fl = irq_save();
    ni->next = m->dead;
    m->dead = ni;
    irq_restore(fl);
}

/* ---------------------------------------------------------------------------------------------- reading */

static void note_skipped(Ext4Mnt *m) {
    if (m->vol->skipped_names > m->skipped_logged) {
        m->skipped_logged = m->vol->skipped_names;
        klog("Keine", "ext4: %s: a directory entry whose name contains a slash or a NUL is not shown (this system cannot carry such a name)", m->mount->target);
    }
}

static int ext4_lookup(VNode *dir, const char *name, VNode **out) {
    Ext4Inode *di = dir->priv;
    Ext4Mnt *m = di->mnt;
    if (!strcmp(name, ".")) { vnode_get(dir); *out = dir; return 0; }
    enter(m);
    u32 ino;
    int rc = ext4_dir_lookup(di->f, name, &ino);
    if (!rc) rc = iget(m, ino, out);
    leave(m);
    return rc;
}

static int ext4_readdir(VNode *dir, u64 cookie, DirEntry *out) {
    Ext4Inode *di = dir->priv;
    Ext4Mnt *m = di->mnt;
    Ext4DirEnt e;
    u64 pos = cookie;                                                   /* the cookie is a byte position in the directory: it stays valid whatever happens in between */
    enter(m);
    int rc = ext4_dir_next(di->f, &pos, &e);
    if (rc > 0) {
        out->ino = e.ino;
        out->type = e.type;
        strlcpy(out->name, e.name, sizeof out->name);
        out->next = pos;
    }
    note_skipped(m);
    leave(m);
    return rc;
}

static ssize_t ext4_vread(VNode *vn, File *fl, void *buf, size_t n, u64 off) {
    (void)fl;
    Ext4Inode *ni = vn->priv;
    Ext4Mnt *m = ni->mnt;
    enter(m);
    ssize_t r = ext4_read(ni->f, off, buf, n);
    leave(m);
    return r;
}

static ssize_t ext4_vreadlink(VNode *vn, char *buf, size_t n) {
    Ext4Inode *ni = vn->priv;
    Ext4Mnt *m = ni->mnt;
    enter(m);
    int len = ext4_readlink(ni->f, buf, n);
    leave(m);
    if (len < 0) return len;
    return (size_t)len < n ? len : (ssize_t)n;
}

/* A device node, a fifo or a socket on a disk is only a name here: there is no driver behind a Linux device number, and no peer for a socket. */
static ssize_t ext4_nodev_read(VNode *v, File *f, void *buf, size_t n, u64 off) { (void)v; (void)f; (void)buf; (void)n; (void)off; return -ENXIO; }
static ssize_t ext4_nodev_write(VNode *v, File *f, const void *buf, size_t n, u64 off) {
    (void)f; (void)buf; (void)n; (void)off;
    Ext4Inode *ni = v->priv;
    return ni && ni->mnt->rw ? -ENXIO : -EROFS;
}

/* ---------------------------------------------------------------------------------------------- writing (read-write mounts; a read-only one answers EROFS) */

/* The creator's ids are the VFS's to stamp (it does, right after create, mkdir and symlink return): the inode is made with root's and takes the stamped ones at the
 * next operation on it, at sync or at its release. */
static int ext4_vcreate(VNode *dir, const char *name, u32 mode, VNode **out) {
    Ext4Inode *di = dir->priv;
    Ext4Mnt *m = di->mnt;
    if (!m->rw) return -EROFS;
    u32 t = mode & S_IFMT;
    if (!t) mode |= S_IFREG;
    else if (t != S_IFREG && t != S_IFIFO && t != S_IFSOCK) return -EPERM;  /* device nodes: there is nothing behind a device number on a disk here */
    enter(m);
    pull(di);
    Ext4File *f;
    int rc = ext4_create(di->f, name, mode, 0, 0, &f);
    if (!rc) rc = wrap(m, f, out);
    leave(m);
    return rc;
}

static int ext4_vmkdir(VNode *dir, const char *name, u32 mode, VNode **out) {
    Ext4Inode *di = dir->priv;
    Ext4Mnt *m = di->mnt;
    if (!m->rw) return -EROFS;
    enter(m);
    pull(di);
    Ext4File *f;
    int rc = ext4_mkdir(di->f, name, mode & 07777, 0, 0, &f);
    if (!rc) rc = wrap(m, f, out);
    leave(m);
    return rc;
}

static int ext4_vsymlink(VNode *dir, const char *name, const char *target, VNode **out) {
    Ext4Inode *di = dir->priv;
    Ext4Mnt *m = di->mnt;
    if (!m->rw) return -EROFS;
    enter(m);
    pull(di);
    Ext4File *f;
    int rc = ext4_symlink(di->f, name, target, 0, 0, &f);
    if (!rc) rc = wrap(m, f, out);
    leave(m);
    return rc;
}

static int ext4_vlink(VNode *dir, const char *name, VNode *target) {
    Ext4Inode *di = dir->priv, *ti = target->priv;
    Ext4Mnt *m = di->mnt;
    if (!m->rw) return -EROFS;
    if (!ti || ti->mnt != m) return -EXDEV;
    enter(m);
    pull(di);
    pull(ti);
    int rc = ext4_link(di->f, name, ti->f);
    leave(m);
    return rc;
}

static int ext4_vunlink(VNode *dir, const char *name) {
    Ext4Inode *di = dir->priv;
    Ext4Mnt *m = di->mnt;
    if (!m->rw) return -EROFS;
    enter(m);
    pull(di);
    int rc = ext4_unlink(di->f, name);
    leave(m);
    return rc;
}

/* A live vnode of inode `ino` that is a mount point: the directory is busy. Mount lock held. */
static bool mounted_on(Ext4Mnt *m, u32 ino) {
    bool busy = false;
    u64 fl = irq_save();
    for (Ext4Inode *i = m->hash[ino % E4_HASH]; i; i = i->next)
        if (i->f->ino == ino && i->vn && i->vn->mounted) busy = true;
    irq_restore(fl);
    return busy;
}

static int ext4_vrmdir(VNode *dir, const char *name) {
    Ext4Inode *di = dir->priv;
    Ext4Mnt *m = di->mnt;
    if (!m->rw) return -EROFS;
    enter(m);
    pull(di);
    u32 ino;
    int rc = ext4_dir_lookup(di->f, name, &ino);
    if (!rc && mounted_on(m, ino)) rc = -EBUSY;
    if (!rc) rc = ext4_rmdir(di->f, name);
    leave(m);
    return rc;
}

static int ext4_vrename(VNode *od, const char *on, VNode *nd, const char *nn) {
    Ext4Inode *oi = od->priv, *ni = nd->priv;
    Ext4Mnt *m = oi->mnt;
    if (!m->rw) return -EROFS;
    if (!ni || ni->mnt != m) return -EXDEV;
    enter(m);
    pull(oi);
    pull(ni);
    u32 victim;
    int rc = 0;
    if (ext4_dir_lookup(ni->f, nn, &victim) == 0 && mounted_on(m, victim)) rc = -EBUSY;
    if (!rc && ext4_dir_lookup(oi->f, on, &victim) == 0 && mounted_on(m, victim)) rc = -EBUSY;
    if (!rc) rc = ext4_rename(oi->f, on, ni->f, nn);
    leave(m);
    return rc;
}

static ssize_t ext4_vwrite(VNode *vn, File *fl, const void *buf, size_t n, u64 off) {
    (void)fl;
    Ext4Inode *ni = vn->priv;
    Ext4Mnt *m = ni->mnt;
    if (!m->rw) return -EROFS;
    enter(m);
    pull(ni);
    ssize_t r = ext4_write(ni->f, off, buf, n);
    leave(m);
    return r;
}

static int ext4_vtruncate(VNode *vn, u64 size) {
    Ext4Inode *ni = vn->priv;
    Ext4Mnt *m = ni->mnt;
    if (!m->rw) return -EROFS;
    enter(m);
    pull(ni);
    int rc = ext4_truncate(ni->f, size);
    leave(m);
    return rc;
}

/* chmod and chown: the VFS has checked who may; it sets the vnode's fields after this returns 0. */
static int ext4_vchmod(VNode *vn, u32 mode) {
    Ext4Inode *ni = vn->priv;
    Ext4Mnt *m = ni->mnt;
    if (!m->rw) return -EROFS;
    enter(m);
    pull(ni);
    int rc = ext4_setattr(ni->f, mode, ni->f->uid, ni->f->gid);
    leave(m);
    return rc;
}

static int ext4_vchown(VNode *vn, u32 uid, u32 gid) {
    Ext4Inode *ni = vn->priv;
    Ext4Mnt *m = ni->mnt;
    if (!m->rw) return -EROFS;
    enter(m);
    pull(ni);
    int rc = ext4_setattr(ni->f, ni->f->mode, uid, gid);
    leave(m);
    return rc;
}

/* utimes(): the VFS has set the vnode's times already (seconds); they go to the inode (no nanoseconds: the VFS has none to give). */
static int ext4_vsettimes(VNode *vn, u64 a, u64 mt) {
    Ext4Inode *ni = vn->priv;
    Ext4Mnt *m = ni->mnt;
    if (!m->rw) return -EROFS;
    enter(m);
    int rc = ext4_settimes(ni->f, (s64)a, 0, (s64)mt, 0);
    leave(m);
    return rc;
}

/* Every live inode takes what the VFS changed in its vnode. Mount lock held; interrupts off around each chain (a vnode of another thread may be released meanwhile:
 * its release takes it out of the hash first, and the Ext4Inode itself waits for the lock). Memory only, nothing sleeps. */
static void pull_all(Ext4Mnt *m) {
    for (u32 h = 0; h < E4_HASH; h++) {
        u64 fl = irq_save();
        for (Ext4Inode *i = m->hash[h]; i; i = i->next) pull(i);
        irq_restore(fl);
    }
}

/* fsync: the whole volume (there is one cache of metadata for all of it). */
static int sync_locked(Ext4Mnt *m);

/* fsync: the whole volume (with a journal, one commit holds everything, the file's blocks among it). */
/* fsync and fdatasync: the file's data and the metadata it needs (ext4_fsync: on a journaled volume a commit of the running transaction when the file changed in it,
 * written into the journal's log only; else a flush of the device). */
static int fsync_vnode(VNode *vn, bool datasync) {
    Ext4Inode *ni = vn->priv;
    if (!ni) return 0;
    Ext4Mnt *m = ni->mnt;
    if (!m->rw) return 0;
    enter(m);
    int rc = ext4_fsync(ni->f, datasync);
    leave(m);
    return rc;
}

static int ext4_vsync(VNode *vn) { return fsync_vnode(vn, false); }
static int ext4_vdatasync(VNode *vn) { return fsync_vnode(vn, true); }

static const VNodeOps ext4_dir_ops = {
    .lookup = ext4_lookup, .readdir = ext4_readdir, .release = ext4_release,
    .create = ext4_vcreate, .mkdir = ext4_vmkdir, .symlink = ext4_vsymlink, .link = ext4_vlink, .unlink = ext4_vunlink, .rmdir = ext4_vrmdir,
    .rename = ext4_vrename, .chmod = ext4_vchmod, .chown = ext4_vchown, .settimes = ext4_vsettimes, .sync = ext4_vsync, .datasync = ext4_vdatasync,
};

static const VNodeOps ext4_file_ops = {
    .read = ext4_vread, .release = ext4_release,
    .write = ext4_vwrite, .truncate = ext4_vtruncate, .chmod = ext4_vchmod, .chown = ext4_vchown, .settimes = ext4_vsettimes, .sync = ext4_vsync, .datasync = ext4_vdatasync,
};

static const VNodeOps ext4_link_ops = {
    .readlink = ext4_vreadlink, .release = ext4_release, .chmod = ext4_vchmod, .chown = ext4_vchown, .settimes = ext4_vsettimes,
};

static const VNodeOps ext4_special_ops = {
    .read = ext4_nodev_read, .write = ext4_nodev_write, .release = ext4_release, .chmod = ext4_vchmod, .chown = ext4_vchown, .settimes = ext4_vsettimes,
};

/* ---------------------------------------------------------------------------------------------- mount options */

typedef struct { bool rw, nosuid, noload; } Opts;

static int parse_opts(const char *s, Opts *o) {
    char tok[80];
    while (*s) {
        size_t n = 0;
        while (s[n] && s[n] != ',') n++;
        if (n >= sizeof tok) return -EINVAL;
        memcpy(tok, s, n);
        tok[n] = 0;
        s += n + (s[n] == ',');
        if (!tok[0]) continue;
        const char *eq = strchr(tok, '=');
        size_t klen = eq ? (size_t)(eq - tok) : strlen(tok);
        #define KEY(k) (klen == sizeof(k) - 1 && !memcmp(tok, k, klen))
        if (KEY("ro")) { }
        else if (KEY("rw")) o->rw = true;
        else if (KEY("nosuid")) o->nosuid = true;
        else if (KEY("noload") || KEY("norecovery")) o->noload = true;
        else if (KEY("defaults") || KEY("noatime") || KEY("relatime") || KEY("strictatime") || KEY("nodev") || KEY("exec") || KEY("noexec") || KEY("suid") || KEY("dev") ||
                 KEY("auto") || KEY("noauto") || KEY("user") || KEY("nouser") || KEY("async") || KEY("sync") || KEY("quiet") || KEY("utf8") ||
                 KEY("errors") || KEY("data") || KEY("barrier") || KEY("nobarrier") || KEY("discard") || KEY("nodiscard") || KEY("user_xattr") || KEY("nouser_xattr") ||
                 KEY("acl") || KEY("noacl") || KEY("commit") || KEY("delalloc") || KEY("nodelalloc") || KEY("lazytime") || KEY("nolazytime") || KEY("i_version") ||
                 KEY("init_itable") || KEY("noinit_itable") || KEY("inode_readahead_blks") || KEY("journal_checksum") || KEY("nojournal_checksum") || KEY("grpid") ||
                 KEY("nogrpid") || KEY("bsddf") || KEY("minixdf") || KEY("nodiscard")) { }
        else {
            klog("Keine", "ext4: unknown mount option '%s'", tok);
            return -EINVAL;
        }
        #undef KEY
    }
    return 0;
}

/* ---------------------------------------------------------------------------------------------- mount and unmount */

static void root_of_device(const BlockDev *d, const BlockDev **root, u64 *start) {
    u64 s = 0;
    while (d->parent) { s += d->part_start; d = d->parent; }
    *root = d;
    *start = s;
}

/* Two mounts must never cover the same sectors (a disk and one of its partitions). Mounts are serialised by the VFS. */
static bool device_in_use(const BlockDev *dev) {
    const BlockDev *r1;
    u64 s1;
    root_of_device(dev, &r1, &s1);
    for (int i = 0; i < E4_MAX_MOUNTS; i++) {
        Ext4Mnt *o = g_mnts[i];
        if (!o) continue;
        const BlockDev *r2;
        u64 s2;
        root_of_device(o->dev, &r2, &s2);
        if (r1 == r2 && s1 < s2 + o->dev->sectors && s2 < s1 + dev->sectors) return true;
    }
    return false;
}

static int ext4_mount(const char *source, u32 flags, Mount *mt) {
    (void)flags;
    Opts o = { 0 };
    int rc = parse_opts(mt->opts, &o);
    if (rc) return rc;
    BlockDev *dev = blk_find(source);
    if (!dev || dev->removed) return -ENODEV;
    if (o.rw && dev->readonly) {                                        /* the block layer's rules decide which disks may be written; this driver never loosens them */
        klog("Keine", "ext4: refusing a read-write mount of %s: the device is read-only (%s); mount it with -o ro", dev->name,
             dev->ro_policy || (dev->parent && dev->parent->ro_policy) ? "blk.ro is set and blk.rw= does not name it" : "the medium is write-protected");
        return -EROFS;
    }
    if (device_in_use(dev)) return -EBUSY;
    int slot = -1;
    for (int i = 0; i < E4_MAX_MOUNTS && slot < 0; i++) if (!g_mnts[i]) slot = i;
    if (slot < 0) return -ENOMEM;

    Ext4Mnt *m = kzalloc(sizeof *m);
    if (!m) return -ENOMEM;
    mutex_init(&m->lock);
    m->dev = dev;
    m->mount = mt;
    m->nosuid = o.nosuid;

    Ext4Dev ed = { ext4_blk_io, dev, dev->sectors * dev->sector_size, dev->sector_size, NULL, NULL };
    if (o.rw) {                                                         /* only a read-write mount has a way to write at all */
        ed.write = ext4_blk_wr;
        ed.flush = ext4_blk_flush;
    }
    char why[256];
    why[0] = 0;
    rc = ext4_vol_open(&m->vol, &ed, o.noload ? E4_OPEN_NOREPLAY : 0, why, sizeof why);
    if (rc) {
        klog("Keine", "ext4: %s is not a mountable ext2/3/4 volume: %s (%d)", dev->name, why[0] ? why : "unreadable", rc);
        kfree(m);
        return rc < 0 ? rc : -EIO;
    }
    bool recovered = (m->vol->incompat & E4_INCOMPAT_RECOVER) && m->vol->jr_done;     /* (what the open found, before a read-write mount sets the flag for itself) */
    u32 jr_trans = m->vol->jr_trans, jr_blocks = m->vol->jr_blocks, orphans = m->vol->last_orphan;
    if (o.rw) {
        rc = ext4_rw_check(m->vol, why, sizeof why);
        if (!rc) {
            u64 ns = time_now_ns();
            m->vol->now_sec = ns / 1000000000ull;
            m->vol->now_ns = (u32)(ns % 1000000000ull);
            rc = ext4_rw_begin(m->vol);
            if (!rc && cmdline_flag("ext4.eager")) m->vol->test_eager = true;      /* (tests: every commit checkpointed at once, as before lazy checkpointing) */
            if (!rc) {                                                  /* the test stop point (ext4_journal.c): ext4.stopcommit=N or =NAME */
                char sv[32];
                if (cmdline_value("ext4.stopcommit", sv, sizeof sv) && sv[0]) {
                    bool num = true;
                    u32 nv = 0;
                    for (const char *q = sv; *q; q++) { if (*q < '0' || *q > '9') num = false; else nv = nv * 10 + (u32)(*q - '0'); }
                    if (num) m->vol->stop_after = nv;
                    else memcpy(m->vol->stop_name, sv, sizeof m->vol->stop_name);
                    m->vol->stop_name[sizeof m->vol->stop_name - 1] = 0;
                    klog("Keine", "ext4: %s: the test stop point is set (ext4.stopcommit=%s): the volume freezes after that commit", dev->name, sv);
                }
            }
            if (rc) snprintf(why, sizeof why, "marking it as mounted failed (%d)", rc);
        }
        if (rc) {
            klog("Keine", "ext4: refusing a read-write mount of %s: %s", dev->name, why);
            ext4_vol_close(m->vol);
            kfree(m);
            return -EROFS;
        }
        m->rw = true;
    }
    mt->priv = m;
    if (!m->rw) mt->flags |= MNT_RDONLY;
    VNode *root;
    mutex_lock(&m->lock);
    rc = iget(m, E4_ROOT_INO, &root);
    mutex_unlock(&m->lock);
    if (rc || !S_ISDIR(root->mode)) {
        klog("Keine", "ext4: %s: the root directory cannot be opened (%d)", dev->name, rc);
        if (!rc) vnode_put(root);
        mutex_lock(&m->lock);
        drain(m);
        if (m->rw) ext4_rw_end(m->vol);
        mutex_unlock(&m->lock);
        ext4_vol_close(m->vol);
        kfree(m);
        mt->priv = NULL;
        return rc ? rc : -EIO;
    }
    mt->root = root;
    mutex_lock(&g_mnts_lock);
    g_mnts[slot] = m;
    mutex_unlock(&g_mnts_lock);
    if (m->rw) start_flusher();
    Ext4Vol *v = m->vol;
    char feat[200];
    ext4_feature_text(v, feat, sizeof feat);
    klog("Keine", "%s: %s mounted on %s, %lu MiB, %u-byte blocks, label '%s', %s (%s), %s", mt->type->name, dev->name, mt->target,
         (unsigned long)(v->blocks * v->bsize >> 20), v->bsize, v->label, ext4_flavour(v), feat,
         !m->rw ? "read-only" : v->jnl ? "read-write (journaled: every sync, and the flusher every few seconds, commits; a crash loses only what came after the last commit)"
                                       : "read-write (no journal: from a change to the next sync the volume says it is in use, and a crash then costs an e2fsck)");
    if (m->rw) {
        if (recovered && jr_trans)
            klog("Keine", "ext4: %s needed journal recovery (the machine that used it last did not shut it down cleanly): %u committed transactions of its journal were written "
                 "to their places (%u blocks) at this mount", dev->name, jr_trans, jr_blocks);
        else if (recovered)
            klog("Keine", "ext4: %s was not unmounted cleanly, but its journal held nothing that had not reached its place: nothing to replay", dev->name);
        (void)orphans;                                                  /* (the writer logged what its orphan list held, ext4_rw_begin) */
    } else if ((v->incompat & E4_INCOMPAT_RECOVER) && v->jr_done)
        klog("Keine", "ext4: %s needs journal recovery (the machine that used it last did not shut it down cleanly): %u committed transactions of its journal are replayed in "
             "memory (%u blocks read from the journal instead of their places; %u copies revoked, %u failed their checksums); the disk is not written, so it still needs its "
             "recovery where it can be written", dev->name, v->jr_trans, v->jr_blocks, v->jr_revoked, v->jr_badsum);
    else if (v->incompat & E4_INCOMPAT_RECOVER)
        klog("Keine", "ext4: %s needs journal recovery (the machine that used it last did not shut it down cleanly) and the journal is not replayed here (%s): what is shown is the "
             "disk as it is, so a file that was being written can be short or missing and a directory can lag behind its files. Mount it where it can be written, or run e2fsck on it",
             dev->name, v->jr_why[0] ? v->jr_why : "it cannot be read");
    if (v->state & 2)
        klog("Keine", "ext4: %s is marked as having errors (the file system noticed damage while it was in use): what is shown may be damaged", dev->name);
    if (v->last_orphan && !m->rw)
        klog("Keine", "ext4: %s has an orphan list (files that were being deleted or truncated when it was last in use): they are shown as they are on the disk", dev->name);
    return 0;
}

static void ext4_unmount(Mount *mt) {
    Ext4Mnt *m = mt->priv;
    if (!m) return;
    mutex_lock(&g_mnts_lock);                                           /* (waits for the flusher if it is at this volume) */
    for (int i = 0; i < E4_MAX_MOUNTS; i++) if (g_mnts[i] == m) g_mnts[i] = NULL;
    mutex_unlock(&g_mnts_lock);
    enter(m);
    pull_all(m);
    int wrc = 0;
    if (m->rw) wrc = ext4_rw_end(m->vol);                               /* everything to the disk, then the state "clean" (not if a write failed) */
    if (mt->root) {                                                     /* the mount's own reference is dropped by the VFS afterwards: detach the inode now */
        Ext4Inode *ni = mt->root->priv;
        mt->root->priv = NULL;
        if (ni) {
            u32 h = ni->f->ino % E4_HASH;
            u64 fl = irq_save();
            for (Ext4Inode **pp = &m->hash[h]; *pp; pp = &(*pp)->next)
                if (*pp == ni) { *pp = ni->next; break; }
            m->nlive--;
            irq_restore(fl);
            ext4_file_close(ni->f);
            kfree(ni);
        }
    }
    drain(m);
    u64 reads = m->vol->n_reads, hits = m->vol->n_hits, writes = m->vol->n_writes, wbytes = m->vol->n_write_bytes, commits = m->vol->n_commits, ckpts = m->vol->n_checkpoints;
    bool journaled = (m->vol->compat & E4_COMPAT_HAS_JOURNAL) != 0;
    ext4_vol_close(m->vol);
    mutex_unlock(&m->lock);
    if (m->rw && journaled)
        klog("Keine", "%s: %s unmounted (%lu device reads, %lu metadata cache hits, %lu writes of %lu KiB, %lu journal commits, %lu checkpoints)%s", mt->type->name,
             m->dev->name, (unsigned long)reads, (unsigned long)hits, (unsigned long)writes, (unsigned long)(wbytes >> 10), (unsigned long)commits, (unsigned long)ckpts,
             wrc ? ": a write failed, what was committed is in the journal (the next mount replays it; run e2fsck on it)" : ", clean");
    else if (m->rw)
        klog("Keine", "%s: %s unmounted (%lu device reads, %lu metadata cache hits, %lu writes of %lu KiB)%s", mt->type->name, m->dev->name, (unsigned long)reads,
             (unsigned long)hits, (unsigned long)writes, (unsigned long)(wbytes >> 10), wrc ? ": a write failed, the volume stays marked as in use (run e2fsck on it)" : ", clean");
    else
        klog("Keine", "%s: %s unmounted (%lu device reads, %lu metadata cache hits)", mt->type->name, m->dev->name, (unsigned long)reads, (unsigned long)hits);
    kfree(m);
    mt->priv = NULL;
}

/* Everything of a read-write volume to the disk, and the state "clean" again. Mount lock held (taken by enter()). */
static int sync_locked(Ext4Mnt *m) {
    pull_all(m);
    int rc = ext4_sync(m->vol);
    if (!rc) m->dirty_since_ms = 0;
    return rc;
}

/* sync(2) and the shutdown: every changed inode and metadata block, the superblock's counts, the device's own cache; on a journaled volume also the checkpoint, so that
 * after a sync the blocks are at their places and the log is empty (fsync and the flusher only commit: lazy checkpointing, ext4_journal.c). */
static int ext4_sync_op(Mount *mt) {
    Ext4Mnt *m = mt->priv;
    if (!m || !m->rw) return 0;
    enter(m);
    int rc = sync_locked(m);
    if (!rc) rc = ext4_checkpoint(m->vol);
    leave(m);
    return rc;
}

/* The flusher (one kernel task for every read-write ext4 mount, as FAT has one): once a second it looks at each volume, and one whose changes are older than
 * E4_FLUSH_AGE_MS, or that nobody has used for E4_FLUSH_QUIET_MS, is synced: so a crash loses at most a few seconds of work, and an idle volume is clean on the disk. */
static void flusher_main(void *arg) {
    (void)arg;
    for (;;) {
        task_sleep_ms(1000);
        mutex_lock(&g_mnts_lock);
        for (int i = 0; i < E4_MAX_MOUNTS; i++) {
            Ext4Mnt *m = g_mnts[i];
            if (!m || !m->rw || m->dev->removed) continue;
            if (!m->dirty_since_ms) {
                if (m->dead) { enter(m); leave(m); }                /* a release that found the lock taken is closed now; what it changed gets the clocks */
                else if (ext4_log_live(m->vol) && ktime_at_least(uptime_ms(), m->last_op_ms, E4_CKPT_QUIET_MS)) {
                    enter(m);                                       /* quiet for a while: the journal's log to its places (one checkpoint, not a periodic write) */
                    ext4_checkpoint(m->vol);
                    leave(m);
                }
                continue;
            }
            u64 now = uptime_ms();
            if (!ktime_at_least(now, m->dirty_since_ms, E4_FLUSH_AGE_MS) && !ktime_at_least(now, m->last_op_ms, E4_FLUSH_QUIET_MS)) continue;
            enter(m);
            int rc = sync_locked(m);
            leave(m);
            if (rc && ktime_at_least(now, m->flush_err_ms, 30000)) {
                m->flush_err_ms = now;
                klog("Keine", "ext4: writing %s back failed (%d): it stays marked as in use (run e2fsck on it after the unmount)", m->dev->name, rc);
            }
        }
        mutex_unlock(&g_mnts_lock);
    }
}

static void start_flusher(void) {
    if (g_flusher_started) return;
    g_flusher_started = true;
    task_create_detached("ext4-flush", flusher_main, NULL);
}

static int ext4_busy(Mount *mt) {
    Ext4Mnt *m = mt->priv;
    return m && m->nlive > 1;
}

static int ext4_statfs_op(Mount *mt, struct gstatfs *out) {
    Ext4Mnt *m = mt->priv;
    Ext4Stat st;
    enter(m);                                                           /* (files closed meanwhile are freed first: df shows their blocks free) */
    int rc = ext4_statfs(m->vol, &st);
    leave(m);
    if (rc) return rc;
    out->f_type = EXT4_SUPER_MAGIC;
    out->f_bsize = st.bsize;
    out->f_blocks = st.blocks;
    out->f_bfree = st.bfree;
    out->f_bavail = st.bavail;
    out->f_files = st.files;
    out->f_ffree = st.ffree;
    out->f_namelen = E4_NAME_MAX;
    strlcpy(out->f_fstypename, mt->type->name, sizeof out->f_fstypename);
    return 0;
}

/* ---------------------------------------------------------------------------------------------- extended attributes, for the Linux personality */

/* Which attributes a caller sees, and under which names: the rules of xattr(7). user.* belongs to regular files and directories and needs read permission on the file; trusted.*
 * is root's (others neither see nor read it); security.* and the two POSIX ACLs are anyone's; the other system.* names (system.data, which holds inline data, system.richacl)
 * and names with an index this driver has no prefix for are not attributes a program can ask for (Linux has no handler for them either). */
static bool xattr_visible(const VNode *vn, const Cred *c, u32 index) {
    switch (index) {
    case 1: return S_ISREG(vn->mode) || S_ISDIR(vn->mode);
    case 4: return !c || c->uid == 0;
    case 2: case 3: case 6: return true;
    default: return false;
    }
}

static const char *xattr_prefix(u32 index) {
    switch (index) {
    case 1: return "user.";
    case 2: return "system.posix_acl_access";
    case 3: return "system.posix_acl_default";
    case 4: return "trusted.";
    case 6: return "security.";
    default: return NULL;
    }
}

static bool is_ext4_vnode(const VNode *vn) {
    return vn && vn->priv && (vn->ops == &ext4_dir_ops || vn->ops == &ext4_file_ops || vn->ops == &ext4_link_ops || vn->ops == &ext4_special_ops);
}

typedef struct { const VNode *vn; const Cred *c; char *buf; size_t cap, len; } XList;

static int xlist_cb(void *ctx, const Ext4Xattr *a) {
    XList *l = ctx;
    const char *p = xattr_prefix(a->index);
    if (!p || !xattr_visible(l->vn, l->c, a->index)) return 0;
    size_t pl = strlen(p), n = pl + a->nlen + 1;
    for (u32 i = 0; i < a->nlen; i++) if (!a->name[i]) return 0;          /* a NUL inside a name cannot be listed */
    if (l->buf && l->len + n <= l->cap) {
        memcpy(l->buf + l->len, p, pl);
        memcpy(l->buf + l->len + pl, a->name, a->nlen);
        l->buf[l->len + n - 1] = 0;
    }
    l->len += n;
    return 0;
}

long ext4_vn_listxattr(VNode *vn, const Cred *c, char *buf, size_t size) {
    if (!is_ext4_vnode(vn)) return -ENOSYS;
    Ext4Inode *ni = vn->priv;
    Ext4Mnt *m = ni->mnt;
    XList l = { vn, c, size ? buf : NULL, size, 0 };
    enter(m);
    int rc = ext4_xattrs(ni->f, xlist_cb, &l);
    leave(m);
    if (rc < 0) return rc;
    if (size && l.len > size) return -ERANGE;
    return (long)l.len;
}

long ext4_vn_getxattr(VNode *vn, const Cred *c, const char *name, void *buf, size_t size) {
    if (!is_ext4_vnode(vn)) return -ENOSYS;
    static const struct { const char *p; u32 index; bool whole; } map[] = {
        { "user.", 1, false }, { "trusted.", 4, false }, { "security.", 6, false },
        { "system.posix_acl_access", 2, true }, { "system.posix_acl_default", 3, true },
    };
    u32 index = 0;
    const char *rest = NULL;
    for (size_t i = 0; i < sizeof map / sizeof *map && !rest; i++) {
        size_t pl = strlen(map[i].p);
        if (map[i].whole ? strcmp(name, map[i].p) != 0 : strncmp(name, map[i].p, pl) != 0) continue;
        index = map[i].index;
        rest = name + (map[i].whole ? pl : pl);
    }
    if (!rest) return -EOPNOTSUPP;                                         /* no such namespace (or a system.* name nobody can ask for) */
    if (index == 1) {                                                      /* the namespaces' own rules come first, as in Linux: then the name */
        if (!S_ISREG(vn->mode) && !S_ISDIR(vn->mode)) return -ENODATA;
        if (vfs_access(vn, c, R_OK)) return -EACCES;
    }
    if (index == 4 && c && c->uid != 0) return -ENODATA;
    if (!*rest && (index == 1 || index == 4 || index == 6)) return -EINVAL;   /* a prefix and nothing after it */
    Ext4Inode *ni = vn->priv;
    Ext4Mnt *m = ni->mnt;
    u8 *tmp = kmalloc(E4_XATTR_MAX);
    if (!tmp) return -ENOMEM;
    enter(m);
    int rc = ext4_xattr_get(ni->f, index, rest, tmp, E4_XATTR_MAX);
    leave(m);
    long out = rc;
    if (rc >= 0 && (index == 2 || index == 3)) {                          /* an ACL: the format programs read is not the one on the disk */
        int n = ext4_acl_to_xattr(tmp, (u32)rc, NULL, 0);
        if (n < 0) out = n;
        else if (!size) out = n;
        else if ((size_t)n > size) out = -ERANGE;
        else out = ext4_acl_to_xattr(tmp, (u32)rc, buf, size);
    } else if (rc >= 0 && size) {
        if ((size_t)rc > size) out = -ERANGE;
        else memcpy(buf, tmp, (size_t)rc);
    }
    kfree(tmp);
    return out;
}

const FsType g_ext4_type = { .name = "ext4", .mount = ext4_mount, .unmount = ext4_unmount, .statfs = ext4_statfs_op, .sync = ext4_sync_op, .busy = ext4_busy };
const FsType g_ext3_type = { .name = "ext3", .mount = ext4_mount, .unmount = ext4_unmount, .statfs = ext4_statfs_op, .sync = ext4_sync_op, .busy = ext4_busy };
const FsType g_ext2_type = { .name = "ext2", .mount = ext4_mount, .unmount = ext4_unmount, .statfs = ext4_statfs_op, .sync = ext4_sync_op, .busy = ext4_busy };

static void ext4_register(void) {
    mutex_init(&g_mnts_lock);
    vfs_register_fs(&g_ext2_type);
    vfs_register_fs(&g_ext3_type);
    vfs_register_fs(&g_ext4_type);
}
INITCALL(ext4_register);
