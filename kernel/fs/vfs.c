/* VFS core: vnode lifetime, path resolution with mounts and symlinks, permission checks, open files. */
#include "vfs.h"
#include "kernel.h"
#include "mm.h"
#include "cpu.h"
#include "arch.h"
#include "initcall.h"
#include "process.h"
#include "pagecache.h"
#include "filelock.h"

const Cred g_root_cred = { 0, 0 };

static VNode *g_root;
static Mutex g_ns;                      /* serialises namespace operations */
static const FsType *g_fstypes[16];                     /* tmpfs, devfs, procfs, fat32, vfat, fat16, ntfs, ext2, ext3, ext4 and room for more */
static int g_nfstypes;
static Mount *g_mounts[32];
static int g_nmounts;
static u32 g_next_mount_id = 1;

/* ------------------------------------------------------------------ vnodes */

/* Filesystems such as FAT derive ownership from the mount; the creator's uid/gid must not be stamped on new nodes. */
static bool fs_owns_ids(const VNode *v) {
    return v->mount && v->mount->type && (v->mount->type->flags & FS_FIXED_OWNER);
}

static u64 g_nvnodes, g_nfiles;                         /* live objects: /proc/kstats shows them, the leak checks compare them */
static VNode *g_vnode_ledger;                           /* every live vnode, newest first: /proc/vnodes */
u64 vfs_vnode_count(void) { return g_nvnodes; }
u64 vfs_file_count(void) { return g_nfiles; }

VNode *vnode_alloc(const VNodeOps *ops, Mount *m, u32 mode) {
    VNode *v = kzalloc(sizeof *v);
    if (!v) return NULL;
    __atomic_fetch_add(&g_nvnodes, 1, __ATOMIC_RELAXED);
    u64 stk[5];
    backtrace_capture(stk, 5);
    for (int i = 0; i < 4; i++) v->alloc_ip[i] = stk[i + 1];            /* [0] is vnode_alloc itself */
    u64 lf = irq_save();
    v->dbg_next = g_vnode_ledger;
    if (g_vnode_ledger) g_vnode_ledger->dbg_prev = v;
    g_vnode_ledger = v;
    irq_restore(lf);
    v->ops = ops;
    v->mount = m;
    v->mode = mode;
    mutex_init(&v->wlock);
    v->refs = 1;
    v->nlink = 1;
    v->atime = v->mtime = v->ctime = time_now_sec();
    return v;
}

void vnode_get(VNode *v) {
    u64 f = irq_save();
    __atomic_add_fetch(&v->refs, 1, __ATOMIC_ACQ_REL);
    irq_restore(f);
}

void vnode_put(VNode *v) {
    if (!v) return;
    u64 f = irq_save();
    int r = __atomic_sub_fetch(&v->refs, 1, __ATOMIC_ACQ_REL);
    irq_restore(f);
    if (r > 0) return;
    if (r < 0) panic("vnode_put: refcount underflow (ino %lu)", (unsigned long)v->ino);
    if (v->pcache) pagecache_release(v);                                /* the cached pages of the file (kernel/mm/pagecache.c) */
    if (v->ops && v->ops->release) v->ops->release(v);
    __atomic_fetch_sub(&g_nvnodes, 1, __ATOMIC_RELAXED);
    u64 lf = irq_save();
    if (v->dbg_prev) v->dbg_prev->dbg_next = v->dbg_next; else g_vnode_ledger = v->dbg_next;
    if (v->dbg_next) v->dbg_next->dbg_prev = v->dbg_prev;
    irq_restore(lf);
    kfree(v);
}

/* /proc/vnodes: one line per live vnode with the call chain that made it (symbols from the kernel's own table). A line is longer than any fixed margin can
 * promise (four symbol names of any length), so every piece is checked against the room that is left and a line that does not fit is left out whole: before
 * 2026-12-15 the margin was 200 bytes, snprintf's would-be length was added even when it had cut the text, `cap - n` then wrapped, and the next pieces and
 * the newline went past the end of the buffer (review-linux-abi, finding 20; any user may read this file). */
static size_t gen_vnodes(char *b, size_t cap) {
    size_t n = 0;
    u64 lf = irq_save();
    for (VNode *v = g_vnode_ledger; v && n + 2 < cap; v = v->dbg_next) {
        size_t start = n;
        n += (size_t)snprintf(b + n, cap - n, "%p ino=%lu mode=%o refs=%d nlink=%u size=%lu <-", (void *)v, (unsigned long)v->ino, v->mode, v->refs, v->nlink,
                              (unsigned long)v->size);
        for (int i = 0; i < 4 && v->alloc_ip[i] && n < cap; i++) {
            u64 off = 0;
            const char *s = ksym_lookup(v->alloc_ip[i], &off);
            n += (size_t)snprintf(b + n, cap - n, " %s+%#lx", s ? s : "?", (unsigned long)off);
        }
        if (n + 1 >= cap) { n = start; break; }
        b[n++] = '\n';
    }
    irq_restore(lf);
    return n;
}
static void vnodes_init(void) { procfs_register("vnodes", gen_vnodes); }
INITCALL(vnodes_init);

void vnode_stat(VNode *v, struct gstat *st) {
    memset(st, 0, sizeof *st);
    st->st_dev = v->mount ? v->mount->id : 0;
    st->st_ino = v->ino;
    st->st_mode = v->mode;
    st->st_nlink = v->nlink;
    st->st_uid = v->uid;
    st->st_gid = v->gid;
    st->st_rdev = v->rdev;
    st->st_size = (s64)v->size;
    st->st_blksize = 4096;
    st->st_blocks = (v->size + 511) / 512;
    st->st_atime = (s64)v->atime;
    st->st_mtime = (s64)v->mtime;
    st->st_ctime = (s64)v->ctime;
}

int vfs_access(VNode *v, const Cred *c, int mask) {
    if (!c) return 0;
    u32 mode = v->mode;
    if (c->uid == 0) {
        if ((mask & X_OK) && !S_ISDIR(mode) && !(mode & 0111)) return -EACCES;
        return 0;
    }
    bool in_group = cred_in_group(c, v->gid);                       /* (a long list of supplementary groups is searched under irq_save: kernel/sys/creds.c) */
    u32 bits = (c->uid == v->uid) ? (mode >> 6) : in_group ? (mode >> 3) : mode;
    return ((u32)mask & ~bits & 7) ? -EACCES : 0;
}

/* ------------------------------------------------------------------ registry and mounts */

int vfs_register_fs(const FsType *t) {
    if (g_nfstypes >= (int)ARRAY_SIZE(g_fstypes)) return -ENOMEM;
    g_fstypes[g_nfstypes++] = t;
    return 0;
}

VNode *vfs_root(void) { return g_root; }

/* Resolves path to a directory vnode, bypassing permissions (used by mount). */
static int resolve(VNode *root, const char *path, VNode *cwd, const Cred *c, int flags, bool want_parent,
                   VNode **node_out, VNode **parent_out, char *name_out);

int vfs_mount(const char *fstype, const char *source, const char *target, u32 flags) {
    return vfs_mount_opts(fstype, source, target, flags, NULL);
}

/* ------------------------------------------------------------------ bind mounts
 * A bind mount shows a directory of a filesystem that is mounted already at a second place (docs/UNIFIED_ROOT.md, "State: bind mounts"): the Linux distribution's
 * usr/, var/, opt/, srv/ and etc/ of the OUTSIDEWORLD volume at /usr ... /etc. Its root is that directory's own vnode, which keeps its mount (the volume's), so
 * st_dev, the filesystem's operations and statfs are the volume's, as on Linux. What makes it a mount: the directory it covers leads to it (covered->mounted), `..`
 * from its root goes to the covered directory's parent (resolve, bind_at: /usr/.. is /), and it is listed with the volume's type and source and, in mountinfo,
 * with the directory as its root. A bind of a bind shows the same directory of the same volume. umount takes a bind away when nothing else holds its root, and
 * refuses to take away a mount while a bind shows one of its directories (the binds go first). Known limit: the vnode is the same whichever way it was reached,
 * so `..` from the bound directory reached through the volume's own mount (/.boundary/OutsideWorld/usr/..) leads to / as well. */
static const FsType g_bind_type = { .name = "bind" };

static Mount *bind_at(const VNode *v) {
    for (int i = 0; i < g_nmounts; i++) if (g_mounts[i]->bound && g_mounts[i]->root == v && g_mounts[i]->covered) return g_mounts[i];
    return NULL;
}

