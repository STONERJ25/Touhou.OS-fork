/*
 * The ext4 journal (jbd2) as this driver writes it (docs/EXT4.md, "The journal"; docs/UNIFIED_ROOT.md, phase 3b). The reader replays a journal in memory
 * (ext4_core.c, journal_replay); this file writes one: the metadata of a read-write mount goes through the journal in ordered mode, so that a crash at any write
 * leaves a volume that replays (here, or with e2fsck) to a consistent one.
 *
 * Sources: the jbd2 part of the ext4 disk layout document (the journal superblock, descriptor, commit and revoke blocks, the tags and the checksums of csum v2 and v3),
 * checked against transactions that debugfs's own journal writer makes (`jo -c -v 3`, `jw`, `jc`) and against e2fsck, which replays what this file writes in the
 * tests. No code of Linux or e2fsprogs was read.
 *
 * The design, and why it is this simple:
 *   - One running transaction. Every metadata block the writer changes is a block of it: a dirty slot of the reader's cache, or, once its slot is wanted for another
 *     block, an entry of the transaction's own table (e4j_put; e4_bget takes it back on the next miss, so the newest copy is always the one read). Nothing of a running
 *     transaction ever goes to its place before the transaction is committed.
 *   - The commit (ext4_sync: sync(2), fsync, the glue's flusher every 5 s, the unmount; and before an operation when the transaction has grown past a quarter of the
 *     journal) writes the journal superblock's start and the transaction (descriptor blocks, the copies), flushes the device, writes the commit block, flushes, then
 *     writes every block to its place (the checkpoint), flushes, and marks the journal empty again. So the journal never holds a committed transaction when the next
 *     one begins: a block that was journaled and then freed can never be replayed over what it became, and no revoke record is needed (the replay still honours the
 *     revoke records of a journal that Linux wrote).
 *   - Ordered mode: file data goes to its blocks at write() (ext4_write.c), before the commit that makes the metadata point at them, and the first flush of the commit
 *     makes it durable before the commit block. A block freed in the running transaction is not handed out again before the commit (the busy list): data written
 *     into it would otherwise overwrite what the committed state still says the block holds.
 *   - The superblock's block is a block of every transaction (the free counts and the orphan list's head travel with the metadata they describe). needs_recovery is
 *     set at the read-write mount and cleared at the unmount, as Linux does; the state stays "clean" (e2fsck replays the journal instead of checking everything).
 *   - A transaction larger than the journal (one operation that changes more metadata blocks than the journal holds: a truncation of an enormous file of tiny extents
 *     on a volume with a small journal) is written without the journal, between a "not clean" and a "clean" state on the disk, as phase 3a writes: a crash in that
 *     window costs an e2fsck, and the log says when it happened.
 */
#include "ext4_priv.h"

#define JHASH 4096u                                 /* chains of the transaction's table */

typedef struct JEnt { u64 blk; u8 *buf; struct JEnt *next; } JEnt;

struct Ext4Jnl {
    Ext4File jf;                                    /* the journal's inode (decoded for its mapping only; not in the registry) */
    u8 *jsb;                                        /* journal block 0 as read (its first 1024 bytes are the journal superblock) */
    u32 first, maxlen;                              /* the log: journal blocks [first, maxlen) */
    u32 tagsz, seed;
    bool csum, csum3, b64;
    u32 tid;                                        /* the sequence number of the next transaction */
    JEnt *h[JHASH];                                 /* the running transaction's blocks that left the cache */
    u32 n;
    u64 *busy;                                      /* blocks freed in the running transaction: [start, end) pairs, sorted, apart */
    u32 nbusy, cbusy;
    u64 busy_blocks;
    u8 *sbblk;                                      /* the block that holds the superblock, as on the disk (its other bytes are kept) */
    u64 sbno;
    bool told_big;
};

#ifdef EXT4_HOST
u32 e4j_test_cap;                                   /* the host tests: the journal taken as this many blocks long, whatever its superblock says (ext4tool, EXT4TOOL_JCAP) */
#endif

/* The blocks a transaction may take in the log. */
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

