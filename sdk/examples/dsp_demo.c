/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Example: 128-bit PIE/SIMD vector ops, FP32 FPU dot product, and /dev/dsp info. */
#include <dyad/app.h>
#include <dyad/dsp.h>

int main(void)
{
    int fd = dyad_open("/dev/dsp", DYAD_O_RDONLY, 0);
    if (fd < 0) return 1;
    struct dyad_dsp_info info;
    if (dyad_ioctl(fd, DYAD_DSP_GET_INFO, &info) < 0 || !info.has_pie || !info.has_fpu) {
        dyad_close(fd);
        return 2;
    }
    dyad_close(fd);

    uint32_t t0 = dyad_ccount();

    int8_t a8[16] __attribute__((aligned(16)));
    int8_t b8[16] __attribute__((aligned(16)));
    int8_t s8[16] __attribute__((aligned(16)));
    for (int i = 0; i < 16; i++) { a8[i] = 90; b8[i] = 60; }
    dyad_vec_add_i8(a8, b8, s8, 1);
    if (s8[0] != 127 || s8[15] != 127) return 3;

    int16_t a16[8] __attribute__((aligned(16))) = { 1, 2, 3, 4, 5, 6, 7, 8 };
    int16_t b16[8] __attribute__((aligned(16))) = { 8, 7, 6, 5, 4, 3, 2, 1 };
    if (dyad_vec_dot_i16(a16, b16, 1) != 120) return 4;

    float af[4] = { 1.0f, 2.0f, 3.0f, 4.0f };
    float bf[4] = { 2.0f, 3.0f, 4.0f, 5.0f };
    if ((int)dyad_vec_dot_f32(af, bf, 4) != 40) return 5;

    if (dyad_ccount() == t0) return 6;

    dyad_klog(DYAD_LOG_INFO, "dsp_demo: PASS");
    return 0;
}
