/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Host unit tests covering all 8 XIP kernel capability modules (cap_core..cap_sys_rt). */
#include <stdio.h>
#include <string.h>
#include <assert.h>
#include <dyad/kernel.h>
#include <dyad/mm.h>
#include <dyad/cap_core.h>
#include <dyad/cap_io_dma.h>
#include <dyad/cap_buses.h>
#include <dyad/cap_analog_pwm.h>
#include <dyad/cap_media_net.h>
#include <dyad/cap_pwr_rf.h>
#include <dyad/cap_sec_store.h>
#include <dyad/cap_sys_rt.h>

static uint8_t g_pool[64 * 1024] __aligned(16);
ktime_t ktime_get_us(void) { return 10000; }
int cpu_id(void) { return 0; }
uint32_t arch_irq_save(void) { return 0; }
void arch_irq_restore(uint32_t f) { (void)f; }
uint32_t arch_xchg32(volatile uint32_t *p, uint32_t v) { return __sync_lock_test_and_set(p, v); }
void arch_cpu_relax(void) {}

int main(void)
{
    heap_init();
    heap_add_region(g_pool, sizeof(g_pool), MEM_INTERNAL | MEM_KERNEL);
    slab_init();

    /* 1. cap_core */
    struct dyad_feat_ext fe = { .ext_id = 0x100u, .abi_ver = 2u, .flags = 1u, .data_size = 16u }, feo;
    assert(feat_ext_register(&fe) == 0 && feat_ext_query(0x100u, 2u, &feo) == 0 && feat_ext_query(0x100u, 3u, &feo) == -EOPNOTSUPP);
    struct dyad_sched_contract sc = { .period_us = 10000u, .budget_us = 2000u, .min_cap_x1000 = 500u, .preferred_core = 0u };
    uint32_t floor = 0u;
    assert(sched_contract_validate(&sc) == 0 && sched_compose_policy(&sc, 40u, &floor) == 0 && floor >= 160u);
    assert(sched_next_periodic_release(15000u, 1000u, 10000u, 500u) == 21500u);
    struct dyad_cpu_res_state crs = { .rem_budget_us = 1000u };
    assert(sched_budget_consume(&crs, 400u, 120u) == 0 && crs.norm_exec_us == 200u);
    assert(sched_budget_consume(&crs, 800u, 240u) == -EOVERFLOW && crs.overrun_cnt == 1u);
    struct dyad_gang_plan gp = { .release_ts_us = 1000u, .max_skew_us = 500u };
    assert(sched_gang_arrive(&gp, 0u, 1100u) == 0 && sched_gang_arrive(&gp, 1u, 1200u) == 1);
    assert(sched_place_workload(1u, 0u, 20u, 40u, 1u) == 1u);
    assert(sched_adaptive_spin_limit(2u, 2u) > 0 && sched_adaptive_spin_limit(100u, 2u) == 0);
    struct dyad_xcore_msg xm[4], xo; uint32_t xh = 0, xt = 0;
    struct dyad_xcore_msg mi = { .op_id = 7u, .arg0 = 42u };
    assert(sched_xcore_enqueue(xm, 4u, &xh, xt, &mi) == 0 && sched_xcore_dequeue(xm, 4u, xh, &xt, &xo) == 0 && xo.arg0 == 42u);
    struct dyad_compute_job cj[2] = { { .len = 1024u, .flags = CB_F_ZERO_COPY, .dep_idx = -1, .scratch_bytes = 64u }, { .len = 128u, .dep_idx = 0, .scratch_bytes = 32u } };
    enum dyad_compute_backend bk = CB_AUTO;
    assert(compute_select_backend(&cj[0], NULL, &bk) == 0 && bk == CB_DMA);
    size_t nscr = 0; assert(compute_batch_validate(cj, 2u, 128u, &nscr) == 0 && nscr == 96u);
    uint32_t est[2] = { 10u, 20u }; uint8_t ord[2] = { 0 };
    assert(compute_graph_critical_path(cj, est, 2u, ord) == 0 && ord[0] == 0u && ord[1] == 1u);
    struct dyad_mm_req mr = { .size = 10u, .req_caps = MM_CAP_PIE_ALIGN, .pref_zone = MEM_INTERNAL, .cache_iso = 1u };
    size_t al = 0, aa = 0; uint32_t af = 0;
    assert(mm_negotiate_alloc(&mr, &al, &aa, &af) == 0 && al == 32u && aa == 32u);
    assert(mm_crosses_boundary(0x3fcc0ff0u, 32u, 4096u) && !mm_crosses_boundary(0x3fcc0000u, 32u, 4096u));
    struct dyad_mem_reg regs[2] = { 0 }; uint32_t rg = 0;
    assert(mm_reg_add(regs, 2u, 0x3fcc0000u, 256u, false, &rg) == 0 && dma_check_registered_range(&regs[0], 0x3fcc0010u, 64u) == 0);
    assert(mm_reg_revoke(regs, 2u, 0u, rg) == 0);
    struct dyad_rtc_slot rs[2] = { { 1, 1, 0, 16, 0 }, { 1, 1, 16, 16, 0 } };
    assert(mm_rtc_layout_check(rs, 2u, 64u) == 0); rs[1].offset = 8u; assert(mm_rtc_layout_check(rs, 2u, 64u) == -EBUSY);
    struct dyad_pms_region pr = { .base = 0x3fcd0000u, .size = 64u, .perm = 3u, .active = 1u };
    assert(pms_region_validate(&pr, NULL, 0u) == 0);
    struct dyad_exc_info ei; exc_classify(28u, 0x100u, 0x4200u, 1u, &ei); assert(ei.fault_class == 4u && ei.recoverable);
    struct dyad_reg_access_rule rr = { .base = 0x60000000u, .size = 16u, .write_mask = 0xfu }; uint32_t mv = 0;
    assert(reg_rule_check_write(&rr, 0u, 0x3u, &mv) == 0 && reg_rule_check_write(&rr, 0u, 0x10u, &mv) == -EPERM);
    struct dyad_board_desc bd; assert(board_get_desc(&bd) == 0 && board_check_pin_conflict(&bd, 0u) == -EBUSY && board_check_pin_conflict(&bd, 1u) == 0);
    struct dyad_subsys_footprint fp; assert(cfg_get_footprint(HWID_SPI2, &fp) == 0 && fp.lazy_init == 1u);
    struct dyad_perf_ctr pc = { 0 }; assert(perf_ctr_reserve(&pc, 1u, 1) == 0); perf_ctr_sample(&pc, 100u); perf_ctr_sample(&pc, 5u); assert(pc.overflows == 1u);
    struct dyad_runtime_fb fb = { .cpu_util_pct = 90u }; fb_evaluate(&fb, 100u, 80u, 50u, 100u); assert(!fb.stream_sustainable && fb.res_eff_pct == 50u);

    /* 2. cap_io_dma */
    struct dyad_dma_chain_desc dc[3]; uintptr_t da[3] = { 0x1000, 0x2000, 0x3000 }; uint32_t dl[3] = { 64, 64, 64 };
    assert(dma_chain_build(dc, 3u, da, dl, 3u, true) == 3 && dc[2].next == 0u);
    assert(dma_chan_admit_deadline(128u, 1000u, 100u, 5000u) == 0);
    assert(dma_chan_admit_deadline(1, 3000, 1, 3) == -EBUSY);
    assert(dma_chan_admit_deadline(1, 3000, 1, 4) == 0);
    assert(dma_chain_build(dc, 65536, da, dl, 65536, false) == -EINVAL);
    uintptr_t ca[2] = { 0x1000, 0x1040 }; size_t cl[2] = { 64u, 64u }; uint32_t cn = 2u;
    assert(dma_cache_batch_ranges(ca, cl, &cn) == 0 && cn == 1u && cl[0] == 128u);
    ca[0] = UINTPTR_MAX - 7u;
    assert(dma_cache_batch_ranges(ca, cl, &cn) == -EOVERFLOW);
    struct dyad_dma_chan_handle dh = { .period_bytes = 64u };
    assert(dma_period_check(&dh, 64u) == 1);
    dh.done_bytes = UINT32_MAX;
    assert(dma_period_check(&dh, 1) == 1 && !dh.done_bytes);
    struct dyad_aio_cqe_u cqb[4]; struct dyad_aio_ring_u ar; struct dyad_aio_cqe_u ci = { .req_id = 9u }, co;
    assert(aio_ring_init(&ar, cqb, 4u) == 0 && aio_ring_reserve_cqe(&ar) == 0 && aio_ring_publish_cqe(&ar, &ci) == 0 && aio_ring_consume_cqe(&ar, &co) == 0 && co.req_id == 9u);
    struct dyad_irq_diag idg = { 0 }; assert(irq_diag_record(&idg, 5u, 100u, 50u) == 1 && idg.budget_overruns == 1u);
    struct dyad_evflags ef; evflags_init(&ef); evflags_post(&ef, 0x5u); assert(evflags_wait(&ef, 0x4u, true, true) == 0x4u && ef.bits == 0x1u);
    struct dyad_count_comp cc; ccomp_init(&cc, 0u); ccomp_signal(&cc); assert(ccomp_try_consume(&cc) == 0 && ccomp_try_consume(&cc) == -EAGAIN);
    struct dyad_trwlock rw; trwlock_init(&rw); assert(trwlock_try_read(&rw) == 0 && trwlock_try_write(&rw) == -EBUSY); trwlock_read_unlock(&rw); assert(trwlock_try_write(&rw) == 0); trwlock_write_unlock(&rw);

    /* 3. cap_buses */
    struct dyad_gpio_desc gd; assert(gpio_query_cap(1u, &gd) == 0 && gd.rtc_ok && !gd.reserved_board);
    assert(gpio_query_cap(3u, &gd) == 0 && gd.strapping && !gd.reserved_board);
    assert(board_check_pin_conflict(&bd, 3u) == 0);
    struct dyad_gpio_debounce db = { .debounce_us = 1000u }; uint8_t lvl = 0;
    assert(gpio_debounce_step(&db, 1u, 100u, &lvl) == 0 && gpio_debounce_step(&db, 1u, 1200u, &lvl) == 1 && lvl == 1u);
    struct dyad_clk_req cr[2] = { { .min_hz = 1000u, .max_hz = 5000u }, { .min_hz = 2000u, .max_hz = 4000u } };
    uint32_t cmin = 0, cmax = 0; assert(clk_aggregate_constraints(cr, 2u, &cmin, &cmax) == 0 && cmin == 2000u && cmax == 4000u);
    struct dyad_hw_timer tm = { .period_us = 1000u }; assert(tmr_arm_abs(&tm, 0u, 1000u) == 0 && tmr_poll_expire(&tm, 2500u) == 1 && tm.missed == 1u);
    struct dyad_spi_xfer_seg ss = { .width = 4u, .hz = 40000000u, .dummy_cycles = 4u }; assert(spi_xfer_validate(&ss, 80000000u) == 0);
    assert(i2c_addr_valid(0x3cu, false) && !i2c_addr_valid(0x01u, false));
    uint32_t ppos = 0; assert(uart_admit_rate(115200u, 64u, 1000u) == 0 && uart_pattern_scan((const uint8_t *)"ab\nc", 4u, '\n', &ppos) == 1 && ppos == 2u);

    /* 4. cap_analog_pwm */
    struct dyad_adc_thresh_state at = { .low = 100u, .high = 900u, .hyst = 50u }; assert(adc_eval_thresh(&at, 950u) == 1 && adc_eval_thresh(&at, 880u) == 0);
    struct dyad_touch_state ts = { .baseline = 1000u, .filtered = 1000u, .thresh = 100u, .hyst = 20u }; assert(touch_step(&ts, 500u, 10u) == 1);
    struct dyad_pwm_fault pf = { 0 }; assert(pwm_fault_trigger(&pf, 50u, false) == 0 && pf.latched && pwm_fault_clear(&pf) == 0 && !pf.latched);
    int32_t fd = 0; assert(ledc_fade_step(0, 10, 10, &fd) == 1 && fd == 10 && sdm_density_clamp(200) == 127);
    assert(ledc_fade_step(INT32_MAX - 1, INT32_MAX, 2, &fd) == 1 && fd == INT32_MAX);
    assert(ledc_fade_step(INT32_MIN + 1, INT32_MIN, 2, &fd) == 1 && fd == INT32_MIN);
    assert(adc_oversample_avg((uint16_t[]){1}, 1, 64) == 0);
    assert(i2s_latency_us(UINT32_MAX, UINT32_MAX, 1) == UINT32_MAX);
    uint8_t mask = 0xff;
    rmt_free_blocks(&mask, 2, 32);
    assert(mask == 0xff);
    struct dyad_pcnt_ext_state px = { .watchpoint = 5 }; assert(pcnt_ext_update(&px, 6) == 1);
    uint8_t rm = 0, rstart = 0; assert(rmt_alloc_blocks(&rm, 2u, 8u, &rstart) == 0 && rstart == 0u); rmt_free_blocks(&rm, rstart, 2u); assert(rm == 0u);
    struct dyad_i2s_stream_st ist = { .xrun_pol = XRUN_STOP }; assert(i2s_latency_us(256u, 2u, 16000u) == 32000u && i2s_on_xrun(&ist) == -EPIPE);

    /* 5. cap_media_net */
    struct dyad_fb_desc fbd = { .width = 320u, .height = 240u, .bpp = 16u, .stride = 640u };
    assert(fb_desc_validate(&fbd) == 0 && fb_psram_bw_admit(320u, 240u, 16u, 30u, 50000u) == 0);
    struct dyad_can_filter cf = { .id = 0x120u, .mask = 0x7f0u }; assert(can_filter_match(&cf, 0x123u, false, false));
    struct dyad_can_diag cd = { 0 }; assert(can_update_err_state(&cd, 255u, 0u) == CAN_ST_BUS_OFF);
    uint32_t c52 = 0; assert(sdio_cmd52_pack(1u, 0x06u, 0x55u, true, &c52) == 0);
    struct dyad_usb_ep_desc uep = { .ep_addr = 0x81u, .type = 2u, .mps = 64u, .fifo_bytes = 64u };
    assert(usb_dev_desc_validate(&uep, 512u) == 0 && usb_host_power_admit(100u, 200u, 500u) == 0);
    struct dyad_usj_state ust = { 0 }; assert(usj_set_owner(&ust, 3, true) == 0 && usj_route_phy(&ust, 1u) == 0);

    /* 6. cap_pwr_rf */
    struct dyad_ulp_mem_part up = { 0, 128, 128, 32, 160, 64 }; assert(ulp_partition_validate(&up, 512u) == 0 && ulp_arbitrate_core(1u, 2u) == -EBUSY);
    struct dyad_ulp_wake_desc uw = { .min_interval_ms = 100u }; assert(ulp_wake_rate_allow(&uw, 1000u) && !ulp_wake_rate_allow(&uw, 1050u));
    struct dyad_pwr_constraint pwc = { .min_mhz = 160u, .inhibit_sleep = 1u, .active = 1u }; uint32_t lc = 0;
    assert(pwr_agg_min_mhz(&pwc, 1u, 0u) == 160u && pwr_sleep_inhibited(&pwc, 1u, 0u, &lc));
    assert(pwr_sleep_worth_it(50000u, 2000u, 150u, 5u, 500u));
    struct dyad_hci_fc hfc = { .max_credits = 4u, .avail_credits = 1u }; assert(rf_hci_fc_take(&hfc) == 0 && rf_hci_fc_take(&hfc) == -EAGAIN);

    /* 7. cap_sec_store */
    struct dyad_crypto_session cs; assert(crypto_sess_open(&cs, 1u, 6u, 0u, true) == 0 && cs.aead_ok && crypto_sess_close(&cs) == 0);
    struct dyad_rng_acct ra = { .max_bits = 512u }; assert(rng_acct_add(&ra, 256u) == 0 && rng_acct_take(&ra, 16u, true) == 0 && rng_acct_take(&ra, 32u, true) == -EAGAIN);
    struct dyad_flash_region fr = { .size = 65536u, .erase_sz = 4096u, .write_gran = 16u, .encrypted = 1u };
    assert(flash_region_check_erase(&fr, 0u, 4096u) == 0 && flash_region_check_write(&fr, 16u, 32u) == 0 && flash_region_check_write(&fr, 4u, 16u) == -EINVAL);
    struct dyad_blk_lease bl = { .lba_start = 10u, .lba_count = 100u, .owner_pid = 5, .exclusive_wr = 1u };
    assert(blk_lease_check_io(&bl, 10u, 2u, true, 5) == 0 && blk_lease_check_io(&bl, 10u, 2u, true, 6) == -EACCES && blk_split_count(10u, 4u) == 3);
    struct dyad_fault_policy fpo = { .max_retries = 2u }; assert(fault_escalate(&fpo) == FLT_RETRY && fault_escalate(&fpo) == FLT_RESET_DEV && fault_escalate(&fpo) == FLT_QUARANTINE);
    struct dyad_thermal_zone tz = { .trip_warn_c10 = 750, .trip_crit_c10 = 900, .hyst_c10 = 50 }; assert(thermal_zone_update(&tz, 910) == 2 && tz.emergency);
    struct dyad_efuse_field eff = { .block = 0u, .bit_len = 8u, .read_only = 1u }; assert(efuse_check_provision(&eff, true) == -EROFS && efuse_fw_compat(1u, 2u));

    /* 8. cap_sys_rt */
    struct dyad_rb_lease l1 = { .res_class = RB_EXT_GPIO, .unit_id = 4u, .active = 1u }, l2 = { .res_class = RB_EXT_GPIO, .unit_id = 4u, .active = 1u };
    assert(rb_lease_check_conflict(&l1, &l2) == -EBUSY && rb_lease_renew(&l1, 100u, 500u) == 0 && l1.expire_us == 600u);
    uint32_t jmn = 100u, jmx = 0u, jit = 0u; assert(rt_pipe_jitter_update(&jmn, &jmx, &jit, 50u) == 0 && rt_pipe_jitter_update(&jmn, &jmx, &jit, 80u) == 0 && jit == 30u);
    struct dyad_rta_task rt[2] = { { 100, 500, 500, 2, { 0 } }, { 200, 1000, 1000, 1, { 0 } } }; uint32_t rsp = 0u;
    assert(rta_fixed_prio_check(rt, 2u, 1u, &rsp) == 0 && rsp == 300u && rta_edf_check(rt, 2u, 100u, 100u) == 0);
    struct dyad_udrv_desc ud = { 0 }; assert(udrv_register(&ud, HWID_RMT, 43u, 7) == 0 && udrv_irq_deliver(&ud) == 0 && ud.irq_pending && udrv_irq_ack(&ud) == 0 && udrv_unregister(&ud) == 0);
    struct dyad_exec_sess es; assert(exec_sess_init(&es, EXEC_BURST, 2u) == 0 && exec_sess_step(&es) == 0 && exec_sess_step(&es) == 1);
    char cbuf[512]; int clen = cap_format(cbuf, sizeof(cbuf));
    assert(clen > 0 && strstr(cbuf, "cap_modules=8") != NULL && strstr(cbuf, "feat_ext_used=1/8") != NULL);

    printf("[PASS] all 8 XIP capability extension modules (cap_core..cap_sys_rt)\n");
    return 0;
}
