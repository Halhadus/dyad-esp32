/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <dyad/kernel.h>
#include <dyad/sched.h>
#include <dyad/mm.h>
#include <dyad/time.h>
#include <dyad/power.h>
#include <dyad/proc.h>
#include <dyad/rgroup.h>

extern void arch_trampoline(void);
static void sp_guard_update(int c, struct thread *next);
extern void smp_send_ipi(int target_core);

static struct thread threads[CONFIG_MAX_THREADS];
static struct thread *cur_thread[CONFIG_MAX_CORES];
static struct thread *idle_thread[CONFIG_MAX_CORES];
static struct thread *coproc_owner[CONFIG_MAX_CORES][2];
static struct wait_queue join_global_wq;
static spinlock_t sched_lock = SPINLOCK_INIT;
static int next_tid = 1;
static uint32_t idle_ticks[CONFIG_MAX_CORES];
static uint32_t total_ticks[CONFIG_MAX_CORES];
static uint32_t win_idle[CONFIG_MAX_CORES];
static uint32_t win_total[CONFIG_MAX_CORES];
static uint8_t cpu_load_ema[CONFIG_MAX_CORES];
static bool cpu_load_init[CONFIG_MAX_CORES];
static volatile uint32_t preempt_count[CONFIG_MAX_CORES];
static volatile bool need_resched[CONFIG_MAX_CORES];
static uint8_t next_slot[CONFIG_MAX_CORES][256];

static void stack_canary_stamp(struct thread *t)
{
    if (!t || !t->stack_base || t->stack_size < 1024) return;
    uint32_t *w = (uint32_t *)t->stack_base;
    w[0] = STACK_CANARY;
    w[1] = STACK_CANARY;
    w[2] = STACK_CANARY;
    w[3] = STACK_CANARY;
}

static void stack_canary_check(const struct thread *t)
{
    if (!t || !t->stack_base || t->stack_size < 1024 || !t->stack_owned) return;
    const uint32_t *w = (const uint32_t *)t->stack_base;
    if (w[0] != STACK_CANARY || w[1] != STACK_CANARY ||
        w[2] != STACK_CANARY || w[3] != STACK_CANARY) {
        panic("stack canary corrupted: %s (tid=%d)", t->name, t->tid);
    }
}

static void idle_fn(void *arg)
{
    int c = (int)(uintptr_t)arg;
    for (;;) {
        if (c == 1) power_ap_park_service();
        power_idle_enter(c, 5000);
        sched_yield();
    }
}

void thread_entry_trampoline(void)
{
    int c = cpu_id();
    struct thread *t = cur_thread[c];
    sp_guard_update(c, t);
    arch_irq_restore(0x00040000u);
    if (t) proc_check_exit(t->proc);
    void *ret = NULL;
    if (t && t->entry)
        t->entry(t->arg);
    thread_exit(ret);
}

void sched_init(void)
{
    memset(threads, 0, sizeof(threads));
    memset(cur_thread, 0, sizeof(cur_thread));
    memset(coproc_owner, 0, sizeof(coproc_owner));
    memset((void *)preempt_count, 0, sizeof(preempt_count));
    memset((void *)need_resched, 0, sizeof(need_resched));
    memset(win_idle, 0, sizeof(win_idle));
    memset(win_total, 0, sizeof(win_total));
    memset(cpu_load_ema, 0, sizeof(cpu_load_ema));
    memset(cpu_load_init, 0, sizeof(cpu_load_init));
    wq_init(&join_global_wq);
    for (int c = 0; c < CONFIG_MAX_CORES; c++) {
        idle_thread[c] = kthread_create(c ? "idle1" : "idle0", idle_fn,
                                        (void *)(uintptr_t)c, 1536, 0, (uint32_t)(1u << c));
        if (idle_thread[c]) idle_thread[c]->flags |= TH_F_IDLE;
    }
}

struct thread *current_thread(void)
{
    return cur_thread[cpu_id()];
}

static struct thread *alloc_thread_slot(void)
{
    for (int i = 0; i < CONFIG_MAX_THREADS; i++) {
        if (threads[i].state == TH_UNUSED) {
            memset(&threads[i], 0, sizeof(threads[i]));
            while (thread_find(next_tid))
                next_tid = next_tid == INT32_MAX ? 1 : next_tid + 1;
            threads[i].tid = next_tid;
            next_tid = next_tid == INT32_MAX ? 1 : next_tid + 1;
            threads[i].slice = CONFIG_SCHED_SLICE_TICKS;
            wq_init(&threads[i].join_wq);
            list_init(&threads[i].rq_node);
            list_init(&threads[i].wq_node);
            list_init(&threads[i].proc_node);
            return &threads[i];
        }
    }
    return NULL;
}

struct thread *kthread_create(const char *name, void (*entry)(void *), void *arg,
                              size_t stack_size, uint8_t prio, uint32_t cpumask)
{
    if (!stack_size) stack_size = CONFIG_STACK_DEFAULT;
    if (stack_size < 1024) return NULL;
    void *stk = kmalloc(stack_size, MEM_INTERNAL | MEM_ZERO);
    if (!stk) return NULL;
    uint32_t f = spin_lock_irqsave(&sched_lock);
    struct thread *t = alloc_thread_slot();
    if (!t) {
        spin_unlock_irqrestore(&sched_lock, f);
        kfree(stk);
        return NULL;
    }
    strlcpy(t->name, name ? name : "kth", sizeof(t->name));
    t->proc = proc_kernel();
    t->entry = entry;
    t->arg = arg;
    t->prio = prio;
    t->base_prio = prio;
    t->cpumask = cpumask ? cpumask : 0xfu;
    t->stack_base = stk;
    t->stack_size = stack_size;
    t->stack_owned = true;
    t->flags = TH_F_KERNEL;
    t->state = TH_READY;
    stack_canary_stamp(t);
    arch_ctx_init(t, arch_trampoline);
    spin_unlock_irqrestore(&sched_lock, f);
    return t;
}

