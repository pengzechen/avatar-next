/*
   SPDX-License-Identifier: MIT

   Copyright (c) 2026 Avatar OS project
*/

/*
   fs/vfs/vfs.c - small VFS dispatch layer
*/

#include "fs/fs_read.h"
#include "fs/vfs.h"
#include "vfs_internal.h"
#include "fs/pseudofs.h"
#include "linux/fs/path/path.h"
#include "linux/fs/char/pipe.h"
#include "linux/fs/char/pty.h"
#include "linux/io/epoll.h"
#include "linux/io/eventfd.h"
#include "linux/net/ksocket.h"
#include "net/net.h"
#include "linux/syscall_internal.h"
#include "mm/kmalloc.h"
#include "string.h"
#include <ext4.h> /* ext4_readlink(ext4_errno.h 由它带入) */
#include <ext4_errno.h>
/* 跨多次 FS 调用的临界区(目录迭代)；单次 lwext4 调用那层由 --wrap 自动加 */
#include "fs/fs_lock.h"
#include "spinlock.h"

#define VFS_MAX_MOUNTS 12

/*
   named FIFO（S_IFIFO）的最小实现。

   ext4 里落一个普通空文件来占名字，真正的数据走内核 pipe_t；表按绝对路径
   （vfs_open 拿到的已经 resolve 过）登记。GNU make 的默认 jobserver 会
   mkfifo("/tmp/GMfifo...") → open(O_RDWR) → 立刻 unlink，然后在同一个 fd
   上读写令牌；所以这里必须支持 O_RDWR 双向和 unlink 后 fd 继续可用。
*/
#define VFS_FIFO_MAX 16
typedef struct {
    bool used;
    bool unlinked;
    char path[256];
    int pipe_idx;
    int refs; /* 当前 open 数（不含节点自身的 1/1） */
} vfs_fifo_t;
static vfs_fifo_t g_fifos[VFS_FIFO_MAX];
static spinlock_t g_fifo_lock = SPINLOCK_INIT;

static vfs_fifo_t *vfs_fifo_find_locked(const char *path)
{
    for (int i = 0; i < VFS_FIFO_MAX; i++) {
        if (g_fifos[i].used && strcmp(g_fifos[i].path, path) == 0)
            return &g_fifos[i];
    }
    return NULL;
}

static void vfs_fifo_release_entry_locked(vfs_fifo_t *e)
{
    e->used = false;
    e->unlinked = false;
    e->refs = 0;
    e->path[0] = 0;
    e->pipe_idx = -1;
}

static void vfs_fifo_close(int pipe_idx);

static int pseudo_mount_open(const vfs_mount_t *mnt, const char *path, int flags, int mode, vfs_file_t **out);
static int pseudo_mount_stat(const vfs_mount_t *mnt, const char *path, struct kernel_stat *st);
static int pseudo_mount_readlink(const vfs_mount_t *mnt, const char *path, char *buf, size_t bufsz);
static int ext4_mount_open(const vfs_mount_t *mnt, const char *path, int flags, int mode, vfs_file_t **out);
static int ext4_mount_stat(const vfs_mount_t *mnt, const char *path, struct kernel_stat *st);
static int ext4_mount_readlink(const vfs_mount_t *mnt, const char *path, char *buf, size_t bufsz);
static int ext4_mount_unlink(const vfs_mount_t *mnt, const char *path, bool is_dir);
static int ext4_mount_mkdir(const vfs_mount_t *mnt, const char *path, int mode);
static int ext4_mount_rename(const vfs_mount_t *mnt, const char *oldpath, const char *newpath);
static int ext4_mount_chmod(const vfs_mount_t *mnt, const char *path, int mode);
static int ext4_mount_chown(const vfs_mount_t *mnt, const char *path, int uid, int gid);
static int ext4_mount_utimens(const vfs_mount_t *mnt, const char *path, int64_t atime, int64_t mtime,
                                  int64_t ctime);

static const vfs_mount_ops_t pseudo_mount_ops = {
    .open = pseudo_mount_open,
    .stat = pseudo_mount_stat,
    .readlink = pseudo_mount_readlink,
};

static const vfs_mount_ops_t ext4_mount_ops = {
    .open = ext4_mount_open,
    .stat = ext4_mount_stat,
    .readlink = ext4_mount_readlink,
    .unlink = ext4_mount_unlink,
    .mkdir = ext4_mount_mkdir,
    .rename = ext4_mount_rename,
    .chmod = ext4_mount_chmod,
    .chown = ext4_mount_chown,
    .utimens = ext4_mount_utimens,
};

/*
   boot 期可追加一张 FAT 挂载项（vfs_register_fat_mount），其余项仍是静态的。
   path 必须是静态生命周期（fs_init 传的是 FAT_MOUNT_POINT 宏的字面量）。
*/
static vfs_mount_t g_mounts[VFS_MAX_MOUNTS] = {
    { .path = "/dev", .ops = &pseudo_mount_ops, .type = "devtmpfs", .source = "devtmpfs" },
    { .path = "/proc", .ops = &pseudo_mount_ops, .type = "proc", .source = "proc" },
    { .path = "/sys", .ops = &pseudo_mount_ops, .type = "sysfs", .source = "sysfs" },
    { .path = "/", .ops = &ext4_mount_ops, .type = "ext4", .source = "rootfs" },
};
static uint32_t g_mount_count = 4;

static bool mount_path_matches(const char *mnt, const char *path)
{
    size_t len = strlen(mnt);

    if (len == 1 && mnt[0] == '/')
        return path && path[0] == '/';
    if (!path || strncmp(path, mnt, len) != 0)
        return false;
    return path[len] == '\0' || path[len] == '/';
}

static const vfs_mount_t *vfs_find_mount(const char *path)
{
    const vfs_mount_t *best = NULL;
    size_t best_len = 0;

    for (uint32_t i = 0; i < g_mount_count; i++) {
        const char *mnt_path = g_mounts[i].path;
        size_t len = strlen(mnt_path);
        if (len >= best_len && mount_path_matches(mnt_path, path)) {
            best = &g_mounts[i];
            best_len = len;
        }
    }
    return best;
}

void vfs_copy_path(vfs_file_t *file, const char *path)
{
    int i = 0;
    while (path && path[i] && i < (int)sizeof(file->path) - 1) {
        file->path[i] = path[i];
        i++;
    }
    file->path[i] = '\0';
}

vfs_file_t *vfs_alloc_file(void)
{
    vfs_file_t *file = (vfs_file_t *)kmalloc(sizeof(*file));
    if (!file)
        return NULL;
    memset(file, 0, sizeof(*file));
    file->refcnt = 1;
    return file;
}

/*
   vfs_register_fat_mount - 把一个已成功 f_mount 的 FAT 卷接到 VFS 前缀表

   只在 fs_init() 阶段调用（此时还没有任务，不需要锁）。path 必须指向
   静态存储，且不能与现有挂载点重复。
*/
int vfs_register_fat_mount(const char *path)
{
    if (!path || path[0] != '/' || strcmp(path, "/") == 0)
        return -VFS_EINVAL;
    if (path[strlen(path) - 1] == '/')
        return -VFS_EINVAL;

    for (uint32_t i = 0; i < g_mount_count; i++) {
        if (strcmp(g_mounts[i].path, path) == 0)
            return -VFS_EEXIST;
    }
    if (g_mount_count >= VFS_MAX_MOUNTS)
        return -VFS_ENOSPC;

    g_mounts[g_mount_count].path = g_mounts[g_mount_count].path_buf;
    g_mounts[g_mount_count].ops = &fat_mount_ops;
    g_mounts[g_mount_count].type = "vfat";
    g_mounts[g_mount_count].source = "mbr";
    g_mounts[g_mount_count].bdev = NULL;
    g_mounts[g_mount_count].read_only = false;
    strcpy(g_mounts[g_mount_count].path_buf, path);
    g_mount_count++;
    return 0;
}

