/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Extended Peripheral Controls (§11-§18). Lazy-allocated (4 B static BSS). */
#include <dyad/kernel.h>
#include <dyad/hw_busext.h>
#include <dyad/mm.h>
#include <dyad/sync.h>
#ifndef HOST_TEST
#include <dyad/dev.h>
#include <dyad/proc.h>
#include <uapi/dyad/ioctl.h>
#endif

struct hbx_state {
    uint32_t spi_fence, spi_slave_q, spi_timing_cfg;
    uint32_t i2c_rec, i2c_slave_ev, rtc_i2c_ret, rtc_i2c_cal;
    uint32_t uart_pool_b, uart_ev, uart_admit;
    int32_t  uhci_owner;
    uint32_t uhci_pkts;
    int32_t  adc_gain, adc_off;
    uint32_t adc_settle, adc_wm, sensor_seq;
    uint32_t touch_base[15], touch_prox[15];
    uint64_t touch_ts[15];
    uint32_t pwm_duty, pwm_phase, pwm_cap_q, pwm_cap_ovf, pwm_sync_mask, pwm_pulse_rem;
    uint8_t  ledc_timer[8];
    uint32_t sdm_active_mask;
    uint32_t pcnt_freq[4];
    uint32_t rmt_tx_q, rmt_rx_q, rmt_idle, rmt_filt, rmt_partial, rmt_sync_mask, rmt_ts;
    uint32_t i2s_mclk_ratio, i2s_ppm, i2s_fmt, i2s_wm, i2s_handoffs;
    uint32_t pdm_clk_hz;
    uint8_t  pdm_flags;
};

static struct hbx_state *g_hbx = NULL;
static spinlock_t g_hbx_lock = SPINLOCK_INIT;

static XIP_TEXT struct hbx_state *hbx_ensure(void)
{
    if (g_hbx) return g_hbx;
    g_hbx = kzalloc(sizeof(*g_hbx), MEM_INTERNAL);
    return g_hbx;
}

/* ---- §11 SPI ---- */
XIP_TEXT int hbx_spi_timing(uint8_t bus, uint8_t cs_s, uint8_t cs_h, bool keep, uint8_t ind, uint32_t *out)
{
    (void)bus;
    uint32_t fl = spin_lock_irqsave(&g_hbx_lock);
    struct hbx_state *st = hbx_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hbx_lock, fl); return -ENOMEM; }
    st->spi_timing_cfg = cs_s | ((uint32_t)cs_h << 8) | ((uint32_t)ind << 16) | (keep ? (1u << 24) : 0u);
    if (out) *out = st->spi_timing_cfg;
    spin_unlock_irqrestore(&g_hbx_lock, fl);
    return 0;
}

XIP_TEXT int hbx_spi_xfer_adv(uint8_t bus, uint16_t bits, bool hd, bool sg, uint32_t *fence)
{
    (void)bus; (void)hd; (void)sg;
    if (!bits) return -EINVAL;
    uint32_t fl = spin_lock_irqsave(&g_hbx_lock);
    struct hbx_state *st = hbx_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hbx_lock, fl); return -ENOMEM; }
    st->spi_fence++;
    if (fence) *fence = st->spi_fence;
    spin_unlock_irqrestore(&g_hbx_lock, fl);
    return 0;
}

XIP_TEXT int hbx_spi_slave_op(uint8_t bus, uint32_t rx_len, uint8_t ovf_pol, bool rdy, uint32_t *q_out)
{
    (void)bus; (void)ovf_pol; (void)rdy;
    uint32_t fl = spin_lock_irqsave(&g_hbx_lock);
    struct hbx_state *st = hbx_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hbx_lock, fl); return -ENOMEM; }
    st->spi_slave_q += rx_len;
    if (q_out) *q_out = st->spi_slave_q;
    spin_unlock_irqrestore(&g_hbx_lock, fl);
    return 0;
}

/* ---- §12 I2C / RTC-I2C ---- */
XIP_TEXT int hbx_i2c_diag(uint8_t bus, uint32_t stretch_us, bool arb, uint32_t part, uint32_t *rec)
{
    (void)bus; (void)stretch_us; (void)part;
    uint32_t fl = spin_lock_irqsave(&g_hbx_lock);
    struct hbx_state *st = hbx_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hbx_lock, fl); return -ENOMEM; }
    if (arb) st->i2c_rec++;
    if (rec) *rec = st->i2c_rec;
    spin_unlock_irqrestore(&g_hbx_lock, fl);
    return 0;
}

