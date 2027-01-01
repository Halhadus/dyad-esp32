/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <dyad/xipfs.h>
#include <dyad/vfs.h>
#include <dyad/proc.h>

#define XIP_MAGIC 0x50495844u /* DXIP */
struct xip_header { uint32_t magic, version, count, ram_size; };
struct xip_entry { char name[32]; uint32_t offset, size; uint8_t digest[32]; };
extern const uint8_t _xip_catalog_start[], _xip_catalog_end[];
STATIC_ASSERT(sizeof(struct xip_entry) == 72, "XIP catalog ABI");

static const struct xip_header *catalog(void)
{
    size_t n = (uintptr_t)_xip_catalog_end - (uintptr_t)_xip_catalog_start;
    const struct xip_header *h = (const void *)_xip_catalog_start;
    if (n < sizeof(*h) || h->magic != XIP_MAGIC || h->version != 1 || !h->count ||
        h->count > 64 || h->count > (n - sizeof(*h)) / sizeof(struct xip_entry) ||
        h->ram_size > APP_XIP_DRAM_SIZE || h->ram_size % APP_XIP_ALIGN)
        return NULL;
    return h;
}

size_t xipfs_ram_reserved(void)
{
    const struct xip_header *h = catalog();
    return h ? h->ram_size : 0;
}

static const struct xip_entry *entries(const struct xip_header *h)
{
    return (const void *)(h + 1);
}

static const struct xip_entry *find(const char *name)
{
    const struct xip_header *h = catalog();
    if (!h || !name) return NULL;
    for (unsigned i = 0; i < h->count; i++)
        if (!strcmp(name, entries(h)[i].name)) return &entries(h)[i];
    return NULL;
}

static bool root(const char *path) { return path && (!path[0] || !strcmp(path, "/")); }

static int xip_open(struct vfs_mount *m, struct vfs_file *f, const char *path, int flags, int mode)
{
    (void)m; (void)mode;
    if ((flags & DYAD_O_ACCMODE) != DYAD_O_RDONLY || (flags & (DYAD_O_CREAT | DYAD_O_TRUNC | DYAD_O_APPEND)))
        return -EROFS;
    if (root(path)) { f->is_dir = true; return 0; }
    const struct xip_entry *e = find(path);
    if (!e) return -ENOENT;
    if (flags & DYAD_O_DIRECTORY) return -ENOTDIR;
    f->priv = (void *)e;
    return 0;
}

static ssize_t xip_read(struct vfs_file *f, void *buf, size_t n)
{
    if (f->is_dir) return -EISDIR;
    if (f->pos < 0 || (n && !buf)) return -EINVAL;
    const struct xip_entry *e = f->priv;
    if ((uint64_t)f->pos >= e->size) return 0;
    n = MIN(n, e->size - (size_t)f->pos);
    memcpy(buf, _xip_catalog_start + e->offset + (size_t)f->pos, n);
    f->pos += n;
    return n;
}

static off_t xip_seek(struct vfs_file *f, off_t off, int whence)
{
    const struct xip_entry *e = f->priv;
    off_t base = whence == DYAD_SEEK_SET ? 0 : whence == DYAD_SEEK_CUR ? f->pos :
                 whence == DYAD_SEEK_END ? (f->is_dir ? (off_t)catalog()->count : (off_t)e->size) : -1;
    if (base < 0 || (off > 0 && base > INT64_MAX - off) ||
        (off < 0 && (uint64_t)base < 0u - (uint64_t)off)) return -EINVAL;
    return f->pos = base + off;
}

static int xip_stat_entry(const struct xip_entry *e, bool dir, struct dyad_stat *st)
{
    if (!st) return -EINVAL;
    if (!dir && !e) return -ENOENT;
    memset(st, 0, sizeof(*st));
    st->st_mode = dir ? DYAD_S_IFDIR | 0555u : DYAD_S_IFREG | 0555u;
    st->st_size = e ? e->size : 0;
    return 0;
}

static int xip_fstat(struct vfs_file *f, struct dyad_stat *st) { return xip_stat_entry(f->priv, f->is_dir, st); }
static int xip_stat(struct vfs_mount *m, const char *path, struct dyad_stat *st)
{
    (void)m;
    return xip_stat_entry(find(path), root(path), st);
}

