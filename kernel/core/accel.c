/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Hardware accelerator priority job queue with non-blocking deferred worker and SW fallback. */
#include <dyad/kernel.h>
#include <dyad/accel.h>
#include <dyad/irq.h>
#include <dyad/mm.h>
#include <dyad/proc.h>
#include <dyad/rgroup.h>
#include <dyad/time.h>
#include <dyad/trace.h>

#define ACCEL_JOB_MAX  8
#define ACCEL_HIST_MAX 16

struct accel_job {
    enum accel_job_state state;
    enum dyad_accel_id   id;
    uint8_t              prio;
    uint8_t              dep_policy;
    uint8_t              allow_sw;
    uint8_t              ctx_pinned;
    int8_t               dep_job_id;
    int8_t               dep2_job_id;
    uint8_t              dl_missed;
    bool                 cancel_requested;
    uint32_t             dep_seq;
    uint32_t             dep2_seq;
    size_t               payload_bytes;
    ktime_t              deadline_us;
    accel_job_fn_t       fn;
    void                *ctx;
    int                  result;
    uint32_t             seq;
    struct completion    done;
};

struct accel_hist_entry {
    uint32_t seq;
    int      res;
    uint8_t  slot;
    uint8_t  state;
    uint8_t  _pad[2];
};

static const char *const accel_names[ACCEL_COUNT] = {
    "aes", "sha", "rsa", "hmac", "ds", "rng", "gdma", "pie"
};

static struct accel_stats stats[ACCEL_COUNT];
static int reserved_pid[ACCEL_COUNT];
static size_t hw_thresh[ACCEL_COUNT] = { 64, 128, 0, 0, 0, 0, 64, 32 };
static struct accel_job jobs[ACCEL_JOB_MAX];
static struct accel_hist_entry dep_hist[ACCEL_HIST_MAX];
static uint8_t dep_hist_head = 0;
static uint32_t job_seq = 1;
#ifndef HOST_TEST
static struct work_item accel_works[ACCEL_COUNT];
static void accel_engine_worker(void *arg);
#endif
static bool engine_worker_pending[ACCEL_COUNT];
static spinlock_t accel_lock = SPINLOCK_INIT;
static bool accel_quota_check_locked(enum dyad_accel_id id, size_t bytes, ktime_t now, bool has_rt_dl);
static void accel_quota_consume_locked(enum dyad_accel_id id, size_t bytes, bool has_rt_dl);

void accel_init(void)
{
    memset(stats, 0, sizeof(stats));
    memset(jobs, 0, sizeof(jobs));
    memset(dep_hist, 0, sizeof(dep_hist));
    memset(engine_worker_pending, 0, sizeof(engine_worker_pending));
    dep_hist_head = 0;
    job_seq = 1;
    for (int i = 0; i < ACCEL_COUNT; i++) reserved_pid[i] = -1;
    for (int i = 0; i < ACCEL_JOB_MAX; i++) {
        jobs[i].dep_job_id = -1;
        jobs[i].dep2_job_id = -1;
        comp_init(&jobs[i].done);
    }
}

void accel_mark_busy(enum dyad_accel_id id)
{
    if ((unsigned)id >= ACCEL_COUNT) return;
    uint32_t f = spin_lock_irqsave(&accel_lock);
    if (stats[id].busy_count < 255) stats[id].busy_count++;
    spin_unlock_irqrestore(&accel_lock, f);
}

void accel_mark_idle(enum dyad_accel_id id)
{
    if ((unsigned)id >= ACCEL_COUNT) return;
    uint32_t f = spin_lock_irqsave(&accel_lock);
    if (stats[id].busy_count > 0) stats[id].busy_count--;
    spin_unlock_irqrestore(&accel_lock, f);
}

bool accel_is_busy(enum dyad_accel_id id)
{
    return (unsigned)id < ACCEL_COUNT && stats[id].busy_count > 0;
}

int accel_reserve(enum dyad_accel_id id, int pid)
{
    if ((unsigned)id >= ACCEL_COUNT) return -EINVAL;
    uint32_t f = spin_lock_irqsave(&accel_lock);
    if (reserved_pid[id] >= 0 && reserved_pid[id] != pid) {
        spin_unlock_irqrestore(&accel_lock, f);
        return -EBUSY;
    }
    reserved_pid[id] = pid;
    stats[id].reserved = 1;
    spin_unlock_irqrestore(&accel_lock, f);
    return 0;
}

void accel_release(enum dyad_accel_id id, int pid)
{
    if ((unsigned)id >= ACCEL_COUNT) return;
    uint32_t f = spin_lock_irqsave(&accel_lock);
    if (reserved_pid[id] == pid || pid < 0) {
        reserved_pid[id] = -1;
        stats[id].reserved = 0;
    }
    spin_unlock_irqrestore(&accel_lock, f);
}

void accel_release_pid(int pid)
{
    if (pid < 0) return;
    uint32_t f = spin_lock_irqsave(&accel_lock);
    for (int i = 0; i < ACCEL_COUNT; i++) {
        if (reserved_pid[i] == pid) {
            reserved_pid[i] = -1;
            stats[i].reserved = 0;
        }
    }
    spin_unlock_irqrestore(&accel_lock, f);
}

void accel_set_sw_threshold(enum dyad_accel_id id, size_t min_hw_bytes)
{
    if ((unsigned)id < ACCEL_COUNT) hw_thresh[id] = min_hw_bytes;
}

bool accel_should_use_hw(enum dyad_accel_id id, size_t payload_bytes)
{
    if ((unsigned)id >= ACCEL_COUNT) return false;
    return payload_bytes >= hw_thresh[id];
}

