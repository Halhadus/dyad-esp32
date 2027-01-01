/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef DYAD_DSP_H
#define DYAD_DSP_H

#include <stdint.h>
#include <stddef.h>

static inline uint32_t dyad_ccount(void)
{
#ifdef __xtensa__
    uint32_t c;
    __asm__ volatile("rsr.ccount %0" : "=r"(c) :: "memory");
    return c;
#else
    return 0;
#endif
}

/* Buffers must be 16-byte aligned for Xtensa PIE 128-bit loads/stores. */
static inline void dyad_vec_add_i8(const int8_t *a, const int8_t *b, int8_t *out, size_t n16)
{
#ifdef __xtensa__
    if (!n16) return;
    __asm__ volatile(
        "1:\n"
        "ee.vld.128.ip q0, %0, 16\n"
        "ee.vld.128.ip q1, %1, 16\n"
        "ee.vadds.s8   q2, q0, q1\n"
        "ee.vst.128.ip q2, %2, 16\n"
        "addi %3, %3, -1\n"
        "bnez %3, 1b\n"
        : "+r"(a), "+r"(b), "+r"(out), "+r"(n16)
        : : "memory");
#else
    for (size_t i = 0; i < n16 * 16; i++) {
        int s = (int)a[i] + (int)b[i];
        out[i] = (int8_t)(s > 127 ? 127 : s < -128 ? -128 : s);
    }
#endif
}

static inline void dyad_vec_relu_i8(const int8_t *in, int8_t *out, size_t n)
{
    for (size_t i = 0; i < n; i++) out[i] = in[i] > 0 ? in[i] : 0;
}

static inline int32_t dyad_vec_dot_i16(const int16_t *a, const int16_t *b, size_t n8)
{
#ifdef __xtensa__
    int32_t acc = 0;
    __asm__ volatile("ee.zero.accx" ::: "memory");
    for (size_t i = 0; i < n8; i++) {
        __asm__ volatile(
            "ee.vld.128.ip q0, %0, 16\n"
            "ee.vld.128.ip q1, %1, 16\n"
            "ee.vmulas.s16.accx q0, q1\n"
            : "+r"(a), "+r"(b) : : "memory");
    }
    __asm__ volatile("rur.accx_0 %0" : "=r"(acc) : : "memory");
    return acc;
#else
    int32_t acc = 0;
    for (size_t i = 0; i < n8 * 8; i++) acc += (int32_t)a[i] * (int32_t)b[i];
    return acc;
#endif
}

static inline float dyad_vec_dot_f32(const float *a, const float *b, size_t n)
{
    float acc = 0.0f;
    for (size_t i = 0; i < n; i++) acc += a[i] * b[i];
    return acc;
}

static inline void dyad_vec_gemm_i8(const int8_t *A, const int8_t *B, int32_t *C,
                                    size_t M, size_t K, size_t N)
{
    for (size_t m = 0; m < M; m++) {
        for (size_t n = 0; n < N; n++) {
            int32_t acc = 0;
            for (size_t k = 0; k < K; k++)
                acc += (int32_t)A[m * K + k] * (int32_t)B[k * N + n];
            C[m * N + n] = acc;
        }
    }
}

#endif
