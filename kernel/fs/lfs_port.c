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
    int r = flash_write(addr, buf, size);
    if (r < 0) klog_err("fs", "flash program failed at 0x%lx size %lu", (unsigned long)addr, (unsigned long)size);
    return r == 0 ? LFS_ERR_OK : LFS_ERR_IO;
}

static int bd_erase(const struct lfs_config *c, lfs_block_t block)
{
    (void)c;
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

#define LFS_OWNER_MAX 16
struct lfs_owner_ent {
    uint32_t hash;
    int8_t   owner_rg;
    uint8_t  used;
    uint16_t _pad;
};
static struct lfs_owner_ent lfs_owners[LFS_OWNER_MAX];
static spinlock_t lfs_owner_lock = SPINLOCK_INIT;
/* Protected by the outer filesystem transaction lock. */
static bool lfs_owner_dirty;

static bool lfs_is_fsq_path(const char *path)
{
    if (!path) return false;
    while (*path == '/') path++;
    return strcmp(path, "etc/.fsq") == 0 || strcmp(path, "etc/.fsq.tmp") == 0;
}

static uint32_t lfs_path_hash(const char *path)
{
    uint32_t h = 2166136261u;
    if (!path) return h;
    while (*path == '/') path++;
    for (const unsigned char *p = (const unsigned char *)path; *p; p++) {
        h ^= *p;
        h *= 16777619u;
    }
    return h ? h : 1u;
}

static int lfs_owner_lookup(const char *path, int fallback_rg)
{
    uint32_t h = lfs_path_hash(path);
    int res = fallback_rg;
    uint32_t f = spin_lock_irqsave(&lfs_owner_lock);
    for (int i = 0; i < LFS_OWNER_MAX; i++) {
        if (lfs_owners[i].used && lfs_owners[i].hash == h) {
            res = lfs_owners[i].owner_rg;
            break;
        }
    }
    spin_unlock_irqrestore(&lfs_owner_lock, f);
    return res;
}

static void lfs_owner_save(void)
{
    if (!lfs_mounted || !lfs_owner_dirty) return;
    struct lfs_owner_ent snap[LFS_OWNER_MAX];
    uint32_t fl = spin_lock_irqsave(&lfs_owner_lock);
    memcpy(snap, lfs_owners, sizeof(snap));
    spin_unlock_irqrestore(&lfs_owner_lock, fl);

    lfs_file_t f;
    struct lfs_file_config cfg = { 0 };
    uint8_t buf[LFS_CACHE_SIZE];
    cfg.buffer = buf;
    if (lfs_file_opencfg(&g_lfs, &f, "/etc/.fsq.tmp",
                         LFS_O_WRONLY | LFS_O_CREAT | LFS_O_TRUNC, &cfg) == LFS_ERR_OK) {
        lfs_ssize_t w = lfs_file_write(&g_lfs, &f, snap, sizeof(snap));
        int cr = lfs_file_close(&g_lfs, &f);
        if (w == (lfs_ssize_t)sizeof(snap) && cr == LFS_ERR_OK &&
            lfs_rename(&g_lfs, "/etc/.fsq.tmp", "/etc/.fsq") == LFS_ERR_OK)
            lfs_owner_dirty = false;
        else
            (void)lfs_remove(&g_lfs, "/etc/.fsq.tmp");
    }
}

static void lfs_owner_load(void)
{
    struct lfs_owner_ent snap[LFS_OWNER_MAX];
    memset(snap, 0, sizeof(snap));
    lfs_file_t f;
    struct lfs_file_config cfg = { 0 };
    uint8_t buf[LFS_CACHE_SIZE];
    cfg.buffer = buf;
    if (lfs_file_opencfg(&g_lfs, &f, "/etc/.fsq", LFS_O_RDONLY, &cfg) == LFS_ERR_OK) {
        lfs_ssize_t r = lfs_file_read(&g_lfs, &f, snap, sizeof(snap));
        (void)lfs_file_close(&g_lfs, &f);
        if (r != (lfs_ssize_t)sizeof(snap)) memset(snap, 0, sizeof(snap));
    }
    uint32_t fl = spin_lock_irqsave(&lfs_owner_lock);
    memcpy(lfs_owners, snap, sizeof(lfs_owners));
    spin_unlock_irqrestore(&lfs_owner_lock, fl);
}

static void lfs_owner_set(const char *path, int rg)
{
    uint32_t h = lfs_path_hash(path);
    int free_i = -1;
    uint32_t fl = spin_lock_irqsave(&lfs_owner_lock);
    for (int i = 0; i < LFS_OWNER_MAX; i++) {
        if (lfs_owners[i].used && lfs_owners[i].hash == h) {
            if (lfs_owners[i].owner_rg != (int8_t)rg) {
                lfs_owners[i].owner_rg = (int8_t)rg;
                lfs_owner_dirty = true;
            }
            spin_unlock_irqrestore(&lfs_owner_lock, fl);
            return;
        }
        if (!lfs_owners[i].used && free_i < 0) free_i = i;
    }
    if (free_i >= 0) {
        lfs_owners[free_i].hash = h;
        lfs_owners[free_i].owner_rg = (int8_t)rg;
        lfs_owners[free_i].used = 1u;
        lfs_owner_dirty = true;
    }
    spin_unlock_irqrestore(&lfs_owner_lock, fl);
}

static void lfs_owner_clear(const char *path)
{
    uint32_t h = lfs_path_hash(path);
    uint32_t fl = spin_lock_irqsave(&lfs_owner_lock);
    for (int i = 0; i < LFS_OWNER_MAX; i++) {
        if (lfs_owners[i].used && lfs_owners[i].hash == h) {
            lfs_owners[i].used = 0u;
            lfs_owners[i].hash = 0u;
            lfs_owners[i].owner_rg = 0;
            lfs_owner_dirty = true;
            break;
        }
    }
    spin_unlock_irqrestore(&lfs_owner_lock, fl);
}

static void lfs_owner_move(const char *oldp, const char *newp)
{
    uint32_t oh = lfs_path_hash(oldp);
    uint32_t nh = lfs_path_hash(newp);
    if (oh == nh) return;
    bool changed = false;
    uint32_t fl = spin_lock_irqsave(&lfs_owner_lock);
    int found = -1;
    for (int i = 0; i < LFS_OWNER_MAX; i++) {
        if (lfs_owners[i].used && lfs_owners[i].hash == nh) {
            lfs_owners[i].used = 0u;
            lfs_owners[i].hash = 0u;
            lfs_owners[i].owner_rg = 0;
            changed = true;
        }
        if (lfs_owners[i].used && lfs_owners[i].hash == oh) found = i;
    }
    if (found >= 0) {
        lfs_owners[found].hash = nh;
        changed = true;
    }
    spin_unlock_irqrestore(&lfs_owner_lock, fl);
    if (changed) lfs_owner_dirty = true;
    lfs_owner_save();
}

struct lfs_handle {
    lfs_file_t file;
    struct lfs_file_config cfg;
    uint8_t buf[LFS_CACHE_SIZE];
    int8_t owner_rg;
};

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
    if (track_storage && bd_lock(&lfs_cfg) < 0) { kfree(h); return -EIO; }
    bool existed = track_storage && lfs_stat(&g_lfs, path, &pre) == LFS_ERR_OK && pre.type == LFS_TYPE_REG;
    int owner_rg = existed ? lfs_owner_lookup(path, caller_rg) : caller_rg;

    h->cfg.buffer = h->buf;
    h->owner_rg = (int8_t)owner_rg;
    int r = lfs_file_opencfg(&g_lfs, &h->file, path, lf, &h->cfg);
    if (r < 0) {
        if (track_storage) bd_unlock(&lfs_cfg);
        kfree(h);
        int mr = lfs_map_err(r);
        if (mr == -EIO) klog_warn("fs", "littlefs open failed (%d)", r);
        return mr;
    }
    if (!existed && (flags & DYAD_O_CREAT) && !lfs_is_fsq_path(path)) {
        lfs_owner_set(path, caller_rg);
        lfs_owner_save();
    }
    if (existed && (flags & DYAD_O_TRUNC) && acc != DYAD_O_RDONLY && pre.size > 0)
        rgroup_charge_storage(owner_rg, -(ssize_t)pre.size);
    if (track_storage) bd_unlock(&lfs_cfg);
    f->priv = h;
    return 0;
}

