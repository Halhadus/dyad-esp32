/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <dyad/kernel.h>
#include <dyad/mm.h>
#include <dyad/sync.h>
#include <dyad/time.h>
#include "../arch/xtensa/regs.h"

#define PSRAM_VADDR      0x3c080000u
#define PSRAM_MAP_TYPE   BIT(15)
#define MSPI0            0x60003000u
#define MSPI1            0x60002000u
#define DR_MMU_DBUS      0x600c5000u
#define PSRAM_CS1_GPIO   26u
#define PSRAM_WP_GPIO    28u
#define SIG_SPICS1_OUT   6u

struct rom_spi_command {
    uint16_t command, command_bits;
    uint32_t *address, address_bits, *tx, tx_bits, *rx, rx_bits, dummy_bits;
};

extern void esp_rom_spi_set_op_mode(int spi, int mode);
extern void esp_rom_spi_cmd_config(int spi, const struct rom_spi_command *cmd);
extern void esp_rom_spi_cmd_start(int spi, void *rx, uint16_t size, uint8_t cs, bool write);
extern uint32_t ets_efuse_get_spiconfig(void);
extern uint8_t ets_efuse_get_wp_pad(void);
extern void esp_rom_spiflash_select_qio_pins(uint8_t wp_gpio_num, uint32_t spiconfig);
extern void esp_rom_gpio_connect_out_signal(uint32_t gpio_num, uint32_t signal_idx, bool out_inv, bool oen_inv);
extern int Cache_Dbus_MMU_Set(uint32_t type, uint32_t virt, uint32_t phys,
                             uint32_t page_kib, uint32_t pages, uint32_t fixed);
extern uint32_t Cache_Disable_ICache(void);
extern void Cache_Enable_ICache(uint32_t autoload);
extern void Cache_Invalidate_ICache_All(void);
extern uint32_t Cache_Disable_DCache(void);
extern void Cache_Enable_DCache(uint32_t autoload);
extern void Cache_Invalidate_DCache_All(void);
extern void Cache_WriteBack_All(void);
extern int  Cache_Clean_Addr(uint32_t addr, uint32_t size);
extern int  rom_Cache_WriteBack_Addr(uint32_t addr, uint32_t size);
extern int  Cache_Invalidate_Addr(uint32_t addr, uint32_t size);
extern unsigned smp_online_count(void);

static size_t mapped_size;

static IRAM_ATTR void mspi_wait_idle(uint32_t base)
{
    for (unsigned i = 0; i < 100000u; i++) {
        if ((REG_READ(base + 0x54u) & 0x7u) == 0u) return;
    }
}

static IRAM_ATTR void psram_gpio_config(void)
{
    /* Route SPICS1 onto GPIO26 and enable QIO WP/HD pins (stage0 boots flash in DIO). */
    uint32_t mux = REG_READ(IO_MUX_GPIO_REG(PSRAM_CS1_GPIO)) & ~IO_MUX_MCU_SEL_MASK;
    REG_WRITE(IO_MUX_GPIO_REG(PSRAM_CS1_GPIO), mux); /* FUNC_SPICS1_SPICS1 = 0 */
    uint32_t spiconfig = ets_efuse_get_spiconfig();
    uint8_t wp_io = (spiconfig == 0u) ? (uint8_t)PSRAM_WP_GPIO : ets_efuse_get_wp_pad();
    if (wp_io > 48u) wp_io = (uint8_t)PSRAM_WP_GPIO;
    esp_rom_spiflash_select_qio_pins(wp_io, spiconfig);
    memw();
}

static IRAM_ATTR void psram_set_cs_timing(void)
{
    /* MSPI0 SPI_MEM_SPI_SMEM_AC_REG (0xdc): CS_HOLD | CS_SETUP, hold=1, setup=1. */
    uint32_t ac = REG_READ(MSPI0 + 0xdcu);
    ac &= ~((0x1fu << 2) | (0x1fu << 7));
    ac |= BIT(0) | BIT(1) | (1u << 2) | (1u << 7);
    REG_WRITE(MSPI0 + 0xdcu, ac);
    memw();
}

