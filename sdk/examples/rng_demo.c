/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Example: Hardware TRNG reads via /dev/random, dyad_getrandom(), and health stats. */
#include <dyad/app.h>

int main(void)
{
    uint8_t buf[32];
    uint8_t sys_buf[16];
    struct dyad_rng_stats st;

    int fd = dyad_open("/dev/random", DYAD_O_RDONLY, 0);
    if (fd < 0) {
        dyad_klog(DYAD_LOG_ERR, "rng_demo: failed to open /dev/random");
        return 1;
    }
    if (dyad_read(fd, buf, sizeof(buf)) != (long)sizeof(buf)) {
        dyad_close(fd);
        dyad_klog(DYAD_LOG_ERR, "rng_demo: short read");
        return 2;
    }
    if (dyad_ioctl(fd, DYAD_RNG_STATS, &st) < 0 || st.bytes < sizeof(buf)) {
        dyad_close(fd);
        dyad_klog(DYAD_LOG_ERR, "rng_demo: DYAD_RNG_STATS failed");
        return 3;
    }
    dyad_close(fd);

    if (dyad_getrandom(sys_buf, sizeof(sys_buf)) < 0) {
        dyad_klog(DYAD_LOG_ERR, "rng_demo: dyad_getrandom failed");
        return 4;
    }

    int all_same = 1;
    for (size_t i = 1; i < sizeof(buf); i++) {
        if (buf[i] != buf[0]) { all_same = 0; break; }
    }
    if (all_same) {
        dyad_klog(DYAD_LOG_ERR, "rng_demo: stuck entropy output");
        return 5;
    }

    dyad_klog(DYAD_LOG_INFO, "rng_demo: PASS");
    return 0;
}
