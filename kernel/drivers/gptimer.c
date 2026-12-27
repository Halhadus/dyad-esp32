/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <dyad/kernel.h>
#include <dyad/dev.h>
#include <dyad/irq.h>
#include <dyad/power.h>
#include <dyad/sync.h>
#include <uapi/dyad/ioctl.h>
#include "../arch/xtensa/regs.h"

static struct completion gpt_comp[4];
static spinlock_t gpt_lock = SPINLOCK_INIT;
static bool gpt_pm_held[4];

static void gpt_isr_common(int id, unsigned g, unsigned t)
{
    uint32_t flags = spin_lock_irqsave(&gpt_lock);
    if (REG_READ(TIMG_INT_RAW_REG(g)) & BIT(t)) {
        REG_WRITE(TIMG_INT_CLR_REG(g), BIT(t));
        comp_complete_all(&gpt_comp[id]);
    }
    spin_unlock_irqrestore(&gpt_lock, flags);
}

static void gpt0_isr(void *arg) { (void)arg; gpt_isr_common(0, 0, 0); }
static void gpt1_isr(void *arg) { (void)arg; gpt_isr_common(1, 0, 1); }
static void gpt2_isr(void *arg) { (void)arg; gpt_isr_common(2, 1, 0); }
static void gpt3_isr(void *arg) { (void)arg; gpt_isr_common(3, 1, 1); }

static XIP_TEXT int gpt_ioctl(void *priv, struct vfs_file *f, uint32_t cmd, void *arg)
{
    (void)f;
    unsigned id = (unsigned)(uintptr_t)priv;
    if (id >= 4u) return -EINVAL;
    unsigned g = id >> 1, t = id & 1u;
    unsigned unit = g ? DYAD_PM_TG1 : DYAD_PM_TG0;
    if (cmd == DYAD_GPT_WAIT && arg) {
        uint32_t timeout_ms = *(const uint32_t *)arg;
        return comp_wait_timeout(&gpt_comp[id], (ktime_t)timeout_ms * 1000LL);
    }
    if (!arg) return -EINVAL;
    int rc = pm_runtime_get(unit);
    if (rc < 0) return rc;
    unsigned puts = 1;
    uint32_t flags = spin_lock_irqsave(&gpt_lock);
    if (cmd == DYAD_GPT_SET_CFG) {
        const struct dyad_gptimer_cfg *c = arg;
        uint32_t div = c->divider < 2u ? 2u : (c->divider > 65536u ? 65536u : c->divider);
        uint32_t cfg = ((div & 0xffffu) << 13) |
                       (c->count_up ? BIT(30) : 0u) |
                       (c->autoreload ? BIT(29) : 0u);

        REG_CLR_BIT(TIMG_T_CONFIG_REG(g, t), BIT(31) | BIT(10));
        REG_CLR_BIT(TIMG_INT_ENA_REG(g), BIT(t));
        REG_WRITE(TIMG_INT_CLR_REG(g), BIT(t));
        comp_reinit(&gpt_comp[id]);
        REG_WRITE(TIMG_T_ALARMLO_REG(g, t), (uint32_t)c->alarm_val);
        REG_WRITE(TIMG_T_ALARMHI_REG(g, t), (uint32_t)(c->alarm_val >> 32) & 0x3fffffu);
        REG_WRITE(TIMG_T_CONFIG_REG(g, t), cfg);
        REG_WRITE(TIMG_T_CONFIG_REG(g, t), cfg | BIT(12)); /* Reset prescaler count. */
        if (c->alarm_en) REG_SET_BIT(TIMG_INT_ENA_REG(g), BIT(t));
        REG_WRITE(TIMG_T_CONFIG_REG(g, t), cfg | (c->alarm_en ? BIT(10) : 0u) |
                                               (c->enable ? BIT(31) : 0u));
        if ((c->enable != 0) != gpt_pm_held[id]) {
            gpt_pm_held[id] = c->enable != 0;
            puts = c->enable ? 0 : 2;
        }
    } else if (cmd == DYAD_GPT_GET_VAL) {
        struct dyad_gptimer_val *v = arg;
        unsigned polls = 1024;
        REG_WRITE(TIMG_T_UPDATE_REG(g, t), BIT(31));
        /* The capture crosses into the timer clock domain. */
        while (polls && (REG_READ(TIMG_T_UPDATE_REG(g, t)) & BIT(31))) polls--;
        if (polls) {
            uint32_t lo = REG_READ(TIMG_T_LO_REG(g, t));
            uint32_t hi = REG_READ(TIMG_T_HI_REG(g, t)) & 0x3fffffu;
            v->count = ((uint64_t)hi << 32) | lo;
            v->alarm_fired = gpt_comp[id].done || (REG_READ(TIMG_INT_RAW_REG(g)) & BIT(t));
        } else {
            rc = -ETIMEDOUT;
        }
    } else if (cmd == DYAD_GPT_LOAD) {
        uint64_t val = *(const uint64_t *)arg;
        REG_WRITE(TIMG_T_LOADLO_REG(g, t), (uint32_t)val);
        REG_WRITE(TIMG_T_LOADHI_REG(g, t), (uint32_t)(val >> 32) & 0x3fffffu);
        REG_WRITE(TIMG_T_LOAD_REG(g, t), 1u);
    } else {
        rc = -ENOTTY;
    }
    spin_unlock_irqrestore(&gpt_lock, flags);
    while (puts) {
        pm_runtime_put(unit);
        puts--;
    }
    return rc;
}

static const struct dev_ops gpt_ops = { .ioctl = gpt_ioctl };

static int gpt_dev_init(void)
{
    for (int i = 0; i < 4; i++) comp_init(&gpt_comp[i]);
    (void)irq_attach_ex(0, ETS_TG0_T0_SOURCE, CPU_INT_TIMER0, "tg0_t0", gpt0_isr, NULL, NULL);
    (void)irq_attach_ex(0, ETS_TG0_T1_SOURCE, CPU_INT_PERIPH_LO, "tg0_t1", gpt1_isr, NULL, NULL);
    (void)irq_attach_ex(0, ETS_TG1_T0_SOURCE, CPU_INT_PERIPH_HI, "tg1_t0", gpt2_isr, NULL, NULL);
    (void)irq_attach_ex(0, ETS_TG1_T1_SOURCE, CPU_INT_PERIPH_HI, "tg1_t1", gpt3_isr, NULL, NULL);
    dev_register("gptimer0", &gpt_ops, (void *)0, DEV_F_LOCAL_ONLY);
    dev_register("gptimer1", &gpt_ops, (void *)1, DEV_F_LOCAL_ONLY);
    dev_register("gptimer2", &gpt_ops, (void *)2, DEV_F_LOCAL_ONLY);
    dev_register("gptimer3", &gpt_ops, (void *)3, DEV_F_LOCAL_ONLY);
    return 0;
}
driver_initcall(gpt_dev_init);
