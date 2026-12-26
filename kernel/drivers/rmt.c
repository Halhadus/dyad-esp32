/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <dyad/kernel.h>
#include <dyad/dev.h>
#include <dyad/gdma.h>
#include <dyad/irq.h>
#include <dyad/power.h>
#include <dyad/sync.h>
#include <dyad/bus_proto.h>
#include <dyad/cap_analog_pwm.h>
#include <uapi/dyad/ioctl.h>
#include "../arch/xtensa/regs.h"

extern bool dyad_pin_is_free(int pin);
extern void gpio_route_out(int pin, int sig);
extern void gpio_route_in(int pin, int sig);

static spinlock_t rmt_lock = SPINLOCK_INIT;
static uint8_t rmt_mem_blocks[8] = { 1, 1, 1, 1, 1, 1, 1, 1 };
static uint8_t rmt_blk_start[8] = { 0, 1, 2, 3, 4, 5, 6, 7 };
static uint8_t rmt_blk_mask = 0xffu;
static bool rmt_use_dma[8];
static uint32_t rmt_irq_cnt = 0;

__attribute__((section(".iram1.text")))
static void rmt_isr(void *arg)
{
    (void)arg;
    uint32_t raw = REG_READ(RMT_INT_RAW_REG);
    REG_WRITE(RMT_INT_CLR_REG, raw);
    rmt_irq_cnt++;
}

