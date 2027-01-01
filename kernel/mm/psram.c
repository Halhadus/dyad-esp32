/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <dyad/kernel.h>
#include <dyad/mm.h>
#include <dyad/sync.h>
#include <dyad/time.h>
#include <uapi/dyad/ioctl.h>
#include "../arch/xtensa/regs.h"

#define PSRAM_MAP_TYPE   BIT(15)
#define MSPI0            0x60003000u
#define MSPI1            0x60002000u
#define DR_MMU_TABLE     0x600c5000u
#define PSRAM_CS1_GPIO   26u
#define PSRAM_WP_GPIO    28u

/* Shared 512-entry MMU table: D-bus 0x3c080000 and I-bus 0x42080000 share entries 8..N. */
STATIC_ASSERT(((PSRAM_DADDR_BASE - 0x3c000000u) == (PSRAM_IADDR_BASE - 0x42000000u)),
              "PSRAM I-bus and D-bus must share symmetric MMU entries");
STATIC_ASSERT(PSRAM_DADDR_BASE + PSRAM_MMU_MAX_SIZE <= 0x3cb00000u,
              "PSRAM D-bus window overlaps kernel DROM");
STATIC_ASSERT(PSRAM_IADDR_BASE + PSRAM_MMU_MAX_SIZE <= 0x42a00000u,
              "PSRAM I-bus window overlaps kernel IROM");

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
extern int Cache_Dbus_MMU_Set(uint32_t type, uint32_t virt, uint32_t phys,
                             uint32_t page_kib, uint32_t pages, uint32_t fixed);
extern int Cache_Ibus_MMU_Set(uint32_t type, uint32_t virt, uint32_t phys,
                             uint32_t page_kib, uint32_t pages, uint32_t fixed);
extern uint32_t Cache_Disable_ICache(void);
extern void Cache_Enable_ICache(uint32_t autoload);
extern void Cache_Invalidate_ICache_All(void);
extern void Cache_Invalidate_ICache_Items(uint32_t addr, uint32_t items);
extern uint32_t Cache_Disable_DCache(void);
extern void Cache_Enable_DCache(uint32_t autoload);
extern void Cache_Invalidate_DCache_All(void);
extern void Cache_WriteBack_All(void);
extern int  rom_Cache_WriteBack_Addr(uint32_t addr, uint32_t size);
extern int  Cache_Invalidate_Addr(uint32_t addr, uint32_t size);
extern void cache_sync_range(void *addr, size_t len, int flags);
extern unsigned smp_online_count(void);

static size_t mapped_size;
static bool exec_ready;
static bool ibus_mapped;
extern volatile bool psram_exec_probe_active;
extern const uint32_t psram_probe_stub_start[], psram_probe_stub_end[];
extern int psram_probe_call(uintptr_t addr);
static bool octal_mode;
static uint32_t active_freq_mhz;
static spinlock_t exec_stat_lock = SPINLOCK_INIT;
static size_t exec_alloc_bytes;
static uint32_t exec_alloc_count;

/*
 * SPI_MEM_SRAM_CLK_REG (MSPI0 + 0x50) divider values relative to 80 MHz MSPI clock:
 *   80 MHz: SCLK_EQU_SYSCLK = BIT(31)
 *   40 MHz: N=1, H=0, L=1  (div 2)
 *   20 MHz: N=3, H=1, L=3  (div 4)
 */
static IRAM_ATTR uint32_t mspi_sram_clk_for_mhz(uint32_t mhz)
{
    if (mhz >= 80u) return BIT(31);
    if (mhz >= 40u) return (1u << 16) | (0u << 8) | 1u;
    return (3u << 16) | (1u << 8) | 3u;
}

static IRAM_ATTR uint32_t mspi_normalize_mhz(uint32_t mhz)
{
    if (mhz >= 80u) return 80u;
    if (mhz >= 40u) return 40u;
    return 20u;
}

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

