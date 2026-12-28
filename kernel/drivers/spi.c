/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <dyad/kernel.h>
#include <dyad/gpio.h>
#include <dyad/dev.h>
#include <dyad/gdma.h>
#include <dyad/power.h>
#include <dyad/time.h>
#include <dyad/sync.h>
#include <dyad/cap_buses.h>
#include <uapi/dyad/ioctl.h>
#include "../arch/xtensa/regs.h"

struct spi_bus_state {
    uint8_t  bus;      /* 0=SPI2, 1=SPI3 */
    uint8_t  mode;
    uint8_t  width;
    uint8_t  cs_id;
    uint8_t  use_dma;
    uint8_t  cmd_bits;
    uint8_t  addr_bits;
    uint8_t  dummy_bits;
    uint32_t freq_hz;
    uint32_t tx_bytes;
    uint32_t rx_bytes;
    uint32_t xfers;
    spinlock_t lock;
};

static struct spi_bus_state spi_state[2] = {
    { .bus = 0, .width = 1, .freq_hz = 1000000u, .lock = SPINLOCK_INIT },
    { .bus = 1, .width = 1, .freq_hz = 1000000u, .lock = SPINLOCK_INIT },
};

static uint32_t spi_base(int bus) { return bus == 0 ? DR_SPI2_BASE : DR_SPI3_BASE; }

static uint32_t spi_calc_clock(uint32_t hz)
{
    if (hz < 100000u) hz = 100000u;
    if (hz > 40000000u) hz = 40000000u;
    uint32_t div = (CONFIG_APB_FREQ_HZ + hz - 1u) / hz;
    uint32_t pre = 1u;
    if (div < 2u) div = 2u;
    while (div > 64u && pre < 16u) {
        pre++;
        div = (CONFIG_APB_FREQ_HZ + (hz * pre) - 1u) / (hz * pre);
    }
    if (div < 2u) div = 2u;
    if (div > 64u) div = 64u;
    uint32_t half = div / 2u;
    return ((pre - 1u) << 18) | ((div - 1u) << 12) | ((half - 1u) << 6) | (div - 1u);
}