/* The path of FROM inside the filesystem UNDER, for mountinfo: FROM below the longest mount point that starts it and shows UNDER (the volume's own, or a bind's,
 * whose own root comes first: /usr/lib below the bind on /usr is /usr/lib of the volume). A path with `..` or links in it may name a directory that is not where the
 * text says; mountinfo's root field is then "/", nothing worse. */
static void bind_path(const char *from, const Mount *under, char *out, size_t n) {
    const Mount *best = NULL;
    size_t bl = 0;
    for (int i = 0; i < g_nmounts; i++) {
        const Mount *m = g_mounts[i];
        if ((m->bound ? m->bound : m) != under) continue;
        size_t tl = strcmp(m->target, "/") ? strlen(m->target) : 0;
        if (strncmp(from, m->target, tl) || (from[tl] && from[tl] != '/') || (best && tl < bl)) continue;
        best = m;
        bl = tl;
    }
    if (!best || strstr(from, "/..") || strstr(from, "/./")) { strlcpy(out, "/", n); return; }
    const char *rest = from + bl;
    if (best->bound) snprintf(out, n, "%s%s", strcmp(best->bind_root, "/") || !*rest ? best->bind_root : "", rest);
    else strlcpy(out, *rest ? rest : "/", n);
    size_t l = strlen(out);
    while (l > 1 && out[l - 1] == '/') out[--l] = 0;
}

/* LOOKUP: how FROM is resolved. `mount -t bind` follows a link at its last name, as Linux's mount --bind does (LOOKUP_DIR); the kernel's own binds do not
 * (vfs_bind: LOOKUP_NOFOLLOW, a link there is -ELOOP). */
static int bind_locked(const char *from, const char *target, u32 flags, int lookup) {
    if (!g_root) return -ENOENT;
    if (g_nmounts >= (int)ARRAY_SIZE(g_mounts)) return -ENOMEM;
    if (from[0] != '/') return -EINVAL;                                 /* (the kernel's and the mount applet's paths are absolute) */
    VNode *src = NULL, *covered = NULL;
    int rc = resolve(g_root, from, NULL, NULL, lookup, false, &src, NULL, NULL);
    if (rc) return rc;
    if (S_ISLNK(src->mode)) { vnode_put(src); return -ELOOP; }
    Mount *b = bind_at(src), *under = b ? b->bound : src->mount;
    if (!S_ISDIR(src->mode) || !under) { vnode_put(src); return -ENOTDIR; }
    rc = resolve(g_root, target, NULL, NULL, LOOKUP_DIR, false, &covered, NULL, NULL);
    if (rc) { vnode_put(src); return rc; }
    if (covered->mounted || covered == src) { vnode_put(covered); vnode_put(src); return -EBUSY; }
    Mount *m = kzalloc(sizeof *m);
    if (!m) { vnode_put(covered); vnode_put(src); return -ENOMEM; }
    strlcpy(m->target, target, sizeof m->target);
    strlcpy(m->source, under->source, sizeof m->source);
    strlcpy(m->opts, under->opts, sizeof m->opts);
    m->type = &g_bind_type;
    m->flags = under->flags | flags;
    m->id = g_next_mount_id++;
    m->bound = under;
    if (b) strlcpy(m->bind_root, b->bind_root, sizeof m->bind_root);   /* a bind of a bind shows the same directory */
    else if (src == under->root) strlcpy(m->bind_root, "/", sizeof m->bind_root);
    else bind_path(from, under, m->bind_root, sizeof m->bind_root);
    m->root = src;                                                      /* the references taken by resolve are kept */
    m->covered = covered;
    covered->mounted = src;
    g_mounts[g_nmounts++] = m;
    return 0;
}

/* The kernel's bind (the OUTSIDEWORLD volume's places, kernel/fs/mountpolicy.c): a symbolic link at FROM's last name is never followed but refused with -ELOOP,
 * and FROM must be a directory of the filesystem its parent directory is on. A volume's `etc -> /HumanVillage/reimu/notes` had made a resident's FAT directory
 * /etc, which she could then write (docs/reviews/2026-12-08-phase4.md, F2); the policy checks the places itself as well, this keeps the bind from ever doing it. */
int vfs_bind(const char *from, const char *target) {
    mutex_lock(&g_ns);
    VNode *dir = NULL, *src = NULL;
    char name[GNAME_MAX + 1];
    int rc = resolve(g_root, from, NULL, NULL, 0, true, NULL, &dir, name);
    if (!rc) {
        rc = resolve(g_root, from, NULL, NULL, LOOKUP_NOFOLLOW, false, &src, NULL, NULL);
        if (!rc && !S_ISLNK(src->mode) && src->mount != dir->mount) rc = -EXDEV;      /* another filesystem's directory shown there (a mount on it) */
        if (src) vnode_put(src);
        vnode_put(dir);
    }
    if (!rc) rc = bind_locked(from, target, 0, LOOKUP_NOFOLLOW);       /* (a link: -ELOOP; anything else that is not a directory: -ENOTDIR) */
    mutex_unlock(&g_ns);
    return rc;
}

void vfs_mount_root(int idx, char *out, size_t n) {
    strlcpy(out, idx >= 0 && idx < g_nmounts && g_mounts[idx]->bound ? g_mounts[idx]->bind_root : "/", n);
}

u32 vfs_mount_dev(int idx) {
    if (idx < 0 || idx >= g_nmounts) return 0;
    const Mount *m = g_mounts[idx];
    return (m->bound ? m->bound : m)->id;                               /* the st_dev of its files: a bind's are its filesystem's */
}

int vfs_mount_opts(const char *fstype, const char *source, const char *target, u32 flags, const char *opts) {
    if (!strcmp(fstype, "bind")) {                                     /* mount -t bind DIR TARGET */
        if (!source || !*source) return -EINVAL;
        mutex_lock(&g_ns);
        int rc = bind_locked(source, target, flags, LOOKUP_DIR);
        mutex_unlock(&g_ns);
        return rc;
    }
    const FsType *t = NULL;
    for (int i = 0; i < g_nfstypes; i++)
        if (!strcmp(g_fstypes[i]->name, fstype)) t = g_fstypes[i];
    if (!t) return -ENODEV;
    if (g_nmounts >= (int)ARRAY_SIZE(g_mounts)) return -ENOMEM;

    VNode *covered = NULL;
    mutex_lock(&g_ns);
    if (g_root) {
        int rc = resolve(g_root, target, NULL, NULL, LOOKUP_DIR, false, &covered, NULL, NULL);
        if (rc) { mutex_unlock(&g_ns); return rc; }
        if (covered->mounted) { vnode_put(covered); mutex_unlock(&g_ns); return -EBUSY; }
    } else if (strcmp(target, "/")) {
        mutex_unlock(&g_ns);
        return -ENOENT;
    }

    Mount *m = kzalloc(sizeof *m);
    if (!m) { if (covered) vnode_put(covered); mutex_unlock(&g_ns); return -ENOMEM; }
    strlcpy(m->target, target, sizeof m->target);
    strlcpy(m->source, source ? source : "", sizeof m->source);
    strlcpy(m->opts, opts ? opts : "", sizeof m->opts);
    m->type = t;
    m->flags = flags;
    m->id = g_next_mount_id++;
    int rc = t->mount(source, flags, m);
    if (rc) { kfree(m); if (covered) vnode_put(covered); mutex_unlock(&g_ns); return rc; }
    m->root->mount = m;
    if (covered) {
        m->covered = covered;           /* keeps the reference we took */
        covered->mounted = m->root;
    } else {
        g_root = m->root;
    }
    g_mounts[g_nmounts++] = m;
    mutex_unlock(&g_ns);
    return 0;
}

int vfs_umount(const char *target) {
    mutex_lock(&g_ns);
    for (int i = 0; i < g_nmounts; i++) {
        Mount *m = g_mounts[i];
        if (strcmp(m->target, target) || !m->covered) continue;
        bool shown = false;                                             /* a bind still shows one of its directories: the binds go first */
        int holders = 0;                                                /* the mounts that hold its root (a directory bound at two places has two) */
        for (int k = 0; k < g_nmounts; k++) {
            if (g_mounts[k]->bound == m) shown = true;
            if (g_mounts[k]->root == m->root) holders++;
        }
        if (shown || m->root->refs > holders || (m->type->busy && m->type->busy(m))) { mutex_unlock(&g_ns); return -EBUSY; }
        m->covered->mounted = NULL;
        vnode_put(m->covered);
        if (m->type->unmount) m->type->unmount(m);
        vnode_put(m->root);
        g_mounts[i] = g_mounts[--g_nmounts];
        kfree(m);
        mutex_unlock(&g_ns);
        return 0;
    }
    mutex_unlock(&g_ns);
    return -EINVAL;
}

