/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef DYAD_RES_BROKER_H
#define DYAD_RES_BROKER_H

#include <dyad/kernel.h>

enum rb_res_kind {
    RB_RES_CPU = 0,
    RB_RES_MEM,
    RB_RES_DMA,
    RB_RES_ACCEL,
    RB_RES_TIMER,
    RB_RES_PWM,
    RB_RES_PCNT,
    RB_RES_BUS,
    RB_RES_POWER,
    RB_RES_STORAGE,
    RB_RES_COUNT
};

struct dyad_app_profile {
    uint32_t mem_bytes;
    uint32_t dma_channels;
    uint32_t accel_mask;
    uint32_t power_mw_cap;
    uint32_t rt_period_us;
    uint32_t rt_budget_us;
};

void rb_init(void);
void rb_release_pid(int pid);
int  rb_hw_acquire(enum rb_res_kind kind, uint32_t unit_id, int pid, uint32_t ttl_ms);
int  rb_hw_release(enum rb_res_kind kind, uint32_t unit_id, int pid);
int  rb_hw_revoke(enum rb_res_kind kind, uint32_t unit_id);
int  rb_query_res(enum rb_res_kind kind, uint32_t unit_id, int *owner_pid_out);

/* Transactional multi-resource admission (rollback only frees newly created leases) */
int  rb_tx_begin(int pid);
int  rb_tx_add(int tx_id, enum rb_res_kind kind, uint32_t unit_id, uint32_t ttl_ms);
int  rb_tx_commit(int tx_id);
void rb_tx_rollback(int tx_id);

/* System-wide dependency graph & real graph-traversing deadline propagation */
int  rb_dep_add(uint32_t from_tag, uint32_t to_tag);
bool rb_dep_has_cycle(uint32_t from_tag, uint32_t to_tag);
int  rb_deadline_propagate(uint32_t src_tag, ktime_t dl_us, ktime_t *out_dl);

/* Per-core RT periodic utilization admission (Liu-Layland bound, PID-owned) */
int  rb_rt_admit_core_pid(int pid, int core, uint32_t period_us, uint32_t runtime_us);
int  rb_rt_admit_core(int core, uint32_t period_us, uint32_t runtime_us);
int  rb_rt_admit(uint32_t period_us, uint32_t runtime_us);
void rb_rt_release(uint32_t period_us, uint32_t runtime_us);
void rb_rt_release_core(int core, uint32_t period_us, uint32_t runtime_us);
struct rb_rt_report {
    uint32_t util_x1000;
    uint32_t irq_x1000;
    uint32_t mem_bw_x1000;
    uint32_t effective_bound_x1000;
    uint32_t max_wcet_us;
    uint32_t max_blocking_us;
    bool     schedulable;
};
void rb_rt_record_exec(int pid, uint32_t dur_us);
void rb_rt_record_exec_core(int pid, int core, uint32_t dur_us);
int  rb_rt_sched_analyze(int core, uint32_t irq_x1000, uint32_t mem_bw_x1000,
                         uint32_t max_blocking_us, struct rb_rt_report *out);

/* Application resource profile & global pressure / energy governor */
int  rb_apply_profile(int pid, const struct dyad_app_profile *prof);
int  rb_pressure_mitigate(uint8_t cpu_pct, uint8_t mem_pct, uint8_t io_pct);
uint32_t rb_energy_select_mhz(uint8_t cpu_load, uint32_t budget_mw, uint32_t next_event_us);
void rb_energy_charge(int pid, uint32_t uj);
uint64_t rb_energy_get_uj(int pid);

/* DMA bandwidth reservation & timer coalescing */
int  rb_dma_bw_reserve(int pid, uint32_t kbps);
void rb_dma_bw_release(int pid);
uint32_t rb_timer_coalesce_us(uint32_t deadline_us, uint32_t window_us);

#endif
