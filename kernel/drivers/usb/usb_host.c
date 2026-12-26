/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Minimal DWC2 USB OTG Full-Speed Host Controller driver for ESP32-S3. */
#include <dyad/kernel.h>
#include <dyad/dev.h>
#include <dyad/power.h>
#include <dyad/sync.h>
#include <dyad/time.h>
#include <dyad/mm.h>
#include <uapi/dyad/ioctl.h>
#include "../../arch/xtensa/regs.h"
extern void cache_sync_range(void *addr, size_t len, int flags);

#define DWC2_BASE       0x60080000u
#define DWC2_GUSBCFG    (DWC2_BASE + 0x000cu)
#define DWC2_GRSTCTL    (DWC2_BASE + 0x0010u)
#define DWC2_GINTSTS    (DWC2_BASE + 0x0014u)
#define DWC2_GSNPSID    (DWC2_BASE + 0x0040u)
#define DWC2_HCFG       (DWC2_BASE + 0x0400u)
#define DWC2_HPRT       (DWC2_BASE + 0x0440u)
#define DWC2_HCCHAR(n)  (DWC2_BASE + 0x0500u + 0x20u * (n))
#define DWC2_HCTSIZ(n)  (DWC2_BASE + 0x0510u + 0x20u * (n))
#define DWC2_HCDMA(n)   (DWC2_BASE + 0x0514u + 0x20u * (n))
#define DWC2_HC_MAX     8u
#define USB_WRAP        0x60039000u
#define USB_PHY_MUX     (DR_RTCCNTL_BASE + 0x120u)
#define USB_PHY_SW      BIT(20)
#define USB_PHY_OTG     BIT(19)

static uint32_t usb_role = DYAD_USB_ROLE_DEVICE;
static uint8_t hc_used = 0;
static uint8_t hc_dirty = 0;
static struct dyad_usb_host_dev host_dev;
static spinlock_t host_lock = SPINLOCK_INIT;

int usb_host_alloc_channel(void)
{
    uint32_t f = spin_lock_irqsave(&host_lock);
    for (uint32_t i = 0; i < DWC2_HC_MAX; i++) {
        uint8_t bit = (uint8_t)(1u << i);
        if (!(hc_used & bit) && !(hc_dirty & bit)) {
            hc_used |= bit;
            spin_unlock_irqrestore(&host_lock, f);
            return (int)i;
        }
    }
    spin_unlock_irqrestore(&host_lock, f);
    return -EBUSY;
}

void usb_host_free_channel(int ch)
{
    if (ch < 0 || ch >= (int)DWC2_HC_MAX) return;
    uint32_t f = spin_lock_irqsave(&host_lock);
    hc_used &= (uint8_t)~(1u << ch);
    spin_unlock_irqrestore(&host_lock, f);
}

#define DWC2_GAHBCFG    (DWC2_BASE + 0x0008u)
#define DWC2_HPRT_W1C_MASK (BIT(1) | BIT(2) | BIT(3) | BIT(5))

int usb_host_port_reset(void)
{
    if ((REG_READ(DWC2_GSNPSID) & 0xffff0000u) != 0x4f540000u) return -ENODEV;
    uint32_t hprt = REG_READ(DWC2_HPRT) & ~DWC2_HPRT_W1C_MASK;
    hprt |= BIT(12); /* PRTPWR */
    REG_WRITE(DWC2_HPRT, hprt);
    udelay(10000);
    hprt = (REG_READ(DWC2_HPRT) & ~DWC2_HPRT_W1C_MASK) | BIT(8); /* PRTRST */
    REG_WRITE(DWC2_HPRT, hprt);
    udelay(20000);
    hprt = (REG_READ(DWC2_HPRT) & ~DWC2_HPRT_W1C_MASK) & ~BIT(8);
    REG_WRITE(DWC2_HPRT, hprt);
    udelay(10000);
    hprt = REG_READ(DWC2_HPRT);
    host_dev.connected = (hprt & BIT(0)) ? 1u : 0u;
    host_dev.speed = (uint8_t)((hprt >> 17) & 3u); /* 1=FS, 2=LS */
    return host_dev.connected ? 0 : -ENODEV;
}

