/*
 * ext2, ext3 and ext4: the volume, inode, extent, block map and directory parser behind kernel/fs/ext4.c (the VFS glue), the writer (ext4_write.c) and the journal it
 * writes through (ext4_journal.c). Written from the published description of the on-disk layout (the kernel.org "ext4 Disk Layout" document and the e2fsprogs manual pages ext4(5),
 * mke2fs(8), e2fsck(8) and debugfs(8)), checked against the observed behaviour of mke2fs, dumpe2fs, debugfs and e2fsck; no source of Linux or e2fsprogs was read.
 * docs/EXT4.md lists what is supported and what was checked against what.
 *
 * Three rules shape every function here:
 *   - the volume is not trusted. Every length, block number, extent, count and inode number is checked before it is used, loops are bounded by counters or by a
 *     strictly decreasing quantity (a damaged or hostile image ends in -EIO, never in a hang, an overrun or a panic), nothing recurses on volume data, and memory has
 *     fixed ceilings (E4_CACHE_BYTES, E4_RA_BYTES, one inode's inline data);
 *   - the reader (ext4_core.c) never writes: a volume opened without a write callback (Ext4Dev.write == NULL) is never written, whatever is asked of it. Writing is the
 *     business of ext4_write.c and ext4_journal.c, and only for a volume that ext4_rw_check() accepted (docs/EXT4.md, "Writing": only features it writes correctly, a
 *     journal only of the kind it writes);
 *   - one Ext4File per inode: ext4_file_open() hands out the inode that is already open (with a reference) instead of a second copy, so that a change made through one
 *     path (a rename that drops a link, a write) is seen by every other holder, and no stale copy is ever written back over a newer one.
 *
 * The parser knows nothing of the VFS, of locks or of block devices. It reads and writes through Ext4Dev (byte-granular callbacks) and allocates through the E4_* macros, so
 * the very same source is built for the host (tests/host/ext4tool.c, with -DEXT4_HOST) and run under AddressSanitizer in the tests. The caller serialises: one Ext4Vol (and
 * the Ext4Files made from it) is used by one thread at a time. Buffers handed to the callbacks are always heap memory, never the stack (the block layer's rule).
 */
#ifndef EXT4_PRIV_H
#define EXT4_PRIV_H

#ifdef EXT4_HOST
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <errno.h>
#include <sys/types.h>
typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;
typedef int8_t s8;
typedef int16_t s16;
typedef int32_t s32;
typedef int64_t s64;
#define E4_ALLOC(n)     malloc(n)
#define E4_ZALLOC(n)    calloc(1, (n))
#define E4_FREE(p)      free(p)
#define E4_LOG(...)     do { fprintf(stderr, "ext4: " __VA_ARGS__); fputc('\n', stderr); } while (0)
#else
#include "kernel.h"
#include "mm.h"
#include "abi.h"
#define E4_ALLOC(n)     kmalloc(n)
#define E4_ZALLOC(n)    kzalloc(n)
#define E4_FREE(p)      kfree(p)
#define E4_LOG(...)     klog("Keine", "ext4: " __VA_ARGS__)
#endif

#ifndef ENOKEY
#define ENOKEY 126                              /* "required key not available": the number Linux uses; an encrypted inode answers it */
#endif

/* ---- ceilings that keep a hostile volume from taking the machine down ---- */
#define E4_MAX_BLOCK_LOG 6                      /* block sizes 1 KiB .. 64 KiB */
#define E4_MAX_GROUPS    (1u << 22)             /* block groups (a 512 TiB volume of 4 KiB blocks) */
#define E4_MAX_DEPTH     5                      /* levels of an extent tree below the root */
#define E4_NAME_MAX      255
#define E4_MAX_SIZE      (1ull << 48)           /* no file of this format is larger: 2^32 blocks of 64 KiB */
#define E4_CACHE_BYTES   (1u << 20)             /* metadata blocks kept per volume (direct mapped) */
#define E4_RA_BYTES      (64u * 1024)           /* read-ahead window of an open file, used for small reads */
#define E4_INDEX_MIN     (128u * 1024)          /* a directory this big gets a name index for its lookups (hashed directories are read in order, so without one a lookup scans) */
#define E4_INDEX_MAX_ENTRIES (1u << 20)         /* ... unless it has more entries than this (the table would take 8 MiB) */
#define E4_INLINE_AREA   56                    /* bytes of directory entries in i_block of an inline directory (after the parent's inode number) */
#define E4_DX_MAX_HOPS   64                     /* leaves a lookup follows for one hash that spills over block boundaries; more than that and the directory is scanned instead */
#define E4_OHASH         64                     /* chains of the registry of open inodes */

