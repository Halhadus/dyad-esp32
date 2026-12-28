/* SPDX-License-Identifier: GPL-3.0-or-later */
/* CPU/SMP Policy (§2), Compute Job ABI (§3), Memory Hierarchy (§4),
 * GPIO/Pin Control (§8), Clock/Reset/Power (§9), and Timer Objects (§10).
 * Lazy-allocated from internal heap (4 B static BSS). */
#include <dyad/kernel.h>
#include <dyad/gpio.h>
#include <dyad/hw_ctl.h>
#include <dyad/hw_coreext.h>
#include <dyad/hw_abi9.h>
#include <dyad/mm.h>
#include <dyad/sync.h>
#ifndef HOST_TEST
#include <dyad/dev.h>
#include <dyad/proc.h>
#include <uapi/dyad/ioctl.h>
#endif

struct hwc_cpu { uint8_t isolated; uint32_t min_mhz, max_mhz, win_us, load; };
struct hwc_job { uint8_t used, done, op, backend; uint32_t id, bytes, dep_id, est_us, act_us; };
struct hwc_mem { uint8_t used, zone; uint16_t rsv; uint32_t id, bytes, caps; };
struct hwc_pin { uint8_t drive, pull, edge, flags; int32_t owner_pid; };
struct hwc_clk { uint8_t parent; uint32_t div, refcnt, actual_hz; };
struct hwc_tmr { uint8_t used, mode, reserved; uint8_t rsv; uint32_t id; int32_t owner_pid; uint64_t period_us, next_us; };

struct hwc_state {
    struct hwc_cpu cpus[2];
    struct hwc_job jobs[HWC_MAX_COMPUTE];
    struct hwc_mem mems[HWC_MAX_MEMDESC];
    uint32_t used_int_bytes, used_psram_bytes;
    uint32_t gpio_out_lo, gpio_owned_lo, gpio_owned_hi;
    struct hwc_pin pins[49];
    struct hwc_clk clks[HWC_MAX_CLKS];
    uint32_t pwr_ref[HWC_MAX_PWRDOM];
    uint8_t  rst_hold[HWC_MAX_PWRDOM];
    struct hwc_tmr tmrs[HWC_MAX_TIMERS];
    uint32_t next_id;
};

static struct hwc_state *g_hwc = NULL;
static spinlock_t g_hwc_lock = SPINLOCK_INIT;

static XIP_TEXT struct hwc_state *hwc_ensure(void)
{
    if (g_hwc) return g_hwc;
    g_hwc = kzalloc(sizeof(*g_hwc), MEM_INTERNAL);
    if (!g_hwc) return NULL;
    g_hwc->next_id = 1u;
    for (int c = 0; c < 2; c++) { g_hwc->cpus[c].min_mhz = 80u; g_hwc->cpus[c].max_mhz = 240u; }
    return g_hwc;
}

/* ================= §2 CPU/SMP ================= */
XIP_TEXT int hwc_cpu_set_policy(uint8_t core, bool iso, uint32_t min_mhz, uint32_t max_mhz, uint32_t win_us)
{
    if (core > 1u || !min_mhz || min_mhz > max_mhz || max_mhz > 240u) return -EINVAL;
    uint32_t fl = spin_lock_irqsave(&g_hwc_lock);
    struct hwc_state *st = hwc_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hwc_lock, fl); return -ENOMEM; }
    st->cpus[core].isolated = iso ? 1u : 0u;
    st->cpus[core].min_mhz = min_mhz;
    st->cpus[core].max_mhz = max_mhz;
    st->cpus[core].win_us = win_us;
    spin_unlock_irqrestore(&g_hwc_lock, fl);
    return 0;
}

