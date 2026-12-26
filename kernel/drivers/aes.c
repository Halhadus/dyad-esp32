/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <dyad/kernel.h>
#include <dyad/dev.h>
#include <dyad/power.h>
#include <dyad/mm.h>
#include <dyad/sync.h>
#include <dyad/accel.h>
#include <dyad/gdma.h>
#include <dyad/config.h>
#include <dyad/cap_sec_store.h>
#include <uapi/dyad/ioctl.h>
#include "../arch/xtensa/regs.h"

#define AES_MAX_BUF 2048u

struct aes_ctx {
    struct dyad_aes_setup cfg;
    struct dyad_crypto_session csess;
    uint8_t state[16];     /* CBC chain / CTR counter / OFB / CFB register */
    uint8_t ghash_h[16];
    uint8_t ghash_y[16];
    uint8_t j0[16];
    uint8_t ghash_buf[16];
    size_t  ghash_used;
    uint64_t ct_bytes;
    uint8_t ks[16];
    size_t  ks_pos;
    uint8_t out[AES_MAX_BUF];
    size_t  out_len;
    bool configured;
    bool ready;
    bool gcm_finalized;
    bool force_local;
    uint8_t tag[16];
};

static int aes_block_hw(const uint8_t *key, uint8_t key_len, uint8_t dir,
                        const uint8_t in[16], uint8_t out[16])
{
    resbal_mark_busy(RES_AES);
    uint32_t f = spin_lock_irqsave(&crypto_hw_lock);
    pm_runtime_get(DYAD_PM_AES);
    REG_CLR_BIT(SYSTEM_PERIP_RST_EN1_REG, SYSTEM_CLK_EN_CRYPTO_AES);
    uint32_t mode = (key_len == 32 ? 2u : 0u) + (dir ? 4u : 0u);
    REG_WRITE(AES_MODE_REG, mode);
    REG_WRITE(AES_DMA_ENABLE_REG, 0);
    for (int i = 0; i < (key_len == 32 ? 8 : 4); i++) {
        uint32_t w;
        memcpy(&w, key + i * 4, 4);
        REG_WRITE(AES_KEY_BASE + (uint32_t)i * 4u, w);
    }
    for (int i = 0; i < 4; i++) {
        uint32_t w;
        memcpy(&w, in + i * 4, 4);
        REG_WRITE(AES_TEXT_IN_BASE + (uint32_t)i * 4u, w);
    }
    memw();
    REG_WRITE(AES_TRIGGER_REG, 1);
    unsigned timeout = 100000;
    while (REG_READ(AES_STATE_REG) != 0 && timeout) timeout--;
    if (!timeout) {
        for (unsigned i = 0; i < 8; i++) REG_WRITE(AES_KEY_BASE + 4u * i, 0);
        pm_runtime_put(DYAD_PM_AES);
        spin_unlock_irqrestore(&crypto_hw_lock, f);
        resbal_mark_idle(RES_AES);
        return -ETIMEDOUT;
    }
    for (int i = 0; i < 4; i++) {
        uint32_t w = REG_READ(AES_TEXT_OUT_BASE + (uint32_t)i * 4u);
        memcpy(out + i * 4, &w, 4);
    }
    for (unsigned i = 0; i < 8; i++) REG_WRITE(AES_KEY_BASE + 4u * i, 0);
    pm_runtime_put(DYAD_PM_AES);
    spin_unlock_irqrestore(&crypto_hw_lock, f);
    resbal_mark_idle(RES_AES);
    return 0;
}

static void gcm_mul_gf128(uint8_t out[16], const uint8_t x[16], const uint8_t h[16])
{
    uint8_t z[16] = { 0 };
    uint8_t v[16];
    memcpy(v, h, 16);
    for (int i = 0; i < 128; i++) {
        if ((x[i >> 3] >> (7 - (i & 7))) & 1u) {
            for (int j = 0; j < 16; j++) z[j] ^= v[j];
        }
        uint8_t lsb = v[15] & 1u;
        for (int j = 15; j > 0; j--) v[j] = (uint8_t)((v[j] >> 1) | ((v[j - 1] & 1u) << 7));
        v[0] >>= 1;
        if (lsb) v[0] ^= 0xe1u;
    }
    memcpy(out, z, 16);
}

