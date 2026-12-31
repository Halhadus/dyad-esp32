/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <dyad/kernel.h>
#include <dyad/host.h>
#include <dyad/dev.h>
#include <dyad/sync.h>
#include <uapi/dyad/ioctl.h>
#include <dyad/irq.h>
#include <dyad/cap_buses.h>
#include <dyad/bus_proto.h>
#include "../arch/xtensa/regs.h"

static struct dyad_uart_meta u0_fc_meta;
static uint8_t u0_pat_ch = '\n';

extern int uhci0_bind_uart(int uart_idx);
extern int uhci0_tx(int uart_idx, const void *buf, size_t len);
extern int uhci0_rx(int uart_idx, void *buf, size_t len);

/* The UART may receive a complete host frame before the polling thread runs. */
#define U0_RX_RING_SZ 2048u
STATIC_ASSERT((U0_RX_RING_SZ & (U0_RX_RING_SZ - 1u)) == 0 &&
              U0_RX_RING_SZ - 1u >= HOST_FRAME_MAX, "UART RX ring must fit a host frame");
static uint8_t u0_rx_ring[U0_RX_RING_SZ];
static volatile uint32_t u0_rx_head = 0, u0_rx_tail = 0;
static volatile uint32_t u0_rx_drops = 0, u0_pat_hits = 0, u0_tout_hits = 0;
static bool u0_use_dma = false;
static bool u0_irq_ready = false;

static struct dyad_uart_cfg u0_cfg = { 115200, 8, 0, 1, 0 };
static uint32_t u0_apb_hz = CONFIG_APB_FREQ_HZ;
static uint32_t u0_open_refs;
static uint32_t u0_saved_clkdiv;
static uint32_t u0_saved_clkconf;
static uint32_t u0_saved_conf0;
static struct dyad_uart_cfg u0_saved_cfg;
static bool u0_uio_claimed;

static uint32_t uart0_source_hz(uint32_t apb_hz, uint32_t conf)
{
    uint32_t sel = (conf >> 20) & 3u;
    if (sel == 1u) return apb_hz ? apb_hz : CONFIG_APB_FREQ_HZ;
    if (sel == 2u) return 17500000u;
    return CONFIG_XTAL_FREQ_HZ;
}

static int uart0_write_clkdiv(uint32_t apb_hz, uint32_t baud)
{
    uint32_t conf = REG_READ(UART_CLK_CONF_REG(DR_UART0_BASE));
    uint32_t sclk_div, div_int, div_frac;
    int r = uart_solve_clock(uart0_source_hz(apb_hz, conf), baud, &sclk_div, &div_int, &div_frac);
    if (r < 0) return r;
    REG_WRITE(UART_CLK_CONF_REG(DR_UART0_BASE),
              (conf & ~UART_SCLK_DIV_FIELDS) | ((sclk_div - 1u) << UART_SCLK_DIV_SHIFT));
    REG_WRITE(UART_CLKDIV_REG(DR_UART0_BASE), (div_frac << 20) | div_int);
    return 0;
}

static spinlock_t uart_tx_lock = SPINLOCK_INIT;
static spinlock_t uart_rx_lock = SPINLOCK_INIT;

static void uart0_isr(void *arg)
{
    (void)arg;
    uint32_t f = spin_lock_irqsave(&uart_rx_lock);
    uint32_t st = REG_READ(UART_INT_ST_REG(DR_UART0_BASE));
    REG_WRITE(UART_INT_CLR_REG(DR_UART0_BASE), st);
    if (st & BIT(18)) u0_pat_hits++;
    if (st & BIT(8))  u0_tout_hits++;
    while ((REG_READ(UART_STATUS_REG(DR_UART0_BASE)) & UART_RXFIFO_CNT_MASK) != 0) {
        uint8_t b = (uint8_t)(REG_READ(UART_FIFO_REG(DR_UART0_BASE)) & 0xffu);
        uint32_t next = (u0_rx_head + 1u) & (U0_RX_RING_SZ - 1u);
        if (next == u0_rx_tail) { u0_rx_drops++; break; }
        u0_rx_ring[u0_rx_head] = b;
        u0_rx_head = next;
    }
    spin_unlock_irqrestore(&uart_rx_lock, f);
}

