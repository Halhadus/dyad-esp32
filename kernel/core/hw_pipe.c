/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Hardware-oriented sync, streaming ring, RT pool/arena, and multi-stage pipeline runtime. */
#include <dyad/kernel.h>
#include <dyad/hw_pipe.h>
#include <dyad/sync.h>
#include <dyad/time.h>

/* ---- 1. Timeline Fence ---- */
void fence_init(struct dyad_fence *f, uint32_t target)
{
    if (!f) return;
    f->seq = 0u;
    f->target = target ? target : 1u;
    f->status = 0;
}

void fence_signal(struct dyad_fence *f, uint32_t val, int32_t status)
{
    if (!f) return;
    f->status = status;
    __sync_synchronize();
    f->seq = val;
}

bool fence_is_signaled(const struct dyad_fence *f)
{
    if (!f) return false;
    uint32_t seq = __atomic_load_n(&f->seq, __ATOMIC_ACQUIRE);
    uint32_t tgt = __atomic_load_n(&f->target, __ATOMIC_ACQUIRE);
    return (int32_t)(seq - tgt) >= 0;
}

int fence_wait_any(struct dyad_fence *const *list, int count, ktime_t timeout_us, int *idx_out)
{
    if (!list || count <= 0) return -EINVAL;
    ktime_t deadline = ktime_deadline_us(timeout_us);
    for (;;) {
        for (int i = 0; i < count; i++) {
            if (list[i] && fence_is_signaled(list[i])) {
                if (idx_out) *idx_out = i;
                return list[i]->status;
            }
        }
        if (timeout_us <= 0 || ktime_get_us() >= deadline) return -ETIMEDOUT;
        arch_cpu_relax();
    }
}

int fence_wait_all(struct dyad_fence *const *list, int count, ktime_t timeout_us)
{
    if (!list || count <= 0) return -EINVAL;
    ktime_t deadline = ktime_deadline_us(timeout_us);
    for (;;) {
        bool all = true;
        int first_err = 0;
        for (int i = 0; i < count; i++) {
            if (!list[i] || !fence_is_signaled(list[i])) { all = false; break; }
            if (list[i]->status < 0 && first_err == 0) first_err = list[i]->status;
        }
        if (all) return first_err;
        if (timeout_us <= 0 || ktime_get_us() >= deadline) return -ETIMEDOUT;
        arch_cpu_relax();
    }
}

/* ---- 2. Seqlock: provided by <dyad/sync.h> ---- */

/* ---- 3. Cancellation Token ---- */
void ctok_init(struct dyad_cancel_tok *t) { if (t) __atomic_store_n(&t->canceled, 0u, __ATOMIC_RELEASE); }
void ctok_cancel(struct dyad_cancel_tok *t) { if (t) __atomic_store_n(&t->canceled, 1u, __ATOMIC_RELEASE); }
bool ctok_is_canceled(const struct dyad_cancel_tok *t) { return t && __atomic_load_n(&t->canceled, __ATOMIC_ACQUIRE) != 0u; }

/* ---- 4. Ownership State Machine & Slice Check ---- */
bool own_transition_valid(enum dyad_own_state from, enum dyad_own_state to)
{
    if (from == to) return true;
    switch (from) {
    case OWN_CPU:          return to == OWN_DEV || to == OWN_SHARED_READ || to == OWN_DMA_INFLIGHT || to == OWN_RECLAIMABLE;
    case OWN_SHARED_READ:  return to == OWN_CPU || to == OWN_DMA_INFLIGHT;
    case OWN_DEV:          return to == OWN_CPU || to == OWN_DMA_INFLIGHT;
    case OWN_DMA_INFLIGHT: return to == OWN_CPU || to == OWN_DEV;
    case OWN_RECLAIMABLE:  return to == OWN_CPU;
    }
    return false;
}

int mem_slice_check(size_t parent_len, size_t offset, size_t slice_len)
{
    if (slice_len == 0u || offset > parent_len || slice_len > parent_len - offset)
        return -ERANGE;
    return 0;
}

/* ---- 5. Two-Segment Scatter-Gather SPSC Ring ---- */
int spsc_ring_init(struct dyad_spsc_ring *r, uint8_t *buf, size_t cap, size_t lo_wm, size_t hi_wm)
{
    if (!r || !buf || cap < 2u) return -EINVAL;
    if (!hi_wm) hi_wm = cap - 1u;
    if (hi_wm >= cap || lo_wm > hi_wm) return -EINVAL;
    r->buf = buf;
    r->cap = cap;
    r->head = r->tail = 0u;
    r->lo_wm = lo_wm;
    r->hi_wm = hi_wm;
    return 0;
}