int usb_host_init_mode(void)
{
    extern int usb_host_power_admit(uint32_t used_ma, uint32_t req_ma, uint32_t budget_ma);
    extern int usb_host_nak_backoff_us(uint32_t retry);
    if (usb_host_power_admit(0u, 100u, 500u) < 0) return -ENOSPC;
    (void)usb_host_nak_backoff_us(0u);
    pm_runtime_get(DYAD_PM_USB_OTG);
    /* Route internal PHY pads to USB OTG controller */
    REG_CLR_BIT(DR_USB_SJTAG_BASE + 0x18u, BIT(9));
    REG_SET_BIT(USB_PHY_MUX, USB_PHY_SW | USB_PHY_OTG);
    REG_SET_BIT(USB_WRAP, BIT(31) | BIT(18) | BIT(17) | BIT(0));
    memw();
    if ((REG_READ(DWC2_GSNPSID) & 0xffff0000u) != 0x4f540000u) {
        REG_CLR_BIT(USB_PHY_MUX, USB_PHY_OTG | USB_PHY_SW);
        REG_SET_BIT(DR_USB_SJTAG_BASE + 0x18u, BIT(9));
        pm_runtime_put(DYAD_PM_USB_OTG);
        return -ENODEV;
    }
    /* Core soft reset (wait for AHB idle first) */
    uint32_t spin = 100000u;
    while (!(REG_READ(DWC2_GRSTCTL) & BIT(31)) && spin--) arch_cpu_relax();
    REG_WRITE(DWC2_GRSTCTL, BIT(0));
    spin = 100000u;
    while ((REG_READ(DWC2_GRSTCTL) & BIT(0)) && spin--) arch_cpu_relax();
    /* Force host mode and allow DWC2 25ms settle */
    uint32_t cfg = REG_READ(DWC2_GUSBCFG);
    cfg &= ~BIT(30); /* clear FDMOD */
    cfg |= BIT(29);  /* set FHMOD */
    REG_WRITE(DWC2_GUSBCFG, cfg);
    udelay(25000);
    /* Enable internal DMA mode in GAHBCFG (BIT(5) = DMAEn) */
    REG_SET_BIT(DWC2_GAHBCFG, BIT(5));
    REG_WRITE(DWC2_HCFG, 1u); /* 48 MHz FS/LS PHY clock */
    memw();
    uint32_t f = spin_lock_irqsave(&host_lock);
    memset(&host_dev, 0, sizeof(host_dev));
    hc_used = 0;
    hc_dirty = 0;
    usb_role = DYAD_USB_ROLE_HOST;
    spin_unlock_irqrestore(&host_lock, f);
    return 0;
}

void usb_host_stop_mode(void)
{
    uint32_t f = spin_lock_irqsave(&host_lock);
    if (usb_role != DYAD_USB_ROLE_HOST) { spin_unlock_irqrestore(&host_lock, f); return; }
    usb_role = DYAD_USB_ROLE_DEVICE;
    memset(&host_dev, 0, sizeof(host_dev));
    hc_used = 0;
    hc_dirty = 0;
    spin_unlock_irqrestore(&host_lock, f);
    REG_CLR_BIT(DWC2_GUSBCFG, BIT(29));
    REG_SET_BIT(DWC2_GUSBCFG, BIT(30));
    REG_CLR_BIT(USB_PHY_MUX, USB_PHY_OTG | USB_PHY_SW);
    REG_SET_BIT(DR_USB_SJTAG_BASE + 0x18u, BIT(9));
    pm_runtime_put(DYAD_PM_USB_OTG);
}

int usb_host_parse_dev_desc(const uint8_t *desc, size_t len, struct dyad_usb_host_dev *out)
{
    if (!desc || !out || len < 18u || desc[0] < 18u || desc[1] != 1u) return -EINVAL;
    out->dev_class = desc[4];
    out->vid = (uint16_t)(desc[8] | ((uint16_t)desc[9] << 8));
    out->pid = (uint16_t)(desc[10] | ((uint16_t)desc[11] << 8));
    out->num_eps = desc[17];
    return 0;
}

#define DWC2_HCINT(n)        (DWC2_BASE + 0x0508u + 0x20u * (n))
#define DWC2_HCCHAR_CHDIS    BIT(30)
#define DWC2_HCCHAR_CHENA    BIT(31)
#define DWC2_HCINT_XFERCOMP  BIT(0)
#define DWC2_HCINT_CHHLTD    BIT(1)
#define DWC2_HCINT_STALL     BIT(3)
#define DWC2_HCINT_NAK       BIT(4)
#define DWC2_HCINT_XACTERR   BIT(7)
#define DWC2_HCINT_DATATGL   BIT(10)

#define USB_PID_DATA0        0u
#define USB_PID_DATA2        1u
#define USB_PID_DATA1        2u
#define USB_PID_SETUP        3u

#define USB_HOST_MAX_IFACES  4u
#define USB_HOST_MAX_EPS     8u

struct usb_host_iface {
    uint8_t num;
    uint8_t cls;
    uint8_t sub;
    uint8_t proto;
};

struct usb_host_ep {
    uint8_t addr;
    uint8_t attr;
    uint8_t iface_num;
    uint8_t interval;
    uint16_t mps;
};

static struct usb_host_iface host_ifaces[USB_HOST_MAX_IFACES];
static struct usb_host_ep host_eps[USB_HOST_MAX_EPS];
static uint8_t host_ep_toggle[USB_HOST_MAX_EPS];
static uint8_t host_num_ifaces = 0;
static uint8_t host_num_eps = 0;

static bool usb_host_dma_ok(const void *buf, size_t len)
{
    if (len == 0) return true;
    if (!buf || ((uintptr_t)buf & 3u) != 0) return false;
#ifdef HOST_TEST
    return true;
#else
    uintptr_t a = (uintptr_t)buf;
    if (a + len < a) return false;
    /* Internal SRAM DMA window */
    if (a >= 0x3fc88000u && (a + len) <= 0x3fcf0000u) return true;
    /* Mapped external PSRAM window */
    void *pb = psram_base();
    size_t psz = psram_size();
    if (pb && psz > 0) {
        uintptr_t p = (uintptr_t)pb;
        if (a >= p && (a + len) <= p + psz) return true;
    }
    return false;
#endif
}

