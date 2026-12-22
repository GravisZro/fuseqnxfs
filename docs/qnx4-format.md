# QNX4 filesystem on-disk format

This is the layout used by QNX 4.x / QNX Neutrino `.qfs` images.  It was
recovered from the QNX 4 disk-structure documentation inside the image and
from `<sys/fs_qnx4.h>` on the QNX 6.2.1 NC CD.

Everything is little-endian.  The block size is **512 bytes**.  **All block
numbers stored on disk are 1-based** (block 1 is the first 512-byte block of
the filesystem).

## Top-level layout

```
block 1        loader block (bootstrap)
block 2        root block / superblock
block 3..N     .bitmap blocks
...            root directory data
...            .inodes, files, free blocks
```

`block 2` is a 512-byte block containing four 64-byte inode entries:

| index | meaning |
|-------|---------|
| 0 | root directory inode (`i_fname` is `/`) |
| 1 | `.inodes` file inode |
| 2 | `.boot` file inode |
| 3 | `.altboot` file inode |

The root block is therefore both the superblock and the first block of the
inode table.

## Bitmap (`.bitmap`)

One bit per filesystem block, starting with bit 0 of byte 0 = block 1.  Bit
values are **1 = used, 0 = free**.  Unused trailing bits are set to 1.

The `.bitmap` file is a normal file whose inode is found in the root
directory.  In the 6.3.0 image it starts at block 3, is 37,907 bytes long, and
covers 303,253 blocks.

## Directory entries

A directory is just a file containing 64-byte entries.  The status byte at
offset 63 determines the entry type:

| `LINK` (0x08) | `USED` (0x01) | entry type |
|---------------|---------------|------------|
| 0 | 0 | free / unused |
| 0 | 1 | normal inode entry (short name) |
| 1 | 0 | link entry pointing into `.inodes` (long name / hard link) |
| 1 | 1 | invalid |

Other status bits: `MODIFIED` 0x02, `BUSY` 0x04, `INODE` 0x10,
`FSYS_CLEAN` 0x20, `GROWN` 0x40.

The first two entries of every directory are `.` and `..`.  They are link
entries.  `.` points at the inode location of the directory itself; `..` points
at the parent directory's inode location (for the root, both point at the root
inode).

### Inode entry (64 bytes)

Used both in the inode table and directly in a directory for short names.

| offset | size | field |
|--------|------|-------|
| 0  | 16 | `i_fname[16]` (name, not necessarily NUL-terminated) |
| 16 | 4  | `i_size` (bytes) |
| 20 | 4  | `i_first_xtnt.xtnt_blk` (1-based) |
| 24 | 4  | `i_first_xtnt.xtnt_size` (blocks) |
| 28 | 4  | `i_xblk` (1-based block of first extent block, 0 if none) |
| 32 | 4  | `i_ftime` |
| 36 | 4  | `i_mtime` |
| 40 | 4  | `i_atime` |
| 44 | 4  | `i_ctime` |
| 48 | 2  | `i_num_xtnts` (total extents, including the first) |
| 50 | 2  | `i_mode` (standard `S_IF*` + permissions) |
| 52 | 2  | `i_uid` |
| 54 | 2  | `i_gid` |
| 56 | 2  | `i_nlink` |
| 58 | 4  | `i_zero[4]` |
| 62 | 1  | `i_type` |
| 63 | 1  | `i_status` |

### Link entry (64 bytes)

| offset | size | field |
|--------|------|-------|
| 0  | 48 | `l_fname[48]` (name, truncated for names > 48) |
| 48 | 4  | `l_inode_blk` (1-based block containing the inode entry) |
| 52 | 1  | `l_inode_ndx` (index 0..7 within that block) |
| 53 | 10 | `l_spare[10]` |
| 63 | 1  | `l_status` (0x08 for a link) |

The inode location `(l_inode_blk, l_inode_ndx)` is the 1-based physical block
and the 64-byte entry index inside that block.  For normal files created by
this driver, the target is inside `.inodes`.  For the special files
`.inodes`, `.boot`, and `.altboot`, the target is one of the root-block inode
entries (block 2, indices 1..3).

## Extents

A file's data is described by a list of extents `(block, count)`.  The first
extent lives in the inode entry (`i_first_xtnt`).  If there are more than
`i_num_xtnts` extents, the inode's `i_xblk` points at an **extent block**.

An extent block is exactly 512 bytes:

| offset | size | field |
|--------|------|-------|
| 0   | 4  | `xblk_next_xblk` (1-based, 0 = end) |
| 4   | 4  | `xblk_prev_xblk` (1-based, 0 = start) |
| 8   | 1  | `xblk_num_xtnts` (0..60) |
| 9   | 3  | spare |
| 12  | 4  | `xblk_num_blocks` |
| 16  | 480 | `xblk_xtnts[60]`, each `{ uint32 block; uint32 count; }` |
| 496 | 8  | signature `"IamXblk"` + NUL |
| 504 | 8  | `xblk_first_xtnt` (redundant copy of the first extent) |

## `.inodes`

`.inodes` is a normal file containing a flat array of 64-byte inode entries.
Inode index 0 is reserved and starts with the ASCII signature
`IamTHE.inodeFILE` (16 bytes, no NUL).  The file's own inode is entry 1 of the
root block.

The driver allocates new inodes by scanning `.inodes` for an entry whose
`i_status` is 0.  If none is free, it grows `.inodes` by one 512-byte block
(8 inodes) and updates the inode of `.inodes` in the root block.

## Root directory special files

The root directory always contains:

* `.` and `..` (links to the root inode)
* `.bitmap` (block bitmap)
* `.inodes` (inode table)
* `.longfilenames` (optional; names > 48 bytes)
* `.boot`, `.altboot` (boot images)

The 6.3.0 image also contains `.diskroot` (contains `mount=/\n`) and
`.filelist`.

## Write strategy used by qfsmount

* New files and directories always get their inode in `.inodes` and a 48-byte
  link entry in the parent directory.  This makes rename cheap and avoids
  moving inodes when a name crosses the 16-byte boundary.
* Short-name inode entries that already exist in a directory are used as-is.
  If such a file is hard-linked or renamed, it is first moved into `.inodes`
  and the old directory entry is converted to a link entry.
* Block allocation scans `.bitmap` from the last allocation hint, preferring to
  extend the last extent contiguously.  New blocks are zeroed.
* The bitmap is kept in memory and written back once per operation (or on
  `fsync`/unmount).
* Extent lists are rewritten through `extents_store`, which allocates or frees
  `IamXblk` blocks as needed.

## Names longer than 48 bytes

The header's `l_spare[10]` area and the `.longfilenames` file are used by QNX
for names longer than 48 bytes.  The exact 6.3.0 layout of that mapping was
not needed for the test image (its `.longfilenames` is empty), so qfsmount
returns `ENAMETOOLONG` for names longer than 48 bytes.

## The `.ifs` boot image

`qnxbasesmp.ifs` is a **QNX IFS** image, not a QNX4 filesystem.  It has a
startup header and a UCL-compressed `imagefs` payload containing boot modules
(startup, `procnto`, `devb-*`, `fs-qnx4.so`, etc.).  It is a separate format
and is not handled by this driver.
