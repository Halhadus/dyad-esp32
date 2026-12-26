/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <dyad/kernel.h>
#include <dyad/proc.h>
#include <dyad/sched.h>
#include <dyad/mm.h>
#include <dyad/time.h>
#include <dyad/rgroup.h>
#include <dyad/buf_owner.h>
#include <dyad/io_async.h>
#include <dyad/res_broker.h>
#include <dyad/sec_policy.h>
#include <dyad/crypto_svc.h>
#include <dyad/supervisor.h>
#include <dyad/media_fw.h>

static struct proc procs[CONFIG_MAX_PROCS];
static spinlock_t proc_lock = SPINLOCK_INIT;
bool proc_suspend_active;
static int next_pid = 1;

struct proc *proc_kernel(void)
{
    if (procs[0].state == PROC_UNUSED) {
        procs[0].pid = 0;
        procs[0].ppid = 0;
        strlcpy(procs[0].name, "kernel", sizeof(procs[0].name));
        strlcpy(procs[0].cwd, "/", sizeof(procs[0].cwd));
        procs[0].state = PROC_RUNNING;
        list_init(&procs[0].threads);
        wq_init(&procs[0].wait_wq);
        spin_init(&procs[0].lock);
    }
    return &procs[0];
}

struct proc *proc_current(void)
{
    struct thread *t = current_thread();
    return (t && t->proc) ? t->proc : proc_kernel();
}

struct proc *proc_find(int pid)
{
    for (int i = 0; i < CONFIG_MAX_PROCS; i++)
        if (procs[i].state != PROC_UNUSED && procs[i].pid == pid)
            return &procs[i];
    return NULL;
}

struct proc *proc_alloc(const char *name, int ppid)
{
    proc_kernel();
    struct proc *parent = proc_find(ppid);
    int rg = parent ? parent->rgroup_id : 0;
    uint32_t f = spin_lock_irqsave(&proc_lock);
    for (int i = 1; i < CONFIG_MAX_PROCS; i++) {
        if (procs[i].state == PROC_UNUSED) {
            if (!rgroup_reserve_pid(rg)) break;
            int candidate = next_pid;
            for (int tries = 0; tries < CONFIG_MAX_PROCS + 4; tries++) {
                /* Driver ownership tables store PIDs in signed 16-bit fields. */
                if (candidate > INT16_MAX) candidate = 1;
                if (!proc_find(candidate)) break;
                candidate++;
            }
            next_pid = candidate == INT16_MAX ? 1 : candidate + 1;
            struct proc *p = &procs[i];
            memset(p, 0, sizeof(*p));
            p->pid = candidate;
            p->ppid = ppid;
            p->pgid = candidate;
            p->sid = candidate;
            p->rgroup_id = rg;
            strlcpy(p->name, name ? name : "proc", sizeof(p->name));
            strlcpy(p->cwd, "/", sizeof(p->cwd));
            p->state = PROC_RUNNING;
            p->mem_quota = CONFIG_PROC_MEM_QUOTA;
            p->mem_used = 0;
            p->rlimit.mem_bytes = CONFIG_PROC_MEM_QUOTA;
            p->rlimit.max_fds = CONFIG_MAX_FDS;
            p->rlimit.stack_bytes = CONFIG_PROC_STACK_DEF;
            memset(p->syscall_allow_mask, 0xff, sizeof(p->syscall_allow_mask));
            p->caps = 0xffffffffu;
            list_init(&p->threads);
            wq_init(&p->wait_wq);
            spin_init(&p->lock);
            spin_unlock_irqrestore(&proc_lock, f);
            return p;
        }
    }
    spin_unlock_irqrestore(&proc_lock, f);
    return NULL;
}

void proc_discard(struct proc *p)
{
    if (!p || p->pid == 0) return;
    int rg = p->rgroup_id;
    uint32_t f = spin_lock_irqsave(&proc_lock);
    p->state = PROC_UNUSED;
    p->reaping = false;
    spin_unlock_irqrestore(&proc_lock, f);
    rgroup_charge_pid(rg, -1);
}

