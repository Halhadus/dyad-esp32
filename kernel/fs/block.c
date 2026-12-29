/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Block device layer with I/O scheduling, merging, LRU buffer cache, read-ahead, and CRC32 integrity. */
#include <dyad/kernel.h>
#include <dyad/block.h>
#include <dyad/mm.h>
#include <dyad/sync.h>
#include <dyad/time.h>

#define BLK_BUF_SLOTS 4u
#define BLK_BUF_MAX   512u

struct blk_buf {
    bool     valid;
    bool     dirty;
    int      dev_id;
    uint32_t dev_gen;
    uint32_t lba;
    uint32_t ver;
    uint32_t last_use;
    uint32_t crc;
    uint8_t  data[BLK_BUF_MAX];
};

struct blk_dev {
    bool used;
    bool dying;
    bool read_only;
    uint8_t seq_reads;
    uint32_t gen;
    uint32_t dirty_lost;
    uint32_t last_read_lba;
    char name[24];
    uint32_t block_size;
    uint32_t num_blocks;
    const struct blk_ops *ops;
    void *priv;
    struct blk_stats stats;
};

static struct blk_dev blk_devs[BLK_MAX_DEVS];
static struct blk_buf bcache[BLK_BUF_SLOTS];
static uint32_t bcache_clock = 0;
static uint32_t g_blk_gen = 1u;
static uint32_t g_blk_dirty_lost_total = 0u;
static enum io_sched_policy g_io_sched = IO_SCHED_DEADLINE;
static spinlock_t blk_lock = SPINLOCK_INIT;

/* Serialize cache transactions and backend calls, including device removal. */
#ifdef HOST_TEST
static spinlock_t blk_io_lock = SPINLOCK_INIT;
static void lock_io(void) { spin_lock(&blk_io_lock); }
static void unlock_io(void) { spin_unlock(&blk_io_lock); }
#else
static struct mutex blk_io_lock;
static void lock_io(void) { mutex_lock(&blk_io_lock); }
static void unlock_io(void) { mutex_unlock(&blk_io_lock); }
#endif

static uint32_t blk_crc32(const void *data, size_t n)
{
    static const uint32_t nibble[16] = {
        0x00000000u, 0x1db71064u, 0x3b6e20c8u, 0x26d930acu,
        0x76dc4190u, 0x6b6b51f4u, 0x4db26158u, 0x5005713cu,
        0xedb88320u, 0xf00f9344u, 0xd6d6a3e8u, 0xcb61b38cu,
        0x9b64c2b0u, 0x86d3d2d4u, 0xa00ae278u, 0xbdbdf21cu,
    };
    const uint8_t *p = data;
    uint32_t crc = 0xffffffffu;
    for (size_t i = 0; i < n; i++) {
        crc ^= p[i];
        crc = (crc >> 4) ^ nibble[crc & 15u];
        crc = (crc >> 4) ^ nibble[crc & 15u];
    }
    return ~crc;
}

void blk_init(void)
{
#ifndef HOST_TEST
    mutex_init(&blk_io_lock);
#endif
    memset(blk_devs, 0, sizeof(blk_devs));
    memset(bcache, 0, sizeof(bcache));
    bcache_clock = 0;
    g_blk_gen = 1u;
    g_blk_dirty_lost_total = 0u;
    g_io_sched = IO_SCHED_DEADLINE;
}

int blk_register(const char *name, uint32_t block_size, uint32_t num_blocks,
                 const struct blk_ops *ops, void *priv, bool read_only)
{
    if (!name || !ops || block_size == 0 || num_blocks == 0) return -EINVAL;
    uint32_t f = spin_lock_irqsave(&blk_lock);
    for (int i = 0; i < BLK_MAX_DEVS; i++) {
        if (!blk_devs[i].used) {
            memset(&blk_devs[i], 0, sizeof(blk_devs[i]));
            blk_devs[i].used = true;
            blk_devs[i].dying = false;
            blk_devs[i].read_only = read_only;
            blk_devs[i].gen = g_blk_gen++;
            if (g_blk_gen == 0u) g_blk_gen = 1u;
            strlcpy(blk_devs[i].name, name, sizeof(blk_devs[i].name));
            blk_devs[i].block_size = block_size;
            blk_devs[i].num_blocks = num_blocks;
            blk_devs[i].ops = ops;
            blk_devs[i].priv = priv;
            spin_unlock_irqrestore(&blk_lock, f);
            return i;
        }
    }
    spin_unlock_irqrestore(&blk_lock, f);
    return -ENOSPC;
}

