#ifndef K_FILELOCK_H
#define K_FILELOCK_H
/* File locks: one table for every kind (kernel/fs/filelock.c; docs/UNIFIED_ROOT.md, rule 5; docs/COMPAT.md, "File locks"). */
#include "types.h"
#include "vfs.h"

#define FL_EOF   (~0ULL)                        /* the end of a range that runs to the end of the file, however long it grows */

enum { FL_UNLOCK = 0, FL_READ = 1, FL_WRITE = 2 };
enum { FL_POSIX = 0, FL_OFD = 1, FL_FLOCK = 2 };   /* who owns a lock: a process (fcntl F_SETLK), an open file (F_OFD_SETLK), an open file (flock) */

typedef struct FileLock {
    struct FileLock *next;
    VNode *vn;                  /* a reference: the file stays while it is locked */
    u64 start, end;             /* the bytes [start, end]; end FL_EOF: to the end of the file */
    u8 type;                    /* FL_READ or FL_WRITE */
    u8 kind;                    /* FL_POSIX, FL_OFD or FL_FLOCK */
    const void *owner;          /* the Process (FL_POSIX) or the File (FL_OFD, FL_FLOCK) */
    int pid;                    /* the process that took it (what F_GETLK says of a POSIX lock) */
} FileLock;

/* Sets, changes or removes (FL_UNLOCK) the lock of `owner` on the bytes [start, end] of vn (flock: the whole file). wait: sleep while another owner's lock is in
 * the way. 0, -EAGAIN (in the way, no wait), -EINTR (a signal ended the wait), -EDEADLK (two processes would wait for each other), -ENOLCK (no memory). */
int  filelock_set(VNode *vn, int kind, const void *owner, int pid, int type, u64 start, u64 end, bool wait);
/* The first lock of another owner that a lock of `type` on [start, end] would meet: true with a copy in *out, or false. */
bool filelock_test(VNode *vn, int kind, const void *owner, int type, u64 start, u64 end, FileLock *out);
/* The hooks: process p closed a descriptor of vn (every POSIX lock p has on vn goes, as fcntl(2) says); the last reference to an open file went (its OFD and
 * flock locks go). */
void filelock_closed(const void *p, VNode *vn);
void filelock_released(const void *file);
/* The two system calls, shared by the native and the Linux personality: fcntl's lock commands (F_GETLK, F_SETLK, F_SETLKW on a struct gflock at uarg; ofd: the
 * open-file-description variants, owned by the open file) and flock(2). */
struct Process;
long filelock_fcntl(struct Process *p, int fd, int cmd, bool ofd, u64 uarg);
long filelock_flock(struct Process *p, int fd, int op);
/* /proc/locks: one line per lock, as Linux prints it; returns the length. */
size_t filelock_describe(char *buf, size_t cap);

#endif