struct thread *thread_create_user(struct proc *p, const char *name, void (*entry)(void *),
                                  void *arg, const struct dyad_thread_attr *attr)
{
    size_t ssz = (attr && attr->stack_size) ? attr->stack_size : CONFIG_STACK_DEFAULT;
    if (ssz < 1024) return NULL;
    void *stk = (attr && attr->stack) ? attr->stack : kmalloc(ssz, MEM_INTERNAL | MEM_ZERO);
    if (!stk) return NULL;
    /* PIE opcodes can execute without a coprocessor-disabled exception.
       Give user threads a saved context before they can use those registers. */
    struct coproc_ctx *cp = kmemalign(16, sizeof(*cp), MEM_INTERNAL | MEM_ZERO);
    if (!cp) {
        if (!(attr && attr->stack)) kfree(stk);
        return NULL;
    }
    uint32_t f = spin_lock_irqsave(&sched_lock);
    struct thread *t = proc_exiting(p) ? NULL : alloc_thread_slot();
    if (!t) {
        spin_unlock_irqrestore(&sched_lock, f);
        kfree(cp);
        if (!(attr && attr->stack)) kfree(stk);
        return NULL;
    }
    strlcpy(t->name, name ? name : "uth", sizeof(t->name));
    t->proc = p;
    t->entry = entry;
    t->arg = arg;
    t->prio = (attr && attr->prio) ? attr->prio : DYAD_PRIO_DEFAULT;
    t->base_prio = t->prio;
    t->cpumask = (attr && attr->cpumask) ? attr->cpumask : 0xfu;
    t->stack_base = stk;
    t->stack_size = ssz;
    t->stack_owned = !(attr && attr->stack);
    t->flags = (attr && (attr->flags & DYAD_THREAD_DETACHED)) ? TH_F_DETACHED : 0;
    t->coproc = cp;
    t->coproc_mask = BIT(3);
    t->state = TH_READY;
    stack_canary_stamp(t);
    arch_ctx_init(t, arch_trampoline);
    if (p) {
        if (p->main_tid == 0) p->main_tid = t->tid;
        list_add_tail(&t->proc_node, &p->threads);
    }
#ifndef HOST_TEST
    bool wake_cpu1 = (t->cpumask & BIT(1)) && cpu_id() == 0 && smp_online_count() > 1u;
    if (wake_cpu1) need_resched[1] = true;
#endif
    spin_unlock_irqrestore(&sched_lock, f);
#ifndef HOST_TEST
    if (wake_cpu1) {
        power_auto_unpark_if_needed();
        smp_send_ipi(1);
    }
#endif
    return t;
}

XIP_TEXT bool sched_request_proc_exit(struct proc *p, int code)
{
    uint32_t irq = spin_lock_irqsave(&sched_lock);
    if (!p->main_tid) {
        spin_unlock_irqrestore(&sched_lock, irq);
        return false;
    }
    if (!proc_exiting(p)) {
        p->exit_code = code;
        __atomic_store_n(&p->exit_requested, 1u, __ATOMIC_RELEASE);
        for (int i = 0; i < CONFIG_MAX_THREADS; i++) {
            struct thread *t = &threads[i];
            if (t->proc == p && t->interruptible &&
                (t->state == TH_SLEEPING || t->state == TH_BLOCKED)) {
                t->wait_status = -EINTR;
                t->wake_time_us = 0;
                t->state = TH_READY;
            }
        }
    }
    for (int c = 0; c < CONFIG_MAX_CORES; c++) need_resched[c] = true;
    spin_unlock_irqrestore(&sched_lock, irq);
    for (int c = 0; c < CONFIG_MAX_CORES; c++) smp_send_ipi(c);
    return true;
}

XIP_TEXT bool sched_proc_quiesced(const struct proc *p)
{
    uint32_t irq = spin_lock_irqsave(&sched_lock);
    for (int i = 0; i < CONFIG_MAX_THREADS; i++) {
        if (threads[i].proc == p && threads[i].state != TH_UNUSED) {
            spin_unlock_irqrestore(&sched_lock, irq);
            return false;
        }
    }
    spin_unlock_irqrestore(&sched_lock, irq);
    return true;
}

static uint16_t gang_hint[CONFIG_MAX_CORES];

static int sched_tier(const struct thread *t, ktime_t now)
{
    if (t->policy == SCHED_FIFO || t->policy == SCHED_EDF || t->policy == SCHED_RM)
        return 3;
    if (t->policy == SCHED_SPORADIC) {
        if (t->period_us > 0 && t->budget_max_us > 0 && t->budget_us == 0)
            return 1; /* demote until next period refill */
        (void)now;
        return 3;
    }
    if (t->policy == SCHED_BATCH) return 1;
    if (t->policy == SCHED_IDLE)  return 0;
    return 2; /* RR, PRIO, FAIR, EEVDF */
}

static bool sched_better(const struct thread *cand, const struct thread *best,
                         int cand_dist, int best_dist, uint16_t peer_gang, ktime_t now)
{
    if (!best) return true;
    int ct = sched_tier(cand, now);
    int bt = sched_tier(best, now);
    if (ct != bt) return ct > bt;
    if (ct == 3) {
        if (cand->policy == SCHED_EDF && best->policy == SCHED_EDF &&
            cand->deadline_us != best->deadline_us)
            return cand->deadline_us < best->deadline_us;
        if (cand->policy == SCHED_RM && best->policy == SCHED_RM &&
            cand->period_us && best->period_us && cand->period_us != best->period_us)
            return cand->period_us < best->period_us;
    }
    if (peer_gang && ((cand->gang_id == peer_gang) != (best->gang_id == peer_gang)))
        return cand->gang_id == peer_gang;
    if (cand->prio != best->prio) return cand->prio > best->prio;
    if (cand->policy == SCHED_EEVDF && best->policy == SCHED_EEVDF) {
        if (cand->vdeadline != best->vdeadline) return cand->vdeadline < best->vdeadline;
    }
    if ((cand->policy == SCHED_FAIR || cand->policy == SCHED_EEVDF) &&
        (best->policy == SCHED_FAIR || best->policy == SCHED_EEVDF) &&
        cand->vruntime != best->vruntime)
        return cand->vruntime < best->vruntime;
    return cand_dist < best_dist;
}

static uint32_t g_isolated_mask = 0;
static uint32_t g_deadline_misses = 0;
static uint32_t g_gang_ipis = 0;
static bool gang_ipi_pending[CONFIG_MAX_CORES];

uint32_t sched_deadline_miss_count(void) { return g_deadline_misses; }
uint32_t sched_gang_ipi_count(void) { return g_gang_ipis; }

static bool thread_is_stopped(const struct thread *t)
{
    return t && t->proc && t->proc->pid != 0 &&
           __atomic_load_n(&t->proc->frozen, __ATOMIC_ACQUIRE);
}

