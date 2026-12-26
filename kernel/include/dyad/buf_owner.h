/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef DYAD_BUF_OWNER_H
#define DYAD_BUF_OWNER_H

#include <dyad/kernel.h>

enum dyad_buf_dir {
    DYAD_BUF_NONE     = 0,
    DYAD_BUF_TO_DEV   = 1,
    DYAD_BUF_FROM_DEV = 2,
    DYAD_BUF_BIDIR    = 3,
};

struct dyad_buf_info {
    uint32_t id;
    void    *ptr;
    size_t   len;
    int16_t  owner_pid;
    int8_t   owner_rg;
    uint8_t  dir;
    uint16_t refs;
    uint16_t pins;
    bool     owned_alloc;
    bool     zero_copy;
};

void dyad_buf_init(void);
int  dyad_buf_alloc(size_t len, uint32_t mem_flags, int pid, int rg,
                    enum dyad_buf_dir dir, uint32_t *id_out, void **ptr_out);
int  dyad_buf_wrap(void *ptr, size_t len, int pid, int rg,
                   enum dyad_buf_dir dir, bool zero_copy, uint32_t *id_out);
int  dyad_buf_ref(uint32_t id);
int  dyad_buf_unref(uint32_t id);
int  dyad_buf_pin(uint32_t id);
int  dyad_buf_unpin(uint32_t id);
int  dyad_buf_transfer_owner(uint32_t id, int new_pid, int new_rg);
int  dyad_buf_get_info(uint32_t id, struct dyad_buf_info *out);
int  dyad_buf_release_pid(int pid);
int  dyad_buf_release_rgroup(int rg);
uint32_t dyad_buf_active_count(void);

/* Automatic memory tiering (real SRAM <-> PSRAM migration for relocatable handles) */
int  mm_tier_track(void *ptr, size_t len, bool is_sram);
int  mm_tier_track_handle(uint32_t handle, bool is_sram);
void mm_tier_touch(void *ptr);
void mm_tier_touch_handle(uint32_t handle);
int  mm_tier_step(uint32_t hot_thresh, uint32_t cold_thresh);
void mm_tier_untrack(void *ptr);
void mm_tier_untrack_handle(uint32_t handle);
void mm_tier_stats(uint32_t *promotions, uint32_t *demotions, uint32_t *tracked);

/* Per-core small-object slab cache */
void *mm_pcpu_slab_alloc(size_t sz);
void  mm_pcpu_slab_free(void *ptr, size_t sz);
void  mm_pcpu_slab_trim(void);

/* Emergency reserve, borrow-safe relocatable handles, and group-aware OOM pick */
int   mm_emergency_init(size_t bytes);
void *mm_emergency_alloc(size_t bytes);
void  mm_emergency_release(void *ptr);
int   mm_handle_alloc(size_t len, uint32_t *handle_out);
int   mm_handle_alloc_flags(size_t len, uint32_t mem_flags, uint32_t *handle_out);
void *mm_handle_deref(uint32_t handle);
void *mm_handle_acquire(uint32_t handle);
int   mm_handle_release(uint32_t handle);
int   mm_handle_free(uint32_t handle);
int   mm_handle_compact(void);
int   mm_oom_pick_victim(const int *pids, const int *rgs, const size_t *bytes, int count);

#endif
