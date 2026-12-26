/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Service supervisor with PID association & exponential backoff, fault injection framework,
 * RTC-retained hibernation snapshot (.rtc.data), and recovery event log. */
#include <dyad/kernel.h>
#include <dyad/supervisor.h>
#include <dyad/sync.h>
#include <dyad/time.h>

#define SUP_MAX   8
#define HIB_MAGIC 0x48494231u /* "HIB1" */

#define SUP_STATE_IDLE     0u
#define SUP_STATE_STARTING 1u
#define SUP_STATE_READY    2u

struct sup_ent {
    char name[16];
    char exec_path[32];
    int32_t bound_pid;
    int8_t  dep_sid;
    uint8_t used;
    uint8_t state;
    uint8_t pol;
    uint8_t max_restarts;
    uint8_t restarts;
    uint8_t pending_restart;
    uint32_t gen;
    uint32_t backoff_ms;
    ktime_t next_restart_us;
    int last_status;
};

static struct sup_ent g_sups[SUP_MAX];
static uint32_t g_sup_gen = 1u;
static struct { uint32_t skip; uint32_t remain; } g_fi[FI_COUNT];
volatile uint32_t g_fi_active_mask = 0u;
bool (*g_fi_oom_hook)(void) = NULL;
bool (*g_fi_dma_hook)(void) = NULL;
static bool fi_oom_trampoline(void)
{
    return (g_fi_active_mask & BIT((uint32_t)FI_OOM)) && fi_should_fail(FI_OOM);
}
static bool fi_dma_trampoline(void)
{
    return (g_fi_active_mask & BIT((uint32_t)FI_DMA_TIMEOUT)) && fi_should_fail(FI_DMA_TIMEOUT);
}
#ifndef HOST_TEST
static struct hib_snapshot __attribute__((section(".rtc_noinit"))) g_hib_buf;
#else
static struct hib_snapshot g_hib_buf;
#endif
static uint32_t g_recov_cnt = 0;
static uint32_t g_recov_last_code = 0;
static int g_recov_last_status = 0;
static spinlock_t g_sup_lock = SPINLOCK_INIT;

static uint32_t hib_crc32(const void *p, size_t n)
{
    const uint8_t *b = p;
    uint32_t crc = 0xffffffffu;
    for (size_t i = 0; i < n; i++) {
        crc ^= b[i];
        for (int k = 0; k < 8; k++)
            crc = (crc >> 1) ^ (0xedb88320u & (uint32_t)-(int32_t)(crc & 1u));
    }
    return ~crc;
}

void sup_init(void)
{
    memset(g_sups, 0, sizeof(g_sups));
    memset(g_fi, 0, sizeof(g_fi));
    g_sup_gen = 1u;
    g_fi_active_mask = 0u;
    g_fi_oom_hook = fi_oom_trampoline;
    g_fi_dma_hook = fi_dma_trampoline;
    g_recov_cnt = 0;
    g_recov_last_code = 0;
    g_recov_last_status = 0;
}

int sup_register(const char *name, enum sup_restart_pol pol, uint8_t max_restarts)
{
    if (!name) return -EINVAL;
    uint32_t f = spin_lock_irqsave(&g_sup_lock);
    for (int i = 0; i < SUP_MAX; i++) {
        if (!g_sups[i].used) {
            memset(&g_sups[i], 0, sizeof(g_sups[i]));
            strlcpy(g_sups[i].name, name, sizeof(g_sups[i].name));
            g_sups[i].bound_pid = -1;
            g_sups[i].dep_sid = -1;
            g_sups[i].used = 1;
            g_sups[i].state = SUP_STATE_IDLE;
            g_sups[i].gen = g_sup_gen++;
            if (g_sup_gen == 0u) g_sup_gen = 1u;
            g_sups[i].pol = (uint8_t)pol;
            g_sups[i].max_restarts = max_restarts;
            spin_unlock_irqrestore(&g_sup_lock, f);
            return i;
        }
    }
    spin_unlock_irqrestore(&g_sup_lock, f);
    return -ENOSPC;
}

