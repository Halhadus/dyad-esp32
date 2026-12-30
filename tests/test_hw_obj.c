/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Host unit tests for kernel/core/hw_obj.c (§1, §40, §41, §44). */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdlib.h>

#define HOST_TEST 1
#include <dyad/hw_obj.h>

int64_t ktime_get_us(void) { static int64_t t = 1000; t += 100; return t; }
void *kzalloc(size_t n, uint32_t flags) { (void)flags; return calloc(1, n); }
void kfree(void *p) { free(p); }
uint32_t arch_irq_save(void) { return 0u; }
void arch_irq_restore(uint32_t f) { (void)f; }
void arch_cpu_relax(void) {}
uint32_t arch_xchg32(volatile uint32_t *p, uint32_t v) { uint32_t o = *p; *p = v; return o; }

int main(void)
{
    /* §1 Unified hardware objects */
    uint32_t h1 = 0, h2 = 0, hs[4] = {0};
    assert(hwobj_enum_by_fn(0x01u, hs, 4u) == 2); /* CPU0 + CPU1 seeded */
    assert(hwobj_register(HWOBJ_EXTDEV, 1u, 0x1000u, &h1) == 0 && h1 != 0u);
    assert(hwobj_register(HWOBJ_EXTDEV, 2u, 0x1000u, &h2) == 0 && h2 != h1);
    assert(hwobj_open(h1, 10, true) == 0);
    assert(hwobj_open(h1, 11, true) == -EBUSY);
    assert(hwobj_set_state(h1, 11, HWOBJ_ST_CONFIGURED) == -EPERM);
    assert(hwobj_set_state(h1, 10, HWOBJ_ST_CONFIGURED) == 0);
    assert(hwobj_set_state(h1, 10, HWOBJ_ST_RUNNING) == 0);

    /* Atomic transaction dry-run and commit */
    struct hwobj_tx_op ops[2] = {
        { h1, 0u, 0xa5a5u, 0xffffu },
        { h2, 1u, 0x55aau, 0xffffu },
    };
    assert(hwobj_tx_run(ops, 2u, 10, true) == 2);
    assert(hwobj_tx_run(ops, 2u, 10, false) == 2);
    ops[1].reg_idx = 99u; /* invalid -> whole tx rejected */
    assert(hwobj_tx_run(ops, 2u, 10, false) == -EINVAL);

    /* Result & event rings + revocation enforcement */
    assert(hwobj_record_result(h1, 0, 128u, 0u, 0u, 0u) == 0);
    struct hwobj_res res;
    assert(hwobj_pop_result(&res) == 0 && res.handle == h1 && res.actual_bytes == 128u);
    assert(hwobj_revoke(h1, 500u) == 0);
    assert(hwobj_open(h1, 12, false) == -ENODEV);
    struct hwobj_ev ev;
    int saw_rev = 0;
    while (hwobj_pop_event(&ev) == 0) if (ev.type == HWOBJ_EV_REVOKE) saw_rev = 1;
    assert(saw_rev == 1);
    assert(hwobj_close(h1, 10) == 0);

    /* §40 Userspace driver sessions + automatic PID cleanup */
    uint32_t sid = 0, sgen = 0, rval = 0;
    assert(udrv_sess_open(h2, 20, false, &sid, &sgen) == 0 && sgen >= 1u);
    assert(udrv_sess_pin_dma(sid, 20, 0x3fcb1000u, 256u) == 0);
    assert(udrv_sess_bind_clk_pwr(sid, 20, 10000000u, 50u) == 0);
    assert(udrv_sess_add_seq(sid, 20, 0u, 2u, 0x1122u) == 0); /* init */
    assert(udrv_sess_add_seq(sid, 20, 1u, 2u, 0x0000u) == 1); /* shutdown */
    assert(udrv_sess_run_phase(sid, 20, 0u) == 1);
    assert(udrv_sess_txrx(sid, 20, 2u, 0u, false, &rval) == 0 && rval == 0x1122u);
    assert(udrv_sess_run_phase(sid, 20, 2u) == 0); /* suspend */
    assert(udrv_sess_txrx(sid, 20, 2u, 0u, false, &rval) == -EAGAIN);
    assert(udrv_sess_run_phase(sid, 20, 3u) == 0); /* resume */
    assert(udrv_sess_run_phase(sid, 20, 4u) == 0); /* fault */
    assert(udrv_sess_run_phase(sid, 20, 5u) == 0); /* recover */
    assert(udrv_sess_txrx(sid, 20, 2u, 0x3344u, true, &rval) == 0 && rval == 0x3344u);
    hwobj_release_pid(20); /* runs shutdown sequence & frees session */
    assert(udrv_sess_close(sid, 20) == -ENOENT);

    /* §41 Board description, pin conflict validation & calibration */
    uint8_t var = 0, gpio = 0, fn = 0; uint32_t caps = 0, ucaps = 0, sd = 0, eff = 0, ck = 0; int32_t cv = 0;
    assert(board_select_variant(BOARD_ESP32S3_FH4R2) == 0);
    assert(board_get_variant(&var, &caps, &ucaps, &sd) == 0 && var == 0u && sd == 4u);
    assert(board_validate_pin(26u, 0u, false) == -EBUSY); /* flash pin protected */
    assert(board_validate_pin(0u, 0u, true) == 1); /* safe pull-up strap */
    assert(board_pin_alias_resolve(2u, &gpio, &fn) == 0 && gpio == 19u); /* USB D- */
    assert(board_set_cap_override(0x800u, 0x001u, &eff) == 0 && (eff & 0x800u) && !(eff & 0x001u));
    assert(board_cal_set(0u, 0x41444331u, -125) == 0);
    assert(board_cal_get(0u, &ck, &cv) == 0 && ck == 0x41444331u && cv == -125);

    /* §44 Execution sessions (finite, pre/post trigger, snapshot/restore, sync group) */
    uint32_t xs = 0, xs2 = 0, o0 = 0, o1 = 0;
    assert(hwsess_create(HWSESS_FINITE_CAP, h2, 0u, 3u, 0u, 30, &xs) == 0);
    assert(hwsess_step(xs, 30, 10, &o0, &o1) == 0 && o0 == 1u);
    struct hwobj_exec_snap sn;
    assert(hwsess_snap_save(xs, 30, &sn) == 0);
    assert(hwsess_step(xs, 30, 20, &o0, &o1) == 0 && o0 == 2u);
    assert(hwsess_snap_restore(&sn, 30) == 0);
    assert(hwsess_step(xs, 30, 30, &o0, &o1) == 0 && o0 == 2u); /* rolled back count */
    assert(hwsess_step(xs, 30, 40, &o0, &o1) == 1 && o0 == 3u); /* completed */
    assert(hwsess_destroy(xs, 30) == 0);

    assert(hwsess_create(HWSESS_TRIGGERED, h2, 0u, 0u, 0x80000000u, 30, &xs) == 0);
    assert(hwsess_step(xs, 30, INT32_MIN, &o0, &o1) == 1);
    assert(hwsess_destroy(xs, 30) == 0);
    assert(hwsess_create(HWSESS_PREPOST_TRIG, h2, 0u, 2u, 100u, 30, &xs) == 0);
    assert(hwsess_step(xs, 30, 50, &o0, &o1) == 0);
    assert(hwsess_step(xs, 30, 120, &o0, &o1) == 0); /* armed -> triggered, 2 post left */
    assert(hwsess_step(xs, 30, 10, &o0, &o1) == 0);  /* 1 post left */
    assert(hwsess_step(xs, 30, 10, &o0, &o1) == 1);  /* done */
    assert(hwsess_destroy(xs, 30) == 0);

    assert(hwsess_create(HWSESS_SYNC_ACQ_GRP, h2, 7u, 0u, 0u, 30, &xs) == 0);
    assert(hwsess_create(HWSESS_SYNC_ACQ_GRP, h2, 7u, 0u, 0u, 30, &xs2) == 0);
    assert(hwsess_step(xs, 30, 1, &o0, &o1) == 0 && o1 == 2u); /* 2 peers in group 7 */
    hwobj_release_pid(30);

    printf("[PASS] hw_obj unified objects, udrv sessions, board desc, exec sessions\n");
    return 0;
}
