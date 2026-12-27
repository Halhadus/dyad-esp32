/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <dyad/app.h>
#include <dyad/dsp.h>

static int eq(const uint8_t *a, const uint8_t *b, size_t n)
{
    for (size_t i = 0; i < n; i++) if (a[i] != b[i]) return 0;
    return 1;
}

static int has_sub(const char *hay, const char *ndl)
{
    for (; *hay; hay++) {
        const char *a = hay, *b = ndl;
        while (*a && *b && *a == *b) { a++; b++; }
        if (!*b) return 1;
    }
    return 0;
}

static int read_gdma_stats(uint32_t *timeouts, uint32_t *errors, uint32_t *sram, uint32_t *psram)
{
    char buf[512] = {0};
    int fd = dyad_open("/dev/gdma", DYAD_O_RDONLY, 0);
    if (fd < 0) return 0;
    long n = dyad_read(fd, buf, sizeof(buf) - 1);
    dyad_close(fd);
    if (n <= 0) return 0;

    const char *keys[] = { " timeouts=", " errors=" };
    uint32_t *values[] = { timeouts, errors };
    for (unsigned i = 0; i < 2; i++) {
        const char *p = buf;
        for (; *p; p++) {
            const char *key = keys[i];
            const char *q = p;
            while (*key && *q == *key) { q++; key++; }
            if (*key) continue;
            if (*q < '0' || *q > '9') return 0;
            *values[i] = 0;
            while (*q >= '0' && *q <= '9') *values[i] = *values[i] * 10u + (uint32_t)(*q++ - '0');
            break;
        }
        if (!*p) return 0;
    }
    *sram = has_sub(buf, "sram_ready=1");
    *psram = has_sub(buf, "psram_ready=1");
    return 1;
}

static char *put_s(char *p, const char *end, const char *s)
{
    while (*s && p < end) *p++ = *s++;
    return p;
}

static char *put_u(char *p, const char *end, uint32_t v)
{
    char tmp[12];
    int n = 0;
    do { tmp[n++] = (char)('0' + (v % 10u)); v /= 10u; } while (v && n < 12);
    while (n > 0 && p < end) *p++ = tmp[--n];
    return p;
}

static void log_kv(const char *name, int ok, const char *k1, uint32_t v1,
                   const char *k2, uint32_t v2)
{
    char buf[96];
    char *p = buf, *end = buf + sizeof(buf) - 1;
    p = put_s(p, end, ok ? "PASS " : "FAIL ");
    p = put_s(p, end, name);
    if (k1) { p = put_s(p, end, " "); p = put_s(p, end, k1); p = put_s(p, end, "="); p = put_u(p, end, v1); }
    if (k2) { p = put_s(p, end, " "); p = put_s(p, end, k2); p = put_s(p, end, "="); p = put_u(p, end, v2); }
    *p = '\0';
    dyad_klog(ok ? DYAD_LOG_INFO : DYAD_LOG_ERR, buf);
}

