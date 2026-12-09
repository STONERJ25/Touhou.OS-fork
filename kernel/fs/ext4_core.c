/*
 * ext2, ext3 and ext4, read only: the parser (see ext4_priv.h for the rules it keeps, docs/EXT4.md for what it supports). The structures follow the published
 * on-disk layout (the kernel.org "ext4 Disk Layout" document, e2fsprogs' ext4(5) and mke2fs(8)); every offset used is named next to the place it is read.
 *
 * What a reader needs, in the order of this file: the volume (superblock, geometry checks, group descriptors, a cache of metadata blocks), inodes (decoded once
 * into an Ext4File), the map from a file's logical blocks to the volume's (extent trees and ext2/ext3 block maps), reads, directories, symbolic links, statfs.
 * Everything that comes from the disk is checked before it is used: a damaged volume costs an error code, never a hang, an overrun or a panic.
 */
#include "ext4_priv.h"

#define WHY(...) do { if (why && whyn) snprintf(why, whyn, __VA_ARGS__); } while (0)

#ifdef EXT4_HOST
extern void (*ext4_meta_hook)(u64 blk, u32 bsize);      /* the fuzz of tests/host/ext4tool.c learns which blocks are metadata */
#endif

static bool is_pow2(u32 x) { return x && !(x & (x - 1)); }

/* ---------------------------------------------------------------------------------------------- feature names (ext4(5)) */

typedef struct { u32 bit; const char *name; } FeatName;

static const FeatName F_COMPAT[] = {
    { 0x1, "dir_prealloc" }, { 0x2, "imagic_inodes" }, { 0x4, "has_journal" }, { 0x8, "ext_attr" }, { 0x10, "resize_inode" }, { 0x20, "dir_index" },
    { 0x40, "lazy_bg" }, { 0x100, "snapshot_bitmap" }, { 0x200, "sparse_super2" }, { 0x400, "fast_commit" }, { 0x800, "stable_inodes" }, { 0x1000, "orphan_file" },
};
static const FeatName F_INCOMPAT[] = {
    { 0x1, "compression" }, { 0x2, "filetype" }, { 0x4, "needs_recovery" }, { 0x8, "journal_dev" }, { 0x10, "meta_bg" }, { 0x40, "extent" }, { 0x80, "64bit" },
    { 0x100, "mmp" }, { 0x200, "flex_bg" }, { 0x400, "ea_inode" }, { 0x1000, "dirdata" }, { 0x2000, "metadata_csum_seed" }, { 0x4000, "large_dir" },
    { 0x8000, "inline_data" }, { 0x10000, "encrypt" }, { 0x20000, "casefold" },
};
static const FeatName F_RO[] = {
    { 0x1, "sparse_super" }, { 0x2, "large_file" }, { 0x4, "btree_dir" }, { 0x8, "huge_file" }, { 0x10, "uninit_bg" }, { 0x20, "dir_nlink" }, { 0x40, "extra_isize" },
    { 0x80, "has_snapshot" }, { 0x100, "quota" }, { 0x200, "bigalloc" }, { 0x400, "metadata_csum" }, { 0x800, "replica" }, { 0x1000, "read-only" }, { 0x2000, "project" },
    { 0x4000, "shared_blocks" }, { 0x8000, "verity" }, { 0x10000, "orphan_present" },
};

static size_t feat_text(char *buf, size_t cap, size_t n, const FeatName *t, size_t nt, u32 word) {
    for (size_t i = 0; i < nt; i++) {
        if (!(word & t[i].bit)) continue;
        int w = snprintf(buf + n, n < cap ? cap - n : 0, "%s%s", n ? " " : "", t[i].name);
        if (w > 0) n += (size_t)w;
        word &= ~t[i].bit;
    }
    if (word) {                                                 /* bits that have no name here */
        int w = snprintf(buf + n, n < cap ? cap - n : 0, "%s0x%x", n ? " " : "", word);
        if (w > 0) n += (size_t)w;
    }
    return n;
}

size_t ext4_feature_text(const Ext4Vol *v, char *buf, size_t cap) {
    size_t n = 0;
    if (cap) buf[0] = 0;
    n = feat_text(buf, cap, n, F_COMPAT, sizeof F_COMPAT / sizeof *F_COMPAT, v->compat);
    n = feat_text(buf, cap, n, F_INCOMPAT, sizeof F_INCOMPAT / sizeof *F_INCOMPAT, v->incompat);
    n = feat_text(buf, cap, n, F_RO, sizeof F_RO / sizeof *F_RO, v->ro_compat);
    return n;
}

/* ext3 can do what ext2 can plus a journal; everything else (extents, 64bit, flex_bg, huge_file, ...) is ext4. The name is only a label: all three are read by this code. */
static const char *flavour_of(u32 compat, u32 incompat, u32 ro_compat) {
    const u32 ext3_incompat = E4_INCOMPAT_FILETYPE | E4_INCOMPAT_RECOVER | E4_INCOMPAT_META_BG;
    const u32 ext3_ro = 0x1u | 0x2u | 0x4u;                     /* sparse_super, large_file, btree_dir */
    if ((incompat & ~ext3_incompat) || (ro_compat & ~ext3_ro)) return "ext4";
    return (compat & E4_COMPAT_HAS_JOURNAL) ? "ext3" : "ext2";
}

const char *ext4_flavour(const Ext4Vol *v) { return flavour_of(v->compat, v->incompat, v->ro_compat); }

/* ---------------------------------------------------------------------------------------------- the device and the cache */

int e4_devread(Ext4Vol *v, u64 off, void *buf, size_t len) {
    if (!len) return 0;
    if (off > v->dev.size || len > v->dev.size - off) return -EIO;
    v->n_reads++;
    v->n_read_bytes += len;
    return v->dev.read(v->dev.ctx, off, buf, len);
}

/* The first block of the journal's replay at or after volume block blk (NULL: none). */
static const Ext4Ov *ov_from(const Ext4Vol *v, u64 blk) {
    u32 lo = 0, hi = v->nov;
    while (lo < hi) {
        u32 mid = lo + (hi - lo) / 2;
        if (v->ov[mid].blk < blk) lo = mid + 1;
        else hi = mid;
    }
    return lo < v->nov ? &v->ov[lo] : NULL;
}

/* len bytes of the volume from byte `within` of block blk on: from the device, except the blocks that the journal's replay holds newer copies of, which are read from the
 * journal (a copy whose first four bytes were the journal's magic number is stored with zeros there: they are put back). Nothing is ever written anywhere. */
int e4_vread(Ext4Vol *v, u64 blk, u32 within, u8 *out, size_t len) {
    while (len) {
        const Ext4Ov *o = v->nov ? ov_from(v, blk) : NULL;
        if (o && o->blk == blk) {
            size_t take = len < v->bsize - within ? len : v->bsize - within;
            u8 *tmp = E4_ALLOC(v->bsize);
            if (!tmp) return -ENOMEM;
            int rc = e4_devread(v, (o->jblk & ~E4_OV_ESCAPED) << v->bshift, tmp, v->bsize);
            if (!rc) {
                if (o->jblk & E4_OV_ESCAPED) { tmp[0] = 0xC0; tmp[1] = 0x3B; tmp[2] = 0x39; tmp[3] = 0x98; }
                memcpy(out, tmp + within, take);
            }
            E4_FREE(tmp);
            if (rc) return rc;
            blk++;
            within = 0;
            out += take;
            len -= take;
            continue;
        }
        size_t take = len;
        if (o && o->blk - blk <= (len >> v->bshift) + 1) {      /* stop before the next block the journal holds */
            u64 room = ((o->blk - blk) << v->bshift) - within;
            if (room < take) take = (size_t)room;
        }
        int rc = e4_devread(v, (blk << v->bshift) + within, out, take);
        if (rc) return rc;
        u64 end = (u64)within + take;
        blk += end >> v->bshift;
        within = (u32)(end & (v->bsize - 1));
        out += take;
        len -= take;
    }
    return 0;
}

/* A block of metadata. The pointer is valid until the next call of e4_bget(): every user copies what it needs (or finishes with it) before asking for another block.
 * Direct mapped: a block lives in slot (number mod slots), so a conflict costs a read and nothing else. */
int e4_bget(Ext4Vol *v, u64 blk, const u8 **out) {
    if (blk >= v->blocks) return -EIO;
#ifdef EXT4_HOST
    if (ext4_meta_hook) ext4_meta_hook(blk, v->bsize);
#endif
    Ext4Slot *s = &v->slots[blk & (v->nslots - 1)];
    if (s->buf && s->blk == blk) {
        v->n_hits++;
        *out = s->buf;
        return 0;
    }
    if (s->dirty) e4_slot_writeback(v, s);                     /* the writer's change goes to the device (or into the running transaction) before the slot holds another block */
    if (v->jnl) {                                               /* a block of the running transaction that left the cache comes back from it: that copy is the newest */
        u8 *t = e4j_take(v, blk);
        if (t) {
            E4_FREE(s->buf);
            s->buf = t;
            s->blk = blk;
            s->ok = 0;
            s->dirty = true;
            v->ndirty++;
            v->n_hits++;
            *out = s->buf;
            return 0;
        }
        const u8 *c = e4j_committed(v, blk);                    /* ... then a committed copy the log holds: its place on the disk is older (lazy checkpointing) */
        if (c) {
            if (!s->buf) {
                s->buf = E4_ALLOC(v->bsize);
                if (!s->buf) return -ENOMEM;
            }
            memcpy(s->buf, c, v->bsize);
            s->blk = blk;
            s->ok = 0;
            v->n_hits++;
            *out = s->buf;
            return 0;
        }
    }
    if (!s->buf) {
        s->buf = E4_ALLOC(v->bsize);
        if (!s->buf) return -ENOMEM;
    }
    s->blk = ~0ull;                                             /* nothing valid in the slot while it is being filled */
    int rc = e4_vread(v, blk, 0, s->buf, v->bsize);
    if (rc) return rc;
    s->blk = blk;
    s->ok = 0;
    v->n_misses++;
    *out = s->buf;
    return 0;
}

/* ---------------------------------------------------------------------------------------------- the volume */

/* The superblock's own checks. `sb` is the 1024 bytes at byte offset 1024. Returns the filesystem name and label for ext4_probe_super() too. */
int ext4_probe_super(const void *sbv, size_t len, char *fs, size_t fsn, char *label, size_t labeln) {
    const u8 *sb = sbv;
    if (len < 1024 || e4_le16(sb + 0x38) != 0xEF53) return 0;
    u32 rev = e4_le32(sb + 0x4C);
    u32 log_bs = e4_le32(sb + 0x18), bpg = e4_le32(sb + 0x20), ipg = e4_le32(sb + 0x28);
    if (rev > 1 || log_bs > E4_MAX_BLOCK_LOG || !e4_le32(sb + 0x04) || !bpg || !ipg) return 0;       /* two bytes of random data are 0xEF53 now and then */
    u32 compat = rev ? e4_le32(sb + 0x5C) : 0, incompat = rev ? e4_le32(sb + 0x60) : 0, ro = rev ? e4_le32(sb + 0x64) : 0;
    if (incompat & E4_INCOMPAT_JOURNAL_DEV) return 0;           /* an external journal is not a filesystem */
    if (fs && fsn) strlcpy(fs, flavour_of(compat, incompat, ro), fsn);
    if (label && labeln) {
        size_t n = 0;
        for (; n < 16 && sb[0x78 + n] && n + 1 < labeln; n++) label[n] = (sb[0x78 + n] >= 32 && sb[0x78 + n] < 127) ? (char)sb[0x78 + n] : '?';
        label[n] = 0;
    }
    return 1;
}

/* Does group g carry a copy of the superblock and the descriptors? Group 0 always; the others depend on sparse_super, sparse_super2 (two named groups) or all do. */
bool e4_has_super(const Ext4Vol *v, u32 g) {
    if (g == 0) return true;
    if (v->compat & E4_COMPAT_SPARSE_SUPER2) return g == v->backup_bgs[0] || g == v->backup_bgs[1];
    if (!(v->ro_compat & E4_RO_SPARSE_SUPER)) return true;
    if (g == 1) return true;
    if (!(g & 1)) return false;
    static const u32 bases[3] = { 3, 5, 7 };
    for (int i = 0; i < 3; i++) {
        u64 x = bases[i];
        while (x < g) x *= bases[i];
        if (x == g) return true;
    }
    return false;
}

