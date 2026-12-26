/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Security policy: PID-keyed capabilities, syscall allowlist, mandatory access rules,
 * namespaces, audit ring, PTY/VC. Enforced from syscall_dispatch(), vfs_open(), proc_kill(). */
#include <dyad/kernel.h>
#include <dyad/sec_policy.h>
#include <dyad/sync.h>

#define SEC_PROC_MAX  16
#define SEC_MAC_MAX   16
#define SEC_AUDIT_MAX 16
#define PTY_MAX       2
#define PTY_BUF_SZ    128

struct sec_proc_pol {
    int32_t  pid;
    uint8_t  used;
    uint8_t  sys_en;
    uint16_t _pad;
    uint32_t caps;
    uint32_t sys_mask[4]; /* 128 syscalls allow bitmap (1=allowed) */
    uint32_t ns_id;
    uint32_t ns_mask;
};

struct sec_mac_rule {
    int32_t  pid;
    uint8_t  rights;
    uint8_t  used;
    uint16_t _pad;
    uint32_t obj_tag;
};

struct sec_audit_ent {
    int32_t  pid;
    int16_t  res;
    uint16_t _pad;
    uint32_t action;
};

struct pty_inst {
    uint8_t used;
    uint8_t head, tail;
    uint8_t buf[PTY_BUF_SZ];
};

static struct sec_proc_pol g_spol[SEC_PROC_MAX];
static struct sec_mac_rule g_mac[SEC_MAC_MAX];
static struct sec_audit_ent g_audit[SEC_AUDIT_MAX];
static uint8_t g_audit_head = 0;
static uint32_t g_audit_total = 0;
static struct pty_inst g_ptys[PTY_MAX];
static int g_active_vc = 0;
static spinlock_t g_sec_lock = SPINLOCK_INIT;

static int find_pol_locked(int pid, bool create)
{
    int free_i = -1;
    for (int i = 0; i < SEC_PROC_MAX; i++) {
        if (g_spol[i].used && g_spol[i].pid == pid) return i;
        if (!g_spol[i].used && free_i < 0) free_i = i;
    }
    if (!create || free_i < 0) return -1;
    g_spol[free_i].used = 1;
    g_spol[free_i].pid = pid;
    g_spol[free_i].caps = DYAD_CAP_ALL;
    g_spol[free_i].sys_en = 0;
    memset(g_spol[free_i].sys_mask, 0xff, sizeof(g_spol[free_i].sys_mask));
    g_spol[free_i].ns_id = 0;
    g_spol[free_i].ns_mask = 0;
    return free_i;
}

void sec_init(void)
{
    memset(g_spol, 0, sizeof(g_spol));
    memset(g_mac, 0, sizeof(g_mac));
    memset(g_audit, 0, sizeof(g_audit));
    memset(g_ptys, 0, sizeof(g_ptys));
    g_audit_head = 0;
    g_audit_total = 0;
    g_active_vc = 0;
}

void sec_release_pid(int pid)
{
    if (pid <= 0) return;
    uint32_t f = spin_lock_irqsave(&g_sec_lock);
    for (int i = 0; i < SEC_PROC_MAX; i++) {
        if (g_spol[i].used && g_spol[i].pid == pid) {
            g_spol[i].used = 0;
            g_spol[i].pid = 0;
        }
    }
    for (int i = 0; i < SEC_MAC_MAX; i++) {
        if (g_mac[i].used && g_mac[i].pid == pid) g_mac[i].used = 0;
    }
    spin_unlock_irqrestore(&g_sec_lock, f);
}

int sec_set_caps(int pid, uint32_t caps)
{
    if (pid < 0) return -EINVAL;
    uint32_t f = spin_lock_irqsave(&g_sec_lock);
    int s = find_pol_locked(pid, true);
    if (s < 0) { spin_unlock_irqrestore(&g_sec_lock, f); return -ENOSPC; }
    g_spol[s].caps = caps;
    spin_unlock_irqrestore(&g_sec_lock, f);
    return 0;
}

bool sec_has_cap(int pid, uint32_t cap)
{
    if (pid < 0) return false;
    if (pid == 0) return true;
    uint32_t f = spin_lock_irqsave(&g_sec_lock);
    int s = find_pol_locked(pid, false);
    bool ok = (s < 0) ? true : ((g_spol[s].caps & cap) == cap);
    spin_unlock_irqrestore(&g_sec_lock, f);
    return ok;
}