static int blk_unregister_locked(int id)
{
    if (id < 0 || id >= BLK_MAX_DEVS) return -EINVAL;
    uint32_t f = spin_lock_irqsave(&blk_lock);
    if (!blk_devs[id].used) { spin_unlock_irqrestore(&blk_lock, f); return -ENOENT; }
    /* Phase 1: mark dying to reject new submissions, snapshot ops & dirty slots, drop lock */
    blk_devs[id].dying = true;
    const struct blk_ops *ops = blk_devs[id].ops;
    void *priv = blk_devs[id].priv;
    uint32_t my_gen = blk_devs[id].gen;
    uint32_t lost = 0u;
    uint32_t bs = blk_devs[id].block_size;
    struct { uint32_t lba, crc; uint8_t data[BLK_BUF_MAX]; } dirty_copy[BLK_BUF_SLOTS];
    uint32_t n_dirty = 0u;
    for (uint32_t i = 0; i < BLK_BUF_SLOTS; i++) {
        if (bcache[i].valid && bcache[i].dev_id == id && bcache[i].dev_gen == my_gen) {
            if (bcache[i].dirty && n_dirty < BLK_BUF_SLOTS) {
                dirty_copy[n_dirty].lba = bcache[i].lba;
                dirty_copy[n_dirty].crc = bcache[i].crc;
                memcpy(dirty_copy[n_dirty].data, bcache[i].data, bs);
                n_dirty++;
            }
            bcache[i].valid = false;
            bcache[i].dirty = false;
        }
    }
    spin_unlock_irqrestore(&blk_lock, f);

    /* Phase 2: perform potentially blocking backend flush OUTSIDE blk_lock */
    if (n_dirty > 0u && ops && ops->write_blocks) {
        for (uint32_t i = 0; i < n_dirty; i++) {
            if (blk_crc32(dirty_copy[i].data, bs) != dirty_copy[i].crc ||
                ops->write_blocks(priv, dirty_copy[i].lba, 1u, dirty_copy[i].data) < 0)
                lost++;
        }
    } else if (n_dirty > 0u) {
        lost = n_dirty;
    }

    /* Phase 3: clear device slot (only if generation matches) and persist loss count */
    f = spin_lock_irqsave(&blk_lock);
    if (lost > 0u) g_blk_dirty_lost_total += lost;
    if (blk_devs[id].used && blk_devs[id].gen == my_gen)
        memset(&blk_devs[id], 0, sizeof(blk_devs[id]));
    spin_unlock_irqrestore(&blk_lock, f);
    return lost ? -EIO : 0;
}

int blk_unregister(int id)
{
    lock_io();
    int rc = blk_unregister_locked(id);
    unlock_io();
    return rc;
}

int blk_media_info(int id, uint32_t *block_size, uint32_t *count, uint32_t *generation)
{
    if (id < 0 || id >= BLK_MAX_DEVS) return -EINVAL;
    uint32_t f = spin_lock_irqsave(&blk_lock);
    const struct blk_dev *d = &blk_devs[id];
    if (!d->used || d->dying) {
        spin_unlock_irqrestore(&blk_lock, f);
        return -ENODEV;
    }
    if (block_size) *block_size = d->block_size;
    if (count) *count = d->num_blocks;
    if (generation) *generation = d->gen;
    spin_unlock_irqrestore(&blk_lock, f);
    return 0;
}

uint32_t blk_dirty_lost_total(void) { return g_blk_dirty_lost_total; }

int blk_find(const char *name)
{
    if (!name) return -EINVAL;
    uint32_t f = spin_lock_irqsave(&blk_lock);
    for (int i = 0; i < BLK_MAX_DEVS; i++) {
        if (blk_devs[i].used && !blk_devs[i].dying && strcmp(blk_devs[i].name, name) == 0) {
            spin_unlock_irqrestore(&blk_lock, f);
            return i;
        }
    }
    spin_unlock_irqrestore(&blk_lock, f);
    return -ENOENT;
}

void blk_set_io_sched(enum io_sched_policy pol)
{
    uint32_t f = spin_lock_irqsave(&blk_lock);
    g_io_sched = pol;
    spin_unlock_irqrestore(&blk_lock, f);
}

static struct blk_buf *bcache_lookup_locked(int id, uint32_t gen, uint32_t lba)
{
    for (uint32_t i = 0; i < BLK_BUF_SLOTS; i++) {
        if (bcache[i].valid && bcache[i].dev_id == id &&
            bcache[i].dev_gen == gen && bcache[i].lba == lba) {
            bcache[i].last_use = ++bcache_clock;
            return &bcache[i];
        }
    }
    return NULL;
}

