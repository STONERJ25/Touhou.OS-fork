/*
 * Hostile volumes for the ext4 driver, as the OUTSIDEWORLD volume of phase 4 meets them at every start (review-phase4, 2026-12-08; findings in
 * docs/reviews/2026-12-08-phase4.md, the driver in tests/host/test_ext4_fuzz.py).
 *
 * ext4tool.c's `fuzz` and `wfuzz` damage the blocks that a walk of the intact volume read. This harness also aims at what those never reach:
 *   - the journal of a volume that needs recovery (the boot's read-write mount writes its replay to the disk): the journal superblock's fields, descriptor tags that
 *     name the superblock, the group descriptors, a bitmap, an inode table, the journal itself or blocks past the volume, copies that carry a hostile superblock,
 *     descriptor block, inode table block or directory block to those places, tag flags, revoke records, commit and descriptor headers; with checksums (v2, v3)
 *     the damaged log is given right checksums again three times in four, so that the replay takes it instead of stopping at the first wrong sum;
 *   - the orphan list (the superblock's head and the i_dtime links: chains, loops, inodes still in use, directories, reserved inodes);
 *   - superblock fields one by one, inode fields of the inodes a walk found, hash-tree roots and directory entries;
 *   - the blocks only the writer reads (bitmaps, group descriptors it changes): the generic damage of ext4tool.c is spread over every block the script's own run
 *     on the intact volume read, not only the walk's.
 * Each damaged copy is opened read-only (the replay in memory) and walked; then opened read-write (rw_check, rw_begin: the replay written to the copy, the orphans
 * freed), given the script (tests/host/test_ext4_fuzz.py writes it: the boot's own steps on the volume's etc/, as kernel/fs/mountpolicy.c and init do them, then a
 * package manager's), unmounted, and opened and walked once more. AddressSanitizer and UBSan watch, with 20 s per copy; a write or read past the device is reported
 * (the kernel's block layer would refuse it, but the driver promises never to ask). On a sanitizer report or a hang the damaged copy is kept in the dump directory.
 *
 *   ext4fuzz jseed IMAGE SCRIPT POOL OUTPREFIX [MAX]          copies of IMAGE as a power cut leaves them inside a commit (its commit block written, the checkpoint
 *                                                             not yet): OUTPREFIX.0.img ... (needs_recovery set, a committed transaction in the journal)
 *   ext4fuzz run IMAGE SCRIPT POOL SEED COUNT [--kinds gjosid] [--nmut N] [--dump DIR] [--one ITERSEED]
 *   ext4fuzz replay IMAGE SCRIPT POOL                         one image as it is, through the same steps (to look at a kept copy)
 *
 * The very same driver source as the kernel's (ext4_core.c, ext4_write.c, ext4_journal.c); ext4tool.c is included whole (its main renamed) for its walk, its script
 * runner and its mutations.
 */
#define main ext4tool_main
#include "ext4tool.c"
#undef main

void __sanitizer_set_death_callback(void (*callback)(void));

#ifndef EXT4FUZZ_SLOW_MS
#define EXT4FUZZ_SLOW_MS 5000                                   /* a damaged copy that takes longer is kept as slow-<seed>.img (-DEXT4FUZZ_SLOW_MS=N to look closer) */
#endif

static u32 rbe32(const u8 *p) { return (u32)p[0] << 24 | (u32)p[1] << 16 | (u32)p[2] << 8 | p[3]; }
static u32 rbe16(const u8 *p) { return (u32)p[0] << 8 | p[1]; }
static void wbe32(u8 *p, u32 x) { p[0] = (u8)(x >> 24); p[1] = (u8)(x >> 16); p[2] = (u8)(x >> 8); p[3] = (u8)x; }
static void wbe16(u8 *p, u32 x) { p[0] = (u8)(x >> 8); p[1] = (u8)x; }

/* ---------------------------------------------------------------------------------------------- the device: a copy in memory, every access checked */

typedef struct { u8 *mem; u64 size; } Mem;
static u64 hz_oob_writes, hz_oob_reads, hz_writes;
static int hz_snap_on;                                          /* jseed: copies taken after each commit block */
static const char *hz_snap_prefix;
static u32 hz_snap_n, hz_snap_max;

static int hz_read(void *ctx, u64 off, void *buf, size_t len) {
    Mem *m = ctx;
    if (off > m->size || len > m->size - off) {
        hz_oob_reads++;
        fprintf(stderr, "FINDING: the driver asked to read %zu bytes at %llu, past the device's %llu\n", len, (unsigned long long)off, (unsigned long long)m->size);
        return -EIO;
    }
    memcpy(buf, m->mem + off, len);
    return 0;
}

static void snap_save(const Mem *m) {
    char path[512];
    snprintf(path, sizeof path, "%s.%u.img", hz_snap_prefix, hz_snap_n);
    FILE *f = fopen(path, "wb");
    if (!f) { perror(path); return; }
    fwrite(m->mem, 1, m->size, f);
    fclose(f);
    hz_snap_n++;
}

static int hz_write(void *ctx, u64 off, const void *buf, size_t len) {
    Mem *m = ctx;
    hz_writes++;
    if (off > m->size || len > m->size - off) {
        hz_oob_writes++;
        fprintf(stderr, "FINDING: the driver asked to write %zu bytes at %llu, past the device's %llu\n", len, (unsigned long long)off, (unsigned long long)m->size);
        return -EIO;
    }
    memcpy(m->mem + off, buf, len);
    if (hz_snap_on && len >= 12 && rbe32(buf) == JBD_MAGIC && rbe32((const u8 *)buf + 4) == JBD_COMMIT && hz_snap_n < hz_snap_max) snap_save(m);
    return 0;
}

static int hz_flush(void *ctx) { (void)ctx; return 0; }

static void ctx_mem(Ctx *c, Mem *m, bool rw) {
    memset(c, 0, sizeof *c);
    c->dev.read = hz_read;
    c->dev.ctx = m;
    c->dev.size = m->size;
    c->dev.sector = 512;
    if (rw) { c->dev.write = hz_write; c->dev.flush = hz_flush; }
    c->chunk = 65536;
}

/* ---------------------------------------------------------------------------------------------- what the intact volume looks like */

