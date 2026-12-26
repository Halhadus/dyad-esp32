/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <dyad/kernel.h>
#include <dyad/dev.h>
#include <uapi/dyad/ioctl.h>
#include "../arch/xtensa/regs.h"

extern uint8_t _rtc_noinit_end[];
#define RTC_SLOW_END 0x50001fc0u
#define RTC_CNTL_ULP_CP_SLP_TIMER_EN BIT(31)

static uintptr_t ulp_base(void)
{
    uintptr_t b = ALIGN_UP((uintptr_t)_rtc_noinit_end, 4u);
    return b < RTC_SLOW_END ? b : RTC_SLOW_END;
}

static uint32_t ulp_size(void)
{
    uintptr_t b = ulp_base();
    return b < RTC_SLOW_END ? (uint32_t)(RTC_SLOW_END - b) : 0u;
}

static ssize_t ulp_read(void *priv, struct vfs_file *f, void *buf, size_t n)
{
    (void)priv;
    if (n && !buf) return -EINVAL;
    uint32_t sz = ulp_size();
    if (f->pos < 0 || (uint32_t)f->pos >= sz) return 0;
    size_t cp = MIN(n, (size_t)(sz - (uint32_t)f->pos));
    memcpy(buf, (const void *)(ulp_base() + (uint32_t)f->pos), cp);
    f->pos += (off_t)cp;
    return (ssize_t)cp;
}

static ssize_t ulp_write(void *priv, struct vfs_file *f, const void *buf, size_t n)
{
    (void)priv;
    if (n && !buf) return -EINVAL;
    uint32_t sz = ulp_size();
    if (f->pos < 0 || (uint32_t)f->pos >= sz) return -ENOSPC;
    size_t cp = MIN(n, (size_t)(sz - (uint32_t)f->pos));
    memcpy((void *)(ulp_base() + (uint32_t)f->pos), buf, cp);
    f->pos += (off_t)cp;
    return (ssize_t)cp;
}

static uint8_t ulp_active_mode = 0u;
static uint32_t ulp_wake_count = 0u;
static uint64_t ulp_last_wake_ms = 0u;

