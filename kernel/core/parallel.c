/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Dual-core SMP parallel compute runtime: multi-slot job pool, safe lifetime,
 * dynamic sibling core dispatch, overflow-checked blocked GEMM, reduction, multimedia. */
#include <dyad/kernel.h>
#include <dyad/parallel.h>
#include <dyad/sync.h>
#ifndef HOST_TEST
#include <dyad/irq.h>
#include <dyad/mm.h>
extern unsigned smp_online_count(void);
extern int gdma_memcpy(void *dst, const void *src, size_t n);
extern void power_auto_unpark_if_needed(void);
extern uint32_t mm_psram_dma_active(void);
#endif

#define PAR_JOB_SLOTS 4
#define PAR_GEMM_TILE 16u

struct par_job {
    uint8_t        in_use;
    uint8_t        target_core;
    uint16_t       _pad;
    uint32_t       gen;
    par_range_fn_t fn;
    void          *ctx;
    uint32_t       begin;
    uint32_t       end;
#ifndef HOST_TEST
    struct work_item work;
    struct completion done;
#endif
};

static struct par_job *g_par_slots = NULL; /* lazy allocation (4 B BSS) */
#ifndef HOST_TEST
static uint32_t g_par_gen = 1;
#endif
static volatile uint8_t g_par_in_worker[CONFIG_MAX_CORES];
static spinlock_t g_par_lock = SPINLOCK_INIT;

int par_select_target_core(int self_core)
{
    if (self_core < 0 || self_core >= CONFIG_MAX_CORES) return 0;
    return (CONFIG_MAX_CORES > 1) ? (self_core ^ 1) : 0;
}

uint32_t par_active_jobs(void)
{
    uint32_t n = 0;
    uint32_t f = spin_lock_irqsave(&g_par_lock);
    if (g_par_slots) {
        for (int i = 0; i < PAR_JOB_SLOTS; i++)
            if (g_par_slots[i].in_use) n++;
    }
    spin_unlock_irqrestore(&g_par_lock, f);
    return n;
}

#ifndef HOST_TEST
static void par_worker_cb(void *arg)
{
    struct par_job *j = arg;
    int self = cpu_id();
    if (self >= 0 && self < CONFIG_MAX_CORES) g_par_in_worker[self] = 1u;
    if (j->fn && j->end > j->begin)
        j->fn(j->begin, j->end, j->ctx);
    if (self >= 0 && self < CONFIG_MAX_CORES) g_par_in_worker[self] = 0u;
    comp_complete_all(&j->done);
}
#endif

uint32_t par_choose_chunk(uint32_t total, uint32_t min_chunk)
{
    if (min_chunk == 0) min_chunk = 32u;
    if (total <= min_chunk) return total;
    return (total + 1u) / 2u;
}

