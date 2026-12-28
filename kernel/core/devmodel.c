/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <dyad/kernel.h>
#include <dyad/gpio.h>
#include <dyad/devmodel.h>
#include <dyad/sync.h>
#include <dyad/power.h>
#include <dyad/time.h>
#include "../arch/xtensa/regs.h"

#define DM_MAX_DEVS 40
#define DM_MAX_DRVS 32
#define DM_MAX_PINS 49

static struct dm_device dm_devs[DM_MAX_DEVS];
static const struct dm_driver *dm_drvs[DM_MAX_DRVS];
static const char *pin_owners[DM_MAX_PINS];
static uint32_t reg_mv[DM_REG_COUNT] = { 1100u, 1100u, 3300u };
static spinlock_t dm_lock = SPINLOCK_INIT;

static const struct dm_device board_topology[] = {
    { .name = "gdma",    .hw_id = "s3-gdma",    .bus = DM_BUS_INTERNAL, .reg_base = DR_GDMA_BASE,       .reg_size = 0x1000, .irq_num = ETS_DMA_IN_CH0_SOURCE, .pm_unit = DYAD_PM_GDMA,    .dma_id = 0xff, .suspend_order = 90 },
    { .name = "spi2",    .hw_id = "s3-gpspi",   .bus = DM_BUS_SPI,      .reg_base = DR_SPI2_BASE,       .reg_size = 0x1000, .irq_num = ETS_SPI2_INTR_SOURCE,  .pm_unit = DYAD_PM_SPI2,    .dma_id = 0,    .suspend_order = 50 },
    { .name = "spi3",    .hw_id = "s3-gpspi",   .bus = DM_BUS_SPI,      .reg_base = DR_SPI3_BASE,       .reg_size = 0x1000, .irq_num = ETS_SPI3_INTR_SOURCE,  .pm_unit = DYAD_PM_SPI3,    .dma_id = 1,    .suspend_order = 50 },
    { .name = "uhci0",   .hw_id = "s3-uhci",    .bus = DM_BUS_INTERNAL, .reg_base = DR_UHCI0_BASE,      .reg_size = 0x1000, .irq_num = ETS_UHCI0_INTR_SOURCE, .pm_unit = -1,              .dma_id = 2,    .suspend_order = 60 },
    { .name = "uart0",   .hw_id = "s3-uart",    .bus = DM_BUS_PLATFORM, .reg_base = DR_UART0_BASE,      .reg_size = 0x1000, .irq_num = ETS_UART0_INTR_SOURCE, .pm_unit = -1,              .dma_id = 2,    .suspend_order = 95 },
    { .name = "uart1",   .hw_id = "s3-uart",    .bus = DM_BUS_PLATFORM, .reg_base = DR_UART1_BASE,      .reg_size = 0x1000, .irq_num = ETS_UART1_INTR_SOURCE, .pm_unit = DYAD_PM_UART1,   .dma_id = 2,    .suspend_order = 50 },
    { .name = "uart2",   .hw_id = "s3-uart",    .bus = DM_BUS_PLATFORM, .reg_base = DR_UART2_BASE,      .reg_size = 0x1000, .irq_num = ETS_UART2_INTR_SOURCE, .pm_unit = DYAD_PM_UART2,   .dma_id = 2,    .suspend_order = 50 },
    { .name = "i2c0",    .hw_id = "s3-i2c",     .bus = DM_BUS_I2C,      .reg_base = DR_I2C0_BASE,       .reg_size = 0x1000, .irq_num = ETS_I2C_EXT0_SOURCE,   .pm_unit = DYAD_PM_I2C0,    .dma_id = 0xff, .suspend_order = 40 },
    { .name = "i2c1",    .hw_id = "s3-i2c",     .bus = DM_BUS_I2C,      .reg_base = DR_I2C1_BASE,       .reg_size = 0x1000, .irq_num = ETS_I2C_EXT1_SOURCE,   .pm_unit = DYAD_PM_I2C1,    .dma_id = 0xff, .suspend_order = 40 },
    { .name = "rtc_i2c", .hw_id = "s3-rtc-i2c", .bus = DM_BUS_I2C,      .reg_base = DR_RTC_I2C_BASE,    .reg_size = 0x0400, .irq_num = ETS_RTC_CORE_SOURCE,   .pm_unit = -1,              .dma_id = 0xff, .suspend_order = 80 },
    { .name = "i2s0",    .hw_id = "s3-i2s",     .bus = DM_BUS_PLATFORM, .reg_base = DR_I2S0_BASE,       .reg_size = 0x1000, .irq_num = ETS_I2S0_INTR_SOURCE,  .pm_unit = DYAD_PM_I2S0,    .dma_id = 3,    .suspend_order = 30 },
    { .name = "i2s1",    .hw_id = "s3-i2s",     .bus = DM_BUS_PLATFORM, .reg_base = DR_I2S1_BASE,       .reg_size = 0x1000, .irq_num = ETS_I2S1_INTR_SOURCE,  .pm_unit = DYAD_PM_I2S1,    .dma_id = 4,    .suspend_order = 30 },
    { .name = "lcd_cam", .hw_id = "s3-lcd-cam", .bus = DM_BUS_PLATFORM, .reg_base = DR_LCD_CAM_BASE,    .reg_size = 0x1000, .irq_num = ETS_LCD_CAM_INTR_SOURCE,.pm_unit = DYAD_PM_LCD_CAM, .dma_id = 5,    .suspend_order = 20 },
    { .name = "sdmmc",   .hw_id = "s3-sdmmc",   .bus = DM_BUS_SDMMC,    .reg_base = DR_SDMMC_BASE,      .reg_size = 0x1000, .irq_num = ETS_SDIO_HOST_SOURCE,  .pm_unit = DYAD_PM_SDMMC,   .dma_id = 0xff, .suspend_order = 70 },
    { .name = "twai",    .hw_id = "s3-twai",    .bus = DM_BUS_PLATFORM, .reg_base = DR_TWAI_BASE,       .reg_size = 0x1000, .irq_num = ETS_TWAI_INTR_SOURCE,  .pm_unit = DYAD_PM_TWAI,    .dma_id = 0xff, .suspend_order = 40 },
    { .name = "rmt",     .hw_id = "s3-rmt",     .bus = DM_BUS_PLATFORM, .reg_base = DR_RMT_BASE,        .reg_size = 0x1000, .irq_num = ETS_RMT_INTR_SOURCE,   .pm_unit = DYAD_PM_RMT,     .dma_id = 9,    .suspend_order = 30 },
    { .name = "pcnt",    .hw_id = "s3-pcnt",    .bus = DM_BUS_PLATFORM, .reg_base = DR_PCNT_BASE,       .reg_size = 0x1000, .irq_num = ETS_PCNT_INTR_SOURCE,  .pm_unit = DYAD_PM_PCNT,    .dma_id = 0xff, .suspend_order = 30 },
    { .name = "ledc",    .hw_id = "s3-ledc",    .bus = DM_BUS_PLATFORM, .reg_base = DR_LEDC_BASE,       .reg_size = 0x1000, .irq_num = ETS_LEDC_INTR_SOURCE,  .pm_unit = DYAD_PM_LEDC,    .dma_id = 0xff, .suspend_order = 30 },
    { .name = "mcpwm0",  .hw_id = "s3-mcpwm",   .bus = DM_BUS_PLATFORM, .reg_base = DR_MCPWM0_BASE,     .reg_size = 0x1000, .irq_num = ETS_PWM0_INTR_SOURCE,  .pm_unit = DYAD_PM_MCPWM0,  .dma_id = 0xff, .suspend_order = 30 },
    { .name = "mcpwm1",  .hw_id = "s3-mcpwm",   .bus = DM_BUS_PLATFORM, .reg_base = DR_MCPWM1_BASE,     .reg_size = 0x1000, .irq_num = ETS_PWM1_INTR_SOURCE,  .pm_unit = DYAD_PM_MCPWM1,  .dma_id = 0xff, .suspend_order = 30 },
    { .name = "saradc",  .hw_id = "s3-saradc",  .bus = DM_BUS_PLATFORM, .reg_base = DR_APB_SARADC_BASE, .reg_size = 0x1000, .irq_num = ETS_APB_ADC_SOURCE,    .pm_unit = DYAD_PM_SARADC,  .dma_id = 8,    .suspend_order = 35 },
    { .name = "usb_otg", .hw_id = "dwc2-otg",    .bus = DM_BUS_USB,      .reg_base = 0x60080000u,        .reg_size = 0x1000, .irq_num = ETS_USB_INTR_SOURCE,   .pm_unit = DYAD_PM_USB_OTG, .dma_id = 0xff, .suspend_order = 25 },
    { .name = "aes",     .hw_id = "s3-aes",     .bus = DM_BUS_INTERNAL, .reg_base = DR_AES_BASE,        .reg_size = 0x1000, .irq_num = ETS_AES_INTR_SOURCE,   .pm_unit = DYAD_PM_AES,     .dma_id = 6,    .suspend_order = 60 },
    { .name = "sha",     .hw_id = "s3-sha",     .bus = DM_BUS_INTERNAL, .reg_base = DR_SHA_BASE,        .reg_size = 0x1000, .irq_num = ETS_SHA_INTR_SOURCE,   .pm_unit = DYAD_PM_SHA,     .dma_id = 7,    .suspend_order = 60 },
    { .name = "rsa",     .hw_id = "s3-rsa",     .bus = DM_BUS_INTERNAL, .reg_base = DR_RSA_BASE,        .reg_size = 0x1000, .irq_num = ETS_RSA_INTR_SOURCE,   .pm_unit = DYAD_PM_RSA,     .dma_id = 0xff, .suspend_order = 60 },
};

