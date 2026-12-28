/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <dyad/kernel.h>
#include <dyad/gpio.h>
#include <dyad/dev.h>
#include <dyad/irq.h>
#include <dyad/power.h>
#include <dyad/sync.h>
#include <dyad/cap_analog_pwm.h>
#include <uapi/dyad/ioctl.h>
#include "../arch/xtensa/regs.h"

static uint8_t sd_owner_mask = 0;
static uint32_t ledc_fade_done_cnt = 0;
static struct dyad_pwm_fault mcpwm_fault_st[2][3];

static void __attribute__((section(".iram1.text"))) ledc_isr(void *arg)
{
    (void)arg;
    uint32_t raw = REG_READ(LEDC_INT_RAW_REG);
    REG_WRITE(LEDC_INT_CLR_REG, raw);
    if (raw & (0xffu << 4)) ledc_fade_done_cnt++; /* LEDC_DUTY_CHNG_END_LSCH0..7 = [11:4] */
}

static XIP_TEXT int ledc_ioctl(void *priv, struct vfs_file *f, uint32_t cmd, void *arg)
{
    (void)priv; (void)f;
    if (!arg) return -EINVAL;
    pm_runtime_get(DYAD_PM_LEDC);
    REG_SET_BIT(SYSTEM_PERIP_CLK_EN0_REG, SYSTEM_CLK_EN_LEDC);
    REG_CLR_BIT(SYSTEM_PERIP_RST_EN0_REG, SYSTEM_CLK_EN_LEDC);
    if (cmd == DYAD_LEDC_SET) {
        extern int pwm_solve_cfg(uint32_t src_hz, uint32_t target_hz, uint32_t max_div, uint32_t max_ticks, void *out);
        const struct dyad_ledc_cfg *c = arg;
        if (c->ch > 7 || c->timer > 3 || c->bits < 1 || c->bits > 14 || !c->freq_hz) {
            pm_runtime_put(DYAD_PM_LEDC);
            return -EINVAL;
        }
        if (c->pin != 0xff && !dyad_pin_is_free(c->pin)) {
            pm_runtime_put(DYAD_PM_LEDC);
            return -EBUSY;
        }
        struct { uint32_t div_num, period_ticks, actual_hz; uint8_t eff_bits, rsv[3]; } sol;
        (void)pwm_solve_cfg(CONFIG_APB_FREQ_HZ, c->freq_hz, 0x3fffu, 1u << c->bits, &sol);
        uint32_t div = (uint32_t)(((uint64_t)CONFIG_APB_FREQ_HZ * 256ull) / ((uint64_t)c->freq_hz << c->bits));
        if (div > 0x3ffffu) div = 0x3ffffu;
        REG_WRITE(LEDC_CONF_REG, BIT(31) | 1u); /* CLK_EN | APB_CLK_SEL=1 */
        /* Clear LSTIMER_RST (BIT(23)) and pulse LSTIMER_PARA_UP (BIT(25)) */
        REG_WRITE(LEDC_TIMER_CONF_REG(c->timer), (c->bits & 0xfu) | (div << 4) | BIT(25));
        REG_WRITE(LEDC_CH_HPOINT_REG(c->ch), 0u);
        REG_WRITE(LEDC_CH_DUTY_REG(c->ch), c->duty << 4);
        REG_WRITE(LEDC_CH_CONF0_REG(c->ch), (c->timer & 3u) | BIT(2) | BIT(4)); /* SIG_OUT_EN | PARA_UP */
        REG_WRITE(LEDC_CH_CONF1_REG(c->ch), BIT(31));
        if (c->pin != 0xff) gpio_route_out(c->pin, 73 + c->ch);
        pm_runtime_put(DYAD_PM_LEDC);
        return 0;
    }
    if (cmd == DYAD_LEDC_FADE) {
        extern int ledc_fade_step(int32_t cur_duty, int32_t target_duty, int32_t step, int32_t *next_out);
        const struct dyad_ledc_fade *fd = arg;
        if (fd->ch > 7) { pm_runtime_put(DYAD_PM_LEDC); return -EINVAL; }
        int32_t nxt = 0;
        (void)ledc_fade_step(0, fd->dir ? (int32_t)fd->step_num : -(int32_t)fd->step_num, fd->scale ? (int32_t)fd->scale : 1, &nxt);
        /* Clock source selection on global LEDC_CONF_REG: 1=APB, 2=RC_FAST, 3=XTAL */
        REG_WRITE(LEDC_CONF_REG, (fd->clk_src & 3u) | BIT(31));
        REG_WRITE(LEDC_CH_HPOINT_REG(fd->ch), fd->hpoint & 0x3fffu);
        uint32_t c1 = BIT(31) | ((fd->dir ? 1u : 0u) << 30) |
                      (((uint32_t)fd->step_num & 0x3ffu) << 20) |
                      (((uint32_t)fd->cycle_num & 0x3ffu) << 10) |
                      ((uint32_t)fd->scale & 0x3ffu);
        REG_SET_BIT(LEDC_INT_ENA_REG, BIT((uint32_t)(4u + fd->ch))); /* DUTY_CHNG_END_LSCHn */
        REG_WRITE(LEDC_CH_CONF1_REG(fd->ch), c1);
        REG_SET_BIT(LEDC_CH_CONF0_REG(fd->ch), BIT(4)); /* PARA_UP */
        pm_runtime_put(DYAD_PM_LEDC);
        return 0;
    }
    pm_runtime_put(DYAD_PM_LEDC);
    return -ENOTTY;
}