static IRAM_ATTR void psram_set_spi1_probe_mode(bool a1c)
{
    uint32_t ctrl1 = REG_READ(MSPI1 + 0x10u);
    ctrl1 = (ctrl1 & ~3u) | (a1c ? 1u : 0u);
    REG_WRITE(MSPI1 + 0x10u, ctrl1);
    uint32_t ctrl2 = REG_READ(MSPI1 + 0x0cu);
    ctrl2 &= ~((0x1fu << 0) | (0x1fu << 5));
    if (a1c) ctrl2 |= (1u << 5); /* CS_HOLD_TIME = 1 */
    REG_WRITE(MSPI1 + 0x0cu, ctrl2);
    REG_SET_BIT(MSPI1 + 0x18u, BIT(6) | BIT(7)); /* CS_SETUP | CS_HOLD */
    memw();
}

static IRAM_ATTR void psram_command(uint8_t command, bool quad, uint32_t *id)
{
    const unsigned offsets[] = {0x04, 0x08, 0x0c, 0x10, 0x14, 0x18, 0x1c, 0x20, 0x24, 0x28, 0x34, 0x3c};
    uint32_t saved[ARRAY_SIZE(offsets)], zero = 0;
    uint32_t irq = arch_irq_save();
    mspi_wait_idle(MSPI1);
    for (size_t i = 0; i < ARRAY_SIZE(offsets); i++) saved[i] = REG_READ(MSPI1 + offsets[i]);
    esp_rom_spi_set_op_mode(1, quad ? 0 : 5);
    if (quad) REG_SET_BIT(MSPI1 + 8, BIT(8));
    struct rom_spi_command cmd = {command, 8, &zero, id ? 24u : 0, NULL, 0, id, id ? 24u : 0, 0};
    esp_rom_spi_cmd_config(1, &cmd);
    esp_rom_spi_cmd_start(1, id, id ? 3 : 0, BIT(1), false);
    mspi_wait_idle(MSPI1);
    for (size_t i = 0; i < ARRAY_SIZE(offsets); i++) REG_WRITE(MSPI1 + offsets[i], saved[i]);
    memw();
    arch_irq_restore(irq);
}

#ifndef CONFIG_OCTAL_PSRAM
#define CONFIG_OCTAL_PSRAM 0
#endif
#ifndef CONFIG_QEMU_PSRAM
#define CONFIG_QEMU_PSRAM 0
#endif

