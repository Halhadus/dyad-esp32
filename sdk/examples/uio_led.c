/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <dyad/app.h>

int main(int argc, char **argv)
{
    (void)argc; (void)argv;
    int rc = 0;
    int fd = dyad_open("/dev/led", DYAD_O_RDWR, 0);
    if (fd >= 0) {
        struct dyad_led l = { 0, 64, 16, 0, 0, 0 };
        if (dyad_ioctl(fd, DYAD_LED_SET, &l) < 0) rc |= 1;
        dyad_close(fd);
    } else rc |= 1;
    int uio = dyad_open("/dev/uio/rmt", DYAD_O_RDWR, 0);
    if (uio >= 0) {
        struct dyad_uio_info info;
        if (dyad_ioctl(uio, DYAD_UIO_CLAIM, &info) >= 0) {
            if (dyad_ioctl(uio, DYAD_UIO_RELEASE, NULL) < 0) rc |= 2;
        } else rc |= 2;
        dyad_close(uio);
    } else rc |= 2;
    if (rc) dyad_klog(DYAD_LOG_ERR, "uio_led failed");
    else dyad_klog(DYAD_LOG_INFO, "uio_led done");
    return rc;
}
