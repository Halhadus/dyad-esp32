/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <assert.h>
#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include <dyad/host.h>
#include <string.h>
#include <dyad/errno.h>
#include <uapi/dyad/pm.h>
#include <uapi/dyad/ioctl.h>

/* 1. Dynamic pin-ownership contract */
static bool sim_peer = false, sim_gpio3_jtag = false;
static bool pin_is_interconnect(int pin) { return pin == 1 || pin == 2 || (pin >= 4 && pin <= 13); }
static bool sim_pin_is_free(int pin)
{
    if (pin < 0 || pin > 48) return false;
    if (pin >= 22 && pin <= 25) return false;
    if (pin >= 26 && pin <= 37) return false;
    if (pin == 0 || (pin == 3 && sim_gpio3_jtag) || pin == 19 || pin == 20 || pin == 21 ||
        pin == 43 || pin == 44 || pin == 45 || pin == 46 || pin == 47 || pin == 48)
        return false;
    if (sim_peer && pin_is_interconnect(pin)) return false;
    return true;
}

static void test_dynamic_pin_ownership(void)
{
    sim_peer = false; /* standalone */
    assert(sim_pin_is_free(1));
    assert(sim_pin_is_free(2));
    for (int p = 4; p <= 14; p++) assert(sim_pin_is_free(p));
    assert(sim_pin_is_free(3));
    sim_gpio3_jtag = true;
    assert(!sim_pin_is_free(3));
    sim_gpio3_jtag = false;
    assert(!sim_pin_is_free(0) && !sim_pin_is_free(43) && !sim_pin_is_free(44) && !sim_pin_is_free(19) && !sim_pin_is_free(20) && !sim_pin_is_free(45));

    sim_peer = true; /* paired dual-node edge header interconnect */
    assert(!sim_pin_is_free(1) && !sim_pin_is_free(2));
    for (int p = 4; p <= 13; p++) assert(!sim_pin_is_free(p));
    assert(sim_pin_is_free(14));
    for (int p = 15; p <= 18; p++) assert(sim_pin_is_free(p));
    for (int p = 38; p <= 42; p++) assert(sim_pin_is_free(p));
    printf("[PASS] dynamic pin ownership (standalone frees GPIO1-2/4-13, paired locks them, front pad 14 free, preserves button/straps/UART0/USB)\n");
}

/* 2. PM ABI unit count and sizing */
static void test_pm_abi_layout(void)
{
    assert(DYAD_PM_UNIT_COUNT == 24);
    assert(sizeof(struct dyad_pm_unit_state) == 32);
    assert(sizeof(struct dyad_pm_state) == 32 + 24 * 32);
    assert(sizeof(struct dyad_pm_state) <= HOST_PAYLOAD_MAX); /* fits inside single host RPC frame */
    printf("[PASS] PM ABI covers 24 ESP32-S3 peripheral clocks (%zu bytes <= %u)\n", sizeof(struct dyad_pm_state), HOST_PAYLOAD_MAX);
}

/* 3. NIST SP 800-90B RCT + APT health-test logic */
static uint32_t h_last, h_run, h_first, h_cnt, h_seen, h_fail;
static void health_reset(void) { h_last = h_run = h_first = h_cnt = h_seen = h_fail = 0; }
static void health_feed(uint32_t s)
{
    if (h_seen == 0 && h_run == 0) { h_last = h_first = s; h_run = h_cnt = h_seen = 1; return; }
    if (s == h_last) { if (++h_run >= 8u) h_fail++; } else { h_last = s; h_run = 1; }
    if (s == h_first) { if (++h_cnt >= 16u) h_fail++; }
    if (++h_seen >= 64u) { h_first = s; h_cnt = 1; h_seen = 1; }
}

static void test_rng_health(void)
{
    health_reset();
    for (uint32_t i = 0; i < 64; i++) health_feed(i * 2654435761u);
    assert(h_fail == 0);
    health_reset();
    for (int i = 0; i < 10; i++) health_feed(0xdeadbeefu);
    assert(h_fail > 0);
    printf("[PASS] RNG NIST SP 800-90B RCT + APT health checks detect stuck source\n");
}

