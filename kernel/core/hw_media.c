/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Stateful Media, Connectivity & Storage Session Managers (§19-§24, §27, §30-§31).
 * Lazy-allocated on internal heap (4 B static BSS). */
#include <dyad/kernel.h>
#include <dyad/hw_media.h>
#include <dyad/mm.h>
#include <dyad/sync.h>
#ifndef HOST_TEST
#include <dyad/dev.h>
#include <dyad/proc.h>
#include <uapi/dyad/ioctl.h>
#endif

struct hwm_disp_s { uint8_t used, fmt, rsv[2]; uint16_t w, h, stride, rsv2; uint32_t id, pclk_hz, seq, cur_buf, underruns; int32_t owner; };
struct hwm_cam_s  { uint8_t used, fmt, starv_pol, rsv; uint16_t w, h; uint32_t id, xclk_hz, seq, drops, partials; uint64_t last_ts; int32_t owner; };
struct hwm_can_s  { uint8_t used, mode, err_state, rsv; uint32_t id, bitrate, flt_id, flt_mask, tx_done, arb_lost, rx_ovf, rec_cnt; int32_t owner; };
struct hwm_sd_s   { uint8_t used, width, timing, emmc; uint32_t id, hz, xfers, crc_errs, gen; int32_t owner; };
struct hwm_sdio_s { uint8_t used, fn, rsv[2]; uint16_t blk_sz, rsv2; uint32_t irqs; int32_t owner; };
struct hwm_uep_s  { uint8_t used, ep, type, zc, stalled, rsv; uint16_t mps; uint32_t id, queued, done; int32_t owner; };
struct hwm_uh_s   { uint8_t used, addr, iface, alt, iso, stalled, rsv[2]; uint32_t id, actual, naks; int32_t owner; };
struct hwm_wifi_s { uint8_t used, ch, rx_mode, rsv; int8_t tx_dbm, last_rssi; uint16_t rsv2; uint32_t id, fw_bytes, tx_cnt, rx_cnt; uint64_t last_ts; int32_t owner; };
struct hwm_fl_s   { uint8_t used, excl, rsv[2]; uint32_t id, off, len, wear, map_ref; int32_t owner; };
struct hwm_blk_s  { uint8_t used, rw_excl, cache_pol, faulted; uint32_t id, dev_id, gen, errs, flushes; uint64_t start_lba, count, ios; int32_t owner; };

struct hwm_state {
    struct hwm_disp_s disp[2];
    struct hwm_cam_s  cam[2];
    int32_t           lcdcam_owner;
    uint8_t           lcdcam_mode;
    struct hwm_can_s  can[2];
    struct hwm_sd_s   sd[2];
    struct hwm_sdio_s sdio[3];
    struct hwm_uep_s  uep[HWM_MAX_SLOTS];
    struct hwm_uh_s   uh[HWM_MAX_SLOTS];
    uint8_t           hub_port[4];
    int32_t           jtag_owner;
    uint8_t           jtag_raw;
    struct hwm_wifi_s wifi[2];
    uint32_t          wifi_cal_crc, wifi_cal_ver;
    uint32_t          ble_credits;
    struct hwm_fl_s   fl[HWM_MAX_SLOTS];
    uint32_t          psram_errs, psram_peak_bw;
    struct hwm_blk_s  blk[HWM_MAX_SLOTS];
    uint32_t          next_id;
};

static struct hwm_state *g_hwm = NULL;
static spinlock_t g_hwm_lock = SPINLOCK_INIT;

static XIP_TEXT struct hwm_state *hwm_ensure(void)
{
    if (g_hwm) return g_hwm;
    g_hwm = kzalloc(sizeof(*g_hwm), MEM_INTERNAL);
    if (!g_hwm) return NULL;
    g_hwm->next_id = 1u;
    g_hwm->ble_credits = 8u;
    return g_hwm;
}

/* ---- §19 LCD/CAM ---- */
XIP_TEXT int hwm_disp_open(uint16_t w, uint16_t h, uint16_t stride, uint8_t fmt, uint32_t pclk, int pid, uint32_t *out)
{
    if (!w || !h || stride < w || !pclk || !out) return -EINVAL;
    uint32_t fl = spin_lock_irqsave(&g_hwm_lock);
    struct hwm_state *st = hwm_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hwm_lock, fl); return -ENOMEM; }
    for (uint32_t i = 0; i < 2u; i++) {
        if (!st->disp[i].used) {
            struct hwm_disp_s *d = &st->disp[i];
            memset(d, 0, sizeof(*d));
            d->used = 1u; d->w = w; d->h = h; d->stride = stride; d->fmt = fmt;
            d->pclk_hz = pclk; d->id = st->next_id++; d->owner = pid;
            *out = d->id;
            spin_unlock_irqrestore(&g_hwm_lock, fl);
            return 0;
        }
    }
    spin_unlock_irqrestore(&g_hwm_lock, fl);
    return -ENOSPC;
}

XIP_TEXT int hwm_disp_flip(uint32_t sid, uint32_t buf_id, bool te_wait, uint32_t *seq_out, uint32_t *rel_out)
{
    (void)te_wait;
    uint32_t fl = spin_lock_irqsave(&g_hwm_lock);
    if (!g_hwm) { spin_unlock_irqrestore(&g_hwm_lock, fl); return -ENOENT; }
    for (uint32_t i = 0; i < 2u; i++) {
        struct hwm_disp_s *d = &g_hwm->disp[i];
        if (d->used && d->id == sid) {
            uint32_t old = d->cur_buf;
            d->cur_buf = buf_id; d->seq++;
            if (seq_out) *seq_out = d->seq;
            if (rel_out) *rel_out = old;
            spin_unlock_irqrestore(&g_hwm_lock, fl);
            return 0;
        }
    }
    spin_unlock_irqrestore(&g_hwm_lock, fl);
    return -ENOENT;
}

