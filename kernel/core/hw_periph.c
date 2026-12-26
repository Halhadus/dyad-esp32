/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Stateful Peripheral Session Managers (§11–§18). Lazy-allocated (4 B static BSS). */
#include <dyad/kernel.h>
#include <dyad/hw_periph.h>
#include <dyad/mm.h>
#include <dyad/sync.h>
#ifndef HOST_TEST
#include <dyad/dev.h>
#include <dyad/proc.h>
#include <uapi/dyad/ioctl.h>
#endif

struct hwp_spi_s { uint8_t used, bus, cs, mode, width, excl; uint16_t rsv; uint32_t id, hz, actual_hz, xfers, bytes; int32_t owner; };
struct hwp_i2c_s { uint8_t used, bus, ten_bit, rtc_bus; uint16_t addr, rsv; uint32_t id, hz, nacks, recoveries, txs; int32_t owner; };
struct hwp_uart_s { uint8_t used, port, bits, parity, stop, rs485_d, inv, pat, hi_wm, lo_wm, console_own, rsv; uint32_t id, baud, errs; int32_t owner; };
struct hwp_adc_s { uint8_t used, unit, ch, atten, shift, alo, ahi, rsv; uint16_t lo, hi, hyst, last_raw; uint32_t id, rate_hz, samples; uint64_t last_ts; int32_t owner; };
struct hwp_touch_p { uint32_t base, filt, thresh, hyst; uint8_t deb, wake, touched, rsv; };
struct hwp_pwm_s { uint8_t used, grp, timer, op, latched, cbc, rsv[2]; uint32_t id, freq_hz, faults; uint16_t dt_r, dt_f; int32_t owner; };
struct hwp_pcnt_u { uint8_t gated, rsv[3]; uint32_t filt_cyc; int32_t wp; int16_t hw_last; int16_t rsv2; int64_t accum; };
struct hwp_rmt_c { uint8_t used, start, blocks, rsv; uint32_t carrier_hz; uint16_t loop_cnt, rsv2; };
struct hwp_i2s_s { uint8_t used, port, bits, mode, dir_mask, paused, rsv[2]; uint32_t id, rate_hz, tdm_mask, xruns; uint64_t pos; int32_t owner; };

struct hwp_state {
    struct hwp_spi_s   spi[HWP_MAX_SESS];
    struct hwp_i2c_s   i2c[HWP_MAX_SESS];
    struct hwp_uart_s  uart[4];
    struct hwp_adc_s   adc[4];
    struct hwp_touch_p touch[15];
    uint32_t           touch_grp_mask;
    struct hwp_pwm_s   pwm[HWP_MAX_SESS];
    int32_t            sdm_val[8];
    struct hwp_pcnt_u  pcnt[4];
    uint8_t            rmt_mask;
    struct hwp_rmt_c   rmt[8];
    struct hwp_i2s_s   i2s[4];
    uint32_t           next_id;
};

static struct hwp_state *g_hwp = NULL;
static spinlock_t g_hwp_lock = SPINLOCK_INIT;

static XIP_TEXT struct hwp_state *hwp_ensure(void)
{
    if (g_hwp) return g_hwp;
    g_hwp = kzalloc(sizeof(*g_hwp), MEM_INTERNAL);
    if (!g_hwp) return NULL;
    g_hwp->next_id = 1u;
    return g_hwp;
}

/* ---- §11 SPI ---- */
XIP_TEXT int hwp_spi_open(uint8_t bus, uint8_t cs, uint32_t hz, uint8_t mode, uint8_t width, bool excl, int pid, uint32_t *out)
{
    if ((bus != 2u && bus != 3u) || !hz || hz > 80000000u || mode > 3u || (width != 1u && width != 2u && width != 4u) || !out)
        return -EINVAL;
    uint32_t fl = spin_lock_irqsave(&g_hwp_lock);
    struct hwp_state *st = hwp_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hwp_lock, fl); return -ENOMEM; }
    for (uint32_t i = 0; i < HWP_MAX_SESS; i++) {
        if (st->spi[i].used && st->spi[i].bus == bus && (st->spi[i].excl || excl) && st->spi[i].owner != pid) {
            spin_unlock_irqrestore(&g_hwp_lock, fl); return -EBUSY;
        }
    }
    for (uint32_t i = 0; i < HWP_MAX_SESS; i++) {
        if (!st->spi[i].used) {
            struct hwp_spi_s *s = &st->spi[i];
            memset(s, 0, sizeof(*s));
            s->used = 1u; s->bus = bus; s->cs = cs; s->hz = hz; s->mode = mode;
            s->width = width; s->excl = excl ? 1u : 0u; s->id = st->next_id++; s->owner = pid;
            uint32_t div = 80000000u / hz; if (!div) div = 1u;
            s->actual_hz = 80000000u / div;
            *out = s->id;
            spin_unlock_irqrestore(&g_hwp_lock, fl);
            return 0;
        }
    }
    spin_unlock_irqrestore(&g_hwp_lock, fl);
    return -ENOSPC;
}

