/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <dyad/kernel.h>
#include <dyad/dev.h>
#include <dyad/devmodel.h>
#include <dyad/irq.h>
#include <dyad/power.h>
#include <dyad/mm.h>
#include <dyad/sync.h>
#include <dyad/vfs.h>
#include <dyad/proc.h>
#include <dyad/cap_sys_rt.h>
#include <uapi/dyad/ioctl.h>
#include "../arch/xtensa/regs.h"

extern void uart0_uio_claim(bool claimed);
extern void usb_cdc_uio_claim(bool claimed);

#define UIO_F_UART0     BIT(0)
#define UIO_F_USB_SJTAG BIT(1)
#define UIO_F_PM        BIT(2)
#define UIO_F_RADIO     BIT(3)

struct uio_entry {
    const char *name;
    uint32_t base;
    uint32_t size;
    uint16_t irq_src;
    uint8_t  pm_unit;
    uint8_t  flags;
    struct vfs_file *owner;
};

struct uio_rt {
    struct wait_queue wq;
    volatile uint32_t irq_count;
    uint32_t irq_seen;
    uint8_t  irq_attached;
    uint8_t  irq_enabled;
    uint8_t  _pad[2];
    struct dyad_udrv_desc udrv;
};

static struct uio_entry uio_table[] = {
    { "uio/uart0",     DR_UART0_BASE,     0x1000, 27, 0,               UIO_F_UART0,     NULL },
    { "uio/usb_sjtag", DR_USB_SJTAG_BASE, 0x1000, 96, 0,               UIO_F_USB_SJTAG, NULL },
    { "uio/rmt",       DR_RMT_BASE,       0x1000, 40, DYAD_PM_RMT,     UIO_F_PM,        NULL },
    { "uio/i2s0",      DR_I2S0_BASE,      0x1000, 25, DYAD_PM_I2S0,    UIO_F_PM,        NULL },
    { "uio/i2s1",      DR_I2S1_BASE,      0x1000, 26, DYAD_PM_I2S1,    UIO_F_PM,        NULL },
    { "uio/ledc",      DR_LEDC_BASE,      0x1000, 35, DYAD_PM_LEDC,    UIO_F_PM,        NULL },
    { "uio/pcnt",      DR_PCNT_BASE,      0x1000, 41, DYAD_PM_PCNT,    UIO_F_PM,        NULL },
    { "uio/twai",      DR_TWAI_BASE,      0x1000, 37, DYAD_PM_TWAI,    UIO_F_PM,        NULL },
    { "uio/gdma",      DR_GDMA_BASE,      0x1000, 66, DYAD_PM_GDMA,    UIO_F_PM,        NULL },
    { "uio/lcd_cam",   DR_LCD_CAM_BASE,   0x1000, 24, DYAD_PM_LCD_CAM, UIO_F_PM,        NULL },
    { "uio/sdmmc",     DR_SDMMC_BASE,     0x1000, 30, DYAD_PM_SDMMC,   UIO_F_PM,        NULL },
    { "uio/i2c0",      DR_I2C0_BASE,      0x1000, 42, DYAD_PM_I2C0,    UIO_F_PM,        NULL },
    { "uio/i2c1",      DR_I2C1_BASE,      0x1000, 43, DYAD_PM_I2C1,    UIO_F_PM,        NULL },
    { "uio/uart1",     DR_UART1_BASE,     0x1000, 28, DYAD_PM_UART1,   UIO_F_PM,        NULL },
    { "uio/uart2",     DR_UART2_BASE,     0x1000, 29, DYAD_PM_UART2,   UIO_F_PM,        NULL },
    { "uio/systimer",  DR_SYSTIMER_BASE,  0x1000, 57, 0,               0,               NULL },
    { "uio/wifi_mac",  0x60033000u,       0x4000, 0,  0,               UIO_F_RADIO,     NULL },
    { "uio/bt_bb",     0x60011000u,       0x2000, 5,  0,               UIO_F_RADIO,     NULL },
};