XIP_TEXT int hwm_disp_underrun(uint32_t sid, uint32_t *cnt_out)
{
    uint32_t fl = spin_lock_irqsave(&g_hwm_lock);
    if (!g_hwm) { spin_unlock_irqrestore(&g_hwm_lock, fl); return -ENOENT; }
    for (uint32_t i = 0; i < 2u; i++) {
        if (g_hwm->disp[i].used && g_hwm->disp[i].id == sid) {
            g_hwm->disp[i].underruns++;
            if (cnt_out) *cnt_out = g_hwm->disp[i].underruns;
            spin_unlock_irqrestore(&g_hwm_lock, fl);
            return 0;
        }
    }
    spin_unlock_irqrestore(&g_hwm_lock, fl);
    return -ENOENT;
}

XIP_TEXT int hwm_cam_open(uint16_t w, uint16_t h, uint8_t fmt, uint32_t xclk, uint8_t starv, int pid, uint32_t *out)
{
    if (!w || !h || !xclk || starv > 2u || !out) return -EINVAL;
    uint32_t fl = spin_lock_irqsave(&g_hwm_lock);
    struct hwm_state *st = hwm_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hwm_lock, fl); return -ENOMEM; }
    for (uint32_t i = 0; i < 2u; i++) {
        if (!st->cam[i].used) {
            struct hwm_cam_s *c = &st->cam[i];
            memset(c, 0, sizeof(*c));
            c->used = 1u; c->w = w; c->h = h; c->fmt = fmt;
            c->xclk_hz = xclk; c->starv_pol = starv; c->id = st->next_id++; c->owner = pid;
            *out = c->id;
            spin_unlock_irqrestore(&g_hwm_lock, fl);
            return 0;
        }
    }
    spin_unlock_irqrestore(&g_hwm_lock, fl);
    return -ENOSPC;
}

XIP_TEXT int hwm_cam_frame(uint32_t sid, uint32_t bytes, uint64_t ts_us, bool partial, uint32_t *seq_out, uint32_t *drop_out)
{
    (void)bytes;
    uint32_t fl = spin_lock_irqsave(&g_hwm_lock);
    if (!g_hwm) { spin_unlock_irqrestore(&g_hwm_lock, fl); return -ENOENT; }
    for (uint32_t i = 0; i < 2u; i++) {
        struct hwm_cam_s *c = &g_hwm->cam[i];
        if (c->used && c->id == sid) {
            c->last_ts = ts_us;
            if (partial) { c->partials++; if (c->starv_pol == 1u) c->drops++; }
            else c->seq++;
            if (seq_out) *seq_out = c->seq;
            if (drop_out) *drop_out = c->drops;
            spin_unlock_irqrestore(&g_hwm_lock, fl);
            return 0;
        }
    }
    spin_unlock_irqrestore(&g_hwm_lock, fl);
    return -ENOENT;
}

XIP_TEXT int hwm_lcdcam_arbitrate(uint8_t mode, int pid)
{
    if (mode > 2u || (mode != 0u && pid <= 0)) return -EINVAL;
    uint32_t fl = spin_lock_irqsave(&g_hwm_lock);
    struct hwm_state *st = hwm_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hwm_lock, fl); return -ENOMEM; }
    if (st->lcdcam_owner && st->lcdcam_owner != pid) {
        spin_unlock_irqrestore(&g_hwm_lock, fl); return -EBUSY;
    }
    st->lcdcam_owner = mode ? pid : 0;
    st->lcdcam_mode = mode;
    spin_unlock_irqrestore(&g_hwm_lock, fl);
    return 0;
}

/* ---- §20 TWAI/CAN ---- */
XIP_TEXT int hwm_can_open(uint32_t bitrate, uint8_t mode, uint32_t flt_id, uint32_t flt_mask, int pid, uint32_t *out)
{
    if (!bitrate || bitrate > 1000000u || mode > 2u || !out) return -EINVAL;
    uint32_t fl = spin_lock_irqsave(&g_hwm_lock);
    struct hwm_state *st = hwm_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hwm_lock, fl); return -ENOMEM; }
    for (uint32_t i = 0; i < 2u; i++) {
        if (!st->can[i].used) {
            struct hwm_can_s *c = &st->can[i];
            memset(c, 0, sizeof(*c));
            c->used = 1u; c->bitrate = bitrate; c->mode = mode;
            c->flt_id = flt_id; c->flt_mask = flt_mask; c->id = st->next_id++; c->owner = pid;
            *out = c->id;
            spin_unlock_irqrestore(&g_hwm_lock, fl);
            return 0;
        }
    }
    spin_unlock_irqrestore(&g_hwm_lock, fl);
    return -ENOSPC;
}

