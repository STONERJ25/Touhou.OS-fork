/*
 * Virtual file system.
 *
 * Reference rules: every function that returns a VNode* or File* hands the caller one reference
 * (drop it with vnode_put / file_put). A directory entry owns one reference to the vnode it names, so a vnode
 * is freed (ops->release) once it is unlinked and nobody holds it open.
 */
#ifndef K_VFS_H
#define K_VFS_H

#include "types.h"
#include "task.h"
#include "abi.h"
#include "syscall.h"

/* Linux's limit (and POSIX's PATH_MAX as Linux gives it): a path, with its NUL, fits in 4096 bytes; a longer one is ENAMETOOLONG. It was 1024 until 2026-12-08,
 * when the path code's buffers left the 16 KiB kernel stacks for the heap (resolve, vfs_open_root, path_normalize, exec; docs/COMPAT.md). Keep it off the stack:
 * a function that needs a path buffer kmallocs it. */
#define PATH_MAX 4096

typedef struct VNode VNode;
typedef struct VNodeOps VNodeOps;
typedef struct Mount Mount;
typedef struct File File;
typedef struct FsType FsType;

/* Supplementary groups (kernel/sys/creds.c). Up to NGROUPS_INLINE live in the Cred itself, as all of them did until 2026-12-15; a longer list (the Linux
 * personality's setgroups takes Linux's NGROUPS_MAX, 65536) is a GroupList of its own on the heap, sorted, shared by reference with the processes forked since,
 * never changed once made and freed with its last holder, so a process grows by one pointer and not by 256 KiB. Readers that may meet a list go through
 * cred_groups_copy() or cred_in_group(), which take the list under irq_save: a setgroups on another thread swaps it under the same lock. */
#define NGROUPS_INLINE 16
#define NGROUPS_MAX    65536
typedef struct GroupList { u32 refs; u32 n; u32 gid[]; } GroupList;

typedef struct Cred {
    u32 uid, gid;                   /* effective user and group: what permission checks use (the real ones are Process.ruid and rgid) */
    u32 ngroups;                    /* supplementary groups: all of them in groups[] up to NGROUPS_INLINE, else all of them in `more` */
    u32 groups[NGROUPS_INLINE];
    GroupList *more;                /* a longer list (sorted; a reference of its own); NULL up to NGROUPS_INLINE */
    /* The rest of a process's credentials (credentials(7)); fork copies them with the ids, kernel/linux/ids.c and the set-id step of execve
     * (kernel/sys/exec.c) keep them. The file system ids of Linux are the effective ones here. */
    u32 suid, sgid;                 /* saved set-user-ID and set-group-ID: every execve sets them to the effective ids; an unprivileged process may go back to them */
    bool no_new_privs;              /* PR_SET_NO_NEW_PRIVS: execve grants no ids (set-id bits are not honoured); kept by fork and execve, never cleared */
    bool undumpable;                /* PR_SET_DUMPABLE 0, or after a set-id execve or a change of the effective ids: /proc/<pid> is root's (prctl(2), proc(5)) */
} Cred;

bool   cred_in_group_list(const Cred *c, u32 gid);                    /* kernel/sys/creds.c: the long list, under irq_save, by binary search */
static inline bool cred_in_group(const Cred *c, u32 gid) {
    if (c->gid == gid) return true;
    if (c->more) return cred_in_group_list(c, gid);
    for (u32 i = 0; i < c->ngroups && i < NGROUPS_INLINE; i++) if (c->groups[i] == gid) return true;
    return false;
}
/* kernel/sys/creds.c: the supplementary groups (the rest of kernel/sys/process.c's and the calls' business) */
long   cred_groups_copy(const Cred *c, u32 **out);                     /* a kmalloc'd copy (*out, NULL when there are none): how many, or -ENOMEM */
int    cred_set_groups(Cred *c, const u32 *gids, u32 n, bool sort);    /* replaces the list (a copy of GIDS; more than NGROUPS_INLINE are sorted): 0 or -ENOMEM */
void   cred_fork_groups(Cred *child, const Cred *parent);              /* fork: CHILD's Cred is a copy of PARENT's, the long list shared (under irq_save) */
void   cred_drop_groups(Cred *c);                                      /* process_free: the reference to a long list goes */

