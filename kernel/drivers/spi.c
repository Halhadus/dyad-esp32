/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <dyad/kernel.h>
#include <dyad/gpio.h>
#include <dyad/dev.h>
#include <dyad/gdma.h>
#include <dyad/power.h>
#include <dyad/time.h>
#include <dyad/sync.h>
#include <uapi/dyad/ioctl.h>
#include "../arch/xtensa/regs.h"

#define SPI_PHASES (BIT(31) | BIT(30) | BIT(29))
#define SPI_KEEP_CS BIT(30)
#define SPI_DMA_ENABLE (BIT(28) | BIT(27))
#define SPI_DMA_RESET (BIT(31) | BIT(29))
#define SPI_PIO_RESET (BIT(30) | BIT(29))
#define SPI_UPDATE_TIMEOUT_US 1000
#define SPI_TRANSFER_TIMEOUT_US 50000

struct spi_bus_state {
    uint8_t  bus;      /* 0=SPI2, 1=SPI3 */
    uint8_t  mode;
    uint8_t  width;
    uint8_t  cs_id;
    uint8_t  use_dma;
    uint8_t  cmd_bits;
    uint8_t  addr_bits;
    bool     ready;
    bool     busy;
    uint32_t misc;
    uint32_t user;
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

static int spi_wait_cmd(uint32_t b, uint32_t mask, ktime_t timeout_us)
{
    if (!(REG_READ(SPI_CMD_REG(b)) & mask)) return 0;
    ktime_t deadline = ktime_get_us() + timeout_us;
    do {
        for (unsigned i = 0; i < 32; i++)
            if (!(REG_READ(SPI_CMD_REG(b)) & mask)) return 0;
    } while (ktime_get_us() < deadline);
    return -ETIMEDOUT;
}

static int spi_apply(uint32_t b)
{
    REG_WRITE(SPI_CMD_REG(b), SPI_UPDATE);
    return spi_wait_cmd(b, SPI_UPDATE, SPI_UPDATE_TIMEOUT_US);
}

static void spi_route_data(uint8_t pin, int in_sig, int out_sig)
{
    if (pin == 0xff) return;
    if (in_sig >= 0) gpio_route_in(pin, in_sig);
    if (out_sig >= 0) gpio_route_out(pin, out_sig);
}

static int spi_configure(struct spi_bus_state *st, const struct dyad_spi_cfg *c)
{
    bool wide = c->width != 1;
    if (c->mode > 3 || (wide && c->width != 2 && c->width != 4) ||
        c->cmd_bits > 16 || c->addr_bits > 32 || !c->freq_hz || c->freq_hz > CONFIG_APB_FREQ_HZ)
        return -EINVAL;
    if (c->cs_id > (st->bus ? 2u : 5u)) return -EINVAL;
    const uint8_t pins[] = { c->sclk_pin, c->mosi_pin, c->miso_pin, c->cs_pin, c->wp_pin, c->hd_pin };
    size_t npins = c->width == 4 ? ARRAY_SIZE(pins) : ARRAY_SIZE(pins) - 2;
    for (size_t i = 0; i < npins; i++)
        if (pins[i] != 0xff && (pins[i] > 48 || (pins[i] >= 22 && pins[i] <= 25))) return -EINVAL;
    int rc = gpio_check_strap_pins(pins, npins);
    if (rc < 0) return rc;

    uint32_t b = spi_base(st->bus);
    st->ready = false;
    REG_WRITE(SPI_CLK_GATE_REG(b), 0x7u);
    static const int spi2_cs[] = { SIG_FSPICS0_OUT, SIG_FSPICS1_OUT, SIG_FSPICS2_OUT, SIG_FSPICS3_OUT, SIG_FSPICS4_OUT, SIG_FSPICS5_OUT };
    static const int spi3_cs[] = { SIG_SPI3_CS0_OUT, SIG_SPI3_CS1_OUT, SIG_SPI3_CS2_OUT };
    const int *cs = st->bus ? spi3_cs : spi2_cs;
    int d = st->bus ? SIG_SPI3_D_OUT : SIG_FSPID_OUT;
    int q = st->bus ? SIG_SPI3_Q_IN : SIG_FSPIQ_IN;
    spi_route_data(c->sclk_pin, -1, st->bus ? SIG_SPI3_CLK_OUT : SIG_FSPICLK_OUT);
    spi_route_data(c->mosi_pin, wide ? d : -1, d);
    spi_route_data(c->miso_pin, q, wide ? q : -1);
    if (!wide && c->miso_pin != 0xff) {
        gpio_set_dir(c->miso_pin, false);
        gpio_set_pull(c->miso_pin, false, true);
    }
    if (c->width == 4) {
        int wp = st->bus ? SIG_SPI3_WP : SIG_FSPIWP_OUT;
        int hd = st->bus ? SIG_SPI3_HD : SIG_FSPIHD_OUT;
        spi_route_data(c->wp_pin, wp, wp);
        spi_route_data(c->hd_pin, hd, hd);
    }

    REG_WRITE(SPI_SLAVE_REG(b), SPI_SLAVE_SOFT_RESET);
    REG_WRITE(SPI_SLAVE_REG(b), 0u);
    uint32_t ctrl = 0u;
    if (c->width == 2) ctrl |= BIT(14);      /* SPI_FREAD_DUAL */
    else if (c->width == 4) ctrl |= BIT(15); /* SPI_FREAD_QUAD */
    REG_WRITE(SPI_CTRL_REG(b), ctrl);

    uint32_t misc = st->bus ? 0x7u : 0x3fu;
    if (c->cs_pin != 0xff) misc &= ~BIT(c->cs_id);
    if (c->mode & 2u) misc |= BIT(29); /* CK_IDLE_EDGE (CPOL) */
    REG_WRITE(SPI_MISC_REG(b), misc);

    uint32_t user = SPI_USER_USR_MOSI | SPI_USER_USR_MISO | BIT(7) | BIT(6);
    if (c->width == 1) user |= SPI_USER_DOUTDIN; /* full-duplex only in 1-bit mode */
    if (c->mode == 1u || c->mode == 2u) user |= BIT(9); /* CK_OUT_EDGE */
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
    uint32_t clock = spi_calc_clock(c->freq_hz);
    REG_WRITE(SPI_CLOCK_REG(b), clock);
    rc = spi_apply(b);
    if (rc < 0) return rc;
    spi_route_data(c->cs_pin, -1, cs[c->cs_id]);

    st->mode = c->mode;
    st->width = c->width;
    st->cs_id = c->cs_id;
    st->use_dma = c->use_dma;
    st->cmd_bits = c->cmd_bits;
    st->addr_bits = c->addr_bits;
    st->misc = misc;
    st->user = user;
    st->freq_hz = CONFIG_APB_FREQ_HZ / (((clock >> 18) + 1u) * ((clock & 63u) + 1u));
    st->ready = true;
    return 0;
}

/* A single SPI transfer can use one bounce allocation for both directions. */
static int spi_transfer_dma(struct spi_bus_state *st, struct dyad_spi_xfer *x, bool *started)
{
    uint32_t b = spi_base(st->bus);
    int ch = gdma_alloc_channel();
    if (ch < 0) return ch;
    size_t aligned = ALIGN_UP(x->len, 4u);
    uint8_t *tx = gdma_alloc_bounce(2u * aligned);
    int rc = -ENOMEM;
    if (tx) {
        uint8_t *rx = tx + aligned;
        memcpy(tx, x->tx, x->len);
        REG_WRITE(SPI_DMA_CONF_REG(b), SPI_DMA_RESET);
        REG_WRITE(SPI_DMA_CONF_REG(b), SPI_DMA_ENABLE);
        REG_WRITE(SPI_MS_DLEN_REG(b), (uint32_t)x->len * 8u - 1u);
        REG_WRITE(SPI_DMA_INT_CLR_REG(b), SPI_TRANS_DONE | BIT(18) | BIT(17) | BIT(1) | BIT(0));
        uint32_t pid = st->bus ? GDMA_PERI_SPI3 : GDMA_PERI_SPI2;
        rc = gdma_periph_start(ch, pid, rx, aligned, tx, x->len);
        if (rc == 0) rc = spi_apply(b);
        if (rc == 0) {
            *started = true;
            REG_WRITE(SPI_CMD_REG(b), SPI_USR);
            rc = gdma_periph_wait(ch, true, true);
            if (rc == 0) rc = spi_wait_cmd(b, SPI_USR, SPI_TRANSFER_TIMEOUT_US);
            if (rc == 0 && (REG_READ(SPI_DMA_INT_RAW_REG(b)) & (BIT(18) | BIT(17) | BIT(1) | BIT(0)))) rc = -EIO;
        }
        if (rc < 0) {
            gdma_periph_stop(ch, GDMA_DIR_RX);
            gdma_periph_stop(ch, GDMA_DIR_TX);
        } else {
            memcpy(x->rx, rx, x->len);
        }
        REG_WRITE(SPI_DMA_CONF_REG(b), 0);
        gdma_free_bounce(tx);
    }
    gdma_free_channel(ch);
    return rc;
}

static int spi_transfer_pio(struct spi_bus_state *st, struct dyad_spi_xfer *x)
{
    uint32_t b = spi_base(st->bus);
    REG_WRITE(SPI_DMA_CONF_REG(b), SPI_PIO_RESET);
    REG_WRITE(SPI_DMA_CONF_REG(b), 0);
    for (size_t off = 0; off < x->len;) {
        uint32_t w[16];
        size_t chunk = MIN(x->len - off, sizeof(w));
        size_t words = ALIGN_UP(chunk, sizeof(w[0])) / sizeof(w[0]);
        w[words - 1] = 0;
        memcpy(w, x->tx + off, chunk);
        for (size_t i = 0; i < words; i++) REG_WRITE(SPI_W0_REG(b) + i * 4u, w[i]);
        if (x->len > sizeof(w)) {
            REG_WRITE(SPI_MISC_REG(b), st->misc | (off + chunk < x->len ? SPI_KEEP_CS : 0));
            if (off) REG_WRITE(SPI_USER_REG(b), st->user & ~SPI_PHASES);
        }
        REG_WRITE(SPI_MS_DLEN_REG(b), (uint32_t)chunk * 8u - 1u);
        REG_WRITE(SPI_DMA_INT_CLR_REG(b), SPI_TRANS_DONE);
        int rc = spi_apply(b);
        if (rc < 0) return rc;
        REG_WRITE(SPI_CMD_REG(b), SPI_USR);
        rc = spi_wait_cmd(b, SPI_USR, SPI_TRANSFER_TIMEOUT_US);
        if (rc < 0) return rc;
        for (size_t i = 0; i < words; i++) w[i] = REG_READ(SPI_W0_REG(b) + i * 4u);
        memcpy(x->rx + off, w, chunk);
        off += chunk;
    }
    return 0;
}

static int spi_transfer(struct spi_bus_state *st, struct dyad_spi_xfer *x)
{
    if (x->len == 0 || x->len > sizeof(x->tx)) return -EINVAL;
    if (!st->ready) return -ENODEV;
    uint32_t b = spi_base(st->bus);
    REG_WRITE(SPI_MISC_REG(b), st->misc);
    REG_WRITE(SPI_USER_REG(b), st->user);
    if (st->cmd_bits) {
        uint32_t u2 = ((uint32_t)st->cmd_bits - 1u) << 28;
        uint16_t value = (uint16_t)__builtin_bswap32((uint32_t)x->cmd << (32u - st->cmd_bits));
        REG_WRITE(SPI_USER2_REG(b), u2 | value);
    }
    if (st->addr_bits) REG_WRITE(SPI_ADDR_REG(b), x->addr << (32u - st->addr_bits));

    bool started = false;
    int rc = st->use_dma ? spi_transfer_dma(st, x, &started) : -EAGAIN;
    if (!started && (rc == -EAGAIN || rc == -EBUSY || rc == -ENOMEM || rc == -ENOSPC))
        rc = spi_transfer_pio(st, x);
    if (rc < 0) {
        REG_WRITE(SPI_SLAVE_REG(b), SPI_SLAVE_SOFT_RESET);
        REG_WRITE(SPI_SLAVE_REG(b), 0);
        REG_WRITE(SPI_MISC_REG(b), st->misc);
        st->ready = spi_apply(b) == 0;
    }
    return rc;
}

static int spi_ioctl(void *priv, struct vfs_file *f, uint32_t cmd, void *arg)
{
    (void)f;
    struct spi_bus_state *st = priv;
    if (!st || !arg) return -EINVAL;
    if (cmd != DYAD_SPI_SET_CFG && cmd != DYAD_SPI_XFER) return -ENOTTY;
    uint32_t flags = spin_lock_irqsave(&st->lock);
    if (st->busy) { spin_unlock_irqrestore(&st->lock, flags); return -EBUSY; }
    st->busy = true;
    spin_unlock_irqrestore(&st->lock, flags);

    unsigned pm = st->bus ? DYAD_PM_SPI3 : DYAD_PM_SPI2;
    int rc = pm_runtime_get(pm);
    if (rc == 0) {
        rc = cmd == DYAD_SPI_SET_CFG ? spi_configure(st, arg) : spi_transfer(st, arg);
        pm_runtime_put(pm);
    }

    flags = spin_lock_irqsave(&st->lock);
    if (rc == 0 && cmd == DYAD_SPI_XFER) {
        const struct dyad_spi_xfer *x = arg;
        st->xfers++;
        st->tx_bytes += x->len;
        st->rx_bytes += x->len;
    }
    st->busy = false;
    spin_unlock_irqrestore(&st->lock, flags);
    return rc;
}

static ssize_t spi_read(void *priv, struct vfs_file *f, void *buf, size_t n)
{
    struct spi_bus_state *st = priv;
    if (!st || !buf || f->pos > 0) return 0;
    uint32_t flags = spin_lock_irqsave(&st->lock);
    if (st->busy) { spin_unlock_irqrestore(&st->lock, flags); return -EBUSY; }
    int len = snprintf(buf, n, "bus=spi%u freq=%u mode=%u width=%u cs=%u dma=%u xfers=%u tx=%u rx=%u\n",
                       st->bus ? 3u : 2u, (unsigned)st->freq_hz, (unsigned)st->mode,
                       (unsigned)st->width, (unsigned)st->cs_id, (unsigned)st->use_dma,
                       (unsigned)st->xfers, (unsigned)st->tx_bytes, (unsigned)st->rx_bytes);
    spin_unlock_irqrestore(&st->lock, flags);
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
