/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include "../kernel/fs/lfs_port.c"

static uint8_t disk[CONFIG_FS_SIZE];
static struct thread thread = { .tid = 1, .cpumask = 3 };
static unsigned core = 1, programs, erases;
static size_t storage, limit = SIZE_MAX;
static bool fail_program, fail_affinity, fail_lock;

struct thread *current_thread(void) { return &thread; }
struct proc *proc_current(void) { return NULL; }
unsigned smp_online_count(void) { return 2; }
int cpu_id(void) { return (int)core; }
void sched_yield(void) { assert(thread.cpumask == 1); core = 0; }
int thread_set_affinity(int tid, uint32_t mask)
{
    assert(tid == thread.tid);
    if (fail_affinity) return -EBUSY;
    thread.cpumask = mask;
    return 0;
}
void mutex_init_named(struct mutex *m, const char *name, bool recursive, uint8_t ceiling)
{
    memset(m, 0, sizeof(*m));
    m->recursive = recursive;
}
int mutex_lock_timeout(struct mutex *m, ktime_t timeout)
{
    if (fail_lock) return -EDEADLK;
    assert(!m->recursion || m->recursive);
    m->recursion++;
    return 0;
}
void mutex_unlock(struct mutex *m) { assert(m->recursion); m->recursion--; }
uint32_t arch_irq_save(void) { return 0; }
void arch_irq_restore(uint32_t flags) {}
void arch_cpu_relax(void) {}
uint32_t arch_xchg32(volatile uint32_t *p, uint32_t v) { return __sync_lock_test_and_set(p, v); }
void *kmalloc(size_t n, uint32_t flags) { return malloc(n); }
void *kzalloc(size_t n, uint32_t flags) { return calloc(1, n); }
void kfree(void *p) { free(p); }
int klog(int level, const char *tag, const char *fmt, ...) { return 0; }
bool rgroup_check_storage(int id, size_t n) { assert(fs_lock.recursion); return n <= limit && storage <= limit - n; }
void rgroup_charge_storage(int id, ssize_t n) { assert(fs_lock.recursion); storage += n; }
int vfs_mount(const char *path, const struct vfs_ops *ops, void *priv) { return 0; }
size_t strlcpy(char *dst, const char *src, size_t n)
{
    size_t len = strlen(src);
    if (n) { size_t cp = MIN(n - 1, len); memcpy(dst, src, cp); dst[cp] = 0; }
    return len;
}
static uint8_t *flash_ptr(uint32_t addr, size_t n)
{
    assert(core == 0 && thread.cpumask == 1 && fs_lock.recursion);
    assert(addr >= CONFIG_FS_ADDR && n <= sizeof(disk) && addr - CONFIG_FS_ADDR <= sizeof(disk) - n);
    return disk + addr - CONFIG_FS_ADDR;
}
int flash_read(uint32_t addr, void *buf, size_t n)
{
    memcpy(buf, flash_ptr(addr, n), n);
    return 0;
}
int flash_write(uint32_t addr, const void *buf, size_t n)
{
    uint8_t *p = flash_ptr(addr, n);
    if (fail_program) return -EIO;
    for (size_t i = 0; i < n; i++) {
        uint8_t value = ((const uint8_t *)buf)[i];
        assert((p[i] & value) == value);
        p[i] &= value;
    }
    programs++;
    return 0;
}
int flash_erase_sector(uint32_t addr)
{
    memset(flash_ptr(addr, FLASH_SECTOR_SIZE), 0xff, FLASH_SECTOR_SIZE);
    erases++;
    return 0;
}

