/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Stateful Power, ULP/RTC, Watchdog, Thermal, Silicon, Protection, Footprint,
 * Execution Models & Telemetry (§25, §26, §32-§35, §43-§45). 4 B static BSS. */
#include <dyad/kernel.h>
#include <dyad/hw_pwr.h>
#include <dyad/mm.h>
#include <dyad/sync.h>
#ifndef HOST_TEST
#include <dyad/dev.h>
#include <dyad/proc.h>
#include <uapi/dyad/ioctl.h>
#endif

#define HPWR_MAX 8u
#define HPWR_MBOX_SZ 8u
#define HPWR_SHIST_SZ 16u

struct hpwr_ulp_s {
    uint8_t used, core_type, oneshot, running;
    uint32_t id, period_us, prog_addr, prog_len, prog_crc, compat_ver, wdt_ms, stop_seq;
    uint32_t mbox[HPWR_MBOX_SZ];
    uint8_t mb_head, mb_tail, mb_cnt, rsv;
    uint32_t mb_drop, clk_hz, energy_uj, runs;
    int32_t owner;
};
struct hpwr_cst_s { uint8_t used, rsv[3]; uint32_t id, min_mhz, max_lat_us, dl_ms; int32_t owner; };
struct hpwr_inh_s { uint8_t used, psram, flash, rsv; uint32_t id, ttl_ms; int32_t owner; };
struct hpwr_wdt_s { uint8_t used, wdt_id, scope, asleep; uint32_t id, s0_ms, s1_ms, min_ms, last_feed, feeds, pre_to; int32_t owner; };
struct hpwr_mod_s { uint8_t used, kind, rsv[2]; uint32_t id, p0, p1, iters; int32_t owner; };

struct hpwr_state {
    struct hpwr_ulp_s ulp[2];
    uint16_t          shist[HPWR_SHIST_SZ];
    uint64_t          shist_ts[HPWR_SHIST_SZ];
    uint8_t           sh_head, sh_cnt, wake_pending, warm_boot;
    uint32_t          ulp_gpio_mask, ulp_adc_mask;
    uint8_t           ulp_rtc_i2c;
    int32_t           ulp_res_owner;
    uint32_t          wake_deb_ms, wake_rl_ms;
    uint64_t          last_wake_ms, last_wake_ts_us;
    uint32_t          wake_cause_mask, retention_mask, gpio_iso_mask, prep_acks, sleep_aborts;
    uint32_t          mw_per_100mhz, energy_budget_uj, energy_used_uj, energy_meas_uj, energy_est_uj;
    uint32_t          energy_by_cls[8];
    uint32_t          cur_mhz, dfs_trans_cnt, rail_state_mask;
    struct hpwr_cst_s cst[HPWR_MAX];
    struct hpwr_inh_s inh[HPWR_MAX];
    struct hpwr_wdt_s wdt[4];
    uint32_t          fault_cnt, last_bo_mv;
    uint8_t           last_safe_state, last_fault_kind;
    uint8_t           therm_range;
    int32_t           therm_thresh_c, therm_last_c;
    uint64_t          therm_ts_us;
    uint32_t          therm_owner;
    uint32_t          prot_iso_cnt;
    uint32_t          cfg_qdepth, cfg_wrk_stack, cfg_pool_b, cfg_flags, drv_init_mask;
    struct hpwr_mod_s mod[HPWR_MAX];
    uint32_t          perf_cnt[8];
    uint8_t           perf_run_mask;
    uint32_t          next_id;
};

static struct hpwr_state *g_hpwr = NULL;
static spinlock_t g_hpwr_lock = SPINLOCK_INIT;

static XIP_TEXT struct hpwr_state *hpwr_ensure(void)
{
    if (g_hpwr) return g_hpwr;
    g_hpwr = kzalloc(sizeof(*g_hpwr), MEM_INTERNAL);
    if (!g_hpwr) return NULL;
    g_hpwr->next_id = 1u;
    g_hpwr->cur_mhz = 240u;
    g_hpwr->cfg_qdepth = 16u;
    g_hpwr->cfg_wrk_stack = 1792u;
    g_hpwr->cfg_pool_b = 4096u;
    g_hpwr->energy_budget_uj = 1000000u;
    return g_hpwr;
}

/* ---- §25 ULP / RTC Domain ---- */
XIP_TEXT int hpwr_ulp_caps(uint32_t *mem_bytes, uint32_t *modes, uint32_t *clk_hz)
{
    if (mem_bytes) *mem_bytes = 8192u;
    if (modes) *modes = 0x3u; /* FSM + RISC-V */
    if (clk_hz) *clk_hz = 17500000u;
    return 0;
}

XIP_TEXT int hpwr_ulp_open(uint8_t core_type, uint32_t period_us, bool oneshot, int pid, uint32_t *out)
{
    if (core_type > 1u || (!oneshot && !period_us) || !out) return -EINVAL;
    uint32_t fl = spin_lock_irqsave(&g_hpwr_lock);
    struct hpwr_state *st = hpwr_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hpwr_lock, fl); return -ENOMEM; }
    for (uint32_t i = 0; i < 2u; i++) {
        if (!st->ulp[i].used) {
            struct hpwr_ulp_s *u = &st->ulp[i];
            memset(u, 0, sizeof(*u));
            u->used = 1u; u->core_type = core_type; u->period_us = period_us;
            u->oneshot = oneshot ? 1u : 0u; u->clk_hz = 17500000u;
            u->id = st->next_id++; u->owner = pid;
            *out = u->id;
            spin_unlock_irqrestore(&g_hpwr_lock, fl);
            return 0;
        }
    }
    spin_unlock_irqrestore(&g_hpwr_lock, fl);
    return -ENOSPC;
}