static struct thread *pick_next(int core)
{
    uint32_t gbit = 1u << core;
    ktime_t now = ktime_get_us();
    uint16_t peer_gang = gang_hint[core ^ 1];
    struct thread *best = NULL;
    struct thread *fallback_throttled = NULL;
    int best_distance = CONFIG_MAX_THREADS;
    bool best_elig = false;

    /* Pass 1: wake sleepers and compute weighted avg vruntime over core-eligible FAIR/EEVDF tasks */
    uint64_t wsum_vr = 0, wsum = 0;
    for (int i = 0; i < CONFIG_MAX_THREADS; i++) {
        struct thread *t = &threads[i];
        if ((t->state == TH_SLEEPING || t->state == TH_BLOCKED) && t->wake_time_us && now >= t->wake_time_us) {
            t->state = TH_READY;
            t->wake_time_us = 0;
            t->wait_status = -ETIMEDOUT;
        }
        if (t->state == TH_READY && !(t->flags & TH_F_IDLE) &&
            !thread_is_stopped(t) && !proc_suspending(t->proc) &&
            (t->cpumask & gbit) && (t->policy == SCHED_EEVDF || t->policy == SCHED_FAIR)) {
            int rg = t->proc ? t->proc->rgroup_id : 0;
            if ((rgroup_cpuset(rg) & gbit) && !rgroup_cpu_throttled(rg)) {
                uint64_t w = t->weight ? t->weight : 100u;
                wsum_vr += t->vruntime * w;
                wsum += w;
            }
        }
    }
    uint64_t avg_vr = 0u;

    /* Pass 2: select best runnable thread honoring freeze, strict quota, EEVDF eligibility, RT misses, and gang hint */
    for (int i = 0; i < CONFIG_MAX_THREADS; i++) {
        struct thread *t = &threads[i];
        if (t->state != TH_READY || (t == cur_thread[core ^ 1])) continue;
        if (t->flags & TH_F_IDLE) continue;
        if (proc_suspending(t->proc)) continue;
        /* An exiting thread must finish any syscall it interrupted. */
        if (proc_exiting(t->proc) && (t->cpumask & gbit)) {
            best = t;
            break;
        }
        if (thread_is_stopped(t)) continue;
        if (!(t->cpumask & gbit)) continue;
        int rg = t->proc ? t->proc->rgroup_id : 0;
        if (!(rgroup_cpuset(rg) & gbit)) continue;
        /* Keep non-pinned non-RT threads off isolated cores */
        if ((g_isolated_mask & gbit) && !(t->flags & TH_F_PINNED) && sched_tier(t, now) < 3)
            continue;
        if (t->policy == SCHED_EDF && t->deadline_us && (uint64_t)now > t->deadline_us) {
            if (!(t->flags & TH_F_DL_MISSED)) {
                t->flags |= TH_F_DL_MISSED;
                g_deadline_misses++;
                rgroup_record_stall(rg, RG_RT, (uint32_t)MIN((uint64_t)now - t->deadline_us, 1000000ull));
            }
        }
        if (rgroup_cpu_throttled(rg)) {
            rgroup_record_stall(rg, RG_CPU, 1000u);
            if (!rgroup_cpu_quota_strict(rg) && !fallback_throttled)
                fallback_throttled = t;
            continue;
        }
        bool cand_elig = true;
        if (t->policy == SCHED_EEVDF) {
            if (wsum) {
                avg_vr = wsum_vr / wsum;
                wsum = 0;
            }
            int64_t raw_lag_ms = ((int64_t)avg_vr - (int64_t)t->vruntime) / 1000;
            if (raw_lag_ms > 32767) raw_lag_ms = 32767;
            if (raw_lag_ms < -32768) raw_lag_ms = -32768;
            t->lag_ms = (int16_t)raw_lag_ms;
            cand_elig = (t->lag_ms >= 0);
        }
        int distance = (i + CONFIG_MAX_THREADS - next_slot[core][t->prio]) % CONFIG_MAX_THREADS;
        bool take = false;
        if (!best) take = true;
        else if (sched_tier(t, now) == 2 && sched_tier(best, now) == 2 &&
                 t->policy == SCHED_EEVDF && best->policy == SCHED_EEVDF &&
                 cand_elig != best_elig)
            take = cand_elig;
        else
            take = sched_better(t, best, distance, best_distance, peer_gang, now);
        if (take) {
            best = t;
            best_distance = distance;
            best_elig = cand_elig;
        }
    }
    if (!best) best = fallback_throttled;
    if (!best) {
        gang_hint[core] = 0;
        return idle_thread[core];
    }
    gang_hint[core] = best->gang_id;
    if (best->gang_id && gang_hint[core ^ 1] != best->gang_id) {
        need_resched[core ^ 1] = true;
        gang_ipi_pending[core ^ 1] = true;
    }
    next_slot[core][best->prio] = (best - threads + 1) % CONFIG_MAX_THREADS;
    return best;
}

static void *user_trap_top(struct thread *t)
{
    if (!t->proc || !t->proc->user_stack) return NULL;
    return (char *)t->stack_base + t->stack_size;
}

/* sched_lock held. Save while we are still on the owning CPU, before
   arch_ctx_switch publishes the outgoing thread to the other core. */
static void coproc_update_on_switch(int c, struct thread *next)
{
    uint32_t mask = 0;
    for (unsigned idx = 0; idx < 2; ++idx) {
        uint32_t bit = idx ? BIT(3) : BIT(0);
        struct thread *owner = coproc_owner[c][idx];
        if (owner && owner != next &&
            (!CONFIG_LAZY_COPROC || (idx && owner->proc && owner->proc->pid != 0) ||
             owner->cpumask != BIT((unsigned)c))) {
            struct coproc_ctx *old = owner->coproc;
            arch_cpenable_set(bit);
            if (idx) arch_cp3_save(old->pie);
            else arch_cp0_save(old->fpu);
            coproc_owner[c][idx] = NULL;
        }
        if (!next || !(next->coproc_mask & bit)) continue;
        if ((!CONFIG_LAZY_COPROC || (idx && next->proc && next->proc->pid != 0)) &&
            coproc_owner[c][idx] != next) {
            struct coproc_ctx *ctx = next->coproc;
            arch_cpenable_set(bit);
            if (idx) arch_cp3_restore(ctx->pie);
            else arch_cp0_restore(ctx->fpu);
            coproc_owner[c][idx] = next;
        }
        if (coproc_owner[c][idx] == next) mask |= bit;
    }
    arch_cpenable_set(mask);
}

