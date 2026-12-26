/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Crypto Lifecycle (§28), Entropy (§29), Fault Containment (§32), Thermal (§33),
 * eFuse/Silicon (§34), Protection Boundaries (§35), Footprint Config (§43),
 * and Runtime Telemetry / Perf Counters (§45). Lazy-allocated (4 B static BSS). */
#include <dyad/kernel.h>
#include <dyad/hw_sec.h>
#include <dyad/mm.h>
#include <dyad/sync.h>
#ifndef HOST_TEST
#include <dyad/dev.h>
#include <dyad/proc.h>
#include <uapi/dyad/ioctl.h>
#endif

struct hws_fault_slot { uint8_t used, retries, quarantined; uint8_t rsv; uint32_t dev_id, gen; };
struct hws_perf_slot { uint32_t event_id, ovf_cnt; uint64_t accum; };
struct hws_budget_slot { uint32_t max_bytes, cur_bytes; };

struct hws_sec_state {
    struct hws_key_meta    keys[HWS_KEY_SLOTS];
    struct hws_prot_reg    prots[HWS_PROT_MAX];
    struct hws_fault_slot  faults[8];
    struct hws_perf_slot   perf[HWS_PERF_MAX];
    struct hws_budget_slot budgets[HWS_SUBSYS_MAX];
    struct hws_metric      metrics[HWS_M_COUNT];
    uint32_t next_id;
    /* §29 RNG */
    uint32_t rng_avail_bits;
    uint32_t rng_wm_bits;
    uint8_t  rng_rf_on, rng_sar_on, rng_pred_resist, rng_rsv;
    /* §32 WDT & brownout */
    uint32_t wdt_seen_mask;
    uint8_t  bo_thresh, bo_action, rsv2, rsv3;
    /* §33 Thermal */
    int16_t  last_temp_c10;
    uint8_t  th_duty_pct;
    uint8_t  th_emerg;
    /* §43 Config */
    uint32_t sram_reserve;
    uint8_t  compact_ev;
    uint8_t  ts_bits;
    uint16_t cfg_rsv;
};

static struct hws_sec_state *g_hs = NULL;
static spinlock_t g_hs_lock = SPINLOCK_INIT;

static XIP_TEXT struct hws_sec_state *hs_ensure(void)
{
    if (g_hs) return g_hs;
    g_hs = kzalloc(sizeof(*g_hs), MEM_INTERNAL);
    if (!g_hs) return NULL;
    g_hs->next_id = 1u;
    g_hs->rng_avail_bits = 256u; g_hs->rng_wm_bits = 128u; g_hs->rng_sar_on = 1u;
    g_hs->th_duty_pct = 100u; g_hs->sram_reserve = 4096u; g_hs->ts_bits = 64u;
    return g_hs;
}

/* ================= §28 Key Vault ================= */
XIP_TEXT int hws_key_create(uint8_t alg, uint16_t key_bits, bool exportable, uint32_t quota, int pid, uint32_t *id_out)
{
    if (!id_out || (key_bits != 128u && key_bits != 192u && key_bits != 256u && key_bits != 2048u)) return -EINVAL;
    uint32_t fl = spin_lock_irqsave(&g_hs_lock);
    struct hws_sec_state *st = hs_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hs_lock, fl); return -ENOMEM; }
    for (uint32_t i = 0; i < HWS_KEY_SLOTS; i++) {
        if (!st->keys[i].used) {
            uint32_t g = st->keys[i].gen + 1u;
            memset(&st->keys[i], 0, sizeof(st->keys[i]));
            st->keys[i].used = 1u; st->keys[i].alg = alg; st->keys[i].key_bits = key_bits;
            st->keys[i].exportable = exportable ? 1u : 0u;
            st->keys[i].key_id = st->next_id++; st->keys[i].gen = g ? g : 1u;
            st->keys[i].owner_pid = pid; st->keys[i].quota_bytes = quota;
            *id_out = st->keys[i].key_id;
            spin_unlock_irqrestore(&g_hs_lock, fl);
            return 0;
        }
    }
    spin_unlock_irqrestore(&g_hs_lock, fl);
    return -ENOSPC;
}

