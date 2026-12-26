/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Unified hardware object & session manager with lazy registry allocation (zero BSS pool). */
#include <dyad/kernel.h>
#include <dyad/hw_session.h>
#include <dyad/hwcap.h>
#include <dyad/mm.h>
#include <dyad/sync.h>
#include <dyad/time.h>
#ifndef HOST_TEST
#include <dyad/dev.h>
#include <dyad/proc.h>
#include <uapi/dyad/ioctl.h>
#endif

#define HWS_SUB_MAX 8u

struct hws_slot {
    uint32_t              gen;
    uint16_t              hw_id;
    uint16_t              flags;
    int32_t               owner_pid;
    uint8_t               used;
    uint8_t               state;
    uint8_t               quarantined;
    uint8_t               revoking;
    uint32_t              fault_count;
    struct dyad_hw_result last_res;
    hws_revoke_cb_t       revoke_cb;
    void                 *revoke_arg;
};

struct hws_sub {
    uint8_t        used;
    uint16_t       hw_id; /* 0 = wildcard */
    hws_state_cb_t cb;
    void          *arg;
};

/* Minimal BSS footprint: lazy heap-allocated registry pointer */
static struct hws_slot *g_slots = NULL;
static struct hws_sub  *g_subs = NULL;
static uint16_t         g_max_slots = 0u;
static uint32_t         g_gen_seq = 1u;
static spinlock_t       g_hws_lock = SPINLOCK_INIT;

static inline hws_handle_t hws_make_handle(uint32_t idx, uint32_t gen)
{
    return ((gen & 0xffffffu) << 8) | ((idx + 1u) & 0xffu);
}

static inline int hws_decode_locked(hws_handle_t h, uint32_t *idx_out)
{
    if (h == HWS_INVALID || !g_slots) return -EINVAL;
    uint32_t idx = (h & 0xffu);
    uint32_t gen = (h >> 8) & 0xffffffu;
    if (idx == 0u || idx > g_max_slots) return -EINVAL;
    idx--;
    if (!g_slots[idx].used || (g_slots[idx].gen & 0xffffffu) != gen) return -ENOENT;
    *idx_out = idx;
    return 0;
}

static bool hws_transition_valid(enum dyad_hw_state cur, enum dyad_hw_state next)
{
    if (cur == next) return true;
    switch (cur) {
    case HW_ST_OFF:        return next == HW_ST_CONFIGURED || next == HW_ST_RESETTING;
    case HW_ST_CONFIGURED: return next == HW_ST_OFF || next == HW_ST_ARMED || next == HW_ST_RUNNING || next == HW_ST_FAULTED || next == HW_ST_RESETTING;
    case HW_ST_ARMED:      return next == HW_ST_CONFIGURED || next == HW_ST_RUNNING || next == HW_ST_OFF || next == HW_ST_FAULTED;
    case HW_ST_RUNNING:    return next == HW_ST_DRAINING || next == HW_ST_FAULTED || next == HW_ST_RESETTING;
    case HW_ST_DRAINING:   return next == HW_ST_CONFIGURED || next == HW_ST_OFF || next == HW_ST_FAULTED || next == HW_ST_RESETTING;
    case HW_ST_FAULTED:    return next == HW_ST_RESETTING || next == HW_ST_OFF;
    case HW_ST_RESETTING:  return next == HW_ST_OFF || next == HW_ST_CONFIGURED;
    }
    return false;
}

static int hws_ensure_locked(void)
{
    if (g_slots) return 0;
    uint32_t n = g_max_slots ? g_max_slots : HWS_DEFAULT_MAX;
    if (n > 254u) n = 254u;
    struct hws_slot *p = kzalloc(sizeof(*p) * n, MEM_KERNEL);
    if (!p) return -ENOMEM;
    g_slots = p;
    g_max_slots = (uint16_t)n;
    return 0;
}

int hws_init(uint32_t max_sessions)
{
    if (max_sessions == 0u) max_sessions = HWS_DEFAULT_MAX;
    if (max_sessions > 254u) return -EINVAL;
    uint32_t f = spin_lock_irqsave(&g_hws_lock);
    struct hws_slot *old = g_slots;
    struct hws_sub *olds = g_subs;
    g_slots = NULL;
    g_subs = NULL;
    g_max_slots = (uint16_t)max_sessions;
    g_gen_seq = 1u;
    spin_unlock_irqrestore(&g_hws_lock, f);
    if (old) kfree(old);
    if (olds) kfree(olds);
    return 0;
}

