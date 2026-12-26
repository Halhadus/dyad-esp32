/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <dyad/kernel.h>
#include <dyad/mm.h>
#include <dyad/sync.h>

#define PIN_MAX     24
#define LEAK_MAX    32
#define ZPOOL_SLOTS 24
#define DEDUP_SLOTS 16

static spinlock_t mm_adv_lock = SPINLOCK_INIT;
static struct mm_zone_info zones[ZONE_COUNT];
static struct {
    void    *ptr;
    void    *deferred_ptr;
    size_t   len;
    uint16_t refs;
    uint8_t  free_deferred;
    uint8_t  _pad;
} pinned[PIN_MAX];
static uint32_t g_deferred_frees = 0;
static struct mm_leak_entry leaks[LEAK_MAX];
static bool leak_track_on = false;

static struct {
    bool     used;
    uint8_t *comp;
    size_t   raw_len;
    size_t   comp_len;
} zpool[ZPOOL_SLOTS];

static struct {
    bool     used;
    uint8_t *data;
    size_t   len;
    uint32_t hash;
    uint32_t refs;
} dedup[DEDUP_SLOTS];

static bool heap_poison_en = (CONFIG_MM_POISON != 0);
void heap_set_poison(bool enable) { heap_poison_en = enable; }
bool heap_get_poison(void) { return heap_poison_en; }

extern void heap_set_reclaim_hook(int (*fn)(size_t need));
static int mm_heap_reclaim_cb(size_t need) { return mm_reclaim(need < 4096u ? 4096u : need); }

static bool mm_pin_defer_cb(void *ptr)
{
    if (!ptr) return false;
    uintptr_t a = (uintptr_t)ptr;
    uint32_t f = spin_lock_irqsave(&mm_adv_lock);
    for (int i = 0; i < PIN_MAX; i++) {
        if (pinned[i].ptr && pinned[i].refs > 0) {
            uintptr_t lo = (uintptr_t)pinned[i].ptr;
            if (a >= lo && a < lo + pinned[i].len) {
                if (!pinned[i].free_deferred) {
                    pinned[i].free_deferred = 1u;
                    pinned[i].deferred_ptr = ptr;
                    g_deferred_frees++;
                }
                spin_unlock_irqrestore(&mm_adv_lock, f);
                return true;
            }
        }
    }
    spin_unlock_irqrestore(&mm_adv_lock, f);
    return false;
}

void mm_adv_init(void)
{
    memset(zones, 0, sizeof(zones));
    memset(pinned, 0, sizeof(pinned));
    g_deferred_frees = 0;
    memset(leaks, 0, sizeof(leaks));
    memset(zpool, 0, sizeof(zpool));
    memset(dedup, 0, sizeof(dedup));
    zones[ZONE_INTERNAL].name = "internal";
    zones[ZONE_PSRAM].name    = "psram";
    zones[ZONE_DMA].name      = "dma";
    zones[ZONE_IRAM].name     = "iram";
    zones[ZONE_RTC].name      = "rtc";
    zones[ZONE_INTERNAL].watermark_min  = 8192u;
    zones[ZONE_INTERNAL].watermark_low  = 16384u;
    zones[ZONE_INTERNAL].watermark_high = 32768u;
    zones[ZONE_PSRAM].watermark_min     = 65536u;
    zones[ZONE_PSRAM].watermark_low     = 131072u;
    zones[ZONE_PSRAM].watermark_high    = 262144u;
    heap_set_reclaim_hook(mm_heap_reclaim_cb);
    heap_set_pin_defer_hook(mm_pin_defer_cb);
    mm_zone_update();
}

void mm_zone_update(void)
{
    uint32_t f = spin_lock_irqsave(&mm_adv_lock);
    zones[ZONE_INTERNAL].total_bytes = heap_total_bytes(MEM_INTERNAL);
    zones[ZONE_INTERNAL].free_bytes  = heap_free_bytes(MEM_INTERNAL);
    zones[ZONE_PSRAM].total_bytes    = heap_total_bytes(MEM_PSRAM);
    zones[ZONE_PSRAM].free_bytes     = heap_free_bytes(MEM_PSRAM);
    zones[ZONE_DMA].total_bytes      = heap_total_bytes(MEM_DMA);
    zones[ZONE_DMA].free_bytes       = heap_free_bytes(MEM_DMA);
    zones[ZONE_RTC].total_bytes      = 8192u;
    zones[ZONE_RTC].free_bytes       = 4096u;
    for (int i = 0; i < ZONE_COUNT; i++) {
        struct mm_zone_info *z = &zones[i];
        if (z->total_bytes == 0) { z->pressure = MM_PRESSURE_NONE; continue; }
        if (z->free_bytes <= z->watermark_min) z->pressure = MM_PRESSURE_CRITICAL;
        else if (z->free_bytes <= z->watermark_low) z->pressure = MM_PRESSURE_HIGH;
        else if (z->free_bytes <= z->watermark_high) z->pressure = MM_PRESSURE_LOW;
        else z->pressure = MM_PRESSURE_NONE;
    }
    spin_unlock_irqrestore(&mm_adv_lock, f);
}

