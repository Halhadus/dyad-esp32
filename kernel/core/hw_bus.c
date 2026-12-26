/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Unified Async I/O Engine (§6), Dynamic IRQ/Event Router (§7),
 * Real-Time Cross-Peripheral Pipeline (§37), and real crypto padding/CT helpers.
 * Lazily allocated from internal heap (4 B static pointer). */
#include <dyad/kernel.h>
#include <dyad/hw_bus.h>
#include <dyad/mm.h>
#include <dyad/sync.h>
#ifndef HOST_TEST
#include <dyad/dev.h>
#include <dyad/proc.h>
#include <uapi/dyad/ioctl.h>
#endif

extern int64_t ktime_get_us(void);

struct hwb_sq_slot {
    uint8_t used;
    uint8_t done;
    uint8_t abort_state;
    uint8_t retries_used;
    int32_t owner_pid;
    struct hwb_sqe sqe;
};

struct hwb_ev_sub {
    uint8_t  used;
    uint8_t  ovf_pol;
    uint8_t  ts_dom;
    uint8_t  rsv;
    uint16_t src_id;
    uint16_t rsv2;
    int32_t  owner_pid;
    uint32_t mask;
    uint32_t pending;
    uint32_t drops;
};

struct hwb_pipe {
    uint8_t  used;
    uint8_t  started;
    uint8_t  faulted;
    uint8_t  nbufs;
    uint8_t  buf_idx;
    uint8_t  n_stages;
    uint16_t trig_src;
    uint32_t id;
    int32_t  owner_pid;
    uint32_t e2e_deadline_us;
    uint32_t period_us;
    uint64_t abs_start_us;
    uint64_t shared_ts_us;
    uint32_t dropped_cycles;
    uint32_t last_sw_lat_us;
    uint32_t power_mw_floor;
    struct hwb_pipe_stage stages[HWB_STAGE_MAX];
};

struct hwb_state {
    struct hwb_sq_slot sq[HWB_SQ_MAX];
    struct hwb_cqe     cq[HWB_CQ_MAX];
    uint32_t cq_head, cq_tail, cq_reserved;
    struct hwb_irq_slot irqs[HWB_IRQ_MAX];
    struct hwb_ev_sub   subs[HWB_EV_SUB_MAX];
    struct hwb_pipe     pipes[HWB_PIPE_MAX];
    uint32_t next_id;
    uint32_t done_mask;
};

static struct hwb_state *g_hwb = NULL;
static spinlock_t g_hwb_lock = SPINLOCK_INIT;

static XIP_TEXT struct hwb_state *hwb_ensure(void)
{
    if (g_hwb) return g_hwb;
    g_hwb = kzalloc(sizeof(*g_hwb), MEM_INTERNAL);
    if (!g_hwb) return NULL;
    g_hwb->next_id = 1u;
    return g_hwb;
}

static void push_cqe_locked(struct hwb_state *st, const struct hwb_cqe *c)
{
    if (st->cq_head - st->cq_tail >= HWB_CQ_MAX) return;
    st->cq[st->cq_head % HWB_CQ_MAX] = *c;
    st->cq_head++;
}

/* ================= §6 Unified Async I/O ================= */
XIP_TEXT int hwb_aio_submit(const struct hwb_sqe *sqe, int pid, uint32_t *id_out)
{
    if (!sqe || !sqe->len) return -EINVAL;
    uint32_t fl = spin_lock_irqsave(&g_hwb_lock);
    struct hwb_state *st = hwb_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hwb_lock, fl); return -ENOMEM; }
    /* Reserve CQ capacity up front so completions never silently drop. */
    if ((st->cq_head - st->cq_tail) + st->cq_reserved >= HWB_CQ_MAX) {
        spin_unlock_irqrestore(&g_hwb_lock, fl);
        return -EAGAIN;
    }
    for (uint32_t i = 0; i < HWB_SQ_MAX; i++) {
        if (!st->sq[i].used) {
            struct hwb_sq_slot *s = &st->sq[i];
            memset(s, 0, sizeof(*s));
            s->used = 1u; s->owner_pid = pid; s->sqe = *sqe;
            s->sqe.req_id = st->next_id++;
            st->cq_reserved++;
            if (id_out) *id_out = s->sqe.req_id;
            spin_unlock_irqrestore(&g_hwb_lock, fl);
            return 0;
        }
    }
    spin_unlock_irqrestore(&g_hwb_lock, fl);
    return -ENOSPC;
}

