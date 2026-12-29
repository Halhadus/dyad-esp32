/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <dyad/kernel.h>
#include <dyad/dev.h>
#include <dyad/vfs.h>
#include <dyad/sync.h>

static struct device devs[CONFIG_MAX_DEVS];
static int ndevs = 0;
static spinlock_t dev_lock = SPINLOCK_INIT;

uint8_t dev_class_of(const char *name)
{
    if (!name) return DEV_CLS_MISC;
    if (!strncmp(name, "uart", 4) || !strncmp(name, "tty", 3) || !strcmp(name, "uhci0") ||
        !strcmp(name, "can0") || !strcmp(name, "twai")) return DEV_CLS_SERIAL;
    if (!strncmp(name, "spi", 3)) return DEV_CLS_SPI;
    if (!strncmp(name, "i2c", 3)) return DEV_CLS_I2C;
    if (!strncmp(name, "i2s", 3) || !strncmp(name, "audio", 5)) return DEV_CLS_AUDIO;
    if (!strncmp(name, "lcd", 3) || !strncmp(name, "cam", 3)) return DEV_CLS_DISPLAY;
    if (!strncmp(name, "adc", 3) || !strncmp(name, "touch", 5)) return DEV_CLS_ANALOG;
    if (!strncmp(name, "pwm", 3) || !strncmp(name, "ledc", 4) || !strncmp(name, "rmt", 3) ||
        !strncmp(name, "pcnt", 4) || !strncmp(name, "gpio", 4)) return DEV_CLS_PWM;
    if (!strcmp(name, "aes") || !strcmp(name, "sha") || !strcmp(name, "rsa") ||
        !strcmp(name, "hmac") || !strcmp(name, "ds") || !strcmp(name, "rng")) return DEV_CLS_CRYPTO;
    if (!strncmp(name, "sd", 2) || !strncmp(name, "flash", 5)) return DEV_CLS_STORAGE;
    if (!strncmp(name, "usb", 3)) return DEV_CLS_USB;
    if (!strcmp(name, "gdma") || !strcmp(name, "ulp") || !strcmp(name, "wdt") ||
        !strcmp(name, "rtc") || !strcmp(name, "efuse")) return DEV_CLS_SYSTEM;
    return DEV_CLS_MISC;
}

int dev_register(const char *name, const struct dev_ops *ops, void *priv, uint32_t flags)
{
    if (!name || !name[0] || !ops || strlen(name) >= sizeof(devs[0].name)) return -EINVAL;
    uint32_t f = spin_lock_irqsave(&dev_lock);
    if (ndevs >= CONFIG_MAX_DEVS) { spin_unlock_irqrestore(&dev_lock, f); return -ENOSPC; }
    for (int i = 0; i < ndevs; i++) {
        if (devs[i].used && strcmp(devs[i].name, name) == 0) {
            spin_unlock_irqrestore(&dev_lock, f);
            return -EEXIST;
        }
    }
    struct device *d = &devs[ndevs++];
    strlcpy(d->name, name, sizeof(d->name));
    d->ops = ops;
    d->priv = priv;
    d->flags = flags;
    d->dev_class = dev_class_of(name);
    d->used = true;
    spin_unlock_irqrestore(&dev_lock, f);
    return 0;
}

struct device *dev_find(const char *name)
{
    if (!name) return NULL;
    uint32_t f = spin_lock_irqsave(&dev_lock);
    struct device *found = NULL;
    for (int i = 0; i < ndevs; i++) {
        if (devs[i].used && strcmp(devs[i].name, name) == 0) {
            found = &devs[i];
            break;
        }
    }
    spin_unlock_irqrestore(&dev_lock, f);
    return found;
}

int dev_enumerate(int index, const char **name_out)
{
    uint32_t f = spin_lock_irqsave(&dev_lock);
    int r = (index < 0 || index >= ndevs) ? -ENOENT : 0;
    if (!r && name_out) *name_out = devs[index].name;
    spin_unlock_irqrestore(&dev_lock, f);
    return r;
}

#ifndef HOST_TEST
#include <dyad/proc.h>
#include <dyad/rgroup.h>
#endif

