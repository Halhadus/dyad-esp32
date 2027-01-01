/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <dyad/kernel.h>
#include <dyad/gdma.h>
#include <dyad/dev.h>
#include <dyad/irq.h>
#include <dyad/power.h>
#include <dyad/sync.h>
#include <dyad/mm.h>
#include <dyad/time.h>
#include <dyad/accel.h>
#include <dyad/trace.h>
#include <dyad/rgroup.h>
#include <dyad/proc.h>
#include <dyad/cap_io_dma.h>
#include "../arch/xtensa/regs.h"

#define GDMA_MIN_BYTES    64u
#define GDMA_PSRAM_ALIGN  32u

extern void cache_sync_range(void *addr, size_t len, int flags);

#define GDMA_DESC_SIZE_MASK   0xfffu
#define GDMA_DESC_LEN_SHIFT   12u
#define GDMA_DESC_ERR_EOF     BIT(28)
#define GDMA_DESC_SUC_EOF     BIT(30)
#define GDMA_DESC_OWNER       BIT(31)

struct gdma_desc {
    uint32_t ctrl;
    uint32_t buf_addr;
    uint32_t next_addr;
};

enum gdma_req_state {
    GDMA_REQ_FREE = 0,
    GDMA_REQ_QUEUED,
    GDMA_REQ_STARTING,
    GDMA_REQ_RUNNING_HW,
    GDMA_REQ_RUNNING_SW,
    GDMA_REQ_DONE,
    GDMA_REQ_CANCELED,
};

struct gdma_async_req {
    enum gdma_req_state state;
    void *dst;
    const void *src;
    size_t len;
    gdma_done_cb_t cb;
    void *cb_arg;
    int status;
    int8_t active_ch;
    int8_t owner_rg;
    uint8_t pinned;
    uint8_t waiters;
    bool cancel_req;
    bool cleaned;
    bool cb_fired;
    uint32_t gen;
    struct completion done;
};

static inline uint32_t gdma_desc_ctrl(uint32_t size, uint32_t len, bool eof, bool owner)
{
    return (size & GDMA_DESC_SIZE_MASK) |
           ((len & GDMA_DESC_SIZE_MASK) << GDMA_DESC_LEN_SHIFT) |
           (eof ? GDMA_DESC_SUC_EOF : 0u) |
           (owner ? GDMA_DESC_OWNER : 0u);
}

static volatile struct gdma_desc in_descs[GDMA_MAX_CH][GDMA_MAX_DESCS] __aligned(16);
static volatile struct gdma_desc out_descs[GDMA_MAX_CH][GDMA_MAX_DESCS] __aligned(16);
static uint8_t gdma_bounce_pool[GDMA_BOUNCE_MAX] __aligned(32);
static bool gdma_bounce_busy = false;

static struct gdma_async_req async_q[GDMA_ASYNC_QMAX];
static struct work_item gdma_async_work;
static bool gdma_work_pending = false;

static uint32_t tx_alloc_mask = 0;
static uint32_t rx_alloc_mask = 0;
static int8_t   tx_owner_rg[GDMA_MAX_CH];
static int8_t   rx_owner_rg[GDMA_MAX_CH];
static int8_t   ch_tx_peri[GDMA_MAX_CH] = { -1, -1, -1, -1, -1 };
static int8_t   ch_rx_peri[GDMA_MAX_CH] = { -1, -1, -1, -1, -1 };
static uint32_t periph_tx_mask = 0;
static uint32_t periph_rx_mask = 0;
static uint32_t pm_held_mask = 0;
static struct completion rx_done[GDMA_MAX_CH];
static struct completion tx_done[GDMA_MAX_CH];
static volatile int rx_status[GDMA_MAX_CH];
static volatile int tx_status[GDMA_MAX_CH];
static gdma_done_cb_t rx_cb[GDMA_MAX_CH];
static gdma_done_cb_t tx_cb[GDMA_MAX_CH];
static void *rx_cb_arg[GDMA_MAX_CH];
static void *tx_cb_arg[GDMA_MAX_CH];
static uint32_t ch_tx_bytes[GDMA_MAX_CH];
static uint32_t ch_rx_bytes[GDMA_MAX_CH];

static spinlock_t gdma_lock = SPINLOCK_INIT;
static uint32_t gdma_sram_bytes = 0;
static uint32_t gdma_psram_bytes = 0;
static uint32_t gdma_psram2psram_bytes = 0;
static uint32_t gdma_periph_bytes = 0;
static uint32_t cpu_fallback_bytes = 0;
static uint32_t gdma_bounce_ops = 0;
static uint32_t gdma_async_submitted = 0;
static uint32_t gdma_async_completed = 0;
static uint32_t gdma_async_canceled = 0;
static uint32_t gdma_async_sync_fallbacks = 0;
static uint32_t gdma_irqs = 0;
static uint32_t gdma_timeouts = 0;
static uint32_t gdma_errors = 0;
static uint8_t  gdma_irq_channels = 0;
static volatile uint8_t ch_abort[GDMA_MAX_CH];
static bool gdma_ready = false;
static bool gdma_psram_ready = false;
static bool gdma_psram2psram_ready = false;
static uint8_t m2m_trig_id = 0; /* Valid trigger ID 0..9 (ESP32-S3 silicon requires != 0x3f) */

static bool is_internal_sram(const void *p, size_t len)
{
    uintptr_t a = (uintptr_t)p;
    return a >= S3_DMA_DRAM_LOW && a < S3_DMA_DRAM_HIGH && len <= S3_DMA_DRAM_HIGH - a && (a & 3u) == 0;
}

static bool is_ext_psram(const void *p, size_t len)
{
    void *base = psram_base();
    size_t sz = psram_size();
    if (!base || sz == 0) return false;
    uintptr_t a = (uintptr_t)p;
    uintptr_t lo = (uintptr_t)base;
    uintptr_t hi = lo + sz;
    return a >= lo && a < hi && len <= hi - a &&
           ((a & (GDMA_PSRAM_ALIGN - 1u)) == 0) && ((len & (GDMA_PSRAM_ALIGN - 1u)) == 0);
}

bool gdma_addr_dma_ok(const void *p, size_t len)
{
    return is_internal_sram(p, len) || (gdma_psram_ready && is_ext_psram(p, len));
}

static void dcache_sync_range(const void *addr, size_t len, bool writeback)
{
    cache_sync_range((void *)addr, len, writeback ? DYAD_CACHE_WB_D : DYAD_CACHE_INV_D);
}

static uint8_t pick_m2m_trig_id(void)
{
    uint32_t used = periph_tx_mask | periph_rx_mask;
    for (int i = 9; i >= 0; i--) {
        if (!(used & BIT((uint32_t)i))) return (uint8_t)i;
    }
    return 0u;
}

static void gdma_reset_rx(int ch)
{
    REG_SET_BIT(GDMA_IN_CONF0(ch), BIT(0));
    memw();
    REG_CLR_BIT(GDMA_IN_CONF0(ch), BIT(0));
    memw();
}

static void gdma_reset_tx(int ch)
{
    REG_SET_BIT(GDMA_OUT_CONF0(ch), BIT(0));
    memw();
    REG_CLR_BIT(GDMA_OUT_CONF0(ch), BIT(0));
    memw();
}

/* External RX buffers must be CPU-visible before publishing completion. */
static void gdma_rx_sync(int ch)
{
    for (int i = 0; i < GDMA_MAX_DESCS; i++) {
        uint32_t addr = in_descs[ch][i].buf_addr, len = in_descs[ch][i].ctrl & 0xfffu;
        if (addr && len && is_ext_psram((const void *)(uintptr_t)addr, len))
            dcache_sync_range((const void *)(uintptr_t)addr, len, false);
        if (!in_descs[ch][i].next_addr || in_descs[ch][i].next_addr == (uint32_t)(uintptr_t)&in_descs[ch][0]) break;
    }
}

static void gdma_rx_isr(void *arg)
{
    int ch = (int)(uintptr_t)arg;
    if (ch < 0 || ch >= GDMA_MAX_CH) return;
    uint32_t f = spin_lock_irqsave(&gdma_lock);
    uint32_t st = REG_READ(GDMA_IN_INT_ST(ch));
    if (!st) { spin_unlock_irqrestore(&gdma_lock, f); return; }
    REG_WRITE(GDMA_IN_INT_CLR(ch), st);
    gdma_irqs++;
    int rc = (st & (BIT(2) | BIT(3))) ? -EIO : 0;
    if (rc < 0) gdma_errors++;
    if (ch_rx_peri[ch] >= 0) gdma_rx_sync(ch);
    rx_status[ch] = rc;
    comp_complete_all(&rx_done[ch]);
    gdma_done_cb_t cb = rx_cb[ch];
    void *ca = rx_cb_arg[ch];
    spin_unlock_irqrestore(&gdma_lock, f);
    if (cb) {
        cb(ch, GDMA_DIR_RX, rc, ca);
    }
}

static void gdma_tx_isr(void *arg)
{
    int ch = (int)(uintptr_t)arg;
    if (ch < 0 || ch >= GDMA_MAX_CH) return;
    uint32_t f = spin_lock_irqsave(&gdma_lock);
    uint32_t st = REG_READ(GDMA_OUT_INT_ST(ch));
    if (!st) { spin_unlock_irqrestore(&gdma_lock, f); return; }
    REG_WRITE(GDMA_OUT_INT_CLR(ch), st);
    gdma_irqs++;
    int rc = (st & BIT(2)) ? -EIO : 0;
    if (rc < 0) gdma_errors++;
    tx_status[ch] = rc;
    comp_complete_all(&tx_done[ch]);
    gdma_done_cb_t cb = tx_cb[ch];
    void *ca = tx_cb_arg[ch];
    spin_unlock_irqrestore(&gdma_lock, f);
    if (cb) {
        cb(ch, GDMA_DIR_TX, rc, ca);
    }
}

