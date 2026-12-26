/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Core capability extensions: feature extensions (§1), CPU/SMP execution management (§2),
 * compute backend/graph ABI (§3), memory hierarchy policies (§4), PMS/uaccess boundary (§35),
 * board description (§41), footprint/config descriptors (§43), runtime feedback metrics (§45). */
#ifndef DYAD_CAP_CORE_H
#define DYAD_CAP_CORE_H

#include <dyad/kernel.h>
#include <dyad/hwcap.h>

/* §1 Feature Extension Descriptor */
struct dyad_feat_ext {
    uint32_t ext_id;
    uint32_t abi_ver;
    uint32_t flags;
    uint32_t data_size;
};
int feat_ext_register(const struct dyad_feat_ext *ext);
int feat_ext_query(uint32_t ext_id, uint32_t req_ver, struct dyad_feat_ext *out);

/* §2 CPU, SMP & Execution Management */
enum dyad_overrun_pol { OVR_NOTIFY = 0, OVR_THROTTLE = 1, OVR_SUSPEND = 2 };
struct dyad_sched_contract {
    uint64_t abs_release_us;
    uint32_t window_start_us;
    uint32_t window_len_us;
    uint32_t period_us;
    uint32_t phase_us;
    uint32_t budget_us;
    uint32_t max_latency_us;
    uint16_t min_cap_x1000;
    uint8_t  hard_mask;      /* bit0=prio, bit1=dl, bit2=aff, bit3=budget, bit4=energy */
    uint8_t  overrun_pol;    /* enum dyad_overrun_pol */
    uint8_t  preferred_core;
    uint8_t  reserved[3];
};
struct dyad_cpu_res_state {
    int32_t  pid;
    uint8_t  core;
    uint8_t  isolated;
    uint8_t  overrun_cnt;
    uint8_t  reserved;
    uint32_t rem_budget_us;
    uint64_t next_release_us;
    uint64_t norm_exec_us;   /* normalized to 240 MHz */
    uint64_t wall_exec_us;
    uint32_t mem_stall_us;
    uint32_t irq_stall_us;
    uint32_t sync_stall_us;
};
struct dyad_gang_plan {
    int32_t  pid[2];
    uint64_t release_ts_us;
    uint32_t max_skew_us;
    volatile uint32_t arrived_mask;
};
struct dyad_xcore_msg {
    uint32_t op_id;
    uint32_t arg0;
    uint32_t arg1;
    uint8_t  src_core;
    uint8_t  dst_core;
    uint16_t seq;
};
int      sched_contract_validate(const struct dyad_sched_contract *c);
uint64_t sched_next_periodic_release(uint64_t now_us, uint64_t base_us, uint32_t period_us, uint32_t phase_us);
int      sched_budget_consume(struct dyad_cpu_res_state *st, uint32_t wall_us, uint32_t cur_mhz);
int      sched_budget_replenish(struct dyad_cpu_res_state *st, uint32_t budget_us, uint64_t next_us);
int      sched_res_migrate_core(struct dyad_cpu_res_state *st, uint8_t new_core);
int      sched_gang_arrive(struct dyad_gang_plan *g, uint8_t core, uint64_t now_us);
uint32_t sched_migration_cost(uint8_t same_core, uint32_t working_set_bytes, uint8_t psram_backed);
uint8_t  sched_place_workload(uint8_t is_mem_bound, uint8_t is_compute_bound, uint8_t load0, uint8_t load1, uint8_t iso_mask);
int      sched_adaptive_spin_limit(uint32_t est_wait_us, uint8_t online_cores);
int      sched_xcore_enqueue(struct dyad_xcore_msg *ring, uint32_t cap, uint32_t *head, uint32_t tail, const struct dyad_xcore_msg *m);
int      sched_xcore_dequeue(const struct dyad_xcore_msg *ring, uint32_t cap, uint32_t head, uint32_t *tail, struct dyad_xcore_msg *out);
void     sched_stall_add(struct dyad_cpu_res_state *st, uint32_t mem_us, uint32_t irq_us, uint32_t sync_us);
int      sched_compose_policy(const struct dyad_sched_contract *c, uint8_t cur_load, uint32_t *out_mhz_floor);