XIP_TEXT int hwm_can_tx(uint32_t sid, uint32_t can_id, uint8_t dlc, uint8_t prio, bool oneshot, uint32_t *done_out)
{
    (void)can_id; (void)prio; (void)oneshot;
    if (dlc > 8u) return -EINVAL;
    uint32_t fl = spin_lock_irqsave(&g_hwm_lock);
    if (!g_hwm) { spin_unlock_irqrestore(&g_hwm_lock, fl); return -ENOENT; }
    for (uint32_t i = 0; i < 2u; i++) {
        struct hwm_can_s *c = &g_hwm->can[i];
        if (c->used && c->id == sid) {
            if (c->err_state == 2u) { spin_unlock_irqrestore(&g_hwm_lock, fl); return -ENODEV; }
            c->tx_done++;
            if (done_out) *done_out = c->tx_done;
            spin_unlock_irqrestore(&g_hwm_lock, fl);
            return 0;
        }
    }
    spin_unlock_irqrestore(&g_hwm_lock, fl);
    return -ENOENT;
}

XIP_TEXT int hwm_can_err(uint32_t sid, bool arb, bool ovf, bool bo, uint8_t *st_out)
{
    uint32_t fl = spin_lock_irqsave(&g_hwm_lock);
    if (!g_hwm) { spin_unlock_irqrestore(&g_hwm_lock, fl); return -ENOENT; }
    for (uint32_t i = 0; i < 2u; i++) {
        struct hwm_can_s *c = &g_hwm->can[i];
        if (c->used && c->id == sid) {
            if (arb) c->arb_lost++;
            if (ovf) c->rx_ovf++;
            if (bo) c->err_state = 2u;
            else if ((arb || ovf) && c->err_state < 1u) c->err_state = 1u;
            if (st_out) *st_out = c->err_state;
            spin_unlock_irqrestore(&g_hwm_lock, fl);
            return 0;
        }
    }
    spin_unlock_irqrestore(&g_hwm_lock, fl);
    return -ENOENT;
}

XIP_TEXT int hwm_can_recover(uint32_t sid, uint32_t *rec_out)
{
    uint32_t fl = spin_lock_irqsave(&g_hwm_lock);
    if (!g_hwm) { spin_unlock_irqrestore(&g_hwm_lock, fl); return -ENOENT; }
    for (uint32_t i = 0; i < 2u; i++) {
        struct hwm_can_s *c = &g_hwm->can[i];
        if (c->used && c->id == sid) {
            c->err_state = 0u; c->rec_cnt++;
            if (rec_out) *rec_out = c->rec_cnt;
            spin_unlock_irqrestore(&g_hwm_lock, fl);
            return 0;
        }
    }
    spin_unlock_irqrestore(&g_hwm_lock, fl);
    return -ENOENT;
}

/* ---- §21 SDMMC/SDIO ---- */
XIP_TEXT int hwm_sd_open(uint8_t width, uint32_t hz, uint8_t timing, bool emmc, int pid, uint32_t *out)
{
    if ((width != 1u && width != 4u && width != 8u) || !hz || timing > 3u || !out) return -EINVAL;
    uint32_t fl = spin_lock_irqsave(&g_hwm_lock);
    struct hwm_state *st = hwm_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hwm_lock, fl); return -ENOMEM; }
    for (uint32_t i = 0; i < 2u; i++) {
        if (!st->sd[i].used) {
            struct hwm_sd_s *s = &st->sd[i];
            memset(s, 0, sizeof(*s));
            s->used = 1u; s->width = width; s->hz = hz; s->timing = timing;
            s->emmc = emmc ? 1u : 0u; s->gen = 1u; s->id = st->next_id++; s->owner = pid;
            *out = s->id;
            spin_unlock_irqrestore(&g_hwm_lock, fl);
            return 0;
        }
    }
    spin_unlock_irqrestore(&g_hwm_lock, fl);
    return -ENOSPC;
}

XIP_TEXT int hwm_sd_cmd(uint32_t sid, uint8_t cmd, uint32_t blocks, bool crc_err, bool wp, uint32_t *xfer_out)
{
    if (wp && (cmd == 24u || cmd == 25u || cmd == 38u)) return -EROFS;
    uint32_t fl = spin_lock_irqsave(&g_hwm_lock);
    if (!g_hwm) { spin_unlock_irqrestore(&g_hwm_lock, fl); return -ENOENT; }
    for (uint32_t i = 0; i < 2u; i++) {
        struct hwm_sd_s *s = &g_hwm->sd[i];
        if (s->used && s->id == sid) {
            if (crc_err) { s->crc_errs++; spin_unlock_irqrestore(&g_hwm_lock, fl); return -EIO; }
            s->xfers += blocks ? blocks : 1u;
            if (xfer_out) *xfer_out = s->xfers;
            spin_unlock_irqrestore(&g_hwm_lock, fl);
            return 0;
        }
    }
    spin_unlock_irqrestore(&g_hwm_lock, fl);
    return -ENOENT;
}

XIP_TEXT int hwm_sd_hot_remove(uint32_t sid, uint32_t *gen_out)
{
    uint32_t fl = spin_lock_irqsave(&g_hwm_lock);
    if (!g_hwm) { spin_unlock_irqrestore(&g_hwm_lock, fl); return -ENOENT; }
    for (uint32_t i = 0; i < 2u; i++) {
        struct hwm_sd_s *s = &g_hwm->sd[i];
        if (s->used && s->id == sid) {
            s->gen++;
            if (gen_out) *gen_out = s->gen;
            s->used = 0u;
            spin_unlock_irqrestore(&g_hwm_lock, fl);
            return 0;
        }
    }
    spin_unlock_irqrestore(&g_hwm_lock, fl);
    return -ENOENT;
}