XIP_TEXT int hws_key_charge(uint32_t key_id, uint32_t bytes, int pid)
{
    uint32_t fl = spin_lock_irqsave(&g_hs_lock);
    if (!g_hs) { spin_unlock_irqrestore(&g_hs_lock, fl); return -ENOENT; }
    for (uint32_t i = 0; i < HWS_KEY_SLOTS; i++) {
        struct hws_key_meta *k = &g_hs->keys[i];
        if (k->used && k->key_id == key_id) {
            if (k->owner_pid != pid) { spin_unlock_irqrestore(&g_hs_lock, fl); return -EPERM; }
            if (k->quota_bytes && (bytes > k->quota_bytes || k->usage_bytes > k->quota_bytes - bytes)) {
                spin_unlock_irqrestore(&g_hs_lock, fl); return -ENOSPC;
            }
            k->usage_bytes += bytes;
            spin_unlock_irqrestore(&g_hs_lock, fl);
            return 0;
        }
    }
    spin_unlock_irqrestore(&g_hs_lock, fl);
    return -ENOENT;
}

XIP_TEXT int hws_key_destroy(uint32_t key_id, int pid)
{
    uint32_t fl = spin_lock_irqsave(&g_hs_lock);
    if (!g_hs) { spin_unlock_irqrestore(&g_hs_lock, fl); return -ENOENT; }
    for (uint32_t i = 0; i < HWS_KEY_SLOTS; i++) {
        if (g_hs->keys[i].used && g_hs->keys[i].key_id == key_id && g_hs->keys[i].owner_pid == pid) {
            uint32_t g = g_hs->keys[i].gen;
            memset(&g_hs->keys[i], 0, sizeof(g_hs->keys[i]));
            g_hs->keys[i].gen = g;
            spin_unlock_irqrestore(&g_hs_lock, fl);
            return 0;
        }
    }
    spin_unlock_irqrestore(&g_hs_lock, fl);
    return -ENOENT;
}

XIP_TEXT int hws_key_query(uint32_t key_id, struct hws_key_meta *out)
{
    if (!out) return -EINVAL;
    uint32_t fl = spin_lock_irqsave(&g_hs_lock);
    if (!g_hs) { spin_unlock_irqrestore(&g_hs_lock, fl); return -ENOENT; }
    for (uint32_t i = 0; i < HWS_KEY_SLOTS; i++) {
        if (g_hs->keys[i].used && g_hs->keys[i].key_id == key_id) {
            *out = g_hs->keys[i];
            spin_unlock_irqrestore(&g_hs_lock, fl);
            return 0;
        }
    }
    spin_unlock_irqrestore(&g_hs_lock, fl);
    return -ENOENT;
}

/* ================= §29 RNG Policy ================= */
XIP_TEXT int hws_rng_configure(bool rf_on, bool sar_on, bool pred_resist, uint32_t wm_bits)
{
    uint32_t fl = spin_lock_irqsave(&g_hs_lock);
    struct hws_sec_state *st = hs_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hs_lock, fl); return -ENOMEM; }
    st->rng_rf_on = rf_on ? 1u : 0u;
    st->rng_sar_on = sar_on ? 1u : 0u;
    st->rng_pred_resist = pred_resist ? 1u : 0u;
    st->rng_wm_bits = wm_bits;
    if (rf_on && sar_on && st->rng_avail_bits < 1024u) st->rng_avail_bits = 1024u;
    spin_unlock_irqrestore(&g_hs_lock, fl);
    return 0;
}

