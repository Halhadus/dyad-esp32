/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <dyad/kernel.h>
#include <dyad/mm.h>
#include <dyad/sync.h>

#define BLK_MAGIC 0x44594842u
#define HEAP_CLASSES 16u

struct __aligned(16) blk_hdr {
    uint32_t magic;
    uint32_t size;
    uint32_t caps;
    uint32_t used;
    struct blk_hdr *next;
    struct blk_hdr *prev;
};

struct free_link {
    struct blk_hdr *fl_next;
    struct blk_hdr *fl_prev;
};

struct heap_region {
    struct blk_hdr *head;
    struct blk_hdr *fl[HEAP_CLASSES];
    uint32_t fl_bitmap;
    size_t total;
    uint32_t caps;
    bool active;
};

static struct heap_region regions[6];
static int nregions = 0;
static uint32_t invalid_frees = 0;
static uint32_t double_frees = 0;
static spinlock_t heap_lock = SPINLOCK_INIT;
static int (*g_reclaim_hook)(size_t need) = NULL;
static bool (*g_pin_defer_hook)(void *ptr) = NULL;
static volatile uint32_t g_in_reclaim_lock = 0;
void heap_set_reclaim_hook(int (*fn)(size_t need)) { g_reclaim_hook = fn; }
void heap_set_pin_defer_hook(bool (*fn)(void *ptr)) { g_pin_defer_hook = fn; }

static unsigned class_of(uint32_t size)
{
    /* Class 0 also includes sizes below 32 bytes. */
    unsigned cls = 31u - (unsigned)__builtin_clz(size | 32u) - 5u;
    return MIN(cls, HEAP_CLASSES - 1u);
}

static void fl_insert(struct heap_region *r, struct blk_hdr *b)
{
    unsigned cls = class_of(b->size);
    struct free_link *fl = (struct free_link *)(b + 1);
    fl->fl_prev = NULL;
    fl->fl_next = r->fl[cls];
    if (r->fl[cls]) ((struct free_link *)(r->fl[cls] + 1))->fl_prev = b;
    r->fl[cls] = b;
    r->fl_bitmap |= BIT(cls);
}

static void fl_remove(struct heap_region *r, struct blk_hdr *b)
{
    unsigned cls = class_of(b->size);
    struct free_link *fl = (struct free_link *)(b + 1);
    if (fl->fl_prev) ((struct free_link *)(fl->fl_prev + 1))->fl_next = fl->fl_next;
    else r->fl[cls] = fl->fl_next;
    if (fl->fl_next) ((struct free_link *)(fl->fl_next + 1))->fl_prev = fl->fl_prev;
    if (!r->fl[cls]) r->fl_bitmap &= ~BIT(cls);
    fl->fl_next = fl->fl_prev = NULL;
}

static struct heap_region *region_for_ptr(const void *ptr)
{
    uintptr_t a = (uintptr_t)ptr;
    for (int i = 0; i < nregions; i++) {
        if (!regions[i].active) continue;
        uintptr_t base = (uintptr_t)regions[i].head;
        if (a >= base + sizeof(struct blk_hdr) && a < base + regions[i].total)
            return &regions[i];
    }
    return NULL;
}

void heap_init(void)
{
    memset(regions, 0, sizeof(regions));
    nregions = 0;
    invalid_frees = 0;
    double_frees = 0;
}

void heap_add_region(void *start, size_t size, uint32_t caps)
{
    if (!start || size < 128 || size > UINT32_MAX - 15u || (uintptr_t)start > UINTPTR_MAX - (size + 15u)) return;
    uintptr_t s = ALIGN_UP((uintptr_t)start, 16);
    uintptr_t e = ALIGN_DOWN((uintptr_t)start + size, 16);
    if (e <= s + sizeof(struct blk_hdr) + 16) return;

    uint32_t f = spin_lock_irqsave(&heap_lock);
    if ((size_t)nregions >= ARRAY_SIZE(regions)) { spin_unlock_irqrestore(&heap_lock, f); return; }
    for (int i = 0; i < nregions; i++) {
        uintptr_t base = (uintptr_t)regions[i].head;
        if (s < base + regions[i].total && e > base) { spin_unlock_irqrestore(&heap_lock, f); return; }
    }
    struct blk_hdr *b = (struct blk_hdr *)s;
    b->magic = BLK_MAGIC;
    b->size = (uint32_t)(e - s - sizeof(struct blk_hdr));
    b->caps = caps;
    b->used = 0;
    b->next = NULL;
    b->prev = NULL;
    memset(&regions[nregions], 0, sizeof(regions[nregions]));
    regions[nregions].head = b;
    regions[nregions].total = e - s;
    regions[nregions].caps = caps;
    regions[nregions].active = true;
    fl_insert(&regions[nregions], b);
    nregions++;
    spin_unlock_irqrestore(&heap_lock, f);
}

