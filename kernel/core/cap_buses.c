/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <dyad/kernel.h>
#include <dyad/gpio.h>
#include <dyad/cap_buses.h>

/* ---- §8 GPIO ---- */
int gpio_query_cap(uint8_t pin, struct dyad_gpio_desc *out)
{
    if (!out || pin > 48u) return -EINVAL;
    memset(out, 0, sizeof(*out));
    out->pin = pin;
    out->rtc_ok = (pin <= 21u) ? 1u : 0u;
    out->analog_ok = (pin >= 1u && pin <= 20u) ? 1u : 0u;
    out->touch_ok = (pin >= 1u && pin <= 14u) ? 1u : 0u;
    out->strapping = (pin == 0u || pin == 3u || pin == 45u || pin == 46u) ? 1u : 0u;
    bool free = (pin < 32u) ? ((gpio_user_mask_lo() & BIT(pin)) != 0u)
                           : ((S3FH4R2_USER_MASK_HI & BIT(pin - 32u)) != 0u);
    out->reserved_board = free ? 0u : 1u;
    return 0;
}

int gpio_group_validate(const struct dyad_gpio_group *g, uint32_t user_mask_lo, uint32_t user_mask_hi)
{
    if (!g || (g->mask_lo == 0u && g->mask_hi == 0u)) return -EINVAL;
    if ((g->mask_lo & ~user_mask_lo) != 0u || (g->mask_hi & ~user_mask_hi) != 0u) return -EBUSY;
    return 0;
}

int gpio_debounce_step(struct dyad_gpio_debounce *db, uint8_t raw, uint64_t now_us, uint8_t *out_level)
{
    if (!db) return -EINVAL;
    raw = raw ? 1u : 0u;
    if (raw != db->last_raw) {
        db->last_raw = raw;
        db->change_ts_us = now_us;
        return 0;
    }
    if (raw != db->stable && (now_us - db->change_ts_us) >= db->debounce_us) {
        db->stable = raw;
        if (out_level) *out_level = raw;
        return 1;
    }
    return 0;
}

/* ---- §9 Clocks & Resets ---- */
int clk_aggregate_constraints(const struct dyad_clk_req *reqs, uint32_t n, uint32_t *min_out, uint32_t *max_out)
{
    if (!reqs || n == 0u || !min_out || !max_out) return -EINVAL;
    uint32_t lo = 0u, hi = UINT32_MAX;
    for (uint32_t i = 0; i < n; i++) {
        if (reqs[i].min_hz > lo) lo = reqs[i].min_hz;
        if (reqs[i].max_hz && reqs[i].max_hz < hi) hi = reqs[i].max_hz;
    }
    if (lo > hi) return -ERANGE;
    *min_out = lo; *max_out = hi;
    return 0;
}

int clk_reset_check_shared(uint8_t refs, bool force)
{
    if (refs > 1u && !force) return -EBUSY;
    return 0;
}

/* ---- §10 Timers ---- */
int tmr_arm_abs(struct dyad_hw_timer *t, uint64_t now_us, uint64_t abs_us)
{
    if (!t) return -EINVAL;
    if (abs_us < now_us) return -EINVAL;
    t->next_fire_us = abs_us;
    t->armed = 1u;
    return 0;
}

int tmr_poll_expire(struct dyad_hw_timer *t, uint64_t now_us)
{
    if (!t || !t->armed || now_us < t->next_fire_us) return 0;
    if (!t->period_us) {
        t->armed = 0u;
        return 1;
    }
    uint64_t late = now_us - t->next_fire_us;
    uint32_t missed = (uint32_t)(late / t->period_us);
    if (missed > 0u) t->missed += missed;
    if (t->overrun_pol == TMR_OVR_STOP && missed > 0u) { t->armed = 0u; return -EOVERFLOW; }
    if (t->overrun_pol == TMR_OVR_CATCHUP) t->next_fire_us += t->period_us;
    else t->next_fire_us = now_us + t->period_us;
    return 1;
}

int tmr_rearm(struct dyad_hw_timer *t, uint64_t next_us)
{
    if (!t) return -EINVAL;
    t->next_fire_us = next_us;
    t->armed = 1u;
    return 0;
}

uint64_t tmr_cross_ts(uint64_t dom_a_ts, int64_t offset_us)
{
    if (offset_us < 0 && (uint64_t)(-offset_us) > dom_a_ts) return 0u;
    return (uint64_t)((int64_t)dom_a_ts + offset_us);
}

/* ---- §11 SPI ---- */
int spi_xfer_validate(const struct dyad_spi_xfer_seg *s, uint32_t max_hz)
{
    if (!s) return -EINVAL;
    if (s->width != 1u && s->width != 2u && s->width != 4u) return -EINVAL;
    if (s->hz == 0u || (max_hz && s->hz > max_hz)) return -ERANGE;
    if (s->dummy_cycles > 256u) return -EINVAL;
    return 0;
}

int spi_arb_pick_next(const uint32_t *deadlines, uint32_t n)
{
    if (!deadlines || n == 0u) return -EINVAL;
    uint32_t best = 0u;
    for (uint32_t i = 1u; i < n; i++) {
        if (deadlines[i] && (!deadlines[best] || deadlines[i] < deadlines[best]))
            best = i;
    }
    return (int)best;
}

/* ---- §12 I2C ---- */
int i2c_msg_validate(const struct dyad_i2c_msg *m)
{
    if (!m) return -EINVAL;
    if (!i2c_addr_valid(m->addr, m->addr > 0x7fu)) return -EINVAL;
    if (m->clk_hz > 1000000u) return -ERANGE;
    return 0;
}

int i2c_health_record(struct dyad_i2c_health *h, enum dyad_i2c_err err)
{
    if (!h) return -EINVAL;
    if (err == I2C_ERR_NACK_ADDR || err == I2C_ERR_NACK_DATA) h->nacks++;
    else if (err == I2C_ERR_ARB_LOST) h->arb_lost++;
    else if (err == I2C_ERR_STRETCH_TO) h->stretch_to++;
    return 0;
}

int i2c_addr_valid(uint16_t addr, bool ten_bit)
{
    if (ten_bit) return addr <= 0x3ffu;
    return addr >= 0x08u && addr <= 0x77u;
}

/* ---- §13 UART ---- */
int uart_admit_rate(uint32_t baud, uint32_t buf_bytes, uint32_t service_us)
{
    if (!baud || !buf_bytes) return -EINVAL;
    uint64_t bytes_per_s = baud / 10u;
    if (!bytes_per_s) return 0;
    uint64_t fill_us = ((uint64_t)buf_bytes * 1000000ull) / bytes_per_s;
    return (service_us < fill_us) ? 0 : -EBUSY;
}

int uart_pattern_scan(const uint8_t *buf, size_t len, uint8_t pat, uint32_t *pos_out)
{
    if (!buf || !pos_out) return -EINVAL;
    for (size_t i = 0; i < len; i++) {
        if (buf[i] == pat) { *pos_out = (uint32_t)i; return 1; }
    }
    return 0;
}

bool uart_fc_assert_rts(const struct dyad_uart_meta *m, uint32_t rx_used)
{
    if (!m || !m->fc_hi_wm) return false;
    return rx_used >= m->fc_hi_wm;
}