int vfs_register_ext4_mount(const char *path)
{
    if (!path || path[0] != '/' || strcmp(path, "/") == 0)
        return -VFS_EINVAL;
    if (path[strlen(path) - 1] == '/')
        return -VFS_EINVAL;

    for (uint32_t i = 0; i < g_mount_count; i++) {
        if (strcmp(g_mounts[i].path, path) == 0)
            return -VFS_EEXIST;
    }
    if (g_mount_count >= VFS_MAX_MOUNTS)
        return -VFS_ENOSPC;

    g_mounts[g_mount_count].path = g_mounts[g_mount_count].path_buf;
    g_mounts[g_mount_count].ops = &ext4_mount_ops;
    g_mounts[g_mount_count].type = "ext4";
    g_mounts[g_mount_count].source = "mbr";
    g_mounts[g_mount_count].bdev = NULL;
    g_mounts[g_mount_count].read_only = false;
    strcpy(g_mounts[g_mount_count].path_buf, path);
    g_mount_count++;
    return 0;
}

/*
   动态挂载（mount(2)）。前 4 项是 boot 固定项，只能往后加。
   bdev 只用于 loop 挂载，umount2 时用来找到 loop 设备。
*/
int vfs_mount_add_ext4(const char *path, const char *source, bool read_only, struct ext4_blockdev *bdev)
{
    if (!path || path[0] != '/' || strcmp(path, "/") == 0)
        return -VFS_EINVAL;
    size_t plen = strlen(path);
    if (plen == 0 || plen >= VFS_MOUNT_PATH_MAX || path[plen - 1] == '/')
        return -VFS_EINVAL;
    if (!source || strlen(source) >= VFS_MOUNT_SOURCE_MAX)
        return -VFS_EINVAL;

    for (uint32_t i = 0; i < g_mount_count; i++) {
        if (strcmp(g_mounts[i].path, path) == 0)
            return -VFS_EEXIST;
    }
    if (g_mount_count >= VFS_MAX_MOUNTS)
        return -VFS_ENOSPC;

    vfs_mount_t *m = &g_mounts[g_mount_count];
    memset(m, 0, sizeof(*m));
    strcpy(m->path_buf, path);
    m->path = m->path_buf;
    strcpy(m->source_buf, source);
    m->source = m->source_buf;
    m->ops = &ext4_mount_ops;
    m->type = "ext4";
    m->bdev = bdev;
    m->read_only = read_only;
    g_mount_count++;
    return 0;
}

int vfs_mount_remove(const char *path)
{
    if (!path)
        return -VFS_EINVAL;
    for (uint32_t i = 4; i < g_mount_count; i++) {
        if (strcmp(g_mounts[i].path, path) != 0)
            continue;
        if (i != g_mount_count - 1)
            g_mounts[i] = g_mounts[g_mount_count - 1];
        g_mount_count--;
        return 0;
    }
    return -VFS_ENOENT;
}

int vfs_mount_get_bdev(const char *path, struct ext4_blockdev **out)
{
    if (!path || !out)
        return -VFS_EINVAL;
    for (uint32_t i = 0; i < g_mount_count; i++) {
        if (g_mounts[i].bdev && strcmp(g_mounts[i].path, path) == 0) {
            *out = g_mounts[i].bdev;
            return 0;
        }
    }
    return -VFS_ENOENT;
}

static size_t mnt_append(char *buf, size_t cap, size_t pos, const char *s)
{
    while (s && *s && pos + 1 < cap)
        buf[pos++] = *s++;
    return pos;
}

/* 给 /proc/mounts 用：按当前挂载表生成，动态挂载也能看到。 */
int vfs_list_mounts(char *buf, size_t len)
{
    if (!buf || len < 2)
        return -VFS_EINVAL;

    size_t pos = 0;
    for (uint32_t i = 0; i < g_mount_count; i++) {
        pos = mnt_append(buf, len, pos, g_mounts[i].source ? g_mounts[i].source : "none");
        pos = mnt_append(buf, len, pos, " ");
        pos = mnt_append(buf, len, pos, g_mounts[i].path);
        pos = mnt_append(buf, len, pos, " ");
        pos = mnt_append(buf, len, pos, g_mounts[i].type ? g_mounts[i].type : "none");
        pos = mnt_append(buf, len, pos, g_mounts[i].read_only ? " ro,relatime 0 0\n" : " rw,relatime 0 0\n");
    }
    buf[pos] = '\0';
    return (int)pos;
}

static int ext4_open_flags_from_linux(int flags)
{
    int ext4_flags = 0;

    switch (flags & O_ACCMODE_AVATAR) {
    case O_WRONLY_AVATAR:
        ext4_flags |= O_WRONLY;
        break;
    case O_RDWR_AVATAR:
        ext4_flags |= O_RDWR;
        break;
    default:
        ext4_flags |= O_RDONLY;
        break;
    }

    if (flags & O_CREAT_AVATAR)
        ext4_flags |= O_CREAT;
    if (flags & O_TRUNC_AVATAR)
        ext4_flags |= O_TRUNC;
    if (flags & O_APPEND_AVATAR)
        ext4_flags |= O_APPEND;

    return ext4_flags;
}

static int pseudo_file_read(vfs_file_t *file, void *buf, size_t len)
{
    return pseudo_read(file->u.pseudo.node_id, &file->offset, buf, len);
}

static int pseudo_file_write(vfs_file_t *file, const void *buf, size_t len)
{
    return pseudo_write(file->u.pseudo.node_id, buf, len);
}

static int pseudo_file_ioctl(vfs_file_t *file, uint64_t req, void *argp)
{
    /* 带 file —— DRM 渲染节点的 GEM handle 要按打开的文件隔离 */
    return pseudo_ioctl_file(file, file->u.pseudo.node_id, req, argp);
}

static uint32_t pseudo_file_poll(vfs_file_t *file, int pool_idx)
{
    (void)pool_idx;
    return pseudo_poll(file->u.pseudo.node_id);
}

static int pseudo_file_close(vfs_file_t *file)
{
    return pseudo_close_file(file, file->u.pseudo.node_id);
}

static int pseudo_file_getdents(vfs_file_t *file, void *buf, size_t bufsz)
{
    return pseudo_getdents(file->u.pseudo.node_id, &file->offset, buf, bufsz);
}

static int pseudo_file_seek(vfs_file_t *file, int64_t offset, int whence, uint64_t *new_off)
{
    if (!new_off)
        return -VFS_EINVAL;
    if (whence == SEEK_SET_AVATAR) {
        if (offset < 0)
            return -VFS_EINVAL;
        file->offset = (uint64_t)offset;
    } else if (whence == SEEK_CUR_AVATAR) {
        int64_t cur = (int64_t)file->offset;
        if (offset < 0 && cur < -offset)
            return -VFS_EINVAL;
        file->offset = (uint64_t)(cur + offset);
    } else if (whence == SEEK_END_AVATAR) {
        if (offset < 0)
            return -VFS_EINVAL;
        file->offset = (uint64_t)offset;
    } else {
        return -VFS_EINVAL;
    }
    *new_off = file->offset;
    return 0;
}

static int pseudo_file_stat(vfs_file_t *file, struct kernel_stat *st)
{
    pseudo_fill_stat(file->u.pseudo.node_id, st);
    return 0;
}

static int ext4_file_read(vfs_file_t *file, void *buf, size_t len)
{
    /* lseek 允许把 fpos 放到 EOF 之后；ext4_fread 会做 fsize - fpos
       (无符号下溢)，所以先截住。 */
    if ((uint64_t)ext4_ftell(&file->u.ext4_file) >= ext4_fsize(&file->u.ext4_file)) {
        file->offset = ext4_ftell(&file->u.ext4_file);
        return 0;
    }

    size_t rcnt = 0;
    int rc = ext4_fread(&file->u.ext4_file, buf, len, &rcnt);
    if (rc == EOK) {
        int64_t pos = ext4_ftell(&file->u.ext4_file);
        if (pos >= 0)
            file->offset = (uint64_t)pos;
        return (int)rcnt;
    }
    return -VFS_EIO;
}

