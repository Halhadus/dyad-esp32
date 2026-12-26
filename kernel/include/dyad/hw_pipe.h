/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Hardware-oriented synchronization, zero-fragmentation memory primitives, scatter-gather
 * double-segment ring buffer, buffer ownership state machine, cancellation tokens,
 * and real-time multi-stage hardware pipeline executor. Zero static BSS overhead. */
#ifndef DYAD_HW_PIPE_H
#define DYAD_HW_PIPE_H

#include <dyad/kernel.h>

/* ---- 1. Timeline Fence & Wait-Any / Wait-All ---- */
struct dyad_fence {
    volatile uint32_t seq;
    uint32_t          target;
    volatile int32_t  status;
};
void fence_init(struct dyad_fence *f, uint32_t target);
void fence_signal(struct dyad_fence *f, uint32_t val, int32_t status);
bool fence_is_signaled(const struct dyad_fence *f);
int  fence_wait_any(struct dyad_fence *const *list, int count, ktime_t timeout_us, int *idx_out);
int  fence_wait_all(struct dyad_fence *const *list, int count, ktime_t timeout_us);

/* ---- 2. Seqlock: provided by <dyad/sync.h> (struct seqlock) ---- */

/* ---- 3. Cancellation Token ---- */
struct dyad_cancel_tok {
    volatile uint32_t canceled;
};
void ctok_init(struct dyad_cancel_tok *t);
void ctok_cancel(struct dyad_cancel_tok *t);
bool ctok_is_canceled(const struct dyad_cancel_tok *t);

/* ---- 4. Memory Ownership State Machine & Slice Bounds ---- */
enum dyad_own_state {
    OWN_CPU = 0,
    OWN_DEV,
    OWN_SHARED_READ,
    OWN_DMA_INFLIGHT,
    OWN_RECLAIMABLE,
};
bool own_transition_valid(enum dyad_own_state from, enum dyad_own_state to);
int  mem_slice_check(size_t parent_len, size_t offset, size_t slice_len);

/* ---- 5. Two-Segment Scatter-Gather SPSC Ring (ESP32-S3 double-map alternative) ---- */
struct dyad_sg_seg {
    uint8_t *ptr;
    size_t   len;
};

struct dyad_spsc_ring {
    uint8_t *buf;
    size_t   cap;
    size_t   head;
    size_t   tail;
    size_t   hi_wm;
    size_t   lo_wm;
};

int    spsc_ring_init(struct dyad_spsc_ring *r, uint8_t *buf, size_t cap, size_t lo_wm, size_t hi_wm);
size_t spsc_ring_avail(const struct dyad_spsc_ring *r);
size_t spsc_ring_space(const struct dyad_spsc_ring *r);
int    spsc_ring_get_write_segs(const struct dyad_spsc_ring *r, size_t want, struct dyad_sg_seg segs[2]);
int    spsc_ring_commit_write(struct dyad_spsc_ring *r, size_t n);
int    spsc_ring_get_read_segs(const struct dyad_spsc_ring *r, size_t want, struct dyad_sg_seg segs[2]);
int    spsc_ring_commit_read(struct dyad_spsc_ring *r, size_t n);
bool   spsc_ring_above_hi(const struct dyad_spsc_ring *r);
bool   spsc_ring_below_lo(const struct dyad_spsc_ring *r);

/* ---- 6. Application Memory Arena & O(1) Fixed-Size RT Pool ---- */
struct dyad_arena {
    uint8_t *base;
    size_t   cap;
    size_t   off;
};
int   arena_init(struct dyad_arena *a, void *buf, size_t cap);
void *arena_alloc(struct dyad_arena *a, size_t size, size_t align);
void  arena_reset(struct dyad_arena *a);

struct dyad_rt_pool {
    uint8_t *base;
    uint32_t obj_size;
    uint32_t count;
    uint32_t free_mask; /* up to 32 O(1) fixed-size objects */
};
int   rt_pool_init(struct dyad_rt_pool *p, void *buf, uint32_t obj_size, uint32_t count);
void *rt_pool_alloc(struct dyad_rt_pool *p);
int   rt_pool_free(struct dyad_rt_pool *p, void *ptr);

/* ---- 7. Multi-Stage Real-Time Hardware Pipeline ---- */
#define HW_PIPE_MAX_STAGES 8

enum hw_pipe_state {
    PIPE_IDLE = 0,
    PIPE_RUNNING,
    PIPE_PAUSED,
    PIPE_CANCELED,
    PIPE_FAILED,
};

typedef int (*hw_pipe_stage_fn_t)(void *ctx, uint64_t cycle_ts_us);

struct hw_pipe_stage {
    hw_pipe_stage_fn_t fn;
    void              *ctx;
    int8_t             dep1;
    int8_t             dep2;
    uint8_t            has_dep2;
    uint8_t            skip_on_err;
    uint32_t           deadline_us;
};

struct hw_pipe_stats {
    uint32_t cycles_ok;
    uint32_t cycles_fail;
    uint32_t missed_deadlines;
    uint32_t last_dur_us;
    uint32_t max_dur_us;
    uint32_t min_dur_us;
};

struct dyad_pipeline {
    struct hw_pipe_stage stages[HW_PIPE_MAX_STAGES];
    uint8_t              count;
    uint8_t              state;
    uint32_t             e2e_deadline_us;
    struct dyad_cancel_tok cancel;
    struct hw_pipe_stats stats;
};

void pipe_init(struct dyad_pipeline *p, uint32_t e2e_deadline_us);
int  pipe_add_stage(struct dyad_pipeline *p, const struct hw_pipe_stage *st);
int  pipe_validate(const struct dyad_pipeline *p);
int  pipe_run_cycle(struct dyad_pipeline *p);
void pipe_pause(struct dyad_pipeline *p);
void pipe_resume(struct dyad_pipeline *p);
void pipe_cancel(struct dyad_pipeline *p);

#endif