uint32_t usb_host_calc_hctsiz(uint16_t len, uint16_t mps, uint8_t pid)
{
    uint32_t pktcnt = (len && mps) ? (uint32_t)((len + mps - 1u) / mps) : 1u;
    return ((uint32_t)len & 0x7ffffu) | ((pktcnt & 0x3ffu) << 19) | ((uint32_t)(pid & 3u) << 29);
}

static int usb_host_halt_channel(int ch)
{
    uint32_t hcchar = REG_READ(DWC2_HCCHAR((uint32_t)ch));
    REG_WRITE(DWC2_HCCHAR((uint32_t)ch), hcchar | DWC2_HCCHAR_CHDIS | DWC2_HCCHAR_CHENA);
    bool halted = false;
    for (uint32_t i = 0; i < 4096u; i++) {
        uint32_t st = REG_READ(DWC2_HCINT((uint32_t)ch));
        if (st & DWC2_HCINT_CHHLTD) { halted = true; break; }
        arch_cpu_relax();
    }
    REG_WRITE(DWC2_HCINT((uint32_t)ch), 0xffffffffu);
    if (!halted) {
        /* Quarantine unhalted channel so it is never blindly reused while DMA may still run */
        uint32_t f = spin_lock_irqsave(&host_lock);
        hc_dirty |= (uint8_t)(1u << ch);
        spin_unlock_irqrestore(&host_lock, f);
        return -ETIMEDOUT;
    }
    return 0;
}

int usb_host_xfer_pid(int ch, uint8_t dev_addr, uint8_t ep, uint8_t ep_type,
                      bool in_dir, uint16_t mps, uint8_t pid, void *buf, uint16_t len)
{
    if (ch < 0 || ch >= (int)DWC2_HC_MAX || mps == 0) return -EINVAL;
    if (!usb_host_dma_ok(buf, len)) return -EFAULT;
#ifndef HOST_TEST
    if (len > 0) cache_sync_range(buf, len, DYAD_CACHE_WB_D);
#endif
    uint32_t hcchar = (uint32_t)mps |
                      ((uint32_t)(ep & 0xfu) << 11) |
                      (in_dir ? BIT(15) : 0u) |
                      ((uint32_t)(ep_type & 3u) << 18) |
                      ((uint32_t)(dev_addr & 0x7fu) << 22);
    REG_WRITE(DWC2_HCINT((uint32_t)ch), 0xffffffffu);
    REG_WRITE(DWC2_HCTSIZ((uint32_t)ch), usb_host_calc_hctsiz(len, mps, pid));
    REG_WRITE(DWC2_HCDMA((uint32_t)ch), (uint32_t)(uintptr_t)buf);
    memw();
    REG_WRITE(DWC2_HCCHAR((uint32_t)ch), hcchar | DWC2_HCCHAR_CHENA);
    return 0;
}

int usb_host_xfer(int ch, uint8_t dev_addr, uint8_t ep, uint8_t ep_type,
                  bool in_dir, uint16_t mps, void *buf, uint16_t len)
{
    uint8_t pid = (ep_type == 0u && len == 8u && !in_dir) ? USB_PID_SETUP : USB_PID_DATA0;
    return usb_host_xfer_pid(ch, dev_addr, ep, ep_type, in_dir, mps, pid, buf, len);
}

static int usb_host_wait_xfer(int ch, uint32_t timeout_us, uint16_t requested,
                              bool in_dir, void *buf, uint16_t *actual_out)
{
    ktime_t deadline = ktime_get_us() + (ktime_t)timeout_us;
    uint32_t nak_retries = 0;
    for (;;) {
        uint32_t st = REG_READ(DWC2_HCINT((uint32_t)ch));
        if (st & DWC2_HCINT_XFERCOMP) {
            uint32_t rem = REG_READ(DWC2_HCTSIZ((uint32_t)ch)) & 0x7ffffu;
            uint16_t actual = (rem <= requested) ? (uint16_t)(requested - rem) : 0u;
            REG_WRITE(DWC2_HCINT((uint32_t)ch), st);
#ifndef HOST_TEST
            if (in_dir && buf && actual > 0) cache_sync_range(buf, actual, DYAD_CACHE_INV_D);
#else
            (void)in_dir; (void)buf;
#endif
            if (actual_out) *actual_out = actual;
            return 0;
        }
        if (st & (DWC2_HCINT_STALL | DWC2_HCINT_XACTERR | DWC2_HCINT_DATATGL)) {
            int hr = usb_host_halt_channel(ch);
            if (actual_out) *actual_out = 0u;
            if (hr < 0) return hr;
            return (st & DWC2_HCINT_STALL) ? -EPIPE : -EIO;
        }
        if (st & DWC2_HCINT_NAK) {
            REG_WRITE(DWC2_HCINT((uint32_t)ch), DWC2_HCINT_NAK);
            if (++nak_retries > 64u) {
                (void)usb_host_halt_channel(ch);
                if (actual_out) *actual_out = 0u;
                return -ETIMEDOUT;
            }
            uint32_t hcchar = REG_READ(DWC2_HCCHAR((uint32_t)ch));
            if (!(hcchar & DWC2_HCCHAR_CHENA))
                REG_WRITE(DWC2_HCCHAR((uint32_t)ch), (hcchar & ~DWC2_HCCHAR_CHDIS) | DWC2_HCCHAR_CHENA);
        }
        if (ktime_get_us() >= deadline) {
            (void)usb_host_halt_channel(ch);
            if (actual_out) *actual_out = 0u;
            return -ETIMEDOUT;
        }
        arch_cpu_relax();
    }
}

