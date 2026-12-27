/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <dyad/kernel.h>
#include <dyad/irq.h>
#include <dyad/sync.h>
#include <dyad/time.h>
#include <dyad/trace.h>
#ifndef HOST_TEST
#include "regs.h"
#else
#define INT_CORE0_MAP(s) (0)
#define INT_CORE1_MAP(s) (0)
#endif

#define IRQ_MAX_SOURCES 99
#define WQ_MAX_ITEMS    32
#define IRQ_MAX_ACTIONS 40

struct irq_action {
    irq_handler_t fn;
    irq_handler_t thread_fn;
    void *arg;
    const char *name;
    int source;
    uint32_t count;
    uint32_t window_count;
    uint32_t max_lat_us;
    uint64_t total_us;
    ktime_t  window_start_us;
    struct work_item bh;
    int8_t next;
    bool attached;
    bool storm_masked;
    bool masked;
};

static struct irq_action actions[IRQ_MAX_ACTIONS];
static int8_t line_head[CONFIG_MAX_CORES][32];
static spinlock_t irq_lock = SPINLOCK_INIT;
static uint32_t storm_limit_per_10ms = 5000u;
static uint32_t total_irqs = 0;

/* Per-core priority deferred workqueue (bottom-half execution) */
#define WQ_PER_CORE  24
#define WQ_OVF_MAX   8
#define WQ_BUDGET_US 2000u

struct wq_ovf_entry {
    struct work_item *w;
    work_fn_t fn;
    void     *arg;
    ktime_t   run_at_us;
    uint8_t   prio;
    uint8_t   core;
    uint8_t   used;
    uint8_t   _pad;
};

static struct work_item *wq_items[CONFIG_MAX_CORES][WQ_PER_CORE];
static struct wq_ovf_entry wq_ovf_ring[WQ_OVF_MAX];
static volatile bool wq_needs_rescan[CONFIG_MAX_CORES];
static uint32_t wq_overflows = 0;
static uint32_t wq_overruns = 0;
static volatile uint32_t wq_running_cnt = 0;
static uint64_t kworker_runtime_us[CONFIG_MAX_CORES];
static spinlock_t wq_lock = SPINLOCK_INIT;
static volatile uint32_t g_kworker_mask = 0;
#ifndef HOST_TEST
#include <dyad/sched.h>
extern void smp_send_ipi(int target_core);
extern void power_auto_unpark_if_needed(void);
static struct wait_queue kworker_wq[CONFIG_MAX_CORES];
static bool kworker_ready = false;

static void kworker_fn(void *arg)
{
    int self = (int)(uintptr_t)arg;
    if (self < 0 || self >= CONFIG_MAX_CORES) self = 0;
    __sync_fetch_and_or(&g_kworker_mask, BIT((uint32_t)self));
    for (;;) {
        ktime_t t0 = ktime_get_us();
        int ran = work_poll_budget(8u, WQ_BUDGET_US);
        ktime_t dt = ktime_get_us() - t0;
        if (dt > 0) kworker_runtime_us[self] += (uint64_t)dt;
        if (ran > 0 && (work_pending_core(self) > 0 || wq_needs_rescan[self])) {
            sched_yield();
            continue;
        }
        uint32_t nd = work_next_delay_us(self);
        uint32_t wait_us = nd < 5000u ? nd : 5000u;
        if (wait_us < 50u) wait_us = 50u;
        (void)wq_wait_timeout(&kworker_wq[self], wait_us);
    }
}

void kworker_init(void)
{
    for (int c = 0; c < CONFIG_MAX_CORES; c++) wq_init(&kworker_wq[c]);
    kworker_ready = true;
    for (int c = 0; c < CONFIG_MAX_CORES; c++) {
        const char *name = c ? "kworker/1" : "kworker/0";
        if (!kthread_create(name, kworker_fn, (void *)(uintptr_t)c, 1792, 20, BIT((uint32_t)c)))
            klog_warn("wq", "failed to create %s", name);
    }
}
#else
void kworker_init(void) { }
#endif

uint32_t kworker_online_mask(void) { return g_kworker_mask; }