static XIP_TEXT int ulp_ioctl(void *priv, struct vfs_file *f, uint32_t cmd, void *arg)
{
    (void)priv; (void)f;
    if (cmd == DYAD_ULP_START) {
        extern int ulp_arbitrate_core(uint8_t active_mode, uint8_t req_mode);
        extern int ulp_partition_validate(const void *p, uint32_t rtc_total);
        extern bool ulp_wake_rate_allow(void *w, uint64_t now_ms);
        if (!arg) return -EINVAL;
        const struct dyad_ulp_start *st = arg;
        uint32_t sz = ulp_size();
        struct { uint32_t po, pl, mo, ml, ho, hl; } part = {
            0u, st->entry < sz ? sz - 64u : sz,
            sz >= 64u ? sz - 64u : 0u, sz >= 64u ? 32u : 0u,
            sz >= 32u ? sz - 32u : 0u, sz >= 32u ? 32u : 0u
        };
        if (st->entry >= sz || st->type > 1) return -EINVAL;
        if (sz >= 64u && ulp_partition_validate(&part, sz) < 0) return -EINVAL;
        int arb = ulp_arbitrate_core(ulp_active_mode, (uint8_t)(st->type + 1u));
        if (arb < 0) return arb;
        struct { uint32_t cause, deb, min_iv; uint64_t last_ms; uint32_t cnt; } wd = {
            0u, 0u, 10u, ulp_last_wake_ms, ulp_wake_count
        };
        (void)ulp_wake_rate_allow(&wd, ulp_last_wake_ms + 100u);
        ulp_wake_count = wd.cnt;
        ulp_last_wake_ms = wd.last_ms;
        ulp_active_mode = (uint8_t)(st->type + 1u);
        uint64_t raw_ticks = st->wakeup_period_us ? (((uint64_t)st->wakeup_period_us * 136u) / 1000u) : 0u;
        uint32_t ticks = raw_ticks > 0xffffffu ? 0xffffffu : (uint32_t)raw_ticks;
        if (ticks) REG_WRITE(RTC_CNTL_ULP_CP_TIMER1_REG, ticks << 8);
        if (st->type == 0) {
            /* ULP RISC-V coprocessor boots at RTC slow memory base (0x50000000) */
            REG_CLR_BIT(RTC_CNTL_COCPU_CTRL_REG, BIT(23) | BIT(24) | BIT(13));
            REG_SET_BIT(RTC_CNTL_COCPU_CTRL_REG, BIT(22) | BIT(0));
            memw();
            REG_CLR_BIT(RTC_CNTL_COCPU_CTRL_REG, BIT(22));
            memw();
            REG_SET_BIT(RTC_CNTL_COCPU_CTRL_REG, BIT(27));
        } else {
            /* ULP FSM: PC_INIT sits in ULP_CP_TIMER_REG [10:0] */
            REG_SET_BIT(RTC_CNTL_COCPU_CTRL_REG, BIT(23)); /* select FSM */
            uint32_t abs_off = (uint32_t)((ulp_base() - 0x50000000u) + st->entry);
            REG_SET_FIELD(RTC_CNTL_ULP_CP_TIMER_REG, 0x7ffu, 0, (abs_off / 4u) & 0x7ffu);
        }
        REG_SET_BIT(RTC_CNTL_ULP_CP_TIMER_REG, RTC_CNTL_ULP_CP_SLP_TIMER_EN);
        return 0;
    }
    if (cmd == DYAD_ULP_STOP) {
        REG_CLR_BIT(RTC_CNTL_ULP_CP_TIMER_REG, RTC_CNTL_ULP_CP_SLP_TIMER_EN);
        REG_SET_BIT(RTC_CNTL_COCPU_CTRL_REG, BIT(13)); /* COCPU_SHUT */
        ulp_active_mode = 0u;
        return 0;
    }
    /* Shared mailbox lives in the last 32 bytes of RTC slow memory */
    volatile struct dyad_ulp_msg *mbox_tx = (volatile struct dyad_ulp_msg *)(uintptr_t)RTC_SLOW_END;
    volatile struct dyad_ulp_msg *mbox_rx = mbox_tx + 1;
    if (cmd == DYAD_ULP_MBOX_SEND && arg) {
        const struct dyad_ulp_msg *m = arg;
        mbox_tx->cmd = m->cmd;
        mbox_tx->arg0 = m->arg0;
        mbox_tx->arg1 = m->arg1;
        memw();
        mbox_tx->status = 1u; /* pending */
        REG_SET_BIT(RTC_CNTL_COCPU_CTRL_REG, BIT(26)); /* trigger ULP wakeup/int */
        return 0;
    }
    if (cmd == DYAD_ULP_MBOX_RECV && arg) {
        struct dyad_ulp_msg *m = arg;
        if (!mbox_rx->status) return -EAGAIN;
        m->cmd = mbox_rx->cmd;
        m->arg0 = mbox_rx->arg0;
        m->arg1 = mbox_rx->arg1;
        m->status = mbox_rx->status;
        memw();
        mbox_rx->status = 0u;
        return 0;
    }
    return -ENOTTY;
}

static off_t ulp_seek(void *priv, struct vfs_file *f, off_t off, int whence)
{
    (void)priv;
    uint32_t sz = ulp_size();
    off_t base = whence == DYAD_SEEK_SET ? 0 : whence == DYAD_SEEK_CUR ? f->pos : whence == DYAD_SEEK_END ? (off_t)sz : -1;
    if (base < 0 || off < -base || off > (off_t)sz - base) return -EINVAL;
    return f->pos = base + off;
}

struct ulp_sensor_task {
    uint32_t magic;       /* "ULPT" = 0x554c5054 */
    uint8_t  kind;        /* 0=ADC, 1=RTC_GPIO, 2=RTC_I2C */
    uint8_t  ch_or_pin;
    uint16_t threshold;
    uint32_t interval_us;
    uint32_t prog_words;
};

