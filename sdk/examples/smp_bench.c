/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <dyad/app.h>

static volatile uint32_t worker_sum[2];

static void worker(void *arg)
{
    uint32_t idx = (uint32_t)(uintptr_t)arg;
    uint32_t acc = 0;
    for (uint32_t i = 1; i <= 50000u; i++) acc += i ^ (idx + 1u);
    worker_sum[idx] = acc;
}

static unsigned local_core(void)
{
    uint32_t prid;
    __asm__ volatile("rsr.prid %0" : "=r"(prid) :: "memory");
    return (prid >> 13) & 1u;
}

int main(void)
{
    for (unsigned i = 0; i < 8u; i++) {
        unsigned target = local_core() ^ 1u;
        if (dyad_syscall(SYS_sched_setaffinity, 0, 1u << target, 0, 0, 0, 0) < 0 ||
            local_core() != target) {
            dyad_klog(DYAD_LOG_ERR, "smp_bench: self-affinity migration failed");
            return 4;
        }
    }
    if (dyad_syscall(SYS_sched_setaffinity, 0, 3u, 0, 0, 0, 0) < 0) return 4;
    dyad_klog(DYAD_LOG_INFO, "smp_bench: self-affinity PASS");
    volatile uintptr_t pc = (uintptr_t)&main;
    if (pc >= 0x40390000u && pc < 0x403a0000u)
        dyad_klog(DYAD_LOG_INFO, "smp_bench: SRAM executable");
    else if (pc >= 0x42080000u && pc < 0x42a00000u)
        dyad_klog(DYAD_LOG_INFO, "smp_bench: PSRAM executable");
    struct dyad_thread_attr a0 = { .cpumask = 1u, .prio = 8, .stack_size = 4096 };
    struct dyad_thread_attr a1 = { .cpumask = 2u, .prio = 8, .stack_size = 4096 };
    int t0 = dyad_thread_create(worker, (void *)0, &a0);
    int t1 = dyad_thread_create(worker, (void *)1, &a1);
    if (t0 < 0 || t1 < 0) {
        dyad_klog(DYAD_LOG_ERR, "smp_bench: thread_create failed");
        return 1;
    }
    if (dyad_thread_join(t0, NULL) < 0 || dyad_thread_join(t1, NULL) < 0) {
        dyad_klog(DYAD_LOG_ERR, "smp_bench: thread_join failed");
        return 2;
    }
    if (!worker_sum[0] || !worker_sum[1]) {
        dyad_klog(DYAD_LOG_ERR, "smp_bench: invalid result");
        return 3;
    }
    dyad_klog(DYAD_LOG_INFO, "smp_bench: PASS");
    return 0;
}