void proc_exit(struct proc *p, int code)
{
    if (!p || p->pid == 0)
        panic("kernel process exited (%d)", code);
    (void)sched_request_proc_exit(p, code);
    thread_exit(NULL);
}

static XIP_TEXT void proc_finish_exit(struct proc *p)
{
    /* Stage 1: stop admitting new work and drain async I/O, accel & events first */
    extern void accel_release_pid(int pid);
#ifndef HOST_TEST
    hwev_release_pid(p->pid);
#endif
    accel_release_pid(p->pid);
#ifndef HOST_TEST
    /* Stage 2: release media sessions and unified buffers/DMA pins */
    media_release_pid(p->pid);
    (void)dyad_buf_release_pid(p->pid);
#endif
    /* Stage 3: close FDs and release process memory/regions/kobjs */
    for (int i = 0; i < CONFIG_MAX_FDS; i++) {
        uint32_t pf = spin_lock_irqsave(&p->lock);
        struct vfs_file *vf = p->fds[i];
        p->fds[i] = NULL;
        spin_unlock_irqrestore(&p->lock, pf);
        if (!vf) continue;
        rgroup_charge_fd(p->rgroup_id, -1);
        vfs_put_file(vf);
    }
    for (unsigned i = 0; i < PROC_MAPS; i++) {
        if (p->maps[i].base) {
            if (p->maps[i].pinned) (void)mm_unpin_dma(p->maps[i].base);
            kfree(p->maps[i].base);
            p->maps[i].pinned = false;
            p->maps[i].base = NULL;
            p->maps[i].size = 0;
        }
    }
    if (p->mem_used > 0u) rgroup_charge_mem(p->rgroup_id, -(ssize_t)p->mem_used);
    p->mem_used = 0;
    region_destroy_owner(p->pid);
    kobj_destroy_owner(p->pid);
    uint32_t cf = spin_lock_irqsave(&p->lock);
    void *checkpoint = p->checkpoint;
    p->checkpoint = NULL;
    p->checkpoint_size = 0;
    spin_unlock_irqrestore(&p->lock, cf);
    kfree(checkpoint);
    if (p->resume_frame) {
        kfree(p->resume_frame);
        p->resume_frame = NULL;
    }
    if (p->argv_buf) {
        kfree(p->argv_buf);
        p->argv_buf = NULL;
        p->argv_len = 0;
        p->argc = 0;
    }
    /* Stage 4: release resource broker leases/RT budget, keys, hw sessions, async I/O, security policy & PID charge */
#ifndef HOST_TEST
    extern void prof_release_pid(int pid);
    extern void hws_release_pid(int pid);
    extern void hwobj_release_pid(int pid);
    extern void rts_release_pid(int pid);
    extern void hwb_release_pid(int pid);
    extern void hws_sec_release_pid(int pid);
    extern void hwc_release_pid(int pid);
    extern void hwp_release_pid(int pid);
    extern void hwm_release_pid(int pid);
    extern void hpwr_release_pid(int pid);
    extern void hcr_release_pid(int pid);
    extern void hio_release_pid(int pid);
    extern void hbx_release_pid(int pid);
    extern void hwcx_release_pid(int pid);
    extern void hab_release_pid(int pid);
    rb_release_pid(p->pid);
    csvc_release_pid(p->pid);
    hws_release_pid(p->pid);
    hwobj_release_pid(p->pid);
    rts_release_pid(p->pid);
    hwb_release_pid(p->pid);
    hws_sec_release_pid(p->pid);
    hwc_release_pid(p->pid);
    hwp_release_pid(p->pid);
    hwm_release_pid(p->pid);
    hpwr_release_pid(p->pid);
    hcr_release_pid(p->pid);
    hio_release_pid(p->pid);
    hbx_release_pid(p->pid);
    hwcx_release_pid(p->pid);
    hab_release_pid(p->pid);
    sec_release_pid(p->pid);
    prof_release_pid(p->pid);
#endif
    rgroup_charge_pid(p->rgroup_id, -1);

    uint32_t irq = spin_lock_irqsave(&proc_lock);
    for (int i = 1; i < CONFIG_MAX_PROCS; i++) {
        if (procs[i].state != PROC_UNUSED && procs[i].ppid == p->pid) {
            procs[i].ppid = 0;
            procs[i].reap_orphan = true;
        }
    }
    bool rg_empty = (p->rgroup_id > 0);
    if (rg_empty) {
        for (int i = 1; i < CONFIG_MAX_PROCS; i++) {
            if (&procs[i] != p && procs[i].state != PROC_UNUSED &&
                procs[i].state != PROC_ZOMBIE && procs[i].rgroup_id == p->rgroup_id) {
                rg_empty = false;
                break;
            }
        }
    }
    spin_unlock_irqrestore(&proc_lock, irq);
#ifndef HOST_TEST
    if (rg_empty) {
        extern void gdma_release_rgroup(int rg);
        gdma_release_rgroup(p->rgroup_id);
        (void)dyad_buf_release_rgroup(p->rgroup_id);
    }
    /* Stage 5: notify service supervisor after full teardown */
    sup_report_pid_exit(p->pid, p->exit_code);
#endif
    irq = spin_lock_irqsave(&proc_lock);
    p->state = PROC_ZOMBIE;
    p->reaping = false;
    struct proc *parent = proc_find(p->ppid);
    if (parent) wq_wake_all(&parent->wait_wq);
    spin_unlock_irqrestore(&proc_lock, irq);
}

