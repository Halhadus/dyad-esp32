/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef DYAD_VFS_H
#define DYAD_VFS_H

#include <dyad/kernel.h>
#include <dyad/sync.h>

struct vfs_file;
struct vfs_mount;
struct device;

struct vfs_ops {
    int     (*open)(struct vfs_mount *m, struct vfs_file *f, const char *path, int flags, int mode);
    int     (*close)(struct vfs_file *f);
    ssize_t (*read)(struct vfs_file *f, void *buf, size_t n);
    ssize_t (*write)(struct vfs_file *f, const void *buf, size_t n);
    off_t   (*lseek)(struct vfs_file *f, off_t off, int whence);
    int     (*ioctl)(struct vfs_file *f, uint32_t cmd, void *arg);
    int     (*fstat)(struct vfs_file *f, struct dyad_stat *st);
    int     (*ftruncate)(struct vfs_file *f, off_t len);
    int     (*fsync)(struct vfs_file *f);
    int     (*getdents)(struct vfs_file *f, struct dyad_dirent *buf, size_t n);
    int     (*poll)(struct vfs_file *f, int events);
    int     (*stat)(struct vfs_mount *m, const char *path, struct dyad_stat *st);
    int     (*unlink)(struct vfs_mount *m, const char *path);
    int     (*mkdir)(struct vfs_mount *m, const char *path, int mode);
    int     (*rmdir)(struct vfs_mount *m, const char *path);
    int     (*rename)(struct vfs_mount *m, const char *oldp, const char *newp);
    int     (*statfs)(struct vfs_mount *m, struct dyad_statfs *st);
};

struct vfs_mount {
    char prefix[32];
    const struct vfs_ops *ops;
    void *priv;
    unsigned active_ops;
    uint8_t id;
    bool used;
};

struct vfs_file {
    const struct vfs_ops *ops;
    void *priv;
    struct device *device;
    int flags;
    off_t pos;
    int refcnt;
    bool is_dir;
    char path[96];
};

#define LOCK_SH 1
#define LOCK_EX 2
#define LOCK_UN 8
#define LOCK_NB 4

int vfs_init(void);
int vfs_mount(const char *prefix, const struct vfs_ops *ops, void *priv);
int vfs_unmount(const char *prefix);
int vfs_resolve_path(const char *in, char *out, size_t out_sz);

int     vfs_open(const char *path, int flags, int mode);
int     vfs_close(int fd);
ssize_t vfs_read(int fd, void *buf, size_t n);
ssize_t vfs_write(int fd, const void *buf, size_t n);
off_t   vfs_lseek(int fd, off_t off, int whence);
int     vfs_ioctl(int fd, uint32_t cmd, void *arg);
int     vfs_fstat(int fd, struct dyad_stat *st);
int     vfs_stat(const char *path, struct dyad_stat *st);
int     vfs_unlink(const char *path);
int     vfs_mkdir(const char *path, int mode);
int     vfs_rmdir(const char *path);
int     vfs_rename(const char *oldp, const char *newp);
int     vfs_getdents(int fd, struct dyad_dirent *buf, size_t n);
int     vfs_fsync(int fd);
int     vfs_ftruncate(int fd, off_t len);
int     vfs_statfs(const char *path, struct dyad_statfs *st);
int     vfs_dup(int fd);
int     vfs_dup2(int oldfd, int newfd);
int     vfs_pipe(int fds[2]);
int     vfs_mkfifo(const char *path);
int     vfs_flock(int fd, int op);
int     vfs_poll(struct dyad_pollfd *pfds, int n, int timeout_ms);
int     vfs_chdir(const char *path);
int     vfs_getcwd(char *buf, size_t n);
int     vfs_mounts_format(char *buf, size_t n);

/* Hold a reference until vfs_put_file(). */
struct vfs_file *vfs_get_file(int fd);
int vfs_put_file(struct vfs_file *f);

int devfs_init(void);
int procfs_init(void);
int lfs_mount_root(void);

#endif