/* ---- file types, the numbers of the C library's dirent.h and stat.h ---- */
#define E4_DT_UNKNOWN 0
#define E4_DT_FIFO    1
#define E4_DT_CHR     2
#define E4_DT_DIR     4
#define E4_DT_BLK     6
#define E4_DT_REG     8
#define E4_DT_LNK     10
#define E4_DT_SOCK    12

#define E4_S_IFMT   0170000u
#define E4_S_IFSOCK 0140000u
#define E4_S_IFLNK  0120000u
#define E4_S_IFREG  0100000u
#define E4_S_IFBLK  0060000u
#define E4_S_IFDIR  0040000u
#define E4_S_IFCHR  0020000u
#define E4_S_IFIFO  0010000u

/* ---- feature words (superblock 0x5C, 0x60, 0x64) ---- */
#define E4_COMPAT_HAS_JOURNAL     0x0004u
#define E4_COMPAT_DIR_INDEX       0x0020u
#define E4_COMPAT_SPARSE_SUPER2   0x0200u

#define E4_SBF_UNSIGNED_HASH      0x0002u       /* s_flags (0x160): the directory hashes read name bytes as unsigned (a volume made where char is unsigned) */

#define E4_INCOMPAT_COMPRESSION   0x0001u       /* refused */
#define E4_INCOMPAT_FILETYPE      0x0002u
#define E4_INCOMPAT_RECOVER       0x0004u       /* the journal holds transactions that were never written to their place */
#define E4_INCOMPAT_JOURNAL_DEV   0x0008u       /* an external journal, not a filesystem: refused */
#define E4_INCOMPAT_META_BG       0x0010u
#define E4_INCOMPAT_EXTENTS       0x0040u
#define E4_INCOMPAT_64BIT         0x0080u
#define E4_INCOMPAT_MMP           0x0100u
#define E4_INCOMPAT_FLEX_BG       0x0200u
#define E4_INCOMPAT_EA_INODE      0x0400u
#define E4_INCOMPAT_DIRDATA       0x1000u       /* refused */
#define E4_INCOMPAT_CSUM_SEED     0x2000u
#define E4_INCOMPAT_LARGEDIR      0x4000u
#define E4_INCOMPAT_INLINE_DATA   0x8000u
#define E4_INCOMPAT_ENCRYPT       0x10000u
#define E4_INCOMPAT_CASEFOLD      0x20000u
#define E4_INCOMPAT_SUPPORTED     (E4_INCOMPAT_FILETYPE | E4_INCOMPAT_RECOVER | E4_INCOMPAT_META_BG | E4_INCOMPAT_EXTENTS | E4_INCOMPAT_64BIT | E4_INCOMPAT_MMP | \
                                   E4_INCOMPAT_FLEX_BG | E4_INCOMPAT_EA_INODE | E4_INCOMPAT_CSUM_SEED | E4_INCOMPAT_LARGEDIR | E4_INCOMPAT_INLINE_DATA | \
                                   E4_INCOMPAT_ENCRYPT | E4_INCOMPAT_CASEFOLD)

#define E4_RO_SPARSE_SUPER        0x0001u
#define E4_RO_HUGE_FILE           0x0008u
#define E4_RO_BIGALLOC            0x0200u

/* ---- inode flags (inode offset 0x20) ---- */
#define E4_FL_ENCRYPT     0x00000800u
#define E4_FL_INDEX       0x00001000u           /* a directory with a hash tree (dir_index) */
#define E4_FL_HUGE_FILE   0x00040000u
#define E4_FL_CASEFOLD    0x40000000u           /* names are compared folded: the tree hashes the folded name, which this driver cannot make */
#define E4_FL_EXTENTS     0x00080000u
#define E4_FL_INLINE_DATA 0x10000000u

#define E4_ROOT_INO 2u
#define E4_EXT_MAGIC 0xF30Au
#define E4_XATTR_MAGIC 0xEA020000u

/* little-endian loads from unaligned bytes */
static inline u16 e4_le16(const u8 *p) { return (u16)(p[0] | (u16)p[1] << 8); }
static inline u32 e4_le32(const u8 *p) { return (u32)p[0] | (u32)p[1] << 8 | (u32)p[2] << 16 | (u32)p[3] << 24; }
static inline u64 e4_le64(const u8 *p) { return (u64)e4_le32(p) | (u64)e4_le32(p + 4) << 32; }