XIP_TEXT int hwb_aio_complete(uint32_t req_id, int32_t status, uint32_t actual_bytes, uint8_t partial)
{
    uint32_t fl = spin_lock_irqsave(&g_hwb_lock);
    if (!g_hwb) { spin_unlock_irqrestore(&g_hwb_lock, fl); return -ENOENT; }
    for (uint32_t i = 0; i < HWB_SQ_MAX; i++) {
        struct hwb_sq_slot *s = &g_hwb->sq[i];
        if (s->used && s->sqe.req_id == req_id) {
            /* Enforce multi-dependency fence mask before completing linked/dependent op. */
            if (s->sqe.dep_mask && ((g_hwb->done_mask & s->sqe.dep_mask) != s->sqe.dep_mask)) {
                spin_unlock_irqrestore(&g_hwb_lock, fl);
                return -EAGAIN;
            }
            if (status < 0 && s->retries_used < s->sqe.retries) {
                s->retries_used++;
                spin_unlock_irqrestore(&g_hwb_lock, fl);
                return 1; /* retried */
            }
            if (s->sqe.multishot && status == 0 && !s->abort_state) {
                uint32_t cq_used = g_hwb->cq_head - g_hwb->cq_tail;
                if (cq_used >= HWB_CQ_MAX) {
                    spin_unlock_irqrestore(&g_hwb_lock, fl);
                    return -EAGAIN;
                }
            }
            struct hwb_cqe c;
            memset(&c, 0, sizeof(c));
            c.req_id = req_id; c.status = status;
            c.actual_bytes = actual_bytes; c.partial = partial;
            c.abort_state = s->abort_state; c.retries_used = s->retries_used;
            c.ts_domain = s->sqe.ts_domain;
            c.ts_us = (uint64_t)ktime_get_us();
            push_cqe_locked(g_hwb, &c);
            g_hwb->done_mask |= (1u << (i & 31u));
            if (s->sqe.multishot && status == 0 && !s->abort_state) {
                spin_unlock_irqrestore(&g_hwb_lock, fl);
                return 0; /* keep armed */
            }
            if (g_hwb->cq_reserved > 0u) g_hwb->cq_reserved--;
            s->used = 0u; s->done = 1u;
            spin_unlock_irqrestore(&g_hwb_lock, fl);
            return 0;
        }
    }
    spin_unlock_irqrestore(&g_hwb_lock, fl);
    return -ENOENT;
}

XIP_TEXT int hwb_aio_cancel(uint32_t req_id, bool is_timeout)
{
    uint32_t fl = spin_lock_irqsave(&g_hwb_lock);
    if (!g_hwb) { spin_unlock_irqrestore(&g_hwb_lock, fl); return -ENOENT; }
    for (uint32_t i = 0; i < HWB_SQ_MAX; i++) {
        struct hwb_sq_slot *s = &g_hwb->sq[i];
        if (s->used && s->sqe.req_id == req_id) {
            s->abort_state = is_timeout ? HWB_ABORT_TIMEOUT : HWB_ABORT_ACK;
            struct hwb_cqe c;
            memset(&c, 0, sizeof(c));
            c.req_id = req_id;
            c.status = is_timeout ? -ETIMEDOUT : -ECANCELED;
            c.abort_state = s->abort_state;
            c.ts_us = (uint64_t)ktime_get_us();
            push_cqe_locked(g_hwb, &c);
            if (g_hwb->cq_reserved > 0u) g_hwb->cq_reserved--;
            s->used = 0u;
            spin_unlock_irqrestore(&g_hwb_lock, fl);
            return 0;
        }
    }
    spin_unlock_irqrestore(&g_hwb_lock, fl);
    return -ENOENT;
}

XIP_TEXT int hwb_aio_poll_cqe(struct hwb_cqe *out)
{
    if (!out) return -EINVAL;
    uint32_t fl = spin_lock_irqsave(&g_hwb_lock);
    if (!g_hwb || g_hwb->cq_tail == g_hwb->cq_head) {
        spin_unlock_irqrestore(&g_hwb_lock, fl);
        return -EAGAIN;
    }
    *out = g_hwb->cq[g_hwb->cq_tail % HWB_CQ_MAX];
    g_hwb->cq_tail++;
    spin_unlock_irqrestore(&g_hwb_lock, fl);
    return 0;
}

