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
 * the policy through storage_disk_added(). Which volume wins when several carry the label (find_humanvillage; since 2026-12-15 no longer
 * "the first one found" among the internal disks): an internal partition that blk.rw= names, else the only internal one, and of two
 * internal ones that the command line does not tell apart neither. The boot-time call sees the internal disks (virtio, SATA, NVMe), so a
 * HUMANVILLAGE volume on one of them is mounted before any stick is looked at, and a stick's volume is then left alone with a line in
 * the log; with no internal one, the first stick's volume wins and later sticks are ignored the same way.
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

static bool part_guid(const BlockDev *d, u8 out[16]);
static bool guid_parse(const char *s, u8 out[16]);
static void guid_format(const u8 g[16], char *out, size_t cap);

static bool on_stick(const BlockDev *d) {
    const BlockDev *disk = whole_disk(d);
    return disk->driver && !strcmp(disk->driver, "usb-storage");
}

/* Does blk.rw= on the command line name D's partition (its own GPT GUID)? GT gets the GUID as text for the log ("unknown" without one: a disk without a GPT). */
static bool rw_named(const BlockDev *d, char *gt, size_t cap) {
    u8 g[16];
    bool has = part_guid(d, g);
    if (has) guid_format(g, gt, cap);
    else strlcpy(gt, "unknown", cap);
    char list[160];
    if (!has || !cmdline_value("blk.rw", list, sizeof list)) return false;
    for (char *p = list; *p;) {
        char *end = p;
        while (*end && *end != ',') end++;
        char save = *end;
        *end = 0;
        u8 want[16];
        bool hit = guid_parse(p, want) && !memcmp(want, g, 16);
        *end = save;
        if (hit) return true;
        p = save ? end + 1 : end;
    }
    return false;
}

/*
 * Finds the volume that is meant to be the Human Village; NULL if there is none or if it is not clear which (*refused is then set: the line was said). A volume
 * is one by its GPT partition name (no I/O needed) or by its FAT label (one boot sector read per FAT-typed partition). With `only`, just that disk (and its
 * partitions) is searched and its first volume returned: used to say that a stick also holds one when /HumanVillage is taken already.
 *
 * Which of several, since 2026-12-15 (the rule F7 of docs/reviews/2026-12-08-phase4.md gave OUTSIDEWORLD; it was "the first one found", and SATA is probed
 * before NVMe, so a second disk's lookalike won on a machine like the Dell):
 *   - an internal partition that blk.rw= names (its own GPT GUID: the Dell's command line names its HUMANVILLAGE partition so) is used, every other one is left
 *     alone with a line; two that it names (a copy of a whole disk carries the same GUIDs) are both left alone;
 *   - otherwise one internal volume is used, and of two or more internal ones none is: one line names each with its GUID, and the homes stay in RAM;
 *   - a stick's volume is used only when no internal disk holds one, and of several sticks the first one found wins, as before (machines that keep the Human
 *     Village on a stick: they have no internal one, and the sticks come one at a time through storage_disk_added).
 */
#define HV_MAX 8

