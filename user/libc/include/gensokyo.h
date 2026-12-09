/* Gensokyo-specific system interfaces: system information, power, mounts, logging. */
#ifndef _GENSOKYO_H
#define _GENSOKYO_H
#include <abi.h>
#include <syscall.h>
#include <keys.h>

int  gap_sysinfo(struct gsysinfo *si);
int  gap_reboot(int how);                 /* REBOOT_RESTART or REBOOT_POWEROFF */
int  gap_mount(const char *src, const char *target, const char *fstype, unsigned long flags);
int  gap_mount_opts(const char *src, const char *target, const char *fstype, unsigned long flags, const char *opts);
int  gap_umount(const char *target);
void gap_setname(const char *name);
void *gap_set_gsbase(void *base);        /* the calling thread's gs: base (docs/WINDOWS.md); returns the previous one. fork and new threads inherit it, execve clears it */
void *gap_get_gsbase(void);
int  gap_setabi(int abi);                 /* ABI_NATIVE or ABI_LINUX: the personality of the NEXT successful execve (docs/COMPAT.md) */
void gap_log(const char *msg);
long gap_time_ms(void);
int  gap_settime(long ms, long rtc_epoch);   /* root only: set the wall clock; rtc_epoch != 0 also rewrites the clock chip */
int  gap_getrandom(void *buf, unsigned long n);
int  gap_netctl(unsigned long cmd, void *arg);   /* interfaces, routes, ARP, DHCP: NETCTL_* and struct gnet_* in netabi.h */
/* The per-user run-time directory /run/user/UID, XDG_RUNTIME_DIR (user/libc/src/rundir.c; docs/WAYLAND.md, phase W0). The first two are root's: whoever starts
 * a session makes it before becoming the user, and sweeps when a session has ended. */
int  gap_rundir_make(unsigned uid, unsigned gid, char *path, unsigned long n);   /* mode 0700, owned by the user; its path in path */
int  gap_rundir_release(unsigned uid, int wait_ms);                              /* removes the user's once no process of theirs is left (waits up to wait_ms); 1 if removed */
int  gap_rundir_sweep(void);                                                     /* removes the directories of users with no process left; how many */
void gap_session_env(unsigned uid, const char *type);                            /* XDG_RUNTIME_DIR, XDG_SESSION_TYPE=type ("tty", "wayland"), WAYLAND_DISPLAY for wayland */
#endif