XIP_TEXT int hws_rng_extract(uint32_t req_bits, bool nonblock, uint32_t *avail_out, uint32_t *src_mask_out)
{
    uint32_t fl = spin_lock_irqsave(&g_hs_lock);
    struct hws_sec_state *st = hs_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hs_lock, fl); return -ENOMEM; }
    uint32_t mask = (st->rng_rf_on ? 1u : 0u) | (st->rng_sar_on ? 2u : 0u);
    if (src_mask_out) *src_mask_out = mask;
    if (!mask) { spin_unlock_irqrestore(&g_hs_lock, fl); return -ENODEV; }
    if (st->rng_avail_bits < req_bits) {
        if (avail_out) *avail_out = st->rng_avail_bits;
        spin_unlock_irqrestore(&g_hs_lock, fl);
        return nonblock ? -EAGAIN : -EBUSY;
    }
    st->rng_avail_bits -= req_bits;
    if (avail_out) *avail_out = st->rng_avail_bits;
    int low = st->rng_avail_bits < st->rng_wm_bits ? 1 : 0;
    spin_unlock_irqrestore(&g_hs_lock, fl);
    return low;
}

/* ================= §32 Fault Containment & Brownout ================= */
XIP_TEXT int hws_fault_step(uint32_t dev_id, uint32_t max_retries, uint32_t *action_out, uint32_t *gen_out)
{
    uint32_t fl = spin_lock_irqsave(&g_hs_lock);
    struct hws_sec_state *st = hs_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hs_lock, fl); return -ENOMEM; }
    struct hws_fault_slot *f = NULL;
    for (int i = 0; i < 8; i++) if (st->faults[i].used && st->faults[i].dev_id == dev_id) { f = &st->faults[i]; break; }
    if (!f) {
        for (int i = 0; i < 8; i++) if (!st->faults[i].used) { f = &st->faults[i]; memset(f, 0, sizeof(*f)); f->used = 1u; f->dev_id = dev_id; break; }
    }
    if (!f) { spin_unlock_irqrestore(&g_hs_lock, fl); return -ENOSPC; }
    if (f->retries < UINT8_MAX) f->retries++;
    f->gen++;
    uint32_t act = 0u; /* 0=retry, 1=reset, 2=quarantine, 3=panic */
    uint32_t lim = (max_retries > 250u) ? 250u : max_retries;
    if ((uint32_t)f->retries <= lim) act = 0u;
    else if ((uint32_t)f->retries == lim + 1u) act = 1u;
    else if ((uint32_t)f->retries == lim + 2u) { act = 2u; f->quarantined = 1u; }
    else act = 3u;
    if (action_out) *action_out = act;
    if (gen_out) *gen_out = f->gen;
    spin_unlock_irqrestore(&g_hs_lock, fl);
    return 0;
}

XIP_TEXT int hws_fault_reset(uint32_t dev_id)
{
    uint32_t fl = spin_lock_irqsave(&g_hs_lock);
    if (!g_hs) { spin_unlock_irqrestore(&g_hs_lock, fl); return 0; }
    for (int i = 0; i < 8; i++) {
        if (g_hs->faults[i].used && g_hs->faults[i].dev_id == dev_id) {
            g_hs->faults[i].retries = 0u; g_hs->faults[i].quarantined = 0u;
        }
    }
    spin_unlock_irqrestore(&g_hs_lock, fl);
    return 0;
}

XIP_TEXT int hws_wdt_checkin(uint8_t src_bit, uint32_t all_mask, bool *round_ok_out)
{
    if (src_bit >= 32u) return -EINVAL;
    uint32_t fl = spin_lock_irqsave(&g_hs_lock);
    struct hws_sec_state *st = hs_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hs_lock, fl); return -ENOMEM; }
    st->wdt_seen_mask |= (1u << src_bit);
    bool ok = all_mask && ((st->wdt_seen_mask & all_mask) == all_mask);
    if (ok) st->wdt_seen_mask = 0u;
    if (round_ok_out) *round_ok_out = ok;
    spin_unlock_irqrestore(&g_hs_lock, fl);
    return 0;
}

