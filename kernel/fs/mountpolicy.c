/*
 * Mount policy for persistent storage (Keine decides what the Human Village may keep on a real disk).
 *
 * The rules, which docs/STORAGE.md repeats:
 *   1. Exactly one thing is ever mounted automatically here: the volume labelled HUMANVILLAGE, read-write, on /HumanVillage. (The other one, since 2026-12-01, is
 *      the Linux distribution's ext4 volume OUTSIDEWORLD on /.boundary/OutsideWorld, under rules of its own at the end of this file: storage_mount_outside_world.)
 *      The label is a GPT partition name ("HUMANVILLAGE") or a FAT volume label ("HUMANVILLAG": FAT labels are 11
 *      characters long, so the 12-letter name is stored truncated).
 *   2. No other disk or partition is mounted, written, formatted or probed with writes - ever. To find a FAT label the
 *      boot sector (and the first root-directory cluster) of FAT-typed partitions is READ; nothing else is touched. Other
 *      operating systems' partitions on the owner's disks stay byte-for-byte as they were.
 *   3. When nothing matches, boot continues with the in-RAM tmpfs home directories exactly as before.
 *   4. A volume that was not shut down cleanly is gone through before it is mounted (check_before_mount below, fat_check.c) and is
 *      mounted read-only when its ledger does not add up (see fat32.c); `nohumanvillage` on the kernel command line skips the whole
 *      thing. With `hvfsck=safe` the safe repairs of `fsck -a` are made first, on the unmounted volume.
 *
 * The three resident homes (reimu, marisa, sakuya) are created on the volume when they are missing. With the "userdirs"
 * mount option the FAT driver gives each of them to its user with mode 0700, files 0600.
 *
 * Disks that appear after boot (USB sticks: the bus is enumerated by a thread of its own, seconds after the boot-time call) reach
 * the policy through storage_disk_added(). Which volume wins when several carry the label: the first one found. The boot-time call
 * sees the internal disks (virtio, SATA, NVMe), so a HUMANVILLAGE volume on one of them is mounted before any stick is looked at,
 * and a stick's volume is then left alone with a line in the log; with no internal one, the first stick's volume wins and later
 * sticks are ignored the same way.
 *
 * FAT stores local time. The boot-time mount passes the offset of the standard time of the `tz=` command line word as
 * `tzoffset=MINUTES` (the kernel has no time zone of its own); without tz= the volume is mounted with UTC, as before.
 */
#include "vfs.h"
#include "blk.h"
#include "kernel.h"
#include "mm.h"
#include "cmdline.h"
#include "bootlog.h"
#include "fatcheck.h"
#include "ktime.h"
#include "syspaths.h"
#include "process.h"

void process_set_cwd(Process *p, VNode *v, const char *abs);           /* (kernel/sys/syscalls.c) */

extern const FsType g_vfat_type, g_fat16_type;

static const char *const HOMES[] = { "reimu", "marisa", "sakuya" };

static bool label_is_humanvillage(const char *s) {
    return !strcasecmp(s, "HUMANVILLAGE") || !strcasecmp(s, "HUMANVILLAG");
}

static u16 rd16(const u8 *p) { return (u16)(p[0] | p[1] << 8); }
static u32 rd32(const u8 *p) { return (u32)p[0] | (u32)p[1] << 8 | (u32)p[2] << 16 | (u32)p[3] << 24; }

static void trim_label(const u8 *raw, char *out) {
    memcpy(out, raw, 11);
    out[11] = 0;
    for (int i = 10; i >= 0 && (out[i] == ' ' || out[i] == 0); i--) out[i] = 0;
}

/* Reads the FAT volume label of a device (read-only). Returns false if the device does not look like FAT16/FAT32. */
static bool probe_fat_label(BlockDev *d, char *label) {
    label[0] = 0;
    u32 ss = d->sector_size;
    if (ss < 512 || ss > 4096 || d->sectors < 64) return false;
    u8 *bs = kmalloc(ss);
    if (!bs) return false;
    bool ok = false;
    if (blk_read(d, 0, 1, bs) == 0 && bs[510] == 0x55 && bs[511] == 0xAA) {
        u32 bps = rd16(bs + 11), spc = bs[13], reserved = rd16(bs + 14), nfats = bs[16], root_entries = rd16(bs + 17);
        u32 fatsz16 = rd16(bs + 22), fatsz32 = rd32(bs + 36);
        bool pow2 = bps && !(bps & (bps - 1)) && spc && !(spc & (spc - 1));
        bool plausible = pow2 && bps >= ss && bps <= 4096 && bps % ss == 0 && nfats >= 1 && nfats <= 4 && reserved >= 1 && bs[21] >= 0xF0;
        bool fat32 = fatsz16 == 0 && root_entries == 0 && fatsz32 != 0;
        bool fat16 = fatsz16 != 0 && root_entries != 0;
        if (plausible && (fat32 || fat16)) {
            ok = true;
            trim_label(bs + (fat32 ? 71 : 43), label);
            if (!strcmp(label, "NO NAME")) label[0] = 0;
            if (!label_is_humanvillage(label)) {
                /* the authoritative label is an entry in the root directory: look through its first cluster/sectors */
                u64 dir_lba_bytes;
                u32 dir_bytes;
                if (fat32) {
                    u64 root = rd32(bs + 44);
                    u64 data = (u64)reserved + (u64)nfats * fatsz32;
                    dir_lba_bytes = (data + (root >= 2 ? (root - 2) * spc : 0)) * bps;
                    dir_bytes = bps * spc;
                } else {
                    dir_lba_bytes = ((u64)reserved + (u64)nfats * fatsz16) * bps;
                    dir_bytes = root_entries * 32;
                }
                if (dir_bytes > 32768) dir_bytes = 32768;
                dir_bytes = (dir_bytes / ss) * ss;
                u8 *dir = dir_bytes ? kmalloc(dir_bytes) : NULL;
                if (dir && dir_lba_bytes % ss == 0 && (dir_lba_bytes + dir_bytes) / ss <= d->sectors &&
                    blk_read(d, dir_lba_bytes / ss, dir_bytes / ss, dir) == 0) {
                    for (u32 off = 0; off + 32 <= dir_bytes; off += 32) {
                        if (dir[off] == 0x00) break;
                        if (dir[off] != 0xE5 && (dir[off + 11] & 0x3F) == 0x08) { trim_label(dir + off, label); break; }
                    }
                }
                kfree(dir);
            }
        }
    }
    kfree(bs);
    return ok;
}