XIP_TEXT int hwc_cpu_pick_core(uint8_t pref_mask, bool latency_sens, bool simd_heavy, uint8_t *core_out)
{
    if (!core_out || !(pref_mask & 3u)) return -EINVAL;
    uint32_t fl = spin_lock_irqsave(&g_hwc_lock);
    struct hwc_state *st = hwc_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hwc_lock, fl); return -ENOMEM; }
    int pick = -1;
    for (int c = 0; c < 2; c++) {
        if (!(pref_mask & (1u << c))) continue;
        if (!latency_sens && st->cpus[c].isolated) continue;
        if (pick < 0 || (simd_heavy && st->cpus[c].max_mhz > st->cpus[pick].max_mhz) ||
            st->cpus[c].load < st->cpus[pick].load) pick = c;
    }
    if (pick < 0) pick = (pref_mask & 1u) ? 0 : 1;
    st->cpus[pick].load++;
    *core_out = (uint8_t)pick;
    spin_unlock_irqrestore(&g_hwc_lock, fl);
    return 0;
}

/* ================= §3 Compute Job ABI ================= */
XIP_TEXT int hwc_compute_submit(uint8_t op, uint8_t be, uint32_t bytes, uint32_t dep_id, uint32_t *id_out, uint32_t *cost_out)
{
    if (!bytes || !id_out) return -EINVAL;
    uint32_t fl = spin_lock_irqsave(&g_hwc_lock);
    struct hwc_state *st = hwc_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hwc_lock, fl); return -ENOMEM; }
    for (uint32_t i = 0; i < HWC_MAX_COMPUTE; i++) {
        if (!st->jobs[i].used) {
            struct hwc_job *j = &st->jobs[i];
            memset(j, 0, sizeof(*j));
            j->used = 1u; j->op = op; j->backend = be;
            j->id = st->next_id++; j->bytes = bytes; j->dep_id = dep_id;
            j->est_us = (bytes / (be ? 64u : 16u)) + 4u;
            *id_out = j->id;
            if (cost_out) *cost_out = j->est_us;
            spin_unlock_irqrestore(&g_hwc_lock, fl);
            return 0;
        }
    }
    spin_unlock_irqrestore(&g_hwc_lock, fl);
    return -ENOSPC;
}

XIP_TEXT int hwc_compute_complete(uint32_t id, uint32_t act_us)
{
    uint32_t fl = spin_lock_irqsave(&g_hwc_lock);
    if (!g_hwc) { spin_unlock_irqrestore(&g_hwc_lock, fl); return -ENOENT; }
    for (uint32_t i = 0; i < HWC_MAX_COMPUTE; i++) {
        if (g_hwc->jobs[i].used && g_hwc->jobs[i].id == id) {
            g_hwc->jobs[i].done = 1u; g_hwc->jobs[i].act_us = act_us; g_hwc->jobs[i].used = 0u;
            spin_unlock_irqrestore(&g_hwc_lock, fl);
            return 0;
        }
    }
    spin_unlock_irqrestore(&g_hwc_lock, fl);
    return -ENOENT;
}

/* ================= §4 Memory Hierarchy ================= */
XIP_TEXT int hwc_mem_admit(uint32_t bytes, uint32_t req_caps, bool strict_zone, uint32_t *id_out, uint32_t *zone_out)
{
    if (!bytes || !id_out) return -EINVAL;
    uint32_t fl = spin_lock_irqsave(&g_hwc_lock);
    struct hwc_state *st = hwc_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hwc_lock, fl); return -ENOMEM; }
    bool want_psram = (req_caps & 2u) != 0u;
    uint8_t zone = want_psram ? 1u : 0u;
    if (zone == 0u && (bytes > 65536u || st->used_int_bytes > 65536u - bytes)) {
        if (strict_zone) { spin_unlock_irqrestore(&g_hwc_lock, fl); return -ENOMEM; }
        zone = 1u;
    }
    if (zone == 1u && (bytes > (2u * 1024u * 1024u) || st->used_psram_bytes > (2u * 1024u * 1024u) - bytes)) {
        spin_unlock_irqrestore(&g_hwc_lock, fl);
        return -ENOMEM;
    }
    for (uint32_t i = 0; i < HWC_MAX_MEMDESC; i++) {
        if (!st->mems[i].used) {
            st->mems[i].used = 1u; st->mems[i].zone = zone;
            st->mems[i].id = st->next_id++; st->mems[i].bytes = bytes; st->mems[i].caps = req_caps;
            if (zone == 0u) st->used_int_bytes += bytes; else st->used_psram_bytes += bytes;
            *id_out = st->mems[i].id;
            if (zone_out) *zone_out = zone;
            spin_unlock_irqrestore(&g_hwc_lock, fl);
            return 0;
        }
    }
    spin_unlock_irqrestore(&g_hwc_lock, fl);
    return -ENOSPC;
}

