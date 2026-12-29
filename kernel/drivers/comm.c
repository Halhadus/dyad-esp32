/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <dyad/kernel.h>
#include <dyad/gpio.h>
#include <dyad/dev.h>
#include <dyad/sync.h>
#include <dyad/power.h>
#include <dyad/time.h>
#include <dyad/cap_buses.h>
#include <dyad/bus_proto.h>
#include <uapi/dyad/ioctl.h>
#include "../arch/xtensa/regs.h"

#define SIG_I2C0_SCL 89
#define SIG_I2C0_SDA 90
#define SIG_I2C1_SCL 91
#define SIG_I2C1_SDA 92
#ifndef I2C_SCL_SP_CONF_REG
#define I2C_SCL_SP_CONF_REG(i) (I2C_BASE(i) + 0x80u)
#endif

static spinlock_t comm_lock = SPINLOCK_INIT;
static bool i2c_pm_held[2];
static struct dyad_i2c_health i2c_hlth[2];

static inline void comm_clk_enable(uint8_t bank, uint32_t bit)
{
    (void)bank;
    pm_runtime_get(bit == SYSTEM_CLK_EN_I2C0 ? DYAD_PM_I2C0 :
                   bit == SYSTEM_CLK_EN_I2C1 ? DYAD_PM_I2C1 :
                   bit == SYSTEM_CLK_EN_UART1 ? DYAD_PM_UART1 : DYAD_PM_UART2);
}

static inline void comm_clk_put(uint8_t bank, uint32_t bit)
{
    (void)bank;
    pm_runtime_put(bit == SYSTEM_CLK_EN_I2C0 ? DYAD_PM_I2C0 :
                   bit == SYSTEM_CLK_EN_I2C1 ? DYAD_PM_I2C1 :
                   bit == SYSTEM_CLK_EN_UART1 ? DYAD_PM_UART1 : DYAD_PM_UART2);
}

/* ================================================================ I2C0 / I2C1 */
/* ESP32-S3 I2C command encoding: opcode [13:11], ack_en [8], ack_exp [9], ack_val [10], byte_num [7:0] */
#define I2C_OP_RSTART (6u << 11)
#define I2C_OP_WRITE  (1u << 11)
#define I2C_OP_READ   (3u << 11)
#define I2C_OP_STOP   (2u << 11)
#define I2C_OP_END    (4u << 11)

static uint8_t i2c_busy[2] = { 0, 0 };