static bool fat_typed(const BlockDev *d) {
    switch (d->part_type_mbr) {
    case 0x01: case 0x04: case 0x06: case 0x0B: case 0x0C: case 0x0E: return true;
    default: break;
    }
    return !memcmp(d->part_type_guid, GPT_GUID_MS_BASIC_DATA, 16);
}

static bool has_children(const BlockDev *disk) {
    for (BlockDev *d = blk_first(); d; d = blk_next(d)) if (d->parent == disk) return true;
    return false;
}

static const BlockDev *whole_disk(const BlockDev *d) {
    while (d->parent) d = d->parent;
    return d;
}

/* Finds the volume that is meant to be the Human Village; NULL if there is none. With `only`, just that disk (and its partitions) is
 * searched: used to say that a stick also holds one when /HumanVillage is taken already. */
static BlockDev *find_humanvillage(const BlockDev *only, const char **how) {
    BlockDev *found = NULL;
    for (BlockDev *d = blk_first(); d; d = blk_next(d)) {          /* 1. GPT partition name: no I/O needed */
        if (only && whole_disk(d) != only) continue;
        if (!d->label[0] || !label_is_humanvillage(d->label)) continue;
        if (!found) { found = d; *how = "partition label"; }
        else klog("Keine", "ignoring a second HUMANVILLAGE volume on %s", d->name);
    }
    if (found) return found;
    for (BlockDev *d = blk_first(); d; d = blk_next(d)) {          /* 2. FAT volume label: reads one boot sector per candidate */
        if (only && whole_disk(d) != only) continue;
        bool candidate = d->parent ? fat_typed(d) : !has_children(d);
        if (!candidate) continue;
        char label[16];
        if (!probe_fat_label(d, label) || !label_is_humanvillage(label)) continue;
        if (!d->label[0]) strlcpy(d->label, label, sizeof d->label);       /* lsblk and blk_find_label() know it from now on */
        if (!found) { found = d; *how = "FAT volume label"; }
        else klog("Keine", "ignoring a second HUMANVILLAGE volume on %s", d->name);
    }
    return found;
}

static void ensure_homes(void) {
    for (unsigned i = 0; i < ARRAY_SIZE(HOMES); i++) {
        char path[64];
        snprintf(path, sizeof path, "/HumanVillage/%s", HOMES[i]);
        struct gstat st;
        if (vfs_stat(path, NULL, NULL, 0, &st) == 0) continue;
        int rc = vfs_mkdir(path, 0700, NULL, NULL);
        if (rc) klog("Keine", "cannot create %s (%d)%s", path, rc, rc == -EROFS ? ": the volume is read-only" : "");
        else klog("Keine", "created %s", path);
    }
}

/* The standard-time offset of a POSIX TZ string in minutes EAST of UTC, which is what FAT's local-time fields need:
 * "EST5EDT,M3.2.0,M11.1.0" -> -300, "JST-9" -> 540, "<+0530>-5:30" -> 330. Zero when there is no usable offset (the libc does the same:
 * a zone it cannot parse is UTC). Only the standard offset is looked at, not the summer rules. */
int storage_tz_offset_minutes(const char *tz) {
    const char *s = tz;
    if (*s == '<') {
        while (*s && *s != '>') s++;
        if (*s == '>') s++;
    } else {
        while ((*s >= 'A' && *s <= 'Z') || (*s >= 'a' && *s <= 'z')) s++;
    }
    if (s == tz) return 0;
    int sign = 1;
    if (*s == '+') s++;
    else if (*s == '-') { sign = -1; s++; }
    if (*s < '0' || *s > '9') return 0;
    int h = 0, m = 0;
    while (*s >= '0' && *s <= '9') { h = h * 10 + (*s - '0'); if (h > 99) return 0; s++; }
    if (*s == ':') {
        s++;
        while (*s >= '0' && *s <= '9') { m = m * 10 + (*s - '0'); if (m > 99) return 0; s++; }
    }
    if (h > 24 || m > 59) return 0;
    return -sign * (h * 60 + m);                                   /* POSIX counts the hours WEST of Greenwich */
}

