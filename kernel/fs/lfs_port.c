/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <dyad/kernel.h>
#include <dyad/vfs.h>
#include <dyad/flash.h>
#include <dyad/mm.h>
#include <dyad/sync.h>
#include <dyad/proc.h>
#include <dyad/rgroup.h>
#include "littlefs/lfs.h"

static lfs_t g_lfs;
static bool lfs_mounted = false;
static struct mutex fs_lock;
static bool lfs_usage_valid;
static uint32_t lfs_usage_blocks;

#include <dyad/sched.h>

extern unsigned smp_online_count(void);
static uint32_t fs_saved_cpumask;
static struct thread *fs_pinned_thread;

static int bd_lock(const struct lfs_config *cfg)
{
    (void)cfg;
    if (mutex_lock_timeout(&fs_lock, 0) < 0) return LFS_ERR_IO;
    if (fs_lock.recursion > 1) return 0;
    struct thread *t = current_thread();
    if (t && smp_online_count() > 1u && (t->cpumask != 1u || cpu_id() != 0)) {
        uint32_t old_mask = t->cpumask;
        if (thread_set_affinity(t->tid, 1u) < 0) {
            mutex_unlock(&fs_lock);
            return LFS_ERR_IO;
        }
        while (cpu_id() != 0) sched_yield();
        fs_saved_cpumask = old_mask;
        fs_pinned_thread = t;
    }
    return 0;
}

static int bd_unlock(const struct lfs_config *cfg)
{
    (void)cfg;
    if (fs_lock.recursion > 1) {
        mutex_unlock(&fs_lock);
        return 0;
    }
    struct thread *t = fs_pinned_thread;
    uint32_t old_mask = fs_saved_cpumask;
    fs_pinned_thread = NULL;
    fs_saved_cpumask = 0;
    mutex_unlock(&fs_lock);
    if (t && old_mask) thread_set_affinity(t->tid, old_mask);
    return 0;
}


static int bd_read(const struct lfs_config *c, lfs_block_t block,
                   lfs_off_t off, void *buf, lfs_size_t size)
{
    (void)c;
    uint32_t addr = CONFIG_FS_ADDR + block * FLASH_SECTOR_SIZE + off;
    return flash_read(addr, buf, size) == 0 ? LFS_ERR_OK : LFS_ERR_IO;
}

static int bd_prog(const struct lfs_config *c, lfs_block_t block,
                   lfs_off_t off, const void *buf, lfs_size_t size)
{
    (void)c;
    uint32_t addr = CONFIG_FS_ADDR + block * FLASH_SECTOR_SIZE + off;
    lfs_usage_valid = false;
    int r = flash_write(addr, buf, size);
    if (r < 0) klog_err("fs", "flash program failed at 0x%lx size %lu", (unsigned long)addr, (unsigned long)size);
    return r == 0 ? LFS_ERR_OK : LFS_ERR_IO;
}

static int bd_erase(const struct lfs_config *c, lfs_block_t block)
{
    (void)c;
    lfs_usage_valid = false;
    int r = flash_erase_sector(CONFIG_FS_ADDR + block * FLASH_SECTOR_SIZE);
    if (r < 0) klog_err("fs", "flash erase failed at block %lu", (unsigned long)block);
    return r == 0 ? LFS_ERR_OK : LFS_ERR_IO;
}

static int bd_sync(const struct lfs_config *c) { (void)c; return LFS_ERR_OK; }

#define LFS_CACHE_SIZE 512u
static uint8_t lfs_rbuf[LFS_CACHE_SIZE] __aligned(4);
static uint8_t lfs_pbuf[LFS_CACHE_SIZE] __aligned(4);
/* One lookahead bit per block, rounded to an 8-byte boundary. */
static uint8_t lfs_lbuf[ALIGN_UP((CONFIG_FS_SIZE / FLASH_SECTOR_SIZE + 7u) / 8u, 8u)];