XIP_TEXT int hwb_aio_drain(uint32_t dev_id, uint32_t *rem_out)
{
    uint32_t fl = spin_lock_irqsave(&g_hwb_lock);
    uint32_t rem = 0u;
    if (g_hwb) {
        for (uint32_t i = 0; i < HWB_SQ_MAX; i++)
            if (g_hwb->sq[i].used && (!dev_id || g_hwb->sq[i].sqe.dev_id == dev_id)) rem++;
    }
    if (rem_out) *rem_out = rem;
    spin_unlock_irqrestore(&g_hwb_lock, fl);
    return 0;
}

XIP_TEXT uint32_t hwb_aio_op_caps(uint16_t op_type)
{
    (void)op_type;
    /* bit0=sg, bit1=linked, bit2=multishot, bit3=deadline, bit4=cancel_ack, bit5=partial, bit6=d2d */
    return 0x7fu;
}

/* ================= §7 Dynamic IRQ & Event Routing ================= */
XIP_TEXT int hwb_irq_alloc(uint8_t src_id, uint8_t prio, uint8_t core, uint32_t budget_us, int pid, uint8_t *line_out)
{
    if (!line_out || core > 1u || prio > 7u) return -EINVAL;
    uint32_t fl = spin_lock_irqsave(&g_hwb_lock);
    struct hwb_state *st = hwb_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hwb_lock, fl); return -ENOMEM; }
    for (uint32_t i = 0; i < HWB_IRQ_MAX; i++) {
        if (!st->irqs[i].used) {
            struct hwb_irq_slot *q = &st->irqs[i];
            memset(q, 0, sizeof(*q));
            q->used = 1u; q->src_id = src_id; q->line_id = (uint8_t)(i + 1u);
            q->prio = prio; q->core = core; q->budget_us = budget_us ? budget_us : 500u;
            q->owner_pid = pid;
            *line_out = q->line_id;
            spin_unlock_irqrestore(&g_hwb_lock, fl);
            return 0;
        }
    }
    spin_unlock_irqrestore(&g_hwb_lock, fl);
    return -ENOSPC;
}

XIP_TEXT int hwb_irq_migrate(uint8_t line_id, uint8_t new_core)
{
    if (!line_id || line_id > HWB_IRQ_MAX || new_core > 1u) return -EINVAL;
    uint32_t fl = spin_lock_irqsave(&g_hwb_lock);
    if (!g_hwb || !g_hwb->irqs[line_id - 1u].used) { spin_unlock_irqrestore(&g_hwb_lock, fl); return -ENOENT; }
    g_hwb->irqs[line_id - 1u].core = new_core;
    spin_unlock_irqrestore(&g_hwb_lock, fl);
    return 0;
}

XIP_TEXT int hwb_irq_detach(uint8_t line_id, int pid)
{
    if (!line_id || line_id > HWB_IRQ_MAX) return -EINVAL;
    uint32_t fl = spin_lock_irqsave(&g_hwb_lock);
    struct hwb_irq_slot *q = g_hwb ? &g_hwb->irqs[line_id - 1u] : NULL;
    if (!q || !q->used || q->owner_pid != pid) { spin_unlock_irqrestore(&g_hwb_lock, fl); return -ENOENT; }
    q->used = 0u;
    spin_unlock_irqrestore(&g_hwb_lock, fl);
    return 0;
}

XIP_TEXT int hwb_irq_record_hit(uint8_t line_id, uint32_t dur_us)
{
    if (!line_id || line_id > HWB_IRQ_MAX) return -EINVAL;
    uint32_t fl = spin_lock_irqsave(&g_hwb_lock);
    struct hwb_irq_slot *q = g_hwb ? &g_hwb->irqs[line_id - 1u] : NULL;
    if (!q || !q->used) { spin_unlock_irqrestore(&g_hwb_lock, fl); return -ENOENT; }
    q->hits++;
    int masked = 0;
    if (dur_us > q->budget_us) {
        q->overruns++;
        if (q->overruns >= 3u) { q->storm_masked = 1u; masked = 1; }
    }
    spin_unlock_irqrestore(&g_hwb_lock, fl);
    return masked;
}

