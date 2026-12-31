/* SPDX-License-Identifier: GPL-3.0-or-later */
/* In-field single-partition kernel and stage0 updater,
 * plus eFuse-anchored Secure Boot V2 verification helper shared with elf.c. */
#include <dyad/kernel.h>
#include <dyad/flash.h>
#include <dyad/vfs.h>
#include <dyad/mm.h>
#include <dyad/sync.h>
#include <dyad/power.h>
#include "../arch/xtensa/regs.h"

extern int sha256_digest(const void *buf, size_t size, uint8_t digest[32]);

#ifndef HOST_TEST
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
extern uint32_t ets_secure_boot_verify_signature(const void *sig_block, const uint8_t *sha256,
                                                 const struct rom_trust *keys, uint8_t *verified_digest);
extern unsigned smp_online_count(void);
extern void wdt_feed(void);
extern int uart_tx_one_char(uint8_t c);
extern void uart_tx_flush(uint8_t uart_no);
extern void Cache_Invalidate_ICache_All(void);
extern void Cache_Invalidate_DCache_All(void);
#define SB_SUCCESS 0x3a5a5aa5u
#define SB_SIG_SECTOR 4096u

static bool sb_verify_rom(const void *data, size_t len, const void *sig_sector,
                          const struct rom_trust *keys, const char *tag, void *scratch)
{
    uint8_t digest[32] __aligned(4);
    uint8_t verified[32] __aligned(4);
    struct rom_sha sha;
    memset(&sha, 0, sizeof(sha));
    bool ok = false;

    uint32_t flags = spin_lock_irqsave(&crypto_hw_lock);
    ets_sha_enable();
    if (ets_sha_init(&sha, 2) == 0 && ets_sha_starts(&sha, 0) == 0) {
        const uint8_t *p = (const uint8_t *)data;
        size_t rem = len;
        while (rem > 0) {
            uint32_t chunk = (rem > 4096u) ? 4096u : (uint32_t)rem;
            if (scratch) memcpy(scratch, p, chunk);
            ets_sha_update(&sha, scratch ? scratch : p, chunk, true);
            p += chunk;
            rem -= chunk;
        }
        if (ets_sha_finish(&sha, digest) == 0) {
            uint32_t rc = ets_secure_boot_verify_signature(sig_sector, digest, keys, verified);
            if (rc == SB_SUCCESS) {
                unsigned diff = 0;
                for (size_t i = 0; i < sizeof(digest); i++) diff |= verified[i] ^ digest[i];
                ok = (diff == 0);
            }
            ets_sha_disable();
            spin_unlock_irqrestore(&crypto_hw_lock, flags);
            if (!ok) {
                const uint8_t *sd = (const uint8_t *)sig_sector + 4;
                klog_err("sb", "%s verify fail rc=%x len=%u calc=%02x%02x%02x%02x sig=%02x%02x%02x%02x",
                       tag, (unsigned)rc, (unsigned)len,
                       digest[0], digest[1], digest[2], digest[3],
                       sd[0], sd[1], sd[2], sd[3]);
            }
            return ok;
        }
    }
    ets_sha_disable();
    spin_unlock_irqrestore(&crypto_hw_lock, flags);
    return ok;
}

IRAM_ATTR bool sb_verify_with_efuse(const void *data, size_t len, const void *sig_sector)
{
    struct rom_trust keys;
    memset(&keys, 0, sizeof(keys));
    if (ets_secure_boot_read_key_digests(&keys) != 0) return false;
    keys.allow_key_revoke = false;
    return sb_verify_rom(data, len, sig_sector, &keys, "efuse", NULL);
}

IRAM_ATTR bool sb_verify_with_digest(const void *data, size_t len, const void *sig_sector, const uint8_t key_digest[32], void *scratch)
{
    struct rom_trust keys;
    memset(&keys, 0, sizeof(keys));
    keys.digests[0] = key_digest;
    keys.allow_key_revoke = false;
    return sb_verify_rom(data, len, sig_sector, &keys, "app", scratch);
}

static bool esp_image_header_ok(const uint8_t *buf, size_t len)
{
    if (len < 32u || buf[0] != 0xe9u) return false;
    uint8_t segs = buf[1];
    return segs >= 1u && segs <= 16u;
}

