/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <dyad/kernel.h>
#include <dyad/dev.h>
#include <dyad/power.h>
#include <dyad/time.h>
#include <dyad/irq.h>
#include <uapi/dyad/ioctl.h>
#include "../arch/xtensa/regs.h"

static uint32_t wdt_feed_count = 0;
static bool mwdt_enabled[2] = { false, false };
static uint32_t wdt_pretimeout_cnt = 0;
static spinlock_t wdt_lock = SPINLOCK_INIT;

static void mwdt_write(unsigned idx, uint32_t reg_off, uint32_t val)
{
    uint32_t base = idx ? DR_TG1_BASE : DR_TG0_BASE;
    unsigned unit = idx ? DYAD_PM_TG1 : DYAD_PM_TG0;
    pm_runtime_get(unit);
    REG_WRITE(TG_WDTWPROTECT_REG(base), TG_WDT_WKEY);
    REG_WRITE(base + reg_off, val);
    REG_WRITE(TG_WDTWPROTECT_REG(base), 0);
    pm_runtime_put(unit);
}

static unsigned mwdt_hw_enabled(unsigned idx)
{
    uint32_t base = idx ? DR_TG1_BASE : DR_TG0_BASE;
    unsigned unit = idx ? DYAD_PM_TG1 : DYAD_PM_TG0;
    pm_runtime_get(unit);
    unsigned en = (REG_READ(TG_WDTCONFIG0_REG(base)) & BIT(31)) ? 1u : 0u;
    pm_runtime_put(unit);
    return en;
}

static void wdt_pretimeout_isr(void *arg)
{
    (void)arg;
    __sync_add_and_fetch(&wdt_pretimeout_cnt, 1u);
    REG_WRITE(TIMG_INT_CLR_REG(0), BIT(2));
}

void wdt_enable_rwdt(uint32_t timeout_ms)
{
    if (timeout_ms < 1000u) timeout_ms = 1000u;
    uint32_t slow_hz = time_rtc_slow_hz();
    uint32_t ticks = (uint32_t)(((uint64_t)timeout_ms * slow_hz) / 1000ull);
    REG_WRITE(RTC_CNTL_WDTWPROTECT_REG, RTC_CNTL_WDT_WKEY);
    REG_WRITE(RTC_CNTL_WDTCONFIG1_REG, ticks);
    REG_WRITE(RTC_CNTL_WDTCONFIG0_REG,
              BIT(31) | (3u << 28) | (1u << 16) | (1u << 13) | BIT(11) | BIT(10));
    REG_WRITE(RTC_CNTL_WDTFEED_REG, BIT(31));
    REG_WRITE(RTC_CNTL_WDTWPROTECT_REG, 0);
}

void wdt_disable_rwdt(void)
{
    REG_WRITE(RTC_CNTL_WDTWPROTECT_REG, RTC_CNTL_WDT_WKEY);
    REG_WRITE(RTC_CNTL_WDTCONFIG0_REG, 0);
    REG_WRITE(RTC_CNTL_WDTWPROTECT_REG, 0);
}

int wdt_configure_multistage(const struct dyad_wdt_cfg *cfg)
{
    if (!cfg || cfg->which > 2 || cfg->timeout_ms < 100u) return -EINVAL;
    if (cfg->which == 2) {
        /* RTC_CNTL_WDTCONFIG0_REG: 3-bit stages at shifts 28, 25, 22, 19 */
        uint32_t cfg0 = BIT(31);
        cfg0 |= ((uint32_t)(cfg->stages[0] & 7u)) << 28;
        cfg0 |= ((uint32_t)(cfg->stages[1] & 7u)) << 25;
        cfg0 |= ((uint32_t)(cfg->stages[2] & 7u)) << 22;
        cfg0 |= ((uint32_t)(cfg->stages[3] & 7u)) << 19;
        uint32_t ticks = (uint32_t)(((uint64_t)cfg->timeout_ms * time_rtc_slow_hz()) / 1000ull);
        REG_WRITE(RTC_CNTL_WDTWPROTECT_REG, RTC_CNTL_WDT_WKEY);
        REG_WRITE(RTC_CNTL_WDTCONFIG1_REG, ticks);
        REG_WRITE(RTC_CNTL_WDTCONFIG2_REG, ticks);
        REG_WRITE(RTC_CNTL_WDTCONFIG3_REG, ticks);
        REG_WRITE(RTC_CNTL_WDTCONFIG4_REG, ticks);
        REG_WRITE(RTC_CNTL_WDTCONFIG0_REG, cfg0 | (1u << 16) | (1u << 13) | BIT(11) | BIT(10));
        REG_WRITE(RTC_CNTL_WDTFEED_REG, BIT(31));
        REG_WRITE(RTC_CNTL_WDTWPROTECT_REG, 0);
    } else {
        /* TIMG_WDTCONFIG0_REG: 2-bit stages at shifts 29, 27, 25, 23; BIT(14) = FLASHBOOT_MOD_EN (0=off) */
        unsigned idx = cfg->which;
        uint32_t cfg0 = BIT(31);
        cfg0 |= ((uint32_t)(cfg->stages[0] & 3u)) << 29;
        cfg0 |= ((uint32_t)(cfg->stages[1] & 3u)) << 27;
        cfg0 |= ((uint32_t)(cfg->stages[2] & 3u)) << 25;
        cfg0 |= ((uint32_t)(cfg->stages[3] & 3u)) << 23;
        uint32_t hold = cfg->timeout_ms * 2u;
        /* Prescaler 40000 -> 2 kHz tick from 80 MHz APB */
        uint32_t f = spin_lock_irqsave(&wdt_lock);
        mwdt_write(idx, 0x4cu, 40000u << 16);
        mwdt_write(idx, 0x50u, hold);
        mwdt_write(idx, 0x54u, hold);
        mwdt_write(idx, 0x58u, hold);
        mwdt_write(idx, 0x5cu, hold);
        mwdt_write(idx, 0x48u, cfg0); /* WDT_EN, WDT_FLASHBOOT_MOD_EN=0 */
        mwdt_enabled[idx] = true;
        spin_unlock_irqrestore(&wdt_lock, f);
        if (idx == 0 && cfg->stages[0] == 1) {
            (void)irq_attach_ex(0, ETS_TG0_WDT_SOURCE, CPU_INT_PERIPH_LO, "mwdt0",
                                wdt_pretimeout_isr, NULL, NULL);
            REG_SET_BIT(TIMG_INT_ENA_REG(0), BIT(2));
        }
    }
    return 0;
}