static uint32_t hist_latest_seq_locked(int slot)
{
    for (uint32_t k = 1; k <= ACCEL_HIST_MAX; k++) {
        uint8_t idx = (uint8_t)((dep_hist_head + ACCEL_HIST_MAX - k) % ACCEL_HIST_MAX);
        if (dep_hist[idx].seq != 0u && dep_hist[idx].slot == (uint8_t)slot)
            return dep_hist[idx].seq;
    }
    return 0u;
}

static bool hist_lookup_locked(int slot, uint32_t seq, enum accel_job_state *st_out, int *res_out)
{
    for (uint32_t k = 1; k <= ACCEL_HIST_MAX; k++) {
        uint8_t idx = (uint8_t)((dep_hist_head + ACCEL_HIST_MAX - k) % ACCEL_HIST_MAX);
        if (dep_hist[idx].seq == seq && dep_hist[idx].slot == (uint8_t)slot) {
            if (st_out) *st_out = (enum accel_job_state)dep_hist[idx].state;
            if (res_out) *res_out = dep_hist[idx].res;
            return true;
        }
    }
    return false;
}

static void hist_record_locked(int slot, uint32_t seq, enum accel_job_state st, int res)
{
    if (seq == 0u) return;
    for (uint32_t k = 1; k <= ACCEL_HIST_MAX; k++) {
        uint8_t idx = (uint8_t)((dep_hist_head + ACCEL_HIST_MAX - k) % ACCEL_HIST_MAX);
        if (dep_hist[idx].seq == seq && dep_hist[idx].slot == (uint8_t)slot) {
            dep_hist[idx].state = (uint8_t)st;
            dep_hist[idx].res = res;
            return;
        }
    }
    dep_hist[dep_hist_head].slot = (uint8_t)slot;
    dep_hist[dep_hist_head].seq = seq;
    dep_hist[dep_hist_head].state = (uint8_t)st;
    dep_hist[dep_hist_head].res = res;
    dep_hist_head = (uint8_t)((dep_hist_head + 1u) % ACCEL_HIST_MAX);
}

uint32_t accel_job_seq(int job_id)
{
    if (job_id < 0 || job_id >= ACCEL_JOB_MAX) return 0u;
    uint32_t f = spin_lock_irqsave(&accel_lock);
    uint32_t s = (jobs[job_id].state != ACCEL_JOB_FREE) ? jobs[job_id].seq : hist_latest_seq_locked(job_id);
    spin_unlock_irqrestore(&accel_lock, f);
    return s;
}

/* Return: 0=wait, 1=ready, 2=cascade-fail */
static int dep_one_check_locked(int8_t dep, uint32_t want, uint8_t policy, int *err_out)
{
    if (dep < 0 || dep >= ACCEL_JOB_MAX) return 1;
    enum accel_job_state st = ACCEL_JOB_FREE;
    int res = 0;

    if (jobs[dep].state != ACCEL_JOB_FREE && (want == 0u || jobs[dep].seq == want)) {
        st = jobs[dep].state;
        res = jobs[dep].result;
    } else if (want != 0u && hist_lookup_locked(dep, want, &st, &res)) {
        /* Found exact generation in ring history */
    } else {
        /* Pinned generation evicted from history: fail closed under REQUIRE_OK */
        if (want != 0u && policy == ACCEL_DEP_REQUIRE_OK) {
            if (err_out) *err_out = -ENOENT;
            return 2;
        }
        return 1;
    }

    if (st == ACCEL_JOB_QUEUED || st == ACCEL_JOB_RUNNING) return 0;
    if (st == ACCEL_JOB_FAILED || st == ACCEL_JOB_CANCELED) {
        if (policy == ACCEL_DEP_REQUIRE_OK) {
            if (err_out) *err_out = (res < 0) ? res : -ECANCELED;
            return 2;
        }
    }
    return 1;
}

static int dep_check_locked(const struct accel_job *j, int *err_out)
{
    int r1 = dep_one_check_locked(j->dep_job_id, j->dep_seq, j->dep_policy, err_out);
    if (r1 == 2) return 2;
    int r2 = dep_one_check_locked(j->dep2_job_id, j->dep2_seq, j->dep_policy, err_out);
    if (r2 == 2) return 2;
    if (r1 == 0 || r2 == 0) return 0;
    return 1;
}

static bool dep_has_cycle_locked(int slot, int dep1, int dep2)
{
    uint8_t visited = 0;
    int8_t stack[ACCEL_JOB_MAX * 2];
    int sp = 0;
    if (dep1 >= 0 && dep1 < ACCEL_JOB_MAX) stack[sp++] = (int8_t)dep1;
    if (dep2 >= 0 && dep2 < ACCEL_JOB_MAX) stack[sp++] = (int8_t)dep2;
    while (sp > 0) {
        int cur = stack[--sp];
        if (cur == slot) return true;
        if (cur < 0 || cur >= ACCEL_JOB_MAX) continue;
        if (visited & (1u << cur)) continue;
        visited |= (uint8_t)(1u << cur);
        if (jobs[cur].state == ACCEL_JOB_FREE) continue;
        if (jobs[cur].dep_job_id >= 0 && sp < ACCEL_JOB_MAX * 2) stack[sp++] = jobs[cur].dep_job_id;
        if (jobs[cur].dep2_job_id >= 0 && sp < ACCEL_JOB_MAX * 2) stack[sp++] = jobs[cur].dep2_job_id;
    }
    return false;
}

static uint32_t accel_collect_dep_wake_locked(int done_slot, uint32_t done_seq)
{
    uint32_t wake_mask = 0;
    for (int i = 0; i < ACCEL_JOB_MAX; i++) {
        if (jobs[i].state != ACCEL_JOB_QUEUED) continue;
        bool match = (jobs[i].dep_job_id == done_slot && (jobs[i].dep_seq == 0u || jobs[i].dep_seq == done_seq)) ||
                     (jobs[i].dep2_job_id == done_slot && (jobs[i].dep2_seq == 0u || jobs[i].dep2_seq == done_seq));
        if (match && (unsigned)jobs[i].id < ACCEL_COUNT) {
            wake_mask |= BIT((uint32_t)jobs[i].id);
            engine_worker_pending[jobs[i].id] = true;
        }
    }
    return wake_mask;
}

