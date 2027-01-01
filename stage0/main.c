/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

extern int esp_rom_spiflash_read(uint32_t addr, uint32_t *dst, int32_t len);
extern int esp_rom_spiflash_erase_sector(uint32_t sector_num);
extern int esp_rom_spiflash_write(uint32_t addr, const uint32_t *src, int32_t len);
extern int rtc_get_reset_reason(int cpu_no);
extern int ets_efuse_secure_boot_enabled(void);
extern int ets_efuse_cache_encryption_enabled(void);
extern uint32_t crc32_le(uint32_t crc, const uint8_t *buf, uint32_t len);
extern void software_reset(void);
extern int uart_tx_one_char(uint8_t c);
extern void ROM_Boot_Cache_Init(void);
extern void Cache_Enable_Default_ICache_Mode(void);
extern void Cache_Enable_ICache(uint32_t autoload);
extern void Cache_Invalidate_ICache_All(void);
extern void Cache_Enable_DCache(uint32_t autoload);
extern void Cache_Invalidate_DCache_All(void);
extern uint32_t Cache_Disable_ICache(void);
extern uint32_t Cache_Disable_DCache(void);
extern void uart_tx_flush(uint8_t uart_no);
extern int Cache_Ibus_MMU_Set(uint32_t type, uint32_t vaddr, uint32_t paddr,
                              uint32_t page_kib, uint32_t pages, uint32_t fixed);
extern int Cache_Dbus_MMU_Set(uint32_t type, uint32_t vaddr, uint32_t paddr,
                              uint32_t page_kib, uint32_t pages, uint32_t fixed);
extern uint32_t _sbss[];
extern uint32_t _ebss[];

#define KERNEL_ADDR   0x010000u
#define KERNEL_SIZE   0x0c0000u
#define DR_EXTMEM_MMU_DBUS 0x600c5000u
#define DCACHE_CTRL1    0x600c4004u
#define ICACHE_CTRL1    0x600c4064u
#define SHUT_BOTH       3u
#define SPI1_MISC       0x60002034u
#define SPI1_CS1_DIS    (1u << 1)
#define GPIO_IN_REG   0x6000403cu
#define SIGNATURE_SIZE 4096u
#define SB_SUCCESS 0x3a5a5aa5u
#define DROM 0x3c000000u
#define FLASH_PAGE 0x10000u
#define XIP_IRAM 0x42a00000u
#define XIP_DRAM 0x3cb00000u
#define XIP_WINDOW 0xc0000u

/* ABI of the Espressif ESP32-S3 ROM SHA context and eFuse trust list. */
struct rom_sha {
    bool start, in_hardware;
    uint32_t type, state[16];
    uint8_t buffer[128];
    uint32_t total_bits[4];
};
struct rom_trust {
    const void *digests[3];
    bool allow_key_revoke;
};
extern void ets_sha_enable(void);
extern void ets_sha_disable(void);
extern int ets_sha_init(struct rom_sha *ctx, uint32_t type);
extern int ets_sha_starts(struct rom_sha *ctx, uint16_t sha512_t);
extern void ets_sha_update(struct rom_sha *ctx, const uint8_t *buf, uint32_t len, bool update_ctx);
extern int ets_sha_finish(struct rom_sha *ctx, uint8_t *digest);
extern int ets_secure_boot_read_key_digests(struct rom_trust *keys);
extern uint32_t ets_secure_boot_verify_signature(const void *signature, const uint8_t *digest,
                                                 const struct rom_trust *keys, uint8_t *verified);

/* Kept outside the ROM boot stack. No BSS values are used before initialization. */
static uint32_t sig_sector[SIGNATURE_SIZE / sizeof(uint32_t)];

struct boot_info {
    uint32_t magic, kernel_addr, reset_reason, stage0_version, flags;
};

struct esp_image_header {
    uint8_t magic, segment_count, spi_mode, spi_speed_size;
    uint32_t entry_addr;
    uint8_t extended[16];
};

struct esp_seg_header {
    uint32_t load_addr, data_len;
};

struct mapped_segment {
    uint32_t virt, phys, pages;
};

struct slot_reader {
    uint32_t offset, limit;
    const volatile uint32_t *mapped;
    struct rom_sha *sha;
    struct mapped_segment xip[2];
};

void *memset(void *dst, int value, size_t len)
{
    volatile uint8_t *p = dst;
    for (size_t i = 0; i < len; i++) p[i] = (uint8_t)value;
    return dst;
}