/* ---- the device ---- */
typedef struct Ext4Dev {
    int (*read)(void *ctx, u64 off, void *buf, size_t len);   /* bytes of the volume; 0 or -errno; never asked for anything past `size` */
    void *ctx;
    u64 size;                                                 /* bytes */
    u32 sector;                                               /* the device's sector size (an alignment hint only) */
    int (*write)(void *ctx, u64 off, const void *buf, size_t len);    /* NULL: a read-only volume (the reader never calls it; the writer refuses to start) */
    int (*flush)(void *ctx);                                  /* the device's own write cache to the medium (may be NULL) */
} Ext4Dev;

static inline void e4_st16(u8 *p, u32 x) { p[0] = (u8)x; p[1] = (u8)(x >> 8); }
static inline void e4_st32(u8 *p, u32 x) { p[0] = (u8)x; p[1] = (u8)(x >> 8); p[2] = (u8)(x >> 16); p[3] = (u8)(x >> 24); }

typedef struct Ext4Vol Ext4Vol;
typedef struct Ext4File Ext4File;

/* ---- mapping a file's logical blocks to the volume's ---- */
enum { E4_MAP_HOLE = 0, E4_MAP_MAPPED = 1, E4_MAP_UNWRITTEN = 2 };
typedef struct Ext4Map {
    int kind;                                   /* E4_MAP_* */
    u64 pblk;                                   /* the volume block of the asked logical block (mapped only) */
    u64 run;                                    /* how many blocks from there on are the same kind (and, if mapped, contiguous on the volume): at least 1 */
} Ext4Map;

/* ---- an open inode ---- */
struct Ext4File {
    Ext4Vol *v;
    u32 ino;
    u32 mode;                                   /* type and permission bits as stored (no VFS bits mixed in) */
    u32 uid, gid, nlink;
    u64 size;                                   /* bytes (regular files: the 64-bit size; others: see docs/EXT4.md) */
    s64 atime, ctime, mtime, crtime;            /* seconds since 1970, with the epoch bits of the extra field */
    u32 atime_ns, ctime_ns, mtime_ns, crtime_ns;
    u32 flags;                                  /* i_flags */
    u64 blocks512;                              /* blocks held, in units of 512 bytes (the huge_file unit is converted) */
    u64 xattr_blk;                              /* i_file_acl: the block of extended attributes (0: none) */
    u32 extra_isize;                            /* the inode's extra fields: its in-inode attributes start at 128 + this */
    u32 generation;
    u64 rdev;                                   /* device nodes: the number as the C library's makedev() writes it */
    u8 iblock[60];                              /* i_block as stored: extent root, block map, fast link target, inline data's first 60 bytes */
    bool inline_data, extents, encrypted, fast_link;
    u8 *inl;                                    /* inline data beyond i_block: the value of system.data (a copy), or NULL */
    u32 inl_len;
    /* caches */
    bool mc_ok;                                 /* the last mapping found: blocks [mc_l, mc_l + mc.run) */
    u64 mc_l;
    Ext4Map mc;
    u64 dir_hint;                               /* directories: the block where the last lookup found its name (the next lookup starts there) */
    u64 dir_cookie;                             /* directories: the position the last ext4_dir_next() returned (known to be the start of an entry) */
    bool dir_cookie_ok;
    u32 *hidx;                                  /* directories of 128 KiB and more: a name index built at the first lookup (open addressing; a slot holds the position of an entry plus one) */
    u32 hmask;                                  /* slots - 1 */
    bool hdone;                                 /* the index was built, or building it was given up (the lookup then reads the blocks in order) */
    bool dx_bad;                                /* the directory's hash tree was found damaged (logged once): its lookups read the blocks instead */
    /* a hashed directory listed in hash order (ext4_dir_next): its leaves in the index's order, and the sorted keys of the last leaf read; the writer drops both
       whenever the directory changes (dir_changed) */
    u32 *dxl_hash, *dxl_lblk, dxl_n, dxl_version;
    bool dxl_ok;
    u64 *dxk_key;                               /* the leaf's names' keys, sorted, and where each entry is in the leaf */
    u32 *dxk_off;
    u32 dxk_n, dxk_lblk;
    bool dxk_ok;
    u8 *ra;                                     /* read-ahead window */
    u64 ra_off;
    u32 ra_len;
    /* the registry of open inodes (one Ext4File per inode, see the rules above) */
    int refs;
    Ext4File *onext;
    /* the writer (ext4_write.c) */
    bool idirty;                                /* fields above changed in memory and not yet written to the inode (ext4_inode_flush writes them) */
    bool doomed;                                /* the writer removed its last name: freed at the last ext4_file_close() */
    bool reshape;                               /* its extent tree has more nodes than its entries need: packed again before the call returns */
    u64 goal;                                   /* where the next block of this file should go (the volume block after its last allocation) */
    bool orphan;                                /* on the orphan list (a journaled volume: doomed while somebody still has it open) */
    u32 orphan_next;                            /* the next inode of the list (stored in i_dtime while on it) */
    u32 mtid, dtid;                             /* 1 + the transaction that last changed its metadata / what fdatasync needs of it (size, blocks; 0: none
                                                   since it was opened): ext4_fsync commits only when it is the running one */
};