static const struct lfs_config lfs_cfg = {
    .read  = bd_read,
    .prog  = bd_prog,
    .erase = bd_erase,
    .sync  = bd_sync,
    .lock = bd_lock,
    .unlock = bd_unlock,
    .read_size = 16,
    .prog_size = 32,
    .block_size = FLASH_SECTOR_SIZE,
    .block_count = CONFIG_FS_SIZE / FLASH_SECTOR_SIZE,
    .block_cycles = 500,
    .cache_size = LFS_CACHE_SIZE,
    .inline_max = 256,
    .lookahead_size = sizeof(lfs_lbuf),
    .read_buffer = lfs_rbuf,
    .prog_buffer = lfs_pbuf,
    .lookahead_buffer = lfs_lbuf,
};

static int lfs_map_err(int r)
{
    switch (r) {
    case LFS_ERR_OK: return 0;
    case LFS_ERR_NOENT: return -ENOENT;
    case LFS_ERR_EXIST: return -EEXIST;
    case LFS_ERR_NOTDIR: return -ENOTDIR;
    case LFS_ERR_ISDIR: return -EISDIR;
    case LFS_ERR_NOTEMPTY: return -ENOTEMPTY;
    case LFS_ERR_NOSPC: return -ENOSPC;
    case LFS_ERR_NOMEM: return -ENOMEM;
    case LFS_ERR_NAMETOOLONG: return -ENAMETOOLONG;
    case LFS_ERR_INVAL: return -EINVAL;
    case LFS_ERR_FBIG: return -EFBIG;
    default: return -EIO;
    }
}

/* Store ownership on the file itself. Unattributed files belong to root.
 * LittleFS moves custom attributes with the file on rename. */
#define LFS_ATTR_OWNER 0x01u
static int lfs_owner_lookup(const char *path)
{
    uint8_t owner = 0;
    lfs_ssize_t r = lfs_getattr(&g_lfs, path, LFS_ATTR_OWNER, &owner, sizeof(owner));
    if (r == LFS_ERR_NOATTR) return 0;
    if (r < 0) return lfs_map_err((int)r);
    if (r != sizeof(owner) || owner >= RGROUP_MAX) return -EIO;
    return owner;
}

struct lfs_handle {
    lfs_file_t file;
    struct lfs_file_config cfg;
    uint8_t buf[LFS_CACHE_SIZE];
    int8_t owner_rg;
    bool writable;
    struct lfs_handle *next;
    char path[96];
};
static struct lfs_handle *lfs_open_files;

static const char *lfs_relpath(const char *path)
{
    while (*path == '/') path++;
    return path;
}

/* LittleFS does not keep a writable inode alive across rename/remove.
 * Refuse destructive operations while that entry or a descendant is open. */
static bool lfs_path_busy(const char *path, bool descendants, bool writers_only)
{
    path = lfs_relpath(path);
    size_t len = strlen(path);
    for (struct lfs_handle *h = lfs_open_files; h; h = h->next) {
        if (writers_only && !h->writable) continue;
        if (!strcmp(path, h->path) || (descendants && (!len ||
            (!strncmp(path, h->path, len) && h->path[len] == '/')))) return true;
    }
    return false;
}