/* Option string for the HUMANVILLAGE mount: userdirs, plus tzoffset= when tz= names a zone that is not UTC. */
static void mount_options(char *out, size_t cap) {
    strlcpy(out, "userdirs", cap);
    char tz[64];
    if (!cmdline_value("tz", tz, sizeof tz)) return;
    int minutes = storage_tz_offset_minutes(tz);
    if (minutes) {
        char more[24];
        snprintf(more, sizeof more, ",tzoffset=%d", minutes);
        strlcat(out, more, cap);
    }
}

/* hvfsck=safe on the kernel command line: after a check that found damage, make the repairs of `fsck -a` on the unmounted volume before it is
 * mounted (fat_repair_device; docs/STORAGE.md, "Mending at boot"). "safe" is the only value there is; anything else is said and ignored. */
static bool mend_wanted(void) {
    char v[16];
    if (!cmdline_value("hvfsck", v, sizeof v)) {
        if (cmdline_flag("hvfsck")) klog("Keine", "hvfsck needs a value (hvfsck=safe): the volume is checked, not mended");
        return false;
    }
    if (!strcmp(v, "safe")) return true;
    if (strcmp(v, "off") && strcmp(v, "0") && strcmp(v, "no"))
        klog("Keine", "hvfsck=%s: this kernel knows only hvfsck=safe: the volume is checked, not mended", v);
    return false;
}

/* The clock for the files that a repair makes from lost chains: FAT keeps local time, and the mount is told the offset of the standard time of the
 * tz= word (mount_options), so the stamp follows the same rule. */
static u64 volume_clock(void) {
    char tz[64];
    s64 minutes = cmdline_value("tz", tz, sizeof tz) ? storage_tz_offset_minutes(tz) : 0;
    s64 t = (s64)time_now_sec() + minutes * 60;
    return t > 0 ? (u64)t : 0;
}

/* "5 repair(s), 2 lost chain(s) of 139 cluster(s) saved in FOUND.000, 3 cluster(s) copied to part cross-linked files" */
static void mend_summary(const FatCheckReport *r, char *out, size_t cap) {
    size_t n = (size_t)snprintf(out, cap, "%u repair(s)", r->rp_repaired);
    if (r->rp_lost_chains && n < cap) n += (size_t)snprintf(out + n, cap - n, ", %u lost chain(s) of %u cluster(s) saved in FOUND.000", r->rp_lost_chains, r->rp_lost_clusters);
    if (r->rp_copied && n < cap) n += (size_t)snprintf(out + n, cap - n, ", %u cluster(s) copied to part cross-linked files", r->rp_copied);
}

/* A volume that was not shut down cleanly is gone through, read-only and without any VFS lock held, before it is mounted (fat_check.c): when
 * nothing is out of place it is mounted read-write on that word ("fsck=ok", or "fsck=left" when a power cut left harmless leftovers); when
 * something is, it stays read-only and the log says precisely what. `hvforce` on the kernel command line mounts it read-write whatever the check
 * says (dangerous), `hvcheck=off` skips the check (a dirty volume is then read-only, as it always was).
 *
 * With `hvfsck=safe` a check that found damage (and finished) is followed by the repairs of `fsck -a` on the still unmounted volume and by a
 * second check that reads the volume again from the device; that second check decides in place of the first. A device that cannot be written
 * is gone through too (read-only, as always) so that the log can say that the word cannot act there. */
