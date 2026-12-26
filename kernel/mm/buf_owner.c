/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Unified buffer ownership manager, real handle-backed SRAM/PSRAM tiering,
 * per-core slab cache, emergency reserve, borrow-safe handle compaction, and OOM selector. */
#include <dyad/kernel.h>
#include <dyad/buf_owner.h>
#include <dyad/mm.h>
#include <dyad/rgroup.h>
#include <dyad/sync.h>
#include <dyad/time.h>

#define BUF_SLOTS    16
#define TIER_SLOTS   16
#define HANDLE_SLOTS 16
#define PCPU_BIN_MAX 4

struct buf_slot {
    uint32_t gen;
    void    *ptr;
    size_t   len;
    int16_t  owner_pid;
    int8_t   owner_rg;
    uint8_t  dir;
    uint16_t refs;
    uint16_t pins;
    uint8_t  used;
    uint8_t  owned_alloc;
    uint8_t  zero_copy;
    uint8_t  free_pending;
};

struct tier_slot {
    void    *ptr;
    uint32_t handle; /* non-zero if relocatable handle */
    size_t   len;
    uint32_t hits;
    ktime_t  last_move_us;
    uint8_t  used;
    uint8_t  in_sram;
    uint8_t  relocatable;
    uint8_t  _pad;
};

struct handle_slot {
    void    *ptr;
    size_t   len;
    uint32_t gen;
    uint16_t borrows;
    uint8_t  used;
    uint8_t  relocating;
};

static struct buf_slot g_bufs[BUF_SLOTS];
static struct tier_slot g_tiers[TIER_SLOTS];
static struct handle_slot g_handles[HANDLE_SLOTS];
static uint32_t g_buf_gen = 1;
static uint32_t g_h_gen = 1;
static uint32_t g_promotes = 0;
static uint32_t g_demotes = 0;
static uint32_t g_tier_failures = 0;
static void *g_emg_pool = NULL;
static size_t g_emg_size = 0;
static bool g_emg_in_use = false;
static void *g_pcpu_bins[CONFIG_MAX_CORES][PCPU_BIN_MAX];
static spinlock_t g_bo_lock = SPINLOCK_INIT;

static inline uint32_t make_id(int slot, uint32_t gen)
{
    return ((gen & 0xffffffu) << 8) | ((uint32_t)slot & 0xffu);
}

static int resolve_buf_locked(uint32_t id)
{
    int slot = (int)(id & 0xffu);
    uint32_t gen = (id >> 8) & 0xffffffu;
    /* Strict generation validation: zero generation is always rejected */
    if (gen == 0 || slot < 0 || slot >= BUF_SLOTS || !g_bufs[slot].used) return -ENOENT;
    if ((g_bufs[slot].gen & 0xffffffu) != gen) return -ENOENT;
    return slot;
}

static int resolve_handle_locked(uint32_t handle)
{
    int s = (int)(handle & 0xffu);
    uint32_t g = (handle >> 8) & 0xffffffu;
    if (g == 0 || s < 0 || s >= HANDLE_SLOTS || !g_handles[s].used) return -ENOENT;
    if ((g_handles[s].gen & 0xffffffu) != g) return -ENOENT;
    return s;
}

void dyad_buf_init(void)
{
    memset(g_bufs, 0, sizeof(g_bufs));
    memset(g_tiers, 0, sizeof(g_tiers));
    memset(g_handles, 0, sizeof(g_handles));
    memset(g_pcpu_bins, 0, sizeof(g_pcpu_bins));
    g_buf_gen = 1;
    g_h_gen = 1;
    g_promotes = 0;
    g_demotes = 0;
    g_emg_pool = NULL;
    g_emg_size = 0;
    g_emg_in_use = false;
}

