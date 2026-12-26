/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Section 9 ABI, Data Plane, Negotiation, Resource Lifecycle, Timing & Analog contracts.
 * Lazy-allocated from internal heap (4 B static BSS). */
#include <dyad/kernel.h>
#include <dyad/hw_abi9.h>
#include <dyad/mm.h>
#include <dyad/sync.h>

struct hab_sub { uint8_t used, scope, rsv[2]; uint32_t id, parent; int32_t owner; };
struct hab_view { uint8_t used, layout, imm, rsv; uint32_t id, buf_id, off, vlen; };

struct hab_state {
    uint32_t xt_bundle, xt_cyc, mem_epoch, last_degr_cnt;
    uint32_t qos_min, qos_max, qos_eff;
    struct hab_sub subs[8];
    uint32_t replay_seq[8], epoch;
    struct hab_view views[8];
    uint32_t credit_cnt[4], credit_epoch;
    uint32_t dom_gen[4], dom_holdoff[4], dom_burst[4], dom_seq[4];
    int32_t  dom_phase[4];
    uint32_t dom_lat_max[4];
    int32_t  gpio_hold_owner[8];
    uint32_t gpio_elec_st[8];
    uint32_t quiet_cnt, last_quiet_us;
    uint32_t sq_tail, cq_head, last_err_detail;
    uint32_t bridge_cnt[4];
    uint32_t next_id;
};

static struct hab_state *g_hab = NULL;
static spinlock_t g_hab_lock = SPINLOCK_INIT;

static XIP_TEXT struct hab_state *hab_ensure(void)
{
    if (g_hab) return g_hab;
    g_hab = kzalloc(sizeof(*g_hab), MEM_INTERNAL);
    if (!g_hab) return NULL;
    g_hab->next_id = 1u;
    g_hab->epoch = 1u;
    g_hab->credit_epoch = 1u;
    for (uint32_t i = 0; i < 4u; i++) { g_hab->dom_gen[i] = 1u; g_hab->credit_cnt[i] = 8u; }
    return g_hab;
}

XIP_TEXT int hab_xtensa_win(uint8_t core, uint32_t gpio_b, uint32_t cyc, uint8_t cp_m, uint8_t cp_a, uint32_t *out0)
{
    (void)cp_m; (void)cp_a;
    if (core > 1u || !cyc) return -EINVAL;
    uint32_t fl = spin_lock_irqsave(&g_hab_lock);
    struct hab_state *st = hab_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hab_lock, fl); return -ENOMEM; }
    st->xt_bundle = gpio_b; st->xt_cyc = cyc;
    if (out0) *out0 = st->xt_cyc;
    spin_unlock_irqrestore(&g_hab_lock, fl);
    return 0;
}

XIP_TEXT int hab_mem_policy(uint32_t id, uint8_t ipol, bool disc, bool cdis, uint32_t *ep_out)
{
    (void)id; (void)ipol; (void)disc; (void)cdis;
    uint32_t fl = spin_lock_irqsave(&g_hab_lock);
    struct hab_state *st = hab_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hab_lock, fl); return -ENOMEM; }
    st->mem_epoch++;
    if (ep_out) *ep_out = st->mem_epoch;
    spin_unlock_irqrestore(&g_hab_lock, fl);
    return 0;
}

XIP_TEXT int hab_negotiate(uint32_t req, uint32_t fb_mask, bool exact, bool fb_ok, uint32_t *eff, bool *degr)
{
    if (!eff) return -EINVAL;
    uint32_t fl = spin_lock_irqsave(&g_hab_lock);
    struct hab_state *st = hab_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hab_lock, fl); return -ENOMEM; }
    uint32_t avail = req & ~fb_mask;
    if (avail == req) {
        *eff = req; if (degr) *degr = false;
        spin_unlock_irqrestore(&g_hab_lock, fl);
        return 0;
    }
    if (exact || !fb_ok) { spin_unlock_irqrestore(&g_hab_lock, fl); return -EOPNOTSUPP; }
    st->last_degr_cnt++;
    *eff = avail; if (degr) *degr = true;
    spin_unlock_irqrestore(&g_hab_lock, fl);
    return 0;
}

XIP_TEXT int hab_qos_reneg(uint32_t sid, uint32_t mn, uint32_t mx, uint32_t *eff)
{
    (void)sid;
    if (mn > mx || !eff) return -EINVAL;
    uint32_t fl = spin_lock_irqsave(&g_hab_lock);
    struct hab_state *st = hab_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hab_lock, fl); return -ENOMEM; }
    st->qos_min = mn; st->qos_max = mx; st->qos_eff = mn + ((mx - mn) / 2u);
    *eff = st->qos_eff;
    spin_unlock_irqrestore(&g_hab_lock, fl);
    return 0;
}