static void accel_kick_engines(uint32_t wake_mask)
{
#ifndef HOST_TEST
    for (int eid = 0; eid < ACCEL_COUNT; eid++) {
        if (!(wake_mask & BIT((uint32_t)eid))) continue;
        int target_core = eid & 1;
        int wr = work_submit_core(target_core, &accel_works[eid], accel_engine_worker,
                                  (void *)(uintptr_t)eid, 16u);
        if (wr < 0 && wr != -EALREADY) {
            uint32_t f = spin_lock_irqsave(&accel_lock);
            engine_worker_pending[eid] = false;
            spin_unlock_irqrestore(&accel_lock, f);
        }
    }
#else
    (void)wake_mask;
#endif
}

static uint32_t accel_finish_slot_locked(int slot, enum accel_job_state st, int res)
{
    jobs[slot].result = res;
    jobs[slot].state = st;
    hist_record_locked(slot, jobs[slot].seq, st, res);
    uint32_t wake = accel_collect_dep_wake_locked(slot, jobs[slot].seq);
    comp_complete_all(&jobs[slot].done);
    return wake;
}

static int accel_step_internal(int filter_id, bool *more_out)
{
    int best = -1;
    uint32_t cascade_wake = 0;
    void *unpin_cascade[ACCEL_JOB_MAX];
    int unpin_n = 0;
    if (more_out) *more_out = false;
    ktime_t now = ktime_get_us();
    uint32_t f = spin_lock_irqsave(&accel_lock);
    for (int i = 0; i < ACCEL_JOB_MAX; i++) {
        if (jobs[i].state != ACCEL_JOB_QUEUED) continue;
        if (filter_id >= 0 && (int)jobs[i].id != filter_id) continue;
        int dep_err = -ECANCELED;
        int dc = dep_check_locked(&jobs[i], &dep_err);
        if (dc == 2) {
            enum dyad_accel_id fid = jobs[i].id;
            if ((unsigned)fid < ACCEL_COUNT) {
                stats[fid].failed++;
                if (jobs[i].deadline_us && !jobs[i].dl_missed && now > jobs[i].deadline_us) {
                    jobs[i].dl_missed = 1u;
                    stats[fid].deadline_misses++;
                }
            }
            if (jobs[i].ctx_pinned) {
                unpin_cascade[unpin_n++] = jobs[i].ctx;
                jobs[i].ctx_pinned = 0u;
            }
            cascade_wake |= accel_finish_slot_locked(i, ACCEL_JOB_FAILED, dep_err);
            continue;
        }
        if (dc == 0) continue;
        /* Honor strict HW-only request: skip while engine is busy */
        if ((unsigned)jobs[i].id < ACCEL_COUNT && !jobs[i].allow_sw && stats[jobs[i].id].busy_count > 0)
            continue;
        /* Enforce per-engine token-bucket quota (check only; never charge unselected jobs) */
        if ((unsigned)jobs[i].id < ACCEL_COUNT &&
            !accel_quota_check_locked(jobs[i].id, jobs[i].payload_bytes, now, jobs[i].deadline_us != 0))
            continue;
        if (best < 0 || jobs[i].prio > jobs[best].prio ||
            (jobs[i].prio == jobs[best].prio && jobs[i].deadline_us &&
             (!jobs[best].deadline_us || jobs[i].deadline_us < jobs[best].deadline_us)) ||
            (jobs[i].prio == jobs[best].prio && jobs[i].deadline_us == jobs[best].deadline_us &&
             jobs[i].seq < jobs[best].seq)) {
            best = i;
        }
    }
    if (best < 0) {
        if (filter_id >= 0 && filter_id < ACCEL_COUNT) engine_worker_pending[filter_id] = false;
        spin_unlock_irqrestore(&accel_lock, f);
#ifndef HOST_TEST
        for (int k = 0; k < unpin_n; k++) (void)mm_unpin_dma(unpin_cascade[k]);
#else
        (void)unpin_cascade; (void)unpin_n;
#endif
        if (cascade_wake) accel_kick_engines(cascade_wake);
        return 0;
    }
    enum dyad_accel_id id = jobs[best].id;
    if ((unsigned)id >= ACCEL_COUNT) {
        void *up = jobs[best].ctx_pinned ? jobs[best].ctx : NULL;
        jobs[best].ctx_pinned = 0u;
        cascade_wake |= accel_finish_slot_locked(best, ACCEL_JOB_FAILED, -EINVAL);
        spin_unlock_irqrestore(&accel_lock, f);
#ifndef HOST_TEST
        for (int k = 0; k < unpin_n; k++) (void)mm_unpin_dma(unpin_cascade[k]);
        if (up) (void)mm_unpin_dma(up);
#else
        (void)up; (void)unpin_cascade; (void)unpin_n;
#endif
        if (cascade_wake) accel_kick_engines(cascade_wake);
        return 0;
    }
    /* Charge token bucket ONLY for the single job being dispatched */
    accel_quota_consume_locked(id, jobs[best].payload_bytes, jobs[best].deadline_us != 0);
    bool use_hw = accel_should_use_hw(id, jobs[best].payload_bytes);
    if (!jobs[best].allow_sw) {
        use_hw = true;
    } else if (stats[id].busy_count > 0) {
        use_hw = false;
        stats[id].sw_fallbacks++;
    } else if (!use_hw) {
        stats[id].sw_fallbacks++;
    }
    if (jobs[best].deadline_us && !jobs[best].dl_missed && now > jobs[best].deadline_us) {
        jobs[best].dl_missed = 1u;
        stats[id].deadline_misses++;
    }
    jobs[best].state = ACCEL_JOB_RUNNING;
    if (use_hw) stats[id].busy_count++;
    accel_job_fn_t fn = jobs[best].fn;
    void *ctx = jobs[best].ctx;
    size_t plen = jobs[best].payload_bytes;
    spin_unlock_irqrestore(&accel_lock, f);

#ifndef HOST_TEST
    for (int k = 0; k < unpin_n; k++) (void)mm_unpin_dma(unpin_cascade[k]);
#else
    (void)unpin_cascade; (void)unpin_n;
#endif

    trace_record_event(TRACE_ACCEL_SUBMIT, 28, (uint32_t)id, (uint32_t)plen);
    ktime_t t0 = ktime_get_us();
    int r = fn(ctx, use_hw);
    ktime_t dt = ktime_get_us() - t0;
    if (dt < 0) dt = 0;
#ifndef HOST_TEST
    extern void (*g_prof_wq_hook)(int hist_id, uint32_t us);
    if (g_prof_wq_hook) g_prof_wq_hook(4, (uint32_t)dt);
#endif

    void *unpin_ctx = NULL;
    f = spin_lock_irqsave(&accel_lock);
    if (use_hw && stats[id].busy_count > 0) stats[id].busy_count--;
    stats[id].busy_us += (uint64_t)dt;
    if (jobs[best].ctx_pinned) {
        unpin_ctx = jobs[best].ctx;
        jobs[best].ctx_pinned = 0u;
    }
    spin_unlock_irqrestore(&accel_lock, f);
#ifndef HOST_TEST
    /* Unpin BEFORE signaling waiters so memory lifecycle is cleanly finalized */
    if (unpin_ctx) (void)mm_unpin_dma(unpin_ctx);
#else
    (void)unpin_ctx;
#endif

    f = spin_lock_irqsave(&accel_lock);
    uint32_t wake_mask = cascade_wake;
    if (!jobs[best].cancel_requested) {
        enum accel_job_state fst = (r >= 0) ? ACCEL_JOB_DONE : ACCEL_JOB_FAILED;
        if (r >= 0) stats[id].completed++;
        else stats[id].failed++;
        wake_mask |= accel_finish_slot_locked(best, fst, r);
    } else {
        wake_mask |= accel_finish_slot_locked(best, ACCEL_JOB_CANCELED, -ECANCELED);
    }
    bool more = false;
    for (int i = 0; i < ACCEL_JOB_MAX; i++) {
        if (jobs[i].state == ACCEL_JOB_QUEUED && jobs[i].id == id) { more = true; break; }
    }
    engine_worker_pending[id] = more;
    if (more_out) *more_out = more;
    spin_unlock_irqrestore(&accel_lock, f);
    if (wake_mask) accel_kick_engines(wake_mask);
    trace_record_event(TRACE_ACCEL_DONE, 28, (uint32_t)id, (uint32_t)dt);
    return 1;
}