typedef struct Ext4DirEnt {                     /* what a directory walk returns */
    u32 ino;
    u32 type;                                   /* E4_DT_*; unknown types are looked up in the inode */
    u32 namelen;
    char name[E4_NAME_MAX + 1];
} Ext4DirEnt;

typedef struct Ext4Stat {
    u64 bsize, blocks, bfree, bavail, files, ffree;
} Ext4Stat;

/* An extended attribute as stored: the name index (1 user., 2 system.posix_acl_access, 3 system.posix_acl_default, 4 trusted., 6 security., 7 system., 8 system.richacl;
 * others have no prefix this driver knows), the name after the prefix, and the value: in place (val) or, with ea_inode, in inode vino. The pointers are valid during the call. */
typedef struct Ext4Xattr {
    u32 index;
    const u8 *name;
    u32 nlen;
    const u8 *val;
    u32 vlen, vino;
} Ext4Xattr;
typedef int (*Ext4XattrFn)(void *ctx, const Ext4Xattr *a);      /* nonzero: stop the walk and return that */

#define E4_XATTR_MAX 65536u                     /* the largest value this driver hands out (Linux's XATTR_SIZE_MAX) */
#ifndef ENODATA
#define ENODATA 61                              /* "no data available": the number Linux uses for an attribute that is not there */
#endif
#ifndef EOPNOTSUPP
#define EOPNOTSUPP 95
#endif

typedef struct Ext4Slot { u64 blk; u8 *buf; bool dirty; u8 ok; u32 okino; } Ext4Slot;
/* dirty: changed by the writer; without a journal written back before the slot is reused and at every sync, with one handed to the running transaction
 * (ext4_journal.c). ok: the E4_OK_* checks of metadata_csum this copy passed for inode okino since the slot was filled (e4_slot_ok). */

/* jbd2, the journal's format (big-endian): block types, feature bits (s_feature_incompat at 0x28 of its superblock) and tag flags */
#define JBD_MAGIC 0xC03B3998u
#define JBD_DESCRIPTOR 1u
#define JBD_COMMIT 2u
#define JBD_REVOKE 5u
#define JBD_FEAT_REVOKE 0x1u
#define JBD_FEAT_64BIT 0x2u
#define JBD_FEAT_ASYNC 0x4u
#define JBD_FEAT_CSUM2 0x8u
#define JBD_FEAT_CSUM3 0x10u
#define JBD_FEAT_FAST 0x20u
#define JBD_TAG_ESCAPE 0x1u
#define JBD_TAG_SAME_UUID 0x2u
#define JBD_TAG_LAST 0x8u

typedef struct Ext4Jnl Ext4Jnl;                 /* the journal a read-write mount writes (ext4_journal.c) */

/* One block of the journal's replay: the volume block `blk` reads as the journal's copy in volume block `jblk` (E4_OV_ESCAPED: its first four bytes were the journal's
 * magic number, which the journal stores as zeros). Sorted by blk; the newest transaction's copy is the one kept. */
typedef struct Ext4Ov { u64 blk, jblk; } Ext4Ov;
#define E4_OV_ESCAPED (1ull << 63)
#define E4_JR_MAX_BLOCKS (1u << 18)             /* journal blocks a replay keeps (4 MiB of table); a bigger log is not replayed */

#define E4_OPEN_NOREPLAY 1u                     /* ext4_vol_open: leave the journal alone (the mount options noload and norecovery) */