int sup_set_exec_path(int sid, const char *path)
{
    if (sid < 0 || sid >= SUP_MAX || !path || !path[0]) return -EINVAL;
    if (strlen(path) >= sizeof(g_sups[0].exec_path)) return -ENAMETOOLONG;
    uint32_t f = spin_lock_irqsave(&g_sup_lock);
    if (!g_sups[sid].used) { spin_unlock_irqrestore(&g_sup_lock, f); return -ENOENT; }
    strlcpy(g_sups[sid].exec_path, path, sizeof(g_sups[sid].exec_path));
    spin_unlock_irqrestore(&g_sup_lock, f);
    return 0;
}

static bool sup_dep_creates_cycle_locked(int sid, int dep_sid)
{
    int cur = dep_sid;
    for (int hops = 0; hops < SUP_MAX && cur >= 0 && cur < SUP_MAX; hops++) {
        if (cur == sid) return true;
        if (!g_sups[cur].used) return false;
        cur = g_sups[cur].dep_sid;
    }
    return false;
}

int sup_set_dep(int sid, int dep_sid)
{
    if (sid < 0 || sid >= SUP_MAX || dep_sid < -1 || dep_sid >= SUP_MAX)
        return -EINVAL;
    if (dep_sid == sid) return -EDEADLK;
    uint32_t f = spin_lock_irqsave(&g_sup_lock);
    if (!g_sups[sid].used) { spin_unlock_irqrestore(&g_sup_lock, f); return -ENOENT; }
    if (dep_sid >= 0 && sup_dep_creates_cycle_locked(sid, dep_sid)) {
        spin_unlock_irqrestore(&g_sup_lock, f);
        return -EDEADLK;
    }
    g_sups[sid].dep_sid = (int8_t)dep_sid;
    spin_unlock_irqrestore(&g_sup_lock, f);
    return 0;
}

int sup_bind_pid(int sid, int pid)
{
    if (sid < 0 || sid >= SUP_MAX || pid <= 0) return -EINVAL;
    uint32_t f = spin_lock_irqsave(&g_sup_lock);
    if (!g_sups[sid].used) { spin_unlock_irqrestore(&g_sup_lock, f); return -ENOENT; }
    g_sups[sid].bound_pid = pid;
    g_sups[sid].state = SUP_STATE_READY;
    spin_unlock_irqrestore(&g_sup_lock, f);
    return 0;
}

int sup_mark_ready(int sid)
{
    if (sid < 0 || sid >= SUP_MAX) return -EINVAL;
    uint32_t f = spin_lock_irqsave(&g_sup_lock);
    if (!g_sups[sid].used) { spin_unlock_irqrestore(&g_sup_lock, f); return -ENOENT; }
    g_sups[sid].state = SUP_STATE_READY;
    spin_unlock_irqrestore(&g_sup_lock, f);
    return 0;
}

int sup_report_exit(int sid, int status)
{
    if (sid < 0 || sid >= SUP_MAX) return -EINVAL;
    uint32_t f = spin_lock_irqsave(&g_sup_lock);
    if (!g_sups[sid].used) { spin_unlock_irqrestore(&g_sup_lock, f); return -ENOENT; }
    g_sups[sid].last_status = status;
    g_sups[sid].bound_pid = -1;
    g_sups[sid].state = SUP_STATE_IDLE;
    bool want = (g_sups[sid].pol == SUP_RESTART_ALWAYS) ||
                (g_sups[sid].pol == SUP_RESTART_ON_FAIL && status != 0);
    if (want && g_sups[sid].restarts < g_sups[sid].max_restarts) {
        g_sups[sid].restarts++;
        uint32_t shift = g_sups[sid].restarts > 6u ? 6u : (uint32_t)(g_sups[sid].restarts - 1u);
        g_sups[sid].backoff_ms = 50u << shift; /* 50, 100, 200, ..., 3200 ms */
        g_sups[sid].next_restart_us = ktime_get_us() + (ktime_t)g_sups[sid].backoff_ms * 1000;
        g_sups[sid].pending_restart = 1;
        spin_unlock_irqrestore(&g_sup_lock, f);
        recov_record((uint32_t)sid, status);
        return 1;
    }
    g_sups[sid].pending_restart = 0;
    spin_unlock_irqrestore(&g_sup_lock, f);
    return 0;
}