static IRAM_ATTR int psram_init_hw(uint32_t *id_out, size_t *size_out)
{
    psram_gpio_config();
    psram_set_cs_timing();

    uint32_t irq = arch_irq_save();
    uint32_t ctrl1_saved = REG_READ(MSPI1 + 0x10u);
    uint32_t ctrl2_saved = REG_READ(MSPI1 + 0x0cu);
    uint32_t user_saved = REG_READ(MSPI1 + 0x18u);
    psram_set_spi1_probe_mode(true);
    arch_irq_restore(irq);

    uint32_t id = 0;
    psram_command(0xf5, true, NULL);
    psram_command(0x9f, false, &id);
    if (((id >> 8) & 0xffu) != 0x5du) {
        psram_set_spi1_probe_mode(false);
        psram_command(0x9f, false, &id);
    }
    *id_out = id;
    uint8_t mfid = (uint8_t)(id & 0xffu);
    uint8_t kgd = (uint8_t)((id >> 8) & 0xffu);
    bool mfid_ok = (mfid == 0x0du || mfid == 0x9du) || (CONFIG_QEMU_PSRAM && mfid == 0xffu);
    if (kgd != 0x5du || !mfid_ok) {
        irq = arch_irq_save();
        REG_WRITE(MSPI1 + 0x10u, ctrl1_saved);
        REG_WRITE(MSPI1 + 0x0cu, ctrl2_saved);
        REG_WRITE(MSPI1 + 0x18u, user_saved);
        memw();
        arch_irq_restore(irq);
        return -ENODEV;
    }
    unsigned density = (id >> 21) & 7u;
    if (density > 2u) {
        irq = arch_irq_save();
        REG_WRITE(MSPI1 + 0x10u, ctrl1_saved);
        REG_WRITE(MSPI1 + 0x0cu, ctrl2_saved);
        REG_WRITE(MSPI1 + 0x18u, user_saved);
        memw();
        arch_irq_restore(irq);
        return -EOPNOTSUPP;
    }
    size_t size = (2u << density) * 1024u * 1024u;
    if (size > 0x3cb00000u - PSRAM_VADDR) {
        irq = arch_irq_save();
        REG_WRITE(MSPI1 + 0x10u, ctrl1_saved);
        REG_WRITE(MSPI1 + 0x0cu, ctrl2_saved);
        REG_WRITE(MSPI1 + 0x18u, user_saved);
        memw();
        arch_irq_restore(irq);
        return -EOPNOTSUPP;
    }
    psram_set_spi1_probe_mode(false);
    psram_command(0x66, false, NULL);
    psram_command(0x99, false, NULL);
    udelay(250);
    psram_command(0x35, false, NULL);

    irq = arch_irq_save();
    REG_WRITE(MSPI1 + 0x10u, ctrl1_saved);
    REG_WRITE(MSPI1 + 0x0cu, ctrl2_saved);
    REG_WRITE(MSPI1 + 0x18u, user_saved);
    mspi_wait_idle(MSPI0);
    uint32_t ic_auto = Cache_Disable_ICache();
    uint32_t dc_auto = Cache_Disable_DCache();
    uint32_t prev_mspi34 = REG_READ(MSPI0 + 0x34u);
    uint32_t prev_mspi40 = REG_READ(MSPI0 + 0x40u);
    uint32_t prev_mspi44 = REG_READ(MSPI0 + 0x44u);
    uint32_t prev_mspi48 = REG_READ(MSPI0 + 0x48u);
    uint32_t prev_mspi4c = REG_READ(MSPI0 + 0x4cu);
    uint32_t prev_mspi50 = REG_READ(MSPI0 + 0x50u);
    uint32_t prev_extmem4 = REG_READ(EXTMEM_DCACHE_CTRL1_REG);
    /* QPI 4-4-4 mode: WCMD(20), ADDR_BITLEN=23(14), RDUMMY=5(6), RCMD(5), RD_DUMMY(4). */
    REG_WRITE(MSPI0 + 0x40u, BIT(20) | (23u << 14) | (5u << 6) | BIT(5) | BIT(4));
    /* SRAM_CMD_REG: SCMD_QUAD(17) | SADDR_QUAD(16) | SDOUT_QUAD(15) | SDIN_QUAD(14). */
    REG_WRITE(MSPI0 + 0x44u, BIT(17) | BIT(16) | BIT(15) | BIT(14));
    REG_WRITE(MSPI0 + 0x48u, (7u << 28) | 0xebu);
    REG_WRITE(MSPI0 + 0x4cu, (7u << 28) | 0x38u);
    REG_WRITE(MSPI0 + 0x50u, (3u << 16) | (1u << 8) | 3u); /* 20 MHz conservative initial clock */
    REG_CLR_BIT(MSPI0 + 0x34u, BIT(1));
    uint32_t pages = (uint32_t)(size / 65536u);
    int r = Cache_Dbus_MMU_Set(PSRAM_MAP_TYPE, PSRAM_VADDR, 0, 64, pages, 0);
    if (r != 0) {
        REG_WRITE(MSPI0 + 0x40u, prev_mspi40);
        REG_WRITE(MSPI0 + 0x44u, prev_mspi44);
        REG_WRITE(MSPI0 + 0x48u, prev_mspi48);
        REG_WRITE(MSPI0 + 0x4cu, prev_mspi4c);
        REG_WRITE(MSPI0 + 0x50u, prev_mspi50);
        REG_WRITE(MSPI0 + 0x34u, prev_mspi34);
    } else {
        REG_CLR_BIT(EXTMEM_DCACHE_CTRL1_REG, 3u);
    }
    Cache_Invalidate_ICache_All();
    Cache_Invalidate_DCache_All();
    Cache_Enable_ICache(ic_auto);
    Cache_Enable_DCache(dc_auto);
    memw();
    __asm__ volatile("isync" ::: "memory");
    arch_irq_restore(irq);
    if (r != 0) {
        klog_warn("mm", "PSRAM MMU map failed (r=%d id=0x%06x pages=%u)", r, (unsigned)(id & 0xffffffu), (unsigned)pages);
        return -EIO;
    }

    /* Multi-offset write-all-then-verify catches address-line aliasing. */
    const size_t offsets[] = { 0u, 65536u, 1048576u, size - 4u };
    const uint32_t patterns[] = { 0x5aa5c33cu, 0xa55a3cc3u, 0x3c5aa5c3u, 0xc3a55a3cu };
    uint32_t saved_words[ARRAY_SIZE(offsets)];
    bool ok = true;
    size_t fail_off = 0;
    uint32_t fail_got = 0, fail_exp = 0;
    for (size_t i = 0; i < ARRAY_SIZE(offsets); i++) {
        if (offsets[i] + 4u > size) continue;
        volatile uint32_t *slot = (volatile uint32_t *)(PSRAM_VADDR + offsets[i]);
        saved_words[i] = *slot;
        *slot = patterns[i];
    }
    memw();
    for (size_t i = 0; i < ARRAY_SIZE(offsets); i++) {
        if (offsets[i] + 4u > size) continue;
        uint32_t addr = ALIGN_DOWN((uint32_t)(PSRAM_VADDR + offsets[i]), 32u);
        rom_Cache_WriteBack_Addr(addr, 32u);
        Cache_Invalidate_Addr(addr, 32u);
    }
    memw();
    for (size_t i = 0; i < ARRAY_SIZE(offsets); i++) {
        if (offsets[i] + 4u > size) continue;
        volatile uint32_t *slot = (volatile uint32_t *)(PSRAM_VADDR + offsets[i]);
        uint32_t got = *slot;
        if (got != patterns[i] && ok) {
            ok = false;
            fail_off = offsets[i];
            fail_got = got;
            fail_exp = patterns[i];
        }
    }
    for (size_t i = 0; i < ARRAY_SIZE(offsets); i++) {
        if (offsets[i] + 4u > size) continue;
        volatile uint32_t *slot = (volatile uint32_t *)(PSRAM_VADDR + offsets[i]);
        *slot = saved_words[i];
        uint32_t addr = ALIGN_DOWN((uint32_t)(PSRAM_VADDR + offsets[i]), 32u);
        rom_Cache_WriteBack_Addr(addr, 32u);
    }
    if (!ok) {
        irq = arch_irq_save();
        Cache_WriteBack_All();
        ic_auto = Cache_Disable_ICache();
        dc_auto = Cache_Disable_DCache();
        uint32_t start = (PSRAM_VADDR - 0x3c000000u) / 65536u;
        for (uint32_t i = 0; i < pages; i++)
            *(volatile uint32_t *)(uintptr_t)(DR_MMU_DBUS + (start + i) * 4u) = BIT(14);
        REG_WRITE(MSPI0 + 0x40u, prev_mspi40);
        REG_WRITE(MSPI0 + 0x44u, prev_mspi44);
        REG_WRITE(MSPI0 + 0x48u, prev_mspi48);
        REG_WRITE(MSPI0 + 0x4cu, prev_mspi4c);
        REG_WRITE(MSPI0 + 0x50u, prev_mspi50);
        REG_WRITE(MSPI0 + 0x34u, prev_mspi34);
        REG_WRITE(EXTMEM_DCACHE_CTRL1_REG, prev_extmem4);
        Cache_Invalidate_ICache_All();
        Cache_Invalidate_DCache_All();
        Cache_Enable_ICache(ic_auto);
        Cache_Enable_DCache(dc_auto);
        memw();
        __asm__ volatile("isync" ::: "memory");
        arch_irq_restore(irq);
        klog_warn("mm", "PSRAM verify failed (id=0x%06x sz=%u off=0x%x got=0x%08x exp=0x%08x)",
                (unsigned)(id & 0xffffffu), (unsigned)size, (unsigned)fail_off,
                (unsigned)fail_got, (unsigned)fail_exp);
        return -EIO;
    }
    *size_out = size;
    return 0;
}

