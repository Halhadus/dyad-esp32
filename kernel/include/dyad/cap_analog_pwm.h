/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Analog, Touch, PWM/LEDC/Sigma-Delta, PCNT/RMT, and I2S/PDM hardware primitives (§14–§18). */
#ifndef DYAD_CAP_ANALOG_PWM_H
#define DYAD_CAP_ANALOG_PWM_H

#include <dyad/kernel.h>

/* §14 ADC & Sensor Buffer ABI */
struct dyad_adc_sample_hdr {
    uint32_t seq;
    uint64_t start_ts_us;
    uint32_t rate_hz;
    uint16_t count;
    uint8_t  bits;
    uint8_t  unit;
};
struct dyad_adc_thresh_state {
    uint16_t low;
    uint16_t high;
    uint16_t hyst;
    uint8_t  active_lo;
    uint8_t  active_hi;
};
int      adc_eval_thresh(struct dyad_adc_thresh_state *t, uint16_t sample);
uint32_t adc_oversample_avg(const uint16_t *samples, size_t n, uint8_t shift);

/* §15 Touch */
struct dyad_touch_state {
    uint32_t baseline;
    uint32_t filtered;
    uint32_t thresh;
    uint32_t hyst;
    uint64_t last_ts_us;
    uint8_t  touched;
    uint8_t  reserved[3];
};
int  touch_step(struct dyad_touch_state *ts, uint32_t raw, uint64_t now_us);

/* §16 PWM / LEDC / Sigma-Delta */
struct dyad_pwm_fault {
    uint8_t  latched;
    uint8_t  cycle_by_cycle;
    uint16_t dead_time_ticks;
    uint64_t last_fault_ts_us;
    uint32_t fault_count;
};
struct dyad_pwm_cap_ev {
    uint64_t ts_us;
    uint32_t ticks;
    uint8_t  edge;
    uint8_t  overflow;
    uint16_t reserved;
};
int  pwm_fault_trigger(struct dyad_pwm_fault *f, uint64_t now_us, bool cbc);
int  pwm_fault_clear(struct dyad_pwm_fault *f);
int  ledc_fade_step(int32_t cur_duty, int32_t target_duty, int32_t step, int32_t *next_out);
int32_t sdm_density_clamp(int32_t val);

/* §17 PCNT & RMT */
struct dyad_pcnt_ext_state {
    int64_t  accum;
    int16_t  hw_last;
    int16_t  dir;
    int32_t  watchpoint;
    uint8_t  gated;
    uint8_t  reserved[3];
};
int  pcnt_ext_update(struct dyad_pcnt_ext_state *p, int16_t hw_now);
int  rmt_alloc_blocks(uint8_t *used_mask, uint8_t need_blocks, uint8_t max_blocks, uint8_t *start_out);
void rmt_free_blocks(uint8_t *used_mask, uint8_t start, uint8_t count);

/* §18 I2S & PDM */
enum dyad_xrun_pol { XRUN_SILENCE = 0, XRUN_HOLD = 1, XRUN_STOP = 2 };
struct dyad_i2s_stream_st {
    uint64_t sample_pos;
    uint64_t last_period_ts_us;
    uint32_t period_frames;
    uint32_t xrun_count;
    uint32_t rate_hz;
    uint8_t  slot_bits;
    uint8_t  sample_bits;
    uint8_t  xrun_pol;
    uint8_t  paused;
};
uint32_t i2s_latency_us(uint32_t period_frames, uint32_t periods, uint32_t rate_hz);
int      i2s_on_xrun(struct dyad_i2s_stream_st *st);
int      i2s_period_advance(struct dyad_i2s_stream_st *st, uint32_t frames, uint64_t now_us);

#endif