static int buf_insert(void *ptr, size_t len, int pid, int rg, enum dyad_buf_dir dir,
                      bool owned_alloc, bool zero_copy, uint32_t *id_out)
{
    if (!ptr || !len || (uintptr_t)ptr > UINTPTR_MAX - len) return -EINVAL;
    uint32_t f = spin_lock_irqsave(&g_bo_lock);
    for (int i = 0; i < BUF_SLOTS; i++) {
        if (!g_bufs[i].used) {
            uint32_t g = g_buf_gen++;
            if ((g_buf_gen & 0xffffffu) == 0) g_buf_gen = 1;
            g_bufs[i].gen = g;
            g_bufs[i].ptr = ptr;
            g_bufs[i].len = len;
            g_bufs[i].owner_pid = (int16_t)pid;
            g_bufs[i].owner_rg = (int8_t)rg;
            g_bufs[i].dir = (uint8_t)dir;
            g_bufs[i].refs = 1;
            g_bufs[i].pins = 0;
            g_bufs[i].used = 1;
            g_bufs[i].owned_alloc = owned_alloc ? 1u : 0u;
            g_bufs[i].zero_copy = zero_copy ? 1u : 0u;
            g_bufs[i].free_pending = 0u;
            if (id_out) *id_out = make_id(i, g);
            spin_unlock_irqrestore(&g_bo_lock, f);
            return 0;
        }
    }
    spin_unlock_irqrestore(&g_bo_lock, f);
    return -ENOSPC;
}

int dyad_buf_alloc(size_t len, uint32_t mem_flags, int pid, int rg,
                   enum dyad_buf_dir dir, uint32_t *id_out, void **ptr_out)
{
    if (!len || len > INT32_MAX) return -EINVAL;
#ifndef HOST_TEST
    if (!rgroup_reserve_mem(rg, len)) return -ENOMEM;
#endif
    void *p = kmalloc(len, mem_flags);
    int r = p ? buf_insert(p, len, pid, rg, dir, true, true, id_out) : -ENOMEM;
    if (r < 0) {
        kfree(p);
#ifndef HOST_TEST
        rgroup_charge_mem(rg, -(ssize_t)len);
#endif
        return r;
    }
    if (ptr_out) *ptr_out = p;
    return 0;
}

int dyad_buf_wrap(void *ptr, size_t len, int pid, int rg,
                  enum dyad_buf_dir dir, bool zero_copy, uint32_t *id_out)
{
    return buf_insert(ptr, len, pid, rg, dir, false, zero_copy, id_out);
}

int dyad_buf_ref(uint32_t id)
{
    uint32_t f = spin_lock_irqsave(&g_bo_lock);
    int s = resolve_buf_locked(id);
    if (s < 0) { spin_unlock_irqrestore(&g_bo_lock, f); return s; }
    if (g_bufs[s].refs == UINT16_MAX) { spin_unlock_irqrestore(&g_bo_lock, f); return -EOVERFLOW; }
    g_bufs[s].refs++;
    spin_unlock_irqrestore(&g_bo_lock, f);
    return 0;
}

int dyad_buf_pin(uint32_t id)
{
    uint32_t f = spin_lock_irqsave(&g_bo_lock);
    int s = resolve_buf_locked(id);
    if (s < 0) { spin_unlock_irqrestore(&g_bo_lock, f); return s; }
    if (g_bufs[s].pins == UINT16_MAX) { spin_unlock_irqrestore(&g_bo_lock, f); return -EOVERFLOW; }
    void *ptr = g_bufs[s].ptr;
    size_t len = g_bufs[s].len;
    g_bufs[s].pins++;
    spin_unlock_irqrestore(&g_bo_lock, f);
#ifndef HOST_TEST
    int r = mm_pin_dma(ptr, len);
    if (r < 0) {
        void *free_ptr = NULL;
        size_t free_len = 0;
        int free_rg = 0;
        f = spin_lock_irqsave(&g_bo_lock);
        if (resolve_buf_locked(id) == s && g_bufs[s].pins > 0) {
            g_bufs[s].pins--;
            if (g_bufs[s].pins == 0 && g_bufs[s].refs == 0 && g_bufs[s].free_pending) {
                if (g_bufs[s].owned_alloc) {
                    free_ptr = g_bufs[s].ptr;
                    free_len = g_bufs[s].len;
                    free_rg = g_bufs[s].owner_rg;
                }
                g_bufs[s].used = 0;
                g_bufs[s].ptr = NULL;
                g_bufs[s].len = 0;
                g_bufs[s].free_pending = 0;
            }
        }
        spin_unlock_irqrestore(&g_bo_lock, f);
        if (free_ptr) {
            kfree(free_ptr);
            if (free_len > 0) rgroup_charge_mem(free_rg, -(ssize_t)free_len);
        }
        return r;
    }
#else
    (void)ptr; (void)len;
#endif
    return 0;
}