int main(void)
{
    memset(disk, 0xff, sizeof(disk));
    mutex_init_named(&fs_lock, "littlefs", true, 0);
    assert(lfs_format(&g_lfs, &lfs_cfg) == 0);
    assert(lfs_mount(&g_lfs, &lfs_cfg) == 0);
    lfs_mounted = true;
    assert(lfs_mkdir(&g_lfs, "/etc") == 0);
    assert(thread.cpumask == 3 && fs_lock.recursion == 0);
    /* Nested callbacks retain the outer pin, including CPU0 entry with mask=3. */
    assert(bd_lock(&lfs_cfg) == 0 && bd_lock(&lfs_cfg) == 0);
    assert(thread.cpumask == 1 && fs_lock.recursion == 2);
    assert(bd_unlock(&lfs_cfg) == 0 && thread.cpumask == 1);
    assert(bd_unlock(&lfs_cfg) == 0 && thread.cpumask == 3);
    fail_affinity = true;
    assert(bd_lock(&lfs_cfg) < 0 && fs_lock.recursion == 0 && thread.cpumask == 3);
    fail_affinity = false;
    fail_lock = true;
    assert(bd_lock(&lfs_cfg) < 0 && fs_lock.recursion == 0);
    fail_lock = false;

    assert(bd_lock(&lfs_cfg) == 0);
    lfs_owner_set("/file", 1);
    lfs_owner_save();
    assert(!lfs_owner_dirty);
    unsigned before = programs + erases;
    lfs_owner_set("/file", 1);
    lfs_owner_clear("/absent");
    lfs_owner_save();
    assert(programs + erases == before);
    lfs_owner_set("/file", 2);
    fail_program = true;
    lfs_owner_save();
    assert(lfs_owner_dirty);
    fail_program = false;
    lfs_owner_save();
    assert(!lfs_owner_dirty);
    assert(bd_unlock(&lfs_cfg) == 0);
    memset(lfs_owners, 0, sizeof(lfs_owners));
    lfs_owner_load();
    assert(lfs_owner_lookup("/file", 0) == 2);

    struct vfs_file f = { .flags = DYAD_O_RDWR | DYAD_O_CREAT | DYAD_O_APPEND };
    assert(lfs_open_v(NULL, &f, "/file", f.flags, 0) == 0);
    assert(lfs_write_v(&f, "abcd", 4) == 4 && storage == 4);
    assert(lfs_lseek_v(&f, 100, DYAD_SEEK_SET) == 100);
    assert(lfs_write_v(&f, "ef", 2) == 2 && storage == 6);
    limit = 6;
    assert(lfs_write_v(&f, "x", 1) == -ENOSPC && storage == 6);
    assert(lfs_write_v(&f, NULL, 0) == 0);
    assert(lfs_lseek_v(&f, 0, DYAD_SEEK_SET) == 0);
    char buf[6];
    assert(lfs_read_v(&f, buf, sizeof(buf)) == sizeof(buf) && memcmp(buf, "abcdef", sizeof(buf)) == 0);
    assert(lfs_close_v(&f) == 0);
    assert(lfs_unlink_v(NULL, "/file") == 0 && storage == 0);
    assert(thread.cpumask == 3 && fs_lock.recursion == 0);
    /* Mount a filesystem created with the previous cache size, then verify
     * sequential data across cache and erase-block boundaries. */
    assert(lfs_unmount(&g_lfs) == 0);
    struct lfs_config old_cfg = lfs_cfg;
    old_cfg.cache_size = 256;
    assert(lfs_mount(&g_lfs, &old_cfg) == 0);
    uint8_t old_buf[256];
    struct lfs_file_config old_file_cfg = { .buffer = old_buf };
    lfs_file_t old_file;
    assert(lfs_file_opencfg(&g_lfs, &old_file, "/old", LFS_O_WRONLY | LFS_O_CREAT, &old_file_cfg) == 0);
    assert(lfs_file_write(&g_lfs, &old_file, "legacy", 6) == 6);
    assert(lfs_file_close(&g_lfs, &old_file) == 0);
    assert(lfs_unmount(&g_lfs) == 0);
    assert(lfs_mount(&g_lfs, &lfs_cfg) == 0);
    limit = SIZE_MAX;
    f.flags = DYAD_O_RDONLY;
    assert(lfs_open_v(NULL, &f, "/old", f.flags, 0) == 0);
    assert(lfs_read_v(&f, buf, sizeof(buf)) == sizeof(buf) && memcmp(buf, "legacy", sizeof(buf)) == 0);
    assert(lfs_close_v(&f) == 0);
    static uint8_t tx[8193], rx[8193];
    for (size_t i = 0; i < sizeof(tx); i++) tx[i] = (uint8_t)(i ^ (i >> 8));
    f.flags = DYAD_O_RDWR | DYAD_O_CREAT;
    assert(lfs_open_v(NULL, &f, "/bulk", f.flags, 0) == 0);
    before = programs;
    for (size_t i = 0; i < sizeof(tx);) {
        size_t n = MIN(sizeof(tx) - i, 1536u);
        assert(lfs_write_v(&f, tx + i, n) == (ssize_t)n);
        i += n;
    }
    assert(lfs_close_v(&f) == 0);
    assert(programs - before < 32u);
    f.flags = DYAD_O_RDONLY;
    assert(lfs_open_v(NULL, &f, "/bulk", f.flags, 0) == 0);
    for (size_t i = 0; i < sizeof(rx);) {
        size_t n = MIN(sizeof(rx) - i, 511u);
        assert(lfs_read_v(&f, rx + i, n) == (ssize_t)n);
        i += n;
    }
    assert(memcmp(tx, rx, sizeof(tx)) == 0);
    assert(lfs_close_v(&f) == 0);
    puts("[PASS] LittleFS transaction nesting, CPU pinning, owner persistence, append, quota, cache migration and bulk I/O");
}
