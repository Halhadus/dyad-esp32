/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <dyad/kernel.h>
#include <dyad/host.h>
#include <dyad/dev.h>
#include <dyad/sync.h>
#include <dyad/time.h>
#include <dyad/power.h>
#include <dyad/irq.h>
#include <uapi/dyad/ioctl.h>
#include "../arch/xtensa/regs.h"
#include "usb/otg.h"

static spinlock_t usb_cdc_lock = SPINLOCK_INIT;
static uint32_t last_sof_num;
static ktime_t last_sof_us;
static bool sof_seen;
static uint32_t tty_open_refs;
static bool tty_raw;
static bool usb_uio_claimed, usb_tx_busy, usb_tx_cancelled, usb_irq_ready;
static bool usb_cdc_enabled = true, usb_driver_ready;
#define USB_RX_RING_SIZE 2048u
#define USB_RX_RING_MASK (USB_RX_RING_SIZE - 1u)
#define USB_PACKET_SIZE 64u
STATIC_ASSERT((USB_RX_RING_SIZE & USB_RX_RING_MASK) == 0 && USB_RX_RING_SIZE >= HOST_FRAME_MAX,
              "USB RX ring must fit a host frame");
static uint8_t usb_rx_ring[USB_RX_RING_SIZE];
static uint32_t usb_rx_head, usb_rx_tail;

static struct dyad_usb_state usb_st = {
    .mode = DYAD_USB_MODE_CDC,
    .host_connected = 0,
    .suspended = 0,
    .vbus_present = 0,
};

static bool usb_sof_poll_locked(void)
{
    uint32_t fn = REG_READ(USB_SJTAG_FRAM_NUM_REG) & 0x7ffu;
    ktime_t now = ktime_get_us();
    if (!sof_seen) {
        last_sof_num = fn;
        sof_seen = true;
        return usb_st.host_connected != 0;
    }
    if (fn != last_sof_num) {
        last_sof_num = fn;
        last_sof_us = now;
        usb_st.host_connected = 1;
        usb_st.vbus_present = 1;
        return true;
    }
    if (last_sof_us && now - last_sof_us < 15000) {
        return true;
    }
    if (last_sof_us && now - last_sof_us >= 15000) {
        usb_st.host_connected = 0;
    }
    return false;
}

bool usb_host_present(void)
{
    struct dyad_usb_state ost;
    if (usb_otg_active()) {
        return usb_otg_state(&ost) && (ost.host_connected || ost.vbus_present);
    }
    uint32_t f = spin_lock_irqsave(&usb_cdc_lock);
    bool connected = usb_sof_poll_locked();
    spin_unlock_irqrestore(&usb_cdc_lock, f);
    return connected;
}

bool usb_cdc_is_app_owned(void)
{
    return tty_open_refs > 0 || usb_uio_claimed;
}

bool usb_cdc_is_raw(void)
{
    return tty_raw;
}

/* The FIFO must not be drained when the software ring is full: USB then
 * backpressures the host rather than discarding input. Lock held by caller. */
static void usb_rx_fill_locked(void)
{
    unsigned space = USB_RX_RING_SIZE - (usb_rx_head - usb_rx_tail);
    unsigned n = MIN(space, USB_PACKET_SIZE), got = 0;
    while (got < n && (REG_READ(USB_SJTAG_EP1_CONF_REG) & USB_SJTAG_RX_AVAIL)) {
        usb_rx_ring[usb_rx_head++ & USB_RX_RING_MASK] = (uint8_t)REG_READ(USB_SJTAG_EP1_REG);
        got++;
    }
    if (got) {
        usb_st.host_connected = 1;
        usb_st.vbus_present = 1;
        usb_st.rx_bytes += got;
    }
    if (usb_irq_ready) {
        if (usb_rx_head - usb_rx_tail <= USB_RX_RING_SIZE - USB_PACKET_SIZE)
            REG_SET_BIT(USB_SJTAG_INT_ENA_REG, USB_SJTAG_RX_PKT_INT);
        else REG_CLR_BIT(USB_SJTAG_INT_ENA_REG, USB_SJTAG_RX_PKT_INT);
    }
}