XIP_TEXT int hwm_sdio_fn(uint8_t fn, uint16_t blk_sz, int pid, uint32_t *irq_out)
{
    if (fn < 1u || fn > 3u || !blk_sz) return -EINVAL;
    uint32_t fl = spin_lock_irqsave(&g_hwm_lock);
    struct hwm_state *st = hwm_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hwm_lock, fl); return -ENOMEM; }
    struct hwm_sdio_s *s = &st->sdio[fn - 1u];
    if (s->used && s->owner != pid) { spin_unlock_irqrestore(&g_hwm_lock, fl); return -EBUSY; }
    s->used = 1u; s->fn = fn; s->blk_sz = blk_sz; s->owner = pid; s->irqs++;
    if (irq_out) *irq_out = s->irqs;
    spin_unlock_irqrestore(&g_hwm_lock, fl);
    return 0;
}

/* ---- §22 USB Device / §23 USB Host / §24 Serial-JTAG ---- */
XIP_TEXT int hwm_usbd_ep_alloc(uint8_t ep, uint8_t type, uint16_t mps, bool zc, int pid, uint32_t *out)
{
    if (ep > 15u || type > 3u || !mps || mps > 1024u || !out) return -EINVAL;
    uint32_t fl = spin_lock_irqsave(&g_hwm_lock);
    struct hwm_state *st = hwm_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hwm_lock, fl); return -ENOMEM; }
    for (uint32_t i = 0; i < HWM_MAX_SLOTS; i++) {
        if (st->uep[i].used && st->uep[i].ep == ep) { spin_unlock_irqrestore(&g_hwm_lock, fl); return -EBUSY; }
    }
    for (uint32_t i = 0; i < HWM_MAX_SLOTS; i++) {
        if (!st->uep[i].used) {
            struct hwm_uep_s *e = &st->uep[i];
            memset(e, 0, sizeof(*e));
            e->used = 1u; e->ep = ep; e->type = type; e->mps = mps;
            e->zc = zc ? 1u : 0u; e->id = st->next_id++; e->owner = pid;
            *out = e->id;
            spin_unlock_irqrestore(&g_hwm_lock, fl);
            return 0;
        }
    }
    spin_unlock_irqrestore(&g_hwm_lock, fl);
    return -ENOSPC;
}

XIP_TEXT int hwm_usbd_ep_op(uint32_t hid, uint8_t op, uint32_t len, uint32_t *done_out)
{
    uint32_t fl = spin_lock_irqsave(&g_hwm_lock);
    if (!g_hwm) { spin_unlock_irqrestore(&g_hwm_lock, fl); return -ENOENT; }
    for (uint32_t i = 0; i < HWM_MAX_SLOTS; i++) {
        struct hwm_uep_s *e = &g_hwm->uep[i];
        if (e->used && e->id == hid) {
            if (op == 0u) { if (e->stalled) { spin_unlock_irqrestore(&g_hwm_lock, fl); return -EPIPE; } e->done += len; }
            else if (op == 1u) e->stalled = 1u;
            else if (op == 2u) e->stalled = 0u;
            else if (op == 3u) e->queued = 0u;
            else { spin_unlock_irqrestore(&g_hwm_lock, fl); return -EINVAL; }
            if (done_out) *done_out = e->done;
            spin_unlock_irqrestore(&g_hwm_lock, fl);
            return 0;
        }
    }
    spin_unlock_irqrestore(&g_hwm_lock, fl);
    return -ENOENT;
}

XIP_TEXT int hwm_usbh_claim(uint8_t addr, uint8_t iface, uint8_t alt, bool iso, int pid, uint32_t *out)
{
    if (addr > 127u || !out) return -EINVAL;
    uint32_t fl = spin_lock_irqsave(&g_hwm_lock);
    struct hwm_state *st = hwm_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hwm_lock, fl); return -ENOMEM; }
    for (uint32_t i = 0; i < HWM_MAX_SLOTS; i++) {
        if (st->uh[i].used && st->uh[i].addr == addr && st->uh[i].iface == iface && st->uh[i].owner != pid) {
            spin_unlock_irqrestore(&g_hwm_lock, fl); return -EBUSY;
        }
    }
    for (uint32_t i = 0; i < HWM_MAX_SLOTS; i++) {
        if (!st->uh[i].used) {
            struct hwm_uh_s *u = &st->uh[i];
            memset(u, 0, sizeof(*u));
            u->used = 1u; u->addr = addr; u->iface = iface; u->alt = alt;
            u->iso = iso ? 1u : 0u; u->id = st->next_id++; u->owner = pid;
            *out = u->id;
            spin_unlock_irqrestore(&g_hwm_lock, fl);
            return 0;
        }
    }
    spin_unlock_irqrestore(&g_hwm_lock, fl);
    return -ENOSPC;
}

XIP_TEXT int hwm_usbh_xfer(uint32_t hid, uint32_t req_len, bool nak, bool stall, uint32_t *act_out)
{
    uint32_t fl = spin_lock_irqsave(&g_hwm_lock);
    if (!g_hwm) { spin_unlock_irqrestore(&g_hwm_lock, fl); return -ENOENT; }
    for (uint32_t i = 0; i < HWM_MAX_SLOTS; i++) {
        struct hwm_uh_s *u = &g_hwm->uh[i];
        if (u->used && u->id == hid) {
            if (stall) { u->stalled = 1u; spin_unlock_irqrestore(&g_hwm_lock, fl); return -EPIPE; }
            if (nak) { u->naks++; spin_unlock_irqrestore(&g_hwm_lock, fl); return -EAGAIN; }
            u->actual += req_len;
            if (act_out) *act_out = u->actual;
            spin_unlock_irqrestore(&g_hwm_lock, fl);
            return 0;
        }
    }
    spin_unlock_irqrestore(&g_hwm_lock, fl);
    return -ENOENT;
}

