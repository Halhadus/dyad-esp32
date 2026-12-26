/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Extended Media, CAN, SDMMC/SDIO, USB Device/Host/JTAG & Wireless (§19-§24, §27).
 * Lazy-allocated on internal heap (4 B static BSS). */
#include <dyad/kernel.h>
#include <dyad/hw_ioext.h>
#include <dyad/mm.h>
#include <dyad/sync.h>
#ifndef HOST_TEST
#include <dyad/dev.h>
#include <dyad/proc.h>
#include <uapi/dyad/ioctl.h>
#endif

struct hio_state {
    uint32_t disp_refresh_mhz, disp_missed, disp_fb_seq, disp_bl, disp_susp;
    uint8_t  disp_pol, disp_fmt, cam_fmt, cam_reorder, cam_trig, cam_pipe_dst;
    uint32_t cam_line_ev, cam_qcnt, cam_max_len;
    uint32_t can_bps, can_util, can_rx_q, can_sched_us, can_xcvr_st;
    uint8_t  can_retry, can_consumers;
    uint32_t sd_done, sd_st, sdio_q[4];
    uint8_t  sd_cd, sd_pwr, sd_busy;
    uint32_t usbd_fifo_used, usbd_alt, usbd_ev_mask, usbd_sof, usbd_desc_ver, usbd_bw, usbd_conn, usbd_blk_lease;
    uint32_t usbh_ch_st[8], usbh_bw_used, usbh_sof, usbh_topo_mask, usbh_vbus_mask;
    uint8_t  usbh_susp;
    uint32_t jtag_tx_q, jtag_rx_q, jtag_conn, jtag_sleep_lock;
    uint32_t rf_state, rf_cal_cnt, rf_mac_lo, rf_mac_hi, rf_flt, rf_coex, rf_err_cnt, rf_rec_cnt, rf_rx_loans, rf_wake_cnt, rf_ts_corr;
    uint32_t ble_owned, ble_iv_us;
};

static struct hio_state *g_hio = NULL;
static spinlock_t g_hio_lock = SPINLOCK_INIT;

static XIP_TEXT struct hio_state *hio_ensure(void)
{
    if (g_hio) return g_hio;
    g_hio = kzalloc(sizeof(*g_hio), MEM_INTERNAL);
    return g_hio;
}

/* ---- §19 LCD/CAM ---- */
XIP_TEXT int hio_disp_caps(uint32_t *modes, uint32_t *fmts)
{
    if (modes) *modes = 0x7u; /* 8080, RGB, cmd */
    if (fmts) *fmts = 0xfu;   /* RGB565, RGB888, YUV, raw */
    return 0;
}

XIP_TEXT int hio_disp_cfg(uint32_t sid, uint32_t pclk_hz, uint32_t total_px, uint8_t pol, uint8_t fmt, uint32_t *ref_mhz)
{
    (void)sid;
    if (!pclk_hz || !total_px) return -EINVAL;
    uint32_t fl = spin_lock_irqsave(&g_hio_lock);
    struct hio_state *st = hio_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hio_lock, fl); return -ENOMEM; }
    uint32_t mhz = (uint32_t)(((uint64_t)pclk_hz * 1000ULL) / total_px);
    st->disp_refresh_mhz = mhz; st->disp_pol = pol; st->disp_fmt = fmt;
    if (ref_mhz) *ref_mhz = mhz;
    spin_unlock_irqrestore(&g_hio_lock, fl);
    return 0;
}

XIP_TEXT int hio_disp_fb(uint32_t sid, uint32_t fb_addr, bool is_exp, uint32_t bl_pwm, uint32_t *id_out)
{
    (void)sid;
    if (!fb_addr) return -EINVAL;
    uint32_t fl = spin_lock_irqsave(&g_hio_lock);
    struct hio_state *st = hio_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hio_lock, fl); return -ENOMEM; }
    st->disp_fb_seq++; st->disp_bl = bl_pwm;
    uint32_t id = (st->disp_fb_seq << 1) | (is_exp ? 1u : 0u);
    if (id_out) *id_out = id;
    spin_unlock_irqrestore(&g_hio_lock, fl);
    return 0;
}