/* Multi-offset write-all-then-verify catches address-line aliasing and timing faults. */
static XIP_TEXT bool psram_verify_data(size_t size, size_t *fail_off_out,
                                        uint32_t *fail_got_out, uint32_t *fail_exp_out)
{
    /* No live allocations exist yet: write one complete cache line per page
       and at the last line, using distinct patterns in two polarities. */
    for (unsigned pass = 0; pass < 2u; pass++) {
        for (size_t off = 0; off < size; off += 65536u) {
            volatile uint32_t *slot = (volatile uint32_t *)(uintptr_t)(PSRAM_DADDR_BASE + off);
            for (unsigned j = 0; j < 8u; j++) slot[j] = (0x5aa5c33cu ^ (uint32_t)off ^ (j * 0x1020304u)) ^ (pass ? UINT32_MAX : 0u);
            rom_Cache_WriteBack_Addr(PSRAM_DADDR_BASE + off, 32u);
        }
        volatile uint32_t *last = (volatile uint32_t *)(uintptr_t)(PSRAM_DADDR_BASE + size - 32u);
        for (unsigned j = 0; j < 8u; j++) last[j] = 0x87654321u ^ j ^ (pass ? UINT32_MAX : 0u);
        rom_Cache_WriteBack_Addr(PSRAM_DADDR_BASE + size - 32u, 32u);
        memw();
        for (size_t off = 0; off < size; off += 65536u) {
            Cache_Invalidate_Addr(PSRAM_DADDR_BASE + off, 32u);
            volatile uint32_t *slot = (volatile uint32_t *)(uintptr_t)(PSRAM_DADDR_BASE + off);
            for (unsigned j = 0; j < 8u; j++) {
                uint32_t exp = (0x5aa5c33cu ^ (uint32_t)off ^ (j * 0x1020304u)) ^ (pass ? UINT32_MAX : 0u);
                uint32_t got = slot[j];
                if (got != exp) {
                    if (fail_off_out) *fail_off_out = off + j * 4u;
                    if (fail_got_out) *fail_got_out = got;
                    if (fail_exp_out) *fail_exp_out = exp;
                    return false;
                }
            }
        }
        Cache_Invalidate_Addr(PSRAM_DADDR_BASE + size - 32u, 32u);
        for (unsigned j = 0; j < 8u; j++) {
            uint32_t exp = 0x87654321u ^ j ^ (pass ? UINT32_MAX : 0u), got = last[j];
            if (got != exp) {
                if (fail_off_out) *fail_off_out = size - 32u + j * 4u;
                if (fail_got_out) *fail_got_out = got;
                if (fail_exp_out) *fail_exp_out = exp;
                return false;
            }
        }
    }
    return true;
}

/*
 * Verify instruction fetch from PSRAM I-bus (0x42080000) after D-bus write (0x3c080000)
 * + D-cache writeback + I-cache invalidate. Runs before heap attaches, so saves/restores
 * the first 32 bytes at PSRAM_DADDR_BASE.
 */
static XIP_TEXT bool psram_verify_exec(void)
{
    size_t words = ((uintptr_t)psram_probe_stub_end - (uintptr_t)psram_probe_stub_start) / 4u;
    if (!words || words > 8u) return false;
    uint32_t saved[8];
    volatile uint32_t *dst = (volatile uint32_t *)(uintptr_t)PSRAM_DADDR_BASE;
    uint32_t irq = arch_irq_save();
    for (size_t i = 0; i < 8u; i++) saved[i] = dst[i];
    for (size_t i = 0; i < words; i++) dst[i] = psram_probe_stub_start[i];
    cache_sync_range((void *)(uintptr_t)PSRAM_DADDR_BASE, 32u, DYAD_CACHE_WB_D);
    cache_sync_range((void *)(uintptr_t)PSRAM_IADDR_BASE, 32u, DYAD_CACHE_INV_I);
    psram_exec_probe_active = true;
    memw();
    int got = psram_probe_call(PSRAM_IADDR_BASE);
    psram_exec_probe_active = false;
    memw();

    for (size_t i = 0; i < 8u; i++) dst[i] = saved[i];
    memw();
    rom_Cache_WriteBack_Addr(PSRAM_DADDR_BASE, 32u);
    Cache_Invalidate_Addr(PSRAM_DADDR_BASE, 32u);
    cache_sync_range((void *)(uintptr_t)PSRAM_IADDR_BASE, 32u, DYAD_CACHE_INV_I);
    memw();
    __asm__ volatile("isync" ::: "memory");
    arch_irq_restore(irq);
    return got == 0x5a;
}

