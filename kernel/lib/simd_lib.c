/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <dyad/kernel.h>
#include <dyad/simd.h>

#ifdef __xtensa__
uint32_t perf_read_ccount(void)
{
    uint32_t c;
    __asm__ volatile("rsr.ccount %0" : "=r"(c));
    return c;
}
#else
uint32_t perf_read_ccount(void)
{
    static uint32_t fake_ccount = 0;
    return (fake_ccount += 100u);
}
#endif

void *simd_memcpy(void *dst, const void *src, size_t n)
{
    uint8_t *d = dst;
    const uint8_t *s = src;
    if ((((uintptr_t)d | (uintptr_t)s) & 3u) == 0u) {
        uint32_t *dw = (uint32_t *)d;
        const uint32_t *sw = (const uint32_t *)s;
        while (n >= 16u) {
            dw[0] = sw[0]; dw[1] = sw[1]; dw[2] = sw[2]; dw[3] = sw[3];
            dw += 4; sw += 4; n -= 16u;
        }
        while (n >= 4u) { *dw++ = *sw++; n -= 4u; }
        d = (uint8_t *)dw; s = (const uint8_t *)sw;
    }
    while (n--) *d++ = *s++;
    return dst;
}

void *simd_memmove(void *dst, const void *src, size_t n)
{
    uint8_t *d = dst;
    const uint8_t *s = src;
    if (d == s || n == 0) return dst;
    if (d < s) return simd_memcpy(dst, src, n);
    d += n; s += n;
    while (n >= 4u && ((((uintptr_t)d | (uintptr_t)s) & 3u) == 0u)) {
        d -= 4; s -= 4; n -= 4;
        *(uint32_t *)d = *(const uint32_t *)s;
    }
    while (n--) *--d = *--s;
    return dst;
}

void *simd_memset(void *dst, int c, size_t n)
{
    uint8_t *d = dst;
    uint8_t b = (uint8_t)c;
    uint32_t w = (uint32_t)b * 0x01010101u;
    while (n && ((uintptr_t)d & 3u)) { *d++ = b; n--; }
    uint32_t *dw = (uint32_t *)d;
    while (n >= 16u) { dw[0] = w; dw[1] = w; dw[2] = w; dw[3] = w; dw += 4; n -= 16u; }
    while (n >= 4u) { *dw++ = w; n -= 4u; }
    d = (uint8_t *)dw;
    while (n--) *d++ = b;
    return dst;
}

int simd_memcmp(const void *a, const void *b, size_t n)
{
    const uint8_t *pa = a, *pb = b;
    if ((((uintptr_t)pa | (uintptr_t)pb) & 3u) == 0u) {
        while (n >= 4u && *(const uint32_t *)pa == *(const uint32_t *)pb) {
            pa += 4; pb += 4; n -= 4;
        }
    }
    while (n--) {
        if (*pa != *pb) return (int)*pa - (int)*pb;
        pa++; pb++;
    }
    return 0;
}

void simd_add_i8(const int8_t *a, const int8_t *b, int8_t *out, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        int32_t v = (int32_t)a[i] + (int32_t)b[i];
        if (v > 127) v = 127;
        if (v < -128) v = -128;
        out[i] = (int8_t)v;
    }
}

void simd_add_sat_i16(const int16_t *a, const int16_t *b, int16_t *out, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        int32_t v = (int32_t)a[i] + (int32_t)b[i];
        if (v > 32767) v = 32767;
        if (v < -32768) v = -32768;
        out[i] = (int16_t)v;
    }
}

void simd_sub_sat_i16(const int16_t *a, const int16_t *b, int16_t *out, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        int32_t v = (int32_t)a[i] - (int32_t)b[i];
        if (v > 32767) v = 32767;
        if (v < -32768) v = -32768;
        out[i] = (int16_t)v;
    }
}

void simd_mul_i16(const int16_t *a, const int16_t *b, int16_t *out, size_t n, int shift)
{
    for (size_t i = 0; i < n; i++) {
        int32_t v = ((int32_t)a[i] * (int32_t)b[i]) >> shift;
        if (v > 32767) v = 32767;
        if (v < -32768) v = -32768;
        out[i] = (int16_t)v;
    }
}

#ifndef HOST_TEST
extern int32_t pie_dot_i8(const int8_t *a, const int8_t *b, int n_blocks);
extern int64_t pie_dot_i16_wide(const int16_t *a, const int16_t *b, int n_blocks);
extern void sched_lazy_coproc_trap(int cp);
#endif

static inline int32_t sat_i32(int64_t v)
{
    if (v > (int64_t)INT32_MAX) return INT32_MAX;
    if (v < (int64_t)INT32_MIN) return INT32_MIN;
    return (int32_t)v;
}

