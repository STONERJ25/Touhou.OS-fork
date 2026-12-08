/*
 * The core of mkfs.ext4: what a new volume looks like (the plan) and writing it through a callback. No system call is made here, so the same file is built
 * into TouhouOS's mkfs and, on the host, into the program that tests/host/test_mkfs_ext4.py compares with e2fsprogs' mke2fs. See ext4mk.c for the rules and
 * docs/EXT4.md ("Making a volume") for what is made and what is not.
 */
#ifndef MKFS_EXT4MK_H
#define MKFS_EXT4MK_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

/* What the user asked for. Zero means "the default for this size", as mke2fs.conf's [defaults] and [fs_types] of e2fsprogs 1.47 give it. */
typedef struct {
    const char *fs_type;            /* "ext4" (the default), "ext3" or "ext2": the feature set to start from */
    uint32_t block_size;            /* -b: 1024, 2048, 4096 ... 65536 */
    uint64_t inodes;                /* -N */
    uint32_t inode_ratio;           /* -i: bytes per inode (as given: it may be below the block size) */
    uint32_t usage_ratio;           /* -T: the usage type's bytes per inode (like the size's default, never below the block size) */
    uint32_t inode_size;            /* -I: 128, 256 ... the block size */
    int32_t reserved_permille;      /* -m in tenths of a percent; -1: the default 5 % */
    char label[17];                 /* -L (16 bytes at most) */
    char features[256];             /* -O: a comma-separated list, "^name" takes a feature away; applied after the type's defaults */
    uint32_t journal_mib;           /* -J size=: the journal in MiB; 0: by the size of the volume */
    bool no_journal;                /* (the effect of -O ^has_journal, kept for the description) */
    uint8_t uuid[16];               /* -U */
    bool have_uuid;
    uint8_t hash_seed[16];          /* -E hash_seed= */
    bool have_hash_seed;
    uint32_t root_uid, root_gid;    /* -E root_owner= (default 0:0: mkfs runs as root on TouhouOS) */
    int64_t now;                    /* the creation time (seconds since 1970) */
    bool assume_zeroed;             /* -E assume_zeroed: the device reads as zeros already (a new sparse image file); nothing is zeroed, as mke2fs does after a discard */
} Mk4Request;

/* A range of blocks in use, sorted and merged in Mk4Plan.used. */
typedef struct { uint64_t start, end; } Mk4Range;                 /* [start, end) */

typedef struct { uint64_t lblk, pblk; uint32_t len; } Mk4Extent;

typedef struct {
    uint64_t block_bitmap, inode_bitmap, inode_table;
    uint32_t free_blocks, free_inodes, used_dirs, itable_unused;
    uint16_t flags;
    bool has_super;                 /* a superblock copy, the descriptors and the reserved descriptor blocks at its start */
} Mk4Group;

typedef struct {
    /* geometry */
    uint32_t bs, log_bs;            /* block size = 1024 << log_bs */
    uint64_t blocks, first_data_block;
    uint32_t bpg, groups, ipg, ibpg, inode_size, desc_size, desc_per_block;
    uint64_t inodes, r_blocks;
    uint32_t gdt_blocks, rsv_gdt, flex_size, log_flex;
    uint32_t compat, incompat, ro_compat;
    const char *size_type;          /* "floppy", "small", "default", "big", "huge" (mke2fs.conf's usage types by size) */
    /* where things are */
    Mk4Group *g;
    Mk4Range *used;
    size_t nused, capused;
    uint64_t root_block;
    uint64_t lf_blocks[16];
    uint32_t lf_nblocks;
    uint64_t dind_block;            /* the resize inode's double-indirect block (0: no resize inode) */
    uint32_t journal_blocks;
    Mk4Extent jext[512];
    uint32_t njext;
    uint64_t journal_leaf;          /* the extent tree's leaf block when the journal has more than 4 extents (0: the extents fit in the inode) */
    uint64_t *jmap;                 /* without extent (ext3): the journal's blocks in order, mapped by the indirect blocks below (jext then lists their runs) */
    uint64_t jind0, jdind;          /* ... the indirect block of i_block[12], the double-indirect block of i_block[13] */
    uint64_t *jind;                 /* ... the indirect blocks below the double-indirect one */
    uint32_t njind;
    uint64_t overhead, free_blocks, free_inodes;
    /* identity */
    uint8_t uuid[16], hash_seed[16];
    char label[17];
    int64_t now;
    uint32_t root_uid, root_gid;
    bool assume_zeroed;
    uint32_t csum_seed;
    uint64_t kbytes_written;
} Mk4Plan;

/* The device. write: 0 or -errno, any offset and length; zero: write zeros over [off, off + n) (NULL: write() is called with a buffer of zeros); flush: the
 * device's cache (may be NULL). progress (may be NULL) is told how many bytes of the whole are done, now and then. */
typedef struct {
    void *ctx;
    int (*write)(void *ctx, uint64_t off, const void *buf, size_t n);
    int (*zero)(void *ctx, uint64_t off, uint64_t n);
    int (*flush)(void *ctx);
    void (*progress)(void *ctx, uint64_t done, uint64_t total);
} Mk4Dev;

void mk4_request_defaults(Mk4Request *r);
/* Parses one -O list into r->features (appended) after checking every name; 0 or -1 with err filled. */
int  mk4_add_features(Mk4Request *r, const char *list, char *err, size_t errlen);
/* Works out the volume for a device of `bytes` bytes. 0, or -1 with err filled (too small, a feature this mkfs does not make, an impossible combination). */
int  mk4_plan(const Mk4Request *r, uint64_t bytes, Mk4Plan *p, char *err, size_t errlen);
/* The feature names of the plan, space separated, in dumpe2fs's order. */
void mk4_feature_text(const Mk4Plan *p, char *out, size_t cap);
/* Writes the volume. 0, or -errno of the first write that failed (with err filled: what was being written, at which byte). */
int  mk4_write(Mk4Plan *p, const Mk4Dev *dev, char *err, size_t errlen);
void mk4_free(Mk4Plan *p);
/* "11111111-2222-3333-4444-555555555555" -> 16 bytes; 0 or -1 */
int  mk4_parse_uuid(const char *s, uint8_t out[16]);
void mk4_uuid_text(const uint8_t u[16], char *out);              /* 37 bytes */

#endif
