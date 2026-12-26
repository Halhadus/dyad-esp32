/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <dyad/kernel.h>
#include <dyad/cap_pwr_rf.h>

/* ---- §25 ULP & RTC ---- */
int ulp_partition_validate(const struct dyad_ulp_mem_part *p, uint32_t rtc_total)
{
    if (!p || !rtc_total) return -EINVAL;
    if (p->prog_off + p->prog_len > rtc_total || p->prog_off + p->prog_len < p->prog_off) return -ERANGE;
    if (p->mbox_off + p->mbox_len > rtc_total || p->mbox_off + p->mbox_len < p->mbox_off) return -ERANGE;
    if (p->hist_off + p->hist_len > rtc_total || p->hist_off + p->hist_len < p->hist_off) return -ERANGE;
    if (p->prog_off < p->mbox_off + p->mbox_len && p->mbox_off < p->prog_off + p->prog_len) return -EBUSY;
    if (p->prog_off < p->hist_off + p->hist_len && p->hist_off < p->prog_off + p->prog_len) return -EBUSY;
    if (p->mbox_off < p->hist_off + p->hist_len && p->hist_off < p->mbox_off + p->mbox_len) return -EBUSY;
    return 0;
}

bool ulp_wake_rate_allow(struct dyad_ulp_wake_desc *w, uint64_t now_ms)
{
    if (!w) return false;
    if (w->min_interval_ms && w->last_wake_ms && now_ms < w->last_wake_ms + w->min_interval_ms)
        return false;
    w->last_wake_ms = now_ms;
    w->wake_count++;
    return true;
}

int ulp_arbitrate_core(uint8_t active_mode, uint8_t req_mode)
{
    /* ESP32-S3 cannot run ULP-FSM and ULP-RISC-V simultaneously */
    if (active_mode != 0u && active_mode != req_mode) return -EBUSY;
    return 0;
}

/* ---- §26 Power, DFS & Sleep ---- */
uint32_t pwr_agg_min_mhz(const struct dyad_pwr_constraint *cs, uint32_t n, uint64_t now_us)
{
    uint32_t floor = 40u;
    for (uint32_t i = 0; cs && i < n; i++) {
        if (!cs[i].active) continue;
        if (cs[i].expire_us && now_us >= cs[i].expire_us) continue;
        if (cs[i].min_mhz > floor) floor = cs[i].min_mhz;
    }
    return floor;
}

bool pwr_sleep_inhibited(const struct dyad_pwr_constraint *cs, uint32_t n, uint64_t now_us, uint32_t *lat_cap_out)
{
    bool inh = false;
    uint32_t lat = 0u;
    for (uint32_t i = 0; cs && i < n; i++) {
        if (!cs[i].active) continue;
        if (cs[i].expire_us && now_us >= cs[i].expire_us) continue;
        if (cs[i].inhibit_sleep) inh = true;
        if (cs[i].max_sleep_lat_us && (!lat || cs[i].max_sleep_lat_us < lat))
            lat = cs[i].max_sleep_lat_us;
    }
    if (lat_cap_out) *lat_cap_out = lat;
    return inh;
}

bool pwr_sleep_worth_it(uint32_t idle_us, uint32_t entry_lat_us, uint32_t active_mw, uint32_t sleep_mw, uint32_t entry_uj)
{
    if (idle_us <= entry_lat_us || active_mw <= sleep_mw) return false;
    uint64_t saved_uj = ((uint64_t)(active_mw - sleep_mw) * (uint64_t)(idle_us - entry_lat_us)) / 1000ull;
    return saved_uj > (uint64_t)entry_uj;
}

int pwr_wake_compose(uint32_t *mask_io, uint32_t src_bit, bool conflict_check)
{
    if (!mask_io || !src_bit) return -EINVAL;
    if (conflict_check && (*mask_io & src_bit)) return -EBUSY;
    *mask_io |= src_bit;
    return 0;
}

/* ---- §27 Wireless ---- */
int rf_tx_pwr_clamp(int8_t req_dbm)
{
    if (req_dbm < -12) return -12;
    if (req_dbm > 20) return 20;
    return req_dbm;
}

int rf_hci_fc_take(struct dyad_hci_fc *fc)
{
    if (!fc) return -EINVAL;
    if (fc->avail_credits == 0u) { fc->drops++; return -EAGAIN; }
    fc->avail_credits--;
    return 0;
}

void rf_hci_fc_give(struct dyad_hci_fc *fc, uint16_t n)
{
    if (!fc) return;
    uint32_t sum = (uint32_t)fc->avail_credits + n;
    fc->avail_credits = sum > fc->max_credits ? fc->max_credits : (uint16_t)sum;
}

int rf_coex_record(struct dyad_rf_coex_stats *st, int winner, bool preempted)
{
    if (!st) return -EINVAL;
    if (winner == 1) st->wifi_grants++;
    else if (winner == 2) st->ble_grants++;
    if (preempted) st->preemptions++;
    return 0;
}
