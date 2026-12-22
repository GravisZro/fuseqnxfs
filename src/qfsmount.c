/*
 * qfsmount.c - FUSE front-end for the QNX4 filesystem driver.
 */
#define FUSE_USE_VERSION 35

#include "qnx4.h"

#include <errno.h>
#include <fcntl.h>
#include <fuse3/fuse.h>
#include <limits.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

static qnx4_fs_t *g_fs;
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;

#define LOCK()   pthread_mutex_lock(&g_lock)
#define UNLOCK() pthread_mutex_unlock(&g_lock)

struct rd_ctx {
    void            *buf;
    fuse_fill_dir_t  filler;
};

static int rd_cb(void *ctx, const char *name, uint64_t ino, mode_t mode)
{
    struct rd_ctx *c = ctx;
    struct stat st;
    memset(&st, 0, sizeof(st));
    st.st_ino = ino;
    st.st_mode = mode;
    return c->filler(c->buf, name, &st, 0, 0) ? 1 : 0;
}

static int qfs_getattr(const char *path, struct stat *st, struct fuse_file_info *fi)
{
    (void)fi;
    LOCK();
    uint64_t ino;
    int r = qnx4_path_lookup(g_fs, path, &ino);
    if (r == 0)
        r = qnx4_stat(g_fs, ino, st);
    UNLOCK();
    return r;
}

static int qfs_readlink(const char *path, char *buf, size_t size)
{
    LOCK();
    uint64_t ino;
    int r = qnx4_path_lookup(g_fs, path, &ino);
    if (r == 0)
        r = qnx4_readlink(g_fs, ino, buf, size);
    UNLOCK();
    return r;
}

static int qfs_mknod(const char *path, mode_t mode, dev_t rdev)
{
    (void)rdev;
    if (!S_ISREG(mode))
        return -EPERM;

    char name[QNX4_NAME_MAX + 1];
    uint64_t parent;
    LOCK();
    int r = qnx4_path_parent(g_fs, path, &parent, name, sizeof(name));
    if (r == 0) {
        struct fuse_context *ctx = fuse_get_context();
        r = qnx4_create(g_fs, parent, name, mode, ctx->uid, ctx->gid, NULL);
    }
    UNLOCK();
    return r;
}

static int qfs_mkdir(const char *path, mode_t mode)
{
    char name[QNX4_NAME_MAX + 1];
    uint64_t parent;
    LOCK();
    int r = qnx4_path_parent(g_fs, path, &parent, name, sizeof(name));
    if (r == 0) {
        struct fuse_context *ctx = fuse_get_context();
        r = qnx4_mkdir(g_fs, parent, name, mode, ctx->uid, ctx->gid, NULL);
    }
    UNLOCK();
    return r;
}

static int qfs_unlink(const char *path)
{
    char name[QNX4_NAME_MAX + 1];
    uint64_t parent;
    LOCK();
    int r = qnx4_path_parent(g_fs, path, &parent, name, sizeof(name));
    if (r == 0)
        r = qnx4_unlink(g_fs, parent, name);
    UNLOCK();
    return r;
}

static int qfs_rmdir(const char *path)
{
    char name[QNX4_NAME_MAX + 1];
    uint64_t parent;
    LOCK();
    int r = qnx4_path_parent(g_fs, path, &parent, name, sizeof(name));
    if (r == 0)
        r = qnx4_rmdir(g_fs, parent, name);
    UNLOCK();
    return r;
}

static int qfs_symlink(const char *target, const char *linkpath)
{
    char name[QNX4_NAME_MAX + 1];
    uint64_t parent;
    LOCK();
    int r = qnx4_path_parent(g_fs, linkpath, &parent, name, sizeof(name));
    if (r == 0) {
        struct fuse_context *ctx = fuse_get_context();
        r = qnx4_symlink(g_fs, parent, name, target, ctx->uid, ctx->gid, NULL);
    }
    UNLOCK();
    return r;
}

static int qfs_rename(const char *from, const char *to, unsigned int flags)
{
    char oname[QNX4_NAME_MAX + 1];
    char nname[QNX4_NAME_MAX + 1];
    uint64_t oparent, nparent;
    LOCK();
    int r = qnx4_path_parent(g_fs, from, &oparent, oname, sizeof(oname));
    if (r == 0)
        r = qnx4_path_parent(g_fs, to, &nparent, nname, sizeof(nname));
    if (r == 0)
        r = qnx4_rename(g_fs, oparent, oname, nparent, nname, flags);
    UNLOCK();
    return r;
}