static int lfs_open_v(struct vfs_mount *m, struct vfs_file *f, const char *path, int flags, int mode)
{
    (void)m; (void)mode;
    if (!lfs_mounted) return -ENODEV;
    if (flags & DYAD_O_DIRECTORY) {
        lfs_dir_t *d = kzalloc(sizeof(*d), MEM_KERNEL);
        if (!d) return -ENOMEM;
        int dr = lfs_dir_open(&g_lfs, d, path[0] ? path : "/");
        if (dr < 0) { kfree(d); return lfs_map_err(dr); }
        f->priv = d;
        f->is_dir = true;
        return 0;
    }
    int acc = flags & DYAD_O_ACCMODE;
    int lf = 0;
    if (acc == DYAD_O_RDONLY) lf |= LFS_O_RDONLY;
    else if (acc == DYAD_O_WRONLY) lf |= LFS_O_WRONLY;
    else lf |= LFS_O_RDWR;
    if (flags & DYAD_O_CREAT) lf |= LFS_O_CREAT;
    if ((flags & DYAD_O_TRUNC) && acc != DYAD_O_RDONLY) lf |= LFS_O_TRUNC;
    if (flags & DYAD_O_APPEND) lf |= LFS_O_APPEND;
    if (flags & DYAD_O_EXCL) lf |= LFS_O_EXCL;

    struct proc *cp = proc_current();
    int caller_rg = cp ? cp->rgroup_id : 0;
    struct lfs_handle *h = kzalloc(sizeof(*h), MEM_INTERNAL);
    if (!h) return -ENOMEM;
    struct lfs_info pre;
    bool track_storage = acc != DYAD_O_RDONLY || (flags & DYAD_O_CREAT);
    if (strlcpy(h->path, lfs_relpath(path), sizeof(h->path)) >= sizeof(h->path)) { kfree(h); return -ENAMETOOLONG; }
    if (bd_lock(&lfs_cfg) < 0) { kfree(h); return -EIO; }
    if (acc != DYAD_O_RDONLY && lfs_path_busy(path, false, !(flags & DYAD_O_TRUNC))) {
        bd_unlock(&lfs_cfg);
        kfree(h);
        return -EBUSY;
    }
    int sr = track_storage ? lfs_stat(&g_lfs, path, &pre) : LFS_ERR_NOENT;
    if (sr < 0 && sr != LFS_ERR_NOENT) {
        bd_unlock(&lfs_cfg);
        kfree(h);
        return lfs_map_err(sr);
    }
    bool existed = sr == LFS_ERR_OK && pre.type == LFS_TYPE_REG;
    int owner_rg = existed ? lfs_owner_lookup(path) : caller_rg;
    if (owner_rg < 0) {
        bd_unlock(&lfs_cfg);
        kfree(h);
        return owner_rg;
    }

    h->cfg.buffer = h->buf;
    h->owner_rg = (int8_t)owner_rg;
    if (track_storage) lfs_usage_valid = false;
    int r = lfs_file_opencfg(&g_lfs, &h->file, path, lf, &h->cfg);
    if (r < 0) {
        bd_unlock(&lfs_cfg);
        kfree(h);
        int mr = lfs_map_err(r);
        if (mr == -EIO) klog_warn("fs", "littlefs open failed (%d)", r);
        return mr;
    }
    if (!existed && (flags & DYAD_O_CREAT) && caller_rg != 0) {
        uint8_t owner = (uint8_t)caller_rg;
        r = lfs_setattr(&g_lfs, path, LFS_ATTR_OWNER, &owner, sizeof(owner));
        if (r < 0) {
            (void)lfs_file_close(&g_lfs, &h->file);
            (void)lfs_remove(&g_lfs, path);
            bd_unlock(&lfs_cfg);
            kfree(h);
            return lfs_map_err(r);
        }
    }
    if (existed && (flags & DYAD_O_TRUNC) && acc != DYAD_O_RDONLY && pre.size > 0)
        rgroup_charge_storage(owner_rg, -(ssize_t)pre.size);
    h->writable = acc != DYAD_O_RDONLY;
    h->next = lfs_open_files;
    lfs_open_files = h;
    bd_unlock(&lfs_cfg);
    f->priv = h;
    return 0;
}

static int lfs_close_v(struct vfs_file *f)
{
    if (!f->priv) return 0;
    if (bd_lock(&lfs_cfg) < 0) return -EIO;
    if (!f->is_dir && (((struct lfs_handle *)f->priv)->file.flags &
        (LFS_F_DIRTY | LFS_F_DUSTY | LFS_F_WRITING))) lfs_usage_valid = false;
    int r = f->is_dir ? lfs_dir_close(&g_lfs, f->priv) : lfs_file_close(&g_lfs, f->priv);
    if (!f->is_dir) {
        struct lfs_handle **link = &lfs_open_files;
        while (*link && *link != f->priv) link = &(*link)->next;
        if (*link) *link = (*link)->next;
    }
    bd_unlock(&lfs_cfg);
    kfree(f->priv);
    f->priv = NULL;
    return lfs_map_err(r);
}

static ssize_t lfs_read_v(struct vfs_file *f, void *buf, size_t n)
{
    if (f->is_dir) return -EISDIR;
    if (n && !buf) return -EINVAL;
    if (bd_lock(&lfs_cfg) < 0) return -EIO;
    if (((struct lfs_handle *)f->priv)->file.flags & LFS_F_WRITING) lfs_usage_valid = false;
    lfs_ssize_t r = lfs_file_read(&g_lfs, f->priv, buf, (lfs_size_t)n);
    bd_unlock(&lfs_cfg);
    return r < 0 ? lfs_map_err((int)r) : (ssize_t)r;
}