void hws_reclaim_if_idle(void)
{
    uint32_t f = spin_lock_irqsave(&g_hws_lock);
    struct hws_slot *free_slots = NULL;
    struct hws_sub *free_subs = NULL;
    if (g_slots) {
        bool any = false;
        for (uint32_t i = 0; i < g_max_slots; i++) {
            if (g_slots[i].used) { any = true; break; }
        }
        if (!any) { free_slots = g_slots; g_slots = NULL; }
    }
    if (g_subs) {
        bool any = false;
        for (uint32_t i = 0; i < HWS_SUB_MAX; i++) {
            if (g_subs[i].used) { any = true; break; }
        }
        if (!any) { free_subs = g_subs; g_subs = NULL; }
    }
    spin_unlock_irqrestore(&g_hws_lock, f);
    if (free_slots) kfree(free_slots);
    if (free_subs) kfree(free_subs);
}

int hws_capacity_free(uint32_t *free_out, uint32_t *total_out)
{
    uint32_t f = spin_lock_irqsave(&g_hws_lock);
    uint32_t tot = g_max_slots ? g_max_slots : HWS_DEFAULT_MAX;
    uint32_t used = 0u;
    if (g_slots) {
        for (uint32_t i = 0; i < g_max_slots; i++)
            if (g_slots[i].used) used++;
    }
    spin_unlock_irqrestore(&g_hws_lock, f);
    if (free_out) *free_out = tot - used;
    if (total_out) *total_out = tot;
    return 0;
}

static void hws_notify_state(hws_handle_t h, uint16_t hw_id, enum dyad_hw_state old_st, enum dyad_hw_state new_st)
{
    struct hws_sub copy[HWS_SUB_MAX];
    int cnt = 0;
    uint32_t f = spin_lock_irqsave(&g_hws_lock);
    if (g_subs) {
        for (uint32_t i = 0; i < HWS_SUB_MAX; i++) {
            if (g_subs[i].used && (g_subs[i].hw_id == 0u || g_subs[i].hw_id == hw_id))
                copy[cnt++] = g_subs[i];
        }
    }
    spin_unlock_irqrestore(&g_hws_lock, f);
    for (int i = 0; i < cnt; i++) {
        if (copy[i].cb) copy[i].cb(h, hw_id, old_st, new_st, copy[i].arg);
    }
}

int hws_open(uint16_t hw_id, int owner_pid, uint32_t flags, hws_handle_t *out)
{
    if (!out) return -EINVAL;
    struct dyad_hw_topo_entry te;
    int tr = hwcap_topo_find_id(hw_id, &te);
    if (tr < 0) return tr;
    bool want_excl = (flags & HWS_F_SHARED) == 0u;

    uint32_t f = spin_lock_irqsave(&g_hws_lock);
    int r = hws_ensure_locked();
    if (r < 0) { spin_unlock_irqrestore(&g_hws_lock, f); return r; }

    int free_i = -1;
    for (uint32_t i = 0; i < g_max_slots; i++) {
        if (!g_slots[i].used) {
            if (free_i < 0) free_i = (int)i;
            continue;
        }
        if (g_slots[i].hw_id == hw_id) {
            if (g_slots[i].quarantined) { spin_unlock_irqrestore(&g_hws_lock, f); return -EBUSY; }
            if (want_excl || (g_slots[i].flags & HWS_F_EXCLUSIVE)) {
                spin_unlock_irqrestore(&g_hws_lock, f);
                return -EBUSY;
            }
        }
    }
    if (free_i < 0) { spin_unlock_irqrestore(&g_hws_lock, f); return -ENOSPC; }

    struct hws_slot *s = &g_slots[free_i];
    memset(s, 0, sizeof(*s));
    s->used = 1u;
    s->hw_id = hw_id;
    s->owner_pid = owner_pid;
    s->flags = (uint16_t)(want_excl ? (flags | HWS_F_EXCLUSIVE) : flags);
    s->state = (flags & HWS_F_RESERVE_ONLY) ? HW_ST_OFF : HW_ST_CONFIGURED;
    s->gen = g_gen_seq++;
    if ((g_gen_seq & 0xffffffu) == 0u) g_gen_seq = 1u;
    hws_handle_t h = hws_make_handle((uint32_t)free_i, s->gen);
    enum dyad_hw_state st = (enum dyad_hw_state)s->state;
    spin_unlock_irqrestore(&g_hws_lock, f);
    *out = h;
    if (st != HW_ST_OFF) hws_notify_state(h, hw_id, HW_ST_OFF, st);
    return 0;
}