typedef struct DirEntry {
    u64 ino;
    u32 type;               /* DT_* */
    u64 next;               /* cookie that continues after this entry; 0 = the caller's cookie + 1. A filesystem whose entries can disappear
                               between two calls hands out cookies that stay valid (tmpfs: the entry's sequence number), so that
                               removing the files just listed does not make the listing skip the ones behind them. */
    char name[GNAME_MAX + 1];
} DirEntry;

struct VNode {
    u64 ino;
    u32 mode;               /* S_IF* | permission bits */
    u32 uid, gid;
    u32 nlink;
    u64 size;
    u64 atime, mtime, ctime;
    u64 rdev;
    int refs;
    const VNodeOps *ops;
    Mount *mount;
    void *priv;
    VNode *mounted;         /* root of the filesystem mounted on this directory, if any */
    struct PageCache *pcache;       /* the pages of this file that mappings share (kernel/mm/pagecache.c); NULL until a mapping needs one, and for tmpfs, whose pages are the cache */
    int writecount;                 /* > 0: open files with write access; < 0: address spaces that run this file as their program (ETXTBSY, vfs_get_write_access) */
    Mutex wlock;                    /* a regular file's writers and truncations, one at a time (vfs_write): an O_APPEND write takes its offset and writes in one step,
                                       and the page cache sees the writes in the order the file system made them */
    VNode *dbg_next, *dbg_prev;     /* the ledger of live vnodes (/proc/vnodes): where each one was made, for finding leaks */
    u64 alloc_ip[4];
};

struct VNodeOps {
    /* data */
    ssize_t (*read)(VNode *v, File *f, void *buf, size_t n, u64 off);
    ssize_t (*write)(VNode *v, File *f, const void *buf, size_t n, u64 off);
    int     (*truncate)(VNode *v, u64 size);
    int     (*ioctl)(VNode *v, File *f, unsigned long req, void *arg);
    int     (*mmap_phys)(VNode *v, u64 off, paddr_t *phys);          /* device memory that user space may map */
    int     (*cache_page)(VNode *v, u64 off, paddr_t *phys);         /* the page cache (kernel/mm/pagecache.c): the file's own page at off, with a reference for the caller taken under the file system's lock; -EINVAL beyond the end */
    void    (*opened)(VNode *v, File *f);
    void    (*closed)(VNode *v, File *f);
    int     (*poll)(VNode *v, File *f);                              /* POLLIN | POLLOUT readiness */
    struct WaitQueue *(*pollwq)(VNode *v, File *f);                  /* the queue woken whenever poll() may answer differently (include/pollq.h); NULL: unknown, look again every few ms */
    /* directories */
    int     (*lookup)(VNode *dir, const char *name, VNode **out);    /* 0 + referenced vnode, or -ENOENT */
    int     (*create)(VNode *dir, const char *name, u32 mode, VNode **out);
    int     (*mkdir)(VNode *dir, const char *name, u32 mode, VNode **out);
    int     (*symlink)(VNode *dir, const char *name, const char *target, VNode **out);
    int     (*link)(VNode *dir, const char *name, VNode *target);    /* a new name for an existing non-directory (hard link); the entry takes its own reference and nlink++ */
    int     (*unlink)(VNode *dir, const char *name);                 /* files and symlinks */
    int     (*rmdir)(VNode *dir, const char *name);
    int     (*rename)(VNode *olddir, const char *oldname, VNode *newdir, const char *newname);
    int     (*readdir)(VNode *dir, u64 cookie, DirEntry *out);       /* 1 = entry filled, 0 = end; cookie 0 = the first entry, then out->next */
    ssize_t (*readlink)(VNode *v, char *buf, size_t n);
    int     (*chmod)(VNode *v, u32 mode);
    int     (*chown)(VNode *v, u32 uid, u32 gid);
    int     (*sync)(VNode *v);
    int     (*datasync)(VNode *v);                                   /* optional: fdatasync, the data and what reading it back needs (NULL: sync) */
    int     (*settimes)(VNode *v, u64 atime, u64 mtime);            /* utimes(): the vnode's times already changed; write them out (optional) */
    void    (*release)(VNode *v);                                    /* last reference dropped; VFS frees the VNode */
};

