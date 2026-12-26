/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <dyad/kernel.h>
#include <dyad/dev.h>
#include <dyad/power.h>
#include <uapi/dyad/ioctl.h>
#include "../arch/xtensa/regs.h"

extern int sha256_digest(const void *buf, size_t size, uint8_t digest[32]);

#define RNG_RCT_CUTOFF 8u
#define RNG_APT_WINDOW 64u
#define RNG_APT_CUTOFF 16u

static uint32_t rng_bytes = 0;
static uint32_t rng_health_fail = 0;
static uint32_t rng_last_sample = 0;
static uint32_t rng_rct_run = 0;
static uint32_t rng_apt_first = 0;
static uint32_t rng_apt_count = 0;
static uint32_t rng_apt_seen = 0;
static uint8_t  rng_pool[32];
static uint32_t rng_pool_ctr = 0;

/* NIST SP 800-90B repetition count + adaptive proportion health tests */
static void rng_health_check(uint32_t sample)
{
    if (rng_apt_seen == 0 && rng_rct_run == 0) {
        rng_last_sample = sample;
        rng_rct_run = 1;
        rng_apt_first = sample;
        rng_apt_count = 1;
        rng_apt_seen = 1;
        return;
    }
    if (sample == rng_last_sample) {
        if (++rng_rct_run >= RNG_RCT_CUTOFF) rng_health_fail++;
    } else {
        rng_last_sample = sample;
        rng_rct_run = 1;
    }
    if (sample == rng_apt_first) {
        if (++rng_apt_count >= RNG_APT_CUTOFF) rng_health_fail++;
    }
    if (++rng_apt_seen >= RNG_APT_WINDOW) {
        rng_apt_first = sample;
        rng_apt_count = 1;
        rng_apt_seen = 1;
    }
}

#include <dyad/sync.h>
#include <dyad/accel.h>

static spinlock_t rng_lock = SPINLOCK_INIT;
static uint32_t rng_wireless_entropy = 0;
static bool rng_rf_active = false;
static bool rng_sar_busy = false;

void rng_set_rf_active(bool active) { rng_rf_active = active; }
void rng_set_saradc_active(bool active) { rng_sar_busy = active; }

void rng_feed_entropy(uint32_t sample)
{
    uint32_t irq = spin_lock_irqsave(&rng_lock);
    rng_wireless_entropy ^= sample;
    for (int i = 0; i < 4; i++)
        rng_pool[(rng_pool_ctr + (uint32_t)i) & 31u] ^= (uint8_t)(sample >> (i * 8));
    rng_pool_ctr++;
    spin_unlock_irqrestore(&rng_lock, irq);
}

static void rng_entropy_sar_set(bool on)
{
    if (on) {
        pm_runtime_get(DYAD_PM_SARADC);
        REG_SET_BIT(SENS_SAR_POWER_XPD_REG, BIT(31) | (3u << 29));
        REG_SET_BIT(APB_SARADC_CTRL_REG, BIT(0));
    } else {
        REG_CLR_BIT(APB_SARADC_CTRL_REG, BIT(0));
        REG_CLR_BIT(SENS_SAR_POWER_XPD_REG, 3u << 29);
        pm_runtime_put(DYAD_PM_SARADC);
    }
}

void rng_stats_local(bool *ok, uint32_t *bytes, uint32_t *health_fail)
{
    uint32_t irq = spin_lock_irqsave(&rng_lock);
    uint32_t b = rng_bytes;
    uint32_t hf = rng_health_fail;
    spin_unlock_irqrestore(&rng_lock, irq);
    if (ok) *ok = CONFIG_VERIFIED_RNG_ENTROPY && (hf == 0);
    if (bytes) *bytes = b;
    if (health_fail) *health_fail = hf;
}