int32_t simd_dot_i8(const int8_t *a, const int8_t *b, size_t n)
{
    int64_t acc = 0;
    size_t i = 0;
#ifndef HOST_TEST
    /* Alignment peeling when both pointers share identical offset mod 16 */
    if (n >= 32u && (((uintptr_t)a & 15u) == ((uintptr_t)b & 15u))) {
        while (i < n && (((uintptr_t)(a + i)) & 15u) != 0u) {
            acc += (int64_t)a[i] * (int64_t)b[i];
            i++;
        }
    }
    if (n - i >= 16u && (((uintptr_t)(a + i) | (uintptr_t)(b + i)) & 15u) == 0u) {
        size_t rem_blocks = (n - i) / 16u;
        sched_lazy_coproc_trap(3);
        while (rem_blocks > 0u) {
            /* Chunk so 16*chunks*128^2 stays well within 32-bit signed range */
            size_t chunk = (rem_blocks > 4096u) ? 4096u : rem_blocks;
            acc += (int64_t)pie_dot_i8(a + i, b + i, (int)chunk);
            i += chunk * 16u;
            rem_blocks -= chunk;
        }
    }
#endif
    for (; i < n; i++) acc += (int64_t)a[i] * (int64_t)b[i];
    return sat_i32(acc);
}

int64_t simd_dot_i16_wide(const int16_t *a, const int16_t *b, size_t n)
{
    int64_t acc = 0;
    size_t i = 0;
#ifndef HOST_TEST
    /* Alignment peeling when both pointers share identical offset mod 16 */
    if (n >= 16u && (((uintptr_t)a & 15u) == ((uintptr_t)b & 15u))) {
        while (i < n && (((uintptr_t)(a + i)) & 15u) != 0u) {
            acc += (int64_t)a[i] * (int64_t)b[i];
            i++;
        }
    }
    if (n - i >= 8u && (((uintptr_t)(a + i) | (uintptr_t)(b + i)) & 15u) == 0u) {
        size_t rem_blocks = (n - i) / 8u;
        sched_lazy_coproc_trap(3);
        while (rem_blocks > 0u) {
            /* Max |32 * 8 * 32768^2| = 2.75e11 < 2^39 (5.49e11): ACCX can never overflow */
            size_t chunk = (rem_blocks > 32u) ? 32u : rem_blocks;
            acc += pie_dot_i16_wide(a + i, b + i, (int)chunk);
            i += chunk * 8u;
            rem_blocks -= chunk;
        }
    }
#endif
    for (; i < n; i++) acc += (int64_t)a[i] * (int64_t)b[i];
    return acc;
}

int32_t simd_dot_i16(const int16_t *a, const int16_t *b, size_t n)
{
    return sat_i32(simd_dot_i16_wide(a, b, n));
}

int32_t simd_mac_i16(int32_t acc_in, const int16_t *a, const int16_t *b, size_t n)
{
    return sat_i32((int64_t)acc_in + simd_dot_i16_wide(a, b, n));
}

void simd_gemm_i16(const int16_t *a, const int16_t *b, int32_t *c,
                   size_t m, size_t k, size_t n)
{
    for (size_t i = 0; i < m; i++) {
        for (size_t j = 0; j < n; j++) {
            int32_t sum = 0;
            for (size_t p = 0; p < k; p++) sum += (int32_t)a[i * k + p] * (int32_t)b[p * n + j];
            c[i * n + j] = sum;
        }
    }
}

void simd_gemm_f32(const float *a, const float *b, float *c,
                   size_t m, size_t k, size_t n)
{
    for (size_t i = 0; i < m; i++) {
        for (size_t j = 0; j < n; j++) {
            float sum = 0.0f;
            for (size_t p = 0; p < k; p++) sum += a[i * k + p] * b[p * n + j];
            c[i * n + j] = sum;
        }
    }
}

/* Compact freestanding sin/cos (Bhaskara / Taylor) for FFT without libm */
static float fast_sin(float x)
{
    const float pi = 3.14159265f;
    while (x > pi) x -= 2.0f * pi;
    while (x < -pi) x += 2.0f * pi;
    float x2 = x * x;
    return x * (1.0f - x2 / 6.0f * (1.0f - x2 / 20.0f * (1.0f - x2 / 42.0f)));
}

static float fast_cos(float x)
{
    return fast_sin(x + 1.57079632f);
}

