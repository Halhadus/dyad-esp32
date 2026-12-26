/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Shared hardware solver, validation, conversion, and safety primitives used across
 * clock, CAN, PWM, PCNT, RMT, I2S, ADC, LCD/CAM, SPI, UART, GPIO, DMA, crypto, WDT,
 * thermal, uaccess, and metrics subsystems. Zero IRAM/BSS overhead. */
#ifndef DYAD_BUS_PROTO_H
#define DYAD_BUS_PROTO_H

#include <dyad/kernel.h>
#include <dyad/hwcap.h>

/* ---- Clocks (§9) ---- */
int clk_solve_div(uint32_t src_hz, uint32_t target_hz, uint32_t max_div,
                  uint32_t *div_out, uint32_t *actual_hz_out, int32_t *err_ppm_out);

/* ---- CAN / TWAI (§20) ---- */
struct dyad_can_timing {
    uint32_t brp;
    uint8_t  tseg1;
    uint8_t  tseg2;
    uint8_t  sjw;
    uint8_t  sample_pct;
    uint32_t actual_bps;
    int32_t  err_ppm;
};
int can_solve_bittiming(uint32_t apb_hz, uint32_t target_bps, struct dyad_can_timing *out);

/* ---- PWM / LEDC (§16) ---- */
struct dyad_pwm_sol {
    uint32_t div_num;
    uint32_t period_ticks;
    uint32_t actual_hz;
    uint8_t  eff_bits;
    uint8_t  reserved[3];
};
int pwm_solve_cfg(uint32_t src_hz, uint32_t target_hz, uint32_t max_div, uint32_t max_ticks,
                  struct dyad_pwm_sol *out);

/* ---- PCNT & RMT (§17) ---- */
uint32_t pcnt_ns_to_filter_cycles(uint32_t apb_hz, uint32_t ns);
uint32_t pcnt_calc_hz(int32_t pulses, uint32_t window_us);
int      rmt_validate_symbols(const uint32_t *syms, size_t count, uint32_t max_dur_ticks);
int      rmt_solve_clk_div(uint32_t src_hz, uint32_t tick_hz, uint32_t *div_out, uint32_t *actual_hz_out);

/* ---- I2S / Audio (§18) ---- */
struct dyad_i2s_clk_sol {
    uint32_t bck_hz;
    uint32_t mclk_hz;
    uint32_t bck_div;
    int32_t  err_ppm;
};
int     i2s_solve_clock(uint32_t src_hz, uint32_t sample_rate, uint8_t slot_bits,
                        uint8_t channels, uint16_t mclk_mult, struct dyad_i2s_clk_sol *out);
int32_t i2s_drift_ppm(uint64_t expected_samples, uint64_t actual_samples);

/* ---- ADC (§14) ---- */
int32_t  adc_raw_to_mv(uint16_t raw, uint16_t max_raw, int32_t gain_mv, int32_t offset_mv);
uint64_t adc_reconstruct_ts(uint64_t start_us, uint32_t sample_idx, uint32_t sample_rate_hz);

/* ---- Display Timing (§19) ---- */
struct dyad_disp_timing {
    uint16_t width;
    uint16_t height;
    uint16_t hbp, hfp, hsw;
    uint16_t vbp, vfp, vsw;
    uint32_t pclk_hz;
};
int disp_validate_timing(const struct dyad_disp_timing *t, uint32_t *refresh_mhz_out);

/* ---- SPI (§11) & UART (§13) ---- */
size_t spi_segment_len(size_t total, size_t max_chunk);
int    uart_solve_baud(uint32_t apb_hz, uint32_t target_baud, uint32_t *div_int,
                       uint32_t *div_frac, uint32_t *actual_baud, int32_t *err_ppm);
int    uart_solve_clock(uint32_t source_hz, uint32_t baud, uint32_t *sclk_div,
                        uint32_t *div_int, uint32_t *div_frac);

/* ---- GPIO Group Helpers (§8) ---- */
uint32_t gpio_pack_group_val(uint32_t mask, uint32_t logical_bits);
uint32_t gpio_unpack_group_val(uint32_t mask, uint32_t reg_val);

/* ---- DMA Descriptor Validation (§5) ---- */
struct dyad_dma_desc_check {
    uintptr_t addr;
    size_t    len;
    uint32_t  next_idx; /* UINT32_MAX = end of chain */
};
int dma_validate_chain(const struct dyad_dma_desc_check *descs, uint32_t count,
                       size_t max_chunk, size_t align, size_t *total_bytes_out);

/* ---- Crypto Helpers (§28) ---- */
bool   crypto_ct_eq(const uint8_t *a, const uint8_t *b, size_t n);
bool   crypto_ctr_will_overflow(uint32_t ctr, size_t len_bytes);
size_t crypto_pkcs7_pad(uint8_t *buf, size_t data_len, size_t block_size, size_t cap);
int    crypto_pkcs7_unpad(const uint8_t *buf, size_t len, size_t block_size, size_t *out_len);

/* ---- Userspace Access Bounds (§35) ---- */
bool uaccess_range_ok(uintptr_t addr, size_t len);

/* ---- Watchdog Multi-Participant Aggregator (§32) ---- */
struct dyad_wdt_agg {
    uint32_t reg_mask;
    uint32_t seen_mask;
};
void wdt_agg_init(struct dyad_wdt_agg *a);
int  wdt_agg_register(struct dyad_wdt_agg *a, uint8_t id);
void wdt_agg_checkin(struct dyad_wdt_agg *a, uint8_t id);
bool wdt_agg_all_ok(const struct dyad_wdt_agg *a);
void wdt_agg_reset_round(struct dyad_wdt_agg *a);

/* ---- Thermal Helpers (§33) ---- */
int32_t thermal_roc_c10_s(int16_t prev_c10, int16_t cur_c10, uint32_t dt_ms);
bool    thermal_hyst_step(bool prev_active, int16_t temp_c10, int16_t trip_c10, int16_t hyst_c10);

/* ---- Metrics (§45) ---- */
struct dyad_metric metric_make(uint64_t val, enum dyad_metric_unit unit, enum dyad_metric_validity validity);
struct dyad_metric metric_delta(const struct dyad_metric *now, const struct dyad_metric *base);

#endif
