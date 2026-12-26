/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <assert.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define HOST_TEST 1
#include <dyad/hw_media.h>

uint64_t ktime_get_us(void) { static uint64_t t = 5000; t += 100; return t; }
void *kzalloc(size_t n, uint32_t fl) { (void)fl; return calloc(1, n); }
void kfree(void *p) { free(p); }
uint32_t arch_irq_save(void) { return 0; }
void arch_irq_restore(uint32_t s) { (void)s; }
void arch_cpu_relax(void) {}
uint32_t arch_xchg32(volatile uint32_t *p, uint32_t v) { uint32_t o = *p; *p = v; return o; }

int main(void)
{
    uint32_t id = 0, id2 = 0, o0 = 0, o1 = 0;
    uint8_t st = 0;

    /* §19 LCD/CAM */
    assert(hwm_disp_open(320, 240, 320, 1, 16000000, 10, &id) == 0);
    assert(hwm_disp_flip(id, 1, true, &o0, &o1) == 0 && o0 == 1 && o1 == 0);
    assert(hwm_disp_flip(id, 2, false, &o0, &o1) == 0 && o0 == 2 && o1 == 1);
    assert(hwm_disp_underrun(id, &o0) == 0 && o0 == 1);
    assert(hwm_cam_open(320, 240, 2, 20000000, 1, 10, &id2) == 0);
    assert(hwm_cam_frame(id2, 153600, 1000, false, &o0, &o1) == 0 && o0 == 1 && o1 == 0);
    assert(hwm_cam_frame(id2, 1000, 2000, true, &o0, &o1) == 0 && o1 == 1);
    assert(hwm_lcdcam_arbitrate(1, 10) == 0);
    assert(hwm_lcdcam_arbitrate(2, 11) == -EBUSY);

    /* §20 TWAI/CAN */
    assert(hwm_can_open(500000, 0, 0x100, 0x7ff, 10, &id) == 0);
    assert(hwm_can_tx(id, 0x100, 8, 1, false, &o0) == 0 && o0 == 1);
    assert(hwm_can_err(id, true, true, true, &st) == 0 && st == 2);
    assert(hwm_can_tx(id, 0x100, 8, 1, false, &o0) == -ENODEV);
    assert(hwm_can_recover(id, &o0) == 0 && o0 == 1);
    assert(hwm_can_tx(id, 0x100, 8, 1, false, &o0) == 0 && o0 == 2);

    /* §21 SDMMC/SDIO */
    assert(hwm_sd_open(4, 40000000, 1, false, 10, &id) == 0);
    assert(hwm_sd_cmd(id, 24, 4, false, true, &o0) == -EROFS);
    assert(hwm_sd_cmd(id, 17, 4, false, false, &o0) == 0 && o0 == 4);
    assert(hwm_sd_cmd(id, 17, 1, true, false, &o0) == -EIO);
    assert(hwm_sdio_fn(1, 512, 10, &o0) == 0 && o0 == 1);
    assert(hwm_sdio_fn(1, 512, 11, &o0) == -EBUSY);
    assert(hwm_sd_hot_remove(id, &o0) == 0 && o0 == 2);

    /* §22-24 USB Device/Host/JTAG */
    assert(hwm_usbd_ep_alloc(1, 2, 64, true, 10, &id) == 0);
    assert(hwm_usbd_ep_op(id, 1, 0, &o0) == 0); /* stall */
    assert(hwm_usbd_ep_op(id, 0, 64, &o0) == -EPIPE);
    assert(hwm_usbd_ep_op(id, 2, 0, &o0) == 0); /* unstall */
    assert(hwm_usbd_ep_op(id, 0, 64, &o0) == 0 && o0 == 64);
    assert(hwm_usbh_claim(2, 0, 0, false, 10, &id) == 0);
    assert(hwm_usbh_xfer(id, 32, true, false, &o0) == -EAGAIN);
    assert(hwm_usbh_xfer(id, 32, false, false, &o0) == 0 && o0 == 32);
    assert(hwm_usbh_hub_port(0, true, false, &st) == 0 && st == 1);
    assert(hwm_usbh_hub_port(0, false, true, &st) == 0 && st == 0);
    assert(hwm_usbjtag_own(10, true, &o0) == 0 && o0 == 10);
    assert(hwm_usbjtag_own(11, false, &o0) == -EBUSY);

    /* §27 Wireless / BLE HCI */
    assert(hwm_wifi_open(6, 15, 1, 4096, 10, &id) == 0);
    assert(hwm_wifi_txrx(id, true, 128, 0, 1000, &o0) == 0 && o0 == 1);
    assert(hwm_wifi_txrx(id, false, 128, -55, 2000, &o0) == 0 && o0 == 1);
    assert(hwm_wifi_cal_store(0x12345678u, 2u) == 0);
    assert(hwm_ble_hci_tx(1, 32, &o0) == 0 && o0 == 7);

    /* §30 Flash/PSRAM */
    assert(hwm_flash_region_open(0x10000, 0x2000, true, 10, &id) == 0);
    assert(hwm_flash_region_open(0x11000, 0x1000, false, 11, &id2) == -EBUSY);
    assert(hwm_flash_op(id, 1, 0, 0x1000, &o0) == 0 && o0 == 1);
    assert(hwm_flash_map(id, true, &o0) == 0 && o0 == 1);
    assert(hwm_flash_map(id, false, &o0) == 0 && o0 == 0);
    assert(hwm_psram_stat(true, 12000, &o0, &o1) == 0 && o0 == 1 && o1 == 12000);

    /* §31 Block */
    assert(hwm_blk_open(0, 0, 128, true, 1, 10, &id) == 0);
    assert(hwm_blk_open(0, 64, 32, false, 0, 11, &id2) == -EBUSY);
    assert(hwm_blk_io(id, 0, 4, true, true, false, &o0) == 0 && o0 == 1);
    assert(hwm_blk_io(id, 0, 4, true, false, true, &o0) == -EIO);
    assert(hwm_blk_ctrl(id, 1, &o0) == 0 && o0 == 1); /* clear fault */
    assert(hwm_blk_ctrl(id, 2, &o0) == 0 && o0 == 2); /* bump media gen */

    hwm_release_pid(10);
    assert(hwm_lcdcam_arbitrate(1, 11) == 0);
    assert(hwm_usbjtag_own(11, false, &o0) == 0 && o0 == 11);

    printf("[PASS] hw_media (§19-§24, §27, §30-§31 stateful sessions, arbitration, fault recovery, PID release)\n");
    return 0;
}