void dm_init(void)
{
    memset(dm_devs, 0, sizeof(dm_devs));
    memset(dm_drvs, 0, sizeof(dm_drvs));
    memset(pin_owners, 0, sizeof(pin_owners));
    for (size_t i = 0; i < ARRAY_SIZE(board_topology); i++)
        dm_register_device(&board_topology[i]);
}

int dm_register_device(const struct dm_device *spec)
{
    if (!spec || !spec->name[0]) return -EINVAL;
    uint32_t f = spin_lock_irqsave(&dm_lock);
    for (int i = 0; i < DM_MAX_DEVS; i++) {
        if (!dm_devs[i].used) {
            dm_devs[i] = *spec;
            dm_devs[i].used = true;
            dm_devs[i].state = DM_DEV_UNPROBED;
            spin_unlock_irqrestore(&dm_lock, f);
            return i;
        }
    }
    spin_unlock_irqrestore(&dm_lock, f);
    return -ENOSPC;
}

int dm_register_driver(const struct dm_driver *drv)
{
    if (!drv || !drv->hw_id) return -EINVAL;
    uint32_t f = spin_lock_irqsave(&dm_lock);
    for (int i = 0; i < DM_MAX_DRVS; i++) {
        if (!dm_drvs[i]) {
            dm_drvs[i] = drv;
            spin_unlock_irqrestore(&dm_lock, f);
            return i;
        }
    }
    spin_unlock_irqrestore(&dm_lock, f);
    return -ENOSPC;
}