static void puts0(const char *s)
{
    while (*s) {
        if (*s == '\n') uart_tx_one_char('\r');
        uart_tx_one_char((uint8_t)*s++);
    }
}

static void feed_rwdt(void)
{
    if (*(const volatile uint32_t *)(uintptr_t)0x60008098u & (1u << 31)) {
        *(volatile uint32_t *)(uintptr_t)0x600080b0u = 0x50d83aa1u;
        *(volatile uint32_t *)(uintptr_t)0x600080acu = (1u << 31);
        *(volatile uint32_t *)(uintptr_t)0x600080b0u = 0u;
    }
}

static int read_next(struct slot_reader *r, void *buf, uint32_t len)
{
    if ((len & 3u) || r->offset > r->limit || len > r->limit - r->offset) return -1;
    feed_rwdt();
    if (r->mapped) {
        uint32_t *dst = buf;
        for (uint32_t i = 0; i < len / 4u; i++) dst[i] = r->mapped[r->offset / 4u + i];
    } else if (esp_rom_spiflash_read(r->offset, buf, (int32_t)len) != 0) {
        return -1;
    }
    if (r->sha) ets_sha_update(r->sha, buf, len, true);
    r->offset += len;
    return 0;
}

static int image_load(struct slot_reader *r, uint32_t *entry_out)
{
    struct esp_image_header hdr;
    if (read_next(r, &hdr, sizeof(hdr)) || hdr.magic != 0xe9 || !hdr.segment_count ||
        hdr.segment_count > 16 || hdr.extended[15] > 1) return -1;

    struct esp_seg_header segments[16];
    uint8_t checksum = 0xef;
    bool entry_ok = false;
    for (unsigned i = 0; i < hdr.segment_count; i++) {
        struct esp_seg_header *seg = &segments[i];
        if (read_next(r, seg, sizeof(*seg))) return -1;
        uint32_t addr = seg->load_addr, len = seg->data_len;
        bool iram = addr >= 0x40378000u && addr < 0x40390000u && len <= 0x40390000u - addr;
        bool dram = addr >= 0x3fcb0000u && addr < 0x3fcd8000u && len <= 0x3fcd8000u - addr;
        bool rtc  = addr >= 0x50000000u && addr < 0x50001fc0u && len <= 0x50001fc0u - addr;
        bool irom = addr >= XIP_IRAM && addr - XIP_IRAM < XIP_WINDOW && len <= XIP_WINDOW - (addr - XIP_IRAM);
        bool drom = addr >= XIP_DRAM && addr - XIP_DRAM < XIP_WINDOW && len <= XIP_WINDOW - (addr - XIP_DRAM);
        bool padding = addr == 0;
        /* esptool --secure-pad-v2 may emit a zero-length padding segment.
           Only address-zero padding is allowed to be empty. */
        if ((!len && !padding) || ((addr | len) & 3u) || (!iram && !dram && !rtc && !irom && !drom && !padding)) return -1;
        if (padding && len > FLASH_PAGE) return -1;
        if (irom || drom) {
            uint32_t mask = FLASH_PAGE - 1u;
            struct mapped_segment *map = &r->xip[drom ? 1 : 0];
            if (map->pages || ((r->offset ^ addr) & mask)) return -1;
            map->virt = addr & ~mask;
            map->phys = r->offset & ~mask;
            map->pages = ((addr & mask) + len + mask) / FLASH_PAGE;
        }
        for (unsigned j = 0; j < i; j++)
            if (addr && segments[j].load_addr && addr < segments[j].load_addr + segments[j].data_len &&
                segments[j].load_addr < addr + len) return -1;
        if (iram && hdr.entry_addr >= addr && hdr.entry_addr - addr < len) entry_ok = true;

        /* RAM is populated from the authenticated byte stream. XIP is mapped
           read-only after the same stream and its signature have been checked. */
        uint32_t scratch[64];
        volatile uint32_t *dst = (volatile uint32_t *)(uintptr_t)addr;
        while (len) {
            /* read_next feeds the RTC watchdog once per chunk. */
            uint32_t step = len > sizeof(scratch) ? sizeof(scratch) : len;
            if (read_next(r, scratch, step)) return -1;
            for (unsigned j = 0; j < step; j++) checksum ^= ((uint8_t *)scratch)[j];
            if (padding) {
                for (unsigned j = 0; j < step / 4u; j++) if (scratch[j]) return -1;
            } else if (iram || dram || rtc) {
                for (unsigned j = 0; j < step / 4u; j++) *dst++ = scratch[j];
            }
            len -= step;
        }
    }

    uint32_t trailer[8];
    uint32_t pad = 16u - (r->offset & 15u);
    if (!entry_ok || read_next(r, trailer, pad) || ((uint8_t *)trailer)[pad - 1] != checksum)
        return -1;
    if (hdr.extended[15] && read_next(r, trailer, sizeof(trailer))) return -1;
    *entry_out = hdr.entry_addr;
    return 0;
}

