/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Bare-metal kernel diagnostics and unified hardware event stream (/dev/events).
 * All functions are placed in .flash.text/.flash.rodata via kernel.ld (zero IRAM cost). */
#include <dyad/kernel.h>
#include <dyad/sys_diag.h>
#include <dyad/sync.h>
#include <dyad/time.h>
#include <dyad/dev.h>
#include <dyad/mm.h>
#include <dyad/irq.h>
#include <dyad/io_async.h>
#include <uapi/dyad/ioctl.h>

/* ---- Lock-order / self-deadlock detector ---- */
struct lockdep_entry {
    const char *name;
    uint8_t     rank;
};

static struct lockdep_entry g_ld_stack[CONFIG_MAX_CORES][LOCKDEP_MAX_DEPTH];
static uint8_t  g_ld_depth[CONFIG_MAX_CORES];
static volatile uint32_t g_ld_inversions = 0;
static volatile uint32_t g_ld_self_dl = 0;
static volatile uint32_t g_ld_overflows = 0;
static volatile uint32_t g_ld_bad_releases = 0;
static char g_ld_last_pair[64];
static spinlock_t g_diag_lock = SPINLOCK_INIT;

void lockdep_init(void)
{
    memset(g_ld_stack, 0, sizeof(g_ld_stack));
    memset(g_ld_depth, 0, sizeof(g_ld_depth));
    g_ld_inversions = 0;
    g_ld_self_dl = 0;
    g_ld_overflows = 0;
    g_ld_bad_releases = 0;
    g_ld_last_pair[0] = '\0';
}

void lockdep_acquire(const char *name, uint8_t rank)
{
    if (!name) return;
    uint32_t irq = arch_irq_save();
    int c = cpu_id();
    if (c < 0 || c >= CONFIG_MAX_CORES) c = 0;
    uint8_t d = g_ld_depth[c];
    for (uint8_t i = 0; i < d; i++) {
        if (g_ld_stack[c][i].name == name ||
            (g_ld_stack[c][i].name && strcmp(g_ld_stack[c][i].name, name) == 0)) {
            uint32_t f = spin_lock_irqsave(&g_diag_lock);
            g_ld_self_dl++;
            snprintf(g_ld_last_pair, sizeof(g_ld_last_pair), "%s->%s(SELF)", name, name);
            spin_unlock_irqrestore(&g_diag_lock, f);
            break;
        }
    }
    if (d > 0u && rank <= g_ld_stack[c][d - 1u].rank) {
        const char *prev = g_ld_stack[c][d - 1u].name ? g_ld_stack[c][d - 1u].name : "?";
        uint32_t f = spin_lock_irqsave(&g_diag_lock);
        g_ld_inversions++;
        snprintf(g_ld_last_pair, sizeof(g_ld_last_pair), "%s(%u)->%s(%u)",
                 prev, (unsigned)g_ld_stack[c][d - 1u].rank, name, (unsigned)rank);
        spin_unlock_irqrestore(&g_diag_lock, f);
    }
    if (d < LOCKDEP_MAX_DEPTH) {
        g_ld_stack[c][d].name = name;
        g_ld_stack[c][d].rank = rank;
        g_ld_depth[c] = (uint8_t)(d + 1u);
    } else {
        __sync_fetch_and_add(&g_ld_overflows, 1u);
    }
    arch_irq_restore(irq);
}

void lockdep_release(const char *name)
{
    if (!name) return;
    uint32_t irq = arch_irq_save();
    int c = cpu_id();
    if (c < 0 || c >= CONFIG_MAX_CORES) c = 0;
    uint8_t d = g_ld_depth[c];
    if (d == 0u) {
        __sync_fetch_and_add(&g_ld_bad_releases, 1u);
        arch_irq_restore(irq);
        return;
    }
    for (int i = (int)d - 1; i >= 0; i--) {
        if (g_ld_stack[c][i].name == name ||
            (g_ld_stack[c][i].name && strcmp(g_ld_stack[c][i].name, name) == 0)) {
            for (int j = i; j < (int)d - 1; j++)
                g_ld_stack[c][j] = g_ld_stack[c][j + 1];
            g_ld_depth[c] = (uint8_t)(d - 1u);
            arch_irq_restore(irq);
            return;
        }
    }
    __sync_fetch_and_add(&g_ld_bad_releases, 1u);
    arch_irq_restore(irq);
}