/* The journal's inode and block 0, read and checked. jf and jsb (bsize bytes) are the caller's. */
static int load(Ext4Vol *v, Ext4File *jf, u8 *jsb, char *why, size_t whyn) {
    if (v->incompat & E4_INCOMPAT_JOURNAL_DEV) { JWHY("it is an external journal, not a filesystem"); return -EROFS; }
    if (e4_le32(v->sb + 0xE4) != 0 || !v->journal_ino) { JWHY("its journal is on another device (an external journal): not written by this driver"); return -EROFS; }
    const u8 *raw;
    if (e4_inode_ptr(v, v->journal_ino, &raw) || e4_decode_inode(v, v->journal_ino, raw, jf) || (jf->mode & E4_S_IFMT) != E4_S_IFREG || jf->inline_data) {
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

/* ---------------------------------------------------------------------------------------------- writing journal blocks */

/* n journal blocks from log position pos (no wrap: the caller stays inside [0, maxlen)), from buf. The journal file may be in pieces: one write per contiguous run. */
static int jwrite(Ext4Vol *v, u32 pos, const u8 *buf, u32 n) {
    Ext4Jnl *j = v->jnl;
    while (n) {
        Ext4Map m;
        int rc = ext4_map_block(&j->jf, pos, &m);
        if (rc) return rc;
        if (m.kind != E4_MAP_MAPPED || !e4_blk_ok(v, m.pblk)) return -EIO;
        u32 k = m.run < n ? (u32)m.run : n;
        rc = e4_dev_write(v, m.pblk << v->bshift, buf, (size_t)k << v->bshift);
        if (rc) return rc;
        pos += k;
        buf += (size_t)k << v->bshift;
        n -= k;
    }
    return 0;
}

static int jsb_write(Ext4Vol *v) {
    Ext4Jnl *j = v->jnl;
    if (j->csum) {                                              /* crc32c(~0, the 1024 bytes with the checksum as zeros), not seeded with the uuid */
        put_be32(j->jsb + 0xFC, 0);
        put_be32(j->jsb + 0xFC, e4_crc32c(~0u, j->jsb, 1024));
    }
    return jwrite(v, 0, j->jsb, 1);
}

/* ---------------------------------------------------------------------------------------------- opening and closing */

void e4j_close(Ext4Vol *v) {
    Ext4Jnl *j = v->jnl;
    if (!j) return;
    for (u32 i = 0; i < JHASH; i++) {
        while (j->h[i]) {
            JEnt *e = j->h[i];
            j->h[i] = e->next;
            E4_FREE(e->buf);
            E4_FREE(e);
        }
    }
    E4_FREE(j->busy);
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
    return rc;
}

/* ---------------------------------------------------------------------------------------------- the running transaction's table */

static u32 hslot(u64 blk) { return (u32)((blk * 0x9E3779B97F4A7C15ull) >> 52) & (JHASH - 1); }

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

/* ---------------------------------------------------------------------------------------------- the busy list */

/* Blocks freed in the running transaction: not handed out again before it is committed (ordered mode). -ENOMEM when the list cannot grow: the caller's free then
 * fails and marks the volume (a block reused before the commit could take new data that the committed state still gives to the file that had it). */
int e4j_busy_add(Ext4Vol *v, u64 s, u64 len) {
    Ext4Jnl *j = v->jnl;
    if (!j || !len) return 0;
    u64 e = s + len;
    u32 lo = 0, hi = j->nbusy;
    while (lo < hi) {                                           /* the first range that ends at or after s */
        u32 mid = lo + (hi - lo) / 2;
        if (j->busy[2 * mid + 1] < s) lo = mid + 1;
        else hi = mid;
    }
    u32 k = lo;
    while (k < j->nbusy && j->busy[2 * k] <= e) {               /* the ranges it touches become one */
        if (j->busy[2 * k] < s) s = j->busy[2 * k];
        if (j->busy[2 * k + 1] > e) e = j->busy[2 * k + 1];
        k++;
    }
    if (k == lo) {                                              /* a new range at lo */
        if (j->nbusy == j->cbusy) {
            u32 nc = j->cbusy ? j->cbusy * 2 : 64;
            u64 *nb = E4_ALLOC((size_t)nc * 2 * sizeof *nb);
            if (!nb) return -ENOMEM;
            if (j->nbusy) memcpy(nb, j->busy, (size_t)j->nbusy * 2 * sizeof *nb);
            E4_FREE(j->busy);
            j->busy = nb;
            j->cbusy = nc;
        }
        memmove(j->busy + 2 * (lo + 1), j->busy + 2 * lo, (size_t)(j->nbusy - lo) * 2 * sizeof *j->busy);
        j->nbusy++;
    } else if (k > lo + 1) {                                    /* ranges lo+1 .. k-1 are merged into lo */
        memmove(j->busy + 2 * (lo + 1), j->busy + 2 * k, (size_t)(j->nbusy - k) * 2 * sizeof *j->busy);
        j->nbusy -= k - lo - 1;
    }
    j->busy[2 * lo] = s;
    j->busy[2 * lo + 1] = e;
    j->busy_blocks += len;
    return 0;
}

/* blk itself when it is not busy, else the first block after its busy range. */
u64 e4j_busy_end(const Ext4Vol *v, u64 blk) {
    const Ext4Jnl *j = v->jnl;
    if (!j || !j->nbusy) return blk;
    u32 lo = 0, hi = j->nbusy;
    while (lo < hi) {
        u32 mid = lo + (hi - lo) / 2;
        if (j->busy[2 * mid + 1] <= blk) lo = mid + 1;
        else hi = mid;
    }
    return (lo < j->nbusy && j->busy[2 * lo] <= blk) ? j->busy[2 * lo + 1] : blk;
}

/* Before an operation: a transaction that has grown past a quarter of the journal is committed first, and so is one whose freed blocks are what a nearly full
 * volume is waiting for (they become usable at its commit). */
int e4j_op_begin(Ext4Vol *v) {
    Ext4Jnl *j = v->jnl;
    if (!j) return 0;
    u32 soft = capacity(j) / 4;
    if (soft > 8192) soft = 8192;                               /* (and memory: 32 MiB of 4 KiB blocks at most) */
    bool big = v->ndirty + j->n + 8 > soft;
    bool waiting = j->busy_blocks && (v->free_blocks < j->busy_blocks || v->free_blocks - j->busy_blocks < v->blocks / 32 + 64);
    return (big || waiting) ? ext4_sync(v) : 0;
}

/* ---------------------------------------------------------------------------------------------- the commit */

typedef struct { u64 blk; const u8 *buf; } JBlk;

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

/* Every block to its place, adjacent blocks in one write. */
static int checkpoint(Ext4Vol *v, const JBlk *a, u32 n) {
    u32 RUN = (1u << 20) >> v->bshift;                          /* at most 1 MiB in one write, at most 64 blocks */
    if (RUN > 64) RUN = 64;
    if (RUN < 1) RUN = 1;
    u8 *run = E4_ALLOC((size_t)RUN << v->bshift);
    int rc = 0;
    for (u32 i = 0; i < n && !rc;) {
        u32 k = 1;
        while (run && i + k < n && k < RUN && a[i + k].blk == a[i].blk + k) k++;
        if (k == 1 || !run) {
            rc = e4_dev_write(v, a[i].blk << v->bshift, a[i].buf, v->bsize);
        } else {
            for (u32 q = 0; q < k; q++) memcpy(run + ((size_t)q << v->bshift), a[i + q].buf, v->bsize);
            rc = e4_dev_write(v, a[i].blk << v->bshift, run, (size_t)k << v->bshift);
        }
        i += k;
    }
    E4_FREE(run);
    return rc;
}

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

/* The transaction, too big for the journal: written to its places between a "not clean" and a "clean" state, as a volume without a journal is. */
static int commit_unjournaled(Ext4Vol *v, JBlk *a, u32 n) {
    if (!v->jnl->told_big) {
        E4_LOG("a transaction of %u blocks does not fit the journal (%u blocks): written without it (a crash now would cost an e2fsck)", n, capacity(v->jnl));
        v->jnl->told_big = true;
    }
    v->state &= ~1u;
    e4_sb_update(v);
    memcpy(v->jnl->sbblk + (1024 & (v->bsize - 1)), v->sb, 1024);   /* (the superblock's block among the blocks says "not clean" too) */
    int rc = e4_dev_write(v, 1024, v->sb, 1024);
    if (!rc) rc = e4_dev_flush(v);
    if (!rc) rc = checkpoint(v, a, n);
    if (!rc) rc = e4_dev_flush(v);
    if (rc) return rc;
    v->state |= 1u;
    e4_sb_update(v);
    rc = e4_dev_write(v, 1024, v->sb, 1024);
    if (!rc) rc = e4_dev_flush(v);
    return rc;
}

/* An error the writer cannot undo (e4_error): the running transaction is abandoned, never committed. The disk keeps what the last commit made of it, which is
 * consistent (a commit that was cut short is in the journal, needs_recovery is set: the replay finishes it); only the error bit is added, to the superblock as that
 * commit wrote it, so that e2fsck checks the volume and the next mount refuses to write it until then. Nothing else is written from here on (dev_write refuses). */
void e4j_abort(Ext4Vol *v) {
    Ext4Jnl *j = v->jnl;
    u8 *sb = j->sbblk + (1024 & (v->bsize - 1));
    e4_st16(sb + 0x3A, e4_le16(sb + 0x3A) | 2u);                /* s_state: errors */
    if (v->csum) e4_st32(sb + 0x3FC, e4_crc32c(~0u, sb, 0x3FC));
    if (v->dev.write(v->dev.ctx, j->sbno << v->bshift, j->sbblk, v->bsize) == 0 && v->dev.flush) v->dev.flush(v->dev.ctx);
}

/* Commits the running transaction and checkpoints it (see the top of the file). Called by ext4_sync after the changed inodes went into their blocks. */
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
    JBlk *a = E4_ALLOC((size_t)(n + 1) * sizeof *a);            /* every allocation before anything changes (the superblock's copy) or is written: a commit that */
    u8 *d = E4_ALLOC(v->bsize), *buf = E4_ALLOC((size_t)batch << v->bshift), *cb = E4_ZALLOC(v->bsize);   /* finds no memory leaves all as it was */
    if (!a || !d || !buf || !cb) {
        E4_FREE(a);
        E4_FREE(d);
        E4_FREE(buf);
        E4_FREE(cb);
        return -ENOMEM;
    }
    u32 k = 0;
    for (u32 i = 0; i < v->nslots; i++) {
        Ext4Slot *s = &v->slots[i];
        if (s->dirty && k < n) { a[k].blk = s->blk; a[k].buf = s->buf; k++; }
    }
    for (u32 i = 0; i < JHASH; i++)
        for (JEnt *e = j->h[i]; e && k < n; e = e->next) { a[k].blk = e->blk; a[k].buf = e->buf; k++; }
    e4_sb_update(v);                                            /* the superblock's block: counts, the orphan list, the write time */
    memcpy(j->sbblk + (1024 & (v->bsize - 1)), v->sb, 1024);
    bool have_sb = false;
    for (u32 i = 0; i < k; i++) if (a[i].blk == j->sbno) { a[i].buf = j->sbblk; have_sb = true; }
    if (!have_sb) { a[k].blk = j->sbno; a[k].buf = j->sbblk; k++; }
    jblk_sort(a, k);

    u32 tail = j->csum ? 4 : 0;
    u32 per = (v->bsize - 12 - 16 - tail) / j->tagsz;           /* copies one descriptor block describes (the first tag is followed by the uuid) */
    u32 ndesc = (k + per - 1) / per, need = k + ndesc + 1;
    int rc;
    if (need > capacity(j)) {
        rc = commit_unjournaled(v, a, k);
        goto done;
    }
    /* the journal's superblock says where this transaction starts; then the descriptors and the copies */
    put_be32(j->jsb + 0x1C, j->first);
    put_be32(j->jsb + 0x18, j->tid);
    rc = jsb_write(v);
    u32 pos = j->first;
    for (u32 i = 0; i < k && !rc;) {
        u32 c = k - i < per ? k - i : per;
        memset(d, 0, v->bsize);                                 /* the descriptor: one tag per copy that follows it */
        put_be32(d, JBD_MAGIC);
        put_be32(d + 4, JBD_DESCRIPTOR);
        put_be32(d + 8, j->tid);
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
        put_be32(cb + 8, j->tid);
        put_be32(cb + 0x30, (u32)(v->now_sec >> 32));            /* h_commit_sec (64 bits), h_commit_nsec */
        put_be32(cb + 0x34, (u32)v->now_sec);
        put_be32(cb + 0x38, v->now_ns);
        if (j->csum) put_be32(cb + 0x10, e4_crc32c(j->seed, cb, v->bsize));    /* (type and size stay 0 with csum v2 and v3) */
        rc = jwrite(v, pos, cb, 1);
    }
    if (!rc) rc = e4_dev_flush(v);                              /* committed: from here a crash replays the transaction */
    if (!rc) rc = checkpoint(v, a, k);
    if (!rc) rc = e4_dev_flush(v);
    if (!rc) {
        put_be32(j->jsb + 0x1C, 0);                             /* empty again */
        put_be32(j->jsb + 0x18, j->tid + 1);
        rc = jsb_write(v);
        if (!rc) rc = e4_dev_flush(v);
    }
done:
    if (rc) {
        if (!v->wr_err) v->wr_err = rc;
        E4_LOG("committing transaction %u failed (%d): the volume needs its journal replayed and e2fsck", j->tid, rc);
    } else {
        j->tid++;
        for (u32 i = 0; i < v->nslots; i++) v->slots[i].dirty = false;
        v->ndirty = 0;
        for (u32 i = 0; i < JHASH; i++) {
            while (j->h[i]) {
                JEnt *e = j->h[i];
                j->h[i] = e->next;
                E4_FREE(e->buf);
                E4_FREE(e);
            }
        }
        j->n = 0;
        j->nbusy = 0;
        j->busy_blocks = 0;
        v->n_commits++;
    }
    E4_FREE(a);
    E4_FREE(d);
    E4_FREE(buf);
    E4_FREE(cb);
    return rc ? rc : v->wr_err;
}
