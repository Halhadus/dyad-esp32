/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Unified Hardware Object Model (§1), Userspace Driver Sessions (§40),
 * Board Hardware Description (§41), and Execution Session Engine (§44). */
#ifndef DYAD_HW_OBJ_H
#define DYAD_HW_OBJ_H

#include <dyad/kernel.h>

#define HWOBJ_MAX           32u
#define HWOBJ_EV_RING       32u
#define HWOBJ_RES_RING      16u
#define HWOBJ_TX_MAX        8u
#define HWOBJ_UDRV_MAX      8u
#define HWOBJ_UDRV_DMA_MAX  4u
#define HWOBJ_UDRV_SEQ_MAX  8u
#define HWOBJ_EXEC_MAX      12u
#define HWOBJ_PRETRIG_MAX   16u
#define HWOBJ_BOARD_CAL_MAX 8u
#define HWOBJ_SNAP_WORDS    6u

enum hwobj_kind {
    HWOBJ_CPU = 1,
    HWOBJ_GPIO = 2,
    HWOBJ_DMA = 3,
    HWOBJ_TIMER = 4,
    HWOBJ_SPI = 5,
    HWOBJ_I2C = 6,
    HWOBJ_UART = 7,
    HWOBJ_ADC = 8,
    HWOBJ_PWM = 9,
    HWOBJ_I2S = 10,
    HWOBJ_USB = 11,
    HWOBJ_SDMMC = 12,
    HWOBJ_CAN = 13,
    HWOBJ_ACCEL = 14,
    HWOBJ_CLOCK = 15,
    HWOBJ_EXTDEV = 16,
};

enum hwobj_state {
    HWOBJ_ST_OFF = 0,
    HWOBJ_ST_CONFIGURED = 1,
    HWOBJ_ST_ARMED = 2,
    HWOBJ_ST_RUNNING = 3,
    HWOBJ_ST_DRAINING = 4,
    HWOBJ_ST_FAULTED = 5,
    HWOBJ_ST_REVOKED = 6,
};

enum hwobj_ev_type {
    HWOBJ_EV_STATE = 1,
    HWOBJ_EV_REVOKE = 2,
    HWOBJ_EV_FAULT = 3,
    HWOBJ_EV_SUSPEND = 4,
    HWOBJ_EV_RESUME = 5,
    HWOBJ_EV_HOTPLUG = 6,
    HWOBJ_EV_TRIGGER = 7,
};

enum hwobj_sess_kind {
    HWSESS_ACQ = 1,
    HWSESS_OUTPUT = 2,
    HWSESS_CONT_STREAM = 3,
    HWSESS_FINITE_CAP = 4,
    HWSESS_TRIGGERED = 5,
    HWSESS_PREPOST_TRIG = 6,
    HWSESS_PERIODIC_TX = 7,
    HWSESS_TX_SEQ = 8,
    HWSESS_COND_SEQ = 9,
    HWSESS_SYNC_ACQ_GRP = 10,
    HWSESS_SYNC_OUT_GRP = 11,
    HWSESS_LOOP = 12,
    HWSESS_BUF_EXCH = 13,
    HWSESS_TRANSFORM = 14,
    HWSESS_RELAY = 15,
    HWSESS_TIME_SLOT = 16,
    HWSESS_BURST = 17,
    HWSESS_LOW_POWER = 18,
    HWSESS_WAKE_EVENT = 19,
    HWSESS_SAFE_STATE = 20,
    HWSESS_RES_BUNDLE = 21,
};

enum board_variant_id {
    BOARD_ESP32S3_FH4R2 = 0,
    BOARD_ESP32S3_ZERO = 1,
    BOARD_ESP32S3_DEVKIT = 2,
    BOARD_VARIANT_COUNT = 3,
};

struct hwobj_ev {
    uint32_t seq;
    uint32_t gen;
    uint16_t obj_id;
    uint8_t  type;
    uint8_t  arg8;
    uint32_t detail;
    uint64_t ts_us;
};

