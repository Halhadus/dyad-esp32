/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Bus & pin hardware primitive extensions: GPIO/IO MUX (§8), Clocks/Resets (§9),
 * SYSTIMER/GPTimer (§10), SPI (§11), I2C/RTC-I2C (§12), UART/UHCI (§13). */
#ifndef DYAD_CAP_BUSES_H
#define DYAD_CAP_BUSES_H

#include <dyad/kernel.h>

/* §8 GPIO / IO MUX */
struct dyad_gpio_desc {
    uint8_t pin;
    uint8_t rtc_ok;
    uint8_t analog_ok;
    uint8_t touch_ok;
    uint8_t strapping;
    uint8_t reserved_board;
    uint8_t invert_in;
    uint8_t invert_out;
};
struct dyad_gpio_group {
    uint32_t mask_lo;
    uint32_t mask_hi;
    uint32_t init_lo;
    uint32_t safe_rel_lo;
    uint8_t  open_drain;
    uint8_t  ded_core;
    uint16_t glitch_ns;
    int32_t  owner_pid;
};
struct dyad_gpio_debounce {
    uint8_t  stable;
    uint8_t  last_raw;
    uint16_t reserved;
    uint32_t debounce_us;
    uint64_t change_ts_us;
};
int  gpio_query_cap(uint8_t pin, struct dyad_gpio_desc *out);
int  gpio_group_validate(const struct dyad_gpio_group *g, uint32_t user_mask_lo, uint32_t user_mask_hi);
int  gpio_debounce_step(struct dyad_gpio_debounce *db, uint8_t raw, uint64_t now_us, uint8_t *out_level);

/* §9 Clock Tree & Reset */
struct dyad_clk_req {
    uint8_t  clk_id;
    uint8_t  parent_id;
    uint8_t  locked;
    uint8_t  refs;
    uint32_t min_hz;
    uint32_t max_hz;
    uint32_t actual_hz;
    int32_t  drift_ppm;
};
int  clk_aggregate_constraints(const struct dyad_clk_req *reqs, uint32_t n, uint32_t *min_out, uint32_t *max_out);
int  clk_reset_check_shared(uint8_t refs, bool force);

/* §10 Timers */
enum dyad_tmr_overrun { TMR_OVR_SKIP = 0, TMR_OVR_CATCHUP = 1, TMR_OVR_STOP = 2 };
struct dyad_hw_timer {
    uint32_t id;
    uint32_t period_us;
    uint32_t slack_us;
    uint32_t missed;
    uint64_t next_fire_us;
    uint64_t last_cap_us;
    uint8_t  domain;
    uint8_t  sleep_ok;
    uint8_t  overrun_pol;
    uint8_t  armed;
};
int  tmr_arm_abs(struct dyad_hw_timer *t, uint64_t now_us, uint64_t abs_us);
int  tmr_poll_expire(struct dyad_hw_timer *t, uint64_t now_us);
int  tmr_rearm(struct dyad_hw_timer *t, uint64_t next_us);
uint64_t tmr_cross_ts(uint64_t dom_a_ts, int64_t offset_us);

/* §11 SPI */
struct dyad_spi_xfer_seg {
    uint32_t cmd_bits;
    uint32_t addr_bits;
    uint32_t dummy_cycles;
    uint32_t data_bits;
    uint8_t  width;        /* 1, 2, 4 */
    uint8_t  keep_cs;
    uint8_t  half_duplex;
    uint8_t  is_rx;
    uint32_t hz;
    uint32_t deadline_us;
};
int  spi_xfer_validate(const struct dyad_spi_xfer_seg *s, uint32_t max_hz);
int  spi_arb_pick_next(const uint32_t *deadlines, uint32_t n);

/* §12 I2C & RTC I2C */
enum dyad_i2c_err { I2C_OK = 0, I2C_ERR_NACK_ADDR = 1, I2C_ERR_NACK_DATA = 2, I2C_ERR_ARB_LOST = 3, I2C_ERR_STRETCH_TO = 4 };
struct dyad_i2c_msg {
    uint16_t addr;
    uint16_t len;
    uint8_t  is_read;
    uint8_t  no_stop;
    uint8_t  rtc_bus;
    uint8_t  reserved;
    uint32_t clk_hz;
    uint32_t actual_len;
    uint8_t  err;
};
struct dyad_i2c_health {
    uint32_t nacks;
    uint32_t arb_lost;
    uint32_t stretch_to;
    uint32_t recoveries;
    uint8_t  sda_stuck;
    uint8_t  scl_stuck;
    uint16_t reserved;
};
int  i2c_msg_validate(const struct dyad_i2c_msg *m);
int  i2c_health_record(struct dyad_i2c_health *h, enum dyad_i2c_err err);
int  i2c_addr_valid(uint16_t addr, bool ten_bit);

/* §13 UART & UHCI */
struct dyad_uart_meta {
    uint32_t rx_frame_err;
    uint32_t rx_parity_err;
    uint32_t rx_brk_cnt;
    uint32_t rx_idle_cnt;
    uint32_t pattern_pos;
    uint32_t fc_hi_wm;
    uint32_t fc_lo_wm;
    uint8_t  rs485_dir_delay_bits;
    uint8_t  invert_mask;
    uint8_t  console_owner;
    uint8_t  sw_fc_xon;
};
int  uart_admit_rate(uint32_t baud, uint32_t buf_bytes, uint32_t service_us);
int  uart_pattern_scan(const uint8_t *buf, size_t len, uint8_t pat, uint32_t *pos_out);
bool uart_fc_assert_rts(const struct dyad_uart_meta *m, uint32_t rx_used);

#endif
