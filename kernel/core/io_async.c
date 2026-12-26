/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Unified async I/O SQ/CQ ring: atomic IO_SQ_COMPLETING reservation (zero CQ race/drops),
 * 24-bit generation IDs, separate timer vs timeout deadlines, DMA buffer pinning, strict
 * dependency history, per-PID cancel/completion ownership, auto workqueue worker,
 * event multiplexer, and inflight-safe hardware event router. */
#include <dyad/kernel.h>
#include <dyad/io_async.h>
#include <dyad/block.h>
#include <dyad/mm.h>
#include <dyad/sync.h>
#include <dyad/time.h>
#include <dyad/cap_io_dma.h>
#ifndef HOST_TEST
#include <dyad/irq.h>
#include <dyad/sched.h>
extern int gdma_memcpy(void *dst, const void *src, size_t n);
#endif

#define IO_SQ_MAX    12
#define IO_CQ_MAX    16
#define IO_HIST_MAX  16
#define EVMUX_MAX    4
#define EVMUX_ITEMS  8
#define HWEV_MAX     12

#define IO_SQ_FREE       0u
#define IO_SQ_QUEUED     1u
#define IO_SQ_RUNNING    2u
#define IO_SQ_CANCELED   3u
#define IO_SQ_COMPLETING 4u /* holds CQ reservation across unpin until CQE is pushed */

struct io_req_slot {
    struct dyad_io_sqe sqe;
    uint32_t gen;
    uint32_t media_generation;
    uint8_t  state;
    uint8_t  src_pinned;
    uint8_t  dst_pinned;
};

struct io_dep_hist_ent {
    dyad_req_id_t id;
    int      result;
    uint8_t  valid;
};

struct evmux_entry {
    uint32_t tag;
    uint32_t interest;
    uint32_t ready;
    uint8_t  used;
};

struct evmux_inst {
    uint8_t used;
    struct evmux_entry items[EVMUX_ITEMS];
};

struct hwev_sub {
    uint32_t src_id;
    uint32_t gen;
    int16_t  owner_pid;
    uint8_t  used;
    uint8_t  draining;
    uint16_t inflight;
    uint16_t _pad;
    hwev_cb_t cb;
    void *arg;
};

static struct io_req_slot g_sq[IO_SQ_MAX];
static struct dyad_io_cqe g_cq[IO_CQ_MAX];
static uint8_t g_cq_valid[IO_CQ_MAX];
static uint8_t g_cq_count = 0;
static uint32_t g_cq_drops = 0;
static struct io_dep_hist_ent g_hist[IO_HIST_MAX];
static uint8_t g_hist_head = 0;
static uint32_t g_req_gen = 1;
static struct evmux_inst g_mux[EVMUX_MAX];
static struct hwev_sub g_hwev[HWEV_MAX];
static int8_t   g_hwev_cur_sub[CONFIG_MAX_CORES];
static uint32_t g_hwev_cur_gen[CONFIG_MAX_CORES];
static uint32_t g_hwev_gen = 1u;
static uint32_t g_hwev_seq = 0;
static uint32_t g_hwev_overflow = 0;
static spinlock_t g_io_lock = SPINLOCK_INIT;
#ifndef HOST_TEST
static struct work_item g_io_work;
static struct wait_queue g_io_wq;
#endif

static inline dyad_req_id_t req_id_pack(int slot, uint32_t gen)
{
    return ((gen & 0xffffffu) << 8) | ((uint32_t)slot & 0xffu);
}

#ifndef HOST_TEST
static void io_async_worker_cb(void *arg)
{
    (void)arg;
    for (int i = 0; i < 4; i++) {
        if (io_async_step() <= 0) break;
    }
    if (io_async_pending() > 0u)
        (void)work_submit(&g_io_work, io_async_worker_cb, NULL);
}

static void io_schedule_worker(void)
{
    (void)work_submit(&g_io_work, io_async_worker_cb, NULL);
}
#endif

void io_async_init(void)
{
    memset(g_sq, 0, sizeof(g_sq));
    memset(g_cq, 0, sizeof(g_cq));
    memset(g_cq_valid, 0, sizeof(g_cq_valid));
    memset(g_hist, 0, sizeof(g_hist));
    memset(g_mux, 0, sizeof(g_mux));
    memset(g_hwev, 0, sizeof(g_hwev));
    for (int c = 0; c < CONFIG_MAX_CORES; c++) { g_hwev_cur_sub[c] = -1; g_hwev_cur_gen[c] = 0u; }
    g_hwev_gen = 1u;
    g_cq_count = 0;
    g_cq_drops = 0;
    g_hist_head = 0;
    g_req_gen = 1;
    g_hwev_seq = 0;
    g_hwev_overflow = 0;
#ifndef HOST_TEST
    memset(&g_io_work, 0, sizeof(g_io_work));
    wq_init(&g_io_wq);
#endif
}

static void hist_record_locked(dyad_req_id_t id, int res)
{
    g_hist[g_hist_head].id = id;
    g_hist[g_hist_head].result = res;
    g_hist[g_hist_head].valid = 1u;
    g_hist_head = (uint8_t)((g_hist_head + 1u) % IO_HIST_MAX);
}