struct dm_device *dm_find_device(const char *name)
{
    if (!name) return NULL;
    for (int i = 0; i < DM_MAX_DEVS; i++) {
        if (dm_devs[i].used && strcmp(dm_devs[i].name, name) == 0)
            return &dm_devs[i];
    }
    return NULL;
}

int dm_probe_all(void)
{
    int probed = 0;
    for (int pass = 0; pass < 3; pass++) {
        bool progress = false;
        for (int i = 0; i < DM_MAX_DEVS; i++) {
            struct dm_device *d = &dm_devs[i];
            if (!d->used || d->state == DM_DEV_READY || d->state == DM_DEV_FAULTED) continue;
            bool deps_ok = true;
            for (int k = 0; k < d->dep_count && k < 2; k++) {
                struct dm_device *dep = dm_find_device(d->deps[k]);
                if (!dep || dep->state != DM_DEV_READY) { deps_ok = false; break; }
            }
            if (!deps_ok) { d->state = DM_DEV_DEFERRED; continue; }
            const struct dm_driver *match = NULL;
            for (int j = 0; j < DM_MAX_DRVS; j++) {
                if (dm_drvs[j] && strcmp(dm_drvs[j]->hw_id, d->hw_id) == 0) {
                    match = dm_drvs[j];
                    break;
                }
            }
            if (match) {
                d->drv = match;
                int r = match->probe ? match->probe(d) : 0;
                if (r == -EAGAIN) { d->state = DM_DEV_DEFERRED; continue; }
                if (r < 0) { d->state = DM_DEV_FAULTED; d->fault_count++; continue; }
            }
            d->state = DM_DEV_READY;
            probed++;
            progress = true;
        }
        if (!progress) break;
    }
    return probed;
}