static int current_rgroup(void)
{
    struct proc *p = proc_current();
    return p ? p->rgroup_id : 0;
}

uint32_t gdma_active_count(void)
{
    uint32_t c = 0;
    uint32_t m = pm_held_mask;
    for (int i = 0; i < GDMA_MAX_CH; i++) if (m & BIT((uint32_t)i)) c++;
    for (int i = 0; i < GDMA_ASYNC_QMAX; i++)
        if (async_q[i].state == GDMA_REQ_QUEUED || async_q[i].state == GDMA_REQ_STARTING ||
            async_q[i].state == GDMA_REQ_RUNNING_HW || async_q[i].state == GDMA_REQ_RUNNING_SW) c++;
    return c;
}

int gdma_set_callback(int ch, enum gdma_dir dir, gdma_done_cb_t cb, void *arg)
{
    if (ch < 0 || ch >= GDMA_MAX_CH) return -EINVAL;
    uint32_t f = spin_lock_irqsave(&gdma_lock);
    if (dir == GDMA_DIR_RX) { rx_cb[ch] = cb; rx_cb_arg[ch] = arg; }
    else { tx_cb[ch] = cb; tx_cb_arg[ch] = arg; }
    spin_unlock_irqrestore(&gdma_lock, f);
    return 0;
}

int gdma_alloc_tx_prio(uint8_t prio)
{
    int rg = current_rgroup();
    if (!rgroup_check_dma(rg, 1u)) return -ENOSPC;
    struct proc *curp = proc_current();
    int my_pid = curp ? curp->pid : 0;
    uint32_t f = spin_lock_irqsave(&gdma_lock);
    int ch = -EBUSY;
    for (int i = 0; i < GDMA_MAX_CH; i++) {
        if (!(tx_alloc_mask & BIT((uint32_t)i))) {
#ifndef HOST_TEST
            extern int rb_query_res(int kind, uint32_t unit_id, int *owner_pid_out);
            int owner = 0;
            if (rb_query_res(2 /* RB_RES_DMA */, (uint32_t)i, &owner) == 1 &&
                owner != 0 && my_pid != 0 && owner != my_pid)
                continue;
#else
            (void)my_pid;
#endif
            tx_alloc_mask |= BIT((uint32_t)i);
            tx_owner_rg[i] = (int8_t)rg;
            ch = i;
            break;
        }
    }
    spin_unlock_irqrestore(&gdma_lock, f);
    if (ch >= 0) {
        rgroup_charge_dma(rg, 1);
        (void)gdma_set_priority(ch, GDMA_DIR_TX, prio);
    }
    return ch;
}

int gdma_alloc_tx(void)
{
    return gdma_alloc_tx_prio(0u);
}

void gdma_free_tx(int ch)
{
    if (ch < 0 || ch >= GDMA_MAX_CH) return;
    bool was = false;
    int owner = 0;
    uint32_t f = spin_lock_irqsave(&gdma_lock);
    if (tx_alloc_mask & BIT((uint32_t)ch)) {
        tx_alloc_mask &= ~BIT((uint32_t)ch);
        owner = tx_owner_rg[ch];
        tx_owner_rg[ch] = 0;
        tx_cb[ch] = NULL;
        tx_cb_arg[ch] = NULL;
        was = true;
    }
    spin_unlock_irqrestore(&gdma_lock, f);
    if (was) rgroup_charge_dma(owner, -1);
}

int gdma_alloc_rx_prio(uint8_t prio)
{
    int rg = current_rgroup();
    if (!rgroup_check_dma(rg, 1u)) return -ENOSPC;
    uint32_t f = spin_lock_irqsave(&gdma_lock);
    int ch = -EBUSY;
    for (int i = 0; i < GDMA_MAX_CH; i++) {
        if (!(rx_alloc_mask & BIT((uint32_t)i))) {
            rx_alloc_mask |= BIT((uint32_t)i);
            rx_owner_rg[i] = (int8_t)rg;
            ch = i;
            break;
        }
    }
    spin_unlock_irqrestore(&gdma_lock, f);
    if (ch >= 0) {
        rgroup_charge_dma(rg, 1);
        (void)gdma_set_priority(ch, GDMA_DIR_RX, prio);
    }
    return ch;
}

int gdma_alloc_rx(void)
{
    return gdma_alloc_rx_prio(0u);
}

void gdma_free_rx(int ch)
{
    if (ch < 0 || ch >= GDMA_MAX_CH) return;
    bool was = false;
    int owner = 0;
    uint32_t f = spin_lock_irqsave(&gdma_lock);
    if (rx_alloc_mask & BIT((uint32_t)ch)) {
        rx_alloc_mask &= ~BIT((uint32_t)ch);
        owner = rx_owner_rg[ch];
        rx_owner_rg[ch] = 0;
        rx_cb[ch] = NULL;
        rx_cb_arg[ch] = NULL;
        was = true;
    }
    spin_unlock_irqrestore(&gdma_lock, f);
    if (was) rgroup_charge_dma(owner, -1);
}

static int gdma_alloc_channel_rg(int rg)
{
    if (!rgroup_check_dma(rg, 2u)) return -ENOSPC;
    uint32_t f = spin_lock_irqsave(&gdma_lock);
    int ch = -EBUSY;
    for (int i = 0; i < GDMA_MAX_CH; i++) {
        uint32_t bit = BIT((uint32_t)i);
        if (!((tx_alloc_mask | rx_alloc_mask) & bit)) {
            tx_alloc_mask |= bit;
            rx_alloc_mask |= bit;
            tx_owner_rg[i] = (int8_t)rg;
            rx_owner_rg[i] = (int8_t)rg;
            ch = i;
            break;
        }
    }
    spin_unlock_irqrestore(&gdma_lock, f);
    if (ch >= 0) rgroup_charge_dma(rg, 2);
    return ch;
}

int gdma_alloc_channel(void)
{
    return gdma_alloc_channel_rg(current_rgroup());
}

void gdma_free_channel(int ch)
{
    gdma_free_tx(ch);
    gdma_free_rx(ch);
}

void gdma_release_rgroup(int rg)
{
    if (rg <= 0) return;
    /* Cancel and wait for any active async requests belonging to this group first. */
    int cancel_ids[GDMA_ASYNC_QMAX];
    int nc = 0;
    uint32_t f = spin_lock_irqsave(&gdma_lock);
    for (int i = 0; i < GDMA_ASYNC_QMAX; i++) {
        if (async_q[i].owner_rg == rg &&
            async_q[i].state != GDMA_REQ_FREE &&
            async_q[i].state != GDMA_REQ_DONE &&
            async_q[i].state != GDMA_REQ_CANCELED) {
            cancel_ids[nc++] = (int)((uint32_t)i | ((async_q[i].gen & 0x7fffffu) << 8));
        }
    }
    spin_unlock_irqrestore(&gdma_lock, f);
    for (int i = 0; i < nc; i++)
        (void)gdma_async_cancel(cancel_ids[i]);

    for (int i = 0; i < GDMA_MAX_CH; i++) {
        if ((tx_alloc_mask & BIT((uint32_t)i)) && tx_owner_rg[i] == rg) {
            (void)gdma_periph_stop(i, GDMA_DIR_TX);
            gdma_free_tx(i);
        }
        if ((rx_alloc_mask & BIT((uint32_t)i)) && rx_owner_rg[i] == rg) {
            (void)gdma_periph_stop(i, GDMA_DIR_RX);
            gdma_free_rx(i);
        }
    }
}

int gdma_set_priority(int ch, enum gdma_dir dir, uint8_t prio)
{
    if (ch < 0 || ch >= GDMA_MAX_CH || prio > 15u) return -EINVAL;
    if (dir == GDMA_DIR_RX) REG_WRITE(GDMA_IN_PRI(ch), prio & 0xfu);
    else REG_WRITE(GDMA_OUT_PRI(ch), prio & 0xfu);
    return 0;
}

void *gdma_alloc_bounce(size_t len)
{
    if (!len || len > GDMA_BOUNCE_MAX) return NULL;
    uint32_t f = spin_lock_irqsave(&gdma_lock);
    if (gdma_bounce_busy) {
        spin_unlock_irqrestore(&gdma_lock, f);
        return kmemalign(32u, ALIGN_UP(len, 32u), MEM_INTERNAL | MEM_DMA);
    }
    gdma_bounce_busy = true;
    gdma_bounce_ops++;
    spin_unlock_irqrestore(&gdma_lock, f);
    return gdma_bounce_pool;
}

void gdma_free_bounce(void *ptr)
{
    if (!ptr) return;
    if (ptr == gdma_bounce_pool) {
        uint32_t f = spin_lock_irqsave(&gdma_lock);
        gdma_bounce_busy = false;
        spin_unlock_irqrestore(&gdma_lock, f);
        return;
    }
    kfree(ptr);
}

bool gdma_can_use(const void *dst, const void *src, size_t len)
{
    if (!dst || !src || len < GDMA_MIN_BYTES || (len & 3u)) return false;
    uintptr_t d = (uintptr_t)dst, s = (uintptr_t)src;
    if (len > UINTPTR_MAX - d || len > UINTPTR_MAX - s || (d < s + len && s < d + len)) return false;
    bool d_int = is_internal_sram(dst, len);
    bool s_int = is_internal_sram(src, len);
    if (d_int && s_int) return true;
    if (gdma_psram_ready && (len & (GDMA_PSRAM_ALIGN - 1u)) == 0) {
        bool d_ext = is_ext_psram(dst, len);
        bool s_ext = is_ext_psram(src, len);
        return (d_int || d_ext) && (s_int || s_ext) && (!d_ext || !s_ext || gdma_psram2psram_ready);
    }
    return false;
}