static int open_checked(Ext4Vol **out, const Ext4Dev *dev, const u8 *sb, char *why, size_t whyn) {
    if (e4_le16(sb + 0x38) != 0xEF53) {
        WHY("not an ext2/3/4 volume: the magic 0xEF53 is not at byte 1080 (found 0x%04x)", e4_le16(sb + 0x38));
        return -EINVAL;
    }
    u32 rev = e4_le32(sb + 0x4C);
    if (rev > 1) { WHY("unknown superblock revision %u", rev); return -EINVAL; }
    u32 log_bs = e4_le32(sb + 0x18);
    if (log_bs > E4_MAX_BLOCK_LOG) { WHY("block size 1024 << %u is not supported (at most 64 KiB)", log_bs); return -EINVAL; }
    u32 bsize = 1024u << log_bs;
    u32 compat = 0, incompat = 0, ro = 0, inode_size = 128, first_ino = 11;
    if (rev == 1) {
        inode_size = e4_le16(sb + 0x58);
        first_ino = e4_le32(sb + 0x54);
        compat = e4_le32(sb + 0x5C);
        incompat = e4_le32(sb + 0x60);
        ro = e4_le32(sb + 0x64);
    }
    if (incompat & ~E4_INCOMPAT_SUPPORTED) {
        char names[160];
        names[0] = 0;
        size_t n = feat_text(names, sizeof names, 0, F_INCOMPAT, sizeof F_INCOMPAT / sizeof *F_INCOMPAT, incompat & ~E4_INCOMPAT_SUPPORTED);
        (void)n;
        WHY("the volume needs incompatible features this driver does not have: %s (a read-only mount can still not guess what they mean)", names);
        return -EINVAL;
    }
    bool is64 = (incompat & E4_INCOMPAT_64BIT) != 0, big = (ro & E4_RO_BIGALLOC) != 0;
    if (inode_size < 128 || inode_size > bsize || !is_pow2(inode_size)) { WHY("inode size %u is impossible with %u-byte blocks", inode_size, bsize); return -EINVAL; }
    if (first_ino < 11) { WHY("first non-reserved inode %u is below 11", first_ino); return -EINVAL; }

    u64 blocks = e4_le32(sb + 0x04) | (is64 ? (u64)e4_le32(sb + 0x150) << 32 : 0);
    u64 r_blocks = e4_le32(sb + 0x08) | (is64 ? (u64)e4_le32(sb + 0x154) << 32 : 0);
    u64 free_blocks = e4_le32(sb + 0x0C) | (is64 ? (u64)e4_le32(sb + 0x158) << 32 : 0);
    u32 ratio = 1;
    if (big) {
        u32 log_cl = e4_le32(sb + 0x1C);
        if (log_cl < log_bs || log_cl - log_bs > 15) { WHY("allocation cluster size 1024 << %u does not fit with %u-byte blocks", log_cl, bsize); return -EINVAL; }
        ratio = 1u << (log_cl - log_bs);
    }
    u32 bpg = e4_le32(sb + 0x20), cpg = e4_le32(sb + 0x24), ipg = e4_le32(sb + 0x28);
    if (big) {
        if (!cpg || cpg > 8 * bsize || (u64)cpg * ratio != bpg) { WHY("clusters per group %u and blocks per group %u disagree", cpg, bpg); return -EINVAL; }
    } else if (!bpg || bpg > 8 * bsize) {
        WHY("blocks per group %u is impossible with %u-byte blocks (one bitmap block holds at most %u)", bpg, bsize, 8 * bsize);
        return -EINVAL;
    }
    if (!ipg || ipg > 8 * bsize) { WHY("inodes per group %u is impossible with %u-byte blocks", ipg, bsize); return -EINVAL; }
    u32 fdb = e4_le32(sb + 0x14);
    if (fdb != ((bsize == 1024 && !big) ? 1u : 0u)) { WHY("first data block %u does not fit with %u-byte blocks", fdb, bsize); return -EINVAL; }
    if (blocks <= fdb) { WHY("the volume has no blocks"); return -EINVAL; }
    u64 ng = (blocks - fdb + bpg - 1) / bpg;
    if (ng > E4_MAX_GROUPS) { WHY("%llu block groups are more than this driver handles (%u)", (unsigned long long)ng, E4_MAX_GROUPS); return -EINVAL; }
    u32 inodes = e4_le32(sb + 0x00);
    if (inodes < first_ino || inodes > ng * ipg || inodes <= (ng - 1) * ipg) {
        WHY("%u inodes do not fit %llu groups of %u", inodes, (unsigned long long)ng, ipg);
        return -EINVAL;
    }
    u32 ds = 32;
    if (is64) {
        ds = e4_le16(sb + 0xFE);
        if (ds < 64 || ds > 1024 || !is_pow2(ds) || ds > bsize) { WHY("group descriptor size %u is not usable", ds); return -EINVAL; }
    }
    if (blocks > dev->size / bsize) {
        WHY("the superblock says %llu blocks of %u bytes, but the device holds only %llu bytes (a volume cut short, or a partition made too small)",
            (unsigned long long)blocks, bsize, (unsigned long long)dev->size);
        return -EINVAL;
    }

    Ext4Vol *v = E4_ZALLOC(sizeof *v);
    if (!v) return -ENOMEM;
    v->dev = *dev;
    v->bsize = bsize;
    v->bshift = 10 + log_bs;
    v->ratio = ratio;
    v->blocks = blocks;
    v->r_blocks = r_blocks;
    v->free_blocks_sb = free_blocks;
    v->inodes = inodes;
    v->first_ino = first_ino;
    v->ipg = ipg;
    v->bpg = bpg;
    v->ngroups = (u32)ng;
    v->first_data_block = fdb;
    v->inode_size = inode_size;
    v->itb = (u32)(((u64)ipg * inode_size + bsize - 1) / bsize);
    v->desc_size = ds;
    v->dpb = bsize / ds;
    v->first_meta_bg = (incompat & E4_INCOMPAT_META_BG) ? e4_le32(sb + 0x104) : 0;
    v->rev = rev;
    v->compat = compat;
    v->incompat = incompat;
    v->ro_compat = ro;
    v->state = e4_le16(sb + 0x3A);
    v->backup_bgs[0] = e4_le32(sb + 0x24C);
    v->backup_bgs[1] = e4_le32(sb + 0x250);
    v->overhead = e4_le32(sb + 0x248);
    v->last_orphan = e4_le32(sb + 0xE8);
    v->free_inodes_sb = e4_le32(sb + 0x10);
    if (rev == 1) {
        for (int i = 0; i < 4; i++) v->hash_seed[i] = e4_le32(sb + 0xEC + 4 * i);
        v->sb_flags = e4_le32(sb + 0x160);
        v->journal_ino = e4_le32(sb + 0xE0);
    }
    memcpy(v->uuid, sb + 0x68, 16);
    for (u32 i = 0; i < 16 && sb[0x78 + i]; i++) v->label[i] = (sb[0x78 + i] >= 32 && sb[0x78 + i] < 127) ? (char)sb[0x78 + i] : '?';

    u32 n = E4_CACHE_BYTES / bsize;
    if (n < 8) n = 8;
    while (n & (n - 1)) n &= n - 1;                             /* a power of two: the slot is the block number's low bits */
    v->nslots = n;
    v->slots = E4_ZALLOC((size_t)n * sizeof *v->slots);
    if (!v->slots) { E4_FREE(v); return -ENOMEM; }

    Ext4File *root;
    int rc = ext4_file_open(v, E4_ROOT_INO, &root);
    if (rc) {
        WHY("the root directory (inode 2) cannot be read (%d): the group descriptors or the inode table are damaged", rc);
        ext4_vol_close(v);
        return rc < 0 ? rc : -EIO;
    }
    bool ok = (root->mode & E4_S_IFMT) == E4_S_IFDIR && !root->encrypted;
    ext4_file_close(root);
    if (!ok) {
        WHY("inode 2 is not an ordinary directory");
        ext4_vol_close(v);
        return -EIO;
    }
    *out = v;
    return 0;
}

static void journal_replay(Ext4Vol *v);

int ext4_vol_open(Ext4Vol **out, const Ext4Dev *dev, u32 flags, char *why, size_t whyn) {
    *out = NULL;
    if (why && whyn) why[0] = 0;
    if (dev->size < 2048) { WHY("the device is smaller than a superblock"); return -EINVAL; }
    u8 *sb = E4_ALLOC(1024);                                    /* heap: the block layer never reads into a stack */
    if (!sb) return -ENOMEM;
    int rc = dev->read(dev->ctx, 1024, sb, 1024);
    if (rc) {
        WHY("cannot read the superblock (%d)", rc);
        E4_FREE(sb);
        return rc;
    }
    rc = open_checked(out, dev, sb, why, whyn);
    if (rc == 0) (*out)->sb = sb;                               /* kept: the writer changes and writes it back */
    else E4_FREE(sb);
    if (rc == 0 && ((*out)->ro_compat & 0x0400u)) {             /* metadata_csum: verified where the structures are read (F11; docs/EXT4.md, "Checksums") */
        Ext4Vol *v = *out;
        v->mcsum = true;
        v->vseed = (v->incompat & E4_INCOMPAT_CSUM_SEED) ? e4_le32(sb + 0x270) : e4_crc32c(~0u, v->uuid, 16);
        if (sb[0x175] != 1 || e4_crc32c(~0u, sb, 0x3FC) != e4_le32(sb + 0x3FC)) {
            v->sb_badsum = true;
            E4_LOG("the superblock fails its checksum (metadata_csum): the volume can be mounted read only; run e2fsck on it");
        }
    }
    if (rc == 0 && ((*out)->incompat & E4_INCOMPAT_RECOVER)) {
        Ext4Vol *v = *out;
        if (flags & E4_OPEN_NOREPLAY) snprintf(v->jr_why, sizeof v->jr_why, "the mount options say not to (noload, norecovery)");
        else if (!(v->compat & E4_COMPAT_HAS_JOURNAL)) snprintf(v->jr_why, sizeof v->jr_why, "the volume has no journal of its own");
        else journal_replay(v);
    }
    return rc;
}

void ext4_vol_close(Ext4Vol *v) {
    if (!v) return;
    for (u32 h = 0; h < E4_OHASH; h++) {                        /* inodes a caller forgot to close: their memory, nothing more (a writer has synced before) */
        while (v->ohash[h]) {
            Ext4File *f = v->ohash[h];
            v->ohash[h] = f->onext;
            E4_FREE(f->inl);
            E4_FREE(f->ra);
            E4_FREE(f->hidx);
            E4_FREE(f->dxl_hash);
            E4_FREE(f->dxl_lblk);
            E4_FREE(f->dxk_key);
            E4_FREE(f->dxk_off);
            E4_FREE(f);
        }
    }
    if (v->slots) for (u32 i = 0; i < v->nslots; i++) E4_FREE(v->slots[i].buf);
    E4_FREE(v->slots);
    e4j_close(v);
    E4_FREE(v->ov);
    E4_FREE(v->sb);
    E4_FREE(v->gstate);
    E4_FREE(v);
}

/* ---------------------------------------------------------------------------------------------- group descriptors and inodes */

/* Group g's descriptor: the fields a reader needs. Where it lives: after the superblock (the old layout), or, for the groups from first_meta_bg * dpb on with meta_bg, in
 * the first block of the first group of g's meta group (after that group's superblock copy, if it has one). */
int ext4_group_info(Ext4Vol *v, u32 g, u64 *itable, u32 *free_blocks, u32 *free_inodes) {
    if (g >= v->ngroups) return -EIO;
    u32 meta = g / v->dpb;
    u64 blk;
    if (!(v->incompat & E4_INCOMPAT_META_BG) || meta < v->first_meta_bg) {
        blk = (u64)v->first_data_block + 1 + meta;
    } else {
        u64 first = (u64)meta * v->dpb;                         /* <= g, so inside the volume */
        blk = (u64)v->first_data_block + first * v->bpg + (e4_has_super(v, (u32)first) ? 1 : 0);
    }
    const u8 *p;
    int rc = e4_bget(v, blk, &p);
    if (rc) return rc;
    const u8 *d = p + (u64)(g % v->dpb) * v->desc_size;         /* dpb * desc_size <= block size: inside the block */
    bool wide = v->desc_size >= 64;
    if (itable) *itable = e4_le32(d + 0x08) | (wide ? (u64)e4_le32(d + 0x28) << 32 : 0);
    if (free_blocks) *free_blocks = e4_le16(d + 0x0C) | (wide ? (u32)e4_le16(d + 0x2C) << 16 : 0);
    if (free_inodes) *free_inodes = e4_le16(d + 0x0E) | (wide ? (u32)e4_le16(d + 0x2E) << 16 : 0);
    return 0;
}

/* Where inode `ino` is: a pointer to its inode_size bytes, valid until the next e4_bget(). */
/* ---------------------------------------------------------------------------------------------- metadata_csum, verified (the review of 2026-12-08, F11) */

/* A check of metadata_csum is made once per filling of a cache slot (Linux keeps a buffer's "verified" mark the same way): has blk's cached copy passed check
 * `kind` for inode ino? A block that two inodes claim is checked for each. The writer keeps the checksums of what it changes right, so its changes keep the mark. */
bool e4_slot_ok(const Ext4Vol *v, u64 blk, u32 kind, u32 ino) {
    const Ext4Slot *s = &v->slots[blk & (v->nslots - 1)];
    return s->buf && s->blk == blk && s->okino == ino && (s->ok & kind);
}

void e4_slot_mark(Ext4Vol *v, u64 blk, u32 kind, u32 ino) {
    Ext4Slot *s = &v->slots[blk & (v->nslots - 1)];
    if (!s->buf || s->blk != blk) return;
    if (s->okino != ino) {
        s->ok = 0;
        s->okino = ino;
    }
    s->ok |= (u8)kind;
}

/* A structure that failed its checksum: it answers EIO (a hash-tree block: its tree is given up), it is counted (a writer then marks the volume at its next
 * call: ext4_write.c), and the first one is said. */
void e4_badsum(Ext4Vol *v, const char *what, u64 where) {
    if (v->n_badsum++ == 0)
        E4_LOG("%s %llu fails its checksum (metadata_csum)%s; run e2fsck on the volume", what, (unsigned long long)where,
               v->rw ? ": the volume is marked with errors (nothing more is written to it)" : "");
}

static u32 csum_seed_of(const Ext4Vol *v, u32 ino, u32 gen) {
    u8 b[4];
    e4_st32(b, ino);
    u32 c = e4_crc32c(v->vseed, b, 4);
    e4_st32(b, gen);
    return e4_crc32c(c, b, 4);
}

/* An inode: crc32c(seed of its number and generation, the inode with both checksum halves as zeros); the high half only when the extra part reaches it. */
bool e4_ino_csum_ok(Ext4Vol *v, u32 ino, const u8 *raw) {
    if (!v->mcsum) return true;
    static const u8 z[2];
    u32 isz = v->inode_size, extra = isz > 128 ? e4_le16(raw + 0x80) : 0;
    bool hi = isz > 128 && 128 + extra >= 0x84;
    u32 c = csum_seed_of(v, ino, e4_le32(raw + 0x64));
    c = e4_crc32c(c, raw, 0x7C);
    c = e4_crc32c(c, z, 2);
    if (isz <= 128) {
        c = e4_crc32c(c, raw + 0x7E, 2);
    } else {
        c = e4_crc32c(c, raw + 0x7E, 0x82 - 0x7E);
        c = e4_crc32c(c, hi ? z : raw + 0x82, 2);
        c = e4_crc32c(c, raw + 0x84, isz - 0x84);
    }
    u32 want = e4_le16(raw + 0x7C) | (hi ? (u32)e4_le16(raw + 0x82) << 16 : 0);
    if ((hi ? c : (c & 0xFFFF)) == want) return true;
    e4_badsum(v, "inode", ino);
    return false;
}

/* An extent tree node: its tail (after eh_max entries) holds crc32c(seed of the inode, the node up to the tail). */
bool e4_ext_csum_ok(Ext4Vol *v, u32 ino, u32 gen, const u8 *node) {
    if (!v->mcsum) return true;
    u32 off = 12 + 12 * (u32)e4_le16(node + 4);
    if (off + 4 > v->bsize) return true;                        /* (a damaged header: the walk's own checks refuse it) */
    if (e4_crc32c(csum_seed_of(v, ino, gen), node, off) == e4_le32(node + off)) return true;
    e4_badsum(v, "an extent block of inode", ino);
    return false;
}

/* A directory block with entries: when it ends in the 12-byte tail (inode 0, length 12, name length 0, type 0xDE), the tail's crc32c of the block before it.
 * A hash tree's index nodes carry a different tail (dx_csum_ok, below). */
bool e4_dirblk_csum_ok(Ext4Vol *v, u32 ino, u32 gen, const u8 *b) {
    if (!v->mcsum) return true;
    const u8 *t = b + v->bsize - 12;
    if (e4_le32(t) != 0 || e4_le16(t + 4) != 12 || t[6] != 0 || t[7] != 0xDE) return true;
    if (e4_crc32c(csum_seed_of(v, ino, gen), b, v->bsize - 12) == e4_le32(t + 8)) return true;
    e4_badsum(v, "a directory block of inode", ino);
    return false;
}