static int cq_push_locked(dyad_req_id_t id, int16_t owner_pid, int res, bool canceled, bool timed_out)
{
    hist_record_locked(id, res);
    for (int i = 0; i < IO_CQ_MAX; i++) {
        if (!g_cq_valid[i]) {
            g_cq[i].req_id = id;
            g_cq[i].result = res;
            g_cq[i].owner_pid = owner_pid;
            g_cq[i].canceled = canceled ? 1u : 0u;
            g_cq[i].timed_out = timed_out ? 1u : 0u;
            g_cq_valid[i] = 1u;
            g_cq_count++;
            return 0;
        }
    }
    g_cq_drops++;
    return -ENOSPC;
}

static void unpin_req_bufs(bool src_pin, const void *src, bool dst_pin, void *dst)
{
#ifndef HOST_TEST
    if (src_pin && src) (void)mm_unpin_dma((void *)(uintptr_t)src);
    if (dst_pin && dst) (void)mm_unpin_dma(dst);
#else
    (void)src_pin; (void)src; (void)dst_pin; (void)dst;
#endif
}

static void finish_slot_after_unpin(int slot, dyad_req_id_t rid, int16_t owner_pid,
                                    bool sp, const void *src, bool dp, void *dst,
                                    int res, bool canceled, bool timed_out)
{
    /* Slot remains in IO_SQ_COMPLETING so its CQ capacity stays reserved across unpin */
    unpin_req_bufs(sp, src, dp, dst);
    uint32_t f = spin_lock_irqsave(&g_io_lock);
    int pr = cq_push_locked(rid, owner_pid, res, canceled, timed_out);
#ifndef HOST_TEST
    if (pr < 0) klog_err("io_async", "CQ reservation invariant violated (drops=%u)", (unsigned)g_cq_drops);
#else
    (void)pr;
#endif
    g_sq[slot].state = IO_SQ_FREE;
    g_sq[slot].src_pinned = g_sq[slot].dst_pinned = 0u;
    spin_unlock_irqrestore(&g_io_lock, f);
#ifndef HOST_TEST
    wq_wake_all(&g_io_wq);
#endif
}

static bool has_cycle_locked(dyad_req_id_t start, dyad_req_id_t dep)
{
    dyad_req_id_t cur = dep;
    for (int depth = 0; depth < IO_SQ_MAX && cur != 0; depth++) {
        if (cur == start) return true;
        int s = (int)(cur & 0xffu);
        uint32_t g = (cur >> 8) & 0xffffffu;
        if (s < 0 || s >= IO_SQ_MAX || g_sq[s].state == IO_SQ_FREE || (g_sq[s].gen & 0xffffffu) != g)
            return false;
        cur = g_sq[s].sqe.dep_id;
    }
    return false;
}

int io_async_submit(const struct dyad_io_sqe *sqe, dyad_req_id_t *id_out)
{
    if (!sqe) return -EINVAL;
    if (sqe->op == DYAD_IO_CUSTOM && sqe->owner_pid > 0) return -EPERM;
    if (sqe->len > 0) {
        if (sqe->src && (uintptr_t)sqe->src + sqe->len < (uintptr_t)sqe->src) return -EFAULT;
        if (sqe->dst && (uintptr_t)sqe->dst + sqe->len < (uintptr_t)sqe->dst) return -EFAULT;
    }

    uint32_t media_generation = 0;
    if (sqe->op == DYAD_IO_BLK_RD || sqe->op == DYAD_IO_BLK_WR) {
        if (!sqe->count || !(sqe->op == DYAD_IO_BLK_RD ? sqe->dst : sqe->src))
            return -EINVAL;
        uint32_t block_size, blocks;
        int rc = blk_media_info(sqe->dev_id, &block_size, &blocks, &media_generation);
        if (rc < 0) return rc;
        if (sqe->lba >= blocks || sqe->count > blocks - sqe->lba) return -ERANGE;
        if ((uint64_t)sqe->count * block_size > sqe->len) return -EINVAL;
    }

    bool pin_src = false, pin_dst = false;
#ifndef HOST_TEST
    if ((sqe->op == DYAD_IO_MEMCPY || sqe->op == DYAD_IO_GDMA_MEMCPY || sqe->op == DYAD_IO_BLK_WR) &&
        sqe->src && sqe->len > 0) {
        if (mm_pin_dma((void *)(uintptr_t)sqe->src, sqe->len) < 0) return -ENOMEM;
        pin_src = true;
    }
    if ((sqe->op == DYAD_IO_MEMCPY || sqe->op == DYAD_IO_GDMA_MEMCPY || sqe->op == DYAD_IO_BLK_RD) &&
        sqe->dst && sqe->len > 0) {
        if (mm_pin_dma(sqe->dst, sqe->len) < 0) {
            unpin_req_bufs(pin_src, sqe->src, false, NULL);
            return -ENOMEM;
        }
        pin_dst = true;
    }
#endif

    uint32_t f = spin_lock_irqsave(&g_io_lock);
    uint32_t active_sq = 0;
    int slot = -1;
    for (int i = 0; i < IO_SQ_MAX; i++) {
        if (g_sq[i].state != IO_SQ_FREE) active_sq++;
        else if (slot < 0) slot = i;
    }
    if (slot < 0 || (uint32_t)g_cq_count + active_sq >= IO_CQ_MAX) {
        spin_unlock_irqrestore(&g_io_lock, f);
        unpin_req_bufs(pin_src, sqe->src, pin_dst, sqe->dst);
        return -ENOSPC;
    }
    uint32_t g = g_req_gen++;
    if ((g_req_gen & 0xffffffu) == 0) g_req_gen = 1;
    dyad_req_id_t rid = req_id_pack(slot, g);
    if (sqe->dep_id != 0 && has_cycle_locked(rid, sqe->dep_id)) {
        spin_unlock_irqrestore(&g_io_lock, f);
        unpin_req_bufs(pin_src, sqe->src, pin_dst, sqe->dst);
        return -EDEADLK;
    }
    g_sq[slot].sqe = *sqe;
    g_sq[slot].gen = g;
    g_sq[slot].media_generation = media_generation;
    g_sq[slot].state = IO_SQ_QUEUED;
    g_sq[slot].src_pinned = pin_src ? 1u : 0u;
    g_sq[slot].dst_pinned = pin_dst ? 1u : 0u;
    if (id_out) *id_out = rid;
    spin_unlock_irqrestore(&g_io_lock, f);

#ifndef HOST_TEST
    io_schedule_worker();
#endif
    return 0;
}

