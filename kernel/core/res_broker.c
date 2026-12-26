/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Global hardware resource broker: safe transactional admission (created_new rollback),
 * graph-traversing deadline propagation, per-core Liu-Layland RT bound, DMA BW, energy policy. */
#include <dyad/kernel.h>
#include <dyad/res_broker.h>
#include <dyad/mm.h>
#include <dyad/sync.h>
#include <dyad/time.h>

#define RB_LEASE_MAX  16
#define RB_DEP_MAX    16
#define RB_TX_MAX     4
#define RB_TX_ITEMS   6
#define RB_ENERGY_MAX 8

struct rb_lease {
    uint8_t  used;
    uint8_t  kind;
    int16_t  owner_pid;
    uint32_t unit_id;
    ktime_t  expires_us;
};

struct rb_dep_edge {
    uint8_t  used;
    uint32_t from_tag;
    uint32_t to_tag;
    ktime_t  propagated_dl;
};

struct rb_tx {
    uint8_t  used;
    int16_t  pid;
    uint8_t  count;
    int8_t   leases[RB_TX_ITEMS];
    uint8_t  created_new[RB_TX_ITEMS];
};

struct rb_energy_ent {
    int16_t  pid;
    uint8_t  used;
    uint64_t uj;
};

static struct rb_lease g_leases[RB_LEASE_MAX];
static struct rb_dep_edge g_deps[RB_DEP_MAX];
static struct rb_tx g_txs[RB_TX_MAX];
static struct rb_energy_ent g_energy[RB_ENERGY_MAX];
static uint32_t g_rt_util_core[CONFIG_MAX_CORES];
#define RB_RT_RES_MAX 12
static struct { int16_t pid; int8_t core; uint8_t used; uint32_t u_x1000; } g_rt_res[RB_RT_RES_MAX];
static uint32_t g_dma_bw_used_kbps = 0;
static struct { int16_t pid; uint32_t kbps; uint8_t used; } g_dma_bw[8];
static spinlock_t g_rb_lock = SPINLOCK_INIT;

void rb_init(void)
{
    memset(g_leases, 0, sizeof(g_leases));
    memset(g_deps, 0, sizeof(g_deps));
    memset(g_txs, 0, sizeof(g_txs));
    memset(g_energy, 0, sizeof(g_energy));
    memset(g_dma_bw, 0, sizeof(g_dma_bw));
    memset(g_rt_util_core, 0, sizeof(g_rt_util_core));
    memset(g_rt_res, 0, sizeof(g_rt_res));
    g_dma_bw_used_kbps = 0;
}

static int lease_acquire_locked(enum rb_res_kind kind, uint32_t unit_id, int pid,
                                uint32_t ttl_ms, bool *created_new_out)
{
    ktime_t now = ktime_get_us();
    if (created_new_out) *created_new_out = false;
    for (int i = 0; i < RB_LEASE_MAX; i++) {
        if (g_leases[i].used && g_leases[i].expires_us > 0 && now >= g_leases[i].expires_us)
            g_leases[i].used = 0;
        if (g_leases[i].used && g_leases[i].kind == (uint8_t)kind && g_leases[i].unit_id == unit_id)
            return (g_leases[i].owner_pid == pid) ? i : -EBUSY;
    }
    for (int i = 0; i < RB_LEASE_MAX; i++) {
        if (!g_leases[i].used) {
            g_leases[i].used = 1;
            g_leases[i].kind = (uint8_t)kind;
            g_leases[i].owner_pid = (int16_t)pid;
            g_leases[i].unit_id = unit_id;
            g_leases[i].expires_us = ttl_ms ? (now + (ktime_t)ttl_ms * 1000) : 0;
            if (created_new_out) *created_new_out = true;
            return i;
        }
    }
    return -ENOSPC;
}

int rb_hw_acquire(enum rb_res_kind kind, uint32_t unit_id, int pid, uint32_t ttl_ms)
{
    if ((unsigned)kind >= RB_RES_COUNT) return -EINVAL;
    uint32_t f = spin_lock_irqsave(&g_rb_lock);
    int r = lease_acquire_locked(kind, unit_id, pid, ttl_ms, NULL);
    spin_unlock_irqrestore(&g_rb_lock, f);
    return r;
}