static XIP_TEXT void gdma_release_peri_locked(int ch, enum gdma_dir dir)
{
    int8_t *arr = (dir == GDMA_DIR_RX) ? ch_rx_peri : ch_tx_peri;
    uint32_t *mask = (dir == GDMA_DIR_RX) ? &periph_rx_mask : &periph_tx_mask;
    int8_t pid = arr[ch];
    if (pid < 0) return;
    arr[ch] = -1;
    for (int i = 0; i < GDMA_MAX_CH; i++) {
        if (arr[i] == pid) return;
    }
    *mask &= ~BIT((uint32_t)(pid & 0x1fu));
}

XIP_TEXT int gdma_periph_stop(int ch, enum gdma_dir dir)
{
    if (ch < 0 || ch >= GDMA_MAX_CH) return -EINVAL;
    bool drop_pm = false;
    uint32_t f = spin_lock_irqsave(&gdma_lock);
    ch_abort[ch] |= BIT(dir);
    if (dir == GDMA_DIR_RX) {
        REG_SET_BIT(GDMA_IN_LINK(ch), BIT(21));
        REG_WRITE(GDMA_IN_INT_ENA(ch), 0u);
        REG_WRITE(GDMA_IN_PERI_SEL(ch), 0x3fu);
        REG_CLR_BIT(GDMA_IN_CONF0(ch), BIT(4));
        gdma_reset_rx(ch);
    } else {
        REG_SET_BIT(GDMA_OUT_LINK(ch), BIT(20));
        REG_WRITE(GDMA_OUT_INT_ENA(ch), 0u);
        REG_WRITE(GDMA_OUT_PERI_SEL(ch), 0x3fu);
        gdma_reset_tx(ch);
    }
    gdma_release_peri_locked(ch, dir);
    if (ch_rx_peri[ch] < 0 && ch_tx_peri[ch] < 0 && (pm_held_mask & BIT((uint32_t)ch))) {
        pm_held_mask &= ~BIT((uint32_t)ch);
        drop_pm = true;
    }
    spin_unlock_irqrestore(&gdma_lock, f);
    if (drop_pm) pm_runtime_put(DYAD_PM_GDMA);
    return 0;
}

int gdma_cancel(int ch, enum gdma_dir dir)
{
    int r = gdma_periph_stop(ch, dir);
    if (r == 0) {
        if (dir == GDMA_DIR_RX) { rx_status[ch] = -ECANCELED; comp_complete_all(&rx_done[ch]); }
        else { tx_status[ch] = -ECANCELED; comp_complete_all(&tx_done[ch]); }
    }
    return r;
}

int gdma_wait_fence(int ch, enum gdma_dir dir, ktime_t timeout_us)
{
    if (ch < 0 || ch >= GDMA_MAX_CH) return -EINVAL;
    int r = comp_wait_timeout(dir == GDMA_DIR_RX ? &rx_done[ch] : &tx_done[ch], timeout_us);
    if (r < 0) return r;
    return dir == GDMA_DIR_RX ? rx_status[ch] : tx_status[ch];
}

int gdma_periph_start_sg(int ch, enum gdma_dir dir, uint32_t peri_id,
                         const struct gdma_sg_item *items, int count, bool cyclic)
{
    if (ch < 0 || ch >= GDMA_MAX_CH || !items || count <= 0 || count > GDMA_MAX_DESCS ||
        (dir != GDMA_DIR_RX && dir != GDMA_DIR_TX) || peri_id > GDMA_PERI_RMT) return -EINVAL;
    size_t total = 0;
    uintptr_t ps_addrs[GDMA_MAX_DESCS];
    size_t ps_lens[GDMA_MAX_DESCS];
    uint32_t ps_n = 0;
    for (int i = 0; i < count; i++) {
        if (!items[i].buf || items[i].len == 0 || items[i].len > GDMA_MAX_CHUNK) return -EINVAL;
        if (!gdma_addr_dma_ok(items[i].buf, items[i].len))
            return -EINVAL;
        if (is_ext_psram(items[i].buf, items[i].len)) {
            ps_addrs[ps_n] = (uintptr_t)items[i].buf;
            ps_lens[ps_n] = items[i].len;
            ps_n++;
        }
        total += items[i].len;
    }
    if (ps_n > 0u) {
        if (cyclic && dir == GDMA_DIR_RX) return -EOPNOTSUPP;
        (void)dma_cache_batch_ranges(ps_addrs, ps_lens, &ps_n);
        for (uint32_t i = 0; i < ps_n; i++) {
            dcache_sync_range((const void *)ps_addrs[i], ps_lens[i], true);
            if (dir == GDMA_DIR_RX) dcache_sync_range((const void *)ps_addrs[i], ps_lens[i], false);
        }
    }

    uint32_t f = spin_lock_irqsave(&gdma_lock);
    if (!(pm_held_mask & BIT((uint32_t)ch))) {
        int rc = pm_runtime_get(DYAD_PM_GDMA);
        if (rc < 0) {
            spin_unlock_irqrestore(&gdma_lock, f);
            return rc;
        }
        pm_held_mask |= BIT((uint32_t)ch);
    }
    ch_abort[ch] &= ~BIT(dir);
    if (dir == GDMA_DIR_RX) {
        gdma_release_peri_locked(ch, GDMA_DIR_RX);
        ch_rx_peri[ch] = (int8_t)(peri_id & 0x1fu);
        periph_rx_mask |= BIT((uint32_t)(peri_id & 0x1fu));
    } else {
        gdma_release_peri_locked(ch, GDMA_DIR_TX);
        ch_tx_peri[ch] = (int8_t)(peri_id & 0x1fu);
        periph_tx_mask |= BIT((uint32_t)(peri_id & 0x1fu));
    }
    spin_unlock_irqrestore(&gdma_lock, f);

    if (dir == GDMA_DIR_RX) {
        gdma_reset_rx(ch);
        rx_status[ch] = 0;
        comp_reinit(&rx_done[ch]);
        for (int i = 0; i < count; i++) {
            bool last = (i == count - 1);
            in_descs[ch][i].buf_addr = (uint32_t)(uintptr_t)items[i].buf;
            in_descs[ch][i].next_addr = last ? (cyclic ? (uint32_t)(uintptr_t)&in_descs[ch][0] : 0u)
                                             : (uint32_t)(uintptr_t)&in_descs[ch][i + 1];
            in_descs[ch][i].ctrl = gdma_desc_ctrl((uint32_t)items[i].len, 0u, false, true);
        }
        REG_WRITE(GDMA_IN_INT_CLR(ch), 0xffffffffu);
        REG_WRITE(GDMA_IN_INT_ENA(ch), BIT(1) | BIT(2) | BIT(3)); /* SUC_EOF | ERR_EOF | DSCR_ERR */
        REG_SET_BIT(GDMA_IN_CONF1(ch), (1u << 13)); /* preserve INFIFO_FULL_THRS; EXT_MEM_BK_SIZE = 32B */
        REG_WRITE(GDMA_IN_CONF0(ch), BIT(2) | BIT(3));
        REG_WRITE(GDMA_IN_PERI_SEL(ch), peri_id & 0x3fu);
        memw();
        REG_WRITE(GDMA_IN_LINK(ch), ((uint32_t)(uintptr_t)&in_descs[ch][0] & 0xfffffu) | BIT(20));
        memw();
        REG_SET_BIT(GDMA_IN_LINK(ch), BIT(22));
        ch_rx_bytes[ch] += (uint32_t)total;
    } else {
        gdma_reset_tx(ch);
        tx_status[ch] = 0;
        comp_reinit(&tx_done[ch]);
        for (int i = 0; i < count; i++) {
            bool last = (i == count - 1);
            out_descs[ch][i].buf_addr = (uint32_t)(uintptr_t)items[i].buf;
            out_descs[ch][i].next_addr = last ? (cyclic ? (uint32_t)(uintptr_t)&out_descs[ch][0] : 0u)
                                              : (uint32_t)(uintptr_t)&out_descs[ch][i + 1];
            out_descs[ch][i].ctrl = gdma_desc_ctrl((uint32_t)items[i].len, (uint32_t)items[i].len,
                                                   last || cyclic, true);
        }
        REG_WRITE(GDMA_OUT_INT_CLR(ch), 0xffffffffu);
        REG_WRITE(GDMA_OUT_INT_ENA(ch), BIT(2) | BIT(3)); /* DSCR_ERR | OUT_TOTAL_EOF */
        REG_SET_BIT(GDMA_OUT_CONF1(ch), (1u << 13));
        REG_WRITE(GDMA_OUT_CONF0(ch), BIT(2) | BIT(3) | BIT(5));
        REG_WRITE(GDMA_OUT_PERI_SEL(ch), peri_id & 0x3fu);
        memw();
        REG_WRITE(GDMA_OUT_LINK(ch), ((uint32_t)(uintptr_t)&out_descs[ch][0] & 0xfffffu));
        memw();
        REG_SET_BIT(GDMA_OUT_LINK(ch), BIT(21));
        ch_tx_bytes[ch] += (uint32_t)total;
    }
    gdma_periph_bytes += (uint32_t)total;
    trace_record_event(TRACE_DMA_START, 5, (uint32_t)((ch << 8) | peri_id), (uint32_t)total);
    memw();
    return 0;
}