XIP_TEXT int hwc_mem_release(uint32_t id)
{
    uint32_t fl = spin_lock_irqsave(&g_hwc_lock);
    if (!g_hwc) { spin_unlock_irqrestore(&g_hwc_lock, fl); return -ENOENT; }
    for (uint32_t i = 0; i < HWC_MAX_MEMDESC; i++) {
        if (g_hwc->mems[i].used && g_hwc->mems[i].id == id) {
            if (g_hwc->mems[i].zone == 0u && g_hwc->used_int_bytes >= g_hwc->mems[i].bytes)
                g_hwc->used_int_bytes -= g_hwc->mems[i].bytes;
            else if (g_hwc->mems[i].zone == 1u && g_hwc->used_psram_bytes >= g_hwc->mems[i].bytes)
                g_hwc->used_psram_bytes -= g_hwc->mems[i].bytes;
            g_hwc->mems[i].used = 0u;
            spin_unlock_irqrestore(&g_hwc_lock, fl);
            return 0;
        }
    }
    spin_unlock_irqrestore(&g_hwc_lock, fl);
    return -ENOENT;
}

XIP_TEXT int hwc_mem_frag_stats(uint32_t *ui, uint32_t *up, uint32_t *act)
{
    uint32_t fl = spin_lock_irqsave(&g_hwc_lock);
    uint32_t cnt = 0u;
    if (g_hwc) {
        if (ui) *ui = g_hwc->used_int_bytes;
        if (up) *up = g_hwc->used_psram_bytes;
        for (uint32_t i = 0; i < HWC_MAX_MEMDESC; i++) if (g_hwc->mems[i].used) cnt++;
    } else { if (ui) *ui = 0u; if (up) *up = 0u; }
    if (act) *act = cnt;
    spin_unlock_irqrestore(&g_hwc_lock, fl);
    return 0;
}

/* ================= §8 GPIO / Pinmux ================= */
XIP_TEXT int hwc_gpio_claim_group(uint32_t lo, uint32_t hi, int pid)
{
    if (lo & gpio_strap_reserved_mask()) return -EBUSY;
    uint32_t fl = spin_lock_irqsave(&g_hwc_lock);
    struct hwc_state *st = hwc_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hwc_lock, fl); return -ENOMEM; }
    if ((st->gpio_owned_lo & lo) || (st->gpio_owned_hi & hi)) {
        spin_unlock_irqrestore(&g_hwc_lock, fl);
        return -EBUSY;
    }
    st->gpio_owned_lo |= lo; st->gpio_owned_hi |= hi;
    for (uint8_t p = 0; p < 32u; p++) if (lo & (1u << p)) st->pins[p].owner_pid = pid;
    for (uint8_t p = 32u; p <= 48u; p++) if (hi & (1u << (p - 32u))) st->pins[p].owner_pid = pid;
    spin_unlock_irqrestore(&g_hwc_lock, fl);
    return 0;
}

