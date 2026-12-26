/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Example: WS2812B RGB status LED control via /dev/led (RGB default, optional GRB). */
#include <dyad/app.h>

static void delay_ms(uint32_t ms)
{
    struct dyad_timespec req = { .tv_sec = (int64_t)(ms / 1000u), .tv_nsec = (int32_t)((ms % 1000u) * 1000000u) };
    dyad_syscall(SYS_nanosleep, (long)&req, 0, 0, 0, 0, 0);
}

int main(void)
{
    int fd = dyad_open("/dev/led", DYAD_O_RDWR, 0);
    if (fd < 0) {
        dyad_klog(DYAD_LOG_ERR, "led_demo: failed to open /dev/led");
        return 1;
    }

    static const struct dyad_led colors[] = {
        { 16,  0,  0, 0, 0, 0 }, /* red (RGB order) */
        {  0, 16,  0, 0, 0, 0 }, /* green */
        {  0,  0, 16, 0, 0, 0 }, /* blue */
        {  0,  0,  0, 0, 0, 0 }, /* off */
    };

    for (size_t i = 0; i < sizeof(colors) / sizeof(colors[0]); i++) {
        struct dyad_led c = colors[i];
        if (dyad_ioctl(fd, DYAD_LED_SET, &c) < 0) {
            dyad_close(fd);
            dyad_klog(DYAD_LOG_ERR, "led_demo: DYAD_LED_SET failed");
            return 2;
        }
        delay_ms(120);
    }

    dyad_close(fd);
    dyad_klog(DYAD_LOG_INFO, "led_demo: PASS");
    return 0;
}
