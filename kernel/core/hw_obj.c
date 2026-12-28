/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Unified Hardware Object Model (§1), Userspace Driver Sessions (§40),
 * Board Hardware Description (§41), and Execution Session Engine (§44).
 *
 * All runtime tables are lazily allocated from internal DMA-capable heap so
 * static DRAM/BSS overhead is a single pointer. */
#include <dyad/kernel.h>
#include <dyad/gpio.h>
#include <dyad/hw_obj.h>
#include <dyad/mm.h>
#include <dyad/sync.h>
#include <dyad/time.h>
#ifndef HOST_TEST
#include <dyad/dev.h>
#include <dyad/proc.h>
#include <uapi/dyad/ioctl.h>
#endif

extern int64_t ktime_get_us(void);

struct hwobj_slot {
    uint8_t  used;
    uint8_t  state;
    uint8_t  exclusive;
    uint8_t  revoked;
    uint16_t kind;
    uint16_t unit;
    uint32_t gen;
    uint32_t fn_caps;
    int32_t  owner_pid;
    uint32_t refcnt;
    uint32_t regs[8];
    uint32_t revoke_grace_us;
};

struct udrv_dma_pin {
    uint8_t   used;
    uintptr_t addr;
    size_t    len;
};

struct udrv_seq_op {
    uint16_t reg;
    uint8_t  is_shutdown;
    uint8_t  used;
    uint32_t val;
};

struct udrv_sess {
    uint8_t  used;
    uint8_t  shared;
    uint8_t  suspended;
    uint8_t  faulted;
    uint32_t id;
    uint32_t gen;
    uint32_t dev_handle;
    int32_t  owner_pid;
    uint32_t clk_hz;
    uint32_t min_mw;
    uint32_t ev_mask;
    uint32_t recover_cnt;
    uint32_t tx_cnt;
    struct udrv_dma_pin pins[HWOBJ_UDRV_DMA_MAX];
    struct udrv_seq_op  seq[HWOBJ_UDRV_SEQ_MAX];
};

struct hwsess_slot {
    uint8_t  used;
    uint8_t  kind;
    uint8_t  state;
    uint8_t  triggered;
    uint32_t id;
    uint32_t gen;
    uint32_t target_handle;
    uint32_t group_id;
    int32_t  owner_pid;
    uint32_t limit;       /* finite count, period_us, burst len, or slot_us */
    uint32_t trig_thresh; /* trigger threshold, condition mask, or pre-trig len */
    uint32_t count;
    uint32_t post_left;
    uint64_t last_ts_us;
    int32_t  ring[HWOBJ_PRETRIG_MAX];
    uint32_t ring_head;
    uint32_t accum;
};

struct board_cal_entry {
    uint8_t used;
    uint8_t rsv[3];
    uint32_t key;
    int32_t value;
};

struct board_desc {
    uint8_t  variant;
    uint8_t  sd_width;
    uint8_t  usb_otg_host;
    uint8_t  has_psram;
    uint32_t base_caps;
    uint32_t override_set;
    uint32_t override_clr;
    uint32_t xtal_hz;
    uint32_t max_cpu_hz;
    uint32_t reserved_gpio_lo;  /* pins 0..31 */
    uint32_t reserved_gpio_hi;  /* pins 32..48 */
    uint32_t safe_pullup_lo;
    uint32_t safe_pulldown_lo;
    struct board_cal_entry cal[HWOBJ_BOARD_CAL_MAX];
};

struct hwobj_rt {
    struct hwobj_slot  objs[HWOBJ_MAX];
    struct hwobj_ev    evs[HWOBJ_EV_RING];
    uint32_t           ev_head, ev_tail, ev_seq;
    struct hwobj_res   ress[HWOBJ_RES_RING];
    uint32_t           res_head, res_tail;
    struct udrv_sess   udrv[HWOBJ_UDRV_MAX];
    struct hwsess_slot exec[HWOBJ_EXEC_MAX];
    struct board_desc  board;
    uint32_t           next_id;
};

static struct hwobj_rt *g_rt = NULL;
static spinlock_t g_hwobj_lock = SPINLOCK_INIT;

static inline uint32_t make_handle(uint32_t idx, uint32_t gen)
{
    return ((gen & 0x00ffffffu) << 8) | (idx & 0xffu);
}

static inline uint32_t handle_idx(uint32_t h) { return h & 0xffu; }
static inline uint32_t handle_gen(uint32_t h) { return (h >> 8) & 0x00ffffffu; }

static XIP_TEXT void board_apply_preset_locked(struct board_desc *b, uint8_t variant)
{
    b->variant = variant;
    b->xtal_hz = 40000000u;
    b->max_cpu_hz = 240000000u;
    /* Protect strapping/flash/PSRAM GPIOs (26..37 on ESP32-S3FH4R2/quad) and USB D-/D+ (19,20) by default. */
    b->reserved_gpio_lo = gpio_strap_reserved_mask() | (1u << 19) | (1u << 20) |
                          (1u << 26) | (1u << 27) | (1u << 28) | (1u << 29) | (1u << 30) | (1u << 31);
    b->reserved_gpio_hi = (1u << 0) | (1u << 1) | (1u << 2); /* GPIO32, GPIO33, GPIO34 */
    b->safe_pullup_lo = (1u << 0); /* boot strap GPIO0 safe; GPIO45 is in hi word */
    b->safe_pulldown_lo = 0u;
    if (variant == BOARD_ESP32S3_FH4R2) {
        b->has_psram = 1u; b->sd_width = 4u; b->usb_otg_host = 0u;
        b->base_caps = 0x01ffu; /* SMP|FPU|PIE|PSRAM|USB_DEV|SDMMC|CRYPTO|GDMA|ULP */
    } else if (variant == BOARD_ESP32S3_ZERO) {
        b->has_psram = 1u; b->sd_width = 1u; b->usb_otg_host = 0u;
        b->base_caps = 0x01dfu;
    } else {
        b->has_psram = 1u; b->sd_width = 4u; b->usb_otg_host = 1u;
        b->base_caps = 0x03ffu; /* adds USB_HOST */
        b->reserved_gpio_hi |= (1u << 3) | (1u << 4) | (1u << 5); /* octal PSRAM GPIOs 35..37 */
    }
}

