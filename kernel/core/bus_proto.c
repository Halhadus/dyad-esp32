/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Shared hardware solver, validation, conversion, crypto, WDT, thermal & metric helpers. */
#include <dyad/kernel.h>
#include <dyad/bus_proto.h>

static int32_t calc_err_ppm(uint32_t actual, uint32_t target)
{
    if (target == 0u) return 0;
    int64_t diff = (int64_t)actual - (int64_t)target;
    int64_t ppm = (diff * 1000000ll) / (int64_t)target;
    return (int32_t)MAX(INT32_MIN, MIN((int64_t)INT32_MAX, ppm));
}

int clk_solve_div(uint32_t src_hz, uint32_t target_hz, uint32_t max_div,
                  uint32_t *div_out, uint32_t *actual_hz_out, int32_t *err_ppm_out)
{
    if (!src_hz || !target_hz || !max_div) return -EINVAL;
    uint32_t div = (uint32_t)(((uint64_t)src_hz + (target_hz / 2u)) / target_hz);
    if (div < 1u) div = 1u;
    if (div > max_div) div = max_div;
    uint32_t actual = src_hz / div;
    if (div_out) *div_out = div;
    if (actual_hz_out) *actual_hz_out = actual;
    if (err_ppm_out) *err_ppm_out = calc_err_ppm(actual, target_hz);
    return 0;
}

int can_solve_bittiming(uint32_t apb_hz, uint32_t target_bps, struct dyad_can_timing *out)
{
    if (!apb_hz || !target_bps || !out) return -EINVAL;
    if (target_bps > apb_hz / 16u || target_bps < apb_hz / 3200u) return -ERANGE;
    uint32_t best_err = UINT32_MAX;
    bool found = false;
    struct dyad_can_timing best;
    memset(&best, 0, sizeof(best));
    for (uint32_t tq = 8u; tq <= 25u; tq++) {
        uint32_t tseg1 = (tq * 3u) / 4u - 1u;
        tseg1 = MAX(4u, MAX(tseg1, tq > 9u ? tq - 9u : 0u));
        tseg1 = MIN(16u, MIN(tseg1, tq - 2u));
        uint32_t tseg2 = tq - 1u - tseg1;
        uint64_t denom = (uint64_t)target_bps * tq;
        uint32_t floor_even = (uint32_t)((uint64_t)apb_hz / denom) & ~1u;
        uint32_t first = MAX(2u, MIN(floor_even, 128u));
        uint32_t last = MIN(128u, first + 2u);
        for (uint32_t brp = first; brp <= last; brp += 2u) {
            uint32_t actual = apb_hz / (brp * tq);
            if (!actual) continue;
            int32_t err = calc_err_ppm(actual, target_bps);
            uint32_t aerr = err < 0 ? (0u - (uint32_t)err) : (uint32_t)err;
            if (aerr >= best_err) continue;
            best_err = aerr;
            best.brp = brp;
            best.tseg1 = (uint8_t)tseg1;
            best.tseg2 = (uint8_t)tseg2;
            best.sjw = tseg2 >= 2u ? 2u : 1u;
            best.sample_pct = (uint8_t)(((1u + tseg1) * 100u) / tq);
            best.actual_bps = actual;
            best.err_ppm = err;
            found = true;
        }
    }
    if (!found) return -ERANGE;
    *out = best;
    return 0;
}

int pwm_solve_cfg(uint32_t src_hz, uint32_t target_hz, uint32_t max_div, uint32_t max_ticks,
                  struct dyad_pwm_sol *out)
{
    if (!src_hz || !target_hz || !max_div || max_ticks < 2u || !out) return -EINVAL;
    uint32_t div = 1u;
    uint32_t ticks = src_hz / target_hz;
    if (ticks > max_ticks) {
        div = 1u + (ticks - 1u) / max_ticks;
        if (div > max_div) return -ERANGE;
        ticks = src_hz / (target_hz * div);
    }
    if (ticks < 2u) return -ERANGE;
    out->div_num = div;
    out->period_ticks = ticks;
    out->actual_hz = src_hz / (div * ticks);
    uint8_t bits = 0u;
    for (uint32_t v = ticks; v > 1u; v >>= 1) bits++;
    out->eff_bits = bits;
    return 0;
}