static u32 g_bs, g_bshift;
static u64 g_blocks, g_sbno, g_gdt0;
static u32 g_inodes, g_ipg, g_isize, g_ngroups, g_desc, g_first_data;
static bool g_64;
#define MAXG 16
static u64 g_bb[MAXG], g_ib[MAXG], g_it[MAXG];
static u32 g_ng_seen;
/* the journal: its blocks in volume blocks, and the log of the intact volume (descriptors with their tags, commits, revokes) */
static u64 *g_jmap;
static u32 g_jn, g_jfirst, g_jmaxlen, g_jstart, g_jseq;
#define MAXL 256
static u32 g_ldesc[MAXL], g_nldesc, g_lcommit[MAXL], g_nlcommit, g_lcopy[4096], g_nlcopy;
/* inodes and directories a walk found */
#define MAXI 1024
static u32 g_ino[MAXI], g_imode[MAXI], g_ni;
static u64 g_dirblk[256];
static u32 g_ndirblk;

static u64 ino_off(u32 ino) {                                   /* byte offset of an inode in the intact volume's tables (0: not one of the groups seen) */
    if (!ino || ino > g_inodes) return 0;
    u32 g = (ino - 1) / g_ipg, k = (ino - 1) % g_ipg;
    if (g >= g_ng_seen || !g_it[g]) return 0;
    return g_it[g] * g_bs + (u64)k * g_isize;
}

static void learn(u8 *img, u64 size) {
    Mem m = { img, size };
    Ctx c;
    ctx_mem(&c, &m, false);
    char why[200];
    if (ext4_vol_open(&c.v, &c.dev, E4_OPEN_NOREPLAY, why, sizeof why)) { fprintf(stderr, "the image does not open: %s\n", why); exit(2); }
    Ext4Vol *v = c.v;
    g_bs = v->bsize;
    g_bshift = v->bshift;
    g_blocks = v->blocks;
    g_inodes = v->inodes;
    g_ipg = v->ipg;
    g_isize = v->inode_size;
    g_ngroups = v->ngroups;
    g_desc = v->desc_size;
    g_first_data = v->first_data_block;
    g_64 = v->desc_size >= 64;
    g_sbno = 1024 >> g_bshift;
    g_gdt0 = (u64)g_first_data + 1;
    g_ng_seen = g_ngroups < MAXG ? g_ngroups : MAXG;
    for (u32 g = 0; g < g_ng_seen; g++) {                       /* (groups of the first descriptor block only, which is all the small seeds have) */
        if ((u64)g * g_desc + g_desc > g_bs) { g_ng_seen = g; break; }
        const u8 *d = img + g_gdt0 * g_bs + (u64)g * g_desc;
        g_bb[g] = e4_le32(d) | (g_64 ? (u64)e4_le32(d + 0x20) << 32 : 0);
        g_ib[g] = e4_le32(d + 4) | (g_64 ? (u64)e4_le32(d + 0x24) << 32 : 0);
        g_it[g] = e4_le32(d + 8) | (g_64 ? (u64)e4_le32(d + 0x28) << 32 : 0);
    }
    /* the journal's blocks */
    if (v->journal_ino) {
        const u8 *raw;
        Ext4File jf;
        memset(&jf, 0, sizeof jf);
        jf.v = v;
        if (!e4_inode_ptr(v, v->journal_ino, &raw) && !e4_decode_inode(v, v->journal_ino, raw, &jf)) {
            u64 n = jf.size >> g_bshift;
            if (n > 65536) n = 65536;
            g_jmap = calloc(n ? n : 1, sizeof *g_jmap);
            for (u64 k = 0; k < n; k++) {
                Ext4Map mp;
                if (ext4_map_block(&jf, k, &mp) || mp.kind != E4_MAP_MAPPED) break;
                g_jmap[k] = mp.pblk;
                g_jn = (u32)k + 1;
            }
            free(jf.inl);
        }
    }
    if (g_jn) {
        const u8 *jsb = img + g_jmap[0] * g_bs;
        g_jmaxlen = rbe32(jsb + 0x10);
        g_jfirst = rbe32(jsb + 0x14);
        g_jseq = rbe32(jsb + 0x18);
        g_jstart = rbe32(jsb + 0x1C);
        u32 inc = rbe32(jsb + 4) == 4 ? rbe32(jsb + 0x28) : 0;
        bool c3 = inc & JBD_FEAT_CSUM3, cs = c3 || (inc & JBD_FEAT_CSUM2), b64 = inc & JBD_FEAT_64BIT;
        u32 tagsz = c3 ? 16 : 8 + (b64 ? 4 : 0) + (cs ? 2 : 0), tail = cs ? 4 : 0;
        if (g_jstart && g_jstart >= g_jfirst && g_jstart < g_jmaxlen && g_jmaxlen <= g_jn) {
            u32 pos = g_jstart, cur = g_jseq;
            for (u32 steps = 0; steps < g_jmaxlen - g_jfirst;) {
                const u8 *b = img + g_jmap[pos] * g_bs;
                if (rbe32(b) != JBD_MAGIC || rbe32(b + 8) != cur) break;
                u32 type = rbe32(b + 4), adv = 1;
                if (type == JBD_COMMIT) { if (g_nlcommit < MAXL) g_lcommit[g_nlcommit++] = pos; cur++; }
                else if (type == JBD_DESCRIPTOR) {
                    if (g_nldesc < MAXL) g_ldesc[g_nldesc++] = pos;
                    u32 o = 12, n = 0;
                    bool last = false;
                    while (!last && o + tagsz <= g_bs - tail) {
                        u32 fl = c3 ? rbe32(b + o + 4) : rbe16(b + o + 6);
                        o += tagsz + ((fl & JBD_TAG_SAME_UUID) ? 0 : 16);
                        last = fl & JBD_TAG_LAST;
                        n++;
                        if (g_nlcopy < 4096) g_lcopy[g_nlcopy++] = g_jfirst + (pos - g_jfirst + n) % (g_jmaxlen - g_jfirst);
                    }
                    adv = 1 + n;
                } else if (type != JBD_REVOKE) break;
                pos = g_jfirst + (pos - g_jfirst + adv) % (g_jmaxlen - g_jfirst);
                steps += adv;
            }
        }
    }
    /* inodes and directory blocks: a walk of the tree (breadth first, bounded) */
    u32 queue[256], qh = 0, qt = 0;
    queue[qt++] = E4_ROOT_INO;
    g_ino[g_ni] = E4_ROOT_INO;
    g_imode[g_ni++] = E4_S_IFDIR;
    while (qh < qt && g_ni < MAXI) {
        Ext4File *d;
        if (ext4_file_open(v, queue[qh++], &d)) continue;
        for (u64 l = 0; l < 4 && g_ndirblk < 256 && l * g_bs < d->size; l++) {
            Ext4Map mp;
            if (!ext4_map_block(d, l, &mp) && mp.kind == E4_MAP_MAPPED) g_dirblk[g_ndirblk++] = mp.pblk;
        }
        u64 cookie = 0;
        Ext4DirEnt e;
        while (g_ni < MAXI && ext4_dir_next(d, &cookie, &e) > 0) {
            Ext4File *f;
            if (ext4_file_open(v, e.ino, &f)) continue;
            g_ino[g_ni] = e.ino;
            g_imode[g_ni++] = f->mode;
            if ((f->mode & E4_S_IFMT) == E4_S_IFDIR && qt < 256) queue[qt++] = e.ino;
            ext4_file_close(f);
        }
        ext4_file_close(d);
    }
    ext4_vol_close(v);
}

