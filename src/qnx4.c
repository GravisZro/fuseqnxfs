/*
 * qnx4.c - QNX4 filesystem core for qfsmount.
 *
 * Implements reading and writing of QNX4 (QNX 4.x / Neutrino .qfs) images.
 *
 * On-disk layout (all block numbers 1-based, 512-byte blocks):
 *   block 1        loader block
 *   block 2        root block: RootDir, Inode, Boot, AltBoot inodes
 *   block 3..      .bitmap blocks
 *   ...            root directory data
 *   ...            .inodes, files, free blocks
 *
 * Directory entries are 64 bytes and are either an inode entry (short
 * names) or a link entry pointing at an inode entry in .inodes (long
 * names / hard links).  The status byte is at offset 63:
 *   USED 0x01, MODIFIED 0x02, BUSY 0x04, LINK 0x08, INODE 0x10.
 *
 * All filesystem block numbers stored on disk are 1-based.
 */
#define _GNU_SOURCE

#include "qnx4.h"

#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#if __BYTE_ORDER__ != __ORDER_LITTLE_ENDIAN__
#error "qfsmount currently assumes a little-endian host (QNX4 images are LE)."
#endif

#define MIN(a, b) ((a) < (b) ? (a) : (b))

#ifndef RENAME_NOREPLACE
#define RENAME_NOREPLACE (1u << 0)
#endif

typedef struct {
    qnx4_xtnt_t *items;
    size_t       count;
    size_t       cap;
} qnx4_extents_t;

struct qnx4_fs {
    int      fd;
    int      read_only;
    uint64_t image_size;
    uint32_t total_blocks;

    uint8_t *bitmap;
    uint32_t bitmap_bytes;
    int      bitmap_dirty;
    qnx4_inode_t   bitmap_inode;
    uint32_t       bitmap_ino_blk;
    uint8_t        bitmap_ino_ndx;
    qnx4_extents_t bitmap_extents;

    qnx4_inode_t   inode_file_inode;
    uint32_t       inode_file_ino_blk;
    uint8_t        inode_file_ino_ndx;
    qnx4_extents_t inode_file_extents;

    uint32_t alloc_hint;
};

typedef struct {
    qnx4_dirent_t entry;
    uint32_t      ent_blk;
    uint8_t       ent_ndx;
    size_t        ent_off;
    uint64_t      ino;
    uint32_t      ino_blk;
    uint8_t       ino_ndx;
    qnx4_inode_t  inode;
    int           is_link;
} qnx4_dir_result_t;

/* ------------------------------------------------------------------ */
/* Low-level block / inode I/O                                         */
/* ------------------------------------------------------------------ */

static int read_block(qnx4_fs_t *fs, uint32_t blk, void *buf)
{
    if (blk == 0 || blk > fs->total_blocks)
        return -EIO;
    ssize_t n = pread(fs->fd, buf, QNX4_BLOCK_SIZE, (off_t)(blk - 1) * QNX4_BLOCK_SIZE);
    return n == (ssize_t)QNX4_BLOCK_SIZE ? 0 : -EIO;
}

static int write_block(qnx4_fs_t *fs, uint32_t blk, const void *buf)
{
    if (fs->read_only)
        return -EROFS;
    if (blk == 0 || blk > fs->total_blocks)
        return -EIO;
    ssize_t n = pwrite(fs->fd, buf, QNX4_BLOCK_SIZE, (off_t)(blk - 1) * QNX4_BLOCK_SIZE);
    return n == (ssize_t)QNX4_BLOCK_SIZE ? 0 : -EIO;
}

static int zero_block(qnx4_fs_t *fs, uint32_t blk)
{
    uint8_t z[QNX4_BLOCK_SIZE];
    memset(z, 0, sizeof(z));
    return write_block(fs, blk, z);
}

static int read_dirent_raw(qnx4_fs_t *fs, uint32_t blk, uint8_t ndx, qnx4_dirent_t *out)
{
    if (ndx >= QNX4_INODES_PER_BLOCK)
        return -EIO;
    off_t off = (off_t)(blk - 1) * QNX4_BLOCK_SIZE + (off_t)ndx * QNX4_DIR_ENTRY_SIZE;
    ssize_t n = pread(fs->fd, out->raw, QNX4_DIR_ENTRY_SIZE, off);
    return n == (ssize_t)QNX4_DIR_ENTRY_SIZE ? 0 : -EIO;
}

static int write_dirent_raw(qnx4_fs_t *fs, uint32_t blk, uint8_t ndx, const qnx4_dirent_t *e)
{
    if (fs->read_only)
        return -EROFS;
    if (ndx >= QNX4_INODES_PER_BLOCK)
        return -EIO;
    off_t off = (off_t)(blk - 1) * QNX4_BLOCK_SIZE + (off_t)ndx * QNX4_DIR_ENTRY_SIZE;
    ssize_t n = pwrite(fs->fd, e->raw, QNX4_DIR_ENTRY_SIZE, off);
    return n == (ssize_t)QNX4_DIR_ENTRY_SIZE ? 0 : -EIO;
}

static int read_inode_raw(qnx4_fs_t *fs, uint32_t blk, uint8_t ndx, qnx4_inode_t *out)
{
    qnx4_dirent_t e;
    int r = read_dirent_raw(fs, blk, ndx, &e);
    if (r != 0)
        return r;
    *out = e.inode;
    return 0;
}

static int write_inode_raw(qnx4_fs_t *fs, uint32_t blk, uint8_t ndx, const qnx4_inode_t *ino)
{
    if (fs->read_only)
        return -EROFS;
    qnx4_dirent_t e;
    memset(&e, 0, sizeof(e));
    e.inode = *ino;
    return write_dirent_raw(fs, blk, ndx, &e);
}

static uint64_t ino_encode(uint32_t blk, uint8_t ndx)
{
    if (blk == 2 && ndx == 0)
        return 1; /* root inode */
    return ((uint64_t)blk << 3) | (uint64_t)ndx;
}

static void ino_decode(uint64_t ino, uint32_t *blk, uint8_t *ndx)
{
    if (ino == 1) {
        *blk = 2;
        *ndx = 0;
        return;
    }
    *blk = (uint32_t)(ino >> 3);
    *ndx = (uint8_t)(ino & 7);
}

/*
 * Resolve a link chain to the entry that actually holds the inode data.
 */
static int load_inode_at(qnx4_fs_t *fs, uint32_t blk, uint8_t ndx,
                         qnx4_inode_t *ino, uint32_t *out_blk, uint8_t *out_ndx)
{
    for (int i = 0; i < 16; i++) {
        qnx4_dirent_t e;
        int r = read_dirent_raw(fs, blk, ndx, &e);
        if (r != 0)
            return r;
        if (e.raw[63] & QNX4FS_FILE_LINK) {
            if (e.link.l_inode_blk == 0)
                return -EIO;
            blk = e.link.l_inode_blk;
            ndx = e.link.l_inode_ndx;
            continue;
        }
        *ino = e.inode;
        if (out_blk)
            *out_blk = blk;
        if (out_ndx)
            *out_ndx = ndx;
        return 0;
    }
    return -ELOOP;
}

static int load_inode(qnx4_fs_t *fs, uint64_t ino, qnx4_inode_t *out,
                      uint32_t *blk, uint8_t *ndx)
{
    uint32_t b;
    uint8_t n;
    ino_decode(ino, &b, &n);
    return load_inode_at(fs, b, n, out, blk, ndx);
}

/* ------------------------------------------------------------------ */
/* Extent lists                                                        */
/* ------------------------------------------------------------------ */

static void extents_init(qnx4_extents_t *ex)
{
    memset(ex, 0, sizeof(*ex));
}

static void extents_free(qnx4_extents_t *ex)
{
    free(ex->items);
    memset(ex, 0, sizeof(*ex));
}

static int extents_add(qnx4_extents_t *ex, uint32_t blk, uint32_t size)
{
    if (size == 0)
        return 0;
    if (ex->count == ex->cap) {
        size_t nc = ex->cap ? ex->cap * 2 : 8;
        qnx4_xtnt_t *ni = realloc(ex->items, nc * sizeof(*ni));
        if (!ni)
            return -ENOMEM;
        ex->items = ni;
        ex->cap = nc;
    }
    ex->items[ex->count].xtnt_blk = blk;
    ex->items[ex->count].xtnt_size = size;
    ex->count++;
    return 0;
}

static uint64_t extents_bytes(const qnx4_extents_t *ex)
{
    uint64_t n = 0;
    for (size_t i = 0; i < ex->count; i++)
        n += (uint64_t)ex->items[i].xtnt_size * QNX4_BLOCK_SIZE;
    return n;
}

static int map_lblock(const qnx4_extents_t *ex, uint32_t lb, uint32_t *pb)
{
    uint32_t cur = 0;
    for (size_t i = 0; i < ex->count; i++) {
        uint32_t sz = ex->items[i].xtnt_size;
        if (lb < cur + sz) {
            *pb = ex->items[i].xtnt_blk + (lb - cur);
            return 0;
        }
        cur += sz;
    }
    return -1;
}

static int map_pblock(const qnx4_extents_t *ex, uint32_t pb, uint32_t *lb)
{
    uint32_t cur = 0;
    for (size_t i = 0; i < ex->count; i++) {
        uint32_t b = ex->items[i].xtnt_blk;
        uint32_t s = ex->items[i].xtnt_size;
        if (pb >= b && pb < b + s) {
            *lb = cur + (pb - b);
            return 0;
        }
        cur += s;
    }
    return -1;
}