static IRAM_ATTR int psram_map_dual_bus(uint32_t pages)
{
    ibus_mapped = false;
    int r = Cache_Dbus_MMU_Set(PSRAM_MAP_TYPE, PSRAM_DADDR_BASE, 0, 64, pages, 0);
    if (r != 0) return r;
    r = Cache_Ibus_MMU_Set(PSRAM_MAP_TYPE, PSRAM_IADDR_BASE, 0, 64, pages, 0);
    if (r != 0) {
        r = Cache_Dbus_MMU_Set(PSRAM_MAP_TYPE, PSRAM_DADDR_BASE, 0, 64, pages, 0);
        if (r != 0) return r;
    } else {
        REG_CLR_BIT(EXTMEM_ICACHE_CTRL1_REG, 3u);
        ibus_mapped = true;
    }
    REG_CLR_BIT(EXTMEM_DCACHE_CTRL1_REG, 3u);
    return 0;
}

static IRAM_ATTR void psram_unmap_mmu(uint32_t pages)
{
    uint32_t start = (PSRAM_DADDR_BASE - 0x3c000000u) / 65536u;
    for (uint32_t i = 0; i < pages; i++)
        *(volatile uint32_t *)(uintptr_t)(DR_MMU_TABLE + (start + i) * 4u) = BIT(14);
}

#ifndef CONFIG_OCTAL_PSRAM
#define CONFIG_OCTAL_PSRAM 0
#endif
#ifndef CONFIG_PSRAM_FREQ_MHZ
#define CONFIG_PSRAM_FREQ_MHZ 40
#endif

