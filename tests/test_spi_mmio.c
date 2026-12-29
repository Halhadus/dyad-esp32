/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <assert.h>
#include <stdio.h>
#include <dyad/kernel.h>
#include <dyad/gdma.h>
#include "../kernel/arch/xtensa/regs.h"

static uint32_t regs[0xec / sizeof(uint32_t)], user[8], misc[8], dlen[8];
static unsigned pm_refs, xfers, writes, reads, pending, dma_stops;
static bool hold_update, hold_usr, dma_start_error, dma_live;
static uint8_t bounce[512];
static uint32_t test_base = DR_SPI2_BASE;

static uint32_t *reg(uint32_t addr)
{
    assert(addr >= test_base && addr - test_base < sizeof(regs) && !(addr & 3));
    return &regs[(addr - test_base) / 4];
}

static uint32_t read_reg(uint32_t addr)
{
    if (addr >= SPI_W0_REG(test_base) && addr < SPI_W0_REG(test_base) + 64u) reads++;
    if (addr == SPI_CMD_REG(test_base) && pending && --pending == 0) {
        if ((*reg(addr) == SPI_UPDATE && !hold_update) || (*reg(addr) == SPI_USR && !hold_usr))
            *reg(addr) = 0;
    }
    return *reg(addr);
}

static void write_reg(uint32_t addr, uint32_t val)
{
    assert(pm_refs == 1);
    if (addr >= SPI_W0_REG(test_base) && addr < SPI_W0_REG(test_base) + 64u) writes++;
    if (addr == SPI_CMD_REG(test_base)) {
        assert(!*reg(addr));
        pending = 3;
        if (val == SPI_USR) {
            assert(xfers < ARRAY_SIZE(user));
            user[xfers] = *reg(SPI_USER_REG(test_base));
            misc[xfers] = *reg(SPI_MISC_REG(test_base));
            dlen[xfers++] = *reg(SPI_MS_DLEN_REG(test_base));
        }
    }
    if (addr == SPI_SLAVE_REG(test_base) && val == SPI_SLAVE_SOFT_RESET)
        *reg(SPI_CMD_REG(test_base)) = 0;
    *reg(addr) = val;
}

#undef REG_READ
#undef REG_WRITE
#define REG_READ(addr) read_reg(addr)
#define REG_WRITE(addr, val) write_reg(addr, val)
#include "../kernel/drivers/spi.c"

uint32_t arch_irq_save(void) { return 0; }
void arch_irq_restore(uint32_t flags) { (void)flags; }
void arch_cpu_relax(void) {}
uint32_t arch_xchg32(volatile uint32_t *p, uint32_t v) { return __sync_lock_test_and_set(p, v); }
ktime_t ktime_get_us(void) { static ktime_t now; return now += 100; }

int pm_runtime_get(unsigned id) { assert(id == DYAD_PM_SPI2 || id == DYAD_PM_SPI3); pm_refs++; return 0; }
void pm_runtime_put(unsigned id) { assert(id == DYAD_PM_SPI2 || id == DYAD_PM_SPI3); assert(pm_refs-- == 1); }
int gpio_check_strap_pins(const uint8_t *pins, size_t count) { (void)pins; (void)count; return 0; }
void gpio_set_dir(int pin, bool output) { (void)pin; (void)output; }
void gpio_set_pull(int pin, bool up, bool down) { (void)pin; (void)up; (void)down; }
void gpio_route_in(int pin, int sig) { (void)pin; (void)sig; }
void gpio_route_out(int pin, int sig) { (void)pin; (void)sig; }
int gdma_alloc_channel(void) { return 0; }
void gdma_free_channel(int ch) { assert(ch == 0 && !dma_live); }
void *gdma_alloc_bounce(size_t len) { assert(len <= sizeof(bounce)); return bounce; }
void gdma_free_bounce(void *ptr) { assert(ptr == bounce && !dma_live); }
int gdma_periph_start(int ch, uint32_t id, void *rx, size_t rn, const void *tx, size_t tn)
{
    assert(ch == 0 && id == GDMA_PERI_SPI2 && tx == bounce);
    assert(rn == ALIGN_UP(tn, 4u) && rx == bounce + rn);
    dma_live = true;
    memcpy(rx, tx, tn);
    return dma_start_error ? -EIO : 0;
}
int gdma_periph_stop(int ch, enum gdma_dir dir)
{
    assert(ch == 0 && (dir == GDMA_DIR_RX || dir == GDMA_DIR_TX));
    dma_stops++;
    dma_live = false;
    return 0;
}
int gdma_periph_wait(int ch, bool rx, bool tx)
{
    assert(ch == 0 && rx && tx && dma_live && *reg(SPI_CMD_REG(test_base)) == SPI_USR);
    dma_live = false;
    return 0;
}