uint32_t lockdep_inversions(void)     { return g_ld_inversions; }
uint32_t lockdep_self_deadlocks(void) { return g_ld_self_dl; }
uint32_t lockdep_overflows(void)      { return g_ld_overflows; }
uint32_t lockdep_bad_releases(void)   { return g_ld_bad_releases; }
const char *lockdep_last_pair(void)   { return g_ld_last_pair[0] ? g_ld_last_pair : "none"; }

/* ---- Stack high-water watchdog ---- */
void stack_paint(void *base, size_t bytes)
{
    if (!base || bytes < 4u) return;
    uint32_t *p = (uint32_t *)base;
    size_t words = bytes / 4u;
    for (size_t i = 0; i < words; i++) p[i] = STACK_CANARY_WORD;
}

size_t stack_hwm_bytes(const void *base, size_t bytes)
{
    if (!base || bytes < 4u) return 0u;
    const uint32_t *p = (const uint32_t *)base;
    size_t words = bytes / 4u;
    size_t unused = 0u;
    /* Downward-growing stack: unused prefix starts at base */
    while (unused < words && p[unused] == STACK_CANARY_WORD) unused++;
    return (words - unused) * 4u;
}

bool stack_canary_ok(const void *base, size_t bytes)
{
    if (!base || bytes < 4u) return false;
    return ((const uint32_t *)base)[0] == STACK_CANARY_WORD;
}

/* ---- Hard-ISR IRAM boundary verifier ---- */
static volatile uint32_t g_isr_iram_violations = 0;
#ifndef HOST_TEST
extern char _iram_start[];
extern char _iram_end[];
#endif

bool irq_verify_iram_addr(uintptr_t fn_addr)
{
    if (fn_addr == 0u) {
        __sync_fetch_and_add(&g_isr_iram_violations, 1u);
        return false;
    }
#ifdef HOST_TEST
    bool ok = (fn_addr >= (uintptr_t)0x40374000u && fn_addr < (uintptr_t)0x403e0000u);
    if (!ok) __sync_fetch_and_add(&g_isr_iram_violations, 1u);
    return ok;
#else
    uintptr_t lo = (uintptr_t)_iram_start;
    uintptr_t hi = (uintptr_t)_iram_end;
    bool ok = (lo > 0u && hi > lo)
              ? (fn_addr >= lo && fn_addr < hi)
              : (fn_addr >= 0x40374000u && fn_addr < 0x403e0000u);
    if (!ok) {
        __sync_fetch_and_add(&g_isr_iram_violations, 1u);
    }
    return ok;
#endif
}

uint32_t irq_iram_violations(void) { return g_isr_iram_violations; }

/* ---- External Quad-PSRAM DMA contention tracker ---- */
static volatile uint32_t g_psram_dma_active = 0;
static volatile uint32_t g_psram_dma_bytes = 0;

void mm_psram_dma_inc(void) { __sync_fetch_and_add(&g_psram_dma_active, 1u); }
void mm_psram_dma_dec(void)
{
    uint32_t v;
    do {
        v = g_psram_dma_active;
        if (v == 0u) return;
    } while (!__sync_bool_compare_and_swap(&g_psram_dma_active, v, v - 1u));
}
void mm_psram_dma_add_bytes(size_t bytes)
{
    uint32_t add = (bytes > UINT32_MAX) ? UINT32_MAX : (uint32_t)bytes;
    uint32_t v;
    do {
        v = g_psram_dma_bytes;
        uint32_t nv = (add > UINT32_MAX - v) ? UINT32_MAX : (v + add);
        if (__sync_bool_compare_and_swap(&g_psram_dma_bytes, v, nv)) return;
    } while (1);
}
void mm_psram_dma_sub_bytes(size_t bytes)
{
    uint32_t sub = (bytes > UINT32_MAX) ? UINT32_MAX : (uint32_t)bytes;
    uint32_t v;
    do {
        v = g_psram_dma_bytes;
        uint32_t nv = (v > sub) ? (v - sub) : 0u;
        if (__sync_bool_compare_and_swap(&g_psram_dma_bytes, v, nv)) return;
    } while (1);
}
uint32_t mm_psram_dma_active(void) { return g_psram_dma_active; }
uint32_t mm_psram_dma_bytes(void)  { return g_psram_dma_bytes; }