int dm_suspend_all(void)
{
    /* Suspend in ascending suspend_order (leaves before buses/GDMA) */
    for (int ord = 0; ord <= 100; ord += 5) {
        for (int i = 0; i < DM_MAX_DEVS; i++) {
            struct dm_device *d = &dm_devs[i];
            if (d->used && d->state == DM_DEV_READY &&
                d->suspend_order >= ord && d->suspend_order < ord + 5) {
                if (d->drv && d->drv->suspend) {
                    int r = d->drv->suspend(d);
                    if (r < 0) {
                        klog_warn("dev", "suspend refused by %s (%d), rolling back", d->name, r);
                        (void)dm_resume_all();
                        return r;
                    }
                }
                d->state = DM_DEV_SUSPENDED;
            }
        }
    }
    return 0;
}

int dm_resume_all(void)
{
    int first_err = 0;
    /* Resume in descending suspend_order (buses/GDMA before leaves) */
    for (int ord = 100; ord >= 0; ord -= 5) {
        for (int i = 0; i < DM_MAX_DEVS; i++) {
            struct dm_device *d = &dm_devs[i];
            if (d->used && d->state == DM_DEV_SUSPENDED &&
                d->suspend_order >= ord && d->suspend_order < ord + 5) {
                if (d->drv && d->drv->resume) {
                    int r = d->drv->resume(d);
                    if (r < 0) {
                        klog_err("dev", "resume failed on %s (%d)", d->name, r);
                        d->fault_count++;
                        d->state = DM_DEV_FAULTED;
                        if (first_err == 0) first_err = r;
                        continue;
                    }
                }
                d->state = DM_DEV_READY;
            }
        }
    }
    return first_err;
}

void dm_report_fault(const char *name, int err)
{
    struct dm_device *d = dm_find_device(name);
    if (!d) return;
    d->fault_count++;
    d->state = DM_DEV_FAULTED;
    klog_warn("dev", "fault on %s (err=%d count=%u)", name, err, (unsigned)d->fault_count);
}

int dm_recover_device(const char *name)
{
    struct dm_device *d = dm_find_device(name);
    if (!d) return -ENOENT;
    int r = (d->drv && d->drv->reset) ? d->drv->reset(d) : 0;
    if (r == 0) d->state = DM_DEV_READY;
    return r;
}

uint32_t dm_clk_get_hz(enum dm_clk_id id)
{
    switch (id) {
    case DM_CLK_XTAL:      return CONFIG_XTAL_FREQ_HZ;
    case DM_CLK_PLL_F160M: return 160000000u;
    case DM_CLK_PLL_F240M: return 240000000u;
    case DM_CLK_APB:       return power_get_apb_hz();
    case DM_CLK_RC_FAST:   return 17500000u;
    case DM_CLK_RTC_SLOW:  return time_rtc_slow_hz();
    default:               return 0u;
    }
}

int dm_clk_enable(enum dm_clk_id id)
{
    return (unsigned)id < DM_CLK_COUNT ? 0 : -EINVAL;
}

