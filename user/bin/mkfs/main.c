/*
 * mkfs, mkfs.ext4, mkfs.ext3, mkfs.ext2, mke2fs, mkoutside: Kappa's workshop makes a new ext2/ext3/ext4 volume (docs/EXT4.md, "Making a volume").
 *
 *   mkfs.ext4 [-n] [-F] [-q] [-b BLOCKSIZE] [-N INODES] [-i BYTES] [-I INODESIZE] [-m PERCENT] [-L LABEL] [-O FEATURE,...] [-j] [-J size=MIB]
 *             [-U UUID] [-E OPTION,...] [-t TYPE] [-T USAGE] DEVICE [SIZE]
 *   mkoutside [-n] [-F] [...] DEVICE          the same with the label OUTSIDEWORLD, after checking that the kernel will take the partition as the
 *                                             Linux distribution's volume (docs/UNIFIED_ROOT.md, phase 4; nothing of the partition table is changed)
 *
 * The defaults are those of a current mke2fs -t ext4 (ext4mk.c says which and where they come from). The volume is written by ext4mk.c; this file is
 * the command line and the rules about the device:
 *   - a block device only when root asks, when it is not mounted (nor a partition of it, nor the disk it is on), when it is not a whole disk that holds
 *     partitions, not the EFI partition the system started from, and when the kernel lets it be written: under blk.ro an internal disk is read-only
 *     unless blk.rw= names the partition, and mkfs never asks for more (no BLKWRUNLOCK: that is the installer's, for a whole disk);
 *   - the user types the device's name back before anything is written (-F skips the question; -n says what would be made and writes nothing);
 *   - an image file (any regular file) is written as it is; given a SIZE it is made or grown to that size.
 * The same source builds on a Linux host (tests/host/test_mkfs_ext4.py), where it writes image files only.
 */
#ifdef __linux__
#define _GNU_SOURCE                     /* fallocate (the host build) */
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdbool.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <time.h>
#include <sys/stat.h>
#include <sys/ioctl.h>
#include "ext4mk.h"
#include "ext4fmt.h"

#ifdef __linux__
#include <sys/random.h>
#include <linux/falloc.h>
#define HOST 1
#else
#include <gensokyo.h>
#include <blkabi.h>
#define HOST 0
#endif

#define BLKFLSBUF 0x1261                /* flush the disk's write cache (as Linux numbers it; kernel/drivers/blk.c) */
#define OW_NAME   "OUTSIDEWORLD"

static const char *g_prog = "mkfs.ext4";
static bool g_quiet, g_shown;