static void usb_rx_isr(void *arg)
{
    (void)arg;
    if (!(REG_READ(USB_SJTAG_INT_ST_REG) & USB_SJTAG_RX_PKT_INT)) return;
    uint32_t f = spin_lock_irqsave(&usb_cdc_lock);
    if (usb_cdc_enabled && !usb_uio_claimed) {
        REG_WRITE(USB_SJTAG_INT_CLR_REG, USB_SJTAG_RX_PKT_INT);
        usb_rx_fill_locked();
    }
    spin_unlock_irqrestore(&usb_cdc_lock, f);
}

/* The driver and UIO reuse the same source/CPU line, never two IRQ actions. */
static void usb_rx_attach_locked(void)
{
    REG_WRITE(USB_SJTAG_INT_ENA_REG, 0);
    REG_WRITE(USB_SJTAG_INT_CLR_REG, USB_SJTAG_RX_PKT_INT);
    usb_irq_ready = irq_attach_ex(0, ETS_USB_SJTAG_SOURCE, CPU_INT_USB, "usb-sjtag", usb_rx_isr, NULL, NULL) == 0;
    if (usb_irq_ready && usb_cdc_enabled) usb_rx_fill_locked();
}

int usb_cdc_uio_claim(bool claimed)
{
    uint32_t f = spin_lock_irqsave(&usb_cdc_lock);
    if (claimed && (!usb_cdc_enabled || tty_open_refs || usb_tx_busy)) {
        spin_unlock_irqrestore(&usb_cdc_lock, f);
        return -EBUSY;
    }
    usb_uio_claimed = claimed;
    usb_rx_head = usb_rx_tail = 0;
    if (claimed) {
        REG_WRITE(USB_SJTAG_INT_ENA_REG, 0);
        irq_set_source_mask(0, ETS_USB_SJTAG_SOURCE, false);
    } else usb_rx_attach_locked();
    spin_unlock_irqrestore(&usb_cdc_lock, f);
    return 0;
}

/* Serialize PHY ownership changes with the CDC data path. */
int usb_cdc_set_enabled(bool enabled)
{
    uint32_t f = spin_lock_irqsave(&usb_cdc_lock);
    if (!enabled && usb_uio_claimed) {
        spin_unlock_irqrestore(&usb_cdc_lock, f);
        return -EBUSY;
    }
    if (usb_cdc_enabled != enabled) {
        usb_cdc_enabled = enabled;
        if (!enabled) usb_tx_cancelled = true;
        usb_rx_head = usb_rx_tail = 0;
        if (enabled) {
            REG_WRITE(USB_SJTAG_INT_CLR_REG, USB_SJTAG_RX_PKT_INT);
            usb_rx_fill_locked();
        } else REG_CLR_BIT(USB_SJTAG_INT_ENA_REG, USB_SJTAG_RX_PKT_INT);
    }
    spin_unlock_irqrestore(&usb_cdc_lock, f);
    return 0;
}

void usb_cdc_init(void)
{
    REG_SET_BIT(SYSTEM_PERIP_CLK_EN1_REG, SYSTEM_CLK_EN_USB_DEVICE);
    if (REG_READ(SYSTEM_PERIP_RST_EN1_REG) & SYSTEM_CLK_EN_USB_DEVICE)
        REG_CLR_BIT(SYSTEM_PERIP_RST_EN1_REG, SYSTEM_CLK_EN_USB_DEVICE);
    /* Ensure internal USB PHY stays attached to Serial/JTAG when OTG is inactive. */
    if (!usb_otg_active())
        REG_SET_BIT(DR_USB_SJTAG_BASE + 0x0018u, BIT(9));
    memw();
    (void)usb_host_present();
}

static uint32_t usb_ccount_now(void)
{
#ifdef __xtensa__
    uint32_t c;
    __asm__ volatile("rsr.ccount %0" : "=r"(c));
    return c;
#else
    return 0;
#endif
}

