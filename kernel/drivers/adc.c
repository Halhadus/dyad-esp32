/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <dyad/kernel.h>
#include <dyad/dev.h>
#include <dyad/gdma.h>
#include <dyad/irq.h>
#include <dyad/mm.h>
#include <dyad/power.h>
#include <dyad/sync.h>
#include <dyad/time.h>
#include <dyad/media_fw.h>
#include <dyad/cap_analog_pwm.h>
#include <uapi/dyad/ioctl.h>
#include "../arch/xtensa/regs.h"

static struct dyad_adc_thresh_state adc_thresh_st[2];
static struct dyad_touch_state touch_st[15];

extern uint32_t efuse_errata_flags(void);
extern void rng_set_saradc_active(bool active);

#define EFUSE_RD_SYS_PART1_DATA0_REG (DR_EFUSE_BASE + 0x005cu)
#define ADC_DMA_BUF_BYTES 512u
#define ADC_SAMPLE_RING   64u
#define TOUCH_EV_MAX      16u

struct adc_sample_rec {
    uint64_t ts_us;
    uint16_t raw;
    uint16_t meta;
};

struct touch_event_rec {
    uint64_t ts_us;
    uint8_t  pad;
    uint8_t  pressed;
    uint16_t value;
};

static uint32_t adc_cal_vref_mv = 1100u;
static bool adc_cal_valid = false;
static bool adc_cont_running = false;
static int adc_dma_ch = -1;
static uint8_t *adc_dma_buf = NULL;
static struct adc_sample_rec adc_ring[ADC_SAMPLE_RING];
static uint32_t adc_rhead = 0, adc_rtail = 0;
static uint32_t adc_dropped_samples = 0;

static uint16_t touch_baseline[15];
static uint32_t touch_thresh[15];
static struct touch_event_rec touch_evs[TOUCH_EV_MAX];
static uint32_t touch_ev_head = 0, touch_ev_tail = 0;
static uint32_t adc_thresh_hits = 0;
static bool wifi_using_adc2 = false;
static spinlock_t adc_lock = SPINLOCK_INIT;

__attribute__((section(".iram1.text")))
void adc2_set_wifi_active(bool active) { wifi_using_adc2 = active; }
bool adc_is_calibrated(void) { return adc_cal_valid; }
uint32_t adc_dropped_count(void) { return adc_dropped_samples; }

static void adc_load_efuse_cal(void)
{
    uint32_t d0 = REG_READ(EFUSE_RD_SYS_PART1_DATA0_REG);
    uint32_t delta = (d0 >> 7) & 0x7fu;
    if (delta != 0u && delta != 0x7fu) {
        int32_t sign = (delta & BIT(6)) ? -1 : 1;
        adc_cal_vref_mv = (uint32_t)(1100 + sign * (int32_t)(delta & 0x3fu) * 7);
        adc_cal_valid = true;
    } else {
        adc_cal_valid = false;
    }
}

static uint32_t adc_raw_to_mv(uint16_t raw, uint8_t atten)
{
    static const uint32_t fs_mv[4] = { 950u, 1250u, 1750u, 3100u };
    uint32_t fs = (fs_mv[atten & 3u] * adc_cal_vref_mv) / 1100u;
    return ((uint32_t)raw * fs) / 4095u;
}

static uint16_t adc_read_oneshot(uint8_t unit, uint8_t ch, uint8_t atten)
{
    if (unit == 2 && wifi_using_adc2) return 0u;
    uint32_t meas_reg = (unit == 2) ? SENS_SAR_MEAS2_CTRL2_REG : SENS_SAR_MEAS1_CTRL2_REG;
    uint32_t mux_reg  = (unit == 2) ? (DR_SENS_BASE + 0x0034u) : SENS_SAR_MEAS1_MUX_REG;
    uint32_t att_reg  = (unit == 2) ? (DR_SENS_BASE + 0x0038u) : (DR_SENS_BASE + 0x0014u);
    REG_CLR_BIT(mux_reg, BIT(31));
    uint32_t cur = REG_READ(att_reg);
    cur &= ~(3u << (ch * 2u));
    cur |= ((uint32_t)(atten & 3u) << (ch * 2u));
    REG_WRITE(att_reg, cur);
    uint32_t pad_bits = BIT(31) | ((1u << (uint32_t)ch) << 19) | BIT(18);
    REG_WRITE(meas_reg, pad_bits);
    REG_WRITE(meas_reg, pad_bits | BIT(17));
    uint32_t spins = 50000u;
    while (!(REG_READ(meas_reg) & BIT(16)) && --spins) { }
    return (uint16_t)(REG_READ(meas_reg) & 0xfffu);
}