void par_for(uint32_t total, uint32_t min_chunk, par_range_fn_t fn, void *ctx)
{
    if (!fn || total == 0) return;
    if (min_chunk == 0) min_chunk = 32u;
#ifndef HOST_TEST
    extern uint8_t sched_cpu_load(int core);
    int self = cpu_id();
    if (self < 0 || self >= CONFIG_MAX_CORES) self = 0;
    /* Avoid nesting deadlock inside a parallel worker; avoid splitting tiny jobs during PSRAM DMA saturation */
    extern uint32_t power_get_cpu_mhz(void);
    uint32_t two_min = (min_chunk > UINT32_MAX / 2u) ? UINT32_MAX : (min_chunk * 2u);
    uint32_t four_min = (min_chunk > UINT32_MAX / 4u) ? UINT32_MAX : (min_chunk * 4u);
    if (!g_par_in_worker[self] && total >= two_min &&
        !(mm_psram_dma_active() > 0u && total < four_min) &&
        smp_online_count() > 1u && kworker_online_mask() == 3u) {
        if (!g_par_slots) {
            struct par_job *mem = kzalloc(sizeof(*mem) * PAR_JOB_SLOTS, MEM_INTERNAL);
            if (mem) {
                uint32_t lf = spin_lock_irqsave(&g_par_lock);
                if (!g_par_slots) g_par_slots = mem;
                else kfree(mem);
                spin_unlock_irqrestore(&g_par_lock, lf);
            }
        }
        int target = par_select_target_core(self);
        uint32_t mhz = power_get_cpu_mhz();
        /* Shared ESP32-S3 clock domain: both cores share mhz; load differentiates split */
        uint32_t mid = par_compute_split(total, min_chunk,
                                         sched_cpu_load(self), sched_cpu_load(target),
                                         mhz, mhz);
        struct par_job *slot = NULL;
        uint32_t f = spin_lock_irqsave(&g_par_lock);
        for (int i = 0; g_par_slots && i < PAR_JOB_SLOTS; i++) {
            if (!g_par_slots[i].in_use) {
                slot = &g_par_slots[i];
                slot->in_use = 1u;
                slot->target_core = (uint8_t)target;
                slot->gen = g_par_gen++;
                if (g_par_gen == 0) g_par_gen = 1;
                slot->fn = fn;
                slot->ctx = ctx;
                slot->begin = mid;
                slot->end = total;
                comp_reinit(&slot->done);
                break;
            }
        }
        spin_unlock_irqrestore(&g_par_lock, f);

        if (slot) {
            if (target == 1) power_auto_unpark_if_needed();
            if (work_submit_core(target, &slot->work, par_worker_cb, slot, 24u) == 0) {
                fn(0u, mid, ctx);
                /* Guarantee worker has exited before caller stack context goes out of scope */
                if (comp_wait_timeout(&slot->done, 100000) < 0) {
                    int cr = work_cancel_sync(&slot->work, 50000);
                    if (cr == 0) {
                        /* Definitively canceled while queued: execute remainder once locally */
                        fn(mid, total, ctx);
                    } else if (cr < 0) {
                        /* Still executing: wait until truly done before freeing stack ctx */
                        while (comp_wait_timeout(&slot->done, 50000) < 0) { }
                    }
                    /* cr == 1: worker already ran & completed — NEVER re-run */
                }
                while (slot->work.running) arch_cpu_relax();
                f = spin_lock_irqsave(&g_par_lock);
                slot->fn = NULL;
                slot->ctx = NULL;
                slot->in_use = 0u;
                spin_unlock_irqrestore(&g_par_lock, f);
                return;
            }
            /* Submission failed: release reserved slot and fall back to serial */
            f = spin_lock_irqsave(&g_par_lock);
            slot->fn = NULL;
            slot->ctx = NULL;
            slot->in_use = 0u;
            spin_unlock_irqrestore(&g_par_lock, f);
        }
    }
#endif
    fn(0u, total, ctx);
}

struct red_ctx {
    const float *data;
    float sum0;
    float sum1;
};

static void red_chunk(uint32_t b, uint32_t e, void *arg)
{
    struct red_ctx *rc = arg;
    float s = 0.0f;
    for (uint32_t i = b; i < e; i++) s += rc->data[i];
    if (b == 0) rc->sum0 = s;
    else rc->sum1 = s;
}

float par_reduce_sum_f32(const float *data, uint32_t count)
{
    if (!data || count == 0) return 0.0f;
    struct red_ctx rc = { .data = data, .sum0 = 0.0f, .sum1 = 0.0f };
    par_for(count, 64u, red_chunk, &rc);
    return rc.sum0 + rc.sum1;
}

struct gemm_ctx {
    const float *a, *b;
    float *c;
    uint32_t m, n, k;
};

static void gemm_rows(uint32_t r0, uint32_t r1, void *arg)
{
    struct gemm_ctx *g = arg;
    uint32_t n = g->n, k = g->k;
    for (uint32_t i = r0; i < r1; i++) {
        for (uint32_t j = 0; j < n; j++) g->c[i * n + j] = 0.0f;
        for (uint32_t tt = 0; tt < k; tt += PAR_GEMM_TILE) {
            uint32_t tend = (tt + PAR_GEMM_TILE < k) ? (tt + PAR_GEMM_TILE) : k;
            for (uint32_t jj = 0; jj < n; jj += PAR_GEMM_TILE) {
                uint32_t jend = (jj + PAR_GEMM_TILE < n) ? (jj + PAR_GEMM_TILE) : n;
                for (uint32_t t = tt; t < tend; t++) {
                    float a_it = g->a[i * k + t];
                    const float *brow = &g->b[t * n];
                    float *crow = &g->c[i * n];
                    for (uint32_t j = jj; j < jend; j++)
                        crow[j] += a_it * brow[j];
                }
            }
        }
    }
}

static bool mul_overflow_u32(uint32_t a, uint32_t b)
{
    return a != 0 && b > UINT32_MAX / a;
}

void par_gemm_f32(const float *a, const float *b, float *c, uint32_t m, uint32_t n, uint32_t k)
{
    if (!a || !b || !c || !m || !n || !k) return;
    if (mul_overflow_u32(m, n) || mul_overflow_u32(m, k) || mul_overflow_u32(k, n)) return;
    struct gemm_ctx g = { a, b, c, m, n, k };
    par_for(m, 4u, gemm_rows, &g);
}