XIP_TEXT int hab_sublease(uint32_t parent, int from_pid, int to_pid, uint8_t scope, uint32_t *sub_id)
{
    (void)from_pid;
    if (!sub_id) return -EINVAL;
    uint32_t fl = spin_lock_irqsave(&g_hab_lock);
    struct hab_state *st = hab_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hab_lock, fl); return -ENOMEM; }
    for (uint32_t i = 0; i < 8u; i++) {
        if (!st->subs[i].used) {
            st->subs[i].used = 1u; st->subs[i].scope = scope;
            st->subs[i].parent = parent; st->subs[i].owner = to_pid;
            st->subs[i].id = st->next_id++;
            *sub_id = st->subs[i].id;
            spin_unlock_irqrestore(&g_hab_lock, fl);
            return 0;
        }
    }
    spin_unlock_irqrestore(&g_hab_lock, fl);
    return -ENOSPC;
}

XIP_TEXT int hab_epoch_replay(uint32_t handle, uint32_t seq, uint32_t *ep_out, bool *acc)
{
    uint32_t fl = spin_lock_irqsave(&g_hab_lock);
    struct hab_state *st = hab_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hab_lock, fl); return -ENOMEM; }
    uint32_t k = handle & 7u;
    bool ok = (seq > st->replay_seq[k]);
    if (ok) { st->replay_seq[k] = seq; st->epoch++; }
    if (ep_out) *ep_out = st->epoch;
    if (acc) *acc = ok;
    spin_unlock_irqrestore(&g_hab_lock, fl);
    return ok ? 0 : -EAGAIN;
}

XIP_TEXT int hab_buf_view(uint32_t bid, uint8_t layout, uint32_t off, uint32_t vlen, bool imm, uint32_t *vid)
{
    if (!vid || !vlen) return -EINVAL;
    uint32_t fl = spin_lock_irqsave(&g_hab_lock);
    struct hab_state *st = hab_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hab_lock, fl); return -ENOMEM; }
    for (uint32_t i = 0; i < 8u; i++) {
        if (!st->views[i].used) {
            st->views[i].used = 1u; st->views[i].buf_id = bid;
            st->views[i].layout = layout; st->views[i].off = off;
            st->views[i].vlen = vlen; st->views[i].imm = imm ? 1u : 0u;
            st->views[i].id = st->next_id++;
            *vid = st->views[i].id;
            spin_unlock_irqrestore(&g_hab_lock, fl);
            return 0;
        }
    }
    spin_unlock_irqrestore(&g_hab_lock, fl);
    return -ENOSPC;
}

XIP_TEXT int hab_buf_credit(uint32_t sid, int32_t delta, uint32_t *cred_out, uint32_t *ep_out)
{
    uint32_t fl = spin_lock_irqsave(&g_hab_lock);
    struct hab_state *st = hab_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hab_lock, fl); return -ENOMEM; }
    uint32_t k = sid & 3u;
    int64_t nv = (int64_t)st->credit_cnt[k] + (int64_t)delta;
    if (nv < 0 || nv > (int64_t)UINT32_MAX) { spin_unlock_irqrestore(&g_hab_lock, fl); return -EAGAIN; }
    st->credit_cnt[k] = (uint32_t)nv; st->credit_epoch++;
    if (cred_out) *cred_out = st->credit_cnt[k];
    if (ep_out) *ep_out = st->credit_epoch;
    spin_unlock_irqrestore(&g_hab_lock, fl);
    return 0;
}

XIP_TEXT int hab_timing_cfg(uint8_t dom, uint32_t hold, uint32_t burst, int32_t ph, uint32_t lat, uint32_t *gen)
{
    uint32_t fl = spin_lock_irqsave(&g_hab_lock);
    struct hab_state *st = hab_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hab_lock, fl); return -ENOMEM; }
    uint8_t k = dom & 3u;
    st->dom_holdoff[k] = hold; st->dom_burst[k] = burst;
    st->dom_phase[k] = ph; st->dom_lat_max[k] = lat;
    st->dom_gen[k]++;
    if (gen) *gen = st->dom_gen[k];
    spin_unlock_irqrestore(&g_hab_lock, fl);
    return 0;
}

