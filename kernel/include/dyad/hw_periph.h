/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Stateful Peripheral Session Managers for SPI (§11), I2C/RTC-I2C (§12),
 * UART/UHCI (§13), ADC (§14), Touch (§15), MCPWM/LEDC/SDM (§16),
 * PCNT/RMT (§17), and I2S/PDM (§18). */
#ifndef DYAD_HW_PERIPH_H
#define DYAD_HW_PERIPH_H

#include <dyad/kernel.h>

#define HWP_MAX_SESS 8u

/* §11 SPI Session */
int hwp_spi_open(uint8_t bus, uint8_t cs, uint32_t hz, uint8_t mode, uint8_t width, bool exclusive, int pid, uint32_t *sid_out);
int hwp_spi_xfer_seq(uint32_t sid, uint32_t cmd_bits, uint32_t addr_bits, uint32_t dummy_cyc, uint32_t data_bytes, uint32_t deadline_us, uint32_t *actual_hz_out);
int hwp_spi_close(uint32_t sid, int pid);

/* §12 I2C & RTC-I2C Session */
int hwp_i2c_open(uint8_t bus, uint16_t addr, bool ten_bit, bool rtc_bus, uint32_t hz, int pid, uint32_t *sid_out);
int hwp_i2c_txrx(uint32_t sid, uint16_t tx_len, uint16_t rx_len, bool repeated_start, int err_sim, uint32_t *nacks_out);
int hwp_i2c_recover(uint32_t sid, uint8_t policy, uint32_t *rec_cnt_out);

/* §13 UART & UHCI Session */
int hwp_uart_open(uint8_t port, uint32_t baud, uint8_t bits, uint8_t parity, uint8_t stop, uint8_t rs485_delay, int pid, uint32_t *sid_out);
int hwp_uart_ctrl(uint32_t sid, uint8_t inv_mask, uint8_t pat_ch, uint8_t hi_wm, uint8_t lo_wm, bool take_console);
int hwp_uart_record_err(uint32_t sid, bool frame_err, bool parity_err, bool brk, uint32_t *total_out);

/* §14 ADC & Sensor Acquisition */
int hwp_adc_open(uint8_t unit, uint8_t ch, uint8_t atten, uint8_t oversamp_shift, uint32_t rate_hz, int pid, uint32_t *sid_out);
int hwp_adc_set_window(uint32_t sid, uint16_t low, uint16_t high, uint16_t hyst);
int hwp_adc_push_sample(uint32_t sid, uint16_t raw, uint64_t ts_us, uint32_t *mv_out, uint32_t *thresh_ev_out);

/* §15 Capacitive Touch */
int hwp_touch_cfg_group(uint32_t pad_mask, uint32_t thresh, uint32_t hyst, uint8_t debounce, bool wake_en);
int hwp_touch_sample(uint8_t pad, uint32_t raw, int *edge_out);

/* §16 MCPWM / LEDC / SDM */
int hwp_pwm_reserve(uint8_t grp, uint8_t timer, uint8_t op, uint32_t freq_hz, uint16_t dt_red, uint16_t dt_fed, int pid, uint32_t *rid_out);
int hwp_pwm_fault_op(uint32_t rid, bool trigger, bool cbc, uint32_t *cnt_out);
int hwp_pwm_fade(uint32_t rid, int32_t cur, int32_t target, int32_t step, int32_t *next_out);
int hwp_sdm_set(uint8_t ch, int32_t density, int32_t *clamped_out);

/* §17 PCNT & RMT */
int hwp_pcnt_cfg(uint8_t unit, uint32_t glitch_ns, int32_t watchpoint, bool gated, uint32_t *filt_cyc_out);
int hwp_pcnt_snap(uint8_t unit, int16_t hw_now, int64_t *accum_out, int *wp_hit_out);
int hwp_rmt_alloc(uint8_t ch, uint8_t blocks, uint32_t carrier_hz, uint16_t loop_cnt, uint8_t *start_blk_out);
int hwp_rmt_free(uint8_t ch);

/* §18 I2S / PDM Audio */
int hwp_i2s_open(uint8_t port, uint32_t rate_hz, uint8_t bits, uint8_t mode, uint8_t dir_mask, uint32_t tdm_mask, int pid, uint32_t *sid_out);
int hwp_i2s_step(uint32_t sid, uint32_t frames, bool xrun, uint8_t xrun_pol, uint64_t *pos_out, uint32_t *lat_us_out);
int hwp_i2s_ctl(uint32_t sid, bool pause, bool drain, uint32_t *xruns_out);

void hwp_release_pid(int pid);

#endif