int vfs_mount_list(int idx, char *target, size_t tn, char *type, size_t yn, char *source, size_t sn) {
    if (idx < 0 || idx >= g_nmounts) return 0;
    const Mount *m = g_mounts[idx], *shown = m->bound ? m->bound : m;  /* a bind mount is listed with its filesystem's type and source, as Linux lists one */
    strlcpy(target, m->target, tn);
    strlcpy(type, shown->type->name, yn);
    strlcpy(source, shown->source, sn);
    return 1;
}

u32 vfs_mount_flags(int idx) { return idx >= 0 && idx < g_nmounts ? g_mounts[idx]->flags : 0; }

/* Writes back every filesystem that has something to flush. Returns the first error, if any. */
int vfs_sync_all(void) {
    int worst = 0;
    mutex_lock(&g_ns);
    for (int i = 0; i < g_nmounts; i++) {
        Mount *m = g_mounts[i];
        if (!m->type->sync) continue;
        int rc = m->type->sync(m);
        if (rc && !worst) worst = rc;
    }
    mutex_unlock(&g_ns);
    return worst;
}

int vfs_statfs(const char *path, VNode *cwd, const Cred *c, struct gstatfs *out) {
    VNode *v;
    int rc = vfs_lookup(path, cwd, c, 0, &v);
    if (rc) return rc;
    memset(out, 0, sizeof *out);
    out->f_bsize = 4096;
    out->f_namelen = GNAME_MAX;
    Mount *m = v->mount;
    if (m) {
        strlcpy(out->f_fstypename, m->type->name, sizeof out->f_fstypename);
        strlcpy(out->f_mntfromname, m->source, sizeof out->f_mntfromname);
        strlcpy(out->f_mntonname, m->target, sizeof out->f_mntonname);
        out->f_fsid = m->id;
        out->f_flags = m->flags & MNT_RDONLY;
        if (m->type->statfs) rc = m->type->statfs(m, out);
    }
    vnode_put(v);
    return rc;
}

/* ------------------------------------------------------------------ path resolution */

/* Lookups that fold case, for a Windows program (Process.nocase, which winrun sets with SYS_namecase; docs/UNIFIED_ROOT.md, phase 2): the exact name first, and only
 * when it is not there the one name of the directory that equals the asked one with the ASCII letters folded. Two or more such names and no exact one are ENOTUNIQ,
 * an error and never a guess. The scan reads the directory, so it needs read permission there as a listing would; without it the lookup stays exact. "." and ".."
 * are never folded. A filesystem that compares without case already (FAT) answers the exact lookup itself. The kernel's own lookups (c == NULL) never fold. */
static bool folds_case(const Cred *c) {
    return c && current && current->proc && current->proc->nocase;
}

static int ascii_casecmp(const char *a, const char *b) {
    for (;; a++, b++) {
        unsigned x = (unsigned char)*a, y = (unsigned char)*b;
        if (x >= 'A' && x <= 'Z') x += 32;
        if (y >= 'A' && y <= 'Z') y += 32;
        if (x != y) return (int)x - (int)y;
        if (!x) return 0;
    }
}

/* the one name of dir that equals name without case, into real (GNAME_MAX + 1 bytes): 0; -ENOENT for none; -ENOTUNIQ for two or more */
static int fold_lookup(VNode *dir, const Cred *c, const char *name, char *real) {
    if (!dir->ops->readdir || vfs_access(dir, c, R_OK)) return -ENOENT;
    int found = 0;
    u64 idx = 0;
    for (u32 n = 0; n < (1u << 20); n++) {                     /* (a bound, should a filesystem's cookies ever fail to advance) */
        DirEntry de;
        de.next = 0;
        if (dir->ops->readdir(dir, idx, &de) <= 0) break;
        if (!ascii_casecmp(de.name, name)) {
            if (found++) return -ENOTUNIQ;
            strlcpy(real, de.name, GNAME_MAX + 1);
        }
        idx = de.next ? de.next : idx + 1;                      /* the cookie the filesystem gave, or the next index (as vfs_readdir) */
    }
    return found ? 0 : -ENOENT;
}

static int dir_lookup(VNode *dir, const Cred *c, const char *name, VNode **out) {
    if (!S_ISDIR(dir->mode)) return -ENOTDIR;
    int rc = vfs_access(dir, c, X_OK);
    if (rc) return rc;
    if (!dir->ops->lookup) return -ENOENT;
    rc = dir->ops->lookup(dir, name, out);
    if (rc == -ENOENT && folds_case(c) && strcmp(name, ".") && strcmp(name, "..")) {
        char real[GNAME_MAX + 1];
        int f = fold_lookup(dir, c, name, real);
        rc = f ? f : dir->ops->lookup(dir, real, out);
    }
    return rc;
}

/* The names that a program inside the Linux root finds in the real root instead of in its own tree: the kernel's views of the machine, which a Linux distribution
 * expects at these places (docs/COMPAT.md, "The Linux root"). A name the real root lacks is looked up in the program's own tree after all (/run, today). */
static bool is_overlay(const char *name) {
    static const char *const names[] = { "proc", "dev", "tmp", "sys", "run" };
    for (unsigned i = 0; i < ARRAY_SIZE(names); i++)
        if (!strcmp(name, names[i])) return true;
    return false;
}

/* The two shared places of the one tree (docs/UNIFIED_ROOT.md, rule 2) are links at the top of the real root, /tmp -> BambooForest and /home -> HumanVillage. A Linux
 * program sees each as the directory it leads to, never as a link, as it saw the five names of the tree on /linux below and as a real Linux has them: a program that
 * resolves every component of a path itself (Python's os.path.realpath and tarfile's data filter, SQLite) would otherwise find /BambooForest/x where getcwd says /tmp/x.
 * Native programs see the links. path_canonical (kernel/sys/exec.c) leaves the two names as they are, so /proc/<pid>/exe and the names in maps say /tmp too. */
static bool is_shared_place(const char *name) {
    return !strcmp(name, "tmp") || !strcmp(name, "home");
}

/* What "/" is for a lookup made on behalf of a process (c holds its credentials): the root of the Linux tree it runs in, or the real root. The kernel's own lookups
 * (c == NULL) always start in the real root. */
static VNode *root_for(const Cred *c) {
    Task *t = current;
    if (c && t && t->proc && t->proc->root) return t->proc->root;
    return g_root;
}

/* A symbolic link's target, read into buf (cap bytes) and ended with a NUL: its length, or an error. A target that fills the buffer may have been cut by the file
 * system's readlink, so it is ENAMETOOLONG and never followed (until 2026-12-08 the first 1023 bytes of a longer one were followed as if they were all of it); an
 * empty one leads nowhere (ENOENT, as on Linux). */
static ssize_t read_target(VNode *link, char *buf, size_t cap) {
    ssize_t tn = link->ops->readlink ? link->ops->readlink(link, buf, cap) : -EINVAL;
    if (tn < 0) return tn;
    if ((size_t)tn >= cap) return -ENAMETOOLONG;
    if (tn == 0) return -ENOENT;
    buf[tn] = 0;
    return tn;
}

#define WALK_LINKS 8                    /* symbolic links one lookup follows; the ninth is ELOOP */
#define WALK_SMALL 256                  /* the walk's own two buffers: a path, or a link's target, that fits takes no page */

/* The texts of one lookup: seg is the one being walked (the path, or a link's target), and pend holds what followed each link whose target is being walked, newest
 * last, each in the buffer it was read into. Nothing is joined into one string, so a path stays a path however long the targets and the rest after them are
 * together, as on Linux, where PATH_MAX limits what a caller passes and each target, not where the walk leads. A text of up to WALK_SMALL bytes (most paths, and
 * links like /tmp -> BambooForest or /bin -> usr/bin) goes into one of the two small buffers here; a longer one into a page of PATH_MAX bytes from the heap. So a
 * usual lookup allocates nothing, as before PATH_MAX was 4096, and fails with ENOMEM no more often than then. */