static void adc_kick_dma(void);

static void adc_dma_done(int ch, enum gdma_dir dir, int status, void *arg)
{
    (void)ch; (void)dir; (void)arg;
    uint32_t fl = spin_lock_irqsave(&adc_lock);
    if (!adc_cont_running || !adc_dma_buf) {
        spin_unlock_irqrestore(&adc_lock, fl);
        return;
    }
    if (status == 0) {
        uint64_t now = (uint64_t)ktime_get_us();
        const uint16_t *samples = (const uint16_t *)adc_dma_buf;
        size_t n = ADC_DMA_BUF_BYTES / 2u;
        for (size_t i = 0; i < n; i++) {
            uint32_t idx = adc_rhead % ADC_SAMPLE_RING;
            adc_ring[idx].ts_us = now;
            adc_ring[idx].raw = samples[i] & 0xfffu;
            adc_ring[idx].meta = (uint16_t)((samples[i] >> 12) & 0xfu);
            adc_rhead++;
            if (adc_rhead - adc_rtail > ADC_SAMPLE_RING) {
                adc_dropped_samples++;
                adc_rtail = adc_rhead - ADC_SAMPLE_RING;
            }
        }
    }
    bool rekick = adc_cont_running && adc_dma_ch >= 0 && adc_dma_buf != NULL;
    spin_unlock_irqrestore(&adc_lock, fl);
    if (rekick) adc_kick_dma();
}

static void adc_kick_dma(void)
{
    if (adc_dma_ch < 0 || !adc_dma_buf) return;
    (void)gdma_set_callback(adc_dma_ch, GDMA_DIR_RX, adc_dma_done, NULL);
    (void)gdma_periph_start(adc_dma_ch, GDMA_PERI_ADC, adc_dma_buf, ADC_DMA_BUF_BYTES, NULL, 0);
}

__attribute__((section(".iram1.text")))
static void adc_isr(void *arg)
{
    (void)arg;
    uint32_t st = REG_READ(APB_SARADC_INT_RAW_REG);
    REG_WRITE(APB_SARADC_INT_CLR_REG, st);
    if (st & (BIT(28) | BIT(29))) adc_thresh_hits++;
}