static void sp_guard_update(int c, struct thread *next)
{
    if (!next || !next->stack_base || next->stack_size < 1024 ||
        (next->proc && next->proc->user_stack)) {
        arch_dbg_clear_sp_bounds(c);
        return;
    }
    arch_dbg_set_sp_bounds(c, (uintptr_t)next->stack_base + 16u,
                           (uintptr_t)next->stack_base + next->stack_size - 4u);
}

void sched_lazy_coproc_trap(int cp)
{
    if (cp != 0 && cp != 3) return;
    int idx = (cp == 3) ? 1 : 0;
    int c = cpu_id();
    struct thread *t = cur_thread[c];
    if (!t) {
        arch_cpenable_set(arch_cpenable_get() | BIT(cp));
        return;
    }
    if (!t->coproc) {
        void *ctx = kmemalign(16, sizeof(struct coproc_ctx), MEM_INTERNAL | MEM_ZERO);
        if (!ctx) {
            if (t->proc && t->proc->pid != 0) proc_exit(t->proc, -ENOMEM);
            panic("OOM coproc ctx");
        }
        t->coproc = ctx;
    }
    uint32_t bit = BIT(cp);
    uint32_t f = spin_lock_irqsave(&sched_lock);
    /* In both modes, allocate on first use. Only lazy mode needs pinning. */
    uint32_t here = BIT((unsigned)c);
    if (CONFIG_LAZY_COPROC && (t->cpumask & here)) t->cpumask = here;
    struct thread *owner = coproc_owner[c][idx];
    arch_cpenable_set(arch_cpenable_get() | bit);
    if (owner && owner != t && owner->coproc && (owner->coproc_mask & bit)) {
        struct coproc_ctx *oc = owner->coproc;
        if (cp == 0) arch_cp0_save(oc->fpu);
        else arch_cp3_save(oc->pie);
    }
    struct coproc_ctx *nc = t->coproc;
    if (cp == 0) arch_cp0_restore(nc->fpu);
    else arch_cp3_restore(nc->pie);
    t->coproc_mask |= (uint8_t)bit;
    coproc_owner[c][idx] = t;
    spin_unlock_irqrestore(&sched_lock, f);
}

void sched_preempt_disable(void)
{
    preempt_count[cpu_id()]++;
    barrier();
}

void sched_preempt_enable(void)
{
    int c = cpu_id();
    barrier();
    if (preempt_count[c]) preempt_count[c]--;
}

bool sched_should_preempt(void)
{
    int c = cpu_id();
    return need_resched[c] && preempt_count[c] == 0;
}

bool sched_preemptible(void)
{
    return preempt_count[cpu_id()] == 0;
}

static void boost_prio_internal(struct thread *t, uint8_t prio, bool inc_ref)
{
    if (!t || t < threads || t >= threads + CONFIG_MAX_THREADS) return;
    int ipi_core = -1;
    uint32_t f = spin_lock_irqsave(&sched_lock);
    if (t->state != TH_UNUSED) {
        if (inc_ref) t->pi_count++;
        if (prio > t->prio) {
            t->prio = prio;
            int tgt = t->core;
            if (cur_thread[tgt] && cur_thread[tgt] != t && t->prio > cur_thread[tgt]->prio) {
                need_resched[tgt] = true;
                if (tgt != cpu_id()) ipi_core = tgt;
            }
        }
    }
    spin_unlock_irqrestore(&sched_lock, f);
    if (ipi_core >= 0) smp_send_ipi(ipi_core);
}

void sched_boost_prio(struct thread *t, uint8_t prio)
{
    boost_prio_internal(t, prio, true);
}

void sched_raise_prio(struct thread *t, uint8_t prio)
{
    boost_prio_internal(t, prio, false);
}

void sched_restore_prio(struct thread *t)
{
    if (!t || t < threads || t >= threads + CONFIG_MAX_THREADS) return;
    uint32_t f = spin_lock_irqsave(&sched_lock);
    if (t->state != TH_UNUSED) {
        if (t->pi_count) t->pi_count--;
        if (!t->pi_count) t->prio = t->base_prio;
    }
    spin_unlock_irqrestore(&sched_lock, f);
}

static void reap_zombies(void)
{
    for (;;) {
        void *stk = NULL, *cp = NULL;
        bool reaped = false;
        uint32_t f = spin_lock_irqsave(&sched_lock);
        for (int i = 0; i < CONFIG_MAX_THREADS; i++) {
            struct thread *t = &threads[i];
            if (t->state == TH_ZOMBIE && ((t->flags & TH_F_DETACHED) || proc_exiting(t->proc)) &&
                t != cur_thread[0] && t != cur_thread[1]) {
                stk = t->stack_owned ? t->stack_base : NULL;
                cp = t->coproc;
                t->coproc = NULL;
                t->coproc_mask = 0;
                if (t->proc && !(t->flags & TH_F_KERNEL)) list_del(&t->proc_node);
                t->state = TH_UNUSED;
                reaped = true;
                break;
            }
        }
        spin_unlock_irqrestore(&sched_lock, f);
        if (!reaped) break;
        if (cp) kfree(cp);
        if (stk) kfree(stk);
    }
}

static ktime_t rt_slice_start[CONFIG_MAX_CORES];

