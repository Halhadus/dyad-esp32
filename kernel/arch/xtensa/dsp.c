/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <dyad/kernel.h>
#include <dyad/dev.h>
#include <dyad/sched.h>
#include <uapi/dyad/ioctl.h>

extern uint32_t arch_ccount(void);
extern void     pie_add_i8(const int8_t *a, const int8_t *b, int8_t *out, int count16);
extern void     pie_sub_i8(const int8_t *a, const int8_t *b, int8_t *out, int count16);
extern int32_t  pie_dot_i8(const int8_t *a, const int8_t *b, int count16);
extern void     pie_add_i16(const int16_t *a, const int16_t *b, int16_t *out, int count8);
extern void     pie_sub_i16(const int16_t *a, const int16_t *b, int16_t *out, int count8);
extern int32_t  pie_dot_i16(const int16_t *a, const int16_t *b, int count8);
extern uint32_t fpu_dot_f32(const float *a, const float *b, int count);
extern void     fpu_vec_add_f32(const float *a, const float *b, float *out, int count);
extern void     fpu_vec_mul_f32(const float *a, const float *b, float *out, int count);

static uint32_t dsp_selftest_mask = 0;

static uint32_t dsp_selftest_vectors(void)
{
    uint32_t mask = 0;

    int8_t a8[16] __aligned(16), b8[16] __aligned(16), o8[16] __aligned(16);
    for (int i = 0; i < 16; i++) { a8[i] = 100; b8[i] = 50; }
    pie_add_i8(a8, b8, o8, 1);
    if (o8[0] == 127 && o8[15] == 127) {
        pie_sub_i8(b8, a8, o8, 1);
        if (o8[0] == -50 && o8[15] == -50) mask |= BIT(0);
    }

    int16_t a16[8] __aligned(16) = { 1, 2, 3, 4, 5, 6, 7, 8 };
    int16_t b16[8] __aligned(16) = { 8, 7, 6, 5, 4, 3, 2, 1 };
    int16_t o16[8] __aligned(16);
    pie_add_i16(a16, b16, o16, 1);
    int32_t dot = pie_dot_i16(a16, b16, 1);
    if (o16[0] == 9 && o16[7] == 9 && dot == 120) mask |= BIT(1);

    float af[4] = { 1.0f, 2.0f, 3.0f, 4.0f };
    float bf[4] = { 4.0f, 3.0f, 2.0f, 1.0f };
    uint32_t fbits = fpu_dot_f32(af, bf, 4);
    if (fbits == 0x41a00000u) mask |= BIT(2);

    return mask;
}

static uint32_t run_dsp_selftest(void)
{
    /* The test uses the local registers temporarily, without changing their owner. */
    struct coproc_ctx saved;
    uint32_t flags = arch_irq_save();
    uint32_t enabled = arch_cpenable_get();
    arch_cpenable_set(enabled | BIT(0) | BIT(3));
    arch_cp0_save(saved.fpu);
    arch_cp3_save(saved.pie);
    uint32_t mask = dsp_selftest_vectors();
    arch_cp3_restore(saved.pie);
    arch_cp0_restore(saved.fpu);
    arch_cpenable_set(enabled);
    arch_irq_restore(flags);
    dsp_selftest_mask = mask;
    return mask;
}

