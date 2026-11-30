# ext2, ext3 and ext4 (read only), and a Linux root on a disk

Linux disks and Linux-formatted sticks are ext4. TouhouOS read FAT (its own volume) and NTFS (the Windows partition of the Dell, [NTFS.md](NTFS.md)) and nothing else, so a Linux disk was a closed box, and the Linux root of the
compatibility work ([COMPAT.md](COMPAT.md), "The Linux root") lived in RAM, where Python's library and gcc with its headers (a few hundred MB) do not fit. This page describes the driver that reads **ext2, ext3 and ext4**
volumes: what exists, how it is built, what was checked against what. It never writes: there is no write path of any kind in the code, and none will be added.

```
 user space    mount -t ext4 -o ro /dev/vdb1 /linux        linux /bin/ls /     ls  cat  cp  sha256sum  lsblk (FSTYPE)
 --------------------------------------------------------------------------------------------------------------------------
 VFS           kernel/fs/ext4.c       types "ext2", "ext3", "ext4" (one driver, three names): mount options, one vnode per inode, lookup/readdir/read/readlink,
                                      statfs; every operation that would write answers EROFS
 parser        kernel/fs/ext4_core.c  superblock, group descriptors, inodes, extent trees and block maps, directories, inline data, symbolic links;  ext4_priv.h  ceilings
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
| `ro` | accepted (the mount is read only whatever is given); **`rw` is refused** with `EROFS` and a log line |
| `nosuid` | really honoured here: the set-user-id and set-group-id bits of every file read as 0 (a stick from somewhere else need not be trusted with them) |
| `noload`, `norecovery` | the journal of a volume that needs recovery is not replayed: the disk is shown as it is |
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
  * a volume that **needs recovery**: the committed transactions of its journal are **replayed in memory** (see "The journal"), the disk untouched; `-o noload` shows the disk as it is;
  * **extended attributes** (in the inode and in an attribute block, shared or not; values in their own inode with `ea_inode`) and **POSIX ACLs**, for the Linux personality's `getxattr`, `lgetxattr`, `fgetxattr`, `listxattr`, `llistxattr`, `flistxattr`
    (see "Extended attributes and ACLs"; the ACLs are shown, not enforced);
  * symbolic links (fast, in the inode; slow, in a block or by extents; inline), device, fifo and socket inodes (listed with the right mode and `st_rdev`, content operations answer `ENXIO`), hard links (one vnode per inode),
    `large_file` and `huge_file` (files over 2 GiB and 4 GiB, sparse, 48-bit block counts), times with the extra epoch and nanosecond bits (`extra_isize`), 32-bit user and group ids (the high halves), `dir_nlink`, `statfs`;
  * a journal this driver cannot replay (fast commits, unknown journal features, a damaged journal superblock) leaves the volume as it is on disk, with a log line that says why and what that can mean.
* **Accepted and ignored** (safe for a reader): quotas, project ids, `metadata_csum` and every other checksum of the volume's metadata (**nothing is verified** but the journal's own checksums, and nothing that a checksum would have protected is trusted: see the safety rules),
  `mmp`, `ea_inode`, `csum_seed`, `casefold` (names are looked up byte for byte), `verity`, `sparse_super`, `resize_inode` (the reserved descriptor blocks), `uninit_bg`/`gdt_csum` and the `INODE_UNINIT`/`BLOCK_UNINIT` group flags
  (a reader never looks at the bitmaps), every other *compat* and *ro_compat* bit, including ones that do not exist yet: the mount is read only, so a feature that only matters to a writer cannot hurt.
* **Refused with an error, never a crash:** an *incompat* feature this driver does not know (`compression`, `dirdata`, an external journal device `journal_dev`, bits that did not exist when this was written: the mount fails with `EINVAL` and the log names them);
  a volume whose geometry does not add up (see below); an **encrypted** inode (`encrypt`: the file, directory or link answers `ENOKEY` for its content; it can be `stat`ed and named by its (encrypted) entry, nothing more);
  a name that contains `/` or a NUL (not listed; the first is logged); an inode of a reserved number (3 to 10 and 1: the journal, the resize inode, ...) reached through a directory entry (`EIO`, as for any corrupt volume).
* **Not done, and out of scope:** writing of any kind (the journal replay is in memory only), verifying the checksums of the volume's metadata, enforcing ACLs in permission checks (see "Extended attributes and ACLs"), changing attributes (`setxattr`
  and `removexattr` answer "not supported"), fast-commit replay, the hash of `casefold` directories (they are searched block by block), quotas, encryption, compression, external journals, `sb=` (a backup superblock), `-o rw`, mounting at boot, `fsck`.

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

A volume whose last user did not unmount it (`needs_recovery`) has committed transactions in its journal that may not have reached their places. The mount now **replays them in memory**: a table of volume block -> the journal block that holds its newest committed copy is built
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
* **The superblock itself** is read from the disk, not from the journal: its free counts (what `df` shows) can lag behind the replayed group descriptors' sums only in the way they always do; an online resize that the journal holds is not seen.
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

## Safety rules

* **Read only for ever.** The vnode operations are lookup, readdir, read and readlink; create, mkdir, unlink, rename, write, truncate, chmod, chown and the time setters exist only as stubs that return `EROFS`. The parser's device interface is a read callback and nothing else.
  `tests/host/test_ext4.py::Source::test_the_source_has_no_way_to_write` fails if the sources mention `blk_write`, `blk_flush`, a write method or `fwrite`, and the QEMU test compares the checksum of the image after the guest has gone.
  Files keep their real modes (a file with mode 0644 owned by root cannot be opened for writing by an ordinary user), but **root can open anything**: the VFS does not look at a read-only mount when a file is opened, so root's `echo x > file` opens and every write fails with `Read-only file system`.
* **The volume is not trusted.** Every length, block number, extent, count and inode number that comes from the disk is checked before it is used: the geometry of the superblock (block size, group sizes, inode size, counts against each other and against the size of the device),
  the place of every descriptor and inode table, every extent and every block pointer (inside the volume), the extent tree (magic, entry counts against the node's size, depth strictly decreasing, at most 5 levels), directory entries (record length, name length, inode number),
  inline data (against the inode), sizes (a file larger than the format can address is `EIO`). Loops end in `EIO`: a directory walk makes progress on every step, an extent tree cannot loop because the depth decreases, an indirect block chain has three levels at most.
  Nothing recurses on volume data. Memory has fixed ceilings (a 1 MiB cache of metadata blocks, a 64 KiB read-ahead window per open file, the inline data of one inode, and for a directory of 128 KiB or more a name index of at most 8 MiB, freed with the vnode). A damaged file or directory gives `EIO` for that object; the volume stays mounted.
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

Host (`python tools/hosttest.py discover -s tests/host -p "test_ext4.py"`, needs gcc, mke2fs, debugfs, e2fsck, all in WSL's Ubuntu; 5 to 8 minutes depending on the load of the PC; `-k Fuzz` runs one group, `TOUHOU_EXT4_FUZZ=N` sets the fuzz cases per image):

| Group | What it shows |
|-------|---------------|
| `Generator` | `e2fsck -fn` calls every image the generator makes clean (a check of the generator); the crc of a run of zeros against zlib |
| `Walk` | **the walk equals the source tree**: type, mode, uid, gid, size, link count, content crc and link target of every file of ext2 (1 KiB blocks, block maps), ext3, ext4 (1 KiB, 4 KiB, 64 KiB blocks), no journal, inline data (256- and 128-byte inodes), 255-byte names, `meta_bg` (32- and 64-byte descriptors), `bigalloc`, no `flex_bg` and the other feature mixes of `FUNCTIONAL`, with whole-file reads and with 4 KiB reads (the window); hard links share an inode; a directory of 20 000 files (linear: `mke2fs -d` makes no hash tree, the trees are the `Hashed` group's) listed, looked up by name and read; a name index test (every name found in random order, absent names not found); a file of 5 GiB with holes on ext4 and on ext2 (the triple indirect range of 4 KiB blocks); modes with set-id and sticky bits, a user id and group id above 16 bits, a time before 1970 and times with epoch and nanosecond bits; `debugfs stat` agrees on mode, owner, size, links, blocks, flags and the time stamps of every inode |
| `Geometry` | block size, counts, features, label and uuid against `dumpe2fs -h`; **the inode table, free blocks and free inodes of every block group against `dumpe2fs`** (also for `meta_bg` with 32- and 64-byte descriptors, `flex_bg`, `bigalloc` and a 5 GiB volume); `statfs` against the superblock |
| `Mapping` | the extents of a file (one extent; 1200 islands that need index blocks, two levels on 1 KiB blocks; holes) against `debugfs ex`; every mapped block of ext2 files (direct, single, double and triple indirect) against `debugfs stat` |
| `Features` | inline data (the inode's bytes, small directories, long links) and that debugfs agrees the inodes are inline; device nodes in the old and the new encoding, a fifo, a socket; symbolic links of 1 to 4000 bytes; names of 255 bytes; **unwritten extents read as zeros even where the volume holds other bytes**; **a hand-made extent tree of five levels** (found), of six, with a wrong depth in a node, and with a loop (errors) |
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
| `ext4_mount_read_walk_and_refuse_every_write` | the mount policy leaves the disk alone; `lsblk` and `/proc/blkfs` name the filesystems; `mount -o rw` and unknown options are refused with a reason in the log; a walk with `find`, `md5sum` and `readlink` equals the source tree (type, mode, owner, size, time, md5, hard links, links); users' permissions are the inodes' (`su`); `df`; thirteen kinds of write fail with `Read-only file system`; busy while inside; `umount`; ext2 (block maps), ext3, inline data and `meta_bg` volumes the same way; after five mounts, walks and unmounts `/proc/kstats` shows no vnode or open file left, the heap no larger than before (the caches are freed with the volume) and no new warning; every image unchanged |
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