void sched_resched(void)
{
    reap_zombies();
    ktime_t sw_now = ktime_get_us();
    uint32_t f = spin_lock_irqsave(&sched_lock);
    int c = cpu_id();
    need_resched[c] = false;
    struct thread *prev = cur_thread[c];
    if (!prev) {
        spin_unlock_irqrestore(&sched_lock, f);
        return;
    }
    stack_canary_check(prev);
    if (prev->state == TH_RUNNING)
        prev->state = TH_READY;
    struct thread *next = pick_next(c);
    if (!next || next == prev) {
        if (prev->state == TH_READY) prev->state = TH_RUNNING;
        spin_unlock_irqrestore(&sched_lock, f);
        return;
    }
    int rt_pid = 0, rt_core = c;
    uint32_t rt_dur = 0u;
    if ((prev->policy == SCHED_EDF || prev->policy == SCHED_RM || prev->policy == SCHED_SPORADIC) &&
        rt_slice_start[c] > 0 && sw_now > rt_slice_start[c]) {
        rt_pid = prev->proc ? prev->proc->pid : 0;
        ktime_t dt = sw_now - rt_slice_start[c];
        rt_dur = dt > (ktime_t)UINT32_MAX ? UINT32_MAX : (uint32_t)dt;
    }
    rt_slice_start[c] = (next->policy == SCHED_EDF || next->policy == SCHED_RM || next->policy == SCHED_SPORADIC)
                        ? sw_now : 0;
    next->core = (uint8_t)c;
    next->state = TH_RUNNING;
    next->slice = CONFIG_SCHED_SLICE_TICKS;
    cur_thread[c] = next;
    power_core_activity(c, (next->flags & TH_F_IDLE) != 0);
    coproc_update_on_switch(c, next);
    arch_dbg_clear_sp_bounds(c);
    void **old_sp = &prev->sp;
    void *new_sp = next->sp;
    bool send_gang_ipi = gang_ipi_pending[c ^ 1];
    gang_ipi_pending[c ^ 1] = false;
    arch_ctx_switch(old_sp, new_sp, &sched_lock, user_trap_top(next));
    int c_after = cpu_id();
    sp_guard_update(c_after, cur_thread[c_after]);
    if (send_gang_ipi) {
        g_gang_ipis++;
        smp_send_ipi(c_after ^ 1);
    }
    arch_irq_restore(f);
    if (rt_dur > 0u) {
        extern void rb_rt_record_exec_core(int pid, int core, uint32_t dur_us);
        rb_rt_record_exec_core(rt_pid, rt_core, rt_dur);
    }
}

void sched_start(void)
{
    int c = cpu_id();
    spin_lock_irqsave(&sched_lock);
    struct thread *t = pick_next(c);
    if (!t) panic("no idle thread");
    t->core = (uint8_t)c;
    t->state = TH_RUNNING;
    t->slice = CONFIG_SCHED_SLICE_TICKS;
    rt_slice_start[c] = (t->policy == SCHED_EDF || t->policy == SCHED_RM || t->policy == SCHED_SPORADIC)
                        ? ktime_get_us() : 0;
    cur_thread[c] = t;
    power_core_activity(c, (t->flags & TH_F_IDLE) != 0);
    coproc_update_on_switch(c, t);
    arch_dbg_clear_sp_bounds(c);
    void *dummy = NULL;
    arch_ctx_switch(&dummy, t->sp, &sched_lock, user_trap_top(t));
    for (;;) { }
}

void sched_start_ap(void)
{
    sched_start();
}

void sched_tick(void)
{
    int c = cpu_id();
    total_ticks[c]++;
    win_total[c]++;
    rcu_quiescent_state(c);
    uint32_t tick_us = 1000000u / CONFIG_TICK_HZ;
    struct thread *t = cur_thread[c];
    if (t && (t->flags & TH_F_IDLE)) {
        idle_ticks[c]++;
        win_idle[c]++;
    }
    if (t) {
        t->runtime_us += tick_us;
        if (!(t->flags & TH_F_IDLE)) {
            int rg = t->proc ? t->proc->rgroup_id : 0;
            rgroup_charge_cpu(rg, tick_us);
            if (t->policy == SCHED_FAIR || t->policy == SCHED_EEVDF) {
                uint32_t w = t->weight ? t->weight : 100u;
                uint64_t dv = ((uint64_t)tick_us * 100ull) / w;
                t->vruntime += dv ? dv : 1u;
                t->vdeadline = t->vruntime + ((uint64_t)CONFIG_SCHED_SLICE_TICKS * tick_us * 100ull) / w;
            }
            if ((t->policy == SCHED_SPORADIC || t->policy == SCHED_EDF || t->policy == SCHED_RM) &&
                t->period_us > 0 && t->budget_max_us > 0) {
                if (t->budget_us > tick_us) t->budget_us -= tick_us;
                else {
                    t->budget_us = 0;
                    need_resched[c] = true;
                }
                if ((t->runtime_us % t->period_us) < tick_us)
                    t->budget_us = t->budget_max_us;
            }
            if (t->slice) t->slice--;
            if (!t->slice && !t->cooperative) {
                t->slice = CONFIG_SCHED_SLICE_TICKS;
                need_resched[c] = true;
            }
        }
    }
    if (win_total[c] >= 100u) {
        uint32_t busy = win_total[c] > win_idle[c] ? (win_total[c] - win_idle[c]) : 0u;
        uint32_t sample = (busy * 100u) / win_total[c];
        if (!cpu_load_init[c]) {
            cpu_load_ema[c] = (uint8_t)sample;
            cpu_load_init[c] = true;
        } else {
            cpu_load_ema[c] = (uint8_t)((cpu_load_ema[c] * 3u + sample + 2u) / 4u);
        }
        win_total[c] = 0;
        win_idle[c] = 0;
    }
}

void sched_yield(void) { sched_resched(); }

static ktime_t deadline_us(ktime_t delay)
{
    ktime_t now = ktime_get_us();
    return now + MIN(delay, INT64_MAX - now);
}

void sched_sleep_us(ktime_t us)
{
    if (us <= 0) { sched_yield(); return; }
    uint32_t f = spin_lock_irqsave(&sched_lock);
    struct thread *t = cur_thread[cpu_id()];
    if (t && !proc_exiting(t->proc)) {
        t->interruptible = true;
        t->wake_time_us = deadline_us(us);
        t->state = TH_SLEEPING;
    }
    spin_unlock_irqrestore(&sched_lock, f);
    sched_resched();
}

static void prepare_block(ktime_t timeout_us, bool interruptible)
{
    uint32_t f = spin_lock_irqsave(&sched_lock);
    struct thread *t = cur_thread[cpu_id()];
    if (t) {
        t->interruptible = interruptible;
        if (interruptible && proc_exiting(t->proc)) {
            t->wait_status = -EINTR;
        } else {
            t->wake_time_us = timeout_us > 0 ? deadline_us(timeout_us) : 0;
            t->wait_status = 0;
            t->state = TH_BLOCKED;
        }
    }
    spin_unlock_irqrestore(&sched_lock, f);
}

void sched_prepare_block(ktime_t timeout_us)
{
    prepare_block(timeout_us, false);
}

void sched_prepare_interruptible(ktime_t timeout_us)
{
    prepare_block(timeout_us, true);
}

void sched_block_current(ktime_t timeout_us)
{
    sched_prepare_block(timeout_us);
    sched_resched();
}