static XIP_TEXT int i2c_do_xfer(uintptr_t idx, struct dyad_i2c_xfer *x)
{
    if (x->addr > 0x7fu || x->rx_len > 32) return -EINVAL;
    if (x->tx_len > (x->rx_len ? 30u : 31u)) return -EINVAL;
    if (x->tx_len == 0 && x->rx_len == 0) return -EINVAL;

    comm_clk_enable(0, idx ? SYSTEM_CLK_EN_I2C1 : SYSTEM_CLK_EN_I2C0);
    uint32_t irq = spin_lock_irqsave(&comm_lock);
    if (i2c_busy[idx & 1u]) {
        spin_unlock_irqrestore(&comm_lock, irq);
        comm_clk_put(0, idx ? SYSTEM_CLK_EN_I2C1 : SYSTEM_CLK_EN_I2C0);
        return -EBUSY;
    }
    i2c_busy[idx & 1u] = 1u;
    REG_SET_BIT(I2C_FIFO_CONF_REG(idx), BIT(12) | BIT(13)); /* reset tx/rx fifos */
    memw();
    REG_CLR_BIT(I2C_FIFO_CONF_REG(idx), BIT(12) | BIT(13));
    memw();
    REG_WRITE(I2C_INT_CLR_REG(idx), 0xffffffffu);

    int cmd_idx = 0;
    if (x->tx_len > 0) {
        REG_WRITE(I2C_DATA_REG(idx), (uint32_t)(x->addr << 1));
        for (int i = 0; i < x->tx_len; i++) REG_WRITE(I2C_DATA_REG(idx), x->tx[i]);
        REG_WRITE(I2C_COMD_REG(idx, cmd_idx++), I2C_OP_RSTART);
        REG_WRITE(I2C_COMD_REG(idx, cmd_idx++), I2C_OP_WRITE | BIT(8) | (uint32_t)(x->tx_len + 1u));
    }
    if (x->rx_len > 0) {
        REG_WRITE(I2C_DATA_REG(idx), (uint32_t)((x->addr << 1) | 1u));
        REG_WRITE(I2C_COMD_REG(idx, cmd_idx++), I2C_OP_RSTART);
        REG_WRITE(I2C_COMD_REG(idx, cmd_idx++), I2C_OP_WRITE | BIT(8) | 1u);
        if (x->rx_len > 1)
            REG_WRITE(I2C_COMD_REG(idx, cmd_idx++), I2C_OP_READ | (uint32_t)(x->rx_len - 1u));
        REG_WRITE(I2C_COMD_REG(idx, cmd_idx++), I2C_OP_READ | BIT(10) | 1u); /* NACK last */
    }
    REG_WRITE(I2C_COMD_REG(idx, cmd_idx++), I2C_OP_STOP);
    REG_WRITE(I2C_COMD_REG(idx, cmd_idx++), I2C_OP_END);

    REG_SET_BIT(I2C_CTR_REG(idx), BIT(11)); /* CONF_UPGATE */
    memw();
    REG_SET_BIT(I2C_CTR_REG(idx), BIT(5));  /* TRANS_START */
    spin_unlock_irqrestore(&comm_lock, irq);

    const uint32_t timeout = BIT(8) | BIT(13) | BIT(14);
    const uint32_t fifo_error = BIT(2) | BIT(6) | BIT(11) | BIT(12);
    const uint32_t terminal = BIT(7) | BIT(10) | BIT(5) | timeout | fifo_error;
    ktime_t deadline = ktime_get_us() + 50000;
    uint32_t raw;
    do {
        for (unsigned i = 0; i < 32u; i++) {
            raw = REG_READ(I2C_INT_RAW_REG(idx));
            if (raw & terminal) break;
        }
    } while (!(raw & terminal) && ktime_get_us() < deadline);

    int r = 0;
    irq = spin_lock_irqsave(&comm_lock);
    if (raw & BIT(5)) r = -EAGAIN;  /* arbitration lost */
    else if (raw & BIT(10)) r = -ENXIO; /* NACK */
    else if (raw & fifo_error) r = -EIO;
    else if (!(raw & terminal) || (raw & timeout)) r = -ETIMEDOUT;
    else {
        for (int i = 0; i < x->rx_len; i++)
            x->rx[i] = (uint8_t)(REG_READ(I2C_DATA_REG(idx)) & 0xffu);
    }
    if (r == -ETIMEDOUT || r == -EIO) {
        REG_SET_BIT(I2C_CTR_REG(idx), BIT(10)); /* FSM_RST */
        REG_SET_BIT(I2C_CTR_REG(idx), BIT(11)); /* CONF_UPGATE */
    }
    if (r == -ETIMEDOUT || r == -ENXIO)
        (void)i2c_health_record(&i2c_hlth[idx], r == -ETIMEDOUT ? I2C_ERR_STRETCH_TO : I2C_ERR_NACK_ADDR);
    REG_WRITE(I2C_INT_CLR_REG(idx), raw & terminal);
    i2c_busy[idx & 1u] = 0u;
    spin_unlock_irqrestore(&comm_lock, irq);
    comm_clk_put(0, idx ? SYSTEM_CLK_EN_I2C1 : SYSTEM_CLK_EN_I2C0);
    return r;
}