XIP_TEXT int hio_disp_xfer(uint32_t sid, uint16_t x, uint16_t y, uint16_t w, uint16_t h, bool cmd_mode, bool te_in, uint32_t *missed)
{
    (void)sid; (void)x; (void)y; (void)cmd_mode;
    if (!w || !h) return -EINVAL;
    uint32_t fl = spin_lock_irqsave(&g_hio_lock);
    struct hio_state *st = hio_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hio_lock, fl); return -ENOMEM; }
    if (!te_in) st->disp_missed++;
    if (missed) *missed = st->disp_missed;
    spin_unlock_irqrestore(&g_hio_lock, fl);
    return 0;
}

XIP_TEXT int hio_disp_suspend(uint32_t sid, bool susp, uint32_t *st_out)
{
    (void)sid;
    uint32_t fl = spin_lock_irqsave(&g_hio_lock);
    struct hio_state *st = hio_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hio_lock, fl); return -ENOMEM; }
    st->disp_susp = susp ? 1u : 0u;
    if (st_out) *st_out = st->disp_susp;
    spin_unlock_irqrestore(&g_hio_lock, fl);
    return 0;
}

XIP_TEXT int hio_cam_cfg(uint32_t sid, uint8_t fmt, uint8_t reorder, uint8_t trig, uint32_t max_len, uint32_t *line_ev)
{
    (void)sid;
    uint32_t fl = spin_lock_irqsave(&g_hio_lock);
    struct hio_state *st = hio_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hio_lock, fl); return -ENOMEM; }
    st->cam_fmt = fmt; st->cam_reorder = reorder; st->cam_trig = trig;
    st->cam_max_len = max_len; st->cam_line_ev++;
    if (line_ev) *line_ev = st->cam_line_ev;
    spin_unlock_irqrestore(&g_hio_lock, fl);
    return 0;
}

XIP_TEXT int hio_cam_queue(uint32_t sid, uint32_t tgt, uint8_t dst, bool rel, uint32_t *qcnt)
{
    (void)sid;
    if (dst > 3u) return -EINVAL;
    uint32_t fl = spin_lock_irqsave(&g_hio_lock);
    struct hio_state *st = hio_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hio_lock, fl); return -ENOMEM; }
    st->cam_pipe_dst = dst;
    if (rel && st->cam_qcnt) st->cam_qcnt--;
    else if (!rel) st->cam_qcnt += tgt;
    if (qcnt) *qcnt = st->cam_qcnt;
    spin_unlock_irqrestore(&g_hio_lock, fl);
    return 0;
}

/* ---- §20 TWAI/CAN ---- */
XIP_TEXT int hio_can_caps(uint32_t *max_bps, uint32_t *modes)
{
    if (max_bps) *max_bps = 1000000u;
    if (modes) *modes = 0x7u; /* normal, listen-only, self-test */
    return 0;
}

XIP_TEXT int hio_can_timing(uint32_t req_bps, uint8_t retry, uint32_t *act_bps, uint32_t *util)
{
    if (!req_bps || req_bps > 1000000u) return -EINVAL;
    uint32_t fl = spin_lock_irqsave(&g_hio_lock);
    struct hio_state *st = hio_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hio_lock, fl); return -ENOMEM; }
    uint32_t div = 40000000u / (req_bps * 10u); if (!div) div = 1u;
    uint32_t act = 40000000u / (div * 10u);
    st->can_bps = act; st->can_retry = retry;
    st->can_util = (st->can_rx_q * 100u) / 16u;
    if (act_bps) *act_bps = act;
    if (util) *util = st->can_util;
    spin_unlock_irqrestore(&g_hio_lock, fl);
    return 0;
}

XIP_TEXT int hio_can_queue(uint32_t sid, uint32_t sched_us, uint8_t cons, bool rx_push, uint32_t *cnt)
{
    (void)sid;
    uint32_t fl = spin_lock_irqsave(&g_hio_lock);
    struct hio_state *st = hio_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hio_lock, fl); return -ENOMEM; }
    st->can_sched_us = sched_us; st->can_consumers = cons;
    if (rx_push) st->can_rx_q++;
    if (cnt) *cnt = st->can_rx_q;
    spin_unlock_irqrestore(&g_hio_lock, fl);
    return 0;
}

