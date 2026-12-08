/*
 * mkfs.ext4's core: the plan of a new ext2/ext3/ext4 volume, and writing it through a callback (ext4mk.h). Built into TouhouOS's mkfs (main.c) and, on the
 * host, into the same program that tests/host/test_mkfs_ext4.py runs beside e2fsprogs' mke2fs.
 *
 * Sources: the ext4 disk layout description (superblock, block groups, flex_bg, sparse_super, the resize inode, inodes, extent trees, directory entries, the
 * checksums of metadata_csum and uninit_bg) and its jbd2 part (the journal superblock), the manual pages mke2fs(8), mke2fs.conf(5), ext4(5), dumpe2fs(8).
 * The defaults are those of mke2fs.conf in e2fsprogs 1.47 (WSL's Ubuntu prints its own: base features sparse_super, large_file, filetype, resize_inode,
 * dir_index, ext_attr; ext4 adds has_journal, extent, huge_file, flex_bg, metadata_csum, 64bit, dir_nlink, extra_isize; 4 KiB blocks, 256-byte inodes, an
 * inode per 16 KiB, per 4 KiB below 512 MiB ("small") and per 8 KiB below 3 MiB ("floppy")). Where the manual pages say nothing (where the journal goes,
 * how the flex_bg tables are packed, how big the default journal is, which block the resize inode takes) the rules below were found by asking mke2fs and
 * reading its volumes with dumpe2fs and debugfs, size by size; no code of e2fsprogs or Linux was read. tests/host/test_mkfs_ext4.py holds them to it.
 *
 * The plan, in the order the blocks are taken (each "first free" counts from the block given and skips what is taken):
 *   1. every group with a superblock copy (group 0, 1 and the powers of 3, 5 and 7 under sparse_super) begins with it, the group descriptors and the
 *      reserved descriptor blocks of the resize inode;
 *   2. flex_bg: the groups go in flex groups of 16; the first group of each holds the block bitmaps of all 16, then their inode bitmaps, then their
 *      inode tables, each run starting `stride` blocks after the one before (16, or the number of groups of the volume's last flex group when that is
 *      2 to 15), every table at the first free run of its length (a table that would cross another group's superblock copy goes past it). Without
 *      flex_bg each group holds its own bitmaps and table after its copy;
 *   3. the root directory's block, then lost+found's (16 KiB: 2 blocks at least, 12 at most), each the first free block of the volume;
 *   4. the resize inode's double-indirect block: the first free block from where group 0's data would begin if its own bitmaps and table were in it;
 *   5. the journal (its size by the volume's block count: 1024 blocks below 32768, 4096 below 256 Ki, 8192 below 512 Ki, 16384 below 4 Mi, then
 *      doubling at 8, 16 and 32 Mi blocks up to 262144), in the middle of the volume: the group of the middle block; with more groups than a flex
 *      group, the first group of its flex group (or the next with a free block); else that group or a neighbour, whichever has the most free blocks
 *      (the first one on a tie); its blocks are the first free ones from that group's first block on, as extents of at most 32768 blocks; more than
 *      four extents get a leaf block, in the block before the journal when that is free. Without extents (ext3) the journal is block-mapped and starts
 *      at the volume's first free block instead (place_journal_map).
 * The group of a volume is bpg = 8 * block size blocks (65528 at most); when the inodes do not fit in one group's bitmap, bpg shrinks by 8 until they do; a
 * last group too small for its own overhead plus 50 blocks is cut off. The inode ratio of the size (or of -T) is at least the block size; -i's is taken as
 * given. A group has 8 inodes at least, so inodes 1..11 may reach into group 1. Groups without an inode in use are INODE_UNINIT, and BLOCK_UNINIT too when
 * nothing but their own metadata is in them (never the last); every inode table is zeroed, so every group says ITABLE_ZEROED.
 */
#include "ext4mk.h"
#include "ext4fmt.h"
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <stdarg.h>
#include <errno.h>

#define MIB (1024ull * 1024)

/* ---------------------------------------------------------------------------------------------- little helpers */

static void put16(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void put32(uint8_t *p, uint32_t v) { for (int i = 0; i < 4; i++) p[i] = (uint8_t)(v >> (8 * i)); }
static void put32be(uint8_t *p, uint32_t v) { for (int i = 0; i < 4; i++) p[i] = (uint8_t)(v >> (24 - 8 * i)); }
static uint32_t get32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static uint64_t div_ceil(uint64_t a, uint64_t b) { return (a + b - 1) / b; }

__attribute__((format(printf, 3, 4)))
static void fail(char *err, size_t n, const char *fmt, ...) {
    if (!err || !n) return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(err, n, fmt, ap);
    va_end(ap);
}

/* crc32c (Castagnoli, reflected 0x82F63B78) as the format uses it: the register is given and returned as is, no inversion at either end. */
static uint32_t g_crc32c[256];
static uint32_t crc32c(uint32_t crc, const void *data, size_t n) {
    if (!g_crc32c[1]) {
        for (uint32_t i = 0; i < 256; i++) {
            uint32_t c = i;
            for (int k = 0; k < 8; k++) c = (c & 1) ? (c >> 1) ^ 0x82F63B78u : c >> 1;
            g_crc32c[i] = c;
        }
    }
    const uint8_t *p = data;
    while (n--) crc = g_crc32c[(crc ^ *p++) & 0xFF] ^ (crc >> 8);
    return crc;
}

/* crc16 (reflected 0xA001) of uninit_bg's descriptor checksum, from ~0. */
static uint16_t crc16(uint16_t crc, const void *data, size_t n) {
    const uint8_t *p = data;
    while (n--) {
        crc ^= *p++;
        for (int k = 0; k < 8; k++) crc = (crc & 1) ? (uint16_t)((crc >> 1) ^ 0xA001) : (uint16_t)(crc >> 1);
    }
    return crc;
}

int mk4_parse_uuid(const char *s, uint8_t out[16]) {
    int n = 0;
    for (const char *c = s; *c && n < 32; c++) {
        if (*c == '-') continue;
        int v = (*c >= '0' && *c <= '9') ? *c - '0' : (*c >= 'a' && *c <= 'f') ? *c - 'a' + 10 : (*c >= 'A' && *c <= 'F') ? *c - 'A' + 10 : -1;
        if (v < 0) return -1;
        if (n & 1) out[n / 2] |= (uint8_t)v;
        else out[n / 2] = (uint8_t)(v << 4);
        n++;
    }
    return n == 32 && strlen(s) <= 36 ? 0 : -1;
}

void mk4_uuid_text(const uint8_t u[16], char *out) {
    static const char hex[] = "0123456789abcdef";
    int o = 0;
    for (int i = 0; i < 16; i++) {
        if (i == 4 || i == 6 || i == 8 || i == 10) out[o++] = '-';
        out[o++] = hex[u[i] >> 4];
        out[o++] = hex[u[i] & 15];
    }
    out[o] = 0;
}

/* ---------------------------------------------------------------------------------------------- features */

typedef struct { const char *name; int word; uint32_t bit; } Feature;      /* word: 0 compat, 1 incompat, 2 ro_compat */

#define INCOMPAT_CSUM_SEED  0x2000
#define INCOMPAT_LARGE_DIR  0x4000
#define SB_CHECKSUM_SEED    0x270

static const Feature k_features[] = {               /* in dumpe2fs's order: compat, incompat, ro_compat, each by bit */
    { "has_journal", 0, COMPAT_HAS_JOURNAL }, { "ext_attr", 0, COMPAT_EXT_ATTR }, { "resize_inode", 0, COMPAT_RESIZE_INODE }, { "dir_index", 0, COMPAT_DIR_INDEX },
    { "filetype", 1, INCOMPAT_FILETYPE }, { "extent", 1, INCOMPAT_EXTENTS }, { "64bit", 1, INCOMPAT_64BIT }, { "flex_bg", 1, INCOMPAT_FLEX_BG },
    { "metadata_csum_seed", 1, INCOMPAT_CSUM_SEED }, { "large_dir", 1, INCOMPAT_LARGE_DIR },
    { "sparse_super", 2, RO_COMPAT_SPARSE_SUPER }, { "large_file", 2, RO_COMPAT_LARGE_FILE }, { "huge_file", 2, RO_COMPAT_HUGE_FILE },
    { "uninit_bg", 2, RO_COMPAT_GDT_CSUM }, { "dir_nlink", 2, RO_COMPAT_DIR_NLINK }, { "extra_isize", 2, RO_COMPAT_EXTRA_ISIZE },
    { "metadata_csum", 2, RO_COMPAT_METADATA_CSUM },
};
static const Feature k_aliases[] = { { "extents", 1, INCOMPAT_EXTENTS }, { "uninit_groups", 2, RO_COMPAT_GDT_CSUM } };

/* Names mke2fs knows that this mkfs does not make: the kernel's writer refuses most of them (docs/EXT4.md, "Writing"), and the rest were not needed. */
static const char *const k_not_made[] = { "journal_dev", "meta_bg", "inline_data", "bigalloc", "quota", "project", "encrypt", "casefold", "mmp", "sparse_super2",
                                          "orphan_file", "ea_inode", "stable_inodes", "verity", "fast_commit", "dir_prealloc", "imagic_inodes", "compression",
                                          "dirdata", "lazy_bg", "snapshot_bitmap", "exclude_bitmap", "read-only", "replica", "shared_blocks", "encoding", NULL };

static const Feature *feature_named(const char *name) {
    for (size_t i = 0; i < sizeof k_features / sizeof k_features[0]; i++) if (!strcmp(k_features[i].name, name)) return &k_features[i];
    for (size_t i = 0; i < sizeof k_aliases / sizeof k_aliases[0]; i++) if (!strcmp(k_aliases[i].name, name)) return &k_aliases[i];
    return NULL;
}

void mk4_request_defaults(Mk4Request *r) {
    memset(r, 0, sizeof *r);
    r->fs_type = "ext4";
    r->reserved_permille = -1;
}

int mk4_add_features(Mk4Request *r, const char *list, char *err, size_t errlen) {
    char word[64];
    const char *p = list;
    while (*p) {
        size_t n = strcspn(p, ", ");
        if (n >= sizeof word) { fail(err, errlen, "-O: a feature name is too long"); return -1; }
        memcpy(word, p, n);
        word[n] = 0;
        p += n;
        while (*p == ',' || *p == ' ') p++;
        if (!n) continue;
        const char *name = word[0] == '^' ? word + 1 : word;
        if (strcmp(name, "none") && !feature_named(name)) {
            for (int i = 0; k_not_made[i]; i++)
                if (!strcmp(k_not_made[i], name)) {
                    if (word[0] == '^') goto ok;            /* taking away what is not made anyway is fine */
                    fail(err, errlen, "the feature %s is not made by this mkfs (TouhouOS's ext4 driver does not write it, or nothing needed it yet: docs/EXT4.md)", name);
                    return -1;
                }
            fail(err, errlen, "-O: unknown feature '%s'", name);
            return -1;
        }
    ok:
        if (strlen(r->features) + n + 2 >= sizeof r->features) { fail(err, errlen, "-O: the list is too long"); return -1; }
        if (r->features[0]) strcat(r->features, ",");
        strcat(r->features, word);
    }
    return 0;
}

void mk4_feature_text(const Mk4Plan *p, char *out, size_t cap) {
    out[0] = 0;
    for (size_t i = 0; i < sizeof k_features / sizeof k_features[0]; i++) {
        uint32_t w = k_features[i].word == 0 ? p->compat : k_features[i].word == 1 ? p->incompat : p->ro_compat;
        if (!(w & k_features[i].bit)) continue;
        if (out[0]) strncat(out, " ", cap - strlen(out) - 1);
        strncat(out, k_features[i].name, cap - strlen(out) - 1);
    }
}

/* ---------------------------------------------------------------------------------------------- the blocks in use: a sorted list of ranges */

static int used_add(Mk4Plan *p, uint64_t start, uint64_t n) {
    if (!n) return 0;
    uint64_t end = start + n;
    size_t lo = 0, hi = p->nused;                            /* the first range that ends at or after start */
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        if (p->used[mid].end < start) lo = mid + 1;
        else hi = mid;
    }
    size_t last = lo;                                        /* ranges lo .. last-1 touch or overlap [start, end): merge them */
    while (last < p->nused && p->used[last].start <= end) last++;
    if (last > lo) {
        if (p->used[lo].start < start) start = p->used[lo].start;
        if (p->used[last - 1].end > end) end = p->used[last - 1].end;
        p->used[lo].start = start;
        p->used[lo].end = end;
        memmove(&p->used[lo + 1], &p->used[last], (p->nused - last) * sizeof p->used[0]);
        p->nused -= last - lo - 1;
        return 0;
    }
    if (p->nused == p->capused) {
        size_t cap = p->capused ? 2 * p->capused : 256;
        Mk4Range *m = realloc(p->used, cap * sizeof *m);
        if (!m) return -ENOMEM;
        p->used = m;
        p->capused = cap;
    }
    memmove(&p->used[lo + 1], &p->used[lo], (p->nused - lo) * sizeof p->used[0]);
    p->used[lo].start = start;
    p->used[lo].end = end;
    p->nused++;
    return 0;
}

