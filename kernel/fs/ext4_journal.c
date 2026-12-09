/*
 * The ext4 journal (jbd2) as this driver writes it (docs/EXT4.md, "The journal" and "Lazy checkpointing"; docs/UNIFIED_ROOT.md, phase 3b). The reader replays a
 * journal in memory (ext4_core.c, journal_replay); this file writes one: the metadata of a read-write mount goes through the journal in ordered mode, so that a crash
 * at any write leaves a volume that replays (here, or with e2fsck) to a consistent one.
 *
 * Sources: the jbd2 part of the ext4 disk layout document (the journal superblock, descriptor, commit and revoke blocks, the tags and the checksums of csum v2 and v3),
 * checked against transactions that debugfs's own journal writer makes (`jo -c -v 3`, `jw`, `jc`) and against e2fsck, which replays what this file writes in the
 * tests. No code of Linux or e2fsprogs was read.
 *
 * The design:
 *   - One running transaction. Every metadata block the writer changes is a block of it: a dirty slot of the reader's cache, or, once its slot is wanted for another
 *     block, an entry of the transaction's own table (e4j_put; e4_bget takes it back on the next miss, so the newest copy is always the one read). Nothing of a running
 *     transaction ever goes to its place before the transaction is committed.
 *   - The commit (sync(2), fsync, the glue's flusher every 5 s, the unmount; and before an operation when the transaction has grown past a quarter of the journal)
 *     writes the transaction into the log behind the transactions already there (descriptor blocks, the copies), flushes the device, writes the commit block and
 *     flushes again. That is all an fsync costs: the blocks stay where they are, and the newest committed copy of each is kept in memory (the checkpoint table, which
 *     e4_bget reads before the disk).
 *   - The checkpoint writes the table's blocks to their places, flushes, and marks the log empty in the journal's superblock: when the next transaction does not fit
 *     behind the others, when the table holds more than CKPT_MAX blocks, when the volume has been quiet for a while (the glue's flusher), and at the unmount. A replay
 *     after a crash applies every committed transaction of the log in order (the reader's journal_replay, or e2fsck's).
 *   - A block that the log holds a copy of and that is then freed is not handed out again before the checkpoint (the second busy list): a replay would write the old
 *     copy over whatever the block had become. (Linux writes revoke records instead; this driver does not need them, and the replay still honours those of a journal
 *     that Linux wrote.) A block freed in the running transaction is not handed out before the commit (the first busy list): in ordered mode data written into it
 *     would overwrite what the committed state still says the block holds.
 *   - Ordered mode: file data goes to its blocks at write() (ext4_write.c), before the commit that makes the metadata point at them, and the first flush of the commit
 *     makes it durable before the commit block.
 *   - The superblock's block is a block of every transaction (the free counts and the orphan list's head travel with the metadata they describe). needs_recovery is
 *     set at the read-write mount and cleared at the unmount, after the last checkpoint, as Linux does; the state stays "clean" (e2fsck replays the journal instead
 *     of checking everything).
 *   - A transaction larger than the journal (one operation that changes more metadata blocks than the journal holds: a truncation of an enormous file of tiny extents
 *     on a volume with a small journal) is written without the journal, after a checkpoint, between a "not clean" and a "clean" state on the disk, as phase 3a writes:
 *     a crash in that window costs an e2fsck, and the log says when it happened.
 *   - For tests, `ext4.stopcommit=N` (the Nth commit of a mount) or `ext4.stopcommit=NAME` (the first commit after a name containing NAME was made) on the kernel
 *     command line freezes the volume right after that commit: nothing more reaches the disk, so a power cut then always finds a committed transaction in the log.
 */
#include "ext4_priv.h"

#define JHASH 4096u                                 /* chains of the running transaction's table and of the checkpoint table */
#define CKPT_MAX 4096u                              /* blocks the checkpoint table may hold before a commit checkpoints them (16 MiB of 4 KiB blocks) */

typedef struct JEnt { u64 blk; u8 *buf; struct JEnt *next; } JEnt;
typedef struct { u64 *r; u32 n, cap; u64 blocks; } Busy;   /* [start, end) pairs, sorted, apart */

struct Ext4Jnl {
    Ext4File jf;                                    /* the journal's inode (decoded for its mapping only; not in the registry) */
    u8 *jsb;                                        /* journal block 0 as read (its first 1024 bytes are the journal superblock) */
    u32 first, maxlen;                              /* the log: journal blocks [first, maxlen) */
    u32 tagsz, seed;
    bool csum, csum3, b64;
    u32 tid;                                        /* the sequence number of the running transaction (the next to commit) */
    JEnt *h[JHASH];                                 /* the running transaction's blocks that left the cache */
    u32 n;
    Busy busy;                                      /* blocks freed in the running transaction: handed out again after its commit */
    /* the log */
    u32 head;                                       /* where the next transaction goes; first when the log is empty */
    bool live;                                      /* the journal's superblock says the log starts at first (committed transactions not checkpointed) */
    JEnt *c[JHASH];                                 /* the checkpoint table: the newest committed copy of every block in the log */
    u32 nc;
    Busy cbusy;                                     /* blocks freed while the log holds copies of them: handed out again after the checkpoint */
    u8 *sbblk;                                      /* the block that holds the superblock, as last committed (its other bytes are kept) */
    u64 sbno;
    bool told_big;
};

#ifdef EXT4_HOST
u32 e4j_test_cap;                                   /* the host tests: the journal taken as this many blocks long, whatever its superblock says (ext4tool, EXT4TOOL_JCAP) */
u32 e4j_test_nocbusy;                               /* ... and a freed block the log holds handed out at once (EXT4TOOL_NOCBUSY: the test shows what that costs) */
#endif

/* The blocks the log may take. */
static u32 capacity(const Ext4Jnl *j) {
    u32 c = j->maxlen - j->first;
#ifdef EXT4_HOST
    if (e4j_test_cap && e4j_test_cap < c) c = e4j_test_cap;
#endif
    return c;
}

