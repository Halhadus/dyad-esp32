/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <dyad/kernel.h>
#include <dyad/dev.h>
#include <uapi/dyad/ioctl.h>
#include "../arch/xtensa/regs.h"

extern int ets_efuse_secure_boot_enabled(void);
extern int ets_efuse_cache_encryption_enabled(void);
extern int ets_efuse_get_key_purpose(int block);
extern int ets_efuse_security_download_modes_enabled(void);
extern int ets_efuse_download_modes_disabled(void);
int efuse_get_chip_rev(uint8_t *major, uint8_t *minor);

#define EFUSE_DIS_USB_OTG         BIT(13)
#define EFUSE_DIS_PAD_JTAG        BIT(19)
#define EFUSE_DIS_USB_JTAG        BIT(22)
#define EFUSE_DIS_USB_SERIAL_JTAG BIT(23)
#define EFUSE_STRAP_JTAG_SEL      BIT(24)

IRAM_ATTR bool efuse_jtag_uses_strap(void)
{
    uint32_t repeat2 = REG_READ(EFUSE_RD_REPEAT_DATA2);
    return (repeat2 & (EFUSE_STRAP_JTAG_SEL | EFUSE_DIS_USB_JTAG)) == EFUSE_STRAP_JTAG_SEL &&
           (REG_READ(EFUSE_RD_REPEAT_DATA0) & EFUSE_DIS_PAD_JTAG) == 0u;
}

int efuse_get_mac(uint8_t mac[6])
{
    uint32_t lo = REG_READ(EFUSE_RD_MAC_SPI_SYS_0);
    uint32_t hi = REG_READ(EFUSE_RD_MAC_SPI_SYS_1);
    mac[0] = (uint8_t)(hi >> 8);
    mac[1] = (uint8_t)(hi);
    mac[2] = (uint8_t)(lo >> 24);
    mac[3] = (uint8_t)(lo >> 16);
    mac[4] = (uint8_t)(lo >> 8);
    mac[5] = (uint8_t)(lo);
    return 0;
}

static int efuse_ioctl(void *priv, struct vfs_file *f, uint32_t cmd, void *arg)
{
    (void)priv; (void)f;
    if (cmd != DYAD_EFUSE_INFO || !arg) return -ENOTTY;
    struct dyad_efuse_info *info = arg;
    memset(info, 0, sizeof(*info));
    efuse_get_mac(info->mac);
    info->secure_boot = ets_efuse_secure_boot_enabled() ? 1 : 0;
    info->wafer_version = (uint32_t)efuse_get_chip_rev(NULL, NULL);
    info->chip_rev = (uint8_t)MIN(info->wafer_version, UINT8_MAX);
    uint32_t repeat0 = REG_READ(EFUSE_RD_REPEAT_DATA0);
    uint32_t repeat1 = REG_READ(EFUSE_RD_REPEAT_DATA1);
    uint32_t repeat2 = REG_READ(EFUSE_RD_REPEAT_DATA2);
    info->flash_crypt_cnt = (uint8_t)((repeat1 >> 18) & 7u);
    for (int i = 0; i < 6; i++)
        info->key_purpose[i] = (uint8_t)ets_efuse_get_key_purpose(i + 4);
    info->dis_usb_jtag = (repeat2 & EFUSE_DIS_USB_JTAG) != 0;
    info->dis_usb_serial_jtag = (repeat2 & EFUSE_DIS_USB_SERIAL_JTAG) != 0;
    info->dis_usb_otg = (repeat0 & EFUSE_DIS_USB_OTG) != 0;
    info->dis_download_mode = ets_efuse_download_modes_disabled() ? 1 : 0;
    info->secure_download = ets_efuse_security_download_modes_enabled() ? 1 : 0;
    extern bool efuse_fw_compat(uint16_t fw_min_rev, uint16_t chip_rev);
    extern int efuse_check_provision(const void *f, bool want_write);
    struct { uint16_t blk, boff, blen; uint8_t ro, purp; } fdesc = { 0u, 0u, 8u, 1u, 0u };
    (void)efuse_fw_compat(0u, info->chip_rev);
    (void)efuse_check_provision(&fdesc, false);
    return 0;
}

static const struct dev_ops efuse_ops = { .ioctl = efuse_ioctl };

/* Shared ESP32-S3 silicon revision & errata source of truth */
#define EFUSE_RD_MAC_SPI_SYS_3 (DR_EFUSE_BASE + 0x0050u)
#define EFUSE_RD_MAC_SPI_SYS_5 (DR_EFUSE_BASE + 0x0058u)
#define DYAD_ERRATA_ADC2_DMA   BIT(0)
#define DYAD_ERRATA_GDMA_ALIGN BIT(1)

int efuse_get_chip_rev(uint8_t *major, uint8_t *minor)
{
    uint32_t r3 = REG_READ(EFUSE_RD_MAC_SPI_SYS_3);
    uint32_t r5 = REG_READ(EFUSE_RD_MAC_SPI_SYS_5);
    uint8_t maj = (uint8_t)((r5 >> 24) & 0x3u);
    uint8_t min = (uint8_t)(((r3 >> 18) & 0x7u) | (((r5 >> 23) & 0x1u) << 3));
    if (major) *major = maj;
    if (minor) *minor = min;
    return (int)maj * 100 + (int)min;
}

uint32_t efuse_errata_flags(void)
{
    /* ESP32-S3 ADC2 continuous DMA instability applies across current S3 silicon revisions */
    return DYAD_ERRATA_ADC2_DMA | DYAD_ERRATA_GDMA_ALIGN;
}

uint32_t efuse_get_secure_ver(void)
{
    /* ESP32-S3 EFUSE_RD_REPEAT_DATA3[29:14]: 16-bit monotonic anti-rollback bitfield */
    uint32_t bits = (REG_READ(EFUSE_RD_REPEAT_DATA3) >> 14) & 0xffffu;
    return (uint32_t)__builtin_popcount(bits);
}

static int efuse_dev_init(void)
{
    uint8_t maj = 0, min = 0;
    (void)efuse_get_chip_rev(&maj, &min);
    klog_info("efuse", "ESP32-S3 rev v%u.%u errata=0x%x",
              (unsigned)maj, (unsigned)min, (unsigned)efuse_errata_flags());
    return dev_register("efuse", &efuse_ops, NULL, DEV_F_LOCAL_ONLY);
}
driver_initcall(efuse_dev_init);