static XIP_TEXT struct hwobj_rt *hwobj_ensure_locked(void)
{
    if (g_rt) return g_rt;
    g_rt = kzalloc(sizeof(*g_rt), MEM_INTERNAL);
    if (!g_rt) return NULL;
    g_rt->next_id = 1u;
    board_apply_preset_locked(&g_rt->board, BOARD_ESP32S3_FH4R2);
    /* Seed core hardware objects representing the standalone ESP32-S3 SoC. */
    static const struct { uint16_t k, u; uint32_t c; } seed[] = {
        { HWOBJ_CPU, 0, 0x01u }, { HWOBJ_CPU, 1, 0x01u },
        { HWOBJ_DMA, 0, 0x02u }, { HWOBJ_SPI, 2, 0x04u }, { HWOBJ_SPI, 3, 0x04u },
        { HWOBJ_I2C, 0, 0x08u }, { HWOBJ_UART, 0, 0x10u }, { HWOBJ_ADC, 0, 0x20u },
        { HWOBJ_PWM, 0, 0x40u }, { HWOBJ_I2S, 0, 0x80u }, { HWOBJ_USB, 0, 0x100u },
        { HWOBJ_SDMMC, 0, 0x200u }, { HWOBJ_CAN, 0, 0x400u }, { HWOBJ_CLOCK, 0, 0x800u },
    };
    for (size_t i = 0; i < ARRAY_SIZE(seed) && i < HWOBJ_MAX; i++) {
        struct hwobj_slot *s = &g_rt->objs[i];
        s->used = 1u; s->kind = seed[i].k; s->unit = seed[i].u;
        s->fn_caps = seed[i].c; s->gen = 1u; s->state = HWOBJ_ST_OFF;
    }
    return g_rt;
}

static void push_ev_locked(struct hwobj_rt *rt, uint16_t obj_id, uint32_t gen,
                           uint8_t type, uint8_t arg8, uint32_t detail)
{
    struct hwobj_ev *e = &rt->evs[rt->ev_head % HWOBJ_EV_RING];
    e->seq = ++rt->ev_seq;
    e->gen = gen;
    e->obj_id = obj_id;
    e->type = type;
    e->arg8 = arg8;
    e->detail = detail;
    e->ts_us = (uint64_t)ktime_get_us();
    rt->ev_head++;
    if (rt->ev_head - rt->ev_tail > HWOBJ_EV_RING)
        rt->ev_tail = rt->ev_head - HWOBJ_EV_RING;
}

static struct hwobj_slot *lookup_locked(struct hwobj_rt *rt, uint32_t h)
{
    uint32_t idx = handle_idx(h);
    uint32_t gen = handle_gen(h);
    if (idx >= HWOBJ_MAX) return NULL;
    struct hwobj_slot *s = &rt->objs[idx];
    if (!s->used || !gen || s->gen != gen) return NULL;
    return s;
}

XIP_TEXT int hwobj_register(uint16_t kind, uint16_t unit, uint32_t fn_caps, uint32_t *handle_out)
{
    if (!kind || !handle_out) return -EINVAL;
    uint32_t fl = spin_lock_irqsave(&g_hwobj_lock);
    struct hwobj_rt *rt = hwobj_ensure_locked();
    if (!rt) { spin_unlock_irqrestore(&g_hwobj_lock, fl); return -ENOMEM; }
    for (uint32_t i = 0; i < HWOBJ_MAX; i++) {
        if (!rt->objs[i].used) {
            struct hwobj_slot *s = &rt->objs[i];
            uint32_t g = s->gen + 1u;
            if (g == 0u || g > 0x00ffffffu) g = 1u;
            memset(s, 0, sizeof(*s));
            s->used = 1u; s->kind = kind; s->unit = unit;
            s->fn_caps = fn_caps; s->gen = g; s->state = HWOBJ_ST_OFF;
            *handle_out = make_handle(i, g);
            push_ev_locked(rt, (uint16_t)i, g, HWOBJ_EV_HOTPLUG, 1u, kind);
            spin_unlock_irqrestore(&g_hwobj_lock, fl);
            return 0;
        }
    }
    spin_unlock_irqrestore(&g_hwobj_lock, fl);
    return -ENOSPC;
}

XIP_TEXT int hwobj_open(uint32_t handle, int pid, bool exclusive)
{
    uint32_t fl = spin_lock_irqsave(&g_hwobj_lock);
    struct hwobj_rt *rt = hwobj_ensure_locked();
    if (!rt) { spin_unlock_irqrestore(&g_hwobj_lock, fl); return -ENOMEM; }
    struct hwobj_slot *s = lookup_locked(rt, handle);
    if (!s) { spin_unlock_irqrestore(&g_hwobj_lock, fl); return -ENOENT; }
    if (s->revoked) { spin_unlock_irqrestore(&g_hwobj_lock, fl); return -ENODEV; }
    if (s->refcnt > 0u && (s->exclusive || exclusive) && s->owner_pid != pid) {
        spin_unlock_irqrestore(&g_hwobj_lock, fl);
        return -EBUSY;
    }
    if (s->refcnt == 0u) { s->owner_pid = pid; s->exclusive = exclusive ? 1u : 0u; }
    s->refcnt++;
    spin_unlock_irqrestore(&g_hwobj_lock, fl);
    return 0;
}

XIP_TEXT int hwobj_close(uint32_t handle, int pid)
{
    uint32_t fl = spin_lock_irqsave(&g_hwobj_lock);
    if (!g_rt) { spin_unlock_irqrestore(&g_hwobj_lock, fl); return -ENOENT; }
    struct hwobj_slot *s = lookup_locked(g_rt, handle);
    if (!s) { spin_unlock_irqrestore(&g_hwobj_lock, fl); return -ENOENT; }
    if (s->refcnt == 0u || (s->exclusive && s->owner_pid != pid)) {
        spin_unlock_irqrestore(&g_hwobj_lock, fl);
        return -EPERM;
    }
    s->refcnt--;
    if (s->refcnt == 0u) { s->owner_pid = 0; s->exclusive = 0u; s->state = HWOBJ_ST_OFF; s->revoked = 0u; }
    spin_unlock_irqrestore(&g_hwobj_lock, fl);
    return 0;
}

static bool state_transition_ok(uint8_t cur, uint8_t nxt)
{
    if (cur == nxt) return true;
    if (nxt == HWOBJ_ST_FAULTED || nxt == HWOBJ_ST_REVOKED) return true;
    if (cur == HWOBJ_ST_OFF) return nxt == HWOBJ_ST_CONFIGURED;
    if (cur == HWOBJ_ST_CONFIGURED) return nxt == HWOBJ_ST_OFF || nxt == HWOBJ_ST_ARMED || nxt == HWOBJ_ST_RUNNING;
    if (cur == HWOBJ_ST_ARMED) return nxt == HWOBJ_ST_CONFIGURED || nxt == HWOBJ_ST_RUNNING || nxt == HWOBJ_ST_OFF;
    if (cur == HWOBJ_ST_RUNNING) return nxt == HWOBJ_ST_DRAINING || nxt == HWOBJ_ST_CONFIGURED || nxt == HWOBJ_ST_OFF;
    if (cur == HWOBJ_ST_DRAINING) return nxt == HWOBJ_ST_CONFIGURED || nxt == HWOBJ_ST_OFF;
    if (cur == HWOBJ_ST_FAULTED || cur == HWOBJ_ST_REVOKED) return nxt == HWOBJ_ST_OFF;
    return false;
}