static u32 be32(const u8 *p) { return (u32)p[0] << 24 | (u32)p[1] << 16 | (u32)p[2] << 8 | p[3]; }
static void put_be32(u8 *p, u32 x) { p[0] = (u8)(x >> 24); p[1] = (u8)(x >> 16); p[2] = (u8)(x >> 8); p[3] = (u8)x; }
static void put_be16(u8 *p, u32 x) { p[0] = (u8)(x >> 8); p[1] = (u8)x; }

/* ---------------------------------------------------------------------------------------------- checking a journal for writing */

#define JWHY(...) do { if (why && whyn) snprintf(why, whyn, __VA_ARGS__); } while (0)

/* The journal superblock's checksum (csum v2 and v3): crc32c(~0, its 1024 bytes with the checksum as zeros). */
static u32 jsb_sum(const u8 *jsb) {
    static const u8 z[4];
    u32 c = e4_crc32c(~0u, jsb, 0xFC);
    c = e4_crc32c(c, z, 4);
    return e4_crc32c(c, jsb + 0x100, 1024 - 0x100);
}

/* The journal's inode and block 0, read and checked. jf and jsb (bsize bytes) are the caller's. */
static int load(Ext4Vol *v, Ext4File *jf, u8 *jsb, char *why, size_t whyn) {
    if (v->incompat & E4_INCOMPAT_JOURNAL_DEV) { JWHY("it is an external journal, not a filesystem"); return -EROFS; }
    if (e4_le32(v->sb + 0xE4) != 0 || !v->journal_ino) { JWHY("its journal is on another device (an external journal): not written by this driver"); return -EROFS; }
    const u8 *raw;
    if (e4_inode_ptr(v, v->journal_ino, &raw) || !e4_ino_csum_ok(v, v->journal_ino, raw) || e4_decode_inode(v, v->journal_ino, raw, jf) ||
        (jf->mode & E4_S_IFMT) != E4_S_IFREG || jf->inline_data) {
        JWHY("its journal's inode %u cannot be read", v->journal_ino);
        return -EROFS;
    }
    Ext4Map m;
    if (ext4_map_block(jf, 0, &m) || m.kind != E4_MAP_MAPPED || e4_devread(v, m.pblk << v->bshift, jsb, v->bsize)) { JWHY("its journal's first block cannot be read"); return -EROFS; }
    if (be32(jsb) != JBD_MAGIC) { JWHY("its journal has no superblock"); return -EROFS; }
    if (be32(jsb + 4) != 4) { JWHY("its journal has a version-1 superblock (this driver writes version 2, what mke2fs makes)"); return -EROFS; }
    u32 maxlen = be32(jsb + 0x10), first = be32(jsb + 0x14);
    if (be32(jsb + 0xC) != v->bsize || first == 0 || first >= maxlen || (u64)maxlen > (jf->size >> v->bshift) || maxlen - first < 64) {
        JWHY("its journal's superblock does not fit its file (block size %u, %u blocks from %u)", be32(jsb + 0xC), maxlen, first);
        return -EROFS;
    }
    u32 compat = be32(jsb + 0x24), incompat = be32(jsb + 0x28), ro = be32(jsb + 0x2C);
    if (compat & 1) { JWHY("its journal uses the checksums of version 1 (journal_checksum without metadata_csum), which this driver does not write"); return -EROFS; }
    if (incompat & JBD_FEAT_FAST) { JWHY("its journal has fast commits, which this driver does not write"); return -EROFS; }
    if (incompat & JBD_FEAT_ASYNC) { JWHY("its journal uses asynchronous commits, which this driver does not write"); return -EROFS; }
    if ((incompat & ~(JBD_FEAT_REVOKE | JBD_FEAT_64BIT | JBD_FEAT_CSUM2 | JBD_FEAT_CSUM3)) || compat || ro) {
        JWHY("its journal has features this driver does not know (compat 0x%x, incompat 0x%x, ro_compat 0x%x)", compat, incompat, ro);
        return -EROFS;
    }
    if ((incompat & (JBD_FEAT_CSUM2 | JBD_FEAT_CSUM3)) && jsb[0x50] != 4) { JWHY("its journal's checksums are of an unknown type (%u)", jsb[0x50]); return -EROFS; }
    if ((incompat & (JBD_FEAT_CSUM2 | JBD_FEAT_CSUM3)) && jsb_sum(jsb) != be32(jsb + 0xFC)) { JWHY("its journal's superblock fails its checksum: run e2fsck on it first"); return -EROFS; }
    if (be32(jsb + 0x40) > 1) { JWHY("its journal is shared by %u filesystems", be32(jsb + 0x40)); return -EROFS; }
    if (be32(jsb + 0x20) != 0) { JWHY("its journal recorded an error (%d): run e2fsck on it first", (int)be32(jsb + 0x20)); return -EROFS; }
    if (be32(jsb + 0x1C) != 0 && !(v->incompat & E4_INCOMPAT_RECOVER)) {
        JWHY("its journal holds transactions, but the volume does not say it needs recovery: run e2fsck on it first");
        return -EROFS;
    }
    return 0;
}

int e4j_check(Ext4Vol *v, char *why, size_t whyn) {
    Ext4File jf;
    memset(&jf, 0, sizeof jf);
    jf.v = v;
    u8 *jsb = E4_ALLOC(v->bsize);
    if (!jsb) return -ENOMEM;
    int rc = load(v, &jf, jsb, why, whyn);
    E4_FREE(jf.inl);
    E4_FREE(jsb);
    return rc;
}

/* ---------------------------------------------------------------------------------------------- writing */

/* The device directly, for e4j_abort: after an error the writer's own path (e4_dev_write) refuses everything. Nothing reaches the disk of a volume frozen by the test
 * stop point. */
static int raw_write(Ext4Vol *v, u64 off, const void *buf, size_t len) {
    if (v->frozen) return 0;
    if (off > v->dev.size || len > v->dev.size - off) return -EIO;
    return v->dev.write ? v->dev.write(v->dev.ctx, off, buf, len) : -EROFS;
}

