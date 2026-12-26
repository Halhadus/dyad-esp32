/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <dyad/kernel.h>
#include <dyad/rgroup.h>
#include <dyad/sync.h>
#include <dyad/time.h>

#define CPU_WINDOW_US 100000ull
#define IO_WINDOW_US  1000000ull

struct rg_slot {
    bool used;
    int  parent_id;
    char name[20];
    struct dyad_rgroup_limits lim;
    struct dyad_rgroup_usage usg;
};

static struct rg_slot rgroups[RGROUP_MAX];
static int pid_to_rg[CONFIG_MAX_PROCS + 4];
static struct dyad_qos_policy qos_tbl[CONFIG_MAX_PROCS + 4];
static uint8_t global_degrade = 0;
static spinlock_t rg_lock = SPINLOCK_INIT;

void rgroup_init(void)
{
    memset(rgroups, 0, sizeof(rgroups));
    memset(pid_to_rg, 0, sizeof(pid_to_rg));
    rgroups[0].used = true;
    rgroups[0].parent_id = -1;
    strlcpy(rgroups[0].name, "root", sizeof(rgroups[0].name));
    rgroups[0].lim.cpu_weight = 100u;
    rgroups[0].lim.cpuset_mask = 0x3u;
}

int rgroup_create(const char *name)
{
    if (!name || !name[0]) return -EINVAL;
    uint32_t f = spin_lock_irqsave(&rg_lock);
    for (int i = 1; i < RGROUP_MAX; i++) {
        if (!rgroups[i].used) {
            memset(&rgroups[i], 0, sizeof(rgroups[i]));
            rgroups[i].used = true;
            rgroups[i].parent_id = 0;
            strlcpy(rgroups[i].name, name, sizeof(rgroups[i].name));
            rgroups[i].lim.cpu_weight = 100u;
            rgroups[i].lim.cpuset_mask = 0x3u;
            spin_unlock_irqrestore(&rg_lock, f);
            return i;
        }
    }
    spin_unlock_irqrestore(&rg_lock, f);
    return -ENOSPC;
}

int rgroup_set_parent(int id, int parent_id)
{
    if (id <= 0 || id >= RGROUP_MAX || parent_id < 0 || parent_id >= RGROUP_MAX || id == parent_id)
        return -EINVAL;
    uint32_t f = spin_lock_irqsave(&rg_lock);
    if (!rgroups[id].used || !rgroups[parent_id].used) {
        spin_unlock_irqrestore(&rg_lock, f);
        return -ENOENT;
    }
    /* Guard against cycles */
    for (int cur = parent_id; cur >= 0; cur = rgroups[cur].parent_id) {
        if (cur == id) { spin_unlock_irqrestore(&rg_lock, f); return -EINVAL; }
    }
    rgroups[id].parent_id = parent_id;
    spin_unlock_irqrestore(&rg_lock, f);
    return 0;
}

int rgroup_destroy(int id)
{
    if (id <= 0 || id >= RGROUP_MAX) return -EINVAL;
    uint32_t f = spin_lock_irqsave(&rg_lock);
    if (!rgroups[id].used) { spin_unlock_irqrestore(&rg_lock, f); return -ENOENT; }
    for (size_t i = 0; i < ARRAY_SIZE(pid_to_rg); i++)
        if (pid_to_rg[i] == id) pid_to_rg[i] = 0;
    for (int i = 1; i < RGROUP_MAX; i++)
        if (rgroups[i].used && rgroups[i].parent_id == id) rgroups[i].parent_id = 0;
    rgroups[id].used = false;
    spin_unlock_irqrestore(&rg_lock, f);
#ifndef HOST_TEST
    extern void gdma_release_rgroup(int rg);
    gdma_release_rgroup(id);
#endif
    return 0;
}

int rgroup_find(const char *name)
{
    if (!name) return -EINVAL;
    uint32_t f = spin_lock_irqsave(&rg_lock);
    for (int i = 0; i < RGROUP_MAX; i++) {
        if (rgroups[i].used && strcmp(rgroups[i].name, name) == 0) {
            spin_unlock_irqrestore(&rg_lock, f);
            return i;
        }
    }
    spin_unlock_irqrestore(&rg_lock, f);
    return -ENOENT;
}

