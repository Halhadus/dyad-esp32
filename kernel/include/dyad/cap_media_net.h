/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Display/Camera (§19), TWAI/CAN (§20), SDMMC/SDIO (§21), USB Device (§22),
 * USB Host (§23), and USB Serial/JTAG (§24) hardware capability primitives. */
#ifndef DYAD_CAP_MEDIA_NET_H
#define DYAD_CAP_MEDIA_NET_H

#include <dyad/kernel.h>

/* §19 Display & Camera */
struct dyad_fb_desc {
    uint32_t buf_id;
    uint16_t width;
    uint16_t height;
    uint16_t stride;
    uint8_t  bpp;
    uint8_t  fmt;
    uint32_t frame_seq;
    uint32_t missed_frames;
    uint64_t start_ts_us;
    uint64_t end_ts_us;
};
int  fb_desc_validate(const struct dyad_fb_desc *d);
int  fb_psram_bw_admit(uint32_t width, uint32_t height, uint8_t bpp, uint32_t fps, uint32_t avail_kbps);

/* §20 TWAI/CAN */
struct dyad_can_filter {
    uint32_t id;
    uint32_t mask;
    uint8_t  ext;
    uint8_t  rtr;
    uint16_t reserved;
};
enum dyad_can_state { CAN_ST_ACTIVE = 0, CAN_ST_WARN = 1, CAN_ST_PASSIVE = 2, CAN_ST_BUS_OFF = 3 };
struct dyad_can_diag {
    uint8_t  state;
    uint8_t  tx_err;
    uint8_t  rx_err;
    uint8_t  reserved;
    uint32_t arb_lost;
    uint32_t rx_ovf;
    uint32_t tx_done;
};
bool can_filter_match(const struct dyad_can_filter *f, uint32_t id, bool ext, bool rtr);
int  can_update_err_state(struct dyad_can_diag *d, uint8_t tec, uint8_t rec);
uint32_t can_bus_util_pct(uint32_t frames_per_s, uint32_t avg_bits, uint32_t bps);

/* §21 SDMMC & SDIO */
struct dyad_sd_card_geom {
    uint64_t capacity_bytes;
    uint32_t block_size;
    uint32_t erase_blocks;
    uint8_t  bus_width;    /* 1, 4, 8 */
    uint8_t  is_mmc;
    uint8_t  wp;
    uint8_t  cd;
};
struct dyad_sdio_func {
    uint8_t  fn_num;
    uint8_t  enabled;
    uint16_t block_size;
    uint32_t irq_count;
    int32_t  owner_pid;
};
int  sdio_cmd52_pack(uint8_t fn, uint32_t reg, uint8_t val, bool wr, uint32_t *arg_out);
int  sd_geom_validate(const struct dyad_sd_card_geom *g);

/* §22 USB OTG Device Mode */
struct dyad_usb_ep_desc {
    uint8_t  ep_addr;
    uint8_t  type;       /* 0=ctrl, 1=isoch, 2=bulk, 3=int */
    uint16_t mps;
    uint8_t  alt;
    uint8_t  stalled;
    uint16_t fifo_bytes;
    uint32_t bw_kbps;
};
int  usb_dev_desc_validate(const struct dyad_usb_ep_desc *ep, uint32_t avail_fifo);
int  usb_dev_bw_admit(uint32_t used_kbps, uint32_t req_kbps, uint32_t max_kbps);

/* §23 USB OTG Host Mode */
struct dyad_usb_host_port {
    uint8_t  port;
    uint8_t  connected;
    uint8_t  enabled;
    uint8_t  powered;
    uint8_t  suspended;
    uint8_t  addr;
    uint16_t max_ma;
    uint8_t  quarantined;
    uint8_t  reserved[3];
};
int  usb_host_power_admit(uint32_t used_ma, uint32_t req_ma, uint32_t budget_ma);
int  usb_host_nak_backoff_us(uint32_t retry);

/* §24 USB Serial/JTAG */
struct dyad_usj_state {
    int32_t owner_pid;
    uint8_t raw_mode;
    uint8_t connected;
    uint8_t sleep_hold;
    uint8_t phy_route; /* 0=USJ, 1=OTG */
};
int  usj_set_owner(struct dyad_usj_state *st, int pid, bool raw);
int  usj_route_phy(struct dyad_usj_state *st, uint8_t target_phy);

#endif