XIP_TEXT int hwp_spi_xfer_seq(uint32_t sid, uint32_t cmd_b, uint32_t addr_b, uint32_t dummy, uint32_t data_bytes, uint32_t dl_us, uint32_t *hz_out)
{
    if (cmd_b > 16u || addr_b > 32u || dummy > 64u) return -EINVAL;
    (void)dl_us;
    uint32_t fl = spin_lock_irqsave(&g_hwp_lock);
    if (!g_hwp) { spin_unlock_irqrestore(&g_hwp_lock, fl); return -ENOENT; }
    for (uint32_t i = 0; i < HWP_MAX_SESS; i++) {
        if (g_hwp->spi[i].used && g_hwp->spi[i].id == sid) {
            g_hwp->spi[i].xfers++; g_hwp->spi[i].bytes += data_bytes;
            if (hz_out) *hz_out = g_hwp->spi[i].actual_hz;
            spin_unlock_irqrestore(&g_hwp_lock, fl);
            return 0;
        }
    }
    spin_unlock_irqrestore(&g_hwp_lock, fl);
    return -ENOENT;
}

XIP_TEXT int hwp_spi_close(uint32_t sid, int pid)
{
    uint32_t fl = spin_lock_irqsave(&g_hwp_lock);
    if (!g_hwp) { spin_unlock_irqrestore(&g_hwp_lock, fl); return -ENOENT; }
    for (uint32_t i = 0; i < HWP_MAX_SESS; i++) {
        if (g_hwp->spi[i].used && g_hwp->spi[i].id == sid && g_hwp->spi[i].owner == pid) {
            g_hwp->spi[i].used = 0u; spin_unlock_irqrestore(&g_hwp_lock, fl); return 0;
        }
    }
    spin_unlock_irqrestore(&g_hwp_lock, fl);
    return -ENOENT;
}

/* ---- §12 I2C / RTC-I2C ---- */
XIP_TEXT int hwp_i2c_open(uint8_t bus, uint16_t addr, bool ten_bit, bool rtc_bus, uint32_t hz, int pid, uint32_t *out)
{
    if (bus > 1u || !out || !hz || hz > 1000000u) return -EINVAL;
    if (!ten_bit && (addr < 0x08u || addr > 0x77u)) return -EINVAL;
    if (ten_bit && addr > 0x3ffu) return -EINVAL;
    uint32_t fl = spin_lock_irqsave(&g_hwp_lock);
    struct hwp_state *st = hwp_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hwp_lock, fl); return -ENOMEM; }
    for (uint32_t i = 0; i < HWP_MAX_SESS; i++) {
        if (!st->i2c[i].used) {
            struct hwp_i2c_s *s = &st->i2c[i];
            memset(s, 0, sizeof(*s));
            s->used = 1u; s->bus = bus; s->addr = addr; s->ten_bit = ten_bit ? 1u : 0u;
            s->rtc_bus = rtc_bus ? 1u : 0u; s->hz = hz; s->id = st->next_id++; s->owner = pid;
            *out = s->id;
            spin_unlock_irqrestore(&g_hwp_lock, fl);
            return 0;
        }
    }
    spin_unlock_irqrestore(&g_hwp_lock, fl);
    return -ENOSPC;
}

XIP_TEXT int hwp_i2c_txrx(uint32_t sid, uint16_t tx, uint16_t rx, bool rpt_start, int err_sim, uint32_t *nacks_out)
{
    (void)tx; (void)rx; (void)rpt_start;
    uint32_t fl = spin_lock_irqsave(&g_hwp_lock);
    if (!g_hwp) { spin_unlock_irqrestore(&g_hwp_lock, fl); return -ENOENT; }
    for (uint32_t i = 0; i < HWP_MAX_SESS; i++) {
        if (g_hwp->i2c[i].used && g_hwp->i2c[i].id == sid) {
            g_hwp->i2c[i].txs++;
            if (err_sim) g_hwp->i2c[i].nacks++;
            if (nacks_out) *nacks_out = g_hwp->i2c[i].nacks;
            spin_unlock_irqrestore(&g_hwp_lock, fl);
            return err_sim ? -EIO : 0;
        }
    }
    spin_unlock_irqrestore(&g_hwp_lock, fl);
    return -ENOENT;
}