static int ext4_file_write(vfs_file_t *file, const void *buf, size_t len)
{
    size_t wcnt = 0;
    int64_t pos = ext4_ftell(&file->u.ext4_file);
    uint64_t size = ext4_fsize(&file->u.ext4_file);

    if (pos > (int64_t)size) {
        static const uint8_t zeros[64];
        uint64_t target = (uint64_t)pos;
        uint64_t gap = target - size;

        if (ext4_fseek(&file->u.ext4_file, (int64_t)size, SEEK_SET_AVATAR) != EOK)
            return -VFS_EIO;

        while (gap > 0) {
            size_t chunk = gap > sizeof(zeros) ? sizeof(zeros) : (size_t)gap;
            size_t zwcnt = 0;
            int zrc = ext4_fwrite(&file->u.ext4_file, zeros, chunk, &zwcnt);
            if (zrc != EOK || zwcnt != chunk)
                return -VFS_EIO;
            gap -= chunk;
        }

        if (ext4_fseek(&file->u.ext4_file, (int64_t)target, SEEK_SET_AVATAR) != EOK)
            return -VFS_EIO;
    }

    int rc = ext4_fwrite(&file->u.ext4_file, buf, len, &wcnt);
    if (rc == EOK) {
        int64_t new_pos = ext4_ftell(&file->u.ext4_file);
        if (new_pos >= 0)
            file->offset = (uint64_t)new_pos;
        return (int)wcnt;
    }
    return -VFS_EIO;
}

static int ext4_file_seek(vfs_file_t *file, int64_t offset, int whence, uint64_t *new_off)
{
    if (!new_off)
        return -VFS_EINVAL;
    if (whence == SEEK_END_AVATAR) {
        int64_t fsize = (int64_t)ext4_fsize(&file->u.ext4_file);
        int64_t target = fsize + offset;
        if (target < 0)
            return -VFS_EINVAL;
        offset = target;
        whence = SEEK_SET_AVATAR;
    }
    int rc = ext4_fseek(&file->u.ext4_file, offset, (uint32_t)whence);
    if (rc == EOK) {
        *new_off = (uint64_t)ext4_ftell(&file->u.ext4_file);
        file->offset = *new_off;
        return 0;
    }
    if (whence == SEEK_SET_AVATAR && offset >= 0) {
        file->u.ext4_file.fpos = (uint64_t)offset;
        file->offset = (uint64_t)offset;
        *new_off = file->offset;
        return 0;
    }
    return -VFS_EINVAL;
}

static int ext4_file_stat(vfs_file_t *file, struct kernel_stat *st)
{
    return fill_stat_from_ext4(st, file->path);
}

static int ext4_file_truncate(vfs_file_t *file, uint64_t length)
{
    int rc = ext4_ftruncate(&file->u.ext4_file, length);
    return rc == EOK ? 0 : -rc;
}

/*
   lwext4 的 ext4_fseek(SEEK_SET) 拒绝 offset > fsize（EINVAL），所以
   pwrite 到 EOF 之后不能直接 seek。这里先按 POSIX 语义把空洞补零：
   从当前 EOF 起 fwrite 零块，直到 offset，再 fseek 到目标位置。
*/
static int ext4_zero_fill(ext4_file *f, uint64_t to)
{
    static const uint8_t zeros[64];
    uint64_t pos = ext4_fsize(f);

    if (pos >= to)
        return 0;
    if (ext4_fseek(f, (int64_t)pos, SEEK_SET_AVATAR) != EOK)
        return -VFS_EIO;

    while (pos < to) {
        size_t chunk = (to - pos) > sizeof(zeros) ? sizeof(zeros) : (size_t)(to - pos);
        size_t wcnt = 0;
        if (ext4_fwrite(f, zeros, chunk, &wcnt) != EOK || wcnt != chunk)
            return -VFS_EIO;
        pos += chunk;
    }
    return 0;
}

static int ext4_file_pread(vfs_file_t *file, void *buf, size_t len, int64_t offset)
{
    if (!buf || offset < 0)
        return -VFS_EINVAL;

    fs_global_lock();
    uint64_t fsize = ext4_fsize(&file->u.ext4_file);
    int rc;

    if ((uint64_t)offset >= fsize) {
        rc = 0; /* POSIX: 从 EOF 之后读取返回 0 */
    } else {
        int64_t saved = ext4_ftell(&file->u.ext4_file);
        if (saved < 0 || ext4_fseek(&file->u.ext4_file, offset, SEEK_SET_AVATAR) != EOK) {
            rc = -VFS_EIO;
        } else {
            size_t rcnt = 0;
            rc = ext4_fread(&file->u.ext4_file, buf, len, &rcnt) == EOK ? (int)rcnt : -VFS_EIO;
            if (ext4_fseek(&file->u.ext4_file, saved, SEEK_SET_AVATAR) != EOK)
                file->u.ext4_file.fpos = (uint64_t)saved;
        }
    }
    fs_global_unlock();
    return rc;
}

static int ext4_file_pwrite(vfs_file_t *file, const void *buf, size_t len, int64_t offset)
{
    if (!buf || offset < 0)
        return -VFS_EINVAL;

    fs_global_lock();
    int64_t saved = ext4_ftell(&file->u.ext4_file);
    uint64_t fsize = ext4_fsize(&file->u.ext4_file);
    int rc = 0;

    if ((uint64_t)offset > fsize)
        rc = ext4_zero_fill(&file->u.ext4_file, (uint64_t)offset);

    if (rc == 0) {
        if (saved < 0 || ext4_fseek(&file->u.ext4_file, offset, SEEK_SET_AVATAR) != EOK) {
            rc = -VFS_EIO;
        } else {
            size_t wcnt = 0;
            rc = ext4_fwrite(&file->u.ext4_file, buf, len, &wcnt) == EOK ? (int)wcnt : -VFS_EIO;

            /* pread/pwrite 不改变文件位置；只有原位置仍在新 EOF 之内才能恢复 */
            uint64_t nsize = ext4_fsize(&file->u.ext4_file);
            if (saved >= 0 && (uint64_t)saved <= nsize && ext4_fseek(&file->u.ext4_file, saved, SEEK_SET_AVATAR) != EOK)
                file->u.ext4_file.fpos = (uint64_t)saved;
        }
    }
    fs_global_unlock();
    return rc;
}

static int ext4_file_sync(vfs_file_t *file)
{
    (void)file;
    /* fsync 在 ext4 上仍是空操作（现状），FatFs 才真正 f_sync */
    return 0;
}

static int ext4_regular_close(vfs_file_t *file)
{
    return ext4_fclose(&file->u.ext4_file) == EOK ? 0 : -VFS_EIO;
}

static int ext4_dir_getdents(vfs_file_t *file, void *buf, size_t bufsz)
{
    uint64_t written = 0;
    char *dst = (char *)buf;

    /*
       整个迭代圈进一个临界区：ext4_dir_entry_next 把条目拷进 ext4_dir
       (内联在本对象里)并返回它的地址, 循环里要一直拿着它用。只靠 --wrap
       那层"每次调用"的锁不够 —— 两次调用之间另一个核可以对同一个目录对象
       做操作。锁是可重入的, 里面的 __wrap_* 照常嵌套。
    */
    fs_global_lock();

    while (written + 32 < bufsz) {
        const ext4_direntry *de = ext4_dir_entry_next(&file->u.ext4_dir);
        if (!de)
            break;

        uint8_t namelen = de->name_length;
        uint16_t reclen = (uint16_t)(19 + namelen + 1);
        reclen = (reclen + 7) & ~7;
        if (written + reclen > bufsz)
            break;

        struct kernel_dirent64 *kd = (struct kernel_dirent64 *)(dst + written);
        kd->d_ino = de->inode;
        kd->d_off = (int64_t)(written + reclen);
        kd->d_reclen = reclen;
        switch (de->inode_type) {
        case EXT4_DE_REG_FILE:
            kd->d_type = 8;
            break;
        case EXT4_DE_DIR:
            kd->d_type = 4;
            break;
        case EXT4_DE_SYMLINK:
            kd->d_type = 10;
            break;
        default:
            kd->d_type = 0;
            break;
        }
        for (uint8_t k = 0; k < namelen; k++)
            kd->d_name[k] = (char)de->name[k];
        kd->d_name[namelen] = '\0';
        written += reclen;
        file->offset++;
    }
    fs_global_unlock();
    return (int)written;
}