void wq_sys_init(void)
{
    memset(wq_items, 0, sizeof(wq_items));
    memset(wq_ovf_ring, 0, sizeof(wq_ovf_ring));
    memset((void *)wq_needs_rescan, 0, sizeof(wq_needs_rescan));
    memset(kworker_runtime_us, 0, sizeof(kworker_runtime_us));
    wq_overflows = 0;
    wq_overruns = 0;
    wq_running_cnt = 0;
    g_kworker_mask = 0;
}

static void wq_drain_overflow_locked(void)
{
    for (int k = 0; k < WQ_OVF_MAX; k++) {
        if (!wq_ovf_ring[k].used) continue;
        struct wq_ovf_entry *e = &wq_ovf_ring[k];
        int target = e->core < CONFIG_MAX_CORES ? e->core : 0;
        int slot = -1;
        for (int i = 0; i < WQ_PER_CORE; i++) {
            if (!wq_items[target][i]) { slot = i; break; }
        }
        if (slot < 0) {
            target ^= 1;
            for (int i = 0; i < WQ_PER_CORE; i++) {
                if (!wq_items[target][i]) { slot = i; break; }
            }
        }
        if (slot < 0) break;
        e->w->fn = e->fn;
        e->w->arg = e->arg;
        e->w->prio = e->prio;
        e->w->core = (uint8_t)target;
        e->w->run_at_us = e->run_at_us;
        e->w->queued = true;
        wq_items[target][slot] = e->w;
        e->used = 0u;
        e->w = NULL;
    }
}

static int wq_enqueue(int core, struct work_item *w, work_fn_t fn, void *arg,
                      uint32_t delay_us, uint8_t prio)
{
    if (!w || !fn) return -EINVAL;
    if (core < 0 || core >= CONFIG_MAX_CORES) core = 0;
    ktime_t run_at = ktime_get_us() + (ktime_t)delay_us;
    uint32_t f = spin_lock_irqsave(&wq_lock);
    if (w->queued) { spin_unlock_irqrestore(&wq_lock, f); return -EALREADY; }
    wq_drain_overflow_locked();
    int target = core;
    int slot = -1;
    for (int i = 0; i < WQ_PER_CORE; i++) {
        if (!wq_items[target][i]) { slot = i; break; }
    }
    if (slot < 0) {
        /* Spill onto sibling core queue before buffering in overflow retry ring */
        target = core ^ 1;
        for (int i = 0; i < WQ_PER_CORE; i++) {
            if (!wq_items[target][i]) { slot = i; break; }
        }
    }
    if (slot < 0) {
        wq_overflows++;
        wq_needs_rescan[core] = true;
        for (int k = 0; k < WQ_OVF_MAX; k++) {
            if (!wq_ovf_ring[k].used) {
                wq_ovf_ring[k].w = w;
                wq_ovf_ring[k].fn = fn;
                wq_ovf_ring[k].arg = arg;
                wq_ovf_ring[k].run_at_us = run_at;
                wq_ovf_ring[k].prio = prio;
                wq_ovf_ring[k].core = (uint8_t)core;
                wq_ovf_ring[k].used = 1u;
                w->queued = true;
                spin_unlock_irqrestore(&wq_lock, f);
                return 0;
            }
        }
        spin_unlock_irqrestore(&wq_lock, f);
        return -ENOSPC;
    }
    w->fn = fn;
    w->arg = arg;
    w->prio = prio;
    w->core = (uint8_t)target;
    w->run_at_us = run_at;
    w->queued = true;
    wq_items[target][slot] = w;
    spin_unlock_irqrestore(&wq_lock, f);
#ifndef HOST_TEST
    if (target == 1) power_auto_unpark_if_needed();
    if (kworker_ready) {
        wq_wake_one(&kworker_wq[target]);
        if (target != cpu_id()) smp_send_ipi(target);
    }
#endif
    return 0;
}

int work_submit_delayed(struct work_item *w, work_fn_t fn, void *arg, uint32_t delay_us)
{
    return wq_enqueue(cpu_id(), w, fn, arg, delay_us, 0u);
}

