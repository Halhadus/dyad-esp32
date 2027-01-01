/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <dyad/kernel.h>
#include <dyad/mm.h>
#include <dyad/sync.h>

#define REGION_MAX 32
STATIC_ASSERT(REGION_MAX == 32, "handle index width");

struct region_slot {
    void    *base;
    size_t   size;
    uint32_t placement;
    uint32_t internal_bytes;
    uint32_t psram_bytes;
    uint32_t generation;
    int      owner;
    bool     active;
};

static struct region_slot slots[REGION_MAX];
static spinlock_t region_lock = SPINLOCK_INIT;

int region_create(int owner, size_t size, uint32_t flags)
{
    if (size == 0 || size > 16u * 1024u * 1024u) return -EINVAL;
    uint32_t gfp = MEM_ZERO;
    bool want_internal = (flags & (DYAD_REGION_INTERNAL | DYAD_REGION_DMA)) != 0;
    if (flags & DYAD_REGION_DMA) gfp |= MEM_DMA | MEM_INTERNAL;
    else if (flags & DYAD_REGION_INTERNAL) gfp |= MEM_INTERNAL;
    else gfp |= MEM_PSRAM;

    void *mem = (flags & DYAD_REGION_DMA)
        ? kmemalign(32u, size, gfp)
        : kmalloc(size, gfp);
    bool is_internal = want_internal;
    if (!mem && !want_internal) {
        mem = kmalloc(size, MEM_INTERNAL | MEM_ZERO);
        is_internal = (mem != NULL);
    }
    if (!mem) return -ENOMEM;

    uint32_t f = spin_lock_irqsave(&region_lock);
    int idx = -1;
    for (int i = 0; i < REGION_MAX; i++) {
        if (!slots[i].active) { idx = i; break; }
    }
    if (idx < 0) {
        spin_unlock_irqrestore(&region_lock, f);
        kfree(mem);
        return -ENOSPC;
    }
    struct region_slot *s = &slots[idx];
    s->generation = (s->generation + 1u) & 0x03ffffffu;
    if (s->generation == 0) s->generation = 1u;
    s->base = mem;
    s->size = size;
    s->placement = DYAD_REGION_LOCAL;
    s->internal_bytes = is_internal ? (uint32_t)size : 0u;
    s->psram_bytes = is_internal ? 0u : (uint32_t)size;
    s->owner = owner;
    s->active = true;
    int handle = (int)((s->generation << 5) | (uint32_t)idx);
    spin_unlock_irqrestore(&region_lock, f);
    return handle;
}

static struct region_slot *lookup(int owner, uint32_t handle)
{
    uint32_t idx = handle & 31u;
    struct region_slot *s = &slots[idx];
    if (!s->active || s->owner != owner || s->generation != (handle >> 5)) return NULL;
    return s;
}

int region_read(int owner, uint32_t handle, size_t offset, void *dst, size_t size)
{
    if (!dst) return -EINVAL;
    uint32_t f = spin_lock_irqsave(&region_lock);
    struct region_slot *s = lookup(owner, handle);
    if (!s || offset > s->size || size > s->size - offset) {
        spin_unlock_irqrestore(&region_lock, f);
        return s ? -EINVAL : -EBADF;
    }
    memcpy(dst, (uint8_t *)s->base + offset, size);
    spin_unlock_irqrestore(&region_lock, f);
    return (int)size;
}

int region_write(int owner, uint32_t handle, size_t offset, const void *src, size_t size)
{
    if (!src) return -EINVAL;
    uint32_t f = spin_lock_irqsave(&region_lock);
    struct region_slot *s = lookup(owner, handle);
    if (!s || offset > s->size || size > s->size - offset) {
        spin_unlock_irqrestore(&region_lock, f);
        return s ? -EINVAL : -EBADF;
    }
    memcpy((uint8_t *)s->base + offset, src, size);
    spin_unlock_irqrestore(&region_lock, f);
    return (int)size;
}

int region_destroy_sized(int owner, uint32_t handle, size_t *size_out)
{
    uint32_t f = spin_lock_irqsave(&region_lock);
    struct region_slot *s = lookup(owner, handle);
    if (!s) { spin_unlock_irqrestore(&region_lock, f); return -EINVAL; }
    void *mem = s->base;
    if (size_out) *size_out = s->size;
    s->base = NULL;
    s->size = 0;
    s->active = false;
    spin_unlock_irqrestore(&region_lock, f);
    kfree(mem);
    return 0;
}

int region_destroy(int owner, uint32_t handle) { return region_destroy_sized(owner, handle, NULL); }

void region_destroy_owner(int owner)
{
    void *to_free[REGION_MAX];
    int n = 0;
    uint32_t f = spin_lock_irqsave(&region_lock);
    for (int i = 0; i < REGION_MAX; i++) {
        if (slots[i].active && slots[i].owner == owner) {
            to_free[n++] = slots[i].base;
            slots[i].base = NULL;
            slots[i].size = 0;
            slots[i].active = false;
        }
    }
    spin_unlock_irqrestore(&region_lock, f);
    for (int i = 0; i < n; i++) kfree(to_free[i]);
}

bool region_owner_has_allocations(int owner)
{
    uint32_t f = spin_lock_irqsave(&region_lock);
    bool any = false;
    for (int i = 0; i < REGION_MAX; i++) {
        if (slots[i].active && slots[i].owner == owner) { any = true; break; }
    }
    spin_unlock_irqrestore(&region_lock, f);
    return any;
}

int region_info(int owner, uint32_t handle, struct dyad_region_info *out)
{
    if (!out) return -EINVAL;
    uint32_t f = spin_lock_irqsave(&region_lock);
    struct region_slot *s = lookup(owner, handle);
    if (!s) { spin_unlock_irqrestore(&region_lock, f); return -EINVAL; }
    out->size = (uint32_t)s->size;
    out->placement = s->placement;
    out->internal_bytes = s->internal_bytes;
    out->psram_bytes = s->psram_bytes;
    spin_unlock_irqrestore(&region_lock, f);
    return 0;
}
