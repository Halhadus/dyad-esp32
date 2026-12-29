/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <dyad/kernel.h>
#include <dyad/dev.h>
#include <dyad/block.h>
#include <dyad/power.h>
#include <dyad/time.h>
#include <dyad/sync.h>
#include <dyad/sched.h>
#include <uapi/dyad/ioctl.h>
#include "../arch/xtensa/regs.h"

/* IDMAC descriptor (Synopsys DesignWare SDMMC internal DMA) */
struct idmac_desc {
    uint32_t des0; /* owner=BIT(31), fs=BIT(3), ls=BIT(2), ch=BIT(4), dic=BIT(1) */
    uint32_t des1; /* buf1 size [12:0] */
    uint32_t des2; /* buf1 addr */
    uint32_t des3; /* next desc addr */
} __aligned(4);

static struct idmac_desc sd_descs[8] __aligned(16) DRAM_ATTR;
static struct dyad_sdmmc_info sd_info = { .block_size = 512u };
static bool sd_use_dma = false;
static bool sd_blk_registered = false;
static struct mutex sd_lock;

static int sdmmc_send_cmd(uint32_t cmd_idx, uint32_t flags, uint32_t arg, uint32_t resp[4], uint32_t *rint_out)
{
    REG_WRITE(SDMMC_RINTSTS_REG, 0xffffffffu);
    REG_WRITE(SDMMC_CMDARG_REG, arg);
    REG_WRITE(SDMMC_CMD_REG, (cmd_idx & 0x3fu) | flags | BIT(31)); /* START_CMD */
    uint32_t spins = 200000u;
    while ((REG_READ(SDMMC_CMD_REG) & BIT(31)) && --spins) { }
    if (!spins) return -ETIMEDOUT;
    spins = 200000u;
    while (!(REG_READ(SDMMC_RINTSTS_REG) & (BIT(2) | BIT(8) | BIT(1) | BIT(6))) && --spins) { }
    uint32_t rint = REG_READ(SDMMC_RINTSTS_REG);
    if (rint_out) *rint_out = rint;
    if (resp) {
        resp[0] = REG_READ(SDMMC_RESP0_REG);
        resp[1] = REG_READ(SDMMC_RESP1_REG);
        resp[2] = REG_READ(SDMMC_RESP2_REG);
        resp[3] = REG_READ(SDMMC_RESP3_REG);
    }
    if (!spins || (rint & (BIT(8) | BIT(1) | BIT(6)))) return -EIO;
    return 0;
}

extern void cache_sync_range(void *addr, size_t len, int flags);

#define SD_CACHE_WB_D  1
#define SD_CACHE_INV_D 4
#define SD_DESC_BYTES 1024u
#define SD_DATA_ERRORS (BIT(7) | BIT(9) | BIT(10) | BIT(11) | BIT(13) | BIT(15))
#define SD_IDMAC_ERRORS (BIT(2) | BIT(4) | BIT(5))

