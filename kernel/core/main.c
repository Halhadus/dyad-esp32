/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <dyad/kernel.h>
#include <dyad/log.h>
#include <dyad/trace.h>
#include <dyad/mm.h>
#include <dyad/irq.h>
#include <dyad/time.h>
#include <dyad/sched.h>
#include <dyad/proc.h>
#include <dyad/power.h>
#include <dyad/vfs.h>
#include <dyad/xipfs.h>
#include <dyad/block.h>
#include <dyad/devmodel.h>
#include <dyad/rgroup.h>
#include <dyad/accel.h>
#include <dyad/ipc.h>
#include <dyad/host.h>
#include <dyad/flash.h>
#include <dyad/buf_owner.h>
#include <dyad/io_async.h>
#include <dyad/res_broker.h>
#include <dyad/profiler.h>
#include <dyad/supervisor.h>
#include <dyad/sec_policy.h>
#include <dyad/crypto_svc.h>
#include <dyad/wifi_ble_abi.h>
#include <dyad/sys_diag.h>
#include "otg.h"

extern char _heap_internal_start[];
extern char _heap_internal_end[];
extern initcall_t _initcall_start[];
extern initcall_t _initcall_end[];

extern int arch_pms_init(void);
extern void smp_boot_ap(void *stack_top);
extern void smp_mark_ap_online(void);
extern void smp_init_local(void);
extern void uart0_init(void);
extern void usb_cdc_init(void);
extern void wdt_init(void);
extern void wdt_feed(void);
extern void button_poll(void);
extern void led_set_rgb(uint8_t r, uint8_t g, uint8_t b);

static uint8_t ap_stack[8192] __aligned(16);
static bool root_fs_ok;
static bool psram_ok;

static void run_initcalls(void)
{
    for (initcall_t *fn = _initcall_start; fn < _initcall_end; fn++) {
        if (*fn) {
            int r = (*fn)();
            if (r < 0)
                klog_warn("init", "initcall %p returned %d", (void *)*fn, r);
        }
    }
}

#if CONFIG_XIP_SELFTEST
static const volatile uint32_t xip_data[] __attribute__((section(".xip.rodata"))) =
    { 0x285109e7u, 0xda72b314u };

static uint32_t __attribute__((section(".xip.text"), noinline)) xip_check(void)
{
    return xip_data[0] ^ xip_data[1];
}
#endif

