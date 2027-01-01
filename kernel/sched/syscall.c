/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <dyad/kernel.h>
#include <dyad/log.h>
#include <dyad/trace.h>
#include <uapi/dyad/syscall_nr.h>
#include <dyad/proc.h>
#include <dyad/sched.h>
#include <dyad/mm.h>
#include <dyad/vfs.h>
#include <dyad/time.h>
#include <dyad/power.h>
#include <dyad/ipc.h>
#include <dyad/rgroup.h>
#include <dyad/sec_policy.h>
#include <uapi/dyad/ioctl.h>

extern void dyad_reset(void);
extern void cache_sync_range(void *addr, size_t len, int flags);
extern int rng_fill(void *buf, size_t len);
extern int uio_wait_fd(int fd, uint32_t timeout_ms);
extern void panic(const char *fmt, ...);

static bool range_in(uintptr_t addr, size_t size, uintptr_t base, size_t span)
{
    return addr >= base && addr - base <= span && size <= span - (addr - base);
}

bool user_ptr_valid(const void *ptr, size_t size, bool write)
{
    if (!size) return true;
    uintptr_t addr = (uintptr_t)ptr;
    if (!addr || addr < 0x1000u || addr > UINTPTR_MAX - size) return false;
    struct proc *p = proc_current();
    if (!p) return false;
    if (p->protected)
        return range_in(addr, size, (uintptr_t)proc_protected_data(p->arena),
                        proc_static_size(p) + proc_user_stack_size(p));
    return true;
}

static int copy_from_user(void *dst, const void *src, size_t n)
{
    if (!n) return 0;
    if (!user_ptr_valid(src, n, false)) return -EFAULT;
    memcpy(dst, src, n);
    return 0;
}

static int copy_to_user(void *dst, const void *src, size_t n)
{
    if (!n) return 0;
    if (!user_ptr_valid(dst, n, true)) return -EFAULT;
    memcpy(dst, src, n);
    return 0;
}

static int copy_str_from_user(char *dst, const char *src, size_t max)
{
    if (!dst || !max || !src) return -EFAULT;
    size_t i = 0;
    while (i < max) {
        if (!user_ptr_valid(src + i, 1, false)) return -EFAULT;
        char ch = src[i];
        dst[i++] = ch;
        if (!ch) return (int)(i - 1);
    }
    dst[max - 1] = '\0';
    return -ENAMETOOLONG;
}

static bool protected_buffer(uint32_t addr, size_t size)
{
    struct proc *p = proc_current();
    size_t span = proc_static_size(p) + proc_user_stack_size(p);
    uintptr_t offset = addr - (uintptr_t)proc_protected_data(p->arena);
    return addr && offset < span && size <= span - offset;
}

static int protected_syscall(uint32_t nr, uint32_t a1, uint32_t a2, uint32_t a3)
{
    switch (nr) {
    case SYS_exit: case SYS_getpid: case SYS_getppid: case SYS_gettid: case SYS_yield:
        return 0;
    case SYS_nanosleep:
        return !(a1 & (_Alignof(struct dyad_timespec) - 1u)) &&
               protected_buffer(a1, sizeof(struct dyad_timespec)) ? 0 : -EFAULT;
    case SYS_clock_gettime:
        return !(a2 & (_Alignof(struct dyad_timespec) - 1u)) &&
               protected_buffer(a2, sizeof(struct dyad_timespec)) ? 0 : -EFAULT;
    case SYS_sysinfo:
        return !(a1 & (_Alignof(struct dyad_sysinfo) - 1u)) &&
               protected_buffer(a1, sizeof(struct dyad_sysinfo)) ? 0 : -EFAULT;
    case SYS_klog:
        return a3 <= 512 && protected_buffer(a2, a3) ? 0 : -EFAULT;
    default:
        return -EPERM;
    }
}