XIP_TEXT int hpwr_ulp_load(uint32_t sid, uint32_t addr, uint32_t len, uint32_t crc32, uint32_t compat_ver)
{
    if (!len || addr > 8192u || len > 8192u - addr) return -EINVAL;
    uint32_t fl = spin_lock_irqsave(&g_hpwr_lock);
    if (!g_hpwr) { spin_unlock_irqrestore(&g_hpwr_lock, fl); return -ENOENT; }
    for (uint32_t i = 0; i < 2u; i++) {
        struct hpwr_ulp_s *u = &g_hpwr->ulp[i];
        if (u->used && u->id == sid) {
            if (u->running) { spin_unlock_irqrestore(&g_hpwr_lock, fl); return -EBUSY; }
            u->prog_addr = addr; u->prog_len = len; u->prog_crc = crc32; u->compat_ver = compat_ver;
            spin_unlock_irqrestore(&g_hpwr_lock, fl);
            return 0;
        }
    }
    spin_unlock_irqrestore(&g_hpwr_lock, fl);
    return -ENOENT;
}

XIP_TEXT int hpwr_ulp_run(uint32_t sid, bool start, uint32_t wdt_ms, uint32_t *st_out)
{
    uint32_t fl = spin_lock_irqsave(&g_hpwr_lock);
    if (!g_hpwr) { spin_unlock_irqrestore(&g_hpwr_lock, fl); return -ENOENT; }
    for (uint32_t i = 0; i < 2u; i++) {
        struct hpwr_ulp_s *u = &g_hpwr->ulp[i];
        if (u->used && u->id == sid) {
            if (start && !u->prog_len) { spin_unlock_irqrestore(&g_hpwr_lock, fl); return -EINVAL; }
            u->running = start ? 1u : 0u;
            u->wdt_ms = wdt_ms;
            if (start) u->runs++;
            if (st_out) *st_out = u->running;
            spin_unlock_irqrestore(&g_hpwr_lock, fl);
            return 0;
        }
    }
    spin_unlock_irqrestore(&g_hpwr_lock, fl);
    return -ENOENT;
}

XIP_TEXT int hpwr_ulp_stop_fence(uint32_t sid, uint32_t *seq_out)
{
    uint32_t fl = spin_lock_irqsave(&g_hpwr_lock);
    if (!g_hpwr) { spin_unlock_irqrestore(&g_hpwr_lock, fl); return -ENOENT; }
    for (uint32_t i = 0; i < 2u; i++) {
        struct hpwr_ulp_s *u = &g_hpwr->ulp[i];
        if (u->used && u->id == sid) {
            u->running = 0u; u->stop_seq++;
            if (seq_out) *seq_out = u->stop_seq;
            spin_unlock_irqrestore(&g_hpwr_lock, fl);
            return 0;
        }
    }
    spin_unlock_irqrestore(&g_hpwr_lock, fl);
    return -ENOENT;
}

XIP_TEXT int hpwr_ulp_mbox_push(uint32_t sid, uint32_t val, uint8_t ovf_pol, uint32_t *seq_out)
{
    uint32_t fl = spin_lock_irqsave(&g_hpwr_lock);
    if (!g_hpwr) { spin_unlock_irqrestore(&g_hpwr_lock, fl); return -ENOENT; }
    for (uint32_t i = 0; i < 2u; i++) {
        struct hpwr_ulp_s *u = &g_hpwr->ulp[i];
        if (u->used && u->id == sid) {
            if (u->mb_cnt >= HPWR_MBOX_SZ) {
                u->mb_drop++;
                if (ovf_pol == 0u) { spin_unlock_irqrestore(&g_hpwr_lock, fl); return -ENOSPC; }
                u->mb_tail = (uint8_t)((u->mb_tail + 1u) % HPWR_MBOX_SZ); u->mb_cnt--;
            }
            u->mbox[u->mb_head] = val;
            u->mb_head = (uint8_t)((u->mb_head + 1u) % HPWR_MBOX_SZ); u->mb_cnt++;
            if (seq_out) *seq_out = u->mb_cnt;
            spin_unlock_irqrestore(&g_hpwr_lock, fl);
            return 0;
        }
    }
    spin_unlock_irqrestore(&g_hpwr_lock, fl);
    return -ENOENT;
}