typedef struct Walk {
    char *seg;
    struct { char *buf; const char *at; } pend[WALK_LINKS];
    int np;
    char small[2][WALK_SMALL];
    bool small_used[2];
} Walk;

/* A buffer for need bytes: one of the small ones when it fits and one is free, else a page (NULL: no memory). Its size is walk_cap() of it. */
static char *walk_buf(Walk *w, size_t need) {
    for (int i = 0; need <= WALK_SMALL && i < 2; i++)
        if (!w->small_used[i]) { w->small_used[i] = true; return w->small[i]; }
    return kmalloc(PATH_MAX);
}

static size_t walk_cap(const Walk *w, const char *b) { return b == w->small[0] || b == w->small[1] ? WALK_SMALL : PATH_MAX; }

static void walk_free(Walk *w, char *b) {
    for (int i = 0; i < 2; i++)
        if (b == w->small[i]) { w->small_used[i] = false; return; }
    kfree(b);
}

/* After a component that ends at end: whether the next character is a slash (the component must then be a directory) and whether a name comes after it. The text
 * that follows is end, then the pending remainders, newest first. */
static void what_follows(const char *end, const Walk *w, bool *slash, bool *more) {
    const char *s = end;
    int k = w->np;
    bool first = true;
    *slash = *more = false;
    for (;;) {
        for (; *s; s++) {
            if (first) { *slash = *s == '/'; first = false; }
            if (*s != '/') { *more = true; return; }
        }
        if (k == 0) return;
        s = w->pend[--k].at;
    }
}

static int walk(VNode *root, Walk *w, VNode *cwd, const Cred *c, int flags, bool want_parent, VNode **node_out, VNode **parent_out, char *name_out);

/* root is the directory "/" means (NULL: for the caller's process, see root_for). Inside a Linux root (root != g_root) three rules apply: ".." does not leave it, the
 * overlay names are looked up in the real root, and the real root, reached by going up out of such a directory, reads as the Linux root again.
 *
 * The path, and each link's target while what followed the link waits, are kept in the Walk: two small buffers, then pages of PATH_MAX bytes from the heap. On the
 * 16 KiB kernel stack the three PATH_MAX buffers of the old resolve() took 12 KiB once PATH_MAX was Linux's 4096 (docs/COMPAT.md, "Paths ... PATH_MAX"). */
static int resolve(VNode *root, const char *path, VNode *cwd, const Cred *c, int flags, bool want_parent,
                   VNode **node_out, VNode **parent_out, char *name_out) {
    if (!path || !*path) return -ENOENT;
    size_t len = strnlen(path, PATH_MAX);
    if (len >= PATH_MAX) return -ENAMETOOLONG;
    Walk w;
    w.np = 0;
    w.small_used[0] = w.small_used[1] = false;
    if (!(w.seg = walk_buf(&w, len + 1))) return -ENOMEM;
    memcpy(w.seg, path, len + 1);
    int rc = walk(root, &w, cwd, c, flags, want_parent, node_out, parent_out, name_out);
    walk_free(&w, w.seg);
    for (int i = 0; i < w.np; i++) walk_free(&w, w.pend[i].buf);
    return rc;
}

/* resolve() itself. The buffers in w are freed by the caller, whatever happens here. */
static int walk(VNode *root, Walk *w, VNode *cwd, const Cred *c, int flags, bool want_parent, VNode **node_out, VNode **parent_out, char *name_out) {
    if (!root) root = root_for(c);
    bool jailed = root != g_root;
    bool linux_one_tree = !jailed && c && current && current->proc && current->proc->abi == ABI_LINUX;     /* see is_shared_place */
    VNode *cur = (w->seg[0] == '/' || !cwd) ? root : cwd;
    if (!cur) return -ENOENT;
    vnode_get(cur);
    char *p = w->seg;
    int links = 0;

    for (;;) {
        while (*p == '/') p++;
        if (!*p) {
            if (w->np) {                                        /* a link's target is walked: on with what followed the link */
                walk_free(w, w->seg);
                w->np--;
                w->seg = w->pend[w->np].buf;
                p = (char *)w->pend[w->np].at;
                continue;
            }
            if (want_parent) { vnode_put(cur); return -EINVAL; }
            break;
        }
        char *end = p;
        while (*end && *end != '/') end++;
        size_t n = (size_t)(end - p);
        if (n > GNAME_MAX) { vnode_put(cur); return -ENAMETOOLONG; }
        char comp[GNAME_MAX + 1];
        memcpy(comp, p, n);
        comp[n] = 0;
        char *rest = end;
        while (*rest == '/') rest++;
        bool slash, more;
        what_follows(end, w, &slash, &more);
        bool last = !more;

        if (want_parent && last) {
            if (!S_ISDIR(cur->mode)) { vnode_put(cur); return -ENOTDIR; }
            strcpy(name_out, comp);
            if (folds_case(c) && strcmp(comp, ".") && strcmp(comp, "..") && cur->ops->lookup) {
                /* the name a Windows program means (see dir_lookup): unlink, rmdir, rename, link and mkdir act on the existing name that differs only in case */
                VNode *probe;
                if (cur->ops->lookup(cur, comp, &probe) == 0) vnode_put(probe);
                else {
                    char real[GNAME_MAX + 1];
                    int f = fold_lookup(cur, c, comp, real);
                    if (f == 0) strcpy(name_out, real);
                    else if (f == -ENOTUNIQ) { vnode_put(cur); return f; }
                }
            }
            *parent_out = cur;
            return 0;
        }
        if (!strcmp(comp, ".")) { p = rest; continue; }

        VNode *child = NULL;
        int rc;
        bool overlay_hop = false;                               /* this component is one of the overlay names, looked up in the real root */
        if (!strcmp(comp, "..")) {
            if (jailed && cur == root) {                        /* the top of a Linux root is its own parent */
                vnode_get(cur);
                child = cur;
                rc = 0;
            } else {
                for (;;) {                                      /* out of every mount whose root this is, a bind mount's too (/usr/.. is /) */
                    Mount *up = cur->mount && cur == cur->mount->root && cur->mount->covered ? cur->mount : bind_at(cur);
                    if (!up) break;
                    VNode *cv = up->covered;
                    vnode_get(cv);
                    vnode_put(cur);
                    cur = cv;
                }
                rc = dir_lookup(cur, c, "..", &child);
                if (!rc && jailed && child == g_root) {         /* up and out of an overlay directory (/tmp/..): the real root reads as the Linux root */
                    vnode_put(child);
                    child = root;
                    vnode_get(child);
                }
            }
        } else {
            if (jailed && cur == root && is_overlay(comp)) {
                VNode *probe;
                if (dir_lookup(g_root, c, comp, &probe) == 0) { /* the real root has this name: the walk continues there */
                    vnode_put(probe);
                    vnode_get(g_root);
                    vnode_put(cur);
                    cur = g_root;
                    overlay_hop = true;
                }
            } else if (linux_one_tree && cur == g_root && is_shared_place(comp)) {
                overlay_hop = true;                             /* the link is followed even where a link itself is asked for (lstat, readlink): the directory is the name */
            }
            rc = dir_lookup(cur, c, comp, &child);
        }
        if (rc) { vnode_put(cur); return rc; }
        while (child->mounted) {
            VNode *m = child->mounted;
            vnode_get(m);
            vnode_put(child);
            child = m;
        }

        /* An overlay name is the real directory, never a link to it: the real /tmp is a symbolic link (to /BambooForest), which a Linux program must not see, or it reads
         * the link and then cannot find the target in its own tree (SQLite resolves every component of a path that way and could not create a database in /tmp). */
        if (S_ISLNK(child->mode) && (!last || slash || !(flags & LOOKUP_NOFOLLOW) || overlay_hop)) {
            if (++links > WALK_LINKS) { vnode_put(child); vnode_put(cur); return -ELOOP; }
            /* The target is walked next. What followed the link (slashes included: "link/" must lead to a directory) waits in pend; with nothing after the link
             * its text is not needed any more and its buffer goes back. The link's size says how long its target is, so a short one goes into a small buffer;
             * a size that understated it shows as a full buffer, and the target is read again into a page. */
            if (!*end) { walk_free(w, w->seg); w->seg = NULL; }
            char *t = walk_buf(w, (size_t)child->size + 1);
            ssize_t tn = t ? read_target(child, t, walk_cap(w, t)) : -ENOMEM;
            if (tn == -ENAMETOOLONG && walk_cap(w, t) < PATH_MAX) {
                walk_free(w, t);
                t = kmalloc(PATH_MAX);
                tn = t ? read_target(child, t, PATH_MAX) : -ENOMEM;
            }
            vnode_put(child);
            if (tn < 0) { if (t) walk_free(w, t); vnode_put(cur); return (int)tn; }
            if (w->seg) {
                w->pend[w->np].buf = w->seg;
                w->pend[w->np].at = end;
                w->np++;
            }
            w->seg = t;
            if (t[0] == '/') {
                vnode_put(cur);
                cur = root;
                vnode_get(cur);
            }
            p = w->seg;
            continue;
        }

        vnode_put(cur);
        cur = child;
        p = rest;
        if ((!last || slash) && !S_ISDIR(cur->mode)) { vnode_put(cur); return -ENOTDIR; }
    }

    if ((flags & LOOKUP_DIR) && !S_ISDIR(cur->mode)) { vnode_put(cur); return -ENOTDIR; }
    *node_out = cur;
    return 0;
}