/* The index of the first range that ends after x. */
static size_t used_at(const Mk4Plan *p, uint64_t x) {
    size_t lo = 0, hi = p->nused;
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        if (p->used[mid].end <= x) lo = mid + 1;
        else hi = mid;
    }
    return lo;
}

static bool is_used(const Mk4Plan *p, uint64_t b) {
    size_t i = used_at(p, b);
    return i < p->nused && p->used[i].start <= b;
}

/* The first free block at or after x (p->blocks when there is none). */
static uint64_t first_free(const Mk4Plan *p, uint64_t x) {
    size_t i = used_at(p, x);
    if (i < p->nused && p->used[i].start <= x) x = p->used[i].end;          /* (merged ranges never touch: the block after one is free) */
    return x < p->blocks ? x : p->blocks;
}

/* The first run of n free blocks at or after x, that ends before `limit` (p->blocks when there is none). */
static uint64_t first_free_run(const Mk4Plan *p, uint64_t x, uint64_t n, uint64_t limit) {
    for (;;) {
        x = first_free(p, x);
        if (x >= limit || x >= p->blocks) return p->blocks;
        size_t i = used_at(p, x);
        uint64_t next = i < p->nused ? p->used[i].start : p->blocks;
        if (next > limit) next = limit;
        if (next - x >= n) return x;
        x = next;
    }
}

static uint64_t used_between(const Mk4Plan *p, uint64_t a, uint64_t b) {
    uint64_t n = 0;
    for (size_t i = used_at(p, a); i < p->nused && p->used[i].start < b; i++) {
        uint64_t s = p->used[i].start > a ? p->used[i].start : a, e = p->used[i].end < b ? p->used[i].end : b;
        if (e > s) n += e - s;
    }
    return n;
}

/* ---------------------------------------------------------------------------------------------- geometry */

static bool power_of(uint32_t g, uint32_t base) {
    while (g > 1 && g % base == 0) g /= base;
    return g == 1;
}

static bool group_has_super(const Mk4Plan *p, uint32_t g) {
    if (g == 0 || !(p->ro_compat & RO_COMPAT_SPARSE_SUPER)) return true;
    return g == 1 || power_of(g, 3) || power_of(g, 5) || power_of(g, 7);
}

static uint64_t group_first(const Mk4Plan *p, uint32_t g) { return p->first_data_block + (uint64_t)g * p->bpg; }
static uint64_t group_end(const Mk4Plan *p, uint32_t g) {
    uint64_t e = group_first(p, g) + p->bpg;
    return e < p->blocks ? e : p->blocks;
}

/* The default journal, in blocks, for a volume of `blocks` blocks (0: too small for one). */
static uint32_t default_journal_blocks(uint64_t blocks) {
    if (blocks < 2048) return 0;
    if (blocks < 32768) return 1024;
    if (blocks < 256 * 1024) return 4096;
    if (blocks < 512 * 1024) return 8192;
    if (blocks < 4096 * 1024) return 16384;
    if (blocks < 8192 * 1024) return 32768;
    if (blocks < 16384 * 1024) return 65536;
    if (blocks < 32768 * 1024) return 131072;
    return 262144;
}

/* Reserved descriptor blocks: enough for the volume to grow to 1024 times its size (at most 2^32 blocks), at most one block of pointers' worth. */
static uint32_t reserved_gdt(const Mk4Plan *p) {
    if (!(p->compat & COMPAT_RESIZE_INODE)) return 0;
    uint64_t max = p->blocks * 1024;
    if (max > 0xFFFFFFFFull || p->blocks > 0xFFFFFFFFull / 1024) max = 0xFFFFFFFFull;
    uint64_t groups = div_ceil(max - p->first_data_block, p->bpg);
    uint64_t want = div_ceil(groups, p->desc_per_block);
    if (want <= p->gdt_blocks) return 0;
    want -= p->gdt_blocks;
    return want > p->bs / 4 ? p->bs / 4 : (uint32_t)want;
}

static const char *size_type(uint64_t bytes) {
    if (bytes < 3 * MIB) return "floppy";
    if (bytes < 512 * MIB) return "small";
    if (bytes >= (16ull << 40)) return "huge";
    if (bytes >= (4ull << 40)) return "big";
    return "default";
}

