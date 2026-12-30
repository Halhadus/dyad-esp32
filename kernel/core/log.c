/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <dyad/kernel.h>
#include <dyad/log.h>
#include <dyad/sync.h>
#include <dyad/time.h>
#include <dyad/host.h>
#include <dyad/dev.h>
#include <uapi/dyad/ioctl.h>

extern int uart0_write(const char *s, size_t n);
extern int usb_cdc_write_bytes(const char *s, size_t n, bool raw);
extern bool uart0_is_app_owned(void);
extern bool uart0_is_raw(void);
extern bool usb_cdc_is_app_owned(void);
extern bool usb_cdc_is_raw(void);
extern bool host_channel_is_binary(bool uart);

static char log_ring[CONFIG_LOG_RING_SIZE];
static size_t log_head, log_used;
static spinlock_t log_lock = SPINLOCK_INIT;
static bool klog_uart0_en = true;
static bool klog_usb_en = (CONFIG_USB_LOG_MIRROR != 0);
static int klog_level = CONFIG_LOG_LEVEL;
static int klog_mode = CONFIG_LOG_MODE;
static uint32_t klog_subsys_mask = CONFIG_LOG_SUBSYS_MASK;
static uint32_t klog_total = 0;
static uint32_t klog_dropped = 0;
static uint32_t klog_lvl_cnt[10];

/* Persistent tail across soft resets in RTC NOINIT memory */
#ifndef HOST_TEST
static RTC_NOINIT_ATTR struct {
    uint32_t magic;
    uint32_t head;
    char     buf[CONFIG_LOG_RTC_TAIL];
} rtc_log;
#else
static struct {
    uint32_t magic;
    uint32_t head;
    char     buf[CONFIG_LOG_RTC_TAIL];
} rtc_log;
#endif
#define RTC_LOG_MAGIC 0x444c4f47u /* "DLOG" */

static const char *const subsys_names[LOG_SUB_COUNT] = {
    [LOG_SUB_CORE]    = "core",
    [LOG_SUB_BOOT]    = "boot",
    [LOG_SUB_SCHED]   = "sched",
    [LOG_SUB_MM]      = "mm",
    [LOG_SUB_IRQ]     = "irq",
    [LOG_SUB_GDMA]    = "gdma",
    [LOG_SUB_PM]      = "pm",
    [LOG_SUB_THERMAL] = "thermal",
    [LOG_SUB_TIMER]   = "timer",
    [LOG_SUB_VFS]     = "vfs",
    [LOG_SUB_BLK]     = "blk",
    [LOG_SUB_SPI]     = "spi",
    [LOG_SUB_UART]    = "uart",
    [LOG_SUB_I2C]     = "i2c",
    [LOG_SUB_I2S]     = "i2s",
    [LOG_SUB_LCD]     = "lcd",
    [LOG_SUB_ADC]     = "adc",
    [LOG_SUB_PWM]     = "pwm",
    [LOG_SUB_PCNT]    = "pcnt",
    [LOG_SUB_RMT]     = "rmt",
    [LOG_SUB_SDMMC]   = "sdmmc",
    [LOG_SUB_TWAI]    = "twai",
    [LOG_SUB_USB]     = "usb",
    [LOG_SUB_CRYPTO]  = "crypto",
    [LOG_SUB_ULP]     = "ulp",
    [LOG_SUB_RADIO]   = "radio",
    [LOG_SUB_IPC]     = "ipc",
    [LOG_SUB_SEC]     = "sec",
    [LOG_SUB_ACCEL]   = "accel",
    [LOG_SUB_DEV]     = "dev",
    [LOG_SUB_RGROUP]  = "rgroup",
    [LOG_SUB_AUDIT]   = "audit",
};

const char *klog_subsys_name(int id)
{
    if (id < 0 || id >= LOG_SUB_COUNT) return "core";
    return subsys_names[id];
}