int accel_step(void) { return accel_step_internal(-1, NULL); }
int accel_step_id(enum dyad_accel_id id) { return accel_step_internal((int)id, NULL); }

#ifndef HOST_TEST
static void accel_engine_worker(void *arg)
{
    int id = (int)(uintptr_t)arg;
    extern uint8_t thermal_accel_duty_pct(void);
    uint8_t duty = thermal_accel_duty_pct();
    int max_jobs = (duty <= 50u) ? 1 : 2;
    ktime_t t0 = ktime_get_us();
    bool more = false;
    /* Bounded per wakeup (1-2 jobs or 2 ms) so sibling jobs and thermal limits are respected. */
    for (int i = 0; i < max_jobs; i++) {
        if (i > 0 && (ktime_get_us() - t0) >= 2000) break;
        if (accel_step_internal(id, &more) == 0 || !more) break;
    }
    if (more && (unsigned)id < ACCEL_COUNT) {
        int target_core = id & 1;
        int wr = (duty <= 25u)
            ? work_submit_delayed(&accel_works[id], accel_engine_worker, (void *)(uintptr_t)id, 1000u)
            : work_submit_core(target_core, &accel_works[id], accel_engine_worker,
                               (void *)(uintptr_t)id, 16u);
        if (wr < 0 && wr != -EALREADY)
            (void)accel_step_internal(id, NULL);
    }
}
#endif