void par_memcpy_auto(void *dst, const void *src, size_t len)
{
    if (!dst || !src || len == 0) return;
#ifndef HOST_TEST
    if (len >= 512u && (((uintptr_t)dst | (uintptr_t)src) & 3u) == 0) {
        if (gdma_memcpy(dst, src, len) == 0) return;
    }
#endif
    memcpy(dst, src, len);
}

struct mix_ctx {
    int16_t *dst;
    const int16_t *src;
};

static void mix_chunk(uint32_t b, uint32_t e, void *arg)
{
    struct mix_ctx *m = arg;
    for (uint32_t i = b; i < e; i++) {
        int32_t s = (int32_t)m->dst[i] + (int32_t)m->src[i];
        if (s > 32767) s = 32767;
        if (s < -32768) s = -32768;
        m->dst[i] = (int16_t)s;
    }
}

int par_audio_mix_i16(int16_t *dst, const int16_t *src, uint32_t samples)
{
    if (!dst || !src || samples == 0) return -EINVAL;
    struct mix_ctx m = { dst, src };
    par_for(samples, 64u, mix_chunk, &m);
    return (int)samples;
}

struct img_ctx {
    const uint16_t *rgb;
    uint8_t *gray;
};

static void gray_chunk(uint32_t b, uint32_t e, void *arg)
{
    struct img_ctx *im = arg;
    for (uint32_t i = b; i < e; i++) {
        uint16_t px = im->rgb[i];
        uint32_t r = ((px >> 11) & 0x1fu) << 3;
        uint32_t g = ((px >> 5) & 0x3fu) << 2;
        uint32_t bl = (px & 0x1fu) << 3;
        im->gray[i] = (uint8_t)((r * 77u + g * 150u + bl * 29u) >> 8);
    }
}

void par_image_gray_rgb565(const uint16_t *rgb, uint8_t *gray, uint32_t pixels)
{
    if (!rgb || !gray || pixels == 0) return;
    struct img_ctx im = { rgb, gray };
    par_for(pixels, 128u, gray_chunk, &im);
}

struct gemm_i16_ctx {
    const int16_t *a, *b;
    int32_t *c;
    uint32_t m, n, k;
};

static void gemm_i16_rows(uint32_t r0, uint32_t r1, void *arg)
{
    struct gemm_i16_ctx *g = arg;
    extern int64_t simd_dot_i16_wide(const int16_t *a, const int16_t *b, size_t n);
    uint32_t n = g->n, k = g->k;
    int16_t bcol[64] __aligned(16);
    int16_t arow[64] __aligned(16);
    /* Exact 64-bit accumulation per output element across all kb blocks (no intermediate saturation) */
    for (uint32_t j = 0; j < n; j++) {
        for (uint32_t i = r0; i < r1; i++) {
            int64_t acc = 0;
            for (uint32_t kb = 0; kb < k; kb += 64u) {
                uint32_t blk = (k - kb < 64u) ? (k - kb) : 64u;
                for (uint32_t t = 0; t < blk; t++) {
                    arow[t] = g->a[i * k + kb + t];
                    bcol[t] = g->b[(kb + t) * n + j];
                }
                acc += simd_dot_i16_wide(arow, bcol, blk);
            }
            if (acc > (int64_t)INT32_MAX) acc = INT32_MAX;
            if (acc < (int64_t)INT32_MIN) acc = INT32_MIN;
            g->c[i * n + j] = (int32_t)acc;
        }
    }
}

void par_gemm_i16_simd(const int16_t *a, const int16_t *b, int32_t *c, uint32_t m, uint32_t n, uint32_t k)
{
    if (!a || !b || !c || !m || !n || !k) return;
    if (mul_overflow_u32(m, n) || mul_overflow_u32(m, k) || mul_overflow_u32(k, n)) return;
    if (m > SIZE_MAX / sizeof(int32_t) / n) return;
    struct gemm_i16_ctx g = { a, b, c, m, n, k };
    par_for(m, 2u, gemm_i16_rows, &g);
}