static XIP_TEXT int gdma_periph_start_chain(int ch, enum gdma_dir dir, uint32_t peri_id, void *buf, size_t len)
{
    struct gdma_sg_item items[GDMA_MAX_DESCS];
    int count = 0;
    for (size_t off = 0; off < len;) {
        size_t chunk = MIN(len - off, (size_t)GDMA_MAX_CHUNK);
        items[count++] = (struct gdma_sg_item){ (uint8_t *)buf + off, chunk };
        off += chunk;
    }
    return gdma_periph_start_sg(ch, dir, peri_id, items, count, false);
}

static int gdma_periph_start_buf(int ch, enum gdma_dir dir, uint32_t peri_id, void *buf, size_t len)
{
    if (len > GDMA_MAX_CHUNK) return gdma_periph_start_chain(ch, dir, peri_id, buf, len);
    struct gdma_sg_item item = { buf, len };
    return gdma_periph_start_sg(ch, dir, peri_id, &item, 1, false);
}

int gdma_periph_start(int ch, uint32_t peri_id, void *rx_buf, size_t rx_len,
                      const void *tx_buf, size_t tx_len)
{
    if ((!!rx_buf != !!rx_len) || (!!tx_buf != !!tx_len) || (!rx_len && !tx_len)) return -EINVAL;
    if (rx_len > GDMA_MAX_TRANSFER || tx_len > GDMA_MAX_TRANSFER) return -E2BIG;
    if ((rx_len && !gdma_addr_dma_ok(rx_buf, rx_len)) ||
        (tx_len && !gdma_addr_dma_ok(tx_buf, tx_len))) return -EINVAL;
    int r = 0;
    if (rx_len) {
        r = gdma_periph_start_buf(ch, GDMA_DIR_RX, peri_id, rx_buf, rx_len);
        if (r < 0) return r;
    }
    if (tx_len) {
        r = gdma_periph_start_buf(ch, GDMA_DIR_TX, peri_id, (void *)tx_buf, tx_len);
        if (r < 0 && rx_len) gdma_periph_stop(ch, GDMA_DIR_RX);
    }
    return r;
}

int gdma_periph_wait(int ch, bool wait_rx, bool wait_tx)
{
    if (ch < 0 || ch >= GDMA_MAX_CH || (!wait_rx && !wait_tx)) return -EINVAL;
    int rc = 0;
    uint32_t spins = 250000u;
    uint8_t abort_mask = (wait_rx ? BIT(GDMA_DIR_RX) : 0) | (wait_tx ? BIT(GDMA_DIR_TX) : 0);
    for (; spins; spins--) {
        if (ch_abort[ch] & abort_mask) {
            rc = -ECANCELED;
            break;
        }
        uint32_t ir = wait_rx ? REG_READ(GDMA_IN_INT_RAW(ch)) : 0u;
        uint32_t oraw = wait_tx ? REG_READ(GDMA_OUT_INT_RAW(ch)) : 0u;
        bool rx_irq_done = wait_rx && (rx_done[ch].done != 0);
        bool tx_irq_done = wait_tx && (tx_done[ch].done != 0);
        if ((rx_irq_done && rx_status[ch] < 0) || (tx_irq_done && tx_status[ch] < 0) ||
            (ir & (BIT(2) | BIT(3))) || (oraw & BIT(2))) {
            gdma_errors++;
            rc = -EIO;
            break;
        }
        memw();
        bool rxd = !wait_rx || rx_irq_done || ((ir & BIT(1)) && !(in_descs[ch][0].ctrl & GDMA_DESC_OWNER));
        /* OUT_TOTAL_EOF confirms the entire TX chain reached the peripheral. */
        bool txd = !wait_tx || tx_irq_done || (oraw & BIT(3));
        if (rxd && txd) break;
    }
    if (!spins) {
        gdma_timeouts++;
        rc = -ETIMEDOUT;
    }
    if (rc < 0) {
        if (wait_rx) gdma_reset_rx(ch);
        if (wait_tx) gdma_reset_tx(ch);
    }
    /* Interrupt completion already performed cache synchronization. */
    if (wait_rx && !rx_done[ch].done) gdma_rx_sync(ch);
    bool drop_pm = false;
    uint32_t f = spin_lock_irqsave(&gdma_lock);
    if (wait_rx) {
        REG_WRITE(GDMA_IN_INT_ENA(ch), 0u);
        REG_WRITE(GDMA_IN_INT_CLR(ch), 0xffffffffu);
        REG_WRITE(GDMA_IN_PERI_SEL(ch), 0x3fu);
        gdma_release_peri_locked(ch, GDMA_DIR_RX);
    }
    if (wait_tx) {
        REG_WRITE(GDMA_OUT_INT_ENA(ch), 0u);
        REG_WRITE(GDMA_OUT_INT_CLR(ch), 0xffffffffu);
        REG_WRITE(GDMA_OUT_PERI_SEL(ch), 0x3fu);
        gdma_release_peri_locked(ch, GDMA_DIR_TX);
    }
    if (ch_rx_peri[ch] < 0 && ch_tx_peri[ch] < 0 && (pm_held_mask & BIT((uint32_t)ch))) {
        pm_held_mask &= ~BIT((uint32_t)ch);
        drop_pm = true;
    }
    spin_unlock_irqrestore(&gdma_lock, f);
    if (drop_pm) pm_runtime_put(DYAD_PM_GDMA);
    trace_record_event(rc < 0 ? TRACE_DMA_ERR : TRACE_DMA_DONE, 5, (uint32_t)ch, (uint32_t)rc);
    return rc;
}

static int gdma_mem2mem_xfer(int ch, void *dst, const void *src, size_t len, bool ext_involved, uint8_t trig_id)
{
    uint8_t *dp = dst;
    const uint8_t *sp = src;
    size_t rem = len;
    while (rem > 0) {
        size_t batch = MIN(rem, (size_t)GDMA_MAX_DESCS * GDMA_MAX_CHUNK);
        if (ext_involved) {
            if (is_ext_psram(sp, batch)) dcache_sync_range(sp, batch, true);
            if (is_ext_psram(dp, batch)) {
                dcache_sync_range(dp, batch, true);
                dcache_sync_range(dp, batch, false);
            }
        }
        uint32_t f = spin_lock_irqsave(&gdma_lock);
        ch_abort[ch] = 0u;
        gdma_reset_rx(ch);
        gdma_reset_tx(ch);
        int nd = 0;
        size_t off = 0;
        while (off < batch) {
            size_t chunk = MIN(batch - off, (size_t)GDMA_MAX_CHUNK);
            bool last = (off + chunk >= batch);
            in_descs[ch][nd].buf_addr = (uint32_t)(uintptr_t)(dp + off);
            in_descs[ch][nd].next_addr = last ? 0u : (uint32_t)(uintptr_t)&in_descs[ch][nd + 1];
            in_descs[ch][nd].ctrl = gdma_desc_ctrl((uint32_t)chunk, 0u, false, true);

            out_descs[ch][nd].buf_addr = (uint32_t)(uintptr_t)(sp + off);
            out_descs[ch][nd].next_addr = last ? 0u : (uint32_t)(uintptr_t)&out_descs[ch][nd + 1];
            out_descs[ch][nd].ctrl = gdma_desc_ctrl((uint32_t)chunk, (uint32_t)chunk, last, true);
            off += chunk;
            nd++;
        }
        REG_WRITE(GDMA_IN_INT_CLR(ch), 0xffffffffu);
        REG_WRITE(GDMA_OUT_INT_CLR(ch), 0xffffffffu);
        comp_reinit(&rx_done[ch]);
        REG_WRITE(GDMA_IN_INT_ENA(ch), BIT(1) | BIT(2) | BIT(3));
        REG_WRITE(GDMA_IN_CONF1(ch), ext_involved ? (1u << 13) : 0u);
        REG_WRITE(GDMA_OUT_CONF1(ch), ext_involved ? (1u << 13) : 0u);
        REG_WRITE(GDMA_OUT_CONF0(ch), BIT(3));
        REG_WRITE(GDMA_IN_CONF0(ch), BIT(4));
        REG_WRITE(GDMA_IN_PERI_SEL(ch), trig_id & 0x3fu);
        REG_WRITE(GDMA_OUT_PERI_SEL(ch), trig_id & 0x3fu);
        memw();
        REG_WRITE(GDMA_OUT_LINK(ch), ((uint32_t)(uintptr_t)&out_descs[ch][0] & 0xfffffu));
        REG_WRITE(GDMA_IN_LINK(ch), ((uint32_t)(uintptr_t)&in_descs[ch][0] & 0xfffffu) | BIT(20));
        memw();
        REG_SET_BIT(GDMA_OUT_LINK(ch), BIT(21));
        REG_SET_BIT(GDMA_IN_LINK(ch), BIT(22));
        memw();
        spin_unlock_irqrestore(&gdma_lock, f);

        int rc = -ETIMEDOUT;
        for (uint32_t spins = 0; spins < 250000u; spins++) {
            if (ch_abort[ch]) {
                rc = -ECANCELED;
                break;
            }
            if (rx_done[ch].done) {
                memw();
                int status = rx_status[ch];
                if (status < 0 || !(in_descs[ch][nd - 1].ctrl & GDMA_DESC_OWNER)) {
                    rc = status;
                    break;
                }
            }
            uint32_t ir = REG_READ(GDMA_IN_INT_RAW(ch));
            uint32_t oraw = REG_READ(GDMA_OUT_INT_RAW(ch));
            if ((ir & (BIT(2) | BIT(3))) || (oraw & BIT(2))) {
                rc = -EIO;
                gdma_errors++;
                break;
            }
            if (ir & BIT(1)) {
                memw();
                if (!(in_descs[ch][nd - 1].ctrl & GDMA_DESC_OWNER)) {
                    rc = 0;
                    break;
                }
            }
        }
        REG_WRITE(GDMA_IN_INT_ENA(ch), 0u);
        if (rc < 0) {
            gdma_reset_rx(ch);
            gdma_reset_tx(ch);
        }
        /* RX MEM_TRANS_EN routes TX back to RX, even for a TX-only client. */
        REG_WRITE(GDMA_IN_PERI_SEL(ch), 0x3fu);
        REG_WRITE(GDMA_OUT_PERI_SEL(ch), 0x3fu);
        REG_CLR_BIT(GDMA_IN_CONF0(ch), BIT(4));
        REG_WRITE(GDMA_IN_INT_CLR(ch), 0xffffffffu);
        REG_WRITE(GDMA_OUT_INT_CLR(ch), 0xffffffffu);
        memw();
        if (rc < 0) {
            if (rc == -ETIMEDOUT) gdma_timeouts++;
            return rc;
        }
        if (ext_involved && is_ext_psram(dp, batch)) dcache_sync_range(dp, batch, false);
        f = spin_lock_irqsave(&gdma_lock);
        gdma_sram_bytes += (uint32_t)batch;
        ch_tx_bytes[ch] += (uint32_t)batch;
        ch_rx_bytes[ch] += (uint32_t)batch;
        if (ext_involved) gdma_psram_bytes += (uint32_t)batch;
        if (ext_involved && is_ext_psram(sp, batch) && is_ext_psram(dp, batch))
            gdma_psram2psram_bytes += (uint32_t)batch;
        spin_unlock_irqrestore(&gdma_lock, f);
        dp += batch;
        sp += batch;
        rem -= batch;
    }
    return 0;
}