static int ext4_dir_stat_file(vfs_file_t *file, struct kernel_stat *st)
{
    return fill_stat_from_ext4(st, file->path);
}

static int ext4_dir_file_close(vfs_file_t *file)
{
    return ext4_dir_close(&file->u.ext4_dir) == EOK ? 0 : -VFS_EIO;
}

static int pipe_file_read(vfs_file_t *file, void *buf, size_t len)
{
    if (file->u.pipe.is_write_end && !file->u.pipe.is_bidir)
        return -VFS_EBADF;
    return pipe_read_endpoint(file->u.pipe.pipe_idx, buf, len, (file->flags & O_NONBLOCK_AVATAR) != 0);
}

static int pipe_file_write(vfs_file_t *file, const void *buf, size_t len)
{
    if (!file->u.pipe.is_write_end && !file->u.pipe.is_bidir)
        return -VFS_EBADF;
    return pipe_write_endpoint(file->u.pipe.pipe_idx, buf, len, (file->flags & O_NONBLOCK_AVATAR) != 0);
}

static int pipe_file_close(vfs_file_t *file)
{
    int pi = file->u.pipe.pipe_idx;
    if (file->u.pipe.is_bidir) {
        pipe_close_endpoint(pi, false);
        pipe_close_endpoint(pi, true);
    } else {
        pipe_close_endpoint(pi, file->u.pipe.is_write_end);
    }
    if (file->kind == VFS_FILE_FIFO)
        vfs_fifo_close(pi);
    return 0;
}

static uint32_t pipe_file_poll(vfs_file_t *file, int pool_idx)
{
    (void)pool_idx;
    uint32_t revents = 0;
    if (file->u.pipe.is_bidir) {
        if (pipe_poll_readable_endpoint(file->u.pipe.pipe_idx))
            revents |= EPOLLIN;
        if (pipe_poll_writable_endpoint(file->u.pipe.pipe_idx))
            revents |= EPOLLOUT;
        return revents;
    }
    if (file->u.pipe.is_write_end) {
        if (pipe_poll_writable_endpoint(file->u.pipe.pipe_idx))
            revents |= EPOLLOUT;
    } else {
        if (pipe_poll_readable_endpoint(file->u.pipe.pipe_idx))
            revents |= EPOLLIN;
    }
    return revents;
}

/* ── eventfd ─────────────────────────────────────────────────────── */

static int eventfd_file_read(vfs_file_t *file, void *buf, size_t len)
{
    return eventfd_read(file->u.eventfd.eventfd_idx, buf, len, (file->flags & O_NONBLOCK_AVATAR) != 0);
}

static int eventfd_file_write(vfs_file_t *file, const void *buf, size_t len)
{
    return eventfd_write(file->u.eventfd.eventfd_idx, buf, len, (file->flags & O_NONBLOCK_AVATAR) != 0);
}

static uint32_t eventfd_file_poll(vfs_file_t *file, int pool_idx)
{
    (void)pool_idx;
    return eventfd_poll(file->u.eventfd.eventfd_idx);
}

/*
   eventfd 是 anon inode：Linux 上 fstat 返回 S_IFREG | 0600、size 0。
   没有这个 op 时 fstat(eventfd) 会走 vfs_stat_file 的 -EBADF。
*/
static int eventfd_file_stat(vfs_file_t *file, struct kernel_stat *st)
{
    memset(st, 0, sizeof(*st));
    st->st_mode = 0100600; /* S_IFREG | 0600 */
    st->st_nlink = 1;
    st->st_ino = 0x200U + (uint32_t)file->u.eventfd.eventfd_idx;
    st->st_blksize = 4096;
    return 0;
}

static int eventfd_file_close(vfs_file_t *file)
{
    eventfd_release(file->u.eventfd.eventfd_idx);
    return 0;
}

static int pty_file_read(vfs_file_t *file, void *buf, size_t len)
{
    bool nonblock = (file->flags & 04000) != 0;
    if (file->u.pty.is_master)
        return pty_master_read(file->u.pty.pty_idx, buf, len, nonblock);
    return pty_slave_read(file->u.pty.pty_idx, buf, len, nonblock);
}

static int pty_file_write(vfs_file_t *file, const void *buf, size_t len)
{
    bool nonblock = (file->flags & 04000) != 0;
    if (file->u.pty.is_master)
        return pty_master_write(file->u.pty.pty_idx, buf, len, nonblock);
    return pty_slave_write(file->u.pty.pty_idx, buf, len, nonblock);
}

static int pty_file_ioctl(vfs_file_t *file, uint64_t req, void *argp)
{
    return pty_ioctl(file->u.pty.pty_idx, file->u.pty.is_master, (uint32_t)req, argp);
}

static int pty_file_stat(vfs_file_t *file, struct kernel_stat *st)
{
    memset(st, 0, sizeof(*st));
    st->st_dev = 5;
    st->st_ino = file->u.pty.is_master ? 128U : 256U + (uint32_t)file->u.pty.pty_idx;
    st->st_mode = 0020620;
    st->st_nlink = 1;
    st->st_rdev = file->u.pty.is_master ? ((uint64_t)5 << 8) | 2 : ((uint64_t)136 << 8) | (uint32_t)file->u.pty.pty_idx;
    st->st_blksize = 4096;
    return 0;
}

static uint32_t pty_file_poll(vfs_file_t *file, int pool_idx)
{
    (void)pool_idx;
    uint32_t revents = 0;
    if (file->u.pty.is_master) {
        if (pty_poll_readable_master(file->u.pty.pty_idx))
            revents |= EPOLLIN;
    } else {
        if (pty_poll_readable_slave(file->u.pty.pty_idx))
            revents |= EPOLLIN;
    }
    if (pty_poll_writable(file->u.pty.pty_idx))
        revents |= EPOLLOUT;
    return revents;
}

static int pty_file_close(vfs_file_t *file)
{
    if (file->u.pty.is_master)
        pty_close_master(file->u.pty.pty_idx);
    else
        pty_close_slave(file->u.pty.pty_idx);
    return 0;
}

static int socket_file_read(vfs_file_t *file, void *buf, size_t len)
{
    int flags = (file->flags & 04000) ? KSOCK_MSG_DONTWAIT : 0;
    return ksock_recv(file->u.sock.sock_idx, buf, len, flags);
}

static int socket_file_write(vfs_file_t *file, const void *buf, size_t len)
{
    int flags = (file->flags & 04000) ? KSOCK_MSG_DONTWAIT : 0;
    return ksock_send(file->u.sock.sock_idx, buf, len, flags);
}

static int socket_file_close(vfs_file_t *file)
{
    return ksock_close(file->u.sock.sock_idx);
}

static uint32_t socket_file_poll(vfs_file_t *file, int pool_idx)
{
    (void)pool_idx;
    uint32_t revents = 0;
    if (ksock_poll_readable(file->u.sock.sock_idx))
        revents |= EPOLLIN;
    if (ksock_poll_writable(file->u.sock.sock_idx))
        revents |= EPOLLOUT;
    return revents;
}