static XIP_TEXT int i2c_ioctl(void *priv, struct vfs_file *f, uint32_t cmd, void *arg)
{
    (void)f;
    uintptr_t idx = (uintptr_t)priv;
    if (!arg) return -EINVAL;
    if (cmd == DYAD_PERIPH_CAPS) {
        struct dyad_periph_caps *c = arg;
        memset(c, 0, sizeof(*c));
        snprintf(c->name, sizeof(c->name), "i2c%u", (unsigned)idx);
        c->base = I2C_BASE(idx);
        c->clock_ready = 1;
        c->pin_attached = 1;
        return 0;
    }
    if (cmd == DYAD_I2C_SET_CFG) {
        const struct dyad_i2c_cfg *cfg = arg;
        if (cfg->freq_hz == 0) {
            uint32_t irq = spin_lock_irqsave(&comm_lock);
            if (i2c_busy[idx]) { spin_unlock_irqrestore(&comm_lock, irq); return -EBUSY; }
            if (i2c_pm_held[idx ? 1 : 0]) {
                i2c_pm_held[idx ? 1 : 0] = false;
                comm_clk_put(0, idx ? SYSTEM_CLK_EN_I2C1 : SYSTEM_CLK_EN_I2C0);
            }
            spin_unlock_irqrestore(&comm_lock, irq);
            return 0;
        }
        if (cfg->freq_hz > 1000000u || cfg->sda_pin == cfg->scl_pin) return -EINVAL;
        if (!dyad_pin_is_free(cfg->sda_pin) || !dyad_pin_is_free(cfg->scl_pin)) return -EBUSY;
        uint32_t irq = spin_lock_irqsave(&comm_lock);
        if (i2c_busy[idx]) { spin_unlock_irqrestore(&comm_lock, irq); return -EBUSY; }
        if (!i2c_pm_held[idx ? 1 : 0]) {
            comm_clk_enable(0, idx ? SYSTEM_CLK_EN_I2C1 : SYSTEM_CLK_EN_I2C0);
            i2c_pm_held[idx ? 1 : 0] = true;
        }
        uint32_t half = 40000000u / (cfg->freq_hz * 2u), act_hz = 0;
        int32_t err_ppm = 0;
        (void)clk_solve_div(40000000u, cfg->freq_hz * 2u, 511u, &half, &act_hz, &err_ppm);
        if (half < 2u) half = 2u;
        if (half > 511u) half = 511u;
        REG_WRITE(I2C_SCL_LOW_REG(idx), half);
        REG_WRITE(I2C_SCL_HIGH_REG(idx), half);
        REG_WRITE(I2C_SDA_HOLD_REG(idx), half / 4u);
        REG_WRITE(I2C_SDA_SAMPLE_REG(idx), half / 2u);
        REG_WRITE(I2C_CTR_REG(idx), BIT(4) | BIT(1) | BIT(0)); /* MS_MODE | SCL/SDA_FORCE_OUT (open-drain) */
        REG_SET_BIT(I2C_CTR_REG(idx), BIT(11));
        memw();
        int scl_sig = idx ? SIG_I2C1_SCL : SIG_I2C0_SCL;
        int sda_sig = idx ? SIG_I2C1_SDA : SIG_I2C0_SDA;
        REG_SET_BIT(GPIO_PIN_REG(cfg->scl_pin), BIT(2));
        REG_SET_BIT(GPIO_PIN_REG(cfg->sda_pin), BIT(2));
        gpio_set_pull(cfg->scl_pin, true, false);
        gpio_set_pull(cfg->sda_pin, true, false);
        gpio_route_out(cfg->scl_pin, scl_sig);
        gpio_route_in(cfg->scl_pin, scl_sig);
        gpio_route_out(cfg->sda_pin, sda_sig);
        gpio_route_in(cfg->sda_pin, sda_sig);
        spin_unlock_irqrestore(&comm_lock, irq);
        return 0;
    }
    if (cmd == DYAD_I2C_XFER) {
        const struct dyad_i2c_xfer *xf = arg;
        if (!xf || idx > 1 || !i2c_addr_valid(xf->addr, false)) return -EINVAL;
        struct dyad_i2c_msg msg;
        memset(&msg, 0, sizeof(msg));
        msg.addr = xf->addr;
        msg.len = (uint16_t)(xf->tx_len ? xf->tx_len : xf->rx_len);
        msg.is_read = (xf->tx_len == 0 && xf->rx_len > 0) ? 1u : 0u;
        msg.clk_hz = 100000u;
        if (msg.len > 0u && i2c_msg_validate(&msg) < 0) return -EINVAL;
        return i2c_do_xfer(idx, arg);
    }
    if (cmd == DYAD_I2C_SET_ADV) {
        const struct dyad_i2c_adv *adv = arg;
        uint32_t irq = spin_lock_irqsave(&comm_lock);
        if (i2c_busy[idx]) { spin_unlock_irqrestore(&comm_lock, irq); return -EBUSY; }
        comm_clk_enable(0, idx ? SYSTEM_CLK_EN_I2C1 : SYSTEM_CLK_EN_I2C0);
        uint32_t ctr = REG_READ(I2C_CTR_REG(idx));
        if (adv->mode) ctr &= ~BIT(4); else ctr |= BIT(4);
        REG_WRITE(I2C_CTR_REG(idx), ctr | BIT(11));
        uint32_t sa = (adv->slave_addr & (adv->addr_10bit ? 0x3ffu : 0x7fu));
        if (adv->addr_10bit) sa |= BIT(31);
        REG_WRITE(I2C_SLAVE_ADDR_REG(idx), sa);
        uint32_t fc = (adv->glitch_filter & 7u) | ((adv->glitch_filter & 7u) << 4);
        if (adv->glitch_filter) fc |= BIT(8) | BIT(9);
        REG_WRITE(I2C_FILTER_CFG_REG(idx), fc);
        if (adv->timeout_us)
            REG_WRITE(I2C_TO_REG(idx), (adv->timeout_us & 0x1fu) | BIT(5));
        REG_SET_BIT(I2C_CTR_REG(idx), BIT(11));
        comm_clk_put(0, idx ? SYSTEM_CLK_EN_I2C1 : SYSTEM_CLK_EN_I2C0);
        spin_unlock_irqrestore(&comm_lock, irq);
        return 0;
    }
    if (cmd == DYAD_I2C_RECOVER) {
        uint32_t irq = spin_lock_irqsave(&comm_lock);
        if (i2c_busy[idx]) { spin_unlock_irqrestore(&comm_lock, irq); return -EBUSY; }
        comm_clk_enable(0, idx ? SYSTEM_CLK_EN_I2C1 : SYSTEM_CLK_EN_I2C0);
        /* Hardware 9-pulse SCL bus recovery + FIFO reset */
        REG_SET_BIT(I2C_SCL_SP_CONF_REG(idx), (9u << 1) | BIT(0));
        REG_SET_BIT(I2C_FIFO_CONF_REG(idx), BIT(12) | BIT(13));
        memw();
        REG_CLR_BIT(I2C_FIFO_CONF_REG(idx), BIT(12) | BIT(13));
        REG_WRITE(I2C_INT_CLR_REG(idx), 0xffffffffu);
        i2c_hlth[idx].recoveries++;
        i2c_hlth[idx].sda_stuck = 0u;
        i2c_hlth[idx].scl_stuck = 0u;
        comm_clk_put(0, idx ? SYSTEM_CLK_EN_I2C1 : SYSTEM_CLK_EN_I2C0);
        spin_unlock_irqrestore(&comm_lock, irq);
        return 0;
    }
    return -ENOTTY;
}