int usb_host_ctrl_xfer_ex(int ch, uint8_t addr, uint16_t mps,
                          const uint8_t setup[8], void *data, uint16_t len,
                          bool in_dir, uint16_t *actual_out)
{
    if (!setup || mps == 0) return -EINVAL;
    if (actual_out) *actual_out = 0u;
    /* SETUP stage always uses PID=SETUP */
    int r = usb_host_xfer_pid(ch, addr, 0, 0, false, mps, USB_PID_SETUP, (void *)setup, 8);
    if (r == 0) r = usb_host_wait_xfer(ch, 50000u, 8u, false, NULL, NULL);
    if (r < 0) return r;
    /* DATA stage starts at DATA1; DWC2 toggles subsequent packets automatically */
    if (data && len > 0) {
        r = usb_host_xfer_pid(ch, addr, 0, 0, in_dir, mps, USB_PID_DATA1, data, len);
        if (r == 0) r = usb_host_wait_xfer(ch, 50000u, len, in_dir, data, actual_out);
        if (r < 0) return r;
    }
    /* STATUS stage is always a DATA1 zero-length packet in opposite direction */
    uint32_t zlp __aligned(4) = 0;
    bool status_in = !(data && len > 0 && in_dir);
    r = usb_host_xfer_pid(ch, addr, 0, 0, status_in, mps, USB_PID_DATA1, &zlp, 0);
    if (r == 0) r = usb_host_wait_xfer(ch, 50000u, 0u, status_in, NULL, NULL);
    return r;
}

int usb_host_ctrl_xfer(int ch, uint8_t addr, uint16_t mps,
                       const uint8_t setup[8], void *data, uint16_t len, bool in_dir)
{
    return usb_host_ctrl_xfer_ex(ch, addr, mps, setup, data, len, in_dir, NULL);
}

int usb_host_poll_hid_int(int ch, uint8_t addr, uint8_t ep, uint16_t mps,
                          uint8_t *toggle, void *buf, uint16_t len)
{
    int ep_idx = -1;
    for (int i = 0; i < host_num_eps && i < (int)USB_HOST_MAX_EPS; i++) {
        if ((host_eps[i].addr & 0x0fu) == (ep & 0x0fu)) { ep_idx = i; break; }
    }
    uint8_t *tog = toggle ? toggle : (ep_idx >= 0 ? &host_ep_toggle[ep_idx] : NULL);
    uint8_t pid = (tog && *tog) ? USB_PID_DATA1 : USB_PID_DATA0;
    int r = usb_host_xfer_pid(ch, addr, ep & 0xfu, 3u, true, mps, pid, buf, len);
    if (r == 0) r = usb_host_wait_xfer(ch, 20000u, len, true, buf, NULL);
    if (r == 0 && tog) *tog ^= 1u;
    return r;
}

int usb_host_parse_config_desc(const uint8_t *cfg, size_t len,
                               uint8_t *num_ifaces, uint8_t *num_eps, uint8_t *cfg_val)
{
    if (!cfg || len < 9u || cfg[0] < 9u || cfg[1] != 2u) return -EINVAL;
    size_t total = (size_t)cfg[2] | ((size_t)cfg[3] << 8);
    if (total > len) total = len;
    if (cfg_val) *cfg_val = cfg[5];
    uint8_t nif = 0, nep = 0;
    uint8_t cur_iface = 0;
    size_t off = 0;
    while (off + 2u <= total) {
        uint8_t dlen = cfg[off];
        uint8_t dtype = cfg[off + 1];
        if (dlen < 2u || off + dlen > total) break;
        if (dtype == 4u && dlen >= 9u) {
            cur_iface = cfg[off + 2];
            if (nif < USB_HOST_MAX_IFACES) {
                host_ifaces[nif].num = cur_iface;
                host_ifaces[nif].cls = cfg[off + 5];
                host_ifaces[nif].sub = cfg[off + 6];
                host_ifaces[nif].proto = cfg[off + 7];
            }
            nif++;
        } else if (dtype == 5u && dlen >= 7u) {
            if (nep < USB_HOST_MAX_EPS) {
                host_eps[nep].addr = cfg[off + 2];
                host_eps[nep].attr = cfg[off + 3];
                host_eps[nep].iface_num = cur_iface;
                host_eps[nep].mps = (uint16_t)(cfg[off + 4] | ((uint16_t)cfg[off + 5] << 8));
                host_eps[nep].interval = cfg[off + 6];
            }
            nep++;
        }
        off += dlen;
    }
    host_num_ifaces = (nif < USB_HOST_MAX_IFACES) ? nif : USB_HOST_MAX_IFACES;
    host_num_eps = (nep < USB_HOST_MAX_EPS) ? nep : USB_HOST_MAX_EPS;
    if (num_ifaces) *num_ifaces = nif;
    if (num_eps) *num_eps = nep;
    return 0;
}