static int sd_ioctl(void *priv, struct vfs_file *f, uint32_t cmd, void *arg)
{
    (void)priv; (void)f;
    if (!arg) return -EINVAL;
    if (cmd == DYAD_SD_SET) {
        const struct dyad_sd_cfg *c = arg;
        extern int32_t sdm_density_clamp(int32_t val);
        if (c->ch > 7) return -EINVAL;
        if (gpio_pin_is_strap_reserved(c->pin)) return -EBUSY;
        sd_owner_mask |= BIT((uint32_t)c->ch);
        int8_t clamped = (int8_t)sdm_density_clamp(c->duty);
        REG_WRITE(GPIO_SD_CH_REG(c->ch), ((uint32_t)(uint8_t)clamped) | ((uint32_t)c->prescale << 8));
        REG_WRITE(GPIO_SD_MISC_REG, BIT(31));
        if (c->pin != 0xff) gpio_route_out(c->pin, 93 + c->ch); /* GPIO_SD0_OUT_IDX=93 */
        return 0;
    }
    if (cmd == DYAD_SD_RELEASE) {
        uint32_t ch = *(const uint32_t *)arg;
        if (ch > 7) return -EINVAL;
        REG_WRITE(GPIO_SD_CH_REG(ch), 0u);
        sd_owner_mask &= ~BIT(ch);
        return 0;
    }
    return -ENOTTY;
}