/* The metadata blocks: what a walk reads (ext4tool.c's meta_note through the hook), what the script's own run on the intact volume reads and writes (bitmaps,
 * descriptors, the inode tables, directories, extent nodes), and the journal's live blocks. */
static void learn_meta(u8 *img, u64 size, const char *script, const char *pool) {
    u8 *copy = malloc(size);
    memcpy(copy, img, size);
    Mem m = { copy, size };
    Ctx c;
    ctx_mem(&c, &m, true);
    char why[200];
    ext4_meta_hook = meta_note;
    if (!ext4_vol_open(&c.v, &c.dev, 0, why, sizeof why)) {
        u64 n;
        cmd_walk(&c, "/", 1 << 20, true, &n);
        c.v->now_sec = 1767225600ull;
        if (!ext4_rw_check(c.v, why, sizeof why) && !ext4_rw_begin(c.v)) {
            g_ops_quiet = true;
            cmd_ops(&c, script, pool);
            if (c.v) ext4_rw_end(c.v);
        } else fprintf(stderr, "note: the intact volume is not taken read-write: %s\n", why);
        if (c.v) ext4_vol_close(c.v);
    }
    ext4_meta_hook = NULL;
    for (u32 g = 0; g < g_ng_seen; g++) { meta_note(g_bb[g], g_bs); meta_note(g_ib[g], g_bs); }
    for (u32 k = 0; k < g_nldesc; k++) meta_note(g_jmap[g_ldesc[k]], g_bs);
    for (u32 k = 0; k < g_nlcommit; k++) meta_note(g_jmap[g_lcommit[k]], g_bs);
    if (g_jn) meta_note(g_jmap[0], g_bs);
    free(copy);
    meta_live = realloc(meta_live, (meta_n ? meta_n : 1) * sizeof *meta_live);
    for (size_t k = 0; k < meta_n; k++) {
        u32 live = g_bs;
        if (meta_list[k] * g_bs + g_bs <= size) while (live > 1 && img[meta_list[k] * g_bs + live - 1] == 0) live--;
        meta_live[k] = live;
    }
}

/* ---------------------------------------------------------------------------------------------- targeted damage */

static u64 pick_target_block(void) {                           /* a block number a hostile journal tag (or pointer) would name */
    switch (rnd() % 16) {
    case 0: return 0;
    case 1: return g_sbno;
    case 2: return g_gdt0;
    case 3: return g_gdt0 + 1;
    case 4: return g_ng_seen ? g_bb[rnd() % g_ng_seen] : 1;
    case 5: return g_ng_seen ? g_ib[rnd() % g_ng_seen] : 1;
    case 6: return g_ng_seen ? g_it[rnd() % g_ng_seen] + rnd() % 4 : 1;
    case 7: return g_jn ? g_jmap[0] : 0;
    case 8: return g_jn ? g_jmap[rnd() % g_jn] : 0;
    case 9: return g_ndirblk ? g_dirblk[rnd() % g_ndirblk] : 2;
    case 10: return g_blocks - 1;
    case 11: return g_blocks;
    case 12: return g_blocks + 1 + rnd() % 64;
    case 13: return 0xFFFFFFFFull;
    case 14: return (1ull << 32) | (rnd() % 64);
    default: return rnd() % (g_blocks ? g_blocks : 1);
    }
}

static u64 pick_value(u64 orig, u32 width) {
    static const u64 ext[] = { 0, 1, 2, 3, 7, 8, 11, 12, 0x7F, 0x80, 0xFF, 0x100, 0x7FFF, 0x8000, 0xFFFF, 0x10000, 0x7FFFFFFF, 0x80000000ull, 0xFFFFFFFFull };
    u64 x;
    switch (rnd() % 6) {
    case 0: x = orig + 1; break;
    case 1: x = orig - 1; break;
    case 2: x = orig * 2; break;
    case 3: x = orig / 2; break;
    case 4: x = rnd(); break;
    default: x = ext[rnd() % (sizeof ext / sizeof *ext)]; break;
    }
    if (width < 8) x &= (1ull << (8 * width)) - 1;
    return x;
}

static void put_le(u8 *p, u32 width, u64 x) { for (u32 i = 0; i < width; i++) p[i] = (u8)(x >> (8 * i)); }
static u64 get_le(const u8 *p, u32 width) { u64 x = 0; for (u32 i = 0; i < width; i++) x |= (u64)p[i] << (8 * i); return x; }

/* superblock fields (offset, width): the geometry, the features, the journal's inode, the orphan list, the descriptor size, flex groups */
static const u16 SBF[][2] = { { 0x00, 4 }, { 0x04, 4 }, { 0x08, 4 }, { 0x0C, 4 }, { 0x10, 4 }, { 0x14, 4 }, { 0x18, 4 }, { 0x1C, 4 }, { 0x20, 4 }, { 0x24, 4 },
                              { 0x28, 4 }, { 0x3A, 2 }, { 0x4C, 4 }, { 0x54, 4 }, { 0x58, 2 }, { 0x5C, 4 }, { 0x60, 4 }, { 0x64, 4 }, { 0xCE, 2 }, { 0xE0, 4 },
                              { 0xE4, 4 }, { 0xE8, 4 }, { 0xFC, 1 }, { 0xFE, 2 }, { 0x104, 4 }, { 0x150, 4 }, { 0x15C, 2 }, { 0x160, 4 }, { 0x174, 1 }, { 0x270, 4 } };