int hws_close(hws_handle_t h)
{
    uint32_t idx = 0;
    uint32_t f = spin_lock_irqsave(&g_hws_lock);
    int r = hws_decode_locked(h, &idx);
    if (r < 0) { spin_unlock_irqrestore(&g_hws_lock, f); return r; }
    uint16_t hw_id = g_slots[idx].hw_id;
    enum dyad_hw_state old_st = (enum dyad_hw_state)g_slots[idx].state;
    memset(&g_slots[idx], 0, sizeof(g_slots[idx]));
    spin_unlock_irqrestore(&g_hws_lock, f);
    if (old_st != HW_ST_OFF) hws_notify_state(h, hw_id, old_st, HW_ST_OFF);
    return 0;
}

void hws_release_pid(int pid)
{
    if (pid <= 0) return;
    uint32_t f = spin_lock_irqsave(&g_hws_lock);
    if (g_slots) {
        for (uint32_t i = 0; i < g_max_slots; i++) {
            if (g_slots[i].used && g_slots[i].owner_pid == pid)
                memset(&g_slots[i], 0, sizeof(g_slots[i]));
        }
    }
    spin_unlock_irqrestore(&g_hws_lock, f);
}

int hws_set_state(hws_handle_t h, enum dyad_hw_state next)
{
    uint32_t idx = 0;
    uint32_t f = spin_lock_irqsave(&g_hws_lock);
    int r = hws_decode_locked(h, &idx);
    if (r < 0) { spin_unlock_irqrestore(&g_hws_lock, f); return r; }
    enum dyad_hw_state cur = (enum dyad_hw_state)g_slots[idx].state;
    if (!hws_transition_valid(cur, next)) {
        spin_unlock_irqrestore(&g_hws_lock, f);
        return -EINVAL;
    }
    uint16_t hw_id = g_slots[idx].hw_id;
    g_slots[idx].state = (uint8_t)next;
    spin_unlock_irqrestore(&g_hws_lock, f);
    if (cur != next) hws_notify_state(h, hw_id, cur, next);
    return 0;
}

int hws_get_state(hws_handle_t h, enum dyad_hw_state *out)
{
    if (!out) return -EINVAL;
    uint32_t idx = 0;
    uint32_t f = spin_lock_irqsave(&g_hws_lock);
    int r = hws_decode_locked(h, &idx);
    if (r == 0) *out = (enum dyad_hw_state)g_slots[idx].state;
    spin_unlock_irqrestore(&g_hws_lock, f);
    return r;
}

int hws_transfer_owner(hws_handle_t h, int new_pid)
{
    if (new_pid < 0) return -EINVAL;
    uint32_t idx = 0;
    uint32_t f = spin_lock_irqsave(&g_hws_lock);
    int r = hws_decode_locked(h, &idx);
    if (r == 0) g_slots[idx].owner_pid = new_pid;
    spin_unlock_irqrestore(&g_hws_lock, f);
    return r;
}

int hws_set_revoke_cb(hws_handle_t h, hws_revoke_cb_t cb, void *arg)
{
    uint32_t idx = 0;
    uint32_t f = spin_lock_irqsave(&g_hws_lock);
    int r = hws_decode_locked(h, &idx);
    if (r == 0) { g_slots[idx].revoke_cb = cb; g_slots[idx].revoke_arg = arg; }
    spin_unlock_irqrestore(&g_hws_lock, f);
    return r;
}

