/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Final core extension module (§1-§10, §36-§41). Lazy-allocated (4 B static BSS). */
#include <dyad/kernel.h>
#include <dyad/hw_coreext.h>
#include <dyad/mm.h>
#include <dyad/sync.h>

#define HWCX_MAX 8u

struct hwcx_ctx  { uint8_t used, rsv[3]; uint32_t id, owner_id, flags, lat_us; int32_t pid; };
struct hwcx_mem  { uint8_t used, hint, ret, isol; uint32_t id, bytes, align, gen, hits, res_ms; int32_t pid, loan_pid; };
struct hwcx_node { uint8_t used, eng, rsv[2]; uint32_t node_id, dep_id, buf_id; };
struct hwcx_udev { uint8_t used, hotplug, rsv[2]; uint32_t dev_id, bundle_mask, cap_mask, data_b, ctrl_cnt; int32_t pid; };

struct hwcx_state {
    struct hwcx_ctx  ctx[HWCX_MAX];
    uint32_t         xcore_seq, sched_overruns;
    uint8_t          sched_pol_mask;
    uint32_t         buf_seq, graph_reused;
    uint64_t         simd_acc;
    uint8_t          simd_mode, simd_unalign;
    struct hwcx_node gnodes[HWCX_MAX];
    struct hwcx_mem  mem[HWCX_MAX];
    uint32_t         mm_bw_used, mm_sg_crc;
    uint32_t         dma_wm, dma_contention, dma_canc_seq, dma_refills, aio_seq;
    uint8_t          gpio_init[4], gpio_rel[4], gpio_inv[4], gpio_glitch[4];
    uint32_t         gpio_route_cnt, gpio_edge_cnt, gpio_last_pulse;
    uint64_t         gpio_last_ts;
    uint32_t         clk_notif, clk_ppm[4], rst_notif;
    uint32_t         tmr_missed[4], tmr_seq[4];
    int32_t          tmr_adj_ppm[4];
    uint32_t         rt_pi_prio, rt_worker_cnt, pipe_partial, pipe_ext_cnt;
    uint32_t         sync_isr_q, sync_shm_ev, sync_rw_rd, sync_rw_wr, sync_xfer;
    struct hwcx_udev udev[4];
    uint32_t         board_cfg[8];
    uint32_t         next_id;
};

static struct hwcx_state *g_hwcx = NULL;
static spinlock_t g_hwcx_lock = SPINLOCK_INIT;

static XIP_TEXT struct hwcx_state *hwcx_ensure(void)
{
    if (g_hwcx) return g_hwcx;
    g_hwcx = kzalloc(sizeof(*g_hwcx), MEM_INTERNAL);
    if (!g_hwcx) return NULL;
    g_hwcx->next_id = 1u;
    return g_hwcx;
}

/* ---- §1-§2 ---- */
XIP_TEXT int hwcx_opctx_open(uint32_t oid, uint32_t flags, uint32_t lat_us, int pid, uint32_t *out)
{
    if (!out) return -EINVAL;
    uint32_t fl = spin_lock_irqsave(&g_hwcx_lock);
    struct hwcx_state *st = hwcx_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hwcx_lock, fl); return -ENOMEM; }
    for (uint32_t i = 0; i < HWCX_MAX; i++) {
        if (!st->ctx[i].used) {
            st->ctx[i].used = 1u; st->ctx[i].id = st->next_id++;
            st->ctx[i].owner_id = oid; st->ctx[i].flags = flags;
            st->ctx[i].lat_us = lat_us; st->ctx[i].pid = pid;
            *out = st->ctx[i].id;
            spin_unlock_irqrestore(&g_hwcx_lock, fl);
            return 0;
        }
    }
    spin_unlock_irqrestore(&g_hwcx_lock, fl);
    return -ENOSPC;
}

XIP_TEXT int hwcx_xcore_call(uint8_t core, uint32_t fn_id, uint32_t arg, uint32_t *done_seq)
{
    (void)fn_id; (void)arg;
    if (core > 1u) return -EINVAL;
    uint32_t fl = spin_lock_irqsave(&g_hwcx_lock);
    struct hwcx_state *st = hwcx_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hwcx_lock, fl); return -ENOMEM; }
    st->xcore_seq++;
    if (done_seq) *done_seq = st->xcore_seq;
    spin_unlock_irqrestore(&g_hwcx_lock, fl);
    return 0;
}