int syscall_dispatch(uint32_t nr, uint32_t a1, uint32_t a2, uint32_t a3,
                     uint32_t a4, uint32_t a5, uint32_t a6)
{
    (void)a5; (void)a6;
    struct proc *cur_p = proc_current();
    if (cur_p->protected) {
        int permission = protected_syscall(nr, a1, a2, a3);
        if (permission < 0) return permission;
    }
    if (nr < 128 && !(cur_p->syscall_allow_mask[nr >> 5] & BIT(nr & 31u)))
        return -EPERM;
#ifndef HOST_TEST
    if (!sec_syscall_allowed(cur_p->pid, nr)) {
        sec_audit_log(cur_p->pid, 0x53595300u | (nr & 0xffu), -EPERM);
        return -EPERM;
    }
    if ((nr == SYS_reboot || nr == SYS_power_ctl) && !sec_has_cap(cur_p->pid, DYAD_CAP_POWER)) {
        sec_audit_log(cur_p->pid, 0x43415000u | (nr & 0xffu), -EPERM);
        return -EPERM;
    }
    if (nr == SYS_clock_settime && !sec_has_cap(cur_p->pid, DYAD_CAP_ADMIN)) {
        sec_audit_log(cur_p->pid, 0x43415000u | (nr & 0xffu), -EPERM);
        return -EPERM;
    }
#endif

    trace_record_event(TRACE_SYSCALL_ENTER, 2, nr, a1);
    int rc = -ENOSYS;

    switch (nr) {
    case SYS_exit:
        proc_exit(cur_p, (int)a1);
    case SYS_spawn: {
        char path[96], arg_storage[8][64], *argv_k[9], **argv_p = NULL;
        struct dyad_spawn_attr attr_k;
        const struct dyad_spawn_attr *attr_p = NULL;
        int pr = copy_str_from_user(path, (const char *)a1, sizeof(path));
        if (pr < 0) { rc = pr; break; }
        if (a2) {
            int argc = 0;
            while (argc < 8) {
                const char *uarg = NULL;
                int cr = copy_from_user(&uarg, (const char *const *)a2 + argc, sizeof(uarg));
                if (cr < 0) { rc = cr; goto out; }
                if (!uarg) break;
                cr = copy_str_from_user(arg_storage[argc], uarg, sizeof(arg_storage[argc]));
                if (cr < 0) { rc = cr; goto out; }
                argv_k[argc] = arg_storage[argc];
                argc++;
            }
            argv_k[argc] = NULL;
            argv_p = argv_k;
        }
        if (a4) {
            int cr = copy_from_user(&attr_k, (const void *)a4, sizeof(attr_k));
            if (cr < 0) { rc = cr; break; }
            attr_p = &attr_k;
        }
        rc = exec_spawn(path, argv_p, NULL, attr_p);
        break;
    }
    case SYS_waitpid: {
        if (a2 && !user_ptr_valid((void *)a2, sizeof(int), true)) { rc = -EFAULT; break; }
        int status = 0;
        rc = proc_waitpid((int)a1, a2 ? &status : NULL, (int)a3);
        if (rc > 0 && a2) {
            int cr = copy_to_user((void *)a2, &status, sizeof(status));
            if (cr < 0) rc = cr;
        }
        break;
    }
    case SYS_getpid:  rc = cur_p->pid; break;
    case SYS_getppid: rc = cur_p->ppid; break;
    case SYS_kill:    rc = proc_kill((int)a1, (int)a2); break;
    case SYS_setpgid: rc = proc_setpgid((int)a1, (int)a2); break;
    case SYS_setsid:  rc = proc_setsid((int)a1); break;
    case SYS_yield:   sched_yield(); rc = 0; break;
    case SYS_nanosleep: {
        struct dyad_timespec req;
        if (!a1) { rc = -EINVAL; break; }
        int cr = copy_from_user(&req, (const void *)a1, sizeof(req));
        if (cr < 0) { rc = cr; break; }
        if (req.tv_sec < 0 || req.tv_nsec < 0 || req.tv_nsec >= 1000000000 ||
            req.tv_sec > (INT64_MAX - 999999) / 1000000) { rc = -EINVAL; break; }
        ktime_t us = req.tv_sec * 1000000LL + req.tv_nsec / 1000;
        if (us == 0 && req.tv_nsec > 0) us = 1;
        sched_sleep_us(us);
        rc = 0;
        break;
    }
    case SYS_thread_create: {
        struct dyad_thread_attr ta;
        memset(&ta, 0, sizeof(ta));
        if (a3) {
            int cr = copy_from_user(&ta, (const void *)a3, sizeof(ta));
            if (cr < 0) { rc = cr; break; }
        }
        if (!a1 || (ta.cpumask && !(ta.cpumask & ((1u << smp_online_count()) - 1u))) ||
            ta.prio > DYAD_PRIO_MAX) { rc = -EINVAL; break; }
        if (proc_exec_base(cur_p) && !range_in(a1, 1, (uintptr_t)proc_exec_base(cur_p), proc_iram_size(cur_p))) {
            rc = -EFAULT;
            break;
        }
        size_t stack_size = ta.stack_size ? ta.stack_size : CONFIG_STACK_DEFAULT;
        if (ta.stack && (((uintptr_t)ta.stack & 15u) || !user_ptr_valid(ta.stack, stack_size, true))) {
            rc = -EFAULT;
            break;
        }
        struct thread *t = thread_create_user(cur_p, "uthread", (void (*)(void *))(uintptr_t)a1,
                                              (void *)(uintptr_t)a2, &ta);
        rc = t ? t->tid : -ENOMEM;
        break;
    }
    case SYS_thread_exit:
        if (current_thread() && current_thread()->tid == cur_p->main_tid)
            proc_exit(cur_p, (int)a1);
        thread_exit((void *)(uintptr_t)a1);
    case SYS_thread_join: {
        if (a2 && !user_ptr_valid((void *)a2, sizeof(void *), true)) { rc = -EFAULT; break; }
        void *rv = NULL;
        rc = thread_join_user(cur_p, (int)a1, a2 ? &rv : NULL);
        if (rc == 0 && a2) {
            int cr = copy_to_user((void *)a2, &rv, sizeof(rv));
            if (cr < 0) rc = cr;
        }
        break;
    }
    case SYS_gettid:            rc = current_thread() ? current_thread()->tid : 0; break;
    case SYS_sched_setaffinity:
        rc = thread_set_affinity((int)a1, a2);
        if (rc == 0 && current_thread() && (a1 == 0 || (int)a1 == current_thread()->tid) &&
            !(current_thread()->cpumask & BIT(cpu_id()))) sched_yield();
        break;
    case SYS_sched_setprio:     rc = thread_set_prio((int)a1, (int)a2); break;
    case SYS_sched_setpolicy:
        rc = thread_set_policy((int)a1, (enum sched_policy)a2, a3, a4, a5, (uint64_t)a6);
        break;
    case SYS_clock_gettime: {
        if (!a2) { rc = -EINVAL; break; }
        if (a1 != DYAD_CLOCK_REALTIME && a1 != DYAD_CLOCK_MONOTONIC && a1 != DYAD_CLOCK_BOOTTIME) {
            rc = -EINVAL;
            break;
        }
        struct dyad_timespec ts;
        int64_t ns = (a1 == DYAD_CLOCK_REALTIME) ? ktime_get_realtime_ns() : (ktime_get_us() * 1000LL);
        if (a1 == DYAD_CLOCK_BOOTTIME)
            ns += (int64_t)MIN(time_get_suspend_us(), (uint64_t)(INT64_MAX - ns) / 1000u) * 1000;
        ts.tv_sec = ns / 1000000000LL;
        ts.tv_nsec = (int32_t)(ns % 1000000000LL);
        if (ts.tv_nsec < 0) {
            ts.tv_nsec += 1000000000;
            ts.tv_sec--;
        }
        ts._pad = 0;
        rc = copy_to_user((void *)a2, &ts, sizeof(ts));
        break;
    }
    case SYS_clock_settime: {
        struct dyad_timespec ts;
        if (!a2) { rc = -EINVAL; break; }
        int cr = copy_from_user(&ts, (const void *)a2, sizeof(ts));
        if (cr < 0) { rc = cr; break; }
        if (a1 != DYAD_CLOCK_REALTIME || ts.tv_nsec < 0 || ts.tv_nsec >= 1000000000) {
            rc = -EINVAL;
            break;
        }
        int64_t ns;
        if (__builtin_mul_overflow(ts.tv_sec, 1000000000LL, &ns) ||
            __builtin_add_overflow(ns, ts.tv_nsec, &ns)) {
            rc = -EOVERFLOW;
            break;
        }
        rc = ktime_set_realtime_ns(ns);
        break;
    }
    case SYS_mmap: {
        uint32_t flags = a4;
        uint32_t gf = MEM_KERNEL | MEM_ZERO;
        if ((flags & DYAD_MAP_PSRAM) && (flags & (DYAD_MAP_INTERNAL | DYAD_MAP_DMA | DYAD_MAP_PINNED))) { rc = -EINVAL; break; }
        if (flags & DYAD_MAP_PSRAM) gf |= MEM_PSRAM;
        if (flags & DYAD_MAP_INTERNAL) gf |= MEM_INTERNAL;
        if (flags & DYAD_MAP_DMA) gf |= MEM_DMA;
        if (!a2) { rc = -EINVAL; break; }
        int slot = -ENOSPC;
        uint32_t pf = spin_lock_irqsave(&cur_p->lock);
        uint32_t limit = cur_p->mem_quota ? MIN(cur_p->mem_quota, INT32_MAX) : INT32_MAX;
        if (a2 > limit || cur_p->mem_used > limit - a2) {
            spin_unlock_irqrestore(&cur_p->lock, pf);
            rc = -ENOMEM;
            break;
        }
        for (unsigned i = 0; i < PROC_MAPS; i++) {
            if (!cur_p->maps[i].base && cur_p->maps[i].size == 0) {
                if (!rgroup_reserve_mem(cur_p->rgroup_id, a2)) {
                    slot = -ENOMEM;
                    break;
                }
                cur_p->maps[i].size = a2; /* reserve slot */
                cur_p->mem_used += a2;
                slot = (int)i;
                break;
            }
        }
        spin_unlock_irqrestore(&cur_p->lock, pf);
        if (slot < 0) { rc = slot; break; }
        void *base = NULL;
        if (!(flags & (DYAD_MAP_INTERNAL | DYAD_MAP_DMA | DYAD_MAP_PSRAM | DYAD_MAP_PINNED)) && a2 >= 16384u)
            base = kmalloc(a2, gf | MEM_PSRAM);
        if (!base) base = (flags & DYAD_MAP_DMA) ? kmemalign(32u, a2, gf) : kmalloc(a2, gf);
        if (!base) {
            pf = spin_lock_irqsave(&cur_p->lock);
            cur_p->maps[slot].size = 0;
            cur_p->mem_used = cur_p->mem_used >= a2 ? cur_p->mem_used - a2 : 0;
            spin_unlock_irqrestore(&cur_p->lock, pf);
            rgroup_charge_mem(cur_p->rgroup_id, -(ssize_t)a2);
            rc = -ENOMEM;
            break;
        }
        if (flags & DYAD_MAP_PINNED) {
            rc = mm_pin_dma(base, a2);
            if (rc < 0) {
                kfree(base);
                pf = spin_lock_irqsave(&cur_p->lock);
                cur_p->maps[slot].size = 0;
                cur_p->mem_used -= a2;
                spin_unlock_irqrestore(&cur_p->lock, pf);
                rgroup_charge_mem(cur_p->rgroup_id, -(ssize_t)a2);
                break;
            }
        }
        pf = spin_lock_irqsave(&cur_p->lock);
        cur_p->maps[slot].base = base;
        cur_p->maps[slot].pinned = (flags & DYAD_MAP_PINNED) != 0;
        spin_unlock_irqrestore(&cur_p->lock, pf);
        rc = (int)(uintptr_t)base;
        break;
    }
    case SYS_munmap: {
        void *to_free = NULL;
        bool pinned = false;
        uint32_t pf = spin_lock_irqsave(&cur_p->lock);
        for (unsigned i = 0; i < PROC_MAPS; i++) {
            if (!cur_p->maps[i].base || cur_p->maps[i].base != (void *)a1 || cur_p->maps[i].size != a2) continue;
            to_free = cur_p->maps[i].base;
            pinned = cur_p->maps[i].pinned;
            cur_p->maps[i].base = NULL;
            cur_p->maps[i].size = 0;
            cur_p->maps[i].pinned = false;
            if (to_free == cur_p->brk_base)
                cur_p->brk_base = cur_p->brk_cur = cur_p->brk_end = NULL;
            cur_p->mem_used = cur_p->mem_used >= a2 ? cur_p->mem_used - a2 : 0;
            break;
        }
        spin_unlock_irqrestore(&cur_p->lock, pf);
        if (!to_free) { rc = -EINVAL; break; }
        if (pinned) (void)mm_unpin_dma(to_free);
        kfree(to_free);
        rgroup_charge_mem(cur_p->rgroup_id, -(ssize_t)a2);
        rc = 0;
        break;
    }
    case SYS_brk: {
        uint32_t pf = spin_lock_irqsave(&cur_p->lock);
        if (a1 == 0u) {
            rc = (int)(uintptr_t)cur_p->brk_cur;
            spin_unlock_irqrestore(&cur_p->lock, pf);
            break;
        }
        if (!cur_p->brk_cur) {
            if (cur_p->brk_allocating || a1 > INT32_MAX - 4095u) {
                rc = cur_p->brk_allocating ? -EAGAIN : -ENOMEM;
                spin_unlock_irqrestore(&cur_p->lock, pf);
                break;
            }
            size_t want = (a1 < 4096u) ? 4096u : (size_t)ALIGN_UP(a1, 4096u);
            uint32_t limit = cur_p->mem_quota ? MIN(cur_p->mem_quota, INT32_MAX) : INT32_MAX;
            if (want > limit || cur_p->mem_used > limit - want) {
                spin_unlock_irqrestore(&cur_p->lock, pf); rc = -ENOMEM; break;
            }
            int slot = -1;
            for (unsigned i = 0; i < PROC_MAPS; i++) {
                if (!cur_p->maps[i].base && cur_p->maps[i].size == 0) {
                    cur_p->maps[i].size = want;
                    cur_p->mem_used += want;
                    cur_p->brk_allocating = true;
                    slot = (int)i;
                    break;
                }
            }
            spin_unlock_irqrestore(&cur_p->lock, pf);
            if (slot < 0) { rc = -ENOSPC; break; }
            if (!rgroup_reserve_mem(cur_p->rgroup_id, want)) {
                pf = spin_lock_irqsave(&cur_p->lock);
                cur_p->maps[slot].size = 0;
                cur_p->brk_allocating = false;
                cur_p->mem_used = cur_p->mem_used >= want ? cur_p->mem_used - want : 0;
                spin_unlock_irqrestore(&cur_p->lock, pf);
                rc = -ENOMEM;
                break;
            }
            void *base = want >= 16384u ? kmalloc(want, MEM_PSRAM | MEM_KERNEL | MEM_ZERO) : NULL;
            if (!base) base = kmalloc(want, MEM_KERNEL | MEM_ZERO);
            if (!base) {
                pf = spin_lock_irqsave(&cur_p->lock);
                cur_p->maps[slot].size = 0;
                cur_p->brk_allocating = false;
                cur_p->mem_used = cur_p->mem_used >= want ? cur_p->mem_used - want : 0;
                spin_unlock_irqrestore(&cur_p->lock, pf);
                rgroup_charge_mem(cur_p->rgroup_id, -(ssize_t)want);
                rc = -ENOMEM;
                break;
            }
            pf = spin_lock_irqsave(&cur_p->lock);
            cur_p->maps[slot].base = base;
            cur_p->brk_base = cur_p->brk_cur = base;
            cur_p->brk_allocating = false;
            cur_p->brk_end = (uint8_t *)base + want;
            spin_unlock_irqrestore(&cur_p->lock, pf);
            rc = (int)(uintptr_t)base;
            break;
        }
        uintptr_t req = (uintptr_t)a1;
        uintptr_t lo = (uintptr_t)cur_p->brk_base, hi = (uintptr_t)cur_p->brk_end;
        if (!lo || req < lo || req > hi) { spin_unlock_irqrestore(&cur_p->lock, pf); rc = -ENOMEM; break; }
        cur_p->brk_cur = (void *)req;
        spin_unlock_irqrestore(&cur_p->lock, pf);
        rc = (int)req;
        break;
    }
    case SYS_meminfo: {
        if (!a1) { rc = -EINVAL; break; }
        struct dyad_meminfo mi;
        memset(&mi, 0, sizeof(mi));
        mi.internal_total = (uint32_t)heap_total_bytes(MEM_INTERNAL);
        mi.internal_free  = (uint32_t)heap_free_bytes(MEM_INTERNAL);
        mi.psram_total    = (uint32_t)heap_total_bytes(MEM_PSRAM);
        mi.psram_free     = (uint32_t)heap_free_bytes(MEM_PSRAM);
        mi.dma_free       = (uint32_t)heap_free_bytes(MEM_DMA);
        mi.pressure_pct   = mm_pressure_pct();
        mi.octal_psram    = psram_is_octal() ? 1u : 0u;
        size_t zr = 0, zc = 0; uint32_t ze = 0;
        zpool_stats(&ze, &zr, &zc);
        mi.zpool_raw = (uint32_t)zr;
        mi.zpool_comp = (uint32_t)zc;
        rc = copy_to_user((void *)a1, &mi, sizeof(mi));
        break;
    }
    case SYS_region_create: {
        if (!a1) { rc = -EINVAL; break; }
        uint32_t pf = spin_lock_irqsave(&cur_p->lock);
        uint32_t limit = cur_p->mem_quota ? MIN(cur_p->mem_quota, INT32_MAX) : INT32_MAX;
        if (a1 > limit || cur_p->mem_used > limit - a1 || !rgroup_reserve_mem(cur_p->rgroup_id, a1)) {
            spin_unlock_irqrestore(&cur_p->lock, pf);
            rc = -ENOMEM;
            break;
        }
        cur_p->mem_used += a1;
        spin_unlock_irqrestore(&cur_p->lock, pf);
        rc = region_create(cur_p->pid, a1, a2);
        if (rc < 0) {
            pf = spin_lock_irqsave(&cur_p->lock);
            cur_p->mem_used -= a1;
            spin_unlock_irqrestore(&cur_p->lock, pf);
            rgroup_charge_mem(cur_p->rgroup_id, -(ssize_t)a1);
        }
        break;
    }
    case SYS_region_read:
        rc = user_ptr_valid((void *)a3, a4, true)
            ? region_read(cur_p->pid, a1, a2, (void *)a3, a4) : -EFAULT;
        break;
    case SYS_region_write:
        rc = user_ptr_valid((const void *)a3, a4, false)
            ? region_write(cur_p->pid, a1, a2, (const void *)a3, a4) : -EFAULT;
        break;
    case SYS_region_destroy: {
        size_t bytes = 0;
        rc = region_destroy_sized(cur_p->pid, a1, &bytes);
        if (rc == 0) {
            uint32_t pf = spin_lock_irqsave(&cur_p->lock);
            cur_p->mem_used = cur_p->mem_used >= bytes ? cur_p->mem_used - bytes : 0;
            spin_unlock_irqrestore(&cur_p->lock, pf);
            rgroup_charge_mem(cur_p->rgroup_id, -(ssize_t)bytes);
        }
        break;
    }
    case SYS_region_info: {
        struct dyad_region_info ri;
        if (!a2) { rc = -EINVAL; break; }
        rc = region_info(cur_p->pid, a1, &ri);
        if (rc == 0) rc = copy_to_user((void *)a2, &ri, sizeof(ri));
        break;
    }
    case SYS_checkpoint_save:
        rc = user_ptr_valid((void *)a1, a2, true)
            ? proc_checkpoint_save(cur_p->pid, (void *)a1, a2) : -EFAULT;
        break;
    case SYS_checkpoint_rest:
        rc = user_ptr_valid((const void *)a1, a2, false)
            ? proc_checkpoint_restore(cur_p->pid, (const void *)a1, a2) : -EFAULT;
        break;
    case SYS_cache_sync:
        if (!user_ptr_valid((void *)a1, a2, false)) { rc = -EFAULT; break; }
        cache_sync_range((void *)a1, a2, (int)a3);
        rc = 0;
        break;
    case SYS_futex: {
        if (!user_ptr_valid((const void *)a1, sizeof(int), false)) { rc = -EFAULT; break; }
        struct dyad_timespec ts;
        const struct dyad_timespec *tsp = NULL;
        if (a4) {
            int cr = copy_from_user(&ts, (const void *)a4, sizeof(ts));
            if (cr < 0) { rc = cr; break; }
            tsp = &ts;
        }
        rc = futex_op((int *)a1, (int)a2, (int)a3, tsp);
        break;
    }
    case SYS_kobj_create:  rc = kobj_create((int)a1, (int)a2, a3); break;
    case SYS_kobj_destroy: rc = kobj_destroy((int)a1); break;
    case SYS_kobj_wait:    rc = kobj_wait((int)a1, (int64_t)(((uint64_t)a3 << 32) | a2)); break;
    case SYS_kobj_signal:  rc = kobj_signal((int)a1, a2); break;
    case SYS_open: {
        char path[96];
        int pr = copy_str_from_user(path, (const char *)a1, sizeof(path));
        rc = pr < 0 ? pr : vfs_open(path, (int)a2, (int)a3);
        break;
    }
    case SYS_close: rc = vfs_close((int)a1); break;
    case SYS_read:  rc = user_ptr_valid((void *)a2, a3, true) ? (int)vfs_read((int)a1, (void *)a2, a3) : -EFAULT; break;
    case SYS_write: rc = user_ptr_valid((const void *)a2, a3, false) ? (int)vfs_write((int)a1, (const void *)a2, a3) : -EFAULT; break;
    case SYS_lseek: rc = (int)vfs_lseek((int)a1, (off_t)(int32_t)a2, (int)a3); break;
    case SYS_ioctl: {
        uint32_t ioc_size = DYAD_IOC_SIZE(a2), ioc_dir = DYAD_IOC_DIR(a2);
        if (ioc_dir != DYAD_IOC_NONE && ioc_size > 0) {
            if (!user_ptr_valid((void *)a3, ioc_size, (ioc_dir & DYAD_IOC_READ) != 0))
                { rc = -EFAULT; break; }
            if (ioc_size <= 1024u) {
                uint8_t sbuf[128];
                void *karg = (ioc_size <= sizeof(sbuf)) ? (void *)sbuf : kmalloc(ioc_size, MEM_INTERNAL);
                if (!karg) { rc = -ENOMEM; break; }
                if (ioc_dir & DYAD_IOC_WRITE)
                    memcpy(karg, (const void *)a3, ioc_size);
                else
                    memset(karg, 0, ioc_size);
                rc = vfs_ioctl((int)a1, a2, karg);
                if (rc >= 0 && (ioc_dir & DYAD_IOC_READ))
                    memcpy((void *)a3, karg, ioc_size);
                if (karg != (void *)sbuf) kfree(karg);
                break;
            } else {
                rc = -EINVAL;
                break;
            }
        }
        rc = vfs_ioctl((int)a1, a2, (void *)a3);
        break;
    }
    case SYS_uio_wait:
        rc = uio_wait_fd((int)a1, a2);
        break;
    case SYS_fstat: rc = user_ptr_valid((void *)a2, sizeof(struct dyad_stat), true) ? vfs_fstat((int)a1, (struct dyad_stat *)a2) : -EFAULT; break;
    case SYS_stat: {
        char path[96];
        int pr = copy_str_from_user(path, (const char *)a1, sizeof(path));
        rc = pr < 0 ? pr : (user_ptr_valid((void *)a2, sizeof(struct dyad_stat), true) ? vfs_stat(path, (struct dyad_stat *)a2) : -EFAULT);
        break;
    }
    case SYS_unlink: { char p[96]; int pr = copy_str_from_user(p, (const char *)a1, sizeof(p)); rc = pr < 0 ? pr : vfs_unlink(p); break; }
    case SYS_mkdir:  { char p[96]; int pr = copy_str_from_user(p, (const char *)a1, sizeof(p)); rc = pr < 0 ? pr : vfs_mkdir(p, (int)a2); break; }
    case SYS_rmdir:  { char p[96]; int pr = copy_str_from_user(p, (const char *)a1, sizeof(p)); rc = pr < 0 ? pr : vfs_rmdir(p); break; }
    case SYS_rename: {
        char p1[96], p2[96];
        int r1 = copy_str_from_user(p1, (const char *)a1, sizeof(p1));
        if (r1 < 0) { rc = r1; break; }
        int r2 = copy_str_from_user(p2, (const char *)a2, sizeof(p2));
        rc = r2 < 0 ? r2 : vfs_rename(p1, p2);
        break;
    }
    case SYS_getdents:  rc = user_ptr_valid((void *)a2, a3, true) ? vfs_getdents((int)a1, (struct dyad_dirent *)a2, a3) : -EFAULT; break;
    case SYS_fsync:     rc = vfs_fsync((int)a1); break;
    case SYS_dup:       rc = vfs_dup((int)a1); break;
    case SYS_dup2:      rc = vfs_dup2((int)a1, (int)a2); break;
    case SYS_pipe:      rc = user_ptr_valid((void *)a1, 2 * sizeof(int), true) ? vfs_pipe((int *)a1) : -EFAULT; break;
    case SYS_mkfifo:    { char p[96]; int pr = copy_str_from_user(p, (const char *)a1, sizeof(p)); rc = pr < 0 ? pr : vfs_mkfifo(p); break; }
    case SYS_flock:     rc = vfs_flock((int)a1, (int)a2); break;
    case SYS_poll: {
        struct dyad_pollfd pfds[CONFIG_MAX_FDS];
        if (a2 > ARRAY_SIZE(pfds)) { rc = -EINVAL; break; }
        size_t len = a2 * sizeof(pfds[0]);
        if (len && !user_ptr_valid((void *)a1, len, true)) { rc = -EFAULT; break; }
        if (len) memcpy(pfds, (const void *)a1, len);
        rc = vfs_poll(pfds, (int)a2, (int)a3);
        if (rc >= 0 && len) {
            if (!user_ptr_valid((void *)a1, len, true)) { rc = -EFAULT; break; }
            memcpy((void *)a1, pfds, len);
        }
        break;
    }
    case SYS_chdir:     { char p[96]; int pr = copy_str_from_user(p, (const char *)a1, sizeof(p)); rc = pr < 0 ? pr : vfs_chdir(p); break; }
    case SYS_getcwd:    rc = user_ptr_valid((void *)a1, a2, true) ? vfs_getcwd((char *)a1, a2) : -EFAULT; break;
    case SYS_ftruncate: rc = vfs_ftruncate((int)a1, (off_t)(int32_t)a2); break;
    case SYS_statfs: {
        char path[96]; const char *pp = NULL;
        if (a1) { int pr = copy_str_from_user(path, (const char *)a1, sizeof(path)); if (pr < 0) { rc = pr; break; } pp = path; }
        rc = user_ptr_valid((void *)a2, sizeof(struct dyad_statfs), true) ? vfs_statfs(pp, (struct dyad_statfs *)a2) : -EFAULT;
        break;
    }
    case SYS_sysinfo: {
        if (!a1) { rc = -EINVAL; break; }
        struct dyad_sysinfo si;
        memset(&si, 0, sizeof(si));
        strlcpy(si.kernel, DYAD_NAME, sizeof(si.kernel));
        strlcpy(si.version, DYAD_VERSION, sizeof(si.version));
        strlcpy(si.build, __DATE__, sizeof(si.build));
        si.cpus = (uint8_t)smp_online_count();
        si.secure = (uint8_t)((g_boot_info.flags & BOOTF_SECURE_BOOT ? 1 : 0) |
                              (g_boot_info.flags & BOOTF_FLASH_ENC ? 2 : 0));
        si.nprocs = (uint16_t)proc_count();
        si.cpu_mhz = (uint16_t)power_get_cpu_mhz();
        si.temp_c10 = thermal_last_c10();
        si.load_pct[0] = sched_cpu_load(0);
        si.load_pct[1] = sched_cpu_load(1);
        si.cstate = power_last_cstate();
        si.uptime_ms = (uint32_t)ktime_get_ms();
        rc = copy_to_user((void *)a1, &si, sizeof(si));
        break;
    }
    case SYS_reboot:
        dyad_reset();
        rc = 0;
        break;
    case SYS_power_ctl: rc = power_ctl((int)a1, a2); break;
    case SYS_klog: {
        char kbuf[513]; size_t len = MIN(a3, 512u);
        if (len) { int cr = copy_from_user(kbuf, (const void *)a2, len); if (cr < 0) { rc = cr; break; } }
        kbuf[len] = '\0';
        rc = klog((int)a1, "app", "%.*s", (int)len, kbuf);
        break;
    }
    case SYS_klog_ctl:
        if (a1 == 0) klog_set_mode((int)a2);
        else if (a1 == 1) klog_set_level((int)a2);
        else if (a1 == 2) klog_set_subsys_mask(a2);
        else if (a1 == 3) klog_clear();
        rc = 0;
        break;
    case SYS_getrandom:
        rc = user_ptr_valid((void *)a1, a2, true) ? rng_fill((void *)a1, a2) : -EFAULT;
        break;
    case SYS_mq_open: {
        char name[24];
        int pr = copy_str_from_user(name, (const char *)a1, sizeof(name));
        rc = pr < 0 ? pr : ipc_mq_open(name, a2);
        break;
    }
    case SYS_mq_send:
        rc = user_ptr_valid((const void *)a2, a3, false)
            ? ipc_mq_send((int)a1, (const void *)a2, a3, (uint8_t)a4, (ktime_t)(int32_t)a5) : -EFAULT;
        break;
    case SYS_mq_recv:
        rc = user_ptr_valid((void *)a2, a3, true)
            ? ipc_mq_recv((int)a1, (void *)a2, a3, NULL, (ktime_t)(int32_t)a4) : -EFAULT;
        break;
    case SYS_mq_close: rc = ipc_mq_close((int)a1); break;
    case SYS_shm_open: {
        char name[24];
        int pr = copy_str_from_user(name, (const char *)a1, sizeof(name));
        rc = pr < 0 ? pr : ipc_shm_create(name, a2, a3);
        break;
    }
    case SYS_shm_attach:
        rc = (int)(uintptr_t)ipc_shm_attach((int)a1, NULL);
        break;
    default:
        rc = -ENOSYS;
        break;
    }
out:
    trace_record_event(TRACE_SYSCALL_EXIT, 2, nr, (uint32_t)rc);
    return rc;
}