static size_t usb_cdc_tx_inner(const char *s, size_t n, uint32_t timeout_us)
{
    /* Wait in real microseconds so Full-Speed 1 ms host polling does not abort TX. */
    uint32_t mhz = power_get_cpu_mhz();
    if (!mhz) mhz = 80u;
    uint32_t start = usb_ccount_now();
    uint32_t limit = timeout_us * mhz;
    size_t sent = 0;
    while (sent < n) {
        while (!(REG_READ(USB_SJTAG_EP1_CONF_REG) & USB_SJTAG_TX_FREE)) {
            if ((uint32_t)(usb_ccount_now() - start) >= limit)
                return sent;
        }
        REG_WRITE(USB_SJTAG_EP1_REG, (uint8_t)s[sent++]);
        if (sent == n || (sent % 64u) == 0u) {
            REG_WRITE(USB_SJTAG_EP1_CONF_REG, USB_SJTAG_WR_DONE);
            start = usb_ccount_now();
        }
    }
    if (n && (n % 64u) == 0u) {
        while (!(REG_READ(USB_SJTAG_EP1_CONF_REG) & USB_SJTAG_TX_FREE)) {
            if ((uint32_t)(usb_ccount_now() - start) >= limit)
                return sent;
        }
        REG_WRITE(USB_SJTAG_EP1_CONF_REG, USB_SJTAG_WR_DONE);
    }
    return sent;
}

int usb_cdc_write(const char *s, size_t n)
{
    if (!s || !n || usb_otg_active()) return 0;
    uint32_t f = spin_lock_irqsave(&usb_cdc_lock);
    if (usb_tx_busy || usb_uio_claimed || !usb_cdc_enabled) {
        spin_unlock_irqrestore(&usb_cdc_lock, f);
        return 0;
    }
    if (!usb_driver_ready) {
        size_t sent = usb_cdc_tx_inner(s, n, 300u);
        usb_st.tx_bytes += (uint32_t)sent;
        spin_unlock_irqrestore(&usb_cdc_lock, f);
        return (int)sent;
    }
    usb_tx_busy = true;
    usb_tx_cancelled = false;
    bool sof = usb_st.host_connected != 0 || usb_sof_poll_locked();
    uint32_t tmo = usb_st.rx_bytes ? 4000u : (sof ? 2000u : 300u);
    spin_unlock_irqrestore(&usb_cdc_lock, f);

    size_t sent = 0;
    bool zlp = n % USB_PACKET_SIZE == 0;
    ktime_t deadline = ktime_deadline_us(tmo);
    while (sent < n || zlp) {
        f = spin_lock_irqsave(&usb_cdc_lock);
        if (!usb_cdc_enabled || usb_uio_claimed || usb_tx_cancelled) {
            spin_unlock_irqrestore(&usb_cdc_lock, f);
            break;
        }
        bool ready = (REG_READ(USB_SJTAG_EP1_CONF_REG) & USB_SJTAG_TX_FREE) != 0;
        if (ready) {
            if (sent < n) {
                size_t end = sent + MIN(n - sent, USB_PACKET_SIZE);
                do {
                    REG_WRITE(USB_SJTAG_EP1_REG, (uint8_t)s[sent++]);
                } while (sent < end && (REG_READ(USB_SJTAG_EP1_CONF_REG) & USB_SJTAG_TX_FREE));
            } else zlp = false;
            REG_WRITE(USB_SJTAG_EP1_CONF_REG, USB_SJTAG_WR_DONE);
        }
        spin_unlock_irqrestore(&usb_cdc_lock, f);
        if (ready) deadline = ktime_deadline_us(tmo);
        else if (ktime_get_us() >= deadline) break;
        else arch_cpu_relax();
    }
    f = spin_lock_irqsave(&usb_cdc_lock);
    usb_st.tx_bytes += (uint32_t)sent;
    usb_tx_busy = false;
    spin_unlock_irqrestore(&usb_cdc_lock, f);
    return (int)sent;
}

int usb_cdc_write_bytes(const char *s, size_t n, bool raw)
{
    if (!s || !n || usb_otg_active()) return 0;
    if (raw) return usb_cdc_write(s, n);
    size_t i = 0;
    int total = 0;
    while (i < n) {
        size_t st = i;
        while (i < n && s[i] != '\n') i++;
        if (i > st) {
            int w = usb_cdc_write(s + st, i - st);
            if (w <= 0) break;
            total += w;
            if ((size_t)w < i - st) break;
        }
        if (i < n && s[i] == '\n') {
            if (i == 0 || s[i - 1] != '\r') {
                if (usb_cdc_write("\r\n", 2) < 2) break;
            } else {
                if (usb_cdc_write("\n", 1) < 1) break;
            }
            total++;
            i++;
        }
    }
    return total;
}

