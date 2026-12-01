/*
 * The Gensokyo filesystem layout (see docs/THEMING.md and docs/UNIFIED_ROOT.md, phase 1A). The thematic directories are TouhouOS's
 * own: its programs live in /ScarletDevilMansion/bin and /ScarletDevilMansion/sbin, its settings in /Hakurei/etc. The conventional
 * names belong to a Linux distribution and are laid out the way Ubuntu's merged /usr lays them out (bin -> usr/bin, sbin -> usr/sbin,
 * lib -> usr/lib, lib64 -> usr/lib64), so that one can later be unpacked into / without meeting a file of ours: with no distribution
 * installed /usr holds nothing but the two fallbacks scripts need, /usr/bin/sh and /usr/bin/env (TouhouOS's shell and env). /etc is
 * a real directory with the files every program shares (passwd, group, shadow, hostname, hosts, resolv.conf, motd, os-release: the
 * initrd brings them, the kernel's DHCP and router advertisements write resolv.conf). /home and /tmp stay links into the thematic
 * places, which are shared rather than owned. Mounts devfs, procfs and a tmpfs for /BambooForest.
 *
 * Every directory and link of the skeleton is made here, and none by the initrd: the skeleton is the same at every start whatever
 * archive is unpacked over it (the initrd only brings files, which land below directories that exist by then). TouhouOS's places,
 * the paths the kernel itself names (GAP_INIT in main.c, GAP_WINRUN in sys/exec.c) and the targets of the two fallbacks come from
 * shared/syspaths.h, which libgap reads too.
 */
#include "vfs.h"
#include "kernel.h"
#include "syspaths.h"

void devfs_register_standard(void);

static void mk(const char *path, u32 mode, u32 uid, u32 gid) {
    int rc = vfs_mkdir(path, mode, NULL, NULL);
    if (rc && rc != -EEXIST) klog("Keine", "mkdir %s failed (%d)", path, rc);
    vfs_chown(path, uid, gid, NULL, NULL);
    vfs_chmod(path, mode, NULL, NULL);
}

static void ln(const char *target, const char *path) {
    int rc = vfs_symlink(target, path, NULL, NULL);
    if (rc && rc != -EEXIST) klog("Keine", "symlink %s -> %s failed (%d)", path, target, rc);
}

void layout_create(void) {
    int rc = vfs_mount("tmpfs", "gensokyo", "/", 0);
    if (rc) panic("cannot mount the root filesystem (%d)", rc);

    mk(GAP_SHRINE, 0755, 0, 0);                         /* the shrine: TouhouOS's own settings */
    mk(GAP_SETTINGS, 0755, 0, 0);
    mk("/HumanVillage", 0755, 0, 0);                    /* homes */
    mk("/HumanVillage/reimu", 0755, 1000, 1000);
    mk("/HumanVillage/marisa", 0755, 1001, 1001);
    mk("/HumanVillage/sakuya", 0755, 1002, 1002);
    mk("/HumanVillage/sumireko", 0755, 1003, 1003);    /* an outsider: no seat at the shrine (group shrine) */
    mk(GAP_PROGRAMS, 0755, 0, 0);                       /* TouhouOS's programs, libraries and Patchouli's library */
    mk(GAP_BIN, 0755, 0, 0);
    mk(GAP_SBIN, 0755, 0, 0);
    mk(GAP_LIB, 0755, 0, 0);
    mk(GAP_SHARE, 0755, 0, 0);
    mk(GAP_PROGRAMS "/Voile", 0755, 0, 0);              /* documentation */
    mk(GAP_PROGRAMS "/windows", 0755, 0, 0);            /* C:\Windows to Windows programs (winrun, docs/UNIFIED_ROOT.md, phase 2) */
    mk(GAP_PROGRAMS "/windows/system32", 0755, 0, 0);   /* C:\Windows\system32, spelt as Windows 11 spells it */
    mk(GAP_PROGRAMS "/windows/ProgramData", 01777, 0, 0); /* C:\ProgramData: every user's programs keep state there, as on Windows */
    mk("/YoukaiMountain", 0755, 0, 0);                  /* devices (Kappa) and news (Bunbunmaru) */
    mk("/YoukaiMountain/Kappa", 0755, 0, 0);
    mk("/YoukaiMountain/Bunbunmaru", 0755, 0, 0);
    mk("/BambooForest", 01777, 0, 0);                   /* temporary files */
    mk("/Netherworld", 01777, 0, 0);                    /* trash */
    mk("/.boundary", 0700, 0, 0);
    mk("/dev", 0755, 0, 0);
    mk("/proc", 0555, 0, 0);
    mk("/sys", 0555, 0, 0);
    mk("/run", 0755, 0, 0);                             /* a distribution's run-time state (its /var/run is a link here); the tree on /linux brought its own until phase 1B */
    mk("/mnt", 0755, 0, 0);
    mk("/root", 0700, 0, 0);
    mk("/var", 0755, 0, 0);
    mk("/etc", 0755, 0, 0);                             /* the shared files (rule 4 of docs/UNIFIED_ROOT.md) */
    mk("/usr", 0755, 0, 0);                             /* a distribution's; empty but for the two fallbacks below */
    mk("/usr/bin", 0755, 0, 0);
    mk("/usr/sbin", 0755, 0, 0);
    mk("/usr/lib", 0755, 0, 0);
    mk("/usr/lib64", 0755, 0, 0);

    ln("usr/bin", "/bin");                              /* merged /usr, as Ubuntu has it */
    ln("usr/sbin", "/sbin");
    ln("usr/lib", "/lib");
    ln("usr/lib64", "/lib64");
    ln("HumanVillage", "/home");
    ln("BambooForest", "/tmp");
    ln(GAP_SHELL, GAP_FALLBACK_SH);                     /* for scripts that name /bin/sh or /usr/bin/env: a distribution's own files replace them */
    ln(GAP_ENV, GAP_FALLBACK_ENV);

    if ((rc = vfs_mount("devfs", "devfs", "/dev", 0))) klog("Keine", "devfs mount failed (%d)", rc);
    if ((rc = vfs_mount("procfs", "proc", "/proc", 0))) klog("Keine", "procfs mount failed (%d)", rc);
    if ((rc = vfs_mount("tmpfs", "bamboo", "/BambooForest", 0))) klog("Keine", "BambooForest mount failed (%d)", rc);
    vfs_chmod("/BambooForest", 01777, NULL, NULL);
    devfs_register_standard();
    klog("Keine", "filesystem online: / (tmpfs), /dev, /proc, /BambooForest");
}