int gdma_memcpy(void *dst, const void *src, size_t len)
{
    if (!dst || !src || len == 0) return -EINVAL;
    if (!gdma_ready || !gdma_can_use(dst, src, len)) {
        memmove(dst, src, len);
        cpu_fallback_bytes += (uint32_t)len;
        return 0;
    }
    int ch = gdma_alloc_channel();
    if (ch < 0) {
        memmove(dst, src, len);
        cpu_fallback_bytes += (uint32_t)len;
        return 0;
    }
    bool ext = is_ext_psram(dst, len) || is_ext_psram(src, len);
    pm_runtime_get(DYAD_PM_GDMA);
    accel_mark_busy(ACCEL_GDMA);
#ifndef HOST_TEST
    extern void mm_psram_dma_inc(void);
    extern void mm_psram_dma_dec(void);
    extern void mm_psram_dma_add_bytes(size_t bytes);
    extern void mm_psram_dma_sub_bytes(size_t bytes);
    if (ext) { mm_psram_dma_inc(); mm_psram_dma_add_bytes(len); }
    int r = gdma_mem2mem_xfer(ch, dst, src, len, ext, pick_m2m_trig_id());
    if (ext) { mm_psram_dma_sub_bytes(len); mm_psram_dma_dec(); }
#else
    int r = gdma_mem2mem_xfer(ch, dst, src, len, ext, pick_m2m_trig_id());
#endif
    accel_mark_idle(ACCEL_GDMA);
    pm_runtime_put(DYAD_PM_GDMA);
    gdma_free_channel(ch);
    if (r < 0) {
        memmove(dst, src, len);
        cpu_fallback_bytes += (uint32_t)len;
    }
    return 0;
}

static uint32_t g_async_gen = 1u;

static int gdma_decode_req(int req_id, uint32_t *gen_out)
{
    if (req_id < 0) return -EINVAL;
    int slot = req_id & 0xff;
    uint32_t gen = ((uint32_t)req_id >> 8) & 0x7fffffu;
    if (slot < 0 || slot >= GDMA_ASYNC_QMAX) return -EINVAL;
    if (gen_out) *gen_out = gen;
    return slot;
}

static void gdma_unpin_req_buffers(void *dst, const void *src, uint8_t pinned)
{
    if (pinned & BIT(0)) (void)mm_unpin_dma(dst);
    if (pinned & BIT(1)) (void)mm_unpin_dma((void *)src);
}

int gdma_async_step(void)
{
    int idx = -1;
    uint32_t f = spin_lock_irqsave(&gdma_lock);
    for (int i = 0; i < GDMA_ASYNC_QMAX; i++) {
        if (async_q[i].state == GDMA_REQ_QUEUED) {
            async_q[i].state = GDMA_REQ_STARTING;
            async_q[i].active_ch = -1;
            idx = i;
            break;
        }
    }
    if (idx < 0) {
        gdma_work_pending = false;
        spin_unlock_irqrestore(&gdma_lock, f);
        return 0;
    }
    void *dst = async_q[idx].dst;
    const void *src = async_q[idx].src;
    size_t len = async_q[idx].len;
    gdma_done_cb_t cb = async_q[idx].cb;
    void *ca = async_q[idx].cb_arg;
    int owner_rg = async_q[idx].owner_rg;
    bool canceled = async_q[idx].cancel_req;
    uint32_t my_gen = async_q[idx].gen;
    spin_unlock_irqrestore(&gdma_lock, f);

    int rc = 0;
    bool used_hw = false;
    if (!canceled && gdma_ready && gdma_can_use(dst, src, len)) {
        int ch = gdma_alloc_channel_rg(owner_rg);
        if (ch >= 0) {
            f = spin_lock_irqsave(&gdma_lock);
            if (async_q[idx].cancel_req) {
                canceled = true;
                spin_unlock_irqrestore(&gdma_lock, f);
                gdma_free_channel(ch);
            } else {
                async_q[idx].active_ch = (int8_t)ch;
                async_q[idx].state = GDMA_REQ_RUNNING_HW;
                spin_unlock_irqrestore(&gdma_lock, f);
                bool ext = is_ext_psram(dst, len) || is_ext_psram(src, len);
#ifndef HOST_TEST
                ktime_t t0 = ktime_get_us();
#endif
                pm_runtime_get(DYAD_PM_GDMA);
                accel_mark_busy(ACCEL_GDMA);
#ifndef HOST_TEST
                extern bool (*g_fi_dma_hook)(void);
                extern void mm_psram_dma_inc(void);
                extern void mm_psram_dma_dec(void);
                extern void mm_psram_dma_add_bytes(size_t bytes);
                extern void mm_psram_dma_sub_bytes(size_t bytes);
                if (g_fi_dma_hook && g_fi_dma_hook()) {
                    rc = -ETIMEDOUT;
                } else {
                    if (ext) { mm_psram_dma_inc(); mm_psram_dma_add_bytes(len); }
                    rc = gdma_mem2mem_xfer(ch, dst, src, len, ext, pick_m2m_trig_id());
                    if (ext) { mm_psram_dma_sub_bytes(len); mm_psram_dma_dec(); }
                }
#else
                rc = gdma_mem2mem_xfer(ch, dst, src, len, ext, pick_m2m_trig_id());
#endif
                accel_mark_idle(ACCEL_GDMA);
                pm_runtime_put(DYAD_PM_GDMA);
#ifndef HOST_TEST
                ktime_t dt = ktime_get_us() - t0;
                extern void (*g_prof_wq_hook)(int hist_id, uint32_t us);
                if (g_prof_wq_hook && dt >= 0) g_prof_wq_hook(3, (uint32_t)dt);
#endif
                /* Confirm hardware stopped before freeing channel or waking cancelers. */
                (void)gdma_periph_stop(ch, GDMA_DIR_RX);
                (void)gdma_periph_stop(ch, GDMA_DIR_TX);
                f = spin_lock_irqsave(&gdma_lock);
                async_q[idx].active_ch = -1;
                canceled = async_q[idx].cancel_req || (rc == -ECANCELED);
                spin_unlock_irqrestore(&gdma_lock, f);
                gdma_free_channel(ch);
                used_hw = true;
            }
        }
    }
    if (!canceled && (!used_hw || rc < 0)) {
        f = spin_lock_irqsave(&gdma_lock);
        if (async_q[idx].cancel_req) {
            canceled = true;
            spin_unlock_irqrestore(&gdma_lock, f);
        } else {
            async_q[idx].state = GDMA_REQ_RUNNING_SW;
            spin_unlock_irqrestore(&gdma_lock, f);
            memmove(dst, src, len);
            cpu_fallback_bytes += (uint32_t)len;
            rc = 0;
            f = spin_lock_irqsave(&gdma_lock);
            canceled = async_q[idx].cancel_req;
            spin_unlock_irqrestore(&gdma_lock, f);
        }
    }

    /* Single-owner teardown: ALWAYS unpin BEFORE signaling completion or invoking cb. */
    uint8_t pinned = 0;
    f = spin_lock_irqsave(&gdma_lock);
    if (!async_q[idx].cleaned) {
        pinned = async_q[idx].pinned;
        async_q[idx].pinned = 0;
        async_q[idx].cleaned = true;
    }
    spin_unlock_irqrestore(&gdma_lock, f);
    if (pinned) gdma_unpin_req_buffers(dst, src, pinned);

    bool fire_cb = false;
    int final_st = canceled ? -ECANCELED : rc;
    bool more = false;
    f = spin_lock_irqsave(&gdma_lock);
    async_q[idx].state = canceled ? GDMA_REQ_CANCELED : GDMA_REQ_DONE;
    async_q[idx].status = final_st;
    if (!canceled) gdma_async_completed++;
    if (cb && !async_q[idx].cb_fired) {
        async_q[idx].cb_fired = true;
        fire_cb = true;
    }
    comp_complete_all(&async_q[idx].done);
    for (int i = 0; i < GDMA_ASYNC_QMAX; i++)
        if (async_q[i].state == GDMA_REQ_QUEUED) { more = true; break; }
    gdma_work_pending = more;
    spin_unlock_irqrestore(&gdma_lock, f);

    if (fire_cb) {
        int handle = (int)((uint32_t)idx | ((my_gen & 0x7fffffu) << 8));
        cb(handle, GDMA_DIR_RX, final_st, ca);
    }
#ifndef HOST_TEST
    {
        extern int hwev_emit(uint32_t src_id, uint32_t data);
        if (final_st < 0 || used_hw)
            (void)hwev_emit(1u /* HWEV_SRC_GDMA */, (uint32_t)((uint16_t)idx | ((uint32_t)(uint16_t)final_st << 16)));
    }
#endif
    return more ? 2 : 1;
}