static void boot_worker(void *arg)
{
    (void)arg;
    bool safe_mode = (g_boot_info.flags & BOOTF_SAFE_MODE) != 0;
#if CONFIG_XIP_SELFTEST
    if (xip_check() != 0xf223baf3u) panic("XIP test failed");
    klog_info("boot", "XIP code and read-only data self-test passed");
#endif
    klog_info("dyad", "%s %s online (cpus=%u kworkers=0x%x flags=0x%x rst=%u psram=%s)",
            DYAD_NAME, DYAD_VERSION, smp_online_count(),
            (unsigned)kworker_online_mask(),
            (unsigned)g_boot_info.flags,
            (unsigned)g_boot_info.reset_reason,
            psram_ok ? (psram_is_octal() ? "octal" : "quad") : "none");
    if (safe_mode) {
        klog_warn("boot", "SAFE MODE active (GPIO0 held): PSRAM, World 1, and autostart skipped; 80 MHz cap");
        power_ctl(DYAD_PWR_SET_MAX_MHZ, 80);
    }
    led_set_rgb(0, 16, 48);

    if (root_fs_ok) {
        int sr = sup_load_config("/etc/services.cfg");
        if (sr < 0 && sr != -ENOENT)
            klog_warn("sup", "failed to load /etc/services.cfg (%d)", sr);
        int hr = hib_recover_boot();
        if (hr < 0)
            klog_warn("hib", "hibernation recovery failed (%d)", hr);
        if (!safe_mode) {
            int ar = autostart_run("/etc/autostart");
            if (ar < 0 && ar != -ENOENT)
                klog_warn("autostart", "failed to read /etc/autostart (%d)", ar);
            else if (ar > 0)
                klog_info("autostart", "launched %d entr%s", ar, ar == 1 ? "y" : "ies");
        }
    }
    {
        extern int rng_fill(void *buf, size_t len);
        uint32_t seed[4] = { 0 };
        if (rng_fill(seed, sizeof(seed)) == 0) {
            int ok_cnt = 0;
            for (int i = 0; i < 4; i++) {
                if (csvc_entropy_add(seed[i]) == 0) ok_cnt++;
            }
            explicit_bzero(seed, sizeof(seed));
            if (ok_cnt < 4)
                klog_warn("crypto", "partial boot entropy seed (%d/4)", ok_cnt);
        } else {
            klog_warn("crypto", "hardware RNG seed unavailable at boot");
        }
    }

    unsigned tick_div = 0;
    ktime_t last_prof_us = ktime_get_us();
    for (;;) {
        wdt_feed();
        hrtimer_poll();
        if (kworker_online_mask() == 0u) work_poll();
        if (rcu_pending_count() > 0u) (void)rcu_drain();
        if ((tick_div % 25u) == 0u) {
            power_poll_dvfs();
            sched_balance_tick();
        }
        if ((tick_div % 100u) == 0u) {
            mm_zone_update();
            uint8_t avg_load = (uint8_t)((sched_cpu_load(0) + sched_cpu_load(1)) / 2u);
            uint8_t mp = mm_pressure_pct();
            qos_update_overload(avg_load, mp);
            (void)rb_pressure_mitigate(avg_load, mp, 0u);
            (void)mm_tier_step(4u, 0u);
            proc_wdt_check_all();
            {
                ktime_t now_us = ktime_get_us();
                uint32_t dt_us = (now_us > last_prof_us) ? (uint32_t)(now_us - last_prof_us) : 0u;
                last_prof_us = now_us;
                struct proc *cp = proc_current();
                if (cp && dt_us > 0u) prof_pid_record(cp->pid, dt_us);
            }
            {
                extern int ulp_poll_wake_event(uint32_t *arg0_out, uint32_t *arg1_out);
                uint32_t u0 = 0, u1 = 0;
                if (ulp_poll_wake_event(&u0, &u1) == 1) {
                    (void)hwev_emit(HWEV_SRC_ULP, u0);
                    if (u1 != 0u) (void)hwev_emit(HWEV_SRC_ULP, u1);
                }
            }
        }
        if ((tick_div % 10000u) == 0u && tick_div > 0u) {
            extern int rng_fill(void *buf, size_t len);
            uint32_t w = 0;
            if (rng_fill(&w, sizeof(w)) == 0) {
                (void)csvc_entropy_add(w);
                explicit_bzero(&w, sizeof(w));
            }
        } else if ((tick_div % 1000u) == 0u && !csvc_entropy_ready()) {
            extern int rng_fill(void *buf, size_t len);
            uint32_t seed[4] = { 0 };
            if (rng_fill(seed, sizeof(seed)) == 0) {
                for (int i = 0; i < 4; i++) (void)csvc_entropy_add(seed[i]);
                explicit_bzero(seed, sizeof(seed));
            }
        }
        if ((tick_div % 10u) == 0u) io_async_tick();
        if ((tick_div % 500u) == 0u) irq_balance();
        if ((tick_div % 1000u) == 0u) (void)thermal_read_c10();
        if ((tick_div % 50u) == 0u) {
            (void)sup_poll_restarts();
            if (usb_otg_get_role() == 1u /* DYAD_USB_ROLE_HOST */) {
                extern int usb_host_hotplug_service(void);
                (void)usb_host_hotplug_service();
            }
        }
        tick_div++;
        pm_runtime_poll();
        button_poll();
        host_poll();
        usb_otg_poll();
        sched_sleep_us(1000);
    }
}

void ap_main(void)
{
    irq_init_local();
    smp_init_local();
    time_init_local();
    smp_mark_ap_online();
    sched_start_ap();
}

