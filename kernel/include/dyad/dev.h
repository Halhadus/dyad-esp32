/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef DYAD_DEV_H
#define DYAD_DEV_H

#include <dyad/kernel.h>
#include <dyad/vfs.h>

#define DEV_F_POOLABLE BIT(0)
#define DEV_F_LOCAL_ONLY BIT(1)

struct dev_ops {
    int     (*open)(void *priv, struct vfs_file *f, int flags);
    int     (*close)(void *priv, struct vfs_file *f);
    ssize_t (*read)(void *priv, struct vfs_file *f, void *buf, size_t n);
    ssize_t (*write)(void *priv, struct vfs_file *f, const void *buf, size_t n);
    off_t   (*lseek)(void *priv, struct vfs_file *f, off_t off, int whence);
    int     (*ioctl)(void *priv, struct vfs_file *f, uint32_t cmd, void *arg);
    int     (*poll)(void *priv, struct vfs_file *f, int events);
};

enum dyad_dev_class {
    DEV_CLS_MISC    = 0,
    DEV_CLS_SERIAL  = 1,
    DEV_CLS_SPI     = 2,
    DEV_CLS_I2C     = 3,
    DEV_CLS_AUDIO   = 4,
    DEV_CLS_DISPLAY = 5,
    DEV_CLS_ANALOG  = 6,
    DEV_CLS_PWM     = 7,
    DEV_CLS_CRYPTO  = 8,
    DEV_CLS_STORAGE = 9,
    DEV_CLS_USB     = 10,
    DEV_CLS_SYSTEM  = 11,
};

struct device {
    char name[32];
    const struct dev_ops *ops;
    void *priv;
    uint32_t flags;
    uint8_t dev_class;
    bool used;
};

uint8_t dev_class_of(const char *name);
int dev_register(const char *name, const struct dev_ops *ops, void *priv, uint32_t flags);
struct device *dev_find(const char *name);
int dev_enumerate(int index, const char **name_out);

#endif