static int sdmmc_data_xfer(bool write, uint32_t lba, uint32_t count, void *buf)
{
    if (!buf || !count) return -EINVAL;
    if ((uint64_t)count * 512u > UINT32_MAX) return -EOVERFLOW;
    size_t bytes = (size_t)count * 512u;
    mutex_lock(&sd_lock);
    uintptr_t addr = (uintptr_t)buf;
    bool using_dma = sd_use_dma && bytes <= ARRAY_SIZE(sd_descs) * SD_DESC_BYTES &&
                     (addr & 3u) == 0 && addr >= S3_DMA_DRAM_LOW && addr < S3_DMA_DRAM_HIGH &&
                     bytes <= S3_DMA_DRAM_HIGH - addr;
    uint32_t arg = (sd_info.card_type == 1u) ? (lba * 512u) : lba;
    pm_runtime_get(DYAD_PM_SDMMC);
    REG_WRITE(SDMMC_BLKSIZ_REG, 512u);
    REG_WRITE(SDMMC_BYTCNT_REG, (uint32_t)bytes);
    if (using_dma) {
        size_t descriptors = (bytes + SD_DESC_BYTES - 1u) / SD_DESC_BYTES;
        for (size_t i = 0; i < descriptors; i++) {
            size_t off = i * SD_DESC_BYTES;
            bool last = i + 1u == descriptors;
            sd_descs[i].des0 = BIT(31) | BIT(4) | (i == 0 ? BIT(3) : 0u) | (last ? BIT(2) : 0u);
            sd_descs[i].des1 = (uint32_t)MIN(bytes - off, SD_DESC_BYTES);
            sd_descs[i].des2 = (uint32_t)((uintptr_t)buf + off);
            sd_descs[i].des3 = last ? 0u : (uint32_t)(uintptr_t)&sd_descs[i + 1];
        }
        cache_sync_range(sd_descs, descriptors * sizeof(sd_descs[0]), SD_CACHE_WB_D);
        cache_sync_range(buf, bytes, write ? SD_CACHE_WB_D : (SD_CACHE_WB_D | SD_CACHE_INV_D));
        REG_WRITE(SDMMC_IDSTS_REG, 0xffffffffu);
        REG_WRITE(SDMMC_DBADDR_REG, (uint32_t)(uintptr_t)&sd_descs[0]);
        REG_SET_BIT(SDMMC_BMOD_REG, BIT(7) | BIT(1)); /* IDMAC EN | FB */
        REG_SET_BIT(SDMMC_CTRL_REG, BIT(25));          /* USE_INTERNAL_DMAC */
    } else {
        REG_CLR_BIT(SDMMC_BMOD_REG, BIT(7));
        REG_CLR_BIT(SDMMC_CTRL_REG, BIT(25));
    }
    uint32_t cmd = write ? (count > 1 ? 25u : 24u) : (count > 1 ? 18u : 17u);
    uint32_t flags = BIT(6) | BIT(9) | (write ? BIT(10) : 0u) | (count > 1 ? BIT(12) : 0u); /* SEND_AUTO_STOP */
    uint32_t resp[4], rint = 0;
    int r = sdmmc_send_cmd(cmd, flags, arg, resp, &rint);
    if (r == 0 && using_dma) {
        uint32_t spins = 500000u;
        uint32_t done = write ? BIT(0) : BIT(1); /* IDMAC transmit or receive complete */
        for (; spins; spins--) {
            uint32_t raw = REG_READ(SDMMC_RINTSTS_REG);
            uint32_t idsts = REG_READ(SDMMC_IDSTS_REG);
            if ((raw & SD_DATA_ERRORS) || (idsts & SD_IDMAC_ERRORS)) { r = -EIO; break; }
            if ((raw & BIT(3)) && (idsts & done)) break;
        }
        if (!spins) r = -ETIMEDOUT;
    } else if (r == 0) {
        uint8_t *data = buf;
        size_t words = bytes / 4u;
        size_t i = 0;
        uint32_t spins = 500000u;
        while (i < words && --spins) {
            uint32_t rsts = REG_READ(SDMMC_RINTSTS_REG);
            if (rsts & SD_DATA_ERRORS) { r = -EIO; break; }
            if (write && (rsts & BIT(4))) { /* TXDR */
                uint32_t word;
                memcpy(&word, data + i++ * sizeof(word), sizeof(word));
                REG_WRITE(SDMMC_DATA_REG, word);
                REG_WRITE(SDMMC_RINTSTS_REG, BIT(4));
            } else if (!write && (rsts & BIT(5))) { /* RXDR */
                uint32_t word = REG_READ(SDMMC_DATA_REG);
                memcpy(data + i++ * sizeof(word), &word, sizeof(word));
                REG_WRITE(SDMMC_RINTSTS_REG, BIT(5));
            }
        }
        if (r == 0 && i < words) r = -ETIMEDOUT;
        if (r == 0) {
            spins = 200000u;
            uint32_t raw;
            do { raw = REG_READ(SDMMC_RINTSTS_REG); }
            while (!(raw & (BIT(3) | SD_DATA_ERRORS)) && --spins);
            if (raw & SD_DATA_ERRORS) r = -EIO;
            else if (!spins) r = -ETIMEDOUT;
        }
    }
    if (using_dma) {
        REG_CLR_BIT(SDMMC_CTRL_REG, BIT(25));
        REG_CLR_BIT(SDMMC_BMOD_REG, BIT(7) | BIT(1));
        if (r < 0) {
            REG_SET_BIT(SDMMC_CTRL_REG, BIT(1) | BIT(2)); /* FIFO and DMA reset */
            uint32_t spins = 100000u;
            while ((REG_READ(SDMMC_CTRL_REG) & (BIT(1) | BIT(2))) && --spins) { }
        }
        REG_WRITE(SDMMC_IDSTS_REG, 0xffffffffu);
        if (!write) cache_sync_range(buf, bytes, SD_CACHE_INV_D);
    }
    pm_runtime_put(DYAD_PM_SDMMC);
    mutex_unlock(&sd_lock);
    return r;
}