static int apply_features(const Mk4Request *r, Mk4Plan *p, char *err, size_t errlen) {
    p->compat = COMPAT_EXT_ATTR | COMPAT_RESIZE_INODE | COMPAT_DIR_INDEX;
    p->incompat = INCOMPAT_FILETYPE;
    p->ro_compat = RO_COMPAT_SPARSE_SUPER | RO_COMPAT_LARGE_FILE;
    const char *t = r->fs_type ? r->fs_type : "ext4";
    if (!strcmp(t, "ext3") || !strcmp(t, "ext4")) p->compat |= COMPAT_HAS_JOURNAL;
    if (!strcmp(t, "ext4")) {
        p->incompat |= INCOMPAT_EXTENTS | INCOMPAT_FLEX_BG | INCOMPAT_64BIT;
        p->ro_compat |= RO_COMPAT_HUGE_FILE | RO_COMPAT_METADATA_CSUM | RO_COMPAT_DIR_NLINK | RO_COMPAT_EXTRA_ISIZE;
    } else if (strcmp(t, "ext2") && strcmp(t, "ext3")) {
        fail(err, errlen, "unknown file system type '%s' (ext2, ext3 or ext4)", t);
        return -1;
    }
    char list[sizeof r->features];
    strcpy(list, r->features);
    for (char *w = strtok(list, ","); w; w = strtok(NULL, ",")) {
        bool off = w[0] == '^';
        const char *name = off ? w + 1 : w;
        if (!strcmp(name, "none")) { p->compat = p->incompat = p->ro_compat = 0; continue; }
        const Feature *f = feature_named(name);
        if (!f) continue;                                       /* (a "^name" of a feature that is not made) */
        uint32_t *word = f->word == 0 ? &p->compat : f->word == 1 ? &p->incompat : &p->ro_compat;
        if (off) *word &= ~f->bit;
        else *word |= f->bit;
    }
    if (r->no_journal) p->compat &= ~COMPAT_HAS_JOURNAL;
    if (p->ro_compat & RO_COMPAT_METADATA_CSUM) p->ro_compat &= ~RO_COMPAT_GDT_CSUM;    /* metadata_csum replaces uninit_bg's crc16 */
    if ((p->incompat & INCOMPAT_CSUM_SEED) && !(p->ro_compat & RO_COMPAT_METADATA_CSUM)) {
        fail(err, errlen, "metadata_csum_seed needs metadata_csum");
        return -1;
    }
    if ((p->incompat & INCOMPAT_64BIT) && !(p->incompat & INCOMPAT_EXTENTS)) {
        fail(err, errlen, "64bit needs extent (block maps cannot address more than 2^32 blocks): give -O ^64bit as well");
        return -1;
    }
    if ((p->compat & COMPAT_RESIZE_INODE) && !(p->ro_compat & RO_COMPAT_SPARSE_SUPER)) {
        fail(err, errlen, "resize_inode needs sparse_super");
        return -1;
    }
    return 0;
}

/* Works out blocks, bpg, groups, inodes per group and the reserved descriptor blocks. */
static int geometry(const Mk4Request *r, uint64_t bytes, Mk4Plan *p, char *err, size_t errlen) {
    uint64_t want_blocks = bytes / p->bs;
    if (!(p->incompat & INCOMPAT_64BIT) && want_blocks > 0xFFFFFFFFull) {
        fail(err, errlen, "more than 2^32 blocks need the 64bit feature (or a bigger block size)");
        return -1;
    }
    if (want_blocks >= (1ull << 48)) { fail(err, errlen, "too large (2^48 blocks at most)"); return -1; }
    p->first_data_block = p->bs == 1024 ? 1 : 0;
    if (want_blocks < 64 + p->first_data_block) { fail(err, errlen, "the device is too small: %llu bytes (64 blocks at the least)", (unsigned long long)(bytes)); return -1; }
    uint64_t inodes = r->inodes;
    if (!inodes) {
        uint32_t ratio = r->inode_ratio;
        if (!ratio) {                                               /* a usage type's ratio, or the size's: at least one block per inode */
            ratio = r->usage_ratio ? r->usage_ratio : !strcmp(p->size_type, "floppy") ? 8192 : !strcmp(p->size_type, "small") ? 4096
                  : !strcmp(p->size_type, "big") ? 32768 : !strcmp(p->size_type, "huge") ? 65536 : 16384;
            if (ratio < p->bs) ratio = p->bs;
        }
        inodes = want_blocks * p->bs / ratio;
    }
    if (inodes < E4_FIRST_INO + 1) inodes = E4_FIRST_INO + 1;
    if (inodes > 0xFFFFFFFFull) inodes = 0xFFFFFFFFull;
    p->bpg = p->bs * 8 < 65528 ? p->bs * 8 : 65528;               /* (a group's free count is 16 bits without 64bit: 64 Ki - 8 blocks at most) */
    uint64_t blocks = want_blocks;
    uint32_t pm = r->reserved_permille < 0 ? 50 : (uint32_t)r->reserved_permille;
    uint64_t r_want = want_blocks * pm / 1000;
    p->r_blocks = r_want;
    for (int guard = 0; guard < 100000; guard++) {
        p->blocks = blocks;
        p->groups = (uint32_t)div_ceil(blocks - p->first_data_block, p->bpg);
        uint64_t ipg = div_ceil(inodes, p->groups);
        uint32_t per_block = p->bs / p->inode_size;
        uint64_t ipg_max = p->bs * 8u < 65536u - per_block ? p->bs * 8u : 65536u - per_block;
        if (ipg > p->bs * 8u) {                                     /* the inodes do not fit in one bitmap block per group: smaller groups */
            if (p->bpg < 256) { fail(err, errlen, "too many inodes for the volume (-N %llu)", (unsigned long long)(inodes)); return -1; }
            p->bpg -= 8;
            blocks = want_blocks;
            continue;
        }
        p->ibpg = (uint32_t)div_ceil(ipg, per_block);               /* the inode table blocks are filled: as many inodes as fit */
        ipg = (uint64_t)p->ibpg * per_block;
        if (ipg > ipg_max) ipg = ipg_max;
        ipg &= ~7ull;
        if (ipg < 8) ipg = 8;                                       /* (with 8, lost+found is group 1's first inode beyond them) */
        p->ipg = (uint32_t)ipg;
        p->ibpg = (uint32_t)div_ceil(ipg, per_block);
        p->gdt_blocks = (uint32_t)div_ceil(p->groups, p->desc_per_block);
        p->rsv_gdt = reserved_gdt(p);
        if (p->gdt_blocks + p->rsv_gdt > p->bpg * 3 / 4) {
            fail(err, errlen, "the volume is too large for this mkfs: its group descriptors would need meta_bg (%llu groups)", (unsigned long long)(p->groups));
            return -1;
        }
        uint32_t last = p->groups - 1;
        uint64_t rem = (blocks - p->first_data_block) % p->bpg;
        uint64_t over = 2 + p->ibpg + (group_has_super(p, last) ? 1 + p->gdt_blocks + p->rsv_gdt : 0);
        if (p->groups == 1 && rem && rem < over) { fail(err, errlen, "the device is too small for one block group (%llu blocks)", (unsigned long long)(blocks)); return -1; }
        if (rem && rem < over + 50) {                               /* a last group too small to be worth its overhead is cut off, and the blocks */
            blocks -= rem;                                          /* reserved for root shrink with the volume (as mke2fs: from the first count) */
            p->r_blocks = r_want * blocks / want_blocks;
            continue;
        }
        p->inodes = (uint64_t)p->ipg * p->groups;
        if (p->inodes > 0xFFFFFFFFull) { fail(err, errlen, "too many inodes (%llu)", (unsigned long long)(p->inodes)); return -1; }
        return 0;
    }
    fail(err, errlen, "no block group size fits this volume");
    return -1;
}

/* Bitmaps and inode tables. */
static int place_group_tables(Mk4Plan *p, char *err, size_t errlen) {
    bool flex = p->incompat & INCOMPAT_FLEX_BG;
    uint32_t fs = flex ? p->flex_size : 1;
    for (uint32_t f0 = 0; f0 < p->groups; f0 += fs) {
        uint32_t n = p->groups - f0 < fs ? p->groups - f0 : fs;
        uint32_t stride = fs;
        if (flex && f0 + fs >= p->groups && n > 1 && n < fs) stride = n;   /* the volume's last flex group packs its runs closer */
        uint64_t limit = p->blocks;
        uint64_t base = first_free(p, group_first(p, f0));
        uint64_t at = base;
        for (uint32_t i = 0; i < n; i++) {                        /* block bitmaps */
            uint64_t b = first_free(p, at);
            if (b >= limit) goto full;
            p->g[f0 + i].block_bitmap = b;
            if (used_add(p, b, 1)) goto nomem;
            at = b + 1;
        }
        at = base + stride;
        for (uint32_t i = 0; i < n; i++) {                        /* inode bitmaps */
            uint64_t b = first_free(p, at);
            if (b >= limit) goto full;
            p->g[f0 + i].inode_bitmap = b;
            if (used_add(p, b, 1)) goto nomem;
            at = b + 1;
        }
        at = base + 2ull * stride;
        if (!flex) at = base + 2;
        for (uint32_t i = 0; i < n; i++) {                        /* inode tables */
            uint64_t b = first_free_run(p, at, p->ibpg, limit);
            if (b >= limit) goto full;
            p->g[f0 + i].inode_table = b;
            if (used_add(p, b, p->ibpg)) goto nomem;
            at = b + p->ibpg;
        }
    }
    return 0;
full:
    fail(err, errlen, "no room for the bitmaps and inode tables (too many inodes for this size?)");
    return -1;
nomem:
    fail(err, errlen, "out of memory");
    return -1;
}

static uint32_t group_free(const Mk4Plan *p, uint32_t g) {
    uint64_t a = group_first(p, g), b = group_end(p, g);
    return (uint32_t)(b - a - used_between(p, a, b));
}

/* The group whose first block is the journal's goal (see the top of the file). */
static uint32_t journal_group(const Mk4Plan *p) {
    uint64_t mid = (p->blocks - p->first_data_block) / 2;
    uint32_t g = (uint32_t)((mid > p->first_data_block ? mid - p->first_data_block : 0) / p->bpg);
    if (g >= p->groups) g = p->groups - 1;
    uint32_t fs = (p->incompat & INCOMPAT_FLEX_BG) ? p->flex_size : 0;
    uint32_t start, end;
    if (fs && g > fs) {
        g &= ~(fs - 1);
        while (g < p->groups && group_free(p, g) == 0) g++;
        if (g == p->groups) g = 0;
        start = g;
    } else {
        start = g > 0 ? g - 1 : g;
    }
    end = g + 1 < p->groups ? g + 1 : g;
    uint32_t best = start;
    for (uint32_t i = start + 1; i <= end; i++)
        if (group_free(p, i) > group_free(p, best)) best = i;
    return best;
}