int rgroup_set_limits(int id, const struct dyad_rgroup_limits *lim)
{
    if (id < 0 || id >= RGROUP_MAX || !lim) return -EINVAL;
    uint32_t f = spin_lock_irqsave(&rg_lock);
    if (!rgroups[id].used) { spin_unlock_irqrestore(&rg_lock, f); return -EINVAL; }
    rgroups[id].lim = *lim;
    if (rgroups[id].lim.cpuset_mask == 0) rgroups[id].lim.cpuset_mask = 0x3u;
    if (rgroups[id].lim.cpu_weight == 0) rgroups[id].lim.cpu_weight = 100u;
    spin_unlock_irqrestore(&rg_lock, f);
    return 0;
}

int rgroup_get_limits(int id, struct dyad_rgroup_limits *lim)
{
    if (id < 0 || id >= RGROUP_MAX || !lim) return -EINVAL;
    uint32_t f = spin_lock_irqsave(&rg_lock);
    if (!rgroups[id].used) { spin_unlock_irqrestore(&rg_lock, f); return -EINVAL; }
    *lim = rgroups[id].lim;
    spin_unlock_irqrestore(&rg_lock, f);
    return 0;
}

int rgroup_get_usage(int id, struct dyad_rgroup_usage *usg)
{
    if (id < 0 || id >= RGROUP_MAX || !usg) return -EINVAL;
    uint32_t f = spin_lock_irqsave(&rg_lock);
    if (!rgroups[id].used) { spin_unlock_irqrestore(&rg_lock, f); return -EINVAL; }
    *usg = rgroups[id].usg;
    spin_unlock_irqrestore(&rg_lock, f);
    return 0;
}

int rgroup_attach_pid(int id, int pid)
{
    if (id < 0 || id >= RGROUP_MAX || pid < 0 || pid >= (int)ARRAY_SIZE(pid_to_rg))
        return -EINVAL;
    uint32_t f = spin_lock_irqsave(&rg_lock);
    if (!rgroups[id].used) { spin_unlock_irqrestore(&rg_lock, f); return -EINVAL; }
    pid_to_rg[pid] = id;
    spin_unlock_irqrestore(&rg_lock, f);
    return 0;
}

int rgroup_of_pid(int pid)
{
    if (pid < 0 || pid >= (int)ARRAY_SIZE(pid_to_rg)) return 0;
    uint32_t f = spin_lock_irqsave(&rg_lock);
    int r = pid_to_rg[pid];
    spin_unlock_irqrestore(&rg_lock, f);
    return r;
}

static bool valid_id(int id)
{
    return id >= 0 && id < RGROUP_MAX && rgroups[id].used;
}

static uint32_t ancestors_locked(int id)
{
    uint32_t mask = 0;
    for (int cur = id; valid_id(cur) && !(mask & BIT(cur)); cur = rgroups[cur].parent_id)
        mask |= BIT(cur);
    return mask;
}

static bool mem_fits_locked(uint32_t groups, size_t bytes)
{
    for (int i = 0; i < RGROUP_MAX; i++) {
        if (!(groups & BIT(i))) continue;
        uint32_t limit = rgroups[i].lim.mem_limit_bytes;
        if (!limit) limit = UINT32_MAX;
        uint32_t used = rgroups[i].usg.mem_bytes;
        if (used > limit || bytes > limit - used) {
            rgroups[i].usg.oom_events++;
            return false;
        }
    }
    return true;
}

bool rgroup_check_mem(int id, size_t add_bytes)
{
    uint32_t f = spin_lock_irqsave(&rg_lock);
    bool ok = valid_id(id) && mem_fits_locked(ancestors_locked(id), add_bytes);
    spin_unlock_irqrestore(&rg_lock, f);
    return ok;
}

