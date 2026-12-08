/*
 * The ext2/ext3/ext4 on-disk format, as far as mkfs writes it: the offsets of the superblock, group descriptor, inode, directory entry, extent and jbd2
 * journal superblock fields, the feature bits and the magic numbers. Sources: the ext4 disk layout description (kernel.org's "ext4 Data Structures and
 * Algorithms": the superblock, block groups, flexible block groups, meta block groups, the resize inode, inodes, extent trees, directory entries and their
 * checksum tails, the checksums of metadata_csum) and its jbd2 part, and the manual pages ext4(5), mke2fs(8), mke2fs.conf(5) and dumpe2fs(8) of e2fsprogs.
 * No code of e2fsprogs or Linux was read.
 *
 * The kernel keeps its own definitions (kernel/fs/ext4_priv.h, written for a reader and a writer of existing volumes); this header is mkfs's alone, so that
 * neither side changes under the other while two agents work on them. Everything on disk is little endian, the journal's own blocks excepted (big endian).
 */
#ifndef MKFS_EXT4FMT_H
#define MKFS_EXT4FMT_H

#define E4_SUPER_OFFSET         1024            /* the primary superblock: bytes 1024..2047 of the volume, whatever the block size */
#define E4_SUPER_SIZE           1024
#define E4_MAGIC                0xEF53
#define E4_ROOT_INO             2
#define E4_RESIZE_INO           7
#define E4_JOURNAL_INO          8
#define E4_FIRST_INO            11              /* the first inode that is not reserved: lost+found */
#define E4_NDIR_BLOCKS          12              /* direct block pointers of a block-mapped inode */
#define E4_IND_BLOCK            12
#define E4_DIND_BLOCK           13

/* ---- superblock fields (byte offsets) */
#define SB_INODES_COUNT         0x00
#define SB_BLOCKS_COUNT_LO      0x04
#define SB_R_BLOCKS_COUNT_LO    0x08
#define SB_FREE_BLOCKS_LO       0x0C
#define SB_FREE_INODES          0x10
#define SB_FIRST_DATA_BLOCK     0x14
#define SB_LOG_BLOCK_SIZE       0x18
#define SB_LOG_CLUSTER_SIZE     0x1C
#define SB_BLOCKS_PER_GROUP     0x20
#define SB_CLUSTERS_PER_GROUP   0x24
#define SB_INODES_PER_GROUP     0x28
#define SB_MTIME                0x2C
#define SB_WTIME                0x30
#define SB_MNT_COUNT            0x34
#define SB_MAX_MNT_COUNT        0x36
#define SB_MAGIC                0x38
#define SB_STATE                0x3A
#define SB_ERRORS               0x3C
#define SB_LASTCHECK            0x40
#define SB_CHECKINTERVAL        0x44
#define SB_CREATOR_OS           0x48
#define SB_REV_LEVEL            0x4C
#define SB_FIRST_INO            0x54
#define SB_INODE_SIZE           0x58
#define SB_BLOCK_GROUP_NR       0x5A
#define SB_FEATURE_COMPAT       0x5C
#define SB_FEATURE_INCOMPAT     0x60
#define SB_FEATURE_RO_COMPAT    0x64
#define SB_UUID                 0x68
#define SB_VOLUME_NAME          0x78
#define SB_RESERVED_GDT_BLOCKS  0xCE
#define SB_JOURNAL_INUM         0xE0
#define SB_HASH_SEED            0xEC
#define SB_DEF_HASH_VERSION     0xFC
#define SB_JNL_BACKUP_TYPE      0xFD
#define SB_DESC_SIZE            0xFE
#define SB_DEFAULT_MOUNT_OPTS   0x100
#define SB_MKFS_TIME            0x108
#define SB_JNL_BLOCKS           0x10C           /* 17 words: the journal inode's i_block[15], i_size_high, i_size */
#define SB_BLOCKS_COUNT_HI      0x150
#define SB_R_BLOCKS_COUNT_HI    0x154
#define SB_FREE_BLOCKS_HI       0x158
#define SB_MIN_EXTRA_ISIZE      0x15C
#define SB_WANT_EXTRA_ISIZE     0x15E
#define SB_FLAGS                0x160
#define SB_LOG_GROUPS_PER_FLEX  0x174
#define SB_CHECKSUM_TYPE        0x175
#define SB_KBYTES_WRITTEN       0x178
#define SB_OVERHEAD_CLUSTERS    0x248
#define SB_CHECKSUM             0x3FC

