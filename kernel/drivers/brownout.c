/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <dyad/kernel.h>
#include <dyad/dev.h>
#include <dyad/power.h>
#include "../arch/xtensa/regs.h"

extern uint32_t rtc_get_reset_reason(int cpu);

#define RTC_CNTL_BROWN_OUT_REG (DR_RTCCNTL_BASE + 0x00e8u)

static ssize_t power_read(void *priv, struct vfs_file *f, void *buf, size_t n)
{
    (void)priv;
    if (!buf || !n) return -EINVAL;
    if (f->pos > 0) return 0;
    uint32_t bod = REG_READ(RTC_CNTL_BROWN_OUT_REG);
    int len = snprintf(buf, n,
        "mhz=%u\ngov=%d\ncstate=%u\nreset_reason=%u\nbrownout_ena=%u\n",
        (unsigned)power_get_cpu_mhz(), power_get_governor(),
        (unsigned)power_last_cstate(), (unsigned)rtc_get_reset_reason(0),
        (unsigned)((bod >> 30) & 1u));
    if (len < 0) return len;
    len = (int)MIN((size_t)len, n ? n - 1 : 0);
    f->pos += len;
    return len;
}

static const struct dev_ops power_ops = { .read = power_read };

static int power_dev_init(void)
{
    REG_SET_BIT(RTC_CNTL_BROWN_OUT_REG, BIT(30) | BIT(26));
    return dev_register("power", &power_ops, NULL, DEV_F_LOCAL_ONLY);
}
driver_initcall(power_dev_init);