static int place_journal(Mk4Plan *p, char *err, size_t errlen) {
    uint64_t goal = group_first(p, journal_group(p));
    uint64_t need = p->journal_blocks, lblk = 0, at = goal;
    uint64_t first_pblk = 0;
    bool wrapped = false;
    while (need) {
        uint64_t b = first_free(p, at);
        if (b >= p->blocks) {
            if (wrapped) { fail(err, errlen, "no room for the journal (%llu blocks)", (unsigned long long)(p->journal_blocks)); return -1; }
            wrapped = true;
            at = p->first_data_block;
            continue;
        }
        size_t i = used_at(p, b);
        uint64_t next = i < p->nused ? p->used[i].start : p->blocks;
        uint64_t run = next - b;
        if (run > need) run = need;
        if (!lblk) first_pblk = b;
        while (run) {                                           /* extents of at most 32768 blocks */
            uint32_t len = run > EXT_MAX_LEN ? EXT_MAX_LEN : (uint32_t)run;
            Mk4Extent *last = p->njext ? &p->jext[p->njext - 1] : NULL;
            if (last && last->pblk + last->len == b && last->len + len <= EXT_MAX_LEN) last->len += len;
            else {
                if (p->njext == sizeof p->jext / sizeof p->jext[0]) { fail(err, errlen, "the journal would need more than %llu extents", (unsigned long long)(p->njext)); return -1; }
                p->jext[p->njext++] = (Mk4Extent){ lblk, b, len };
            }
            if (used_add(p, b, len)) { fail(err, errlen, "out of memory"); return -1; }
            b += len;
            lblk += len;
            run -= len;
            need -= len;
        }
        at = b;
    }
    if (p->njext > 4) {                                         /* a leaf block: the block before the journal when it is free, else the first free one after it */
        if (p->njext > (p->bs - 12) / 12) { fail(err, errlen, "the journal would need more than one extent block (%llu extents)", (unsigned long long)(p->njext)); return -1; }
        uint64_t leaf = first_pblk > p->first_data_block && !is_used(p, first_pblk - 1) ? first_pblk - 1 : first_free(p, at);
        if (leaf >= p->blocks) { fail(err, errlen, "no room for the journal's extent block"); return -1; }
        p->journal_leaf = leaf;
        if (used_add(p, leaf, 1)) { fail(err, errlen, "out of memory"); return -1; }
    }
    return 0;
}

/* Without extents (ext3) the journal is block-mapped: its blocks are the first free ones of the volume, taken one by one, each indirect block just before the
 * first block it maps (12 direct blocks, the indirect block, the next ones, the double-indirect block, its first indirect block ...), as mke2fs lays them out. */
static int place_journal_map(Mk4Plan *p, char *err, size_t errlen) {
    uint32_t apb = p->bs / 4;
    uint64_t n = p->journal_blocks;
    if (n > E4_NDIR_BLOCKS + apb + (uint64_t)apb * apb) {
        fail(err, errlen, "a journal of %llu blocks needs a triple-indirect block without extent: give -J size= smaller", (unsigned long long)n);
        return -1;
    }
    p->jmap = malloc(n * sizeof *p->jmap);
    p->jind = calloc(apb, sizeof *p->jind);
    if (!p->jmap || !p->jind) { fail(err, errlen, "out of memory"); return -1; }
    uint64_t at = p->first_data_block;                          /* (from the volume's start: the middle is for extent-mapped journals only) */
    bool wrapped = false;
    for (uint64_t i = 0; i < n; i++) {
        uint64_t *want[3] = { NULL, NULL, NULL };
        int k = 0;
        if (i == E4_NDIR_BLOCKS) want[k++] = &p->jind0;
        if (i == E4_NDIR_BLOCKS + apb) want[k++] = &p->jdind;
        if (i >= E4_NDIR_BLOCKS + apb && (i - E4_NDIR_BLOCKS - apb) % apb == 0) want[k++] = &p->jind[p->njind++];
        want[k++] = &p->jmap[i];
        for (int j = 0; j < k; j++) {
            uint64_t b = first_free(p, at);
            if (b >= p->blocks && !wrapped) { wrapped = true; b = first_free(p, p->first_data_block); }
            if (b >= p->blocks) { fail(err, errlen, "no room for the journal (%llu blocks)", (unsigned long long)n); return -1; }
            if (used_add(p, b, 1)) { fail(err, errlen, "out of memory"); return -1; }
            *want[j] = b;
            at = b + 1;
        }
        uint64_t b = p->jmap[i];                                /* the runs of the journal's own blocks (to be zeroed) */
        Mk4Extent *last = p->njext ? &p->jext[p->njext - 1] : NULL;
        if (last && last->pblk + last->len == b && last->len < EXT_MAX_LEN) last->len++;
        else if (p->njext == sizeof p->jext / sizeof p->jext[0]) { fail(err, errlen, "the journal is in too many pieces"); return -1; }
        else p->jext[p->njext++] = (Mk4Extent){ i, b, 1 };
    }
    return 0;
}

int mk4_plan(const Mk4Request *r, uint64_t bytes, Mk4Plan *p, char *err, size_t errlen) {
    memset(p, 0, sizeof *p);
    if (apply_features(r, p, err, errlen)) return -1;
    p->bs = r->block_size ? r->block_size : 4096;
    if (p->bs < 1024 || p->bs > 65536 || (p->bs & (p->bs - 1))) { fail(err, errlen, "the block size must be a power of two from 1024 to 65536 (-b %llu)", (unsigned long long)(p->bs)); return -1; }
    for (p->log_bs = 0; (1024u << p->log_bs) < p->bs; p->log_bs++) {}
    p->inode_size = r->inode_size ? r->inode_size : 256;
    if (p->inode_size < 128 || p->inode_size > p->bs || (p->inode_size & (p->inode_size - 1))) {
        fail(err, errlen, "the inode size must be a power of two from 128 to the block size (-I %llu)", (unsigned long long)(p->inode_size));
        return -1;
    }
    p->desc_size = (p->incompat & INCOMPAT_64BIT) ? 64 : 32;
    p->desc_per_block = p->bs / p->desc_size;
    p->flex_size = 16;
    p->log_flex = 4;
    p->size_type = size_type(bytes);
    if (r->reserved_permille > 500) { fail(err, errlen, "-m: at most 50 %% can be reserved"); return -1; }
    if (geometry(r, bytes, p, err, errlen)) return -1;
    if (r->label[0]) memcpy(p->label, r->label, strnlen(r->label, 16));
    memcpy(p->uuid, r->uuid, 16);
    memcpy(p->hash_seed, r->hash_seed, 16);
    p->now = r->now;
    p->root_uid = r->root_uid;
    p->root_gid = r->root_gid;
    p->assume_zeroed = r->assume_zeroed;

    if (p->compat & COMPAT_HAS_JOURNAL) {
        uint64_t j = r->journal_mib ? r->journal_mib * MIB / p->bs : default_journal_blocks(p->blocks);
        if (!j) p->compat &= ~COMPAT_HAS_JOURNAL;                                 /* (below 2048 blocks: no journal, as mke2fs) */
        else if (j < 1024 || j > 10240000 || j > p->blocks / 2) {
            fail(err, errlen, "the journal must be 1024 blocks at least and at most half the volume (-J size=%llu MiB)", (unsigned long long)(r->journal_mib));
            return -1;
        }
        p->journal_blocks = (uint32_t)j;
    }

    p->g = calloc(p->groups, sizeof *p->g);
    if (!p->g) { fail(err, errlen, "out of memory"); return -1; }
    if (p->first_data_block && used_add(p, 0, p->first_data_block)) goto nomem;      /* the boot block of a 1 KiB volume is in no group */
    for (uint32_t g = 0; g < p->groups; g++) {
        p->g[g].has_super = group_has_super(p, g);
        if (p->g[g].has_super && used_add(p, group_first(p, g), 1 + p->gdt_blocks + p->rsv_gdt)) goto nomem;
    }
    if (place_group_tables(p, err, errlen)) return -1;
    uint64_t meta = 0;
    for (size_t i = 0; i < p->nused; i++) meta += p->used[i].end - p->used[i].start;

    p->root_block = first_free(p, p->first_data_block);
    if (p->root_block >= p->blocks || used_add(p, p->root_block, 1)) goto full;
    p->lf_nblocks = (uint32_t)div_ceil(16384, p->bs);                  /* lost+found: room for 16 KiB of names, at least 2 blocks, at most the 12 direct ones */
    if (p->lf_nblocks > E4_NDIR_BLOCKS) p->lf_nblocks = E4_NDIR_BLOCKS;
    if (p->lf_nblocks < 2) p->lf_nblocks = 2;
    for (uint32_t i = 0; i < p->lf_nblocks; i++) {
        p->lf_blocks[i] = first_free(p, p->first_data_block);
        if (p->lf_blocks[i] >= p->blocks || used_add(p, p->lf_blocks[i], 1)) goto full;
    }
    if (p->compat & COMPAT_RESIZE_INODE) {
        p->dind_block = first_free(p, p->first_data_block + p->gdt_blocks + p->rsv_gdt + 2 + p->ibpg);
        if (p->dind_block >= p->blocks || used_add(p, p->dind_block, 1)) goto full;
    }
    if (p->compat & COMPAT_HAS_JOURNAL) {
        if ((p->incompat & INCOMPAT_EXTENTS) ? place_journal(p, err, errlen) : place_journal_map(p, err, errlen)) return -1;
        meta += p->journal_blocks;
    }
    p->overhead = meta;

    bool flags = p->ro_compat & (RO_COMPAT_METADATA_CSUM | RO_COMPAT_GDT_CSUM);
    uint64_t free_total = 0;
    for (uint32_t g = 0; g < p->groups; g++) {
        Mk4Group *G = &p->g[g];
        G->free_blocks = group_free(p, g);
        uint32_t used = (uint64_t)g * p->ipg >= E4_FIRST_INO ? 0 : E4_FIRST_INO - g * p->ipg;     /* inodes 1..11 (they fill group 0 and */
        if (used > p->ipg) used = p->ipg;                                                         /* spill into group 1 when it has 8) */
        G->free_inodes = p->ipg - used;
        G->used_dirs = ((E4_ROOT_INO - 1) / p->ipg == g) + ((E4_FIRST_INO - 1) / p->ipg == g);
        free_total += G->free_blocks;
        G->flags = BG_INODE_ZEROED;                             /* every inode table is zeroed (or known to read as zeros) */
        if (!flags) continue;
        G->itable_unused = G->free_inodes;
        if (!used) G->flags |= BG_INODE_UNINIT;
        /* BLOCK_UNINIT: a bitmap that can be worked out from the group alone, as it holds nothing but its superblock copy and its own bitmaps and table */
        uint64_t a = group_first(p, g), e = group_end(p, g);
        uint64_t own = G->has_super ? 1 + p->gdt_blocks + p->rsv_gdt : 0;
        own += (G->block_bitmap >= a && G->block_bitmap < e) + (G->inode_bitmap >= a && G->inode_bitmap < e);
        if (G->inode_table >= a && G->inode_table + p->ibpg <= e) own += p->ibpg;
        if (g && g != p->groups - 1 && !used && e - a - G->free_blocks == own) G->flags |= BG_BLOCK_UNINIT;
    }
    p->free_blocks = free_total;
    p->free_inodes = p->inodes - E4_FIRST_INO;
    if (p->ro_compat & RO_COMPAT_METADATA_CSUM) p->csum_seed = crc32c(~0u, p->uuid, 16);
    return 0;
full:
    fail(err, errlen, "the volume is full before its first directories are made (too small?)");
    return -1;
nomem:
    fail(err, errlen, "out of memory");
    return -1;
}

