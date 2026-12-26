/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <dyad/app.h>

#ifndef PROBE_ID
#define PROBE_ID "a"
#endif

int main(void)
{
    if (dyad_syscall(SYS_sched_setaffinity, 0, 1u, 0, 0, 0, 0) < 0) return 1;
    dyad_syscall(SYS_yield, 0, 0, 0, 0, 0, 0);
    dyad_klog(DYAD_LOG_INFO, "preempt " PROBE_ID " start");
    for (unsigned i = 0; i < 12000000u; i++) __asm__ volatile("nop");
    dyad_klog(DYAD_LOG_INFO, "preempt " PROBE_ID " end");
    return 0;
}