static int xip_getdents(struct vfs_file *f, struct dyad_dirent *buf, size_t n)
{
    if (!f->is_dir) return -ENOTDIR;
    if (!buf || n < sizeof(*buf) || f->pos < 0) return -EINVAL;
    const struct xip_header *h = catalog();
    size_t written = 0;
    while (written < n / sizeof(*buf) && (uint64_t)f->pos < h->count) {
        unsigned i = f->pos++;
        struct dyad_dirent *d = &buf[written++];
        memset(d, 0, sizeof(*d));
        d->d_ino = i + 1u;
        d->d_reclen = sizeof(*d);
        d->d_type = DYAD_DT_REG;
        strlcpy(d->d_name, entries(h)[i].name, sizeof(d->d_name));
    }
    return written * sizeof(*buf);
}

void xipfs_stats(size_t *bytes, unsigned *count)
{
    const struct xip_header *h = catalog();
    if (bytes) *bytes = h ? (uintptr_t)_xip_catalog_end - (uintptr_t)_xip_catalog_start : 0;
    if (count) *count = h ? h->count : 0;
}

static int xip_statfs(struct vfs_mount *m, struct dyad_statfs *st)
{
    (void)m;
    if (!st) return -EINVAL;
    size_t bytes;
    unsigned count;
    xipfs_stats(&bytes, &count);
    if (!count) return -ENOEXEC;
    *st = (struct dyad_statfs){ .f_bsize = 32u, .f_blocks = ALIGN_UP(bytes, 32u) / 32u,
                                 .f_bfree = 0, .f_files = count, .f_type = 0x58495000u };
    return 0;
}

static ssize_t xip_write(struct vfs_file *f, const void *buf, size_t n)
{ (void)f; (void)buf; (void)n; return -EROFS; }
static int xip_unlink(struct vfs_mount *m, const char *path)
{ (void)m; (void)path; return -EROFS; }
static int xip_mkdir(struct vfs_mount *m, const char *path, int mode)
{ (void)mode; return xip_unlink(m, path); }
static int xip_rename(struct vfs_mount *m, const char *from, const char *to)
{ (void)to; return xip_unlink(m, from); }

static const struct vfs_ops xip_ops = {
    .open = xip_open, .read = xip_read, .write = xip_write, .lseek = xip_seek,
    .fstat = xip_fstat, .stat = xip_stat, .getdents = xip_getdents,
    .unlink = xip_unlink, .mkdir = xip_mkdir, .rmdir = xip_unlink, .rename = xip_rename, .statfs = xip_statfs
};

int xipfs_init(void)
{
    const struct xip_header *h = catalog();
    if (!h) return -ENOEXEC;
    size_t len = (uintptr_t)_xip_catalog_end - (uintptr_t)_xip_catalog_start;
    size_t min_off = ALIGN_UP(sizeof(*h) + h->count * sizeof(struct xip_entry), 32u);
    for (unsigned i = 0; i < h->count; i++) {
        const struct xip_entry *e = &entries(h)[i];
        size_t name_len = strnlen(e->name, sizeof(e->name));
        if (!name_len || name_len == sizeof(e->name) || strchr(e->name, '/') ||
            e->offset < min_off || (e->offset & 31u) || e->offset > len || !e->size || e->size > len - e->offset)
            return -ENOEXEC;
        for (unsigned j = 0; j < i; j++)
            if (!strcmp(e->name, entries(h)[j].name)) return -ENOEXEC;
        min_off = e->offset + e->size;
    }
    return vfs_mount("/xip", &xip_ops, NULL);
}

bool xipfs_elf(int fd, const uint8_t **bytes, size_t *size, uint8_t digest[32])
{
    struct vfs_file *f = vfs_get_file(fd);
    if (!f) return false;
    bool ok = f->ops == &xip_ops && !f->is_dir && f->priv;
    if (ok) {
        const struct xip_entry *e = f->priv;
        *bytes = _xip_catalog_start + e->offset;
        *size = e->size;
        memcpy(digest, e->digest, 32);
    }
    vfs_put_file(f);
    return ok;
}