int work_submit_prio(struct work_item *w, work_fn_t fn, void *arg, uint8_t prio)
{
    return wq_enqueue(cpu_id(), w, fn, arg, 0u, prio);
}

int work_submit_core(int core, struct work_item *w, work_fn_t fn, void *arg, uint8_t prio)
{
    return wq_enqueue(core, w, fn, arg, 0u, prio);
}

int work_submit(struct work_item *w, work_fn_t fn, void *arg)
{
    return wq_enqueue(cpu_id(), w, fn, arg, 0u, 0u);
}

int work_cancel(struct work_item *w)
{
    if (!w) return -EINVAL;
    uint32_t f = spin_lock_irqsave(&wq_lock);
    for (int c = 0; c < CONFIG_MAX_CORES; c++) {
        for (int i = 0; i < WQ_PER_CORE; i++) {
            if (wq_items[c][i] == w) {
                wq_items[c][i] = NULL;
                w->queued = false;
                spin_unlock_irqrestore(&wq_lock, f);
                return 0;
            }
        }
    }
    for (int k = 0; k < WQ_OVF_MAX; k++) {
        if (wq_ovf_ring[k].used && wq_ovf_ring[k].w == w) {
            wq_ovf_ring[k].used = 0u;
            wq_ovf_ring[k].w = NULL;
            w->queued = false;
            spin_unlock_irqrestore(&wq_lock, f);
            return 0;
        }
    }
    spin_unlock_irqrestore(&wq_lock, f);
    return -ENOENT;
}

int work_cancel_sync(struct work_item *w, ktime_t timeout_us)
{
    if (!w) return -EINVAL;
    int r = work_cancel(w);
    if (r == 0) return 0; /* definitively canceled while queued, never executed */
    ktime_t deadline = ktime_get_us() + (timeout_us > 0 ? timeout_us : 50000);
    for (;;) {
        uint32_t f = spin_lock_irqsave(&wq_lock);
        bool running = w->running;
        spin_unlock_irqrestore(&wq_lock, f);
        if (!running) return 1; /* already started/completed — caller must NOT re-run */
        if (ktime_get_us() >= deadline) return -ETIMEDOUT;
#ifndef HOST_TEST
        sched_yield();
#else
        return -EBUSY;
#endif
    }
    return 1;
}

int work_flush_core(int core)
{
    if (core < 0 || core >= CONFIG_MAX_CORES) return -EINVAL;
    int total = 0;
    for (int round = 0; round < 8; round++) {
        int ran = work_poll_budget(WQ_PER_CORE, 0u);
        total += ran;
        if (ran == 0 || work_pending_core(core) == 0u) break;
    }
    return total;
}

int work_flush_all(void)
{
    int total = 0;
    for (int round = 0; round < 8; round++) {
        int ran = work_poll_budget(WQ_PER_CORE * 2u, 0u);
        total += ran;
        if (ran == 0 && work_pending_count() == 0u) break;
    }
    return total;
}

uint32_t work_overflow_count(void) { return wq_overflows; }
uint32_t work_overrun_count(void) { return wq_overruns; }
uint32_t work_running_count(void) { return wq_running_cnt; }

uint64_t work_kworker_runtime_us(int core)
{
    if (core < 0 || core >= CONFIG_MAX_CORES) return 0u;
    return kworker_runtime_us[core];
}

bool work_rescan_pending(int core)
{
    if (core < 0 || core >= CONFIG_MAX_CORES) return false;
    return wq_needs_rescan[core];
}

uint32_t work_pending_core(int core)
{
    if (core < 0 || core >= CONFIG_MAX_CORES) return 0;
    uint32_t n = 0;
    uint32_t f = spin_lock_irqsave(&wq_lock);
    for (int i = 0; i < WQ_PER_CORE; i++)
        if (wq_items[core][i]) n++;
    for (int k = 0; k < WQ_OVF_MAX; k++)
        if (wq_ovf_ring[k].used && wq_ovf_ring[k].core == (uint8_t)core) n++;
    spin_unlock_irqrestore(&wq_lock, f);
    return n;
}