void mk4_free(Mk4Plan *p) {
    free(p->g);
    free(p->used);
    free(p->jmap);
    free(p->jind);
    p->g = NULL;
    p->used = NULL;
    p->jmap = p->jind = NULL;
}

/* ---------------------------------------------------------------------------------------------- writing */

typedef struct {
    const Mk4Dev *dev;
    Mk4Plan *p;
    uint8_t *buf;                   /* writes to consecutive bytes are gathered here (up to 1 MiB) */
    uint64_t off;
    size_t len;
    int rc;
    const char *what;
    char *err;
    size_t errlen;
    uint64_t done, total;           /* progress: bytes */
    uint64_t written;               /* every byte handed to the device (s_kbytes_written) */
} Out;

#define GATHER (1024 * 1024)
static const uint8_t zbuf[64 * 1024];                          /* zeros: at least one block of the largest size */

static int out_flush(Out *o) {
    if (o->len && !o->rc) {
        int rc = o->dev->write(o->dev->ctx, o->off, o->buf, o->len);
        if (rc) {
            o->rc = rc < 0 ? rc : -EIO;
            if (o->err) snprintf(o->err, o->errlen, "writing %s at byte %llu failed: %s", o->what, (unsigned long long)o->off, strerror(-o->rc));
        }
        o->written += o->len;
        o->done += o->len;
        if (o->dev->progress) o->dev->progress(o->dev->ctx, o->done, o->total);
    }
    o->len = 0;
    return o->rc;
}

static int out_write(Out *o, uint64_t off, const void *data, size_t n, const char *what) {
    if (o->rc) return o->rc;
    if (o->len && (off != o->off + o->len || o->len + n > GATHER)) out_flush(o);
    if (o->rc) return o->rc;
    if (!o->len) { o->off = off; o->what = what; }
    if (n > GATHER) {
        int rc = o->dev->write(o->dev->ctx, off, data, n);
        if (rc && !o->rc) {
            o->rc = rc < 0 ? rc : -EIO;
            if (o->err) snprintf(o->err, o->errlen, "writing %s at byte %llu failed: %s", what, (unsigned long long)off, strerror(-o->rc));
        }
        o->written += n;
        return o->rc;
    }
    memcpy(o->buf + o->len, data, n);
    o->len += n;
    return 0;
}

static int out_zero(Out *o, uint64_t off, uint64_t n, const char *what) {
    if (out_flush(o)) return o->rc;
    if (o->dev->zero) {
        int rc = o->dev->zero(o->dev->ctx, off, n);
        if (rc) {
            o->rc = rc < 0 ? rc : -EIO;
            if (o->err) snprintf(o->err, o->errlen, "zeroing %s at byte %llu failed: %s", what, (unsigned long long)off, strerror(-o->rc));
            return o->rc;
        }
        o->written += n;
        o->done += n;
        if (o->dev->progress) o->dev->progress(o->dev->ctx, o->done, o->total);
        return 0;
    }
    while (n && !o->rc) {
        size_t k = n > sizeof zbuf ? sizeof zbuf : (size_t)n;
        out_write(o, off, zbuf, k, what);
        off += k;
        n -= k;
    }
    return out_flush(o);
}

static void inode_csum(const Mk4Plan *p, uint32_t ino, uint8_t *raw) {
    if (!(p->ro_compat & RO_COMPAT_METADATA_CSUM)) return;
    uint32_t extra = p->inode_size > 128 ? (uint32_t)(raw[I_EXTRA_ISIZE] | raw[I_EXTRA_ISIZE + 1] << 8) : 0;
    bool hi = p->inode_size > 128 && 128 + extra >= I_CHECKSUM_HI + 2;
    put16(raw + I_CHECKSUM_LO, 0);
    if (hi) put16(raw + I_CHECKSUM_HI, 0);
    uint8_t b[4];
    put32(b, ino);
    uint32_t c = crc32c(p->csum_seed, b, 4);
    put32(b, get32(raw + I_GENERATION));
    c = crc32c(c, b, 4);
    c = crc32c(c, raw, p->inode_size);
    put16(raw + I_CHECKSUM_LO, c & 0xFFFF);
    if (hi) put16(raw + I_CHECKSUM_HI, c >> 16);
}

static uint32_t ino_seed(const Mk4Plan *p, uint32_t ino) {
    uint8_t b[4];
    put32(b, ino);
    uint32_t c = crc32c(p->csum_seed, b, 4);
    put32(b, 0);                                                /* generation 0: every inode mkfs makes */
    return crc32c(c, b, 4);
}

/* An inode of mkfs's own: mode, owner, size, links, times (now, nanoseconds 0), the extra fields' size, i_blocks counted in 512-byte units. */
static void inode_base(const Mk4Plan *p, uint8_t *raw, uint16_t mode, uint32_t uid, uint32_t gid, uint64_t size, uint16_t links, uint64_t nblocks) {
    memset(raw, 0, p->inode_size);
    put16(raw + I_MODE, mode);
    put16(raw + I_UID, uid & 0xFFFF);
    put16(raw + 0x78, uid >> 16);
    put16(raw + I_GID, gid & 0xFFFF);
    put16(raw + 0x7A, gid >> 16);
    put32(raw + I_SIZE_LO, (uint32_t)size);
    put32(raw + I_SIZE_HIGH, (uint32_t)(size >> 32));
    uint32_t t = (uint32_t)p->now;
    put32(raw + I_ATIME, t);
    put32(raw + I_CTIME, t);
    put32(raw + I_MTIME, t);
    put16(raw + I_LINKS_COUNT, links);
    uint64_t sectors = nblocks * (p->bs / 512);
    put32(raw + I_BLOCKS_LO, (uint32_t)sectors);
    put16(raw + I_BLOCKS_HIGH, (uint32_t)(sectors >> 32));
    if (p->inode_size > 128) {                                  /* (whatever the extra_isize feature says, as mke2fs) */
        put16(raw + I_EXTRA_ISIZE, 32);
        put32(raw + I_CRTIME, t);
    }
}

