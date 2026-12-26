/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Example: GPTimer, LEDC PWM, PCNT pulse counter, RMT, and MCPWM configuration. */
#include <dyad/app.h>

int main(void)
{
    int fd = dyad_open("/dev/gptimer0", DYAD_O_RDWR, 0);
    if (fd < 0) return 1;
    uint64_t zero = 0;
    struct dyad_gptimer_cfg gcfg = { .divider = 80, .count_up = 1, .enable = 1 };
    struct dyad_gptimer_val gval = { 0 };
    if (dyad_ioctl(fd, DYAD_GPT_LOAD, &zero) < 0 ||
        dyad_ioctl(fd, DYAD_GPT_SET_CFG, &gcfg) < 0 ||
        dyad_ioctl(fd, DYAD_GPT_GET_VAL, &gval) < 0) {
        dyad_close(fd);
        return 2;
    }
    gcfg.enable = 0;
    dyad_ioctl(fd, DYAD_GPT_SET_CFG, &gcfg);
    dyad_close(fd);

    fd = dyad_open("/dev/ledc", DYAD_O_RDWR, 0);
    if (fd < 0) return 3;
    struct dyad_ledc_cfg lcfg = { .ch = 0, .timer = 0, .pin = 15, .bits = 10, .freq_hz = 1000, .duty = 512 };
    if (dyad_ioctl(fd, DYAD_LEDC_SET, &lcfg) < 0) { dyad_close(fd); return 4; }
    lcfg.freq_hz = 0;
    dyad_ioctl(fd, DYAD_LEDC_SET, &lcfg);
    dyad_close(fd);

    fd = dyad_open("/dev/pcnt", DYAD_O_RDWR, 0);
    if (fd < 0) return 5;
    struct dyad_pcnt_cfg pcfg = { .unit = 0, .pulse_pin = 15, .ctrl_pin = 0xff, .filter = 10, .low_lim = -100, .high_lim = 100 };
    struct dyad_pcnt_val pval = { .unit = 0 };
    if (dyad_ioctl(fd, DYAD_PCNT_CFG, &pcfg) < 0 ||
        dyad_ioctl(fd, DYAD_PCNT_READ, &pval) < 0) {
        dyad_close(fd);
        return 6;
    }
    dyad_close(fd);

    fd = dyad_open("/dev/mcpwm0", DYAD_O_RDWR, 0);
    if (fd < 0) return 7;
    struct dyad_mcpwm_cfg mcfg = { .timer = 0, .op = 0, .pin_a = 15, .pin_b = 16, .period = 1000, .duty_a = 250, .flags = 1 };
    if (dyad_ioctl(fd, DYAD_MCPWM_CFG, &mcfg) < 0) { dyad_close(fd); return 8; }
    mcfg.flags = 0;
    dyad_ioctl(fd, DYAD_MCPWM_CFG, &mcfg);
    dyad_close(fd);

    fd = dyad_open("/dev/rmt", DYAD_O_RDWR, 0);
    if (fd < 0) return 9;
    struct dyad_rmt_cfg rcfg = { .ch = 1, .pin = 15, .clk_div = 80, .flags = 0 };
    if (dyad_ioctl(fd, DYAD_RMT_CFG, &rcfg) < 0) { dyad_close(fd); return 10; }
    rcfg.clk_div = 0;
    dyad_ioctl(fd, DYAD_RMT_CFG, &rcfg);
    dyad_close(fd);

    dyad_klog(DYAD_LOG_INFO, "timers_pwm_demo: PASS");
    return 0;
}
