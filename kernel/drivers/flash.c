/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <dyad/kernel.h>
#include <dyad/flash.h>
#include <dyad/sync.h>
#include "../arch/xtensa/regs.h"

extern int esp_rom_spiflash_read(uint32_t src, uint32_t *dst, int32_t len);
extern int esp_rom_spiflash_write(uint32_t dst, const uint32_t *src, int32_t len);
extern int esp_rom_spiflash_write_encrypted(uint32_t dst, uint32_t *src, uint32_t len);
extern int ets_efuse_secure_boot_enabled(void);
extern int Cache_Dbus_MMU_Set(uint32_t type, uint32_t vaddr, uint32_t paddr,
                              uint32_t page_kib, uint32_t pages, uint32_t fixed);
extern int Cache_Invalidate_Addr(uint32_t addr, uint32_t size);
extern int esp_rom_spiflash_unlock(void);
extern int esp_rom_spiflash_erase_sector(uint32_t sector);
extern int ets_efuse_cache_encryption_enabled(void);
extern int esp_rom_spiflash_config_param(uint32_t id, uint32_t size, uint32_t block,
                                        uint32_t sector, uint32_t page, uint32_t mask);
struct rom_flash_geometry { uint32_t id, size, block, sector, page, mask; };
extern struct rom_flash_geometry *rom_spiflash_legacy_data;
extern unsigned smp_online_count(void);

#define FLASH_WINDOW 0x3c000000u
#define FLASH_PAGE 0x10000u
#define FLASH_WINDOW_MMU_ENTRY (DR_EXTMEM_BASE + 0x1000u)
#define FLASH_MMU_INVALID BIT(14)
#define XTS_ROW 32u

static bool flash_enc;
static uint32_t mapped_page = UINT32_MAX;
static spinlock_t flash_lock = SPINLOCK_INIT;

int flash_init(void)
{
    flash_enc = (ets_efuse_cache_encryption_enabled() != 0);
    struct rom_flash_geometry *geom = rom_spiflash_legacy_data;
    if (geom && geom->size < CONFIG_FLASH_SIZE)
        esp_rom_spiflash_config_param(geom->id, CONFIG_FLASH_SIZE, 65536, FLASH_SECTOR_SIZE, 256, geom->mask);
    if (esp_rom_spiflash_unlock() != 0) klog_warn("flash", "write unlock failed");
    klog_info("flash", "initialized (encrypted=%d)", (int)flash_enc);
    return 0;
}

bool flash_is_encrypted(void) { return flash_enc; }

bool flash_secure_boot_enabled(void) { return ets_efuse_secure_boot_enabled() != 0; }

static IRAM_ATTR bool row_erased(const uint32_t *words)
{
    uint32_t all = UINT32_MAX;
    for (size_t i = 0; i < XTS_ROW / sizeof(*words); i++) all &= words[i];
    return all == UINT32_MAX;
}

static IRAM_ATTR int flash_read_encrypted(uint32_t addr, void *buf, size_t len)
{
    uint8_t *dst = buf;
    uint32_t raw[512u / sizeof(uint32_t)];
    while (len) {
        const uint32_t start = ALIGN_DOWN(addr, XTS_ROW);
        const uint32_t page = ALIGN_DOWN(start, FLASH_PAGE);
        const size_t offset = addr - start;
        size_t batch = MIN(len, sizeof(raw) - offset);
        batch = MIN(batch, FLASH_PAGE - (addr - page));
        /* Erased rows are raw 0xff, not decrypted 0xff. Test every row and
           copy adjacent rows of the same kind as one span. */
        if (esp_rom_spiflash_read(start, raw, (int32_t)ALIGN_UP(offset + batch, XTS_ROW)) != 0) return -EIO;
        while (batch) {
            const uint32_t row = ALIGN_DOWN(addr, XTS_ROW);
            bool erased = row_erased(raw + (row - start) / sizeof(raw[0]));
            size_t take = MIN(batch, XTS_ROW - (addr - row));
            while (take < batch && row_erased(raw + (addr + take - start) / sizeof(raw[0])) == erased)
                take += MIN(batch - take, XTS_ROW);
            if (erased) memset(dst, 0xff, take);
            else {
                if (mapped_page != page) {
                    REG_WRITE(FLASH_WINDOW_MMU_ENTRY, FLASH_MMU_INVALID);
                    mapped_page = UINT32_MAX;
                    memw();
                    if (Cache_Dbus_MMU_Set(0, FLASH_WINDOW, page, 64, 1, 0)) return -EIO;
                    Cache_Invalidate_Addr(FLASH_WINDOW, FLASH_PAGE);
                    mapped_page = page;
                }
                memcpy(dst, (const void *)(uintptr_t)(FLASH_WINDOW + addr - page), take);
            }
            addr += take;
            dst += take;
            len -= take;
            batch -= take;
        }
    }
    return 0;
}

/* ROM flash operations may suspend both caches. Never pass cached RAM or an
   unaligned buffer to the ROM; use a bounded internal-stack bounce buffer. */