XIP_TEXT int hpwr_ulp_mbox_pop(uint32_t sid, uint32_t *val_out, uint32_t *drop_out)
{
    uint32_t fl = spin_lock_irqsave(&g_hpwr_lock);
    if (!g_hpwr) { spin_unlock_irqrestore(&g_hpwr_lock, fl); return -ENOENT; }
    for (uint32_t i = 0; i < 2u; i++) {
        struct hpwr_ulp_s *u = &g_hpwr->ulp[i];
        if (u->used && u->id == sid) {
            if (!u->mb_cnt) { spin_unlock_irqrestore(&g_hpwr_lock, fl); return -EAGAIN; }
            if (val_out) *val_out = u->mbox[u->mb_tail];
            u->mb_tail = (uint8_t)((u->mb_tail + 1u) % HPWR_MBOX_SZ); u->mb_cnt--;
            if (drop_out) *drop_out = u->mb_drop;
            spin_unlock_irqrestore(&g_hpwr_lock, fl);
            return 0;
        }
    }
    spin_unlock_irqrestore(&g_hpwr_lock, fl);
    return -ENOENT;
}

XIP_TEXT int hpwr_ulp_sensor_push(uint16_t sample, uint64_t ts_us, uint32_t *cnt_out)
{
    uint32_t fl = spin_lock_irqsave(&g_hpwr_lock);
    struct hpwr_state *st = hpwr_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hpwr_lock, fl); return -ENOMEM; }
    st->shist[st->sh_head] = sample;
    st->shist_ts[st->sh_head] = ts_us;
    st->sh_head = (uint8_t)((st->sh_head + 1u) % HPWR_SHIST_SZ);
    if (st->sh_cnt < HPWR_SHIST_SZ) st->sh_cnt++;
    if (cnt_out) *cnt_out = st->sh_cnt;
    spin_unlock_irqrestore(&g_hpwr_lock, fl);
    return 0;
}

XIP_TEXT int hpwr_ulp_res_reserve(uint32_t gpio_mask, uint32_t adc_mask, bool rtc_i2c, int pid)
{
    uint32_t fl = spin_lock_irqsave(&g_hpwr_lock);
    struct hpwr_state *st = hpwr_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hpwr_lock, fl); return -ENOMEM; }
    if (st->ulp_res_owner && st->ulp_res_owner != pid &&
        ((st->ulp_gpio_mask & gpio_mask) || (st->ulp_adc_mask & adc_mask) || (st->ulp_rtc_i2c && rtc_i2c))) {
        spin_unlock_irqrestore(&g_hpwr_lock, fl); return -EBUSY;
    }
    st->ulp_gpio_mask = gpio_mask; st->ulp_adc_mask = adc_mask;
    st->ulp_rtc_i2c = rtc_i2c ? 1u : 0u; st->ulp_res_owner = pid;
    spin_unlock_irqrestore(&g_hpwr_lock, fl);
    return 0;
}

XIP_TEXT int hpwr_ulp_handoff(uint32_t sid, uint8_t to_cpu, uint32_t *reason)
{
    uint32_t fl = spin_lock_irqsave(&g_hpwr_lock);
    if (!g_hpwr) { spin_unlock_irqrestore(&g_hpwr_lock, fl); return -ENOENT; }
    for (uint32_t i = 0; i < 2u; i++) {
        if (g_hpwr->ulp[i].used && g_hpwr->ulp[i].id == sid) {
            if (to_cpu) g_hpwr->ulp[i].running = 0u;
            if (reason) *reason = g_hpwr->wake_cause_mask;
            spin_unlock_irqrestore(&g_hpwr_lock, fl);
            return 0;
        }
    }
    spin_unlock_irqrestore(&g_hpwr_lock, fl);
    return -ENOENT;
}

XIP_TEXT int hpwr_ulp_wake_cfg(uint32_t deb_ms, uint32_t rl_ms, uint64_t now_ms, bool *allow_out)
{
    uint32_t fl = spin_lock_irqsave(&g_hpwr_lock);
    struct hpwr_state *st = hpwr_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hpwr_lock, fl); return -ENOMEM; }
    st->wake_deb_ms = deb_ms; st->wake_rl_ms = rl_ms;
    bool ok = (st->last_wake_ms == 0u) || (now_ms >= st->last_wake_ms + deb_ms && now_ms >= st->last_wake_ms + rl_ms);
    if (ok) st->last_wake_ms = now_ms;
    if (allow_out) *allow_out = ok;
    spin_unlock_irqrestore(&g_hpwr_lock, fl);
    return 0;
}

XIP_TEXT int hpwr_ulp_cal_clk(uint32_t actual_hz, uint32_t energy_uj, uint32_t *stats_out)
{
    if (!actual_hz) return -EINVAL;
    uint32_t fl = spin_lock_irqsave(&g_hpwr_lock);
    struct hpwr_state *st = hpwr_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hpwr_lock, fl); return -ENOMEM; }
    st->ulp[0].clk_hz = actual_hz;
    st->ulp[0].energy_uj += energy_uj;
    if (stats_out) *stats_out = st->ulp[0].energy_uj;
    spin_unlock_irqrestore(&g_hpwr_lock, fl);
    return 0;
}

/* ---- §26 Power / DFS / Sleep ---- */
XIP_TEXT int hpwr_constraint_open(uint32_t min_mhz, uint32_t max_lat_us, uint32_t dl_ms, int pid, uint32_t *out)
{
    if (min_mhz > 240u || !out) return -EINVAL;
    uint32_t fl = spin_lock_irqsave(&g_hpwr_lock);
    struct hpwr_state *st = hpwr_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hpwr_lock, fl); return -ENOMEM; }
    for (uint32_t i = 0; i < HPWR_MAX; i++) {
        if (!st->cst[i].used) {
            st->cst[i].used = 1u; st->cst[i].min_mhz = min_mhz;
            st->cst[i].max_lat_us = max_lat_us; st->cst[i].dl_ms = dl_ms;
            st->cst[i].id = st->next_id++; st->cst[i].owner = pid;
            *out = st->cst[i].id;
            spin_unlock_irqrestore(&g_hpwr_lock, fl);
            return 0;
        }
    }
    spin_unlock_irqrestore(&g_hpwr_lock, fl);
    return -ENOSPC;
}