/* ================================================================ UART1 / UART2 */
extern int uhci0_bind_uart(int uart_idx);
extern int uhci0_tx(int uart_idx, const void *buf, size_t len);
extern int uhci0_rx(int uart_idx, void *buf, size_t len);
static bool aux_uart_dma[3];

static uint32_t aux_uart_base(uintptr_t idx) { return idx == 1 ? DR_UART1_BASE : DR_UART2_BASE; }

static void aux_uart_clk(uintptr_t idx)
{
    REG_SET_BIT(SYSTEM_PERIP_CLK_EN0_REG, SYSTEM_CLK_EN_UART_MEM);
    pm_runtime_get(idx == 1 ? DYAD_PM_UART1 : DYAD_PM_UART2);
}

static void aux_uart_clk_put(uintptr_t idx)
{
    pm_runtime_put(idx == 1 ? DYAD_PM_UART1 : DYAD_PM_UART2);
}

static ssize_t aux_uart_write(void *priv, struct vfs_file *f, const void *buf, size_t n)
{
    (void)f;
    if (n && !buf) return -EINVAL;
    uintptr_t idx = (uintptr_t)priv;
    if (idx <= 2 && aux_uart_dma[idx] && n > 0) {
        aux_uart_clk(idx);
        int r = uhci0_tx((int)idx, buf, n);
        aux_uart_clk_put(idx);
        if (r != -ENODEV && r != -EOPNOTSUPP) return r;
    }
    uint32_t base = aux_uart_base(idx);
    aux_uart_clk(idx);
    const uint8_t *p = buf;
    for (size_t i = 0; i < n; i++) {
        unsigned timeout = 50000;
        while (((REG_READ(UART_STATUS_REG(base)) >> 16) & 0x3ffu) >= 126u && --timeout) { }
        if (!timeout) { aux_uart_clk_put(idx); return i ? (ssize_t)i : -ETIMEDOUT; }
        REG_WRITE(UART_FIFO_REG(base), p[i]);
    }
    aux_uart_clk_put(idx);
    return (ssize_t)n;
}