static int raw_flush(Ext4Vol *v) {
    if (v->frozen) return 0;
    return v->dev.flush ? v->dev.flush(v->dev.ctx) : 0;
}

static int dwrite(Ext4Vol *v, u64 off, const void *buf, size_t len, bool raw) { return raw ? raw_write(v, off, buf, len) : e4_dev_write(v, off, buf, len); }

/* n journal blocks from log position pos (no wrap: the caller stays inside [0, maxlen)), from buf. The journal file may be in pieces: one write per contiguous run. */
static int jwrite_x(Ext4Vol *v, u32 pos, const u8 *buf, u32 n, bool raw) {
    Ext4Jnl *j = v->jnl;
    while (n) {
        Ext4Map m;
        int rc = ext4_map_block(&j->jf, pos, &m);
        if (rc) return rc;
        if (m.kind != E4_MAP_MAPPED || !e4_blk_ok(v, m.pblk)) return -EIO;
        u32 k = m.run < n ? (u32)m.run : n;
        rc = dwrite(v, m.pblk << v->bshift, buf, (size_t)k << v->bshift, raw);
        if (rc) return rc;
        pos += k;
        buf += (size_t)k << v->bshift;
        n -= k;
    }
    return 0;
}

static int jwrite(Ext4Vol *v, u32 pos, const u8 *buf, u32 n) { return jwrite_x(v, pos, buf, n, false); }

static int jsb_write_x(Ext4Vol *v, bool raw) {
    Ext4Jnl *j = v->jnl;
    if (j->csum) {                                              /* crc32c(~0, the 1024 bytes with the checksum as zeros), not seeded with the uuid */
        put_be32(j->jsb + 0xFC, 0);
        put_be32(j->jsb + 0xFC, e4_crc32c(~0u, j->jsb, 1024));
    }
    return jwrite_x(v, 0, j->jsb, 1, raw);
}

static int jsb_write(Ext4Vol *v) { return jsb_write_x(v, false); }

typedef struct { u64 blk; const u8 *buf; JEnt *owner; } JBlk;  /* owner: the running transaction's entry whose buffer this is (NULL: a slot's, or the superblock's) */

static void jblk_sort(JBlk *a, u32 n) {                         /* Shell's sort by block number: no recursion, no memory */
    static const u32 gaps[] = { 13466917, 4071001, 1166041, 318193, 88573, 24109, 6561, 1750, 701, 301, 132, 57, 23, 10, 4, 1 };
    for (u32 g = 0; g < sizeof gaps / sizeof *gaps; g++) {
        u32 gap = gaps[g];
        for (u32 i = gap; i < n; i++) {
            JBlk t = a[i];
            u32 k = i;
            for (; k >= gap && a[k - gap].blk > t.blk; k -= gap) a[k] = a[k - gap];
            a[k] = t;
        }
    }
}

/* Every block of a (sorted) to its place, adjacent blocks in one write. */
static int home_write(Ext4Vol *v, const JBlk *a, u32 n, bool raw) {
    u32 RUN = (1u << 20) >> v->bshift;                          /* at most 1 MiB in one write, at most 64 blocks */
    if (RUN > 64) RUN = 64;
    if (RUN < 1) RUN = 1;
    u8 *run = E4_ALLOC((size_t)RUN << v->bshift);
    int rc = 0;
    for (u32 i = 0; i < n && !rc;) {
        u32 k = 1;
        while (run && i + k < n && k < RUN && a[i + k].blk == a[i].blk + k) k++;
        if (k == 1 || !run) {
            rc = dwrite(v, a[i].blk << v->bshift, a[i].buf, v->bsize, raw);
        } else {
            for (u32 q = 0; q < k; q++) memcpy(run + ((size_t)q << v->bshift), a[i + q].buf, v->bsize);
            rc = dwrite(v, a[i].blk << v->bshift, run, (size_t)k << v->bshift, raw);
        }
        i += k;
    }
    E4_FREE(run);
    return rc;
}

/* ---------------------------------------------------------------------------------------------- the busy lists */

/* [s, s + len) into the list. -ENOMEM when it cannot grow. */
static int busy_add(Busy *b, u64 s, u64 len) {
    if (!len) return 0;
    u64 e = s + len;
    u32 lo = 0, hi = b->n;
    while (lo < hi) {                                           /* the first range that ends at or after s */
        u32 mid = lo + (hi - lo) / 2;
        if (b->r[2 * mid + 1] < s) lo = mid + 1;
        else hi = mid;
    }
    u32 k = lo;
    while (k < b->n && b->r[2 * k] <= e) {                      /* the ranges it touches become one */
        if (b->r[2 * k] < s) s = b->r[2 * k];
        if (b->r[2 * k + 1] > e) e = b->r[2 * k + 1];
        k++;
    }
    if (k == lo) {                                              /* a new range at lo */
        if (b->n == b->cap) {
            u32 nc = b->cap ? b->cap * 2 : 64;
            u64 *nb = E4_ALLOC((size_t)nc * 2 * sizeof *nb);
            if (!nb) return -ENOMEM;
            if (b->n) memcpy(nb, b->r, (size_t)b->n * 2 * sizeof *nb);
            E4_FREE(b->r);
            b->r = nb;
            b->cap = nc;
        }
        memmove(b->r + 2 * (lo + 1), b->r + 2 * lo, (size_t)(b->n - lo) * 2 * sizeof *b->r);
        b->n++;
    } else if (k > lo + 1) {                                    /* ranges lo+1 .. k-1 are merged into lo */
        memmove(b->r + 2 * (lo + 1), b->r + 2 * k, (size_t)(b->n - k) * 2 * sizeof *b->r);
        b->n -= k - lo - 1;
    }
    b->r[2 * lo] = s;
    b->r[2 * lo + 1] = e;
    b->blocks += len;
    return 0;
}