static int adc_cont_start(const struct dyad_adc_cont_cfg *c)
{
    if (!c || c->num_patterns == 0 || c->num_patterns > 8 || (c->unit != 1 && c->unit != 2))
        return -EINVAL;
    /* ESP32-S3 errata: ADC2 continuous DMA yields unstable readings */
    if (c->unit == 2 && (efuse_errata_flags() & BIT(0))) return -EOPNOTSUPP;
    if (c->unit == 2 && wifi_using_adc2) return -EBUSY;
    uint32_t fl = spin_lock_irqsave(&adc_lock);
    if (adc_cont_running) {
        spin_unlock_irqrestore(&adc_lock, fl);
        return -EBUSY;
    }
    spin_unlock_irqrestore(&adc_lock, fl);
    pm_runtime_get(DYAD_PM_SARADC);
    rng_set_saradc_active(true);
    REG_SET_BIT(SYSTEM_PERIP_CLK_EN0_REG, SYSTEM_CLK_EN_APB_SARADC);
    REG_CLR_BIT(SYSTEM_PERIP_RST_EN0_REG, SYSTEM_CLK_EN_APB_SARADC);
    uint32_t hz = c->sample_hz ? c->sample_hz : 20000u;
    if (hz > 200000u) hz = 200000u;
    uint32_t div = CONFIG_APB_FREQ_HZ / (hz * 25u);
    if (div < 16u) div = 16u;
    if (div > 255u) div = 255u;
    /* BIT(21)=CLK_SEL=APB, BIT(20)=APB_SARADC_CLK_EN */
    REG_WRITE(APB_SARADC_CLKM_CONF_REG, BIT(21) | BIT(20) | (div & 0xffu));

    /* Pack four 6-bit pattern entries per 24-bit register: shifts 18, 12, 6, 0 */
    uint32_t tab[2] = {0, 0};
    for (int i = 0; i < c->num_patterns && i < 8; i++) {
        uint8_t entry = (uint8_t)(((c->channels[i] & 0xfu) << 2) | (c->atten[i] & 3u));
        tab[i / 4] |= ((uint32_t)entry << (18 - (i % 4) * 6));
    }
    if (c->unit == 1) {
        REG_WRITE(APB_SARADC_SAR1_PATT_TAB1, tab[0]);
        REG_WRITE(APB_SARADC_SAR1_PATT_TAB1 + 4u, tab[1]);
    } else {
        REG_WRITE(APB_SARADC_SAR2_PATT_TAB1, tab[0]);
        REG_WRITE(APB_SARADC_SAR2_PATT_TAB1 + 4u, tab[1]);
    }
    if (c->filter_en) {
        REG_SET_BIT(APB_SARADC_FILTER_CTRL0_REG, BIT(31)); /* pulse FILTER_RESET */
        REG_CLR_BIT(APB_SARADC_FILTER_CTRL0_REG, BIT(31));
        uint32_t fch = (uint32_t)(c->channels[0] & 0x1fu);
        REG_WRITE(APB_SARADC_FILTER_CTRL0_REG, (fch << 19));
        REG_WRITE(DR_APB_SARADC_BASE + 0x08u, ((uint32_t)(c->filter_coeff & 7u) << 1) | BIT(0));
    }
    if (!adc_dma_buf) adc_dma_buf = kmemalign(32u, ADC_DMA_BUF_BYTES, MEM_INTERNAL | MEM_DMA | MEM_ZERO);
    if (!adc_dma_buf) { rng_set_saradc_active(false); pm_runtime_put(DYAD_PM_SARADC); return -ENOMEM; }
    if (adc_dma_ch < 0) adc_dma_ch = gdma_alloc_rx_prio(8u);
    if (adc_dma_ch < 0) {
        kfree(adc_dma_buf);
        adc_dma_buf = NULL;
        rng_set_saradc_active(false);
        pm_runtime_put(DYAD_PM_SARADC);
        return -EBUSY;
    }
    fl = spin_lock_irqsave(&adc_lock);
    adc_rhead = adc_rtail = 0;
    adc_dropped_samples = 0;
    adc_cont_running = true;
    spin_unlock_irqrestore(&adc_lock, fl);
    adc_kick_dma();
    uint32_t ctrl = REG_READ(APB_SARADC_CTRL_REG);
    if (c->unit == 1) {
        ctrl &= ~(BIT(5) | (0xfu << 15));
        ctrl |= ((uint32_t)(c->num_patterns - 1u) << 15);
    } else {
        ctrl &= ~(0xfu << 19);
        ctrl |= BIT(5) | ((uint32_t)(c->num_patterns - 1u) << 19);
    }
    ctrl |= BIT(1); /* APB_SARADC_START */
    REG_WRITE(APB_SARADC_CTRL_REG, ctrl);
    /* BIT(31)=APB_SARADC_APB_ADC_TRANS; EOF_NUM counts 4-byte units */
    REG_WRITE(APB_SARADC_DMA_CONF_REG, BIT(31) | (ADC_DMA_BUF_BYTES / 4u));
    return 0;
}

static int adc_cont_stop(void)
{
    uint32_t fl = spin_lock_irqsave(&adc_lock);
    bool was_running = adc_cont_running;
    adc_cont_running = false;
    int ch = adc_dma_ch;
    adc_dma_ch = -1;
    uint8_t *buf = adc_dma_buf;
    adc_dma_buf = NULL;
    spin_unlock_irqrestore(&adc_lock, fl);

    if (was_running) {
        REG_CLR_BIT(APB_SARADC_DMA_CONF_REG, BIT(31));
        REG_CLR_BIT(APB_SARADC_CTRL_REG, BIT(1));
    }
    if (ch >= 0) {
        gdma_set_callback(ch, GDMA_DIR_RX, NULL, NULL);
        gdma_periph_stop(ch, GDMA_DIR_RX);
        gdma_free_rx(ch);
    }
    if (buf) kfree(buf);
    if (was_running) {
        rng_set_saradc_active(false);
        pm_runtime_put(DYAD_PM_SARADC);
    }
    return 0;
}

static ssize_t adc_read(void *priv, struct vfs_file *f, void *buf, size_t n)
{
    (void)priv; (void)f;
    if (!buf || n < sizeof(struct adc_sample_rec)) return -EINVAL;
    size_t max_recs = n / sizeof(struct adc_sample_rec);
    struct adc_sample_rec *out = buf;
    size_t got = 0;
    uint32_t fl = spin_lock_irqsave(&adc_lock);
    while (got < max_recs && adc_rtail != adc_rhead) {
        out[got++] = adc_ring[adc_rtail % ADC_SAMPLE_RING];
        adc_rtail++;
    }
    spin_unlock_irqrestore(&adc_lock, fl);
    return (ssize_t)(got * sizeof(struct adc_sample_rec));
}