XIP_TEXT int hwb_irq_bind_op(uint8_t line_id, uint32_t op_id, uint16_t sync_group)
{
    if (!line_id || line_id > HWB_IRQ_MAX) return -EINVAL;
    uint32_t fl = spin_lock_irqsave(&g_hwb_lock);
    struct hwb_irq_slot *q = g_hwb ? &g_hwb->irqs[line_id - 1u] : NULL;
    if (!q || !q->used) { spin_unlock_irqrestore(&g_hwb_lock, fl); return -ENOENT; }
    q->bound_op_id = op_id; q->sync_group = sync_group;
    spin_unlock_irqrestore(&g_hwb_lock, fl);
    return 0;
}

XIP_TEXT int hwb_ev_subscribe(uint16_t src_id, uint32_t mask, uint8_t ovf_pol, uint8_t ts_dom, int pid, int *sub_out)
{
    if (!sub_out || ovf_pol > HWB_OVF_COALESCE) return -EINVAL;
    uint32_t fl = spin_lock_irqsave(&g_hwb_lock);
    struct hwb_state *st = hwb_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hwb_lock, fl); return -ENOMEM; }
    for (uint32_t i = 0; i < HWB_EV_SUB_MAX; i++) {
        if (!st->subs[i].used) {
            struct hwb_ev_sub *s = &st->subs[i];
            memset(s, 0, sizeof(*s));
            s->used = 1u; s->src_id = src_id; s->mask = mask;
            s->ovf_pol = ovf_pol; s->ts_dom = ts_dom; s->owner_pid = pid;
            *sub_out = (int)i;
            spin_unlock_irqrestore(&g_hwb_lock, fl);
            return 0;
        }
    }
    spin_unlock_irqrestore(&g_hwb_lock, fl);
    return -ENOSPC;
}

XIP_TEXT int hwb_ev_publish(uint16_t src_id, uint32_t flags, uint32_t *delivered_out)
{
    uint32_t del = 0u;
    uint32_t fl = spin_lock_irqsave(&g_hwb_lock);
    if (g_hwb) {
        for (uint32_t i = 0; i < HWB_EV_SUB_MAX; i++) {
            struct hwb_ev_sub *s = &g_hwb->subs[i];
            if (!s->used || s->src_id != src_id || !(s->mask & flags)) continue;
            if (s->pending && s->ovf_pol == HWB_OVF_DROP_NEW) { s->drops++; continue; }
            if (s->ovf_pol == HWB_OVF_COALESCE) s->pending |= (flags & s->mask);
            else s->pending = (flags & s->mask);
            del++;
        }
    }
    if (delivered_out) *delivered_out = del;
    spin_unlock_irqrestore(&g_hwb_lock, fl);
    return 0;
}

/* ================= §37 Real-Time Hardware Pipeline ================= */
static struct hwb_pipe *find_pipe_locked(struct hwb_state *st, uint32_t id)
{
    for (uint32_t i = 0; i < HWB_PIPE_MAX; i++)
        if (st->pipes[i].used && st->pipes[i].id == id) return &st->pipes[i];
    return NULL;
}

XIP_TEXT int hwb_pipe_create(uint32_t e2e_dl_us, uint64_t abs_start_us, uint32_t period_us, int pid, uint32_t *out)
{
    if (!out) return -EINVAL;
    uint32_t fl = spin_lock_irqsave(&g_hwb_lock);
    struct hwb_state *st = hwb_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hwb_lock, fl); return -ENOMEM; }
    for (uint32_t i = 0; i < HWB_PIPE_MAX; i++) {
        if (!st->pipes[i].used) {
            struct hwb_pipe *p = &st->pipes[i];
            memset(p, 0, sizeof(*p));
            p->used = 1u; p->id = st->next_id++; p->owner_pid = pid;
            p->e2e_deadline_us = e2e_dl_us; p->abs_start_us = abs_start_us;
            p->period_us = period_us; p->nbufs = 2u; /* double-buffer default */
            *out = p->id;
            spin_unlock_irqrestore(&g_hwb_lock, fl);
            return 0;
        }
    }
    spin_unlock_irqrestore(&g_hwb_lock, fl);
    return -ENOSPC;
}

