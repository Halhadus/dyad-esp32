/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Unified Resource Broker Manager (§36), Deterministic Hard-RT Engine (§38),
 * and Hardware-Oriented Sync & IPC Primitives (§39).
 * Lazily allocated from internal heap (4 B static pointer). */
#include <dyad/kernel.h>
#include <dyad/rt_sync.h>
#include <dyad/mm.h>
#include <dyad/sync.h>
#ifndef HOST_TEST
#include <dyad/dev.h>
#include <dyad/proc.h>
#include <uapi/dyad/ioctl.h>
#endif

extern int64_t ktime_get_us(void);

struct rts_dep_edge { uint8_t used; uint8_t rsv; uint16_t from_cls, to_cls; };
struct rts_waiter { uint8_t used; uint8_t prio; uint16_t res_class; int32_t pid; uint64_t deadline_us; };
struct rts_fence { uint8_t used; uint8_t merged; uint16_t rsv; uint32_t id, val, target; };
struct rts_msg { uint8_t used; uint8_t prio; uint16_t rsv; uint32_t buf_handle; uint64_t deadline_us; };
struct rts_kobj { uint8_t used; uint8_t rsv[3]; uint32_t id, gen, kind; int32_t owner_pid; };
struct rts_defer { uint8_t used; uint8_t rsv[3]; uint32_t res_id; uint64_t ready_seq; };

struct rts_state {
    uint32_t cap_total[RTS_RES_COUNT];
    uint32_t cap_used[RTS_RES_COUNT];
    struct rts_lease_info leases[RTS_MAX_LEASES];
    struct rts_dep_edge deps[RTS_MAX_DEPS];
    struct rts_waiter waiters[RTS_MAX_WAITERS];
    struct rts_contract contracts[RTS_MAX_CONTRACTS];
    uint8_t deterministic_mode;
    uint8_t sleep_exclude_cnt;
    uint16_t rsv;
    uint32_t next_id;
    uint32_t nonpreempt_bound_us;
    uint32_t last_admit_err;
    /* §39 primitives */
    struct rts_fence fences[RTS_MAX_FENCES];
    volatile uint32_t ev_flags;
    uint32_t spsc_buf[RTS_SPSC_CAP];
    uint32_t spsc_head, spsc_tail;
    uint32_t mpsc_buf[RTS_MPSC_CAP];
    uint32_t mpsc_head, mpsc_tail;
    struct rts_msg msgq[RTS_MSGQ_CAP];
    uint32_t msgq_head, msgq_tail, msgq_wm;
    struct rts_kobj kobjs[RTS_MAX_KOBJS];
    uint32_t barrier_parties, barrier_mask;
    volatile uint32_t seq_ctr, seq_data;
    struct rts_defer defers[RTS_MAX_DEFER];
};

static struct rts_state *g_rts = NULL;
static spinlock_t g_rts_lock = SPINLOCK_INIT;

static XIP_TEXT struct rts_state *rts_ensure(void)
{
    if (g_rts) return g_rts;
    g_rts = kzalloc(sizeof(*g_rts), MEM_INTERNAL);
    if (!g_rts) return NULL;
    g_rts->next_id = 1u;
    g_rts->msgq_wm = 6u;
    g_rts->nonpreempt_bound_us = 250u;
    static const uint32_t caps[RTS_RES_COUNT] = {
        48u, 32u, 24u, 16u, 6u, 1u, 8192u, 2u, 14u, 1u, 2u, 8u, 4u, 8u, 40000u
    };
    for (int i = 0; i < RTS_RES_COUNT; i++) g_rts->cap_total[i] = caps[i];
    return g_rts;
}

static bool dep_has_path_locked(struct rts_state *st, uint16_t src, uint16_t dst, int depth)
{
    if (src == dst) return true;
    if (depth >= 8) return false;
    for (uint32_t i = 0; i < RTS_MAX_DEPS; i++) {
        if (st->deps[i].used && st->deps[i].from_cls == src) {
            if (dep_has_path_locked(st, st->deps[i].to_cls, dst, depth + 1)) return true;
        }
    }
    return false;
}

static struct rts_lease_info *find_lease_locked(struct rts_state *st, uint32_t id)
{
    for (uint32_t i = 0; i < RTS_MAX_LEASES; i++)
        if (st->leases[i].lease_id == id && st->leases[i].gen) return &st->leases[i];
    return NULL;
}

/* ================= §36 Resource Broker Manager ================= */
XIP_TEXT int rts_res_capacity(uint16_t rc, uint32_t *tot, uint32_t *used, uint32_t *avail)
{
    if (rc >= RTS_RES_COUNT) return -EINVAL;
    uint32_t fl = spin_lock_irqsave(&g_rts_lock);
    struct rts_state *st = rts_ensure();
    if (!st) { spin_unlock_irqrestore(&g_rts_lock, fl); return -ENOMEM; }
    if (tot) *tot = st->cap_total[rc];
    if (used) *used = st->cap_used[rc];
    if (avail) *avail = st->cap_total[rc] > st->cap_used[rc] ? (st->cap_total[rc] - st->cap_used[rc]) : 0u;
    spin_unlock_irqrestore(&g_rts_lock, fl);
    return 0;
}

