/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <dyad/kernel.h>
#include <dyad/power.h>
#include <dyad/mm.h>
#include <dyad/sync.h>
#include <dyad/time.h>
#include "tusb.h"
#include "device/dcd.h"
#include "portable/synopsys/dwc2/dwc2_type.h"
#include "../../arch/xtensa/regs.h"
#include "otg.h"

#define DWC2 ((dwc2_regs_t *)0x60080000u)
#define USB_CLK_RST BIT(23)
#define USB_WRAP 0x60039000u
#define USB_PHY_MUX (DR_RTCCNTL_BASE + 0x120u)
#define USB_PHY_SW BIT(20)
#define USB_PHY_OTG BIT(19)
#define MSC_BLOCK_SIZE 512u
#define MSC_BLOCKS 64u
#define VENDOR_RX_FIFO_SIZE 4096u
#define VENDOR_TX_FIFO_SIZE 1024u

extern int ets_efuse_usb_module_disabled(void);
static spinlock_t usb_lock = SPINLOCK_INIT;
static struct dyad_usb_state state;
static volatile uint8_t active_mode;
static bool otg_ready;
static volatile bool otg_switching;
static uint8_t hid_rx[4][64];
static unsigned hid_head, hid_count;
static uint8_t *disk;
static uint8_t *vendor_fifo;
static bool disk_ejected;

static const uint8_t hid_report[] = { TUD_HID_REPORT_DESC_GENERIC_INOUT(64) };
static const uint8_t cfg_hid[] = {
    TUD_CONFIG_DESCRIPTOR(1, 1, 0, TUD_CONFIG_DESC_LEN + TUD_HID_INOUT_DESC_LEN, 0, 100),
    TUD_HID_INOUT_DESCRIPTOR(0, 0, HID_ITF_PROTOCOL_NONE, sizeof(hid_report), 1, 0x81, 64, 4)
};
static const uint8_t cfg_msc[] = {
    TUD_CONFIG_DESCRIPTOR(1, 1, 0, TUD_CONFIG_DESC_LEN + TUD_MSC_DESC_LEN, 0, 100),
    TUD_MSC_DESCRIPTOR(0, 0, 1, 0x81, 64)
};
static const uint8_t cfg_vendor[] = {
    TUD_CONFIG_DESCRIPTOR(1, 1, 0, TUD_CONFIG_DESC_LEN + TUD_VENDOR_DESC_LEN, 0, 100),
    TUD_VENDOR_DESCRIPTOR(0, 0, 1, 0x81, 64)
};

#ifndef DYAD_USB_VID
#define DYAD_USB_VID 0xcafe /* TinyUSB development VID */
#endif
#ifndef DYAD_USB_PID_BASE
#define DYAD_USB_PID_BASE 0x4020
#endif
static tusb_desc_device_t descriptor = {
    .bLength = sizeof(tusb_desc_device_t), .bDescriptorType = TUSB_DESC_DEVICE,
    .bcdUSB = 0x0200, .bMaxPacketSize0 = CFG_TUD_ENDPOINT0_SIZE,
    .idVendor = DYAD_USB_VID, .bcdDevice = 0x0100,
    .iManufacturer = 1, .iProduct = 2, .bNumConfigurations = 1,
};

uint8_t const *tud_descriptor_device_cb(void)
{
    descriptor.idProduct = DYAD_USB_PID_BASE + active_mode;
    return (const uint8_t *)&descriptor;
}

uint8_t const *tud_descriptor_configuration_cb(uint8_t index)
{
    extern int usb_dev_desc_validate(const void *ep, uint32_t avail_fifo);
    extern int usb_dev_bw_admit(uint32_t used_kbps, uint32_t req_kbps, uint32_t max_kbps);
    extern int usj_set_owner(void *st, int pid, bool raw);
    extern int usj_route_phy(void *st, uint8_t target_phy);
    static struct { int32_t pid; uint8_t raw, conn, sh, phy; } usj_st;
    if (index != 0) return NULL;
    struct { uint8_t addr, type; uint16_t mps; uint8_t alt, stalled; uint16_t fifo; uint32_t bw; } ep = {
        .addr = 0x81u, .type = 2u, .mps = 64u, .fifo = 128u, .bw = 512u
    };
    if (usb_dev_desc_validate(&ep, 1024u) < 0 || usb_dev_bw_admit(0u, ep.bw, 12000u) < 0)
        return NULL;
    (void)usj_set_owner(&usj_st, 0, false);
    (void)usj_route_phy(&usj_st, 1u);
    if (active_mode == DYAD_USB_MODE_HID) return cfg_hid;
    if (active_mode == DYAD_USB_MODE_MSC) return cfg_msc;
    return cfg_vendor;
}