XIP_TEXT int hwm_usbh_hub_port(uint8_t port, bool pwr, bool disc, uint8_t *st_out)
{
    if (port >= 4u) return -EINVAL;
    uint32_t fl = spin_lock_irqsave(&g_hwm_lock);
    struct hwm_state *st = hwm_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hwm_lock, fl); return -ENOMEM; }
    if (disc) st->hub_port[port] = 0u;
    else if (pwr) st->hub_port[port] = 1u;
    if (st_out) *st_out = st->hub_port[port];
    spin_unlock_irqrestore(&g_hwm_lock, fl);
    return 0;
}

XIP_TEXT int hwm_usbjtag_own(int pid, bool raw, uint32_t *phy_out)
{
    uint32_t fl = spin_lock_irqsave(&g_hwm_lock);
    struct hwm_state *st = hwm_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hwm_lock, fl); return -ENOMEM; }
    if (st->jtag_owner && st->jtag_owner != pid) { spin_unlock_irqrestore(&g_hwm_lock, fl); return -EBUSY; }
    st->jtag_owner = pid; st->jtag_raw = raw ? 1u : 0u;
    if (phy_out) *phy_out = (uint32_t)st->jtag_owner;
    spin_unlock_irqrestore(&g_hwm_lock, fl);
    return 0;
}

/* ---- §27 Wireless / BLE HCI ---- */
XIP_TEXT int hwm_wifi_open(uint8_t ch, int8_t tx_dbm, uint8_t rx_mode, uint32_t fw_bytes, int pid, uint32_t *out)
{
    if (ch < 1u || ch > 14u || tx_dbm > 20 || rx_mode > 3u || !out) return -EINVAL;
    uint32_t fl = spin_lock_irqsave(&g_hwm_lock);
    struct hwm_state *st = hwm_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hwm_lock, fl); return -ENOMEM; }
    for (uint32_t i = 0; i < 2u; i++) {
        if (!st->wifi[i].used) {
            struct hwm_wifi_s *w = &st->wifi[i];
            memset(w, 0, sizeof(*w));
            w->used = 1u; w->ch = ch; w->tx_dbm = tx_dbm; w->rx_mode = rx_mode;
            w->fw_bytes = fw_bytes; w->id = st->next_id++; w->owner = pid;
            *out = w->id;
            spin_unlock_irqrestore(&g_hwm_lock, fl);
            return 0;
        }
    }
    spin_unlock_irqrestore(&g_hwm_lock, fl);
    return -ENOSPC;
}

XIP_TEXT int hwm_wifi_txrx(uint32_t sid, bool is_tx, uint16_t len, int8_t rssi, uint64_t ts_us, uint32_t *cnt_out)
{
    (void)len;
    uint32_t fl = spin_lock_irqsave(&g_hwm_lock);
    if (!g_hwm) { spin_unlock_irqrestore(&g_hwm_lock, fl); return -ENOENT; }
    for (uint32_t i = 0; i < 2u; i++) {
        struct hwm_wifi_s *w = &g_hwm->wifi[i];
        if (w->used && w->id == sid) {
            w->last_ts = ts_us;
            if (is_tx) { w->tx_cnt++; if (cnt_out) *cnt_out = w->tx_cnt; }
            else { w->rx_cnt++; w->last_rssi = rssi; if (cnt_out) *cnt_out = w->rx_cnt; }
            spin_unlock_irqrestore(&g_hwm_lock, fl);
            return 0;
        }
    }
    spin_unlock_irqrestore(&g_hwm_lock, fl);
    return -ENOENT;
}

XIP_TEXT int hwm_wifi_cal_store(uint32_t crc, uint32_t ver)
{
    uint32_t fl = spin_lock_irqsave(&g_hwm_lock);
    struct hwm_state *st = hwm_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hwm_lock, fl); return -ENOMEM; }
    st->wifi_cal_crc = crc; st->wifi_cal_ver = ver;
    spin_unlock_irqrestore(&g_hwm_lock, fl);
    return 0;
}

XIP_TEXT int hwm_ble_hci_tx(uint8_t pkt_type, uint16_t len, uint32_t *cred_out)
{
    if (pkt_type < 1u || pkt_type > 4u || !len) return -EINVAL;
    uint32_t fl = spin_lock_irqsave(&g_hwm_lock);
    struct hwm_state *st = hwm_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hwm_lock, fl); return -ENOMEM; }
    if (!st->ble_credits) { spin_unlock_irqrestore(&g_hwm_lock, fl); return -EAGAIN; }
    st->ble_credits--;
    if (cred_out) *cred_out = st->ble_credits;
    spin_unlock_irqrestore(&g_hwm_lock, fl);
    return 0;
}