static int acq_one_locked(struct rts_state *st, uint16_t rc, uint16_t unit_id, uint32_t amount,
                          uint8_t prio, uint8_t aff, bool tentative, int pid, uint32_t *lease_out, uint32_t *ferr)
{
    if (rc >= RTS_RES_COUNT || !amount) { if (ferr) *ferr = RTS_ERR_CONFLICT; return -EINVAL; }
    if (aff > 1u) { if (ferr) *ferr = RTS_ERR_AFFINITY; return -EINVAL; }
    if (st->cap_used[rc] + amount > st->cap_total[rc]) {
        /* Try priority-based preemption of a lower-priority revocable lease. */
        int victim = -1;
        for (uint32_t i = 0; i < RTS_MAX_LEASES; i++) {
            struct rts_lease_info *l = &st->leases[i];
            if (l->gen && l->res_class == rc && l->prio < prio && l->amount >= amount) {
                victim = (int)i; break;
            }
        }
        if (victim < 0) {
            st->last_admit_err = RTS_ERR_CAPACITY;
            if (ferr) *ferr = RTS_ERR_CAPACITY;
            return -ENOSPC;
        }
        st->cap_used[rc] -= st->leases[victim].amount;
        st->leases[victim].gen = 0u;
        st->leases[victim].lease_id = 0u;
    }
    for (uint32_t i = 0; i < RTS_MAX_LEASES; i++) {
        if (!st->leases[i].gen) {
            struct rts_lease_info *l = &st->leases[i];
            memset(l, 0, sizeof(*l));
            l->lease_id = st->next_id++;
            l->gen = 1u;
            l->res_class = rc; l->unit_id = unit_id; l->owner_pid = pid;
            l->amount = amount; l->min_guarantee = amount; l->max_limit = amount;
            l->prio = prio; l->affinity = aff; l->tentative = tentative ? 1u : 0u;
            l->expire_us = (uint64_t)ktime_get_us() + 5000000ULL;
            st->cap_used[rc] += amount;
            if (lease_out) *lease_out = l->lease_id;
            if (ferr) *ferr = RTS_ERR_OK;
            return 0;
        }
    }
    if (ferr) *ferr = RTS_ERR_CAPACITY;
    return -ENOSPC;
}

XIP_TEXT int rts_res_acquire(uint16_t rc, uint16_t unit_id, uint32_t amount, uint8_t prio,
                             uint8_t aff, bool tentative, int pid, uint32_t *lease_out, uint32_t *ferr)
{
    uint32_t fl = spin_lock_irqsave(&g_rts_lock);
    struct rts_state *st = rts_ensure();
    if (!st) { spin_unlock_irqrestore(&g_rts_lock, fl); return -ENOMEM; }
    int r = acq_one_locked(st, rc, unit_id, amount, prio, aff, tentative, pid, lease_out, ferr);
    spin_unlock_irqrestore(&g_rts_lock, fl);
    return r;
}

XIP_TEXT int rts_res_acquire_alt(const uint16_t *classes, uint32_t n, uint32_t amount, uint8_t prio,
                                 int pid, uint32_t *lease_out, uint16_t *chosen)
{
    if (!classes || !n) return -EINVAL;
    uint32_t fl = spin_lock_irqsave(&g_rts_lock);
    struct rts_state *st = rts_ensure();
    if (!st) { spin_unlock_irqrestore(&g_rts_lock, fl); return -ENOMEM; }
    for (uint32_t i = 0; i < n; i++) {
        if (acq_one_locked(st, classes[i], 0u, amount, prio, 0u, false, pid, lease_out, NULL) == 0) {
            if (chosen) *chosen = classes[i];
            spin_unlock_irqrestore(&g_rts_lock, fl);
            return 0;
        }
    }
    spin_unlock_irqrestore(&g_rts_lock, fl);
    return -ENOSPC;
}

XIP_TEXT int rts_res_coalloc(const uint16_t *classes, const uint16_t *units, const uint32_t *amounts,
                             uint32_t count, uint8_t prio, int pid, uint32_t *leases_out)
{
    if (!classes || !amounts || !count || count > 4u || !leases_out) return -EINVAL;
    uint32_t fl = spin_lock_irqsave(&g_rts_lock);
    struct rts_state *st = rts_ensure();
    if (!st) { spin_unlock_irqrestore(&g_rts_lock, fl); return -ENOMEM; }
    uint32_t got = 0;
    for (uint32_t i = 0; i < count; i++) {
        int r = acq_one_locked(st, classes[i], units ? units[i] : 0u, amounts[i], prio, 0u, false, pid, &leases_out[i], NULL);
        if (r < 0) {
            for (uint32_t j = 0; j < got; j++) {
                struct rts_lease_info *l = find_lease_locked(st, leases_out[j]);
                if (l) { st->cap_used[l->res_class] -= l->amount; l->gen = 0u; l->lease_id = 0u; }
            }
            spin_unlock_irqrestore(&g_rts_lock, fl);
            return r;
        }
        got++;
    }
    spin_unlock_irqrestore(&g_rts_lock, fl);
    return (int)got;
}

XIP_TEXT int rts_res_commit_tentative(uint32_t id, int pid)
{
    uint32_t fl = spin_lock_irqsave(&g_rts_lock);
    struct rts_lease_info *l = g_rts ? find_lease_locked(g_rts, id) : NULL;
    if (!l || l->owner_pid != pid) { spin_unlock_irqrestore(&g_rts_lock, fl); return -ENOENT; }
    l->tentative = 0u;
    spin_unlock_irqrestore(&g_rts_lock, fl);
    return 0;
}

XIP_TEXT int rts_res_release(uint32_t id, int pid)
{
    uint32_t fl = spin_lock_irqsave(&g_rts_lock);
    struct rts_lease_info *l = g_rts ? find_lease_locked(g_rts, id) : NULL;
    if (!l || l->owner_pid != pid) { spin_unlock_irqrestore(&g_rts_lock, fl); return -ENOENT; }
    if (g_rts->cap_used[l->res_class] >= l->amount) g_rts->cap_used[l->res_class] -= l->amount;
    else g_rts->cap_used[l->res_class] = 0u;
    l->gen = 0u; l->lease_id = 0u;
    spin_unlock_irqrestore(&g_rts_lock, fl);
    return 0;
}

XIP_TEXT int rts_res_transfer(uint32_t id, int old_pid, int new_pid)
{
    uint32_t fl = spin_lock_irqsave(&g_rts_lock);
    struct rts_lease_info *l = g_rts ? find_lease_locked(g_rts, id) : NULL;
    if (!l || l->owner_pid != old_pid) { spin_unlock_irqrestore(&g_rts_lock, fl); return -EPERM; }
    l->owner_pid = new_pid;
    spin_unlock_irqrestore(&g_rts_lock, fl);
    return 0;
}

