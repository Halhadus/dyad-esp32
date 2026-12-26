/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Example: Thermal sensor, SAR ADC (free pad GPIO15 = ADC2 ch4), BOOT button,
 * RTC info, /dev/power snapshot, and power governor control. */
#include <dyad/app.h>

int main(void)
{
    struct dyad_thermal th;
    int fd = dyad_open("/dev/thermal", DYAD_O_RDONLY, 0);
    if (fd < 0 || dyad_ioctl(fd, DYAD_THERMAL_GET, &th) < 0) {
        if (fd >= 0) dyad_close(fd);
        dyad_klog(DYAD_LOG_ERR, "sensors_pm_demo: /dev/thermal failed");
        return 1;
    }
    dyad_close(fd);

    /* ADC2 channel 4 maps to GPIO15, which remains free in both standalone and paired modes. */
    struct dyad_adc_req adc = { .channel = 4, .atten = 3 };
    fd = dyad_open("/dev/adc2", DYAD_O_RDWR, 0);
    if (fd < 0) {
        dyad_klog(DYAD_LOG_ERR, "sensors_pm_demo: /dev/adc2 open failed");
        return 2;
    }
    int ar = dyad_ioctl(fd, DYAD_ADC_READ, &adc);
    dyad_close(fd);
    if (ar == -DYAD_ETIMEDOUT) {
        dyad_klog(DYAD_LOG_INFO, "sensors_pm_demo: /dev/adc2 timed out (no SAR emulation)");
    } else if (ar < 0) {
        dyad_klog(DYAD_LOG_ERR, "sensors_pm_demo: /dev/adc2 read failed");
        return 2;
    }

    struct dyad_btn_state btn;
    fd = dyad_open("/dev/button", DYAD_O_RDONLY, 0);
    if (fd < 0 || dyad_ioctl(fd, DYAD_BTN_GET_STATE, &btn) < 0) {
        if (fd >= 0) dyad_close(fd);
        dyad_klog(DYAD_LOG_ERR, "sensors_pm_demo: /dev/button failed");
        return 3;
    }
    dyad_close(fd);

    struct dyad_rtc_info rtc;
    fd = dyad_open("/dev/rtc", DYAD_O_RDONLY, 0);
    if (fd < 0 || dyad_ioctl(fd, DYAD_RTC_GET_INFO, &rtc) < 0) {
        if (fd >= 0) dyad_close(fd);
        dyad_klog(DYAD_LOG_ERR, "sensors_pm_demo: /dev/rtc failed");
        return 4;
    }
    dyad_close(fd);

    char pwr[128];
    fd = dyad_open("/dev/power", DYAD_O_RDONLY, 0);
    if (fd < 0 || dyad_read(fd, pwr, sizeof(pwr) - 1) <= 0) {
        if (fd >= 0) dyad_close(fd);
        dyad_klog(DYAD_LOG_ERR, "sensors_pm_demo: /dev/power failed");
        return 5;
    }
    dyad_close(fd);

    if (dyad_syscall(SYS_power_ctl, DYAD_PWR_SET_GOVERNOR, DYAD_GOV_ONDEMAND, 0, 0, 0, 0) < 0) {
        dyad_klog(DYAD_LOG_ERR, "sensors_pm_demo: SYS_power_ctl failed");
        return 6;
    }

    dyad_klog(DYAD_LOG_INFO, "sensors_pm_demo: PASS");
    return 0;
}
