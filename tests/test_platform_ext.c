/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Host tests for Dyad kernel platform subsystems and P0/P1 safety fixes. */
#include <stdio.h>
#include <string.h>
#include <assert.h>
#include <dyad/kernel.h>
#include <dyad/mm.h>
#include <dyad/buf_owner.h>
#include <dyad/io_async.h>
#include <dyad/parallel.h>
#include <dyad/res_broker.h>
#include <dyad/profiler.h>
#include <dyad/supervisor.h>
#include <dyad/sec_policy.h>
#include <dyad/crypto_svc.h>
#include <dyad/media_fw.h>
#include <dyad/wifi_ble_abi.h>
#include <dyad/gpt_fat.h>
#include <dyad/block.h>
#include <dyad/time.h>
#include <dyad/sys_diag.h>
#include <dyad/simd.h>
#include <dyad/hwcap.h>
#include <dyad/hw_session.h>
#include <dyad/hw_pipe.h>
#include <dyad/bus_proto.h>
#include <dyad/sync.h>

static uint8_t host_heap[256 * 1024] __aligned(16);
static ktime_t g_fake_us = 1000;
ktime_t ktime_get_us(void) { return g_fake_us; }
int cpu_id(void) { return 0; }
void arch_cpu_relax(void) {}
uint32_t arch_irq_save(void) { return 0; }
void arch_irq_restore(uint32_t f) { (void)f; }
uint32_t arch_xchg32(volatile uint32_t *p, uint32_t v) { return __sync_lock_test_and_set(p, v); }

static int g_hwev_seen = 0;
static void hwev_cb(uint32_t src, uint32_t data, void *arg) { (void)src; (void)arg; g_hwev_seen += (int)data; }
static int g_self_unsub_id = -1;
static int g_self_unsub_hits = 0;
static void hwev_self_unsub_cb(uint32_t src, uint32_t data, void *arg) {
    (void)src; (void)data; (void)arg;
    g_self_unsub_hits++;
    if (g_self_unsub_id >= 0) assert(hwev_unsubscribe_sync(g_self_unsub_id) == -EINPROGRESS);
}
static int dag_fail_run(uint32_t s, uint32_t e, void *ctx) { (void)s; (void)e; (*(int *)ctx)++; return -EIO; }
static int dag_ok_run(uint32_t s, uint32_t e, void *ctx) { (void)s; (void)e; (*(int *)ctx)++; return 0; }
static int g_hp_seen = 0;
static void hp_cb(int id, bool ins, void *arg) { (void)id; (void)arg; if (ins) g_hp_seen++; }

static int custom_io_cb(void *ctx) { *(int *)ctx = 42; return 7; }
static int failing_io_cb(void *ctx) { (void)ctx; return -EIO; }

static uint8_t fake_disk[4][512];
static int fd_rd(void *p, uint32_t lba, uint32_t cnt, void *buf) { (void)p; memcpy(buf, fake_disk[lba], cnt * 512u); return 0; }
static int fd_wr(void *p, uint32_t lba, uint32_t cnt, const void *buf) { (void)p; memcpy(fake_disk[lba], buf, cnt * 512u); return 0; }
static const struct blk_ops fd_ops = { .read_blocks = fd_rd, .write_blocks = fd_wr };

static int g_mock_fail_role = 0;
static int g_mock_ble_role_calls = 0;
static int wl_set_wifi_mock(enum wifi_role r, uint8_t ch) { (void)r; (void)ch; return g_mock_fail_role ? -EIO : 0; }
static int wl_set_ble_mock(enum ble_role r) { (void)r; g_mock_ble_role_calls++; return 0; }
static int wl_scan_mock(struct wifi_scan_entry *out, int max_out) {
    if (max_out < 1) return 0;
    out[0].channel = 6; out[0].rssi = -45; strcpy(out[0].ssid, "testap");
    return 1;
}
static const struct wireless_ext_ops g_mock_wl = {
    .abi_version = WL_ABI_VERSION,
    .struct_size = sizeof(struct wireless_ext_ops),
    .caps = WL_CAP_STA | WL_CAP_SCAN | WL_CAP_BLE_CONN,
    .wifi_set_role = wl_set_wifi_mock,
    .wifi_scan = wl_scan_mock,
    .ble_set_role = wl_set_ble_mock,
};