XIP_TEXT int hab_trigger_rearm(uint8_t dom, uint64_t dl_us, uint32_t rate, uint32_t *seq)
{
    (void)dl_us; (void)rate;
    uint32_t fl = spin_lock_irqsave(&g_hab_lock);
    struct hab_state *st = hab_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hab_lock, fl); return -ENOMEM; }
    uint8_t k = dom & 3u;
    st->dom_seq[k]++;
    if (seq) *seq = st->dom_seq[k];
    spin_unlock_irqrestore(&g_hab_lock, fl);
    return 0;
}

XIP_TEXT int hab_gpio_elec(uint8_t pin, uint8_t mcaps, bool hold, bool sync, int pid, uint32_t *st_out)
{
    if (hold && pid <= 0) return -EINVAL;
    uint32_t fl = spin_lock_irqsave(&g_hab_lock);
    struct hab_state *st = hab_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hab_lock, fl); return -ENOMEM; }
    uint8_t k = pin & 7u;
    if (st->gpio_hold_owner[k] && st->gpio_hold_owner[k] != pid) {
        spin_unlock_irqrestore(&g_hab_lock, fl); return -EBUSY;
    }
    st->gpio_hold_owner[k] = hold ? pid : 0;
    st->gpio_elec_st[k] = mcaps | (hold ? 0x100u : 0u) | (sync ? 0x200u : 0u);
    if (st_out) *st_out = st->gpio_elec_st[k];
    spin_unlock_irqrestore(&g_hab_lock, fl);
    return 0;
}

XIP_TEXT int hab_analog_quiet(uint32_t quiet_us, uint8_t dummy, bool diff_emu, uint32_t *cnt)
{
    (void)dummy; (void)diff_emu;
    uint32_t fl = spin_lock_irqsave(&g_hab_lock);
    struct hab_state *st = hab_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hab_lock, fl); return -ENOMEM; }
    st->last_quiet_us = quiet_us; st->quiet_cnt++;
    if (cnt) *cnt = st->quiet_cnt;
    spin_unlock_irqrestore(&g_hab_lock, fl);
    return 0;
}

XIP_TEXT int hab_manifest_admit(uint32_t abi_ver, uint32_t req_f, uint32_t opt_f, uint32_t *granted, uint32_t *err_det)
{
    if (!granted || !err_det) return -EINVAL;
    uint32_t supported = 0xffffu;
    if (abi_ver != 1u) { *err_det = 0x0001u; return -EINVAL; }
    if ((req_f & ~supported) != 0u) { *err_det = req_f & ~supported; return -EOPNOTSUPP; }
    *granted = req_f | (opt_f & supported);
    *err_det = 0u;
    return 0;
}

XIP_TEXT int hab_ring_submit(uint32_t count, uint32_t hid, uint32_t *sq_tail, uint32_t *cq_head)
{
    (void)hid;
    if (!count) return -EINVAL;
    uint32_t fl = spin_lock_irqsave(&g_hab_lock);
    struct hab_state *st = hab_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hab_lock, fl); return -ENOMEM; }
    st->sq_tail += count; st->cq_head += count;
    if (sq_tail) *sq_tail = st->sq_tail;
    if (cq_head) *cq_head = st->cq_head;
    spin_unlock_irqrestore(&g_hab_lock, fl);
    return 0;
}

XIP_TEXT int hab_raw_bridge(uint8_t kind, uint32_t a0, uint32_t a1, int pid, uint32_t *out0)
{
    (void)a0; (void)a1; (void)pid;
    uint32_t fl = spin_lock_irqsave(&g_hab_lock);
    struct hab_state *st = hab_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hab_lock, fl); return -ENOMEM; }
    uint8_t k = kind & 3u;
    st->bridge_cnt[k]++;
    if (out0) *out0 = st->bridge_cnt[k];
    spin_unlock_irqrestore(&g_hab_lock, fl);
    return 0;
}

XIP_TEXT void hab_release_pid(int pid)
{
    if (pid <= 0) return;
    uint32_t fl = spin_lock_irqsave(&g_hab_lock);
    if (!g_hab) { spin_unlock_irqrestore(&g_hab_lock, fl); return; }
    for (uint32_t i = 0; i < 8u; i++) {
        if (g_hab->subs[i].used && g_hab->subs[i].owner == pid) g_hab->subs[i].used = 0u;
        if (g_hab->gpio_hold_owner[i] == pid) g_hab->gpio_hold_owner[i] = 0;
    }
    spin_unlock_irqrestore(&g_hab_lock, fl);
}