XIP_TEXT int hwc_gpio_atomic_set_clr(uint32_t set_m, uint32_t clr_m, uint32_t *out)
{
    if ((set_m | clr_m) & gpio_strap_reserved_mask()) return -EBUSY;
    uint32_t fl = spin_lock_irqsave(&g_hwc_lock);
    struct hwc_state *st = hwc_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hwc_lock, fl); return -ENOMEM; }
    st->gpio_out_lo = (st->gpio_out_lo & ~clr_m) | set_m;
    if (out) *out = st->gpio_out_lo;
    spin_unlock_irqrestore(&g_hwc_lock, fl);
    return 0;
}

XIP_TEXT int hwc_gpio_cfg_pin(uint8_t pin, uint8_t drive, uint8_t pull, uint8_t edge, bool od, bool hold, bool wk)
{
    if (pin > 48u || drive > 3u || pull > 2u || edge > 5u) return -EINVAL;
    if (gpio_pin_is_strap_reserved(pin)) return -EBUSY;
    uint32_t fl = spin_lock_irqsave(&g_hwc_lock);
    struct hwc_state *st = hwc_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hwc_lock, fl); return -ENOMEM; }
    st->pins[pin].drive = drive; st->pins[pin].pull = pull; st->pins[pin].edge = edge;
    st->pins[pin].flags = (od ? 1u : 0u) | (hold ? 2u : 0u) | (wk ? 4u : 0u);
    spin_unlock_irqrestore(&g_hwc_lock, fl);
    return 0;
}

XIP_TEXT int hwc_gpio_get_caps(uint8_t pin, uint32_t *caps_out)
{
    if (pin > 48u || !caps_out) return -EINVAL;
    /* bit0=in, bit1=out, bit2=rtc, bit3=touch, bit4=adc, bit5=wakeup, bit6=strapping */
    uint32_t c = 0x03u;
    if (pin <= 21u) c |= 0x24u;
    if (pin >= 1u && pin <= 14u) c |= 0x08u;
    if (pin >= 1u && pin <= 20u) c |= 0x10u;
    if (pin == 0u || pin == 3u || pin == 45u || pin == 46u) c |= 0x40u;
    *caps_out = c;
    return 0;
}

/* ================= §9 Clock / Reset / Power ================= */
XIP_TEXT int hwc_clk_set_parent(uint8_t clk_id, uint8_t parent_id, uint32_t div, uint32_t *actual_out)
{
    if (clk_id >= HWC_MAX_CLKS || parent_id > 3u || !div) return -EINVAL;
    static const uint32_t src_hz[4] = { 40000000u, 80000000u, 160000000u, 240000000u };
    uint32_t fl = spin_lock_irqsave(&g_hwc_lock);
    struct hwc_state *st = hwc_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hwc_lock, fl); return -ENOMEM; }
    st->clks[clk_id].parent = parent_id;
    st->clks[clk_id].div = div;
    st->clks[clk_id].actual_hz = src_hz[parent_id] / div;
    if (actual_out) *actual_out = st->clks[clk_id].actual_hz;
    spin_unlock_irqrestore(&g_hwc_lock, fl);
    return 0;
}

XIP_TEXT int hwc_clk_gate(uint8_t clk_id, bool enable, uint32_t *ref_out)
{
    if (clk_id >= HWC_MAX_CLKS) return -EINVAL;
    uint32_t fl = spin_lock_irqsave(&g_hwc_lock);
    struct hwc_state *st = hwc_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hwc_lock, fl); return -ENOMEM; }
    if (enable) st->clks[clk_id].refcnt++;
    else if (st->clks[clk_id].refcnt > 0u) st->clks[clk_id].refcnt--;
    if (ref_out) *ref_out = st->clks[clk_id].refcnt;
    spin_unlock_irqrestore(&g_hwc_lock, fl);
    return 0;
}

XIP_TEXT int hwc_pwr_domain_ref(uint8_t dom_id, bool get, uint32_t *ref_out)
{
    if (dom_id >= HWC_MAX_PWRDOM) return -EINVAL;
    uint32_t fl = spin_lock_irqsave(&g_hwc_lock);
    struct hwc_state *st = hwc_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hwc_lock, fl); return -ENOMEM; }
    if (get) st->pwr_ref[dom_id]++;
    else if (st->pwr_ref[dom_id] > 0u) st->pwr_ref[dom_id]--;
    if (ref_out) *ref_out = st->pwr_ref[dom_id];
    spin_unlock_irqrestore(&g_hwc_lock, fl);
    return 0;
}