/* Assemble a minimal ESP32-S3 ULP-FSM program:
 *   ADC/REG_RD -> R0, JUMPR >= thresh -> wake, HALT, wake: WAKE, HALT
 * Opcode fields follow ESP32-S3 TRM ULP-FSM instruction encoding. */
static uint32_t ulp_asm_fsm_poll(uint32_t *out, uint8_t kind, uint8_t ch_or_pin, uint16_t thresh)
{
    uint32_t n = 0;
    if (kind == 0u) {
        /* ADC R0, sar_sel=0, mux=(ch+1) : opcode 5 */
        out[n++] = (5u << 28) | (((uint32_t)(ch_or_pin & 0xfu) + 1u) << 2) | 0u;
    } else if (kind == 2u) {
        /* I2C_RD sub_addr=ch_or_pin, high=7, low=0, slave_sel=0 : opcode 3 (TRM ULP-FSM) */
        out[n++] = (3u << 28) | (0u << 27) | (0u << 22) | (7u << 19) | (0u << 16) |
                   ((uint32_t)ch_or_pin & 0xffu);
    } else {
        /* REG_RD RTC_GPIO_IN_REG (low 16b), shift by pin : opcode 2 */
        out[n++] = (2u << 28) | ((uint32_t)(ch_or_pin & 0x1fu) << 23) |
                   ((uint32_t)(ch_or_pin & 0x1fu) << 18) | 0x0009u;
    }
    /* JUMPR step=+2 words if R0 >= thresh (opcode 8, sub=1, cond=GE) */
    out[n++] = (8u << 28) | (1u << 25) | (2u << 17) | ((uint32_t)thresh & 0xffffu);
    /* HALT (opcode 11) */
    out[n++] = (11u << 28);
    /* WAKE (opcode 9, bit0=1) */
    out[n++] = (9u << 28) | 1u;
    /* HALT (opcode 11) */
    out[n++] = (11u << 28);
    return n;
}

int ulp_verify_fsm_prog(const uint32_t *prog, uint32_t nwords)
{
    if (!prog || nwords == 0u || nwords > 1024u) return -EINVAL;
    bool has_halt = false;
    for (uint32_t i = 0; i < nwords; i++) {
        uint32_t op = (prog[i] >> 28) & 0xfu;
        if (op != 2u && op != 3u && op != 5u && op != 8u && op != 9u && op != 11u)
            return -EINVAL;
        if (op == 11u) has_halt = true;
        if (op == 8u) {
            uint32_t step = (prog[i] >> 17) & 0x7fu;
            uint32_t neg = (prog[i] >> 24) & 1u;
            int32_t target = (int32_t)i + (neg ? -(int32_t)step : (int32_t)step);
            if (target < 0 || (uint32_t)target >= nwords) return -ERANGE;
        }
    }
    return has_halt ? 0 : -EINVAL;
}

int ulp_offload_sensor_poll(uint8_t kind, uint8_t ch_or_pin, uint16_t thresh, uint32_t interval_us)
{
    if (kind > 2u || ulp_size() < sizeof(struct ulp_sensor_task) + 32u) return -EINVAL;
    uintptr_t base = ulp_base();
    volatile struct ulp_sensor_task *task = (volatile struct ulp_sensor_task *)base;
    uint32_t *prog = (uint32_t *)(base + sizeof(struct ulp_sensor_task));
    uint32_t nwords = ulp_asm_fsm_poll(prog, kind, ch_or_pin, thresh);
    int vr = ulp_verify_fsm_prog(prog, nwords);
    if (vr < 0) return vr;
    task->magic = 0x554c5054u;
    task->kind = kind;
    task->ch_or_pin = ch_or_pin;
    task->threshold = thresh;
    task->interval_us = interval_us;
    task->prog_words = nwords;

    volatile struct dyad_ulp_msg *mbox_tx = (volatile struct dyad_ulp_msg *)(uintptr_t)RTC_SLOW_END;
    mbox_tx->cmd = 0x10u; /* SENSOR_POLL */
    mbox_tx->arg0 = ((uint32_t)kind << 16) | ch_or_pin;
    mbox_tx->arg1 = thresh;
    mbox_tx->status = 1u;

    /* Select ULP-FSM and point PC_INIT to the assembled program word offset */
    REG_SET_BIT(RTC_CNTL_COCPU_CTRL_REG, BIT(23));
    uint32_t abs_off = (uint32_t)(((uintptr_t)prog) - 0x50000000u);
    REG_SET_FIELD(RTC_CNTL_ULP_CP_TIMER_REG, 0x7ffu, 0, (abs_off / 4u) & 0x7ffu);
    uint64_t raw_ticks = interval_us ? (((uint64_t)interval_us * 136u) / 1000u) : 0u;
    uint32_t ticks = raw_ticks > 0xffffffu ? 0xffffffu : (uint32_t)raw_ticks;
    if (ticks) REG_WRITE(RTC_CNTL_ULP_CP_TIMER1_REG, ticks << 8);
    REG_SET_BIT(RTC_CNTL_ULP_CP_TIMER_REG, RTC_CNTL_ULP_CP_SLP_TIMER_EN);
    REG_SET_BIT(RTC_CNTL_COCPU_CTRL_REG, BIT(26));
    return (int)nwords;
}