int main(void)
{
    int fails = 0;
    struct dyad_sysinfo si = {0};
    struct dyad_meminfo mi = {0};
    int ok;
    uint32_t timeouts_before = 0, errors_before = 0, sram_ok = 0, psram_ok = 0;
    int have_gdma_before = read_gdma_stats(&timeouts_before, &errors_before, &sram_ok, &psram_ok);

    ok = (dyad_sysinfo(&si) == 0 && dyad_meminfo(&mi) == 0);
    log_kv("sys", ok, "cpus", si.cpus, "procs", si.nprocs);
    if (!ok) fails++;

    uint32_t t0 = dyad_ccount();
    volatile uint32_t sum = 0;
    for (uint32_t i = 0; i < 4096u; i++) sum += i * 3u + 1u;
    uint32_t c_int = dyad_ccount() - t0;

    int8_t a8[64] __attribute__((aligned(16)));
    int8_t b8[64] __attribute__((aligned(16)));
    int8_t o8[64] __attribute__((aligned(16)));
    int16_t a16[16] __attribute__((aligned(16)));
    int16_t b16[16] __attribute__((aligned(16)));
    float af[16], bf[16];
    for (int i = 0; i < 64; i++) { a8[i] = 100; b8[i] = 50; o8[i] = 0; }
    for (int i = 0; i < 16; i++) { a16[i] = 3; b16[i] = 4; af[i] = 1.5f; bf[i] = 2.0f; }

    t0 = dyad_ccount();
    dyad_vec_add_i8(a8, b8, o8, 4);
    uint32_t c_pie = dyad_ccount() - t0;
    int pie_ok = 1;
    for (int i = 0; i < 64; i++) if (o8[i] != 127) { pie_ok = 0; break; }
    int32_t dot16 = dyad_vec_dot_i16(a16, b16, 2);

    t0 = dyad_ccount();
    volatile float dotf = dyad_vec_dot_f32(af, bf, 16);
    __asm__ volatile("" ::: "memory");
    uint32_t c_fpu = dyad_ccount() - t0;

    int fd = dyad_open("/dev/dsp", DYAD_O_RDONLY, 0);
    struct dyad_dsp_info di = {0};
    struct dyad_dsp_bench db = {0};
    ok = (fd >= 0 && dyad_ioctl(fd, DYAD_DSP_GET_INFO, &di) == 0 &&
          di.has_pie && di.has_fpu && (di.selftest_ok & 0x7u) == 0x7u &&
          dyad_ioctl(fd, DYAD_DSP_BENCH, &db) == 0 && (db.ext_mask & 0x3fu) == 0x3fu &&
          pie_ok && dot16 == 192 && dotf == 48.0f);
    if (fd >= 0) dyad_close(fd);
    log_kv("cpu", ok, "int", c_int, "fpu", c_fpu);
    log_kv("pie", ok, "add", c_pie, "ext", db.ext_mask);
    if (!ok) fails++;

    uint8_t mb[64], mr[64];
    for (size_t i = 0; i < sizeof(mb); i++) mb[i] = (uint8_t)(i ^ 0x5au);
    struct dyad_region_info rinfo = {0};
    t0 = dyad_ccount();
    int rh = dyad_region_create(4096, DYAD_REGION_INTERNAL);
    ok = (rh > 0 && dyad_region_info(rh, &rinfo) == 0 && rinfo.size == 4096 &&
          dyad_region_write(rh, 0, mb, sizeof(mb)) == (long)sizeof(mb) &&
          dyad_region_read(rh, 0, mr, sizeof(mr)) == (long)sizeof(mr) && eq(mb, mr, sizeof(mb)));
    if (rh > 0) {
        ok = ok && (dyad_region_destroy(rh) == 0);
        ok = ok && (dyad_region_read(rh, 0, mr, 4) < 0);
    }
    log_kv("mem_int", ok, "cyc", dyad_ccount() - t0, "free", mi.internal_free);
    if (!ok) fails++;

    if (mi.psram_total > 0) {
        t0 = dyad_ccount();
        rh = dyad_region_create(4096, DYAD_REGION_PSRAM);
        ok = (rh > 0 && dyad_region_write(rh, 4032, mb, sizeof(mb)) == (long)sizeof(mb) &&
              dyad_region_read(rh, 4032, mr, sizeof(mr)) == (long)sizeof(mr) && eq(mb, mr, sizeof(mb)));
        if (rh > 0) dyad_region_destroy(rh);
        log_kv("mem_psram", ok, "cyc", dyad_ccount() - t0, "tot", mi.psram_total);
        if (!ok) fails++;
    } else {
        log_kv("mem_psram", 1, "present", 0, "tot", 0);
    }

    static const uint8_t pt16[16] = {0x00,0x11,0x22,0x33,0x44,0x55,0x66,0x77,0x88,0x99,0xaa,0xbb,0xcc,0xdd,0xee,0xff};
    static const uint8_t ct128[16] = {0x69,0xc4,0xe0,0xd8,0x6a,0x7b,0x04,0x30,0xd8,0xcd,0xb7,0x80,0x70,0xb4,0xc5,0x5a};
    static const uint8_t ct256[16] = {0x8e,0xa2,0xb7,0xca,0x51,0x67,0x45,0xbf,0xea,0xfc,0x49,0x90,0x4b,0x49,0x60,0x89};
    static const uint8_t gcm_ct[16] = {0x03,0x88,0xda,0xce,0x60,0xb6,0xa3,0x92,0xf3,0x28,0xc2,0xb9,0x71,0xb2,0xfe,0x78};
    static const uint8_t gcm_tag[16] = {0xab,0x6e,0x47,0xd4,0x2c,0xec,0x13,0xbd,0xf5,0x3a,0x67,0xb2,0x12,0x57,0xbd,0xdf};
    static const uint8_t sha256_abc[32] = {
        0xba,0x78,0x16,0xbf,0x8f,0x01,0xcf,0xea,0x41,0x41,0x40,0xde,0x5d,0xae,0x22,0x23,
        0xb0,0x03,0x61,0xa3,0x96,0x17,0x7a,0x9c,0xb4,0x10,0xff,0x61,0xf2,0x00,0x15,0xad
    };
    static const uint8_t sha512_abc[64] = {
        0xdd,0xaf,0x35,0xa1,0x93,0x61,0x7a,0xba,0xcc,0x41,0x73,0x49,0xae,0x20,0x41,0x31,
        0x12,0xe6,0xfa,0x4e,0x89,0xa9,0x7e,0xa2,0x0a,0x9e,0xee,0xe6,0x4b,0x55,0xd3,0x9a,
        0x21,0x92,0x99,0x2a,0x27,0x4f,0xc1,0xa8,0x36,0xba,0x3c,0x23,0xa3,0xfe,0xeb,0xbd,
        0x45,0x4d,0x44,0x23,0x64,0x3c,0xe8,0x0e,0x2a,0x9a,0xc9,0x4f,0xa5,0x4c,0xa4,0x9f
    };

    struct dyad_aes_setup acfg;
    uint8_t out[16], z16[16] = {0};
    struct dyad_aes_tag tag = {0};
    fd = dyad_open("/dev/aes", DYAD_O_RDWR, 0);
    t0 = dyad_ccount();
    __builtin_memset(&acfg, 0, sizeof(acfg));
    acfg.mode = DYAD_AES_ECB; acfg.key_len = 16;
    for (int i = 0; i < 32; i++) acfg.key[i] = (uint8_t)i;
    ok = (fd >= 0 && dyad_ioctl(fd, DYAD_AES_SETUP, &acfg) == 0 &&
          dyad_write(fd, pt16, 16) == 16 && dyad_read(fd, out, 16) == 16 && eq(out, ct128, 16));
    acfg.dir = 1;
    ok = ok && (dyad_ioctl(fd, DYAD_AES_SETUP, &acfg) == 0 &&
                dyad_write(fd, ct128, 16) == 16 && dyad_read(fd, out, 16) == 16 && eq(out, pt16, 16));
    acfg.dir = 0; acfg.key_len = 32;
    ok = ok && (dyad_ioctl(fd, DYAD_AES_SETUP, &acfg) == 0 &&
                dyad_write(fd, pt16, 16) == 16 && dyad_read(fd, out, 16) == 16 && eq(out, ct256, 16));
    __builtin_memset(&acfg, 0, sizeof(acfg));
    acfg.mode = DYAD_AES_GCM; acfg.key_len = 16;
    ok = ok && (dyad_ioctl(fd, DYAD_AES_SETUP, &acfg) == 0 &&
                dyad_write(fd, z16, 16) == 16 && dyad_read(fd, out, 16) == 16 && eq(out, gcm_ct, 16) &&
                dyad_ioctl(fd, DYAD_AES_GET_TAG, &tag) == 0 && eq(tag.tag, gcm_tag, 16));
    if (fd >= 0) dyad_close(fd);
    log_kv("aes", ok, "cyc", dyad_ccount() - t0, NULL, 0);
    if (!ok) fails++;

    fd = dyad_open("/dev/sha", DYAD_O_RDWR, 0);
    uint32_t alg = DYAD_SHA256;
    struct dyad_sha_digest dg = {0};
    t0 = dyad_ccount();
    ok = (fd >= 0 && dyad_ioctl(fd, DYAD_SHA_INIT, &alg) == 0 &&
          dyad_write(fd, "abc", 3) == 3 && dyad_ioctl(fd, DYAD_SHA_FINAL, &dg) == 0 &&
          dg.len == 32 && eq(dg.digest, sha256_abc, 32));
    alg = DYAD_SHA512;
    ok = ok && (dyad_ioctl(fd, DYAD_SHA_INIT, &alg) == 0 &&
                dyad_write(fd, "abc", 3) == 3 && dyad_ioctl(fd, DYAD_SHA_FINAL, &dg) == 0 &&
                dg.len == 64 && eq(dg.digest, sha512_abc, 64));
    if (fd >= 0) dyad_close(fd);
    log_kv("sha", ok, "cyc", dyad_ccount() - t0, NULL, 0);
    if (!ok) fails++;

    /* RSA hardware requires x < m and y < m for MODMUL. */
    fd = dyad_open("/dev/rsa", DYAD_O_RDWR, 0);
    struct { struct dyad_mpi_req req; uint32_t x[1], y[1], m[1]; } __attribute__((aligned(4))) mrq = {
        .req = { .op = DYAD_MPI_MODEXP, .words = 1 }, .x = { 4u }, .y = { 13u }, .m = { 497u }
    };
    uint32_t rres[4] = {0};
    t0 = dyad_ccount();
    int r1 = (fd >= 0 && dyad_write(fd, &mrq, sizeof(mrq)) == (long)sizeof(mrq) &&
              dyad_read(fd, rres, 4) == 4 && rres[0] == 445u);
    mrq.req.op = DYAD_MPI_MODMUL; mrq.x[0] = 2338u; mrq.y[0] = 6789u; mrq.m[0] = 10007u;
    int r2 = (fd >= 0 && dyad_write(fd, &mrq, sizeof(mrq)) == (long)sizeof(mrq) &&
              dyad_read(fd, rres, 4) == 4 && rres[0] == 1580u);
    mrq.req.op = DYAD_MPI_MUL; mrq.x[0] = 100000u; mrq.y[0] = 50000u; mrq.m[0] = 0u;
    rres[0] = rres[1] = 0;
    int r3 = (fd >= 0 && dyad_write(fd, &mrq, sizeof(mrq)) == (long)sizeof(mrq) &&
              dyad_read(fd, rres, 8) == 8 && rres[0] == 0x2a05f200u && rres[1] == 0x1u);
    ok = (r1 && r2 && r3);
    if (fd >= 0) dyad_close(fd);
    log_kv("rsa", ok, "cyc", dyad_ccount() - t0, "mask", (uint32_t)(r1 | (r2 << 1) | (r3 << 2)));
    if (!ok) fails++;

    fd = dyad_open("/dev/random", DYAD_O_RDONLY, 0);
    struct dyad_rng_stats rst = {0};
    t0 = dyad_ccount();
    ok = (fd >= 0 && dyad_read(fd, mb, 64) == 64 &&
          dyad_ioctl(fd, DYAD_RNG_STATS, &rst) == 0 && (rst.source == 1 || rst.source == 2) && rst.bytes >= 64);
    if (fd >= 0) dyad_close(fd);
    log_kv("rng", ok, "cyc", dyad_ccount() - t0, "fail", rst.health_fail);
    if (!ok) fails++;

    uint32_t timeouts = 0, errors = 0;
    int have_gdma_after = read_gdma_stats(&timeouts, &errors, &sram_ok, &psram_ok);
    ok = have_gdma_before && have_gdma_after && sram_ok &&
         timeouts == timeouts_before && errors == errors_before;
    log_kv("gdma", ok, "sram", sram_ok, "psram", psram_ok);
    if (have_gdma_before && have_gdma_after)
        log_kv("gdma_delta", timeouts == timeouts_before && errors == errors_before,
               "timeouts", timeouts - timeouts_before, "errors", errors - errors_before);
    if (!ok) fails++;

    fd = dyad_open("/dev/timer", DYAD_O_RDONLY, 0);
    struct dyad_timer_info ti = {0};
    ok = (fd >= 0 && dyad_ioctl(fd, DYAD_TIMER_GET_INFO, &ti) == 0 && ti.tick_hz > 0);
    if (fd >= 0) dyad_close(fd);
    log_kv("timer", ok, "hz", ti.tick_hz, NULL, 0);
    if (!ok) fails++;

    fd = dyad_open("/dev/cache", DYAD_O_RDONLY, 0);
    struct dyad_cache_info ci = {0};
    ok = (fd >= 0 && dyad_ioctl(fd, DYAD_CACHE_INFO, &ci) == 0 && ci.dcache_line > 0);
    if (fd >= 0) dyad_close(fd);
    log_kv("cache", ok, "ic", ci.icache_line, "dc", ci.dcache_line);
    if (!ok) fails++;

    fd = dyad_open("/dev/debug", DYAD_O_RDONLY, 0);
    struct dyad_dbg_info dbg = {0};
    ok = (fd >= 0 && dyad_ioctl(fd, DYAD_DBG_GET_INFO, &dbg) == 0 && dbg.sp_mon_enabled);
    if (fd >= 0) dyad_close(fd);
    log_kv("debug", ok, "sp_mon", dbg.sp_mon_enabled, "spill", dbg.sp_spilled);
    if (!ok) fails++;

    fd = dyad_open("/dev/wdt", DYAD_O_RDWR, 0);
    struct dyad_wdt_info wi0 = {0}, wi1 = {0};
    ok = (fd >= 0 && dyad_ioctl(fd, DYAD_WDT_GET_INFO, &wi0) == 0 &&
          dyad_ioctl(fd, DYAD_WDT_FEED, 0) == 0 &&
          dyad_ioctl(fd, DYAD_WDT_GET_INFO, &wi1) == 0 && wi1.feed_count > wi0.feed_count);
    if (fd >= 0) dyad_close(fd);
    log_kv("wdt", ok, "feeds", wi1.feed_count, NULL, 0);
    if (!ok) fails++;

    fd = dyad_open("/dev/efuse", DYAD_O_RDONLY, 0);
    struct dyad_efuse_info ei = {0};
    ok = (fd >= 0 && dyad_ioctl(fd, DYAD_EFUSE_INFO, &ei) == 0);
    if (fd >= 0) dyad_close(fd);
    log_kv("efuse", ok, "sb", ei.secure_boot, "fc", ei.flash_crypt_cnt);
    if (!ok) fails++;

    fd = dyad_open("/dev/thermal", DYAD_O_RDONLY, 0);
    struct dyad_thermal th = {0};
    ok = (fd >= 0 && dyad_ioctl(fd, DYAD_THERMAL_GET, &th) == 0);
    if (fd >= 0) dyad_close(fd);
    log_kv("thermal", ok, "c10", (uint32_t)(th.temp_c10 > 0 ? th.temp_c10 : 0), NULL, 0);
    if (!ok) fails++;

    fd = dyad_open("/dev/usb", DYAD_O_RDONLY, 0);
    struct dyad_usb_state us = {0};
    ok = (fd >= 0 && dyad_ioctl(fd, DYAD_USB_GET_STATE, &us) == 0);
    if (fd >= 0) dyad_close(fd);
    log_kv("usb", ok, "mode", us.mode, "host", us.host_connected);
    if (!ok) fails++;

    fd = dyad_open("/dev/gpio_info", DYAD_O_RDONLY, 0);
    char gb[768];
    long gn = (fd >= 0) ? dyad_read(fd, gb, sizeof(gb) - 1) : -1;
    if (fd >= 0) dyad_close(fd);
    ok = 0;
    if (gn > 0) {
        gb[gn] = '\0';
        ok = has_sub(gb, "0:boot_button") && has_sub(gb, "43:uart0_tx") &&
             has_sub(gb, "19:usb_dm") && has_sub(gb, "21:led_rgb");
    }
    log_kv("pins", ok, "bytes", gn > 0 ? (uint32_t)gn : 0, NULL, 0);
    if (!ok) fails++;

    fd = dyad_open("/dev/radio", DYAD_O_RDWR, 0);
    struct dyad_radio_caps rcaps = {0};
    struct dyad_radio_cfg rcfg = { .mode = DYAD_RADIO_MODE_LOOPBACK, .channel = 1, .tx_power_dbm = 10 };
    char rbuf[8] = {0};
    ok = (fd >= 0 && dyad_ioctl(fd, DYAD_RADIO_GET_CAPS, &rcaps) == 0 &&
          rcaps.wifi_phy && rcaps.ble_phy && rcaps.coex &&
          dyad_ioctl(fd, DYAD_RADIO_POWER_ON, 0) == 0 &&
          dyad_ioctl(fd, DYAD_RADIO_SET_CFG, &rcfg) == 0 &&
          dyad_write(fd, "PING", 4) == 4 && dyad_read(fd, rbuf, 4) == 4 && eq((const uint8_t *)rbuf, (const uint8_t *)"PING", 4));
    if (fd >= 0) { dyad_ioctl(fd, DYAD_RADIO_POWER_OFF, 0); dyad_close(fd); }
    log_kv("radio", ok, "wifi", rcaps.wifi_phy, "ble", rcaps.ble_phy);
    if (!ok) fails++;

    fd = dyad_open("/dev/tty", DYAD_O_RDWR, 0);
    uint32_t raw_on = 1, raw_off = 0;
    uint8_t tbuf[4];
    long tw = -1;
    ok = (fd >= 0 && dyad_ioctl(fd, DYAD_TTY_SET_RAW, &raw_on) == 0 &&
          (tw = dyad_write(fd, ".", 1)) >= 0 &&
          (!us.host_connected || tw == 1) &&
          dyad_read(fd, tbuf, sizeof(tbuf)) >= 0 &&
          dyad_ioctl(fd, DYAD_TTY_SET_RAW, &raw_off) == 0);
    if (fd >= 0) dyad_close(fd);
    log_kv("tty", ok, "raw_ok", (uint32_t)ok, "host", us.host_connected);
    if (!ok) fails++;

    struct dyad_uio_info uinfo = {0};
    struct dyad_uio_reg ureg = { .offset = 0x14u };
    struct dyad_uio_reg ubad = { .offset = 3u };
    fd = dyad_open("/dev/uio/uart0", DYAD_O_RDWR, 0);
    ok = (fd >= 0 && dyad_ioctl(fd, DYAD_UIO_CLAIM, &uinfo) == 0 &&
          uinfo.base == 0x60000000u &&
          dyad_ioctl(fd, DYAD_UIO_REG_READ, &ureg) == 0 &&
          dyad_ioctl(fd, DYAD_UIO_REG_READ, &ubad) == -DYAD_EINVAL &&
          dyad_ioctl(fd, DYAD_UIO_RELEASE, 0) == 0);
    if (fd >= 0) dyad_close(fd);
    log_kv("uio_u0", ok, "clkdiv", ureg.value, NULL, 0);
    if (!ok) fails++;

    ureg.offset = 0x24u;
    ureg.value = 0;
    fd = dyad_open("/dev/uio/usb_sjtag", DYAD_O_RDWR, 0);
    ok = (fd >= 0 && dyad_ioctl(fd, DYAD_UIO_CLAIM, &uinfo) == 0 &&
          uinfo.base == 0x60038000u &&
          dyad_ioctl(fd, DYAD_UIO_REG_READ, &ureg) == 0 &&
          dyad_ioctl(fd, DYAD_UIO_RELEASE, 0) == 0);
    if (fd >= 0) dyad_close(fd);
    log_kv("uio_usb", ok, "fram", ureg.value, NULL, 0);
    if (!ok) fails++;

    log_kv("bench_done", fails == 0, "fails", (uint32_t)fails, NULL, 0);
    return fails;
}