XIP_TEXT int hpwr_dfs_admit(uint32_t req_mhz, uint32_t rt_floor, uint32_t *eff_mhz, uint32_t *lat_us)
{
    if (req_mhz != 40u && req_mhz != 80u && req_mhz != 160u && req_mhz != 240u) return -EINVAL;
    uint32_t fl = spin_lock_irqsave(&g_hpwr_lock);
    struct hpwr_state *st = hpwr_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hpwr_lock, fl); return -ENOMEM; }
    uint32_t target = req_mhz > rt_floor ? req_mhz : rt_floor;
    for (uint32_t i = 0; i < HPWR_MAX; i++)
        if (st->cst[i].used && st->cst[i].min_mhz > target) target = st->cst[i].min_mhz;
    if (target <= 40u) target = 40u;
    else if (target <= 80u) target = 80u;
    else if (target <= 160u) target = 160u;
    else target = 240u;
    uint32_t lat = (target == st->cur_mhz) ? 0u : (target > st->cur_mhz ? 120u : 80u);
    st->cur_mhz = target; st->dfs_trans_cnt++;
    if (eff_mhz) *eff_mhz = target;
    if (lat_us) *lat_us = lat;
    spin_unlock_irqrestore(&g_hpwr_lock, fl);
    return 0;
}

XIP_TEXT int hpwr_energy_cfg(uint32_t mw_per_100mhz, uint32_t budget_uj)
{
    uint32_t fl = spin_lock_irqsave(&g_hpwr_lock);
    struct hpwr_state *st = hpwr_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hpwr_lock, fl); return -ENOMEM; }
    st->mw_per_100mhz = mw_per_100mhz; st->energy_budget_uj = budget_uj;
    spin_unlock_irqrestore(&g_hpwr_lock, fl);
    return 0;
}

XIP_TEXT int hpwr_energy_charge(uint8_t cls, uint32_t uj, bool meas, uint32_t *rem_uj, bool *alert)
{
    if (cls >= 8u) return -EINVAL;
    uint32_t fl = spin_lock_irqsave(&g_hpwr_lock);
    struct hpwr_state *st = hpwr_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hpwr_lock, fl); return -ENOMEM; }
    st->energy_used_uj += uj;
    st->energy_by_cls[cls] += uj;
    if (meas) st->energy_meas_uj += uj; else st->energy_est_uj += uj;
    uint32_t rem = st->energy_budget_uj > st->energy_used_uj ? st->energy_budget_uj - st->energy_used_uj : 0u;
    if (rem_uj) *rem_uj = rem;
    if (alert) *alert = (rem == 0u);
    spin_unlock_irqrestore(&g_hpwr_lock, fl);
    return 0;
}

XIP_TEXT int hpwr_sleep_inhib_open(uint32_t ttl_ms, bool psram, bool flash, int pid, uint32_t *out)
{
    if (!out) return -EINVAL;
    uint32_t fl = spin_lock_irqsave(&g_hpwr_lock);
    struct hpwr_state *st = hpwr_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hpwr_lock, fl); return -ENOMEM; }
    for (uint32_t i = 0; i < HPWR_MAX; i++) {
        if (!st->inh[i].used) {
            st->inh[i].used = 1u; st->inh[i].ttl_ms = ttl_ms;
            st->inh[i].psram = psram ? 1u : 0u; st->inh[i].flash = flash ? 1u : 0u;
            st->inh[i].id = st->next_id++; st->inh[i].owner = pid;
            *out = st->inh[i].id;
            spin_unlock_irqrestore(&g_hpwr_lock, fl);
            return 0;
        }
    }
    spin_unlock_irqrestore(&g_hpwr_lock, fl);
    return -ENOSPC;
}

XIP_TEXT int hpwr_sleep_inhib_query(uint32_t now_ms, uint32_t *active_cnt)
{
    uint32_t fl = spin_lock_irqsave(&g_hpwr_lock);
    uint32_t c = 0u;
    if (g_hpwr) {
        for (uint32_t i = 0; i < HPWR_MAX; i++) {
            if (g_hpwr->inh[i].used) {
                if (g_hpwr->inh[i].ttl_ms && now_ms > g_hpwr->inh[i].ttl_ms) g_hpwr->inh[i].used = 0u;
                else c++;
            }
        }
    }
    if (active_cnt) *active_cnt = c;
    spin_unlock_irqrestore(&g_hpwr_lock, fl);
    return 0;
}