static int accel_submit_core(enum dyad_accel_id id, uint8_t prio, size_t payload_bytes,
                             accel_job_fn_t fn, void *ctx, bool allow_sw_fallback,
                             bool pin_ctx,
                             int dep_job_id, uint32_t dep_seq,
                             int dep2_job_id, uint32_t dep2_seq,
                             enum accel_dep_policy dep_pol, ktime_t deadline_us)
{
    if ((unsigned)id >= ACCEL_COUNT || !fn) return -EINVAL;
#ifndef HOST_TEST
    struct proc *p = proc_current();
    if (p && !rgroup_check_accel(p->rgroup_id, (uint32_t)id)) return -EPERM;
    if (pin_ctx && ctx && payload_bytes > 0) {
        int pr = mm_pin_dma(ctx, payload_bytes);
        if (pr < 0) return pr;
    } else {
        pin_ctx = false;
    }
#else
    pin_ctx = false;
#endif
    int slot = -1;
    bool kick = false;
    uint32_t f = spin_lock_irqsave(&accel_lock);
    for (int i = 0; i < ACCEL_JOB_MAX; i++) {
        if (jobs[i].state == ACCEL_JOB_FREE) {
            slot = i;
            break;
        }
    }
    if (slot < 0) {
        spin_unlock_irqrestore(&accel_lock, f);
#ifndef HOST_TEST
        if (pin_ctx) (void)mm_unpin_dma(ctx);
#endif
        return -ENOSPC;
    }
    if (dep_job_id >= 0 && dep_job_id < ACCEL_JOB_MAX) {
        if (dep_seq == 0u) {
            dep_seq = (jobs[dep_job_id].state != ACCEL_JOB_FREE)
                      ? jobs[dep_job_id].seq : hist_latest_seq_locked(dep_job_id);
        }
    } else {
        dep_job_id = -1;
        dep_seq = 0u;
    }
    if (dep2_job_id >= 0 && dep2_job_id < ACCEL_JOB_MAX) {
        if (dep2_seq == 0u) {
            dep2_seq = (jobs[dep2_job_id].state != ACCEL_JOB_FREE)
                       ? jobs[dep2_job_id].seq : hist_latest_seq_locked(dep2_job_id);
        }
    } else {
        dep2_job_id = -1;
        dep2_seq = 0u;
    }
    if (dep_has_cycle_locked(slot, dep_job_id, dep2_job_id)) {
        spin_unlock_irqrestore(&accel_lock, f);
#ifndef HOST_TEST
        if (pin_ctx) (void)mm_unpin_dma(ctx);
#endif
        return -EDEADLK;
    }
    jobs[slot].state = ACCEL_JOB_QUEUED;
    jobs[slot].id = id;
    jobs[slot].prio = prio;
    jobs[slot].dep_policy = (uint8_t)dep_pol;
    jobs[slot].allow_sw = allow_sw_fallback ? 1u : 0u;
    jobs[slot].ctx_pinned = pin_ctx ? 1u : 0u;
    jobs[slot].dep_job_id = (int8_t)dep_job_id;
    jobs[slot].dep2_job_id = (int8_t)dep2_job_id;
    jobs[slot].dl_missed = 0u;
    jobs[slot].cancel_requested = false;
    jobs[slot].dep_seq = dep_seq;
    jobs[slot].dep2_seq = dep2_seq;
    jobs[slot].deadline_us = deadline_us;
    jobs[slot].payload_bytes = payload_bytes;
    jobs[slot].fn = fn;
    jobs[slot].ctx = ctx;
    jobs[slot].result = 0;
    jobs[slot].seq = job_seq++;
    if (job_seq == 0u) job_seq = 1u;
    comp_reinit(&jobs[slot].done);
    stats[id].submitted++;
    if (!engine_worker_pending[id]) {
        engine_worker_pending[id] = true;
        kick = true;
    }
    spin_unlock_irqrestore(&accel_lock, f);
#ifndef HOST_TEST
    if (kick) {
        int target_core = (int)id & 1;
        int wr = work_submit_core(target_core, &accel_works[id], accel_engine_worker,
                                  (void *)(uintptr_t)id, prio);
        if (wr < 0 && wr != -EALREADY)
            (void)accel_step_internal((int)id, NULL);
    }
#else
    (void)kick;
#endif
    return slot;
}

int accel_submit_pol2(enum dyad_accel_id id, uint8_t prio, size_t payload_bytes,
                      accel_job_fn_t fn, void *ctx, bool allow_sw_fallback,
                      int dep_job_id, uint32_t dep_seq,
                      int dep2_job_id, uint32_t dep2_seq,
                      enum accel_dep_policy dep_pol, ktime_t deadline_us)
{
    return accel_submit_core(id, prio, payload_bytes, fn, ctx, allow_sw_fallback, false,
                             dep_job_id, dep_seq, dep2_job_id, dep2_seq, dep_pol, deadline_us);
}

int accel_submit_pinned(enum dyad_accel_id id, uint8_t prio,
                        void *buf, size_t payload_bytes,
                        accel_job_fn_t fn, bool allow_sw_fallback,
                        int dep_job_id, uint32_t dep_seq,
                        enum accel_dep_policy dep_pol, ktime_t deadline_us)
{
    return accel_submit_core(id, prio, payload_bytes, fn, buf, allow_sw_fallback, true,
                             dep_job_id, dep_seq, -1, 0u, dep_pol, deadline_us);
}

int accel_submit_pol(enum dyad_accel_id id, uint8_t prio, size_t payload_bytes,
                     accel_job_fn_t fn, void *ctx, bool allow_sw_fallback,
                     int dep_job_id, uint32_t dep_seq, enum accel_dep_policy dep_pol,
                     ktime_t deadline_us)
{
    return accel_submit_core(id, prio, payload_bytes, fn, ctx, allow_sw_fallback, false,
                             dep_job_id, dep_seq, -1, 0u, dep_pol, deadline_us);
}

int accel_submit_ex(enum dyad_accel_id id, uint8_t prio, size_t payload_bytes,
                    accel_job_fn_t fn, void *ctx, bool allow_sw_fallback,
                    int dep_job_id, ktime_t deadline_us)
{
    return accel_submit_pol(id, prio, payload_bytes, fn, ctx, allow_sw_fallback,
                            dep_job_id, 0u, ACCEL_DEP_REQUIRE_OK, deadline_us);
}

int accel_submit(enum dyad_accel_id id, uint8_t prio, size_t payload_bytes,
                 accel_job_fn_t fn, void *ctx, bool allow_sw_fallback)
{
    return accel_submit_pol(id, prio, payload_bytes, fn, ctx, allow_sw_fallback,
                            -1, 0u, ACCEL_DEP_REQUIRE_OK, 0);
}

int accel_submit_sync(enum dyad_accel_id id, uint8_t prio, size_t payload_bytes,
                      accel_job_fn_t fn, void *ctx, bool allow_sw_fallback, int *result_out)
{
    int j = accel_submit(id, prio, payload_bytes, fn, ctx, allow_sw_fallback);
    if (j < 0) return j;
    for (;;) {
        uint32_t f = spin_lock_irqsave(&accel_lock);
        bool queued = (jobs[j].state == ACCEL_JOB_QUEUED);
        spin_unlock_irqrestore(&accel_lock, f);
        if (!queued || accel_step() == 0) break;
    }
    return accel_wait(j, 5000000, result_out);
}

