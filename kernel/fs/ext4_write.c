/*
 * ext4 that writes (docs/EXT4.md, "Writing" and "The journal"; docs/UNIFIED_ROOT.md, phases 3a and 3b). The reader (ext4_core.c) decodes; this file changes a volume:
 * the superblock's state and counts, block and inode allocation with their bitmaps and group descriptors, inodes, extent trees that grow and shrink, linear and
 * hash-tree directories, and the namespace operations on top of them (create, mkdir, symlink, link, unlink, rmdir, rename, write, truncate, attributes).
 *
 * Sources: the ext4 on-disk format description (the kernel.org "ext4 Disk Layout" document: the superblock, group descriptors, bitmaps, inodes, extent trees, linear and
 * hash-tree directories, and the checksums of metadata_csum and gdt_csum) and the manual pages of e2fsprogs (ext4(5), mke2fs(8), e2fsck(8), debugfs(8)). No code of
 * Linux or e2fsprogs was read; e2fsck -fn and debugfs are the oracle of the tests (tests/host/test_ext4.py, Write).
 *
 * What it writes, and what it refuses: ext4_rw_check() accepts a volume only when every feature it has is one this file writes correctly (W_COMPAT, W_INCOMPAT, W_RO
 * below), its journal (if any) is one ext4_journal.c writes, the volume is clean, and the device can be written. Everything else stays read only, with the reason.
 *
 * How it writes: metadata blocks (bitmaps, group descriptors, inode tables, extent nodes, directory blocks) are changed in the reader's block cache and marked dirty;
 * every checksum is brought up to date at the moment its structure changes. File data goes to the device at once, into blocks that are allocated before their extent
 * is recorded, so that a failure on the way never leaves an extent that points at something that was not written. With a journal, the dirty blocks are the running
 * transaction's: ext4_sync() commits it, and nothing reaches its place before (ext4_journal.c); a block freed in it is not handed out again before the commit, and a
 * file open without a name is on the orphan list. Without one, they are written back when their slot is needed for another block and at ext4_sync(), and the
 * superblock says "not clean" from the first change after a sync (written and flushed before anything else of the change can reach the disk, mark_in_use) until the
 * next sync has written everything (and no open file without a name is pending): a crash in the middle costs an `e2fsck -fy`.
 *
 * Every function keeps the reader's rule that the volume is not trusted: a structure that does not add up gives -EIO and the operation changes nothing more.
 */
#include "ext4_priv.h"

#define WHY(...) do { if (why && whyn) snprintf(why, whyn, __VA_ARGS__); } while (0)

/* ---------------------------------------------------------------------------------------------- the feature sets this file writes */

#define C_DIR_PREALLOC   0x0001u
#define C_IMAGIC_INODES  0x0002u
#define C_EXT_ATTR       0x0008u
#define C_RESIZE_INODE   0x0010u
#define C_STABLE_INODES  0x0800u
#define RO_LARGE_FILE    0x0002u
#define RO_GDT_CSUM      0x0010u
#define RO_DIR_NLINK     0x0020u
#define RO_EXTRA_ISIZE   0x0040u
#define RO_METADATA_CSUM 0x0400u

/* compat: the reserved descriptor blocks of resize_inode are never touched; extended attributes are kept as they are (an inode's own and its block, whose reference
 * count goes down when the inode is freed); sparse_super2 only moves the backups; has_journal: an internal journal of the kind ext4_journal.c writes (e4j_check).
 * incompat: needs_recovery is the journal's to replay at the read-write mount. */
#define W_COMPAT   (C_DIR_PREALLOC | C_IMAGIC_INODES | C_EXT_ATTR | C_RESIZE_INODE | E4_COMPAT_DIR_INDEX | E4_COMPAT_SPARSE_SUPER2 | C_STABLE_INODES | \
                    E4_COMPAT_HAS_JOURNAL)
#define W_INCOMPAT (E4_INCOMPAT_FILETYPE | E4_INCOMPAT_META_BG | E4_INCOMPAT_EXTENTS | E4_INCOMPAT_64BIT | E4_INCOMPAT_FLEX_BG | E4_INCOMPAT_CSUM_SEED | E4_INCOMPAT_LARGEDIR | \
                    E4_INCOMPAT_RECOVER)
#define W_RO       (E4_RO_SPARSE_SUPER | RO_LARGE_FILE | E4_RO_HUGE_FILE | RO_GDT_CSUM | RO_DIR_NLINK | RO_EXTRA_ISIZE | RO_METADATA_CSUM)

#define BG_INODE_UNINIT 0x1u
#define BG_BLOCK_UNINIT 0x2u

#define LINK_MAX_E4 65000u                      /* the largest link count an inode keeps (see nlink_inc); a directory past it says 1 (dir_nlink) */
#define EXT_INIT_MAX 32768u                     /* the longest initialised extent */
#define BLK_MAX ((1ull << 32) - 1)              /* logical blocks a file can have */

/* ---------------------------------------------------------------------------------------------- the device and the cache */

static int dev_write(Ext4Vol *v, u64 off, const void *buf, size_t len) {
    if (!v->dev.write) return -EROFS;
    if (v->err) return v->err;                                  /* after an error nothing more is written (e4_error) */
    if (off > v->dev.size || len > v->dev.size - off) return -EIO;
    if (v->frozen) return 0;                                    /* (the test stop point: as if the power had gone, while the machine goes on) */
    v->n_writes++;
    v->n_write_bytes += len;
    int rc = v->dev.write(v->dev.ctx, off, buf, len);
    if (rc && !v->wr_err) v->wr_err = rc;
    return rc;
}

int e4_dev_write(Ext4Vol *v, u64 off, const void *buf, size_t len) { return dev_write(v, off, buf, len); }

/* A dirty slot whose slot is wanted for another block: without a journal the block goes to its place; with one it joins the running transaction's own table
 * (ext4_journal.c), and nothing of it reaches the disk before the transaction is committed. */
void e4_slot_writeback(Ext4Vol *v, Ext4Slot *s) {
    if (!s->dirty) return;
    s->dirty = false;
    if (v->ndirty) v->ndirty--;
    if (v->err) {                                               /* after an error the changes in the cache go nowhere (e4_error) */
        s->blk = ~0ull;
        return;
    }
    if (v->jnl) {
        e4j_put(v, s->blk, s->buf);                             /* the buffer is the transaction's now; the slot gets a new one */
        s->buf = NULL;
        s->blk = ~0ull;
        return;
    }
    dev_write(v, s->blk << v->bshift, s->buf, v->bsize);       /* an error is kept in v->wr_err: the unmount does not call the volume clean */
}

static int sb_write(Ext4Vol *v);
static int dev_flush(Ext4Vol *v);
int e4_dev_flush(Ext4Vol *v) { return dev_flush(v); }

/* Without a journal, the first change after a sync: the superblock says "not clean" on the disk before anything else of the change can get there (a dirty block is
 * written back no earlier than when its slot is wanted, which is after this). ext4_sync() makes it clean again once everything is written. So a crash between two
 * syncs is seen by the next mount and by e2fsck, and a volume that was synced and then left alone (a shutdown that syncs but does not unmount) is clean. With a
 * journal nothing changes here: the volume says needs_recovery from the mount to the unmount, and every change is in a transaction. */
static int mark_in_use(Ext4Vol *v) {
    if (v->err) return v->err;
    if (v->jnl || !(v->state & 1)) return v->wr_err;
    v->state &= ~1u;
    int rc = sb_write(v);
    if (!rc) rc = dev_flush(v);
    return rc;
}

static void slot_dirty(Ext4Vol *v, Ext4Slot *s) {
    if (!s->dirty) v->ndirty++;
    s->dirty = true;
    v->nchange++;
}

/* The writer's own error state (the review of 2026-12-01, F10). Damage the writer notices (a block freed that was free, a bitmap that contradicts its descriptor,
 * an inode that cannot be freed or written) and every operation that fails after its first change end here: the first error is kept, the volume is marked with errors
 * on the disk (s_state bit 1: the next mount refuses to write it, e2fsck checks it), and nothing more is changed or written. With a journal the running transaction
 * is abandoned (e4j_abort): the disk keeps the state of the last commit, which is consistent, so an operation that failed halfway is undone as a whole, with the
 * others since that commit (what a crash would cost). Without one the superblock also says "not clean": what reached the disk stays for e2fsck -fy. */
void e4_error(Ext4Vol *v, int rc, const char *what) {
    if (v->err || !v->rw) return;
    v->err = rc < 0 ? rc : -EIO;
    E4_LOG("%s (%d): the volume needs e2fsck; it is marked with errors and nothing more is written to it%s", what, rc,
           v->jnl ? " (the changes since the last commit are dropped)" : "");
    v->state |= 2u;
    if (v->jnl) {
        e4j_abort(v);
        return;
    }
    v->state &= ~1u;
    e4_sb_update(v);
    if (!v->frozen && v->dev.write(v->dev.ctx, 1024, v->sb, 1024) == 0 && v->dev.flush) v->dev.flush(v->dev.ctx);
}

/* A metadata block to change: the cached copy, marked dirty. Valid until the next block is asked for (the reader's rule). */
static int bget_w(Ext4Vol *v, u64 blk, u8 **out) {
    int rc = mark_in_use(v);
    if (rc) return rc;
    const u8 *p;
    rc = e4_bget(v, blk, &p);
    if (rc) return rc;
    slot_dirty(v, &v->slots[blk & (v->nslots - 1)]);
    *out = (u8 *)p;
    return 0;
}

/* A block that was just allocated for metadata: zeros in the cache, nothing read. */
static int bnew(Ext4Vol *v, u64 blk, u8 **out) {
    int rc = mark_in_use(v);
    if (rc) return rc;
    if (!e4_blk_ok(v, blk)) return -EIO;
    Ext4Slot *s = &v->slots[blk & (v->nslots - 1)];
    if (!(s->buf && s->blk == blk)) {
        if (s->dirty) e4_slot_writeback(v, s);
        if (v->jnl) e4j_drop(v, blk);                           /* (a block of the transaction that comes back new: its old copy is nothing) */
        if (!s->buf) {
            s->buf = E4_ALLOC(v->bsize);
            if (!s->buf) return -ENOMEM;
        }
        s->blk = blk;
    }
    memset(s->buf, 0, v->bsize);
    s->ok = 0;
    slot_dirty(v, s);
    *out = s->buf;
    return 0;
}

/* A freed block leaves the cache (and the running transaction): its old content must never be written over whatever the block becomes next. */
static void cache_forget(Ext4Vol *v, u64 blk) {
    Ext4Slot *s = &v->slots[blk & (v->nslots - 1)];
    if (s->buf && s->blk == blk) {
        s->blk = ~0ull;
        if (s->dirty && v->ndirty) v->ndirty--;
        s->dirty = false;
    }
    if (v->jnl) e4j_drop(v, blk);
}

static void touch(Ext4Vol *v, u32 ino) {
    for (u32 i = 0; i < v->ntouched && i < 16; i++) if (v->touched[i] == ino) return;
    if (v->ntouched < 16) v->touched[v->ntouched] = ino;
    if (v->ntouched < 17) v->ntouched++;                        /* 17: more than the list holds, the caller refreshes everything */
}

/* ---------------------------------------------------------------------------------------------- checksums */

/* crc16 (polynomial 0x8005, reflected, no final inversion): the group descriptors of gdt_csum (uninit_bg) without metadata_csum. */
static u32 crc16(u32 crc, const u8 *p, size_t n) {
    while (n--) {
        crc ^= *p++;
        for (int k = 0; k < 8; k++) crc = (crc & 1) ? (crc >> 1) ^ 0xA001u : crc >> 1;
    }
    return crc & 0xFFFF;
}

/* The seed of an inode's own checksums: crc32c of the volume's seed, the inode number and its generation. */
static u32 ino_seed(const Ext4Vol *v, u32 ino, u32 gen) {
    u8 b[4];
    e4_st32(b, ino);
    u32 c = e4_crc32c(v->csum_seed, b, 4);
    e4_st32(b, gen);
    return e4_crc32c(c, b, 4);
}

static void sb_csum(Ext4Vol *v) {
    if (v->csum) e4_st32(v->sb + 0x3FC, e4_crc32c(~0u, v->sb, 0x3FC));
}

static void gd_csum(Ext4Vol *v, u32 g, u8 *d) {
    u8 b[4];
    e4_st32(b, g);
    if (v->csum) {                                             /* crc32c(seed, group, the descriptor with its checksum as zeros), the low 16 bits */
        static const u8 z[2];
        u32 c = e4_crc32c(v->csum_seed, b, 4);
        c = e4_crc32c(c, d, 0x1E);
        c = e4_crc32c(c, z, 2);
        if (v->desc_size > 0x20) c = e4_crc32c(c, d + 0x20, v->desc_size - 0x20);
        e4_st16(d + 0x1E, c & 0xFFFF);
    } else if (v->gdt_csum) {                                  /* crc16(uuid, group, the descriptor without its checksum) */
        u32 c = crc16(0xFFFF, v->uuid, 16);
        c = crc16(c, b, 4);
        c = crc16(c, d, 0x1E);
        if (v->desc_size > 0x20) c = crc16(c, d + 0x20, v->desc_size - 0x20);
        e4_st16(d + 0x1E, c);
    }
}

static void inode_csum(Ext4Vol *v, u32 ino, u8 *raw) {
    if (!v->csum) return;
    u32 isz = v->inode_size, extra = isz > 128 ? e4_le16(raw + 0x80) : 0;
    bool hi = isz > 128 && 128 + extra >= 0x84;
    e4_st16(raw + 0x7C, 0);
    if (hi) e4_st16(raw + 0x82, 0);
    u32 c = e4_crc32c(ino_seed(v, ino, e4_le32(raw + 0x64)), raw, isz);
    e4_st16(raw + 0x7C, c & 0xFFFF);
    if (hi) e4_st16(raw + 0x82, c >> 16);
}

/* An extent block: the checksum follows the eh_max entries. */
static void ext_csum(const Ext4File *f, u8 *b) {
    Ext4Vol *v = f->v;
    if (!v->csum) return;
    u32 off = 12 + 12 * e4_le16(b + 4);
    if (off + 4 > v->bsize) return;
    e4_st32(b + off, e4_crc32c(ino_seed(v, f->ino, f->generation), b, off));
}

/* A directory block that holds entries: the last 12 bytes are a tail (inode 0, rec_len 12, name length 0, type 0xDE, crc32c of everything before it). */
static void dirblk_csum(const Ext4File *d, u8 *b) {
    Ext4Vol *v = d->v;
    if (!v->csum) return;
    u8 *t = b + v->bsize - 12;
    e4_st32(t, 0);
    e4_st16(t + 4, 12);
    t[6] = 0;
    t[7] = 0xDE;
    e4_st32(t + 8, e4_crc32c(ino_seed(v, d->ino, d->generation), b, v->bsize - 12));
}

/* A hash-tree node (the root or an interior node): after its `limit` slots, 8 bytes: a zero word and the crc32c of the header, the slots in use and that tail with its
 * checksum field as zeros. */
static void dx_csum(const Ext4File *d, u8 *b, u32 coff) {
    Ext4Vol *v = d->v;
    if (!v->csum) return;
    u32 limit = e4_le16(b + coff), count = e4_le16(b + coff + 2), t = coff + 8 * limit;
    if (t + 8 > v->bsize || count > limit) return;
    e4_st32(b + t, 0);
    e4_st32(b + t + 4, 0);
    u32 c = e4_crc32c(ino_seed(v, d->ino, d->generation), b, coff + 8 * count);
    e4_st32(b + t + 4, e4_crc32c(c, b + t, 8));
}

/* ---------------------------------------------------------------------------------------------- the superblock */

void e4_sb_update(Ext4Vol *v) {
    u8 *sb = v->sb;
    e4_st32(sb + 0x30, (u32)v->now_sec);                       /* s_wtime */
    e4_st32(sb + 0x0C, (u32)v->free_blocks);
    if (v->incompat & E4_INCOMPAT_64BIT) e4_st32(sb + 0x158, (u32)(v->free_blocks >> 32));
    e4_st32(sb + 0x10, (u32)v->free_inodes);
    e4_st16(sb + 0x3A, v->state);
    e4_st32(sb + 0x60, v->incompat);                            /* (needs_recovery comes and goes with a journaled mount) */
    e4_st32(sb + 0xE8, v->last_orphan);                         /* s_last_orphan */
    sb_csum(v);
}

/* The superblock straight to the disk: the mount and the unmount, and every sync of a volume without a journal (a journaled one writes it in its transactions). */
static int sb_write(Ext4Vol *v) {
    e4_sb_update(v);
    cache_forget(v, 1024 >> v->bshift);                         /* (nothing reads the superblock's block through the cache; to be sure) */
    return dev_write(v, 1024, v->sb, 1024);
}

/* The device's own cache to the medium; left out when nothing was written since the last flush (an fsync of a file whose changes are committed already costs
 * nothing then). */
static int dev_flush(Ext4Vol *v) {
    if (v->frozen || v->n_writes == v->flushed_writes) return 0;
    u64 w = v->n_writes;
    int rc = v->dev.flush ? v->dev.flush(v->dev.ctx) : 0;
    if (rc && !v->wr_err) v->wr_err = rc;
    if (!rc) v->flushed_writes = w;
    return rc;
}

/* ---------------------------------------------------------------------------------------------- group descriptors */

typedef struct { u64 bb, ib, it; u32 free_b, free_i, dirs, flags, unused; } Gd;

static u64 gd_blk(const Ext4Vol *v, u32 g) {
    u32 meta = g / v->dpb;
    if (!(v->incompat & E4_INCOMPAT_META_BG) || meta < v->first_meta_bg) return (u64)v->first_data_block + 1 + meta;
    u64 first = (u64)meta * v->dpb;
    return (u64)v->first_data_block + first * v->bpg + (e4_has_super(v, (u32)first) ? 1 : 0);
}

static void gd_decode(const Ext4Vol *v, const u8 *d, Gd *o) {
    bool w = v->desc_size >= 64;
    o->bb = e4_le32(d + 0x00) | (w ? (u64)e4_le32(d + 0x20) << 32 : 0);
    o->ib = e4_le32(d + 0x04) | (w ? (u64)e4_le32(d + 0x24) << 32 : 0);
    o->it = e4_le32(d + 0x08) | (w ? (u64)e4_le32(d + 0x28) << 32 : 0);
    o->free_b = e4_le16(d + 0x0C) | (w ? (u32)e4_le16(d + 0x2C) << 16 : 0);
    o->free_i = e4_le16(d + 0x0E) | (w ? (u32)e4_le16(d + 0x2E) << 16 : 0);
    o->dirs = e4_le16(d + 0x10) | (w ? (u32)e4_le16(d + 0x30) << 16 : 0);
    o->flags = e4_le16(d + 0x12);
    o->unused = e4_le16(d + 0x1C) | (w ? (u32)e4_le16(d + 0x32) << 16 : 0);
}