void sup_report_pid_exit(int pid, int status)
{
    if (pid <= 0) return;
    int match = -1;
    uint32_t f = spin_lock_irqsave(&g_sup_lock);
    for (int i = 0; i < SUP_MAX; i++) {
        if (g_sups[i].used && g_sups[i].bound_pid == pid) { match = i; break; }
    }
    spin_unlock_irqrestore(&g_sup_lock, f);
    if (match >= 0) (void)sup_report_exit(match, status);
}

bool sup_should_restart(int sid)
{
    if (sid < 0 || sid >= SUP_MAX) return false;
    uint32_t f = spin_lock_irqsave(&g_sup_lock);
    bool r = g_sups[sid].used && g_sups[sid].pending_restart;
    if (r) g_sups[sid].pending_restart = 0;
    spin_unlock_irqrestore(&g_sup_lock, f);
    return r;
}

int sup_poll_restarts(void)
{
    int restarted = 0;
    ktime_t now = ktime_get_us();
    for (int i = 0; i < SUP_MAX; i++) {
        char path[32];
        path[0] = '\0';
        uint32_t my_gen = 0;
        uint32_t f = spin_lock_irqsave(&g_sup_lock);
        bool ready = g_sups[i].used && g_sups[i].pending_restart &&
                     g_sups[i].state == SUP_STATE_IDLE &&
                     g_sups[i].exec_path[0] != '\0' && now >= g_sups[i].next_restart_us;
        if (ready && g_sups[i].dep_sid >= 0) {
            int ds = g_sups[i].dep_sid;
            if (!g_sups[ds].used || g_sups[ds].bound_pid <= 0 || g_sups[ds].state != SUP_STATE_READY)
                ready = false;
        }
        if (ready) {
            strlcpy(path, g_sups[i].exec_path, sizeof(path));
            my_gen = g_sups[i].gen;
            g_sups[i].pending_restart = 0;
            g_sups[i].state = SUP_STATE_STARTING;
        }
        spin_unlock_irqrestore(&g_sup_lock, f);
        if (!ready) continue;
#ifndef HOST_TEST
        extern int exec_spawn(const char *path, char *const argv[], char *const envp[], const void *attr);
        int npid = exec_spawn(path, NULL, NULL, NULL);
        f = spin_lock_irqsave(&g_sup_lock);
        if (!g_sups[i].used || g_sups[i].gen != my_gen) {
            spin_unlock_irqrestore(&g_sup_lock, f);
            continue;
        }
        if (npid > 0) {
            g_sups[i].bound_pid = npid;
            g_sups[i].state = SUP_STATE_READY;
            spin_unlock_irqrestore(&g_sup_lock, f);
            restarted++;
        } else {
            g_sups[i].state = SUP_STATE_IDLE;
            g_sups[i].last_status = npid;
            if (g_sups[i].restarts < g_sups[i].max_restarts) {
                g_sups[i].restarts++;
                uint32_t shift = g_sups[i].restarts > 6u ? 6u : (uint32_t)(g_sups[i].restarts - 1u);
                g_sups[i].backoff_ms = 50u << shift;
                g_sups[i].next_restart_us = now + (ktime_t)g_sups[i].backoff_ms * 1000;
                g_sups[i].pending_restart = 1;
            }
            spin_unlock_irqrestore(&g_sup_lock, f);
        }
#else
        (void)my_gen;
        f = spin_lock_irqsave(&g_sup_lock);
        if (g_sups[i].used && g_sups[i].gen == my_gen) g_sups[i].state = SUP_STATE_READY;
        spin_unlock_irqrestore(&g_sup_lock, f);
        restarted++;
#endif
    }
    return restarted;
}