int dm_reset_pulse(enum dm_rst_id id)
{
#ifndef HOST_TEST
    static const struct { uintptr_t reg; uint32_t bit; } tbl[DM_RST_COUNT] = {
        [DM_RST_GDMA]    = { SYSTEM_PERIP_RST_EN1_REG, SYSTEM_CLK_EN_DMA },
        [DM_RST_SPI2]    = { SYSTEM_PERIP_RST_EN0_REG, SYSTEM_CLK_EN_SPI2 },
        [DM_RST_SPI3]    = { SYSTEM_PERIP_RST_EN0_REG, SYSTEM_CLK_EN_SPI3 },
        [DM_RST_UART1]   = { SYSTEM_PERIP_RST_EN0_REG, SYSTEM_CLK_EN_UART1 },
        [DM_RST_UART2]   = { SYSTEM_PERIP_RST_EN1_REG, SYSTEM_CLK_EN_UART2 },
        [DM_RST_I2C0]    = { SYSTEM_PERIP_RST_EN0_REG, SYSTEM_CLK_EN_I2C0 },
        [DM_RST_I2C1]    = { SYSTEM_PERIP_RST_EN0_REG, SYSTEM_CLK_EN_I2C1 },
        [DM_RST_I2S0]    = { SYSTEM_PERIP_RST_EN0_REG, SYSTEM_CLK_EN_I2S0 },
        [DM_RST_I2S1]    = { SYSTEM_PERIP_RST_EN0_REG, SYSTEM_CLK_EN_I2S1 },
        [DM_RST_LCD_CAM] = { SYSTEM_PERIP_RST_EN1_REG, SYSTEM_CLK_EN_LCD_CAM },
        [DM_RST_RMT]     = { SYSTEM_PERIP_RST_EN0_REG, SYSTEM_CLK_EN_RMT },
        [DM_RST_PCNT]    = { SYSTEM_PERIP_RST_EN0_REG, SYSTEM_CLK_EN_PCNT },
        [DM_RST_LEDC]    = { SYSTEM_PERIP_RST_EN0_REG, SYSTEM_CLK_EN_LEDC },
        [DM_RST_MCPWM0]  = { SYSTEM_PERIP_RST_EN0_REG, SYSTEM_CLK_EN_PWM0 },
        [DM_RST_MCPWM1]  = { SYSTEM_PERIP_RST_EN0_REG, SYSTEM_CLK_EN_PWM1 },
        [DM_RST_SDMMC]   = { SYSTEM_PERIP_RST_EN1_REG, SYSTEM_CLK_EN_SDIO_HOST },
        [DM_RST_TWAI]    = { SYSTEM_PERIP_RST_EN0_REG, SYSTEM_CLK_EN_TWAI },
        [DM_RST_SARADC]  = { SYSTEM_PERIP_RST_EN0_REG, SYSTEM_CLK_EN_APB_SARADC },
        [DM_RST_USB_OTG] = { SYSTEM_PERIP_RST_EN0_REG, SYSTEM_CLK_EN_USB_OTG },
        [DM_RST_UHCI0]   = { SYSTEM_PERIP_RST_EN0_REG, SYSTEM_CLK_EN_UHCI0 },
        [DM_RST_AES]     = { SYSTEM_PERIP_RST_EN1_REG, SYSTEM_CLK_EN_CRYPTO_AES },
        [DM_RST_SHA]     = { SYSTEM_PERIP_RST_EN1_REG, SYSTEM_CLK_EN_CRYPTO_SHA },
        [DM_RST_RSA]     = { SYSTEM_PERIP_RST_EN1_REG, SYSTEM_CLK_EN_CRYPTO_RSA },
    };
    if ((unsigned)id >= DM_RST_COUNT) return -EINVAL;
    REG_SET_BIT(tbl[id].reg, tbl[id].bit);
    memw();
    REG_CLR_BIT(tbl[id].reg, tbl[id].bit);
    memw();
    return 0;
#else
    return (unsigned)id < DM_RST_COUNT ? 0 : -EINVAL;
#endif
}

