/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <dyad/kernel.h>
#include <dyad/dev.h>
#include <dyad/mm.h>
#include <uapi/dyad/ioctl.h>

extern void Cache_Clean_Items(uint32_t addr, uint32_t items);
extern void Cache_WriteBack_Items(uint32_t addr, uint32_t items);
extern void Cache_Invalidate_DCache_Items(uint32_t addr, uint32_t items);
extern void Cache_Invalidate_ICache_Items(uint32_t addr, uint32_t items);
extern void Cache_WriteBack_All(void);
extern void Cache_Invalidate_ICache_All(void);
extern void Cache_Invalidate_DCache_All(void);
extern uint32_t Cache_Get_DCache_Line_Size(void);
extern uint32_t Cache_Get_ICache_Line_Size(void);
extern uint32_t Cache_Start_DCache_Preload(uint32_t addr, uint32_t size, uint32_t order);
extern int Cache_DCache_Preload_Done(void);
extern uint32_t Cache_End_DCache_Preload(uint32_t autoload);
extern void Cache_Lock_DCache_Items(uint32_t addr, uint32_t items);
extern void Cache_Unlock_DCache_Items(uint32_t addr, uint32_t items);

#include <dyad/sync.h>

static uint32_t locked_bytes = 0;
static uint32_t dcache_ls = 0;
static uint32_t icache_ls = 0;
static spinlock_t cache_lock = SPINLOCK_INIT;

static uint32_t get_dcache_ls(void)
{
    if (!dcache_ls) {
        uint32_t ls = Cache_Get_DCache_Line_Size();
        dcache_ls = ls ? ls : 32u;
    }
    return dcache_ls;
}

static uint32_t get_icache_ls(void)
{
    if (!icache_ls) {
        uint32_t ls = Cache_Get_ICache_Line_Size();
        icache_ls = ls ? ls : 32u;
    }
    return icache_ls;
}

static bool cache_range_items(uint32_t a, size_t len, uint32_t ls, uint32_t *start_out, uint32_t *items_out)
{
    if (!len || !ls || len > UINT32_MAX - a) return false;
    uint32_t start = ALIGN_DOWN(a, ls);
    uint32_t sum = a + (uint32_t)len;
    if (sum > UINT32_MAX - (ls - 1u)) return false;
    uint32_t end = ALIGN_UP(sum, ls);
    if (end <= start) return false;
    *start_out = start;
    *items_out = (end - start) / ls;
    return true;
}

IRAM_ATTR void cache_sync_range(void *addr, size_t len, int flags)
{
    uint32_t a = (uint32_t)(uintptr_t)addr;
    if (!len || len > UINT32_MAX - a) return;
    uint32_t irq = spin_lock_irqsave(&cache_lock);
    memw();
    if (flags & (DYAD_CACHE_WB_D | DYAD_CACHE_INV_D)) {
        uint32_t start, items;
        if (cache_range_items(a, len, get_dcache_ls(), &start, &items)) {
            if ((flags & (DYAD_CACHE_WB_D | DYAD_CACHE_INV_D)) == (DYAD_CACHE_WB_D | DYAD_CACHE_INV_D)) {
                Cache_WriteBack_Items(start, items);
                memw();
                Cache_Invalidate_DCache_Items(start, items);
            } else if (flags & DYAD_CACHE_WB_D) Cache_WriteBack_Items(start, items);
            else Cache_Invalidate_DCache_Items(start, items);
        }
    }
    if (flags & DYAD_CACHE_INV_I) {
        uint32_t start, items;
        if (cache_range_items(a, len, get_icache_ls(), &start, &items)) {
            Cache_Invalidate_ICache_Items(start, items);
            __asm__ volatile("isync" ::: "memory");
        }
    }
    memw();
    spin_unlock_irqrestore(&cache_lock, irq);
}

IRAM_ATTR void cache_sync_all(void)
{
    uint32_t irq = spin_lock_irqsave(&cache_lock);
    memw();
    Cache_WriteBack_All();
    Cache_Invalidate_ICache_All();
    __asm__ volatile("isync" ::: "memory");
    spin_unlock_irqrestore(&cache_lock, irq);
}