/* A group descriptor (metadata_csum): the low 16 bits of crc32c(seed, the group's number, the descriptor with its checksum as zeros). */
bool e4_gd_csum_ok(const Ext4Vol *v, u32 g, const u8 *d) {
    if (!v->mcsum) return true;
    static const u8 z[2];
    u8 b[4];
    e4_st32(b, g);
    u32 c = e4_crc32c(v->vseed, b, 4);
    c = e4_crc32c(c, d, 0x1E);
    c = e4_crc32c(c, z, 2);
    if (v->desc_size > 0x20) c = e4_crc32c(c, d + 0x20, v->desc_size - 0x20);
    return (c & 0xFFFF) == e4_le16(d + 0x1E);
}

/* An extended attribute block: crc32c(seed, its block number as 64 bits, the block with its checksum (0x10) as zeros). */
bool e4_xattr_csum_ok(Ext4Vol *v, u64 blk, const u8 *b) {
    if (!v->mcsum) return true;
    static const u8 z[4];
    u8 n8[8];
    e4_st32(n8, (u32)blk);
    e4_st32(n8 + 4, (u32)(blk >> 32));
    u32 c = e4_crc32c(e4_crc32c(v->vseed, n8, 8), b, 0x10);
    c = e4_crc32c(c, z, 4);
    c = e4_crc32c(c, b + 0x14, v->bsize - 0x14);
    if (c == e4_le32(b + 0x10)) return true;
    e4_badsum(v, "the attribute block", blk);
    return false;
}

/* The block of the inode table that holds inode `ino` (nothing read but its group's descriptor). */
int e4_inode_blk(Ext4Vol *v, u32 ino, u64 *blk) {
    if (ino == 0 || ino > v->inodes) return -EIO;
    u32 g = (ino - 1) / v->ipg, idx = (ino - 1) % v->ipg;
    u64 itable;
    int rc = ext4_group_info(v, g, &itable, NULL, NULL);
    if (rc) return rc;
    if (itable < v->first_data_block || itable > v->blocks || v->itb > v->blocks - itable) return -EIO;
    *blk = itable + (((u64)idx * v->inode_size) >> v->bshift);
    return 0;
}

int e4_inode_ptr(Ext4Vol *v, u32 ino, const u8 **raw) {
    if (ino == 0 || ino > v->inodes) return -EIO;
    u32 g = (ino - 1) / v->ipg, idx = (ino - 1) % v->ipg;
    u64 itable;
    int rc = ext4_group_info(v, g, &itable, NULL, NULL);
    if (rc) return rc;
    if (itable < v->first_data_block || itable > v->blocks || v->itb > v->blocks - itable) return -EIO;     /* the table must lie inside the volume */
    u64 byte = (u64)idx * v->inode_size;
    const u8 *p;
    rc = e4_bget(v, itable + (byte >> v->bshift), &p);
    if (rc) return rc;
    *raw = p + (byte & (v->bsize - 1));                         /* an inode never straddles a block: its size divides the block size */
    return 0;
}

u32 e4_dt_of_mode(u32 mode) {
    switch (mode & E4_S_IFMT) {
    case E4_S_IFREG: return E4_DT_REG;
    case E4_S_IFDIR: return E4_DT_DIR;
    case E4_S_IFLNK: return E4_DT_LNK;
    case E4_S_IFCHR: return E4_DT_CHR;
    case E4_S_IFBLK: return E4_DT_BLK;
    case E4_S_IFIFO: return E4_DT_FIFO;
    case E4_S_IFSOCK: return E4_DT_SOCK;
    default: return E4_DT_UNKNOWN;
    }
}

/* The in-inode extended attribute system.data (name index 7): the part of an inline file that does not fit in i_block. `raw` is the whole inode. 1 = found (*val points
 * into the inode), 0 = there is none, -EIO = the attribute area contradicts itself. The area starts at 128 + extra_isize with the magic 0xEA020000; entries follow (name length u8,
 * name index u8, value offset u16 counted from the first entry, value inode u32, value size u32, hash u32, name), each padded to 4 bytes, ended by a u32 zero. */
static int find_inline_ea(const u8 *raw, u32 isz, u32 extra, const u8 **val, u32 *len) {
    *val = NULL;
    *len = 0;
    u32 start = 128 + extra;
    if (start + 4 > isz || e4_le32(raw + start) != E4_XATTR_MAGIC) return 0;
    const u8 *base = raw + start + 4;
    u32 room = isz - start - 4;
    u32 o = 0;
    while (o + 16 <= room) {
        const u8 *e = base + o;
        if (e4_le32(e) == 0) break;
        u32 nlen = e[0], idx = e[1], voff = e4_le16(e + 2), vinum = e4_le32(e + 4), vsize = e4_le32(e + 8);
        u32 elen = (16 + nlen + 3) & ~3u;
        if (o + elen > room) return -EIO;
        if (idx == 7 && nlen == 4 && !memcmp(e + 16, "data", 4)) {
            if (vinum != 0 || (u64)voff + vsize > room) return -EIO;
            *val = base + voff;
            *len = vsize;
            return 1;
        }
        o += elen;
    }
    return 0;
}

/* A time: seconds as a signed 32-bit number plus the low two bits of the extra field as bits 32 and 33; the other 30 bits of the extra field are nanoseconds. */
static void decode_time(const u8 *raw, u32 off, u32 extra_isize, u32 extra_off, s64 *sec, u32 *ns) {
    s64 s = (s32)e4_le32(raw + off);
    u32 ns_v = 0;
    if (extra_isize + 128 >= extra_off + 4) {
        u32 x = e4_le32(raw + extra_off);
        s += (s64)(x & 3) << 32;
        ns_v = x >> 2;
        if (ns_v > 999999999u) ns_v = 0;
    }
    *sec = s;
    *ns = ns_v;
}

int e4_decode_inode(Ext4Vol *v, u32 ino, const u8 *raw, Ext4File *f) {
    u32 isz = v->inode_size;
    u32 mode = e4_le16(raw + 0x00);
    switch (mode & E4_S_IFMT) {
    case E4_S_IFREG: case E4_S_IFDIR: case E4_S_IFLNK: case E4_S_IFCHR: case E4_S_IFBLK: case E4_S_IFIFO: case E4_S_IFSOCK: break;
    default: return -EIO;                                       /* an unused inode (mode 0) or garbage */
    }
    u32 flags = e4_le32(raw + 0x20);
    u32 extra = 0;
    if (isz > 128) {
        extra = e4_le16(raw + 0x80);
        if ((extra & 3) || 128 + extra > isz) return -EIO;
    }
    f->v = v;
    f->ino = ino;
    f->mode = mode;
    f->flags = flags;
    f->uid = e4_le16(raw + 0x02) | (u32)e4_le16(raw + 0x78) << 16;
    f->gid = e4_le16(raw + 0x18) | (u32)e4_le16(raw + 0x7A) << 16;
    f->nlink = e4_le16(raw + 0x1A);
    u64 size = e4_le32(raw + 0x04);
    if ((mode & E4_S_IFMT) == E4_S_IFREG || ((mode & E4_S_IFMT) == E4_S_IFDIR && (v->incompat & E4_INCOMPAT_LARGEDIR))) size |= (u64)e4_le32(raw + 0x6C) << 32;
    if (size > E4_MAX_SIZE) return -EIO;
    f->size = size;
    decode_time(raw, 0x08, extra, 0x8C, &f->atime, &f->atime_ns);
    decode_time(raw, 0x0C, extra, 0x84, &f->ctime, &f->ctime_ns);
    decode_time(raw, 0x10, extra, 0x88, &f->mtime, &f->mtime_ns);
    f->crtime = 0;
    f->crtime_ns = 0;
    if (extra + 128 >= 0x90 + 4) decode_time(raw, 0x90, extra, 0x94, &f->crtime, &f->crtime_ns);
    u64 blocks = e4_le32(raw + 0x1C) | (u64)e4_le16(raw + 0x74) << 32;
    if ((v->ro_compat & E4_RO_HUGE_FILE) && (flags & E4_FL_HUGE_FILE)) blocks *= v->bsize / 512;      /* this inode counts in file system blocks */
    f->blocks512 = blocks;
    f->xattr_blk = e4_le32(raw + 0x68) | (u64)e4_le16(raw + 0x76) << 32;
    f->extra_isize = extra;
    f->generation = e4_le32(raw + 0x64);
    memcpy(f->iblock, raw + 0x28, 60);
    f->encrypted = (flags & E4_FL_ENCRYPT) != 0;
    f->extents = (flags & E4_FL_EXTENTS) != 0;
    f->inline_data = (flags & E4_FL_INLINE_DATA) != 0;
    if ((f->extents && !(v->incompat & E4_INCOMPAT_EXTENTS)) || (f->inline_data && !(v->incompat & E4_INCOMPAT_INLINE_DATA)) || (f->extents && f->inline_data)) return -EIO;

    switch (mode & E4_S_IFMT) {
    case E4_S_IFCHR: case E4_S_IFBLK: {                         /* the device number: the old 16-bit encoding in i_block[0], else the new one in i_block[1] */
        u32 d0 = e4_le32(f->iblock), d1 = e4_le32(f->iblock + 4), major, minor;
        if (d0) { major = (d0 >> 8) & 0xff; minor = d0 & 0xff; }
        else { major = (d1 & 0xfff00) >> 8; minor = (d1 & 0xff) | ((d1 >> 12) & 0xfff00); }
        f->rdev = ((u64)(major & 0xfff) << 8) | (minor & 0xff) | ((u64)(major & ~0xfffu) << 32) | ((u64)(minor & ~0xffu) << 12);
        break;
    }
    case E4_S_IFLNK: {
        u64 acl = e4_le32(raw + 0x68) | (u64)e4_le16(raw + 0x76) << 32;
        u64 ea_sectors = acl ? (u64)v->bsize * v->ratio / 512 : 0;
        f->fast_link = !f->inline_data && !f->extents && f->blocks512 == ea_sectors;
        if (f->fast_link && size >= 60) return -EIO;
        break;
    }
    default: break;
    }
    if (f->inline_data) {
        const u8 *val;
        u32 len;
        int rc = find_inline_ea(raw, isz, extra, &val, &len);
        if (rc < 0) return rc;
        if (rc == 1 && len) {
            f->inl = E4_ALLOC(len);
            if (!f->inl) return -ENOMEM;
            memcpy(f->inl, val, len);
            f->inl_len = len;
        }
        if ((mode & E4_S_IFMT) == E4_S_IFREG || (mode & E4_S_IFMT) == E4_S_IFLNK) {
            if (size > 60 + (u64)f->inl_len) return -EIO;       /* more bytes than the inode holds */
        } else if ((mode & E4_S_IFMT) != E4_S_IFDIR) {
            return -EIO;                                        /* no other type keeps inline data */
        }
    }
    if ((mode & E4_S_IFMT) == E4_S_IFDIR && !f->inline_data && (size >> v->bshift) > v->blocks) return -EIO;   /* a directory cannot have more blocks than the volume */
    if (!f->extents && !f->inline_data && !f->fast_link && ((mode & E4_S_IFMT) == E4_S_IFREG || (mode & E4_S_IFMT) == E4_S_IFDIR || (mode & E4_S_IFMT) == E4_S_IFLNK)) {
        u64 p = v->bsize / 4, maxb = 12 + p + p * p + p * p * p;                  /* what a block map can address */
        if (((size + v->bsize - 1) >> v->bshift) > maxb) return -EIO;
    }
    return 0;
}

/* One Ext4File per inode (ext4_priv.h): an inode that is open already is handed out again with one more reference. */
int ext4_file_open(Ext4Vol *v, u32 ino, Ext4File **out) {
    *out = NULL;
    if (ino < v->first_ino && ino != E4_ROOT_INO) return -EIO;  /* the journal, the resize inode and the other reserved inodes are not reached by a name */
    for (Ext4File *o = v->ohash[ino % E4_OHASH]; o; o = o->onext) {
        if (o->ino != ino) continue;
        __atomic_add_fetch(&o->refs, 1, __ATOMIC_ACQ_REL);
        *out = o;
        return 0;
    }
    const u8 *raw;
    int rc = e4_inode_ptr(v, ino, &raw);
    if (rc) return rc;
    if (!e4_ino_csum_ok(v, ino, raw)) return -EIO;             /* (metadata_csum: F11) */
    Ext4File *f = E4_ZALLOC(sizeof *f);
    if (!f) return -ENOMEM;
    rc = e4_decode_inode(v, ino, raw, f);
    if (rc) {
        E4_FREE(f->inl);
        E4_FREE(f);
        return rc;
    }
    f->refs = 1;
    f->onext = v->ohash[ino % E4_OHASH];
    v->ohash[ino % E4_OHASH] = f;
    *out = f;
    return 0;
}

void ext4_file_close(Ext4File *f) {
    if (!f) return;
    if (__atomic_sub_fetch(&f->refs, 1, __ATOMIC_ACQ_REL) > 0) return;
    Ext4Vol *v = f->v;
    if (v->rw) {
        if (f->doomed) e4_inode_release(f);                     /* the last user of an inode whose last name the writer removed: its blocks and the inode are freed */
        else if (f->idirty) ext4_inode_flush(f);
    }
    for (Ext4File **pp = &v->ohash[f->ino % E4_OHASH]; *pp; pp = &(*pp)->onext)
        if (*pp == f) { *pp = f->onext; break; }
    E4_FREE(f->inl);
    E4_FREE(f->ra);
    E4_FREE(f->hidx);
    E4_FREE(f->dxl_hash);
    E4_FREE(f->dxl_lblk);
    E4_FREE(f->dxk_key);
    E4_FREE(f->dxk_off);
    E4_FREE(f);
}

/* The type of an inode without keeping it (directory entries of volumes without the filetype feature). */
static u32 inode_dt(Ext4Vol *v, u32 ino) {
    if (ino < v->first_ino && ino != E4_ROOT_INO) return E4_DT_UNKNOWN;
    const u8 *raw;
    if (e4_inode_ptr(v, ino, &raw)) return E4_DT_UNKNOWN;
    return e4_dt_of_mode(e4_le16(raw));
}

/* ---------------------------------------------------------------------------------------------- mapping logical blocks */

bool e4_blk_ok(const Ext4Vol *v, u64 b) { return b >= v->first_data_block && b < v->blocks; }

#define E4_RUN_CAP (1ull << 40)                                 /* a run of holes without an end is cut here (a 64 KiB block times this still fits in 64 bits) */

/* The extent tree. The root is in i_block (60 bytes: a 12-byte header and room for four entries), the other nodes are whole blocks of the volume. Every node has the
 * header magic 0xF30A, entries (u16) at most max (u16), and a depth (u16) that is one less than its parent's: so the walk ends after at most E4_MAX_DEPTH + 1 nodes.
 * Index entries: first logical block (u32), child (u32 low, u16 high); leaf entries: first logical block (u32), length (u16), start (u16 high, u32 low). */