int mm_zone_get_info(enum mm_zone_id z, struct mm_zone_info *out)
{
    if ((unsigned)z >= ZONE_COUNT || !out) return -EINVAL;
    mm_zone_update();
    uint32_t f = spin_lock_irqsave(&mm_adv_lock);
    *out = zones[z];
    spin_unlock_irqrestore(&mm_adv_lock, f);
    return 0;
}

void mm_zone_set_watermarks(enum mm_zone_id z, size_t min_b, size_t low_b, size_t high_b)
{
    if ((unsigned)z >= ZONE_COUNT || min_b > low_b || low_b > high_b) return;
    uint32_t f = spin_lock_irqsave(&mm_adv_lock);
    zones[z].watermark_min  = min_b;
    zones[z].watermark_low  = low_b;
    zones[z].watermark_high = high_b;
    spin_unlock_irqrestore(&mm_adv_lock, f);
}

int mm_reserve(enum mm_zone_id z, size_t bytes)
{
    if ((unsigned)z >= ZONE_COUNT) return -EINVAL;
    mm_zone_update();
    uint32_t f = spin_lock_irqsave(&mm_adv_lock);
    if (zones[z].reserved_bytes + bytes > zones[z].free_bytes) {
        spin_unlock_irqrestore(&mm_adv_lock, f);
        return -ENOMEM;
    }
    zones[z].reserved_bytes += bytes;
    spin_unlock_irqrestore(&mm_adv_lock, f);
    return 0;
}

void mm_unreserve(enum mm_zone_id z, size_t bytes)
{
    if ((unsigned)z >= ZONE_COUNT) return;
    uint32_t f = spin_lock_irqsave(&mm_adv_lock);
    if (zones[z].reserved_bytes >= bytes) zones[z].reserved_bytes -= bytes;
    else zones[z].reserved_bytes = 0;
    spin_unlock_irqrestore(&mm_adv_lock, f);
}

enum mm_pressure_level mm_pressure(void)
{
    enum mm_pressure_level p = MM_PRESSURE_NONE;
    for (int i = 0; i < ZONE_COUNT; i++)
        if (zones[i].pressure > p) p = zones[i].pressure;
    return p;
}

uint8_t mm_pressure_pct(void)
{
    size_t tot = heap_total_bytes(MEM_INTERNAL) + heap_total_bytes(MEM_PSRAM);
    size_t fre = heap_free_bytes(MEM_INTERNAL) + heap_free_bytes(MEM_PSRAM);
    if (!tot) return 0;
    uint32_t used_pct = (uint32_t)(((tot - fre) * 100u) / tot);
    return (uint8_t)(used_pct > 100u ? 100u : used_pct);
}

int mm_pin_dma(void *ptr, size_t len)
{
    if (!ptr || !len) return -EINVAL;
    uint32_t f = spin_lock_irqsave(&mm_adv_lock);
    /* Increment refcount if already pinned */
    for (int i = 0; i < PIN_MAX; i++) {
        if (pinned[i].ptr == ptr) {
            if (pinned[i].refs == UINT16_MAX) { spin_unlock_irqrestore(&mm_adv_lock, f); return -EOVERFLOW; }
            pinned[i].refs++;
            if (len > pinned[i].len) pinned[i].len = len;
            spin_unlock_irqrestore(&mm_adv_lock, f);
            return 0;
        }
    }
    for (int i = 0; i < PIN_MAX; i++) {
        if (!pinned[i].ptr) {
            pinned[i].ptr = ptr;
            pinned[i].deferred_ptr = NULL;
            pinned[i].len = len;
            pinned[i].refs = 1u;
            pinned[i].free_deferred = 0u;
            spin_unlock_irqrestore(&mm_adv_lock, f);
            return 0;
        }
    }
    spin_unlock_irqrestore(&mm_adv_lock, f);
    return -ENOSPC;
}

