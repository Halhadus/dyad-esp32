/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef DYAD_MM_H
#define DYAD_MM_H

#include <dyad/kernel.h>

#define MEM_KERNEL   0x01u
#define MEM_INTERNAL 0x02u
#define MEM_PSRAM    0x04u
#define MEM_DMA      0x08u
#define MEM_ZERO     0x10u
#define MEM_ATOMIC   0x20u
#define MEM_IRAM     0x40u
#define MEM_RTC      0x80u
#define MEM_PINNED   0x100u

enum mm_zone_id {
    ZONE_INTERNAL = 0,
    ZONE_PSRAM,
    ZONE_DMA,
    ZONE_IRAM,
    ZONE_RTC,
    ZONE_COUNT
};

enum mm_pressure_level {
    MM_PRESSURE_NONE = 0,
    MM_PRESSURE_LOW,
    MM_PRESSURE_HIGH,
    MM_PRESSURE_CRITICAL,
};

struct dyad_heap_stats {
    size_t free_bytes;
    size_t total_bytes;
    size_t largest_free;
    uint32_t invalid_frees;
    uint32_t double_frees;
};

struct dyad_slab_class_stat {
    uint32_t obj_size;
    uint16_t used;
    uint16_t total;
    uint32_t spills;
};

struct mm_zone_info {
    const char *name;
    size_t total_bytes;
    size_t free_bytes;
    size_t watermark_min;
    size_t watermark_low;
    size_t watermark_high;
    size_t reserved_bytes;
    uint32_t alloc_count;
    uint32_t free_count;
    uint32_t oom_count;
    enum mm_pressure_level pressure;
};

struct mm_leak_entry {
    void    *ptr;
    size_t   size;
    int32_t  pid;
    uint32_t tag;
};

void   heap_init(void);
void   heap_add_region(void *start, size_t size, uint32_t caps);
void  *kmalloc(size_t size, uint32_t flags);
void  *kzalloc(size_t size, uint32_t flags);
void  *krealloc(void *ptr, size_t size, uint32_t flags);
void  *kmemalign(size_t align, size_t size, uint32_t flags);
void   kfree(void *ptr);

size_t heap_free_bytes(uint32_t caps);
size_t heap_total_bytes(uint32_t caps);
size_t heap_largest_free(uint32_t caps);
size_t kalloc_size(const void *ptr);
void   heap_stats(uint32_t caps, struct dyad_heap_stats *out);
void   heap_set_poison(bool enable);
bool   heap_get_poison(void);

void   slab_init(void);
void  *slab_alloc(size_t size, uint32_t flags);
int    slab_free(void *ptr);
size_t slab_alloc_size(const void *ptr);
size_t slab_stats(struct dyad_slab_class_stat *out, size_t max_classes);

#define PSRAM_DADDR_BASE 0x3c080000u
#define PSRAM_IADDR_BASE 0x42080000u
#define PSRAM_I_D_OFFSET (PSRAM_IADDR_BASE - PSRAM_DADDR_BASE)
#define PSRAM_MMU_MAX_SIZE (0x42a00000u - PSRAM_IADDR_BASE) /* 9.5 MiB below kernel IROM */

int    psram_init(void);
bool   psram_available(void);
bool   psram_exec_available(void);
bool   psram_is_octal(void);
uint32_t psram_freq_mhz(void);
void  *psram_base(void);
void  *psram_exec_base(void);
size_t psram_size(void);
void  *psram_data_to_exec(const void *dptr);
void  *psram_exec_to_data(const void *iptr);
void   psram_sync_exec(void *dptr, size_t len);
void  *psram_alloc_exec(size_t size, size_t align, void **exec_out);
void   psram_account_exec(void *dptr);
void   psram_free_exec(void *dptr);
void   psram_exec_stats(size_t *bytes_out, uint32_t *count_out);

/* Local memory regions (process-owned) */
int region_create(int owner, size_t size, uint32_t flags);
int region_read(int owner, uint32_t handle, size_t offset, void *dst, size_t size);
int region_write(int owner, uint32_t handle, size_t offset, const void *src, size_t size);
int region_destroy(int owner, uint32_t handle);
int region_destroy_sized(int owner, uint32_t handle, size_t *size_out);
void region_destroy_owner(int owner);
bool region_owner_has_allocations(int owner);
int region_info(int owner, uint32_t handle, struct dyad_region_info *out);

/* Advanced MM: zones, watermarks, pressure, pinned DMA, leak tracking, zpool, dedup */
void   mm_adv_init(void);
void   mm_zone_update(void);
int    mm_zone_get_info(enum mm_zone_id z, struct mm_zone_info *out);
void   mm_zone_set_watermarks(enum mm_zone_id z, size_t min_b, size_t low_b, size_t high_b);
int    mm_reserve(enum mm_zone_id z, size_t bytes);
void   mm_unreserve(enum mm_zone_id z, size_t bytes);
enum mm_pressure_level mm_pressure(void);
uint8_t mm_pressure_pct(void);
int    mm_pin_dma(void *ptr, size_t len);
int    mm_pin_extend(void *ptr, size_t new_len);
int    mm_unpin_dma(void *ptr);
bool   mm_is_pinned(const void *ptr);
bool   mm_is_pinned_range(const void *ptr, size_t len);
uint32_t mm_pinned_count(void);
uint32_t mm_deferred_free_count(void);
void   heap_set_pin_defer_hook(bool (*fn)(void *ptr));
void   mm_leak_track_enable(bool on);
void   mm_leak_record_alloc(void *ptr, size_t sz, int pid, uint32_t tag);
void   mm_leak_record_free(void *ptr);
int    mm_leak_report(char *buf, size_t n);
int    mm_reclaim(size_t target_bytes);
int    mm_auto_reclaim_check(void);
void  *mm_alloc_tiered(size_t size, bool hot);
int    mm_format_zones(char *buf, size_t n);

/* Lightweight compressed memory pool (RLE/LZ-lite) */
int    zpool_store(const void *data, size_t len);
int    zpool_load(int id, void *out, size_t cap, size_t *out_len);
int    zpool_free(int id);
void   zpool_stats(uint32_t *entries, size_t *raw_bytes, size_t *comp_bytes);

/* Immutable block deduplication */
int    mm_dedup_put(const void *data, size_t len);
const void *mm_dedup_get(int id, size_t *len_out);
int    mm_dedup_release(int id);
void   mm_dedup_stats(uint32_t *unique_blocks, uint32_t *total_refs, size_t *saved_bytes);

#endif