static int map_extents(Ext4File *f, u64 lblk, Ext4Map *m) {
    Ext4Vol *v = f->v;
    const u8 *node = f->iblock;
    u32 nsize = 60;
    int depth = 0;
    u64 limit = ~0ull;                                          /* where the logical blocks of the next subtree begin (nothing: no limit) */
    for (int level = 0;; level++) {
        if (e4_le16(node) != E4_EXT_MAGIC) return -EIO;
        u32 ent = e4_le16(node + 2), max = e4_le16(node + 4), dep = e4_le16(node + 6);
        if (level == 0) {
            if (dep > E4_MAX_DEPTH) return -EIO;
            depth = (int)dep;
        } else if ((int)dep != depth - level) {
            return -EIO;
        }
        if (max > (nsize - 12) / 12 || ent > max) return -EIO;
        const u8 *es = node + 12;
        /* the last entry whose first logical block is <= lblk (binary search; on unsorted data it still ends, and the checks below catch the nonsense) */
        s64 lo = 0, hi = (s64)ent - 1, found = -1;
        while (lo <= hi) {
            s64 mid = (lo + hi) / 2;
            if (e4_le32(es + mid * 12) <= lblk) { found = mid; lo = mid + 1; } else hi = mid - 1;
        }
        if (dep == 0) {                                         /* a leaf */
            if (found >= 0) {
                const u8 *e = es + found * 12;
                u64 first = e4_le32(e);
                u32 len = e4_le16(e + 4);
                bool unwritten = len > 32768;
                u64 n = unwritten ? len - 32768 : len;
                if (n == 0) return -EIO;
                u64 start = e4_le32(e + 8) | (u64)e4_le16(e + 6) << 32;
                if (start >= v->blocks || n > v->blocks - start) return -EIO;         /* the blocks must lie inside the volume */
                if (lblk < first + n) {
                    m->kind = unwritten ? E4_MAP_UNWRITTEN : E4_MAP_MAPPED;
                    m->pblk = start + (lblk - first);
                    m->run = first + n - lblk;
                    return 0;
                }
            }
            u64 end = limit;                                    /* a hole, up to the next extent (or the end of what this leaf covers) */
            if (found + 1 < (s64)ent) { u64 nx = e4_le32(es + (found + 1) * 12); if (nx < end) end = nx; }
            if (end <= lblk) return -EIO;                       /* the entries are not in order */
            m->kind = E4_MAP_HOLE;
            m->pblk = 0;
            m->run = end == ~0ull || end - lblk > E4_RUN_CAP ? E4_RUN_CAP : end - lblk;
            return 0;
        }
        if (ent == 0) return -EIO;                              /* an index node with nothing in it */
        if (found < 0) {                                        /* before the first subtree: a hole up to it */
            u64 end = e4_le32(es);
            if (limit < end) end = limit;
            if (end <= lblk) return -EIO;
            m->kind = E4_MAP_HOLE;
            m->pblk = 0;
            m->run = end - lblk > E4_RUN_CAP ? E4_RUN_CAP : end - lblk;
            return 0;
        }
        if (found + 1 < (s64)ent) { u64 nx = e4_le32(es + (found + 1) * 12); if (nx < limit) limit = nx; }
        const u8 *e = es + found * 12;
        u64 child = e4_le32(e + 4) | (u64)e4_le16(e + 8) << 32;
        int rc = e4_bget(v, child, &node);
        if (rc) return rc;
        if (!e4_slot_ok(v, child, E4_OK_EXT, f->ino)) {                     /* (metadata_csum: F11) */
            if (!e4_ext_csum_ok(v, f->ino, f->generation, node)) return -EIO;
            e4_slot_mark(v, child, E4_OK_EXT, f->ino);
        }
        nsize = v->bsize;
    }
}

/* The ext2/ext3 block map: i_block[0..11] are the first twelve blocks, [12] is a block of block numbers (single indirect), [13] points to blocks of those (double), [14] to
 * those (triple). Zero is a hole. A run extends over neighbours that continue it, inside one pointer block. */
static int map_walk_ind(Ext4File *f, u64 root, int levels, u64 idx, Ext4Map *m) {
    Ext4Vol *v = f->v;
    u64 p = v->bsize / 4;
    u64 cov = 1;                                                /* data blocks under one pointer of the top level */
    for (int i = 1; i < levels; i++) cov *= p;
    u64 cur = root;
    for (int lv = levels; lv >= 1; lv--) {
        if (cur == 0) {                                         /* the whole subtree is missing: a hole to its end */
            m->kind = E4_MAP_HOLE;
            m->pblk = 0;
            m->run = cov * p - idx;
            return 0;
        }
        if (!e4_blk_ok(v, cur)) return -EIO;
        const u8 *arr;
        int rc = e4_bget(v, cur, &arr);
        if (rc) return rc;
        u64 i = idx / cov, rem = idx % cov;
        u64 b = e4_le32(arr + 4 * i);
        if (lv == 1) {                                          /* the pointers are the data blocks */
            u64 run = 1;
            if (b == 0) {
                while (i + run < p && e4_le32(arr + 4 * (i + run)) == 0) run++;
                m->kind = E4_MAP_HOLE;
                m->pblk = 0;
            } else {
                if (!e4_blk_ok(v, b)) return -EIO;
                while (i + run < p && e4_le32(arr + 4 * (i + run)) == b + run && e4_blk_ok(v, b + run)) run++;
                m->kind = E4_MAP_MAPPED;
                m->pblk = b;
            }
            m->run = run;
            return 0;
        }
        idx = rem;
        cur = b;
        cov /= p;
        if (cur == 0) {                                         /* the child is missing: a hole to the end of its range */
            m->kind = E4_MAP_HOLE;
            m->pblk = 0;
            m->run = cov * p - idx;
            return 0;
        }
    }
    return -EIO;                                                /* not reached */
}

static int map_blockmap(Ext4File *f, u64 lblk, Ext4Map *m) {
    Ext4Vol *v = f->v;
    u64 p = v->bsize / 4;
    if (lblk < 12) {
        u64 b = e4_le32(f->iblock + 4 * lblk), run = 1;
        if (b == 0) {
            while (lblk + run < 12 && e4_le32(f->iblock + 4 * (lblk + run)) == 0) run++;
            m->kind = E4_MAP_HOLE;
            m->pblk = 0;
        } else {
            if (!e4_blk_ok(v, b)) return -EIO;
            while (lblk + run < 12 && e4_le32(f->iblock + 4 * (lblk + run)) == b + run && e4_blk_ok(v, b + run)) run++;
            m->kind = E4_MAP_MAPPED;
            m->pblk = b;
        }
        m->run = run;
        return 0;
    }
    lblk -= 12;
    if (lblk < p) return map_walk_ind(f, e4_le32(f->iblock + 48), 1, lblk, m);
    lblk -= p;
    if (lblk < p * p) return map_walk_ind(f, e4_le32(f->iblock + 52), 2, lblk, m);
    lblk -= p * p;
    if (lblk < p * p * p) return map_walk_ind(f, e4_le32(f->iblock + 56), 3, lblk, m);
    return -EIO;                                                /* beyond what a block map can address */
}

int ext4_map_block(Ext4File *f, u64 lblk, Ext4Map *m) {
    if (f->mc_ok && lblk >= f->mc_l && lblk - f->mc_l < f->mc.run) {
        u64 d = lblk - f->mc_l;
        m->kind = f->mc.kind;
        m->pblk = f->mc.kind == E4_MAP_MAPPED ? f->mc.pblk + d : 0;
        m->run = f->mc.run - d;
        return 0;
    }
    int rc = f->extents ? map_extents(f, lblk, m) : map_blockmap(f, lblk, m);
    if (rc == 0) {
        f->mc_ok = true;
        f->mc_l = lblk;
        f->mc = *m;
    }
    return rc;
}

/* ---------------------------------------------------------------------------------------------- reading */

/* Reads [off, off + n) of a file with blocks: n has been clamped to the file's size by the caller. Holes and unwritten extents read as zeros. */
static ssize_t read_range(Ext4File *f, u64 off, u8 *out, size_t n) {
    Ext4Vol *v = f->v;
    size_t done = 0;
    while (done < n) {
        u64 pos = off + done;
        u64 lblk = pos >> v->bshift;
        u32 within = (u32)(pos & (v->bsize - 1));
        Ext4Map m;
        int rc = ext4_map_block(f, lblk, &m);
        if (rc) return done ? (ssize_t)done : rc;
        u64 avail = m.run * v->bsize - within;                  /* run <= 2^40 and bsize <= 2^16: no overflow */
        size_t take = (n - done) < avail ? n - done : (size_t)avail;
        if (m.kind != E4_MAP_MAPPED) {
            memset(out + done, 0, take);
        } else {
            rc = e4_vread(v, m.pblk, within, out + done, take);
            if (rc) return done ? (ssize_t)done : rc;
        }
        done += take;
    }
    return (ssize_t)done;
}

/* Small reads (a program that reads a page at a time, a loader reading headers) go through a window of E4_RA_BYTES that is read in one piece. */
static ssize_t read_windowed(Ext4File *f, u64 off, u8 *buf, size_t n) {
    size_t done = 0;
    while (done < n) {
        u64 pos = off + done;
        if (!(f->ra_len && pos >= f->ra_off && pos < f->ra_off + f->ra_len)) {
            u64 ws = pos & ~(u64)(E4_RA_BYTES - 1);
            u64 we = ws + E4_RA_BYTES;
            if (we > f->size) we = f->size;
            if (!f->ra) {
                f->ra = E4_ALLOC(E4_RA_BYTES);
                if (!f->ra) return done ? (ssize_t)done : read_range(f, pos, buf + done, n - done);
            }
            f->ra_len = 0;
            ssize_t r = read_range(f, ws, f->ra, (size_t)(we - ws));
            if (r != (ssize_t)(we - ws)) return done ? (ssize_t)done : (r < 0 ? r : -EIO);
            f->ra_off = ws;
            f->ra_len = (u32)(we - ws);
        }
        u64 in = pos - f->ra_off;
        size_t take = (n - done) < f->ra_len - in ? n - done : (size_t)(f->ra_len - in);
        memcpy(buf + done, f->ra + in, take);
        done += take;
    }
    return (ssize_t)done;
}

/* Bytes of a file whose data is in the inode: i_block, then the value of system.data. */
static ssize_t read_inline(Ext4File *f, u64 off, u8 *out, size_t n) {
    size_t done = 0;
    while (done < n) {
        u64 pos = off + done;
        size_t take;
        if (pos < 60) {
            take = (n - done) < 60 - pos ? n - done : (size_t)(60 - pos);
            memcpy(out + done, f->iblock + pos, take);
        } else {
            u64 q = pos - 60;
            if (q >= f->inl_len) break;
            take = (n - done) < f->inl_len - q ? n - done : (size_t)(f->inl_len - q);
            memcpy(out + done, f->inl + q, take);
        }
        done += take;
    }
    return (ssize_t)done;
}

ssize_t ext4_read(Ext4File *f, u64 off, void *buf, size_t n) {
    u32 type = f->mode & E4_S_IFMT;
    if (type == E4_S_IFDIR) return -EISDIR;
    if (type != E4_S_IFREG && type != E4_S_IFLNK) return -EINVAL;
    if (f->encrypted) return -ENOKEY;
    if (off >= f->size || !n) return 0;
    if (n > f->size - off) n = (size_t)(f->size - off);
    if (f->inline_data) return read_inline(f, off, buf, n);
    if (f->fast_link) {
        size_t take = (n < 60 - off) ? n : (size_t)(60 - off);
        memcpy(buf, f->iblock + off, take);
        return (ssize_t)take;
    }
    if (n < E4_RA_BYTES / 2) return read_windowed(f, off, buf, n);
    return read_range(f, off, buf, n);
}

/* ---------------------------------------------------------------------------------------------- directories */

/* A directory's bytes are read in "areas": its blocks one by one, or, for an inline directory, the 56 bytes of entries after the parent's inode number in i_block and then the
 * value of system.data. A position in the directory (the cookie of readdir) is a byte offset: for blocks the offset in the file, for inline directories the offset in
 * the two areas one after the other. */
/* The area that holds position `pos`. 0 = found, 1 = past the end, <0 = error. A hole in a directory is damage. */
int e4_dir_area_at(Ext4File *d, u64 pos, DirArea *a) {
    Ext4Vol *v = d->v;
    if (d->inline_data) {
        a->pblk = 0;
        if (pos < E4_INLINE_AREA) { a->p = d->iblock + 4; a->len = E4_INLINE_AREA; a->base = 0; return 0; }
        if (pos - E4_INLINE_AREA < d->inl_len) { a->p = d->inl; a->len = d->inl_len; a->base = E4_INLINE_AREA; return 0; }
        return 1;
    }
    u64 blk = pos >> v->bshift;
    if (blk >= ((d->size + v->bsize - 1) >> v->bshift)) return 1;
    Ext4Map m;
    int rc = ext4_map_block(d, blk, &m);
    if (rc) return rc;
    if (m.kind != E4_MAP_MAPPED) return -EIO;
    const u8 *p;
    rc = e4_bget(v, m.pblk, &p);
    if (rc) return rc;
    if (!e4_slot_ok(v, m.pblk, E4_OK_DIR, d->ino)) {                       /* (metadata_csum: F11) */
        if (!e4_dirblk_csum_ok(v, d->ino, d->generation, p)) return -EIO;
        e4_slot_mark(v, m.pblk, E4_OK_DIR, d->ino);
    }
    a->p = p;
    a->len = v->bsize;
    a->base = blk << v->bshift;
    a->pblk = m.pblk;
    return 0;
}

/* The entry at offset o of an area of `len` bytes: inode (u32), record length (u16), name length (u8), type (u8), name. For a block size of 64 KiB the record length has only
 * 16 bits: 0 and 65535 mean the whole block, otherwise bits 16 and 17 sit in its low two bits. Returns the record length or -EIO. An entry with inode 0 is an unused slot (the
 * checksum tail and the index nodes of a hashed directory look like that): only its length is checked. */
int e4_dirent_at(const Ext4Vol *v, bool wide_rec, const u8 *a, u32 len, u32 o, u32 *ino, u32 *nlen, u32 *ftype) {
    if (len - o < 8) return -EIO;
    u32 rl = e4_le16(a + o + 4);
    if (wide_rec) rl = (rl == 0 || rl == 65535) ? 65536u : ((rl & 65532u) | ((rl & 3u) << 16));
    if (rl < 8 || (rl & 3) || rl > len - o) return -EIO;
    u32 in = e4_le32(a + o), nl = a[o + 6];
    if (in) {
        if (!nl || 8 + nl > rl || in > v->inodes) return -EIO;
    }
    *ino = in;
    *nlen = nl;
    *ftype = a[o + 7];
    return (int)rl;
}

u32 e4_ftype_to_dt(u32 ft) {
    switch (ft) {
    case 1: return E4_DT_REG;
    case 2: return E4_DT_DIR;
    case 3: return E4_DT_CHR;
    case 4: return E4_DT_BLK;
    case 5: return E4_DT_FIFO;
    case 6: return E4_DT_SOCK;
    case 7: return E4_DT_LNK;
    default: return E4_DT_UNKNOWN;
    }
}

static int dx_next(Ext4File *d, u64 *cookie, Ext4DirEnt *out);