int dm_reg_set_mv(enum dm_reg_id id, uint32_t mv)
{
    if ((unsigned)id >= DM_REG_COUNT || mv < 800u || mv > 3600u) return -EINVAL;
    reg_mv[id] = mv;
    return 0;
}

uint32_t dm_reg_get_mv(enum dm_reg_id id)
{
    return (unsigned)id < DM_REG_COUNT ? reg_mv[id] : 0u;
}

int dm_pinctrl_claim(int pin, const char *owner)
{
    if (pin < 0 || pin >= DM_MAX_PINS || !owner) return -EINVAL;
    if (gpio_pin_is_strap_reserved((unsigned)pin)) return -EBUSY;
    uint32_t f = spin_lock_irqsave(&dm_lock);
    if (pin_owners[pin] && strcmp(pin_owners[pin], owner) != 0) {
        spin_unlock_irqrestore(&dm_lock, f);
        return -EBUSY;
    }
    pin_owners[pin] = owner;
    spin_unlock_irqrestore(&dm_lock, f);
    return 0;
}

void dm_pinctrl_release(int pin, const char *owner)
{
    if (pin < 0 || pin >= DM_MAX_PINS) return;
    uint32_t f = spin_lock_irqsave(&dm_lock);
    if (!owner || (pin_owners[pin] && strcmp(pin_owners[pin], owner) == 0))
        pin_owners[pin] = NULL;
    spin_unlock_irqrestore(&dm_lock, f);
}

const char *dm_pinctrl_owner(int pin)
{
    if (pin < 0 || pin >= DM_MAX_PINS) return NULL;
    return pin_owners[pin];
}

XIP_TEXT int dm_format_devices(char *buf, size_t n)
{
    static const char *const stnames[] = { "unprobed", "deferred", "ready", "suspended", "faulted" };
    static const char *const bnames[] = { "platform", "spi", "i2c", "usb", "sdmmc", "internal" };
    int w = 0;
    for (int i = 0; i < DM_MAX_DEVS && (size_t)w < n - 1; i++) {
        const struct dm_device *d = &dm_devs[i];
        if (!d->used) continue;
        int m = snprintf(buf + w, n - (size_t)w,
            "%-8s bus=%-8s base=0x%08x irq=%2d dma=%2d st=%-9s flt=%u\n",
            d->name, bnames[d->bus % DM_BUS_COUNT], (unsigned)d->reg_base,
            (int)d->irq_num, d->dma_id == 0xff ? -1 : (int)d->dma_id,
            stnames[d->state % 5], (unsigned)d->fault_count);
        if (m > 0) w += (size_t)m >= n - (size_t)w ? (int)(n - (size_t)w) - 1 : m;
    }
    return w;
}

XIP_TEXT int dm_format_buses(char *buf, size_t n)
{
    uint32_t cnt[DM_BUS_COUNT] = {0};
    for (int i = 0; i < DM_MAX_DEVS; i++)
        if (dm_devs[i].used && dm_devs[i].bus < DM_BUS_COUNT) cnt[dm_devs[i].bus]++;
    return snprintf(buf, n, "platform=%u spi=%u i2c=%u usb=%u sdmmc=%u internal=%u\n",
                    (unsigned)cnt[0], (unsigned)cnt[1], (unsigned)cnt[2],
                    (unsigned)cnt[3], (unsigned)cnt[4], (unsigned)cnt[5]);
}

void dm_sync_stats(uint32_t *ready, uint32_t *suspended, uint32_t *faulted, uint32_t *deferred)
{
    uint32_t r = 0, s = 0, flt = 0, def = 0;
    for (int i = 0; i < DM_MAX_DEVS; i++) {
        if (!dm_devs[i].used) continue;
        if (dm_devs[i].state == DM_DEV_READY) r++;
        else if (dm_devs[i].state == DM_DEV_SUSPENDED) s++;
        else if (dm_devs[i].state == DM_DEV_FAULTED) flt++;
        else if (dm_devs[i].state == DM_DEV_DEFERRED) def++;
    }
    if (ready) *ready = r;
    if (suspended) *suspended = s;
    if (faulted) *faulted = flt;
    if (deferred) *deferred = def;
}