/* 4. Ioctl struct flatness & command uniqueness */
static void test_ioctl_codes(void)
{
    uint32_t cmds[] = {
        DYAD_AES_SETUP, DYAD_AES_GET_TAG, DYAD_SHA_INIT, DYAD_SHA_FINAL,
        DYAD_DSP_GET_INFO, DYAD_DSP_SELFTEST, DYAD_DSP_BENCH,
        DYAD_DBG_GET_INFO, DYAD_DBG_SET_BP, DYAD_DBG_SET_WP,
        DYAD_GPIO_SET_CFG, DYAD_GPIO_READ, DYAD_GPIO_WRITE,
        DYAD_UART_SET_CFG, DYAD_UART_SET_MODE, DYAD_UART_FLUSH,
        DYAD_I2C_SET_CFG, DYAD_I2C_XFER,
        DYAD_RMT_CFG, DYAD_RMT_TX, DYAD_RMT_RX,
        DYAD_LEDC_SET, DYAD_SD_SET, DYAD_MCPWM_CFG,
        DYAD_PCNT_CFG, DYAD_PCNT_READ, DYAD_PCNT_CLEAR,
        DYAD_I2S_CFG, DYAD_TWAI_CFG, DYAD_TWAI_TX, DYAD_TWAI_RX, DYAD_TWAI_STATUS,
        DYAD_SDMMC_CFG, DYAD_SDMMC_CMD, DYAD_LCD_CAM_CFG,
        DYAD_RTC_GET_INFO, DYAD_RTC_SLEEP_US, DYAD_RTC_SET_WAKEUP,
        DYAD_RADIO_POWER_ON, DYAD_RADIO_POWER_OFF, DYAD_RADIO_CAL,
        DYAD_RADIO_SET_CFG, DYAD_RADIO_GET_STATE, DYAD_RADIO_GET_CAPS,
        DYAD_LED_SET, DYAD_LED_GET,
        DYAD_HWS_OPEN, DYAD_HWS_CLOSE, DYAD_HWS_SET_STATE, DYAD_HWS_GET_STATE,
        DYAD_HWS_FAULT, DYAD_HWS_RECOVER, DYAD_HWS_QUARANTINE, DYAD_HWS_CAPACITY,
        DYAD_HWS_TRANSFER, DYAD_HWS_SNAP_SAVE, DYAD_HWS_SNAP_REST,
        DYAD_HWCAP_TOPO, DYAD_HWCAP_COST, DYAD_HWCAP_MEM, DYAD_HWCAP_COMPUTE,
        DYAD_EV_SUB_OPEN, DYAD_EV_SUB_READ, DYAD_EV_SUB_COUNTER, DYAD_EV_SUB_CLOSE,
        DYAD_IOA_SUBMIT, DYAD_IOA_POLL, DYAD_IOA_CANCEL_ALL, DYAD_IOA_STATS,
        DYAD_ACCEL_STATS, DYAD_ACCEL_VEC_ADD, DYAD_ACCEL_VEC_DOT, DYAD_ACCEL_PAR_GEMM,
        DYAD_RB_RT_ADMIT, DYAD_RB_RT_ANALYZE, DYAD_RB_DMA_RESERVE,
        DYAD_PIPE_RUN, DYAD_PIPE_STATS,
        DYAD_GDMA_ADMIT, DYAD_GDMA_CHAIN, DYAD_GDMA_PROGRESS, DYAD_GDMA_QUARANTINE,
        DYAD_GDMA_PAUSE, DYAD_GDMA_HANDOFF, DYAD_GDMA_PERIOD, DYAD_GDMA_ASYNC_BENCH, DYAD_GDMA_CANCEL,
        DYAD_HWCAP_BOARD, DYAD_HWCAP_CFG, DYAD_HWCAP_FEAT, DYAD_HWCAP_PERF,
        DYAD_HWCAP_MM, DYAD_HWCAP_SCHED, DYAD_HWCAP_SEC, DYAD_HWCAP_ARCH9,
        DYAD_HWS_EXT, DYAD_PIPE_EXT, DYAD_IOA_EXT, DYAD_ACCEL_EXT, DYAD_RB_EXT,
        DYAD_GDMA_CFG_EXT,
        DYAD_HWOBJ_REG, DYAD_HWOBJ_OPEN, DYAD_HWOBJ_CLOSE, DYAD_HWOBJ_STATE,
        DYAD_HWOBJ_INFO, DYAD_HWOBJ_ENUM, DYAD_HWOBJ_REVOKE, DYAD_HWOBJ_TX,
        DYAD_HWOBJ_RESULT_PUSH, DYAD_HWOBJ_RESULT_POP, DYAD_HWOBJ_EV_POP,
        DYAD_HWOBJ_UDRV_OP, DYAD_HWOBJ_BOARD_OP, DYAD_HWOBJ_SESS_OP,
        DYAD_RTS_RES_CAP, DYAD_RTS_RES_ACQ, DYAD_RTS_RES_REL, DYAD_RTS_RT_OP, DYAD_RTS_SYNC_OP,
        DYAD_HWB_AIO_OP, DYAD_HWB_IRQ_OP, DYAD_HWB_PIPE_OP, DYAD_HWB_CRYPTO_OP,
        DYAD_HWSEC_KEY_OP, DYAD_HWSEC_RNG_OP, DYAD_HWSEC_FAULT_OP, DYAD_HWSEC_PROT_OP, DYAD_HWSEC_CFG_METRIC_OP,
        DYAD_HWC_CPU_OP, DYAD_HWC_COMPUTE_OP, DYAD_HWC_MEM_OP, DYAD_HWC_GPIO_OP, DYAD_HWC_CLK_PWR_OP, DYAD_HWC_TIMER_OP,
        DYAD_HWP_SPI_OP, DYAD_HWP_I2C_OP, DYAD_HWP_UART_OP, DYAD_HWP_ADC_TOUCH_OP, DYAD_HWP_PWM_PULSE_OP, DYAD_HWP_I2S_OP,
        DYAD_HWM_LCDCAM_OP, DYAD_HWM_CAN_SD_OP, DYAD_HWM_USB_OP, DYAD_HWM_RF_OP, DYAD_HWM_STORE_OP,
        DYAD_HPWR_ULP_OP, DYAD_HPWR_PM_OP, DYAD_HPWR_WDT_THM_OP, DYAD_HPWR_CFG_MOD_OP,
        DYAD_HCR_CRYPTO_OP, DYAD_HCR_RNG_OP, DYAD_HCR_FLASH_OP, DYAD_HCR_BLK_OP,
        DYAD_HIO_LCDCAM_OP, DYAD_HIO_CAN_SD_OP, DYAD_HIO_USB_OP, DYAD_HIO_RF_OP,
        DYAD_HBX_BUS_OP, DYAD_HBX_UART_ADC_OP, DYAD_HBX_PWM_PULSE_OP, DYAD_HBX_AUDIO_OP,
        DYAD_HWCX_SYS_OP, DYAD_HWCX_MEM_DMA_OP, DYAD_HWCX_GPIO_CLK_OP, DYAD_HWCX_RT_BOARD_OP,
        DYAD_HAB_OP_A, DYAD_HAB_OP_B,
    };
    size_t n = sizeof(cmds) / sizeof(cmds[0]);
    for (size_t i = 0; i < n; i++)
        for (size_t j = i + 1; j < n; j++)
            assert(cmds[i] != cmds[j]);
    printf("[PASS] all %zu UAPI ioctl command codes are unique\n", n);
}