static struct uio_rt *g_uio_rt = NULL; /* lazy allocation (4 B BSS) */
static spinlock_t uio_lock = SPINLOCK_INIT;

static const struct dev_ops uio_ops;

static int uio_index_of(const struct uio_entry *e)
{
    if (!e || e < uio_table || e >= uio_table + ARRAY_SIZE(uio_table))
        return -1;
    return (int)(e - uio_table);
}

static struct uio_rt *uio_ensure_rt(void)
{
    if (g_uio_rt) return g_uio_rt;
    struct uio_rt *arr = kzalloc(sizeof(*arr) * ARRAY_SIZE(uio_table), MEM_INTERNAL);
    if (!arr) return NULL;
    for (size_t i = 0; i < ARRAY_SIZE(uio_table); i++)
        wq_init(&arr[i].wq);
    uint32_t irq = spin_lock_irqsave(&uio_lock);
    if (!g_uio_rt) g_uio_rt = arr;
    else kfree(arr);
    struct uio_rt *ret = g_uio_rt;
    spin_unlock_irqrestore(&uio_lock, irq);
    return ret;
}

/* Kept in .iram1.text so interrupt handling stays flash-cache-independent. */
static void __attribute__((section(".iram1.text"))) uio_isr(void *arg)
{
    const struct uio_entry *e = (const struct uio_entry *)arg;
    struct uio_rt *arr = g_uio_rt;
    if (!e || !arr) return;
    int idx = (int)(e - uio_table);
    if (idx < 0 || (size_t)idx >= ARRAY_SIZE(uio_table)) return;
    struct uio_rt *rt = &arr[idx];
    irq_set_source_mask(cpu_id(), e->irq_src, false);
    rt->irq_enabled = 0u;
    (void)__sync_add_and_fetch(&rt->irq_count, 1u);
    wq_wake_all(&rt->wq);
}

static int uio_pm_to_rst(uint8_t pm_unit)
{
    switch (pm_unit) {
    case DYAD_PM_RMT:     return DM_RST_RMT;
    case DYAD_PM_I2S0:    return DM_RST_I2S0;
    case DYAD_PM_I2S1:    return DM_RST_I2S1;
    case DYAD_PM_LEDC:    return DM_RST_LEDC;
    case DYAD_PM_PCNT:    return DM_RST_PCNT;
    case DYAD_PM_TWAI:    return DM_RST_TWAI;
    case DYAD_PM_GDMA:    return DM_RST_GDMA;
    case DYAD_PM_LCD_CAM: return DM_RST_LCD_CAM;
    case DYAD_PM_SDMMC:   return DM_RST_SDMMC;
    case DYAD_PM_I2C0:    return DM_RST_I2C0;
    case DYAD_PM_I2C1:    return DM_RST_I2C1;
    case DYAD_PM_UART1:   return DM_RST_UART1;
    case DYAD_PM_UART2:   return DM_RST_UART2;
    default:              return -1;
    }
}

static bool uio_radio_powered(void)
{
    return !(REG_READ(RTC_CNTL_DIG_PWC_REG) & BIT(17)) &&
           !(REG_READ(RTC_CNTL_DIG_ISO_REG) & BIT(28));
}

static bool uio_has_irq(const struct uio_entry *e)
{
    return e && (e->irq_src != 0xffu) && (e->irq_src > 0u || (e->flags & UIO_F_RADIO));
}

static XIP_TEXT void uio_release_hw(struct uio_entry *e)
{
    int idx = uio_index_of(e);
    if (idx >= 0 && g_uio_rt) {
        struct uio_rt *rt = &g_uio_rt[idx];
        if (uio_has_irq(e) && rt->irq_attached)
            irq_set_source_mask(0, e->irq_src, false);
        rt->irq_enabled = 0u;
        wq_wake_all(&rt->wq);
    }
    if (e->flags & UIO_F_UART0) uart0_uio_claim(false);
    if (e->flags & UIO_F_USB_SJTAG) usb_cdc_uio_claim(false);
    if (e->flags & UIO_F_PM) pm_runtime_put(e->pm_unit);
}