int sec_transfer_cap(int from_pid, int to_pid, uint32_t cap)
{
    if (from_pid < 0 || to_pid < 0) return -EINVAL;
    uint32_t f = spin_lock_irqsave(&g_sec_lock);
    int sf = find_pol_locked(from_pid, false);
    uint32_t fcaps = (sf < 0) ? DYAD_CAP_ALL : g_spol[sf].caps;
    if ((fcaps & cap) != cap) {
        spin_unlock_irqrestore(&g_sec_lock, f);
        return -EPERM;
    }
    int st = find_pol_locked(to_pid, true);
    if (st < 0) { spin_unlock_irqrestore(&g_sec_lock, f); return -ENOSPC; }
    g_spol[st].caps |= cap;
    spin_unlock_irqrestore(&g_sec_lock, f);
    return 0;
}

int sec_syscall_allow_all(int pid)
{
    if (pid < 0) return -EINVAL;
    uint32_t f = spin_lock_irqsave(&g_sec_lock);
    int s = find_pol_locked(pid, false);
    if (s >= 0) {
        memset(g_spol[s].sys_mask, 0xff, sizeof(g_spol[s].sys_mask));
        g_spol[s].sys_en = 0;
    }
    spin_unlock_irqrestore(&g_sec_lock, f);
    return 0;
}

int sec_syscall_set(int pid, uint32_t sys_nr, bool allow)
{
    if (pid < 0 || sys_nr >= 128u) return -EINVAL;
    uint32_t f = spin_lock_irqsave(&g_sec_lock);
    int s = find_pol_locked(pid, true);
    if (s < 0) { spin_unlock_irqrestore(&g_sec_lock, f); return -ENOSPC; }
    g_spol[s].sys_en = 1;
    if (allow) g_spol[s].sys_mask[sys_nr >> 5] |= BIT(sys_nr & 31u);
    else       g_spol[s].sys_mask[sys_nr >> 5] &= ~BIT(sys_nr & 31u);
    spin_unlock_irqrestore(&g_sec_lock, f);
    return 0;
}

bool sec_syscall_allowed(int pid, uint32_t sys_nr)
{
    if (pid < 0 || sys_nr >= 128u) return false;
    if (pid == 0) return true;
    uint32_t f = spin_lock_irqsave(&g_sec_lock);
    int s = find_pol_locked(pid, false);
    bool ok = (s < 0 || !g_spol[s].sys_en)
              ? true
              : ((g_spol[s].sys_mask[sys_nr >> 5] & BIT(sys_nr & 31u)) != 0);
    spin_unlock_irqrestore(&g_sec_lock, f);
    return ok;
}

uint32_t sec_path_tag(const char *path)
{
    uint32_t h = 2166136261u;
    if (!path) return 0;
    while (*path) {
        h ^= (uint8_t)*path++;
        h *= 16777619u;
    }
    return h ? h : 1u;
}

int sec_mac_set(int pid, uint32_t obj_tag, uint8_t rights)
{
    uint32_t f = spin_lock_irqsave(&g_sec_lock);
    for (int i = 0; i < SEC_MAC_MAX; i++) {
        if (g_mac[i].used && g_mac[i].pid == pid && g_mac[i].obj_tag == obj_tag) {
            g_mac[i].rights = rights;
            spin_unlock_irqrestore(&g_sec_lock, f);
            return 0;
        }
    }
    for (int i = 0; i < SEC_MAC_MAX; i++) {
        if (!g_mac[i].used) {
            g_mac[i].used = 1;
            g_mac[i].pid = pid;
            g_mac[i].obj_tag = obj_tag;
            g_mac[i].rights = rights;
            spin_unlock_irqrestore(&g_sec_lock, f);
            return 0;
        }
    }
    spin_unlock_irqrestore(&g_sec_lock, f);
    return -ENOSPC;
}

bool sec_mac_check(int pid, uint32_t obj_tag, uint8_t need)
{
    if (pid == 0) return true;
    uint32_t f = spin_lock_irqsave(&g_sec_lock);
    for (int i = 0; i < SEC_MAC_MAX; i++) {
        if (g_mac[i].used && g_mac[i].pid == pid && g_mac[i].obj_tag == obj_tag) {
            bool ok = (g_mac[i].rights & need) == need;
            spin_unlock_irqrestore(&g_sec_lock, f);
            return ok;
        }
    }
    spin_unlock_irqrestore(&g_sec_lock, f);
    return true;
}