void sched_unblock(struct thread *t, int status)
{
    if (!t) return;
    uint32_t f = spin_lock_irqsave(&sched_lock);
    int tgt = -1;
    if (t->state == TH_BLOCKED || t->state == TH_SLEEPING) {
        t->wait_status = status;
        t->wake_time_us = 0;
        t->state = TH_READY;
        tgt = t->core;
        if (cur_thread[tgt] && t->prio > cur_thread[tgt]->prio)
            need_resched[tgt] = true;
    }
    spin_unlock_irqrestore(&sched_lock, f);
    if (tgt >= 0 && tgt != cpu_id()) smp_send_ipi(tgt);
}

void thread_exit(void *retval)
{
    uint32_t f = spin_lock_irqsave(&sched_lock);
    struct thread *t = cur_thread[cpu_id()];
    t->retval = retval;
    t->state = TH_ZOMBIE;
    for (int c = 0; c < CONFIG_MAX_CORES; c++) {
        if (coproc_owner[c][0] == t) coproc_owner[c][0] = NULL;
        if (coproc_owner[c][1] == t) coproc_owner[c][1] = NULL;
    }
    spin_unlock_irqrestore(&sched_lock, f);
    wq_wake_all(&join_global_wq);
    sched_resched();
    for (;;) { }
}

struct thread *thread_find(int tid)
{
    for (int i = 0; i < CONFIG_MAX_THREADS; i++)
        if (threads[i].state != TH_UNUSED && threads[i].tid == tid)
            return &threads[i];
    return NULL;
}

static int thread_join_impl(int tid, void **retval, const struct proc *owner)
{
    for (;;) {
        uint32_t f = spin_lock_irqsave(&sched_lock);
        struct thread *t = thread_find(tid);
        if (!t || t == current_thread()) {
            spin_unlock_irqrestore(&sched_lock, f);
            return t ? -EDEADLK : -ESRCH;
        }
        if (owner && (t->proc != owner || t->tid == owner->main_tid || (t->flags & TH_F_KERNEL))) {
            spin_unlock_irqrestore(&sched_lock, f);
            return -EPERM;
        }
        if (t->flags & TH_F_DETACHED) {
            spin_unlock_irqrestore(&sched_lock, f);
            return -EINVAL;
        }
        if (t->state == TH_ZOMBIE && t != cur_thread[0] && t != cur_thread[1]) {
            if (retval) *retval = t->retval;
            void *stk = t->stack_owned ? t->stack_base : NULL;
            void *cp = t->coproc;
            t->coproc = NULL;
            t->coproc_mask = 0;
            if (t->proc && !(t->flags & TH_F_KERNEL)) list_del(&t->proc_node);
            t->state = TH_UNUSED;
            spin_unlock_irqrestore(&sched_lock, f);
            if (cp) kfree(cp);
            if (stk) kfree(stk);
            return 0;
        }
        spin_unlock_irqrestore(&sched_lock, f);
        int rc = wq_wait_interruptible(&join_global_wq, 10000);
        if (rc == -EINTR) return rc;
    }
}

int thread_join(int tid, void **retval)
{
    return thread_join_impl(tid, retval, NULL);
}

int thread_join_user(struct proc *owner, int tid, void **retval)
{
    return thread_join_impl(tid, retval, owner);
}

int thread_set_affinity(int tid, uint32_t cpumask)
{
    extern unsigned smp_online_count(void);
    unsigned local = (1u << smp_online_count()) - 1u;
    if (cpumask && !(cpumask & local)) return -EINVAL;
    int ipi_core = -1;
    uint32_t irq = spin_lock_irqsave(&sched_lock);
    struct thread *t = tid ? thread_find(tid) : current_thread();
    if (!t) { spin_unlock_irqrestore(&sched_lock, irq); return -ESRCH; }
    uint32_t requested = cpumask ? (cpumask & local) : local;
    int tgt = t->core;
    if (cur_thread[tgt] != t && requested != BIT((unsigned)tgt) &&
        (coproc_owner[tgt][0] == t || coproc_owner[tgt][1] == t)) {
        spin_unlock_irqrestore(&sched_lock, irq);
        return -EBUSY;
    }
    t->cpumask = requested;
    if (requested == BIT((unsigned)tgt)) t->flags |= TH_F_PINNED;
    else t->flags &= ~TH_F_PINNED;
    if (t->state == TH_RUNNING && !(t->cpumask & BIT((unsigned)tgt))) {
        need_resched[tgt] = true;
        if (tgt != cpu_id()) ipi_core = tgt;
    }
    spin_unlock_irqrestore(&sched_lock, irq);
    if (ipi_core >= 0) smp_send_ipi(ipi_core);
    return 0;
}

int thread_set_prio(int tid, int prio)
{
    if (prio < DYAD_PRIO_MIN) prio = DYAD_PRIO_MIN;
    if (prio > DYAD_PRIO_MAX) prio = DYAD_PRIO_MAX;
    uint32_t irq = spin_lock_irqsave(&sched_lock);
    struct thread *t = tid ? thread_find(tid) : current_thread();
    if (!t) { spin_unlock_irqrestore(&sched_lock, irq); return -ESRCH; }
    t->base_prio = (uint8_t)prio;
    if (!t->pi_count || prio > t->prio) t->prio = (uint8_t)prio;
    spin_unlock_irqrestore(&sched_lock, irq);
    return 0;
}

static uint8_t  g_thermal_pressure = 0;
static uint64_t g_migrations = 0;
static uint64_t g_steals[CONFIG_MAX_CORES];
static uint32_t g_load_avg_x100[3];

const char *sched_policy_name(enum sched_policy p)
{
    static const char *const names[SCHED_POLICY_COUNT] = {
        "RR", "FIFO", "PRIO", "FAIR", "EEVDF", "EDF", "RM", "SPORADIC", "BATCH", "IDLE"
    };
    return ((unsigned)p < SCHED_POLICY_COUNT) ? names[p] : "UNK";
}

bool sched_admit_rt(uint32_t period_us, uint32_t budget_us)
{
    if (period_us == 0 || budget_us == 0 || budget_us > period_us) return false;
    uint64_t util_x1000 = ((uint64_t)budget_us * 1000ull) / period_us;
    uint32_t f = spin_lock_irqsave(&sched_lock);
    for (int i = 0; i < CONFIG_MAX_THREADS; i++) {
        const struct thread *t = &threads[i];
        if (t->state != TH_UNUSED &&
            (t->policy == SCHED_EDF || t->policy == SCHED_RM || t->policy == SCHED_SPORADIC) &&
            t->period_us > 0) {
            util_x1000 += ((uint64_t)t->budget_max_us * 1000ull) / t->period_us;
        }
    }
    spin_unlock_irqrestore(&sched_lock, f);
    /* Liu-Layland dual-core admission cap: 180% total utilization (90% per core) */
    return util_x1000 <= 1800ull;
}