static BlockDev *find_humanvillage(const BlockDev *only, const char **how, bool *refused) {
    BlockDev *cand[HV_MAX];
    const char *hows[HV_MAX];
    int n = 0;
    *refused = false;
    for (int pass = 0; pass < 2; pass++) {                           /* 1. GPT partition names, 2. FAT volume labels: a partition with both counts once */
        for (BlockDev *d = blk_first(); d; d = blk_next(d)) {
            if (only && whole_disk(d) != only) continue;
            bool seen = false;
            for (int i = 0; i < n; i++) if (cand[i] == d) seen = true;
            if (seen) continue;
            const char *m = NULL;
            if (pass == 0) {
                if (d->label[0] && label_is_humanvillage(d->label)) m = "partition label";
            } else if (d->parent ? fat_typed(d) : !has_children(d)) {
                char label[16];
                if (probe_fat_label(d, label) && label_is_humanvillage(label)) {
                    if (!d->label[0]) strlcpy(d->label, label, sizeof d->label);       /* lsblk and blk_find_label() know it from now on */
                    m = "FAT volume label";
                }
            }
            if (!m) continue;
            if (n == HV_MAX) { klog("Keine", "ignoring a HUMANVILLAGE volume on %s: more than %d of them", d->name, HV_MAX); continue; }
            cand[n] = d;
            hows[n++] = m;
        }
    }
    if (!n) return NULL;
    if (only) { *how = hows[0]; return cand[0]; }

    char gt[HV_MAX][40], list[200] = "";
    int internal = 0, named = 0, win = -1, first_internal = -1, first_stick = -1;
    for (int i = 0; i < n; i++) {
        bool stick = on_stick(cand[i]);
        bool rw = rw_named(cand[i], gt[i], sizeof gt[i]) && !stick;
        if (stick) { if (first_stick < 0) first_stick = i; continue; }
        if (first_internal < 0) first_internal = i;
        internal++;
        if (rw) { named++; win = i; }
        size_t used = strlen(list);
        snprintf(list + used, sizeof list - used, "%s%s (%s)", used ? ", " : "", cand[i]->name, gt[i]);
    }
    if (named > 1) {
        klog("Keine", "blk.rw= on the command line names %d HUMANVILLAGE volumes (%s; a copy of a whole disk carries its GUIDs): none is used, homes stay in RAM "
             "(tmpfs)", named, list);
        *refused = true;
        return NULL;
    }
    if (!named && internal > 1) {
        klog("Keine", "%d HUMANVILLAGE volumes: %s. None is used, since another disk could carry a lookalike of the machine's own; blk.rw=GUID on the kernel command "
             "line names the one to use. Homes stay in RAM (tmpfs)", internal, list);
        for (int i = 0; i < n; i++)
            if (on_stick(cand[i])) klog("Keine", "%s holds a HUMANVILLAGE volume too (%s), but a stick's is used only when no internal disk holds one", cand[i]->name, hows[i]);
        *refused = true;
        return NULL;
    }
    if (!named) win = internal ? first_internal : first_stick;
    for (int i = 0; i < n; i++) {
        if (i == win) continue;
        if (named) klog("Keine", "ignoring the HUMANVILLAGE volume on %s (partition GUID %s): blk.rw= on the command line names another one", cand[i]->name, gt[i]);
        else klog("Keine", "ignoring a second HUMANVILLAGE volume on %s", cand[i]->name);
    }
    *how = hows[win];
    return cand[win];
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
    bool refused = false;
    if (humanvillage_mounted(holder, sizeof holder)) {
        const char *how = "";
        BlockDev *other = added ? find_humanvillage(added, &how, &refused) : NULL;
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
    BlockDev *hv = find_humanvillage(NULL, &how, &refused);
    if (!hv) {
        if (refused) return;                                       /* (said: several, and none of them named) */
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
 *   2. Exactly one, and never the first of several: SATA is probed before NVMe, so "the first one found" was a second disk's whenever one carried a lookalike
 *      (docs/reviews/2026-12-08-phase4.md, F7). Of two candidates neither is used, with a line that gives each one's partition GUID; `outsideworld=GUID` on the
 *      command line names the one to use, and then every other candidate is left alone. A candidate the block layer keeps read-only (blk.ro, not named by blk.rw=)
 *      is not counted: it could not be mounted read-write anyway, and on a blk.ro machine (the Dell) blk.rw= names exactly the owner's own partitions.
 *   3. It is used only when the ext4 driver mounts it read-write (clean, no errors, every feature one it writes correctly): that is the check before the mount, and
 *      nothing is written to the volume before it. A volume that is not clean (a crash: e2fsck first), damaged or missing leaves the system as it always was, with
 *      the distribution's places in RAM, and one line from Keine says why.
 *   4. `nooutsideworld` on the kernel command line skips it.
 *   5. What is on the volume is read as hostile: nothing the kernel writes at boot goes through a symbolic link of it (F1, F2). Its usr, var, opt, srv and etc must be
 *      real directories of the volume or the volume is not used (a link there binds whatever it names: `etc -> /HumanVillage/reimu/notes` made a resident's FAT
 *      directory /etc, which she could then write); a link (or a pipe, socket or device node) at a name in etc/ that the start or the kernel's DHCP writes is
 *      removed with a line; TouhouOS's files go into etc/ under a new name that is renamed over the old one, which replaces a link instead of following it and
 *      never truncates the old file.
 *   6. /etc becomes the volume's only once TouhouOS's files are in its etc/ and read back as they were written (F6). A damaged etc/ or a full volume leaves /etc in
 *      RAM with the initrd's files, so root and the people can always log in (ssh too); the volume's usr, var, opt and srv are used all the same, and the next
 *      start tries etc/ again.
 *
 * The volume itself is mounted out of the way, on /.boundary/OutsideWorld (root's, 0700: hidden system metadata), and its usr/, var/, opt/ and srv/ are bind mounts
 * on /usr, /var, /opt and /srv (vfs.c, "bind mounts") before the initrd is unpacked: real mount points, so a Linux program sees a Linux-shaped root
 * (/proc/self/exe and realpath say /usr/..., /proc/mounts lists /usr as the volume's ext4, /usr/.. is /). The binds cover what the RAM root had there (the two
 * fallbacks of rule 3 are on the volume too). The initrd's files are unpacked into the RAM root as on a machine without the volume, /etc included; at the end of
 * the unpack (storage_outside_world_etc, called by initrd_unpack) its /etc files (TouhouOS's shared files: rule 4 of UNIFIED_ROOT.md) are put into the volume's
 * etc/, the volume's passwd, group and shadow set aside first (etc/.outside-passwd ...) because the initrd's land on theirs, and the volume's etc/ is bound on /etc.
 * That is still before init exists, so nothing is ever written to /etc between two places: the kernel's DHCP and router advertisements write resolv.conf only once
 * init runs. init merges the account files (user/sbin/init.c): root and the people from the initrd, every other account from the volume, but never one with an id
 * TouhouOS keeps for itself (etc_merge_accounts). Links at the top that the distribution keeps on the volume (lib32 -> usr/lib32) are made in the RAM root as well.
 * The homes stay on HUMANVILLAGE: the people's files, readable by Windows too.
 * ===================================================================================================================================================================== */

#define OW_NAME  "OUTSIDEWORLD"
#define OW_MOUNT "/.boundary/OutsideWorld"

static char g_ow_dev[32];                                               /* the volume's partition while its session lasts ("vda2"); "" without one */
static bool g_ow_etc_pending;                                           /* mounted, usr ... srv bound: etc/ waits for the initrd's files (storage_outside_world_etc) */

static bool outside_world_candidate(const BlockDev *d) {
    if (!d->parent || d->removed) return false;
    const BlockDev *disk = whole_disk(d);
    if (disk->driver && !strcmp(disk->driver, "usb-storage")) return false;
    return !memcmp(d->part_type_guid, GPT_GUID_LINUX_FS, 16) && !strcasecmp(d->label, OW_NAME) && !strcmp(d->fstype, "ext4") && !strcmp(d->fslabel, OW_NAME);
}

/* ---- which partition (rule 2) ---- */

static int guid_hex(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

/* A GUID as people write it ("0fc63daf-8483-4772-8e79-3d69d8477de4", either case) -> its 16 bytes in the order a GPT entry stores them (UEFI 2.x, appendix A: the
 * first three fields little-endian, the last two as written). */
static bool guid_parse(const char *s, u8 out[16]) {
    static const u8 order[16] = { 3, 2, 1, 0, 5, 4, 7, 6, 8, 9, 10, 11, 12, 13, 14, 15 };
    u8 raw[16];
    int n = 0;
    for (; *s; s++) {
        if (*s == '-') continue;
        int hi = guid_hex(s[0]), lo = s[1] ? guid_hex(s[1]) : -1;
        if (hi < 0 || lo < 0 || n >= 16) return false;
        raw[n++] = (u8)(hi << 4 | lo);
        s++;
    }
    if (n != 16) return false;
    for (int i = 0; i < 16; i++) out[order[i]] = raw[i];
    return true;
}

static void guid_format(const u8 g[16], char *out, size_t cap) {
    snprintf(out, cap, "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x", g[3], g[2], g[1], g[0], g[5], g[4], g[7], g[6],
             g[8], g[9], g[10], g[11], g[12], g[13], g[14], g[15]);
}

/* The partition's own GUID (the unique one of its GPT entry, not the type), read from the partition table of its disk (two sectors at most, read only). */
static bool part_guid(const BlockDev *d, u8 out[16]) {
    BlockDev *disk = d->parent;
    if (!disk || d->part_index < 1 || d->part_type_mbr || !disk->sector_size) return false;
    const u32 ss = disk->sector_size;
    u8 *buf = kmalloc(2 * (size_t)ss);
    bool ok = false;
    if (buf && blk_read(disk, 1, 1, buf) == 0 && !memcmp(buf, "EFI PART", 8)) {          /* the GPT header: entries at 72 (u64), count at 80, size at 84 */
        u64 entries = (u64)rd32(buf + 72) | (u64)rd32(buf + 76) << 32;
        u32 count = rd32(buf + 80), size = rd32(buf + 84);
        if ((u32)d->part_index <= count && size >= 128 && size <= 1024) {
            u64 at = (u64)(d->part_index - 1) * size;
            u32 off = (u32)(at % ss);
            if (blk_read(disk, entries + at / ss, off + 32 > ss ? 2 : 1, buf) == 0) {   /* the entry: its type at 0, its own GUID at 16 */
                memcpy(out, buf + off + 16, 16);
                ok = true;
            }
        }
    }
    kfree(buf);
    return ok;
}

/* The volume to use, or NULL; each partition left out gets its line. */
static BlockDev *ow_choose(void) {
    char text[64];
    u8 want[16];
    const bool named = cmdline_value("outsideworld", text, sizeof text);
    if (named && !guid_parse(text, want)) {
        klog("Keine", "outsideworld=%s is not a partition GUID (like 0fc63daf-8483-4772-8e79-3d69d8477de4): no OUTSIDEWORLD volume is used, the Linux distribution's "
             "places stay in RAM", text);
        return NULL;
    }
    BlockDev *ow = NULL, *labelled = NULL;
    int usable = 0, matched = 0;
    char gt[40], list[160] = "";
    for (BlockDev *d = blk_first(); d; d = blk_next(d)) {
        if (!outside_world_candidate(d)) {
            if (d->parent && !strcasecmp(d->label, OW_NAME) && !labelled) labelled = d;   /* the partition's name without the rest: said below */
            continue;
        }
        u8 g[16];
        bool has = part_guid(d, g);
        if (has) guid_format(g, gt, sizeof gt);
        else strlcpy(gt, "unknown", sizeof gt);
        if (named) {
            if (has && !memcmp(g, want, 16)) { ow = d; matched++; }
            else klog("Keine", "ignoring the OUTSIDEWORLD volume on %s (partition GUID %s): outsideworld= on the command line names another one", d->name, gt);
            continue;
        }
        if (d->readonly) {
            if (whole_disk(d)->ro_policy)
                klog("Keine", "ignoring the OUTSIDEWORLD volume on %s (partition GUID %s): its disk is kept read-only (blk.ro), so it could not be mounted "
                     "read-write; blk.rw=%s on the command line makes this one partition writable", d->name, gt, gt);
            else klog("Keine", "ignoring the OUTSIDEWORLD volume on %s (partition GUID %s): its disk is write-protected", d->name, gt);
            continue;
        }
        if (!ow) ow = d;
        usable++;
        size_t used = strlen(list);
        snprintf(list + used, sizeof list - used, "%s%s (%s)", used ? ", " : "", d->name, gt);
    }
    if (named && !ow) klog("Keine", "outsideworld=%s names no OUTSIDEWORLD volume of this machine: the Linux distribution's places stay in RAM", text);
    if (named && matched > 1) {                                         /* a copy of the whole disk carries the same partition GUIDs */
        klog("Keine", "outsideworld=%s names %d partitions (a copy of a disk carries its GUIDs): none is used, the Linux distribution's places stay in RAM", text,
             matched);
        return NULL;
    }
    if (!named && usable > 1) {
        klog("Keine", "%d OUTSIDEWORLD volumes: %s. None is used, since another disk could carry a lookalike of the machine's own; outsideworld=GUID on the kernel "
             "command line names the one to use. The Linux distribution's places stay in RAM", usable, list);
        return NULL;
    }
    if (!ow && labelled) {
        char has[64];
        if (labelled->fstype[0]) snprintf(has, sizeof has, "%s labelled '%s'", labelled->fstype, labelled->fslabel);
        else snprintf(has, sizeof has, "no ext2/3/4 filesystem");
        klog("Keine", "the partition %s is named OUTSIDEWORLD but is not the Linux distribution's volume (that needs the type 'Linux filesystem data', an internal disk "
             "and an ext4 filesystem labelled OUTSIDEWORLD; it has %s): it is not used, the Linux distribution's places stay in RAM", labelled->name, has);
    }
    return ow;
}

/* ---- what is on the volume (rule 5) ---- */

enum { OW_NONE, OW_FILE, OW_DIR, OW_LINK, OW_NODE };                   /* nothing there; a regular file; a directory; a symbolic link; a pipe, socket or device node */

/* What PATH is, its last name not followed; -errno when it cannot be looked up (a damaged directory says EIO). */
static int ow_kind(const char *path, struct gstat *st) {
    struct gstat own;
    if (!st) st = &own;
    int rc = vfs_stat(path, NULL, NULL, LOOKUP_NOFOLLOW, st);
    if (rc == -ENOENT) return OW_NONE;
    if (rc) return rc;
    return S_ISREG(st->st_mode) ? OW_FILE : S_ISDIR(st->st_mode) ? OW_DIR : S_ISLNK(st->st_mode) ? OW_LINK : OW_NODE;
}

/* "a symbolic link to X", "a directory" ... for the log. */
static void ow_what(const char *path, int kind, char *out, size_t cap) {
    if (kind == OW_LINK) {
        char t[64];
        ssize_t n = vfs_readlink(path, t, sizeof t - 1, NULL, NULL);
        t[n > 0 ? n : 0] = 0;
        snprintf(out, cap, "a symbolic link to %s", t);
    } else if (kind < 0) snprintf(out, cap, "a name that cannot be looked up (%d)", kind);
    else snprintf(out, cap, "%s", kind == OW_FILE ? "a file" : kind == OW_DIR ? "a directory" : kind == OW_NODE ? "a pipe, socket or device node" : "missing");
}

static bool ow_place(const char *path, bool dir) {
    int rc = dir ? vfs_mkdir(path, 0755, NULL, NULL) : 0;
    if (rc && rc != -EEXIST) { klog("Keine", "the Outside World: cannot make %s (%d)", path, rc); return false; }
    return true;
}

/* The places a distribution owns (each bound on /NAME; etc last: it is bound after the initrd's files are in, storage_outside_world_etc), the account files set
 * aside for init's merge, and the file the kernel's DHCP writes into /etc. */
static const char *const OW_PLACES[] = { "usr", "var", "opt", "srv", "etc" };
#define OW_EARLY 4                                                      /* usr, var, opt, srv: bound before the initrd is unpacked */
static const char *const OW_ACCOUNTS[] = { "passwd", "group", "shadow" };
#define OW_DHCP "resolv.conf"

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

/* The distribution's places move onto the volume. On the volume: usr/ (with bin, sbin, lib, lib64), var/, opt/, srv/, etc/, and the two fallbacks of rule 3 when
 * usr/bin has neither the distribution's sh and env nor ours. In the RAM root: /opt and /srv are made, and usr, var, opt and srv of the volume are bound on /usr ...
 * /srv (etc waits for the initrd: storage_outside_world_etc). 0; -1 when something could not be made or bound (the binds made are taken away), -2 when a place is
 * not a real directory of the volume (rule 5, said in a line): the volume is let go again either way. */
static int ow_switch_places(const char *dev) {
    struct gstat top, st;
    if (vfs_stat(OW_MOUNT, NULL, NULL, 0, &top)) return -1;
    for (unsigned i = 0; i < ARRAY_SIZE(OW_PLACES); i++) {             /* all five are looked at before anything is made */
        char p[64], what[112];
        snprintf(p, sizeof p, OW_MOUNT "/%s", OW_PLACES[i]);
        int k = ow_kind(p, &st);
        if (k == OW_NONE || (k == OW_DIR && st.st_dev == top.st_dev)) continue;
        if (k == OW_DIR) snprintf(what, sizeof what, "the root of another filesystem");
        else ow_what(p, k, what, sizeof what);
        klog("Keine", "the OUTSIDEWORLD volume on %s is not used: its %s is %s, and only a real directory of the volume is bound on /%s (a link there would make any "
             "directory of the machine /%s)", dev, OW_PLACES[i], what, OW_PLACES[i], OW_PLACES[i]);
        return -2;
    }
    for (unsigned i = 0; i < ARRAY_SIZE(OW_PLACES); i++) {
        char p[64];
        snprintf(p, sizeof p, OW_MOUNT "/%s", OW_PLACES[i]);
        if (!ow_place(p, true)) return -1;                              /* (a missing one: mkdir never follows its last name) */
    }
    static const char *const vol_dirs[] = { OW_MOUNT "/usr/bin", OW_MOUNT "/usr/sbin", OW_MOUNT "/usr/lib", OW_MOUNT "/usr/lib64" };
    for (unsigned i = 0; i < ARRAY_SIZE(vol_dirs); i++) if (!ow_place(vol_dirs[i], true)) return -1;   /* (inside a real usr/: mkdir never follows its last name) */
    if (ow_kind(OW_MOUNT "/usr/bin", NULL) == OW_DIR) {                 /* the fallbacks go into a real usr/bin only (rule 5) */
        if (ow_kind(OW_MOUNT GAP_FALLBACK_SH, NULL) == OW_NONE) vfs_symlink(GAP_SHELL, OW_MOUNT GAP_FALLBACK_SH, NULL, NULL);
        if (ow_kind(OW_MOUNT GAP_FALLBACK_ENV, NULL) == OW_NONE) vfs_symlink(GAP_ENV, OW_MOUNT GAP_FALLBACK_ENV, NULL, NULL);
    }
    ow_place("/opt", true);
    ow_place("/srv", true);
    int bound = 0, rc = 0;
    for (unsigned i = 0; i < OW_EARLY && !rc; i++, bound += !rc) {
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
    BlockDev *ow = ow_choose();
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
    if (ow_switch_places(ow->name) < 0) {
        vfs_umount(OW_MOUNT);
        klog("Keine", "the OUTSIDEWORLD volume on %s was let go again: the Linux distribution's places stay in RAM", ow->name);
        return;
    }
    strlcpy(g_ow_dev, ow->name, sizeof g_ow_dev);
    g_ow_etc_pending = true;
}

/* ---- etc/: TouhouOS's files go in, and only then is it bound on /etc (rules 5 and 6) ---- */

typedef struct { char name[40]; void *data; size_t len; u32 mode; } OwFile;
#define OW_FILES_MAX 16                                                 /* the initrd brings seven (tools/build.py, SHARED_ETC) */

static bool ow_is_account(const char *name) {
    for (unsigned i = 0; i < ARRAY_SIZE(OW_ACCOUNTS); i++) if (!strcmp(name, OW_ACCOUNTS[i])) return true;
    return false;
}

/* A name in the volume's etc/ that the start or the DHCP writes: a link, pipe, socket or device node there is removed (one line), a directory refuses etc/ when
 * the name must be a file. 0, or -errno with WHY filled in. */
static int ow_clear(const char *name, bool must_be_file, char *why, size_t cap) {
    char path[72], what[112];
    snprintf(path, sizeof path, OW_MOUNT "/etc/%s", name);
    int k = ow_kind(path, NULL);
    if (k == OW_NONE || k == OW_FILE || (k == OW_DIR && !must_be_file)) return 0;
    ow_what(path, k, what, sizeof what);
    if (k == OW_LINK || k == OW_NODE) {
        int rc = vfs_unlink(path, NULL, NULL);
        if (!rc) {
            klog("Keine", "the Outside World: etc/%s on the volume was %s: removed, so that nothing the start writes goes through it", name, what);
            return 0;
        }
        snprintf(why, cap, "etc/%s is %s and cannot be removed (%d)", name, what, rc);
        return rc;
    }
    snprintf(why, cap, "etc/%s is %s", name, what);
    return k < 0 ? k : -EISDIR;
}

/* DATA becomes the volume's etc/NAME the way etc_write_atomic writes a file (user/libc/src/etcstore.c): NAME.new is made anew (whatever is there goes first;
 * O_CREAT | O_EXCL | O_NOFOLLOW), written whole and renamed over NAME, which replaces a link instead of following it and never truncates the old file, so a
 * write that fails (a full volume) leaves NAME as it was. An account file is set aside as .outside-NAME for init's merge just before the rename, unless an earlier
 * start left one there that was not merged yet (then NAME is the initrd's copy of that start). 0 or -errno. */
static int ow_install(const OwFile *f) {
    char path[72], tmp[80], aside[80];
    snprintf(path, sizeof path, OW_MOUNT "/etc/%s", f->name);
    snprintf(tmp, sizeof tmp, "%s.new", path);
    int rc = ow_kind(tmp, NULL);
    if (rc == OW_DIR) return -EISDIR;
    if (rc < 0) return rc;
    if (rc != OW_NONE && (rc = vfs_unlink(tmp, NULL, NULL))) return rc;
    File *file;
    if ((rc = vfs_open(tmp, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, f->mode, NULL, NULL, &file))) return rc;
    for (size_t done = 0; done < f->len;) {
        ssize_t w = vfs_write(file, (const u8 *)f->data + done, f->len - done);
        if (w <= 0) { rc = w < 0 ? (int)w : -EIO; break; }
        done += (size_t)w;
    }
    file_put(file);
    if (!rc && ow_is_account(f->name)) {
        snprintf(aside, sizeof aside, OW_MOUNT "/etc/.outside-%s", f->name);
        if (ow_kind(aside, NULL) == OW_NONE && ow_kind(path, NULL) == OW_FILE) rc = vfs_rename(path, aside, NULL, NULL);
    }
    if (!rc) rc = vfs_rename(tmp, path, NULL, NULL);
    if (rc) vfs_unlink(tmp, NULL, NULL);
    return rc;
}

/* Does the volume's etc/NAME read back as F's text? 0, or -errno (-EIO: it differs). */
static int ow_read_back(const OwFile *f) {
    char path[72];
    snprintf(path, sizeof path, OW_MOUNT "/etc/%s", f->name);
    File *file;
    int rc = vfs_open(path, O_RDONLY | O_NOFOLLOW, 0, NULL, NULL, &file);
    if (rc) return rc;
    u8 *buf = kmalloc(512);
    size_t at = 0;
    while (buf) {
        ssize_t r = vfs_read(file, buf, 512);
        if (r < 0) { rc = (int)r; break; }
        if (r == 0) { if (at != f->len) rc = -EIO; break; }
        if (at + (size_t)r > f->len || memcmp(buf, (const u8 *)f->data + at, (size_t)r)) { rc = -EIO; break; }
        at += (size_t)r;
    }
    if (!buf) rc = -ENOMEM;
    kfree(buf);
    file_put(file);
    return rc;
}

/* The initrd's /etc files, as initrd_unpack wrote them into the RAM /etc (which the bind is not covering yet). Returns how many. */
static int ow_initrd_files(OwFile *files, int max) {
    VNode *etc;
    if (vfs_lookup("/etc", NULL, NULL, 0, &etc) != 0) return 0;
    int n = 0;
    u64 idx = 0;
    for (u32 k = 0; etc->ops->readdir && k < 256 && n < max; k++) {
        DirEntry de;
        de.next = 0;
        if (etc->ops->readdir(etc, idx, &de) <= 0) break;
        idx = de.next ? de.next : idx + 1;
        if (de.type != DT_REG || strlen(de.name) >= sizeof files[n].name - 8) continue;
        char path[64];
        snprintf(path, sizeof path, "/etc/%s", de.name);
        struct gstat st;
        OwFile *f = &files[n];
        if (vfs_stat(path, NULL, NULL, LOOKUP_NOFOLLOW, &st) || !S_ISREG(st.st_mode) || vfs_read_file(path, &f->data, &f->len)) continue;
        strlcpy(f->name, de.name, sizeof f->name);
        f->mode = st.st_mode & 0777;
        n++;
    }
    vnode_put(etc);
    return n;
}

/* Called at the end of initrd_unpack (kernel/fs/initrd.c), before init exists: the initrd's /etc files go into the volume's etc/, and the volume's etc/ becomes
 * /etc once they read back as written; otherwise /etc stays the RAM one, which holds them already (rule 6). */
void storage_outside_world_etc(void) {
    if (!g_ow_etc_pending) return;
    g_ow_etc_pending = false;
    OwFile *files = kzalloc(sizeof(OwFile) * OW_FILES_MAX);
    char why[160] = "";
    int n = files ? ow_initrd_files(files, OW_FILES_MAX) : 0, rc = files ? 0 : -ENOMEM;
    if (rc) snprintf(why, sizeof why, "no memory for the initrd's /etc files");
    else if (!n) { rc = -ENOENT; snprintf(why, sizeof why, "the initrd brought no /etc files"); }
    for (int i = 0; !rc && i < n; i++) rc = ow_clear(files[i].name, true, why, sizeof why);           /* first the names, before anything is written */
    for (unsigned i = 0; !rc && i < ARRAY_SIZE(OW_ACCOUNTS); i++) {
        char aside[24];
        snprintf(aside, sizeof aside, ".outside-%s", OW_ACCOUNTS[i]);
        rc = ow_clear(aside, true, why, sizeof why);
    }
    if (!rc) rc = ow_clear(OW_DHCP, false, why, sizeof why);
    for (int i = 0; !rc && i < n; i++)
        if ((rc = ow_install(&files[i]))) snprintf(why, sizeof why, "TouhouOS's %s cannot be written there (%d%s)", files[i].name, rc,
                                                   rc == -ENOSPC ? ": the volume is full" : rc == -EIO ? ": an I/O error, or etc/ is damaged" : "");
    for (int i = 0; !rc && i < n; i++)
        if ((rc = ow_read_back(&files[i]))) snprintf(why, sizeof why, "its %s does not read back as written (%d)", files[i].name, rc);
    if (!rc && (rc = vfs_bind(OW_MOUNT "/etc", "/etc"))) snprintf(why, sizeof why, "etc/ cannot be bound on /etc (%d)", rc);
    for (int i = 0; files && i < n; i++) kfree(files[i].data);
    kfree(files);
    if (rc) {
        klog("Keine", "the Outside World: the volume's etc/ is not used (%s): /etc stays in RAM with the initrd's files, so root and the people can log in; the next "
             "start tries again%s", why, rc == -ENOSPC ? " (make room on the volume: its usr, var, opt and srv are mounted)" : "");
        klog("Keine", "the Outside World is on %s (partition and ext4 label OUTSIDEWORLD), mounted on " OW_MOUNT ": its usr, var, opt and srv are bound on /usr, /var, "
             "/opt and /srv; /etc is the RAM one", g_ow_dev);
        return;
    }
    klog("Keine", "the Outside World is on %s (partition and ext4 label OUTSIDEWORLD), mounted on " OW_MOUNT ": its usr, var, opt, srv and etc are bound on /usr, "
         "/var, /opt, /srv and /etc", g_ow_dev);
}

/* ---- the end of the session: a clean poweroff, restart or halt leaves the volume clean ----
 * A journaled ext4 volume says needs_recovery from its read-write mount to its unmount, and a shutdown that only syncs leaves it so: every start would then look
 * like one after a crash, and a real crash could not be told apart. So every shutdown path (the reboot call, the power button, the kernel shell), after its last
 * sync, calls storage_shutdown(): the binds go first (etc, srv, opt, var, usr), then the volume is unmounted, which writes everything and clears needs_recovery
 * (the ext4 driver's unmount). A volume still in use (a Linux program running from /usr, a file open on it, a shell standing in it) cannot be unmounted. Then the
 * caller is moved to / (it may stand in the volume itself), and the other user processes are asked to end as Linux's shutdown asks them: SIGTERM (and SIGCONT,
 * so that a stopped one hears it; init and the caller excepted), with up to 2 s to finish what they are doing (a dpkg between two steps: docs/reviews/2026-12-08-
 * phase4.md, F8; until then they had SIGKILL at once); only when the volume is still in use after that is every one of them killed (SIGKILL, up to 3 s more). The
 * unmount is tried every 20 ms meanwhile, so the shutdown goes on the moment the volume is free (init starts a new session for the one that ended, which never
 * stands in the volume: waiting until no process is left would always wait the whole time). When it still cannot be unmounted, the log says so and the volume
 * keeps needs_recovery: the next start finds its journal empty, which is the safe side. */

#define OW_TERM_MS 2000
#define OW_KILL_MS 3000

typedef struct { int sig, sent; } OwSignal;

static void signal_cb(Process *p, void *ctx) {                          /* every user process but init and the caller */
    OwSignal *s = ctx;
    if (p->state != PROC_RUNNING || p == g_init_proc || (current && p == current->proc)) return;
    signal_send(p, s->sig);
    if (s->sig == SIGTERM) signal_send(p, SIGCONT);
    s->sent++;
}

static int ow_unbind_and_unmount(void) {
    for (int i = (int)ARRAY_SIZE(OW_PLACES) - 1; i >= 0; i--) {
        char to[16];
        snprintf(to, sizeof to, "/%s", OW_PLACES[i]);
        int rc = vfs_umount(to);
        if (rc && rc != -EINVAL) return rc;                             /* (-EINVAL: not bound, or not any more: /etc left in RAM, an earlier try) */
    }
    return vfs_umount(OW_MOUNT);
}

/* Tries the unmount every 20 ms for up to MS milliseconds (the processes end in their own context: the processor is theirs meanwhile). The last result; *TOOK
 * gets the time it took. */
static int ow_unmount_within(int ms, int *took) {
    for (int waited = 0;; waited += 20) {
        int rc = ow_unbind_and_unmount();
        *took = waited;
        if (rc != -EBUSY || waited >= ms) return rc;
        task_sleep_ms(20);
    }
}

void storage_shutdown(void) {
    if (!g_ow_dev[0]) return;                                           /* no volume, or its session ended already */
    int rc = ow_unbind_and_unmount();
    if (rc == -EBUSY) {
        VNode *root = vfs_root();
        if (current && current->proc && root && current->proc->cwd != root) {   /* the caller itself may stand in the volume */
            vnode_get(root);
            process_set_cwd(current->proc, root, "/");
        }
        rc = ow_unbind_and_unmount();
    }
    if (rc == -EBUSY) {
        OwSignal term = { SIGTERM, 0 }, kill = { SIGKILL, 0 };
        int took = 0, took_kill = 0;
        process_for_each(signal_cb, &term);
        rc = ow_unmount_within(OW_TERM_MS, &took);
        if (rc == -EBUSY) {
            process_for_each(signal_cb, &kill);
            rc = ow_unmount_within(OW_KILL_MS, &took_kill);
        }
        if (kill.sent)
            klog("Keine", "the Outside World was in use at the shutdown: %d process%s asked to end (SIGTERM); still in use after %d s, so %d killed (SIGKILL)%s",
                 term.sent, term.sent == 1 ? "" : "es", OW_TERM_MS / 1000, kill.sent, rc ? "" : ", and then it was free");
        else
            klog("Keine", "the Outside World was in use at the shutdown: %d process%s asked to end (SIGTERM), the volume free after %d ms", term.sent,
                 term.sent == 1 ? "" : "es", took);
    }
    if (rc) klog("Keine", "the OUTSIDEWORLD volume on %s cannot be unmounted at the shutdown (%d): it was synced but stays marked as in use, and the next start finds "
                 "its journal empty", g_ow_dev, rc);
    else klog("Keine", "the Outside World's session ended: the binds, then the volume on %s, unmounted clean", g_ow_dev);
    g_ow_dev[0] = 0;
}