XIP_TEXT bool rgroup_reserve_mem(int id, size_t bytes)
{
    uint32_t f = spin_lock_irqsave(&rg_lock);
    uint32_t groups = ancestors_locked(id);
    bool ok = groups && mem_fits_locked(groups, bytes);
    if (ok) {
        for (int i = 0; i < RGROUP_MAX; i++)
            if (groups & BIT(i)) rgroups[i].usg.mem_bytes += (uint32_t)bytes;
    }
    spin_unlock_irqrestore(&rg_lock, f);
    return ok;
}

XIP_TEXT bool rgroup_move_mem(int from, int to, size_t bytes)
{
    uint32_t f = spin_lock_irqsave(&rg_lock);
    uint32_t source = ancestors_locked(from);
    uint32_t dest = ancestors_locked(to);
    uint32_t add = dest & ~source;
    uint32_t sub = source & ~dest;
    bool ok = source && dest && mem_fits_locked(add, bytes);
    if (ok) {
        for (int i = 0; i < RGROUP_MAX; i++) {
            if (add & BIT(i)) rgroups[i].usg.mem_bytes += (uint32_t)bytes;
            if (sub & BIT(i)) {
                uint32_t used = rgroups[i].usg.mem_bytes;
                rgroups[i].usg.mem_bytes = used >= bytes ? used - (uint32_t)bytes : 0;
            }
        }
    }
    spin_unlock_irqrestore(&rg_lock, f);
    return ok;
}

void rgroup_charge_mem(int id, ssize_t delta)
{
    uint32_t f = spin_lock_irqsave(&rg_lock);
    for (int cur = id, depth = 0; valid_id(cur) && depth < RGROUP_MAX; cur = rgroups[cur].parent_id, depth++) {
        if (delta >= 0) {
            uint64_t next = (uint64_t)rgroups[cur].usg.mem_bytes + (uint64_t)delta;
            rgroups[cur].usg.mem_bytes = next > UINT32_MAX ? UINT32_MAX : (uint32_t)next;
        } else {
            uint32_t sub = (uint32_t)(0u - (uint32_t)delta);
            rgroups[cur].usg.mem_bytes = rgroups[cur].usg.mem_bytes > sub ? rgroups[cur].usg.mem_bytes - sub : 0;
        }
    }
    spin_unlock_irqrestore(&rg_lock, f);
}

static bool pids_fit_locked(int id)
{
    for (int cur = id, depth = 0; valid_id(cur) && depth < RGROUP_MAX; cur = rgroups[cur].parent_id, depth++) {
        uint32_t limit = rgroups[cur].lim.pid_max;
        if (rgroups[cur].usg.pids >= (limit ? limit : UINT32_MAX)) return false;
    }
    return true;
}

bool rgroup_check_pid(int id)
{
    uint32_t f = spin_lock_irqsave(&rg_lock);
    bool ok = valid_id(id) && pids_fit_locked(id);
    spin_unlock_irqrestore(&rg_lock, f);
    return ok;
}

XIP_TEXT bool rgroup_reserve_pid(int id)
{
    uint32_t f = spin_lock_irqsave(&rg_lock);
    bool ok = valid_id(id) && pids_fit_locked(id);
    if (ok) {
        for (int cur = id; cur >= 0; cur = rgroups[cur].parent_id)
            rgroups[cur].usg.pids++;
    }
    spin_unlock_irqrestore(&rg_lock, f);
    return ok;
}

void rgroup_charge_pid(int id, int delta)
{
    uint32_t f = spin_lock_irqsave(&rg_lock);
    for (int cur = id, depth = 0; valid_id(cur) && depth < RGROUP_MAX; cur = rgroups[cur].parent_id, depth++) {
        if (delta > 0) rgroups[cur].usg.pids += (uint32_t)delta;
        else if (rgroups[cur].usg.pids >= (uint32_t)(0u - (uint32_t)delta)) rgroups[cur].usg.pids -= (uint32_t)(0u - (uint32_t)delta);
        else rgroups[cur].usg.pids = 0;
    }
    spin_unlock_irqrestore(&rg_lock, f);
}