size_t spsc_ring_avail(const struct dyad_spsc_ring *r)
{
    if (!r || !r->cap) return 0u;
    size_t head = __atomic_load_n(&r->head, __ATOMIC_ACQUIRE);
    size_t tail = __atomic_load_n(&r->tail, __ATOMIC_ACQUIRE);
    return head >= tail ? head - tail : r->cap - (tail - head);
}

size_t spsc_ring_space(const struct dyad_spsc_ring *r)
{
    if (!r || r->cap < 2u) return 0u;
    return (r->cap - 1u) - spsc_ring_avail(r);
}

int spsc_ring_get_write_segs(const struct dyad_spsc_ring *r, size_t want, struct dyad_sg_seg segs[2])
{
    if (!r || !segs) return -EINVAL;
    size_t sp = spsc_ring_space(r);
    size_t take = want < sp ? want : sp;
    if (take == 0u) return 0;
    size_t tail_room = r->cap - r->head;
    segs[0].ptr = r->buf + r->head;
    if (take <= tail_room) {
        segs[0].len = take;
        segs[1].ptr = NULL;
        segs[1].len = 0u;
        return 1;
    }
    segs[0].len = tail_room;
    segs[1].ptr = r->buf;
    segs[1].len = take - tail_room;
    return 2;
}

int spsc_ring_commit_write(struct dyad_spsc_ring *r, size_t n)
{
    if (!r || n > spsc_ring_space(r)) return -EINVAL;
    if (!n) return 0;
    size_t head = __atomic_load_n(&r->head, __ATOMIC_RELAXED);
    size_t to_end = r->cap - head;
    __atomic_store_n(&r->head, n < to_end ? head + n : n - to_end, __ATOMIC_RELEASE);
    return 0;
}

int spsc_ring_get_read_segs(const struct dyad_spsc_ring *r, size_t want, struct dyad_sg_seg segs[2])
{
    if (!r || !segs) return -EINVAL;
    size_t av = spsc_ring_avail(r);
    size_t take = want < av ? want : av;
    if (take == 0u) return 0;
    size_t tail_room = r->cap - r->tail;
    segs[0].ptr = r->buf + r->tail;
    if (take <= tail_room) {
        segs[0].len = take;
        segs[1].ptr = NULL;
        segs[1].len = 0u;
        return 1;
    }
    segs[0].len = tail_room;
    segs[1].ptr = r->buf;
    segs[1].len = take - tail_room;
    return 2;
}

int spsc_ring_commit_read(struct dyad_spsc_ring *r, size_t n)
{
    if (!r || n > spsc_ring_avail(r)) return -EINVAL;
    if (!n) return 0;
    size_t tail = __atomic_load_n(&r->tail, __ATOMIC_RELAXED);
    size_t to_end = r->cap - tail;
    __atomic_store_n(&r->tail, n < to_end ? tail + n : n - to_end, __ATOMIC_RELEASE);
    return 0;
}

bool spsc_ring_above_hi(const struct dyad_spsc_ring *r) { return r && spsc_ring_avail(r) >= r->hi_wm; }
bool spsc_ring_below_lo(const struct dyad_spsc_ring *r) { return r && spsc_ring_avail(r) <= r->lo_wm; }

/* ---- 6. Arena & O(1) RT Pool ---- */
int arena_init(struct dyad_arena *a, void *buf, size_t cap)
{
    if (!a || !buf || cap == 0u || cap > UINTPTR_MAX - (uintptr_t)buf) return -EINVAL;
    a->base = buf;
    a->cap = cap;
    a->off = 0u;
    return 0;
}

void *arena_alloc(struct dyad_arena *a, size_t size, size_t align)
{
    if (!a || !a->base || size == 0u || a->off > a->cap) return NULL;
    if (align == 0u) align = 4u;
    size_t rem = ((uintptr_t)a->base + a->off) % align;
    size_t pad = rem ? (align - rem) : 0u;
    if (pad > a->cap - a->off || size > a->cap - a->off - pad) return NULL;
    void *p = a->base + a->off + pad;
    a->off += pad + size;
    return p;
}