static const vfs_file_ops_t pseudo_ops = {
    .read = pseudo_file_read,
    .write = pseudo_file_write,
    .ioctl = pseudo_file_ioctl,
    .getdents = pseudo_file_getdents,
    .seek = pseudo_file_seek,
    .stat = pseudo_file_stat,
    /* poll/close 只有少数节点(/dev/vmm)真正实现, 其余走兜底(见 pseudo_poll) */
    .poll = pseudo_file_poll,
    .close = pseudo_file_close,
};

static const vfs_file_ops_t ext4_file_ops = {
    .read = ext4_file_read,
    .write = ext4_file_write,
    .pread = ext4_file_pread,
    .pwrite = ext4_file_pwrite,
    .seek = ext4_file_seek,
    .stat = ext4_file_stat,
    .truncate = ext4_file_truncate,
    .sync = ext4_file_sync,
    .close = ext4_regular_close,
};

static const vfs_file_ops_t ext4_dir_ops = {
    .getdents = ext4_dir_getdents,
    .stat = ext4_dir_stat_file,
    .close = ext4_dir_file_close,
};

static const vfs_file_ops_t pipe_ops = {
    .read = pipe_file_read,
    .write = pipe_file_write,
    .poll = pipe_file_poll,
    .close = pipe_file_close,
};

static const vfs_file_ops_t eventfd_ops = {
    .read = eventfd_file_read,
    .write = eventfd_file_write,
    .stat = eventfd_file_stat,
    .poll = eventfd_file_poll,
    .close = eventfd_file_close,
};

static const vfs_file_ops_t pty_ops = {
    .read = pty_file_read,
    .write = pty_file_write,
    .ioctl = pty_file_ioctl,
    .stat = pty_file_stat,
    .poll = pty_file_poll,
    .close = pty_file_close,
};

static int socket_file_ioctl(vfs_file_t *file, uint64_t req, void *argp)
{
    (void)file;
    /*
       ifreq 家族（SIOCGIFCONF/SIOCGIFFLAGS/...）交给 net 子系统 —— busybox
       的 ifconfig 走这套老接口（`ip` 走 rtnetlink）。不认识的命令返回
       ENOSYS，由 ioctl_handler 落 ENOTTY。
    */
    return net_ifioctl((uint32_t)req, argp);
}

static const vfs_file_ops_t socket_ops = {
    .read = socket_file_read,
    .write = socket_file_write,
    .ioctl = socket_file_ioctl,
    .poll = socket_file_poll,
    .close = socket_file_close,
};

static int pseudo_mount_open(const vfs_mount_t *mnt, const char *path, int flags, int mode, vfs_file_t **out)
{
    (void)mnt;
    (void)mode;
    int pnid = pseudo_open(path);
    if (pnid < 0)
        return -VFS_ENOENT;

    vfs_file_t *file = vfs_alloc_file();
    if (!file)
        return -VFS_EMFILE;
    file->kind = VFS_FILE_PSEUDO;
    file->flags = flags;
    file->ops = &pseudo_ops;
    file->u.pseudo.node_id = pnid;
    vfs_copy_path(file, path);
    *out = file;
    return 0;
}

static int ext4_mount_open(const vfs_mount_t *mnt, const char *path, int flags, int mode, vfs_file_t **out)
{
    int ext4_flags = ext4_open_flags_from_linux(flags);

    /*
       lwext4 的挂载点名带尾斜杠（/data/）。打开挂载根 "/data" 时补一个
       尾斜杠，才能命中数据盘挂载点；否则会落到根 ext4 的同名空目录。
    */
    char open_path_buf[256];
    const char *open_path = path;
    if (mnt && mnt->path && strcmp(path, mnt->path) == 0 && strcmp(mnt->path, "/") != 0) {
        size_t n = strlen(mnt->path);
        if (n + 2 <= sizeof(open_path_buf)) {
            memcpy(open_path_buf, mnt->path, n);
            open_path_buf[n] = '/';
            open_path_buf[n + 1] = '\0';
            open_path = open_path_buf;
        }
    }

    if (!(flags & O_DIRECTORY_AVATAR)) {
        /* O_CREAT 的 mode 只在新文件上生效；先记一下是否已存在 */
        bool created = false;
        if (flags & O_CREAT_AVATAR)
            created = (ext4_inode_exist(open_path, EXT4_DE_UNKNOWN) != EOK);

        vfs_file_t *file = vfs_alloc_file();
        if (!file)
            return -VFS_EMFILE;
        int frc = ext4_fopen2(&file->u.ext4_file, open_path, ext4_flags);
        if (frc == EOK) {
            /*
               新建文件的 mode 一定要落盘 —— 包括 mode=0（umask 0777 时
               umask01 会检查 0000 的权限位）。以前只有 (mode & 07777) 非零
               才调用 ext4_mode_set，mode 0 会保留 lwext4 默认的 0666。
            */
            if (created)
                ext4_mode_set(path, (uint32_t)(mode & 07777));
            file->kind = VFS_FILE_EXT4_FILE;
            file->flags = flags;
            file->ops = &ext4_file_ops;
            vfs_copy_path(file, path);
            *out = file;
            return 0;
        }
        kfree(file);
    }

    vfs_file_t *dir = vfs_alloc_file();
    if (!dir)
        return -VFS_EMFILE;
    int drc = ext4_dir_open(&dir->u.ext4_dir, open_path);
    if (drc == EOK) {
        uint32_t mode_bits = 0;
        if (ext4_mode_get(open_path, &mode_bits) == EOK && (mode_bits & 0170000) != 0040000) {
            ext4_dir_close(&dir->u.ext4_dir);
            kfree(dir);
            return -VFS_ENOTDIR;
        }
        dir->kind = VFS_FILE_EXT4_DIR;
        dir->flags = flags;
        dir->ops = &ext4_dir_ops;
        vfs_copy_path(dir, path);
        *out = dir;
        return 0;
    }
    kfree(dir);

    if (flags & O_DIRECTORY_AVATAR) {
        ext4_file tmp;
        if (ext4_fopen2(&tmp, open_path, 0) == EOK) {
            ext4_fclose(&tmp);
            return -VFS_ENOTDIR;
        }
    }
    if (!strncmp(path, "/data", 5))
        KLOG_WARN_SAMPLE("[vfs] data open fail '%s' mnt='%s' diropen=%d flags=0x%x\n", open_path, mnt ? mnt->path : "-",
                         drc, ext4_flags);
    return -VFS_ENOENT;
}

static int vfs_fifo_open(const char *path, int flags, vfs_file_t **out)
{
    uint64_t irq;
    vfs_fifo_t *e;
    int pi;
    int acc = flags & O_ACCMODE_AVATAR;
    bool rd = (acc != O_WRONLY_AVATAR);
    bool wr = (acc != 0);

    spin_lock_irqsave(&g_fifo_lock, &irq);
    e = vfs_fifo_find_locked(path);
    if (!e) {
        spin_unlock_irqrestore(&g_fifo_lock, irq);
        return -VFS_ENOENT;
    }
    if (e->pipe_idx < 0) {
        e->pipe_idx = pipe_fifo_alloc();
        if (e->pipe_idx < 0) {
            spin_unlock_irqrestore(&g_fifo_lock, irq);
            return -VFS_EMFILE;
        }
    }
    pi = e->pipe_idx;
    if (rd)
        pipe_ref_endpoint(pi, false);
    if (wr)
        pipe_ref_endpoint(pi, true);
    e->refs++;
    spin_unlock_irqrestore(&g_fifo_lock, irq);

    vfs_file_t *file = vfs_alloc_file();
    if (!file) {
        spin_lock_irqsave(&g_fifo_lock, &irq);
        if (rd)
            pipe_close_endpoint(pi, false);
        if (wr)
            pipe_close_endpoint(pi, true);
        e->refs--;
        spin_unlock_irqrestore(&g_fifo_lock, irq);
        return -VFS_EMFILE;
    }

    file->kind = VFS_FILE_FIFO;
    file->flags = flags;
    file->ops = &pipe_ops;
    file->u.pipe.pipe_idx = (int16_t)pi;
    file->u.pipe.is_write_end = (acc == O_WRONLY_AVATAR);
    file->u.pipe.is_bidir = (acc == O_RDWR_AVATAR);
    vfs_copy_path(file, path);
    *out = file;
    return 0;
}