static void mut_super_bytes(u8 *sb) {                           /* sb: the 1024 bytes of a superblock */
    u32 k = (u32)(rnd() % (sizeof SBF / sizeof *SBF));
    u32 off = SBF[k][0], w = SBF[k][1];
    u64 orig = get_le(sb + off, w);
    if ((off == 0x5C || off == 0x60 || off == 0x64) && rnd() % 2) put_le(sb + off, w, orig ^ (1ull << (rnd() % 20)));   /* a feature bit */
    else put_le(sb + off, w, pick_value(orig, w));
}

static void mut_super(u8 *w) {
    u32 n = 1 + (u32)(rnd() % 3);
    for (u32 i = 0; i < n; i++) mut_super_bytes(w + 1024);
    if (rnd() % 4 == 0) { u32 f = e4_le32(w + 1024 + 0x60); e4_st32(w + 1024 + 0x60, f | E4_INCOMPAT_RECOVER); }  /* and says it needs recovery */
}

/* inode fields: mode, owner, size, dtime, links, blocks, flags, the extent header and first extent, the attribute block, size high, extra size */
static const u16 INF[][2] = { { 0x00, 2 }, { 0x02, 2 }, { 0x04, 4 }, { 0x14, 4 }, { 0x1A, 2 }, { 0x1C, 4 }, { 0x20, 4 }, { 0x28, 2 }, { 0x2A, 2 }, { 0x2C, 2 },
                              { 0x2E, 2 }, { 0x30, 4 }, { 0x34, 4 }, { 0x38, 2 }, { 0x3A, 2 }, { 0x3C, 4 }, { 0x40, 4 }, { 0x68, 4 }, { 0x6C, 4 }, { 0x74, 2 },
                              { 0x76, 2 }, { 0x80, 2 } };
static const u32 IFLAGS[] = { 0x1000, 0x80000, 0x10000000, 0x40000, 0x800, 0x40000000, 0x200000, 0x10, 0x20 };

static void mut_inode_at(u8 *w, u64 size, u64 off) {
    if (!off || off + 256 > size) return;
    u8 *ip = w + off;
    switch (rnd() % 4) {
    case 0: {                                                   /* the type */
        static const u16 types[] = { 0x4000, 0x8000, 0xA000, 0x2000, 0x6000, 0x1000, 0xC000, 0x0000, 0xF000 };
        e4_st16(ip, (e4_le16(ip) & 07777) | types[rnd() % 9]);
        break;
    }
    case 1: e4_st32(ip + 0x20, e4_le32(ip + 0x20) ^ IFLAGS[rnd() % (sizeof IFLAGS / sizeof *IFLAGS)]); break;
    default: {
        u32 k = (u32)(rnd() % (sizeof INF / sizeof *INF));
        u32 o = INF[k][0], wd = INF[k][1];
        if (o + wd > g_isize) break;
        put_le(ip + o, wd, pick_value(get_le(ip + o, wd), wd));
        break;
    }
    }
}

static void mut_inode(u8 *w, u64 size) {
    static const u32 special[] = { 1, 2, 5, 7, 8, 11 };
    u32 ino = (g_ni && rnd() % 4) ? g_ino[rnd() % g_ni] : special[rnd() % 6];
    mut_inode_at(w, size, ino_off(ino));
}

/* the orphan list: a head in the superblock, links in i_dtime; chains through live files, directories, reserved inodes, loops */
static void mut_orphans(u8 *w, u64 size) {
    u32 chain[6], n = 2 + (u32)(rnd() % 4);
    for (u32 i = 0; i < n; i++) {
        switch (rnd() % 5) {
        case 0: chain[i] = (u32)(rnd() % (g_inodes + 2)); break;
        case 1: chain[i] = 2 + (u32)(rnd() % 10); break;
        default: chain[i] = g_ni ? g_ino[rnd() % g_ni] : 12; break;
        }
    }
    e4_st32(w + 1024 + 0xE8, chain[0]);
    for (u32 i = 0; i < n; i++) {
        u64 o = ino_off(chain[i]);
        if (!o || o + 0x20 > size) continue;
        u32 next = i + 1 < n ? chain[i + 1] : (rnd() % 2 ? chain[rnd() % n] : 0);         /* the last one: the end, or a loop */
        e4_st32(w + o + 0x14, next);
        if (rnd() % 2) e4_st16(w + o + 0x1A, 0);                                            /* links: 0 (freed at the mount), or kept (truncated) */
    }
}

/* directories: entries in their blocks (record length, name length, inode, type) and hash-tree roots and nodes (levels, counts, limits, pointers back to block 0) */
static void mut_dir(u8 *w, u64 size) {
    if (!g_ndirblk) return;
    u64 b = g_dirblk[rnd() % g_ndirblk];
    if ((b + 1) * g_bs > size) return;
    u8 *p = w + b * g_bs;
    switch (rnd() % 6) {
    case 0: case 1: {                                           /* an entry: walk to the k-th */
        u32 o = 0, k = (u32)(rnd() % 16);
        for (u32 i = 0; i < k && o + 8 <= g_bs; i++) {
            u32 rl = e4_le16(p + o + 4);
            if (rl < 8 || o + rl >= g_bs) break;
            o += rl;
        }
        if (o + 8 > g_bs) break;
        switch (rnd() % 4) {
        case 0: e4_st16(p + o + 4, (u32)pick_value(e4_le16(p + o + 4), 2)); break;
        case 1: p[o + 6] = (u8)pick_value(p[o + 6], 1); break;
        case 2: e4_st32(p + o, (u32)(rnd() % 3 ? (g_ni ? g_ino[rnd() % g_ni] : 2) : pick_value(e4_le32(p + o), 4))); break;
        default: p[o + 7] = (u8)(rnd() % 16); break;
        }
        break;
    }
    case 2:                                                     /* dx_root_info: hash version, info length, levels, flags */
        if (g_bs >= 0x28) { u32 o = 0x18 + 4 + (u32)(rnd() % 4); p[o] = (u8)pick_value(p[o], 1); }
        break;
    case 3:                                                     /* the root's limit and count */
        if (g_bs >= 0x28) { u32 o = 0x20 + 2 * (u32)(rnd() % 2); e4_st16(p + o, (u32)pick_value(e4_le16(p + o), 2)); }
        break;
    case 4: {                                                   /* a pointer of the root's index back to block 0 (the root), or past the directory */
        u32 cnt = e4_le16(p + 0x22), k = cnt ? (u32)(rnd() % cnt) : 0;
        u32 o = k == 0 ? 0x24 : 0x20 + 8 * k + 4;
        if (o + 4 <= g_bs) e4_st32(p + o, rnd() % 2 ? 0 : (u32)pick_value(e4_le32(p + o), 4));
        break;
    }
    default: {                                                  /* an interior node's count, limit or child (offset 8 of a node whose first entry covers the block) */
        u32 o = 8 + (u32)(rnd() % 12);
        if (o + 4 <= g_bs) put_le(p + o, 2, pick_value(get_le(p + o, 2), 2));
        break;
    }
    }
}