/* One run of blocks as the inode's mapping: an extent root of one entry, or the direct pointers of a block map. */
static void map_blocks(const Mk4Plan *p, uint8_t *raw, const uint64_t *blk, uint32_t n) {
    uint8_t *ib = raw + I_BLOCK;
    if (p->incompat & INCOMPAT_EXTENTS) {
        put32(raw + I_FLAGS, I_FLAG_EXTENTS);
        put16(ib, EXT_MAGIC);
        put16(ib + 6, 0);
        put16(ib + 4, 4);
        uint32_t e = 0;
        for (uint32_t i = 0; i < n; i++) {                      /* consecutive blocks share an extent */
            if (i && blk[i] == blk[i - 1] + 1) {
                uint8_t *x = ib + 12 + 12 * (e - 1);
                put16(x + 4, (uint32_t)(x[4] | x[5] << 8) + 1);
                continue;
            }
            uint8_t *x = ib + 12 + 12 * e++;
            put32(x, i);
            put16(x + 4, 1);
            put16(x + 6, (uint32_t)(blk[i] >> 32));
            put32(x + 8, (uint32_t)blk[i]);
        }
        put16(ib + 2, e);
    } else {
        for (uint32_t i = 0; i < n && i < E4_NDIR_BLOCKS; i++) put32(ib + 4 * i, (uint32_t)blk[i]);
    }
}

static void dirent(uint8_t *b, uint32_t ino, uint32_t rec_len, const char *name, uint8_t type, const Mk4Plan *p) {
    size_t n = strlen(name);
    put32(b, ino);
    put16(b + 4, rec_len >= 65536 ? 65535 : rec_len);           /* (a record of a whole 64 KiB block: 65535) */
    b[6] = (uint8_t)n;
    b[7] = (p->incompat & INCOMPAT_FILETYPE) ? type : 0;
    memcpy(b + 8, name, n);
}

static void dir_tail(const Mk4Plan *p, uint8_t *b, uint32_t ino) {
    if (!(p->ro_compat & RO_COMPAT_METADATA_CSUM)) return;
    uint8_t *t = b + p->bs - 12;
    memset(t, 0, 12);
    put16(t + 4, 12);
    t[7] = DE_TAIL_TYPE;
    put32(t + 8, crc32c(ino_seed(p, ino), b, p->bs - 12));
}

static void fill_sb(const Mk4Plan *p, uint8_t *sb, const uint8_t *journal_inode) {
    memset(sb, 0, E4_SUPER_SIZE);
    put32(sb + SB_INODES_COUNT, (uint32_t)p->inodes);
    put32(sb + SB_BLOCKS_COUNT_LO, (uint32_t)p->blocks);
    put32(sb + SB_BLOCKS_COUNT_HI, (uint32_t)(p->blocks >> 32));
    put32(sb + SB_R_BLOCKS_COUNT_LO, (uint32_t)p->r_blocks);
    put32(sb + SB_R_BLOCKS_COUNT_HI, (uint32_t)(p->r_blocks >> 32));
    put32(sb + SB_FREE_BLOCKS_LO, (uint32_t)p->free_blocks);
    put32(sb + SB_FREE_BLOCKS_HI, (uint32_t)(p->free_blocks >> 32));
    put32(sb + SB_FREE_INODES, (uint32_t)p->free_inodes);
    put32(sb + SB_FIRST_DATA_BLOCK, (uint32_t)p->first_data_block);
    put32(sb + SB_LOG_BLOCK_SIZE, p->log_bs);
    put32(sb + SB_LOG_CLUSTER_SIZE, p->log_bs);
    put32(sb + SB_BLOCKS_PER_GROUP, p->bpg);
    put32(sb + SB_CLUSTERS_PER_GROUP, p->bpg);
    put32(sb + SB_INODES_PER_GROUP, p->ipg);
    put32(sb + SB_WTIME, (uint32_t)p->now);
    put16(sb + SB_MAX_MNT_COUNT, 0xFFFF);                       /* -1: no check after a number of mounts (mke2fs.conf: enable_periodic_fsck = 0) */
    put16(sb + SB_MAGIC, E4_MAGIC);
    put16(sb + SB_STATE, SB_STATE_CLEAN);
    put16(sb + SB_ERRORS, SB_ERRORS_CONTINUE);
    put32(sb + SB_LASTCHECK, (uint32_t)p->now);
    put32(sb + SB_CREATOR_OS, SB_OS_LINUX);
    put32(sb + SB_REV_LEVEL, SB_DYNAMIC_REV);
    put32(sb + SB_FIRST_INO, E4_FIRST_INO);
    put16(sb + SB_INODE_SIZE, p->inode_size);
    put32(sb + SB_FEATURE_COMPAT, p->compat);
    put32(sb + SB_FEATURE_INCOMPAT, p->incompat);
    put32(sb + SB_FEATURE_RO_COMPAT, p->ro_compat);
    memcpy(sb + SB_UUID, p->uuid, 16);
    memcpy(sb + SB_VOLUME_NAME, p->label, strnlen(p->label, 16));
    put16(sb + SB_RESERVED_GDT_BLOCKS, p->rsv_gdt);
    if (p->compat & COMPAT_HAS_JOURNAL) {
        put32(sb + SB_JOURNAL_INUM, E4_JOURNAL_INO);
        sb[SB_JNL_BACKUP_TYPE] = SB_JNL_BACKUP_BLOCKS;
        memcpy(sb + SB_JNL_BLOCKS, journal_inode + I_BLOCK, 60);            /* the journal inode's i_block, then i_size_high and i_size */
        memcpy(sb + SB_JNL_BLOCKS + 60, journal_inode + I_SIZE_HIGH, 4);
        memcpy(sb + SB_JNL_BLOCKS + 64, journal_inode + I_SIZE_LO, 4);
    }
    memcpy(sb + SB_HASH_SEED, p->hash_seed, 16);
    sb[SB_DEF_HASH_VERSION] = SB_HASH_HALF_MD4;
    put16(sb + SB_DESC_SIZE, (p->incompat & INCOMPAT_64BIT) ? p->desc_size : 0);
    put32(sb + SB_DEFAULT_MOUNT_OPTS, SB_DEFM_XATTR_USER | SB_DEFM_ACL);
    put32(sb + SB_MKFS_TIME, (uint32_t)p->now);
    if (p->inode_size > 128) {
        put16(sb + SB_MIN_EXTRA_ISIZE, 32);
        put16(sb + SB_WANT_EXTRA_ISIZE, 32);
    }
    put32(sb + SB_FLAGS, SB_FLAGS_SIGNED_HASH);
    if (p->incompat & INCOMPAT_FLEX_BG) sb[SB_LOG_GROUPS_PER_FLEX] = (uint8_t)p->log_flex;
    uint64_t kib = p->kbytes_written / 1024;
    put32(sb + SB_KBYTES_WRITTEN, (uint32_t)kib);
    put32(sb + SB_KBYTES_WRITTEN + 4, (uint32_t)(kib >> 32));
    put32(sb + SB_OVERHEAD_CLUSTERS, (uint32_t)p->overhead);
    if (p->ro_compat & RO_COMPAT_METADATA_CSUM) {
        sb[SB_CHECKSUM_TYPE] = SB_CSUM_CRC32C;
        if (p->incompat & INCOMPAT_CSUM_SEED) put32(sb + SB_CHECKSUM_SEED, p->csum_seed);
    }
}

static void sb_csum(const Mk4Plan *p, uint8_t *sb) {
    if (p->ro_compat & RO_COMPAT_METADATA_CSUM) put32(sb + SB_CHECKSUM, crc32c(~0u, sb, SB_CHECKSUM));
}

/* The block bitmap of group g: the blocks in use, and the bits past the group's end (up to the block's end) set. */
static void block_bitmap(const Mk4Plan *p, uint32_t g, uint8_t *b) {
    memset(b, 0, p->bs);
    uint64_t a = group_first(p, g), e = group_end(p, g);
    for (size_t i = used_at(p, a); i < p->nused && p->used[i].start < e; i++) {
        uint64_t s = p->used[i].start > a ? p->used[i].start : a, t = p->used[i].end < e ? p->used[i].end : e;
        for (uint64_t x = s - a; x < t - a; x++) b[x >> 3] |= (uint8_t)(1u << (x & 7));
    }
    for (uint64_t x = e - a; x < (uint64_t)p->bs * 8; x++) b[x >> 3] |= (uint8_t)(1u << (x & 7));
}

static void inode_bitmap(const Mk4Plan *p, uint32_t g, uint8_t *b) {
    memset(b, 0, p->bs);
    for (uint64_t ino = (uint64_t)g * p->ipg + 1; ino <= E4_FIRST_INO && ino <= (uint64_t)(g + 1) * p->ipg; ino++) {
        uint32_t x = (uint32_t)(ino - 1 - (uint64_t)g * p->ipg);
        b[x >> 3] |= (uint8_t)(1u << (x & 7));
    }
    for (uint64_t x = p->ipg; x < (uint64_t)p->bs * 8; x++) b[x >> 3] |= (uint8_t)(1u << (x & 7));
}