static bool octal_mode = false;

static IRAM_ATTR int psram_init_octal_hw(uint32_t *id_out, size_t *size_out)
{
    /* AP Memory / OPI Octal PSRAM (ESP32-S3R8 / S3R16V): 8-line DTR/STR mode on MSPI0. */
    psram_gpio_config();
    psram_set_cs_timing();
    uint32_t irq = arch_irq_save();
    mspi_wait_idle(MSPI0);
    uint32_t ic_auto = Cache_Disable_ICache();
    uint32_t dc_auto = Cache_Disable_DCache();
    /* Probe MR0..MR2 via SPI1 octal mode is hardware-specific; read density via config default */
    size_t size = CONFIG_PSRAM_SIZE;
    if (size < (4u * 1024u * 1024u)) size = 8u * 1024u * 1024u;
    if (size > 0x3cb00000u - PSRAM_VADDR) size = (size_t)(0x3cb00000u - PSRAM_VADDR);
    /* Configure MSPI0 for Octal (OPI) PSRAM read/write commands (0x00/0x80) */
    REG_WRITE(MSPI0 + 0x40u, BIT(20) | (31u << 14) | (6u << 6) | BIT(5) | BIT(4));
    REG_WRITE(MSPI0 + 0x44u, BIT(21) | BIT(20) | BIT(19) | BIT(18) | BIT(17) | BIT(16) | BIT(15) | BIT(14));
    REG_WRITE(MSPI0 + 0x48u, (15u << 28) | 0x0000u);
    REG_WRITE(MSPI0 + 0x4cu, (15u << 28) | 0x8080u);
    REG_WRITE(MSPI0 + 0x50u, (3u << 16) | (1u << 8) | 3u);
    REG_CLR_BIT(MSPI0 + 0x34u, BIT(1));
    uint32_t pages = (uint32_t)(size / 65536u);
    int r = Cache_Dbus_MMU_Set(PSRAM_MAP_TYPE, PSRAM_VADDR, 0, 64, pages, 0);
    if (r == 0) REG_CLR_BIT(EXTMEM_DCACHE_CTRL1_REG, 3u);
    Cache_Invalidate_ICache_All();
    Cache_Invalidate_DCache_All();
    Cache_Enable_ICache(ic_auto);
    Cache_Enable_DCache(dc_auto);
    memw();
    __asm__ volatile("isync" ::: "memory");
    arch_irq_restore(irq);
    if (r != 0) return -EIO;
    /* Verify first & last words to confirm real OPI PSRAM responds */
    volatile uint32_t *w0 = (volatile uint32_t *)PSRAM_VADDR;
    volatile uint32_t *w1 = (volatile uint32_t *)(PSRAM_VADDR + size - 4u);
    uint32_t s0 = *w0, s1 = *w1;
    *w0 = 0x5aa5f00du; *w1 = 0x3cc31234u;
    rom_Cache_WriteBack_Addr(PSRAM_VADDR, 32u);
    Cache_Invalidate_Addr(PSRAM_VADDR, 32u);
    rom_Cache_WriteBack_Addr(ALIGN_DOWN(PSRAM_VADDR + size - 4u, 32u), 32u);
    Cache_Invalidate_Addr(ALIGN_DOWN(PSRAM_VADDR + size - 4u, 32u), 32u);
    bool ok = (*w0 == 0x5aa5f00du && *w1 == 0x3cc31234u);
    *w0 = s0; *w1 = s1;
    rom_Cache_WriteBack_Addr(PSRAM_VADDR, 32u);
    rom_Cache_WriteBack_Addr(ALIGN_DOWN(PSRAM_VADDR + size - 4u, 32u), 32u);
    if (!ok) return -ENODEV;
    *id_out = 0x0d5du;
    *size_out = size;
    return 0;
}