XIP_TEXT int hwobj_set_state(uint32_t handle, int pid, uint8_t next_state)
{
    if (next_state > HWOBJ_ST_REVOKED) return -EINVAL;
    uint32_t fl = spin_lock_irqsave(&g_hwobj_lock);
    if (!g_rt) { spin_unlock_irqrestore(&g_hwobj_lock, fl); return -ENOENT; }
    struct hwobj_slot *s = lookup_locked(g_rt, handle);
    if (!s) { spin_unlock_irqrestore(&g_hwobj_lock, fl); return -ENOENT; }
    if (s->exclusive && s->owner_pid != pid) { spin_unlock_irqrestore(&g_hwobj_lock, fl); return -EPERM; }
    if (!state_transition_ok(s->state, next_state)) {
        spin_unlock_irqrestore(&g_hwobj_lock, fl);
        return -EINVAL;
    }
    uint8_t old = s->state;
    s->state = next_state;
    push_ev_locked(g_rt, (uint16_t)handle_idx(handle), s->gen, HWOBJ_EV_STATE, next_state, old);
    spin_unlock_irqrestore(&g_hwobj_lock, fl);
    return 0;
}

XIP_TEXT int hwobj_get_info(uint32_t handle, uint16_t *kind, uint8_t *state,
                            uint32_t *gen, uint32_t *fn_caps, int32_t *owner_pid)
{
    uint32_t fl = spin_lock_irqsave(&g_hwobj_lock);
    struct hwobj_rt *rt = hwobj_ensure_locked();
    if (!rt) { spin_unlock_irqrestore(&g_hwobj_lock, fl); return -ENOMEM; }
    struct hwobj_slot *s = lookup_locked(rt, handle);
    if (!s) { spin_unlock_irqrestore(&g_hwobj_lock, fl); return -ENOENT; }
    if (kind) *kind = s->kind;
    if (state) *state = s->state;
    if (gen) *gen = s->gen;
    if (fn_caps) *fn_caps = s->fn_caps;
    if (owner_pid) *owner_pid = s->owner_pid;
    spin_unlock_irqrestore(&g_hwobj_lock, fl);
    return 0;
}

XIP_TEXT int hwobj_enum_by_fn(uint32_t fn_mask, uint32_t *handles, uint32_t max_out)
{
    if (!handles || !max_out) return -EINVAL;
    uint32_t fl = spin_lock_irqsave(&g_hwobj_lock);
    struct hwobj_rt *rt = hwobj_ensure_locked();
    if (!rt) { spin_unlock_irqrestore(&g_hwobj_lock, fl); return -ENOMEM; }
    uint32_t n = 0;
    for (uint32_t i = 0; i < HWOBJ_MAX && n < max_out; i++) {
        if (rt->objs[i].used && (!fn_mask || (rt->objs[i].fn_caps & fn_mask)))
            handles[n++] = make_handle(i, rt->objs[i].gen);
    }
    spin_unlock_irqrestore(&g_hwobj_lock, fl);
    return (int)n;
}

XIP_TEXT int hwobj_revoke(uint32_t handle, uint32_t grace_us)
{
    uint32_t fl = spin_lock_irqsave(&g_hwobj_lock);
    if (!g_rt) { spin_unlock_irqrestore(&g_hwobj_lock, fl); return -ENOENT; }
    struct hwobj_slot *s = lookup_locked(g_rt, handle);
    if (!s) { spin_unlock_irqrestore(&g_hwobj_lock, fl); return -ENOENT; }
    s->revoked = 1u;
    s->state = HWOBJ_ST_REVOKED;
    s->revoke_grace_us = grace_us;
    push_ev_locked(g_rt, (uint16_t)handle_idx(handle), s->gen, HWOBJ_EV_REVOKE, 1u, grace_us);
    spin_unlock_irqrestore(&g_hwobj_lock, fl);
    return 0;
}

XIP_TEXT int hwobj_tx_run(const struct hwobj_tx_op *ops, uint32_t count, int pid, bool dry_run)
{
    if (!ops || !count || count > HWOBJ_TX_MAX) return -EINVAL;
    uint32_t fl = spin_lock_irqsave(&g_hwobj_lock);
    struct hwobj_rt *rt = hwobj_ensure_locked();
    if (!rt) { spin_unlock_irqrestore(&g_hwobj_lock, fl); return -ENOMEM; }
    struct hwobj_tx_op snapshot[HWOBJ_TX_MAX];
    struct hwobj_slot *slots[HWOBJ_TX_MAX];
    memcpy(snapshot, ops, count * sizeof(*ops));
    /* Validate the operations and resolve their targets under the lock. */
    for (uint32_t i = 0; i < count; i++) {
        struct hwobj_slot *s = lookup_locked(rt, snapshot[i].handle);
        if (!s) { spin_unlock_irqrestore(&g_hwobj_lock, fl); return -ENOENT; }
        if (s->revoked) { spin_unlock_irqrestore(&g_hwobj_lock, fl); return -ENODEV; }
        if (s->exclusive && s->owner_pid != pid) { spin_unlock_irqrestore(&g_hwobj_lock, fl); return -EPERM; }
        if (snapshot[i].reg_idx >= ARRAY_SIZE(s->regs)) { spin_unlock_irqrestore(&g_hwobj_lock, fl); return -EINVAL; }
        slots[i] = s;
    }
    if (!dry_run) {
        for (uint32_t i = 0; i < count; i++) {
            struct hwobj_slot *s = slots[i];
            const struct hwobj_tx_op *op = &snapshot[i];
            uint32_t cur = s->regs[op->reg_idx];
            s->regs[op->reg_idx] = (cur & ~op->mask) | (op->value & op->mask);
            if (s->state == HWOBJ_ST_OFF) s->state = HWOBJ_ST_CONFIGURED;
        }
    }
    spin_unlock_irqrestore(&g_hwobj_lock, fl);
    return (int)count;
}

XIP_TEXT int hwobj_record_result(uint32_t handle, int32_t status, uint32_t bytes,
                                 uint32_t err_flags, uint16_t retries, uint8_t partial)
{
    uint32_t fl = spin_lock_irqsave(&g_hwobj_lock);
    struct hwobj_rt *rt = hwobj_ensure_locked();
    if (!rt) { spin_unlock_irqrestore(&g_hwobj_lock, fl); return -ENOMEM; }
    struct hwobj_slot *s = lookup_locked(rt, handle);
    if (!s) { spin_unlock_irqrestore(&g_hwobj_lock, fl); return -ENOENT; }
    struct hwobj_res *r = &rt->ress[rt->res_head % HWOBJ_RES_RING];
    r->handle = handle; r->gen = s->gen; r->status = status;
    r->actual_bytes = bytes; r->hw_err_flags = err_flags;
    r->retries = retries; r->partial = partial; r->reserved = 0u;
    r->ts_us = (uint64_t)ktime_get_us();
    rt->res_head++;
    if (rt->res_head - rt->res_tail > HWOBJ_RES_RING)
        rt->res_tail = rt->res_head - HWOBJ_RES_RING;
    spin_unlock_irqrestore(&g_hwobj_lock, fl);
    return 0;
}