int io_async_cancel_pid(int pid, dyad_req_id_t id)
{
    int slot = (int)(id & 0xffu);
    uint32_t gen = (id >> 8) & 0xffffffu;
    if (gen == 0 || slot < 0 || slot >= IO_SQ_MAX) return -EINVAL;
    uint32_t f = spin_lock_irqsave(&g_io_lock);
    if (g_sq[slot].state == IO_SQ_FREE || g_sq[slot].state == IO_SQ_COMPLETING ||
        (g_sq[slot].gen & 0xffffffu) != gen) {
        spin_unlock_irqrestore(&g_io_lock, f);
        return -ENOENT;
    }
    if (pid > 0 && g_sq[slot].sqe.owner_pid != pid) {
        spin_unlock_irqrestore(&g_io_lock, f);
        return -EPERM;
    }
    if (g_sq[slot].state == IO_SQ_QUEUED) {
        int16_t owner = g_sq[slot].sqe.owner_pid;
        bool sp = g_sq[slot].src_pinned != 0;
        bool dp = g_sq[slot].dst_pinned != 0;
        const void *src = g_sq[slot].sqe.src;
        void *dst = g_sq[slot].sqe.dst;
        /* Keep slot reserved in IO_SQ_COMPLETING until CQE is pushed */
        g_sq[slot].state = IO_SQ_COMPLETING;
        spin_unlock_irqrestore(&g_io_lock, f);
        finish_slot_after_unpin(slot, id, owner, sp, src, dp, dst, -ECANCELED, true, false);
        return 0;
    }
    g_sq[slot].state = IO_SQ_CANCELED;
    spin_unlock_irqrestore(&g_io_lock, f);
    return 0;
}

int io_async_cancel(dyad_req_id_t id) { return io_async_cancel_pid(0, id); }

static int dep_check_locked(dyad_req_id_t dep, uint8_t flags)
{
    if (dep == 0) return 1;
    int s = (int)(dep & 0xffu);
    uint32_t g = (dep >> 8) & 0xffffffu;
    if (g == 0 || s < 0 || s >= IO_SQ_MAX) return -ENOENT;
    if (g_sq[s].state != IO_SQ_FREE && (g_sq[s].gen & 0xffffffu) == g) return 0;
    for (int i = 0; i < IO_HIST_MAX; i++) {
        if (g_hist[i].valid && g_hist[i].id == dep) {
            if (g_hist[i].result < 0 && !(flags & DYAD_IO_F_DEP_ANY))
                return g_hist[i].result;
            return 1;
        }
    }
    return (flags & DYAD_IO_F_DEP_ANY) ? 1 : -ENOENT;
}

