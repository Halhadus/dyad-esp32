/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <assert.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define HOST_TEST 1
#include <dyad/hw_periph.h>

uint64_t ktime_get_us(void) { static uint64_t t = 1000; t += 50; return t; }
void *kzalloc(size_t n, uint32_t fl) { (void)fl; return calloc(1, n); }
void kfree(void *p) { free(p); }
uint32_t arch_irq_save(void) { return 0; }
void arch_irq_restore(uint32_t s) { (void)s; }
void arch_cpu_relax(void) {}
uint32_t arch_xchg32(volatile uint32_t *p, uint32_t v) { uint32_t o = *p; *p = v; return o; }

int main(void)
{
    uint32_t sid = 0, sid2 = 0, out0 = 0, out1 = 0;

    /* §11 SPI */
    assert(hwp_spi_open(2, 0, 30000000, 0, 1, false, 10, &sid) == 0);
    assert(hwp_spi_xfer_seq(sid, 0, 0, 0, 8, 5000, &out0) == 0 && out0 == 26666666u);
    assert(hwp_spi_close(sid, 10) == 0);
    assert(hwp_spi_open(1, 0, 10000000, 0, 1, true, 10, &sid) == -EINVAL);
    assert(hwp_spi_open(2, 0, 10000000, 0, 4, true, 10, &sid) == 0);
    assert(hwp_spi_open(2, 1, 10000000, 0, 1, false, 11, &sid2) == -EBUSY);
    assert(hwp_spi_xfer_seq(sid, 1, 3, 2, 64, 5000, &out0) == 0 && out0 == 10000000u);
    assert(hwp_spi_xfer_seq(sid, 99, 0, 0, 8, 1000, &out0) == -EINVAL);
    assert(hwp_spi_close(sid, 11) == -ENOENT);
    assert(hwp_spi_close(sid, 10) == 0);
    assert(hwp_spi_open(2, 1, 10000000, 0, 1, false, 11, &sid2) == 0);

    /* §12 I2C */
    assert(hwp_i2c_open(0, 0x01, false, false, 100000, 10, &sid) == -EINVAL);
    assert(hwp_i2c_open(0, 0x50, false, false, 400000, 10, &sid) == 0);
    assert(hwp_i2c_txrx(sid, 2, 4, true, 1, &out0) == -EIO && out0 == 1);
    assert(hwp_i2c_txrx(sid, 2, 4, true, 0, &out0) == 0 && out0 == 1);
    assert(hwp_i2c_recover(sid, 1, &out0) == 0 && out0 == 1);
    assert(hwp_i2c_recover(sid, 9, &out0) == -EINVAL);

    /* §13 UART */
    assert(hwp_uart_open(5, 115200, 8, 0, 1, 0, 10, &sid) == -EINVAL);
    assert(hwp_uart_open(1, 115200, 8, 0, 1, 4, 10, &sid) == 0);
    assert(hwp_uart_ctrl(sid, 0x3, '\n', 96, 32, true) == 0);
    assert(hwp_uart_record_err(sid, true, false, false, &out0) == 0 && out0 == 1);
    assert(hwp_uart_record_err(sid, false, false, true, &out0) == 0 && out0 == 2);

    /* §14 ADC */
    assert(hwp_adc_open(0, 2, 3, 2, 1000, 10, &sid) == 0);
    assert(hwp_adc_set_window(sid, 2000, 1000, 10) == -EINVAL);
    assert(hwp_adc_set_window(sid, 500, 3000, 50) == 0);
    assert(hwp_adc_push_sample(sid, 3500, 1000, &out0, &out1) == 0 && out0 > 2000 && (out1 & 1u));
    assert(hwp_adc_push_sample(sid, 300, 2000, &out0, &out1) == 0 && (out1 & 2u));

    /* §15 Touch */
    assert(hwp_touch_cfg_group((1u << 1) | (1u << 4), 200, 40, 2, true) == 0);
    int edge = 0;
    assert(hwp_touch_sample(1, 5000, &edge) == 0 && edge == 0);
    for (int i = 0; i < 8; i++) assert(hwp_touch_sample(1, 4000, &edge) == 0);
    assert(hwp_touch_sample(1, 4000, &edge) == 0 && (edge == 0 || edge == 1));
    assert(hwp_touch_sample(0, 1000, &edge) == -EINVAL);

    /* §16 MCPWM / LEDC / SDM */
    assert(hwp_pwm_reserve(0, 0, 1, 20000, 4, 4, 10, &sid) == 0);
    assert(hwp_pwm_reserve(0, 1, 1, 20000, 4, 4, 11, &sid2) == -EBUSY);
    assert(hwp_pwm_fault_op(sid, true, false, &out0) == 0 && out0 == 1);
    assert(hwp_pwm_fault_op(sid, false, false, &out0) == 0 && out0 == 1);
    int32_t nxt = 0, cl = 0;
    assert(hwp_pwm_fade(sid, 10, 20, 8, &nxt) == 0 && nxt == 18);
    assert(hwp_pwm_fade(sid, 18, 20, 8, &nxt) == 1 && nxt == 20);
    assert(hwp_sdm_set(0, 200, &cl) == 0 && cl == 127);
    assert(hwp_sdm_set(0, -200, &cl) == 0 && cl == -128);

    /* §17 PCNT & RMT */
    assert(hwp_pcnt_cfg(0, 1000, 100, false, &out0) == 0 && out0 == 80);
    int64_t acc = 0; int wp_hit = 0;
    assert(hwp_pcnt_snap(0, 120, &acc, &wp_hit) == 0 && acc == 120 && wp_hit == 1);
    uint8_t sb = 0, sb2 = 0;
    assert(hwp_rmt_alloc(0, 2, 38000, 0, &sb) == 0 && sb == 0);
    assert(hwp_rmt_alloc(1, 3, 38000, 1, &sb2) == 0 && sb2 == 2);
    assert(hwp_rmt_free(0) == 0);

    /* §18 I2S / PDM */
    assert(hwp_i2s_open(0, 48000, 16, 0, 3, 0, 10, &sid) == 0);
    uint64_t pos = 0;
    assert(hwp_i2s_step(sid, 480, false, 0, &pos, &out1) == 0 && pos == 480 && out1 == 10000);
    assert(hwp_i2s_step(sid, 480, true, 2, &pos, &out1) == -EPIPE);
    assert(hwp_i2s_ctl(sid, false, false, &out0) == 0 && out0 == 1);

    /* Process teardown releases owned sessions (pid 11 still holds non-exclusive SPI2) */
    hwp_release_pid(10);
    assert(hwp_spi_open(2, 0, 10000000, 0, 1, true, 12, &sid) == -EBUSY);
    hwp_release_pid(11);
    assert(hwp_spi_open(2, 0, 10000000, 0, 1, true, 12, &sid) == 0);
    assert(hwp_pwm_reserve(0, 0, 1, 20000, 4, 4, 12, &sid2) == 0);

    printf("[PASS] hw_periph (§11-§18 stateful sessions, conflicts, thresholds, fade, SDM, PCNT, RMT, I2S, PID release)\n");
    return 0;
}