/* ---- Unified monotonic hardware event ring (/dev/events) ---- */
#define SYSEV_RING 32u

static struct sysev_record g_ev_ring[SYSEV_RING];
static uint32_t g_ev_head = 0;
static uint32_t g_ev_tail = 0;
static uint32_t g_ev_count = 0;
static uint32_t g_ev_seq = 1;
static uint32_t g_ev_dropped = 0;
static uint32_t g_ev_total = 0;
static spinlock_t g_ev_lock = SPINLOCK_INIT;

#define SYSEV_SUB_MAX  4u
#define SYSEV_SUB_RING 8u
struct sysev_sub {
    uint8_t  used;
    uint8_t  ovf_policy;
    uint8_t  flags;
    uint8_t  head, tail, count;
    uint32_t src_mask;
    uint32_t dropped;
    uint32_t hit_count;
    uint64_t last_ts_us;
    struct sysev_record ring[SYSEV_SUB_RING];
};
static struct sysev_sub *g_ev_subs = NULL; /* lazy heap-allocated (4 B BSS) */

void sysev_init(void)
{
    uint32_t f = spin_lock_irqsave(&g_ev_lock);
    memset(g_ev_ring, 0, sizeof(g_ev_ring));
    g_ev_head = g_ev_tail = g_ev_count = 0u;
    g_ev_seq = 1u;
    g_ev_dropped = 0u;
    g_ev_total = 0u;
    struct sysev_sub *old = g_ev_subs;
    g_ev_subs = NULL;
    spin_unlock_irqrestore(&g_ev_lock, f);
    if (old) kfree(old);
}

static void sysev_fanout_locked(const struct sysev_record *rec)
{
    if (!g_ev_subs) return;
    for (uint32_t i = 0; i < SYSEV_SUB_MAX; i++) {
        struct sysev_sub *s = &g_ev_subs[i];
        if (!s->used) continue;
        if (s->src_mask && !(s->src_mask & (1u << (rec->src_id & 31u)))) continue;
        s->hit_count++;
        s->last_ts_us = rec->ts_us;
        if (s->flags & SYSEV_SUB_COUNTER) continue;
        if (s->count >= SYSEV_SUB_RING) {
            s->dropped++;
            if (s->ovf_policy == SYSEV_OVF_DROP_NEWEST) continue;
            s->tail = (uint8_t)((s->tail + 1u) % SYSEV_SUB_RING);
            s->count--;
        }
        s->ring[s->head] = *rec;
        s->head = (uint8_t)((s->head + 1u) % SYSEV_SUB_RING);
        s->count++;
    }
}

void sysev_push(uint32_t src_id, uint32_t data)
{
    lockdep_acquire("ev_lock", 50u);
    uint32_t f = spin_lock_irqsave(&g_ev_lock);
    /* Sample timestamp under lock so sequence order and timestamps stay monotonic */
    uint64_t ts = (uint64_t)ktime_get_us();
    if (g_ev_count >= SYSEV_RING) {
        /* Overwrite oldest record and count explicit loss */
        g_ev_tail = (g_ev_tail + 1u) % SYSEV_RING;
        g_ev_count--;
        g_ev_dropped++;
    }
    struct sysev_record rec = { .seq = g_ev_seq++, .src_id = src_id, .data = data, .ts_us = ts };
    g_ev_ring[g_ev_head] = rec;
    g_ev_head = (g_ev_head + 1u) % SYSEV_RING;
    g_ev_count++;
    g_ev_total++;
    sysev_fanout_locked(&rec);
    spin_unlock_irqrestore(&g_ev_lock, f);
    lockdep_release("ev_lock");
}

