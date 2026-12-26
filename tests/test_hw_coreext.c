/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <assert.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define HOST_TEST 1
#include <dyad/hw_coreext.h>

void *kzalloc(size_t n, uint32_t fl) { (void)fl; return calloc(1, n); }
void kfree(void *p) { free(p); }
uint32_t arch_irq_save(void) { return 0; }
void arch_irq_restore(uint32_t s) { (void)s; }
void arch_cpu_relax(void) {}
uint32_t arch_xchg32(volatile uint32_t *p, uint32_t v) { uint32_t o = *p; *p = v; return o; }

int main(void)
{
    uint32_t id = 0, o0 = 0, o1 = 0;
    uint64_t u64 = 0;
    bool b = false;

    assert(hwcx_opctx_open(1, 0x3, 500, 10, &id) == 0 && id == 1);
    assert(hwcx_xcore_call(1, 7, 42, &o0) == 0 && o0 == 1);
    assert(hwcx_xcore_call(2, 7, 42, &o0) == -EINVAL);
    assert(hwcx_sched_contract(0x5, 100, 150, &b) == 0 && b);
    assert(hwcx_buf_alloc(256, 32, 16, true, &o0) == 0 && o0 == 1);
    assert(hwcx_simd_cfg(2, true, 100, &u64) == 0 && u64 == 100);
    assert(hwcx_graph_op(0, 1, 0, 0, 1, &o0) == 0 && o0 == 1);
    assert(hwcx_graph_op(1, 0, 0, 0, 0, &o0) == 0 && o0 == 1);
    assert(hwcx_mm_alloc_adv(512, 32, 1, true, true, &id) == 0);
    assert(hwcx_mm_export_loan(id, 0, 11, &o0) == 0 && o0 == 1);
    assert(hwcx_mm_export_loan(id, 1, 0, &o0) == 0 && o0 == 2);
    assert(hwcx_mm_tier_eval(id, 12, 200, &o0, &b) == 0 && b);
    assert(hwcx_mm_sg_ring(4, 1024, &o0) == 0);
    assert(hwcx_dma_adv(1, 0, 64, 4, &o0) == 0 && o0 == 4);
    assert(hwcx_aio_sg(2, 128, 3, &o0) == 0 && o0 == 1);
    assert(hwcx_irq_caps(5, &o0) == 0 && o0 == 0xfu);
    assert(hwcx_gpio_cfg_adv(4, 1, 0, true, false, 3) == 0);
    assert(hwcx_gpio_route(4, 10, false, 0, 10, &o0) == 0 && o0 == 1);
    assert(hwcx_gpio_edge_push(4, 1234, 1, 50, &o0) == 0 && o0 == 1);
    assert(hwcx_clk_info(0, &o0, &o1) == 0 && o0 == 0x7u);
    assert(hwcx_clk_cal(0, -12, 4, &o0) == 0 && o0 == 1);
    assert(hwcx_rst_verify(1, &b, &o0) == 0 && b && o0 == 1);
    assert(hwcx_tmr_caps(0, &o0, &o1) == 0 && o1 == 1);
    assert(hwcx_tmr_ctl(0, 0, 10, 1, true, &o0) == 0);
    assert(hwcx_tmr_evt(0, 500, 15, false, &o0) == 0 && o0 == 1);
    assert(hwcx_rt_pi_op(0, 2, 30, 1, &o0) == 0 && o0 == 30);
    assert(hwcx_sync_adv(0, 1, 8, 10, &o0) == 0 && o0 == 8);
    assert(hwcx_udev_op(0, 1, 0x3, 0x7, 10, &o0) == 0);
    assert(hwcx_board_desc(1, 0, 0x42, &o0, &o1) == 0 && o0 == 0x42);
    hwcx_release_pid(10);
    printf("[PASS] hw_coreext (§1-§10, §36-§41 final extensions)\n");
    return 0;
}