int ext4_dir_next(Ext4File *d, u64 *cookie, Ext4DirEnt *out) {
    Ext4Vol *v = d->v;
    if ((d->mode & E4_S_IFMT) != E4_S_IFDIR) return -ENOTDIR;
    if (d->encrypted) return -ENOKEY;
    if (!d->inline_data && (d->flags & E4_FL_INDEX) && (v->compat & E4_COMPAT_DIR_INDEX) && !d->dx_bad) {
        int rc = dx_next(d, cookie, out);                       /* a hashed directory: in hash order (see dx_next) */
        if (rc != 2) return rc;
    }
    bool wide_rec = !d->inline_data && v->bsize == 65536;
    u64 pos = *cookie;
    for (;;) {
        DirArea a;
        int rc = e4_dir_area_at(d, pos, &a);
        if (rc == 1) return 0;
        if (rc < 0) return rc;
        u32 o = (u32)(pos - a.base);
        if (o && !(d->dir_cookie_ok && pos == d->dir_cookie)) {  /* a position nobody returned (a seek): find the first entry at or after it by walking from the start of its area */
            u32 s = 0, ino, nl, ft;
            while (s < o) {
                int rl = e4_dirent_at(v, wide_rec, a.p, a.len, s, &ino, &nl, &ft);
                if (rl < 0) return rl;
                s += (u32)rl;
            }
            o = s;
        }
        while (o < a.len) {
            u32 ino, nl, ft;
            int rl = e4_dirent_at(v, wide_rec, a.p, a.len, o, &ino, &nl, &ft);
            if (rl < 0) return rl;
            u32 next = o + (u32)rl;
            if (ino) {
                const u8 *nm = a.p + o + 8;
                bool dots = (nl == 1 && nm[0] == '.') || (nl == 2 && nm[0] == '.' && nm[1] == '.');
                bool bad = false;
                for (u32 i = 0; i < nl && !bad; i++) bad = nm[i] == '/' || nm[i] == 0;
                if (bad) v->skipped_names++;
                if (!dots && !bad) {
                    out->ino = ino;
                    out->namelen = nl;
                    memcpy(out->name, nm, nl);
                    out->name[nl] = 0;
                    *cookie = a.base + next;
                    d->dir_cookie = *cookie;
                    d->dir_cookie_ok = true;
                    out->type = (v->incompat & E4_INCOMPAT_FILETYPE) ? e4_ftype_to_dt(ft) : E4_DT_UNKNOWN;
                    if (out->type == E4_DT_UNKNOWN) out->type = inode_dt(v, ino);       /* this may replace the block `a` points into: nothing of it is used after */
                    return 1;
                }
            }
            o = next;
        }
        pos = a.base + a.len;
    }
}

static u32 name_hash(const u8 *s, size_t n) {                   /* FNV-1a: the index is ours, not the hash tree of the volume */
    u32 h = 2166136261u;
    for (size_t i = 0; i < n; i++) h = (h ^ s[i]) * 16777619u;
    return h;
}

/* A name index for a big directory: one pass counts the entries, a second puts each entry's position in an open-addressing table of at least twice as many slots. The
 * hash tree that ext4 keeps in such a directory is ignored (docs/EXT4.md), so without this every lookup would scan the directory: `ls -l` of 20000 files would read the
 * blocks 20000 times. The index only speeds up what the linear scan would find; a directory that cannot be indexed (damaged, too many entries) keeps being scanned. */
static void build_index(Ext4File *d) {
    Ext4Vol *v = d->v;
    d->hdone = true;
    if (d->inline_data || d->size < E4_INDEX_MIN || d->size >= (1ull << 32)) return;
    bool wide_rec = v->bsize == 65536;
    u64 nb = (d->size + v->bsize - 1) >> v->bshift;
    u32 count = 0, slots = 0;
    u32 *t = NULL;
    for (int pass = 0; pass < 2; pass++) {
        for (u64 b = 0; b < nb; b++) {
            DirArea a;
            if (e4_dir_area_at(d, b << v->bshift, &a) != 0) goto fail;
            for (u32 o = 0; o < a.len;) {
                u32 ino, nl, ft;
                int rl = e4_dirent_at(v, wide_rec, a.p, a.len, o, &ino, &nl, &ft);
                if (rl < 0) goto fail;
                if (ino) {
                    if (pass == 0) {
                        if (++count > E4_INDEX_MAX_ENTRIES) goto fail;
                    } else {
                        u32 slot = name_hash(a.p + o + 8, nl) & (slots - 1);
                        while (t[slot]) slot = (slot + 1) & (slots - 1);
                        t[slot] = (u32)(a.base + o) + 1;
                    }
                }
                o += (u32)rl;
            }
        }
        if (pass == 0) {
            slots = 64;
            while (slots < count * 2) slots <<= 1;
            t = E4_ZALLOC((size_t)slots * sizeof *t);
            if (!t) return;
        }
    }
    d->hidx = t;
    d->hmask = slots - 1;
    return;
fail:
    E4_FREE(t);
}

static int index_lookup(Ext4File *d, const char *name, size_t nl, u32 *ino_out) {
    Ext4Vol *v = d->v;
    bool wide_rec = v->bsize == 65536;
    u32 slot = name_hash((const u8 *)name, nl) & d->hmask;
    for (u32 probes = 0; d->hidx[slot] && probes <= d->hmask; probes++, slot = (slot + 1) & d->hmask) {
        u64 pos = d->hidx[slot] - 1;
        DirArea a;
        int rc = e4_dir_area_at(d, pos, &a);
        if (rc < 0) return rc;
        if (rc == 1) return -EIO;
        u32 o = (u32)(pos - a.base), ino, enl, ft;
        int rl = e4_dirent_at(v, wide_rec, a.p, a.len, o, &ino, &enl, &ft);
        if (rl < 0) return rl;
        if (ino && enl == nl && !memcmp(a.p + o + 8, name, nl)) {
            *ino_out = ino;
            return 0;
        }
    }
    return -ENOENT;
}

/* ---------------------------------------------------------------------------------------------- hash-tree directories (dir_index) */

/* The directory hash. Which function a tree uses is the root's hash_version: 0 the "legacy" hash, 1 half MD4, 2 TEA; 3, 4 and 5 are the same three reading the name's
 * bytes as unsigned rather than signed numbers (a volume made on a machine whose char is unsigned says so in its superblock flags, and the reader adds 3). Half MD4 is the
 * MD4 compression function of RFC 1320 cut to 8 steps per round (its constants and boolean functions, its rotations 3/7/11/19, 3/5/9/13, 3/9/11/15), TEA is the cipher of
 * Wheeler and Needham with 16 rounds; both are fed the name in pieces of 32 (half MD4) or 16 (TEA) bytes, packed four bytes to a word with the first byte highest, and a
 * piece shorter than that is filled with a pattern made of the remaining length. The state starts from the superblock's 128-bit seed (MD4's initial words if it is zero),
 * and the result has its low bit cleared: the index uses that bit to mark a hash that continues in the next leaf. Checked against `debugfs dx_hash` for every version
 * (tests/host/test_ext4.py, Hashed). */
static void dx_pack(const u8 *s, u32 len, bool unsig, u32 *out, u32 words) {
    u32 pad = (len & 0xff) * 0x01010101u;
    u32 n = len < words * 4 ? len : words * 4, val = pad, k = 0;
    for (u32 i = 0; i < n; i++) {
        u32 c = unsig ? (u32)s[i] : (u32)(s32)(s8)s[i];
        val = c + (val << 8);
        if ((i & 3) == 3) {
            out[k++] = val;
            val = pad;
        }
    }
    if (k < words) out[k++] = val;
    while (k < words) out[k++] = pad;
}

static u32 rol32(u32 x, int s) { return (x << s) | (x >> (32 - s)); }

static void dx_half_md4(u32 st[4], const u32 in[8]) {
    #define MD4_F(x, y, z) ((z) ^ ((x) & ((y) ^ (z))))
    #define MD4_G(x, y, z) (((x) & (y)) | ((x) & (z)) | ((y) & (z)))
    #define MD4_H(x, y, z) ((x) ^ (y) ^ (z))
    #define STEP(f, a, b, c, d, x, k, s) (a = rol32(a + f(b, c, d) + (x) + (k), s))
    u32 a = st[0], b = st[1], c = st[2], d = st[3];
    static const u8 r1[8] = { 0, 1, 2, 3, 4, 5, 6, 7 }, r2[8] = { 1, 3, 5, 7, 0, 2, 4, 6 }, r3[8] = { 3, 7, 2, 6, 1, 5, 0, 4 };
    static const u8 s1[4] = { 3, 7, 11, 19 }, s2[4] = { 3, 5, 9, 13 }, s3[4] = { 3, 9, 11, 15 };
    for (int i = 0; i < 8; i += 4) {
        STEP(MD4_F, a, b, c, d, in[r1[i]], 0, s1[0]);
        STEP(MD4_F, d, a, b, c, in[r1[i + 1]], 0, s1[1]);
        STEP(MD4_F, c, d, a, b, in[r1[i + 2]], 0, s1[2]);
        STEP(MD4_F, b, c, d, a, in[r1[i + 3]], 0, s1[3]);
    }
    for (int i = 0; i < 8; i += 4) {
        STEP(MD4_G, a, b, c, d, in[r2[i]], 0x5A827999u, s2[0]);
        STEP(MD4_G, d, a, b, c, in[r2[i + 1]], 0x5A827999u, s2[1]);
        STEP(MD4_G, c, d, a, b, in[r2[i + 2]], 0x5A827999u, s2[2]);
        STEP(MD4_G, b, c, d, a, in[r2[i + 3]], 0x5A827999u, s2[3]);
    }
    for (int i = 0; i < 8; i += 4) {
        STEP(MD4_H, a, b, c, d, in[r3[i]], 0x6ED9EBA1u, s3[0]);
        STEP(MD4_H, d, a, b, c, in[r3[i + 1]], 0x6ED9EBA1u, s3[1]);
        STEP(MD4_H, c, d, a, b, in[r3[i + 2]], 0x6ED9EBA1u, s3[2]);
        STEP(MD4_H, b, c, d, a, in[r3[i + 3]], 0x6ED9EBA1u, s3[3]);
    }
    #undef STEP
    #undef MD4_F
    #undef MD4_G
    #undef MD4_H
    st[0] += a;
    st[1] += b;
    st[2] += c;
    st[3] += d;
}

static void dx_tea(u32 st[4], const u32 in[4]) {
    u32 x = st[0], y = st[1], sum = 0;
    for (int i = 0; i < 16; i++) {
        sum += 0x9E3779B9u;
        x += ((y << 4) + in[0]) ^ (y + sum) ^ ((y >> 5) + in[1]);
        y += ((x << 4) + in[2]) ^ (x + sum) ^ ((x >> 5) + in[3]);
    }
    st[0] += x;
    st[1] += y;
}

u32 ext4_dx_hash(const u32 seed[4], u32 version, const u8 *name, u32 len, u32 *minor) {
    bool unsig = version >= 3;
    u32 st[4] = { 0x67452301u, 0xEFCDAB89u, 0x98BADCFEu, 0x10325476u }, hash = 0, mn = 0;
    if (seed && (seed[0] | seed[1] | seed[2] | seed[3])) memcpy(st, seed, sizeof st);
    switch (version % 3) {
    case 0: {                                                   /* legacy: two running words, each byte multiplied in */
        u32 h0 = 0x12A3FE2Du, h1 = 0x37ABE8F9u;
        for (u32 i = 0; i < len; i++) {
            u32 c = unsig ? (u32)name[i] : (u32)(s32)(s8)name[i];
            u32 h = h1 + (h0 ^ (c * 7152373u));
            if (h & 0x80000000u) h -= 0x7FFFFFFFu;
            h1 = h0;
            h0 = h;
        }
        hash = h0 << 1;
        break;
    }
    case 1: {
        u32 in[8];
        u32 left = len;
        const u8 *p = name;
        do {
            dx_pack(p, left, unsig, in, 8);
            dx_half_md4(st, in);
            if (left <= 32) break;
            left -= 32;
            p += 32;
        } while (1);
        hash = st[1];
        mn = st[2];
        break;
    }
    default: {
        u32 in[4];
        u32 left = len;
        const u8 *p = name;
        do {
            dx_pack(p, left, unsig, in, 4);
            dx_tea(st, in);
            if (left <= 16) break;
            left -= 16;
            p += 16;
        } while (1);
        hash = st[0];
        mn = st[1];
        break;
    }
    }
    hash &= ~1u;
    if (hash == 0xFFFFFFFEu) hash = 0xFFFFFFFCu;                /* the largest value marks the end of a listing: never a name's */
    if (minor) *minor = mn;
    return hash;
}

/* A hash-tree index node with room for its tail (limit one pair less than fits): after the `limit` slots a zero word and crc32c(seed of the directory, the node
 * up to its last slot in use, that zero word, four zeros for the checksum itself). */
static bool dx_csum_ok(Ext4File *d, const u8 *p, u32 off, u32 limit, u32 cnt) {
    Ext4Vol *v = d->v;
    static const u8 z[4];
    u32 t = off + 8 * limit;
    u32 c = e4_crc32c(csum_seed_of(v, d->ino, d->generation), p, off + 8 * cnt);
    c = e4_crc32c(c, p + t, 4);
    c = e4_crc32c(c, z, 4);
    if (c == e4_le32(p + t + 4)) return true;
    e4_badsum(v, "a hash-tree block of directory inode", d->ino);
    return false;
}

/* One index block of a hashed directory, checked: the root (block 0: "." and ".." as entries whose records cover the block, then dx_root_info: a zero word, hash_version,
 * info_length 8, indirect_levels, a flag byte) or an interior node (an empty entry over the whole block). Both continue with limit (u16), count (u16) and the block for the
 * smallest hashes (u32), then count - 1 pairs of hash (u32) and logical block (u32); limit is what fits in the block, less one pair when metadata_csum keeps a tail there.
 * Returns the 8-byte slots (slot 0: limit/count and the first block), valid until the next e4_bget(), or -EIO. */
int e4_dx_node(Ext4File *d, u64 lblk, bool root, u32 *version, u32 *levels, const u8 **slots, u32 *count) {
    Ext4Vol *v = d->v;
    DirArea a;
    int rc = e4_dir_area_at(d, lblk << v->bshift, &a);
    if (rc) return rc == 1 ? -EIO : rc;
    const u8 *p = a.p;
    u32 off;
    if (root) {
        if (e4_le32(p) != d->ino || e4_le16(p + 4) != 12 || p[6] != 1 || p[8] != '.') return -EIO;
        if (p[12 + 6] != 2 || p[12 + 8] != '.' || p[12 + 9] != '.' || e4_le32(p + 0x18) != 0 || p[0x1D] != 8) return -EIO;
        if (version) *version = p[0x1C];
        if (levels) *levels = p[0x1E];
        off = 0x20;
    } else {
        if (e4_le32(p) != 0 || p[6] != 0) return -EIO;
        off = 8;
    }
    u32 limit = e4_le16(p + off), cnt = e4_le16(p + off + 2), full = (v->bsize - off) / 8;
    if ((limit != full && limit != full - 1) || cnt == 0 || cnt > limit) return -EIO;
    if (v->mcsum && limit == full - 1 && !e4_slot_ok(v, a.pblk, E4_OK_DX, d->ino)) {     /* (metadata_csum: F11) */
        if (!dx_csum_ok(d, p, off, limit, cnt)) return -EIO;
        e4_slot_mark(v, a.pblk, E4_OK_DX, d->ino);
    }
    *slots = p + off;
    *count = cnt;
    return 0;
}