IRAM_ATTR int cache_preload_dcache(const void *addr, size_t len)
{
    uint32_t a = (uint32_t)(uintptr_t)addr;
    if (a < 0x3c000000u || a >= 0x3e000000u || !len || len > 0x3e000000u - a) return -EINVAL;
    uint32_t irq = spin_lock_irqsave(&cache_lock);
    memw();
    uint32_t autoload = Cache_Start_DCache_Preload(a, (uint32_t)len, 0);
    unsigned timeout = 100000;
    while (!Cache_DCache_Preload_Done() && --timeout) { }
    Cache_End_DCache_Preload(autoload);
    memw();
    spin_unlock_irqrestore(&cache_lock, irq);
    return timeout ? 0 : -ETIMEDOUT;
}

#define DCACHE_LOCK_MAX_BYTES 8192u

IRAM_ATTR int cache_lock_dcache(const void *addr, size_t len)
{
    uint32_t a = (uint32_t)(uintptr_t)addr;
    uint32_t ls = get_dcache_ls(), start, items;
    if (!cache_range_items(a, len, ls, &start, &items)) return -EINVAL;
    uint32_t b = items * ls;
    uint32_t irq = spin_lock_irqsave(&cache_lock);
    if (b > DCACHE_LOCK_MAX_BYTES || locked_bytes > DCACHE_LOCK_MAX_BYTES - b) {
        spin_unlock_irqrestore(&cache_lock, irq);
        return -ENOSPC;
    }
    memw();
    Cache_Lock_DCache_Items(start, items);
    memw();
    locked_bytes += b;
    spin_unlock_irqrestore(&cache_lock, irq);
    return 0;
}

IRAM_ATTR int cache_unlock_dcache(const void *addr, size_t len)
{
    uint32_t a = (uint32_t)(uintptr_t)addr;
    uint32_t ls = get_dcache_ls(), start, items;
    if (!cache_range_items(a, len, ls, &start, &items)) return -EINVAL;
    uint32_t irq = spin_lock_irqsave(&cache_lock);
    memw();
    Cache_Unlock_DCache_Items(start, items);
    memw();
    uint32_t b = items * ls;
    locked_bytes = (locked_bytes > b) ? (locked_bytes - b) : 0;
    spin_unlock_irqrestore(&cache_lock, irq);
    return 0;
}

static uint32_t cache_sync_ops = 0;
static volatile bool cache_flash_paused = false;

extern int smp_park_ap(void);
extern void smp_unpark_ap(void);
static bool cache_ap_parked = false;

void cache_flash_suspend(void)
{
    if (cpu_id() == 0 && smp_park_ap() == 0)
        cache_ap_parked = true;
    uint32_t irq = spin_lock_irqsave(&cache_lock);
    memw();
    Cache_WriteBack_All();
    cache_flash_paused = true;
    spin_unlock_irqrestore(&cache_lock, irq);
}

void cache_flash_resume(void)
{
    uint32_t irq = spin_lock_irqsave(&cache_lock);
    Cache_WriteBack_All(); /* preserve any dirty lines created while paused */
    Cache_Invalidate_ICache_All();
    Cache_Invalidate_DCache_All();
    __asm__ volatile("isync" ::: "memory");
    cache_flash_paused = false;
    spin_unlock_irqrestore(&cache_lock, irq);
    if (cache_ap_parked) {
        cache_ap_parked = false;
        smp_unpark_ap();
    }
}

static int cache_ioctl(void *priv, struct vfs_file *f, uint32_t cmd, void *arg)
{
    (void)priv; (void)f;
    if (cmd == DYAD_CACHE_INFO && arg) {
        struct dyad_cache_info *ci = arg;
        uint32_t irq = spin_lock_irqsave(&cache_lock);
        ci->icache_line = get_icache_ls();
        ci->dcache_line = get_dcache_ls();
        ci->locked_bytes = locked_bytes;
        spin_unlock_irqrestore(&cache_lock, irq);
        cache_sync_ops++;
        return 0;
    }
    return -ENOTTY;
}

static const struct dev_ops cache_ops = { .ioctl = cache_ioctl };
static int cache_dev_init(void)
{
    return dev_register("cache", &cache_ops, NULL, DEV_F_LOCAL_ONLY);
}
driver_initcall(cache_dev_init);