int rb_hw_release(enum rb_res_kind kind, uint32_t unit_id, int pid)
{
    uint32_t f = spin_lock_irqsave(&g_rb_lock);
    for (int i = 0; i < RB_LEASE_MAX; i++) {
        if (g_leases[i].used && g_leases[i].kind == (uint8_t)kind &&
            g_leases[i].unit_id == unit_id && (pid < 0 || g_leases[i].owner_pid == pid)) {
            g_leases[i].used = 0;
            spin_unlock_irqrestore(&g_rb_lock, f);
            return 0;
        }
    }
    spin_unlock_irqrestore(&g_rb_lock, f);
    return -ENOENT;
}

int rb_hw_revoke(enum rb_res_kind kind, uint32_t unit_id)
{
    return rb_hw_release(kind, unit_id, -1);
}

int rb_query_res(enum rb_res_kind kind, uint32_t unit_id, int *owner_pid_out)
{
    if ((unsigned)kind >= RB_RES_COUNT) return -EINVAL;
    ktime_t now = ktime_get_us();
    uint32_t f = spin_lock_irqsave(&g_rb_lock);
    for (int i = 0; i < RB_LEASE_MAX; i++) {
        if (g_leases[i].used && g_leases[i].expires_us > 0 && now >= g_leases[i].expires_us)
            g_leases[i].used = 0;
        if (g_leases[i].used && g_leases[i].kind == (uint8_t)kind && g_leases[i].unit_id == unit_id) {
            if (owner_pid_out) *owner_pid_out = g_leases[i].owner_pid;
            spin_unlock_irqrestore(&g_rb_lock, f);
            return 1;
        }
    }
    spin_unlock_irqrestore(&g_rb_lock, f);
    if (owner_pid_out) *owner_pid_out = -1;
    return 0;
}

void rb_release_pid(int pid)
{
    if (pid <= 0) return;
    uint32_t f = spin_lock_irqsave(&g_rb_lock);
    for (int i = 0; i < RB_LEASE_MAX; i++) {
        if (g_leases[i].used && g_leases[i].owner_pid == pid)
            g_leases[i].used = 0;
    }
    for (int i = 0; i < RB_TX_MAX; i++) {
        if (g_txs[i].used && g_txs[i].pid == pid)
            g_txs[i].used = 0;
    }
    /* Reclaim all per-core RT utilization reserved by this PID */
    for (int i = 0; i < RB_RT_RES_MAX; i++) {
        if (g_rt_res[i].used && g_rt_res[i].pid == pid) {
            int c = g_rt_res[i].core;
            uint32_t u = g_rt_res[i].u_x1000;
            if (c >= 0 && c < CONFIG_MAX_CORES)
                g_rt_util_core[c] = (g_rt_util_core[c] > u) ? (g_rt_util_core[c] - u) : 0u;
            g_rt_res[i].used = 0;
        }
    }
    spin_unlock_irqrestore(&g_rb_lock, f);
    rb_dma_bw_release(pid);
}

int rb_tx_begin(int pid)
{
    uint32_t f = spin_lock_irqsave(&g_rb_lock);
    for (int i = 0; i < RB_TX_MAX; i++) {
        if (!g_txs[i].used) {
            g_txs[i].used = 1;
            g_txs[i].pid = (int16_t)pid;
            g_txs[i].count = 0;
            for (int k = 0; k < RB_TX_ITEMS; k++) {
                g_txs[i].leases[k] = -1;
                g_txs[i].created_new[k] = 0;
            }
            spin_unlock_irqrestore(&g_rb_lock, f);
            return i;
        }
    }
    spin_unlock_irqrestore(&g_rb_lock, f);
    return -ENOSPC;
}