static void ghash_update(struct aes_ctx *ctx, const uint8_t *data, size_t len)
{
    for (size_t i = 0; i < len; i++) {
        ctx->ghash_buf[ctx->ghash_used++] = data[i];
        if (ctx->ghash_used == 16) {
            for (int j = 0; j < 16; j++) ctx->ghash_y[j] ^= ctx->ghash_buf[j];
            uint8_t tmp[16];
            gcm_mul_gf128(tmp, ctx->ghash_y, ctx->ghash_h);
            memcpy(ctx->ghash_y, tmp, 16);
            ctx->ghash_used = 0;
        }
    }
}

static void ghash_pad_zero(struct aes_ctx *ctx)
{
    if (ctx->ghash_used > 0) {
        while (ctx->ghash_used < 16) ctx->ghash_buf[ctx->ghash_used++] = 0;
        for (int j = 0; j < 16; j++) ctx->ghash_y[j] ^= ctx->ghash_buf[j];
        uint8_t tmp[16];
        gcm_mul_gf128(tmp, ctx->ghash_y, ctx->ghash_h);
        memcpy(ctx->ghash_y, tmp, 16);
        ctx->ghash_used = 0;
    }
}

static void be64_put(uint8_t *p, uint64_t v)
{
    for (int i = 0; i < 8; i++) p[7 - i] = (uint8_t)(v >> (i * 8));
}

static void ctr_inc(uint8_t ctr[16], int start_byte)
{
    for (int i = 15; i >= start_byte; i--) {
        if (++ctr[i] != 0) break;
    }
}

extern int  gdma_alloc_channel(void);
extern void gdma_free_channel(int ch);
extern int  gdma_periph_start(int ch, uint32_t peri_id, void *rx_buf, size_t rx_len,
                              const void *tx_buf, size_t tx_len);
extern int  gdma_periph_wait(int ch, bool wait_rx, bool wait_tx);

bool aes_dma_available(void)
{
    return CONFIG_VERIFIED_GDMA != 0;
}

int aes_dma_xfer_mode(const uint8_t *key, uint8_t key_len, uint8_t dir,
                      uint32_t blk_mode, uint8_t iv[16],
                      void *out_sram, const void *in_sram, size_t len)
{
    if (!CONFIG_VERIFIED_GDMA || !out_sram || !in_sram || !len || (len & 15u)) return -EOPNOTSUPP;
    int ch = gdma_alloc_channel();
    if (ch < 0) return ch;
    resbal_mark_busy(RES_AES);
    uint32_t f = spin_lock_irqsave(&crypto_hw_lock);
    pm_runtime_get(DYAD_PM_AES);
    REG_CLR_BIT(SYSTEM_PERIP_RST_EN1_REG, SYSTEM_CLK_EN_CRYPTO_AES);
    if (key) {
        uint32_t km = (key_len == 32 ? 2u : 0u) | (dir ? 4u : 0u);
        REG_WRITE(AES_MODE_REG, km);
        for (size_t i = 0; i < (key_len == 32 ? 8u : 4u); i++) {
            uint32_t w;
            memcpy(&w, key + i * 4u, 4u);
            REG_WRITE(AES_KEY_BASE + (uint32_t)i * 4u, w);
        }
    }
    if (iv && blk_mode != 0u) {
        for (size_t i = 0; i < 4u; i++) {
            uint32_t w;
            memcpy(&w, iv + i * 4u, 4u);
            REG_WRITE(AES_IV_MEM + (uint32_t)i * 4u, w);
        }
    }
    REG_WRITE(AES_DMA_ENABLE_REG, 1);
    REG_WRITE(AES_BLOCK_MODE_REG, blk_mode);
    if (blk_mode == 3u) REG_WRITE(AES_INC_SEL_REG, 1u); /* 128-bit BE CTR increment */
    REG_WRITE(AES_BLOCK_NUM_REG, (uint32_t)(len / 16u));
    REG_WRITE(AES_INT_CLEAR_REG, 1);
    memw();
    int r = gdma_periph_start(ch, GDMA_PERI_AES, out_sram, len, in_sram, len);
    if (r == 0) {
        memw();
        REG_WRITE(AES_TRIGGER_REG, 1);
        r = gdma_periph_wait(ch, true, true);
        if (r == 0) {
            unsigned timeout = 100000;
            while (REG_READ(AES_STATE_REG) != 0 && timeout) timeout--;
            if (!timeout) r = -ETIMEDOUT;
        }
    }
    if (r == 0 && iv && blk_mode != 0u) {
        for (size_t i = 0; i < 4u; i++) {
            uint32_t w = REG_READ(AES_IV_MEM + (uint32_t)i * 4u);
            memcpy(iv + i * 4u, &w, 4u);
        }
    }
    REG_WRITE(AES_DMA_EXIT_REG, 1);
    REG_WRITE(AES_INT_CLEAR_REG, 1);
    for (size_t i = 0; i < 8u; i++) REG_WRITE(AES_KEY_BASE + (uint32_t)i * 4u, 0u);
    for (size_t i = 0; i < 4u; i++) REG_WRITE(AES_IV_MEM + (uint32_t)i * 4u, 0u);
    memw();
    REG_WRITE(AES_DMA_ENABLE_REG, 0);
    pm_runtime_put(DYAD_PM_AES);
    spin_unlock_irqrestore(&crypto_hw_lock, f);
    resbal_mark_idle(RES_AES);
    gdma_free_channel(ch);
    return r;
}