XIP_TEXT int hwobj_pop_event(struct hwobj_ev *out)
{
    if (!out) return -EINVAL;
    uint32_t fl = spin_lock_irqsave(&g_hwobj_lock);
    if (!g_rt || g_rt->ev_tail == g_rt->ev_head) { spin_unlock_irqrestore(&g_hwobj_lock, fl); return -EAGAIN; }
    *out = g_rt->evs[g_rt->ev_tail % HWOBJ_EV_RING];
    g_rt->ev_tail++;
    spin_unlock_irqrestore(&g_hwobj_lock, fl);
    return 0;
}

XIP_TEXT int hwobj_pop_result(struct hwobj_res *out)
{
    if (!out) return -EINVAL;
    uint32_t fl = spin_lock_irqsave(&g_hwobj_lock);
    if (!g_rt || g_rt->res_tail == g_rt->res_head) { spin_unlock_irqrestore(&g_hwobj_lock, fl); return -EAGAIN; }
    *out = g_rt->ress[g_rt->res_tail % HWOBJ_RES_RING];
    g_rt->res_tail++;
    spin_unlock_irqrestore(&g_hwobj_lock, fl);
    return 0;
}

/* ================= §40 Userspace Driver Session Engine ================= */
static struct udrv_sess *find_udrv_locked(struct hwobj_rt *rt, uint32_t sess_id, int pid)
{
    for (uint32_t i = 0; i < HWOBJ_UDRV_MAX; i++) {
        if (rt->udrv[i].used && rt->udrv[i].id == sess_id) {
            if (!rt->udrv[i].shared && rt->udrv[i].owner_pid != pid) return NULL;
            return &rt->udrv[i];
        }
    }
    return NULL;
}

XIP_TEXT int udrv_sess_open(uint32_t dev_handle, int pid, bool shared, uint32_t *sess_out, uint32_t *gen_out)
{
    if (!sess_out) return -EINVAL;
    uint32_t fl = spin_lock_irqsave(&g_hwobj_lock);
    struct hwobj_rt *rt = hwobj_ensure_locked();
    if (!rt) { spin_unlock_irqrestore(&g_hwobj_lock, fl); return -ENOMEM; }
    struct hwobj_slot *dev = lookup_locked(rt, dev_handle);
    if (!dev) { spin_unlock_irqrestore(&g_hwobj_lock, fl); return -ENOENT; }
    if (dev->refcnt > 0u && (dev->exclusive || !shared) && dev->owner_pid != pid) {
        spin_unlock_irqrestore(&g_hwobj_lock, fl);
        return -EBUSY;
    }
    for (uint32_t i = 0; i < HWOBJ_UDRV_MAX; i++) {
        struct udrv_sess *u = &rt->udrv[i];
        if (!u->used) {
            uint32_t ng = u->gen + 1u;
            memset(u, 0, sizeof(*u));
            u->used = 1u; u->shared = shared ? 1u : 0u;
            u->id = rt->next_id++; u->gen = ng ? ng : 1u;
            u->dev_handle = dev_handle; u->owner_pid = pid;
            if (dev->refcnt == 0u) { dev->owner_pid = pid; dev->exclusive = shared ? 0u : 1u; }
            dev->refcnt++;
            *sess_out = u->id;
            if (gen_out) *gen_out = u->gen;
            push_ev_locked(rt, (uint16_t)handle_idx(dev_handle), u->gen, HWOBJ_EV_STATE, HWOBJ_ST_CONFIGURED, u->id);
            spin_unlock_irqrestore(&g_hwobj_lock, fl);
            return 0;
        }
    }
    spin_unlock_irqrestore(&g_hwobj_lock, fl);
    return -ENOSPC;
}

static void udrv_release_slot_locked(struct hwobj_rt *rt, struct udrv_sess *u)
{
    /* Run registered shutdown sequence before releasing device ownership. */
    struct hwobj_slot *dev = lookup_locked(rt, u->dev_handle);
    if (dev) {
        for (uint32_t k = 0; k < HWOBJ_UDRV_SEQ_MAX; k++) {
            if (u->seq[k].used && u->seq[k].is_shutdown && u->seq[k].reg < 8u)
                dev->regs[u->seq[k].reg] = u->seq[k].val;
        }
        if (dev->refcnt > 0u) dev->refcnt--;
        if (dev->refcnt == 0u) { dev->owner_pid = 0; dev->exclusive = 0u; dev->state = HWOBJ_ST_OFF; }
    }
    uint32_t keep_gen = u->gen;
    memset(u, 0, sizeof(*u));
    u->gen = keep_gen;
}

XIP_TEXT int udrv_sess_close(uint32_t sess_id, int pid)
{
    uint32_t fl = spin_lock_irqsave(&g_hwobj_lock);
    if (!g_rt) { spin_unlock_irqrestore(&g_hwobj_lock, fl); return -ENOENT; }
    struct udrv_sess *u = find_udrv_locked(g_rt, sess_id, pid);
    if (!u) { spin_unlock_irqrestore(&g_hwobj_lock, fl); return -ENOENT; }
    udrv_release_slot_locked(g_rt, u);
    spin_unlock_irqrestore(&g_hwobj_lock, fl);
    return 0;
}

XIP_TEXT int udrv_sess_pin_dma(uint32_t sess_id, int pid, uintptr_t addr, size_t len)
{
    if (!addr || !len || len > 65536u) return -EINVAL;
    uint32_t fl = spin_lock_irqsave(&g_hwobj_lock);
    if (!g_rt) { spin_unlock_irqrestore(&g_hwobj_lock, fl); return -ENOENT; }
    struct udrv_sess *u = find_udrv_locked(g_rt, sess_id, pid);
    if (!u) { spin_unlock_irqrestore(&g_hwobj_lock, fl); return -ENOENT; }
    for (uint32_t i = 0; i < HWOBJ_UDRV_DMA_MAX; i++) {
        if (!u->pins[i].used) {
            u->pins[i].used = 1u; u->pins[i].addr = addr; u->pins[i].len = len;
            spin_unlock_irqrestore(&g_hwobj_lock, fl);
            return (int)i;
        }
    }
    spin_unlock_irqrestore(&g_hwobj_lock, fl);
    return -ENOSPC;
}