static int sdmmc_blk_read(void *priv, uint32_t lba, uint32_t count, void *buf)
{
    (void)priv;
    return sdmmc_data_xfer(false, lba, count, buf);
}

static int sdmmc_blk_write(void *priv, uint32_t lba, uint32_t count, const void *buf)
{
    (void)priv;
    return sdmmc_data_xfer(true, lba, count, (void *)buf);
}

static int sdmmc_blk_sync(void *priv) { (void)priv; return 0; }

static const struct blk_ops sd_blk_ops = {
    .read_blocks = sdmmc_blk_read,
    .write_blocks = sdmmc_blk_write,
    .sync = sdmmc_blk_sync,
};

static int sdmmc_update_clk(void)
{
    REG_WRITE(SDMMC_CMD_REG, BIT(31) | BIT(21) | BIT(13)); /* START | UPDATE_CLK_REGS_ONLY | WAIT_PRVDATA */
    uint32_t spins = 100000u;
    while ((REG_READ(SDMMC_CMD_REG) & BIT(31)) && --spins) { }
    return spins ? 0 : -ETIMEDOUT;
}

static int sdmmc_card_init(struct dyad_sdmmc_info *out)
{
    mutex_lock(&sd_lock);
    pm_runtime_get(DYAD_PM_SDMMC);
    REG_SET_BIT(SYSTEM_PERIP_CLK_EN1_REG, SYSTEM_CLK_EN_SDIO_HOST);
    REG_CLR_BIT(SYSTEM_PERIP_RST_EN1_REG, SYSTEM_CLK_EN_SDIO_HOST);
    REG_WRITE(SDMMC_PWREN_REG, 1u);
    REG_WRITE(SDMMC_CTRL_REG, BIT(0) | BIT(1) | BIT(2));
    uint32_t rst_spins = 100000u;
    while ((REG_READ(SDMMC_CTRL_REG) & (BIT(0) | BIT(1) | BIT(2))) && --rst_spins) { }
    if (!rst_spins) {
        pm_runtime_put(DYAD_PM_SDMMC);
        mutex_unlock(&sd_lock);
        return -ETIMEDOUT;
    }
    udelay(100);
    sd_info.inserted = (REG_READ(SDMMC_CDETECT_REG) & 1u) == 0u ? 1u : 0u;
    if (!sd_info.inserted) {
        pm_runtime_put(DYAD_PM_SDMMC);
        if (out) *out = sd_info;
        mutex_unlock(&sd_lock);
        return -ENODEV;
    }
    uint32_t resp[4] = {0}, rint = 0;
    (void)sdmmc_send_cmd(0u, BIT(15), 0u, resp, &rint);               /* CMD0 GO_IDLE */
    int r8 = sdmmc_send_cmd(8u, BIT(6), 0x1aau, resp, &rint);          /* CMD8 SEND_IF_COND */
    bool sdhc = (r8 == 0 && (resp[0] & 0xffu) == 0xaau);
    sd_info.card_type = sdhc ? 2u : 1u;                                /* 1=SDSC, 2=SDHC */
    bool card_ready = false;
    ktime_t deadline = ktime_get_us() + 1000000;
    do {
        if (sdmmc_send_cmd(55u, BIT(6), 0u, resp, &rint) == 0) {
            if (sdmmc_send_cmd(41u, BIT(6), sdhc ? 0x40ff8000u : 0x00ff8000u, resp, &rint) == 0 &&
                (resp[0] & BIT(31))) {
                card_ready = true;
                break;
            }
        }
        sched_sleep_us(1000);
    } while (ktime_get_us() < deadline);
    if (!card_ready) {
        pm_runtime_put(DYAD_PM_SDMMC);
        mutex_unlock(&sd_lock);
        return -ETIMEDOUT;
    }
    (void)sdmmc_send_cmd(2u, BIT(6) | BIT(7), 0u, resp, &rint);        /* CMD2 ALL_SEND_CID */
    if (sdmmc_send_cmd(3u, BIT(6), 0u, resp, &rint) == 0)              /* CMD3 SEND_RCA */
        sd_info.rca = resp[0] >> 16;
    /* CMD9 SEND_CSD: parse capacity for both CSD v2 (SDHC/SDXC) and CSD v1 (SDSC). */
    if (sdmmc_send_cmd(9u, BIT(6) | BIT(7), sd_info.rca << 16, resp, &rint) == 0) {
        uint32_t csd_ver = (resp[3] >> 30) & 3u;
        if (csd_ver == 1u) {
            uint32_t c_size = ((resp[2] & 0x3fu) << 16) | (resp[1] >> 16);
            sd_info.capacity_blocks = (c_size + 1u) * 1024u;
        } else {
            uint32_t c_size = ((resp[2] & 0x3ffu) << 2) | (resp[1] >> 30);
            uint32_t c_size_mult = (resp[1] >> 15) & 0x7u;
            uint32_t read_bl_len = (resp[2] >> 16) & 0xfu;
            if (read_bl_len >= 9u)
                sd_info.capacity_blocks = (c_size + 1u) << (c_size_mult + 2u + read_bl_len - 9u);
        }
    }
    (void)sdmmc_send_cmd(7u, BIT(6), sd_info.rca << 16, resp, &rint);  /* CMD7 SELECT_CARD */
    (void)sdmmc_send_cmd(16u, BIT(6), 512u, resp, &rint);              /* CMD16 SET_BLOCKLEN */
    bool need_reg = (!sd_blk_registered && sd_info.capacity_blocks > 0);
    uint32_t cap_blks = sd_info.capacity_blocks;
    if (need_reg) sd_blk_registered = true;
    pm_runtime_put(DYAD_PM_SDMMC);
    if (out) *out = sd_info;
    mutex_unlock(&sd_lock);
    if (need_reg)
        (void)blk_register("sd0", 512u, cap_blks, &sd_blk_ops, NULL, false);
    return 0;
}

