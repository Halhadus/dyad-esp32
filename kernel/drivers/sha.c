/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <dyad/kernel.h>
#include <dyad/dev.h>
#include <dyad/power.h>
#include <dyad/mm.h>
#include <dyad/sync.h>
#include <dyad/accel.h>
#include <dyad/gdma.h>
#include <dyad/config.h>
#include <uapi/dyad/ioctl.h>
#include "../arch/xtensa/regs.h"

struct sha_ctx {
    uint32_t alg;
    bool started, final, configured, force_local;
    uint32_t digest_state[16];
    uint8_t buf[128];
    size_t used;
    uint64_t total_lo;
    uint64_t total_hi;
};

static int sha_block_hw(struct sha_ctx *ctx, const uint8_t *blk, size_t bsz)
{
    resbal_mark_busy(RES_SHA);
    uint32_t f = spin_lock_irqsave(&crypto_hw_lock);
    pm_runtime_get(DYAD_PM_SHA);
    REG_CLR_BIT(SYSTEM_PERIP_RST_EN1_REG, SYSTEM_CLK_EN_CRYPTO_SHA);
    REG_WRITE(SHA_MODE_REG, ctx->alg);
    for (size_t i = 0; i < bsz / 4; i++) {
        uint32_t w;
        memcpy(&w, blk + i * 4, 4);
        REG_WRITE(SHA_M_MEM + (uint32_t)i * 4u, w);
    }
    size_t words = bsz == 128 ? 16 : ctx->alg == DYAD_SHA1 ? 5 : 8;
    if (ctx->started) {
        for (size_t i = 0; i < words; i++) REG_WRITE(SHA_H_MEM + i * 4u, ctx->digest_state[i]);
        memw();
        REG_WRITE(SHA_CONTINUE_REG, 1);
    } else {
        memw();
        REG_WRITE(SHA_START_REG, 1);
    }
    memw();
    unsigned timeout = 100000;
    while (REG_READ(SHA_BUSY_REG) != 0 && timeout) timeout--;
    if (timeout) {
        for (size_t i = 0; i < words; i++) ctx->digest_state[i] = REG_READ(SHA_H_MEM + i * 4u);
        ctx->started = true;
    }
    pm_runtime_put(DYAD_PM_SHA);
    spin_unlock_irqrestore(&crypto_hw_lock, f);
    resbal_mark_idle(RES_SHA);
    return timeout ? 0 : -ETIMEDOUT;
}

static size_t sha_blk_sz(uint32_t alg) { return alg >= DYAD_SHA384 ? 128u : 64u; }
static size_t sha_dig_sz(uint32_t alg)
{
    static const uint8_t sz[] = { 20, 28, 32, 48, 64, 28, 32 };
    return alg < 7 ? sz[alg] : 32;
}

extern int  gdma_alloc_channel(void);
extern void gdma_free_channel(int ch);
extern int  gdma_periph_start(int ch, uint32_t peri_id, void *rx_buf, size_t rx_len,
                              const void *tx_buf, size_t tx_len);
extern int  gdma_periph_wait(int ch, bool wait_rx, bool wait_tx);

bool sha_dma_available(void)
{
    return CONFIG_VERIFIED_GDMA != 0;
}