static void test_wide_pio(unsigned bus, uint8_t width, uint16_t len)
{
    struct spi_bus_state *st = &spi_state[bus];
    struct dyad_spi_cfg cfg = { .freq_hz = 3000000, .width = width, .cs_id = 1,
                                .cmd_bits = 8, .addr_bits = 24, .dummy_bits = 6,
                                .sclk_pin = 0xff, .mosi_pin = 0xff, .miso_pin = 0xff,
                                .cs_pin = 10, .wp_pin = 0xff, .hd_pin = 0xff };
    struct dyad_spi_xfer x = { .len = len, .cmd = 0xeb, .addr = 0x123456 };
    for (size_t i = 0; i < len; i++) x.tx[i] = (uint8_t)(i ^ (i >> 5));
    test_base = spi_base(bus);
    memset(regs, 0, sizeof(regs));
    xfers = reads = writes = 0;
    unsigned chunks = (len + 63u) / 64u;
    assert(spi_ioctl(st, NULL, DYAD_SPI_SET_CFG, &cfg) == 0);
    assert(spi_ioctl(st, NULL, DYAD_SPI_XFER, &x) == 0 && !pm_refs);
    assert(xfers == chunks && reads == (len + 3u) / 4u && writes == reads);
    assert(!memcmp(x.tx, x.rx, len));
    for (unsigned i = 0; i < chunks; i++) {
        unsigned chunk = MIN(len - i * 64u, 64u);
        assert((misc[i] & SPI_KEEP_CS) == (i + 1u < chunks ? SPI_KEEP_CS : 0));
        assert(!(misc[i] & BIT(cfg.cs_id)));
        assert((user[i] & SPI_PHASES) == (i == 0 ? SPI_PHASES : 0));
        assert((user[i] & (BIT(12) | BIT(13))) == (width == 2 ? BIT(12) : BIT(13)));
        assert(!(user[i] & SPI_USER_DOUTDIN));
        assert(dlen[i] == chunk * 8u - 1u);
    }
    xfers = 0;
    x.len = 1;
    assert(spi_ioctl(st, NULL, DYAD_SPI_XFER, &x) == 0 && !pm_refs);
    assert(xfers == 1 && (user[0] & SPI_PHASES) == SPI_PHASES && !(misc[0] & SPI_KEEP_CS));
}

int main(void)
{
    struct spi_bus_state *st = &spi_state[0];
    struct dyad_spi_cfg cfg = { .freq_hz = 3000000, .width = 1, .cmd_bits = 12, .addr_bits = 24,
                                .sclk_pin = 0xff, .mosi_pin = 0xff, .miso_pin = 0xff, .cs_pin = 0xff };
    struct dyad_spi_xfer x = { .len = 65, .cmd = 0xabc, .addr = 0x123456 };
    for (unsigned i = 0; i < x.len; i++) x.tx[i] = (uint8_t)i;
    assert(spi_ioctl(st, NULL, DYAD_SPI_XFER, &x) == -ENODEV && !pm_refs);
    for (cfg.mode = 0; cfg.mode < 4; cfg.mode++) {
        assert(spi_ioctl(st, NULL, DYAD_SPI_SET_CFG, &cfg) == 0);
        assert(!!(*reg(SPI_USER_REG(test_base)) & BIT(9)) == (cfg.mode == 1 || cfg.mode == 2));
        assert(!!(*reg(SPI_MISC_REG(test_base)) & BIT(29)) == (cfg.mode >= 2));
        assert((*reg(SPI_MISC_REG(test_base)) & 0x3f) == 0x3f);
    }
    cfg.mode = 0;
    cfg.cs_pin = 10;
    assert(spi_ioctl(st, NULL, DYAD_SPI_SET_CFG, &cfg) == 0);
    assert(spi_ioctl(st, NULL, DYAD_SPI_XFER, &x) == 0 && !pm_refs);
    assert(xfers == 2 && writes == 17 && reads == 17 && !memcmp(x.tx, x.rx, x.len));
    assert((user[0] & SPI_PHASES) && !(user[1] & SPI_PHASES));
    assert((misc[0] & SPI_KEEP_CS) && !(misc[1] & SPI_KEEP_CS) && !(misc[0] & 1u));
    assert(*reg(SPI_USER2_REG(test_base)) == ((11u << 28) | 0xc0abu));
    assert(*reg(SPI_ADDR_REG(test_base)) == 0x12345600u);

    cfg.use_dma = 1;
    assert(spi_ioctl(st, NULL, DYAD_SPI_SET_CFG, &cfg) == 0);
    assert(spi_ioctl(st, NULL, DYAD_SPI_XFER, &x) == 0 && xfers == 3 && !pm_refs);
    dma_start_error = true;
    assert(spi_ioctl(st, NULL, DYAD_SPI_XFER, &x) == -EIO && dma_stops == 2 && xfers == 3 && !pm_refs);
    dma_start_error = false;
    hold_update = true;
    assert(spi_ioctl(st, NULL, DYAD_SPI_XFER, &x) == -ETIMEDOUT && dma_stops == 4 && xfers == 3 && !pm_refs);
    hold_update = false;
    cfg.use_dma = 0;
    assert(spi_ioctl(st, NULL, DYAD_SPI_SET_CFG, &cfg) == 0);
    hold_usr = true;
    assert(spi_ioctl(st, NULL, DYAD_SPI_XFER, &x) == -ETIMEDOUT && xfers == 4 && !pm_refs);
    hold_usr = false;
    assert(spi_ioctl(st, NULL, DYAD_SPI_XFER, &x) == 0 && st->xfers == 3 && !pm_refs);
    for (unsigned bus = 0; bus < ARRAY_SIZE(spi_state); bus++) {
        for (uint8_t width = 2; width <= 4; width *= 2) {
            test_wide_pio(bus, width, 64);
            test_wide_pio(bus, width, 65);
            test_wide_pio(bus, width, 256);
        }
    }
    puts("SPI MMIO tests passed");
    return 0;
}
