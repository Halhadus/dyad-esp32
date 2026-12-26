/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Stateful Media, Connectivity & Storage Session Managers:
 * §19 LCD/CAM, §20 TWAI/CAN, §21 SDMMC/SDIO, §22 USB Device, §23 USB Host,
 * §24 USB Serial/JTAG, §27 Wireless/BLE HCI, §30 Flash/PSRAM, §31 Block. */
#ifndef DYAD_HW_MEDIA_H
#define DYAD_HW_MEDIA_H

#include <dyad/kernel.h>

#define HWM_MAX_SLOTS 8u

/* §19 LCD/CAM Display & Camera */
int hwm_disp_open(uint16_t w, uint16_t h, uint16_t stride, uint8_t fmt, uint32_t pclk_hz, int pid, uint32_t *sid_out);
int hwm_disp_flip(uint32_t sid, uint32_t buf_id, bool te_wait, uint32_t *seq_out, uint32_t *rel_buf_out);
int hwm_disp_underrun(uint32_t sid, uint32_t *cnt_out);
int hwm_cam_open(uint16_t w, uint16_t h, uint8_t fmt, uint32_t xclk_hz, uint8_t starv_pol, int pid, uint32_t *sid_out);
int hwm_cam_frame(uint32_t sid, uint32_t bytes, uint64_t ts_us, bool partial, uint32_t *seq_out, uint32_t *drops_out);
int hwm_lcdcam_arbitrate(uint8_t mode, int pid);

/* §20 TWAI/CAN */
int hwm_can_open(uint32_t bitrate, uint8_t mode, uint32_t flt_id, uint32_t flt_mask, int pid, uint32_t *sid_out);
int hwm_can_tx(uint32_t sid, uint32_t id, uint8_t dlc, uint8_t prio, bool oneshot, uint32_t *done_out);
int hwm_can_err(uint32_t sid, bool arb_lost, bool rx_ovf, bool bus_off, uint8_t *state_out);
int hwm_can_recover(uint32_t sid, uint32_t *rec_out);

/* §21 SDMMC/SDIO */
int hwm_sd_open(uint8_t width, uint32_t hz, uint8_t timing, bool emmc, int pid, uint32_t *sid_out);
int hwm_sd_cmd(uint32_t sid, uint8_t cmd, uint32_t blocks, bool crc_err, bool wp, uint32_t *xfer_out);
int hwm_sd_hot_remove(uint32_t sid, uint32_t *gen_out);
int hwm_sdio_fn(uint8_t fn, uint16_t blk_sz, int pid, uint32_t *irq_cnt_out);

/* §22 USB Device & §23 USB Host & §24 USB Serial/JTAG */
int hwm_usbd_ep_alloc(uint8_t ep, uint8_t type, uint16_t mps, bool zero_copy, int pid, uint32_t *hid_out);
int hwm_usbd_ep_op(uint32_t hid, uint8_t op, uint32_t len, uint32_t *done_out);
int hwm_usbh_claim(uint8_t dev_addr, uint8_t iface, uint8_t alt, bool iso, int pid, uint32_t *hid_out);
int hwm_usbh_xfer(uint32_t hid, uint32_t req_len, bool nak, bool stall, uint32_t *actual_out);
int hwm_usbh_hub_port(uint8_t port, bool power_on, bool disconnect, uint8_t *state_out);
int hwm_usbjtag_own(int pid, bool raw, uint32_t *phy_owner_out);

/* §27 Wireless / BLE HCI */
int hwm_wifi_open(uint8_t ch, int8_t tx_dbm, uint8_t rx_mode, uint32_t fw_bytes, int pid, uint32_t *sid_out);
int hwm_wifi_txrx(uint32_t sid, bool is_tx, uint16_t len, int8_t rssi, uint64_t ts_us, uint32_t *cnt_out);
int hwm_wifi_cal_store(uint32_t crc, uint32_t version);
int hwm_ble_hci_tx(uint8_t pkt_type, uint16_t len, uint32_t *credits_out);

/* §30 Flash/PSRAM */
int hwm_flash_region_open(uint32_t off, uint32_t len, bool excl, int pid, uint32_t *rid_out);
int hwm_flash_op(uint32_t rid, uint8_t op, uint32_t off, uint32_t len, uint32_t *wear_out);
int hwm_flash_map(uint32_t rid, bool map, uint32_t *refcnt_out);
int hwm_psram_stat(bool err_inj, uint32_t bw_kbps, uint32_t *errs_out, uint32_t *peak_bw_out);

/* §31 Block Device */
int hwm_blk_open(uint32_t dev_id, uint64_t start_lba, uint64_t count, bool rw_excl, uint8_t cache_pol, int pid, uint32_t *hid_out);
int hwm_blk_io(uint32_t hid, uint64_t lba, uint32_t secs, bool is_write, bool fua, bool err_inj, uint32_t *gen_out);
int hwm_blk_ctrl(uint32_t hid, uint8_t op, uint32_t *out0);

void hwm_release_pid(int pid);

#endif
