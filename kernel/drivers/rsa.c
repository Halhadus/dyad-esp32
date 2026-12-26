/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <dyad/kernel.h>
#include <dyad/dev.h>
#include <dyad/power.h>
#include <dyad/mm.h>
#include <dyad/sync.h>
#include <dyad/accel.h>
#include <uapi/dyad/ioctl.h>
#include "../arch/xtensa/regs.h"

struct rsa_result { uint32_t data[256]; size_t bytes; };

static uint32_t rsa_compute_mdash(uint32_t m0)
{
    uint32_t t = 1u;
    uint32_t two_k = m0;
    for (int i = 0; i < 5; i++) {
        t = t * (2u - two_k * t);
    }
    return 0u - t;
}

static int rsa_open(void *priv, struct vfs_file *f, int flags)
{
    (void)priv; (void)flags;
    f->priv = kzalloc(sizeof(struct rsa_result), MEM_INTERNAL);
    return f->priv ? 0 : -ENOMEM;
}

static int rsa_close(void *priv, struct vfs_file *f)
{
    (void)priv;
    if (f->priv) {
        explicit_bzero(f->priv, sizeof(struct rsa_result));
        kfree(f->priv);
        f->priv = NULL;
    }
    return 0;
}

XIP_TEXT int rsa_oneshot_local(const void *buf, size_t n, uint32_t *out, size_t *out_bytes)
{
    if (!buf || ((uintptr_t)buf & 3u) || n < sizeof(struct dyad_mpi_req) || !out || !out_bytes)
        return -EINVAL;
    const struct dyad_mpi_req *req = buf;
    bool is_mul = (req->op == DYAD_MPI_MUL);
    if (req->op > DYAD_MPI_MUL || req->words == 0 || req->words > (is_mul ? 64u : 128u)) return -EINVAL;
    bool need_m = (req->op == DYAD_MPI_MODEXP || req->op == DYAD_MPI_MODMUL);
    size_t op_bytes = (size_t)req->words * 4u;
    if (n < sizeof(*req) + op_bytes * (need_m ? 3u : 2u)) return -EINVAL;

    static uint32_t r2_buf[128];
    resbal_mark_busy(RES_RSA);
    uint32_t fl = spin_lock_irqsave(&crypto_hw_lock);
    *out_bytes = 0;
    pm_runtime_get(DYAD_PM_RSA);
    REG_SET_BIT(SYSTEM_PERIP_CLK_EN1_REG, SYSTEM_CLK_EN_CRYPTO_RSA);
    memw();
    REG_CLR_BIT(SYSTEM_PERIP_RST_EN1_REG, SYSTEM_CLK_EN_CRYPTO_RSA);
    memw();
    REG_CLR_BIT(SYSTEM_RSA_PD_CTRL_REG, SYSTEM_RSA_MEM_PD);
    memw();
    unsigned timeout = 200000;
    while (REG_READ(RSA_QUERY_CLEAN_REG) == 0 && --timeout) { }
    int rc = -ETIMEDOUT;
    if (!timeout) goto done;

    REG_WRITE(RSA_CLEAR_INT_REG, 1);
    uint32_t hw_words = is_mul ? (uint32_t)(req->words * 2u) : (uint32_t)req->words;
    REG_WRITE(RSA_MODE_REG, hw_words - 1u);
    REG_WRITE(RSA_CONSTANT_TIME_REG, 1);
    REG_WRITE(RSA_SEARCH_OPEN_REG, 0);

    const uint32_t *ops = (const uint32_t *)((const uint8_t *)buf + sizeof(*req));
    for (uint16_t i = 0; i < req->words; i++) {
        REG_WRITE(RSA_X_MEM + i * 4u, ops[i]);
        if (is_mul) {
            REG_WRITE(RSA_X_MEM + (req->words + i) * 4u, 0);
            REG_WRITE(RSA_Z_MEM + i * 4u, 0);
            REG_WRITE(RSA_Z_MEM + (req->words + i) * 4u, ops[req->words + i]);
        } else {
            REG_WRITE(RSA_Y_MEM + i * 4u, ops[req->words + i]);
        }
        if (need_m) REG_WRITE(RSA_M_MEM + i * 4u, ops[req->words * 2u + i]);
    }
    if (need_m) {
        const uint32_t *m = ops + req->words * 2u;
        uint32_t m0 = m[0];
        if ((m0 & 1u) == 0) { rc = -EINVAL; goto done; }
        REG_WRITE(RSA_M_PRIME_REG, rsa_compute_mdash(m0));
        if (req->words > 128u) { rc = -EINVAL; goto done; }
        memset(r2_buf, 0, op_bytes);
        r2_buf[0] = 1u;
        uint32_t bits = (uint32_t)req->words * 64u;
        for (uint32_t b = 0; b < bits; b++) {
            uint32_t carry = 0;
            for (uint16_t i = 0; i < req->words; i++) {
                uint32_t next = r2_buf[i] >> 31;
                r2_buf[i] = (r2_buf[i] << 1) | carry;
                carry = next;
            }
            bool ge = carry != 0;
            if (!ge) {
                for (int i = (int)req->words - 1; i >= 0; i--) {
                    if (r2_buf[i] != m[i]) { ge = r2_buf[i] > m[i]; break; }
                    if (i == 0) ge = true;
                }
            }
            if (ge) {
                uint32_t borrow = 0;
                for (uint16_t i = 0; i < req->words; i++) {
                    uint64_t diff = (uint64_t)r2_buf[i] - m[i] - borrow;
                    r2_buf[i] = (uint32_t)diff;
                    borrow = (diff >> 63) & 1u;
                }
            }
        }
        for (uint16_t i = 0; i < req->words; i++) REG_WRITE(RSA_Z_MEM + i * 4u, r2_buf[i]);
    }
    memw();

    if (req->op == DYAD_MPI_MODEXP) REG_WRITE(RSA_MODEXP_START_REG, 1);
    else if (req->op == DYAD_MPI_MODMUL) REG_WRITE(RSA_MOD_MULT_START_REG, 1);
    else REG_WRITE(RSA_MULT_START_REG, 1);
    memw();

    timeout = 2000000;
    while (REG_READ(RSA_QUERY_IDLE_REG) == 0 && --timeout) { }
    if (!timeout) goto done;
    memw();
    size_t ob = op_bytes * (need_m ? 1u : 2u);
    for (size_t i = 0; i < ob / 4u; i++)
        out[i] = REG_READ(RSA_Z_MEM + i * 4u);
    REG_WRITE(RSA_CLEAR_INT_REG, 1);
    *out_bytes = ob;
    rc = 0;
done:
    if (rc < 0 && rc != -EINVAL) {
        REG_SET_BIT(SYSTEM_PERIP_RST_EN1_REG, SYSTEM_CLK_EN_CRYPTO_RSA);
        memw();
        REG_CLR_BIT(SYSTEM_PERIP_RST_EN1_REG, SYSTEM_CLK_EN_CRYPTO_RSA);
        memw();
    }
    pm_runtime_put(DYAD_PM_RSA);
    spin_unlock_irqrestore(&crypto_hw_lock, fl);
    resbal_mark_idle(RES_RSA);
    return rc;
}

static ssize_t rsa_write(void *priv, struct vfs_file *f, const void *buf, size_t n)
{
    (void)priv;
    struct rsa_result *result = f->priv;
    if (!result) return -EBADF;
    if (!buf || ((uintptr_t)buf & 3u) || n < sizeof(struct dyad_mpi_req)) return -EINVAL;
    int rc = rsa_oneshot_local(buf, n, result->data, &result->bytes);
    return rc < 0 ? rc : (ssize_t)n;
}

static ssize_t rsa_read(void *priv, struct vfs_file *f, void *buf, size_t n)
{
    (void)priv;
    struct rsa_result *result = f->priv;
    if (!result) return -EBADF;
    if (!buf) return -EINVAL;
    size_t bytes = MIN(n, result->bytes);
    memcpy(buf, result->data, bytes);
    return (ssize_t)bytes;
}

static const struct dev_ops rsa_ops = { .open = rsa_open, .close = rsa_close, .write = rsa_write, .read = rsa_read };

static int rsa_dev_init(void)
{
    return dev_register("rsa", &rsa_ops, NULL, DEV_F_POOLABLE);
}
driver_initcall(rsa_dev_init);