XIP_TEXT int hwp_i2c_recover(uint32_t sid, uint8_t pol, uint32_t *rec_out)
{
    if (pol > 2u) return -EINVAL;
    uint32_t fl = spin_lock_irqsave(&g_hwp_lock);
    if (!g_hwp) { spin_unlock_irqrestore(&g_hwp_lock, fl); return -ENOENT; }
    for (uint32_t i = 0; i < HWP_MAX_SESS; i++) {
        if (g_hwp->i2c[i].used && g_hwp->i2c[i].id == sid) {
            g_hwp->i2c[i].recoveries++;
            if (rec_out) *rec_out = g_hwp->i2c[i].recoveries;
            spin_unlock_irqrestore(&g_hwp_lock, fl);
            return 0;
        }
    }
    spin_unlock_irqrestore(&g_hwp_lock, fl);
    return -ENOENT;
}

/* ---- §13 UART / UHCI ---- */
XIP_TEXT int hwp_uart_open(uint8_t port, uint32_t baud, uint8_t bits, uint8_t par, uint8_t stop, uint8_t rs485, int pid, uint32_t *out)
{
    if (port > 2u || !baud || baud > 5000000u || bits < 5u || bits > 8u || par > 2u || stop < 1u || stop > 2u || !out) return -EINVAL;
    uint32_t fl = spin_lock_irqsave(&g_hwp_lock);
    struct hwp_state *st = hwp_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hwp_lock, fl); return -ENOMEM; }
    for (uint32_t i = 0; i < 4u; i++) {
        if (!st->uart[i].used) {
            struct hwp_uart_s *u = &st->uart[i];
            memset(u, 0, sizeof(*u));
            u->used = 1u; u->port = port; u->baud = baud; u->bits = bits; u->parity = par;
            u->stop = stop; u->rs485_d = rs485; u->id = st->next_id++; u->owner = pid;
            *out = u->id;
            spin_unlock_irqrestore(&g_hwp_lock, fl);
            return 0;
        }
    }
    spin_unlock_irqrestore(&g_hwp_lock, fl);
    return -ENOSPC;
}

XIP_TEXT int hwp_uart_ctrl(uint32_t sid, uint8_t inv, uint8_t pat, uint8_t hi, uint8_t lo, bool take_con)
{
    uint32_t fl = spin_lock_irqsave(&g_hwp_lock);
    if (!g_hwp) { spin_unlock_irqrestore(&g_hwp_lock, fl); return -ENOENT; }
    for (uint32_t i = 0; i < 4u; i++) {
        if (g_hwp->uart[i].used && g_hwp->uart[i].id == sid) {
            g_hwp->uart[i].inv = inv; g_hwp->uart[i].pat = pat;
            g_hwp->uart[i].hi_wm = hi; g_hwp->uart[i].lo_wm = lo;
            g_hwp->uart[i].console_own = take_con ? 1u : 0u;
            spin_unlock_irqrestore(&g_hwp_lock, fl);
            return 0;
        }
    }
    spin_unlock_irqrestore(&g_hwp_lock, fl);
    return -ENOENT;
}

XIP_TEXT int hwp_uart_record_err(uint32_t sid, bool fe, bool pe, bool brk, uint32_t *tot_out)
{
    uint32_t fl = spin_lock_irqsave(&g_hwp_lock);
    if (!g_hwp) { spin_unlock_irqrestore(&g_hwp_lock, fl); return -ENOENT; }
    for (uint32_t i = 0; i < 4u; i++) {
        if (g_hwp->uart[i].used && g_hwp->uart[i].id == sid) {
            if (fe || pe || brk) g_hwp->uart[i].errs++;
            if (tot_out) *tot_out = g_hwp->uart[i].errs;
            spin_unlock_irqrestore(&g_hwp_lock, fl);
            return 0;
        }
    }
    spin_unlock_irqrestore(&g_hwp_lock, fl);
    return -ENOENT;
}