XIP_TEXT int hio_can_xcvr(uint32_t sid, bool standby, bool wake_en, uint32_t *st_out)
{
    (void)sid;
    uint32_t fl = spin_lock_irqsave(&g_hio_lock);
    struct hio_state *st = hio_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hio_lock, fl); return -ENOMEM; }
    st->can_xcvr_st = (standby ? 1u : 0u) | (wake_en ? 2u : 0u);
    if (st_out) *st_out = st->can_xcvr_st;
    spin_unlock_irqrestore(&g_hio_lock, fl);
    return 0;
}

/* ---- §21 SDMMC/SDIO ---- */
XIP_TEXT int hio_sd_caps(uint32_t *caps, uint32_t *funcs)
{
    if (caps) *caps = 0xfu; /* 1/4/8-bit, DDR, SG, CD */
    if (funcs) *funcs = 3u;
    return 0;
}

XIP_TEXT int hio_sd_cmd_grp(uint32_t sid, uint8_t cmd, bool is_acmd, bool sg, uint32_t bytes, uint32_t *done)
{
    (void)sid; (void)cmd; (void)is_acmd; (void)sg;
    uint32_t fl = spin_lock_irqsave(&g_hio_lock);
    struct hio_state *st = hio_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hio_lock, fl); return -ENOMEM; }
    st->sd_done += bytes;
    if (done) *done = st->sd_done;
    spin_unlock_irqrestore(&g_hio_lock, fl);
    return 0;
}

XIP_TEXT int hio_sd_ctl(uint32_t sid, uint8_t op, bool val, uint32_t *st_out)
{
    (void)sid;
    uint32_t fl = spin_lock_irqsave(&g_hio_lock);
    struct hio_state *st = hio_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hio_lock, fl); return -ENOMEM; }
    if (op == 0u) st->sd_cd = val ? 1u : 0u;
    else if (op == 1u) st->sd_pwr = val ? 1u : 0u;
    else if (op == 2u) st->sd_busy = val ? 1u : 0u;
    else st->sd_st++;
    st->sd_st = (st->sd_cd) | (st->sd_pwr << 1) | (st->sd_busy << 2);
    if (st_out) *st_out = st->sd_st;
    spin_unlock_irqrestore(&g_hio_lock, fl);
    return 0;
}

XIP_TEXT int hio_sdio_cmd53(uint8_t fn, uint32_t addr, uint32_t len, bool is_wr, uint32_t *q_out)
{
    (void)addr; (void)is_wr;
    if (fn < 1u || fn > 3u || !len) return -EINVAL;
    uint32_t fl = spin_lock_irqsave(&g_hio_lock);
    struct hio_state *st = hio_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hio_lock, fl); return -ENOMEM; }
    st->sdio_q[fn] += len;
    if (q_out) *q_out = st->sdio_q[fn];
    spin_unlock_irqrestore(&g_hio_lock, fl);
    return 0;
}

/* ---- §22 USB Device ---- */
XIP_TEXT int hio_usbd_caps(uint32_t *eps, uint32_t *fifo_b)
{
    if (eps) *eps = 7u;
    if (fifo_b) *fifo_b = 1024u;
    return 0;
}

XIP_TEXT int hio_usbd_ctl(uint8_t op, uint32_t a0, uint32_t a1, uint32_t *out0)
{
    uint32_t fl = spin_lock_irqsave(&g_hio_lock);
    struct hio_state *st = hio_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hio_lock, fl); return -ENOMEM; }
    if (op == 0u) st->usbd_alt = a0;
    else if (op == 1u) st->usbd_conn = a0;
    else if (op == 2u) st->usbd_desc_ver = a0 ? a0 : (st->usbd_desc_ver + 1u);
    else if (op == 3u) st->usbd_blk_lease = a0;
    else if (op == 4u) {
        if (a1 > 1024u || st->usbd_fifo_used > 1024u - a1) { spin_unlock_irqrestore(&g_hio_lock, fl); return -ENOSPC; }
        st->usbd_fifo_used += a1;
    } else st->usbd_fifo_used = 0u;
    if (out0) *out0 = (op == 4u) ? st->usbd_fifo_used : (op == 2u ? st->usbd_desc_ver : a0);
    spin_unlock_irqrestore(&g_hio_lock, fl);
    return 0;
}

