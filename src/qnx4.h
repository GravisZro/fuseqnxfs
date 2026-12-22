/*
 * qnx4.h - QNX4 filesystem on-disk structures and core API.
 *
 * The QNX4 on-disk format is little-endian and uses 512-byte blocks.
 * All on-disk block numbers are 1-based.
 */
#ifndef QNX4_H
#define QNX4_H

#include <stddef.h>
#include <stdint.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/types.h>
#include <time.h>

#define QNX4_BLOCK_SIZE        512u
#define QNX4_DIR_ENTRY_SIZE    64u
#define QNX4_INODES_PER_BLOCK  8u
#define QNX4_MAX_XTNTS_PER_XBLK 60u
#define QNX4_SHORT_NAME_MAX    16u
#define QNX4_NAME_MAX          48u

/* i_status / l_status bits */
#define QNX4FS_FILE_USED       0x01
#define QNX4FS_FILE_MODIFIED   0x02
#define QNX4FS_FILE_BUSY       0x04
#define QNX4FS_FILE_LINK       0x08
#define QNX4FS_FILE_INODE      0x10
#define QNX4FS_FSYS_CLEAN      0x20
#define QNX4FS_FILE_GROWN      0x40

typedef struct __attribute__((packed)) {
    uint32_t xtnt_blk;   /* 1-based first block */
    uint32_t xtnt_size;  /* number of blocks */
} qnx4_xtnt_t;

typedef struct __attribute__((packed)) {
    char     i_fname[QNX4_SHORT_NAME_MAX];
    uint32_t i_size;
    qnx4_xtnt_t i_first_xtnt;
    uint32_t i_xblk;
    uint32_t i_ftime;
    uint32_t i_mtime;
    uint32_t i_atime;
    uint32_t i_ctime;
    uint16_t i_num_xtnts;
    uint16_t i_mode;
    uint16_t i_uid;
    uint16_t i_gid;
    uint16_t i_nlink;
    char     i_zero[4];
    uint8_t  i_type;
    uint8_t  i_status;
} qnx4_inode_t;

typedef struct __attribute__((packed)) {
    char     l_fname[QNX4_NAME_MAX];
    uint32_t l_inode_blk;   /* 1-based block containing the inode entry */
    uint8_t  l_inode_ndx;   /* index within that block (0..7) */
    char     l_spare[10];
    uint8_t  l_status;
} qnx4_link_t;

typedef union __attribute__((packed)) {
    qnx4_inode_t inode;
    qnx4_link_t  link;
    uint8_t      raw[QNX4_DIR_ENTRY_SIZE];
} qnx4_dirent_t;

typedef struct __attribute__((packed)) {
    uint32_t xblk_next_xblk;
    uint32_t xblk_prev_xblk;
    uint8_t  xblk_num_xtnts;
    char     xblk_spare[3];
    int32_t  xblk_num_blocks;
    qnx4_xtnt_t xblk_xtnts[QNX4_MAX_XTNTS_PER_XBLK];
    char     xblk_signature[8];
    qnx4_xtnt_t xblk_first_xtnt;
} qnx4_xblk_t;

typedef struct qnx4_fs qnx4_fs_t;

/* Mount / unmount / sync */
int  qnx4_mount(const char *image_path, int read_only, qnx4_fs_t **out);
void qnx4_unmount(qnx4_fs_t *fs);
int  qnx4_sync(qnx4_fs_t *fs);
int  qnx4_is_read_only(qnx4_fs_t *fs);

/* Path resolution */
int qnx4_path_lookup(qnx4_fs_t *fs, const char *path, uint64_t *ino);
int qnx4_path_parent(qnx4_fs_t *fs, const char *path, uint64_t *parent,
                     char *name, size_t name_len);

/* Inode operations */
int qnx4_stat(qnx4_fs_t *fs, uint64_t ino, struct stat *st);
int qnx4_read(qnx4_fs_t *fs, uint64_t ino, void *buf, size_t size, off_t off);
int qnx4_write(qnx4_fs_t *fs, uint64_t ino, const void *buf, size_t size, off_t off);
int qnx4_truncate(qnx4_fs_t *fs, uint64_t ino, off_t size);
int qnx4_chmod(qnx4_fs_t *fs, uint64_t ino, mode_t mode);
int qnx4_chown(qnx4_fs_t *fs, uint64_t ino, uid_t uid, gid_t gid);
int qnx4_utimens(qnx4_fs_t *fs, uint64_t ino, const struct timespec tv[2]);
int qnx4_readlink(qnx4_fs_t *fs, uint64_t ino, char *buf, size_t size);

/* Directory iteration */
typedef int (*qnx4_dir_cb)(void *ctx, const char *name, uint64_t ino, mode_t mode);
int qnx4_readdir(qnx4_fs_t *fs, uint64_t ino, qnx4_dir_cb cb, void *ctx);

/* Directory mutation */
int qnx4_create(qnx4_fs_t *fs, uint64_t parent, const char *name, mode_t mode,
                uid_t uid, gid_t gid, uint64_t *out_ino);
int qnx4_mkdir(qnx4_fs_t *fs, uint64_t parent, const char *name, mode_t mode,
               uid_t uid, gid_t gid, uint64_t *out_ino);
int qnx4_unlink(qnx4_fs_t *fs, uint64_t parent, const char *name);
int qnx4_rmdir(qnx4_fs_t *fs, uint64_t parent, const char *name);
int qnx4_rename(qnx4_fs_t *fs, uint64_t old_parent, const char *old_name,
                uint64_t new_parent, const char *new_name, unsigned int flags);
int qnx4_link(qnx4_fs_t *fs, uint64_t parent, const char *name, uint64_t target);
int qnx4_symlink(qnx4_fs_t *fs, uint64_t parent, const char *name,
                 const char *target, uid_t uid, gid_t gid, uint64_t *out_ino);
int qnx4_statfs(qnx4_fs_t *fs, struct statvfs *st);

#endif /* QNX4_H */
