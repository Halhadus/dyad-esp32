/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <dyad/kernel.h>
#include <dyad/dev.h>
#include <dyad/time.h>
#include <uapi/dyad/ioctl.h>
#include "../arch/xtensa/regs.h"

extern uint32_t rtc_get_reset_reason(int cpu);

#define RTC_SLOW_HZ 150000u

static uint64_t sleep_timer_us = 0;

static int rtc_ioctl(void *priv, struct vfs_file *f, uint32_t cmd, void *arg)
{
    (void)priv; (void)f;
    if (!arg) return -EINVAL;
    if (cmd == DYAD_RTC_GET_INFO) {
        struct dyad_rtc_info *info = arg;
        info->reset_reason = rtc_get_reset_reason(0);
        info->wakeup_cause = REG_READ(RTC_CNTL_SLP_WAKEUP_CAUSE) & 0x1ffffu;
        info->sleep_timer_us = sleep_timer_us;
        return 0;
    }
    if (cmd == DYAD_RTC_SLEEP_US) {
        sleep_timer_us = *(uint32_t *)arg;
        REG_WRITE(RTC_CNTL_TIME_UPDATE_REG, BIT(31));
        for (unsigned i = 0; i < 10000u && !(REG_READ(RTC_CNTL_TIME_UPDATE_REG) & BIT(30)); i++)
            arch_cpu_relax();
        uint64_t now = ((uint64_t)REG_READ(RTC_CNTL_TIME0_REG)) |
                       ((uint64_t)(REG_READ(RTC_CNTL_TIME1_REG) & 0xffffu) << 32);
        uint64_t target = now + ((uint64_t)sleep_timer_us * RTC_SLOW_HZ) / 1000000u;
        REG_WRITE(RTC_CNTL_SLP_TIMER0_REG, (uint32_t)(target & 0xffffffffu));
        REG_WRITE(RTC_CNTL_SLP_TIMER1_REG, (uint32_t)((target >> 32) & 0xffffu) | BIT(16));
        return 0;
    }
    if (cmd == DYAD_RTC_SET_WAKEUP) {
        const struct dyad_rtc_wakeup *wk = arg;
        uint32_t ena = 0;
        if (wk->mask & BIT(0)) ena |= BIT(0);  /* EXT0 */
        if (wk->mask & BIT(1)) {                /* EXT1 */
            ena |= BIT(1);
            REG_WRITE(RTC_CNTL_EXT_WAKEUP1_REG, (wk->ext1_pins & 0x3fffffu) | BIT(22));
        }
        if (wk->mask & BIT(2)) ena |= BIT(3);  /* TIMER */
        if (wk->mask & BIT(3)) ena |= BIT(8);  /* TOUCH */
        if (wk->mask & BIT(4)) ena |= BIT(9);  /* ULP */
        REG_SET_FIELD(RTC_CNTL_WAKEUP_STATE_REG, 0x1ffffu << 15, 15, ena);
        if (wk->timer_us) {
            sleep_timer_us = wk->timer_us;
            REG_WRITE(RTC_CNTL_TIME_UPDATE_REG, BIT(31));
            for (unsigned i = 0; i < 10000u && !(REG_READ(RTC_CNTL_TIME_UPDATE_REG) & BIT(30)); i++)
                arch_cpu_relax();
            uint64_t now = ((uint64_t)REG_READ(RTC_CNTL_TIME0_REG)) |
                           ((uint64_t)(REG_READ(RTC_CNTL_TIME1_REG) & 0xffffu) << 32);
            uint64_t target = now + ((uint64_t)sleep_timer_us * RTC_SLOW_HZ) / 1000000u;
            REG_WRITE(RTC_CNTL_SLP_TIMER0_REG, (uint32_t)(target & 0xffffffffu));
            REG_WRITE(RTC_CNTL_SLP_TIMER1_REG, (uint32_t)((target >> 32) & 0xffffu) | BIT(16));
        }
        return 0;
    }
    return -ENOTTY;
}

static const struct dev_ops rtc_ops = { .ioctl = rtc_ioctl };

static int timer_ioctl(void *priv, struct vfs_file *f, uint32_t cmd, void *arg)
{
    (void)priv; (void)f;
    if (cmd == DYAD_TIMER_GET_INFO && arg) {
        struct dyad_timer_info *ti = arg;
        ti->now_us = (uint64_t)ktime_get_us();
        ti->tick_hz = CONFIG_TICK_HZ;
        ti->_pad = 0;
        return 0;
    }
    return -ENOTTY;
}

static ssize_t timer_read(void *priv, struct vfs_file *f, void *buf, size_t n)
{
    (void)priv;
    if (f->pos > 0) return 0;
    int len = snprintf(buf, n, "%llu\n", (unsigned long long)ktime_get_us());
    if (len < 0) return len;
    len = (int)MIN((size_t)len, n ? n - 1 : 0);
    f->pos += len;
    return len;
}

static const struct dev_ops timer_ops = { .read = timer_read, .ioctl = timer_ioctl };

static int rtc_timer_init(void)
{
    dev_register("rtc", &rtc_ops, NULL, DEV_F_LOCAL_ONLY);
    return dev_register("timer", &timer_ops, NULL, DEV_F_LOCAL_ONLY);
}
driver_initcall(rtc_timer_init);