int klog_subsys_from_tag(const char *tag)
{
    if (!tag || !*tag) return LOG_SUB_CORE;
    if (strcmp(tag, "dyad") == 0 || strcmp(tag, "init") == 0) return LOG_SUB_BOOT;
    if (strcmp(tag, "pms") == 0 || strcmp(tag, "crash") == 0) return LOG_SUB_SEC;
    if (strcmp(tag, "fs") == 0 || strcmp(tag, "lfs") == 0) return LOG_SUB_VFS;
    if (strcmp(tag, "aes") == 0 || strcmp(tag, "sha") == 0 ||
        strcmp(tag, "rsa") == 0 || strcmp(tag, "hmac") == 0 ||
        strcmp(tag, "ds") == 0 || strcmp(tag, "rng") == 0) return LOG_SUB_CRYPTO;
    if (strcmp(tag, "can") == 0) return LOG_SUB_TWAI;
    if (strcmp(tag, "audio") == 0) return LOG_SUB_I2S;
    if (strcmp(tag, "touch") == 0) return LOG_SUB_ADC;
    if (strcmp(tag, "ledc") == 0 || strcmp(tag, "mcpwm") == 0) return LOG_SUB_PWM;
    if (strcmp(tag, "wdt") == 0 || strcmp(tag, "gpt") == 0 || strcmp(tag, "rtc") == 0) return LOG_SUB_TIMER;
    if (strcmp(tag, "resbal") == 0) return LOG_SUB_ACCEL;
    for (int i = 0; i < LOG_SUB_COUNT; i++) {
        if (strcmp(tag, subsys_names[i]) == 0) return i;
    }
    return LOG_SUB_CORE;
}

void klog_set_level(int level)
{
    if (level < LOG_OFF) level = LOG_OFF;
    if (level > LOG_TRACE) level = LOG_TRACE;
    uint32_t f = spin_lock_irqsave(&log_lock);
    klog_level = level;
    spin_unlock_irqrestore(&log_lock, f);
}

int klog_get_level(void) { return klog_level; }

void klog_set_mode(int mode)
{
    if (mode < LOG_MODE_QUIET) mode = LOG_MODE_QUIET;
    if (mode > LOG_MODE_TRACE) mode = LOG_MODE_TRACE;
    uint32_t f = spin_lock_irqsave(&log_lock);
    klog_mode = mode;
    switch (mode) {
    case LOG_MODE_QUIET:   klog_level = LOG_ERR; break;
    case LOG_MODE_NORMAL:  klog_level = LOG_INFO; break;
    case LOG_MODE_VERBOSE: klog_level = LOG_DEBUG; klog_subsys_mask = 0xffffffffu; break;
    case LOG_MODE_DEBUG:   klog_level = LOG_DEBUG; klog_subsys_mask = 0xffffffffu; break;
    case LOG_MODE_TRACE:   klog_level = LOG_TRACE; klog_subsys_mask = 0xffffffffu; break;
    }
    spin_unlock_irqrestore(&log_lock, f);
}

int klog_get_mode(void) { return klog_mode; }

void klog_set_subsys_mask(uint32_t mask)
{
    uint32_t f = spin_lock_irqsave(&log_lock);
    klog_subsys_mask = mask;
    spin_unlock_irqrestore(&log_lock, f);
}

uint32_t klog_get_subsys_mask(void) { return klog_subsys_mask; }

void klog_set_subsys_enabled(const char *name, bool enabled)
{
    if (!name) return;
    if (strcmp(name, "all") == 0) {
        klog_set_subsys_mask(enabled ? 0xffffffffu : 0u);
        return;
    }
    int id = klog_subsys_from_tag(name);
    uint32_t f = spin_lock_irqsave(&log_lock);
    if (enabled) klog_subsys_mask |= BIT((uint32_t)id);
    else klog_subsys_mask &= ~BIT((uint32_t)id);
    spin_unlock_irqrestore(&log_lock, f);
}

static char klog_level_char(int level)
{
    static const char map[9] = { 'M', 'A', 'C', 'E', 'W', 'N', 'I', 'D', 'T' };
    if (level < 0) return 'M';
    if (level > 8) return 'T';
    return map[level];
}

void klog_set_console(bool uart0_en, bool usb_en)
{
    uint32_t f = spin_lock_irqsave(&log_lock);
    klog_uart0_en = uart0_en;
    klog_usb_en = usb_en;
    spin_unlock_irqrestore(&log_lock, f);
}

void klog_get_console(bool *uart0_en, bool *usb_en)
{
    uint32_t f = spin_lock_irqsave(&log_lock);
    if (uart0_en) *uart0_en = klog_uart0_en;
    if (usb_en) *usb_en = klog_usb_en;
    spin_unlock_irqrestore(&log_lock, f);
}

void klog_clear(void)
{
    uint32_t f = spin_lock_irqsave(&log_lock);
    log_used = 0;
    klog_dropped = 0;
    klog_total = 0;
    memset(klog_lvl_cnt, 0, sizeof(klog_lvl_cnt));
    spin_unlock_irqrestore(&log_lock, f);
}