static int qfs_link(const char *from, const char *to)
{
    char name[QNX4_NAME_MAX + 1];
    uint64_t parent, target;
    LOCK();
    int r = qnx4_path_lookup(g_fs, from, &target);
    if (r == 0)
        r = qnx4_path_parent(g_fs, to, &parent, name, sizeof(name));
    if (r == 0)
        r = qnx4_link(g_fs, parent, name, target);
    UNLOCK();
    return r;
}

static int qfs_chmod(const char *path, mode_t mode, struct fuse_file_info *fi)
{
    (void)fi;
    LOCK();
    uint64_t ino;
    int r = qnx4_path_lookup(g_fs, path, &ino);
    if (r == 0)
        r = qnx4_chmod(g_fs, ino, mode);
    UNLOCK();
    return r;
}

static int qfs_chown(const char *path, uid_t uid, gid_t gid, struct fuse_file_info *fi)
{
    (void)fi;
    LOCK();
    uint64_t ino;
    int r = qnx4_path_lookup(g_fs, path, &ino);
    if (r == 0)
        r = qnx4_chown(g_fs, ino, uid, gid);
    UNLOCK();
    return r;
}

static int qfs_truncate(const char *path, off_t size, struct fuse_file_info *fi)
{
    (void)fi;
    LOCK();
    uint64_t ino;
    int r = qnx4_path_lookup(g_fs, path, &ino);
    if (r == 0)
        r = qnx4_truncate(g_fs, ino, size);
    UNLOCK();
    return r;
}

static int qfs_utimens(const char *path, const struct timespec tv[2],
                       struct fuse_file_info *fi)
{
    (void)fi;
    LOCK();
    uint64_t ino;
    int r = qnx4_path_lookup(g_fs, path, &ino);
    if (r == 0)
        r = qnx4_utimens(g_fs, ino, tv);
    UNLOCK();
    return r;
}

static int qfs_open(const char *path, struct fuse_file_info *fi)
{
    LOCK();
    uint64_t ino;
    int r = qnx4_path_lookup(g_fs, path, &ino);
    if (r == 0) {
        if ((fi->flags & O_ACCMODE) != O_RDONLY && qnx4_is_read_only(g_fs)) {
            r = -EROFS;
        } else if ((fi->flags & O_TRUNC) && !qnx4_is_read_only(g_fs)) {
            r = qnx4_truncate(g_fs, ino, 0);
        }
    }
    UNLOCK();
    return r;
}

static int qfs_read(const char *path, char *buf, size_t size, off_t off,
                    struct fuse_file_info *fi)
{
    (void)fi;
    LOCK();
    uint64_t ino;
    int r = qnx4_path_lookup(g_fs, path, &ino);
    if (r == 0)
        r = qnx4_read(g_fs, ino, buf, size, off);
    UNLOCK();
    return r;
}

static int qfs_write(const char *path, const char *buf, size_t size, off_t off,
                     struct fuse_file_info *fi)
{
    (void)fi;
    LOCK();
    uint64_t ino;
    int r = qnx4_path_lookup(g_fs, path, &ino);
    if (r == 0)
        r = qnx4_write(g_fs, ino, buf, size, off);
    UNLOCK();
    return r;
}

static int qfs_create(const char *path, mode_t mode, struct fuse_file_info *fi)
{
    char name[QNX4_NAME_MAX + 1];
    uint64_t parent;
    LOCK();
    int r = qnx4_path_parent(g_fs, path, &parent, name, sizeof(name));
    if (r == 0) {
        struct fuse_context *ctx = fuse_get_context();
        r = qnx4_create(g_fs, parent, name, mode, ctx->uid, ctx->gid, NULL);
        if (r == 0)
            fi->fh = 0;
    }
    UNLOCK();
    return r;
}

static int qfs_readdir(const char *path, void *buf, fuse_fill_dir_t filler,
                       off_t off, struct fuse_file_info *fi,
                       enum fuse_readdir_flags flags)
{
    (void)off;
    (void)fi;
    (void)flags;

    struct rd_ctx ctx = { buf, filler };
    LOCK();
    uint64_t ino;
    int r = qnx4_path_lookup(g_fs, path, &ino);
    if (r == 0)
        r = qnx4_readdir(g_fs, ino, rd_cb, &ctx);
    UNLOCK();
    return r == 1 ? 0 : r;
}