/* ---- the journal ---- */

static u8 *jblk(u8 *w, u64 size, u32 pos) {
    if (pos >= g_jn) return NULL;
    u64 b = g_jmap[pos];
    return (b + 1) * g_bs <= size ? w + b * g_bs : NULL;
}

/* Checksums of the live log made right again (csum v2 or v3), from the damaged journal superblock: the tags (each copy as stored, with its transaction's number), the
 * descriptor and revoke tails, the commit blocks, and the journal superblock's own. */
static void jfix(u8 *w, u64 size) {
    u8 *jsb = jblk(w, size, 0);
    if (!jsb || rbe32(jsb) != JBD_MAGIC || rbe32(jsb + 4) != 4) return;
    u32 inc = rbe32(jsb + 0x28);
    bool c3 = inc & JBD_FEAT_CSUM3, cs = c3 || (inc & JBD_FEAT_CSUM2), b64 = inc & JBD_FEAT_64BIT;
    if (!cs) return;
    u32 seed = e4_crc32c(~0u, jsb + 0x30, 16);
    u32 first = rbe32(jsb + 0x14), maxlen = rbe32(jsb + 0x10), start = rbe32(jsb + 0x1C), cur = rbe32(jsb + 0x18);
    u32 tagsz = c3 ? 16 : 8 + (b64 ? 4 : 0) + 2;
    if (start && first && first < maxlen && start >= first && start < maxlen && maxlen <= g_jn) {
        u32 pos = start;
        for (u32 steps = 0; steps < maxlen - first && steps < 8192;) {
            u8 *b = jblk(w, size, pos);
            if (!b || rbe32(b) != JBD_MAGIC || rbe32(b + 8) != cur) break;
            u32 type = rbe32(b + 4), adv = 1;
            if (type == JBD_COMMIT) {
                wbe32(b + 0x10, 0);
                wbe32(b + 0x10, e4_crc32c(seed, b, g_bs));
                cur++;
            } else if (type == JBD_REVOKE) {
                wbe32(b + g_bs - 4, 0);
                wbe32(b + g_bs - 4, e4_crc32c(seed, b, g_bs));
            } else if (type == JBD_DESCRIPTOR) {
                u32 o = 12, n = 0;
                bool last = false;
                while (!last && o + tagsz <= g_bs - 4 && n < maxlen) {
                    u8 *t = b + o;
                    u32 fl = c3 ? rbe32(t + 4) : rbe16(t + 6);
                    n++;
                    u8 *data = jblk(w, size, first + (u32)(((u64)(pos - first) + n) % (maxlen - first)));
                    if (data) {
                        u8 sq[4];
                        wbe32(sq, cur);
                        u32 sum = e4_crc32c(e4_crc32c(seed, sq, 4), data, g_bs);
                        if (c3) wbe32(t + 12, sum); else wbe16(t + 4, sum & 0xFFFF);
                    }
                    o += tagsz + ((fl & JBD_TAG_SAME_UUID) ? 0 : 16);
                    last = fl & JBD_TAG_LAST;
                }
                wbe32(b + g_bs - 4, 0);
                wbe32(b + g_bs - 4, e4_crc32c(seed, b, g_bs));
                adv = 1 + n;
            } else break;
            pos = first + (u32)(((u64)(pos - first) + adv) % (maxlen - first));
            steps += adv;
        }
    }
    wbe32(jsb + 0xFC, 0);
    wbe32(jsb + 0xFC, e4_crc32c(~0u, jsb, 1024));
}

/* the k-th tag of a descriptor block: its offset (0: none) */
static u32 tag_at(const u8 *b, u32 k, u32 tagsz, bool c3) {
    u32 o = 12;
    for (u32 i = 0; o + tagsz <= g_bs; i++) {
        if (i == k) return o;
        u32 fl = c3 ? rbe32(b + o + 4) : rbe16(b + o + 6);
        if (fl & JBD_TAG_LAST) return 0;
        o += tagsz + ((fl & JBD_TAG_SAME_UUID) ? 0 : 16);
    }
    return 0;
}