bool rgroup_check_fd(int id)
{
    bool ok = true;
    uint32_t f = spin_lock_irqsave(&rg_lock);
    for (int cur = id, depth = 0; valid_id(cur) && depth < RGROUP_MAX; cur = rgroups[cur].parent_id, depth++) {
        if (rgroups[cur].lim.fd_max > 0 && rgroups[cur].usg.fds >= rgroups[cur].lim.fd_max) {
            ok = false;
            break;
        }
    }
    spin_unlock_irqrestore(&rg_lock, f);
    return ok;
}

bool rgroup_reserve_fds(int id, unsigned count)
{
    uint32_t f = spin_lock_irqsave(&rg_lock);
    for (int cur = id, depth = 0; valid_id(cur) && depth < RGROUP_MAX; cur = rgroups[cur].parent_id, depth++) {
        uint32_t limit = rgroups[cur].lim.fd_max;
        uint32_t used = rgroups[cur].usg.fds;
        if (count > UINT32_MAX - used || (limit && (used > limit || count > limit - used))) {
            spin_unlock_irqrestore(&rg_lock, f);
            return false;
        }
    }
    for (int cur = id, depth = 0; valid_id(cur) && depth < RGROUP_MAX; cur = rgroups[cur].parent_id, depth++)
        rgroups[cur].usg.fds += count;
    spin_unlock_irqrestore(&rg_lock, f);
    return true;
}

void rgroup_charge_fd(int id, int delta)
{
    uint32_t f = spin_lock_irqsave(&rg_lock);
    for (int cur = id, depth = 0; valid_id(cur) && depth < RGROUP_MAX; cur = rgroups[cur].parent_id, depth++) {
        if (delta > 0) rgroups[cur].usg.fds += (uint32_t)delta;
        else if (rgroups[cur].usg.fds >= (uint32_t)(0u - (uint32_t)delta)) rgroups[cur].usg.fds -= (uint32_t)(0u - (uint32_t)delta);
        else rgroups[cur].usg.fds = 0;
    }
    spin_unlock_irqrestore(&rg_lock, f);
}

bool rgroup_check_io(int id, size_t bytes)
{
    uint64_t now = (uint64_t)ktime_get_us();
    bool ok = true;
    uint32_t f = spin_lock_irqsave(&rg_lock);
    /* Pass 1: rotate windows and verify all ancestors BEFORE charging any group. */
    for (int cur = id, depth = 0; valid_id(cur) && depth < RGROUP_MAX; cur = rgroups[cur].parent_id, depth++) {
        struct rg_slot *g = &rgroups[cur];
        if (now < g->usg.io_win_start_us || now - g->usg.io_win_start_us >= IO_WINDOW_US) {
            g->usg.io_win_start_us = now;
            g->usg.io_win_bytes = 0;
        }
        uint32_t lim = g->lim.io_bps_limit;
        if (lim > 0 && (bytes > lim || g->usg.io_win_bytes > lim - (uint32_t)bytes)) {
            g->usg.throttled_events++;
            ok = false;
            break;
        }
    }
    if (ok) {
        for (int cur = id, depth = 0; valid_id(cur) && depth < RGROUP_MAX; cur = rgroups[cur].parent_id, depth++) {
            struct rg_slot *g = &rgroups[cur];
            uint64_t next_win = (uint64_t)g->usg.io_win_bytes + (uint64_t)bytes;
            g->usg.io_win_bytes = next_win > UINT32_MAX ? UINT32_MAX : (uint32_t)next_win;
            g->usg.io_bytes += bytes;
        }
    }
    spin_unlock_irqrestore(&rg_lock, f);
    return ok;
}

bool rgroup_check_dma(int id, uint32_t add_ch)
{
    for (int cur = id, depth = 0; valid_id(cur) && depth < RGROUP_MAX; cur = rgroups[cur].parent_id, depth++) {
        if (rgroups[cur].lim.dma_max_ch > 0 &&
            rgroups[cur].usg.dma_ch + add_ch > rgroups[cur].lim.dma_max_ch)
            return false;
    }
    return true;
}