static XIP_TEXT int uio_wait_file(struct vfs_file *f, uint32_t timeout_ms)
{
    if (!f || !f->device || f->device->ops != &uio_ops) return -ENODEV;
    struct uio_entry *e = (struct uio_entry *)f->device->priv;
    int idx = uio_index_of(e);
    if (idx < 0) return -ENODEV;
    struct uio_rt *arr = uio_ensure_rt();
    if (!arr) return -ENOMEM;
    struct uio_rt *rt = &arr[idx];

    uint32_t irq = spin_lock_irqsave(&uio_lock);
    if (e->owner != f) { spin_unlock_irqrestore(&uio_lock, irq); return -EPERM; }
    uint32_t cur = rt->irq_count;
    if (cur != rt->irq_seen) {
        uint32_t delta = cur - rt->irq_seen;
        rt->irq_seen = cur;
        spin_unlock_irqrestore(&uio_lock, irq);
        return (int)delta;
    }
    spin_unlock_irqrestore(&uio_lock, irq);

    ktime_t to_us = (timeout_ms == 0u) ? 5000000LL : ((ktime_t)timeout_ms * 1000LL);
    int wr = wq_wait_interruptible(&rt->wq, to_us);
    irq = spin_lock_irqsave(&uio_lock);
    if (e->owner != f) { spin_unlock_irqrestore(&uio_lock, irq); return -ENODEV; }
    cur = rt->irq_count;
    if (cur != rt->irq_seen) {
        uint32_t delta = cur - rt->irq_seen;
        rt->irq_seen = cur;
        if (rt->udrv.registered) {
            (void)udrv_irq_deliver(&rt->udrv);
            (void)udrv_irq_ack(&rt->udrv);
        }
        spin_unlock_irqrestore(&uio_lock, irq);
        return (int)delta;
    }
    spin_unlock_irqrestore(&uio_lock, irq);
    return (wr < 0) ? wr : -ETIMEDOUT;
}

int XIP_TEXT uio_wait_fd(int fd, uint32_t timeout_ms)
{
    struct vfs_file *f = vfs_get_file(fd);
    int r = uio_wait_file(f, timeout_ms);
    vfs_put_file(f);
    return r;
}