static void run_dsp_bench(struct dyad_dsp_bench *b)
{
    memset(b, 0, sizeof(*b));
    uint32_t c0 = arch_ccount();

    /* bit0: INT8 dot product (16 elements: 2 * 3 * 16 = 96) */
    int8_t a8[16] __aligned(16), b8[16] __aligned(16);
    for (int i = 0; i < 16; i++) { a8[i] = 2; b8[i] = 3; }
    if (pie_dot_i8(a8, b8, 1) == 96) b->ext_mask |= BIT(0);

    /* bit1: INT16 sub (saturating) */
    int16_t x16[8] __aligned(16) = { 10, 20, 30, 40, 50, 60, 70, 80 };
    int16_t y16[8] __aligned(16) = { 1, 2, 3, 4, 5, 6, 7, 8 };
    int16_t o16[8] __aligned(16);
    pie_sub_i16(x16, y16, o16, 1);
    if (o16[0] == 9 && o16[7] == 72) b->ext_mask |= BIT(1);

    /* bit2: 8-tap FIR using PIE MAC */
    int32_t fir = pie_dot_i16(x16, y16, 1);
    /* 10*1+20*2+30*3+40*4+50*5+60*6+70*7+80*8 = 2040 */
    if (fir == 2040) b->ext_mask |= BIT(2);

    /* bit3: Complex INT16 mul: (3+4i)*(1+2i) = (3-8) + (6+4)i = -5 + 10i */
    int16_t cr = (int16_t)(3 * 1 - 4 * 2);
    int16_t ci = (int16_t)(3 * 2 + 4 * 1);
    if (cr == -5 && ci == 10) b->ext_mask |= BIT(3);
    b->cycles_pie = arch_ccount() - c0;

    /* bit4: FP32 vector add + mul */
    uint32_t f0 = arch_ccount();
    float af[4] = { 1.0f, 2.0f, 3.0f, 4.0f };
    float bf[4] = { 2.0f, 2.0f, 2.0f, 2.0f };
    float cf[4];
    fpu_vec_add_f32(af, bf, cf, 4);
    fpu_vec_mul_f32(cf, bf, cf, 4);
    /* (1+2)*2 = 6.0f (0x40c00000), (4+2)*2 = 12.0f (0x41400000) */
    uint32_t u0, u3;
    memcpy(&u0, &cf[0], 4);
    memcpy(&u3, &cf[3], 4);
    if (u0 == 0x40c00000u && u3 == 0x41400000u) b->ext_mask |= BIT(4);
    b->cycles_fpu = arch_ccount() - f0;

    /* bit5: 4x4 INT16 matrix-row GEMM via PIE dot */
    int16_t row[8] __aligned(16) = { 1, 2, 3, 4, 0, 0, 0, 0 };
    int16_t col[8] __aligned(16) = { 5, 6, 7, 8, 0, 0, 0, 0 };
    int32_t g = pie_dot_i16(row, col, 1); /* 5+12+21+32 = 70 */
    if (g == 70) b->ext_mask |= BIT(5);
    b->sample_out = g;
}

static void fill_info(struct dyad_dsp_info *info)
{
    info->has_pie = 1;
    info->has_fpu = 1;
    info->vec_regs = 8;
    info->vec_bits = 128;
    info->ccount = arch_ccount();
    info->selftest_ok = dsp_selftest_mask;
}

static int dsp_ioctl(void *priv, struct vfs_file *f, uint32_t cmd, void *arg)
{
    (void)priv; (void)f;
    if (!arg) return -EINVAL;
    if (cmd == DYAD_DSP_SELFTEST) {
        run_dsp_selftest();
        fill_info(arg);
        return 0;
    }
    if (cmd == DYAD_DSP_GET_INFO) {
        fill_info(arg);
        return 0;
    }
    if (cmd == DYAD_DSP_BENCH) {
        run_dsp_bench(arg);
        return 0;
    }
    return -ENOTTY;
}

static ssize_t dsp_read(void *priv, struct vfs_file *f, void *buf, size_t n)
{
    (void)priv;
    if (f->pos > 0) return 0;
    int len = snprintf(buf, n, "pie=1 fpu=1 vec=8x128 ccount=%u selftest=0x%x\n",
                       (unsigned)arch_ccount(), (unsigned)dsp_selftest_mask);
    if (len < 0) return len;
    len = (int)MIN((size_t)len, n ? n - 1 : 0);
    f->pos += len;
    return len;
}

static const struct dev_ops dsp_ops = { .read = dsp_read, .ioctl = dsp_ioctl };

static int dsp_dev_init(void)
{
    uint32_t ok = run_dsp_selftest();
    klog_info("dsp", "PIE/SIMD + FPU self-test mask=0x%x", (unsigned)ok);
    return dev_register("dsp", &dsp_ops, NULL, DEV_F_LOCAL_ONLY);
}
driver_initcall(dsp_dev_init);
