/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <dyad/kernel.h>
#include <dyad/vfs.h>
#include <dyad/mm.h>
#include <dyad/power.h>
#include <dyad/time.h>
#include <dyad/proc.h>
#include <dyad/xipfs.h>
#include <dyad/sched.h>
#include <dyad/log.h>
#include <dyad/trace.h>
#include <dyad/irq.h>
#include <dyad/gdma.h>
#include <dyad/accel.h>
#include <dyad/rgroup.h>
#include <dyad/devmodel.h>
#include <dyad/ipc.h>
#include <dyad/block.h>
#include <dyad/sync.h>
#include <dyad/profiler.h>
#include <dyad/sys_diag.h>
#include <dyad/hwcap.h>
#include <dyad/hw_session.h>
#include <dyad/cap_core.h>

extern int thermal_format(char *buf, size_t n);
extern int mm_format_zones(char *buf, size_t n);

static const char *const proc_entries[] = {
    "version", "meminfo", "cpuinfo", "uptime", "last_panic",
    "heap", "slab", "ps", "log", "trace", "stats", "irqs",
    "dma", "accel", "rgroups", "qos", "timers", "devices",
    "buses", "pm", "thermal", "locks", "zones", "ipc", "blk", "mounts", "prof", "health", "hwcap", "sessions", "caps"
};

static bool proc_entry_exists(const char *path)
{
    for (size_t i = 0; i < ARRAY_SIZE(proc_entries); i++)
        if (!strcmp(path, proc_entries[i])) return true;
    return false;
}

static int procfs_open(struct vfs_mount *m, struct vfs_file *f, const char *path, int flags, int mode)
{
    (void)m; (void)mode;
    if (!path || !path[0] || !strcmp(path, "/")) {
        f->is_dir = true;
        strlcpy(f->path, "/", sizeof(f->path));
        return 0;
    }
    if (flags & DYAD_O_DIRECTORY) return -ENOTDIR;
    if ((flags & DYAD_O_ACCMODE) != DYAD_O_RDONLY ||
        (flags & (DYAD_O_CREAT | DYAD_O_TRUNC | DYAD_O_APPEND))) return -EROFS;
    if (!proc_entry_exists(path)) return -ENOENT;
    strlcpy(f->path, path, sizeof(f->path));
    return 0;
}

