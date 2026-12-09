# ext2, ext3 and ext4 (all read, ext4 written, with its journal), and a Linux root on a disk

Linux disks and Linux-formatted sticks are ext4. TouhouOS read FAT (its own volume) and NTFS (the Windows partition of the Dell, [NTFS.md](NTFS.md)) and nothing else, so a Linux disk was a closed box, and the Linux root of the
compatibility work ([COMPAT.md](COMPAT.md), "The Linux root") lived in RAM, where Python's library and gcc with its headers (a few hundred MB) do not fit. This page describes the driver that reads **ext2, ext3 and ext4**
volumes, since 2026-11-30 (phase 3a of [UNIFIED_ROOT.md](UNIFIED_ROOT.md)) **writes ext4 volumes that have no journal**, and since 2026-12-01 (phase 3b) **journaled ones through their journal**, when root asks for it:
what exists, how it is built, what was checked against what. Writing is a choice, never a default: see "Writing" below for the rule, the feature sets that are written, the refusals and what a crash costs, and
"The journal, written" for phase 3b.

```
 user space    mount -t ext4 -o ro /dev/vdb1 /linux        mount -t ext4 -o rw /dev/vdc /mnt/w     ls  cat  cp  mv  rm  ln  dd  lsblk (FSTYPE)
 --------------------------------------------------------------------------------------------------------------------------
 VFS           kernel/fs/ext4.c       types "ext2", "ext3", "ext4" (one driver, three names): mount options, one vnode per inode, lookup/readdir/read/readlink,
                                      statfs; on a read-write mount create/mkdir/symlink/link/unlink/rmdir/rename/write/truncate/chmod/chown/utimes/sync, else EROFS
 parser        kernel/fs/ext4_core.c  superblock, group descriptors, inodes, extent trees and block maps, directories, inline data, symbolic links;  ext4_priv.h  ceilings
 writer        kernel/fs/ext4_write.c allocation, inodes, extent trees, linear and hash-tree directories, the namespace operations, the orphan list
 journal       kernel/fs/ext4_journal.c  jbd2 transactions: the running transaction's blocks, commit and checkpoint, the busy list, the replay written to the disk
 block layer   kernel/drivers/blk.c   (a few lines added) partitions, /dev nodes, and the filesystem name of a Linux-typed partition for lsblk
```

The parser (`ext4_core.c`) knows nothing of the kernel: it reads through a callback and allocates through macros, so `tests/host/ext4tool.c` builds **the same source** for the host and runs it under AddressSanitizer and
UBSan. The three types register themselves at boot (`INITCALL` in `ext4.c`); the mount policy (`mountpolicy.c`) never mounts one.

## Sources, and what was checked against what

The format is taken from the public description of the on-disk layout (the kernel.org "ext4 Disk Layout" document, its jbd2 part for the journal, and the manual pages `ext4(5)`, `mke2fs(8)`, `debugfs(8)` and `e2fsck(8)` of e2fsprogs); the directory hashes from the
descriptions of their algorithms (MD4: RFC 1320; TEA: Wheeler and Needham), checked against `debugfs dx_hash`; the attribute calls from `getxattr(2)`, `listxattr(2)` and `xattr(7)`; the ACLs from POSIX.1e draft 17 and `acl(5)`. No source of Linux, e2fsprogs, FreeBSD or any other project was read.
The *programs* `mke2fs`, `dumpe2fs`, `debugfs` and `e2fsck` of e2fsprogs 1.47 (installed in WSL's Ubuntu) are the oracle: `tests/host/ext4img.py` makes the volumes with `mke2fs -d`, `debugfs` is asked what it sees
(`stat`, `ex`, `ls`) and compared with the parser's answers, `e2fsck -fn` must call every generated volume clean, and the manifest that decides whether the driver is right is computed from the **source tree on the host**
(the files that were handed to `mke2fs -d`), not from the generator's own bookkeeping. What this cannot show, because the generator and the driver are both written to the same reading of the document, is listed at the end.

## Using it

```
mkdir -p /mnt/linux
mount -t ext4 -o ro /dev/sdb1 /mnt/linux           # root only; ext2 and ext3 are names of the same driver; the whole disk (no partition table) works too
ls -l /mnt/linux ; umount /mnt/linux
```

| Option | Meaning |
|--------|---------|
| `ro` | read only (the default: a mount without `rw` never writes, and has no way to) |
| `rw` | read-write, **only** for a volume the writer takes (see "Writing"); anything else is refused with `EROFS` and a log line that says why (`ext4: refusing a read-write mount of vdc: its journal uses asynchronous commits ...`) |
| `nosuid` | really honoured here: the set-user-id and set-group-id bits of every file read as 0 (a stick from somewhere else need not be trusted with them) |
| `noload`, `norecovery` | the journal of a volume that needs recovery is not replayed: the disk is shown as it is (read only: a read-write mount of a volume that needs recovery replays it on the disk, and is refused with these) |
| `defaults noatime relatime nodev noexec exec suid dev auto noauto user async quiet utf8 errors=* data=* barrier nobarrier discard nodiscard user_xattr nouser_xattr acl noacl commit=* nodelalloc delalloc lazytime i_version init_itable=*` ... | accepted and ignored (the words real Linux systems put in `fstab`) |

The mount applet's `-t` defaults to `fat32` for `/dev/...` sources, so `-t ext4` (or `ext2`, `ext3`) is needed. Owners and permissions are the **real ones** of each inode: the VFS checks uid, gid and mode as for any filesystem
(this is not a filesystem without owners, so `FS_FIXED_OWNER` is not set). A volume is **never** mounted by the mount policy; only root's `mount` does it.

## What is supported, and what is not

* **Supported:**
  * superblock revisions 0 and 1; block sizes 1 KiB to 64 KiB; inodes of 128 bytes and larger (`extra_isize`); block groups with 32-byte and (`64bit`) 64-byte descriptors, `flex_bg`, `meta_bg` (with `sparse_super` and `sparse_super2`),
    `bigalloc` (the free counts are in clusters, file data is mapped in blocks as always);
  * **ext2/ext3 block maps** (12 direct blocks, then single, double and triple indirect), and **ext4 extents** (trees up to depth 5; unwritten extents and holes read as zeros);
  * **inline data** (`inline_data`: small files, small directories and long symbolic links, whose bytes live in the inode: the 60 bytes of `i_block` and the `system.data` attribute of the inode body);
  * directories in the linear format with or without `filetype`; **hashed directories** (`dir_index`): a lookup goes through the volume's own hash tree (the root, one or two interior levels, a leaf, and the next leaves while a hash continues there;
    all six hash functions: legacy, half MD4, TEA and their unsigned forms, with the superblock's seed), so it reads a few blocks instead of the whole directory; a listing still reads the blocks in order (every leaf is an ordinary directory block and an index
    block looks like one empty entry); a damaged tree is given up with one log line and the directory is searched block by block; names up to 255 bytes; `large_dir` (three levels);
  * a volume that **needs recovery**: the committed transactions of its journal are **replayed in memory** by a read-only mount (see "The journal, replayed in memory"), the disk untouched; `-o noload` shows the disk as it is;
    a read-write mount writes the replay to the disk (phase 3b, "The journal, written");
  * **extended attributes** (in the inode and in an attribute block, shared or not; values in their own inode with `ea_inode`) and **POSIX ACLs**, for the Linux personality's `getxattr`, `lgetxattr`, `fgetxattr`, `listxattr`, `llistxattr`, `flistxattr`
    (see "Extended attributes and ACLs"; the ACLs are shown, not enforced);
  * symbolic links (fast, in the inode; slow, in a block or by extents; inline), device, fifo and socket inodes (listed with the right mode and `st_rdev`, content operations answer `ENXIO`), hard links (one vnode per inode),
    `large_file` and `huge_file` (files over 2 GiB and 4 GiB, sparse, 48-bit block counts), times with the extra epoch and nanosecond bits (`extra_isize`), 32-bit user and group ids (the high halves), `dir_nlink`, `statfs`;
  * a journal this driver cannot replay (fast commits, unknown journal features, a damaged journal superblock) leaves the volume as it is on disk, with a log line that says why and what that can mean.
* **Accepted and ignored** (safe for a reader): quotas, project ids, the checksums of volumes without `metadata_csum` (`gdt_csum`; since 2026-12-08 `metadata_csum` is **verified**: "Hostile volumes"; before that nothing was but the journal's own checksums, and nothing a checksum would have protected is trusted: see the safety rules),
  `mmp`, `ea_inode`, `csum_seed`, `casefold` (names are looked up byte for byte), `verity`, `sparse_super`, `resize_inode` (the reserved descriptor blocks), `uninit_bg`/`gdt_csum` and the `INODE_UNINIT`/`BLOCK_UNINIT` group flags
  (a reader never looks at the bitmaps), every other *compat* and *ro_compat* bit, including ones that do not exist yet: the mount is read only, so a feature that only matters to a writer cannot hurt.
* **Refused with an error, never a crash:** an *incompat* feature this driver does not know (`compression`, `dirdata`, an external journal device `journal_dev`, bits that did not exist when this was written: the mount fails with `EINVAL` and the log names them);
  a volume whose geometry does not add up (see below); an **encrypted** inode (`encrypt`: the file, directory or link answers `ENOKEY` for its content; it can be `stat`ed and named by its (encrypted) entry, nothing more);
  a name that contains `/` or a NUL (not listed; the first is logged); an inode of a reserved number (3 to 10 and 1: the journal, the resize inode, ...) reached through a directory entry (`EIO`, as for any corrupt volume).
* **Not done, and out of scope:** writing a volume with a journal (phase 3b; the journal replay is in memory only) or with the features "Writing" lists as refused, enforcing ACLs in permission checks (see "Extended attributes and ACLs"), changing attributes (`setxattr`
  and `removexattr` answer "not supported"), fast-commit replay, the hash of `casefold` directories (they are searched block by block), quotas, encryption, compression, external journals, `sb=` (a backup superblock), mounting at boot, `fsck`.

## The on-disk structures as implemented

Little endian everywhere. Offsets are bytes. The parser reads every field through byte-granular loads (`e4_le16/32/64`), never through a cast, so alignment and byte order of the host do not matter.

| Structure | What the parser reads |
|-----------|-----------------------|
| superblock | at byte 1024 of the volume, 1024 bytes: inodes count 0x00, blocks count (low) 0x04, reserved blocks 0x08, free blocks 0x0C, free inodes 0x10, first data block 0x14, `log_block_size` 0x18 (block = 1024 << n, n <= 6), `log_cluster_size` 0x1C, blocks per group 0x20, clusters per group 0x24, inodes per group 0x28, state 0x3A (bit 0 clean, bit 1 errors), **magic 0xEF53 at 0x38**, revision 0x4C, `first_ino` 0x54, `inode_size` 0x58, feature words compat 0x5C / incompat 0x60 / ro_compat 0x64, uuid 0x68, volume name 0x78, `reserved_gdt_blocks` 0xCE, `last_orphan` 0xE8, `desc_size` 0xFE, `first_meta_bg` 0x104, blocks count (high) 0x150, reserved (high) 0x154, free (high) 0x158, `min_extra_isize` 0x15C, `overhead_clusters` 0x248, `backup_bgs` 0x24C. Revision 0 means 128-byte inodes, first inode 11 and no feature words |
| feature words | compat: has_journal 0x4, resize_inode 0x10, dir_index 0x20, sparse_super2 0x200 (the others are ignored). incompat: compression 0x1 (refused), filetype 0x2, needs_recovery 0x4, journal_dev 0x8 (refused), meta_bg 0x10, extent 0x40, 64bit 0x80, mmp 0x100, flex_bg 0x200, ea_inode 0x400, dirdata 0x1000 (refused), csum_seed 0x2000, large_dir 0x4000, inline_data 0x8000, encrypt 0x10000, casefold 0x20000; any other bit is refused. ro_compat: sparse_super 0x1, large_file 0x2, huge_file 0x8, dir_nlink 0x20, extra_isize 0x40, bigalloc 0x200 (the others are ignored) |
| group descriptor | 32 bytes, or `desc_size` (64) with `64bit`: block bitmap 0x00 (ignored), inode bitmap 0x04 (ignored), **inode table 0x08**, free blocks 0x0C (u16), free inodes 0x0E (u16), flags 0x12 (ignored), and with 64 bytes the high halves: inode table 0x28, free blocks 0x2C, free inodes 0x2E. Where they are: the block after the superblock (`first_data_block + 1`), `dpb = block size / desc size` per block; with `meta_bg` the groups from `first_meta_bg * dpb` on have their descriptors in the first block of the first group of their meta group, after the superblock backup if that group has one |
| inode | `inode_size` bytes at `inode_table(group) * block + (ino-1) % ipg * inode_size`: mode 0x00 (u16), uid 0x02 and 0x78 (high), size 0x04 and 0x6C (high, regular files and, with `large_dir`, directories), atime 0x08, ctime 0x0C, mtime 0x10, gid 0x18 and 0x7A, links 0x1A, blocks 0x1C and 0x74 (high), flags 0x20, **`i_block` 0x28 (60 bytes)**, generation 0x64, `extra_isize` 0x80, ctime/mtime/atime *extra* 0x84/0x88/0x8C (low two bits: epoch, the rest: nanoseconds), crtime 0x90 and 0x94. Flags: encrypt 0x800, huge_file 0x40000, extents 0x80000, inline_data 0x10000000 |
| extent tree | `i_block` (or a block of the volume) holds a header: magic **0xF30A** (u16), entries (u16), max (u16), depth (u16), then 12-byte entries. Depth 0: leaf, first logical block (u32), length (u16: up to 32768 initialised, above that unwritten with length minus 32768), start (u16 high, u32 low). Depth > 0: index, first logical block (u32), child (u32 low, u16 high). A node must say `depth` one less than its parent, at most 5 |
| block map | `i_block[0..11]` direct, `[12]` single, `[13]` double, `[14]` triple indirect; an indirect block is `block size / 4` little-endian block numbers; 0 is a hole |
| directory entry | inode (u32), `rec_len` (u16, a multiple of 4, at least 8 + name length rounded up to 4, ends inside the block; for 64 KiB blocks 0 and 65535 mean the whole block and the other values keep their top two bits in bits 16 and 17), name length (u8), type (u8, with `filetype`: 1 file, 2 directory, 3 character, 4 block, 5 fifo, 6 socket, 7 link), name. Inode 0 is an unused slot (the 12-byte checksum tail and the index nodes of hashed directories look like that) |
| inline data | the file's bytes are `i_block` (60), then the value of the attribute `system.data` of the inode body. The body (inode offset `128 + extra_isize`, to the end of the inode) starts with the magic 0xEA020000 (u32), then entries of 16 bytes plus the name rounded up to 4: name length (u8), name index (u8, 7 = `system`), value offset (u16, from the first entry), value inode (u32, 0), value size (u32), hash (u32), name ("data"); a u32 zero ends the list. A directory's first 4 bytes are the parent inode number, then comes a list of directory entries in the next 56 bytes of `i_block` and another one in the attribute; `.` and `..` are not stored |
| special files | a device node keeps its number in `i_block[0]` (old encoding, 8 and 8 bits) or, when that is 0, in `i_block[1]` (new encoding, 12 and 20 bits); `st_rdev` is made the way the C library's `makedev()` does |
| fast symbolic link | size under 60 and no blocks of its own: the target is the first `size` bytes of `i_block` |

## Hash-tree directories (second round, 2026-11-29)

A directory with the index flag (inode flag 0x1000, on a volume with `dir_index`) keeps a hash tree in its own blocks. Block 0 is the root: the entries `.` and `..` (whose record covers the rest of the block), then `dx_root_info` at 0x18: a zero word, `hash_version` (u8),
`info_length` (u8, 8), `indirect_levels` (u8: 0 or 1, and 2 with `large_dir`), a flag byte; at 0x20 `limit` (u16), `count` (u16) and the block of the smallest hashes (u32), then `count - 1` pairs of hash (u32) and logical block (u32), sorted. An interior node is a block whose
first entry is empty and covers it, followed by the same `limit`/`count`/pairs at offset 8. `limit` is what fits in the block, one pair less where `metadata_csum` keeps its 8-byte tail.

* **The hash.** `hash_version` 0 is the legacy hash (two running words, each byte multiplied in), 1 half MD4 (RFC 1320's compression function cut to 8 steps per round), 2 TEA (Wheeler and Needham's cipher, 16 rounds); the name is fed in pieces of 32 or 16 bytes, four bytes to a word,
  a short piece filled with a pattern of the remaining length; the state starts from the superblock's seed `s_hash_seed` (0xEC; MD4's initial words if it is zero). When the superblock's flags (0x160) say `unsigned` (a volume made where `char` is unsigned), 3 is added: the same
  three functions reading the name's bytes as unsigned numbers. The low bit of a hash is cleared: in the index it marks a hash that continues in the next leaf. The hash functions were written from the algorithms' descriptions and **checked against `debugfs dx_hash`** for
  every version, three seeds (one of them zero) and 170 names with every length class and bytes above 0x7f, hash and minor hash: no difference.