uint32_t par_compute_split(uint32_t total, uint32_t min_chunk,
                           uint8_t s_load, uint8_t t_load,
                           uint32_t s_mhz, uint32_t t_mhz)
{
    if (total == 0) return 0u;
    if (min_chunk == 0) min_chunk = 16u;
    if (min_chunk > UINT32_MAX / 2u || total <= min_chunk * 2u) return total;
    uint32_t s_cap = (s_mhz ? s_mhz : 80u) * (uint32_t)(101u - (s_load > 100u ? 100u : s_load));
    uint32_t t_cap = (t_mhz ? t_mhz : 80u) * (uint32_t)(101u - (t_load > 100u ? 100u : t_load));
    uint32_t pct = (s_cap * 100u) / (s_cap + t_cap + 1u);
    if (pct < 20u) pct = 20u;
    if (pct > 80u) pct = 80u;
    uint32_t mid = (uint32_t)(((uint64_t)total * pct) / 100u);
    if (mid < min_chunk) mid = min_chunk;
    if (mid > total - min_chunk) mid = total - min_chunk;
    return mid;
}

struct dag_wave_ctx {
    const struct par_dag_node *nodes;
    const uint8_t *wave;
    volatile int first_err;
};

static void dag_exec_one(const struct par_dag_node *nd, volatile int *err_out)
{
    if (nd->run) {
        int rc = nd->run(0u, nd->total, nd->ctx);
        if (rc < 0) __sync_bool_compare_and_swap(err_out, 0, rc);
    } else if (nd->fn && nd->total > 0) {
        par_for(nd->total, nd->min_chunk ? nd->min_chunk : 32u, nd->fn, nd->ctx);
    }
}

static void dag_wave_chunk(uint32_t b, uint32_t e, void *arg)
{
    struct dag_wave_ctx *wc = arg;
    for (uint32_t i = b; i < e; i++) {
        if (wc->first_err < 0) break;
        dag_exec_one(&wc->nodes[wc->wave[i]], &wc->first_err);
    }
}

int par_dag_run(const struct par_dag_node *nodes, int count)
{
    if (!nodes || count <= 0 || count > PAR_DAG_MAX) return -EINVAL;
    /* Phase 1: FULL pre-execution validation & topological check (zero side effects on invalid/cyclic DAG) */
    bool placed[PAR_DAG_MAX];
    memset(placed, 0, sizeof(placed));
    int n_placed = 0;
    for (int i = 0; i < count; i++) {
        if (nodes[i].dep < -1 || nodes[i].dep >= count || nodes[i].dep == i) return -EINVAL;
        if (nodes[i].has_dep2 &&
            (nodes[i].dep2 < 0 || nodes[i].dep2 >= count || nodes[i].dep2 == i)) return -EINVAL;
    }
    while (n_placed < count) {
        int wave_n = 0;
        for (int i = 0; i < count; i++) {
            if (placed[i]) continue;
            bool d1_ok = (nodes[i].dep < 0) || placed[nodes[i].dep];
            bool d2_ok = (!nodes[i].has_dep2) || placed[nodes[i].dep2];
            if (d1_ok && d2_ok) wave_n++;
        }
        if (wave_n == 0) return -EDEADLK;
        for (int i = 0; i < count; i++) {
            if (placed[i]) continue;
            bool d1_ok = (nodes[i].dep < 0) || placed[nodes[i].dep];
            bool d2_ok = (!nodes[i].has_dep2) || placed[nodes[i].dep2];
            if (d1_ok && d2_ok) { placed[i] = true; n_placed++; }
        }
    }

    /* Phase 2: Wave-parallel execution (independent ready nodes run concurrently via par_for) */
    bool done[PAR_DAG_MAX];
    memset(done, 0, sizeof(done));
    int n_done = 0;
    while (n_done < count) {
        uint8_t wave[PAR_DAG_MAX];
        int wave_n = 0;
        for (int i = 0; i < count; i++) {
            if (done[i]) continue;
            bool d1_ok = (nodes[i].dep < 0) || done[nodes[i].dep];
            bool d2_ok = (!nodes[i].has_dep2) || done[nodes[i].dep2];
            if (d1_ok && d2_ok) wave[wave_n++] = (uint8_t)i;
        }
        if (wave_n == 0) return -EDEADLK;
        struct dag_wave_ctx wc = { .nodes = nodes, .wave = wave, .first_err = 0 };
        if (wave_n > 1)
            par_for((uint32_t)wave_n, 1u, dag_wave_chunk, &wc);
        else
            dag_exec_one(&nodes[wave[0]], &wc.first_err);
        if (wc.first_err < 0) return wc.first_err;
        for (int w = 0; w < wave_n; w++) { done[wave[w]] = true; n_done++; }
    }
    return 0;
}

