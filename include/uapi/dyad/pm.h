/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef DYAD_UAPI_PM_H
#define DYAD_UAPI_PM_H
#include <stdint.h>

enum dyad_pm_unit {
    DYAD_PM_AES, DYAD_PM_SHA, DYAD_PM_RSA, DYAD_PM_GDMA,
    DYAD_PM_RMT, DYAD_PM_SPI2, DYAD_PM_SPI3, DYAD_PM_USB_OTG,
    DYAD_PM_UART1, DYAD_PM_UART2, DYAD_PM_I2C0, DYAD_PM_I2C1,
    DYAD_PM_LEDC, DYAD_PM_PCNT, DYAD_PM_TG0, DYAD_PM_TG1,
    DYAD_PM_MCPWM0, DYAD_PM_MCPWM1, DYAD_PM_I2S0, DYAD_PM_I2S1,
    DYAD_PM_TWAI, DYAD_PM_SDMMC, DYAD_PM_LCD_CAM, DYAD_PM_SARADC,
    DYAD_PM_UNIT_COUNT
};
#define DYAD_PM_AUTO 0u
#define DYAD_PM_ON 1u
struct dyad_pm_unit_state {
    char name[12];
    uint32_t refs, enabled, policy, resumes, suspends;
};
struct dyad_pm_state {
    uint32_t version, cpu_mhz, min_mhz, max_mhz, governor, idle_mask, idle_delay_ms, cstate;
    struct dyad_pm_unit_state units[DYAD_PM_UNIT_COUNT];
};
#endif
