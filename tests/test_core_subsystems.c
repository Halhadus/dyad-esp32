/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Host unit tests for rt_sync.c, hw_bus.c, hw_sec.c, and hw_ctl.c. */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdlib.h>

#define HOST_TEST 1
#include <dyad/rt_sync.h>
#include <dyad/hw_bus.h>
#include <dyad/hw_sec.h>
#include <dyad/hw_ctl.h>

int64_t ktime_get_us(void) { static int64_t t = 1000; t += 100; return t; }
void *kzalloc(size_t n, uint32_t flags) { (void)flags; return calloc(1, n); }
void kfree(void *p) { free(p); }
uint32_t arch_irq_save(void) { return 0u; }
void arch_irq_restore(uint32_t f) { (void)f; }
void arch_cpu_relax(void) {}
uint32_t arch_xchg32(volatile uint32_t *p, uint32_t v) { uint32_t o = *p; *p = v; return o; }

int main(void)
{
    /* ---- rt_sync: §36, §38, §39 ---- */
    uint32_t tot = 0, used = 0, avail = 0, lid = 0, ferr = 0;
    assert(rts_res_capacity(RTS_RES_GPIO, &tot, &used, &avail) == 0 && tot == 48u && avail == 48u);
    assert(rts_res_acquire(RTS_RES_I2S, 0u, 2u, 1u, 0u, true, 10, &lid, &ferr) == 0 && ferr == 0u);
    assert(rts_res_commit_tentative(lid, 10) == 0);
    assert(rts_res_set_bounds(lid, 10, 1u, 2u, 1u) == 0 && rts_res_charge_util(lid, 2u) == 0);
    assert(rts_res_dep_add(RTS_RES_GPIO, RTS_RES_IRQ) == 0);
    assert(rts_res_dep_add(RTS_RES_IRQ, RTS_RES_GPIO) == -EDEADLK); /* cycle avoided */
    uint32_t l2 = 0; uint16_t chosen = 0;
    uint16_t alts[2] = { RTS_RES_I2S, RTS_RES_RMT };
    assert(rts_res_acquire_alt(alts, 2u, 1u, 1u, 11, &l2, &chosen) == 0 && chosen == RTS_RES_RMT);
    assert(rts_res_transfer(l2, 11, 10) == 0);
    assert(rts_res_reconcile(RTS_RES_RMT, 1u) == 0);
    rts_release_pid(10);

    uint32_t cid = 0, worst = 0;
    assert(rts_rt_contract_create(10000u, 1000u, 8000u, 5u, 0u, 0u, 0xfu, 20, &cid) == 0);
    assert(rts_rt_rta_fixed_prio(&worst) == 0 && worst >= 1250u);
    assert(rts_rt_record_exec(cid, 900u, 50u, 20u, 10u) == 0);
    uint8_t ep = 0;
    assert(rts_rt_pcp_acquire(cid, 9u, &ep) == 0 && ep == 9u);
    assert(rts_rt_pcp_release(cid, &ep) == 0 && ep == 5u);
    assert(rts_rt_set_deterministic(true) == 0 && rts_rt_sleep_excluded());
    assert(rts_rt_sporadic_admit(1000u, 2u, 400u) == 0);
    rts_release_pid(20);

    uint32_t fa = 0, fb = 0, fm = 0, out = 0, retries = 0;
    assert(rts_fence_create(1u, &fa) == 0 && rts_fence_create(1u, &fb) == 0);
    assert(rts_fence_signal(fa, 1u) == 1 && rts_fence_signal(fb, 1u) == 1);
    assert(rts_fence_merge(fa, fb, &fm) == 0);
    uint32_t fids[1] = { fm }; assert(rts_fence_wait(fids, 1u, true, NULL) == 0);
    assert(rts_evflag_post(0x05u) == 0 && rts_evflag_wait(0x05u, true, true) == 0x05u);
    assert(rts_spsc_push(0x42u) == 0 && rts_spsc_pop(&out) == 0 && out == 0x42u);
    assert(rts_mpsc_push(0x99u) == 0 && rts_mpsc_pop(&out) == 0 && out == 0x99u);
    assert(rts_msgq_send(7u, 9999u, 1u) == 0 && rts_msgq_recv(&out, NULL) == 0 && out == 7u);
    assert(rts_barrier_init(2u) == 0 && rts_barrier_arrive(0u, 0u) == 0 && rts_barrier_arrive(1u, 0u) == 1);
    assert(rts_seqlock_write(0x1234u) == 0 && rts_seqlock_read(&retries) == 0x1234u && retries == 0u);
    assert(rts_defer_push(1u, 5u) == 0 && rts_defer_drain(6u) == 1);
    rts_memory_fence();

    /* ---- hw_bus: §6, §7, §37, §28 crypto CT/PKCS#7 ---- */
    struct hwb_sqe sq = { .op_type = 1u, .dev_id = 2u, .len = 64u, .retries = 1u };
    uint32_t rid = 0; struct hwb_cqe cqe;
    assert(hwb_aio_submit(&sq, 30, &rid) == 0);
    assert(hwb_aio_complete(rid, -5, 0u, 0u) == 1); /* retried */
    assert(hwb_aio_complete(rid, 0, 64u, 0u) == 0);
    assert(hwb_aio_poll_cqe(&cqe) == 0 && cqe.req_id == rid && cqe.actual_bytes == 64u);
    assert(hwb_aio_submit(&sq, 30, &rid) == 0 && hwb_aio_cancel(rid, true) == 0);
    assert(hwb_aio_poll_cqe(&cqe) == 0 && cqe.abort_state == HWB_ABORT_TIMEOUT);

    uint8_t ln = 0; int sid = -1; uint32_t del = 0;
    assert(hwb_irq_alloc(27u, 2u, 0u, 100u, 30, &ln) == 0 && hwb_irq_migrate(ln, 1u) == 0);
    assert(hwb_irq_record_hit(ln, 200u) == 0);
    assert(hwb_irq_record_hit(ln, 200u) == 0);
    assert(hwb_irq_record_hit(ln, 200u) == 1); /* storm masked on 3rd overrun */
    assert(hwb_ev_subscribe(1u, 0x3u, HWB_OVF_COALESCE, 0u, 30, &sid) == 0);
    assert(hwb_ev_publish(1u, 0x1u, &del) == 0 && del == 1u);

    uint32_t pid = 0, dropped = 0, lat = 0, bidx = 0;
    assert(hwb_pipe_create(1000u, 0u, 500u, 30, &pid) == 0);
    struct hwb_pipe_stage stg = { .hw_class = 1u, .deadline_us = 400u, .power_mw = 20u };
    assert(hwb_pipe_add_stage(pid, &stg) == 0);
    assert(hwb_pipe_start_atomic(pid, 1u) == 0);
    assert(hwb_pipe_add_stage(pid, &stg) == -EBUSY); /* reconfig blocked while running */
    assert(hwb_pipe_run_cycle(pid, 300u, &dropped, &lat) == 0 && dropped == 0u);
    assert(hwb_pipe_run_cycle(pid, 1500u, &dropped, &lat) == -ETIMEDOUT && dropped == 1u);
    assert(hwb_pipe_buf_cycle(pid, 4u, &bidx) == 0);
    hwb_release_pid(30);

    uint8_t pa[32] = "hello dyad!", pb[32] = "hello dyad!";
    assert(hw_ct_memeq(pa, pb, 11u));
    pb[0] = 'X'; assert(!hw_ct_memeq(pa, pb, 11u));
    size_t pl = hw_pkcs7_pad(pa, 11u, 16u, sizeof(pa)), ul = 0u;
    assert(pl == 16u && hw_pkcs7_unpad(pa, pl, 16u, &ul) == 0 && ul == 11u);

    /* ---- hw_sec: §28, §29, §32, §33, §34, §35, §43, §45 ---- */
    uint32_t kid = 0, act = 0, gen = 0, pr = 0, ovf = 0;
    assert(hws_key_create(0u, 256u, false, 1024u, 40, &kid) == 0);
    assert(hws_key_charge(kid, 512u, 40) == 0 && hws_key_charge(kid, 600u, 40) == -ENOSPC);
    assert(hws_key_destroy(kid, 40) == 0);
    assert(hws_rng_configure(true, true, true, 128u) == 0);
    uint32_t av = 0, sm = 0;
    assert(hws_rng_extract(256u, true, &av, &sm) == 0 && sm == 3u);
    assert(hws_fault_step(9u, 1u, &act, &gen) == 0 && act == 0u);
    assert(hws_fault_step(9u, 1u, &act, &gen) == 0 && act == 1u);
    assert(hws_fault_step(9u, 1u, &act, &gen) == 0 && act == 2u); /* quarantine */
    bool rok = false;
    assert(hws_wdt_checkin(0u, 3u, &rok) == 0 && !rok);
    assert(hws_wdt_checkin(1u, 3u, &rok) == 0 && rok);
    uint8_t duty = 0, em = 0;
    assert(hws_thermal_update(850, 750, 820, &duty, &em) == 0 && duty == 25u && em == 1u);
    assert(hws_thermal_admit(100u) == -EBUSY);
    assert(hws_efuse_field_check(1u, 32u, true, true) == -EPERM);
    assert(hws_prot_reserve(0x3fce0000u, 0x1000u, 3u, 1u, 40, &pr) == 0);
    uint32_t pr2 = 0;
    assert(hws_prot_reserve(0x3fce0800u, 0x1000u, 3u, 1u, 40, &pr2) == -EBUSY); /* overlap */
    assert(hws_prot_check(0x3fce0000u, 64u, 3u) == 0 && hws_prot_revoke(pr) == 0);
    uint32_t reg = 0x0f00u;
    assert(hws_reg_rmw_checked(&reg, 0x00ffu, 0x00a5u, 0x0fffu) == 0 && reg == 0x0fa5u);
    assert(hws_cfg_set_budget(0u, 4096u, 2048u) == 0);
    assert(hws_metric_record(HWS_M_DMA_BPS, 123456u, 2u, true, false) == 0);
    struct hws_metric met; assert(hws_metric_get(HWS_M_DMA_BPS, &met) == 0 && met.value == 123456u);
    assert(hws_perf_mux_step(0u, 1u, 500u, &ovf) == 0 && ovf == 0u);
    hws_sec_release_pid(40);

    /* ---- hw_ctl: §2, §3, §4, §8, §9, §10 ---- */
    uint8_t core = 9; uint32_t jid = 0, cost = 0, mid = 0, z = 0, gstate = 0, hz = 0, ref = 0, tid = 0;
    assert(hwc_cpu_set_policy(1u, true, 160u, 240u, 1000u) == 0);
    assert(hwc_cpu_pick_core(3u, false, false, &core) == 0 && core == 0u); /* avoids isolated core 1 */
    assert(hwc_compute_submit(1u, 1u, 1024u, 0u, &jid, &cost) == 0 && hwc_compute_complete(jid, 12u) == 0);
    assert(hwc_mem_admit(4096u, 1u, true, &mid, &z) == 0 && z == 0u && hwc_mem_release(mid) == 0);
    assert(hwc_gpio_claim_group(0x0030u, 0u, 50) == 0 && hwc_gpio_claim_group(0x0010u, 0u, 51) == -EBUSY);
    assert(hwc_gpio_atomic_set_clr(0x0030u, 0x0000u, &gstate) == 0 && gstate == 0x0030u);
    assert(hwc_gpio_atomic_set_clr(0x0000u, 0x0010u, &gstate) == 0 && gstate == 0x0020u);
    assert(hwc_clk_set_parent(0u, 2u, 2u, &hz) == 0 && hz == 80000000u);
    assert(hwc_clk_gate(0u, true, &ref) == 0 && ref == 1u);
    assert(hwc_pwr_domain_ref(0u, true, &ref) == 0 && ref == 1u);
    assert(hwc_timer_alloc(1u, 1000u, true, 50, &tid) == 0);
    uint64_t nxt = 0; assert(hwc_timer_fire(tid, 5000u, &nxt) == 0 && nxt == 6000u);
    hwc_release_pid(50);

    printf("[PASS] rt_sync, hw_bus, hw_sec, hw_ctl (all 4 core subsystems)\n");
    return 0;
}
