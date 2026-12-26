/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <dyad/kernel.h>
#include <dyad/mm.h>
#include <dyad/sync.h>

static const size_t slab_sizes[] = { 32, 64, 128, 256 };
static const uint8_t slab_counts[] = { 32, 32, 32, 8 };
#define NUM_CACHES 4

struct slab_cache {
    uint8_t *pool;
    uint64_t bitmap;
    size_t obj_size;
    uint32_t spills;
    uint8_t count;
    spinlock_t lock;
};

static struct slab_cache caches[NUM_CACHES];

static uint8_t slab_pool_32[32 * 32] __aligned(16);
static uint8_t slab_pool_64[32 * 64] __aligned(16);
static uint8_t slab_pool_128[32 * 128] __aligned(16);
static uint8_t slab_pool_256[8 * 256] __aligned(16);
static uint8_t *const slab_pools[NUM_CACHES] = {
    slab_pool_32, slab_pool_64, slab_pool_128, slab_pool_256
};

void slab_init(void)
{
    for (int i = 0; i < NUM_CACHES; i++) {
        caches[i].obj_size = slab_sizes[i];
        caches[i].count = slab_counts[i];
        caches[i].spills = 0;
        caches[i].bitmap = caches[i].count == 64 ? 0ull : (~0ull << caches[i].count);
        caches[i].pool = slab_pools[i];
        spin_init(&caches[i].lock);
    }
}

void *slab_alloc(size_t size, uint32_t flags)
{
    if (!size || (flags & (MEM_DMA | MEM_PSRAM))) return NULL;
    for (int i = 0; i < NUM_CACHES; i++) {
        if (size > caches[i].obj_size) continue;
        uint32_t f = spin_lock_irqsave(&caches[i].lock);
        if (!caches[i].pool) {
            spin_unlock_irqrestore(&caches[i].lock, f);
            return NULL;
        }
        uint64_t avail = ~caches[i].bitmap;
        if (avail) {
            int b = __builtin_ctzll(avail);
            caches[i].bitmap |= (1ull << b);
            void *p = caches[i].pool + (size_t)b * caches[i].obj_size;
            spin_unlock_irqrestore(&caches[i].lock, f);
            if (flags & MEM_ZERO) memset(p, 0, caches[i].obj_size);
            return p;
        }
        caches[i].spills++;
        spin_unlock_irqrestore(&caches[i].lock, f);
    }
    return NULL;
}

int slab_free(void *ptr)
{
    uintptr_t a = (uintptr_t)ptr;
    for (int i = 0; i < NUM_CACHES; i++) {
        if (!caches[i].pool) continue;
        uintptr_t base = (uintptr_t)caches[i].pool;
        size_t span = (size_t)caches[i].count * caches[i].obj_size;
        if (a >= base && a < base + span) {
            if ((a - base) % caches[i].obj_size) return -EINVAL;
            int idx = (int)((a - base) / caches[i].obj_size);
            uint32_t f = spin_lock_irqsave(&caches[i].lock);
            if (!(caches[i].bitmap & (1ull << idx))) { spin_unlock_irqrestore(&caches[i].lock, f); return -EALREADY; }
            caches[i].bitmap &= ~(1ull << idx);
            spin_unlock_irqrestore(&caches[i].lock, f);
            return 0;
        }
    }
    return -ENOENT;
}

size_t slab_alloc_size(const void *ptr)
{
    uintptr_t a = (uintptr_t)ptr;
    for (int i = 0; i < NUM_CACHES; i++) {
        struct slab_cache *c = &caches[i];
        uintptr_t base = (uintptr_t)c->pool;
        if (!base || a < base || a - base >= (size_t)c->count * c->obj_size || (a - base) % c->obj_size) continue;
        uint32_t f = spin_lock_irqsave(&c->lock);
        size_t size = (c->bitmap & (1ull << ((a - base) / c->obj_size))) ? c->obj_size : 0;
        spin_unlock_irqrestore(&c->lock, f);
        return size;
    }
    return 0;
}

size_t slab_stats(struct dyad_slab_class_stat *out, size_t max_classes)
{
    size_t n = out ? MIN(max_classes, (size_t)NUM_CACHES) : (size_t)NUM_CACHES;
    if (out) {
        for (size_t i = 0; i < n; i++) {
            uint32_t f = spin_lock_irqsave(&caches[i].lock);
            uint64_t mask = caches[i].count == 64 ? ~0ull : ((1ull << caches[i].count) - 1ull);
            out[i].obj_size = (uint32_t)caches[i].obj_size;
            out[i].used = (uint16_t)__builtin_popcountll(caches[i].bitmap & mask);
            out[i].total = caches[i].count;
            out[i].spills = caches[i].spills;
            spin_unlock_irqrestore(&caches[i].lock, f);
        }
    }
    return NUM_CACHES;
}
