/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Comprehensive host-side unit tests for Dyad kernel subsystems. */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <stdbool.h>
#include <math.h>

#include <dyad/kernel.h>
#include <dyad/log.h>
#include <dyad/trace.h>
#include <dyad/mm.h>
#include <dyad/simd.h>
#include <dyad/devmodel.h>
#include <dyad/rgroup.h>
#include <dyad/accel.h>
#include <dyad/block.h>
#include <dyad/ipc.h>
#include <dyad/sync.h>
#include <dyad/gdma.h>
#include <dyad/dev.h>

/* ---- minimal host platform shims ---- */
static ktime_t g_sim_us = 1000;
ktime_t ktime_get_us(void) { return g_sim_us++; }
uint64_t ktime_get_ms(void) { return (uint64_t)(g_sim_us / 1000); }
int cpu_id(void) { return 0; }
unsigned smp_online_count(void) { return 2; }
bool smp_ap_parked(void) { return false; }
uint32_t arch_irq_save(void) { return 0; }
void arch_irq_restore(uint32_t f) { (void)f; }
void arch_cpu_relax(void) { }
uint32_t arch_cas32(volatile uint32_t *p, uint32_t e, uint32_t d) { uint32_t o = *p; if (o == e) *p = d; return o; }
uint32_t arch_xchg32(volatile uint32_t *p, uint32_t v) { uint32_t o = *p; *p = v; return o; }
int uart0_write(const char *s, size_t n) { (void)s; return (int)n; }
int uart0_write_bytes(const char *s, size_t n, bool raw) { (void)s; (void)raw; return (int)n; }
void comp_init(struct completion *c) { c->done = 0; }
void comp_reinit(struct completion *c) { c->done = 0; }
void comp_complete_all(struct completion *c) { c->done = 1; }
int comp_wait_timeout(struct completion *c, ktime_t timeout_us) {
    (void)timeout_us;
    return c->done ? 0 : -ETIMEDOUT;
}
void evf_init(struct event_flags *e, uint32_t init) { e->bits = init; }
void evf_set(struct event_flags *e, uint32_t bits) { e->bits |= bits; }
int evf_wait(struct event_flags *e, uint32_t mask, bool wait_all, bool auto_clear,
             uint32_t *out, ktime_t timeout_us) {
    (void)timeout_us;
    uint32_t v = e->bits;
    bool ok = wait_all ? ((v & mask) == mask) : ((v & mask) != 0);
    if (!ok) return -ETIMEDOUT;
    if (out) *out = v;
    if (auto_clear) e->bits &= ~mask;
    return 0;
}
int usb_cdc_write_bytes(const char *s, size_t n, bool raw) { (void)s; (void)raw; return (int)n; }
bool uart0_is_app_owned(void) { return false; }
bool usb_cdc_is_app_owned(void) { return false; }
bool uart0_is_raw(void) { return false; }
bool usb_cdc_is_raw(void) { return false; }
bool host_channel_is_binary(bool uart) { (void)uart; return false; }
int dev_register(const char *name, const struct dev_ops *ops, void *priv, uint32_t flags) {
    (void)name; (void)ops; (void)priv; (void)flags; return 0;
}
struct thread *current_thread(void) { return NULL; }
void sched_yield(void) { }
void sched_sleep_us(uint64_t us) { g_sim_us += (ktime_t)us; }
void sched_wake_thread(struct thread *t) { (void)t; }
void sched_block_current(struct thread *t) { (void)t; }
void wq_init(struct wait_queue *wq) { (void)wq; }
int wq_wait_timeout(struct wait_queue *wq, ktime_t timeout_us) { (void)wq; (void)timeout_us; return -ETIMEDOUT; }
int wq_wait_interruptible(struct wait_queue *wq, ktime_t timeout_us) { return wq_wait_timeout(wq, timeout_us); }
void wq_wake_one(struct wait_queue *wq) { (void)wq; }
void wq_wake_all(struct wait_queue *wq) { (void)wq; }
void pm_runtime_get(unsigned u) { (void)u; }
void pm_runtime_put(unsigned u) { (void)u; }
int irq_attach_ex(int core, int src, int level, const char *name, void (*h)(void *), void *arg, void (*th)(void *)) {
    (void)core; (void)src; (void)level; (void)name; (void)h; (void)arg; (void)th; return 0;
}
void cache_sync_range(void *addr, size_t len, int flags) { (void)addr; (void)len; (void)flags; }
uint32_t crc32_le(uint32_t crc, const uint8_t *buf, uint32_t len) {
    crc = ~crc;
    for (uint32_t i = 0; i < len; i++) {
        crc ^= buf[i];
        for (int b = 0; b < 8; b++) crc = (crc >> 1) ^ (0xedb88320u & (uint32_t)-(int32_t)(crc & 1u));
    }
    return ~crc;
}

static uint8_t g_int_pool[64 * 1024] __aligned(16);
static uint8_t g_psram_pool[64 * 1024] __aligned(16);