static int gd_read(Ext4Vol *v, u32 g, Gd *o) {
    if (g >= v->ngroups) return -EIO;
    const u8 *p;
    int rc = e4_bget(v, gd_blk(v, g), &p);
    if (rc) return rc;
    gd_decode(v, p + (u64)(g % v->dpb) * v->desc_size, o);
    return 0;
}

static void gd_put16(const Ext4Vol *v, u8 *d, u32 lo, u32 hi, u32 x) {
    e4_st16(d + lo, x & 0xFFFF);
    if (v->desc_size >= 64) e4_st16(d + hi, x >> 16);
}

/* Changes group g's descriptor: the counts, the flags, a bitmap's checksum; then its own checksum. */
static int gd_update(Ext4Vol *v, u32 g, const Gd *n, int bitmap_kind, u32 bitmap_csum) {
    u8 *p;
    int rc = bget_w(v, gd_blk(v, g), &p);
    if (rc) return rc;
    u8 *d = p + (u64)(g % v->dpb) * v->desc_size;
    gd_put16(v, d, 0x0C, 0x2C, n->free_b);
    gd_put16(v, d, 0x0E, 0x2E, n->free_i);
    gd_put16(v, d, 0x10, 0x30, n->dirs);
    e4_st16(d + 0x12, n->flags);
    gd_put16(v, d, 0x1C, 0x32, n->unused);
    if (v->csum && bitmap_kind == 1) {                        /* the block bitmap's checksum: 0x18, and its high half at 0x38 when the descriptor is that long */
        e4_st16(d + 0x18, bitmap_csum & 0xFFFF);
        if (v->desc_size >= 0x3A) e4_st16(d + 0x38, bitmap_csum >> 16);
    } else if (v->csum && bitmap_kind == 2) {                 /* the inode bitmap's: 0x1A and 0x3A */
        e4_st16(d + 0x1A, bitmap_csum & 0xFFFF);
        if (v->desc_size >= 0x3C) e4_st16(d + 0x3A, bitmap_csum >> 16);
    }
    gd_csum(v, g, d);
    return 0;
}

/* ---------------------------------------------------------------------------------------------- bitmaps */

static u64 grp_first(const Ext4Vol *v, u32 g) { return (u64)v->first_data_block + (u64)g * v->bpg; }
static u32 grp_nblocks(const Ext4Vol *v, u32 g) {
    u64 s = grp_first(v, g), e = s + v->bpg;
    if (e > v->blocks) e = v->blocks;
    return (u32)(e - s);
}
static bool bit_get(const u8 *b, u32 i) { return (b[i >> 3] >> (i & 7)) & 1; }
static void bit_set(u8 *b, u32 i) { b[i >> 3] |= (u8)(1u << (i & 7)); }
static void bit_clr(u8 *b, u32 i) { b[i >> 3] &= (u8)~(1u << (i & 7)); }
static bool flags_valid(const Ext4Vol *v) { return v->csum || v->gdt_csum; }    /* the UNINIT flags mean something only with one of the descriptor checksums */

static u32 bitmap_csum(const Ext4Vol *v, const u8 *b, bool inodes) {
    return e4_crc32c(v->csum_seed, b, (inodes ? v->ipg : v->bpg) / 8);
}

/* The blocks of group g that the file system itself uses, as bits in bm: the superblock copy, the old-style descriptor table and its reserved growth (resize_inode), a
 * meta_bg descriptor block, and every group's bitmaps and inode table that happen to lie in this group (flex_bg puts them together in the first group of a flex group).
 * What a block bitmap that was never initialised (BLOCK_UNINIT) stands for. */
static void group_meta_mark(const Ext4Vol *v, u32 g, u8 *bm) {
    u64 s = grp_first(v, g), n = grp_nblocks(v, g);
    #define MARK(b) do { u64 _b = (b); if (_b >= s && _b - s < n) bit_set(bm, (u32)(_b - s)); } while (0)
    if (e4_has_super(v, g)) {
        MARK(s);
        bool metabg = v->incompat & E4_INCOMPAT_META_BG;
        u64 old = metabg ? v->first_meta_bg : (v->ngroups + v->dpb - 1) / v->dpb;
        u64 resv = e4_le16(v->sb + 0xCE);
        for (u64 k = 0; k < old + resv; k++) MARK(s + 1 + k);
    }
    if (v->incompat & E4_INCOMPAT_META_BG) {
        u32 mg = g / v->dpb, r = g % v->dpb;
        if (mg >= v->first_meta_bg && (r == 0 || r == 1 || r == v->dpb - 1)) MARK(s + (e4_has_super(v, g) ? 1 : 0));
    }
    for (u32 o = 0; o < v->ngroups; o++) {
        Gd gd;
        const u8 *p;
        if (e4_bget((Ext4Vol *)v, gd_blk(v, o), &p)) continue;
        gd_decode(v, p + (u64)(o % v->dpb) * v->desc_size, &gd);
        MARK(gd.bb);
        MARK(gd.ib);
        for (u32 k = 0; k < v->itb; k++) MARK(gd.it + k);
    }
    #undef MARK
}

/* Has this mount changed blk without it reaching its place yet (a dirty slot, or the running transaction's own table)? Its checksum is the writer's then. */
static bool blk_changed(Ext4Vol *v, u64 blk) {
    const Ext4Slot *s = &v->slots[blk & (v->nslots - 1)];
    if (s->buf && s->blk == blk && s->dirty) return true;
    return e4j_running_has(v, blk);
}

/* Group g's block bitmap (inodes: its inode bitmap) to change. One that was never initialised is made now: the inode bitmap all free, the block bitmap with the
 * group's own structures marked; the bits past the group's end are set (the padding e2fsck expects). A block bitmap made this way must agree with the descriptor's
 * free count, or the group is left alone for good (logged once). */
static int bitmap_w(Ext4Vol *v, u32 g, bool inodes, u8 **out) {
    Gd gd;
    int rc = gd_read(v, g, &gd);
    if (rc) return rc;
    u64 blk = inodes ? gd.ib : gd.bb;
    if (!e4_blk_ok(v, blk)) return -EIO;
    u32 flag = inodes ? BG_INODE_UNINIT : BG_BLOCK_UNINIT;
    if (flags_valid(v) && (gd.flags & flag)) {
        u8 *bm = E4_ZALLOC(v->bsize);
        if (!bm) return -ENOMEM;
        u32 n = inodes ? v->ipg : grp_nblocks(v, g);
        for (u32 i = n; i < 8 * v->bsize; i++) bit_set(bm, i);
        if (!inodes) {
            group_meta_mark(v, g, bm);
            u32 used = 0;
            for (u32 i = 0; i < n; i++) used += bit_get(bm, i);
            if (n - used != gd.free_b) {
                E4_LOG("block group %u: its uninitialised block bitmap would say %u free blocks, its descriptor says %u; nothing is allocated in it", g, n - used, gd.free_b);
                v->gstate[g] = 1;
                E4_FREE(bm);
                e4_error(v, -EIO, "a block group's descriptor and its uninitialised bitmap disagree");
                return -EIO;
            }
        }
        u8 *p;
        rc = bnew(v, blk, &p);
        if (!rc) memcpy(p, bm, v->bsize);
        u32 c = bitmap_csum(v, bm, inodes);
        E4_FREE(bm);
        if (rc) return rc;
        gd.flags &= ~flag;
        rc = gd_update(v, g, &gd, inodes ? 2 : 1, c);
        if (rc) return rc;
    } else if (v->csum && !blk_changed(v, blk)) {              /* metadata_csum (F11): a bitmap as it is on the disk must match the checksum its descriptor keeps */
        const u8 *p;
        rc = e4_bget(v, gd_blk(v, g), &p);
        if (rc) return rc;
        const u8 *d = p + (u64)(g % v->dpb) * v->desc_size;
        u32 lo = inodes ? 0x1A : 0x18, hi = inodes ? 0x3A : 0x38;
        bool wide = v->desc_size >= hi + 2;
        u32 want = e4_le16(d + lo) | (wide ? (u32)e4_le16(d + hi) << 16 : 0);
        rc = e4_bget(v, blk, &p);
        if (rc) return rc;
        u32 c = bitmap_csum(v, p, inodes);
        if ((wide ? c : (c & 0xFFFF)) != want) {
            E4_LOG("the %s bitmap of group %u fails its checksum (metadata_csum)", inodes ? "inode" : "block", g);
            e4_error(v, -EIO, "a bitmap failed its checksum");
            return -EIO;
        }
    }
    return bget_w(v, blk, out);
}

/* After a bitmap changed: its checksum into the descriptor along with the new counts. bm is the bitmap (still valid: nothing was read since). */
static int bitmap_done(Ext4Vol *v, u32 g, const u8 *bm, bool inodes, const Gd *gd) {
    u32 c = v->csum ? bitmap_csum(v, bm, inodes) : 0;
    return gd_update(v, g, gd, inodes ? 2 : 1, c);
}

/* ---------------------------------------------------------------------------------------------- blocks */

/* Up to `want` free blocks in a row, as close after `goal` as there are: the first free block at or after the goal in its group, then the following groups. */
static int alloc_blocks(Ext4Vol *v, u64 goal, u32 want, u64 *start, u32 *got) {
    if (!want) return -EINVAL;
    if (v->free_blocks == 0) return -ENOSPC;
    if (goal < v->first_data_block || goal >= v->blocks) goal = v->first_data_block;
    u32 g0 = (u32)((goal - v->first_data_block) / v->bpg);
    for (u32 k = 0; k <= v->ngroups; k++) {
        u32 g = (g0 + k) % v->ngroups;
        if (v->gstate[g]) continue;
        Gd gd;
        int rc = gd_read(v, g, &gd);
        if (rc) return rc;
        if (gd.free_b == 0) continue;
        u8 *bm;
        rc = bitmap_w(v, g, false, &bm);
        if (rc == -ENOSPC) continue;
        if (rc) return rc;
        rc = gd_read(v, g, &gd);                                /* (the flags may have changed) */
        if (rc) return rc;
        rc = bitmap_w(v, g, false, &bm);
        if (rc) return rc;
        u32 n = grp_nblocks(v, g), from = (k == 0) ? (u32)(goal - grp_first(v, g)) : 0, bit = n;
        bool seen_busy = false;
        u64 base = grp_first(v, g);
        for (int pass = 0; pass < 2 && bit == n; pass++) {
            u32 lo = pass ? 0 : from, hi = pass ? from : n;
            for (u32 i = lo; i < hi; i++) {
                if (!(i & 7) && bm[i >> 3] == 0xFF && i + 8 <= hi) { i += 7; continue; }
                if (bit_get(bm, i)) continue;
                u64 end = v->jnl ? e4j_busy_end(v, base + i) : base + i;
                if (end != base + i) {                          /* freed in the running transaction: not before its commit (ordered mode) */
                    seen_busy = true;
                    u64 skip = end - base;
                    i = (skip >= hi ? hi : (u32)skip) - 1;
                    continue;
                }
                bit = i;
                break;
            }
        }
        if (bit == n) {
            if (seen_busy) continue;                            /* only blocks that wait for the commit: another group */
            E4_LOG("block group %u: its descriptor counts %u free blocks but its bitmap has none; nothing more is allocated in it", g, gd.free_b);
            v->gstate[g] = 1;                                   /* the descriptor said there was room, the bitmap says not: believe neither again */
            e4_error(v, -EIO, "a block group's descriptor and bitmap disagree");
            return -EIO;
        }
        u32 len = 0;
        while (len < want && bit + len < n && !bit_get(bm, bit + len) && (!v->jnl || e4j_busy_end(v, base + bit + len) == base + bit + len)) {
            bit_set(bm, bit + len);
            len++;
        }
        gd.free_b = gd.free_b >= len ? gd.free_b - len : 0;
        rc = bitmap_done(v, g, bm, false, &gd);
        if (rc) { e4_error(v, rc, "a bitmap changed and its group descriptor could not follow"); return rc; }      /* (the review's F11: the bits are set) */
        v->free_blocks = v->free_blocks >= len ? v->free_blocks - len : 0;
        *start = grp_first(v, g) + bit;
        *got = len;
        return 0;
    }
    return -ENOSPC;
}

static int free_blocks_do(Ext4Vol *v, u64 start, u64 len) {
    int err = 0;
    while (len) {
        if (start < v->first_data_block || start >= v->blocks) return -EIO;
        u32 g = (u32)((start - v->first_data_block) / v->bpg), bit = (u32)((start - v->first_data_block) % v->bpg), n = grp_nblocks(v, g) - bit;
        if (n > len) n = (u32)len;
        u8 *bm;
        int rc = bitmap_w(v, g, false, &bm);
        if (rc) return rc;
        u32 freed = 0;
        for (u32 i = 0; i < n; i++) {
            if (bit_get(bm, bit + i)) { bit_clr(bm, bit + i); freed++; }
            else err = -EIO;                                    /* freeing a free block: the volume disagrees with itself (e2fsck will say) */
        }
        Gd gd;
        rc = gd_read(v, g, &gd);
        if (!rc) rc = bitmap_w(v, g, false, &bm);              /* (the descriptor's block may have taken the bitmap's slot) */
        if (rc) { e4_error(v, rc, "a bitmap changed and its group descriptor could not follow"); return rc; }
        gd.free_b += freed;
        rc = bitmap_done(v, g, bm, false, &gd);
        if (rc) { e4_error(v, rc, "a bitmap changed and its group descriptor could not follow"); return rc; }
        v->free_blocks += freed;
        for (u32 i = 0; i < n; i++) {
            cache_forget(v, start + i);
            if (v->jnl && (rc = e4j_forget(v, start + i))) return rc;    /* (a copy in the journal's log: busy until the checkpoint) */
        }
        if (v->jnl && (rc = e4j_busy_add(v, start, n))) return rc;     /* free on the disk once the transaction commits; until then nobody else's */
        start += n;
        len -= n;
    }
    if (err) {
        e4_error(v, -EIO, "a block that was freed was not in use");
        return -EIO;
    }
    return 0;
}

/* Blocks back to the volume. They no longer belong to anything when this is called, so a failure leaves them allocated to nobody: the volume is marked (some callers,
 * the repacking of an extent tree among them, have nothing to undo and go on). */
static int free_blocks(Ext4Vol *v, u64 start, u64 len) {
    int rc = free_blocks_do(v, start, len);
    if (rc) e4_error(v, rc, "blocks could not be freed");
    return rc;
}

/* ---------------------------------------------------------------------------------------------- inodes: allocation */

/* A free inode: for a directory, a group with more free inodes and blocks than the average (directories spread over the volume); for anything else, the parent's
 * group first. The lowest free inode of the group is taken, so that no slot of an inode table beyond the part in use is exposed without being written. */
static int alloc_inode(Ext4Vol *v, u32 pgroup, bool dir, u32 *ino_out) {
    if (v->free_inodes == 0) return -ENOSPC;
    u32 start = pgroup < v->ngroups ? pgroup : 0;
    if (dir && v->ngroups > 1) {
        u64 avg_i = v->free_inodes / v->ngroups, avg_b = v->free_blocks / v->ngroups;
        u32 pick = ~0u;
        for (u32 k = 0; k < v->ngroups && pick == ~0u; k++) {
            u32 g = (v->dir_rotor + k) % v->ngroups;
            Gd gd;
            if (gd_read(v, g, &gd) || v->gstate[g]) continue;
            if (gd.free_i && gd.free_i >= avg_i && gd.free_b >= avg_b) pick = g;
        }
        if (pick != ~0u) {
            start = pick;
            v->dir_rotor = pick + 1;
        }
    }
    for (u32 k = 0; k < v->ngroups; k++) {
        u32 g = (start + k) % v->ngroups;
        Gd gd;
        int rc = gd_read(v, g, &gd);
        if (rc) return rc;
        if (gd.free_i == 0) continue;
        u8 *bm;
        rc = bitmap_w(v, g, true, &bm);
        if (rc) return rc;
        u32 first = g == 0 ? v->first_ino - 1 : 0, idx = v->ipg;
        for (u32 i = first; i < v->ipg; i++) if (!bit_get(bm, i)) { idx = i; break; }
        if (idx == v->ipg) continue;
        bit_set(bm, idx);
        rc = gd_read(v, g, &gd);
        if (!rc) rc = bitmap_w(v, g, true, &bm);
        if (rc) { e4_error(v, rc, "a bitmap changed and its group descriptor could not follow"); return rc; }
        gd.free_i--;
        if (dir) gd.dirs++;
        if (flags_valid(v) && idx >= v->ipg - gd.unused) gd.unused = v->ipg - idx - 1;     /* the part of the table in use now reaches this inode */
        rc = bitmap_done(v, g, bm, true, &gd);
        if (rc) { e4_error(v, rc, "a bitmap changed and its group descriptor could not follow"); return rc; }
        v->free_inodes--;
        *ino_out = g * v->ipg + idx + 1;
        return 0;
    }
    return -ENOSPC;
}

static int free_inode_bit(Ext4Vol *v, u32 ino, bool dir) {
    u32 g = (ino - 1) / v->ipg, idx = (ino - 1) % v->ipg;
    u8 *bm;
    int rc = bitmap_w(v, g, true, &bm);
    if (rc) return rc;
    bool was = bit_get(bm, idx);
    bit_clr(bm, idx);
    Gd gd;
    rc = gd_read(v, g, &gd);
    if (!rc) rc = bitmap_w(v, g, true, &bm);
    if (rc) { e4_error(v, rc, "a bitmap changed and its group descriptor could not follow"); return rc; }
    if (was) {
        gd.free_i++;
        if (dir && gd.dirs) gd.dirs--;
        v->free_inodes++;
    }
    rc = bitmap_done(v, g, bm, true, &gd);
    if (rc) { e4_error(v, rc, "a bitmap changed and its group descriptor could not follow"); return rc; }
    return 0;
}

/* ---------------------------------------------------------------------------------------------- inodes: writing */

static int inode_ptr_w(Ext4Vol *v, u32 ino, u8 **raw) {
    if (ino == 0 || ino > v->inodes) return -EIO;
    Gd gd;
    int rc = gd_read(v, (ino - 1) / v->ipg, &gd);
    if (rc) return rc;
    if (gd.it < v->first_data_block || gd.it > v->blocks || v->itb > v->blocks - gd.it) return -EIO;
    u64 byte = (u64)((ino - 1) % v->ipg) * v->inode_size;
    u8 *p;
    rc = bget_w(v, gd.it + (byte >> v->bshift), &p);
    if (rc) return rc;
    *raw = p + (byte & (v->bsize - 1));
    return 0;
}