/* ---- the volume ---- */
struct Ext4Vol {
    Ext4Dev dev;
    u32 bsize, bshift;                          /* block size and its log2 */
    u32 ratio;                                  /* blocks per allocation cluster (bigalloc), else 1 */
    u64 blocks, r_blocks;                       /* blocks count and reserved blocks, in blocks */
    u32 inodes, first_ino, ipg, bpg, ngroups;
    u32 first_data_block;
    u32 inode_size, itb;                        /* itb: blocks of one group's inode table */
    u32 desc_size, dpb;                         /* group descriptor size, descriptors per block */
    u32 first_meta_bg;
    u32 rev, compat, incompat, ro_compat;
    u32 state;                                  /* s_state */
    u32 backup_bgs[2];
    u32 overhead;                               /* s_overhead_clusters (0: not recorded) */
    u32 last_orphan;
    u32 free_inodes_sb;
    u32 skipped_names;                          /* directory entries left out because their names contain a slash or a NUL */
    u64 free_blocks_sb;
    u8 uuid[16];
    char label[17];
    u32 hash_seed[4];                           /* s_hash_seed (0xEC): the seed of the directory hashes (all zero: the default one) */
    u32 sb_flags;                               /* s_flags (0x160) */
    u32 journal_ino;                            /* s_journal_inum (0xE0) */
    /* the journal, replayed in memory when the volume needs recovery (nothing is written: reads of the blocks it holds are served from the journal's copies) */
    Ext4Ov *ov;
    u32 nov;
    u32 jr_trans, jr_blocks, jr_revoked, jr_badsum;   /* transactions replayed, blocks they gave, copies left out (revoked; failed their checksum) */
    u32 jr_end;                                 /* the sequence number after the last transaction replayed (the next one's) */
    bool jr_done;                               /* the journal was replayed (jr_why says why not, when the volume needed it) */
    char jr_why[120];
    /* the cache of metadata blocks */
    u32 nslots;
    Ext4Slot *slots;
    /* counters for the tests */
    u64 n_reads, n_read_bytes, n_hits, n_misses;
    u64 n_dx, n_dx_fallback;                    /* lookups the hash tree answered; directories whose tree was given up */
    /* open inodes */
    Ext4File *ohash[E4_OHASH];
    /* the writer (ext4_write.c); everything below is zero for a read-only volume */
    bool rw;                                    /* ext4_rw_begin() succeeded: the volume is being written */
    bool csum;                                  /* metadata_csum: crc32c checksums on every structure */
    bool gdt_csum;                              /* uninit_bg (gdt_csum) without metadata_csum: crc16 of the group descriptors */
    u32 csum_seed;                              /* crc32c of the uuid, or s_checksum_seed (metadata_csum_seed) */
    u8 *sb;                                     /* the superblock as read at the mount (1024 bytes), changed and written back by the writer */
    u8 *gstate;                                 /* per group: 1 = never allocate here (its uninitialised block bitmap did not add up; logged once) */
    u64 free_blocks, free_inodes;               /* the volume's free counts, kept up to date by every allocation */
    u32 dir_rotor;                              /* where the search for a new directory's group starts */
    u32 gen_next;                               /* i_generation of the next new inode */
    int wr_err;                                 /* the first write error (sticky: the volume is not marked clean at the unmount) */
    u64 n_writes, n_write_bytes;
    u32 touched[16], ntouched;                  /* inodes written since the caller last looked (the glue refreshes their vnodes) */
    u64 now_sec;                                /* the time the writer stamps (set by the caller before each operation) */
    u32 now_ns;
    Ext4Jnl *jnl;                               /* the journal of a journaled volume being written (NULL: none, or read only) */
    u32 ndirty;                                 /* dirty slots of the cache (about: the journal's commit counts them itself) */
    u64 n_commits;                              /* transactions committed */
    int err;                                    /* the first error the writer could not undo (e4_error): from then on nothing is changed or written */
    u64 sync_writes;                            /* n_writes after the last sync wrote the superblock (a sync with nothing new writes nothing) */
    u64 nchange;                                /* metadata blocks changed so far (an operation that fails after its first change cannot be undone) */
    u64 n_checkpoints;                          /* the log's transactions written to their places (ext4_journal.c, lazy checkpointing) */
    u64 flushed_writes;                         /* n_writes at the last flush of the device (a flush with nothing new written is left out) */
    u32 stop_after;                             /* the test stop point (ext4.stopcommit=N): frozen after the Nth commit of the mount */
    char stop_name[32];                         /* ... (ext4.stopcommit=NAME): after the first commit that follows a new name containing NAME */
    bool stop_armed;                            /* (such a name was made) */
    bool frozen;                                /* the stop point was reached: nothing more reaches the disk, as if the power had gone */
    bool test_eager;                            /* ext4.eager (tests): every commit checkpointed at once, as before lazy checkpointing */
    /* metadata_csum, verified (the review of 2026-12-08, F11; docs/EXT4.md, "Checksums") */
    bool mcsum;                                 /* the volume has metadata_csum: the checksums below are verified where the structures are read */
    u32 vseed;                                  /* crc32c of the uuid, or s_checksum_seed (metadata_csum_seed) */
    bool sb_badsum;                             /* the superblock failed its checksum: no read-write mount */
    u32 n_badsum;                               /* structures that failed their checksum since the mount (each answered EIO; a writer then marks the volume) */
};