static IRAM_ATTR int psram_init_hw(uint32_t *id_out, size_t *size_out, uint32_t *freq_out)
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
    /* Espressif QEMU reports these exact JEDEC-compatible model IDs.
     * The same full capacity and executable checks apply to every device. */
    bool model_id = id == 0x005dffu || id == 0x205dffu || id == 0x405dffu;
    bool mfid_ok = mfid == 0x0du || mfid == 0x9du || model_id;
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
    if (size > PSRAM_MMU_MAX_SIZE) {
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

    /* Try requested frequency first, then step down to 40 MHz / 20 MHz if verification fails. */
    uint32_t target = mspi_normalize_mhz(CONFIG_PSRAM_FREQ_MHZ);
    uint32_t freqs[3];
    size_t nfreqs = 0;
    freqs[nfreqs++] = target;
    if (target > 40u) freqs[nfreqs++] = 40u;
    if (target > 20u) freqs[nfreqs++] = 20u;

    uint32_t pages = (uint32_t)(size / 65536u);
    size_t fail_off = 0;
    uint32_t fail_got = 0, fail_exp = 0;
    uint32_t chosen_mhz = 0;
    bool map_failed = false;

    irq = arch_irq_save();
    REG_WRITE(MSPI1 + 0x10u, ctrl1_saved);
    REG_WRITE(MSPI1 + 0x0cu, ctrl2_saved);
    REG_WRITE(MSPI1 + 0x18u, user_saved);
    mspi_wait_idle(MSPI0);
    uint32_t prev_mspi34 = REG_READ(MSPI0 + 0x34u);
    uint32_t prev_mspi40 = REG_READ(MSPI0 + 0x40u);
    uint32_t prev_mspi44 = REG_READ(MSPI0 + 0x44u);
    uint32_t prev_mspi48 = REG_READ(MSPI0 + 0x48u);
    uint32_t prev_mspi4c = REG_READ(MSPI0 + 0x4cu);
    uint32_t prev_mspi50 = REG_READ(MSPI0 + 0x50u);
    uint32_t prev_extmem_d = REG_READ(EXTMEM_DCACHE_CTRL1_REG);
    uint32_t prev_extmem_i = REG_READ(EXTMEM_ICACHE_CTRL1_REG);
    arch_irq_restore(irq);

    for (size_t fi = 0; fi < nfreqs; fi++) {
        uint32_t mhz = freqs[fi];
        irq = arch_irq_save();
        mspi_wait_idle(MSPI0);
        uint32_t ic_auto = Cache_Disable_ICache();
        uint32_t dc_auto = Cache_Disable_DCache();
        /* QPI 4-4-4 mode: WCMD(20), ADDR_BITLEN=23(14), RDUMMY=5(6), RCMD(5), RD_DUMMY(4). */
        REG_WRITE(MSPI0 + 0x40u, BIT(20) | (23u << 14) | (5u << 6) | BIT(5) | BIT(4));
        /* SRAM_CMD_REG: SCMD_QUAD(17) | SADDR_QUAD(16) | SDOUT_QUAD(15) | SDIN_QUAD(14). */
        REG_WRITE(MSPI0 + 0x44u, BIT(17) | BIT(16) | BIT(15) | BIT(14));
        REG_WRITE(MSPI0 + 0x48u, (7u << 28) | 0xebu);
        REG_WRITE(MSPI0 + 0x4cu, (7u << 28) | 0x38u);
        REG_WRITE(MSPI0 + 0x50u, mspi_sram_clk_for_mhz(mhz));
        REG_CLR_BIT(MSPI0 + 0x34u, BIT(1));
        int r = psram_map_dual_bus(pages);
        if (r != 0) {
            psram_unmap_mmu(pages);
            REG_WRITE(MSPI0 + 0x40u, prev_mspi40);
            REG_WRITE(MSPI0 + 0x44u, prev_mspi44);
            REG_WRITE(MSPI0 + 0x48u, prev_mspi48);
            REG_WRITE(MSPI0 + 0x4cu, prev_mspi4c);
            REG_WRITE(MSPI0 + 0x50u, prev_mspi50);
            REG_WRITE(MSPI0 + 0x34u, prev_mspi34);
            REG_WRITE(EXTMEM_DCACHE_CTRL1_REG, prev_extmem_d);
            REG_WRITE(EXTMEM_ICACHE_CTRL1_REG, prev_extmem_i);
            map_failed = true;
        }
        Cache_Invalidate_ICache_All();
        Cache_Invalidate_DCache_All();
        Cache_Enable_ICache(ic_auto);
        Cache_Enable_DCache(dc_auto);
        memw();
        __asm__ volatile("isync" ::: "memory");
        arch_irq_restore(irq);

        if (map_failed) {
            klog_warn("mm", "PSRAM dual-bus MMU map failed (id=0x%06x pages=%u)",
                      (unsigned)(id & 0xffffffu), (unsigned)pages);
            return -EIO;
        }

        if (psram_verify_data(size, &fail_off, &fail_got, &fail_exp)) {
            chosen_mhz = mhz;
            break;
        }
        klog_warn("mm", "PSRAM verify failed at %u MHz (off=0x%x got=0x%08x exp=0x%08x), stepping down",
                  (unsigned)mhz, (unsigned)fail_off, (unsigned)fail_got, (unsigned)fail_exp);
    }

    if (!chosen_mhz) {
        irq = arch_irq_save();
        Cache_WriteBack_All();
        uint32_t ic_auto = Cache_Disable_ICache();
        uint32_t dc_auto = Cache_Disable_DCache();
        psram_unmap_mmu(pages);
        REG_WRITE(MSPI0 + 0x40u, prev_mspi40);
        REG_WRITE(MSPI0 + 0x44u, prev_mspi44);
        REG_WRITE(MSPI0 + 0x48u, prev_mspi48);
        REG_WRITE(MSPI0 + 0x4cu, prev_mspi4c);
        REG_WRITE(MSPI0 + 0x50u, prev_mspi50);
        REG_WRITE(MSPI0 + 0x34u, prev_mspi34);
        REG_WRITE(EXTMEM_DCACHE_CTRL1_REG, prev_extmem_d);
        REG_WRITE(EXTMEM_ICACHE_CTRL1_REG, prev_extmem_i);
        Cache_Invalidate_ICache_All();
        Cache_Invalidate_DCache_All();
        Cache_Enable_ICache(ic_auto);
        Cache_Enable_DCache(dc_auto);
        memw();
        __asm__ volatile("isync" ::: "memory");
        arch_irq_restore(irq);
        return -EIO;
    }

    *size_out = size;
    *freq_out = chosen_mhz;
    return 0;
}