int io_async_step(void)
{
    ktime_t now = ktime_get_us();
    int pick = -1;
    bool sp = false, dp = false;
    struct dyad_io_sqe sqe;
    dyad_req_id_t rid = 0;
    uint32_t media_generation = 0;
    int fail_res = 0;
    bool fail_timeout = false;

    uint32_t f = spin_lock_irqsave(&g_io_lock);
    for (int i = 0; i < IO_SQ_MAX; i++) {
        if (g_sq[i].state != IO_SQ_QUEUED) continue;
        if (g_sq[i].sqe.deadline_us > 0 && now > g_sq[i].sqe.deadline_us) {
            pick = i;
            fail_res = -ETIMEDOUT;
            fail_timeout = true;
            break;
        }
        if (g_sq[i].sqe.op == DYAD_IO_TIMER && g_sq[i].sqe.timer_at_us > now)
            continue;
        int dc = dep_check_locked(g_sq[i].sqe.dep_id, g_sq[i].sqe.flags);
        if (dc < 0) {
            pick = i;
            fail_res = dc;
            break;
        }
        if (dc == 0) continue;
        if (pick < 0 || g_sq[i].sqe.prio > g_sq[pick].sqe.prio ||
            (g_sq[i].sqe.prio == g_sq[pick].sqe.prio && g_sq[i].gen < g_sq[pick].gen)) {
            pick = i;
        }
    }
    if (pick < 0) {
        spin_unlock_irqrestore(&g_io_lock, f);
        return 0;
    }
    sqe = g_sq[pick].sqe;
    media_generation = g_sq[pick].media_generation;
    rid = req_id_pack(pick, g_sq[pick].gen);
    sp = g_sq[pick].src_pinned != 0;
    dp = g_sq[pick].dst_pinned != 0;
    if (fail_res < 0) {
        g_sq[pick].state = IO_SQ_COMPLETING;
        spin_unlock_irqrestore(&g_io_lock, f);
        finish_slot_after_unpin(pick, rid, sqe.owner_pid, sp, sqe.src, dp, sqe.dst,
                                fail_res, false, fail_timeout);
        return 1;
    }
    g_sq[pick].state = IO_SQ_RUNNING;
    spin_unlock_irqrestore(&g_io_lock, f);

    int res = 0;
    switch (sqe.op) {
    case DYAD_IO_NOP:
        res = 0;
        break;
    case DYAD_IO_MEMCPY:
    case DYAD_IO_GDMA_MEMCPY:
        if (!sqe.dst || !sqe.src) res = -EINVAL;
        else {
#ifndef HOST_TEST
            if (sqe.op == DYAD_IO_GDMA_MEMCPY ||
                (sqe.len >= 512u && (((uintptr_t)sqe.dst | (uintptr_t)sqe.src) & 3u) == 0)) {
                res = (gdma_memcpy(sqe.dst, sqe.src, sqe.len) == 0) ? (int)sqe.len : -EIO;
                break;
            }
#endif
            memcpy(sqe.dst, sqe.src, sqe.len);
            res = (int)sqe.len;
        }
        break;
    case DYAD_IO_BLK_RD:
        res = blk_read_generation(sqe.dev_id, media_generation, sqe.lba, sqe.count, sqe.dst);
        break;
    case DYAD_IO_BLK_WR:
        res = blk_write_generation(sqe.dev_id, media_generation, sqe.lba, sqe.count, sqe.src);
        break;
    case DYAD_IO_CUSTOM:
        res = sqe.fn ? sqe.fn(sqe.ctx) : -EINVAL;
        break;
    case DYAD_IO_TIMER:
        res = 0;
        break;
    case DYAD_IO_ACCEL:
        if (!sqe.accel_fn) { res = -EINVAL; break; }
#ifndef HOST_TEST
        {
            extern int accel_submit_ex(int id, uint8_t prio, size_t payload_bytes,
                                       int (*fn)(void *, bool), void *ctx,
                                       bool allow_sw_fallback, int dep_job_id, ktime_t deadline_us);
            extern int accel_wait(int job_id, ktime_t timeout_us, int *result_out);
            extern int accel_cancel(int job_id);
            ktime_t wait_us = 50000;
            if (sqe.deadline_us > 0) {
                ktime_t now_us = ktime_get_us();
                wait_us = (sqe.deadline_us > now_us) ? (sqe.deadline_us - now_us) : 1000;
                if (wait_us > 200000) wait_us = 200000;
            }
            int jid = accel_submit_ex((int)sqe.dev_id, sqe.prio, sqe.len,
                                      sqe.accel_fn, sqe.ctx, !sqe.hw_only,
                                      -1, sqe.deadline_us);
            if (jid < 0) { res = jid; break; }
            int ares = 0;
            int wr = accel_wait(jid, wait_us, &ares);
            if (wr == -ETIMEDOUT) {
                /* Attempt definitive cancellation and wait for exit before dropping caller context */
                (void)accel_cancel(jid);
                (void)accel_wait(jid, 0, &ares);
            }
            res = (wr < 0) ? wr : ares;
        }
#else
        res = sqe.accel_fn(sqe.ctx, !sqe.hw_only);
#endif
        break;
    default:
        res = -EOPNOTSUPP;
        break;
    }

    ktime_t done_at = ktime_get_us();
    f = spin_lock_irqsave(&g_io_lock);
    bool was_canceled = (g_sq[pick].state == IO_SQ_CANCELED);
    bool ran_timeout = (!was_canceled && sqe.deadline_us > 0 && done_at > sqe.deadline_us);
    g_sq[pick].state = IO_SQ_COMPLETING;
    spin_unlock_irqrestore(&g_io_lock, f);
    finish_slot_after_unpin(pick, rid, sqe.owner_pid, sp, sqe.src, dp, sqe.dst,
                            was_canceled ? -ECANCELED : (ran_timeout ? -ETIMEDOUT : res),
                            was_canceled, ran_timeout);
    return 1;
}

void io_async_tick(void)
{
    if (io_async_pending() > 0u) {
#ifndef HOST_TEST
        io_schedule_worker();
#else
        (void)io_async_step();
#endif
    }
}

int io_async_poll_cq_pid(int pid, struct dyad_io_cqe *out)
{
    if (!out) return -EINVAL;
    uint32_t f = spin_lock_irqsave(&g_io_lock);
    for (int i = 0; i < IO_CQ_MAX; i++) {
        if (!g_cq_valid[i]) continue;
        if (pid >= 0 && g_cq[i].owner_pid != pid) continue;
        *out = g_cq[i];
        g_cq_valid[i] = 0u;
        if (g_cq_count > 0u) g_cq_count--;
        spin_unlock_irqrestore(&g_io_lock, f);
        return 1;
    }
    spin_unlock_irqrestore(&g_io_lock, f);
    return 0;
}

int io_async_poll_cq(struct dyad_io_cqe *out) { return io_async_poll_cq_pid(-1, out); }

