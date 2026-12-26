/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <dyad/kernel.h>
#include <dyad/dev.h>
#include <dyad/gdma.h>
#include <dyad/power.h>
#include <dyad/sync.h>
#include "../arch/xtensa/regs.h"

static int uhci_uart_idx = -1;
static bool uhci_active;
static spinlock_t uhci_lock = SPINLOCK_INIT;
static uint32_t uhci_tx_bytes = 0, uhci_rx_bytes = 0;

int uhci0_bind_uart(int uart_idx)
{
    if (uart_idx < 0 || uart_idx > 2) return -EINVAL;
    uint32_t f = spin_lock_irqsave(&uhci_lock);
    if (uhci_active) {
        spin_unlock_irqrestore(&uhci_lock, f);
        return -EBUSY;
    }
    if (uhci_uart_idx == uart_idx) {
        spin_unlock_irqrestore(&uhci_lock, f);
        return 0;
    }
    REG_SET_BIT(SYSTEM_PERIP_CLK_EN0_REG, SYSTEM_CLK_EN_UHCI0);
    REG_SET_BIT(SYSTEM_PERIP_RST_EN0_REG, SYSTEM_CLK_EN_UHCI0);
    memw();
    REG_CLR_BIT(SYSTEM_PERIP_RST_EN0_REG, SYSTEM_CLK_EN_UHCI0);
    memw();
    uint32_t c0 = BIT(2u + (uint32_t)uart_idx); /* UART0_CE=BIT(2), UART1_CE=BIT(3), UART2_CE=BIT(4) */
    REG_WRITE(UHCI_CONF0_REG, c0 | BIT(11));    /* UHCI_CLK_EN=BIT(11) */
    REG_WRITE(UHCI_CONF1_REG, 0);             /* No software start or framing checks. */
    REG_WRITE(UHCI_INT_CLR_REG, 0xffffffffu);
    uhci_uart_idx = uart_idx;
    spin_unlock_irqrestore(&uhci_lock, f);
    return 0;
}

static XIP_TEXT int uhci_transfer(int uart_idx, void *buf, size_t len, bool rx)
{
    if (!buf || !len) return -EINVAL;
    if (len > GDMA_BOUNCE_MAX) return -EOPNOTSUPP;
    uint32_t f = spin_lock_irqsave(&uhci_lock);
    int rc = uhci_uart_idx != uart_idx ? -ENODEV : uhci_active ? -EBUSY : 0;
    if (rc == 0) uhci_active = true;
    spin_unlock_irqrestore(&uhci_lock, f);
    if (rc < 0) return rc;

    uint8_t *bounce = gdma_alloc_bounce(ALIGN_UP(len, 4u));
    int ch = bounce ? (rx ? gdma_alloc_rx() : gdma_alloc_tx()) : -ENOMEM;
    rc = ch;
    if (ch >= 0) {
        if (rx) {
            REG_WRITE(UHCI_PKT_THRES_REG, (uint32_t)len);
            REG_SET_BIT(UHCI_CONF0_REG, BIT(9)); /* LEN_EOF_EN */
            rc = gdma_periph_start(ch, GDMA_PERI_UHCI0, bounce, len, NULL, 0);
        } else {
            memcpy(bounce, buf, len);
            rc = gdma_periph_start(ch, GDMA_PERI_UHCI0, NULL, 0, bounce, len);
        }
        if (rc == 0) rc = gdma_periph_wait(ch, rx, !rx);
        if (rx) {
            REG_CLR_BIT(UHCI_CONF0_REG, BIT(9));
            if (rc == 0) memcpy(buf, bounce, len);
            gdma_free_rx(ch);
        } else {
            gdma_free_tx(ch);
        }
    }
    gdma_free_bounce(bounce);
    f = spin_lock_irqsave(&uhci_lock);
    if (rc == 0) {
        if (rx) uhci_rx_bytes += (uint32_t)len;
        else uhci_tx_bytes += (uint32_t)len;
    }
    uhci_active = false;
    spin_unlock_irqrestore(&uhci_lock, f);
    return rc == 0 ? (int)len : rc;
}

int uhci0_tx(int uart_idx, const void *buf, size_t len)
{
    return uhci_transfer(uart_idx, (void *)buf, len, false);
}

int uhci0_rx(int uart_idx, void *buf, size_t len)
{
    return uhci_transfer(uart_idx, buf, len, true);
}

static ssize_t uhci_read(void *priv, struct vfs_file *f, void *buf, size_t n)
{
    (void)priv;
    if (!buf || f->pos > 0) return 0;
    uint32_t fl = spin_lock_irqsave(&uhci_lock);
    int uidx = uhci_uart_idx;
    uint32_t txb = uhci_tx_bytes, rxb = uhci_rx_bytes;
    spin_unlock_irqrestore(&uhci_lock, fl);
    int len = snprintf(buf, n, "uart=%d tx_bytes=%u rx_bytes=%u\n",
                       uidx, (unsigned)txb, (unsigned)rxb);
    if (len < 0) return 0;
    len = (int)MIN((size_t)len, n ? n - 1 : 0);
    f->pos += len;
    return len;
}

static const struct dev_ops uhci_ops = { .read = uhci_read };
static int uhci_dev_init(void) { return dev_register("uhci0", &uhci_ops, NULL, DEV_F_LOCAL_ONLY); }
driver_initcall(uhci_dev_init);