/* ---- ext4_core.c ---- */
int  ext4_vol_open(Ext4Vol **out, const Ext4Dev *dev, u32 flags, char *why, size_t whyn);    /* flags: E4_OPEN_* */
void ext4_vol_close(Ext4Vol *v);
int  ext4_file_open(Ext4Vol *v, u32 ino, Ext4File **out);                        /* -EIO: not an inode of this volume (or damaged); -ENOMEM */
void ext4_file_close(Ext4File *f);
ssize_t ext4_read(Ext4File *f, u64 off, void *buf, size_t n);                    /* regular files; -ENOKEY (encrypted), -EISDIR, -EIO; 0 at the end of the file */
int  ext4_dir_lookup(Ext4File *dir, const char *name, u32 *ino);                 /* -ENOENT, -ENOKEY, -EIO; "." and ".." work too */
int  ext4_dir_next(Ext4File *dir, u64 *cookie, Ext4DirEnt *out);                 /* 1 = an entry, 0 = end, <0 = error; cookie 0 starts; "." and ".." are not returned;
                                                                                    a hashed directory in hash order (the cookie is a hash then), others in block order */
void e4_dir_listing_reset(Ext4File *d);                                           /* (the writer, when a directory changes: the hash-order listing's caches go) */
int  ext4_readlink(Ext4File *f, char *out, size_t cap);                          /* the target's length; writes at most cap bytes, no NUL; -EINVAL, -ENOKEY, -EIO */
int  ext4_statfs(Ext4Vol *v, Ext4Stat *out);                                     /* sums the group descriptors */
int  ext4_group_info(Ext4Vol *v, u32 group, u64 *inode_table, u32 *free_blocks, u32 *free_inodes);
int  ext4_map_block(Ext4File *f, u64 lblk, Ext4Map *m);                          /* for the tests */
u32  ext4_dx_hash(const u32 seed[4], u32 version, const u8 *name, u32 len, u32 *minor);   /* the directory hash: versions 0..5 (legacy, half MD4, TEA, the same unsigned) */
int  ext4_xattrs(Ext4File *f, Ext4XattrFn fn, void *ctx);                        /* every attribute, the inode's first, then its block's: 0, fn's nonzero answer, -EIO */
int  ext4_xattr_get(Ext4File *f, u32 index, const char *name, u8 *buf, size_t cap); /* the value's length (written if cap >= it); -ENODATA, -ERANGE (cap too small), -EIO */
int  ext4_acl_to_xattr(const u8 *disk, u32 len, u8 *out, size_t cap);           /* an ACL as ext4 stores it -> the POSIX ACL attribute format (version 2): its length, -EIO, -ERANGE */
int  ext4_dx_info(Ext4File *dir, u32 *version, u32 *levels);                     /* the hash tree's root: 0, or -EIO (damaged), -ENOTDIR, -ENOENT (no tree) */
const char *ext4_flavour(const Ext4Vol *v);                                      /* "ext2", "ext3" or "ext4", by the features in use */
size_t ext4_feature_text(const Ext4Vol *v, char *buf, size_t cap);               /* "has_journal extent 64bit ..." */
int  ext4_probe_super(const void *sb, size_t len, char *fs, size_t fsn, char *label, size_t labeln);   /* is this 1024-byte superblock an ext2/3/4 one: its name and label (lsblk) */