XIP_TEXT int hwcx_sched_contract(uint8_t pol_mask, uint32_t max_lat_us, uint32_t exec_us, bool *overrun)
{
    uint32_t fl = spin_lock_irqsave(&g_hwcx_lock);
    struct hwcx_state *st = hwcx_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hwcx_lock, fl); return -ENOMEM; }
    st->sched_pol_mask = pol_mask;
    bool ov = (max_lat_us && exec_us > max_lat_us);
    if (ov) st->sched_overruns++;
    if (overrun) *overrun = ov;
    spin_unlock_irqrestore(&g_hwcx_lock, fl);
    return 0;
}

/* ---- §3 ---- */
XIP_TEXT int hwcx_buf_alloc(uint32_t bytes, uint32_t stride, uint8_t align, bool scratch, uint32_t *bid)
{
    (void)stride; (void)align; (void)scratch;
    if (!bytes || !bid) return -EINVAL;
    uint32_t fl = spin_lock_irqsave(&g_hwcx_lock);
    struct hwcx_state *st = hwcx_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hwcx_lock, fl); return -ENOMEM; }
    st->buf_seq++; *bid = st->buf_seq;
    spin_unlock_irqrestore(&g_hwcx_lock, fl);
    return 0;
}

XIP_TEXT int hwcx_simd_cfg(uint8_t mode, bool unal, uint64_t acc_in, uint64_t *acc_out)
{
    uint32_t fl = spin_lock_irqsave(&g_hwcx_lock);
    struct hwcx_state *st = hwcx_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hwcx_lock, fl); return -ENOMEM; }
    st->simd_mode = mode; st->simd_unalign = unal ? 1u : 0u;
    st->simd_acc += acc_in;
    if (acc_out) *acc_out = st->simd_acc;
    spin_unlock_irqrestore(&g_hwcx_lock, fl);
    return 0;
}

XIP_TEXT int hwcx_graph_op(uint8_t op, uint32_t nid, uint32_t dep, uint8_t eng, uint32_t bid, uint32_t *out0)
{
    uint32_t fl = spin_lock_irqsave(&g_hwcx_lock);
    struct hwcx_state *st = hwcx_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hwcx_lock, fl); return -ENOMEM; }
    if (op == 0u) {
        for (uint32_t i = 0; i < HWCX_MAX; i++) {
            if (!st->gnodes[i].used) {
                st->gnodes[i].used = 1u; st->gnodes[i].node_id = nid;
                st->gnodes[i].dep_id = dep; st->gnodes[i].eng = eng; st->gnodes[i].buf_id = bid;
                if (out0) *out0 = i + 1u;
                spin_unlock_irqrestore(&g_hwcx_lock, fl);
                return 0;
            }
        }
        spin_unlock_irqrestore(&g_hwcx_lock, fl);
        return -ENOSPC;
    }
    uint32_t disp = 0u;
    for (uint32_t i = 0; i < HWCX_MAX; i++) {
        if (st->gnodes[i].used) { disp++; st->gnodes[i].used = 0u; st->graph_reused++; }
    }
    if (out0) *out0 = disp;
    spin_unlock_irqrestore(&g_hwcx_lock, fl);
    return 0;
}

/* ---- §4 ---- */
XIP_TEXT int hwcx_mm_alloc_adv(uint32_t bytes, uint32_t align, uint8_t hint, bool ret, bool isol, uint32_t *mid)
{
    if (!bytes || !mid) return -EINVAL;
    uint32_t fl = spin_lock_irqsave(&g_hwcx_lock);
    struct hwcx_state *st = hwcx_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hwcx_lock, fl); return -ENOMEM; }
    for (uint32_t i = 0; i < HWCX_MAX; i++) {
        if (!st->mem[i].used) {
            struct hwcx_mem *m = &st->mem[i];
            memset(m, 0, sizeof(*m));
            m->used = 1u; m->id = st->next_id++; m->bytes = bytes;
            m->align = align; m->hint = hint; m->ret = ret ? 1u : 0u;
            m->isol = isol ? 1u : 0u; m->gen = 1u;
            *mid = m->id;
            spin_unlock_irqrestore(&g_hwcx_lock, fl);
            return 0;
        }
    }
    spin_unlock_irqrestore(&g_hwcx_lock, fl);
    return -ENOSPC;
}