int thread_set_policy(int tid, enum sched_policy pol, uint32_t weight,
                      uint32_t period_us, uint32_t budget_us, uint64_t deadline_us)
{
    if ((unsigned)pol >= SCHED_POLICY_COUNT) return -EINVAL;
    bool is_rt = (pol == SCHED_EDF || pol == SCHED_RM || pol == SCHED_SPORADIC);
    if (is_rt && (period_us == 0) != (budget_us == 0)) return -EINVAL;
    if (is_rt && period_us > 0 && budget_us > period_us) return -EINVAL;
    uint32_t f = spin_lock_irqsave(&sched_lock);
    struct thread *t = tid ? thread_find(tid) : current_thread();
    if (!t) { spin_unlock_irqrestore(&sched_lock, f); return -ESRCH; }
    if (is_rt && period_us > 0 && budget_us > 0) {
        uint64_t util_x1000 = ((uint64_t)budget_us * 1000ull) / period_us;
        for (int i = 0; i < CONFIG_MAX_THREADS; i++) {
            const struct thread *o = &threads[i];
            if (o != t && o->state != TH_UNUSED &&
                (o->policy == SCHED_EDF || o->policy == SCHED_RM || o->policy == SCHED_SPORADIC) &&
                o->period_us > 0) {
                util_x1000 += ((uint64_t)o->budget_max_us * 1000ull) / o->period_us;
            }
        }
        if (util_x1000 > 1800ull) { spin_unlock_irqrestore(&sched_lock, f); return -EAGAIN; }
        int rg = t->proc ? t->proc->rgroup_id : 0;
        uint32_t rlim = rgroup_rt_budget_us(rg);
        if (rlim > 0 && budget_us > rlim) {
            spin_unlock_irqrestore(&sched_lock, f);
            return -EPERM;
        }
    }
    t->policy = pol;
    t->weight = weight ? weight : 100u;
    t->period_us = period_us;
    t->budget_max_us = budget_us;
    t->budget_us = budget_us;
    t->deadline_us = deadline_us;
    t->flags &= ~TH_F_DL_MISSED;
    t->cooperative = (pol == SCHED_FIFO);
    if (pol == SCHED_IDLE) t->prio = 0;
    else if (pol == SCHED_BATCH && t->prio > 8) t->prio = 8;
    else if (pol == SCHED_EDF || pol == SCHED_RM || pol == SCHED_FIFO) {
        if (t->prio < 24) t->prio = 24;
    }
    spin_unlock_irqrestore(&sched_lock, f);
    return 0;
}

int thread_set_gang(int tid, uint16_t gang_id)
{
    uint32_t f = spin_lock_irqsave(&sched_lock);
    struct thread *t = tid ? thread_find(tid) : current_thread();
    if (!t) { spin_unlock_irqrestore(&sched_lock, f); return -ESRCH; }
    t->gang_id = gang_id;
    spin_unlock_irqrestore(&sched_lock, f);
    return 0;
}

int sched_set_isolated_cores(uint32_t mask)
{
    if ((mask & 3u) == 3u) return -EINVAL; /* at least one core must remain general */
    g_isolated_mask = mask & 3u;
    return 0;
}

uint32_t sched_get_isolated_cores(void) { return g_isolated_mask; }

bool sched_core_can_park(int core)
{
    if (core < 0 || core >= CONFIG_MAX_CORES) return false;
    uint32_t bit = BIT((uint32_t)core);
    ktime_t now = ktime_get_us();
    uint32_t f = spin_lock_irqsave(&sched_lock);
    for (int i = 0; i < CONFIG_MAX_THREADS; i++) {
        const struct thread *t = &threads[i];
        if ((t->state == TH_UNUSED || t->state == TH_ZOMBIE) || (t->flags & TH_F_IDLE))
            continue;
        if ((t->cpumask & 3u) == bit && !(t->flags & TH_F_KERNEL)) {
            spin_unlock_irqrestore(&sched_lock, f);
            return false;
        }
        if (t->core == (uint8_t)core &&
            (t->state == TH_RUNNING || (t->state == TH_READY && sched_tier(t, now) >= 3))) {
            spin_unlock_irqrestore(&sched_lock, f);
            return false;
        }
    }
    spin_unlock_irqrestore(&sched_lock, f);
    return true;
}

int sched_wait_frozen_safe(uint32_t timeout_us)
{
    ktime_t deadline = ktime_get_us() + (ktime_t)timeout_us;
    need_resched[0] = true;
    need_resched[1] = true;
#ifndef HOST_TEST
    int self = cpu_id();
    smp_send_ipi(self ^ 1);
#endif
    for (;;) {
        bool busy = false;
        uint32_t f = spin_lock_irqsave(&sched_lock);
        for (int c = 0; c < CONFIG_MAX_CORES; c++) {
            if (cur_thread[c] && proc_suspending(cur_thread[c]->proc)) { busy = true; break; }
        }
        spin_unlock_irqrestore(&sched_lock, f);
        if (!busy) return 0;
        if (ktime_get_us() >= deadline) return -ETIMEDOUT;
        sched_yield();
    }
}

void sched_thermal_pressure(uint8_t pct) { g_thermal_pressure = pct > 100u ? 100u : pct; }