static void time_put(u8 *raw, u32 off, u32 xoff, u32 extra, s64 sec, u32 ns) {
    e4_st32(raw + off, (u32)sec);
    if (128 + extra >= xoff + 4) {
        u32 epoch = (u32)(((u64)(sec - (s64)(s32)(u32)sec) >> 32) & 3);      /* the seconds above the signed 32 bits: 0 to 3 epochs of 2^32 */
        e4_st32(raw + xoff, (ns << 2) | epoch);
    }
}

/* The fields this driver keeps in an Ext4File go back into the inode; everything else of it (extended attributes in its body, i_file_acl, the project id ...) stays as
 * it is on the disk. */
int ext4_inode_flush(Ext4File *f) {
    Ext4Vol *v = f->v;
    if (!v->rw) return -EROFS;
    if (v->err) return v->err;
    u8 *raw;
    int rc = inode_ptr_w(v, f->ino, &raw);
    if (rc) {                                                   /* what changed in memory cannot reach the inode: never forgotten quietly (the review's F9) */
        e4_error(v, rc, "an inode could not be written");
        return rc;
    }
    u32 extra = v->inode_size > 128 ? e4_le16(raw + 0x80) : 0;
    u64 b = f->blocks512;
    if ((v->ro_compat & E4_RO_HUGE_FILE) && (f->flags & E4_FL_HUGE_FILE)) b /= v->bsize / 512;    /* this inode counts in file system blocks */
    bool data = e4_le16(raw + 0x00) != f->mode || e4_le32(raw + 0x04) != (u32)f->size || e4_le32(raw + 0x6C) != (u32)(f->size >> 32) ||   /* what fdatasync */
                e4_le16(raw + 0x1A) != (f->nlink > 0xFFFF ? 0xFFFF : f->nlink) || e4_le32(raw + 0x1C) != (u32)b || e4_le32(raw + 0x20) != f->flags ||   /* needs: */
                memcmp(raw + 0x28, f->iblock, 60) != 0;          /* the file there, its size and its blocks (not its times) */
    if (v->jnl) {
        f->mtid = e4j_tid(v) + 1;
        if (data) f->dtid = f->mtid;
    }
    e4_st16(raw + 0x00, f->mode);
    e4_st16(raw + 0x02, f->uid & 0xFFFF);
    e4_st16(raw + 0x78, f->uid >> 16);
    e4_st16(raw + 0x18, f->gid & 0xFFFF);
    e4_st16(raw + 0x7A, f->gid >> 16);
    e4_st32(raw + 0x04, (u32)f->size);
    e4_st32(raw + 0x6C, (u32)(f->size >> 32));
    e4_st16(raw + 0x1A, f->nlink > 0xFFFF ? 0xFFFF : f->nlink);
    e4_st32(raw + 0x1C, (u32)b);
    e4_st16(raw + 0x74, (u32)(b >> 32) & 0xFFFF);
    e4_st32(raw + 0x20, f->flags);
    memcpy(raw + 0x28, f->iblock, 60);
    time_put(raw, 0x08, 0x8C, extra, f->atime, f->atime_ns);
    time_put(raw, 0x0C, 0x84, extra, f->ctime, f->ctime_ns);
    time_put(raw, 0x10, 0x88, extra, f->mtime, f->mtime_ns);
    if (128 + extra >= 0x94 + 4) time_put(raw, 0x90, 0x94, extra, f->crtime, f->crtime_ns);
    if (f->orphan) e4_st32(raw + 0x14, f->orphan_next);        /* i_dtime: on the orphan list it names the next orphan */
    else if (f->nlink == 0) e4_st32(raw + 0x14, v->now_sec ? (u32)v->now_sec : 1);   /* a freed inode says when */
    inode_csum(v, f->ino, raw);
    f->idirty = false;
    touch(v, f->ino);
    return 0;
}

static void stamp(Ext4Vol *v, s64 *sec, u32 *ns) { *sec = (s64)v->now_sec; *ns = v->now_ns; }

/* A new inode, all of it written (a slot of the inode table may hold anything), opened (the registry's reference is the caller's). */
static int new_inode(Ext4File *dir, u32 mode, u32 uid, u32 gid, Ext4File **out) {
    Ext4Vol *v = dir->v;
    u32 ino;
    int rc = alloc_inode(v, (dir->ino - 1) / v->ipg, (mode & E4_S_IFMT) == E4_S_IFDIR, &ino);
    if (rc) return rc;
    u8 *raw;
    rc = inode_ptr_w(v, ino, &raw);
    if (rc) { free_inode_bit(v, ino, (mode & E4_S_IFMT) == E4_S_IFDIR); return rc; }
    memset(raw, 0, v->inode_size);
    u32 extra = 0;
    if (v->inode_size > 128) {
        extra = e4_le16(v->sb + 0x15E);                         /* s_want_extra_isize */
        if (!extra || extra & 3 || 128 + extra > v->inode_size) extra = v->inode_size >= 160 ? 32 : 0;
        e4_st16(raw + 0x80, extra);
    }
    v->gen_next = v->gen_next * 1103515245u + 12345u;
    u32 gen = v->gen_next ^ ino;
    e4_st32(raw + 0x64, gen);
    e4_st16(raw + 0x00, mode);
    e4_st16(raw + 0x02, uid & 0xFFFF);
    e4_st16(raw + 0x78, uid >> 16);
    e4_st16(raw + 0x18, gid & 0xFFFF);
    e4_st16(raw + 0x7A, gid >> 16);
    u32 t = mode & E4_S_IFMT;
    if (t == E4_S_IFREG || t == E4_S_IFDIR) {                   /* an empty extent tree in i_block */
        e4_st32(raw + 0x20, E4_FL_EXTENTS);
        e4_st16(raw + 0x28, E4_EXT_MAGIC);
        e4_st16(raw + 0x2A, 0);
        e4_st16(raw + 0x2C, 4);
        e4_st16(raw + 0x2E, 0);
    }
    for (int k = 0; k < 4; k++) {
        static const u16 offs[4][2] = { { 0x08, 0x8C }, { 0x0C, 0x84 }, { 0x10, 0x88 }, { 0x90, 0x94 } };
        if (k == 3 && 128 + extra < 0x98) break;
        time_put(raw, offs[k][0], offs[k][1], extra, (s64)v->now_sec, v->now_ns);
    }
    inode_csum(v, ino, raw);
    Ext4File *f;
    rc = ext4_file_open(v, ino, &f);
    if (rc) { free_inode_bit(v, ino, t == E4_S_IFDIR); return rc; }
    f->goal = 0;
    touch(v, ino);
    *out = f;
    return 0;
}

/* ---------------------------------------------------------------------------------------------- extent trees */

/* A node of the tree as a copy: the root (i_block, 60 bytes, blk 0) or a block. The copies keep the cache's one-block-at-a-time rule out of the tree code. */
typedef struct { u64 blk; u32 at, n; } EPath;

#define EH_ENT(n)   e4_le16((n) + 2)
#define EH_MAX(n)   e4_le16((n) + 4)
#define EH_DEPTH(n) e4_le16((n) + 6)
#define EE(n, i)    ((n) + 12 + 12 * (i))

static u32 node_max(const Ext4Vol *v, bool root) { return root ? 4 : (v->bsize - 12) / 12; }

/* Is the root in i_block a header this file can walk: the magic, at most 4 entries, a depth within the format's? (The review's F4: a damaged count made the
 * truncation walk past the 60 bytes.) */
static bool root_ok(const u8 *r) {
    return e4_le16(r) == E4_EXT_MAGIC && EH_MAX(r) <= 4 && EH_ENT(r) <= EH_MAX(r) && EH_DEPTH(r) <= E4_MAX_DEPTH;
}

/* Node at path level i into buf (root: the 60 bytes of i_block), its header checked. */
static int node_load(Ext4File *f, u64 blk, u8 *buf) {
    if (blk == 0) {
        memcpy(buf, f->iblock, 60);
        return root_ok(buf) ? 0 : -EIO;
    }
    Ext4Vol *v = f->v;
    if (!e4_blk_ok(v, blk)) return -EIO;
    const u8 *p;
    int rc = e4_bget(v, blk, &p);
    if (rc) return rc;
    if (e4_le16(p) != E4_EXT_MAGIC || EH_MAX(p) > node_max(v, false) || EH_ENT(p) > EH_MAX(p)) return -EIO;
    if (!e4_ext_csum_ok(v, f->ino, f->generation, p)) return -EIO;       /* (metadata_csum: F11) */
    memcpy(buf, p, v->bsize);
    return 0;
}

static int node_store(Ext4File *f, u64 blk, u8 *buf) {
    if (blk == 0) {
        memcpy(f->iblock, buf, 60);
        f->idirty = true;
        f->mc_ok = false;
        return 0;
    }
    Ext4Vol *v = f->v;
    ext_csum(f, buf);
    u8 *p;
    int rc = bget_w(v, blk, &p);
    if (rc) return rc;
    memcpy(p, buf, v->bsize);
    f->mc_ok = false;
    return 0;
}

/* From the root down to the leaf whose range holds lblk: path[0..depth], each level's node and the entry taken (the last whose first block <= lblk, else 0). */
static int ext_path(Ext4File *f, u64 lblk, EPath *path, u32 *depth_out, u8 *buf) {
    int rc = node_load(f, 0, buf);
    if (rc) return rc;
    if (e4_le16(buf) != E4_EXT_MAGIC || EH_DEPTH(buf) > E4_MAX_DEPTH || EH_ENT(buf) > 4) return -EIO;
    u32 depth = EH_DEPTH(buf);
    path[0].blk = 0;
    for (u32 lv = 0;; lv++) {
        u32 n = EH_ENT(buf), at = 0;
        for (u32 i = 0; i < n; i++) if (e4_le32(EE(buf, i)) <= lblk) at = i;
        path[lv].at = at;
        path[lv].n = n;
        if (lv == depth) break;
        if (n == 0) return -EIO;
        u64 child = e4_le32(EE(buf, at) + 4) | (u64)e4_le16(EE(buf, at) + 8) << 32;
        rc = node_load(f, child, buf);
        if (rc) return rc;
        if (EH_DEPTH(buf) != depth - lv - 1) return -EIO;
        path[lv + 1].blk = child;
    }
    *depth_out = depth;
    return 0;
}

static void ent_put_index(u8 *e, u64 first, u64 child) {
    e4_st32(e, (u32)first);
    e4_st32(e + 4, (u32)child);
    e4_st16(e + 8, (u32)(child >> 32));
    e4_st16(e + 10, 0);
}

static void ent_put_leaf(u8 *e, u64 first, u32 len, u64 start) {
    e4_st32(e, (u32)first);
    e4_st16(e + 4, len);
    e4_st16(e + 6, (u32)(start >> 32));
    e4_st32(e + 8, (u32)start);
}

static int alloc_meta_block(Ext4File *f, u64 *blk) {
    u32 got;
    u64 goal = f->goal ? f->goal : grp_first(f->v, (f->ino - 1) / f->v->ipg);
    int rc = alloc_blocks(f->v, goal, 1, blk, &got);
    if (rc) return rc;
    f->blocks512 += f->v->bsize / 512;
    f->idirty = true;
    return 0;
}

static void free_meta_block(Ext4File *f, u64 blk) {
    free_blocks(f->v, blk, 1);
    u64 s = f->v->bsize / 512;
    f->blocks512 = f->blocks512 >= s ? f->blocks512 - s : 0;
    f->idirty = true;
}

/* The tree is one level deeper: the root's entries move into a new block, the root keeps one index entry to it. */
static int ext_grow(Ext4File *f, u8 *buf) {
    Ext4Vol *v = f->v;
    u8 root[60];
    memcpy(root, f->iblock, 60);
    if (!root_ok(root)) return -EIO;
    u32 depth = EH_DEPTH(root);
    if (depth >= E4_MAX_DEPTH) return -EFBIG;
    u64 nb;
    int rc = alloc_meta_block(f, &nb);
    if (rc) return rc;
    memset(buf, 0, v->bsize);
    memcpy(buf, root, 12 + 12 * EH_ENT(root));
    e4_st16(buf + 4, node_max(v, false));
    rc = node_store(f, nb, buf);                                /* (a fresh block: bget_w reads it first, which costs a read and nothing else) */
    if (rc) { free_meta_block(f, nb); return rc; }
    u64 first = EH_ENT(root) ? e4_le32(EE(root, 0)) : 0;
    e4_st16(root + 2, 1);
    e4_st16(root + 6, depth + 1);
    ent_put_index(EE(root, 0), first, nb);
    return node_store(f, 0, root);
}

/* Splits the full node at path level lv (lv >= 1; its parent has room): the upper entries move to a new block whose index entry goes in after lv's in the parent. When
 * the new key lies beyond everything in the node (a file growing at its end) only the last entry moves, so that sequential writes leave full nodes behind. */
static int ext_split(Ext4File *f, EPath *path, u32 lv, u64 lblk, u8 *buf, u8 *pbuf) {
    Ext4Vol *v = f->v;
    int rc = node_load(f, path[lv].blk, buf);
    if (rc) return rc;
    u32 n = EH_ENT(buf);
    if (n < 2) return -EIO;
    rc = node_load(f, path[lv - 1].blk, pbuf);                  /* the parent before anything changes (the review's F12: a read failing after the stores lost extents) */
    if (rc) return rc;
    u32 pn = EH_ENT(pbuf), at = path[lv - 1].at + 1;
    if (pn >= EH_MAX(pbuf) || at > pn) return -EIO;
    u32 k = lblk > e4_le32(EE(buf, n - 1)) ? n - 1 : n / 2;
    bool rightmost = true;                                      /* only a split at the right edge of the tree keeps every node but the last of each level full */
    for (u32 l = 0; l < lv; l++) rightmost = rightmost && path[l].at + 1 == path[l].n;
    if (k != n - 1 || !rightmost) f->reshape = true;            /* ext_repack() packs the tree again when this write is done (e2fsck asks for narrow trees) */
    u64 nb;
    rc = alloc_meta_block(f, &nb);
    if (rc) return rc;
    u8 *nbuf = E4_ZALLOC(v->bsize);
    if (!nbuf) { free_meta_block(f, nb); return -ENOMEM; }
    memcpy(nbuf, buf, 12);
    e4_st16(nbuf + 2, n - k);
    e4_st16(nbuf + 4, node_max(v, false));
    memcpy(EE(nbuf, 0), EE(buf, k), 12 * (n - k));
    u64 key = e4_le32(EE(nbuf, 0));
    rc = node_store(f, nb, nbuf);
    E4_FREE(nbuf);
    if (rc) { free_meta_block(f, nb); return rc; }
    e4_st16(buf + 2, k);
    memset(EE(buf, k), 0, 12 * (n - k));
    rc = node_store(f, path[lv].blk, buf);
    if (rc) return rc;
    memmove(EE(pbuf, at + 1), EE(pbuf, at), 12 * (pn - at));
    ent_put_index(EE(pbuf, at), key, nb);
    e4_st16(pbuf + 2, pn + 1);
    return node_store(f, path[lv - 1].blk, pbuf);
}

static int ext_repack(Ext4File *f);

/* Records that logical blocks [lblk, lblk + len) are volume blocks [start, start + len). The range must be a hole. Merges with the extent that ends right before it
 * when the volume blocks continue it too. */
static int ext_insert(Ext4File *f, u64 lblk, u64 start, u32 len) {
    Ext4Vol *v = f->v;
    if (!len || len > EXT_INIT_MAX || lblk + len > BLK_MAX + 1) return -EINVAL;
    u8 *buf = E4_ALLOC(v->bsize), *pbuf = E4_ALLOC(v->bsize);
    if (!buf || !pbuf) { E4_FREE(buf); E4_FREE(pbuf); return -ENOMEM; }
    EPath path[E4_MAX_DEPTH + 1];
    u32 depth = 0;
    int rc = -EIO;
    for (int attempt = 0; attempt < 4 * (E4_MAX_DEPTH + 2); attempt++) {
        rc = ext_path(f, lblk, path, &depth, buf);
        if (rc) break;
        u32 n = EH_ENT(buf), at = path[depth].at;
        /* the extent before: continue it? */
        if (n) {
            u8 *e = EE(buf, at);
            u64 first = e4_le32(e);
            u32 el = e4_le16(e + 4);
            u64 es = e4_le32(e + 8) | (u64)e4_le16(e + 6) << 32;
            if (first <= lblk && el <= EXT_INIT_MAX && first + el == lblk && es + el == start && el + len <= EXT_INIT_MAX) {
                e4_st16(e + 4, el + len);
                rc = node_store(f, path[depth].blk, buf);
                break;
            }
        }
        if (n < EH_MAX(buf)) {                                  /* room in the leaf: in order */
            u32 pos = 0;
            while (pos < n && e4_le32(EE(buf, pos)) < lblk) pos++;
            memmove(EE(buf, pos + 1), EE(buf, pos), 12 * (n - pos));
            ent_put_leaf(EE(buf, pos), lblk, len, start);
            e4_st16(buf + 2, n + 1);
            rc = node_store(f, path[depth].blk, buf);
            if (rc || pos) break;
            for (int lv = (int)depth - 1; lv >= 0; lv--) {      /* a new first entry: the index keys on the way down must not be above it */
                rc = node_load(f, path[lv].blk, pbuf);
                if (rc) break;
                u8 *ie = EE(pbuf, path[lv].at);
                if (e4_le32(ie) <= lblk) break;
                e4_st32(ie, (u32)lblk);
                rc = node_store(f, path[lv].blk, pbuf);
                if (rc || path[lv].at) break;
            }
            break;
        }
        /* the leaf is full: the deepest level above it with room takes a split of its full child; with none, the tree grows */
        int room = -1;
        for (int lv = (int)depth - 1; lv >= 0 && room < 0; lv--) {
            rc = node_load(f, path[lv].blk, pbuf);
            if (rc) break;
            if (EH_ENT(pbuf) < EH_MAX(pbuf)) room = lv;
        }
        if (rc) break;
        if (room < 0) rc = ext_grow(f, buf);
        else rc = ext_split(f, path, (u32)room + 1, lblk, buf, pbuf);
        if (rc) break;
        rc = -EIO;                                              /* (if the attempts run out) */
    }
    E4_FREE(buf);
    E4_FREE(pbuf);
    f->mc_ok = false;
    if (!rc && f->reshape) ext_repack(f);                      /* (its failure leaves the tree as it is: valid, only less packed) */
    return rc;
}