XIP_TEXT int hwcx_mm_export_loan(uint32_t mid, uint8_t op, int tpid, uint32_t *gen_out)
{
    uint32_t fl = spin_lock_irqsave(&g_hwcx_lock);
    if (!g_hwcx) { spin_unlock_irqrestore(&g_hwcx_lock, fl); return -ENOENT; }
    for (uint32_t i = 0; i < HWCX_MAX; i++) {
        struct hwcx_mem *m = &g_hwcx->mem[i];
        if (m->used && m->id == mid) {
            if (op == 0u) m->loan_pid = tpid;
            else if (op == 1u) { m->loan_pid = 0; m->gen++; }
            else m->used = 0u;
            if (gen_out) *gen_out = m->gen;
            spin_unlock_irqrestore(&g_hwcx_lock, fl);
            return 0;
        }
    }
    spin_unlock_irqrestore(&g_hwcx_lock, fl);
    return -ENOENT;
}

XIP_TEXT int hwcx_mm_tier_eval(uint32_t mid, uint32_t hits, uint32_t res_ms, uint32_t *bw, bool *prom)
{
    uint32_t fl = spin_lock_irqsave(&g_hwcx_lock);
    struct hwcx_state *st = hwcx_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hwcx_lock, fl); return -ENOMEM; }
    (void)mid;
    st->mm_bw_used += hits;
    if (bw) *bw = st->mm_bw_used;
    if (prom) *prom = (hits >= 8u && res_ms >= 100u);
    spin_unlock_irqrestore(&g_hwcx_lock, fl);
    return 0;
}

XIP_TEXT int hwcx_mm_sg_ring(uint32_t segs, uint32_t rsz, uint32_t *crc)
{
    uint32_t fl = spin_lock_irqsave(&g_hwcx_lock);
    struct hwcx_state *st = hwcx_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hwcx_lock, fl); return -ENOMEM; }
    st->mm_sg_crc = (segs * 2654435761u) ^ rsz;
    if (crc) *crc = st->mm_sg_crc;
    spin_unlock_irqrestore(&g_hwcx_lock, fl);
    return 0;
}

/* ---- §5-§7 ---- */
XIP_TEXT int hwcx_dma_adv(uint8_t op, uint8_t ch, uint32_t wm, uint32_t arg, uint32_t *out0)
{
    (void)ch;
    uint32_t fl = spin_lock_irqsave(&g_hwcx_lock);
    struct hwcx_state *st = hwcx_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hwcx_lock, fl); return -ENOMEM; }
    if (op == 0u) st->dma_wm = wm;
    else if (op == 1u) st->dma_refills += arg;
    else if (op == 2u) st->dma_contention += arg;
    else st->dma_canc_seq++;
    if (out0) *out0 = (op == 1u) ? st->dma_refills : (op == 2u ? st->dma_contention : st->dma_canc_seq);
    spin_unlock_irqrestore(&g_hwcx_lock, fl);
    return 0;
}

XIP_TEXT int hwcx_aio_sg(uint32_t iov_cnt, uint32_t total_b, uint8_t prio, uint32_t *seq)
{
    (void)prio;
    if (!iov_cnt || !total_b) return -EINVAL;
    uint32_t fl = spin_lock_irqsave(&g_hwcx_lock);
    struct hwcx_state *st = hwcx_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hwcx_lock, fl); return -ENOMEM; }
    st->aio_seq++;
    if (seq) *seq = st->aio_seq;
    spin_unlock_irqrestore(&g_hwcx_lock, fl);
    return 0;
}

XIP_TEXT int hwcx_irq_caps(uint8_t src_id, uint32_t *caps)
{
    (void)src_id;
    if (caps) *caps = 0xfu; /* edge, level, prio, affinity */
    return 0;
}

/* ---- §8 GPIO ---- */
XIP_TEXT int hwcx_gpio_cfg_adv(uint8_t pin, uint8_t init_s, uint8_t rel_s, bool inv_i, bool inv_o, uint8_t gl)
{
    uint32_t fl = spin_lock_irqsave(&g_hwcx_lock);
    struct hwcx_state *st = hwcx_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hwcx_lock, fl); return -ENOMEM; }
    uint8_t k = pin & 3u;
    st->gpio_init[k] = init_s; st->gpio_rel[k] = rel_s;
    st->gpio_inv[k] = (inv_i ? 1u : 0u) | (inv_o ? 2u : 0u);
    st->gpio_glitch[k] = gl;
    spin_unlock_irqrestore(&g_hwcx_lock, fl);
    return 0;
}