/* ---- §14 ADC ---- */
XIP_TEXT int hwp_adc_open(uint8_t unit, uint8_t ch, uint8_t atten, uint8_t shift, uint32_t rate_hz, int pid, uint32_t *out)
{
    if (unit > 1u || ch > 9u || atten > 3u || shift > 6u || !out) return -EINVAL;
    uint32_t fl = spin_lock_irqsave(&g_hwp_lock);
    struct hwp_state *st = hwp_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hwp_lock, fl); return -ENOMEM; }
    for (uint32_t i = 0; i < 4u; i++) {
        if (!st->adc[i].used) {
            struct hwp_adc_s *a = &st->adc[i];
            memset(a, 0, sizeof(*a));
            a->used = 1u; a->unit = unit; a->ch = ch; a->atten = atten; a->shift = shift;
            a->rate_hz = rate_hz; a->id = st->next_id++; a->owner = pid;
            *out = a->id;
            spin_unlock_irqrestore(&g_hwp_lock, fl);
            return 0;
        }
    }
    spin_unlock_irqrestore(&g_hwp_lock, fl);
    return -ENOSPC;
}

XIP_TEXT int hwp_adc_set_window(uint32_t sid, uint16_t lo, uint16_t hi, uint16_t hyst)
{
    if (lo > hi) return -EINVAL;
    uint32_t fl = spin_lock_irqsave(&g_hwp_lock);
    if (!g_hwp) { spin_unlock_irqrestore(&g_hwp_lock, fl); return -ENOENT; }
    for (uint32_t i = 0; i < 4u; i++) {
        if (g_hwp->adc[i].used && g_hwp->adc[i].id == sid) {
            g_hwp->adc[i].lo = lo; g_hwp->adc[i].hi = hi; g_hwp->adc[i].hyst = hyst;
            spin_unlock_irqrestore(&g_hwp_lock, fl);
            return 0;
        }
    }
    spin_unlock_irqrestore(&g_hwp_lock, fl);
    return -ENOENT;
}

XIP_TEXT int hwp_adc_push_sample(uint32_t sid, uint16_t raw, uint64_t ts_us, uint32_t *mv_out, uint32_t *ev_out)
{
    static const uint16_t mv_fs[4] = { 950u, 1250u, 1750u, 3100u };
    uint32_t fl = spin_lock_irqsave(&g_hwp_lock);
    if (!g_hwp) { spin_unlock_irqrestore(&g_hwp_lock, fl); return -ENOENT; }
    for (uint32_t i = 0; i < 4u; i++) {
        struct hwp_adc_s *a = &g_hwp->adc[i];
        if (a->used && a->id == sid) {
            a->last_raw = raw; a->last_ts = ts_us; a->samples++;
            uint32_t ev = 0u;
            if (a->hi && !a->ahi && raw >= a->hi) { a->ahi = 1u; ev |= 1u; }
            else if (a->ahi && raw + a->hyst < a->hi) a->ahi = 0u;
            if (a->hi && !a->alo && raw <= a->lo) { a->alo = 1u; ev |= 2u; }
            else if (a->alo && raw > a->lo + a->hyst) a->alo = 0u;
            if (mv_out) *mv_out = ((uint32_t)raw * mv_fs[a->atten]) / 4095u;
            if (ev_out) *ev_out = ev;
            spin_unlock_irqrestore(&g_hwp_lock, fl);
            return 0;
        }
    }
    spin_unlock_irqrestore(&g_hwp_lock, fl);
    return -ENOENT;
}

/* ---- §15 Touch ---- */
XIP_TEXT int hwp_touch_cfg_group(uint32_t pad_mask, uint32_t thresh, uint32_t hyst, uint8_t deb, bool wake)
{
    uint32_t fl = spin_lock_irqsave(&g_hwp_lock);
    struct hwp_state *st = hwp_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hwp_lock, fl); return -ENOMEM; }
    st->touch_grp_mask = pad_mask;
    for (uint8_t p = 1u; p <= 14u; p++) {
        if (pad_mask & (1u << p)) {
            st->touch[p].thresh = thresh; st->touch[p].hyst = hyst;
            st->touch[p].deb = deb; st->touch[p].wake = wake ? 1u : 0u;
        }
    }
    spin_unlock_irqrestore(&g_hwp_lock, fl);
    return 0;
}

XIP_TEXT int hwp_touch_sample(uint8_t pad, uint32_t raw, int *edge_out)
{
    if (pad < 1u || pad > 14u) return -EINVAL;
    uint32_t fl = spin_lock_irqsave(&g_hwp_lock);
    struct hwp_state *st = hwp_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hwp_lock, fl); return -ENOMEM; }
    struct hwp_touch_p *t = &st->touch[pad];
    if (!t->base) { t->base = raw; t->filt = raw; }
    else t->filt = (t->filt * 3u + raw) / 4u;
    uint32_t diff = t->base > t->filt ? (t->base - t->filt) : 0u;
    int edge = 0;
    if (!t->touched && t->thresh && diff >= t->thresh) { t->touched = 1u; edge = 1; }
    else if (t->touched && diff + t->hyst < t->thresh) { t->touched = 0u; edge = -1; }
    if (edge_out) *edge_out = edge;
    spin_unlock_irqrestore(&g_hwp_lock, fl);
    return 0;
}