XIP_TEXT int hio_usbd_ep_q(uint8_t ep, uint32_t len, bool short_pkt, bool iso, uint32_t *bw)
{
    (void)short_pkt; (void)iso;
    if (ep > 15u) return -EINVAL;
    uint32_t fl = spin_lock_irqsave(&g_hio_lock);
    struct hio_state *st = hio_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hio_lock, fl); return -ENOMEM; }
    uint32_t need = len / 128u + ((len % 128u) ? 1u : 0u);
    if (need > 12000u || st->usbd_bw > 12000u - need) { spin_unlock_irqrestore(&g_hio_lock, fl); return -ENOSPC; }
    st->usbd_bw += need;
    if (bw) *bw = st->usbd_bw;
    spin_unlock_irqrestore(&g_hio_lock, fl);
    return 0;
}

XIP_TEXT int hio_usbd_evt(uint8_t kind, uint32_t sof_ts, uint32_t *mask)
{
    if (kind >= 16u) return -EINVAL;
    uint32_t fl = spin_lock_irqsave(&g_hio_lock);
    struct hio_state *st = hio_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hio_lock, fl); return -ENOMEM; }
    st->usbd_ev_mask |= (1u << kind);
    st->usbd_sof = sof_ts;
    if (mask) *mask = st->usbd_ev_mask;
    spin_unlock_irqrestore(&g_hio_lock, fl);
    return 0;
}

/* ---- §23 USB Host ---- */
XIP_TEXT int hio_usbh_caps(uint32_t *ch, uint32_t *ports)
{
    if (ch) *ch = 8u;
    if (ports) *ports = 4u;
    return 0;
}

XIP_TEXT int hio_usbh_ch(uint8_t ch, uint8_t xt, uint32_t len, bool cancel, bool quar, uint32_t *st_out)
{
    (void)xt; (void)len;
    if (ch >= 8u) return -EINVAL;
    uint32_t fl = spin_lock_irqsave(&g_hio_lock);
    struct hio_state *st = hio_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hio_lock, fl); return -ENOMEM; }
    if (quar) st->usbh_ch_st[ch] = 2u;
    else if (cancel) st->usbh_ch_st[ch] = 3u;
    else st->usbh_ch_st[ch] = 1u;
    if (st_out) *st_out = st->usbh_ch_st[ch];
    spin_unlock_irqrestore(&g_hio_lock, fl);
    return 0;
}

XIP_TEXT int hio_usbh_hub(uint8_t port, uint8_t addr, bool vbus, bool enum_step, uint32_t *topo)
{
    (void)addr;
    if (port >= 4u) return -EINVAL;
    uint32_t fl = spin_lock_irqsave(&g_hio_lock);
    struct hio_state *st = hio_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hio_lock, fl); return -ENOMEM; }
    if (vbus) st->usbh_vbus_mask |= (1u << port); else st->usbh_vbus_mask &= ~(1u << port);
    if (enum_step) st->usbh_topo_mask |= (1u << port);
    if (topo) *topo = st->usbh_topo_mask;
    spin_unlock_irqrestore(&g_hio_lock, fl);
    return 0;
}

XIP_TEXT int hio_usbh_sched(uint32_t bw, uint32_t sof_us, bool susp, uint32_t *rem_bw)
{
    uint32_t fl = spin_lock_irqsave(&g_hio_lock);
    struct hio_state *st = hio_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hio_lock, fl); return -ENOMEM; }
    if (st->usbh_bw_used + bw > 12000u) { spin_unlock_irqrestore(&g_hio_lock, fl); return -ENOSPC; }
    st->usbh_bw_used += bw; st->usbh_sof = sof_us; st->usbh_susp = susp ? 1u : 0u;
    if (rem_bw) *rem_bw = 12000u - st->usbh_bw_used;
    spin_unlock_irqrestore(&g_hio_lock, fl);
    return 0;
}