static ssize_t procfs_read(struct vfs_file *f, void *buf, size_t n)
{
    if (f->is_dir) return -EISDIR;
    if (f->pos < 0 || (n && !buf)) return -EINVAL;
    char *tmp = kmalloc(2048, MEM_KERNEL);
    if (!tmp) return -ENOMEM;
    int len = 0;
    if (strcmp(f->path, "version") == 0) {
        len = snprintf(tmp, 2048, "%s %s (%s)\n", DYAD_NAME, DYAD_VERSION, __DATE__);
    } else if (strcmp(f->path, "meminfo") == 0) {
        size_t px_bytes = 0, sp_free = 0, sp_total = 0;
        uint32_t px_count = 0;
        bool sp_reclaimed = false;
        psram_exec_stats(&px_bytes, &px_count);
        elf_sram_pool_stats(&sp_free, &sp_total, &sp_reclaimed);
        size_t xip_bytes;
        unsigned xip_count;
        xipfs_stats(&xip_bytes, &xip_count);
        len = snprintf(tmp, 2048,
            "InternalTotal: %u\nInternalFree: %u\nPsramTotal: %u\nPsramFree: %u\n"
            "PsramFreqMHz: %u\nPsramExecOk: %u\nPsramExecBytes: %u\nPsramExecCount: %u\n"
            "AppSramPoolTotal: %u\nAppSramPoolFree: %u\nAppSramReclaimed: %u\n"
            "FlashXipBytes: %u\nFlashXipCount: %u\nFlashXipRamReserved: %u\nFlashXipRamUsed: %u\n",
            (unsigned)heap_total_bytes(MEM_INTERNAL),
            (unsigned)heap_free_bytes(MEM_INTERNAL),
            (unsigned)heap_total_bytes(MEM_PSRAM),
            (unsigned)heap_free_bytes(MEM_PSRAM),
            (unsigned)psram_freq_mhz(),
            psram_exec_available() ? 1u : 0u,
            (unsigned)px_bytes,
            (unsigned)px_count,
            (unsigned)sp_total,
            (unsigned)sp_free,
            sp_reclaimed ? 1u : 0u, (unsigned)xip_bytes, xip_count,
            (unsigned)xipfs_ram_reserved(), (unsigned)elf_xip_ram_used());
    } else if (strcmp(f->path, "cpuinfo") == 0) {
        static const char *const gnames[] = { "perf", "ondemand", "powersave", "conservative", "loadutil", "userspace" };
        int gov = power_get_governor();
        len = snprintf(tmp, 2048,
            "Arch: xtensa-lx7\nCores: %u\nOnline: %u\nParked: %d\nFreqMHz: %u\nGovernor: %s\nLoad0: %u%%\nLoad1: %u%%\n",
            (unsigned)CONFIG_MAX_CORES, (unsigned)smp_online_count(), (int)smp_ap_parked(),
            (unsigned)power_get_cpu_mhz(), (gov >= 0 && gov < 6) ? gnames[gov] : "?",
            sched_cpu_load(0), sched_cpu_load(1));
    } else if (strcmp(f->path, "uptime") == 0) {
        uint64_t ms = ktime_get_ms();
        len = snprintf(tmp, 2048, "%u.%03u\n", (unsigned)(ms / 1000), (unsigned)(ms % 1000));
    } else if (strcmp(f->path, "last_panic") == 0) {
        len = crash_dump_format(tmp, 2048);
    } else if (strcmp(f->path, "heap") == 0) {
        struct dyad_heap_stats hi, hp;
        heap_stats(MEM_INTERNAL, &hi);
        heap_stats(MEM_PSRAM, &hp);
        len = snprintf(tmp, 2048,
            "internal: total=%u free=%u largest=%u\n"
            "psram:    total=%u free=%u largest=%u\n"
            "invalid_frees=%u double_frees=%u\n",
            (unsigned)hi.total_bytes, (unsigned)hi.free_bytes, (unsigned)hi.largest_free,
            (unsigned)hp.total_bytes, (unsigned)hp.free_bytes, (unsigned)hp.largest_free,
            (unsigned)hi.invalid_frees, (unsigned)hi.double_frees);
    } else if (strcmp(f->path, "slab") == 0) {
        struct dyad_slab_class_stat sc[8];
        size_t cnt = slab_stats(sc, ARRAY_SIZE(sc));
        for (size_t i = 0; i < cnt && len < 2047; i++) {
            size_t rem = 2048u - (size_t)len;
            int w = snprintf(tmp + len, rem,
                             "size=%u used=%u/%u spills=%u\n",
                             (unsigned)sc[i].obj_size, (unsigned)sc[i].used,
                             (unsigned)sc[i].total, (unsigned)sc[i].spills);
            if (w > 0) len += (size_t)w >= rem ? (int)rem - 1 : w;
        }
    } else if (strcmp(f->path, "ps") == 0) {
        struct dyad_thread_stat *ts = kmalloc(sizeof(*ts) * CONFIG_MAX_THREADS, MEM_KERNEL);
        if (!ts) { kfree(tmp); return -ENOMEM; }
        int cnt = sched_thread_list(ts, CONFIG_MAX_THREADS);
        len = snprintf(tmp, 2048, "TID CORE PRIO PI STATE HWM/STK NAME\n");
        for (int i = 0; i < cnt && len < 2047; i++) {
            size_t rem = 2048u - (size_t)len;
            int w = snprintf(tmp + len, rem,
                             "%3d %4u %2u/%-2u %2u %5u %u/%u %s\n",
                             ts[i].tid, (unsigned)ts[i].core,
                             (unsigned)ts[i].prio, (unsigned)ts[i].base_prio,
                             (unsigned)ts[i].pi_count, (unsigned)ts[i].state,
                             (unsigned)ts[i].stack_hwm, (unsigned)ts[i].stack_size,
                             ts[i].name);
            if (w > 0) len += (size_t)w >= rem ? (int)rem - 1 : w;
        }
        kfree(ts);
    } else if (strcmp(f->path, "log") == 0) {
        len = klog_format_stats(tmp, 2048);
    } else if (strcmp(f->path, "trace") == 0) {
        len = trace_format(tmp, 2048);
    } else if (strcmp(f->path, "stats") == 0) {
        len = sched_format_stats(tmp, 2048);
    } else if (strcmp(f->path, "irqs") == 0) {
        len = irq_format_stats(tmp, 2048);
    } else if (strcmp(f->path, "dma") == 0) {
        len = gdma_format_stats(tmp, 2048);
    } else if (strcmp(f->path, "accel") == 0) {
        len = accel_format(tmp, 2048);
    } else if (strcmp(f->path, "rgroups") == 0) {
        len = rgroup_format(tmp, 2048);
    } else if (strcmp(f->path, "qos") == 0) {
        len = qos_format(tmp, 2048);
    } else if (strcmp(f->path, "timers") == 0) {
        len = hrtimer_format(tmp, 2048);
    } else if (strcmp(f->path, "devices") == 0) {
        len = dm_format_devices(tmp, 2048);
    } else if (strcmp(f->path, "buses") == 0) {
        len = dm_format_buses(tmp, 2048);
    } else if (strcmp(f->path, "pm") == 0) {
        len = power_format(tmp, 2048);
    } else if (strcmp(f->path, "thermal") == 0) {
        len = thermal_format(tmp, 2048);
    } else if (strcmp(f->path, "locks") == 0) {
        len = lock_prof_format(tmp, 2048);
    } else if (strcmp(f->path, "zones") == 0) {
        len = mm_format_zones(tmp, 2048);
    } else if (strcmp(f->path, "ipc") == 0) {
        len = ipc_format(tmp, 2048);
    } else if (strcmp(f->path, "blk") == 0) {
        len = blk_format(tmp, 2048);
    } else if (strcmp(f->path, "mounts") == 0) {
        len = vfs_mounts_format(tmp, 2048);
    } else if (strcmp(f->path, "prof") == 0) {
        len = prof_format(tmp, 2048);
    } else if (strcmp(f->path, "health") == 0) {
        len = sys_health_format(tmp, 2048);
    } else if (strcmp(f->path, "hwcap") == 0) {
        len = hwcap_format(tmp, 2048);
    } else if (strcmp(f->path, "sessions") == 0) {
        len = hws_format(tmp, 2048);
    } else if (strcmp(f->path, "caps") == 0) {
        len = cap_format(tmp, 2048);
    } else {
        kfree(tmp);
        return -ENOENT;
    }
    if (len < 0) { kfree(tmp); return len; }
    if ((size_t)len >= 2048u) len = 2047;
    if (f->pos >= (off_t)len) { kfree(tmp); return 0; }
    size_t cp = MIN(n, (size_t)len - (size_t)f->pos);
    memcpy(buf, tmp + f->pos, cp);
    f->pos += (off_t)cp;
    kfree(tmp);
    return (ssize_t)cp;
}