static void rtc_tail_push(const char *s, size_t n)
{
    if (rtc_log.magic != RTC_LOG_MAGIC) {
        rtc_log.magic = RTC_LOG_MAGIC;
        rtc_log.head = 0;
        memset(rtc_log.buf, 0, sizeof(rtc_log.buf));
    }
    size_t keep = MIN(n, sizeof(rtc_log.buf));
    size_t pos = (rtc_log.head + n - keep) % sizeof(rtc_log.buf);
    size_t first = MIN(keep, sizeof(rtc_log.buf) - pos);
    s += n - keep;
    memcpy(rtc_log.buf + pos, s, first);
    if (keep > first) memcpy(rtc_log.buf, s + first, keep - first);
    rtc_log.head += (uint32_t)n;
}

size_t klog_rtc_tail_read(char *buf, size_t n)
{
    if (!buf || !n || rtc_log.magic != RTC_LOG_MAGIC) return 0;
    uint32_t head = rtc_log.head;
    size_t avail = MIN((size_t)head, MIN(n, (size_t)CONFIG_LOG_RTC_TAIL));
    size_t start = (size_t)head - avail;
    size_t pos = start % sizeof(rtc_log.buf);
    size_t first = MIN(avail, sizeof(rtc_log.buf) - pos);
    memcpy(buf, rtc_log.buf + pos, first);
    if (avail > first) memcpy(buf + first, rtc_log.buf, avail - first);
    return avail;
}

void klog_rtc_tail_clear(void)
{
    rtc_log.magic = RTC_LOG_MAGIC;
    rtc_log.head = 0;
    memset(rtc_log.buf, 0, sizeof(rtc_log.buf));
}

void klog_write_raw(const char *s, size_t n)
{
    if (!s || !n) return;
    const char *orig_s = s;
    size_t orig_n = n;
    uint32_t f = spin_lock_irqsave(&log_lock);
    size_t added = MIN(n, CONFIG_LOG_RING_SIZE - log_used);
    log_used += added;
    klog_dropped += (uint32_t)(n - added);
    if (n > CONFIG_LOG_RING_SIZE) {
        s += n - CONFIG_LOG_RING_SIZE;
        log_head += n - CONFIG_LOG_RING_SIZE;
        n = CONFIG_LOG_RING_SIZE;
    }
    size_t pos = log_head % CONFIG_LOG_RING_SIZE;
    size_t first = MIN(n, CONFIG_LOG_RING_SIZE - pos);
    memcpy(log_ring + pos, s, first);
    if (n > first) memcpy(log_ring, s + first, n - first);
    log_head += n;
    rtc_tail_push(orig_s, orig_n);
    bool tx_uart = klog_uart0_en;
    bool tx_usb = klog_usb_en;
    spin_unlock_irqrestore(&log_lock, f);
    if (tx_uart && !uart0_is_app_owned() && !uart0_is_raw() && !host_channel_is_binary(true))
        uart0_write(orig_s, orig_n);
    if (tx_usb && !usb_cdc_is_app_owned() && !usb_cdc_is_raw() && !host_channel_is_binary(false))
        usb_cdc_write_bytes(orig_s, orig_n, false);
}

size_t klog_read(size_t *cursor, char *buf, size_t n)
{
    if (!cursor || !buf || !n) return 0;
    uint32_t f = spin_lock_irqsave(&log_lock);
    size_t head = log_head;
    size_t cur = *cursor;
    if (head - cur > log_used) cur = head - log_used;
    size_t avail = MIN(head - cur, n);
    if (avail) {
        size_t pos = cur % CONFIG_LOG_RING_SIZE;
        size_t first = MIN(avail, CONFIG_LOG_RING_SIZE - pos);
        memcpy(buf, log_ring + pos, first);
        if (avail > first) memcpy(buf + first, log_ring, avail - first);
        *cursor = cur + avail;
    }
    spin_unlock_irqrestore(&log_lock, f);
    return avail;
}

size_t klog_snapshot_tail(char *buf, size_t max)
{
    if (!buf || !max) return 0;
    size_t head = log_head;
    size_t avail = MIN(log_used, max);
    size_t start = head - avail;
    size_t pos = start % CONFIG_LOG_RING_SIZE;
    size_t first = MIN(avail, CONFIG_LOG_RING_SIZE - pos);
    memcpy(buf, log_ring + pos, first);
    if (avail > first) memcpy(buf + first, log_ring, avail - first);
    return avail;
}

void klog_get_stats(struct dyad_log_stats *out)
{
    if (!out) return;
    uint32_t f = spin_lock_irqsave(&log_lock);
    out->total_logged = klog_total;
    out->dropped = klog_dropped;
    out->ring_bytes = (uint32_t)log_used;
    out->ring_cap = CONFIG_LOG_RING_SIZE;
    memcpy(out->level_counts, klog_lvl_cnt, sizeof(klog_lvl_cnt));
    out->subsys_mask = klog_subsys_mask;
    out->level = klog_level;
    out->mode = klog_mode;
    spin_unlock_irqrestore(&log_lock, f);
}