bool uart0_is_app_owned(void)
{
    return u0_open_refs > 0 || u0_uio_claimed;
}

bool uart0_is_raw(void)
{
    return u0_cfg.raw != 0;
}

void uart0_uio_claim(bool claimed)
{
    uint32_t f = spin_lock_irqsave(&uart_tx_lock);
    u0_uio_claimed = claimed;
    spin_unlock_irqrestore(&uart_tx_lock, f);
}

void uart0_tx_flush(void);

static int uart0_apply_cfg(const struct dyad_uart_cfg *c)
{
    uint32_t f = spin_lock_irqsave(&uart_tx_lock);
    uart0_tx_flush();
    int r = uart0_write_clkdiv(u0_apb_hz, c->baud);
    if (r < 0) {
        spin_unlock_irqrestore(&uart_tx_lock, f);
        return r;
    }
    uint32_t conf0 = REG_READ(UART_CONF0_REG(DR_UART0_BASE)) & ~0x3fu;
    uint32_t db = (c->data_bits >= 5 && c->data_bits <= 8) ? (uint32_t)(c->data_bits - 5) : 3u;
    conf0 |= (db << 2);
    if (c->stop_bits == 2) conf0 |= (3u << 4);
    else conf0 |= (1u << 4);
    if (c->parity == 1) conf0 |= (1u << 1) | 1u;
    else if (c->parity == 2) conf0 |= (1u << 1);
    REG_WRITE(UART_CONF0_REG(DR_UART0_BASE), conf0);
    REG_SET_BIT(DR_UART0_BASE + 0x80u, BIT(31)); /* UART_REG_UPDATE */
    u0_cfg = *c;
    spin_unlock_irqrestore(&uart_tx_lock, f);
    return 0;
}

void uart0_tx_flush(void)
{
    for (unsigned i = 0; i < 200000; i++) {
        if (((REG_READ(UART_STATUS_REG(DR_UART0_BASE)) & UART_TXFIFO_CNT_MASK) >> 16) == 0)
            break;
    }
}

void uart0_reclock(uint32_t apb_hz)
{
    if (!apb_hz || apb_hz == u0_apb_hz) return;
    uint32_t f = spin_lock_irqsave(&uart_tx_lock);
    if (apb_hz != u0_apb_hz) {
        u0_apb_hz = apb_hz;
        uint32_t sel = (REG_READ(UART_CLK_CONF_REG(DR_UART0_BASE)) >> 20) & 3u;
        if (sel == 1u) {
            uart0_tx_flush();
            if (uart0_write_clkdiv(apb_hz, u0_cfg.baud ? u0_cfg.baud : 115200u) == 0)
                REG_SET_BIT(UART_ID_REG(DR_UART0_BASE), BIT(31));
        }
    }
    spin_unlock_irqrestore(&uart_tx_lock, f);
}

void uart0_init(void)
{
    REG_SET_BIT(SYSTEM_PERIP_CLK_EN0_REG, SYSTEM_CLK_EN_UART0);
}

static bool uart0_put(uint8_t byte, uint32_t max_spins)
{
    for (unsigned attempt = 0; attempt < max_spins; attempt++) {
        if (((REG_READ(UART_STATUS_REG(DR_UART0_BASE)) & UART_TXFIFO_CNT_MASK) >> 16) < 126) {
            REG_WRITE(UART_FIFO_REG(DR_UART0_BASE), byte);
            return true;
        }
    }
    return false;
}