int dyad_buf_unpin(uint32_t id)
{
    void *free_ptr = NULL;
    void *unpin_ptr = NULL;
    size_t free_len = 0;
    int free_rg = 0;
    uint32_t f = spin_lock_irqsave(&g_bo_lock);
    int s = resolve_buf_locked(id);
    if (s < 0 || g_bufs[s].pins == 0) {
        spin_unlock_irqrestore(&g_bo_lock, f);
        return s < 0 ? s : -EINVAL;
    }
    unpin_ptr = g_bufs[s].ptr;
    g_bufs[s].pins--;
    if (g_bufs[s].pins == 0 && g_bufs[s].refs == 0 && g_bufs[s].free_pending) {
        if (g_bufs[s].owned_alloc) {
            free_ptr = g_bufs[s].ptr;
            free_len = g_bufs[s].len;
            free_rg = g_bufs[s].owner_rg;
        }
        g_bufs[s].used = 0;
        g_bufs[s].ptr = NULL;
        g_bufs[s].free_pending = 0;
    }
    spin_unlock_irqrestore(&g_bo_lock, f);
#ifndef HOST_TEST
    if (unpin_ptr) (void)mm_unpin_dma(unpin_ptr);
    if (free_ptr) rgroup_charge_mem(free_rg, -(ssize_t)free_len);
#else
    (void)unpin_ptr; (void)free_len; (void)free_rg;
#endif
    if (free_ptr) kfree(free_ptr);
    return 0;
}

int dyad_buf_unref(uint32_t id)
{
    void *free_ptr = NULL;
    size_t free_len = 0;
    int free_rg = 0;
    uint32_t f = spin_lock_irqsave(&g_bo_lock);
    int s = resolve_buf_locked(id);
    if (s < 0) { spin_unlock_irqrestore(&g_bo_lock, f); return s; }
    if (g_bufs[s].refs == 0) { spin_unlock_irqrestore(&g_bo_lock, f); return -EINVAL; }
    g_bufs[s].refs--;
    if (g_bufs[s].refs == 0) {
        if (g_bufs[s].pins > 0) {
            g_bufs[s].free_pending = 1u;
        } else {
            if (g_bufs[s].owned_alloc) {
                free_ptr = g_bufs[s].ptr;
                free_len = g_bufs[s].len;
                free_rg = g_bufs[s].owner_rg;
            }
            g_bufs[s].used = 0;
            g_bufs[s].ptr = NULL;
        }
    }
    spin_unlock_irqrestore(&g_bo_lock, f);
#ifndef HOST_TEST
    if (free_ptr) rgroup_charge_mem(free_rg, -(ssize_t)free_len);
#else
    (void)free_len; (void)free_rg;
#endif
    if (free_ptr) kfree(free_ptr);
    return 0;
}

int dyad_buf_transfer_owner(uint32_t id, int new_pid, int new_rg)
{
    uint32_t f = spin_lock_irqsave(&g_bo_lock);
    int s = resolve_buf_locked(id);
    if (s < 0) { spin_unlock_irqrestore(&g_bo_lock, f); return s; }
    int old_rg = g_bufs[s].owner_rg;
    size_t len = g_bufs[s].len;
    bool owned = g_bufs[s].owned_alloc != 0;
#ifndef HOST_TEST
    if (owned && new_rg != old_rg && !rgroup_move_mem(old_rg, new_rg, len)) {
        spin_unlock_irqrestore(&g_bo_lock, f);
        return -ENOMEM;
    }
#else
    (void)old_rg; (void)len; (void)owned;
#endif
    g_bufs[s].owner_pid = (int16_t)new_pid;
    g_bufs[s].owner_rg = (int8_t)new_rg;
    spin_unlock_irqrestore(&g_bo_lock, f);
    return 0;
}