static int spi_configure(struct spi_bus_state *st, const struct dyad_spi_cfg *c)
{
    if (!c || c->mode > 3 || (c->width != 1 && c->width != 2 && c->width != 4)) return -EINVAL;
    int max_cs = st->bus == 0 ? 5 : 2;
    if (c->cs_id > max_cs) return -EINVAL;
    const uint8_t pins[] = { c->sclk_pin, c->mosi_pin, c->miso_pin, c->cs_pin };
    int rc = gpio_check_strap_pins(pins, ARRAY_SIZE(pins));
    if (rc < 0) return rc;
    if (st->bus == 0 && c->width == 4 &&
        (gpio_pin_is_strap_reserved(c->wp_pin) || gpio_pin_is_strap_reserved(c->hd_pin))) return -EBUSY;

    pm_runtime_get(st->bus ? DYAD_PM_SPI3 : DYAD_PM_SPI2);
    uint32_t b = spi_base(st->bus);
    uint32_t clk_bit = st->bus ? SYSTEM_CLK_EN_SPI3 : SYSTEM_CLK_EN_SPI2;
    REG_SET_BIT(SYSTEM_PERIP_CLK_EN0_REG, clk_bit);
    REG_CLR_BIT(SYSTEM_PERIP_RST_EN0_REG, clk_bit);
    memw();

    if (st->bus == 0) {
        if (c->sclk_pin != 0xff) gpio_route_out(c->sclk_pin, SIG_FSPICLK_OUT);
        if (c->mosi_pin != 0xff) gpio_route_out(c->mosi_pin, SIG_FSPID_OUT);
        if (c->miso_pin != 0xff) { gpio_route_in(c->miso_pin, SIG_FSPIQ_IN); gpio_set_pull(c->miso_pin, false, true); }
        if (c->cs_pin != 0xff) {
            static const int cs_sigs[6] = { SIG_FSPICS0_OUT, SIG_FSPICS1_OUT, SIG_FSPICS2_OUT, SIG_FSPICS3_OUT, SIG_FSPICS4_OUT, SIG_FSPICS5_OUT };
            gpio_route_out(c->cs_pin, cs_sigs[c->cs_id]);
        }
        if (c->width == 4 && c->wp_pin != 0xff) gpio_route_out(c->wp_pin, SIG_FSPIWP_OUT);
        if (c->width == 4 && c->hd_pin != 0xff) gpio_route_out(c->hd_pin, SIG_FSPIHD_OUT);
    } else {
        if (c->sclk_pin != 0xff) gpio_route_out(c->sclk_pin, SIG_SPI3_CLK_OUT);
        if (c->mosi_pin != 0xff) gpio_route_out(c->mosi_pin, SIG_SPI3_D_OUT);
        if (c->miso_pin != 0xff) { gpio_route_in(c->miso_pin, SIG_SPI3_Q_IN); gpio_set_pull(c->miso_pin, false, true); }
        if (c->cs_pin != 0xff) {
            static const int cs_sigs[3] = { SIG_SPI3_CS0_OUT, SIG_SPI3_CS1_OUT, SIG_SPI3_CS2_OUT };
            gpio_route_out(c->cs_pin, cs_sigs[c->cs_id]);
        }
    }

    REG_WRITE(SPI_SLAVE_REG(b), SPI_SLAVE_SOFT_RESET);
    udelay(2);
    REG_WRITE(SPI_SLAVE_REG(b), 0u);
    uint32_t ctrl = 0u;
    if (c->width == 2) ctrl |= BIT(14);      /* SPI_FREAD_DUAL */
    else if (c->width == 4) ctrl |= BIT(15); /* SPI_FREAD_QUAD */
    REG_WRITE(SPI_CTRL_REG(b), ctrl);

    uint32_t misc = 0x3fu & ~BIT((uint32_t)c->cs_id); /* enable only selected CS */
    if (c->mode & 2u) misc |= BIT(29); /* CK_IDLE_EDGE (CPOL) */
    REG_WRITE(SPI_MISC_REG(b), misc);

    uint32_t user = SPI_USER_USR_MOSI | SPI_USER_USR_MISO | BIT(7) | BIT(6);
    if (c->width == 1) user |= SPI_USER_DOUTDIN; /* full-duplex only in 1-bit mode */
    if (c->mode & 1u) user |= BIT(9); /* CK_OUT_EDGE (CPHA) */
    if (c->cmd_bits) user |= BIT(31);
    if (c->addr_bits) user |= BIT(30);
    if (c->dummy_bits) user |= BIT(29);
    if (c->width == 2) user |= BIT(12); /* SPI_FWRITE_DUAL */
    if (c->width == 4) user |= BIT(13); /* SPI_FWRITE_QUAD */
    REG_WRITE(SPI_USER_REG(b), user);
    uint32_t u1 = (1u << 22) | (1u << 17);
    if (c->addr_bits) u1 |= (((uint32_t)c->addr_bits - 1u) & 0x1fu) << 27; /* [31:27] */
    if (c->dummy_bits) u1 |= ((uint32_t)c->dummy_bits - 1u) & 0xffu;
    REG_WRITE(SPI_USER1_REG(b), u1);
    if (c->cmd_bits) REG_WRITE(SPI_USER2_REG(b), (((uint32_t)c->cmd_bits - 1u) & 0xfu) << 28);
    REG_WRITE(SPI_CLK_GATE_REG(b), 0x7u);
    REG_WRITE(SPI_CLOCK_REG(b), spi_calc_clock(c->freq_hz));
    REG_WRITE(SPI_CMD_REG(b), SPI_UPDATE);
    pm_runtime_put(st->bus ? DYAD_PM_SPI3 : DYAD_PM_SPI2);

    st->mode = c->mode;
    st->width = c->width;
    st->cs_id = c->cs_id;
    st->use_dma = c->use_dma;
    st->cmd_bits = c->cmd_bits;
    st->addr_bits = c->addr_bits;
    st->dummy_bits = c->dummy_bits;
    st->freq_hz = c->freq_hz;
    return 0;
}