/* Frees every block of the subtree under node `blk` (a copy in buf at depth d) from logical block `from` on, and the nodes that become empty. *empty: nothing is left in
 * it. Recursion is bounded by the depth (at most E4_MAX_DEPTH, checked on the way down). */
static int ext_cut(Ext4File *f, u64 blk, u32 d, u64 from, bool *empty) {
    Ext4Vol *v = f->v;
    u8 *buf = E4_ALLOC(blk ? v->bsize : 60);
    if (!buf) return -ENOMEM;
    int rc = node_load(f, blk, buf);
    if (!rc && EH_DEPTH(buf) != d) rc = -EIO;
    if (rc) { E4_FREE(buf); return rc; }
    u32 n = EH_ENT(buf);
    u64 per = v->bsize / 512;
    while (n > 0 && !rc) {
        u8 *e = EE(buf, n - 1);
        u64 first = e4_le32(e);
        if (d == 0) {
            u32 raw = e4_le16(e + 4), el = raw > EXT_INIT_MAX ? raw - EXT_INIT_MAX : raw;
            u64 es = e4_le32(e + 8) | (u64)e4_le16(e + 6) << 32;
            if (first + el <= from) break;                      /* everything before stays */
            u64 keep = first >= from ? 0 : from - first;
            rc = free_blocks(v, es + keep, el - keep);
            u64 gone = (el - keep) * per;
            f->blocks512 = f->blocks512 >= gone ? f->blocks512 - gone : 0;
            if (keep) {
                e4_st16(e + 4, raw > EXT_INIT_MAX ? (u32)keep + EXT_INIT_MAX : (u32)keep);
                break;
            }
            memset(e, 0, 12);
            n--;
        } else {
            u64 child = e4_le32(e + 4) | (u64)e4_le16(e + 8) << 32;
            bool cempty = false;
            rc = ext_cut(f, child, d - 1, from, &cempty);
            if (rc) break;
            if (cempty) {
                free_meta_block(f, child);
                memset(e, 0, 12);
                n--;
            }
            if (first < from) break;                            /* this child held blocks before `from`: the ones before it are untouched */
        }
    }
    e4_st16(buf + 2, n);
    if (!rc) rc = node_store(f, blk, buf);
    *empty = n == 0;
    E4_FREE(buf);
    return rc;
}

/* Packs the tree again: every node full but the last of its level, and no level more than the entries need (e2fsck offers to "narrow" or "shorten" a tree that is
 * not like that; a reader does not care). The leaf entries are collected in order and written into fresh node blocks, the root is switched last, the old nodes freed:
 * a failure on the way leaves the old tree. Done after a split in the middle of the tree and after a truncation; a tree of more than 2^20 extents is left as it is.
 * Its callers ignore its answer: the tree is valid either way. */
static int ext_repack(Ext4File *f) {
    Ext4Vol *v = f->v;
    f->reshape = false;
    if (!root_ok(f->iblock) || EH_DEPTH(f->iblock) == 0) return 0;
    u32 L = node_max(v, false), n = 0, ecap = 256, nb = 0, bcap = 16;
    u8 *ents = E4_ALLOC((size_t)ecap * 12), *buf = E4_ALLOC(v->bsize);
    u64 *blks = E4_ALLOC((size_t)bcap * 8);
    int rc = (ents && buf && blks) ? 0 : -ENOMEM;
    struct { u64 blk; u32 at, n; } st[E4_MAX_DEPTH + 1];
    int sp = 0;
    st[0].blk = 0;
    st[0].at = 0;
    st[0].n = EH_ENT(f->iblock);
    while (!rc && sp >= 0) {
        if (st[sp].at >= st[sp].n) { sp--; continue; }
        rc = node_load(f, st[sp].blk, buf);
        if (rc) break;
        u8 *e = EE(buf, st[sp].at++);
        u64 child = e4_le32(e + 4) | (u64)e4_le16(e + 8) << 32;
        if (nb == bcap) {
            u64 *nbk = E4_ALLOC((size_t)bcap * 2 * 8);
            if (!nbk) { rc = -ENOMEM; break; }
            memcpy(nbk, blks, (size_t)nb * 8);
            E4_FREE(blks);
            blks = nbk;
            bcap *= 2;
        }
        blks[nb++] = child;
        rc = node_load(f, child, buf);
        if (rc) break;
        if (EH_DEPTH(buf) == 0) {
            u32 k = EH_ENT(buf);
            if (n + k > (1u << 20)) { rc = 1; break; }
            while (n + k > ecap) {
                u8 *ne = E4_ALLOC((size_t)ecap * 2 * 12);
                if (!ne) { rc = -ENOMEM; break; }
                memcpy(ne, ents, (size_t)n * 12);
                E4_FREE(ents);
                ents = ne;
                ecap *= 2;
            }
            if (rc) break;
            memcpy(ents + (size_t)n * 12, EE(buf, 0), (size_t)k * 12);
            n += k;
        } else {
            if (sp + 1 > E4_MAX_DEPTH) { rc = -EIO; break; }
            sp++;
            st[sp].blk = child;
            st[sp].at = 0;
            st[sp].n = EH_ENT(buf);
        }
    }
    u32 cnt[E4_MAX_DEPTH + 1], lv = 0, total = 0;
    if (!rc && n > 4) {
        cnt[0] = (n + L - 1) / L;
        for (lv = 1; cnt[lv - 1] > 4 && lv <= E4_MAX_DEPTH; lv++) cnt[lv] = (cnt[lv - 1] + L - 1) / L;
        if (cnt[lv - 1] > 4) rc = -EFBIG;
        for (u32 k = 0; k < lv; k++) total += cnt[k];
        if (!rc && total >= nb) rc = 1;                         /* as small as it can be already */
    }
    /* The new tree goes into fresh blocks and the root is switched last: a failure on the way (no space, no memory) leaves the old tree as it was, only less
     * packed. Then the old nodes go. */
    u64 *nbk = (!rc && total) ? E4_ALLOC((size_t)total * 8) : NULL;
    if (!rc && total && !nbk) rc = 1;
    u32 have = 0;
    for (; !rc && have < total; have++) {
        u32 got;
        u64 goal = blks[0];
        if (alloc_blocks(v, goal, 1, &nbk[have], &got)) rc = 1;
    }
    if (rc) {
        for (u32 k = 0; k < have; k++) free_blocks(v, nbk[k], 1);
        E4_FREE(nbk); E4_FREE(ents); E4_FREE(buf); E4_FREE(blks);
        return rc > 0 ? 0 : rc;
    }
    /* level by level from the leaves: the entries of this level (12 bytes each) become nodes; their first keys and blocks are the next level's entries */
    u8 root[60];
    memset(root, 0, 60);
    e4_st16(root, E4_EXT_MAGIC);
    e4_st16(root + 4, 4);
    u32 use = 0, cur = n;
    for (u32 d = 0; d < lv && !rc; d++) {
        u32 next = 0;
        for (u32 i = 0; i < cnt[d] && !rc; i++) {
            u32 from = i * L, k = cur - from < L ? cur - from : L;
            u64 blk = nbk[use++];
            memset(buf, 0, v->bsize);
            e4_st16(buf, E4_EXT_MAGIC);
            e4_st16(buf + 2, k);
            e4_st16(buf + 4, L);
            e4_st16(buf + 6, d);
            memcpy(EE(buf, 0), ents + (size_t)from * 12, (size_t)k * 12);
            u64 key = e4_le32(EE(buf, 0));
            ext_csum(f, buf);
            u8 *w;
            rc = bnew(v, blk, &w);
            if (!rc) memcpy(w, buf, v->bsize);
            ent_put_index(ents + (size_t)next * 12, key, blk);    /* (overwrites entries already copied: next <= from) */
            next++;
        }
        cur = next;
    }
    if (!rc) {
        e4_st16(root + 2, n > 4 ? cur : n);
        e4_st16(root + 6, lv);
        memcpy(root + 12, ents, (size_t)(n > 4 ? cur : n) * 12);
        node_store(f, 0, root);
        u64 per = v->bsize / 512;
        f->blocks512 += (u64)total * per;                       /* the new nodes count, the old ones go */
        for (u32 k = 0; k < nb; k++) free_meta_block(f, blks[k]);
    } else {
        for (u32 k = 0; k < total; k++) free_blocks(v, nbk[k], 1);
        rc = 0;                                                 /* the old tree stands */
    }
    f->mc_ok = false;
    E4_FREE(nbk);
    E4_FREE(ents);
    E4_FREE(buf);
    E4_FREE(blks);
    return rc;
}

/* Logical blocks from `from` on go back to the volume; then the tree is packed again (nodes that emptied are gone already; the rest may now fit in fewer levels). */
static int ext_truncate(Ext4File *f, u64 from) {
    u8 root[60];
    memcpy(root, f->iblock, 60);
    if (!root_ok(root)) return -EIO;
    bool empty = false;
    int rc = ext_cut(f, 0, EH_DEPTH(root), from, &empty);
    if (rc) return rc;
    memcpy(root, f->iblock, 60);
    if (EH_DEPTH(root) && EH_ENT(root) == 0) {                  /* nothing left at all: an empty leaf */
        e4_st16(root + 6, 0);
        node_store(f, 0, root);
    }
    f->mc_ok = false;
    ext_repack(f);                                              /* (its failure leaves the tree as it is: valid, only less packed) */
    return 0;
}

/* An ext2/ext3 block map (a file of an older volume): its blocks and its indirect blocks are freed (the file is being emptied). */
static int map_free(Ext4File *f, u64 blk, int level) {
    Ext4Vol *v = f->v;
    if (blk == 0) return 0;
    if (!e4_blk_ok(v, blk)) return -EIO;
    if (level > 0) {
        u8 *buf = E4_ALLOC(v->bsize);
        if (!buf) return -ENOMEM;
        const u8 *p;
        int rc = e4_bget(v, blk, &p);
        if (rc) { E4_FREE(buf); return rc; }
        memcpy(buf, p, v->bsize);
        for (u32 i = 0; i < v->bsize / 4 && !rc; i++) rc = map_free(f, e4_le32(buf + 4 * i), level - 1);
        E4_FREE(buf);
        if (rc) return rc;
    }
    return free_blocks(v, blk, 1);
}

/* Empties a file of every block: an extent tree is cut to nothing; a block map is freed and the file becomes an (empty) extent file. Fast symbolic links have none. */
static int drop_all_blocks(Ext4File *f) {
    Ext4Vol *v = f->v;
    if (f->inline_data) return -EIO;
    if (f->extents) return ext_truncate(f, 0);
    u32 t = f->mode & E4_S_IFMT;
    if (f->fast_link || (t != E4_S_IFREG && t != E4_S_IFDIR && t != E4_S_IFLNK)) return 0;
    int rc = 0;
    for (int i = 0; i < 12 && !rc; i++) rc = map_free(f, e4_le32(f->iblock + 4 * i), 0);
    for (int i = 0; i < 3 && !rc; i++) rc = map_free(f, e4_le32(f->iblock + 48 + 4 * i), i + 1);
    if (rc) return rc;
    memset(f->iblock, 0, 60);
    if (v->incompat & E4_INCOMPAT_EXTENTS) {
        e4_st16(f->iblock, E4_EXT_MAGIC);
        e4_st16(f->iblock + 4, 4);
        f->flags |= E4_FL_EXTENTS;
        f->extents = true;
    }
    f->blocks512 = f->xattr_blk ? (u64)v->bsize / 512 : 0;
    f->idirty = true;
    f->mc_ok = false;
    return 0;
}

/* ---------------------------------------------------------------------------------------------- file data */

static u64 goal_of(Ext4File *f, u64 lblk) {
    if (f->goal) return f->goal;
    if (lblk) {                                                 /* after the block before, when there is one */
        Ext4Map m;
        if (ext4_map_block(f, lblk - 1, &m) == 0 && m.kind == E4_MAP_MAPPED) return m.pblk + 1;
    }
    return grp_first(f->v, (f->ino - 1) / f->v->ipg);
}

static bool writable_file(const Ext4File *f) {
    return f->v->rw && (f->mode & E4_S_IFMT) == E4_S_IFREG && !f->encrypted && !f->inline_data;
}

static ssize_t write_op(Ext4File *f, u64 off, const void *buf, size_t n) {
    Ext4Vol *v = f->v;
    if (!v->rw) return -EROFS;
    int jr = e4j_op_begin(v);
    if (jr) return jr;
    if ((f->mode & E4_S_IFMT) == E4_S_IFDIR) return -EISDIR;
    if (!writable_file(f)) return -EINVAL;
    if (!n) return 0;
    if (!f->extents) {                                          /* a block map: written only once it is empty (it then becomes an extent file) */
        if (f->size || f->blocks512 > (f->xattr_blk ? (u64)v->bsize / 512 : 0)) {
            E4_LOG("inode %u is an ext2/ext3 block map: this driver writes extent files only (truncate it to 0 first)", f->ino);
            return -EOPNOTSUPP;
        }
        int rc = drop_all_blocks(f);
        if (rc) return rc;
    }
    u64 maxbytes = BLK_MAX << v->bshift;
    if (off >= maxbytes) return -EFBIG;
    if (n > maxbytes - off) n = (size_t)(maxbytes - off);
    f->ra_len = 0;
    const u8 *src = buf;
    u8 *tmp = NULL;
    size_t done = 0;
    int rc = 0;
    while (done < n) {
        u64 pos = off + done, lblk = pos >> v->bshift;
        u32 within = (u32)(pos & (v->bsize - 1));
        Ext4Map m;
        rc = ext4_map_block(f, lblk, &m);
        if (rc) break;
        if (m.kind == E4_MAP_UNWRITTEN) {
            E4_LOG("inode %u: a write into an unwritten (preallocated) extent is not done by this driver", f->ino);
            rc = -EOPNOTSUPP;
            break;
        }
        u64 run = m.run;
        u64 nblk = ((u64)within + (n - done) + v->bsize - 1) >> v->bshift;      /* blocks this write still touches from lblk on */
        if (run > nblk) run = nblk;
        u64 pstart;
        if (m.kind == E4_MAP_HOLE) {
            u32 got;
            u32 want = run > EXT_INIT_MAX ? EXT_INIT_MAX : (u32)run;  /* one extent's worth at most */
            rc = alloc_blocks(v, goal_of(f, lblk), want, &pstart, &got);
            if (rc) break;
            run = got;
        } else {
            pstart = m.pblk;
        }
        /* the bytes of this run: [within, within + take) of `run` blocks; blocks it covers only partly are read (mapped) or zero-filled (new) around the new bytes */
        size_t take = n - done;
        if ((u64)within + take > run << v->bshift) take = (size_t)((run << v->bshift) - within);
        u64 bstart = pstart;
        size_t left = take, sdone = 0;
        u32 w = within;
        while (left && !rc) {
            if (w || left < v->bsize) {                         /* a partial block */
                if (!tmp) { tmp = E4_ALLOC(v->bsize); if (!tmp) { rc = -ENOMEM; break; } }
                if (m.kind == E4_MAP_MAPPED) rc = e4_vread(v, bstart, 0, tmp, v->bsize);
                else memset(tmp, 0, v->bsize);
                if (rc) break;
                size_t c = left < v->bsize - w ? left : v->bsize - w;
                memcpy(tmp + w, src + done + sdone, c);
                rc = dev_write(v, bstart << v->bshift, tmp, v->bsize);
                sdone += c;
                left -= c;
                w = 0;
                bstart++;
            } else {                                            /* whole blocks straight from the caller's buffer (heap memory: the VFS's, or the host tool's) */
                size_t c = left & ~(size_t)(v->bsize - 1);
                rc = dev_write(v, bstart << v->bshift, src + done + sdone, c);
                sdone += c;
                left -= c;
                bstart += c >> v->bshift;
            }
        }
        if (m.kind == E4_MAP_HOLE) {
            if (!rc) rc = ext_insert(f, lblk, pstart, (u32)run);
            if (rc) { free_blocks(v, pstart, run); break; }
            f->blocks512 += run * (v->bsize / 512);
            f->goal = pstart + run;
        }
        if (rc) break;
        done += take;
    }
    E4_FREE(tmp);
    if (done) {
        if (off + done > f->size) f->size = off + done;
        stamp(v, &f->mtime, &f->mtime_ns);
        f->ctime = f->mtime;
        f->ctime_ns = f->mtime_ns;
        f->idirty = true;
        f->mc_ok = false;
        touch(v, f->ino);
        return (ssize_t)done;
    }
    return rc ? rc : 0;
}

static int truncate_op(Ext4File *f, u64 size) {
    Ext4Vol *v = f->v;
    if (!v->rw) return -EROFS;
    int jr = e4j_op_begin(v);
    if (jr) return jr;
    if ((f->mode & E4_S_IFMT) == E4_S_IFDIR) return -EISDIR;
    if (!writable_file(f)) return -EINVAL;
    if (size > (BLK_MAX << v->bshift)) return -EFBIG;
    int rc = 0;
    f->ra_len = 0;
    if (size < f->size) {
        if (!f->extents) {
            if (size) {
                E4_LOG("inode %u is an ext2/ext3 block map: this driver only empties those", f->ino);
                return -EOPNOTSUPP;
            }
            rc = drop_all_blocks(f);
        } else {
            u64 keep = (size + v->bsize - 1) >> v->bshift;
            rc = ext_truncate(f, keep);
            u32 tail = (u32)(size & (v->bsize - 1));
            if (!rc && tail) {                                  /* the rest of the last block reads as zeros if the file grows again */
                Ext4Map m;
                rc = ext4_map_block(f, size >> v->bshift, &m);
                if (!rc && m.kind == E4_MAP_MAPPED) {
                    u8 *tmp = E4_ALLOC(v->bsize);
                    if (!tmp) return -ENOMEM;
                    rc = e4_vread(v, m.pblk, 0, tmp, v->bsize);
                    if (!rc) {
                        memset(tmp + tail, 0, v->bsize - tail);
                        rc = dev_write(v, m.pblk << v->bshift, tmp, v->bsize);
                    }
                    E4_FREE(tmp);
                }
            }
        }
        f->goal = 0;
    }
    if (rc) return rc;
    f->size = size;
    stamp(v, &f->mtime, &f->mtime_ns);
    f->ctime = f->mtime;
    f->ctime_ns = f->mtime_ns;
    f->mc_ok = false;
    return ext4_inode_flush(f);
}

/* ---------------------------------------------------------------------------------------------- directory blocks */