uint32_t work_pending_count(void)
{
    uint32_t n = 0;
    uint32_t f = spin_lock_irqsave(&wq_lock);
    for (int c = 0; c < CONFIG_MAX_CORES; c++)
        for (int i = 0; i < WQ_PER_CORE; i++)
            if (wq_items[c][i]) n++;
    for (int k = 0; k < WQ_OVF_MAX; k++)
        if (wq_ovf_ring[k].used) n++;
    spin_unlock_irqrestore(&wq_lock, f);
    return n;
}

uint32_t work_next_delay_us(int core)
{
    if (core < 0 || core >= CONFIG_MAX_CORES) return 5000u;
    ktime_t now = ktime_get_us();
    uint32_t best = 5000u;
    uint32_t f = spin_lock_irqsave(&wq_lock);
    for (int i = 0; i < WQ_PER_CORE; i++) {
        struct work_item *w = wq_items[core][i];
        if (!w || w->running) continue;
        if (w->run_at_us <= now) { best = 0u; break; }
        ktime_t d = w->run_at_us - now;
        if (d < (ktime_t)best) best = (uint32_t)d;
    }
    spin_unlock_irqrestore(&wq_lock, f);
    return best;
}

int work_poll_budget(uint32_t max_items, uint32_t budget_us)
{
    int self = cpu_id();
    if (self < 0 || self >= CONFIG_MAX_CORES) self = 0;
    if (max_items == 0) max_items = 8u;
    ktime_t t0 = ktime_get_us();
    int ran = 0;
    /* Bounded by both item count and wall-clock execution budget */
    for (uint32_t iter = 0; iter < max_items; iter++) {
        ktime_t now = ktime_get_us();
        if (iter > 0 && budget_us > 0 && now >= t0 && (uint64_t)(now - t0) >= (uint64_t)budget_us)
            break;
        struct work_item *picked = NULL;
        work_fn_t fn = NULL;
        void *arg = NULL;
        uint32_t f = spin_lock_irqsave(&wq_lock);
        wq_drain_overflow_locked();
        bool still_ovf = false;
        for (int k = 0; k < WQ_OVF_MAX; k++) if (wq_ovf_ring[k].used) { still_ovf = true; break; }
        wq_needs_rescan[self] = still_ovf;
        /* Single-pass global priority selection across both cores (local tie-break) */
        int pick_c = -1, pick_i = -1;
        uint8_t best_prio = 0;
        for (int pass = 0; pass < 2; pass++) {
            int c = (pass == 0) ? self : (self ^ 1);
            for (int i = 0; i < WQ_PER_CORE; i++) {
                struct work_item *w = wq_items[c][i];
                if (w && !w->running && w->run_at_us <= now) {
                    if (pick_i < 0 || w->prio > best_prio) {
                        pick_c = c;
                        pick_i = i;
                        best_prio = w->prio;
                    }
                }
            }
        }
        if (pick_i >= 0) {
            picked = wq_items[pick_c][pick_i];
            fn = picked->fn;
            arg = picked->arg;
            picked->queued = false;
            picked->running = true;
            wq_running_cnt++;
            wq_items[pick_c][pick_i] = NULL;
        }
        spin_unlock_irqrestore(&wq_lock, f);
        if (!picked || !fn) break;
        ktime_t cb0 = ktime_get_us();
        fn(arg);
        ktime_t cb_dt = ktime_get_us() - cb0;
#ifndef HOST_TEST
        extern void (*g_prof_wq_hook)(int hist_id, uint32_t us);
        if (g_prof_wq_hook && cb_dt >= 0) g_prof_wq_hook(2, (uint32_t)cb_dt);
#endif
        f = spin_lock_irqsave(&wq_lock);
        picked->running = false;
        if (wq_running_cnt > 0u) wq_running_cnt--;
        if (budget_us > 0 && cb_dt > (ktime_t)budget_us) wq_overruns++;
        spin_unlock_irqrestore(&wq_lock, f);
        ran++;
    }
    return ran;
}

void work_poll(void)
{
    (void)work_poll_budget(8u, WQ_BUDGET_US);
}