int rb_tx_add(int tx_id, enum rb_res_kind kind, uint32_t unit_id, uint32_t ttl_ms)
{
    if (tx_id < 0 || tx_id >= RB_TX_MAX) return -EINVAL;
    uint32_t f = spin_lock_irqsave(&g_rb_lock);
    if (!g_txs[tx_id].used || g_txs[tx_id].count >= RB_TX_ITEMS) {
        spin_unlock_irqrestore(&g_rb_lock, f);
        return -ENOSPC;
    }
    bool created_new = false;
    int l = lease_acquire_locked(kind, unit_id, g_txs[tx_id].pid, ttl_ms, &created_new);
    if (l < 0) {
        spin_unlock_irqrestore(&g_rb_lock, f);
        return l;
    }
    uint8_t idx = g_txs[tx_id].count++;
    g_txs[tx_id].leases[idx] = (int8_t)l;
    g_txs[tx_id].created_new[idx] = created_new ? 1u : 0u;
    spin_unlock_irqrestore(&g_rb_lock, f);
    return 0;
}

int rb_tx_commit(int tx_id)
{
    if (tx_id < 0 || tx_id >= RB_TX_MAX) return -EINVAL;
    uint32_t f = spin_lock_irqsave(&g_rb_lock);
    if (!g_txs[tx_id].used) { spin_unlock_irqrestore(&g_rb_lock, f); return -ENOENT; }
    g_txs[tx_id].used = 0;
    spin_unlock_irqrestore(&g_rb_lock, f);
    return 0;
}

void rb_tx_rollback(int tx_id)
{
    if (tx_id < 0 || tx_id >= RB_TX_MAX) return;
    uint32_t f = spin_lock_irqsave(&g_rb_lock);
    if (g_txs[tx_id].used) {
        /* Only release leases newly acquired by this transaction */
        for (uint8_t k = 0; k < g_txs[tx_id].count; k++) {
            int l = g_txs[tx_id].leases[k];
            if (g_txs[tx_id].created_new[k] && l >= 0 && l < RB_LEASE_MAX)
                g_leases[l].used = 0;
        }
        g_txs[tx_id].used = 0;
    }
    spin_unlock_irqrestore(&g_rb_lock, f);
}

static bool dep_reach_locked(uint32_t cur, uint32_t target, int depth)
{
    if (cur == target) return true;
    if (depth > RB_DEP_MAX) return false;
    for (int i = 0; i < RB_DEP_MAX; i++) {
        if (g_deps[i].used && g_deps[i].from_tag == cur) {
            if (dep_reach_locked(g_deps[i].to_tag, target, depth + 1)) return true;
        }
    }
    return false;
}

bool rb_dep_has_cycle(uint32_t from_tag, uint32_t to_tag)
{
    uint32_t f = spin_lock_irqsave(&g_rb_lock);
    bool cyc = dep_reach_locked(to_tag, from_tag, 0);
    spin_unlock_irqrestore(&g_rb_lock, f);
    return cyc;
}

int rb_dep_add(uint32_t from_tag, uint32_t to_tag)
{
    if (from_tag == to_tag) return -EDEADLK;
    uint32_t f = spin_lock_irqsave(&g_rb_lock);
    if (dep_reach_locked(to_tag, from_tag, 0)) {
        spin_unlock_irqrestore(&g_rb_lock, f);
        return -EDEADLK;
    }
    for (int i = 0; i < RB_DEP_MAX; i++) {
        if (!g_deps[i].used) {
            g_deps[i].used = 1;
            g_deps[i].from_tag = from_tag;
            g_deps[i].to_tag = to_tag;
            g_deps[i].propagated_dl = 0;
            spin_unlock_irqrestore(&g_rb_lock, f);
            return 0;
        }
    }
    spin_unlock_irqrestore(&g_rb_lock, f);
    return -ENOSPC;
}

static ktime_t propagate_walk_locked(uint32_t src_tag, ktime_t dl_us, int depth, int *hops)
{
    ktime_t tightest = dl_us;
    if (depth >= RB_DEP_MAX) return tightest;
    for (int i = 0; i < RB_DEP_MAX; i++) {
        if (!g_deps[i].used || g_deps[i].from_tag != src_tag) continue;
        ktime_t child_dl = (dl_us > 100) ? (dl_us - dl_us / 20) : dl_us;
        if (g_deps[i].propagated_dl == 0 || child_dl < g_deps[i].propagated_dl)
            g_deps[i].propagated_dl = child_dl;
        (*hops)++;
        ktime_t sub = propagate_walk_locked(g_deps[i].to_tag, child_dl, depth + 1, hops);
        if (sub < tightest) tightest = sub;
    }
    return tightest;
}