int aes_dma_xfer(void *out_sram, const void *in_sram, size_t len)
{
    return aes_dma_xfer_mode(NULL, 16, 0, 0u, NULL, out_sram, in_sram, len);
}

static int aes_open(void *priv, struct vfs_file *f, int flags)
{
    (void)priv; (void)flags;
    f->priv = kzalloc(sizeof(struct aes_ctx), MEM_INTERNAL);
    return f->priv ? 0 : -ENOMEM;
}

static int aes_close(void *priv, struct vfs_file *f)
{
    (void)priv;
    if (f->priv) {
        struct aes_ctx *ctx = f->priv;
        if (ctx->csess.active) (void)crypto_sess_close(&ctx->csess);
        explicit_bzero(f->priv, sizeof(struct aes_ctx));
        kfree(f->priv);
        f->priv = NULL;
    }
    return 0;
}

static XIP_TEXT int aes_ioctl(void *priv, struct vfs_file *f, uint32_t cmd, void *arg)
{
    (void)priv;
    struct aes_ctx *ctx = f->priv;
    if (!ctx || !arg) return -EINVAL;
    if (cmd == DYAD_AES_SETUP) {
        extern bool crypto_ctr_will_overflow(uint32_t ctr, size_t len_bytes);
        const struct dyad_aes_setup *cfg = arg;
        if (cfg->mode > DYAD_AES_GCM) return -EOPNOTSUPP;
        if ((cfg->key_len != 16 && cfg->key_len != 32) || cfg->dir > 1) return -EINVAL;
        if (cfg->aad_len > sizeof(cfg->aad)) return -EINVAL;
        if (cfg->mode != DYAD_AES_GCM && cfg->aad_len != 0) return -EINVAL;
        if (cfg->mode == DYAD_AES_CTR) {
            uint32_t ctr = ((uint32_t)cfg->iv[12] << 24) | ((uint32_t)cfg->iv[13] << 16) |
                           ((uint32_t)cfg->iv[14] << 8) | (uint32_t)cfg->iv[15];
            if (crypto_ctr_will_overflow(ctr, 16u)) return -EOVERFLOW;
        }
        explicit_bzero(ctx, sizeof(*ctx));
        if (crypto_sess_open(&ctx->csess, 0u, cfg->mode, 0u, true) < 0) return -EINVAL;
        if (crypto_sess_check_align(&ctx->csess, (uintptr_t)ctx->state, (uintptr_t)ctx->out) < 0) {
            (void)crypto_sess_close(&ctx->csess);
            return -EINVAL;
        }
        memcpy(&ctx->cfg, cfg, sizeof(*cfg));
        memcpy(ctx->state, cfg->iv, 16);
        ctx->ks_pos = 16;
        if (cfg->mode == DYAD_AES_GCM) {
            uint8_t zero[16] = { 0 };
            int r = aes_block_hw(cfg->key, cfg->key_len, 0, zero, ctx->ghash_h);
            if (r < 0) return r;
            memcpy(ctx->j0, cfg->iv, 12);
            ctx->j0[12] = 0; ctx->j0[13] = 0; ctx->j0[14] = 0; ctx->j0[15] = 1;
            memcpy(ctx->state, ctx->j0, 16);
            ctr_inc(ctx->state, 12);
            if (cfg->aad_len > 0) {
                ghash_update(ctx, cfg->aad, cfg->aad_len);
                ghash_pad_zero(ctx);
            }
        }
        ctx->configured = true;
        return 0;
    }
    if (cmd == DYAD_AES_GET_TAG) {
        if (!ctx->configured || ctx->cfg.mode != DYAD_AES_GCM) return -EOPNOTSUPP;
        if (!ctx->gcm_finalized) {
            ghash_pad_zero(ctx);
            uint8_t lens[16];
            be64_put(lens, (uint64_t)ctx->cfg.aad_len * 8u);
            be64_put(lens + 8, ctx->ct_bytes * 8u);
            ghash_update(ctx, lens, 16);
            uint8_t s[16];
            int r = aes_block_hw(ctx->cfg.key, ctx->cfg.key_len, 0, ctx->j0, s);
            if (r < 0) return r;
            for (int i = 0; i < 16; i++) ctx->tag[i] = (uint8_t)(s[i] ^ ctx->ghash_y[i]);
            ctx->gcm_finalized = true;
        }
        struct dyad_aes_tag *t = arg;
        memcpy(t->tag, ctx->tag, 16);
        return 0;
    }
    return -ENOTTY;
}