XIP_TEXT int hws_brownout_config(uint8_t thresh_lvl, uint8_t action_pol)
{
    if (thresh_lvl > 7u || action_pol > 3u) return -EINVAL;
    uint32_t fl = spin_lock_irqsave(&g_hs_lock);
    struct hws_sec_state *st = hs_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hs_lock, fl); return -ENOMEM; }
    st->bo_thresh = thresh_lvl; st->bo_action = action_pol;
    spin_unlock_irqrestore(&g_hs_lock, fl);
    return 0;
}

/* ================= §33 Thermal Management ================= */
XIP_TEXT int hws_thermal_update(int16_t temp_c10, int16_t warn_c10, int16_t crit_c10, uint8_t *duty_out, uint8_t *emerg_out)
{
    uint32_t fl = spin_lock_irqsave(&g_hs_lock);
    struct hws_sec_state *st = hs_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hs_lock, fl); return -ENOMEM; }
    st->last_temp_c10 = temp_c10;
    if (temp_c10 >= crit_c10) { st->th_duty_pct = 25u; st->th_emerg = 1u; }
    else if (temp_c10 >= warn_c10) { st->th_duty_pct = 50u; st->th_emerg = 0u; }
    else if ((int32_t)temp_c10 + 50 < (int32_t)warn_c10) { st->th_duty_pct = 100u; st->th_emerg = 0u; }
    if (duty_out) *duty_out = st->th_duty_pct;
    if (emerg_out) *emerg_out = st->th_emerg;
    spin_unlock_irqrestore(&g_hs_lock, fl);
    return 0;
}

XIP_TEXT int hws_thermal_admit(uint32_t extra_mw)
{
    (void)extra_mw;
    if (!g_hs) return 0;
    return g_hs->th_emerg ? -EBUSY : 0;
}

/* ================= §34 eFuse / Silicon ================= */
XIP_TEXT int hws_silicon_query(uint16_t *rev_out, uint32_t *errata_out, uint32_t *caps_out)
{
    if (rev_out) *rev_out = 0u;
    if (errata_out) *errata_out = 0x3u;
    if (caps_out) *caps_out = 0x01ffu; /* dual-core, FPU, PIE, PSRAM, GDMA, crypto, USB, ULP, PMS */
    return 0;
}

XIP_TEXT int hws_efuse_field_check(uint16_t block, uint16_t bit_len, bool read_only, bool want_write)
{
    if (block > 10u || !bit_len || bit_len > 256u) return -EINVAL;
    if (want_write && read_only) return -EPERM;
    return 0;
}

/* ================= §35 Protection Boundary ================= */
XIP_TEXT int hws_prot_reserve(uint32_t base, uint32_t size, uint8_t perm, uint8_t world, int pid, uint32_t *id_out)
{
    if (!size || size > UINT32_MAX - base || (base & 3u) || world > 1u || !id_out) return -EINVAL;
    uint32_t fl = spin_lock_irqsave(&g_hs_lock);
    struct hws_sec_state *st = hs_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hs_lock, fl); return -ENOMEM; }
    uint64_t end = (uint64_t)base + (uint64_t)size;
    for (uint32_t i = 0; i < HWS_PROT_MAX; i++) {
        struct hws_prot_reg *p = &st->prots[i];
        if (!p->used) continue;
        uint64_t pend = (uint64_t)p->base + (uint64_t)p->size;
        if ((uint64_t)base < pend && (uint64_t)p->base < end) {
            spin_unlock_irqrestore(&g_hs_lock, fl);
            return -EBUSY; /* overlap rejected */
        }
    }
    for (uint32_t i = 0; i < HWS_PROT_MAX; i++) {
        struct hws_prot_reg *p = &st->prots[i];
        if (!p->used) {
            p->used = 1u; p->revoked = 0u; p->id = st->next_id++;
            p->base = base; p->size = size; p->perm = perm; p->world = world; p->owner_pid = pid;
            *id_out = p->id;
            spin_unlock_irqrestore(&g_hs_lock, fl);
            return 0;
        }
    }
    spin_unlock_irqrestore(&g_hs_lock, fl);
    return -ENOSPC;
}