/* blk itself when it is not in the list, else the first block after its range. */
static u64 busy_end(const Busy *b, u64 blk) {
    if (!b->n) return blk;
    u32 lo = 0, hi = b->n;
    while (lo < hi) {
        u32 mid = lo + (hi - lo) / 2;
        if (b->r[2 * mid + 1] <= blk) lo = mid + 1;
        else hi = mid;
    }
    return (lo < b->n && b->r[2 * lo] <= blk) ? b->r[2 * lo + 1] : blk;
}

static void busy_clear(Busy *b) {
    b->n = 0;
    b->blocks = 0;
}

/* Blocks freed in the running transaction: not handed out again before it is committed (ordered mode). -ENOMEM when the list cannot grow: the caller's free then
 * fails and marks the volume (a block reused before the commit could take new data that the committed state still gives to the file that had it). */
int e4j_busy_add(Ext4Vol *v, u64 s, u64 len) { return v->jnl ? busy_add(&v->jnl->busy, s, len) : 0; }

/* blk itself when it may be handed out, else the first block after the busy range it is in (of either list). */
u64 e4j_busy_end(const Ext4Vol *v, u64 blk) {
    const Ext4Jnl *j = v->jnl;
    if (!j) return blk;
    for (;;) {
        u64 e = busy_end(&j->cbusy, busy_end(&j->busy, blk));
        if (e == blk) return blk;
        blk = e;
    }
}

/* ---------------------------------------------------------------------------------------------- the tables */

static u32 hslot(u64 blk) { return (u32)((blk * 0x9E3779B97F4A7C15ull) >> 52) & (JHASH - 1); }

static void table_free(JEnt **t) {
    for (u32 i = 0; i < JHASH; i++) {
        while (t[i]) {
            JEnt *e = t[i];
            t[i] = e->next;
            E4_FREE(e->buf);
            E4_FREE(e);
        }
    }
}

void e4j_put(Ext4Vol *v, u64 blk, u8 *buf) {
    Ext4Jnl *j = v->jnl;
    u32 h = hslot(blk);
    for (JEnt *e = j->h[h]; e; e = e->next) {
        if (e->blk == blk) {                                    /* (cannot happen: a block is in a slot or here, never both; the newer copy wins anyway) */
            E4_FREE(e->buf);
            e->buf = buf;
            return;
        }
    }
    JEnt *e = E4_ALLOC(sizeof *e);
    if (!e) {                                                   /* no memory for the entry: the running transaction cannot be kept whole, so it is abandoned (e4_error:
                                                                   the disk stays at the last commit, marked with errors); writing the block to its place instead, as
                                                                   this did first, put half a transaction on a volume still called clean (the review's sweep, journaled) */
        E4_FREE(buf);
        e4_error(v, -ENOMEM, "no memory for a block of the running transaction");
        return;
    }
    e->blk = blk;
    e->buf = buf;
    e->next = j->h[h];
    j->h[h] = e;
    j->n++;
}

u8 *e4j_take(Ext4Vol *v, u64 blk) {
    Ext4Jnl *j = v->jnl;
    for (JEnt **pp = &j->h[hslot(blk)]; *pp; pp = &(*pp)->next) {
        JEnt *e = *pp;
        if (e->blk != blk) continue;
        *pp = e->next;
        u8 *b = e->buf;
        E4_FREE(e);
        j->n--;
        return b;
    }
    return NULL;
}

void e4j_drop(Ext4Vol *v, u64 blk) {
    if (!v->jnl) return;
    E4_FREE(e4j_take(v, blk));
}

u32 e4j_pending(const Ext4Vol *v) { return v->jnl ? v->jnl->n : 0; }

/* Is blk a block of the running transaction (a dirty slot, or its own table)? */
bool e4j_running_has(const Ext4Vol *v, u64 blk) {
    const Ext4Jnl *j = v->jnl;
    if (!j) return false;
    const Ext4Slot *s = &v->slots[blk & (v->nslots - 1)];
    if (s->buf && s->blk == blk && s->dirty) return true;
    for (const JEnt *e = j->h[hslot(blk)]; e; e = e->next)
        if (e->blk == blk) return true;
    return false;
}

/* The newest committed copy of blk while the log holds it (it is not at its place yet): e4_bget reads it before the disk. */
const u8 *e4j_committed(const Ext4Vol *v, u64 blk) {
    const Ext4Jnl *j = v->jnl;
    if (!j || !j->nc) return NULL;
    for (const JEnt *e = j->c[hslot(blk)]; e; e = e->next)
        if (e->blk == blk) return e->buf;
    return NULL;
}

/* The newest committed copy of blk into the checkpoint table: `steal` gives its buffer away (the running transaction's entry, the superblock's new block), else src is
 * copied. -ENOMEM: nothing changed. */
static int ckpt_put(Ext4Jnl *j, u64 blk, const u8 *src, u8 **steal, u32 bsize) {
    u32 h = hslot(blk);
    JEnt *e = j->c[h];
    while (e && e->blk != blk) e = e->next;
    if (e) {                                                    /* an older copy: replaced */
        if (steal && *steal) {
            E4_FREE(e->buf);
            e->buf = *steal;
            *steal = NULL;
        } else memcpy(e->buf, src, bsize);
        return 0;
    }
    u8 *b = steal && *steal ? *steal : E4_ALLOC(bsize);
    if (!b) return -ENOMEM;
    e = E4_ALLOC(sizeof *e);
    if (!e) {
        if (!(steal && *steal == b)) E4_FREE(b);
        return -ENOMEM;
    }
    if (steal && *steal == b) *steal = NULL;
    else memcpy(b, src, bsize);
    e->blk = blk;
    e->buf = b;
    e->next = j->c[h];
    j->c[h] = e;
    j->nc++;
    return 0;
}