/* root: where "/" is for this lookup (exec names the root the new program will have); NULL means the caller's own, see root_for. */
int vfs_lookup_root(VNode *root, const char *path, VNode *cwd, const Cred *c, int flags, VNode **out) {
    mutex_lock(&g_ns);
    int rc = resolve(root, path, cwd, c, flags, false, out, NULL, NULL);
    mutex_unlock(&g_ns);
    return rc;
}

int vfs_lookup(const char *path, VNode *cwd, const Cred *c, int flags, VNode **out) {
    return vfs_lookup_root(NULL, path, cwd, c, flags, out);
}

static int lookup_parent_root(VNode *root, const char *path, VNode *cwd, const Cred *c, VNode **dir, char *name) {
    mutex_lock(&g_ns);
    int rc = resolve(root, path, cwd, c, 0, true, NULL, dir, name);
    mutex_unlock(&g_ns);
    return rc;
}

int vfs_lookup_parent(const char *path, VNode *cwd, const Cred *c, VNode **dir, char *name) {
    return lookup_parent_root(NULL, path, cwd, c, dir, name);
}

/* ------------------------------------------------------------------ open files */

File *file_new(VNode *v, int flags, const FileOps *fops, void *priv) {
    File *f = kzalloc(sizeof *f);
    if (!f) return NULL;
    __atomic_fetch_add(&g_nfiles, 1, __ATOMIC_RELAXED);
    f->vn = v;
    f->flags = flags;
    f->refs = 1;
    f->fops = fops;
    f->priv = priv;
    return f;
}

/* Write access and running programs, the rule of open(2), truncate(2) and execve(2) (ETXTBSY): VNode.writecount > 0 counts the open files that may write the file (and
 * the shared writable mappings that keep one of them), < 0 the address spaces that run it as their program (AddrSpace.exe_deny, kernel/sys/exec.c). With the page cache a
 * running program's pages come from its file as they are touched (docs/PAGECACHE.md), so the file must not change under it. */
int vfs_get_write_access(VNode *v) {
    u64 fl = irq_save();
    int rc = v->writecount < 0 ? -ETXTBSY : 0;
    if (!rc) v->writecount++;
    irq_restore(fl);
    return rc;
}

void vfs_put_write_access(VNode *v) {
    u64 fl = irq_save();
    if (v->writecount > 0) v->writecount--;
    irq_restore(fl);
}

int vfs_deny_write_access(VNode *v) {
    u64 fl = irq_save();
    int rc = v->writecount > 0 ? -ETXTBSY : 0;
    if (!rc) v->writecount--;
    irq_restore(fl);
    return rc;
}

void vfs_allow_write_access(VNode *v) {
    u64 fl = irq_save();
    if (v->writecount < 0) v->writecount++;
    irq_restore(fl);
}

void file_get(File *f) {
    u64 fl = irq_save();
    __atomic_add_fetch(&f->refs, 1, __ATOMIC_ACQ_REL);
    irq_restore(fl);
}

void file_put(File *f) {
    if (!f) return;
    u64 fl = irq_save();
    int r = __atomic_sub_fetch(&f->refs, 1, __ATOMIC_ACQ_REL);
    irq_restore(fl);
    if (r > 0) return;
    filelock_released(f);                                            /* its open-file locks (flock, F_OFD_SETLK) go with it (kernel/fs/filelock.c) */
    if (f->poll_watch) pollq_file_released(f);                       /* an epoll set watching this file lets go of it before it goes */
    if (f->fops && f->fops->close) f->fops->close(f);
    else if (f->vn && f->vn->ops && f->vn->ops->closed) f->vn->ops->closed(f->vn, f);
    if (f->writer && f->vn) vfs_put_write_access(f->vn);
    if (f->vn) vnode_put(f->vn);
    kfree(f->path);
    __atomic_fetch_sub(&g_nfiles, 1, __ATOMIC_RELAXED);
    kfree(f);
}

void file_set_path(File *f, const char *abs_path) {
    size_t n = strlen(abs_path) + 1;
    char *copy = kmalloc(n);
    if (!copy) return;                              /* /proc/<pid>/fd then shows a generic name: not worth failing an open for */
    memcpy(copy, abs_path, n);
    u64 fl = irq_save();
    char *old = f->path;
    f->path = copy;
    irq_restore(fl);
    kfree(old);
}

int vfs_open(const char *path, int flags, u32 mode, const Cred *c, VNode *cwd, File **out) {
    return vfs_open_root(NULL, path, flags, mode, c, cwd, out);
}

/* open(2): O_CREAT without O_EXCL through a symbolic link whose target does not exist creates the file the link names (`ln -s missing link; touch link` makes
 * `missing`). When the last component of path is such a link, *out gets the path to create: the link's text, a relative one taken from the link's directory,
 * through at most 8 links in a row. -ENOENT when the last component is no symbolic link (the ordinary create), -ELOOP after 8. The ShrineC session found the
 * old EEXIST on 2026-11-30. The path to create is a heap buffer of PATH_MAX bytes that the caller frees (*out is NULL on every error). */
static int dangling_target(VNode *root, const char *path, VNode *cwd, const Cred *c, char **out) {
    char *cur = kmalloc(PATH_MAX), *next = kmalloc(PATH_MAX);
    int rc = -ENOMEM;
    *out = NULL;
    if (!cur || !next) goto done;
    rc = -ENAMETOOLONG;
    if (strlcpy(cur, path, PATH_MAX) >= PATH_MAX) goto done;
    for (int hops = 0; ; hops++) {
        VNode *l = NULL;
        if (vfs_lookup_root(root, cur, cwd, c, LOOKUP_NOFOLLOW, &l) != 0) break;      /* the last name is not there: create it under this path */
        if (!S_ISLNK(l->mode)) { vnode_put(l); if (!hops) { rc = -ENOENT; goto done; } break; }   /* (the name exists: the create below says EEXIST) */
        if (hops >= 8) { vnode_put(l); rc = -ELOOP; goto done; }
        ssize_t n = read_target(l, next, PATH_MAX);
        vnode_put(l);
        if (n < 0) { rc = (int)n; goto done; }
        char *slash = next[0] != '/' ? strrchr(cur, '/') : NULL;     /* a relative target is taken from the directory that holds the link */
        if (slash) {
            size_t dn = (size_t)(slash - cur) + 1;
            if (dn + (size_t)n >= PATH_MAX) { rc = -ENAMETOOLONG; goto done; }
            memmove(next + dn, next, (size_t)n + 1);
            memcpy(next, cur, dn);
        }
        char *t = cur;                                                  /* the new path is the current one; the old buffer takes the next target */
        cur = next;
        next = t;
        if (hops == 0 && strcmp(cur, path) == 0) { rc = -ELOOP; goto done; }
    }
    rc = strcmp(cur, path) == 0 ? -ENOENT : 0;
    if (rc == 0) { *out = cur; cur = NULL; }
done:
    kfree(cur);
    kfree(next);
    return rc;
}

/* A final symbolic link is not followed with O_NOFOLLOW (ELOOP below), nor with O_CREAT|O_EXCL: POSIX makes a name that is a symbolic link EEXIST "regardless of
 * the contents of the symbolic link", so a dangling link's target is not created, and a link that could not be followed (a loop, a name longer than GNAME_MAX, a
 * path through a file) is EEXIST too, not the error of following it. Linux answers the same (tests/linux/src/vfs_edges.c); the ext4 agent found the old
 * difference on 2026-11-30. */