void irq_init_local(void)
{
#ifndef HOST_TEST
    int c = cpu_id();
    __asm__ volatile("wsr.intenable %0; rsync" :: "r"(0) : "memory");
    for (int src = 0; src < IRQ_MAX_SOURCES; ++src)
        REG_WRITE(c ? INT_CORE1_MAP(src) : INT_CORE0_MAP(src), S3_IRQ_DISCONNECTED);
    memw();
#endif
}

void irq_init(void)
{
    irq_init_local();
    memset(actions, 0, sizeof(actions));
    for (int i = 0; i < IRQ_MAX_ACTIONS; i++) actions[i].next = -1;
    for (int c = 0; c < CONFIG_MAX_CORES; c++)
        for (int i = 0; i < 32; i++)
            line_head[c][i] = -1;
    total_irqs = 0;
}

int irq_attach_ex(int core, int source, int cpu_int, const char *name,
                  irq_handler_t top_half, irq_handler_t thread_fn, void *arg)
{
    if (core < 0 || core >= CONFIG_MAX_CORES || source < 0 || source >= IRQ_MAX_SOURCES ||
        !irq_line_routable(cpu_int) || (!top_half && !thread_fn))
        return -EINVAL;
#ifndef HOST_TEST
    if (top_half) {
        extern bool irq_verify_iram_addr(uintptr_t fn_addr);
        if (!irq_verify_iram_addr((uintptr_t)top_half))
            klog_warn("irq", "ISR %s top_half %p is outside IRAM", name ? name : "irq", (void *)top_half);
    }
#endif
    uint32_t f = spin_lock_irqsave(&irq_lock);
    /* Reuse existing action for same (core, cpu_int, source) if re-attaching */
    int idx = -1;
    for (int8_t cur = line_head[core][cpu_int]; cur >= 0; cur = actions[cur].next) {
        if (actions[cur].attached && actions[cur].source == source) {
            idx = cur;
            break;
        }
    }
    bool is_new = false;
    if (idx < 0) {
        for (int i = 0; i < IRQ_MAX_ACTIONS; i++) {
            if (!actions[i].attached) {
                idx = i;
                is_new = true;
                break;
            }
        }
    }
    if (idx < 0) {
        spin_unlock_irqrestore(&irq_lock, f);
        return -ENOSPC;
    }
    struct irq_action *s = &actions[idx];
    s->fn = top_half;
    s->thread_fn = thread_fn;
    s->arg = arg;
    s->name = name ? name : "irq";
    s->source = source;
    s->count = 0;
    s->window_count = 0;
    s->max_lat_us = 0;
    s->total_us = 0;
    s->window_start_us = 0;
    s->storm_masked = false;
    s->masked = false;
    s->attached = true;
    if (is_new) {
        s->next = line_head[core][cpu_int];
        line_head[core][cpu_int] = (int8_t)idx;
    }
#ifndef HOST_TEST
    uint32_t map = (core == 0) ? INT_CORE0_MAP(source) : INT_CORE1_MAP(source);
    REG_WRITE(map, (uint32_t)cpu_int);
#endif
    spin_unlock_irqrestore(&irq_lock, f);
    if (core == cpu_id()) irq_enable_line(cpu_int);
    return 0;
}

int irq_attach(int core, int source, int cpu_int, irq_handler_t handler, void *arg)
{
    return irq_attach_ex(core, source, cpu_int, "irq", handler, NULL, arg);
}

void irq_detach(int core, int cpu_int)
{
    if (core < 0 || core >= CONFIG_MAX_CORES || cpu_int < 0 || cpu_int >= 32)
        return;
    struct work_item *to_cancel[IRQ_MAX_ACTIONS];
    int nc = 0;
    uint32_t f = spin_lock_irqsave(&irq_lock);
    int8_t cur = line_head[core][cpu_int];
    line_head[core][cpu_int] = -1;
    while (cur >= 0) {
        int8_t nxt = actions[cur].next;
        if (actions[cur].attached) {
#ifndef HOST_TEST
            int src = actions[cur].source;
            uint32_t map = (core == 0) ? INT_CORE0_MAP(src) : INT_CORE1_MAP(src);
            REG_WRITE(map, S3_IRQ_DISCONNECTED);
#endif
        }
        actions[cur].attached = false;
        actions[cur].storm_masked = false;
        actions[cur].fn = NULL;
        actions[cur].thread_fn = NULL;
        actions[cur].arg = NULL;
        actions[cur].next = -1;
        if (actions[cur].bh.queued && nc < IRQ_MAX_ACTIONS)
            to_cancel[nc++] = &actions[cur].bh;
        actions[cur].bh.queued = false;
        actions[cur].bh.fn = NULL;
        actions[cur].bh.arg = NULL;
        cur = nxt;
    }
    spin_unlock_irqrestore(&irq_lock, f);
    for (int i = 0; i < nc; i++) (void)work_cancel(to_cancel[i]);
    if (core == cpu_id()) irq_disable_line(cpu_int);
}

