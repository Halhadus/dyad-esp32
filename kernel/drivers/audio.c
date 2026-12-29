/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <dyad/kernel.h>
#include <dyad/gpio.h>
#include <dyad/dev.h>
#include <dyad/gdma.h>
#include <dyad/irq.h>
#include <dyad/mm.h>
#include <dyad/power.h>
#include <dyad/simd.h>
#include <dyad/sync.h>
#include <dyad/cap_analog_pwm.h>
#include <uapi/dyad/ioctl.h>
#include "../arch/xtensa/regs.h"

extern int64_t ktime_get_us(void);

#define I2S_RING_SZ  512u
#define I2S_DMA_SZ   256u

struct i2s_unit {
    int idx;
    bool running;
    bool use_dma;
    bool full_duplex;
    bool tx_active;
    bool rx_active;
    uint8_t dir_mask; /* bit0=TX, bit1=RX */
    uint32_t sample_rate;
    uint32_t actual_hz;
    uint32_t tx_bytes;
    uint32_t rx_bytes;
    uint32_t underruns;
    uint32_t overruns;
    int tx_ch, rx_ch;
    uint8_t *tx_dma_buf;
    uint8_t *rx_dma_buf;
    uint8_t tx_ring[I2S_RING_SZ] __aligned(4);
    uint8_t rx_ring[I2S_RING_SZ] __aligned(4);
    uint32_t tx_head, tx_tail, rx_head, rx_tail;
    uint64_t start_ts_us;
    uint32_t last_tx_frames;
    struct dyad_i2s_stream_st stream_st;
    spinlock_t lock;
    struct mutex control;
    uint32_t generation;
};

static struct i2s_unit i2s_units[2] = {
    { .idx = 0, .dir_mask = 1u, .tx_ch = -1, .rx_ch = -1, .lock = SPINLOCK_INIT },
    { .idx = 1, .dir_mask = 1u, .tx_ch = -1, .rx_ch = -1, .lock = SPINLOCK_INIT },
};

static void i2s_ring_put(uint8_t *ring, uint32_t head, const uint8_t *src, size_t len)
{
    size_t off = head % I2S_RING_SZ;
    size_t first = MIN(len, I2S_RING_SZ - off);
    memcpy(ring + off, src, first);
    if (len > first) memcpy(ring, src + first, len - first);
}

static void i2s_ring_get(uint8_t *dst, const uint8_t *ring, uint32_t tail, size_t len)
{
    size_t off = tail % I2S_RING_SZ;
    size_t first = MIN(len, I2S_RING_SZ - off);
    memcpy(dst, ring + off, first);
    if (len > first) memcpy(dst + first, ring, len - first);
}

static void i2s_kick_tx_dma(struct i2s_unit *u);
static void i2s_kick_rx_dma(struct i2s_unit *u);

static void i2s_dma_tx_done(int ch, enum gdma_dir dir, int status, void *arg)
{
    (void)dir;
    uintptr_t token = (uintptr_t)arg;
    struct i2s_unit *u = &i2s_units[token & 1u];
    uint32_t fl = spin_lock_irqsave(&u->lock);
    if (!u->running || ch != u->tx_ch || !u->tx_active || (token >> 1) != u->generation) {
        spin_unlock_irqrestore(&u->lock, fl);
        return;
    }
    u->tx_active = false;
    if (status < 0) u->underruns++;
    bool cont = u->running && u->use_dma && (u->tx_head != u->tx_tail);
    spin_unlock_irqrestore(&u->lock, fl);
    if (cont) i2s_kick_tx_dma(u);
}

static void i2s_dma_rx_done(int ch, enum gdma_dir dir, int status, void *arg)
{
    (void)dir;
    uintptr_t token = (uintptr_t)arg;
    struct i2s_unit *u = &i2s_units[token & 1u];
    uint32_t fl = spin_lock_irqsave(&u->lock);
    if (!u->running || ch != u->rx_ch || !u->rx_active || (token >> 1) != u->generation) {
        spin_unlock_irqrestore(&u->lock, fl);
        return;
    }
    u->rx_active = false;
    if (status == 0) {
        size_t sp = I2S_RING_SZ - (size_t)(u->rx_head - u->rx_tail);
        if (sp < I2S_DMA_SZ) u->overruns++;
        size_t cp = MIN(sp, (size_t)I2S_DMA_SZ);
        i2s_ring_put(u->rx_ring, u->rx_head, u->rx_dma_buf, cp);
        u->rx_head += (uint32_t)cp;
    } else {
        u->overruns++;
    }
    bool cont = u->running && u->use_dma && (u->dir_mask & 2u);
    spin_unlock_irqrestore(&u->lock, fl);
    if (cont) i2s_kick_rx_dma(u);
}

