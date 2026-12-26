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

int main(void)
{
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