XIP_TEXT int udrv_sess_bind_clk_pwr(uint32_t sess_id, int pid, uint32_t clk_hz, uint32_t min_mw)
{
    uint32_t fl = spin_lock_irqsave(&g_hwobj_lock);
    if (!g_rt) { spin_unlock_irqrestore(&g_hwobj_lock, fl); return -ENOENT; }
    struct udrv_sess *u = find_udrv_locked(g_rt, sess_id, pid);
    if (!u) { spin_unlock_irqrestore(&g_hwobj_lock, fl); return -ENOENT; }
    u->clk_hz = clk_hz;
    u->min_mw = min_mw;
    spin_unlock_irqrestore(&g_hwobj_lock, fl);
    return 0;
}

XIP_TEXT int udrv_sess_add_seq(uint32_t sess_id, int pid, uint8_t is_shutdown, uint16_t reg, uint32_t val)
{
    if (reg >= 8u) return -EINVAL;
    uint32_t fl = spin_lock_irqsave(&g_hwobj_lock);
    if (!g_rt) { spin_unlock_irqrestore(&g_hwobj_lock, fl); return -ENOENT; }
    struct udrv_sess *u = find_udrv_locked(g_rt, sess_id, pid);
    if (!u) { spin_unlock_irqrestore(&g_hwobj_lock, fl); return -ENOENT; }
    for (uint32_t i = 0; i < HWOBJ_UDRV_SEQ_MAX; i++) {
        if (!u->seq[i].used) {
            u->seq[i].used = 1u; u->seq[i].is_shutdown = is_shutdown ? 1u : 0u;
            u->seq[i].reg = reg; u->seq[i].val = val;
            spin_unlock_irqrestore(&g_hwobj_lock, fl);
            return (int)i;
        }
    }
    spin_unlock_irqrestore(&g_hwobj_lock, fl);
    return -ENOSPC;
}

XIP_TEXT int udrv_sess_run_phase(uint32_t sess_id, int pid, uint8_t phase)
{
    uint32_t fl = spin_lock_irqsave(&g_hwobj_lock);
    if (!g_rt) { spin_unlock_irqrestore(&g_hwobj_lock, fl); return -ENOENT; }
    struct udrv_sess *u = find_udrv_locked(g_rt, sess_id, pid);
    if (!u) { spin_unlock_irqrestore(&g_hwobj_lock, fl); return -ENOENT; }
    struct hwobj_slot *dev = lookup_locked(g_rt, u->dev_handle);
    if (!dev) { spin_unlock_irqrestore(&g_hwobj_lock, fl); return -ENOENT; }
    uint16_t oi = (uint16_t)handle_idx(u->dev_handle);
    int applied = 0;
    if (phase == 0u || phase == 1u) {
        uint8_t want_sh = (phase == 1u) ? 1u : 0u;
        for (uint32_t k = 0; k < HWOBJ_UDRV_SEQ_MAX; k++) {
            if (u->seq[k].used && u->seq[k].is_shutdown == want_sh && u->seq[k].reg < 8u) {
                dev->regs[u->seq[k].reg] = u->seq[k].val;
                applied++;
            }
        }
        dev->state = want_sh ? HWOBJ_ST_OFF : HWOBJ_ST_RUNNING;
    } else if (phase == 2u) {
        u->suspended = 1u; push_ev_locked(g_rt, oi, u->gen, HWOBJ_EV_SUSPEND, 1u, sess_id);
    } else if (phase == 3u) {
        u->suspended = 0u; push_ev_locked(g_rt, oi, u->gen, HWOBJ_EV_RESUME, 1u, sess_id);
    } else if (phase == 4u) {
        u->faulted = 1u; dev->state = HWOBJ_ST_FAULTED;
        push_ev_locked(g_rt, oi, u->gen, HWOBJ_EV_FAULT, 1u, sess_id);
    } else if (phase == 5u) {
        u->faulted = 0u; u->recover_cnt++; dev->state = HWOBJ_ST_CONFIGURED;
        push_ev_locked(g_rt, oi, u->gen, HWOBJ_EV_STATE, HWOBJ_ST_CONFIGURED, u->recover_cnt);
    } else if (phase == 6u) {
        push_ev_locked(g_rt, oi, u->gen, HWOBJ_EV_HOTPLUG, 1u, sess_id);
    } else {
        spin_unlock_irqrestore(&g_hwobj_lock, fl);
        return -EINVAL;
    }
    spin_unlock_irqrestore(&g_hwobj_lock, fl);
    return applied;
}

XIP_TEXT int udrv_sess_txrx(uint32_t sess_id, int pid, uint32_t reg, uint32_t val, bool is_write, uint32_t *out)
{
    if (reg >= 8u) return -EINVAL;
    uint32_t fl = spin_lock_irqsave(&g_hwobj_lock);
    if (!g_rt) { spin_unlock_irqrestore(&g_hwobj_lock, fl); return -ENOENT; }
    struct udrv_sess *u = find_udrv_locked(g_rt, sess_id, pid);
    if (!u) { spin_unlock_irqrestore(&g_hwobj_lock, fl); return -ENOENT; }
    if (u->faulted || u->suspended) { spin_unlock_irqrestore(&g_hwobj_lock, fl); return -EAGAIN; }
    struct hwobj_slot *dev = lookup_locked(g_rt, u->dev_handle);
    if (!dev) { spin_unlock_irqrestore(&g_hwobj_lock, fl); return -ENOENT; }
    if (is_write) dev->regs[reg] = val;
    if (out) *out = dev->regs[reg];
    u->tx_cnt++;
    spin_unlock_irqrestore(&g_hwobj_lock, fl);
    return 0;
}

/* ================= §41 Board Support & Validation ================= */
XIP_TEXT int board_select_variant(uint8_t variant_id)
{
    if (variant_id >= BOARD_VARIANT_COUNT) return -EINVAL;
    uint32_t fl = spin_lock_irqsave(&g_hwobj_lock);
    struct hwobj_rt *rt = hwobj_ensure_locked();
    if (!rt) { spin_unlock_irqrestore(&g_hwobj_lock, fl); return -ENOMEM; }
    board_apply_preset_locked(&rt->board, variant_id);
    spin_unlock_irqrestore(&g_hwobj_lock, fl);
    return 0;
}

XIP_TEXT int board_get_variant(uint8_t *variant_out, uint32_t *caps_out,
                               uint32_t *usb_caps_out, uint32_t *sd_caps_out)
{
    uint32_t fl = spin_lock_irqsave(&g_hwobj_lock);
    struct hwobj_rt *rt = hwobj_ensure_locked();
    if (!rt) { spin_unlock_irqrestore(&g_hwobj_lock, fl); return -ENOMEM; }
    struct board_desc *b = &rt->board;
    uint32_t eff = (b->base_caps | b->override_set) & ~b->override_clr;
    if (variant_out) *variant_out = b->variant;
    if (caps_out) *caps_out = eff;
    if (usb_caps_out) *usb_caps_out = b->usb_otg_host ? 3u : 1u; /* bit0=dev, bit1=host */
    if (sd_caps_out) *sd_caps_out = b->sd_width;
    spin_unlock_irqrestore(&g_hwobj_lock, fl);
    return 0;
}