#define MOUNT_PATH_MAX 256          /* a mount point's path, with its NUL (PATH_MAX / 4 while PATH_MAX was 1024; it stays 256 so that mount, umount and the
                                       Mount records keep their size) */
struct Mount {
    char target[MOUNT_PATH_MAX];
    const FsType *type;
    VNode *root;
    VNode *covered;         /* directory this is mounted on (referenced) */
    void *priv;
    char source[64];
    char opts[160];         /* comma-separated mount options, handed to the filesystem's mount() */
    u32 flags;              /* MNT_* (abi.h) */
    u32 id;
    struct Mount *bound;    /* a bind mount (vfs.c, "bind mounts"): the mount whose directory `root` is (its type and source are listed); NULL otherwise */
    char bind_root[64];     /* that directory below the bound mount's root ("/usr"): the root field of mountinfo */
};

struct FsType {
    const char *name;
    int  (*mount)(const char *source, u32 flags, Mount *m);         /* fills m->root, m->priv */
    void (*unmount)(Mount *m);
    int  (*statfs)(Mount *m, struct gstatfs *out);                  /* optional: fills f_type, f_bsize and the block/file counts */
    int  (*sync)(Mount *m);                                         /* optional: write everything back to the device */
    int  (*busy)(Mount *m);                                         /* optional: non-zero when the filesystem cannot be unmounted */
    u32  flags;                                                     /* FS_* */
};
#define FS_FIXED_OWNER 1    /* uid/gid/mode come from the filesystem: the VFS must not stamp the creator on new nodes */

typedef struct FileOps {
    ssize_t (*read)(File *f, void *buf, size_t n);
    ssize_t (*write)(File *f, const void *buf, size_t n);
    int     (*ioctl)(File *f, unsigned long req, void *arg);
    void    (*close)(File *f);
    int     (*poll)(File *f);
    struct WaitQueue *(*pollwq)(File *f);           /* the queue woken whenever poll() may answer differently (include/pollq.h); NULL: unknown, look again every few ms */
} FileOps;

struct File {
    VNode *vn;
    u64 off;
    int flags;
    int refs;
    const FileOps *fops;    /* overrides the vnode ops (pipes, anonymous files) */
    void *priv;
    char *path;             /* absolute path it was opened by (kmalloc'd; NULL for pipes, sockets and kernel-made files): /proc/<pid>/fd */
    void *poll_watch;       /* the epoll registrations that watch this file (kernel/fs/epoll.c); file_put removes them when the last reference goes */
    bool writer;            /* holds write access to vn (VNode.writecount) from vfs_open until the last reference goes */
};

/* ---- vnodes and open files ---- */
u64    vfs_vnode_count(void);                                           /* live objects, for /proc/kstats */
u64    vfs_file_count(void);
VNode *vnode_alloc(const VNodeOps *ops, Mount *m, u32 mode);       /* refs = 1, nlink = 1 */
void   vnode_get(VNode *v);
void   vnode_put(VNode *v);
void   vnode_stat(VNode *v, struct gstat *st);
File  *file_new(VNode *v, int flags, const FileOps *fops, void *priv);   /* takes over the caller's vnode reference */
void   file_get(File *f);
void   file_put(File *f);
/* `File *f FILE_REF = fd_get_ref(...)`: the reference is put when f goes out of scope, on every return. For a long function with many exits that other work changes
 * too (do_mmap); everywhere else the file_put calls are written out. */