int usb_host_enumerate(void)
{
    if (usb_role != DYAD_USB_ROLE_HOST) {
        int ir = usb_host_init_mode();
        if (ir < 0) return ir;
    }
    int r = usb_host_port_reset();
    if (r < 0) return r;
    int ch = usb_host_alloc_channel();
    if (ch < 0) return ch;

    uint8_t setup[8] __aligned(4);
    uint8_t dev_desc[18] __aligned(4);
    uint8_t cfg_hdr[9] __aligned(4);
    memset(dev_desc, 0, sizeof(dev_desc));
    memset(cfg_hdr, 0, sizeof(cfg_hdr));

    uint16_t got = 0;
    /* Step 1: GET_DESCRIPTOR (Device, 8 bytes) at addr 0 */
    setup[0] = 0x80; setup[1] = 0x06; setup[2] = 0x00; setup[3] = 0x01;
    setup[4] = 0x00; setup[5] = 0x00; setup[6] = 0x08; setup[7] = 0x00;
    r = usb_host_ctrl_xfer_ex(ch, 0, 8, setup, dev_desc, 8, true, &got);
    if (r == 0 && got < 8u) r = -EIO;
    if (r < 0) { usb_host_free_channel(ch); return r; }

    uint16_t mps = dev_desc[7] ? dev_desc[7] : 8u;
    /* Step 2: SET_ADDRESS (addr = 1) */
    setup[0] = 0x00; setup[1] = 0x05; setup[2] = 0x01; setup[3] = 0x00;
    setup[4] = 0x00; setup[5] = 0x00; setup[6] = 0x00; setup[7] = 0x00;
    r = usb_host_ctrl_xfer_ex(ch, 0, mps, setup, NULL, 0, false, NULL);
    if (r < 0) { usb_host_free_channel(ch); return r; }
    host_dev.addr = 1u;

    /* Step 3: GET_DESCRIPTOR (Device, full 18 bytes) at addr 1 */
    setup[0] = 0x80; setup[1] = 0x06; setup[2] = 0x00; setup[3] = 0x01;
    setup[4] = 0x00; setup[5] = 0x00; setup[6] = 18;   setup[7] = 0x00;
    r = usb_host_ctrl_xfer_ex(ch, 1, mps, setup, dev_desc, 18, true, &got);
    if (r == 0 && got < 18u) r = -EIO;
    if (r < 0) { usb_host_free_channel(ch); return r; }
    r = usb_host_parse_dev_desc(dev_desc, got, &host_dev);
    if (r < 0) { usb_host_free_channel(ch); return r; }

    /* Step 4: Read 9-byte config header to discover exact wTotalLength */
    setup[0] = 0x80; setup[1] = 0x06; setup[2] = 0x00; setup[3] = 0x02;
    setup[4] = 0x00; setup[5] = 0x00; setup[6] = 9;    setup[7] = 0x00;
    r = usb_host_ctrl_xfer_ex(ch, 1, mps, setup, cfg_hdr, 9, true, &got);
    if (r == 0 && got < 9u) r = -EIO;
    if (r < 0) { usb_host_free_channel(ch); return r; }
    uint16_t total = (uint16_t)(cfg_hdr[2] | ((uint16_t)cfg_hdr[3] << 8));
    if (total < 9u) total = 9u;
    if (total > 512u) total = 512u;

    uint8_t *cfg_buf = kmemalign(4u, ALIGN_UP(total, 4u), MEM_INTERNAL | MEM_DMA);
    if (!cfg_buf) { usb_host_free_channel(ch); return -ENOMEM; }
    setup[0] = 0x80; setup[1] = 0x06; setup[2] = 0x00; setup[3] = 0x02;
    setup[4] = 0x00; setup[5] = 0x00;
    setup[6] = (uint8_t)(total & 0xffu); setup[7] = (uint8_t)(total >> 8);
    r = usb_host_ctrl_xfer_ex(ch, 1, mps, setup, cfg_buf, total, true, &got);
    if (r == 0) {
        uint8_t nif = 0, nep = 0, cval = 1;
        uint16_t eff = (got >= 9u && got <= total) ? got : total;
        r = usb_host_parse_config_desc(cfg_buf, eff, &nif, &nep, &cval);
        if (r == 0) {
            host_dev.num_eps = nep;
            memset(host_ep_toggle, 0, sizeof(host_ep_toggle));
            setup[0] = 0x00; setup[1] = 0x09; setup[2] = cval; setup[3] = 0x00;
            setup[4] = 0x00; setup[5] = 0x00; setup[6] = 0x00; setup[7] = 0x00;
            r = usb_host_ctrl_xfer_ex(ch, 1, mps, setup, NULL, 0, false, NULL);
        }
    }
    kfree(cfg_buf);
    usb_host_free_channel(ch);
    return r;
}