int rb_deadline_propagate(uint32_t src_tag, ktime_t dl_us, ktime_t *out_dl)
{
    if (!out_dl) return -EINVAL;
    int hops = 0;
    uint32_t f = spin_lock_irqsave(&g_rb_lock);
    ktime_t res = propagate_walk_locked(src_tag, dl_us, 0, &hops);
    spin_unlock_irqrestore(&g_rb_lock, f);
    /* If node has no outgoing edges, apply single-hop 5% headroom */
    *out_dl = (hops > 0) ? res : (dl_us > 100 ? (dl_us - dl_us / 20) : dl_us);
    return hops;
}

int rb_rt_admit_core_pid(int pid, int core, uint32_t period_us, uint32_t runtime_us)
{
    if (core < 0 || core >= CONFIG_MAX_CORES) return -EINVAL;
    if (period_us == 0 || runtime_us == 0 || runtime_us > period_us) return -EINVAL;
    uint32_t u = (uint32_t)(((uint64_t)runtime_us * 1000ull) / period_us);
    uint32_t f = spin_lock_irqsave(&g_rb_lock);
    /* Per-core Liu-Layland utilization bound: ln(2) ~= 0.693 */
    if (g_rt_util_core[core] + u > 693u) {
        spin_unlock_irqrestore(&g_rb_lock, f);
        return -EBUSY;
    }
    int slot = -1;
    if (pid > 0) {
        for (int i = 0; i < RB_RT_RES_MAX; i++) {
            if (!g_rt_res[i].used) { slot = i; break; }
        }
        if (slot < 0) {
            spin_unlock_irqrestore(&g_rb_lock, f);
            return -ENOSPC;
        }
        g_rt_res[slot].used = 1;
        g_rt_res[slot].pid = (int16_t)pid;
        g_rt_res[slot].core = (int8_t)core;
        g_rt_res[slot].u_x1000 = u;
    }
    g_rt_util_core[core] += u;
    spin_unlock_irqrestore(&g_rb_lock, f);
    return core;
}

int rb_rt_admit_core(int core, uint32_t period_us, uint32_t runtime_us)
{
    return rb_rt_admit_core_pid(0, core, period_us, runtime_us);
}

int rb_rt_admit(uint32_t period_us, uint32_t runtime_us)
{
    if (period_us == 0 || runtime_us == 0 || runtime_us > period_us) return -EINVAL;
    int best = 0;
    uint32_t f = spin_lock_irqsave(&g_rb_lock);
    for (int c = 1; c < CONFIG_MAX_CORES; c++)
        if (g_rt_util_core[c] < g_rt_util_core[best]) best = c;
    spin_unlock_irqrestore(&g_rb_lock, f);
    int r = rb_rt_admit_core(best, period_us, runtime_us);
    if (r >= 0) return 0;
    for (int c = 0; c < CONFIG_MAX_CORES; c++) {
        if (c == best) continue;
        if (rb_rt_admit_core(c, period_us, runtime_us) >= 0) return 0;
    }
    return -EBUSY;
}

void rb_rt_release_core(int core, uint32_t period_us, uint32_t runtime_us)
{
    if (core < 0 || core >= CONFIG_MAX_CORES || period_us == 0) return;
    uint32_t u = (uint32_t)(((uint64_t)runtime_us * 1000ull) / period_us);
    uint32_t f = spin_lock_irqsave(&g_rb_lock);
    g_rt_util_core[core] = (g_rt_util_core[core] > u) ? (g_rt_util_core[core] - u) : 0u;
    spin_unlock_irqrestore(&g_rb_lock, f);
}