static int devfs_open(struct vfs_mount *m, struct vfs_file *f, const char *path, int flags, int mode)
{
    (void)m; (void)mode;
    if (!path || !path[0] || strcmp(path, "/") == 0) {
        f->is_dir = true;
        return 0;
    }
    if (strcmp(path, "uio") == 0) { f->is_dir = true; return 0; }
    if (flags & DYAD_O_DIRECTORY) return -ENOTDIR;
    struct device *d = dev_find(path);
    if (!d) return -ENODEV;
#ifndef HOST_TEST
    struct proc *p = proc_current();
    if (p && p->rgroup_id > 0) {
        if (!rgroup_check_device(p->rgroup_id, d->dev_class)) return -EACCES;
    }
#endif
    f->device = d;
    if (d->ops->open) return d->ops->open(d->priv, f, flags);
    return 0;
}

static int devfs_close(struct vfs_file *f)
{
    struct device *d = f->device;
    if (d && d->ops->close) return d->ops->close(d->priv, f);
    return 0;
}

static ssize_t devfs_read(struct vfs_file *f, void *buf, size_t n)
{
    struct device *d = f->device;
    return (d && d->ops->read) ? d->ops->read(d->priv, f, buf, n) : -EOPNOTSUPP;
}

static ssize_t devfs_write(struct vfs_file *f, const void *buf, size_t n)
{
    struct device *d = f->device;
    return (d && d->ops->write) ? d->ops->write(d->priv, f, buf, n) : -EOPNOTSUPP;
}

static int devfs_ioctl(struct vfs_file *f, uint32_t cmd, void *arg)
{
    struct device *d = f->device;
    return (d && d->ops->ioctl) ? d->ops->ioctl(d->priv, f, cmd, arg) : -ENOTTY;
}

static int devfs_poll(struct vfs_file *f, int events)
{
    struct device *d = f->device;
    if (f->is_dir) return events & DYAD_POLLIN;
    return (d && d->ops->poll) ? d->ops->poll(d->priv, f, events) : 0;
}

static int devfs_getdents(struct vfs_file *f, struct dyad_dirent *buf, size_t n)
{
    if (!f->is_dir) return -ENOTDIR;
    if (!buf || n < sizeof(*buf)) return -EINVAL;
    int max = (int)(n / sizeof(*buf));
    int written = 0;
    bool uio = strcmp(f->path, "/dev/uio") == 0;
    uint32_t irq = spin_lock_irqsave(&dev_lock);
    while (written < max && f->pos < ndevs) {
        struct device *d = &devs[f->pos++];
        if (!d->used) continue;
        const char *name = d->name;
        if (uio && strncmp(name, "uio/", 4) != 0) continue;
        if (!uio && strncmp(name, "uio/", 4) == 0) {
            bool seen = false;
            for (int j = 0; j < f->pos - 1; j++) {
                if (devs[j].used && strncmp(devs[j].name, "uio/", 4) == 0) { seen = true; break; }
            }
            if (seen) continue;
            name = "uio";
        } else if (uio) name += 4;
        buf[written].d_ino = (uint32_t)f->pos;
        buf[written].d_reclen = sizeof(*buf);
        buf[written].d_type = (!uio && strcmp(name, "uio") == 0) ? DYAD_DT_DIR : DYAD_DT_CHR;
        strlcpy(buf[written].d_name, name, sizeof(buf[written].d_name));
        written++;
    }
    spin_unlock_irqrestore(&dev_lock, irq);
    return written * (int)sizeof(*buf);
}

static off_t devfs_lseek(struct vfs_file *f, off_t off, int whence)
{
    struct device *d = f->device;
    return (d && d->ops->lseek) ? d->ops->lseek(d->priv, f, off, whence) : -ESPIPE;
}

static int devfs_fstat(struct vfs_file *f, struct dyad_stat *st)
{
    if (!st) return -EINVAL;
    memset(st, 0, sizeof(*st));
    st->st_mode = f->is_dir ? DYAD_S_IFDIR : DYAD_S_IFCHR;
    return 0;
}

static int devfs_stat(struct vfs_mount *m, const char *path, struct dyad_stat *st)
{
    (void)m;
    if (!st || !path) return -EINVAL;
    bool dir = !path[0] || !strcmp(path, "/") || !strcmp(path, "uio");
    if (!dir && !dev_find(path)) return -ENOENT;
    memset(st, 0, sizeof(*st));
    st->st_mode = dir ? DYAD_S_IFDIR : DYAD_S_IFCHR;
    return 0;
}

static const struct vfs_ops devfs_ops = {
    .open = devfs_open, .close = devfs_close, .read = devfs_read,
    .write = devfs_write, .lseek = devfs_lseek, .ioctl = devfs_ioctl,
    .fstat = devfs_fstat, .stat = devfs_stat, .getdents = devfs_getdents, .poll = devfs_poll
};

int devfs_init(void)
{
    return vfs_mount("/dev", &devfs_ops, NULL);
}
