/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef DYAD_SIMD_H
#define DYAD_SIMD_H

#include <dyad/kernel.h>

/* Optimized memory routines (word/vector fast paths) */
void *simd_memcpy(void *dst, const void *src, size_t n);
void *simd_memmove(void *dst, const void *src, size_t n);
void *simd_memset(void *dst, int c, size_t n);
int   simd_memcmp(const void *a, const void *b, size_t n);

/* INT8 / INT16 vector & saturating arithmetic */
void    simd_add_i8(const int8_t *a, const int8_t *b, int8_t *out, size_t n);
void    simd_add_sat_i16(const int16_t *a, const int16_t *b, int16_t *out, size_t n);
void    simd_sub_sat_i16(const int16_t *a, const int16_t *b, int16_t *out, size_t n);
void    simd_mul_i16(const int16_t *a, const int16_t *b, int16_t *out, size_t n, int shift);
int32_t simd_dot_i8(const int8_t *a, const int8_t *b, size_t n);
int32_t simd_dot_i16(const int16_t *a, const int16_t *b, size_t n);
int64_t simd_dot_i16_wide(const int16_t *a, const int16_t *b, size_t n);
int32_t simd_mac_i16(int32_t acc, const int16_t *a, const int16_t *b, size_t n);

/* Matrix multiply (C = A * B, row-major) */
void simd_gemm_i16(const int16_t *a, const int16_t *b, int32_t *c,
                   size_t m, size_t k, size_t n);
void simd_gemm_f32(const float *a, const float *b, float *c,
                   size_t m, size_t k, size_t n);

/* DSP: radix-2 FFT, FIR, IIR biquad, 1D/2D convolution */
void simd_fft_f32(float *re, float *im, size_t n, bool inverse);
void simd_fir_i16(const int16_t *in, const int16_t *taps, int16_t *out,
                  size_t len, size_t ntaps);
struct simd_biquad {
    float b0, b1, b2, a1, a2;
    float z1, z2;
};
void simd_iir_biquad_f32(struct simd_biquad *bq, const float *in, float *out, size_t n);
void simd_conv1d_f32(const float *in, size_t in_len, const float *ker, size_t klen, float *out);
void simd_conv2d_u8(const uint8_t *img, size_t w, size_t h,
                    const int8_t *ker, int32_t div, uint8_t *out);

/* Audio & image helpers */
void simd_audio_mix_i16(const int16_t *a, const int16_t *b, int16_t *out,
                        size_t n, int16_t gain_a_q15, int16_t gain_b_q15);
void simd_img_threshold_u8(const uint8_t *in, uint8_t *out, size_t n, uint8_t thresh);
void simd_img_blend_u8(const uint8_t *a, const uint8_t *b, uint8_t *out, size_t n, uint8_t alpha);
void simd_img_rgb565_to_gray(const uint16_t *in, uint8_t *out, size_t n);
void simd_img_scale_u8(const uint8_t *src, size_t sw, size_t sh,
                       uint8_t *dst, size_t dw, size_t dh);

/* Alignment/size-aware dispatch and INT8 quantized inference helpers */
void   *simd_dispatch_memcpy(void *dst, const void *src, size_t n);
int32_t simd_qdot_i8(const int8_t *a, int8_t zp_a, const int8_t *b, int8_t zp_b, size_t n);
void    simd_qlinear_i8(const int8_t *in, int8_t zp_in,
                        const int8_t *w, int8_t zp_w, const int32_t *bias,
                        int32_t *out, size_t in_dim, size_t out_dim);

/* Numerical mode selection, strided compute, reusable packing, and cancelable chunks */
enum simd_num_mode {
    SIMD_MODE_WRAP = 0,
    SIMD_MODE_SAT  = 1,
    SIMD_MODE_WIDE = 2,
};
void    simd_add_mode_i16(const int16_t *a, const int16_t *b, int16_t *out, size_t n, enum simd_num_mode mode);
int64_t simd_dot_strided_i16(const int16_t *a, size_t stride_a, const int16_t *b, size_t stride_b, size_t n);
void    simd_pack_i16_colmajor(const int16_t *src, size_t rows, size_t cols, int16_t *dst);
int     simd_dot_i16_cancelable(const int16_t *a, const int16_t *b, size_t n,
                                const volatile uint32_t *cancel, size_t chunk, int64_t *out);

/* Performance counter helpers */
uint32_t perf_read_ccount(void);
uint32_t perf_bench_simd(void);

#endif