XIP_TEXT int hwb_pipe_add_stage(uint32_t pipe_id, const struct hwb_pipe_stage *stg)
{
    if (!stg) return -EINVAL;
    uint32_t fl = spin_lock_irqsave(&g_hwb_lock);
    struct hwb_pipe *p = g_hwb ? find_pipe_locked(g_hwb, pipe_id) : NULL;
    if (!p) { spin_unlock_irqrestore(&g_hwb_lock, fl); return -ENOENT; }
    if (p->started) { spin_unlock_irqrestore(&g_hwb_lock, fl); return -EBUSY; } /* reconfig boundary */
    if (p->n_stages >= HWB_STAGE_MAX) { spin_unlock_irqrestore(&g_hwb_lock, fl); return -ENOSPC; }
    p->stages[p->n_stages] = *stg;
    p->stages[p->n_stages].used = 1u;
    p->power_mw_floor += stg->power_mw;
    p->n_stages++;
    spin_unlock_irqrestore(&g_hwb_lock, fl);
    return 0;
}

XIP_TEXT int hwb_pipe_start_atomic(uint32_t pipe_id, uint32_t trig_src)
{
    uint32_t fl = spin_lock_irqsave(&g_hwb_lock);
    struct hwb_pipe *p = g_hwb ? find_pipe_locked(g_hwb, pipe_id) : NULL;
    if (!p || !p->n_stages) { spin_unlock_irqrestore(&g_hwb_lock, fl); return -EINVAL; }
    uint64_t sum_dl = 0u;
    for (uint8_t i = 0; i < p->n_stages; i++) sum_dl += (uint64_t)p->stages[i].deadline_us;
    if (p->e2e_deadline_us && sum_dl > (uint64_t)p->e2e_deadline_us) {
        spin_unlock_irqrestore(&g_hwb_lock, fl);
        return -EBUSY; /* admission rejected */
    }
    p->trig_src = (uint16_t)trig_src;
    p->shared_ts_us = (uint64_t)ktime_get_us();
    p->started = 1u; p->faulted = 0u;
    spin_unlock_irqrestore(&g_hwb_lock, fl);
    return 0;
}

XIP_TEXT int hwb_pipe_run_cycle(uint32_t pipe_id, uint32_t dur_us, uint32_t *dropped_out, uint32_t *sw_lat_out)
{
    uint64_t t0 = (uint64_t)ktime_get_us();
    uint32_t fl = spin_lock_irqsave(&g_hwb_lock);
    struct hwb_pipe *p = g_hwb ? find_pipe_locked(g_hwb, pipe_id) : NULL;
    if (!p || !p->started) { spin_unlock_irqrestore(&g_hwb_lock, fl); return -EAGAIN; }
    int rc = 0;
    if (p->e2e_deadline_us && dur_us > p->e2e_deadline_us) {
        p->dropped_cycles++;
        rc = -ETIMEDOUT;
        if (p->stages[0].missed_pol == 2u) { p->faulted = 1u; p->started = 0u; }
    }
    p->last_sw_lat_us = (uint32_t)((uint64_t)ktime_get_us() - t0);
    p->shared_ts_us = t0;
    p->buf_idx = (uint8_t)((p->buf_idx + 1u) % (p->nbufs ? p->nbufs : 2u));
    if (dropped_out) *dropped_out = p->dropped_cycles;
    if (sw_lat_out) *sw_lat_out = p->last_sw_lat_us;
    spin_unlock_irqrestore(&g_hwb_lock, fl);
    return rc;
}

XIP_TEXT int hwb_pipe_buf_cycle(uint32_t pipe_id, uint32_t nbufs, uint32_t *cur_idx_out)
{
    if (nbufs < 2u || nbufs > HWB_BUF_MAX) return -EINVAL;
    uint32_t fl = spin_lock_irqsave(&g_hwb_lock);
    struct hwb_pipe *p = g_hwb ? find_pipe_locked(g_hwb, pipe_id) : NULL;
    if (!p) { spin_unlock_irqrestore(&g_hwb_lock, fl); return -ENOENT; }
    p->nbufs = (uint8_t)nbufs;
    if (p->buf_idx >= p->nbufs) p->buf_idx = 0u;
    if (cur_idx_out) *cur_idx_out = p->buf_idx;
    spin_unlock_irqrestore(&g_hwb_lock, fl);
    return 0;
}