static XIP_TEXT int mcpwm_ioctl(void *priv, struct vfs_file *f, uint32_t cmd, void *arg)
{
    (void)f;
    int grp = (int)(uintptr_t)priv;
    if (!arg) return -EINVAL;
    unsigned pm = grp ? DYAD_PM_MCPWM1 : DYAD_PM_MCPWM0;
    pm_runtime_get(pm);
    uint32_t clk_bit = grp ? SYSTEM_CLK_EN_PWM1 : SYSTEM_CLK_EN_PWM0;
    REG_SET_BIT(SYSTEM_PERIP_CLK_EN0_REG, clk_bit);
    REG_CLR_BIT(SYSTEM_PERIP_RST_EN0_REG, clk_bit);
    if (cmd == DYAD_MCPWM_CFG) {
        const struct dyad_mcpwm_cfg *c = arg;
        if (c->timer > 2 || c->op > 2) { pm_runtime_put(pm); return -EINVAL; }
        if (gpio_pin_is_strap_reserved(c->pin_a) || gpio_pin_is_strap_reserved(c->pin_b)) {
            pm_runtime_put(pm);
            return -EBUSY;
        }
        REG_WRITE(MCPWM_TIMER_CFG0_REG(grp, c->timer), ((uint32_t)c->period << 8) | c->prescale);
        REG_WRITE(MCPWM_TIMER_CFG1_REG(grp, c->timer), (c->flags & 1u) ? (2u << 0) : 0u);
        REG_WRITE(MCPWM_GEN_TSTMP_A_REG(grp, c->op), c->duty_a);
        REG_WRITE(MCPWM_DT_RED_CFG_REG(grp, c->op), c->deadtime_red);
        REG_WRITE(MCPWM_DT_FED_CFG_REG(grp, c->op), c->deadtime_fed);
        /* Clear A/B bypass bits (BIT(15)|BIT(16)) to actually enable dead-time when configured */
        if (c->deadtime_red || c->deadtime_fed)
            REG_WRITE(MCPWM_DT_CFG_REG(grp, c->op), BIT(14) | BIT(13) | BIT(10) | BIT(9));
        else
            REG_WRITE(MCPWM_DT_CFG_REG(grp, c->op), BIT(15) | BIT(16));
        if (c->flags & 2u) REG_WRITE(MCPWM_FH_CFG0_REG(grp, c->op), BIT(7) | (2u << 12) | (2u << 20)); /* F0_OST force low */
        if (c->flags & 4u) REG_WRITE(MCPWM_CAP_TIMER_CFG_REG(grp), BIT(0));
        if (c->pin_a != 0xff) gpio_route_out(c->pin_a, (grp ? 166 : 160) + c->op * 2);
        if (c->pin_b != 0xff) gpio_route_out(c->pin_b, (grp ? 167 : 161) + c->op * 2);
        pm_runtime_put(pm);
        return 0;
    }
    if (cmd == DYAD_MCPWM_EXT_CFG) {
        const struct dyad_mcpwm_ext *e = arg;
        if (e->timer > 2 || e->op > 2) { pm_runtime_put(pm); return -EINVAL; }
        if (gpio_pin_is_strap_reserved(e->fault_pin) || (e->cap_ch < 3 && gpio_pin_is_strap_reserved(e->cap_pin))) {
            pm_runtime_put(pm);
            return -EBUSY;
        }
        REG_WRITE(MCPWM_GEN_TSTMP_B_REG(grp, e->op), e->duty_b);
        REG_WRITE(MCPWM_GEN_A_REG(grp, e->op), (e->gen_a_tez & 3u) | ((uint32_t)(e->gen_a_utea & 3u) << 4));
        REG_WRITE(MCPWM_GEN_B_REG(grp, e->op), (e->gen_b_tez & 3u) | ((uint32_t)(e->gen_b_uteb & 3u) << 6)); /* UTEB [7:6] */
        if (e->fault_pin != 0xff) {
            extern int64_t ktime_get_us(void);
            struct dyad_pwm_fault *pf = &mcpwm_fault_st[grp][e->op];
            if (e->fault_mode) (void)pwm_fault_trigger(pf, (uint64_t)ktime_get_us(), e->fault_mode == 1);
            else (void)pwm_fault_clear(pf);
            gpio_route_in(e->fault_pin, grp ? SIG_PWM1_F0_IN : SIG_PWM0_F0_IN);
            REG_WRITE(MCPWM_FAULT_DETECT_REG(grp), BIT(0));
            if (e->fault_mode == 1) REG_WRITE(MCPWM_FH_CFG0_REG(grp, e->op), BIT(7) | (2u << 12) | (2u << 20)); /* F0_OST */
            else if (e->fault_mode == 2) REG_WRITE(MCPWM_FH_CFG0_REG(grp, e->op), BIT(3) | (2u << 8) | (2u << 16)); /* F0_CBC */
        }
        if (e->sync_en) REG_SET_BIT(MCPWM_TIMER_SYNCI_CFG(grp), BIT(3));
        if (e->carrier_en) {
            REG_WRITE(MCPWM_CARRIER_CFG_REG(grp, e->op),
                      BIT(0) | (((uint32_t)e->carrier_prescale & 0xfu) << 1) |
                      (((uint32_t)e->carrier_duty & 7u) << 5));
        }
        if (e->cap_pin != 0xff && e->cap_ch < 3) {
            gpio_route_in(e->cap_pin, (grp ? SIG_PWM1_CAP0_IN : SIG_PWM0_CAP0_IN) + e->cap_ch);
            REG_WRITE(MCPWM_CAP_TIMER_CFG_REG(grp), BIT(0));
            REG_WRITE(MCPWM_CAP_CH_CFG_REG(grp, e->cap_ch), BIT(0) | BIT(1) | BIT(2)); /* en + pos/neg edge */
        }
        pm_runtime_put(pm);
        return 0;
    }
    if (cmd == DYAD_MCPWM_CAP_READ) {
        struct dyad_mcpwm_cap *cap = arg;
        if (cap->ch >= 3) { pm_runtime_put(pm); return -EINVAL; }
        cap->timestamp = REG_READ(MCPWM_CAP_CH_REG(grp, cap->ch));
        uint32_t base = grp ? DR_MCPWM1_BASE : DR_MCPWM0_BASE;
        cap->edge = (uint8_t)((REG_READ(base + 0x0108u) >> cap->ch) & 1u); /* MCPWM_CAP_STATUS_REG */
        pm_runtime_put(pm);
        return 0;
    }
    pm_runtime_put(pm);
    return -ENOTTY;
}

static const struct dev_ops ledc_ops = { .ioctl = ledc_ioctl };
static const struct dev_ops sd_ops = { .ioctl = sd_ioctl };
static const struct dev_ops mcpwm_ops = { .ioctl = mcpwm_ioctl };

static int pwm_dev_init(void)
{
    (void)irq_attach_ex(0, ETS_LEDC_INTR_SOURCE, CPU_INT_PERIPH_LO, "ledc", ledc_isr, NULL, NULL);
    dev_register("ledc", &ledc_ops, NULL, DEV_F_LOCAL_ONLY);
    dev_register("sigmadelta", &sd_ops, NULL, DEV_F_LOCAL_ONLY);
    dev_register("mcpwm0", &mcpwm_ops, (void *)0, DEV_F_LOCAL_ONLY);
    dev_register("mcpwm1", &mcpwm_ops, (void *)1, DEV_F_LOCAL_ONLY);
    return 0;
}
driver_initcall(pwm_dev_init);