XIP_TEXT int board_validate_pin(uint8_t gpio, uint8_t usage, bool check_safe_state)
{
    (void)usage;
    if (gpio > 48u) return -EINVAL;
    uint32_t fl = spin_lock_irqsave(&g_hwobj_lock);
    struct hwobj_rt *rt = hwobj_ensure_locked();
    if (!rt) { spin_unlock_irqrestore(&g_hwobj_lock, fl); return -ENOMEM; }
    bool resv = (gpio < 32u) ? ((rt->board.reserved_gpio_lo & (1u << gpio)) != 0u)
                             : ((rt->board.reserved_gpio_hi & (1u << (gpio - 32u))) != 0u);
    int rc = resv ? -EBUSY : 0;
    if (rc == 0 && check_safe_state && gpio < 32u) {
        if (rt->board.safe_pullup_lo & (1u << gpio)) rc = 1;      /* pull-up safe */
        else if (rt->board.safe_pulldown_lo & (1u << gpio)) rc = 2; /* pull-down safe */
    }
    spin_unlock_irqrestore(&g_hwobj_lock, fl);
    return rc;
}

XIP_TEXT int board_pin_alias_resolve(uint8_t alias_id, uint8_t *gpio_out, uint8_t *fn_out)
{
    static const struct { uint8_t gpio, fn; } aliases[] = {
        { 43u, 1u }, /* 0 = CONSOLE_TX */
        { 44u, 1u }, /* 1 = CONSOLE_RX */
        { 19u, 2u }, /* 2 = USB_DM */
        { 20u, 2u }, /* 3 = USB_DP */
        { 10u, 3u }, /* 4 = SPI2_CS */
        { 11u, 3u }, /* 5 = SPI2_MOSI */
        { 12u, 3u }, /* 6 = SPI2_CLK */
        { 13u, 3u }, /* 7 = SPI2_MISO */
        { 8u,  4u }, /* 8 = I2C0_SDA */
        { 9u,  4u }, /* 9 = I2C0_SCL */
        { 21u, 5u }, /* 10 = STATUS_LED */
    };
    if (alias_id >= ARRAY_SIZE(aliases)) return -ENOENT;
    if (gpio_out) *gpio_out = aliases[alias_id].gpio;
    if (fn_out) *fn_out = aliases[alias_id].fn;
    return 0;
}

XIP_TEXT int board_set_cap_override(uint32_t set_mask, uint32_t clr_mask, uint32_t *effective_out)
{
    uint32_t fl = spin_lock_irqsave(&g_hwobj_lock);
    struct hwobj_rt *rt = hwobj_ensure_locked();
    if (!rt) { spin_unlock_irqrestore(&g_hwobj_lock, fl); return -ENOMEM; }
    rt->board.override_set = set_mask;
    rt->board.override_clr = clr_mask;
    if (effective_out)
        *effective_out = (rt->board.base_caps | set_mask) & ~clr_mask;
    spin_unlock_irqrestore(&g_hwobj_lock, fl);
    return 0;
}

XIP_TEXT int board_cal_set(uint8_t slot, uint32_t key, int32_t value)
{
    if (slot >= HWOBJ_BOARD_CAL_MAX) return -EINVAL;
    uint32_t fl = spin_lock_irqsave(&g_hwobj_lock);
    struct hwobj_rt *rt = hwobj_ensure_locked();
    if (!rt) { spin_unlock_irqrestore(&g_hwobj_lock, fl); return -ENOMEM; }
    rt->board.cal[slot].used = 1u;
    rt->board.cal[slot].key = key;
    rt->board.cal[slot].value = value;
    spin_unlock_irqrestore(&g_hwobj_lock, fl);
    return 0;
}

XIP_TEXT int board_cal_get(uint8_t slot, uint32_t *key_out, int32_t *val_out)
{
    if (slot >= HWOBJ_BOARD_CAL_MAX) return -EINVAL;
    uint32_t fl = spin_lock_irqsave(&g_hwobj_lock);
    struct hwobj_rt *rt = hwobj_ensure_locked();
    if (!rt) { spin_unlock_irqrestore(&g_hwobj_lock, fl); return -ENOMEM; }
    if (!rt->board.cal[slot].used) { spin_unlock_irqrestore(&g_hwobj_lock, fl); return -ENOENT; }
    if (key_out) *key_out = rt->board.cal[slot].key;
    if (val_out) *val_out = rt->board.cal[slot].value;
    spin_unlock_irqrestore(&g_hwobj_lock, fl);
    return 0;
}

/* ================= §44 Hardware Execution Session Engine ================= */
static struct hwsess_slot *find_sess_locked(struct hwobj_rt *rt, uint32_t sess_id, int pid)
{
    for (uint32_t i = 0; i < HWOBJ_EXEC_MAX; i++) {
        if (rt->exec[i].used && rt->exec[i].id == sess_id && rt->exec[i].owner_pid == pid)
            return &rt->exec[i];
    }
    return NULL;
}

XIP_TEXT int hwsess_create(uint8_t kind, uint32_t target_handle, uint32_t group_id,
                           uint32_t param0, uint32_t param1, int pid, uint32_t *sess_out)
{
    if (!kind || kind > HWSESS_RES_BUNDLE || !sess_out) return -EINVAL;
    uint32_t fl = spin_lock_irqsave(&g_hwobj_lock);
    struct hwobj_rt *rt = hwobj_ensure_locked();
    if (!rt) { spin_unlock_irqrestore(&g_hwobj_lock, fl); return -ENOMEM; }
    if (target_handle && !lookup_locked(rt, target_handle)) {
        spin_unlock_irqrestore(&g_hwobj_lock, fl);
        return -ENOENT;
    }
    for (uint32_t i = 0; i < HWOBJ_EXEC_MAX; i++) {
        struct hwsess_slot *s = &rt->exec[i];
        if (!s->used) {
            uint32_t ng = s->gen + 1u;
            memset(s, 0, sizeof(*s));
            s->used = 1u; s->kind = kind; s->state = HWOBJ_ST_ARMED;
            s->id = rt->next_id++; s->gen = ng ? ng : 1u;
            s->target_handle = target_handle; s->group_id = group_id;
            s->owner_pid = pid; s->limit = param0; s->trig_thresh = param1;
            s->last_ts_us = (uint64_t)ktime_get_us();
            *sess_out = s->id;
            spin_unlock_irqrestore(&g_hwobj_lock, fl);
            return 0;
        }
    }
    spin_unlock_irqrestore(&g_hwobj_lock, fl);
    return -ENOSPC;
}