XIP_TEXT int hpwr_sleep_prepare(uint32_t wake_mask, uint32_t ret_mask, uint32_t iso_mask, uint32_t *prep_out)
{
    uint32_t fl = spin_lock_irqsave(&g_hpwr_lock);
    struct hpwr_state *st = hpwr_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hpwr_lock, fl); return -ENOMEM; }
    for (uint32_t i = 0; i < HPWR_MAX; i++) {
        if (st->inh[i].used) { st->sleep_aborts++; spin_unlock_irqrestore(&g_hpwr_lock, fl); return -EBUSY; }
    }
    st->wake_cause_mask = wake_mask; st->retention_mask = ret_mask;
    st->gpio_iso_mask = iso_mask; st->wake_pending = 1u;
    if (prep_out) *prep_out = st->prep_acks;
    spin_unlock_irqrestore(&g_hpwr_lock, fl);
    return 0;
}

XIP_TEXT int hpwr_sleep_ack(uint32_t pid, bool ok, uint32_t *aborts_out)
{
    (void)pid;
    uint32_t fl = spin_lock_irqsave(&g_hpwr_lock);
    struct hpwr_state *st = hpwr_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hpwr_lock, fl); return -ENOMEM; }
    if (ok) st->prep_acks++;
    else { st->sleep_aborts++; st->wake_pending = 0u; }
    if (aborts_out) *aborts_out = st->sleep_aborts;
    spin_unlock_irqrestore(&g_hpwr_lock, fl);
    return 0;
}

XIP_TEXT int hpwr_sleep_wake_evt(uint32_t cause_mask, uint64_t ts_us, bool warm_boot, uint32_t *out_mask)
{
    uint32_t fl = spin_lock_irqsave(&g_hpwr_lock);
    struct hpwr_state *st = hpwr_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hpwr_lock, fl); return -ENOMEM; }
    st->wake_cause_mask = cause_mask; st->last_wake_ts_us = ts_us;
    st->warm_boot = warm_boot ? 1u : 0u; st->wake_pending = 0u;
    if (out_mask) *out_mask = st->wake_cause_mask;
    spin_unlock_irqrestore(&g_hpwr_lock, fl);
    return 0;
}

XIP_TEXT int hpwr_ext_pwr_seq(uint8_t rail, bool on, uint8_t dep, uint32_t delay_us)
{
    (void)delay_us;
    if (rail >= 16u || dep >= 16u) return -EINVAL;
    uint32_t fl = spin_lock_irqsave(&g_hpwr_lock);
    struct hpwr_state *st = hpwr_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hpwr_lock, fl); return -ENOMEM; }
    if (on && dep != rail && !(st->rail_state_mask & (1u << dep))) {
        spin_unlock_irqrestore(&g_hpwr_lock, fl); return -EINVAL;
    }
    if (on) st->rail_state_mask |= (1u << rail);
    else st->rail_state_mask &= ~(1u << rail);
    spin_unlock_irqrestore(&g_hpwr_lock, fl);
    return 0;
}

/* ---- §32 Watchdog / Brownout / Fault ---- */
XIP_TEXT int hpwr_wdt_caps(uint32_t *cnt_out, uint32_t *scopes_out)
{
    if (cnt_out) *cnt_out = 4u;
    if (scopes_out) *scopes_out = 0x7u; /* CPU, peripheral, chip */
    return 0;
}

XIP_TEXT int hpwr_wdt_open(uint8_t wdt_id, uint32_t s0, uint32_t s1, uint32_t min_ms, uint8_t scope, int pid, uint32_t *out)
{
    if (wdt_id >= 4u || !s0 || scope > 2u || !out) return -EINVAL;
    uint32_t fl = spin_lock_irqsave(&g_hpwr_lock);
    struct hpwr_state *st = hpwr_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hpwr_lock, fl); return -ENOMEM; }
    if (st->wdt[wdt_id].used && st->wdt[wdt_id].owner != pid) {
        spin_unlock_irqrestore(&g_hpwr_lock, fl); return -EBUSY;
    }
    struct hpwr_wdt_s *w = &st->wdt[wdt_id];
    memset(w, 0, sizeof(*w));
    w->used = 1u; w->wdt_id = wdt_id; w->s0_ms = s0; w->s1_ms = s1;
    w->min_ms = min_ms; w->scope = scope; w->id = st->next_id++; w->owner = pid;
    *out = w->id;
    spin_unlock_irqrestore(&g_hpwr_lock, fl);
    return 0;
}

XIP_TEXT int hpwr_wdt_feed(uint32_t wid, uint32_t now_ms, bool *pre_to)
{
    uint32_t fl = spin_lock_irqsave(&g_hpwr_lock);
    if (!g_hpwr) { spin_unlock_irqrestore(&g_hpwr_lock, fl); return -ENOENT; }
    for (uint32_t i = 0; i < 4u; i++) {
        struct hpwr_wdt_s *w = &g_hpwr->wdt[i];
        if (w->used && w->id == wid) {
            if (w->min_ms && w->feeds && now_ms < w->last_feed + w->min_ms) {
                spin_unlock_irqrestore(&g_hpwr_lock, fl); return -EINVAL;
            }
            bool pt = w->feeds && (now_ms >= w->last_feed + w->s0_ms);
            if (pt) w->pre_to++;
            w->last_feed = now_ms; w->feeds++;
            if (pre_to) *pre_to = pt;
            spin_unlock_irqrestore(&g_hpwr_lock, fl);
            return 0;
        }
    }
    spin_unlock_irqrestore(&g_hpwr_lock, fl);
    return -ENOENT;
}