void rgroup_charge_dma(int id, int delta)
{
    uint32_t f = spin_lock_irqsave(&rg_lock);
    for (int cur = id, depth = 0; valid_id(cur) && depth < RGROUP_MAX; cur = rgroups[cur].parent_id, depth++) {
        if (delta > 0) rgroups[cur].usg.dma_ch += (uint32_t)delta;
        else if (rgroups[cur].usg.dma_ch >= (uint32_t)(0u - (uint32_t)delta)) rgroups[cur].usg.dma_ch -= (uint32_t)(0u - (uint32_t)delta);
        else rgroups[cur].usg.dma_ch = 0;
    }
    spin_unlock_irqrestore(&rg_lock, f);
}

bool rgroup_check_accel(int id, uint32_t accel_id)
{
    for (int cur = id, depth = 0; valid_id(cur) && depth < RGROUP_MAX; cur = rgroups[cur].parent_id, depth++) {
        if (rgroups[cur].lim.accel_mask != 0 && !(rgroups[cur].lim.accel_mask & BIT(accel_id & 31u)))
            return false;
    }
    return true;
}

bool rgroup_check_device(int id, uint32_t dev_class)
{
    for (int cur = id, depth = 0; valid_id(cur) && depth < RGROUP_MAX; cur = rgroups[cur].parent_id, depth++) {
        if (rgroups[cur].lim.dev_mask != 0 && !(rgroups[cur].lim.dev_mask & BIT(dev_class & 31u)))
            return false;
    }
    return true;
}

bool rgroup_check_ipc(int id, uint32_t add_msgs)
{
    for (int cur = id, depth = 0; valid_id(cur) && depth < RGROUP_MAX; cur = rgroups[cur].parent_id, depth++) {
        if (rgroups[cur].lim.ipc_max_msgs > 0 &&
            rgroups[cur].usg.ipc_msgs + add_msgs > rgroups[cur].lim.ipc_max_msgs)
            return false;
    }
    return true;
}

void rgroup_charge_ipc(int id, int delta)
{
    uint32_t f = spin_lock_irqsave(&rg_lock);
    for (int cur = id, depth = 0; valid_id(cur) && depth < RGROUP_MAX; cur = rgroups[cur].parent_id, depth++) {
        if (delta > 0) rgroups[cur].usg.ipc_msgs += (uint32_t)delta;
        else if (rgroups[cur].usg.ipc_msgs >= (uint32_t)(0u - (uint32_t)delta)) rgroups[cur].usg.ipc_msgs -= (uint32_t)(0u - (uint32_t)delta);
        else rgroups[cur].usg.ipc_msgs = 0;
    }
    spin_unlock_irqrestore(&rg_lock, f);
}

bool rgroup_check_storage(int id, size_t add_bytes)
{
    bool ok = true;
    uint32_t f = spin_lock_irqsave(&rg_lock);
    for (int cur = id, depth = 0; valid_id(cur) && depth < RGROUP_MAX; cur = rgroups[cur].parent_id, depth++) {
        uint32_t lim = rgroups[cur].lim.storage_limit;
        uint32_t used = rgroups[cur].usg.storage_bytes;
        if (lim > 0 && (add_bytes > lim || used > lim - (uint32_t)add_bytes)) {
            ok = false;
            break;
        }
    }
    spin_unlock_irqrestore(&rg_lock, f);
    return ok;
}

void rgroup_charge_storage(int id, ssize_t delta)
{
    uint32_t f = spin_lock_irqsave(&rg_lock);
    for (int cur = id, depth = 0; valid_id(cur) && depth < RGROUP_MAX; cur = rgroups[cur].parent_id, depth++) {
        if (delta >= 0) {
            uint64_t next = (uint64_t)rgroups[cur].usg.storage_bytes + (uint64_t)delta;
            rgroups[cur].usg.storage_bytes = next > UINT32_MAX ? UINT32_MAX : (uint32_t)next;
        } else {
            uint32_t sub = (uint32_t)(0u - (uint32_t)delta);
            rgroups[cur].usg.storage_bytes = rgroups[cur].usg.storage_bytes > sub ? rgroups[cur].usg.storage_bytes - sub : 0;
        }
    }
    spin_unlock_irqrestore(&rg_lock, f);
}