/* ---- §16 MCPWM / LEDC / SDM ---- */
XIP_TEXT int hwp_pwm_reserve(uint8_t grp, uint8_t tmr, uint8_t op, uint32_t freq_hz, uint16_t dtr, uint16_t dtf, int pid, uint32_t *out)
{
    if (grp > 1u || tmr > 2u || op > 2u || !freq_hz || !out) return -EINVAL;
    uint32_t fl = spin_lock_irqsave(&g_hwp_lock);
    struct hwp_state *st = hwp_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hwp_lock, fl); return -ENOMEM; }
    for (uint32_t i = 0; i < HWP_MAX_SESS; i++) {
        if (st->pwm[i].used && st->pwm[i].grp == grp && st->pwm[i].op == op) {
            spin_unlock_irqrestore(&g_hwp_lock, fl); return -EBUSY;
        }
    }
    for (uint32_t i = 0; i < HWP_MAX_SESS; i++) {
        if (!st->pwm[i].used) {
            struct hwp_pwm_s *p = &st->pwm[i];
            memset(p, 0, sizeof(*p));
            p->used = 1u; p->grp = grp; p->timer = tmr; p->op = op;
            p->freq_hz = freq_hz; p->dt_r = dtr; p->dt_f = dtf;
            p->id = st->next_id++; p->owner = pid;
            *out = p->id;
            spin_unlock_irqrestore(&g_hwp_lock, fl);
            return 0;
        }
    }
    spin_unlock_irqrestore(&g_hwp_lock, fl);
    return -ENOSPC;
}

XIP_TEXT int hwp_pwm_fault_op(uint32_t rid, bool trigger, bool cbc, uint32_t *cnt_out)
{
    uint32_t fl = spin_lock_irqsave(&g_hwp_lock);
    if (!g_hwp) { spin_unlock_irqrestore(&g_hwp_lock, fl); return -ENOENT; }
    for (uint32_t i = 0; i < HWP_MAX_SESS; i++) {
        if (g_hwp->pwm[i].used && g_hwp->pwm[i].id == rid) {
            if (trigger) { g_hwp->pwm[i].cbc = cbc ? 1u : 0u; g_hwp->pwm[i].latched = cbc ? 0u : 1u; g_hwp->pwm[i].faults++; }
            else g_hwp->pwm[i].latched = 0u;
            if (cnt_out) *cnt_out = g_hwp->pwm[i].faults;
            spin_unlock_irqrestore(&g_hwp_lock, fl);
            return 0;
        }
    }
    spin_unlock_irqrestore(&g_hwp_lock, fl);
    return -ENOENT;
}

XIP_TEXT int hwp_pwm_fade(uint32_t rid, int32_t cur, int32_t target, int32_t step, int32_t *nxt_out)
{
    (void)rid;
    if (!nxt_out || step <= 0) return -EINVAL;
    int64_t n = cur;
    if (cur < target) n = ((int64_t)cur + step > target) ? target : ((int64_t)cur + step);
    else if (cur > target) n = ((int64_t)cur - step < target) ? target : ((int64_t)cur - step);
    *nxt_out = (int32_t)n;
    return (*nxt_out == target) ? 1 : 0;
}

XIP_TEXT int hwp_sdm_set(uint8_t ch, int32_t density, int32_t *clamped_out)
{
    if (ch > 7u) return -EINVAL;
    if (density < -128) density = -128;
    if (density > 127) density = 127;
    uint32_t fl = spin_lock_irqsave(&g_hwp_lock);
    struct hwp_state *st = hwp_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hwp_lock, fl); return -ENOMEM; }
    st->sdm_val[ch] = density;
    if (clamped_out) *clamped_out = density;
    spin_unlock_irqrestore(&g_hwp_lock, fl);
    return 0;
}

/* ---- §17 PCNT & RMT ---- */
XIP_TEXT int hwp_pcnt_cfg(uint8_t unit, uint32_t glitch_ns, int32_t wp, bool gated, uint32_t *filt_out)
{
    if (unit > 3u) return -EINVAL;
    uint32_t fl = spin_lock_irqsave(&g_hwp_lock);
    struct hwp_state *st = hwp_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hwp_lock, fl); return -ENOMEM; }
    uint64_t cyc64 = ((uint64_t)glitch_ns * 80ULL) / 1000ULL;
    uint32_t cyc = (cyc64 > 1023u) ? 1023u : (uint32_t)cyc64;
    st->pcnt[unit].filt_cyc = cyc; st->pcnt[unit].wp = wp; st->pcnt[unit].gated = gated ? 1u : 0u;
    if (filt_out) *filt_out = cyc;
    spin_unlock_irqrestore(&g_hwp_lock, fl);
    return 0;
}