static void mut_journal(u8 *w, u64 size) {
    u8 *jsb = jblk(w, size, 0);
    if (!jsb) return;
    u32 inc = rbe32(jsb + 0x28);
    bool c3 = inc & JBD_FEAT_CSUM3, cs = c3 || (inc & JBD_FEAT_CSUM2), b64 = inc & JBD_FEAT_64BIT;
    u32 tagsz = c3 ? 16 : 8 + (b64 ? 4 : 0) + (cs ? 2 : 0);
    u8 *desc = g_nldesc ? jblk(w, size, g_ldesc[rnd() % g_nldesc]) : NULL;
    u32 ntags = 0;
    if (desc) while (ntags < 512 && tag_at(desc, ntags, tagsz, c3)) ntags++;
    u32 op = (u32)(rnd() % 11);
    if (!desc && op != 2 && op != 10) op = 2;
    switch (op) {
    case 0: case 1: {                                           /* a tag names another block */
        u32 o = tag_at(desc, (u32)(rnd() % ntags), tagsz, c3);
        u64 b = pick_target_block();
        wbe32(desc + o, (u32)b);
        if (b64) wbe32(desc + o + 8, (u32)(b >> 32));
        break;
    }
    case 2: {                                                   /* a journal superblock field */
        static const u16 jf[] = { 0x0C, 0x10, 0x14, 0x18, 0x1C, 0x20, 0x24, 0x28, 0x2C, 0x40, 0x44 };
        u32 o = jf[rnd() % (sizeof jf / sizeof *jf)];
        u32 x = rbe32(jsb + o);
        if (o >= 0x24 && o <= 0x2C && rnd() % 2) x ^= 1u << (rnd() % 8);
        else if (o == 0x1C && rnd() % 2) x = g_jfirst + (u32)(rnd() % 4);
        else x = (u32)pick_value(x, 4);
        wbe32(jsb + o, x);
        if (rnd() % 2) e4_st32(w + 1024 + 0x60, e4_le32(w + 1024 + 0x60) | E4_INCOMPAT_RECOVER);
        break;
    }
    case 3: case 4: case 5: case 6: {                           /* a copy carries a hostile block to a place that matters */
        u32 k = (u32)(rnd() % ntags), o = tag_at(desc, k, tagsz, c3);
        u32 lp = 0;                                             /* the descriptor's position in the log: its k-th copy is k + 1 blocks behind it */
        for (u32 i = 0; i < g_nldesc; i++) if (jblk(w, size, g_ldesc[i]) == desc) lp = g_ldesc[i];
        u8 *copy = jblk(w, size, g_jfirst + (lp - g_jfirst + 1 + k) % (g_jmaxlen - g_jfirst));
        if (!copy) break;
        u64 target;
        if (op == 3) {                                          /* a superblock with damaged geometry over the superblock */
            target = g_sbno;
            memcpy(copy, w + g_sbno * g_bs, g_bs);
            u8 *sb = copy + (1024 & (g_bs - 1));
            for (u32 i = 0, n = 1 + (u32)(rnd() % 3); i < n; i++) mut_super_bytes(sb);
        } else if (op == 4) {                                   /* group descriptors whose bitmaps or inode table point elsewhere */
            target = g_gdt0;
            memcpy(copy, w + g_gdt0 * g_bs, g_bs);
            u32 g = g_ng_seen ? (u32)(rnd() % g_ng_seen) : 0, f = (u32)(rnd() % 3) * 4;
            u64 nb = pick_target_block();
            e4_st32(copy + (u64)g * g_desc + f, (u32)nb);
            if (g_64) e4_st32(copy + (u64)g * g_desc + 0x20 + f, (u32)(nb >> 32));
            if (rnd() % 3 == 0) e4_st16(copy + (u64)g * g_desc + 0x0C + 2 * (rnd() % 3), (u32)rnd());
        } else if (op == 5) {                                   /* an inode table block with a damaged inode */
            u32 ino = g_ni ? g_ino[rnd() % g_ni] : 2;
            u64 io = ino_off(ino);
            if (!io) break;
            target = io / g_bs;
            u8 *saved = malloc(g_bs);
            memcpy(saved, w + target * g_bs, g_bs);
            mut_inode_at(w, size, io);                          /* damage the real one, take the damaged block as the copy, put the real one back */
            memcpy(copy, w + target * g_bs, g_bs);
            memcpy(w + target * g_bs, saved, g_bs);
            free(saved);
        } else {                                                /* a directory block with damaged entries */
            if (!g_ndirblk) break;
            u32 pick = (u32)(rnd() % g_ndirblk);
            target = g_dirblk[pick];
            u8 *saved = malloc(g_bs);
            memcpy(saved, w + target * g_bs, g_bs);
            u64 first = g_dirblk[0];                            /* mut_dir damages a block of the list: make the list this one block for the call */
            u32 nd = g_ndirblk;
            g_dirblk[0] = target;
            g_ndirblk = 1;
            mut_dir(w, size);
            g_ndirblk = nd;
            g_dirblk[0] = first;
            memcpy(copy, w + target * g_bs, g_bs);
            memcpy(w + target * g_bs, saved, g_bs);
            free(saved);
        }
        if (rbe32(copy) == JBD_MAGIC) { wbe32(copy, 0); }      /* (stored escaped) */
        wbe32(desc + o, (u32)target);
        if (b64) wbe32(desc + o + 8, (u32)(target >> 32));
        break;
    }
    case 7: {                                                   /* tag flags */
        u32 o = tag_at(desc, (u32)(rnd() % ntags), tagsz, c3);
        u32 bit = 1u << (rnd() % 4);
        if (c3) wbe32(desc + o + 4, rbe32(desc + o + 4) ^ bit); else wbe16(desc + o + 6, rbe16(desc + o + 6) ^ bit);
        break;
    }
    case 8: {                                                   /* the headers: sequence, type */
        u8 *b = rnd() % 2 ? desc : (g_nlcommit ? jblk(w, size, g_lcommit[rnd() % g_nlcommit]) : desc);
        if (!b) break;
        if (rnd() % 2) wbe32(b + 8, rbe32(b + 8) + (rnd() % 2 ? 1 : (u32)-1));
        else wbe32(b + 4, (u32)(rnd() % 6));
        break;
    }
    case 9: {                                                   /* a revoke block in the place of a commit or copy: records naming the superblock, a descriptor block ... */
        u8 *b = g_nlcommit ? jblk(w, size, g_lcommit[rnd() % g_nlcommit]) : NULL;
        if (!b) break;
        u32 seq = rbe32(b + 8);
        memset(b, 0, g_bs);
        wbe32(b, JBD_MAGIC);
        wbe32(b + 4, JBD_REVOKE);
        wbe32(b + 8, seq);
        u32 rw = b64 ? 8 : 4, n = 1 + (u32)(rnd() % 8);
        u32 used = 16 + n * rw;
        if (rnd() % 4 == 0) used = (u32)pick_value(used, 4);
        wbe32(b + 12, used);
        for (u32 i = 0; i < n && 16 + (i + 1) * rw <= g_bs; i++) {
            u64 t = pick_target_block();
            if (b64) { wbe32(b + 16 + i * rw, (u32)(t >> 32)); wbe32(b + 20 + i * rw, (u32)t); } else wbe32(b + 16 + i * rw, (u32)t);
        }
        break;
    }
    default: {                                                  /* the journal's own inode: its size or its first extent (the journal then lies over other blocks) */
        u64 io = ino_off(e4_le32(w + 1024 + 0xE0));
        if (!io || io + 0x40 > size) break;
        if (rnd() % 2) put_le(w + io + 0x3C, 4, pick_target_block());   /* ee_start_lo of the first extent */
        else put_le(w + io + 0x04, 4, pick_value(get_le(w + io + 0x04, 4), 4));
        break;
    }
    }
    if (cs && rnd() % 4) jfix(w, size);
}