/* Keep the bus gates independent of the reset/ROM cache configuration.
   The initial decrypted window is read only by CPU0. */
static inline void open_bus(uint32_t reg, uint32_t mask)
{
    *(volatile uint32_t *)(uintptr_t)reg &= ~mask;
    __asm__ volatile("memw" ::: "memory");
}

static int map_xip(const struct slot_reader *r)
{
    const struct mapped_segment *code = &r->xip[0], *data = &r->xip[1];
    if (!code->pages && !data->pages) return 0;
    if (!r->mapped) ROM_Boot_Cache_Init();
    uint32_t ic_auto = Cache_Disable_ICache();
    uint32_t dc_auto = Cache_Disable_DCache();
    Cache_Enable_Default_ICache_Mode();
    if (r->mapped) {
        for (uint32_t i = 0; i < 0x0du; i++)
            *(volatile uint32_t *)(uintptr_t)(DR_EXTMEM_MMU_DBUS + i * 4u) = (1u << 14);
    }
    bool data_ok = !data->pages || Cache_Dbus_MMU_Set(0, data->virt, data->phys, 64, data->pages, 0) == 0;
    bool code_ok = data_ok && (!code->pages || Cache_Ibus_MMU_Set(0, code->virt, code->phys, 64, code->pages, 0) == 0);
    bool retry_ok = true;
    if (!code_ok) {
        /* A failed ROM call can leave partial mappings; clear both ranges. */
        for (unsigned k = 0; k < 2; ++k) {
            const struct mapped_segment *m = &r->xip[k];
            if (!m->pages) continue;
            uint32_t start = (m->virt - (k ? DROM : 0x42000000u)) / FLASH_PAGE;
            for (uint32_t i = 0; i < m->pages; ++i)
                *(volatile uint32_t *)(uintptr_t)(DR_EXTMEM_MMU_DBUS + (start + i) * 4u) = (1u << 14);
        }
        if (r->mapped) retry_ok = Cache_Dbus_MMU_Set(0, DROM, 0, 64, 0x0d, 0) == 0;
    }
    Cache_Invalidate_ICache_All();
    Cache_Invalidate_DCache_All();
    if (code_ok && code->pages) open_bus(ICACHE_CTRL1, SHUT_BOTH);
    if (code_ok && data->pages) open_bus(DCACHE_CTRL1, SHUT_BOTH);
    if (!code_ok && r->mapped && retry_ok) open_bus(DCACHE_CTRL1, 1u);
    Cache_Enable_ICache(ic_auto);
    Cache_Enable_DCache(dc_auto);
    __asm__ volatile("memw; isync" ::: "memory");
    if (!retry_ok) {
        puts0("stage0: slot window restore failed\n");
        uart_tx_flush(0);
        software_reset();
        for (;;) { }
    }
    if (!code_ok) puts0("stage0: XIP mapping failed\n");
    return code_ok ? 0 : -1;
}