static void fill_desc(const Mk4Plan *p, uint32_t g, uint8_t *d, uint32_t bb_csum, uint32_t ib_csum) {
    const Mk4Group *G = &p->g[g];
    memset(d, 0, p->desc_size);
    put32(d + GD_BLOCK_BITMAP_LO, (uint32_t)G->block_bitmap);
    put32(d + GD_INODE_BITMAP_LO, (uint32_t)G->inode_bitmap);
    put32(d + GD_INODE_TABLE_LO, (uint32_t)G->inode_table);
    put16(d + GD_FREE_BLOCKS_LO, G->free_blocks & 0xFFFF);
    put16(d + GD_FREE_INODES_LO, G->free_inodes & 0xFFFF);
    put16(d + GD_USED_DIRS_LO, G->used_dirs & 0xFFFF);
    put16(d + GD_FLAGS, G->flags);
    put16(d + GD_ITABLE_UNUSED_LO, G->itable_unused & 0xFFFF);
    put16(d + GD_BLOCK_BITMAP_CSUM_LO, bb_csum & 0xFFFF);
    put16(d + GD_INODE_BITMAP_CSUM_LO, ib_csum & 0xFFFF);
    if (p->desc_size >= 64) {
        put32(d + GD_BLOCK_BITMAP_HI, (uint32_t)(G->block_bitmap >> 32));
        put32(d + GD_INODE_BITMAP_HI, (uint32_t)(G->inode_bitmap >> 32));
        put32(d + GD_INODE_TABLE_HI, (uint32_t)(G->inode_table >> 32));
        put16(d + GD_FREE_BLOCKS_HI, G->free_blocks >> 16);
        put16(d + GD_FREE_INODES_HI, G->free_inodes >> 16);
        put16(d + GD_USED_DIRS_HI, G->used_dirs >> 16);
        put16(d + GD_ITABLE_UNUSED_HI, G->itable_unused >> 16);
        put16(d + GD_BLOCK_BITMAP_CSUM_HI, bb_csum >> 16);
        put16(d + GD_INODE_BITMAP_CSUM_HI, ib_csum >> 16);
    }
    uint8_t gb[4];
    put32(gb, g);
    if (p->ro_compat & RO_COMPAT_METADATA_CSUM) {              /* crc32c(seed, group, the descriptor with its checksum as zeros), the low 16 bits */
        uint32_t c = crc32c(p->csum_seed, gb, 4);
        c = crc32c(c, d, p->desc_size);
        put16(d + GD_CHECKSUM, c & 0xFFFF);
    } else if (p->ro_compat & RO_COMPAT_GDT_CSUM) {            /* crc16(~0, uuid, group, the descriptor without its checksum) */
        uint16_t c = crc16(0xFFFF, p->uuid, 16);
        c = crc16(c, gb, 4);
        c = crc16(c, d, GD_CHECKSUM);
        if (p->desc_size > GD_CHECKSUM + 2) c = crc16(c, d + GD_CHECKSUM + 2, p->desc_size - GD_CHECKSUM - 2);
        put16(d + GD_CHECKSUM, c);
    }
}