static inline void file_put_at_exit(File **f) { file_put(*f); }
#define FILE_REF __attribute__((cleanup(file_put_at_exit)))
void   file_set_path(File *f, const char *abs_path);                      /* remembers how the file was opened (copy) */

/* ---- namespace ---- */
#define LOOKUP_NOFOLLOW 1
#define LOOKUP_DIR      2           /* final component must be a directory */

void   vfs_init(void);
int    vfs_register_fs(const FsType *t);
int    vfs_mount(const char *fstype, const char *source, const char *target, u32 flags);
int    vfs_mount_opts(const char *fstype, const char *source, const char *target, u32 flags, const char *opts);
int    vfs_umount(const char *target);
int    vfs_sync_all(void);                                              /* flush every writable filesystem (sync(2), shutdown) */
void   storage_shutdown(void);                                          /* every shutdown path, after its last sync: the OUTSIDEWORLD volume's binds, then the volume, unmounted, so a journaled one is left clean (kernel/fs/mountpolicy.c) */
int    vfs_statfs(const char *path, VNode *cwd, const Cred *c, struct gstatfs *out);
u32    vfs_mount_flags(int idx);                                        /* flags of the idx-th mount (same order as vfs_mount_list) */
void   vfs_mount_root(int idx, char *out, size_t n);                    /* the directory of its filesystem the idx-th mount shows: "/", or a bind mount's ("/usr") */
u32    vfs_mount_dev(int idx);                                          /* the st_dev of the idx-th mount's files (a bind mount's are its filesystem's) */
int    vfs_bind(const char *from, const char *target);                  /* a bind mount: the directory FROM shown at TARGET too (also vfs_mount of type "bind") */
VNode *vfs_root(void);

int    vfs_lookup(const char *path, VNode *cwd, const Cred *c, int flags, VNode **out);
int    vfs_lookup_parent(const char *path, VNode *cwd, const Cred *c, VNode **dir, char *name);
/* The same with the directory "/" named by the caller instead of taken from the current process (execve resolves the new program in the root it will run in).
 * A lookup made with credentials by a process that runs in a Linux root (Process.root) starts at that root: see resolve() in vfs.c. */
int    vfs_lookup_root(VNode *root, const char *path, VNode *cwd, const Cred *c, int flags, VNode **out);
int    vfs_open_root(VNode *root, const char *path, int flags, u32 mode, const Cred *c, VNode *cwd, File **out);
int    vfs_access(VNode *v, const Cred *c, int mask);                   /* R_OK | W_OK | X_OK; c == NULL means root */

int    vfs_open(const char *path, int flags, u32 mode, const Cred *c, VNode *cwd, File **out);
ssize_t vfs_read(File *f, void *buf, size_t n);
ssize_t vfs_write(File *f, const void *buf, size_t n);
/* pread(2), pwrite(2): at off, and the open file's position stays as it is (it is shared by the threads and the processes that hold the file). Regular files only
 * (-ESPIPE otherwise). As on Linux, pwrite of a file opened with O_APPEND appends. */
ssize_t vfs_pread(File *f, void *buf, size_t n, u64 off);
ssize_t vfs_pwrite(File *f, const void *buf, size_t n, u64 off);
s64    vfs_lseek(File *f, s64 off, int whence);
int    vfs_ioctl(File *f, unsigned long req, void *arg);
int    vfs_poll(File *f);
struct WaitQueue *vfs_pollwq(File *f);                                  /* the queue to watch for changes of vfs_poll(), or NULL */
void   pollq_file_released(File *f);                                    /* kernel/fs/epoll.c: the last reference is gone; forget every epoll registration of f */
int    vfs_readdir(File *f, struct gdirent *out);                       /* 1 entry, 0 end, <0 error */
int    vfs_ftruncate(File *f, u64 size);
/* Running programs and writers (open(2), truncate(2), execve(2): ETXTBSY; docs/PAGECACHE.md): a regular file is either open for writing or run as a program, never both. */
int    vfs_get_write_access(VNode *v);                                  /* 0, or -ETXTBSY while an address space runs v */
void   vfs_put_write_access(VNode *v);
int    vfs_deny_write_access(VNode *v);                                 /* 0, or -ETXTBSY while v is open for writing */
void   vfs_allow_write_access(VNode *v);