int accel_wait(int job_id, ktime_t timeout_us, int *result_out)
{
    if (job_id < 0 || job_id >= ACCEL_JOB_MAX) return -EINVAL;
    uint32_t f = spin_lock_irqsave(&accel_lock);
    bool pending = (jobs[job_id].state == ACCEL_JOB_QUEUED || jobs[job_id].state == ACCEL_JOB_RUNNING);
    spin_unlock_irqrestore(&accel_lock, f);
    if (pending) {
        int w = comp_wait_timeout(&jobs[job_id].done, timeout_us);
        if (w < 0) return w;
    }
    f = spin_lock_irqsave(&accel_lock);
    int r = jobs[job_id].result;
    if (result_out) *result_out = r;
    if (jobs[job_id].state != ACCEL_JOB_FREE)
        hist_record_locked(job_id, jobs[job_id].seq, jobs[job_id].state, r);
    jobs[job_id].state = ACCEL_JOB_FREE;
    spin_unlock_irqrestore(&accel_lock, f);
    return 0;
}

int accel_cancel(int job_id)
{
    if (job_id < 0 || job_id >= ACCEL_JOB_MAX) return -EINVAL;
    void *unpin_ctx = NULL;
    uint32_t wake = 0;
    uint32_t f = spin_lock_irqsave(&accel_lock);
    if (jobs[job_id].state == ACCEL_JOB_QUEUED) {
        stats[jobs[job_id].id].canceled++;
        if (jobs[job_id].ctx_pinned) {
            unpin_ctx = jobs[job_id].ctx;
            jobs[job_id].ctx_pinned = 0u;
        }
        jobs[job_id].state = ACCEL_JOB_RUNNING;
        jobs[job_id].cancel_requested = true;
        spin_unlock_irqrestore(&accel_lock, f);
#ifndef HOST_TEST
        if (unpin_ctx) (void)mm_unpin_dma(unpin_ctx);
#else
        (void)unpin_ctx;
#endif
        f = spin_lock_irqsave(&accel_lock);
        wake = accel_finish_slot_locked(job_id, ACCEL_JOB_CANCELED, -ECANCELED);
        spin_unlock_irqrestore(&accel_lock, f);
        if (wake) accel_kick_engines(wake);
        return 0;
    }
    if (jobs[job_id].state == ACCEL_JOB_RUNNING) {
        /* Keep the slot running until the callback has exited and unpinned its context. */
        if (!jobs[job_id].cancel_requested) {
            stats[jobs[job_id].id].canceled++;
            jobs[job_id].cancel_requested = true;
        }
        spin_unlock_irqrestore(&accel_lock, f);
        return 0;
    }
    spin_unlock_irqrestore(&accel_lock, f);
    return -ENOENT;
}

void accel_get_stats(enum dyad_accel_id id, struct accel_stats *out)
{
    if ((unsigned)id >= ACCEL_COUNT || !out) return;
    uint32_t f = spin_lock_irqsave(&accel_lock);
    *out = stats[id];
    spin_unlock_irqrestore(&accel_lock, f);
}

XIP_TEXT int accel_format(char *buf, size_t n)
{
    int w = 0;
    for (int i = 0; i < ACCEL_COUNT && (size_t)w < n - 1; i++) {
        const struct accel_stats *s = &stats[i];
        int m = snprintf(buf + w, n - (size_t)w,
            "%-5s busy=%u res=%u sub=%u ok=%u fail=%u can=%u sw=%u dlm=%u busy_us=%u thr=%u\n",
            accel_names[i], (unsigned)s->busy_count, (unsigned)s->reserved,
            (unsigned)s->submitted, (unsigned)s->completed, (unsigned)s->failed,
            (unsigned)s->canceled, (unsigned)s->sw_fallbacks,
            (unsigned)s->deadline_misses, (unsigned)s->busy_us, (unsigned)hw_thresh[i]);
        if (m > 0) w += (size_t)m >= n - (size_t)w ? (int)(n - (size_t)w) - 1 : m;
    }
    return w;
}

static uint32_t accel_quota_kbps[ACCEL_COUNT];
static int64_t  accel_tokens_bytes[ACCEL_COUNT];
static ktime_t  accel_quota_last_us[ACCEL_COUNT];
static uint64_t accel_energy_uj[ACCEL_COUNT];

static void accel_quota_refill_locked(enum dyad_accel_id id, ktime_t now)
{
    uint32_t kbps = accel_quota_kbps[id];
    int64_t cap = (int64_t)kbps * 128; /* cast before multiply prevents uint32 overflow */
    ktime_t last = accel_quota_last_us[id];
    if (last == 0 || now < last) {
        accel_quota_last_us[id] = now;
        accel_tokens_bytes[id] = cap;
        return;
    }
    ktime_t dt = now - last;
    if (dt > 0) {
        int64_t add = ((int64_t)kbps * 125 * (int64_t)dt) / 1000000;
        if (add > 0) {
            accel_tokens_bytes[id] += add;
            if (accel_tokens_bytes[id] > cap) accel_tokens_bytes[id] = cap;
            accel_quota_last_us[id] = now;
        }
    }
}

static bool accel_quota_check_locked(enum dyad_accel_id id, size_t bytes, ktime_t now, bool has_rt_dl)
{
    uint32_t kbps = accel_quota_kbps[id];
    if (kbps == 0u || has_rt_dl) return true;
    accel_quota_refill_locked(id, now);
    int64_t cap = (int64_t)kbps * 128;
    int64_t need = (int64_t)(bytes ? bytes : 1u);
    /* Oversized payload (> bucket cap): wait until bucket is full, then admit via token debt */
    if (need > cap) need = cap;
    return accel_tokens_bytes[id] >= need;
}