XIP_TEXT int rts_res_revoke_graceful(uint32_t id, uint32_t drain_us)
{
    uint32_t fl = spin_lock_irqsave(&g_rts_lock);
    struct rts_lease_info *l = g_rts ? find_lease_locked(g_rts, id) : NULL;
    if (!l) { spin_unlock_irqrestore(&g_rts_lock, fl); return -ENOENT; }
    l->revoking = 1u;
    l->expire_us = (uint64_t)ktime_get_us() + drain_us;
    spin_unlock_irqrestore(&g_rts_lock, fl);
    return 0;
}

XIP_TEXT int rts_res_set_bounds(uint32_t id, int pid, uint32_t min_g, uint32_t max_l, uint32_t burst)
{
    if (min_g > max_l) return -EINVAL;
    uint32_t fl = spin_lock_irqsave(&g_rts_lock);
    struct rts_lease_info *l = g_rts ? find_lease_locked(g_rts, id) : NULL;
    if (!l || l->owner_pid != pid) { spin_unlock_irqrestore(&g_rts_lock, fl); return -ENOENT; }
    l->min_guarantee = min_g; l->max_limit = max_l; l->burst_budget = burst;
    spin_unlock_irqrestore(&g_rts_lock, fl);
    return 0;
}

XIP_TEXT int rts_res_charge_util(uint32_t id, uint32_t delta)
{
    uint32_t fl = spin_lock_irqsave(&g_rts_lock);
    struct rts_lease_info *l = g_rts ? find_lease_locked(g_rts, id) : NULL;
    if (!l) { spin_unlock_irqrestore(&g_rts_lock, fl); return -ENOENT; }
    if (l->used_amount + delta > l->max_limit + l->burst_budget) {
        spin_unlock_irqrestore(&g_rts_lock, fl);
        return -EOVERFLOW;
    }
    l->used_amount += delta;
    spin_unlock_irqrestore(&g_rts_lock, fl);
    return 0;
}

XIP_TEXT int rts_res_dep_add(uint16_t from_cls, uint16_t to_cls)
{
    if (from_cls >= RTS_RES_COUNT || to_cls >= RTS_RES_COUNT) return -EINVAL;
    uint32_t fl = spin_lock_irqsave(&g_rts_lock);
    struct rts_state *st = rts_ensure();
    if (!st) { spin_unlock_irqrestore(&g_rts_lock, fl); return -ENOMEM; }
    if (dep_has_path_locked(st, to_cls, from_cls, 0)) {
        st->last_admit_err = RTS_ERR_DEADLOCK;
        spin_unlock_irqrestore(&g_rts_lock, fl);
        return -EDEADLK;
    }
    for (uint32_t i = 0; i < RTS_MAX_DEPS; i++) {
        if (!st->deps[i].used) {
            st->deps[i].used = 1u; st->deps[i].from_cls = from_cls; st->deps[i].to_cls = to_cls;
            spin_unlock_irqrestore(&g_rts_lock, fl);
            return 0;
        }
    }
    spin_unlock_irqrestore(&g_rts_lock, fl);
    return -ENOSPC;
}

XIP_TEXT int rts_res_wait_enqueue(uint16_t rc, int pid, uint8_t prio, uint64_t deadline_us)
{
    if (rc >= RTS_RES_COUNT) return -EINVAL;
    uint32_t fl = spin_lock_irqsave(&g_rts_lock);
    struct rts_state *st = rts_ensure();
    if (!st) { spin_unlock_irqrestore(&g_rts_lock, fl); return -ENOMEM; }
    for (uint32_t i = 0; i < RTS_MAX_WAITERS; i++) {
        if (!st->waiters[i].used) {
            st->waiters[i].used = 1u; st->waiters[i].res_class = rc;
            st->waiters[i].pid = pid; st->waiters[i].prio = prio;
            st->waiters[i].deadline_us = deadline_us;
            spin_unlock_irqrestore(&g_rts_lock, fl);
            return (int)i;
        }
    }
    spin_unlock_irqrestore(&g_rts_lock, fl);
    return -ENOSPC;
}

XIP_TEXT int rts_res_reclaim_idle(uint64_t now_us)
{
    int reclaimed = 0;
    uint32_t fl = spin_lock_irqsave(&g_rts_lock);
    if (!g_rts) { spin_unlock_irqrestore(&g_rts_lock, fl); return 0; }
    for (uint32_t i = 0; i < RTS_MAX_LEASES; i++) {
        struct rts_lease_info *l = &g_rts->leases[i];
        if (l->gen && (l->revoking || l->tentative) && now_us >= l->expire_us) {
            if (g_rts->cap_used[l->res_class] >= l->amount) g_rts->cap_used[l->res_class] -= l->amount;
            l->gen = 0u; l->lease_id = 0u;
            reclaimed++;
        }
    }
    spin_unlock_irqrestore(&g_rts_lock, fl);
    return reclaimed;
}

XIP_TEXT int rts_res_introspect(uint32_t id, struct rts_lease_info *out)
{
    if (!out) return -EINVAL;
    uint32_t fl = spin_lock_irqsave(&g_rts_lock);
    struct rts_lease_info *l = g_rts ? find_lease_locked(g_rts, id) : NULL;
    if (!l) { spin_unlock_irqrestore(&g_rts_lock, fl); return -ENOENT; }
    *out = *l;
    spin_unlock_irqrestore(&g_rts_lock, fl);
    return 0;
}

XIP_TEXT uint32_t rts_res_predict_avail(uint16_t rc, uint64_t at_us)
{
    if (rc >= RTS_RES_COUNT) return 0u;
    uint32_t fl = spin_lock_irqsave(&g_rts_lock);
    struct rts_state *st = rts_ensure();
    if (!st) { spin_unlock_irqrestore(&g_rts_lock, fl); return 0u; }
    uint32_t used = st->cap_used[rc];
    for (uint32_t i = 0; i < RTS_MAX_LEASES; i++) {
        struct rts_lease_info *l = &st->leases[i];
        if (l->gen && l->res_class == rc && at_us >= l->expire_us && used >= l->amount)
            used -= l->amount;
    }
    uint32_t avail = st->cap_total[rc] > used ? (st->cap_total[rc] - used) : 0u;
    spin_unlock_irqrestore(&g_rts_lock, fl);
    return avail;
}

