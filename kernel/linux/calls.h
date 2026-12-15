/* Handlers of the Linux system call table that live outside kernel/linux/syscall.c (docs/COMPAT.md). */
#ifndef K_LINUX_CALLS_H
#define K_LINUX_CALLS_H

#include "linux.h"

/* kernel/linux/syscall.c: the directory an *at() call starts from, and the copy of its path (at_done releases both) */
long at_path(int dirfd, u64 upath, char **path, VNode **base, File **hold);
void at_done(char *path, File *hold);

/* kernel/sys/syscalls.c: the working directory becomes v (a reference taken over); abs is its normalized absolute path */
void process_set_cwd(Process *p, VNode *v, const char *abs);

/* kernel/linux/ioctl.c: ioctl, with the terminal attributes translated between Linux's struct termios and the native one, and the FIONBIO and close-on-exec requests */
long lnx_ioctl(TrapFrame *tf);

/* kernel/linux/mem.c */
long lnx_madvise(TrapFrame *tf);
long lnx_mremap(TrapFrame *tf);

/* kernel/linux/fsops.c */
long lnx_statfs(TrapFrame *tf);
long lnx_fstatfs(TrapFrame *tf);
long lnx_fchdir(TrapFrame *tf);
long lnx_flock(TrapFrame *tf);
long lnx_sync_file_range(TrapFrame *tf);
long lnx_fsync(TrapFrame *tf);                                   /* fsync (fsops.c) */
long lnx_fdatasync(TrapFrame *tf);                               /* fdatasync (fsops.c) */
long lnx_fchmod(TrapFrame *tf);
long lnx_fchmodat(TrapFrame *tf);
long lnx_fchmodat2(TrapFrame *tf);
long lnx_close_range(TrapFrame *tf);
long lnx_fchown(TrapFrame *tf);
long lnx_lchown(TrapFrame *tf);
long lnx_fchownat(TrapFrame *tf);
long lnx_utimensat(TrapFrame *tf);
long lnx_linkat(TrapFrame *tf);
long lnx_noxattr(TrapFrame *tf);
long lnx_getxattr(TrapFrame *tf), lnx_lgetxattr(TrapFrame *tf), lnx_fgetxattr(TrapFrame *tf), lnx_listxattr(TrapFrame *tf), lnx_llistxattr(TrapFrame *tf), lnx_flistxattr(TrapFrame *tf);
long lnx_hint(TrapFrame *tf);
long lnx_getpgrp(TrapFrame *tf);
long lnx_getsid(TrapFrame *tf);
long lnx_fcntl(TrapFrame *tf);
long lnx_open_via_proc(const char *abs, int flags);       /* open() of /dev/stdout, /proc/self/fd/N ...: a descriptor for the open file itself, or -ENOSYS (not such a path) */

/* kernel/linux/signal.c */
u64 lnx_sigset_to_kernel(u64 lset);         /* a Linux sigset_t (bit n-1 is signal n) as the kernel's signal set (kernel/include/siginfo.h) */
u64 lnx_sigset_to_linux(u64 kset);
long lnx_rt_sigaction(TrapFrame *tf);
long lnx_rt_sigprocmask(TrapFrame *tf);
long lnx_rt_sigpending(TrapFrame *tf);
long lnx_rt_sigsuspend(TrapFrame *tf);
long lnx_rt_sigtimedwait(TrapFrame *tf);
long lnx_sigaltstack(TrapFrame *tf);
long lnx_rt_sigreturn(TrapFrame *tf);

/* kernel/linux/net.c */
long lnx_socket(TrapFrame *tf);
long lnx_socketpair(TrapFrame *tf);
long lnx_accept4(TrapFrame *tf);
long lnx_sendmsg(TrapFrame *tf);
long lnx_recvmsg(TrapFrame *tf);
long lnx_sendmmsg(TrapFrame *tf);
long lnx_recvmmsg(TrapFrame *tf);
long lnx_sendfile(TrapFrame *tf);
bool lnx_sock_timed(int fd, bool sending);  /* a socket with SO_SNDTIMEO (sending) or SO_RCVTIMEO set: its calls are never restarted after a handler (signal.c) */

/* kernel/linux/epoll.c: the calls that wait for events, on the readiness interface of kernel/include/pollq.h */
long lnx_poll(TrapFrame *tf);
long lnx_ppoll(TrapFrame *tf);
long lnx_select(TrapFrame *tf);
long lnx_pselect6(TrapFrame *tf);
long lnx_epoll_create(TrapFrame *tf);
long lnx_epoll_create1(TrapFrame *tf);
long lnx_epoll_ctl(TrapFrame *tf);
long lnx_epoll_wait(TrapFrame *tf);
long lnx_epoll_pwait(TrapFrame *tf);
long lnx_epoll_pwait2(TrapFrame *tf);
long lnx_eventfd(TrapFrame *tf);
long lnx_eventfd2(TrapFrame *tf);
long lnx_signalfd(TrapFrame *tf);
long lnx_signalfd4(TrapFrame *tf);
long lnx_pidfd_open(TrapFrame *tf);
long lnx_pidfd_send_signal(TrapFrame *tf);
long lnx_pidfd_getfd(TrapFrame *tf);
int  pidfd_pid(const File *f);               /* kernel/fs/pidfd.c: the pid a pidfd names, -EBADF for another file */
long lnx_timerfd_create(TrapFrame *tf);
long lnx_timerfd_settime(TrapFrame *tf);
long lnx_timerfd_gettime(TrapFrame *tf);