static void check_before_mount(BlockDev *hv, char *opts, size_t cap) {
    bool force = cmdline_flag("hvforce");
    char v[16];
    bool check = !(cmdline_value("hvcheck", v, sizeof v) && (!strcmp(v, "off") || !strcmp(v, "0") || !strcmp(v, "no")));
    bool mend = mend_wanted();
    if (mend && !check) {
        klog("Keine", "hvfsck=safe is ignored: hvcheck=off skips the check that it follows");
        mend = false;
    }
    if (hv->readonly && !mend) check = false;                        /* nothing can be written there anyway */
    if (check) {
        FatCheckReport *rep = kzalloc(sizeof *rep);
        if (rep) {
            int verdict = fat_check_device(hv, rep);
            if (rep->dirty || rep->hard_error || rep->ran) fat_check_publish(rep);
            if (hv->readonly) {                                      /* only with hvfsck=safe: say that it cannot act, and leave the mount alone */
                if (rep->dirty || rep->hard_error) {
                    rep->rp_state = FATREPAIR_READONLY;
                    fat_check_publish(rep);
                    klog("Keine", "%s was left untidy and hvfsck=safe is set, but %s cannot be written (blk.ro, and blk.rw= does not name this partition; or the "
                         "medium is write-protected), so nothing can be mended here. It is mounted read-only", hv->name, hv->name);
                }
                kfree(rep);
                if (force) strlcat(opts, ",force", cap);
                return;
            }
            bool attempted = false;                                  /* the repair ran (to the end or not) */
            if (mend && verdict == -1 && rep->ran) {
                if (rep->incomplete) {
                    rep->rp_state = FATREPAIR_UNVERIFIED;
                    fat_check_publish(rep);
                } else if (rep->errors) {
                    klog("Keine", "%s was left untidy and its ledger does not add up: %u error(s). hvfsck=safe is set: Keine mends what loses nothing "
                         "(the repairs of fsck -a, never one that costs a name or part of a file) before the volume is mounted", hv->name, rep->errors);
                    for (u32 i = 0; i < rep->nerr_lines && i < 4; i++) klog("Keine", "  %s", rep->err_line[i]);
                    if (rep->errors > 4) klog("Keine", "  ... and %u more (cat /proc/fatcheck)", rep->errors - 4);
                    verdict = fat_repair_device(hv, rep, volume_clock());
                    attempted = true;
                    fat_check_publish(rep);
                }
            }
            bool mended = attempted && rep->rp_state == FATREPAIR_DONE;      /* the engine ran to the end and the volume was gone through again */
            char what[160] = "";
            if (mended) mend_summary(rep, what, sizeof what);
            if (verdict == 0 && mended) {
                klog("Keine", "%s mended with hvfsck=safe in %u ms (%u pass(es)): %s. Keine went through the ledger again, from the device: nothing is out of "
                     "place and the volume is marked clean, the Human Village may write in it again", hv->name, rep->rp_ms, rep->rp_passes, what);
            } else if (verdict == 1 || verdict == 2) {
                strlcat(opts, verdict == 1 ? ",fsck=ok" : ",fsck=left", cap);
                if (mended && verdict == 1)
                    klog("Keine", "%s mended with hvfsck=safe in %u ms (%u pass(es)): %s. Keine went through the ledger again, from the device: nothing is out of "
                         "place, the Human Village may write in it again", hv->name, rep->rp_ms, rep->rp_passes, what);
                else if (mended)
                    klog("Keine", "%s mended with hvfsck=safe in %u ms (%u pass(es)): %s. Keine went through the ledger again and found only harmless leftovers "
                         "(%u lost cluster(s), %u other; the first: %s): it is mounted read-write, and `fsck -a /dev/%s` as root tidies it up",
                         hv->name, rep->rp_ms, rep->rp_passes, what, rep->after_lost, rep->after_leaks, rep->after_leak[0] ? rep->after_leak : "-", hv->name);
                else if (verdict == 1)
                    klog("Keine", "%s was left untidy (the power went out before it was closed), but Keine went through the whole ledger in %u ms "
                         "(%u files in %u directories) and nothing is out of place: the Human Village may write in it again", hv->name, rep->ms, rep->files, rep->dirs);
                else
                    klog("Keine", "%s was left untidy and Keine found only harmless leftovers in the ledger (%u lost cluster(s), %u other; the first: %s): "
                         "it is mounted read-write, and `fsck -a /dev/%s` as root tidies it up", hv->name, rep->lost_clusters, rep->leaks, rep->nleak_lines ? rep->leak_line[0] : "-", hv->name);
            } else if (verdict < 0 && verdict != -2) {
                if (mended) {
                    klog("Keine", "%s mended with hvfsck=safe as far as it goes (%s, %u ms), but %s. It stays read-only so that nothing gets worse. "
                         "What is left needs a decision, which only fsck -y makes (it cuts chains and removes entries): restart once with nohumanvillage on the "
                         "kernel command line (nothing is mounted then), run `fsck -y /dev/%s` as root, take the word out again (see /proc/fatcheck)", hv->name, what, rep->rp_ms,
                         rep->after_incomplete ? "the second look at its ledger could not be finished" : "its ledger does not add up", hv->name);
                    for (u32 i = 0; i < rep->after_nlines; i++) klog("Keine", "  %s", rep->after_line[i]);
                    if (rep->after_errors > rep->after_nlines) klog("Keine", "  ... and %u more (cat /proc/fatcheck)", rep->after_errors - rep->after_nlines);
                } else if (attempted) {
                    klog("Keine", "%s: hvfsck=safe stopped after %u ms (%s) before the volume was mended. What was written was written one repair at a time; "
                         "the next start goes on from there. It stays read-only. As root, `umount /HumanVillage` and run `fsck -a /dev/%s` does the same by hand "
                         "(see /proc/fatcheck)", hv->name, rep->rp_ms,
                         rep->rp_rc == -5 ? "the device failed" : rep->rp_rc == -12 ? "out of memory" : rep->rp_rc == -62 ? "out of time" : "see above", hv->name);
                } else if (rep->incomplete) {
                    klog("Keine", "%s was left untidy and the check of its ledger could not be finished (out of time or memory, or the stick failed): "
                         "it stays read-only.%s As root, `umount /HumanVillage` and run `fsck -a /dev/%s`", hv->name,
                         mend ? " hvfsck=safe does not act on a volume whose ledger could not be gone through." : "", hv->name);
                } else {
                    /* the way that needs no hands comes first, the manual way after it (the sentence "As root, ..." is what the tests of fsck itself look for) */
                    klog("Keine", "%s was left untidy and its ledger does not add up: %u error(s). It stays read-only so that nothing gets worse. "
                         "To have the safe repairs made before the volume is mounted, put hvfsck=safe on the kernel command line (cmdline.txt on the EFI partition) "
                         "and restart. By hand: As root, `umount /HumanVillage` and run `fsck -a /dev/%s` (see /proc/fatcheck)", hv->name, rep->errors, hv->name);
                }
                if (!attempted) {
                    for (u32 i = 0; i < rep->nerr_lines && i < 4; i++) klog("Keine", "  %s", rep->err_line[i]);
                    if (rep->errors > 4) klog("Keine", "  ... and %u more (cat /proc/fatcheck)", rep->errors - 4);
                }
                if (force)
                    klog("Keine", "hvforce: %s is mounted read-write although its ledger does not add up. Files may be lost, and what is written may be too", hv->name);
                else if (attempted)
                    strlcat(opts, ",ro", cap);                       /* the flags may say "clean" after a repair that left errors: the mount must not trust them */
            }
            kfree(rep);
        }
    }
    if (force) strlcat(opts, ",force", cap);
}