XIP_TEXT int hpwr_wdt_sleep_sync(uint32_t wid, bool sleep)
{
    uint32_t fl = spin_lock_irqsave(&g_hpwr_lock);
    if (!g_hpwr) { spin_unlock_irqrestore(&g_hpwr_lock, fl); return -ENOENT; }
    for (uint32_t i = 0; i < 4u; i++) {
        if (g_hpwr->wdt[i].used && g_hpwr->wdt[i].id == wid) {
            g_hpwr->wdt[i].asleep = sleep ? 1u : 0u;
            spin_unlock_irqrestore(&g_hpwr_lock, fl);
            return 0;
        }
    }
    spin_unlock_irqrestore(&g_hpwr_lock, fl);
    return -ENOENT;
}

XIP_TEXT int hpwr_fault_record(uint8_t kind, uint32_t bo_mv, uint8_t safe_st, uint8_t dep_id, uint32_t *cnt_out)
{
    (void)dep_id;
    uint32_t fl = spin_lock_irqsave(&g_hpwr_lock);
    struct hpwr_state *st = hpwr_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hpwr_lock, fl); return -ENOMEM; }
    st->fault_cnt++; st->last_fault_kind = kind;
    st->last_bo_mv = bo_mv; st->last_safe_state = safe_st;
    if (cnt_out) *cnt_out = st->fault_cnt;
    spin_unlock_irqrestore(&g_hpwr_lock, fl);
    return 0;
}

/* ---- §33 Thermal ---- */
XIP_TEXT int hpwr_therm_cfg(uint8_t range_id, int32_t thresh_c, int pid, uint32_t *out)
{
    if (range_id > 4u || !out) return -EINVAL;
    uint32_t fl = spin_lock_irqsave(&g_hpwr_lock);
    struct hpwr_state *st = hpwr_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hpwr_lock, fl); return -ENOMEM; }
    st->therm_range = range_id; st->therm_thresh_c = thresh_c;
    st->therm_owner = (uint32_t)pid; *out = st->next_id++;
    spin_unlock_irqrestore(&g_hpwr_lock, fl);
    return 0;
}

XIP_TEXT int hpwr_therm_sample(int32_t raw, uint64_t ts_us, int32_t *cal_c, bool *cons)
{
    uint32_t fl = spin_lock_irqsave(&g_hpwr_lock);
    struct hpwr_state *st = hpwr_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hpwr_lock, fl); return -ENOMEM; }
    int32_t c = (raw * 4386) / 10000 - 27; /* ESP32-S3 linear approximation */
    st->therm_last_c = c; st->therm_ts_us = ts_us;
    if (cal_c) *cal_c = c;
    if (cons) *cons = (st->therm_thresh_c && c >= st->therm_thresh_c);
    spin_unlock_irqrestore(&g_hpwr_lock, fl);
    return 0;
}

/* ---- §34 Silicon & §35 Protection ---- */
XIP_TEXT int hpwr_silicon_dispatch(uint8_t maj, uint8_t min, uint32_t *cal_flags, uint32_t *errata)
{
    if (cal_flags) *cal_flags = (maj > 0u || min >= 1u) ? 0x7u : 0x3u;
    if (errata) *errata = (maj == 0u && min == 0u) ? 0x3u : 0x1u;
    return 0;
}

XIP_TEXT int hpwr_prot_guard(uint32_t kstack_min, uint32_t ustack_min, uint8_t fault_cls, uint32_t *iso_out)
{
    uint32_t fl = spin_lock_irqsave(&g_hpwr_lock);
    struct hpwr_state *st = hpwr_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hpwr_lock, fl); return -ENOMEM; }
    if (kstack_min < 256u || ustack_min < 256u || fault_cls >= 2u) st->prot_iso_cnt++;
    if (iso_out) *iso_out = st->prot_iso_cnt;
    spin_unlock_irqrestore(&g_hpwr_lock, fl);
    return 0;
}

XIP_TEXT int hpwr_reg_meta(uint32_t addr, uint32_t *se_out, bool *user_ok)
{
    bool is_periph = (addr >= 0x60000000u && addr < 0x600d0000u);
    if (se_out) *se_out = is_periph ? 0x3u : 0x0u; /* read-clear / write-trigger */
    if (user_ok) *user_ok = is_periph;
    return 0;
}

/* ---- §43 Footprint & Config ---- */
XIP_TEXT int hpwr_cfg_budget(uint32_t qd, uint32_t ws, uint32_t pb, bool sm, bool na)
{
    if (!qd || !ws) return -EINVAL;
    uint32_t fl = spin_lock_irqsave(&g_hpwr_lock);
    struct hpwr_state *st = hpwr_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hpwr_lock, fl); return -ENOMEM; }
    st->cfg_qdepth = qd; st->cfg_wrk_stack = ws; st->cfg_pool_b = pb;
    st->cfg_flags = (sm ? 1u : 0u) | (na ? 2u : 0u);
    spin_unlock_irqrestore(&g_hpwr_lock, fl);
    return 0;
}