int sup_get_restarts(int sid)
{
    if (sid < 0 || sid >= SUP_MAX) return -EINVAL;
    uint32_t f = spin_lock_irqsave(&g_sup_lock);
    int r = g_sups[sid].used ? (int)g_sups[sid].restarts : -EINVAL;
    spin_unlock_irqrestore(&g_sup_lock, f);
    return r;
}

uint32_t sup_get_backoff_ms(int sid)
{
    if (sid < 0 || sid >= SUP_MAX) return 0u;
    uint32_t f = spin_lock_irqsave(&g_sup_lock);
    uint32_t b = g_sups[sid].used ? g_sups[sid].backoff_ms : 0u;
    spin_unlock_irqrestore(&g_sup_lock, f);
    return b;
}

void fi_set(enum fi_kind kind, uint32_t trigger_after, uint32_t count)
{
    if ((unsigned)kind >= FI_COUNT) return;
    uint32_t f = spin_lock_irqsave(&g_sup_lock);
    g_fi[kind].skip = trigger_after;
    g_fi[kind].remain = count;
    if (count > 0) g_fi_active_mask |= BIT((uint32_t)kind);
    else           g_fi_active_mask &= ~BIT((uint32_t)kind);
    spin_unlock_irqrestore(&g_sup_lock, f);
}

bool fi_should_fail(enum fi_kind kind)
{
    if ((unsigned)kind >= FI_COUNT) return false;
    if (!(g_fi_active_mask & BIT((uint32_t)kind))) return false;
    uint32_t f = spin_lock_irqsave(&g_sup_lock);
    if (g_fi[kind].remain == 0) {
        g_fi_active_mask &= ~BIT((uint32_t)kind);
        spin_unlock_irqrestore(&g_sup_lock, f);
        return false;
    }
    if (g_fi[kind].skip > 0) {
        g_fi[kind].skip--;
        spin_unlock_irqrestore(&g_sup_lock, f);
        return false;
    }
    g_fi[kind].remain--;
    if (g_fi[kind].remain == 0) g_fi_active_mask &= ~BIT((uint32_t)kind);
    spin_unlock_irqrestore(&g_sup_lock, f);
    return true;
}

void fi_reset(void)
{
    uint32_t f = spin_lock_irqsave(&g_sup_lock);
    memset(g_fi, 0, sizeof(g_fi));
    g_fi_active_mask = 0u;
    spin_unlock_irqrestore(&g_sup_lock, f);
}

int hib_save_state(const struct hib_snapshot *snap)
{
    if (!snap) return -EINVAL;
    struct hib_snapshot s = *snap;
    s.magic = HIB_MAGIC;
    s.version = 1u;
    s.crc32 = hib_crc32(&s, offsetof(struct hib_snapshot, crc32));
    g_hib_buf = s;
    return 0;
}

int hib_load_state(struct hib_snapshot *out)
{
    if (!out) return -EINVAL;
    if (g_hib_buf.magic != HIB_MAGIC) return -ENOENT;
    uint32_t want = hib_crc32(&g_hib_buf, offsetof(struct hib_snapshot, crc32));
    if (want != g_hib_buf.crc32) return -EBADMSG;
    *out = g_hib_buf;
    return 0;
}

void hib_clear(void) { memset(&g_hib_buf, 0, sizeof(g_hib_buf)); }

void recov_record(uint32_t code, int status)
{
    uint32_t f = spin_lock_irqsave(&g_sup_lock);
    g_recov_cnt++;
    g_recov_last_code = code;
    g_recov_last_status = status;
    spin_unlock_irqrestore(&g_sup_lock, f);
}

uint32_t recov_count(void) { return g_recov_cnt; }

int fi_run_campaign(uint32_t *passed_out, uint32_t *total_out)
{
    static const enum fi_kind kinds[] = {
        FI_OOM, FI_DMA_TIMEOUT, FI_IO_ERR, FI_SUSPEND_FAIL, FI_USB_DISCONNECT, FI_POWER_LOSS
    };
    uint32_t passed = 0, total = ARRAY_SIZE(kinds);
    for (uint32_t i = 0; i < total; i++) {
        fi_set(kinds[i], 0u, 1u);
        if (fi_should_fail(kinds[i]) && !fi_should_fail(kinds[i])) passed++;
    }
    fi_reset();
    if (passed_out) *passed_out = passed;
    if (total_out) *total_out = total;
    return (passed == total) ? 0 : -EIO;
}