static Mutex g_policy_lock;                                        /* the policy runs one pass at a time (boot call, hot-plug workers) */
static bool g_policy_ready;
static BlockDev *g_hv_dev;                                         /* what /HumanVillage was mounted from (may have been unplugged since) */
static volatile int g_workers;                                     /* automount worker threads that exist (queued or running) */

static void policy_init_once(void) {
    if (!g_policy_ready) { mutex_init(&g_policy_lock); g_policy_ready = true; }
}

static bool humanvillage_mounted(char *source, size_t cap) {
    char t[64], y[16], s[64];
    for (int i = 0; vfs_mount_list(i, t, sizeof t, y, sizeof y, s, sizeof s); i++) {
        if (strcmp(t, "/HumanVillage")) continue;
        strlcpy(source, s, cap);
        return true;
    }
    return false;
}

/* One pass of the policy. `added` is the disk that triggered it (a stick that appeared after boot), NULL for the boot-time call. */
static void run_policy(BlockDev *added) {
    char holder[64];
    if (humanvillage_mounted(holder, sizeof holder)) {
        const char *how = "";
        BlockDev *other = added ? find_humanvillage(added, &how) : NULL;
        if (other && g_hv_dev && g_hv_dev->removed)
            klog("Keine", "%s holds a HUMANVILLAGE volume (%s), but /HumanVillage is still mounted on %s, whose stick was pulled out: umount it (or reboot) and the "
                 "Human Village can move to the stick that is here now", other->name, how, holder);
        else if (other)
            klog("Keine", "%s holds a HUMANVILLAGE volume too (%s), but /HumanVillage already lives on %s: the first one found wins, this one is left alone",
                 other->name, how, holder);
        return;
    }
    if (cmdline_flag("nohumanvillage")) {
        klog("Keine", "nohumanvillage: persistent storage is left alone, homes stay in RAM");
        return;
    }
    const char *how = "";
    BlockDev *hv = find_humanvillage(NULL, &how);
    if (!hv) {
        if (!added) klog("Keine", "no HUMANVILLAGE volume found: homes stay in RAM (tmpfs)");
        else klog("Keine", "%s has no HUMANVILLAGE volume: nothing to mount from it (the policy never mounts anything else)", added->name);
        return;
    }
    char source[32], opts[112];
    snprintf(source, sizeof source, "/dev/%s", hv->name);
    mount_options(opts, sizeof opts);
    check_before_mount(hv, opts, sizeof opts);
    int rc = vfs_mount_opts("fat32", source, "/HumanVillage", 0, opts);
    if (rc) {
        klog("Keine", "HUMANVILLAGE on %s (%s) cannot be mounted (%d): homes stay in RAM (tmpfs)", hv->name, how, rc);
        return;
    }
    g_hv_dev = hv;
    bool stick = hv->driver && !strcmp(hv->driver, "usb-storage");
    if (stick) klog("Keine", "the Human Village keeps its records on the stick now (%s, found by %s): the homes persist from here on", hv->name, how);
    ensure_homes();
    bool rw = true;
    char t[64], y[16], s[64];
    for (int i = 0; vfs_mount_list(i, t, sizeof t, y, sizeof y, s, sizeof s); i++)
        if (!strcmp(t, "/HumanVillage")) rw = !(vfs_mount_flags(i) & MNT_RDONLY);
    bootlog_volume_mounted("/HumanVillage", rw);
}

/* "storage.selftest" on the kernel command line: the TZ parser against zones of every shape (one log line with the verdict). */
static void tz_selftest(void) {
    static const struct { const char *tz; int minutes; } T[] = {
        { "EST5EDT,M3.2.0,M11.1.0", -300 }, { "JST-9", 540 }, { "UTC", 0 }, { "", 0 }, { "<+0530>-5:30", 330 }, { "PST8PDT", -480 },
        { "AEST-10AEDT,M10.1.0,M4.1.0/3", 600 }, { "nonsense", 0 }, { "XYZ25", 0 }, { "<-03>3", -180 }, { "CET-1CEST,M3.5.0,M10.5.0/3", 60 },
        { "NST3:30NDT", -210 }, { "GMT0", 0 }, { "ABC+4", -240 }, { "ABC-", 0 }, { "5", 0 },
    };
    int bad = 0;
    for (unsigned i = 0; i < ARRAY_SIZE(T); i++) {
        int got = storage_tz_offset_minutes(T[i].tz);
        if (got != T[i].minutes) { bad++; klog("Keine", "storage selftest: tz '%s' gave %d minutes, expected %d", T[i].tz, got, T[i].minutes); }
    }
    klog("Keine", "storage selftest: %u time zone checks, %d failed", (unsigned)ARRAY_SIZE(T), bad);
}

/* Called by kmain once the block devices exist. A driver that finds disks later (USB, hot-plug) goes through storage_disk_added(). */
void storage_mount_boot_volumes(void) {
    static bool registered;
    policy_init_once();
    fat_check_init();
    if (cmdline_flag("storage.selftest")) tz_selftest();
    if (!registered) {
        registered = true;
        vfs_register_fs(&g_vfat_type);
        vfs_register_fs(&g_fat16_type);
    }
    mutex_lock(&g_policy_lock);
    run_policy(NULL);
    mutex_unlock(&g_policy_lock);
}

