/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <dyad/app.h>
#include "bench_gdma.h"
#include "bench_common.h"

static uint32_t monotonic_us(void)
{
    struct dyad_timespec ts = {0};
    if (dyad_syscall(SYS_clock_gettime, DYAD_CLOCK_MONOTONIC, (long)&ts, 0, 0, 0, 0) < 0) return 0;
    return (uint32_t)ts.tv_sec * 1000000u + (uint32_t)ts.tv_nsec / 1000u;
}

static void spin_ms(uint32_t ms)
{
    struct dyad_timespec ts = { .tv_sec = 0, .tv_nsec = (int32_t)(ms * 1000000u) };
    dyad_syscall(SYS_nanosleep, (long)&ts, 0, 0, 0, 0, 0);
}

static int timer_uio_reg(int fd, uint32_t off, uint32_t *value, int write)
{
    struct dyad_uio_reg reg = { .offset = off, .value = *value };
    int rc = dyad_ioctl(fd, write ? DYAD_UIO_REG_WRITE : DYAD_UIO_REG_READ, &reg);
    if (rc == 0) *value = reg.value;
    return rc;
}

static int test_uio_irq(void)
{
    int fd = dyad_open("/dev/uio/systimer", DYAD_O_RDWR, 0);
    if (fd < 0) return 0;
    struct dyad_uio_info info;
    uint32_t op = 1u << 30, hi = 0, lo = 0, zero = 0, one = 1, irq = 1;
    struct dyad_uio_reg ena = { .offset = 0x64, .mask = 1, .value = 1 };
    struct dyad_uio_reg work = { .offset = 0x00, .mask = 1u << 24, .value = 1u << 24 };
    int claimed = dyad_ioctl(fd, DYAD_UIO_CLAIM, &info) == 0;
    long waited = -DYAD_EINVAL;
    uint32_t raw = 0;
    int ok = claimed &&
             timer_uio_reg(fd, 0x04, &op, 1) == 0;
    for (unsigned i = 0; ok && i < 100; i++) {
        ok = timer_uio_reg(fd, 0x04, &op, 0) == 0;
        if (op & (1u << 29)) break;
    }
    ok = ok && (op & (1u << 29)) && timer_uio_reg(fd, 0x40, &hi, 0) == 0 &&
         timer_uio_reg(fd, 0x44, &lo, 0) == 0;
    uint32_t target = lo + 800000u;
    hi = (hi + (target < lo)) & 0xfffffu;
    ok = ok && timer_uio_reg(fd, 0x1c, &hi, 1) == 0 &&
         timer_uio_reg(fd, 0x20, &target, 1) == 0 &&
         timer_uio_reg(fd, 0x34, &zero, 1) == 0 &&
         timer_uio_reg(fd, 0x50, &one, 1) == 0 &&
         timer_uio_reg(fd, 0x6c, &one, 1) == 0 &&
         dyad_ioctl(fd, DYAD_UIO_IRQ_ENABLE, &irq) == 0 &&
         dyad_ioctl(fd, DYAD_UIO_REG_WRITE, &ena) == 0 &&
         dyad_ioctl(fd, DYAD_UIO_REG_WRITE, &work) == 0;
    if (ok) waited = dyad_syscall(SYS_uio_wait, fd, 200, 0, 0, 0, 0);
    if (claimed) {
        timer_uio_reg(fd, 0x68, &raw, 0);
        work.value = 0;
        ena.value = 0;
        dyad_ioctl(fd, DYAD_UIO_REG_WRITE, &work);
        dyad_ioctl(fd, DYAD_UIO_REG_WRITE, &ena);
        timer_uio_reg(fd, 0x6c, &one, 1);
        dyad_ioctl(fd, DYAD_UIO_IRQ_ENABLE, &zero);
        dyad_ioctl(fd, DYAD_UIO_RELEASE, 0);
    }
    dyad_close(fd);
    if (waited != 1) log_kv("uio_irq_detail", 0, "wait_errno", (uint32_t)(-waited), "raw", raw);
    return ok && waited == 1;
}

static unsigned dsp_context_ok[2];