/* kernel/linux/sigsend.c */
long lnx_kill(TrapFrame *tf);
long lnx_tkill(TrapFrame *tf);
long lnx_tgkill(TrapFrame *tf);
long lnx_rt_sigqueueinfo(TrapFrame *tf);
long lnx_rt_tgsigqueueinfo(TrapFrame *tf);
long lnx_waitid(TrapFrame *tf);
long lnx_wait4(TrapFrame *tf);

/* kernel/linux/ids.c */
long lnx_setuid(TrapFrame *tf);
long lnx_setgid(TrapFrame *tf);
long lnx_setreuid(TrapFrame *tf);
long lnx_setregid(TrapFrame *tf);
long lnx_setresuid(TrapFrame *tf);
long lnx_getresuid(TrapFrame *tf);
long lnx_setresgid(TrapFrame *tf);
long lnx_getresgid(TrapFrame *tf);
long lnx_setfsuid(TrapFrame *tf);
long lnx_setfsgid(TrapFrame *tf);
long lnx_capget(TrapFrame *tf);
long lnx_capset(TrapFrame *tf);
long lnx_setgroups(TrapFrame *tf), lnx_getgroups(TrapFrame *tf);
bool may_inspect(const Process *caller, const Process *p);      /* proc(5): may CALLER read P's maps, environ, descriptors (ptrace access, read mode) */

/* kernel/linux/timers.c */
long lnx_times(TrapFrame *tf);
long lnx_getrusage(TrapFrame *tf);
long lnx_nanosleep(TrapFrame *tf);
long lnx_clock_nanosleep(TrapFrame *tf);
long lnx_clock_gettime(TrapFrame *tf);
long lnx_clock_getres(TrapFrame *tf);
long lnx_getitimer(TrapFrame *tf);
long lnx_setitimer(TrapFrame *tf);
long lnx_timer_create(TrapFrame *tf);
long lnx_timer_settime(TrapFrame *tf);
long lnx_timer_gettime(TrapFrame *tf);
long lnx_timer_getoverrun(TrapFrame *tf);
long lnx_timer_delete(TrapFrame *tf);

/* kernel/linux/syscall.c: the readv/writev loop (the native read or write per element) that preadv2 and pwritev2 reuse for the offset -1; positional I/O that leaves
 * the open file's position alone (pread64 and pwrite64, and preadv and pwritev at an offset: lnx_piov runs lnx_pio over the vectors of A1/A2 from pos on) */
long lnx_iov(TrapFrame *tf, int native_nr);
long lnx_pio(File *f, u64 ubuf, u64 n, u64 *pos, bool write);
long lnx_piov(TrapFrame *tf, File *f, u64 pos, bool write);

/* kernel/linux/l3.c (L3: what Python and its library ask for) */
long lnx_mmap(TrapFrame *tf);
long lnx_lseek(TrapFrame *tf);
long lnx_fallocate(TrapFrame *tf);
long lnx_preadv(TrapFrame *tf);
long lnx_pwritev(TrapFrame *tf);
long lnx_preadv2(TrapFrame *tf);
long lnx_pwritev2(TrapFrame *tf);
long lnx_copy_file_range(TrapFrame *tf);
long lnx_splice(TrapFrame *tf);
long lnx_mknod(TrapFrame *tf);
long lnx_mknodat(TrapFrame *tf);
long lnx_memfd_create(TrapFrame *tf);
long lnx_sched_getscheduler(TrapFrame *tf);
long lnx_sched_getparam(TrapFrame *tf);
long lnx_sched_setparam(TrapFrame *tf);
long lnx_sched_setscheduler(TrapFrame *tf);
long lnx_sched_get_priority_max(TrapFrame *tf);
long lnx_sched_get_priority_min(TrapFrame *tf);
long lnx_sched_rr_get_interval(TrapFrame *tf);
long lnx_getcpu(TrapFrame *tf);
void linux_make_shm_dir(void);
long lnx_open_ptmx(int flags);                          /* open("/dev/ptmx"): a new pseudo-terminal */
long lnx_pty_ioctl(int fd, u64 req, u64 arg);           /* TIOCGPTN, TIOCSPTLCK, TIOCGPTLCK */
int  pty_master_index(File *f);                         /* kernel/drivers/pty.c: N of /dev/pts/N for a master, else -1 */

#endif