/* ---- ext4_core.c, for ext4_write.c (not for the glue) ---- */
typedef struct { const u8 *p; u32 len; u64 base, pblk; } DirArea;           /* pblk: the block (0: inline data) */
#define E4_OK_DIR 1u                                    /* a directory block's tail */
#define E4_OK_DX  2u                                    /* a hash-tree node's tail */
#define E4_OK_EXT 4u                                    /* an extent node's tail */
bool e4_slot_ok(const Ext4Vol *v, u64 blk, u32 kind, u32 ino);
void e4_slot_mark(Ext4Vol *v, u64 blk, u32 kind, u32 ino);
int  e4_devread(Ext4Vol *v, u64 off, void *buf, size_t len);
int  e4_vread(Ext4Vol *v, u64 blk, u32 within, u8 *out, size_t len);
int  e4_bget(Ext4Vol *v, u64 blk, const u8 **out);
bool e4_has_super(const Ext4Vol *v, u32 g);
int  e4_inode_ptr(Ext4Vol *v, u32 ino, const u8 **raw);
int  e4_inode_blk(Ext4Vol *v, u32 ino, u64 *blk);                 /* the inode table block that holds it */
/* metadata_csum verified (F11): true when the volume has none, or the checksum is right; a wrong one is counted (n_badsum) and logged once per volume */
bool e4_ino_csum_ok(Ext4Vol *v, u32 ino, const u8 *raw);
bool e4_ext_csum_ok(Ext4Vol *v, u32 ino, u32 gen, const u8 *node);
bool e4_dirblk_csum_ok(Ext4Vol *v, u32 ino, u32 gen, const u8 *b);
bool e4_gd_csum_ok(const Ext4Vol *v, u32 g, const u8 *d);
bool e4_xattr_csum_ok(Ext4Vol *v, u64 blk, const u8 *b);
void e4_badsum(Ext4Vol *v, const char *what, u64 where);
u32  e4_dt_of_mode(u32 mode);
int  e4_decode_inode(Ext4Vol *v, u32 ino, const u8 *raw, Ext4File *f);
bool e4_blk_ok(const Ext4Vol *v, u64 b);
int  e4_dir_area_at(Ext4File *d, u64 pos, DirArea *a);
int  e4_dirent_at(const Ext4Vol *v, bool wide_rec, const u8 *a, u32 len, u32 o, u32 *ino, u32 *nlen, u32 *ftype);
u32  e4_ftype_to_dt(u32 ft);
int  e4_dx_node(Ext4File *d, u64 lblk, bool root, u32 *version, u32 *levels, const u8 **slots, u32 *count);
u32  e4_dx_find(const u8 *s, u32 count, u32 h);
u32  e4_crc32c(u32 crc, const u8 *p, size_t n);

/* ---- ext4_write.c: writing a volume (docs/EXT4.md, "Writing" and "The journal") ----
 * Every call below returns 0 (or a count) or -errno, and leaves the volume consistent when it fails: what was allocated is given back. The caller sets v->now_sec and
 * v->now_ns before each call (the times it stamps). Metadata is changed in the block cache and marked dirty; file data goes to the device at once. Without a journal
 * dirty blocks are written back when their slot is reused and at ext4_sync(), and a crash between two syncs costs an e2fsck run; with one they belong to the running
 * transaction, which ext4_sync() commits (ext4_journal.c), and a crash costs nothing but the changes after the last commit. */
int  ext4_rw_check(Ext4Vol *v, char *why, size_t whyn);         /* can this volume be written by this driver: 0, or -EROFS with the reason (a feature, the state, no write callback) */
int  ext4_rw_begin(Ext4Vol *v);                                  /* the read-write mount: the mount count and time on the disk (the state says "not clean" from the first change on) */
int  ext4_sync(Ext4Vol *v);                                      /* every changed inode and metadata block, the device's flush, then the superblock: counts, and "clean" when it may */
int  ext4_rw_end(Ext4Vol *v);                                    /* the unmount: ext4_sync; the volume is not written after it */
bool ext4_pending(Ext4Vol *v);                                   /* changes that are not on the disk yet (the glue's flusher asks) */
int  ext4_fsync(Ext4File *f, bool datasync);                     /* fsync/fdatasync: the file's data and the metadata it needs (a journaled volume commits only when the
                                                                    file changed in the running transaction; without a journal: ext4_sync) */