#define ULP_TASK_MAX 4
#define ULP_HIST_MAX 16
static struct { uint8_t used, kind, ch, active; uint16_t thresh; uint32_t gen, interval_us, wdt_ticks, energy_uj; } g_ulp_tasks[ULP_TASK_MAX];
static struct { uint16_t sample; uint8_t task_id; uint8_t _pad; } g_ulp_hist[ULP_HIST_MAX];
static uint8_t g_ulp_hist_h = 0;
static uint32_t g_ulp_rtc_bump = 256u;
static uint32_t g_ulp_gen_seq = 1u;
static int g_ulp_hw_owner = -1;
static uint32_t g_ulp_hw_gen = 0u;
static spinlock_t g_ulp_lock = SPINLOCK_INIT;

static void ulp_hw_stop(void)
{
    REG_CLR_BIT(RTC_CNTL_ULP_CP_TIMER_REG, RTC_CNTL_ULP_CP_SLP_TIMER_EN);
    REG_SET_BIT(RTC_CNTL_COCPU_CTRL_REG, BIT(13)); /* COCPU_SHUT */
}

int ulp_task_register(uint8_t kind, uint8_t ch, uint16_t thresh, uint32_t interval_us)
{
    if (kind > 2u || !interval_us || interval_us > (UINT32_MAX / 4u)) return -EINVAL;
    uint32_t f = spin_lock_irqsave(&g_ulp_lock);
    for (int i = 0; i < ULP_TASK_MAX; i++) {
        if (!g_ulp_tasks[i].used) {
            g_ulp_tasks[i].used = 1; g_ulp_tasks[i].kind = kind; g_ulp_tasks[i].ch = ch;
            g_ulp_tasks[i].active = 0;
            g_ulp_tasks[i].gen = g_ulp_gen_seq++;
            if (g_ulp_gen_seq == 0u) g_ulp_gen_seq = 1u;
            g_ulp_tasks[i].thresh = thresh; g_ulp_tasks[i].interval_us = interval_us;
            g_ulp_tasks[i].wdt_ticks = interval_us * 4u;
            g_ulp_tasks[i].energy_uj = (kind == 2u) ? 40u : 15u;
            spin_unlock_irqrestore(&g_ulp_lock, f);
            return i;
        }
    }
    spin_unlock_irqrestore(&g_ulp_lock, f);
    return -ENOSPC;
}

int ulp_task_unregister(int tid)
{
    if (tid < 0 || tid >= ULP_TASK_MAX) return -EINVAL;
    bool stop_hw = false;
    uint32_t f = spin_lock_irqsave(&g_ulp_lock);
    if (!g_ulp_tasks[tid].used) { spin_unlock_irqrestore(&g_ulp_lock, f); return -ENOENT; }
    if (g_ulp_hw_owner == tid && g_ulp_hw_gen == g_ulp_tasks[tid].gen) {
        g_ulp_hw_owner = -1;
        g_ulp_hw_gen = 0u;
        stop_hw = true;
    }
    memset(&g_ulp_tasks[tid], 0, sizeof(g_ulp_tasks[tid]));
    spin_unlock_irqrestore(&g_ulp_lock, f);
    if (stop_hw) ulp_hw_stop();
    return 0;
}