static int qfs_statfs(const char *path, struct statvfs *st)
{
    (void)path;
    LOCK();
    int r = qnx4_statfs(g_fs, st);
    UNLOCK();
    return r;
}

static int qfs_flush(const char *path, struct fuse_file_info *fi)
{
    (void)path;
    (void)fi;
    LOCK();
    int r = qnx4_sync(g_fs);
    UNLOCK();
    return r;
}

static int qfs_fsync(const char *path, int datasync, struct fuse_file_info *fi)
{
    (void)path;
    (void)datasync;
    (void)fi;
    LOCK();
    int r = qnx4_sync(g_fs);
    UNLOCK();
    return r;
}

static void *qfs_init(struct fuse_conn_info *conn, struct fuse_config *cfg)
{
    (void)conn;
    cfg->use_ino = 1;
    cfg->readdir_ino = 1;
    cfg->kernel_cache = 0;
    cfg->attr_timeout = 0.0;
    cfg->entry_timeout = 0.0;
    cfg->negative_timeout = 0.0;
    return g_fs;
}

static void qfs_destroy(void *private_data)
{
    (void)private_data;
    if (g_fs) {
        qnx4_unmount(g_fs);
        g_fs = NULL;
    }
}

static const struct fuse_operations qfs_ops = {
    .getattr  = qfs_getattr,
    .readlink = qfs_readlink,
    .mknod    = qfs_mknod,
    .mkdir    = qfs_mkdir,
    .unlink   = qfs_unlink,
    .rmdir    = qfs_rmdir,
    .symlink  = qfs_symlink,
    .rename   = qfs_rename,
    .link     = qfs_link,
    .chmod    = qfs_chmod,
    .chown    = qfs_chown,
    .truncate = qfs_truncate,
    .open     = qfs_open,
    .create   = qfs_create,
    .read     = qfs_read,
    .write    = qfs_write,
    .statfs   = qfs_statfs,
    .flush    = qfs_flush,
    .fsync    = qfs_fsync,
    .readdir  = qfs_readdir,
    .init     = qfs_init,
    .destroy  = qfs_destroy,
    .utimens  = qfs_utimens,
};

static void usage(const char *prog)
{
    fprintf(stderr,
            "Usage: %s <qnx4-image> <mountpoint> [FUSE options]\n"
            "\n"
            "Example:\n"
            "  %s qnxbase.qfs /mnt/qfs -o ro\n",
            prog, prog);
}

static int option_is_ro(const char *arg)
{
    /* Match "-o ro", "-oro", "-o,ro", "ro", etc. loosely. */
    if (strcmp(arg, "ro") == 0)
        return 1;
    if (strcmp(arg, "-oro") == 0)
        return 1;
    const char *p = arg;
    while ((p = strstr(p, "ro")) != NULL) {
        char before = (p == arg) ? '\0' : p[-1];
        char after = p[2];
        if ((before == '\0' || before == ',' || before == '=') &&
            (after == '\0' || after == ','))
            return 1;
        p += 2;
    }
    return 0;
}

int main(int argc, char *argv[])
{
    if (argc < 3) {
        usage(argv[0]);
        return 1;
    }

    const char *image = argv[1];
    const char *mountpoint = argv[2];

    int read_only = 0;
    for (int i = 3; i < argc; i++) {
        if (option_is_ro(argv[i]))
            read_only = 1;
    }

    /* Build a FUSE argv: prog, mountpoint, remaining options. */
    char **fargv = calloc((size_t)argc + 1, sizeof(char *));
    if (!fargv)
        return 1;
    int fargc = 0;
    fargv[fargc++] = argv[0];
    fargv[fargc++] = (char *)mountpoint;
    for (int i = 3; i < argc; i++)
        fargv[fargc++] = argv[i];
    fargv[fargc] = NULL;

    int r = qnx4_mount(image, read_only, &g_fs);
    if (r != 0) {
        fprintf(stderr, "%s: cannot open %s: %s\n",
                argv[0], image, strerror(-r));
        free(fargv);
        return 1;
    }

    r = fuse_main(fargc, fargv, &qfs_ops, g_fs);
    free(fargv);

    if (g_fs) {
        qnx4_unmount(g_fs);
        g_fs = NULL;
    }
    return r;
}
