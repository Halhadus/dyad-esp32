/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Hardware profiler: log2 latency histograms, PC sampling, ftrace ring, memory bandwidth, IRAM report. */
#include <dyad/kernel.h>
#include <dyad/profiler.h>
#include <dyad/sync.h>

#define PROF_BUCKETS 8
#define PROF_FTRACE_MAX 16
#define PROF_SAMP_MAX   16

struct ftrace_ent { uint32_t tag; uint32_t arg; };
struct samp_ent   { uint32_t pc;  uint32_t cycles; };

static uint32_t g_hist[PROF_HIST_COUNT][PROF_BUCKETS];
static uint32_t g_hist_max[PROF_HIST_COUNT];
static struct ftrace_ent g_ft[PROF_FTRACE_MAX];
static struct samp_ent g_samp[PROF_SAMP_MAX];
static uint8_t g_ft_head = 0, g_samp_head = 0;
static uint64_t g_bw_sram = 0, g_bw_psram = 0;
static uint64_t g_ctx_cycles = 0;
static uint32_t g_ctx_cnt = 0;
static spinlock_t g_prof_lock = SPINLOCK_INIT;
#define PROF_PID_MAX 8
struct pid_prof_ent { int16_t pid; uint16_t samples; uint32_t last_seq; uint64_t total_us; };
static struct pid_prof_ent g_pid_prof[PROF_PID_MAX];
static uint32_t g_pid_seq = 1u;
static uint32_t g_pid_evicted = 0u;

void (*g_prof_wq_hook)(int hist_id, uint32_t us) = NULL;
void (*g_prof_pc_hook)(uint32_t pc, uint32_t pid, uint32_t dt_us) = NULL;

static void prof_hook_trampoline(int hist_id, uint32_t us)
{
    prof_hist_record((enum prof_hist_id)hist_id, us);
}

static void prof_pc_trampoline(uint32_t pc, uint32_t pid, uint32_t dt_us)
{
    /* Only record actual instruction addresses in the PC sample ring;
     * pc=0 is a periodic elapsed-time heartbeat for per-PID accounting. */
    if (pc != 0u) prof_sample_pc(pc, dt_us);
    if (pid > 0 && dt_us > 0u) prof_pid_record((int)pid, dt_us);
}

void prof_init(void)
{
    memset(g_hist, 0, sizeof(g_hist));
    memset(g_hist_max, 0, sizeof(g_hist_max));
    memset(g_ft, 0, sizeof(g_ft));
    memset(g_samp, 0, sizeof(g_samp));
    memset(g_pid_prof, 0, sizeof(g_pid_prof));
    g_ft_head = g_samp_head = 0;
    g_bw_sram = g_bw_psram = g_ctx_cycles = 0;
    g_ctx_cnt = 0;
    g_pid_seq = 1u;
    g_pid_evicted = 0u;
    g_prof_wq_hook = prof_hook_trampoline;
    g_prof_pc_hook = prof_pc_trampoline;
}

static uint32_t bucket_of(uint32_t us)
{
    /* <8, <32, <128, <512, <2048, <8192, <32768, >=32768 */
    uint32_t lim = 8u;
    for (uint32_t b = 0; b < PROF_BUCKETS - 1u; b++) {
        if (us < lim) return b;
        lim <<= 2;
    }
    return PROF_BUCKETS - 1u;
}

void prof_hist_record(enum prof_hist_id id, uint32_t us)
{
    if ((unsigned)id >= PROF_HIST_COUNT) return;
    uint32_t b = bucket_of(us);
    uint32_t f = spin_lock_irqsave(&g_prof_lock);
    g_hist[id][b]++;
    if (us > g_hist_max[id]) g_hist_max[id] = us;
    spin_unlock_irqrestore(&g_prof_lock, f);
}

void prof_sample_pc(uint32_t pc, uint32_t cycles)
{
    if (pc == 0u) return;
    uint32_t f = spin_lock_irqsave(&g_prof_lock);
    g_samp[g_samp_head].pc = pc;
    g_samp[g_samp_head].cycles = cycles;
    g_samp_head = (uint8_t)((g_samp_head + 1u) % PROF_SAMP_MAX);
    spin_unlock_irqrestore(&g_prof_lock, f);
}

void prof_ftrace(uint32_t tag, uint32_t arg)
{
    uint32_t f = spin_lock_irqsave(&g_prof_lock);
    g_ft[g_ft_head].tag = tag;
    g_ft[g_ft_head].arg = arg;
    g_ft_head = (uint8_t)((g_ft_head + 1u) % PROF_FTRACE_MAX);
    spin_unlock_irqrestore(&g_prof_lock, f);
}