XIP_TEXT int hwb_pipe_release(uint32_t pipe_id, int pid)
{
    uint32_t fl = spin_lock_irqsave(&g_hwb_lock);
    struct hwb_pipe *p = g_hwb ? find_pipe_locked(g_hwb, pipe_id) : NULL;
    if (!p || p->owner_pid != pid) { spin_unlock_irqrestore(&g_hwb_lock, fl); return -ENOENT; }
    p->used = 0u; p->started = 0u;
    spin_unlock_irqrestore(&g_hwb_lock, fl);
    return 0;
}

/* ================= Real Constant-Time & PKCS#7 Crypto Primitives (§28) ================= */
XIP_TEXT bool hw_ct_memeq(const uint8_t *a, const uint8_t *b, size_t n)
{
    if (!a || !b) return false;
    volatile uint8_t diff = 0u;
    for (size_t i = 0; i < n; i++) diff |= (uint8_t)(a[i] ^ b[i]);
    return diff == 0u;
}

XIP_TEXT size_t hw_pkcs7_pad(uint8_t *buf, size_t data_len, size_t block_sz, size_t cap)
{
    if (!buf || !block_sz || block_sz > 255u) return 0u;
    size_t pad = block_sz - (data_len % block_sz);
    if (data_len > cap || pad > cap - data_len) return 0u;
    for (size_t i = 0; i < pad; i++) buf[data_len + i] = (uint8_t)pad;
    return data_len + pad;
}

XIP_TEXT int hw_pkcs7_unpad(const uint8_t *buf, size_t len, size_t block_sz, size_t *out_len)
{
    if (!buf || !len || !block_sz || (len % block_sz) != 0u || !out_len) return -EINVAL;
    uint8_t pad = buf[len - 1u];
    if (pad == 0u || pad > block_sz || pad > len) return -EINVAL;
    volatile uint8_t bad = 0u;
    for (size_t i = 0; i < pad; i++) bad |= (uint8_t)(buf[len - 1u - i] ^ pad);
    if (bad) return -EINVAL;
    *out_len = len - pad;
    return 0;
}

XIP_TEXT void hwb_release_pid(int pid)
{
    if (pid <= 0) return;
    uint32_t fl = spin_lock_irqsave(&g_hwb_lock);
    if (!g_hwb) { spin_unlock_irqrestore(&g_hwb_lock, fl); return; }
    for (uint32_t i = 0; i < HWB_SQ_MAX; i++)
        if (g_hwb->sq[i].used && g_hwb->sq[i].owner_pid == pid) {
            g_hwb->sq[i].used = 0u;
            if (g_hwb->cq_reserved > 0u) g_hwb->cq_reserved--;
        }
    for (uint32_t i = 0; i < HWB_IRQ_MAX; i++)
        if (g_hwb->irqs[i].used && g_hwb->irqs[i].owner_pid == pid) g_hwb->irqs[i].used = 0u;
    for (uint32_t i = 0; i < HWB_EV_SUB_MAX; i++)
        if (g_hwb->subs[i].used && g_hwb->subs[i].owner_pid == pid) g_hwb->subs[i].used = 0u;
    for (uint32_t i = 0; i < HWB_PIPE_MAX; i++)
        if (g_hwb->pipes[i].used && g_hwb->pipes[i].owner_pid == pid) g_hwb->pipes[i].used = 0u;
    spin_unlock_irqrestore(&g_hwb_lock, fl);
}