void rb_rt_release(uint32_t period_us, uint32_t runtime_us)
{
    if (period_us == 0) return;
    uint32_t u = (uint32_t)(((uint64_t)runtime_us * 1000ull) / period_us);
    uint32_t f = spin_lock_irqsave(&g_rb_lock);
    int best = 0;
    for (int c = 1; c < CONFIG_MAX_CORES; c++)
        if (g_rt_util_core[c] > g_rt_util_core[best]) best = c;
    g_rt_util_core[best] = (g_rt_util_core[best] > u) ? (g_rt_util_core[best] - u) : 0u;
    spin_unlock_irqrestore(&g_rb_lock, f);
}

static void rb_rt_release_pid_core(int pid, int core, uint32_t period_us, uint32_t runtime_us)
{
    if (core < 0 || core >= CONFIG_MAX_CORES || period_us == 0) return;
    uint32_t u = (uint32_t)(((uint64_t)runtime_us * 1000ull) / period_us);
    uint32_t f = spin_lock_irqsave(&g_rb_lock);
    bool found = false;
    if (pid > 0) {
        for (int i = 0; i < RB_RT_RES_MAX; i++) {
            if (g_rt_res[i].used && g_rt_res[i].pid == pid &&
                g_rt_res[i].core == core && g_rt_res[i].u_x1000 == u) {
                g_rt_res[i].used = 0;
                g_rt_res[i].pid = 0;
                g_rt_res[i].u_x1000 = 0;
                found = true;
                break;
            }
        }
    }
    if (pid <= 0 || found)
        g_rt_util_core[core] = (g_rt_util_core[core] > u) ? (g_rt_util_core[core] - u) : 0u;
    spin_unlock_irqrestore(&g_rb_lock, f);
}

int rb_apply_profile(int pid, const struct dyad_app_profile *prof)
{
    if (!prof) return -EINVAL;
    bool rt_admitted = false;
    int rt_core = -1;
    if (prof->rt_period_us > 0 && prof->rt_budget_us > 0) {
        int c0 = 0;
        uint32_t f = spin_lock_irqsave(&g_rb_lock);
        for (int c = 1; c < CONFIG_MAX_CORES; c++)
            if (g_rt_util_core[c] < g_rt_util_core[c0]) c0 = c;
        spin_unlock_irqrestore(&g_rb_lock, f);
        rt_core = rb_rt_admit_core_pid(pid, c0, prof->rt_period_us, prof->rt_budget_us);
        if (rt_core < 0) return rt_core;
        rt_admitted = true;
    }
    int tx = rb_tx_begin(pid);
    if (tx < 0) {
        if (rt_admitted) rb_rt_release_pid_core(pid, rt_core, prof->rt_period_us, prof->rt_budget_us);
        return tx;
    }
    /* Reserve the actual requested number of distinct DMA channel units (max 5 on S3) */
    uint32_t want_dma = prof->dma_channels;
    if (want_dma > 5u) {
        rb_tx_rollback(tx);
        if (rt_admitted) rb_rt_release_pid_core(pid, rt_core, prof->rt_period_us, prof->rt_budget_us);
        return -EINVAL;
    }
    uint32_t got_dma = 0;
    for (uint32_t ch = 0; ch < 5u && got_dma < want_dma; ch++) {
        if (rb_tx_add(tx, RB_RES_DMA, ch, 0) == 0) got_dma++;
    }
    if (got_dma < want_dma) {
        rb_tx_rollback(tx);
        if (rt_admitted) rb_rt_release_pid_core(pid, rt_core, prof->rt_period_us, prof->rt_budget_us);
        return -EBUSY;
    }
    int cr = rb_tx_commit(tx);
    if (cr < 0 && rt_admitted)
        rb_rt_release_pid_core(pid, rt_core, prof->rt_period_us, prof->rt_budget_us);
    return cr;
}

int rb_pressure_mitigate(uint8_t cpu_pct, uint8_t mem_pct, uint8_t io_pct)
{
    /* bit0=reclaim, bit1=throttle_bg, bit2=boost_freq */
    int actions = 0;
    if (mem_pct >= 80u) {
        actions |= BIT(0);
#ifndef HOST_TEST
        mm_auto_reclaim_check();
#endif
    }
    if (io_pct >= 85u || cpu_pct >= 90u) actions |= BIT(1);
    if (cpu_pct >= 75u && mem_pct < 85u) actions |= BIT(2);
    return actions;
}