uint32_t pcnt_ns_to_filter_cycles(uint32_t apb_hz, uint32_t ns)
{
    uint64_t cyc = ((uint64_t)apb_hz * (uint64_t)ns) / 1000000000ull;
    return cyc > 1023u ? 1023u : (uint32_t)cyc;
}

uint32_t pcnt_calc_hz(int32_t pulses, uint32_t window_us)
{
    if (!window_us) return 0u;
    uint32_t ap = pulses < 0 ? 0u - (uint32_t)pulses : (uint32_t)pulses;
    uint64_t hz = (uint64_t)ap * 1000000u / window_us;
    return (uint32_t)MIN(hz, UINT32_MAX);
}

int rmt_validate_symbols(const uint32_t *syms, size_t count, uint32_t max_dur_ticks)
{
    if (!syms || count == 0u || max_dur_ticks == 0u) return -EINVAL;
    for (size_t i = 0; i < count; i++) {
        uint32_t d0 = syms[i] & 0x7fffu;
        uint32_t d1 = (syms[i] >> 16) & 0x7fffu;
        if (d0 > max_dur_ticks || d1 > max_dur_ticks) return -ERANGE;
    }
    return 0;
}

int rmt_solve_clk_div(uint32_t src_hz, uint32_t tick_hz, uint32_t *div_out, uint32_t *actual_hz_out)
{
    return clk_solve_div(src_hz, tick_hz, 255u, div_out, actual_hz_out, NULL);
}

int i2s_solve_clock(uint32_t src_hz, uint32_t sample_rate, uint8_t slot_bits,
                    uint8_t channels, uint16_t mclk_mult, struct dyad_i2s_clk_sol *out)
{
    if (!src_hz || !sample_rate || !slot_bits || !channels || !out) return -EINVAL;
    uint32_t frame_bits = (uint32_t)slot_bits * channels;
    if (sample_rate > UINT32_MAX / MAX(frame_bits, mclk_mult)) return -ERANGE;
    uint32_t target_bck = sample_rate * frame_bits;
    uint32_t div = 1u, actual_bck = 0u;
    int32_t err = 0;
    int r = clk_solve_div(src_hz, target_bck, 255u, &div, &actual_bck, &err);
    if (r < 0) return r;
    out->bck_div = div;
    out->bck_hz = actual_bck;
    out->mclk_hz = mclk_mult ? (sample_rate * mclk_mult) : actual_bck;
    out->err_ppm = err;
    return 0;
}

int32_t i2s_drift_ppm(uint64_t expected_samples, uint64_t actual_samples)
{
    if (!expected_samples) return 0;
    int64_t diff = (int64_t)actual_samples - (int64_t)expected_samples;
    return (int32_t)((diff * 1000000ll) / (int64_t)expected_samples);
}

int32_t adc_raw_to_mv(uint16_t raw, uint16_t max_raw, int32_t gain_mv, int32_t offset_mv)
{
    if (!max_raw) return 0;
    int64_t mv = (int64_t)raw * gain_mv / max_raw + offset_mv;
    return (int32_t)MAX(INT32_MIN, MIN(mv, INT32_MAX));
}

uint64_t adc_reconstruct_ts(uint64_t start_us, uint32_t sample_idx, uint32_t sample_rate_hz)
{
    if (!sample_rate_hz) return start_us;
    return start_us + ((uint64_t)sample_idx * 1000000ull) / (uint64_t)sample_rate_hz;
}