XIP_TEXT int hbx_i2c_probe(uint8_t bus, uint16_t addr, uint32_t *ack)
{
    (void)bus;
    if (addr < 0x08u || addr > 0x77u) return -EINVAL;
    if (ack) *ack = (addr == 0x50u || addr == 0x68u || addr == 0x3cu) ? 1u : 0u;
    return 0;
}

XIP_TEXT int hbx_i2c_slave_op(uint8_t bus, uint32_t len, bool rpt, bool stretch, uint32_t *ev)
{
    (void)bus; (void)len; (void)rpt; (void)stretch;
    uint32_t fl = spin_lock_irqsave(&g_hbx_lock);
    struct hbx_state *st = hbx_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hbx_lock, fl); return -ENOMEM; }
    st->i2c_slave_ev++;
    if (ev) *ev = st->i2c_slave_ev;
    spin_unlock_irqrestore(&g_hbx_lock, fl);
    return 0;
}

XIP_TEXT int hbx_rtc_i2c_op(uint32_t reg, uint32_t val, uint32_t cal_ns, uint32_t *ret)
{
    uint32_t fl = spin_lock_irqsave(&g_hbx_lock);
    struct hbx_state *st = hbx_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hbx_lock, fl); return -ENOMEM; }
    st->rtc_i2c_cal = cal_ns;
    st->rtc_i2c_ret = (reg << 16) | (val & 0xffffu);
    if (ret) *ret = st->rtc_i2c_ret;
    spin_unlock_irqrestore(&g_hbx_lock, fl);
    return 0;
}

/* ---- §13 UART / UHCI ---- */
XIP_TEXT int hbx_uart_pool(uint8_t port, uint32_t rx_sz, uint32_t tx_sz, bool zcr, bool zct, uint32_t *out)
{
    (void)port; (void)zcr; (void)zct;
    if (!rx_sz && !tx_sz) return -EINVAL;
    uint32_t fl = spin_lock_irqsave(&g_hbx_lock);
    struct hbx_state *st = hbx_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hbx_lock, fl); return -ENOMEM; }
    st->uart_pool_b = rx_sz + tx_sz;
    if (out) *out = st->uart_pool_b;
    spin_unlock_irqrestore(&g_hbx_lock, fl);
    return 0;
}

XIP_TEXT int hbx_uart_evt(uint8_t port, uint32_t rx_to_us, bool idle, bool brk, bool coll, uint32_t *ev)
{
    (void)port; (void)rx_to_us;
    uint32_t fl = spin_lock_irqsave(&g_hbx_lock);
    struct hbx_state *st = hbx_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hbx_lock, fl); return -ENOMEM; }
    if (idle) st->uart_ev |= 1u;
    if (brk)  st->uart_ev |= 2u;
    if (coll) st->uart_ev |= 4u;
    if (ev) *ev = st->uart_ev;
    spin_unlock_irqrestore(&g_hbx_lock, fl);
    return 0;
}

XIP_TEXT int hbx_uart_clk(uint8_t port, uint8_t src, uint32_t baud, bool xon, uint8_t wake, uint32_t *adm)
{
    (void)port; (void)src; (void)xon; (void)wake;
    if (!baud) return -EINVAL;
    uint32_t fl = spin_lock_irqsave(&g_hbx_lock);
    struct hbx_state *st = hbx_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hbx_lock, fl); return -ENOMEM; }
    st->uart_admit = (baud <= 5000000u) ? 1u : 0u;
    if (adm) *adm = st->uart_admit;
    spin_unlock_irqrestore(&g_hbx_lock, fl);
    return st->uart_admit ? 0 : -ENOSPC;
}

XIP_TEXT int hbx_uhci_op(uint8_t op, uint32_t len, int pid, uint32_t *out0)
{
    uint32_t fl = spin_lock_irqsave(&g_hbx_lock);
    struct hbx_state *st = hbx_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hbx_lock, fl); return -ENOMEM; }
    if (op == 0u) {
        if (st->uhci_owner && st->uhci_owner != pid) { spin_unlock_irqrestore(&g_hbx_lock, fl); return -EBUSY; }
        st->uhci_owner = pid;
    } else if (op == 1u) {
        if (st->uhci_owner && st->uhci_owner != pid) { spin_unlock_irqrestore(&g_hbx_lock, fl); return -EPERM; }
        st->uhci_pkts += len;
    } else {
        if (st->uhci_owner && st->uhci_owner != pid) { spin_unlock_irqrestore(&g_hbx_lock, fl); return -EPERM; }
        st->uhci_owner = 0;
    }
    if (out0) *out0 = st->uhci_pkts;
    spin_unlock_irqrestore(&g_hbx_lock, fl);
    return 0;
}