int vfs_open_root(VNode *root, const char *path, int flags, u32 mode, const Cred *c, VNode *cwd, File **out) {
    VNode *v = NULL;
    bool exclusive = (flags & O_CREAT) && (flags & O_EXCL), created = false;
    int rc = vfs_lookup_root(root, path, cwd, c, ((flags & O_NOFOLLOW) || exclusive) ? LOOKUP_NOFOLLOW : 0, &v);

    if (rc == -ENOENT && (flags & O_CREAT)) {
        VNode *dir;
        char name[GNAME_MAX + 1];
        char *made = NULL;
        if (!(flags & (O_EXCL | O_NOFOLLOW))) {                       /* a dangling symbolic link: create the file it names (with either flag the lookup found the link itself) */
            int d = dangling_target(root, path, cwd, c, &made);
            if (d != 0 && d != -ENOENT) return d;
        }
        rc = lookup_parent_root(root, made ? made : path, cwd, c, &dir, name);
        kfree(made);
        if (rc) return rc;
        rc = vfs_access(dir, c, W_OK | X_OK);
        if (rc == 0 && !dir->ops->create) rc = -EPERM;
        if (rc == 0) {
            mutex_lock(&g_ns);
            rc = dir->ops->create(dir, name, S_IFREG | (mode & 07777), &v);
            mutex_unlock(&g_ns);
        }
        if (rc == 0 && c && !fs_owns_ids(v)) { v->uid = c->uid; v->gid = c->gid; }
        created = rc == 0;
        vnode_put(dir);
    } else if (rc == 0 && exclusive) {
        vnode_put(v);
        return -EEXIST;
    }
    if (rc) return rc;

    /* The open that creates a file has the access it asked for, whatever mode the file was given (POSIX open: the mode applies to later opens): `open(p,
     * O_CREAT|O_RDWR, 0444)` returns a descriptor that writes, and only the next open for writing is refused. Until 2026-12-08 the creating open was refused too
     * (EACCES for a file it had just made), which Git meets with its read-only object files; winrun kept a workaround. */
    int want = ((flags & O_ACCMODE) == O_RDONLY) ? R_OK : ((flags & O_ACCMODE) == O_WRONLY) ? W_OK : (R_OK | W_OK);
    if (flags & O_TRUNC) want |= W_OK;
    if (!created && vfs_access(v, c, want)) { vnode_put(v); return -EACCES; }
    if (S_ISDIR(v->mode) && (flags & O_ACCMODE) != O_RDONLY) { vnode_put(v); return -EISDIR; }
    if ((flags & O_DIRECTORY) && !S_ISDIR(v->mode)) { vnode_put(v); return -ENOTDIR; }
    if (S_ISLNK(v->mode)) { vnode_put(v); return -ELOOP; }
    bool writer = S_ISREG(v->mode) && (flags & O_ACCMODE) != O_RDONLY;   /* write access is held for the file's life; for O_TRUNC alone only during the truncation */
    if ((writer || ((flags & O_TRUNC) && S_ISREG(v->mode))) && vfs_get_write_access(v)) { vnode_put(v); return -ETXTBSY; }     /* a running program's file */
    if ((flags & O_TRUNC) && S_ISREG(v->mode) && v->ops->truncate) {
        mutex_lock(&v->wlock);                                          /* not in the middle of another opener's write (write_at) */
        if (!v->ops->truncate(v, 0)) pagecache_truncated(v, 0);
        mutex_unlock(&v->wlock);
    }
    if (!writer && (flags & O_TRUNC) && S_ISREG(v->mode)) vfs_put_write_access(v);

    if (S_ISFIFO(v->mode)) return fifo_open(v, flags, out);           /* a named pipe: its opens meet in one pipe (kernel/fs/pipe.c) */
    File *f = file_new(v, flags, NULL, NULL);
    if (!f) { if (writer) vfs_put_write_access(v); vnode_put(v); return -ENOMEM; }
    f->writer = writer;
    if (v->ops->opened) v->ops->opened(v, f);
    *out = f;
    return 0;
}

ssize_t vfs_read(File *f, void *buf, size_t n) {
    if ((f->flags & O_ACCMODE) == O_WRONLY) return -EBADF;
    if (f->fops && f->fops->read) return f->fops->read(f, buf, n);
    VNode *v = f->vn;
    if (S_ISDIR(v->mode)) return -EISDIR;
    if (!v->ops->read) return -EINVAL;
    ssize_t r = v->ops->read(v, f, buf, n, f->off);
    if (r > 0 && (S_ISREG(v->mode) || S_ISBLK(v->mode))) f->off += (u64)r;
    return r;
}

/* pread(2): the file system's read at off; f->off is not looked at. */
ssize_t vfs_pread(File *f, void *buf, size_t n, u64 off) {
    if ((f->flags & O_ACCMODE) == O_WRONLY) return -EBADF;
    VNode *v = f->vn;
    if (f->fops || !v || !S_ISREG(v->mode)) return -ESPIPE;
    if (!v->ops->read) return -EINVAL;
    return v->ops->read(v, f, buf, n, off);
}

/* A write at *at, which moves past what was written; with O_APPEND at the end of the file instead. For a regular file the vnode's write lock covers taking the
 * offset, the file system's write and the page cache's copy of it: two appenders (two shells' `>>`, two threads' logs) each get an end of the file of their own
 * instead of both writing at the old one, two threads that write through one descriptor get one position each, and the cached pages end with the bytes the
 * file system has. Until 2026-12-01 the offset of an append was taken outside every lock and the page cache was told after the file system's lock was released
 * (the ext4 review, F7 and F14: in QEMU a second appender overwrote one 1.5 KB line of 800). */
static ssize_t write_at(File *f, const void *buf, size_t n, u64 *at) {
    VNode *v = f->vn;
    if (S_ISDIR(v->mode)) return -EISDIR;
    if (!v->ops->write) return -EINVAL;
    bool reg = S_ISREG(v->mode);
    if (reg) mutex_lock(&v->wlock);
    if ((f->flags & O_APPEND) && reg) *at = v->size;
    u64 pos = *at;
    ssize_t r = v->ops->write(v, f, buf, n, pos);
    if (r > 0 && v->pcache) pagecache_wrote(v, pos, buf, (size_t)r);   /* mapped pages of the file show the new bytes (kernel/mm/pagecache.c) */
    if (r > 0 && (reg || S_ISBLK(v->mode))) *at = pos + (u64)r;
    if (reg) mutex_unlock(&v->wlock);
    return r;
}

ssize_t vfs_write(File *f, const void *buf, size_t n) {
    if ((f->flags & O_ACCMODE) == O_RDONLY) return -EBADF;
    if (f->fops && f->fops->write) return f->fops->write(f, buf, n);
    return write_at(f, buf, n, &f->off);
}

/* pwrite(2): at off, f->off untouched. */
ssize_t vfs_pwrite(File *f, const void *buf, size_t n, u64 off) {
    if ((f->flags & O_ACCMODE) == O_RDONLY) return -EBADF;
    if (f->fops || !f->vn || !S_ISREG(f->vn->mode)) return -ESPIPE;
    return write_at(f, buf, n, &off);
}

s64 vfs_lseek(File *f, s64 off, int whence) {
    VNode *v = f->vn;
    if (f->fops || S_ISCHR(v->mode) || S_ISFIFO(v->mode)) return -ESPIPE;
    s64 base;
    switch (whence) {
    case SEEK_SET: base = 0; break;
    case SEEK_CUR: base = (s64)f->off; break;
    case SEEK_END: base = (s64)v->size; break;
    default: return -EINVAL;
    }
    if (off > 0 && base > INT64_MAX - off) return -EINVAL;              /* base + off would not fit */
    if (base + off < 0) return -EINVAL;
    f->off = (u64)(base + off);
    return (s64)f->off;
}

int vfs_ioctl(File *f, unsigned long req, void *arg) {
    if (f->fops && f->fops->ioctl) return f->fops->ioctl(f, req, arg);
    if (f->vn->ops->ioctl) return f->vn->ops->ioctl(f->vn, f, req, arg);
    return -ENOTTY;
}