void prof_bw_record(bool is_psram, uint32_t bytes)
{
    uint32_t f = spin_lock_irqsave(&g_prof_lock);
    if (is_psram) g_bw_psram += bytes;
    else g_bw_sram += bytes;
    spin_unlock_irqrestore(&g_prof_lock, f);
}

void prof_ctx_sw_record(uint32_t cycles)
{
    uint32_t f = spin_lock_irqsave(&g_prof_lock);
    g_ctx_cycles += cycles;
    g_ctx_cnt++;
    spin_unlock_irqrestore(&g_prof_lock, f);
}

void prof_pid_record(int pid, uint32_t us)
{
    if (pid <= 0) return;
    uint32_t f = spin_lock_irqsave(&g_prof_lock);
    int free_i = -1;
    int evict_i = 0;
    for (int i = 0; i < PROF_PID_MAX; i++) {
        if (g_pid_prof[i].pid == pid) {
            if (g_pid_prof[i].samples < UINT16_MAX) g_pid_prof[i].samples++;
            g_pid_prof[i].total_us += (uint64_t)us;
            g_pid_prof[i].last_seq = g_pid_seq++;
            spin_unlock_irqrestore(&g_prof_lock, f);
            return;
        }
        if (g_pid_prof[i].pid == 0 && free_i < 0) free_i = i;
        if ((int32_t)(g_pid_prof[i].last_seq - g_pid_prof[evict_i].last_seq) < 0)
            evict_i = i;
    }
    int slot = free_i;
    if (slot < 0) {
        slot = evict_i;
        g_pid_evicted++;
    }
    g_pid_prof[slot].pid = (int16_t)pid;
    g_pid_prof[slot].samples = 1u;
    g_pid_prof[slot].last_seq = g_pid_seq++;
    g_pid_prof[slot].total_us = (uint64_t)us;
    spin_unlock_irqrestore(&g_prof_lock, f);
}

void prof_release_pid(int pid)
{
    if (pid <= 0) return;
    uint32_t f = spin_lock_irqsave(&g_prof_lock);
    for (int i = 0; i < PROF_PID_MAX; i++) {
        if (g_pid_prof[i].pid == pid) {
            g_pid_prof[i].pid = 0;
            g_pid_prof[i].samples = 0u;
            g_pid_prof[i].last_seq = 0u;
            g_pid_prof[i].total_us = 0u;
        }
    }
    spin_unlock_irqrestore(&g_prof_lock, f);
}

#ifndef HOST_TEST
extern char _iram_start[];
extern char _iram_end[];
#endif

int prof_format(char *buf, size_t n)
{
    if (!buf || !n) return 0;
    static const char *const names[] = { "irq", "sched", "wq", "dma", "accel", "lock" };
    int w = snprintf(buf, n, "ctx_sw=%u avg_cyc=%u bw_sram=%llu bw_psram=%llu pid_evicted=%u\n",
                     (unsigned)g_ctx_cnt,
                     (unsigned)(g_ctx_cnt ? (g_ctx_cycles / g_ctx_cnt) : 0u),
                     (unsigned long long)g_bw_sram,
                     (unsigned long long)g_bw_psram,
                     (unsigned)g_pid_evicted);
#ifndef HOST_TEST
    if ((size_t)w < n - 1) {
        size_t iram_used = (size_t)(_iram_end - _iram_start);
        w += snprintf(buf + w, n - (size_t)w, "iram_used=%u B\n", (unsigned)iram_used);
    }
#endif
    for (int i = 0; i < PROF_HIST_COUNT && (size_t)w < n - 1; i++) {
        w += snprintf(buf + w, n - (size_t)w, "%-5s max=%uus [%u,%u,%u,%u,%u,%u,%u,%u]\n",
                      names[i], (unsigned)g_hist_max[i],
                      (unsigned)g_hist[i][0], (unsigned)g_hist[i][1],
                      (unsigned)g_hist[i][2], (unsigned)g_hist[i][3],
                      (unsigned)g_hist[i][4], (unsigned)g_hist[i][5],
                      (unsigned)g_hist[i][6], (unsigned)g_hist[i][7]);
    }
    for (int i = 0; i < PROF_PID_MAX && (size_t)w < n - 1; i++) {
        if (g_pid_prof[i].pid > 0)
            w += snprintf(buf + w, n - (size_t)w, "pid=%d samp=%u us=%llu\n",
                          (int)g_pid_prof[i].pid, (unsigned)g_pid_prof[i].samples,
                          (unsigned long long)g_pid_prof[i].total_us);
    }
    return w;
}