void arena_reset(struct dyad_arena *a) { if (a) a->off = 0u; }

int rt_pool_init(struct dyad_rt_pool *p, void *buf, uint32_t obj_size, uint32_t count)
{
    if (!p || !buf || obj_size == 0u || count == 0u || count > 32u ||
        obj_size > (UINTPTR_MAX - (uintptr_t)buf) / count) return -EINVAL;
    p->base = buf;
    p->obj_size = obj_size;
    p->count = count;
    p->free_mask = (count == 32u) ? 0xffffffffu : ((1u << count) - 1u);
    return 0;
}

void *rt_pool_alloc(struct dyad_rt_pool *p)
{
    if (!p || !p->free_mask) return NULL;
    int idx = __builtin_ctz(p->free_mask);
    p->free_mask &= ~(1u << (uint32_t)idx);
    return p->base + (size_t)idx * p->obj_size;
}

int rt_pool_free(struct dyad_rt_pool *p, void *ptr)
{
    if (!p || !p->base || !p->obj_size || !ptr || (uintptr_t)ptr < (uintptr_t)p->base)
        return -EINVAL;
    size_t diff = (uintptr_t)ptr - (uintptr_t)p->base;
    if ((diff % p->obj_size) != 0u) return -EINVAL;
    size_t idx = diff / p->obj_size;
    if (idx >= p->count) return -ERANGE;
    if (p->free_mask & (1u << idx)) return -EINVAL; /* double free */
    p->free_mask |= (1u << idx);
    return 0;
}

/* ---- 7. Multi-Stage Real-Time Pipeline ---- */
void pipe_init(struct dyad_pipeline *p, uint32_t e2e_deadline_us)
{
    if (!p) return;
    memset(p, 0, sizeof(*p));
    p->e2e_deadline_us = e2e_deadline_us;
    p->stats.min_dur_us = UINT32_MAX;
    ctok_init(&p->cancel);
}

int pipe_add_stage(struct dyad_pipeline *p, const struct hw_pipe_stage *st)
{
    if (!p || !st || !st->fn || p->count >= HW_PIPE_MAX_STAGES) return -EINVAL;
    int idx = (int)p->count;
    p->stages[idx] = *st;
    p->count++;
    return idx;
}

int pipe_validate(const struct dyad_pipeline *p)
{
    if (!p || p->count == 0u || p->count > HW_PIPE_MAX_STAGES) return -EINVAL;
    for (int i = 0; i < (int)p->count; i++) {
        if (!p->stages[i].fn) return -EINVAL;
        int d1 = p->stages[i].dep1;
        if (d1 >= i || d1 < -1) return -EDEADLK;
        if (p->stages[i].has_dep2) {
            int d2 = p->stages[i].dep2;
            if (d2 >= i || d2 < 0) return -EDEADLK;
        }
    }
    return 0;
}

int pipe_run_cycle(struct dyad_pipeline *p)
{
    int vr = pipe_validate(p);
    if (vr < 0) return vr;
    if (p->state == PIPE_PAUSED) return -EAGAIN;
    if (ctok_is_canceled(&p->cancel)) { p->state = PIPE_CANCELED; return -ECANCELED; }

    p->state = PIPE_RUNNING;
    ktime_t t0 = ktime_get_us();
    int stage_rc[HW_PIPE_MAX_STAGES] = {0};
    int first_err = 0;
    int count = (int)p->count;
    for (int i = 0; i < count; i++) {
        if (ctok_is_canceled(&p->cancel)) {
            p->state = PIPE_CANCELED;
            p->stats.cycles_fail++;
            return -ECANCELED;
        }
        const struct hw_pipe_stage *st = &p->stages[i];
        bool dep_bad = false;
        if (st->dep1 >= 0 && stage_rc[st->dep1] < 0) dep_bad = true;
        if (st->has_dep2 && st->dep2 >= 0 && stage_rc[st->dep2] < 0) dep_bad = true;
        if (dep_bad && !st->skip_on_err) {
            stage_rc[i] = first_err ? first_err : -ECANCELED;
            continue;
        }
        stage_rc[i] = st->fn(st->ctx, (uint64_t)t0);
        if (stage_rc[i] < 0 && first_err == 0) first_err = stage_rc[i];
    }
    ktime_t t1 = ktime_get_us();
    uint32_t dur = (t1 > t0) ? (uint32_t)(t1 - t0) : 0u;
    p->stats.last_dur_us = dur;
    if (dur > p->stats.max_dur_us) p->stats.max_dur_us = dur;
    if (dur < p->stats.min_dur_us) p->stats.min_dur_us = dur;
    if (p->e2e_deadline_us && dur > p->e2e_deadline_us) p->stats.missed_deadlines++;
    if (first_err < 0) {
        p->state = PIPE_FAILED;
        p->stats.cycles_fail++;
        return first_err;
    }
    p->state = PIPE_IDLE;
    p->stats.cycles_ok++;
    return 0;
}