XIP_TEXT int hws_prot_revoke(uint32_t id)
{
    uint32_t fl = spin_lock_irqsave(&g_hs_lock);
    if (!g_hs) { spin_unlock_irqrestore(&g_hs_lock, fl); return -ENOENT; }
    for (uint32_t i = 0; i < HWS_PROT_MAX; i++) {
        if (g_hs->prots[i].used && g_hs->prots[i].id == id) {
            g_hs->prots[i].revoked = 1u; g_hs->prots[i].used = 0u;
            spin_unlock_irqrestore(&g_hs_lock, fl);
            return 0;
        }
    }
    spin_unlock_irqrestore(&g_hs_lock, fl);
    return -ENOENT;
}

XIP_TEXT int hws_prot_check(uint32_t addr, uint32_t len, uint8_t need_perm)
{
    if (!len || len > UINT32_MAX - addr || !g_hs) return -EACCES;
    uint32_t fl = spin_lock_irqsave(&g_hs_lock);
    for (uint32_t i = 0; i < HWS_PROT_MAX; i++) {
        struct hws_prot_reg *p = &g_hs->prots[i];
        if (p->used && !p->revoked && addr >= p->base && (addr - p->base) <= p->size &&
            len <= p->size - (addr - p->base)) {
            int ok = ((p->perm & need_perm) == need_perm) ? 0 : -EACCES;
            spin_unlock_irqrestore(&g_hs_lock, fl);
            return ok;
        }
    }
    spin_unlock_irqrestore(&g_hs_lock, fl);
    return -ENOENT;
}

XIP_TEXT int hws_reg_rmw_checked(uint32_t *reg_val, uint32_t mask, uint32_t val, uint32_t rw_mask)
{
    if (!reg_val || (mask & ~rw_mask)) return -EPERM;
    uint32_t fl = spin_lock_irqsave(&g_hs_lock);
    *reg_val = (*reg_val & ~mask) | (val & mask);
    spin_unlock_irqrestore(&g_hs_lock, fl);
    return 0;
}

/* ================= §43 Footprint / Budget ================= */
XIP_TEXT int hws_cfg_set_budget(uint8_t subsys_id, uint32_t max_bytes, uint32_t cur_bytes)
{
    if (subsys_id >= HWS_SUBSYS_MAX) return -EINVAL;
    uint32_t fl = spin_lock_irqsave(&g_hs_lock);
    struct hws_sec_state *st = hs_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hs_lock, fl); return -ENOMEM; }
    st->budgets[subsys_id].max_bytes = max_bytes;
    st->budgets[subsys_id].cur_bytes = cur_bytes;
    int over = (max_bytes && cur_bytes > max_bytes) ? -ENOSPC : 0;
    spin_unlock_irqrestore(&g_hs_lock, fl);
    return over;
}

XIP_TEXT int hws_cfg_query(uint32_t *build_flags_out, uint32_t *sram_reserve_out, uint32_t *ts_bits_out, uint8_t *compact_ev_out)
{
    uint32_t fl = spin_lock_irqsave(&g_hs_lock);
    struct hws_sec_state *st = hs_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hs_lock, fl); return -ENOMEM; }
    /* bit0=gc_sections, bit1=lazy_alloc, bit2=xip_cap, bit3=psram_tier */
    if (build_flags_out) *build_flags_out = 0x0fu;
    if (sram_reserve_out) *sram_reserve_out = st->sram_reserve;
    if (ts_bits_out) *ts_bits_out = st->ts_bits;
    if (compact_ev_out) *compact_ev_out = st->compact_ev;
    spin_unlock_irqrestore(&g_hs_lock, fl);
    return 0;
}