static bool caps_match(uint32_t rcaps, uint32_t flags)
{
    uint32_t required = flags & (MEM_INTERNAL | MEM_DMA | MEM_PSRAM | MEM_IRAM | MEM_RTC);
    return (rcaps & required) == required;
}

static struct blk_hdr *find_fit(struct heap_region *r, size_t size)
{
    unsigned cls = class_of(size);
    for (struct blk_hdr *b = r->fl[cls]; b; b = ((struct free_link *)(b + 1))->fl_next) {
        if (!b->used && b->size >= size) return b;
    }
    if (cls + 1u < HEAP_CLASSES) {
        uint32_t mask = r->fl_bitmap & (~0u << (cls + 1u));
        if (mask) {
            unsigned ncls = (unsigned)__builtin_ctz(mask);
            return r->fl[ncls];
        }
    }
    return NULL;
}

void *kmalloc(size_t size, uint32_t flags)
{
    if (!size || size > UINT32_MAX - 16u) return NULL;
#ifndef HOST_TEST
    extern bool (*g_fi_oom_hook)(void);
    if (g_fi_oom_hook && g_fi_oom_hook()) return NULL;
#endif
    size = ALIGN_UP(size, 16);
    if (size <= 256 && !(flags & (MEM_DMA | MEM_PSRAM | MEM_IRAM | MEM_RTC))) {
        void *sp = slab_alloc(size, flags);
        if (sp) return sp;
    }

    uint32_t f = spin_lock_irqsave(&heap_lock);
    bool prefer_internal = !(flags & (MEM_INTERNAL | MEM_DMA | MEM_PSRAM | MEM_IRAM | MEM_RTC));
    for (int pass = 0; pass < (prefer_internal ? 2 : 1); pass++) {
        for (int i = 0; i < nregions; i++) {
            struct heap_region *r = &regions[i];
            if (!r->active || !caps_match(r->caps, flags)) continue;
            bool internal = (r->caps & MEM_INTERNAL) != 0;
            if (prefer_internal && internal != (pass == 0)) continue;
            struct blk_hdr *b = find_fit(r, size);
            if (!b) continue;
            fl_remove(r, b);
            if (b->size - size >= sizeof(struct blk_hdr) + 32) {
                struct blk_hdr *nb = (struct blk_hdr *)((uint8_t *)(b + 1) + size);
                nb->magic = BLK_MAGIC;
                nb->size = b->size - (uint32_t)size - (uint32_t)sizeof(struct blk_hdr);
                nb->caps = b->caps;
                nb->used = 0;
                nb->next = b->next;
                nb->prev = b;
                if (b->next) b->next->prev = nb;
                b->next = nb;
                b->size = (uint32_t)size;
                fl_insert(r, nb);
            }
            b->used = 1;
            spin_unlock_irqrestore(&heap_lock, f);
            void *p = (void *)(b + 1);
            if (flags & MEM_ZERO) memset(p, 0, size);
            return p;
        }
    }
    spin_unlock_irqrestore(&heap_lock, f);
    if (g_reclaim_hook && arch_xchg32(&g_in_reclaim_lock, 1u) == 0u) {
        int freed = g_reclaim_hook(size);
        memw();
        g_in_reclaim_lock = 0u;
        if (freed > 0) return kmalloc(size, flags);
    }
    return NULL;
}

void *kzalloc(size_t size, uint32_t flags)
{
    return kmalloc(size, flags | MEM_ZERO);
}