int sec_ns_assign(int pid, uint32_t ns_id, uint32_t ns_mask)
{
    if (pid < 0) return -EINVAL;
    uint32_t f = spin_lock_irqsave(&g_sec_lock);
    int s = find_pol_locked(pid, true);
    if (s < 0) { spin_unlock_irqrestore(&g_sec_lock, f); return -ENOSPC; }
    g_spol[s].ns_id = ns_id;
    g_spol[s].ns_mask = ns_mask;
    spin_unlock_irqrestore(&g_sec_lock, f);
    return 0;
}

bool sec_ns_visible(int src_pid, int dst_pid, uint32_t ns_bit)
{
    if (src_pid < 0 || dst_pid < 0) return false;
    if (src_pid == 0 || src_pid == dst_pid) return true;
    uint32_t f = spin_lock_irqsave(&g_sec_lock);
    int ss = find_pol_locked(src_pid, false);
    int sd = find_pol_locked(dst_pid, false);
    bool vis = true;
    if (ss >= 0 && sd >= 0 &&
        (g_spol[ss].ns_mask & ns_bit) && (g_spol[sd].ns_mask & ns_bit)) {
        vis = (g_spol[ss].ns_id == g_spol[sd].ns_id);
    }
    spin_unlock_irqrestore(&g_sec_lock, f);
    return vis;
}

void sec_audit_log(int pid, uint32_t action, int result)
{
    uint32_t f = spin_lock_irqsave(&g_sec_lock);
    g_audit[g_audit_head].pid = pid;
    g_audit[g_audit_head].action = action;
    g_audit[g_audit_head].res = (int16_t)result;
    g_audit_head = (uint8_t)((g_audit_head + 1u) % SEC_AUDIT_MAX);
    g_audit_total++;
    spin_unlock_irqrestore(&g_sec_lock, f);
}

uint32_t sec_audit_count(void) { return g_audit_total; }

int pty_open(void)
{
    uint32_t f = spin_lock_irqsave(&g_sec_lock);
    for (int i = 0; i < PTY_MAX; i++) {
        if (!g_ptys[i].used) {
            memset(&g_ptys[i], 0, sizeof(g_ptys[i]));
            g_ptys[i].used = 1;
            spin_unlock_irqrestore(&g_sec_lock, f);
            return i;
        }
    }
    spin_unlock_irqrestore(&g_sec_lock, f);
    return -ENOSPC;
}

int pty_write(int id, const void *buf, size_t len)
{
    if (id < 0 || id >= PTY_MAX || !buf) return -EINVAL;
    const uint8_t *p = buf;
    int written = 0;
    uint32_t f = spin_lock_irqsave(&g_sec_lock);
    if (!g_ptys[id].used) { spin_unlock_irqrestore(&g_sec_lock, f); return -ENOENT; }
    for (size_t i = 0; i < len; i++) {
        uint8_t next = (uint8_t)((g_ptys[id].head + 1u) % PTY_BUF_SZ);
        if (next == g_ptys[id].tail) break;
        g_ptys[id].buf[g_ptys[id].head] = p[i];
        g_ptys[id].head = next;
        written++;
    }
    spin_unlock_irqrestore(&g_sec_lock, f);
    return written;
}

int pty_read(int id, void *buf, size_t len)
{
    if (id < 0 || id >= PTY_MAX || !buf) return -EINVAL;
    uint8_t *p = buf;
    int got = 0;
    uint32_t f = spin_lock_irqsave(&g_sec_lock);
    if (!g_ptys[id].used) { spin_unlock_irqrestore(&g_sec_lock, f); return -ENOENT; }
    while ((size_t)got < len && g_ptys[id].tail != g_ptys[id].head) {
        p[got++] = g_ptys[id].buf[g_ptys[id].tail];
        g_ptys[id].tail = (uint8_t)((g_ptys[id].tail + 1u) % PTY_BUF_SZ);
    }
    spin_unlock_irqrestore(&g_sec_lock, f);
    return got;
}

void pty_close(int id)
{
    if (id < 0 || id >= PTY_MAX) return;
    uint32_t f = spin_lock_irqsave(&g_sec_lock);
    g_ptys[id].used = 0;
    spin_unlock_irqrestore(&g_sec_lock, f);
}

int vcon_switch(int idx)
{
    if (idx < 0 || idx >= 4) return -EINVAL;
    g_active_vc = idx;
    return 0;
}

int vcon_active(void) { return g_active_vc; }