static XIP_TEXT int uio_ioctl(void *priv, struct vfs_file *f, uint32_t cmd, void *arg)
{
    struct uio_entry *e = priv;
    if (!e) return -ENODEV;
    switch (cmd) {
    case DYAD_UIO_CLAIM: {
        if (!arg) return -EINVAL;
        bool newly_claimed = false;
        uint32_t irq = spin_lock_irqsave(&uio_lock);
        if (!e->owner) { e->owner = f; newly_claimed = true; }
        else if (e->owner != f) { spin_unlock_irqrestore(&uio_lock, irq); return -EBUSY; }
        spin_unlock_irqrestore(&uio_lock, irq);
        if (newly_claimed) {
            int idx = uio_index_of(e);
            if (g_uio_rt && idx >= 0)
                g_uio_rt[idx].irq_seen = g_uio_rt[idx].irq_count;
            if (e->flags & UIO_F_PM) {
                int pr = pm_runtime_get(e->pm_unit);
                if (pr < 0) {
                    uint32_t irq2 = spin_lock_irqsave(&uio_lock);
                    e->owner = NULL;
                    spin_unlock_irqrestore(&uio_lock, irq2);
                    return pr;
                }
            }
            if (e->flags & UIO_F_UART0) uart0_uio_claim(true);
            if (e->flags & UIO_F_USB_SJTAG) usb_cdc_uio_claim(true);
            struct uio_rt *rt_c = uio_ensure_rt();
            if (rt_c && idx >= 0) {
                struct proc *cp = proc_current();
                (void)udrv_register(&rt_c[idx].udrv, (uint16_t)idx, e->irq_src, cp ? cp->pid : 0);
            }
        }
        struct dyad_uio_info *info = arg;
        memset(info, 0, sizeof(*info));
        info->base = e->base;
        info->size = e->size;
        info->irq_source[0] = e->irq_src;
        info->nirq = uio_has_irq(e) ? 1u : 0u;
        info->node = 0;
        return 0;
    }
    case DYAD_UIO_RELEASE: {
        uint32_t irq = spin_lock_irqsave(&uio_lock);
        if (e->owner != f) { spin_unlock_irqrestore(&uio_lock, irq); return -EPERM; }
        e->owner = NULL;
        spin_unlock_irqrestore(&uio_lock, irq);
        int idx = uio_index_of(e);
        if (idx >= 0 && g_uio_rt && g_uio_rt[idx].udrv.registered)
            (void)udrv_unregister(&g_uio_rt[idx].udrv);
        uio_release_hw(e);
        return 0;
    }
    case DYAD_UIO_IRQ_ENABLE: {
        if (!arg) return -EINVAL;
        if (!uio_has_irq(e)) return -EOPNOTSUPP;
        uint32_t en = *(const uint32_t *)arg;
        struct uio_rt *arr = uio_ensure_rt();
        if (!arr) return -ENOMEM;
        int idx = uio_index_of(e);
        if (idx < 0) return -ENODEV;
        struct uio_rt *rt = &arr[idx];
        uint32_t irq = spin_lock_irqsave(&uio_lock);
        if (e->owner != f) { spin_unlock_irqrestore(&uio_lock, irq); return -EPERM; }
        bool attach_now = ((en & 1u) != 0u) && !rt->irq_attached;
        if (attach_now) rt->irq_attached = 1u; /* reserve under lock */
        spin_unlock_irqrestore(&uio_lock, irq);
        if (attach_now) {
            int ar = irq_attach_ex(0, e->irq_src, CPU_INT_PERIPH_HI, e->name, uio_isr, NULL, e);
            if (ar < 0) {
                irq = spin_lock_irqsave(&uio_lock);
                rt->irq_attached = 0u;
                spin_unlock_irqrestore(&uio_lock, irq);
                return ar;
            }
        }
        irq = spin_lock_irqsave(&uio_lock);
        if (e->owner != f) { spin_unlock_irqrestore(&uio_lock, irq); return -EPERM; }
        rt->irq_enabled = (en & 1u) ? 1u : 0u;
        irq_set_source_mask(0, e->irq_src, (en & 1u) != 0u);
        spin_unlock_irqrestore(&uio_lock, irq);
        return 0;
    }
    case DYAD_UIO_REG_READ: {
        struct dyad_uio_reg *r = arg;
        if (!r || (r->offset & 3u) || r->offset > e->size - 4u) return -EINVAL;
        uint32_t irq = spin_lock_irqsave(&uio_lock);
        if (e->owner != f) { spin_unlock_irqrestore(&uio_lock, irq); return -EPERM; }
        if ((e->flags & UIO_F_RADIO) && !uio_radio_powered()) {
            spin_unlock_irqrestore(&uio_lock, irq);
            return -EIO;
        }
        r->value = REG_READ(e->base + r->offset);
        spin_unlock_irqrestore(&uio_lock, irq);
        return 0;
    }
    case DYAD_UIO_REG_WRITE: {
        struct dyad_uio_reg *r = arg;
        if (!r || (r->offset & 3u) || r->offset > e->size - 4u) return -EINVAL;
        uint32_t irq = spin_lock_irqsave(&uio_lock);
        if (e->owner != f) { spin_unlock_irqrestore(&uio_lock, irq); return -EPERM; }
        if ((e->flags & UIO_F_RADIO) && !uio_radio_powered()) {
            spin_unlock_irqrestore(&uio_lock, irq);
            return -EIO;
        }
        extern int reg_rule_check_write(const void *rule, uint32_t offset, uint32_t val, uint32_t *masked_out);
        extern uint32_t reg_atomic_rmw(volatile uint32_t *reg, uint32_t mask, uint32_t val);
        /* Kernel policy controls the writable window; caller mask only selects RMW bits. */
        struct { uint32_t base, size, wmask, se; } rule = { e->base, e->size, 0xffffffffu, 0u };
        uint32_t eff_val = r->mask ? (r->value & r->mask) : r->value;
        uint32_t masked = eff_val;
        if (reg_rule_check_write(&rule, r->offset, eff_val, &masked) < 0) {
            spin_unlock_irqrestore(&uio_lock, irq);
            return -EPERM;
        }
        if (r->mask) {
            (void)reg_atomic_rmw((volatile uint32_t *)(uintptr_t)(e->base + r->offset), r->mask, masked);
        } else {
            REG_WRITE(e->base + r->offset, masked);
        }
        spin_unlock_irqrestore(&uio_lock, irq);
        return 0;
    }
    case DYAD_UIO_RESET: {
        uint32_t irq = spin_lock_irqsave(&uio_lock);
        if (e->owner != f) { spin_unlock_irqrestore(&uio_lock, irq); return -EPERM; }
        if (e->flags & UIO_F_UART0) {
            REG_SET_BIT(SYSTEM_PERIP_RST_EN0_REG, SYSTEM_CLK_EN_UART0);
            memw();
            REG_CLR_BIT(SYSTEM_PERIP_RST_EN0_REG, SYSTEM_CLK_EN_UART0);
            memw();
            spin_unlock_irqrestore(&uio_lock, irq);
            return 0;
        }
        if (e->flags & UIO_F_USB_SJTAG) {
            REG_SET_BIT(SYSTEM_PERIP_RST_EN1_REG, SYSTEM_CLK_EN_USB_DEVICE);
            memw();
            REG_CLR_BIT(SYSTEM_PERIP_RST_EN1_REG, SYSTEM_CLK_EN_USB_DEVICE);
            memw();
            spin_unlock_irqrestore(&uio_lock, irq);
            return 0;
        }
        if (e->flags & UIO_F_PM) {
            int rst = uio_pm_to_rst(e->pm_unit);
            spin_unlock_irqrestore(&uio_lock, irq);
            return (rst >= 0) ? dm_reset_pulse((enum dm_rst_id)rst) : -EOPNOTSUPP;
        }
        spin_unlock_irqrestore(&uio_lock, irq);
        return -EOPNOTSUPP;
    }
    default:
        return -ENOTTY;
    }
}

static XIP_TEXT int uio_close(void *priv, struct vfs_file *f)
{
    struct uio_entry *e = priv;
    bool rel = false;
    uint32_t irq = spin_lock_irqsave(&uio_lock);
    if (e->owner == f) { e->owner = NULL; rel = true; }
    spin_unlock_irqrestore(&uio_lock, irq);
    if (rel) {
        int idx = uio_index_of(e);
        if (idx >= 0 && g_uio_rt && g_uio_rt[idx].udrv.registered)
            (void)udrv_unregister(&g_uio_rt[idx].udrv);
        uio_release_hw(e);
    }
    return 0;
}

static const struct dev_ops uio_ops = { .close = uio_close, .ioctl = uio_ioctl };

static int uio_dev_init(void)
{
    for (size_t i = 0; i < ARRAY_SIZE(uio_table); i++)
        dev_register(uio_table[i].name, &uio_ops, &uio_table[i], 0);
    return 0;
}
driver_initcall(uio_dev_init);
