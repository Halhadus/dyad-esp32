/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Extended Media, CAN, SDMMC/SDIO, USB Device/Host/JTAG & Wireless (§19-§24, §27). */
#ifndef DYAD_HW_IOEXT_H
#define DYAD_HW_IOEXT_H

#include <dyad/kernel.h>

/* §19 LCD/CAM */
int hio_disp_caps(uint32_t *modes_out, uint32_t *fmts_out);
int hio_disp_cfg(uint32_t sid, uint32_t pclk_hz, uint32_t total_px, uint8_t pol, uint8_t fmt, uint32_t *refresh_mhz_out);
int hio_disp_fb(uint32_t sid, uint32_t fb_addr, bool is_export, uint32_t bl_pwm, uint32_t *id_out);
int hio_disp_xfer(uint32_t sid, uint16_t x, uint16_t y, uint16_t w, uint16_t h, bool cmd_mode, bool te_in, uint32_t *missed_out);
int hio_disp_suspend(uint32_t sid, bool susp, uint32_t *state_out);
int hio_cam_cfg(uint32_t sid, uint8_t fmt, uint8_t reorder, uint8_t trig, uint32_t max_len, uint32_t *line_ev_out);
int hio_cam_queue(uint32_t sid, uint32_t target_frames, uint8_t pipe_dst, bool release, uint32_t *qcnt_out);

/* §20 TWAI/CAN */
int hio_can_caps(uint32_t *max_bps, uint32_t *modes_out);
int hio_can_timing(uint32_t req_bps, uint8_t retry_pol, uint32_t *actual_bps, uint32_t *util_permil);
int hio_can_queue(uint32_t sid, uint32_t sched_us, uint8_t consumers, bool rx_push, uint32_t *cnt_out);
int hio_can_xcvr(uint32_t sid, bool standby, bool wake_en, uint32_t *st_out);

/* §21 SDMMC/SDIO */
int hio_sd_caps(uint32_t *caps_out, uint32_t *funcs_out);
int hio_sd_cmd_grp(uint32_t sid, uint8_t cmd, bool is_acmd, bool sg, uint32_t bytes, uint32_t *done_out);
int hio_sd_ctl(uint32_t sid, uint8_t op, bool val, uint32_t *st_out);
int hio_sdio_cmd53(uint8_t fn, uint32_t addr, uint32_t len, bool is_write, uint32_t *q_out);

/* §22 USB Device */
int hio_usbd_caps(uint32_t *eps_out, uint32_t *fifo_b_out);
int hio_usbd_ctl(uint8_t op, uint32_t arg0, uint32_t arg1, uint32_t *out0);
int hio_usbd_ep_q(uint8_t ep, uint32_t len, bool short_pkt, bool iso, uint32_t *bw_kbps_out);
int hio_usbd_evt(uint8_t evt_kind, uint32_t sof_ts, uint32_t *mask_out);

/* §23 USB Host */
int hio_usbh_caps(uint32_t *ch_out, uint32_t *ports_out);
int hio_usbh_ch(uint8_t ch, uint8_t xfer_type, uint32_t len, bool cancel, bool quar, uint32_t *state_out);
int hio_usbh_hub(uint8_t port, uint8_t dev_addr, bool vbus_on, bool enum_step, uint32_t *topo_out);
int hio_usbh_sched(uint32_t bw_kbps, uint32_t sof_us, bool susp, uint32_t *rem_bw_out);

/* §24 USB Serial/JTAG */
int hio_usbjtag_io(uint32_t bytes, bool is_tx, bool conn, bool sleep_lock, uint32_t *q_out);

/* §27 Wireless / BLE HCI */
int hio_rf_caps(uint32_t *wifi_caps, uint32_t *ble_caps);
int hio_rf_ctl(uint8_t op, uint32_t arg0, uint32_t arg1, uint32_t *out0);
int hio_rf_mac_flt(uint32_t mac_lo, uint32_t mac_hi, uint32_t flt_mask, uint32_t *coex_out);
int hio_rf_err(uint8_t err_kind, bool reset, uint32_t *rec_out);
int hio_ble_hci_meta(uint16_t conn_iv_us, uint32_t buf_id, bool release, uint32_t *owned_out);

void hio_release_pid(int pid);

#endif