XIP_TEXT int hwp_pcnt_snap(uint8_t unit, int16_t hw_now, int64_t *acc_out, int *wp_hit)
{
    if (unit > 3u) return -EINVAL;
    uint32_t fl = spin_lock_irqsave(&g_hwp_lock);
    struct hwp_state *st = hwp_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hwp_lock, fl); return -ENOMEM; }
    struct hwp_pcnt_u *p = &st->pcnt[unit];
    int hit = 0;
    if (!p->gated) {
        int16_t d = (int16_t)(hw_now - p->hw_last);
        int64_t prev = p->accum;
        p->hw_last = hw_now; p->accum += d;
        if (p->wp && prev < p->wp && p->accum >= p->wp) hit = 1;
    }
    if (acc_out) *acc_out = p->accum;
    if (wp_hit) *wp_hit = hit;
    spin_unlock_irqrestore(&g_hwp_lock, fl);
    return 0;
}

XIP_TEXT int hwp_rmt_alloc(uint8_t ch, uint8_t blocks, uint32_t carrier_hz, uint16_t loop_cnt, uint8_t *start_out)
{
    if (ch > 7u || !blocks || blocks > 8u || !start_out) return -EINVAL;
    uint32_t fl = spin_lock_irqsave(&g_hwp_lock);
    struct hwp_state *st = hwp_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hwp_lock, fl); return -ENOMEM; }
    if (st->rmt[ch].used) {
        uint8_t old_m = (uint8_t)(((1u << st->rmt[ch].blocks) - 1u) << st->rmt[ch].start);
        st->rmt_mask &= (uint8_t)~old_m;
        st->rmt[ch].used = 0u;
    }
    uint8_t need = (uint8_t)((1u << blocks) - 1u);
    for (uint8_t s = 0; s + blocks <= 8u; s++) {
        uint8_t m = (uint8_t)(need << s);
        if (!(st->rmt_mask & m)) {
            st->rmt_mask |= m;
            st->rmt[ch].used = 1u; st->rmt[ch].start = s; st->rmt[ch].blocks = blocks;
            st->rmt[ch].carrier_hz = carrier_hz; st->rmt[ch].loop_cnt = loop_cnt;
            *start_out = s;
            spin_unlock_irqrestore(&g_hwp_lock, fl);
            return 0;
        }
    }
    spin_unlock_irqrestore(&g_hwp_lock, fl);
    return -ENOSPC;
}

XIP_TEXT int hwp_rmt_free(uint8_t ch)
{
    if (ch > 7u) return -EINVAL;
    uint32_t fl = spin_lock_irqsave(&g_hwp_lock);
    if (g_hwp && g_hwp->rmt[ch].used) {
        uint8_t m = (uint8_t)(((1u << g_hwp->rmt[ch].blocks) - 1u) << g_hwp->rmt[ch].start);
        g_hwp->rmt_mask &= (uint8_t)~m;
        g_hwp->rmt[ch].used = 0u;
    }
    spin_unlock_irqrestore(&g_hwp_lock, fl);
    return 0;
}

/* ---- §18 I2S / PDM ---- */
XIP_TEXT int hwp_i2s_open(uint8_t port, uint32_t rate, uint8_t bits, uint8_t mode, uint8_t dir, uint32_t tdm, int pid, uint32_t *out)
{
    if (port > 1u || !rate || (bits != 8u && bits != 16u && bits != 24u && bits != 32u) || mode > 3u || !out) return -EINVAL;
    uint32_t fl = spin_lock_irqsave(&g_hwp_lock);
    struct hwp_state *st = hwp_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hwp_lock, fl); return -ENOMEM; }
    for (uint32_t i = 0; i < 4u; i++) {
        if (!st->i2s[i].used) {
            struct hwp_i2s_s *s = &st->i2s[i];
            memset(s, 0, sizeof(*s));
            s->used = 1u; s->port = port; s->rate_hz = rate; s->bits = bits;
            s->mode = mode; s->dir_mask = dir; s->tdm_mask = tdm; s->id = st->next_id++; s->owner = pid;
            *out = s->id;
            spin_unlock_irqrestore(&g_hwp_lock, fl);
            return 0;
        }
    }
    spin_unlock_irqrestore(&g_hwp_lock, fl);
    return -ENOSPC;
}