int disp_validate_timing(const struct dyad_disp_timing *t, uint32_t *refresh_mhz_out)
{
    if (!t || !t->width || !t->height || !t->pclk_hz) return -EINVAL;
    uint32_t htot = (uint32_t)t->width + t->hbp + t->hfp + t->hsw;
    uint32_t vtot = (uint32_t)t->height + t->vbp + t->vfp + t->vsw;
    uint64_t px_per_frame = (uint64_t)htot * (uint64_t)vtot;
    if (!px_per_frame) return -EINVAL;
    if (refresh_mhz_out)
        *refresh_mhz_out = (uint32_t)(((uint64_t)t->pclk_hz * 1000ull) / px_per_frame);
    return 0;
}

size_t spi_segment_len(size_t total, size_t max_chunk)
{
    if (!max_chunk) return total;
    return total < max_chunk ? total : max_chunk;
}

int uart_solve_baud(uint32_t apb_hz, uint32_t target_baud, uint32_t *div_int,
                    uint32_t *div_frac, uint32_t *actual_baud, int32_t *err_ppm)
{
    if (!apb_hz || !target_baud) return -EINVAL;
    uint64_t scaled = ((uint64_t)apb_hz * 16ull + (target_baud / 2u)) / target_baud;
    uint32_t di = (uint32_t)(scaled >> 4);
    uint32_t df = (uint32_t)(scaled & 0xfu);
    if (di == 0u || di > 0xfffu) return -ERANGE;
    uint32_t act = (uint32_t)(((uint64_t)apb_hz * 16ull) / scaled);
    if (div_int) *div_int = di;
    if (div_frac) *div_frac = df;
    if (actual_baud) *actual_baud = act;
    if (err_ppm) *err_ppm = calc_err_ppm(act, target_baud);
    return 0;
}

int uart_solve_clock(uint32_t source_hz, uint32_t baud, uint32_t *sclk_div,
                     uint32_t *div_int, uint32_t *div_frac)
{
    if (!source_hz || !baud || !sclk_div) return -EINVAL;
    uint64_t span = (uint64_t)baud * 0xfffu;
    uint32_t div = (uint32_t)(((uint64_t)source_hz + span - 1u) / span);
    if (div > 256u) return -ERANGE;
    int r = uart_solve_baud(source_hz / div, baud, div_int, div_frac, NULL, NULL);
    if (r == 0) *sclk_div = div;
    return r;
}

uint32_t gpio_pack_group_val(uint32_t mask, uint32_t logical_bits)
{
    uint32_t out = 0u, bit = 0u;
    for (uint32_t i = 0; i < 32u; i++) {
        if (mask & (1u << i)) {
            if (logical_bits & (1u << bit)) out |= (1u << i);
            bit++;
        }
    }
    return out;
}

uint32_t gpio_unpack_group_val(uint32_t mask, uint32_t reg_val)
{
    uint32_t out = 0u, bit = 0u;
    for (uint32_t i = 0; i < 32u; i++) {
        if (mask & (1u << i)) {
            if (reg_val & (1u << i)) out |= (1u << bit);
            bit++;
        }
    }
    return out;
}

int dma_validate_chain(const struct dyad_dma_desc_check *descs, uint32_t count,
                       size_t max_chunk, size_t align, size_t *total_bytes_out)
{
    if (!descs || count == 0u || count > 64u || max_chunk == 0u) return -EINVAL;
    size_t tot = 0u;
    uint32_t cur = 0u;
    uint64_t visited = 0u;
    while (cur != UINT32_MAX) {
        if (cur >= count) return -ERANGE;
        if (visited & (1ull << cur)) return -EDEADLK;
        visited |= (1ull << cur);
        const struct dyad_dma_desc_check *d = &descs[cur];
        if (d->addr == 0u || d->len == 0u || d->len > max_chunk) return -EINVAL;
        if (align > 1u && (d->addr % align) != 0u) return -EINVAL;
        if (tot > SIZE_MAX - d->len) return -EOVERFLOW;
        tot += d->len;
        cur = d->next_idx;
    }
    if (total_bytes_out) *total_bytes_out = tot;
    return 0;
}

bool crypto_ct_eq(const uint8_t *a, const uint8_t *b, size_t n)
{
    if (!a || !b) return false;
    uint8_t diff = 0u;
    for (size_t i = 0; i < n; i++) diff |= (uint8_t)(a[i] ^ b[i]);
    return diff == 0u;
}