static struct proc *find_wait_target(int parent, int pid, bool *any_child)
{
    bool has = false;
    if (pid == -1) {
        for (int i = 1; i < CONFIG_MAX_PROCS; i++) {
            if (procs[i].state == PROC_UNUSED || procs[i].ppid != parent || (procs[i].state == PROC_ZOMBIE && procs[i].reaping)) continue;
            has = true;
            if (procs[i].state == PROC_ZOMBIE) {
                if (any_child) *any_child = true;
                return &procs[i];
            }
        }
        if (any_child) *any_child = has;
        return NULL;
    }
    struct proc *p = proc_find(pid);
    if (!p || p->ppid != parent || (p->state == PROC_ZOMBIE && p->reaping)) {
        if (any_child) *any_child = false;
        return NULL;
    }
    if (any_child) *any_child = true;
    return p;
}

int proc_waitpid(int pid, int *status, int options)
{
    if (options & ~DYAD_WAIT_NOHANG) return -EINVAL;
    struct proc *me = proc_current();
    const int parent = me->pid;
    for (;;) {
        uint32_t irq = spin_lock_irqsave(&proc_lock);
        bool any_child = false;
        struct proc *p = find_wait_target(parent, pid, &any_child);
        if (!any_child) {
            spin_unlock_irqrestore(&proc_lock, irq);
            return -ECHILD;
        }
        if (p && p->state == PROC_ZOMBIE) {
            int got_pid = p->pid;
            p->reaping = true;
            spin_unlock_irqrestore(&proc_lock, irq);
            if (status) *status = p->exit_code;
            if (p->image_base) elf_release(p->image_base);
            irq = spin_lock_irqsave(&proc_lock);
            p->state = PROC_UNUSED;
            p->reaping = false;
            p->reap_orphan = false;
            spin_unlock_irqrestore(&proc_lock, irq);
            return got_pid;
        }
        spin_unlock_irqrestore(&proc_lock, irq);
        if (options & DYAD_WAIT_NOHANG) return 0;
        if (wq_wait_interruptible(&me->wait_wq, 10000) == -EINTR) return -EINTR;
    }
}

