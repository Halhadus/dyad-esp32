/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Crypto Lifecycle (§28), Entropy (§29), Fault Containment (§32), Thermal (§33),
 * eFuse/Silicon (§34), Protection Boundaries (§35), Footprint Config (§43),
 * and Runtime Telemetry / Perf Counters (§45). */
#ifndef DYAD_HW_SEC_H
#define DYAD_HW_SEC_H

#include <dyad/kernel.h>

#define HWS_KEY_SLOTS   8u
#define HWS_PROT_MAX    8u
#define HWS_PERF_MAX    8u
#define HWS_SUBSYS_MAX  16u

/* §28 Crypto Key & Session Vault */
struct hws_key_meta {
    uint8_t  used;
    uint8_t  exportable;
    uint8_t  efuse_bound;
    uint8_t  alg;
    uint16_t key_bits;
    uint16_t rsv;
    uint32_t key_id;
    uint32_t gen;
    int32_t  owner_pid;
    uint32_t usage_bytes;
    uint32_t quota_bytes;
};

/* §35 Protection Region */
struct hws_prot_reg {
    uint8_t  used;
    uint8_t  perm;      /* bit0=R, bit1=W, bit2=X, bit3=RO_SHARED */
    uint8_t  world;     /* 0 or 1 */
    uint8_t  revoked;
    uint32_t id;
    uint32_t base;
    uint32_t size;
    int32_t  owner_pid;
};

/* §45 Metric Entry */
enum hws_metric_kind {
    HWS_M_CPU_CAP = 0,
    HWS_M_DMA_BPS = 1,
    HWS_M_DMA_QDELAY = 2,
    HWS_M_DMA_OCC = 3,
    HWS_M_ACCEL_US = 4,
    HWS_M_FIFO_PRESS = 5,
    HWS_M_BUS_OCC = 6,
    HWS_M_PSRAM_PRESS = 7,
    HWS_M_POOL_PRESS = 8,
    HWS_M_IRQ_LOAD = 9,
    HWS_M_WAKE_LAT = 10,
    HWS_M_CLK_TRANS = 11,
    HWS_M_SLEEP_TRANS = 12,
    HWS_M_RES_EFF = 13,
    HWS_M_COUNT = 14,
};

struct hws_metric {
    uint64_t value;
    uint64_t count;
    uint32_t unit_id;    /* 1=pct, 2=B/s, 3=us, 4=cycles, 5=hits */
    uint8_t  measured;   /* 1=measured, 0=estimated */
    uint8_t  pressure;
    uint16_t rsv;
};

/* §28 Key Vault API */
int  hws_key_create(uint8_t alg, uint16_t key_bits, bool exportable, uint32_t quota_bytes, int pid, uint32_t *id_out);
int  hws_key_charge(uint32_t key_id, uint32_t bytes, int pid);
int  hws_key_destroy(uint32_t key_id, int pid);
int  hws_key_query(uint32_t key_id, struct hws_key_meta *out);

/* §29 RNG Policy API */
int  hws_rng_configure(bool rf_on, bool sar_on, bool pred_resist, uint32_t wm_bits);
int  hws_rng_extract(uint32_t req_bits, bool nonblock, uint32_t *avail_out, uint32_t *src_mask_out);

/* §32 Fault Containment & Brownout API */
int  hws_fault_step(uint32_t dev_id, uint32_t max_retries, uint32_t *action_out, uint32_t *gen_out);
int  hws_fault_reset(uint32_t dev_id);
int  hws_wdt_checkin(uint8_t src_bit, uint32_t all_mask, bool *round_ok_out);
int  hws_brownout_config(uint8_t thresh_lvl, uint8_t action_pol);

/* §33 Thermal Management API */
int  hws_thermal_update(int16_t temp_c10, int16_t warn_c10, int16_t crit_c10, uint8_t *duty_out, uint8_t *emerg_out);
int  hws_thermal_admit(uint32_t extra_mw);

/* §34 eFuse / Silicon API */
int  hws_silicon_query(uint16_t *rev_out, uint32_t *errata_out, uint32_t *caps_out);
int  hws_efuse_field_check(uint16_t block, uint16_t bit_len, bool read_only, bool want_write);

/* §35 Protection Boundary API */
int  hws_prot_reserve(uint32_t base, uint32_t size, uint8_t perm, uint8_t world, int pid, uint32_t *id_out);
int  hws_prot_revoke(uint32_t id);
int  hws_prot_check(uint32_t addr, uint32_t len, uint8_t need_perm);
int  hws_reg_rmw_checked(uint32_t *reg_val, uint32_t mask, uint32_t val, uint32_t rw_mask);

/* §43 Footprint / Config & Budget API */
int  hws_cfg_set_budget(uint8_t subsys_id, uint32_t max_bytes, uint32_t cur_bytes);
int  hws_cfg_query(uint32_t *build_flags_out, uint32_t *sram_reserve_out, uint32_t *ts_bits_out, uint8_t *compact_ev_out);

/* §45 Telemetry & Perf Counter API */
int  hws_metric_record(uint8_t metric_id, uint64_t val, uint32_t unit_id, bool measured, bool pressure);
int  hws_metric_get(uint8_t metric_id, struct hws_metric *out);
void hws_metric_reset_all(void);
int  hws_perf_mux_step(uint8_t slot, uint32_t event_id, uint64_t delta, uint32_t *ovf_out);

void hws_sec_release_pid(int pid);

#endif