XIP_TEXT int hwc_rst_pulse(uint8_t dom_id, bool hold)
{
    if (dom_id >= HWC_MAX_PWRDOM) return -EINVAL;
    uint32_t fl = spin_lock_irqsave(&g_hwc_lock);
    struct hwc_state *st = hwc_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hwc_lock, fl); return -ENOMEM; }
    st->rst_hold[dom_id] = hold ? 1u : 0u;
    spin_unlock_irqrestore(&g_hwc_lock, fl);
    return 0;
}

/* ================= §10 Timer Objects ================= */
XIP_TEXT int hwc_timer_alloc(uint8_t mode, uint64_t period_us, bool reserved, int pid, uint32_t *tid_out)
{
    if (!period_us || !tid_out) return -EINVAL;
    uint32_t fl = spin_lock_irqsave(&g_hwc_lock);
    struct hwc_state *st = hwc_ensure();
    if (!st) { spin_unlock_irqrestore(&g_hwc_lock, fl); return -ENOMEM; }
    for (uint32_t i = 0; i < HWC_MAX_TIMERS; i++) {
        if (!st->tmrs[i].used) {
            st->tmrs[i].used = 1u; st->tmrs[i].mode = mode; st->tmrs[i].reserved = reserved ? 1u : 0u;
            st->tmrs[i].id = st->next_id++; st->tmrs[i].owner_pid = pid;
            st->tmrs[i].period_us = period_us; st->tmrs[i].next_us = period_us;
            *tid_out = st->tmrs[i].id;
            spin_unlock_irqrestore(&g_hwc_lock, fl);
            return 0;
        }
    }
    spin_unlock_irqrestore(&g_hwc_lock, fl);
    return -ENOSPC;
}

XIP_TEXT int hwc_timer_fire(uint32_t tid, uint64_t now_us, uint64_t *next_out)
{
    uint32_t fl = spin_lock_irqsave(&g_hwc_lock);
    if (!g_hwc) { spin_unlock_irqrestore(&g_hwc_lock, fl); return -ENOENT; }
    for (uint32_t i = 0; i < HWC_MAX_TIMERS; i++) {
        struct hwc_tmr *t = &g_hwc->tmrs[i];
        if (t->used && t->id == tid) {
            t->next_us = t->mode ? (now_us + t->period_us) : 0u;
            if (next_out) *next_out = t->next_us;
            if (!t->mode) t->used = 0u;
            spin_unlock_irqrestore(&g_hwc_lock, fl);
            return 0;
        }
    }
    spin_unlock_irqrestore(&g_hwc_lock, fl);
    return -ENOENT;
}

XIP_TEXT int hwc_timer_free(uint32_t tid, int pid)
{
    uint32_t fl = spin_lock_irqsave(&g_hwc_lock);
    if (!g_hwc) { spin_unlock_irqrestore(&g_hwc_lock, fl); return -ENOENT; }
    for (uint32_t i = 0; i < HWC_MAX_TIMERS; i++) {
        if (g_hwc->tmrs[i].used && g_hwc->tmrs[i].id == tid && g_hwc->tmrs[i].owner_pid == pid) {
            g_hwc->tmrs[i].used = 0u;
            spin_unlock_irqrestore(&g_hwc_lock, fl);
            return 0;
        }
    }
    spin_unlock_irqrestore(&g_hwc_lock, fl);
    return -ENOENT;
}