XIP_TEXT int rts_res_reconcile(uint16_t rc, uint32_t hw_used)
{
    if (rc >= RTS_RES_COUNT || hw_used > 0xffffffu) return -EINVAL;
    uint32_t fl = spin_lock_irqsave(&g_rts_lock);
    struct rts_state *st = rts_ensure();
    if (!st) { spin_unlock_irqrestore(&g_rts_lock, fl); return -ENOMEM; }
    int32_t diff = (int32_t)hw_used - (int32_t)st->cap_used[rc];
    st->cap_used[rc] = hw_used > st->cap_total[rc] ? st->cap_total[rc] : hw_used;
    spin_unlock_irqrestore(&g_rts_lock, fl);
    return diff;
}

/* ================= §38 Deterministic Hard Real-Time ================= */
XIP_TEXT int rts_rt_contract_create(uint32_t period_us, uint32_t wcet_us, uint32_t deadline_us,
                                    uint8_t prio, uint8_t irq_aff, uint8_t miss_pol, uint16_t rsv_mask,
                                    int pid, uint32_t *id_out)
{
    if (!period_us || !wcet_us || wcet_us > deadline_us || deadline_us > period_us || !id_out) return -EINVAL;
    uint32_t fl = spin_lock_irqsave(&g_rts_lock);
    struct rts_state *st = rts_ensure();
    if (!st) { spin_unlock_irqrestore(&g_rts_lock, fl); return -ENOMEM; }
    for (uint32_t i = 0; i < RTS_MAX_CONTRACTS; i++) {
        if (!st->contracts[i].active) {
            struct rts_contract *c = &st->contracts[i];
            memset(c, 0, sizeof(*c));
            c->id = st->next_id++; c->owner_pid = pid;
            c->period_us = period_us; c->wcet_us = wcet_us; c->deadline_us = deadline_us;
            c->min_exec_us = 0xffffffffu; c->prio = prio; c->ceiling_prio = prio;
            c->irq_affinity = irq_aff & 1u; c->miss_policy = miss_pol;
            c->rsv_mask = rsv_mask; c->active = 1u; c->sleep_exclude = 1u;
            st->sleep_exclude_cnt++;
            *id_out = c->id;
            spin_unlock_irqrestore(&g_rts_lock, fl);
            return 0;
        }
    }
    spin_unlock_irqrestore(&g_rts_lock, fl);
    return -ENOSPC;
}

XIP_TEXT int rts_rt_rta_fixed_prio(uint32_t *worst_resp_us_out)
{
    uint32_t fl = spin_lock_irqsave(&g_rts_lock);
    struct rts_state *st = rts_ensure();
    if (!st) { spin_unlock_irqrestore(&g_rts_lock, fl); return -ENOMEM; }
    uint32_t worst = 0u;
    int schedulable = 1;
    for (uint32_t i = 0; i < RTS_MAX_CONTRACTS; i++) {
        struct rts_contract *ti = &st->contracts[i];
        if (!ti->active) continue;
        uint32_t r = ti->wcet_us + st->nonpreempt_bound_us;
        for (int iter = 0; iter < 16; iter++) {
            uint32_t next_r = ti->wcet_us + st->nonpreempt_bound_us;
            for (uint32_t j = 0; j < RTS_MAX_CONTRACTS; j++) {
                struct rts_contract *tj = &st->contracts[j];
                if (!tj->active || i == j || tj->prio <= ti->prio) continue;
                uint32_t jobs = (r + tj->period_us - 1u) / tj->period_us;
                next_r += jobs * tj->wcet_us;
            }
            if (next_r > ti->deadline_us) { schedulable = 0; r = next_r; break; }
            if (next_r == r) break;
            r = next_r;
        }
        if (r > worst) worst = r;
    }
    if (worst_resp_us_out) *worst_resp_us_out = worst;
    spin_unlock_irqrestore(&g_rts_lock, fl);
    return schedulable ? 0 : -EBUSY;
}

XIP_TEXT int rts_rt_record_exec(uint32_t id, uint32_t exec_us, uint32_t irq_us, uint32_t wq_us, uint32_t bus_us)
{
    uint32_t fl = spin_lock_irqsave(&g_rts_lock);
    if (!g_rts) { spin_unlock_irqrestore(&g_rts_lock, fl); return -ENOENT; }
    for (uint32_t i = 0; i < RTS_MAX_CONTRACTS; i++) {
        struct rts_contract *c = &g_rts->contracts[i];
        if (c->active && c->id == id) {
            c->last_exec_us = exec_us;
            if (exec_us > c->max_exec_us) c->max_exec_us = exec_us;
            if (exec_us < c->min_exec_us) c->min_exec_us = exec_us;
            c->irq_interf_us += irq_us; c->wq_interf_us += wq_us; c->bus_interf_us += bus_us;
            int missed = 0;
            if (exec_us + irq_us + wq_us + bus_us > c->deadline_us) { c->miss_count++; missed = 1; }
            spin_unlock_irqrestore(&g_rts_lock, fl);
            return missed;
        }
    }
    spin_unlock_irqrestore(&g_rts_lock, fl);
    return -ENOENT;
}

XIP_TEXT int rts_rt_pcp_acquire(uint32_t id, uint8_t lock_ceiling, uint8_t *eff_prio_out)
{
    uint32_t fl = spin_lock_irqsave(&g_rts_lock);
    if (!g_rts) { spin_unlock_irqrestore(&g_rts_lock, fl); return -ENOENT; }
    for (uint32_t i = 0; i < RTS_MAX_CONTRACTS; i++) {
        struct rts_contract *c = &g_rts->contracts[i];
        if (c->active && c->id == id) {
            if (lock_ceiling > c->ceiling_prio) c->ceiling_prio = lock_ceiling;
            if (eff_prio_out) *eff_prio_out = c->ceiling_prio;
            spin_unlock_irqrestore(&g_rts_lock, fl);
            return 0;
        }
    }
    spin_unlock_irqrestore(&g_rts_lock, fl);
    return -ENOENT;
}

