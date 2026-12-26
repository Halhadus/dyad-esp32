/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <dyad/kernel.h>
#include <dyad/dev.h>
#include <dyad/power.h>
#include <dyad/mm.h>
#include <dyad/accel.h>
#include <uapi/dyad/ioctl.h>

extern void ets_ds_enable(void);
extern void ets_ds_disable(void);
extern int ets_ds_is_busy(void);
extern int ets_ds_start_sign(const void *message, const void *data);
extern int ets_ds_finish_sign(void *signature, const void *data);
extern void ets_hmac_enable(void);
extern void ets_hmac_disable(void);
extern int ets_hmac_calculate_downstream(uint32_t key_block, uint32_t purpose);
extern int ets_hmac_invalidate_downstream(uint32_t purpose);

#define DS_MAX_SIG_BYTES 512u
#define DS_DATA_BYTES    1604u /* sizeof(ets_ds_data_t): 4 + 16 + 1584 */
#define EFUSE_KEY_PURPOSE_HMAC_DOWN_DS 7u

struct ds_ctx {
    uint8_t sig[DS_MAX_SIG_BYTES];
    size_t sig_len;
};

static int ds_open(void *priv, struct vfs_file *f, int flags)
{
    (void)priv; (void)flags;
    f->priv = kzalloc(sizeof(struct ds_ctx), MEM_INTERNAL);
    return f->priv ? 0 : -ENOMEM;
}

static int ds_close(void *priv, struct vfs_file *f)
{
    (void)priv;
    if (f->priv) {
        explicit_bzero(f->priv, sizeof(struct ds_ctx));
        kfree(f->priv);
        f->priv = NULL;
    }
    return 0;
}

static ssize_t ds_write(void *priv, struct vfs_file *f, const void *buf, size_t n)
{
    (void)priv;
    struct ds_ctx *ctx = f->priv;
    if (!ctx || !buf || n != sizeof(struct dyad_ds_req) + DS_DATA_BYTES) return -EINVAL;
    const struct dyad_ds_req *req = buf;
    if (req->key_block > 5) return -EINVAL;
    if (req->rsa_bits < 1024 || req->rsa_bits > 4096 || (req->rsa_bits % 512) != 0) return -EINVAL;

    const uint8_t *params = (const uint8_t *)buf + sizeof(*req);
    if ((uintptr_t)params & 3u) return -EINVAL;
    accel_mark_busy(ACCEL_DS);
    uint32_t irq = spin_lock_irqsave(&crypto_hw_lock);
    pm_runtime_get(DYAD_PM_SHA);
    pm_runtime_get(DYAD_PM_AES);
    pm_runtime_get(DYAD_PM_RSA);
    ets_hmac_enable();
    int r = ets_hmac_calculate_downstream(4u + req->key_block, EFUSE_KEY_PURPOSE_HMAC_DOWN_DS);
    if (r == 0) {
        ets_ds_enable();
        unsigned timeout = 100000;
        while (ets_ds_is_busy() && --timeout) { }
        r = -ETIMEDOUT;
        if (timeout) {
            int sr = ets_ds_start_sign(req->msg, params);
            if (sr != 0) r = -EIO;
            else {
                timeout = 200000;
                while (ets_ds_is_busy() && --timeout) { }
                if (timeout) r = ets_ds_finish_sign(ctx->sig, params);
            }
        }
        ets_ds_disable();
        ets_hmac_invalidate_downstream(EFUSE_KEY_PURPOSE_HMAC_DOWN_DS);
    }
    ets_hmac_disable();
    pm_runtime_put(DYAD_PM_RSA);
    pm_runtime_put(DYAD_PM_AES);
    pm_runtime_put(DYAD_PM_SHA);
    spin_unlock_irqrestore(&crypto_hw_lock, irq);
    accel_mark_idle(ACCEL_DS);

    if (r == -ETIMEDOUT) return r;
    if (r != 0) { ctx->sig_len = 0; return -EIO; }
    ctx->sig_len = req->rsa_bits / 8u;
    return (ssize_t)n;
}

static ssize_t ds_read(void *priv, struct vfs_file *f, void *buf, size_t n)
{
    (void)priv;
    struct ds_ctx *ctx = f->priv;
    if (!ctx || !buf) return -EINVAL;
    size_t cp = MIN(n, ctx->sig_len);
    memcpy(buf, ctx->sig, cp);
    return (ssize_t)cp;
}

static const struct dev_ops ds_ops = { .open = ds_open, .close = ds_close, .write = ds_write, .read = ds_read };

static int ds_dev_init(void)
{
    return dev_register("ds", &ds_ops, NULL, DEV_F_LOCAL_ONLY);
}
driver_initcall(ds_dev_init);