/* The slot whose subtree holds hash h: the last one whose hash is <= h (slot 0 stands for the hashes below slot 1's). The pairs must be in order around it. ~0u: they are not. */
u32 e4_dx_find(const u8 *s, u32 count, u32 h) {
    u32 lo = 1, hi = count - 1, at = 0;
    while (lo <= hi && hi < count) {
        u32 mid = lo + (hi - lo) / 2;
        if (e4_le32(s + 8 * mid) <= h) { at = mid; lo = mid + 1; }
        else hi = mid - 1;
    }
    if (at >= 2 && e4_le32(s + 8 * (at - 1)) > e4_le32(s + 8 * at)) return ~0u;
    if (at + 1 < count && e4_le32(s + 8 * (at + 1)) <= h) return ~0u;
    return at;
}

int ext4_dx_info(Ext4File *d, u32 *version, u32 *levels) {
    if ((d->mode & E4_S_IFMT) != E4_S_IFDIR) return -ENOTDIR;
    if (d->inline_data || !(d->flags & E4_FL_INDEX) || !(d->v->compat & E4_COMPAT_DIR_INDEX)) return -ENOENT;
    const u8 *s;
    u32 n;
    return e4_dx_node(d, 0, true, version, levels, &s, &n);
}

/* Is the name in this directory block? 0 (found), -ENOENT, -EIO (the block is damaged). */
static int area_find(const Ext4Vol *v, bool wide_rec, const DirArea *a, const char *name, size_t nl, u32 *ino_out) {
    for (u32 o = 0; o < a->len;) {
        u32 ino, enl, ft;
        int rl = e4_dirent_at(v, wide_rec, a->p, a->len, o, &ino, &enl, &ft);
        if (rl < 0) return rl;
        if (ino && enl == nl && !memcmp(a->p + o + 8, name, nl)) {
            *ino_out = ino;
            return 0;
        }
        o += (u32)rl;
    }
    return -ENOENT;
}

/* A lookup through the hash tree: the root, `indirect_levels` interior nodes, a leaf; then, while the next slot's hash is this hash with the continuation bit, the next
 * leaves. 0: found; -ENOENT: the tree says there is no such name; 1: the tree cannot be used (damaged, a hash this driver does not have, deeper than the format allows):
 * the caller reads the blocks instead; other negative numbers: errors of the leaf block or of memory, as a scan would have them. */
static int dx_lookup(Ext4File *d, const char *name, size_t nl, u32 *ino_out) {
    Ext4Vol *v = d->v;
    bool wide_rec = v->bsize == 65536;
    u64 nblocks = (d->size + v->bsize - 1) >> v->bshift;
    struct { u64 lblk; u32 at, count; } path[3];
    const u8 *s;
    u32 count, version, levels;
    int rc = e4_dx_node(d, 0, true, &version, &levels, &s, &count);
    if (rc) return rc == -ENOMEM ? rc : 1;
    if (levels > ((v->incompat & E4_INCOMPAT_LARGEDIR) ? 2u : 1u) || version > 5) return 1;
    if (version <= 2 && (v->sb_flags & E4_SBF_UNSIGNED_HASH)) version += 3;
    u32 h = ext4_dx_hash(v->hash_seed, version, (const u8 *)name, (u32)nl, NULL);
    u32 depth = levels + 1;
    u64 lblk = 0;
    for (u32 lv = 0; lv < depth; lv++) {
        if (lv) {
            rc = e4_dx_node(d, lblk, false, NULL, NULL, &s, &count);
            if (rc) return rc == -ENOMEM ? rc : 1;
        }
        u32 at = e4_dx_find(s, count, h);
        if (at == ~0u) return 1;
        path[lv].lblk = lblk;
        path[lv].at = at;
        path[lv].count = count;
        lblk = e4_le32(s + 8 * at + 4);
        if (lblk == 0 || lblk >= nblocks) return 1;
    }
    for (u32 hop = 0;; hop++) {
        DirArea a;
        rc = e4_dir_area_at(d, lblk << v->bshift, &a);
        if (rc) return rc == 1 ? 1 : rc;
        rc = area_find(v, wide_rec, &a, name, nl, ino_out);
        if (rc != -ENOENT) return rc;
        if (hop >= E4_DX_MAX_HOPS) return 1;
        int lv = (int)depth - 1;                                /* the next leaf in hash order: the next slot of the deepest node that has one */
        while (lv >= 0 && path[lv].at + 1 >= path[lv].count) lv--;
        if (lv < 0) return -ENOENT;
        rc = e4_dx_node(d, path[lv].lblk, lv == 0, NULL, NULL, &s, &count);
        if (rc || count != path[lv].count) return rc == -ENOMEM ? rc : 1;
        u32 at = ++path[lv].at;
        if ((e4_le32(s + 8 * at) & ~1u) != h) return -ENOENT;   /* the next leaf starts with another hash: the name is not there */
        lblk = e4_le32(s + 8 * at + 4);
        for (u32 k = (u32)lv + 1; k < depth; k++) {             /* down the first slots to a leaf */
            if (lblk == 0 || lblk >= nblocks) return 1;
            rc = e4_dx_node(d, lblk, false, NULL, NULL, &s, &count);
            if (rc) return rc == -ENOMEM ? rc : 1;
            path[k].lblk = lblk;
            path[k].at = 0;
            path[k].count = count;
            lblk = e4_le32(s + 4);
        }
        if (lblk == 0 || lblk >= nblocks) return 1;
    }
}

/* ---------------------------------------------------------------------------------------------- a hashed directory listed in hash order */

/* The review of 2026-12-01 (F8): walked block by block, a listing of a hashed directory returned names twice when a leaf split while it ran (the upper half of the
 * leaf moves to a new block at the end of the directory, behind the reader). So a hashed directory is listed in hash order, as Linux lists it: every name has a key
 * (its 32-bit hash and the top 29 bits of its minor hash), the names come in the order of their keys, and the cookie is the last key returned plus one, tagged with
 * DXC_TAG so that it is never taken for a byte position. A split moves names between blocks, never between keys: a name that is there all the time is returned
 * exactly once; names added or removed meanwhile may or may not be (POSIX leaves them open). Two names with one key (the same hash and the same top 29 bits of
 * their minor hashes: one pair in 2^61) may come once. A tree this cannot use (damaged, a hash it does not have) is listed block by block as before. */
#define DXC_TAG (1ull << 62)
#define DXK(h, m) (((u64)(h) << 29) | ((u64)(m) >> 3))

void e4_dir_listing_reset(Ext4File *d) {
    E4_FREE(d->dxl_hash);
    E4_FREE(d->dxl_lblk);
    d->dxl_hash = d->dxl_lblk = NULL;
    d->dxl_n = 0;
    d->dxl_ok = false;
    d->dxk_ok = false;
}

/* The leaves in the index's order, and the hash each starts with (the first one's: 0; bit 0 is the continuation flag). 0; 1: the tree cannot be used; -ENOMEM. */
static int dxl_build(Ext4File *d) {
    Ext4Vol *v = d->v;
    u64 nblocks = (d->size + v->bsize - 1) >> v->bshift;
    const u8 *s;
    u32 count, version, levels;
    int rc = e4_dx_node(d, 0, true, &version, &levels, &s, &count);
    if (rc) return rc == -ENOMEM ? rc : 1;
    if (levels > ((v->incompat & E4_INCOMPAT_LARGEDIR) ? 2u : 1u) || version > 5) return 1;
    if (version <= 2 && (v->sb_flags & E4_SBF_UNSIGNED_HASH)) version += 3;
    u32 cap = (u32)(nblocks < (1u << 24) ? nblocks : (1u << 24));
    u32 *hs = E4_ALLOC((size_t)cap * 4 + 4), *bl = E4_ALLOC((size_t)cap * 4 + 4);
    if (!hs || !bl) { E4_FREE(hs); E4_FREE(bl); return -ENOMEM; }
    struct { u64 lblk; u32 at, count, hash; } st[3];
    u32 depth = levels + 1, n = 0;
    int sp = 0;
    st[0].lblk = 0;
    st[0].at = 0;
    st[0].count = count;
    st[0].hash = 0;
    while (sp >= 0) {                                           /* depth first through at most three index levels: the leaves come out in order */
        if (st[sp].at >= st[sp].count) { sp--; continue; }
        rc = e4_dx_node(d, st[sp].lblk, sp == 0, NULL, NULL, &s, &count);
        if (rc || count != st[sp].count) { rc = rc == -ENOMEM ? rc : 1; break; }
        u32 at = st[sp].at++;
        u32 h = at ? e4_le32(s + 8 * at) : st[sp].hash;         /* slot 0 has no hash: its subtree starts where its node does */
        u64 child = e4_le32(s + 8 * at + 4);
        if (child == 0 || child >= nblocks) { rc = 1; break; }
        if ((u32)sp + 1 == depth) {
            if (n >= cap || (n && (h & ~1u) < (hs[n - 1] & ~1u))) { rc = 1; break; }      /* more leaves than blocks, or out of order: damaged */
            hs[n] = h;
            bl[n] = (u32)child;
            n++;
        } else {
            rc = e4_dx_node(d, child, false, NULL, NULL, &s, &count);
            if (rc) { rc = rc == -ENOMEM ? rc : 1; break; }
            sp++;
            st[sp].lblk = child;
            st[sp].at = 0;
            st[sp].count = count;
            st[sp].hash = h;
        }
        rc = 0;
    }
    if (rc) { E4_FREE(hs); E4_FREE(bl); return rc; }
    e4_dir_listing_reset(d);
    d->dxl_hash = hs;
    d->dxl_lblk = bl;
    d->dxl_n = n;
    d->dxl_version = version;
    d->dxl_ok = true;
    return 0;
}

/* The names of leaf i with their keys, sorted (the one leaf kept: a listing reads one leaf after the other). 0 or the block's error. */
static int dxk_load(Ext4File *d, u32 i) {
    Ext4Vol *v = d->v;
    if (d->dxk_ok && d->dxk_lblk == d->dxl_lblk[i]) return 0;
    u32 cap = v->bsize / 12 + 1;
    if (!d->dxk_key) d->dxk_key = E4_ALLOC((size_t)cap * 8);
    if (!d->dxk_off) d->dxk_off = E4_ALLOC((size_t)cap * 4);
    if (!d->dxk_key || !d->dxk_off) return -ENOMEM;
    DirArea a;
    int rc = e4_dir_area_at(d, (u64)d->dxl_lblk[i] << v->bshift, &a);
    if (rc) return rc == 1 ? -EIO : rc;
    bool wide_rec = v->bsize == 65536;
    u32 n = 0;
    for (u32 o = 0; o < a.len;) {
        u32 ino, nl, ft;
        int rl = e4_dirent_at(v, wide_rec, a.p, a.len, o, &ino, &nl, &ft);
        if (rl < 0) return rl;
        const u8 *nm = a.p + o + 8;
        bool skip = !ino || (nl == 1 && nm[0] == '.') || (nl == 2 && nm[0] == '.' && nm[1] == '.');
        for (u32 k = 0; k < nl && !skip; k++) skip = nm[k] == '/' || nm[k] == 0;
        if (!skip && n < cap) {
            u32 minor;
            u32 h = ext4_dx_hash(v->hash_seed, d->dxl_version, nm, nl, &minor);
            d->dxk_key[n] = DXK(h & ~1u, minor);
            d->dxk_off[n] = o;
            n++;
        }
        o += (u32)rl;
    }
    for (u32 g = n / 2; g > 0; g /= 2)                          /* Shell's sort by key, then place */
        for (u32 x = g; x < n; x++) {
            u64 k = d->dxk_key[x];
            u32 off = d->dxk_off[x], y = x;
            for (; y >= g && (d->dxk_key[y - g] > k || (d->dxk_key[y - g] == k && d->dxk_off[y - g] > off)); y -= g) {
                d->dxk_key[y] = d->dxk_key[y - g];
                d->dxk_off[y] = d->dxk_off[y - g];
            }
            d->dxk_key[y] = k;
            d->dxk_off[y] = off;
        }
    d->dxk_n = n;
    d->dxk_lblk = d->dxl_lblk[i];
    d->dxk_ok = true;
    return 0;
}

/* The next name of a hashed directory in hash order: 1, 0 (the end), 2 (the tree cannot be used: list it block by block), or an error. */
static int dx_next(Ext4File *d, u64 *cookie, Ext4DirEnt *out) {
    Ext4Vol *v = d->v;
    if (!d->dxl_ok) {
        int rc = dxl_build(d);
        if (rc) return rc == 1 ? 2 : rc;
    }
    u64 K = (*cookie & DXC_TAG) ? (*cookie & ~DXC_TAG) : 0;     /* (a byte position from before the directory had a tree: from the start) */
    u32 h = (u32)(K >> 29), lo = 0, hi = d->dxl_n;
    while (lo < hi) {                                           /* the first leaf starting at h or later; the one before it may hold h's names too */
        u32 mid = lo + (hi - lo) / 2;
        if ((d->dxl_hash[mid] & ~1u) < h) lo = mid + 1;
        else hi = mid;
    }
    u64 best = ~0ull;
    u32 best_leaf = 0, best_off = 0;
    for (u32 i = lo ? lo - 1 : 0; i < d->dxl_n; i++) {
        if (DXK(d->dxl_hash[i] & ~1u, 0) > best) break;         /* this leaf and the next start past the best key found */
        int rc = dxk_load(d, i);
        if (rc) return rc;
        u32 a = 0, b = d->dxk_n;
        while (a < b) {
            u32 m = a + (b - a) / 2;
            if (d->dxk_key[m] < K) a = m + 1;
            else b = m;
        }
        if (a < d->dxk_n && d->dxk_key[a] < best) {
            best = d->dxk_key[a];
            best_leaf = i;
            best_off = d->dxk_off[a];
        }
    }
    if (best == ~0ull) return 0;
    DirArea ar;
    int rc = e4_dir_area_at(d, (u64)d->dxl_lblk[best_leaf] << v->bshift, &ar);
    if (rc) return rc == 1 ? -EIO : rc;
    u32 ino, nl, ft;
    rc = e4_dirent_at(v, v->bsize == 65536, ar.p, ar.len, best_off, &ino, &nl, &ft);
    if (rc < 0) return rc;
    out->ino = ino;
    out->namelen = nl;
    memcpy(out->name, ar.p + best_off + 8, nl);
    out->name[nl] = 0;
    *cookie = DXC_TAG | (best + 1);
    out->type = (v->incompat & E4_INCOMPAT_FILETYPE) ? e4_ftype_to_dt(ft) : E4_DT_UNKNOWN;
    if (out->type == E4_DT_UNKNOWN) out->type = inode_dt(v, ino);
    return 1;
}