int vfs_poll(File *f) {
    if (f->fops) return f->fops->poll ? f->fops->poll(f) : (POLLIN | POLLOUT);
    if (f->vn && f->vn->ops && f->vn->ops->poll) return f->vn->ops->poll(f->vn, f);
    return POLLIN | POLLOUT;
}

WaitQueue *vfs_pollwq(File *f) {
    if (f->fops) return f->fops->pollwq ? f->fops->pollwq(f) : NULL;
    if (f->vn && f->vn->ops && f->vn->ops->pollwq) return f->vn->ops->pollwq(f->vn, f);
    return NULL;
}

int vfs_ftruncate(File *f, u64 size) {
    if ((f->flags & O_ACCMODE) == O_RDONLY) return -EBADF;
    if (!S_ISREG(f->vn->mode) || !f->vn->ops->truncate) return -EINVAL;
    mutex_lock(&f->vn->wlock);                                      /* not in the middle of a write (write_at) */
    int rc = f->vn->ops->truncate(f->vn, size);
    if (!rc) pagecache_truncated(f->vn, size);
    mutex_unlock(&f->vn->wlock);
    return rc;
}

int vfs_readdir(File *f, struct gdirent *out) {
    VNode *v = f->vn;
    if (!S_ISDIR(v->mode)) return -ENOTDIR;
    DirEntry de;
    de.next = 0;
    u64 idx = f->off;
    if (idx == 0) {
        strcpy(de.name, ".");
        de.ino = v->ino;
        de.type = DT_DIR;
    } else if (idx == 1) {
        strcpy(de.name, "..");
        de.ino = v->ino;
        de.type = DT_DIR;
        VNode *p = NULL;
        if (v->ops->lookup && v->ops->lookup(v, "..", &p) == 0) { de.ino = p->ino; vnode_put(p); }
    } else {
        if (!v->ops->readdir) return 0;
        int rc = v->ops->readdir(v, idx - 2, &de);
        if (rc <= 0) return rc;
        idx = de.next ? de.next + 1 : idx;                   /* f->off ends up at idx + 1: the filesystem's own cookie, or the next index */
    }
    memset(out, 0, sizeof *out);
    out->d_ino = de.ino;
    out->d_type = de.type;
    out->d_namlen = (u32)strlen(de.name);
    strlcpy(out->d_name, de.name, sizeof out->d_name);
    /* The listing agrees with lstat: a Linux process in the real root sees the shared places (/tmp, /home) as the directories they lead to (is_shared_place,
     * the rule resolve() follows), so getdents says DT_DIR for them as well; native processes keep seeing the links. (The review of 2026-12-01, F14.) */
    Task *t = current;
    if (out->d_type == DT_LNK && v == g_root && t && t->proc && t->proc->abi == ABI_LINUX && (!t->proc->root || t->proc->root == g_root) &&
        is_shared_place(out->d_name))
        out->d_type = DT_DIR;
    f->off = idx + 1;
    return 1;
}

/* ------------------------------------------------------------------ namespace operations */

int vfs_stat(const char *path, VNode *cwd, const Cred *c, int flags, struct gstat *st) {
    VNode *v;
    int rc = vfs_lookup(path, cwd, c, flags, &v);
    if (rc) return rc;
    vnode_stat(v, st);
    vnode_put(v);
    return 0;
}

static int parent_for_modify(const char *path, VNode *cwd, const Cred *c, VNode **dir, char *name) {
    int rc = vfs_lookup_parent(path, cwd, c, dir, name);
    if (rc) return rc;
    if (!strcmp(name, ".") || !strcmp(name, "..")) { vnode_put(*dir); return -EINVAL; }
    rc = vfs_access(*dir, c, W_OK | X_OK);
    if (rc) vnode_put(*dir);
    return rc;
}

/* A sticky directory (/BambooForest, /Netherworld: mode 1777) lets everyone create entries but only an entry's owner,
 * the directory's owner or root remove or rename them. */
static int sticky_check(VNode *dir, const char *name, const Cred *c) {
    if (!c || c->uid == 0 || !(dir->mode & S_ISVTX) || !dir->ops->lookup) return 0;
    VNode *child;
    if (dir->ops->lookup(dir, name, &child) != 0) return 0;         /* nothing there: let the operation report that */
    int rc = (c->uid == child->uid || c->uid == dir->uid) ? 0 : -EPERM;
    vnode_put(child);
    return rc;
}

/* Like Linux, report EEXIST for a name that is already there before complaining about write access to its parent. */
static int exists_check(const char *path, VNode *cwd, const Cred *c) {
    VNode *v;
    if (vfs_lookup(path, cwd, c, LOOKUP_NOFOLLOW, &v) != 0) return 0;
    vnode_put(v);
    return -EEXIST;
}

int vfs_mkdir(const char *path, u32 mode, const Cred *c, VNode *cwd) {
    VNode *dir, *nv = NULL;
    char name[GNAME_MAX + 1];
    int rc = exists_check(path, cwd, c);
    if (rc) return rc;
    rc = parent_for_modify(path, cwd, c, &dir, name);
    if (rc) return rc;
    if (!dir->ops->mkdir) { vnode_put(dir); return -EPERM; }
    mutex_lock(&g_ns);
    rc = dir->ops->mkdir(dir, name, S_IFDIR | (mode & 07777), &nv);
    mutex_unlock(&g_ns);
    if (rc == 0) {
        if (c && !fs_owns_ids(nv)) { nv->uid = c->uid; nv->gid = c->gid; }
        vnode_put(nv);
    }
    vnode_put(dir);
    return rc;
}

int vfs_unlink(const char *path, const Cred *c, VNode *cwd) {
    VNode *dir;
    char name[GNAME_MAX + 1];
    int rc = parent_for_modify(path, cwd, c, &dir, name);
    if (rc) return rc;
    if ((rc = sticky_check(dir, name, c))) { vnode_put(dir); return rc; }
    mutex_lock(&g_ns);
    rc = dir->ops->unlink ? dir->ops->unlink(dir, name) : -EPERM;
    mutex_unlock(&g_ns);
    vnode_put(dir);
    return rc;
}

int vfs_rmdir(const char *path, const Cred *c, VNode *cwd) {
    VNode *dir;
    char name[GNAME_MAX + 1];
    int rc = parent_for_modify(path, cwd, c, &dir, name);
    if (rc) return rc;
    if ((rc = sticky_check(dir, name, c))) { vnode_put(dir); return rc; }
    mutex_lock(&g_ns);
    rc = dir->ops->rmdir ? dir->ops->rmdir(dir, name) : -EPERM;
    mutex_unlock(&g_ns);
    vnode_put(dir);
    return rc;
}

int vfs_rename(const char *from, const char *to, const Cred *c, VNode *cwd) {
    VNode *od, *nd;
    char on[GNAME_MAX + 1], nn[GNAME_MAX + 1];
    int rc = parent_for_modify(from, cwd, c, &od, on);
    if (rc) return rc;
    rc = parent_for_modify(to, cwd, c, &nd, nn);
    if (rc) { vnode_put(od); return rc; }
    if ((rc = sticky_check(od, on, c)) || (rc = sticky_check(nd, nn, c))) { vnode_put(od); vnode_put(nd); return rc; }
    if (od->mount != nd->mount) rc = -EXDEV;
    else {
        mutex_lock(&g_ns);
        rc = od->ops->rename ? od->ops->rename(od, on, nd, nn) : -EPERM;
        mutex_unlock(&g_ns);
    }
    vnode_put(od);
    vnode_put(nd);
    return rc;
}

int vfs_symlink(const char *target, const char *path, const Cred *c, VNode *cwd) {
    VNode *dir, *nv = NULL;
    char name[GNAME_MAX + 1];
    int rc = exists_check(path, cwd, c);
    if (rc) return rc;
    rc = parent_for_modify(path, cwd, c, &dir, name);
    if (rc) return rc;
    mutex_lock(&g_ns);
    rc = dir->ops->symlink ? dir->ops->symlink(dir, name, target, &nv) : -EPERM;
    mutex_unlock(&g_ns);
    if (rc == 0) {
        if (c) { nv->uid = c->uid; nv->gid = c->gid; }
        vnode_put(nv);
    }
    vnode_put(dir);
    return rc;
}