/* ---- §30 Flash/PSRAM ---- */
XIP_TEXT int hwm_flash_region_open(uint32_t off, uint32_t len, bool excl, int pid, uint32_t *out)
{
    if (!len || (off & 4095u) || (len & 4095u) || !out) return -EINVAL;
    uint32_t fl = spin_lock_irqsave(&g_hwm_lock);
    struct hwm_state *st = hwm_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hwm_lock, fl); return -ENOMEM; }
    for (uint32_t i = 0; i < HWM_MAX_SLOTS; i++) {
        struct hwm_fl_s *r = &st->fl[i];
        if (r->used && (r->excl || excl) && r->owner != pid &&
            off < r->off + r->len && r->off < off + len) {
            spin_unlock_irqrestore(&g_hwm_lock, fl); return -EBUSY;
        }
    }
    for (uint32_t i = 0; i < HWM_MAX_SLOTS; i++) {
        if (!st->fl[i].used) {
            struct hwm_fl_s *r = &st->fl[i];
            memset(r, 0, sizeof(*r));
            r->used = 1u; r->off = off; r->len = len; r->excl = excl ? 1u : 0u;
            r->id = st->next_id++; r->owner = pid;
            *out = r->id;
            spin_unlock_irqrestore(&g_hwm_lock, fl);
            return 0;
        }
    }
    spin_unlock_irqrestore(&g_hwm_lock, fl);
    return -ENOSPC;
}

XIP_TEXT int hwm_flash_op(uint32_t rid, uint8_t op, uint32_t off, uint32_t len, uint32_t *wear_out)
{
    uint32_t fl = spin_lock_irqsave(&g_hwm_lock);
    if (!g_hwm) { spin_unlock_irqrestore(&g_hwm_lock, fl); return -ENOENT; }
    for (uint32_t i = 0; i < HWM_MAX_SLOTS; i++) {
        struct hwm_fl_s *r = &g_hwm->fl[i];
        if (r->used && r->id == rid) {
            if (off + len > r->len) { spin_unlock_irqrestore(&g_hwm_lock, fl); return -ERANGE; }
            if (op == 1u) r->wear++; /* erase/atomic write wear accounting */
            if (wear_out) *wear_out = r->wear;
            spin_unlock_irqrestore(&g_hwm_lock, fl);
            return 0;
        }
    }
    spin_unlock_irqrestore(&g_hwm_lock, fl);
    return -ENOENT;
}

XIP_TEXT int hwm_flash_map(uint32_t rid, bool map, uint32_t *ref_out)
{
    uint32_t fl = spin_lock_irqsave(&g_hwm_lock);
    if (!g_hwm) { spin_unlock_irqrestore(&g_hwm_lock, fl); return -ENOENT; }
    for (uint32_t i = 0; i < HWM_MAX_SLOTS; i++) {
        struct hwm_fl_s *r = &g_hwm->fl[i];
        if (r->used && r->id == rid) {
            if (map) r->map_ref++;
            else if (r->map_ref) r->map_ref--;
            if (ref_out) *ref_out = r->map_ref;
            spin_unlock_irqrestore(&g_hwm_lock, fl);
            return 0;
        }
    }
    spin_unlock_irqrestore(&g_hwm_lock, fl);
    return -ENOENT;
}

XIP_TEXT int hwm_psram_stat(bool err_inj, uint32_t bw_kbps, uint32_t *errs_out, uint32_t *peak_out)
{
    uint32_t fl = spin_lock_irqsave(&g_hwm_lock);
    struct hwm_state *st = hwm_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hwm_lock, fl); return -ENOMEM; }
    if (err_inj) st->psram_errs++;
    if (bw_kbps > st->psram_peak_bw) st->psram_peak_bw = bw_kbps;
    if (errs_out) *errs_out = st->psram_errs;
    if (peak_out) *peak_out = st->psram_peak_bw;
    spin_unlock_irqrestore(&g_hwm_lock, fl);
    return 0;
}

/* ---- §31 Block Device ---- */
XIP_TEXT int hwm_blk_open(uint32_t dev_id, uint64_t start, uint64_t cnt, bool rw_excl, uint8_t cpol, int pid, uint32_t *out)
{
    if (!cnt || cpol > 3u || !out) return -EINVAL;
    uint32_t fl = spin_lock_irqsave(&g_hwm_lock);
    struct hwm_state *st = hwm_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hwm_lock, fl); return -ENOMEM; }
    for (uint32_t i = 0; i < HWM_MAX_SLOTS; i++) {
        struct hwm_blk_s *b = &st->blk[i];
        if (b->used && b->dev_id == dev_id && (b->rw_excl || rw_excl) && b->owner != pid &&
            start < b->start_lba + b->count && b->start_lba < start + cnt) {
            spin_unlock_irqrestore(&g_hwm_lock, fl); return -EBUSY;
        }
    }
    for (uint32_t i = 0; i < HWM_MAX_SLOTS; i++) {
        if (!st->blk[i].used) {
            struct hwm_blk_s *b = &st->blk[i];
            memset(b, 0, sizeof(*b));
            b->used = 1u; b->dev_id = dev_id; b->start_lba = start; b->count = cnt;
            b->rw_excl = rw_excl ? 1u : 0u; b->cache_pol = cpol; b->gen = 1u;
            b->id = st->next_id++; b->owner = pid;
            *out = b->id;
            spin_unlock_irqrestore(&g_hwm_lock, fl);
            return 0;
        }
    }
    spin_unlock_irqrestore(&g_hwm_lock, fl);
    return -ENOSPC;
}

