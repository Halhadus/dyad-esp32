/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <dyad/kernel.h>
#include <dyad/dev.h>
#include <dyad/irq.h>
#include <dyad/power.h>
#include <dyad/sync.h>
#include <dyad/cap_media_net.h>
#include <dyad/bus_proto.h>
#include <uapi/dyad/ioctl.h>
#include "../arch/xtensa/regs.h"

extern void gpio_route_out(int pin, int sig);
extern void gpio_route_in(int pin, int sig);
extern bool dyad_pin_is_free(int pin);
extern int64_t ktime_get_us(void);

#define CAN_RXQ_LEN 16
static struct dyad_twai_frame rx_q[CAN_RXQ_LEN];
static uint32_t rx_head = 0, rx_tail = 0;
static uint32_t err_events = 0, bus_off_cnt = 0;
static struct dyad_can_diag can_diag;
static uint64_t can_last_stat_us = 0;
static uint32_t can_rx_since_stat = 0;
static spinlock_t can_lock = SPINLOCK_INIT;

__attribute__((section(".iram1.text")))
static int can_hw_read_frame(struct dyad_twai_frame *fr)
{
    if (!(REG_READ(TWAI_STATUS_REG) & BIT(0))) return -EAGAIN;
    memset(fr, 0, sizeof(*fr));
    uint32_t fi = REG_READ(TWAI_DATA_REG(0));
    fr->flags = (uint8_t)(((fi & BIT(7)) ? 1u : 0u) | ((fi & BIT(6)) ? 2u : 0u));
    fr->dlc = (uint8_t)(fi & 0x0fu);
    if (fr->dlc > 8) fr->dlc = 8;
    int off = 5;
    if (fr->flags & 1u) {
        fr->id = ((REG_READ(TWAI_DATA_REG(1)) & 0xffu) << 21) |
                 ((REG_READ(TWAI_DATA_REG(2)) & 0xffu) << 13) |
                 ((REG_READ(TWAI_DATA_REG(3)) & 0xffu) << 5) |
                 ((REG_READ(TWAI_DATA_REG(4)) & 0xf8u) >> 3);
    } else {
        fr->id = ((REG_READ(TWAI_DATA_REG(1)) & 0xffu) << 3) |
                 ((REG_READ(TWAI_DATA_REG(2)) & 0xe0u) >> 5);
        off = 3;
    }
    if (!(fr->flags & BIT(1))) {
        for (int i = 0; i < fr->dlc; i++)
            fr->data[i] = (uint8_t)REG_READ(TWAI_DATA_REG(off + i));
    }
    REG_WRITE(TWAI_CMD_REG, BIT(2)); /* RELEASE_BUF */
    return 0;
}

static bool can_pm_held = false;
static bool can_filter_set;
static bool can_single_filter = true;

__attribute__((section(".iram1.text")))
static void twai_isr(void *arg)
{
    (void)arg;
    uint32_t f = spin_lock_irqsave(&can_lock);
    uint32_t st = REG_READ(TWAI_INT_REG);
    if (st & BIT(0)) {
        struct dyad_twai_frame fr;
        while (can_hw_read_frame(&fr) == 0) {
            rx_q[rx_head % CAN_RXQ_LEN] = fr;
            rx_head++;
            can_rx_since_stat++;
            if (rx_head - rx_tail > CAN_RXQ_LEN) rx_tail = rx_head - CAN_RXQ_LEN;
        }
    }
    if (st & BIT(6)) can_diag.arb_lost++;
    if (st & (BIT(2) | BIT(5) | BIT(6) | BIT(7))) {
        err_events++;
        if (REG_READ(TWAI_STATUS_REG) & BIT(7)) bus_off_cnt++;
    }
    if (REG_READ(TWAI_STATUS_REG) & BIT(1))
        REG_WRITE(TWAI_CMD_REG, BIT(3)); /* Clear data overrun. */
    spin_unlock_irqrestore(&can_lock, f);
}