static ssize_t aes_write(void *priv, struct vfs_file *f, const void *buf, size_t n)
{
    (void)priv;
    struct aes_ctx *ctx = f->priv;
    if (!ctx || !ctx->configured || !buf || n == 0 || n > AES_MAX_BUF) return -EINVAL;
    const uint8_t *in = buf;
    uint8_t *out = ctx->out;
    uint8_t mode = ctx->cfg.mode;
    int r = 0;

    if (mode == DYAD_AES_ECB || mode == DYAD_AES_CBC) {
        if (n & 15u) return -EINVAL;
        if (CONFIG_VERIFIED_GDMA && accel_should_use_hw(ACCEL_AES, n) &&
            gdma_addr_dma_ok(in, n) && gdma_addr_dma_ok(out, n)) {
            uint32_t bm = (mode == DYAD_AES_CBC) ? 1u : 0u;
            if (aes_dma_xfer_mode(ctx->cfg.key, ctx->cfg.key_len, ctx->cfg.dir,
                                  bm, ctx->state, out, in, n) == 0) {
                ctx->out_len = n;
                ctx->ready = true;
                return (ssize_t)n;
            }
        }
        for (size_t off = 0; off < n; off += 16) {
            if (mode == DYAD_AES_ECB) {
                r = aes_block_hw(ctx->cfg.key, ctx->cfg.key_len, ctx->cfg.dir, in + off, out + off);
            } else if (ctx->cfg.dir == 0) {
                uint8_t x[16];
                for (int i = 0; i < 16; i++) x[i] = (uint8_t)(in[off + i] ^ ctx->state[i]);
                r = aes_block_hw(ctx->cfg.key, ctx->cfg.key_len, 0, x, out + off);
                if (r == 0) memcpy(ctx->state, out + off, 16);
            } else {
                uint8_t saved[16];
                memcpy(saved, in + off, 16);
                r = aes_block_hw(ctx->cfg.key, ctx->cfg.key_len, 1, saved, out + off);
                if (r == 0) {
                    for (int i = 0; i < 16; i++) out[off + i] ^= ctx->state[i];
                    memcpy(ctx->state, saved, 16);
                }
            }
            if (r < 0) return r;
        }
    } else if (mode == DYAD_AES_CTR || mode == DYAD_AES_GCM) {
        if (ctx->gcm_finalized) return -EINVAL;
        size_t off = 0;
        if (mode == DYAD_AES_CTR && ctx->ks_pos == 16 && (n & 15u) == 0 &&
            CONFIG_VERIFIED_GDMA && accel_should_use_hw(ACCEL_AES, n) &&
            gdma_addr_dma_ok(in, n) && gdma_addr_dma_ok(out, n)) {
            if (aes_dma_xfer_mode(ctx->cfg.key, ctx->cfg.key_len, 0u,
                                  3u, ctx->state, out, in, n) == 0) {
                off = n;
            }
        }
        for (size_t i = off; i < n; i++) {
            if (ctx->ks_pos == 16) {
                r = aes_block_hw(ctx->cfg.key, ctx->cfg.key_len, 0, ctx->state, ctx->ks);
                if (r < 0) return r;
                ctr_inc(ctx->state, mode == DYAD_AES_GCM ? 12 : 0);
                ctx->ks_pos = 0;
            }
            out[i] = (uint8_t)(in[i] ^ ctx->ks[ctx->ks_pos++]);
        }
        if (mode == DYAD_AES_GCM) {
            ghash_update(ctx, ctx->cfg.dir == 0 ? out : in, n);
            ctx->ct_bytes += n;
        }
    } else if (mode == DYAD_AES_OFB || mode == DYAD_AES_CFB128) {
        size_t off = 0;
        if (ctx->ks_pos == 16 && (n & 15u) == 0 &&
            CONFIG_VERIFIED_GDMA && accel_should_use_hw(ACCEL_AES, n) &&
            gdma_addr_dma_ok(in, n) && gdma_addr_dma_ok(out, n)) {
            uint32_t bm = (mode == DYAD_AES_OFB) ? 2u : 5u;
            uint8_t eff_dir = (mode == DYAD_AES_OFB) ? 0u : ctx->cfg.dir;
            if (aes_dma_xfer_mode(ctx->cfg.key, ctx->cfg.key_len, eff_dir,
                                  bm, ctx->state, out, in, n) == 0) {
                off = n;
            }
        }
        for (size_t i = off; i < n; i++) {
            if (ctx->ks_pos == 16) {
                r = aes_block_hw(ctx->cfg.key, ctx->cfg.key_len, 0, ctx->state, ctx->ks);
                if (r < 0) return r;
                if (mode == DYAD_AES_OFB) memcpy(ctx->state, ctx->ks, 16);
                ctx->ks_pos = 0;
            }
            uint8_t c = (uint8_t)(in[i] ^ ctx->ks[ctx->ks_pos]);
            out[i] = c;
            if (mode == DYAD_AES_CFB128)
                ctx->state[ctx->ks_pos] = ctx->cfg.dir == 0 ? c : in[i];
            ctx->ks_pos++;
        }
    } else if (mode == DYAD_AES_CFB8) {
        size_t off = 0;
        if (ctx->ks_pos == 16 && (n & 15u) == 0 &&
            CONFIG_VERIFIED_GDMA && accel_should_use_hw(ACCEL_AES, n) &&
            gdma_addr_dma_ok(in, n) && gdma_addr_dma_ok(out, n)) {
            if (aes_dma_xfer_mode(ctx->cfg.key, ctx->cfg.key_len, ctx->cfg.dir,
                                  4u, ctx->state, out, in, n) == 0) {
                off = n;
            }
        }
        for (size_t i = off; i < n; i++) {
            r = aes_block_hw(ctx->cfg.key, ctx->cfg.key_len, 0, ctx->state, ctx->ks);
            if (r < 0) return r;
            uint8_t c = (uint8_t)(in[i] ^ ctx->ks[0]);
            out[i] = c;
            memmove(ctx->state, ctx->state + 1, 15);
            ctx->state[15] = ctx->cfg.dir == 0 ? c : in[i];
        }
    }

    ctx->csess.bytes_done += (uint32_t)n;
    ctx->out_len = n;
    ctx->ready = true;
    return (ssize_t)n;
}

static ssize_t aes_read(void *priv, struct vfs_file *f, void *buf, size_t n)
{
    (void)priv;
    struct aes_ctx *ctx = f->priv;
    if (!ctx || !buf) return -EINVAL;
    if (!ctx->ready) return -EAGAIN;
    size_t cp = MIN(n, ctx->out_len);
    memcpy(buf, ctx->out, cp);
    return (ssize_t)cp;
}

static const struct dev_ops aes_ops = {
    .open = aes_open, .close = aes_close, .ioctl = aes_ioctl, .write = aes_write, .read = aes_read
};

static int aes_dev_init(void)
{
    return dev_register("aes", &aes_ops, NULL, DEV_F_POOLABLE);
}
driver_initcall(aes_dev_init);
