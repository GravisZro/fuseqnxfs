# qfsmount

A read/write FUSE driver for **QNX4 filesystem images** (`.qfs`), written in C
with libfuse3.

It is intended for tools and emulators that need to inspect or modify a QNX
Neutrino 6.x root filesystem image without booting QNX.  It mounts the image as
a normal directory, so `ls`, `cat`, `cp`, `mkdir`, `mv`, `rm`, `truncate`, etc.
work as usual.

## `.qfs` vs `.ifs`

These are two different formats:

| File | Format | Purpose |
|------|--------|---------|
| `qnxbase.qfs` | QNX4 filesystem | The root filesystem (files, directories, inodes, bitmap) |
| `qnxbasesmp.ifs` | QNX IFS boot image | Startup code, `procnto`, boot drivers; UCL-compressed |

This driver implements the **QNX4 filesystem** used by `.qfs`.  The `.ifs` boot
image is not a QNX4 filesystem and is not handled by this driver.

The QNX4 on-disk format was recovered from documentation and headers shipped
with QNX itself:

* the "QNX 4 disk structure" chapter inside the `.qfs`
  (`/usr/help/product/neutrino/...`), and
* `<sys/fs_qnx4.h>` from the QNX 6.2.1 NC CD
  (`rep621/os-dev-2.1.3-qnx.qpk`).

See [`docs/qnx4-format.md`](docs/qnx4-format.md) for the recovered layout.

## Build

Dependencies:

* a C11 compiler
* CMake >= 3.16
* libfuse3 development files (`libfuse3-dev` on Debian/Ubuntu)
* `pkg-config`

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
```

The binary is `build/qfsmount`.

## Usage

```sh
# read-only
mkdir -p /mnt/qfs
./build/qfsmount /path/to/qnxbase.qfs /mnt/qfs -o ro

# read-write
./build/qfsmount /path/to/qnxbase.qfs /mnt/qfs

# unmount
fusermount3 -u /mnt/qfs
```

Use `-f` to keep the process in the foreground and `-d` for FUSE debug output.

> **Warning:** mount the image read-write only when no other process (including
> a running QEMU/QNX guest) has it open.  The driver writes in place and does
> not coordinate with other writers.

## Status

Implemented and tested against the 6.3.0 `qnxbase.qfs` image:

* read/write regular files, symlinks, hard links
* directories: create, remove, rename, `..` maintenance
* truncate/extend, sparse writes (holes are zero-filled)
* multiple extents and `IamXblk` extent chains
* block allocation/free through `.bitmap`
* inode allocation/free through `.inodes`
* `getattr`, `readdir`, `statfs`, `chmod`, `chown`, `utimens`, `readlink`
* read-only and read-write mounts
* clean unmount restores the image to an identical state after create/delete
  cycles (verified byte-for-byte on bitmap, root directory, and `.inodes`)

The driver also detects a non-writable image and falls back to read-only mode.

## Limitations

* Names are limited to the QNX4 link-entry limit of **48 bytes**.  The
  `.longfilenames` mechanism for names > 48 bytes is not implemented (the
  test image has an empty `.longfilenames` file).
* The image must be a raw QNX4 filesystem starting at offset 0.  Partition
  tables / offsets are not handled yet.
* No `fsck`; the driver keeps the on-disk structures consistent itself.
* The `FSYS_CLEAN` status bit is preserved rather than used as a dirty flag.
* Unsupported rename flags other than `RENAME_NOREPLACE` return `EINVAL`.

## Layout of this repository

```
CMakeLists.txt
src/
  qnx4.h        on-disk structures and public core API
  qnx4.c        filesystem core (read/write, allocation, directories)
  qfsmount.c    libfuse3 front-end
docs/
  qnx4-format.md
```

## License

qfsmount is licensed under the **GNU General Public License, version 2**
(GPL-2.0-only).  See [`COPYING`](COPYING) for the full license text and
[`LICENSE`](LICENSE) for the copyright notice.