void kernel_main(void)
{
    uart0_init();
    usb_cdc_init();
    boot_info_init();
    crash_dump_init();
    trace_init();
    bool safe_mode = (g_boot_info.flags & BOOTF_SAFE_MODE) != 0;

    heap_init();
    heap_add_region(_heap_internal_start,
                    (size_t)(_heap_internal_end - _heap_internal_start),
                    MEM_INTERNAL | MEM_DMA | MEM_KERNEL);
    /* Reserve only the static writable span of the immutable XIP catalog. */
    const uintptr_t heap2 = APP_XIP_DRAM_BASE + xipfs_ram_reserved();
    heap_add_region((void *)heap2, APP_XIP_DRAM_LIMIT - heap2,
                    MEM_INTERNAL | MEM_DMA | MEM_KERNEL);
    slab_init();
    mm_adv_init();
    dyad_buf_init();
    io_async_init();
    rb_init();
    prof_init();
    sup_init();
    lockdep_init();
    sysev_init();
    sec_init();
    csvc_init();
    wl_init();
    irq_init();
    wq_sys_init();
    time_init();
    hrtimer_init();
    smp_init_local();
    klog_info("dyad", "booting %s %s (kernel=0x%06x stage0=%u rst=%u log_mode=%d)",
            DYAD_NAME, DYAD_VERSION, (unsigned)g_boot_info.kernel_addr,
            (unsigned)g_boot_info.stage0_version, (unsigned)g_boot_info.reset_reason,
            klog_get_mode());
#if CONFIG_ALLOW_UNSIGNED_APPS
    klog_warn("dyad", "CONFIG_ALLOW_UNSIGNED_APPS=1: unsigned ELF execution enabled");
#endif
    if (crash_dump_present())
        klog_warn("crash", "previous crash recorded (read /proc/last_panic or run 'crash')");

    power_init();
    thermal_init();
    wdt_init();
    rgroup_init();
    qos_init();
    dm_init();
    accel_init();
    blk_init();
    ipc_init();

    if (!safe_mode) {
        int psram_status = psram_init();
        if (psram_status == 0) {
            psram_ok = true;
            heap_add_region(psram_base(), psram_size(), MEM_PSRAM | MEM_KERNEL);
            mm_zone_update();
            klog_info("mm", "%s PSRAM %u KiB @ %u MHz (exec=%d)",
                    psram_is_octal() ? "octal" : "quad",
                    (unsigned)(psram_size() / 1024u),
                    (unsigned)psram_freq_mhz(),
                    psram_exec_available() ? 1 : 0);
        } else if (CONFIG_OCTAL_PSRAM || CONFIG_QUAD_PSRAM) {
            klog_warn("mm", "PSRAM initialization failed (%d)", psram_status);
        }
    }

    flash_init();
    vfs_init();
    devfs_init();
    procfs_init();
    if (xipfs_init() < 0) klog_err("fs", "flash XIP catalog unavailable");
    run_initcalls();
    dm_probe_all();
    kobj_init();
    sched_init();
    root_fs_ok = (lfs_mount_root() == 0);
    if (!root_fs_ok) klog_warn("fs", "root filesystem unavailable");
    host_init();

    bool world_ok = false;
    if (!safe_mode && CONFIG_WORLD1) {
        int protection = arch_world_init();
        if (protection < 0) klog_warn("pms", "World 1 unavailable (%d)", protection);
        else world_ok = true;
    } else if (CONFIG_PMS_KERNEL_TEXT) {
        int pms = arch_pms_init();
        if (pms < 0) klog_warn("pms", "kernel text protection unavailable (%d)", pms);
        else klog_info("pms", "SRAM kernel text protection locked");
    }

    /* Only boot-time ownership changes: no live process can reference these ranges. */
    if (!world_ok) {
        if (!CONFIG_WORLD1) klog_info("pms", "World 1 disabled");
        extern bool proc_fixed_stacks_reserved;
        proc_fixed_stacks_reserved = false;
        heap_add_region((void *)(uintptr_t)0x3fcd8000u, 0x8000u,
                        MEM_INTERNAL | MEM_DMA | MEM_KERNEL);
        if (!CONFIG_PMS_KERNEL_TEXT) {
            elf_sram_pool_lockout(true);
            heap_add_region((void *)(uintptr_t)APP_SRAM_D_ALIAS_BASE, APP_IRAM_POOL_SIZE,
                            MEM_INTERNAL | MEM_DMA | MEM_IRAM | MEM_KERNEL);
            klog_info("mm", "shared internal executable/data SRAM enabled");
        }
        mm_zone_update();
    }

    smp_boot_ap(ap_stack + sizeof(ap_stack));
    kworker_init();

    if (proc_start_reaper() < 0)
        panic("failed to create process reaper");
    if (!kthread_create("init", boot_worker, NULL, 6144, 31, 1u))
        panic("failed to create init thread");
    sched_start();
}