static void gdma_async_worker(void *arg)
{
    (void)arg;
    /* Bounded batch per wakeup; re-submit if more requests remain queued. */
    int rc = 0;
    for (int i = 0; i < 2; i++) {
        rc = gdma_async_step();
        if (rc != 2) break;
    }
    if (rc == 2) {
        int wr = work_submit(&gdma_async_work, gdma_async_worker, NULL);
        if (wr < 0 && wr != -EALREADY) {
            gdma_async_sync_fallbacks++;
            (void)gdma_async_step();
        }
    }
}

int gdma_memcpy_async(void *dst, const void *src, size_t len, gdma_done_cb_t cb, void *arg)
{
    if (!dst || !src || len == 0) return -EINVAL;
    if (len <= UINT32_MAX && dma_chan_admit_deadline((uint32_t)len, 40000u, 100u, 500000u) < 0)
        return -EBUSY;
    /* Fail closed: never queue an unpinned DMA request. */
    int p0 = mm_pin_dma(dst, len);
    if (p0 < 0) return p0;
    int p1 = mm_pin_dma((void *)src, len);
    if (p1 < 0) {
        (void)mm_unpin_dma(dst);
        return p1;
    }
    uint8_t pinned = BIT(0) | BIT(1);

    int handle = -ENOSPC;
    bool kick = false;
    int rg = current_rgroup();
    uint32_t f = spin_lock_irqsave(&gdma_lock);
    for (int i = 0; i < GDMA_ASYNC_QMAX; i++) {
        if (async_q[i].state == GDMA_REQ_FREE) {
            uint32_t gen = g_async_gen++;
            if (g_async_gen == 0u || g_async_gen > 0x7fffffu) g_async_gen = 1u;
            async_q[i].state = GDMA_REQ_QUEUED;
            async_q[i].dst = dst;
            async_q[i].src = src;
            async_q[i].len = len;
            async_q[i].cb = cb;
            async_q[i].cb_arg = arg;
            async_q[i].status = 0;
            async_q[i].active_ch = -1;
            async_q[i].owner_rg = (int8_t)rg;
            async_q[i].pinned = pinned;
            async_q[i].waiters = 0;
            async_q[i].cancel_req = false;
            async_q[i].cleaned = false;
            async_q[i].cb_fired = false;
            async_q[i].gen = gen;
            comp_reinit(&async_q[i].done);
            gdma_async_submitted++;
            handle = (int)((uint32_t)i | (gen << 8));
            if (!gdma_work_pending) {
                gdma_work_pending = true;
                kick = true;
            }
            break;
        }
    }
    spin_unlock_irqrestore(&gdma_lock, f);
    if (handle < 0) {
        gdma_unpin_req_buffers(dst, src, pinned);
        return handle;
    }
    if (kick) {
        int wr = work_submit(&gdma_async_work, gdma_async_worker, NULL);
        if (wr < 0 && wr != -EALREADY) {
            gdma_async_sync_fallbacks++;
            (void)gdma_async_step();
        }
    }
    return handle;
}

XIP_TEXT int gdma_async_wait(int req_id, ktime_t timeout_us)
{
    uint32_t gen = 0;
    int slot = gdma_decode_req(req_id, &gen);
    if (slot < 0) return slot;
    uint32_t f = spin_lock_irqsave(&gdma_lock);
    if (async_q[slot].state == GDMA_REQ_FREE ||
        (gen != 0u && async_q[slot].gen != gen)) {
        spin_unlock_irqrestore(&gdma_lock, f);
        return -ENOENT;
    }
    if (async_q[slot].waiters < UINT8_MAX) async_q[slot].waiters++;
    spin_unlock_irqrestore(&gdma_lock, f);

    int w = comp_wait_timeout(&async_q[slot].done, timeout_us);
    f = spin_lock_irqsave(&gdma_lock);
    if (async_q[slot].waiters > 0) async_q[slot].waiters--;
    if (w < 0) {
        spin_unlock_irqrestore(&gdma_lock, f);
        return w;
    }
    if (gen != 0u && async_q[slot].gen != gen) {
        spin_unlock_irqrestore(&gdma_lock, f);
        return -ENOENT;
    }
    int st = async_q[slot].status;
    if (async_q[slot].waiters == 0 &&
        (async_q[slot].state == GDMA_REQ_DONE || async_q[slot].state == GDMA_REQ_CANCELED)) {
        async_q[slot].state = GDMA_REQ_FREE;
        async_q[slot].gen = 0;
    }
    spin_unlock_irqrestore(&gdma_lock, f);
    return st;
}

XIP_TEXT int gdma_async_cancel(int req_id)
{
    uint32_t gen = 0;
    int slot = gdma_decode_req(req_id, &gen);
    if (slot < 0) return slot;
    void *dst = NULL;
    const void *src = NULL;
    uint8_t pinned = 0;
    gdma_done_cb_t cb = NULL;
    void *ca = NULL;
    bool fire_cb = false;
    uint32_t f = spin_lock_irqsave(&gdma_lock);
    if (async_q[slot].state == GDMA_REQ_FREE ||
        (gen != 0u && async_q[slot].gen != gen)) {
        spin_unlock_irqrestore(&gdma_lock, f);
        return -ENOENT;
    }
    if (async_q[slot].state == GDMA_REQ_QUEUED) {
        async_q[slot].state = GDMA_REQ_CANCELED;
        async_q[slot].cancel_req = true;
        async_q[slot].status = -ECANCELED;
        gdma_async_canceled++;
        dst = async_q[slot].dst;
        src = async_q[slot].src;
        if (!async_q[slot].cleaned) {
            pinned = async_q[slot].pinned;
            async_q[slot].pinned = 0;
            async_q[slot].cleaned = true;
        }
        if (async_q[slot].cb && !async_q[slot].cb_fired) {
            async_q[slot].cb_fired = true;
            cb = async_q[slot].cb;
            ca = async_q[slot].cb_arg;
            fire_cb = true;
        }
        spin_unlock_irqrestore(&gdma_lock, f);
        /* Unpin BEFORE waking waiters or firing callback. */
        if (pinned) gdma_unpin_req_buffers(dst, src, pinned);
        comp_complete_all(&async_q[slot].done);
        if (fire_cb) cb(req_id, GDMA_DIR_RX, -ECANCELED, ca);
        /* Reclaim slot immediately when no waiter holds a reference. */
        f = spin_lock_irqsave(&gdma_lock);
        if (async_q[slot].state == GDMA_REQ_CANCELED &&
            (gen == 0u || async_q[slot].gen == gen) &&
            async_q[slot].waiters == 0) {
            async_q[slot].state = GDMA_REQ_FREE;
            async_q[slot].gen = 0;
        }
        spin_unlock_irqrestore(&gdma_lock, f);
        return 0;
    }
    if (async_q[slot].state == GDMA_REQ_STARTING ||
        async_q[slot].state == GDMA_REQ_RUNNING_HW ||
        async_q[slot].state == GDMA_REQ_RUNNING_SW) {
        async_q[slot].cancel_req = true;
        gdma_async_canceled++;
        int8_t ch = async_q[slot].active_ch;
        if (async_q[slot].waiters < UINT8_MAX) async_q[slot].waiters++;
        spin_unlock_irqrestore(&gdma_lock, f);
        int stop_err = 0;
        if (ch >= 0 && ch < GDMA_MAX_CH) {
            int r0 = gdma_periph_stop(ch, GDMA_DIR_RX);
            int r1 = gdma_periph_stop(ch, GDMA_DIR_TX);
            if (r0 < 0) stop_err = r0;
            else if (r1 < 0) stop_err = r1;
        }
        /* Wait for gdma_async_step() to exit HW/SW copy and unpin buffers. */
        int wr = comp_wait_timeout(&async_q[slot].done, 200000);
        f = spin_lock_irqsave(&gdma_lock);
        if (async_q[slot].waiters > 0) async_q[slot].waiters--;
        if (wr >= 0 && async_q[slot].waiters == 0 &&
            (gen == 0u || async_q[slot].gen == gen) &&
            (async_q[slot].state == GDMA_REQ_DONE || async_q[slot].state == GDMA_REQ_CANCELED)) {
            async_q[slot].state = GDMA_REQ_FREE;
            async_q[slot].gen = 0;
        }
        spin_unlock_irqrestore(&gdma_lock, f);
        if (stop_err < 0) return stop_err;
        return (wr < 0) ? wr : 0;
    }
    spin_unlock_irqrestore(&gdma_lock, f);
    return -ENOENT;
}