int hws_request_revoke(uint16_t hw_id, uint32_t grace_us)
{
    struct { hws_handle_t h; hws_revoke_cb_t cb; void *arg; } targets[8];
    int n = 0;
    uint32_t f = spin_lock_irqsave(&g_hws_lock);
    if (g_slots) {
        for (uint32_t i = 0; i < g_max_slots && n < 8; i++) {
            if (g_slots[i].used && g_slots[i].hw_id == hw_id) {
                g_slots[i].revoking = 1u;
                if (g_slots[i].state == HW_ST_RUNNING) g_slots[i].state = HW_ST_DRAINING;
                if (g_slots[i].revoke_cb) {
                    targets[n].h = hws_make_handle(i, g_slots[i].gen);
                    targets[n].cb = g_slots[i].revoke_cb;
                    targets[n].arg = g_slots[i].revoke_arg;
                    n++;
                }
            }
        }
    }
    spin_unlock_irqrestore(&g_hws_lock, f);
    for (int i = 0; i < n; i++) targets[i].cb(targets[i].h, hw_id, grace_us, targets[i].arg);
    return n;
}

int hws_record_result(hws_handle_t h, const struct dyad_hw_result *res)
{
    if (!res) return -EINVAL;
    uint32_t idx = 0;
    uint32_t f = spin_lock_irqsave(&g_hws_lock);
    int r = hws_decode_locked(h, &idx);
    if (r == 0) {
        g_slots[idx].last_res = *res;
        if (!g_slots[idx].last_res.ts_us) g_slots[idx].last_res.ts_us = (uint64_t)ktime_get_us();
    }
    spin_unlock_irqrestore(&g_hws_lock, f);
    return r;
}

int hws_get_last_result(hws_handle_t h, struct dyad_hw_result *out)
{
    if (!out) return -EINVAL;
    uint32_t idx = 0;
    uint32_t f = spin_lock_irqsave(&g_hws_lock);
    int r = hws_decode_locked(h, &idx);
    if (r == 0) *out = g_slots[idx].last_res;
    spin_unlock_irqrestore(&g_hws_lock, f);
    return r;
}

int hws_report_fault(hws_handle_t h, uint32_t err_flags)
{
    uint32_t idx = 0;
    uint32_t f = spin_lock_irqsave(&g_hws_lock);
    int r = hws_decode_locked(h, &idx);
    if (r < 0) { spin_unlock_irqrestore(&g_hws_lock, f); return r; }
    enum dyad_hw_state old_st = (enum dyad_hw_state)g_slots[idx].state;
    uint16_t hw_id = g_slots[idx].hw_id;
    g_slots[idx].state = HW_ST_FAULTED;
    g_slots[idx].fault_count++;
    g_slots[idx].last_res.hw_err_flags |= err_flags;
    g_slots[idx].last_res.ts_us = (uint64_t)ktime_get_us();
    spin_unlock_irqrestore(&g_hws_lock, f);
    hws_notify_state(h, hw_id, old_st, HW_ST_FAULTED);
    return 0;
}

int hws_recover(hws_handle_t h)
{
    int r = hws_set_state(h, HW_ST_RESETTING);
    if (r < 0) return r;
    return hws_set_state(h, HW_ST_CONFIGURED);
}

int hws_quarantine(hws_handle_t h, bool on)
{
    uint32_t idx = 0;
    uint32_t f = spin_lock_irqsave(&g_hws_lock);
    int r = hws_decode_locked(h, &idx);
    if (r == 0) g_slots[idx].quarantined = on ? 1u : 0u;
    spin_unlock_irqrestore(&g_hws_lock, f);
    return r;
}

bool hws_is_quarantined(uint16_t hw_id)
{
    bool q = false;
    uint32_t f = spin_lock_irqsave(&g_hws_lock);
    if (g_slots) {
        for (uint32_t i = 0; i < g_max_slots; i++) {
            if (g_slots[i].used && g_slots[i].hw_id == hw_id && g_slots[i].quarantined) {
                q = true;
                break;
            }
        }
    }
    spin_unlock_irqrestore(&g_hws_lock, f);
    return q;
}

int hws_snap_save(hws_handle_t h, const uint32_t *words, uint16_t count, struct dyad_hw_snap *out)
{
    if (!out || (count > 0u && !words) || count > HWS_SNAP_WORDS) return -EINVAL;
    uint32_t idx = 0;
    uint32_t f = spin_lock_irqsave(&g_hws_lock);
    int r = hws_decode_locked(h, &idx);
    if (r == 0) {
        memset(out, 0, sizeof(*out));
        out->hw_id = g_slots[idx].hw_id;
        out->word_count = count;
        out->gen = g_slots[idx].gen;
        for (uint16_t i = 0; i < count; i++) out->words[i] = words[i];
    }
    spin_unlock_irqrestore(&g_hws_lock, f);
    return r;
}