XIP_TEXT void hwc_release_pid(int pid)
{
    if (pid <= 0) return;
    uint32_t fl = spin_lock_irqsave(&g_hwc_lock);
    if (!g_hwc) { spin_unlock_irqrestore(&g_hwc_lock, fl); return; }
    for (uint8_t p = 0; p < 49u; p++) {
        if (g_hwc->pins[p].owner_pid == pid) {
            g_hwc->pins[p].owner_pid = 0;
            if (p < 32u) g_hwc->gpio_owned_lo &= ~(1u << p);
            else g_hwc->gpio_owned_hi &= ~(1u << (p - 32u));
        }
    }
    for (uint32_t i = 0; i < HWC_MAX_TIMERS; i++)
        if (g_hwc->tmrs[i].used && g_hwc->tmrs[i].owner_pid == pid) g_hwc->tmrs[i].used = 0u;
    spin_unlock_irqrestore(&g_hwc_lock, fl);
}

#ifndef HOST_TEST
static XIP_TEXT int hwctl_ioctl(void *priv, struct vfs_file *f, uint32_t cmd, void *arg)
{
    (void)priv; (void)f;
    if (!arg) return -EINVAL;
    struct proc *p = proc_current();
    int pid = p ? p->pid : 0;
    struct dyad_hwc_req *r = arg;
    switch (cmd) {
    case DYAD_HWC_CPU_OP:
        if (r->op == 0u) return hwc_cpu_set_policy((uint8_t)r->arg0, (r->arg1 & 1u) != 0u, r->arg2 & 0xffffu, (r->arg2 >> 16) ? (r->arg2 >> 16) : 240u, r->out0);
        if (r->op == 1u) { uint8_t c = 0; int rc = hwc_cpu_pick_core((uint8_t)r->arg0, (r->arg1 & 1u) != 0u, (r->arg1 & 2u) != 0u, &c); r->out0 = c; return rc; }
        return -EINVAL;
    case DYAD_HWC_COMPUTE_OP:
        if (r->op == 0u) return hwc_compute_submit((uint8_t)r->arg0, (uint8_t)r->arg1, r->arg2, 0u, &r->out0, &r->out1);
        return hwc_compute_complete(r->arg0, r->arg1);
    case DYAD_HWC_MEM_OP:
        if (r->op == 0u) return hwc_mem_admit(r->arg0, r->arg1, r->arg2 != 0u, &r->out0, &r->out1);
        if (r->op == 1u) return hwc_mem_release(r->arg0);
        return hwc_mem_frag_stats(&r->out0, &r->out1, &r->arg2);
    case DYAD_HWC_GPIO_OP:
        if (r->op == 0u) return hwc_gpio_claim_group(r->arg0, r->arg1, pid);
        if (r->op == 1u) return hwc_gpio_atomic_set_clr(r->arg0, r->arg1, &r->out0);
        if (r->op == 2u) return hwc_gpio_cfg_pin((uint8_t)r->arg0, (uint8_t)(r->arg1 & 3u), (uint8_t)((r->arg1 >> 2) & 3u), (uint8_t)((r->arg1 >> 4) & 7u), (r->arg2 & 1u) != 0u, (r->arg2 & 2u) != 0u, (r->arg2 & 4u) != 0u);
        return hwc_gpio_get_caps((uint8_t)r->arg0, &r->out0);
    case DYAD_HWC_CLK_PWR_OP:
        if (r->op == 0u) return hwc_clk_set_parent((uint8_t)r->arg0, (uint8_t)r->arg1, r->arg2, &r->out0);
        if (r->op == 1u) return hwc_clk_gate((uint8_t)r->arg0, r->arg1 != 0u, &r->out0);
        if (r->op == 2u) return hwc_pwr_domain_ref((uint8_t)r->arg0, r->arg1 != 0u, &r->out0);
        return hwc_rst_pulse((uint8_t)r->arg0, r->arg1 != 0u);
    case DYAD_HWC_TIMER_OP:
        if (r->op == 0u) return hwc_timer_alloc((uint8_t)r->arg0, r->arg1, r->arg2 != 0u, pid, &r->out0);
        if (r->op == 1u) { uint64_t nxt = 0; int rc = hwc_timer_fire(r->arg0, r->arg1, &nxt); r->out0 = (uint32_t)nxt; return rc; }
        return hwc_timer_free(r->arg0, pid);
    case DYAD_HWCX_SYS_OP:
        if (r->op == 0u) return hwcx_opctx_open(r->arg0, r->arg1, r->arg2, pid, &r->out0);
        if (r->op == 1u) return hwcx_xcore_call((uint8_t)r->arg0, r->arg1, r->arg2, &r->out0);
        if (r->op == 2u) { bool ov = false; int rc = hwcx_sched_contract((uint8_t)r->arg0, r->arg1, r->arg2, &ov); r->out0 = ov ? 1u : 0u; return rc; }
        if (r->op == 3u) return hwcx_buf_alloc(r->arg0 ? r->arg0 : 64u, r->arg1, 16u, r->arg2 != 0u, &r->out0);
        if (r->op == 4u) { uint64_t ao = 0; int rc = hwcx_simd_cfg((uint8_t)r->arg0, r->arg1 != 0u, r->arg2, &ao); r->out0 = (uint32_t)ao; return rc; }
        return hwcx_graph_op((uint8_t)r->arg0, r->arg1, r->arg2, 0u, 0u, &r->out0);
    case DYAD_HWCX_MEM_DMA_OP:
        if (r->op == 0u) return hwcx_mm_alloc_adv(r->arg0 ? r->arg0 : 64u, 32u, (uint8_t)r->arg1, (r->arg2 & 1u) != 0u, (r->arg2 & 2u) != 0u, &r->out0);
        if (r->op == 1u) return hwcx_mm_export_loan(r->arg0, (uint8_t)r->arg1, (int)r->arg2, &r->out0);
        if (r->op == 2u) { bool pr = false; int rc = hwcx_mm_tier_eval(r->arg0, r->arg1, r->arg2, &r->out0, &pr); r->out1 = pr ? 1u : 0u; return rc; }
        if (r->op == 3u) return hwcx_mm_sg_ring(r->arg0, r->arg1, &r->out0);
        if (r->op == 4u) return hwcx_dma_adv((uint8_t)r->arg0, 0u, r->arg1, r->arg2, &r->out0);
        if (r->op == 5u) return hwcx_aio_sg(r->arg0 ? r->arg0 : 1u, r->arg1 ? r->arg1 : 64u, (uint8_t)r->arg2, &r->out0);
        return hwcx_irq_caps((uint8_t)r->arg0, &r->out0);
    case DYAD_HWCX_GPIO_CLK_OP:
        if (r->op == 0u) return hwcx_gpio_cfg_adv((uint8_t)r->arg0, (uint8_t)r->arg1, (uint8_t)(r->arg1 >> 8), (r->arg2 & 1u) != 0u, (r->arg2 & 2u) != 0u, (uint8_t)(r->arg2 >> 8));
        if (r->op == 1u) return hwcx_gpio_route((uint8_t)r->arg0, (uint8_t)r->arg1, (r->arg2 & 1u) != 0u, (uint8_t)(r->arg2 >> 8), pid, &r->out0);
        if (r->op == 2u) return hwcx_gpio_edge_push((uint8_t)r->arg0, r->arg1, 0u, r->arg2, &r->out0);
        if (r->op == 3u) return hwcx_clk_info((uint8_t)r->arg0, &r->out0, &r->out1);
        if (r->op == 4u) return hwcx_clk_cal((uint8_t)r->arg0, (int32_t)r->arg1, (uint8_t)r->arg2, &r->out0);
        if (r->op == 5u) { bool dn = false; int rc = hwcx_rst_verify((uint8_t)r->arg0, &dn, &r->out0); r->out1 = dn ? 1u : 0u; return rc; }
        if (r->op == 6u) return hwcx_tmr_caps((uint8_t)r->arg0, &r->out0, &r->out1);
        if (r->op == 7u) return hwcx_tmr_ctl((uint8_t)r->arg0, (uint8_t)r->arg1, r->arg2, 0u, true, &r->out0);
        return hwcx_tmr_evt((uint8_t)r->arg0, r->arg1, (int32_t)r->arg2, false, &r->out0);
    case DYAD_HWCX_RT_BOARD_OP:
        if (r->op == 0u) return hwcx_rt_pi_op((uint8_t)r->arg0, r->arg1, r->arg2, 1u, &r->out0);
        if (r->op == 1u) return hwcx_sync_adv((uint8_t)r->arg0, r->arg1, r->arg2, pid, &r->out0);
        if (r->op == 2u) return hwcx_udev_op((uint8_t)r->arg0, r->arg1, r->arg2, 0u, pid, &r->out0);
        return hwcx_board_desc((uint8_t)r->arg0, r->arg1, r->arg2, &r->out0, &r->out1);
    case DYAD_HAB_OP_A:
        if (r->op == 0u) return hab_xtensa_win((uint8_t)r->arg0, r->arg1, r->arg2 ? r->arg2 : 100u, 0x1u, 0u, &r->out0);
        if (r->op == 1u) return hab_mem_policy(r->arg0, (uint8_t)r->arg1, (r->arg2 & 1u) != 0u, (r->arg2 & 2u) != 0u, &r->out0);
        if (r->op == 2u) { bool dg = false; int rc = hab_negotiate(r->arg0, r->arg1, (r->arg2 & 1u) != 0u, (r->arg2 & 2u) != 0u, &r->out0, &dg); r->out1 = dg ? 1u : 0u; return rc; }
        if (r->op == 3u) return hab_qos_reneg(r->arg0, r->arg1, r->arg2 ? r->arg2 : r->arg1, &r->out0);
        if (r->op == 4u) return hab_sublease(r->arg0, pid, (int)r->arg1, (uint8_t)r->arg2, &r->out0);
        { bool ac = false; int rc = hab_epoch_replay(r->arg0, r->arg1, &r->out0, &ac); r->out1 = ac ? 1u : 0u; return rc; }
    case DYAD_HAB_OP_B:
        if (r->op == 0u) return hab_buf_view(r->arg0, (uint8_t)r->arg1, 0u, r->arg2 ? r->arg2 : 64u, true, &r->out0);
        if (r->op == 1u) return hab_buf_credit(r->arg0, (int32_t)r->arg1, &r->out0, &r->out1);
        if (r->op == 2u) return hab_timing_cfg((uint8_t)r->arg0, r->arg1, r->arg2, 0, 1000u, &r->out0);
        if (r->op == 3u) return hab_trigger_rearm((uint8_t)r->arg0, r->arg1, r->arg2, &r->out0);
        if (r->op == 4u) return hab_gpio_elec((uint8_t)r->arg0, (uint8_t)r->arg1, (r->arg2 & 1u) != 0u, (r->arg2 & 2u) != 0u, pid, &r->out0);
        if (r->op == 5u) return hab_analog_quiet(r->arg0, (uint8_t)r->arg1, r->arg2 != 0u, &r->out0);
        if (r->op == 6u) return hab_manifest_admit(r->arg0 ? r->arg0 : 1u, r->arg1, r->arg2, &r->out0, &r->out1);
        if (r->op == 7u) return hab_ring_submit(r->arg0 ? r->arg0 : 1u, r->arg1, &r->out0, &r->out1);
        return hab_raw_bridge((uint8_t)r->arg0, r->arg1, r->arg2, pid, &r->out0);
    default:
        return -ENOTTY;
    }
}

static const struct dev_ops hwctl_ops = { .ioctl = hwctl_ioctl };
static int hwctl_dev_init(void) { return dev_register("hwctl", &hwctl_ops, NULL, DEV_F_LOCAL_ONLY); }
driver_initcall(hwctl_dev_init);
#endif
