/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <dyad/kernel.h>
#include <dyad/gpio.h>
#include <dyad/cap_core.h>
#include <dyad/bus_proto.h>
#include <dyad/mm.h>
#ifndef HOST_TEST
#include <dyad/sync.h>
#endif

#define FEAT_EXT_MAX 8u
static struct dyad_feat_ext *g_feat_exts = NULL; /* lazy (4 B BSS) */

int feat_ext_register(const struct dyad_feat_ext *ext)
{
    if (!ext || ext->ext_id == 0u) return -EINVAL;
    if (!g_feat_exts) {
        g_feat_exts = kzalloc(sizeof(*g_feat_exts) * FEAT_EXT_MAX, MEM_KERNEL);
        if (!g_feat_exts) return -ENOMEM;
    }
    for (uint32_t i = 0; i < FEAT_EXT_MAX; i++) {
        if (g_feat_exts[i].ext_id == 0u || g_feat_exts[i].ext_id == ext->ext_id) {
            g_feat_exts[i] = *ext;
            return 0;
        }
    }
    return -ENOSPC;
}

int feat_ext_query(uint32_t ext_id, uint32_t req_ver, struct dyad_feat_ext *out)
{
    if (!out || !g_feat_exts) return -ENOENT;
    for (uint32_t i = 0; i < FEAT_EXT_MAX; i++) {
        if (g_feat_exts[i].ext_id == ext_id) {
            if (req_ver && g_feat_exts[i].abi_ver < req_ver) return -EOPNOTSUPP;
            *out = g_feat_exts[i];
            return 0;
        }
    }
    return -ENOENT;
}

/* ---- §2 CPU, SMP & Execution ---- */
int sched_contract_validate(const struct dyad_sched_contract *c)
{
    if (!c) return -EINVAL;
    if (c->period_us && c->budget_us > c->period_us) return -EINVAL;
    if (c->min_cap_x1000 > 1000u) return -EINVAL;
    if (c->overrun_pol > OVR_SUSPEND) return -EINVAL;
    if (c->preferred_core >= CONFIG_MAX_CORES) return -EINVAL;
    return 0;
}

uint64_t sched_next_periodic_release(uint64_t now_us, uint64_t base_us, uint32_t period_us, uint32_t phase_us)
{
    if (!period_us) return now_us;
    uint64_t origin = base_us + phase_us;
    if (now_us <= origin) return origin;
    uint64_t elapsed = now_us - origin;
    uint64_t k = (elapsed + period_us - 1u) / period_us;
    return origin + k * period_us;
}

int sched_budget_consume(struct dyad_cpu_res_state *st, uint32_t wall_us, uint32_t cur_mhz)
{
    if (!st) return -EINVAL;
    st->wall_exec_us += wall_us;
    st->norm_exec_us += ((uint64_t)wall_us * (cur_mhz ? cur_mhz : 80u)) / 240ull;
    if (st->rem_budget_us >= wall_us) {
        st->rem_budget_us -= wall_us;
        return 0;
    }
    st->rem_budget_us = 0u;
    if (st->overrun_cnt < 255u) st->overrun_cnt++;
    return -EOVERFLOW;
}

int sched_budget_replenish(struct dyad_cpu_res_state *st, uint32_t budget_us, uint64_t next_us)
{
    if (!st) return -EINVAL;
    st->rem_budget_us = budget_us;
    st->next_release_us = next_us;
    return 0;
}

int sched_res_migrate_core(struct dyad_cpu_res_state *st, uint8_t new_core)
{
    if (!st || new_core >= CONFIG_MAX_CORES) return -EINVAL;
    st->core = new_core;
    return 0;
}

int sched_gang_arrive(struct dyad_gang_plan *g, uint8_t core, uint64_t now_us)
{
    if (!g || core >= 2u) return -EINVAL;
    if (g->release_ts_us && g->max_skew_us && now_us > g->release_ts_us + g->max_skew_us)
        return -ETIMEDOUT;
    uint32_t mask = __sync_or_and_fetch(&g->arrived_mask, 1u << core);
    return (mask == 3u) ? 1 : 0;
}