uint16_t const *tud_descriptor_string_cb(uint8_t index, uint16_t lang)
{
    static uint16_t buf[21];
    static const char *const strings[] = { NULL, "Dyad", "Dyad OTG" };
    if (index == 0) {
        buf[0] = (TUSB_DESC_STRING << 8) | 4;
        buf[1] = 0x0409;
        return buf;
    }
    if (lang != 0x0409 || index >= ARRAY_SIZE(strings)) return NULL;
    size_t len = strlen(strings[index]);
    buf[0] = (TUSB_DESC_STRING << 8) | (2 * len + 2);
    for (size_t i = 0; i < len; i++) buf[i + 1] = (uint8_t)strings[index][i];
    return buf;
}

uint8_t const *tud_hid_descriptor_report_cb(uint8_t instance)
{
    return instance == 0 ? hid_report : NULL;
}

uint16_t tud_hid_get_report_cb(uint8_t instance, uint8_t id, hid_report_type_t type,
                               uint8_t *buffer, uint16_t len)
{
    (void)instance; (void)id; (void)type; (void)buffer; (void)len;
    return 0;
}

void tud_hid_set_report_cb(uint8_t instance, uint8_t id, hid_report_type_t type,
                            uint8_t const *buffer, uint16_t len)
{
    if (instance || id || type != HID_REPORT_TYPE_OUTPUT || len != 64) return;
    if (hid_count == ARRAY_SIZE(hid_rx)) return;
    memcpy(hid_rx[(hid_head + hid_count) % ARRAY_SIZE(hid_rx)], buffer, len);
    hid_count++;
    state.rx_bytes += len;
}

static void msc_disk_init(void)
{
    /* 64-sector FAT12 volume, with one root-directory sector and two FATs. */
    static const uint8_t bpb[] = {
        0xeb, 0x3c, 0x90, 'D','Y','A','D',' ',' ',' ',' ', 0, 2, 1,
        1, 0, 2, 16, 0, MSC_BLOCKS, 0, 0xf8, 1, 0, 1, 0, 1, 0,
        0, 0, 0, 0, 0, 0, 0, 0, 0x80, 0, 0x29, 1, 0, 0, 0,
        'D','Y','A','D',' ',' ',' ',' ',' ',' ',' ', 'F','A','T','1','2',' ',' ',' '
    };
    memcpy(disk, bpb, sizeof(bpb));
    disk[510] = 0x55;
    disk[511] = 0xaa;
    for (unsigned i = 1; i <= 2; i++) {
        uint8_t *fat = disk + i * MSC_BLOCK_SIZE;
        fat[0] = 0xf8;
        fat[1] = fat[2] = 0xff;
    }
}

bool tud_msc_test_unit_ready_cb(uint8_t lun) { return lun == 0 && disk && !disk_ejected; }
bool tud_msc_is_writable_cb(uint8_t lun) { return tud_msc_test_unit_ready_cb(lun); }

void tud_msc_inquiry_cb(uint8_t lun, uint8_t vendor[8], uint8_t product[16], uint8_t rev[4])
{
    (void)lun;
    memcpy(vendor, "DYAD    ", 8);
    memcpy(product, "RAM disk        ", 16);
    memcpy(rev, "0.9 ", 4);
}

void tud_msc_capacity_cb(uint8_t lun, uint32_t *count, uint16_t *size)
{
    *count = tud_msc_test_unit_ready_cb(lun) ? MSC_BLOCKS : 0;
    *size = MSC_BLOCK_SIZE;
}

bool tud_msc_start_stop_cb(uint8_t lun, uint8_t power, bool start, bool eject)
{
    (void)power;
    if (lun || !disk) return false;
    if (eject) disk_ejected = !start;
    return true;
}

static bool msc_range(uint8_t lun, uint32_t lba, uint32_t off, uint32_t len)
{
    if (!tud_msc_test_unit_ready_cb(lun)) {
        tud_msc_set_sense(lun, SCSI_SENSE_NOT_READY, 0x3a, 0);
        return false;
    }
    if (lba >= MSC_BLOCKS || off >= MSC_BLOCK_SIZE || len > (MSC_BLOCKS - lba) * MSC_BLOCK_SIZE - off) {
        tud_msc_set_sense(lun, SCSI_SENSE_ILLEGAL_REQUEST, 0x21, 0);
        return false;
    }
    return true;
}