static ssize_t lfs_write_v(struct vfs_file *f, const void *buf, size_t n)
{
    if (f->is_dir) return -EISDIR;
    if (n && !buf) return -EINVAL;
    struct lfs_handle *h = f->priv;
    if (!h) return -EINVAL;
    if (!n) return 0;
    if (n > LFS_FILE_MAX) return -EFBIG;
    if (bd_lock(&lfs_cfg) < 0) return -EIO;
    int rg = (int)h->owner_rg;
    lfs_soff_t old_sz = lfs_file_size(&g_lfs, &h->file);
    lfs_soff_t cur_pos = lfs_file_tell(&g_lfs, &h->file);
    if (old_sz < 0 || cur_pos < 0) {
        bd_unlock(&lfs_cfg);
        return lfs_map_err(old_sz < 0 ? old_sz : cur_pos);
    }
    lfs_usage_valid = false;
    bool append_seek = (f->flags & DYAD_O_APPEND) && cur_pos != old_sz;
    if (append_seek) cur_pos = old_sz;
    if (n > (size_t)LFS_FILE_MAX - (size_t)cur_pos) {
        bd_unlock(&lfs_cfg);
        return -EFBIG;
    }
    size_t end_pos = (size_t)cur_pos + n;
    size_t growth = end_pos > (size_t)old_sz ? end_pos - (size_t)old_sz : 0;
    if (growth && !rgroup_check_storage(rg, growth)) {
        bd_unlock(&lfs_cfg);
        return -ENOSPC;
    }
    if (append_seek) {
        lfs_soff_t pos = lfs_file_seek(&g_lfs, &h->file, 0, LFS_SEEK_END);
        if (pos < 0) {
            bd_unlock(&lfs_cfg);
            return lfs_map_err((int)pos);
        }
    }
    lfs_ssize_t r = lfs_file_write(&g_lfs, &h->file, buf, (lfs_size_t)n);
    if (r > 0) {
        size_t written_end = (size_t)cur_pos + (size_t)r;
        if (written_end > (size_t)old_sz)
            rgroup_charge_storage(rg, (ssize_t)(written_end - (size_t)old_sz));
    }
    bd_unlock(&lfs_cfg);
    if (r < 0) klog_err("fs", "littlefs file write failed (%ld)", (long)r);
    return r < 0 ? lfs_map_err((int)r) : (ssize_t)r;
}

static off_t lfs_lseek_v(struct vfs_file *f, off_t off, int whence)
{
    if (f->is_dir) return -EISDIR;
    int lw = (whence == DYAD_SEEK_SET) ? LFS_SEEK_SET :
             (whence == DYAD_SEEK_CUR) ? LFS_SEEK_CUR :
             (whence == DYAD_SEEK_END) ? LFS_SEEK_END : -1;
    if (lw < 0 || off < INT32_MIN || off > INT32_MAX) return -EINVAL;
    if (bd_lock(&lfs_cfg) < 0) return -EIO;
    if (((struct lfs_handle *)f->priv)->file.flags & LFS_F_WRITING) lfs_usage_valid = false;
    lfs_soff_t r = lfs_file_seek(&g_lfs, f->priv, (lfs_soff_t)off, lw);
    bd_unlock(&lfs_cfg);
    return r < 0 ? lfs_map_err((int)r) : (off_t)r;
}

static int lfs_fstat_v(struct vfs_file *f, struct dyad_stat *st)
{
    if (!st) return -EINVAL;
    memset(st, 0, sizeof(*st));
    st->st_mode = f->is_dir ? DYAD_S_IFDIR : DYAD_S_IFREG;
    st->st_blksize = FLASH_SECTOR_SIZE;
    if (!f->is_dir) {
        lfs_soff_t sz = lfs_file_size(&g_lfs, f->priv);
        if (sz < 0) return lfs_map_err((int)sz);
        st->st_size = (uint64_t)sz;
    }
    return 0;
}

static int lfs_stat_v(struct vfs_mount *m, const char *path, struct dyad_stat *st)
{
    (void)m;
    if (!st) return -EINVAL;
    struct lfs_info info;
    int r = lfs_stat(&g_lfs, path, &info);
    if (r < 0) return lfs_map_err(r);
    memset(st, 0, sizeof(*st));
    st->st_mode = (info.type == LFS_TYPE_DIR) ? DYAD_S_IFDIR : DYAD_S_IFREG;
    st->st_size = info.size;
    st->st_blksize = FLASH_SECTOR_SIZE;
    return 0;
}