XIP_TEXT int rts_rt_pcp_release(uint32_t id, uint8_t *eff_prio_out)
{
    uint32_t fl = spin_lock_irqsave(&g_rts_lock);
    if (!g_rts) { spin_unlock_irqrestore(&g_rts_lock, fl); return -ENOENT; }
    for (uint32_t i = 0; i < RTS_MAX_CONTRACTS; i++) {
        struct rts_contract *c = &g_rts->contracts[i];
        if (c->active && c->id == id) {
            c->ceiling_prio = c->prio;
            if (eff_prio_out) *eff_prio_out = c->ceiling_prio;
            spin_unlock_irqrestore(&g_rts_lock, fl);
            return 0;
        }
    }
    spin_unlock_irqrestore(&g_rts_lock, fl);
    return -ENOENT;
}

XIP_TEXT int rts_rt_set_deterministic(bool enable)
{
    uint32_t fl = spin_lock_irqsave(&g_rts_lock);
    struct rts_state *st = rts_ensure();
    if (!st) { spin_unlock_irqrestore(&g_rts_lock, fl); return -ENOMEM; }
    st->deterministic_mode = enable ? 1u : 0u;
    spin_unlock_irqrestore(&g_rts_lock, fl);
    return 0;
}

XIP_TEXT bool rts_rt_sleep_excluded(void)
{
    return g_rts && (g_rts->deterministic_mode || g_rts->sleep_exclude_cnt > 0u);
}

XIP_TEXT int rts_rt_sporadic_admit(uint32_t min_inter_us, uint32_t burst_cnt, uint32_t wcet_us)
{
    if (!min_inter_us || !burst_cnt || !wcet_us) return -EINVAL;
    uint64_t demand = (uint64_t)burst_cnt * (uint64_t)wcet_us;
    return demand <= (uint64_t)min_inter_us ? 0 : -EBUSY;
}

XIP_TEXT int rts_rt_get_violations(uint32_t id, uint32_t *miss_out, uint32_t *max_exec_out)
{
    uint32_t fl = spin_lock_irqsave(&g_rts_lock);
    if (!g_rts) { spin_unlock_irqrestore(&g_rts_lock, fl); return -ENOENT; }
    for (uint32_t i = 0; i < RTS_MAX_CONTRACTS; i++) {
        if (g_rts->contracts[i].active && g_rts->contracts[i].id == id) {
            if (miss_out) *miss_out = g_rts->contracts[i].miss_count;
            if (max_exec_out) *max_exec_out = g_rts->contracts[i].max_exec_us;
            spin_unlock_irqrestore(&g_rts_lock, fl);
            return 0;
        }
    }
    spin_unlock_irqrestore(&g_rts_lock, fl);
    return -ENOENT;
}

/* ================= §39 Hardware-Oriented Sync & IPC ================= */
XIP_TEXT int rts_fence_create(uint32_t target, uint32_t *fid_out)
{
    if (!fid_out) return -EINVAL;
    uint32_t fl = spin_lock_irqsave(&g_rts_lock);
    struct rts_state *st = rts_ensure();
    if (!st) { spin_unlock_irqrestore(&g_rts_lock, fl); return -ENOMEM; }
    for (uint32_t i = 0; i < RTS_MAX_FENCES; i++) {
        if (!st->fences[i].used) {
            st->fences[i].used = 1u; st->fences[i].merged = 0u;
            st->fences[i].id = st->next_id++; st->fences[i].val = 0u;
            st->fences[i].target = target ? target : 1u;
            *fid_out = st->fences[i].id;
            spin_unlock_irqrestore(&g_rts_lock, fl);
            return 0;
        }
    }
    spin_unlock_irqrestore(&g_rts_lock, fl);
    return -ENOSPC;
}

static struct rts_fence *find_fence_locked(struct rts_state *st, uint32_t fid)
{
    for (uint32_t i = 0; i < RTS_MAX_FENCES; i++)
        if (st->fences[i].used && st->fences[i].id == fid) return &st->fences[i];
    return NULL;
}

XIP_TEXT int rts_fence_signal(uint32_t fid, uint32_t val)
{
    uint32_t fl = spin_lock_irqsave(&g_rts_lock);
    struct rts_fence *f = g_rts ? find_fence_locked(g_rts, fid) : NULL;
    if (!f) { spin_unlock_irqrestore(&g_rts_lock, fl); return -ENOENT; }
    if (val > f->val) f->val = val;
    int done = f->val >= f->target ? 1 : 0;
    spin_unlock_irqrestore(&g_rts_lock, fl);
    return done;
}

XIP_TEXT int rts_fence_merge(uint32_t a, uint32_t b, uint32_t *out)
{
    if (!out) return -EINVAL;
    uint32_t fl = spin_lock_irqsave(&g_rts_lock);
    struct rts_state *st = rts_ensure();
    if (!st) { spin_unlock_irqrestore(&g_rts_lock, fl); return -ENOMEM; }
    struct rts_fence *fa = find_fence_locked(st, a), *fb = find_fence_locked(st, b);
    if (!fa || !fb) { spin_unlock_irqrestore(&g_rts_lock, fl); return -ENOENT; }
    for (uint32_t i = 0; i < RTS_MAX_FENCES; i++) {
        if (!st->fences[i].used) {
            st->fences[i].used = 1u; st->fences[i].merged = 1u;
            st->fences[i].id = st->next_id++;
            st->fences[i].target = fa->target > fb->target ? fa->target : fb->target;
            st->fences[i].val = (fa->val >= fa->target && fb->val >= fb->target) ? st->fences[i].target : 0u;
            *out = st->fences[i].id;
            spin_unlock_irqrestore(&g_rts_lock, fl);
            return 0;
        }
    }
    spin_unlock_irqrestore(&g_rts_lock, fl);
    return -ENOSPC;
}