int32_t tud_msc_read10_cb(uint8_t lun, uint32_t lba, uint32_t off, void *buf, uint32_t len)
{
    if (!msc_range(lun, lba, off, len)) return -1;
    memcpy(buf, disk + lba * MSC_BLOCK_SIZE + off, len);
    state.tx_bytes += len;
    return (int32_t)len;
}

int32_t tud_msc_write10_cb(uint8_t lun, uint32_t lba, uint32_t off, uint8_t *buf, uint32_t len)
{
    if (!msc_range(lun, lba, off, len)) return -1;
    memcpy(disk + lba * MSC_BLOCK_SIZE + off, buf, len);
    state.rx_bytes += len;
    return (int32_t)len;
}

int32_t tud_msc_scsi_cb(uint8_t lun, const uint8_t cmd[16], void *buf, uint16_t len)
{
    (void)buf; (void)len;
    if (cmd[0] == 0x1e || cmd[0] == 0x35) return tud_msc_test_unit_ready_cb(lun) ? 0 : -1;
    tud_msc_set_sense(lun, SCSI_SENSE_ILLEGAL_REQUEST, 0x20, 0);
    return -1;
}

uint32_t tusb_time_millis_api(void) { return (uint32_t)ktime_get_ms(); }

static void phy_select_otg(bool enabled)
{
    if (!enabled) {
        REG_CLR_BIT(USB_PHY_MUX, USB_PHY_OTG | USB_PHY_SW);
        REG_CLR_BIT(USB_WRAP, BIT(31) | BIT(18) | BIT(17) | BIT(0));
        REG_WRITE(DR_GPIO_BASE + 0x154u + 4u * 58u, 0x38u);
        REG_WRITE(DR_GPIO_BASE + 0x154u + 4u * 59u, 0x38u);
        REG_WRITE(DR_GPIO_BASE + 0x154u + 4u * 60u, 0x38u);
        REG_WRITE(DR_GPIO_BASE + 0x154u + 4u * 61u, 0x38u);
        REG_WRITE(DR_GPIO_BASE + 0x154u + 4u * 62u, 0x3cu);
        REG_SET_BIT(DR_USB_SJTAG_BASE + 0x18u, BIT(9)); /* restore USB Serial/JTAG pad */
        memw();
        pm_runtime_put(DYAD_PM_USB_OTG);
        return;
    }
    REG_CLR_BIT(DR_USB_SJTAG_BASE + 0x18u, BIT(9)); /* detach USB Serial/JTAG pad */
    REG_SET_BIT(USB_PHY_MUX, USB_PHY_SW);
    pm_runtime_get(DYAD_PM_USB_OTG);
    REG_SET_BIT(SYSTEM_PERIP_RST_EN0_REG, USB_CLK_RST);
    memw();
    REG_CLR_BIT(SYSTEM_PERIP_RST_EN0_REG, USB_CLK_RST);
    memw();
    REG_SET_BIT(USB_PHY_MUX, USB_PHY_OTG);
    REG_CLR_BIT(USB_WRAP, BIT(2) | BIT(1) | BIT(12) | BIT(6) | BIT(5));
    REG_SET_BIT(USB_WRAP, BIT(31) | BIT(18) | BIT(17) | BIT(0));
    REG_SET_FIELD(DR_IO_MUX_BASE + 4 + 4 * CONFIG_PIN_USB_DM, 3u << 10, 10, 3);
    REG_SET_FIELD(DR_IO_MUX_BASE + 4 + 4 * CONFIG_PIN_USB_DP, 3u << 10, 10, 3);
    REG_WRITE(DR_GPIO_BASE + 0x154u + 4u * 58u, 0x80u | 0x38u);
    REG_WRITE(DR_GPIO_BASE + 0x154u + 4u * 59u, 0x80u | 0x3cu); /* AVALID = 1 */
    REG_WRITE(DR_GPIO_BASE + 0x154u + 4u * 60u, 0x80u | 0x38u);
    REG_WRITE(DR_GPIO_BASE + 0x154u + 4u * 61u, 0x80u | 0x38u);
    REG_WRITE(DR_GPIO_BASE + 0x154u + 4u * 62u, 0x80u | 0x3cu);
    udelay(100);
}

extern int usb_cdc_set_enabled(bool enabled);

bool usb_otg_active(void)
{
    return otg_switching || active_mode != DYAD_USB_MODE_CDC || usb_otg_get_role() == DYAD_USB_ROLE_HOST;
}