static bool kernel_image_ok(const uint8_t *buf, size_t len, bool secure)
{
    if (!esp_image_header_ok(buf, len) || buf[23] > 1u) return false;
    if (secure) {
        if (len <= SB_SIG_SECTOR || len % SB_SIG_SECTOR) return false;
        len -= SB_SIG_SECTOR;
    }
    uint32_t entry;
    memcpy(&entry, buf + 4, sizeof(entry));
    bool entry_ok = false;
    uint8_t checksum = 0xef;
    size_t off = 24;
    uint32_t start[16], end[16];
    unsigned xip = 0;
    for (unsigned i = 0; i < buf[1]; i++) {
        uint32_t addr, size;
        if (len - off < 8) return false;
        memcpy(&addr, buf + off, sizeof(addr));
        memcpy(&size, buf + off + 4, sizeof(size));
        off += 8;
        if ((addr | size) & 3u || size > len - off || (!size && addr)) return false;
        if (addr != 0) {
            uint32_t limit;
            unsigned bus = 0;
            if (addr >= 0x40378000u && addr < 0x40390000u) {
                limit = 0x40390000u;
                if (entry >= addr && entry - addr < size) entry_ok = true;
            } else if (addr >= 0x3fcb0000u && addr < 0x3fcd8000u) {
                limit = 0x3fcd8000u;
            } else if (addr >= 0x50000000u && addr < 0x50001fc0u) {
                limit = 0x50001fc0u;
            } else if (addr >= 0x42a00000u && addr < 0x42ac0000u) {
                limit = 0x42ac0000u;
                bus = 1;
            } else if (addr >= 0x3cb00000u && addr < 0x3cbc0000u) {
                limit = 0x3cbc0000u;
                bus = 2;
            } else {
                return false;
            }
            if (size > limit - addr || (bus && ((xip & bus) ||
                ((addr ^ (CONFIG_KERNEL_ADDR + off)) & 0xffffu)))) return false;
            xip |= bus;
            for (unsigned j = 0; j < i; j++)
                if (start[j] && addr < end[j] && start[j] < addr + size) return false;
        } else if (size > 0x10000u) {
            return false;
        }
        start[i] = addr;
        end[i] = addr + size;
        for (size_t k = 0; k < size; k++) {
            if (!addr && buf[off + k] != 0) return false;
            checksum ^= buf[off + k];
        }
        off += size;
    }
    size_t trailer = 16u - (off & 15u);
    if (!entry_ok || trailer > len - off || buf[off + trailer - 1] != checksum) return false;
    off += trailer;
    if (buf[23]) {
        if (len - off < 32) return false;
        off += 32;
    }
    return !secure || ALIGN_UP(off, SB_SIG_SECTOR) == len;
}

static int read_file_all(const char *path, uint8_t **out_buf, size_t *out_len, size_t max_len)
{
    struct dyad_stat st;
    int r = vfs_stat(path, &st);
    if (r < 0) return r;
    if (st.st_size < 32u || st.st_size > max_len) return -EFBIG;
    size_t sz = (size_t)st.st_size;
    uint8_t *buf = kmalloc(sz, MEM_PSRAM | MEM_KERNEL);
    if (!buf) buf = kmalloc(sz, MEM_INTERNAL | MEM_KERNEL);
    if (!buf) return -ENOMEM;
    int fd = vfs_open(path, DYAD_O_RDONLY, 0);
    if (fd < 0) { kfree(buf); return fd; }
    size_t got = 0;
    while (got < sz) {
        ssize_t n = vfs_read(fd, buf + got, sz - got);
        if (n <= 0) { r = n < 0 ? (int)n : -EIO; break; }
        got += (size_t)n;
    }
    vfs_close(fd);
    if (r < 0 || got != sz) { kfree(buf); return r < 0 ? r : -EIO; }
    *out_buf = buf;
    *out_len = sz;
    return 0;
}

static int write_and_verify_flash(uint32_t base, const uint8_t *buf, size_t len)
{
    uint8_t expected[32], actual[32];
    if (sha256_digest(buf, len, expected) < 0) return -EIO;
    uint8_t *sec = kmalloc(FLASH_SECTOR_SIZE, MEM_INTERNAL | MEM_KERNEL);
    if (!sec) return -ENOMEM;
    for (size_t off = 0; off < len; off += FLASH_SECTOR_SIZE) {
        size_t chunk = MIN((size_t)FLASH_SECTOR_SIZE, len - off);
        memset(sec, 0xff, FLASH_SECTOR_SIZE);
        memcpy(sec, buf + off, chunk);
        int r = flash_erase_sector(base + (uint32_t)off);
        if (r < 0) { kfree(sec); return r; }
        r = flash_write(base + (uint32_t)off, sec, FLASH_SECTOR_SIZE);
        if (r < 0) { kfree(sec); return r; }
    }
    kfree(sec);
    uint8_t *rb = kmalloc(len, MEM_PSRAM | MEM_KERNEL);
    if (!rb) rb = kmalloc(len, MEM_INTERNAL | MEM_KERNEL);
    if (!rb) return -ENOMEM;
    int r = flash_read(base, rb, len);
    if (r < 0) { kfree(rb); return r; }
    r = sha256_digest(rb, len, actual);
    kfree(rb);
    if (r < 0 || memcmp(expected, actual, 32u) != 0) return -EIO;
    return 0;
}