/* ---- §14 ADC & Sensor ABI ---- */
XIP_TEXT int hbx_adc_caps(uint8_t unit, uint32_t *ch_mask, uint32_t *fmt)
{
    if (unit > 1u) return -EINVAL;
    if (ch_mask) *ch_mask = 0x3ffu; /* 10 channels */
    if (fmt) *fmt = 12u;            /* 12-bit */
    return 0;
}

XIP_TEXT int hbx_adc_cal(uint8_t unit, int32_t gain_q12, int32_t off_mv, uint32_t settle_us, uint32_t *unc_mv)
{
    (void)unit;
    uint32_t fl = spin_lock_irqsave(&g_hbx_lock);
    struct hbx_state *st = hbx_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hbx_lock, fl); return -ENOMEM; }
    st->adc_gain = gain_q12; st->adc_off = off_mv; st->adc_settle = settle_us;
    if (unc_mv) *unc_mv = (settle_us < 10u) ? 25u : 8u;
    spin_unlock_irqrestore(&g_hbx_lock, fl);
    return 0;
}

XIP_TEXT int hbx_adc_acq(uint8_t unit, uint32_t scan_mask, uint32_t fin_n, uint8_t trig, uint8_t ovf, uint32_t *wm)
{
    (void)unit; (void)trig; (void)ovf;
    if (!scan_mask) return -EINVAL;
    uint32_t fl = spin_lock_irqsave(&g_hbx_lock);
    struct hbx_state *st = hbx_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hbx_lock, fl); return -ENOMEM; }
    st->adc_wm = fin_n ? fin_n : 16u;
    if (wm) *wm = st->adc_wm;
    spin_unlock_irqrestore(&g_hbx_lock, fl);
    return 0;
}

XIP_TEXT int hbx_sensor_buf_push(uint32_t sid, uint32_t sample, uint64_t ts_us, uint32_t *seq)
{
    (void)sid; (void)sample; (void)ts_us;
    uint32_t fl = spin_lock_irqsave(&g_hbx_lock);
    struct hbx_state *st = hbx_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hbx_lock, fl); return -ENOMEM; }
    st->sensor_seq++;
    if (seq) *seq = st->sensor_seq;
    spin_unlock_irqrestore(&g_hbx_lock, fl);
    return 0;
}

/* ---- §15 Touch ---- */
XIP_TEXT int hbx_touch_caps(uint32_t *mask, uint32_t *scan_us)
{
    if (mask) *mask = 0x7ffeu; /* pads 1..14 */
    if (scan_us) *scan_us = 250u;
    return 0;
}

XIP_TEXT int hbx_touch_read(uint8_t pad, uint32_t raw, uint64_t ts_us, uint32_t *base_out, uint32_t *prox_out)
{
    if (pad < 1u || pad > 14u) return -EINVAL;
    uint32_t fl = spin_lock_irqsave(&g_hbx_lock);
    struct hbx_state *st = hbx_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hbx_lock, fl); return -ENOMEM; }
    if (!st->touch_base[pad]) st->touch_base[pad] = raw;
    st->touch_ts[pad] = ts_us;
    st->touch_prox[pad] = st->touch_base[pad] > raw ? (st->touch_base[pad] - raw) : 0u;
    if (base_out) *base_out = st->touch_base[pad];
    if (prox_out) *prox_out = st->touch_prox[pad];
    spin_unlock_irqrestore(&g_hbx_lock, fl);
    return 0;
}

/* ---- §16 MCPWM / LEDC / SDM ---- */
XIP_TEXT int hbx_pwm_topo(uint32_t *groups, uint32_t *res_bits)
{
    if (groups) *groups = 2u;
    if (res_bits) *res_bits = 16u;
    return 0;
}

XIP_TEXT int hbx_pwm_ctl(uint8_t grp, uint8_t op, uint32_t duty, uint32_t phase, uint32_t *out0)
{
    (void)grp; (void)op;
    uint32_t fl = spin_lock_irqsave(&g_hbx_lock);
    struct hbx_state *st = hbx_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hbx_lock, fl); return -ENOMEM; }
    st->pwm_duty = duty; st->pwm_phase = phase;
    st->pwm_sync_mask |= (1u << (grp & 1u));
    if (out0) *out0 = st->pwm_duty;
    spin_unlock_irqrestore(&g_hbx_lock, fl);
    return 0;
}