int ext4_dir_lookup(Ext4File *d, const char *name, u32 *ino_out) {
    Ext4Vol *v = d->v;
    if ((d->mode & E4_S_IFMT) != E4_S_IFDIR) return -ENOTDIR;
    if (d->encrypted) return -ENOKEY;
    size_t nl = strlen(name);
    if (!nl || nl > E4_NAME_MAX) return -ENOENT;
    if (d->inline_data && name[0] == '.' && (nl == 1 || (nl == 2 && name[1] == '.'))) {          /* an inline directory has neither entry: "." is itself, ".." is the number in i_block */
        *ino_out = nl == 1 ? d->ino : e4_le32(d->iblock);
        return 0;
    }
    if (name[0] == '.' && (nl == 1 || (nl == 2 && name[1] == '.'))) {   /* "." and ".." are the first two entries of block 0, which a hash tree does not index */
        if (nl == 1) { *ino_out = d->ino; return 0; }
        DirArea a;
        int rc = e4_dir_area_at(d, 0, &a);
        if (rc) return rc == 1 ? -EIO : rc;
        u32 ino, enl, ft;
        int rl = e4_dirent_at(v, v->bsize == 65536, a.p, a.len, 0, &ino, &enl, &ft);
        if (rl < 0) return rl;
        int rl2 = e4_dirent_at(v, v->bsize == 65536, a.p, a.len, (u32)rl, &ino, &enl, &ft);
        if (rl2 < 0) return rl2;
        if (!ino || enl != 2 || a.p[rl + 8] != '.' || a.p[rl + 9] != '.') return -EIO;
        *ino_out = ino;
        return 0;
    }
    if (!d->inline_data && !d->dx_bad && (d->flags & E4_FL_INDEX) && !(d->flags & E4_FL_CASEFOLD) && (v->compat & E4_COMPAT_DIR_INDEX)) {
        int rc = dx_lookup(d, name, nl, ino_out);
        if (rc <= 0) {
            v->n_dx++;
            return rc;
        }
        d->dx_bad = true;                                       /* the blocks are all ordinary directory blocks too: a scan finds what the tree would have */
        v->n_dx_fallback++;
        E4_LOG("directory inode %u: its hash tree is damaged or of a kind this driver does not read; its lookups read its blocks one by one instead", d->ino);
    }
    bool wide_rec = !d->inline_data && v->bsize == 65536;
    if (!d->hdone) build_index(d);
    if (d->hidx) return index_lookup(d, name, nl, ino_out);
    u64 nareas = d->inline_data ? (d->inl_len ? 2 : 1) : ((d->size + v->bsize - 1) >> v->bshift);
    for (u64 k = 0; k < nareas; k++) {
        u64 idx = d->inline_data ? k : (d->dir_hint + k) % nareas;       /* start where the last lookup found its name: a listing followed by a lookup of each name walks the blocks once */
        DirArea a;
        int rc = e4_dir_area_at(d, d->inline_data ? (idx ? E4_INLINE_AREA : 0) : idx << v->bshift, &a);
        if (rc < 0) return rc;
        if (rc == 1) return -ENOENT;
        for (u32 o = 0; o < a.len;) {
            u32 ino, enl, ft;
            int rl = e4_dirent_at(v, wide_rec, a.p, a.len, o, &ino, &enl, &ft);
            if (rl < 0) return rl;
            if (ino && enl == nl && !memcmp(a.p + o + 8, name, nl)) {
                *ino_out = ino;
                if (!d->inline_data) d->dir_hint = idx;
                return 0;
            }
            o += (u32)rl;
        }
    }
    return -ENOENT;
}

/* ---------------------------------------------------------------------------------------------- symbolic links, statfs */

int ext4_readlink(Ext4File *f, char *out, size_t cap) {
    if ((f->mode & E4_S_IFMT) != E4_S_IFLNK) return -EINVAL;
    if (f->encrypted) return -ENOKEY;
    if (f->size == 0 || f->size > 4096) return -EIO;
    u8 *tmp = E4_ALLOC((size_t)f->size);
    if (!tmp) return -ENOMEM;
    ssize_t r = ext4_read(f, 0, tmp, (size_t)f->size);
    int rc;
    if (r < 0) {
        rc = (int)r;
    } else if ((u64)r != f->size || memchr(tmp, 0, (size_t)f->size)) {
        rc = -EIO;                                              /* short, or a NUL inside the target */
    } else {
        memcpy(out, tmp, cap < (size_t)f->size ? cap : (size_t)f->size);
        rc = (int)f->size;
    }
    E4_FREE(tmp);
    return rc;
}

/* ---------------------------------------------------------------------------------------------- extended attributes and POSIX ACLs */

/* Extended attributes live in two places (the ext4 disk layout document, "Extended Attributes"): after the inode's extra fields (offset 128 + extra_isize, starting with the
 * magic 0xEA020000) and in one block that i_file_acl names (a 32-byte header: magic 0xEA020000, reference count, h_blocks = 1, hash, checksum; several inodes can share one
 * block, the count says how many). Both hold the same entries: name length (u8), name index (u8), value offset (u16), value inode (u32, ea_inode: the value is that inode's
 * content), value size (u32), hash (u32), the name; each padded to 4 bytes, the list ended by a zero u32. In the inode the value offset counts from the first entry, in the
 * block from the block's start. Nothing of the hashes or the checksum is verified; every offset and length is checked against its area. */
static int xattr_area(const u8 *base, u32 room, const u8 *vbase, u32 vroom, Ext4XattrFn fn, void *ctx) {
    u32 o = 0;
    while (o + 4 <= room && e4_le32(base + o) != 0) {
        if (o + 16 > room) return -EIO;
        const u8 *e = base + o;
        u32 nlen = e[0], voff = e4_le16(e + 2), vino = e4_le32(e + 4), vsize = e4_le32(e + 8);
        u32 elen = (16 + nlen + 3) & ~3u;
        if (o + elen > room) return -EIO;
        Ext4Xattr a = { e[1], e + 16, nlen, NULL, vsize, vino };
        if (vino == 0) {
            if ((u64)voff + vsize > vroom) return -EIO;
            a.val = vbase + voff;
        }
        int r = fn(ctx, &a);
        if (r) return r;
        o += elen;
    }
    return 0;
}

int ext4_xattrs(Ext4File *f, Ext4XattrFn fn, void *ctx) {
    Ext4Vol *v = f->v;
    u32 isz = v->inode_size;
    if (isz > 128) {
        const u8 *raw;
        int rc = e4_inode_ptr(v, f->ino, &raw);
        if (rc) return rc;
        u32 start = 128 + f->extra_isize;
        if (start + 4 <= isz && e4_le32(raw + start) == E4_XATTR_MAGIC) {
            rc = xattr_area(raw + start + 4, isz - start - 4, raw + start + 4, isz - start - 4, fn, ctx);
            if (rc) return rc;
        }
    }
    if (f->xattr_blk) {
        if (!e4_blk_ok(v, f->xattr_blk)) return -EIO;
        const u8 *b;
        int rc = e4_bget(v, f->xattr_blk, &b);
        if (rc) return rc;
        if (e4_le32(b) != E4_XATTR_MAGIC || e4_le32(b + 8) != 1) return -EIO;
        if (!e4_xattr_csum_ok(v, f->xattr_blk, b)) return -EIO;          /* (metadata_csum: F11) */
        return xattr_area(b + 32, v->bsize - 32, b, v->bsize, fn, ctx);
    }
    return 0;
}

typedef struct { u32 index; const char *name; size_t nl; u8 *buf; size_t cap; u32 len, vino; bool found; } XGet;

static int xget_cb(void *ctx, const Ext4Xattr *a) {
    XGet *g = ctx;
    if (a->index != g->index || a->nlen != g->nl || memcmp(a->name, g->name, g->nl)) return 0;
    g->found = true;
    g->len = a->vlen;
    g->vino = a->vino;
    if (!a->vino && g->buf && g->cap >= a->vlen) memcpy(g->buf, a->val, a->vlen);
    return 1;
}

int ext4_xattr_get(Ext4File *f, u32 index, const char *name, u8 *buf, size_t cap) {
    XGet g = { index, name, strlen(name), buf, cap, 0, 0, false };
    int rc = ext4_xattrs(f, xget_cb, &g);
    if (rc < 0) return rc;
    if (!g.found) return -ENODATA;
    if (g.len > E4_XATTR_MAX) return -EIO;
    if (!buf) return (int)g.len;
    if (cap < g.len) return -ERANGE;
    if (g.vino) {                                               /* ea_inode: the value is the content of an inode of its own */
        if (!(f->v->incompat & E4_INCOMPAT_EA_INODE)) return -EIO;
        Ext4File *vf;
        rc = ext4_file_open(f->v, g.vino, &vf);
        if (rc) return rc;
        ssize_t r = (vf->mode & E4_S_IFMT) == E4_S_IFREG && vf->size == g.len ? ext4_read(vf, 0, buf, g.len) : -EIO;
        ext4_file_close(vf);
        if (r != (ssize_t)g.len) return r < 0 ? (int)r : -EIO;
    }
    return (int)g.len;
}

/* POSIX ACLs (POSIX.1e draft 17; the attribute names system.posix_acl_access and system.posix_acl_default, indexes 2 and 3 with an empty name). ext4 stores them compactly:
 * a version word 1 (u32), then entries of tag (u16) and permissions (u16), followed by a user or group id (u32) only for the tags ACL_USER (2) and ACL_GROUP (8); the other
 * tags (ACL_USER_OBJ 1, ACL_GROUP_OBJ 4, ACL_MASK 0x10, ACL_OTHER 0x20) have no id. getxattr hands out the format every Linux program expects (what getfacl and the C
 * library's acl functions read): version 2 (u32), then every entry as tag (u16), permissions (u16), id (u32; 0xFFFFFFFF where the tag has none). */
int ext4_acl_to_xattr(const u8 *d, u32 len, u8 *out, size_t cap) {
    if (len < 4 || e4_le32(d) != 1) return -EIO;
    u32 n = 0;
    for (u32 o = 4; o < len; n++) {
        if (len - o < 4) return -EIO;
        u32 tag = e4_le16(d + o);
        if (tag == 1 || tag == 4 || tag == 0x10 || tag == 0x20) o += 4;
        else if ((tag == 2 || tag == 8) && len - o >= 8) o += 8;
        else return -EIO;
    }
    if (n == 0) return -ENODATA;                                /* an empty list is no ACL */
    u32 need = 4 + 8 * n;
    if (!out) return (int)need;
    if (cap < need) return -ERANGE;
    out[0] = 2; out[1] = 0; out[2] = 0; out[3] = 0;
    u32 k = 4;
    for (u32 o = 4; o < len; k += 8) {
        u32 tag = e4_le16(d + o), id = 0xFFFFFFFFu;
        memcpy(out + k, d + o, 4);                              /* tag and permissions, both little endian in both formats */
        if (tag == 2 || tag == 8) { id = e4_le32(d + o + 4); o += 8; } else o += 4;
        out[k + 4] = (u8)id; out[k + 5] = (u8)(id >> 8); out[k + 6] = (u8)(id >> 16); out[k + 7] = (u8)(id >> 24);
    }
    return (int)need;
}

/* ---------------------------------------------------------------------------------------------- the journal (jbd2), replayed in memory */

/* A volume whose last user did not unmount it cleanly (needs_recovery) has committed transactions in its journal that may not have reached their places yet: ext4 writes
 * metadata (and with data=journal, file data) first to the journal, then, later, to where it belongs. A reader that ignores the journal shows the older state. This replay
 * applies those transactions *in memory*: it builds a table of volume block -> the journal block that holds its newest committed copy, and every read of such a block
 * (e4_vread) is served from the journal instead. The disk is never written, so the volume still needs its recovery afterwards, which the next Linux (or e2fsck) does.
 *
 * The format, from the jbd2 part of the ext4 disk layout document: every field is big-endian. The journal is the file of inode s_journal_inum; its block 0 is the journal
 * superblock (magic 0xC03B3998, block type 3 or 4 (version 2), block size, the log's length s_maxlen and first block s_first, the first transaction's sequence number
 * s_sequence and its block s_start (0: nothing to replay), and for version 2 the feature words: incompat revoke 0x1, 64bit 0x2, async_commit 0x4, csum_v2 0x8, csum_v3 0x10,
 * fast_commit 0x20, and the uuid at 0x30 that seeds the checksums). The log is circular over blocks [s_first, s_maxlen). Every log block starts with the magic, a type and
 * the sequence number of its transaction: 1 a descriptor (tags that name the volume blocks whose copies follow it in the log, in order), 2 a commit (the transaction is
 * complete), 5 a revoke (volume blocks whose older copies must not be replayed). A tag is t_blocknr (u32), then with csum_v3 t_flags (u32), t_blocknr_high (u32),
 * t_checksum (u32): 16 bytes; else t_checksum (u16), t_flags (u16), t_blocknr_high (u32, only with 64bit): 8 or 12 bytes, 2 more with csum_v2. Flags: escape 1 (the copy's
 * first four bytes were the magic), same_uuid 2 (else 16 bytes of uuid follow the tag), last_tag 8. With csum_v2 or v3 a descriptor and a revoke block end in a e4_crc32c of
 * themselves, the commit block holds one at 0x10, and each tag the e4_crc32c of the sequence number and its copy (v2: the low 16 bits).
 *
 * The rules: the log is read from s_start while each block has the magic and the expected sequence number; a transaction counts once its commit block is read (a commit,
 * descriptor or revoke block whose checksum is wrong ends the log there); a revoke in transaction T cancels the copies of that block from transactions up to T; a copy whose
 * checksum is wrong is left out. A journal this driver cannot read (fast commits, unknown features, a damaged superblock) is left alone and the volume is shown as on disk. */

/* (the block types, feature bits and tag flags are in ext4_priv.h: ext4_journal.c writes what this reads) */

static u32 jbe32(const u8 *p) { return (u32)p[0] << 24 | (u32)p[1] << 16 | (u32)p[2] << 8 | p[3]; }
static u32 jbe16(const u8 *p) { return (u32)p[0] << 8 | p[1]; }

/* e4_crc32c (Castagnoli, reflected polynomial 0x82F63B78) as jbd2 uses it: the register is updated, never inverted (the caller starts from ~0 for the seed). */
static u32 g_crc32c[256];
static bool g_crc32c_ready;

u32 e4_crc32c(u32 crc, const u8 *p, size_t n) {
    if (!g_crc32c_ready) {
        for (u32 i = 0; i < 256; i++) {
            u32 c = i;
            for (int k = 0; k < 8; k++) c = (c & 1) ? (c >> 1) ^ 0x82F63B78u : c >> 1;
            g_crc32c[i] = c;
        }
        g_crc32c_ready = true;
    }
    while (n--) crc = g_crc32c[(crc ^ *p++) & 0xff] ^ (crc >> 8);
    return crc;
}