static void ckpt_remove(Ext4Jnl *j, u64 blk) {
    for (JEnt **pp = &j->c[hslot(blk)]; *pp; pp = &(*pp)->next) {
        JEnt *e = *pp;
        if (e->blk != blk) continue;
        *pp = e->next;
        E4_FREE(e->buf);
        E4_FREE(e);
        j->nc--;
        return;
    }
}

/* A block that was freed: out of the running transaction, and, when the log holds a copy of it, out of the checkpoint table (its place is nobody's now) and busy
 * until the checkpoint, after which no replay can write that copy any more. With no memory for the busy list the log is checkpointed now instead. */
int e4j_forget(Ext4Vol *v, u64 blk) {
    Ext4Jnl *j = v->jnl;
    if (!j) return 0;
    E4_FREE(e4j_take(v, blk));
    if (!e4j_committed(v, blk)) return 0;
#ifdef EXT4_HOST
    if (e4j_test_nocbusy) {
        ckpt_remove(j, blk);
        return 0;
    }
#endif
    if (busy_add(&j->cbusy, blk, 1) == 0) {
        ckpt_remove(j, blk);
        return 0;
    }
    return e4j_checkpoint(v);                                   /* (the copy goes to its place with the others; the freed block is written once more, harmlessly) */
}

/* ---------------------------------------------------------------------------------------------- opening and closing */

void e4j_close(Ext4Vol *v) {
    Ext4Jnl *j = v->jnl;
    if (!j) return;
    table_free(j->h);
    table_free(j->c);
    E4_FREE(j->busy.r);
    E4_FREE(j->cbusy.r);
    E4_FREE(j->jsb);
    E4_FREE(j->sbblk);
    E4_FREE(j->jf.inl);
    E4_FREE(j);
    v->jnl = NULL;
}

/* The read-write mount of a journaled volume: the journal is loaded, a replay that the open did in memory is written to the disk, the journal is set up the way this
 * driver writes it (csum v3 on a volume with metadata_csum, 64-bit tags on a 64-bit volume, as Linux does) and left empty. */
int e4j_open(Ext4Vol *v, char *why, size_t whyn) {
    Ext4Jnl *j = E4_ZALLOC(sizeof *j);
    if (!j) return -ENOMEM;
    j->jf.v = v;
    j->jsb = E4_ALLOC(v->bsize);
    j->sbno = 1024 >> v->bshift;
    j->sbblk = E4_ALLOC(v->bsize);
    if (!j->jsb || !j->sbblk) { v->jnl = j; e4j_close(v); return -ENOMEM; }
    int rc = load(v, &j->jf, j->jsb, why, whyn);
    if (!rc) rc = e4_devread(v, j->sbno << v->bshift, j->sbblk, v->bsize);
    if (rc) { v->jnl = j; e4j_close(v); return rc; }
    v->jnl = j;
    j->first = be32(j->jsb + 0x14);
    j->maxlen = be32(j->jsb + 0x10);
    j->head = j->first;
    u32 incompat = be32(j->jsb + 0x28);
    if ((v->ro_compat & 0x400u) && !(incompat & (JBD_FEAT_CSUM2 | JBD_FEAT_CSUM3))) {     /* metadata_csum: the journal's checksums too */
        incompat |= JBD_FEAT_CSUM3;
        j->jsb[0x50] = 4;                                       /* crc32c */
    }
    if (v->incompat & E4_INCOMPAT_64BIT) incompat |= JBD_FEAT_64BIT;
    put_be32(j->jsb + 0x28, incompat);
    j->csum3 = (incompat & JBD_FEAT_CSUM3) != 0;
    j->csum = j->csum3 || (incompat & JBD_FEAT_CSUM2);
    j->b64 = (incompat & JBD_FEAT_64BIT) != 0;
    j->tagsz = j->csum3 ? 16 : 8 + (j->b64 ? 4 : 0) + (j->csum ? 2 : 0);
    j->seed = e4_crc32c(~0u, j->jsb + 0x30, 16);
    j->tid = be32(j->jsb + 0x18);
    if (v->incompat & E4_INCOMPAT_RECOVER) {
        rc = e4j_replay_on_disk(v);
        if (rc) { JWHY("writing its journal's transactions to their places failed (%d)", rc); e4j_close(v); return rc; }
    }
    put_be32(j->jsb + 0x1C, 0);                                 /* empty, starting at the next sequence number */
    put_be32(j->jsb + 0x18, j->tid);
    rc = jsb_write(v);
    if (!rc) rc = e4_dev_flush(v);
    if (rc) { JWHY("its journal's superblock cannot be written (%d)", rc); e4j_close(v); return rc; }
    return 0;
}

/* The transactions that the open replayed in memory (v->ov: volume block -> the journal block with its newest committed copy) go to their places; then the
 * journal is empty and the next transaction takes the number after the last one replayed. */
int e4j_replay_on_disk(Ext4Vol *v) {
    Ext4Jnl *j = v->jnl;
    if (!v->jr_done) return -EIO;
    u8 *b = E4_ALLOC(v->bsize);
    if (!b) return -ENOMEM;
    int rc = 0;
    for (u32 i = 0; i < v->nov && !rc; i++) {
        rc = e4_devread(v, (v->ov[i].jblk & ~E4_OV_ESCAPED) << v->bshift, b, v->bsize);
        if (rc) break;
        if (v->ov[i].jblk & E4_OV_ESCAPED) put_be32(b, JBD_MAGIC);
        rc = e4_dev_write(v, v->ov[i].blk << v->bshift, b, v->bsize);
    }
    E4_FREE(b);
    if (!rc) rc = e4_dev_flush(v);
    if (rc) return rc;
    j->tid = v->jr_end;
    E4_FREE(v->ov);
    v->ov = NULL;
    v->nov = 0;
    for (u32 i = 0; i < v->nslots; i++) {                       /* (nothing was dirty yet: the cache holds what the replay showed, which is the disk's now) */
        v->slots[i].blk = ~0ull;
        v->slots[i].dirty = false;
    }
    if (j->sbno < v->blocks) rc = e4_devread(v, j->sbno << v->bshift, j->sbblk, v->bsize);
    if (!rc) {                                                  /* the superblock as the log left it: the mount read the older one at its place (with lazy checkpointing
                                                                   the log usually holds a newer one: its orphan list's head above all, which this mount processes) */
        memcpy(v->sb, j->sbblk + (1024 & (v->bsize - 1)), 1024);
        v->last_orphan = e4_le32(v->sb + 0xE8);
        v->compat = e4_le32(v->sb + 0x5C);                      /* (the read-write check let only the bits Linux sets by itself differ) */
        v->ro_compat = e4_le32(v->sb + 0x64);
    }
    return rc;
}