static IRAM_ATTR int psram_init_octal_hw(uint32_t *id_out, size_t *size_out, uint32_t *freq_out)
{
    /* AP Memory / OPI Octal PSRAM (ESP32-S3R8 / S3R16V): 8-line mode on MSPI0. */
    psram_gpio_config();
    psram_set_cs_timing();
    size_t size = CONFIG_PSRAM_SIZE;
    if (size < (4u * 1024u * 1024u)) size = 8u * 1024u * 1024u;
    if (size > PSRAM_MMU_MAX_SIZE) size = PSRAM_MMU_MAX_SIZE;
    uint32_t pages = (uint32_t)(size / 65536u);
    uint32_t target = mspi_normalize_mhz(CONFIG_PSRAM_FREQ_MHZ);
    uint32_t freqs[3];
    size_t nfreqs = 0;
    freqs[nfreqs++] = target;
    if (target > 40u) freqs[nfreqs++] = 40u;
    if (target > 20u) freqs[nfreqs++] = 20u;

    uint32_t irq = arch_irq_save();
    mspi_wait_idle(MSPI0);
    uint32_t prev_mspi34 = REG_READ(MSPI0 + 0x34u);
    uint32_t prev_mspi40 = REG_READ(MSPI0 + 0x40u);
    uint32_t prev_mspi44 = REG_READ(MSPI0 + 0x44u);
    uint32_t prev_mspi48 = REG_READ(MSPI0 + 0x48u);
    uint32_t prev_mspi4c = REG_READ(MSPI0 + 0x4cu);
    uint32_t prev_mspi50 = REG_READ(MSPI0 + 0x50u);
    uint32_t prev_extmem_d = REG_READ(EXTMEM_DCACHE_CTRL1_REG);
    uint32_t prev_extmem_i = REG_READ(EXTMEM_ICACHE_CTRL1_REG);
    arch_irq_restore(irq);

    uint32_t chosen_mhz = 0;
    for (size_t fi = 0; fi < nfreqs; fi++) {
        uint32_t mhz = freqs[fi];
        irq = arch_irq_save();
        mspi_wait_idle(MSPI0);
        uint32_t ic_auto = Cache_Disable_ICache();
        uint32_t dc_auto = Cache_Disable_DCache();
        REG_WRITE(MSPI0 + 0x40u, BIT(20) | (31u << 14) | (6u << 6) | BIT(5) | BIT(4));
        REG_WRITE(MSPI0 + 0x44u, BIT(21) | BIT(20) | BIT(19) | BIT(18) | BIT(17) | BIT(16) | BIT(15) | BIT(14));
        REG_WRITE(MSPI0 + 0x48u, (15u << 28) | 0x0000u);
        REG_WRITE(MSPI0 + 0x4cu, (15u << 28) | 0x8080u);
        REG_WRITE(MSPI0 + 0x50u, mspi_sram_clk_for_mhz(mhz));
        REG_CLR_BIT(MSPI0 + 0x34u, BIT(1));
        int r = psram_map_dual_bus(pages);
        if (r != 0) psram_unmap_mmu(pages);
        Cache_Invalidate_ICache_All();
        Cache_Invalidate_DCache_All();
        Cache_Enable_ICache(ic_auto);
        Cache_Enable_DCache(dc_auto);
        memw();
        __asm__ volatile("isync" ::: "memory");
        arch_irq_restore(irq);
        if (r != 0) break;
        if (psram_verify_data(size, NULL, NULL, NULL)) {
            chosen_mhz = mhz;
            break;
        }
    }

    if (!chosen_mhz) {
        irq = arch_irq_save();
        Cache_WriteBack_All();
        uint32_t ic_auto = Cache_Disable_ICache();
        uint32_t dc_auto = Cache_Disable_DCache();
        psram_unmap_mmu(pages);
        REG_WRITE(MSPI0 + 0x40u, prev_mspi40);
        REG_WRITE(MSPI0 + 0x44u, prev_mspi44);
        REG_WRITE(MSPI0 + 0x48u, prev_mspi48);
        REG_WRITE(MSPI0 + 0x4cu, prev_mspi4c);
        REG_WRITE(MSPI0 + 0x50u, prev_mspi50);
        REG_WRITE(MSPI0 + 0x34u, prev_mspi34);
        REG_WRITE(EXTMEM_DCACHE_CTRL1_REG, prev_extmem_d);
        REG_WRITE(EXTMEM_ICACHE_CTRL1_REG, prev_extmem_i);
        Cache_Invalidate_ICache_All();
        Cache_Invalidate_DCache_All();
        Cache_Enable_ICache(ic_auto);
        Cache_Enable_DCache(dc_auto);
        memw();
        __asm__ volatile("isync" ::: "memory");
        arch_irq_restore(irq);
        return -ENODEV;
    }
    *id_out = 0x0d5du;
    *size_out = size;
    *freq_out = chosen_mhz;
    return 0;
}