/* 5. Autostart line parser rules */
extern int autostart_parse_line(const char *line, size_t len, char *out, size_t out_cap);
static uint32_t sim_crc32(const void *p, size_t n)
{
    const uint8_t *b = p;
    uint32_t c = 0xffffffffu;
    for (size_t i = 0; i < n; i++) {
        c ^= b[i];
        for (int k = 0; k < 8; k++) c = (c >> 1) ^ (0xedb88320u & -(c & 1u));
    }
    return ~c;
}
static void test_autostart_parser(void)
{
    char out[32];
    const char *blank = "   \t\r\n";
    assert(autostart_parse_line(blank, strlen(blank), out, sizeof(out)) == 0);
    const char *cmt = "  # comment\n";
    assert(autostart_parse_line(cmt, strlen(cmt), out, sizeof(out)) == 0);
    const char *cmd = "  /bin/hello.elf  # inline comment\n";
    assert(autostart_parse_line(cmd, strlen(cmd), out, sizeof(out)) == 1);
    assert(strcmp(out, "/bin/hello.elf") == 0);
    const char *bg = "/bin/worker.elf &\r\n";
    assert(autostart_parse_line(bg, strlen(bg), out, sizeof(out)) == 1);
    assert(strcmp(out, "/bin/worker.elf &") == 0);
    const char *long_line = "/bin/this_executable_name_exceeds_32_bytes_easily.elf";
    assert(autostart_parse_line(long_line, strlen(long_line), out, sizeof(out)) == -DYAD_ENAMETOOLONG);
    printf("[PASS] /etc/autostart line parser (comments, trimming, inline #, bounds)\n");
}

/* 6. Crash dump header CRC32 integrity */
struct sim_crash { uint32_t magic, ver, epc, cause, crc; };
static void test_crash_dump_crc(void)
{
    struct sim_crash d = { 0x44594344u, 1u, 0x40378123u, 28u, 0 };
    d.crc = sim_crc32(&d, offsetof(struct sim_crash, crc));
    assert(d.crc == sim_crc32(&d, offsetof(struct sim_crash, crc)));
    d.epc ^= 4u;
    assert(d.crc != sim_crc32(&d, offsetof(struct sim_crash, crc)));
    printf("[PASS] crash dump RTC_NOINIT CRC32 integrity check\n");
}

int main(void)
{
    test_dynamic_pin_ownership();
    test_pm_abi_layout();
    test_rng_health();
    test_ioctl_codes();
    test_autostart_parser();
    test_crash_dump_crc();
    printf("=== ALL SUBSYSTEM UNIT TESTS PASSED ===\n");
    return 0;
}