static void accel_quota_consume_locked(enum dyad_accel_id id, size_t bytes, bool has_rt_dl)
{
    uint32_t kbps = accel_quota_kbps[id];
    if (kbps == 0u || has_rt_dl) return;
    int64_t need = (int64_t)(bytes ? bytes : 1u);
    accel_tokens_bytes[id] -= need;
    /* Cap maximum debt to avoid unbounded starvation on huge requests */
    int64_t min_bal = -(int64_t)kbps * 512;
    if (accel_tokens_bytes[id] < min_bal) accel_tokens_bytes[id] = min_bal;
}

void accel_set_quota_kbps(enum dyad_accel_id id, uint32_t kbps)
{
    if ((unsigned)id >= ACCEL_COUNT) return;
    uint32_t f = spin_lock_irqsave(&accel_lock);
    accel_quota_kbps[id] = kbps;
    accel_tokens_bytes[id] = (int64_t)kbps * 128;
    accel_quota_last_us[id] = ktime_get_us();
    spin_unlock_irqrestore(&accel_lock, f);
}

uint32_t accel_get_quota_kbps(enum dyad_accel_id id)
{
    return ((unsigned)id < ACCEL_COUNT) ? accel_quota_kbps[id] : 0u;
}

uint64_t accel_get_energy_uj(enum dyad_accel_id id)
{
    if ((unsigned)id >= ACCEL_COUNT) return 0u;
    /* Estimated energy model: mW per active engine * busy_us / 1000 = uJ */
    static const uint32_t mw_tbl[ACCEL_COUNT] = { 45, 38, 60, 40, 50, 20, 35, 30 };
    uint64_t bus_us = stats[id].busy_us;
    return accel_energy_uj[id] + (bus_us * mw_tbl[id]) / 1000ull;
}

int accel_pipeline_cancel(const int *job_ids, int count)
{
    if (!job_ids || count <= 0) return -EINVAL;
    int canceled = 0;
    for (int i = count - 1; i >= 0; i--) {
        if (job_ids[i] >= 0 && accel_cancel(job_ids[i]) == 0) canceled++;
    }
    return canceled;
}

int accel_pipeline_submit(const struct accel_stage *stages, int count, int *last_job_out)
{
    if (!stages || count <= 0 || count > ACCEL_JOB_MAX) return -EINVAL;
    for (int i = 0; i < count; i++) {
        if ((unsigned)stages[i].id >= ACCEL_COUNT || !stages[i].fn) return -EINVAL;
    }
#ifndef HOST_TEST
    struct proc *p = proc_current();
    if (p) {
        for (int i = 0; i < count; i++) {
            if (!rgroup_check_accel(p->rgroup_id, (uint32_t)stages[i].id)) return -EPERM;
        }
    }
#endif
    /* Truly atomic multi-stage reservation + dependency wiring + commit under accel_lock */
    int slots[ACCEL_JOB_MAX];
    uint32_t wake_mask = 0u;
    uint32_t f = spin_lock_irqsave(&accel_lock);
    int found = 0;
    for (int i = 0; i < ACCEL_JOB_MAX && found < count; i++) {
        if (jobs[i].state == ACCEL_JOB_FREE) slots[found++] = i;
    }
    if (found < count) {
        spin_unlock_irqrestore(&accel_lock, f);
        return -ENOSPC;
    }
    for (int i = 0; i < count; i++) {
        int slot = slots[i];
        jobs[slot].state = ACCEL_JOB_STAGED;
        jobs[slot].id = stages[i].id;
        jobs[slot].prio = stages[i].prio;
        jobs[slot].dep_policy = ACCEL_DEP_REQUIRE_OK;
        jobs[slot].allow_sw = stages[i].allow_sw ? 1u : 0u;
        jobs[slot].ctx_pinned = 0u;
        jobs[slot].dep_job_id = (i > 0) ? (int8_t)slots[i - 1] : -1;
        jobs[slot].dep2_job_id = -1;
        jobs[slot].dl_missed = 0u;
        jobs[slot].cancel_requested = false;
        jobs[slot].dep_seq = 0u;
        jobs[slot].dep2_seq = 0u;
        jobs[slot].deadline_us = 0;
        jobs[slot].payload_bytes = stages[i].payload_bytes;
        jobs[slot].fn = stages[i].fn;
        jobs[slot].ctx = stages[i].ctx;
        jobs[slot].result = 0;
        jobs[slot].seq = job_seq++;
        if (job_seq == 0u) job_seq = 1u;
        if (i > 0) jobs[slot].dep_seq = jobs[slots[i - 1]].seq;
        comp_reinit(&jobs[slot].done);
    }
    /* Commit all staged jobs together before releasing lock and waking engines */
    for (int i = 0; i < count; i++) {
        int slot = slots[i];
        jobs[slot].state = ACCEL_JOB_QUEUED;
        stats[stages[i].id].submitted++;
        if (!engine_worker_pending[stages[i].id]) {
            engine_worker_pending[stages[i].id] = true;
            wake_mask |= BIT((uint32_t)stages[i].id);
        }
    }
    int last_id = slots[count - 1];
    spin_unlock_irqrestore(&accel_lock, f);
    if (wake_mask) accel_kick_engines(wake_mask);
    if (last_job_out) *last_job_out = last_id;
    return count;
}

#ifndef HOST_TEST
#include <dyad/dev.h>
#include <dyad/simd.h>
#include <uapi/dyad/ioctl.h>

