/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <dyad/kernel.h>
#include <dyad/power.h>
#include <dyad/sync.h>
#include <dyad/time.h>
#include "../arch/xtensa/regs.h"

struct pm_unit {
    const char *name;
    uintptr_t clock, reset;
    uint32_t mask, refs, policy, resumes, suspends;
    bool enabled;
    ktime_t last_used;
};
#define PM_UNIT(n, bank, bit) { .name = n, .clock = SYSTEM_PERIP_CLK_EN##bank##_REG, \
    .reset = SYSTEM_PERIP_RST_EN##bank##_REG, .mask = bit }

static struct pm_unit units[] = {
    PM_UNIT("AES",     1, SYSTEM_CLK_EN_CRYPTO_AES),
    PM_UNIT("SHA",     1, SYSTEM_CLK_EN_CRYPTO_SHA),
    PM_UNIT("RSA",     1, SYSTEM_CLK_EN_CRYPTO_RSA),
    PM_UNIT("GDMA",    1, SYSTEM_CLK_EN_DMA),
    PM_UNIT("RMT",     0, SYSTEM_CLK_EN_RMT),
    PM_UNIT("SPI2",    0, SYSTEM_CLK_EN_SPI2),
    PM_UNIT("SPI3",    0, SYSTEM_CLK_EN_SPI3),
    PM_UNIT("USB OTG", 0, SYSTEM_CLK_EN_USB_OTG),
    PM_UNIT("UART1",   0, SYSTEM_CLK_EN_UART1),
    PM_UNIT("UART2",   1, SYSTEM_CLK_EN_UART2),
    PM_UNIT("I2C0",    0, SYSTEM_CLK_EN_I2C0),
    PM_UNIT("I2C1",    0, SYSTEM_CLK_EN_I2C1),
    PM_UNIT("LEDC",    0, SYSTEM_CLK_EN_LEDC),
    PM_UNIT("PCNT",    0, SYSTEM_CLK_EN_PCNT),
    PM_UNIT("TG0",     0, SYSTEM_CLK_EN_TG0),
    PM_UNIT("TG1",     0, SYSTEM_CLK_EN_TG1),
    PM_UNIT("MCPWM0",  0, SYSTEM_CLK_EN_PWM0),
    PM_UNIT("MCPWM1",  0, SYSTEM_CLK_EN_PWM1),
    PM_UNIT("I2S0",    0, SYSTEM_CLK_EN_I2S0),
    PM_UNIT("I2S1",    0, SYSTEM_CLK_EN_I2S1),
    PM_UNIT("TWAI",    0, SYSTEM_CLK_EN_TWAI),
    PM_UNIT("SDMMC",   1, SYSTEM_CLK_EN_SDIO_HOST),
    PM_UNIT("LCD_CAM", 1, SYSTEM_CLK_EN_LCD_CAM),
    PM_UNIT("SARADC",  0, SYSTEM_CLK_EN_APB_SARADC),
};
STATIC_ASSERT(ARRAY_SIZE(units) == DYAD_PM_UNIT_COUNT, "PM ABI unit count");
spinlock_t crypto_hw_lock = SPINLOCK_INIT;
static spinlock_t rpm_lock = SPINLOCK_INIT;
static uint32_t autosuspend_ms = 20;

static void enable_unit(struct pm_unit *u)
{
    if (!u->enabled) {
        REG_SET_BIT(u->clock, u->mask);
        memw();
        u->enabled = true;
        u->resumes++;
    }
    REG_CLR_BIT(u->reset, u->mask);
    if (u->reset == SYSTEM_PERIP_RST_EN1_REG && u->mask == SYSTEM_CLK_EN_CRYPTO_RSA) {
        memw();
        REG_CLR_BIT(SYSTEM_RSA_PD_CTRL_REG, SYSTEM_RSA_MEM_PD);
    }
    memw();
}