void simd_fft_f32(float *re, float *im, size_t n, bool inverse)
{
    if (n < 2 || (n & (n - 1u)) != 0u) return;
    /* Bit-reversal permutation */
    for (size_t i = 1, j = 0; i < n; i++) {
        size_t bit = n >> 1;
        for (; j & bit; bit >>= 1) j ^= bit;
        j ^= bit;
        if (i < j) {
            float tr = re[i]; re[i] = re[j]; re[j] = tr;
            float ti = im[i]; im[i] = im[j]; im[j] = ti;
        }
    }
    const float pi = 3.14159265f;
    for (size_t len = 2; len <= n; len <<= 1) {
        float ang = (inverse ? 2.0f : -2.0f) * pi / (float)len;
        float wlen_r = fast_cos(ang);
        float wlen_i = fast_sin(ang);
        for (size_t i = 0; i < n; i += len) {
            float wr = 1.0f, wi = 0.0f;
            for (size_t j = 0; j < len / 2; j++) {
                float ur = re[i + j], ui = im[i + j];
                float vr = re[i + j + len / 2] * wr - im[i + j + len / 2] * wi;
                float vi = re[i + j + len / 2] * wi + im[i + j + len / 2] * wr;
                re[i + j] = ur + vr;
                im[i + j] = ui + vi;
                re[i + j + len / 2] = ur - vr;
                im[i + j + len / 2] = ui - vi;
                float nwr = wr * wlen_r - wi * wlen_i;
                wi = wr * wlen_i + wi * wlen_r;
                wr = nwr;
            }
        }
    }
    if (inverse) {
        float inv = 1.0f / (float)n;
        for (size_t i = 0; i < n; i++) { re[i] *= inv; im[i] *= inv; }
    }
}

void simd_fir_i16(const int16_t *in, const int16_t *taps, int16_t *out,
                  size_t len, size_t ntaps)
{
    for (size_t i = 0; i < len; i++) {
        int32_t acc = 0;
        for (size_t k = 0; k < ntaps && k <= i; k++)
            acc += (int32_t)in[i - k] * (int32_t)taps[k];
        int32_t v = acc >> 15;
        if (v > 32767) v = 32767;
        if (v < -32768) v = -32768;
        out[i] = (int16_t)v;
    }
}

void simd_iir_biquad_f32(struct simd_biquad *bq, const float *in, float *out, size_t n)
{
    if (!bq) return;
    for (size_t i = 0; i < n; i++) {
        float x = in[i];
        float y = bq->b0 * x + bq->z1;
        bq->z1 = bq->b1 * x - bq->a1 * y + bq->z2;
        bq->z2 = bq->b2 * x - bq->a2 * y;
        out[i] = y;
    }
}

void simd_conv1d_f32(const float *in, size_t in_len, const float *ker, size_t klen, float *out)
{
    if (in_len < klen) return;
    size_t out_len = in_len - klen + 1u;
    for (size_t i = 0; i < out_len; i++) {
        float s = 0.0f;
        for (size_t k = 0; k < klen; k++) s += in[i + k] * ker[k];
        out[i] = s;
    }
}

void simd_conv2d_u8(const uint8_t *img, size_t w, size_t h,
                    const int8_t *ker, int32_t div, uint8_t *out)
{
    if (div == 0) div = 1;
    for (size_t y = 0; y < h; y++) {
        for (size_t x = 0; x < w; x++) {
            int32_t acc = 0;
            for (int ky = -1; ky <= 1; ky++) {
                int sy = (int)y + ky;
                if (sy < 0 || sy >= (int)h) continue;
                for (int kx = -1; kx <= 1; kx++) {
                    int sx = (int)x + kx;
                    if (sx < 0 || sx >= (int)w) continue;
                    acc += (int32_t)img[(size_t)sy * w + (size_t)sx] *
                           (int32_t)ker[(ky + 1) * 3 + (kx + 1)];
                }
            }
            acc /= div;
            if (acc < 0) acc = 0;
            if (acc > 255) acc = 255;
            out[y * w + x] = (uint8_t)acc;
        }
    }
}

void simd_audio_mix_i16(const int16_t *a, const int16_t *b, int16_t *out,
                        size_t n, int16_t gain_a_q15, int16_t gain_b_q15)
{
    for (size_t i = 0; i < n; i++) {
        int32_t v = ((int32_t)a[i] * gain_a_q15 + (int32_t)b[i] * gain_b_q15) >> 15;
        if (v > 32767) v = 32767;
        if (v < -32768) v = -32768;
        out[i] = (int16_t)v;
    }
}

void simd_img_threshold_u8(const uint8_t *in, uint8_t *out, size_t n, uint8_t thresh)
{
    for (size_t i = 0; i < n; i++) out[i] = in[i] >= thresh ? 255u : 0u;
}

void simd_img_blend_u8(const uint8_t *a, const uint8_t *b, uint8_t *out, size_t n, uint8_t alpha)
{
    uint32_t ia = 255u - alpha;
    for (size_t i = 0; i < n; i++)
        out[i] = (uint8_t)(((uint32_t)a[i] * alpha + (uint32_t)b[i] * ia) / 255u);
}