static int extents_load(qnx4_fs_t *fs, const qnx4_inode_t *ino, qnx4_extents_t *ex)
{
    extents_init(ex);

    if (ino->i_first_xtnt.xtnt_size > 0) {
        int r = extents_add(ex, ino->i_first_xtnt.xtnt_blk, ino->i_first_xtnt.xtnt_size);
        if (r != 0)
            return r;
    }

    if (ino->i_num_xtnts <= 1 || ino->i_xblk == 0)
        return 0;

    uint32_t xblk = ino->i_xblk;
    uint32_t seen[4096];
    size_t nseen = 0;

    while (xblk != 0) {
        for (size_t i = 0; i < nseen; i++) {
            if (seen[i] == xblk)
                return -ELOOP;
        }
        if (nseen < 4096)
            seen[nseen++] = xblk;

        qnx4_xblk_t xb;
        int r = read_block(fs, xblk, &xb);
        if (r != 0)
            return r;
        if (memcmp(xb.xblk_signature, "IamXblk", 7) != 0)
            return -EIO;

        size_t n = xb.xblk_num_xtnts;
        if (n > QNX4_MAX_XTNTS_PER_XBLK)
            n = QNX4_MAX_XTNTS_PER_XBLK;
        for (size_t i = 0; i < n; i++) {
            if (xb.xblk_xtnts[i].xtnt_size == 0)
                continue;
            r = extents_add(ex, xb.xblk_xtnts[i].xtnt_blk, xb.xblk_xtnts[i].xtnt_size);
            if (r != 0)
                return r;
            if (ex->count >= ino->i_num_xtnts)
                break;
        }
        if (ex->count >= ino->i_num_xtnts)
            break;
        xblk = xb.xblk_next_xblk;
    }
    return 0;
}

static int fs_read_existing(qnx4_fs_t *fs, const qnx4_extents_t *ex,
                            uint64_t off, void *buf, size_t len)
{
    uint8_t *p = buf;
    while (len) {
        uint32_t lb = (uint32_t)(off / QNX4_BLOCK_SIZE);
        uint32_t bo = (uint32_t)(off % QNX4_BLOCK_SIZE);
        uint32_t pb;
        if (map_lblock(ex, lb, &pb) != 0)
            return -EIO;
        size_t n = QNX4_BLOCK_SIZE - bo;
        if (n > len)
            n = len;
        ssize_t r = pread(fs->fd, p, n, (off_t)(pb - 1) * QNX4_BLOCK_SIZE + bo);
        if (r != (ssize_t)n)
            return -EIO;
        p += n;
        off += n;
        len -= n;
    }
    return 0;
}

static int fs_write_existing(qnx4_fs_t *fs, const qnx4_extents_t *ex,
                             uint64_t off, const void *buf, size_t len)
{
    if (fs->read_only)
        return -EROFS;
    const uint8_t *p = buf;
    while (len) {
        uint32_t lb = (uint32_t)(off / QNX4_BLOCK_SIZE);
        uint32_t bo = (uint32_t)(off % QNX4_BLOCK_SIZE);
        uint32_t pb;
        if (map_lblock(ex, lb, &pb) != 0)
            return -EIO;
        size_t n = QNX4_BLOCK_SIZE - bo;
        if (n > len)
            n = len;
        ssize_t r = pwrite(fs->fd, p, n, (off_t)(pb - 1) * QNX4_BLOCK_SIZE + bo);
        if (r != (ssize_t)n)
            return -EIO;
        p += n;
        off += n;
        len -= n;
    }
    return 0;
}