uint32_t sched_migration_cost(uint8_t same_core, uint32_t working_set_bytes, uint8_t psram_backed)
{
    if (same_core) return 0u;
    uint32_t base = psram_backed ? 120u : 40u;
    return base + (working_set_bytes / 256u);
}

uint8_t sched_place_workload(uint8_t is_mem_bound, uint8_t is_compute_bound, uint8_t load0, uint8_t load1, uint8_t iso_mask)
{
    if (iso_mask == 1u) return 1u;
    if (iso_mask == 2u) return 0u;
    if (is_mem_bound && !is_compute_bound) return load0 <= load1 ? 0u : 1u;
    if (is_compute_bound) return load1 <= load0 ? 1u : 0u;
    return load0 <= load1 ? 0u : 1u;
}

int sched_adaptive_spin_limit(uint32_t est_wait_us, uint8_t online_cores)
{
    if (online_cores <= 1u || est_wait_us > 50u) return 0; /* sleep immediately */
    if (est_wait_us <= 5u) return 64;
    return 16;
}

int sched_xcore_enqueue(struct dyad_xcore_msg *ring, uint32_t cap, uint32_t *head, uint32_t tail, const struct dyad_xcore_msg *m)
{
    if (!ring || !head || !m || cap < 2u) return -EINVAL;
    uint32_t next = (*head + 1u) % cap;
    if (next == tail) return -ENOSPC;
    ring[*head] = *m;
    __sync_synchronize();
    *head = next;
    return 0;
}

int sched_xcore_dequeue(const struct dyad_xcore_msg *ring, uint32_t cap, uint32_t head, uint32_t *tail, struct dyad_xcore_msg *out)
{
    if (!ring || !tail || !out || cap < 2u) return -EINVAL;
    if (head == *tail) return -EAGAIN;
    *out = ring[*tail];
    __sync_synchronize();
    *tail = (*tail + 1u) % cap;
    return 0;
}

void sched_stall_add(struct dyad_cpu_res_state *st, uint32_t mem_us, uint32_t irq_us, uint32_t sync_us)
{
    if (!st) return;
    st->mem_stall_us += mem_us;
    st->irq_stall_us += irq_us;
    st->sync_stall_us += sync_us;
}

int sched_compose_policy(const struct dyad_sched_contract *c, uint8_t cur_load, uint32_t *out_mhz_floor)
{
    if (sched_contract_validate(c) < 0 || !out_mhz_floor) return -EINVAL;
    uint32_t mhz = 80u;
    if (c->min_cap_x1000 >= 700u || cur_load >= 70u || (c->max_latency_us && c->max_latency_us <= 500u))
        mhz = 240u;
    else if (c->min_cap_x1000 >= 400u || cur_load >= 35u)
        mhz = 160u;
    *out_mhz_floor = mhz;
    return 0;
}

/* ---- §3 Compute Backend, Job ABI & Graph ---- */
int compute_select_backend(const struct dyad_compute_job *j, const struct dyad_compute_cal *cal, enum dyad_compute_backend *out)
{
    if (!j || !out) return -EINVAL;
    if (j->backend != CB_AUTO) { *out = (enum dyad_compute_backend)j->backend; return 0; }
    uint32_t sc = (cal && cal->simd_crossover_bytes) ? cal->simd_crossover_bytes : 64u;
    uint32_t dc = (cal && cal->dma_crossover_bytes) ? cal->dma_crossover_bytes : 512u;
    if (j->len >= dc && (j->flags & CB_F_ZERO_COPY)) *out = CB_DMA;
    else if (j->len >= sc) *out = CB_PIE;
    else *out = CB_CPU;
    return 0;
}

int compute_batch_validate(const struct dyad_compute_job *jobs, uint32_t count, size_t avail_scratch, size_t *need_scratch_out)
{
    if (!jobs || count == 0u) return -EINVAL;
    size_t need = 0u;
    for (uint32_t i = 0; i < count; i++) {
        if (jobs[i].dep_idx >= (int8_t)i || jobs[i].dep_idx < -1) return -EDEADLK;
        if (need > SIZE_MAX - jobs[i].scratch_bytes) return -EOVERFLOW;
        need += jobs[i].scratch_bytes;
    }
    if (need_scratch_out) *need_scratch_out = need;
    return (need <= avail_scratch) ? 0 : -ENOMEM;
}