static u32 rec_need(u32 nl) { return (8 + nl + 3) & ~3u; }

static u32 rec_get(const Ext4Vol *v, const u8 *e) {
    u32 rl = e4_le16(e + 4);
    if (v->bsize == 65536) rl = (rl == 0 || rl == 65535) ? 65536u : ((rl & 65532u) | ((rl & 3u) << 16));
    return rl;
}

static void rec_put(const Ext4Vol *v, u8 *e, u32 rl) {
    if (rl >= 65536) e4_st16(e + 4, 65535);
    else if (v->bsize == 65536) e4_st16(e + 4, (rl & 65532u) | ((rl >> 16) & 3u));
    else e4_st16(e + 4, rl);
}

static u32 dir_space(const Ext4Vol *v) { return v->bsize - (v->csum ? 12 : 0); }      /* the bytes of a block that hold entries (the rest is the checksum tail) */

static u32 ftype_of(const Ext4Vol *v, u32 mode) {
    if (!(v->incompat & E4_INCOMPAT_FILETYPE)) return 0;
    switch (mode & E4_S_IFMT) {
    case E4_S_IFREG: return 1;
    case E4_S_IFDIR: return 2;
    case E4_S_IFCHR: return 3;
    case E4_S_IFBLK: return 4;
    case E4_S_IFIFO: return 5;
    case E4_S_IFSOCK: return 6;
    case E4_S_IFLNK: return 7;
    default: return 0;
    }
}

static void ent_write(const Ext4Vol *v, u8 *e, u32 ino, u32 rl, const char *name, u32 nl, u32 ft) {
    e4_st32(e, ino);
    rec_put(v, e, rl);
    e[6] = (u8)nl;
    e[7] = (u8)ft;
    memcpy(e + 8, name, nl);
    for (u32 i = 8 + nl; i < rec_need(nl) && i < rl; i++) e[i] = 0;
}

/* Walks the entries of one block's area [0, space): -EIO when they do not tile it exactly. (Every walk of a directory block checks, before it reads a record, that
 * a header fits before the end, then that the length is a multiple of four, at least a header, inside the area, and long enough for a live entry's name: the
 * review of 2026-12-08, F4, found blk_find reading past the block.) */
static int blk_check(const Ext4Vol *v, const u8 *b, u32 space) {
    u32 o = 0;
    for (u32 k = 0; o < space && k < 65536; k++) {
        if (space - o < 8) return -EIO;
        u32 rl = rec_get(v, b + o);
        if (rl < 8 || (rl & 3) || rl > space - o) return -EIO;
        if (e4_le32(b + o) && 8 + b[o + 6] > rl) return -EIO;
        o += rl;
    }
    return o == space ? 0 : -EIO;
}

/* Puts an entry into a block that has room for it: in the slack after a live entry or in an unused one. 0, or -ENOSPC. */
static int blk_insert(const Ext4Vol *v, u8 *b, u32 space, const char *name, u32 nl, u32 ino, u32 ft) {
    u32 need = rec_need(nl);
    for (u32 o = 0; o < space;) {
        if (space - o < 8) return -EIO;
        u32 rl = rec_get(v, b + o), in = e4_le32(b + o);
        if (rl < 8 || (rl & 3) || rl > space - o || (in && 8 + b[o + 6] > rl)) return -EIO;
        u32 used = in ? rec_need(b[o + 6]) : 0;
        if (rl >= used + need) {
            if (in) {
                rec_put(v, b + o, used);
                ent_write(v, b + o + used, ino, rl - used, name, nl, ft);
            } else {
                ent_write(v, b + o, ino, rl, name, nl, ft);
            }
            return 0;
        }
        o += rl;
    }
    return -ENOSPC;
}

/* Where a name is in a block: its offset and the offset of the live-or-not entry before it (~0u: it is the first). */
static int blk_find(const Ext4Vol *v, const u8 *b, u32 space, const char *name, u32 nl, u32 *off, u32 *prev) {
    u32 p = ~0u;
    for (u32 o = 0; o < space;) {
        if (space - o < 8) return -EIO;
        u32 rl = rec_get(v, b + o), in = e4_le32(b + o);
        if (rl < 8 || (rl & 3) || rl > space - o || (in && 8 + b[o + 6] > rl)) return -EIO;
        if (in && b[o + 6] == nl && !memcmp(b + o + 8, name, nl)) {
            *off = o;
            *prev = p;
            return 0;
        }
        p = o;
        o += rl;
    }
    return -ENOENT;
}

static void blk_remove(const Ext4Vol *v, u8 *b, u32 off, u32 prev) {
    if (prev != ~0u) {
        rec_put(v, b + prev, rec_get(v, b + prev) + rec_get(v, b + off));
    } else {
        e4_st32(b + off, 0);
        b[off + 6] = 0;
        b[off + 7] = 0;
    }
}

/* The volume block of a directory's logical block (it must be mapped: a hole in a directory is damage). */
static int dir_pblk(Ext4File *d, u64 lblk, u64 *pblk) {
    if (lblk >= (d->size >> d->v->bshift)) return -EIO;
    Ext4Map m;
    int rc = ext4_map_block(d, lblk, &m);
    if (rc) return rc;
    if (m.kind != E4_MAP_MAPPED) return -EIO;
    *pblk = m.pblk;
    return 0;
}

/* One more block at the end of a directory: allocated, mapped, its size grown. *lblk_out: its logical number. The caller fills it through bnew()/bget_w(). */
static int dir_grow(Ext4File *d, u64 *lblk_out, u64 *pblk_out) {
    Ext4Vol *v = d->v;
    u64 lblk = d->size >> v->bshift, pb;
    if (lblk >= (1u << 30)) return -ENOSPC;
    u32 got;
    int rc = alloc_blocks(v, goal_of(d, lblk), 1, &pb, &got);
    if (rc) return rc;
    rc = ext_insert(d, lblk, pb, 1);
    if (rc) { free_blocks(v, pb, 1); return rc; }
    d->blocks512 += v->bsize / 512;
    d->size += v->bsize;
    d->goal = pb + 1;
    d->idirty = true;
    *lblk_out = lblk;
    *pblk_out = pb;
    return 0;
}

/* A fresh leaf block with the entries of `list` (or none: one unused entry over the whole area), and its tail. */
typedef struct { u32 ino, nl, ft, hash, minor; const u8 *name; } DEnt;

static void leaf_fill(const Ext4File *d, u8 *b, const DEnt *list, u32 n) {
    Ext4Vol *v = d->v;
    u32 space = dir_space(v), o = 0;
    memset(b, 0, v->bsize);
    if (n == 0) {
        rec_put(v, b, space);
    }
    for (u32 i = 0; i < n; i++) {
        u32 rl = i + 1 == n ? space - o : rec_need(list[i].nl);
        ent_write(v, b + o, list[i].ino, rl, (const char *)list[i].name, list[i].nl, list[i].ft);
        o += rl;
    }
    dirblk_csum(d, b);
}

/* ---------------------------------------------------------------------------------------------- hash-tree directories */

typedef struct { u64 lblk; u32 at, count, limit; } DxLv;
typedef struct { DxLv lv[4]; u32 levels, version; u64 leaf; } DxPath;

static u32 dx_limit(const Ext4Vol *v, bool root) { return (v->bsize - (root ? 0x20 : 8)) / 8 - (v->csum ? 1 : 0); }

static u32 dx_version(const Ext4File *d, u32 stored) {
    return (stored <= 2 && (d->v->sb_flags & E4_SBF_UNSIGNED_HASH)) ? stored + 3 : stored;
}

static bool is_dx(const Ext4File *d) {
    return (d->flags & E4_FL_INDEX) && (d->v->compat & E4_COMPAT_DIR_INDEX);
}

/* The root, the interior nodes and the leaf for hash h. */
static int dx_descend(Ext4File *d, u32 h, DxPath *p) {
    Ext4Vol *v = d->v;
    const u8 *s;
    u32 count, version, levels;
    int rc = e4_dx_node(d, 0, true, &version, &levels, &s, &count);
    if (rc) return rc == -ENOMEM ? rc : -EIO;
    if (levels > ((v->incompat & E4_INCOMPAT_LARGEDIR) ? 2u : 1u) || version > 5) return -EIO;
    p->levels = levels;
    p->version = version;
    u64 nblocks = d->size >> v->bshift, lblk = 0;
    for (u32 lv = 0; lv <= levels; lv++) {
        if (lv) {
            rc = e4_dx_node(d, lblk, false, NULL, NULL, &s, &count);
            if (rc) return rc == -ENOMEM ? rc : -EIO;
        }
        u32 at = e4_dx_find(s, count, h);
        if (at == ~0u) return -EIO;
        p->lv[lv].lblk = lblk;
        p->lv[lv].at = at;
        p->lv[lv].count = count;
        p->lv[lv].limit = e4_le16(s);
        lblk = e4_le32(s + 8 * at + 4);
        if (lblk == 0 || lblk >= nblocks) return -EIO;
    }
    p->leaf = lblk;
    return 0;
}

static u32 name_hash(const Ext4File *d, u32 version, const char *name, u32 nl, u32 *minor) {
    return ext4_dx_hash(d->v->hash_seed, dx_version(d, version), (const u8 *)name, nl, minor);
}

/* Index slot i of a node whose slots start at `coff`. */
#define DX_HASH(b, coff, i) e4_le32((b) + (coff) + 8 * (i))
#define DX_BLK(b, coff, i)  e4_le32((b) + (coff) + 8 * (i) + 4)

/* Copies an index node (root: coff 0x20, else 8) into buf. */
static int dx_load(Ext4File *d, u64 lblk, u8 *buf) {
    u64 pb;
    int rc = dir_pblk(d, lblk, &pb);
    if (rc) return rc;
    const u8 *p;
    rc = e4_bget(d->v, pb, &p);
    if (rc) return rc;
    memcpy(buf, p, d->v->bsize);
    return 0;
}

static int dx_store(Ext4File *d, u64 lblk, u8 *buf, u32 coff) {
    dx_csum(d, buf, coff);
    u64 pb;
    int rc = dir_pblk(d, lblk, &pb);
    if (rc) return rc;
    u8 *p;
    rc = bget_w(d->v, pb, &p);
    if (rc) return rc;
    memcpy(p, buf, d->v->bsize);
    return 0;
}

/* Inserts the pair (hash, child) at slot `at` of the index node at path level lv (it has room). */
static int dx_insert_slot(Ext4File *d, const DxPath *p, u32 lv, u32 at, u32 hash, u64 child, u8 *buf) {
    u32 coff = lv == 0 ? 0x20 : 8;
    int rc = dx_load(d, p->lv[lv].lblk, buf);
    if (rc) return rc;
    u32 count = e4_le16(buf + coff + 2), limit = e4_le16(buf + coff);
    if (count >= limit || at == 0 || at > count) return -EIO;
    memmove(buf + coff + 8 * (at + 1), buf + coff + 8 * at, 8 * (count - at));
    e4_st32(buf + coff + 8 * at, hash);
    e4_st32(buf + coff + 8 * at + 4, (u32)child);
    e4_st16(buf + coff + 2, count + 1);
    return dx_store(d, p->lv[lv].lblk, buf, coff);
}

static void dx_interior_init(const Ext4Vol *v, u8 *b) {
    memset(b, 0, v->bsize);
    rec_put(v, b, v->bsize);                                    /* an unused entry over the whole block, as a reader of a linear directory expects */
    e4_st16(b + 8, dx_limit(v, false));
}

static void dent_sort(DEnt *a, u32 n) {                         /* by hash, then minor hash (Shell's sort: no recursion, no memory) */
    for (u32 gap = n / 2; gap; gap /= 2)
        for (u32 i = gap; i < n; i++)
            for (u32 j = i; j >= gap && (a[j - gap].hash > a[j].hash || (a[j - gap].hash == a[j].hash && a[j - gap].minor > a[j].minor)); j -= gap) {
                DEnt t = a[j]; a[j] = a[j - gap]; a[j - gap] = t;
            }
}

/* The leaf of path p is full: its entries are sorted by hash and the upper half (by bytes) moves to a new block, whose (hash, block) pair goes into the parent (it has
 * room). When the two halves share a hash at the cut, the new pair carries the continuation bit (the lookup then reads on into the new leaf). */
static int dx_split_leaf(Ext4File *d, const DxPath *p) {
    Ext4Vol *v = d->v;
    u8 *old = E4_ALLOC(v->bsize), *nb = E4_ALLOC(v->bsize);
    DEnt *list = E4_ALLOC(sizeof *list * (v->bsize / 12 + 1));
    int rc = (old && nb && list) ? 0 : -ENOMEM;
    u64 opb = 0, nl = 0, npb = 0;
    if (!rc) rc = dir_pblk(d, p->leaf, &opb);
    if (!rc) {
        const u8 *src;
        rc = e4_bget(v, opb, &src);
        if (!rc && !e4_dirblk_csum_ok(v, d->ino, d->generation, src)) rc = -EIO;
        if (!rc) memcpy(old, src, v->bsize);
    }
    u32 space = dir_space(v), n = 0, total = 0;
    if (!rc) rc = blk_check(v, old, space);
    for (u32 o = 0; !rc && o < space;) {
        u32 rl = rec_get(v, old + o);
        if (e4_le32(old + o)) {
            DEnt *e = &list[n++];
            e->ino = e4_le32(old + o);
            e->nl = old[o + 6];
            e->ft = old[o + 7];
            e->name = old + o + 8;
            e->hash = name_hash(d, p->version, (const char *)e->name, e->nl, &e->minor);
            total += rec_need(e->nl);
        }
        o += rl;
    }
    if (!rc && n < 2) rc = -EIO;                                /* a full leaf holds at least two names */
    if (!rc) {
        dent_sort(list, n);
        u32 acc = 0, s = 0;
        while (s < n - 1 && acc + rec_need(list[s].nl) <= total / 2) acc += rec_need(list[s++].nl);
        if (s == 0) s = 1;
        u32 split = list[s].hash;
        if (split == list[s - 1].hash) split |= 1;
        rc = dir_grow(d, &nl, &npb);
        if (!rc) {
            u8 *t = E4_ALLOC(v->bsize);
            if (!t) rc = -ENOMEM;
            if (!rc) {
                leaf_fill(d, t, list + s, n - s);           /* (the names point into `old`, which is not written until both are made) */
                leaf_fill(d, nb, list, s);
                u8 *w;
                rc = bnew(v, npb, &w);
                if (!rc) memcpy(w, t, v->bsize);
                if (!rc) rc = bget_w(v, opb, &w);
                if (!rc) memcpy(w, nb, v->bsize);
                E4_FREE(t);
            }
            if (!rc) rc = dx_insert_slot(d, p, p->levels, p->lv[p->levels].at + 1, split, nl, old);
        }
    }
    E4_FREE(old);
    E4_FREE(nb);
    E4_FREE(list);
    return rc;
}

/* The index node at level lv (>= 1) is full and its parent has room: its upper half moves to a new node. */
static int dx_split_index(Ext4File *d, const DxPath *p, u32 lv) {
    Ext4Vol *v = d->v;
    u8 *b = E4_ALLOC(v->bsize), *nbuf = E4_ALLOC(v->bsize);
    int rc = (b && nbuf) ? 0 : -ENOMEM;
    if (!rc) rc = dx_load(d, p->lv[lv].lblk, b);
    u32 count = rc ? 0 : e4_le16(b + 8 + 2);
    if (!rc && count < 2) rc = -EIO;
    u64 nl = 0, npb = 0;
    if (!rc) rc = dir_grow(d, &nl, &npb);
    if (!rc) {
        u32 m = count / 2;
        u32 sep = DX_HASH(b, 8, m);
        dx_interior_init(v, nbuf);
        e4_st16(nbuf + 8 + 2, count - m);
        e4_st32(nbuf + 8 + 4, DX_BLK(b, 8, m));
        memcpy(nbuf + 8 + 8, b + 8 + 8 * (m + 1), 8 * (count - m - 1));
        dx_csum(d, nbuf, 8);
        u8 *w;
        rc = bnew(v, npb, &w);
        if (!rc) memcpy(w, nbuf, v->bsize);
        if (!rc) {
            memset(b + 8 + 8 * m, 0, 8 * (count - m));
            e4_st16(b + 8 + 2, m);
            rc = dx_store(d, p->lv[lv].lblk, b, 8);
        }
        if (!rc) rc = dx_insert_slot(d, p, lv - 1, p->lv[lv - 1].at + 1, sep, nl, b);
    }
    E4_FREE(b);
    E4_FREE(nbuf);
    return rc;
}

/* The root is full: its slots move into a new interior node and the tree gets one level more (at most one without large_dir, two with it). */
static int dx_grow(Ext4File *d, const DxPath *p) {
    Ext4Vol *v = d->v;
    if (p->levels >= ((v->incompat & E4_INCOMPAT_LARGEDIR) ? 2u : 1u)) return -ENOSPC;
    u8 *b = E4_ALLOC(v->bsize), *nbuf = E4_ALLOC(v->bsize);
    int rc = (b && nbuf) ? 0 : -ENOMEM;
    if (!rc) rc = dx_load(d, 0, b);
    u64 nl = 0, npb = 0;
    if (!rc) rc = dir_grow(d, &nl, &npb);
    if (!rc) {
        u32 count = e4_le16(b + 0x20 + 2);
        dx_interior_init(v, nbuf);
        e4_st16(nbuf + 8 + 2, count);
        e4_st32(nbuf + 8 + 4, DX_BLK(b, 0x20, 0));
        memcpy(nbuf + 8 + 8, b + 0x20 + 8, 8 * (count - 1));
        dx_csum(d, nbuf, 8);
        u8 *w;
        rc = bnew(v, npb, &w);
        if (!rc) memcpy(w, nbuf, v->bsize);
        if (!rc) {
            memset(b + 0x20 + 8, 0, 8 * (count - 1));
            e4_st16(b + 0x20 + 2, 1);
            e4_st32(b + 0x20 + 4, (u32)nl);
            b[0x1E] = (u8)(p->levels + 1);
            rc = dx_store(d, 0, b, 0x20);
        }
    }
    E4_FREE(b);
    E4_FREE(nbuf);
    return rc;
}