XIP_TEXT int hwsess_step(uint32_t sess_id, int pid, int32_t sample, uint32_t *out0, uint32_t *out1)
{
    uint32_t fl = spin_lock_irqsave(&g_hwobj_lock);
    if (!g_rt) { spin_unlock_irqrestore(&g_hwobj_lock, fl); return -ENOENT; }
    struct hwsess_slot *s = find_sess_locked(g_rt, sess_id, pid);
    if (!s) { spin_unlock_irqrestore(&g_hwobj_lock, fl); return -ENOENT; }
    if (s->state == HWOBJ_ST_OFF) { spin_unlock_irqrestore(&g_hwobj_lock, fl); return -ENODEV; }
    s->state = HWOBJ_ST_RUNNING;
    s->ring[s->ring_head % HWOBJ_PRETRIG_MAX] = sample;
    s->ring_head++;
    s->count++;
    s->accum += (uint32_t)(sample < 0 ? -sample : sample);
    s->last_ts_us = (uint64_t)ktime_get_us();
    int rc = 0;

    if (s->kind == HWSESS_FINITE_CAP || s->kind == HWSESS_BURST) {
        if (s->limit && s->count >= s->limit) { s->state = HWOBJ_ST_OFF; rc = 1; }
    } else if (s->kind == HWSESS_TRIGGERED || s->kind == HWSESS_WAKE_EVENT) {
        if (!s->triggered && (uint32_t)(sample < 0 ? -sample : sample) >= s->trig_thresh) {
            s->triggered = 1u;
            push_ev_locked(g_rt, (uint16_t)s->id, s->gen, HWOBJ_EV_TRIGGER, s->kind, (uint32_t)sample);
            rc = 1;
        }
    } else if (s->kind == HWSESS_PREPOST_TRIG) {
        if (!s->triggered && (uint32_t)(sample < 0 ? -sample : sample) >= s->trig_thresh) {
            s->triggered = 1u;
            s->post_left = s->limit ? s->limit : 4u;
            push_ev_locked(g_rt, (uint16_t)s->id, s->gen, HWOBJ_EV_TRIGGER, s->kind, (uint32_t)sample);
        } else if (s->triggered) {
            if (s->post_left > 0u) s->post_left--;
            if (s->post_left == 0u) { s->state = HWOBJ_ST_OFF; rc = 1; }
        }
    } else if (s->kind == HWSESS_COND_SEQ) {
        if ((sample & (int32_t)s->trig_thresh) != 0) rc = 1; /* branch taken */
    } else if (s->kind == HWSESS_SAFE_STATE) {
        s->accum = 0u; s->state = HWOBJ_ST_OFF; rc = 1;
    } else if (s->kind == HWSESS_SYNC_ACQ_GRP || s->kind == HWSESS_SYNC_OUT_GRP) {
        uint32_t peers = 0u;
        for (uint32_t i = 0; i < HWOBJ_EXEC_MAX; i++) {
            if (g_rt->exec[i].used && g_rt->exec[i].group_id == s->group_id && s->group_id)
                peers++;
        }
        if (out1) *out1 = peers;
    }

    if (out0) *out0 = s->count;
    if (out1 && s->kind != HWSESS_SYNC_ACQ_GRP && s->kind != HWSESS_SYNC_OUT_GRP) *out1 = s->accum;
    spin_unlock_irqrestore(&g_hwobj_lock, fl);
    return rc;
}

XIP_TEXT int hwsess_snap_save(uint32_t sess_id, int pid, struct hwobj_exec_snap *out)
{
    if (!out) return -EINVAL;
    uint32_t fl = spin_lock_irqsave(&g_hwobj_lock);
    if (!g_rt) { spin_unlock_irqrestore(&g_hwobj_lock, fl); return -ENOENT; }
    struct hwsess_slot *s = find_sess_locked(g_rt, sess_id, pid);
    if (!s) { spin_unlock_irqrestore(&g_hwobj_lock, fl); return -ENOENT; }
    memset(out, 0, sizeof(*out));
    out->sess_id = s->id; out->gen = s->gen;
    out->kind = s->kind; out->state = s->state; out->nwords = HWOBJ_SNAP_WORDS;
    out->words[0] = s->limit; out->words[1] = s->trig_thresh;
    out->words[2] = s->count; out->words[3] = s->accum;
    out->words[4] = s->post_left; out->words[5] = s->triggered;
    spin_unlock_irqrestore(&g_hwobj_lock, fl);
    return 0;
}

XIP_TEXT int hwsess_snap_restore(const struct hwobj_exec_snap *snap, int pid)
{
    if (!snap || snap->nwords < HWOBJ_SNAP_WORDS) return -EINVAL;
    uint32_t fl = spin_lock_irqsave(&g_hwobj_lock);
    if (!g_rt) { spin_unlock_irqrestore(&g_hwobj_lock, fl); return -ENOENT; }
    struct hwsess_slot *s = find_sess_locked(g_rt, snap->sess_id, pid);
    if (!s || s->gen != snap->gen) { spin_unlock_irqrestore(&g_hwobj_lock, fl); return -EAGAIN; }
    s->state = snap->state;
    s->limit = snap->words[0]; s->trig_thresh = snap->words[1];
    s->count = snap->words[2]; s->accum = snap->words[3];
    s->post_left = snap->words[4]; s->triggered = (uint8_t)(snap->words[5] & 1u);
    spin_unlock_irqrestore(&g_hwobj_lock, fl);
    return 0;
}

XIP_TEXT int hwsess_destroy(uint32_t sess_id, int pid)
{
    uint32_t fl = spin_lock_irqsave(&g_hwobj_lock);
    if (!g_rt) { spin_unlock_irqrestore(&g_hwobj_lock, fl); return -ENOENT; }
    struct hwsess_slot *s = find_sess_locked(g_rt, sess_id, pid);
    if (!s) { spin_unlock_irqrestore(&g_hwobj_lock, fl); return -ENOENT; }
    uint32_t g = s->gen;
    memset(s, 0, sizeof(*s));
    s->gen = g;
    spin_unlock_irqrestore(&g_hwobj_lock, fl);
    return 0;
}

XIP_TEXT void hwobj_release_pid(int pid)
{
    if (pid <= 0) return;
    uint32_t fl = spin_lock_irqsave(&g_hwobj_lock);
    if (!g_rt) { spin_unlock_irqrestore(&g_hwobj_lock, fl); return; }
    for (uint32_t i = 0; i < HWOBJ_UDRV_MAX; i++) {
        if (g_rt->udrv[i].used && g_rt->udrv[i].owner_pid == pid)
            udrv_release_slot_locked(g_rt, &g_rt->udrv[i]);
    }
    for (uint32_t i = 0; i < HWOBJ_EXEC_MAX; i++) {
        if (g_rt->exec[i].used && g_rt->exec[i].owner_pid == pid) {
            uint32_t g = g_rt->exec[i].gen;
            memset(&g_rt->exec[i], 0, sizeof(g_rt->exec[i]));
            g_rt->exec[i].gen = g;
        }
    }
    for (uint32_t i = 0; i < HWOBJ_MAX; i++) {
        if (g_rt->objs[i].used && g_rt->objs[i].owner_pid == pid && g_rt->objs[i].exclusive) {
            g_rt->objs[i].owner_pid = 0; g_rt->objs[i].exclusive = 0u;
            g_rt->objs[i].refcnt = 0u; g_rt->objs[i].state = HWOBJ_ST_OFF;
        }
    }
    spin_unlock_irqrestore(&g_hwobj_lock, fl);
}