static void dsp_context_worker(void *arg)
{
    unsigned index = (unsigned)(uintptr_t)arg;
    int fd = dyad_open("/dev/dsp", DYAD_O_RDONLY, 0);
    if (fd < 0) return;
    uint32_t pattern[4] __attribute__((aligned(16))) = {
        0x3f800000u + index, index + 2u, index + 3u, index + 4u
    };
    uint32_t result[4] __attribute__((aligned(16)));
    uint32_t fp;
    uintptr_t src = (uintptr_t)pattern, dst = (uintptr_t)result;
    __asm__ volatile("wfr f0, %1; ee.vld.128.ip q0, %0, 16"
                     : "+a"(src) : "a"(pattern[0]) : "memory");
    dyad_syscall(SYS_yield, 0, 0, 0, 0, 0, 0);
    struct dyad_dsp_info info = {0};
    int rc = dyad_ioctl(fd, DYAD_DSP_SELFTEST, &info);
    dyad_syscall(SYS_yield, 0, 0, 0, 0, 0, 0);
    __asm__ volatile("rfr %0, f0; ee.vst.128.ip q0, %1, 16"
                     : "=a"(fp), "+a"(dst) :: "memory");
    dsp_context_ok[index] = 1u | ((rc == 0 && info.selftest_ok == 7u) ? 2u : 0u) |
                            (fp == pattern[0] ? 4u : 0u) |
                            (eq((const uint8_t *)result, (const uint8_t *)pattern, sizeof(result)) ? 8u : 0u);
    dyad_close(fd);
}

static int test_dsp_context(void)
{
    struct dyad_thread_attr attr = { .cpumask = 1u, .prio = 8, .stack_size = 4096 };
    int a = dyad_thread_create(dsp_context_worker, (void *)0, &attr);
    int b = dyad_thread_create(dsp_context_worker, (void *)1, &attr);
    int r1 = a < 0 ? a : dyad_thread_join(a, NULL);
    int r2 = b < 0 ? b : dyad_thread_join(b, NULL);
    return r1 == 0 && r2 == 0;
}

