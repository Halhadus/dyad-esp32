/* SPDX-License-Identifier: GPL-3.0-or-later */
/* ULP/RTC (§25), Power/DFS/Sleep (§26), and Wireless ABI (§27) capability primitives. */
#ifndef DYAD_CAP_PWR_RF_H
#define DYAD_CAP_PWR_RF_H

#include <dyad/kernel.h>

/* §25 ULP & RTC Domain */
struct dyad_ulp_mem_part {
    uint32_t prog_off;
    uint32_t prog_len;
    uint32_t mbox_off;
    uint32_t mbox_len;
    uint32_t hist_off;
    uint32_t hist_len;
};
struct dyad_ulp_wake_desc {
    uint32_t cause;
    uint32_t debounce_ms;
    uint32_t min_interval_ms;
    uint64_t last_wake_ms;
    uint32_t wake_count;
};
int  ulp_partition_validate(const struct dyad_ulp_mem_part *p, uint32_t rtc_total);
bool ulp_wake_rate_allow(struct dyad_ulp_wake_desc *w, uint64_t now_ms);
int  ulp_arbitrate_core(uint8_t active_mode, uint8_t req_mode);

/* §26 Power Management, DFS & Sleep */
struct dyad_pwr_constraint {
    int32_t  pid;
    uint32_t min_mhz;
    uint32_t max_sleep_lat_us;
    uint32_t budget_mw;
    uint64_t expire_us;
    uint8_t  inhibit_sleep;
    uint8_t  active;
    uint16_t reserved;
};
struct dyad_sleep_plan {
    uint32_t wake_mask;
    uint32_t est_entry_lat_us;
    uint32_t min_breakeven_us;
    uint8_t  cstate;
    uint8_t  retain_rtc;
    uint8_t  iso_gpio;
    uint8_t  warm_boot;
};
uint32_t pwr_agg_min_mhz(const struct dyad_pwr_constraint *cs, uint32_t n, uint64_t now_us);
bool     pwr_sleep_inhibited(const struct dyad_pwr_constraint *cs, uint32_t n, uint64_t now_us, uint32_t *lat_cap_out);
bool     pwr_sleep_worth_it(uint32_t idle_us, uint32_t entry_lat_us, uint32_t active_mw, uint32_t sleep_mw, uint32_t entry_uj);
int      pwr_wake_compose(uint32_t *mask_io, uint32_t src_bit, bool conflict_check);

/* §27 Wireless Hardware Access (without network stack) */
struct dyad_rf_meta {
    int8_t   rssi_dbm;
    uint8_t  channel;
    uint8_t  rate_idx;
    uint8_t  status;
    uint64_t hw_ts_us;
};
struct dyad_rf_coex_stats {
    uint32_t wifi_grants;
    uint32_t ble_grants;
    uint32_t preemptions;
    uint32_t tx_drops;
    uint32_t resets;
};
struct dyad_hci_fc {
    uint16_t max_credits;
    uint16_t avail_credits;
    uint32_t drops;
};
int  rf_tx_pwr_clamp(int8_t req_dbm);
int  rf_hci_fc_take(struct dyad_hci_fc *fc);
void rf_hci_fc_give(struct dyad_hci_fc *fc, uint16_t n);
int  rf_coex_record(struct dyad_rf_coex_stats *st, int winner, bool preempted);

#endif