static int lfs_close_v(struct vfs_file *f)
{
    if (!f->priv) return 0;
    int r = f->is_dir ? lfs_dir_close(&g_lfs, f->priv) : lfs_file_close(&g_lfs, f->priv);
    kfree(f->priv);
    f->priv = NULL;
    return lfs_map_err(r);
}

static ssize_t lfs_read_v(struct vfs_file *f, void *buf, size_t n)
{
    if (f->is_dir) return -EISDIR;
    if (n && !buf) return -EINVAL;
    lfs_ssize_t r = lfs_file_read(&g_lfs, f->priv, buf, (lfs_size_t)n);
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
    lfs_soff_t r = lfs_file_seek(&g_lfs, f->priv, (lfs_soff_t)off, lw);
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
    struct lfs_info info;
    int r = lfs_stat(&g_lfs, path, &info);
    if (r < 0 || info.type == LFS_TYPE_DIR) {
        bd_unlock(&lfs_cfg);
        return r < 0 ? lfs_map_err(r) : -EISDIR;
    }
    struct proc *p = proc_current();
    int owner_rg = lfs_owner_lookup(path, p ? p->rgroup_id : 0);
    int ur = lfs_remove(&g_lfs, path);
    if (ur == LFS_ERR_OK) {
        if (info.size > 0) rgroup_charge_storage(owner_rg, -(ssize_t)info.size);
        if (!lfs_is_fsq_path(path)) {
            lfs_owner_clear(path);
            lfs_owner_save();
        }
    }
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
    int r = lfs_rename(&g_lfs, oldp, newp);
    if (r == LFS_ERR_OK && !lfs_is_fsq_path(oldp) && !lfs_is_fsq_path(newp))
        lfs_owner_move(oldp, newp);
    bd_unlock(&lfs_cfg);
    return lfs_map_err(r);
}

static int lfs_fsync_v(struct vfs_file *f)
{
    if (f->is_dir) return 0;
    return lfs_map_err(lfs_file_sync(&g_lfs, f->priv));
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

static int lfs_statfs_v(struct vfs_mount *m, struct dyad_statfs *st)
{
    (void)m;
    if (!st) return -EINVAL;
    lfs_ssize_t used = lfs_fs_size(&g_lfs);
    if (used < 0) return lfs_map_err((int)used);
    st->f_bsize = FLASH_SECTOR_SIZE;
    st->f_blocks = lfs_cfg.block_count;
    st->f_bfree = (used >= 0 && (uint32_t)used <= lfs_cfg.block_count) ? (lfs_cfg.block_count - (uint32_t)used) : 0;
    st->f_files = 0;
    st->f_type = 0x4c465300u;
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
    lfs_owner_load();
    klog_info("fs", "littlefs mounted at / (%u KiB)", (unsigned)(CONFIG_FS_SIZE / 1024u));
    return vfs_mount("/", &lfs_vops, &g_lfs);
}
