/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <dyad/app.h>

static uint32_t running, waiting;

static void run_on_cpu1(void *arg)
{
    (void)arg;
    __atomic_store_n(&running, 1, __ATOMIC_RELEASE);
    for (;;) __asm__ volatile("nop");
}

static void wait_on_cpu0(void *arg)
{
    __atomic_store_n(&waiting, 1, __ATOMIC_RELEASE);
    (void)dyad_kobj_wait((int)(uintptr_t)arg, 60000000);
}

int main(int argc, char **argv)
{
    const struct dyad_thread_attr cpu0 = { .cpumask = 1, .prio = 8, .stack_size = 4096 };
    const struct dyad_thread_attr cpu1 = { .cpumask = 2, .prio = 8, .stack_size = 4096 };
    int handle = dyad_kobj_create(DYAD_KOBJ_EVENT, 0, 0);
    if (handle < 0) return 1;
    int runner = dyad_thread_create(run_on_cpu1, NULL, &cpu1);
    int waiter = dyad_thread_create(wait_on_cpu0, (void *)(uintptr_t)handle, &cpu0);
    if (runner < 0 || waiter < 0) return 2;
    while (!__atomic_load_n(&running, __ATOMIC_ACQUIRE) ||
           !__atomic_load_n(&waiting, __ATOMIC_ACQUIRE)) dyad_yield();
    dyad_klog(DYAD_LOG_INFO, "proc_exit_probe ready");
    if (argc && argv[0][0] == 'r') {
        (void)dyad_thread_join(runner, NULL);
        return 3;
    }
    return 17;
}