static int dx_add(Ext4File *d, const char *name, u32 nl, u32 ino, u32 ft) {
    Ext4Vol *v = d->v;
    int rc = -EIO;
    for (int attempt = 0; attempt < 12; attempt++) {
        DxPath p;
        const u8 *s;
        u32 cnt, version, levels;
        rc = e4_dx_node(d, 0, true, &version, &levels, &s, &cnt);
        if (rc) return rc == -ENOMEM ? rc : -EIO;
        u32 h = name_hash(d, version, name, nl, NULL);
        rc = dx_descend(d, h, &p);
        if (rc) return rc;
        u64 pb;
        rc = dir_pblk(d, p.leaf, &pb);
        if (rc) return rc;
        const u8 *cb;
        rc = e4_bget(v, pb, &cb);                              /* the leaf as found must pass its checksum before it changes (metadata_csum: F11) */
        if (rc) return rc;
        if (!e4_dirblk_csum_ok(v, d->ino, d->generation, cb)) return -EIO;
        u8 *b;
        rc = bget_w(v, pb, &b);
        if (rc) return rc;
        if (blk_check(v, b, dir_space(v))) return -EIO;
        if (blk_insert(v, b, dir_space(v), name, nl, ino, ft) == 0) {
            dirblk_csum(d, b);
            return 0;
        }
        /* the leaf is full: room in its parent first (split the deepest full index node whose parent has room, or grow the root), then split the leaf */
        int full = -1;
        for (int lv = (int)p.levels; lv >= 0; lv--) {
            if (p.lv[lv].count < p.lv[lv].limit) break;
            full = lv;
        }
        if (full < 0) rc = dx_split_leaf(d, &p);
        else if (full == 0) rc = dx_grow(d, &p);
        else rc = dx_split_index(d, &p, (u32)full);
        if (rc) return rc;
        rc = -ENOSPC;
    }
    return rc;
}

/* A directory of one full block becomes a hash tree (what happens when a linear directory needs its second block and the volume has dir_index): its entries move to a
 * new leaf (block 1) and block 0 becomes the root (".", "..", the tree's header and one slot). */
static int dx_convert(Ext4File *d) {
    Ext4Vol *v = d->v;
    u8 *b0 = E4_ALLOC(v->bsize), *leaf = E4_ALLOC(v->bsize);
    DEnt *list = E4_ALLOC(sizeof *list * (v->bsize / 12 + 1));
    int rc = (b0 && leaf && list) ? 0 : -ENOMEM;
    u64 pb0 = 0;
    if (!rc) rc = dir_pblk(d, 0, &pb0);
    if (!rc) {
        const u8 *p;
        rc = e4_bget(v, pb0, &p);
        if (!rc && !e4_dirblk_csum_ok(v, d->ino, d->generation, p)) rc = -EIO;
        if (!rc) memcpy(b0, p, v->bsize);
    }
    u32 space = dir_space(v), n = 0, parent = 0;
    if (!rc) rc = blk_check(v, b0, space);
    if (!rc && (e4_le32(b0) != d->ino || b0[6] != 1 || b0[8] != '.')) rc = -EIO;
    if (!rc) {
        u32 o = rec_get(v, b0);
        if (o + 12 > space || b0[o + 6] != 2 || b0[o + 8] != '.' || b0[o + 9] != '.') rc = -EIO;
        else parent = e4_le32(b0 + o);
        while (!rc && o < space) {
            u32 rl = rec_get(v, b0 + o);
            if (e4_le32(b0 + o) && o != rec_get(v, b0)) {
                DEnt *e = &list[n++];
                e->ino = e4_le32(b0 + o);
                e->nl = b0[o + 6];
                e->ft = b0[o + 7];
                e->name = b0 + o + 8;
            }
            o += rl;
        }
    }
    u64 l1 = 0, pb1 = 0;
    if (!rc) rc = dir_grow(d, &l1, &pb1);
    if (!rc && l1 != 1) rc = -EIO;
    if (!rc) {
        leaf_fill(d, leaf, list, n);
        u8 *w;
        rc = bnew(v, pb1, &w);
        if (!rc) memcpy(w, leaf, v->bsize);
    }
    if (!rc) {
        u32 ft = ftype_of(v, E4_S_IFDIR);
        memset(b0, 0, v->bsize);
        ent_write(v, b0, d->ino, 12, ".", 1, ft);
        ent_write(v, b0 + 12, parent, v->bsize - 12, "..", 2, ft);
        b0[0x1C] = v->sb[0xFC] <= 2 ? v->sb[0xFC] : 1;           /* s_def_hash_version (half MD4 if it names nothing this driver has) */
        b0[0x1D] = 8;
        b0[0x1E] = 0;
        e4_st16(b0 + 0x20, dx_limit(v, true));
        e4_st16(b0 + 0x22, 1);
        e4_st32(b0 + 0x24, 1);
        dx_csum(d, b0, 0x20);
        u8 *w;
        rc = bget_w(v, pb0, &w);
        if (!rc) memcpy(w, b0, v->bsize);
    }
    if (!rc) {
        d->flags |= E4_FL_INDEX;
        d->idirty = true;
        d->dx_bad = false;
    }
    E4_FREE(b0);
    E4_FREE(leaf);
    E4_FREE(list);
    return rc;
}

/* ---------------------------------------------------------------------------------------------- directories: entries */

static void dir_changed(Ext4File *d) {
    Ext4Vol *v = d->v;
    E4_FREE(d->hidx);                                           /* the name index of a big directory is stale: made again at the next lookup */
    d->hidx = NULL;
    d->hdone = false;
    d->dir_cookie_ok = false;
    e4_dir_listing_reset(d);                                    /* (and the hash-order listing's leaves and keys) */
    stamp(v, &d->mtime, &d->mtime_ns);
    d->ctime = d->mtime;
    d->ctime_ns = d->mtime_ns;
    d->idirty = true;
}

static bool dir_writable(const Ext4File *d) {
    return d->v->rw && (d->mode & E4_S_IFMT) == E4_S_IFDIR && d->extents && !d->inline_data && !d->encrypted && !d->dx_bad &&
           (!(d->flags & E4_FL_INDEX) || (d->v->compat & E4_COMPAT_DIR_INDEX)) && !(d->flags & E4_FL_CASEFOLD);
}

/* The test stop point by name (ext4.stopcommit=NAME, ext4_journal.c): a new name that contains NAME arms it. */
static void stop_arm(Ext4Vol *v, const char *name, u32 nl) {
    size_t sl = strlen(v->stop_name);
    for (u32 i = 0; sl && i + sl <= nl && !v->stop_armed; i++)
        if (!memcmp(name + i, v->stop_name, sl)) v->stop_armed = true;
}

static int dir_add(Ext4File *d, const char *name, u32 nl, u32 ino, u32 ft) {
    Ext4Vol *v = d->v;
    if (!dir_writable(d)) return -EIO;
    if (v->stop_name[0]) stop_arm(v, name, nl);
    int rc;
    if (is_dx(d)) {
        rc = dx_add(d, name, nl, ino, ft);
    } else {
        u64 nb = d->size >> v->bshift;
        rc = -ENOSPC;
        for (u64 b = 0; b < nb && rc == -ENOSPC; b++) {
            u64 pb;
            rc = dir_pblk(d, b, &pb);
            if (rc) break;
            const u8 *cb;
            rc = e4_bget(v, pb, &cb);
            if (rc) break;
            if (blk_check(v, cb, dir_space(v)) || !e4_dirblk_csum_ok(v, d->ino, d->generation, cb)) { rc = -EIO; break; }
            u32 need = rec_need(nl), o = 0;
            bool room = false;
            while (o < dir_space(v) && !room) {
                u32 rl = rec_get(v, cb + o), in = e4_le32(cb + o);
                room = rl >= (in ? rec_need(cb[o + 6]) : 0) + need;
                o += rl;
            }
            if (!room) { rc = -ENOSPC; continue; }
            u8 *w;
            rc = bget_w(v, pb, &w);
            if (!rc) rc = blk_insert(v, w, dir_space(v), name, nl, ino, ft);
            if (!rc) dirblk_csum(d, w);
        }
        if (rc == -ENOSPC) {
            if ((v->compat & E4_COMPAT_DIR_INDEX) && nb == 1) {
                rc = dx_convert(d);
                if (!rc) rc = dx_add(d, name, nl, ino, ft);
            } else {
                u64 lb, pb;
                rc = dir_grow(d, &lb, &pb);
                if (!rc) {
                    u8 *w;
                    rc = bnew(v, pb, &w);
                    if (!rc) {
                        rec_put(v, w, dir_space(v));
                        rc = blk_insert(v, w, dir_space(v), name, nl, ino, ft);
                        dirblk_csum(d, w);
                    }
                }
            }
        }
    }
    if (!rc) dir_changed(d);
    return rc;
}

typedef struct { u64 pblk; u32 off, prev, ino, ft; } DirLoc;

/* Where a name is: through the tree for an indexed directory (with the leaves its hash continues into), block by block otherwise. */
static int dir_locate(Ext4File *d, const char *name, u32 nl, DirLoc *loc) {
    Ext4Vol *v = d->v;
    u32 space = dir_space(v);
    if (is_dx(d) && !d->dx_bad) {
        const u8 *s;
        u32 cnt, version, levels;
        int rc = e4_dx_node(d, 0, true, &version, &levels, &s, &cnt);
        if (rc) return rc == -ENOMEM ? rc : -EIO;
        u32 h = name_hash(d, version, name, nl, NULL);
        DxPath p;
        rc = dx_descend(d, h, &p);
        if (rc) return rc;
        u64 leaf = p.leaf;
        for (u32 hop = 0; hop < E4_DX_MAX_HOPS; hop++) {
            rc = dir_pblk(d, leaf, &loc->pblk);
            if (rc) return rc;
            const u8 *b;
            rc = e4_bget(v, loc->pblk, &b);
            if (rc) return rc;
            if (!e4_dirblk_csum_ok(v, d->ino, d->generation, b)) return -EIO;
            rc = blk_find(v, b, space, name, nl, &loc->off, &loc->prev);
            if (rc == 0) {
                loc->ino = e4_le32(b + loc->off);
                loc->ft = b[loc->off + 7];
                return 0;
            }
            if (rc != -ENOENT) return rc;
            int lv = (int)p.levels;                             /* the next leaf in hash order, if the hash continues there */
            while (lv >= 0 && p.lv[lv].at + 1 >= p.lv[lv].count) lv--;
            if (lv < 0) return -ENOENT;
            rc = e4_dx_node(d, p.lv[lv].lblk, lv == 0, NULL, NULL, &s, &cnt);
            if (rc) return -EIO;
            u32 at = ++p.lv[lv].at;
            if ((e4_le32(s + 8 * at) & ~1u) != h) return -ENOENT;     /* the next leaf starts with another hash */
            leaf = e4_le32(s + 8 * at + 4);
            for (u32 k = (u32)lv + 1; k <= p.levels; k++) {
                rc = e4_dx_node(d, leaf, false, NULL, NULL, &s, &cnt);
                if (rc) return -EIO;
                p.lv[k].lblk = leaf;
                p.lv[k].at = 0;
                p.lv[k].count = cnt;
                leaf = e4_le32(s + 4);
            }
        }
        return -EIO;
    }
    u64 nb = d->size >> v->bshift;
    for (u64 b = 0; b < nb; b++) {
        int rc = dir_pblk(d, b, &loc->pblk);
        if (rc) return rc;
        const u8 *p;
        rc = e4_bget(v, loc->pblk, &p);
        if (rc) return rc;
        if (!e4_dirblk_csum_ok(v, d->ino, d->generation, p)) return -EIO;
        u32 sp = v->csum ? space : v->bsize;
        rc = blk_find(v, p, sp, name, nl, &loc->off, &loc->prev);
        if (rc == 0) {
            loc->ino = e4_le32(p + loc->off);
            loc->ft = p[loc->off + 7];
            return 0;
        }
        if (rc != -ENOENT) return rc;
    }
    return -ENOENT;
}

static int dir_remove_at(Ext4File *d, const DirLoc *loc) {
    u8 *b;
    int rc = bget_w(d->v, loc->pblk, &b);
    if (rc) return rc;
    blk_remove(d->v, b, loc->off, loc->prev);
    dirblk_csum(d, b);
    dir_changed(d);
    return 0;
}

static int dir_set_at(Ext4File *d, const DirLoc *loc, u32 ino, u32 ft) {
    u8 *b;
    int rc = bget_w(d->v, loc->pblk, &b);
    if (rc) return rc;
    e4_st32(b + loc->off, ino);
    b[loc->off + 7] = (u8)ft;
    dirblk_csum(d, b);
    dir_changed(d);
    return 0;
}

/* Empty: nothing but "." and "..". */
static int dir_empty(Ext4File *d) {
    u64 cookie = 0;
    Ext4DirEnt *e = E4_ALLOC(sizeof *e);
    if (!e) return -ENOMEM;
    int rc = ext4_dir_next(d, &cookie, e);
    E4_FREE(e);
    if (rc < 0) return rc;
    return rc == 0 ? 1 : 0;
}

/* A directory's ".." entry: where it is (block 0, the second entry). */
static int dotdot_set(Ext4File *d, u32 parent) {
    Ext4Vol *v = d->v;
    u64 pb;
    int rc = dir_pblk(d, 0, &pb);
    if (rc) return rc;
    if (is_dx(d)) {                                             /* block 0 as found must pass its checksum before it changes (metadata_csum: F11) */
        const u8 *s;
        u32 cnt, version, levels;
        rc = e4_dx_node(d, 0, true, &version, &levels, &s, &cnt);
        if (rc) return rc == -ENOMEM ? rc : -EIO;
    } else {
        const u8 *cb;
        rc = e4_bget(v, pb, &cb);
        if (rc) return rc;
        if (!e4_dirblk_csum_ok(v, d->ino, d->generation, cb)) return -EIO;
    }
    u8 *b;
    rc = bget_w(v, pb, &b);
    if (rc) return rc;
    u32 o = rec_get(v, b);
    if (o < 12 || (o & 3) || o + 12 > v->bsize || b[o + 6] != 2 || b[o + 8] != '.' || b[o + 9] != '.') return -EIO;
    e4_st32(b + o, parent);
    if (is_dx(d)) dx_csum(d, b, 0x20);
    else dirblk_csum(d, b);
    d->idirty = true;
    return 0;
}

static int check_name(const char *name, u32 *nl) {
    size_t n = strlen(name);
    if (n == 0) return -ENOENT;
    if (n > E4_NAME_MAX) return -ENAMETOOLONG;
    if (memchr(name, '/', n)) return -EINVAL;
    *nl = (u32)n;
    return 0;
}

static bool is_dots(const char *name) { return name[0] == '.' && (!name[1] || (name[1] == '.' && !name[2])); }

/* ---------------------------------------------------------------------------------------------- namespace operations */

/* Link counts. The format allows 65 000 links: a file's 65 000th name is its last, a directory has at most 64 998 subdirectories (each one's ".." is a
   link, as are its own "." and its name), unless the volume has dir_nlink: then a directory that would have 65 001 says 1, "not known", from then on.
   (Until 2026-11-30 the writer stopped one short: a file's 65 000th link was refused, and a directory with exactly 64 998 subdirectories said 1; e2fsck
   takes either count for that directory, the format's description says 1 only past it. tests/host/test_ext4.py::Write::test_link_counts_at_their_limit.) */
static void nlink_inc(Ext4File *f) {
    bool dir = (f->mode & E4_S_IFMT) == E4_S_IFDIR;
    if (dir && f->nlink == 1) return;                                           /* "not known" stays so */
    if (dir && f->nlink >= LINK_MAX_E4) f->nlink = 1;                           /* (link_room let it through: dir_nlink) */
    else f->nlink++;
}

static void nlink_dec(Ext4File *f) {
    if ((f->mode & E4_S_IFMT) == E4_S_IFDIR && f->nlink <= 2) return;           /* a directory keeps its own two; 1 means "not known" */
    if (f->nlink) f->nlink--;
}

static int link_room(const Ext4File *f) {
    if (f->nlink < LINK_MAX_E4) return 0;
    if ((f->mode & E4_S_IFMT) == E4_S_IFDIR && (f->v->ro_compat & RO_DIR_NLINK)) return 0;
    return -EMLINK;
}

static int exists(Ext4File *dir, const char *name) {
    u32 ino;
    int rc = ext4_dir_lookup(dir, name, &ino);
    if (rc == 0) return -EEXIST;
    return rc == -ENOENT ? 0 : rc;
}

/* The common start of create, mkdir and symlink: the directory can take a name, the name is new. */
static int new_name_ok(Ext4File *dir, const char *name, u32 *nl) {
    if (!dir->v->rw) return -EROFS;
    int jr = e4j_op_begin(dir->v);                              /* (a journaled volume: a transaction grown too big is committed first) */
    if (jr) return jr;
    if ((dir->mode & E4_S_IFMT) != E4_S_IFDIR) return -ENOTDIR;
    int rc = check_name(name, nl);
    if (rc) return rc;
    if (is_dots(name)) return -EEXIST;
    if (dir->nlink == 0) return -ENOENT;                        /* a removed directory takes no new names */
    rc = exists(dir, name);
    if (rc) return rc;
    return dir_writable(dir) ? 0 : -EIO;
}

/* The inode made for a name that could not be entered after all goes back. */
static void undo_inode(Ext4File *f) {
    f->nlink = 0;
    f->doomed = true;
    ext4_file_close(f);
}

static int create_op(Ext4File *dir, const char *name, u32 mode, u32 uid, u32 gid, Ext4File **out) {
    u32 nl;
    int rc = new_name_ok(dir, name, &nl);
    if (rc) return rc;
    u32 t = mode & E4_S_IFMT;
    if (t != E4_S_IFREG && t != E4_S_IFIFO && t != E4_S_IFSOCK) return -EINVAL;
    Ext4File *f;
    rc = new_inode(dir, mode & 0177777, uid, gid, &f);
    if (rc) return rc;
    f->nlink = 1;
    rc = ext4_inode_flush(f);
    if (!rc) rc = dir_add(dir, name, nl, f->ino, ftype_of(dir->v, mode));
    if (rc) { undo_inode(f); return rc; }
    rc = ext4_inode_flush(dir);                                 /* the name is in: from here nothing is undone (the review's F2: the inode was freed under its name); */
    if (rc) { ext4_file_close(f); return rc; }                  /* a failure marks the volume (e4_error, the journal drops the transaction) */
    *out = f;
    return 0;
}

