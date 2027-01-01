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
extern int usb_cdc_uio_claim(bool claimed);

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
    uint32_t irq_enabled;
    struct dyad_udrv_desc udrv;
};

static struct uio_entry uio_table[] = {
    { "uio/uart0",     DR_UART0_BASE,     0x1000, 27, 0,               UIO_F_UART0,     NULL },
    { "uio/usb_sjtag", DR_USB_SJTAG_BASE, 0x1000, ETS_USB_SJTAG_SOURCE, 0,               UIO_F_USB_SJTAG, NULL },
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

/* IRQ actions retain their runtime across claims. Allocate only for devices using IRQs. */
static struct uio_rt *g_uio_rt[ARRAY_SIZE(uio_table)];
static spinlock_t uio_lock = SPINLOCK_INIT;

static const struct dev_ops uio_ops;

static int uio_index_of(const struct uio_entry *e)
{
    if (!e || e < uio_table || e >= uio_table + ARRAY_SIZE(uio_table))
        return -1;
    return (int)(e - uio_table);
}

static int uio_ensure_rt(int idx, struct vfs_file *owner, struct uio_rt **out)
{
    uint32_t irq = spin_lock_irqsave(&uio_lock);
    if (uio_table[idx].owner != owner) { spin_unlock_irqrestore(&uio_lock, irq); return -EPERM; }
    struct uio_rt *rt = g_uio_rt[idx];
    spin_unlock_irqrestore(&uio_lock, irq);
    if (!rt) {
        struct uio_rt *fresh = kzalloc(sizeof(*fresh), MEM_INTERNAL);
        if (!fresh) return -ENOMEM;
        wq_init(&fresh->wq);
        irq = spin_lock_irqsave(&uio_lock);
        if (uio_table[idx].owner == owner) {
            if (!g_uio_rt[idx]) __atomic_store_n(&g_uio_rt[idx], fresh, __ATOMIC_RELEASE);
            rt = g_uio_rt[idx];
        }
        spin_unlock_irqrestore(&uio_lock, irq);
        if (rt != fresh) kfree(fresh);
        if (!rt) return -EPERM;
    }
    *out = rt;
    return 0;
}

/* Kept in .iram1.text so interrupt handling stays flash-cache-independent. */
static void __attribute__((section(".iram1.text"))) uio_isr(void *arg)
{
    const struct uio_entry *e = (const struct uio_entry *)arg;
    if (!e) return;
    int idx = (int)(e - uio_table);
    if (idx < 0 || (size_t)idx >= ARRAY_SIZE(uio_table)) return;
    struct uio_rt *rt = __atomic_load_n(&g_uio_rt[idx], __ATOMIC_ACQUIRE);
    if (!rt) return;
    if (!__atomic_exchange_n(&rt->irq_enabled, 0u, __ATOMIC_ACQ_REL)) return;
    /* Deassert the timer before disconnecting it from the shared CPU line. */
    if (e->base == DR_SYSTIMER_BASE) {
        REG_WRITE(SYSTIMER_INT_CLR_REG, BIT(0));
        memw();
    }
    irq_set_source_mask(cpu_id(), e->irq_src, false);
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

/* Called with uio_lock held, after confirming the owner. */
static void uio_register_irq(struct uio_rt *rt, const struct uio_entry *e, int idx)
{
    if (!rt->udrv.registered) {
        struct proc *p = proc_current();
        (void)udrv_register(&rt->udrv, (uint16_t)idx, e->irq_src, p ? p->pid : 0);
    }
}

static XIP_TEXT void uio_release_hw(struct uio_entry *e)
{
    int idx = uio_index_of(e);
    if (idx >= 0 && g_uio_rt[idx]) {
        struct uio_rt *rt = g_uio_rt[idx];
        if (rt->udrv.registered) (void)udrv_unregister(&rt->udrv);
        if (uio_has_irq(e) && rt->irq_attached)
            irq_set_source_mask(0, e->irq_src, false);
        if (e->flags & UIO_F_USB_SJTAG) rt->irq_attached = 0;
        __atomic_store_n(&rt->irq_enabled, 0u, __ATOMIC_RELEASE);
        wq_wake_all(&rt->wq);
    }
    if (e->flags & UIO_F_UART0) uart0_uio_claim(false);
    if (e->flags & UIO_F_USB_SJTAG) (void)usb_cdc_uio_claim(false);
    if (e->flags & UIO_F_PM) pm_runtime_put(e->pm_unit);
}

static XIP_TEXT int uio_wait_file(struct vfs_file *f, uint32_t timeout_ms)
{
    if (!f || !f->device || f->device->ops != &uio_ops) return -ENODEV;
    struct uio_entry *e = (struct uio_entry *)f->device->priv;
    int idx = uio_index_of(e);
    if (idx < 0) return -ENODEV;
    if (!uio_has_irq(e)) return -EOPNOTSUPP;
    struct uio_rt *rt;
    int wr = uio_ensure_rt(idx, f, &rt);
    if (wr < 0) return wr;
    uint32_t irq = spin_lock_irqsave(&uio_lock);
    if (e->owner != f) { spin_unlock_irqrestore(&uio_lock, irq); return -EPERM; }
    uio_register_irq(rt, e, idx);
    /* Serialize the count check with ISR wakeup and the owner release path. */
    spin_lock(&rt->wq.lock);
    uint32_t cur = __atomic_load_n(&rt->irq_count, __ATOMIC_ACQUIRE);
    if (cur == rt->irq_seen) {
        ktime_t to_us = timeout_ms ? (ktime_t)timeout_ms * 1000 : 5000000;
        spin_unlock(&uio_lock);
        wr = wq_wait_interruptible_locked(&rt->wq, to_us, irq);
        irq = spin_lock_irqsave(&uio_lock);
        if (e->owner != f) { spin_unlock_irqrestore(&uio_lock, irq); return -ENODEV; }
        cur = __atomic_load_n(&rt->irq_count, __ATOMIC_ACQUIRE);
    } else {
        spin_unlock(&rt->wq.lock);
    }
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
        uint32_t irq = spin_lock_irqsave(&uio_lock);
        if (e->owner && e->owner != f) {
            spin_unlock_irqrestore(&uio_lock, irq);
            return -EBUSY;
        }
        if (!e->owner) {
            if (e->flags & UIO_F_PM) {
                int pr = pm_runtime_get(e->pm_unit);
                if (pr < 0) {
                    spin_unlock_irqrestore(&uio_lock, irq);
                    return pr;
                }
            }
            if (e->flags & UIO_F_UART0) uart0_uio_claim(true);
            if (e->flags & UIO_F_USB_SJTAG) {
                int cr = usb_cdc_uio_claim(true);
                if (cr < 0) { spin_unlock_irqrestore(&uio_lock, irq); return cr; }
            }
            int idx = uio_index_of(e);
            if (idx >= 0 && g_uio_rt[idx])
                g_uio_rt[idx]->irq_seen = __atomic_load_n(&g_uio_rt[idx]->irq_count, __ATOMIC_ACQUIRE);
            e->owner = f;
        }
        spin_unlock_irqrestore(&uio_lock, irq);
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
        uio_release_hw(e);
        e->owner = NULL;
        spin_unlock_irqrestore(&uio_lock, irq);
        return 0;
    }
    case DYAD_UIO_IRQ_ENABLE: {
        if (!arg) return -EINVAL;
        if (!uio_has_irq(e)) return -EOPNOTSUPP;
        uint32_t en = *(const uint32_t *)arg;
        int idx = uio_index_of(e);
        if (idx < 0) return -ENODEV;
        struct uio_rt *rt;
        int rc = uio_ensure_rt(idx, f, &rt);
        if (rc < 0) return rc;
        uint32_t irq = spin_lock_irqsave(&uio_lock);
        if (e->owner != f) { spin_unlock_irqrestore(&uio_lock, irq); return -EPERM; }
        if ((en & 1u) && !rt->irq_attached) {
            int line = (e->flags & UIO_F_USB_SJTAG) ? CPU_INT_USB : CPU_INT_PERIPH_HI;
            int ar = irq_attach_ex(0, e->irq_src, line, e->name, uio_isr, NULL, e);
            if (ar < 0) {
                spin_unlock_irqrestore(&uio_lock, irq);
                return ar;
            }
            rt->irq_attached = 1u;
        }
        if (en & 1u) uio_register_irq(rt, e, idx);
        __atomic_store_n(&rt->irq_enabled, en & 1u, __ATOMIC_RELEASE);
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
    uint32_t irq = spin_lock_irqsave(&uio_lock);
    if (e->owner == f) {
        uio_release_hw(e);
        e->owner = NULL;
    }
    spin_unlock_irqrestore(&uio_lock, irq);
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