static XIP_TEXT int adc_ioctl(void *priv, struct vfs_file *f, uint32_t cmd, void *arg)
{
    (void)f;
    uint8_t unit = (uint8_t)(uintptr_t)priv;
    if (cmd == DYAD_ADC_CONT_STOP) return adc_cont_stop();
    if (!arg) return -EINVAL;
    if (cmd == DYAD_ADC_READ) {
        extern uint64_t adc_reconstruct_ts(uint64_t start_us, uint32_t sample_idx, uint32_t sample_rate_hz);
        struct dyad_adc_req *r = arg;
        if (r->channel > 9 || r->atten > 3) return -EINVAL;
        uint32_t fl = spin_lock_irqsave(&adc_lock);
        pm_runtime_get(DYAD_PM_SARADC);
        uint16_t samples[4];
        for (int i = 0; i < 4; i++) samples[i] = adc_read_oneshot(unit, r->channel, r->atten);
        r->raw = (uint16_t)adc_oversample_avg(samples, 4u, 2u);
        r->mv = adc_raw_to_mv(r->raw, r->atten);
        for (int ti = 0; ti < 2; ti++) {
            if (adc_thresh_st[ti].high)
                (void)adc_eval_thresh(&adc_thresh_st[ti], r->raw);
        }
        (void)adc_reconstruct_ts((uint64_t)ktime_get_us(), 0u, 1000u);
        pm_runtime_put(DYAD_PM_SARADC);
        spin_unlock_irqrestore(&adc_lock, fl);
        return 0;
    }
    if (cmd == DYAD_ADC_CONT_START) return adc_cont_start(arg);
    if (cmd == DYAD_ADC_SET_THRESH) {
        const struct dyad_adc_thresh *t = arg;
        if (t->idx > 1 || t->low > t->high) return -EINVAL;
        pm_runtime_get(DYAD_PM_SARADC);
        uint32_t fl = spin_lock_irqsave(&adc_lock);
        adc_thresh_st[t->idx].low = t->low;
        adc_thresh_st[t->idx].high = t->high;
        adc_thresh_st[t->idx].hyst = 8u;
        adc_thresh_st[t->idx].active_lo = 0u;
        adc_thresh_st[t->idx].active_hi = 0u;
        uint32_t reg = t->idx ? APB_SARADC_THRES1_CTRL_REG : APB_SARADC_THRES0_CTRL_REG;
        /* APB_SARADC_THRES{0,1}_CTRL_REG: low[30:18] | high[17:5] | ch[4:0] */
        REG_WRITE(reg, ((uint32_t)(t->low & 0x1fffu) << 18) | ((uint32_t)(t->high & 0x1fffu) << 5) | (t->channel & 0x1fu));
        /* Enable/disable monitor in APB_SARADC_THRES_CTRL_REG (0x58): THRES0_EN=BIT(31), THRES1_EN=BIT(30) */
        uint32_t en_bit = t->idx ? BIT(30) : BIT(31);
        if (t->enable) {
            REG_SET_BIT(DR_APB_SARADC_BASE + 0x58u, en_bit);
            REG_SET_BIT(APB_SARADC_INT_ENA_REG, t->idx ? BIT(28) : BIT(29));
        } else {
            REG_CLR_BIT(DR_APB_SARADC_BASE + 0x58u, en_bit);
            REG_CLR_BIT(APB_SARADC_INT_ENA_REG, t->idx ? BIT(28) : BIT(29));
        }
        spin_unlock_irqrestore(&adc_lock, fl);
        pm_runtime_put(DYAD_PM_SARADC);
        return 0;
    }
    return -ENOTTY;
}

static uint32_t touch_read_raw(uint8_t pad)
{
    /* Clear TOUCH_START_FSM_EN (BIT 14) when driving TOUCH_START_FORCE (BIT 16) from SW. */
    REG_CLR_BIT(RTC_CNTL_TOUCH_CTRL2_REG, BIT(14));
    REG_SET_BIT(RTC_CNTL_TOUCH_CTRL2_REG, BIT(16));
    REG_CLR_BIT(RTC_CNTL_TOUCH_CTRL2_REG, BIT(15));
    REG_SET_BIT(RTC_CNTL_TOUCH_CTRL2_REG, BIT(15));
    uint32_t spins = 10000u;
    while (!(REG_READ(SENS_SAR_TOUCH_SCAN_CTRL) & BIT(31)) && --spins) { }
    return REG_READ(SENS_SAR_TOUCH_STATUS(pad)) & 0x3fffffu;
}

