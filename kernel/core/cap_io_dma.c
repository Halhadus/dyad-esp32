/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <dyad/kernel.h>
#include <dyad/cap_io_dma.h>

/* ---- §5 DMA ---- */
int dma_chain_build(struct dyad_dma_chain_desc *out, uint32_t cap, const uintptr_t *addrs, const uint32_t *lens, uint32_t n, bool cyclic)
{
    if (!out || !addrs || !lens || n == 0u || n > cap || n > UINT16_MAX) return -EINVAL;
    for (uint32_t i = 0; i < n; i++) {
        if (!addrs[i] || !lens[i] || lens[i] > 4064u) return -EINVAL;
        out[i].addr = addrs[i];
        out[i].len = lens[i];
        out[i].owner = 1u;
        out[i].eof = (i == n - 1u) ? 1u : 0u;
        out[i].next = (i + 1u < n) ? (uint16_t)(i + 1u) : (cyclic ? 0u : 0xffffu);
    }
    return (int)n;
}

int dma_chan_progress(const struct dyad_dma_chan_handle *h, uint32_t *residue_out, uint32_t *descs_out)
{
    if (!h) return -EINVAL;
    if (residue_out) *residue_out = (h->total_bytes >= h->done_bytes) ? (h->total_bytes - h->done_bytes) : 0u;
    if (descs_out) *descs_out = h->done_descs;
    return 0;
}

int dma_chan_admit_deadline(uint32_t bytes, uint32_t bw_kbps, uint32_t queue_wait_us, uint32_t deadline_us)
{
    if (!bw_kbps) return -EINVAL;
    if (queue_wait_us > deadline_us) return -EBUSY;
    uint64_t budget = (uint64_t)(deadline_us - queue_wait_us) * bw_kbps;
    return (uint64_t)bytes * 8000u <= budget ? 0 : -EBUSY;
}

int dma_chan_quarantine(struct dyad_dma_chan_handle *h, bool on)
{
    if (!h) return -EINVAL;
    h->quarantined = on ? 1u : 0u;
    return 0;
}

int dma_chan_pause_resume(struct dyad_dma_chan_handle *h, bool pause)
{
    if (!h || h->quarantined) return -EBUSY;
    h->paused = pause ? 1u : 0u;
    return 0;
}

int dma_cache_batch_ranges(uintptr_t *addrs, size_t *lens, uint32_t *count_io)
{
    if (!addrs || !lens || !count_io || *count_io == 0u) return -EINVAL;
    uint32_t n = *count_io, out = 0u;
    for (uint32_t i = 0; i < n; i++)
        if (lens[i] > UINTPTR_MAX - addrs[i]) return -EOVERFLOW;
    for (uint32_t i = 0; i < n; i++) {
        if (out > 0u && addrs[out - 1u] + lens[out - 1u] == addrs[i]) {
            lens[out - 1u] += lens[i];
        } else {
            addrs[out] = addrs[i];
            lens[out] = lens[i];
            out++;
        }
    }
    *count_io = out;
    return 0;
}

int dma_handoff_buf(struct dyad_dma_chan_handle *src_rx, struct dyad_dma_chan_handle *dst_tx, uintptr_t buf, size_t len)
{
    if (!src_rx || !dst_tx || !buf || !len) return -EINVAL;
    if (src_rx->quarantined || dst_tx->quarantined) return -EBUSY;
    __sync_synchronize();
    dst_tx->total_bytes = (uint32_t)len;
    dst_tx->done_bytes = 0u;
    return 0;
}

int dma_period_check(struct dyad_dma_chan_handle *h, uint32_t advanced_bytes)
{
    if (!h || !h->period_bytes) return 0;
    uint32_t remaining = h->period_bytes - h->done_bytes % h->period_bytes;
    h->done_bytes += advanced_bytes;
    return advanced_bytes >= remaining;
}

/* ---- §6 Async I/O ---- */
int aio_ring_init(struct dyad_aio_ring_u *r, struct dyad_aio_cqe_u *buf, uint32_t cap)
{
    if (!r || !buf || cap < 2u) return -EINVAL;
    r->cqes = buf; r->cap = cap; r->head = 0u; r->tail = 0u; r->reserved_cqe = 0u;
    return 0;
}

int aio_ring_reserve_cqe(struct dyad_aio_ring_u *r)
{
    if (!r || !r->cap) return -EINVAL;
    uint32_t used = (r->head >= r->tail) ? (r->head - r->tail) : (r->cap - r->tail + r->head);
    if (used + r->reserved_cqe >= r->cap - 1u) return -ENOSPC;
    r->reserved_cqe++;
    return 0;
}

int aio_ring_publish_cqe(struct dyad_aio_ring_u *r, const struct dyad_aio_cqe_u *c)
{
    if (!r || !c || !r->cqes) return -EINVAL;
    uint32_t next = (r->head + 1u) % r->cap;
    if (next == r->tail) return -ENOSPC;
    r->cqes[r->head] = *c;
    __sync_synchronize();
    r->head = next;
    if (r->reserved_cqe > 0u) r->reserved_cqe--;
    return 0;
}