static void i2s_kick_tx_dma(struct i2s_unit *u)
{
    uint32_t fl = spin_lock_irqsave(&u->lock);
    if (!u->running || !u->use_dma || !u->tx_dma_buf || u->tx_ch < 0 || u->tx_active) goto out;
    size_t n = MIN((size_t)(u->tx_head - u->tx_tail), (size_t)I2S_DMA_SZ);
    if (n == 0) goto out;
    i2s_ring_get(u->tx_dma_buf, u->tx_ring, u->tx_tail, n);
    uint32_t peri = u->idx ? GDMA_PERI_I2S1 : GDMA_PERI_I2S0;
    void *arg = (void *)(uintptr_t)((u->generation << 1) | (uint32_t)u->idx);
    (void)gdma_set_callback(u->tx_ch, GDMA_DIR_TX, i2s_dma_tx_done, arg);
    if (gdma_periph_start(u->tx_ch, peri, NULL, 0, u->tx_dma_buf, n) < 0) {
        u->underruns++;
    } else {
        u->tx_tail += (uint32_t)n;
        u->tx_active = true;
    }
out:
    spin_unlock_irqrestore(&u->lock, fl);
}

static void i2s_kick_rx_dma(struct i2s_unit *u)
{
    uint32_t fl = spin_lock_irqsave(&u->lock);
    if (!u->running || !u->use_dma || !u->rx_dma_buf || u->rx_ch < 0 || u->rx_active) goto out;
    uint32_t peri = u->idx ? GDMA_PERI_I2S1 : GDMA_PERI_I2S0;
    REG_WRITE(I2S_RX_EOF_NUM_REG(u->idx), (I2S_DMA_SZ / 4u) - 1u);
    void *arg = (void *)(uintptr_t)((u->generation << 1) | (uint32_t)u->idx);
    (void)gdma_set_callback(u->rx_ch, GDMA_DIR_RX, i2s_dma_rx_done, arg);
    if (gdma_periph_start(u->rx_ch, peri, u->rx_dma_buf, I2S_DMA_SZ, NULL, 0) < 0) {
        u->overruns++;
    } else {
        u->rx_active = true;
    }
out:
    spin_unlock_irqrestore(&u->lock, fl);
}

static uint32_t i2s_calc_clkm(uint32_t target_hz, uint32_t *actual_out)
{
    uint64_t src = 160000000ull;
    if (target_hz < (uint32_t)(src / 255ull)) target_hz = (uint32_t)(src / 255ull);
    if (target_hz > (uint32_t)(src / 2ull))   target_hz = (uint32_t)(src / 2ull);
    uint64_t div_x256 = (src * 256ull) / (uint64_t)target_hz;
    uint32_t n = (uint32_t)(div_x256 / 256ull);
    if (n < 2u) n = 2u;
    if (n > 255u) n = 255u;
    uint32_t frac = (uint32_t)(div_x256 & 0xffull);
    if (actual_out) *actual_out = (uint32_t)((src * 256ull) / ((uint64_t)n * 256ull + frac));
    /* BIT(26)=CLK_ACTIVE, [28:27]=CLK_SEL=2 (PLL_160M) */
    return BIT(26) | (2u << 27) | n;
}

static uint32_t i2s_calc_frac_reg(uint32_t target_hz)
{
    if (!target_hz) return 1u;
    uint64_t src = 160000000ull;
    uint64_t rem = src % (uint64_t)target_hz;
    uint32_t a = 63u;
    uint32_t b = (uint32_t)((rem * a) / (uint64_t)target_hz);
    if (b == 0u) return (1u << 9); /* Y=1, Z=0, X=0, YN1=0 (integer division) */
    uint32_t yn1 = 0u, z = 0u, y = 0u, x = 0u;
    if (b <= a / 2u) {
        yn1 = 0u; z = b; y = a % b; x = (a / b) - 1u;
    } else {
        uint32_t d = a - b;
        if (d == 0u) return (1u << 9);
        yn1 = 1u; z = d; y = a % d; x = (a / d) - 1u;
    }
    return (yn1 << 27) | ((x & 0x1ffu) << 18) | ((y & 0x1ffu) << 9) | (z & 0x1ffu);
}