int mm_pin_extend(void *ptr, size_t new_len)
{
    if (!ptr || !new_len) return -EINVAL;
    uint32_t f = spin_lock_irqsave(&mm_adv_lock);
    for (int i = 0; i < PIN_MAX; i++) {
        if (pinned[i].ptr == ptr && pinned[i].refs > 0) {
            if (new_len > pinned[i].len) pinned[i].len = new_len;
            spin_unlock_irqrestore(&mm_adv_lock, f);
            return 0;
        }
    }
    spin_unlock_irqrestore(&mm_adv_lock, f);
    return -ENOENT;
}

int mm_unpin_dma(void *ptr)
{
    if (!ptr) return -EINVAL;
    void *to_free = NULL;
    uint32_t f = spin_lock_irqsave(&mm_adv_lock);
    for (int i = 0; i < PIN_MAX; i++) {
        if (pinned[i].ptr == ptr && pinned[i].refs > 0) {
            pinned[i].refs--;
            if (pinned[i].refs == 0) {
                if (pinned[i].free_deferred) to_free = pinned[i].deferred_ptr ? pinned[i].deferred_ptr : pinned[i].ptr;
                pinned[i].ptr = NULL;
                pinned[i].deferred_ptr = NULL;
                pinned[i].len = 0;
                pinned[i].free_deferred = 0u;
            }
            spin_unlock_irqrestore(&mm_adv_lock, f);
            if (to_free) kfree(to_free);
            return 0;
        }
    }
    spin_unlock_irqrestore(&mm_adv_lock, f);
    return -ENOENT;
}

bool mm_is_pinned(const void *ptr)
{
    uintptr_t a = (uintptr_t)ptr;
    uint32_t f = spin_lock_irqsave(&mm_adv_lock);
    for (int i = 0; i < PIN_MAX; i++) {
        if (pinned[i].ptr && pinned[i].refs > 0) {
            uintptr_t lo = (uintptr_t)pinned[i].ptr;
            if (a >= lo && a < lo + pinned[i].len) {
                spin_unlock_irqrestore(&mm_adv_lock, f);
                return true;
            }
        }
    }
    spin_unlock_irqrestore(&mm_adv_lock, f);
    return false;
}

bool mm_is_pinned_range(const void *ptr, size_t len)
{
    if (!ptr || !len) return false;
    uintptr_t s = (uintptr_t)ptr;
    uintptr_t e = s + len;
    uint32_t f = spin_lock_irqsave(&mm_adv_lock);
    for (int i = 0; i < PIN_MAX; i++) {
        if (pinned[i].ptr && pinned[i].refs > 0) {
            uintptr_t lo = (uintptr_t)pinned[i].ptr;
            uintptr_t hi = lo + pinned[i].len;
            if (s < hi && lo < e) {
                spin_unlock_irqrestore(&mm_adv_lock, f);
                return true;
            }
        }
    }
    spin_unlock_irqrestore(&mm_adv_lock, f);
    return false;
}

uint32_t mm_pinned_count(void)
{
    uint32_t c = 0;
    uint32_t f = spin_lock_irqsave(&mm_adv_lock);
    for (int i = 0; i < PIN_MAX; i++) if (pinned[i].ptr && pinned[i].refs > 0) c++;
    spin_unlock_irqrestore(&mm_adv_lock, f);
    return c;
}

uint32_t mm_deferred_free_count(void) { return g_deferred_frees; }

void mm_leak_track_enable(bool on) { leak_track_on = on; }

void mm_leak_record_alloc(void *ptr, size_t sz, int pid, uint32_t tag)
{
    if (!leak_track_on || !ptr) return;
    uint32_t f = spin_lock_irqsave(&mm_adv_lock);
    for (int i = 0; i < LEAK_MAX; i++) {
        if (!leaks[i].ptr) {
            leaks[i].ptr = ptr;
            leaks[i].size = sz;
            leaks[i].pid = pid;
            leaks[i].tag = tag;
            break;
        }
    }
    spin_unlock_irqrestore(&mm_adv_lock, f);
}

void mm_leak_record_free(void *ptr)
{
    if (!ptr) return;
    uint32_t f = spin_lock_irqsave(&mm_adv_lock);
    for (int i = 0; i < LEAK_MAX; i++) {
        if (leaks[i].ptr == ptr) { leaks[i].ptr = NULL; leaks[i].size = 0; break; }
    }
    spin_unlock_irqrestore(&mm_adv_lock, f);
}