static void vfs_fifo_close(int pipe_idx)
{
    uint64_t irq;
    int release_pi = -1;

    spin_lock_irqsave(&g_fifo_lock, &irq);
    for (int i = 0; i < VFS_FIFO_MAX; i++) {
        vfs_fifo_t *e = &g_fifos[i];
        if (!e->used || e->pipe_idx != pipe_idx)
            continue;
        if (e->refs > 0)
            e->refs--;
        if (e->unlinked && e->refs == 0) {
            release_pi = e->pipe_idx;
            vfs_fifo_release_entry_locked(e);
        }
        break;
    }
    spin_unlock_irqrestore(&g_fifo_lock, irq);

    if (release_pi >= 0)
        pipe_fifo_release(release_pi);
}

static int vfs_fifo_remove(const char *path)
{
    uint64_t irq;
    int release_pi = -1;

    spin_lock_irqsave(&g_fifo_lock, &irq);
    vfs_fifo_t *e = vfs_fifo_find_locked(path);
    if (!e) {
        spin_unlock_irqrestore(&g_fifo_lock, irq);
        return 0;
    }
    e->unlinked = true;
    if (e->refs == 0) {
        release_pi = e->pipe_idx;
        vfs_fifo_release_entry_locked(e);
    }
    spin_unlock_irqrestore(&g_fifo_lock, irq);

    if (release_pi >= 0)
        pipe_fifo_release(release_pi);
    return 1;
}

int vfs_mknod(const char *path, int mode)
{
    if (!path)
        return -VFS_EINVAL;
    if ((mode & 0170000) != 0010000) /* 只支持 S_IFIFO */
        return -VFS_EINVAL;

    uint64_t irq;
    spin_lock_irqsave(&g_fifo_lock, &irq);
    if (vfs_fifo_find_locked(path)) {
        spin_unlock_irqrestore(&g_fifo_lock, irq);
        return -VFS_EEXIST;
    }
    spin_unlock_irqrestore(&g_fifo_lock, irq);

    /*
       先落一个普通空文件占名字。ext4 侧不需要真的支持 FIFO inode ——
       数据面完全走内核 pipe_t；普通文件只是让 open/unlink/stat 有对象。
    */
    vfs_file_t *f = NULL;
    int rc = vfs_open(path, O_CREAT_AVATAR | O_EXCL_AVATAR | O_WRONLY_AVATAR, mode & 07777, &f);
    if (rc < 0)
        return rc;
    vfs_close(f);

    spin_lock_irqsave(&g_fifo_lock, &irq);
    vfs_fifo_t *e = NULL;
    for (int i = 0; i < VFS_FIFO_MAX; i++) {
        if (!g_fifos[i].used) {
            e = &g_fifos[i];
            break;
        }
    }
    if (!e) {
        spin_unlock_irqrestore(&g_fifo_lock, irq);
        vfs_unlink(path, false);
        return -VFS_ENOSPC;
    }
    e->used = true;
    e->unlinked = false;
    e->refs = 0;
    e->pipe_idx = -1;
    strncpy(e->path, path, sizeof(e->path) - 1);
    e->path[sizeof(e->path) - 1] = 0;
    spin_unlock_irqrestore(&g_fifo_lock, irq);
    return 0;
}

int vfs_open(const char *path, int flags, int mode, vfs_file_t **out)
{
    if (!path || !out)
        return -VFS_EINVAL;
    *out = NULL;

    int frc = vfs_fifo_open(path, flags, out);
    if (frc != -VFS_ENOENT)
        return frc;

    const vfs_mount_t *mnt = vfs_find_mount(path);
    if (!mnt || !mnt->ops || !mnt->ops->open)
        return -VFS_ENOENT;
    return mnt->ops->open(mnt, path, flags, mode, out);
}

int vfs_create_pipe_file(int pipe_idx, bool is_write_end, int flags, vfs_file_t **out)
{
    if (!out)
        return -VFS_EINVAL;
    *out = NULL;
    vfs_file_t *file = vfs_alloc_file();
    if (!file)
        return -VFS_EMFILE;
    file->kind = VFS_FILE_PIPE;
    file->flags = flags;
    file->ops = &pipe_ops;
    file->u.pipe.pipe_idx = (int16_t)pipe_idx;
    file->u.pipe.is_write_end = is_write_end;
    file->u.pipe.is_bidir = false;
    *out = file;
    return 0;
}

int vfs_create_pty_file(int pty_idx, bool is_master, int flags, const char *path, vfs_file_t **out)
{
    if (!out)
        return -VFS_EINVAL;
    *out = NULL;
    vfs_file_t *file = vfs_alloc_file();
    if (!file)
        return -VFS_EMFILE;
    file->kind = VFS_FILE_PTY;
    file->flags = flags;
    file->ops = &pty_ops;
    file->u.pty.pty_idx = (int16_t)pty_idx;
    file->u.pty.is_master = is_master;
    vfs_copy_path(file, path);
    *out = file;
    return 0;
}

int vfs_create_socket_file(int sock_idx, int flags, vfs_file_t **out)
{
    if (!out)
        return -VFS_EINVAL;
    *out = NULL;
    vfs_file_t *file = vfs_alloc_file();
    if (!file)
        return -VFS_EMFILE;
    file->kind = VFS_FILE_SOCKET;
    file->flags = flags;
    file->ops = &socket_ops;
    file->u.sock.sock_idx = (int16_t)sock_idx;
    *out = file;
    return 0;
}

int vfs_create_eventfd_file(int eventfd_idx, int flags, vfs_file_t **out)
{
    if (!out)
        return -VFS_EINVAL;
    *out = NULL;
    vfs_file_t *file = vfs_alloc_file();
    if (!file)
        return -VFS_EMFILE;
    file->kind = VFS_FILE_EVENTFD;
    file->flags = flags;
    file->ops = &eventfd_ops;
    file->u.eventfd.eventfd_idx = (int16_t)eventfd_idx;
    *out = file;
    return 0;
}

/*
   refcnt 必须原子：fork / dup 之后同一个 vfs_file_t 会被多个任务同时持有,
   两边的 ref++ / ref-- 撞在一起就是丢更新 —— 计数偏小的一方会提前 kfree,
   另一方接着用的是已经还给 kmalloc 的对象("文件内容看起来是乱码"这类
   症状)。用 sub_fetch 的返回值判断归零, 顺带把"读 refcnt 再减"那个窗口
   去掉了。
*/
void vfs_ref(vfs_file_t *file)
{
    if (file)
        __atomic_add_fetch(&file->refcnt, 1, __ATOMIC_RELAXED);
}

int vfs_close(vfs_file_t *file)
{
    int rc = 0;
    if (!file)
        return 0;
    if (__atomic_sub_fetch(&file->refcnt, 1, __ATOMIC_ACQ_REL) > 0)
        return 0;
    if (file->ops && file->ops->close)
        rc = file->ops->close(file);
    kfree(file);
    return rc;
}

void vfs_discard_unopened(vfs_file_t *file)
{
    if (file)
        kfree(file);
}

int vfs_read(vfs_file_t *file, void *buf, size_t len)
{
    if (!file || !file->ops || !file->ops->read)
        return -VFS_EBADF;
    return file->ops->read(file, buf, len);
}

int vfs_write(vfs_file_t *file, const void *buf, size_t len)
{
    if (!file || !file->ops || !file->ops->write)
        return -VFS_EBADF;
    return file->ops->write(file, buf, len);
}