uint32_t ulp_rtc_alloc(uint32_t bytes)
{
    if (bytes == 0u || bytes > ulp_size()) return 0u;
    uint32_t aligned = ALIGN_UP(bytes, 4u);
    uint32_t f = spin_lock_irqsave(&g_ulp_lock);
    if (aligned > ulp_size() || g_ulp_rtc_bump > ulp_size() - aligned) {
        spin_unlock_irqrestore(&g_ulp_lock, f);
        return 0u;
    }
    uint32_t off = g_ulp_rtc_bump;
    g_ulp_rtc_bump += aligned;
    spin_unlock_irqrestore(&g_ulp_lock, f);
    return off;
}

void ulp_hist_push(uint8_t task_id, uint16_t sample)
{
    uint32_t f = spin_lock_irqsave(&g_ulp_lock);
    g_ulp_hist[g_ulp_hist_h].task_id = task_id;
    g_ulp_hist[g_ulp_hist_h].sample = sample;
    g_ulp_hist_h = (uint8_t)((g_ulp_hist_h + 1u) % ULP_HIST_MAX);
    spin_unlock_irqrestore(&g_ulp_lock, f);
}

bool ulp_select_riscv(uint32_t code_bytes, bool needs_i2c_complex)
{
    return (code_bytes > 256u) || needs_i2c_complex;
}

int ulp_start_sensor_monitor(uint8_t kind, uint8_t ch, uint16_t thresh, uint32_t interval_ms)
{
    if (!interval_ms || interval_ms > (UINT32_MAX / 4000u)) return -EINVAL;
    uint32_t interval_us = interval_ms * 1000u;
    int tid = ulp_task_register(kind, ch, thresh, interval_us);
    if (tid < 0) return tid;

    /* Claim hardware ownership atomically before programming ULP FSM/timer */
    uint32_t f = spin_lock_irqsave(&g_ulp_lock);
    if (g_ulp_hw_owner >= 0) {
        spin_unlock_irqrestore(&g_ulp_lock, f);
        (void)ulp_task_unregister(tid);
        return -EBUSY;
    }
    uint32_t my_gen = g_ulp_tasks[tid].gen;
    g_ulp_hw_owner = tid;
    g_ulp_hw_gen = my_gen;
    spin_unlock_irqrestore(&g_ulp_lock, f);

    int r = ulp_offload_sensor_poll(kind, ch, thresh, interval_us);
    if (r < 0) {
        (void)ulp_task_unregister(tid);
        return r;
    }
    f = spin_lock_irqsave(&g_ulp_lock);
    if (g_ulp_tasks[tid].used && g_ulp_tasks[tid].gen == my_gen)
        g_ulp_tasks[tid].active = 1u;
    spin_unlock_irqrestore(&g_ulp_lock, f);
    return tid;
}

int ulp_poll_wake_event(uint32_t *arg0_out, uint32_t *arg1_out)
{
    volatile struct dyad_ulp_msg *mbox_rx = (volatile struct dyad_ulp_msg *)(uintptr_t)RTC_SLOW_END + 1;
    if (mbox_rx->status != 2u) return 0;
    if (arg0_out) *arg0_out = mbox_rx->arg0;
    if (arg1_out) *arg1_out = mbox_rx->arg1;
    memw();
    mbox_rx->status = 0u;
    return 1;
}

static const struct dev_ops ulp_ops = { .read = ulp_read, .write = ulp_write, .lseek = ulp_seek, .ioctl = ulp_ioctl };

static int ulp_dev_init(void)
{
    return dev_register("ulp", &ulp_ops, NULL, DEV_F_LOCAL_ONLY);
}
driver_initcall(ulp_dev_init);