uint32_t rb_energy_select_mhz(uint8_t cpu_load, uint32_t budget_mw, uint32_t next_event_us)
{
    uint32_t mhz = 80u;
    if (cpu_load >= 75u || (cpu_load >= 40u && next_event_us >= 20000u)) mhz = 240u;
    else if (cpu_load >= 35u) mhz = 160u;
    else if (cpu_load <= 10u) mhz = 40u;
    if (budget_mw > 0) {
        if (budget_mw < 90u && mhz > 40u) mhz = 40u;
        else if (budget_mw < 130u && mhz > 80u) mhz = 80u;
        else if (budget_mw < 200u && mhz > 160u) mhz = 160u;
    }
    return mhz;
}

void rb_energy_charge(int pid, uint32_t uj)
{
    uint32_t f = spin_lock_irqsave(&g_rb_lock);
    int free_i = -1;
    for (int i = 0; i < RB_ENERGY_MAX; i++) {
        if (g_energy[i].used && g_energy[i].pid == pid) {
            g_energy[i].uj += uj;
            spin_unlock_irqrestore(&g_rb_lock, f);
            return;
        }
        if (!g_energy[i].used && free_i < 0) free_i = i;
    }
    if (free_i >= 0) {
        g_energy[free_i].used = 1;
        g_energy[free_i].pid = (int16_t)pid;
        g_energy[free_i].uj = uj;
    }
    spin_unlock_irqrestore(&g_rb_lock, f);
}

uint64_t rb_energy_get_uj(int pid)
{
    uint64_t v = 0;
    uint32_t f = spin_lock_irqsave(&g_rb_lock);
    for (int i = 0; i < RB_ENERGY_MAX; i++)
        if (g_energy[i].used && g_energy[i].pid == pid) { v = g_energy[i].uj; break; }
    spin_unlock_irqrestore(&g_rb_lock, f);
    return v;
}

#define RB_DMA_BW_MAX_KBPS 320000u

int rb_dma_bw_reserve(int pid, uint32_t kbps)
{
    if (kbps == 0) return -EINVAL;
    uint32_t f = spin_lock_irqsave(&g_rb_lock);
    if (g_dma_bw_used_kbps > RB_DMA_BW_MAX_KBPS ||
        kbps > RB_DMA_BW_MAX_KBPS - g_dma_bw_used_kbps) {
        spin_unlock_irqrestore(&g_rb_lock, f);
        return -ENOSPC;
    }
    for (int i = 0; i < 8; i++) {
        if (!g_dma_bw[i].used) {
            g_dma_bw[i].used = 1;
            g_dma_bw[i].pid = (int16_t)pid;
            g_dma_bw[i].kbps = kbps;
            g_dma_bw_used_kbps += kbps;
            spin_unlock_irqrestore(&g_rb_lock, f);
            return 0;
        }
    }
    spin_unlock_irqrestore(&g_rb_lock, f);
    return -ENOSPC;
}

void rb_dma_bw_release(int pid)
{
    uint32_t f = spin_lock_irqsave(&g_rb_lock);
    for (int i = 0; i < 8; i++) {
        if (g_dma_bw[i].used && g_dma_bw[i].pid == pid) {
            g_dma_bw_used_kbps = g_dma_bw_used_kbps > g_dma_bw[i].kbps
                                 ? (g_dma_bw_used_kbps - g_dma_bw[i].kbps) : 0u;
            g_dma_bw[i].used = 0;
        }
    }
    spin_unlock_irqrestore(&g_rb_lock, f);
}

uint32_t rb_timer_coalesce_us(uint32_t deadline_us, uint32_t window_us)
{
    if (window_us == 0) return deadline_us;
    uint32_t rem = deadline_us % window_us;
    return rem ? (deadline_us + (window_us - rem)) : deadline_us;
}

static uint32_t g_rt_wcet_us[CONFIG_MAX_CORES];