int vfs_ioctl(vfs_file_t *file, uint64_t req, void *argp)
{
    if (!file || !file->ops || !file->ops->ioctl)
        return -VFS_ENOSYS;
    return file->ops->ioctl(file, req, argp);
}

int vfs_getdents(vfs_file_t *file, void *buf, size_t bufsz)
{
    if (!file || !file->ops || !file->ops->getdents)
        return -VFS_ENOTDIR;
    return file->ops->getdents(file, buf, bufsz);
}

int vfs_seek(vfs_file_t *file, int64_t offset, int whence, uint64_t *new_off)
{
    if (!file || !file->ops || !file->ops->seek)
        return -VFS_ESPIPE;
    return file->ops->seek(file, offset, whence, new_off);
}

int vfs_stat_file(vfs_file_t *file, struct kernel_stat *st)
{
    if (!file || !st || !file->ops || !file->ops->stat)
        return -VFS_EBADF;
    return file->ops->stat(file, st);
}

uint32_t vfs_poll(vfs_file_t *file, int pool_idx)
{
    if (!file)
        return 0;
    if (file->ops && file->ops->poll)
        return file->ops->poll(file, pool_idx);
    return EPOLLIN | EPOLLOUT;
}

int vfs_pread(vfs_file_t *file, void *buf, size_t len, int64_t offset)
{
    if (!vfs_file_is_regular(file) || !buf)
        return -VFS_EBADF;
    if (offset < 0)
        return -VFS_EINVAL;
    if (!file->ops || !file->ops->pread)
        return -VFS_EBADF;
    return file->ops->pread(file, buf, len, offset);
}

int vfs_pwrite(vfs_file_t *file, const void *buf, size_t len, int64_t offset)
{
    if (!vfs_file_is_regular(file) || !buf)
        return -VFS_EBADF;
    if (offset < 0)
        return -VFS_EINVAL;
    if (!file->ops || !file->ops->pwrite)
        return -VFS_EBADF;
    return file->ops->pwrite(file, buf, len, offset);
}

int vfs_truncate(vfs_file_t *file, uint64_t length)
{
    if (!file || !file->ops || !file->ops->truncate)
        return -VFS_EBADF;
    return file->ops->truncate(file, length);
}

int vfs_sync(vfs_file_t *file)
{
    if (!file)
        return -VFS_EBADF;
    if (file->ops && file->ops->sync)
        return file->ops->sync(file);
    return 0;
}

int vfs_socket_index(vfs_file_t *file)
{
    if (!file || file->kind != VFS_FILE_SOCKET)
        return -1;
    return file->u.sock.sock_idx;
}

bool vfs_file_matches_socket(vfs_file_t *file, int sock_idx)
{
    return file && file->kind == VFS_FILE_SOCKET && file->u.sock.sock_idx == sock_idx;
}

bool vfs_file_matches_pty(vfs_file_t *file, int pty_idx, bool is_master)
{
    return file && file->kind == VFS_FILE_PTY && file->u.pty.pty_idx == pty_idx && file->u.pty.is_master == is_master;
}

bool vfs_file_matches_eventfd(vfs_file_t *file, int eventfd_idx)
{
    return file && file->kind == VFS_FILE_EVENTFD && file->u.eventfd.eventfd_idx == eventfd_idx;
}

int vfs_proc_fd_target(vfs_file_t *file, char *buf, size_t bufsz)
{
    if (!file || !buf)
        return -VFS_EBADF;
    const char *target = NULL;
    char tmp[32];

    if (file->kind == VFS_FILE_PTY) {
        if (file->u.pty.is_master) {
            target = "/dev/ptmx";
        } else {
            int n = file->u.pty.pty_idx;
            tmp[0] = '/';
            tmp[1] = 'd';
            tmp[2] = 'e';
            tmp[3] = 'v';
            tmp[4] = '/';
            tmp[5] = 'p';
            tmp[6] = 't';
            tmp[7] = 's';
            tmp[8] = '/';
            if (n < 10) {
                tmp[9] = (char)('0' + n);
                tmp[10] = '\0';
            } else {
                tmp[9] = (char)('0' + n / 10);
                tmp[10] = (char)('0' + n % 10);
                tmp[11] = '\0';
            }
            target = tmp;
        }
    } else if (file->kind == VFS_FILE_PIPE) {
        target = "pipe:[0]";
    } else if (file->kind == VFS_FILE_SOCKET) {
        target = "socket:[0]";
    } else if (file->kind == VFS_FILE_EVENTFD) {
        target = "anon_inode:[eventfd]";
    } else if (file->path[0]) {
        target = file->path;
    }

    if (!target)
        return -VFS_ENOENT;
    size_t len = strlen(target);
    size_t copy = len < bufsz ? len : bufsz;
    memcpy(buf, target, copy);
    return (int)copy;
}

int vfs_read_to_phys(vfs_file_t *file, uint64_t offset, void *buf, size_t len)
{
    return vfs_pread(file, buf, len, (int64_t)offset);
}

static int pseudo_mount_stat(const vfs_mount_t *mnt, const char *path, struct kernel_stat *st)
{
    (void)mnt;
    return pseudo_stat_path(path, st);
}

static int ext4_mount_stat(const vfs_mount_t *mnt, const char *path, struct kernel_stat *st)
{
    (void)mnt;
    return fill_stat_from_ext4(st, path);
}

static int ext4_mount_unlink(const vfs_mount_t *mnt, const char *path, bool is_dir)
{
    (void)mnt;
    if (!path)
        return -VFS_EINVAL;
    int rc = is_dir ? ext4_dir_rm(path) : ext4_fremove(path);
    return rc == EOK ? 0 : -rc;
}

/*
   chmod/chown：lwext4 自带 ext4_mode_set / ext4_owner_set（会经事务写回
   inode），这里只做挂载点分发。

   注意 owner_set 会把 -1 当成 0xFFFFFFFF 写进 inode —— "uid/gid 传 -1 表示
   不变"的语义在 syscall 层就先解析掉了（见 file_ops.c 的 chown_handler）。
*/
static int ext4_mount_chmod(const vfs_mount_t *mnt, const char *path, int mode)
{
    (void)mnt;
    if (!path)
        return -VFS_EINVAL;
    int rc = ext4_mode_set(path, (uint32_t)(mode & 07777));
    return rc == EOK ? 0 : -rc;
}

static int ext4_mount_chown(const vfs_mount_t *mnt, const char *path, int uid, int gid)
{
    (void)mnt;
    if (!path)
        return -VFS_EINVAL;
    int rc = ext4_owner_set(path, (uint32_t)uid, (uint32_t)gid);
    return rc == EOK ? 0 : -rc;
}

static int ext4_mount_utimens(const vfs_mount_t *mnt, const char *path, int64_t atime, int64_t mtime,
                              int64_t ctime)
{
    (void)mnt;
    if (!path)
        return -VFS_EINVAL;
    int rc = ext4_time_set(path, atime, mtime, ctime);
    return rc == EOK ? 0 : -rc;
}

static int ext4_mount_mkdir(const vfs_mount_t *mnt, const char *path, int mode)
{
    (void)mnt;
    (void)mode;
    if (!path)
        return -VFS_EINVAL;
    int rc = ext4_dir_mk(path);
    return rc == EOK ? 0 : -rc;
}