int uart0_write_polled(const char *s, size_t n)
{
    size_t i;
    for (i = 0; i < n; i++) {
        if (s[i] == '\n' && !uart0_put('\r', 50000u)) break;
        if (!uart0_put((uint8_t)s[i], 50000u)) break;
    }
    return (int)i;
}

int uart0_write_bytes(const char *s, size_t n, bool raw)
{
    if (u0_use_dma && raw && n >= 16u) {
        int r = uhci0_tx(0, s, n);
        if (r != -ENODEV && r != -EOPNOTSUPP) return r;
    }
    uint32_t f = spin_lock_irqsave(&uart_tx_lock);
    size_t i;
    for (i = 0; i < n; i++) {
        if (!raw && s[i] == '\n' && !uart0_put('\r', 200000u)) break;
        if (!uart0_put((uint8_t)s[i], 200000u)) break;
    }
    spin_unlock_irqrestore(&uart_tx_lock, f);
    return (int)i;
}

int uart0_write(const char *s, size_t n)
{
    return uart0_write_bytes(s, n, u0_cfg.raw != 0);
}

/* Bound each interrupt-disabled RX burst to one full-speed USB packet. */
XIP_TEXT size_t uart0_read_buf(uint8_t *buf, size_t n)
{
    uint32_t f = spin_lock_irqsave(&uart_rx_lock);
    size_t got = 0;
    n = MIN(n, 64u);
    while (got < n && u0_rx_head != u0_rx_tail) {
        size_t available = (u0_rx_head - u0_rx_tail) & (U0_RX_RING_SZ - 1u);
        size_t span = MIN(MIN(n - got, available), U0_RX_RING_SZ - u0_rx_tail);
        memcpy(buf + got, u0_rx_ring + u0_rx_tail, span);
        u0_rx_tail = (u0_rx_tail + span) & (U0_RX_RING_SZ - 1u);
        got += span;
    }
    while (got < n && (REG_READ(UART_STATUS_REG(DR_UART0_BASE)) & UART_RXFIFO_CNT_MASK))
        buf[got++] = (uint8_t)REG_READ(UART_FIFO_REG(DR_UART0_BASE));
    spin_unlock_irqrestore(&uart_rx_lock, f);
    return got;
}

XIP_TEXT int uart0_read_byte(void)
{
    uint8_t byte;
    return uart0_read_buf(&byte, 1) ? (int)byte : -1;
}

static XIP_TEXT int u0_open(void *priv, struct vfs_file *f, int flags)
{
    (void)priv; (void)f; (void)flags;
    uint32_t irq = spin_lock_irqsave(&uart_tx_lock);
    if (u0_open_refs == 0) {
        u0_saved_clkdiv = REG_READ(UART_CLKDIV_REG(DR_UART0_BASE));
        u0_saved_clkconf = REG_READ(UART_CLK_CONF_REG(DR_UART0_BASE));
        u0_saved_conf0 = REG_READ(UART_CONF0_REG(DR_UART0_BASE));
        u0_saved_cfg = u0_cfg;
    }
    u0_open_refs++;
    spin_unlock_irqrestore(&uart_tx_lock, irq);
    return 0;
}

static XIP_TEXT int u0_close(void *priv, struct vfs_file *f)
{
    (void)priv; (void)f;
    uint32_t irq = spin_lock_irqsave(&uart_tx_lock);
    if (u0_open_refs && --u0_open_refs == 0) {
        uart0_tx_flush();
        REG_WRITE(UART_CLK_CONF_REG(DR_UART0_BASE), u0_saved_clkconf);
        REG_WRITE(UART_CLKDIV_REG(DR_UART0_BASE), u0_saved_clkdiv);
        REG_WRITE(UART_CONF0_REG(DR_UART0_BASE), u0_saved_conf0);
        REG_SET_BIT(DR_UART0_BASE + 0x80u, BIT(31));
        u0_cfg = u0_saved_cfg;
        u0_cfg.raw = 0;
        u0_use_dma = false;
    }
    spin_unlock_irqrestore(&uart_tx_lock, irq);
    return 0;
}

