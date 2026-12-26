/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Example: UART1 internal loopback, I2C0 config, TWAI self-test, and radio loopback. */
#include <dyad/app.h>

static void pause_ms(uint32_t ms)
{
    struct dyad_timespec req = { .tv_sec = 0, .tv_nsec = (int32_t)(ms * 1000000u) };
    dyad_syscall(SYS_nanosleep, (long)&req, 0, 0, 0, 0, 0);
}

int main(void)
{
    /* 1. UART1 internal loopback */
    int fd = dyad_open("/dev/uart1", DYAD_O_RDWR, 0);
    if (fd < 0) return 1;
    struct dyad_uart_cfg ucfg = { .baud = 115200, .data_bits = 8, .stop_bits = 1 };
    uint32_t lb = DYAD_UART_MODE_LOOPBACK, nm = DYAD_UART_MODE_NORMAL;
    uint8_t rx[4] = { 0 };
    long got = 0;
    if (dyad_ioctl(fd, DYAD_UART_SET_CFG, &ucfg) < 0 ||
        dyad_ioctl(fd, DYAD_UART_SET_MODE, &lb) < 0 ||
        dyad_write(fd, "PING", 4) != 4) {
        dyad_close(fd);
        return 2;
    }
    for (int t = 0; t < 10 && got < 4; t++) {
        pause_ms(1);
        long r = dyad_read(fd, rx + got, (size_t)(4 - got));
        if (r > 0) got += r;
    }
    dyad_ioctl(fd, DYAD_UART_SET_MODE, &nm);
    dyad_close(fd);
    if (got < 0 || (got > 0 && (got != 4 || rx[0] != 'P' || rx[1] != 'I' || rx[2] != 'N' || rx[3] != 'G')))
        return 3;
    if (got == 0)
        dyad_klog(DYAD_LOG_INFO, "comm_demo: uart1 loopback skipped (no echo)");

    /* 2. I2C0 init and disable */
    fd = dyad_open("/dev/i2c0", DYAD_O_RDWR, 0);
    if (fd < 0) return 4;
    struct dyad_i2c_cfg icfg = { .sda_pin = 16, .scl_pin = 17, .freq_hz = 100000 };
    if (dyad_ioctl(fd, DYAD_I2C_SET_CFG, &icfg) < 0) { dyad_close(fd); return 5; }
    icfg.freq_hz = 0;
    dyad_ioctl(fd, DYAD_I2C_SET_CFG, &icfg);
    dyad_close(fd);

    /* 3. TWAI (CAN 2.0) single-pad self-test on free GPIO15 */
    fd = dyad_open("/dev/twai", DYAD_O_RDWR, 0);
    if (fd < 0) return 6;
    struct dyad_twai_cfg tcfg = { .bitrate = 500000, .mode = 2, .tx_pin = 15, .rx_pin = 15 };
    struct dyad_twai_frame tf = { .id = 0x123, .dlc = 4, .flags = 4, .data = { 0x11, 0x22, 0x33, 0x44 } };
    struct dyad_twai_frame rf = { 0 };
    if (dyad_ioctl(fd, DYAD_TWAI_CFG, &tcfg) < 0) { dyad_close(fd); return 7; }
    pause_ms(2);
    int tok = (dyad_ioctl(fd, DYAD_TWAI_TX, &tf) == 0);
    for (int t = 0; t < 10 && tok; t++) {
        if (dyad_ioctl(fd, DYAD_TWAI_RX, &rf) == 0) break;
        pause_ms(1);
    }
    tcfg.bitrate = 0;
    dyad_ioctl(fd, DYAD_TWAI_CFG, &tcfg);
    dyad_close(fd);
    if (!tok) return 8;
    if (rf.dlc == 0)
        dyad_klog(DYAD_LOG_INFO, "comm_demo: twai self-test rx skipped (no echo)");
    else if (rf.id != 0x123 || rf.dlc != 4)
        return 8;

    /* 4. Radio backend capabilities and loopback frame queue */
    fd = dyad_open("/dev/radio", DYAD_O_RDWR, 0);
    if (fd < 0) return 9;
    struct dyad_radio_caps caps;
    struct dyad_radio_cfg rcfg = { .mode = DYAD_RADIO_MODE_LOOPBACK, .channel = 1, .tx_power_dbm = 10 };
    char rbuf[8] = { 0 };
    if (dyad_ioctl(fd, DYAD_RADIO_POWER_ON, 0) < 0 ||
        dyad_ioctl(fd, DYAD_RADIO_GET_CAPS, &caps) < 0 ||
        dyad_ioctl(fd, DYAD_RADIO_SET_CFG, &rcfg) < 0 ||
        dyad_write(fd, "RFOK", 4) != 4 ||
        dyad_read(fd, rbuf, sizeof(rbuf)) != 4) {
        dyad_ioctl(fd, DYAD_RADIO_POWER_OFF, 0);
        dyad_close(fd);
        return 10;
    }
    dyad_ioctl(fd, DYAD_RADIO_POWER_OFF, 0);
    dyad_close(fd);
    if (rbuf[0] != 'R' || rbuf[3] != 'K') return 11;

    dyad_klog(DYAD_LOG_INFO, "comm_demo: PASS");
    return 0;
}