/* ---------------------------------------------------------------------------------------------- one damaged copy, through the boot's steps */

static const char *g_script, *g_pool, *g_dump = "/tmp";
static u64 g_iterseed;
static u8 *g_cur;
static u64 g_cur_size;
static char g_why_last[200];

static void dump_cur(const char *what) {
    char path[600];
    snprintf(path, sizeof path, "%s/%s-%016llx.img", g_dump, what, (unsigned long long)g_iterseed);
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) return;
    for (u64 done = 0; done < g_cur_size;) {
        ssize_t n = write(fd, g_cur + done, g_cur_size - done);
        if (n <= 0) break;
        done += (u64)n;
    }
    close(fd);
    char m[700];
    int n = snprintf(m, sizeof m, "ext4fuzz: %s at iteration seed %016llx: the damaged copy (before the run) is %s\n", what, (unsigned long long)g_iterseed, path);
    if (write(2, m, (size_t)n)) {}
}

static u8 *g_pristine_cur;                                      /* the damaged copy as it was before the run changed it (what dump_cur writes) */

static void on_death(void) { if (g_pristine_cur) { g_cur = g_pristine_cur; dump_cur("crash"); } }
static void on_hang(int sig) {
    (void)sig;
    if (g_pristine_cur) { g_cur = g_pristine_cur; dump_cur("hang"); }
    _exit(99);
}

typedef struct { u64 ro_open, rw_open, rw_begin, remount_fail, ops_err, replayed, replayed_blocks; } Stats;

static void run_one(u8 *w, u64 size, Stats *st) {
    char why[200];
    Mem m = { w, size };
    Ctx c;
    /* 1. read only: the replay in memory, a walk with every file read */
    ctx_mem(&c, &m, false);
    if (!ext4_vol_open(&c.v, &c.dev, 0, why, sizeof why)) {
        st->ro_open++;
        if (c.v->jr_done && c.v->jr_trans) { st->replayed++; st->replayed_blocks += c.v->jr_blocks; }    /* (the damaged journal was taken: its copies are read) */
        u64 n;
        cmd_walk(&c, "/", 1 << 20, true, &n);
        Ext4Stat sf;
        ext4_statfs(c.v, &sf);
        ext4_vol_close(c.v);
    }
    /* 2. read-write: what storage_mount_outside_world's mount does (the replay written, the orphans), then the script, the unmount */
    ctx_mem(&c, &m, true);
    if (!ext4_vol_open(&c.v, &c.dev, 0, why, sizeof why)) {
        st->rw_open++;
        c.v->now_sec = 1767225600ull;
        if (!ext4_rw_check(c.v, why, sizeof why) && !ext4_rw_begin(c.v)) {
            st->rw_begin++;
            u64 e0 = g_ops_errors;
            int r = cmd_ops(&c, g_script, g_pool);
            if (r) st->remount_fail++;
            st->ops_err += g_ops_errors - e0;
            if (c.v) ext4_rw_end(c.v);
        } else snprintf(g_why_last, sizeof g_why_last, "%s", why);
        if (c.v) ext4_vol_close(c.v);
    }
    /* 3. what the writer left, read again */
    ctx_mem(&c, &m, false);
    if (!ext4_vol_open(&c.v, &c.dev, 0, why, sizeof why)) {
        u64 n;
        cmd_walk(&c, "/", 1 << 20, true, &n);
        ext4_vol_close(c.v);
    }
}