/* ---- 1. Logging & Tracing ---- */
static void test_log_and_trace(void)
{
    klog_clear();
    klog_set_mode(LOG_MODE_DEBUG);
    assert(klog_get_mode() == LOG_MODE_DEBUG);
    klog_set_level(LOG_TRACE);
    assert(klog_get_level() == LOG_TRACE);
    klog_set_subsys_mask(0xffffffffu);
    assert(klog_get_subsys_mask() == 0xffffffffu);

    klog_info("sched", "hello-log-%d", 42);
    klog_trace("dma", "trace-msg");
    char out[512];
    size_t cur = 0;
    size_t got = klog_read(&cur, out, sizeof(out) - 1);
    out[got] = '\0';
    assert(strstr(out, "hello-log-42") != NULL);
    assert(strstr(out, "trace-msg") != NULL);

    /* OFF silences everything including EMERG */
    struct dyad_log_stats st0, st1;
    klog_get_stats(&st0);
    klog_set_level(LOG_OFF);
    klog_emerg("core", "must-drop");
    klog_get_stats(&st1);
    assert(st1.total_logged == st0.total_logged);

    /* Subsystem mask filters out disabled tag */
    klog_set_mode(LOG_MODE_NORMAL);
    klog_set_subsys_enabled("gdma", false);
    klog_get_stats(&st0);
    klog_info("gdma", "dma-muted");
    klog_get_stats(&st1);
    assert(st1.total_logged == st0.total_logged);
    klog_set_subsys_enabled("gdma", true);
    klog_get_stats(&st1);
    assert(st1.total_logged > 0);
    int fl = klog_format_stats(out, sizeof(out));
    assert(fl > 0 && strstr(out, "mode=") != NULL);

    /* Trace ring buffer */
    static char batch[CONFIG_LOG_RING_SIZE + 7u];
    for (size_t i = 0; i < sizeof(batch); i++) batch[i] = (char)i;
    klog_clear();
    klog_rtc_tail_clear();
    klog_write_raw("new", 3);
    assert(klog_read(&cur, out, sizeof(out)) == 3 && !memcmp(out, "new", 3));
    klog_write_raw(batch, CONFIG_LOG_RING_SIZE - 1);
    klog_get_stats(&st1);
    assert(st1.dropped == 2 && st1.ring_bytes == CONFIG_LOG_RING_SIZE);
    klog_write_raw(batch, sizeof(batch));
    klog_get_stats(&st1);
    assert(st1.dropped == 2 + sizeof(batch));
    assert(klog_rtc_tail_read(out, 31) == 31 && !memcmp(out, batch + sizeof(batch) - 31, 31));
    trace_init();
    trace_enable(true);
    trace_clear();
    trace_record_event(TRACE_SCHED_SWITCH, LOG_SUB_SCHED, 1, 2);
    trace_record_event(TRACE_IRQ_ENTER, LOG_SUB_IRQ, 27, 100);
    trace_record_event(TRACE_DMA_START, LOG_SUB_GDMA, 0, 512);
    int tn = trace_format(out, sizeof(out));
    assert(tn > 0 && strstr(out, "events=3") != NULL);
    trace_enable(false);
    trace_record_event(TRACE_SCHED_SWITCH, LOG_SUB_SCHED, 9, 9);
    tn = trace_format(out, sizeof(out));
    assert(strstr(out, "events=3") != NULL);
    printf("[PASS] logging (OFF/EMERG..TRACE, modes, subsys mask, stats) & trace ring\n");
}

/* ---- 2. Advanced Memory Management ---- */
static void test_mm_adv(void)
{
    mm_adv_init();
    mm_zone_set_watermarks(ZONE_INTERNAL, 1024, 4096, 8192);
    struct mm_zone_info zi;
    assert(mm_zone_get_info(ZONE_INTERNAL, &zi) == 0);
    assert(zi.total_bytes >= 32 * 1024);

    assert(mm_reserve(ZONE_INTERNAL, 2048) == 0);
    assert(mm_zone_get_info(ZONE_INTERNAL, &zi) == 0);
    assert(zi.reserved_bytes == 2048);
    mm_unreserve(ZONE_INTERNAL, 2048);

    /* DMA pinning */
    uint8_t dma_buf[64];
    assert(mm_pin_dma(dma_buf, sizeof(dma_buf)) == 0);
    assert(mm_pinned_count() == 1);
    assert(mm_unpin_dma(dma_buf) == 0);
    assert(mm_pinned_count() == 0);

    /* Leak tracker */
    mm_leak_track_enable(true);
    void *p = kmalloc(64, MEM_INTERNAL);
    assert(p != NULL);
    mm_leak_record_alloc(p, 64, 1, 0xBEEF);
    char rep[512];
    assert(mm_leak_report(rep, sizeof(rep)) > 0);
    assert(strstr(rep, "total_tracked=1") != NULL);
    mm_leak_record_free(p);
    kfree(p);
    assert(mm_leak_report(rep, sizeof(rep)) > 0);
    assert(strstr(rep, "total_tracked=0") != NULL);
    mm_leak_track_enable(false);

    /* RLE zpool compression roundtrip */
    uint8_t src[256];
    memset(src, 0x41, 200);
    for (int i = 200; i < 256; i++) src[i] = (uint8_t)i;
    int zid = zpool_store(src, sizeof(src));
    assert(zid >= 0);
    uint8_t dst[256];
    memset(dst, 0, sizeof(dst));
    size_t dlen = 0;
    assert(zpool_load(zid, dst, sizeof(dst), &dlen) == 0);
    assert(dlen == sizeof(src) && memcmp(src, dst, sizeof(src)) == 0);
    uint32_t ze = 0; size_t raw_b = 0, cmp_b = 0;
    zpool_stats(&ze, &raw_b, &cmp_b);
    assert(ze == 1 && cmp_b < raw_b);
    assert(zpool_free(zid) == 0);

    /* Dedup */
    int d1 = mm_dedup_put(src, sizeof(src));
    int d2 = mm_dedup_put(src, sizeof(src));
    assert(d1 >= 0 && d1 == d2);
    uint32_t uniq = 0, refs = 0; size_t saved = 0;
    mm_dedup_stats(&uniq, &refs, &saved);
    assert(uniq == 1 && refs == 2 && saved == sizeof(src));
    mm_dedup_release(d1);
    mm_dedup_release(d2);
    mm_dedup_stats(&uniq, &refs, &saved);
    assert(uniq == 0 && refs == 0);
    assert(mm_reclaim(sizeof(src)) >= 0);
    printf("[PASS] mm_adv (zones, watermarks, reservation, pin, leak, RLE zpool, dedup, reclaim)\n");
}