/* Flush a single cache slot WITHOUT holding blk_lock during write_blocks(). */
static int bcache_flush_slot_idx(uint32_t idx)
{
    if (idx >= BLK_BUF_SLOTS) return -EINVAL;
    uint8_t snap[BLK_BUF_MAX];
    uint32_t f = spin_lock_irqsave(&blk_lock);
    struct blk_buf *b = &bcache[idx];
    if (!b->valid || !b->dirty) {
        spin_unlock_irqrestore(&blk_lock, f);
        return 0;
    }
    int dev_id = b->dev_id;
    uint32_t dev_gen = b->dev_gen;
    uint32_t lba = b->lba;
    uint32_t ver = b->ver;
    struct blk_dev *d = (dev_id >= 0 && dev_id < BLK_MAX_DEVS) ? &blk_devs[dev_id] : NULL;
    if (!d || !d->used || d->gen != dev_gen || !d->ops || !d->ops->write_blocks) {
        b->dirty = false;
        spin_unlock_irqrestore(&blk_lock, f);
        return 0;
    }
    const struct blk_ops *ops = d->ops;
    void *priv = d->priv;
    uint32_t bs = (d->block_size <= BLK_BUF_MAX) ? d->block_size : BLK_BUF_MAX;
    uint32_t crc = b->crc;
    memcpy(snap, b->data, bs);
    spin_unlock_irqrestore(&blk_lock, f);
    if (blk_crc32(snap, bs) != crc) {
        f = spin_lock_irqsave(&blk_lock);
        d->stats.crc_failures++;
        spin_unlock_irqrestore(&blk_lock, f);
        return -EIO;
    }

#ifndef HOST_TEST
    {
        extern volatile uint32_t g_fi_active_mask;
        extern bool fi_should_fail(int kind);
        if ((g_fi_active_mask & BIT(6)) && fi_should_fail(6)) return -EIO; /* FI_POWER_LOSS */
    }
#endif
    int r = ops->write_blocks(priv, lba, 1u, snap);

    f = spin_lock_irqsave(&blk_lock);
    if (dev_id >= 0 && dev_id < BLK_MAX_DEVS &&
        blk_devs[dev_id].used && blk_devs[dev_id].gen == dev_gen) {
        if (r == 0) blk_devs[dev_id].stats.writebacks++;
        else blk_devs[dev_id].stats.errors++;
    }
    if (r == 0 && b->valid && b->dev_id == dev_id &&
        b->dev_gen == dev_gen && b->lba == lba && b->ver == ver) {
        b->dirty = false;
    }
    spin_unlock_irqrestore(&blk_lock, f);
    return r;
}

static uint32_t bcache_pick_victim_locked(void)
{
    uint32_t best = 0;
    bool have_best = false;
    uint32_t best_use = 0;
    for (uint32_t i = 0; i < BLK_BUF_SLOTS; i++) {
        if (!bcache[i].valid) return i;
        if (!have_best || (int32_t)(bcache[i].last_use - best_use) < 0) {
            best = i;
            best_use = bcache[i].last_use;
            have_best = true;
        }
    }
    return best;
}

/* Returns an index in [0, BLK_BUF_SLOTS) with valid==false, or -1 if dirty flush failed.
 * Caller must NOT hold blk_lock. */
static int bcache_acquire_slot(void)
{
    for (uint32_t attempt = 0; attempt < BLK_BUF_SLOTS * 2u; attempt++) {
        uint32_t f = spin_lock_irqsave(&blk_lock);
        uint32_t idx = bcache_pick_victim_locked();
        if (!bcache[idx].valid || !bcache[idx].dirty) {
            bcache[idx].valid = false;
            spin_unlock_irqrestore(&blk_lock, f);
            return (int)idx;
        }
        uint32_t ver = bcache[idx].ver;
        spin_unlock_irqrestore(&blk_lock, f);

        int fr = bcache_flush_slot_idx(idx);
        if (fr < 0) return -1;

        f = spin_lock_irqsave(&blk_lock);
        if (!bcache[idx].valid || (!bcache[idx].dirty && bcache[idx].ver == ver)) {
            bcache[idx].valid = false;
            spin_unlock_irqrestore(&blk_lock, f);
            return (int)idx;
        }
        spin_unlock_irqrestore(&blk_lock, f);
    }
    return -1;
}

static void blk_enforce_dirty_limit(void);
static int blk_read_ahead_locked(int id, uint32_t lba, uint32_t count);

