/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <dyad/kernel.h>
#include <dyad/dev.h>
#include <dyad/power.h>
#include <dyad/mm.h>
#include <dyad/accel.h>
#include <uapi/dyad/ioctl.h>

extern void ets_hmac_enable(void);
extern void ets_hmac_disable(void);
extern int ets_hmac_calculate_message(uint32_t key_id, const void *msg, uint32_t len, uint8_t *hmac);

struct hmac_ctx {
    uint8_t key_block;
    uint8_t buf[256];
    size_t len;
    bool configured;
};

static int hmac_open(void *priv, struct vfs_file *f, int flags)
{
    (void)priv; (void)flags;
    f->priv = kzalloc(sizeof(struct hmac_ctx), MEM_INTERNAL);
    return f->priv ? 0 : -ENOMEM;
}

static int hmac_close(void *priv, struct vfs_file *f)
{
    (void)priv;
    if (f->priv) { explicit_bzero(f->priv, sizeof(struct hmac_ctx)); kfree(f->priv); f->priv = NULL; }
    return 0;
}

static int hmac_ioctl(void *priv, struct vfs_file *f, uint32_t cmd, void *arg)
{
    (void)priv;
    struct hmac_ctx *ctx = f->priv;
    if (!ctx || !arg) return -EINVAL;
    if (cmd == DYAD_HMAC_SETUP) {
        uint8_t kb = ((struct dyad_hmac_setup *)arg)->key_block;
        if (kb > 5) return -EINVAL;
        ctx->key_block = kb;
        ctx->len = 0;
        ctx->configured = true;
        return 0;
    }
    if (cmd == DYAD_HMAC_FINAL) {
        if (!ctx->configured) return -EINVAL;
        struct dyad_hmac_result *res = arg;
        accel_mark_busy(ACCEL_HMAC);
        uint32_t irq = spin_lock_irqsave(&crypto_hw_lock);
        pm_runtime_get(DYAD_PM_SHA);
        ets_hmac_enable();
        int r = ets_hmac_calculate_message(4u + ctx->key_block, ctx->buf, (uint32_t)ctx->len, res->mac);
        ets_hmac_disable();
        pm_runtime_put(DYAD_PM_SHA);
        spin_unlock_irqrestore(&crypto_hw_lock, irq);
        accel_mark_idle(ACCEL_HMAC);
        return r == 0 ? 0 : -EIO;
    }
    return -ENOTTY;
}

static ssize_t hmac_write(void *priv, struct vfs_file *f, const void *buf, size_t n)
{
    (void)priv;
    struct hmac_ctx *ctx = f->priv;
    if (!ctx || !ctx->configured || !buf) return -EINVAL;
    if (ctx->len >= sizeof(ctx->buf)) return -ENOSPC;
    size_t cp = MIN(n, sizeof(ctx->buf) - ctx->len);
    memcpy(ctx->buf + ctx->len, buf, cp);
    ctx->len += cp;
    return (ssize_t)cp;
}

static const struct dev_ops hmac_ops = {
    .open = hmac_open, .close = hmac_close, .ioctl = hmac_ioctl, .write = hmac_write
};

static int hmac_dev_init(void)
{
    return dev_register("hmac", &hmac_ops, NULL, DEV_F_LOCAL_ONLY);
}
driver_initcall(hmac_dev_init);