#ifndef HOST_TEST
#include <dyad/vfs.h>
struct sup_cfg_rec {
    char    name[16];
    char    exec_path[32];
    int8_t  dep_sid;
    uint8_t used;
    uint8_t pol;
    uint8_t max_restarts;
};

int sup_save_config(const char *path)
{
    if (!path) path = "/etc/services.cfg";
    int fd = vfs_open(path, DYAD_O_WRONLY | DYAD_O_CREAT | DYAD_O_TRUNC, 0600);
    if (fd < 0) return fd;
    struct sup_cfg_rec recs[SUP_MAX];
    uint32_t fl = spin_lock_irqsave(&g_sup_lock);
    for (int i = 0; i < SUP_MAX; i++) {
        memset(&recs[i], 0, sizeof(recs[i]));
        if (g_sups[i].used) {
            strlcpy(recs[i].name, g_sups[i].name, sizeof(recs[i].name));
            strlcpy(recs[i].exec_path, g_sups[i].exec_path, sizeof(recs[i].exec_path));
            recs[i].dep_sid = g_sups[i].dep_sid;
            recs[i].used = 1u;
            recs[i].pol = g_sups[i].pol;
            recs[i].max_restarts = g_sups[i].max_restarts;
        }
    }
    spin_unlock_irqrestore(&g_sup_lock, fl);
    ssize_t w = vfs_write(fd, recs, sizeof(recs));
    (void)vfs_close(fd);
    return (w == (ssize_t)sizeof(recs)) ? 0 : -EIO;
}

static bool sup_cfg_has_cycle(const struct sup_cfg_rec recs[SUP_MAX])
{
    for (int i = 0; i < SUP_MAX; i++) {
        if (!recs[i].used) continue;
        int cur = recs[i].dep_sid;
        for (int hops = 0; hops < SUP_MAX && cur >= 0; hops++) {
            if (cur >= SUP_MAX || !recs[cur].used) return true;
            if (cur == i) return true;
            cur = recs[cur].dep_sid;
        }
        if (cur >= 0) return true;
    }
    return false;
}

int sup_load_config(const char *path)
{
    if (!path) path = "/etc/services.cfg";
    int fd = vfs_open(path, DYAD_O_RDONLY, 0);
    if (fd < 0) return fd;
    struct sup_cfg_rec recs[SUP_MAX];
    ssize_t r = vfs_read(fd, recs, sizeof(recs));
    (void)vfs_close(fd);
    if (r != (ssize_t)sizeof(recs)) return -EBADMSG;

    /* Validate all entries before mutating live supervisor state */
    for (int i = 0; i < SUP_MAX; i++) {
        if (!recs[i].used) continue;
        recs[i].name[sizeof(recs[i].name) - 1u] = '\0';
        recs[i].exec_path[sizeof(recs[i].exec_path) - 1u] = '\0';
        if (!recs[i].name[0]) return -EINVAL;
        if (recs[i].pol > (uint8_t)SUP_RESTART_ALWAYS) return -EINVAL;
        if (recs[i].dep_sid < -1 || recs[i].dep_sid >= SUP_MAX) return -EINVAL;
        if (recs[i].dep_sid == i) return -EDEADLK;
        if (recs[i].dep_sid >= 0 && !recs[recs[i].dep_sid].used) return -EINVAL;
    }
    if (sup_cfg_has_cycle(recs)) return -EDEADLK;

    int loaded = 0;
    uint32_t fl = spin_lock_irqsave(&g_sup_lock);
    for (int i = 0; i < SUP_MAX; i++) {
        if (!recs[i].used) continue;
        memset(&g_sups[i], 0, sizeof(g_sups[i]));
        strlcpy(g_sups[i].name, recs[i].name, sizeof(g_sups[i].name));
        strlcpy(g_sups[i].exec_path, recs[i].exec_path, sizeof(g_sups[i].exec_path));
        g_sups[i].bound_pid = -1;
        g_sups[i].dep_sid = recs[i].dep_sid;
        g_sups[i].used = 1u;
        g_sups[i].state = SUP_STATE_IDLE;
        g_sups[i].gen = g_sup_gen++;
        if (g_sup_gen == 0u) g_sup_gen = 1u;
        g_sups[i].pol = recs[i].pol;
        g_sups[i].max_restarts = recs[i].max_restarts;
        if (g_sups[i].exec_path[0] != '\0') {
            g_sups[i].pending_restart = 1u;
            g_sups[i].next_restart_us = 0;
        }
        loaded++;
    }
    spin_unlock_irqrestore(&g_sup_lock, fl);
    return loaded;
}