static XIP_TEXT void reap_processes(void)
{
    for (int i = 1; i < CONFIG_MAX_PROCS; i++) {
        struct proc *p = &procs[i];
        uint32_t irq = spin_lock_irqsave(&proc_lock);
        bool finish = p->state != PROC_UNUSED && p->state != PROC_ZOMBIE && proc_exiting(p) &&
                      !p->reaping && sched_proc_quiesced(p);
        if (finish) p->reaping = true;
        spin_unlock_irqrestore(&proc_lock, irq);
        if (!finish) continue;
#ifndef HOST_TEST
        if (!io_async_try_release_pid(p->pid)) {
            irq = spin_lock_irqsave(&proc_lock);
            p->reaping = false;
            spin_unlock_irqrestore(&proc_lock, irq);
            continue;
        }
#endif
        proc_finish_exit(p);
    }

    for (;;) {
        struct proc *p = NULL;
        uint32_t irq = spin_lock_irqsave(&proc_lock);
        for (int i = 1; i < CONFIG_MAX_PROCS; i++) {
            if (procs[i].state == PROC_ZOMBIE && procs[i].reap_orphan && !procs[i].reaping) {
                procs[i].reaping = true;
                p = &procs[i];
                break;
            }
        }
        spin_unlock_irqrestore(&proc_lock, irq);
        if (!p) break;
        if (p->image_base) elf_release(p->image_base);
        irq = spin_lock_irqsave(&proc_lock);
        p->state = PROC_UNUSED;
        p->reaping = false;
        p->reap_orphan = false;
        spin_unlock_irqrestore(&proc_lock, irq);
    }
}

static XIP_TEXT void proc_reaper(void *arg)
{
    (void)arg;
    for (;;) {
        reap_processes();
        sched_sleep_us(5000);
    }
}

XIP_TEXT int proc_start_reaper(void)
{
    return kthread_create("proc-reaper", proc_reaper, NULL, 6144, 20, 1u)
           ? 0 : -ENOMEM;
}

int proc_kill(int pid, int sig)
{
    if (sig < 0 || sig >= 32) return -EINVAL;
#ifndef HOST_TEST
    struct proc *caller = proc_current();
    if (caller && caller->pid > 0 && !sec_ns_visible(caller->pid, pid, DYAD_NS_PID))
        return -ESRCH;
#endif
    if (sig == 19) return proc_freeze(pid, true);  /* SIGSTOP */
    if (sig == 18) return proc_freeze(pid, false); /* SIGCONT */
    uint32_t irq = spin_lock_irqsave(&proc_lock);
    struct proc *p = proc_find(pid);
    if (!p || p->pid == 0 || (p->state == PROC_ZOMBIE && sig != 0)) {
        spin_unlock_irqrestore(&proc_lock, irq);
        return -ESRCH;
    }
    int rc = 0;
    if (sig == 9 || sig == 15) {
        if (!sched_request_proc_exit(p, 128 + sig)) rc = -ESRCH;
    } else if (sig) {
        uint32_t f = spin_lock_irqsave(&p->lock);
        p->sig_pending |= BIT((uint32_t)sig);
        spin_unlock_irqrestore(&p->lock, f);
    }
    spin_unlock_irqrestore(&proc_lock, irq);
    return rc;
}

int proc_kill_group(int pgid, int sig)
{
    int sent = 0;
    for (int i = 1; i < CONFIG_MAX_PROCS; i++) {
        if (procs[i].state != PROC_UNUSED && procs[i].pgid == pgid) {
            if (proc_kill(procs[i].pid, sig) == 0) sent++;
        }
    }
    return sent > 0 ? 0 : -ESRCH;
}

XIP_TEXT int proc_setpgid(int pid, int pgid)
{
    struct proc *p = proc_find(pid ? pid : proc_current()->pid);
    if (!p || p->pid == 0) return -ESRCH;
    p->pgid = pgid ? pgid : p->pid;
    return 0;
}

XIP_TEXT int proc_setsid(int pid)
{
    struct proc *p = proc_find(pid ? pid : proc_current()->pid);
    if (!p || p->pid == 0) return -ESRCH;
    p->sid = p->pid;
    p->pgid = p->pid;
    return p->sid;
}

