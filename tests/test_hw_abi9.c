/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <assert.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>

#define HOST_TEST 1
#include <dyad/hw_abi9.h>

void *kzalloc(size_t n, uint32_t fl) { (void)fl; return calloc(1, n); }
void kfree(void *p) { free(p); }
uint32_t arch_irq_save(void) { return 0; }
void arch_irq_restore(uint32_t s) { (void)s; }
void arch_cpu_relax(void) {}
uint32_t arch_xchg32(volatile uint32_t *p, uint32_t v) { uint32_t o = *p; *p = v; return o; }

int main(void)
{
    uint32_t o0 = 0, o1 = 0;
    bool b = false;

    assert(hab_xtensa_win(0, 0xf, 1000, 0x1, 0, &o0) == 0 && o0 == 1000);
    assert(hab_xtensa_win(2, 0xf, 1000, 0x1, 0, &o0) == -EINVAL);
    assert(hab_mem_policy(1, 1, true, true, &o0) == 0 && o0 == 1);
    assert(hab_negotiate(0x7, 0x2, true, true, &o0, &b) == -EOPNOTSUPP);
    assert(hab_negotiate(0x7, 0x2, false, true, &o0, &b) == 0 && o0 == 0x5 && b);
    assert(hab_qos_reneg(1, 10, 20, &o0) == 0 && o0 == 15);
    assert(hab_sublease(1, 10, 11, 2, &o0) == 0 && o0 == 1);
    assert(hab_epoch_replay(1, 5, &o0, &b) == 0 && b);
    assert(hab_epoch_replay(1, 5, &o0, &b) == -EAGAIN && !b);
    assert(hab_buf_view(1, 2, 0, 128, true, &o0) == 0);
    assert(hab_buf_credit(0, -4, &o0, &o1) == 0 && o0 == 4);
    assert(hab_buf_credit(0, -5, &o0, &o1) == -EAGAIN);
    assert(hab_timing_cfg(0, 20, 4, -5, 100, &o0) == 0 && o0 == 2);
    assert(hab_trigger_rearm(0, 1000, 50, &o0) == 0 && o0 == 1);
    assert(hab_gpio_elec(3, 0x7, true, true, 10, &o0) == 0);
    assert(hab_gpio_elec(3, 0x7, true, true, 11, &o0) == -EBUSY);
    assert(hab_analog_quiet(50, 2, true, &o0) == 0 && o0 == 1);
    assert(hab_manifest_admit(1, 0x3, 0x4, &o0, &o1) == 0 && o0 == 0x7 && o1 == 0);
    assert(hab_manifest_admit(1, 0x10000, 0, &o0, &o1) == -EOPNOTSUPP && o1 == 0x10000);
    assert(hab_ring_submit(4, 1, &o0, &o1) == 0 && o0 == 4 && o1 == 4);
    assert(hab_raw_bridge(1, 0, 0, 10, &o0) == 0 && o0 == 1);
    hab_release_pid(10);
    assert(hab_gpio_elec(3, 0x7, true, true, 11, &o0) == 0);
    printf("[PASS] hw_abi9 (§9.1-§9.8 ABI, negotiation, lifecycle, data plane, timing, analog)\n");
    return 0;
}
