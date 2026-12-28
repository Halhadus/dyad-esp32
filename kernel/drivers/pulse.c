/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <dyad/kernel.h>
#include <dyad/gpio.h>
#include <dyad/dev.h>
#include <dyad/irq.h>
#include <dyad/power.h>
#include <dyad/cap_analog_pwm.h>
#include <uapi/dyad/ioctl.h>
#include "../arch/xtensa/regs.h"

extern int64_t ktime_get_us(void);

static int64_t pcnt_ext_acc[4];
static uint8_t pcnt_events[4];
static int16_t pcnt_hi_lim[4] = { 32767, 32767, 32767, 32767 };
static int16_t pcnt_lo_lim[4] = { -32768, -32768, -32768, -32768 };
static struct dyad_pcnt_ext_state pcnt_st[4];
static uint64_t pcnt_last_us[4];

static spinlock_t pcnt_lock = SPINLOCK_INIT;

static void __attribute__((section(".iram1.text"))) pcnt_isr(void *arg)
{
    (void)arg;
    uint32_t fl = spin_lock_irqsave(&pcnt_lock);
    uint32_t raw = REG_READ(PCNT_INT_RAW_REG);
    REG_WRITE(PCNT_INT_CLR_REG, raw);
    for (int u = 0; u < 4; u++) {
        if (raw & BIT((uint32_t)u)) {
            uint32_t st = REG_READ(DR_PCNT_BASE + 0x0050u + 4u * (uint32_t)u); /* PCNT_U0_STATUS_REG */
            if (st & BIT(5)) pcnt_ext_acc[u] += pcnt_hi_lim[u];      /* H_LIM_LAT */
            else if (st & BIT(4)) pcnt_ext_acc[u] += pcnt_lo_lim[u]; /* L_LIM_LAT */
            pcnt_events[u] |= 1u;
        }
    }
    spin_unlock_irqrestore(&pcnt_lock, fl);
}