typedef struct {
    Ext4Vol *v;
    Ext4File jf;                                /* the journal's inode */
    u32 first, maxlen, tagsz, tail, seed;
    bool csum, csum3, b64;
} Jr;

/* Journal block `jb` (a block of the journal file) into buf; its volume block in *pblk. */
static int jr_read(Jr *j, u32 jb, u8 *buf, u64 *pblk) {
    Ext4Map m;
    int rc = ext4_map_block(&j->jf, jb, &m);
    if (rc) return rc;
    if (m.kind != E4_MAP_MAPPED) return -EIO;
    if (pblk) *pblk = m.pblk;
#ifdef EXT4_HOST
    if (ext4_meta_hook) ext4_meta_hook(m.pblk, j->v->bsize);    /* the fuzz damages the journal's blocks too */
#endif
    return e4_devread(j->v, m.pblk << j->v->bshift, buf, j->v->bsize);
}

static u32 jr_next(const Jr *j, u32 pos, u64 n) { return j->first + (u32)(((u64)(pos - j->first) + n) % (j->maxlen - j->first)); }

static bool jr_sum_at(const Jr *j, const u8 *b, u32 off) {      /* the e4_crc32c of the block, counting its 4 bytes at off as zeros, against those bytes */
    static const u8 z[4];
    u32 c = e4_crc32c(j->seed, b, off);
    c = e4_crc32c(c, z, 4);
    c = e4_crc32c(c, b + off + 4, j->v->bsize - off - 4);
    return c == jbe32(b + off);
}

static bool tid_ge(u32 a, u32 b) { return (s32)(a - b) >= 0; }   /* sequence numbers wrap: a is b or later */

/* The checksum of version 1 (compat feature 1, "journal_checksum" of older kernels): a CRC-32 with the polynomial 0x04C11DB7 taken most significant bit first, never inverted,
 * over the descriptor blocks and the copies of one transaction (not its revoke blocks), starting from ~0; the commit block keeps it at 0x10 when it says type 1 (crc32), size 4. */
static u32 crc32_be(u32 crc, const u8 *p, size_t n) {
    while (n--) {
        crc ^= (u32)*p++ << 24;
        for (int k = 0; k < 8; k++) crc = (crc & 0x80000000u) ? (crc << 1) ^ 0x04C11DB7u : crc << 1;
    }
    return crc;
}

/* A stable sort of the (block, value) pairs by block (bottom-up merge), so that among copies of one block the last one in the log stays last. */
static void ov_sort(Ext4Ov *a, Ext4Ov *tmp, u32 n) {
    for (u32 w = 1; w < n; w *= 2) {
        for (u32 lo = 0; lo < n; lo += 2 * w) {
            u32 mid = lo + w < n ? lo + w : n, hi = lo + 2 * w < n ? lo + 2 * w : n, i = lo, k = mid, o = lo;
            while (i < mid && k < hi) tmp[o++] = a[k].blk < a[i].blk ? a[k++] : a[i++];
            while (i < mid) tmp[o++] = a[i++];
            while (k < hi) tmp[o++] = a[k++];
        }
        memcpy(a, tmp, (size_t)n * sizeof *a);
    }
}

/* Sorts and keeps the last pair of every block: 0, or -ENOMEM (nothing changed). */
static int ov_settle(Ext4Ov *a, u32 *n) {
    if (*n < 2) return 0;
    Ext4Ov *tmp = E4_ALLOC((size_t)*n * sizeof *a);
    if (!tmp) return -ENOMEM;
    ov_sort(a, tmp, *n);
    E4_FREE(tmp);
    u32 o = 0;
    for (u32 i = 0; i < *n; i++) {
        if (i + 1 < *n && a[i + 1].blk == a[i].blk) continue;
        a[o++] = a[i];
    }
    *n = o;
    return 0;
}

/* Appends a pair, growing the table by doubling up to E4_JR_MAX_BLOCKS: 0, or -ENOMEM / -E2BIG. */
static int ov_push(Ext4Ov **a, u32 *n, u32 *cap, u64 blk, u64 val) {
    if (*n == *cap) {
        if (*cap >= E4_JR_MAX_BLOCKS) return -E2BIG;
        u32 nc = *cap ? *cap * 2 : 256;
        Ext4Ov *b = E4_ALLOC((size_t)nc * sizeof *b);
        if (!b) return -ENOMEM;
        if (*n) memcpy(b, *a, (size_t)*n * sizeof *b);
        E4_FREE(*a);
        *a = b;
        *cap = nc;
    }
    (*a)[*n].blk = blk;
    (*a)[*n].jblk = val;
    (*n)++;
    return 0;
}

/* Is a copy of volume block blk in transaction tid revoked (a revoke record for it in transaction tid or later)? */
static bool jr_revoked(const Ext4Ov *rv, u32 nrv, u64 blk, u32 tid) {
    u32 lo = 0, hi = nrv;
    while (lo < hi) {
        u32 mid = lo + (hi - lo) / 2;
        if (rv[mid].blk < blk) lo = mid + 1;
        else hi = mid;
    }
    return lo < nrv && rv[lo].blk == blk && tid_ge((u32)rv[lo].jblk, tid);
}

#define JRWHY(...) snprintf(v->jr_why, sizeof v->jr_why, __VA_ARGS__)

static void journal_replay(Ext4Vol *v) {
    Jr j;
    memset(&j, 0, sizeof j);
    j.v = v;
    u8 *buf = NULL, *data = NULL;
    Ext4Ov *ov = NULL, *rv = NULL;
    u32 nov = 0, nrv = 0, cov = 0, crv = 0;
    const u8 *raw;
    if (v->journal_ino == 0 || e4_inode_ptr(v, v->journal_ino, &raw) || e4_decode_inode(v, v->journal_ino, raw, &j.jf) ||
        (j.jf.mode & E4_S_IFMT) != E4_S_IFREG || j.jf.inline_data) {
        JRWHY("the journal's inode %u cannot be read", v->journal_ino);
        goto out;
    }
    buf = E4_ALLOC(v->bsize);
    data = E4_ALLOC(v->bsize);
    if (!buf || !data) { JRWHY("no memory"); goto out; }
    if (jr_read(&j, 0, buf, NULL) || jbe32(buf) != JBD_MAGIC || (jbe32(buf + 4) != 3 && jbe32(buf + 4) != 4)) {
        JRWHY("the journal has no superblock");
        goto out;
    }
    u32 jbs = jbe32(buf + 0xC), seq = jbe32(buf + 0x18), start = jbe32(buf + 0x1C);
    j.maxlen = jbe32(buf + 0x10);
    j.first = jbe32(buf + 0x14);
    if (jbs != v->bsize || j.first == 0 || j.first >= j.maxlen || (u64)j.maxlen > (j.jf.size >> v->bshift)) {
        JRWHY("the journal's superblock does not fit its file (block size %u, %u blocks from %u)", jbs, j.maxlen, j.first);
        goto out;
    }
    if (start == 0) {                                           /* the journal is empty: nothing was left to do */
        v->jr_done = true;
        v->jr_end = seq;
        goto out;
    }
    u32 incompat = jbe32(buf + 4) == 4 ? jbe32(buf + 0x28) : 0;
    if (incompat & JBD_FEAT_FAST) { JRWHY("the journal uses fast commits, which this driver does not replay"); goto out; }
    if (incompat & ~(JBD_FEAT_REVOKE | JBD_FEAT_64BIT | JBD_FEAT_ASYNC | JBD_FEAT_CSUM2 | JBD_FEAT_CSUM3)) { JRWHY("the journal has features this driver does not know (0x%x)", incompat); goto out; }
    if (start < j.first || start >= j.maxlen) { JRWHY("the journal's log starts outside it"); goto out; }
    j.csum3 = (incompat & JBD_FEAT_CSUM3) != 0;
    j.csum = j.csum3 || (incompat & JBD_FEAT_CSUM2);
    j.b64 = (incompat & JBD_FEAT_64BIT) != 0;
    j.tagsz = j.csum3 ? 16 : 8 + (j.b64 ? 4 : 0) + (j.csum ? 2 : 0);
    j.tail = j.csum ? 4 : 0;
    if (j.csum) {
        static const u8 z[4];
        u32 c = e4_crc32c(e4_crc32c(~0u, buf, 0xFC), z, 4);
        if (e4_crc32c(c, buf + 0x100, 1024 - 0x100) != jbe32(buf + 0xFC)) { JRWHY("the journal's superblock fails its checksum"); goto out; }   /* (F11) */
        j.seed = e4_crc32c(~0u, buf + 0x30, 16);
    }
    bool v1sum = !j.csum && jbe32(buf + 4) == 4 && (jbe32(buf + 0x24) & 1);   /* version 1's crc32 of a transaction (compat "checksum") */

    /* three walks of the log: where it ends (the transactions with a commit block), then the revoke records of those, then their copies */
    u32 end = seq;
    for (int pass = 0; pass < 3; pass++) {
        u32 pos = start, cur = seq, crc1 = ~0u;
        for (u64 steps = 0; steps < j.maxlen;) {
            if (pass > 0 && tid_ge(cur, end)) break;
            u64 pb;
            if (jr_read(&j, pos, buf, &pb) || jbe32(buf) != JBD_MAGIC || jbe32(buf + 8) != cur) break;
            u32 type = jbe32(buf + 4);
            if (type == JBD_COMMIT) {
                if (j.csum && !jr_sum_at(&j, buf, 0x10)) break;
                if (pass == 0 && v1sum && buf[0xC] == 1 && buf[0xD] == 4 && crc1 != jbe32(buf + 0x10)) break;   /* the transaction's crc32 is wrong: it did not reach the disk whole */
                crc1 = ~0u;
                cur++;
                if (pass == 0) end = cur;
                pos = jr_next(&j, pos, 1);
                steps++;
            } else if (type == JBD_REVOKE) {
                if (j.csum && !jr_sum_at(&j, buf, v->bsize - 4)) break;
                u32 used = jbe32(buf + 12), w = j.b64 ? 8 : 4;
                if (used < 16 || used > v->bsize - j.tail) break;
                if (pass == 1) {
                    for (u32 o = 16; o + w <= used; o += w) {
                        u64 b = j.b64 ? ((u64)jbe32(buf + o) << 32 | jbe32(buf + o + 4)) : jbe32(buf + o);
                        int rc = ov_push(&rv, &nrv, &crv, b, cur);
                        if (rc) { JRWHY("%s", rc == -E2BIG ? "the journal holds too many revoke records" : "no memory"); goto out; }
                    }
                }
                pos = jr_next(&j, pos, 1);
                steps++;
            } else if (type == JBD_DESCRIPTOR) {
                if (j.csum && !jr_sum_at(&j, buf, v->bsize - 4)) break;
                if (pass == 0 && v1sum) crc1 = crc32_be(crc1, buf, v->bsize);
                u32 o = 12, n = 0;
                bool last = false, bad = false;
                while (!last) {                                 /* the tags: the volume block of the n-th copy after this descriptor */
                    if (o + j.tagsz > v->bsize - j.tail || n >= j.maxlen) { bad = true; break; }
                    const u8 *t = buf + o;
                    u32 fl = j.csum3 ? jbe32(t + 4) : jbe16(t + 6);
                    u64 b = jbe32(t) | (j.b64 ? (u64)jbe32(t + 8) << 32 : 0);
                    u32 sum = j.csum3 ? jbe32(t + 12) : jbe16(t + 4);
                    o += j.tagsz + ((fl & JBD_TAG_SAME_UUID) ? 0 : 16);
                    last = (fl & JBD_TAG_LAST) != 0;
                    n++;
                    if (pass == 0 && v1sum) {                   /* version 1 sums the copies too */
                        if (jr_read(&j, jr_next(&j, pos, n), data, NULL)) { bad = true; break; }
                        crc1 = crc32_be(crc1, data, v->bsize);
                    }
                    if (pass != 2) continue;
                    u64 dpb;
                    if (jr_read(&j, jr_next(&j, pos, n), data, &dpb)) { bad = true; break; }
                    if (b >= v->blocks) { v->jr_badsum++; continue; }
                    if (jr_revoked(rv, nrv, b, cur)) { v->jr_revoked++; continue; }
                    if (j.csum) {
                        u8 sq[4] = { (u8)(cur >> 24), (u8)(cur >> 16), (u8)(cur >> 8), (u8)cur };
                        u32 c = e4_crc32c(e4_crc32c(j.seed, sq, 4), data, v->bsize);
                        if ((j.csum3 ? c : (c & 0xffff)) != sum) { v->jr_badsum++; continue; }
                    }
                    int rc = ov_push(&ov, &nov, &cov, b, dpb | ((fl & JBD_TAG_ESCAPE) ? E4_OV_ESCAPED : 0));
                    if (rc) { JRWHY("%s", rc == -E2BIG ? "the journal holds more blocks than this driver keeps" : "no memory"); goto out; }
                }
                if (bad) {
                    if (pass == 0) break;                       /* a descriptor that makes no sense ends the log */
                    JRWHY("the journal's log changed between two readings of it");
                    goto out;
                }
                pos = jr_next(&j, pos, 1 + (u64)n);
                steps += 1 + (u64)n;
            } else {
                break;
            }
        }
        if (pass == 1 && ov_settle(rv, &nrv)) { JRWHY("no memory"); goto out; }
    }
    if (ov_settle(ov, &nov)) { JRWHY("no memory"); goto out; }
    v->ov = ov;
    v->nov = nov;
    ov = NULL;
    v->jr_trans = end - seq;
    v->jr_blocks = nov;
    v->jr_end = end;
    v->jr_done = true;
    for (u32 i = 0; i < v->nslots; i++) v->slots[i].blk = ~0ull;  /* what was read while the journal was being read is the disk's: read it again */
out:
    E4_FREE(j.jf.inl);
    E4_FREE(buf);
    E4_FREE(data);
    E4_FREE(ov);
    E4_FREE(rv);
}

int ext4_statfs(Ext4Vol *v, Ext4Stat *out) {
    u64 fb = 0, fi = 0;
    for (u32 g = 0; g < v->ngroups; g++) {
        u32 b, i;
        int rc = ext4_group_info(v, g, NULL, &b, &i);
        if (rc) return rc;
        fb += b;
        fi += i;
    }
    fb *= v->ratio;                                             /* the descriptors count clusters */
    if (fb > v->blocks) fb = v->blocks;
    out->bsize = v->bsize;
    u64 over = (u64)v->overhead * v->ratio;                     /* blocks that hold the filesystem's own structures, when the superblock says */
    out->blocks = (over && over < v->blocks) ? v->blocks - over : v->blocks - v->first_data_block;
    out->bfree = fb;
    out->bavail = fb > v->r_blocks ? fb - v->r_blocks : 0;
    out->files = v->inodes;
    out->ffree = fi > v->inodes ? v->inodes : fi;
    return 0;
}