static int lfs_unlink_v(struct vfs_mount *m, const char *path)
{
    (void)m;
    if (bd_lock(&lfs_cfg) < 0) return -EIO;
    if (lfs_path_busy(path, false, false)) { bd_unlock(&lfs_cfg); return -EBUSY; }
    struct lfs_info info;
    int r = lfs_stat(&g_lfs, path, &info);
    if (r < 0 || info.type == LFS_TYPE_DIR) {
        bd_unlock(&lfs_cfg);
        return r < 0 ? lfs_map_err(r) : -EISDIR;
    }
    int owner_rg = lfs_owner_lookup(path);
    if (owner_rg < 0) { bd_unlock(&lfs_cfg); return owner_rg; }
    int ur = lfs_remove(&g_lfs, path);
    if (ur == LFS_ERR_OK && info.size > 0) rgroup_charge_storage(owner_rg, -(ssize_t)info.size);
    bd_unlock(&lfs_cfg);
    return lfs_map_err(ur);
}

static int lfs_rmdir_v(struct vfs_mount *m, const char *path)
{
    (void)m;
    struct lfs_info info;
    int r = lfs_stat(&g_lfs, path, &info);
    if (r < 0) return lfs_map_err(r);
    if (info.type != LFS_TYPE_DIR) return -ENOTDIR;
    return lfs_map_err(lfs_remove(&g_lfs, path));
}

static int lfs_mkdir_v(struct vfs_mount *m, const char *path, int mode)
{
    (void)m; (void)mode;
    return lfs_map_err(lfs_mkdir(&g_lfs, path));
}

static int lfs_rename_v(struct vfs_mount *m, const char *oldp, const char *newp)
{
    (void)m;
    if (bd_lock(&lfs_cfg) < 0) return -EIO;
    if (strcmp(oldp, newp) && (lfs_path_busy(oldp, true, false) || lfs_path_busy(newp, true, false))) {
        bd_unlock(&lfs_cfg);
        return -EBUSY;
    }
    struct lfs_info dst;
    int dr = strcmp(oldp, newp) ? lfs_stat(&g_lfs, newp, &dst) : LFS_ERR_NOENT;
    if (dr < 0 && dr != LFS_ERR_NOENT) { bd_unlock(&lfs_cfg); return lfs_map_err(dr); }
    int owner = dr == 0 && dst.type == LFS_TYPE_REG ? lfs_owner_lookup(newp) : 0;
    if (owner < 0) { bd_unlock(&lfs_cfg); return owner; }
    int r = lfs_rename(&g_lfs, oldp, newp);
    if (r == 0 && dr == 0 && dst.type == LFS_TYPE_REG && dst.size > 0)
        rgroup_charge_storage(owner, -(ssize_t)dst.size);
    bd_unlock(&lfs_cfg);
    return lfs_map_err(r);
}

static int lfs_fsync_v(struct vfs_file *f)
{
    if (f->is_dir) return 0;
    if (bd_lock(&lfs_cfg) < 0) return -EIO;
    if (((struct lfs_handle *)f->priv)->file.flags & (LFS_F_DIRTY | LFS_F_DUSTY | LFS_F_WRITING))
        lfs_usage_valid = false;
    int r = lfs_file_sync(&g_lfs, f->priv);
    bd_unlock(&lfs_cfg);
    return lfs_map_err(r);
}

static int lfs_getdents_v(struct vfs_file *f, struct dyad_dirent *buf, size_t n)
{
    if (!f->is_dir) return -ENOTDIR;
    if (!buf || n < sizeof(*buf)) return -EINVAL;
    int max = (int)(n / sizeof(*buf));
    int written = 0;
    struct lfs_info info;
    while (written < max) {
        int r = lfs_dir_read(&g_lfs, f->priv, &info);
        if (r < 0) return written ? written * (int)sizeof(*buf) : lfs_map_err(r);
        if (r == 0) break;
        f->pos++;
        buf[written].d_ino = (uint32_t)f->pos;
        buf[written].d_reclen = sizeof(*buf);
        buf[written].d_type = (info.type == LFS_TYPE_DIR) ? DYAD_DT_DIR : DYAD_DT_REG;
        strlcpy(buf[written].d_name, info.name, sizeof(buf[written].d_name));
        written++;
    }
    return written * (int)sizeof(*buf);
}