static int procfs_getdents(struct vfs_file *f, struct dyad_dirent *buf, size_t n)
{
    if (!f->is_dir) return -ENOTDIR;
    if (!buf || n < sizeof(*buf)) return -EINVAL;
    int max = (int)(n / sizeof(*buf));
    int written = 0;
    while (written < max && (size_t)f->pos < ARRAY_SIZE(proc_entries)) {
        size_t idx = (size_t)f->pos++;
        buf[written].d_ino = (uint32_t)(idx + 1);
        buf[written].d_reclen = sizeof(*buf);
        buf[written].d_type = DYAD_DT_REG;
        strlcpy(buf[written].d_name, proc_entries[idx], sizeof(buf[written].d_name));
        written++;
    }
    return written * (int)sizeof(*buf);
}

static int procfs_fstat(struct vfs_file *f, struct dyad_stat *st)
{
    if (!st) return -EINVAL;
    memset(st, 0, sizeof(*st));
    st->st_mode = f->is_dir ? DYAD_S_IFDIR : DYAD_S_IFREG;
    return 0;
}

static int procfs_stat(struct vfs_mount *m, const char *path, struct dyad_stat *st)
{
    (void)m;
    if (!st || !path) return -EINVAL;
    bool dir = !path[0] || !strcmp(path, "/");
    if (!dir && !proc_entry_exists(path)) return -ENOENT;
    memset(st, 0, sizeof(*st));
    st->st_mode = dir ? DYAD_S_IFDIR : DYAD_S_IFREG;
    return 0;
}

static off_t procfs_lseek(struct vfs_file *f, off_t off, int whence)
{
    if (whence == DYAD_SEEK_SET && off >= 0) return (f->pos = off);
    if (whence == DYAD_SEEK_CUR) {
        if ((off > 0 && f->pos > INT64_MAX - off) ||
            (off < 0 && (uint64_t)f->pos < (uint64_t)0 - (uint64_t)off)) return -EINVAL;
        return (f->pos += off);
    }
    return -EINVAL;
}

static const struct vfs_ops procfs_ops = {
    .open = procfs_open, .read = procfs_read, .lseek = procfs_lseek,
    .fstat = procfs_fstat, .stat = procfs_stat, .getdents = procfs_getdents
};

int procfs_init(void)
{
    return vfs_mount("/proc", &procfs_ops, NULL);
}