XIP_TEXT int rts_fence_wait(const uint32_t *fids, uint32_t count, bool wait_all, uint32_t *idx_out)
{
    if (!fids || !count) return -EINVAL;
    uint32_t fl = spin_lock_irqsave(&g_rts_lock);
    if (!g_rts) { spin_unlock_irqrestore(&g_rts_lock, fl); return -ENOENT; }
    uint32_t signaled = 0;
    for (uint32_t i = 0; i < count; i++) {
        struct rts_fence *f = find_fence_locked(g_rts, fids[i]);
        if (f && f->val >= f->target) {
            signaled++;
            if (!wait_all) { if (idx_out) *idx_out = i; spin_unlock_irqrestore(&g_rts_lock, fl); return 0; }
        }
    }
    spin_unlock_irqrestore(&g_rts_lock, fl);
    return (wait_all && signaled == count) ? 0 : -EAGAIN;
}

XIP_TEXT int rts_evflag_post(uint32_t mask)
{
    uint32_t fl = spin_lock_irqsave(&g_rts_lock);
    struct rts_state *st = rts_ensure();
    if (!st) { spin_unlock_irqrestore(&g_rts_lock, fl); return -ENOMEM; }
    st->ev_flags |= mask;
    spin_unlock_irqrestore(&g_rts_lock, fl);
    return 0;
}

XIP_TEXT uint32_t rts_evflag_wait(uint32_t mask, bool wait_all, bool auto_clear)
{
    uint32_t fl = spin_lock_irqsave(&g_rts_lock);
    if (!g_rts) { spin_unlock_irqrestore(&g_rts_lock, fl); return 0u; }
    uint32_t cur = g_rts->ev_flags & mask;
    bool ok = wait_all ? (cur == mask) : (cur != 0u);
    if (ok && auto_clear) g_rts->ev_flags &= ~cur;
    spin_unlock_irqrestore(&g_rts_lock, fl);
    return ok ? cur : 0u;
}

XIP_TEXT int rts_spsc_push(uint32_t val)
{
    struct rts_state *st = rts_ensure();
    if (!st) return -ENOMEM;
    uint32_t nxt = st->spsc_head + 1u;
    if (nxt - st->spsc_tail > RTS_SPSC_CAP) return -ENOSPC;
    st->spsc_buf[st->spsc_head % RTS_SPSC_CAP] = val;
    __sync_synchronize();
    st->spsc_head = nxt;
    return 0;
}

XIP_TEXT int rts_spsc_pop(uint32_t *val_out)
{
    if (!val_out || !g_rts || g_rts->spsc_tail == g_rts->spsc_head) return -EAGAIN;
    *val_out = g_rts->spsc_buf[g_rts->spsc_tail % RTS_SPSC_CAP];
    __sync_synchronize();
    g_rts->spsc_tail++;
    return 0;
}

XIP_TEXT int rts_mpsc_push(uint32_t ev)
{
    uint32_t fl = spin_lock_irqsave(&g_rts_lock);
    struct rts_state *st = rts_ensure();
    if (!st) { spin_unlock_irqrestore(&g_rts_lock, fl); return -ENOMEM; }
    if (st->mpsc_head - st->mpsc_tail >= RTS_MPSC_CAP) { spin_unlock_irqrestore(&g_rts_lock, fl); return -ENOSPC; }
    st->mpsc_buf[st->mpsc_head % RTS_MPSC_CAP] = ev;
    st->mpsc_head++;
    spin_unlock_irqrestore(&g_rts_lock, fl);
    return 0;
}

XIP_TEXT int rts_mpsc_pop(uint32_t *ev_out)
{
    if (!ev_out) return -EINVAL;
    uint32_t fl = spin_lock_irqsave(&g_rts_lock);
    if (!g_rts || g_rts->mpsc_tail == g_rts->mpsc_head) { spin_unlock_irqrestore(&g_rts_lock, fl); return -EAGAIN; }
    *ev_out = g_rts->mpsc_buf[g_rts->mpsc_tail % RTS_MPSC_CAP];
    g_rts->mpsc_tail++;
    spin_unlock_irqrestore(&g_rts_lock, fl);
    return 0;
}

XIP_TEXT int rts_msgq_send(uint32_t buf_handle, uint64_t deadline_us, uint8_t prio)
{
    uint32_t fl = spin_lock_irqsave(&g_rts_lock);
    struct rts_state *st = rts_ensure();
    if (!st) { spin_unlock_irqrestore(&g_rts_lock, fl); return -ENOMEM; }
    if (st->msgq_head - st->msgq_tail >= RTS_MSGQ_CAP) { spin_unlock_irqrestore(&g_rts_lock, fl); return -EAGAIN; }
    struct rts_msg *m = &st->msgq[st->msgq_head % RTS_MSGQ_CAP];
    m->used = 1u; m->prio = prio; m->buf_handle = buf_handle; m->deadline_us = deadline_us;
    st->msgq_head++;
    int wm = (st->msgq_head - st->msgq_tail >= st->msgq_wm) ? 1 : 0;
    spin_unlock_irqrestore(&g_rts_lock, fl);
    return wm;
}

XIP_TEXT int rts_msgq_recv(uint32_t *buf_handle_out, uint32_t *wm_alert_out)
{
    if (!buf_handle_out) return -EINVAL;
    uint32_t fl = spin_lock_irqsave(&g_rts_lock);
    if (!g_rts || g_rts->msgq_tail == g_rts->msgq_head) { spin_unlock_irqrestore(&g_rts_lock, fl); return -EAGAIN; }
    struct rts_msg *m = &g_rts->msgq[g_rts->msgq_tail % RTS_MSGQ_CAP];
    *buf_handle_out = m->buf_handle;
    m->used = 0u;
    g_rts->msgq_tail++;
    if (wm_alert_out) *wm_alert_out = (g_rts->msgq_head - g_rts->msgq_tail >= g_rts->msgq_wm) ? 1u : 0u;
    spin_unlock_irqrestore(&g_rts_lock, fl);
    return 0;
}