/* ================= §45 Telemetry & Perf Counters ================= */
XIP_TEXT int hws_metric_record(uint8_t id, uint64_t val, uint32_t unit_id, bool measured, bool pressure)
{
    if (id >= HWS_M_COUNT) return -EINVAL;
    uint32_t fl = spin_lock_irqsave(&g_hs_lock);
    struct hws_sec_state *st = hs_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hs_lock, fl); return -ENOMEM; }
    st->metrics[id].value = val;
    st->metrics[id].count++;
    st->metrics[id].unit_id = unit_id;
    st->metrics[id].measured = measured ? 1u : 0u;
    st->metrics[id].pressure = pressure ? 1u : 0u;
    spin_unlock_irqrestore(&g_hs_lock, fl);
    return 0;
}

XIP_TEXT int hws_metric_get(uint8_t id, struct hws_metric *out)
{
    if (id >= HWS_M_COUNT || !out) return -EINVAL;
    uint32_t fl = spin_lock_irqsave(&g_hs_lock);
    if (!g_hs) { memset(out, 0, sizeof(*out)); spin_unlock_irqrestore(&g_hs_lock, fl); return 0; }
    *out = g_hs->metrics[id];
    spin_unlock_irqrestore(&g_hs_lock, fl);
    return 0;
}

XIP_TEXT void hws_metric_reset_all(void)
{
    uint32_t fl = spin_lock_irqsave(&g_hs_lock);
    if (g_hs) memset(g_hs->metrics, 0, sizeof(g_hs->metrics));
    spin_unlock_irqrestore(&g_hs_lock, fl);
}

XIP_TEXT int hws_perf_mux_step(uint8_t slot, uint32_t event_id, uint64_t delta, uint32_t *ovf_out)
{
    if (slot >= HWS_PERF_MAX) return -EINVAL;
    uint32_t fl = spin_lock_irqsave(&g_hs_lock);
    struct hws_sec_state *st = hs_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hs_lock, fl); return -ENOMEM; }
    struct hws_perf_slot *p = &st->perf[slot];
    if (p->event_id != event_id) { p->event_id = event_id; p->accum = 0u; }
    uint64_t prev = p->accum;
    p->accum += delta;
    if (p->accum < prev) p->ovf_cnt++;
    if (ovf_out) *ovf_out = p->ovf_cnt;
    spin_unlock_irqrestore(&g_hs_lock, fl);
    return 0;
}

XIP_TEXT void hws_sec_release_pid(int pid)
{
    if (pid <= 0) return;
    uint32_t fl = spin_lock_irqsave(&g_hs_lock);
    if (!g_hs) { spin_unlock_irqrestore(&g_hs_lock, fl); return; }
    for (uint32_t i = 0; i < HWS_KEY_SLOTS; i++)
        if (g_hs->keys[i].used && g_hs->keys[i].owner_pid == pid) memset(&g_hs->keys[i], 0, sizeof(g_hs->keys[i]));
    for (uint32_t i = 0; i < HWS_PROT_MAX; i++)
        if (g_hs->prots[i].used && g_hs->prots[i].owner_pid == pid) g_hs->prots[i].used = 0u;
    spin_unlock_irqrestore(&g_hs_lock, fl);
}