struct lfs_usage {
    uint8_t seen[(CONFIG_FS_SIZE / FLASH_SECTOR_SIZE + 7u) / 8u];
    uint32_t blocks;
};

static int lfs_usage_visit(void *arg, lfs_block_t block)
{
    struct lfs_usage *u = arg;
    if (block >= lfs_cfg.block_count) return LFS_ERR_CORRUPT;
    uint8_t *byte = &u->seen[block / 8u], mask = (uint8_t)BIT(block % 8u);
    if (!(*byte & mask)) { *byte |= mask; u->blocks++; }
    return 0;
}

static int lfs_statfs_v(struct vfs_mount *m, struct dyad_statfs *st)
{
    (void)m;
    if (!st) return -EINVAL;
    if (bd_lock(&lfs_cfg) < 0) return -EIO;
    if (!lfs_usage_valid) {
        struct lfs_usage u = {0};
        int r = lfs_fs_traverse(&g_lfs, lfs_usage_visit, &u);
        if (r < 0) { bd_unlock(&lfs_cfg); return lfs_map_err(r); }
        lfs_usage_blocks = u.blocks;
        lfs_usage_valid = true;
    }
    st->f_bsize = FLASH_SECTOR_SIZE;
    st->f_blocks = lfs_cfg.block_count;
    st->f_bfree = lfs_cfg.block_count - lfs_usage_blocks;
    st->f_files = 0;
    st->f_type = 0x4c465300u;
    bd_unlock(&lfs_cfg);
    return 0;
}

static const struct vfs_ops lfs_vops = {
    .open = lfs_open_v, .close = lfs_close_v, .read = lfs_read_v, .write = lfs_write_v,
    .lseek = lfs_lseek_v, .fstat = lfs_fstat_v, .stat = lfs_stat_v, .unlink = lfs_unlink_v,
    .mkdir = lfs_mkdir_v, .rmdir = lfs_rmdir_v, .rename = lfs_rename_v, .fsync = lfs_fsync_v,
    .getdents = lfs_getdents_v, .statfs = lfs_statfs_v
};

static bool partition_erased(void)
{
    const size_t chunk = FLASH_SECTOR_SIZE;
    uint32_t *heap = kmalloc(chunk, MEM_INTERNAL);
    uint32_t fallback[128];
    uint32_t *buf = heap ? heap : fallback;
    size_t bsz = heap ? chunk : sizeof(fallback);
    bool erased = true;
    for (uint32_t off = 0; off < CONFIG_FS_SIZE; off += (uint32_t)bsz) {
        size_t n = MIN(bsz, (size_t)(CONFIG_FS_SIZE - off));
        if (flash_read(CONFIG_FS_ADDR + off, buf, n) < 0) { erased = false; break; }
        for (size_t i = 0; i < n / 4u; i++) {
            if (buf[i] != UINT32_MAX) { erased = false; break; }
        }
        if (!erased) break;
    }
    if (heap) kfree(heap);
    return erased;
}

int lfs_mount_root(void)
{
    mutex_init_named(&fs_lock, "littlefs", true, 0);
    int r = lfs_mount(&g_lfs, &lfs_cfg);
    if (r == LFS_ERR_CORRUPT && partition_erased()) {
        r = lfs_format(&g_lfs, &lfs_cfg);
        if (!r) r = lfs_mount(&g_lfs, &lfs_cfg);
    }
    if (r < 0) {
        klog_err("fs", "littlefs mount failed (%d)", r);
        return -EIO;
    }
    lfs_mounted = true;
    lfs_mkdir(&g_lfs, "/bin");
    lfs_mkdir(&g_lfs, "/tmp");
    lfs_mkdir(&g_lfs, "/etc");
    lfs_usage_valid = false;
    klog_info("fs", "littlefs mounted at / (%u KiB)", (unsigned)(CONFIG_FS_SIZE / 1024u));
    return vfs_mount("/", &lfs_vops, &g_lfs);
}