XIP_TEXT int rts_kobj_alloc(uint32_t kind, int pid, uint32_t *handle_out, uint32_t *gen_out)
{
    if (!handle_out) return -EINVAL;
    uint32_t fl = spin_lock_irqsave(&g_rts_lock);
    struct rts_state *st = rts_ensure();
    if (!st) { spin_unlock_irqrestore(&g_rts_lock, fl); return -ENOMEM; }
    for (uint32_t i = 0; i < RTS_MAX_KOBJS; i++) {
        if (!st->kobjs[i].used) {
            uint32_t g = st->kobjs[i].gen + 1u;
            st->kobjs[i].used = 1u; st->kobjs[i].id = i + 1u;
            st->kobjs[i].gen = g ? g : 1u; st->kobjs[i].kind = kind;
            st->kobjs[i].owner_pid = pid;
            *handle_out = (st->kobjs[i].gen << 8) | (i + 1u);
            if (gen_out) *gen_out = st->kobjs[i].gen;
            spin_unlock_irqrestore(&g_rts_lock, fl);
            return 0;
        }
    }
    spin_unlock_irqrestore(&g_rts_lock, fl);
    return -ENOSPC;
}

XIP_TEXT int rts_kobj_transfer(uint32_t handle, int from_pid, int to_pid)
{
    uint32_t idx = (handle & 0xffu);
    uint32_t gen = handle >> 8;
    if (!idx || idx > RTS_MAX_KOBJS) return -EINVAL;
    uint32_t fl = spin_lock_irqsave(&g_rts_lock);
    if (!g_rts || !g_rts->kobjs[idx - 1u].used || g_rts->kobjs[idx - 1u].gen != gen ||
        g_rts->kobjs[idx - 1u].owner_pid != from_pid) {
        spin_unlock_irqrestore(&g_rts_lock, fl);
        return -EPERM;
    }
    g_rts->kobjs[idx - 1u].owner_pid = to_pid;
    spin_unlock_irqrestore(&g_rts_lock, fl);
    return 0;
}

XIP_TEXT int rts_barrier_init(uint32_t parties)
{
    if (!parties || parties > 31u) return -EINVAL;
    uint32_t fl = spin_lock_irqsave(&g_rts_lock);
    struct rts_state *st = rts_ensure();
    if (!st) { spin_unlock_irqrestore(&g_rts_lock, fl); return -ENOMEM; }
    st->barrier_parties = parties; st->barrier_mask = 0u;
    spin_unlock_irqrestore(&g_rts_lock, fl);
    return 0;
}

XIP_TEXT int rts_barrier_arrive(uint32_t party_id, uint32_t timeout_us)
{
    (void)timeout_us;
    uint32_t fl = spin_lock_irqsave(&g_rts_lock);
    if (!g_rts || party_id >= g_rts->barrier_parties) { spin_unlock_irqrestore(&g_rts_lock, fl); return -EINVAL; }
    g_rts->barrier_mask |= (1u << party_id);
    uint32_t need = (1u << g_rts->barrier_parties) - 1u;
    int released = (g_rts->barrier_mask == need) ? 1 : 0;
    if (released) g_rts->barrier_mask = 0u;
    spin_unlock_irqrestore(&g_rts_lock, fl);
    return released;
}

XIP_TEXT int rts_seqlock_write(uint32_t val)
{
    struct rts_state *st = rts_ensure();
    if (!st) return -ENOMEM;
    st->seq_ctr++; __sync_synchronize();
    st->seq_data = val; __sync_synchronize();
    st->seq_ctr++;
    return 0;
}

XIP_TEXT uint32_t rts_seqlock_read(uint32_t *retries_out)
{
    if (!g_rts) { if (retries_out) *retries_out = 0u; return 0u; }
    uint32_t retries = 0u, val = 0u, s1, s2;
    do {
        s1 = g_rts->seq_ctr;
        __sync_synchronize();
        val = g_rts->seq_data;
        __sync_synchronize();
        s2 = g_rts->seq_ctr;
        if (s1 != s2 || (s1 & 1u)) retries++;
    } while ((s1 != s2 || (s1 & 1u)) && retries < 64u);
    if (retries_out) *retries_out = retries;
    return val;
}

XIP_TEXT int rts_defer_push(uint32_t res_id, uint64_t ready_seq)
{
    uint32_t fl = spin_lock_irqsave(&g_rts_lock);
    struct rts_state *st = rts_ensure();
    if (!st) { spin_unlock_irqrestore(&g_rts_lock, fl); return -ENOMEM; }
    for (uint32_t i = 0; i < RTS_MAX_DEFER; i++) {
        if (!st->defers[i].used) {
            st->defers[i].used = 1u; st->defers[i].res_id = res_id; st->defers[i].ready_seq = ready_seq;
            spin_unlock_irqrestore(&g_rts_lock, fl);
            return 0;
        }
    }
    spin_unlock_irqrestore(&g_rts_lock, fl);
    return -ENOSPC;
}

XIP_TEXT int rts_defer_drain(uint64_t current_seq)
{
    int drained = 0;
    uint32_t fl = spin_lock_irqsave(&g_rts_lock);
    if (!g_rts) { spin_unlock_irqrestore(&g_rts_lock, fl); return 0; }
    for (uint32_t i = 0; i < RTS_MAX_DEFER; i++) {
        if (g_rts->defers[i].used && current_seq >= g_rts->defers[i].ready_seq) {
            g_rts->defers[i].used = 0u;
            drained++;
        }
    }
    spin_unlock_irqrestore(&g_rts_lock, fl);
    return drained;
}

XIP_TEXT void rts_memory_fence(void) { __sync_synchronize(); }

