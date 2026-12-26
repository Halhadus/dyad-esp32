/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <dyad/kernel.h>
#include <dyad/dev.h>
#include <dyad/mm.h>
#include <dyad/power.h>
#include <dyad/sync.h>
#include <uapi/dyad/ioctl.h>
#include "../arch/xtensa/regs.h"

#define RADIO_FRAME_MAX  256u
#define RADIO_RING_SLOTS 4u
#define WIFI_CLK_MASK    0x007b0f8fu /* WIFI_BT_COMMON | BT_BASEBAND | BT_LC */

struct radio_slot {
    uint16_t len;
    uint8_t  data[RADIO_FRAME_MAX];
};

static spinlock_t radio_lock = SPINLOCK_INIT;
static struct dyad_radio_state rstate = {
    .powered = 0,
    .mode = DYAD_RADIO_MODE_OFF,
    .channel = 1,
    .tx_power_dbm = 10,
    .calibrated = 0,
};
static struct radio_slot rx_ring[RADIO_RING_SLOTS];
static uint32_t rx_head = 0, rx_tail = 0;

struct dyad_radio_backend {
    const char *name;
    int     (*init)(const void *fw, size_t fw_len, uint32_t flags);
    void    (*deinit)(void);
    int     (*set_cfg)(const struct dyad_radio_cfg *cfg);
    ssize_t (*tx_frame)(const void *buf, size_t n);
    ssize_t (*rx_poll)(void *buf, size_t n);
};

static const struct dyad_radio_backend *g_radio_be = NULL;
static bool g_be_ready = false;
static uint8_t *g_fw_buf = NULL;
static size_t g_fw_size = 0;
static uint32_t g_fw_flags = 0;
static uint32_t g_fw_crc = 0;

#define RADIO_FW_MAX_BYTES (256u * 1024u)

static uint32_t radio_crc32(const uint8_t *p, size_t n)
{
    uint32_t crc = 0xffffffffu;
    for (size_t i = 0; i < n; i++) {
        crc ^= p[i];
        for (int b = 0; b < 8; b++)
            crc = (crc >> 1) ^ (0xedb88320u & (uint32_t)-(int32_t)(crc & 1u));
    }
    return ~crc;
}

static uint32_t g_radio_inflight = 0;

static void radio_wait_inflight_unlocked(void)
{
    uint32_t spin = 200000u;
    while (__atomic_load_n(&g_radio_inflight, __ATOMIC_ACQUIRE) != 0u && spin--) {
        arch_cpu_relax();
    }
}

int radio_register_backend(const struct dyad_radio_backend *be)
{
    if (!be || !be->name || !be->tx_frame || !be->rx_poll) return -EINVAL;
    uint32_t irq = spin_lock_irqsave(&radio_lock);
    if (g_radio_be) { spin_unlock_irqrestore(&radio_lock, irq); return -EBUSY; }
    g_radio_be = be;
    g_be_ready = false;
    uint8_t *fw_buf = g_fw_buf;
    size_t fw_sz = g_fw_size;
    uint32_t fw_fl = g_fw_flags;
    bool call_init = (fw_buf && fw_sz > 0 && be->init);
    if (call_init) __atomic_add_fetch(&g_radio_inflight, 1u, __ATOMIC_ACQ_REL);
    spin_unlock_irqrestore(&radio_lock, irq);
    if (call_init) {
        int ir = be->init(fw_buf, fw_sz, fw_fl);
        irq = spin_lock_irqsave(&radio_lock);
        if (g_radio_be == be && g_fw_buf == fw_buf) g_be_ready = (ir == 0);
        spin_unlock_irqrestore(&radio_lock, irq);
        __atomic_sub_fetch(&g_radio_inflight, 1u, __ATOMIC_RELEASE);
        return ir;
    }
    return 0;
}

void radio_unregister_backend(void)
{
    const struct dyad_radio_backend *be;
    uint32_t irq = spin_lock_irqsave(&radio_lock);
    be = g_radio_be;
    g_radio_be = NULL;
    g_be_ready = false;
    spin_unlock_irqrestore(&radio_lock, irq);
    radio_wait_inflight_unlocked();
    if (be && be->deinit) be->deinit();
}

static uint8_t *radio_detach_fw_locked(void)
{
    uint8_t *old = g_fw_buf;
    g_fw_buf = NULL;
    g_fw_size = 0;
    g_fw_flags = 0;
    g_fw_crc = 0;
    g_be_ready = false;
    return old;
}

extern void rng_feed_entropy(uint32_t sample);
extern void rng_set_rf_active(bool active);
extern void adc2_set_wifi_active(bool active);