int dyad_buf_get_info(uint32_t id, struct dyad_buf_info *out)
{
    if (!out) return -EINVAL;
    uint32_t f = spin_lock_irqsave(&g_bo_lock);
    int s = resolve_buf_locked(id);
    if (s < 0) { spin_unlock_irqrestore(&g_bo_lock, f); return s; }
    out->id = make_id(s, g_bufs[s].gen);
    out->ptr = g_bufs[s].ptr;
    out->len = g_bufs[s].len;
    out->owner_pid = g_bufs[s].owner_pid;
    out->owner_rg = g_bufs[s].owner_rg;
    out->dir = g_bufs[s].dir;
    out->refs = g_bufs[s].refs;
    out->pins = g_bufs[s].pins;
    out->owned_alloc = g_bufs[s].owned_alloc != 0;
    out->zero_copy = g_bufs[s].zero_copy != 0;
    spin_unlock_irqrestore(&g_bo_lock, f);
    return 0;
}

static int release_matching(bool by_pid, int target)
{
    int released = 0;
    for (int i = 0; i < BUF_SLOTS; i++) {
        uint32_t id = 0;
        uint32_t f = spin_lock_irqsave(&g_bo_lock);
        if (g_bufs[i].used && g_bufs[i].refs > 0 &&
            (by_pid ? (g_bufs[i].owner_pid == target) : (g_bufs[i].owner_rg == target)))
            id = make_id(i, g_bufs[i].gen);
        spin_unlock_irqrestore(&g_bo_lock, f);
        if (id && dyad_buf_unref(id) == 0) released++;
    }
    return released;
}

int dyad_buf_release_pid(int pid) { return release_matching(true, pid); }
int dyad_buf_release_rgroup(int rg) { return release_matching(false, rg); }

uint32_t dyad_buf_active_count(void)
{
    uint32_t c = 0;
    uint32_t f = spin_lock_irqsave(&g_bo_lock);
    for (int i = 0; i < BUF_SLOTS; i++) if (g_bufs[i].used) c++;
    spin_unlock_irqrestore(&g_bo_lock, f);
    return c;
}

/* ---- Automatic Memory Tiering (physical migration for relocatable handles) ---- */
int mm_tier_track(void *ptr, size_t len, bool is_sram)
{
    if (!ptr || !len) return -EINVAL;
    uint32_t f = spin_lock_irqsave(&g_bo_lock);
    for (int i = 0; i < TIER_SLOTS; i++) {
        if (!g_tiers[i].used) {
            g_tiers[i].ptr = ptr;
            g_tiers[i].handle = 0u;
            g_tiers[i].len = len;
            g_tiers[i].hits = 1;
            g_tiers[i].used = 1;
            g_tiers[i].in_sram = is_sram ? 1u : 0u;
            g_tiers[i].relocatable = 0u; /* raw pointers cannot safely relocate */
            spin_unlock_irqrestore(&g_bo_lock, f);
            return i;
        }
    }
    spin_unlock_irqrestore(&g_bo_lock, f);
    return -ENOSPC;
}

int mm_tier_track_handle(uint32_t handle, bool is_sram)
{
    uint32_t f = spin_lock_irqsave(&g_bo_lock);
    int hs = resolve_handle_locked(handle);
    if (hs < 0) { spin_unlock_irqrestore(&g_bo_lock, f); return hs; }
    for (int i = 0; i < TIER_SLOTS; i++) {
        if (!g_tiers[i].used) {
            g_tiers[i].ptr = g_handles[hs].ptr;
            g_tiers[i].handle = handle;
            g_tiers[i].len = g_handles[hs].len;
            g_tiers[i].hits = 1;
            g_tiers[i].used = 1;
            g_tiers[i].in_sram = is_sram ? 1u : 0u;
            g_tiers[i].relocatable = 1u;
            spin_unlock_irqrestore(&g_bo_lock, f);
            return i;
        }
    }
    spin_unlock_irqrestore(&g_bo_lock, f);
    return -ENOSPC;
}

void mm_tier_touch(void *ptr)
{
    if (!ptr) return;
    uint32_t f = spin_lock_irqsave(&g_bo_lock);
    for (int i = 0; i < TIER_SLOTS; i++) {
        if (g_tiers[i].used && g_tiers[i].ptr == ptr) {
            if (g_tiers[i].hits < UINT32_MAX) g_tiers[i].hits++;
            break;
        }
    }
    spin_unlock_irqrestore(&g_bo_lock, f);
}