#ifndef HOST_TEST
static XIP_TEXT int hwobj_ioctl(void *priv, struct vfs_file *f, uint32_t cmd, void *arg)
{
    (void)priv; (void)f;
    if (!arg) return -EINVAL;
    struct proc *p = proc_current();
    int pid = p ? p->pid : 0;
    struct dyad_hwobj_req *r = arg;
    switch (cmd) {
    case DYAD_HWOBJ_REG:
        return hwobj_register((uint16_t)r->arg0, (uint16_t)r->arg1, r->arg2, &r->handle);
    case DYAD_HWOBJ_OPEN:
        return hwobj_open(r->handle, pid, r->arg0 != 0u);
    case DYAD_HWOBJ_CLOSE:
        return hwobj_close(r->handle, pid);
    case DYAD_HWOBJ_STATE:
        return hwobj_set_state(r->handle, pid, (uint8_t)r->arg0);
    case DYAD_HWOBJ_INFO: {
        uint16_t k = 0; uint8_t st = 0; uint32_t g = 0, c = 0; int32_t op = 0;
        int rc = hwobj_get_info(r->handle, &k, &st, &g, &c, &op);
        r->out0 = k | ((uint32_t)st << 16); r->out1 = g; r->arg2 = c; r->arg1 = (uint32_t)op;
        return rc;
    }
    case DYAD_HWOBJ_ENUM: {
        uint32_t hs[4] = {0};
        int n = hwobj_enum_by_fn(r->arg0, hs, 4u);
        if (n < 0) return n;
        r->out0 = (uint32_t)n; r->out1 = hs[0]; r->handle = hs[1];
        return n;
    }
    case DYAD_HWOBJ_REVOKE:
        return hwobj_revoke(r->handle, r->arg0);
    case DYAD_HWOBJ_TX: {
        struct hwobj_tx_op op = { r->handle, r->arg0, r->arg1, r->arg2 };
        return hwobj_tx_run(&op, 1u, pid, r->out0 != 0u);
    }
    case DYAD_HWOBJ_RESULT_PUSH:
        return hwobj_record_result(r->handle, (int32_t)r->arg0, r->arg1, r->arg2, 0u, 0u);
    case DYAD_HWOBJ_RESULT_POP: {
        struct hwobj_res res;
        int rc = hwobj_pop_result(&res);
        if (rc == 0) { r->handle = res.handle; r->out0 = (uint32_t)res.status; r->out1 = res.actual_bytes; }
        return rc;
    }
    case DYAD_HWOBJ_EV_POP: {
        struct hwobj_ev ev;
        int rc = hwobj_pop_event(&ev);
        if (rc == 0) { r->handle = make_handle(ev.obj_id, ev.gen); r->out0 = ev.type | ((uint32_t)ev.arg8 << 8); r->out1 = ev.detail; }
        return rc;
    }
    case DYAD_HWOBJ_UDRV_OP: {
        uint32_t op = r->arg0;
        if (op == 0u) return udrv_sess_open(r->handle, pid, r->arg1 != 0u, &r->out0, &r->out1);
        if (op == 1u) return udrv_sess_close(r->arg1, pid);
        if (op == 2u) return udrv_sess_pin_dma(r->arg1, pid, (uintptr_t)r->arg2, r->out0 ? r->out0 : 64u);
        if (op == 3u) return udrv_sess_bind_clk_pwr(r->arg1, pid, r->arg2, r->out0);
        if (op == 4u) return udrv_sess_add_seq(r->arg1, pid, (uint8_t)(r->out0 & 1u), (uint16_t)(r->out0 >> 16), r->arg2);
        if (op == 5u) return udrv_sess_run_phase(r->arg1, pid, (uint8_t)r->arg2);
        if (op == 6u) return udrv_sess_txrx(r->arg1, pid, r->arg2 & 7u, r->out0, (r->arg2 & 8u) != 0u, &r->out1);
        return -EINVAL;
    }
    case DYAD_HWOBJ_BOARD_OP: {
        uint32_t op = r->arg0;
        if (op == 0u) return board_select_variant((uint8_t)r->arg1);
        if (op == 1u) {
            uint8_t v = 0; uint32_t c = 0, u = 0, sd = 0;
            int rc = board_get_variant(&v, &c, &u, &sd);
            r->out0 = v | (sd << 8) | (u << 16); r->out1 = c;
            return rc;
        }
        if (op == 2u) return board_validate_pin((uint8_t)r->arg1, (uint8_t)r->arg2, true);
        if (op == 3u) {
            uint8_t g = 0, fn = 0;
            int rc = board_pin_alias_resolve((uint8_t)r->arg1, &g, &fn);
            r->out0 = g; r->out1 = fn;
            return rc;
        }
        if (op == 4u) return board_set_cap_override(r->arg1, r->arg2, &r->out0);
        if (op == 5u) return board_cal_set((uint8_t)r->arg1, r->arg2, (int32_t)r->out0);
        if (op == 6u) {
            uint32_t k = 0; int32_t v = 0;
            int rc = board_cal_get((uint8_t)r->arg1, &k, &v);
            r->out0 = k; r->out1 = (uint32_t)v;
            return rc;
        }
        return -EINVAL;
    }
    case DYAD_HWOBJ_SESS_OP: {
        uint32_t op = r->arg0;
        if (op == 0u) return hwsess_create((uint8_t)r->arg1, r->handle, r->arg2 & 0xffu, r->arg2 >> 8, r->out0, pid, &r->out1);
        if (op == 1u) return hwsess_step(r->arg1, pid, (int32_t)r->arg2, &r->out0, &r->out1);
        if (op == 2u) return hwsess_destroy(r->arg1, pid);
        if (op == 3u) {
            struct hwobj_exec_snap sn;
            int rc = hwsess_snap_save(r->arg1, pid, &sn);
            if (rc == 0) { r->out0 = sn.gen; r->out1 = sn.words[2]; }
            return rc;
        }
        return -EINVAL;
    }
    default:
        return -ENOTTY;
    }
}

static const struct dev_ops hwobj_ops = { .ioctl = hwobj_ioctl };

static int hwobj_dev_init(void)
{
    return dev_register("hwobj", &hwobj_ops, NULL, DEV_F_LOCAL_ONLY);
}
driver_initcall(hwobj_dev_init);
#endif