static int i2s_stop(struct i2s_unit *u);

static int i2s_cfg_ext(struct i2s_unit *u, const struct dyad_i2s_ext_cfg *c)
{
    if (!c) return -EINVAL;
    int i = u->idx;
    if (c->sample_rate == 0u) {
        (void)i2s_stop(u);
        u->sample_rate = 0u;
        return 0;
    }
    if (u->running) return -EBUSY;
    if (c->bits != 8 && c->bits != 16 && c->bits != 24 && c->bits != 32) return -EINVAL;
    const uint8_t pins[] = { c->mclk_pin, c->bck_pin, c->ws_pin, c->tx_pin, c->rx_pin };
    int rc = gpio_check_strap_pins(pins, ARRAY_SIZE(pins));
    if (rc < 0) return rc;
    unsigned pm = i ? DYAD_PM_I2S1 : DYAD_PM_I2S0;
    pm_runtime_get(pm);
    uint32_t clk_bit = i ? SYSTEM_CLK_EN_I2S1 : SYSTEM_CLK_EN_I2S0;
    REG_SET_BIT(SYSTEM_PERIP_CLK_EN0_REG, clk_bit);
    REG_CLR_BIT(SYSTEM_PERIP_RST_EN0_REG, clk_bit);
    memw();

    uint32_t mult = c->mclk_mult ? c->mclk_mult : 256u;
    uint64_t mclk64 = (uint64_t)c->sample_rate * (uint64_t)mult;
    if (!mclk64 || mclk64 > 80000000ull) { pm_runtime_put(pm); return -EINVAL; }
    uint32_t mclk_hz = (uint32_t)mclk64;
    uint32_t actual_mclk = 0;
    uint32_t clkm = i2s_calc_clkm(mclk_hz, &actual_mclk);
    uint32_t fdiv = i2s_calc_frac_reg(mclk_hz);
    u->sample_rate = c->sample_rate;
    u->actual_hz = actual_mclk / mult;

    REG_WRITE(I2S_TX_CLKM_CONF_REG(i), clkm);
    REG_WRITE(I2S_RX_CLKM_CONF_REG(i), clkm);
    REG_WRITE(I2S_TX_CLKM_DIV_CONF_REG(i), fdiv);
    REG_WRITE(I2S_RX_CLKM_DIV_CONF_REG(i), fdiv);

    uint32_t bck_div = MAX(1u, mult / (2u * (uint32_t)c->bits));
    if (bck_div > 63u) bck_div = 63u;
    /* I2S_{TX,RX}_CONF1_REG: BITS_MOD[17:13] | BCK_DIV_NUM[12:7] */
    uint32_t conf1 = ((uint32_t)(c->bits - 1u) << 13) | (bck_div << 7);
    REG_WRITE(I2S_TX_CONF1_REG(i), conf1);
    REG_WRITE(I2S_RX_CONF1_REG(i), conf1);
    if (c->mode == 1) {
        uint32_t mask = c->tdm_slot_mask ? c->tdm_slot_mask : 0x3u;
        REG_WRITE(I2S_TX_TDM_CTRL_REG(i), mask);
        REG_WRITE(I2S_RX_TDM_CTRL_REG(i), mask);
        REG_SET_BIT(I2S_TX_CONF_REG(i), BIT(19)); /* I2S_TX_TDM_EN */
        REG_SET_BIT(I2S_RX_CONF_REG(i), BIT(19)); /* I2S_RX_TDM_EN */
    } else if (c->mode == 2) {
        REG_SET_BIT(I2S_TX_PCM2PDM_CONF_REG(i), BIT(25)); /* I2S_PCM2PDM_CONV_EN */
        REG_SET_BIT(I2S_TX_CONF_REG(i), BIT(20));         /* I2S_TX_PDM_EN */
    } else if (c->mode == 3) {
        REG_SET_BIT(I2S_RX_CONF_REG(i), BIT(20));         /* I2S_RX_PDM_EN */
    } else {
        REG_CLR_BIT(I2S_TX_CONF_REG(i), BIT(19) | BIT(20));
        REG_CLR_BIT(I2S_RX_CONF_REG(i), BIT(19) | BIT(20));
    }
    /* Pulse TX/RX_UPDATE (BIT(8)) to latch config into I2S clock domain */
    REG_SET_BIT(I2S_TX_CONF_REG(i), BIT(8));
    REG_SET_BIT(I2S_RX_CONF_REG(i), BIT(8));

    if (c->mclk_pin != 0xff) gpio_route_out(c->mclk_pin, i ? SIG_I2S1_MCLK_OUT : SIG_I2S0_MCLK_OUT);
    if (c->bck_pin != 0xff)  gpio_route_out(c->bck_pin, i ? SIG_I2S1O_BCK_OUT : SIG_I2S0O_BCK_OUT);
    if (c->ws_pin != 0xff)   gpio_route_out(c->ws_pin, i ? SIG_I2S1O_WS_OUT : SIG_I2S0O_WS_OUT);
    if (c->tx_pin != 0xff)   gpio_route_out(c->tx_pin, i ? SIG_I2S1O_SD_OUT : SIG_I2S0O_SD_OUT);
    if (c->rx_pin != 0xff)   gpio_route_in(c->rx_pin, i ? SIG_I2S1I_SD_IN : SIG_I2S0I_SD_IN);

    u->full_duplex = (c->full_duplex != 0);
    u->dir_mask = 0u;
    if (c->tx_pin != 0xff || u->full_duplex) u->dir_mask |= 1u;
    if (c->rx_pin != 0xff || u->full_duplex) u->dir_mask |= 2u;
    if (u->dir_mask == 0u) u->dir_mask = 1u;
    u->use_dma = (c->use_dma != 0);
    pm_runtime_put(pm);
    return 0;
}