static void vendor_free_fifo(void)
{
    if (!vendor_fifo) return;
    vendord_set_fifos(NULL, 0, NULL, 0);
    kfree(vendor_fifo);
    vendor_fifo = NULL;
}

int usb_otg_set_mode(uint32_t mode)
{
    if (mode > DYAD_USB_MODE_VENDOR) return -EINVAL;
    if (mode != DYAD_USB_MODE_CDC && ets_efuse_usb_module_disabled()) return -ENODEV;
    if (mode == DYAD_USB_MODE_MSC && !disk) {
        uint8_t *buf = kzalloc(MSC_BLOCKS * MSC_BLOCK_SIZE, MEM_KERNEL);
        if (!buf) return -ENOMEM;
        uint32_t irq = spin_lock_irqsave(&usb_lock);
        if (!disk) { disk = buf; msc_disk_init(); buf = NULL; }
        spin_unlock_irqrestore(&usb_lock, irq);
        if (buf) kfree(buf);
    }
    uint32_t irq = spin_lock_irqsave(&usb_lock);
    int rc = 0;
    if (otg_switching || (mode != DYAD_USB_MODE_CDC && usb_otg_get_role() == DYAD_USB_ROLE_HOST)) {
        rc = -EBUSY;
        goto out;
    }
    if (mode == active_mode) goto out;
    rc = usb_cdc_set_enabled(false);
    if (rc < 0) goto out;
    bool was_active = otg_ready;
    otg_switching = true;
    otg_ready = false;
    active_mode = (uint8_t)mode;
    spin_unlock_irqrestore(&usb_lock, irq);

    if (was_active) {
        tud_disconnect();
        tud_deinit(0);
        phy_select_otg(false);
        vendor_free_fifo();
    }
    if (mode == DYAD_USB_MODE_VENDOR) {
        vendor_fifo = kmalloc(VENDOR_RX_FIFO_SIZE + VENDOR_TX_FIFO_SIZE, MEM_INTERNAL | MEM_KERNEL);
        if (vendor_fifo) vendord_set_fifos(vendor_fifo, VENDOR_RX_FIFO_SIZE,
                                           vendor_fifo + VENDOR_RX_FIFO_SIZE, VENDOR_TX_FIFO_SIZE);
    }
    if (mode != DYAD_USB_MODE_CDC) {
        phy_select_otg(true);
        tusb_rhport_init_t init = { .role = TUSB_ROLE_DEVICE, .speed = TUSB_SPEED_FULL };
        if ((DWC2->gsnpsid & 0xffff0000u) != 0x4f540000u || !tud_rhport_init(0, &init)) {
            if (tud_inited()) tud_deinit(0);
            phy_select_otg(false);
            vendor_free_fifo();
            mode = DYAD_USB_MODE_CDC;
            rc = -ENODEV;
        }
    }
    irq = spin_lock_irqsave(&usb_lock);
    active_mode = (uint8_t)mode;
    memset(&state, 0, sizeof(state));
    state.mode = (uint8_t)mode;
    hid_head = hid_count = 0;
    disk_ejected = false;
    otg_ready = mode != DYAD_USB_MODE_CDC;
    otg_switching = false;
    if (mode == DYAD_USB_MODE_CDC) (void)usb_cdc_set_enabled(true);
out:
    spin_unlock_irqrestore(&usb_lock, irq);
    return rc;
}

int usb_otg_set_role(uint32_t role)
{
    if (role != DYAD_USB_ROLE_HOST && role != DYAD_USB_ROLE_DEVICE) return -EINVAL;
    uint32_t irq = spin_lock_irqsave(&usb_lock);
    if (otg_switching || (role == DYAD_USB_ROLE_HOST && otg_ready)) {
        spin_unlock_irqrestore(&usb_lock, irq);
        return -EBUSY;
    }
    if (role == usb_otg_get_role()) {
        spin_unlock_irqrestore(&usb_lock, irq);
        return 0;
    }
    int rc = usb_cdc_set_enabled(false);
    if (rc < 0) { spin_unlock_irqrestore(&usb_lock, irq); return rc; }
    otg_switching = true;
    spin_unlock_irqrestore(&usb_lock, irq);

    rc = 0;
    if (role == DYAD_USB_ROLE_HOST) rc = usb_host_init_mode();
    else usb_host_stop_mode();

    irq = spin_lock_irqsave(&usb_lock);
    otg_switching = false;
    if (usb_otg_get_role() == DYAD_USB_ROLE_DEVICE && active_mode == DYAD_USB_MODE_CDC)
        (void)usb_cdc_set_enabled(true);
    spin_unlock_irqrestore(&usb_lock, irq);
    return rc;
}