XIP_TEXT int hwp_i2s_step(uint32_t sid, uint32_t frames, bool xrun, uint8_t pol, uint64_t *pos_out, uint32_t *lat_out)
{
    uint32_t fl = spin_lock_irqsave(&g_hwp_lock);
    if (!g_hwp) { spin_unlock_irqrestore(&g_hwp_lock, fl); return -ENOENT; }
    for (uint32_t i = 0; i < 4u; i++) {
        struct hwp_i2s_s *s = &g_hwp->i2s[i];
        if (s->used && s->id == sid) {
            if (xrun) {
                s->xruns++;
                if (pol == 2u) { s->paused = 1u; spin_unlock_irqrestore(&g_hwp_lock, fl); return -EPIPE; }
            }
            if (!s->paused) s->pos += frames;
            if (pos_out) *pos_out = s->pos;
            if (lat_out) *lat_out = s->rate_hz ? (uint32_t)(((uint64_t)frames * 1000000ULL) / s->rate_hz) : 0u;
            spin_unlock_irqrestore(&g_hwp_lock, fl);
            return 0;
        }
    }
    spin_unlock_irqrestore(&g_hwp_lock, fl);
    return -ENOENT;
}

XIP_TEXT int hwp_i2s_ctl(uint32_t sid, bool pause, bool drain, uint32_t *xruns_out)
{
    (void)drain;
    uint32_t fl = spin_lock_irqsave(&g_hwp_lock);
    if (!g_hwp) { spin_unlock_irqrestore(&g_hwp_lock, fl); return -ENOENT; }
    for (uint32_t i = 0; i < 4u; i++) {
        if (g_hwp->i2s[i].used && g_hwp->i2s[i].id == sid) {
            g_hwp->i2s[i].paused = pause ? 1u : 0u;
            if (xruns_out) *xruns_out = g_hwp->i2s[i].xruns;
            spin_unlock_irqrestore(&g_hwp_lock, fl);
            return 0;
        }
    }
    spin_unlock_irqrestore(&g_hwp_lock, fl);
    return -ENOENT;
}

XIP_TEXT void hwp_release_pid(int pid)
{
    if (pid <= 0) return;
    uint32_t fl = spin_lock_irqsave(&g_hwp_lock);
    if (!g_hwp) { spin_unlock_irqrestore(&g_hwp_lock, fl); return; }
    for (uint32_t i = 0; i < HWP_MAX_SESS; i++) {
        if (g_hwp->spi[i].used && g_hwp->spi[i].owner == pid) g_hwp->spi[i].used = 0u;
        if (g_hwp->i2c[i].used && g_hwp->i2c[i].owner == pid) g_hwp->i2c[i].used = 0u;
        if (g_hwp->pwm[i].used && g_hwp->pwm[i].owner == pid) g_hwp->pwm[i].used = 0u;
    }
    for (uint32_t i = 0; i < 4u; i++) {
        if (g_hwp->uart[i].used && g_hwp->uart[i].owner == pid) g_hwp->uart[i].used = 0u;
        if (g_hwp->adc[i].used && g_hwp->adc[i].owner == pid) g_hwp->adc[i].used = 0u;
        if (g_hwp->i2s[i].used && g_hwp->i2s[i].owner == pid) g_hwp->i2s[i].used = 0u;
    }
    spin_unlock_irqrestore(&g_hwp_lock, fl);
}