int    vfs_stat(const char *path, VNode *cwd, const Cred *c, int flags, struct gstat *st);
int    vfs_mkdir(const char *path, u32 mode, const Cred *c, VNode *cwd);
int    vfs_unlink(const char *path, const Cred *c, VNode *cwd);
int    vfs_rmdir(const char *path, const Cred *c, VNode *cwd);
int    vfs_rename(const char *from, const char *to, const Cred *c, VNode *cwd);
int    vfs_symlink(const char *target, const char *path, const Cred *c, VNode *cwd);
/* hard link: from (looked up from fromdir; its final link followed only with follow, linkat's AT_SYMLINK_FOLLOW) gets the name to (from todir); -EPERM for a
 * directory or a filesystem without hard links, -EXDEV across mounts */
int    vfs_link(VNode *fromdir, const char *from, VNode *todir, const char *to, const Cred *c, bool follow);
ssize_t vfs_readlink(const char *path, char *buf, size_t n, VNode *cwd, const Cred *c);
int    vfs_truncate(const char *path, u64 size, const Cred *c, VNode *cwd);
int    vfs_chmod(const char *path, u32 mode, const Cred *c, VNode *cwd);
int    vfs_chown(const char *path, u32 uid, u32 gid, const Cred *c, VNode *cwd);
bool   vfs_chown_allowed(const Cred *c, const VNode *v, u32 uid, u32 gid);        /* chown(2): root anything; the owner may keep the owner and move the group to one it belongs to (-1 = no change) */

/* Convenience for the kernel itself (root credentials, absolute paths). */
int    vfs_read_file(const char *path, void **data, size_t *size);      /* kmalloc'd; caller kfree()s */
int    vfs_write_file(const char *path, const void *data, size_t size, u32 mode);
int    vfs_mkdir_p(const char *path, u32 mode);

/* ---- pipes ---- */
int    vfs_pipe(File **rd, File **wr);
int    fifo_open(VNode *v, int flags, File **out);                      /* open of a named pipe (kernel/fs/pipe.c): takes over the reference to v */

/* ---- device nodes ---- */
int    devfs_register(const char *path, u32 mode, const VNodeOps *ops, void *priv, u64 rdev);   /* "tty", "input/events" */
int    devfs_unregister(const char *path);
int    devfs_chown(const char *path, u32 uid, u32 gid);
#define GID_SHRINE 100              /* group "shrine": the people allowed to run the desktop (display and input devices) */
VNode *devfs_root(void);

/* ---- concrete filesystems ---- */
extern const FsType g_tmpfs_type;
extern const FsType g_devfs_type;
extern const FsType g_procfs_type;
extern const FsType g_fat32_type;
int    tmpfs_add_special(VNode *dir, const char *name, u32 mode, const VNodeOps *ops, void *priv, u64 rdev, VNode **out);
void   tmpfs_stats(u64 *pages_used);
u64    tmpfs_file_pages(const VNode *v);                                /* pages of data a tmpfs regular file holds (0 for anything else); the OOM killer counts what a process keeps alive */

/* Adds a read-only text file /proc/<name> generated on every read (drivers use this for /proc/usb and the like). */
int    procfs_register(const char *name, size_t (*gen)(char *buf, size_t cap));

void   initrd_unpack(const void *tar, size_t size);
void   layout_create(void);                                  /* mounts "/" and builds the Gensokyo directory tree */
void   devfs_register_standard(void);
int    vfs_mount_list(int idx, char *target, size_t tn, char *type, size_t yn, char *source, size_t sn);

extern const Cred g_root_cred;
u64    time_now_sec(void);
void   rtc_init(void);

#endif