/* ---- 3. SIMD / DSP library ---- */
static void test_simd_lib(void)
{
    uint8_t a[128], b[128];
    simd_memset(a, 0x5A, sizeof(a));
    simd_memcpy(b, a, sizeof(a));
    assert(simd_memcmp(a, b, sizeof(a)) == 0);
    simd_memmove(b + 8, b, 64);
    assert(b[71] == 0x5A);

    int16_t v1[16], v2[16], vo[16];
    for (int i = 0; i < 16; i++) { v1[i] = 30000; v2[i] = 10000; }
    simd_add_sat_i16(v1, v2, vo, 16);
    assert(vo[0] == 32767);

    int16_t s1[8] = {1, 2, 3, 4, 5, 6, 7, 8};
    int16_t s2[8] = {8, 7, 6, 5, 4, 3, 2, 1};
    assert(simd_dot_i16(s1, s2, 8) == 120);

    int8_t b1[4] = {1, 2, 3, 4}, b2[4] = {2, 3, 4, 5};
    assert(simd_dot_i8(b1, b2, 4) == 40);

    /* GEMM f32 2x2 */
    float ma[4] = {1, 2, 3, 4}, mb[4] = {5, 6, 7, 8}, mc[4] = {0};
    simd_gemm_f32(ma, mb, mc, 2, 2, 2);
    assert(fabsf(mc[0] - 19.f) < 1e-4f && fabsf(mc[3] - 50.f) < 1e-4f);

    /* FFT 8-point impulse -> flat magnitude 1.0 */
    float re[8] = {1, 0, 0, 0, 0, 0, 0, 0}, im[8] = {0};
    simd_fft_f32(re, im, 8, false);
    for (int i = 0; i < 8; i++) assert(fabsf(re[i] - 1.f) < 1e-3f && fabsf(im[i]) < 1e-3f);

    /* FIR i16 */
    int16_t sig[4] = {1000, 0, 0, 0}, h[3] = {16384, 8192, 4096}, y[4] = {0};
    simd_fir_i16(sig, h, y, 4, 3);
    assert(y[0] == 500 && y[1] == 250 && y[2] == 125);

    /* Audio mix clamp */
    int16_t au1[2] = {30000, -30000}, au2[2] = {10000, -10000}, auo[2] = {0};
    simd_audio_mix_i16(au1, au2, auo, 2, 32767, 32767);
    assert(auo[0] == 32767 && auo[1] == -32768);

    /* Alignment/size-aware dispatch memcpy */
    uint8_t dm_src[64], dm_dst[64];
    for (int i = 0; i < 64; i++) dm_src[i] = (uint8_t)(i + 5);
    simd_dispatch_memcpy(dm_dst, dm_src, 13);
    assert(memcmp(dm_dst, dm_src, 13) == 0);
    simd_dispatch_memcpy(dm_dst, dm_src, 64);
    assert(memcmp(dm_dst, dm_src, 64) == 0);

    /* INT8 quantized dot & linear */
    int8_t qa[4] = {10, 20, 30, 40}, qw[8] = {1, 2, 3, 4, -1, -2, -3, -4};
    int32_t qb[2] = {5, -5}, qo[2] = {0};
    assert(simd_qdot_i8(qa, 10, qw, 0, 4) == (0*1 + 10*2 + 20*3 + 30*4));
    simd_qlinear_i8(qa, 10, qw, 0, qb, qo, 4, 2);
    assert(qo[0] == 205 && qo[1] == -205);

    /* Nearest-neighbor image scale */
    uint8_t si[4] = {10, 20, 30, 40}, di[16] = {0};
    simd_img_scale_u8(si, 2, 2, di, 4, 4);
    assert(di[0] == 10 && di[3] == 20 && di[12] == 30 && di[15] == 40);
    printf("[PASS] simd_lib (mem*, dispatch, sat add, dot, qdot/qlinear, GEMM, FFT, FIR, audio mix, scale)\n");
}

static int g_accel_order[4];
static int g_accel_pos = 0;
static int accel_job_fn(void *ctx, bool use_hw) { (void)use_hw; g_accel_order[g_accel_pos++] = (int)(uintptr_t)ctx; return 0; }