/* ---------------------------------------------------------------------------------------------- the checkpoint */

/* The checkpoint table (and `extra`, newer copies of blocks that are not in it) to their places, sorted, adjacent blocks in one write. */
static int table_home(Ext4Vol *v, const JBlk *extra, u32 nextra, bool raw) {
    Ext4Jnl *j = v->jnl;
    u32 n = j->nc + nextra;
    if (!n) return 0;
    JBlk *a = E4_ALLOC((size_t)n * sizeof *a);
    if (!a) {                                                   /* no memory to sort them: one write per block */
        int rc = 0;
        for (u32 i = 0; i < JHASH && !rc; i++)
            for (JEnt *e = j->c[i]; e && !rc; e = e->next) rc = dwrite(v, e->blk << v->bshift, e->buf, v->bsize, raw);
        for (u32 i = 0; i < nextra && !rc; i++) rc = dwrite(v, extra[i].blk << v->bshift, extra[i].buf, v->bsize, raw);
        return rc;
    }
    u32 k = 0;
    for (u32 i = 0; i < JHASH; i++)
        for (JEnt *e = j->c[i]; e && k < n; e = e->next) { a[k].blk = e->blk; a[k].buf = e->buf; a[k].owner = NULL; k++; }
    for (u32 i = 0; i < nextra && k < n; i++) a[k++] = extra[i];
    jblk_sort(a, k);
    int rc = home_write(v, a, k, raw);
    E4_FREE(a);
    return rc;
}

/* After the blocks reached their places: the log is empty (the journal's superblock says so: start 0, the next sequence number), the table and the second busy list
 * are dropped. */
static int log_empty(Ext4Vol *v, bool raw) {
    Ext4Jnl *j = v->jnl;
    int rc = raw ? raw_flush(v) : e4_dev_flush(v);
    if (!rc && j->live) {
        put_be32(j->jsb + 0x1C, 0);
        put_be32(j->jsb + 0x18, j->tid);
        rc = jsb_write_x(v, raw);
        if (!rc) rc = raw ? raw_flush(v) : e4_dev_flush(v);
    }
    if (rc) return rc;
    table_free(j->c);
    j->nc = 0;
    busy_clear(&j->cbusy);
    j->live = false;
    j->head = j->first;
    return 0;
}

/* Every committed copy of the log to its place, and the log empty again. */
int e4j_checkpoint(Ext4Vol *v) {
    Ext4Jnl *j = v->jnl;
    if (!j || (!j->live && !j->nc)) return 0;
    if (v->err) return v->err;
    if (v->wr_err) return v->wr_err;
    int rc = table_home(v, NULL, 0, false);
    if (!rc) rc = log_empty(v, false);
    if (rc) {
        if (!v->wr_err) v->wr_err = rc;
        E4_LOG("writing the journal's transactions to their places failed (%d): the journal keeps them, the next mount replays it", rc);
        return rc;
    }
    v->n_checkpoints++;
    return 0;
}

bool e4j_log_live(const Ext4Vol *v) { return v->jnl && v->jnl->live; }

/* ---------------------------------------------------------------------------------------------- the commit */

/* The tag of one copy at t (tagsz bytes). The checksum covers the copy as the journal stores it: an escaped one with zeros for its first four bytes. */
static void tag_put(const Ext4Jnl *j, u8 *t, u64 blk, u32 flags, const u8 *data, u32 bsize) {
    static const u8 z[4];
    u8 sq[4];
    put_be32(sq, j->tid);
    u32 sum = 0;
    if (j->csum) {
        sum = e4_crc32c(e4_crc32c(j->seed, sq, 4), (flags & JBD_TAG_ESCAPE) ? z : data, 4);
        sum = e4_crc32c(sum, data + 4, bsize - 4);
    }
    put_be32(t, (u32)blk);
    if (j->csum3) {
        put_be32(t + 4, flags);
        put_be32(t + 8, (u32)(blk >> 32));
        put_be32(t + 12, sum);
    } else {
        put_be16(t + 4, j->csum ? (sum & 0xFFFF) : 0);
        put_be16(t + 6, flags);
        if (j->b64) put_be32(t + 8, (u32)(blk >> 32));
    }
}

static void block_tail_sum(const Ext4Jnl *j, u8 *b, u32 bsize) {
    if (!j->csum) return;
    put_be32(b + bsize - 4, 0);
    put_be32(b + bsize - 4, e4_crc32c(j->seed, b, bsize));
}

/* The transaction, too big for the journal (the log is empty: the caller checkpointed): written to its places between a "not clean" and a "clean" state, as a volume
 * without a journal is. */
static int commit_unjournaled(Ext4Vol *v, JBlk *a, u32 n) {
    if (!v->jnl->told_big) {
        E4_LOG("a transaction of %u blocks does not fit the journal (%u blocks): written without it (a crash now would cost an e2fsck)", n, capacity(v->jnl));
        v->jnl->told_big = true;
    }
    u8 *sbb = NULL;                                             /* (the superblock's block among the blocks says "not clean" too) */
    for (u32 i = 0; i < n; i++) if (a[i].blk == v->jnl->sbno) sbb = (u8 *)a[i].buf;
    v->state &= ~1u;
    e4_sb_update(v);
    if (sbb) memcpy(sbb + (1024 & (v->bsize - 1)), v->sb, 1024);
    int rc = e4_dev_write(v, 1024, v->sb, 1024);
    if (!rc) rc = e4_dev_flush(v);
    if (!rc) rc = home_write(v, a, n, false);
    if (!rc) rc = e4_dev_flush(v);
    if (rc) return rc;
    v->state |= 1u;
    e4_sb_update(v);
    if (sbb) memcpy(sbb + (1024 & (v->bsize - 1)), v->sb, 1024);
    rc = e4_dev_write(v, 1024, v->sb, 1024);
    if (!rc) rc = e4_dev_flush(v);
    return rc;
}