XIP_TEXT int hbx_pwm_cap(uint8_t grp, uint32_t ts_cyc, bool ovf, uint32_t *qcnt)
{
    (void)grp; (void)ts_cyc;
    uint32_t fl = spin_lock_irqsave(&g_hbx_lock);
    struct hbx_state *st = hbx_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hbx_lock, fl); return -ENOMEM; }
    st->pwm_cap_q++;
    if (ovf) st->pwm_cap_ovf++;
    if (qcnt) *qcnt = st->pwm_cap_q;
    spin_unlock_irqrestore(&g_hbx_lock, fl);
    return 0;
}

XIP_TEXT int hbx_ledc_bind(uint8_t ch, uint8_t timer, uint32_t *shared_mask)
{
    if (ch >= 8u || timer >= 4u) return -EINVAL;
    uint32_t fl = spin_lock_irqsave(&g_hbx_lock);
    struct hbx_state *st = hbx_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hbx_lock, fl); return -ENOMEM; }
    st->ledc_timer[ch] = timer;
    uint32_t m = 0u;
    for (uint8_t i = 0; i < 8u; i++) if (st->ledc_timer[i] == timer) m |= (1u << i);
    if (shared_mask) *shared_mask = m;
    spin_unlock_irqrestore(&g_hbx_lock, fl);
    return 0;
}

XIP_TEXT int hbx_sdm_sync_stop(uint32_t mask, bool stop, uint32_t *active)
{
    uint32_t fl = spin_lock_irqsave(&g_hbx_lock);
    struct hbx_state *st = hbx_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hbx_lock, fl); return -ENOMEM; }
    if (stop) st->sdm_active_mask &= ~mask;
    else st->sdm_active_mask |= mask;
    if (active) *active = st->sdm_active_mask;
    spin_unlock_irqrestore(&g_hbx_lock, fl);
    return 0;
}

/* ---- §17 PCNT / RMT ---- */
XIP_TEXT int hbx_pcnt_adv(uint8_t unit, uint32_t dt_us, int32_t delta, bool ext_rst, uint32_t *freq_hz)
{
    if (unit > 3u) return -EINVAL;
    uint32_t fl = spin_lock_irqsave(&g_hbx_lock);
    struct hbx_state *st = hbx_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hbx_lock, fl); return -ENOMEM; }
    uint32_t ad = (uint32_t)(delta < 0 ? -(int64_t)delta : (int64_t)delta);
    uint32_t f = (!ext_rst && dt_us) ? (uint32_t)(((uint64_t)ad * 1000000ULL) / dt_us) : 0u;
    st->pcnt_freq[unit] = f;
    if (freq_hz) *freq_hz = f;
    spin_unlock_irqrestore(&g_hbx_lock, fl);
    return 0;
}

XIP_TEXT int hbx_rmt_adv(uint8_t ch, uint8_t op, uint32_t a0, uint32_t a1, uint32_t *out0)
{
    if (ch > 7u) return -EINVAL;
    uint32_t fl = spin_lock_irqsave(&g_hbx_lock);
    struct hbx_state *st = hbx_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hbx_lock, fl); return -ENOMEM; }
    if (op == 0u) st->rmt_tx_q += a0;
    else if (op == 1u) { st->rmt_rx_q += a0; st->rmt_idle = a1; }
    else if (op == 2u) { st->rmt_filt = a0; st->rmt_partial = a1; }
    else if (op == 3u) st->rmt_sync_mask |= (1u << ch);
    else st->rmt_ts = a0;
    if (out0) *out0 = (op == 0u) ? st->rmt_tx_q : (op == 1u ? st->rmt_rx_q : st->rmt_sync_mask);
    spin_unlock_irqrestore(&g_hbx_lock, fl);
    return 0;
}

/* ---- §18 I2S / PDM ---- */
XIP_TEXT int hbx_i2s_clk(uint8_t port, uint32_t rate, uint16_t mclk_r, uint8_t pol, uint32_t *ppm)
{
    (void)port; (void)pol;
    if (!rate) return -EINVAL;
    uint32_t fl = spin_lock_irqsave(&g_hbx_lock);
    struct hbx_state *st = hbx_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hbx_lock, fl); return -ENOMEM; }
    st->i2s_mclk_ratio = mclk_r;
    uint64_t denom = (uint64_t)rate * 32ULL;
    uint64_t div = denom ? (160000000ULL / denom) : 1ULL;
    if (!div) div = 1ULL;
    uint64_t act = 160000000ULL / (div * 32ULL);
    uint64_t d = act > rate ? (act - rate) : (rate - act);
    st->i2s_ppm = (uint32_t)((d * 1000000ULL) / rate);
    if (ppm) *ppm = st->i2s_ppm;
    spin_unlock_irqrestore(&g_hbx_lock, fl);
    return 0;
}