XIP_TEXT void rts_release_pid(int pid)
{
    if (pid <= 0) return;
    uint32_t fl = spin_lock_irqsave(&g_rts_lock);
    if (!g_rts) { spin_unlock_irqrestore(&g_rts_lock, fl); return; }
    for (uint32_t i = 0; i < RTS_MAX_LEASES; i++) {
        struct rts_lease_info *l = &g_rts->leases[i];
        if (l->gen && l->owner_pid == pid) {
            if (g_rts->cap_used[l->res_class] >= l->amount) g_rts->cap_used[l->res_class] -= l->amount;
            l->gen = 0u; l->lease_id = 0u;
        }
    }
    for (uint32_t i = 0; i < RTS_MAX_CONTRACTS; i++) {
        if (g_rts->contracts[i].active && g_rts->contracts[i].owner_pid == pid) {
            g_rts->contracts[i].active = 0u;
            if (g_rts->sleep_exclude_cnt > 0u) g_rts->sleep_exclude_cnt--;
        }
    }
    for (uint32_t i = 0; i < RTS_MAX_KOBJS; i++)
        if (g_rts->kobjs[i].used && g_rts->kobjs[i].owner_pid == pid) g_rts->kobjs[i].used = 0u;
    spin_unlock_irqrestore(&g_rts_lock, fl);
}

#ifndef HOST_TEST
static XIP_TEXT int rts_ioctl(void *priv, struct vfs_file *f, uint32_t cmd, void *arg)
{
    (void)priv; (void)f;
    if (!arg) return -EINVAL;
    struct proc *p = proc_current();
    int pid = p ? p->pid : 0;
    struct dyad_rts_req *r = arg;
    switch (cmd) {
    case DYAD_RTS_RES_CAP:
        return rts_res_capacity((uint16_t)r->arg0, &r->out0, &r->out1, &r->arg2);
    case DYAD_RTS_RES_ACQ:
        return rts_res_acquire((uint16_t)r->arg0, (uint16_t)r->arg1, r->arg2,
                               (uint8_t)(r->op & 0xffu), (uint8_t)((r->op >> 8) & 1u),
                               (r->op & 0x10000u) != 0u, pid, &r->out0, &r->out1);
    case DYAD_RTS_RES_REL:
        if (r->op == 1u) return rts_res_commit_tentative(r->arg0, pid);
        if (r->op == 2u) return rts_res_revoke_graceful(r->arg0, r->arg1);
        if (r->op == 3u) return rts_res_transfer(r->arg0, pid, (int)r->arg1);
        if (r->op == 4u) return rts_res_reclaim_idle((uint64_t)ktime_get_us());
        if (r->op == 5u) return rts_res_dep_add((uint16_t)r->arg0, (uint16_t)r->arg1);
        if (r->op == 6u) { r->out0 = rts_res_predict_avail((uint16_t)r->arg0, (uint64_t)ktime_get_us() + r->arg1); return 0; }
        if (r->op == 7u) return rts_res_reconcile((uint16_t)r->arg0, r->arg1);
        return rts_res_release(r->arg0, pid);
    case DYAD_RTS_RT_OP:
        if (r->op == 0u) return rts_rt_contract_create(r->arg0, r->arg1, r->arg2 ? r->arg2 : r->arg0, 5u, 0u, 0u, 0xfu, pid, &r->out0);
        if (r->op == 1u) return rts_rt_rta_fixed_prio(&r->out0);
        if (r->op == 2u) return rts_rt_record_exec(r->arg0, r->arg1, r->arg2, 0u, 0u);
        if (r->op == 3u) { uint8_t ep = 0; int rc = rts_rt_pcp_acquire(r->arg0, (uint8_t)r->arg1, &ep); r->out0 = ep; return rc; }
        if (r->op == 4u) { uint8_t ep = 0; int rc = rts_rt_pcp_release(r->arg0, &ep); r->out0 = ep; return rc; }
        if (r->op == 5u) return rts_rt_set_deterministic(r->arg0 != 0u);
        if (r->op == 6u) return rts_rt_sporadic_admit(r->arg0, r->arg1, r->arg2);
        if (r->op == 7u) return rts_rt_get_violations(r->arg0, &r->out0, &r->out1);
        return -EINVAL;
    case DYAD_RTS_SYNC_OP:
        if (r->op == 0u) return rts_fence_create(r->arg0, &r->out0);
        if (r->op == 1u) return rts_fence_signal(r->arg0, r->arg1);
        if (r->op == 2u) return rts_fence_merge(r->arg0, r->arg1, &r->out0);
        if (r->op == 3u) return rts_evflag_post(r->arg0);
        if (r->op == 4u) { r->out0 = rts_evflag_wait(r->arg0, r->arg1 != 0u, r->arg2 != 0u); return 0; }
        if (r->op == 5u) return rts_spsc_push(r->arg0);
        if (r->op == 6u) return rts_spsc_pop(&r->out0);
        if (r->op == 7u) return rts_mpsc_push(r->arg0);
        if (r->op == 8u) return rts_mpsc_pop(&r->out0);
        if (r->op == 9u) return rts_msgq_send(r->arg0, (uint64_t)r->arg1, (uint8_t)r->arg2);
        if (r->op == 10u) return rts_msgq_recv(&r->out0, &r->out1);
        if (r->op == 11u) return rts_kobj_alloc(r->arg0, pid, &r->out0, &r->out1);
        if (r->op == 12u) return rts_barrier_init(r->arg0);
        if (r->op == 13u) return rts_barrier_arrive(r->arg0, r->arg1);
        if (r->op == 14u) return rts_seqlock_write(r->arg0);
        if (r->op == 15u) { r->out0 = rts_seqlock_read(&r->out1); return 0; }
        if (r->op == 16u) return rts_defer_push(r->arg0, r->arg1);
        if (r->op == 17u) { r->out0 = (uint32_t)rts_defer_drain(r->arg0); return 0; }
        if (r->op == 18u) { rts_memory_fence(); return 0; }
        return -EINVAL;
    default:
        return -ENOTTY;
    }
}

static const struct dev_ops rts_ops = { .ioctl = rts_ioctl };
static int rts_dev_init(void) { return dev_register("rtsync", &rts_ops, NULL, DEV_F_LOCAL_ONLY); }
driver_initcall(rts_dev_init);
#endif