int hws_snap_restore(hws_handle_t h, const struct dyad_hw_snap *snap, uint32_t *out_words, uint16_t cap)
{
    if (!snap || snap->word_count > HWS_SNAP_WORDS || (snap->word_count > 0u && (!out_words || cap < snap->word_count)))
        return -EINVAL;
    uint32_t idx = 0;
    uint32_t f = spin_lock_irqsave(&g_hws_lock);
    int r = hws_decode_locked(h, &idx);
    if (r == 0 && g_slots[idx].hw_id != snap->hw_id) r = -EINVAL;
    spin_unlock_irqrestore(&g_hws_lock, f);
    if (r < 0) return r;
    for (uint16_t i = 0; i < snap->word_count; i++) out_words[i] = snap->words[i];
    return (int)snap->word_count;
}

int hws_tx_dry_run(const struct dyad_hw_tx_item *items, uint32_t count, int owner_pid)
{
    if (!items || count == 0u || count > HWS_TX_MAX_OPS) return -EINVAL;
    struct dyad_hw_topo_entry te;
    for (uint32_t i = 0; i < count; i++) {
        if (hwcap_topo_find_id(items[i].hw_id, &te) < 0) return -ENOENT;
        if (hws_is_quarantined(items[i].hw_id)) return -EBUSY;
    }
    /* Check ownership conflicts against exclusively held sessions */
    uint32_t f = spin_lock_irqsave(&g_hws_lock);
    if (g_slots) {
        for (uint32_t i = 0; i < count; i++) {
            for (uint32_t s = 0; s < g_max_slots; s++) {
                if (g_slots[s].used && g_slots[s].hw_id == items[i].hw_id &&
                    (g_slots[s].flags & HWS_F_EXCLUSIVE) && g_slots[s].owner_pid != owner_pid) {
                    spin_unlock_irqrestore(&g_hws_lock, f);
                    return -EBUSY;
                }
            }
        }
    }
    spin_unlock_irqrestore(&g_hws_lock, f);
    return 0;
}

int hws_tx_commit(const struct dyad_hw_tx_item *items, uint32_t count, int owner_pid,
                  hws_tx_apply_fn_t apply_fn, void *ctx)
{
    int r = hws_tx_dry_run(items, count, owner_pid);
    if (r < 0) return r;
    if (!apply_fn) return -EINVAL;
    for (uint32_t i = 0; i < count; i++) {
        r = apply_fn(&items[i], ctx);
        if (r < 0) return r;
    }
    return (int)count;
}

int hws_subscribe_state(uint16_t hw_id, hws_state_cb_t cb, void *arg)
{
    if (!cb) return -EINVAL;
    uint32_t f = spin_lock_irqsave(&g_hws_lock);
    if (!g_subs) {
        g_subs = kzalloc(sizeof(*g_subs) * HWS_SUB_MAX, MEM_KERNEL);
        if (!g_subs) { spin_unlock_irqrestore(&g_hws_lock, f); return -ENOMEM; }
    }
    for (uint32_t i = 0; i < HWS_SUB_MAX; i++) {
        if (!g_subs[i].used) {
            g_subs[i].used = 1u;
            g_subs[i].hw_id = hw_id;
            g_subs[i].cb = cb;
            g_subs[i].arg = arg;
            spin_unlock_irqrestore(&g_hws_lock, f);
            return (int)i;
        }
    }
    spin_unlock_irqrestore(&g_hws_lock, f);
    return -ENOSPC;
}

int hws_unsubscribe_state(int sub_id)
{
    if (sub_id < 0 || (uint32_t)sub_id >= HWS_SUB_MAX) return -EINVAL;
    uint32_t f = spin_lock_irqsave(&g_hws_lock);
    if (!g_subs || !g_subs[sub_id].used) { spin_unlock_irqrestore(&g_hws_lock, f); return -ENOENT; }
    memset(&g_subs[sub_id], 0, sizeof(g_subs[sub_id]));
    spin_unlock_irqrestore(&g_hws_lock, f);
    return 0;
}