static XIP_TEXT int rmt_ioctl(void *priv, struct vfs_file *f, uint32_t cmd, void *arg)
{
    (void)priv; (void)f;
    if (!arg) return -EINVAL;
    uint32_t fl = spin_lock_irqsave(&rmt_lock);
    pm_runtime_get(DYAD_PM_RMT);
    REG_SET_BIT(SYSTEM_PERIP_CLK_EN0_REG, SYSTEM_CLK_EN_RMT);
    REG_CLR_BIT(SYSTEM_PERIP_RST_EN0_REG, SYSTEM_CLK_EN_RMT);
    REG_SET_BIT(RMT_SYS_CONF_REG, BIT(0) | BIT(31));
    int rc = 0;
    if (cmd == DYAD_RMT_CFG) {
        const struct dyad_rmt_cfg *c = arg;
        if (c->ch > 7 || !c->clk_div) rc = -EINVAL;
        else if (c->ch == 0) rc = -EBUSY; /* reserved for LED driver */
        else {
            uint32_t solved_div = c->clk_div, actual_hz = 0;
            if (rmt_solve_clk_div(CONFIG_APB_FREQ_HZ, CONFIG_APB_FREQ_HZ / c->clk_div, &solved_div, &actual_hz) != 0 ||
                solved_div < 1u || solved_div > 255u)
                solved_div = c->clk_div;
            if (c->pin != 0xff && !dyad_pin_is_free(c->pin)) {
                rc = -EBUSY;
            } else if (c->ch < 4) {
                uint32_t conf = (solved_div << 8) | ((uint32_t)(rmt_mem_blocks[c->ch] & 7u) << 16) |
                                ((c->flags & 1u) ? BIT(21) : 0u) | ((c->flags & 2u) ? BIT(5) : 0u); /* CARRIER_EN=BIT(21) */
                REG_WRITE(RMT_CH_TX_CONF0_REG(c->ch), conf | BIT(24));
                if (c->flags & 1u) REG_WRITE(RMT_CH_CARRIER_REG(c->ch), ((uint32_t)c->carrier_high << 16) | c->carrier_low);
                if (c->loop_count) REG_WRITE(RMT_CH_TX_LIM_REG(c->ch), (c->loop_count & 0x3ffu) << 9);
                if (c->pin != 0xff) gpio_route_out(c->pin, SIG_RMT_OUT0 + c->ch);
            } else {
                REG_WRITE(RMT_CH_RX_CONF0_REG(c->ch), (solved_div << 0) | ((uint32_t)(rmt_mem_blocks[c->ch] & 0xfu) << 24) | (16000u << 8));
                if (c->pin != 0xff) gpio_route_in(c->pin, SIG_RMT_IN0 + (c->ch - 4));
            }
        }
    } else if (cmd == DYAD_RMT_EXT_CFG) {
        const struct dyad_rmt_ext_cfg *e = arg;
        if (e->ch > 7 || e->mem_blocks == 0 || e->mem_blocks > 8) rc = -EINVAL;
        else if (e->ch == 0) rc = -EBUSY; /* reserved for LED driver */
        else {
            uint8_t prev_start = rmt_blk_start[e->ch];
            uint8_t prev_cnt = rmt_mem_blocks[e->ch];
            uint8_t new_start = 0;
            rmt_free_blocks(&rmt_blk_mask, prev_start, prev_cnt);
            if (rmt_alloc_blocks(&rmt_blk_mask, e->mem_blocks, 8u, &new_start) < 0) {
                (void)rmt_alloc_blocks(&rmt_blk_mask, prev_cnt, 8u, &prev_start);
                rc = -ENOMEM;
            } else {
                rmt_blk_start[e->ch] = new_start;
                rmt_mem_blocks[e->ch] = e->mem_blocks;
                rmt_use_dma[e->ch] = (e->use_dma != 0) && (e->ch == 3 || e->ch == 7);
                if (e->ch < 4) {
                    if (e->wrap_en) REG_SET_BIT(RMT_CH_TX_CONF0_REG(e->ch), BIT(4)); /* MEM_TX_WRAP_EN */
                    if (e->sync_mask) REG_WRITE(RMT_TX_SIM_REG, (e->sync_mask & 0xfu) | BIT(4));
                    REG_SET_BIT(RMT_INT_ENA_REG, BIT((uint32_t)e->ch)); /* CH0..3_TX_END */
                } else {
                    uint32_t idle = e->rx_idle_thresh ? e->rx_idle_thresh : 16000u;
                    REG_SET_FIELD(RMT_CH_RX_CONF0_REG(e->ch), 0x7fffu << 8, 8, idle & 0x7fffu);
                    REG_SET_FIELD(RMT_CH_RX_CONF0_REG(e->ch), 0xfu << 24, 24, e->mem_blocks & 0xfu);
                    REG_WRITE(RMT_CH_RX_CONF1_REG(e->ch),
                              BIT(0) | BIT(3) | ((uint32_t)e->rx_filter_ticks << 5) |
                              (e->rx_filter_ticks ? BIT(4) : 0u) |
                              (e->wrap_en ? BIT(13) : 0u) | BIT(15)); /* MEM_OWNER=1 | CONF_UPDATE */
                    if (e->carrier_demod) REG_SET_BIT(RMT_CH_RX_CONF0_REG(e->ch), BIT(28));
                    REG_SET_BIT(RMT_INT_ENA_REG, BIT((uint32_t)(16u + (e->ch - 4u)))); /* CH4..7_RX_END */
                }
            }
        }
    } else if (cmd == DYAD_RMT_SYNC_TRIG) {
        uint32_t mask = *(const uint32_t *)arg;
        REG_WRITE(RMT_TX_SIM_REG, (mask & 0xfu) | BIT(4));
    } else if (cmd == DYAD_RMT_TX || cmd == DYAD_RMT_TX_BIG) {
        uint8_t ch = (cmd == DYAD_RMT_TX) ? ((const struct dyad_rmt_syms *)arg)->ch : ((const struct dyad_rmt_buf *)arg)->ch;
        uint16_t cnt = (cmd == DYAD_RMT_TX) ? ((const struct dyad_rmt_syms *)arg)->count : ((const struct dyad_rmt_buf *)arg)->count;
        const uint32_t *syms = (cmd == DYAD_RMT_TX) ? ((const struct dyad_rmt_syms *)arg)->syms : ((const struct dyad_rmt_buf *)arg)->syms;
        uint16_t max_syms = (uint16_t)(rmt_mem_blocks[ch & 7] * 48u);
        extern int rmt_validate_symbols(const uint32_t *syms, size_t count, uint32_t max_dur_ticks);
        if (ch == 0) rc = -EBUSY;
        else if (ch > 3 || !cnt || !syms || cnt > max_syms) rc = -EINVAL;
        else if (rmt_validate_symbols(syms, cnt, 32767u) < 0) rc = -EINVAL;
        else if (ch == 3 && rmt_use_dma[3]) {
            int dch = gdma_alloc_tx();
            if (dch >= 0) {
                uint8_t *b = gdma_alloc_bounce(cnt * 4u);
                if (b) {
                    memcpy(b, syms, cnt * 4u);
                    rc = gdma_periph_start(dch, GDMA_PERI_RMT, NULL, 0, b, cnt * 4u);
                    if (rc == 0) { REG_SET_BIT(RMT_CH_TX_CONF0_REG(ch), BIT(0)); rc = gdma_periph_wait(dch, false, true); }
                    gdma_free_bounce(b);
                } else rc = -ENOMEM;
                gdma_free_tx(dch);
            } else rc = -EBUSY;
        } else {
            volatile uint32_t *mem = (volatile uint32_t *)(uintptr_t)(RMT_MEM_BASE + rmt_blk_start[ch] * 48u * 4u);
            for (uint16_t i = 0; i < cnt; i++) mem[i] = syms[i];
            if (cnt < max_syms) mem[cnt] = 0u;
            REG_SET_BIT(RMT_CH_TX_CONF0_REG(ch), BIT(0) | BIT(24));
        }
    } else if (cmd == DYAD_RMT_RX || cmd == DYAD_RMT_RX_BIG) {
        uint8_t ch = (cmd == DYAD_RMT_RX) ? ((struct dyad_rmt_syms *)arg)->ch : ((struct dyad_rmt_buf *)arg)->ch;
        uint16_t cnt = (cmd == DYAD_RMT_RX) ? ((struct dyad_rmt_syms *)arg)->count : ((struct dyad_rmt_buf *)arg)->count;
        uint32_t *syms = (cmd == DYAD_RMT_RX) ? ((struct dyad_rmt_syms *)arg)->syms : ((struct dyad_rmt_buf *)arg)->syms;
        uint16_t max_syms = (uint16_t)(rmt_mem_blocks[ch & 7] * 48u);
        if (ch < 4 || ch > 7 || !cnt || !syms || cnt > max_syms) rc = -EINVAL;
        else if (ch == 7 && rmt_use_dma[7]) {
            int dch = gdma_alloc_rx();
            if (dch >= 0) {
                uint8_t *b = gdma_alloc_bounce(cnt * 4u);
                if (b) {
                    rc = gdma_periph_start(dch, GDMA_PERI_RMT, b, cnt * 4u, NULL, 0);
                    if (rc == 0) {
                        REG_SET_BIT(RMT_CH_RX_CONF1_REG(ch), BIT(0) | BIT(1) | BIT(2) | BIT(3) | BIT(15));
                        rc = gdma_periph_wait(dch, true, false);
                        if (rc == 0) memcpy(syms, b, cnt * 4u);
                    }
                    gdma_free_bounce(b);
                } else rc = -ENOMEM;
                gdma_free_rx(dch);
            } else rc = -EBUSY;
        } else {
            volatile uint32_t *mem = (volatile uint32_t *)(uintptr_t)(RMT_MEM_BASE + rmt_blk_start[ch] * 48u * 4u);
            REG_SET_BIT(RMT_CH_RX_CONF1_REG(ch), BIT(0) | BIT(1) | BIT(2) | BIT(3) | BIT(15));
            for (uint16_t i = 0; i < cnt; i++) syms[i] = mem[i];
        }
    } else {
        rc = -ENOTTY;
    }
    pm_runtime_put(DYAD_PM_RMT);
    spin_unlock_irqrestore(&rmt_lock, fl);
    return rc;
}

static const struct dev_ops rmt_ops = { .ioctl = rmt_ioctl };
static int rmt_dev_init(void)
{
    (void)irq_attach_ex(0, ETS_RMT_INTR_SOURCE, CPU_INT_PERIPH_HI, "rmt", rmt_isr, NULL, NULL);
    return dev_register("rmt", &rmt_ops, NULL, DEV_F_LOCAL_ONLY);
}
driver_initcall(rmt_dev_init);