/* The old kernel's XIP mappings become unusable after the first erase.
 * Keep both cores out of XIP until reset, including on write/readback failure. */
static DRAM_ATTR char kernel_update_done[] = "update: kernel verified; rebooting\r\n";
static DRAM_ATTR char kernel_update_failed[] = "update: kernel write or verification failed; rebooting\r\n";

static IRAM_ATTR int replace_kernel(const uint8_t *image, size_t len, uint8_t *sector)
{
    uint32_t irq = arch_irq_save();
    if (cpu_id() != 0 || (smp_online_count() > 1 && smp_park_ap() < 0)) {
        arch_irq_restore(irq);
        return -EBUSY;
    }
    bool ok = true;
    for (size_t off = 0; off < len; off += FLASH_SECTOR_SIZE) {
        size_t n = MIN(len - off, (size_t)FLASH_SECTOR_SIZE);
        uint32_t addr = CONFIG_KERNEL_ADDR + (uint32_t)off;
        memcpy(sector, image + off, n);
        memset(sector + n, 0xff, FLASH_SECTOR_SIZE - n);
        wdt_feed();
        if (flash_erase_sector(addr) < 0 ||
            flash_write(addr, sector, FLASH_SECTOR_SIZE) < 0 ||
            flash_read(addr, sector, n) < 0 ||
            memcmp(sector, image + off, n) != 0) {
            ok = false;
            break;
        }
    }
    const char *msg = ok ? kernel_update_done : kernel_update_failed;
    while (*msg) uart_tx_one_char((uint8_t)*msg++);
    uart_tx_flush(0);
    smp_stop_parked_ap();
    Cache_Invalidate_ICache_All();
    Cache_Invalidate_DCache_All();
    REG_SET_BIT(RTC_CNTL_OPTIONS0_REG, BIT(31)); /* SW_SYS_RST, both cores */
    memw();
    for (;;) arch_cpu_relax();
}

int update_kernel_from_file(const char *path, bool confirmed)
{
    if (!path || !path[0]) return -EINVAL;
    if (!confirmed) return -EACCES;
    uint8_t *buf = NULL;
    size_t len = 0;
    int r = read_file_all(path, &buf, &len, CONFIG_KERNEL_SIZE);
    if (r < 0) return r;
    bool secure = flash_secure_boot_enabled();
    if (!kernel_image_ok(buf, len, secure)) { kfree(buf); return -ENOEXEC; }
    if (secure) {
        if (!sb_verify_with_efuse(buf, len - SB_SIG_SECTOR, buf + len - SB_SIG_SECTOR)) {
            klog_err("update", "kernel signature verification failed");
            kfree(buf);
            return -EACCES;
        }
    }
    uint8_t *sector = kmalloc(FLASH_SECTOR_SIZE, MEM_INTERNAL | MEM_KERNEL);
    if (!sector) { kfree(buf); return -ENOMEM; }
    klog_notice("update", "writing kernel (%u B) to 0x%06x and rebooting",
                (unsigned)len, (unsigned)CONFIG_KERNEL_ADDR);
    r = replace_kernel(buf, len, sector);
    kfree(sector);
    kfree(buf);
    return r;
}

int update_stage0_from_file(const char *path, bool confirmed)
{
    if (!path || !path[0]) return -EINVAL;
    if (!confirmed) return -EACCES;
    if (flash_is_encrypted()) {
        klog_warn("update", "encrypted flash: use download mode for stage0 updates");
        return -EOPNOTSUPP;
    }
    uint8_t *buf = NULL;
    size_t len = 0;
    int r = read_file_all(path, &buf, &len, CONFIG_STAGE0_MAX_SIZE);
    if (r < 0) return r;
    if (!esp_image_header_ok(buf, len)) { kfree(buf); return -ENOEXEC; }
    if (flash_secure_boot_enabled()) {
        if (len <= SB_SIG_SECTOR || (len % SB_SIG_SECTOR) != 0 ||
            !sb_verify_with_efuse(buf, len - SB_SIG_SECTOR, buf + len - SB_SIG_SECTOR)) {
            klog_err("update", "stage0 signature verification failed");
            kfree(buf);
            return -EACCES;
        }
    }
    klog_notice("update", "writing stage0 (%u B) to 0x%06x", (unsigned)len, (unsigned)CONFIG_STAGE0_ADDR);
    r = write_and_verify_flash(CONFIG_STAGE0_ADDR, buf, len);
    kfree(buf);
    if (r < 0) {
        klog_err("update", "stage0 flash/verify failed (%d)", r);
        return r;
    }
    klog_notice("update", "stage0 updated and verified; reboot to apply");
    return 0;
}
#endif