int io_async_wait(dyad_req_id_t id, struct dyad_io_cqe *out, uint32_t timeout_us)
{
    ktime_t deadline = ktime_get_us() + (ktime_t)timeout_us;
    for (;;) {
        uint32_t f = spin_lock_irqsave(&g_io_lock);
        for (int i = 0; i < IO_CQ_MAX; i++) {
            if (g_cq_valid[i] && g_cq[i].req_id == id) {
                if (out) *out = g_cq[i];
                g_cq_valid[i] = 0u;
                if (g_cq_count > 0u) g_cq_count--;
                spin_unlock_irqrestore(&g_io_lock, f);
                return 0;
            }
        }
        spin_unlock_irqrestore(&g_io_lock, f);
        if (timeout_us > 0 && ktime_get_us() >= deadline) return -ETIMEDOUT;
#ifndef HOST_TEST
        wq_wait_timeout(&g_io_wq, 2000u);
#else
        if (io_async_step() <= 0) return -ENOENT;
#endif
    }
}

bool io_async_try_release_pid(int pid)
{
    for (int i = 0; i < IO_SQ_MAX; i++) {
        dyad_req_id_t id = 0;
        uint32_t f = spin_lock_irqsave(&g_io_lock);
        if (g_sq[i].state != IO_SQ_FREE && g_sq[i].state != IO_SQ_COMPLETING &&
            g_sq[i].sqe.owner_pid == pid)
            id = req_id_pack(i, g_sq[i].gen);
        spin_unlock_irqrestore(&g_io_lock, f);
        if (id) (void)io_async_cancel_pid(0, id);
    }
    uint32_t f = spin_lock_irqsave(&g_io_lock);
    for (int i = 0; i < IO_SQ_MAX; i++) {
        if (g_sq[i].state != IO_SQ_FREE && g_sq[i].sqe.owner_pid == pid) {
            spin_unlock_irqrestore(&g_io_lock, f);
            return false;
        }
    }
    for (int i = 0; i < IO_CQ_MAX; i++) {
        if (g_cq_valid[i] && g_cq[i].owner_pid == pid) {
            g_cq_valid[i] = 0u;
            if (g_cq_count > 0u) g_cq_count--;
        }
    }
    spin_unlock_irqrestore(&g_io_lock, f);
    return true;
}

uint32_t io_async_pending(void)
{
    uint32_t c = 0;
    uint32_t f = spin_lock_irqsave(&g_io_lock);
    for (int i = 0; i < IO_SQ_MAX; i++) if (g_sq[i].state != IO_SQ_FREE) c++;
    spin_unlock_irqrestore(&g_io_lock, f);
    return c;
}

uint32_t io_async_cq_drops(void) { return g_cq_drops; }

/* ---- Event Multiplexer ---- */
int evmux_create(void)
{
    uint32_t f = spin_lock_irqsave(&g_io_lock);
    for (int i = 0; i < EVMUX_MAX; i++) {
        if (!g_mux[i].used) {
            memset(&g_mux[i], 0, sizeof(g_mux[i]));
            g_mux[i].used = 1;
            spin_unlock_irqrestore(&g_io_lock, f);
            return i;
        }
    }
    spin_unlock_irqrestore(&g_io_lock, f);
    return -ENOSPC;
}

int evmux_close(int mid)
{
    if (mid < 0 || mid >= EVMUX_MAX) return -EINVAL;
    uint32_t f = spin_lock_irqsave(&g_io_lock);
    g_mux[mid].used = 0;
    spin_unlock_irqrestore(&g_io_lock, f);
    return 0;
}

int evmux_ctl(int mid, uint32_t tag, uint32_t interest, bool remove)
{
    if (mid < 0 || mid >= EVMUX_MAX) return -EINVAL;
    uint32_t f = spin_lock_irqsave(&g_io_lock);
    if (!g_mux[mid].used) { spin_unlock_irqrestore(&g_io_lock, f); return -ENOENT; }
    for (int i = 0; i < EVMUX_ITEMS; i++) {
        if (g_mux[mid].items[i].used && g_mux[mid].items[i].tag == tag) {
            if (remove) g_mux[mid].items[i].used = 0;
            else g_mux[mid].items[i].interest = interest;
            spin_unlock_irqrestore(&g_io_lock, f);
            return 0;
        }
    }
    if (remove) { spin_unlock_irqrestore(&g_io_lock, f); return -ENOENT; }
    for (int i = 0; i < EVMUX_ITEMS; i++) {
        if (!g_mux[mid].items[i].used) {
            g_mux[mid].items[i].used = 1;
            g_mux[mid].items[i].tag = tag;
            g_mux[mid].items[i].interest = interest;
            g_mux[mid].items[i].ready = 0;
            spin_unlock_irqrestore(&g_io_lock, f);
            return 0;
        }
    }
    spin_unlock_irqrestore(&g_io_lock, f);
    return -ENOSPC;
}

int evmux_signal(int mid, uint32_t tag, uint32_t events)
{
    if (mid < 0 || mid >= EVMUX_MAX) return -EINVAL;
    uint32_t f = spin_lock_irqsave(&g_io_lock);
    if (!g_mux[mid].used) { spin_unlock_irqrestore(&g_io_lock, f); return -ENOENT; }
    for (int i = 0; i < EVMUX_ITEMS; i++) {
        if (g_mux[mid].items[i].used && g_mux[mid].items[i].tag == tag) {
            g_mux[mid].items[i].ready |= (events & g_mux[mid].items[i].interest);
            spin_unlock_irqrestore(&g_io_lock, f);
            return 0;
        }
    }
    spin_unlock_irqrestore(&g_io_lock, f);
    return -ENOENT;
}