static int sha_dma_xfer_alg_out(uint32_t alg, const uint32_t *prev_state, bool cont,
                                const void *in_sram, size_t len, uint32_t *state_out)
{
    size_t bsz = sha_blk_sz(alg);
    if (!CONFIG_VERIFIED_GDMA || alg > DYAD_SHA512_256 || !in_sram || !len || (len % bsz) != 0)
        return -EOPNOTSUPP;
    if ((len / bsz) > 63u) return -E2BIG; /* ESP32-S3 SHA_BLOCK_NUM_REG is 6-bit */
    int ch = gdma_alloc_channel();
    if (ch < 0) return ch;
    resbal_mark_busy(RES_SHA);
    uint32_t f = spin_lock_irqsave(&crypto_hw_lock);
    pm_runtime_get(DYAD_PM_SHA);
    REG_CLR_BIT(SYSTEM_PERIP_RST_EN1_REG, SYSTEM_CLK_EN_CRYPTO_SHA);
    REG_WRITE(SHA_MODE_REG, alg);
    size_t words = bsz == 128 ? 16 : alg == DYAD_SHA1 ? 5 : 8;
    if (cont && prev_state) {
        for (size_t i = 0; i < words; i++)
            REG_WRITE(SHA_H_MEM + (uint32_t)i * 4u, prev_state[i]);
    }
    REG_WRITE(SHA_BLOCK_NUM_REG, (uint32_t)(len / bsz));
    REG_WRITE(SHA_CLEAR_IRQ_REG, 1);
    memw();
    int r = gdma_periph_start(ch, GDMA_PERI_SHA, NULL, 0, in_sram, len);
    if (r == 0) {
        memw();
        REG_WRITE(cont ? SHA_DMA_CONTINUE_REG : SHA_DMA_START_REG, 1);
        r = gdma_periph_wait(ch, false, true);
        if (r == 0) {
            unsigned timeout = 100000;
            while (REG_READ(SHA_BUSY_REG) != 0 && timeout) timeout--;
            if (!timeout) r = -ETIMEDOUT;
        }
    }
    if (r == 0 && state_out) {
        for (size_t w = 0; w < words; w++)
            state_out[w] = REG_READ(SHA_H_MEM + (uint32_t)w * 4u);
    }
    REG_WRITE(SHA_CLEAR_IRQ_REG, 1);
    memw();
    pm_runtime_put(DYAD_PM_SHA);
    spin_unlock_irqrestore(&crypto_hw_lock, f);
    resbal_mark_idle(RES_SHA);
    gdma_free_channel(ch);
    return r;
}

int sha_dma_xfer_alg(uint32_t alg, const uint32_t *prev_state, bool cont,
                     const void *in_sram, size_t len)
{
    return sha_dma_xfer_alg_out(alg, prev_state, cont, in_sram, len, NULL);
}

int sha_dma_xfer(const void *in_sram, size_t len)
{
    return sha_dma_xfer_alg_out(DYAD_SHA256, NULL, false, in_sram, len, NULL);
}

static int sha_open(void *priv, struct vfs_file *f, int flags)
{
    (void)priv; (void)flags;
    f->priv = kzalloc(sizeof(struct sha_ctx), MEM_INTERNAL);
    return f->priv ? 0 : -ENOMEM;
}

static int sha_close(void *priv, struct vfs_file *f)
{
    (void)priv;
    if (f->priv) { explicit_bzero(f->priv, sizeof(struct sha_ctx)); kfree(f->priv); f->priv = NULL; }
    return 0;
}

static int sha_ioctl(void *priv, struct vfs_file *f, uint32_t cmd, void *arg)
{
    (void)priv;
    struct sha_ctx *ctx = f->priv;
    if (!ctx || !arg) return -EINVAL;
    if (cmd == DYAD_SHA_INIT) {
        uint32_t alg = *(uint32_t *)arg;
        if (alg > DYAD_SHA512_256) return -EINVAL;
        explicit_bzero(ctx, sizeof(*ctx));
        ctx->alg = alg;
        ctx->configured = true;
        return 0;
    }
    if (cmd == DYAD_SHA_FINAL) {
        if (!ctx->configured) return -EINVAL;
        size_t bsz = sha_blk_sz(ctx->alg);
        size_t trailer = bsz == 128 ? 16 : 8;
        if (!ctx->final) {
            ctx->buf[ctx->used++] = 0x80;
            if (ctx->used > bsz - trailer) {
                memset(ctx->buf + ctx->used, 0, bsz - ctx->used);
                int r = sha_block_hw(ctx, ctx->buf, bsz);
                if (r < 0) { ctx->configured = false; return r; }
                ctx->used = 0;
            }
            memset(ctx->buf + ctx->used, 0, bsz - ctx->used);
            uint64_t bits_lo = ctx->total_lo << 3;
            uint64_t bits_hi = (ctx->total_hi << 3) | (ctx->total_lo >> 61);
            for (int i = 0; i < 8; i++)
                ctx->buf[bsz - 1 - i] = (uint8_t)(bits_lo >> (i * 8));
            if (trailer == 16) {
                for (int i = 0; i < 8; i++)
                    ctx->buf[bsz - 9 - i] = (uint8_t)(bits_hi >> (i * 8));
            }
            int r = sha_block_hw(ctx, ctx->buf, bsz);
            if (r < 0) { ctx->configured = false; return r; }
            ctx->final = true;
        }
        {
            struct dyad_sha_digest *d = arg;
            memset(d, 0, sizeof(*d));
            d->len = (uint8_t)sha_dig_sz(ctx->alg);
            memcpy(d->digest, ctx->digest_state, d->len);
            return 0;
        }
    }
    return -ENOTTY;
}