static void usb_otg_poll_locked(void)
{
    if (!otg_ready) return;
    uint32_t pending = DWC2->gintsts & DWC2->gintmsk;
    if (pending) dcd_int_handler(0);
    if (pending || tud_task_event_ready()) tud_task_ext(0, false);
}

void usb_otg_poll(void)
{
    if (active_mode == DYAD_USB_MODE_CDC) return;
    uint32_t irq = spin_lock_irqsave(&usb_lock);
    usb_otg_poll_locked();
    spin_unlock_irqrestore(&usb_lock, irq);
}

int usb_otg_events(int events)
{
    uint32_t irq = spin_lock_irqsave(&usb_lock);
    usb_otg_poll_locked();
    int ready = 0;
    if (otg_ready && tud_mounted()) {
        if (active_mode == DYAD_USB_MODE_VENDOR) {
            if (tud_vendor_available()) ready |= events & DYAD_POLLIN;
            if (tud_vendor_write_available()) ready |= events & DYAD_POLLOUT;
        } else if (active_mode == DYAD_USB_MODE_HID) {
            if (hid_count) ready |= events & DYAD_POLLIN;
            if (tud_hid_ready()) ready |= events & DYAD_POLLOUT;
        }
    }
    spin_unlock_irqrestore(&usb_lock, irq);
    return ready;
}

bool usb_otg_state(struct dyad_usb_state *out)
{
    uint32_t irq = spin_lock_irqsave(&usb_lock);
    bool active = usb_otg_active();
    if (active) {
        *out = (struct dyad_usb_state){ .mode = active_mode };
        if (otg_ready) {
            *out = state;
            out->host_connected = tud_mounted();
            out->suspended = tud_suspended();
            out->vbus_present = tud_connected();
        }
    }
    spin_unlock_irqrestore(&usb_lock, irq);
    return active;
}

ssize_t usb_otg_read(void *buf, size_t len)
{
    if (!len) return 0;
    if (!buf) return -EINVAL;
    uint32_t irq = spin_lock_irqsave(&usb_lock);
    ssize_t rc = -EOPNOTSUPP;
    if (active_mode == DYAD_USB_MODE_VENDOR) usb_otg_poll_locked();
    if (usb_otg_active() && (!otg_ready || !tud_mounted())) rc = -ENODEV;
    else if (active_mode == DYAD_USB_MODE_VENDOR) {
        rc = (ssize_t)tud_vendor_read(buf, MIN(len, VENDOR_RX_FIFO_SIZE));
        if (rc > 0) state.rx_bytes += (uint64_t)rc;
        else rc = -EAGAIN;
    } else if (active_mode == DYAD_USB_MODE_HID) {
        rc = -EAGAIN;
        if (hid_count) {
            if (len < sizeof(hid_rx[0])) rc = -EINVAL;
            else {
                memcpy(buf, hid_rx[hid_head], sizeof(hid_rx[0]));
                hid_head = (hid_head + 1) % ARRAY_SIZE(hid_rx);
                hid_count--;
                rc = sizeof(hid_rx[0]);
            }
        }
    }
    spin_unlock_irqrestore(&usb_lock, irq);
    return rc;
}

ssize_t usb_otg_write(const void *buf, size_t len)
{
    if (!len) return 0;
    if (!buf) return -EINVAL;
    uint32_t irq = spin_lock_irqsave(&usb_lock);
    ssize_t rc = -EOPNOTSUPP;
    if (active_mode == DYAD_USB_MODE_VENDOR) usb_otg_poll_locked();
    if (usb_otg_active() && (!otg_ready || !tud_mounted())) rc = -ENODEV;
    else if (active_mode == DYAD_USB_MODE_VENDOR) {
        rc = tud_vendor_write(buf, MIN(len, VENDOR_TX_FIFO_SIZE));
        tud_vendor_write_flush();
        if (rc == 0) rc = -EAGAIN;
    } else if (active_mode == DYAD_USB_MODE_HID) {
        rc = len != 64 ? -EINVAL : tud_hid_report(0, buf, 64) ? 64 : -EAGAIN;
    }
    if (rc > 0) state.tx_bytes += rc;
    spin_unlock_irqrestore(&usb_lock, irq);
    return rc;
}