int evmux_poll(int mid, struct dyad_ev_item *out, int max_out)
{
    if (mid < 0 || mid >= EVMUX_MAX || !out || max_out <= 0) return -EINVAL;
    int n = 0;
    uint32_t f = spin_lock_irqsave(&g_io_lock);
    if (!g_mux[mid].used) { spin_unlock_irqrestore(&g_io_lock, f); return -ENOENT; }
    for (int i = 0; i < EVMUX_ITEMS && n < max_out; i++) {
        if (g_mux[mid].items[i].used && g_mux[mid].items[i].ready) {
            out[n].tag = g_mux[mid].items[i].tag;
            out[n].events = g_mux[mid].items[i].ready;
            g_mux[mid].items[i].ready = 0;
            n++;
        }
    }
    spin_unlock_irqrestore(&g_io_lock, f);
    return n;
}

/* ---- Inflight-Safe Hardware Event Router ---- */
int hwev_subscribe_pid(int pid, uint32_t src_id, hwev_cb_t cb, void *arg)
{
    if (!cb) return -EINVAL;
    uint32_t f = spin_lock_irqsave(&g_io_lock);
    for (int i = 0; i < HWEV_MAX; i++) {
        if (!g_hwev[i].used && !g_hwev[i].inflight) {
            g_hwev[i].used = 1;
            g_hwev[i].draining = 0;
            g_hwev[i].inflight = 0;
            g_hwev[i].gen = g_hwev_gen++;
            if (g_hwev_gen == 0u) g_hwev_gen = 1u;
            g_hwev[i].src_id = src_id;
            g_hwev[i].owner_pid = (int16_t)pid;
            g_hwev[i].cb = cb;
            g_hwev[i].arg = arg;
            spin_unlock_irqrestore(&g_io_lock, f);
            return i;
        }
    }
    g_hwev_overflow++;
    spin_unlock_irqrestore(&g_io_lock, f);
    return -ENOSPC;
}

int hwev_subscribe(uint32_t src_id, hwev_cb_t cb, void *arg)
{
    return hwev_subscribe_pid(0, src_id, cb, arg);
}

int hwev_unsubscribe_sync(int sub_id)
{
    if (sub_id < 0 || sub_id >= HWEV_MAX) return -EINVAL;
    int c = cpu_id();
    if (c < 0 || c >= CONFIG_MAX_CORES) c = 0;
    uint32_t f = spin_lock_irqsave(&g_io_lock);
    if (!g_hwev[sub_id].used) { spin_unlock_irqrestore(&g_io_lock, f); return -ENOENT; }
    uint32_t my_gen = g_hwev[sub_id].gen;
    g_hwev[sub_id].draining = 1u;
    /* Defer ONLY if this exact subscription & generation is actively executing on this core */
    if (g_hwev_cur_sub[c] == sub_id && g_hwev_cur_gen[c] == my_gen && g_hwev[sub_id].inflight > 0u) {
        spin_unlock_irqrestore(&g_io_lock, f);
        return -EINPROGRESS;
    }
    spin_unlock_irqrestore(&g_io_lock, f);

    for (;;) {
        f = spin_lock_irqsave(&g_io_lock);
        if (!g_hwev[sub_id].used || g_hwev[sub_id].gen != my_gen) {
            spin_unlock_irqrestore(&g_io_lock, f);
            return 0;
        }
        if (g_hwev[sub_id].inflight == 0u) {
            g_hwev[sub_id].used = 0u;
            g_hwev[sub_id].draining = 0u;
            g_hwev[sub_id].cb = NULL;
            g_hwev[sub_id].arg = NULL;
            spin_unlock_irqrestore(&g_io_lock, f);
            return 0;
        }
        spin_unlock_irqrestore(&g_io_lock, f);
        arch_cpu_relax();
    }
}

int hwev_unsubscribe(int sub_id) { return hwev_unsubscribe_sync(sub_id); }

void hwev_release_pid(int pid)
{
    for (int i = 0; i < HWEV_MAX; i++) {
        uint32_t f = spin_lock_irqsave(&g_io_lock);
        bool match = g_hwev[i].used && g_hwev[i].owner_pid == pid;
        spin_unlock_irqrestore(&g_io_lock, f);
        if (match) (void)hwev_unsubscribe_sync(i);
    }
}