int usb_host_parse_hid_report(const uint8_t *report, size_t len,
                              uint8_t *buttons, int8_t *dx, int8_t *dy)
{
    if (!report || len < 3u) return -EINVAL;
    if (buttons) *buttons = report[0];
    if (dx) *dx = (int8_t)report[1];
    if (dy) *dy = (int8_t)report[2];
    return 0;
}

int usb_host_parse_hid_kbd(const uint8_t *report, size_t len,
                           uint8_t *mods, uint8_t keys[6])
{
    if (!report || len < 8u) return -EINVAL;
    if (mods) *mods = report[0];
    if (keys) memcpy(keys, report + 2, 6u);
    return 0;
}

int usb_host_get_info(struct dyad_usb_host_dev *out)
{
    if (!out) return -EINVAL;
    *out = host_dev;
    return 0;
}

uint32_t usb_otg_get_role(void) { return usb_role; }

int usb_otg_set_role(uint32_t role)
{
    if (role == DYAD_USB_ROLE_HOST) return usb_host_init_mode();
    if (role == DYAD_USB_ROLE_DEVICE) { usb_host_stop_mode(); return 0; }
    return -EINVAL;
}

#define USB_HOST_MAX_DEVS 4u
static struct dyad_usb_host_dev host_devs[USB_HOST_MAX_DEVS];
static uint8_t host_dev_used[USB_HOST_MAX_DEVS];

int usb_host_register_dev(const struct dyad_usb_host_dev *d)
{
    if (!d) return -EINVAL;
    for (uint32_t i = 0; i < USB_HOST_MAX_DEVS; i++) {
        if (!host_dev_used[i]) { host_devs[i] = *d; host_dev_used[i] = 1u; return (int)i; }
    }
    return -ENOSPC;
}

int usb_host_bulk_xfer(int ch, uint8_t addr, uint8_t ep, bool in_dir,
                       uint16_t mps, uint8_t *toggle, void *buf, uint16_t len, uint16_t *actual_out)
{
    uint16_t actual = 0;
    uint8_t pid = (toggle && *toggle) ? USB_PID_DATA1 : USB_PID_DATA0;
    int r = usb_host_xfer_pid(ch, addr, ep & 0xfu, 2u, in_dir, mps, pid, buf, len);
    if (r == 0) r = usb_host_wait_xfer(ch, 50000u, len, in_dir, buf, &actual);
    if (actual_out) *actual_out = actual;
    if (r == 0 && toggle && mps > 0 && actual > 0) {
        uint16_t pkts = (uint16_t)((actual + mps - 1u) / mps);
        if (pkts & 1u) *toggle ^= 1u;
    }
    return r;
}

int usb_host_isoc_xfer(int ch, uint8_t addr, uint8_t ep, bool in_dir,
                       uint16_t mps, void *buf, uint16_t len, uint16_t *actual_out)
{
    int r = usb_host_xfer_pid(ch, addr, ep & 0xfu, 1u, in_dir, mps, USB_PID_DATA0, buf, len);
    if (r == 0) r = usb_host_wait_xfer(ch, 10000u, len, in_dir, buf, actual_out);
    return r;
}

void usb_host_set_fifo_sizes(uint16_t rx_words, uint16_t nptx_words, uint16_t ptx_words)
{
    /* DWC2 GRXFSIZ (+0x24), GNPTXFSIZ (+0x28), HPTXFSIZ (+0x100) */
    REG_WRITE(DWC2_BASE + 0x0024u, (uint32_t)rx_words);
    REG_WRITE(DWC2_BASE + 0x0028u, ((uint32_t)nptx_words << 16) | rx_words);
    REG_WRITE(DWC2_BASE + 0x0100u, ((uint32_t)ptx_words << 16) | (rx_words + nptx_words));
    memw();
}

int usb_host_parse_hub_desc(const uint8_t *desc, size_t len, uint8_t *num_ports)
{
    if (!desc || len < 7u || desc[0] < 7u || desc[1] != 0x29u) return -EINVAL;
    if (num_ports) *num_ports = desc[2];
    return 0;
}

bool usb_host_poll_hotplug(bool *connected_out)
{
    if (usb_role != DYAD_USB_ROLE_HOST) return false;
    bool cur = (REG_READ(DWC2_HPRT) & BIT(0)) != 0;
#ifndef HOST_TEST
    extern volatile uint32_t g_fi_active_mask;
    extern bool fi_should_fail(int kind);
    if ((g_fi_active_mask & BIT(5)) && fi_should_fail(5)) cur = false; /* FI_USB_DISCONNECT */
#endif
    bool changed = (cur != (host_dev.connected != 0));
    host_dev.connected = cur ? 1u : 0u;
    if (connected_out) *connected_out = cur;
    return changed;
}