void *kmemalign(size_t align, size_t size, uint32_t flags)
{
    if (!align || (align & (align - 1)) || !size || size > UINT32_MAX - 16u) return NULL;
    if (align <= 16) return kmalloc(size, flags);
    size = ALIGN_UP(size, 16);
    uint32_t f = spin_lock_irqsave(&heap_lock);
    bool prefer_internal = !(flags & (MEM_INTERNAL | MEM_DMA | MEM_PSRAM | MEM_IRAM | MEM_RTC));
    for (int pass = 0; pass < (prefer_internal ? 2 : 1); pass++) {
        for (int i = 0; i < nregions; i++) {
            struct heap_region *r = &regions[i];
            if (!r->active || !caps_match(r->caps, flags)) continue;
            bool internal = (r->caps & MEM_INTERNAL) != 0;
            if (prefer_internal && internal != (pass == 0)) continue;
            for (struct blk_hdr *b = r->head; b; b = b->next) {
                if (b->used) continue;
                uintptr_t start = (uintptr_t)(b + 1);
                if (start > UINTPTR_MAX - align) continue;
                uintptr_t aligned = ALIGN_UP(start, align);
                size_t prefix = aligned - start;
                if (prefix && prefix < sizeof(*b) + 16) {
                    if (aligned > UINTPTR_MAX - align) continue;
                    aligned += align;
                    prefix = aligned - start;
                }
                if (prefix > b->size || size > b->size - prefix) continue;
                fl_remove(r, b);
                if (prefix) {
                    struct blk_hdr *nb = (struct blk_hdr *)(aligned - sizeof(*b));
                    *nb = (struct blk_hdr){ BLK_MAGIC, b->size - (uint32_t)prefix, b->caps, 0, b->next, b };
                    if (nb->next) nb->next->prev = nb;
                    b->next = nb;
                    b->size = (uint32_t)(prefix - sizeof(*b));
                    fl_insert(r, b);
                    b = nb;
                }
                if (b->size - size >= sizeof(*b) + 32) {
                    struct blk_hdr *nb = (struct blk_hdr *)((uint8_t *)(b + 1) + size);
                    *nb = (struct blk_hdr){ BLK_MAGIC, b->size - (uint32_t)size - sizeof(*b), b->caps, 0, b->next, b };
                    if (nb->next) nb->next->prev = nb;
                    b->next = nb;
                    b->size = (uint32_t)size;
                    fl_insert(r, nb);
                }
                b->used = 1;
                spin_unlock_irqrestore(&heap_lock, f);
                if (flags & MEM_ZERO) memset((void *)aligned, 0, size);
                return (void *)aligned;
            }
        }
    }
    spin_unlock_irqrestore(&heap_lock, f);
    return NULL;
}

static struct blk_hdr *find_alloc_ex(const void *ptr, struct heap_region **out_r, int *err_kind)
{
    if (err_kind) *err_kind = 1;
    if (!ptr || ((uintptr_t)ptr & 15u)) return NULL;
    struct heap_region *r = region_for_ptr(ptr);
    if (!r) return NULL;
    struct blk_hdr *b = (struct blk_hdr *)ptr - 1;
    uintptr_t base = (uintptr_t)r->head;
    uintptr_t end = base + r->total;
    if (b->magic != BLK_MAGIC || b->caps != r->caps || b->size > end - (uintptr_t)ptr) return NULL;
    if (!b->used) {
        if (err_kind) *err_kind = 2;
        return NULL;
    }
    uintptr_t here = (uintptr_t)b;
    uintptr_t next = (uintptr_t)ptr + b->size;
    if (b->prev) {
        uintptr_t prev = (uintptr_t)b->prev;
        if ((prev & 15u) || prev < base || prev >= here ||
            here - prev < sizeof(*b) ||
            b->prev->size != here - prev - sizeof(*b) || b->prev->next != b)
            return NULL;
    } else if (here != base) {
        return NULL;
    }
    if (b->next) {
        if ((next & 15u) || next <= (uintptr_t)ptr || next > end - sizeof(*b) ||
            (uintptr_t)b->next != next || b->next->prev != b)
            return NULL;
    } else if (next != end) {
        return NULL;
    }
    if (out_r) *out_r = r;
    if (err_kind) *err_kind = 0;
    return b;
}

size_t kalloc_size(const void *ptr)
{
    size_t size = slab_alloc_size(ptr);
    if (size) return size;
    uint32_t f = spin_lock_irqsave(&heap_lock);
    struct blk_hdr *b = find_alloc_ex(ptr, NULL, NULL);
    size = b ? b->size : 0;
    spin_unlock_irqrestore(&heap_lock, f);
    return size;
}

size_t heap_largest_free(uint32_t caps)
{
    size_t largest = 0;
    uint32_t f = spin_lock_irqsave(&heap_lock);
    for (int i = 0; i < nregions; i++) {
        if (!regions[i].active) continue;
        if (!caps_match(regions[i].caps, caps)) continue;
        for (struct blk_hdr *b = regions[i].head; b; b = b->next)
            if (!b->used && b->size > largest) largest = b->size;
    }
    spin_unlock_irqrestore(&heap_lock, f);
    return largest;
}

void kfree(void *ptr)
{
    if (!ptr) return;
    if (g_pin_defer_hook && g_pin_defer_hook(ptr)) return;
    int sr = slab_free(ptr);
    if (sr != -ENOENT) {
        if (sr < 0) {
            uint32_t f = spin_lock_irqsave(&heap_lock);
            if (sr == -EALREADY) double_frees++;
            else invalid_frees++;
            spin_unlock_irqrestore(&heap_lock, f);
        }
        return;
    }

    uint32_t f = spin_lock_irqsave(&heap_lock);
    struct heap_region *r = NULL;
    int err = 0;
    struct blk_hdr *b = find_alloc_ex(ptr, &r, &err);
    if (!b || !r) {
        if (err == 2) double_frees++;
        else invalid_frees++;
        spin_unlock_irqrestore(&heap_lock, f);
        return;
    }
    b->used = 0;
    if (b->next && !b->next->used) {
        struct blk_hdr *n = b->next;
        fl_remove(r, n);
        b->size += (uint32_t)sizeof(struct blk_hdr) + n->size;
        b->next = n->next;
        if (n->next) n->next->prev = b;
    }
    if (b->prev && !b->prev->used) {
        struct blk_hdr *p = b->prev;
        fl_remove(r, p);
        p->size += (uint32_t)sizeof(struct blk_hdr) + b->size;
        p->next = b->next;
        if (b->next) b->next->prev = p;
        b = p;
    }
    fl_insert(r, b);
    spin_unlock_irqrestore(&heap_lock, f);
}