uint32_t rgroup_cpuset(int id)
{
    uint32_t mask = 0x3u;
    uint32_t f = spin_lock_irqsave(&rg_lock);
    for (int cur = id, depth = 0; valid_id(cur) && depth < RGROUP_MAX; cur = rgroups[cur].parent_id, depth++) {
        if (rgroups[cur].lim.cpuset_mask) mask &= rgroups[cur].lim.cpuset_mask;
    }
    spin_unlock_irqrestore(&rg_lock, f);
    return mask ? mask : 0x3u;
}

uint32_t rgroup_cpu_weight(int id)
{
    uint32_t f = spin_lock_irqsave(&rg_lock);
    uint32_t w = valid_id(id) && rgroups[id].lim.cpu_weight ? rgroups[id].lim.cpu_weight : 100u;
    spin_unlock_irqrestore(&rg_lock, f);
    return w;
}

uint32_t rgroup_power_budget_mw(int id)
{
    uint32_t best = 0u;
    uint32_t f = spin_lock_irqsave(&rg_lock);
    for (int cur = id, depth = 0; valid_id(cur) && depth < RGROUP_MAX; cur = rgroups[cur].parent_id, depth++) {
        uint32_t v = rgroups[cur].lim.power_budget_mw;
        if (v && (!best || v < best)) best = v;
    }
    spin_unlock_irqrestore(&rg_lock, f);
    return best;
}

uint32_t rgroup_rt_budget_us(int id)
{
    uint32_t best = 0u;
    uint32_t f = spin_lock_irqsave(&rg_lock);
    for (int cur = id, depth = 0; valid_id(cur) && depth < RGROUP_MAX; cur = rgroups[cur].parent_id, depth++) {
        uint32_t v = rgroups[cur].lim.rt_budget_us;
        if (v && (!best || v < best)) best = v;
    }
    spin_unlock_irqrestore(&rg_lock, f);
    return best;
}

void rgroup_charge_cpu(int id, uint32_t us)
{
    uint64_t now = (uint64_t)ktime_get_us();
    uint32_t f = spin_lock_irqsave(&rg_lock);
    for (int cur = id, depth = 0; valid_id(cur) && depth < RGROUP_MAX; cur = rgroups[cur].parent_id, depth++) {
        struct rg_slot *g = &rgroups[cur];
        if (now < g->usg.cpu_win_start_us || now - g->usg.cpu_win_start_us >= CPU_WINDOW_US) {
            g->usg.cpu_win_start_us = now;
            g->usg.cpu_win_used_us = 0;
        }
        g->usg.cpu_us += us;
        g->usg.cpu_win_used_us += us;
        if (g->lim.cpu_quota_us > 0 && g->usg.cpu_win_used_us > g->lim.cpu_quota_us)
            g->usg.throttled_events++;
    }
    spin_unlock_irqrestore(&rg_lock, f);
}

bool rgroup_cpu_throttled(int id)
{
    uint64_t now = (uint64_t)ktime_get_us();
    bool th = false;
    uint32_t f = spin_lock_irqsave(&rg_lock);
    for (int cur = id, depth = 0; valid_id(cur) && depth < RGROUP_MAX; cur = rgroups[cur].parent_id, depth++) {
        struct rg_slot *g = &rgroups[cur];
        if (g->lim.cpu_quota_us == 0) continue;
        if (now < g->usg.cpu_win_start_us || now - g->usg.cpu_win_start_us >= CPU_WINDOW_US) {
            g->usg.cpu_win_start_us = now;
            g->usg.cpu_win_used_us = 0;
            continue;
        }
        if (g->usg.cpu_win_used_us >= g->lim.cpu_quota_us) { th = true; break; }
    }
    spin_unlock_irqrestore(&rg_lock, f);
    return th;
}