bool crypto_ctr_will_overflow(uint32_t ctr, size_t len_bytes)
{
    size_t blocks = (len_bytes + 15u) / 16u;
    return blocks > (size_t)(UINT32_MAX - ctr);
}

size_t crypto_pkcs7_pad(uint8_t *buf, size_t data_len, size_t block_size, size_t cap)
{
    if (!buf || block_size == 0u || block_size > 255u) return 0u;
    size_t pad = block_size - (data_len % block_size);
    if (data_len > cap || pad > cap - data_len) return 0u;
    for (size_t i = 0; i < pad; i++) buf[data_len + i] = (uint8_t)pad;
    return data_len + pad;
}

int crypto_pkcs7_unpad(const uint8_t *buf, size_t len, size_t block_size, size_t *out_len)
{
    if (!buf || !out_len || len == 0u || block_size == 0u || (len % block_size) != 0u)
        return -EINVAL;
    uint8_t pad = buf[len - 1u];
    if (pad == 0u || pad > block_size || pad > len) return -EBADMSG;
    uint8_t bad = 0u;
    for (size_t i = 0; i < pad; i++) bad |= (uint8_t)(buf[len - 1u - i] ^ pad);
    if (bad != 0u) return -EBADMSG;
    *out_len = len - pad;
    return 0;
}

bool uaccess_range_ok(uintptr_t addr, size_t len)
{
    if (addr == 0u || len == 0u || addr > UINTPTR_MAX - len) return false;
    uintptr_t end = addr + len;
    /* ESP32-S3 valid DRAM/PSRAM/DROM ranges (reject peripheral & ROM/kernel unmapped holes) */
    if (addr >= 0x3fcd8000u && end <= 0x3fce0000u) return true; /* user stack */
    if (addr >= 0x3c000000u && end <= 0x3cb00000u) return true; /* PSRAM window */
    return false;
}

void wdt_agg_init(struct dyad_wdt_agg *a) { if (a) { a->reg_mask = 0u; a->seen_mask = 0u; } }
int  wdt_agg_register(struct dyad_wdt_agg *a, uint8_t id)
{
    if (!a || id >= 32u) return -EINVAL;
    a->reg_mask |= (1u << id);
    return 0;
}
void wdt_agg_checkin(struct dyad_wdt_agg *a, uint8_t id) { if (a && id < 32u) a->seen_mask |= (1u << id); }
bool wdt_agg_all_ok(const struct dyad_wdt_agg *a) { return a && a->reg_mask != 0u && ((a->seen_mask & a->reg_mask) == a->reg_mask); }
void wdt_agg_reset_round(struct dyad_wdt_agg *a) { if (a) a->seen_mask = 0u; }

int32_t thermal_roc_c10_s(int16_t prev_c10, int16_t cur_c10, uint32_t dt_ms)
{
    if (!dt_ms) return 0;
    return (int32_t)(((int64_t)(cur_c10 - prev_c10) * 1000ll) / (int64_t)dt_ms);
}

bool thermal_hyst_step(bool prev_active, int16_t temp_c10, int16_t trip_c10, int16_t hyst_c10)
{
    if (!prev_active) return temp_c10 >= trip_c10;
    return temp_c10 > (trip_c10 - hyst_c10);
}

struct dyad_metric metric_make(uint64_t val, enum dyad_metric_unit unit, enum dyad_metric_validity validity)
{
    struct dyad_metric m = { .value = val, .unit = (uint8_t)unit, .validity = (uint8_t)validity, .reserved = 0u };
    return m;
}

struct dyad_metric metric_delta(const struct dyad_metric *now, const struct dyad_metric *base)
{
    struct dyad_metric m = { 0 };
    if (!now || !base || now->unit != base->unit) return m;
    m.value = now->value >= base->value ? (now->value - base->value) : 0u;
    m.unit = now->unit;
    m.validity = now->validity > base->validity ? now->validity : base->validity;
    return m;
}