void pipe_pause(struct dyad_pipeline *p)  { if (p) p->state = PIPE_PAUSED; }
void pipe_resume(struct dyad_pipeline *p) { if (p && p->state == PIPE_PAUSED) p->state = PIPE_IDLE; }
void pipe_cancel(struct dyad_pipeline *p) { if (p) { ctok_cancel(&p->cancel); p->state = PIPE_CANCELED; } }

#ifndef HOST_TEST
#include <dyad/dev.h>
#include <dyad/mm.h>
#include <uapi/dyad/ioctl.h>

static int pipe_nop_stage(void *ctx, uint64_t ts_us)
{
    (void)ctx; (void)ts_us;
    return 0;
}

static int pipe_ioctl_locked(uint32_t cmd, void *arg)
{
    if (!arg) return -EINVAL;
    struct dyad_pipe_req *r = arg;
    static struct dyad_pipeline *g_last_pipe = NULL; /* lazy 4 B BSS */
    switch (cmd) {
    case DYAD_PIPE_RUN: {
        if (r->stages == 0u || r->stages > HW_PIPE_MAX_STAGES) return -EINVAL;
        struct dyad_pipeline *p = g_last_pipe;
        if (!p) { p = kzalloc(sizeof(*p), MEM_INTERNAL); if (!p) return -ENOMEM; g_last_pipe = p; }
        pipe_init(p, r->e2e_deadline_us);
        for (uint32_t i = 0; i < r->stages; i++) {
            struct hw_pipe_stage st;
            memset(&st, 0, sizeof(st));
            st.fn = pipe_nop_stage;
            st.dep1 = (i == 0u) ? -1 : (int8_t)(i - 1u);
            st.dep2 = -1;
            int ar = pipe_add_stage(p, &st);
            if (ar < 0) return ar;
        }
        r->last_rc = pipe_run_cycle(p);
        r->cycles_ok = p->stats.cycles_ok;
        r->cycles_fail = p->stats.cycles_fail;
        r->last_dur_us = p->stats.last_dur_us;
        r->missed_deadlines = p->stats.missed_deadlines;
        return r->last_rc;
    }
    case DYAD_PIPE_STATS: {
        if (!g_last_pipe) { memset(r, 0, sizeof(*r)); return 0; }
        r->cycles_ok = g_last_pipe->stats.cycles_ok;
        r->cycles_fail = g_last_pipe->stats.cycles_fail;
        r->last_dur_us = g_last_pipe->stats.last_dur_us;
        r->missed_deadlines = g_last_pipe->stats.missed_deadlines;
        return 0;
    }
    case DYAD_PIPE_EXT: {
        extern int rt_pipe_crit_path_us(const uint32_t *stage_us, uint32_t count);
        extern int rt_pipe_jitter_update(uint32_t *min_us, uint32_t *max_us, uint32_t *jit_us, uint32_t sample_us);
        struct dyad_pipe_ext_req *e = arg;
        switch (e->op) {
        case 0u: if (g_last_pipe) pipe_pause(g_last_pipe); return 0;
        case 1u: if (g_last_pipe) pipe_resume(g_last_pipe); return 0;
        case 2u: if (g_last_pipe) pipe_cancel(g_last_pipe); return 0;
        case 3u: {
            uint32_t st[2] = { e->arg0, e->arg1 };
            e->out0 = (uint32_t)rt_pipe_crit_path_us(st, 2u);
            return 0;
        }
        case 4u: {
            static struct { uint32_t mn, mx, jt; uint8_t init; } g_jit = { 0xffffffffu, 0u, 0u, 0u };
            if (e->arg1 == 1u) { g_jit.mn = 0xffffffffu; g_jit.mx = 0u; g_jit.jt = 0u; }
            (void)rt_pipe_jitter_update(&g_jit.mn, &g_jit.mx, &g_jit.jt, e->arg0);
            e->out0 = g_jit.mn; e->out1 = g_jit.mx; e->out2 = g_jit.jt;
            return 0;
        }
        case 5u: {
            struct pipe_ring_rt { struct dyad_spsc_ring sr; uint8_t buf[64]; };
            static struct pipe_ring_rt *g_sr = NULL;
            if (!g_sr) {
                g_sr = kzalloc(sizeof(*g_sr), MEM_INTERNAL);
                if (!g_sr) return -ENOMEM;
                if (spsc_ring_init(&g_sr->sr, g_sr->buf, sizeof(g_sr->buf), 16u, 48u) < 0) return -EINVAL;
            }
            uint32_t req = e->arg1 ? e->arg1 : 4u;
            if (e->arg0 == 0u) {
                size_t space = spsc_ring_space(&g_sr->sr);
                spsc_ring_commit_write(&g_sr->sr, MIN(req, space));
            } else if (e->arg0 == 1u) {
                size_t avail = spsc_ring_avail(&g_sr->sr);
                spsc_ring_commit_read(&g_sr->sr, MIN(req, avail));
            }
            e->out0 = (uint32_t)spsc_ring_above_hi(&g_sr->sr);
            e->out1 = (uint32_t)spsc_ring_avail(&g_sr->sr);
            e->out2 = spsc_ring_below_lo(&g_sr->sr) ? 1u : 0u;
            return 0;
        }
        case 6u: {
            struct pipe_sync_rt {
                struct dyad_fence fn;
                struct dyad_cancel_tok ct;
                struct dyad_arena ar;
                struct dyad_rt_pool rp;
                uint8_t abuf[128];
                uint8_t pbuf[64];
            };
            static struct pipe_sync_rt *g_ps = NULL;
            if (!g_ps) {
                g_ps = kzalloc(sizeof(*g_ps), MEM_INTERNAL);
                if (!g_ps) return -ENOMEM;
                fence_init(&g_ps->fn, 1u);
                ctok_init(&g_ps->ct);
                (void)arena_init(&g_ps->ar, g_ps->abuf, sizeof(g_ps->abuf));
                (void)rt_pool_init(&g_ps->rp, g_ps->pbuf, 16u, 4u);
            }
            struct dyad_fence *fa[1] = { &g_ps->fn };
            int fidx = -1;
            if (e->arg0 == 0u) fence_init(&g_ps->fn, e->arg1 ? e->arg1 : 1u);
            else if (e->arg0 == 1u) fence_signal(&g_ps->fn, e->arg1 ? e->arg1 : 1u, 0);
            else if (e->arg0 == 2u) { (void)fence_wait_any(fa, 1, 0, &fidx); (void)fence_wait_all(fa, 1, 0); }
            else if (e->arg0 == 3u) ctok_init(&g_ps->ct);
            else if (e->arg0 == 4u) arena_reset(&g_ps->ar);
            else if (e->arg0 == 5u) (void)rt_pool_free(&g_ps->rp, &g_ps->pbuf[(e->arg1 & 3u) * 16u]);
            e->out0 = fence_is_signaled(&g_ps->fn) ? 1u : 0u;
            e->out1 = ctok_is_canceled(&g_ps->ct) ? 1u : 0u;
            return 0;
        }
        case 7u:
            e->out0 = own_transition_valid((enum dyad_own_state)e->arg0, (enum dyad_own_state)e->arg1) ? 1u : 0u;
            e->out1 = (mem_slice_check(e->arg0, 0u, e->arg1) == 0) ? 1u : 0u;
            return 0;
        default:
            return -EINVAL;
        }
    }
    default:
        return -ENOTTY;
    }
}

static struct mutex pipe_lock;

static int pipe_dev_ioctl(void *priv, struct vfs_file *f, uint32_t cmd, void *arg)
{
    (void)priv; (void)f;
    int rc = mutex_lock_timeout(&pipe_lock, 0);
    if (rc < 0) return rc;
    rc = pipe_ioctl_locked(cmd, arg);
    mutex_unlock(&pipe_lock);
    return rc;
}

static const struct dev_ops pipe_dev_ops = { .ioctl = pipe_dev_ioctl };

static int pipe_dev_init(void)
{
    mutex_init(&pipe_lock);
    return dev_register("pipe", &pipe_dev_ops, NULL, DEV_F_LOCAL_ONLY);
}
driver_initcall(pipe_dev_init);
#endif