static void radio_hw_power(bool on)
{
    if (on) {
        REG_CLR_BIT(RTC_CNTL_DIG_PWC_REG, BIT(17)); /* clear WIFI_FORCE_PD */
        REG_SET_BIT(RTC_CNTL_DIG_PWC_REG, BIT(18)); /* set WIFI_FORCE_PU */
        REG_CLR_BIT(RTC_CNTL_DIG_ISO_REG, BIT(28)); /* clear WIFI_FORCE_ISO */
        REG_SET_BIT(RTC_CNTL_DIG_ISO_REG, BIT(29)); /* set WIFI_FORCE_NOISO */
        REG_SET_BIT(SYSCON_WIFI_CLK_EN_REG, WIFI_CLK_MASK);
        memw();
        REG_CLR_BIT(SYSCON_WIFI_RST_EN_REG, WIFI_CLK_MASK);
        memw();
        rstate.powered = 1;
        adc2_set_wifi_active(true);
        rng_set_rf_active(true);
        rng_feed_entropy(REG_READ(WDEV_RND_REG));
    } else {
        REG_CLR_BIT(SYSCON_WIFI_CLK_EN_REG, WIFI_CLK_MASK);
        REG_CLR_BIT(RTC_CNTL_DIG_ISO_REG, BIT(29)); /* clear WIFI_FORCE_NOISO */
        REG_SET_BIT(RTC_CNTL_DIG_ISO_REG, BIT(28)); /* assert WIFI_FORCE_ISO */
        REG_CLR_BIT(RTC_CNTL_DIG_PWC_REG, BIT(18)); /* clear WIFI_FORCE_PU */
        REG_SET_BIT(RTC_CNTL_DIG_PWC_REG, BIT(17)); /* assert WIFI_FORCE_PD */
        memw();
        rstate.powered = 0;
        rstate.mode = DYAD_RADIO_MODE_OFF;
        rx_head = rx_tail = 0;
        adc2_set_wifi_active(false);
        rng_set_rf_active(false);
    }
}

extern bool user_ptr_valid(const void *p, size_t n, bool write);