int mm_leak_report(char *buf, size_t n)
{
    int w = snprintf(buf, n, "leak_track=%s\n", leak_track_on ? "on" : "off");
    uint32_t count = 0;
    size_t bytes = 0;
    for (int i = 0; i < LEAK_MAX && (size_t)w < n - 1; i++) {
        if (!leaks[i].ptr) continue;
        count++;
        bytes += leaks[i].size;
        int m = snprintf(buf + w, n - (size_t)w, "  pid=%d ptr=%p sz=%u tag=0x%x\n",
                         (int)leaks[i].pid, leaks[i].ptr, (unsigned)leaks[i].size,
                         (unsigned)leaks[i].tag);
        if (m > 0) w += (size_t)m >= n - (size_t)w ? (int)(n - (size_t)w) - 1 : m;
    }
    if ((size_t)w < n - 1)
        w += snprintf(buf + w, n - (size_t)w, "total_tracked=%u bytes=%u\n",
                      (unsigned)count, (unsigned)bytes);
    return w;
}

int mm_reclaim(size_t target_bytes)
{
    void *to_free[DEDUP_SLOTS];
    int nf = 0;
    size_t freed = 0;
    uint32_t f = spin_lock_irqsave(&mm_adv_lock);
    for (int i = 0; i < DEDUP_SLOTS && freed < target_bytes; i++) {
        if (dedup[i].used && dedup[i].refs == 0) {
            freed += dedup[i].len;
            to_free[nf++] = dedup[i].data;
            dedup[i].data = NULL;
            dedup[i].used = false;
        }
    }
    spin_unlock_irqrestore(&mm_adv_lock, f);
    for (int i = 0; i < nf; i++)
        if (to_free[i]) kfree(to_free[i]);
    mm_zone_update();
    return (int)freed;
}

/* PackBits-style RLE compressor for lightweight zpool */
static size_t rle_compress(const uint8_t *src, size_t len, uint8_t *dst, size_t cap)
{
    size_t si = 0, di = 0;
    while (si < len) {
        size_t run = 1;
        while (si + run < len && run < 128 && src[si + run] == src[si]) run++;
        if (run >= 3) {
            if (di + 2 > cap) return 0;
            dst[di++] = (uint8_t)(0x80u | (run - 1u));
            dst[di++] = src[si];
            si += run;
        } else {
            size_t lit = 1;
            while (si + lit < len && lit < 128) {
                if (si + lit + 2 < len && src[si + lit] == src[si + lit + 1] &&
                    src[si + lit] == src[si + lit + 2]) break;
                lit++;
            }
            if (di + 1 + lit > cap) return 0;
            dst[di++] = (uint8_t)(lit - 1u);
            memcpy(dst + di, src + si, lit);
            di += lit;
            si += lit;
        }
    }
    return di;
}

static size_t rle_decompress(const uint8_t *src, size_t slen, uint8_t *dst, size_t dcap)
{
    size_t si = 0, di = 0;
    while (si < slen) {
        uint8_t hdr = src[si++];
        if (hdr & 0x80u) {
            size_t run = (hdr & 0x7fu) + 1u;
            if (si >= slen || di + run > dcap) return 0;
            memset(dst + di, src[si++], run);
            di += run;
        } else {
            size_t lit = (hdr & 0x7fu) + 1u;
            if (si + lit > slen || di + lit > dcap) return 0;
            memcpy(dst + di, src + si, lit);
            si += lit;
            di += lit;
        }
    }
    return di;
}

int zpool_store(const void *data, size_t len)
{
    if (!data || len == 0 || len > 16384u) return -EINVAL;
    size_t cap = len + len / 128u + 16u;
    uint8_t *tmp = kmalloc(cap, MEM_KERNEL);
    if (!tmp) return -ENOMEM;
    size_t clen = rle_compress(data, len, tmp, cap);
    if (clen == 0) { kfree(tmp); return -ENOSPC; }
    uint8_t *store = kmalloc(clen, MEM_KERNEL);
    if (!store) { kfree(tmp); return -ENOMEM; }
    memcpy(store, tmp, clen);
    kfree(tmp);
    uint32_t f = spin_lock_irqsave(&mm_adv_lock);
    size_t cur_comp = 0;
    for (int i = 0; i < ZPOOL_SLOTS; i++)
        if (zpool[i].used) cur_comp += zpool[i].comp_len;
    if (cur_comp + clen > CONFIG_ZPOOL_MAX_BYTES) {
        spin_unlock_irqrestore(&mm_adv_lock, f);
        kfree(store);
        return -ENOSPC;
    }
    for (int i = 0; i < ZPOOL_SLOTS; i++) {
        if (!zpool[i].used) {
            zpool[i].used = true;
            zpool[i].comp = store;
            zpool[i].raw_len = len;
            zpool[i].comp_len = clen;
            spin_unlock_irqrestore(&mm_adv_lock, f);
            return i;
        }
    }
    spin_unlock_irqrestore(&mm_adv_lock, f);
    kfree(store);
    return -ENOSPC;
}