#define SB_STATE_CLEAN          1
#define SB_ERRORS_CONTINUE      1
#define SB_OS_LINUX             0               /* the inodes' osd fields are laid out as Linux's: the format's own default */
#define SB_DYNAMIC_REV          1
#define SB_FLAGS_SIGNED_HASH    0x1             /* directory hashes read names as signed chars (x86) */
#define SB_DEFM_XATTR_USER      0x0004
#define SB_DEFM_ACL             0x0008
#define SB_HASH_HALF_MD4        1
#define SB_JNL_BACKUP_BLOCKS    1
#define SB_CSUM_CRC32C          1

/* ---- feature bits */
#define COMPAT_DIR_PREALLOC     0x0001
#define COMPAT_HAS_JOURNAL      0x0004
#define COMPAT_EXT_ATTR         0x0008
#define COMPAT_RESIZE_INODE     0x0010
#define COMPAT_DIR_INDEX        0x0020
#define INCOMPAT_FILETYPE       0x0002
#define INCOMPAT_EXTENTS        0x0040
#define INCOMPAT_64BIT          0x0080
#define INCOMPAT_FLEX_BG        0x0200
#define RO_COMPAT_SPARSE_SUPER  0x0001
#define RO_COMPAT_LARGE_FILE    0x0002
#define RO_COMPAT_HUGE_FILE     0x0008
#define RO_COMPAT_GDT_CSUM      0x0010          /* uninit_bg */
#define RO_COMPAT_DIR_NLINK     0x0020
#define RO_COMPAT_EXTRA_ISIZE   0x0040
#define RO_COMPAT_METADATA_CSUM 0x0400

/* ---- group descriptor (32 bytes, or 64 with 64bit) */
#define GD_BLOCK_BITMAP_LO      0x00
#define GD_INODE_BITMAP_LO      0x04
#define GD_INODE_TABLE_LO       0x08
#define GD_FREE_BLOCKS_LO       0x0C
#define GD_FREE_INODES_LO       0x0E
#define GD_USED_DIRS_LO         0x10
#define GD_FLAGS                0x12
#define GD_BLOCK_BITMAP_CSUM_LO 0x18
#define GD_INODE_BITMAP_CSUM_LO 0x1A
#define GD_ITABLE_UNUSED_LO     0x1C
#define GD_CHECKSUM             0x1E
#define GD_BLOCK_BITMAP_HI      0x20
#define GD_INODE_BITMAP_HI      0x24
#define GD_INODE_TABLE_HI       0x28
#define GD_FREE_BLOCKS_HI       0x2C
#define GD_FREE_INODES_HI       0x2E
#define GD_USED_DIRS_HI         0x30
#define GD_ITABLE_UNUSED_HI     0x32
#define GD_BLOCK_BITMAP_CSUM_HI 0x38
#define GD_INODE_BITMAP_CSUM_HI 0x3A

#define BG_INODE_UNINIT         0x1             /* the inode bitmap and table are not in use yet: read as empty */
#define BG_BLOCK_UNINIT         0x2             /* the block bitmap is not written: computed from the group's own metadata */
#define BG_INODE_ZEROED         0x4             /* the inode table is all zeros (ITABLE_ZEROED) */

/* ---- inode */
#define I_MODE                  0x00
#define I_UID                   0x02
#define I_SIZE_LO               0x04
#define I_ATIME                 0x08
#define I_CTIME                 0x0C
#define I_MTIME                 0x10
#define I_GID                   0x18
#define I_LINKS_COUNT           0x1A
#define I_BLOCKS_LO             0x1C            /* in 512-byte units */
#define I_FLAGS                 0x20
#define I_BLOCK                 0x28            /* 60 bytes: 15 block pointers, or an extent tree's root */
#define I_GENERATION            0x64
#define I_SIZE_HIGH             0x6C
#define I_BLOCKS_HIGH           0x74
#define I_CHECKSUM_LO           0x7C
#define I_EXTRA_ISIZE           0x80
#define I_CHECKSUM_HI           0x82
#define I_CRTIME                0x90

#define I_FLAG_EXTENTS          0x80000
#define S_IFDIR_BITS            0040000
#define S_IFREG_BITS            0100000

/* ---- extent tree */
#define EXT_MAGIC               0xF30A
#define EXT_MAX_LEN             32768           /* blocks of one initialised extent */

/* ---- directory entries */
#define DE_TYPE_DIR             2
#define DE_TAIL_TYPE            0xDE            /* the checksum tail's "file type" */

/* ---- jbd2 (big endian) */
#define JBD2_MAGIC              0xC03B3998u
#define JBD2_SUPERBLOCK_V2      4

#endif