void compute_cal_update(struct dyad_compute_cal *cal, uint32_t size, uint32_t cpu_cyc, uint32_t pie_cyc, uint32_t dma_cyc)
{
    if (!cal) return;
    cal->last_cpu_cyc = cpu_cyc;
    cal->last_pie_cyc = pie_cyc;
    cal->last_dma_cyc = dma_cyc;
    if (pie_cyc && pie_cyc < cpu_cyc && (!cal->simd_crossover_bytes || size < cal->simd_crossover_bytes))
        cal->simd_crossover_bytes = size;
    if (dma_cyc && dma_cyc < pie_cyc && (!cal->dma_crossover_bytes || size < cal->dma_crossover_bytes))
        cal->dma_crossover_bytes = size;
}

int compute_graph_critical_path(const struct dyad_compute_job *jobs, const uint32_t *est_us, uint32_t count, uint8_t *order_out)
{
    if (!jobs || !est_us || !order_out || count == 0u || count > 16u) return -EINVAL;
    uint32_t score[16];
    uint8_t used[16];
    memset(used, 0, sizeof(used));
    for (int i = (int)count - 1; i >= 0; i--) {
        score[i] = est_us[i] + (uint32_t)jobs[i].critical_prio * 100u;
        for (uint32_t j = (uint32_t)i + 1u; j < count; j++) {
            if (jobs[j].dep_idx == i && est_us[i] + score[j] > score[i])
                score[i] = est_us[i] + score[j];
        }
    }
    for (uint32_t step = 0; step < count; step++) {
        int best = -1;
        for (uint32_t i = 0; i < count; i++) {
            if (used[i]) continue;
            if (jobs[i].dep_idx >= 0 && !used[(uint32_t)jobs[i].dep_idx]) continue;
            if (best < 0 || score[i] > score[best]) best = (int)i;
        }
        if (best < 0) return -EDEADLK;
        used[best] = 1u;
        order_out[step] = (uint8_t)best;
    }
    return 0;
}

/* ---- §4 Memory Hierarchy Policies ---- */
int mm_negotiate_alloc(const struct dyad_mm_req *req, size_t *alloc_len_out, size_t *align_out, uint32_t *flags_out)
{
    if (!req || !req->size || !alloc_len_out || !align_out || !flags_out) return -EINVAL;
    size_t align = req->align ? req->align : 4u;
    if (req->cache_iso && align < 32u) align = 32u;
    if ((req->req_caps & MM_CAP_PIE_ALIGN) && align < 16u) align = 16u;
    size_t len = req->cache_iso ? ALIGN_UP(req->size, 32u) : req->size;
    uint32_t fl = MEM_KERNEL;
    if (req->req_caps & (MM_CAP_CACHE_DIS_SAFE | MM_CAP_EXEC)) {
        if (req->strict_zone && req->pref_zone == MEM_PSRAM) return -EINVAL;
        fl |= MEM_INTERNAL;
        if (req->req_caps & MM_CAP_EXEC) fl |= MEM_IRAM;
    } else if (req->req_caps & MM_CAP_RTC_RETAIN) {
        fl |= MEM_RTC;
    } else if (req->pref_zone == MEM_PSRAM) {
        fl |= MEM_PSRAM;
    } else {
        fl |= MEM_INTERNAL;
    }
    if (req->req_caps & MM_CAP_DMA_EXT) fl |= MEM_DMA;
    *alloc_len_out = len;
    *align_out = align;
    *flags_out = fl;
    return 0;
}

bool mm_crosses_boundary(uintptr_t addr, size_t len, uint32_t boundary)
{
    if (!boundary || !len) return false;
    uint32_t mask = boundary - 1u;
    return ((addr & ~((uintptr_t)mask)) != ((addr + len - 1u) & ~((uintptr_t)mask)));
}