int hws_format(char *buf, size_t n)
{
    if (!buf || !n) return 0;
    uint32_t free_c = 0, tot_c = 0;
    (void)hws_capacity_free(&free_c, &tot_c);
    int w = snprintf(buf, n, "sessions_used=%u/%u\n", (unsigned)(tot_c - free_c), (unsigned)tot_c);
    uint32_t f = spin_lock_irqsave(&g_hws_lock);
    if (g_slots) {
        for (uint32_t i = 0; i < g_max_slots && (size_t)w < n - 1u; i++) {
            if (!g_slots[i].used) continue;
            w += snprintf(buf + w, n - (size_t)w,
                          "id=%u hw=0x%04x pid=%d st=%u q=%u flt=%u\n",
                          (unsigned)i, (unsigned)g_slots[i].hw_id, (int)g_slots[i].owner_pid,
                          (unsigned)g_slots[i].state, (unsigned)g_slots[i].quarantined,
                          (unsigned)g_slots[i].fault_count);
        }
    }
    spin_unlock_irqrestore(&g_hws_lock, f);
    return w;
}

#ifndef HOST_TEST
static int hws_owner_check(hws_handle_t h, int pid)
{
    uint32_t f = spin_lock_irqsave(&g_hws_lock);
    uint32_t idx = 0;
    int r = hws_decode_locked(h, &idx);
    if (r < 0) { spin_unlock_irqrestore(&g_hws_lock, f); return r; }
    int owner = g_slots[idx].owner_pid;
    spin_unlock_irqrestore(&g_hws_lock, f);
    return (owner == pid) ? 0 : -EPERM;
}