XIP_TEXT int hbx_i2s_fmt(uint8_t port, uint8_t slot_w, uint8_t samp_w, uint8_t align, bool fdup, uint32_t *out)
{
    (void)port;
    if (!slot_w || samp_w > slot_w) return -EINVAL;
    uint32_t fl = spin_lock_irqsave(&g_hbx_lock);
    struct hbx_state *st = hbx_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hbx_lock, fl); return -ENOMEM; }
    st->i2s_fmt = slot_w | ((uint32_t)samp_w << 8) | ((uint32_t)align << 16) | (fdup ? (1u << 24) : 0u);
    if (out) *out = st->i2s_fmt;
    spin_unlock_irqrestore(&g_hbx_lock, fl);
    return 0;
}

XIP_TEXT int hbx_i2s_ring(uint8_t port, uint32_t pb, bool zct, bool zcr, uint8_t ovr, uint32_t *wm)
{
    (void)port; (void)zct; (void)zcr; (void)ovr;
    if (!pb) return -EINVAL;
    uint32_t fl = spin_lock_irqsave(&g_hbx_lock);
    struct hbx_state *st = hbx_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hbx_lock, fl); return -ENOMEM; }
    st->i2s_wm = pb / 2u;
    if (wm) *wm = st->i2s_wm;
    spin_unlock_irqrestore(&g_hbx_lock, fl);
    return 0;
}

XIP_TEXT int hbx_pdm_cfg(uint8_t port, uint32_t clk_hz, bool hwc, bool raw, uint8_t dec, uint8_t lines)
{
    (void)port; (void)dec; (void)lines;
    if (!clk_hz) return -EINVAL;
    uint32_t fl = spin_lock_irqsave(&g_hbx_lock);
    struct hbx_state *st = hbx_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hbx_lock, fl); return -ENOMEM; }
    st->pdm_clk_hz = clk_hz;
    st->pdm_flags = (hwc ? 1u : 0u) | (raw ? 2u : 0u);
    spin_unlock_irqrestore(&g_hbx_lock, fl);
    return 0;
}

XIP_TEXT int hbx_audio_handoff(uint8_t port, uint32_t buf_id, uint32_t dsp_id, uint32_t *out)
{
    (void)port; (void)buf_id; (void)dsp_id;
    uint32_t fl = spin_lock_irqsave(&g_hbx_lock);
    struct hbx_state *st = hbx_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hbx_lock, fl); return -ENOMEM; }
    st->i2s_handoffs++;
    if (out) *out = st->i2s_handoffs;
    spin_unlock_irqrestore(&g_hbx_lock, fl);
    return 0;
}

XIP_TEXT void hbx_release_pid(int pid)
{
    if (pid <= 0) return;
    uint32_t fl = spin_lock_irqsave(&g_hbx_lock);
    if (g_hbx && g_hbx->uhci_owner == pid) g_hbx->uhci_owner = 0;
    spin_unlock_irqrestore(&g_hbx_lock, fl);
}

