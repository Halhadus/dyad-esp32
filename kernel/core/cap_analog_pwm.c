/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <dyad/kernel.h>
#include <dyad/cap_analog_pwm.h>

/* ---- §14 ADC ---- */
int adc_eval_thresh(struct dyad_adc_thresh_state *t, uint16_t sample)
{
    if (!t) return 0;
    int ev = 0;
    if (!t->active_hi && sample >= t->high) { t->active_hi = 1u; ev |= 1; }
    else if (t->active_hi && sample + t->hyst < t->high) { t->active_hi = 0u; }
    if (!t->active_lo && sample <= t->low) { t->active_lo = 1u; ev |= 2; }
    else if (t->active_lo && sample > t->low + t->hyst) { t->active_lo = 0u; }
    return ev;
}

uint32_t adc_oversample_avg(const uint16_t *samples, size_t n, uint8_t shift)
{
    if (!samples || !n || shift >= 64u) return 0u;
    uint64_t sum = 0u;
    for (size_t i = 0; i < n; i++) sum += samples[i];
    return shift ? (uint32_t)(sum >> shift) : (uint32_t)(sum / n);
}

/* ---- §15 Touch ---- */
int touch_step(struct dyad_touch_state *ts, uint32_t raw, uint64_t now_us)
{
    if (!ts) return -EINVAL;
    ts->filtered = (uint32_t)(((uint64_t)ts->filtered * 3u + raw) / 4u);
    ts->last_ts_us = now_us;
    if (!ts->baseline) ts->baseline = raw;
    uint32_t diff = ts->baseline > ts->filtered ? (ts->baseline - ts->filtered) : 0u;
    if (!ts->touched && diff >= ts->thresh) { ts->touched = 1u; return 1; }
    if (ts->touched && (uint64_t)diff + ts->hyst < ts->thresh) { ts->touched = 0u; return -1; }
    return 0;
}

/* ---- §16 PWM / LEDC / SDM ---- */
int pwm_fault_trigger(struct dyad_pwm_fault *f, uint64_t now_us, bool cbc)
{
    if (!f) return -EINVAL;
    f->cycle_by_cycle = cbc ? 1u : 0u;
    f->latched = cbc ? 0u : 1u;
    f->last_fault_ts_us = now_us;
    f->fault_count++;
    return 0;
}

int pwm_fault_clear(struct dyad_pwm_fault *f)
{
    if (!f) return -EINVAL;
    f->latched = 0u;
    return 0;
}

int ledc_fade_step(int32_t cur_duty, int32_t target_duty, int32_t step, int32_t *next_out)
{
    if (!next_out || step <= 0) return -EINVAL;
    if (cur_duty < target_duty) {
        int64_t n = (int64_t)cur_duty + step;
        *next_out = n > target_duty ? target_duty : n;
    } else if (cur_duty > target_duty) {
        int64_t n = (int64_t)cur_duty - step;
        *next_out = n < target_duty ? target_duty : n;
    } else {
        *next_out = cur_duty;
        return 1; /* done */
    }
    return (*next_out == target_duty) ? 1 : 0;
}

int32_t sdm_density_clamp(int32_t val)
{
    if (val < -128) return -128;
    if (val > 127) return 127;
    return val;
}

/* ---- §17 PCNT & RMT ---- */
int pcnt_ext_update(struct dyad_pcnt_ext_state *p, int16_t hw_now)
{
    if (!p || p->gated) return 0;
    int16_t delta = (int16_t)(hw_now - p->hw_last);
    p->hw_last = hw_now;
    p->dir = delta > 0 ? 1 : (delta < 0 ? -1 : p->dir);
    int64_t prev = p->accum;
    p->accum += delta;
    if (p->watchpoint && ((prev < p->watchpoint && p->accum >= p->watchpoint) ||
                          (prev > p->watchpoint && p->accum <= p->watchpoint)))
        return 1;
    return 0;
}

int rmt_alloc_blocks(uint8_t *used_mask, uint8_t need_blocks, uint8_t max_blocks, uint8_t *start_out)
{
    if (!used_mask || !start_out || !need_blocks || need_blocks > max_blocks || max_blocks > 8u)
        return -EINVAL;
    uint8_t need_m = (uint8_t)(((1u << need_blocks) - 1u));
    for (uint8_t s = 0; s + need_blocks <= max_blocks; s++) {
        uint8_t m = (uint8_t)(need_m << s);
        if ((*used_mask & m) == 0u) {
            *used_mask |= m;
            *start_out = s;
            return 0;
        }
    }
    return -ENOSPC;
}

void rmt_free_blocks(uint8_t *used_mask, uint8_t start, uint8_t count)
{
    if (!used_mask || start >= 8u || !count || count > 8u - start) return;
    uint8_t m = (uint8_t)(((1u << count) - 1u) << start);
    *used_mask &= (uint8_t)~m;
}

/* ---- §18 I2S & PDM ---- */
uint32_t i2s_latency_us(uint32_t period_frames, uint32_t periods, uint32_t rate_hz)
{
    if (!rate_hz) return 0u;
    uint64_t frames = (uint64_t)period_frames * periods;
    if (frames > UINT64_MAX / 1000000u) return UINT32_MAX;
    uint64_t us = frames * 1000000u / rate_hz;
    return (uint32_t)MIN(us, UINT32_MAX);
}

int i2s_on_xrun(struct dyad_i2s_stream_st *st)
{
    if (!st) return -EINVAL;
    st->xrun_count++;
    if (st->xrun_pol == XRUN_STOP) { st->paused = 1u; return -EPIPE; }
    return 0;
}

int i2s_period_advance(struct dyad_i2s_stream_st *st, uint32_t frames, uint64_t now_us)
{
    if (!st) return -EINVAL;
    st->sample_pos += frames;
    st->last_period_ts_us = now_us;
    return 0;
}