static XIP_TEXT int can_ioctl(void *priv, struct vfs_file *f, uint32_t cmd, void *arg)
{
    (void)priv; (void)f;
    if (cmd == DYAD_TWAI_RECOVER) {
        uint32_t fl = spin_lock_irqsave(&can_lock);
        pm_runtime_get(DYAD_PM_TWAI);
        REG_CLR_BIT(TWAI_MODE_REG, BIT(0)); /* exit reset mode to start recovery */
        pm_runtime_put(DYAD_PM_TWAI);
        spin_unlock_irqrestore(&can_lock, fl);
        return 0;
    }
    if (!arg) return -EINVAL;
    uint32_t fl = spin_lock_irqsave(&can_lock);
    pm_runtime_get(DYAD_PM_TWAI);
    REG_SET_BIT(SYSTEM_PERIP_CLK_EN0_REG, SYSTEM_CLK_EN_TWAI);
    REG_CLR_BIT(SYSTEM_PERIP_RST_EN0_REG, SYSTEM_CLK_EN_TWAI);
    int rc = 0;
    if (cmd == DYAD_TWAI_CFG) {
        struct dyad_can_timing bt;
        const struct dyad_twai_cfg *c = arg;
        if (c->bitrate == 0u) {
            REG_WRITE(TWAI_INT_ENA_REG, 0u);
            REG_WRITE(TWAI_MODE_REG, BIT(0)); /* reset mode */
            rx_tail = rx_head;
            if (can_pm_held) {
                can_pm_held = false;
                pm_runtime_put(DYAD_PM_TWAI);
            }
        } else if (c->bitrate < 25000u || c->bitrate > 1000000u || c->mode > 2) rc = -EINVAL;
        else if ((c->tx_pin != 0xff && (c->tx_pin > 48 || c->tx_pin == 46)) ||
                 (c->rx_pin != 0xff && c->rx_pin > 48)) rc = -EINVAL;
        else if ((c->tx_pin != 0xff && !dyad_pin_is_free(c->tx_pin)) ||
                 (c->rx_pin != 0xff && !dyad_pin_is_free(c->rx_pin))) rc = -EBUSY;
        else if (can_solve_bittiming(CONFIG_APB_FREQ_HZ, c->bitrate, &bt) < 0) rc = -EINVAL;
        else {
            REG_WRITE(TWAI_MODE_REG, BIT(0)); /* reset mode */
            rx_tail = rx_head;
            uint32_t btr0 = (bt.brp / 2u - 1u) | ((uint32_t)(bt.sjw - 1u) << 14);
            uint32_t btr1 = (uint32_t)(bt.tseg1 - 1u) | ((uint32_t)(bt.tseg2 - 1u) << 4);
            REG_WRITE(TWAI_BUS_TIMING_0_REG, btr0);
            REG_WRITE(TWAI_BUS_TIMING_1_REG, btr1);
            if (!can_filter_set) {
                for (unsigned i = 0; i < 4; i++)
                    REG_WRITE(TWAI_AMR0_REG + i * 4u, 0xffu);
            }
            REG_WRITE(TWAI_ERR_WARN_LIM_REG, 96u);
            REG_WRITE(TWAI_INT_ENA_REG, BIT(0) | BIT(2) | BIT(5) | BIT(6) | BIT(7));
            if (c->tx_pin != 0xff) gpio_route_out(c->tx_pin, 116); /* TWAI_TX_IDX */
            if (c->rx_pin != 0xff) gpio_route_in(c->rx_pin, 116);  /* TWAI_RX_IDX */
            uint32_t m = can_single_filter ? BIT(3) : 0;
            if (c->mode == 1) m |= BIT(1); /* LOM */
            else if (c->mode == 2) m |= BIT(2); /* STM */
            REG_WRITE(TWAI_MODE_REG, m);
            if (!can_pm_held) {
                pm_runtime_get(DYAD_PM_TWAI);
                can_pm_held = true;
            }
        }
    } else if (cmd == DYAD_TWAI_FILTER) {
        const struct dyad_twai_filter *flt = arg;
        uint32_t prev = REG_READ(TWAI_MODE_REG);
        REG_WRITE(TWAI_MODE_REG, prev | BIT(0));
        for (int i = 0; i < 4; i++) {
            REG_WRITE(TWAI_ACR0_REG + (uint32_t)i * 4u, (flt->code >> (24 - i * 8)) & 0xffu);
            REG_WRITE(TWAI_AMR0_REG + (uint32_t)i * 4u, (flt->mask >> (24 - i * 8)) & 0xffu);
        }
        can_filter_set = true;
        can_single_filter = flt->single_filter != 0;
        uint32_t next = can_single_filter ? prev | BIT(3) : prev & ~BIT(3);
        REG_WRITE(TWAI_MODE_REG, next);
    } else if (cmd == DYAD_TWAI_TX) {
        const struct dyad_twai_frame *fr = arg;
        uint32_t max_id = (fr->flags & BIT(0)) ? 0x1fffffffu : 0x7ffu;
        if (fr->dlc > 8 || fr->id > max_id || (fr->flags & ~7u)) rc = -EINVAL;
        else if (REG_READ(TWAI_MODE_REG) & (BIT(0) | BIT(1))) rc = -EIO;
        else if (!(REG_READ(TWAI_STATUS_REG) & BIT(2))) rc = -EAGAIN; /* TBS: TX buffer busy */
        else {
            uint32_t fi = (fr->dlc & 0x0fu) | ((fr->flags & 1u) ? BIT(7) : 0u) | ((fr->flags & 2u) ? BIT(6) : 0u);
            REG_WRITE(TWAI_DATA_REG(0), fi);
            int off = 5;
            if (fr->flags & 1u) {
                REG_WRITE(TWAI_DATA_REG(1), (fr->id >> 21) & 0xffu);
                REG_WRITE(TWAI_DATA_REG(2), (fr->id >> 13) & 0xffu);
                REG_WRITE(TWAI_DATA_REG(3), (fr->id >> 5) & 0xffu);
                REG_WRITE(TWAI_DATA_REG(4), (fr->id << 3) & 0xf8u);
            } else {
                REG_WRITE(TWAI_DATA_REG(1), (fr->id >> 3) & 0xffu);
                REG_WRITE(TWAI_DATA_REG(2), (fr->id << 5) & 0xe0u);
                off = 3;
            }
            if (!(fr->flags & BIT(1))) {
                for (int i = 0; i < fr->dlc; i++) REG_WRITE(TWAI_DATA_REG(off + i), fr->data[i]);
            }
            REG_WRITE(TWAI_CMD_REG, (fr->flags & 4u) ? BIT(4) : BIT(0));
        }
    } else if (cmd == DYAD_TWAI_RX) {
        struct dyad_twai_frame *fr = arg;
        if (rx_head != rx_tail) {
            *fr = rx_q[rx_tail % CAN_RXQ_LEN];
            rx_tail++;
        } else {
            rc = can_hw_read_frame(fr);
        }
    } else if (cmd == DYAD_TWAI_STATUS) {
        struct dyad_twai_status *st = arg;
        uint64_t now_us = (uint64_t)ktime_get_us();
        st->status_reg = REG_READ(TWAI_STATUS_REG);
        st->tx_err = (uint8_t)REG_READ(TWAI_TX_ERR_CNT_REG);
        st->rx_err = (uint8_t)REG_READ(TWAI_RX_ERR_CNT_REG);
        st->state = (uint8_t)can_update_err_state(&can_diag, st->tx_err, st->rx_err);
        st->rx_cnt = (uint8_t)(rx_head - rx_tail);
        if (can_last_stat_us && now_us > can_last_stat_us) {
            uint64_t dt_us = now_us - can_last_stat_us;
            uint32_t fps = (uint32_t)(((uint64_t)can_rx_since_stat * 1000000ULL) / dt_us);
            (void)can_bus_util_pct(fps, 108u, 500000u);
        }
        can_last_stat_us = now_us;
        can_rx_since_stat = 0u;
    } else {
        rc = -ENOTTY;
    }
    pm_runtime_put(DYAD_PM_TWAI);
    spin_unlock_irqrestore(&can_lock, fl);
    return rc;
}

static int can_poll(void *priv, struct vfs_file *f, int events)
{
    (void)priv; (void)f;
    uint32_t fl = spin_lock_irqsave(&can_lock);
    bool non_empty = rx_head != rx_tail ||
                     (can_pm_held && (REG_READ(TWAI_STATUS_REG) & BIT(0)));
    spin_unlock_irqrestore(&can_lock, fl);
    return ((events & DYAD_POLLIN) && non_empty) ? DYAD_POLLIN : 0;
}

static const struct dev_ops can_ops = { .ioctl = can_ioctl, .poll = can_poll };
static int can_dev_init(void)
{
    (void)irq_attach_ex(0, ETS_TWAI_INTR_SOURCE, CPU_INT_CAN, "twai", twai_isr, NULL, NULL);
    return dev_register("twai", &can_ops, NULL, DEV_F_LOCAL_ONLY);
}
driver_initcall(can_dev_init);