/* ---- 4. Device Model, Rgroups, QoS, Accel Scheduler ---- */
static void test_dm_rgroup_accel(void)
{
    dm_init();
    char buf[1024];
    assert(dm_format_devices(buf, sizeof(buf)) > 0);
    assert(strstr(buf, "uart0") != NULL && strstr(buf, "gdma") != NULL);
    assert(dm_format_buses(buf, sizeof(buf)) > 0);

    rgroup_init();
    int cg = rgroup_create("worker");
    int child = rgroup_create("sub");
    assert(cg > 0 && child > 0);
    assert(rgroup_set_parent(child, cg) == 0);
    assert(rgroup_set_parent(cg, child) == -EINVAL); /* cycle rejected */
    struct dyad_rgroup_limits lim = {
        .cpu_weight = 100, .cpu_quota_us = 2000, .mem_limit_bytes = 1024,
        .pid_max = 2, .fd_max = 4, .io_bps_limit = 512, .dma_max_ch = 1,
        .ipc_max_msgs = 2, .storage_limit = 1024, .accel_mask = 0x1u,
        .dev_mask = 0x3u, .cpuset_mask = 0x2u, .power_budget_mw = 250, .rt_budget_us = 500
    };
    assert(rgroup_set_limits(cg, &lim) == 0);
    assert(rgroup_check_mem(child, 512) == true);
    assert(rgroup_check_mem(cg, 2048) == false);
    assert(rgroup_reserve_mem(child, 512));
    assert(!rgroup_reserve_mem(cg, 600));
    assert(rgroup_check_mem(cg, 600) == false);
    assert(rgroup_reserve_mem(child, 512));
    assert(rgroup_move_mem(child, cg, 1024));
    assert(!rgroup_reserve_mem(cg, 1));
    rgroup_charge_mem(cg, -1024);
    assert(rgroup_check_pid(cg) == true);
    assert(rgroup_reserve_pid(child));
    assert(rgroup_reserve_pid(cg));
    assert(!rgroup_reserve_pid(child));
    assert(rgroup_check_pid(cg) == false);
    assert(rgroup_check_fd(cg) == true);
    assert(rgroup_reserve_fds(child, 3));
    assert(!rgroup_reserve_fds(child, 2));
    assert(rgroup_reserve_fds(cg, 1));
    assert(!rgroup_check_fd(cg));
    rgroup_charge_fd(child, -3);
    assert(rgroup_reserve_fds(child, 3));
    assert(rgroup_check_dma(cg, 1) == true && rgroup_check_dma(cg, 2) == false);
    assert(rgroup_check_ipc(cg, 2) == true && rgroup_check_ipc(cg, 3) == false);
    assert(rgroup_check_io(cg, 512) == true && rgroup_check_io(cg, 600) == false);
    assert(rgroup_check_accel(cg, 0) == true && rgroup_check_accel(cg, 1) == false);
    assert(rgroup_check_device(cg, 1) == true && rgroup_check_device(cg, 2) == false);
    assert(rgroup_cpuset(child) == 0x2u);
    assert(rgroup_power_budget_mw(child) == 250u);
    assert(rgroup_rt_budget_us(child) == 500u);
    assert(rgroup_cpu_throttled(cg) == false);
    rgroup_charge_cpu(cg, 2500);
    assert(rgroup_cpu_throttled(cg) == true);
    rgroup_record_stall(cg, 0, 123);
    assert(rgroup_format(buf, sizeof(buf)) > 0 && strstr(buf, "worker") != NULL);

    qos_init();
    struct dyad_qos_policy qp = { .cls = QOS_LATENCY, .cpu_min_pct = 20, .max_latency_us = 1000 };
    assert(qos_set_policy(1, &qp) == 0);
    assert(qos_format(buf, sizeof(buf)) > 0);

    accel_init();
    accel_mark_busy(ACCEL_AES);
    assert(accel_is_busy(ACCEL_AES) == true);
    accel_set_sw_threshold(ACCEL_AES, 64);
    assert(accel_should_use_hw(ACCEL_AES, 32) == false);
    assert(accel_should_use_hw(ACCEL_AES, 128) == true);
    accel_mark_idle(ACCEL_AES);
    assert(accel_is_busy(ACCEL_AES) == false);
    assert(accel_reserve(ACCEL_SHA, 7) == 0);
    assert(accel_reserve(ACCEL_SHA, 8) == -EBUSY);
    accel_release(ACCEL_SHA, 7);

    /* Non-blocking priority queue ordering */
    g_accel_pos = 0;
    assert(accel_submit(ACCEL_AES, 1, 128, accel_job_fn, (void *)(uintptr_t)10, true) >= 0);
    assert(accel_submit(ACCEL_AES, 9, 128, accel_job_fn, (void *)(uintptr_t)90, true) >= 0);
    assert(accel_submit(ACCEL_AES, 5, 128, accel_job_fn, (void *)(uintptr_t)50, true) >= 0);
    assert(accel_step_id(ACCEL_SHA) == 0); /* per-engine isolation */
    assert(accel_step() == 1 && accel_step() == 1 && accel_step() == 1 && accel_step() == 0);
    assert(g_accel_order[0] == 90 && g_accel_order[1] == 50 && g_accel_order[2] == 10);

    /* Dependency graph ordering: child job waits for parent even with higher priority */
    g_accel_pos = 0;
    int parent_j = accel_submit_ex(ACCEL_AES, 1, 128, accel_job_fn, (void *)(uintptr_t)1, true, -1, 0);
    int child_j  = accel_submit_ex(ACCEL_SHA, 9, 128, accel_job_fn, (void *)(uintptr_t)2, true, parent_j, 0);
    assert(parent_j >= 0 && child_j >= 0);
    assert(accel_step_id(ACCEL_SHA) == 0); /* blocked on parent */
    assert(accel_step_id(ACCEL_AES) == 1);
    assert(accel_step_id(ACCEL_SHA) == 1);
    assert(g_accel_order[0] == 1 && g_accel_order[1] == 2);
    assert(accel_wait(parent_j, 1000, NULL) == 0);
    assert(accel_wait(child_j, 1000, NULL) == 0);

    /* cpu_quota_strict flag */
    lim.cpu_quota_strict = 1;
    assert(rgroup_set_limits(cg, &lim) == 0);
    assert(rgroup_cpu_quota_strict(child) == true);
    assert(accel_format(buf, sizeof(buf)) > 0 && strstr(buf, "aes") != NULL);
    printf("[PASS] devmodel, rgroups (13 controllers + hierarchy + strict quota), QoS, parallel dep accel\n");
}