void gdma_get_stats(struct gdma_stats *out)
{
    if (!out) return;
    uint32_t f = spin_lock_irqsave(&gdma_lock);
    out->tx_alloc_mask = tx_alloc_mask;
    out->rx_alloc_mask = rx_alloc_mask;
    out->periph_tx_mask = periph_tx_mask;
    out->periph_rx_mask = periph_rx_mask;
    out->sram_bytes = gdma_sram_bytes;
    out->psram_bytes = gdma_psram_bytes;
    out->psram2psram_bytes = gdma_psram2psram_bytes;
    out->periph_bytes = gdma_periph_bytes;
    out->cpu_fallback_bytes = cpu_fallback_bytes;
    out->bounce_ops = gdma_bounce_ops;
    out->async_submitted = gdma_async_submitted;
    out->async_completed = gdma_async_completed;
    out->async_canceled = gdma_async_canceled;
    out->async_sync_fallbacks = gdma_async_sync_fallbacks;
    out->irqs = gdma_irqs;
    out->timeouts = gdma_timeouts;
    out->errors = gdma_errors;
    memcpy(out->ch_tx_bytes, ch_tx_bytes, sizeof(ch_tx_bytes));
    memcpy(out->ch_rx_bytes, ch_rx_bytes, sizeof(ch_rx_bytes));
    out->sram_ready = gdma_ready;
    out->psram_ready = gdma_psram_ready;
    out->psram2psram_ready = gdma_psram2psram_ready;
    out->m2m_trig_id = m2m_trig_id;
    out->irq_channels = gdma_irq_channels;
    spin_unlock_irqrestore(&gdma_lock, f);
}

XIP_TEXT int gdma_format_stats(char *buf, size_t n)
{
    struct gdma_stats st;
    gdma_get_stats(&st);
    return snprintf(buf, n,
        "channels=%u irq_ch=%u tx_mask=0x%x rx_mask=0x%x m2m_trig=%u sram_ready=%u psram_ready=%u p2p_ready=%u\n"
        "sram_bytes=%u psram_bytes=%u p2p_bytes=%u periph_bytes=%u fallback_bytes=%u bounce=%u\n"
        "async sub=%u ok=%u can=%u sync_fb=%u irqs=%u timeouts=%u errors=%u\n",
        (unsigned)GDMA_MAX_CH, (unsigned)st.irq_channels,
        (unsigned)st.tx_alloc_mask, (unsigned)st.rx_alloc_mask,
        (unsigned)st.m2m_trig_id, st.sram_ready ? 1u : 0u,
        st.psram_ready ? 1u : 0u, st.psram2psram_ready ? 1u : 0u,
        (unsigned)st.sram_bytes, (unsigned)st.psram_bytes, (unsigned)st.psram2psram_bytes,
        (unsigned)st.periph_bytes, (unsigned)st.cpu_fallback_bytes, (unsigned)st.bounce_ops,
        (unsigned)st.async_submitted, (unsigned)st.async_completed, (unsigned)st.async_canceled,
        (unsigned)st.async_sync_fallbacks,
        (unsigned)st.irqs, (unsigned)st.timeouts, (unsigned)st.errors);
}

static ssize_t gdma_read(void *priv, struct vfs_file *f, void *buf, size_t n)
{
    (void)priv;
    if (!buf || f->pos > 0) return 0;
    int len = gdma_format_stats(buf, n);
    if (len < 0) return len;
    len = (int)MIN((size_t)len, n ? n - 1 : 0);
    f->pos += len;
    return len;
}

#include <uapi/dyad/ioctl.h>

int gdma_bench_concurrent(size_t bytes, uint32_t *out_us);
static struct dyad_dma_chan_handle *g_dma_handles;
static struct mutex gdma_handle_lock;
static int gdma_handle_ioctl(uint32_t cmd, struct dyad_gdma_req *r);

static XIP_TEXT int gdma_ioctl(void *priv, struct vfs_file *f, uint32_t cmd, void *arg)
{
    (void)priv; (void)f;
    if (!arg) return -EINVAL;
    struct dyad_gdma_req *r = arg;
    if (cmd == DYAD_GDMA_ADMIT)
        return dma_chan_admit_deadline(r->bytes, r->bw_kbps, r->queue_wait_us, r->deadline_us);
    if (cmd == DYAD_GDMA_ASYNC_BENCH) {
        uint32_t us = 0;
        int rc = gdma_bench_concurrent(r->bytes, &us);
        r->descs_done = us;
        return rc;
    }
    if (cmd == DYAD_GDMA_CANCEL)
        return gdma_async_cancel(r->req_id);
    if (r->ch >= GDMA_MAX_CH) return -EINVAL;
    int rc = mutex_lock_timeout(&gdma_handle_lock, 0);
    if (rc < 0) return rc;
    rc = gdma_handle_ioctl(cmd, r);
    mutex_unlock(&gdma_handle_lock);
    return rc;
}

static XIP_TEXT int gdma_handle_ioctl(uint32_t cmd, struct dyad_gdma_req *r)
{
    if (!g_dma_handles) {
        g_dma_handles = kzalloc(sizeof(*g_dma_handles) * GDMA_MAX_CH, MEM_INTERNAL);
        if (!g_dma_handles) return -ENOMEM;
        for (uint8_t i = 0; i < GDMA_MAX_CH; i++) g_dma_handles[i].ch = i;
    }
    struct dyad_dma_chan_handle *h = &g_dma_handles[r->ch];
    switch (cmd) {
    case DYAD_GDMA_CHAIN: {
        uint32_t n = r->ndesc ? r->ndesc : 1u;
        if (n > 8u || r->bytes % n) return -EINVAL;
        struct dyad_dma_chain_desc chain[8];
        uintptr_t addrs[8]; uint32_t lens[8];
        uint32_t chunk = r->bytes ? (r->bytes / n) : 64u;
        if (chunk == 0u || chunk > 4064u) return -EINVAL;
        size_t alloc_sz = (size_t)chunk * n;
        uint8_t *buf = kzalloc(alloc_sz, MEM_INTERNAL | MEM_DMA);
        if (!buf) return -ENOMEM;
        for (uint32_t i = 0; i < n; i++) { addrs[i] = (uintptr_t)(buf + i * chunk); lens[i] = chunk; }
        int built = dma_chain_build(chain, 8u, addrs, lens, n, r->flag != 0u);
        if (built < 0) { kfree(buf); return built; }
        extern int dma_validate_chain(const void *descs, uint32_t count, size_t max_chunk, size_t align, size_t *total_out);
        struct { uintptr_t a; size_t l; uint32_t nxt; } chk[8];
        for (int i = 0; i < built; i++) {
            chk[i].a = chain[i].addr; chk[i].l = chain[i].len;
            chk[i].nxt = (chain[i].next == 0xffffu) ? UINT32_MAX : chain[i].next;
        }
        size_t tot = 0;
        int vrc = dma_validate_chain(chk, (uint32_t)built, 4064u, 4u, &tot);
        kfree(buf);
        if (vrc < 0) return vrc;
        h->total_bytes = (uint32_t)tot;
        h->done_bytes = h->done_descs = 0;
        r->descs_done = (uint32_t)built;
        return built;
    }
    case DYAD_GDMA_PROGRESS:
        return dma_chan_progress(h, &r->residue, &r->descs_done);
    case DYAD_GDMA_QUARANTINE:
        return dma_chan_quarantine(h, r->flag != 0u);
    case DYAD_GDMA_PAUSE:
        return dma_chan_pause_resume(h, r->flag != 0u);
    case DYAD_GDMA_HANDOFF: {
        uint8_t dst_ch = (uint8_t)((r->ch + 1u) % GDMA_MAX_CH);
        uint32_t sz = r->bytes ? r->bytes : 64u;
        if (sz > 4064u) return -EINVAL;
        uint8_t *buf = kzalloc(sz, MEM_INTERNAL | MEM_DMA);
        if (!buf) return -ENOMEM;
        int rc = dma_handoff_buf(h, &g_dma_handles[dst_ch], (uintptr_t)buf, sz);
        kfree(buf);
        return rc;
    }
    case DYAD_GDMA_PERIOD:
        h->period_bytes = r->period_bytes;
        return dma_period_check(h, r->bytes);
    case DYAD_GDMA_CFG_EXT: {
        /* r->flag: 0=set burst/affinity/bounce/persistent (packed in r->bytes),
         * 1=consume bw token (r->bw_kbps), 2=reserve desc pool (r->ndesc),
         * 3=query error/contention/tokens/pool, 4=classify & record error (r->bytes). */
        static uint32_t g_dma_tokens[GDMA_MAX_CH];
        static uint16_t g_dma_pool_resv[GDMA_MAX_CH];
        static uint32_t g_dma_err_cnt[GDMA_MAX_CH];
        if (r->flag == 0u) {
            uint8_t burst = (uint8_t)(r->bytes & 0xffu);
            uint8_t aff = (uint8_t)((r->bytes >> 8) & 0x03u);
            uint8_t bpol = (uint8_t)((r->bytes >> 16) & 0x03u);
            uint8_t pers = (uint8_t)((r->bytes >> 24) & 0x01u);
            if (burst != 0u && burst != 16u && burst != 32u) return -EINVAL;
            if (aff > 1u || bpol > 2u) return -EINVAL;
            uint32_t fl = spin_lock_irqsave(&gdma_lock);
            h->burst_len = burst;
            h->affinity = aff;
            h->bounce_pol = bpol;
            h->persistent = pers;
            if (burst == 32u)
                REG_SET_BIT(GDMA_OUT_CONF0(r->ch), BIT(5)); /* enable burst mode */
            else
                REG_CLR_BIT(GDMA_OUT_CONF0(r->ch), BIT(5));
            r->descs_done = ((uint32_t)h->burst_len) | ((uint32_t)h->affinity << 8) | ((uint32_t)h->bounce_pol << 16);
            spin_unlock_irqrestore(&gdma_lock, fl);
            return 0;
        }
        if (r->flag == 1u) {
            uint32_t budget = r->period_bytes ? r->period_bytes : 40000u; /* kbps ceiling */
            uint32_t fl = spin_lock_irqsave(&gdma_lock);
            if (r->bw_kbps > budget || g_dma_tokens[r->ch] > budget - r->bw_kbps) {
                spin_unlock_irqrestore(&gdma_lock, fl);
                return -EBUSY;
            }
            g_dma_tokens[r->ch] += r->bw_kbps;
            r->residue = budget - g_dma_tokens[r->ch];
            spin_unlock_irqrestore(&gdma_lock, fl);
            return 0;
        }
        if (r->flag == 2u) {
            if (r->ndesc > 16u) return -ENOSPC;
            uint32_t fl = spin_lock_irqsave(&gdma_lock);
            g_dma_pool_resv[r->ch] = (uint16_t)r->ndesc;
            r->descs_done = g_dma_pool_resv[r->ch];
            spin_unlock_irqrestore(&gdma_lock, fl);
            return 0;
        }
        if (r->flag == 3u) {
            uint32_t fl = spin_lock_irqsave(&gdma_lock);
            r->residue = g_dma_tokens[r->ch];
            r->descs_done = ((uint32_t)h->last_err) | ((uint32_t)g_dma_pool_resv[r->ch] << 8) | (g_dma_err_cnt[r->ch] << 16);
            spin_unlock_irqrestore(&gdma_lock, fl);
            return (int)gdma_active_count();
        }
        if (r->flag == 4u) {
            uint32_t fl = spin_lock_irqsave(&gdma_lock);
            h->last_err = (uint8_t)(r->bytes & 0xffu);
            if (h->last_err) g_dma_err_cnt[r->ch]++;
            r->descs_done = g_dma_err_cnt[r->ch];
            spin_unlock_irqrestore(&gdma_lock, fl);
            return 0;
        }
        return -EINVAL;
    }
    default:
        return -ENOTTY;
    }
}