/* §3 Compute Backend, Job ABI & Graph */
enum dyad_compute_backend { CB_AUTO = 0, CB_CPU = 1, CB_FPU = 2, CB_PIE = 3, CB_DMA = 4 };
#define CB_F_ALLOW_FALLBACK BIT(0)
#define CB_F_ZERO_COPY      BIT(1)
struct dyad_compute_job {
    uint32_t op_id;
    uint32_t in_buf_id;
    uint32_t out_buf_id;
    uint32_t len;
    uint32_t stride;
    uint32_t scratch_bytes;
    uint8_t  backend;       /* enum dyad_compute_backend */
    uint8_t  flags;
    uint8_t  critical_prio;
    uint8_t  reuse_pool_ok;
    int8_t   dep_idx;
    uint8_t  reserved[3];
};
struct dyad_compute_cal {
    uint32_t simd_crossover_bytes;
    uint32_t dma_crossover_bytes;
    uint32_t last_cpu_cyc;
    uint32_t last_pie_cyc;
    uint32_t last_dma_cyc;
};
int      compute_select_backend(const struct dyad_compute_job *j, const struct dyad_compute_cal *cal, enum dyad_compute_backend *out);
int      compute_batch_validate(const struct dyad_compute_job *jobs, uint32_t count, size_t avail_scratch, size_t *need_scratch_out);
void     compute_cal_update(struct dyad_compute_cal *cal, uint32_t size, uint32_t cpu_cyc, uint32_t pie_cyc, uint32_t dma_cyc);
int      compute_graph_critical_path(const struct dyad_compute_job *jobs, const uint32_t *est_us, uint32_t count, uint8_t *order_out);

/* §4 Memory Hierarchy Policies */
#define MM_CAP_CACHE_DIS_SAFE BIT(0)
#define MM_CAP_EXEC           BIT(1)
#define MM_CAP_RTC_RETAIN     BIT(2)
#define MM_CAP_PIE_ALIGN      BIT(3)
#define MM_CAP_DMA_EXT        BIT(4)
#define MM_CAP_MOVABLE        BIT(5)
#define MM_LIFE_SHORT         0u
#define MM_LIFE_LONG          1u
#define MM_LIFE_STREAM        2u
#define MM_LIFE_PERSIST       3u

struct dyad_mm_req {
    size_t   size;
    uint32_t req_caps;
    uint32_t pref_zone;   /* MEM_INTERNAL / MEM_PSRAM */
    uint32_t align;
    uint32_t boundary;    /* 0 or power-of-2 boundary not to cross */
    uint8_t  strict_zone;
    uint8_t  cache_iso;   /* align & pad to 32 B cache line */
    uint8_t  lifetime;
    uint8_t  reserved;
};
struct dyad_mem_reg {
    uintptr_t base;
    size_t    len;
    uint32_t  gen;
    uint32_t  inflight;
    uint8_t   used;
    uint8_t   read_only;
    uint8_t   revoking;
    uint8_t   reserved;
};
struct dyad_rtc_slot {
    uint32_t magic;
    uint32_t gen;
    uint32_t offset;
    uint32_t len;
    uint32_t crc32;
};
int    mm_negotiate_alloc(const struct dyad_mm_req *req, size_t *alloc_len_out, size_t *align_out, uint32_t *flags_out);
bool   mm_crosses_boundary(uintptr_t addr, size_t len, uint32_t boundary);
int    mm_reg_add(struct dyad_mem_reg *tbl, uint32_t cap, uintptr_t base, size_t len, bool ro, uint32_t *gen_out);
int    mm_reg_revoke(struct dyad_mem_reg *tbl, uint32_t cap, uint32_t idx, uint32_t gen);
int    mm_mig_chunk(uint8_t *dst, const uint8_t *src, size_t total, size_t *offset_io, size_t chunk);
int    mm_rtc_layout_check(const struct dyad_rtc_slot *slots, uint32_t count, uint32_t rtc_cap);
uint32_t mm_rtc_slot_crc(const void *data, size_t len);
void   mm_sync_exec_cache(const void *addr, size_t len);