static int blk_read_one(int id, uint32_t lba, void *buf, bool allow_ra)
{
#ifndef HOST_TEST
    {
        extern volatile uint32_t g_fi_active_mask;
        extern bool fi_should_fail(int kind);
        if ((g_fi_active_mask & BIT(3)) && fi_should_fail(3)) return -EIO;
    }
#endif
    bool trigger_ra = false;
    uint32_t f = spin_lock_irqsave(&blk_lock);
    struct blk_dev *d = &blk_devs[id];
    if (!d->used || d->dying || !d->ops || !d->ops->read_blocks || d->block_size > BLK_BUF_MAX) {
        spin_unlock_irqrestore(&blk_lock, f);
        return -ENODEV;
    }
    uint32_t my_gen = d->gen;
    uint32_t bs = d->block_size;
    uint32_t nblks = d->num_blocks;
    const struct blk_ops *ops = d->ops;
    void *priv = d->priv;

    struct blk_buf *b = bcache_lookup_locked(id, my_gen, lba);
    if (b) {
        if (blk_crc32(b->data, bs) != b->crc) {
            d->stats.crc_failures++;
            if (b->dirty) { spin_unlock_irqrestore(&blk_lock, f); return -EIO; }
            b->valid = false;
        } else {
            memcpy(buf, b->data, bs);
            d->stats.cache_hits++;
            d->stats.read_blocks++;
            d->stats.bytes_read += bs;
            if (allow_ra) {
                if (lba > 0u && lba == d->last_read_lba + 1u) {
                    if (d->seq_reads < 255u) d->seq_reads++;
                } else {
                    d->seq_reads = 1u;
                }
                d->last_read_lba = lba;
                if (d->seq_reads >= 2u) trigger_ra = true;
            }
            spin_unlock_irqrestore(&blk_lock, f);
            if (trigger_ra && lba < UINT32_MAX && lba + 1u < nblks)
                (void)blk_read_ahead_locked(id, lba + 1u, 2u);
            return 0;
        }
    }
    d->stats.cache_misses++;
    spin_unlock_irqrestore(&blk_lock, f);

    int r = ops->read_blocks(priv, lba, 1u, buf);
    if (r == 0) {
        int sidx = bcache_acquire_slot();
        f = spin_lock_irqsave(&blk_lock);
        if (d->used && !d->dying && d->gen == my_gen) {
            if (sidx >= 0) {
                struct blk_buf *slot = &bcache[sidx];
                slot->dev_id = id;
                slot->dev_gen = my_gen;
                slot->lba = lba;
                slot->ver++;
                slot->valid = true;
                slot->dirty = false;
                slot->last_use = ++bcache_clock;
                memcpy(slot->data, buf, bs);
                slot->crc = blk_crc32(slot->data, bs);
            }
            d->stats.read_blocks++;
            d->stats.bytes_read += bs;
            if (allow_ra) {
                if (lba > 0u && lba == d->last_read_lba + 1u) {
                    if (d->seq_reads < 255u) d->seq_reads++;
                } else {
                    d->seq_reads = 1u;
                }
                d->last_read_lba = lba;
                if (d->seq_reads >= 2u) trigger_ra = true;
            }
        }
        spin_unlock_irqrestore(&blk_lock, f);
        if (trigger_ra && lba < UINT32_MAX && lba + 1u < nblks)
            (void)blk_read_ahead_locked(id, lba + 1u, 2u);
    } else {
        f = spin_lock_irqsave(&blk_lock);
        if (d->used && d->gen == my_gen) d->stats.errors++;
        spin_unlock_irqrestore(&blk_lock, f);
    }
    return r;
}

static int bcache_flush_range(int id, uint32_t my_gen, uint32_t lba, uint32_t count)
{
    for (uint32_t i = 0; i < BLK_BUF_SLOTS; i++) {
        const struct blk_buf *b = &bcache[i];
        if (b->valid && b->dirty && b->dev_id == id && b->dev_gen == my_gen &&
            b->lba >= lba && b->lba - lba < count) {
            int rc = bcache_flush_slot_idx(i);
            if (rc < 0) return rc;
        }
    }
    return 0;
}

static int blk_read_locked(int id, uint32_t generation, uint32_t lba, uint32_t count, void *buf)
{
    if (id < 0 || id >= BLK_MAX_DEVS || !buf || count == 0) return -EINVAL;
    uint32_t f = spin_lock_irqsave(&blk_lock);
    struct blk_dev *d = &blk_devs[id];
    if (!d->used || d->dying || (generation && d->gen != generation) || !d->ops || !d->ops->read_blocks) {
        spin_unlock_irqrestore(&blk_lock, f);
        return -ENODEV;
    }
    if (lba >= d->num_blocks || count > d->num_blocks - lba) {
        spin_unlock_irqrestore(&blk_lock, f);
        return -ERANGE;
    }
    if ((uint64_t)count * (uint64_t)d->block_size > (uint64_t)SIZE_MAX) {
        spin_unlock_irqrestore(&blk_lock, f);
        return -EOVERFLOW;
    }
    uint32_t my_gen = d->gen;
    uint32_t bs = d->block_size;
    const struct blk_ops *ops = d->ops;
    void *priv = d->priv;
    spin_unlock_irqrestore(&blk_lock, f);

    if (count == 1u && bs <= BLK_BUF_MAX)
        return blk_read_one(id, lba, buf, true);

    int flush_rc = bcache_flush_range(id, my_gen, lba, count);
    if (flush_rc < 0) return flush_rc;

    const uint32_t max_seg = 16u;
    uint32_t off_blk = 0u;
    int r = 0;
    while (off_blk < count) {
        uint32_t rem = count - off_blk;
        uint32_t seg = (rem > max_seg) ? max_seg : rem;
        r = ops->read_blocks(priv, lba + off_blk, seg,
                             (uint8_t *)buf + (size_t)off_blk * bs);
        if (r != 0) break;
        off_blk += seg;
    }
    f = spin_lock_irqsave(&blk_lock);
    if (d->used && d->gen == my_gen) {
        if (r == 0) {
            d->stats.read_blocks += count;
            d->stats.bytes_read += (uint64_t)count * bs;
            if (count > 1u) d->stats.merges += count - 1u;
        } else {
            d->stats.errors++;
        }
    }
    spin_unlock_irqrestore(&blk_lock, f);
    return r;
}