XIP_TEXT int psram_init(void)
{
    if (!CONFIG_OCTAL_PSRAM && !CONFIG_QUAD_PSRAM) return -EOPNOTSUPP;

    bool parked = false;
    if (smp_online_count() > 1u) {
        if (smp_park_ap() < 0) return -EBUSY;
        parked = true;
    }
    uint32_t id = 0;
    size_t size = 0;
    uint32_t mhz = 0;
    int rc;
    if (CONFIG_OCTAL_PSRAM) {
        rc = psram_init_octal_hw(&id, &size, &mhz);
        if (rc == 0) octal_mode = true;
    } else {
        rc = psram_init_hw(&id, &size, &mhz);
        if (rc == 0) octal_mode = false;
    }
    bool xok = false;
    if (rc == 0 && ibus_mapped) xok = psram_verify_exec();
    if (parked) smp_unpark_ap();
    if (rc == -ENODEV) {
        klog_warn("mm", "PSRAM unrecognized id=0x%06x (mfid=0x%02x kgd=0x%02x)",
                (unsigned)(id & 0xffffffu), (unsigned)(id & 0xffu), (unsigned)((id >> 8) & 0xffu));
        return rc;
    }
    if (rc < 0) return rc;
    mapped_size = size;
    active_freq_mhz = mhz;
    exec_ready = xok;
    if (!xok) klog_warn("mm", "PSRAM I-bus execute self-test failed; staying data-only");
    return 0;
}

bool psram_available(void) { return mapped_size != 0; }
XIP_TEXT bool psram_exec_available(void) { return mapped_size != 0 && exec_ready; }
XIP_TEXT bool psram_is_octal(void) { return octal_mode; }
XIP_TEXT uint32_t psram_freq_mhz(void) { return active_freq_mhz; }
void *psram_base(void) { return mapped_size ? (void *)(uintptr_t)PSRAM_DADDR_BASE : NULL; }
XIP_TEXT void *psram_exec_base(void) { return (mapped_size && exec_ready) ? (void *)(uintptr_t)PSRAM_IADDR_BASE : NULL; }
size_t psram_size(void) { return mapped_size; }

XIP_TEXT void *psram_data_to_exec(const void *dptr)
{
    uintptr_t a = (uintptr_t)dptr;
    if (!exec_ready || !mapped_size || a < PSRAM_DADDR_BASE || a - PSRAM_DADDR_BASE >= mapped_size) return NULL;
    return (void *)(a + PSRAM_I_D_OFFSET);
}

XIP_TEXT void *psram_exec_to_data(const void *iptr)
{
    uintptr_t a = (uintptr_t)iptr;
    if (!exec_ready || !mapped_size || a < PSRAM_IADDR_BASE || a - PSRAM_IADDR_BASE >= mapped_size) return NULL;
    return (void *)(a - PSRAM_I_D_OFFSET);
}

XIP_TEXT void psram_sync_exec(void *dptr, size_t len)
{
    void *iptr = psram_data_to_exec(dptr);
    if (!iptr || !len || len > mapped_size - ((uintptr_t)dptr - PSRAM_DADDR_BASE)) return;
    cache_sync_range(dptr, len, DYAD_CACHE_WB_D);
    cache_sync_range(iptr, len, DYAD_CACHE_INV_I);
}

XIP_TEXT void *psram_alloc_exec(size_t size, size_t align, void **exec_out)
{
    if (!exec_ready || !size || size > mapped_size) return NULL;
    size_t aligned = ALIGN_UP(size, 32u);
    void *dptr = kmemalign(align, aligned, MEM_PSRAM | MEM_ZERO);
    if (!dptr) return NULL;
    void *iptr = psram_data_to_exec(dptr);
    if (!iptr) {
        kfree(dptr);
        return NULL;
    }
    psram_account_exec(dptr);
    if (exec_out) *exec_out = iptr;
    return dptr;
}

XIP_TEXT void psram_account_exec(void *dptr)
{
    size_t actual = kalloc_size(dptr);
    uint32_t f = spin_lock_irqsave(&exec_stat_lock);
    exec_alloc_bytes += actual;
    exec_alloc_count++;
    spin_unlock_irqrestore(&exec_stat_lock, f);
}

XIP_TEXT void psram_free_exec(void *dptr)
{
    if (!dptr) return;
    size_t actual = kalloc_size(dptr);
    uint32_t f = spin_lock_irqsave(&exec_stat_lock);
    exec_alloc_bytes = (exec_alloc_bytes >= actual) ? (exec_alloc_bytes - actual) : 0u;
    if (exec_alloc_count > 0u) exec_alloc_count--;
    spin_unlock_irqrestore(&exec_stat_lock, f);
    kfree(dptr);
}

XIP_TEXT void psram_exec_stats(size_t *bytes_out, uint32_t *count_out)
{
    uint32_t f = spin_lock_irqsave(&exec_stat_lock);
    if (bytes_out) *bytes_out = exec_alloc_bytes;
    if (count_out) *count_out = exec_alloc_count;
    spin_unlock_irqrestore(&exec_stat_lock, f);
}