static int g_host_msc_blk = -1;
static int g_host_msc_ch = -1;

int usb_host_get_iface_eps_ex(uint8_t iface_cls, uint8_t *ep_in_out, uint8_t *ep_out_out,
                              uint16_t *mps_in_out, uint16_t *mps_out_out)
{
    for (uint8_t i = 0; i < host_num_ifaces; i++) {
        if (host_ifaces[i].cls != iface_cls) continue;
        uint8_t inum = host_ifaces[i].num;
        uint8_t ei = 0, eo = 0;
        uint16_t mi = 64u, mo = 64u;
        for (uint8_t e = 0; e < host_num_eps; e++) {
            if (host_eps[e].iface_num != inum) continue;
            if ((host_eps[e].attr & 3u) == 2u) { /* Bulk */
                if (host_eps[e].addr & 0x80u) {
                    ei = host_eps[e].addr;
                    if (host_eps[e].mps) mi = host_eps[e].mps;
                } else {
                    eo = host_eps[e].addr;
                    if (host_eps[e].mps) mo = host_eps[e].mps;
                }
            }
        }
        if (ei && eo) {
            if (ep_in_out) *ep_in_out = ei;
            if (ep_out_out) *ep_out_out = eo;
            if (mps_in_out) *mps_in_out = mi;
            if (mps_out_out) *mps_out_out = mo;
            return 0;
        }
    }
    return -ENOENT;
}

int usb_host_get_iface_eps(uint8_t iface_cls, uint8_t *ep_in_out, uint8_t *ep_out_out, uint16_t *mps_out)
{
    uint16_t mi = 64u, mo = 64u;
    int r = usb_host_get_iface_eps_ex(iface_cls, ep_in_out, ep_out_out, &mi, &mo);
    if (r == 0 && mps_out) *mps_out = (mi < mo) ? mi : mo;
    return r;
}

int usb_host_auto_msc_register(void)
{
#ifdef HOST_TEST
    return -ENODEV;
#else
    extern int usb_msc_register_blk(const void *cfg);
    extern int usb_msc_probe_capacity(int ch, uint8_t addr, uint8_t ep_in, uint8_t ep_out,
                                      uint8_t lun, uint16_t mps_in, uint16_t mps_out,
                                      uint8_t *tog_in_io, uint8_t *tog_out_io,
                                      uint32_t *num_blocks_out, uint32_t *block_size_out);
    if (g_host_msc_blk >= 0) return g_host_msc_blk;
    uint8_t ei = 0, eo = 0; uint16_t mi = 64u, mo = 64u;
    if (usb_host_get_iface_eps_ex(0x08u /* Mass Storage */, &ei, &eo, &mi, &mo) < 0)
        return -ENOENT;
    int ch = usb_host_alloc_channel();
    if (ch < 0) return ch;
    uint8_t addr = host_dev.addr ? host_dev.addr : 1u;
    uint8_t tog_in = 0u, tog_out = 0u;
    uint32_t nblocks = 0u, blk_sz = 0u;
    int pr = usb_msc_probe_capacity(ch, addr, ei & 0x0fu, eo & 0x0fu, 0u, mi, mo,
                                    &tog_in, &tog_out, &nblocks, &blk_sz);
    if (pr < 0 || nblocks == 0u || blk_sz == 0u) {
        usb_host_free_channel(ch);
        return (pr < 0) ? pr : -EIO;
    }
    struct {
        int ch; uint8_t addr, ep_in, ep_out, lun, tog_in, tog_out;
        uint16_t mps, mps_in, mps_out; uint32_t num_blocks, block_size;
    } cfg = {
        .ch = ch, .addr = addr,
        .ep_in = ei & 0x0fu, .ep_out = eo & 0x0fu, .lun = 0u,
        .tog_in = tog_in, .tog_out = tog_out,
        .mps = (mi < mo) ? mi : mo, .mps_in = mi, .mps_out = mo,
        .num_blocks = nblocks, .block_size = blk_sz
    };
    int bid = usb_msc_register_blk(&cfg);
    if (bid < 0) {
        usb_host_free_channel(ch);
        return bid;
    }
    g_host_msc_blk = bid;
    g_host_msc_ch = ch;
    return bid;
#endif
}

void usb_host_auto_msc_detach(void)
{
#ifndef HOST_TEST
    extern void usb_msc_unregister_blk(int blk_id);
    if (g_host_msc_blk >= 0) {
        usb_msc_unregister_blk(g_host_msc_blk);
        g_host_msc_blk = -1;
    }
#endif
    if (g_host_msc_ch >= 0) {
        usb_host_free_channel(g_host_msc_ch);
        g_host_msc_ch = -1;
    }
}