static int blk_write_locked(int id, uint32_t generation, uint32_t lba, uint32_t count, const void *buf)
{
    if (id < 0 || id >= BLK_MAX_DEVS || !buf || count == 0) return -EINVAL;
    uint32_t f = spin_lock_irqsave(&blk_lock);
    struct blk_dev *d = &blk_devs[id];
    if (!d->used || d->dying || (generation && d->gen != generation) || !d->ops || !d->ops->write_blocks) {
        spin_unlock_irqrestore(&blk_lock, f);
        return -ENODEV;
    }
    if (d->read_only) {
        spin_unlock_irqrestore(&blk_lock, f);
        return -EROFS;
    }
    if (lba >= d->num_blocks || count > d->num_blocks - lba) {
        spin_unlock_irqrestore(&blk_lock, f);
        return -ERANGE;
    }
    if ((uint64_t)count * (uint64_t)d->block_size > (uint64_t)SIZE_MAX) {
        spin_unlock_irqrestore(&blk_lock, f);
        return -EOVERFLOW;
    }
    uint32_t my_gen = d->gen;
    uint32_t bs = d->block_size;
    const struct blk_ops *ops = d->ops;
    void *priv = d->priv;

    if (count == 1u && bs <= BLK_BUF_MAX) {
        struct blk_buf *b = bcache_lookup_locked(id, my_gen, lba);
        if (b) {
            b->dirty = true;
            b->ver++;
            b->last_use = ++bcache_clock;
            memcpy(b->data, buf, bs);
            b->crc = blk_crc32(b->data, bs);
            d->stats.write_blocks++;
            d->stats.bytes_written += bs;
            spin_unlock_irqrestore(&blk_lock, f);
            blk_enforce_dirty_limit();
            return 0;
        }
        spin_unlock_irqrestore(&blk_lock, f);

        blk_enforce_dirty_limit();
        int sidx = bcache_acquire_slot();
        if (sidx >= 0) {
            f = spin_lock_irqsave(&blk_lock);
            if (!d->used || d->dying || d->gen != my_gen) {
                spin_unlock_irqrestore(&blk_lock, f);
                return -ENODEV;
            }
            struct blk_buf *slot = &bcache[sidx];
            slot->dev_id = id;
            slot->dev_gen = my_gen;
            slot->lba = lba;
            slot->ver++;
            slot->valid = true;
            slot->dirty = true;
            slot->last_use = ++bcache_clock;
            memcpy(slot->data, buf, bs);
            slot->crc = blk_crc32(slot->data, bs);
            d->stats.write_blocks++;
            d->stats.bytes_written += bs;
            spin_unlock_irqrestore(&blk_lock, f);
            blk_enforce_dirty_limit();
            return 0;
        }
        /* Eviction flush failed: fall through to direct write-through so dirty data is never dropped. */
    } else {
        spin_unlock_irqrestore(&blk_lock, f);
    }

    int r = bcache_flush_range(id, my_gen, lba, count);
    if (r < 0) return r;
    r = ops->write_blocks(priv, lba, count, buf);
    f = spin_lock_irqsave(&blk_lock);
    if (d->used && d->gen == my_gen) {
        if (r == 0) {
            d->stats.write_blocks += count;
            d->stats.bytes_written += (uint64_t)count * bs;
            if (count > 1u) d->stats.merges += count - 1u;
        } else {
            d->stats.errors++;
        }
        /* A failed multi-block write may have already changed some sectors. */
        for (uint32_t i = 0; i < BLK_BUF_SLOTS; i++) {
            if (bcache[i].valid && bcache[i].dev_id == id && bcache[i].dev_gen == my_gen &&
                bcache[i].lba >= lba && bcache[i].lba - lba < count) {
                bcache[i].valid = false;
                bcache[i].dirty = false;
            }
        }
    }
    spin_unlock_irqrestore(&blk_lock, f);
    return r;
}

static int blk_sync_locked(int id)
{
    if (id < 0 || id >= BLK_MAX_DEVS) return -EINVAL;
    uint32_t f = spin_lock_irqsave(&blk_lock);
    struct blk_dev *d = &blk_devs[id];
    if (!d->used || d->dying) {
        spin_unlock_irqrestore(&blk_lock, f);
        return -ENODEV;
    }
    uint32_t my_gen = d->gen;
    const struct blk_ops *ops = d->ops;
    void *priv = d->priv;
    spin_unlock_irqrestore(&blk_lock, f);

    int rc = 0;
    for (uint32_t i = 0; i < BLK_BUF_SLOTS; i++) {
        f = spin_lock_irqsave(&blk_lock);
        bool match = bcache[i].valid && bcache[i].dev_id == id &&
                     bcache[i].dev_gen == my_gen && bcache[i].dirty;
        spin_unlock_irqrestore(&blk_lock, f);
        if (match) {
            int r = bcache_flush_slot_idx(i);
            if (r < 0 && rc == 0) rc = r;
        }
    }
    if (ops && ops->sync) {
        int r = ops->sync(priv);
        if (r < 0 && rc == 0) rc = r;
    }
    return rc;
}