void pm_runtime_init(void)
{
    ktime_t now = ktime_get_us();
    /* Gate every unused peripheral clock OFF at boot so idle power stays minimal */
    for (unsigned i = 0; i < ARRAY_SIZE(units); i++) {
        units[i].last_used = now;
        REG_CLR_BIT(units[i].clock, units[i].mask);
        units[i].enabled = false;
    }
    memw();
}

int pm_runtime_get(unsigned id)
{
    if (id >= ARRAY_SIZE(units)) return -EINVAL;
    uint32_t irq = spin_lock_irqsave(&rpm_lock);
    struct pm_unit *u = &units[id];
    if (u->refs == UINT32_MAX) {
        spin_unlock_irqrestore(&rpm_lock, irq);
        return -EOVERFLOW;
    }
    enable_unit(u);
    u->refs++;
    spin_unlock_irqrestore(&rpm_lock, irq);
    return 0;
}

void pm_runtime_put(unsigned id)
{
    if (id >= ARRAY_SIZE(units)) return;
    ktime_t now = ktime_get_us();
    uint32_t irq = spin_lock_irqsave(&rpm_lock);
    struct pm_unit *u = &units[id];
    if (u->refs && --u->refs == 0) u->last_used = now;
    spin_unlock_irqrestore(&rpm_lock, irq);
}

int pm_runtime_policy(unsigned id, unsigned policy)
{
    if (id >= ARRAY_SIZE(units) || policy > DYAD_PM_ON) return -EINVAL;
    ktime_t now = ktime_get_us();
    uint32_t irq = spin_lock_irqsave(&rpm_lock);
    struct pm_unit *u = &units[id];
    u->policy = policy;
    if (policy == DYAD_PM_ON) enable_unit(u);
    else if (now > u->last_used) u->last_used = now;
    spin_unlock_irqrestore(&rpm_lock, irq);
    return 0;
}

int pm_runtime_delay(uint32_t delay_ms)
{
    if (delay_ms < 1 || delay_ms > 60000) return -EINVAL;
    uint32_t irq = spin_lock_irqsave(&rpm_lock);
    autosuspend_ms = delay_ms;
    spin_unlock_irqrestore(&rpm_lock, irq);
    return 0;
}

void pm_runtime_poll(void)
{
    ktime_t now = ktime_get_us();
    uint32_t irq = spin_lock_irqsave(&rpm_lock);
    for (unsigned i = 0; i < ARRAY_SIZE(units); i++) {
        struct pm_unit *u = &units[i];
        if (u->refs || u->policy == DYAD_PM_ON || now - u->last_used < autosuspend_ms * 1000LL) continue;
        if (u->enabled) {
            REG_CLR_BIT(u->clock, u->mask);
            memw();
            u->enabled = false;
            u->suspends++;
        }
    }
    spin_unlock_irqrestore(&rpm_lock, irq);
}

void pm_runtime_snapshot(struct dyad_pm_state *state)
{
    uint32_t irq = spin_lock_irqsave(&rpm_lock);
    state->idle_delay_ms = autosuspend_ms;
    for (unsigned i = 0; i < ARRAY_SIZE(units); i++) {
        struct dyad_pm_unit_state *s = &state->units[i];
        const struct pm_unit *u = &units[i];
        s->refs = u->refs;
        s->enabled = u->enabled ? 1u : 0u;
        s->policy = u->policy;
        s->resumes = u->resumes;
        s->suspends = u->suspends;
    }
    spin_unlock_irqrestore(&rpm_lock, irq);
    for (unsigned i = 0; i < ARRAY_SIZE(units); i++)
        strlcpy(state->units[i].name, units[i].name, sizeof(state->units[i].name));
}

static uint32_t pm_wake_mask = 0;
void pm_lock(unsigned id) { (void)pm_runtime_get(id); }
void pm_unlock(unsigned id) { pm_runtime_put(id); }
void pm_mark_wakeup_source(unsigned id, bool enabled)
{
    if (id >= ARRAY_SIZE(units)) return;
    if (enabled) pm_wake_mask |= BIT(id);
    else pm_wake_mask &= ~BIT(id);
}