static void say(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void say(const char *fmt, ...) {
    if (g_quiet) return;
    va_list ap;
    va_start(ap, fmt);
    printf("%s: ", g_prog);
    vprintf(fmt, ap);
    printf("\n");
    va_end(ap);
}

static int refuse(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static int refuse(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    fflush(stdout);
    fprintf(stderr, "%s: ", g_prog);
    vfprintf(stderr, fmt, ap);
    fprintf(stderr, "\n");
    va_end(ap);
    return 1;
}

static void usage(bool outside) {
    if (outside)
        fprintf(stderr, "usage: mkoutside [-n] [-F] [-q] [-b BLOCKSIZE] [-N INODES] [-i BYTES-PER-INODE] [-m PERCENT] [-O FEATURES] [-J size=MIB] DEVICE\n"
                        "  makes the Linux distribution's ext4 volume (label OUTSIDEWORLD) on a GPT partition that the kernel takes as such (see mkoutside(8))\n");
    else
        fprintf(stderr, "usage: %s [-n] [-F] [-q] [-t ext2|ext3|ext4] [-b BLOCKSIZE] [-N INODES] [-i BYTES-PER-INODE] [-I INODE-SIZE] [-m PERCENT]\n"
                        "          [-L LABEL] [-O [^]FEATURE,...] [-j] [-J size=MIB] [-U UUID] [-E root_owner=UID:GID,hash_seed=UUID,assume_zeroed] [-T USAGE]\n"
                        "          DEVICE [SIZE]\n"
                        "  -n  say what would be made, write nothing      -F  do not ask for the device's name\n", g_prog);
}

/* ---------------------------------------------------------------------------------------------- the device */

typedef struct {
    int fd;
    bool block;                         /* a block device (else an image file) */
    uint64_t bytes;
    char path[160], name[160];
} Dev;

static int dev_write(void *ctx, uint64_t off, const void *buf, size_t n) {
    Dev *d = ctx;
    size_t done = 0;
    if (lseek(d->fd, (off_t)off, SEEK_SET) < 0) return -(errno ? errno : EIO);
    while (done < n) {
        ssize_t r = write(d->fd, (const uint8_t *)buf + done, n - done);
        if (r <= 0) return r < 0 ? -(errno ? errno : EIO) : -EIO;
        done += (size_t)r;
    }
    return 0;
}

#if HOST
/* An image file on the host: a hole reads as zeros, so zeroing punches one (what mke2fs's discard does); where that does not work, zeros are written. */
static int dev_zero(void *ctx, uint64_t off, uint64_t n) {
    Dev *d = ctx;
    if (!d->block && fallocate(d->fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, (off_t)off, (off_t)n) == 0) return 0;
    static const uint8_t z[1 << 16];
    while (n) {
        size_t k = n > sizeof z ? sizeof z : (size_t)n;
        int rc = dev_write(ctx, off, z, k);
        if (rc) return rc;
        off += k;
        n -= k;
    }
    return 0;
}
#endif

static int dev_flush(void *ctx) {
    Dev *d = ctx;
#if HOST
    return fsync(d->fd) == 0 ? 0 : -EIO;
#else
    if (d->block && ioctl(d->fd, BLKFLSBUF, NULL) < 0) return -(errno ? errno : EIO);
    return 0;
#endif
}

/* On a terminal, a volume of more than 256 MiB of writing says how far it is, in steps of 5 %. */
static void progress(void *ctx, uint64_t done, uint64_t total) {
    static int last = -1;
    if (g_quiet || total < (256ull << 20) || !isatty(1)) return;
    int pct = (int)(done * 100 / total);
    if (pct > 100) pct = 100;
    if (pct / 5 == last / 5) return;
    last = pct;
    printf("\r%s: writing ... %d %%", g_prog, pct);
    fflush(stdout);
    g_shown = true;
}

static int read_at(int fd, uint64_t off, void *buf, size_t n) {
    if (lseek(fd, (off_t)off, SEEK_SET) < 0) return -1;
    size_t done = 0;
    while (done < n) {
        ssize_t r = read(fd, (uint8_t *)buf + done, n - done);
        if (r <= 0) return -1;
        done += (size_t)r;
    }
    return 0;
}

/* What the device holds now, in words (for the question and -n): a file system's kind and label, a partition table, or nothing known. */
static void holds(int fd, char *out, size_t cap) {
    uint8_t *b = calloc(1, 72 * 1024);
    out[0] = 0;
    if (!b || read_at(fd, 0, b, 72 * 1024)) { if (b) free(b); snprintf(out, cap, "(cannot be read)"); return; }
    const uint8_t *sb = b + 1024;
    if (sb[0x38] == 0x53 && sb[0x39] == 0xEF) {
        uint32_t inc = sb[0x60] | sb[0x61] << 8 | sb[0x62] << 16 | (uint32_t)sb[0x63] << 24, comp = sb[0x5C] | sb[0x5D] << 8;
        char label[17] = "";
        memcpy(label, sb + 0x78, 16);
        snprintf(out, cap, "an %s file system%s%s%s", (inc & 0x40) ? "ext4" : (comp & 4) ? "ext3" : "ext2", label[0] ? " labelled '" : "", label, label[0] ? "'" : "");
    } else if (!memcmp(b + 3, "NTFS    ", 8)) snprintf(out, cap, "an NTFS file system");
    else if (!memcmp(b + 3, "EXFAT   ", 8)) snprintf(out, cap, "an exFAT file system");
    else if (b[510] == 0x55 && b[511] == 0xAA && (!memcmp(b + 82, "FAT32", 5) || !memcmp(b + 54, "FAT1", 4))) {
        char label[12] = "";
        memcpy(label, !memcmp(b + 82, "FAT32", 5) ? b + 71 : b + 43, 11);
        for (int i = 10; i >= 0 && label[i] == ' '; i--) label[i] = 0;
        snprintf(out, cap, "a FAT file system%s%s%s", label[0] && strcmp(label, "NO NAME") ? " labelled '" : "", label[0] && strcmp(label, "NO NAME") ? label : "",
                 label[0] && strcmp(label, "NO NAME") ? "'" : "");
    } else if (!memcmp(b + 512, "EFI PART", 8)) snprintf(out, cap, "a GPT partition table");
    else if (!memcmp(b + 4086, "SWAPSPACE2", 10)) snprintf(out, cap, "a Linux swap area");
    else if (!memcmp(b, "LUKS\xba\xbe", 6)) snprintf(out, cap, "a LUKS encrypted volume");
    else if (b[510] == 0x55 && b[511] == 0xAA) snprintf(out, cap, "an MBR partition table or a boot sector");
    else {
        bool zero = true;
        for (size_t i = 0; i < 72 * 1024 && zero; i++) zero = !b[i];
        snprintf(out, cap, zero ? "nothing (its first 72 KiB are zeros)" : "nothing this mkfs recognises");
    }
    free(b);
}

#if !HOST
/* /proc/partitions: name size(bytes) sector-size ro parent start label driver model */
typedef struct { char name[32], parent[32], label[48], driver[24], model[64]; uint64_t size, start; unsigned ss; int ro; } Row;
static Row g_rows[96];
static int g_nrows;

static void load_rows(void) {
    FILE *f = fopen("/proc/partitions", "r");
    if (!f) return;
    char line[256];
    while (g_nrows < (int)(sizeof g_rows / sizeof g_rows[0]) && fgets(line, sizeof line, f)) {
        Row *r = &g_rows[g_nrows];
        unsigned long long size, start;
        memset(r, 0, sizeof *r);
        if (sscanf(line, "%31s %llu %u %d %31s %llu %47s %23s %63[^\n]", r->name, &size, &r->ss, &r->ro, r->parent, &start, r->label, r->driver, r->model) < 8) continue;
        r->size = size;
        r->start = start;
        g_nrows++;
    }
    fclose(f);
}

static Row *row(const char *name) {
    for (int i = 0; i < g_nrows; i++) if (!strcmp(g_rows[i].name, name)) return &g_rows[i];
    return NULL;
}

/* Is NAME mounted, or a partition of it, or the disk it is on? (/proc/mounts names what the kernel mounted from, bind mounts included.) */
static bool mounted(const char *name, char *where, size_t cap) {
    FILE *f = fopen("/proc/mounts", "r");
    if (!f) return false;
    char line[512], src[128], dst[256];
    bool found = false;
    Row *me = row(name);
    while (!found && fgets(line, sizeof line, f)) {
        if (sscanf(line, "%127s %255s", src, dst) != 2 || strncmp(src, "/dev/", 5)) continue;
        Row *r = row(src + 5);
        if (!strcmp(src + 5, name) || (r && !strcmp(r->parent, name)) || (me && !strcmp(me->parent, src + 5))) {
            snprintf(where, cap, "%s on %s", src, dst);
            found = true;
        }
    }
    fclose(f);
    return found;
}

/* The partition the loader was read from (/proc/bootdisk "device PART DISK" lines name the candidates). */
static bool is_boot_partition(const char *name) {
    FILE *f = fopen("/proc/bootdisk", "r");
    if (!f) return false;
    char line[160], key[32], v1[64], v2[64];
    bool found = false;
    while (!found && fgets(line, sizeof line, f))
        if (sscanf(line, "%31s %63s %63s", key, v1, v2) >= 2 && !strcmp(key, "device") && !strcmp(v1, name)) found = true;
    fclose(f);
    return found;
}

static char g_part_guid[40];            /* mkoutside: the partition's own GPT GUID, which blk.rw= names */

static const uint8_t GPT_LINUX_FS[16] = { 0xaf, 0x3d, 0xc6, 0x0f, 0x83, 0x84, 0x72, 0x47, 0x8e, 0x79, 0x3d, 0x69, 0xd8, 0x47, 0x7d, 0xe4 };

static void guid_text(const uint8_t g[16], char *out) {
    snprintf(out, 40, "%02X%02X%02X%02X-%02X%02X-%02X%02X-%02X%02X-%02X%02X%02X%02X%02X%02X", g[3], g[2], g[1], g[0], g[5], g[4], g[7], g[6], g[8], g[9],
             g[10], g[11], g[12], g[13], g[14], g[15]);
}

/* The entry of PART in the GPT of its disk (read, never written): 0 with E filled in, -1 when the disk has no GPT, -2 when no entry starts where PART does. */
static int gpt_entry(const Row *part, uint8_t e[128]) {
    char path[48];
    snprintf(path, sizeof path, "/dev/%s", part->parent);
    Row *disk = row(part->parent);
    unsigned ss = disk ? disk->ss : 512;
    int fd = open(path, O_RDONLY), rc = -1;
    uint8_t hdr[512];
    if (fd >= 0 && ss >= 512 && ss <= 4096 && !read_at(fd, ss, hdr, sizeof hdr) && !memcmp(hdr, "EFI PART", 8)) {
        rc = -2;
        uint64_t lba = 0;
        for (int i = 0; i < 8; i++) lba |= (uint64_t)hdr[72 + i] << (8 * i);
        uint32_t n = hdr[80] | hdr[81] << 8 | hdr[82] << 16 | (uint32_t)hdr[83] << 24, esz = hdr[84] | hdr[85] << 8 | hdr[86] << 16 | (uint32_t)hdr[87] << 24;
        for (uint32_t i = 0; i < n && i < 1024 && esz >= 128 && esz <= 4096 && rc; i++) {
            if (read_at(fd, lba * ss + (uint64_t)i * esz, e, 128)) break;
            uint64_t first = 0;
            for (int k = 0; k < 8; k++) first |= (uint64_t)e[32 + k] << (8 * k);
            if (first == part->start) rc = 0;
        }
    }
    if (fd >= 0) close(fd);
    return rc;
}

static void guid_lower(char *g) {
    for (char *c = g; *c; c++) if (*c >= 'A' && *c <= 'F') *c = (char)(*c - 'A' + 'a');      /* (as the kernel's log writes it) */
}

/* Does the superblock SB (the 1024 bytes at byte 1024) make an ext4 volume labelled OUTSIDEWORLD, by the kernel's own reading (ext4_probe_super and flavour_of in
 * kernel/fs/ext4_core.c: ext4 once a feature beyond ext3's is on; the label compared exactly)? */
static bool sb_is_outside(const uint8_t *sb) {
    uint32_t rev = sb[0x4C] | sb[0x4D] << 8 | sb[0x4E] << 16 | (uint32_t)sb[0x4F] << 24;
    uint32_t incompat = sb[0x60] | sb[0x61] << 8 | sb[0x62] << 16 | (uint32_t)sb[0x63] << 24, ro = sb[0x64] | sb[0x65] << 8 | sb[0x66] << 16 | (uint32_t)sb[0x67] << 24;
    if (sb[0x38] != 0x53 || sb[0x39] != 0xEF || rev != 1 || (incompat & 0x8)) return false;           /* (0x8: an external journal is no filesystem) */
    if (!(incompat & ~(0x2u | 0x4u | 0x10u)) && !(ro & ~0x7u)) return false;                         /* ext2 or ext3 */
    char label[17] = "";
    memcpy(label, sb + 0x78, 16);
    return !strcmp(label, OW_NAME);
}

/* Would the kernel count R as an OUTSIDEWORLD candidate at the next start (kernel/fs/mountpolicy.c, outside_world_candidate and ow_choose)? A partition of an
 * internal disk, of the type "Linux filesystem data" and named OUTSIDEWORLD in the GPT, holding an ext4 volume labelled OUTSIDEWORLD, that the kernel may write
 * (one it keeps read-only, blk.ro without blk.rw=, is not counted). The superblock is read from the device now, so a volume made since the start counts too
 * (/proc/blkfs knows only what the start found). GUID gets the partition's GUID. */
static bool outside_candidate(const Row *r, char *guid) {
    if (!strcmp(r->parent, "-") || strcasecmp(r->label, OW_NAME) || r->ro) return false;
    Row *disk = row(r->parent);
    uint8_t e[128], sb[1024];
    if ((disk && !strcmp(disk->driver, "usb-storage")) || gpt_entry(r, e) || memcmp(e, GPT_LINUX_FS, 16)) return false;
    char path[48];
    snprintf(path, sizeof path, "/dev/%s", r->name);
    int fd = open(path, O_RDONLY);
    bool yes = fd >= 0 && !read_at(fd, 1024, sb, sizeof sb) && sb_is_outside(sb);
    if (fd >= 0) close(fd);
    if (yes) {
        guid_text(e + 16, guid);
        guid_lower(guid);
    }
    return yes;
}

/* outsideworld= on the running kernel's command line (/proc/cmdline), into OUT; false without one. */
static bool cmdline_outsideworld(char *out, size_t cap) {
    char line[1024];
    FILE *f = fopen("/proc/cmdline", "r");
    if (!f) return false;
    bool found = false;
    if (fgets(line, sizeof line, f))
        for (char *w = strtok(line, " \t\n"); w && !found; w = strtok(NULL, " \t\n"))
            if (!strncmp(w, "outsideworld=", 13)) { snprintf(out, cap, "%s", w + 13); found = true; }
    fclose(f);
    return found;
}

static bool g_not_next;                 /* mkoutside: another candidate, and the command line does not name this partition: the next start does not take it */

/* mkoutside: would the kernel take this partition as OUTSIDEWORLD (kernel/fs/mountpolicy.c, outside_world_candidate)? A GPT partition of an internal disk,
 * type "Linux filesystem data", named OUTSIDEWORLD. The partition table is read, never written. 0, or 1 with every reason printed. */
static int outside_checks(const Row *part) {
    if (!strcmp(part->parent, "-"))
        return refuse("%s is a whole disk: the OUTSIDEWORLD volume must be a partition of a disk with a GPT partition table (the kernel never takes a disk "
                      "without one)", part->name);
    Row *disk = row(part->parent);
    int bad = 0;
    if (disk && !strcmp(disk->driver, "usb-storage")) {
        refuse("%s is on a USB stick (%s): the kernel takes OUTSIDEWORLD only from an internal disk (virtio, SATA, NVMe)", part->name, disk->name);
        bad = 1;
    }
    uint8_t e[128];
    int ge = gpt_entry(part, e);
    if (!ge) {
        guid_text(e + 16, g_part_guid);
        guid_lower(g_part_guid);
        if (memcmp(e, GPT_LINUX_FS, 16)) {
            char t[40];
            guid_text(e, t);
            refuse("%s has the partition type %s: the kernel takes OUTSIDEWORLD only from a partition of the type \"Linux filesystem data\" "
                   "(0FC63DAF-8483-4772-8E79-3D69D8477DE4)", part->name, t);
            bad = 1;
        }
    }
    if (ge == -1) { refuse("%s is not on a disk with a GPT partition table (%s): the kernel takes OUTSIDEWORLD only from a GPT partition", part->name, part->parent); bad = 1; }
    else if (ge == -2) { refuse("%s: its entry was not found in %s's GPT", part->name, part->parent); bad = 1; }
    if (strcasecmp(part->label, OW_NAME)) {
        refuse("%s is named '%s' in the GPT: the kernel takes OUTSIDEWORLD only from a partition named OUTSIDEWORLD", part->name, strcmp(part->label, "-") ? part->label : "");
        bad = 1;
    }
    if (bad) {
        refuse("nothing was written. mkoutside never changes a partition table: naming and typing the partition is phase 5's step, done with the owner "
               "(docs/UNIFIED_ROOT.md)");
        return 1;
    }
    /* Another candidate: of two the kernel takes neither (docs/UNIFIED_ROOT.md, "State: after the review of phase 4", F7), unless outsideworld= on its command
     * line names the one to use. This is said before anything is written, so that whoever runs it knows what the next start will do and what to type. */
    char named[64] = "", og[40];
    bool has_named = cmdline_outsideworld(named, sizeof named), names_this = has_named && !strcasecmp(named, g_part_guid);
    for (int i = 0; i < g_nrows; i++) {
        const Row *r = &g_rows[i];
        if (!strcmp(r->name, part->name) || !outside_candidate(r, og)) continue;
        if (names_this)
            say("note: /dev/%s (partition GUID %s) holds an OUTSIDEWORLD volume too; outsideworld=%s on the kernel command line names this partition, so the "
                "kernel takes this one and leaves that one alone", r->name, og, g_part_guid);
        else if (has_named && !strcasecmp(named, og)) {
            say("note: outsideworld=%s on the kernel command line names /dev/%s, which holds an OUTSIDEWORLD volume already: the kernel keeps taking that one, not "
                "this; outsideworld=%s (cmdline.txt on the EFI partition) takes this one instead", og, r->name, g_part_guid);
            g_not_next = true;
        } else {
            say("note: /dev/%s (partition GUID %s) holds an OUTSIDEWORLD volume already: with a second one on %s the kernel would take neither at the next start (of "
                "two candidates it uses none, docs/UNIFIED_ROOT.md); put outsideworld=%s on the kernel command line (cmdline.txt on the EFI partition) to use this "
                "one, or outsideworld=%s to keep that one", r->name, og, part->name, g_part_guid, og);
            g_not_next = true;
        }
    }
    return 0;
}
#endif

/* ---------------------------------------------------------------------------------------------- sizes */

/* "64M", "1G", "16384" (KiB, or blocks with -b), "512k", "2T" -> bytes; 0 on a mistake */
static uint64_t parse_size(const char *s, uint32_t block_size) {
    char *end;
    unsigned long long v = strtoull(s, &end, 10);
    if (end == s) return 0;
    uint64_t unit = block_size ? block_size : 1024;
    switch (*end) {
    case 0: break;
    case 's': unit = 512; end++; break;
    case 'k': case 'K': unit = 1024; end++; break;
    case 'm': case 'M': unit = 1024ull * 1024; end++; break;
    case 'g': case 'G': unit = 1024ull * 1024 * 1024; end++; break;
    case 't': case 'T': unit = 1024ull * 1024 * 1024 * 1024; end++; break;
    default: return 0;
    }
    if (*end && strcmp(end, "iB") && strcmp(end, "B")) return 0;
    return (uint64_t)v * unit;
}

static void size_text(uint64_t bytes, char *out, size_t cap) {
    if (bytes >= (10ull << 30)) snprintf(out, cap, "%llu GiB", (unsigned long long)(bytes >> 30));
    else if (bytes >= (10ull << 20)) snprintf(out, cap, "%llu MiB", (unsigned long long)(bytes >> 20));
    else snprintf(out, cap, "%llu KiB", (unsigned long long)(bytes >> 10));
}

static void random_bytes(uint8_t *b, size_t n) {
#if HOST
    if (getrandom(b, n, 0) == (ssize_t)n) return;
#else
    if (gap_getrandom(b, n) == (int)n) return;
#endif
    uint64_t t = (uint64_t)time(NULL) * 6364136223846793005ull + (uint64_t)getpid();   /* no entropy source: the clock and the pid */
    for (size_t i = 0; i < n; i++) { t = t * 6364136223846793005ull + 1442695040888963407ull; b[i] = (uint8_t)(t >> 56); }
}

static void random_uuid(uint8_t u[16]) {
    random_bytes(u, 16);
    u[6] = (uint8_t)((u[6] & 0x0F) | 0x40);                     /* version 4 */
    u[8] = (uint8_t)((u[8] & 0x3F) | 0x80);                     /* RFC 4122 variant */
}

static double now_s(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + ts.tv_nsec / 1e9;
}

static int parse_extended(Mk4Request *r, char *opts) {
    for (char *o = strtok(opts, ","); o; o = strtok(NULL, ",")) {
        if (!strncmp(o, "root_owner=", 11)) {
            unsigned u, g;
            if (sscanf(o + 11, "%u:%u", &u, &g) != 2) return refuse("-E root_owner=UID:GID: '%s'", o + 11);
            r->root_uid = u;
            r->root_gid = g;
        } else if (!strncmp(o, "hash_seed=", 10)) {
            if (mk4_parse_uuid(o + 10, r->hash_seed)) return refuse("-E hash_seed=UUID: '%s' is not a UUID", o + 10);
            r->have_hash_seed = true;
        } else if (!strcmp(o, "assume_zeroed")) {
            r->assume_zeroed = true;
        } else if (!strcmp(o, "lazy_itable_init=0") || !strcmp(o, "lazy_journal_init=0") || !strcmp(o, "nodiscard")) {
            /* what this mkfs always does: every inode table and the journal are zeroed */
        } else {
            return refuse("-E %s: not known to this mkfs (root_owner=UID:GID, hash_seed=UUID, assume_zeroed)", o);
        }
    }
    return 0;
}

/* ---------------------------------------------------------------------------------------------- main */

int main(int argc, char **argv) {
    const char *base = strrchr(argv[0], '/');
    base = base ? base + 1 : argv[0];
    bool outside = !strcmp(base, "mkoutside");
    Mk4Request r;
    mk4_request_defaults(&r);
    if (!strcmp(base, "mkfs.ext2")) r.fs_type = "ext2";
    else if (!strcmp(base, "mkfs.ext3")) r.fs_type = "ext3";
    g_prog = outside ? "mkoutside" : !strcmp(base, "mkfs.ext2") || !strcmp(base, "mkfs.ext3") || !strcmp(base, "mke2fs") ? base : "mkfs.ext4";
    bool dry = false, force = false, journal_flag = false;
    char err[320];
    int c;
    while ((c = getopt(argc, argv, "b:E:FI:i:jJ:L:m:N:nO:qt:T:U:vVh")) != -1) {
        switch (c) {
        case 'b': r.block_size = (uint32_t)strtoul(optarg, NULL, 10); if (!r.block_size) return refuse("-b %s: not a block size", optarg); break;
        case 'E': if (parse_extended(&r, optarg)) return 1; break;
        case 'F': force = true; break;
        case 'I': r.inode_size = (uint32_t)strtoul(optarg, NULL, 10); break;
        case 'i': r.inode_ratio = (uint32_t)strtoul(optarg, NULL, 10); if (r.inode_ratio < 1024 || r.inode_ratio > 67108864) return refuse("-i %s: 1024 to 67108864", optarg); break;
        case 'j': journal_flag = true; break;
        case 'J':
            if (strncmp(optarg, "size=", 5) || !(r.journal_mib = (uint32_t)strtoul(optarg + 5, NULL, 10))) return refuse("-J %s: only size=MIB is known", optarg);
            journal_flag = true;
            break;
        case 'L':
            if (outside && strcmp(optarg, OW_NAME)) return refuse("mkoutside always labels the volume OUTSIDEWORLD");
            if (strlen(optarg) > 16) return refuse("-L %s: a label has 16 bytes at most", optarg);
            strcpy(r.label, optarg);
            break;
        case 'm': {
            char *end;
            double v = strtod(optarg, &end);
            if (*end || v < 0 || v > 50) return refuse("-m %s: a percentage from 0 to 50", optarg);
            r.reserved_permille = (int32_t)(v * 10 + 0.5);
            break;
        }
        case 'N': r.inodes = strtoull(optarg, NULL, 10); if (!r.inodes) return refuse("-N %s: a number of inodes", optarg); break;
        case 'n': dry = true; break;
        case 'O': if (mk4_add_features(&r, optarg, err, sizeof err)) return refuse("%s", err); break;
        case 'q': g_quiet = true; break;
        case 't':
            if (outside && strcmp(optarg, "ext4")) return refuse("the OUTSIDEWORLD volume is ext4");
            if (strcmp(optarg, "ext2") && strcmp(optarg, "ext3") && strcmp(optarg, "ext4")) return refuse("-t %s: this mkfs makes ext2, ext3 and ext4", optarg);
            r.fs_type = !strcmp(optarg, "ext2") ? "ext2" : !strcmp(optarg, "ext3") ? "ext3" : "ext4";
            break;
        case 'T': {
            static const struct { const char *name; uint32_t ratio; } usage_types[] = { { "floppy", 8192 }, { "small", 4096 }, { "default", 16384 },
                { "big", 32768 }, { "huge", 65536 }, { "news", 4096 }, { "largefile", 1048576 }, { "largefile4", 4194304 } };
            size_t i = 0;
            while (i < sizeof usage_types / sizeof usage_types[0] && strcmp(usage_types[i].name, optarg)) i++;
            if (i == sizeof usage_types / sizeof usage_types[0]) return refuse("-T %s: floppy, small, default, big, huge, news, largefile or largefile4", optarg);
            r.usage_ratio = usage_types[i].ratio;
            break;
        }
        case 'U':
            if (mk4_parse_uuid(optarg, r.uuid)) return refuse("-U %s: not a UUID", optarg);
            r.have_uuid = true;
            break;
        case 'v': break;
        case 'V': printf("%s (TouhouOS) makes ext2/ext3/ext4 with the defaults of e2fsprogs 1.47's mke2fs\n", g_prog); return 0;
        case 'h': usage(outside); return 0;
        default: usage(outside); return 2;
        }
    }
    if (outside) strcpy(r.label, OW_NAME);
    if (journal_flag && !strcmp(r.fs_type, "ext2")) r.fs_type = "ext3";
    if (optind >= argc || argc - optind > 2) { usage(outside); return 2; }
    const char *target = argv[optind];
    uint64_t size_arg = 0;
    if (argc - optind == 2 && !(size_arg = parse_size(argv[optind + 1], r.block_size))) return refuse("%s: not a size (64M, 2G, or KiB)", argv[optind + 1]);
    if (outside && size_arg) return refuse("mkoutside takes the whole partition: no SIZE");

    Dev d;
    memset(&d, 0, sizeof d);
    d.fd = -1;
    if (!strchr(target, '/') && !HOST) snprintf(d.path, sizeof d.path, "/dev/%s", target);
    else snprintf(d.path, sizeof d.path, "%s", target);
    struct stat st;
    bool exists = stat(d.path, &st) == 0;
    if (!exists && strchr(target, '/') == NULL && !HOST) {                         /* "disk.img" in the current directory */
        snprintf(d.path, sizeof d.path, "%s", target);
        exists = stat(d.path, &st) == 0;
    }
    const char *nm = !strncmp(d.path, "/dev/", 5) ? d.path + 5 : d.path;
    memcpy(d.name, nm, strnlen(nm, sizeof d.name - 1));                 /* (d is zeroed: the name ends) */
    char what[160] = "";
#if !HOST
    Row *part = NULL;
#endif
    if (exists && S_ISBLK(st.st_mode)) {
#if HOST
        return refuse("%s is a block device: the host build of this mkfs writes image files only", d.path);
#else
        d.block = true;
        load_rows();
        part = row(d.name);
        if (!part) return refuse("%s is not a disk or partition the kernel lists (see lsblk)", d.path);
        if (geteuid() != 0) return refuse("only root can make a file system on a device (%s): try 'sudo %s ...'", d.path, g_prog);
        char where[300];
        if (mounted(d.name, where, sizeof where)) return refuse("%s is in use (%s): umount it first", d.path, where);
        for (int i = 0; i < g_nrows; i++)
            if (!strcmp(g_rows[i].parent, d.name))
                return refuse("%s is a whole disk that holds partitions (%s ...): name the partition to make the volume on; a partition table is "
                              "never overwritten by mkfs", d.path, g_rows[i].name);
        if (is_boot_partition(d.name)) return refuse("%s is the EFI partition this system was started from: refusing", d.path);
        if (outside && outside_checks(part)) return 1;
        d.fd = open(d.path, dry ? O_RDONLY : O_RDWR);
        if (d.fd < 0) return refuse("%s: %s", d.path, strerror(errno));
        struct gblk_unlock u;
        memset(&u, 0, sizeof u);
        snprintf(u.name, sizeof u.name, "%s", d.name);
        int state = ioctl(d.fd, BLKWRSTATE, &u);
        if (part->ro || (state >= 0 && (state & BLKWR_READONLY))) {
            const char *why = state >= 0 && (state & BLKWR_POLICY) ? " (blk.ro is on the command line and blk.rw= does not name it)" : " (write-protected)";
            if (outside && g_part_guid[0] && state >= 0 && (state & BLKWR_POLICY))
                say("the kernel writes this partition under blk.ro (and takes the volume at boot) only when the command line names it: blk.rw=%s "
                    "(cmdline.txt on the EFI partition; a GUID named there already goes before it, with a comma)", g_part_guid);
            if (!dry) return refuse("%s is read-only for the kernel%s: nothing was written (mkfs never lifts the kernel's write rules)", d.path, why);
            say("note: %s is read-only for the kernel%s: the volume could not be made as things are", d.path, why);
        }
        d.bytes = part->size;
        holds(d.fd, what, sizeof what);
#endif
    } else if (exists && S_ISREG(st.st_mode)) {
        if (outside) return refuse("%s is a file: mkoutside makes the volume on a partition the kernel takes at boot", d.path);
        d.fd = open(d.path, dry ? O_RDONLY : O_RDWR);
        if (d.fd < 0) return refuse("%s: %s", d.path, strerror(errno));
        d.bytes = (uint64_t)st.st_size;
        if (size_arg > d.bytes) {
            if (!dry && ftruncate(d.fd, (off_t)size_arg)) return refuse("%s: cannot make it %llu bytes: %s", d.path, (unsigned long long)size_arg, strerror(errno));
            d.bytes = size_arg;
        }
        if (d.bytes >= 2048) holds(d.fd, what, sizeof what);
    } else if (!exists && size_arg && !outside) {
        if (!dry) {
            d.fd = open(d.path, O_RDWR | O_CREAT, 0644);
            if (d.fd < 0) return refuse("%s: %s", d.path, strerror(errno));
            if (ftruncate(d.fd, (off_t)size_arg)) return refuse("%s: cannot make it %llu bytes: %s", d.path, (unsigned long long)size_arg, strerror(errno));
        }
        d.bytes = size_arg;
        r.assume_zeroed = true;                                         /* a new file reads as zeros */
        snprintf(what, sizeof what, "nothing (a new file)");
    } else if (!exists) {
        return refuse("%s does not exist (give a SIZE to make an image file)", d.path);
    } else {
        return refuse("%s is neither a block device nor a regular file", d.path);
    }
    if (size_arg) {
        if (size_arg > d.bytes) return refuse("the size %llu bytes is larger than %s (%llu bytes)", (unsigned long long)size_arg, d.path, (unsigned long long)d.bytes);
        d.bytes = size_arg;
    }

    /* ---- the plan */
    if (!r.have_uuid) random_uuid(r.uuid);
    if (!r.have_hash_seed) random_uuid(r.hash_seed);
    r.now = (int64_t)time(NULL);
    const char *fake = getenv("TOUHOU_MKFS_TIME");                     /* the tests' fixed clock (tests/host/test_mkfs_ext4.py gives mke2fs the same one) */
    if (fake && *fake) r.now = strtoll(fake, NULL, 10);
    Mk4Plan p;
    if (mk4_plan(&r, d.bytes, &p, err, sizeof err)) { mk4_free(&p); return refuse("%s: %s", d.path, err); }
    char feat[400], sz[32], u[40], jsz[32];
    mk4_feature_text(&p, feat, sizeof feat);
    size_text(d.bytes, sz, sizeof sz);
    mk4_uuid_text(p.uuid, u);
    const char *type = (p.incompat & 0x40) ? "ext4" : (p.compat & 4) ? "ext3" : "ext2";
    say("%s %s volume on %s (%s, %s): %llu blocks of %u bytes, %llu inodes, %u block group%s (%u blocks and %u inodes each)", dry ? "would make an" : "making an",
        type, d.path, sz, d.block ? "a block device" : "an image file", (unsigned long long)p.blocks, p.bs, (unsigned long long)p.inodes, p.groups,
        p.groups == 1 ? "" : "s", p.bpg, p.ipg);
    say("features: %s", feat);
    size_text((uint64_t)p.journal_blocks * p.bs, jsz, sizeof jsz);
    if (p.compat & COMPAT_HAS_JOURNAL) say("journal: %u blocks (%s); reserved for root: %llu blocks; label '%s'; UUID %s", p.journal_blocks, jsz,
                                           (unsigned long long)p.r_blocks, p.label, u);
    else say("no journal; reserved for root: %llu blocks; label '%s'; UUID %s", (unsigned long long)p.r_blocks, p.label, u);
    if (!g_quiet && p.groups > 1) {
        printf("%s: superblock backups at blocks", g_prog);
        int n = 0;
        for (uint32_t g = 1; g < p.groups; g++)
            if (p.g[g].has_super) printf("%s %llu", n++ ? "," : "", (unsigned long long)(p.first_data_block + (uint64_t)g * p.bpg));
        printf("\n");
    }
    if (what[0]) say("%s holds %s now", d.path, what);
#if !HOST
    if (outside && g_part_guid[0]) say("the partition's GPT GUID is %s (what blk.rw= names, should the disk be under blk.ro)", g_part_guid);
#endif
    if (dry) {
        say("-n: nothing was written");
        mk4_free(&p);
        return 0;
    }

    /* ---- the question */
    if (d.block && !force) {
        int tty = open("/dev/tty", O_RDWR);
        if (tty < 0) { mk4_free(&p); return refuse("no terminal to ask on: give -F if you mean it (everything on %s is lost)", d.path); }
        char ask[300], answer[64];
        int an = snprintf(ask, sizeof ask, "%s: EVERYTHING ON %s IS LOST. Type the device's name (%s) to go on, anything else stops: ", g_prog, d.path, d.name);
        fflush(stdout);
        if (write(tty, ask, (size_t)an) < 0) {}
        ssize_t n = read(tty, answer, sizeof answer - 1);
        close(tty);
        if (n < 0) n = 0;
        answer[n] = 0;
        answer[strcspn(answer, "\r\n")] = 0;
        if (strcmp(answer, d.name)) { mk4_free(&p); return refuse("you typed '%s', not '%s': nothing was written", answer, d.name); }
    }

    /* ---- the writing */
    Mk4Dev dev = { .ctx = &d, .write = dev_write, .flush = dev_flush, .progress = progress };
#if HOST
    dev.zero = dev_zero;
#endif
    double t0 = now_s();
    int rc = mk4_write(&p, &dev, err, sizeof err);
    double dt = now_s() - t0;
    if (g_shown) printf("\n");
    if (rc) { mk4_free(&p); return refuse("%s: %s (the volume is not usable: run %s again)", d.path, err, g_prog); }
    uint8_t back[E4_SUPER_SIZE];                                        /* read the superblock back: the device kept what it was given */
    if (read_at(d.fd, E4_SUPER_OFFSET, back, sizeof back) || back[0x38] != 0x53 || back[0x39] != 0xEF || memcmp(back + SB_UUID, p.uuid, 16)) {
        mk4_free(&p);
        return refuse("%s: the superblock does not read back as written: the device may have lost the writes", d.path);
    }
    say("done in %.1f s: %llu KiB written; %llu blocks and %llu inodes free%s", dt, (unsigned long long)(p.kbytes_written / 1024),
        (unsigned long long)p.free_blocks, (unsigned long long)p.free_inodes,
        d.block ? " (mount -t ext4 -o rw to use it; lsblk names it after the next start)" : "");
#if !HOST
    if (outside && g_not_next) say("the kernel does not take the volume on %s at the next start unless outsideworld= on its command line names it (the note "
                                   "above)", d.path);
    else
#endif
    if (outside) say("the kernel takes the OUTSIDEWORLD volume on %s at the next start (docs/UNIFIED_ROOT.md, phase 4)", d.path);
    close(d.fd);
    mk4_free(&p);
    return 0;
}