static int zero_range(qnx4_fs_t *fs, const qnx4_extents_t *ex, uint64_t off, uint64_t len)
{
    if (fs->read_only)
        return -EROFS;
    uint8_t z[QNX4_BLOCK_SIZE];
    memset(z, 0, sizeof(z));
    while (len) {
        uint32_t lb = (uint32_t)(off / QNX4_BLOCK_SIZE);
        uint32_t bo = (uint32_t)(off % QNX4_BLOCK_SIZE);
        uint32_t pb;
        if (map_lblock(ex, lb, &pb) != 0)
            return -EIO;
        size_t n = QNX4_BLOCK_SIZE - bo;
        if (n > len)
            n = len;
        ssize_t r = pwrite(fs->fd, z, n, (off_t)(pb - 1) * QNX4_BLOCK_SIZE + bo);
        if (r != (ssize_t)n)
            return -EIO;
        off += n;
        len -= n;
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* Bitmap / block allocation                                           */
/* ------------------------------------------------------------------ */

static int bitmap_test(qnx4_fs_t *fs, uint32_t blk)
{
    uint32_t bit = blk - 1;
    if (bit >= (uint64_t)fs->bitmap_bytes * 8)
        return 1;
    return (fs->bitmap[bit >> 3] >> (bit & 7)) & 1;
}

static void bitmap_set(qnx4_fs_t *fs, uint32_t blk, int used)
{
    uint32_t bit = blk - 1;
    if (bit >= (uint64_t)fs->bitmap_bytes * 8)
        return;
    uint8_t mask = (uint8_t)(1u << (bit & 7));
    if (used)
        fs->bitmap[bit >> 3] |= mask;
    else
        fs->bitmap[bit >> 3] &= (uint8_t)~mask;
    fs->bitmap_dirty = 1;
}

static int bitmap_flush(qnx4_fs_t *fs)
{
    if (!fs->bitmap_dirty)
        return 0;
    int r = fs_write_existing(fs, &fs->bitmap_extents, 0, fs->bitmap, fs->bitmap_bytes);
    if (r == 0)
        fs->bitmap_dirty = 0;
    return r;
}

static int alloc_block(qnx4_fs_t *fs, uint32_t *out)
{
    uint32_t start = fs->alloc_hint;
    for (uint32_t i = 0; i < fs->total_blocks; i++) {
        uint32_t blk = ((start + i) % fs->total_blocks) + 1;
        if (!bitmap_test(fs, blk)) {
            bitmap_set(fs, blk, 1);
            fs->alloc_hint = blk;
            *out = blk;
            return 0;
        }
    }
    return -ENOSPC;
}

static void free_block(qnx4_fs_t *fs, uint32_t blk)
{
    if (blk == 0 || blk > fs->total_blocks)
        return;
    bitmap_set(fs, blk, 0);
}

static int collect_xblk(qnx4_fs_t *fs, const qnx4_inode_t *ino,
                        uint32_t **out, size_t *out_n)
{
    *out = NULL;
    *out_n = 0;
    if (ino->i_xblk == 0)
        return 0;

    uint32_t *arr = NULL;
    size_t n = 0, cap = 0;
    uint32_t xblk = ino->i_xblk;

    while (xblk != 0) {
        int loop = 0;
        for (size_t i = 0; i < n; i++) {
            if (arr[i] == xblk) {
                loop = 1;
                break;
            }
        }
        if (loop)
            break;
        if (n == cap) {
            size_t nc = cap ? cap * 2 : 8;
            uint32_t *na = realloc(arr, nc * sizeof(*na));
            if (!na) {
                free(arr);
                return -ENOMEM;
            }
            arr = na;
            cap = nc;
        }
        arr[n++] = xblk;

        qnx4_xblk_t xb;
        if (read_block(fs, xblk, &xb) != 0)
            break;
        xblk = xb.xblk_next_xblk;
    }

    *out = arr;
    *out_n = n;
    return 0;
}

static int extents_store(qnx4_fs_t *fs, qnx4_inode_t *ino,
                         uint32_t iblk, uint8_t indx, const qnx4_extents_t *ex)
{
    if (fs->read_only)
        return -EROFS;

    uint32_t *old = NULL;
    size_t old_n = 0;
    int r = collect_xblk(fs, ino, &old, &old_n);
    if (r != 0)
        return r;
    for (size_t i = 0; i < old_n; i++)
        free_block(fs, old[i]);
    free(old);

    ino->i_first_xtnt.xtnt_blk = 0;
    ino->i_first_xtnt.xtnt_size = 0;
    ino->i_xblk = 0;
    ino->i_num_xtnts = 0;

    if (ex->count > 0) {
        ino->i_first_xtnt = ex->items[0];
        ino->i_num_xtnts = (uint16_t)ex->count;

        if (ex->count > 1) {
            size_t needed = (ex->count - 1 + QNX4_MAX_XTNTS_PER_XBLK - 1)
                            / QNX4_MAX_XTNTS_PER_XBLK;
            uint32_t *blocks = calloc(needed, sizeof(*blocks));
            if (!blocks)
                return -ENOMEM;

            for (size_t i = 0; i < needed; i++) {
                if (alloc_block(fs, &blocks[i]) != 0) {
                    for (size_t j = 0; j < i; j++)
                        free_block(fs, blocks[j]);
                    free(blocks);
                    return -ENOSPC;
                }
                if (zero_block(fs, blocks[i]) != 0) {
                    for (size_t j = 0; j <= i; j++)
                        free_block(fs, blocks[j]);
                    free(blocks);
                    return -EIO;
                }
            }

            size_t idx = 1;
            for (size_t i = 0; i < needed; i++) {
                qnx4_xblk_t xb;
                memset(&xb, 0, sizeof(xb));
                xb.xblk_next_xblk = (i + 1 < needed) ? blocks[i + 1] : 0;
                xb.xblk_prev_xblk = (i > 0) ? blocks[i - 1] : 0;

                size_t n = ex->count - idx;
                if (n > QNX4_MAX_XTNTS_PER_XBLK)
                    n = QNX4_MAX_XTNTS_PER_XBLK;
                xb.xblk_num_xtnts = (uint8_t)n;

                int32_t nb = 0;
                for (size_t j = 0; j < n; j++)
                    nb += (int32_t)ex->items[idx + j].xtnt_size;
                xb.xblk_num_blocks = nb;
                memcpy(xb.xblk_xtnts, &ex->items[idx], n * sizeof(qnx4_xtnt_t));
                memcpy(xb.xblk_signature, "IamXblk", 7);
                xb.xblk_signature[7] = 0;
                xb.xblk_first_xtnt = ex->items[0];

                if (write_block(fs, blocks[i], &xb) != 0) {
                    for (size_t j = 0; j < needed; j++)
                        free_block(fs, blocks[j]);
                    free(blocks);
                    return -EIO;
                }
                idx += n;
            }
            ino->i_xblk = blocks[0];
            free(blocks);
        }
    }

    ino->i_status |= QNX4FS_FILE_MODIFIED;
    return write_inode_raw(fs, iblk, indx, ino);
}

static int extents_free_blocks(qnx4_fs_t *fs, qnx4_inode_t *ino,
                               uint32_t iblk, uint8_t indx)
{
    qnx4_extents_t ex;
    int r = extents_load(fs, ino, &ex);
    if (r != 0)
        return r;

    for (size_t i = 0; i < ex.count; i++) {
        uint32_t b = ex.items[i].xtnt_blk;
        uint32_t s = ex.items[i].xtnt_size;
        for (uint32_t j = 0; j < s; j++)
            free_block(fs, b + j);
    }
    extents_free(&ex);

    qnx4_extents_t empty;
    extents_init(&empty);
    return extents_store(fs, ino, iblk, indx, &empty);
}

static int extend_file(qnx4_fs_t *fs, qnx4_inode_t *ino,
                       qnx4_extents_t *ex, uint64_t need)
{
    uint64_t alloc = extents_bytes(ex);

    while (alloc < need) {
        int done = 0;

        if (ex->count > 0) {
            qnx4_xtnt_t *last = &ex->items[ex->count - 1];
            uint32_t next = last->xtnt_blk + last->xtnt_size;
            if (next >= 1 && next <= fs->total_blocks && !bitmap_test(fs, next)) {
                bitmap_set(fs, next, 1);
                last->xtnt_size++;
                fs->alloc_hint = next;
                alloc += QNX4_BLOCK_SIZE;
                if (zero_block(fs, next) != 0)
                    return -EIO;
                done = 1;
            }
        }

        if (!done) {
            uint32_t b;
            int r = alloc_block(fs, &b);
            if (r != 0)
                return r;
            r = extents_add(ex, b, 1);
            if (r != 0) {
                free_block(fs, b);
                return r;
            }
            alloc += QNX4_BLOCK_SIZE;
            if (zero_block(fs, b) != 0)
                return -EIO;
        }
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* Inode file (.inodes)                                                */
/* ------------------------------------------------------------------ */

static int inode_file_read(qnx4_fs_t *fs, uint32_t idx, qnx4_inode_t *out)
{
    uint64_t off = (uint64_t)idx * QNX4_DIR_ENTRY_SIZE;
    if (off + QNX4_DIR_ENTRY_SIZE > fs->inode_file_inode.i_size)
        return -EIO;
    return fs_read_existing(fs, &fs->inode_file_extents, off, out, QNX4_DIR_ENTRY_SIZE);
}

static int inode_file_write(qnx4_fs_t *fs, uint32_t idx, const qnx4_inode_t *ino)
{
    uint64_t off = (uint64_t)idx * QNX4_DIR_ENTRY_SIZE;
    if (off + QNX4_DIR_ENTRY_SIZE > fs->inode_file_inode.i_size)
        return -EIO;
    return fs_write_existing(fs, &fs->inode_file_extents, off, ino, QNX4_DIR_ENTRY_SIZE);
}

static int inode_file_grow(qnx4_fs_t *fs)
{
    uint32_t blk;
    int r = alloc_block(fs, &blk);
    if (r != 0)
        return r;
    if (zero_block(fs, blk) != 0)
        return -EIO;

    if (fs->inode_file_extents.count > 0) {
        qnx4_xtnt_t *last = &fs->inode_file_extents.items[fs->inode_file_extents.count - 1];
        if (last->xtnt_blk + last->xtnt_size == blk) {
            last->xtnt_size++;
        } else {
            r = extents_add(&fs->inode_file_extents, blk, 1);
            if (r != 0)
                return r;
        }
    } else {
        r = extents_add(&fs->inode_file_extents, blk, 1);
        if (r != 0)
            return r;
    }

    fs->inode_file_inode.i_size += QNX4_BLOCK_SIZE;
    fs->inode_file_inode.i_mtime = fs->inode_file_inode.i_ctime = (uint32_t)time(NULL);

    r = extents_store(fs, &fs->inode_file_inode,
                      fs->inode_file_ino_blk, fs->inode_file_ino_ndx,
                      &fs->inode_file_extents);
    if (r != 0)
        return r;

    r = read_inode_raw(fs, fs->inode_file_ino_blk, fs->inode_file_ino_ndx,
                       &fs->inode_file_inode);
    if (r != 0)
        return r;

    extents_free(&fs->inode_file_extents);
    return extents_load(fs, &fs->inode_file_inode, &fs->inode_file_extents);
}

static int inode_alloc(qnx4_fs_t *fs, const qnx4_inode_t *ino,
                       uint32_t *out_blk, uint8_t *out_ndx)
{
    uint32_t n = fs->inode_file_inode.i_size / QNX4_DIR_ENTRY_SIZE;
    uint32_t idx = 0;

    for (uint32_t i = 1; i < n; i++) {
        qnx4_inode_t cur;
        if (inode_file_read(fs, i, &cur) != 0)
            return -EIO;
        if (cur.i_status == 0) {
            idx = i;
            break;
        }
    }

    if (idx == 0) {
        int r = inode_file_grow(fs);
        if (r != 0)
            return r;
        n = fs->inode_file_inode.i_size / QNX4_DIR_ENTRY_SIZE;
        idx = n - 1;
    }

    int r = inode_file_write(fs, idx, ino);
    if (r != 0)
        return r;

    uint32_t lb = (idx * QNX4_DIR_ENTRY_SIZE) / QNX4_BLOCK_SIZE;
    uint8_t ndx = (uint8_t)(idx % QNX4_INODES_PER_BLOCK);
    uint32_t pb;
    if (map_lblock(&fs->inode_file_extents, lb, &pb) != 0)
        return -EIO;

    *out_blk = pb;
    *out_ndx = ndx;
    return 0;
}

static int inode_free(qnx4_fs_t *fs, uint32_t blk, uint8_t ndx)
{
    uint32_t lb;
    if (map_pblock(&fs->inode_file_extents, blk, &lb) != 0)
        return 0; /* not in .inodes; do not touch */
    uint32_t idx = lb * QNX4_INODES_PER_BLOCK + ndx;
    qnx4_inode_t zero;
    memset(&zero, 0, sizeof(zero));
    return inode_file_write(fs, idx, &zero);
}

/* ------------------------------------------------------------------ */
/* Directory helpers                                                   */
/* ------------------------------------------------------------------ */

static int valid_name(const char *name)
{
    size_t n = strlen(name);
    if (n == 0 || n > QNX4_NAME_MAX)
        return 0;
    if (strchr(name, '/'))
        return 0;
    if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0)
        return 0;
    return 1;
}

static int resolve_entry(qnx4_fs_t *fs, const qnx4_dirent_t *e,
                         uint32_t pb, uint8_t idx,
                         uint64_t *out_ino, mode_t *out_mode)
{
    if (e->raw[63] & QNX4FS_FILE_LINK) {
        qnx4_inode_t ino;
        uint32_t oblk;
        uint8_t ondx;
        int r = load_inode_at(fs, e->link.l_inode_blk, e->link.l_inode_ndx,
                              &ino, &oblk, &ondx);
        if (r != 0)
            return r;
        *out_ino = ino_encode(oblk, ondx);
        *out_mode = ino.i_mode;
    } else {
        *out_ino = ino_encode(pb, idx);
        *out_mode = e->inode.i_mode;
    }
    return 0;
}

static int dir_find(qnx4_fs_t *fs, uint64_t dir_ino, const char *name,
                    qnx4_dir_result_t *res)
{
    qnx4_inode_t dir;
    uint32_t dblk;
    uint8_t dndx;
    int r = load_inode(fs, dir_ino, &dir, &dblk, &dndx);
    if (r != 0)
        return r;
    if (!S_ISDIR(dir.i_mode))
        return -ENOTDIR;

    qnx4_extents_t ex;
    r = extents_load(fs, &dir, &ex);
    if (r != 0)
        return r;

    size_t len = strlen(name);

    for (size_t off = 0; off + QNX4_DIR_ENTRY_SIZE <= dir.i_size;
         off += QNX4_DIR_ENTRY_SIZE) {
        uint32_t lb = (uint32_t)(off / QNX4_BLOCK_SIZE);
        uint8_t idx = (uint8_t)((off % QNX4_BLOCK_SIZE) / QNX4_DIR_ENTRY_SIZE);
        uint32_t pb;
        if (map_lblock(&ex, lb, &pb) != 0)
            break;

        qnx4_dirent_t e;
        if (read_dirent_raw(fs, pb, idx, &e) != 0)
            continue;

        uint8_t st = e.raw[63];
        if (!(st & (QNX4FS_FILE_USED | QNX4FS_FILE_LINK)))
            continue;

        const char *n;
        size_t nl;
        if (st & QNX4FS_FILE_LINK) {
            n = e.link.l_fname;
            nl = strnlen(n, QNX4_NAME_MAX);
        } else {
            n = e.inode.i_fname;
            nl = strnlen(n, QNX4_SHORT_NAME_MAX);
        }
        if (nl != len || memcmp(n, name, len) != 0)
            continue;

        memset(res, 0, sizeof(*res));
        res->entry = e;
        res->ent_blk = pb;
        res->ent_ndx = idx;
        res->ent_off = off;

        if (st & QNX4FS_FILE_LINK) {
            res->is_link = 1;
            r = load_inode_at(fs, e.link.l_inode_blk, e.link.l_inode_ndx,
                              &res->inode, &res->ino_blk, &res->ino_ndx);
            if (r != 0) {
                extents_free(&ex);
                return r;
            }
            res->ino = ino_encode(res->ino_blk, res->ino_ndx);
        } else {
            res->is_link = 0;
            res->ino_blk = pb;
            res->ino_ndx = idx;
            res->inode = e.inode;
            res->ino = ino_encode(pb, idx);
        }
        extents_free(&ex);
        return 0;
    }

    extents_free(&ex);
    return -ENOENT;
}

static int dir_write_all(qnx4_fs_t *fs, uint32_t dblk, uint8_t dndx,
                         qnx4_inode_t *dir, qnx4_extents_t *ex,
                         const uint8_t *data, size_t size)
{
    uint64_t need = size;
    if (need > extents_bytes(ex)) {
        int r = extend_file(fs, dir, ex, need);
        if (r != 0)
            return r;
        r = extents_store(fs, dir, dblk, dndx, ex);
        if (r != 0)
            return r;
    }

    int r = fs_write_existing(fs, ex, 0, data, size);
    if (r != 0)
        return r;

    dir->i_size = (uint32_t)size;
    dir->i_mtime = dir->i_ctime = (uint32_t)time(NULL);
    dir->i_status |= QNX4FS_FILE_MODIFIED;
    return write_inode_raw(fs, dblk, dndx, dir);
}

static int dir_add(qnx4_fs_t *fs, uint64_t dir_ino, const qnx4_dirent_t *ent)
{
    qnx4_inode_t dir;
    uint32_t dblk;
    uint8_t dndx;
    int r = load_inode(fs, dir_ino, &dir, &dblk, &dndx);
    if (r != 0)
        return r;
    if (!S_ISDIR(dir.i_mode))
        return -ENOTDIR;

    qnx4_extents_t ex;
    r = extents_load(fs, &dir, &ex);
    if (r != 0)
        return r;

    size_t size = dir.i_size;
    uint8_t *data = NULL;

    if (size > 0) {
        data = malloc(size);
        if (!data) {
            extents_free(&ex);
            return -ENOMEM;
        }
        r = fs_read_existing(fs, &ex, 0, data, size);
        if (r != 0) {
            free(data);
            extents_free(&ex);
            return r;
        }
    }

    size_t slot = SIZE_MAX;
    for (size_t off = 0; off + QNX4_DIR_ENTRY_SIZE <= size;
         off += QNX4_DIR_ENTRY_SIZE) {
        if (data[off + 63] == 0) {
            slot = off;
            break;
        }
    }

    if (slot == SIZE_MAX) {
        size_t newsize = ((size / QNX4_BLOCK_SIZE) + 1) * QNX4_BLOCK_SIZE;
        uint8_t *nd = realloc(data, newsize);
        if (!nd) {
            free(data);
            extents_free(&ex);
            return -ENOMEM;
        }
        data = nd;
        memset(data + size, 0, newsize - size);
        slot = size;
        size = newsize;
    }

    memcpy(data + slot, ent, QNX4_DIR_ENTRY_SIZE);
    r = dir_write_all(fs, dblk, dndx, &dir, &ex, data, size);
    free(data);
    extents_free(&ex);
    return r;
}

static int dir_remove(qnx4_fs_t *fs, uint64_t dir_ino, const char *name,
                      qnx4_dir_result_t *out)
{
    qnx4_dir_result_t res;
    int r = dir_find(fs, dir_ino, name, &res);
    if (r != 0)
        return r;

    qnx4_inode_t dir;
    uint32_t dblk;
    uint8_t dndx;
    r = load_inode(fs, dir_ino, &dir, &dblk, &dndx);
    if (r != 0)
        return r;

    qnx4_extents_t ex;
    r = extents_load(fs, &dir, &ex);
    if (r != 0)
        return r;

    size_t size = dir.i_size;
    uint8_t *data = malloc(size ? size : 1);
    if (!data) {
        extents_free(&ex);
        return -ENOMEM;
    }
    if (size > 0) {
        r = fs_read_existing(fs, &ex, 0, data, size);
        if (r != 0) {
            free(data);
            extents_free(&ex);
            return r;
        }
    }

    memset(data + res.ent_off, 0, QNX4_DIR_ENTRY_SIZE);
    r = dir_write_all(fs, dblk, dndx, &dir, &ex, data, size);
    free(data);
    extents_free(&ex);

    if (r == 0 && out)
        *out = res;
    return r;
}

static int update_dir_link(qnx4_fs_t *fs, const qnx4_inode_t *dir, int entry_idx,
                           uint32_t target_blk, uint8_t target_ndx)
{
    qnx4_extents_t ex;
    int r = extents_load(fs, dir, &ex);
    if (r != 0)
        return r;

    uint32_t pb;
    if (map_lblock(&ex, 0, &pb) != 0) {
        extents_free(&ex);
        return -EIO;
    }

    uint8_t buf[QNX4_BLOCK_SIZE];
    if (pread(fs->fd, buf, sizeof(buf), (off_t)(pb - 1) * QNX4_BLOCK_SIZE)
        != (ssize_t)sizeof(buf)) {
        extents_free(&ex);
        return -EIO;
    }

    qnx4_dirent_t *e = (qnx4_dirent_t *)(buf + entry_idx * QNX4_DIR_ENTRY_SIZE);
    if (!(e->raw[63] & QNX4FS_FILE_LINK)) {
        extents_free(&ex);
        return -EINVAL;
    }
    e->link.l_inode_blk = target_blk;
    e->link.l_inode_ndx = target_ndx;

    if (pwrite(fs->fd, buf, sizeof(buf), (off_t)(pb - 1) * QNX4_BLOCK_SIZE)
        != (ssize_t)sizeof(buf)) {
        extents_free(&ex);
        return -EIO;
    }
    extents_free(&ex);
    return 0;
}

static int move_inode_to_table(qnx4_fs_t *fs, uint32_t ent_blk, uint8_t ent_ndx,
                               uint32_t *out_blk, uint8_t *out_ndx)
{
    uint32_t lb;
    if (map_pblock(&fs->inode_file_extents, ent_blk, &lb) == 0)
        return -EINVAL; /* already an inode-table entry, not a dirent */

    qnx4_dirent_t e;
    int r = read_dirent_raw(fs, ent_blk, ent_ndx, &e);
    if (r != 0)
        return r;
    if (e.raw[63] & QNX4FS_FILE_LINK)
        return -EINVAL;

    qnx4_inode_t ino = e.inode;
    ino.i_status = (uint8_t)((ino.i_status & ~QNX4FS_FILE_INODE)
                             | QNX4FS_FILE_INODE | QNX4FS_FILE_MODIFIED);

    uint32_t nblk;
    uint8_t nndx;
    r = inode_alloc(fs, &ino, &nblk, &nndx);
    if (r != 0)
        return r;

    qnx4_dirent_t le;
    memset(&le, 0, sizeof(le));
    size_t nl = strnlen(e.inode.i_fname, QNX4_SHORT_NAME_MAX);
    memcpy(le.link.l_fname, e.inode.i_fname, nl);
    le.link.l_inode_blk = nblk;
    le.link.l_inode_ndx = nndx;
    le.link.l_status = QNX4FS_FILE_LINK;
    r = write_dirent_raw(fs, ent_blk, ent_ndx, &le);
    if (r != 0)
        return r;

    if (S_ISDIR(ino.i_mode)) {
        r = update_dir_link(fs, &ino, 0, nblk, nndx);
        if (r != 0)
            return r;
    }

    *out_blk = nblk;
    *out_ndx = nndx;
    return 0;
}

static int is_descendant(qnx4_fs_t *fs, uint64_t child, uint64_t parent)
{
    uint64_t cur = parent;
    for (int i = 0; i < 256; i++) {
        if (cur == child)
            return 1;
        if (cur == 1)
            break;
        qnx4_dir_result_t r;
        if (dir_find(fs, cur, "..", &r) != 0)
            break;
        if (r.ino == cur)
            break;
        cur = r.ino;
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* Mount / unmount                                                     */
/* ------------------------------------------------------------------ */

static void qnx4_release(qnx4_fs_t *fs)
{
    if (!fs)
        return;
    free(fs->bitmap);
    extents_free(&fs->bitmap_extents);
    extents_free(&fs->inode_file_extents);
    if (fs->fd >= 0)
        close(fs->fd);
    free(fs);
}

int qnx4_mount(const char *image_path, int read_only, qnx4_fs_t **out)
{
    int fd = open(image_path, read_only ? O_RDONLY : O_RDWR);
    if (fd < 0 && !read_only && (errno == EACCES || errno == EROFS)) {
        fd = open(image_path, O_RDONLY);
        if (fd >= 0) {
            read_only = 1;
            fprintf(stderr, "qnx4: %s is not writable; mounting read-only\n",
                    image_path);
        }
    }
    if (fd < 0)
        return -errno;

    struct stat st;
    if (fstat(fd, &st) != 0) {
        int e = -errno;
        close(fd);
        return e;
    }

    qnx4_fs_t *fs = calloc(1, sizeof(*fs));
    if (!fs) {
        close(fd);
        return -ENOMEM;
    }
    fs->fd = fd;
    fs->read_only = read_only;
    fs->image_size = (uint64_t)st.st_size;
    fs->total_blocks = (uint32_t)(fs->image_size / QNX4_BLOCK_SIZE);

    if (fs->total_blocks < 4) {
        fprintf(stderr, "qnx4: image too small\n");
        qnx4_release(fs);
        return -EINVAL;
    }

    /* Root block is the second 512-byte block: RootDir, Inode, Boot, AltBoot. */
    uint8_t sb[4 * QNX4_DIR_ENTRY_SIZE];
    if (pread(fd, sb, sizeof(sb), QNX4_BLOCK_SIZE) != (ssize_t)sizeof(sb)) {
        fprintf(stderr, "qnx4: cannot read root block\n");
        qnx4_release(fs);
        return -EIO;
    }

    qnx4_inode_t root;
    memcpy(&root, sb, sizeof(root));
    if (root.i_fname[0] != '/') {
        fprintf(stderr, "qnx4: no QNX4 root inode (is this a raw QNX4 image?)\n");
        qnx4_release(fs);
        return -EINVAL;
    }
    if (!S_ISDIR(root.i_mode)) {
        fprintf(stderr, "qnx4: root inode is not a directory\n");
        qnx4_release(fs);
        return -EINVAL;
    }

    memcpy(&fs->inode_file_inode, sb + QNX4_DIR_ENTRY_SIZE, sizeof(fs->inode_file_inode));
    fs->inode_file_ino_blk = 2;
    fs->inode_file_ino_ndx = 1;

    int r = extents_load(fs, &fs->inode_file_inode, &fs->inode_file_extents);
    if (r != 0) {
        fprintf(stderr, "qnx4: cannot load .inodes extents\n");
        qnx4_release(fs);
        return r;
    }

    qnx4_dir_result_t bm;
    r = dir_find(fs, 1, ".bitmap", &bm);
    if (r != 0) {
        fprintf(stderr, "qnx4: .bitmap not found in root directory\n");
        qnx4_release(fs);
        return -EINVAL;
    }

    fs->bitmap_inode = bm.inode;
    fs->bitmap_ino_blk = bm.ino_blk;
    fs->bitmap_ino_ndx = bm.ino_ndx;
    fs->bitmap_bytes = bm.inode.i_size;

    r = extents_load(fs, &fs->bitmap_inode, &fs->bitmap_extents);
    if (r != 0) {
        fprintf(stderr, "qnx4: cannot load .bitmap extents\n");
        qnx4_release(fs);
        return r;
    }
    if (extents_bytes(&fs->bitmap_extents) < fs->bitmap_bytes) {
        fprintf(stderr, "qnx4: .bitmap extents too small\n");
        qnx4_release(fs);
        return -EIO;
    }
    if ((uint64_t)fs->bitmap_bytes * 8 < fs->total_blocks) {
        fprintf(stderr, "qnx4: .bitmap does not cover the whole image (%u bytes, %u blocks)\n",
                fs->bitmap_bytes, fs->total_blocks);
        qnx4_release(fs);
        return -EINVAL;
    }

    fs->bitmap = malloc(fs->bitmap_bytes);
    if (!fs->bitmap) {
        qnx4_release(fs);
        return -ENOMEM;
    }
    r = fs_read_existing(fs, &fs->bitmap_extents, 0, fs->bitmap, fs->bitmap_bytes);
    if (r != 0) {
        fprintf(stderr, "qnx4: cannot read .bitmap\n");
        qnx4_release(fs);
        return r;
    }

    fs->alloc_hint = 0;
    *out = fs;
    return 0;
}

void qnx4_unmount(qnx4_fs_t *fs)
{
    if (!fs)
        return;
    if (!fs->read_only) {
        bitmap_flush(fs);
        fsync(fs->fd);
    }
    qnx4_release(fs);
}

int qnx4_sync(qnx4_fs_t *fs)
{
    if (!fs)
        return -EINVAL;
    int r = 0;
    if (!fs->read_only) {
        r = bitmap_flush(fs);
        if (fsync(fs->fd) != 0 && r == 0)
            r = -errno;
    }
    return r;
}

int qnx4_is_read_only(qnx4_fs_t *fs)
{
    return fs ? fs->read_only : 1;
}

/* ------------------------------------------------------------------ */
/* Path resolution                                                     */
/* ------------------------------------------------------------------ */

int qnx4_path_lookup(qnx4_fs_t *fs, const char *path, uint64_t *ino)
{
    if (!path || path[0] != '/')
        return -EINVAL;

    uint64_t cur = 1;
    char *copy = strdup(path);
    if (!copy)
        return -ENOMEM;

    char *save = NULL;
    for (char *tok = strtok_r(copy, "/", &save); tok;
         tok = strtok_r(NULL, "/", &save)) {
        if (strcmp(tok, ".") == 0)
            continue;
        if (strcmp(tok, "..") == 0) {
            qnx4_dir_result_t res;
            if (dir_find(fs, cur, "..", &res) == 0)
                cur = res.ino;
            continue;
        }
        qnx4_dir_result_t res;
        int r = dir_find(fs, cur, tok, &res);
        if (r != 0) {
            free(copy);
            return r;
        }
        cur = res.ino;
    }

    free(copy);
    *ino = cur;
    return 0;
}

int qnx4_path_parent(qnx4_fs_t *fs, const char *path, uint64_t *parent,
                     char *name, size_t name_len)
{
    if (!path || path[0] != '/')
        return -EINVAL;

    const char *slash = strrchr(path, '/');
    const char *base = slash ? slash + 1 : path;

    if (*base == 0 || strcmp(base, ".") == 0 || strcmp(base, "..") == 0)
        return -EINVAL;
    if (strlen(base) >= name_len)
        return -ENAMETOOLONG;

    if (slash == path) {
        *parent = 1;
    } else {
        char *prefix = strndup(path, (size_t)(slash - path));
        if (!prefix)
            return -ENOMEM;
        int r = qnx4_path_lookup(fs, prefix, parent);
        free(prefix);
        if (r != 0)
            return r;
    }

    strcpy(name, base);
    return 0;
}

/* ------------------------------------------------------------------ */
/* Inode operations                                                    */
/* ------------------------------------------------------------------ */

int qnx4_stat(qnx4_fs_t *fs, uint64_t ino, struct stat *st)
{
    qnx4_inode_t i;
    uint32_t blk;
    uint8_t ndx;
    int r = load_inode(fs, ino, &i, &blk, &ndx);
    if (r != 0)
        return r;

    memset(st, 0, sizeof(*st));
    st->st_ino = ino;
    st->st_mode = i.i_mode;
    st->st_nlink = i.i_nlink;
    st->st_uid = i.i_uid;
    st->st_gid = i.i_gid;
    st->st_size = i.i_size;
    st->st_atim.tv_sec = i.i_atime;
    st->st_mtim.tv_sec = i.i_mtime;
    st->st_ctim.tv_sec = i.i_ctime;
    st->st_blksize = QNX4_BLOCK_SIZE;

    qnx4_extents_t ex;
    if (extents_load(fs, &i, &ex) == 0) {
        st->st_blocks = (blkcnt_t)(extents_bytes(&ex) / QNX4_BLOCK_SIZE);
        extents_free(&ex);
    } else {
        st->st_blocks = (blkcnt_t)((i.i_size + QNX4_BLOCK_SIZE - 1) / QNX4_BLOCK_SIZE);
    }
    return 0;
}

int qnx4_read(qnx4_fs_t *fs, uint64_t ino, void *buf, size_t size, off_t off)
{
    qnx4_inode_t i;
    uint32_t blk;
    uint8_t ndx;
    int r = load_inode(fs, ino, &i, &blk, &ndx);
    if (r != 0)
        return r;
    if (off < 0)
        return -EINVAL;
    if ((uint64_t)off >= i.i_size)
        return 0;
    if ((uint64_t)off + size > i.i_size)
        size = (size_t)(i.i_size - (uint64_t)off);
    if (size == 0)
        return 0;

    qnx4_extents_t ex;
    r = extents_load(fs, &i, &ex);
    if (r != 0)
        return r;
    r = fs_read_existing(fs, &ex, (uint64_t)off, buf, size);
    extents_free(&ex);
    return r == 0 ? (int)size : r;
}

int qnx4_write(qnx4_fs_t *fs, uint64_t ino, const void *buf, size_t size, off_t off)
{
    if (fs->read_only)
        return -EROFS;
    if (off < 0)
        return -EINVAL;

    qnx4_inode_t i;
    uint32_t blk;
    uint8_t ndx;
    int r = load_inode(fs, ino, &i, &blk, &ndx);
    if (r != 0)
        return r;
    if (!S_ISREG(i.i_mode) && !S_ISLNK(i.i_mode))
        return -EINVAL;

    qnx4_extents_t ex;
    r = extents_load(fs, &i, &ex);
    if (r != 0)
        return r;

    uint64_t need = (uint64_t)off + size;
    if (need > extents_bytes(&ex)) {
        r = extend_file(fs, &i, &ex, need);
        if (r == 0)
            r = extents_store(fs, &i, blk, ndx, &ex);
        if (r != 0) {
            extents_free(&ex);
            return r;
        }
    }

    if ((uint64_t)off > i.i_size) {
        r = zero_range(fs, &ex, i.i_size, (uint64_t)off - i.i_size);
        if (r != 0) {
            extents_free(&ex);
            return r;
        }
    }

    r = fs_write_existing(fs, &ex, (uint64_t)off, buf, size);
    if (r == 0) {
        if (need > i.i_size)
            i.i_size = (uint32_t)need;
        i.i_mtime = i.i_ctime = (uint32_t)time(NULL);
        i.i_status |= QNX4FS_FILE_MODIFIED;
        r = write_inode_raw(fs, blk, ndx, &i);
    }
    extents_free(&ex);

    if (fs->bitmap_dirty)
        bitmap_flush(fs);
    return r == 0 ? (int)size : r;
}

int qnx4_truncate(qnx4_fs_t *fs, uint64_t ino, off_t size)
{
    if (fs->read_only)
        return -EROFS;
    if (size < 0)
        return -EINVAL;

    qnx4_inode_t i;
    uint32_t blk;
    uint8_t ndx;
    int r = load_inode(fs, ino, &i, &blk, &ndx);
    if (r != 0)
        return r;
    if (!S_ISREG(i.i_mode) && !S_ISLNK(i.i_mode))
        return -EINVAL;

    qnx4_extents_t ex;
    r = extents_load(fs, &i, &ex);
    if (r != 0)
        return r;

    uint64_t newsize = (uint64_t)size;
    uint64_t alloc = extents_bytes(&ex);

    if (newsize > alloc) {
        r = extend_file(fs, &i, &ex, newsize);
        if (r == 0)
            r = extents_store(fs, &i, blk, ndx, &ex);
    } else if (newsize > i.i_size) {
        r = zero_range(fs, &ex, i.i_size, newsize - i.i_size);
    } else if (newsize < i.i_size) {
        uint64_t keep = (newsize + QNX4_BLOCK_SIZE - 1) / QNX4_BLOCK_SIZE;
        qnx4_extents_t nex;
        extents_init(&nex);
        uint64_t pos = 0;

        for (size_t k = 0; k < ex.count; k++) {
            uint32_t b = ex.items[k].xtnt_blk;
            uint32_t s = ex.items[k].xtnt_size;
            if (pos >= keep) {
                for (uint32_t j = 0; j < s; j++)
                    free_block(fs, b + j);
            } else {
                uint32_t n = (uint32_t)(keep - pos);
                if (n > s)
                    n = s;
                if (n > 0) {
                    r = extents_add(&nex, b, n);
                    if (r != 0)
                        break;
                }
                for (uint32_t j = n; j < s; j++)
                    free_block(fs, b + j);
            }
            pos += s;
        }
        if (r == 0)
            r = extents_store(fs, &i, blk, ndx, &nex);
        extents_free(&nex);
    }

    if (r == 0) {
        i.i_size = (uint32_t)newsize;
        i.i_mtime = i.i_ctime = (uint32_t)time(NULL);
        i.i_status |= QNX4FS_FILE_MODIFIED;
        r = write_inode_raw(fs, blk, ndx, &i);
    }
    extents_free(&ex);

    if (fs->bitmap_dirty)
        bitmap_flush(fs);
    return r;
}

int qnx4_chmod(qnx4_fs_t *fs, uint64_t ino, mode_t mode)
{
    if (fs->read_only)
        return -EROFS;
    qnx4_inode_t i;
    uint32_t blk;
    uint8_t ndx;
    int r = load_inode(fs, ino, &i, &blk, &ndx);
    if (r != 0)
        return r;
    i.i_mode = (uint16_t)((i.i_mode & S_IFMT) | (mode & 07777));
    i.i_ctime = (uint32_t)time(NULL);
    i.i_status |= QNX4FS_FILE_MODIFIED;
    return write_inode_raw(fs, blk, ndx, &i);
}

int qnx4_chown(qnx4_fs_t *fs, uint64_t ino, uid_t uid, gid_t gid)
{
    if (fs->read_only)
        return -EROFS;
    qnx4_inode_t i;
    uint32_t blk;
    uint8_t ndx;
    int r = load_inode(fs, ino, &i, &blk, &ndx);
    if (r != 0)
        return r;
    if (uid != (uid_t)-1)
        i.i_uid = (uint16_t)uid;
    if (gid != (gid_t)-1)
        i.i_gid = (uint16_t)gid;
    i.i_ctime = (uint32_t)time(NULL);
    i.i_status |= QNX4FS_FILE_MODIFIED;
    return write_inode_raw(fs, blk, ndx, &i);
}

int qnx4_utimens(qnx4_fs_t *fs, uint64_t ino, const struct timespec tv[2])
{
    if (fs->read_only)
        return -EROFS;
    qnx4_inode_t i;
    uint32_t blk;
    uint8_t ndx;
    int r = load_inode(fs, ino, &i, &blk, &ndx);
    if (r != 0)
        return r;
    if (tv) {
        i.i_atime = (uint32_t)tv[0].tv_sec;
        i.i_mtime = (uint32_t)tv[1].tv_sec;
    }
    i.i_ctime = (uint32_t)time(NULL);
    i.i_status |= QNX4FS_FILE_MODIFIED;
    return write_inode_raw(fs, blk, ndx, &i);
}

int qnx4_readlink(qnx4_fs_t *fs, uint64_t ino, char *buf, size_t size)
{
    qnx4_inode_t i;
    uint32_t blk;
    uint8_t ndx;
    int r = load_inode(fs, ino, &i, &blk, &ndx);
    if (r != 0)
        return r;
    if (!S_ISLNK(i.i_mode))
        return -EINVAL;
    if (size == 0)
        return 0;

    size_t n = i.i_size;
    if (n >= size)
        n = size - 1;

    qnx4_extents_t ex;
    r = extents_load(fs, &i, &ex);
    if (r != 0)
        return r;
    r = fs_read_existing(fs, &ex, 0, buf, n);
    extents_free(&ex);
    if (r != 0)
        return r;
    buf[n] = 0;
    return 0;
}

/* ------------------------------------------------------------------ */
/* Directory iteration                                                 */
/* ------------------------------------------------------------------ */

int qnx4_readdir(qnx4_fs_t *fs, uint64_t ino, qnx4_dir_cb cb, void *ctx)
{
    qnx4_inode_t dir;
    uint32_t dblk;
    uint8_t dndx;
    int r = load_inode(fs, ino, &dir, &dblk, &dndx);
    if (r != 0)
        return r;
    if (!S_ISDIR(dir.i_mode))
        return -ENOTDIR;

    qnx4_extents_t ex;
    r = extents_load(fs, &dir, &ex);
    if (r != 0)
        return r;

    for (size_t off = 0; off + QNX4_DIR_ENTRY_SIZE <= dir.i_size;
         off += QNX4_DIR_ENTRY_SIZE) {
        uint32_t lb = (uint32_t)(off / QNX4_BLOCK_SIZE);
        uint8_t idx = (uint8_t)((off % QNX4_BLOCK_SIZE) / QNX4_DIR_ENTRY_SIZE);
        uint32_t pb;
        if (map_lblock(&ex, lb, &pb) != 0)
            break;

        qnx4_dirent_t e;
        if (read_dirent_raw(fs, pb, idx, &e) != 0)
            continue;

        uint8_t st = e.raw[63];
        if (!(st & (QNX4FS_FILE_USED | QNX4FS_FILE_LINK)))
            continue;

        const char *name;
        size_t nl;
        if (st & QNX4FS_FILE_LINK) {
            name = e.link.l_fname;
            nl = strnlen(name, QNX4_NAME_MAX);
        } else {
            name = e.inode.i_fname;
            nl = strnlen(name, QNX4_SHORT_NAME_MAX);
        }
        if (nl == 0)
            continue;

        char nbuf[QNX4_NAME_MAX + 1];
        memcpy(nbuf, name, nl);
        nbuf[nl] = 0;

        uint64_t eino;
        mode_t mode;
        r = resolve_entry(fs, &e, pb, idx, &eino, &mode);
        if (r != 0)
            continue;

        r = cb(ctx, nbuf, eino, mode);
        if (r != 0) {
            extents_free(&ex);
            return r;
        }
    }

    extents_free(&ex);
    return 0;
}

/* ------------------------------------------------------------------ */
/* Directory mutation                                                  */
/* ------------------------------------------------------------------ */

static int add_link_entry(qnx4_fs_t *fs, uint64_t parent, const char *name,
                          uint32_t iblk, uint8_t indx)
{
    qnx4_dirent_t e;
    memset(&e, 0, sizeof(e));
    size_t n = strlen(name);
    memcpy(e.link.l_fname, name, n);
    e.link.l_inode_blk = iblk;
    e.link.l_inode_ndx = indx;
    e.link.l_status = QNX4FS_FILE_LINK;
    return dir_add(fs, parent, &e);
}

int qnx4_create(qnx4_fs_t *fs, uint64_t parent, const char *name, mode_t mode,
                uid_t uid, gid_t gid, uint64_t *out_ino)
{
    if (fs->read_only)
        return -EROFS;
    if (!valid_name(name))
        return -EINVAL;

    qnx4_dir_result_t res;
    if (dir_find(fs, parent, name, &res) == 0)
        return -EEXIST;

    qnx4_inode_t ino;
    memset(&ino, 0, sizeof(ino));
    ino.i_ftime = ino.i_mtime = ino.i_atime = ino.i_ctime = (uint32_t)time(NULL);
    ino.i_mode = (uint16_t)(S_IFREG | (mode & 07777));
    ino.i_uid = (uint16_t)uid;
    ino.i_gid = (uint16_t)gid;
    ino.i_nlink = 1;
    ino.i_status = QNX4FS_FILE_USED | QNX4FS_FILE_INODE | QNX4FS_FILE_MODIFIED;

    uint32_t iblk;
    uint8_t indx;
    int r = inode_alloc(fs, &ino, &iblk, &indx);
    if (r != 0)
        return r;

    r = add_link_entry(fs, parent, name, iblk, indx);
    if (r != 0) {
        inode_free(fs, iblk, indx);
        return r;
    }

    if (out_ino)
        *out_ino = ino_encode(iblk, indx);
    if (fs->bitmap_dirty)
        bitmap_flush(fs);
    return 0;
}

int qnx4_mkdir(qnx4_fs_t *fs, uint64_t parent, const char *name, mode_t mode,
               uid_t uid, gid_t gid, uint64_t *out_ino)
{
    if (fs->read_only)
        return -EROFS;
    if (!valid_name(name))
        return -EINVAL;

    qnx4_dir_result_t res;
    if (dir_find(fs, parent, name, &res) == 0)
        return -EEXIST;

    qnx4_inode_t pino;
    uint32_t pblk;
    uint8_t pndx;
    int r = load_inode(fs, parent, &pino, &pblk, &pndx);
    if (r != 0)
        return r;
    if (!S_ISDIR(pino.i_mode))
        return -ENOTDIR;

    uint32_t data_blk;
    r = alloc_block(fs, &data_blk);
    if (r != 0)
        return r;
    if (zero_block(fs, data_blk) != 0) {
        free_block(fs, data_blk);
        return -EIO;
    }

    qnx4_inode_t ino;
    memset(&ino, 0, sizeof(ino));
    ino.i_size = QNX4_BLOCK_SIZE;
    ino.i_first_xtnt.xtnt_blk = data_blk;
    ino.i_first_xtnt.xtnt_size = 1;
    ino.i_num_xtnts = 1;
    ino.i_ftime = ino.i_mtime = ino.i_atime = ino.i_ctime = (uint32_t)time(NULL);
    ino.i_mode = (uint16_t)(S_IFDIR | (mode & 07777));
    ino.i_uid = (uint16_t)uid;
    ino.i_gid = (uint16_t)gid;
    ino.i_nlink = 2;
    ino.i_status = QNX4FS_FILE_USED | QNX4FS_FILE_INODE | QNX4FS_FILE_MODIFIED;

    uint32_t iblk;
    uint8_t indx;
    r = inode_alloc(fs, &ino, &iblk, &indx);
    if (r != 0) {
        free_block(fs, data_blk);
        return r;
    }

    qnx4_dirent_t dot, dotdot;
    memset(&dot, 0, sizeof(dot));
    memset(&dotdot, 0, sizeof(dotdot));
    dot.link.l_fname[0] = '.';
    dot.link.l_inode_blk = iblk;
    dot.link.l_inode_ndx = indx;
    dot.link.l_status = QNX4FS_FILE_LINK;
    dotdot.link.l_fname[0] = '.';
    dotdot.link.l_fname[1] = '.';
    dotdot.link.l_inode_blk = pblk;
    dotdot.link.l_inode_ndx = pndx;
    dotdot.link.l_status = QNX4FS_FILE_LINK;

    uint8_t blkdata[QNX4_BLOCK_SIZE];
    memset(blkdata, 0, sizeof(blkdata));
    memcpy(blkdata, &dot, sizeof(dot));
    memcpy(blkdata + QNX4_DIR_ENTRY_SIZE, &dotdot, sizeof(dotdot));
    if (write_block(fs, data_blk, blkdata) != 0) {
        free_block(fs, data_blk);
        inode_free(fs, iblk, indx);
        return -EIO;
    }

    r = add_link_entry(fs, parent, name, iblk, indx);
    if (r != 0) {
        free_block(fs, data_blk);
        inode_free(fs, iblk, indx);
        return r;
    }

    pino.i_nlink++;
    pino.i_mtime = pino.i_ctime = (uint32_t)time(NULL);
    pino.i_status |= QNX4FS_FILE_MODIFIED;
    r = write_inode_raw(fs, pblk, pndx, &pino);

    if (out_ino)
        *out_ino = ino_encode(iblk, indx);
    if (fs->bitmap_dirty)
        bitmap_flush(fs);
    return r;
}

int qnx4_unlink(qnx4_fs_t *fs, uint64_t parent, const char *name)
{
    if (fs->read_only)
        return -EROFS;
    if (strcmp(name, ".bitmap") == 0 || strcmp(name, ".inodes") == 0)
        return -EPERM;

    qnx4_dir_result_t res;
    int r = dir_find(fs, parent, name, &res);
    if (r != 0)
        return r;
    if (S_ISDIR(res.inode.i_mode))
        return -EISDIR;

    if (res.is_link) {
        qnx4_inode_t t = res.inode;
        uint32_t tblk = res.ino_blk;
        uint8_t tndx = res.ino_ndx;

        if (t.i_nlink > 0)
            t.i_nlink--;

        if (t.i_nlink == 0) {
            r = extents_free_blocks(fs, &t, tblk, tndx);
            if (r != 0)
                return r;
            inode_free(fs, tblk, tndx);
        } else {
            t.i_ctime = (uint32_t)time(NULL);
            t.i_status |= QNX4FS_FILE_MODIFIED;
            r = write_inode_raw(fs, tblk, tndx, &t);
            if (r != 0)
                return r;
        }
    } else {
        qnx4_inode_t t = res.inode;
        uint32_t tblk = res.ent_blk;
        uint8_t tndx = res.ent_ndx;

        if (t.i_nlink > 1) {
            uint32_t nblk;
            uint8_t nndx;
            r = move_inode_to_table(fs, res.ent_blk, res.ent_ndx, &nblk, &nndx);
            if (r != 0)
                return r;
            r = load_inode_at(fs, nblk, nndx, &t, &nblk, &nndx);
            if (r != 0)
                return r;
            if (t.i_nlink > 0)
                t.i_nlink--;
            if (t.i_nlink == 0) {
                r = extents_free_blocks(fs, &t, nblk, nndx);
                if (r != 0)
                    return r;
                inode_free(fs, nblk, nndx);
            } else {
                t.i_ctime = (uint32_t)time(NULL);
                t.i_status |= QNX4FS_FILE_MODIFIED;
                r = write_inode_raw(fs, nblk, nndx, &t);
                if (r != 0)
                    return r;
            }
        } else {
            r = extents_free_blocks(fs, &t, tblk, tndx);
            if (r != 0)
                return r;
        }
    }

    r = dir_remove(fs, parent, name, NULL);
    if (fs->bitmap_dirty)
        bitmap_flush(fs);
    return r;
}

int qnx4_rmdir(qnx4_fs_t *fs, uint64_t parent, const char *name)
{
    if (fs->read_only)
        return -EROFS;

    qnx4_dir_result_t res;
    int r = dir_find(fs, parent, name, &res);
    if (r != 0)
        return r;
    if (!S_ISDIR(res.inode.i_mode))
        return -ENOTDIR;

    qnx4_extents_t ex;
    r = extents_load(fs, &res.inode, &ex);
    if (r != 0)
        return r;

    for (size_t off = 0; off + QNX4_DIR_ENTRY_SIZE <= res.inode.i_size;
         off += QNX4_DIR_ENTRY_SIZE) {
        uint32_t lb = (uint32_t)(off / QNX4_BLOCK_SIZE);
        uint8_t idx = (uint8_t)((off % QNX4_BLOCK_SIZE) / QNX4_DIR_ENTRY_SIZE);
        uint32_t pb;
        if (map_lblock(&ex, lb, &pb) != 0)
            break;
        qnx4_dirent_t e;
        if (read_dirent_raw(fs, pb, idx, &e) != 0)
            continue;
        uint8_t st = e.raw[63];
        if (!(st & (QNX4FS_FILE_USED | QNX4FS_FILE_LINK)))
            continue;
        const char *n;
        size_t nl;
        if (st & QNX4FS_FILE_LINK) {
            n = e.link.l_fname;
            nl = strnlen(n, QNX4_NAME_MAX);
        } else {
            n = e.inode.i_fname;
            nl = strnlen(n, QNX4_SHORT_NAME_MAX);
        }
        if ((nl == 1 && n[0] == '.') ||
            (nl == 2 && n[0] == '.' && n[1] == '.'))
            continue;
        extents_free(&ex);
        return -ENOTEMPTY;
    }
    extents_free(&ex);

    if (res.is_link) {
        qnx4_inode_t t = res.inode;
        uint32_t tblk = res.ino_blk;
        uint8_t tndx = res.ino_ndx;
        r = extents_free_blocks(fs, &t, tblk, tndx);
        if (r != 0)
            return r;
        inode_free(fs, tblk, tndx);
    } else {
        qnx4_inode_t t = res.inode;
        r = extents_free_blocks(fs, &t, res.ent_blk, res.ent_ndx);
        if (r != 0)
            return r;
    }

    r = dir_remove(fs, parent, name, NULL);
    if (r != 0)
        return r;

    qnx4_inode_t pino;
    uint32_t pblk;
    uint8_t pndx;
    r = load_inode(fs, parent, &pino, &pblk, &pndx);
    if (r == 0 && pino.i_nlink > 0) {
        pino.i_nlink--;
        pino.i_mtime = pino.i_ctime = (uint32_t)time(NULL);
        pino.i_status |= QNX4FS_FILE_MODIFIED;
        write_inode_raw(fs, pblk, pndx, &pino);
    }

    if (fs->bitmap_dirty)
        bitmap_flush(fs);
    return 0;
}

int qnx4_rename(qnx4_fs_t *fs, uint64_t old_parent, const char *old_name,
                uint64_t new_parent, const char *new_name, unsigned int flags)
{
    if (fs->read_only)
        return -EROFS;
    if (flags & ~RENAME_NOREPLACE)
        return -EINVAL;
    if (!valid_name(old_name) || !valid_name(new_name))
        return -EINVAL;
    if (strcmp(old_name, ".bitmap") == 0 || strcmp(old_name, ".inodes") == 0)
        return -EPERM;
    if (strcmp(new_name, ".bitmap") == 0 || strcmp(new_name, ".inodes") == 0)
        return -EPERM;

    if (old_parent == new_parent && strcmp(old_name, new_name) == 0)
        return 0;

    qnx4_dir_result_t src;
    int r = dir_find(fs, old_parent, old_name, &src);
    if (r != 0)
        return r;

    qnx4_dir_result_t dst;
    int dst_exists = (dir_find(fs, new_parent, new_name, &dst) == 0);

    if (dst_exists && dst.ino == src.ino) {
        return dir_remove(fs, old_parent, old_name, NULL);
    }

    if (dst_exists) {
        if (flags & RENAME_NOREPLACE)
            return -EEXIST;
        if (S_ISDIR(src.inode.i_mode) && !S_ISDIR(dst.inode.i_mode))
            return -ENOTDIR;
        if (!S_ISDIR(src.inode.i_mode) && S_ISDIR(dst.inode.i_mode))
            return -EISDIR;
        if (S_ISDIR(dst.inode.i_mode)) {
            r = qnx4_rmdir(fs, new_parent, new_name);
        } else {
            r = qnx4_unlink(fs, new_parent, new_name);
        }
        if (r != 0)
            return r;
    }

    if (S_ISDIR(src.inode.i_mode)) {
        if (is_descendant(fs, src.ino, new_parent))
            return -EINVAL;
    }

    uint32_t iblk;
    uint8_t indx;
    qnx4_inode_t ino = src.inode;

    if (src.is_link) {
        iblk = src.ino_blk;
        indx = src.ino_ndx;
    } else {
        r = move_inode_to_table(fs, src.ent_blk, src.ent_ndx, &iblk, &indx);
        if (r != 0)
            return r;
        r = load_inode_at(fs, iblk, indx, &ino, &iblk, &indx);
        if (r != 0)
            return r;
    }

    r = add_link_entry(fs, new_parent, new_name, iblk, indx);
    if (r != 0)
        return r;

    r = dir_remove(fs, old_parent, old_name, NULL);
    if (r != 0)
        return r;

    if (S_ISDIR(ino.i_mode)) {
        qnx4_inode_t pino;
        uint32_t pblk;
        uint8_t pndx;
        r = load_inode(fs, new_parent, &pino, &pblk, &pndx);
        if (r != 0)
            return r;
        r = update_dir_link(fs, &ino, 1, pblk, pndx);
        if (r != 0)
            return r;

        if (old_parent != new_parent) {
            qnx4_inode_t op;
            uint32_t oblk;
            uint8_t ondx;
            if (load_inode(fs, old_parent, &op, &oblk, &ondx) == 0 && op.i_nlink > 0) {
                op.i_nlink--;
                op.i_mtime = op.i_ctime = (uint32_t)time(NULL);
                op.i_status |= QNX4FS_FILE_MODIFIED;
                write_inode_raw(fs, oblk, ondx, &op);
            }
            pino.i_nlink++;
            pino.i_mtime = pino.i_ctime = (uint32_t)time(NULL);
            pino.i_status |= QNX4FS_FILE_MODIFIED;
            write_inode_raw(fs, pblk, pndx, &pino);
        }
    }

    ino.i_ctime = (uint32_t)time(NULL);
    ino.i_status |= QNX4FS_FILE_MODIFIED;
    r = write_inode_raw(fs, iblk, indx, &ino);

    if (fs->bitmap_dirty)
        bitmap_flush(fs);
    return r;
}

int qnx4_link(qnx4_fs_t *fs, uint64_t parent, const char *name, uint64_t target)
{
    if (fs->read_only)
        return -EROFS;
    if (!valid_name(name))
        return -EINVAL;

    qnx4_dir_result_t res;
    if (dir_find(fs, parent, name, &res) == 0)
        return -EEXIST;

    qnx4_inode_t ino;
    uint32_t blk;
    uint8_t ndx;
    int r = load_inode(fs, target, &ino, &blk, &ndx);
    if (r != 0)
        return r;
    if (S_ISDIR(ino.i_mode))
        return -EPERM;

    qnx4_dirent_t e;
    r = read_dirent_raw(fs, blk, ndx, &e);
    if (r != 0)
        return r;

    /*
     * The inode number encodes the location of the inode data.  If that
     * location is already inside .inodes, there is nothing to move; the
     * file was created by us (or is a normal link entry).  Only a
     * short-name inode stored directly in a directory entry needs to be
     * moved into .inodes before a second link can be added.
     */
    uint32_t ino_lb;
    if (map_pblock(&fs->inode_file_extents, blk, &ino_lb) != 0) {
        r = move_inode_to_table(fs, blk, ndx, &blk, &ndx);
        if (r != 0)
            return r;
        r = load_inode_at(fs, blk, ndx, &ino, &blk, &ndx);
        if (r != 0)
            return r;
    }

    r = add_link_entry(fs, parent, name, blk, ndx);
    if (r != 0)
        return r;

    ino.i_nlink++;
    ino.i_ctime = (uint32_t)time(NULL);
    ino.i_status |= QNX4FS_FILE_MODIFIED;
    r = write_inode_raw(fs, blk, ndx, &ino);

    if (fs->bitmap_dirty)
        bitmap_flush(fs);
    return r;
}

int qnx4_symlink(qnx4_fs_t *fs, uint64_t parent, const char *name,
                 const char *target, uid_t uid, gid_t gid, uint64_t *out_ino)
{
    if (fs->read_only)
        return -EROFS;
    if (!valid_name(name))
        return -EINVAL;

    qnx4_dir_result_t res;
    if (dir_find(fs, parent, name, &res) == 0)
        return -EEXIST;

    size_t tlen = strlen(target);
    if (tlen > 4096)
        return -ENAMETOOLONG;

    qnx4_inode_t ino;
    memset(&ino, 0, sizeof(ino));
    ino.i_ftime = ino.i_mtime = ino.i_atime = ino.i_ctime = (uint32_t)time(NULL);
    ino.i_mode = (uint16_t)(S_IFLNK | 0777);
    ino.i_uid = (uint16_t)uid;
    ino.i_gid = (uint16_t)gid;
    ino.i_nlink = 1;
    ino.i_status = QNX4FS_FILE_USED | QNX4FS_FILE_INODE | QNX4FS_FILE_MODIFIED;

    uint32_t iblk;
    uint8_t indx;
    int r = inode_alloc(fs, &ino, &iblk, &indx);
    if (r != 0)
        return r;

    r = qnx4_write(fs, ino_encode(iblk, indx), target, tlen, 0);
    if (r < 0) {
        inode_free(fs, iblk, indx);
        return r;
    }

    r = add_link_entry(fs, parent, name, iblk, indx);
    if (r != 0) {
        qnx4_inode_t tmp;
        uint32_t tb;
        uint8_t tn;
        if (load_inode(fs, ino_encode(iblk, indx), &tmp, &tb, &tn) == 0)
            extents_free_blocks(fs, &tmp, tb, tn);
        inode_free(fs, iblk, indx);
        return r;
    }

    if (out_ino)
        *out_ino = ino_encode(iblk, indx);
    if (fs->bitmap_dirty)
        bitmap_flush(fs);
    return 0;
}

int qnx4_statfs(qnx4_fs_t *fs, struct statvfs *st)
{
    memset(st, 0, sizeof(*st));
    st->f_bsize = QNX4_BLOCK_SIZE;
    st->f_frsize = QNX4_BLOCK_SIZE;
    st->f_blocks = fs->total_blocks;

    uint64_t free_blocks = 0;
    for (uint32_t b = 1; b <= fs->total_blocks; b++) {
        if (!bitmap_test(fs, b))
            free_blocks++;
    }
    st->f_bfree = free_blocks;
    st->f_bavail = free_blocks;

    uint64_t files = fs->inode_file_inode.i_size / QNX4_DIR_ENTRY_SIZE;
    uint64_t free_inodes = 0;
    for (uint64_t i = 1; i < files; i++) {
        qnx4_inode_t ino;
        if (inode_file_read(fs, (uint32_t)i, &ino) == 0 && ino.i_status == 0)
            free_inodes++;
    }
    st->f_files = files;
    st->f_ffree = free_inodes;
    st->f_favail = free_inodes;
    st->f_namemax = QNX4_NAME_MAX;
    return 0;
}