static ssize_t sha_write(void *priv, struct vfs_file *f, const void *buf, size_t n)
{
    (void)priv;
    struct sha_ctx *ctx = f->priv;
    if (!ctx || !ctx->configured || ctx->final || (n && !buf)) return -EINVAL;
    size_t bsz = sha_blk_sz(ctx->alg);
    const uint8_t *p = buf;
    uint64_t old = ctx->total_lo;
    ctx->total_lo += n;
    if (ctx->total_lo < old) ctx->total_hi++;
    if (!ctx->force_local && ctx->used == 0 && CONFIG_VERIFIED_GDMA &&
        accel_should_use_hw(ACCEL_SHA, n) && n >= bsz * 2u) {
        size_t dma_len = n - (n % bsz);
        if ((dma_len / bsz) > 63u) dma_len = 63u * bsz;
        if (gdma_addr_dma_ok(p, dma_len) &&
            sha_dma_xfer_alg_out(ctx->alg, ctx->digest_state, ctx->started, p, dma_len, ctx->digest_state) == 0) {
            ctx->started = true;
            p += dma_len;
            n -= dma_len;
        }
    }
    for (size_t i = 0; i < n; i++) {
        ctx->buf[ctx->used++] = p[i];
        if (ctx->used == bsz) {
            int r = sha_block_hw(ctx, ctx->buf, bsz);
            if (r < 0) { ctx->configured = false; return r; }
            ctx->used = 0;
        }
    }
    return (ssize_t)n + (ssize_t)(p - (const uint8_t *)buf);
}

XIP_TEXT int sha_oneshot_local(uint32_t alg, const void *data, size_t len, uint8_t *digest_out, size_t *dig_len_out)
{
    if (alg > DYAD_SHA512_256 || !digest_out || (len && !data)) return -EINVAL;
    struct sha_ctx *ctx = kzalloc(sizeof(*ctx), MEM_INTERNAL);
    if (!ctx) return -ENOMEM;
    ctx->alg = alg;
    ctx->configured = true;
    ctx->force_local = true;
    struct vfs_file f = { .priv = ctx };
    int r = 0;
    if (len) {
        ssize_t wn = sha_write(NULL, &f, data, len);
        if (wn < 0) r = (int)wn;
    }
    if (r == 0) {
        struct dyad_sha_digest out;
        r = sha_ioctl(NULL, &f, DYAD_SHA_FINAL, &out);
        if (r == 0) {
            memcpy(digest_out, out.digest, out.len);
            if (dig_len_out) *dig_len_out = out.len;
        }
    }
    explicit_bzero(ctx, sizeof(*ctx));
    kfree(ctx);
    return r;
}

int sha256_digest(const void *buf, size_t size, uint8_t digest[32])
{
    return sha_oneshot_local(DYAD_SHA256, buf, size, digest, NULL);
}

static const struct dev_ops sha_ops = {
    .open = sha_open, .close = sha_close, .ioctl = sha_ioctl, .write = sha_write
};

static int sha_dev_init(void)
{
    return dev_register("sha", &sha_ops, NULL, DEV_F_POOLABLE);
}
driver_initcall(sha_dev_init);