/* link(2) and linkat(2): a second name for an existing file. from is looked up from fromdir and to from todir (the working directory, or linkat's two directory
 * descriptors; until 2026-12-08 linkat with two different ones answered ENOSYS). A final symbolic link of from is linked itself, as link(2) does, unless follow
 * (linkat's AT_SYMLINK_FOLLOW, which until 2026-12-08 was accepted and ignored): then the file it leads to gets the new name, and a dangling link is ENOENT.
 * The checks come in Linux's order (tests/linux/src/vfs_edges.c): the old name; the new name's directory (ENOENT, ENOTDIR) and the new name itself (EEXIST); the
 * mount (EXDEV); the owner rule below (EPERM); write access to the new name's directory (EACCES); and only then a directory as the old name (EPERM), so
 * `link dir existing` is EEXIST and `link dir missing/x` ENOENT. (Until 2026-12-01 the directory came first; the ext4 agent found the difference.) */
int vfs_link(VNode *fromdir, const char *from, VNode *todir, const char *to, const Cred *c, bool follow) {
    VNode *v, *dir;
    char name[GNAME_MAX + 1];
    int rc = vfs_lookup(from, fromdir, c, follow ? 0 : LOOKUP_NOFOLLOW, &v);
    if (rc) return rc;
    if ((rc = exists_check(to, todir, c)) || (rc = vfs_lookup_parent(to, todir, c, &dir, name))) { vnode_put(v); return rc; }
    if (!strcmp(name, ".") || !strcmp(name, ".."))
        rc = -EEXIST;                                                   /* (they always exist: exists_check has normally said so) */
    else if (dir->mount != v->mount)
        rc = -EXDEV;
    /* Like Linux's protected_hardlinks: nobody collects links to files they could not already read and write themselves, or to
     * set-user-id programs (a link would keep an old vulnerable copy alive after the owner replaced it). */
    else if (c && c->uid != 0 && c->uid != v->uid && ((v->mode & (S_ISUID | S_ISGID)) || vfs_access(v, c, R_OK | W_OK)))
        rc = -EPERM;
    else if ((rc = vfs_access(dir, c, W_OK | X_OK)) == 0 && S_ISDIR(v->mode))
        rc = -EPERM;
    if (rc == 0) {
        mutex_lock(&g_ns);
        rc = dir->ops->link ? dir->ops->link(dir, name, v) : -EPERM;
        mutex_unlock(&g_ns);
        if (rc == 0) v->ctime = time_now_sec();
    }
    vnode_put(dir);
    vnode_put(v);
    return rc;
}

ssize_t vfs_readlink(const char *path, char *buf, size_t n, VNode *cwd, const Cred *c) {
    VNode *v;
    int rc = vfs_lookup(path, cwd, c, LOOKUP_NOFOLLOW, &v);
    if (rc) return rc;
    ssize_t r = (S_ISLNK(v->mode) && v->ops->readlink) ? v->ops->readlink(v, buf, n) : -EINVAL;
    vnode_put(v);
    return r;
}

int vfs_truncate(const char *path, u64 size, const Cred *c, VNode *cwd) {
    VNode *v;
    int rc = vfs_lookup(path, cwd, c, 0, &v);
    if (rc) return rc;
    if (S_ISDIR(v->mode)) rc = -EISDIR;
    else if (vfs_access(v, c, W_OK)) rc = -EACCES;
    else if (vfs_get_write_access(v)) rc = -ETXTBSY;                  /* truncate(2): a running program's file */
    else {
        bool reg = S_ISREG(v->mode);
        if (reg) mutex_lock(&v->wlock);                                 /* not in the middle of a write (write_at) */
        rc = v->ops->truncate ? v->ops->truncate(v, size) : -EINVAL;
        if (!rc) pagecache_truncated(v, size);
        if (reg) mutex_unlock(&v->wlock);
        vfs_put_write_access(v);
    }
    vnode_put(v);
    return rc;
}

int vfs_chmod(const char *path, u32 mode, const Cred *c, VNode *cwd) {
    VNode *v;
    int rc = vfs_lookup(path, cwd, c, 0, &v);
    if (rc) return rc;
    if (c && c->uid != 0 && c->uid != v->uid) rc = -EPERM;
    else {
        u32 nm = (v->mode & S_IFMT) | (mode & 07777);
        rc = v->ops->chmod ? v->ops->chmod(v, nm) : 0;      /* a filesystem may refuse (FAT cannot store most modes) */
        if (rc == 0) {
            v->mode = nm;
            v->ctime = time_now_sec();
        }
    }
    vnode_put(v);
    return rc;
}

/* POSIX chown(2) and Linux: root may change both ids; the owner of the file may "change" the owner to itself (nothing changes) and give the file to a group it belongs to; nobody
 * else may do anything (2026-11-29: a non-root user's chown of its own file to its own ids failed with EPERM, which Python's os.chown(path, os.getuid(), os.getgid()) showed on the
 * real machine). */
bool vfs_chown_allowed(const Cred *c, const VNode *v, u32 uid, u32 gid) {
    if (!c || c->uid == 0) return true;
    if (c->uid != v->uid) return false;
    if (uid != (u32)-1 && uid != v->uid) return false;
    if (gid != (u32)-1 && gid != v->gid && !cred_in_group(c, gid)) return false;
    return true;
}

int vfs_chown(const char *path, u32 uid, u32 gid, const Cred *c, VNode *cwd) {
    VNode *v;
    int rc = vfs_lookup(path, cwd, c, 0, &v);
    if (rc) return rc;
    if (!vfs_chown_allowed(c, v, uid, gid)) rc = -EPERM;
    else {
        u32 nu = uid != (u32)-1 ? uid : v->uid, ng = gid != (u32)-1 ? gid : v->gid;
        rc = v->ops->chown ? v->ops->chown(v, nu, ng) : 0;
        if (rc == 0) {
            v->uid = nu;
            v->gid = ng;
            v->ctime = time_now_sec();
        }
    }
    vnode_put(v);
    return rc;
}

/* ------------------------------------------------------------------ kernel conveniences */

int vfs_read_file(const char *path, void **data, size_t *size) {
    File *f;
    int rc = vfs_open(path, O_RDONLY, 0, NULL, NULL, &f);
    if (rc) return rc;
    if (f->vn->size > (64UL << 20)) { file_put(f); return -EFBIG; }     /* the kernel reads whole files into memory: configuration, not disk images */
    size_t cap = f->vn->size ? f->vn->size : 4096, len = 0;
    u8 *buf = kmalloc(cap + 1);
    if (!buf) { file_put(f); return -ENOMEM; }
    for (;;) {
        if (len == cap) {
            cap *= 2;
            u8 *nb = krealloc(buf, cap + 1);
            if (!nb) { kfree(buf); file_put(f); return -ENOMEM; }
            buf = nb;
        }
        ssize_t r = vfs_read(f, buf + len, cap - len);
        if (r < 0) { kfree(buf); file_put(f); return (int)r; }
        if (r == 0) break;
        len += (size_t)r;
    }
    buf[len] = 0;
    file_put(f);
    *data = buf;
    *size = len;
    return 0;
}

int vfs_write_file(const char *path, const void *data, size_t size, u32 mode) {
    File *f;
    int rc = vfs_open(path, O_WRONLY | O_CREAT | O_TRUNC, mode, NULL, NULL, &f);
    if (rc) return rc;
    ssize_t w = size ? vfs_write(f, data, size) : 0;
    file_put(f);
    return w < 0 ? (int)w : 0;
}

int vfs_mkdir_p(const char *path, u32 mode) {
    if (!*path) return -ENOENT;
    if (strnlen(path, PATH_MAX) >= PATH_MAX) return -ENAMETOOLONG;
    char *buf = kmalloc(PATH_MAX);                                      /* (not on the kernel stack: PATH_MAX is 4096) */
    if (!buf) return -ENOMEM;
    strcpy(buf, path);
    int rc = 0;
    for (char *p = buf + 1; ; p++) {
        if (*p == '/' || *p == 0) {
            char save = *p;
            *p = 0;
            rc = vfs_mkdir(buf, mode, NULL, NULL);
            if (rc && rc != -EEXIST) break;
            rc = 0;
            *p = save;
            if (!save) break;
        }
    }
    kfree(buf);
    return rc;
}

void vfs_init(void) {
    mutex_init(&g_ns);
    vfs_register_fs(&g_tmpfs_type);
    vfs_register_fs(&g_devfs_type);
    vfs_register_fs(&g_procfs_type);
    vfs_register_fs(&g_fat32_type);
}