int proc_freeze(int pid, bool freeze)
{
    uint32_t irq = spin_lock_irqsave(&proc_lock);
    struct proc *p = proc_find(pid);
    if (!p || p->pid == 0 || p->state == PROC_ZOMBIE || proc_exiting(p)) {
        spin_unlock_irqrestore(&proc_lock, irq);
        return -ESRCH;
    }
    __atomic_store_n(&p->frozen, freeze, __ATOMIC_RELEASE);
    p->state = freeze ? PROC_STOPPED : PROC_RUNNING;
    spin_unlock_irqrestore(&proc_lock, irq);
    return 0;
}

void proc_freeze_all(bool freeze)
{
    __atomic_store_n(&proc_suspend_active, freeze, __ATOMIC_RELEASE);
}

int proc_freeze_all_wait(uint32_t timeout_us)
{
    proc_freeze_all(true);
#ifndef HOST_TEST
    int r = sched_wait_frozen_safe(timeout_us);
    if (r < 0) {
        proc_freeze_all(false);
        return r;
    }
#else
    (void)timeout_us;
#endif
    return 0;
}

int proc_set_rlimit(int pid, const struct proc_rlimit *rl)
{
    if (!rl) return -EINVAL;
    struct proc *p = proc_find(pid);
    if (!p) return -ESRCH;
    p->rlimit = *rl;
    p->mem_quota = rl->mem_bytes;
    return 0;
}

int proc_oom_kill(void)
{
    struct proc *victim = NULL;
    for (int i = 1; i < CONFIG_MAX_PROCS; i++) {
        if (procs[i].state != PROC_RUNNING || procs[i].protected) continue;
        if (!victim || procs[i].mem_used > victim->mem_used) victim = &procs[i];
    }
    if (!victim) return -ESRCH;
    klog_warn("oom", "killing pid=%d (%s) mem=%u", victim->pid, victim->name, (unsigned)victim->mem_used);
    return proc_kill(victim->pid, 9);
}

void proc_check_exit(struct proc *p)
{
    if (proc_exiting(p)) thread_exit(NULL);
}

void proc_wdt_kick(int pid)
{
    struct proc *p = proc_find(pid);
    if (p) p->wdt_last_kick_us = ktime_get_us();
}

void proc_wdt_check_all(void)
{
    ktime_t now = ktime_get_us();
    for (int i = 1; i < CONFIG_MAX_PROCS; i++) {
        struct proc *p = &procs[i];
        if (p->state == PROC_RUNNING && p->wdt_timeout_ms > 0) {
            if (p->wdt_last_kick_us > 0 &&
                now - p->wdt_last_kick_us > (ktime_t)p->wdt_timeout_ms * 1000LL) {
                klog_warn("wdt", "process watchdog timeout pid=%d (%s)", p->pid, p->name);
                (void)proc_kill(p->pid, 9);
            }
        }
    }
}

int proc_count(void)
{
    int n = 0;
    uint32_t irq = spin_lock_irqsave(&proc_lock);
    for (int i = 0; i < CONFIG_MAX_PROCS; i++)
        if (procs[i].state == PROC_RUNNING && !proc_exiting(&procs[i])) n++;
    spin_unlock_irqrestore(&proc_lock, irq);
    return n;
}

int proc_list(int *pids, int *ppids, uint8_t *states, char names[][32], int max)
{
    proc_kernel();
    int n = 0;
    uint32_t irq = spin_lock_irqsave(&proc_lock);
    for (int i = 0; i < CONFIG_MAX_PROCS && n < max; i++) {
        if (procs[i].state == PROC_UNUSED) continue;
        pids[n] = procs[i].pid;
        ppids[n] = procs[i].ppid;
        states[n] = (uint8_t)procs[i].state;
        strlcpy(names[n], procs[i].name, 32);
        n++;
    }
    spin_unlock_irqrestore(&proc_lock, irq);
    return n;
}