static void automount_main(void *arg) {
    BlockDev *disk = arg;
    mutex_lock(&g_policy_lock);
    if (!disk->removed) run_policy(disk);
    mutex_unlock(&g_policy_lock);
    __atomic_fetch_sub(&g_workers, 1, __ATOMIC_SEQ_CST);
}

void storage_disk_added(BlockDev *disk) {
    policy_init_once();
    __atomic_fetch_add(&g_workers, 1, __ATOMIC_SEQ_CST);
    if (!task_create_detached("hv-automount", automount_main, disk)) {
        __atomic_fetch_sub(&g_workers, 1, __ATOMIC_SEQ_CST);
        klog("Keine", "cannot start the automount thread for %s: mount the HUMANVILLAGE volume by hand if it has one", disk->name);
    }
}

bool storage_automount_busy(void) { return g_workers > 0; }

/* =====================================================================================================================================================================
 * The Outside World: the Linux distribution's own volume, the root on disk (docs/UNIFIED_ROOT.md, phase 4).
 *
 * The rules, as strict as the Human Village's:
 *   1. Only a partition of an internal disk (virtio, SATA, NVMe: never a USB stick, never a disk without a partition table) whose GPT entry has the type "Linux
 *      filesystem data" and the name OUTSIDEWORLD, and which holds an ext4 filesystem whose own label is OUTSIDEWORLD. Two markers in two places (the partition table
 *      and the filesystem): a Linux partition of another system on the owner's disks never matches unless someone named both. The name is the Linux personality's
 *      own in the kernel log ("Outside World"): the distribution comes from outside Gensokyo, and HUMANVILLAGE, the people's volume, has a name of the same shape.
 *   2. Exactly one: a second one is left alone with a line.
 *   3. It is used only when the ext4 driver mounts it read-write (clean, no errors, every feature one it writes correctly): that is the check before the mount, and
 *      nothing is written to the volume before it. A volume that is not clean (a crash: e2fsck first), damaged or missing leaves the system as it always was, with
 *      the distribution's places in RAM, and one line from Keine says why.
 *   4. `nooutsideworld` on the kernel command line skips it.
 *
 * The volume itself is mounted out of the way, on /.boundary/OutsideWorld (root's, 0700: hidden system metadata), and its usr/, var/, opt/, srv/ and etc/ are
 * bind mounts on /usr, /var, /opt, /srv and /etc (vfs.c, "bind mounts"): real mount points, so a Linux program sees a Linux-shaped root (/proc/self/exe and
 * realpath say /usr/..., /proc/mounts lists /usr as the volume's ext4, /usr/.. is /). The binds cover what the RAM root had there (the two fallbacks of rule 3
 * are on the volume too). /etc is bound here as well, before the initrd's files arrive, so that they are written into the volume's etc/ (TouhouOS's shared
 * files: rule 4) and nothing is ever written to /etc between two places: the kernel's DHCP and router advertisements write resolv.conf only once init runs, into
 * the volume's /etc. The volume's account files are set aside first (etc/.outside-passwd ...) because the initrd's passwd, group and shadow land on theirs; init
 * merges the two (user/sbin/init.c): root and the people from the initrd, every other account from the volume. Links at the top that the distribution keeps on
 * the volume (lib32 -> usr/lib32) are made in the RAM root as well. The homes stay on HUMANVILLAGE: the people's files, readable by Windows too.
 * ===================================================================================================================================================================== */

#define OW_NAME  "OUTSIDEWORLD"
#define OW_MOUNT "/.boundary/OutsideWorld"

static char g_ow_dev[32];                                               /* the volume's partition while its session lasts ("vda2"); "" without one */

static bool outside_world_candidate(const BlockDev *d) {
    if (!d->parent || d->removed) return false;
    const BlockDev *disk = whole_disk(d);
    if (disk->driver && !strcmp(disk->driver, "usb-storage")) return false;
    return !memcmp(d->part_type_guid, GPT_GUID_LINUX_FS, 16) && !strcasecmp(d->label, OW_NAME) && !strcmp(d->fstype, "ext4") && !strcmp(d->fslabel, OW_NAME);
}

static bool ow_place(const char *path, bool dir) {
    int rc = dir ? vfs_mkdir(path, 0755, NULL, NULL) : 0;
    if (rc && rc != -EEXIST) { klog("Keine", "the Outside World: cannot make %s (%d)", path, rc); return false; }
    return true;
}

/* The places a distribution owns (each bound on /NAME), the account files set aside for init's merge, and the other files TouhouOS writes into /etc. */
static const char *const OW_PLACES[] = { "usr", "var", "opt", "srv", "etc" };
static const char *const OW_ACCOUNTS[] = { "passwd", "group", "shadow" };
static const char *const OW_SHARED[] = { "hostname", "hosts", "motd", "os-release", "resolv.conf" };    /* the initrd's other files in /etc, and the DHCP's */