int psram_init(void)
{
    if (!CONFIG_OCTAL_PSRAM && !CONFIG_QUAD_PSRAM) return -EOPNOTSUPP;

    bool parked = false;
    if (smp_online_count() > 1u) {
        if (smp_park_ap() < 0) return -EBUSY;
        parked = true;
    }
    uint32_t id = 0;
    size_t size = 0;
    int rc;
    if (CONFIG_OCTAL_PSRAM) {
        rc = psram_init_octal_hw(&id, &size);
        if (rc == 0) octal_mode = true;
    } else {
        rc = psram_init_hw(&id, &size);
        if (rc == 0) octal_mode = false;
    }
    if (parked) smp_unpark_ap();
    if (rc == -ENODEV) {
        klog_warn("mm", "PSRAM unrecognized id=0x%06x (mfid=0x%02x kgd=0x%02x)",
                (unsigned)(id & 0xffffffu), (unsigned)(id & 0xffu), (unsigned)((id >> 8) & 0xffu));
        return rc;
    }
    if (rc < 0) return rc;
    mapped_size = size;
    return 0;
}

bool psram_available(void) { return mapped_size != 0; }
bool psram_is_octal(void) { return octal_mode; }
void *psram_base(void) { return mapped_size ? (void *)PSRAM_VADDR : NULL; }
size_t psram_size(void) { return mapped_size; }