static int ext4_mount_rename(const vfs_mount_t *mnt, const char *oldpath, const char *newpath)
{
    (void)mnt;
    if (!oldpath || !newpath)
        return -VFS_EINVAL;

    int rc = ext4_frename(oldpath, newpath);
    if (rc == EOK)
        return 0;

    /*
       POSIX rename 会覆盖已存在的 newpath，lwext4 的 ext4_frename 不会：
       它内部用 ext4_create_hardlink(new_path)，目标已存在就返回 EEXIST。
       pip install 的 os.replace(INSTALLER.tmp, INSTALLER) 正好命中，
       于是每次 pip install 都报 FileExistsError/OSError。

       这里补上替换语义：
         - newpath 是普通文件：先 unlink 再 rename；
         - newpath 是空目录、oldpath 也是目录：rmdir 后再 rename；
         - 类型不匹配按 Linux 返回 EISDIR / ENOTDIR。
       不是原子 rename，但单用户开发环境够用，且比“pip 装不上”好。
    */
    if (rc != EEXIST)
        return -rc;

    if (strcmp(oldpath, newpath) == 0)
        return 0;

    uint32_t old_mode = 0, new_mode = 0;
    if (ext4_mode_get(newpath, &new_mode) != EOK)
        return -VFS_EIO;

    bool new_is_dir = (new_mode & 0170000) == 0040000;
    bool old_is_dir = false;
    if (ext4_mode_get(oldpath, &old_mode) == EOK)
        old_is_dir = (old_mode & 0170000) == 0040000;

    if (new_is_dir) {
        if (!old_is_dir)
            return -VFS_EISDIR;
        int rr = ext4_dir_rm(newpath);
        if (rr != EOK)
            return rr == ENOTEMPTY ? -VFS_ENOTEMPTY : -rr;
    } else {
        if (old_is_dir)
            return -VFS_ENOTDIR;
        int rr = ext4_fremove(newpath);
        if (rr != EOK)
            return -rr;
    }

    rc = ext4_frename(oldpath, newpath);
    return rc == EOK ? 0 : -rc;
}

int vfs_stat_path(const char *path, struct kernel_stat *st)
{
    if (!path || !st)
        return -VFS_EINVAL;

    const vfs_mount_t *mnt = vfs_find_mount(path);
    if (!mnt || !mnt->ops || !mnt->ops->stat)
        return -VFS_ENOENT;
    return mnt->ops->stat(mnt, path, st);
}

int vfs_mkdir(const char *path, int mode)
{
    if (!path)
        return -VFS_EINVAL;

    const vfs_mount_t *mnt = vfs_find_mount(path);
    if (!mnt || !mnt->ops)
        return -VFS_ENOENT;
    if (!mnt->ops->mkdir)
        return -VFS_EROFS;
    return mnt->ops->mkdir(mnt, path, mode);
}

int vfs_chmod(const char *path, int mode)
{
    if (!path)
        return -VFS_EINVAL;

    const vfs_mount_t *mnt = vfs_find_mount(path);
    if (!mnt || !mnt->ops)
        return -VFS_ENOENT;
    if (!mnt->ops->chmod)
        return -VFS_ENOSYS; /* FAT / pseudofs 没有权限位 */
    return mnt->ops->chmod(mnt, path, mode);
}

int vfs_chown(const char *path, int uid, int gid)
{
    if (!path)
        return -VFS_EINVAL;

    const vfs_mount_t *mnt = vfs_find_mount(path);
    if (!mnt || !mnt->ops)
        return -VFS_ENOENT;
    if (!mnt->ops->chown)
        return -VFS_ENOSYS; /* FAT / pseudofs 没有属主 */
    return mnt->ops->chown(mnt, path, uid, gid);
}

int vfs_utimens(const char *path, int64_t atime, int64_t mtime, int64_t ctime)
{
    if (!path)
        return -VFS_EINVAL;

    const vfs_mount_t *mnt = vfs_find_mount(path);
    if (!mnt || !mnt->ops)
        return -VFS_ENOENT;
    if (!mnt->ops->utimens)
        return -VFS_ENOSYS; /* FAT / pseudofs 不存时间戳 */
    return mnt->ops->utimens(mnt, path, atime, mtime, ctime);
}

int vfs_unlink(const char *path, bool is_dir)
{
    if (!path)
        return -VFS_EINVAL;

    vfs_fifo_remove(path); /* FIFO 节点：先摘表，已打开的 fd 仍持有 pipe */

    const vfs_mount_t *mnt = vfs_find_mount(path);
    if (!mnt || !mnt->ops)
        return -VFS_ENOENT;
    if (!mnt->ops->unlink)
        return -VFS_EROFS;
    return mnt->ops->unlink(mnt, path, is_dir);
}

int vfs_rename(const char *oldpath, const char *newpath)
{
    if (!oldpath || !newpath)
        return -VFS_EINVAL;

    const vfs_mount_t *omnt = vfs_find_mount(oldpath);
    const vfs_mount_t *nmnt = vfs_find_mount(newpath);
    if (!omnt || !nmnt || !omnt->ops || !nmnt->ops)
        return -VFS_ENOENT;
    if (omnt != nmnt)
        return -VFS_EXDEV;
    if (!omnt->ops->rename)
        return -VFS_EROFS;
    return omnt->ops->rename(omnt, oldpath, newpath);
}

static int pseudo_mount_readlink(const vfs_mount_t *mnt, const char *path, char *buf, size_t bufsz)
{
    (void)mnt;
    return pseudo_readlink(path, buf, bufsz);
}

/*
   ext4 的 readlink。原先是 `return -VFS_ENOENT;` 的桩, 于是根文件系统上
   任何 readlink 都失败 —— 症状是 `ls` 能列目录(只读目录项), 而
   `ls -l` / `ls -ls` 报 "cannot read link: No such file or directory"
   (长格式要 readlink 才能显示 `linuxrc -> xxx`)。

   实现在 lwext4 里是现成的, path.c 的 follow_symlinks() 一直在用,
   只是没接到 VFS 这一层。注意 ext4_readlink() 内部以 EXT4_DE_SYMLINK
   打开, 不会跟随最后一级链接 —— 这正是 readlink 要的语义。

   返回值：成功时是写入 buf 的字节数(>0), 失败时是负 errno。
*/
static int ext4_mount_readlink(const vfs_mount_t *mnt, const char *path, char *buf, size_t bufsz)
{
    (void)mnt;

    if (!path || !buf || bufsz == 0)
        return -VFS_EINVAL;

    size_t rcnt = 0;
    int rc = ext4_readlink(path, buf, bufsz, &rcnt);
    if (rc == EOK)
        return (int)rcnt;
    if (rc == ENOENT)
        return -VFS_ENOENT;
    return -VFS_EIO;
}

int vfs_readlink(const char *path, char *buf, size_t bufsz)
{
    if (!path || !buf)
        return -VFS_EINVAL;

    const vfs_mount_t *mnt = vfs_find_mount(path);
    if (!mnt || !mnt->ops || !mnt->ops->readlink)
        return -VFS_ENOENT;
    return mnt->ops->readlink(mnt, path, buf, bufsz);
}

/* 见 include/fs/fs_read.h：给驱动用的轻量文件头读取接口 */
int fs_read_file_head(const char *path, void *buf, size_t cap, uint64_t *out_size)
{
    vfs_file_t *f = NULL;
    int rc;

    if (!path || !buf || cap == 0)
        return -1;

    rc = vfs_open(path, O_RDONLY, 0, &f);
    if (rc != 0)
        return rc;

    if (out_size) {
        struct kernel_stat st;
        *out_size = 0;
        if (vfs_stat_file(f, &st) == 0 && st.st_size > 0)
            *out_size = (uint64_t)st.st_size;
    }

    rc = vfs_read(f, buf, cap);
    vfs_close(f);
    return rc;
}

/* 见 include/fs/fs_read.h：按偏移读一段（固件分段下载用） */
int fs_read_file_range(const char *path, uint64_t offset, void *buf, size_t len)
{
    vfs_file_t *f = NULL;
    int rc;

    if (!path || !buf || len == 0)
        return -1;

    rc = vfs_open(path, O_RDONLY, 0, &f);
    if (rc != 0)
        return rc;

    rc = vfs_pread(f, buf, len, (int64_t)offset);
    vfs_close(f);
    return rc;
}