static int i2s_start(struct i2s_unit *u)
{
    int i = u->idx;
    if (u->running) return 0;
    unsigned pm = i ? DYAD_PM_I2S1 : DYAD_PM_I2S0;
    int rc = pm_runtime_get(pm);
    if (rc < 0) return rc;
    if (u->use_dma) {
        if ((u->dir_mask & 1u) && u->tx_ch < 0) {
            u->tx_ch = gdma_alloc_tx_prio(10u);
            if (u->tx_ch < 0) { rc = u->tx_ch; goto fail; }
            u->tx_dma_buf = kmemalign(32u, I2S_DMA_SZ, MEM_INTERNAL | MEM_DMA | MEM_ZERO);
            if (!u->tx_dma_buf) { rc = -ENOMEM; goto fail; }
        }
        if ((u->dir_mask & 2u) && u->rx_ch < 0) {
            u->rx_ch = gdma_alloc_rx_prio(10u);
            if (u->rx_ch < 0) { rc = u->rx_ch; goto fail; }
            u->rx_dma_buf = kmemalign(32u, I2S_DMA_SZ, MEM_INTERNAL | MEM_DMA | MEM_ZERO);
            if (!u->rx_dma_buf) { rc = -ENOMEM; goto fail; }
        }
    }
    uint64_t start = (uint64_t)ktime_get_us();
    uint32_t fl = spin_lock_irqsave(&u->lock);
    u->generation = (u->generation + 1u) & 0x7fffffffu;
    u->start_ts_us = start;
    u->last_tx_frames = u->tx_bytes / 4u;
    u->stream_st.sample_pos = 0u;
    u->stream_st.last_period_ts_us = u->start_ts_us;
    u->stream_st.rate_hz = u->actual_hz ? u->actual_hz : 48000u;
    if (u->dir_mask & 1u) REG_SET_BIT(I2S_TX_CONF_REG(i), BIT(2));
    if (u->dir_mask & 2u) REG_SET_BIT(I2S_RX_CONF_REG(i), BIT(2));
    u->running = true;
    spin_unlock_irqrestore(&u->lock, fl);
    i2s_kick_tx_dma(u);
    i2s_kick_rx_dma(u);
    return 0;

fail:
    (void)i2s_stop(u);
    pm_runtime_put(pm);
    return rc;
}

static int i2s_stop(struct i2s_unit *u)
{
    int i = u->idx;
    uint32_t fl = spin_lock_irqsave(&u->lock);
    bool was_running = u->running;
    u->running = false;
    u->tx_active = false;
    u->rx_active = false;
    int tx_ch = u->tx_ch, rx_ch = u->rx_ch;
    u->tx_ch = -1;
    u->rx_ch = -1;
    uint8_t *tbuf = u->tx_dma_buf, *rbuf = u->rx_dma_buf;
    u->tx_dma_buf = NULL;
    u->rx_dma_buf = NULL;
    spin_unlock_irqrestore(&u->lock, fl);

    REG_CLR_BIT(I2S_TX_CONF_REG(i), BIT(2));
    REG_CLR_BIT(I2S_RX_CONF_REG(i), BIT(2));
    if (tx_ch >= 0) {
        gdma_set_callback(tx_ch, GDMA_DIR_TX, NULL, NULL);
        gdma_periph_stop(tx_ch, GDMA_DIR_TX);
        gdma_free_tx(tx_ch);
    }
    if (rx_ch >= 0) {
        gdma_set_callback(rx_ch, GDMA_DIR_RX, NULL, NULL);
        gdma_periph_stop(rx_ch, GDMA_DIR_RX);
        gdma_free_rx(rx_ch);
    }
    if (tbuf) kfree(tbuf);
    if (rbuf) kfree(rbuf);
    if (was_running) pm_runtime_put(i ? DYAD_PM_I2S1 : DYAD_PM_I2S0);
    return 0;
}