int klog_format_stats(char *buf, size_t n)
{
    struct dyad_log_stats st;
    klog_get_stats(&st);
    static const char *const modes[] = { "quiet", "normal", "verbose", "debug", "trace" };
    const char *m = (st.mode >= 0 && st.mode <= 4) ? modes[st.mode] : "custom";
    return snprintf(buf, n,
        "mode=%s level=%d mask=0x%08x total=%u dropped=%u ring=%u/%u\n"
        "emerg=%u alert=%u crit=%u err=%u warn=%u notice=%u info=%u debug=%u trace=%u\n",
        m, st.level, (unsigned)st.subsys_mask,
        (unsigned)st.total_logged, (unsigned)st.dropped,
        (unsigned)st.ring_bytes, (unsigned)st.ring_cap,
        (unsigned)st.level_counts[0], (unsigned)st.level_counts[1],
        (unsigned)st.level_counts[2], (unsigned)st.level_counts[3],
        (unsigned)st.level_counts[4], (unsigned)st.level_counts[5],
        (unsigned)st.level_counts[6], (unsigned)st.level_counts[7],
        (unsigned)st.level_counts[8]);
}

int vklog(int level, const char *tag, const char *fmt, va_list ap)
{
    if (klog_level < 0 || level > klog_level) return 0;
    int sub = klog_subsys_from_tag(tag);
    if (level > LOG_ERR && !(klog_subsys_mask & BIT((uint32_t)sub))) return 0;

    klog_total++;
    if (level >= 0 && level <= 8) klog_lvl_cnt[level]++;

    char buf[320];
    uint64_t us = (uint64_t)ktime_get_us();
    int off;
    if (klog_mode >= LOG_MODE_DEBUG) {
        off = snprintf(buf, sizeof(buf), "[%u.%06u][c%d][%c][%s/%s][#%u] ",
                       (unsigned)(us / 1000000u), (unsigned)(us % 1000000u),
                       cpu_id(), klog_level_char(level),
                       klog_subsys_name(sub), tag ? tag : "k", (unsigned)klog_total);
    } else {
        uint64_t ms = us / 1000u;
        off = snprintf(buf, sizeof(buf), "[%u.%03u][c%d][%c][%s] ",
                       (unsigned)(ms / 1000u), (unsigned)(ms % 1000u),
                       cpu_id(), klog_level_char(level), tag ? tag : "k");
    }
    if (off < 0) off = 0;
    if (off < (int)sizeof(buf) - 2) {
        int m = vsnprintf(buf + off, sizeof(buf) - (size_t)off - 2, fmt, ap);
        if (m > 0) off += m;
    }
    if (off > (int)sizeof(buf) - 2) off = (int)sizeof(buf) - 2;
    buf[off++] = '\n';
    buf[off] = '\0';
    klog_write_raw(buf, (size_t)off);
    return off;
}

int klog(int level, const char *tag, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int r = vklog(level, tag, fmt, ap);
    va_end(ap);
    return r;
}

int printk(const char *fmt, ...)
{
    char buf[256];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n <= 0) return 0;
    if (n > (int)sizeof(buf) - 1) n = (int)sizeof(buf) - 1;
    klog_write_raw(buf, (size_t)n);
    return n;
}

#ifndef HOST_TEST
static ssize_t klog_dev_read(void *priv, struct vfs_file *f, void *buf, size_t n)
{
    (void)priv;
    size_t cur = (size_t)f->pos;
    size_t r = klog_read(&cur, buf, n);
    f->pos = (off_t)cur;
    return (ssize_t)r;
}

static int klog_dev_ioctl(void *priv, struct vfs_file *f, uint32_t cmd, void *arg)
{
    (void)priv; (void)f;
    if (!arg) return -EINVAL;
    if (cmd == DYAD_LOG_SET_CTL) {
        const struct dyad_log_ctl *c = arg;
        klog_set_mode(c->mode);
        klog_set_level(c->level);
        klog_set_subsys_mask(c->subsys_mask);
        return 0;
    }
    if (cmd == DYAD_LOG_GET_CTL) {
        struct dyad_log_ctl *c = arg;
        c->level = klog_get_level();
        c->mode = klog_get_mode();
        c->subsys_mask = klog_get_subsys_mask();
        return 0;
    }
    return -ENOTTY;
}

static const struct dev_ops klog_dev_ops = { .read = klog_dev_read, .ioctl = klog_dev_ioctl };
static int klog_dev_init(void)
{
    return dev_register("klog", &klog_dev_ops, NULL, DEV_F_LOCAL_ONLY);
}
driver_initcall(klog_dev_init);
#endif