XIP_TEXT int hpwr_cfg_driver_state(uint8_t drv_id, bool init, uint32_t *cost_b)
{
    if (drv_id >= 32u) return -EINVAL;
    uint32_t fl = spin_lock_irqsave(&g_hpwr_lock);
    struct hpwr_state *st = hpwr_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hpwr_lock, fl); return -ENOMEM; }
    if (init) st->drv_init_mask |= (1u << drv_id);
    else st->drv_init_mask &= ~(1u << drv_id);
    if (cost_b) *cost_b = init ? 256u : 0u;
    spin_unlock_irqrestore(&g_hpwr_lock, fl);
    return 0;
}

XIP_TEXT int hpwr_cfg_query(uint32_t *flags_out, uint32_t *pool_free)
{
    uint32_t fl = spin_lock_irqsave(&g_hpwr_lock);
    struct hpwr_state *st = hpwr_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hpwr_lock, fl); return -ENOMEM; }
    if (flags_out) *flags_out = st->cfg_flags;
    if (pool_free) *pool_free = st->cfg_pool_b;
    spin_unlock_irqrestore(&g_hpwr_lock, fl);
    return 0;
}

/* ---- §44 Execution Models ---- */
XIP_TEXT int hpwr_model_open(uint8_t kind, uint32_t p0, uint32_t p1, int pid, uint32_t *out)
{
    if (kind > 10u || !out) return -EINVAL;
    uint32_t fl = spin_lock_irqsave(&g_hpwr_lock);
    struct hpwr_state *st = hpwr_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hpwr_lock, fl); return -ENOMEM; }
    for (uint32_t i = 0; i < HPWR_MAX; i++) {
        if (!st->mod[i].used) {
            st->mod[i].used = 1u; st->mod[i].kind = kind;
            st->mod[i].p0 = p0; st->mod[i].p1 = p1; st->mod[i].iters = 0u;
            st->mod[i].id = st->next_id++; st->mod[i].owner = pid;
            *out = st->mod[i].id;
            spin_unlock_irqrestore(&g_hpwr_lock, fl);
            return 0;
        }
    }
    spin_unlock_irqrestore(&g_hpwr_lock, fl);
    return -ENOSPC;
}

XIP_TEXT int hpwr_model_step(uint32_t mid, uint32_t cnt, uint32_t *it_out)
{
    uint32_t fl = spin_lock_irqsave(&g_hpwr_lock);
    if (!g_hpwr) { spin_unlock_irqrestore(&g_hpwr_lock, fl); return -ENOENT; }
    for (uint32_t i = 0; i < HPWR_MAX; i++) {
        if (g_hpwr->mod[i].used && g_hpwr->mod[i].id == mid) {
            g_hpwr->mod[i].iters += cnt;
            if (it_out) *it_out = g_hpwr->mod[i].iters;
            spin_unlock_irqrestore(&g_hpwr_lock, fl);
            return 0;
        }
    }
    spin_unlock_irqrestore(&g_hpwr_lock, fl);
    return -ENOENT;
}

/* ---- §45 Runtime Telemetry ---- */
XIP_TEXT int hpwr_perf_ctrl(uint8_t evt, bool start, uint32_t val, uint32_t *out0)
{
    if (evt >= 8u) return -EINVAL;
    uint32_t fl = spin_lock_irqsave(&g_hpwr_lock);
    struct hpwr_state *st = hpwr_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hpwr_lock, fl); return -ENOMEM; }
    if (start) { st->perf_run_mask |= (uint8_t)(1u << evt); st->perf_cnt[evt] += val; }
    else st->perf_run_mask &= (uint8_t)~(1u << evt);
    if (out0) *out0 = st->perf_cnt[evt];
    spin_unlock_irqrestore(&g_hpwr_lock, fl);
    return 0;
}

XIP_TEXT void hpwr_release_pid(int pid)
{
    if (pid <= 0) return;
    uint32_t fl = spin_lock_irqsave(&g_hpwr_lock);
    if (!g_hpwr) { spin_unlock_irqrestore(&g_hpwr_lock, fl); return; }
    for (uint32_t i = 0; i < 2u; i++)
        if (g_hpwr->ulp[i].used && g_hpwr->ulp[i].owner == pid) g_hpwr->ulp[i].used = 0u;
    if (g_hpwr->ulp_res_owner == pid) {
        g_hpwr->ulp_res_owner = 0; g_hpwr->ulp_gpio_mask = 0u; g_hpwr->ulp_adc_mask = 0u; g_hpwr->ulp_rtc_i2c = 0u;
    }
    for (uint32_t i = 0; i < HPWR_MAX; i++) {
        if (g_hpwr->cst[i].used && g_hpwr->cst[i].owner == pid) g_hpwr->cst[i].used = 0u;
        if (g_hpwr->inh[i].used && g_hpwr->inh[i].owner == pid) g_hpwr->inh[i].used = 0u;
        if (g_hpwr->mod[i].used && g_hpwr->mod[i].owner == pid) g_hpwr->mod[i].used = 0u;
    }
    for (uint32_t i = 0; i < 4u; i++)
        if (g_hpwr->wdt[i].used && g_hpwr->wdt[i].owner == pid) g_hpwr->wdt[i].used = 0u;
    spin_unlock_irqrestore(&g_hpwr_lock, fl);
}