int main(void)
{
    heap_init();
    heap_add_region(host_heap, sizeof(host_heap), MEM_INTERNAL | MEM_DMA | MEM_KERNEL);

    /* 1. Unified Buffer Ownership + strict gen + borrow-safe handles + real tiering */
    dyad_buf_init();
    uint32_t bid = 0; void *bp = NULL;
    assert(dyad_buf_alloc(64, MEM_INTERNAL, 1, 2, DYAD_BUF_TO_DEV, &bid, &bp) == 0 && bp != NULL);
    /* Zero generation must ALWAYS be rejected */
    assert(dyad_buf_ref(bid & 0xffu) == -ENOENT);
    assert(dyad_buf_pin(bid) == 0);
    assert(dyad_buf_unref(bid) == 0); /* deferred while pinned */
    assert(dyad_buf_active_count() == 1);
    assert(dyad_buf_unpin(bid) == 0); /* now freed */
    assert(dyad_buf_active_count() == 0);

    uint32_t th = 0;
    assert(mm_handle_alloc_flags(32, MEM_KERNEL, &th) == 0);
    strcpy(mm_handle_deref(th), "tier");
    assert(mm_tier_track_handle(th, false) >= 0);
    mm_tier_touch_handle(th); mm_tier_touch_handle(th); mm_tier_touch_handle(th);
    assert(mm_tier_step(3, 0) == 1);
    assert(strcmp(mm_handle_deref(th), "tier") == 0);
    uint32_t pr = 0, dm = 0, tr = 0;
    mm_tier_stats(&pr, &dm, &tr);
    assert(pr == 1 && tr == 1);
    /* Raw non-relocatable pointer must NOT falsely promote */
    uint8_t dummy = 0;
    assert(mm_tier_track(&dummy, 64, false) >= 0);
    mm_tier_touch(&dummy); mm_tier_touch(&dummy); mm_tier_touch(&dummy);
    assert(mm_tier_step(3, 0) == 0);
    mm_tier_stats(&pr, &dm, &tr);
    assert(pr == 1);

    /* Borrowed handle must not compact or free */
    assert(mm_handle_acquire(th) != NULL);
    assert(mm_handle_free(th) == -EBUSY);
    assert(mm_handle_compact() == 0);
    assert(mm_handle_release(th) == 0);
    assert(mm_handle_compact() == 1);
    assert(strcmp(mm_handle_deref(th), "tier") == 0);
    assert(mm_handle_free(th) == 0);

    void *sp = mm_pcpu_slab_alloc(32); assert(sp != NULL); mm_pcpu_slab_free(sp, 32);
    assert(mm_pcpu_slab_alloc(32) == sp);
    mm_pcpu_slab_trim();
    assert(mm_emergency_init(128) == 0);
    void *ep = mm_emergency_alloc(64); assert(ep != NULL); mm_emergency_release(ep);

    int pids[3] = { 0, 1, 2 }, rgs[3] = { 0, 0, 1 };
    size_t szs[3] = { 99999, 5000, 5000 };
    assert(mm_oom_pick_victim(pids, rgs, szs, 3) == 2);
    printf("[PASS] buf_owner (strict gen), borrow-safe handles, real handle tiering, slab, reserve, OOM\n");

    /* 2. Unified Async I/O: timer vs timeout, fail-closed deps, PID CQ ownership, custom priv, hwev */
    io_async_init();
    int marker = 0;
    dyad_req_id_t r1 = 0, r2 = 0, rt = 0, rf = 0, rfd = 0;
    struct dyad_io_sqe su = { .op = DYAD_IO_CUSTOM, .owner_pid = 5, .fn = custom_io_cb, .ctx = &marker };
    assert(io_async_submit(&su, &r1) == -EPERM);
    struct dyad_io_sqe s1 = { .op = DYAD_IO_CUSTOM, .prio = 5, .owner_pid = 0, .fn = custom_io_cb, .ctx = &marker };
    struct dyad_io_sqe s2 = { .op = DYAD_IO_NOP, .prio = 9, .owner_pid = 2 };
    assert(io_async_submit(&s1, &r1) == 0);
    s2.dep_id = r1;
    assert(io_async_submit(&s2, &r2) == 0);
    assert(io_async_cancel(r2) == 0);
    assert(io_async_step() == 1 && marker == 42);
    struct dyad_io_cqe cqe;
    /* PID 99 cannot consume PID 2's completion */
    assert(io_async_poll_cq_pid(99, &cqe) == 0);
    assert(io_async_poll_cq_pid(2, &cqe) == 1 && cqe.req_id == r2 && cqe.canceled == 1);
    assert(io_async_poll_cq_pid(0, &cqe) == 1 && cqe.req_id == r1 && cqe.result == 7);

    /* Failed parent propagates error to dependent */
    struct dyad_io_sqe sf = { .op = DYAD_IO_CUSTOM, .fn = failing_io_cb };
    assert(io_async_submit(&sf, &rf) == 0);
    struct dyad_io_sqe sd = { .op = DYAD_IO_NOP, .dep_id = rf };
    assert(io_async_submit(&sd, &rfd) == 0);
    assert(io_async_step() == 1);
    assert(io_async_step() == 1);
    assert(io_async_poll_cq(&cqe) == 1 && cqe.result == -EIO);
    assert(io_async_poll_cq(&cqe) == 1 && cqe.req_id == rfd && cqe.result == -EIO);

    /* Separate timer_at_us vs deadline_us */
    g_fake_us = 1000;
    struct dyad_io_sqe st = { .op = DYAD_IO_TIMER, .timer_at_us = 5000, .deadline_us = 10000 };
    assert(io_async_submit(&st, &rt) == 0);
    assert(io_async_step() == 0); /* not due yet, remains queued */
    g_fake_us = 6000;
    assert(io_async_step() == 1);
    assert(io_async_poll_cq(&cqe) == 1 && cqe.req_id == rt && cqe.result == 0 && !cqe.timed_out);

    int mx = evmux_create();
    assert(mx >= 0 && evmux_ctl(mx, 0xaa, EVMUX_READ, false) == 0);
    assert(evmux_signal(mx, 0xaa, EVMUX_READ | EVMUX_WRITE) == 0);
    struct dyad_ev_item ev;
    assert(evmux_poll(mx, &ev, 1) == 1 && ev.tag == 0xaa && ev.events == EVMUX_READ);
    evmux_close(mx);
    int hsub = hwev_subscribe_pid(5, 7, hwev_cb, NULL);
    assert(hsub >= 0 && hwev_emit(7, 5) == 1 && g_hwev_seen == 5);
    hwev_release_pid(5);
    assert(hwev_emit(7, 5) == 0);
    dyad_req_id_t rc_id = 0;
    struct dyad_io_sqe sc = { .op = DYAD_IO_NOP, .owner_pid = 11 };
    assert(io_async_submit(&sc, &rc_id) == 0);
    assert(io_async_cancel_pid(12, rc_id) == -EPERM);
    assert(io_async_cancel_pid(11, rc_id) == 0);
    assert(io_async_poll_cq_pid(11, &cqe) == 1 && cqe.canceled == 1);
    assert(io_async_cq_drops() == 0);
    printf("[PASS] io_async (timer/timeout, dep fail, PID CQ, cancel_pid, cq_drops, custom priv), evmux, hwev cleanup\n");

    /* 3. Parallel compute runtime */
    assert(par_select_target_core(0) == 1 && par_select_target_core(1) == 0);
    assert(par_active_jobs() == 0);
    float arr[4] = { 1.0f, 2.0f, 3.0f, 4.0f };
    assert(par_reduce_sum_f32(arr, 4) == 10.0f);
    float a[4] = {1,2,3,4}, b[4] = {1,0,0,1}, c[4] = {0};
    par_gemm_f32(a, b, c, 2, 2, 2);
    assert(c[0] == 1 && c[3] == 4);
    uint16_t px[1] = { 0xf800u }; uint8_t gr[1] = { 0 };
    par_image_gray_rgb565(px, gr, 1);
    assert(gr[0] > 60);
    printf("[PASS] parallel compute runtime (sibling core, tiled GEMM, reduce, gray)\n");

    /* 4. Global Resource Broker: safe rollback, real DMA count + RT rollback, graph DL prop, per-core RT */
    rb_init();
    assert(rb_hw_acquire(RB_RES_TIMER, 0, 1, 0) >= 0);
    int tx = rb_tx_begin(1);
    assert(tx >= 0 && rb_tx_add(tx, RB_RES_TIMER, 0, 0) == 0); /* already owned by PID 1 */
    assert(rb_tx_add(tx, RB_RES_PWM, 1, 0) == 0);              /* newly created */
    rb_tx_rollback(tx);
    /* Pre-existing TIMER lease MUST survive rollback; new PWM lease MUST be freed */
    int own = -1;
    assert(rb_query_res(RB_RES_TIMER, 0, &own) == 1 && own == 1);
    assert(rb_query_res(RB_RES_PWM, 1, &own) == 0);

    assert(rb_dep_add(1, 2) == 0 && rb_dep_add(2, 3) == 0 && rb_dep_add(3, 1) == -EDEADLK);
    ktime_t dl_out = 0;
    assert(rb_deadline_propagate(1, 1000, &dl_out) == 2 && dl_out < 950);

    /* Per-core RT admission & failed profile rollback */
    struct dyad_app_profile bad_prof = { .dma_channels = 9, .rt_period_us = 1000, .rt_budget_us = 600 };
    assert(rb_apply_profile(3, &bad_prof) == -EINVAL);
    /* RT budget MUST have been rolled back so two 500/1000 tasks still fit (1 per core) */
    assert(rb_rt_admit_core(0, 1000, 500) == 0);
    assert(rb_rt_admit_core(0, 1000, 300) == -EBUSY);
    assert(rb_rt_admit_core(1, 1000, 500) == 1);
    assert(rb_pressure_mitigate(80, 80, 90) == (BIT(0) | BIT(1) | BIT(2)));
    assert(rb_energy_select_mhz(80, 250, 30000) == 240u);
    rb_energy_charge(1, 500);
    assert(rb_energy_get_uj(1) == 500);
    assert(rb_dma_bw_reserve(1, 100000) == 0);
    rb_dma_bw_release(1);
    assert(rb_timer_coalesce_us(123, 100) == 200);
    rb_release_pid(1);
    assert(rb_query_res(RB_RES_TIMER, 0, &own) == 0);
    printf("[PASS] resource broker (safe rollback, graph DL prop, per-core RT, profile rollback)\n");

    /* 5. Profiler, Supervisor (PID bind & backoff), Fault Injection, Hibernation */
    prof_init();
    prof_hist_record(PROF_IRQ, 20);
    prof_bw_record(false, 512);
    char ptxt[512];
    assert(prof_format(ptxt, sizeof(ptxt)) > 0 && strstr(ptxt, "irq") != NULL);

    sup_init();
    int sid = sup_register("svc0", SUP_RESTART_ON_FAIL, 2);
    assert(sid >= 0 && sup_bind_pid(sid, 42) == 0);
    sup_report_pid_exit(42, -1);
    assert(sup_should_restart(sid) && sup_get_backoff_ms(sid) == 50u);
    fi_set(FI_OOM, 1, 1);
    assert((g_fi_active_mask & BIT(FI_OOM)) != 0);
    assert(!fi_should_fail(FI_OOM) && fi_should_fail(FI_OOM) && !fi_should_fail(FI_OOM));
    assert((g_fi_active_mask & BIT(FI_OOM)) == 0);
    struct hib_snapshot hs = { .pid = 3, .pc = 0x42001000u, .sp = 0x3fcd1000u };
    struct hib_snapshot hs2 = { 0 };
    assert(hib_save_state(&hs) == 0 && hib_load_state(&hs2) == 0 && hs2.pid == 3);
    hib_clear();
    printf("[PASS] profiler, supervisor (PID bind/backoff), fault injection mask, hibernation\n");

    /* 6. Security Policy (arbitrary PIDs), PTY/VC, Crypto Service (CSPRNG ratchet & non-exportable) */
    sec_init();
    assert(sec_set_caps(1000, DYAD_CAP_IO) == 0 && sec_has_cap(1000, DYAD_CAP_IO) && !sec_has_cap(1000, DYAD_CAP_ADMIN));
    assert(sec_syscall_set(1000, 5, false) == 0 && !sec_syscall_allowed(1000, 5) && sec_syscall_allowed(1000, 6));
    uint32_t tag = sec_path_tag("/etc/secret");
    assert(sec_mac_set(1000, tag, DYAD_MAC_R) == 0 && sec_mac_check(1000, tag, DYAD_MAC_R) && !sec_mac_check(1000, tag, DYAD_MAC_W));
    assert(sec_ns_assign(1000, 10, DYAD_NS_PID) == 0 && sec_ns_assign(2000, 20, DYAD_NS_PID) == 0);
    assert(!sec_ns_visible(1000, 2000, DYAD_NS_PID));
    sec_release_pid(1000);
    assert(sec_syscall_allowed(1000, 5));
    int pty = pty_open(); assert(pty >= 0 && pty_write(pty, "hi", 2) == 2);
    char pb[8] = {0}; assert(pty_read(pty, pb, 4) == 2 && strcmp(pb, "hi") == 0);
    pty_close(pty);
    assert(vcon_switch(2) == 0 && vcon_active() == 2);

    csvc_init();
    assert(csvc_run_kat() == 0);
    uint8_t k[16] = {1,2,3,4};
    int kid = csvc_key_import(1, k, 16, CSVC_KEY_NON_EXPORTABLE);
    uint8_t kout[16];
    assert(kid >= 0 && csvc_key_get(kid, 1, kout, 16, NULL) == -EACCES);
    csvc_release_pid(1);
    assert(csvc_zeroized_count() == 1);
    csvc_entropy_add(0x12345678u);
    uint8_t rnd1[32], rnd2[32];
    assert(csvc_entropy_extract(rnd1, 32) == -EAGAIN); /* < 4 samples rejected */
    csvc_entropy_add(0x9abcdef0u);
    csvc_entropy_add(0xdeadbeefu);
    csvc_entropy_add(0xcafebabeu);
    assert(csvc_entropy_extract(rnd1, 32) == 32);
    assert(csvc_entropy_extract(rnd2, 32) == 32);
    assert(memcmp(rnd1, rnd2, 32) != 0); /* forward-secret SHA-256 ratchet */
    assert(csvc_rollback_check(1) && csvc_rollback_advance(3) == 0 && !csvc_rollback_check(2));
    printf("[PASS] sec_policy (arbitrary PID), crypto_svc (SHA-256 CSPRNG ratchet, non-exportable, KAT)\n");

    /* 7. Trimmed media_fw + versioned Wi-Fi/BLE ABI + GPT/FAT32/MSC */
    int as = audio_session_open_pid(7, 48000, 2, 50); assert(as >= 0 && audio_session_set_vol(as, 80) == 0);
    uint16_t fb[4] = {0};
    int ds = disp_surface_create_pid(7, 2, 2, fb);
    struct disp_rect dr_bad = {5, 5, 1, 1}, dr = {0, 0, 1, 1}, dro = {0};
    assert(ds >= 0 && disp_surface_dirty(ds, &dr_bad) == -EINVAL);
    assert(disp_surface_dirty(ds, &dr) == 0 && disp_surface_get_dirty(ds, &dro) == 0);
    assert(disp_swap_vsync(ds, fb) == 0);
    media_release_pid(7);
    assert(cam_fq_push(1, 999, 1024) == 0);
    uint32_t ci = 0, cb = 0; uint64_t ct = 0;
    assert(cam_fq_pop(&ci, &ct, &cb) == 0 && ci == 1);
    assert(cam_fq_push(1, 1000, 1024) == -EBUSY); /* still owned by consumer */
    cam_fq_release(1);
    assert(cam_fq_push(1, 1001, 1024) == 0);
    assert(cam_fq_dropped_count() == 1);
    int sn = sensor_reg("tmp", 0, 0x48, 512, 10); assert(sensor_apply_cal(sn, 5) == 20);
    struct dyad_input_ev iev = { .src = 1, .code = 7, .value = 1 }, oev = {0};
    assert(input_push(&iev) == 0 && input_pop(&oev) == 0 && oev.code == 7);

    wl_init();
    struct wireless_ext_ops bad_wl = g_mock_wl; bad_wl.abi_version = 99;
    assert(wl_register_ops(&bad_wl) == -EINVAL);
    assert(wl_wifi_set_role(WIFI_ROLE_STA, 6) == -EOPNOTSUPP && wl_get_wifi_role() == WIFI_ROLE_OFF);
    assert(wl_register_ops(&g_mock_wl) == 0 && (wl_get_caps() & WL_CAP_STA) != 0);
    g_mock_fail_role = 1;
    assert(wl_wifi_set_role(WIFI_ROLE_STA, 6) == -EIO && wl_get_wifi_role() == WIFI_ROLE_OFF);
    g_mock_fail_role = 0;
    assert(wl_wifi_set_role(WIFI_ROLE_STA, 6) == 0 && wl_get_wifi_role() == WIFI_ROLE_STA);
    assert(wl_ble_set_role(BLE_ROLE_CONN) == 0 && g_mock_ble_role_calls == 1 && wl_get_ble_role() == BLE_ROLE_CONN);
    struct wifi_scan_entry se;
    assert(wl_wifi_scan(&se, 1) == 1 && strcmp(se.ssid, "testap") == 0);
    assert(wl_coex_arbitrate(true, true) == 2); /* active BLE connection priority */
    wl_unregister_ops();

    blk_init();
    int bid2 = blk_register("sdtest", 512, 4, &fd_ops, NULL, false);
    memset(fake_disk, 0, sizeof(fake_disk));
    memcpy(fake_disk[1], "EFI PART", 8);
    fake_disk[1][72] = 2; fake_disk[1][80] = 1; fake_disk[1][84] = 128;
    fake_disk[2][0] = 0xAA; fake_disk[2][32] = 3; fake_disk[2][40] = 3;
    struct gpt_part gp;
    assert(blk_probe_gpt(bid2, &gp, 1) == 1 && gp.first_lba == 3 && gp.last_lba == 3);
    int wide = blk_register("wide", 4096, 4, &fd_ops, NULL, true);
    assert(wide >= 0);
    assert(blk_probe_gpt(wide, &gp, 1) == -EOPNOTSUPP);
    assert(fat32_mount(wide, "/wide") == -EOPNOTSUPP);
    uint8_t bpb[512] = {0}; bpb[11] = 0; bpb[12] = 2; bpb[13] = 8; bpb[14] = 32; bpb[16] = 2; bpb[36] = 16; bpb[44] = 2; bpb[510] = 0x55; bpb[511] = 0xaa;
    struct fat32_info fi; assert(fat32_parse_bpb(bpb, &fi) == 0 && fi.first_data_sec == 64);
    uint8_t cbw_buf[31]; struct msc_cbw cbw = { .tag = 7, .data_len = 512, .flags = 0x80, .cb_len = 10 };
    msc_cdb_read10(cbw.cb, 4, 1);
    assert(msc_build_cbw(cbw_buf, &cbw) == 31);
    assert(storage_hp_subscribe(hp_cb, NULL) >= 0);
    storage_notify_hotplug(bid2, true);
    assert(g_hp_seen == 1);
    uint8_t sector[512];
    struct dyad_io_sqe read_sqe = { .op = DYAD_IO_BLK_RD, .dev_id = bid2,
                                   .count = 1, .dst = sector, .len = sizeof(sector) - 1 };
    dyad_req_id_t read_id;
    assert(io_async_submit(&read_sqe, &read_id) == -EINVAL);
    read_sqe.len = sizeof(sector);
    assert(io_async_submit(&read_sqe, &read_id) == 0);
    assert(blk_unregister(bid2) == 0);
    assert(blk_register("replacement", 512, 4, &fd_ops, NULL, false) == bid2);
    struct dyad_io_cqe read_result;
    assert(io_async_step() == 1);
    assert(io_async_poll_cq(&read_result) > 0 && read_result.req_id == read_id &&
           read_result.result == -ENODEV);
    printf("[PASS] media_fw (trimmed, locked, ownership), wifi_ble_abi (versioned, state-on-success), GPT/FAT32/MSC\n");

    /* 8. RT budget release, supervisor exec path, and original sys_diag features */
    rb_init();
    assert(rb_rt_admit_core_pid(77, 0, 1000, 600) == 0);
    assert(rb_rt_admit_core_pid(78, 0, 1000, 400) == -EBUSY);
    rb_release_pid(77);
    assert(rb_rt_admit_core_pid(78, 0, 1000, 600) == 0);
    /* Failed profile rollback for PID 79 must NOT disturb PID 78's utilization */
    struct dyad_app_profile fail_p = { .dma_channels = 9, .rt_period_us = 1000, .rt_budget_us = 500 };
    assert(rb_apply_profile(79, &fail_p) == -EINVAL);
    rb_release_pid(79);
    assert(rb_rt_admit_core_pid(80, 1, 1000, 500) == 1);
    rb_release_pid(80);
    rb_release_pid(78);

    sup_init();
    int esid = sup_register("daemon", SUP_RESTART_ON_FAIL, 3);
    assert(esid >= 0 && sup_set_exec_path(esid, "/bin/hello.elf") == 0);
    assert(sup_bind_pid(esid, 99) == 0);
    sup_report_pid_exit(99, 1);
    assert(sup_should_restart(esid));

    lockdep_init();
    lockdep_acquire("lock_b", 20);
    lockdep_acquire("lock_a", 10); /* rank inversion */
    assert(lockdep_inversions() == 1);
    lockdep_acquire("lock_b", 20); /* self-deadlock */
    assert(lockdep_self_deadlocks() == 1);
    lockdep_release("lock_b");
    lockdep_release("lock_a");
    lockdep_release("lock_b");

    uint32_t stk[16];
    stack_paint(stk, sizeof(stk));
    assert(stack_canary_ok(stk, sizeof(stk)));
    assert(stack_hwm_bytes(stk, sizeof(stk)) == 0u);
    stk[15] = 0x11223344u; stk[14] = 0x55667788u;
    assert(stack_hwm_bytes(stk, sizeof(stk)) == 8u);
    assert(irq_verify_iram_addr(0x40379000u));

    mm_psram_dma_inc();
    assert(mm_psram_dma_active() == 1u);
    mm_psram_dma_dec();
    assert(mm_psram_dma_active() == 0u);

    sysev_init();
    for (uint32_t i = 0; i < 40; i++) sysev_push(HWEV_SRC_GDMA, i);
    assert(sysev_total() == 40u && sysev_dropped() == 8u);
    struct sysev_record evr[4];
    assert(sysev_read(evr, 4) == 4 && evr[0].data == 8u);
    char hbuf[256];
    assert(sys_health_format(hbuf, sizeof(hbuf)) > 0 && strstr(hbuf, "lockdep_inv=1") != NULL);
    printf("[PASS] RT budget reclaim, supervisor exec_path, sys_diag (lockdep, stack HWM, PSRAM cnt, /dev/events, /proc/health)\n");

    /* 9. Parallel SIMD GEMM, freq+load split, compute DAG, RT analysis, fault campaign, deps, PID prof */
    int16_t ma[4] = {1, 2, 3, 4}, mb[4] = {2, 0, 1, 2};
    int32_t mc[4] = {0};
    par_gemm_i16_simd(ma, mb, mc, 2, 2, 2);
    assert(mc[0] == 4 && mc[1] == 4 && mc[2] == 10 && mc[3] == 8);
    assert(par_compute_split(1000, 32, 0, 80, 240, 80) > 650u);
    int dag_seq = 0;
    struct par_dag_node dnodes[2] = {
        { .fn = NULL, .ctx = &dag_seq, .total = 0, .min_chunk = 1, .dep = -1 },
        { .fn = NULL, .ctx = &dag_seq, .total = 0, .min_chunk = 1, .dep = 0 },
    };
    assert(par_dag_run(dnodes, 2) == 0);
    struct par_dag_node bad_dag[2] = {
        { .fn = NULL, .dep = 1 }, { .fn = NULL, .dep = 0 }
    };
    assert(par_dag_run(bad_dag, 2) == -EDEADLK);

    rb_init();
    assert(rb_rt_admit_core_pid(55, 0, 1000, 400) == 0);
    rb_rt_record_exec(55, 320);
    struct rb_rt_report rtr;
    assert(rb_rt_sched_analyze(0, 100, 50, 1000, &rtr) == 0 && rtr.schedulable && rtr.max_wcet_us == 320u);
    assert(rb_rt_sched_analyze(0, 300, 100, 1000, &rtr) == -EBUSY && !rtr.schedulable);
    rb_release_pid(55);

    sup_init();
    int d0 = sup_register("base", SUP_RESTART_ON_FAIL, 2);
    int d1 = sup_register("child", SUP_RESTART_ON_FAIL, 2);
    assert(d0 >= 0 && d1 >= 0 && sup_set_dep(d1, d0) == 0);
    uint32_t fp = 0, ft = 0;
    assert(fi_run_campaign(&fp, &ft) == 0 && fp == ft && ft == 6u);

    prof_init();
    prof_pid_record(42, 1234);
    assert(prof_format(ptxt, sizeof(ptxt)) > 0 && strstr(ptxt, "pid=42") != NULL);
    prof_release_pid(42);
    assert(prof_format(ptxt, sizeof(ptxt)) > 0 && strstr(ptxt, "pid=42") == NULL);

    /* 10. Crypto, wireless ABI, supervisor, sysev, PSRAM DMA, GEMM, and DAG regression checks */
    assert(csvc_entropy_add(0x01020304u) == 0);
    assert(wl_register_ops(&g_mock_wl) == 0 && wl_unregister_ops_sync() == 0);
    assert(wl_unregister_ops_sync() == -ENOENT);

    /* Supervisor dep cycle + path truncation */
    assert(sup_set_dep(d0, d1) == -EDEADLK);
    assert(sup_set_exec_path(d0, "/this/path/is/definitely/way/too/long/for/32bytes") == -ENAMETOOLONG);

    /* sysev_peek / sysev_pop zero-loss + PSRAM byte tracker + IRAM host bounds */
    sysev_init();
    sysev_push(HWEV_SRC_GDMA, 0x111u);
    sysev_push(HWEV_SRC_GDMA, 0x222u);
    struct sysev_record pk = {0};
    assert(sysev_peek(&pk) && pk.data == 0x111u);
    assert(sysev_peek(&pk) && pk.data == 0x111u);
    sysev_pop();
    assert(sysev_peek(&pk) && pk.data == 0x222u);
    sysev_pop();
    assert(!sysev_peek(&pk));
    mm_psram_dma_add_bytes(2048u);
    assert(mm_psram_dma_bytes() == 2048u);
    mm_psram_dma_sub_bytes(512u);
    assert(mm_psram_dma_bytes() == 1536u);
    mm_psram_dma_sub_bytes(4096u);
    assert(mm_psram_dma_bytes() == 0u);
    assert(!irq_verify_iram_addr(0x42001000u)); /* XIP flash address rejected */

    /* Blocked PIE GEMM k > 64 + saturation */
    {
        int16_t a70[70], b70[70];
        int32_t c1 = 0;
        for (int i = 0; i < 70; i++) { a70[i] = 2; b70[i] = 3; }
        par_gemm_i16_simd(a70, b70, &c1, 1, 1, 70);
        assert(c1 == 420);
        for (int i = 0; i < 70; i++) { a70[i] = 32767; b70[i] = 32767; }
        par_gemm_i16_simd(a70, b70, &c1, 1, 1, 70);
        assert(c1 == INT32_MAX);
    }

    /* DAG 2-dep + zero side effects on invalid/cyclic DAG + failure propagation */
    {
        int side = 0;
        struct par_dag_node cyc_bad[2] = {
            { .run = dag_ok_run, .ctx = &side, .total = 1, .min_chunk = 1, .dep = 1 },
            { .run = dag_ok_run, .ctx = &side, .total = 1, .min_chunk = 1, .dep = 0 },
        };
        assert(par_dag_run(cyc_bad, 2) == -EDEADLK && side == 0);
        struct par_dag_node two_dep[3] = {
            { .run = dag_ok_run, .ctx = &side, .total = 1, .min_chunk = 1, .dep = -1 },
            { .run = dag_ok_run, .ctx = &side, .total = 1, .min_chunk = 1, .dep = -1 },
            { .run = dag_ok_run, .ctx = &side, .total = 1, .min_chunk = 1, .dep = 0, .dep2 = 1, .has_dep2 = 1 },
        };
        assert(par_dag_run(two_dep, 3) == 0 && side == 3);
        side = 0;
        struct par_dag_node err_dag[2] = {
            { .run = dag_fail_run, .ctx = &side, .total = 1, .min_chunk = 1, .dep = -1 },
            { .run = dag_ok_run,   .ctx = &side, .total = 1, .min_chunk = 1, .dep = 0 },
        };
        assert(par_dag_run(err_dag, 2) == -EIO && side == 1);
    }

    /* hwev_unsubscribe_sync called from inside hwev_emit callback (no self-deadlock) */
    g_self_unsub_hits = 0;
    g_self_unsub_id = hwev_subscribe(99u, hwev_self_unsub_cb, NULL);
    assert(g_self_unsub_id >= 0);
    assert(hwev_emit(99u, 1u) == 1 && g_self_unsub_hits == 1);
    assert(hwev_emit(99u, 1u) == 0 && g_self_unsub_hits == 1);

    /* 11. Atomic sysev, ULP, and resource lifecycle regression checks */
    /* Atomic sysev_pop_if_seq */
    sysev_init();
    sysev_push(HWEV_SRC_ULP, 0xaa55u);
    sysev_push(HWEV_SRC_ULP, 0x1234u);
    assert(sysev_peek(&pk) && pk.src_id == HWEV_SRC_ULP && pk.data == 0xaa55u);
    assert(!sysev_pop_if_seq(pk.seq + 99u)); /* mismatch leaves record intact */
    assert(sysev_pop_if_seq(pk.seq));
    assert(sysev_peek(&pk) && pk.data == 0x1234u);
    assert(sysev_pop_if_seq(pk.seq));
    assert(!sysev_peek(&pk));

    /* Saturating PSRAM DMA byte accounting */
    mm_psram_dma_add_bytes(UINT32_MAX - 16u);
    mm_psram_dma_add_bytes(1024u);
    assert(mm_psram_dma_bytes() == UINT32_MAX);
    mm_psram_dma_sub_bytes(UINT32_MAX);
    assert(mm_psram_dma_bytes() == 0u);

    /* Strict byte budget in mm_tier_step */
    {
        uint32_t bh = 0;
        assert(mm_handle_alloc_flags(256, MEM_KERNEL, &bh) == 0);
        assert(mm_tier_track_handle(bh, false) >= 0);
        mm_tier_touch_handle(bh); mm_tier_touch_handle(bh); mm_tier_touch_handle(bh);
        assert(mm_tier_step(3, 64) == 0); /* 256 B > 64 B budget */
        assert(mm_handle_free(bh) == 0);
    }

    /* simd_dot_i16_wide + mixed-sign accumulation without intermediate INT32 saturation */
    {
        int16_t am[256], bm[256];
        for (int i = 0; i < 128; i++) { am[i] = 32767; bm[i] = 32767; }
        for (int i = 128; i < 256; i++) { am[i] = -32767; bm[i] = 32767; }
        int32_t cm = 99;
        par_gemm_i16_simd(am, bm, &cm, 1, 1, 256);
        assert(cm == 0);
        assert(simd_dot_i16_wide(am, bm, 256) == 0);
    }

    /* Entropy readiness + extraction cap */
    csvc_init();
    assert(!csvc_entropy_ready());
    uint8_t eb[8];
    assert(csvc_entropy_extract(eb, 4097u) == -E2BIG);
    for (uint32_t i = 0; i < 4u; i++) assert(csvc_entropy_add(0x100u + i) == 0);
    assert(csvc_entropy_ready());
    assert(csvc_entropy_extract(eb, 8u) == 8);

    /* Profiler PC=0 ignored + pid_evicted counter visible (pid 77 + 1..10 = 11 PIDs in 8 slots -> 3 evicted) */
    prof_init();
    if (g_prof_pc_hook) g_prof_pc_hook(0u, 77u, 500u);
    for (int p = 1; p <= 10; p++) prof_pid_record(p, 100u);
    assert(prof_format(ptxt, sizeof(ptxt)) > 0 && strstr(ptxt, "pid_evicted=3") != NULL);

    /* 12. hwcap: versioned binary descriptor, topology, function enumeration, mem cap, cost, format */
    {
        struct dyad_hw_desc hwd;
        assert(hwcap_query(&hwd, 99u, sizeof(hwd)) == -EOPNOTSUPP);
        assert(hwcap_query(&hwd, DYAD_HW_ABI_VERSION, 8u) == -EINVAL);
        assert(hwcap_query(&hwd, DYAD_HW_ABI_VERSION, sizeof(hwd)) == 0);
        assert(hwd.abi_version == DYAD_HW_ABI_VERSION && hwd.struct_size == sizeof(hwd));
        assert(hwd.cpu_cores == 2u && hwd.has_fpu_fp32 == 1u && hwd.has_fpu_fp64 == 0u && hwd.has_pie_simd == 1u);
        assert(hwd.gdma_tx_ch == 5u && hwd.gdma_rx_ch == 5u && hwd.gdma_max_chunk == 4064u);
        assert(hwd.clk_domains == 24u && (hwd.user_pin_mask_lo & BIT(0)) == 0u); /* GPIO0=boot */

        struct dyad_hw_topo_entry te;
        assert(hwcap_topo_count() >= 25);
        assert(hwcap_topo_find_id(HWID_SPI2, &te) == 0 && te.gdma_trig == 0 && strcmp(te.name, "spi2") == 0);
        assert(hwcap_topo_find_id(HWID_RMT, &te) == 0 && te.gdma_trig == 9);
        assert(hwcap_find_by_caps(HWCAP_DMA | HWCAP_CRYPTO, 0, &te) == 0 && te.hw_id == HWID_AES);
        assert(hwcap_find_by_caps(HWCAP_DMA | HWCAP_CRYPTO, 1, &te) == 0 && te.hw_id == HWID_SHA);
        assert(hwcap_find_by_caps(HWCAP_DMA | HWCAP_CRYPTO, 2, &te) == -ENOENT);

        struct dyad_mem_cap mc;
        assert(hwcap_mem_query((const void *)0x40380000u, &mc) == 0 && mc.zone == DYAD_MEMZ_IRAM && mc.executable && mc.cache_disabled_safe && !mc.dma_ok);
        assert(hwcap_mem_query((const void *)0x3fcc0000u, &mc) == 0 && mc.zone == DYAD_MEMZ_DRAM && mc.dma_ok && mc.cache_disabled_safe);
        assert(hwcap_mem_query((const void *)0x3c100000u, &mc) == 0 && mc.zone == DYAD_MEMZ_PSRAM && mc.dma_ok && mc.cacheable);
        assert(hwcap_mem_query((const void *)0x3cb10000u, &mc) == 0 && mc.zone == DYAD_MEMZ_DROM && !mc.dma_ok);
        assert(hwcap_mem_query((const void *)0x42a10000u, &mc) == 0 && mc.zone == DYAD_MEMZ_IROM && mc.executable && !mc.cache_disabled_safe);
        assert(hwcap_mem_query((const void *)0x50000100u, &mc) == 0 && mc.zone == DYAD_MEMZ_RTC_SLOW && mc.retained_deep_sleep);

        struct dyad_hw_clocks clk;
        assert(hwcap_readback_clocks(&clk) == 0 && clk.xtal_mhz == 40u && clk.cpu_mhz > 0u);
        struct dyad_compute_cap cc;
        assert(hwcap_compute_query(&cc) == 0 && cc.has_pie_simd == 1u && cc.has_fpu_fp64 == 0u);
        struct dyad_hw_cost hc;
        assert(hwcap_cost_estimate(HWID_LCD_CAM, &hc) == 0 && hc.validity == DYAD_METRIC_MODEL && hc.dma_tx_ch == 1u);
        assert(hwcap_cost_estimate(0xffffu, &hc) == -ENOENT);

        char hbuf[384];
        assert(hwcap_format(hbuf, sizeof(hbuf)) > 0 && strstr(hbuf, "abi=1") != NULL && strstr(hbuf, "fp64=0") != NULL);
    }

    /* 13. hw_session: lazy registry, state machine, excl/shared, revoke, snap, dry-run/tx, reclaim */
    {
        assert(hws_init(8u) == 0);
        uint32_t fc = 0, tc = 0;
        assert(hws_capacity_free(&fc, &tc) == 0 && fc == 8u && tc == 8u);
        hws_handle_t h1 = HWS_INVALID, h2 = HWS_INVALID;
        assert(hws_open(HWID_SPI2, 10, HWS_F_EXCLUSIVE, &h1) == 0);
        assert(hws_open(HWID_SPI2, 11, HWS_F_SHARED, &h2) == -EBUSY);
        assert(hws_set_state(h1, HW_ST_RUNNING) == 0);
        assert(hws_set_state(h1, HW_ST_OFF) == -EINVAL); /* must drain/fault first */
        assert(hws_set_state(h1, HW_ST_DRAINING) == 0);
        assert(hws_set_state(h1, HW_ST_CONFIGURED) == 0);
        assert(hws_transfer_owner(h1, 12) == 0);
        uint32_t cfg[3] = { 0x11u, 0x22u, 0x33u }, rcfg[3] = { 0 };
        struct dyad_hw_snap sn;
        assert(hws_snap_save(h1, cfg, 3u, &sn) == 0);
        assert(hws_snap_restore(h1, &sn, rcfg, 3u) == 3 && rcfg[1] == 0x22u);
        struct dyad_hw_tx_item tx[2] = {
            { .hw_id = HWID_SPI2, .reg_idx = 0, .value = 1u, .mask = 0xffu },
            { .hw_id = HWID_SPI3, .reg_idx = 1, .value = 2u, .mask = 0xffu },
        };
        assert(hws_tx_dry_run(tx, 2u, 99) == -EBUSY); /* SPI2 held exclusively by pid 12 */
        assert(hws_tx_dry_run(tx, 2u, 12) == 0);
        assert(hws_report_fault(h1, 0x80u) == 0);
        enum dyad_hw_state st = HW_ST_OFF;
        assert(hws_get_state(h1, &st) == 0 && st == HW_ST_FAULTED);
        assert(hws_recover(h1) == 0 && hws_get_state(h1, &st) == 0 && st == HW_ST_CONFIGURED);
        assert(hws_close(h1) == 0);
        assert(hws_get_state(h1, &st) == -ENOENT); /* stale gen rejected */
        hws_reclaim_if_idle();
        char sbuf[128];
        assert(hws_format(sbuf, sizeof(sbuf)) > 0 && strstr(sbuf, "sessions_used=0/8") != NULL);
    }

    /* 14. hw_pipe: timeline fence, seqlock, cancel token, ownership SM, 2-seg SPSC ring, arena, RT pool, pipeline */
    {
        struct dyad_fence f1, f2;
        fence_init(&f1, 2u); fence_init(&f2, 1u);
        struct dyad_fence *fl[2] = { &f1, &f2 };
        int idx = -1;
        assert(fence_wait_any(fl, 2, 0, &idx) == -ETIMEDOUT);
        fence_signal(&f2, 1u, 0);
        assert(fence_wait_any(fl, 2, 0, &idx) == 0 && idx == 1);
        assert(fence_wait_all(fl, 2, 0) == -ETIMEDOUT);
        fence_signal(&f1, 2u, 0);
        assert(fence_wait_all(fl, 2, 0) == 0);

        struct seqlock sql;
        seqlock_init(&sql);
        uint32_t s0 = seqlock_read_begin(&sql);
        sql.seq++; sql.seq++;
        assert(seqlock_read_retry(&sql, s0));
        uint32_t s1 = seqlock_read_begin(&sql);
        assert(!seqlock_read_retry(&sql, s1));

        assert(own_transition_valid(OWN_CPU, OWN_DMA_INFLIGHT));
        assert(!own_transition_valid(OWN_RECLAIMABLE, OWN_DMA_INFLIGHT));
        assert(mem_slice_check(100u, 20u, 80u) == 0 && mem_slice_check(100u, 20u, 81u) == -ERANGE);

        uint8_t rbuf[8];
        struct dyad_spsc_ring rg;
        struct dyad_sg_seg segs[2];
        assert(spsc_ring_init(&rg, rbuf, sizeof(rbuf), 5u, 2u) == -EINVAL);
        assert(spsc_ring_init(&rg, rbuf, sizeof(rbuf), 0, 0) == 0);
        assert(spsc_ring_commit_write(&rg, sizeof(rbuf) - 1) == 0 && spsc_ring_above_hi(&rg));
        assert(spsc_ring_init(&rg, rbuf, sizeof(rbuf), 2u, 5u) == 0);
        assert(spsc_ring_get_write_segs(&rg, 5u, segs) == 1 && segs[0].len == 5u);
        assert(spsc_ring_commit_write(&rg, 5u) == 0 && spsc_ring_above_hi(&rg));
        assert(spsc_ring_get_read_segs(&rg, 4u, segs) == 1 && spsc_ring_commit_read(&rg, 4u) == 0);
        assert(spsc_ring_below_lo(&rg));
        assert(spsc_ring_get_write_segs(&rg, 6u, segs) == 2 && segs[0].len == 3u && segs[1].len == 3u);

        uint8_t abuf[64] __aligned(16), pbuf[64];
        struct dyad_arena ar;
        assert(arena_init(&ar, abuf, sizeof(abuf)) == 0);
        void *a1 = arena_alloc(&ar, 12u, 16u), *a2 = arena_alloc(&ar, 16u, 16u);
        assert(a1 && a2 && (((uintptr_t)a2 - (uintptr_t)a1) == 16u));
        arena_reset(&ar);
        assert(arena_alloc(&ar, 64u, 1u) != NULL);
        assert(arena_init(&ar, abuf + 1, sizeof(abuf) - 1) == 0);
        assert(arena_alloc(&ar, 16, 16) == abuf + 16);

        struct dyad_pipeline pipe;
        pipe_init(&pipe, 0);
        pipe.count = HW_PIPE_MAX_STAGES + 1;
        assert(pipe_validate(&pipe) == -EINVAL);
        pipe.count = 1;
        assert(pipe_validate(&pipe) == -EINVAL);

        struct dyad_rt_pool rp;
        assert(rt_pool_init(&rp, pbuf, 16u, 4u) == 0);
        void *p0 = rt_pool_alloc(&rp);
        assert(p0 && rt_pool_free(&rp, p0) == 0 && rt_pool_free(&rp, p0) == -EINVAL);
    }

    /* 15. bus_proto: clock/CAN/PWM/I2S/UART/ADC/display/DMA/crypto/WDT/thermal/uaccess/metric helpers */
    {
        uint32_t div = 0, act = 0, df = 0, rmhz = 0;
        int32_t ppm = 0;
        assert(clk_solve_div(80000000u, 1000000u, 255u, &div, &act, &ppm) == 0 && div == 80u && ppm == 0);
        struct dyad_can_timing ct;
        assert(can_solve_bittiming(80000000u, 500000u, &ct) == 0 && ct.actual_bps == 500000u);
        assert(can_solve_bittiming(80000000u, 25000u, &ct) == 0 &&
               ct.actual_bps == 25000u && ct.brp == 128u && ct.tseg1 <= 16u && ct.tseg2 <= 8u);
        assert(clk_solve_div(UINT32_MAX, UINT32_MAX, 2u, &div, &act, &ppm) == 0 &&
               div == 1u && act == UINT32_MAX);
        struct dyad_pwm_sol ps;
        assert(pwm_solve_cfg(80000000u, 20000u, 255u, 65535u, &ps) == 0 && ps.period_ticks == 4000u && ps.eff_bits >= 11u);
        assert(pwm_solve_cfg(UINT32_MAX, 1, 10, UINT32_MAX - 1, &ps) == 0 && ps.div_num == 2);
        assert(pcnt_calc_hz(INT32_MIN, 1000000) == 0x80000000u);
        assert(pcnt_calc_hz(INT32_MIN, 1) == UINT32_MAX);
        assert(adc_raw_to_mv(1, 1, INT32_MAX, 1) == INT32_MAX);
        struct dyad_i2s_clk_sol is;
        assert(i2s_solve_clock(80000000, UINT32_MAX, 16, 2, 256, &is) == -ERANGE);
        assert(i2s_solve_clock(80000000u, 48000u, 16u, 2u, 256u, &is) == 0 && is.mclk_hz == 12288000u);
        assert(uart_solve_baud(80000000u, 115200u, &div, &df, &act, &ppm) == 0 && act > 115000u && act < 115400u);
        assert(uart_solve_baud(80000000u, 1200u, NULL, NULL, NULL, NULL) == -ERANGE);
        uint32_t sclk_div = 0;
        assert(uart_solve_clock(80000000u, 1200u, &sclk_div, &div, &df) == 0 &&
               sclk_div == 17u && div <= 4095u);
        assert(pcnt_ns_to_filter_cycles(80000000u, 100u) == 8u && pcnt_calc_hz(50, 1000000u) == 50u);
        uint32_t rsyms[2] = { 10u | (20u << 16), 5u | (5u << 16) };
        assert(rmt_validate_symbols(rsyms, 2u, 100u) == 0 && rmt_validate_symbols(rsyms, 2u, 15u) == -ERANGE);
        assert(adc_raw_to_mv(2048u, 4095u, 3300, 0) > 1640 && adc_reconstruct_ts(1000u, 10u, 1000u) == 11000u);
        struct dyad_disp_timing dt = { .width = 320, .height = 240, .hbp = 20, .hfp = 20, .hsw = 10, .vbp = 10, .vfp = 10, .vsw = 4, .pclk_hz = 6000000u };
        assert(disp_validate_timing(&dt, &rmhz) == 0 && rmhz > 60000u && rmhz < 63000u);
        assert(gpio_unpack_group_val(0x15u, gpio_pack_group_val(0x15u, 0x5u)) == 0x5u);
        struct dyad_dma_desc_check dch[2] = { { 0x3fcc0000u, 64u, 1u }, { 0x3fcc0040u, 64u, UINT32_MAX } };
        size_t dtot = 0;
        assert(dma_validate_chain(dch, 2u, 4064u, 4u, &dtot) == 0 && dtot == 128u);
        dch[1].next_idx = 0u; /* cycle */
        assert(dma_validate_chain(dch, 2u, 4064u, 4u, &dtot) == -EDEADLK);
        uint8_t pkbuf[32] = "hello";
        size_t plen = crypto_pkcs7_pad(pkbuf, 5u, 16u, sizeof(pkbuf)), ulen = 0;
        assert(plen == 16u && crypto_pkcs7_unpad(pkbuf, plen, 16u, &ulen) == 0 && ulen == 5u);
        assert(crypto_ct_eq((const uint8_t *)"abc", (const uint8_t *)"abc", 3u));
        assert(crypto_ctr_will_overflow(UINT32_MAX, 32u));
        assert(uaccess_range_ok(0x3c100000u, 64u) && !uaccess_range_ok(0x60000000u, 4u));
        struct dyad_wdt_agg wa; wdt_agg_init(&wa);
        assert(wdt_agg_register(&wa, 0u) == 0 && wdt_agg_register(&wa, 1u) == 0);
        wdt_agg_checkin(&wa, 0u); assert(!wdt_agg_all_ok(&wa));
        wdt_agg_checkin(&wa, 1u); assert(wdt_agg_all_ok(&wa));
        assert(thermal_roc_c10_s(500, 600, 1000u) == 100);
        assert(thermal_hyst_step(true, 750, 800, 100) && !thermal_hyst_step(true, 690, 800, 100));
        struct dyad_metric m0 = metric_make(100u, DYAD_UNIT_BYTES, DYAD_METRIC_MEASURED_SW);
        struct dyad_metric m1 = metric_make(250u, DYAD_UNIT_BYTES, DYAD_METRIC_MODEL);
        struct dyad_metric md = metric_delta(&m1, &m0);
        assert(md.value == 150u && md.validity == DYAD_METRIC_MODEL);
    }

    /* 16. SIMD extensions: mode selection, strided dot, col-major pack, cancelable dot */
    {
        int16_t a[4] = { 30000, 1, 2, 3 }, b[4] = { 30000, 2, 3, 4 }, o[4] = { 0 };
        simd_add_mode_i16(a, b, o, 4u, SIMD_MODE_SAT);
        assert(o[0] == INT16_MAX);
        simd_add_mode_i16(a, b, o, 4u, SIMD_MODE_WRAP);
        assert(o[0] != INT16_MAX);
        assert(simd_dot_strided_i16(a, 2u, b, 2u, 2u) == (int64_t)30000 * 30000 + 6);
        int16_t mat[6] = { 1, 2, 3, 4, 5, 6 }, pk[6] = { 0 };
        simd_pack_i16_colmajor(mat, 2u, 3u, pk);
        assert(pk[0] == 1 && pk[1] == 4 && pk[2] == 2 && pk[5] == 6);
        volatile uint32_t cflag = 1u;
        int64_t dval = 0;
        assert(simd_dot_i16_cancelable(a, b, 4u, &cflag, 2u, &dval) == -ECANCELED);
        cflag = 0u;
        assert(simd_dot_i16_cancelable(a, b, 4u, &cflag, 2u, &dval) == 0 && dval == (int64_t)30000 * 30000 + 20);
    }

    /* 17. sysev per-subscriber fan-out queues: filter, isolation, overflow policy, gap, counter mode */
    {
        sysev_init();
        int sa = sysev_sub_open(BIT(HWEV_SRC_ULP), SYSEV_OVF_DROP_OLDEST, 0u);
        int sb = sysev_sub_open(0u, SYSEV_OVF_DROP_NEWEST, 0u);
        int sc = sysev_sub_open(BIT(HWEV_SRC_ULP), SYSEV_OVF_DROP_OLDEST, SYSEV_SUB_COUNTER);
        assert(sa >= 0 && sb >= 0 && sc >= 0);
        sysev_push(HWEV_SRC_GDMA, 10u);
        for (uint32_t i = 0; i < 10u; i++) sysev_push(HWEV_SRC_ULP, 100u + i);
        struct sysev_record recs[8];
        uint32_t gap = 0u, hcnt = 0u;
        uint64_t lts = 0u;
        assert(sysev_sub_read(sa, recs, 8, &gap) == 8 && gap == 2u && recs[0].data == 102u);
        assert(sysev_sub_read(sb, recs, 8, &gap) == 8 && gap == 3u && recs[0].data == 10u);
        assert(sysev_sub_counter(sc, &hcnt, &lts) == 0 && hcnt == 10u);
        assert(sysev_sub_close(sa) == 0 && sysev_sub_close(sb) == 0 && sysev_sub_close(sc) == 0);
    }

    printf("[PASS] SIMD extensions, DAG, RT WCET, hwcap, hw_session, hw_pipe, bus_proto, sysev fan-out\n");
    return 0;
}
