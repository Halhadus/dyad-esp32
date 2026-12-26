/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef DYAD_PARALLEL_H
#define DYAD_PARALLEL_H

#include <dyad/kernel.h>

typedef void (*par_range_fn_t)(uint32_t begin, uint32_t end, void *ctx);

uint32_t par_choose_chunk(uint32_t total, uint32_t min_chunk);
int      par_select_target_core(int self_core);
uint32_t par_active_jobs(void);
void     par_for(uint32_t total, uint32_t min_chunk, par_range_fn_t fn, void *ctx);
float    par_reduce_sum_f32(const float *data, uint32_t count);
void     par_gemm_f32(const float *a, const float *b, float *c, uint32_t m, uint32_t n, uint32_t k);
void     par_memcpy_auto(void *dst, const void *src, size_t len);
int      par_audio_mix_i16(int16_t *dst, const int16_t *src, uint32_t samples);
void     par_image_gray_rgb565(const uint16_t *rgb, uint8_t *gray, uint32_t pixels);
void     par_gemm_i16_simd(const int16_t *a, const int16_t *b, int32_t *c, uint32_t m, uint32_t n, uint32_t k);
uint32_t par_compute_split(uint32_t total, uint32_t min_chunk, uint8_t s_load, uint8_t t_load, uint32_t s_mhz, uint32_t t_mhz);

#define PAR_DAG_MAX 8
struct par_dag_node {
    par_range_fn_t fn;
    int          (*run)(uint32_t begin, uint32_t end, void *ctx);
    void          *ctx;
    uint32_t       total;
    uint32_t       min_chunk;
    int8_t         dep;  /* -1 = no dependency */
    int8_t         dep2; /* -1 or 0 = optional second dependency (use has_dep2) */
    uint8_t        has_dep2;
};
int par_dag_run(const struct par_dag_node *nodes, int count);

#endif