static int accel_fail_fn(void *c, bool hw) { (void)c; (void)hw; return -EIO; }
static int g_ok_ran = 0;
static int accel_ok_flag_fn(void *c, bool hw) { (void)c; (void)hw; g_ok_ran++; return 0; }
static int accel_cancel_running_fn(void *c, bool hw)
{
    (void)hw;
    int job = *(int *)c;
    assert(accel_cancel(job) == 0);
    assert(accel_wait(job, 1, NULL) == -ETIMEDOUT);
    return 0;
}
static int dm_fail_suspend(struct dm_device *d) { (void)d; return -EBUSY; }
static const struct dm_driver dm_ok_drv = { .hw_id = "test-ok", .suspend = NULL, .resume = NULL };
static const struct dm_driver dm_busy_drv = { .hw_id = "test-busy", .suspend = dm_fail_suspend, .resume = NULL };

static void test_hardened_contracts(void)
{
    /* 1. Accel failure propagation under ACCEL_DEP_REQUIRE_OK */
    accel_init();
    g_ok_ran = 0;
    int pj = accel_submit_pol(ACCEL_AES, 1, 128, accel_fail_fn, NULL, true, -1, 0, ACCEL_DEP_REQUIRE_OK, 0);
    uint32_t pseq = accel_job_seq(pj);
    int cj = accel_submit_pol(ACCEL_SHA, 9, 128, accel_ok_flag_fn, NULL, true, pj, pseq, ACCEL_DEP_REQUIRE_OK, 0);
    assert(pj >= 0 && cj >= 0 && pseq != 0);
    assert(accel_step_id(ACCEL_AES) == 1);
    int res = 0;
    assert(accel_wait(pj, 1000, &res) == 0 && res == -EIO);
    /* Parent failed; REQUIRE_OK child must cascade-fail without executing */
    assert(accel_step_id(ACCEL_SHA) == 0);
    assert(accel_wait(cj, 1000, &res) == 0 && res == -EIO && g_ok_ran == 0);

    /* 2. Accel ACCEL_DEP_ANY runs child even after canceled parent */
    g_ok_ran = 0;
    int cp = accel_submit_pol(ACCEL_AES, 1, 128, accel_ok_flag_fn, NULL, true, -1, 0, ACCEL_DEP_REQUIRE_OK, 0);
    uint32_t cseq = accel_job_seq(cp);
    int cc = accel_submit_pol(ACCEL_SHA, 5, 128, accel_ok_flag_fn, NULL, true, cp, cseq, ACCEL_DEP_ANY, 0);
    assert(accel_cancel(cp) == 0);
    assert(accel_step_id(ACCEL_SHA) == 1);
    assert(accel_wait(cp, 1000, &res) == 0 && res == -ECANCELED);
    assert(accel_wait(cc, 1000, &res) == 0 && res == 0 && g_ok_ran == 1);
    int running_job = accel_submit(ACCEL_AES, 1, 128, accel_cancel_running_fn, &running_job, true);
    assert(running_job >= 0 && accel_step_id(ACCEL_AES) == 1);
    assert(accel_wait(running_job, 1000, &res) == 0 && res == -ECANCELED);

    /* 3. Transactional dm_suspend_all rollback */
    dm_init();
    struct dm_device d1 = { .name = "t_ok", .hw_id = "test-ok", .bus = DM_BUS_PLATFORM, .suspend_order = 10 };
    struct dm_device d2 = { .name = "t_busy", .hw_id = "test-busy", .bus = DM_BUS_PLATFORM, .suspend_order = 20 };
    assert(dm_register_driver(&dm_ok_drv) >= 0);
    assert(dm_register_driver(&dm_busy_drv) >= 0);
    assert(dm_register_device(&d1) >= 0);
    assert(dm_register_device(&d2) >= 0);
    assert(dm_probe_all() > 0);
    assert(dm_suspend_all() == -EBUSY);
    struct dm_device *found1 = dm_find_device("t_ok");
    assert(found1 != NULL && found1->state == DM_DEV_READY);

    /* 4. Accel evicted generation history MUST fail closed under ACCEL_DEP_REQUIRE_OK */
    accel_init();
    g_ok_ran = 0;
    int stale_j = accel_submit_pol(ACCEL_AES, 1, 128, accel_ok_flag_fn, NULL, true, 1, 999999u, ACCEL_DEP_REQUIRE_OK, 0);
    assert(stale_j >= 0);
    assert(accel_step_id(ACCEL_AES) == 0); /* cascade failed, did not run */
    assert(accel_wait(stale_j, 1000, &res) == 0 && res == -ENOENT && g_ok_ran == 0);

    /* 5. Accel dual-dependency (accel_submit_pol2) waits for BOTH parents */
    g_ok_ran = 0;
    int dpa = accel_submit_pol(ACCEL_AES, 1, 128, accel_ok_flag_fn, NULL, true, -1, 0, ACCEL_DEP_REQUIRE_OK, 0);
    int dpb = accel_submit_pol(ACCEL_RSA, 1, 128, accel_ok_flag_fn, NULL, true, -1, 0, ACCEL_DEP_REQUIRE_OK, 0);
    int dpc = accel_submit_pol2(ACCEL_SHA, 9, 128, accel_ok_flag_fn, NULL, true,
                                dpa, accel_job_seq(dpa), dpb, accel_job_seq(dpb),
                                ACCEL_DEP_REQUIRE_OK, 0);
    assert(dpa >= 0 && dpb >= 0 && dpc >= 0);
    assert(accel_step_id(ACCEL_SHA) == 0);
    assert(accel_step_id(ACCEL_AES) == 1);
    assert(accel_step_id(ACCEL_SHA) == 0); /* still waiting on RSA */
    assert(accel_step_id(ACCEL_RSA) == 1);
    assert(accel_step_id(ACCEL_SHA) == 1);
    assert(accel_wait(dpa, 1000, NULL) == 0 && accel_wait(dpb, 1000, NULL) == 0 && accel_wait(dpc, 1000, NULL) == 0);
    assert(g_ok_ran == 3);

    /* 6. Accel strict HW-only (allow_sw=false) waits while engine is busy */
    g_ok_ran = 0;
    accel_mark_busy(ACCEL_AES);
    int hwj = accel_submit_pol(ACCEL_AES, 5, 16, accel_ok_flag_fn, NULL, false, -1, 0, ACCEL_DEP_REQUIRE_OK, 1);
    assert(hwj >= 0);
    assert(accel_step_id(ACCEL_AES) == 0); /* must NOT fall back to SW */
    accel_mark_idle(ACCEL_AES);
    assert(accel_step_id(ACCEL_AES) == 1);
    assert(accel_wait(hwj, 1000, &res) == 0 && res == 0 && g_ok_ran == 1);
    struct accel_stats ast;
    accel_get_stats(ACCEL_AES, &ast);
    assert(ast.deadline_misses >= 1);

    /* 7. DMA pin refcount + mm_pin_extend + kfree() deferred-free safety */
    void *pbuf = kmalloc(64, MEM_INTERNAL);
    assert(pbuf != NULL);
    uint32_t def0 = mm_deferred_free_count();
    assert(mm_pin_dma(pbuf, 32) == 0);
    assert(mm_pin_dma(pbuf, 32) == 0); /* refcount = 2 */
    assert(mm_pin_extend(pbuf, 64) == 0);
    assert(mm_is_pinned_range((uint8_t *)pbuf + 48, 8) == true);
    kfree(pbuf); /* MUST be deferred while pinned */
    assert(mm_deferred_free_count() == def0 + 1);
    assert(mm_is_pinned(pbuf) == true);
    assert(mm_unpin_dma(pbuf) == 0); /* refcount = 1, still pinned */
    assert(mm_is_pinned(pbuf) == true);
    assert(mm_unpin_dma(pbuf) == 0); /* refcount = 0, deferred kfree runs */
    assert(mm_is_pinned(pbuf) == false);

    /* 8. Accel token-bucket quota enforcement (selection-time charge + debt admission) & atomic pipeline rollback */
    accel_init();
    g_ok_ran = 0;
    accel_set_quota_kbps(ACCEL_AES, 1); /* 128 B burst cap */
    /* Oversized payload (> 128 B cap) must NOT starve: admitted via capped token debt when bucket is full */
    int qbig = accel_submit(ACCEL_AES, 1, 512, accel_ok_flag_fn, NULL, true);
    assert(qbig >= 0 && accel_step_id(ACCEL_AES) == 1 && g_ok_ran == 1);
    assert(accel_wait(qbig, 1000, NULL) == 0);
    /* Bucket is now in debt: follow-up non-RT job MUST be throttled */
    int qwait = accel_submit(ACCEL_AES, 1, 64, accel_ok_flag_fn, NULL, true);
    assert(qwait >= 0 && accel_step_id(ACCEL_AES) == 0);
    /* RT job with explicit deadline bypasses quota */
    int qrt = accel_submit_pol(ACCEL_AES, 5, 512, accel_ok_flag_fn, NULL, true, -1, 0, ACCEL_DEP_REQUIRE_OK, 9999999);
    assert(qrt >= 0 && accel_step_id(ACCEL_AES) == 1 && g_ok_ran == 2);
    assert(accel_wait(qrt, 1000, NULL) == 0);
    assert(accel_cancel(qwait) == 0 && accel_wait(qwait, 1000, NULL) == 0);
    accel_set_quota_kbps(ACCEL_AES, 0);

    /* Multiple eligible jobs: only the single dispatched job consumes tokens */
    accel_init();
    g_ok_ran = 0;
    accel_set_quota_kbps(ACCEL_AES, 1); /* 128 B burst cap */
    int j_lo = accel_submit(ACCEL_AES, 1, 100, accel_ok_flag_fn, NULL, true);
    int j_hi = accel_submit(ACCEL_AES, 5, 100, accel_ok_flag_fn, NULL, true);
    assert(j_lo >= 0 && j_hi >= 0);
    assert(accel_step_id(ACCEL_AES) == 1 && g_ok_ran == 1); /* j_hi dispatched, j_lo NOT charged */
    assert(accel_wait(j_hi, 1000, NULL) == 0);
    assert(accel_step_id(ACCEL_AES) == 0); /* 28 B left < 100 B needed for j_lo */
    assert(accel_cancel(j_lo) == 0 && accel_wait(j_lo, 1000, NULL) == 0);
    accel_set_quota_kbps(ACCEL_AES, 0);

    accel_init();
    struct accel_stage st8[8];
    for (int i = 0; i < 8; i++) {
        st8[i].id = (enum dyad_accel_id)(i & 1);
        st8[i].prio = 1;
        st8[i].allow_sw = 1;
        st8[i].payload_bytes = 64;
        st8[i].fn = accel_ok_flag_fn;
        st8[i].ctx = NULL;
    }
    int occupy = accel_submit(ACCEL_AES, 1, 64, accel_ok_flag_fn, NULL, true);
    assert(occupy >= 0);
    int last_p = -1;
    assert(accel_pipeline_submit(st8, 8, &last_p) == -ENOSPC); /* only 7 free slots -> atomic reject */
    assert(accel_cancel(occupy) == 0 && accel_wait(occupy, 1000, NULL) == 0);
    assert(accel_pipeline_submit(st8, 3, &last_p) == 3 && last_p >= 0);

    printf("[PASS] accel (fail-closed evicted dep, dual-dep, strict HW, deadline miss, quota, atomic pipeline) + DMA pin + dm rollback\n");
}

