/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Unified Resource Broker Manager (§36), Deterministic Hard-RT Engine (§38),
 * and Hardware-Oriented Synchronization & IPC Primitives (§39). */
#ifndef DYAD_RT_SYNC_H
#define DYAD_RT_SYNC_H

#include <dyad/kernel.h>

/* §36 Resource Classes (15 hardware classes + generic) */
enum rts_res_class {
    RTS_RES_GPIO = 0,
    RTS_RES_IRQ = 1,
    RTS_RES_CLOCK = 2,
    RTS_RES_RESET = 3,
    RTS_RES_USB_EP = 4,
    RTS_RES_ULP = 5,
    RTS_RES_RTC_MEM = 6,
    RTS_RES_ADC = 7,
    RTS_RES_TOUCH = 8,
    RTS_RES_LCD_CAM = 9,
    RTS_RES_I2S = 10,
    RTS_RES_RMT = 11,
    RTS_RES_CRYPTO = 12,
    RTS_RES_FLASH_MAP = 13,
    RTS_RES_PSRAM_BW = 14,
    RTS_RES_COUNT = 15,
};

#define RTS_MAX_LEASES   16u
#define RTS_MAX_WAITERS  8u
#define RTS_MAX_DEPS     16u
#define RTS_MAX_CONTRACTS 8u
#define RTS_MAX_FENCES   8u
#define RTS_MAX_RINGS    4u
#define RTS_SPSC_CAP     32u
#define RTS_MPSC_CAP     16u
#define RTS_MSGQ_CAP     8u
#define RTS_MAX_KOBJS    16u
#define RTS_MAX_DEFER    8u

enum rts_admit_err {
    RTS_ERR_OK = 0,
    RTS_ERR_CAPACITY = 1,
    RTS_ERR_CONFLICT = 2,
    RTS_ERR_AFFINITY = 3,
    RTS_ERR_DEADLOCK = 4,
    RTS_ERR_DEP_MISSING = 5,
    RTS_ERR_BUDGET = 6,
    RTS_ERR_PREEMPT_DENY = 7,
};

struct rts_lease_info {
    uint32_t lease_id;
    uint32_t gen;
    uint16_t res_class;
    uint16_t unit_id;
    int32_t  owner_pid;
    uint32_t amount;
    uint32_t min_guarantee;
    uint32_t max_limit;
    uint32_t burst_budget;
    uint32_t used_amount;
    uint8_t  prio;
    uint8_t  affinity;
    uint8_t  tentative;
    uint8_t  revoking;
    uint64_t expire_us;
};

struct rts_contract {
    uint32_t id;
    int32_t  owner_pid;
    uint32_t period_us;
    uint32_t wcet_us;
    uint32_t deadline_us;
    uint32_t last_exec_us;
    uint32_t max_exec_us;
    uint32_t min_exec_us;
    uint32_t irq_interf_us;
    uint32_t wq_interf_us;
    uint32_t bus_interf_us;
    uint32_t miss_count;
    uint8_t  prio;
    uint8_t  ceiling_prio;
    uint8_t  irq_affinity;
    uint8_t  miss_policy; /* 0=notify, 1=drop, 2=demote, 3=halt */
    uint8_t  active;
    uint8_t  sleep_exclude;
    uint16_t rsv_mask;    /* bit0=dma, bit1=mem, bit2=clk, bit3=timer */
};

/* §36 Broker Manager API */
int  rts_res_capacity(uint16_t res_class, uint32_t *total_out, uint32_t *used_out, uint32_t *avail_out);
int  rts_res_acquire(uint16_t res_class, uint16_t unit_id, uint32_t amount, uint8_t prio,
                     uint8_t affinity, bool tentative, int pid, uint32_t *lease_out, uint32_t *fail_reason);
int  rts_res_acquire_alt(const uint16_t *classes, uint32_t nclasses, uint32_t amount, uint8_t prio,
                         int pid, uint32_t *lease_out, uint16_t *chosen_class);