int usb_cdc_write_polled(const char *s, size_t n)
{
    if (!s || !n || usb_otg_active()) return 0;
    size_t i = 0;
    int total = 0;
    while (i < n) {
        size_t st = i;
        while (i < n && s[i] != '\n') i++;
        if (i > st) {
            size_t w = usb_cdc_tx_inner(s + st, i - st, 4000u);
            total += (int)w;
            if (w < i - st) break;
        }
        if (i < n && s[i] == '\n') {
            if (i == 0 || s[i - 1] != '\r') {
                if (usb_cdc_tx_inner("\r\n", 2, 4000u) < 2) break;
            } else {
                if (usb_cdc_tx_inner("\n", 1, 4000u) < 1) break;
            }
            total++;
            i++;
        }
    }
    return total;
}

/* Poll as well as using IRQs, including early boot and masked IRQ recovery. */
XIP_TEXT size_t usb_cdc_read_buf(uint8_t *buf, size_t n)
{
    if (!buf || !n || usb_otg_active()) return 0;
    uint32_t f = spin_lock_irqsave(&usb_cdc_lock);
    size_t got = 0;
    if (usb_cdc_enabled && !usb_uio_claimed) {
        if (usb_rx_head == usb_rx_tail) usb_rx_fill_locked();
        got = MIN(MIN(n, USB_PACKET_SIZE), usb_rx_head - usb_rx_tail);
        for (size_t i = 0; i < got; i++) buf[i] = usb_rx_ring[usb_rx_tail++ & USB_RX_RING_MASK];
        if (usb_irq_ready && usb_rx_head - usb_rx_tail <= USB_RX_RING_SIZE - USB_PACKET_SIZE &&
            !(REG_READ(USB_SJTAG_INT_ENA_REG) & USB_SJTAG_RX_PKT_INT)) usb_rx_fill_locked();
    }
    spin_unlock_irqrestore(&usb_cdc_lock, f);
    return got;
}

XIP_TEXT int usb_cdc_read_byte(void)
{
    uint8_t byte;
    return usb_cdc_read_buf(&byte, 1) ? (int)byte : -1;
}

static XIP_TEXT int tty_open(void *priv, struct vfs_file *f, int flags)
{
    (void)priv; (void)f; (void)flags;
    if (usb_otg_active()) return -ENODEV;
    uint32_t irq = spin_lock_irqsave(&usb_cdc_lock);
    if (usb_uio_claimed || !usb_cdc_enabled) { spin_unlock_irqrestore(&usb_cdc_lock, irq); return -EBUSY; }
    tty_open_refs++;
    spin_unlock_irqrestore(&usb_cdc_lock, irq);
    return 0;
}

static XIP_TEXT int tty_close(void *priv, struct vfs_file *f)
{
    (void)priv; (void)f;
    uint32_t irq = spin_lock_irqsave(&usb_cdc_lock);
    if (tty_open_refs && --tty_open_refs == 0)
        tty_raw = false;
    spin_unlock_irqrestore(&usb_cdc_lock, irq);
    return 0;
}

static XIP_TEXT ssize_t tty_read(void *priv, struct vfs_file *f, void *buf, size_t n)
{
    (void)priv; (void)f;
    if (!buf) return -EINVAL;
    if (!n) return 0;
    if (usb_otg_active()) return -ENODEV;
    uint8_t *p = buf;
    size_t got = 0;
    while (got < n) {
        size_t chunk = usb_cdc_read_buf(p + got, n - got);
        if (!chunk) break;
        got += chunk;
    }
    return (ssize_t)got;
}