int blk_read_generation(int id, uint32_t generation, uint32_t lba, uint32_t count, void *buf)
{
    lock_io();
    int rc = blk_read_locked(id, generation, lba, count, buf);
    unlock_io();
    return rc;
}

int blk_read(int id, uint32_t lba, uint32_t count, void *buf)
{
    return blk_read_generation(id, 0, lba, count, buf);
}

int blk_write_generation(int id, uint32_t generation, uint32_t lba, uint32_t count, const void *buf)
{
    lock_io();
    int rc = blk_write_locked(id, generation, lba, count, buf);
    unlock_io();
    return rc;
}

int blk_write(int id, uint32_t lba, uint32_t count, const void *buf)
{
    return blk_write_generation(id, 0, lba, count, buf);
}

int blk_sync(int id)
{
    lock_io();
    int rc = blk_sync_locked(id);
    unlock_io();
    return rc;
}

void blk_get_stats(int id, struct blk_stats *out)
{
    if (!out || id < 0 || id >= BLK_MAX_DEVS) return;
    uint32_t f = spin_lock_irqsave(&blk_lock);
    *out = blk_devs[id].stats;
    spin_unlock_irqrestore(&blk_lock, f);
}

struct blk_req {
    bool     used;
    bool     write;
    uint8_t  pinned;
    int      dev_id;
    uint32_t generation;
    uint32_t lba;
    uint32_t count;
    void    *buf;
    uint8_t  prio;
    uint32_t seq;
    ktime_t  deadline_us;
    blk_done_cb_t cb;
    void    *cb_arg;
};

static struct blk_req blk_q[BLK_REQ_MAX];
static uint32_t blk_q_seq = 0;
#ifndef HOST_TEST
#include <dyad/irq.h>
#include <dyad/proc.h>
#include <dyad/rgroup.h>
static struct work_item blk_work;
#endif

static int blk_check_rgroup_io(uint32_t bytes)
{
#ifndef HOST_TEST
    struct proc *p = proc_current();
    int rg = p ? p->rgroup_id : 0;
    if (!rgroup_check_io(rg, bytes)) return -EAGAIN;
#else
    (void)bytes;
#endif
    return 0;
}

#define BLK_MERGE_MAX_BLOCKS 16u
#define BLK_DIRTY_LIMIT      3u

static void blk_enforce_dirty_limit(void)
{
    uint32_t dirty = 0;
    uint32_t best_use = 0;
    int pick = -1;
    uint32_t f = spin_lock_irqsave(&blk_lock);
    for (uint32_t i = 0; i < BLK_BUF_SLOTS; i++) {
        if (bcache[i].valid && bcache[i].dirty) {
            dirty++;
            if (pick < 0 || (int32_t)(bcache[i].last_use - best_use) < 0) {
                best_use = bcache[i].last_use;
                pick = (int)i;
            }
        }
    }
    spin_unlock_irqrestore(&blk_lock, f);
    if (dirty >= BLK_DIRTY_LIMIT && pick >= 0)
        (void)bcache_flush_slot_idx((uint32_t)pick);
}

#ifndef HOST_TEST
static int blk_run_queue_budget(int max_reqs, uint32_t budget_us);
static void blk_worker(void *arg)
{
    (void)arg;
    (void)blk_run_queue_budget(2, 2000u);
    if (blk_queue_depth() > 0u)
        (void)work_submit_prio(&blk_work, blk_worker, NULL, 16u);
}
#endif