static int accel_dev_ioctl(void *priv, struct vfs_file *f, uint32_t cmd, void *arg)
{
    (void)priv; (void)f;
    if (!arg) return -EINVAL;
    extern uint8_t thermal_accel_duty_pct(void);
    extern bool thermal_throttled(void);
    switch (cmd) {
    case DYAD_ACCEL_STATS: {
        struct dyad_accel_stat_u *s = arg;
        s->thermal_duty_pct = thermal_accel_duty_pct();
        s->throttled = thermal_throttled() ? 1u : 0u;
        uint32_t q = 0u, d = 0u;
        uint32_t fl = spin_lock_irqsave(&accel_lock);
        for (int i = 0; i < ACCEL_JOB_MAX; i++)
            if (jobs[i].state == ACCEL_JOB_QUEUED) q++;
        for (int i = 0; i < ACCEL_COUNT; i++)
            d += stats[i].completed;
        spin_unlock_irqrestore(&accel_lock, fl);
        s->jobs_queued = q;
        s->jobs_done = d;
        return 0;
    }
    case DYAD_ACCEL_VEC_ADD: {
        struct dyad_accel_vec_i16 *v = arg;
        if (v->count == 0u || v->count > 32u) return -EINVAL;
        enum simd_num_mode md = v->mode ? SIMD_MODE_SAT : SIMD_MODE_WRAP;
        simd_add_mode_i16(v->a, v->b, v->out, v->count, md);
        return 0;
    }
    case DYAD_ACCEL_VEC_DOT: {
        struct dyad_accel_vec_i16 *v = arg;
        if (v->count == 0u || v->count > 32u) return -EINVAL;
        v->dot_result = simd_dot_i16_wide(v->a, v->b, v->count);
        return 0;
    }
    case DYAD_ACCEL_PAR_GEMM: {
        extern void par_gemm_i16_simd(const int16_t *a, const int16_t *b, int32_t *c,
                                      uint32_t m, uint32_t n, uint32_t k);
        struct dyad_accel_gemm_i16 *g = arg;
        if (!g->m || !g->n || !g->k || g->m > 4u || g->n > 4u || g->k > 4u) return -EINVAL;
        if ((uint32_t)g->m * g->k > 16u || (uint32_t)g->k * g->n > 16u || (uint32_t)g->m * g->n > 16u) return -EINVAL;
        par_gemm_i16_simd(g->a, g->b, g->c, g->m, g->n, g->k);
        return 0;
    }
    case DYAD_ACCEL_EXT: {
        extern int compute_select_backend(const void *j, const void *cal, int *out);
        extern int compute_batch_validate(const void *jobs, uint32_t count, size_t avail, size_t *need);
        extern void compute_cal_update(void *cal, uint32_t sz, uint32_t c, uint32_t p, uint32_t d);
        extern int compute_graph_critical_path(const void *jobs, const uint32_t *est, uint32_t count, uint8_t *ord);
        extern void par_gemm_f32(const float *a, const float *b, float *c, uint32_t m, uint32_t n, uint32_t k);
        extern void par_memcpy_auto(void *dst, const void *src, size_t len);
        extern int par_audio_mix_i16(int16_t *dst, const int16_t *src, uint32_t samples);
        extern void par_image_gray_rgb565(const uint16_t *rgb, uint8_t *gray, uint32_t pixels);
        struct dyad_accel_ext_req *e = arg;
        struct { uint32_t op, ib, ob, len, stride, scr; uint8_t be, fl, prio, rp; int8_t dep; uint8_t rsv[3]; } job;
        static struct { uint32_t sx, dx, lc, lp, ld; } cal = { 64u, 256u, 0u, 0u, 0u };
        memset(&job, 0, sizeof(job));
        job.len = e->len; job.fl = (uint8_t)e->flags; job.dep = -1;
        switch (e->op) {
        case 0u: {
            int be = 0;
            uint32_t af = spin_lock_irqsave(&accel_lock);
            e->rc = compute_select_backend(&job, &cal, &be);
            spin_unlock_irqrestore(&accel_lock, af);
            e->out0 = (uint32_t)be;
            return e->rc;
        }
        case 1u: {
            uint32_t af = spin_lock_irqsave(&accel_lock);
            compute_cal_update(&cal, e->len, e->flags, e->flags / 2u, e->flags / 3u);
            e->out0 = cal.sx; e->out1 = cal.dx;
            spin_unlock_irqrestore(&accel_lock, af);
            return 0;
        }
        case 2u: {
            size_t need = 0;
            e->rc = compute_batch_validate(&job, 1u, 4096u, &need);
            e->out0 = (uint32_t)need;
            return e->rc;
        }
        case 3u: {
            uint32_t est = e->len ? e->len : 10u; uint8_t ord = 0;
            e->rc = compute_graph_critical_path(&job, &est, 1u, &ord);
            e->out0 = ord;
            return e->rc;
        }
        case 4u: {
            float a[4] = {1,0,0,1}, b[4] = {1,2,3,4}, c[4] = {0};
            par_gemm_f32(a, b, c, 2u, 2u, 2u);
            e->rc = 0;
            e->out0 = (uint32_t)c[0];
            return 0;
        }
        case 5u: {
            int16_t a[4] = {100,200,300,400}, b[4] = {50,50,50,50};
            e->rc = par_audio_mix_i16(a, b, 4u);
            e->out0 = (uint32_t)(uint16_t)a[0];
            return e->rc;
        }
        case 6u: {
            uint16_t src[4] = {0xffffu, 0x0000u, 0xf800u, 0x07e0u}; uint8_t dst[4] = {0};
            par_image_gray_rgb565(src, dst, 4u);
            e->rc = 0;
            e->out0 = dst[0];
            return 0;
        }
        case 7u: {
            uint8_t s1[16] = {0x5a}, s2[16] = {0};
            par_memcpy_auto(s2, s1, sizeof(s1));
            e->rc = 0;
            e->out0 = s2[0];
            return 0;
        }
        default:
            return -EINVAL;
        }
    }
    default:
        return -ENOTTY;
    }
}

static const struct dev_ops accel_dev_ops = { .ioctl = accel_dev_ioctl };

static int accel_dev_init(void)
{
    return dev_register("accel", &accel_dev_ops, NULL, DEV_F_LOCAL_ONLY);
}
driver_initcall(accel_dev_init);
#endif

