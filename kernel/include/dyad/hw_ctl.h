/* SPDX-License-Identifier: GPL-3.0-or-later */
/* CPU/SMP Policy (§2), Compute Job ABI (§3), Memory Hierarchy (§4),
 * GPIO/Pin Control (§8), Clock/Reset/Power (§9), and Timer Objects (§10). */
#ifndef DYAD_HW_CTL_H
#define DYAD_HW_CTL_H

#include <dyad/kernel.h>

#define HWC_MAX_COMPUTE 8u
#define HWC_MAX_MEMDESC 12u
#define HWC_MAX_TIMERS  8u
#define HWC_MAX_CLKS    16u
#define HWC_MAX_PWRDOM  8u

/* §2 CPU/SMP */
int  hwc_cpu_set_policy(uint8_t core, bool isolated, uint32_t min_mhz, uint32_t max_mhz, uint32_t win_us);
int  hwc_cpu_pick_core(uint8_t pref_mask, bool latency_sens, bool simd_heavy, uint8_t *core_out);

/* §3 Compute Job ABI */
int  hwc_compute_submit(uint8_t op, uint8_t backend_hint, uint32_t bytes, uint32_t dep_id, uint32_t *id_out, uint32_t *cost_us_out);
int  hwc_compute_complete(uint32_t job_id, uint32_t actual_us);

/* §4 Memory Hierarchy */
int  hwc_mem_admit(uint32_t bytes, uint32_t req_caps, bool strict_zone, uint32_t *desc_id_out, uint32_t *zone_out);
int  hwc_mem_release(uint32_t desc_id);
int  hwc_mem_frag_stats(uint32_t *used_int_out, uint32_t *used_psram_out, uint32_t *active_out);

/* §8 GPIO / Pinmux */
int  hwc_gpio_claim_group(uint32_t mask_lo, uint32_t mask_hi, int pid);
int  hwc_gpio_atomic_set_clr(uint32_t set_mask, uint32_t clr_mask, uint32_t *state_out);
int  hwc_gpio_cfg_pin(uint8_t pin, uint8_t drive, uint8_t pull, uint8_t edge, bool open_drain, bool hold, bool wakeup);
int  hwc_gpio_get_caps(uint8_t pin, uint32_t *caps_out);

/* §9 Clock / Reset / Power Domains */
int  hwc_clk_set_parent(uint8_t clk_id, uint8_t parent_id, uint32_t div, uint32_t *actual_hz_out);
int  hwc_clk_gate(uint8_t clk_id, bool enable, uint32_t *refcnt_out);
int  hwc_pwr_domain_ref(uint8_t dom_id, bool get, uint32_t *refcnt_out);
int  hwc_rst_pulse(uint8_t dom_id, bool hold);

/* §10 Timer Objects */
int  hwc_timer_alloc(uint8_t mode, uint64_t period_us, bool reserved, int pid, uint32_t *tid_out);
int  hwc_timer_fire(uint32_t tid, uint64_t now_us, uint64_t *next_alarm_out);
int  hwc_timer_free(uint32_t tid, int pid);

void hwc_release_pid(int pid);

#endif