int main(void)
{
    int fails = 0, ok, fd;

    uint32_t timeouts_before = 0, errors_before = 0, sram = 0, psram = 0;
    int have_gdma = read_gdma_stats(&timeouts_before, &errors_before, &sram, &psram);
    fd = dyad_open("/dev/gdma", DYAD_O_RDONLY, 0);
    struct dyad_gdma_req copies = { .bytes = 256 };
    ok = fd >= 0 && dyad_ioctl(fd, DYAD_GDMA_ASYNC_BENCH, &copies) == 0;
    if (fd >= 0) dyad_close(fd);
    log_kv("gdma_copies", ok, NULL, 0, NULL, 0);
    if (!ok) fails++;

    /* 1. AES modes round-trip (CBC, CTR, OFB, CFB8, CFB128) + GCM AAD tag check */
    static const uint8_t modes[] = {
        DYAD_AES_CBC, DYAD_AES_CTR, DYAD_AES_OFB, DYAD_AES_CFB8, DYAD_AES_CFB128
    };
    uint8_t pt[32], ct[32], dec[32];
    for (int i = 0; i < 32; i++) pt[i] = (uint8_t)(i * 7u + 3u);
    struct dyad_aes_setup acfg;
    uint32_t aes_mask = 0;
    fd = dyad_open("/dev/aes", DYAD_O_RDWR, 0);
    if (fd >= 0) {
        for (unsigned m = 0; m < sizeof(modes); m++) {
            __builtin_memset(&acfg, 0, sizeof(acfg));
            acfg.mode = modes[m]; acfg.key_len = 16; acfg.dir = 0;
            for (int i = 0; i < 16; i++) { acfg.key[i] = (uint8_t)(i + 1); acfg.iv[i] = (uint8_t)(0xa0 + i); }
            int mok = (dyad_ioctl(fd, DYAD_AES_SETUP, &acfg) == 0 &&
                       dyad_write(fd, pt, 32) == 32 && dyad_read(fd, ct, 32) == 32 &&
                       !eq(pt, ct, 32));
            acfg.dir = 1;
            mok = mok && (dyad_ioctl(fd, DYAD_AES_SETUP, &acfg) == 0 &&
                          dyad_write(fd, ct, 32) == 32 && dyad_read(fd, dec, 32) == 32 &&
                          eq(pt, dec, 32));
            if (mok) aes_mask |= (1u << m);
        }
        /* GCM with AAD + verify tag changes when ciphertext is flipped */
        struct dyad_aes_tag t1 = {0}, t2 = {0};
        __builtin_memset(&acfg, 0, sizeof(acfg));
        acfg.mode = DYAD_AES_GCM; acfg.key_len = 16; acfg.aad_len = 8;
        for (int i = 0; i < 8; i++) acfg.aad[i] = (uint8_t)(0x40 + i);
        int gok = (dyad_ioctl(fd, DYAD_AES_SETUP, &acfg) == 0 &&
                   dyad_write(fd, pt, 16) == 16 && dyad_read(fd, ct, 16) == 16 &&
                   dyad_ioctl(fd, DYAD_AES_GET_TAG, &t1) == 0);
        ct[0] ^= 1u;
        acfg.dir = 1;
        gok = gok && (dyad_ioctl(fd, DYAD_AES_SETUP, &acfg) == 0 &&
                      dyad_write(fd, ct, 16) == 16 && dyad_read(fd, dec, 16) == 16 &&
                      dyad_ioctl(fd, DYAD_AES_GET_TAG, &t2) == 0 &&
                      !eq(t1.tag, t2.tag, 16));
        if (gok) aes_mask |= (1u << 5);
        dyad_close(fd);
    }
    ok = (aes_mask == 0x3fu);
    log_kv("aes_modes", ok, "mask", aes_mask, NULL, 0);
    if (!ok) fails++;

    /* 2. SHA all 7 algorithms + multi-block (160B) */
    static const uint8_t dlen[7] = { 20, 28, 32, 48, 64, 28, 32 };
    uint32_t sha_mask = 0;
    uint8_t big[160];
    for (size_t i = 0; i < sizeof(big); i++) big[i] = (uint8_t)(i + 1u);
    fd = dyad_open("/dev/sha", DYAD_O_RDWR, 0);
    if (fd >= 0) {
        for (uint32_t a = 0; a < 7; a++) {
            struct dyad_sha_digest d1 = {0}, d2 = {0};
            if (dyad_ioctl(fd, DYAD_SHA_INIT, &a) == 0 &&
                dyad_write(fd, big, sizeof(big)) == (long)sizeof(big) &&
                dyad_ioctl(fd, DYAD_SHA_FINAL, &d1) == 0 && d1.len == dlen[a] &&
                dyad_ioctl(fd, DYAD_SHA_INIT, &a) == 0 &&
                dyad_write(fd, big, 70) == 70 &&
                dyad_write(fd, big + 70, 90) == 90 &&
                dyad_ioctl(fd, DYAD_SHA_FINAL, &d2) == 0 && d2.len == dlen[a] &&
                eq(d1.digest, d2.digest, dlen[a]))
                sha_mask |= (1u << a);
        }
        dyad_close(fd);
    }
    ok = (sha_mask == 0x7fu);
    log_kv("sha_all", ok, "mask", sha_mask, NULL, 0);
    if (!ok) fails++;

    /* 3. RSA 2-word MODEXP: 1234567^5 mod 1000000007 */
    fd = dyad_open("/dev/rsa", DYAD_O_RDWR, 0);
    struct { struct dyad_mpi_req req; uint32_t x[2], y[2], m[2]; } __attribute__((aligned(4))) mrq = {
        .req = { .op = DYAD_MPI_MODEXP, .words = 2 },
        .x = { 0x10001u, 0u }, .y = { 3u, 0u }, .m = { 0x3b9aca07u, 0u }
    };
    uint32_t rres[2] = {0, 0};
    /* 65537^3 mod 1000000007 = 859838744 (0x33401918) */
    ok = (fd >= 0 && dyad_write(fd, &mrq, sizeof(mrq)) == (long)sizeof(mrq) &&
          dyad_read(fd, rres, 8) == 8 && rres[0] == 0x33401918u && rres[1] == 0u);
    if (fd >= 0) dyad_close(fd);
    log_kv("rsa_2w", ok, "lo", rres[0], NULL, 0);
    if (!ok) fails++;

    /* 4. GPTimer0..3 counting & alarm test */
    uint32_t gpt_mask = 0;
    for (int i = 0; i < 4; i++) {
        char path[16] = "/dev/gptimer0";
        path[12] = (char)('0' + i);
        fd = dyad_open(path, DYAD_O_RDWR, 0);
        if (fd >= 0) {
            uint64_t zero = 0;
            struct dyad_gptimer_cfg cfg = {
                .divider = 80, .count_up = 1, .autoreload = 0, .alarm_en = 1, .enable = 1, .alarm_val = 200
            };
            struct dyad_gptimer_val v0 = {0}, v1 = {0};
            if (dyad_ioctl(fd, DYAD_GPT_LOAD, &zero) == 0 &&
                dyad_ioctl(fd, DYAD_GPT_SET_CFG, &cfg) == 0 &&
                dyad_ioctl(fd, DYAD_GPT_GET_VAL, &v0) == 0) {
                spin_ms(2);
                if (dyad_ioctl(fd, DYAD_GPT_GET_VAL, &v1) == 0 && v1.count > v0.count)
                    gpt_mask |= (1u << i);
            }
            cfg.enable = 0;
            dyad_ioctl(fd, DYAD_GPT_SET_CFG, &cfg);
            dyad_close(fd);
        }
    }
    ok = (gpt_mask == 0x0fu);
    log_kv("gptimers", ok, "mask", gpt_mask, NULL, 0);
    if (!ok) fails++;

    /* 5. UART1 & UART2 hardware loopback */
    uint32_t u_mask = 0;
    for (int i = 0; i < 2; i++) {
        const char *p = i ? "/dev/uart2" : "/dev/uart1";
        fd = dyad_open(p, DYAD_O_RDWR, 0);
        if (fd >= 0) {
            struct dyad_uart_cfg uc = { .baud = 115200, .data_bits = 8, .stop_bits = 1 };
            uint32_t lb = DYAD_UART_MODE_LOOPBACK, nm = DYAD_UART_MODE_NORMAL;
            uint8_t rx[4] = {0};
            if (dyad_ioctl(fd, DYAD_UART_SET_CFG, &uc) == 0 &&
                dyad_ioctl(fd, DYAD_UART_SET_MODE, &lb) == 0 &&
                dyad_write(fd, "DYAD", 4) == 4) {
                long got = 0;
                for (int t = 0; t < 10 && got < 4; t++) {
                    spin_ms(1);
                    long r = dyad_read(fd, rx + got, (size_t)(4 - got));
                    if (r > 0) got += r;
                }
                if (got == 4 && eq(rx, (const uint8_t *)"DYAD", 4))
                    u_mask |= (1u << i);
                dyad_ioctl(fd, DYAD_UART_FLUSH, 0);
            }
            dyad_ioctl(fd, DYAD_UART_SET_MODE, &nm);
            dyad_close(fd);
        }
    }
    ok = (u_mask == 0x3u);
    log_kv("uart_lb", ok, "mask", u_mask, NULL, 0);
    if (!ok) fails++;

    /* 6. TWAI self-test TX/RX (internal single-pad loopback on free GPIO15) */
    fd = dyad_open("/dev/twai", DYAD_O_RDWR, 0);
    struct dyad_twai_cfg tcfg = { .bitrate = 500000, .mode = 2, .tx_pin = 15, .rx_pin = 15 };
    struct dyad_twai_frame tx = { .id = 0x123u, .dlc = 4, .flags = 4, .data = { 0xde, 0xad, 0xbe, 0xef } };
    struct dyad_twai_frame rx = {0};
    struct dyad_twai_status tst = {0};
    ok = 0;
    if (fd >= 0 && dyad_ioctl(fd, DYAD_TWAI_CFG, &tcfg) == 0) {
        spin_ms(2);
        if (dyad_ioctl(fd, DYAD_TWAI_TX, &tx) == 0) {
            for (int t = 0; t < 15; t++) {
                spin_ms(1);
                if (dyad_ioctl(fd, DYAD_TWAI_RX, &rx) == 0) {
                    ok = (rx.id == tx.id && rx.dlc == 4 && eq(rx.data, tx.data, 4));
                    break;
                }
            }
        }
    }
    if (fd >= 0) {
        dyad_ioctl(fd, DYAD_TWAI_STATUS, &tst);
        tcfg.bitrate = 0;
        dyad_ioctl(fd, DYAD_TWAI_CFG, &tcfg);
        dyad_close(fd);
    }
    {
        int gfd = dyad_open("/dev/gpio_info", DYAD_O_RDWR, 0);
        if (gfd >= 0) {
            struct dyad_gpio_cfg gc = { .pin = 15, .dir = 0, .pull = 0 };
            dyad_ioctl(gfd, DYAD_GPIO_SET_CFG, &gc);
            dyad_close(gfd);
        }
    }
    log_kv("twai_st", ok, "id", rx.id, "st", tst.status_reg);
    if (!ok) fails++;

    /* 7. RTC, Button, LED */
    struct dyad_rtc_info rtci = {0};
    struct dyad_btn_state bs = {0};
    struct dyad_led led_on = { 0, 8, 8, 0, 0, 0 }, led_off = { 0, 0, 0, 0, 0, 0 };
    int rok = 0, bok = 0, lok = 0;
    fd = dyad_open("/dev/rtc", DYAD_O_RDONLY, 0);
    if (fd >= 0) { rok = (dyad_ioctl(fd, DYAD_RTC_GET_INFO, &rtci) == 0); dyad_close(fd); }
    fd = dyad_open("/dev/button", DYAD_O_RDONLY, 0);
    if (fd >= 0) { bok = (dyad_ioctl(fd, DYAD_BTN_GET_STATE, &bs) == 0); dyad_close(fd); }
    fd = dyad_open("/dev/led", DYAD_O_RDWR, 0);
    if (fd >= 0) {
        struct dyad_led prev = {0};
        int had_prev = (dyad_ioctl(fd, DYAD_LED_GET, &prev) == 0);
        lok = (dyad_ioctl(fd, DYAD_LED_SET, &led_on) == 0 &&
               dyad_ioctl(fd, DYAD_LED_SET, &led_off) == 0);
        if (had_prev) dyad_ioctl(fd, DYAD_LED_SET, &prev);
        dyad_close(fd);
    }
    ok = (rok && bok && lok);
    log_kv("misc_hw", ok, "rst", rtci.reset_reason, "mask", (uint32_t)(rok | (bok << 1) | (lok << 2)));
    if (!ok) fails++;

    /* 8. DYAD_PERIPH_CAPS sweep */
    static const char *const cdevs[] = {
        "/dev/lcd_cam", "/dev/i2c0", "/dev/i2c1", "/dev/uart1", "/dev/uart2"
    };
    uint32_t caps_ok = 0;
    for (size_t i = 0; i < sizeof(cdevs) / sizeof(cdevs[0]); i++) {
        struct dyad_periph_caps pc = {0};
        fd = dyad_open(cdevs[i], DYAD_O_RDONLY, 0);
        if (fd >= 0) {
            if (dyad_ioctl(fd, DYAD_PERIPH_CAPS, &pc) == 0 && pc.base != 0) caps_ok++;
            dyad_close(fd);
        }
    }
    ok = (caps_ok == (uint32_t)(sizeof(cdevs) / sizeof(cdevs[0])));
    log_kv("periph_caps", ok, "ok", caps_ok, "tot", (uint32_t)(sizeof(cdevs) / sizeof(cdevs[0])));
    if (!ok) fails++;

    /* 9. LittleFS CRUD test */
    const char *dir = "/tmp/_bt";
    const char *f1 = "/tmp/_bt/a";
    const char *f2 = "/tmp/_bt/b";
    uint8_t fb[16] = { '0','1','2','3','4','5','6','7','8','9','a','b','c','d','e','f' }, fr[16] = {0};
    struct dyad_stat st = {0};
    struct dyad_statfs sfs = {0};
    struct dyad_dirent de[4];
    uint32_t fs_start = monotonic_us();
    dyad_syscall(SYS_unlink, (long)f1, 0, 0, 0, 0, 0);
    dyad_syscall(SYS_unlink, (long)f2, 0, 0, 0, 0, 0);
    dyad_syscall(SYS_rmdir, (long)dir, 0, 0, 0, 0, 0);
    int fs_ok = (dyad_syscall(SYS_mkdir, (long)dir, 0755, 0, 0, 0, 0) == 0);
    uint32_t create_start = monotonic_us();
    fd = dyad_open(f1, DYAD_O_RDWR | DYAD_O_CREAT | DYAD_O_EXCL, 0644);
    uint32_t open_end = monotonic_us();
    int write_ok = fd >= 0 && dyad_write(fd, fb, 16) == 16;
    uint32_t write_end = monotonic_us();
    int sync_ok = fd >= 0 && dyad_syscall(SYS_fsync, fd, 0, 0, 0, 0, 0) == 0;
    uint32_t sync_end = monotonic_us();
    fs_ok = fs_ok && write_ok && sync_ok &&
            dyad_syscall(SYS_lseek, fd, 0, DYAD_SEEK_SET, 0, 0, 0) == 0 &&
            dyad_read(fd, fr, 16) == 16 && eq(fb, fr, 16) &&
            dyad_syscall(SYS_fstat, fd, (long)&st, 0, 0, 0, 0) == 0 && st.st_size == 16;
    if (fd >= 0 && dyad_close(fd) < 0) fs_ok = 0;
    uint32_t rename_start = monotonic_us();
    fs_ok = fs_ok && dyad_syscall(SYS_rename, (long)f1, (long)f2, 0, 0, 0, 0) == 0 &&
            dyad_syscall(SYS_stat, (long)f2, (long)&st, 0, 0, 0, 0) == 0 && st.st_size == 16;
    uint32_t statfs_start = monotonic_us();
    fs_ok = fs_ok && dyad_syscall(SYS_statfs, (long)"/", (long)&sfs, 0, 0, 0, 0) == 0 && sfs.f_blocks > 0;
    uint32_t statfs_end = monotonic_us();
    int dfd = (int)dyad_open(dir, DYAD_O_RDONLY | DYAD_O_DIRECTORY, 0);
    int dn = (dfd >= 0) ? (int)dyad_syscall(SYS_getdents, dfd, (long)de, sizeof(de), 0, 0, 0) : -1;
    if (dfd >= 0 && dyad_close(dfd) < 0) fs_ok = 0;
    fs_ok = fs_ok && (dn > 0);
    long unlink_rc = dyad_syscall(SYS_unlink, (long)f2, 0, 0, 0, 0, 0);
    long rmdir_rc = dyad_syscall(SYS_rmdir, (long)dir, 0, 0, 0, 0, 0);
    fs_ok = fs_ok && unlink_rc == 0 && rmdir_rc == 0;
    uint32_t fs_end = monotonic_us();
    log_kv("lfs_crud", fs_ok, "free_blk", sfs.f_bfree, "us", fs_end - fs_start);
    log_kv("lfs_open_write", fs_ok, "open_us", open_end - create_start, "write_us", write_end - open_end);
    log_kv("lfs_sync_rename", fs_ok, "sync_us", sync_end - write_end, "rename_stat_us", statfs_start - rename_start);
    log_kv("lfs_statfs", fs_ok, "us", statfs_end - statfs_start, NULL, 0);
    if (!fs_ok) fails++;

    /* 10. /proc read sweep */
    static const char *const procs[] = {
        "/proc/version", "/proc/meminfo", "/proc/cpuinfo", "/proc/uptime",
        "/proc/heap", "/proc/slab", "/proc/ps", "/proc/log", "/proc/stats",
        "/proc/irqs", "/proc/dma", "/proc/accel", "/proc/rgroups", "/proc/qos",
        "/proc/timers", "/proc/devices", "/proc/buses", "/proc/pm", "/proc/thermal",
        "/proc/locks", "/proc/zones", "/proc/ipc", "/proc/blk", "/proc/mounts", "/proc/last_panic"
    };
    uint32_t pok = 0;
    char pbuf[64];
    for (size_t i = 0; i < sizeof(procs) / sizeof(procs[0]); i++) {
        fd = dyad_open(procs[i], DYAD_O_RDONLY, 0);
        if (fd >= 0) {
            if (dyad_read(fd, pbuf, sizeof(pbuf)) > 0) pok++;
            dyad_close(fd);
        }
    }
    ok = (pok == (uint32_t)(sizeof(procs) / sizeof(procs[0])));
    log_kv("procfs", ok, "ok", pok, "tot", (uint32_t)(sizeof(procs) / sizeof(procs[0])));
    if (!ok) fails++;

    int joined = test_dsp_context();
    ok = joined && (dsp_context_ok[0] & dsp_context_ok[1] & 7u) == 7u;
    log_kv("fpu_context", ok, "worker0", dsp_context_ok[0], "worker1", dsp_context_ok[1]);
    if (!ok) fails++;
    ok = joined && (dsp_context_ok[0] & dsp_context_ok[1] & 11u) == 11u;
    log_kv("pie_context", ok, "worker0", dsp_context_ok[0], "worker1", dsp_context_ok[1]);
    if (!ok) fails++;

    ok = test_uio_irq();
    log_kv("uio_irq", ok, NULL, 0, NULL, 0);
    if (!ok) fails++;

    uint32_t timeouts = 0, errors = 0;
    ok = have_gdma && read_gdma_stats(&timeouts, &errors, &sram, &psram) &&
         timeouts == timeouts_before && errors == errors_before;
    log_kv("gdma_hw_delta", ok, "timeouts", timeouts - timeouts_before,
           "errors", errors - errors_before);
    if (!ok) fails++;
    log_kv("bench_hw_done", fails == 0, "fails", (uint32_t)fails, NULL, 0);
    return fails;
}