#ifndef HOST_TEST
static XIP_TEXT int hwperiph_ioctl(void *priv, struct vfs_file *f, uint32_t cmd, void *arg)
{
    (void)priv; (void)f;
    if (!arg) return -EINVAL;
    struct proc *p = proc_current();
    int pid = p ? p->pid : 0;
    struct dyad_hwp_req *r = arg;
    switch (cmd) {
    case DYAD_HWP_SPI_OP:
        if (r->op == 0u) return hwp_spi_open((uint8_t)r->arg0, (uint8_t)r->arg1, r->arg2, 0u, 1u, true, pid, &r->out0);
        if (r->op == 1u) return hwp_spi_xfer_seq(r->arg0, r->arg1 & 0xffu, r->arg1 >> 8, 0u, r->arg2, 1000u, &r->out0);
        return hwp_spi_close(r->arg0, pid);
    case DYAD_HWP_I2C_OP:
        if (r->op == 0u) return hwp_i2c_open((uint8_t)r->arg0, (uint16_t)r->arg1, false, false, r->arg2 ? r->arg2 : 100000u, pid, &r->out0);
        if (r->op == 1u) return hwp_i2c_txrx(r->arg0, (uint16_t)r->arg1, (uint16_t)r->arg2, true, 0, &r->out0);
        return hwp_i2c_recover(r->arg0, (uint8_t)r->arg1, &r->out0);
    case DYAD_HWP_UART_OP:
        if (r->op == 0u) return hwp_uart_open((uint8_t)r->arg0, r->arg1 ? r->arg1 : 115200u, 8u, 0u, 1u, (uint8_t)r->arg2, pid, &r->out0);
        if (r->op == 1u) return hwp_uart_ctrl(r->arg0, (uint8_t)r->arg1, (uint8_t)r->arg2, 96u, 32u, false);
        return hwp_uart_record_err(r->arg0, (r->arg1 & 1u) != 0u, (r->arg1 & 2u) != 0u, (r->arg1 & 4u) != 0u, &r->out0);
    case DYAD_HWP_ADC_TOUCH_OP:
        if (r->op == 0u) return hwp_adc_open((uint8_t)r->arg0, (uint8_t)r->arg1, 3u, 2u, r->arg2, pid, &r->out0);
        if (r->op == 1u) return hwp_adc_set_window(r->arg0, (uint16_t)r->arg1, (uint16_t)r->arg2, 8u);
        if (r->op == 2u) return hwp_adc_push_sample(r->arg0, (uint16_t)r->arg1, r->arg2, &r->out0, &r->out1);
        if (r->op == 3u) return hwp_touch_cfg_group(r->arg0, r->arg1, r->arg2, 2u, true);
        if (r->op == 4u) { int ed = 0; int rc = hwp_touch_sample((uint8_t)r->arg0, r->arg1, &ed); r->out0 = (uint32_t)ed; return rc; }
        return -EINVAL;
    case DYAD_HWP_PWM_PULSE_OP:
        if (r->op == 0u) return hwp_pwm_reserve((uint8_t)(r->arg0 & 1u), (uint8_t)(r->arg0 >> 8), (uint8_t)(r->arg0 >> 16), r->arg1 ? r->arg1 : 1000u, 4u, 4u, pid, &r->out0);
        if (r->op == 1u) return hwp_pwm_fault_op(r->arg0, r->arg1 != 0u, r->arg2 != 0u, &r->out0);
        if (r->op == 2u) { int32_t nxt = 0; int rc = hwp_pwm_fade(r->arg0, (int32_t)r->arg1, (int32_t)r->arg2, 8, &nxt); r->out0 = (uint32_t)nxt; return rc; }
        if (r->op == 3u) { int32_t cl = 0; int rc = hwp_sdm_set((uint8_t)r->arg0, (int32_t)r->arg1, &cl); r->out0 = (uint32_t)cl; return rc; }
        if (r->op == 4u) return hwp_pcnt_cfg((uint8_t)r->arg0, r->arg1, (int32_t)r->arg2, false, &r->out0);
        if (r->op == 5u) { int64_t acc = 0; int hit = 0; int rc = hwp_pcnt_snap((uint8_t)r->arg0, (int16_t)r->arg1, &acc, &hit); r->out0 = (uint32_t)acc; r->out1 = (uint32_t)hit; return rc; }
        if (r->op == 6u) { uint8_t sb = 0; int rc = hwp_rmt_alloc((uint8_t)r->arg0, (uint8_t)r->arg1, r->arg2, 0u, &sb); r->out0 = sb; return rc; }
        if (r->op == 7u) return hwp_rmt_free((uint8_t)r->arg0);
        return -EINVAL;
    case DYAD_HWP_I2S_OP:
        if (r->op == 0u) return hwp_i2s_open((uint8_t)r->arg0, r->arg1 ? r->arg1 : 48000u, 16u, (uint8_t)(r->arg2 & 3u), 3u, r->arg2 >> 8, pid, &r->out0);
        if (r->op == 1u) { uint64_t pos = 0; int rc = hwp_i2s_step(r->arg0, r->arg1, r->arg2 != 0u, 0u, &pos, &r->out1); r->out0 = (uint32_t)pos; return rc; }
        return hwp_i2s_ctl(r->arg0, r->arg1 != 0u, r->arg2 != 0u, &r->out0);
    default:
        return -ENOTTY;
    }
}

static const struct dev_ops hwperiph_ops = { .ioctl = hwperiph_ioctl };
static int hwperiph_dev_init(void) { return dev_register("hwperiph", &hwperiph_ops, NULL, DEV_F_LOCAL_ONLY); }
driver_initcall(hwperiph_dev_init);
#endif