#ifndef HOST_TEST
static XIP_TEXT int hwb_ioctl(void *priv, struct vfs_file *f, uint32_t cmd, void *arg)
{
    (void)priv; (void)f;
    if (!arg) return -EINVAL;
    struct proc *p = proc_current();
    int pid = p ? p->pid : 0;
    struct dyad_hwb_req *r = arg;
    switch (cmd) {
    case DYAD_HWB_AIO_OP:
        if (r->op == 0u) {
            struct hwb_sqe sq;
            memset(&sq, 0, sizeof(sq));
            sq.op_type = (uint16_t)(r->arg0 & 0xffffu);
            sq.dev_id = (uint16_t)(r->arg0 >> 16);
            sq.len = r->arg1 ? r->arg1 : 16u;
            sq.dep_mask = r->arg2;
            return hwb_aio_submit(&sq, pid, &r->out0);
        }
        if (r->op == 1u) return hwb_aio_complete(r->arg0, (int32_t)r->arg1, r->arg2, 0u);
        if (r->op == 2u) return hwb_aio_cancel(r->arg0, r->arg1 != 0u);
        if (r->op == 3u) {
            struct hwb_cqe c;
            int rc = hwb_aio_poll_cqe(&c);
            if (rc == 0) { r->out0 = c.req_id; r->out1 = (uint32_t)c.status; }
            return rc;
        }
        if (r->op == 4u) return hwb_aio_drain(r->arg0, &r->out0);
        if (r->op == 5u) { r->out0 = hwb_aio_op_caps((uint16_t)r->arg0); return 0; }
        return -EINVAL;
    case DYAD_HWB_IRQ_OP:
        if (r->op == 0u) { uint8_t ln = 0; int rc = hwb_irq_alloc((uint8_t)r->arg0, (uint8_t)r->arg1, (uint8_t)r->arg2, 500u, pid, &ln); r->out0 = ln; return rc; }
        if (r->op == 1u) return hwb_irq_migrate((uint8_t)r->arg0, (uint8_t)r->arg1);
        if (r->op == 2u) return hwb_irq_detach((uint8_t)r->arg0, pid);
        if (r->op == 3u) return hwb_irq_record_hit((uint8_t)r->arg0, r->arg1);
        if (r->op == 4u) return hwb_irq_bind_op((uint8_t)r->arg0, r->arg1, (uint16_t)r->arg2);
        if (r->op == 5u) { int sid = -1; int rc = hwb_ev_subscribe((uint16_t)r->arg0, r->arg1, (uint8_t)(r->arg2 & 3u), 0u, pid, &sid); r->out0 = (uint32_t)sid; return rc; }
        if (r->op == 6u) return hwb_ev_publish((uint16_t)r->arg0, r->arg1, &r->out0);
        return -EINVAL;
    case DYAD_HWB_PIPE_OP:
        if (r->op == 0u) return hwb_pipe_create(r->arg0, 0u, r->arg1, pid, &r->out0);
        if (r->op == 1u) {
            struct hwb_pipe_stage stg = { .hw_class = (uint8_t)r->arg1, .deadline_us = r->arg2, .power_mw = 10u };
            return hwb_pipe_add_stage(r->arg0, &stg);
        }
        if (r->op == 2u) return hwb_pipe_start_atomic(r->arg0, r->arg1);
        if (r->op == 3u) return hwb_pipe_run_cycle(r->arg0, r->arg1, &r->out0, &r->out1);
        if (r->op == 4u) return hwb_pipe_buf_cycle(r->arg0, r->arg1, &r->out0);
        if (r->op == 5u) return hwb_pipe_release(r->arg0, pid);
        return -EINVAL;
    case DYAD_HWB_CRYPTO_OP: {
        uint8_t a[32], b[32];
        memset(a, (uint8_t)(r->arg0 & 0xffu), sizeof(a));
        memset(b, (uint8_t)(r->arg1 & 0xffu), sizeof(b));
        if (r->op == 0u) { r->out0 = hw_ct_memeq(a, b, 16u) ? 1u : 0u; return 0; }
        if (r->op == 1u) {
            size_t in_len = r->arg0 < 16u ? r->arg0 : 12u;
            size_t plen = hw_pkcs7_pad(b, in_len, 16u, sizeof(b)), ulen = 0u;
            int rc = hw_pkcs7_unpad(b, plen, 16u, &ulen);
            r->out0 = (uint32_t)plen; r->out1 = (uint32_t)ulen;
            return rc;
        }
        return -EINVAL;
    }
    default:
        return -ENOTTY;
    }
}

static const struct dev_ops hwb_ops = { .ioctl = hwb_ioctl };
static int hwb_dev_init(void) { return dev_register("hwbus", &hwb_ops, NULL, DEV_F_LOCAL_ONLY); }
driver_initcall(hwb_dev_init);
#endif