int mk4_write(Mk4Plan *p, const Mk4Dev *dev, char *err, size_t errlen) {
    Out o = { .dev = dev, .p = p, .err = err, .errlen = errlen };
    uint32_t bs = p->bs;
    uint8_t *blk = calloc(1, bs), *gdt = calloc(p->gdt_blocks, bs), *sb = calloc(1, E4_SUPER_SIZE), *jino = calloc(1, p->inode_size);
    uint32_t itb = (uint32_t)div_ceil((uint64_t)E4_FIRST_INO * p->inode_size, bs);        /* the inode table blocks that hold inodes 1..11 */
    uint8_t *itab = calloc(itb, bs);
    o.buf = malloc(GATHER);
    if (!blk || !gdt || !sb || !jino || !itab || !o.buf) {
        free(blk); free(gdt); free(sb); free(jino); free(itab); free(o.buf);
        if (err) snprintf(err, errlen, "out of memory");
        return -ENOMEM;
    }

    /* what is zeroed: the inode tables, the journal, the reserved descriptor blocks of the backup groups (the bulk of the work) */
    uint64_t zero_total = 0;
    if (!p->assume_zeroed) {
        zero_total = (uint64_t)p->groups * p->ibpg * bs + (uint64_t)p->journal_blocks * bs;
        for (uint32_t g = 1; g < p->groups; g++) if (p->g[g].has_super) zero_total += (uint64_t)p->rsv_gdt * bs;
    }
    o.total = zero_total + (uint64_t)p->groups * 2 * bs + (uint64_t)p->gdt_blocks * bs * 2;

    /* 1. the old superblock goes first, so that a volume made halfway is not taken for the old one; the boot sector area with it (old FAT and NTFS marks) */
    out_zero(&o, 0, 2048, "the boot sector and the old superblock");
    if (bs > 2048) out_zero(&o, 2048, bs - 2048, "the rest of block 0");

    /* 2. zeros */
    if (!p->assume_zeroed) {
        for (uint32_t g = 0; g < p->groups && !o.rc; g++) out_zero(&o, p->g[g].inode_table * bs, (uint64_t)p->ibpg * bs, "an inode table");
        for (uint32_t i = 0; i < p->njext && !o.rc; i++) out_zero(&o, p->jext[i].pblk * bs, (uint64_t)p->jext[i].len * bs, "the journal");
        for (uint32_t g = 1; g < p->groups && !o.rc; g++)
            if (p->g[g].has_super && p->rsv_gdt) out_zero(&o, (group_first(p, g) + 1 + p->gdt_blocks) * bs, (uint64_t)p->rsv_gdt * bs, "reserved descriptor blocks");
    }

    /* 3. the bitmaps, and the descriptors that carry their checksums */
    bool csum = p->ro_compat & RO_COMPAT_METADATA_CSUM;
    for (uint32_t g = 0; g < p->groups && !o.rc; g++) {     /* (a bitmap that its group's flag calls uninitialised is not read by anybody: it gets zeros, no checksum) */
        uint32_t bbc = 0, ibc = 0;
        if (p->g[g].flags & BG_BLOCK_UNINIT) {
            if (!p->assume_zeroed) out_write(&o, p->g[g].block_bitmap * bs, zbuf, bs, "a block bitmap");
        } else {
            block_bitmap(p, g, blk);
            if (csum) bbc = crc32c(p->csum_seed, blk, p->bpg / 8);
            out_write(&o, p->g[g].block_bitmap * bs, blk, bs, "a block bitmap");
        }
        if (p->g[g].flags & BG_INODE_UNINIT) {
            if (!p->assume_zeroed) out_write(&o, p->g[g].inode_bitmap * bs, zbuf, bs, "an inode bitmap");
        } else {
            inode_bitmap(p, g, blk);
            if (csum) ibc = crc32c(p->csum_seed, blk, p->ipg / 8);
            out_write(&o, p->g[g].inode_bitmap * bs, blk, bs, "an inode bitmap");
        }
        fill_desc(p, g, gdt + (size_t)g * p->desc_size, bbc, ibc);
    }

    /* 4. the inodes: 1 (bad blocks: times only), 2 (/), 3..6, 9, 10 (reserved: zeros), 7 (resize), 8 (journal), 11 (lost+found) */
    uint32_t isz = p->inode_size;
    uint8_t *ino1 = itab, *raw;
    memset(ino1, 0, isz);
    put32(ino1 + I_ATIME, (uint32_t)p->now);
    put32(ino1 + I_CTIME, (uint32_t)p->now);
    put32(ino1 + I_MTIME, (uint32_t)p->now);
    inode_csum(p, 1, ino1);
    for (uint32_t i = 3; i <= 10; i++) inode_csum(p, i, itab + (size_t)(i - 1) * isz);     /* (7 and 8 are made again below when they are used) */

    raw = itab + (size_t)(E4_ROOT_INO - 1) * isz;
    inode_base(p, raw, S_IFDIR_BITS | 0755, p->root_uid, p->root_gid, bs, 3, 1);
    map_blocks(p, raw, &p->root_block, 1);
    inode_csum(p, E4_ROOT_INO, raw);

    raw = itab + (size_t)(E4_FIRST_INO - 1) * isz;
    inode_base(p, raw, S_IFDIR_BITS | 0700, 0, 0, (uint64_t)p->lf_nblocks * bs, 2, p->lf_nblocks);
    map_blocks(p, raw, p->lf_blocks, p->lf_nblocks);
    inode_csum(p, E4_FIRST_INO, raw);

    uint32_t apb = bs / 4;
    uint32_t nsuper = 0;
    for (uint32_t g = 0; g < p->groups; g++) nsuper += p->g[g].has_super;
    if (p->compat & COMPAT_RESIZE_INODE) {
        raw = itab + (size_t)(E4_RESIZE_INO - 1) * isz;
        uint64_t size = ((uint64_t)E4_NDIR_BLOCKS + apb + (uint64_t)apb * apb) * bs;    /* the end of the double-indirect range */
        inode_base(p, raw, S_IFREG_BITS | 0600, 0, 0, size, 1, 1 + (uint64_t)p->rsv_gdt * nsuper);
        put32(raw + I_BLOCK + 4 * E4_DIND_BLOCK, (uint32_t)p->dind_block);
        inode_csum(p, E4_RESIZE_INO, raw);
    }

    if (p->compat & COMPAT_HAS_JOURNAL) {
        raw = itab + (size_t)(E4_JOURNAL_INO - 1) * isz;
        uint64_t mapblocks = p->jmap ? (p->jind0 != 0) + (p->jdind != 0) + p->njind : 0;
        inode_base(p, raw, S_IFREG_BITS | 0600, 0, 0, (uint64_t)p->journal_blocks * bs, 1, p->journal_blocks + (p->journal_leaf ? 1 : 0) + mapblocks);
        uint8_t *ib = raw + I_BLOCK;
        if (p->jmap) {                                          /* ext3: the block map and its indirect blocks */
            for (uint32_t i = 0; i < E4_NDIR_BLOCKS && i < p->journal_blocks; i++) put32(ib + 4 * i, (uint32_t)p->jmap[i]);
            put32(ib + 4 * E4_IND_BLOCK, (uint32_t)p->jind0);
            put32(ib + 4 * E4_DIND_BLOCK, (uint32_t)p->jdind);
            if (p->jind0) {
                memset(blk, 0, bs);
                for (uint64_t i = E4_NDIR_BLOCKS; i < p->journal_blocks && i < E4_NDIR_BLOCKS + apb; i++) put32(blk + 4 * (i - E4_NDIR_BLOCKS), (uint32_t)p->jmap[i]);
                out_write(&o, p->jind0 * bs, blk, bs, "the journal's indirect block");
            }
            if (p->jdind) {
                memset(blk, 0, bs);
                for (uint32_t k = 0; k < p->njind; k++) put32(blk + 4 * k, (uint32_t)p->jind[k]);
                out_write(&o, p->jdind * bs, blk, bs, "the journal's double-indirect block");
                for (uint32_t k = 0; k < p->njind && !o.rc; k++) {
                    memset(blk, 0, bs);
                    uint64_t first = E4_NDIR_BLOCKS + apb + (uint64_t)k * apb;
                    for (uint64_t i = first; i < p->journal_blocks && i < first + apb; i++) put32(blk + 4 * (i - first), (uint32_t)p->jmap[i]);
                    out_write(&o, p->jind[k] * bs, blk, bs, "the journal's indirect block");
                }
            }
        } else if (!p->journal_leaf) {                          /* extents, all of them in the inode */
            put32(raw + I_FLAGS, I_FLAG_EXTENTS);
            put16(ib, EXT_MAGIC);
            put16(ib + 4, 4);
            put16(ib + 2, p->njext);
            for (uint32_t i = 0; i < p->njext; i++) {
                uint8_t *x = ib + 12 + 12 * i;
                put32(x, (uint32_t)p->jext[i].lblk);
                put16(x + 4, p->jext[i].len);
                put16(x + 6, (uint32_t)(p->jext[i].pblk >> 32));
                put32(x + 8, (uint32_t)p->jext[i].pblk);
            }
        } else {                                                /* depth 1: one index entry, the extents in the leaf block */
            put32(raw + I_FLAGS, I_FLAG_EXTENTS);
            put16(ib, EXT_MAGIC);
            put16(ib + 4, 4);
            for (uint32_t i = 1; i < 4; i++) {                  /* behind the index entry the root still holds the extents it had before it was split, */
                uint8_t *x = ib + 12 + 12 * i;                  /* as mke2fs leaves them (unused: the header says one entry; they keep the images equal) */
                put32(x, (uint32_t)p->jext[i].lblk);
                put16(x + 4, p->jext[i].len);
                put16(x + 6, (uint32_t)(p->jext[i].pblk >> 32));
                put32(x + 8, (uint32_t)p->jext[i].pblk);
            }
            put16(ib + 2, 1);
            put16(ib + 6, 1);
            put32(ib + 12, 0);
            put32(ib + 16, (uint32_t)p->journal_leaf);
            put16(ib + 20, (uint32_t)(p->journal_leaf >> 32));
            memset(blk, 0, bs);
            uint32_t max = (bs - 12) / 12;
            put16(blk, EXT_MAGIC);
            put16(blk + 2, p->njext);
            put16(blk + 4, max);
            for (uint32_t i = 0; i < p->njext; i++) {
                uint8_t *x = blk + 12 + 12 * i;
                put32(x, (uint32_t)p->jext[i].lblk);
                put16(x + 4, p->jext[i].len);
                put16(x + 6, (uint32_t)(p->jext[i].pblk >> 32));
                put32(x + 8, (uint32_t)p->jext[i].pblk);
            }
            if (csum) put32(blk + 12 + 12 * max, crc32c(ino_seed(p, E4_JOURNAL_INO), blk, 12 + 12 * max));
            out_write(&o, p->journal_leaf * bs, blk, bs, "the journal's extent block");
        }
        inode_csum(p, E4_JOURNAL_INO, raw);
        memcpy(jino, raw, isz);

        memset(blk, 0, bs);                                     /* the journal superblock (jbd2, version 2, big endian): empty, sequence 1 */
        put32be(blk + 0x00, JBD2_MAGIC);
        put32be(blk + 0x04, JBD2_SUPERBLOCK_V2);
        put32be(blk + 0x0C, bs);
        put32be(blk + 0x10, p->journal_blocks);
        put32be(blk + 0x14, 1);
        put32be(blk + 0x18, 1);
        memcpy(blk + 0x30, p->uuid, 16);
        put32be(blk + 0x40, 1);
        out_write(&o, p->jext[0].pblk * bs, blk, bs, "the journal superblock");
    }
    for (uint32_t g = 0; (uint64_t)g * p->ipg < E4_FIRST_INO; g++) {      /* each group's part of inodes 1..11 (a group of 8 inodes leaves 9..11 to group 1) */
        uint64_t first = (uint64_t)g * p->ipg, n = E4_FIRST_INO - first < p->ipg ? E4_FIRST_INO - first : p->ipg;
        out_write(&o, p->g[g].inode_table * bs, itab + first * isz, (size_t)div_ceil(n * isz, bs) * bs, "the first inodes");
    }

    /* 5. the root directory and lost+found */
    uint32_t tail = csum ? 12 : 0;
    memset(blk, 0, bs);
    dirent(blk, E4_ROOT_INO, 12, ".", DE_TYPE_DIR, p);
    dirent(blk + 12, E4_ROOT_INO, 12, "..", DE_TYPE_DIR, p);
    dirent(blk + 24, E4_FIRST_INO, bs - 24 - tail, "lost+found", DE_TYPE_DIR, p);
    dir_tail(p, blk, E4_ROOT_INO);
    out_write(&o, p->root_block * bs, blk, bs, "the root directory");
    for (uint32_t i = 0; i < p->lf_nblocks; i++) {
        memset(blk, 0, bs);
        if (i == 0) {
            dirent(blk, E4_FIRST_INO, 12, ".", DE_TYPE_DIR, p);
            dirent(blk + 12, E4_ROOT_INO, bs - 12 - tail, "..", DE_TYPE_DIR, p);
        } else {
            dirent(blk, 0, bs - tail, "", 0, p);
        }
        dir_tail(p, blk, E4_FIRST_INO);
        out_write(&o, p->lf_blocks[i] * bs, blk, bs, "lost+found");
    }

    /* 6. the resize inode: its double-indirect block points at group 0's reserved descriptor blocks, each of which lists its copies in the backup groups */
    if (p->compat & COMPAT_RESIZE_INODE) {
        uint64_t gdt0 = p->first_data_block + 1;
        memset(blk, 0, bs);
        for (uint32_t r = 0; r < p->rsv_gdt; r++) {
            uint64_t b = gdt0 + p->gdt_blocks + r;
            put32(blk + 4 * ((b - gdt0) % apb), (uint32_t)b);
        }
        out_write(&o, p->dind_block * bs, blk, bs, "the resize inode");
        for (uint32_t r = 0; r < p->rsv_gdt && !o.rc; r++) {
            memset(blk, 0, bs);
            uint32_t j = 0;
            for (uint32_t g = 1; g < p->groups && j < apb; g++)
                if (p->g[g].has_super) put32(blk + 4 * j++, (uint32_t)(group_first(p, g) + 1 + p->gdt_blocks + r));
            out_write(&o, (gdt0 + p->gdt_blocks + r) * bs, blk, bs, "a reserved descriptor block");
        }
    }

    /* 7. the descriptors and the superblock copies of the backup groups; every copy says how much mkfs will have written (s_kbytes_written) */
    uint64_t rest = E4_SUPER_SIZE;
    for (uint32_t g = 0; g < p->groups; g++) if (p->g[g].has_super) rest += (uint64_t)p->gdt_blocks * bs + (g ? bs : 0);
    p->kbytes_written = o.written + o.len + rest;
    fill_sb(p, sb, jino);
    for (uint32_t g = 0; g < p->groups && !o.rc; g++) {
        if (!p->g[g].has_super) continue;
        uint64_t at = group_first(p, g);
        out_write(&o, (at + 1) * bs, gdt, (size_t)p->gdt_blocks * bs, "the group descriptors");
        if (g == 0) continue;
        memset(blk, 0, bs);
        memcpy(blk, sb, E4_SUPER_SIZE);
        put16(blk + SB_BLOCK_GROUP_NR, g & 0xFFFF);
        put16(blk + SB_STATE, 0);                               /* a copy says "not clean", as mke2fs's do: a volume brought back from one gets a full check */
        sb_csum(p, blk);
        out_write(&o, at * bs, blk, bs, "a backup superblock");
    }
    out_flush(&o);
    if (!o.rc && dev->flush && dev->flush(dev->ctx)) {
        o.rc = -EIO;
        if (err) snprintf(err, errlen, "flushing the device's cache failed");
    }

    /* 8. last, the primary superblock: from here on the volume is one */
    if (!o.rc) {
        sb_csum(p, sb);
        out_write(&o, E4_SUPER_OFFSET, sb, E4_SUPER_SIZE, "the superblock");
        out_flush(&o);
        if (!o.rc && dev->flush && dev->flush(dev->ctx)) {
            o.rc = -EIO;
            if (err) snprintf(err, errlen, "flushing the device's cache after the superblock failed");
        }
    }
    free(blk); free(gdt); free(sb); free(jino); free(itab); free(o.buf);
    return o.rc;
}