int zpool_load(int id, void *out, size_t cap, size_t *out_len)
{
    if (id < 0 || id >= ZPOOL_SLOTS || !out) return -EINVAL;
    uint32_t f = spin_lock_irqsave(&mm_adv_lock);
    if (!zpool[id].used || cap < zpool[id].raw_len) {
        spin_unlock_irqrestore(&mm_adv_lock, f);
        return zpool[id].used ? -ERANGE : -ENOENT;
    }
    size_t got = rle_decompress(zpool[id].comp, zpool[id].comp_len, out, cap);
    size_t expected = zpool[id].raw_len;
    spin_unlock_irqrestore(&mm_adv_lock, f);
    if (got != expected) return -EIO;
    if (out_len) *out_len = got;
    return 0;
}

int zpool_free(int id)
{
    if (id < 0 || id >= ZPOOL_SLOTS) return -EINVAL;
    uint32_t f = spin_lock_irqsave(&mm_adv_lock);
    if (!zpool[id].used) { spin_unlock_irqrestore(&mm_adv_lock, f); return -ENOENT; }
    uint8_t *p = zpool[id].comp;
    zpool[id].comp = NULL;
    zpool[id].raw_len = 0;
    zpool[id].comp_len = 0;
    zpool[id].used = false;
    spin_unlock_irqrestore(&mm_adv_lock, f);
    kfree(p);
    return 0;
}

void zpool_stats(uint32_t *entries, size_t *raw_bytes, size_t *comp_bytes)
{
    uint32_t e = 0;
    size_t r = 0, c = 0;
    uint32_t f = spin_lock_irqsave(&mm_adv_lock);
    for (int i = 0; i < ZPOOL_SLOTS; i++) {
        if (zpool[i].used) { e++; r += zpool[i].raw_len; c += zpool[i].comp_len; }
    }
    spin_unlock_irqrestore(&mm_adv_lock, f);
    if (entries) *entries = e;
    if (raw_bytes) *raw_bytes = r;
    if (comp_bytes) *comp_bytes = c;
}

static uint32_t fnv1a_32(const uint8_t *p, size_t n)
{
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < n; i++) { h ^= p[i]; h *= 16777619u; }
    return h;
}

int mm_dedup_put(const void *data, size_t len)
{
    if (!data || !len) return -EINVAL;
    uint32_t h = fnv1a_32(data, len);
    uint32_t f = spin_lock_irqsave(&mm_adv_lock);
    for (int i = 0; i < DEDUP_SLOTS; i++) {
        if (dedup[i].used && dedup[i].hash == h && dedup[i].len == len &&
            memcmp(dedup[i].data, data, len) == 0) {
            dedup[i].refs++;
            spin_unlock_irqrestore(&mm_adv_lock, f);
            return i;
        }
    }
    spin_unlock_irqrestore(&mm_adv_lock, f);
    uint8_t *copy = kmalloc(len, MEM_KERNEL);
    if (!copy) return -ENOMEM;
    memcpy(copy, data, len);
    f = spin_lock_irqsave(&mm_adv_lock);
    for (int i = 0; i < DEDUP_SLOTS; i++) {
        if (!dedup[i].used) {
            dedup[i].used = true;
            dedup[i].data = copy;
            dedup[i].len = len;
            dedup[i].hash = h;
            dedup[i].refs = 1;
            spin_unlock_irqrestore(&mm_adv_lock, f);
            return i;
        }
    }
    spin_unlock_irqrestore(&mm_adv_lock, f);
    kfree(copy);
    return -ENOSPC;
}

const void *mm_dedup_get(int id, size_t *len_out)
{
    if (id < 0 || id >= DEDUP_SLOTS || !dedup[id].used) return NULL;
    if (len_out) *len_out = dedup[id].len;
    return dedup[id].data;
}