int  rts_res_coalloc(const uint16_t *classes, const uint16_t *units, const uint32_t *amounts,
                     uint32_t count, uint8_t prio, int pid, uint32_t *leases_out);
int  rts_res_commit_tentative(uint32_t lease_id, int pid);
int  rts_res_release(uint32_t lease_id, int pid);
int  rts_res_transfer(uint32_t lease_id, int old_pid, int new_pid);
int  rts_res_revoke_graceful(uint32_t lease_id, uint32_t drain_us);
int  rts_res_set_bounds(uint32_t lease_id, int pid, uint32_t min_g, uint32_t max_l, uint32_t burst);
int  rts_res_charge_util(uint32_t lease_id, uint32_t delta);
int  rts_res_dep_add(uint16_t from_cls, uint16_t to_cls);
int  rts_res_wait_enqueue(uint16_t res_class, int pid, uint8_t prio, uint64_t deadline_us);
int  rts_res_reclaim_idle(uint64_t now_us);
int  rts_res_introspect(uint32_t lease_id, struct rts_lease_info *out);
uint32_t rts_res_predict_avail(uint16_t res_class, uint64_t at_us);
int  rts_res_reconcile(uint16_t res_class, uint32_t hw_used);

/* §38 Hard Real-Time & Determinism API */
int  rts_rt_contract_create(uint32_t period_us, uint32_t wcet_us, uint32_t deadline_us,
                            uint8_t prio, uint8_t irq_aff, uint8_t miss_pol, uint16_t rsv_mask,
                            int pid, uint32_t *id_out);
int  rts_rt_rta_fixed_prio(uint32_t *worst_resp_us_out);
int  rts_rt_record_exec(uint32_t id, uint32_t exec_us, uint32_t irq_us, uint32_t wq_us, uint32_t bus_us);
int  rts_rt_pcp_acquire(uint32_t id, uint8_t lock_ceiling, uint8_t *eff_prio_out);
int  rts_rt_pcp_release(uint32_t id, uint8_t *eff_prio_out);
int  rts_rt_set_deterministic(bool enable);
bool rts_rt_sleep_excluded(void);
int  rts_rt_sporadic_admit(uint32_t min_inter_us, uint32_t burst_cnt, uint32_t wcet_us);
int  rts_rt_get_violations(uint32_t id, uint32_t *miss_out, uint32_t *max_exec_out);

/* §39 Hardware-Oriented Sync & IPC API */
int  rts_fence_create(uint32_t target, uint32_t *fid_out);
int  rts_fence_signal(uint32_t fid, uint32_t val);
int  rts_fence_merge(uint32_t fid_a, uint32_t fid_b, uint32_t *merged_out);
int  rts_fence_wait(const uint32_t *fids, uint32_t count, bool wait_all, uint32_t *ready_idx_out);
int  rts_evflag_post(uint32_t mask);
uint32_t rts_evflag_wait(uint32_t mask, bool wait_all, bool auto_clear);
int  rts_spsc_push(uint32_t val);
int  rts_spsc_pop(uint32_t *val_out);
int  rts_mpsc_push(uint32_t ev);
int  rts_mpsc_pop(uint32_t *ev_out);
int  rts_msgq_send(uint32_t buf_handle, uint64_t deadline_us, uint8_t prio);
int  rts_msgq_recv(uint32_t *buf_handle_out, uint32_t *wm_alert_out);
int  rts_kobj_alloc(uint32_t kind, int pid, uint32_t *handle_out, uint32_t *gen_out);
int  rts_kobj_transfer(uint32_t handle, int from_pid, int to_pid);
int  rts_barrier_init(uint32_t parties);
int  rts_barrier_arrive(uint32_t party_id, uint32_t timeout_us);
int  rts_seqlock_write(uint32_t val);
uint32_t rts_seqlock_read(uint32_t *retries_out);
int  rts_defer_push(uint32_t resource_id, uint64_t ready_seq);
int  rts_defer_drain(uint64_t current_seq);
void rts_memory_fence(void);

void rts_release_pid(int pid);

#endif