static ssize_t i2s_write(void *priv, struct vfs_file *f, const void *buf, size_t n)
{
    (void)f;
    struct i2s_unit *u = priv;
    if (!u || !buf || !n) return -EINVAL;
    uint32_t fl = spin_lock_irqsave(&u->lock);
    size_t sp = I2S_RING_SZ - (size_t)(u->tx_head - u->tx_tail);
    if (sp == 0) { u->underruns++; spin_unlock_irqrestore(&u->lock, fl); return -EAGAIN; }
    size_t wr = MIN(n, sp);
    i2s_ring_put(u->tx_ring, u->tx_head, buf, wr);
    u->tx_head += (uint32_t)wr;
    u->tx_bytes += (uint32_t)wr;
    bool kick = u->running && u->use_dma && !u->tx_active && u->tx_ch >= 0;
    spin_unlock_irqrestore(&u->lock, fl);
    if (kick) i2s_kick_tx_dma(u);
    return (ssize_t)wr;
}

static ssize_t i2s_read(void *priv, struct vfs_file *f, void *buf, size_t n)
{
    (void)f;
    struct i2s_unit *u = priv;
    if (!u || !buf || !n) return -EINVAL;
    uint32_t fl = spin_lock_irqsave(&u->lock);
    size_t av = (size_t)(u->rx_head - u->rx_tail);
    if (av == 0) {
        bool kick = u->running && u->use_dma && !u->rx_active && u->rx_ch >= 0;
        spin_unlock_irqrestore(&u->lock, fl);
        if (kick) i2s_kick_rx_dma(u);
        return 0;
    }
    size_t rd = MIN(n, av);
    i2s_ring_get(buf, u->rx_ring, u->rx_tail, rd);
    u->rx_tail += (uint32_t)rd;
    u->rx_bytes += (uint32_t)rd;
    spin_unlock_irqrestore(&u->lock, fl);
    return (ssize_t)rd;
}

static int i2s_poll(void *priv, struct vfs_file *f, int events)
{
    (void)f;
    struct i2s_unit *u = priv;
    int rev = 0;
    if ((events & DYAD_POLLIN) && u->rx_head != u->rx_tail) rev |= DYAD_POLLIN;
    if ((events & DYAD_POLLOUT) && (u->tx_head - u->tx_tail) < I2S_RING_SZ) rev |= DYAD_POLLOUT;
    return rev;
}

/* Kernel audio DSP helpers (PIE/SIMD-backed mixer and linear resampler) */
void audio_mix_i16(const int16_t *a, const int16_t *b, int16_t *out,
                   size_t n, int16_t gain_a_q15, int16_t gain_b_q15)
{
    simd_audio_mix_i16(a, b, out, n, gain_a_q15, gain_b_q15);
}

size_t audio_resample_linear_i16(const int16_t *in, size_t in_len, uint32_t src_hz,
                                 int16_t *out, size_t out_cap, uint32_t dst_hz)
{
    if (!in || !out || in_len == 0 || out_cap == 0 || src_hz == 0 || dst_hz == 0) return 0;
    uint32_t step_q16 = (uint32_t)(((uint64_t)src_hz << 16) / dst_hz);
    uint32_t pos_q16 = 0;
    size_t produced = 0;
    while (produced < out_cap) {
        size_t idx = pos_q16 >> 16;
        if (idx >= in_len) break;
        int32_t s0 = in[idx];
        int32_t s1 = (idx + 1 < in_len) ? in[idx + 1] : s0;
        int32_t frac = (int32_t)(pos_q16 & 0xffffu);
        out[produced++] = (int16_t)(s0 + (((s1 - s0) * frac) >> 16));
        pos_q16 += step_q16;
    }
    return produced;
}