static const struct dev_ops gdma_ops = { .read = gdma_read, .ioctl = gdma_ioctl };

static int gdma_dev_init(void)
{
    mutex_init(&gdma_handle_lock);
    for (int i = 0; i < GDMA_MAX_CH; i++) {
        comp_init(&rx_done[i]);
        comp_init(&tx_done[i]);
    }
    for (int i = 0; i < GDMA_ASYNC_QMAX; i++)
        comp_init(&async_q[i].done);
    if (CONFIG_VERIFIED_GDMA) {
        static uint8_t src[128] __aligned(32) DRAM_ATTR;
        static uint8_t dst[128] __aligned(32) DRAM_ATTR;
        for (unsigned i = 0; i < sizeof(src); i++) src[i] = (uint8_t)(i * 17u + 3u);
        memset(dst, 0, sizeof(dst));

        pm_runtime_get(DYAD_PM_GDMA);
        REG_SET_BIT(SYSTEM_PERIP_CLK_EN1_REG, SYSTEM_CLK_EN_DMA);
        REG_SET_BIT(SYSTEM_PERIP_RST_EN1_REG, SYSTEM_CLK_EN_DMA);
        memw();
        REG_CLR_BIT(SYSTEM_PERIP_RST_EN1_REG, SYSTEM_CLK_EN_DMA);
        memw();
        REG_SET_BIT(GDMA_MISC_CONF_REG, BIT(0) | BIT(1));
        memw();
        REG_CLR_BIT(GDMA_MISC_CONF_REG, BIT(0) | BIT(1));
        REG_SET_BIT(GDMA_MISC_CONF_REG, BIT(4));
        memw();

        /* Attach IRQs for all 5 RX and all 5 TX channels */
        static const char *const rx_names[GDMA_MAX_CH] = {
            "gdma_rx0", "gdma_rx1", "gdma_rx2", "gdma_rx3", "gdma_rx4"
        };
        static const char *const tx_names[GDMA_MAX_CH] = {
            "gdma_tx0", "gdma_tx1", "gdma_tx2", "gdma_tx3", "gdma_tx4"
        };
        uint8_t attached = 0;
        for (int i = 0; i < GDMA_MAX_CH; i++) {
            if (irq_attach_ex(0, ETS_DMA_IN_CH0_SOURCE + i, CPU_INT_GDMA, rx_names[i],
                              gdma_rx_isr, NULL, (void *)(uintptr_t)i) == 0)
                attached++;
            if (irq_attach_ex(0, ETS_DMA_OUT_CH0_SOURCE + i, CPU_INT_PERIPH_HI, tx_names[i],
                              gdma_tx_isr, NULL, (void *)(uintptr_t)i) == 0)
                attached++;
        }
        gdma_irq_channels = attached;

        m2m_trig_id = pick_m2m_trig_id();
        int r = gdma_mem2mem_xfer(0, dst, src, sizeof(src), false, m2m_trig_id);
        bool match = (memcmp(src, dst, sizeof(src)) == 0);
        gdma_ready = (r == 0) && match;
        if (gdma_ready) {
            klog_info("gdma", "SRAM copy self-test passed (m2m_trig=%u irq_ch=%u)",
                      (unsigned)m2m_trig_id, (unsigned)gdma_irq_channels);
        } else {
            klog_warn("gdma", "SRAM self-test failed (r=%d match=%d trig=%u ir=0x%x or=0x%x)",
                      r, (int)match, (unsigned)m2m_trig_id,
                      (unsigned)REG_READ(GDMA_IN_INT_RAW(0)),
                      (unsigned)REG_READ(GDMA_OUT_INT_RAW(0)));
        }

        if (gdma_ready && psram_size() >= 2048u) {
            uint8_t *ps1 = kmemalign(32u, sizeof(src), MEM_PSRAM);
            uint8_t *ps2 = kmemalign(32u, sizeof(src), MEM_PSRAM);
            if (ps1) {
                memset(dst, 0x5a, sizeof(dst));
                int rp = gdma_mem2mem_xfer(0, ps1, src, sizeof(src), true, m2m_trig_id);
                if (rp == 0) rp = gdma_mem2mem_xfer(0, dst, ps1, sizeof(src), true, m2m_trig_id);
                gdma_psram_ready = (rp == 0) && memcmp(src, dst, sizeof(src)) == 0;
                if (gdma_psram_ready && ps2) {
                    memset(ps2, 0, sizeof(src));
                    int p2p = gdma_mem2mem_xfer(0, ps2, ps1, sizeof(src), true, m2m_trig_id);
                    gdma_psram2psram_ready = (p2p == 0) && memcmp(ps1, ps2, sizeof(src)) == 0;
                }
                if (ps2) kfree(ps2);
                kfree(ps1);
                klog_info("gdma", "PSRAM DMA self-test %s (p2p=%s)",
                          gdma_psram_ready ? "passed" : "fallback",
                          gdma_psram2psram_ready ? "passed" : "fallback");
            }
        }
        pm_runtime_put(DYAD_PM_GDMA);
    }
    return dev_register("gdma", &gdma_ops, NULL, DEV_F_LOCAL_ONLY);
}
driver_initcall(gdma_dev_init);

int gdma_bench_concurrent(size_t bytes, uint32_t *out_us)
{
    if (bytes < 64u || bytes > 1024u) bytes = 256u;
    uint8_t *a = kmemalign(32u, bytes, MEM_INTERNAL | MEM_DMA);
    uint8_t *b = kmemalign(32u, bytes, MEM_INTERNAL | MEM_DMA);
    uint8_t *c = kmemalign(32u, bytes, MEM_INTERNAL | MEM_DMA);
    uint8_t *d = kmemalign(32u, bytes, MEM_INTERNAL | MEM_DMA);
    if (!a || !b || !c || !d) { kfree(a); kfree(b); kfree(c); kfree(d); return -ENOMEM; }
    for (size_t i = 0; i < bytes; i++) {
        a[i] = (uint8_t)(i ^ 0x5au);
        c[i] = (uint8_t)(i ^ 0xa5u);
    }
    memset(b, 0, bytes);
    memset(d, 0, bytes);
    uint32_t dma_before = gdma_sram_bytes;
    uint32_t fallback_before = cpu_fallback_bytes;
    uint32_t submitted_before = gdma_async_submitted;
    uint32_t completed_before = gdma_async_completed;
    int sync_rc = gdma_memcpy(b, a, bytes);
    if (sync_rc < 0 || memcmp(b, a, bytes) != 0) {
        kfree(a); kfree(b); kfree(c); kfree(d);
        return sync_rc < 0 ? sync_rc : -EIO;
    }
    memset(b, 0, bytes);
    ktime_t t0 = ktime_get_us();
    int r1 = gdma_memcpy_async(b, a, bytes, NULL, NULL);
    int r2 = gdma_memcpy_async(d, c, bytes, NULL, NULL);
    int w1 = 0, w2 = 0;
    if (r1 >= 0) {
        w1 = gdma_async_wait(r1, 50000);
        if (w1 < 0) (void)gdma_async_cancel(r1);
    }
    if (r2 >= 0) {
        w2 = gdma_async_wait(r2, 50000);
        if (w2 < 0) (void)gdma_async_cancel(r2);
    }
    ktime_t dt = ktime_get_us() - t0;
    if (out_us) *out_us = (dt >= 0) ? (uint32_t)dt : 0u;
    bool match = gdma_sram_bytes - dma_before >= 3u * bytes &&
                 cpu_fallback_bytes == fallback_before &&
                 gdma_async_submitted - submitted_before >= 2u &&
                 gdma_async_completed - completed_before >= 2u &&
                 r1 >= 0 && r2 >= 0 && w1 >= 0 && w2 >= 0 &&
                 memcmp(a, b, bytes) == 0 && memcmp(c, d, bytes) == 0;
    /* The heap defers freeing any buffer still pinned by a timed-out request. */
    kfree(a);
    kfree(b);
    kfree(c);
    kfree(d);
    return match ? 0 : -EIO;
}