static XIP_TEXT ssize_t tty_write(void *priv, struct vfs_file *f, const void *buf, size_t n)
{
    (void)priv; (void)f;
    if (!buf) return -EINVAL;
    if (!n) return 0;
    if (usb_otg_active()) return -ENODEV;
    if (tty_raw) return usb_cdc_write(buf, n);
    const char *s = buf;
    size_t i = 0;
    int total = 0;
    while (i < n) {
        size_t st = i;
        while (i < n && s[i] != '\n') i++;
        if (i > st) {
            int w = usb_cdc_write(s + st, i - st);
            if (w <= 0) break;
            total += w;
            if ((size_t)w < i - st) break;
        }
        if (i < n && s[i] == '\n') {
            if (usb_cdc_write("\r\n", 2) < 2) break;
            total++;
            i++;
        }
    }
    return (ssize_t)total;
}

static XIP_TEXT int tty_ioctl(void *priv, struct vfs_file *f, uint32_t cmd, void *arg)
{
    (void)priv; (void)f;
    if (cmd == DYAD_TTY_SET_RAW && arg) {
        uint32_t irq = spin_lock_irqsave(&usb_cdc_lock);
        tty_raw = (*(const uint32_t *)arg) != 0u;
        spin_unlock_irqrestore(&usb_cdc_lock, irq);
        return 0;
    }
    if (cmd == DYAD_UART_FLUSH) {
        if (usb_otg_active()) return -ENODEV;
        uint32_t irq = spin_lock_irqsave(&usb_cdc_lock);
        if (usb_tx_busy || !usb_cdc_enabled || usb_uio_claimed) { spin_unlock_irqrestore(&usb_cdc_lock, irq); return -EBUSY; }
        REG_WRITE(USB_SJTAG_EP1_CONF_REG, USB_SJTAG_WR_DONE);
        spin_unlock_irqrestore(&usb_cdc_lock, irq);
        return 0;
    }
    if (cmd == DYAD_USB_GET_STATE && arg) {
        if (!usb_otg_state(arg)) {
            uint32_t fl = spin_lock_irqsave(&usb_cdc_lock);
            usb_sof_poll_locked();
            *(struct dyad_usb_state *)arg = usb_st;
            spin_unlock_irqrestore(&usb_cdc_lock, fl);
        }
        return 0;
    }
    return -ENOTTY;
}

static XIP_TEXT int usb_ioctl(void *priv, struct vfs_file *f, uint32_t cmd, void *arg)
{
    (void)priv; (void)f;
    if (cmd == DYAD_USB_SET_MODE && arg) return usb_otg_set_mode(*(const uint32_t *)arg);
    if (cmd == DYAD_USB_SET_ROLE && arg) return usb_otg_set_role(*(const uint32_t *)arg);
    if (cmd == DYAD_USB_HOST_INFO && arg) return usb_host_get_info(arg);
    if (cmd == DYAD_USB_GET_STATE && arg) {
        if (!usb_otg_state(arg)) {
            uint32_t fl = spin_lock_irqsave(&usb_cdc_lock);
            usb_sof_poll_locked();
            *(struct dyad_usb_state *)arg = usb_st;
            spin_unlock_irqrestore(&usb_cdc_lock, fl);
        }
        return 0;
    }
    return -ENOTTY;
}

static const struct dev_ops tty_ops = {
    .open = tty_open, .close = tty_close,
    .read = tty_read, .write = tty_write, .ioctl = tty_ioctl
};

static ssize_t usb_read(void *priv, struct vfs_file *f, void *buf, size_t len)
{
    (void)priv; (void)f;
    return usb_otg_read(buf, len);
}

static ssize_t usb_write(void *priv, struct vfs_file *f, const void *buf, size_t len)
{
    (void)priv; (void)f;
    return usb_otg_write(buf, len);
}

static int usb_poll(void *priv, struct vfs_file *f, int events)
{
    (void)priv; (void)f;
    return usb_otg_events(events);
}

static const struct dev_ops usb_ops = { .ioctl = usb_ioctl, .read = usb_read, .write = usb_write, .poll = usb_poll };

static int tty_dev_init(void)
{
    uint32_t f = spin_lock_irqsave(&usb_cdc_lock);
    usb_rx_attach_locked();
    usb_driver_ready = true;
    spin_unlock_irqrestore(&usb_cdc_lock, f);
    dev_register("usb", &usb_ops, NULL, DEV_F_LOCAL_ONLY);
    return dev_register("tty", &tty_ops, NULL, DEV_F_LOCAL_ONLY);
}
driver_initcall(tty_dev_init);