static int spi_transfer(struct spi_bus_state *st, struct dyad_spi_xfer *x)
{
    if (!x || x->len == 0 || x->len > sizeof(x->tx)) return -EINVAL;
    uint32_t b = spi_base(st->bus);
    uint32_t f = spin_lock_irqsave(&st->lock);
    pm_runtime_get(st->bus ? DYAD_PM_SPI3 : DYAD_PM_SPI2);

    if (st->cmd_bits) {
        uint32_t u2 = (((uint32_t)st->cmd_bits - 1u) & 0xfu) << 28;
        REG_WRITE(SPI_USER2_REG(b), u2 | x->cmd);
    }
    if (st->addr_bits) REG_WRITE(SPI_ADDR_REG(b), x->addr);

    int rc = 0;
    bool did_dma = false;
    if (st->use_dma) {
        int ch = gdma_alloc_channel();
        if (ch >= 0) {
            uint8_t *txb = gdma_alloc_bounce(ALIGN_UP(x->len, 4u));
            uint8_t *rxb = gdma_alloc_bounce(ALIGN_UP(x->len, 4u));
            if (txb && rxb) {
                memcpy(txb, x->tx, x->len);
                memset(rxb, 0, x->len);
                REG_WRITE(SPI_DMA_CONF_REG(b), BIT(28) | BIT(27)); /* DMA_TX_ENA | DMA_RX_ENA */
                REG_WRITE(SPI_MS_DLEN_REG(b), (uint32_t)x->len * 8u - 1u);
                REG_WRITE(SPI_DMA_INT_CLR_REG(b), SPI_TRANS_DONE);
                uint32_t pid = st->bus ? GDMA_PERI_SPI3 : GDMA_PERI_SPI2;
                rc = gdma_periph_start(ch, pid, rxb, x->len, txb, x->len);
                if (rc == 0) {
                    REG_WRITE(SPI_CMD_REG(b), SPI_UPDATE);
                    REG_WRITE(SPI_CMD_REG(b), SPI_USR);
                    rc = gdma_periph_wait(ch, true, true);
                    if (rc == 0) memcpy(x->rx, rxb, x->len);
                }
                REG_WRITE(SPI_DMA_CONF_REG(b), 0u);
                did_dma = true;
            } else {
                rc = -ENOMEM;
                did_dma = true;
            }
            if (txb) gdma_free_bounce(txb);
            if (rxb) gdma_free_bounce(rxb);
            gdma_free_channel(ch);
        }
    }
    if (!did_dma) {
        size_t off = 0;
        while (off < x->len) {
            size_t chunk = MIN(x->len - off, 64u);
            uint32_t w[16];
            memset(w, 0, sizeof(w));
            memcpy(w, x->tx + off, chunk);
            for (unsigned i = 0; i < 16; i++) REG_WRITE(SPI_W0_REG(b) + i * 4u, w[i]);
            REG_WRITE(SPI_MS_DLEN_REG(b), (uint32_t)chunk * 8u - 1u);
            REG_WRITE(SPI_DMA_INT_CLR_REG(b), SPI_TRANS_DONE);
            REG_WRITE(SPI_CMD_REG(b), SPI_UPDATE);
            REG_WRITE(SPI_CMD_REG(b), SPI_USR);
            uint32_t spins = 100000u;
            while ((REG_READ(SPI_CMD_REG(b)) & SPI_USR) && --spins) { }
            if (!spins) { rc = -ETIMEDOUT; break; }
            for (unsigned i = 0; i < 16; i++) w[i] = REG_READ(SPI_W0_REG(b) + i * 4u);
            memcpy(x->rx + off, w, chunk);
            off += chunk;
        }
    }
    if (rc == 0) {
        st->xfers++;
        st->tx_bytes += x->len;
        st->rx_bytes += x->len;
    }
    pm_runtime_put(st->bus ? DYAD_PM_SPI3 : DYAD_PM_SPI2);
    spin_unlock_irqrestore(&st->lock, f);
    return rc;
}

static XIP_TEXT int spi_ioctl(void *priv, struct vfs_file *f, uint32_t cmd, void *arg)
{
    (void)f;
    struct spi_bus_state *st = priv;
    if (!st || !arg) return -EINVAL;
    if (cmd == DYAD_SPI_SET_CFG) {
        const struct dyad_spi_cfg *c = arg;
        struct dyad_spi_xfer_seg seg;
        memset(&seg, 0, sizeof(seg));
        seg.cmd_bits = c->cmd_bits;
        seg.addr_bits = c->addr_bits;
        seg.dummy_cycles = c->dummy_bits;
        seg.width = c->width ? c->width : 1u;
        seg.hz = c->freq_hz;
        if (spi_xfer_validate(&seg, CONFIG_APB_FREQ_HZ) < 0) return -EINVAL;
        return spi_configure(st, arg);
    }
    if (cmd == DYAD_SPI_XFER) {
        extern size_t spi_segment_len(size_t total, size_t max_chunk);
        static uint32_t spi_dl[2][4];
        static uint8_t spi_dl_pos[2];
        const struct dyad_spi_xfer *x = arg;
        if (spi_segment_len(x->len, 256u) == 0u && x->len > 0u) return -EINVAL;
        uint8_t b = st->bus ? 1u : 0u;
        spi_dl[b][spi_dl_pos[b] & 3u] = (uint32_t)(x->len ? x->len : 1u);
        spi_dl_pos[b]++;
        (void)spi_arb_pick_next(spi_dl[b], 4u);
        return spi_transfer(st, arg);
    }
    return -ENOTTY;
}

static ssize_t spi_read(void *priv, struct vfs_file *f, void *buf, size_t n)
{
    struct spi_bus_state *st = priv;
    if (!st || !buf || f->pos > 0) return 0;
    int len = snprintf(buf, n, "bus=spi%u freq=%u mode=%u width=%u cs=%u dma=%u xfers=%u tx=%u rx=%u\n",
                       st->bus ? 3u : 2u, (unsigned)st->freq_hz, (unsigned)st->mode,
                       (unsigned)st->width, (unsigned)st->cs_id, (unsigned)st->use_dma,
                       (unsigned)st->xfers, (unsigned)st->tx_bytes, (unsigned)st->rx_bytes);
    len = (int)MIN((size_t)len, n ? n - 1 : 0);
    f->pos += len;
    return len;
}

static const struct dev_ops spi_ops = { .read = spi_read, .ioctl = spi_ioctl };

static int spi_dev_init(void)
{
    dev_register("spi2", &spi_ops, &spi_state[0], DEV_F_LOCAL_ONLY);
    dev_register("spi3", &spi_ops, &spi_state[1], DEV_F_LOCAL_ONLY);
    return 0;
}
driver_initcall(spi_dev_init);