int blk_submit_async(int id, bool write, uint32_t lba, uint32_t count,
                     void *buf, uint8_t prio, blk_done_cb_t cb, void *arg)
{
    if (id < 0 || id >= BLK_MAX_DEVS || !buf || count == 0) return -EINVAL;
    uint32_t f = spin_lock_irqsave(&blk_lock);
    struct blk_dev *d = &blk_devs[id];
    if (!d->used || d->dying) { spin_unlock_irqrestore(&blk_lock, f); return -ENODEV; }
    if (write && d->read_only) { spin_unlock_irqrestore(&blk_lock, f); return -EROFS; }
    if (lba >= d->num_blocks || count > d->num_blocks - lba) { spin_unlock_irqrestore(&blk_lock, f); return -ERANGE; }
    uint32_t bs = d->block_size;
    uint32_t generation = d->gen;
    spin_unlock_irqrestore(&blk_lock, f);

    uint64_t bytes64 = (uint64_t)count * (uint64_t)bs;
    if (bytes64 == 0u || bytes64 > UINT32_MAX) return -EOVERFLOW;
    uint32_t bytes = (uint32_t)bytes64;
    if (blk_check_rgroup_io(bytes) < 0) return -EAGAIN;

    /* Pin BEFORE publishing into blk_q[] (eliminates SMP publish-then-pin race). */
#ifndef HOST_TEST
    int pr = mm_pin_dma(buf, bytes);
    if (pr < 0) return pr;
#else
    (void)bytes;
#endif

    f = spin_lock_irqsave(&blk_lock);
    if (!d->used || d->dying || d->gen != generation) {
        spin_unlock_irqrestore(&blk_lock, f);
#ifndef HOST_TEST
        (void)mm_unpin_dma(buf);
#endif
        return -ENODEV;
    }
    /* Adjacent same-direction merge ONLY when backing buffers are strictly contiguous and pin extends */
    if (!cb) {
        for (int i = 0; i < BLK_REQ_MAX; i++) {
            struct blk_req *q = &blk_q[i];
            if (q->used && !q->cb && q->dev_id == id && q->generation == generation && q->write == write &&
                q->lba <= UINT32_MAX - q->count &&
                q->lba + q->count == lba &&
                q->count <= BLK_MERGE_MAX_BLOCKS && count <= BLK_MERGE_MAX_BLOCKS - q->count &&
                ((const uint8_t *)q->buf + (size_t)q->count * bs) == (const uint8_t *)buf) {
#ifndef HOST_TEST
                uint64_t new_len64 = (uint64_t)(q->count + count) * (uint64_t)bs;
                if (new_len64 > SIZE_MAX || mm_pin_extend(q->buf, (size_t)new_len64) < 0) continue;
#endif
                q->count += count;
                d->stats.merges++;
                spin_unlock_irqrestore(&blk_lock, f);
#ifndef HOST_TEST
                /* Release the extra pin we took for buf since merged range is now covered by q->buf */
                (void)mm_unpin_dma(buf);
#endif
                return i;
            }
        }
    }
    int slot = -1;
    for (int i = 0; i < BLK_REQ_MAX; i++) {
        if (!blk_q[i].used) { slot = i; break; }
    }
    if (slot < 0) {
        spin_unlock_irqrestore(&blk_lock, f);
#ifndef HOST_TEST
        (void)mm_unpin_dma(buf);
#endif
        return -EBUSY;
    }
    struct blk_req *r = &blk_q[slot];
    r->used = true;
    r->write = write;
#ifndef HOST_TEST
    r->pinned = 1;
#else
    r->pinned = 0;
#endif
    r->dev_id = id;
    r->generation = generation;
    r->lba = lba;
    r->count = count;
    r->buf = buf;
    r->prio = prio;
    r->seq = ++blk_q_seq;
    r->deadline_us = ktime_get_us() + (write ? 500000 : 100000);
    r->cb = cb;
    r->cb_arg = arg;
    spin_unlock_irqrestore(&blk_lock, f);
#ifndef HOST_TEST
    int wr = work_submit_prio(&blk_work, blk_worker, NULL, prio);
    if (wr < 0 && wr != -EALREADY) {
        /* Workqueue saturated: leave request in queue and mark dirty; try single step */
        (void)blk_run_queue_budget(1, 2000u);
    }
#endif
    return slot;
}

uint32_t blk_queue_depth(void)
{
    uint32_t c = 0;
    uint32_t f = spin_lock_irqsave(&blk_lock);
    for (int i = 0; i < BLK_REQ_MAX; i++) if (blk_q[i].used) c++;
    spin_unlock_irqrestore(&blk_lock, f);
    return c;
}

static int blk_run_queue_budget(int max_reqs, uint32_t budget_us)
{
    int done = 0;
    ktime_t t0 = ktime_get_us();
    while (max_reqs <= 0 || done < max_reqs) {
        if (done > 0 && budget_us > 0 && (ktime_get_us() - t0) >= (ktime_t)budget_us) break;
        int pick = -1;
        uint32_t f = spin_lock_irqsave(&blk_lock);
        for (int i = 0; i < BLK_REQ_MAX; i++) {
            struct blk_req *r = &blk_q[i];
            if (!r->used) continue;
            if (pick < 0) { pick = i; continue; }
            struct blk_req *b = &blk_q[pick];
            if (g_io_sched == IO_SCHED_FIFO) {
                if ((int32_t)(r->seq - b->seq) < 0) pick = i;
            } else if (g_io_sched == IO_SCHED_PRIO) {
                if (r->prio > b->prio || (r->prio == b->prio && (int32_t)(r->seq - b->seq) < 0)) pick = i;
            } else { /* IO_SCHED_DEADLINE */
                if (r->deadline_us < b->deadline_us ||
                    (r->deadline_us == b->deadline_us && (int32_t)(r->seq - b->seq) < 0)) pick = i;
            }
        }
        if (pick < 0) { spin_unlock_irqrestore(&blk_lock, f); break; }
        struct blk_req req = blk_q[pick];
        blk_q[pick].used = false;
        blk_q[pick].pinned = 0;
        spin_unlock_irqrestore(&blk_lock, f);

        lock_io();
        int rc = req.write
            ? blk_write_locked(req.dev_id, req.generation, req.lba, req.count, req.buf)
            : blk_read_locked(req.dev_id, req.generation, req.lba, req.count, req.buf);
        unlock_io();
#ifndef HOST_TEST
        if (req.pinned) (void)mm_unpin_dma(req.buf);
#endif
        if (req.cb) req.cb(rc, req.cb_arg);
        done++;
    }
    return done;
}