XIP_TEXT int hwm_blk_io(uint32_t hid, uint64_t lba, uint32_t secs, bool is_wr, bool fua, bool err_inj, uint32_t *gen_out)
{
    uint32_t fl = spin_lock_irqsave(&g_hwm_lock);
    if (!g_hwm) { spin_unlock_irqrestore(&g_hwm_lock, fl); return -ENOENT; }
    for (uint32_t i = 0; i < HWM_MAX_SLOTS; i++) {
        struct hwm_blk_s *b = &g_hwm->blk[i];
        if (b->used && b->id == hid) {
            if (b->faulted) { spin_unlock_irqrestore(&g_hwm_lock, fl); return -EIO; }
            if (lba + secs > b->count) { spin_unlock_irqrestore(&g_hwm_lock, fl); return -ERANGE; }
            if (err_inj) { b->errs++; b->faulted = 1u; spin_unlock_irqrestore(&g_hwm_lock, fl); return -EIO; }
            b->ios++;
            if (is_wr && fua) b->flushes++;
            if (gen_out) *gen_out = b->gen;
            spin_unlock_irqrestore(&g_hwm_lock, fl);
            return 0;
        }
    }
    spin_unlock_irqrestore(&g_hwm_lock, fl);
    return -ENOENT;
}

XIP_TEXT int hwm_blk_ctrl(uint32_t hid, uint8_t op, uint32_t *out0)
{
    uint32_t fl = spin_lock_irqsave(&g_hwm_lock);
    if (!g_hwm) { spin_unlock_irqrestore(&g_hwm_lock, fl); return -ENOENT; }
    for (uint32_t i = 0; i < HWM_MAX_SLOTS; i++) {
        struct hwm_blk_s *b = &g_hwm->blk[i];
        if (b->used && b->id == hid) {
            if (op == 0u) { b->flushes++; if (out0) *out0 = b->flushes; }
            else if (op == 1u) { b->faulted = 0u; if (out0) *out0 = b->errs; }
            else if (op == 2u) { b->gen++; if (out0) *out0 = b->gen; }
            else { spin_unlock_irqrestore(&g_hwm_lock, fl); return -EINVAL; }
            spin_unlock_irqrestore(&g_hwm_lock, fl);
            return 0;
        }
    }
    spin_unlock_irqrestore(&g_hwm_lock, fl);
    return -ENOENT;
}

XIP_TEXT void hwm_release_pid(int pid)
{
    if (pid <= 0) return;
    uint32_t fl = spin_lock_irqsave(&g_hwm_lock);
    if (!g_hwm) { spin_unlock_irqrestore(&g_hwm_lock, fl); return; }
    for (uint32_t i = 0; i < 2u; i++) {
        if (g_hwm->disp[i].used && g_hwm->disp[i].owner == pid) g_hwm->disp[i].used = 0u;
        if (g_hwm->cam[i].used && g_hwm->cam[i].owner == pid) g_hwm->cam[i].used = 0u;
        if (g_hwm->can[i].used && g_hwm->can[i].owner == pid) g_hwm->can[i].used = 0u;
        if (g_hwm->sd[i].used && g_hwm->sd[i].owner == pid) g_hwm->sd[i].used = 0u;
        if (g_hwm->wifi[i].used && g_hwm->wifi[i].owner == pid) g_hwm->wifi[i].used = 0u;
    }
    for (uint32_t i = 0; i < 3u; i++)
        if (g_hwm->sdio[i].used && g_hwm->sdio[i].owner == pid) g_hwm->sdio[i].used = 0u;
    for (uint32_t i = 0; i < HWM_MAX_SLOTS; i++) {
        if (g_hwm->uep[i].used && g_hwm->uep[i].owner == pid) g_hwm->uep[i].used = 0u;
        if (g_hwm->uh[i].used && g_hwm->uh[i].owner == pid) g_hwm->uh[i].used = 0u;
        if (g_hwm->fl[i].used && g_hwm->fl[i].owner == pid) g_hwm->fl[i].used = 0u;
        if (g_hwm->blk[i].used && g_hwm->blk[i].owner == pid) g_hwm->blk[i].used = 0u;
    }
    if (g_hwm->lcdcam_owner == pid) { g_hwm->lcdcam_owner = 0; g_hwm->lcdcam_mode = 0u; }
    if (g_hwm->jtag_owner == pid) g_hwm->jtag_owner = 0;
    spin_unlock_irqrestore(&g_hwm_lock, fl);
}