#ifndef HOST_TEST
static XIP_TEXT int hwbusext_ioctl(void *priv, struct vfs_file *f, uint32_t cmd, void *arg)
{
    (void)priv; (void)f;
    if (!arg) return -EINVAL;
    struct proc *p = proc_current();
    int pid = p ? p->pid : 0;
    struct dyad_hbx_req *r = arg;
    switch (cmd) {
    case DYAD_HBX_BUS_OP:
        if (r->op == 0u) return hbx_spi_timing((uint8_t)r->arg0, (uint8_t)r->arg1, (uint8_t)(r->arg1 >> 8), r->arg2 != 0u, 0u, &r->out0);
        if (r->op == 1u) return hbx_spi_xfer_adv((uint8_t)r->arg0, (uint16_t)(r->arg1 ? r->arg1 : 16u), (r->arg2 & 1u) != 0u, (r->arg2 & 2u) != 0u, &r->out0);
        if (r->op == 2u) return hbx_spi_slave_op((uint8_t)r->arg0, r->arg1, 0u, r->arg2 != 0u, &r->out0);
        if (r->op == 3u) return hbx_i2c_diag((uint8_t)r->arg0, r->arg1, r->arg2 != 0u, 0u, &r->out0);
        if (r->op == 4u) return hbx_i2c_probe((uint8_t)r->arg0, (uint16_t)r->arg1, &r->out0);
        if (r->op == 5u) return hbx_i2c_slave_op((uint8_t)r->arg0, r->arg1, true, false, &r->out0);
        if (r->op == 6u) return hbx_rtc_i2c_op(r->arg0, r->arg1, r->arg2, &r->out0);
        return hbx_uhci_op((uint8_t)r->arg0, r->arg1, pid, &r->out0);
    case DYAD_HBX_UART_ADC_OP:
        if (r->op == 0u) return hbx_uart_pool((uint8_t)r->arg0, r->arg1, r->arg2, true, true, &r->out0);
        if (r->op == 1u) return hbx_uart_evt((uint8_t)r->arg0, r->arg1, (r->arg2 & 1u) != 0u, (r->arg2 & 2u) != 0u, (r->arg2 & 4u) != 0u, &r->out0);
        if (r->op == 2u) return hbx_uart_clk((uint8_t)r->arg0, 0u, r->arg1 ? r->arg1 : 115200u, true, '\n', &r->out0);
        if (r->op == 3u) return hbx_adc_caps((uint8_t)r->arg0, &r->out0, &r->out1);
        if (r->op == 4u) return hbx_adc_cal((uint8_t)r->arg0, (int32_t)r->arg1, 0, r->arg2, &r->out0);
        if (r->op == 5u) return hbx_adc_acq((uint8_t)r->arg0, r->arg1 ? r->arg1 : 1u, r->arg2, 0u, 0u, &r->out0);
        if (r->op == 6u) return hbx_sensor_buf_push(r->arg0, r->arg1, r->arg2, &r->out0);
        return hbx_touch_read((uint8_t)(r->arg0 ? r->arg0 : 1u), r->arg1, r->arg2, &r->out0, &r->out1);
    case DYAD_HBX_PWM_PULSE_OP:
        if (r->op == 0u) return hbx_pwm_topo(&r->out0, &r->out1);
        if (r->op == 1u) return hbx_pwm_ctl((uint8_t)r->arg0, 0u, r->arg1, r->arg2, &r->out0);
        if (r->op == 2u) return hbx_pwm_cap((uint8_t)r->arg0, r->arg1, r->arg2 != 0u, &r->out0);
        if (r->op == 3u) return hbx_ledc_bind((uint8_t)r->arg0, (uint8_t)r->arg1, &r->out0);
        if (r->op == 4u) return hbx_sdm_sync_stop(r->arg0, r->arg1 != 0u, &r->out0);
        if (r->op == 5u) return hbx_pcnt_adv((uint8_t)r->arg0, r->arg1 ? r->arg1 : 1000u, (int32_t)r->arg2, false, &r->out0);
        return hbx_rmt_adv((uint8_t)r->arg0, (uint8_t)(r->arg1 & 0xffu), r->arg1 >> 8, r->arg2, &r->out0);
    case DYAD_HBX_AUDIO_OP:
        if (r->op == 0u) return hbx_i2s_clk((uint8_t)r->arg0, r->arg1 ? r->arg1 : 48000u, (uint8_t)r->arg2, 0u, &r->out0);
        if (r->op == 1u) return hbx_i2s_fmt((uint8_t)r->arg0, (uint8_t)(r->arg1 ? r->arg1 : 16u), (uint8_t)(r->arg2 ? r->arg2 : 16u), 0u, true, &r->out0);
        if (r->op == 2u) return hbx_i2s_ring((uint8_t)r->arg0, r->arg1 ? r->arg1 : 512u, true, true, 0u, &r->out0);
        if (r->op == 3u) return hbx_pdm_cfg((uint8_t)r->arg0, r->arg1 ? r->arg1 : 1024000u, true, false, 64u, 1u);
        return hbx_audio_handoff((uint8_t)r->arg0, r->arg1, r->arg2, &r->out0);
    default:
        return -ENOTTY;
    }
}

static const struct dev_ops hwbusext_ops = { .ioctl = hwbusext_ioctl };
static int hwbusext_dev_init(void) { return dev_register("hwbusext", &hwbusext_ops, NULL, DEV_F_LOCAL_ONLY); }
driver_initcall(hwbusext_dev_init);
#endif