int  ext4_checkpoint(Ext4Vol *v);                                /* commit, then the journal's log to its places (the glue's flusher when the volume is quiet) */
bool ext4_log_live(Ext4Vol *v);                                  /* a journaled volume whose log holds transactions not at their places yet */
int  ext4_inode_flush(Ext4File *f);                              /* the inode's fields (mode, owner, times, size, links ...) into its slot of the inode table */
int  ext4_create(Ext4File *dir, const char *name, u32 mode, u32 uid, u32 gid, Ext4File **out);       /* a regular file, fifo or socket (mode says which); -EEXIST */
int  ext4_mkdir(Ext4File *dir, const char *name, u32 mode, u32 uid, u32 gid, Ext4File **out);
int  ext4_symlink(Ext4File *dir, const char *name, const char *target, u32 uid, u32 gid, Ext4File **out);
int  ext4_link(Ext4File *dir, const char *name, Ext4File *f);    /* a new name for f (not a directory) */
int  ext4_unlink(Ext4File *dir, const char *name);               /* not a directory; the inode is freed at the last ext4_file_close() once no name is left */
int  ext4_rmdir(Ext4File *dir, const char *name);
int  ext4_rename(Ext4File *odir, const char *oname, Ext4File *ndir, const char *nname);   /* rename(2), over an existing name too */
ssize_t ext4_write(Ext4File *f, u64 off, const void *buf, size_t n);                     /* regular files; holes are left where nothing was written */
int  ext4_truncate(Ext4File *f, u64 size);                       /* regular files: frees the blocks past the end, keeps the tree as small as it can be */
int  ext4_setattr(Ext4File *f, u32 mode, u32 uid, u32 gid);     /* mode: the permission bits (the type stays); ctime is now */
int  ext4_settimes(Ext4File *f, s64 atime, u32 atime_ns, s64 mtime, u32 mtime_ns);       /* ctime is now */
void e4_slot_writeback(Ext4Vol *v, Ext4Slot *s);                /* (ext4_core.c's cache: a dirty slot before it is reused) */
int  e4_inode_release(Ext4File *f);                              /* (ext4_file_close: the last reference to an inode without names: its blocks and the inode go back) */
int  e4_dev_write(Ext4Vol *v, u64 off, const void *buf, size_t len);    /* (for ext4_journal.c: the device, counted; an error is kept in v->wr_err) */
int  e4_dev_flush(Ext4Vol *v);
void e4_sb_update(Ext4Vol *v);                                   /* the superblock copy: write time, free counts, state, orphan list, features, checksum */
void e4_error(Ext4Vol *v, int rc, const char *what);            /* damage noticed, or a change that cannot be completed nor undone: the volume is marked with errors,
                                                                    with a journal its running transaction is abandoned, and nothing more is written */

/* ---- ext4_journal.c: the journal of a journaled volume being written (docs/EXT4.md, "The journal") ---- */
int  e4j_check(Ext4Vol *v, char *why, size_t whyn);             /* can this driver write the volume's journal: 0, or -EROFS with the reason */
int  e4j_open(Ext4Vol *v, char *why, size_t whyn);              /* the read-write mount: the journal loaded, a pending replay written to the disk, the journal empty */
void e4j_close(Ext4Vol *v);
int  e4j_replay_on_disk(Ext4Vol *v);                             /* (e4j_open) the in-memory replay's blocks to their places */
int  e4j_commit(Ext4Vol *v);                                     /* the running transaction into the log: descriptors and copies, flush, commit block, flush */
int  e4j_checkpoint(Ext4Vol *v);                                 /* the log's committed copies to their places, the log empty (the unmount; a full log; idle) */
bool e4j_log_live(const Ext4Vol *v);                             /* the log holds committed transactions that are not at their places yet */
const u8 *e4j_committed(const Ext4Vol *v, u64 blk);              /* the newest committed copy of a block the log holds (e4_bget reads it before the disk) */
int  e4j_forget(Ext4Vol *v, u64 blk);                            /* a freed block: out of the transaction and the log's table, busy until the checkpoint */
u32  e4j_tid(const Ext4Vol *v);                                  /* the running transaction's sequence number */
void e4j_abort(Ext4Vol *v);                                      /* (e4_error) the running transaction is abandoned; the last commit's superblock gets the error bit */
int  e4j_op_begin(Ext4Vol *v);                                   /* before an operation: commit a transaction that grew too big */
void e4j_put(Ext4Vol *v, u64 blk, u8 *buf);                     /* a dirty block leaves its cache slot into the running transaction (buf is the transaction's now) */
u8  *e4j_take(Ext4Vol *v, u64 blk);                              /* ... and comes back to a slot (NULL: not in the transaction) */
void e4j_drop(Ext4Vol *v, u64 blk);                              /* a block that comes back new leaves the transaction */
u32  e4j_pending(const Ext4Vol *v);                              /* blocks of the transaction outside the cache */
bool e4j_running_has(const Ext4Vol *v, u64 blk);                  /* a block of the running transaction (dirty slot or its table) */
int  e4j_busy_add(Ext4Vol *v, u64 start, u64 len);               /* freed in the running transaction: not handed out before its commit (-ENOMEM) */
u64  e4j_busy_end(const Ext4Vol *v, u64 blk);                    /* blk when it is not busy, else the first block after its busy range */

#endif