/* §35 Xtensa Protection & Exception ABI */
struct dyad_pms_region {
    uintptr_t base;
    size_t    size;
    uint8_t   perm;    /* bit0=R, bit1=W, bit2=X */
    uint8_t   world;
    uint8_t   active;
    uint8_t   reserved;
};
struct dyad_exc_info {
    uint32_t cause;
    uint32_t vaddr;
    uint32_t epc;
    uint32_t tid;
    uint8_t  recoverable;
    uint8_t  fault_class; /* 0=mem, 1=align, 2=illegal, 3=bus, 4=pms */
    uint16_t reserved;
};
struct dyad_reg_access_rule {
    uint32_t base;
    uint32_t size;
    uint32_t write_mask;
    uint32_t side_effect_flags;
};
int  pms_region_validate(const struct dyad_pms_region *r, const struct dyad_pms_region *existing, uint32_t n);
int  uaccess_validate_nested(uintptr_t outer, size_t outer_len, uintptr_t inner, size_t inner_len);
int  dma_check_registered_range(const struct dyad_mem_reg *r, uintptr_t addr, size_t len);
void exc_classify(uint32_t exccause, uint32_t vaddr, uint32_t epc, uint32_t tid, struct dyad_exc_info *out);
int  reg_rule_check_write(const struct dyad_reg_access_rule *rule, uint32_t offset, uint32_t val, uint32_t *masked_out);
uint32_t reg_atomic_rmw(volatile uint32_t *reg, uint32_t mask, uint32_t val);

/* §41 Board Support & Description */
struct dyad_pin_alias { const char *alias; uint8_t pin; uint8_t safe_lvl; uint8_t dir; uint8_t pull; };
struct dyad_board_desc {
    uint32_t abi_ver;
    uint32_t variant_id;
    uint32_t resv_pin_lo;
    uint32_t resv_pin_hi;
    uint32_t sdmmc_pins_mask;
    uint8_t  usb_has_otg;
    uint8_t  usb_has_host_vbus;
    uint8_t  has_psram;
    uint8_t  reserved;
    int16_t  adc_gain_mv;
    int16_t  adc_offset_mv;
    uint32_t ext_pwr_delay_ms;
    uint32_t ext_rst_pulse_us;
};
int board_get_desc(struct dyad_board_desc *out);
int board_check_pin_conflict(const struct dyad_board_desc *b, uint8_t pin);

/* §43 Footprint & Config Descriptors */
struct dyad_subsys_footprint {
    uint16_t hw_id;
    uint16_t queue_depth;
    uint32_t static_bss;
    uint32_t code_xip;
    uint32_t code_iram;
    uint32_t worker_stack;
    uint8_t  lazy_init;
    uint8_t  static_mode;
    uint16_t reserved;
};
struct dyad_build_cfg {
    uint32_t driver_mask;
    uint32_t feature_mask;
    uint16_t max_procs;
    uint16_t max_threads;
    uint16_t max_fds;
    uint16_t max_dma_reqs;
    uint16_t sram_reserve_bytes;
    uint8_t  ts_width_bits;
    uint8_t  compact_events;
};
void cfg_get_default_build(struct dyad_build_cfg *out);
int  cfg_get_footprint(uint16_t hw_id, struct dyad_subsys_footprint *out);

/* §45 Minimal Runtime Feedback & Perf Counters */
struct dyad_perf_ctr {
    uint32_t event_id;
    uint32_t value;
    uint32_t overflows;
    int32_t  owner_pid;
    uint8_t  active;
    uint8_t  reserved[3];
};
struct dyad_runtime_fb {
    uint32_t cpu_util_pct;
    uint32_t dma_bw_kbps;
    uint32_t dma_queue_delay_us;
    uint32_t dma_occ_pct;
    uint32_t accel_svc_us;
    uint32_t fifo_pressure_pct;
    uint32_t bus_occ_pct;
    uint32_t pool_pressure_pct;
    uint32_t irq_load_pct;
    uint32_t sched_wake_lat_us;
    uint32_t clk_trans_us;
    uint32_t sleep_trans_us;
    uint32_t res_eff_pct;
    uint8_t  stream_sustainable;
    uint8_t  pressure_flags;
    uint16_t reserved;
};
int  perf_ctr_reserve(struct dyad_perf_ctr *c, uint32_t event_id, int pid);
void perf_ctr_sample(struct dyad_perf_ctr *c, uint32_t new_val);
void perf_ctr_release(struct dyad_perf_ctr *c);
uint64_t perf_norm_cycles(uint32_t cycles, uint32_t cur_mhz, uint32_t ref_mhz);
void fb_evaluate(struct dyad_runtime_fb *fb, uint32_t produced_rate, uint32_t consumed_rate, uint32_t used_res, uint32_t reserved_res);
int  cap_format(char *buf, size_t n);

#endif