void mm_tier_touch_handle(uint32_t handle)
{
    if (!handle) return;
    uint32_t f = spin_lock_irqsave(&g_bo_lock);
    for (int i = 0; i < TIER_SLOTS; i++) {
        if (g_tiers[i].used && g_tiers[i].handle == handle) {
            if (g_tiers[i].hits < UINT32_MAX) g_tiers[i].hits++;
            break;
        }
    }
    spin_unlock_irqrestore(&g_bo_lock, f);
}

void mm_tier_untrack(void *ptr)
{
    if (!ptr) return;
    uint32_t f = spin_lock_irqsave(&g_bo_lock);
    for (int i = 0; i < TIER_SLOTS; i++) {
        if (g_tiers[i].used && g_tiers[i].ptr == ptr) {
            g_tiers[i].used = 0;
            g_tiers[i].ptr = NULL;
            g_tiers[i].handle = 0;
            break;
        }
    }
    spin_unlock_irqrestore(&g_bo_lock, f);
}

void mm_tier_untrack_handle(uint32_t handle)
{
    if (!handle) return;
    uint32_t f = spin_lock_irqsave(&g_bo_lock);
    for (int i = 0; i < TIER_SLOTS; i++) {
        if (g_tiers[i].used && g_tiers[i].handle == handle) {
            g_tiers[i].used = 0;
            g_tiers[i].ptr = NULL;
            g_tiers[i].handle = 0;
            break;
        }
    }
    spin_unlock_irqrestore(&g_bo_lock, f);
}

static int handle_relocate_to(uint32_t handle, uint32_t target_flags, void **new_ptr_out)
{
    void *oldp = NULL;
    size_t len = 0;
    uint32_t f = spin_lock_irqsave(&g_bo_lock);
    int s = resolve_handle_locked(handle);
    if (s < 0) { spin_unlock_irqrestore(&g_bo_lock, f); return s; }
    if (g_handles[s].borrows > 0 || g_handles[s].relocating) {
        spin_unlock_irqrestore(&g_bo_lock, f);
        return -EBUSY;
    }
    oldp = g_handles[s].ptr;
    len = g_handles[s].len;
    g_handles[s].relocating = 1u;
    spin_unlock_irqrestore(&g_bo_lock, f);

#ifndef HOST_TEST
    if (mm_is_pinned_range(oldp, len)) {
        f = spin_lock_irqsave(&g_bo_lock);
        g_handles[s].relocating = 0u;
        spin_unlock_irqrestore(&g_bo_lock, f);
        return -EBUSY;
    }
#endif
    void *newp = kmalloc(len, target_flags);
    if (!newp) {
        f = spin_lock_irqsave(&g_bo_lock);
        g_handles[s].relocating = 0u;
        spin_unlock_irqrestore(&g_bo_lock, f);
        return -ENOMEM;
    }
    memcpy(newp, oldp, len);
    f = spin_lock_irqsave(&g_bo_lock);
    if (g_handles[s].used && g_handles[s].ptr == oldp) {
        g_handles[s].ptr = newp;
        g_handles[s].relocating = 0u;
        if (new_ptr_out) *new_ptr_out = newp;
        spin_unlock_irqrestore(&g_bo_lock, f);
        kfree(oldp);
        return 0;
    }
    g_handles[s].relocating = 0u;
    spin_unlock_irqrestore(&g_bo_lock, f);
    kfree(newp);
    return -EAGAIN;
}

static bool ptr_is_in_sram(const void *p)
{
#ifndef HOST_TEST
    uintptr_t a = (uintptr_t)p;
    return (a >= 0x3fc88000u && a < 0x3fe00000u);
#else
    (void)p;
    return true;
#endif
}

