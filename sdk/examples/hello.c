/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <dyad/app.h>

int main(void)
{
    struct dyad_sysinfo si;
    if (dyad_sysinfo(&si) < 0) return 1;
    dyad_klog(DYAD_LOG_INFO, "hello from userspace!");
    return (int)si.cpus;
}