* **A lookup** reads the root, binary-searches the last pair whose hash is at most the name's, goes down `indirect_levels` interior nodes the same way, and scans the leaf. If the name is not there and the next pair in hash order has this hash with the continuation bit, the next
  leaf is scanned too (up to 64 of them; a longer run is treated as damage). A leaf is an ordinary directory block, checked as every other one.
* **Damage** (a root whose `.` or `..` is wrong, an info length other than 8, a depth beyond the format's, a limit that does not fit the block, a count of 0 or above the limit, pairs out of order, a child outside the directory, an unknown hash version) gives up the tree of that
  directory for as long as its vnode lives, with one log line (`directory inode N: its hash tree is damaged or of a kind this driver does not read; its lookups read its blocks one by one instead`), and the lookup is done by reading the blocks (and, for a directory of 128 KiB or
  more, through the name index of the first round). A tree that passes these checks but sends a name to the wrong leaf answers "not found", as Linux would.
* **Not used for:** `casefold` directories (the tree hashes the folded name: they are searched block by block), inline directories (they have no tree), listings (`readdir` walks the blocks in order, as before).
* **Which test volumes have trees.** `mke2fs -d` builds every directory linear (no index flag, whatever its size): the 20 000- and 6000-entry directories of the first round, which this page called hashed, are not, and before this round no generated volume had a tree (the
  WSL root of 2026-11-17 had many, which the parser then ignored). The trees of the tests are built by `e2fsck -fyD` after `mke2fs` (the `hash_*` profiles, and the 100 000-entry measurement's copy).

## The journal, replayed in memory (second round)

A volume whose last user did not unmount it (`needs_recovery`) has committed transactions in its journal that may not have reached their places. A read-only mount **replays them in memory** (a read-write one, since phase 3b,
writes the same copies to their places: "The journal, written"): a table of volume block -> the journal block that holds its newest committed copy is built
at the mount, and every read of such a block (metadata through the cache, file data through the direct path) is served from the journal. **The disk is never written**: the volume still needs its recovery afterwards, which the next Linux or `e2fsck` does, and the log says so:

```
ext4: vdb needs journal recovery (the machine that used it last did not shut it down cleanly): 3 committed transactions of its journal are replayed in memory (1 blocks read from the journal instead
of their places; 1 copies revoked, 0 failed their checksums); the disk is not written, so it still needs its recovery where it can be written
```

The format (the jbd2 part of the ext4 disk layout document; every field big-endian): the journal is the file of inode `s_journal_inum` (0xE0); its block 0 is the journal superblock (magic 0xC03B3998, type 3 or 4, block size, `s_maxlen`, `s_first`, `s_sequence`, `s_start` (0: empty),
version 2's features: revoke, 64bit, async_commit, csum_v2, csum_v3, fast_commit, and the uuid at 0x30 that seeds the checksums). The log is circular over `[s_first, s_maxlen)`; each block starts with the magic, a type and its transaction's sequence number: descriptor (1: tags naming the
volume blocks whose copies follow), commit (2), revoke (5). A tag is 8 bytes (12 with 64bit, 2 more with csum_v2) or, with csum_v3, 16; the escape flag (1) means the copy's first four bytes were the magic and are stored as zeros; without same_uuid (2) a uuid of 16 bytes follows the tag;
last_tag (8) ends the descriptor.

* **Three walks of the log** from `s_start`: the first finds its end (the last transaction whose commit block was read; the log ends at a block without the magic or with another sequence number, or whose checksum is wrong); the second collects the revoke records of the complete
  transactions (a revoke in transaction T cancels the copies of that block from transactions up to T); the third takes the copies, the last one of a block winning.
* **Checksums** (csum_v2, csum_v3: crc32c seeded with the crc32c of the journal's uuid): a descriptor or revoke block's tail and a commit block's checksum must be right, or the log ends there; a copy whose tag checksum is wrong is left out (counted in the log line). Version 1's
  crc32 over a whole transaction (`journal_checksum` of old kernels, compat feature 1) is not verified.
* **Not replayed** (the volume is shown as on disk, the log line says why): fast commits (`fast_commit`), unknown journal features, a journal superblock that does not fit its file, a log of more than 262 144 blocks (the table's ceiling, 4 MiB), `-o noload` and `-o norecovery`.
  An external journal (`journal_dev`) is refused as before.
* **The superblock itself** is read from the disk, not from the journal (a read-write mount takes the journal's copy with the replay on the disk, after checking it: "Hostile volumes", F5): its free counts (what `df` shows) can lag behind the replayed group descriptors' sums only in the way they always do; an online resize that the journal holds is not seen.
* **Checked against e2fsck.** A copy of a volume gets four transactions from `debugfs`'s jbd2 writer (e2fsprogs' own code): a committed one whose new block starts with the magic (stored escaped), a committed one, a committed revoke of that one's block, and one that is never committed.
  A second copy is recovered by `e2fsck -fy` (which writes the transactions to their places). The parser's walk of the first copy, replayed in memory, must equal its walk of the second, block for block of every file; with `--noreplay` it equals the volume before the journal was written.
  Six journals: ext3 without `64bit` (tags of 8, 10 and 16 bytes: no checksums, v2, v3) and ext4 with `64bit` (12, 14 and 16 bytes). Not checked: a journal that a real Linux kernel left behind (the WSL root of 2026-11-17 was mounted at the time and its log was not compared), wrapped logs,
  async commits, more than one descriptor per transaction.

## Extended attributes and ACLs (second round)

Where they are (the ext4 disk layout document, "Extended Attributes"): after the inode's extra fields (offset 128 + `extra_isize`, starting with the magic 0xEA020000) and in the block `i_file_acl` names (header: magic, reference count, `h_blocks` = 1, hash, checksum; several inodes can
share one block, which changes nothing for a reader). Entries: name length (u8), name index (u8), value offset (u16: from the first entry in the inode, from the block's start in a block), value inode (u32, `ea_inode`: the value is that inode's content), value size (u32), hash (u32), name;
padded to 4 bytes; a zero word ends the list. Every offset and length is checked against its area; the hashes and checksums are not verified.

The name indexes are prefixes: 1 `user.`, 2 `system.posix_acl_access`, 3 `system.posix_acl_default` (with an empty name), 4 `trusted.`, 6 `security.`, 7 `system.` (`system.data` holds inline data), 8 `system.richacl`. The Linux personality's six calls follow xattr(7):

| Call | Answer |
|------|--------|
| `getxattr`, `lgetxattr`, `fgetxattr` | the value (size 0: its length; a buffer too small: `ERANGE`); `user.*` only on regular files and directories (else `ENODATA`) and only with read permission (`EACCES`); `trusted.*` is root's (others: `ENODATA`); `security.*` and the ACLs are anyone's; another `system.*` name or an unknown prefix: `EOPNOTSUPP`; a prefix with nothing after it: `EINVAL`; a name of 256 bytes or more, or empty: `ERANGE` |
| `listxattr`, `llistxattr`, `flistxattr` | the names the caller may see (no `trusted.*` for others than root; never `system.data`), NUL-terminated, in the order of the volume; size 0: the length; too small: `ERANGE` |
| other file systems | what WSL's Linux answered on tmpfs, procfs, sysfs and a pipe (2026-11-30): the namespaces' rules first (`user.*` only on regular files and directories, else `ENODATA`, and with read permission; `trusted.*` root's, else `ENODATA`), an unknown namespace `EOPNOTSUPP`; then tmpfs, devfs and NTFS, which keep attributes, `ENODATA` (a prefix alone `EINVAL`; the ACLs `ENODATA` on tmpfs and devfs), FAT, procfs, pipes and sockets, which keep none, `EOPNOTSUPP`; a listing is empty (0) everywhere |
| `setxattr`, `removexattr` and their forms | `ENOTSUP`, as before (nothing here keeps attributes it could change) |

**POSIX ACLs** (POSIX.1e draft 17). ext4 stores them compactly: a version word 1, then entries of tag (u16) and permissions (u16), with a user or group id (u32) only for `ACL_USER` (2) and `ACL_GROUP` (8); the others (`ACL_USER_OBJ` 1, `ACL_GROUP_OBJ` 4, `ACL_MASK` 0x10, `ACL_OTHER` 0x20) have none.
`getxattr` hands out the attribute format every Linux program reads (`getfacl`, libacl, coreutils' `ls -l`, which prints `+` after the mode of a file with one): version 2, then 8 bytes per entry (tag, permissions, id or 0xFFFFFFFF). The values were checked against what Linux's own
`getxattr` gave for the source tree that `mke2fs -d` copied (the attribute and the ACLs were set there with `setxattr`), byte for byte.

**The ACL decision: shown, not enforced.** The permission checks are the VFS's (`vfs_access` in kernel/fs/vfs.c, not this driver's), and they look at the owner, the group and the mode bits; there is no operation through which a file system could answer for itself. On a volume with
ACLs that means: the owner and "other" get exactly what the ACL gives (`ACL_USER_OBJ` and `ACL_OTHER` are the mode's owner and other bits); a member of the owning group gets the group bits, which ext4 keeps equal to the ACL's mask, where the ACL gives `ACL_GROUP_OBJ` and the mask
together (possibly less); a user named in the ACL, or in a named group, gets the "other" bits (or the group bits when also in the owning group) where the ACL gives that entry and the mask (more, or less). So a local user can be refused what Linux would allow (the usual case: an ACL that
grants), and in two cases be allowed what Linux would refuse: a named-user or named-group entry that denies, and an owning-group entry narrower than the mask. The volume is read only, so "allowed" means reading. Enforcing them needs an optional permission operation in `VNodeOps`
(a few lines in vfs.c, which the lead owns) and POSIX.1e's check (owner; named user; owning and named groups, any of them matching; other; all but owner and other masked) on the decoded entries; both are described in the agent's report, neither is done.

## Writing (phase 3a of UNIFIED_ROOT.md, 2026-11-30)

The unified root will live on ext4 ([UNIFIED_ROOT.md](UNIFIED_ROOT.md), phase 3). This round writes volumes **without a journal**: `kernel/fs/ext4_write.c`, built for the host by `tests/host/ext4tool.c` like the reader.
Sources: the ext4 disk layout document (superblock, group descriptors, bitmaps, inodes, extent trees, linear and hash-tree directories, the checksums of `metadata_csum` and `gdt_csum`) and the manual pages of e2fsprogs; no code of
Linux or e2fsprogs was read. `e2fsck -fn` and `debugfs` are the oracle of every test.

### The rule: writing is a choice

A volume is written only when **all** of these hold, else `mount -o rw` fails with `EROFS` and one log line with the reason, and `-o ro` mounts it as before:

* root says `mount -t ext4 -o rw` (the mount system call is root's; nothing mounts an ext volume by itself);
* the block device can be written under the block layer's rules: `blk.ro` (the internal SATA and NVMe disks) without a `blk.rw=` that names the partition, or a write-protected medium, refuse it (`the device is read-only (blk.ro is set and blk.rw= does not name it)`); this driver never loosens what the kernel allows;
* every feature of the volume is one the writer writes correctly (below), its journal (if it has one) is of the kind "The journal, written" describes, it uses extents (an ext2/ext3 volume of block maps is refused), and it is clean:
  not marked with errors, unmounted cleanly last time or (with a journal) left with a journal to replay; without a journal, no orphan list (`run e2fsck on it first`).

| Feature sets written | |
|---|---|
| compat | `has_journal` (an internal journal, version 2: see "The journal, written"), `ext_attr` (attributes are kept as they are: those in the inode's body survive every rewrite of the inode, an attribute block loses one reference when its inode is freed; new attributes are not written), `resize_inode` (its reserved descriptor blocks are never touched), `dir_index`, `sparse_super2`, `dir_prealloc`, `imagic_inodes`, `stable_inodes` |
| incompat | `filetype`, `extent` (required), `64bit`, `flex_bg`, `meta_bg`, `metadata_csum_seed`, `large_dir` (a third index level), `needs_recovery` (with a journal: replayed on the disk by the read-write mount, set while it lasts) |
| ro_compat | `sparse_super`, `large_file`, `huge_file`, `uninit_bg` (the crc16 `gdt_csum`), `dir_nlink`, `extra_isize`, `metadata_csum` |

That is what `mkfs.ext4` makes with the defaults of e2fsprogs 1.47 (`has_journal ext_attr resize_inode dir_index filetype extent 64bit flex_bg sparse_super large_file huge_file dir_nlink extra_isize metadata_csum`), with or without the journal (`-O ^has_journal`), and its variants with
`^metadata_csum`, `uninit_bg`, `^64bit`, `^flex_bg`, `meta_bg`, 128-byte inodes, 1 KiB, 2 KiB, 4 KiB and 64 KiB blocks, all tested. **Refused** (read only, with the reason): `inline_data`, `encrypt`, `casefold` (phase 3c), `bigalloc`,
`quota`, `project`, `mmp`, `ea_inode`, `orphan_file`, `fast_commit`, `verity`, `compression`, `dirdata`, `lazy_bg`, snapshots, `replica`, the `read-only` flag, every bit this driver does not know, and the journals "The journal, written" lists.
Inside a writable volume a few inodes are refused one by one: an ext2/ext3 block map (from a volume converted to extents) can be read, renamed, linked and removed, and is written only once it is truncated to nothing (it becomes an extent file);
a write into an unwritten (preallocated) extent answers `EOPNOTSUPP`; a directory whose hash tree is damaged, an encrypted or casefold inode, and inline data are not changed (`EIO`).

### What is written, and how

* **The superblock.** At the read-write mount the mount count and the mount time. At the **first change after a sync** the state "not clean" (bit 0 of `s_state` cleared, written and flushed before any changed block can reach the
  disk: a crash is then seen by the next mount, which refuses `rw`, and by `e2fsck`); at every sync (`sync(2)`, `fsync`, the shutdown's sync, the unmount) everything is written back, the device's cache flushed, and then the state
  "clean" again with the free block and inode counts (kept exact by every allocation, starting from the sums of the group descriptors) and the write time; not after a failed write (the log says so, the volume keeps asking for
  e2fsck, and every further change answers the error). The shutdown syncs without unmounting, so a volume left mounted read-write is clean after it, as FAT's volume is ([STORAGE.md](STORAGE.md)). The superblock's checksum with
  `metadata_csum`. The backup superblocks are not touched (Linux does not either, outside resizing).
* **Checksums**, each brought up to date when its structure changes: the superblock (crc32c of its first 1020 bytes), group descriptors (crc32c of the group number and the descriptor, its low 16 bits; or the crc16 of `gdt_csum` over
  the uuid, the group number and the descriptor), block and inode bitmaps (crc32c of the bitmap's bytes, stored in the descriptor), inodes (crc32c of the inode number, its generation and the whole inode), extent blocks (after the
  `eh_max` entries), directory leaf blocks (the 12-byte tail entry), hash-tree nodes (after `limit` slots: the header and the slots in use and the tail with its checksum zeroed) and an attribute block whose reference count changes.
  All seeded with the crc32c of the uuid (or `s_checksum_seed`). The one checksum that took a correction was the hash-tree node's, which covers its 8-byte tail with the checksum field as zeros (`e2fsck` said "root node fails checksum").
* **Allocation.** Block bitmaps and inode bitmaps with their counts and checksums; a bitmap that was never initialised (`BLOCK_UNINIT`, `INODE_UNINIT`) is made at its first use: the inode bitmap empty, the block bitmap with the
  group's superblock copy, descriptor blocks (old-style table and reserved growth, or the `meta_bg` block), and every group's bitmaps and inode table that lie in it (`flex_bg` puts them together); it must agree with the
  descriptor's free count, or nothing is allocated in that group (logged once). The padding bits past a group's end are set. `bg_itable_unused` grows as inodes are taken, the lowest free inode of a group first, so that no slot of an
  uninitialised part of an inode table is exposed without being written. Placement: a file's blocks start in its inode's group and continue after its last allocation (a 100 MB file is one run of extents); a new directory goes to a
  group with more free inodes and blocks than the average (round robin), anything else to its parent's group. Freed blocks leave the metadata cache, so that an old copy can never be written over what the block becomes next.
* **Inodes.** A new inode is written whole (zeros, then mode, owner, the four times with nanoseconds and epoch bits, `i_extra_isize` from `s_want_extra_isize`, a generation, the extent root, its checksum). A rewrite changes only
  the fields the driver keeps (mode, owner, size, links, blocks, flags, `i_block`, times): extended attributes in the inode body, `i_file_acl`, the project id survive. A freed inode gets links 0 and a deletion time (what `e2fsck`
  expects of a free inode). Link counts stop where the format says: a file's 65 000th name is its last (the next `link` answers `EMLINK`), a directory takes 64 998 subdirectories (65 000 links), and with
  `dir_nlink` more: its count then says 1 ("not known") for good.
* **Extent trees.** Writing into a hole allocates the run and records it, merging with the extent before when the blocks continue it (up to 32 768 blocks per extent). A full leaf splits; at the right edge of the tree only its last
  entry moves (sequential writes leave full nodes behind); a full root moves its entries into a new block and the tree gets a level deeper (up to the format's 5). A split inside the tree and every truncation **pack the tree again**
  (every node full but the last of its level, no more levels than the entries need: `e2fsck` offers to "narrow" or "shorten" any other tree). Truncation frees the blocks past the end, the nodes that emptied, zeroes the rest of
  the last block (a file that grows again reads zeros there), and keeps holes holes.
* **Directories.** Linear blocks: an entry goes into the slack after a live entry or into an unused one; removal merges the record into the one before it (or marks the first entry of a block unused); the checksum tail is kept.
  A linear directory that needs a second block becomes a **hash tree** (as Linux does it): its entries move to a new leaf, block 0 becomes the root with the superblock's default hash. A full leaf is split by hash at half its bytes
  (with the continuation bit when one hash spans the cut), a full index node splits, a full root gets one level more (one interior level, two with `large_dir`). Leaves are never merged when they empty (Linux does not either).
  `mkdir` writes "." and ".." and the links; `rmdir` only of an empty directory; `rename` in one directory, across directories (the moved directory's ".." and both parents' links), over an existing file or empty directory
  (the replaced inode loses its link and is freed when nobody holds it), never a directory below itself (`EINVAL`) or over a directory above the source (`ENOTEMPTY`), the same answers Linux gives (the randomized tests check every
  one against Linux). Symbolic links under 60 bytes in the inode, longer ones (up to the block size) in a block by an extent.
* **Data** goes from `write()` to the device at once, into blocks allocated before their extent is recorded (a failure in between leaves no extent pointing at unwritten blocks); a partial block is read, changed and written. The page
  cache ([PAGECACHE.md](PAGECACHE.md)) holds no dirty pages of an ext4 file: the VFS copies what `write()` wrote into the pages that mappings share and trims them at a truncation, as for FAT. Metadata goes through the 1 MiB block
  cache: changed blocks are marked dirty and written back when their slot is needed for another block, at `sync(2)`, at `fsync` (the `sync` vnode operation: the whole volume), at the shutdown's sync, at the unmount, and by the
  **flusher** (one kernel task, `ext4-flush`, as FAT has one): once a second it syncs a read-write volume whose changes are 5 s old (Linux's ext4 commits every 5 s) or that nobody has used for a second.
* **The VFS's own changes.** The VFS stamps the creator's ids on a new vnode after `create`, `mkdir` and `symlink` return, and sets the vnode's mode, owner and times itself in chmod, chown, utimes and link; the glue takes those of
  every live vnode into its inode at the start of every call into the parser (before an operation may touch that inode: `touch f; mv f g` by a user once left root as the owner), at the vnode's release and at the unmount, and gives
  the vnodes of every inode the parser touched its fields back (link counts after a rename that replaced a file, sizes).
  `utimes` brings seconds only (the VFS has no nanoseconds to give); the driver's own times (write, create, rename) have nanoseconds from the kernel's clock.
* **One inode, one copy.** The parser keeps one `Ext4File` per open inode (with references): a rename that drops the last link of a file somebody has open changes the very object that file's vnode holds, and that inode is freed
  at its last close (its blocks, its attribute block's reference, its bitmap bit). A vnode released while the mount lock is held waits on a list that the next locked call (or the unmount) finishes.

### What a crash costs without a journal (with one: "The journal, written")

From a change to the next sync the volume says it is in use: after a crash (or a pulled disk) in that time `mount -o rw` refuses it (`it was not unmounted cleanly ...: run e2fsck on it first`), `-o ro` still reads it, and `e2fsck -fy`
repairs it. A volume that was left alone for a second has been synced by the flusher and is clean. What can be lost: the last few seconds (at most 5 while something keeps writing) of metadata changes (new names, sizes, allocations: a
file can come back shorter or missing, its blocks counted free again) and the data of blocks whose extent was not yet on the disk. The
block cache writes dirty metadata back in no particular order between syncs, so a crash can leave a bitmap that disagrees with an inode; `e2fsck` fixes exactly that kind of thing. A file that is open and has no name left is not on an
orphan list (`s_last_orphan` is never written): on the disk it is a free inode that still holds its blocks, so while one exists a sync writes everything but leaves the volume "in use" (after a crash `e2fsck` frees it); the sync after
its last close makes the volume clean. The promise "clean means consistent" is tested by cutting the device's write stream at random writes (`test_a_crash_at_any_write`): every cut that left the state "clean" passes
`e2fsck -fn` as it is, every other cut is repaired by `e2fsck -fy`. Phase 3b (the journal) is what makes a crash cost nothing.

### Tests of the writer

Host (`python tools/hosttest.py discover -s tests/host -p "test_ext4.py" -k Write`, 20 tests, about two minutes; `tests/host/ext4ops.py` is the machinery and also a command line for longer runs):

| Test | What it shows |
|------|---------------|
| `test_randomized_4k_default_features`, `_1k_blocks`, `_gdt_csum_without_metadata_csum`, `_32_byte_descriptors_no_flex_bg`, `_128_byte_inodes`, `_meta_bg`, `_64k_blocks` | **randomized operation sequences** (create, mkdir, symlink, link, unlink, rmdir, rename over anything, writes of 1 byte to 1 MiB at any offset with holes, truncate up and down, chmod, chown, utime, an open file losing its last name and written to before its close, sync, a remount) in small directories and a big one, names of 1 to 255 bytes with UTF-8; each operation is applied first to a directory of the Linux file system, and the writer (through `ext4tool --rw ops`) **must give the same answer** (the count or the errno); after every round of 500, `e2fsck -fn` must say nothing at all and `debugfs` (`rdump` of the whole tree, `ls -l` and `stat` of every inode) must read the model back: names, kinds, contents, link targets, modes, owners, sizes, link counts, which names share an inode. 2500, 1500, 1000, 1000, 1000, 1000 and 800 operations |
| `test_a_directory_becomes_a_two_level_hash_tree` | 6000 names in one directory on 1 KiB blocks: linear, a tree, an index of two levels (`dxinfo` says levels=1); a third removed, renames out and in, grown again; every name found through the tree (no fallback); e2fsck and debugfs after each round |
| `test_large_dir_a_third_index_level` | `large_dir`: 40 000 names of 240 to 248 bytes on 1 KiB blocks, an index of three levels (levels=2), 70 000 operations in three rounds, about a minute |
| `test_extent_trees_grow_split_and_shrink` | a file of 3000 extents on 1 KiB blocks (depth 2), 750 more written into its holes (splits inside full leaves, the tree packed again), cut back to nothing in six steps; e2fsck has nothing to say (not even "could be narrower") |
| `test_refusals_with_their_reasons` | a journal, `inline_data`, an ext2 volume, and `bigalloc`, `mmp`, `quota`, `encrypt`, `casefold`, `project`, `ea_inode` each alone on a volume without a journal; a volume not unmounted cleanly, one marked with errors: refused, each with its reason; the writer does not start |
| `test_a_read_only_open_never_writes` | a walk of a writable volume without `--rw` and with it (the writer not started): 0 device writes, the image unchanged |
| `test_times_owners_and_an_open_file_without_a_name` | times with nanoseconds as debugfs shows them (`0x499602d2:000001bc`), owners above 16 bits, the creation time; a file written, opened, unlinked, written again and closed: the free counts come back exactly |
| `test_a_full_volume` | a short write, then `ENOSPC`; the last inode, then `ENOSPC`; e2fsck clean; every block and inode back after the removals |
| `test_one_write_of_150_mib` | one write call of 150 MiB (more than one extent can hold): several extents, e2fsck clean, debugfs reads the bytes back |
| `test_link_counts_at_their_limit` | 64 998 subdirectories: 65 000 links; one more: 1 (`dir_nlink`); e2fsck clean with both; a file's 65 000th link, then `EMLINK`, and the same for a directory without `dir_nlink` (counts set just below the limit by `debugfs`). It failed before the fix of 2026-11-30 (the writer stopped one link short) |
| `test_a_crash_at_any_write` | a run of 400 operations cut at 40 random device writes (and 300 on 1 KiB blocks at 30): "clean" on the disk is clean for `e2fsck -fn`, "not clean" is repaired by `e2fsck -fy` (by hand: 200 cuts of a run of 605 operations, 5 left it clean, 195 were repaired) |
| `test_the_writer_on_damaged_volumes` | copies of two writable volumes damaged in memory (`ext4tool wfuzz`: four changes each, three quarters in the metadata), opened read-write and given 180 operations: refused or errors, never a crash, an overrun or a hang under the sanitizers (300 per volume; `TOUHOU_EXT4_WFUZZ=N`; by hand 5000 volumes with six changes each: 4553 written, 447 refused, the slowest 894 ms) |
| `test_clean_after_a_sync_in_use_after_a_change` | a crash right after a sync: clean, taken read-write again; after an unsynced change: "not clean", refused until `e2fsck -fy`; an open file without a name keeps the volume "in use" across a sync until its close |
| `test_existing_files_keep_their_attributes` | on a volume of `mke2fs -d` with attributes in inodes and blocks and ACLs: renames, chmod, chown, writes and truncations keep every attribute; e2fsck clean |

Longer runs by hand (`python3 tests/host/ext4ops.py build/host-ext4/ext4tool /tmp/w --steps N --block B --mkfs "..."`): see "State" below for the longest.

QEMU (`python tools/qemu-slot.py --slots 2 -- python tests/run_all.py ext4_write`):

| Test | Covers |
|------|--------|
| `ext4_write_with_native_tools_and_e2fsck_agrees` | a 320 MiB volume of `mkfs.ext4 -O ^has_journal` (with a tree of `mke2fs -d` on it) mounted `-o rw`: `mkdir -p`, `cp`, `ln -s`, `ln`, `mv` of a file and of a directory, `rm`, `rm -r`, `chmod`, `chown`, `touch`, a user's own files (`su`: created, moved, a directory, a link: the user's ids on the disk), 400 long names in one directory (a hash tree), 100 MB with `dd` from `/dev/zero`, a 100 MB file copied from a read-only ext4 volume; `/proc/mounts` says `rw`; `sync`, `umount` (the log says `clean`), a read-only mount reads it back (md5). Then the host: `e2fsck -fn` says nothing; debugfs reads modes, owners, link counts, the fast link's target, sizes, the moved directory's "..", the hash tree, and the md5 of the three big files. A journaled volume, an `inline_data` one and one with a `ro_compat` bit nobody knows (it mounts read-only as before) are refused `rw` with their reasons and are unchanged |
| `ext4_write_refused_on_a_read_only_device` | under `blk.ro` an NVMe disk with a writable volume: `-o rw` refused (`the device is read-only (blk.ro ...)`), `-o ro` works, the image is unchanged |
| `ext4_write_randomized_through_system_calls` | the host's randomized sequences through a running kernel: `tests/host/ext4ops_run.c`, a static Linux program (built by `ext4ops.py --guest-prepare` in WSL and brought on a small ext4 volume with the script, the pool and Linux's answers), does 4000 random operations on a volume mounted `-o rw`: the Linux personality, the VFS, the glue and the writer (4104 in 5 s). Every answer is Linux's but for two errors of the VFS (see "State"), and no path is longer than this kernel's `PATH_MAX` lets it be; then `e2fsck -fn` says nothing and debugfs reads the model back (`--guest-check`). By hand, `TOUHOU_EXT4_GUEST_STEPS=15000 TOUHOU_EXT4_GUEST_SEED=62`: 15 434 operations in 43 s, the same |
| `ext4_write_open_file_without_a_name_poweroff_and_power_loss` | a file removed while a process reads it keeps its blocks until the process is gone (`df`); `poweroff` without `umount` leaves the volume clean (`dumpe2fs`, `e2fsck -fn`); a volume left alone for a second is clean (the flusher) even when the power then goes; the power going while a process writes leaves it "not clean": the next boot refuses `-o rw` with the reason, `-o ro` reads it, `e2fsck -fy` makes it clean |
| `ext4_write_by_linux_programs` | the unified root's case: Linux programs (coreutils, dash, bash of the Linux root, itself an ext4 volume mounted read-only on `/linux`) write into a read-write ext4 volume on `/tmp/w`: `mkdir -p`, `seq`, `cp`, `mv`, `ln -s`, `ln`, `chmod`, `touch -d`, `rm`, `cp -r /etc`, 300 files from a shell loop and their removal, `dd` of 20 MB, and the root's whole `/usr` copied by its own `cp -dR`; `e2fsck -fn` clean, debugfs reads modes, the time `touch` set, link counts, the link, sizes and contents, and its dump of the copied `/usr` equals its dump of the original (`diff -r`) |

The read-only tests (`ext4_mount_read_walk_and_refuse_every_write` and the others) still refuse every write of a read-only mount with `Read-only file system` and leave every image unchanged.

### Speed (QEMU TCG, virtio-blk, a quiet PC)

| What | Result |
|------|--------|
| `dd if=/dev/zero of=/mnt/w/zeros100 bs=1M count=100` | 0.7 to 1.2 s: 99 to 167 MB/s by dd's own clock, 81 to 136 MB/s by the wall clock (eight runs; the faster ones on a quieter PC) |
| `cp` of a 100 MB file from another (read-only) ext4 volume | 1.7 to 2.8 s |
| `sync` after that | 0.1 to 0.6 s on a quiet PC, 2.3 s once while a whole test suite ran beside it |
| the Linux root's `/usr` (122 names) by its own `cp -dR` | 0.3 to 0.4 s |

### Not done (phase 3a)

**Dirty pages**: file data is written through at `write()`, not kept in the page cache to be written back later (the page cache of this kernel holds no dirty pages for any disk file system, FAT's
neither, and a `MAP_SHARED` mapping of an ext4 file is private, as one of a FAT file is); write-back of data, and the delayed allocation that comes with it, needs dirty pages in `kernel/mm/pagecache.c` first, a decision
outside this driver. New extended attributes (`setxattr` answers "not supported"); writing inline data, `casefold` directories (3c), `bigalloc`, quotas, encryption; special files (the writer makes fifos and sockets when
`create` asks with their mode, but no system call does so on a disk yet: the Linux personality's `mknod` makes fifos on tmpfs only; device numbers cannot be made at all); `fallocate`, unwritten extents and hole punching;
on a volume without a journal the orphan list (see "What a crash costs"); `fsync` of one file (it syncs the volume); the blocks reserved for root (`s_r_blocks_count`) are not kept back from other users; a directory with the
set-group-id bit does not hand its group to new files (the VFS stamps the creator's group, as on every file system here); `s_kbytes_written` and `s_last_mounted` are not updated. Nothing of this ran on the Dell. (The journal,
the orphan list of a journaled volume and the Linux personality's `fsync` came with phase 3b, below.)

## The journal, written (phase 3b of UNIFIED_ROOT.md, 2026-12-01)

A journaled volume (`has_journal`: what `mkfs.ext4` makes by default) is written **through its journal** (jbd2, metadata journaling in ordered mode): `kernel/fs/ext4_journal.c`, beside the writer, built for the host
too. A crash at any write leaves a volume that replays (here at the next read-write mount, or by `e2fsck`) to the state of the last commit: no `e2fsck -fy`, no "not clean". Sources: the jbd2 part of the ext4
disk layout document; the formats were checked against transactions that debugfs's own journal writer makes (`jo -c -v 3`, `jw`, `jc`: the journal superblock's checksum is the crc32c of its 1024 bytes from ~0, the
descriptor's tail, the commit block's and the tags' are seeded with the crc32c of the journal's uuid) and every test lets `e2fsck` replay what this driver wrote.

### How it writes

* **One running transaction.** Every metadata block the writer changes belongs to it: a dirty slot of the block cache, or, when its slot is wanted for another block, an entry of the transaction's own table (the cache takes
  it back from there on the next miss: the newest copy is always the one read). **Nothing of a transaction reaches its place before the transaction is committed.**
* **The commit** (at `sync(2)`, at an `fsync` or `fdatasync` of a file that changed in the running transaction, at the flusher's sync every 5 s or after a second of quiet, at the unmount, and before an operation when
  the transaction has grown past a quarter of the journal) is synchronous: the descriptor blocks and the copies are written behind the transactions already in the log (escaped when a copy begins with the journal's
  magic; the journal superblock is written too when the log was empty, with the transaction's start and sequence number); **flush**; the commit block; **flush** (from here a crash replays the transaction). Since
  2026-12-08 that is all (**lazy checkpointing**, below): the blocks reach their places at the next checkpoint. Until then every commit also wrote every block to its place and emptied the journal: four flushes.
* **Why no revoke records**: a block that the log holds a copy of and that is then freed is not handed out again before the checkpoint (so no replay can write the old copy over what the block became); until 2026-12-08
  the journal never held a committed transaction when the next one started. The replay (in memory and on the disk) still honours the revoke records of journals that Linux wrote.
* **Ordered mode.** File data goes to its blocks at `write()`, before the commit that makes the metadata point at them; the first flush of the commit makes it durable before the commit block. A block freed in the
  running transaction is **not handed out again before the commit** (the busy list): data written into it would otherwise overwrite what the committed state still says the block holds. An operation that finds the
  free space taken by such blocks on a nearly full volume commits first, so a deleted file's space comes back for the next write.
* **The superblock** travels in every transaction (the free counts and the orphan list's head belong to the metadata they describe). `needs_recovery` is set by the read-write mount and cleared at the unmount, as Linux
  keeps it; the state stays "clean" (`e2fsck -p` replays and is done). The journal gets the features Linux gives it at its mount: checksums v3 (crc32c) on a volume with `metadata_csum`, 64-bit tags on a `64bit` volume.
* **The replay on the disk.** A read-write mount of a volume that needs recovery writes the copies the in-memory replay found (the newest committed copy of every block, revokes and checksums honoured) to their places,
  flushes, and empties the journal with the sequence number after the last transaction; the log says how many transactions and blocks. `-o noload` with `rw` is refused (the journal would be written over).
* **The orphan list.** A file that loses its last name while open (and a directory removed while it is somebody's working directory) goes on the list whose head is the superblock's `s_last_orphan` and whose links are the
  inodes' `i_dtime`, in the transaction that removes the name; its last close frees it and takes it off the list in one transaction. After a crash, the next read-write mount frees what the list holds (and truncates an
  inode Linux put there for an unfinished truncation), and so does `e2fsck` ("Clearing orphaned inode"). A sync while such a file is open now leaves a consistent volume (phase 3a had to leave it "not clean").
* **A transaction larger than the journal** (one operation that changes more metadata blocks than the journal holds; the smallest journal mkfs makes is 1024 blocks) is written without it, between a "not clean" and
  a "clean" state on the disk as phase 3a writes, with one log line: a crash in that window costs an `e2fsck`. Not met in any test.

| Journals written | |
|---|---|
| taken | an internal journal (inode 8), version-2 superblock, the fs block size, `s_maxlen` within its file, features from revoke, 64bit, csum_v2, csum_v3 (crc32c); empty, or with transactions on a volume that says `needs_recovery` |
| refused, with the reason | version 1's checksums (compat `checksum`), asynchronous commits, fast commits, unknown journal features, a recorded journal error (`s_errno`), a version-1 superblock, transactions on a volume that does not say it needs recovery, an external journal (`journal_dev`, `s_journal_dev`), a journal shared by several filesystems, `-o noload` on a volume that needs recovery |

### Tests of the journal

Host (`python tools/hosttest.py discover -s tests/host -p "test_ext4.py" -k JournalWrite`; `tests/host/ext4ops.py --jcuts N` by hand):

| Test | What it shows |
|------|---------------|
| `test_randomized_on_journaled_volumes` | the randomized sequences (Linux's answers, `e2fsck -fn` and debugfs after every round of 500, each ending with an unmount) on mkfs.ext4's own volume (4 KiB, csum v3 journal, 64-bit tags) and on 1 KiB blocks without `metadata_csum` (a journal without checksums); after the unmount the journal is empty and `needs_recovery` gone |
| `test_a_crash_at_any_write_replays_to_a_committed_state` | **the crash test of phase 3b**: a run of 400 operations (and 300 on 1 KiB) with every operation's device writes and commits traced (`EXT4TOOL_TRACE`), cut at 40 (30) random writes; each cut is replayed twice, by **`e2fsck -y -E journal_only`** (Linux's replay of this journal: the journal and the orphan list, no repair) and by **this driver's read-write mount**; each result must pass `e2fsck -fn` as it is and hold exactly the names, kinds, modes, owners, sizes and link counts of the model at the last commit before the cut (or at the commit the cut fell into; file contents are not compared: in ordered mode an overwrite of a block that is already the file's reaches the disk at once) |
| `test_a_journal_that_e2fsprogs_wrote_is_replayed_on_the_disk` | debugfs's transactions (an escaped block, a revoked one, an uncommitted one; no checksums, v2, v3): the read-write mount writes them to their places; the volume equals e2fsck's own recovery block for block, `e2fsck -fn` is clean |
| `test_an_open_file_without_a_name_survives_a_crash` | open, unlink, write, sync, power gone: the superblock names the orphan; `e2fsck -E journal_only` and this driver's mount each free it; `e2fsck -fn` clean, every block and inode back |
| `test_a_copy_that_starts_with_the_journals_magic_is_escaped` | the escape of this driver's own commits (the test above covers debugfs's): an inode bitmap made to begin with `C0 3B 39 98` (the only kind of metadata block that can on a volume this size), its transaction committed and the power cut at every write of that commit; both replays leave `e2fsck -fn` clean, alike, with the bitmap as before the commit or beginning with the magic again (11 cuts; the 7 after the commit block replayed it, e2fsck accepting the checksum of the escaped copy) |
| `test_journals_it_does_not_write_are_refused` | each refused journal of the table above, with its reason; the writer does not start, the image is unchanged |

By hand (`ext4ops.py --jcuts`, 2026-12-01): 100 cuts of a run of 617 operations (4 KiB, csum v3), 60 of 407 (1 KiB), 60 of 407 (no checksums), 40 of 417 (`^64bit`), and the smallest journals mkfs makes (1024 blocks:
commits before operations): every cut replayed by both to a committed state of the model.

QEMU (`python tools/qemu-slot.py --slots 3 -- python tests/run_all.py ext4_journal`):

| Test | Covers |
|------|--------|
| `ext4_journal_power_loss_replays` | native tools write a journaled volume, `sync`, then a process renames and writes for seven seconds (the flusher commits) and the power goes; the next boot's `mount -o rw` replays on the disk (the log says how much) and has everything of the sync; `e2fsck -fn` clean after the unmount; a copy of the lost-power image replayed by `e2fsck -E journal_only` is clean too |
| `ext4_journal_replayed_on_the_disk_by_a_rw_mount` | debugfs's transactions (escaped, revoked, uncommitted; csum v3) on a volume that needs recovery: `mount -o rw` writes three transactions to their places (the log says so); `e2fsck -fn` clean afterwards, every changed file as e2fsck's own recovery has it |
| `ext4_journal_fsync_by_a_linux_program` | a Linux `dd conv=fsync` on a journaled volume, the power gone right after it returns (inside the flusher's second of quiet): after e2fsck's replay the file is there with its megabyte |
| `ext4_journal_randomized_through_system_calls` | the guest's randomized run (`ext4ops_run`, Linux's answers) on a volume of mkfs.ext4's defaults: every commit through the journal, `e2fsck -fn` clean, debugfs equals the model |

## Lazy checkpointing, fsync of one file, and a stop point for tests (2026-12-08)

dpkg calls `fsync` for every file it unpacks and for its database files, and each `fsync` was a commit of the whole volume with a checkpoint: four flushes, every changed metadata block written twice, the
journal emptied every time. Now (`kernel/fs/ext4_journal.c`, `ext4_write.c`, `ext4.c`):

* **A commit writes the log only.** Descriptors and copies behind the transactions already there, flush, commit block, flush. The newest committed copy of every block stays in memory (the checkpoint table), and the
  block cache reads it before the disk (`e4_bget`: the running transaction's own blocks first, then the table, then the disk), because the block's place is older until the checkpoint.
* **The checkpoint** writes the table's blocks to their places (sorted, adjacent blocks in one write), flushes, and marks the log empty in the journal's superblock (start 0, the next sequence number), then flushes:
  when the next transaction does not fit behind the others, when the table holds more than 4096 blocks, when the volume has been quiet for 30 s (the glue's flusher: one checkpoint, not a periodic write; so a crash
  of an idle machine finds nothing to replay), at `sync(2)` and the shutdown's sync (after a `sync` the blocks are at their places, as before), at the unmount (before needs_recovery is cleared), and before a
  transaction too big for the journal. A replay after a crash applies every committed transaction of the
  log in order (this driver's replay at the read-write mount, or e2fsck's); the mount then takes the superblock as the log left it (its orphan list's head above all: the place still holds an older one).
* **Freed blocks the log holds** (a directory's blocks after `rmdir`, extent tree blocks after a truncation) are kept out of the allocator until the checkpoint (a second busy list beside the running transaction's).
  Otherwise a replay would write the old directory block over the data of the file that got the block: `Write`'s host test shows exactly that with the rule switched off (`EXT4TOOL_NOCBUSY`, host only).
* **fsync of one file.** `fsync` commits only when the file changed in the running transaction (its inode went into its block in it: the open file remembers the transaction, `mtid`); `fdatasync` only when what reading
  the data back needs changed there (mode, size, links, blocks, flags, the extent root: `dtid`), not for a change of the times. A file opened after its last change (`fsync` of a directory dpkg opens for that, a
  file written and closed by one program and fsynced by another) has no such record: then its inode's block being part of the running transaction decides (a neighbour inode in that block can make it
  commit for nothing; never the other way round). Otherwise it costs one flush of the device for the data `write()` put there, and none
  when nothing was written since the last flush; other files' changes then stay for the flusher. The commit is the running transaction's, whatever is in it (one transaction for the volume, as jbd2
  has), so before it every inode changed in memory goes into its block, as a sync does. The Linux personality's `fdatasync` calls the new optional `VNodeOps.datasync` (`kernel/include/vfs.h`; `sync` when a filesystem has none). Without a journal `fsync` stays a sync of the volume.
* **Memory**: a commit allocates everything it needs before it changes anything; if the table cannot take a committed block, the transaction goes to its places at once (a checkpoint), as before.
* **A stop point for tests**: `ext4.stopcommit=N` (the Nth commit of a read-write mount) or `ext4.stopcommit=NAME` (the first commit after a new name containing NAME) on the kernel command line freezes the volume
  right after that commit block is on the disk: from then on nothing reaches the disk (the writes are dropped as if the power had gone, while the machine goes on), and the kernel logs
  `ext4: the test stop point (ext4.stopcommit): transaction T is committed in the journal and not at its places`. A test that stops QEMU after that line always finds a committed transaction to replay.
  `phase4_power_cut_during_apt_install_replays` boots with `ext4.stopcommit=.dpkg-new`: the volume freezes at dpkg's fsync of the first file it unpacks, and the next start must say how many transactions it replayed
  (until now the cut fell at a random moment of a write-and-sync loop and the journal was often empty). `ext4.eager` (tests) makes every commit checkpoint at once, as before lazy checkpointing, to tell
  the two apart when something goes wrong (`TOUHOU_EXT4_WORDS=ext4.eager` passes it to that test's first start).

Tests: host `JournalWrite` (`python tools/hosttest.py discover -s tests/host -p "test_ext4.py" -k JournalWrite`): `test_fsync_writes_the_log_and_only_for_a_file_that_changed` (forty write+fsync rounds of one file: forty
commits of two flushes, one checkpoint, the unmount's; an fsync with nothing new writes nothing; fdatasync after `utime` commits nothing, fsync does), `test_a_freed_block_the_log_holds_is_not_handed_out_before_the_checkpoint`
(fails without the rule), `test_crash_cuts_across_checkpoints_of_a_full_log` (the log taken as 160 blocks: checkpoints inside commits, cut at 40 writes, both replays at a committed state), and the earlier ones, whose
cuts now meet logs of several transactions (35 of 40 cuts left a transaction to replay, was a few), and `test_a_crash_while_single_files_are_fsynced` (dpkg's pattern: files fsynced one at a
time while other files' writes wait: 16 commits by those fsyncs in a run of 422 operations, 39 of 40 cuts left a transaction to replay, every one replayed by both into a committed state
of the model; it was not run against the unfixed code, WSL being taken by other agents' jobs for hours). QEMU: the stop point in phase 4's power cut, whose cut volume is now also replayed by e2fsck and checked before the next start uses it; that check
found the one bug of the first version: a write leaves its inode (new extents, size, block count) in memory, and the per-file fsync flushed only its own file's inode before committing the
running transaction, so a commit could hold other files' allocated blocks without the inodes that own them ("block bitmap differences" after a replay). fsync now puts every changed inode
into its block before it commits, as a sync does; the test then passed (2026-12-08 14:11: frozen after transaction 5, the cut volume clean after e2fsck's replay, the next start replayed 2
transactions of 27 blocks, dpkg finished the install, e2fsck clean after the poweroff). `ext4dpkg_fsync_costs_of_dpkg_and_apt` measures (QEMU's own block statistics of the data disk, medians of three rounds, the PC busy
with other agents' work, so the seconds are rough):

| On the OUTSIDEWORLD test volume | before (main, 04109d81) | 14:16 (a kernel of 13:20: not yet the fsync of a file opened afresh) | **after** (15:58, the final code: that fsync too, the checksums verified) |
|---|---|---|---|
| `dpkg -i hello-gensokyo_1.0_all.deb` | 1.26 s, 329 writes (2144 KiB), 105 flushes | 1.10 s, 89 writes (848 KiB), 24 flushes | 1.72 s, 131 writes (1192 KiB), 50 flushes |
| `apt-get install -y shrine-bell` | 2.04 s, 408 writes (5640 KiB), 107 flushes | 3.34 s, 165 writes (4352 KiB), 22 flushes | 4.40 s, 213 writes (4768 KiB), 54 flushes |
| `apt-get purge -y shrine-bell hello-gensokyo` | 3.56 s, 885 writes (7320 KiB), 252 flushes | 3.42 s, 294 writes (4164 KiB), 60 flushes | 4.85 s, 392 writes (4944 KiB), 126 flushes |

The middle column was measured with a kernel built before the fix of 13:49 (an fsync of a file that dpkg opens again only to fsync it committed nothing: its data
was not durable), so its counts are too low; the last column is the code as it stands. **The flushes fall to half, the writes to two fifths to a half.** The
times did not fall: under TCG on a PC this busy (other agents' guests running beside it) a flush of the image file costs little next to the CPU time of dpkg and apt, and the
runs met different loads; the gain shows on real disks (a stick's flush takes milliseconds), not in these seconds. The checksums cost CPU too (a crc32c of each
metadata block read from the disk, once per reading); how much of the seconds they are was not separated from the load.

## Errors in the middle of an operation (the review of 2026-12-01)

An independent review (`docs/reviews/2026-12-01-ext4.md`, `tests/host/test_ext4_review.py`, `tests/host/ext4review.c`) injected one failing allocation, disk read or disk write at every point of
chosen operations and required the old promise: a volume that says "clean" passes `e2fsck -fn`. It did not, in 190 of the sweeps' cases (and 69 of 1967 single read faults with the kernel's own
cache on a 2 GiB volume): an operation that failed after its first change left the volume damaged and then called it clean (F1 to F3, F5, F6, F9 to F12). What changed:

* **The writer's error state** (`e4_error`, F10). Damage the writer notices (a block freed that was free, a descriptor that contradicts its bitmap, an inode that cannot be written or freed) and every
  public call that fails **after its first change** (each call is guarded: a counter of changed metadata blocks before and after; ENOSPC, which every path that can meet it undoes, is the one
  exception) end there: the first error is kept, the superblock gets the error bit (`s_state` bit 1), and **nothing more is changed or written**: every later call answers `EROFS`, the flusher and
  the unmount write nothing, the unmount's log says so, the next `mount -o rw` refuses the volume until `e2fsck` has checked it (what Linux's `errors=remount-ro` does). **With a journal** the running
  transaction is simply dropped (`e4j_abort`): the disk keeps the state of the last commit, which is consistent, plus the error bit, so the operation that failed halfway (and the others since that
  commit, as after a crash) leaves no trace. **Without one** the superblock also says "not clean": what reached the disk stays for `e2fsck -fy`, as after a crash. This was chosen over reordering
  every operation so that each reads and allocates everything before its first change: one mechanism covers every path, including ones nobody has found yet, and with the journal it is exactly
  transactional. Two reorders that also matter without a journal were made: `ext_split` reads the parent before it changes anything (F12, extents lost), and nothing is undone once a new name is in
  its directory (F2: the inode was freed under its name; F13: a failed `mkdir` kept a reference).
* **Extent roots are checked before use** (F4): a damaged entry count made truncate and unlink walk past the 60 bytes of `i_block` (AddressSanitizer caught it); `root_ok` now guards every copy of the root.
* **A hashed directory is listed in hash order** (F8), as Linux lists it: the cookie is the key of the last name (hash, minor hash) plus one, so a leaf that splits during a listing moves no name past
  the reader (a listing of 400 names returned up to 145 twice and one never while 800 were added). The leaves and the current leaf's sorted keys are kept per directory and dropped when it changes.
* **A sync with nothing new writes nothing** (F15): a volume without a journal that keeps an open file without a name stays "in use", and the flusher's sync every second rewrote the superblock and
  flushed twice although nothing had changed; now it writes nothing, and the flusher no longer even looks: it asks the writer whether there is work (`ext4_pending`: a dirty block or inode, a block
  of the running transaction, a write since the last sync, or a state "not clean" that a sync would make clean), not whether the state says "in use". The release that ends such a file (its last
  close) is a change of its own and starts the flusher's clocks; a release that finds the mount's lock taken is closed by the flusher within a second. For a journaled volume (always "clean" on the
  disk) the flusher had never committed by itself; only `sync`, `fsync` and the unmount did. QEMU's `review_ext4_an_idle_volume_is_left_alone` counts the device writes of ten idle seconds (QEMU's
  own block statistics), plainly and with a removed file held open, without and with a journal: none in all four.
* **The journal's own allocations** (found by running the review's sweep on a journaled volume, which the review had not: 3 of the first faults): when a dirty block had to leave the cache
  and there was no memory for its entry in the running transaction's table, the journal wrote that block to its place at once, so half a transaction reached the disk of a volume that
  still said clean (e2fsck -fn: a name pointing into a group whose inodes were "uninitialised"). Now the transaction is abandoned and the volume marked (`e4_error`), as for any other
  failure after a first change; the same for the busy list (blocks freed in the running transaction), whose growth failing let a freed block be handed out before the commit. The
  second run found the unmount's commit: with no memory for its tables it returned early, and the unmount then cleared `needs_recovery` and wrote a superblock whose counts were never
  committed. A commit now allocates everything before it changes or writes anything (no memory: all stays as it was, a later sync tries again), and a last commit that fails at the
  unmount marks the volume.
* **Not this driver's** (told to the lead for vfs-conformance): F7 (two `O_APPEND` writers: the VFS reads the size outside the file system's lock), F14 (`pagecache_wrote` after the lock), F16 (Linux
  `pread64`/`pwrite64` borrowing the shared file position).

All 15 tests of `test_ext4_review.py` pass now (`python tools/hosttest.py discover -s tests/host -p "test_ext4_review.py"`, about 4 minutes); the review's sweeps are in its file's command line.
Its sweeps again on the fixed writer (`python3 tests/host/test_ext4_review.py sweep WORKDIR ...` in WSL; "clean" counts the faults after which the volume said clean, the rest marked it):

| Sweep | Faults | Left clean | Clean but failing `e2fsck -fn` |
|---|---|---|---|
| `--script bigdir --n 1500 --block 1024 --size 32 --hot 40 --small-cache` (eight slots: a directory growing into a hash tree; run before the allocators' fix, which only marks more) | 1063 | 468 | 0 |
| `--script fragment --n 1500 --block 1024 --size 32 --hot 20 --small-cache` (extents split, repacked, truncated; 63 minutes) | 9838 | 718 | 0 (before the allocators' fix of the afternoon: a failed free inside the repacking left "clean" with a wrong free count) |
| `--steps 300 --seed 242 --size 2048 --kind read --sample 4` (random operations, the kernel's cache, 2 GiB: the review's 69 of 1967) | 1164 | 1009 | 0 |
| `--steps 300 --seed 243 --size 256 --kind alloc,read --sample 3 --mkfs "-t ext4"` (the same on a journaled volume, which the review did not sweep) | 1162 | 667 | 0 (6 before the journal's fixes below: 3 in the table of the running transaction, 3 in the unmount's commit) |

## Making a volume (`mkfs.ext4`, 2026-12-08, branch `agent/mkfs-ext4`)

TouhouOS makes its own ext4 volumes: `mkfs.ext4` (also `mkfs`, `mke2fs`, `mkfs.ext2`, `mkfs.ext3`; `mkoutside` for the unified root's volume) in `user/bin/mkfs/`: `main.c` is the
command line and the rules about the device, `ext4mk.c` works out the volume and writes it through a callback (no system call in it), `ext4fmt.h` holds the format's
offsets and bits (mkfs's own copy: the kernel keeps `ext4_priv.h`; one shared header would be worth it once neither side is moving). The same two C files build on
the host, where `tests/host/test_mkfs_ext4.py` runs them beside e2fsprogs' `mke2fs`. Manual pages `mkfs.ext4(8)` and `mkoutside(8)`.

```
mkfs.ext4 -n /dev/vdb2                    say what would be made, write nothing
mkfs.ext4 -L SCRATCH /dev/vdb2            make it (type "vdb2" when asked; -F does not ask)
mount -t ext4 -o rw /dev/vdb2 /mnt        the kernel's driver writes it at once (lsblk names it after the next start)
mkoutside /dev/nvme0n1p5                  the OUTSIDEWORLD volume, after checking that the kernel will take the partition (UNIFIED_ROOT.md, phase 4)
```

**What it makes: what `mke2fs -t ext4` of e2fsprogs 1.47 makes for the same size, byte for byte.** With the same UUID, hash seed and clock (`-U`, `-E hash_seed=`,
`TOUHOU_MKFS_TIME` and mke2fs's `E2FSPROGS_FAKE_TIME`) the two images are equal apart from `s_kbytes_written` (each program counts its own writes) and the
superblock checksums that cover it, in every superblock copy: for 20 sizes from 2 MiB to 200 GiB and 26 sets of options. So everything `dumpe2fs` prints is
the same, and `e2fsck -fn` has nothing to say. The defaults (mke2fs.conf of e2fsprogs 1.47 as WSL's Ubuntu ships it): 4 KiB blocks, 256-byte inodes, an inode per 16 KiB
(per 4 KiB below 512 MiB, per 8 KiB below 3 MiB, per 32 KiB from 4 TiB, per 64 KiB from 16 TiB), 5 % reserved for root, flex groups of 16, the reserved
descriptor blocks of the resize inode, a journal (none below 2048 blocks), the features `has_journal ext_attr resize_inode dir_index filetype extent 64bit flex_bg
sparse_super large_file huge_file dir_nlink extra_isize metadata_csum`, a random UUID and hash seed, `/` (root's, 0755) and `lost+found` (0700, 16 KiB), every
checksum. Options: `-n -F -q -b -N -i -I -m -L -O [^]feature,... -j -J size= -U -E root_owner=,hash_seed=,assume_zeroed -t -T`, and a SIZE after the device.

**Where the manual pages say nothing, the rules come from asking `mke2fs`** and reading its volumes with `dumpe2fs` and `debugfs`, size by size (the code was
written from those observations; no code of e2fsprogs or Linux was read). They are in `ext4mk.c`'s header comment; in short: every group with a superblock copy
starts with it, its descriptors and its reserved descriptor blocks; the first group of each flex group holds the block bitmaps of its 16 groups, then their inode
bitmaps, then their inode tables, each run starting 16 blocks after the last (the volume's last flex group packs them by its group count when that is 2 to 15),
every table at the first free run of its length; then `/` and `lost+found` take the first free blocks, the resize inode's double-indirect block the first free
one after where group 0's data would begin without flex_bg, and the journal (1024 blocks below 32 Ki blocks, 4096 below 256 Ki, 8192 below 512 Ki, 16384 below
4 Mi, then doubling at 8, 16 and 32 Mi blocks up to 256 Ki blocks) the first free blocks of the middle group (the first group of the middle flex group when there
are more groups than 16, else the middle group or a neighbour with more free blocks), with a leaf block before it when it needs more than four extents.
Groups have at most 65528 blocks and shrink by 8 blocks until the inodes fit a bitmap block (at most 64 Ki inodes less one block's worth, at least 8: then
`lost+found` is group 1's first inode); a last group too small for its overhead plus 50 blocks is cut off (and the reserved blocks shrink in proportion); the
default inode ratio is never below the block size (an explicit `-i` may be); groups without an inode in use are `INODE_UNINIT`, and `BLOCK_UNINIT` too when
nothing but their own metadata is in them (never the last); every inode table is zeroed (`ITABLE_ZEROED`); uninitialised bitmaps are zeros; backup superblocks
say "not clean" (a volume brought back from one gets a full check).
Two of mke2fs's habits are copied only to keep the images equal: a split journal root keeps its old extents behind the index entry, and the reserved count of a
cut volume is scaled from the first one.

**The device.** A block device only when root asks, when neither it, nor a partition of it, nor the disk it is on is mounted (bind mounts count), when it is not
a whole disk that holds partitions (a partition table is never overwritten) and not the EFI partition the system started from, and when the kernel lets it be
written: under `blk.ro` an internal disk stays read-only unless `blk.rw=` names the partition, and mkfs never asks for more (no `BLKWRUNLOCK`, which is the
installer's). It says what the device holds now and asks for the device's name typed back (`-F` does not ask; `-n` stops before). The old superblock is erased
first (with the boot sector's first 2 KiB: an old FAT or NTFS mark goes with it), the inode tables, the journal and the backup groups' reserved descriptor
blocks are zeroed, the metadata written in 1 MiB runs, the device's cache flushed, then the primary superblock written, flushed again and read back. A power cut
in between leaves no superblock, never the old one over half a new volume. An image file is written without the question; a new one is made at SIZE.

ext2 and ext3 (`mkfs.ext2`, `mkfs.ext3`, `-t`, `-j`) are made as `mke2fs -t ext2` and `-t ext3` make them: no flex groups (each group holds its own
bitmaps and table), block-mapped directories, and ext3's journal block-mapped from the volume's first free blocks, each indirect block just before the first
block it maps (the middle of the volume is only for extent-mapped journals).

**Not made:** `meta_bg` (volumes whose
descriptors would not fit: over about 180 TiB at 4 KiB blocks), lazy inode table initialisation (every table is zeroed: 256 MiB for 16 GiB), bad block lists
(`-c`), external journals, an ext3 journal past the double-indirect range (a triple-indirect block: only 1 KiB-block ext3 volumes of 16 GiB and more, where
mke2fs makes one; refused with a reason), and the features the kernel's writer refuses (`inline_data`, `bigalloc`, `casefold`, `encrypt`, `quota`,
`project`, `mmp`, `orphan_file`, `sparse_super2`, `ea_inode` ...).

**Tests.** Host (`python tools/hosttest.py discover -s tests/host -p "test_mkfs_ext4.py"`, 10 tests, about 30 s in WSL): the three sizes of the table below and a
sweep of 20 sizes (2 MiB without a journal, 3 MiB, 8 MiB, 32 MiB, 100 MiB, 128/129/130 MiB where groups shrink, 256 MiB to 513 MiB across the usage types,
1 GiB + 8 KiB where the last group is cut, 2 to 64 GiB, 200 GiB with a journal of eight extents and a leaf) and 26 option sets (`-b` 1024 to 65536, `-O
^has_journal`, `^metadata_csum`, `uninit_bg`, `^64bit`, `^flex_bg`, `^resize_inode`, `metadata_csum_seed,large_dir`, `-N`, `-I 128`, `-m`, `-L`, `-i`, `-J size=`,
`-T`) and ext2 and ext3 at four sizes, each against `mke2fs`: `e2fsck -fn` clean, `dumpe2fs -h` and the group listing equal, the images equal byte for byte but for the two masked
fields; 60 random combinations of size, block size, inode size, ratio, `-N`, `-m` and features taken away (`TOUHOU_MKFS_RANDOM=400
TOUHOU_MKFS_SEED=77` for more: where mke2fs makes a volume ours is the same byte for byte, where it refuses so does ours); a device full of old bytes and an old FAT boot sector (zeroed, clean); `-n` writes nothing; refusals leave the image alone; debugfs lists `/` and
`lost+found` and can write into the new volume. Linux's own mount of a volume needs root in WSL (no `fuse2fs`): that test skips. QEMU
(`python tools/qemu-slot.py --slots 3 -- python tests/run_all.py mkfs_,phase4_outside_world_made_by_mkoutside`): `mkfs_ext4_in_the_guest_mounts_rw_and_e2fsck_agrees`
(refused under `blk.ro` on an NVMe disk, on a disk that holds partitions and on a mounted partition, all left unchanged; `-n`; a wrong name typed back writes
nothing; a 16 GiB volume made, mounted `-o rw` by the kernel, written (files, a link, 64 MiB, 300 names), read back read-only; then `e2fsck -fn` on the host
is clean and debugfs reads the files) and `phase4_outside_world_made_by_mkoutside` (UNIFIED_ROOT.md, phase 5).

**Measured** (QEMU TCG, virtio-blk, a PC shared with other agents' guests): **a 16 GiB volume in 6.0 s** in the guest (9.0 s in a second run on a busier PC; 429 MiB written: 256 MiB of inode
tables, the 128 MiB journal, the reserved descriptor blocks of the 10 backup groups (40 MiB), the metadata), then `dd` of 64 MiB onto it in 1.6 to 2.5 s; `mkoutside` of a 256 MiB partition in 0.9 s. On the host the
program makes the same 16 GiB volume in about 0.1 s on a sparse file (nothing to zero: holes are punched instead, as mke2fs's discard does). A partition
of 100 GiB would write about 1.6 GiB of inode tables and a 512 MiB journal: some 30 s at the guest's speed, less on the Dell's NVMe (not tried).

| `dumpe2fs -h` (mke2fs's and ours are equal) | 64 MiB | 1 GiB | 16 GiB |
|---|---|---|---|
| Inode count / free | 16384 / 16373 | 65536 / 65525 | 1048576 / 1048565 |
| Block count / free / reserved | 16384 / 14319 / 819 | 262144 / 249189 / 13107 | 4194304 / 4084441 / 209715 |
| Overhead clusters | 2059 | 12949 | 109857 |
| Groups (blocks / inodes / inode blocks per group) | 1 (32768 / 16384 / 1024) | 8 (32768 / 8192 / 512) | 128 (32768 / 8192 / 512) |
| Reserved GDT blocks / descriptor size / flex size | 7 / 64 / 16 | 127 / 64 / 16 | 1024 / 64 / 16 |
| Journal (blocks, features, sequence, start) | 1024 (4 MiB), none, 1, 0 | 8192 (32 MiB), none, 1, 0 | 32768 (128 MiB), none, 1, 0 |

## Hostile volumes: record lengths, the replayed superblock, checksums (the review of 2026-12-08)

An independent review (`docs/reviews/2026-12-08-phase4.md`) fuzzed the reader, the writer and the replay with about 370 000 damaged images (`tests/host/ext4fuzz.c`, driven by
`tests/host/test_ext4_fuzz.py`). Four of its findings were this driver's; its four expected failures are ordinary tests now
(`python tools/hosttest.py discover -s tests/host -p "test_ext4_fuzz.py"`, about 5 minutes).

* **F4, a record length that is not a multiple of four.** The writer's search of a directory block (`blk_find`) read 4 bytes past the block's cache slot
  (AddressSanitizer). Every walk of a directory block in the writer (`blk_check`, `blk_insert`, `blk_find`) now checks that an 8-byte header fits in what is left of the
  block before it reads a record, then that the record's length is a multiple of four, at least 8, inside the block (the checksum tail excluded) and long enough for
  its name; the reader's walk (`e4_dirent_at`) did already. A block that fails answers `EIO`.
* **F5, the superblock after the replay.** The replay on the disk was followed by the superblock from before it, so an orphan list that a commit had put in the
  superblock was lost ("Deleted inode 39 has zero dtime" for e2fsck). Lazy checkpointing had already made the mount take the superblock as the log leaves it; now the
  read-write check also reads that superblock before anything is written (from the replay held in memory) and refuses the mount when its geometry is not the one found
  (block size and counts, group sizes, inode size and first inode, the uuid, the journal's inode, the hash seed, the descriptor size, the checksum type and
  seed: 23 fields), when its features differ (apart from `needs_recovery` and the bits Linux sets by itself while it has a volume mounted: `ext_attr`,
  `large_file`, `huge_file`, `dir_nlink`, which the replay then takes),
  when its checksum is wrong or when it carries the error mark. Its orphan list is the one the mount then walks. `JournalWrite.test_the_superblock_the_replay_will_leave_is_checked_first`
  puts a copy of block 0 into the journal with debugfs: `s_inodes_per_group` doubled is refused (the image unchanged), `dir_nlink` added is replayed.
* **F10, a refused mount had written.** An orphan list looping through two removed files was found only while it was processed, after the replay had written the
  volume (19 bytes changed by a mount that then failed). The orphan list that the replay will leave is now walked first (every inode on it inside the table, in use,
  its checksum right, no more steps than there are inodes); the replay on the disk and the processing of the list come after every check has passed, so a refused
  mount writes nothing (the fuzz test compares the image before and after).
* **F11, `metadata_csum` was written and never verified.** Now verified, structure by structure. What Linux's driver does is said beside each (from its messages and
  e2fsprogs' documentation; its code was not read):

| Structure | Verified | A wrong checksum |
|---|---|---|
| superblock | at every open | **read only**: the mount works with one log line ("the superblock fails its checksum (metadata_csum): the volume can be mounted read only; run e2fsck on it"); `mount -o rw` is refused with the reason. Linux refuses every mount; here the reader checks every field it uses against the others and the device anyway, so the files can still be copied off |
| group descriptors | all of them, at the read-write check | **`mount -o rw` refused**, naming the group; read only works (Linux does the same) |
| the journal's superblock (checksums v2, v3) | at the replay and at the read-write check | **no replay, no read-write mount**, with the reason; read only shows the disk as it is (Linux refuses the mount) |
| the superblock the journal holds | at the read-write check (F5) | **`mount -o rw` refused** |
| inodes | at every open of an inode: a lookup, the journal's inode, the orphan list | **that file answers `EIO`** |
| extent tree blocks | at every node read: the reader's mapping, the writer's changes | **that file answers `EIO`** |
| directory blocks with the 12-byte tail | at every block read: listings, lookups, the writer's searches, inserts and splits | **that directory answers `EIO`** |
| hash-tree index blocks (their 8-byte tail) | at every node read | the tree is given up for the reader (one log line; the leaves are then searched one by one, each verified); the writer's change **answers `EIO`** |
| extended attribute blocks | at every read (listings, `getxattr`) and before the writer changes one (the removal of a user: its reference count) | **that file's attributes answer `EIO`**; freeing an inode that uses it fails and marks the volume (the removal of the name itself answers 0, as with Linux, whose eviction meets the error) |
| block and inode bitmaps | when the writer takes one that this mount has not changed yet | **the operation fails with `EIO`**, the volume is marked |
| the journal's own blocks (descriptor, commit and revoke blocks, the copies' tags) | at the replay (since the second round) | the log ends before the transaction that fails, or the copy is left out |

For inodes, extent blocks and directory blocks the first failure says so in the log (`inode 12 fails its checksum (metadata_csum): the volume is marked with errors
(nothing more is written to it); run e2fsck on the volume`, the part after the colon on a read-write mount), later ones are counted. A read-only mount goes on: the other files read as before. A
read-write mount **marks the volume at the writer's next call** (or the flusher's sync, within a second): the error bit in the superblock, nothing more written, every later change answers `EROFS`, and the
next `mount -o rw` is refused until `e2fsck` has checked it, as for any damage the writer notices ("Errors in the middle of an operation"; Linux's
`errors=remount-ro`). The reader cannot do the marking itself: it has no way to write (`Source::test_the_reader_has_no_way_to_write`). A bitmap's checksum is the only
way a writer can see a bitmap that lies after a bit flipped on the medium; a crafted bitmap with a matching checksum still passes (the safety rules: that is what
`e2fsck` is for). A directory block, hash-tree node or extent node that passed stays verified while the block cache holds it (once per reading,
as Linux keeps a buffer's verified mark; a block two inodes claim is verified for each), so a lookup does not compute the crc32c of the same blocks again. **Not verified:** `gdt_csum` (the crc16 of volumes with `uninit_bg` and without `metadata_csum`), the MMP block, quota inodes and the orphan
file (not used by this driver).

Tests: `Checksums` in `tests/host/test_ext4.py` (`-k Checksums`) changes one byte of mkfs.ext4's own volume where it means nothing (a reserved field, the slack of a
directory block, an unused extent slot, a hash-tree root's unused flags, an attribute block's reserved words) and leaves the checksum as it was. The superblock, a group descriptor, the journal's
superblock: `rwcheck` refuses with the reason, `cat` reads the file. An inode, a directory block, an extent block: `cat` fails with the log line, a read-write
`ops` run answers `EIO` for the damaged file and `EROFS` for the next change, and dumpe2fs says "with errors". A block bitmap: the first allocation in its group
answers `EIO`, then `EROFS`. A hash-tree root: the name is still found by the reader; the writer's insert answers `EIO`, then `EROFS`. An attribute block: the listing answers
`EIO`; removing the file answers 0, freeing its inode fails and marks the volume (the transaction with the removal is dropped).

## Safety rules

* **Read only unless root asks, and the volume and the device allow it.** A mount without `rw` gives the parser no write callback (`Ext4Dev.write` is NULL), and every operation that would change something answers `EROFS` before it reaches the parser; the writer refuses to
  start without the callback too. The reader (`ext4_core.c`) mentions no function that writes: `tests/host/test_ext4.py::Source::test_the_reader_has_no_way_to_write` checks that, and that the glue writes only in its write callback, which only a read-write mount gets;
  `Write::test_a_read_only_open_never_writes` counts the device writes of a whole walk (0), and the QEMU tests compare the checksum of every image that was mounted read-only after the guest has gone.
  Files keep their real modes (a file with mode 0644 owned by root cannot be opened for writing by an ordinary user), but **root can open anything**: the VFS does not look at a read-only mount when a file is opened, so root's `echo x > file` opens and every write fails with `Read-only file system`.
* **The volume is not trusted.** Every length, block number, extent, count and inode number that comes from the disk is checked before it is used: the geometry of the superblock (block size, group sizes, inode size, counts against each other and against the size of the device),
  the place of every descriptor and inode table, every extent and every block pointer (inside the volume), the extent tree (magic, entry counts against the node's size, depth strictly decreasing, at most 5 levels), directory entries (record length, name length, inode number),
  inline data (against the inode), sizes (a file larger than the format can address is `EIO`). Loops end in `EIO`: a directory walk makes progress on every step, an extent tree cannot loop because the depth decreases, an indirect block chain has three levels at most.
  Nothing recurses on volume data. Memory has fixed ceilings (a 1 MiB cache of metadata blocks, a 64 KiB read-ahead window per open file, the inline data of one inode, and for a directory of 128 KiB or more a name index of at most 8 MiB, freed with the vnode). A damaged file or directory gives `EIO` for that object; the volume stays mounted.
  **The writer keeps the same rule:** every bitmap, descriptor, extent node and directory block it changes is checked as it is read (an extent tree's depth, a node's counts, a record's length, a block inside the volume), a bitmap that
  contradicts its descriptor puts the group out of use, its loops are bounded (the extent tree's depth, a fixed number of split attempts, the hops of a hash) and its only recursion is down an extent tree of at most 5 levels.
  `test_the_writer_on_damaged_volumes` gives damaged volumes to it read-write: refused or errors, never a crash; `test_ext4_fuzz.py` (the review of 2026-12-08) does it with 300 damaged copies of each of six seed volumes and of the journaled ones cut inside a commit, per run. With `metadata_csum` the checksums are verified as the structures are read ("Hostile volumes"). What it cannot see (a bitmap that calls a block free that a file uses, with a checksum to match) it may make worse: that is why a volume marked with
  errors or not clean is refused, and what `e2fsck` is for.
* **The mount policy never mounts it.** `mountpolicy.c` is not touched; nothing mounts `ext4` but root's `mount`. A device cannot be mounted twice, nor can a disk and one of its partitions.
* **`blk.ro` stays the default for the internal disks.** This driver does not need it lifted. The detection of the filesystem name for `lsblk` only reads two sectors (the superblock's), of partitions that can hold a Linux filesystem (MBR type 0x83; GPT: Linux data, the
  x86-64 root, /home, /srv, /var, and "basic data", which is what some tools put on a partition that they format as ext4 anyway) and of disks without a partition table; an EFI system partition, the Windows reserved and recovery partitions and unknown types are not read.
  (docs/STORAGE.md says the policy never reads Linux-typed or NTFS-typed partitions: that sentence is about the mount policy, and still holds; this is the block layer's own look, to name a volume.)

## Speed

* **Metadata** (superblock, group descriptors, inode tables, directory blocks, extent nodes, indirect blocks) goes through a direct-mapped cache of 1 MiB per mounted volume (256 blocks of 4 KiB, 1024 of 1 KiB, 16 of 64 KiB). **File data** does not: a read
  of 32 KiB or more goes straight from the device into the caller's buffer, in one request per run of contiguous blocks (an extent, or the neighbouring entries of one indirect block); a smaller read (a program that reads a page at a time, the loader mapping a library:
  `do_mmap` reads a page per call) is served from a 64 KiB window per open file that is filled in one request. Holes and unwritten extents cost a `memset`.
* **Lookups.** In a hashed directory (Linux indexes every directory that grows past one block; `mke2fs -d` indexes none, `e2fsck -D` all) a lookup goes through the volume's **hash tree** (second round, see "Hash-tree directories"): the root, an interior node if there is one, a leaf: two to four blocks, from the
  cache after the first time, whatever the directory's size, and no memory of its own. A directory without a tree (ext2, or `dir_index` off), an inline one, a `casefold` one and one whose tree was found damaged are scanned: from the block where the previous lookup found its name
  (so `ls -l` after a listing walks the blocks once), and a directory of 128 KiB or more gets an **in-memory name index** at its first lookup: two passes over the directory (count, then fill an open-addressing table of at least twice as many 4-byte slots, FNV-1a of the name),
  freed with the vnode. Without it a lookup of every name of a 20 000-file directory in random order took 1315 ms natively (65 microseconds per name: the blocks are read from the cache, but 20 000 times); with it 3 ms. A directory the index cannot be built for (damaged, or more
  than 1 048 576 entries) keeps being scanned.
* Numbers from QEMU's emulated CPU and virtio disk are in the section "Measured" below; they say how the code behaves, not how a real disk does.

### Measured

QEMU with TCG (an emulated CPU, shared with other guests, so read the numbers as orders of magnitude), a virtio-blk disk, `ext4_a_directory_of_twenty_thousand_files_and_a_big_file`; the host numbers are an optimised build of the parser without sanitizers, in WSL.
The guest numbers below are from a quiet PC; the same test run while other guests and a host test were running took about twice as long (`ls` 4.0 s, `ls -l` 3.0 s, `dd` 89 MB/s, `md5sum` of the big file 3.4 s).

| What | Result |
|------|--------|
| one directory of 20 000 files in the guest: `ls \| wc -l` | 2.0 s |
| the same: `ls -l \| wc -l` (a lookup and a stat per name, in sorted order) | 1.5 s |
| the same: `ls \| sort \| md5sum`, compared with the names of the source tree | 1.3 s |
| the same: `md5sum` of 40 files of that directory that have content | 4.0 s |
| a file of 100 MB: `dd bs=1M` to `/dev/null` | 0.8 s wall clock, 185 MB/s by dd's own clock |
| the same file: `md5sum` | 2.4 s |
| the same file: `cat \| wc -c` (64 KiB per read, through a pipe) | 8.0 s |
| the host: every one of 20 000 names looked up in random order, without the name index / with it | 1315 ms / 3 ms (20 000 lookups) |
| the host, second round: **the first lookup in a directory of 100 000 entries** opened afresh (nothing cached), 4 KiB blocks, a half-MD4 tree of two levels (`e2fsck -D`), before (the parser of `a4bc841`: the tree ignored, the name index built) / after (through the tree) | 293 to 596 ms and 1956 device reads (the whole directory) / 0.58 to 0.88 ms and **4 reads** (the extent root's block, the tree's root, an interior node, a leaf) |
| the same: all 100 000 names in random order | 16.8 to 44.8 s, 96 537 reads / 14.3 to 15.7 s, 75 732 reads; both are the reads of leaf blocks that the 1 MiB cache cannot hold (the image is read through WSL's `/mnt/c`, so a read is slow); the tree needs no memory of its own, the name index took 1 MiB |
| the host: walk, lookup and crc of all 20 002 entries of that directory under the sanitizers | 0.3 s |
| `linux /bin/ls /` from the ext4 Linux root (shell round trip included) | 0.4 s |
| the Linux root volume: device reads and metadata cache hits for the whole `ext4_linux_root_on_a_disk` run (the loader programs, three scripts under bash and one under dash) | 16 187 reads, 23 210 hits (from the unmount line of the log) |

## A Linux root on a disk

`mount -t ext4 -o ro /dev/sdb1 /linux` makes the Linux root of [COMPAT.md](COMPAT.md) ("The Linux root"), exactly as an unpacked archive does, but the tree stays on the disk: the kernel takes the top of whatever filesystem is mounted on `/linux` (`linux_root_get()`), the
loader maps the programs' pages from it, and nothing is copied to RAM. Python's library and gcc with its headers (a few hundred MB) fit; the tmpfs root, which is capped at half of the machine's memory, cannot hold them.

How to make the volume from the archive that `python tools/make-linux-root.py` builds (it needs a Linux; in WSL, as root, so that the owners stay root as they are in the archive):

```
wsl.exe -u root -e sh -c 'D=$(mktemp -d); tar -xpf build/linux-inputs/linux-root.tar -C $D; mke2fs -t ext4 -b 4096 -O ^has_journal -L linuxroot -d $D root.img 96M; rm -rf $D'
```

`tests/case_ext4.py::root_image()` does exactly this. Copy `root.img` to a partition of a disk or stick (`dd`), or attach it as a disk in QEMU, and on the machine: `mkdir -p /linux; mount -t ext4 -o ro /dev/sdb1 /linux; linux /bin/ls /`. What `ext4_linux_root_on_a_disk` checks:
`linuxroot` says a root is mounted (the test for that is a device number of its own); `linux /bin/ls /`, `cat /etc/os-release`, `sh -c 'echo $((1+2))'`; a link, an owner and a mode of the root come from the inodes; the dynamic programs of `linux_dyn_` (a PIE, a non-PIE with an interpreter,
`dlopen` through `LD_LIBRARY_PATH` and from the system directories, `fork` + `exec`, `posix_spawn`) print what a real Linux prints; bash runs the three scripts of `linux_dyn_shell_and_tools` and dash one of them, with the same output as on a real Linux;
`linuxroot -d` **refuses** (the root is a volume, not an unpacked archive: nothing to empty, and it is read only; a change in `user/bin/kappabox/linux.c`, which used to empty a root by removing its files and then unmount it, and would have unmounted the disk) and `linuxroot ARCHIVE` refuses to
unpack over it; `umount /linux` says busy while a Linux program lives in the root and works when none does; the image is unchanged afterwards. A program in the root cannot write the root (its files are read only); `/tmp` is the machine's own, as for the tmpfs root. Since `main` at `f4629f6` `execve` picks the personality from the file's own markers (docs/COMPAT.md), so a Linux program also starts by its path from the native shell;
the tests here keep `linux PROGRAM`, the explicit override, and starting by path from a disk root was not tried.

## Tests

Host (`python tools/hosttest.py discover -s tests/host -p "test_ext4.py"`, needs gcc, mke2fs, debugfs, e2fsck, all in WSL's Ubuntu; 5 to 8 minutes for the reader's groups and about 37 minutes with `Write` and `JournalWrite` (2026-12-08: 71 tests; `test_ext4_fuzz.py` 5 minutes, `test_ext4_review.py` 4); `-k Fuzz` runs one group, `TOUHOU_EXT4_FUZZ=N` sets the fuzz cases per image):

| Group | What it shows |
|-------|---------------|
| `Generator` | `e2fsck -fn` calls every image the generator makes clean (a check of the generator); the crc of a run of zeros against zlib |
| `Walk` | **the walk equals the source tree**: type, mode, uid, gid, size, link count, content crc and link target of every file of ext2 (1 KiB blocks, block maps), ext3, ext4 (1 KiB, 4 KiB, 64 KiB blocks), no journal, inline data (256- and 128-byte inodes), 255-byte names, `meta_bg` (32- and 64-byte descriptors), `bigalloc`, no `flex_bg` and the other feature mixes of `FUNCTIONAL`, with whole-file reads and with 4 KiB reads (the window); hard links share an inode; a directory of 20 000 files (linear: `mke2fs -d` makes no hash tree, the trees are the `Hashed` group's) listed, looked up by name and read; a name index test (every name found in random order, absent names not found); a file of 5 GiB with holes on ext4 and on ext2 (the triple indirect range of 4 KiB blocks); modes with set-id and sticky bits, a user id and group id above 16 bits, a time before 1970 and times with epoch and nanosecond bits; `debugfs stat` agrees on mode, owner, size, links, blocks, flags and the time stamps of every inode |
| `Geometry` | block size, counts, features, label and uuid against `dumpe2fs -h`; **the inode table, free blocks and free inodes of every block group against `dumpe2fs`** (also for `meta_bg` with 32- and 64-byte descriptors, `flex_bg`, `bigalloc` and a 5 GiB volume); `statfs` against the superblock |
| `Mapping` | the extents of a file (one extent; 1200 islands that need index blocks, two levels on 1 KiB blocks; holes) against `debugfs ex`; every mapped block of ext2 files (direct, single, double and triple indirect) against `debugfs stat` |
| `Features` | inline data (the inode's bytes, small directories, long links) and that debugfs agrees the inodes are inline; device nodes in the old and the new encoding, a fifo, a socket; symbolic links of 1 to 4000 bytes; names of 255 bytes; **unwritten extents read as zeros even where the volume holds other bytes**; **a hand-made extent tree of five levels** (found; its nodes and its inode get the checksums the volume verifies), of six, with a wrong depth in a node, and with a loop (errors) |
| `Checksums` | `metadata_csum` verified ("Hostile volumes", F11): one byte changed where it means nothing, the checksum left as it was, in the superblock, a group descriptor and the journal's superblock (no read-write mount, with the reason; read only works), an inode, a directory block and an extent block (`EIO`; on a read-write mount the next change marks the volume), a hash-tree root (the reader gives the tree up and still finds the names; the writer's insert answers `EIO`), an attribute block (`EIO`; freeing its file marks the volume), a block bitmap (the first allocation in its group answers `EIO` and marks the volume) |
| `Hostile` | 26 damaged superblock fields, refusals with a reason, a volume cut short, group descriptors, 14 inode fields of a file and of the root (28 cases), directory blocks, a zeroed directory block, a directory that names its parent as a child, symbolic links with wrong sizes: an error or a partial listing, never a crash |
| `Fuzz` | thousands of random mutations of whole volumes (bit flips, bytes and fields set to extremes, copies, rare truncation), three quarters of them in the used part of the metadata blocks that a walk of the intact volume read, on ten volumes (ext2, ext3, ext4 with 1 KiB and 4 KiB blocks, inline data, `meta_bg`, no `filetype`, and directories of 6000 entries on ext4 with 1 KiB and 64 KiB blocks and on ext2 with block maps), each opened and walked with every file read and every name looked up, under AddressSanitizer and UBSan, 20 s limit per case |
| `Source` | the sources mention no way to write |
| `Hashed` | the six directory hashes against `debugfs dx_hash` (three seeds, 170 names, hash and minor hash); six volumes whose trees were rebuilt by `e2fsck -D` with each hash and signedness (`hash_legacy` ... `hash_tea_u`: 3000 names, 1 KiB blocks, two levels): the root says the version, every name is found through the tree with no fallback, absent names are not found; five kinds of damage to a tree (info length, count, depth, an interior node's limit, a child outside the directory): one log line, every name still found; the 100 000-entry measurement |
| `Journal` | the replay in memory equals what `e2fsck -fy` recovered, for journals with 8-, 10-, 12-, 14- and 16-byte tags (ext3 and ext4, no checksums, v2, v3): an escaped copy, a revoked block, an uncommitted transaction; `--noreplay` is the disk; a damaged journal superblock, an unknown feature and fast commits leave the volume as on disk with the reason |
| `Xattrs` | every attribute of every file of `ext4_xattr` (256-byte inodes: in the inode and in blocks, 40 on one file, a directory's) and `ext4_xattr_128` (128-byte inodes: all in blocks) equals what Linux's `getxattr` gave for the source tree, plus what debugfs set (`trusted.*`, `security.*`); the two ACLs entry by entry in the attribute format; no ACL is `ENODATA` |

The fuzz reads every attribute of every file and converts every ACL it finds; a mutated superblock that says `needs_recovery` runs the replay on whatever the journal then holds.

QEMU (`python tools/qemu-slot.py --slots 3 -- python tests/run_all.py ext4_`): `tests/case_ext4.py`.

| Test | Covers |
|------|--------|
| `ext4_mount_read_walk_and_refuse_every_write` | the mount policy leaves the disk alone; `lsblk` and `/proc/blkfs` name the filesystems; `mount -o rw` of the ext3 volume (block maps; until phase 3b it was the ext4 one, journaled) and unknown options are refused with a reason in the log; a walk with `find`, `md5sum` and `readlink` equals the source tree (type, mode, owner, size, time, md5, hard links, links); users' permissions are the inodes' (`su`); `df`; thirteen kinds of write fail with `Read-only file system`; busy while inside; `umount`; ext2 (block maps), ext3, inline data and `meta_bg` volumes the same way; after five mounts, walks and unmounts `/proc/kstats` shows no vnode or open file left, the heap no larger than before (the caches are freed with the volume) and no new warning; every image unchanged |
| `ext4_on_ahci_nvme_and_virtio_with_partition_tables` | SATA, NVMe and virtio; whole disks, an MBR partition of type 83 and a GPT one; an EFI-typed partition and a Linux-typed one full of garbage are not named; a partition cannot be mounted with its disk |
| `ext4_on_disks_with_4096_byte_sectors` | a virtio-blk disk and an NVMe namespace with 4096-byte sectors (`logical_block_size=4096`; the partition tables are built with 4096-byte sectors too): a whole disk with a volume of 4 KiB blocks, a GPT partition with a volume of 1 KiB blocks (a Linux kernel would not mount that, but every metadata read of this reader is then ragged against the sectors), an ext3 volume in an NVMe partition; `/proc/partitions` says 4096, `lsblk` names the volumes, each is walked and compared with its source tree, no warning, nothing left behind, images unchanged |
| `ext4_a_directory_of_twenty_thousand_files_and_a_big_file` | `ls` and `ls -l` of 20 000 entries, every name compared with the source tree (sorted, md5), the files with content read back, a name that is not there is not found, `stat`; a file of 100 MB read with `dd`, `cat` and `md5sum`; the numbers are printed (the volume is unchanged afterwards) |
| `ext4_damaged_volumes_do_not_hurt_the_kernel` | a broken superblock, root inode, inode table pointer, directory block and extent tree, a volume cut in half, six random ones: refused with a reason or listed with `EIO`; no warning in the log, the shell answers, a good volume mounts afterwards |
| `ext4_mount_options_encrypted_files_and_a_volume_that_needs_recovery` | the words of a Linux `fstab`; `nosuid`; the log lines for `needs_recovery` and an error flag; an encrypted file answers `ENOKEY`, its hard link too, the rest reads; the three names of the driver |
| `ext4_linux_root_on_a_disk` | the Linux root on an ext4 volume: see "A Linux root on a disk" |
| `ext4_hash_trees_journal_replay_and_attributes` | a directory of 3000 names under the unsigned half-MD4 tree walked and compared (every name looked up through the tree), no log line about a tree; a volume that needs recovery with three committed transactions and one uncommitted (debugfs, checksums v3): the log line counts them, the changed file reads as the journal has it, the revoked and the uncommitted block as on disk, `-o noload` the disk; `xattrprobe` (tests/host/xattrprobe.c, a static Linux program) through `linux`: values, sizes, ACLs in the attribute format, `ENODATA`, `EOPNOTSUPP`, `ERANGE`, `EINVAL`, a symbolic link with `lgetxattr` and followed, listings, `trusted.*` hidden from an ordinary user, /proc's `EOPNOTSUPP`; images unchanged |

### What was verified only against my own reading and `mke2fs`

The generator (`mke2fs`, `debugfs`), the manifest and the driver are three different programs, but the driver and the host test were written by one hand from one document, and `mke2fs` is the only writer that was used. What could hide a shared misreading, or something no test volume has:

* **A volume written by a real Linux kernel**: one was read, see "Checked against a volume that a real Linux wrote" below (the root file system of this PC's WSL: 69 231 entries of `/usr` and more, no difference). Not read: a stick that a Linux machine unplugged dirty (the journal holding transactions that were never written to their place), `bigalloc`
  clusters shared by several files, `inline_data` in transition, an `orphan_file` with entries, `casefold` directories, real encrypted files (only the flag was set by hand).
* **`statfs`.** The free counts are the sums of the group descriptors (what ext4 itself does when it mounts), the total is the block count minus `s_overhead_clusters`: the test compares them with `dumpe2fs`, not with what a Linux `df` prints for the same volume.
* **The record length of 64 KiB blocks** (0 or 65535 for a whole block, the top bits in the low two bits otherwise) and **the device number encodings** were checked on what `mke2fs` and `debugfs` write; the 64 KiB encoding of a record between 65 533 and 65 535 bytes cannot occur in a block with a name in it.
* **`INODE_UNINIT` and `BLOCK_UNINIT`** are never looked at, so an inode that a directory entry names in a group whose flag says "unused" is read from the table as it is (a damaged volume case; `e2fsck` would object).
* **Sector sizes.** The byte-granular read path (a 1 KiB superblock inside one 4096-byte sector; a read that starts or ends inside a sector goes through a bounce buffer) runs in QEMU on emulated disks with 4096-byte sectors (`ext4_on_disks_with_4096_byte_sectors`: virtio-blk and NVMe, whole disk and GPT partition), not on a real 4Kn disk or stick.
* **Names.** A name is bytes; invalid UTF-8 is passed on as it is, and a name with a slash or a NUL is left out of listings (counted, logged once).
* **Hardware.** Nothing of this ran on the Dell or on a real stick.

### Checked against a volume that a real Linux wrote

`tests/host/ext4real.py` reads a volume that an operating system has been using, with the parser (the host build, under the sanitizers), and compares every entry with what that operating system says about the mounted tree. On 2026-11-17 it was run, as root and read only, on the **root
file system of this PC's WSL Ubuntu** (`/dev/sdd`: 1 TiB, 8192 block groups, 67 million inodes of 256 bytes, 4 KiB blocks, written for months by a Linux 6.18 kernel; features `has_journal ext_attr resize_inode dir_index orphan_file filetype needs_recovery extent 64bit flex_bg metadata_csum_seed sparse_super
large_file huge_file dir_nlink extra_isize metadata_csum orphan_present`; it is mounted, so the journal holds transactions): `wsl.exe -u root -e python3 tests/host/ext4real.py /dev/sdd /usr`.

* `/usr`: 69 231 entries (5 386 directories, 53 513 files, 10 332 symbolic links), `/home`: 114 343 entries (3 904 directories, 110 407 files, 45 links, a socket), `/var` (3 655), `/etc` (1 368), `/root`: some 189 000 entries in all. Kind, mode, owner, inode number, link count, size, time of modification,
  **the crc32 of every file's content** (files up to 64 MiB; 17 bigger ones by size and time) and the target of every link agree with the mounted tree, and the parser lists nothing the tree does not have. `/usr` took 11 s and `/home` 92 s under AddressSanitizer. Several of the directories are hashed (`/usr/include`,
  `/usr/lib/x86_64-linux-gnu` and `/usr/share/doc` have the index flag, which the parser ignores).
* The only differences are honest ones: four files that were being written at that moment (`/var/log/syslog`, `kern.log`, the journal, the clock file: the disk lags the cache), and the 6 158 entries below `/usr/lib/modules`, which is an overlay of another volume mounted there.

This is the only volume that `mke2fs` did not make that was read. It covers what a long-lived 4 KiB-block ext4 holds (a kernel's allocation of extents, hashed directories, `metadata_csum`, an orphan file, security attributes in the inodes, a mounted volume whose journal holds transactions). It does not cover the cases listed above.

### Trying it on a real Linux stick (the lead's, read only)

Nothing below writes to the stick. On a Linux machine: `mkfs.ext4 -L LINUXSTICK /dev/sdX1`, mount it, copy a directory tree with links, a file of a few hundred MB, a directory with thousands of files, `sync`, `umount`, and `sha256sum` a few files. On the Dell:

```
lsblk                                                    # FSTYPE ext4, LABEL LINUXSTICK for the stick's partition
cat /proc/blkfs ; dmesg | grep -E "blk: sd.* holds|ext4"
sudo mkdir -p /mnt/stick
sudo mount -t ext4 -o ro,nosuid /dev/sdb1 /mnt/stick   # dmesg: "ext4: sdb1 mounted on /mnt/stick, N MiB, 4096-byte blocks, label 'LINUXSTICK', ext4 (...), read-only"
ls -l /mnt/stick ; find /mnt/stick | wc -l ; sha256sum /mnt/stick/<file> /tmp/<same file copied from the stick>
dd if=/mnt/stick/<big file> of=/dev/null bs=1M           # the throughput of the stick
sudo umount /mnt/stick
```

A stick that was pulled from the Linux machine without `umount` shows the `needs journal recovery` line; that is the expected message, and what is shown is the disk as it is. If `mount` fails, the reason is in `dmesg` (`ext4: sdb1 is not a mountable ext2/3/4 volume: ...`): send it with `sudo dd if=/dev/sdb1 bs=1024 skip=1 count=1 | xxd | head -20`. Reading a stick through the Dell's USB controller is the USB driver's business ([USB.md](USB.md)), not this one's.

## State (2026-11-17, branch `agent/ext4-ro`)

**Done and tested:** the parser (superblock revisions 0 and 1, 1 KiB to 64 KiB blocks, 32- and 64-byte descriptors, `flex_bg`, `meta_bg`, `sparse_super2`, `bigalloc`, block maps, extents, inline data, directories, links, special files, times, `statfs`), the three filesystem types, `mount`
(read only; `rw` refused; `nosuid`), the block layer's filesystem name and `/proc/blkfs`, the `FSTYPE` column of `lsblk`, the Linux root on a disk, the name index of big directories, the host tool, the image generator, the host suite (26 tests, 5 to 8 minutes, a fuzz of 15 500 cases in it: 13 894 volumes mounted, 1 606 refused, 24.6 million entries walked, none of the cases crashes or
hangs; and a one-off of 132 500 more: 53 runs of 2 500 cases on nine of the volumes, seeds 21 to 23, 3 or 12 mutations per case, 111 967 mounted and 20 533 refused, the slowest case 472 ms, no crash), the seven QEMU tests (all pass; on 2026-11-17 after
the merge of `main` at `f4629f6`, which changed how a Linux program gets its personality, `ext4_linux_root_on_a_disk` still passes).

**Files** (all new unless it says changed): `kernel/fs/ext4.c`, `ext4_core.c`, `ext4_priv.h`, `kernel/include/ext4.h`, `tests/host/ext4tool.c`, `ext4img.py`, `test_ext4.py`, `tests/case_ext4.py`, this page. **Changed, outside the files this driver owns, each by a few lines:** `kernel/fs/vfs.c` (the table of
filesystem types grew from 8 to 16 entries: ext2, ext3 and ext4 would have been the 8th, 9th and 10th), `kernel/include/blk.h` and `kernel/drivers/blk.c` (`BlockDev.fstype` and `fslabel`, the probe of two sectors, `/proc/blkfs`), `user/bin/kappabox/hw.c` (`lsblk`: the FSTYPE column),
`user/bin/kappabox/linux.c` (`linuxroot -d` refuses on a volume), the manual pages `mount.pw`, `lsblk.pw`, `linuxroot.pw`, and the documents `COMPAT.md`, `ROADMAP.md` and `STATUS.md`.

**Not done:** anything on real hardware; a stick or disk written by a real Linux (see "What was verified only against my own reading and `mke2fs`"); the C library has no text for `ENXIO` and `ENOKEY` (`cat` of a device node on a disk prints "Unknown error"); a symbolic link of 1024 bytes or more is cut at 1023 by the
VFS's resolution buffer (`PATH_MAX`), so that it cannot be followed, though `readlink` with a larger buffer and the parser read it whole; `st_blocks` is the size rounded up to 512 bytes, not the blocks the inode holds (the VFS computes it from the size).

**Next, in order of value:** (1) try a real Linux stick on the Dell with the plan above; (2) make a volume with Python's library and gcc for the Linux root (L3) and see how it behaves with a few hundred MB: the cache sizes and the read-ahead were chosen for the 15 MB root; (3) read-only replay of the journal in memory (a volume that needs recovery would show
what Linux would show), then extended attributes and ACLs for `ls -l`'s `+` and `getfacl`. (3) was done in the second round, below.

## State (2026-11-30, branch `agent/ext4-2`, the second round)

**Done and tested:** hash-tree lookups (the six hashes against `debugfs dx_hash`, trees of every hash and signedness rebuilt by `e2fsck -D`, two levels, the continuation bit, five kinds of damage falling back with one log line); the journal replayed in memory (descriptor, commit and
revoke blocks, tags of 8, 12, 14 and 16 bytes, checksums v1, v2 and v3, the escape flag, an uncommitted transaction; the result equals `e2fsck -fy`'s on five journals; `noload`); extended attributes in the inode and in blocks, `ea_inode` values (not tested: no image has one), POSIX ACLs
converted to the attribute format (equal to Linux's `getxattr` of the source tree); the six Linux calls with the errors of xattr(7). Host groups `Hashed`, `Journal`, `Xattrs`; QEMU `ext4_hash_trees_journal_replay_and_attributes`. On 2026-11-30 at 01:06 the seven QEMU tests
`ext4_mount_read_walk_and_refuse_every_write`, `ext4_on_ahci_nvme_and_virtio_with_partition_tables`, `ext4_on_disks_with_4096_byte_sectors`, `ext4_a_directory_of_twenty_thousand_files_and_a_big_file`, `ext4_damaged_volumes_do_not_hurt_the_kernel`,
`ext4_mount_options_encrypted_files_and_a_volume_that_needs_recovery` and the new one passed (`ext4_linux_root_on_a_disk` was not run in this round). The host groups but `Generator`, `Geometry` and the 5 GiB file (they need the 6 GiB images) passed at
01:11: 28 tests in 293 s, a fuzz of 5733 cases (400 per volume) on 15 volumes, the two-level tree, the attribute volumes and a journal with transactions among them (its blocks damaged too): no crash, no hang, no sanitizer report, the slowest case 148 ms.

**Files** of the second round: `kernel/fs/ext4_core.c`, `ext4_priv.h`, `ext4.c`, `kernel/include/ext4.h` (the attribute calls of the glue), `kernel/linux/fsops.c` (the six calls), `tests/host/ext4tool.c` (`dxhash`, `dxinfo`, `journal`, `xattrs`, `getxattr`, `acl`, `--noreplay`; `lookups`
prints the first lookup apart), `ext4img.py` (the profiles `hash_*`, `ext4_dir100k`, `ext4_xattr`, `ext4_xattr_128`; `add_transactions`, `build_probe`), `test_ext4.py`, `xattrprobe.c`, `tests/case_ext4.py`, this page. **Outside them, by a line each:** `kernel/linux/syscall.c` (the six table entries
point to the new calls instead of `lnx_noxattr`) and `kernel/linux/calls.h` (their declarations).

**Not done:** ACLs in permission checks (see the decision above; needs a `VNodeOps` operation in vfs.c); `setxattr`/`removexattr` (`ENOTSUP`; a read-only volume would answer `EROFS` on Linux); fast commits; a wrapped log and async commits were not tested; the replay's superblock is the disk's;
a journal left by a real kernel was not read; the hash of `casefold` directories; native attribute calls (numbers 86 and 87 stay free).

## State (2026-11-30, branch `agent/ext4-write`, phase 3a: writing without a journal)

**Done and tested:** see "Writing". The writer (`ext4_write.c`), read-write mounts in the glue (with the flusher), and in the reader: one `Ext4File` per inode (a registry with references), a cache that writes its dirty blocks back, and
the lookup of ".." in a hashed directory (it went through the tree, which does not index "." and "..", and was not found: `cd ..` inside a hashed directory of a mounted volume failed; it now reads block 0). Host: the `Write` group
(20 tests) and `Source`; QEMU: the five `ext4_write_*` tests; the earlier host groups and QEMU tests still pass: every test of `test_ext4.py` (54, 410 s) on the final code, all 13 `ext4_` QEMU tests together on the final
kernel (16:38), and the whole host suite (46 files) at 14:22 (later changes touched only the ext4 driver and its tests; of the host tests only `test_ext4.py`
builds the driver).

**The longest randomized runs** (by hand, `python3 tests/host/ext4ops.py build/host-ext4/ext4tool DIR --steps N --seed S --block B --round R --size MB`): **100 063 operations** on 4 KiB blocks
(seed 103, a 2 GiB volume, 20 rounds of 5000; at the end 10 818 names of files, 5529 directories, 2336 symbolic links; 650 s), 30 060 on 4 KiB blocks (seed 101, 12 rounds of 2500, 116 s; the code before the link-count fix, the others
the final code) and 20 039 on 1 KiB blocks (seed 102, 10 rounds
of 2000, 60 s): every answer the one Linux gave, and after every round `e2fsck -fn` silent and debugfs equal to the model. Besides: 70 000 operations in the `large_dir` run, 200 crash cuts, 5000 damaged volumes.

**Files:** `kernel/fs/ext4_write.c` (new), `ext4_core.c`, `ext4_priv.h`, `ext4.c`; `tests/host/ext4ops.py` (new), `ext4ops_run.c` (new), `ext4tool.c` (`--rw`, `ops`, `rwcheck`, `--cut`, `wfuzz`), `ext4img.py` (the profile
`w_ext4`), `test_ext4.py`; `tests/case_ext4.py`; this page and the last section of UNIFIED_ROOT.md. Nothing outside them.

**For the lead:** the manual page `initrd/ScarletDevilMansion/share/patchouli/8/mount.pw` still says the ext4 driver never writes and refuses `rw`. A proposal for its line 10, in place of "and never writes ... "Read-only file
system"": "`mount -t ext4 -o ro /dev/sdb1 /mnt` mounts one read-only (also the default); root's `-o rw` writes a volume without a journal whose every feature the driver writes (what `mkfs.ext4 -O ^has_journal` makes) on a
device the kernel lets write, and refuses any other with the reason in the kernel log. Without a journal a crash costs a check: from a change to the next sync (`sync`, `umount`, the shutdown, or the driver itself a few seconds
later) the volume says it is in use, and after a crash it mounts only read-only until `e2fsck -fy` has repaired it." For line 22: "`ro` (the default), `rw` (see above), ...", and "the journal is never replayed anyway" is
stale since the second round (`noload` now skips the replay in memory). The Linux personality's `fsync` and `fdatasync` answer 0 without calling the file system (`kernel/linux/syscall.c`: `lnx_zero`): a few lines would call
`VNodeOps.sync` (ext4's syncs the volume, FAT's its file).

**Answers of the VFS that differ from Linux** (`kernel/fs/vfs.c`, not the driver; found by the first run of `ext4_write_randomized_through_system_calls`, where 4089 of 4104 answers were Linux's and these
were the other 15; the test accepts exactly these two, `ext4ops.vfs_difference`): `open` with `O_CREAT|O_EXCL` of a name that is a symbolic link follows the link (`vfs_open_root` looks the path up following a final link;
Linux answers `EEXIST` without following it, so here a link whose target cannot be looked up gives that lookup's error: `ENAMETOOLONG` for a link to a 497-byte name); and `link` with a directory as the source answers `EPERM`
before it looks at the new name (`vfs_link`; Linux says `EEXIST` or `ENOENT` first where they apply). Two small changes: look up without following the last link when `O_CREAT` and `O_EXCL` are both set, and do the
`exists_check` of the new name before the directory test in `vfs_link`; then `vfs_difference` can go. A third difference came with a longer run (15 000 operations): `PATH_MAX` is 1024 bytes here
(`kernel/include/vfs.h`), 4096 on Linux, so a path between the two answers `ENAMETOOLONG` (the run had moved a deep tree under a long name, and every later operation inside it failed where Linux's worked). The
guest's operations now keep their paths under 1000 bytes (`Gen(max_path=...)`, `GUEST_MAX_PATH`); a Linux program with deep trees (a `cp -a` of a source tree with long names) can meet the limit, a decision for the lead.
**Since 2026-12-08 `PATH_MAX` is 4096, as on Linux** (the path buffers left the kernel stack: `vfs_conformance_long_paths_and_linkat`), so that difference is gone; `GUEST_MAX_PATH`
can rise towards 4096 less the guest's mount point once the Linux side's base path is accounted for too (not done yet).

## State (2026-12-01, branch `agent/ext4-journal`, phase 3b: the journal)

**Done and tested:** see "The journal, written". `kernel/fs/ext4_journal.c` (new): the journal's checks, the running transaction's table, the busy list, the commit with its checkpoint, the replay written to
the disk; `ext4_write.c`: journaled volumes accepted (`has_journal`, `needs_recovery`), dirty slots handed to the transaction instead of the disk, freed blocks kept back until the commit, the orphan list (added
at the loss of the last name of an open inode, removed at its release, processed at the read-write mount), `needs_recovery` set at the mount and cleared at the unmount, the superblock in every transaction;
`ext4_core.c`: the cache takes a block back from the transaction, the replay's last sequence number; `ext4.c`: the mount's log of a replay, the commits in the unmount's line, `fsync` through the flusher's
own sync; **the Linux personality's `fsync` and `fdatasync`** (`kernel/linux/fsops.c`: `lnx_fsync`, declared in `calls.h`, the two entries of `syscall.c`'s table).

**Files:** `kernel/fs/ext4_journal.c` (new), `ext4_write.c`, `ext4_core.c`, `ext4_priv.h`, `ext4.c`; `kernel/linux/fsops.c`, `calls.h`, `syscall.c` (the fsync and fdatasync entries only); `tests/host/ext4ops.py`
(`journal_cuts`, `--jcuts`, `--mkfs` for the guest), `ext4tool.c` (`EXT4TOOL_TRACE`, `EXT4TOOL_JCAP`), `test_ext4.py` (`JournalWrite`; the refusal test takes journaled volumes now); `tests/case_ext4.py` (three
`ext4_journal_*` tests; the native-tools test's refused journal is one with asynchronous commits); this page and UNIFIED_ROOT.md's "State: phase 3b".

**For the lead:** `kernel/linux/syscall.c`'s line with the fsync entries also holds `[LNX_flock]` (apt-recon's): only the two fsync entries changed. The mount manual page (`mount.pw`) still says ext4 never
writes (see phase 3a's State for the proposed text; journaled volumes are written too now). The three VFS differences of phase 3a's State are unchanged (not this agent's files).

**The review's findings** (merged from `agent/review-ext4` at the lead's request: `docs/reviews/2026-12-01-ext4.md`, `tests/host/ext4review.c`, `tests/host/test_ext4_review.py`,
`tests/case_ext4_review.py`): fixed as "Errors in the middle of an operation" says (F1 to F6, F8 to F13, F15); the review's tool now builds `ext4_journal.c` too (a fourth part); its 15 host tests
pass. F7, F14 and F16 are the VFS's and the Linux personality's: `review_ext4_two_appenders_keep_every_line` (QEMU) still fails until vfs-conformance changes `vfs_write`.
`review_ext4_an_idle_volume_is_left_alone` now counts the device writes of the idle window itself (QEMU's block statistics) instead of comparing the unmount totals, which also count the rounds of
changes a removed file held open brings (10 writes plainly, 20 held open, none of them while idle); it passes.

**Run on the final code (2026-12-01, the kernel of 15:09):** QEMU: all 17 `ext4_` tests and `review_ext4_an_idle_volume_is_left_alone`, 18 tests, 0 failed (`python tools/qemu-slot.py --slots 3 -- python tests/run_all.py
"ext4_,=review_ext4_an_idle_volume_is_left_alone"`; at 13:50, before the journal's last fixes, the same 18 passed too). `ext4_mount_read_walk_and_refuse_every_write` had failed since the journal came:
it required `mount -o rw` of its journaled volume to be refused, and a failed run then left that cached image with `needs_recovery` set; it now asks the refusal of the ext3 volume, and the
image is made anew. Host, after the journal's last fixes (15:10): `test_ext4_review.py` 15 of 15; `test_ext4.py` 61 of 61 (1052 s); the review's sweeps as in the table of "Errors in
the middle of an operation" (the journaled one on this code, the others on volumes without a journal, which the journal's fixes do not reach).

## State (2026-12-08, branch `agent/ext4-lazy`: lazy checkpointing, fsync of one file, a stop point for tests)

**Done:** see "Lazy checkpointing, fsync of one file, and a stop point for tests". `kernel/fs/ext4_journal.c`: commits into the log only, the checkpoint table (read by `e4_bget` before the disk), the
checkpoint (full log, 4096 blocks, 30 s of quiet, `sync(2)`, the unmount), the second busy list, the raw path of `e4j_abort` (the log to its places before the error mark), the test stop point; `ext4_write.c`:
`ext4_fsync` (per file: `mtid`/`dtid`), a flush left out when nothing was written since the last one, frees tell the journal (`e4j_forget`), the unmount checkpoints before it clears needs_recovery; `ext4_core.c`:
the cache's second source; `ext4.c`: `VNodeOps.sync`/`datasync` per file, `ext4.stopcommit`, the flusher's idle checkpoint, `sync(2)` checkpoints, the unmount line counts checkpoints; the replay at the mount
takes the log's superblock (its orphan list).

**Files:** `kernel/fs/ext4_journal.c`, `ext4_write.c`, `ext4_core.c`, `ext4_priv.h`, `ext4.c`; the fsync entries: `kernel/linux/fsops.c` (`lnx_fdatasync`), `calls.h`, `syscall.c` (the fdatasync entry);
**one line outside them:** `kernel/include/vfs.h` (`VNodeOps.datasync`, optional); tests: `tests/host/ext4tool.c` (ops `fsync`, `fdatasync`, `fsyncp`, `checkpoint`; the run's flushes, commits and
checkpoints; `EXT4TOOL_NOCBUSY`), `tests/host/test_ext4.py` (three new `JournalWrite` tests; the escape and orphan tests follow the lazy log), `tests/case_ext4_dpkg.py` (new: the measurement),
`tests/case_ext4.py` (the unmount line), `tests/case_phase4.py` (the power cut uses the stop point; `guest(words=...)`).

**The review of 2026-12-08** (F4, F5, F10, F11: "Hostile volumes"), fixed before the rest as the lead asked: `agent/review-phase4` merged once (its fuzzer `tests/host/ext4fuzz.c`, `test_ext4_fuzz.py`, `case_review_phase4.py`, the review); every record length checked where the writer walks a directory block; the superblock the replay will leave and its orphan list checked before anything is written, and taken by the replay; `metadata_csum` verified per structure (`ext4_core.c`: `e4_ino_csum_ok`, `e4_ext_csum_ok`, `e4_dirblk_csum_ok`, the hash-tree tails, `e4_xattr_csum_ok`, `e4_gd_csum_ok`, the superblock at the open; `ext4_write.c`: the bitmaps, the read-write check, the volume marked at the writer's next call or by the flusher; `ext4_journal.c`: the journal's superblock and inode). The fuzzer's four expected failures are ordinary tests; `Checksums` is new.

**Measured:** `ext4dpkg_fsync_costs_of_dpkg_and_apt` (QEMU block statistics, medians of three rounds), before (main) and after (the final code, 15:58): `dpkg -i` 329 writes and 105 flushes, then 131 and 50; `apt-get install` 408 and 107, then 213 and 54; `apt-get purge` 885 and 252, then 392 and 126 (the table in "Lazy checkpointing": an earlier "after" of 14:16 lacked the fsync of a file opened afresh and counted too few; the seconds are rough on this busy PC and did not fall).

**Tests of the final code (2026-12-08, 14:59 to 16:09):** host `test_ext4.py` 71 tests, `test_ext4_fuzz.py` 6 (its four expected failures now pass), `test_ext4_review.py` 15: all pass. QEMU (`python tools/qemu-slot.py --slots 3 -- python tests/run_all.py "ext4_,phase4_,=review_ext4_an_idle_volume_is_left_alone,ext4dpkg_,review_phase4_damaged_volumes_at_boot"`): 24 of 24 pass on the final kernel. The power cut froze after transaction 6, the cut copy was clean after e2fsck's replay, the next start replayed 4 transactions of 26 blocks; `review_phase4_damaged_volumes_at_boot` now leaves the volume with "its journal holds a superblock of another shape (its byte 0x28 differs)" and "its orphan list is damaged at inode 25" before anything is written.

**Not done:** revoke records (not needed: the second busy list); a checkpoint in the background while the volume is in use (it runs in the caller that needs room, or in the flusher after 30 s of quiet);
`sync_file_range` stays a hint; a Linux kernel mounting a volume whose log holds several transactions (e2fsprogs replays them in every test); `gdt_csum` (the crc16
of volumes without `metadata_csum`) is not verified; a superblock that fails its checksum still mounts read only here, where Linux refuses it.