/* The links at the top that the distribution keeps on the volume (lib32 -> usr/lib32): made in the RAM root too, where nothing of that name is. */
static void ow_top_links(void) {
    VNode *top;
    if (vfs_lookup(OW_MOUNT, NULL, NULL, 0, &top) != 0) return;
    u64 idx = 0;
    for (u32 k = 0; top->ops->readdir && k < 4096; k++) {               /* (a bound, as fold_lookup's in vfs.c) */
        DirEntry de;
        de.next = 0;
        if (top->ops->readdir(top, idx, &de) <= 0) break;
        idx = de.next ? de.next : idx + 1;
        if (de.type != DT_LNK || de.name[0] == '.' || strlen(de.name) > 32) continue;
        char path[64], t[48], want[48];
        snprintf(path, sizeof path, OW_MOUNT "/%s", de.name);
        snprintf(want, sizeof want, "usr/%s", de.name);
        ssize_t n = vfs_readlink(path, t, sizeof t - 1, NULL, NULL);
        if (n <= 0) continue;
        t[n] = 0;
        if (strcmp(t, want)) continue;
        snprintf(path, sizeof path, "/%s", de.name);
        struct gstat st;
        if (vfs_stat(path, NULL, NULL, LOOKUP_NOFOLLOW, &st) == 0) continue;            /* the RAM root has that name already (bin, lib ...): it stays */
        vfs_symlink(want, path, NULL, NULL);
    }
    vnode_put(top);
}

/* The distribution's places move onto the volume. On the volume: usr/ (with bin, sbin, lib, lib64), var/, opt/, srv/, etc/, the two fallbacks of rule 3 when usr/bin
 * has neither the distribution's sh and env nor ours, and the account files set aside for init's merge. In the RAM root: /opt and /srv are made, and usr, var,
 * opt, srv and etc of the volume are bound on /usr ... /etc. 0, or -1 when a bind failed (the binds made are taken away and the volume is let go again). */
static int ow_switch_places(void) {
    static const char *const vol_dirs[] = { OW_MOUNT "/usr", OW_MOUNT "/usr/bin", OW_MOUNT "/usr/sbin", OW_MOUNT "/usr/lib", OW_MOUNT "/usr/lib64", OW_MOUNT "/var",
                                            OW_MOUNT "/opt", OW_MOUNT "/srv", OW_MOUNT "/etc" };
    for (unsigned i = 0; i < ARRAY_SIZE(vol_dirs); i++) if (!ow_place(vol_dirs[i], true)) return -1;
    struct gstat st;
    if (vfs_stat(OW_MOUNT GAP_FALLBACK_SH, NULL, NULL, LOOKUP_NOFOLLOW, &st)) vfs_symlink(GAP_SHELL, OW_MOUNT GAP_FALLBACK_SH, NULL, NULL);
    if (vfs_stat(OW_MOUNT GAP_FALLBACK_ENV, NULL, NULL, LOOKUP_NOFOLLOW, &st)) vfs_symlink(GAP_ENV, OW_MOUNT GAP_FALLBACK_ENV, NULL, NULL);
    for (unsigned i = 0; i < ARRAY_SIZE(OW_ACCOUNTS); i++) {           /* the initrd's passwd, group and shadow land where these are: init merges the two */
        char a[64], b[64];
        snprintf(a, sizeof a, OW_MOUNT "/etc/%s", OW_ACCOUNTS[i]);
        snprintf(b, sizeof b, OW_MOUNT "/etc/.outside-%s", OW_ACCOUNTS[i]);
        if (vfs_stat(b, NULL, NULL, LOOKUP_NOFOLLOW, &st) == 0) continue;               /* an earlier start set it aside and did not get to the merge: it stays */
        if (vfs_stat(a, NULL, NULL, LOOKUP_NOFOLLOW, &st) == 0 && vfs_rename(a, b, NULL, NULL))
            klog("Keine", "the Outside World: %s cannot be set aside for the merge of the accounts", a);
    }
    for (unsigned i = 0; i < ARRAY_SIZE(OW_SHARED); i++) {             /* a distribution's link there (os-release -> ../usr/lib/os-release) would carry TouhouOS's file into */
        char a[64];                                                     /* a package's: the link goes, the file is written in its place (as etc_write_atomic does) */
        snprintf(a, sizeof a, OW_MOUNT "/etc/%s", OW_SHARED[i]);
        if (vfs_stat(a, NULL, NULL, LOOKUP_NOFOLLOW, &st) == 0 && S_ISLNK(st.st_mode)) vfs_unlink(a, NULL, NULL);
    }
    ow_place("/opt", true);
    ow_place("/srv", true);
    int bound = 0, rc = 0;
    for (unsigned i = 0; i < ARRAY_SIZE(OW_PLACES) && !rc; i++, bound += !rc) {
        char from[64], to[16];
        snprintf(from, sizeof from, OW_MOUNT "/%s", OW_PLACES[i]);
        snprintf(to, sizeof to, "/%s", OW_PLACES[i]);
        if ((rc = vfs_bind(from, to))) klog("Keine", "the Outside World: cannot bind %s on %s (%d)", from, to, rc);
    }
    if (rc) {
        while (bound-- > 0) {
            char to[16];
            snprintf(to, sizeof to, "/%s", OW_PLACES[bound]);
            vfs_umount(to);
        }
        return -1;
    }
    ow_top_links();
    return 0;
}