static int mkdir_op(Ext4File *dir, const char *name, u32 mode, u32 uid, u32 gid, Ext4File **out) {
    Ext4Vol *v = dir->v;
    u32 nl;
    int rc = new_name_ok(dir, name, &nl);
    if (rc) return rc;
    if ((rc = link_room(dir))) return rc;
    Ext4File *f;
    rc = new_inode(dir, E4_S_IFDIR | (mode & 07777), uid, gid, &f);
    if (rc) return rc;
    f->nlink = 2;
    u64 lb, pb;
    rc = dir_grow(f, &lb, &pb);
    if (!rc) {
        u8 *b;
        rc = bnew(v, pb, &b);
        if (!rc) {
            u32 ft = ftype_of(v, E4_S_IFDIR);
            ent_write(v, b, f->ino, 12, ".", 1, ft);
            ent_write(v, b + 12, dir->ino, dir_space(v) - 12, "..", 2, ft);
            dirblk_csum(f, b);
        }
    }
    if (!rc) rc = ext4_inode_flush(f);
    if (!rc) rc = dir_add(dir, name, nl, f->ino, ftype_of(v, E4_S_IFDIR));
    if (rc) { undo_inode(f); return rc; }
    nlink_inc(dir);
    dir->idirty = true;
    rc = ext4_inode_flush(dir);
    if (rc) { ext4_file_close(f); return rc; }                  /* (the review's F13: an error with *out set was never closed) */
    *out = f;
    return 0;
}

static int symlink_op(Ext4File *dir, const char *name, const char *target, u32 uid, u32 gid, Ext4File **out) {
    Ext4Vol *v = dir->v;
    u32 nl;
    size_t tl = strlen(target);
    if (tl == 0) return -ENOENT;
    if (tl >= v->bsize || tl >= 4096) return -ENAMETOOLONG;
    int rc = new_name_ok(dir, name, &nl);
    if (rc) return rc;
    Ext4File *f;
    rc = new_inode(dir, E4_S_IFLNK | 0777, uid, gid, &f);
    if (rc) return rc;
    f->nlink = 1;
    f->size = tl;
    if (tl < 60) {                                              /* fast: the target is i_block */
        memset(f->iblock, 0, 60);
        memcpy(f->iblock, target, tl);
        f->fast_link = true;
    } else {                                                    /* one block, by an extent */
        memset(f->iblock, 0, 60);
        e4_st16(f->iblock, E4_EXT_MAGIC);
        e4_st16(f->iblock + 4, 4);
        f->flags |= E4_FL_EXTENTS;
        f->extents = true;
        f->fast_link = false;
        u64 pb;
        u32 got;
        rc = alloc_blocks(v, grp_first(v, (f->ino - 1) / v->ipg), 1, &pb, &got);
        if (!rc) {
            u8 *b = E4_ZALLOC(v->bsize);
            if (!b) rc = -ENOMEM;
            else {
                memcpy(b, target, tl);
                rc = dev_write(v, pb << v->bshift, b, v->bsize);
                E4_FREE(b);
            }
            if (!rc) rc = ext_insert(f, 0, pb, 1);
            if (rc) free_blocks(v, pb, 1);
            else f->blocks512 += v->bsize / 512;
        }
    }
    f->idirty = true;
    if (!rc) rc = ext4_inode_flush(f);
    if (!rc) rc = dir_add(dir, name, nl, f->ino, ftype_of(v, E4_S_IFLNK));
    if (rc) { undo_inode(f); return rc; }
    rc = ext4_inode_flush(dir);                                 /* (as in create: nothing is undone once the name is in) */
    if (rc) { ext4_file_close(f); return rc; }
    *out = f;
    return 0;
}

static int link_op(Ext4File *dir, const char *name, Ext4File *f) {
    u32 nl;
    int rc = new_name_ok(dir, name, &nl);                       /* (an existing name is EEXIST before a directory is EPERM, as in Linux) */
    if (rc) return rc;
    if ((f->mode & E4_S_IFMT) == E4_S_IFDIR) return -EPERM;
    if (f->nlink == 0) return -ENOENT;
    if ((rc = link_room(f))) return rc;
    rc = dir_add(dir, name, nl, f->ino, ftype_of(dir->v, f->mode));
    if (rc) return rc;
    nlink_inc(f);
    stamp(f->v, &f->ctime, &f->ctime_ns);
    f->idirty = true;                                           /* (the raised count is never forgotten: the review's F2, link) */
    rc = ext4_inode_flush(f);
    if (!rc) rc = ext4_inode_flush(dir);
    return rc;
}

/* The name goes; the inode loses a link, and is freed once it has none and nobody holds it. */
/* The orphan list (a journaled volume): an inode that lost its last name while somebody still has it open goes on the list whose head is the superblock's
 * s_last_orphan and whose links are the inodes' i_dtime fields, in the same transaction as the removal of the name. After a crash the next mount (or e2fsck)
 * frees what is on the list; the last close takes it off again (e4_inode_release) in the transaction that frees it. Only open inodes are ever on the list while
 * this driver has the volume, so the one before an inode is found among the open ones. */
static void orphan_add(Ext4File *f) {
    Ext4Vol *v = f->v;
    if (f->orphan) return;
    f->orphan = true;
    f->orphan_next = v->last_orphan;
    v->last_orphan = f->ino;
    f->idirty = true;
}

static void orphan_remove(Ext4File *f) {
    Ext4Vol *v = f->v;
    if (!f->orphan) return;
    if (v->last_orphan == f->ino) {
        v->last_orphan = f->orphan_next;
    } else {
        for (u32 h = 0; h < E4_OHASH; h++)
            for (Ext4File *p = v->ohash[h]; p; p = p->onext)
                if (p->orphan && p->orphan_next == f->ino) {
                    p->orphan_next = f->orphan_next;
                    p->idirty = true;
                }
    }
    f->orphan = false;
    f->orphan_next = 0;
}

/* The last name of f went: freed at its last close; until then, on a journaled volume, an orphan (the caller still holds its own reference). */
static void doom(Ext4File *f) {
    f->doomed = true;
    if (f->v->jnl && f->refs > 1) orphan_add(f);
}

static int drop_name(Ext4File *dir, const char *name, bool want_dir) {
    Ext4Vol *v = dir->v;
    u32 nl;
    if (!v->rw) return -EROFS;
    int jr = e4j_op_begin(v);
    if (jr) return jr;
    if ((dir->mode & E4_S_IFMT) != E4_S_IFDIR) return -ENOTDIR;
    int rc = check_name(name, &nl);
    if (rc) return rc;
    if (is_dots(name)) return want_dir ? (name[1] ? -ENOTEMPTY : -EINVAL) : -EISDIR;
    if (!dir_writable(dir)) return -EIO;
    DirLoc loc;
    rc = dir_locate(dir, name, nl, &loc);
    if (rc) return rc;
    Ext4File *f;
    rc = ext4_file_open(v, loc.ino, &f);
    if (rc) return rc;
    bool isdir = (f->mode & E4_S_IFMT) == E4_S_IFDIR;
    if (want_dir && !isdir) rc = -ENOTDIR;
    else if (!want_dir && isdir) rc = -EISDIR;
    else if (isdir) {
        int e = dir_empty(f);
        rc = e < 0 ? e : (e ? 0 : -ENOTEMPTY);
    }
    if (!rc) rc = dir_remove_at(dir, &loc);
    if (!rc) {
        if (isdir) {
            f->nlink = 0;
            nlink_dec(dir);
        } else if (f->nlink) {
            f->nlink--;
        }
        stamp(v, &f->ctime, &f->ctime_ns);
        if (f->nlink == 0) doom(f);
        rc = ext4_inode_flush(f);
        int r2 = ext4_inode_flush(dir);
        if (!rc) rc = r2;
    }
    ext4_file_close(f);
    return rc;
}




/* Is directory `anc` the directory d or above it? Walks the ".." entries up to the root (a bounded number of steps). */
static int is_ancestor(Ext4File *anc, Ext4File *d) {
    Ext4Vol *v = d->v;
    u32 cur = d->ino;
    for (u32 steps = 0; steps < 65536; steps++) {
        if (cur == anc->ino) return 1;
        if (cur == E4_ROOT_INO) return 0;
        Ext4File *f;
        int rc = ext4_file_open(v, cur, &f);
        if (rc) return rc;
        u32 up;
        rc = ext4_dir_lookup(f, "..", &up);
        ext4_file_close(f);
        if (rc) return rc;
        if (up == cur) return 0;
        cur = up;
    }
    return -ELOOP;
}

static int rename_op(Ext4File *od, const char *on, Ext4File *nd, const char *nn) {
    Ext4Vol *v = od->v;
    if (!v->rw) return -EROFS;
    int jr = e4j_op_begin(v);
    if (jr) return jr;
    if ((od->mode & E4_S_IFMT) != E4_S_IFDIR || (nd->mode & E4_S_IFMT) != E4_S_IFDIR) return -ENOTDIR;
    u32 onl, nnl;
    int rc = check_name(on, &onl);
    if (!rc) rc = check_name(nn, &nnl);
    if (rc) return rc;
    if (is_dots(on) || is_dots(nn)) return -EINVAL;
    if (!dir_writable(od) || !dir_writable(nd)) return -EIO;
    if (nd->nlink == 0) return -ENOENT;
    DirLoc ol, nloc;
    rc = dir_locate(od, on, onl, &ol);
    if (rc) return rc;
    Ext4File *src, *dst = NULL;
    rc = ext4_file_open(v, ol.ino, &src);
    if (rc) return rc;
    bool sdir = (src->mode & E4_S_IFMT) == E4_S_IFDIR;
    int found = dir_locate(nd, nn, nnl, &nloc);
    if (found && found != -ENOENT) { rc = found; goto out; }
    if (sdir && od != nd) {
        int a = is_ancestor(src, nd);
        if (a < 0) { rc = a; goto out; }
        if (a) { rc = -EINVAL; goto out; }                      /* a directory cannot move below itself */
    }
    if (found == 0) {
        if (nloc.ino == src->ino) { rc = 0; goto out; }         /* two names of one file: nothing happens */
        rc = ext4_file_open(v, nloc.ino, &dst);
        if (rc) { dst = NULL; goto out; }
        bool ddir = (dst->mode & E4_S_IFMT) == E4_S_IFDIR;
        if (ddir && od != nd) {                                 /* the target is a directory above the source: not empty, whatever the types (Linux checks this first) */
            int a = is_ancestor(dst, od);
            if (a < 0) { rc = a; goto out; }
            if (a) { rc = -ENOTEMPTY; goto out; }
        }
        if (ddir && !sdir) { rc = -EISDIR; goto out; }
        if (!ddir && sdir) { rc = -ENOTDIR; goto out; }
        if (ddir) {
            int e = dir_empty(dst);
            if (e < 0) { rc = e; goto out; }
            if (!e) { rc = -ENOTEMPTY; goto out; }
        }
    } else if (sdir && od != nd && (rc = link_room(nd))) {
        goto out;
    }
    /* the new name first (a crash in between leaves two names, which e2fsck counts), then the old one goes */
    if (dst) rc = dir_set_at(nd, &nloc, src->ino, ftype_of(v, src->mode));
    else rc = dir_add(nd, nn, nnl, src->ino, ftype_of(v, src->mode));
    if (rc) goto out;
    rc = dir_locate(od, on, onl, &ol);                          /* (adding may have moved entries: a leaf split) */
    if (!rc) rc = dir_remove_at(od, &ol);
    if (rc) goto out;
    if (dst) {
        if ((dst->mode & E4_S_IFMT) == E4_S_IFDIR) {
            dst->nlink = 0;
            nlink_dec(nd);                                      /* its ".." named nd */
        } else if (dst->nlink) {
            dst->nlink--;
        }
        stamp(v, &dst->ctime, &dst->ctime_ns);
        if (dst->nlink == 0) doom(dst);
        dst->idirty = true;
    }
    if (sdir && od != nd) {
        rc = dotdot_set(src, nd->ino);
        if (rc) goto out;
        nlink_dec(od);
        if (!dst) nlink_inc(nd);
        else nlink_inc(nd);                                     /* (the replaced directory's ".." went, the moved one's came) */
    }
    stamp(v, &src->ctime, &src->ctime_ns);
    src->idirty = true;
    rc = ext4_inode_flush(src);
    if (!rc && dst) rc = ext4_inode_flush(dst);
    if (!rc) rc = ext4_inode_flush(od);
    if (!rc && nd != od) rc = ext4_inode_flush(nd);
out:
    if (dst) ext4_file_close(dst);
    ext4_file_close(src);
    return rc;
}

static int setattr_op(Ext4File *f, u32 mode, u32 uid, u32 gid) {
    if (!f->v->rw) return -EROFS;
    f->mode = (f->mode & E4_S_IFMT) | (mode & 07777);
    f->uid = uid;
    f->gid = gid;
    stamp(f->v, &f->ctime, &f->ctime_ns);
    return ext4_inode_flush(f);
}

static int settimes_op(Ext4File *f, s64 atime, u32 atime_ns, s64 mtime, u32 mtime_ns) {
    if (!f->v->rw) return -EROFS;
    f->atime = atime;
    f->atime_ns = atime_ns < 1000000000u ? atime_ns : 0;
    f->mtime = mtime;
    f->mtime_ns = mtime_ns < 1000000000u ? mtime_ns : 0;
    stamp(f->v, &f->ctime, &f->ctime_ns);
    return ext4_inode_flush(f);
}

/* ---------------------------------------------------------------------------------------------- the public calls */

/* Every call that changes the volume goes through here: it is refused once the volume has an error, and an error after the call's first change marks the volume
 * (e4_error; with a journal the whole running transaction is dropped, so the half-done operation leaves no trace on the disk). ENOSPC is the one error that
 * every path that can meet it undoes itself (dir_grow, alloc_meta_block, ext_grow, alloc_inode, a write's data blocks: the review's sweeps of 2026-12-01 found
 * those consistent), so it only fails the call. */
static long settle(Ext4Vol *v, u64 c0, long rc, const char *what) {
    if (rc < 0 && rc != -ENOSPC && v->nchange != c0) e4_error(v, (int)rc, what);
    return rc;
}

/* A structure failed its checksum since the last call (the reader counted it: ext4_core.c, e4_badsum): the volume is marked now, as for damage the writer notices
 * itself (the review of 2026-12-08, F11: Linux's errors=remount-ro). */
static void badsum_check(Ext4Vol *v) {
    if (v->n_badsum && v->rw && !v->err) e4_error(v, -EIO, "a structure of the volume failed its checksum");
}

#define CALL(v, what, expr) do { Ext4Vol *v_ = (v); badsum_check(v_); if (v_->err) return -EROFS; u64 c0_ = v_->nchange; return settle(v_, c0_, (expr), (what)); } while (0)

int ext4_create(Ext4File *dir, const char *name, u32 mode, u32 uid, u32 gid, Ext4File **out) {
    CALL(dir->v, "a create failed halfway", create_op(dir, name, mode, uid, gid, out));
}
int ext4_mkdir(Ext4File *dir, const char *name, u32 mode, u32 uid, u32 gid, Ext4File **out) {
    CALL(dir->v, "a mkdir failed halfway", mkdir_op(dir, name, mode, uid, gid, out));
}
int ext4_symlink(Ext4File *dir, const char *name, const char *target, u32 uid, u32 gid, Ext4File **out) {
    CALL(dir->v, "a symlink failed halfway", symlink_op(dir, name, target, uid, gid, out));
}
int ext4_link(Ext4File *dir, const char *name, Ext4File *f) { CALL(dir->v, "a link failed halfway", link_op(dir, name, f)); }
int ext4_unlink(Ext4File *dir, const char *name) { CALL(dir->v, "an unlink failed halfway", drop_name(dir, name, false)); }
int ext4_rmdir(Ext4File *dir, const char *name) { CALL(dir->v, "an rmdir failed halfway", drop_name(dir, name, true)); }
int ext4_rename(Ext4File *od, const char *on, Ext4File *nd, const char *nn) { CALL(od->v, "a rename failed halfway", rename_op(od, on, nd, nn)); }
ssize_t ext4_write(Ext4File *f, u64 off, const void *buf, size_t n) { CALL(f->v, "a write failed halfway", write_op(f, off, buf, n)); }
int ext4_truncate(Ext4File *f, u64 size) { CALL(f->v, "a truncation failed halfway", truncate_op(f, size)); }
int ext4_setattr(Ext4File *f, u32 mode, u32 uid, u32 gid) { CALL(f->v, "a change of mode or owner failed", setattr_op(f, mode, uid, gid)); }
int ext4_settimes(Ext4File *f, s64 atime, u32 atime_ns, s64 mtime, u32 mtime_ns) {
    CALL(f->v, "a change of times failed", settimes_op(f, atime, atime_ns, mtime, mtime_ns));
}

/* ---------------------------------------------------------------------------------------------- freeing an inode */

/* The attribute block of an inode that goes: its reference count goes down, and the block is freed with the last reference. */
static int xattr_block_drop(Ext4File *f) {
    Ext4Vol *v = f->v;
    u64 blk = f->xattr_blk;
    if (!blk) return 0;
    if (!e4_blk_ok(v, blk)) return -EIO;
    const u8 *r;
    int rc = e4_bget(v, blk, &r);                               /* its count is believed only with its checksum right (metadata_csum: F11) */
    if (rc) return rc;
    if (e4_le32(r) != E4_XATTR_MAGIC || !e4_xattr_csum_ok(v, blk, r)) return -EIO;
    u8 *b;
    rc = bget_w(v, blk, &b);
    if (rc) return rc;
    u32 refs = e4_le32(b + 4);
    if (refs > 1) {
        e4_st32(b + 4, refs - 1);
        if (v->csum) {                                          /* crc32c(seed, the block number (64 bits), the block with its checksum as zeros) */
            u8 n8[8];
            e4_st32(n8, (u32)blk);
            e4_st32(n8 + 4, (u32)(blk >> 32));
            e4_st32(b + 0x10, 0);
            e4_st32(b + 0x10, e4_crc32c(e4_crc32c(v->csum_seed, n8, 8), b, v->bsize));
        }
        return 0;
    }
    return free_blocks(v, blk, 1);
}

int e4_inode_release(Ext4File *f) {
    Ext4Vol *v = f->v;
    if (!v->rw) return -EROFS;
    if (v->err) return v->err;
    bool dir = (f->mode & E4_S_IFMT) == E4_S_IFDIR;
    int rc = drop_all_blocks(f);
    if (!rc) rc = xattr_block_drop(f);
    if (rc) {                                                   /* not forgotten (the review's F1): the volume is marked, the inode stays as the last commit has it */
        E4_LOG("inode %u: freeing it failed (%d)", f->ino, rc);
        e4_error(v, rc, "an inode could not be freed");
        return rc;
    }
    f->size = 0;
    f->blocks512 = 0;
    f->nlink = 0;
    f->doomed = false;
    orphan_remove(f);                                           /* off the orphan list in the transaction that frees it */
    stamp(v, &f->ctime, &f->ctime_ns);
    rc = ext4_inode_flush(f);                                   /* links 0 and a deletion time: what e2fsck expects of a free inode */
    if (!rc) rc = free_inode_bit(v, f->ino, dir);
    if (rc) e4_error(v, rc, "an inode could not be freed");
    return rc;
}