static XIP_TEXT int radio_ioctl(void *priv, struct vfs_file *f, uint32_t cmd, void *arg)
{
    (void)priv; (void)f;
    if (cmd == DYAD_RADIO_LOAD_FW) {
        if (!arg) return -EINVAL;
        const struct dyad_radio_fw *fw = arg;
        if (fw->size == 0 || fw->size > RADIO_FW_MAX_BYTES || !fw->data_ptr) return -EINVAL;
        const void *src = (const void *)(uintptr_t)fw->data_ptr;
        if (!user_ptr_valid(src, fw->size, false)) return -EFAULT;
        uint8_t *buf = kmalloc(fw->size, MEM_PSRAM);
        if (!buf) buf = kmalloc(fw->size, MEM_INTERNAL);
        if (!buf) return -ENOMEM;
        memcpy(buf, src, fw->size);
        uint32_t crc = radio_crc32(buf, fw->size);
        if (fw->crc32 != 0 && crc != fw->crc32) {
            kfree(buf);
            return -EBADMSG;
        }
        const struct dyad_radio_backend *be;
        uint32_t irq = spin_lock_irqsave(&radio_lock);
        uint8_t *old_fw = radio_detach_fw_locked();
        be = g_radio_be;
        spin_unlock_irqrestore(&radio_lock, irq);
        radio_wait_inflight_unlocked();
        if (old_fw) kfree(old_fw);

        irq = spin_lock_irqsave(&radio_lock);
        g_fw_buf = buf;
        g_fw_size = fw->size;
        g_fw_flags = fw->flags;
        g_fw_crc = crc;
        be = g_radio_be;
        bool call_init = (be && be->init);
        if (call_init) __atomic_add_fetch(&g_radio_inflight, 1u, __ATOMIC_ACQ_REL);
        spin_unlock_irqrestore(&radio_lock, irq);
        int ir = 0;
        bool ready = false;
        if (call_init) {
            ir = be->init(buf, fw->size, fw->flags);
            irq = spin_lock_irqsave(&radio_lock);
            if (g_radio_be == be && g_fw_buf == buf) {
                g_be_ready = (ir == 0);
                ready = g_be_ready;
            }
            spin_unlock_irqrestore(&radio_lock, irq);
            __atomic_sub_fetch(&g_radio_inflight, 1u, __ATOMIC_RELEASE);
        }
        klog_info("radio", "fw staged (%u B crc=0x%x backend=%s ready=%d)",
                  (unsigned)fw->size, (unsigned)crc,
                  be ? be->name : "none", ready ? 1 : 0);
        return ir;
    }
    if (cmd == DYAD_RADIO_UNLOAD_FW) {
        const struct dyad_radio_backend *be;
        uint32_t irq = spin_lock_irqsave(&radio_lock);
        be = g_radio_be;
        uint8_t *old_fw = radio_detach_fw_locked();
        spin_unlock_irqrestore(&radio_lock, irq);
        radio_wait_inflight_unlocked();
        if (be && be->deinit) be->deinit();
        if (old_fw) kfree(old_fw);
        return 0;
    }
    uint32_t irq = spin_lock_irqsave(&radio_lock);
    int r = 0;
    if (cmd == DYAD_RADIO_GET_STATE) {
        if (!arg) r = -EINVAL;
        else *(struct dyad_radio_state *)arg = rstate;
    } else if (cmd == DYAD_RADIO_GET_CAPS) {
        if (!arg) r = -EINVAL;
        else {
            struct dyad_radio_caps *caps = arg;
            caps->wifi_phy = 1;
            caps->ble_phy = 1;
            caps->coex = 1;
            caps->tx_rx_ready = (rstate.powered && g_radio_be && g_be_ready) ? 1 : 0;
            caps->max_mhz_bw = 40;
            caps->_pad = 0;
        }
    } else if (cmd == DYAD_RADIO_POWER_ON) {
        extern int rf_coex_record(void *st, int winner, bool preempted);
        extern int rf_hci_fc_take(void *fc);
        extern void rf_hci_fc_give(void *fc, uint16_t n);
        static struct { uint32_t wg, bg, pre, drp, rst; } rf_coex;
        static struct { uint16_t max_c, avail_c; uint32_t drops; } rf_fc = { 8u, 8u, 0u };
        radio_hw_power(true);
        if (rstate.mode == DYAD_RADIO_MODE_OFF) rstate.mode = DYAD_RADIO_MODE_COEX;
        (void)rf_coex_record(&rf_coex, rstate.mode == DYAD_RADIO_MODE_BLE ? 1 : 0, false);
        if (rf_hci_fc_take(&rf_fc) == 0) rf_hci_fc_give(&rf_fc, 1u);
    } else if (cmd == DYAD_RADIO_POWER_OFF) {
        radio_hw_power(false);
    } else if (cmd == DYAD_RADIO_CAL) {
        if (!arg) r = -EINVAL;
        else {
            const struct dyad_radio_cal *cal = arg;
            if (cal->len == 0 || cal->len > 4096u) r = -EINVAL;
            else rstate.calibrated = 1;
        }
    } else if (cmd == DYAD_RADIO_SET_CFG) {
        if (!arg) r = -EINVAL;
        else {
            const struct dyad_radio_cfg *cfg = arg;
            if (cfg->mode > DYAD_RADIO_MODE_LOOPBACK || cfg->coex_prio > 2 ||
                cfg->tx_power_dbm < -12 || cfg->tx_power_dbm > 20) {
                r = -EINVAL;
            } else if ((cfg->mode == DYAD_RADIO_MODE_WIFI && (cfg->channel < 1 || cfg->channel > 14)) ||
                       (cfg->mode == DYAD_RADIO_MODE_BLE && cfg->channel > 39)) {
                r = -EINVAL;
            } else {
                extern int rf_tx_pwr_clamp(int8_t req_dbm);
                rstate.mode = cfg->mode;
                rstate.channel = cfg->channel;
                rstate.tx_power_dbm = (int8_t)rf_tx_pwr_clamp(cfg->tx_power_dbm);
                if (cfg->mode == DYAD_RADIO_MODE_OFF) radio_hw_power(false);
                else if (!rstate.powered) radio_hw_power(true);
                if (g_radio_be && g_be_ready && g_radio_be->set_cfg) {
                    const struct dyad_radio_backend *be = g_radio_be;
                    __atomic_add_fetch(&g_radio_inflight, 1u, __ATOMIC_ACQ_REL);
                    spin_unlock_irqrestore(&radio_lock, irq);
                    int sr = be->set_cfg(cfg);
                    __atomic_sub_fetch(&g_radio_inflight, 1u, __ATOMIC_RELEASE);
                    return sr;
                }
            }
        }
    } else {
        r = -ENOTTY;
    }
    spin_unlock_irqrestore(&radio_lock, irq);
    return r;
}