void rb_rt_record_exec_core(int pid, int core, uint32_t dur_us)
{
    if (core < 0 || core >= CONFIG_MAX_CORES) return;
    uint32_t f = spin_lock_irqsave(&g_rb_lock);
    for (int i = 0; i < RB_RT_RES_MAX; i++) {
        if (g_rt_res[i].used && g_rt_res[i].pid == pid && g_rt_res[i].core == core) {
            if (dur_us > g_rt_wcet_us[core])
                g_rt_wcet_us[core] = dur_us;
            break;
        }
    }
    spin_unlock_irqrestore(&g_rb_lock, f);
}

void rb_rt_record_exec(int pid, uint32_t dur_us)
{
    int c = cpu_id();
    if (c < 0 || c >= CONFIG_MAX_CORES) c = 0;
    rb_rt_record_exec_core(pid, c, dur_us);
}

int rb_rt_sched_analyze(int core, uint32_t irq_x1000, uint32_t mem_bw_x1000,
                        uint32_t max_blocking_us, struct rb_rt_report *out)
{
    if (core < 0 || core >= CONFIG_MAX_CORES || !out) return -EINVAL;
    uint32_t f = spin_lock_irqsave(&g_rb_lock);
    uint32_t u = g_rt_util_core[core];
    uint32_t wcet = g_rt_wcet_us[core];
    spin_unlock_irqrestore(&g_rb_lock, f);
    uint32_t penalty = irq_x1000 + mem_bw_x1000;
    uint32_t bound = (penalty < 693u) ? (693u - penalty) : 0u;
    out->util_x1000 = u;
    out->irq_x1000 = irq_x1000;
    out->mem_bw_x1000 = mem_bw_x1000;
    out->effective_bound_x1000 = bound;
    out->max_wcet_us = wcet;
    out->max_blocking_us = max_blocking_us;
    out->schedulable = (u <= bound) && (max_blocking_us <= 50000u);
    return out->schedulable ? 0 : -EBUSY;
}

#ifndef HOST_TEST
#include <dyad/dev.h>
#include <dyad/proc.h>
#include <dyad/cap_sys_rt.h>
#include <uapi/dyad/ioctl.h>