void wdt_init(void)
{
    wdt_disable_rwdt();
    mwdt_write(0, 0x48u, 0);
    mwdt_write(1, 0x48u, 0);
    mwdt_enabled[0] = mwdt_enabled[1] = false;

    /* Super Watchdog disabled unless explicitly configured */
    REG_WRITE(RTC_CNTL_SWD_WPROTECT_REG, RTC_CNTL_SWD_WKEY);
    REG_SET_BIT(RTC_CNTL_SWD_CONF_REG, BIT(30));
    REG_WRITE(RTC_CNTL_SWD_WPROTECT_REG, 0);

    /* Ensure XTAL32K watchdog is safely cleared */
    REG_CLR_BIT(RTC_CNTL_XTAL32K_CONF_REG, BIT(3));

#if CONFIG_ENABLE_RWDT
    wdt_enable_rwdt(CONFIG_WDT_TIMEOUT_MS);
#endif
}

void wdt_feed(void)
{
    uint32_t f = spin_lock_irqsave(&wdt_lock);
    REG_WRITE(RTC_CNTL_WDTWPROTECT_REG, RTC_CNTL_WDT_WKEY);
    REG_WRITE(RTC_CNTL_WDTFEED_REG, BIT(31));
    REG_WRITE(RTC_CNTL_WDTWPROTECT_REG, 0);
    if (mwdt_enabled[0]) mwdt_write(0, 0x60u, 1);
    if (mwdt_enabled[1]) mwdt_write(1, 0x60u, 1);
    wdt_feed_count++;
    spin_unlock_irqrestore(&wdt_lock, f);
}

static struct { uint32_t reg_mask, seen_mask; } wdt_agg_st;
static bool wdt_agg_ready = false;

static XIP_TEXT int wdt_ioctl(void *priv, struct vfs_file *f, uint32_t cmd, void *arg)
{
    (void)priv; (void)f;
    if (cmd == DYAD_WDT_FEED) {
        extern void wdt_agg_init(void *a);
        extern int wdt_agg_register(void *a, uint8_t id);
        extern void wdt_agg_checkin(void *a, uint8_t id);
        extern bool wdt_agg_all_ok(const void *a);
        extern void wdt_agg_reset_round(void *a);
        bool do_feed = false;
        uint32_t fl = spin_lock_irqsave(&wdt_lock);
        if (!wdt_agg_ready) {
            wdt_agg_init(&wdt_agg_st);
            (void)wdt_agg_register(&wdt_agg_st, 0u);
            wdt_agg_ready = true;
        }
        wdt_agg_checkin(&wdt_agg_st, 0u);
        if (wdt_agg_all_ok(&wdt_agg_st)) {
            do_feed = true;
            wdt_agg_reset_round(&wdt_agg_st);
        }
        spin_unlock_irqrestore(&wdt_lock, fl);
        if (do_feed) wdt_feed();
        return 0;
    }
    if (cmd == DYAD_WDT_SET_CFG && arg) return wdt_configure_multistage(arg);
    if (cmd == DYAD_WDT_GET_INFO && arg) {
        struct dyad_wdt_info *info = arg;
        info->mwdt0_en = (uint8_t)mwdt_hw_enabled(0);
        info->mwdt1_en = (uint8_t)mwdt_hw_enabled(1);
        info->rwdt_en  = (REG_READ(RTC_CNTL_WDTCONFIG0_REG) & BIT(31)) ? 1 : 0;
        info->swd_en   = (REG_READ(RTC_CNTL_SWD_CONF_REG) & BIT(30)) ? 0 : 1;
        info->feed_count = wdt_feed_count;
        return 0;
    }
    return -ENOTTY;
}

static ssize_t wdt_read(void *priv, struct vfs_file *f, void *buf, size_t n)
{
    (void)priv;
    if (!buf || f->pos > 0) return 0;
    int len = snprintf(buf, n, "mwdt0=%u mwdt1=%u rwdt=%u feeds=%u pretimeout=%u xtal32k_wdt=%u\n",
                       mwdt_hw_enabled(0), mwdt_hw_enabled(1),
                       (REG_READ(RTC_CNTL_WDTCONFIG0_REG) & BIT(31)) ? 1u : 0u,
                       (unsigned)wdt_feed_count, (unsigned)wdt_pretimeout_cnt,
                       (REG_READ(RTC_CNTL_XTAL32K_CONF_REG) & BIT(3)) ? 1u : 0u);
    if (len < 0) return len;
    len = (int)MIN((size_t)len, n ? n - 1 : 0);
    f->pos += len;
    return len;
}

static const struct dev_ops wdt_ops = { .read = wdt_read, .ioctl = wdt_ioctl };
static int wdt_dev_init(void) { return dev_register("wdt", &wdt_ops, NULL, DEV_F_LOCAL_ONLY); }
driver_initcall(wdt_dev_init);