static XIP_TEXT int pcnt_ioctl(void *priv, struct vfs_file *f, uint32_t cmd, void *arg)
{
    (void)priv; (void)f;
    if (!arg) return -EINVAL;
    uint32_t fl = spin_lock_irqsave(&pcnt_lock);
    pm_runtime_get(DYAD_PM_PCNT);
    REG_SET_BIT(SYSTEM_PERIP_CLK_EN0_REG, SYSTEM_CLK_EN_PCNT);
    REG_CLR_BIT(SYSTEM_PERIP_RST_EN0_REG, SYSTEM_CLK_EN_PCNT);
    int rc = 0;
    if (cmd == DYAD_PCNT_CFG) {
        extern uint32_t pcnt_ns_to_filter_cycles(uint32_t apb_hz, uint32_t ns);
        const struct dyad_pcnt_cfg *c = arg;
        if (c->unit > 3) rc = -EINVAL;
        else if (gpio_pin_is_strap_reserved(c->pulse_pin) || gpio_pin_is_strap_reserved(c->ctrl_pin)) rc = -EBUSY;
        else {
            uint32_t filt = pcnt_ns_to_filter_cycles(CONFIG_APB_FREQ_HZ, (uint32_t)c->filter * 100u);
            if (filt > 0x3ffu) filt = 0x3ffu;
            pcnt_lo_lim[c->unit] = c->low_lim ? c->low_lim : -32768;
            pcnt_hi_lim[c->unit] = c->high_lim ? c->high_lim : 32767;
            /* POS_MODE=[19:18], enable FILT_EN(BIT10), THR_ZERO/H_LIM/L_LIM(BIT11..13) */
            REG_WRITE(PCNT_U_CONF0_REG(c->unit), (filt & 0x3ffu) | BIT(10) | BIT(11) | BIT(12) | BIT(13) | (1u << 18));
            REG_WRITE(PCNT_U_CONF2_REG(c->unit), ((uint32_t)(uint16_t)c->low_lim << 16) | (uint16_t)c->high_lim);
            if (c->pulse_pin != 0xff) gpio_route_in(c->pulse_pin, SIG_PCNT_SIG_CH0_IN(c->unit));
            if (c->ctrl_pin != 0xff) gpio_route_in(c->ctrl_pin, SIG_PCNT_CTRL_CH0_IN(c->unit));
            REG_SET_BIT(PCNT_INT_ENA_REG, BIT((uint32_t)c->unit));
        }
    } else if (cmd == DYAD_PCNT_EXT_CFG) {
        const struct dyad_pcnt_ext *e = arg;
        if (e->unit > 3 || e->ch > 1) rc = -EINVAL;
        else if (gpio_pin_is_strap_reserved(e->pulse_pin) || gpio_pin_is_strap_reserved(e->ctrl_pin)) rc = -EBUSY;
        else {
            uint32_t c0 = REG_READ(PCNT_U_CONF0_REG(e->unit));
            uint32_t shift = e->ch ? 24u : 16u;
            c0 &= ~(0xffu << shift);
            /* Per pcnt_reg.h: shift+0=NEG_MODE, shift+2=POS_MODE, shift+4=HCTRL_MODE, shift+6=LCTRL_MODE */
            c0 |= ((uint32_t)(e->neg_mode & 3u) << shift) |
                  ((uint32_t)(e->pos_mode & 3u) << (shift + 2u)) |
                  ((uint32_t)(e->hctrl_mode & 3u) << (shift + 4u)) |
                  ((uint32_t)(e->lctrl_mode & 3u) << (shift + 6u));
            if (e->quad_mode > 0) {
                c0 &= ~(0xffu << shift);
                c0 |= (2u << shift) | (1u << (shift + 2u)) | (2u << (shift + 4u));
            }
            REG_WRITE(PCNT_U_CONF0_REG(e->unit), c0 | BIT(11) | BIT(12) | BIT(13) | BIT(14));
            REG_WRITE(PCNT_U_CONF1_REG(e->unit), ((uint32_t)(uint16_t)e->thres1 << 16) | (uint16_t)e->thres0);
            if (e->pulse_pin != 0xff)
                gpio_route_in(e->pulse_pin, e->ch ? SIG_PCNT_SIG_CH1_IN(e->unit) : SIG_PCNT_SIG_CH0_IN(e->unit));
            if (e->ctrl_pin != 0xff)
                gpio_route_in(e->ctrl_pin, e->ch ? SIG_PCNT_CTRL_CH1_IN(e->unit) : SIG_PCNT_CTRL_CH0_IN(e->unit));
            REG_SET_BIT(PCNT_INT_ENA_REG, BIT((uint32_t)e->unit));
        }
    } else if (cmd == DYAD_PCNT_READ) {
        struct dyad_pcnt_val *v = arg;
        if (v->unit > 3) rc = -EINVAL;
        else v->count = (int16_t)(REG_READ(PCNT_U_CNT_REG(v->unit)) & 0xffffu);
    } else if (cmd == DYAD_PCNT_READ64) {
        extern uint32_t pcnt_calc_hz(int32_t pulses, uint32_t window_us);
        struct dyad_pcnt_val64 *v = arg;
        if (v->unit > 3) rc = -EINVAL;
        else {
            uint64_t now_us = (uint64_t)ktime_get_us();
            v->hw_count = (int16_t)(REG_READ(PCNT_U_CNT_REG(v->unit)) & 0xffffu);
            struct dyad_pcnt_ext_state *pe = &pcnt_st[v->unit];
            pe->watchpoint = pcnt_hi_lim[v->unit];
            int64_t prev_acc = pe->accum;
            if (pcnt_ext_update(pe, v->hw_count) > 0) pcnt_events[v->unit]++;
            pcnt_ext_acc[v->unit] = pe->accum;
            if (pcnt_last_us[v->unit] && now_us > pcnt_last_us[v->unit]) {
                uint32_t win_us = (uint32_t)(now_us - pcnt_last_us[v->unit]);
                int32_t delta = (int32_t)(pe->accum - prev_acc);
                (void)pcnt_calc_hz(delta, win_us);
            }
            pcnt_last_us[v->unit] = now_us;
            v->total_count = pe->accum;
            v->events = pcnt_events[v->unit];
            pcnt_events[v->unit] = 0;
        }
    } else if (cmd == DYAD_PCNT_CLEAR) {
        uint32_t u = *(const uint32_t *)arg;
        if (u > 3) rc = -EINVAL;
        else {
            REG_SET_BIT(PCNT_CTRL_REG, BIT(u * 2u));
            REG_CLR_BIT(PCNT_CTRL_REG, BIT(u * 2u));
            pcnt_ext_acc[u] = 0;
            pcnt_events[u] = 0;
            memset(&pcnt_st[u], 0, sizeof(pcnt_st[u]));
            pcnt_last_us[u] = 0;
        }
    } else {
        rc = -ENOTTY;
    }
    pm_runtime_put(DYAD_PM_PCNT);
    spin_unlock_irqrestore(&pcnt_lock, fl);
    return rc;
}

static const struct dev_ops pcnt_ops = { .ioctl = pcnt_ioctl };
static int pcnt_dev_init(void)
{
    (void)irq_attach_ex(0, ETS_PCNT_INTR_SOURCE, CPU_INT_PERIPH_LO, "pcnt", pcnt_isr, NULL, NULL);
    return dev_register("pcnt", &pcnt_ops, NULL, DEV_F_LOCAL_ONLY);
}
driver_initcall(pcnt_dev_init);