static IRAM_ATTR int flash_read_raw(uint32_t addr, void *buf, size_t len)
{
    uintptr_t dst = (uintptr_t)buf;
    if (dst >= S3_DMA_DRAM_LOW && dst < S3_DMA_DRAM_HIGH &&
        len <= S3_DMA_DRAM_HIGH - dst && !((dst | addr | len) & 3u))
        return esp_rom_spiflash_read(addr, buf, (int32_t)len) == 0 ? 0 : -EIO;
    uint32_t staging[128];
    uint8_t *out = buf;
    while (len) {
        uint32_t start = ALIGN_DOWN(addr, 4u);
        size_t skip = addr - start, take = MIN(len, sizeof(staging) - skip);
        if (esp_rom_spiflash_read(start, staging, (int32_t)ALIGN_UP(skip + take, 4u)) != 0) return -EIO;
        memcpy(out, (uint8_t *)staging + skip, take);
        out += take; addr += take; len -= take;
    }
    return 0;
}

IRAM_ATTR int flash_read(uint32_t addr, void *buf, size_t len)
{
    if (!buf || addr > CONFIG_FLASH_SIZE || len > CONFIG_FLASH_SIZE - addr) return -EINVAL;
    if (cpu_id() != 0 && smp_online_count() > 1u) return -EBUSY;
    bool parked = false;
    if (cpu_id() == 0 && smp_online_count() > 1u) {
        if (smp_park_ap() < 0) return -EBUSY;
        parked = true;
    }
    uint32_t f = spin_lock_irqsave(&flash_lock);
    int r = flash_enc
        ? flash_read_encrypted(addr, buf, len)
        : flash_read_raw(addr, buf, len);
    spin_unlock_irqrestore(&flash_lock, f);
    if (parked) smp_unpark_ap();
    return r;
}

IRAM_ATTR int flash_write(uint32_t addr, const void *buf, size_t len)
{
    if (!buf || addr > CONFIG_FLASH_SIZE || len > CONFIG_FLASH_SIZE - addr ||
        (flash_enc && ((addr | len) & (XTS_ROW - 1)))) return -EINVAL;
    if (cpu_id() != 0 && smp_online_count() > 1u) return -EBUSY;
    bool parked = false;
    if (cpu_id() == 0 && smp_online_count() > 1u) {
        if (smp_park_ap() < 0) return -EBUSY;
        parked = true;
    }
    uint32_t f = spin_lock_irqsave(&flash_lock);
    int r = 0;
    const uint8_t *src = buf;
    uintptr_t src_addr = (uintptr_t)src;
    if (!flash_enc && src_addr >= S3_DMA_DRAM_LOW && src_addr < S3_DMA_DRAM_HIGH &&
        len <= S3_DMA_DRAM_HIGH - src_addr && !((src_addr | addr | len) & 3u) && len) {
        r = esp_rom_spiflash_write(addr, (const uint32_t *)src, (int32_t)len);
        len = 0;
    }
    while (len && r == 0) {
        uint32_t staging[64];
        size_t count = MIN(len, sizeof(staging));
        memcpy(staging, src, count);
        r = flash_enc
            ? esp_rom_spiflash_write_encrypted(addr, staging, count)
            : esp_rom_spiflash_write(addr, staging, (int32_t)count);
        addr += count;
        src += count;
        len -= count;
    }
    mapped_page = UINT32_MAX;
    Cache_Invalidate_Addr(FLASH_WINDOW, FLASH_PAGE);
    memw();
    spin_unlock_irqrestore(&flash_lock, f);
    if (parked) smp_unpark_ap();
    return r == 0 ? 0 : -EIO;
}

IRAM_ATTR int flash_erase_sector(uint32_t addr)
{
    if (addr >= CONFIG_FLASH_SIZE || addr % FLASH_SECTOR_SIZE) return -EINVAL;
    if (cpu_id() != 0 && smp_online_count() > 1u) return -EBUSY;
    bool parked = false;
    if (cpu_id() == 0 && smp_online_count() > 1u) {
        if (smp_park_ap() < 0) return -EBUSY;
        parked = true;
    }
    uint32_t f = spin_lock_irqsave(&flash_lock);
    int r = esp_rom_spiflash_erase_sector(addr / FLASH_SECTOR_SIZE);
    mapped_page = UINT32_MAX;
    Cache_Invalidate_Addr(FLASH_WINDOW, FLASH_PAGE);
    memw();
    spin_unlock_irqrestore(&flash_lock, f);
    if (parked) smp_unpark_ap();
    return r == 0 ? 0 : -EIO;
}

int flash_erase_range(uint32_t addr, size_t len)
{
    if (!len) return 0;
    if (addr > CONFIG_FLASH_SIZE || len > CONFIG_FLASH_SIZE - addr || addr % FLASH_SECTOR_SIZE || len % FLASH_SECTOR_SIZE) return -EINVAL;
    uint32_t end = addr + (uint32_t)len;
    for (uint32_t a = ALIGN_DOWN(addr, FLASH_SECTOR_SIZE); a < end; a += FLASH_SECTOR_SIZE) {
        int r = flash_erase_sector(a);
        if (r < 0) return r;
    }
    return 0;
}