int usb_host_hub_port_status(int ch, uint8_t hub_addr, uint16_t mps, uint8_t port,
                             uint16_t *status_out, uint16_t *change_out)
{
    uint8_t st[4] __aligned(4);
    uint8_t setup[8] __aligned(4) = { 0xa3, 0x00, 0x00, 0x00, port, 0x00, 4, 0x00 }; /* GET_STATUS */
    uint16_t got = 0;
    int r = usb_host_ctrl_xfer_ex(ch, hub_addr, mps, setup, st, 4, true, &got);
    if (r < 0 || got < 4u) return (r < 0) ? r : -EIO;
    if (status_out) *status_out = (uint16_t)(st[0] | ((uint16_t)st[1] << 8));
    if (change_out) *change_out = (uint16_t)(st[2] | ((uint16_t)st[3] << 8));
    return 0;
}

int usb_host_hub_port_reset(int ch, uint8_t hub_addr, uint16_t mps, uint8_t port)
{
    uint8_t rst[8] __aligned(4) = { 0x23, 0x03, 0x04, 0x00, port, 0x00, 0x00, 0x00 }; /* SET_FEATURE PORT_RESET */
    int r = usb_host_ctrl_xfer_ex(ch, hub_addr, mps, rst, NULL, 0, false, NULL);
    if (r < 0) return r;
    /* Poll GET_PORT_STATUS until reset completes, then confirm connected & enabled */
    bool done = false;
    uint16_t pst = 0, pch = 0;
    for (int i = 0; i < 10; i++) {
        udelay(10000);
        r = usb_host_hub_port_status(ch, hub_addr, mps, port, &pst, &pch);
        if (r < 0) return r;
        if (!(pst & BIT(4))) { done = true; break; } /* PORT_RESET cleared */
    }
    if (!done) return -ETIMEDOUT;
    uint8_t clr[8] __aligned(4) = { 0x23, 0x01, 0x14, 0x00, port, 0x00, 0x00, 0x00 }; /* CLEAR_FEATURE C_PORT_RESET */
    r = usb_host_ctrl_xfer_ex(ch, hub_addr, mps, clr, NULL, 0, false, NULL);
    if (r < 0) return r;
    if (!(pst & BIT(0))) return -ENODEV; /* device disconnected */
    if (!(pst & BIT(1))) return -EIO;    /* port not enabled after reset */
    return 0;
}

int usb_host_hub_enum(int ch, uint8_t hub_addr, uint16_t mps, uint8_t *ports_powered_out)
{
    uint8_t desc[16] __aligned(4);
    uint8_t setup[8] __aligned(4) = { 0xa0, 0x06, 0x00, 0x29, 0x00, 0x00, 9, 0x00 };
    uint16_t got = 0;
    int r = usb_host_ctrl_xfer_ex(ch, hub_addr, mps, setup, desc, 9, true, &got);
    if (r < 0) return r;
    uint8_t nports = 0;
    r = usb_host_parse_hub_desc(desc, got, &nports);
    if (r < 0) return r;
    uint32_t pwr_on_2ms = desc[5]; /* bPwrOn2PwrGood in 2ms units (0..255 -> up to 510ms) */
    uint8_t powered = 0;
    for (uint8_t p = 1; p <= nports && p <= 8u; p++) {
        uint8_t pwr[8] __aligned(4) = { 0x23, 0x03, 0x08, 0x00, p, 0x00, 0x00, 0x00 }; /* SET_FEATURE PORT_POWER */
        if (usb_host_ctrl_xfer_ex(ch, hub_addr, mps, pwr, NULL, 0, false, NULL) == 0)
            powered++;
    }
    if (powered > 0u) {
        uint32_t wait_us = pwr_on_2ms * 2000u;
        if (wait_us < 20000u) wait_us = 20000u;
        udelay(wait_us);
    }
    if (ports_powered_out) *ports_powered_out = powered;
    return (int)nports;
}

int usb_host_isoc_ring_submit(int ch, uint8_t addr, uint8_t ep, bool in_dir,
                              uint16_t mps, uint8_t *buf, uint16_t pkt_bytes, uint8_t count,
                              uint32_t *total_actual_out)
{
    if (!buf || pkt_bytes == 0 || count == 0) return -EINVAL;
    uint32_t total = 0u;
    for (uint8_t i = 0; i < count; i++) {
        uint16_t got = 0;
        int r = usb_host_isoc_xfer(ch, addr, ep, in_dir, mps, buf + (size_t)i * pkt_bytes, pkt_bytes, &got);
        if (r < 0) return r;
        total += (uint32_t)got;
    }
    if (total_actual_out) *total_actual_out = total;
    return 0;
}

int usb_host_hotplug_service(void)
{
    bool connected = false;
    if (!usb_host_poll_hotplug(&connected)) return 0;
#ifndef HOST_TEST
    extern int hwev_emit(uint32_t src_id, uint32_t data);
    (void)hwev_emit(4u /* HWEV_SRC_USB_MSC */, connected ? 1u : 0u);
#endif
    if (connected) {
        int er = usb_host_enumerate();
        if (er == 0) (void)usb_host_auto_msc_register();
        return er < 0 ? er : 1;
    }
    usb_host_auto_msc_detach();
    return -1;
}