static ssize_t radio_write(void *priv, struct vfs_file *f, const void *buf, size_t n)
{
    (void)priv; (void)f;
    if (!buf || n == 0 || n > RADIO_FRAME_MAX) return -EINVAL;
    uint32_t irq = spin_lock_irqsave(&radio_lock);
    if (!rstate.powered || rstate.mode == DYAD_RADIO_MODE_OFF) {
        spin_unlock_irqrestore(&radio_lock, irq);
        return -ENODEV;
    }
    if (rstate.mode == DYAD_RADIO_MODE_LOOPBACK) {
        uint32_t next = (rx_head + 1u) % RADIO_RING_SLOTS;
        if (next == rx_tail) {
            rstate.rx_drops++;
            spin_unlock_irqrestore(&radio_lock, irq);
            return -ENOSPC;
        }
        rx_ring[rx_head].len = (uint16_t)n;
        memcpy(rx_ring[rx_head].data, buf, n);
        rx_head = next;
        rstate.tx_frames++;
        spin_unlock_irqrestore(&radio_lock, irq);
        rng_feed_entropy((uint32_t)n ^ ((const uint8_t *)buf)[0]);
        return (ssize_t)n;
    }
    const struct dyad_radio_backend *be = g_be_ready ? g_radio_be : NULL;
    if (be && be->tx_frame) __atomic_add_fetch(&g_radio_inflight, 1u, __ATOMIC_ACQ_REL);
    spin_unlock_irqrestore(&radio_lock, irq);
    if (be && be->tx_frame) {
        ssize_t w = be->tx_frame(buf, n);
        if (w > 0) {
            irq = spin_lock_irqsave(&radio_lock);
            rstate.tx_frames++;
            spin_unlock_irqrestore(&radio_lock, irq);
        }
        __atomic_sub_fetch(&g_radio_inflight, 1u, __ATOMIC_RELEASE);
        return w;
    }
    /* Physical OTA TX requires an external calibrated PHY/RF backend + firmware blob */
    return -EOPNOTSUPP;
}

static ssize_t radio_read(void *priv, struct vfs_file *f, void *buf, size_t n)
{
    (void)priv; (void)f;
    if (!buf || n == 0) return -EINVAL;
    uint32_t irq = spin_lock_irqsave(&radio_lock);
    if (rstate.mode != DYAD_RADIO_MODE_LOOPBACK && g_radio_be && g_be_ready && g_radio_be->rx_poll) {
        const struct dyad_radio_backend *be = g_radio_be;
        __atomic_add_fetch(&g_radio_inflight, 1u, __ATOMIC_ACQ_REL);
        spin_unlock_irqrestore(&radio_lock, irq);
        ssize_t r = be->rx_poll(buf, n);
        if (r > 0) {
            irq = spin_lock_irqsave(&radio_lock);
            rstate.rx_frames++;
            spin_unlock_irqrestore(&radio_lock, irq);
        }
        __atomic_sub_fetch(&g_radio_inflight, 1u, __ATOMIC_RELEASE);
        return r;
    }
    if (rx_head == rx_tail) {
        spin_unlock_irqrestore(&radio_lock, irq);
        return -EAGAIN;
    }
    struct radio_slot *s = &rx_ring[rx_tail];
    size_t cp = MIN(n, (size_t)s->len);
    memcpy(buf, s->data, cp);
    rx_tail = (rx_tail + 1u) % RADIO_RING_SLOTS;
    rstate.rx_frames++;
    spin_unlock_irqrestore(&radio_lock, irq);
    return (ssize_t)cp;
}

static const struct dev_ops radio_ops = {
    .ioctl = radio_ioctl, .write = radio_write, .read = radio_read
};

static int thermal_ioctl(void *priv, struct vfs_file *f, uint32_t cmd, void *arg)
{
    (void)priv; (void)f;
    if (cmd == DYAD_THERMAL_GET) return thermal_get(arg);
    if (cmd == DYAD_THERMAL_SET_TRIPS) return thermal_set_trips(arg);
    return -ENOTTY;
}

static ssize_t thermal_read(void *priv, struct vfs_file *f, void *buf, size_t n)
{
    (void)priv;
    if (f->pos > 0) return 0;
    int16_t c10 = thermal_read_c10();
    int mag = c10 < 0 ? -c10 : c10;
    int len = snprintf(buf, n, "%s%d.%d\n", c10 < 0 ? "-" : "", mag / 10, mag % 10);
    if (len < 0) return len;
    len = (int)MIN((size_t)len, n ? n - 1 : 0);
    f->pos += len;
    return len;
}

static const struct dev_ops thermal_ops = { .read = thermal_read, .ioctl = thermal_ioctl };

static int radio_thermal_init(void)
{
    /* Keep Wi-Fi/BLE/RF powered OFF at boot until explicitly requested */
    radio_hw_power(false);
    dev_register("radio", &radio_ops, NULL, DEV_F_LOCAL_ONLY);
    return dev_register("thermal", &thermal_ops, NULL, DEV_F_LOCAL_ONLY);
}
driver_initcall(radio_thermal_init);