static int broker_dev_ioctl(void *priv, struct vfs_file *f, uint32_t cmd, void *arg)
{
    (void)priv; (void)f;
    if (!arg) return -EINVAL;
    struct proc *p = proc_current();
    int pid = p ? p->pid : 0;
    struct dyad_rb_rt_req *r = arg;
    switch (cmd) {
    case DYAD_RB_RT_ADMIT: {
        struct dyad_rta_task tk = { .wcet_us = r->runtime_us, .period_us = r->period_us, .deadline_us = r->period_us, .prio = 1u };
        int ec = rta_edf_check(&tk, 1u, r->irq_x1000, r->mem_bw_x1000);
        if (ec < 0) return ec;
        return rb_rt_admit_core_pid(pid, r->core, r->period_us, r->runtime_us);
    }
    case DYAD_RB_RT_ANALYZE: {
        struct rb_rt_report rep;
        int rc = rb_rt_sched_analyze(r->core, r->irq_x1000, r->mem_bw_x1000, 1000u, &rep);
        r->util_x1000 = rep.util_x1000;
        r->bound_x1000 = rep.effective_bound_x1000;
        r->schedulable = rep.schedulable ? 1u : 0u;
        return rc;
    }
    case DYAD_RB_DMA_RESERVE:
        return rb_dma_bw_reserve(pid, r->dma_kbps);
    case DYAD_RB_EXT: {
        struct dyad_rb_ext_req *e = arg;
        switch (e->op) {
        case 0u: e->rc = rb_hw_acquire((enum rb_res_kind)e->res_id, e->arg0, pid, e->arg1); return e->rc;
        case 1u: e->rc = rb_hw_release((enum rb_res_kind)e->res_id, e->arg0, pid); return e->rc;
        case 2u:
            if (pid > 1) { e->rc = -EPERM; return -EPERM; }
            e->rc = rb_hw_revoke((enum rb_res_kind)e->res_id, e->arg0);
            return e->rc;
        case 3u: {
            int tx = rb_tx_begin(pid);
            if (tx < 0) { e->rc = tx; return tx; }
            (void)rb_tx_add(tx, (enum rb_res_kind)e->res_id, e->arg0, e->arg1);
            e->rc = rb_tx_commit(tx);
            if (e->rc < 0) rb_tx_rollback(tx);
            return e->rc;
        }
        case 4u:
            e->rc = rb_dep_add(e->arg0, e->arg1);
            return e->rc;
        case 5u:
            rb_energy_charge(pid, e->arg0);
            e->out0 = rb_energy_get_uj(pid);
            return 0;
        case 6u: {
            static spinlock_t ext_lease_lock = SPINLOCK_INIT;
            static struct dyad_rb_lease *ext_leases = NULL;
            if (!ext_leases) {
                struct dyad_rb_lease *lp = kzalloc(sizeof(*lp) * 8u, MEM_INTERNAL);
                if (!lp) return -ENOMEM;
                uint32_t fl = spin_lock_irqsave(&ext_lease_lock);
                if (!ext_leases) ext_leases = lp;
                else kfree(lp);
                spin_unlock_irqrestore(&ext_lease_lock, fl);
            }
            struct dyad_rb_lease cand;
            memset(&cand, 0, sizeof(cand));
            cand.res_class = e->res_id; cand.unit_id = e->arg0; cand.active = 1u; cand.owner_pid = pid;
            uint32_t now_us = (uint32_t)ktime_get_us();
            uint32_t fl = spin_lock_irqsave(&ext_lease_lock);
            if (e->arg1 == 0u) {
                int free_i = -1;
                for (int i = 0; i < 8; i++) {
                    if (ext_leases[i].active) {
                        int c = rb_lease_check_conflict(&ext_leases[i], &cand);
                        if (c < 0) { spin_unlock_irqrestore(&ext_lease_lock, fl); e->rc = c; return c; }
                    } else if (free_i < 0) free_i = i;
                }
                if (free_i < 0) { spin_unlock_irqrestore(&ext_lease_lock, fl); e->rc = -ENOSPC; return -ENOSPC; }
                ext_leases[free_i] = cand;
                (void)rb_lease_renew(&ext_leases[free_i], now_us, 100000u);
                spin_unlock_irqrestore(&ext_lease_lock, fl);
                e->out0 = (uint32_t)free_i; e->rc = 0;
                return 0;
            }
            uint32_t slot = e->arg0 & 7u;
            if (!ext_leases[slot].active) {
                spin_unlock_irqrestore(&ext_lease_lock, fl);
                e->rc = -ENOENT;
                return -ENOENT;
            }
            if (ext_leases[slot].owner_pid != pid && pid > 1) {
                spin_unlock_irqrestore(&ext_lease_lock, fl);
                e->rc = -EPERM;
                return -EPERM;
            }
            if (e->arg1 == 1u) e->rc = rb_lease_renew(&ext_leases[slot], now_us, 100000u);
            else if (e->arg1 == 2u) e->rc = rb_lease_transfer(&ext_leases[slot], pid);
            else { ext_leases[slot].active = 0u; e->rc = 0; }
            spin_unlock_irqrestore(&ext_lease_lock, fl);
            return e->rc;
        }
        case 7u:
            e->out0 = rb_predict_avail(e->res_id, e->arg0, e->arg1);
            return 0;
        case 8u: {
            struct dyad_rta_task tk = { .wcet_us = e->arg0, .period_us = e->arg1, .deadline_us = e->arg1, .prio = 1u };
            e->rc = rta_fixed_prio_check(&tk, 1u, 0u, &e->out0);
            return e->rc;
        }
        case 9u:
            e->out0 = rb_timer_coalesce_us(e->arg0, e->arg1);
            return 0;
        default:
            return -EINVAL;
        }
    }
    default:
        return -ENOTTY;
    }
}

static const struct dev_ops broker_dev_ops = { .ioctl = broker_dev_ioctl };

static int broker_dev_init(void)
{
    return dev_register("broker", &broker_dev_ops, NULL, DEV_F_LOCAL_ONLY);
}
driver_initcall(broker_dev_init);
#endif