int mm_tier_step(uint32_t hot_thresh, uint32_t cold_thresh)
{
    int moved = 0;
    int attempts = 0;
    size_t moved_bytes = 0u;
    const int max_moves_per_step = 2;
    const int max_attempts_per_step = 4;
    const size_t max_bytes_per_step = 4096u;
    const ktime_t cooldown_us = 500000; /* 500 ms */
    ktime_t now = ktime_get_us();
    /* Enforce minimum hysteresis gap to prevent thrashing */
    if (hot_thresh < cold_thresh * 2u + 2u) hot_thresh = cold_thresh * 2u + 2u;
    for (int i = 0; i < TIER_SLOTS && moved < max_moves_per_step &&
                    attempts < max_attempts_per_step && moved_bytes < max_bytes_per_step; i++) {
        uint32_t handle = 0;
        size_t obj_len = 0u;
        bool want_promote = false, want_demote = false;
        uint32_t f = spin_lock_irqsave(&g_bo_lock);
        if (g_tiers[i].used && g_tiers[i].relocatable && g_tiers[i].handle != 0) {
            bool cooled = (g_tiers[i].last_move_us == 0) || (now - g_tiers[i].last_move_us >= cooldown_us);
            obj_len = g_tiers[i].len;
            bool fits_budget = (obj_len <= max_bytes_per_step) && (moved_bytes <= max_bytes_per_step - obj_len);
            if (cooled && fits_budget && !g_tiers[i].in_sram && g_tiers[i].hits >= hot_thresh) {
#ifndef HOST_TEST
                bool sram_room = (heap_free_bytes(MEM_INTERNAL) >= obj_len + 8192u);
#else
                bool sram_room = true;
#endif
                if (sram_room) {
                    want_promote = true;
                    handle = g_tiers[i].handle;
                }
            } else if (cooled && fits_budget && g_tiers[i].in_sram && g_tiers[i].hits <= cold_thresh) {
                want_demote = true;
                handle = g_tiers[i].handle;
            }
            g_tiers[i].hits >>= 1;
        } else if (g_tiers[i].used) {
            g_tiers[i].hits >>= 1;
        }
        spin_unlock_irqrestore(&g_bo_lock, f);

        if (!want_promote && !want_demote) continue;
        attempts++;
        uint32_t zflags = want_promote ? MEM_INTERNAL : (MEM_PSRAM | MEM_KERNEL);
        void *np = NULL;
        int rr = handle_relocate_to(handle, zflags, &np);
        if (rr < 0 || !np) {
            f = spin_lock_irqsave(&g_bo_lock);
            if (g_tiers[i].used && g_tiers[i].handle == handle)
                g_tiers[i].last_move_us = now; /* cooldown failed migrations too */
            g_tier_failures++;
            spin_unlock_irqrestore(&g_bo_lock, f);
            continue;
        }
        /* Verify ACTUAL physical allocation zone instead of assuming requested target */
        bool actual_sram = want_promote ? true : false;
#ifndef HOST_TEST
        actual_sram = ptr_is_in_sram(np);
#else
        (void)ptr_is_in_sram;
#endif
        if (want_demote && actual_sram) {
            /* Do not falsely report SRAM object as demoted to PSRAM; count attempt against cap */
            f = spin_lock_irqsave(&g_bo_lock);
            if (g_tiers[i].used && g_tiers[i].handle == handle) {
                g_tiers[i].ptr = np;
                g_tiers[i].in_sram = 1u;
                g_tiers[i].last_move_us = now;
                g_tier_failures++;
            }
            spin_unlock_irqrestore(&g_bo_lock, f);
            continue;
        }
        f = spin_lock_irqsave(&g_bo_lock);
        if (g_tiers[i].used && g_tiers[i].handle == handle) {
            g_tiers[i].in_sram = actual_sram ? 1u : 0u;
            g_tiers[i].ptr = np;
            g_tiers[i].last_move_us = now;
            if (want_promote && actual_sram) { g_promotes++; moved++; moved_bytes += obj_len; }
            else if (want_demote && !actual_sram) { g_demotes++; moved++; moved_bytes += obj_len; }
        }
        spin_unlock_irqrestore(&g_bo_lock, f);
    }
    return moved;
}

void mm_tier_stats(uint32_t *promotions, uint32_t *demotions, uint32_t *tracked)
{
    uint32_t t = 0;
    uint32_t f = spin_lock_irqsave(&g_bo_lock);
    for (int i = 0; i < TIER_SLOTS; i++) if (g_tiers[i].used) t++;
    if (promotions) *promotions = g_promotes;
    if (demotions) *demotions = g_demotes;
    if (tracked) *tracked = t;
    spin_unlock_irqrestore(&g_bo_lock, f);
}