/* ---- §24 USB Serial/JTAG ---- */
XIP_TEXT int hio_usbjtag_io(uint32_t bytes, bool is_tx, bool conn, bool slock, uint32_t *q_out)
{
    uint32_t fl = spin_lock_irqsave(&g_hio_lock);
    struct hio_state *st = hio_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hio_lock, fl); return -ENOMEM; }
    st->jtag_conn = conn ? 1u : 0u; st->jtag_sleep_lock = slock ? 1u : 0u;
    if (is_tx) { st->jtag_tx_q += bytes; if (q_out) *q_out = st->jtag_tx_q; }
    else { st->jtag_rx_q += bytes; if (q_out) *q_out = st->jtag_rx_q; }
    spin_unlock_irqrestore(&g_hio_lock, fl);
    return 0;
}

/* ---- §27 Wireless / BLE HCI ---- */
XIP_TEXT int hio_rf_caps(uint32_t *wifi_c, uint32_t *ble_c)
{
    if (wifi_c) *wifi_c = 0x1fu;
    if (ble_c) *ble_c = 0xfu;
    return 0;
}

XIP_TEXT int hio_rf_ctl(uint8_t op, uint32_t a0, uint32_t a1, uint32_t *out0)
{
    uint32_t fl = spin_lock_irqsave(&g_hio_lock);
    struct hio_state *st = hio_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hio_lock, fl); return -ENOMEM; }
    if (op == 0u) st->rf_state = 1u;      /* init */
    else if (op == 1u) st->rf_state = 2u; /* quiesce */
    else if (op == 2u) st->rf_state = 3u; /* sleep */
    else if (op == 3u) st->rf_cal_cnt++;  /* calibrate */
    else if (op == 4u) st->rf_rx_loans += a0;
    else if (op == 5u) st->rf_wake_cnt++;
    else st->rf_ts_corr = a1;
    if (out0) *out0 = (op == 3u) ? st->rf_cal_cnt : (op == 4u ? st->rf_rx_loans : st->rf_state);
    spin_unlock_irqrestore(&g_hio_lock, fl);
    return 0;
}

XIP_TEXT int hio_rf_mac_flt(uint32_t lo, uint32_t hi, uint32_t flt, uint32_t *coex)
{
    uint32_t fl = spin_lock_irqsave(&g_hio_lock);
    struct hio_state *st = hio_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hio_lock, fl); return -ENOMEM; }
    st->rf_mac_lo = lo; st->rf_mac_hi = hi; st->rf_flt = flt; st->rf_coex++;
    if (coex) *coex = st->rf_coex;
    spin_unlock_irqrestore(&g_hio_lock, fl);
    return 0;
}

XIP_TEXT int hio_rf_err(uint8_t kind, bool reset, uint32_t *rec)
{
    (void)kind;
    uint32_t fl = spin_lock_irqsave(&g_hio_lock);
    struct hio_state *st = hio_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hio_lock, fl); return -ENOMEM; }
    st->rf_err_cnt++;
    if (reset) { st->rf_rec_cnt++; st->rf_state = 0u; }
    if (rec) *rec = st->rf_rec_cnt;
    spin_unlock_irqrestore(&g_hio_lock, fl);
    return 0;
}

XIP_TEXT int hio_ble_hci_meta(uint16_t iv_us, uint32_t buf_id, bool rel, uint32_t *owned)
{
    (void)buf_id;
    uint32_t fl = spin_lock_irqsave(&g_hio_lock);
    struct hio_state *st = hio_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hio_lock, fl); return -ENOMEM; }
    st->ble_iv_us = iv_us;
    if (rel && st->ble_owned) st->ble_owned--;
    else if (!rel) st->ble_owned++;
    if (owned) *owned = st->ble_owned;
    spin_unlock_irqrestore(&g_hio_lock, fl);
    return 0;
}

XIP_TEXT void hio_release_pid(int pid) { (void)pid; }