static int cmd_run(const char *img, u64 seed, u64 count, const char *kinds, u32 nmut, bool one, u64 oneseed) {
    u8 *orig;
    u64 size;
    if (load_all(img, &orig, &size)) { fprintf(stderr, "cannot read %s\n", img); return 2; }
    learn(orig, size);
    learn_meta(orig, size, g_script, g_pool);
    fprintf(stderr, "ext4fuzz: %s: %u-byte blocks, %llu blocks, %u inodes, %u groups; journal %u blocks (log from %u, %u descriptors, %u commits, %u copies); "
            "%u inodes and %u directory blocks known; %zu metadata blocks\n", img, g_bs, (unsigned long long)g_blocks, g_inodes, g_ngroups, g_jn, g_jstart,
            g_nldesc, g_nlcommit, g_nlcopy, g_ni, g_ndirblk, meta_n);
    u64 last = size;
    while (last > 4096) {
        bool zero = true;
        for (u64 i = 0; i < 4096 && zero; i++) zero = orig[last - 4096 + i] == 0;
        if (!zero) break;
        last -= 4096;
    }
    u8 *work = malloc(size), *pristine = malloc(size);
    g_cur_size = size;
    __sanitizer_set_death_callback(on_death);
    signal(SIGALRM, on_hang);
    g_ops_quiet = true;
    Stats st;
    memset(&st, 0, sizeof st);
    rng_state = seed * 0x9E3779B97F4A7C15ull + 7;
    u64 kind_count[6] = { 0 };
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    u64 maxms = 0;
    for (u64 it = 0; it < count; it++) {
        g_iterseed = one ? oneseed : rnd();
        u64 saved_state = rng_state;
        rng_state = g_iterseed | 1;
        memcpy(work, orig, size);
        u32 nk = 1 + (u32)(rnd() % 3);
        for (u32 q = 0; q < nk; q++) {
            char k = kinds[rnd() % strlen(kinds)];
            switch (k) {
            case 'g': mutate_image(work, size, last, g_bs, nmut, false); kind_count[0]++; break;
            case 'j': mut_journal(work, size); kind_count[1]++; break;
            case 'o': mut_orphans(work, size); kind_count[2]++; break;
            case 's': mut_super(work); kind_count[3]++; break;
            case 'i': for (u32 r = 0, n = 1 + (u32)(rnd() % 3); r < n; r++) mut_inode(work, size); kind_count[4]++; break;
            case 'd': for (u32 r = 0, n = 1 + (u32)(rnd() % 3); r < n; r++) mut_dir(work, size); kind_count[5]++; break;
            default: break;
            }
        }
        memcpy(pristine, work, size);
        g_pristine_cur = pristine;
        struct timespec a, b;
        clock_gettime(CLOCK_MONOTONIC, &a);
        alarm(20);
        run_one(work, size, &st);
        alarm(0);
        clock_gettime(CLOCK_MONOTONIC, &b);
        u64 ms = (u64)((b.tv_sec - a.tv_sec) * 1000 + (b.tv_nsec - a.tv_nsec) / 1000000);
        if (ms > maxms) maxms = ms;
        if (ms > EXT4FUZZ_SLOW_MS) { g_cur = pristine; dump_cur("slow"); }
        rng_state = saved_state;
        if (one) break;
        if ((it + 1) % 2000 == 0) {
            clock_gettime(CLOCK_MONOTONIC, &t1);
            fprintf(stderr, "ext4fuzz: %llu iterations, %.0f s\n", (unsigned long long)(it + 1), (double)(t1.tv_sec - t0.tv_sec));
        }
    }
    clock_gettime(CLOCK_MONOTONIC, &t1);
    printf("ext4fuzz: %s: %llu iterations in %.0f s (slowest %llu ms): %llu opened read-only (%llu with a journal replayed, %llu copies), %llu opened for writing, "
           "%llu written (%llu operations failed, %llu remounts refused), damage g%llu j%llu o%llu s%llu i%llu d%llu; past the device: %llu writes, %llu reads asked\n",
           img, (unsigned long long)count, (double)(t1.tv_sec - t0.tv_sec), (unsigned long long)maxms, (unsigned long long)st.ro_open, (unsigned long long)st.replayed,
           (unsigned long long)st.replayed_blocks, (unsigned long long)st.rw_open, (unsigned long long)st.rw_begin,
           (unsigned long long)st.ops_err, (unsigned long long)st.remount_fail, (unsigned long long)kind_count[0], (unsigned long long)kind_count[1],
           (unsigned long long)kind_count[2], (unsigned long long)kind_count[3], (unsigned long long)kind_count[4], (unsigned long long)kind_count[5],
           (unsigned long long)hz_oob_writes, (unsigned long long)hz_oob_reads);
    free(work);
    free(pristine);
    free(orig);
    return hz_oob_writes || hz_oob_reads ? 1 : 0;
}

/* Copies of IMAGE as a power cut inside a commit leaves them: the script runs on a copy in memory, and right after each commit block is written (the transaction
 * is committed, its checkpoint not begun) the whole copy is saved. */
static int cmd_jseed(const char *img, const char *prefix, u32 max) {
    u8 *orig;
    u64 size;
    if (load_all(img, &orig, &size)) { fprintf(stderr, "cannot read %s\n", img); return 2; }
    Mem m = { orig, size };
    Ctx c;
    ctx_mem(&c, &m, true);
    char why[200];
    if (ext4_vol_open(&c.v, &c.dev, 0, why, sizeof why)) { fprintf(stderr, "the image does not open: %s\n", why); return 2; }
    c.v->now_sec = 1767225600ull;
    if (ext4_rw_check(c.v, why, sizeof why) || ext4_rw_begin(c.v)) { fprintf(stderr, "not writable: %s\n", why); return 2; }
    hz_snap_on = 1;
    hz_snap_prefix = prefix;
    hz_snap_max = max;
    g_ops_quiet = true;
    cmd_ops(&c, g_script, g_pool);
    hz_snap_on = 0;
    if (c.v) { ext4_rw_end(c.v); ext4_vol_close(c.v); }
    printf("jseed: %u copies taken inside commits\n", hz_snap_n);
    free(orig);
    return hz_snap_n ? 0 : 1;
}

static int cmd_replay(const char *img) {
    u8 *orig;
    u64 size;
    if (load_all(img, &orig, &size)) { fprintf(stderr, "cannot read %s\n", img); return 2; }
    Stats st;
    memset(&st, 0, sizeof st);
    g_ops_quiet = true;
    g_cur_size = size;
    alarm(60);
    signal(SIGALRM, on_hang);
    run_one(orig, size, &st);
    alarm(0);
    printf("replay: opened read-only %llu, for writing %llu, written %llu (%llu operations failed%s%s)\n", (unsigned long long)st.ro_open, (unsigned long long)st.rw_open,
           (unsigned long long)st.rw_begin, (unsigned long long)st.ops_err, st.rw_begin ? "" : "; refused: ", st.rw_begin ? "" : g_why_last);
    free(orig);
    return 0;
}

int main(int argc, char **argv) {
    crc_init();
    if (argc < 5) { fprintf(stderr, "usage: see the header of tests/host/ext4fuzz.c\n"); return 2; }
    const char *cmd = argv[1], *img = argv[2];
    g_script = argv[3];
    g_pool = argv[4];
    if (!strcmp(cmd, "jseed")) return argc > 5 ? cmd_jseed(img, argv[5], argc > 6 ? (u32)strtoul(argv[6], NULL, 0) : 8) : 2;
    if (!strcmp(cmd, "replay")) return cmd_replay(img);
    if (strcmp(cmd, "run") || argc < 7) return 2;
    u64 seed = strtoull(argv[5], NULL, 0), count = strtoull(argv[6], NULL, 0), oneseed = 0;
    const char *kinds = "gjosid";
    u32 nmut = 3;
    bool one = false;
    for (int i = 7; i < argc; i++) {
        if (!strcmp(argv[i], "--kinds") && i + 1 < argc) kinds = argv[++i];
        else if (!strcmp(argv[i], "--nmut") && i + 1 < argc) nmut = (u32)strtoul(argv[++i], NULL, 0);
        else if (!strcmp(argv[i], "--dump") && i + 1 < argc) g_dump = argv[++i];
        else if (!strcmp(argv[i], "--one") && i + 1 < argc) { one = true; oneseed = strtoull(argv[++i], NULL, 16); }
        else { fprintf(stderr, "unknown option %s\n", argv[i]); return 2; }
    }
    return cmd_run(img, seed, count, kinds, nmut, one, oneseed);
}
