/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Extended Peripheral Controls: SPI (§11), I2C/RTC-I2C (§12), UART/UHCI (§13),
 * ADC (§14), Touch (§15), MCPWM/LEDC/SDM (§16), PCNT/RMT (§17), I2S/PDM (§18). */
#ifndef DYAD_HW_BUSEXT_H
#define DYAD_HW_BUSEXT_H

#include <dyad/kernel.h>

/* §11 SPI */
int hbx_spi_timing(uint8_t bus, uint8_t cs_setup, uint8_t cs_hold, bool keep_active, uint8_t in_delay, uint32_t *out);
int hbx_spi_xfer_adv(uint8_t bus, uint16_t bits, bool half_duplex, bool sg, uint32_t *fence_out);
int hbx_spi_slave_op(uint8_t bus, uint32_t rx_len, uint8_t ovf_pol, bool ready, uint32_t *q_out);

/* §12 I2C / RTC-I2C */
int hbx_i2c_diag(uint8_t bus, uint32_t stretch_us, bool arb_lost, uint32_t partial_bytes, uint32_t *rec_out);
int hbx_i2c_probe(uint8_t bus, uint16_t addr, uint32_t *ack_out);
int hbx_i2c_slave_op(uint8_t bus, uint32_t len, bool rpt_start, bool stretch, uint32_t *ev_out);
int hbx_rtc_i2c_op(uint32_t reg, uint32_t val, uint32_t cal_ns, uint32_t *ret_out);

/* §13 UART / UHCI */
int hbx_uart_pool(uint8_t port, uint32_t rx_sz, uint32_t tx_sz, bool zc_rx, bool zc_tx, uint32_t *out);
int hbx_uart_evt(uint8_t port, uint32_t rx_to_us, bool idle, bool brk_tx, bool rs485_coll, uint32_t *ev_out);
int hbx_uart_clk(uint8_t port, uint8_t clk_src, uint32_t baud, bool xon_off, uint8_t wake_byte, uint32_t *admit_out);
int hbx_uhci_op(uint8_t op, uint32_t len, int pid, uint32_t *out0);

/* §14 ADC & Sensor ABI */
int hbx_adc_caps(uint8_t unit, uint32_t *ch_mask, uint32_t *fmt_out);
int hbx_adc_cal(uint8_t unit, int32_t gain_q12, int32_t off_mv, uint32_t settle_us, uint32_t *unc_mv);
int hbx_adc_acq(uint8_t unit, uint32_t scan_mask, uint32_t finite_n, uint8_t trig, uint8_t ovf_pol, uint32_t *wm_out);
int hbx_sensor_buf_push(uint32_t sensor_id, uint32_t sample, uint64_t ts_us, uint32_t *seq_out);

/* §15 Touch */
int hbx_touch_caps(uint32_t *pad_mask, uint32_t *scan_us);
int hbx_touch_read(uint8_t pad, uint32_t raw, uint64_t ts_us, uint32_t *base_out, uint32_t *prox_out);

/* §16 MCPWM / LEDC / SDM */
int hbx_pwm_topo(uint32_t *groups, uint32_t *res_bits);
int hbx_pwm_ctl(uint8_t grp, uint8_t op, uint32_t duty, uint32_t phase, uint32_t *out0);
int hbx_pwm_cap(uint8_t grp, uint32_t ts_cyc, bool ovf, uint32_t *qcnt_out);
int hbx_ledc_bind(uint8_t ch, uint8_t timer, uint32_t *shared_mask);
int hbx_sdm_sync_stop(uint32_t mask, bool stop, uint32_t *active_out);

/* §17 PCNT & RMT */
int hbx_pcnt_adv(uint8_t unit, uint32_t dt_us, int32_t delta, bool ext_rst, uint32_t *freq_hz_out);
int hbx_rmt_adv(uint8_t ch, uint8_t op, uint32_t arg0, uint32_t arg1, uint32_t *out0);

/* §18 I2S / PDM */
int hbx_i2s_clk(uint8_t port, uint32_t rate_hz, uint16_t mclk_ratio, uint8_t pol, uint32_t *ppm_err);
int hbx_i2s_fmt(uint8_t port, uint8_t slot_w, uint8_t sample_w, uint8_t align, bool full_duplex, uint32_t *out);
int hbx_i2s_ring(uint8_t port, uint32_t period_b, bool zc_tx, bool zc_rx, uint8_t ovr_pol, uint32_t *wm_out);
int hbx_pdm_cfg(uint8_t port, uint32_t clk_hz, bool hw_conv, bool raw_bs, uint8_t decimation, uint8_t lines);
int hbx_audio_handoff(uint8_t port, uint32_t buf_id, uint32_t dsp_job_id, uint32_t *out);

void hbx_release_pid(int pid);

#endif