int irq_set_affinity(int source, int target_core)
{
    if (source < 0 || source >= IRQ_MAX_SOURCES || target_core < 0 || target_core >= CONFIG_MAX_CORES)
        return -EINVAL;
    uint32_t f = spin_lock_irqsave(&irq_lock);
    for (int c = 0; c < CONFIG_MAX_CORES; c++) {
        for (int i = 0; i < 32; i++) {
            int8_t *pp = &line_head[c][i];
            while (*pp >= 0) {
                int8_t cur = *pp;
                if (actions[cur].attached && actions[cur].source == source) {
                    if (c == target_core) {
                        spin_unlock_irqrestore(&irq_lock, f);
                        return 0;
                    }
                    *pp = actions[cur].next;
                    actions[cur].next = line_head[target_core][i];
                    line_head[target_core][i] = cur;
                    bool masked = actions[cur].storm_masked || actions[cur].masked;
#ifndef HOST_TEST
                    REG_WRITE(c ? INT_CORE1_MAP(source) : INT_CORE0_MAP(source), S3_IRQ_DISCONNECTED);
                    if (!masked)
                        REG_WRITE(target_core ? INT_CORE1_MAP(source) : INT_CORE0_MAP(source), (uint32_t)i);
#else
                    (void)masked;
#endif
                    spin_unlock_irqrestore(&irq_lock, f);
                    if (target_core == cpu_id()) irq_enable_line(i);
                    return 0;
                }
                pp = &actions[cur].next;
            }
        }
    }
    spin_unlock_irqrestore(&irq_lock, f);
    return -ENOENT;
}

void irq_balance(void)
{
    static const int bal_lines[2] = { CPU_INT_PERIPH_LO, CPU_INT_PERIPH_HI };
    uint32_t cnt[CONFIG_MAX_CORES] = {0};
    uint32_t f = spin_lock_irqsave(&irq_lock);
    for (int c = 0; c < CONFIG_MAX_CORES; c++) {
        for (int i = 0; i < 32; i++) {
            for (int8_t cur = line_head[c][i]; cur >= 0; cur = actions[cur].next)
                if (actions[cur].attached) cnt[c] += actions[cur].count;
        }
    }
    int busy = (cnt[0] > cnt[1]) ? 0 : 1;
    int idle = busy ^ 1;
    if (cnt[busy] > cnt[idle] + 500u && cnt[busy] > 0) {
        for (int k = 0; k < 2; k++) {
            int i = bal_lines[k];
            if (!irq_line_routable(i)) continue;
            int8_t cur = line_head[busy][i];
            if (cur >= 0 && line_head[idle][i] < 0 && actions[cur].attached &&
                !actions[cur].storm_masked && !actions[cur].masked && actions[cur].count > 100u) {
                int src = actions[cur].source;
                line_head[busy][i] = actions[cur].next;
                actions[cur].next = -1;
                line_head[idle][i] = cur;
#ifndef HOST_TEST
                REG_WRITE(busy ? INT_CORE1_MAP(src) : INT_CORE0_MAP(src), S3_IRQ_DISCONNECTED);
                REG_WRITE(idle ? INT_CORE1_MAP(src) : INT_CORE0_MAP(src), (uint32_t)i);
#endif
                break;
            }
        }
    }
    spin_unlock_irqrestore(&irq_lock, f);
}