/* ---------------------------------------------------------------------------------------------- the volume */

/* The superblock as the replay of the journal will leave it (the replay held in memory: e4_vread): a journal may carry a newer one (its orphan list's head
 * above all, the review's F5), and a hostile one could carry one of another shape, which the driver's numbers, taken from the superblock it found, would not
 * fit. Its geometry must be the one found, its features too (apart from needs_recovery and the bits Linux sets by itself while it has a volume mounted: ext_attr,
 * large_file, huge_file, dir_nlink, which the replay then takes), its checksum right, its state free of errors; *head is then its orphan list's head. Nothing
 * is written. */
static int replayed_sb_check(Ext4Vol *v, u32 *head, char *why, size_t whyn) {
    if (!v->nov) return 0;
    u8 *b = E4_ALLOC(v->bsize);
    if (!b) return -ENOMEM;
    int rc = e4_vread(v, 1024 >> v->bshift, 0, b, v->bsize);
    const u8 *n = b + (1024 & (v->bsize - 1));
    static const u16 geo[][2] = { {0x00, 4}, {0x04, 4}, {0x14, 4}, {0x18, 4}, {0x1C, 4}, {0x20, 4}, {0x24, 4}, {0x28, 4}, {0x38, 2}, {0x4C, 4}, {0x54, 4},
                                  {0x58, 2}, {0x68, 16}, {0xCE, 2}, {0xE0, 4}, {0xEC, 16}, {0xFC, 1}, {0xFE, 2}, {0x104, 4}, {0x150, 4}, {0x174, 1}, {0x175, 1},
                                  {0x270, 4} };
    if (rc) WHY("the superblock its journal holds cannot be read (%d)", rc);
    for (u32 i = 0; !rc && i < sizeof geo / sizeof *geo; i++) {
        if (memcmp(n + geo[i][0], v->sb + geo[i][0], geo[i][1]) == 0) continue;
        WHY("its journal holds a superblock of another shape (its byte 0x%x differs): run e2fsck on it first", geo[i][0]);
        rc = -EROFS;
    }
    if (!rc && (((e4_le32(n + 0x60) ^ v->incompat) & ~E4_INCOMPAT_RECOVER) || ((e4_le32(n + 0x5C) ^ v->compat) & ~C_EXT_ATTR) ||
                ((e4_le32(n + 0x64) ^ v->ro_compat) & ~(RO_LARGE_FILE | E4_RO_HUGE_FILE | RO_DIR_NLINK)))) {
        WHY("its journal holds a superblock with other features: run e2fsck on it first");
        rc = -EROFS;
    }
    if (!rc && v->mcsum && e4_crc32c(~0u, n, 0x3FC) != e4_le32(n + 0x3FC)) { WHY("the superblock its journal holds fails its checksum: run e2fsck on it first"); rc = -EROFS; }
    if (!rc && (e4_le16(n + 0x3A) & 2)) { WHY("the superblock its journal holds marks the volume as having errors: run e2fsck on it first"); rc = -EROFS; }
    if (!rc) *head = e4_le32(n + 0xE8);
    E4_FREE(b);
    return rc;
}

/* The orphan list, walked before anything is written (the review's F10: a list that ends the mount must not find a volume already changed): every inode on it
 * inside the table, in use, its checksum right, and the list without a loop. */
static int orphans_check(Ext4Vol *v, u32 ino, char *why, size_t whyn) {
    for (u32 steps = 0; ino; ) {
        if (ino < v->first_ino || ino > v->inodes || ++steps > v->inodes) { WHY("its orphan list is damaged at inode %u: run e2fsck on it first", ino); return -EROFS; }
        const u8 *raw;
        if (e4_inode_ptr(v, ino, &raw) || e4_le16(raw) == 0 || !e4_ino_csum_ok(v, ino, raw)) {
            WHY("its orphan list names inode %u, which is not a usable inode: run e2fsck on it first", ino);
            return -EROFS;
        }
        ino = e4_le32(raw + 0x14);
    }
    return 0;
}

int ext4_rw_check(Ext4Vol *v, char *why, size_t whyn) {
    if (why && whyn) why[0] = 0;
    if (!v->dev.write) { WHY("the device cannot be written"); return -EROFS; }
    if (v->rev < 1) { WHY("a revision-0 superblock (the oldest ext2): this driver writes revision-1 volumes only"); return -EROFS; }
    u32 c = v->compat & ~W_COMPAT, i = v->incompat & ~W_INCOMPAT, r = v->ro_compat & ~W_RO;
    if (c | i | r) {
        Ext4Vol tmp;
        memset(&tmp, 0, sizeof tmp);
        tmp.compat = c;
        tmp.incompat = i;
        tmp.ro_compat = r;
        char names[200];
        ext4_feature_text(&tmp, names, sizeof names);
        WHY("it has features this driver does not write correctly: %s", names);
        return -EROFS;
    }
    if (!(v->incompat & E4_INCOMPAT_EXTENTS)) { WHY("its files are ext2/ext3 block maps (no extent feature): this driver writes extent trees only"); return -EROFS; }
    if (v->ratio != 1) { WHY("bigalloc: allocation in clusters is not done"); return -EROFS; }
    if ((v->ro_compat & RO_METADATA_CSUM) && v->sb[0x175] != 1) { WHY("its metadata checksums are of an unknown type (%u)", v->sb[0x175]); return -EROFS; }
    if (v->sb_badsum) { WHY("its superblock fails its checksum (metadata_csum): run e2fsck on it first"); return -EROFS; }
    for (u32 g = 0; v->mcsum && g < v->ngroups; g++) {
        const u8 *p;
        if (e4_bget(v, gd_blk(v, g), &p)) { WHY("the descriptor of group %u cannot be read", g); return -EROFS; }
        if (!e4_gd_csum_ok(v, g, p + (u64)(g % v->dpb) * v->desc_size)) { WHY("the descriptor of group %u fails its checksum (metadata_csum): run e2fsck on it first", g); return -EROFS; }
    }
    if (v->state & 2) { WHY("it is marked as having errors: run e2fsck on it first"); return -EROFS; }
    if (!(v->state & 1)) { WHY("it was not unmounted cleanly (or is mounted read-write elsewhere): run e2fsck on it first"); return -EROFS; }
    if (!(v->compat & E4_COMPAT_HAS_JOURNAL)) {
        if (v->incompat & E4_INCOMPAT_RECOVER) { WHY("it says it needs journal recovery but has no journal: run e2fsck on it first"); return -EROFS; }
        if (v->last_orphan) { WHY("it has an orphan list (files that were being deleted when it was last used) and no journal: run e2fsck on it first"); return -EROFS; }
        if (v->nov) { WHY("its journal is replayed in memory"); return -EROFS; }
        return 0;
    }
    int rc = e4j_check(v, why, whyn);                           /* the journal: one this driver writes (docs/EXT4.md, "The journal") */
    if (rc) return rc;
    if ((v->incompat & E4_INCOMPAT_RECOVER) && !v->jr_done) {
        WHY("its journal needs replaying first and was not replayed (%s): mount it read-write without noload, or run e2fsck", v->jr_why[0] ? v->jr_why : "?");
        return -EROFS;
    }
    u32 head = v->last_orphan;
    rc = replayed_sb_check(v, &head, why, whyn);
    if (rc) return rc;
    return orphans_check(v, head, why, whyn);
}

static int inode_set_dtime(Ext4Vol *v, u32 ino, u32 dtime) {
    u8 *raw;
    int rc = inode_ptr_w(v, ino, &raw);
    if (rc) return rc;
    e4_st32(raw + 0x14, dtime);
    inode_csum(v, ino, raw);
    return 0;
}

/* The orphan list of a journaled volume at its read-write mount (the journal is replayed by then): what is on it was open without a name (links 0: freed now) or in
 * the middle of a truncation (Linux puts those on it too: the blocks past i_size go). The list is walked with a bound; a damaged one stops the mount. */
static int orphans_process(Ext4Vol *v) {
    u32 ino = v->last_orphan, steps = 0, freed = 0, cut = 0;
    int rc = 0;
    while (ino && !rc) {
        if (ino < v->first_ino || ino > v->inodes || ++steps > v->inodes) {
            E4_LOG("the orphan list is damaged at inode %u: run e2fsck on the volume", ino);
            return -EIO;
        }
        const u8 *raw;
        rc = e4_inode_ptr(v, ino, &raw);
        if (rc) break;
        u32 next = e4_le32(raw + 0x14);
        Ext4File *f;
        rc = ext4_file_open(v, ino, &f);
        if (rc) break;
        if (f->nlink == 0) {
            f->doomed = true;                                   /* freed by the close below (the list itself is dropped whole) */
            freed++;
        } else {
            if ((f->mode & E4_S_IFMT) == E4_S_IFREG && f->extents && !f->inline_data) rc = ext4_truncate(f, f->size);
            if (!rc) rc = inode_set_dtime(v, ino, 0);
            cut++;
        }
        ext4_file_close(f);
        ino = next;
    }
    if (rc) return rc;
    v->last_orphan = 0;
    E4_LOG("the volume had an orphan list (files open without a name, or being truncated, when it was last in use): %u inode%s freed, %u truncated at this mount",
           freed, freed == 1 ? "" : "s", cut);
    return ext4_sync(v);
}

int ext4_rw_begin(Ext4Vol *v) {
    if (v->rw) return 0;
    int rc = ext4_rw_check(v, NULL, 0);
    if (rc) return rc;
    v->csum = (v->ro_compat & RO_METADATA_CSUM) != 0;
    v->gdt_csum = !v->csum && (v->ro_compat & RO_GDT_CSUM);
    v->csum_seed = (v->incompat & E4_INCOMPAT_CSUM_SEED) ? e4_le32(v->sb + 0x270) : e4_crc32c(~0u, v->uuid, 16);
    v->gstate = E4_ZALLOC(v->ngroups);
    if (!v->gstate) return -ENOMEM;
    u64 fb = 0, fi = 0;
    for (u32 g = 0; g < v->ngroups; g++) {                      /* the counts are the groups' sums (the superblock's own may lag behind, as Linux keeps them) */
        Gd gd;
        rc = gd_read(v, g, &gd);
        if (rc) { E4_FREE(v->gstate); v->gstate = NULL; return rc; }
        fb += gd.free_b;
        fi += gd.free_i;
    }
    v->free_blocks = fb;
    v->free_inodes = fi;
    v->gen_next = (u32)v->now_sec ^ (v->now_ns << 7) ^ 0x5DEECE66u;
    v->dir_rotor = 0;
    v->wr_err = 0;
    if (v->compat & E4_COMPAT_HAS_JOURNAL) {                    /* a replay left in memory goes to the disk, the journal is set up empty */
        rc = e4j_open(v, NULL, 0);
        if (rc) { E4_FREE(v->gstate); v->gstate = NULL; return rc; }
        v->incompat |= E4_INCOMPAT_RECOVER;                     /* needs_recovery from the mount to the unmount, as Linux keeps it */
    }
    v->rw = true;
    e4_st16(v->sb + 0x34, e4_le16(v->sb + 0x34) + 1);           /* s_mnt_count */
    e4_st32(v->sb + 0x2C, (u32)v->now_sec);                     /* s_mtime; without a journal the state stays "clean" until the first change (mark_in_use) */
    rc = sb_write(v);
    if (!rc) rc = dev_flush(v);
    if (!rc && v->jnl && v->last_orphan) rc = orphans_process(v);
    if (rc) {
        v->rw = false;
        e4j_close(v);
        return rc;
    }
    v->sync_writes = v->n_writes;                               /* (the mount's own superblock is on the disk: nothing for a sync to do yet) */
    return 0;
}

/* Everything to the disk. With a journal: the inodes changed in memory into their blocks, then the running transaction is committed and checkpointed (ext4_journal.c).
 * Without one: every dirty block, the device's own cache, then, when nothing failed, the state "clean" (until the next change); not while an inode without names is
 * still open: on the disk it is a free inode that still holds its blocks until its last close, which only e2fsck could tidy after a crash (no journal, no orphan
 * list), so the volume keeps saying "in use" until then. */
int ext4_sync(Ext4Vol *v) {
    if (!v->rw) return 0;
    badsum_check(v);
    if (v->err) return v->err;                                  /* (e4_error: nothing more is written) */
    bool pending = false;
    for (u32 h = 0; h < E4_OHASH; h++)
        for (Ext4File *f = v->ohash[h]; f; f = f->onext) {
            if (f->idirty) ext4_inode_flush(f);
            if (f->doomed) pending = true;
        }
    if (v->err) return v->err;                                  /* (an inode flush above failed) */
    if (v->jnl) return e4j_commit(v);
    bool wrote = false;
    for (u32 i = 0; i < v->nslots; i++) if (v->slots[i].dirty) { e4_slot_writeback(v, &v->slots[i]); wrote = true; }
    u32 state = (!v->wr_err && !pending) ? (v->state | 1u) : v->state;
    if (!wrote && state == v->state && v->n_writes == v->sync_writes) return v->wr_err;    /* nothing to write, nothing to say: the superblock is left alone (F15) */
    dev_flush(v);
    v->state = state;
    sb_write(v);
    dev_flush(v);
    v->sync_writes = v->n_writes;
    return v->wr_err;
}

/* Has the volume changes that are not on the disk yet (the flusher's question)? A dirty block or an inode changed in memory; with a journal also a block of the
 * running transaction; without one also a write since the last sync (the device's cache, and the state "clean" to write) or a state "not clean" that a sync would
 * make clean. Not the state alone while an inode without names is open: it stays "in use" until the last close, and a sync then has nothing to do (F15: the
 * flusher looked every second; the release that ends it is a change of its own). */
bool ext4_pending(Ext4Vol *v) {
    if (!v->rw || v->err) return false;
    if (v->n_badsum) return true;                               /* a read failed its checksum: the flusher's sync marks the volume (F11) */
    if (v->ndirty) return true;
    if (v->jnl && e4j_pending(v)) return true;
    if (!v->jnl && v->n_writes != v->sync_writes) return true;
    bool doomed = false;
    for (u32 h = 0; h < E4_OHASH; h++)
        for (Ext4File *f = v->ohash[h]; f; f = f->onext) {
            if (f->idirty) return true;
            if (f->doomed) doomed = true;
        }
    return !v->jnl && !(v->state & 1) && !doomed && !v->wr_err;
}

/* fsync(2) and fdatasync(2) of one file. Its data reached the device at write(); what is left is its metadata. On a journaled volume a commit is needed only when the
 * file changed in the running transaction (its inode written into its block in it: mtid; for fdatasync only what reading the data back needs, its size and blocks:
 * dtid), and the commit is the running transaction's, written into the log and not to its places (lazy checkpointing): two flushes. A file whose changes are
 * committed already costs one flush of the device, or none when nothing was written since the last one; other files' changes then stay for the flusher. Without a
 * journal: ext4_sync, the whole volume, as before. */
int ext4_fsync(Ext4File *f, bool datasync) {
    Ext4Vol *v = f->v;
    if (!v->rw) return 0;
    badsum_check(v);
    if (v->err) return v->err;
    if (!v->jnl) return ext4_sync(v);
    if (f->idirty) {
        int rc = ext4_inode_flush(f);
        if (rc) return rc;
    }
    u32 t = datasync && (f->mode & E4_S_IFMT) != E4_S_IFDIR ? f->dtid : f->mtid;     /* (a directory's data are its entries: what fsync needs) */
    bool need = t && t - 1 == e4j_tid(v);
    if (!t) {                                                   /* this open file has no record (it was opened after its last change: the record went with the file */
        u64 ib;                                                 /* that made it): its inode's block in the running transaction says it changed there (or a neighbour did) */
        need = e4_inode_blk(v, f->ino, &ib) != 0 || e4j_running_has(v, ib);
    }
    if (need) {
        /* The commit takes the whole running transaction, so every inode changed in memory goes into its block first, as ext4_sync does: a write leaves its inode
         * (new extents, size, block count) in memory while its blocks are allocated in the transaction already, and a commit without that inode held blocks that
         * nothing owned (the stop point's power cut in the middle of dpkg found them: e2fsck's "block bitmap differences"). */
        for (u32 h = 0; h < E4_OHASH; h++)
            for (Ext4File *g = v->ohash[h]; g; g = g->onext)
                if (g->idirty) ext4_inode_flush(g);
        if (v->err) return v->err;
        return e4j_commit(v);
    }
    int rc = dev_flush(v);
    return rc ? rc : v->wr_err;
}

/* The flusher, when a journaled volume has been quiet for a while: what is pending committed, then the log's transactions to their places, so that a crash finds
 * the volume as it is and nothing to replay. */
int ext4_checkpoint(Ext4Vol *v) {
    if (!v->rw || !v->jnl) return 0;
    int rc = ext4_sync(v);
    if (!rc) rc = e4j_checkpoint(v);
    return rc;
}

bool ext4_log_live(Ext4Vol *v) { return v->rw && !v->err && !v->wr_err && e4j_log_live(v); }

int ext4_rw_end(Ext4Vol *v) {
    if (!v->rw) return 0;
    int rc = ext4_sync(v);
    if (v->jnl && rc && !v->err)                                /* the last commit failed (no memory for it, a write): what came after the commit before it is lost */
        e4_error(v, rc, "the last commit failed at the unmount");
    if (v->jnl && !rc) rc = e4j_checkpoint(v);                  /* the log to its places (a failure keeps it: the next mount replays it, needs_recovery stays) */
    if (v->jnl && !rc && !v->wr_err && !v->err) {               /* the journal is empty: the volume no longer needs recovery, unless orphans wait for the next mount */
        if (v->last_orphan) {
            E4_LOG("inodes without names are still open at the unmount: the volume keeps needs_recovery and the next read-write mount frees them");
        } else {
            v->incompat &= ~E4_INCOMPAT_RECOVER;
            int r2 = sb_write(v);
            if (!r2) r2 = dev_flush(v);
            if (!rc) rc = r2;
        }
    }
    if (v->wr_err) E4_LOG("writing the volume failed (%d): %s (run e2fsck on it)", v->wr_err, v->jnl ? "its journal holds what was committed" : "it stays marked as not cleanly unmounted");
    else if (v->err) E4_LOG("the volume was marked with errors (%d) while it was mounted: run e2fsck on it", v->err);
    v->rw = false;
    e4j_close(v);
    return rc ? rc : v->wr_err ? v->wr_err : v->err;
}