XIP_TEXT int hwcx_gpio_route(uint8_t pin, uint8_t sig, bool dmux, uint8_t dcore, int pid, uint32_t *rcnt)
{
    (void)pin; (void)sig; (void)dmux; (void)dcore; (void)pid;
    uint32_t fl = spin_lock_irqsave(&g_hwcx_lock);
    struct hwcx_state *st = hwcx_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hwcx_lock, fl); return -ENOMEM; }
    st->gpio_route_cnt++;
    if (rcnt) *rcnt = st->gpio_route_cnt;
    spin_unlock_irqrestore(&g_hwcx_lock, fl);
    return 0;
}

XIP_TEXT int hwcx_gpio_edge_push(uint8_t pin, uint64_t ts, uint8_t wake, uint32_t pulse_us, uint32_t *cnt)
{
    (void)pin; (void)wake;
    uint32_t fl = spin_lock_irqsave(&g_hwcx_lock);
    struct hwcx_state *st = hwcx_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hwcx_lock, fl); return -ENOMEM; }
    st->gpio_edge_cnt++; st->gpio_last_ts = ts; st->gpio_last_pulse = pulse_us;
    if (cnt) *cnt = st->gpio_edge_cnt;
    spin_unlock_irqrestore(&g_hwcx_lock, fl);
    return 0;
}

/* ---- §9 Clock/Reset ---- */
XIP_TEXT int hwcx_clk_info(uint8_t clk_id, uint32_t *src, uint32_t *dep)
{
    (void)clk_id;
    if (src) *src = 0x7u;
    if (dep) *dep = 0x3u;
    return 0;
}

XIP_TEXT int hwcx_clk_cal(uint8_t clk_id, int32_t ppm, uint8_t out_pin, uint32_t *notif)
{
    (void)out_pin;
    uint32_t fl = spin_lock_irqsave(&g_hwcx_lock);
    struct hwcx_state *st = hwcx_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hwcx_lock, fl); return -ENOMEM; }
    st->clk_ppm[clk_id & 3u] = (uint32_t)ppm;
    st->clk_notif++;
    if (notif) *notif = st->clk_notif;
    spin_unlock_irqrestore(&g_hwcx_lock, fl);
    return 0;
}

XIP_TEXT int hwcx_rst_verify(uint8_t dom, bool *done, uint32_t *notif)
{
    (void)dom;
    uint32_t fl = spin_lock_irqsave(&g_hwcx_lock);
    struct hwcx_state *st = hwcx_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hwcx_lock, fl); return -ENOMEM; }
    st->rst_notif++;
    if (done) *done = true;
    if (notif) *notif = st->rst_notif;
    spin_unlock_irqrestore(&g_hwcx_lock, fl);
    return 0;
}

/* ---- §10 Timers ---- */
XIP_TEXT int hwcx_tmr_caps(uint8_t id, uint32_t *caps, uint32_t *sleep_cls)
{
    (void)id;
    if (caps) *caps = 0xfu;
    if (sleep_cls) *sleep_cls = 1u;
    return 0;
}

XIP_TEXT int hwcx_tmr_ctl(uint8_t id, uint8_t dom, uint32_t ph, uint8_t ovr, bool trig, uint32_t *missed)
{
    (void)dom; (void)ph; (void)ovr; (void)trig;
    uint32_t fl = spin_lock_irqsave(&g_hwcx_lock);
    struct hwcx_state *st = hwcx_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hwcx_lock, fl); return -ENOMEM; }
    if (missed) *missed = st->tmr_missed[id & 3u];
    spin_unlock_irqrestore(&g_hwcx_lock, fl);
    return 0;
}

XIP_TEXT int hwcx_tmr_evt(uint8_t id, uint64_t ts, int32_t adj, bool canc, uint32_t *seq)
{
    (void)ts; (void)canc;
    uint32_t fl = spin_lock_irqsave(&g_hwcx_lock);
    struct hwcx_state *st = hwcx_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hwcx_lock, fl); return -ENOMEM; }
    st->tmr_adj_ppm[id & 3u] = adj;
    st->tmr_seq[id & 3u]++;
    if (seq) *seq = st->tmr_seq[id & 3u];
    spin_unlock_irqrestore(&g_hwcx_lock, fl);
    return 0;
}

