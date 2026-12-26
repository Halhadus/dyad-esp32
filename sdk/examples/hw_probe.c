/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <stdbool.h>
#include <dyad/app.h>
#include <dyad/dsp.h>

static int has_substr(const char *hay, const char *needle)
{
    for (; *hay; hay++) {
        const char *a = hay, *b = needle;
        while (*a && *b && *a == *b) { a++; b++; }
        if (!*b) return 1;
    }
    return 0;
}

int main(void)
{
    /* 1. /dev/dsp PIE/SIMD + FPU boot self-test & extended bench */
    int fd = dyad_open("/dev/dsp", DYAD_O_RDONLY, 0);
    if (fd < 0) return 10;
    struct dyad_dsp_info di;
    if (dyad_ioctl(fd, DYAD_DSP_GET_INFO, &di) < 0) return 11;
    if (!di.has_pie || !di.has_fpu || di.vec_regs != 8 || di.vec_bits != 128) return 12;
    if ((di.selftest_ok & 0x7u) != 0x7u) return 13;
    struct dyad_dsp_bench db;
    if (dyad_ioctl(fd, DYAD_DSP_BENCH, &db) < 0 || (db.ext_mask & 0x3fu) != 0x3fu) return 16;
    dyad_close(fd);

    /* 2. Userspace PIE/SIMD header + ccount */
    uint32_t c0 = dyad_ccount();
    int8_t a8[16] __attribute__((aligned(16)));
    int8_t b8[16] __attribute__((aligned(16)));
    int8_t o8[16] __attribute__((aligned(16)));
    for (int i = 0; i < 16; i++) { a8[i] = 100; b8[i] = 50; }
    dyad_vec_add_i8(a8, b8, o8, 1);
    if (o8[0] != 127 || o8[15] != 127) return 14;
    if (dyad_ccount() == c0) return 15;

    /* 3. /dev/cache and /dev/debug (SP mon + HW BP/WP) */
    fd = dyad_open("/dev/cache", DYAD_O_RDONLY, 0);
    if (fd < 0) return 20;
    struct dyad_cache_info ci;
    if (dyad_ioctl(fd, DYAD_CACHE_INFO, &ci) < 0 || ci.dcache_line == 0) return 21;
    dyad_close(fd);

    fd = dyad_open("/dev/debug", DYAD_O_RDWR, 0);
    if (fd < 0) return 22;
    struct dyad_dbg_info dbg;
    if (dyad_ioctl(fd, DYAD_DBG_GET_INFO, &dbg) < 0 || !dbg.sp_mon_enabled) return 23;
    struct dyad_dbg_bp bp = { .slot = 0, .enable = 1, .kind = 0, .addr = 0x40390000u };
    if (dyad_ioctl(fd, DYAD_DBG_SET_BP, &bp) < 0) return 24;
    bp.enable = 0;
    dyad_ioctl(fd, DYAD_DBG_SET_BP, &bp);
    struct dyad_dbg_bp wp = { .slot = 0, .enable = 1, .kind = 3, .addr = 0x3fce0000u };
    if (dyad_ioctl(fd, DYAD_DBG_SET_WP, &wp) < 0) return 26;
    wp.enable = 0;
    dyad_ioctl(fd, DYAD_DBG_SET_WP, &wp);
    dyad_close(fd);

    /* 4. /dev/gptimer0, /dev/wdt, /dev/rtc wakeup */
    fd = dyad_open("/dev/gptimer0", DYAD_O_RDWR, 0);
    struct dyad_gptimer_cfg gcfg = { .divider = 80, .count_up = 1, .enable = 1 };
    uint64_t zero = 0;
    struct dyad_gptimer_val g0;
    if (fd < 0 || dyad_ioctl(fd, DYAD_GPT_LOAD, &zero) < 0 ||
        dyad_ioctl(fd, DYAD_GPT_SET_CFG, &gcfg) < 0 ||
        dyad_ioctl(fd, DYAD_GPT_GET_VAL, &g0) < 0) return 30;
    gcfg.enable = 0;
    dyad_ioctl(fd, DYAD_GPT_SET_CFG, &gcfg); /* stop timer so TG0 autosuspends */
    dyad_close(fd);

    fd = dyad_open("/dev/wdt", DYAD_O_RDWR, 0);
    struct dyad_wdt_info wi0, wi1;
    if (fd < 0 || dyad_ioctl(fd, DYAD_WDT_GET_INFO, &wi0) < 0 ||
        dyad_ioctl(fd, DYAD_WDT_FEED, 0) < 0 ||
        dyad_ioctl(fd, DYAD_WDT_GET_INFO, &wi1) < 0 ||
        wi1.feed_count <= wi0.feed_count) return 40;
    dyad_close(fd);

    fd = dyad_open("/dev/rtc", DYAD_O_RDWR, 0);
    struct dyad_rtc_wakeup wk = { .mask = 0x15u, .ext1_pins = 0, .timer_us = 100000u };
    if (fd < 0 || dyad_ioctl(fd, DYAD_RTC_SET_WAKEUP, &wk) < 0) return 42;
    dyad_close(fd);

    /* 5. Dynamic pin ownership: GPIO12 free; button/UART0/USB always reserved */
    fd = dyad_open("/dev/gpio_info", DYAD_O_RDWR, 0);
    if (fd < 0) return 50;
    char gbuf[512];
    long gn = dyad_read(fd, gbuf, sizeof(gbuf) - 1);
    if (gn <= 0) return 51;
    gbuf[gn] = '\0';
    if (!has_substr(gbuf, "0:boot_button") || !has_substr(gbuf, "12:free")) return 52;
    struct dyad_gpio_cfg gc = { .pin = 0, .dir = 1 };
    if (dyad_ioctl(fd, DYAD_GPIO_SET_CFG, &gc) >= 0) return 53; /* button always reserved */
    gc.pin = 43;
    if (dyad_ioctl(fd, DYAD_GPIO_SET_CFG, &gc) >= 0) return 54; /* UART0 always reserved */
    gc.pin = 12; gc.pull = 1; gc.flags = (2u << 2);
    if (dyad_ioctl(fd, DYAD_GPIO_SET_CFG, &gc) < 0) return 55; /* GPIO12 must be free */
    struct dyad_gpio_val gv = { .pin = 12, .level = 1 };
    if (dyad_ioctl(fd, DYAD_GPIO_WRITE, &gv) < 0 || dyad_ioctl(fd, DYAD_GPIO_READ, &gv) < 0) return 56;
    dyad_close(fd);

    /* 6. /dev/ledc + /dev/rmt */
    fd = dyad_open("/dev/ledc", DYAD_O_RDWR, 0);
    struct dyad_ledc_cfg lcfg = { .ch = 0, .timer = 0, .pin = 15, .bits = 8, .freq_hz = 1000, .duty = 128 };
    if (fd < 0 || dyad_ioctl(fd, DYAD_LEDC_SET, &lcfg) < 0) return 57;
    lcfg.pin = 43;
    if (dyad_ioctl(fd, DYAD_LEDC_SET, &lcfg) >= 0) return 58;
    lcfg.pin = 15; lcfg.duty = 0;
    dyad_ioctl(fd, DYAD_LEDC_SET, &lcfg);
    dyad_close(fd);

    fd = dyad_open("/dev/rmt", DYAD_O_RDWR, 0);
    struct dyad_rmt_cfg rc = { .ch = 0, .pin = 15, .clk_div = 80 };
    if (fd < 0 || dyad_ioctl(fd, DYAD_RMT_CFG, &rc) >= 0) return 64; /* ch0 reserved for LED */
    rc.ch = 1; rc.flags = 1; rc.carrier_high = 10; rc.carrier_low = 10;
    struct dyad_rmt_syms syms = { .ch = 1, .count = 2, .syms = { 0x80100010u, 0x00100010u } };
    if (dyad_ioctl(fd, DYAD_RMT_CFG, &rc) < 0 || dyad_ioctl(fd, DYAD_RMT_TX, &syms) < 0) return 65;
    rc.clk_div = 0;
    dyad_ioctl(fd, DYAD_RMT_CFG, &rc);
    dyad_close(fd);

    /* 7. /dev/uart1 internal loopback */
    fd = dyad_open("/dev/uart1", DYAD_O_RDWR, 0);
    struct dyad_uart_cfg uc = { .baud = 115200, .data_bits = 8, .parity = 0, .stop_bits = 1 };
    uint32_t umode = DYAD_UART_MODE_LOOPBACK;
    if (fd < 0 || dyad_ioctl(fd, DYAD_UART_SET_CFG, &uc) < 0 ||
        dyad_ioctl(fd, DYAD_UART_SET_MODE, &umode) < 0 ||
        dyad_ioctl(fd, DYAD_UART_FLUSH, 0) < 0) return 60;
    if (dyad_write(fd, "DYAD", 4) != 4) return 61;
    for (volatile int i = 0; i < 8000; i++) { }
    char rx[4] = { 0 };
    long rn = dyad_read(fd, rx, 4);
    if (rn < 0 || (rn > 0 && (rn != 4 || rx[0] != 'D' || rx[1] != 'Y' || rx[2] != 'A' || rx[3] != 'D'))) return 62;
    umode = DYAD_UART_MODE_NORMAL;
    dyad_ioctl(fd, DYAD_UART_SET_MODE, &umode);
    dyad_close(fd);

    /* 8. /dev/mcpwm0, /dev/i2s0, /dev/twai, /dev/sdmmc, /dev/lcd_cam, /dev/i2c0 */
    fd = dyad_open("/dev/mcpwm0", DYAD_O_RDWR, 0);
    struct dyad_mcpwm_cfg mc = { .timer = 0, .op = 0, .pin_a = 15, .pin_b = 16, .period = 1000, .duty_a = 500, .deadtime_red = 10, .deadtime_fed = 10, .flags = 5 };
    if (fd < 0 || dyad_ioctl(fd, DYAD_MCPWM_CFG, &mc) < 0) return 70;
    mc.flags = 0;
    dyad_ioctl(fd, DYAD_MCPWM_CFG, &mc);
    dyad_close(fd);

    fd = dyad_open("/dev/i2s0", DYAD_O_RDWR, 0);
    struct dyad_i2s_cfg ic = { .sample_rate = 48000, .bits = 16, .mode = 0, .bck_pin = 15, .ws_pin = 16, .data_pin = 17, .dir = 0 };
    if (fd < 0 || dyad_ioctl(fd, DYAD_I2S_CFG, &ic) < 0) return 71;
    ic.sample_rate = 0;
    dyad_ioctl(fd, DYAD_I2S_CFG, &ic);
    dyad_close(fd);

    fd = dyad_open("/dev/twai", DYAD_O_RDWR, 0);
    struct dyad_twai_cfg tc = { .bitrate = 500000, .mode = 2, .tx_pin = 15, .rx_pin = 16 };
    struct dyad_twai_status ts;
    if (fd < 0 || dyad_ioctl(fd, DYAD_TWAI_CFG, &tc) < 0 || dyad_ioctl(fd, DYAD_TWAI_STATUS, &ts) < 0) return 72;
    tc.bitrate = 0;
    dyad_ioctl(fd, DYAD_TWAI_CFG, &tc);
    dyad_close(fd);

    fd = dyad_open("/dev/sdmmc", DYAD_O_RDWR, 0);
    struct dyad_sdmmc_cfg sc = { .slot = 0, .width = 4, .clk_div = 4, .dma_en = 1 };
    if (fd < 0 || dyad_ioctl(fd, DYAD_SDMMC_CFG, &sc) < 0) return 73;
    sc.width = 0;
    dyad_ioctl(fd, DYAD_SDMMC_CFG, &sc);
    dyad_close(fd);

    fd = dyad_open("/dev/lcd_cam", DYAD_O_RDWR, 0);
    struct dyad_lcd_cam_cfg lc = { .mode = 0, .bus_width = 16, .csc_mode = 1, .clk_div = 4 };
    if (fd < 0 || dyad_ioctl(fd, DYAD_LCD_CAM_CFG, &lc) < 0) return 74;
    lc.clk_div = 0;
    dyad_ioctl(fd, DYAD_LCD_CAM_CFG, &lc);
    dyad_close(fd);

    fd = dyad_open("/dev/i2c0", DYAD_O_RDWR, 0);
    struct dyad_i2c_cfg i2c = { .sda_pin = 16, .scl_pin = 17, .freq_hz = 400000 };
    if (fd < 0 || dyad_ioctl(fd, DYAD_I2C_SET_CFG, &i2c) < 0) return 75;
    i2c.freq_hz = 0;
    dyad_ioctl(fd, DYAD_I2C_SET_CFG, &i2c);
    dyad_close(fd);

    /* 9. Real hardware RNG (/dev/random & /dev/urandom) */
    fd = dyad_open("/dev/random", DYAD_O_RDONLY, 0);
    uint8_t rb1[32], rb2[32];
    struct dyad_rng_stats rst;
    if (fd < 0 || dyad_read(fd, rb1, 32) != 32 ||
        dyad_ioctl(fd, DYAD_RNG_STATS, &rst) < 0 ||
        (rst.source != 1 && rst.source != 2) || rst.bytes < 32) return 78;
    dyad_close(fd);
    fd = dyad_open("/dev/urandom", DYAD_O_RDONLY, 0);
    if (fd < 0 || dyad_read(fd, rb2, 32) != 32) return 79;
    dyad_close(fd);

    /* 10. Wi-Fi/BLE/RF backend: off at boot -> on -> cal -> wifi OTA (-EOPNOTSUPP) -> loopback TX/RX -> off */
    fd = dyad_open("/dev/radio", DYAD_O_RDWR, 0);
    struct dyad_radio_caps rad;
    struct dyad_radio_state rstate;
    struct dyad_radio_cal cal = { .len = 64 };
    struct dyad_radio_cfg rcfg = { .mode = DYAD_RADIO_MODE_WIFI, .channel = 6, .tx_power_dbm = 15, .coex_prio = 0 };
    if (fd < 0 || dyad_ioctl(fd, DYAD_RADIO_GET_STATE, &rstate) < 0 || rstate.powered != 0) return 80;
    if (dyad_ioctl(fd, DYAD_RADIO_POWER_ON, 0) < 0 ||
        dyad_ioctl(fd, DYAD_RADIO_GET_CAPS, &rad) < 0 || !rad.wifi_phy || !rad.ble_phy || rad.tx_rx_ready != 0 ||
        dyad_ioctl(fd, DYAD_RADIO_CAL, &cal) < 0 ||
        dyad_ioctl(fd, DYAD_RADIO_SET_CFG, &rcfg) < 0) return 81;
    if (dyad_write(fd, "OTA", 3) >= 0) return 82; /* physical OTA honestly returns -EOPNOTSUPP */
    rcfg.mode = DYAD_RADIO_MODE_LOOPBACK;
    if (dyad_ioctl(fd, DYAD_RADIO_SET_CFG, &rcfg) < 0) return 83;
    char rbuf[16] = { 0 };
    if (dyad_write(fd, "DYAD_RF", 7) != 7 || dyad_read(fd, rbuf, sizeof(rbuf)) != 7 || rbuf[0] != 'D' || rbuf[6] != 'F') return 84;
    if (dyad_ioctl(fd, DYAD_RADIO_GET_STATE, &rstate) < 0 || !rstate.calibrated || rstate.tx_frames < 1 || rstate.rx_frames < 1) return 85;
    if (dyad_ioctl(fd, DYAD_RADIO_POWER_OFF, 0) < 0 ||
        dyad_ioctl(fd, DYAD_RADIO_GET_STATE, &rstate) < 0 || rstate.powered != 0) return 86;
    dyad_close(fd);
    return 0;
}