#ifndef HOST_TEST
static XIP_TEXT int hwioext_ioctl(void *priv, struct vfs_file *f, uint32_t cmd, void *arg)
{
    (void)priv; (void)f;
    if (!arg) return -EINVAL;
    struct dyad_hio_req *r = arg;
    switch (cmd) {
    case DYAD_HIO_LCDCAM_OP:
        if (r->op == 0u) return hio_disp_caps(&r->out0, &r->out1);
        if (r->op == 1u) return hio_disp_cfg(r->arg0, r->arg1 ? r->arg1 : 10000000u, r->arg2 ? r->arg2 : 76800u, 0u, 1u, &r->out0);
        if (r->op == 2u) return hio_disp_fb(r->arg0, r->arg1, r->arg2 != 0u, 128u, &r->out0);
        if (r->op == 3u) return hio_disp_xfer(r->arg0, 0u, 0u, (uint16_t)(r->arg1 ? r->arg1 : 320u), (uint16_t)(r->arg2 ? r->arg2 : 240u), false, true, &r->out0);
        if (r->op == 4u) return hio_disp_suspend(r->arg0, r->arg1 != 0u, &r->out0);
        if (r->op == 5u) return hio_cam_cfg(r->arg0, (uint8_t)r->arg1, 0u, 0u, r->arg2, &r->out0);
        return hio_cam_queue(r->arg0, r->arg1, (uint8_t)(r->arg2 & 3u), (r->arg2 & 0x100u) != 0u, &r->out0);
    case DYAD_HIO_CAN_SD_OP:
        if (r->op == 0u) return hio_can_caps(&r->out0, &r->out1);
        if (r->op == 1u) return hio_can_timing(r->arg0 ? r->arg0 : 500000u, (uint8_t)r->arg1, &r->out0, &r->out1);
        if (r->op == 2u) return hio_can_queue(r->arg0, r->arg1, (uint8_t)r->arg2, true, &r->out0);
        if (r->op == 3u) return hio_sd_caps(&r->out0, &r->out1);
        if (r->op == 4u) return hio_sd_cmd_grp(r->arg0, (uint8_t)r->arg1, false, true, r->arg2, &r->out0);
        if (r->op == 5u) return hio_sd_ctl(r->arg0, (uint8_t)r->arg1, r->arg2 != 0u, &r->out0);
        return hio_sdio_cmd53((uint8_t)(r->arg0 ? r->arg0 : 1u), r->arg1, r->arg2 ? r->arg2 : 512u, false, &r->out0);
    case DYAD_HIO_USB_OP:
        if (r->op == 0u) return hio_usbd_caps(&r->out0, &r->out1);
        if (r->op == 1u) return hio_usbd_ctl((uint8_t)r->arg0, r->arg1, r->arg2, &r->out0);
        if (r->op == 2u) return hio_usbd_ep_q((uint8_t)r->arg0, r->arg1, false, false, &r->out0);
        if (r->op == 3u) return hio_usbd_evt((uint8_t)r->arg0, r->arg1, &r->out0);
        if (r->op == 4u) return hio_usbh_ch((uint8_t)r->arg0, 0u, r->arg1, (r->arg2 & 1u) != 0u, (r->arg2 & 2u) != 0u, &r->out0);
        if (r->op == 5u) return hio_usbh_hub((uint8_t)r->arg0, 1u, r->arg1 != 0u, r->arg2 != 0u, &r->out0);
        if (r->op == 6u) return hio_usbh_sched(r->arg0, r->arg1, r->arg2 != 0u, &r->out0);
        return hio_usbjtag_io(r->arg0, r->arg1 != 0u, true, r->arg2 != 0u, &r->out0);
    case DYAD_HIO_RF_OP:
        if (r->op == 0u) return hio_rf_caps(&r->out0, &r->out1);
        if (r->op == 1u) return hio_rf_ctl((uint8_t)r->arg0, r->arg1, r->arg2, &r->out0);
        if (r->op == 2u) return hio_rf_mac_flt(r->arg0, r->arg1, r->arg2, &r->out0);
        if (r->op == 3u) return hio_rf_err((uint8_t)r->arg0, r->arg1 != 0u, &r->out0);
        return hio_ble_hci_meta((uint16_t)r->arg0, r->arg1, r->arg2 != 0u, &r->out0);
    default:
        return -ENOTTY;
    }
}

static const struct dev_ops hwioext_ops = { .ioctl = hwioext_ioctl };
static int hwioext_dev_init(void) { return dev_register("hwioext", &hwioext_ops, NULL, DEV_F_LOCAL_ONLY); }
driver_initcall(hwioext_dev_init);
#endif