int mm_dedup_release(int id)
{
    if (id < 0 || id >= DEDUP_SLOTS) return -EINVAL;
    uint8_t *to_free = NULL;
    uint32_t f = spin_lock_irqsave(&mm_adv_lock);
    if (!dedup[id].used || dedup[id].refs == 0) {
        spin_unlock_irqrestore(&mm_adv_lock, f);
        return -ENOENT;
    }
    if (--dedup[id].refs == 0) {
        to_free = dedup[id].data;
        dedup[id].data = NULL;
        dedup[id].len = 0;
        dedup[id].used = false;
    }
    spin_unlock_irqrestore(&mm_adv_lock, f);
    if (to_free) kfree(to_free);
    return 0;
}

void mm_dedup_stats(uint32_t *unique_blocks, uint32_t *total_refs, size_t *saved_bytes)
{
    uint32_t u = 0, r = 0;
    size_t s = 0;
    uint32_t f = spin_lock_irqsave(&mm_adv_lock);
    for (int i = 0; i < DEDUP_SLOTS; i++) {
        if (dedup[i].used) {
            u++;
            r += dedup[i].refs;
            if (dedup[i].refs > 1) s += (size_t)(dedup[i].refs - 1u) * dedup[i].len;
        }
    }
    spin_unlock_irqrestore(&mm_adv_lock, f);
    if (unique_blocks) *unique_blocks = u;
    if (total_refs) *total_refs = r;
    if (saved_bytes) *saved_bytes = s;
}

int mm_auto_reclaim_check(void)
{
    mm_zone_update();
    if (zones[ZONE_INTERNAL].total_bytes &&
        zones[ZONE_INTERNAL].free_bytes <= zones[ZONE_INTERNAL].watermark_low) {
        size_t need = zones[ZONE_INTERNAL].watermark_high > zones[ZONE_INTERNAL].free_bytes
            ? (zones[ZONE_INTERNAL].watermark_high - zones[ZONE_INTERNAL].free_bytes)
            : 4096u;
        return mm_reclaim(need);
    }
    return 0;
}

void *mm_alloc_tiered(size_t size, bool hot)
{
    if (!size) return NULL;
    if (!hot && heap_total_bytes(MEM_PSRAM) >= size) {
        void *p = kmalloc(size, MEM_PSRAM);
        if (p) return p;
    }
    void *p = kmalloc(size, MEM_INTERNAL);
    if (p) return p;
    (void)mm_auto_reclaim_check();
    p = kmalloc(size, MEM_INTERNAL);
    if (p) return p;
    return heap_total_bytes(MEM_PSRAM) ? kmalloc(size, MEM_PSRAM) : NULL;
}

XIP_TEXT int mm_format_zones(char *buf, size_t n)
{
    mm_zone_update();
    uint32_t ze = 0, du = 0, dr = 0;
    size_t zr = 0, zc = 0, ds = 0;
    zpool_stats(&ze, &zr, &zc);
    mm_dedup_stats(&du, &dr, &ds);
    static const char *const pnames[] = { "none", "low", "high", "critical" };
    int w = 0;
    for (int i = 0; i < ZONE_COUNT && (size_t)w < n - 1; i++) {
        const struct mm_zone_info *z = &zones[i];
        int m = snprintf(buf + w, n - (size_t)w,
            "zone=%-8s total=%u free=%u res=%u wm=[%u,%u,%u] press=%s\n",
            z->name, (unsigned)z->total_bytes, (unsigned)z->free_bytes,
            (unsigned)z->reserved_bytes, (unsigned)z->watermark_min,
            (unsigned)z->watermark_low, (unsigned)z->watermark_high,
            pnames[z->pressure & 3]);
        if (m > 0) w += (size_t)m >= n - (size_t)w ? (int)(n - (size_t)w) - 1 : m;
    }
    if ((size_t)w < n - 1) {
        w += snprintf(buf + w, n - (size_t)w,
            "pinned=%u def_free=%u zpool=[%u entries %uB->%uB] dedup=[%u uniq %u refs %uB saved] poison=%u\n",
            (unsigned)mm_pinned_count(), (unsigned)mm_deferred_free_count(),
            (unsigned)ze, (unsigned)zr, (unsigned)zc,
            (unsigned)du, (unsigned)dr, (unsigned)ds, heap_poison_en ? 1u : 0u);
    }
    return w;
}