bool sysev_peek(struct sysev_record *out)
{
    if (!out) return false;
    bool ok = false;
    lockdep_acquire("ev_lock", 50u);
    uint32_t f = spin_lock_irqsave(&g_ev_lock);
    if (g_ev_count > 0u) {
        *out = g_ev_ring[g_ev_tail];
        ok = true;
    }
    spin_unlock_irqrestore(&g_ev_lock, f);
    lockdep_release("ev_lock");
    return ok;
}

void sysev_pop(void)
{
    lockdep_acquire("ev_lock", 50u);
    uint32_t f = spin_lock_irqsave(&g_ev_lock);
    if (g_ev_count > 0u) {
        g_ev_tail = (g_ev_tail + 1u) % SYSEV_RING;
        g_ev_count--;
    }
    spin_unlock_irqrestore(&g_ev_lock, f);
    lockdep_release("ev_lock");
}

bool sysev_pop_if_seq(uint32_t seq)
{
    bool popped = false;
    lockdep_acquire("ev_lock", 50u);
    uint32_t f = spin_lock_irqsave(&g_ev_lock);
    if (g_ev_count > 0u && g_ev_ring[g_ev_tail].seq == seq) {
        g_ev_tail = (g_ev_tail + 1u) % SYSEV_RING;
        g_ev_count--;
        popped = true;
    }
    spin_unlock_irqrestore(&g_ev_lock, f);
    lockdep_release("ev_lock");
    return popped;
}

int sysev_read(struct sysev_record *out, int max_out)
{
    if (!out || max_out <= 0) return -EINVAL;
    int got = 0;
    lockdep_acquire("ev_lock", 50u);
    uint32_t f = spin_lock_irqsave(&g_ev_lock);
    while (got < max_out && g_ev_count > 0u) {
        out[got++] = g_ev_ring[g_ev_tail];
        g_ev_tail = (g_ev_tail + 1u) % SYSEV_RING;
        g_ev_count--;
    }
    spin_unlock_irqrestore(&g_ev_lock, f);
    lockdep_release("ev_lock");
    return got;
}

uint32_t sysev_dropped(void) { return g_ev_dropped; }
uint32_t sysev_total(void)   { return g_ev_total; }

int sysev_sub_open(uint32_t src_mask, uint8_t ovf_policy, uint8_t flags)
{
    if (ovf_policy > SYSEV_OVF_DROP_NEWEST) return -EINVAL;
    struct sysev_sub *spare = NULL;
    uint32_t f = spin_lock_irqsave(&g_ev_lock);
    if (!g_ev_subs) {
        spin_unlock_irqrestore(&g_ev_lock, f);
        spare = kzalloc(sizeof(*spare) * SYSEV_SUB_MAX, MEM_KERNEL);
        f = spin_lock_irqsave(&g_ev_lock);
        if (!g_ev_subs) {
            if (!spare) { spin_unlock_irqrestore(&g_ev_lock, f); return -ENOMEM; }
            g_ev_subs = spare;
            spare = NULL;
        }
    }
    int id = -ENOSPC;
    for (uint32_t i = 0; i < SYSEV_SUB_MAX; i++) {
        if (!g_ev_subs[i].used) {
            memset(&g_ev_subs[i], 0, sizeof(g_ev_subs[i]));
            g_ev_subs[i].used = 1u;
            g_ev_subs[i].src_mask = src_mask;
            g_ev_subs[i].ovf_policy = ovf_policy;
            g_ev_subs[i].flags = flags;
            id = (int)i;
            break;
        }
    }
    spin_unlock_irqrestore(&g_ev_lock, f);
    if (spare) kfree(spare);
    return id;
}

int sysev_sub_read(int sub_id, struct sysev_record *out, int max_out, uint32_t *gap_out)
{
    if (sub_id < 0 || (uint32_t)sub_id >= SYSEV_SUB_MAX || !out || max_out <= 0) return -EINVAL;
    int got = 0;
    uint32_t gap = 0u;
    uint32_t f = spin_lock_irqsave(&g_ev_lock);
    if (!g_ev_subs || !g_ev_subs[sub_id].used) { spin_unlock_irqrestore(&g_ev_lock, f); return -ENOENT; }
    struct sysev_sub *s = &g_ev_subs[sub_id];
    gap = s->dropped;
    s->dropped = 0u;
    while (got < max_out && s->count > 0u) {
        out[got++] = s->ring[s->tail];
        s->tail = (uint8_t)((s->tail + 1u) % SYSEV_SUB_RING);
        s->count--;
    }
    spin_unlock_irqrestore(&g_ev_lock, f);
    if (gap_out) *gap_out = gap;
    return got;
}