/* ---- Per-core Small-Object Slab Cache ---- */
static int pcpu_bin(size_t sz)
{
    if (sz <= 16u) return 0;
    if (sz <= 32u) return 1;
    if (sz <= 64u) return 2;
    if (sz <= 128u) return 3;
    return -1;
}

void *mm_pcpu_slab_alloc(size_t sz)
{
    int b = pcpu_bin(sz);
    int c = cpu_id();
    if (b >= 0 && c >= 0 && c < CONFIG_MAX_CORES) {
        uint32_t f = spin_lock_irqsave(&g_bo_lock);
        void *p = g_pcpu_bins[c][b];
        if (p) {
            g_pcpu_bins[c][b] = *(void **)p;
            spin_unlock_irqrestore(&g_bo_lock, f);
            return p;
        }
        spin_unlock_irqrestore(&g_bo_lock, f);
    }
    return kmalloc(sz < sizeof(void *) ? sizeof(void *) : sz, MEM_INTERNAL);
}

void mm_pcpu_slab_free(void *ptr, size_t sz)
{
    if (!ptr) return;
    int b = pcpu_bin(sz);
    int c = cpu_id();
    if (b >= 0 && c >= 0 && c < CONFIG_MAX_CORES) {
        uint32_t f = spin_lock_irqsave(&g_bo_lock);
        *(void **)ptr = g_pcpu_bins[c][b];
        g_pcpu_bins[c][b] = ptr;
        spin_unlock_irqrestore(&g_bo_lock, f);
        return;
    }
    kfree(ptr);
}

void mm_pcpu_slab_trim(void)
{
    for (int c = 0; c < CONFIG_MAX_CORES; c++) {
        for (int b = 0; b < PCPU_BIN_MAX; b++) {
            void *list = NULL;
            uint32_t f = spin_lock_irqsave(&g_bo_lock);
            list = g_pcpu_bins[c][b];
            g_pcpu_bins[c][b] = NULL;
            spin_unlock_irqrestore(&g_bo_lock, f);
            while (list) {
                void *next = *(void **)list;
                kfree(list);
                list = next;
            }
        }
    }
}

/* ---- Emergency Reserve, Borrow-Safe Relocatable Handles & Group-Aware OOM ---- */
int mm_emergency_init(size_t bytes)
{
    if (g_emg_pool) return 0;
    void *p = kmalloc(bytes, MEM_INTERNAL);
    if (!p) return -ENOMEM;
    g_emg_pool = p;
    g_emg_size = bytes;
    g_emg_in_use = false;
    return 0;
}

void *mm_emergency_alloc(size_t bytes)
{
    uint32_t f = spin_lock_irqsave(&g_bo_lock);
    if (!g_emg_pool || g_emg_in_use || bytes > g_emg_size) {
        spin_unlock_irqrestore(&g_bo_lock, f);
        return NULL;
    }
    g_emg_in_use = true;
    void *p = g_emg_pool;
    spin_unlock_irqrestore(&g_bo_lock, f);
    return p;
}

void mm_emergency_release(void *ptr)
{
    uint32_t f = spin_lock_irqsave(&g_bo_lock);
    if (ptr && ptr == g_emg_pool) g_emg_in_use = false;
    spin_unlock_irqrestore(&g_bo_lock, f);
}

int mm_handle_alloc_flags(size_t len, uint32_t mem_flags, uint32_t *handle_out)
{
    if (!len || !handle_out) return -EINVAL;
    void *p = kmalloc(len, mem_flags);
    if (!p) return -ENOMEM;
    uint32_t f = spin_lock_irqsave(&g_bo_lock);
    for (int i = 0; i < HANDLE_SLOTS; i++) {
        if (!g_handles[i].used) {
            uint32_t g = g_h_gen++;
            if ((g_h_gen & 0xffffffu) == 0) g_h_gen = 1;
            g_handles[i].ptr = p;
            g_handles[i].len = len;
            g_handles[i].gen = g;
            g_handles[i].borrows = 0;
            g_handles[i].relocating = 0;
            g_handles[i].used = 1;
            *handle_out = make_id(i, g);
            spin_unlock_irqrestore(&g_bo_lock, f);
            return 0;
        }
    }
    spin_unlock_irqrestore(&g_bo_lock, f);
    kfree(p);
    return -ENOSPC;
}