static XIP_TEXT int sdmmc_ioctl(void *priv, struct vfs_file *f, uint32_t cmd, void *arg)
{
    (void)priv; (void)f;
    if (cmd == DYAD_SDMMC_CFG && arg) {
        const struct dyad_sdmmc_cfg *c = arg;
        if (c->slot > 1 || (c->width != 1 && c->width != 4 && c->width != 8)) return -EINVAL;
        mutex_lock(&sd_lock);
        pm_runtime_get(DYAD_PM_SDMMC);
        REG_SET_BIT(SYSTEM_PERIP_CLK_EN1_REG, SYSTEM_CLK_EN_SDIO_HOST);
        REG_CLR_BIT(SYSTEM_PERIP_RST_EN1_REG, SYSTEM_CLK_EN_SDIO_HOST);
        REG_WRITE(SDMMC_CLKENA_REG, 0u);
        int ur = sdmmc_update_clk();
        if (ur < 0) {
            pm_runtime_put(DYAD_PM_SDMMC);
            mutex_unlock(&sd_lock);
            return ur;
        }
        REG_WRITE(SDMMC_CLKDIV_REG, c->clk_div ? c->clk_div : 4u);
        REG_WRITE(SDMMC_CTYPE_REG, c->width == 8 ? BIT(16) : (c->width == 4 ? 1u : 0u));
        REG_WRITE(SDMMC_CLKENA_REG, 1u);
        ur = sdmmc_update_clk();
        if (ur == 0) {
            sd_use_dma = (c->dma_en != 0);
            sd_info.bus_width = c->width;
        }
        pm_runtime_put(DYAD_PM_SDMMC);
        mutex_unlock(&sd_lock);
        return ur;
    }
    if (cmd == DYAD_SDMMC_CMD && arg) {
        extern int sdio_cmd52_pack(uint8_t fn, uint32_t reg, uint8_t val, bool wr, uint32_t *arg_out);
        struct dyad_sdmmc_cmd *m = arg;
        uint32_t carg = m->arg;
        if ((m->cmd & 0x3fu) == 52u) {
            uint8_t fn = (uint8_t)((m->arg >> 28) & 7u);
            uint32_t reg = (m->arg >> 9) & 0x1ffffu;
            uint8_t val = (uint8_t)(m->arg & 0xffu);
            bool wr = (m->arg & BIT(31)) != 0u;
            if (sdio_cmd52_pack(fn, reg, val, wr, &carg) < 0) return -EINVAL;
        }
        mutex_lock(&sd_lock);
        pm_runtime_get(DYAD_PM_SDMMC);
        int r = sdmmc_send_cmd(m->cmd & 0x3fu, m->cmd & ~0x3fu, carg, m->resp, &m->rintsts);
        pm_runtime_put(DYAD_PM_SDMMC);
        mutex_unlock(&sd_lock);
        return r;
    }
    if (cmd == DYAD_SDMMC_INIT && arg) return sdmmc_card_init(arg);
    if (cmd == DYAD_SDMMC_INFO && arg) {
        extern int sd_geom_validate(const void *g);
        mutex_lock(&sd_lock);
        struct dyad_sdmmc_info snap = sd_info;
        mutex_unlock(&sd_lock);
        struct { uint64_t cap; uint32_t bsz, eblk; uint8_t width, is_mmc, wp, cd; } geom = {
            .cap = (uint64_t)snap.capacity_blocks * (snap.block_size ? snap.block_size : 512u),
            .bsz = snap.block_size ? snap.block_size : 512u,
            .eblk = snap.capacity_blocks ? 128u : 0u,
            .width = snap.bus_width ? snap.bus_width : 1u,
            .cd = snap.inserted
        };
        if (snap.inserted && sd_geom_validate(&geom) < 0) return -EIO;
        *(struct dyad_sdmmc_info *)arg = snap;
        return 0;
    }
    return -ENOTTY;
}

static ssize_t sdmmc_read(void *priv, struct vfs_file *f, void *buf, size_t n)
{
    (void)priv;
    if (!buf) return -EINVAL;
    if (f->pos > 0) return 0;
    mutex_lock(&sd_lock);
    struct dyad_sdmmc_info info = sd_info;
    bool dma = sd_use_dma;
    mutex_unlock(&sd_lock);
    int len = snprintf(buf, n, "inserted=%u type=%u rca=0x%x width=%u dma=%u blocks=%u\n",
                       (unsigned)info.inserted, (unsigned)info.card_type,
                       (unsigned)info.rca, (unsigned)info.bus_width,
                       dma ? 1u : 0u, (unsigned)info.capacity_blocks);
    if (len < 0) return 0;
    len = (int)MIN((size_t)len, n ? n - 1 : 0);
    f->pos += len;
    return len;
}

static const struct dev_ops sdmmc_ops = { .read = sdmmc_read, .ioctl = sdmmc_ioctl };
static int sdmmc_dev_init(void)
{
    mutex_init(&sd_lock);
    return dev_register("sdmmc", &sdmmc_ops, NULL, DEV_F_LOCAL_ONLY);
}
driver_initcall(sdmmc_dev_init);