int hwev_emit(uint32_t src_id, uint32_t data)
{
    extern void sysev_push(uint32_t src_id, uint32_t data);
    sysev_push(src_id, data);
    int c = cpu_id();
    if (c < 0 || c >= CONFIG_MAX_CORES) c = 0;
    int ids[HWEV_MAX];
    uint32_t gens[HWEV_MAX];
    hwev_cb_t cbs[HWEV_MAX];
    void *args[HWEV_MAX];
    int n = 0;
    uint32_t f = spin_lock_irqsave(&g_io_lock);
    g_hwev_seq++;
    for (int i = 0; i < HWEV_MAX; i++) {
        if (g_hwev[i].used && !g_hwev[i].draining && g_hwev[i].src_id == src_id) {
            g_hwev[i].inflight++;
            ids[n] = i;
            gens[n] = g_hwev[i].gen;
            cbs[n] = g_hwev[i].cb;
            args[n] = g_hwev[i].arg;
            n++;
        }
    }
    spin_unlock_irqrestore(&g_io_lock, f);

    for (int i = 0; i < n; i++) {
        int8_t prev_sub = g_hwev_cur_sub[c];
        uint32_t prev_gen = g_hwev_cur_gen[c];
        g_hwev_cur_sub[c] = (int8_t)ids[i];
        g_hwev_cur_gen[c] = gens[i];
        cbs[i](src_id, data, args[i]);
        g_hwev_cur_sub[c] = prev_sub;
        g_hwev_cur_gen[c] = prev_gen;
    }

    if (n > 0) {
        f = spin_lock_irqsave(&g_io_lock);
        for (int i = 0; i < n; i++) {
            int sid = ids[i];
            if (g_hwev[sid].gen != gens[i]) continue;
            if (g_hwev[sid].inflight > 0u) g_hwev[sid].inflight--;
            if (g_hwev[sid].draining && g_hwev[sid].inflight == 0u) {
                g_hwev[sid].used = 0u;
                g_hwev[sid].draining = 0u;
                g_hwev[sid].cb = NULL;
                g_hwev[sid].arg = NULL;
            }
        }
        spin_unlock_irqrestore(&g_io_lock, f);
    }
    return n;
}

uint32_t hwev_overflow_count(void) { return g_hwev_overflow; }

#ifndef HOST_TEST
#include <dyad/dev.h>
#include <dyad/proc.h>
#include <uapi/dyad/ioctl.h>