/* ---- 5. Block layer + LRU buffer cache + CRC32 + async queue + MBR ---- */
static uint8_t ramdisk[16][512];
static int rd_read(void *priv, uint32_t lba, uint32_t count, void *buf) {
    (void)priv; memcpy(buf, ramdisk[lba], count * 512u); return 0;
}
static int rd_write(void *priv, uint32_t lba, uint32_t count, const void *buf) {
    (void)priv; memcpy(ramdisk[lba], buf, count * 512u); return 0;
}
static const struct blk_ops rd_ops = { .read_blocks = rd_read, .write_blocks = rd_write };

static int g_blk_order[4];
static int g_blk_pos = 0;
static void blk_cb(int rc, void *arg) { assert(rc == 0); g_blk_order[g_blk_pos++] = (int)(uintptr_t)arg; }

static void blk_detached_cb(int rc, void *arg)
{
    assert(rc == -ENODEV);
    (*(int *)arg)++;
}

static void test_block(void)
{
    blk_init();
    blk_set_io_sched(IO_SCHED_DEADLINE);
    int id = blk_register("ram0", 512, 16, &rd_ops, NULL, false);
    assert(id >= 0 && blk_find("ram0") == id);
    uint8_t w[512], r[512];
    for (int i = 0; i < 512; i++) w[i] = (uint8_t)(i ^ 0xA5);
    assert(blk_write(id, 3, 1, w) == 0);
    assert(blk_read(id, 3, 1, r) == 0); /* cache hit */
    assert(memcmp(w, r, 512) == 0);
    assert(blk_sync(id) == 0);
    assert(memcmp(ramdisk[3], w, 512) == 0);
    struct blk_stats bs;
    blk_get_stats(id, &bs);
    assert(bs.cache_hits == 1 && bs.writebacks == 1);
    uint8_t pair[1024];
    memset(w, 0xa7, sizeof(w));
    assert(blk_write(id, 3, 1, w) == 0);
    assert(blk_read(id, 2, 2, pair) == 0);
    assert(memcmp(pair + 512, w, sizeof(w)) == 0);

    /* Async priority queue dispatch */
    blk_set_io_sched(IO_SCHED_PRIO);
    g_blk_pos = 0;
    uint8_t ab[512] = {0};
    assert(blk_submit_async(id, false, 3, 1, ab, 1, blk_cb, (void *)(uintptr_t)1) >= 0);
    assert(blk_submit_async(id, false, 3, 1, ab, 9, blk_cb, (void *)(uintptr_t)9) >= 0);
    assert(blk_queue_depth() == 2);
    assert(blk_run_queue() == 2 && g_blk_order[0] == 9 && g_blk_order[1] == 1);

    /* Adjacent merge MUST reject non-contiguous buffers (memory safety) */
    uint8_t sep[1536] = {0};
    assert(blk_submit_async(id, false, 4, 1, sep, 1, NULL, NULL) >= 0);
    assert(blk_submit_async(id, false, 5, 1, sep + 1024, 1, NULL, NULL) >= 0);
    assert(blk_queue_depth() == 2);
    assert(blk_run_queue() == 2);

    /* Adjacent merge MUST accept strictly contiguous buffers */
    uint8_t mb[1024] = {0};
    assert(blk_submit_async(id, false, 4, 1, mb, 1, NULL, NULL) >= 0);
    assert(blk_submit_async(id, false, 5, 1, mb + 512, 1, NULL, NULL) >= 0);
    assert(blk_queue_depth() == 1);
    assert(blk_run_queue() == 1);

    /* MBR partition table parsing */
    uint8_t mbr[512];
    memset(mbr, 0, sizeof(mbr));
    mbr[510] = 0x55; mbr[511] = 0xaa;
    mbr[446] = 0x80; mbr[450] = 0x83;
    mbr[454] = 2; /* start_lba = 2 */
    mbr[458] = 10; /* num_sectors = 10 */
    assert(blk_write(id, 0, 1, mbr) == 0);
    struct blk_part parts[2];
    assert(blk_probe_mbr(id, parts, 2) == 1);
    assert(parts[0].bootable && parts[0].type == 0x83 && parts[0].start_lba == 2 && parts[0].num_sectors == 10);

    /* Tiered alloc & auto reclaim check */
    void *tp = mm_alloc_tiered(64, false);
    assert(tp != NULL);
    kfree(tp);
    assert(mm_auto_reclaim_check() >= 0);

    /* Automatic sequential read-ahead already prefetched LBA 6 & 7 after reading 4 & 5 */
    assert(blk_read_ahead(id, 6, 2) == 0);
    /* Explicit read-ahead on non-adjacent range prefetches into cache */
    assert(blk_read_ahead(id, 10, 2) == 2);
    assert(blk_read_ahead(id, 10, 2) == 0);

    char txt[256];
    assert(blk_format(txt, sizeof(txt)) > 0 && strstr(txt, "ram0") != NULL);

    int detached = 0;
    assert(blk_submit_async(id, false, 0, 1, r, 1, blk_detached_cb, &detached) >= 0);
    assert(blk_unregister(id) == 0);
    assert(blk_register("ram1", 512, 16, &rd_ops, NULL, false) == id);
    assert(blk_run_queue() == 1 && detached == 1);
    printf("[PASS] block layer (cache, CRC32, sync, async prio queue, merge, read-ahead, MBR, tiered MM)\n");
}