static int i2s_ioctl_control(struct i2s_unit *u, uint32_t cmd, void *arg)
{
    if (cmd == DYAD_I2S_CFG && arg) {
        extern int i2s_solve_clock(uint32_t src_hz, uint32_t sample_rate, uint8_t slot_bits,
                                   uint8_t channels, uint16_t mclk_mult, void *out);
        const struct dyad_i2s_cfg *c = arg;
        struct { uint32_t bck_hz, mclk_hz, bck_div; int32_t err_ppm; } sol;
        if (c->sample_rate && i2s_solve_clock(CONFIG_APB_FREQ_HZ, c->sample_rate, c->bits ? c->bits : 16u, 2u, 256u, &sol) < 0)
            return -EINVAL;
        struct dyad_i2s_ext_cfg ext;
        memset(&ext, 0, sizeof(ext));
        ext.sample_rate = c->sample_rate;
        ext.bits = c->bits;
        ext.mode = c->mode;
        ext.bck_pin = c->bck_pin;
        ext.ws_pin = c->ws_pin;
        ext.tx_pin = c->dir == 0 ? c->data_pin : 0xff;
        ext.rx_pin = c->dir == 1 ? c->data_pin : 0xff;
        ext.mclk_pin = 0xff;
        ext.mclk_mult = 0u;
        return i2s_cfg_ext(u, &ext);
    }
    if (cmd == DYAD_I2S_EXT_CFG && arg) return i2s_cfg_ext(u, arg);
    if (cmd == DYAD_I2S_START) return i2s_start(u);
    if (cmd == DYAD_I2S_STOP) return i2s_stop(u);
    if (cmd == DYAD_I2S_STATS && arg) {
        extern int32_t i2s_drift_ppm(uint64_t expected_samples, uint64_t actual_samples);
        struct dyad_i2s_stats *st = arg;
        uint64_t now_us = (uint64_t)ktime_get_us();
        uint32_t fl = spin_lock_irqsave(&u->lock);
        st->tx_bytes = u->tx_bytes;
        st->rx_bytes = u->rx_bytes;
        st->underruns = u->underruns;
        st->overruns = u->overruns;
        st->actual_hz = u->actual_hz;
        struct dyad_i2s_stream_st *sst = &u->stream_st;
        sst->rate_hz = u->actual_hz ? u->actual_hz : 48000u;
        sst->period_frames = I2S_DMA_SZ / 4u;
        sst->xrun_count = u->underruns + u->overruns;
        if (!u->start_ts_us && u->running) u->start_ts_us = now_us;
        spin_unlock_irqrestore(&u->lock, fl);
        uint32_t cur_frames = st->tx_bytes / 4u;
        uint32_t delta_frames = cur_frames >= u->last_tx_frames ? (cur_frames - u->last_tx_frames) : 0u;
        u->last_tx_frames = cur_frames;
        if (delta_frames) (void)i2s_period_advance(sst, delta_frames, now_us);
        if (sst->xrun_count > 0u) (void)i2s_on_xrun(sst);
        (void)i2s_latency_us(sst->period_frames, 4u, sst->rate_hz);
        if (u->start_ts_us && now_us > u->start_ts_us) {
            uint64_t expected = ((now_us - u->start_ts_us) * (uint64_t)sst->rate_hz) / 1000000ULL;
            (void)i2s_drift_ppm(expected, sst->sample_pos);
        }
        return 0;
    }
    return -ENOTTY;
}

static int i2s_ioctl(void *priv, struct vfs_file *f, uint32_t cmd, void *arg)
{
    (void)f;
    struct i2s_unit *u = priv;
    if (!u) return -ENODEV;
    mutex_lock(&u->control);
    int rc = i2s_ioctl_control(u, cmd, arg);
    mutex_unlock(&u->control);
    return rc;
}

static const struct dev_ops i2s_ops = {
    .read = i2s_read, .write = i2s_write, .ioctl = i2s_ioctl, .poll = i2s_poll
};

static int audio_dev_init(void)
{
    for (size_t i = 0; i < ARRAY_SIZE(i2s_units); i++) mutex_init(&i2s_units[i].control);
    dev_register("i2s0", &i2s_ops, &i2s_units[0], DEV_F_LOCAL_ONLY);
    dev_register("i2s1", &i2s_ops, &i2s_units[1], DEV_F_LOCAL_ONLY);
    return 0;
}
driver_initcall(audio_dev_init);