void sched_balance_tick(void)
{
    uint32_t l0 = sched_cpu_load(0), l1 = sched_cpu_load(1);
    uint32_t avg = ((l0 + l1) * 100u) / 200u; /* x100 scale: 0..200 for 2 cores */
    uint32_t inst = ((l0 + l1) * 100u) / 100u;
    g_load_avg_x100[0] = (g_load_avg_x100[0] * 15u + inst) / 16u;
    g_load_avg_x100[1] = (g_load_avg_x100[1] * 63u + inst) / 64u;
    g_load_avg_x100[2] = (g_load_avg_x100[2] * 127u + inst) / 128u;
    (void)avg;

    /* Work-stealing check between core 0 and core 1 (cache, thermal & energy aware) */
    extern uint32_t sched_energy_cost(int core, uint32_t est_us);
    uint32_t threshold = (g_thermal_pressure >= 70u) ? 10u : 30u;
    if (l0 > l1 + threshold || l1 > l0 + threshold) {
        int busy = (l0 > l1) ? 0 : 1;
        int dst = busy ^ 1;
        if (g_isolated_mask & BIT((unsigned)dst)) return;
        if (g_thermal_pressure < 70u &&
            sched_energy_cost(dst, 1000u) > sched_energy_cost(busy, 1000u))
            return;
        uint32_t f = spin_lock_irqsave(&sched_lock);
        struct thread *best = NULL;
        for (int i = 0; i < CONFIG_MAX_THREADS; i++) {
            struct thread *t = &threads[i];
            if (t->state != TH_READY || t->core != busy ||
                (t->flags & (TH_F_IDLE | TH_F_PINNED)) ||
                !(t->cpumask & BIT((unsigned)dst)) ||
                coproc_owner[busy][0] == t || coproc_owner[busy][1] == t)
                continue;
            int rg = t->proc ? t->proc->rgroup_id : 0;
            if (!(rgroup_cpuset(rg) & BIT((unsigned)dst))) continue;
            if (!best) best = t;
            else if (t->policy == SCHED_BATCH && best->policy != SCHED_BATCH)
                best = t; /* prefer cold batch task over cache-warm interactive task */
            else if (t->migrations < best->migrations)
                best = t;
            else if (t->prio > best->prio && t->migrations == best->migrations)
                best = t;
        }
        if (best) {
            best->core = (uint8_t)dst;
            best->migrations++;
            g_migrations++;
            g_steals[dst]++;
        }
        spin_unlock_irqrestore(&sched_lock, f);
    }
}

ktime_t sched_next_wake_us(void)
{
    ktime_t now = ktime_get_us();
    ktime_t best = 50000;
    uint32_t f = spin_lock_irqsave(&sched_lock);
    for (int i = 0; i < CONFIG_MAX_THREADS; i++) {
        if (threads[i].state == TH_SLEEPING && threads[i].wake_time_us > now) {
            ktime_t d = threads[i].wake_time_us - now;
            if (d < best) best = d;
        }
    }
    spin_unlock_irqrestore(&sched_lock, f);
    return best;
}

uint8_t sched_cpu_load(int core)
{
    if (core < 0 || core >= CONFIG_MAX_CORES) return 0;
    if (cpu_load_init[core]) return cpu_load_ema[core];
    uint32_t tot = total_ticks[core];
    if (!tot) return 0;
    uint32_t busy = (tot > idle_ticks[core]) ? (tot - idle_ticks[core]) : 0;
    return (uint8_t)(((uint64_t)busy * 100u) / tot);
}

static uint32_t scan_stack_hwm(const struct thread *t)
{
    if (!t->stack_base || t->stack_size < 1024) return 0;
    const uint32_t *w = (const uint32_t *)t->stack_base;
    size_t words = t->stack_size / 4u;
    size_t start = (w[0] == STACK_CANARY && w[1] == STACK_CANARY &&
                    w[2] == STACK_CANARY && w[3] == STACK_CANARY) ? 4u : 0u;
    size_t idx = start;
    while (idx < words && w[idx] == 0u) idx++;
    return (uint32_t)((words - idx) * 4u);
}

int sched_thread_list(struct dyad_thread_stat *out, int max)
{
    if (!out || max <= 0) return 0;
    int n = 0;
    uint32_t f = spin_lock_irqsave(&sched_lock);
    for (int i = 0; i < CONFIG_MAX_THREADS && n < max; i++) {
        const struct thread *t = &threads[i];
        if (t->state == TH_UNUSED) continue;
        struct dyad_thread_stat *s = &out[n++];
        memset(s, 0, sizeof(*s));
        s->tid = t->tid;
        strlcpy(s->name, t->name, sizeof(s->name));
        s->state = (uint8_t)t->state;
        s->prio = t->prio;
        s->base_prio = t->base_prio;
        s->pi_count = t->pi_count;
        s->core = t->core;
        s->flags = t->flags;
        s->policy = (uint8_t)t->policy;
        s->stack_size = (uint32_t)t->stack_size;
        s->stack_hwm = scan_stack_hwm(t);
        s->runtime_us = (uint32_t)t->runtime_us;
    }
    spin_unlock_irqrestore(&sched_lock, f);
    return n;
}

void sched_get_metrics(struct sched_metrics *out)
{
    if (!out) return;
    memset(out, 0, sizeof(*out));
    out->ctx_switches[0] = total_ticks[0];
    out->ctx_switches[1] = total_ticks[1];
    out->steals[0] = g_steals[0];
    out->steals[1] = g_steals[1];
    out->migrations = g_migrations;
    out->load_avg_x100[0] = g_load_avg_x100[0];
    out->load_avg_x100[1] = g_load_avg_x100[1];
    out->load_avg_x100[2] = g_load_avg_x100[2];
    out->isolated_mask = g_isolated_mask;
    out->parked_mask = smp_ap_parked() ? 2u : 0u;
    out->psi_cpu_pct = (uint8_t)((sched_cpu_load(0) + sched_cpu_load(1)) / 2u);
}

XIP_TEXT int sched_format_stats(char *buf, size_t n)
{
    struct sched_metrics m;
    sched_get_metrics(&m);
    return snprintf(buf, n,
        "load_pct=[c0:%u%% c1:%u%%] avg=[%u.%02u %u.%02u %u.%02u] migrations=%u steals=[%u,%u] "
        "isolated=0x%x parked=0x%x thermal_press=%u%% dl_miss=%u gang_ipi=%u\n",
        (unsigned)sched_cpu_load(0), (unsigned)sched_cpu_load(1),
        (unsigned)(m.load_avg_x100[0] / 100u), (unsigned)(m.load_avg_x100[0] % 100u),
        (unsigned)(m.load_avg_x100[1] / 100u), (unsigned)(m.load_avg_x100[1] % 100u),
        (unsigned)(m.load_avg_x100[2] / 100u), (unsigned)(m.load_avg_x100[2] % 100u),
        (unsigned)m.migrations, (unsigned)m.steals[0], (unsigned)m.steals[1],
        (unsigned)m.isolated_mask, (unsigned)m.parked_mask, (unsigned)g_thermal_pressure,
        (unsigned)g_deadline_misses, (unsigned)g_gang_ipis);
}