/* Called by kmain once the filesystem types are registered (after the initcalls) and before the initrd is unpacked. */
void storage_mount_outside_world(void) {
    if (cmdline_flag("nooutsideworld")) { klog("Keine", "nooutsideworld: the Linux distribution's places stay in RAM"); return; }
    BlockDev *ow = NULL, *named = NULL;
    for (BlockDev *d = blk_first(); d; d = blk_next(d)) {
        if (!outside_world_candidate(d)) {
            if (d->parent && !strcasecmp(d->label, OW_NAME) && !named) named = d;      /* the partition's name without the rest: said below */
            continue;
        }
        if (!ow) ow = d;
        else klog("Keine", "ignoring a second OUTSIDEWORLD volume on %s (%s is the one)", d->name, ow->name);
    }
    if (!ow && named) {
        char has[64];
        if (named->fstype[0]) snprintf(has, sizeof has, "%s labelled '%s'", named->fstype, named->fslabel);
        else snprintf(has, sizeof has, "no ext2/3/4 filesystem");
        klog("Keine", "the partition %s is named OUTSIDEWORLD but is not the Linux distribution's volume (that needs the type 'Linux filesystem data', an internal disk "
             "and an ext4 filesystem labelled OUTSIDEWORLD; it has %s): it is not used, the Linux distribution's places stay in RAM", named->name, has);
    }
    if (!ow) return;                                                    /* nothing else to say: most machines have none */
    char source[32];
    snprintf(source, sizeof source, "/dev/%s", ow->name);
    int rc = vfs_mkdir(OW_MOUNT, 0755, NULL, NULL);
    if (!rc || rc == -EEXIST) rc = vfs_mount_opts("ext4", source, OW_MOUNT, 0, "rw");
    if (rc) {
        klog("Keine", "the OUTSIDEWORLD volume on %s cannot be used (%s; %d): the Linux distribution's places stay in RAM, as without one", ow->name,
             rc == -EROFS ? "it cannot be mounted read-write: the line before says why, and `e2fsck` on another machine mends a volume that was not shut down cleanly"
                          : "it cannot be mounted", rc);
        vfs_rmdir(OW_MOUNT, NULL, NULL);
        return;
    }
    if (ow_switch_places() < 0) {
        vfs_umount(OW_MOUNT);
        klog("Keine", "the OUTSIDEWORLD volume on %s was let go again: the Linux distribution's places stay in RAM", ow->name);
        return;
    }
    klog("Keine", "the Outside World is on %s (partition and ext4 label OUTSIDEWORLD), mounted on " OW_MOUNT ": its usr, var, opt, srv and etc are bound on /usr, "
         "/var, /opt, /srv and /etc", ow->name);
    strlcpy(g_ow_dev, ow->name, sizeof g_ow_dev);
}

/* ---- the end of the session: a clean poweroff, restart or halt leaves the volume clean ----
 * A journaled ext4 volume says needs_recovery from its read-write mount to its unmount, and a shutdown that only syncs leaves it so: every start would then look
 * like one after a crash, and a real crash could not be told apart. So every shutdown path (the reboot call, the power button, the kernel shell), after its last
 * sync, calls storage_shutdown(): the binds go first (etc, srv, opt, var, usr), then the volume is unmounted, which writes everything and clears needs_recovery
 * (the ext4 driver's unmount). A volume still in use (a Linux program running from /usr, a file open on it, a shell standing in it) cannot be unmounted: the other
 * user processes are ended then (SIGKILL; init and the caller excepted, as Linux's init does before it unmounts), the caller is moved to /, and it is tried again.
 * When it still cannot be, the log says so and the volume keeps needs_recovery: the next start finds its journal empty, which is the safe side. */

static void kill_cb(Process *p, void *ctx) {
    int *n = ctx;
    if (p->state != PROC_RUNNING || p == g_init_proc || (current && p == current->proc)) return;
    signal_send(p, SIGKILL);
    (*n)++;
}

static void alive_cb(Process *p, void *ctx) {
    if (p->state == PROC_RUNNING && p != g_init_proc && !(current && p == current->proc)) (*(int *)ctx)++;
}

static int ow_unbind_and_unmount(void) {
    for (int i = (int)ARRAY_SIZE(OW_PLACES) - 1; i >= 0; i--) {
        char to[16];
        snprintf(to, sizeof to, "/%s", OW_PLACES[i]);
        int rc = vfs_umount(to);
        if (rc && rc != -EINVAL) return rc;                             /* (-EINVAL: not bound any more, an earlier try took it away) */
    }
    return vfs_umount(OW_MOUNT);
}

void storage_shutdown(void) {
    if (!g_ow_dev[0]) return;                                           /* no volume, or its session ended already */
    int rc = ow_unbind_and_unmount();
    if (rc == -EBUSY) {
        int killed = 0, alive = 0;
        process_for_each(kill_cb, &killed);
        for (int waited = 0; waited < 3000; waited += 20) {              /* they end in their own context: give them the processor */
            alive = 0;
            process_for_each(alive_cb, &alive);
            if (!alive) break;
            task_sleep_ms(20);
        }
        VNode *root = vfs_root();
        if (current && current->proc && root && current->proc->cwd != root) {   /* the caller itself may stand in the volume */
            vnode_get(root);
            process_set_cwd(current->proc, root, "/");
        }
        rc = ow_unbind_and_unmount();
        klog("Keine", "the Outside World was in use at the shutdown: %d process%s ended first%s", killed, killed == 1 ? "" : "es",
             alive ? " (some did not end in 3 s)" : "");
    }
    if (rc) klog("Keine", "the OUTSIDEWORLD volume on %s cannot be unmounted at the shutdown (%d): it was synced but stays marked as in use, and the next start finds "
                 "its journal empty", g_ow_dev, rc);
    else klog("Keine", "the Outside World's session ended: the binds, then the volume on %s, unmounted clean", g_ow_dev);
    g_ow_dev[0] = 0;
}