struct hwobj_res {
    uint32_t handle;
    uint32_t gen;
    int32_t  status;
    uint32_t actual_bytes;
    uint32_t hw_err_flags;
    uint16_t retries;
    uint8_t  partial;
    uint8_t  reserved;
    uint64_t ts_us;
};

struct hwobj_tx_op {
    uint32_t handle;
    uint32_t reg_idx;
    uint32_t value;
    uint32_t mask;
};

struct hwobj_exec_snap {
    uint32_t sess_id;
    uint32_t gen;
    uint8_t  kind;
    uint8_t  state;
    uint16_t nwords;
    uint32_t words[HWOBJ_SNAP_WORDS];
};

/* §1 Unified Hardware Object API */
int  hwobj_register(uint16_t kind, uint16_t unit, uint32_t fn_caps, uint32_t *handle_out);
int  hwobj_open(uint32_t handle, int pid, bool exclusive);
int  hwobj_close(uint32_t handle, int pid);
int  hwobj_set_state(uint32_t handle, int pid, uint8_t next_state);
int  hwobj_get_info(uint32_t handle, uint16_t *kind, uint8_t *state, uint32_t *gen, uint32_t *fn_caps, int32_t *owner_pid);
int  hwobj_enum_by_fn(uint32_t fn_mask, uint32_t *handles, uint32_t max_out);
int  hwobj_revoke(uint32_t handle, uint32_t grace_us);
int  hwobj_tx_run(const struct hwobj_tx_op *ops, uint32_t count, int pid, bool dry_run);
int  hwobj_record_result(uint32_t handle, int32_t status, uint32_t bytes, uint32_t err_flags, uint16_t retries, uint8_t partial);
int  hwobj_pop_event(struct hwobj_ev *out);
int  hwobj_pop_result(struct hwobj_res *out);

/* §40 Userspace Driver Session API */
int  udrv_sess_open(uint32_t dev_handle, int pid, bool shared, uint32_t *sess_out, uint32_t *gen_out);
int  udrv_sess_close(uint32_t sess_id, int pid);
int  udrv_sess_pin_dma(uint32_t sess_id, int pid, uintptr_t addr, size_t len);
int  udrv_sess_bind_clk_pwr(uint32_t sess_id, int pid, uint32_t clk_hz, uint32_t min_mw);
int  udrv_sess_add_seq(uint32_t sess_id, int pid, uint8_t is_shutdown, uint16_t reg, uint32_t val);
int  udrv_sess_run_phase(uint32_t sess_id, int pid, uint8_t phase); /* 0=init,1=shutdown,2=suspend,3=resume,4=fault,5=recover,6=hotplug */
int  udrv_sess_txrx(uint32_t sess_id, int pid, uint32_t reg, uint32_t val, bool is_write, uint32_t *out);

/* §41 Board Description & Validation API */
int  board_select_variant(uint8_t variant_id);
int  board_get_variant(uint8_t *variant_out, uint32_t *caps_out, uint32_t *usb_caps_out, uint32_t *sd_caps_out);
int  board_validate_pin(uint8_t gpio, uint8_t usage, bool check_safe_state);
int  board_pin_alias_resolve(uint8_t alias_id, uint8_t *gpio_out, uint8_t *fn_out);
int  board_set_cap_override(uint32_t set_mask, uint32_t clr_mask, uint32_t *effective_out);
int  board_cal_set(uint8_t slot, uint32_t key, int32_t value);
int  board_cal_get(uint8_t slot, uint32_t *key_out, int32_t *val_out);

/* §44 Hardware Execution Session API */
int  hwsess_create(uint8_t kind, uint32_t target_handle, uint32_t group_id, uint32_t param0, uint32_t param1, int pid, uint32_t *sess_out);
int  hwsess_step(uint32_t sess_id, int pid, int32_t sample, uint32_t *out0, uint32_t *out1);
int  hwsess_snap_save(uint32_t sess_id, int pid, struct hwobj_exec_snap *out);
int  hwsess_snap_restore(const struct hwobj_exec_snap *snap, int pid);
int  hwsess_destroy(uint32_t sess_id, int pid);

void hwobj_release_pid(int pid);

#endif
