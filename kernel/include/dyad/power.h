/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef DYAD_POWER_H
#define DYAD_POWER_H

#include <dyad/kernel.h>
#include <uapi/dyad/pm.h>
#include <dyad/sync.h>
#include <uapi/dyad/ioctl.h>

extern spinlock_t crypto_hw_lock;

enum cstate {
    CSTATE_C0 = 0,  /* active */
    CSTATE_C1 = 1,  /* waiti clock-gated */
    CSTATE_C3 = 2,  /* lower CPU frequency */
    CSTATE_C6 = 3,  /* light sleep (RTC timer/GPIO wakeup, RAM retained) */
    CSTATE_C8 = 4,  /* deep sleep (RTC slow mem retained, reboot wakeup) */
};

enum power_gov {
    PM_GOV_PERFORMANCE = 0,
    PM_GOV_ONDEMAND    = 1,
    PM_GOV_POWERSAVE   = 2,
    PM_GOV_CONSERVATIVE = 3,
    PM_GOV_LOADUTIL   = 4,
    PM_GOV_USERSPACE   = 5,
};

struct power_stats {
    uint64_t freq_residency_us[4]; /* 40, 80, 160, 240 MHz */
    uint64_t idle_residency_us[5]; /* C0..C8 */
    uint64_t sleep_entries;
    uint32_t est_power_mw;
    uint32_t power_budget_mw;
    uint32_t boost_until_ms;
};

void power_init(void);
void power_core_activity(unsigned core, bool idle);
void power_snapshot(struct dyad_pm_state *state);
void pm_runtime_init(void);
int  pm_runtime_get(unsigned id);
void pm_runtime_put(unsigned id);
int  pm_runtime_policy(unsigned id, unsigned policy);
int  pm_runtime_delay(uint32_t delay_ms);
void pm_runtime_poll(void);
void pm_runtime_snapshot(struct dyad_pm_state *state);
void pm_lock(unsigned id);
void pm_unlock(unsigned id);
void pm_mark_wakeup_source(unsigned id, bool enabled);
int  power_set_cpu_mhz(uint32_t mhz);
uint32_t power_get_cpu_mhz(void);
uint32_t power_get_apb_hz(void);
int  power_set_governor(int gov);
int  power_get_governor(void);
void power_set_qos_mhz(uint32_t min_mhz, uint32_t max_mhz);
void power_boost_ms(uint32_t duration_ms);
void power_set_budget_mw(uint32_t mw);
uint32_t power_estimate_mw(void);
void power_get_stats(struct power_stats *out);
int  power_ctl(int op, uint32_t arg);
void power_idle_enter(int core, ktime_t next_event_us);
uint8_t power_select_cstate(ktime_t next_event_us);
void power_set_max_sleep_latency_us(uint32_t us);
void power_set_auto_park(bool enable);
bool power_boot_restored(void);
void power_poll_dvfs(void);
int  power_enter_sleep(uint8_t cstate, uint32_t wakeup_us);
int  power_suspend_system(uint8_t cstate, uint32_t wakeup_us);
void power_set_retention(uint32_t rtc_mem_mask, bool retain_fast, bool retain_slow);
int  power_set_wakeup_gpio(int pin, int level);
void power_ap_park_service(void);
void power_auto_unpark_if_needed(void);
uint32_t power_estimate_energy_uj(uint32_t mhz, uint32_t dur_us);
uint32_t sched_energy_cost(int core, uint32_t est_us);
uint8_t power_last_cstate(void);
int  power_format(char *buf, size_t n);

void thermal_init(void);
int16_t thermal_read_c10(void);
int16_t thermal_last_c10(void);
int16_t thermal_predicted_c10(void);
uint8_t thermal_pressure_pct(void);
int  thermal_get(struct dyad_thermal *t);
int  thermal_set_trips(const struct dyad_thermal *t);
bool thermal_throttled(void);
void thermal_set_hysteresis(int16_t h_c10);
int  thermal_format(char *buf, size_t n);

#endif