#ifndef HOST_TEST
static XIP_TEXT int hwpwr_ioctl(void *priv, struct vfs_file *f, uint32_t cmd, void *arg)
{
    (void)priv; (void)f;
    if (!arg) return -EINVAL;
    struct proc *p = proc_current();
    int pid = p ? p->pid : 0;
    struct dyad_hpwr_req *r = arg;
    switch (cmd) {
    case DYAD_HPWR_ULP_OP:
        if (r->op == 0u) { uint32_t c = 0; return hpwr_ulp_caps(&r->out0, &r->out1, &c); }
        if (r->op == 1u) return hpwr_ulp_open((uint8_t)r->arg0, r->arg1, r->arg2 != 0u, pid, &r->out0);
        if (r->op == 2u) return hpwr_ulp_load(r->arg0, r->arg1 & 0xffffu, r->arg1 >> 16, r->arg2, 1u);
        if (r->op == 3u) return hpwr_ulp_run(r->arg0, r->arg1 != 0u, r->arg2, &r->out0);
        if (r->op == 4u) return hpwr_ulp_stop_fence(r->arg0, &r->out0);
        if (r->op == 5u) return hpwr_ulp_mbox_push(r->arg0, r->arg1, (uint8_t)r->arg2, &r->out0);
        if (r->op == 6u) return hpwr_ulp_mbox_pop(r->arg0, &r->out0, &r->out1);
        if (r->op == 7u) return hpwr_ulp_res_reserve(r->arg0, r->arg1, r->arg2 != 0u, pid);
        return hpwr_ulp_handoff(r->arg0, (uint8_t)r->arg1, &r->out0);
    case DYAD_HPWR_PM_OP:
        if (r->op == 0u) return hpwr_constraint_open(r->arg0, r->arg1, r->arg2, pid, &r->out0);
        if (r->op == 1u) return hpwr_dfs_admit(r->arg0 ? r->arg0 : 160u, r->arg1, &r->out0, &r->out1);
        if (r->op == 2u) return hpwr_energy_cfg(r->arg0, r->arg1);
        if (r->op == 3u) { bool al = false; int rc = hpwr_energy_charge((uint8_t)r->arg0, r->arg1, r->arg2 != 0u, &r->out0, &al); r->out1 = al ? 1u : 0u; return rc; }
        if (r->op == 4u) return hpwr_sleep_inhib_open(r->arg0, (r->arg1 & 1u) != 0u, (r->arg1 & 2u) != 0u, pid, &r->out0);
        if (r->op == 5u) return hpwr_sleep_prepare(r->arg0, r->arg1, r->arg2, &r->out0);
        if (r->op == 6u) return hpwr_sleep_wake_evt(r->arg0, r->arg1, r->arg2 != 0u, &r->out0);
        return hpwr_ext_pwr_seq((uint8_t)r->arg0, r->arg1 != 0u, (uint8_t)r->arg2, 100u);
    case DYAD_HPWR_WDT_THM_OP:
        if (r->op == 0u) return hpwr_wdt_caps(&r->out0, &r->out1);
        if (r->op == 1u) return hpwr_wdt_open((uint8_t)r->arg0, r->arg1 ? r->arg1 : 1000u, r->arg2, 0u, 0u, pid, &r->out0);
        if (r->op == 2u) { bool pt = false; int rc = hpwr_wdt_feed(r->arg0, r->arg1, &pt); r->out0 = pt ? 1u : 0u; return rc; }
        if (r->op == 3u) return hpwr_fault_record((uint8_t)r->arg0, r->arg1, (uint8_t)r->arg2, 0u, &r->out0);
        if (r->op == 4u) return hpwr_therm_cfg((uint8_t)r->arg0, (int32_t)r->arg1, pid, &r->out0);
        if (r->op == 5u) { int32_t c = 0; bool cs = false; int rc = hpwr_therm_sample((int32_t)r->arg0, r->arg1, &c, &cs); r->out0 = (uint32_t)c; r->out1 = cs ? 1u : 0u; return rc; }
        return hpwr_silicon_dispatch((uint8_t)r->arg0, (uint8_t)r->arg1, &r->out0, &r->out1);
    case DYAD_HPWR_CFG_MOD_OP:
        if (r->op == 0u) return hpwr_cfg_budget(r->arg0 ? r->arg0 : 16u, r->arg1 ? r->arg1 : 1792u, r->arg2, false, false);
        if (r->op == 1u) return hpwr_cfg_driver_state((uint8_t)r->arg0, r->arg1 != 0u, &r->out0);
        if (r->op == 2u) return hpwr_model_open((uint8_t)r->arg0, r->arg1, r->arg2, pid, &r->out0);
        if (r->op == 3u) return hpwr_model_step(r->arg0, r->arg1 ? r->arg1 : 1u, &r->out0);
        if (r->op == 4u) return hpwr_perf_ctrl((uint8_t)r->arg0, r->arg1 != 0u, r->arg2, &r->out0);
        return hpwr_prot_guard(r->arg0, r->arg1, (uint8_t)r->arg2, &r->out0);
    default:
        return -ENOTTY;
    }
}

static const struct dev_ops hwpwr_ops = { .ioctl = hwpwr_ioctl };
static int hwpwr_dev_init(void) { return dev_register("hwpwr", &hwpwr_ops, NULL, DEV_F_LOCAL_ONLY); }
driver_initcall(hwpwr_dev_init);
#endif