int sysev_sub_counter(int sub_id, uint32_t *count_out, uint64_t *last_ts_out)
{
    if (sub_id < 0 || (uint32_t)sub_id >= SYSEV_SUB_MAX) return -EINVAL;
    uint32_t f = spin_lock_irqsave(&g_ev_lock);
    if (!g_ev_subs || !g_ev_subs[sub_id].used) { spin_unlock_irqrestore(&g_ev_lock, f); return -ENOENT; }
    if (count_out) *count_out = g_ev_subs[sub_id].hit_count;
    if (last_ts_out) *last_ts_out = g_ev_subs[sub_id].last_ts_us;
    spin_unlock_irqrestore(&g_ev_lock, f);
    return 0;
}

int sysev_sub_close(int sub_id)
{
    if (sub_id < 0 || (uint32_t)sub_id >= SYSEV_SUB_MAX) return -EINVAL;
    struct sysev_sub *to_free = NULL;
    uint32_t f = spin_lock_irqsave(&g_ev_lock);
    if (!g_ev_subs || !g_ev_subs[sub_id].used) { spin_unlock_irqrestore(&g_ev_lock, f); return -ENOENT; }
    memset(&g_ev_subs[sub_id], 0, sizeof(g_ev_subs[sub_id]));
    bool any = false;
    for (uint32_t i = 0; i < SYSEV_SUB_MAX; i++) if (g_ev_subs[i].used) { any = true; break; }
    if (!any) { to_free = g_ev_subs; g_ev_subs = NULL; }
    spin_unlock_irqrestore(&g_ev_lock, f);
    if (to_free) kfree(to_free);
    return 0;
}

#ifndef HOST_TEST
extern int efuse_get_chip_rev(uint8_t *major, uint8_t *minor);
extern uint32_t efuse_errata_flags(void);

static ssize_t events_dev_read(void *priv, struct vfs_file *f, void *buf, size_t n)
{
    (void)priv; (void)f;
    if (!buf || n == 0u) return -EINVAL;
    char *dst = buf;
    size_t pos = 0;
    /* Single-lock atomic peek + format + pop prevents cross-core duplicate or lost events */
    lockdep_acquire("ev_lock", 50u);
    uint32_t fl = spin_lock_irqsave(&g_ev_lock);
    for (int i = 0; i < 4 && g_ev_count > 0u; i++) {
        const struct sysev_record *rec = &g_ev_ring[g_ev_tail];
        char line[96];
        int w = snprintf(line, sizeof(line), "seq=%u ts=%llu src=%u data=0x%x\n",
                         (unsigned)rec->seq,
                         (unsigned long long)rec->ts_us,
                         (unsigned)rec->src_id,
                         (unsigned)rec->data);
        if (w <= 0) break;
        size_t need = (size_t)w;
        if (need >= sizeof(line)) need = sizeof(line) - 1u;
        if (pos + need >= n) {
            if (pos == 0u) {
                spin_unlock_irqrestore(&g_ev_lock, fl);
                lockdep_release("ev_lock");
                return -ENOSPC;
            }
            break;
        }
        memcpy(dst + pos, line, need);
        pos += need;
        dst[pos] = '\0';
        g_ev_tail = (g_ev_tail + 1u) % SYSEV_RING;
        g_ev_count--;
    }
    spin_unlock_irqrestore(&g_ev_lock, fl);
    lockdep_release("ev_lock");
    return (ssize_t)pos;
}