static int hws_dev_ioctl(void *priv, struct vfs_file *f, uint32_t cmd, void *arg)
{
    (void)priv; (void)f;
    struct proc *p = proc_current();
    int pid = p ? p->pid : 0;
    switch (cmd) {
    case DYAD_HWS_OPEN: {
        struct dyad_hws_req *r = arg;
        if (!r) return -EINVAL;
        hws_handle_t h = HWS_INVALID;
        int rc = hws_open(r->hw_id, pid, r->flags, &h);
        if (rc == 0) r->handle = h;
        return rc;
    }
    case DYAD_HWS_CLOSE: {
        struct dyad_hws_req *r = arg;
        if (!r) return -EINVAL;
        int oc = hws_owner_check(r->handle, pid);
        return oc < 0 ? oc : hws_close(r->handle);
    }
    case DYAD_HWS_SET_STATE: {
        struct dyad_hws_req *r = arg;
        if (!r) return -EINVAL;
        int oc = hws_owner_check(r->handle, pid);
        return oc < 0 ? oc : hws_set_state(r->handle, (enum dyad_hw_state)r->state);
    }
    case DYAD_HWS_GET_STATE: {
        struct dyad_hws_req *r = arg;
        if (!r) return -EINVAL;
        enum dyad_hw_state st = HW_ST_OFF;
        int rc = hws_get_state(r->handle, &st);
        if (rc == 0) r->state = (uint16_t)st;
        return rc;
    }
    case DYAD_HWS_FAULT: {
        struct dyad_hws_req *r = arg;
        if (!r) return -EINVAL;
        int oc = hws_owner_check(r->handle, pid);
        return oc < 0 ? oc : hws_report_fault(r->handle, r->arg);
    }
    case DYAD_HWS_RECOVER: {
        struct dyad_hws_req *r = arg;
        if (!r) return -EINVAL;
        int oc = hws_owner_check(r->handle, pid);
        return oc < 0 ? oc : hws_recover(r->handle);
    }
    case DYAD_HWS_QUARANTINE: {
        struct dyad_hws_req *r = arg;
        if (!r) return -EINVAL;
        int oc = hws_owner_check(r->handle, pid);
        return oc < 0 ? oc : hws_quarantine(r->handle, r->arg != 0u);
    }
    case DYAD_HWS_CAPACITY: {
        struct dyad_hws_cap *c = arg;
        if (!c) return -EINVAL;
        return hws_capacity_free(&c->free_slots, &c->total_slots);
    }
    case DYAD_HWS_TRANSFER: {
        struct dyad_hws_xfer *x = arg;
        if (!x || x->new_pid <= 0) return -EINVAL;
        int oc = hws_owner_check(x->handle, pid);
        return oc < 0 ? oc : hws_transfer_owner(x->handle, x->new_pid);
    }
    case DYAD_HWS_SNAP_SAVE: {
        struct dyad_hws_snap_req *s = arg;
        if (!s || s->count > HWS_SNAP_WORDS) return -EINVAL;
        int oc = hws_owner_check(s->handle, pid);
        if (oc < 0) return oc;
        struct dyad_hw_snap sn;
        int rc = hws_snap_save(s->handle, s->words, s->count, &sn);
        if (rc == 0) { s->hw_id = sn.hw_id; s->gen = sn.gen; s->count = sn.word_count; }
        return rc;
    }
    case DYAD_HWS_SNAP_REST: {
        struct dyad_hws_snap_req *s = arg;
        if (!s || s->count > HWS_SNAP_WORDS) return -EINVAL;
        int oc = hws_owner_check(s->handle, pid);
        if (oc < 0) return oc;
        struct dyad_hw_snap sn = { .hw_id = s->hw_id, .word_count = s->count, .gen = s->gen };
        memcpy(sn.words, s->words, sizeof(sn.words));
        return hws_snap_restore(s->handle, &sn, s->words, HWS_SNAP_WORDS);
    }
    case DYAD_HWS_EXT: {
        extern int exec_sess_init(void *s, int m, uint32_t target);
        extern int exec_sess_step(void *s);
        struct dyad_hws_ext_req *e = arg;
        if (!e) return -EINVAL;
        switch (e->op) {
        case 0u:
            /* Never allow unprivileged callers to wipe all active hardware sessions. */
            if (pid > 0) hws_reclaim_if_idle();
            return 0;
        case 1u: {
            int oc = hws_owner_check(e->handle, pid);
            if (oc < 0) return oc;
            struct dyad_hw_result res;
            memset(&res, 0, sizeof(res));
            res.status = e->last_rc;
            (void)hws_record_result(e->handle, &res);
            int rc = hws_get_last_result(e->handle, &res);
            if (rc == 0) e->last_rc = res.status;
            return rc;
        }
        case 2u: {
            int oc = hws_owner_check(e->handle, pid);
            if (oc < 0) return oc;
            e->state_out = hws_is_quarantined((uint16_t)e->model) ? 1u : 0u;
            return 0;
        }
        case 3u: {
            struct dyad_hw_tx_item it = { .hw_id = (uint16_t)e->model, .reg_idx = 0u, .value = e->target_cycles, .mask = 0xffffffffu };
            return hws_tx_dry_run(&it, 1u, pid);
        }
        case 4u: {
            struct dyad_hw_tx_item it = { .hw_id = (uint16_t)e->model, .reg_idx = 0u, .value = e->target_cycles, .mask = 0xffffffffu };
            return hws_tx_commit(&it, 1u, pid, NULL, NULL);
        }
        case 5u: {
            int oc = hws_owner_check(e->handle, pid);
            if (oc < 0) return oc;
            return hws_request_revoke((uint16_t)e->model, 0u);
        }
        case 6u: {
            static spinlock_t g_es_lock = SPINLOCK_INIT;
            static struct { uint8_t m, a; uint16_t r; uint32_t c, tc, pre, post; } g_es;
            uint32_t fl = spin_lock_irqsave(&g_es_lock);
            int rc = 0;
            if (e->target_cycles > 0u || !g_es.a)
                rc = exec_sess_init(&g_es, (int)e->model, e->target_cycles);
            else
                rc = exec_sess_step(&g_es);
            e->cycles_done = g_es.c;
            e->state_out = g_es.a;
            spin_unlock_irqrestore(&g_es_lock, fl);
            return rc;
        }
        default: return -EINVAL;
        }
    }
    default:
        return -ENOTTY;
    }
}

static int hws_dev_close(void *priv, struct vfs_file *f)
{
    (void)priv; (void)f;
    struct proc *p = proc_current();
    if (p && p->pid > 0) hws_release_pid(p->pid);
    return 0;
}

static const struct dev_ops hws_dev_ops = {
    .close = hws_dev_close,
    .ioctl = hws_dev_ioctl,
};

static int hws_dev_init(void)
{
    return dev_register("hws", &hws_dev_ops, NULL, DEV_F_LOCAL_ONLY);
}
driver_initcall(hws_dev_init);
#endif