static ssize_t aux_uart_read(void *priv, struct vfs_file *f, void *buf, size_t n)
{
    (void)f;
    if (n && !buf) return -EINVAL;
    uintptr_t idx = (uintptr_t)priv;
    if (idx <= 2 && aux_uart_dma[idx] && n > 0) {
        aux_uart_clk(idx);
        int r = uhci0_rx((int)idx, buf, n);
        aux_uart_clk_put(idx);
        if (r != -ENODEV && r != -EOPNOTSUPP) return r;
    }
    uint32_t base = aux_uart_base(idx);
    aux_uart_clk(idx);
    uint8_t *p = buf;
    size_t got = 0;
    while (got < n && (REG_READ(UART_STATUS_REG(base)) & 0x3ffu) > 0) {
        p[got++] = (uint8_t)(REG_READ(UART_FIFO_REG(base)) & 0xffu);
    }
    aux_uart_clk_put(idx);
    return (ssize_t)got;
}

static void aux_uart_sync(uint32_t base)
{
    REG_SET_BIT(UART_ID_REG(base), BIT(31));
    memw();
    for (unsigned i = 0; i < 10000u; i++) {
        if (!(REG_READ(UART_ID_REG(base)) & BIT(31))) break;
    }
}

static int aux_uart_ioctl(void *priv, struct vfs_file *f, uint32_t cmd, void *arg)
{
    (void)f;
    uintptr_t idx = (uintptr_t)priv;
    uint32_t base = aux_uart_base(idx);
    if (cmd == DYAD_PERIPH_CAPS && arg) {
        struct dyad_periph_caps *c = arg;
        memset(c, 0, sizeof(*c));
        snprintf(c->name, sizeof(c->name), "uart%u", (unsigned)idx);
        c->base = base;
        c->clock_ready = 1;
        c->pin_attached = 1;
        return 0;
    }
    aux_uart_clk(idx);
    int r = 0;
    if (cmd == DYAD_UART_SET_CFG && arg) {
        const struct dyad_uart_cfg *cfg = arg;
        if (cfg->baud == 0 || cfg->baud > 5000000u || cfg->data_bits < 5 || cfg->data_bits > 8) {
            r = -EINVAL;
            goto out;
        }
        uint32_t sclk_div, div_int, div_frac;
        r = uart_solve_clock(power_get_apb_hz(), cfg->baud, &sclk_div, &div_int, &div_frac);
        if (r < 0) goto out;
        REG_WRITE(UART_CLK_CONF_REG(base), (1u << 20) | BIT(22) | BIT(24) | BIT(25) |
                  ((sclk_div - 1u) << UART_SCLK_DIV_SHIFT));
        memw();
        REG_WRITE(UART_CLKDIV_REG(base), div_int | (div_frac << 20));
        uint32_t conf0 = REG_READ(UART_CONF0_REG(base)) & ~0x3fu;
        conf0 |= ((uint32_t)(cfg->data_bits - 5u) << 2);
        if (cfg->stop_bits == 2) conf0 |= (3u << 4);
        else conf0 |= (1u << 4);
        if (cfg->parity) {
            conf0 |= BIT(1);
            if (cfg->parity == 1) conf0 |= BIT(0);
        }
        conf0 |= BIT(25) | BIT(28); /* CLK_EN | MEM_CLK_EN */
        REG_WRITE(UART_CONF0_REG(base), conf0);
        REG_SET_BIT(UART_CONF0_REG(base), BIT(17) | BIT(18));
        memw();
        REG_CLR_BIT(UART_CONF0_REG(base), BIT(17) | BIT(18));
        aux_uart_sync(base);
    } else if (cmd == DYAD_UART_SET_MODE && arg) {
        uint32_t mode = *(uint32_t *)arg;
        if (mode > DYAD_UART_MODE_LOOPBACK) {
            r = -EINVAL;
            goto out;
        }
        REG_CLR_BIT(UART_CONF0_REG(base), BIT(14) | BIT(16));
        REG_CLR_BIT(UART_RS485_CONF_REG(base), BIT(0));
        if (mode == DYAD_UART_MODE_RS485) REG_SET_BIT(UART_RS485_CONF_REG(base), BIT(0));
        else if (mode == DYAD_UART_MODE_IRDA) REG_SET_BIT(UART_CONF0_REG(base), BIT(16));
        else if (mode == DYAD_UART_MODE_LOOPBACK) REG_SET_BIT(UART_CONF0_REG(base), BIT(14));
        else if (mode != DYAD_UART_MODE_NORMAL) r = -EINVAL;
        if (r == 0) aux_uart_sync(base);
    } else if (cmd == DYAD_UART_SET_FLOW && arg) {
        const struct dyad_uart_flow *fl = arg;
        uint32_t threshold = fl->rx_thresh ? fl->rx_thresh : 96u;
        if (fl->hw_rts && threshold >= 128u) {
            r = -EINVAL;
            goto out;
        }
        if (fl->hw_rts) {
            uint32_t mem = REG_READ(UART_MEM_CONF_REG(base)) & ~UART_RX_FLOW_THRHD_MASK;
            REG_WRITE(UART_MEM_CONF_REG(base), mem | (threshold << UART_RX_FLOW_THRHD_SHIFT));
            REG_SET_BIT(UART_CONF1_REG(base), UART_RX_FLOW_EN);
        } else {
            REG_CLR_BIT(UART_CONF1_REG(base), UART_RX_FLOW_EN);
        }
        if (fl->hw_cts) REG_SET_BIT(UART_CONF0_REG(base), UART_TX_FLOW_EN);
        else REG_CLR_BIT(UART_CONF0_REG(base), UART_TX_FLOW_EN);
        aux_uart_sync(base);
    } else if (cmd == DYAD_UART_AUTOBAUD && arg) {
        REG_SET_BIT(UART_CONF0_REG(base), UART_AUTOBAUD_EN);
        aux_uart_sync(base);
        uint32_t hi = REG_READ(UART_HIGHPULSE_REG(base)) & 0xfffu;
        uint32_t lo = REG_READ(UART_LOWPULSE_REG(base)) & 0xfffu;
        uint32_t minp = (hi && lo) ? MIN(hi, lo) : (hi ? hi : lo);
        uint32_t conf = REG_READ(UART_CLK_CONF_REG(base));
        uint32_t sclk_div = ((conf >> UART_SCLK_DIV_SHIFT) & 0xffu) + 1u;
        *(uint32_t *)arg = minp ? power_get_apb_hz() / sclk_div / minp : 0u;
        REG_CLR_BIT(UART_CONF0_REG(base), UART_AUTOBAUD_EN);
        aux_uart_sync(base);
    } else if (cmd == DYAD_UART_SET_PATTERN && arg) {
        const struct dyad_uart_pattern *pt = arg;
        REG_WRITE(UART_AT_CMD_CHAR_REG(base), (pt->ch & 0xffu) | ((uint32_t)pt->num << 8));
        REG_WRITE(UART_AT_CMD_PRECNT_REG(base), pt->pre_idle & 0xffffu);
        REG_WRITE(UART_AT_CMD_POSTCNT_REG(base), pt->post_idle & 0xffffu);
        REG_WRITE(UART_AT_CMD_GAPTOUT_REG(base), pt->gap_tout & 0xffffu);
    } else if (cmd == DYAD_UART_SET_WAKEUP && arg) {
        REG_WRITE(UART_SLEEP_CONF_REG(base), (*(const uint32_t *)arg) & 0x3ffu);
    } else if (cmd == DYAD_UART_USE_DMA && arg) {
        uint32_t en = *(const uint32_t *)arg;
        if (en && idx <= 2) {
            r = uhci0_bind_uart((int)idx);
            if (r == 0) aux_uart_dma[idx] = true;
        } else if (idx <= 2) {
            aux_uart_dma[idx] = false;
        }
    } else if (cmd == DYAD_UART_FLUSH) {
        unsigned timeout = 100000;
        while (((REG_READ(UART_STATUS_REG(base)) >> 16) & 0x3ffu) != 0 && --timeout) { }
        if (!timeout) r = -ETIMEDOUT;
    } else {
        r = -ENOTTY;
    }
out:
    aux_uart_clk_put(idx);
    return r;
}

static const struct dev_ops i2c_ops = { .ioctl = i2c_ioctl };
static const struct dev_ops aux_uart_ops = {
    .read = aux_uart_read, .write = aux_uart_write, .ioctl = aux_uart_ioctl
};

static int comm_dev_init(void)
{
    dev_register("i2c0", &i2c_ops, (void *)0, DEV_F_LOCAL_ONLY);
    dev_register("i2c1", &i2c_ops, (void *)1, DEV_F_LOCAL_ONLY);
    dev_register("uart1", &aux_uart_ops, (void *)1, DEV_F_LOCAL_ONLY);
    return dev_register("uart2", &aux_uart_ops, (void *)2, DEV_F_LOCAL_ONLY);
}
driver_initcall(comm_dev_init);
