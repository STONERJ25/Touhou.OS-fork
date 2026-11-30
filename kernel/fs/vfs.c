/* VFS core: vnode lifetime, path resolution with mounts and symlinks, permission checks, open files. */
#include "vfs.h"
#include "kernel.h"
#include "mm.h"
#include "cpu.h"
#include "arch.h"
#include "initcall.h"
#include "process.h"
#include "pagecache.h"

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
    v->refs = 1;
    v->nlink = 1;
    v->atime = v->mtime = v->ctime = time_now_sec();
    return v;
}

void vnode_get(VNode *v) {
    u64 f = irq_save();
    v->refs++;
    irq_restore(f);
}

void vnode_put(VNode *v) {
    if (!v) return;
    u64 f = irq_save();
    int r = --v->refs;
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

/* /proc/vnodes: one line per live vnode with the call chain that made it (symbols from the kernel's own table). */
static size_t gen_vnodes(char *b, size_t cap) {
    size_t n = 0;
    u64 lf = irq_save();
    for (VNode *v = g_vnode_ledger; v && n + 200 < cap; v = v->dbg_next) {
        n += (size_t)snprintf(b + n, cap - n, "%p ino=%lu mode=%o refs=%d nlink=%u size=%lu <-", (void *)v, (unsigned long)v->ino, v->mode, v->refs, v->nlink,
                              (unsigned long)v->size);
        for (int i = 0; i < 4 && v->alloc_ip[i]; i++) {
            u64 off = 0;
            const char *s = ksym_lookup(v->alloc_ip[i], &off);
            n += (size_t)snprintf(b + n, cap - n, " %s+%#lx", s ? s : "?", (unsigned long)off);
        }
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
    bool in_group = c->gid == v->gid;
    for (u32 i = 0; i < c->ngroups && !in_group; i++) in_group = c->groups[i] == v->gid;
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

int vfs_mount_opts(const char *fstype, const char *source, const char *target, u32 flags, const char *opts) {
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
        if (m->root->refs > 1 || (m->type->busy && m->type->busy(m))) { mutex_unlock(&g_ns); return -EBUSY; }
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
    strlcpy(target, g_mounts[idx]->target, tn);
    strlcpy(type, g_mounts[idx]->type->name, yn);
    strlcpy(source, g_mounts[idx]->source, sn);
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

static int dir_lookup(VNode *dir, const Cred *c, const char *name, VNode **out) {
    if (!S_ISDIR(dir->mode)) return -ENOTDIR;
    int rc = vfs_access(dir, c, X_OK);
    if (rc) return rc;
    if (!dir->ops->lookup) return -ENOENT;
    return dir->ops->lookup(dir, name, out);
}

/* The names that a program inside the Linux root finds in the real root instead of in its own tree: the kernel's views of the machine, which a Linux distribution
 * expects at these places (docs/COMPAT.md, "The Linux root"). A name the real root lacks is looked up in the program's own tree after all (/run, today). */
static bool is_overlay(const char *name) {
    static const char *const names[] = { "proc", "dev", "tmp", "sys", "run" };
    for (unsigned i = 0; i < ARRAY_SIZE(names); i++)
        if (!strcmp(name, names[i])) return true;
    return false;
}

/* What "/" is for a lookup made on behalf of a process (c holds its credentials): the root of the Linux tree it runs in, or the real root. The kernel's own lookups
 * (c == NULL) always start in the real root. */
static VNode *root_for(const Cred *c) {
    Task *t = current;
    if (c && t && t->proc && t->proc->root) return t->proc->root;
    return g_root;
}

/* root is the directory "/" means (NULL: for the caller's process, see root_for). Inside a Linux root (root != g_root) three rules apply: ".." does not leave it, the
 * overlay names are looked up in the real root, and the real root, reached by going up out of such a directory, reads as the Linux root again. */
static int resolve(VNode *root, const char *path, VNode *cwd, const Cred *c, int flags, bool want_parent,
                   VNode **node_out, VNode **parent_out, char *name_out) {
    if (!path || !*path) return -ENOENT;
    char buf[PATH_MAX];
    if (strlcpy(buf, path, sizeof buf) >= sizeof buf) return -ENAMETOOLONG;
    if (!root) root = root_for(c);
    bool jailed = root != g_root;
    VNode *cur = (buf[0] == '/' || !cwd) ? root : cwd;
    if (!cur) return -ENOENT;
    vnode_get(cur);
    char *p = buf;
    int links = 0;

    for (;;) {
        while (*p == '/') p++;
        if (!*p) {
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
        bool last = *rest == 0;
        bool slash = *end == '/';

        if (want_parent && last) {
            if (!S_ISDIR(cur->mode)) { vnode_put(cur); return -ENOTDIR; }
            strcpy(name_out, comp);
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
                while (cur->mount && cur == cur->mount->root && cur->mount->covered) {
                    VNode *cv = cur->mount->covered;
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
            if (++links > 8) { vnode_put(child); vnode_put(cur); return -ELOOP; }
            char target[PATH_MAX];
            ssize_t tn = child->ops->readlink ? child->ops->readlink(child, target, sizeof target - 1) : -EINVAL;
            vnode_put(child);
            if (tn < 0) { vnode_put(cur); return (int)tn; }
            target[tn] = 0;
            char nb[PATH_MAX];
            if (strlcpy(nb, target, sizeof nb) >= sizeof nb) { vnode_put(cur); return -ENAMETOOLONG; }
            if (*rest && (strlcat(nb, "/", sizeof nb) >= sizeof nb || strlcat(nb, rest, sizeof nb) >= sizeof nb)) {
                vnode_put(cur);
                return -ENAMETOOLONG;
            }
            if (target[0] == '/') {
                vnode_put(cur);
                cur = root;
                vnode_get(cur);
            }
            strcpy(buf, nb);
            p = buf;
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
    f->refs++;
    irq_restore(fl);
}

void file_put(File *f) {
    if (!f) return;
    u64 fl = irq_save();
    int r = --f->refs;
    irq_restore(fl);
    if (r > 0) return;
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
 * old EEXIST on 2026-11-30. */
static int dangling_target(VNode *root, const char *path, VNode *cwd, const Cred *c, char *out, size_t cap) {
    char cur[PATH_MAX];
    if (strlcpy(cur, path, sizeof cur) >= sizeof cur) return -ENAMETOOLONG;
    for (int hops = 0; ; hops++) {
        VNode *l = NULL;
        if (vfs_lookup_root(root, cur, cwd, c, LOOKUP_NOFOLLOW, &l) != 0) break;      /* the last name is not there: create it under this path */
        if (!S_ISLNK(l->mode)) { vnode_put(l); if (!hops) return -ENOENT; break; }       /* (the name exists: the create below says EEXIST) */
        if (hops >= 8) { vnode_put(l); return -ELOOP; }
        char target[PATH_MAX];
        ssize_t n = l->ops->readlink ? l->ops->readlink(l, target, sizeof target - 1) : -EINVAL;
        vnode_put(l);
        if (n <= 0) return n < 0 ? (int)n : -ENOENT;
        target[n] = 0;
        char next[PATH_MAX] = "";
        if (target[0] != '/') {                                         /* relative to the directory that holds the link */
            char *slash = strrchr(cur, '/');
            if (slash) {
                size_t dn = (size_t)(slash - cur) + 1;
                if (dn >= sizeof next) return -ENAMETOOLONG;
                memcpy(next, cur, dn);
                next[dn] = 0;
            }
        }
        if (strlcat(next, target, sizeof next) >= sizeof next) return -ENAMETOOLONG;
        strcpy(cur, next);
        if (hops == 0 && strcmp(cur, path) == 0) return -ELOOP;
    }
    if (strlcpy(out, cur, cap) >= cap) return -ENAMETOOLONG;
    return strcmp(cur, path) == 0 ? -ENOENT : 0;
}

int vfs_open_root(VNode *root, const char *path, int flags, u32 mode, const Cred *c, VNode *cwd, File **out) {
    VNode *v = NULL;
    int rc = vfs_lookup_root(root, path, cwd, c, (flags & O_NOFOLLOW) ? LOOKUP_NOFOLLOW : 0, &v);

    if (rc == -ENOENT && (flags & O_CREAT)) {
        VNode *dir;
        char name[GNAME_MAX + 1];
        char made[PATH_MAX];
        const char *where = path;
        if (!(flags & (O_EXCL | O_NOFOLLOW))) {                       /* a dangling symbolic link: create the file it names (O_EXCL keeps EEXIST, O_NOFOLLOW ELOOP) */
            int d = dangling_target(root, path, cwd, c, made, sizeof made);
            if (d == 0) where = made;
            else if (d != -ENOENT) return d;
        }
        rc = lookup_parent_root(root, where, cwd, c, &dir, name);
        if (rc) return rc;
        rc = vfs_access(dir, c, W_OK | X_OK);
        if (rc == 0 && !dir->ops->create) rc = -EPERM;
        if (rc == 0) {
            mutex_lock(&g_ns);
            rc = dir->ops->create(dir, name, S_IFREG | (mode & 07777), &v);
            mutex_unlock(&g_ns);
        }
        if (rc == 0 && c && !fs_owns_ids(v)) { v->uid = c->uid; v->gid = c->gid; }
        vnode_put(dir);
    } else if (rc == 0 && (flags & O_CREAT) && (flags & O_EXCL)) {
        vnode_put(v);
        return -EEXIST;
    }
    if (rc) return rc;

    int want = ((flags & O_ACCMODE) == O_RDONLY) ? R_OK : ((flags & O_ACCMODE) == O_WRONLY) ? W_OK : (R_OK | W_OK);
    if (flags & O_TRUNC) want |= W_OK;
    if (vfs_access(v, c, want)) { vnode_put(v); return -EACCES; }
    if (S_ISDIR(v->mode) && (flags & O_ACCMODE) != O_RDONLY) { vnode_put(v); return -EISDIR; }
    if ((flags & O_DIRECTORY) && !S_ISDIR(v->mode)) { vnode_put(v); return -ENOTDIR; }
    if (S_ISLNK(v->mode)) { vnode_put(v); return -ELOOP; }
    bool writer = S_ISREG(v->mode) && (flags & O_ACCMODE) != O_RDONLY;   /* write access is held for the file's life; for O_TRUNC alone only during the truncation */
    if ((writer || ((flags & O_TRUNC) && S_ISREG(v->mode))) && vfs_get_write_access(v)) { vnode_put(v); return -ETXTBSY; }     /* a running program's file */
    if ((flags & O_TRUNC) && S_ISREG(v->mode) && v->ops->truncate && !v->ops->truncate(v, 0)) pagecache_truncated(v, 0);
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

ssize_t vfs_write(File *f, const void *buf, size_t n) {
    if ((f->flags & O_ACCMODE) == O_RDONLY) return -EBADF;
    if (f->fops && f->fops->write) return f->fops->write(f, buf, n);
    VNode *v = f->vn;
    if (S_ISDIR(v->mode)) return -EISDIR;
    if (!v->ops->write) return -EINVAL;
    if ((f->flags & O_APPEND) && S_ISREG(v->mode)) f->off = v->size;
    u64 at = f->off;
    ssize_t r = v->ops->write(v, f, buf, n, at);
    if (r > 0 && v->pcache) pagecache_wrote(v, at, buf, (size_t)r);    /* mapped pages of the file show the new bytes (kernel/mm/pagecache.c) */
    if (r > 0 && (S_ISREG(v->mode) || S_ISBLK(v->mode))) f->off += (u64)r;
    return r;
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
    int rc = f->vn->ops->truncate(f->vn, size);
    if (!rc) pagecache_truncated(f->vn, size);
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

/* link(2): a second name for an existing file. The link is to the file itself, never to what a final symlink points at. */
int vfs_link(const char *from, const char *to, const Cred *c, VNode *cwd) {
    VNode *v, *dir;
    char name[GNAME_MAX + 1];
    int rc = vfs_lookup(from, cwd, c, LOOKUP_NOFOLLOW, &v);
    if (rc) return rc;
    if (S_ISDIR(v->mode)) { vnode_put(v); return -EPERM; }
    /* Like Linux's protected_hardlinks: nobody collects links to files they could not already read and write themselves, or to
     * set-user-id programs (a link would keep an old vulnerable copy alive after the owner replaced it). */
    if (c && c->uid != 0 && c->uid != v->uid && ((v->mode & (S_ISUID | S_ISGID)) || vfs_access(v, c, R_OK | W_OK))) {
        vnode_put(v);
        return -EPERM;
    }
    if ((rc = exists_check(to, cwd, c))) { vnode_put(v); return rc; }
    if ((rc = parent_for_modify(to, cwd, c, &dir, name))) { vnode_put(v); return rc; }
    if (dir->mount != v->mount) {
        rc = -EXDEV;
    } else {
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
        rc = v->ops->truncate ? v->ops->truncate(v, size) : -EINVAL;
        vfs_put_write_access(v);
    }
    if (!rc) pagecache_truncated(v, size);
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
    char buf[PATH_MAX];
    if (strlcpy(buf, path, sizeof buf) >= sizeof buf) return -ENAMETOOLONG;
    for (char *p = buf + 1; ; p++) {
        if (*p == '/' || *p == 0) {
            char save = *p;
            *p = 0;
            int rc = vfs_mkdir(buf, mode, NULL, NULL);
            if (rc && rc != -EEXIST) return rc;
            *p = save;
            if (!save) break;
        }
    }
    return 0;
}

void vfs_init(void) {
    mutex_init(&g_ns);
    vfs_register_fs(&g_tmpfs_type);
    vfs_register_fs(&g_devfs_type);
    vfs_register_fs(&g_procfs_type);
    vfs_register_fs(&g_fat32_type);
}