#ifndef HOST_TEST
static XIP_TEXT int hwsec_ioctl(void *priv, struct vfs_file *f, uint32_t cmd, void *arg)
{
    (void)priv; (void)f;
    if (!arg) return -EINVAL;
    struct proc *p = proc_current();
    int pid = p ? p->pid : 0;
    struct dyad_hwsec_req *r = arg;
    switch (cmd) {
    case DYAD_HWSEC_KEY_OP:
        if (r->op == 0u) return hws_key_create((uint8_t)r->arg0, (uint16_t)r->arg1, (r->arg2 & 1u) != 0u, r->out0, pid, &r->out1);
        if (r->op == 1u) return hws_key_charge(r->arg0, r->arg1, pid);
        if (r->op == 2u) return hws_key_destroy(r->arg0, pid);
        if (r->op == 3u) {
            struct hws_key_meta km;
            int rc = hws_key_query(r->arg0, &km);
            if (rc == 0) { r->out0 = km.usage_bytes; r->out1 = km.gen; }
            return rc;
        }
        return -EINVAL;
    case DYAD_HWSEC_RNG_OP:
        if (r->op == 0u) return hws_rng_configure((r->arg0 & 1u) != 0u, (r->arg0 & 2u) != 0u, (r->arg0 & 4u) != 0u, r->arg1);
        return hws_rng_extract(r->arg0, r->arg1 != 0u, &r->out0, &r->out1);
    case DYAD_HWSEC_FAULT_OP:
        if (r->op == 0u) return hws_fault_step(r->arg0, r->arg1, &r->out0, &r->out1);
        if (r->op == 1u) return hws_fault_reset(r->arg0);
        if (r->op == 2u) { bool ok = false; int rc = hws_wdt_checkin((uint8_t)r->arg0, r->arg1, &ok); r->out0 = ok ? 1u : 0u; return rc; }
        if (r->op == 3u) return hws_brownout_config((uint8_t)r->arg0, (uint8_t)r->arg1);
        if (r->op == 4u) { uint8_t d = 0, em = 0; int rc = hws_thermal_update((int16_t)r->arg0, (int16_t)r->arg1, (int16_t)r->arg2, &d, &em); r->out0 = d; r->out1 = em; return rc; }
        if (r->op == 5u) return hws_thermal_admit(r->arg0);
        if (r->op == 6u) { uint16_t rv = 0; int rc = hws_silicon_query(&rv, &r->out0, &r->out1); r->arg0 = rv; return rc; }
        if (r->op == 7u) return hws_efuse_field_check((uint16_t)r->arg0, (uint16_t)r->arg1, (r->arg2 & 1u) != 0u, (r->arg2 & 2u) != 0u);
        return -EINVAL;
    case DYAD_HWSEC_PROT_OP:
        if (r->op == 0u) return hws_prot_reserve(r->arg0, r->arg1, (uint8_t)(r->arg2 & 0xfu), (uint8_t)((r->arg2 >> 4) & 1u), pid, &r->out0);
        if (r->op == 1u) return hws_prot_revoke(r->arg0);
        if (r->op == 2u) return hws_prot_check(r->arg0, r->arg1, (uint8_t)r->arg2);
        return -EINVAL;
    case DYAD_HWSEC_CFG_METRIC_OP:
        if (r->op == 0u) return hws_cfg_set_budget((uint8_t)r->arg0, r->arg1, r->arg2);
        if (r->op == 1u) { uint8_t ce = 0; int rc = hws_cfg_query(&r->out0, &r->out1, &r->arg2, &ce); r->arg1 = ce; return rc; }
        if (r->op == 2u) return hws_metric_record((uint8_t)r->arg0, r->arg1, r->arg2, (r->out0 & 1u) != 0u, (r->out0 & 2u) != 0u);
        if (r->op == 3u) { struct hws_metric m; int rc = hws_metric_get((uint8_t)r->arg0, &m); r->out0 = (uint32_t)m.value; r->out1 = (uint32_t)m.count; return rc; }
        if (r->op == 4u) { hws_metric_reset_all(); return 0; }
        if (r->op == 5u) return hws_perf_mux_step((uint8_t)r->arg0, r->arg1, r->arg2, &r->out0);
        return -EINVAL;
    default:
        return -ENOTTY;
    }
}

static const struct dev_ops hwsec_ops = { .ioctl = hwsec_ioctl };
static int hwsec_dev_init(void) { return dev_register("hwsec", &hwsec_ops, NULL, DEV_F_LOCAL_ONLY); }
driver_initcall(hwsec_dev_init);
#endif