static int ioa_dev_ioctl(void *priv, struct vfs_file *f, uint32_t cmd, void *arg)
{
    (void)priv; (void)f;
    if (!arg) return -EINVAL;
    struct proc *p = proc_current();
    int pid = p ? p->pid : 0;
    switch (cmd) {
    case DYAD_IOA_SUBMIT: {
        struct dyad_ioa_req *r = arg;
        /* Only allow NOP and TIMER from raw ioctl (other ops require kernel-validated buffers). */
        if (r->op != DYAD_IO_NOP && r->op != DYAD_IO_TIMER) return -EPERM;
        struct dyad_io_sqe sqe;
        memset(&sqe, 0, sizeof(sqe));
        sqe.op = (enum dyad_io_op)r->op;
        sqe.dev_id = (int8_t)r->dev_id;
        sqe.len = r->len;
        sqe.flags = (uint8_t)r->flags;
        sqe.owner_pid = (int16_t)pid;
        sqe.dep_id = r->dep_id;
        if (r->op == DYAD_IO_TIMER) sqe.timer_at_us = ktime_get_us() + r->timeout_us;
        else sqe.deadline_us = r->timeout_us ? (ktime_get_us() + r->timeout_us) : 0;
        dyad_req_id_t id = 0;
        int rc = io_async_submit(&sqe, &id);
        r->req_id = id;
        r->status = rc;
        return rc;
    }
    case DYAD_IOA_POLL: {
        struct dyad_ioa_req *r = arg;
        struct dyad_io_cqe cqe;
        int rc = io_async_poll_cq_pid(pid, &cqe);
        if (rc <= 0) return -EAGAIN;
        r->req_id = cqe.req_id;
        r->status = cqe.result;
        return 1;
    }
    case DYAD_IOA_CANCEL_ALL: {
        struct dyad_ioa_stats *s = arg;
        ktime_t deadline = ktime_get_us() + 50000;
        bool drained;
        do {
            drained = io_async_try_release_pid(pid);
            if (drained) break;
            sched_yield();
        } while (ktime_get_us() < deadline);
        s->cq_drops = io_async_cq_drops();
        s->hwev_overflow = hwev_overflow_count();
        s->canceled = drained;
        return drained ? 0 : -EBUSY;
    }
    case DYAD_IOA_STATS: {
        struct dyad_ioa_stats *s = arg;
        s->cq_drops = io_async_cq_drops();
        s->hwev_overflow = hwev_overflow_count();
        s->canceled = 0;
        return 0;
    }
    case DYAD_IOA_EXT: {
        struct ioa_ext_rt {
            struct dyad_aio_cqe_u cqe_buf[16];
            struct dyad_aio_ring_u ring;
            uint32_t groups[16];
            int32_t  states[16];
            uint32_t req_count;
            uint32_t done_seq;
            struct dyad_evflags evflags;
            struct dyad_count_comp ccomp;
            struct dyad_trwlock trw;
            struct dyad_irq_diag irq_diag;
            int mux_fd;
        };
        static spinlock_t g_ioa_ext_lock = SPINLOCK_INIT;
        static struct ioa_ext_rt *g_ioa_ext = NULL;
        if (!__atomic_load_n(&g_ioa_ext, __ATOMIC_ACQUIRE)) {
            struct ioa_ext_rt *rt_new = kzalloc(sizeof(*rt_new), MEM_INTERNAL);
            if (!rt_new) return -ENOMEM;
            (void)aio_ring_init(&rt_new->ring, rt_new->cqe_buf, 16u);
            evflags_init(&rt_new->evflags);
            ccomp_init(&rt_new->ccomp, 0u);
            trwlock_init(&rt_new->trw);
            rt_new->mux_fd = -1;
            uint32_t fl = spin_lock_irqsave(&g_ioa_ext_lock);
            if (!g_ioa_ext) __atomic_store_n(&g_ioa_ext, rt_new, __ATOMIC_RELEASE);
            else kfree(rt_new);
            spin_unlock_irqrestore(&g_ioa_ext_lock, fl);
        }
        struct dyad_ioa_ext_req *e = arg;
        switch (e->op) {
        case 0u: {
            /* arg0: 0=publish CQE (arg1=status), 1=consume CQE, 2=batch check (arg1=count) */
            if (e->arg0 == 0u) {
                e->rc = aio_ring_reserve_cqe(&g_ioa_ext->ring);
                if (e->rc == 0) {
                    struct dyad_aio_cqe_u c;
                    memset(&c, 0, sizeof(c));
                    c.req_id = ++g_ioa_ext->done_seq;
                    c.status = (int32_t)e->arg1;
                    c.ts_us = (uint64_t)ktime_get_us();
                    e->rc = aio_ring_publish_cqe(&g_ioa_ext->ring, &c);
                }
            } else if (e->arg0 == 1u) {
                struct dyad_aio_cqe_u c;
                memset(&c, 0, sizeof(c));
                e->rc = aio_ring_consume_cqe(&g_ioa_ext->ring, &c);
                e->out0 = c.req_id; e->out1 = (uint32_t)c.status;
                return e->rc;
            } else {
                e->rc = aio_batch_check(&g_ioa_ext->ring, e->arg1 ? e->arg1 : 1u);
            }
            e->out0 = g_ioa_ext->ring.head; e->out1 = g_ioa_ext->ring.tail;
            return e->rc;
        }
        case 1u: {
            /* arg1: 0=enqueue under group arg0, 1=cancel all matching group arg0 */
            if (e->arg1 == 0u) {
                if (g_ioa_ext->req_count >= 16u) return -ENOSPC;
                uint32_t idx = g_ioa_ext->req_count++;
                g_ioa_ext->groups[idx] = e->arg0;
                g_ioa_ext->states[idx] = 0;
                e->out0 = idx; e->rc = 0;
                return 0;
            }
            e->rc = aio_group_cancel(g_ioa_ext->groups, g_ioa_ext->states, g_ioa_ext->req_count, e->arg0);
            e->out0 = (uint32_t)e->rc;
            return 0;
        }
        case 2u:
            e->rc = aio_wait_flush_seq(g_ioa_ext->done_seq, e->arg0);
            e->out0 = g_ioa_ext->done_seq;
            return e->rc;
        case 3u: {
            if (g_ioa_ext->mux_fd < 0) g_ioa_ext->mux_fd = evmux_create();
            if (g_ioa_ext->mux_fd < 0) { e->rc = g_ioa_ext->mux_fd; return e->rc; }
            if (e->arg0) (void)evmux_signal(g_ioa_ext->mux_fd, 0u, e->arg0);
            e->out0 = (uint32_t)evmux_poll(g_ioa_ext->mux_fd, NULL, 0);
            e->rc = g_ioa_ext->mux_fd;
            return 0;
        }
        case 4u: {
            /* Persistent evflags / counting completion / trwlock operations. arg0=sub-op, arg1=mask/arg. */
            if (e->arg0 == 0u) { evflags_post(&g_ioa_ext->evflags, e->arg1); e->out0 = g_ioa_ext->evflags.bits; }
            else if (e->arg0 == 1u) { e->out0 = evflags_wait(&g_ioa_ext->evflags, e->arg1, false, true); }
            else if (e->arg0 == 2u) { ccomp_signal(&g_ioa_ext->ccomp); e->out0 = g_ioa_ext->ccomp.count; }
            else if (e->arg0 == 3u) { e->rc = ccomp_try_consume(&g_ioa_ext->ccomp); e->out0 = g_ioa_ext->ccomp.count; }
            else if (e->arg0 == 4u) { e->rc = trwlock_try_read(&g_ioa_ext->trw); }
            else if (e->arg0 == 5u) { trwlock_read_unlock(&g_ioa_ext->trw); e->rc = 0; }
            else if (e->arg0 == 6u) { e->rc = trwlock_try_write(&g_ioa_ext->trw); }
            else if (e->arg0 == 7u) { trwlock_write_unlock(&g_ioa_ext->trw); e->rc = 0; }
            else return -EINVAL;
            return e->rc;
        }
        case 5u: {
            uint64_t now_us = (uint64_t)ktime_get_us();
            (void)irq_diag_record(&g_ioa_ext->irq_diag, e->arg0, e->arg1, 1000u);
            e->rc = irq_mod_allow(&g_ioa_ext->irq_diag, now_us, 100u, false);
            if (e->arg0 == 0u && e->arg1 == 0u) (void)irq_user_ack(&g_ioa_ext->irq_diag);
            e->out0 = (uint32_t)irq_ev_match_pred(g_ioa_ext->evflags.bits, e->arg0, g_ioa_ext->done_seq, e->arg1);
            e->out1 = g_ioa_ext->irq_diag.budget_overruns;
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

static const struct dev_ops ioa_dev_ops = { .ioctl = ioa_dev_ioctl };

static int ioa_dev_init(void)
{
    return dev_register("io_async", &ioa_dev_ops, NULL, DEV_F_LOCAL_ONLY);
}
driver_initcall(ioa_dev_init);
#endif