int mm_reg_add(struct dyad_mem_reg *tbl, uint32_t cap, uintptr_t base, size_t len, bool ro, uint32_t *gen_out)
{
    if (!tbl || !base || !len) return -EINVAL;
    for (uint32_t i = 0; i < cap; i++) {
        if (!tbl[i].used) {
            uint32_t g = tbl[i].gen + 1u;
            if (!g) g = 1u;
            tbl[i].base = base; tbl[i].len = len; tbl[i].gen = g;
            tbl[i].inflight = 0u; tbl[i].used = 1u; tbl[i].read_only = ro ? 1u : 0u; tbl[i].revoking = 0u;
            if (gen_out) *gen_out = g;
            return (int)i;
        }
    }
    return -ENOSPC;
}

int mm_reg_revoke(struct dyad_mem_reg *tbl, uint32_t cap, uint32_t idx, uint32_t gen)
{
    if (!tbl || idx >= cap || !tbl[idx].used || tbl[idx].gen != gen) return -ENOENT;
    tbl[idx].revoking = 1u;
    if (tbl[idx].inflight > 0u) return -EBUSY;
    tbl[idx].used = 0u; tbl[idx].base = 0u; tbl[idx].len = 0u;
    return 0;
}

int mm_mig_chunk(uint8_t *dst, const uint8_t *src, size_t total, size_t *offset_io, size_t chunk)
{
    if (!dst || !src || !offset_io || !chunk) return -EINVAL;
    if (*offset_io >= total) return 0;
    size_t rem = total - *offset_io;
    size_t take = rem < chunk ? rem : chunk;
    memcpy(dst + *offset_io, src + *offset_io, take);
    *offset_io += take;
    return (*offset_io >= total) ? 1 : 0;
}

int mm_rtc_layout_check(const struct dyad_rtc_slot *slots, uint32_t count, uint32_t rtc_cap)
{
    if (!slots) return -EINVAL;
    for (uint32_t i = 0; i < count; i++) {
        if (slots[i].offset > rtc_cap || slots[i].len > rtc_cap - slots[i].offset) return -ERANGE;
        for (uint32_t j = i + 1u; j < count; j++) {
            uint32_t a0 = slots[i].offset, a1 = a0 + slots[i].len;
            uint32_t b0 = slots[j].offset, b1 = b0 + slots[j].len;
            if (a0 < b1 && b0 < a1) return -EBUSY; /* overlap */
        }
    }
    return 0;
}

uint32_t mm_rtc_slot_crc(const void *data, size_t len)
{
    const uint8_t *p = data;
    uint32_t crc = 0xffffffffu;
    for (size_t i = 0; i < len; i++) {
        crc ^= p[i];
        for (int b = 0; b < 8; b++)
            crc = (crc >> 1) ^ (0xedb88320u & (uint32_t)-(int32_t)(crc & 1u));
    }
    return ~crc;
}

void mm_sync_exec_cache(const void *addr, size_t len)
{
    (void)addr; (void)len;
    __sync_synchronize();
#ifndef HOST_TEST
    __asm__ volatile("isync");
#endif
}

/* ---- §35 Xtensa Protection & Exception ABI ---- */
int pms_region_validate(const struct dyad_pms_region *r, const struct dyad_pms_region *existing, uint32_t n)
{
    if (!r || r->size == 0u || (r->base & 3u) || (r->size & 3u)) return -EINVAL;
    uintptr_t r1 = r->base + r->size;
    if (r1 < r->base) return -EOVERFLOW;
    for (uint32_t i = 0; existing && i < n; i++) {
        if (!existing[i].active) continue;
        uintptr_t e0 = existing[i].base, e1 = e0 + existing[i].size;
        if (r->base < e1 && e0 < r1) return -EBUSY;
    }
    return 0;
}

int uaccess_validate_nested(uintptr_t outer, size_t outer_len, uintptr_t inner, size_t inner_len)
{
    if (!uaccess_range_ok(outer, outer_len) || !uaccess_range_ok(inner, inner_len)) return -EFAULT;
    return 0;
}