/* An error the writer cannot undo (e4_error): the running transaction is abandoned, never committed. The disk keeps what the commits made of it, which is consistent:
 * the log's committed copies go to their places first and the log is emptied (else a replay would write the superblock as committed, without the mark), then the
 * error bit goes on the superblock as last committed, so that e2fsck checks the volume and the next mount refuses to write it until then. The device is written
 * directly: from here on the writer's own path refuses everything. */
void e4j_abort(Ext4Vol *v) {
    Ext4Jnl *j = v->jnl;
    if (v->frozen) return;
    bool home = table_home(v, NULL, 0, true) == 0 && log_empty(v, true) == 0;
    u8 *sb = j->sbblk + (1024 & (v->bsize - 1));
    e4_st16(sb + 0x3A, e4_le16(sb + 0x3A) | 2u);                /* s_state: errors */
    if (v->csum) e4_st32(sb + 0x3FC, e4_crc32c(~0u, sb, 0x3FC));
    if (raw_write(v, j->sbno << v->bshift, j->sbblk, v->bsize) == 0) raw_flush(v);
    if (!home) E4_LOG("the journal's transactions could not be written to their places either: the error mark may be undone by a replay; e2fsck -f the volume");
}

/* The test stop point (ext4.stopcommit, set by the glue): after the commit that it names the volume is frozen, so the disk keeps that commit in the log. */
static void stop_point(Ext4Vol *v, u32 tid) {
    if (v->frozen || !(v->stop_armed || (v->stop_after && v->n_commits == v->stop_after))) return;
    v->frozen = true;
    E4_LOG("the test stop point (ext4.stopcommit): transaction %u is committed in the journal and not at its places; from now on nothing reaches the disk", tid);
}