static int load_slot(uint32_t addr, bool encrypted, bool secure, uint32_t *entry_out)
{
    struct slot_reader r = { .offset = addr, .limit = addr + KERNEL_SIZE - (secure ? SIGNATURE_SIZE : 0) };
    if (encrypted) r.mapped = (const volatile uint32_t *)(uintptr_t)DROM;
    if (!secure) {
        if (image_load(&r, entry_out)) return -1;
        return map_xip(&r);
    }

    struct rom_trust keys = {0};
    if (ets_secure_boot_read_key_digests(&keys) != 0) {
        puts0("stage0: cannot read trust list\n");
        return -1;
    }
    keys.allow_key_revoke = false;
    struct rom_sha sha;
    uint8_t digest[32] __attribute__((aligned(4)));
    uint8_t verified[32] __attribute__((aligned(4)));
    r.sha = &sha;
    ets_sha_enable();
    int status = -1;
    const char *error = "stage0: SHA init failed\n";
    if (ets_sha_init(&sha, 2) || ets_sha_starts(&sha, 0)) goto done;
    error = "stage0: image load failed\n";
    if (image_load(&r, entry_out)) goto done;
    error = "stage0: signed image extent/read failed\n";
    uint32_t signature = (r.offset + SIGNATURE_SIZE - 1) & ~(SIGNATURE_SIZE - 1);
    if (signature > r.limit) goto done;
    uint32_t scratch[64];
    while (r.offset < signature) {
        uint32_t rem = signature - r.offset;
        if (read_next(&r, scratch, rem > sizeof(scratch) ? sizeof(scratch) : rem)) goto done;
    }
    if (ets_sha_finish(&sha, digest)) goto done;
    r.sha = NULL;
    r.limit += SIGNATURE_SIZE;
    if (read_next(&r, sig_sector, sizeof(sig_sector))) goto done;
    feed_rwdt();
    error = "stage0: signature or digest rejected\n";
    if (ets_secure_boot_verify_signature(sig_sector, digest, &keys, verified) != SB_SUCCESS) goto done;
    unsigned mismatch = 0;
    for (unsigned i = 0; i < sizeof(digest); i++) mismatch |= verified[i] ^ digest[i];
    if (mismatch == 0) status = 0;
done:
    ets_sha_disable();
    feed_rwdt();
    if (status) {
        puts0(error);
        return status;
    }
    puts0("stage0: signature verified\n");
    return map_xip(&r);
}

__attribute__((section(".entry.text")))
void stage0_entry(void)
{
    for (uint32_t *p = _sbss; p < _ebss; p++) *p = 0;
    /* Flash and PSRAM share SPI1. Select only flash for ROM flash reads. */
    *(volatile uint32_t *)(uintptr_t)SPI1_MISC |= SPI1_CS1_DIS;
    __asm__ volatile("memw" ::: "memory");
    const bool secure = ets_efuse_secure_boot_enabled() != 0;
    const bool encrypted = ets_efuse_cache_encryption_enabled() != 0;
    *(volatile uint32_t *)(uintptr_t)0x60009004u |= (1u << 9) | (1u << 8); /* IO_MUX_GPIO0 FUN_IE | FUN_WPU */
    for (volatile unsigned settle = 0; settle < 4000u; settle++) { }
    const bool gpio0_high = ((*(const volatile uint32_t *)(uintptr_t)GPIO_IN_REG) & 1u) != 0u;
    puts0(secure ? "dyad stage0 secure boot\n" : "dyad stage0 (Secure Boot eFuse not enabled)\n");
    if (encrypted) {
        ROM_Boot_Cache_Init();
        uint32_t dc_auto = Cache_Disable_DCache();
        int mr = Cache_Dbus_MMU_Set(0, DROM, 0, 64, 0x0d, 0);
        Cache_Invalidate_DCache_All();
        if (mr == 0) open_bus(DCACHE_CTRL1, 1u);
        Cache_Enable_DCache(dc_auto);
        __asm__ volatile("memw; isync" ::: "memory");
        if (mr != 0) {
            puts0("stage0: cannot map encrypted kernel partition\n");
            uart_tx_flush(0);
            for (;;) { }
        }
    }

    uint32_t entry = 0;
    if (load_slot(KERNEL_ADDR, encrypted, secure, &entry) != 0) {
        puts0("stage0: no valid kernel image\n");
        uart_tx_flush(0);
        software_reset();
        for (;;) { }
    }
    const bool safe_mode = gpio0_high && (((*(const volatile uint32_t *)(uintptr_t)GPIO_IN_REG) & 1u) == 0u);
    if (safe_mode) puts0("stage0: GPIO0 safe mode\n");
    volatile struct boot_info *bi = (volatile struct boot_info *)(uintptr_t)0x50001fe0u;
    bi->magic = 0x44594131u;
    bi->kernel_addr = KERNEL_ADDR;
    bi->reset_reason = (uint32_t)rtc_get_reset_reason(0);
    bi->stage0_version = 19u;
    bi->flags = (secure ? 1u : 0u) | (encrypted ? 2u : 0u) | (safe_mode ? 16u : 0u);
    puts0("stage0: enter kernel\n");
    uart_tx_flush(0);
    feed_rwdt();
    __asm__ volatile("memw; isync; jx %0" :: "r"(entry) : "memory");
    for (;;) { }
}