int dma_check_registered_range(const struct dyad_mem_reg *r, uintptr_t addr, size_t len)
{
    if (!r || !r->used || r->revoking || !len) return -ENOENT;
    if (addr < r->base || len > r->len || (addr - r->base) > r->len - len) return -ERANGE;
    return 0;
}

void exc_classify(uint32_t exccause, uint32_t vaddr, uint32_t epc, uint32_t tid, struct dyad_exc_info *out)
{
    if (!out) return;
    memset(out, 0, sizeof(*out));
    out->cause = exccause; out->vaddr = vaddr; out->epc = epc; out->tid = tid;
    if (exccause == 0u)      { out->fault_class = 2u; out->recoverable = 0u; }
    else if (exccause == 9u) { out->fault_class = 1u; out->recoverable = 1u; }
    else if (exccause == 28u || exccause == 29u) { out->fault_class = 4u; out->recoverable = 1u; }
    else                     { out->fault_class = 0u; out->recoverable = 0u; }
}

int reg_rule_check_write(const struct dyad_reg_access_rule *rule, uint32_t offset, uint32_t val, uint32_t *masked_out)
{
    if (!rule || offset >= rule->size || (offset & 3u)) return -EACCES;
    if (val & ~rule->write_mask) return -EPERM;
    if (masked_out) *masked_out = val & rule->write_mask;
    return 0;
}

uint32_t reg_atomic_rmw(volatile uint32_t *reg, uint32_t mask, uint32_t val)
{
    if (!reg) return 0u;
#ifndef HOST_TEST
    static spinlock_t rmw_lock = SPINLOCK_INIT;
    uint32_t fl = spin_lock_irqsave(&rmw_lock);
#endif
    uint32_t old = *reg;
    uint32_t next = (old & ~mask) | (val & mask);
    *reg = next;
    __sync_synchronize();
#ifndef HOST_TEST
    spin_unlock_irqrestore(&rmw_lock, fl);
#endif
    return old;
}

/* ---- §41 Board Support ---- */
int board_get_desc(struct dyad_board_desc *out)
{
    if (!out) return -EINVAL;
    memset(out, 0, sizeof(*out));
    out->abi_ver = DYAD_HW_ABI_VERSION;
    out->variant_id = 0x53464834u; /* S3FH4R2 */
    out->resv_pin_lo = ~gpio_user_mask_lo();
    out->resv_pin_hi = ~S3FH4R2_USER_MASK_HI;
    out->sdmmc_pins_mask = 0x00007fc0u;
    out->usb_has_otg = 1u;
    out->usb_has_host_vbus = 0u;
    out->has_psram = 1u;
    out->adc_gain_mv = 3300;
    out->adc_offset_mv = 0;
    out->ext_pwr_delay_ms = 10u;
    out->ext_rst_pulse_us = 100u;
    return 0;
}

int board_check_pin_conflict(const struct dyad_board_desc *b, uint8_t pin)
{
    if (!b || pin > 48u) return -EINVAL;
    uint32_t bit = pin < 32u ? (b->resv_pin_lo & (1u << pin)) : (b->resv_pin_hi & (1u << (pin - 32u)));
    return bit ? -EBUSY : 0;
}

/* ---- §43 Footprint & Build Config ---- */
void cfg_get_default_build(struct dyad_build_cfg *out)
{
    if (!out) return;
    out->driver_mask = 0xffffffffu;
    out->feature_mask = 0x3ffu;
    out->max_procs = 16u;
    out->max_threads = 32u;
    out->max_fds = 32u;
    out->max_dma_reqs = 8u;
    out->sram_reserve_bytes = 4096u;
    out->ts_width_bits = 64u;
    out->compact_events = 0u;
}