/* Commits the running transaction into the log (see the top of the file). Called by ext4_sync and ext4_fsync after the changed inodes went into their blocks. */
int e4j_commit(Ext4Vol *v) {
    if (v->err) return v->err;                                  /* (abandoned: e4j_abort) */
    Ext4Jnl *j = v->jnl;
    u32 nd = 0;
    for (u32 i = 0; i < v->nslots; i++) if (v->slots[i].dirty) nd++;
    v->ndirty = nd;
    u32 n = j->n + nd;
    if (n == 0) {                                               /* nothing changed: the data written since the last commit is made durable, that is all */
        e4_dev_flush(v);
        return v->wr_err;
    }
    if (v->wr_err) return v->wr_err;                            /* after a failed write nothing more goes to the disk: the volume asks for e2fsck */
    u32 batch = (1u << 20) >> v->bshift;                        /* copies written per call: 1 MiB of them (a descriptor of 64 KiB blocks describes 4094) */
    if (batch < 1) batch = 1;
    JBlk *a = E4_ALLOC((size_t)(n + 1) * sizeof *a);            /* every allocation before anything changes or is written: a commit that finds no memory leaves all */
    u8 *d = E4_ALLOC(v->bsize), *buf = E4_ALLOC((size_t)batch << v->bshift), *cb = E4_ZALLOC(v->bsize), *sbnew = E4_ALLOC(v->bsize);   /* as it was */
    if (!a || !d || !buf || !cb || !sbnew) {
        E4_FREE(a);
        E4_FREE(d);
        E4_FREE(buf);
        E4_FREE(cb);
        E4_FREE(sbnew);
        return -ENOMEM;
    }
    u32 k = 0;
    for (u32 i = 0; i < v->nslots; i++) {
        Ext4Slot *s = &v->slots[i];
        if (s->dirty && k < n) { a[k].blk = s->blk; a[k].buf = s->buf; a[k].owner = NULL; k++; }
    }
    for (u32 i = 0; i < JHASH; i++)
        for (JEnt *e = j->h[i]; e && k < n; e = e->next) { a[k].blk = e->blk; a[k].buf = e->buf; a[k].owner = e; k++; }
    e4_sb_update(v);                                            /* the superblock's block: counts, the orphan list, the write time */
    memcpy(sbnew, j->sbblk, v->bsize);
    memcpy(sbnew + (1024 & (v->bsize - 1)), v->sb, 1024);
    bool have_sb = false;
    for (u32 i = 0; i < k; i++) if (a[i].blk == j->sbno) { a[i].buf = sbnew; a[i].owner = NULL; have_sb = true; }
    if (!have_sb) { a[k].blk = j->sbno; a[k].buf = sbnew; a[k].owner = NULL; k++; }
    jblk_sort(a, k);

    u32 tail = j->csum ? 4 : 0;
    u32 per = (v->bsize - 12 - 16 - tail) / j->tagsz;           /* copies one descriptor block describes (the first tag is followed by the uuid) */
    u32 ndesc = (k + per - 1) / per, need = k + ndesc + 1;
    u32 tid = j->tid;
    int rc = 0;
    bool unjournaled = false;
    if (j->head + need > j->first + capacity(j)) rc = e4j_checkpoint(v);     /* no room behind the log's transactions: they go to their places first */
    if (!rc && need > capacity(j)) {
        unjournaled = true;
        rc = commit_unjournaled(v, a, k);
        goto done;
    }
    if (!rc && !j->live) {                                      /* the first transaction of an empty log: the journal's superblock says where it starts */
        put_be32(j->jsb + 0x1C, j->head);
        put_be32(j->jsb + 0x18, tid);
        rc = jsb_write(v);
    }
    u32 pos = j->head;
    for (u32 i = 0; i < k && !rc;) {
        u32 c = k - i < per ? k - i : per;
        memset(d, 0, v->bsize);                                 /* the descriptor: one tag per copy that follows it */
        put_be32(d, JBD_MAGIC);
        put_be32(d + 4, JBD_DESCRIPTOR);
        put_be32(d + 8, tid);
        u32 o = 12;
        for (u32 q = 0; q < c; q++) {
            u32 fl = (q == 0 ? 0 : JBD_TAG_SAME_UUID) | (q == c - 1 ? JBD_TAG_LAST : 0);
            if (be32(a[i + q].buf) == JBD_MAGIC) fl |= JBD_TAG_ESCAPE;      /* a copy that starts like a journal block is stored with zeros there */
            tag_put(j, d + o, a[i + q].blk, fl, a[i + q].buf, v->bsize);
            o += j->tagsz;
            if (q == 0) {
                memcpy(d + o, j->jsb + 0x30, 16);
                o += 16;
            }
        }
        block_tail_sum(j, d, v->bsize);
        rc = jwrite(v, pos++, d, 1);
        for (u32 q = 0; q < c && !rc;) {                        /* the copies, right behind it */
            u32 b = c - q < batch ? c - q : batch;
            for (u32 x = 0; x < b; x++) {
                u8 *copy = buf + ((size_t)x << v->bshift);
                memcpy(copy, a[i + q + x].buf, v->bsize);
                if (be32(copy) == JBD_MAGIC) put_be32(copy, 0);
            }
            rc = jwrite(v, pos, buf, b);
            pos += b;
            q += b;
        }
        i += c;
    }
    if (!rc) rc = e4_dev_flush(v);                              /* the copies, and the file data written since the last commit, are on the medium */
    if (!rc) {
        put_be32(cb, JBD_MAGIC);                                /* (cb is zeros) */
        put_be32(cb + 4, JBD_COMMIT);
        put_be32(cb + 8, tid);
        put_be32(cb + 0x30, (u32)(v->now_sec >> 32));            /* h_commit_sec (64 bits), h_commit_nsec */
        put_be32(cb + 0x34, (u32)v->now_sec);
        put_be32(cb + 0x38, v->now_ns);
        if (j->csum) put_be32(cb + 0x10, e4_crc32c(j->seed, cb, v->bsize));    /* (type and size stay 0 with csum v2 and v3) */
        rc = jwrite(v, pos, cb, 1);
    }
    if (!rc) rc = e4_dev_flush(v);                              /* committed: from here a crash replays the transaction */
    if (!rc) {
        j->live = true;
        j->head = pos + 1;
    }
done:
    if (rc) {
        if (!v->wr_err) v->wr_err = rc;
        E4_LOG("committing transaction %u failed (%d): the volume needs its journal replayed and e2fsck", tid, rc);
    } else {
        memcpy(j->sbblk, sbnew, v->bsize);                      /* the superblock's block as last committed */
        u32 kept = k;                                           /* a[0 .. kept) are in the checkpoint table */
        if (!unjournaled) {                                     /* the newest committed copies, for the checkpoint and for reads, until they are at their places */
            for (u32 i = 0; i < k; i++) {
                if (ckpt_put(j, a[i].blk, a[i].buf, a[i].owner ? &a[i].owner->buf : a[i].buf == sbnew ? &sbnew : NULL, v->bsize) == 0) continue;
                kept = i;
                break;
            }
        }
        j->tid++;
        v->n_commits++;
        if (!unjournaled) stop_point(v, tid);
        if (kept < k) {                                         /* no memory to keep the rest: they go to their places now, with the table */
            u32 nr = 0;
            for (u32 i = kept; i < k; i++) {
                ckpt_remove(j, a[i].blk);                       /* (an older copy in the table: the newer one replaces it, never two writes to one place) */
                a[nr++] = a[i];
            }
            rc = table_home(v, a, nr, false);
            if (!rc) rc = log_empty(v, false);
            if (rc) {
                if (!v->wr_err) v->wr_err = rc;
                E4_LOG("writing transaction %u to its places failed (%d): the journal keeps it, the next mount replays it", tid, rc);
            } else v->n_checkpoints++;
        }
        for (u32 i = 0; i < v->nslots; i++) v->slots[i].dirty = false;
        v->ndirty = 0;
        table_free(j->h);
        j->n = 0;
        busy_clear(&j->busy);
        if (!rc && (j->nc > CKPT_MAX || v->test_eager)) rc = e4j_checkpoint(v);    /* (test_eager: ext4.eager, every commit checkpointed as before 2026-12-08) */
    }
    E4_FREE(a);
    E4_FREE(d);
    E4_FREE(buf);
    E4_FREE(cb);
    E4_FREE(sbnew);
    return rc ? rc : v->wr_err;
}

/* Before an operation: a transaction that has grown past a quarter of the journal is committed first, and so is one whose freed blocks are what a nearly full
 * volume is waiting for (they become usable at its commit); blocks the log holds copies of become usable at the checkpoint. */
int e4j_op_begin(Ext4Vol *v) {
    Ext4Jnl *j = v->jnl;
    if (!j) return 0;
    u32 soft = capacity(j) / 4;
    if (soft > 8192) soft = 8192;                               /* (and memory: 32 MiB of 4 KiB blocks at most) */
    bool big = v->ndirty + j->n + 8 > soft;
    u64 held = j->busy.blocks + j->cbusy.blocks;
    bool waiting = held && (v->free_blocks < held || v->free_blocks - held < v->blocks / 32 + 64);
    int rc = (big || waiting) ? ext4_sync(v) : 0;
    if (!rc && waiting && j->cbusy.blocks) rc = e4j_checkpoint(v);
    return rc;
}

/* The running transaction's sequence number (ext4_fsync: a file whose metadata changed in it needs a commit). */
u32 e4j_tid(const Ext4Vol *v) { return v->jnl ? v->jnl->tid : 0; }