int blk_run_queue(void)
{
    return blk_run_queue_budget(0, 0u);
}

static int blk_read_ahead_locked(int id, uint32_t lba, uint32_t count)
{
    if (id < 0 || id >= BLK_MAX_DEVS || count == 0) return -EINVAL;
    uint32_t f = spin_lock_irqsave(&blk_lock);
    struct blk_dev *d = &blk_devs[id];
    if (!d->used || d->dying || !d->ops || !d->ops->read_blocks || d->block_size > BLK_BUF_MAX) {
        spin_unlock_irqrestore(&blk_lock, f);
        return -ENODEV;
    }
    if (lba >= d->num_blocks) {
        spin_unlock_irqrestore(&blk_lock, f);
        return 0;
    }
    uint32_t my_gen = d->gen;
    uint32_t avail = d->num_blocks - lba;
    if (count > BLK_BUF_SLOTS) count = BLK_BUF_SLOTS;
    if (count > avail) count = avail;
    spin_unlock_irqrestore(&blk_lock, f);

    int prefetched = 0;
    uint8_t tmp[BLK_BUF_MAX];
    for (uint32_t i = 0; i < count; i++) {
        uint32_t cur = lba + i;
        f = spin_lock_irqsave(&blk_lock);
        bool hit = (bcache_lookup_locked(id, my_gen, cur) != NULL);
        spin_unlock_irqrestore(&blk_lock, f);
        if (hit) continue;
        if (blk_read_one(id, cur, tmp, false) == 0) prefetched++;
    }
    return prefetched;
}

int blk_read_ahead(int id, uint32_t lba, uint32_t count)
{
    lock_io();
    int rc = blk_read_ahead_locked(id, lba, count);
    unlock_io();
    return rc;
}

int blk_probe_mbr(int id, struct blk_part *parts, int max_parts)
{
    if (!parts || max_parts <= 0) return -EINVAL;
    uint32_t block_size, generation;
    int rc = blk_media_info(id, &block_size, NULL, &generation);
    if (rc < 0) return rc;
    if (block_size != 512u) return -EOPNOTSUPP;
    uint8_t sec[512];
    int r = blk_read_generation(id, generation, 0u, 1u, sec);
    if (r < 0) return r;
    if (sec[510] != 0x55u || sec[511] != 0xaau) return -ENODATA;
    int found = 0;
    for (int i = 0; i < 4 && found < max_parts; i++) {
        const uint8_t *e = sec + 446 + i * 16;
        uint8_t ptype = e[4];
        if (!ptype) continue;
        uint32_t start = (uint32_t)e[8] | ((uint32_t)e[9] << 8) |
                         ((uint32_t)e[10] << 16) | ((uint32_t)e[11] << 24);
        uint32_t nsec  = (uint32_t)e[12] | ((uint32_t)e[13] << 8) |
                         ((uint32_t)e[14] << 16) | ((uint32_t)e[15] << 24);
        if (!nsec) continue;
        parts[found].bootable = (e[0] == 0x80u);
        parts[found].type = ptype;
        parts[found].start_lba = start;
        parts[found].num_sectors = nsec;
        found++;
    }
    return found;
}

int blk_format(char *buf, size_t n)
{
    if (!buf || !n) return 0;
    static const char *const pols[] = { "fifo", "deadline", "prio" };
    int pos = snprintf(buf, n, "io_sched=%s qdepth=%u\n",
                       pols[(unsigned)g_io_sched % 3u], (unsigned)blk_queue_depth());
    if (pos < 0) return 0;
    if ((size_t)pos >= n) return (int)(n - 1u);
    uint32_t f = spin_lock_irqsave(&blk_lock);
    for (int i = 0; i < BLK_MAX_DEVS && (size_t)pos < n - 1u; i++) {
        if (!blk_devs[i].used) continue;
        struct blk_dev *d = &blk_devs[i];
        size_t rem = n - (size_t)pos;
        int w = snprintf(buf + pos, rem,
                         "%s bs=%u blocks=%u ro=%u rd=%llu wr=%llu hit=%u miss=%u wb=%u merge=%u crc_err=%u err=%u\n",
                         d->name, (unsigned)d->block_size, (unsigned)d->num_blocks, d->read_only ? 1u : 0u,
                         (unsigned long long)d->stats.read_blocks, (unsigned long long)d->stats.write_blocks,
                         (unsigned)d->stats.cache_hits, (unsigned)d->stats.cache_misses,
                         (unsigned)d->stats.writebacks, (unsigned)d->stats.merges,
                         (unsigned)d->stats.crc_failures, (unsigned)d->stats.errors);
        if (w > 0) pos += ((size_t)w >= rem) ? (int)(rem - 1u) : w;
    }
    spin_unlock_irqrestore(&blk_lock, f);
    return pos;
}