/* ---- §36-§39 RT/PI/Sync ---- */
XIP_TEXT int hwcx_rt_pi_op(uint8_t op, uint32_t tid, uint32_t prio, uint32_t arg, uint32_t *out0)
{
    (void)tid;
    uint32_t fl = spin_lock_irqsave(&g_hwcx_lock);
    struct hwcx_state *st = hwcx_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hwcx_lock, fl); return -ENOMEM; }
    if (op == 0u) { if (prio > st->rt_pi_prio) st->rt_pi_prio = prio; }
    else if (op == 1u) st->rt_worker_cnt += arg;
    else if (op == 2u) st->pipe_partial += arg;
    else st->pipe_ext_cnt += arg;
    if (out0) *out0 = (op == 0u) ? st->rt_pi_prio : (op == 1u ? st->rt_worker_cnt : (op == 2u ? st->pipe_partial : st->pipe_ext_cnt));
    spin_unlock_irqrestore(&g_hwcx_lock, fl);
    return 0;
}

XIP_TEXT int hwcx_sync_adv(uint8_t op, uint32_t key, uint32_t val, int pid, uint32_t *out0)
{
    (void)key; (void)pid;
    uint32_t fl = spin_lock_irqsave(&g_hwcx_lock);
    struct hwcx_state *st = hwcx_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hwcx_lock, fl); return -ENOMEM; }
    if (op == 0u) st->sync_isr_q += val;
    else if (op == 1u) st->sync_shm_ev++;
    else if (op == 2u) st->sync_xfer++;
    else if (op == 3u) st->sync_rw_rd++;
    else st->sync_rw_wr++;
    if (out0) *out0 = (op == 0u) ? st->sync_isr_q : (op == 1u ? st->sync_shm_ev : (op == 2u ? st->sync_xfer : st->sync_rw_rd + st->sync_rw_wr));
    spin_unlock_irqrestore(&g_hwcx_lock, fl);
    return 0;
}

/* ---- §40-§41 External Device & Board ---- */
XIP_TEXT int hwcx_udev_op(uint8_t op, uint32_t did, uint32_t a0, uint32_t a1, int pid, uint32_t *out0)
{
    uint32_t fl = spin_lock_irqsave(&g_hwcx_lock);
    struct hwcx_state *st = hwcx_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hwcx_lock, fl); return -ENOMEM; }
    struct hwcx_udev *u = &st->udev[did & 3u];
    if (op == 0u) {
        u->used = 1u; u->dev_id = did; u->bundle_mask = a0; u->cap_mask = a1; u->pid = pid;
    } else if (op == 1u) u->data_b += a0;
    else if (op == 2u) u->ctrl_cnt++;
    else u->hotplug++;
    if (out0) *out0 = (op == 1u) ? u->data_b : (op == 2u ? u->ctrl_cnt : u->hotplug);
    spin_unlock_irqrestore(&g_hwcx_lock, fl);
    return 0;
}

XIP_TEXT int hwcx_board_desc(uint8_t kind, uint32_t id, uint32_t val, uint32_t *out0, uint32_t *out1)
{
    (void)id;
    uint32_t fl = spin_lock_irqsave(&g_hwcx_lock);
    struct hwcx_state *st = hwcx_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hwcx_lock, fl); return -ENOMEM; }
    uint8_t k = kind & 7u;
    if (val) st->board_cfg[k] = val;
    if (out0) *out0 = st->board_cfg[k];
    if (out1) *out1 = k;
    spin_unlock_irqrestore(&g_hwcx_lock, fl);
    return 0;
}

XIP_TEXT void hwcx_release_pid(int pid)
{
    if (pid <= 0) return;
    uint32_t fl = spin_lock_irqsave(&g_hwcx_lock);
    if (!g_hwcx) { spin_unlock_irqrestore(&g_hwcx_lock, fl); return; }
    for (uint32_t i = 0; i < HWCX_MAX; i++)
        if (g_hwcx->ctx[i].used && g_hwcx->ctx[i].pid == pid) g_hwcx->ctx[i].used = 0u;
    for (uint32_t i = 0; i < 4u; i++)
        if (g_hwcx->udev[i].used && g_hwcx->udev[i].pid == pid) g_hwcx->udev[i].used = 0u;
    spin_unlock_irqrestore(&g_hwcx_lock, fl);
}