void irq_enable_line(int cpu_int)
{
#ifndef HOST_TEST
    if (cpu_int != CPU_INT_TICK && !irq_line_routable(cpu_int)) return;
    uint32_t ps = arch_irq_save();
    uint32_t ena;
    __asm__ volatile("rsr.intenable %0" : "=r"(ena));
    ena |= (1u << cpu_int);
    __asm__ volatile("wsr.intenable %0; rsync" :: "r"(ena));
    arch_irq_restore(ps);
#else
    (void)cpu_int;
#endif
}

void irq_disable_line(int cpu_int)
{
#ifndef HOST_TEST
    if (cpu_int < 0 || cpu_int >= 32) return;
    uint32_t ps = arch_irq_save();
    uint32_t ena;
    __asm__ volatile("rsr.intenable %0" : "=r"(ena));
    ena &= ~(1u << cpu_int);
    __asm__ volatile("wsr.intenable %0; rsync" :: "r"(ena));
    arch_irq_restore(ps);
#else
    (void)cpu_int;
#endif
}

void irq_set_storm_limit(uint32_t max_per_10ms)
{
    storm_limit_per_10ms = max_per_10ms ? max_per_10ms : 5000u;
}

static uint64_t cpu1_park_us;

void irq_account_cpu1_park(ktime_t elapsed)
{
    if (elapsed <= 0) return;
    uint32_t f = spin_lock_irqsave(&irq_lock);
    cpu1_park_us += (uint64_t)elapsed;
    spin_unlock_irqrestore(&irq_lock, f);
}

void irq_dispatch(int cpu_int)
{
    if (cpu_int < 0 || cpu_int >= 32) return;
    int c = cpu_id();
    ktime_t now = ktime_get_us();
    uint8_t pending[IRQ_MAX_ACTIONS];
    uint8_t sources[IRQ_MAX_ACTIONS];
    bool measured[IRQ_MAX_ACTIONS];
    int np = 0;

#ifndef HOST_TEST
    uint32_t status[4];
    uintptr_t base = c ? INT_CORE1_MAP(0) : INT_CORE0_MAP(0);
    for (unsigned i = 0; i < ARRAY_SIZE(status); i++)
        status[i] = REG_READ(base + 0x18cu + 4u * i);
#endif
    uint32_t f = spin_lock_irqsave(&irq_lock);
    unsigned attached = 0;
    for (int8_t cur = line_head[c][cpu_int]; cur >= 0; cur = actions[cur].next) {
        const struct irq_action *s = &actions[cur];
        if (!s->attached || s->storm_masked || s->masked) continue;
        attached++;
    }
    for (int8_t cur = line_head[c][cpu_int]; cur >= 0; cur = actions[cur].next) {
        struct irq_action *s = &actions[cur];
        if (!s->attached || s->storm_masked || s->masked) continue;
        bool active = attached == 1u;
#ifndef HOST_TEST
        active |= (status[(unsigned)s->source / 32u] & BIT((unsigned)s->source % 32u)) != 0;
#endif
        /* Shared handlers still acknowledge their own peripheral status. */
        if (active) {
            if (now - s->window_start_us >= 10000) {
                s->window_start_us = now;
                s->window_count = 0;
            }
            if (++s->window_count > storm_limit_per_10ms && cpu_int != CPU_INT_SW_IPI) {
                s->storm_masked = true;
#ifndef HOST_TEST
                REG_WRITE(base + 4u * s->source, S3_IRQ_DISCONNECTED);
#endif
                continue;
            }
            s->count++;
            total_irqs++;
        }
        measured[np] = active;
        sources[np] = (uint8_t)s->source;
        pending[np++] = (uint8_t)cur;
    }
    uint64_t park_before = cpu1_park_us;
    spin_unlock_irqrestore(&irq_lock, f);
    if (!np) return;

    uint32_t line_us = 0;
    trace_record_event(TRACE_IRQ_ENTER, 4, (uint32_t)cpu_int, (uint32_t)c);
    for (int i = 0; i < np; i++) {
        f = spin_lock_irqsave(&irq_lock);
        struct irq_action *s = &actions[pending[i]];
        bool same = s->attached && !s->masked && !s->storm_masked && s->source == sources[i];
        irq_handler_t fn = same ? s->fn : NULL;
        irq_handler_t th = same ? s->thread_fn : NULL;
        void *arg = s->arg;
        spin_unlock_irqrestore(&irq_lock, f);
        if (!same) continue;
        ktime_t start = ktime_get_us();
        if (fn) fn(arg);
        ktime_t elapsed = ktime_get_us() - start;
        f = spin_lock_irqsave(&irq_lock);
        uint64_t parked = c == 1 && sources[i] == ETS_FROM_CPU_1_SOURCE
                          ? cpu1_park_us - park_before : 0;
        uint64_t active = elapsed > 0 && (uint64_t)elapsed > parked
                          ? (uint64_t)elapsed - parked : 0;
        uint32_t max_us = (uint32_t)MIN(active, UINT32_MAX);
        same = s->attached && s->source == sources[i];
        struct work_item *bh = same && th == s->thread_fn && th ? &s->bh : NULL;
        if (same && measured[i]) {
            s->total_us += active;
            if (max_us > s->max_lat_us) s->max_lat_us = max_us;
        }
        spin_unlock_irqrestore(&irq_lock, f);
        if (bh) (void)work_submit(bh, th, arg);
        line_us += MIN(max_us, UINT32_MAX - line_us);
    }
    trace_record_event(TRACE_IRQ_EXIT, 4, (uint32_t)cpu_int, line_us);
}