void *krealloc(void *ptr, size_t size, uint32_t flags)
{
    if (!ptr) return kmalloc(size, flags);
    if (!size) { kfree(ptr); return NULL; }
    if (size > UINT32_MAX - 16u) return NULL;
    size_t req = ALIGN_UP(size, 16);
    size_t old = slab_alloc_size(ptr);
    uint32_t old_caps = 0;

    if (!old) {
        uint32_t f = spin_lock_irqsave(&heap_lock);
        struct heap_region *r = NULL;
        struct blk_hdr *b = find_alloc_ex(ptr, &r, NULL);
        if (!b || !r) {
            spin_unlock_irqrestore(&heap_lock, f);
            return NULL;
        }
        old = b->size;
        old_caps = b->caps;
        if (req <= b->size && !(flags & (MEM_INTERNAL | MEM_DMA | MEM_PSRAM | MEM_IRAM | MEM_RTC))) {
            if (b->size - req >= sizeof(struct blk_hdr) + 32) {
                struct blk_hdr *nb = (struct blk_hdr *)((uint8_t *)(b + 1) + req);
                nb->magic = BLK_MAGIC;
                nb->size = b->size - (uint32_t)req - (uint32_t)sizeof(struct blk_hdr);
                nb->caps = b->caps;
                nb->used = 0;
                nb->next = b->next;
                nb->prev = b;
                if (nb->next) nb->next->prev = nb;
                b->next = nb;
                b->size = (uint32_t)req;
                if (nb->next && !nb->next->used) {
                    struct blk_hdr *n = nb->next;
                    fl_remove(r, n);
                    nb->size += (uint32_t)sizeof(struct blk_hdr) + n->size;
                    nb->next = n->next;
                    if (n->next) n->next->prev = nb;
                }
                fl_insert(r, nb);
            }
            spin_unlock_irqrestore(&heap_lock, f);
            return ptr;
        }
        spin_unlock_irqrestore(&heap_lock, f);
    }

    uint32_t nflags = flags;
    if (!(nflags & (MEM_INTERNAL | MEM_DMA | MEM_PSRAM | MEM_IRAM | MEM_RTC)))
        nflags |= (old_caps & (MEM_INTERNAL | MEM_DMA | MEM_PSRAM | MEM_IRAM | MEM_RTC));
    void *np = kmalloc(size, nflags);
    if (!np) return NULL;
    size_t cp = MIN(old, size);
    memcpy(np, ptr, cp);
    kfree(ptr);
    return np;
}

size_t heap_free_bytes(uint32_t caps)
{
    size_t sum = 0;
    uint32_t f = spin_lock_irqsave(&heap_lock);
    for (int i = 0; i < nregions; i++) {
        if (!regions[i].active) continue;
        if (!caps_match(regions[i].caps, caps)) continue;
        for (struct blk_hdr *b = regions[i].head; b; b = b->next)
            if (!b->used) sum += b->size;
    }
    spin_unlock_irqrestore(&heap_lock, f);
    return sum;
}

size_t heap_total_bytes(uint32_t caps)
{
    size_t sum = 0;
    uint32_t f = spin_lock_irqsave(&heap_lock);
    for (int i = 0; i < nregions; i++) {
        if (!regions[i].active) continue;
        if (!caps_match(regions[i].caps, caps)) continue;
        sum += regions[i].total;
    }
    spin_unlock_irqrestore(&heap_lock, f);
    return sum;
}

void heap_stats(uint32_t caps, struct dyad_heap_stats *out)
{
    if (!out) return;
    memset(out, 0, sizeof(*out));
    uint32_t f = spin_lock_irqsave(&heap_lock);
    for (int i = 0; i < nregions; i++) {
        if (!regions[i].active || !caps_match(regions[i].caps, caps)) continue;
        out->total_bytes += regions[i].total;
        for (struct blk_hdr *b = regions[i].head; b; b = b->next) {
            if (!b->used) {
                out->free_bytes += b->size;
                if (b->size > out->largest_free) out->largest_free = b->size;
            }
        }
    }
    out->invalid_frees = invalid_frees;
    out->double_frees = double_frees;
    spin_unlock_irqrestore(&heap_lock, f);
}