int mm_handle_alloc(size_t len, uint32_t *handle_out)
{
    return mm_handle_alloc_flags(len, MEM_KERNEL, handle_out);
}

void *mm_handle_deref(uint32_t handle)
{
    uint32_t f = spin_lock_irqsave(&g_bo_lock);
    int s = resolve_handle_locked(handle);
    void *p = (s >= 0) ? g_handles[s].ptr : NULL;
    spin_unlock_irqrestore(&g_bo_lock, f);
    return p;
}

void *mm_handle_acquire(uint32_t handle)
{
    uint32_t f = spin_lock_irqsave(&g_bo_lock);
    int s = resolve_handle_locked(handle);
    if (s < 0 || g_handles[s].relocating || g_handles[s].borrows == UINT16_MAX) {
        spin_unlock_irqrestore(&g_bo_lock, f);
        return NULL;
    }
    g_handles[s].borrows++;
    void *p = g_handles[s].ptr;
    spin_unlock_irqrestore(&g_bo_lock, f);
    return p;
}

int mm_handle_release(uint32_t handle)
{
    uint32_t f = spin_lock_irqsave(&g_bo_lock);
    int s = resolve_handle_locked(handle);
    if (s < 0 || g_handles[s].borrows == 0) {
        spin_unlock_irqrestore(&g_bo_lock, f);
        return s < 0 ? s : -EINVAL;
    }
    g_handles[s].borrows--;
    spin_unlock_irqrestore(&g_bo_lock, f);
    return 0;
}

int mm_handle_free(uint32_t handle)
{
    void *p = NULL;
    uint32_t f = spin_lock_irqsave(&g_bo_lock);
    int s = resolve_handle_locked(handle);
    if (s < 0) { spin_unlock_irqrestore(&g_bo_lock, f); return s; }
    if (g_handles[s].borrows > 0 || g_handles[s].relocating) {
        spin_unlock_irqrestore(&g_bo_lock, f);
        return -EBUSY;
    }
    p = g_handles[s].ptr;
    g_handles[s].ptr = NULL;
    g_handles[s].len = 0;
    g_handles[s].used = 0;
    spin_unlock_irqrestore(&g_bo_lock, f);
    mm_tier_untrack_handle(handle);
    if (p) kfree(p);
    return 0;
}

int mm_handle_compact(void)
{
    int compacted = 0;
    for (int i = 0; i < HANDLE_SLOTS; i++) {
        uint32_t h = 0;
        uint32_t f = spin_lock_irqsave(&g_bo_lock);
        if (g_handles[i].used && g_handles[i].borrows == 0 && !g_handles[i].relocating)
            h = make_id(i, g_handles[i].gen);
        spin_unlock_irqrestore(&g_bo_lock, f);
        if (!h) continue;
        void *np = NULL;
        if (handle_relocate_to(h, MEM_KERNEL, &np) == 0) {
            f = spin_lock_irqsave(&g_bo_lock);
            for (int t = 0; t < TIER_SLOTS; t++) {
                if (g_tiers[t].used && g_tiers[t].handle == h) {
                    g_tiers[t].ptr = np;
#ifndef HOST_TEST
                    g_tiers[t].in_sram = ptr_is_in_sram(np) ? 1u : 0u;
#endif
                    break;
                }
            }
            spin_unlock_irqrestore(&g_bo_lock, f);
            compacted++;
        }
    }
    return compacted;
}

int mm_oom_pick_victim(const int *pids, const int *rgs, const size_t *bytes, int count)
{
    if (!pids || !bytes || count <= 0) return -ENOENT;
    int best_idx = -1;
    size_t best_score = 0;
    for (int i = 0; i < count; i++) {
        if (pids[i] <= 0) continue; /* never kill kernel PID 0 */
        size_t score = bytes[i];
        if (rgs && rgs[i] > 0) score += 1024u;
        if (score > best_score) {
            best_score = score;
            best_idx = i;
        }
    }
    return best_idx >= 0 ? pids[best_idx] : -ENOENT;
}