static XIP_TEXT ssize_t u0_read(void *priv, struct vfs_file *f, void *buf, size_t n)
{
    (void)priv; (void)f;
    if (!buf) return -EINVAL;
    if (u0_use_dma && n > 0) {
        int r = uhci0_rx(0, buf, n);
        if (r != -ENODEV && r != -EOPNOTSUPP) return r;
    }
    uint8_t *p = buf;
    size_t got = 0;
    while (got < n) {
        size_t chunk = uart0_read_buf(p + got, n - got);
        if (!chunk) break;
        got += chunk;
    }
    return (ssize_t)got;
}

static XIP_TEXT ssize_t u0_write(void *priv, struct vfs_file *f, const void *buf, size_t n)
{
    (void)priv; (void)f;
    if (!buf) return -EINVAL;
    return uart0_write(buf, n);
}

static XIP_TEXT int u0_ioctl(void *priv, struct vfs_file *f, uint32_t cmd, void *arg)
{
    (void)priv; (void)f;
    if (cmd == DYAD_UART_SET_CFG && arg) {
        const struct dyad_uart_cfg *uc = arg;
        if (uart_admit_rate(uc->baud, 1024u, 2000u) < 0 && uc->baud > 921600u) return -EINVAL;
        return uart0_apply_cfg(uc);
    }
    if (cmd == DYAD_UART_GET_CFG && arg) { *(struct dyad_uart_cfg *)arg = u0_cfg; return 0; }
    if (cmd == DYAD_TTY_SET_RAW && arg) {
        uint32_t irq = spin_lock_irqsave(&uart_tx_lock);
        u0_cfg.raw = (*(const uint32_t *)arg) ? 1u : 0u;
        spin_unlock_irqrestore(&uart_tx_lock, irq);
        return 0;
    }
    if (cmd == DYAD_UART_FLUSH) { uart0_tx_flush(); return 0; }
    if (cmd == DYAD_UART_SET_FLOW && arg) {
        const struct dyad_uart_flow *fl = arg;
        const uint32_t base = DR_UART0_BASE;
        uint32_t threshold = fl->rx_thresh ? fl->rx_thresh : 96u;
        if (fl->hw_rts && threshold >= 128u) return -EINVAL;
        uint32_t irq = spin_lock_irqsave(&uart_tx_lock);
        if (fl->hw_rts) {
            uint32_t mem = REG_READ(UART_MEM_CONF_REG(base)) & ~UART_RX_FLOW_THRHD_MASK;
            REG_WRITE(UART_MEM_CONF_REG(base), mem | (threshold << UART_RX_FLOW_THRHD_SHIFT));
            REG_SET_BIT(UART_CONF1_REG(base), UART_RX_FLOW_EN);
        } else {
            REG_CLR_BIT(UART_CONF1_REG(base), UART_RX_FLOW_EN);
        }
        if (fl->hw_cts) REG_SET_BIT(UART_CONF0_REG(base), UART_TX_FLOW_EN);
        else REG_CLR_BIT(UART_CONF0_REG(base), UART_TX_FLOW_EN);
        REG_SET_BIT(UART_ID_REG(base), BIT(31));
        spin_unlock_irqrestore(&uart_tx_lock, irq);
        return 0;
    }
    if (cmd == DYAD_UART_AUTOBAUD && arg) {
        REG_SET_BIT(UART_CONF0_REG(DR_UART0_BASE), UART_AUTOBAUD_EN);
        REG_SET_BIT(UART_ID_REG(DR_UART0_BASE), BIT(31));
        uint32_t hi = REG_READ(UART_HIGHPULSE_REG(DR_UART0_BASE)) & 0xfffu;
        uint32_t lo = REG_READ(UART_LOWPULSE_REG(DR_UART0_BASE)) & 0xfffu;
        uint32_t minp = (hi && lo) ? MIN(hi, lo) : (hi ? hi : lo);
        uint32_t conf = REG_READ(UART_CLK_CONF_REG(DR_UART0_BASE));
        uint32_t sclk_div = ((conf >> UART_SCLK_DIV_SHIFT) & 0xffu) + 1u;
        *(uint32_t *)arg = minp ? (uart0_source_hz(u0_apb_hz, conf) / sclk_div / minp) : 0u;
        REG_CLR_BIT(UART_CONF0_REG(DR_UART0_BASE), UART_AUTOBAUD_EN);
        REG_SET_BIT(UART_ID_REG(DR_UART0_BASE), BIT(31));
        return 0;
    }
    if (cmd == DYAD_UART_SET_PATTERN && arg) {
        const struct dyad_uart_pattern *pt = arg;
        u0_pat_ch = pt->ch;
        uint32_t rx_used = (u0_rx_head - u0_rx_tail) & (U0_RX_RING_SZ - 1u);
        uint32_t tail = u0_rx_tail & (U0_RX_RING_SZ - 1u);
        uint32_t first = U0_RX_RING_SZ - tail;
        if (first > rx_used) first = rx_used;
        uint32_t ppos = 0;
        if (first && uart_pattern_scan(&u0_rx_ring[tail], first, u0_pat_ch, &ppos) > 0) {
            u0_fc_meta.pattern_pos = ppos;
            u0_pat_hits++;
        } else if (rx_used > first && uart_pattern_scan(u0_rx_ring, rx_used - first, u0_pat_ch, &ppos) > 0) {
            u0_fc_meta.pattern_pos = first + ppos;
            u0_pat_hits++;
        }
        REG_WRITE(UART_AT_CMD_CHAR_REG(DR_UART0_BASE), (pt->ch & 0xffu) | ((uint32_t)pt->num << 8));
        REG_WRITE(UART_AT_CMD_PRECNT_REG(DR_UART0_BASE), pt->pre_idle & 0xffffu);
        REG_WRITE(UART_AT_CMD_POSTCNT_REG(DR_UART0_BASE), pt->post_idle & 0xffffu);
        REG_WRITE(UART_AT_CMD_GAPTOUT_REG(DR_UART0_BASE), pt->gap_tout & 0xffffu);
        if (pt->enable) REG_SET_BIT(UART_INT_ENA_REG(DR_UART0_BASE), BIT(18));
        else REG_CLR_BIT(UART_INT_ENA_REG(DR_UART0_BASE), BIT(18));
        return 0;
    }
    if (cmd == DYAD_UART_SET_WAKEUP && arg) {
        uint32_t thresh = *(const uint32_t *)arg;
        REG_WRITE(UART_SLEEP_CONF_REG(DR_UART0_BASE), thresh & 0x3ffu);
        return 0;
    }
    if (cmd == DYAD_UART_USE_DMA && arg) {
        uint32_t en = *(const uint32_t *)arg;
        if (en) {
            int r = uhci0_bind_uart(0);
            if (r < 0) return r;
            u0_use_dma = true;
        } else {
            u0_use_dma = false;
        }
        return 0;
    }
    return -ENOTTY;
}

static const struct dev_ops u0_ops = {
    .open = u0_open, .close = u0_close,
    .read = u0_read, .write = u0_write, .ioctl = u0_ioctl
};

static int uart0_dev_init(void)
{
    if (!u0_irq_ready) {
        (void)irq_attach_ex(0, ETS_UART0_INTR_SOURCE, CPU_INT_PERIPH_LO, "uart0", uart0_isr, NULL, NULL);
        REG_SET_BIT(UART_INT_ENA_REG(DR_UART0_BASE), BIT(0) | BIT(8)); /* RXFIFO_FULL | RXFIFO_TOUT */
        u0_irq_ready = true;
    }
    return dev_register("uart0", &u0_ops, NULL, DEV_F_LOCAL_ONLY);
}
driver_initcall(uart0_dev_init);