#ifndef HOST_TEST
static XIP_TEXT int hwmedia_ioctl(void *priv, struct vfs_file *f, uint32_t cmd, void *arg)
{
    (void)priv; (void)f;
    if (!arg) return -EINVAL;
    struct proc *p = proc_current();
    int pid = p ? p->pid : 0;
    struct dyad_hwm_req *r = arg;
    switch (cmd) {
    case DYAD_HWM_LCDCAM_OP:
        if (r->op == 0u) return hwm_disp_open((uint16_t)(r->arg0 & 0xffffu), (uint16_t)(r->arg0 >> 16), (uint16_t)(r->arg1 & 0xffffu), (uint8_t)(r->arg1 >> 16), r->arg2 ? r->arg2 : 10000000u, pid, &r->out0);
        if (r->op == 1u) return hwm_disp_flip(r->arg0, r->arg1, r->arg2 != 0u, &r->out0, &r->out1);
        if (r->op == 2u) return hwm_disp_underrun(r->arg0, &r->out0);
        if (r->op == 3u) return hwm_cam_open((uint16_t)(r->arg0 & 0xffffu), (uint16_t)(r->arg0 >> 16), (uint8_t)(r->arg1 & 0xffu), r->arg2 ? r->arg2 : 16000000u, (uint8_t)(r->arg1 >> 8), pid, &r->out0);
        if (r->op == 4u) return hwm_cam_frame(r->arg0, r->arg1, r->arg2, false, &r->out0, &r->out1);
        return hwm_lcdcam_arbitrate((uint8_t)r->arg0, pid);
    case DYAD_HWM_CAN_SD_OP:
        if (r->op == 0u) return hwm_can_open(r->arg0 ? r->arg0 : 500000u, (uint8_t)r->arg1, r->arg2, 0xffffffffu, pid, &r->out0);
        if (r->op == 1u) return hwm_can_tx(r->arg0, r->arg1, (uint8_t)(r->arg2 & 0xfu), (uint8_t)(r->arg2 >> 8), (r->arg2 & 0x10000u) != 0u, &r->out0);
        if (r->op == 2u) { uint8_t s = 0; int rc = hwm_can_err(r->arg0, (r->arg1 & 1u) != 0u, (r->arg1 & 2u) != 0u, (r->arg1 & 4u) != 0u, &s); r->out0 = s; return rc; }
        if (r->op == 3u) return hwm_can_recover(r->arg0, &r->out0);
        if (r->op == 4u) return hwm_sd_open((uint8_t)(r->arg0 ? r->arg0 : 4u), r->arg1 ? r->arg1 : 20000000u, (uint8_t)r->arg2, false, pid, &r->out0);
        if (r->op == 5u) return hwm_sd_cmd(r->arg0, (uint8_t)r->arg1, r->arg2, false, false, &r->out0);
        if (r->op == 6u) return hwm_sd_hot_remove(r->arg0, &r->out0);
        return hwm_sdio_fn((uint8_t)r->arg0, (uint16_t)(r->arg1 ? r->arg1 : 512u), pid, &r->out0);
    case DYAD_HWM_USB_OP:
        if (r->op == 0u) return hwm_usbd_ep_alloc((uint8_t)(r->arg0 & 0xfu), (uint8_t)(r->arg0 >> 8), (uint16_t)(r->arg1 ? r->arg1 : 64u), r->arg2 != 0u, pid, &r->out0);
        if (r->op == 1u) return hwm_usbd_ep_op(r->arg0, (uint8_t)r->arg1, r->arg2, &r->out0);
        if (r->op == 2u) return hwm_usbh_claim((uint8_t)(r->arg0 & 0x7fu), (uint8_t)(r->arg1 & 0xffu), (uint8_t)(r->arg1 >> 8), r->arg2 != 0u, pid, &r->out0);
        if (r->op == 3u) return hwm_usbh_xfer(r->arg0, r->arg1, (r->arg2 & 1u) != 0u, (r->arg2 & 2u) != 0u, &r->out0);
        if (r->op == 4u) { uint8_t s = 0; int rc = hwm_usbh_hub_port((uint8_t)r->arg0, r->arg1 != 0u, r->arg2 != 0u, &s); r->out0 = s; return rc; }
        return hwm_usbjtag_own(pid, r->arg0 != 0u, &r->out0);
    case DYAD_HWM_RF_OP:
        if (r->op == 0u) return hwm_wifi_open((uint8_t)(r->arg0 ? r->arg0 : 1u), (int8_t)r->arg1, (uint8_t)(r->arg2 & 3u), r->arg2 >> 8, pid, &r->out0);
        if (r->op == 1u) return hwm_wifi_txrx(r->arg0, (r->arg1 & 1u) != 0u, (uint16_t)(r->arg1 >> 16), -50, r->arg2, &r->out0);
        if (r->op == 2u) return hwm_wifi_cal_store(r->arg0, r->arg1);
        return hwm_ble_hci_tx((uint8_t)(r->arg0 ? r->arg0 : 1u), (uint16_t)(r->arg1 ? r->arg1 : 16u), &r->out0);
    case DYAD_HWM_STORE_OP:
        if (r->op == 0u) return hwm_flash_region_open(r->arg0, r->arg1 ? r->arg1 : 4096u, r->arg2 != 0u, pid, &r->out0);
        if (r->op == 1u) return hwm_flash_op(r->arg0, (uint8_t)(r->arg1 & 3u), r->arg1 >> 8, r->arg2, &r->out0);
        if (r->op == 2u) return hwm_flash_map(r->arg0, r->arg1 != 0u, &r->out0);
        if (r->op == 3u) return hwm_psram_stat(r->arg0 != 0u, r->arg1, &r->out0, &r->out1);
        if (r->op == 4u) return hwm_blk_open(r->arg0, 0u, r->arg1 ? r->arg1 : 64u, (r->arg2 & 1u) != 0u, (uint8_t)(r->arg2 >> 8), pid, &r->out0);
        if (r->op == 5u) return hwm_blk_io(r->arg0, r->arg1, r->arg2 & 0xffffu, (r->arg2 & 0x10000u) != 0u, (r->arg2 & 0x20000u) != 0u, false, &r->out0);
        return hwm_blk_ctrl(r->arg0, (uint8_t)r->arg1, &r->out0);
    default:
        return -ENOTTY;
    }
}

static const struct dev_ops hwmedia_ops = { .ioctl = hwmedia_ioctl };
static int hwmedia_dev_init(void) { return dev_register("hwmedia", &hwmedia_ops, NULL, DEV_F_LOCAL_ONLY); }
driver_initcall(hwmedia_dev_init);
#endif