static int events_dev_ioctl(void *priv, struct vfs_file *f, uint32_t cmd, void *arg)
{
    (void)priv; (void)f;
    if (!arg) return -EINVAL;
    switch (cmd) {
    case DYAD_EV_SUB_OPEN: {
        struct dyad_ev_sub_cfg *c = arg;
        uint8_t flags = c->counter_mode ? SYSEV_SUB_COUNTER : 0u;
        int sid = sysev_sub_open(c->src_mask, c->ovf_policy, flags);
        if (sid < 0) return sid;
        c->sub_id = sid;
        return 0;
    }
    case DYAD_EV_SUB_READ: {
        struct dyad_ev_sub_rec *r = arg;
        struct sysev_record rec;
        uint32_t gap = 0;
        int n = sysev_sub_read(r->sub_id, &rec, 1, &gap);
        r->dropped = gap;
        if (n <= 0) return (n == 0) ? -EAGAIN : n;
        r->seq = rec.seq; r->src_id = rec.src_id; r->data = rec.data; r->ts_us = rec.ts_us;
        return 1;
    }
    case DYAD_EV_SUB_COUNTER: {
        struct dyad_ev_sub_rec *r = arg;
        uint32_t cnt = 0; uint64_t ts = 0;
        int rc = sysev_sub_counter(r->sub_id, &cnt, &ts);
        if (rc < 0) return rc;
        r->data = cnt; r->ts_us = ts;
        return 0;
    }
    case DYAD_EV_SUB_CLOSE: {
        struct dyad_ev_sub_cfg *c = arg;
        return sysev_sub_close(c->sub_id);
    }
    default:
        return -ENOTTY;
    }
}

static const struct dev_ops events_dev_ops = { .read = events_dev_read, .ioctl = events_dev_ioctl };

static int events_dev_init(void)
{
    return dev_register("events", &events_dev_ops, NULL, DEV_F_LOCAL_ONLY);
}
driver_initcall(events_dev_init);

int sys_health_format(char *buf, size_t n)
{
    uint8_t maj = 0, min = 0;
    (void)efuse_get_chip_rev(&maj, &min);
    size_t iram_used = (size_t)(_iram_end - _iram_start);
    size_t iram_cap = 97340u;
    size_t iram_free = (iram_cap > iram_used) ? (iram_cap - iram_used) : 0u;
    return snprintf(buf, n,
        "chip=ESP32-S3-v%u.%u errata=0x%x\n"
        "iram_used=%u iram_free_est=%u\n"
        "heap_internal_free=%u heap_psram_free=%u\n"
        "kworkers=0x%x psram_dma_active=%u psram_dma_bytes=%u\n"
        "lockdep_inv=%u lockdep_self=%u lockdep_ovf=%u lockdep_bad=%u lockdep_last=%s\n"
        "isr_iram_violations=%u\n"
        "io_cq_drops=%u sysev_total=%u sysev_dropped=%u\n",
        (unsigned)maj, (unsigned)min, (unsigned)efuse_errata_flags(),
        (unsigned)iram_used, (unsigned)iram_free,
        (unsigned)heap_free_bytes(MEM_INTERNAL),
        (unsigned)heap_free_bytes(MEM_PSRAM),
        (unsigned)kworker_online_mask(),
        (unsigned)mm_psram_dma_active(),
        (unsigned)mm_psram_dma_bytes(),
        (unsigned)lockdep_inversions(),
        (unsigned)lockdep_self_deadlocks(),
        (unsigned)lockdep_overflows(),
        (unsigned)lockdep_bad_releases(),
        lockdep_last_pair(),
        (unsigned)irq_iram_violations(),
        (unsigned)io_async_cq_drops(),
        (unsigned)sysev_total(),
        (unsigned)sysev_dropped());
}
#else
int sys_health_format(char *buf, size_t n)
{
    return snprintf(buf, n,
        "lockdep_inv=%u lockdep_self=%u lockdep_ovf=%u lockdep_bad=%u lockdep_last=%s isr_iram_violations=%u sysev_total=%u sysev_dropped=%u\n",
        (unsigned)lockdep_inversions(), (unsigned)lockdep_self_deadlocks(),
        (unsigned)lockdep_overflows(), (unsigned)lockdep_bad_releases(),
        lockdep_last_pair(), (unsigned)irq_iram_violations(),
        (unsigned)sysev_total(), (unsigned)sysev_dropped());
}
#endif
