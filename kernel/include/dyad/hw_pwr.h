/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Stateful Power, ULP/RTC, Watchdog, Thermal, Silicon, Protection, Footprint,
 * Execution Models & Telemetry (§25, §26, §32-§35, §43-§45). */
#ifndef DYAD_HW_PWR_H
#define DYAD_HW_PWR_H

#include <dyad/kernel.h>

/* §25 ULP-FSM / ULP-RISC-V / RTC Domain */
int hpwr_ulp_caps(uint32_t *mem_bytes, uint32_t *modes, uint32_t *clk_hz);
int hpwr_ulp_open(uint8_t core_type, uint32_t period_us, bool oneshot, int pid, uint32_t *sid_out);
int hpwr_ulp_load(uint32_t sid, uint32_t addr, uint32_t len, uint32_t crc32, uint32_t compat_ver);
int hpwr_ulp_run(uint32_t sid, bool start, uint32_t wdt_ms, uint32_t *state_out);
int hpwr_ulp_stop_fence(uint32_t sid, uint32_t *stopped_seq);
int hpwr_ulp_mbox_push(uint32_t sid, uint32_t val, uint8_t ovf_pol, uint32_t *seq_out);
int hpwr_ulp_mbox_pop(uint32_t sid, uint32_t *val_out, uint32_t *dropped_out);
int hpwr_ulp_sensor_push(uint16_t sample, uint64_t ts_us, uint32_t *cnt_out);
int hpwr_ulp_res_reserve(uint32_t gpio_mask, uint32_t adc_mask, bool rtc_i2c, int pid);
int hpwr_ulp_handoff(uint32_t sid, uint8_t to_cpu, uint32_t *wake_reason);
int hpwr_ulp_wake_cfg(uint32_t debounce_ms, uint32_t rate_limit_ms, uint64_t now_ms, bool *allow_out);
int hpwr_ulp_cal_clk(uint32_t actual_hz, uint32_t energy_uj, uint32_t *stats_out);

/* §26 Power Management, DFS & Sleep */
int hpwr_constraint_open(uint32_t min_mhz, uint32_t max_lat_us, uint32_t deadline_ms, int pid, uint32_t *cid_out);
int hpwr_dfs_admit(uint32_t req_mhz, uint32_t rt_floor_mhz, uint32_t *eff_mhz, uint32_t *lat_us);
int hpwr_energy_cfg(uint32_t mw_per_100mhz, uint32_t budget_uj);
int hpwr_energy_charge(uint8_t res_cls, uint32_t uj, bool measured, uint32_t *rem_uj, bool *alert_out);
int hpwr_sleep_inhib_open(uint32_t ttl_ms, bool psram_pin, bool flash_pin, int pid, uint32_t *iid_out);
int hpwr_sleep_inhib_query(uint32_t now_ms, uint32_t *active_cnt);
int hpwr_sleep_prepare(uint32_t wake_mask, uint32_t retention_mask, uint32_t gpio_iso_mask, uint32_t *prep_out);
int hpwr_sleep_ack(uint32_t pid, bool ok, uint32_t *aborted_out);
int hpwr_sleep_wake_evt(uint32_t cause_mask, uint64_t ts_us, bool warm_boot, uint32_t *out_mask);
int hpwr_ext_pwr_seq(uint8_t rail_id, bool on, uint8_t dep_rail, uint32_t delay_us);

/* §32 Watchdog, Brownout & Fault Containment */
int hpwr_wdt_caps(uint32_t *cnt_out, uint32_t *scopes_out);
int hpwr_wdt_open(uint8_t wdt_id, uint32_t stage0_ms, uint32_t stage1_ms, uint32_t min_feed_ms, uint8_t scope, int pid, uint32_t *wid_out);
int hpwr_wdt_feed(uint32_t wid, uint32_t now_ms, bool *pre_timeout_out);
int hpwr_wdt_sleep_sync(uint32_t wid, bool entering_sleep);
int hpwr_fault_record(uint8_t kind, uint32_t brownout_mv, uint8_t safe_state, uint8_t dep_id, uint32_t *cnt_out);

/* §33 Thermal */
int hpwr_therm_cfg(uint8_t range_id, int32_t thresh_c, int pid, uint32_t *tid_out);
int hpwr_therm_sample(int32_t raw, uint64_t ts_us, int32_t *cal_c_out, bool *consolidate_out);

/* §34 Silicon & §35 Protection */
int hpwr_silicon_dispatch(uint8_t rev_major, uint8_t rev_minor, uint32_t *cal_flags, uint32_t *errata_out);
int hpwr_prot_guard(uint32_t kstack_min, uint32_t ustack_min, uint8_t fault_cls, uint32_t *isolated_out);
int hpwr_reg_meta(uint32_t addr, uint32_t *side_eff_out, bool *user_ok_out);

/* §43 Footprint & Config */
int hpwr_cfg_budget(uint32_t q_depth, uint32_t wrk_stack, uint32_t pool_bytes, bool static_mode, bool no_alloc);
int hpwr_cfg_driver_state(uint8_t drv_id, bool init, uint32_t *cost_b);
int hpwr_cfg_query(uint32_t *flags_out, uint32_t *pool_free_out);

/* §44 General Execution Models */
int hpwr_model_open(uint8_t model_kind, uint32_t param0, uint32_t param1, int pid, uint32_t *mid_out);
int hpwr_model_step(uint32_t mid, uint32_t count, uint32_t *iters_out);

/* §45 Runtime Telemetry */
int hpwr_perf_ctrl(uint8_t evt_id, bool start, uint32_t val, uint32_t *out0);

void hpwr_release_pid(int pid);

#endif