int aio_ring_consume_cqe(struct dyad_aio_ring_u *r, struct dyad_aio_cqe_u *out)
{
    if (!r || !out || !r->cqes) return -EINVAL;
    if (r->head == r->tail) return -EAGAIN;
    *out = r->cqes[r->tail];
    __sync_synchronize();
    r->tail = (r->tail + 1u) % r->cap;
    return 0;
}

int aio_batch_check(const struct dyad_aio_ring_u *r, uint32_t count)
{
    if (!r || !r->cap) return -EINVAL;
    uint32_t used = (r->head >= r->tail) ? (r->head - r->tail) : (r->cap - r->tail + r->head);
    return (used + r->reserved_cqe + count <= r->cap - 1u) ? 0 : -ENOSPC;
}

int aio_group_cancel(uint32_t *groups, int32_t *states, uint32_t n, uint32_t target_group)
{
    if (!groups || !states) return -EINVAL;
    int cnt = 0;
    for (uint32_t i = 0; i < n; i++) {
        if (groups[i] == target_group) { states[i] = AIO_ST_ABORT_REQ; cnt++; }
    }
    return cnt;
}

int aio_wait_flush_seq(uint32_t done_seq, uint32_t target_seq)
{
    return ((int32_t)(done_seq - target_seq) >= 0) ? 0 : -EAGAIN;
}

/* ---- §7 IRQ & Event Routing ---- */
int irq_diag_record(struct dyad_irq_diag *d, uint32_t lat_us, uint32_t dur_us, uint32_t budget_us)
{
    if (!d) return -EINVAL;
    d->count++;
    if (lat_us > d->max_lat_us) d->max_lat_us = lat_us;
    if (dur_us > d->max_dur_us) d->max_dur_us = dur_us;
    if (budget_us && dur_us > budget_us) { d->budget_overruns++; return 1; }
    return 0;
}

int irq_mod_allow(struct dyad_irq_diag *d, uint64_t now_us, uint32_t min_interval_us, bool hard_rt)
{
    if (!d) return 0;
    if (hard_rt || min_interval_us == 0u || now_us >= d->last_ts_us + min_interval_us) {
        d->last_ts_us = now_us;
        return 1;
    }
    return 0;
}

int irq_user_ack(struct dyad_irq_diag *d)
{
    if (!d) return -EINVAL;
    d->masked_userspace = 0u;
    return 0;
}

int irq_ev_match_pred(uint32_t ev_flags, uint32_t need_mask, uint32_t ev_seq, uint32_t min_seq)
{
    return ((ev_flags & need_mask) == need_mask) && ((int32_t)(ev_seq - min_seq) >= 0);
}

/* ---- §39 IPC Extensions ---- */
void evflags_init(struct dyad_evflags *ef) { if (ef) ef->bits = 0u; }
void evflags_post(struct dyad_evflags *ef, uint32_t mask) { if (ef) (void)__sync_or_and_fetch(&ef->bits, mask); }

uint32_t evflags_wait(struct dyad_evflags *ef, uint32_t mask, bool wait_all, bool auto_clear)
{
    if (!ef || !mask) return 0u;
    for (;;) {
        uint32_t cur = __sync_fetch_and_or(&ef->bits, 0u);
        bool hit = wait_all ? ((cur & mask) == mask) : ((cur & mask) != 0u);
        if (!hit) return 0u;
        if (!auto_clear) return cur & mask;
        if (__sync_bool_compare_and_swap(&ef->bits, cur, cur & ~mask))
            return cur & mask;
    }
}

void ccomp_init(struct dyad_count_comp *cc, uint32_t initial) { if (cc) cc->count = initial; }
void ccomp_signal(struct dyad_count_comp *cc) { if (cc) (void)__sync_add_and_fetch(&cc->count, 1u); }

int ccomp_try_consume(struct dyad_count_comp *cc)
{
    if (!cc) return -EINVAL;
    uint32_t c = cc->count;
    while (c > 0u) {
        if (__sync_bool_compare_and_swap(&cc->count, c, c - 1u)) return 0;
        c = cc->count;
    }
    return -EAGAIN;
}

void trwlock_init(struct dyad_trwlock *rw) { if (rw) rw->state = 0; }
int trwlock_try_read(struct dyad_trwlock *rw)
{
    if (!rw) return -EINVAL;
    int32_t s = rw->state;
    while (s >= 0) {
        if (__sync_bool_compare_and_swap(&rw->state, s, s + 1)) return 0;
        s = rw->state;
    }
    return -EBUSY;
}
void trwlock_read_unlock(struct dyad_trwlock *rw) { if (rw) (void)__sync_sub_and_fetch(&rw->state, 1); }
int trwlock_try_write(struct dyad_trwlock *rw)
{
    if (!rw) return -EINVAL;
    return __sync_bool_compare_and_swap(&rw->state, 0, -1) ? 0 : -EBUSY;
}
void trwlock_write_unlock(struct dyad_trwlock *rw) { if (rw) { __sync_synchronize(); rw->state = 0; } }
