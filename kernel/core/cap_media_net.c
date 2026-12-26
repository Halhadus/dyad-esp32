/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <dyad/kernel.h>
#include <dyad/cap_media_net.h>

/* ---- §19 Display & Camera ---- */
int fb_desc_validate(const struct dyad_fb_desc *d)
{
    if (!d || !d->width || !d->height || !d->bpp) return -EINVAL;
    uint32_t min_stride = ((uint32_t)d->width * d->bpp + 7u) / 8u;
    if (d->stride < min_stride) return -EINVAL;
    return 0;
}

int fb_psram_bw_admit(uint32_t width, uint32_t height, uint8_t bpp, uint32_t fps, uint32_t avail_kbps)
{
    uint64_t need_kbps = ((uint64_t)width * height * bpp * fps) / 1000ull;
    return (need_kbps <= avail_kbps) ? 0 : -EBUSY;
}

/* ---- §20 CAN ---- */
bool can_filter_match(const struct dyad_can_filter *f, uint32_t id, bool ext, bool rtr)
{
    if (!f) return false;
    if (f->ext != (ext ? 1u : 0u) || f->rtr != (rtr ? 1u : 0u)) return false;
    return (id & f->mask) == (f->id & f->mask);
}

int can_update_err_state(struct dyad_can_diag *d, uint8_t tec, uint8_t rec)
{
    if (!d) return -EINVAL;
    d->tx_err = tec; d->rx_err = rec;
    if (tec >= 255u) d->state = CAN_ST_BUS_OFF;
    else if (tec >= 128u || rec >= 128u) d->state = CAN_ST_PASSIVE;
    else if (tec >= 96u || rec >= 96u) d->state = CAN_ST_WARN;
    else d->state = CAN_ST_ACTIVE;
    return d->state;
}

uint32_t can_bus_util_pct(uint32_t frames_per_s, uint32_t avg_bits, uint32_t bps)
{
    if (!bps) return 0u;
    uint32_t pct = (uint32_t)(((uint64_t)frames_per_s * avg_bits * 100ull) / bps);
    return pct > 100u ? 100u : pct;
}

/* ---- §21 SDMMC/SDIO ---- */
int sdio_cmd52_pack(uint8_t fn, uint32_t reg, uint8_t val, bool wr, uint32_t *arg_out)
{
    if (!arg_out || fn > 7u || reg > 0x1ffffu) return -EINVAL;
    *arg_out = (wr ? (1u << 31) : 0u) | ((uint32_t)fn << 28) | ((reg & 0x1ffffu) << 9) | val;
    return 0;
}

int sd_geom_validate(const struct dyad_sd_card_geom *g)
{
    if (!g || !g->block_size || !g->capacity_bytes) return -EINVAL;
    if (g->bus_width != 1u && g->bus_width != 4u && g->bus_width != 8u) return -EINVAL;
    if (!g->is_mmc && g->bus_width == 8u) return -EINVAL;
    return 0;
}

/* ---- §22 USB Device ---- */
int usb_dev_desc_validate(const struct dyad_usb_ep_desc *ep, uint32_t avail_fifo)
{
    if (!ep || ep->type > 3u || ep->mps == 0u) return -EINVAL;
    if (ep->type == 2u && ep->mps > 64u) return -EINVAL; /* Full-Speed bulk max 64 B */
    if (ep->fifo_bytes > avail_fifo) return -ENOSPC;
    return 0;
}

int usb_dev_bw_admit(uint32_t used_kbps, uint32_t req_kbps, uint32_t max_kbps)
{
    return (used_kbps <= max_kbps && req_kbps <= max_kbps - used_kbps) ? 0 : -EBUSY;
}

/* ---- §23 USB Host ---- */
int usb_host_power_admit(uint32_t used_ma, uint32_t req_ma, uint32_t budget_ma)
{
    return (used_ma <= budget_ma && req_ma <= budget_ma - used_ma) ? 0 : -ENOSPC;
}

int usb_host_nak_backoff_us(uint32_t retry)
{
    if (retry > 8u) retry = 8u;
    return (int)(100u << retry);
}

/* ---- §24 USB Serial/JTAG ---- */
int usj_set_owner(struct dyad_usj_state *st, int pid, bool raw)
{
    if (!st) return -EINVAL;
    if (st->owner_pid > 0 && pid > 0 && st->owner_pid != pid) return -EBUSY;
    st->owner_pid = pid;
    st->raw_mode = raw ? 1u : 0u;
    return 0;
}

int usj_route_phy(struct dyad_usj_state *st, uint8_t target_phy)
{
    if (!st || target_phy > 1u) return -EINVAL;
    st->phy_route = target_phy;
    return 0;
}