void irq_set_source_mask(int core, int source, bool unmask)
{
    if (core < 0 || core >= CONFIG_MAX_CORES || source < 0 || source >= IRQ_MAX_SOURCES)
        return;
    uint32_t f = spin_lock_irqsave(&irq_lock);
    for (int line = 0; line < 32; line++) {
        for (int8_t cur = line_head[core][line]; cur >= 0; cur = actions[cur].next) {
            struct irq_action *s = &actions[cur];
            if (!s->attached || s->source != source) continue;
            s->masked = !unmask;
            if (unmask) s->storm_masked = false;
#ifndef HOST_TEST
            uintptr_t map = core ? INT_CORE1_MAP(source) : INT_CORE0_MAP(source);
            REG_WRITE(map, unmask ? (uint32_t)line : S3_IRQ_DISCONNECTED);
#endif
            spin_unlock_irqrestore(&irq_lock, f);
            return;
        }
    }
    spin_unlock_irqrestore(&irq_lock, f);
}

uint32_t irq_total_count(void) { return total_irqs; }

XIP_TEXT int irq_format_stats(char *buf, size_t n)
{
    if (!buf || !n) return -EINVAL;
    uint32_t f = spin_lock_irqsave(&irq_lock);
    uint64_t parked = cpu1_park_us;
    spin_unlock_irqrestore(&irq_lock, f);
    int w = snprintf(buf, n, "total=%u storm_limit=%u/10ms kworkers=0x%x wq_pend=%u wq_ovf=%u cpu1_park_us=%llu\n",
                     (unsigned)total_irqs, (unsigned)storm_limit_per_10ms,
                     (unsigned)g_kworker_mask, (unsigned)work_pending_count(),
                     (unsigned)wq_overflows, (unsigned long long)parked);
    if (w < 0) return w;
    for (int c = 0; c < CONFIG_MAX_CORES; c++) {
        for (int i = 0; i < 32 && (size_t)w < n - 1; i++) {
            for (int8_t cur = line_head[c][i]; cur >= 0 && (size_t)w < n - 1; cur = actions[cur].next) {
                struct irq_action *s = &actions[cur];
                if (!s->attached) continue;
                int m = snprintf(buf + w, n - (size_t)w,
                    "c%d int=%2d src=%2d %-12s cnt=%u max_us=%u tot_us=%llu%s%s\n",
                    c, i, s->source, s->name ? s->name : "irq",
                    (unsigned)s->count, (unsigned)s->max_lat_us, (unsigned long long)s->total_us,
                    s->thread_fn ? " [TH]" : "", s->storm_masked ? " [MASKED]" : "");
                if (m > 0) w += (size_t)m >= n - (size_t)w ? (int)(n - (size_t)w) - 1 : m;
            }
        }
    }
    return w;
}
