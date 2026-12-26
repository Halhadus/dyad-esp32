/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Extended Resource Broker (§36), Real-Time Pipeline Control (§37), Hard-RT Contract (§38),
 * Userspace Driver Framework (§40), and Generic Execution Session Models (§44). */
#ifndef DYAD_CAP_SYS_RT_H
#define DYAD_CAP_SYS_RT_H

#include <dyad/kernel.h>

/* §36 Extended Resource Classes */
enum dyad_rb_ext_class {
    RB_EXT_GPIO = 16, RB_EXT_IRQ, RB_EXT_CLK, RB_EXT_RST, RB_EXT_USB_EP,
    RB_EXT_ULP, RB_EXT_RTC_MEM, RB_EXT_ADC, RB_EXT_TOUCH, RB_EXT_LCDCAM,
    RB_EXT_I2S, RB_EXT_RMT, RB_EXT_CRYPTO, RB_EXT_FLASH_MAP, RB_EXT_PSRAM_BW
};
struct dyad_rb_lease {
    uint32_t res_class;
    uint32_t unit_id;
    uint32_t gen;
    int32_t  owner_pid;
    uint64_t expire_us;
    uint32_t burst_budget;
    uint32_t min_cap;
    uint32_t max_cap;
    uint8_t  prio;
    uint8_t  tentative;
    uint8_t  preemptible;
    uint8_t  active;
};
int  rb_lease_renew(struct dyad_rb_lease *l, uint64_t now_us, uint64_t ttl_us);
int  rb_lease_check_conflict(const struct dyad_rb_lease *a, const struct dyad_rb_lease *b);
int  rb_lease_transfer(struct dyad_rb_lease *l, int new_pid);
uint32_t rb_predict_avail(uint32_t total, uint32_t used, uint32_t expiring_soon);

/* §37 Extended RT Pipeline */
struct dyad_rt_pipe_cfg {
    uint64_t abs_start_us;
    uint32_t period_us;
    uint32_t e2e_dl_us;
    uint32_t sw_trig_lat_us;
    uint32_t jitter_max_us;
    uint8_t  buf_count;     /* 2=double, >=3=multi */
    uint8_t  missed_pol;
    uint8_t  ext_trig;
    uint8_t  reserved;
};
int  rt_pipe_jitter_update(uint32_t *min_us, uint32_t *max_us, uint32_t *jit_us, uint32_t sample_us);
int  rt_pipe_crit_path_us(const uint32_t *stage_us, uint32_t count);

/* §38 Hard-RT Analysis */
struct dyad_rta_task {
    uint32_t wcet_us;
    uint32_t period_us;
    uint32_t deadline_us;
    uint8_t  prio; /* higher = more urgent */
    uint8_t  reserved[3];
};
int  rta_fixed_prio_check(const struct dyad_rta_task *tasks, uint32_t count, uint32_t idx, uint32_t *resp_us_out);
int  rta_edf_check(const struct dyad_rta_task *tasks, uint32_t count, uint32_t irq_x1000, uint32_t mem_x1000);

/* §40 Userspace Driver Interface */
struct dyad_udrv_desc {
    uint32_t gen;
    uint16_t hw_id;
    uint16_t irq_src;
    int32_t  owner_pid;
    uint8_t  registered;
    uint8_t  irq_pending;
    uint8_t  suspended;
    uint8_t  faulted;
    uint32_t dma_buf_id;
};
int  udrv_register(struct dyad_udrv_desc *d, uint16_t hw_id, uint16_t irq_src, int pid);
int  udrv_irq_deliver(struct dyad_udrv_desc *d);
int  udrv_irq_ack(struct dyad_udrv_desc *d);
int  udrv_unregister(struct dyad_udrv_desc *d);

/* §44 Generic Hardware Execution Models */
enum dyad_exec_model {
    EXEC_ACQ = 0, EXEC_OUT, EXEC_CONT_STREAM, EXEC_FINITE_CAP, EXEC_TRIG_CAP,
    EXEC_PREPOST_CAP, EXEC_PERIODIC_TX, EXEC_TX_SEQ, EXEC_COND_SEQ,
    EXEC_SYNC_ACQ_GRP, EXEC_SYNC_OUT_GRP, EXEC_LOOP, EXEC_BUF_EXCH,
    EXEC_TRANSFORM, EXEC_RELAY, EXEC_TIME_SLOT, EXEC_BURST,
    EXEC_LOW_POWER, EXEC_WAKE_ON_EV, EXEC_SAFE_STATE, EXEC_BUNDLE
};
struct dyad_exec_sess {
    uint8_t  model; /* enum dyad_exec_model */
    uint8_t  active;
    uint16_t reserved;
    uint32_t cycles;
    uint32_t target_cycles;
    uint32_t pre_samples;
    uint32_t post_samples;
};
int  exec_sess_init(struct dyad_exec_sess *s, enum dyad_exec_model m, uint32_t target_cycles);
int  exec_sess_step(struct dyad_exec_sess *s);

#endif