/* ---- 6. IPC (mq, sendv, shm, evch, mbox, ring) ---- */
static void test_ipc(void)
{
    ipc_init();
    uint8_t backing[64];
    struct ipc_ring rg;
    ipc_ring_init(&rg, backing, sizeof(backing));
    assert(ipc_ring_write(&rg, "abcdef", 6) == 6);
    assert(ipc_ring_avail(&rg) == 6 && ipc_ring_space(&rg) == 58);
    char tmp[16] = {0};
    assert(ipc_ring_read(&rg, tmp, 4) == 4 && strcmp(tmp, "abcd") == 0);

    ipc_ring_init(&rg, backing, 7);
    assert(ipc_ring_write(&rg, "abcdef", 6) == 6 && ipc_ring_read(&rg, tmp, 4) == 4);
    assert(ipc_ring_write(&rg, "ghijkl", 6) == 5 && !ipc_ring_space(&rg));
    assert(ipc_ring_read(&rg, tmp, sizeof(tmp)) == 7 && !memcmp(tmp, "efghijk", 7));
    assert(ipc_ring_space(&rg) == 7 && !ipc_ring_avail(&rg));
    int mq = ipc_mq_open("cmdq", 4);
    assert(mq >= 0);
    assert(ipc_mq_send(mq, "lo", 2, 1, -1) == 2);
    assert(ipc_mq_send(mq, "hi", 2, 10, -1) == 2);
    uint8_t prio = 0;
    assert(ipc_mq_recv(mq, tmp, sizeof(tmp), &prio, -1) == 2);
    assert(prio == 10 && memcmp(tmp, "hi", 2) == 0);
    struct ipc_iovec iov[2] = { { "xy", 2 }, { "zw", 2 } };
    assert(ipc_mq_sendv(mq, iov, 2, 5, -1) == 4);
    assert(ipc_mq_recv(mq, tmp, sizeof(tmp), &prio, -1) == 4 && memcmp(tmp, "xyzw", 4) == 0);
    assert(ipc_mq_send(mq, "old", 3, 1, -1) == 3);
    assert(ipc_mq_recv(mq, tmp, sizeof(tmp), &prio, -1) == 2 && !memcmp(tmp, "lo", 2));
    assert(ipc_mq_send(mq, "new", 3, 1, -1) == 3);
    assert(ipc_mq_recv(mq, tmp, sizeof(tmp), &prio, -1) == 3 && !memcmp(tmp, "old", 3));
    assert(ipc_mq_recv(mq, tmp, sizeof(tmp), &prio, -1) == 3 && !memcmp(tmp, "new", 3));
    assert(ipc_mq_open("cmdq", 2) == mq);
    assert(ipc_mq_close(mq) == 0);

    int shm = ipc_shm_create("shared0", 128, MEM_INTERNAL);
    assert(shm >= 0);
    size_t sz = 0;
    void *ptr = ipc_shm_attach(shm, &sz);
    assert(ptr && sz == 128);
    assert(ipc_shm_detach(shm) == 0);
    assert(ipc_shm_unlink("shared0") == 0);

    int ev = ipc_evch_create("ev0");
    assert(ev >= 0 && ipc_evch_post(ev, 0x5u) == 0);
    uint32_t bits = 0;
    assert(ipc_evch_wait(ev, 0x4u, &bits, -1) == 0 && (bits & 0x4u));
    assert(ipc_evch_destroy(ev) == 0);

    int mb = ipc_mbox_create("mb0", 4);
    assert(mb >= 0 && ipc_mbox_send(mb, 0x1234, 99, -1) == 0);
    uintptr_t tok = 0; uint32_t meta = 0;
    assert(ipc_mbox_recv(mb, &tok, &meta, -1) == 0 && tok == 0x1234 && meta == 99);
    assert(ipc_mbox_destroy(mb) == 0);
    printf("[PASS] IPC (ring, priority mq, sendv, shm, evch, mailbox)\n");
}

int main(void)
{
    heap_init();
    heap_add_region(g_int_pool, sizeof(g_int_pool), MEM_INTERNAL | MEM_KERNEL);
    heap_add_region(g_psram_pool, sizeof(g_psram_pool), MEM_PSRAM);
    slab_init();
    void *slots[33];
    for (unsigned i = 0; i < 33; i++) {
        slots[i] = slab_alloc(32, MEM_INTERNAL);
        assert(slots[i] && slab_alloc_size(slots[i]) == (i < 32 ? 32u : 64u));
    }
    assert(slab_free(slots[31]) == 0 && slab_free(slots[31]) == -EALREADY);
    assert(slab_alloc(32, MEM_INTERNAL) == slots[31]);
    for (unsigned i = 0; i < 33; i++) assert(slab_free(slots[i]) == 0);
    test_log_and_trace();
    test_mm_adv();
    test_simd_lib();
    test_dm_rgroup_accel();
    test_hardened_contracts();
    test_block();
    test_ipc();
    printf("[PASS] all Dyad kernel unit tests passed\n");
    return 0;
}