void simd_img_rgb565_to_gray(const uint16_t *in, uint8_t *out, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        uint16_t p = in[i];
        uint32_t r = ((p >> 11) & 0x1fu) * 255u / 31u;
        uint32_t g = ((p >> 5) & 0x3fu) * 255u / 63u;
        uint32_t b = (p & 0x1fu) * 255u / 31u;
        out[i] = (uint8_t)((r * 77u + g * 150u + b * 29u) >> 8);
    }
}

uint32_t perf_bench_simd(void)
{
    int16_t a[32], b[32];
    for (int i = 0; i < 32; i++) { a[i] = (int16_t)(i + 1); b[i] = (int16_t)(32 - i); }
    uint32_t t0 = perf_read_ccount();
    volatile int32_t s = simd_dot_i16(a, b, 32);
    (void)s;
    return perf_read_ccount() - t0;
}

void *simd_dispatch_memcpy(void *dst, const void *src, size_t n)
{
    if (!dst || !src || n == 0) return dst;
    /* Avoid vector setup overhead for small or unaligned copies */
    if (n < 32u || ((((uintptr_t)dst | (uintptr_t)src) & 3u) != 0))
        return memcpy(dst, src, n);
    return simd_memcpy(dst, src, n);
}

int32_t simd_qdot_i8(const int8_t *a, int8_t zp_a, const int8_t *b, int8_t zp_b, size_t n)
{
    if (!a || !b) return 0;
    int32_t acc = 0;
    for (size_t i = 0; i < n; i++)
        acc += (int32_t)(a[i] - zp_a) * (int32_t)(b[i] - zp_b);
    return acc;
}

void simd_qlinear_i8(const int8_t *in, int8_t zp_in,
                     const int8_t *w, int8_t zp_w, const int32_t *bias,
                     int32_t *out, size_t in_dim, size_t out_dim)
{
    if (!in || !w || !out) return;
    for (size_t o = 0; o < out_dim; o++) {
        int32_t sum = bias ? bias[o] : 0;
        sum += simd_qdot_i8(in, zp_in, w + o * in_dim, zp_w, in_dim);
        out[o] = sum;
    }
}

void simd_img_scale_u8(const uint8_t *src, size_t sw, size_t sh,
                       uint8_t *dst, size_t dw, size_t dh)
{
    if (!src || !dst || !sw || !sh || !dw || !dh) return;
    for (size_t y = 0; y < dh; y++) {
        size_t sy = (y * sh) / dh;
        const uint8_t *srow = src + sy * sw;
        uint8_t *drow = dst + y * dw;
        for (size_t x = 0; x < dw; x++)
            drow[x] = srow[(x * sw) / dw];
    }
}

void simd_add_mode_i16(const int16_t *a, const int16_t *b, int16_t *out, size_t n, enum simd_num_mode mode)
{
    if (!a || !b || !out || n == 0u) return;
    if (mode == SIMD_MODE_SAT) {
        simd_add_sat_i16(a, b, out, n);
        return;
    }
    for (size_t i = 0; i < n; i++)
        out[i] = (int16_t)((uint16_t)a[i] + (uint16_t)b[i]);
}

int64_t simd_dot_strided_i16(const int16_t *a, size_t stride_a, const int16_t *b, size_t stride_b, size_t n)
{
    if (!a || !b || n == 0u) return 0;
    if (stride_a == 1u && stride_b == 1u)
        return simd_dot_i16_wide(a, b, n);
    int64_t acc = 0;
    for (size_t i = 0; i < n; i++)
        acc += (int64_t)a[i * stride_a] * (int64_t)b[i * stride_b];
    return acc;
}

void simd_pack_i16_colmajor(const int16_t *src, size_t rows, size_t cols, int16_t *dst)
{
    if (!src || !dst || !rows || !cols) return;
    for (size_t r = 0; r < rows; r++) {
        for (size_t c = 0; c < cols; c++)
            dst[c * rows + r] = src[r * cols + c];
    }
}

int simd_dot_i16_cancelable(const int16_t *a, const int16_t *b, size_t n,
                            const volatile uint32_t *cancel, size_t chunk, int64_t *out)
{
    if (!a || !b || !out) return -EINVAL;
    if (chunk == 0u) chunk = 256u;
    int64_t acc = 0;
    size_t i = 0u;
    while (i < n) {
        if (cancel && *cancel != 0u) return -ECANCELED;
        size_t take = (n - i < chunk) ? (n - i) : chunk;
        acc += simd_dot_i16_wide(a + i, b + i, take);
        i += take;
    }
    *out = acc;
    return 0;
}