bool rgroup_cpu_quota_strict(int id)
{
    bool st = false;
    uint32_t f = spin_lock_irqsave(&rg_lock);
    for (int cur = id, depth = 0; valid_id(cur) && depth < RGROUP_MAX; cur = rgroups[cur].parent_id, depth++) {
        if (rgroups[cur].lim.cpu_quota_us && rgroups[cur].lim.cpu_quota_strict) {
            st = true;
            break;
        }
    }
    spin_unlock_irqrestore(&rg_lock, f);
    return st;
}

void rgroup_record_stall(int id, enum rgroup_ctrl ctrl, uint32_t us)
{
    uint32_t f = spin_lock_irqsave(&rg_lock);
    if (valid_id(id)) {
        if (ctrl == RG_CPU) rgroups[id].usg.psi_cpu_us += us;
        else if (ctrl == RG_MEM) rgroups[id].usg.psi_mm_us += us;
        else if (ctrl == RG_IO) rgroups[id].usg.psi_io_us += us;
    }
    spin_unlock_irqrestore(&rg_lock, f);
}

XIP_TEXT int rgroup_format(char *buf, size_t n)
{
    if (!buf || n == 0) return 0;
    int w = 0;
    uint32_t f = spin_lock_irqsave(&rg_lock);
    for (int i = 0; i < RGROUP_MAX && (size_t)w < n - 1; i++) {
        if (!rgroups[i].used) continue;
        const struct rg_slot *g = &rgroups[i];
        int m = snprintf(buf + w, n - (size_t)w,
            "[%d] %-10s p=%d wt=%u cpus=0x%x cpu_us=%u q=%u mem=%u/%u pid=%u/%u fd=%u/%u dma=%u/%u th=%u oom=%u\n",
            i, g->name, g->parent_id, (unsigned)g->lim.cpu_weight, (unsigned)g->lim.cpuset_mask,
            (unsigned)g->usg.cpu_us, (unsigned)g->lim.cpu_quota_us,
            (unsigned)g->usg.mem_bytes, (unsigned)g->lim.mem_limit_bytes,
            (unsigned)g->usg.pids, (unsigned)g->lim.pid_max,
            (unsigned)g->usg.fds, (unsigned)g->lim.fd_max,
            (unsigned)g->usg.dma_ch, (unsigned)g->lim.dma_max_ch,
            (unsigned)g->usg.throttled_events, (unsigned)g->usg.oom_events);
        if (m > 0) w += (size_t)m >= n - (size_t)w ? (int)(n - (size_t)w) - 1 : m;
    }
    spin_unlock_irqrestore(&rg_lock, f);
    return w;
}

void qos_init(void)
{
    memset(qos_tbl, 0, sizeof(qos_tbl));
    global_degrade = 0;
}

int qos_set_policy(int pid, const struct dyad_qos_policy *pol)
{
    if (pid < 0 || pid >= (int)ARRAY_SIZE(qos_tbl) || !pol) return -EINVAL;
    qos_tbl[pid] = *pol;
    return 0;
}

int qos_get_policy(int pid, struct dyad_qos_policy *pol)
{
    if (pid < 0 || pid >= (int)ARRAY_SIZE(qos_tbl) || !pol) return -EINVAL;
    *pol = qos_tbl[pid];
    return 0;
}

void qos_update_overload(uint8_t cpu_load_pct, uint8_t mem_pressure_pct)
{
    uint8_t lvl = 0;
    if (cpu_load_pct >= 95u || mem_pressure_pct >= 95u) lvl = 3;
    else if (cpu_load_pct >= 85u || mem_pressure_pct >= 85u) lvl = 2;
    else if (cpu_load_pct >= 70u || mem_pressure_pct >= 75u) lvl = 1;
    global_degrade = lvl;
}

uint8_t qos_get_degrade_level(void) { return global_degrade; }

XIP_TEXT int qos_format(char *buf, size_t n)
{
    return snprintf(buf, n, "degrade_level=%u (0=normal 1=light 2=heavy 3=critical)\n",
                    (unsigned)global_degrade);
}