static void touch_push_event(uint8_t pad, uint8_t pressed, uint16_t value)
{
    uint32_t idx = touch_ev_head % TOUCH_EV_MAX;
    touch_evs[idx].ts_us = (uint64_t)ktime_get_us();
    touch_evs[idx].pad = pad;
    touch_evs[idx].pressed = pressed;
    touch_evs[idx].value = value;
    touch_ev_head++;
    if (touch_ev_head - touch_ev_tail > TOUCH_EV_MAX) touch_ev_tail = touch_ev_head - TOUCH_EV_MAX;
    struct dyad_input_ev ev = { .src = 1u, .type = pressed, .code = pad, .value = value };
    (void)input_push(&ev);
}

static ssize_t touch_read(void *priv, struct vfs_file *f, void *buf, size_t n)
{
    (void)priv; (void)f;
    if (!buf || n < sizeof(struct touch_event_rec)) return -EINVAL;
    if (touch_ev_tail == touch_ev_head) return 0;
    *(struct touch_event_rec *)buf = touch_evs[touch_ev_tail % TOUCH_EV_MAX];
    touch_ev_tail++;
    return (ssize_t)sizeof(struct touch_event_rec);
}

static XIP_TEXT int touch_ioctl(void *priv, struct vfs_file *f, uint32_t cmd, void *arg)
{
    (void)priv; (void)f;
    if (!arg) return -EINVAL;
    if (cmd == DYAD_TOUCH_READ) {
        struct dyad_touch_req *r = arg;
        if (r->pad < 1 || r->pad > 14) return -EINVAL;
        r->value = touch_read_raw(r->pad);
        r->thresh = touch_thresh[r->pad] ? touch_thresh[r->pad] : (REG_READ(SENS_SAR_TOUCH_THRES_REG(r->pad - 1u)) & 0x3fffffu);
        struct dyad_touch_state *tst = &touch_st[r->pad];
        if (!tst->baseline) tst->baseline = touch_baseline[r->pad] ? touch_baseline[r->pad] : r->value;
        tst->thresh = r->thresh;
        tst->hyst = 16u;
        int edge = touch_step(tst, r->value, (uint64_t)ktime_get_us());
        touch_baseline[r->pad] = (uint16_t)(tst->baseline & 0xffffu);
        r->touched = (edge > 0 || tst->touched) ? 1u : 0u;
        if (r->touched) touch_push_event(r->pad, 1u, (uint16_t)(r->value & 0xffffu));
        return 0;
    }
    if (cmd == DYAD_TOUCH_SET_CFG) {
        const struct dyad_touch_cfg *c = arg;
        if (c->pad < 1 || c->pad > 14) return -EINVAL;
        touch_thresh[c->pad] = c->thresh;
        REG_WRITE(SENS_SAR_TOUCH_THRES_REG(c->pad - 1u), c->thresh & 0x3fffffu);
        REG_WRITE(RTC_CNTL_TOUCH_FILTER_CTRL,
                  ((uint32_t)(c->filter_mode & 7u) << 28) |
                  ((uint32_t)(c->debounce & 7u) << 25) |
                  (c->waterproof_en ? BIT(31) : 0u));
        if (c->proximity_en) REG_SET_BIT(RTC_CNTL_TOUCH_APPROACH_REG, BIT((uint32_t)(c->pad - 1u)));
        return 0;
    }
    if (cmd == DYAD_TOUCH_BASE) {
        struct dyad_touch_req *r = arg;
        if (r->pad < 1 || r->pad > 14) return -EINVAL;
        uint32_t v = touch_read_raw(r->pad);
        touch_baseline[r->pad] = (uint16_t)(v & 0xffffu);
        r->value = touch_baseline[r->pad];
        return 0;
    }
    return -ENOTTY;
}

static const struct dev_ops adc_ops = { .read = adc_read, .ioctl = adc_ioctl };
static const struct dev_ops touch_ops = { .read = touch_read, .ioctl = touch_ioctl };

static int adc_dev_init(void)
{
    adc_load_efuse_cal();
    (void)irq_attach_ex(0, ETS_APB_ADC_SOURCE, CPU_INT_PERIPH_LO, "saradc", adc_isr, NULL, NULL);
    dev_register("adc1", &adc_ops, (void *)1, DEV_F_LOCAL_ONLY);
    dev_register("adc2", &adc_ops, (void *)2, DEV_F_LOCAL_ONLY);
    dev_register("touch", &touch_ops, NULL, DEV_F_LOCAL_ONLY);
    return 0;
}
driver_initcall(adc_dev_init);