int hib_save_flash(const char *path)
{
    if (!path) path = "/etc/hib.bin";
    if (g_hib_buf.magic != HIB_MAGIC) return -ENOENT;
    const char *tmp_path = "/etc/hib.bin.tmp";
    int fd = vfs_open(tmp_path, DYAD_O_WRONLY | DYAD_O_CREAT | DYAD_O_TRUNC, 0600);
    if (fd < 0) return fd;
    ssize_t w = vfs_write(fd, &g_hib_buf, sizeof(g_hib_buf));
    int cr = vfs_close(fd);
    if (w != (ssize_t)sizeof(g_hib_buf) || cr < 0) {
        (void)vfs_unlink(tmp_path);
        return -EIO;
    }
    int rr = vfs_rename(tmp_path, path);
    if (rr < 0) {
        (void)vfs_unlink(tmp_path);
        return rr;
    }
    return 0;
}

int hib_load_flash(const char *path, struct hib_snapshot *out)
{
    if (!out) return -EINVAL;
    if (!path) path = "/etc/hib.bin";
    int fd = vfs_open(path, DYAD_O_RDONLY, 0);
    if (fd < 0) return fd;
    struct hib_snapshot tmp;
    ssize_t r = vfs_read(fd, &tmp, sizeof(tmp));
    (void)vfs_close(fd);
    if (r != (ssize_t)sizeof(tmp) || tmp.magic != HIB_MAGIC) return -EBADMSG;
    if (hib_crc32(&tmp, offsetof(struct hib_snapshot, crc32)) != tmp.crc32) return -EBADMSG;
    *out = tmp;
    return 0;
}

int hib_recover_boot(void)
{
    struct hib_snapshot s;
    bool from_flash = false;
    int r = hib_load_state(&s);
    if (r < 0) {
        r = hib_load_flash("/etc/hib.bin", &s);
        from_flash = (r == 0);
    }
    if (r < 0) return 0; /* no hibernation snapshot present */
    if (s.exec_path[0]) {
        extern int exec_spawn(const char *path, char *const argv[], char *const envp[], const void *attr);
        int npid = exec_spawn(s.exec_path, NULL, NULL, NULL);
        if (npid <= 0) {
            /* Keep snapshot intact for diagnostic/retry on failed restore */
            recov_record(0x48494231u, npid);
            return npid;
        }
    }
    hib_clear();
    if (from_flash) {
        int ur = vfs_unlink("/etc/hib.bin");
        if (ur < 0) {
            klog(1, "hib", "failed to consume /etc/hib.bin (%d)", ur);
            recov_record(0x48494231u, ur);
            return ur;
        }
    }
    recov_record(0x48494231u, 0);
    return 1;
}
#else
int sup_save_config(const char *path) { (void)path; return 0; }
int sup_load_config(const char *path) { (void)path; return 0; }
int hib_save_flash(const char *path) { (void)path; return 0; }
int hib_load_flash(const char *path, struct hib_snapshot *out) { (void)path; (void)out; return -ENOENT; }
int hib_recover_boot(void) { return 0; }
#endif