int cfg_get_footprint(uint16_t hw_id, struct dyad_subsys_footprint *out)
{
    if (!out) return -EINVAL;
    struct dyad_hw_cost hc;
    int r = hwcap_cost_estimate(hw_id, &hc);
    if (r < 0) return r;
    memset(out, 0, sizeof(*out));
    out->hw_id = hw_id;
    out->queue_depth = 8u;
    out->static_bss = 0u;
    out->code_xip = 1024u;
    out->code_iram = 0u;
    out->worker_stack = 1792u;
    out->lazy_init = 1u;
    out->static_mode = 0u;
    return 0;
}

/* ---- §45 Runtime Feedback & Perf Counters ---- */
int perf_ctr_reserve(struct dyad_perf_ctr *c, uint32_t event_id, int pid)
{
    if (!c || c->active) return -EBUSY;
    c->event_id = event_id; c->value = 0u; c->overflows = 0u;
    c->owner_pid = pid; c->active = 1u;
    return 0;
}

void perf_ctr_sample(struct dyad_perf_ctr *c, uint32_t new_val)
{
    if (!c || !c->active) return;
    if (new_val < c->value) c->overflows++;
    c->value = new_val;
}

void perf_ctr_release(struct dyad_perf_ctr *c) { if (c) c->active = 0u; }

uint64_t perf_norm_cycles(uint32_t cycles, uint32_t cur_mhz, uint32_t ref_mhz)
{
    if (!cur_mhz) return cycles;
    return ((uint64_t)cycles * (uint64_t)ref_mhz) / (uint64_t)cur_mhz;
}

void fb_evaluate(struct dyad_runtime_fb *fb, uint32_t produced_rate, uint32_t consumed_rate, uint32_t used_res, uint32_t reserved_res)
{
    if (!fb) return;
    fb->stream_sustainable = (consumed_rate >= produced_rate) ? 1u : 0u;
    fb->res_eff_pct = reserved_res ? (uint32_t)(((uint64_t)used_res * 100ull) / reserved_res) : 0u;
    fb->pressure_flags = 0u;
    if (fb->cpu_util_pct >= 85u) fb->pressure_flags |= BIT(0);
    if (fb->pool_pressure_pct >= 85u) fb->pressure_flags |= BIT(1);
    if (fb->fifo_pressure_pct >= 80u) fb->pressure_flags |= BIT(2);
    if (!fb->stream_sustainable) fb->pressure_flags |= BIT(3);
}

int cap_format(char *buf, size_t n)
{
    if (!buf || n == 0u) return -EINVAL;
    struct dyad_board_desc bd;
    struct dyad_build_cfg cfg;
    (void)board_get_desc(&bd);
    cfg_get_default_build(&cfg);
    uint32_t exts = 0u;
    if (g_feat_exts) {
        for (uint32_t i = 0; i < FEAT_EXT_MAX; i++)
            if (g_feat_exts[i].ext_id != 0u) exts++;
    }
    return snprintf(buf, n,
        "board=0x%08x abi=%u psram=%u otg=%u host_vbus=%u adc_mv=%d..%d\n"
        "pins_resv_lo=0x%08x pins_resv_hi=0x%08x sdmmc_mask=0x%08x\n"
        "cfg_procs=%u cfg_threads=%u cfg_fds=%u cfg_dma=%u sram_resv=%u ts_bits=%u\n"
        "feat_ext_used=%u/%u\n"
        "cap_modules=8 (core,io_dma,buses,analog_pwm,media_net,pwr_rf,sec_store,sys_rt)\n",
        (unsigned)bd.variant_id, (unsigned)bd.abi_ver,
        (unsigned)bd.has_psram, (unsigned)bd.usb_has_otg, (unsigned)bd.usb_has_host_vbus,
        (int)bd.adc_offset_mv, (int)bd.adc_gain_mv,
        (unsigned)bd.resv_pin_lo, (unsigned)bd.resv_pin_hi, (unsigned)bd.sdmmc_pins_mask,
        (unsigned)cfg.max_procs, (unsigned)cfg.max_threads, (unsigned)cfg.max_fds,
        (unsigned)cfg.max_dma_reqs, (unsigned)cfg.sram_reserve_bytes, (unsigned)cfg.ts_width_bits,
        (unsigned)exts, (unsigned)FEAT_EXT_MAX);
}