int rng_fill_local(void *buf, size_t len)
{
    if (!buf) return -EINVAL;
    if (!len) return 0;
    if (!CONFIG_VERIFIED_RNG_ENTROPY) return -EOPNOTSUPP;
    if (rng_health_fail >= 3u) return -EIO; /* fail-closed on persistent health test failure */
    accel_mark_busy(ACCEL_RNG);
    bool manage_sar = !rng_sar_busy;
    if (manage_sar) rng_entropy_sar_set(true);
    uint8_t *p = buf;
    while (len > 0) {
        uint8_t in[44], out[32];
        uint32_t irq = spin_lock_irqsave(&rng_lock);
        memcpy(in, rng_pool, 32);
        uint32_t raw = REG_READ(WDEV_RND_REG);
        rng_health_check(raw);
        uint32_t ctr = ++rng_pool_ctr;
        uint32_t went = rng_wireless_entropy;
        spin_unlock_irqrestore(&rng_lock, irq);
        memcpy(in + 32, &raw, 4);
        memcpy(in + 36, &ctr, 4);
        memcpy(in + 40, &went, 4);
        if (sha256_digest(in, sizeof(in), out) < 0) {
            explicit_bzero(in, sizeof(in));
            if (manage_sar) rng_entropy_sar_set(false);
            accel_mark_idle(ACCEL_RNG);
            return -EIO;
        }
        size_t cp = MIN(len, 16u);
        irq = spin_lock_irqsave(&rng_lock);
        for (size_t i = 0; i < 32; i++) rng_pool[i] ^= out[i];
        rng_bytes += (uint32_t)cp;
        spin_unlock_irqrestore(&rng_lock, irq);
        memcpy(p, out, cp);
        explicit_bzero(in, sizeof(in));
        explicit_bzero(out, sizeof(out));
        p += cp;
        len -= cp;
    }
    if (manage_sar) rng_entropy_sar_set(false);
    accel_mark_idle(ACCEL_RNG);
    return 0;
}

int rng_fill(void *buf, size_t len)
{
    return rng_fill_local(buf, len);
}

static struct { uint32_t avail_bits, max_bits, extracted_bytes, health_fails; uint8_t pred_resist, active_src; uint16_t rsv; } g_rng_acct = { 256u, 4096u, 0u, 0u, 0u, 2u, 0u };

static ssize_t rng_read(void *priv, struct vfs_file *f, void *buf, size_t n)
{
    (void)priv; (void)f;
    extern int rng_acct_add(void *a, uint32_t bits);
    extern int rng_acct_take(void *a, uint32_t bytes, bool nonblock);
    int r = rng_fill(buf, n);
    if (r >= 0) {
        (void)rng_acct_add(&g_rng_acct, (uint32_t)(n * 8u));
        (void)rng_acct_take(&g_rng_acct, (uint32_t)n, true);
    }
    return (r < 0) ? r : (ssize_t)n;
}

static int rng_ioctl(void *priv, struct vfs_file *f, uint32_t cmd, void *arg)
{
    (void)priv; (void)f;
    if (cmd == DYAD_RNG_STATS && arg) {
        struct dyad_rng_stats *st = arg;
        uint32_t irq = spin_lock_irqsave(&rng_lock);
        st->bytes = rng_bytes;
        st->health_fail = rng_health_fail;
        spin_unlock_irqrestore(&rng_lock, irq);
        g_rng_acct.health_fails = st->health_fail;
        if (!CONFIG_VERIFIED_RNG_ENTROPY || st->health_fail >= 3u) st->source = 0;
        else st->source = rng_rf_active ? 1 : 2; /* 1=RF+SAR, 2=SAR-only */
        return 0;
    }
    return -ENOTTY;
}

static const struct dev_ops rng_ops = { .read = rng_read, .ioctl = rng_ioctl };

static int rng_dev_init(void)
{
    dev_register("random", &rng_ops, NULL, DEV_F_POOLABLE);
    return dev_register("urandom", &rng_ops, NULL, DEV_F_POOLABLE);
}
driver_initcall(rng_dev_init);
