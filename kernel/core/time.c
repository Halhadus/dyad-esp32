/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <dyad/kernel.h>
#include <dyad/time.h>
#include <dyad/irq.h>
#include <dyad/sched.h>
#include <dyad/power.h>
#include <dyad/sync.h>
#include "../arch/xtensa/regs.h"

#define HRTIMER_MAX 16

static volatile int64_t rt_offset_ns = 0;
static volatile uint64_t suspend_total_us = 0;
static volatile uint32_t rtc_slow_hz_cal = 136000u;
static spinlock_t time_lock = SPINLOCK_INIT;
static uint32_t next_compare[CONFIG_MAX_CORES];
static struct hrtimer *hr_list[HRTIMER_MAX];
static spinlock_t hr_lock = SPINLOCK_INIT;

static IRAM_ATTR void program_tick_from_now(void)
{
    uint32_t f = arch_irq_save();
    uint32_t mhz = power_get_cpu_mhz();
    if (!mhz) mhz = 80u;
    uint32_t period = mhz * (1000000u / CONFIG_TICK_HZ);
    uint32_t cycles;
    __asm__ volatile("rsr.ccount %0" : "=r"(cycles));
    uint32_t target = cycles + period;
    next_compare[cpu_id()] = target;
    __asm__ volatile("wsr.ccompare0 %0; rsync" :: "r"(target));
    arch_irq_restore(f);
}

IRAM_ATTR void time_reprogram_tick(void)
{
    program_tick_from_now();
}

static void program_tick_periodic(void)
{
    uint32_t mhz = power_get_cpu_mhz();
    if (!mhz) mhz = 80u;
    uint32_t period = mhz * (1000000u / CONFIG_TICK_HZ);
    int c = cpu_id();
    uint32_t now;
    __asm__ volatile("rsr.ccount %0" : "=r"(now));
    uint32_t target = next_compare[c] + period;
    if ((int32_t)(target - now) <= 0) target = now + period;
    next_compare[c] = target;
    __asm__ volatile("wsr.ccompare0 %0; rsync" :: "r"(target));
}

void time_core_tick(void)
{
    program_tick_periodic();
    sched_tick();
}

void time_init_local(void)
{
    program_tick_from_now();
    irq_enable_line(CPU_INT_TICK);
}

uint32_t time_rtc_slow_hz(void)
{
    return rtc_slow_hz_cal ? rtc_slow_hz_cal : 136000u;
}

uint32_t time_calibrate_rtc(void)
{
    /* Measure RTC slow counter ticks over 1000 us of SYSTIMER */
    REG_SET_BIT(RTC_CNTL_TIME_UPDATE_REG, BIT(31));
    memw();
    uint64_t r0 = ((uint64_t)REG_READ(RTC_CNTL_TIME1_REG) << 32) | REG_READ(RTC_CNTL_TIME0_REG);
    ktime_t t0 = ktime_get_us();
    udelay(1000u);
    REG_SET_BIT(RTC_CNTL_TIME_UPDATE_REG, BIT(31));
    memw();
    uint64_t r1 = ((uint64_t)REG_READ(RTC_CNTL_TIME1_REG) << 32) | REG_READ(RTC_CNTL_TIME0_REG);
    ktime_t dt = ktime_get_us() - t0;
    if (dt >= 500 && r1 > r0) {
        uint64_t est = ((r1 - r0) * 1000000ull) / (uint64_t)dt;
        if (est >= 20000ull && est <= 250000ull)
            rtc_slow_hz_cal = (uint32_t)est;
    }
    return rtc_slow_hz_cal;
}

void time_account_suspend_us(uint64_t delta_us)
{
    uint32_t f = spin_lock_irqsave(&time_lock);
    suspend_total_us += MIN(delta_us, UINT64_MAX - suspend_total_us);
    int64_t add = (int64_t)MIN(delta_us, (uint64_t)INT64_MAX / 1000u) * 1000;
    if (rt_offset_ns > INT64_MAX - add) rt_offset_ns = INT64_MAX;
    else rt_offset_ns += add;
    spin_unlock_irqrestore(&time_lock, f);
}

uint64_t time_get_suspend_us(void)
{
    uint32_t f = spin_lock_irqsave(&time_lock);
    uint64_t elapsed = suspend_total_us;
    spin_unlock_irqrestore(&time_lock, f);
    return elapsed;
}

int systimer_set_target_us(int comp, ktime_t target_us)
{
    if (comp < 1 || comp > 2) return -EINVAL;
    uint64_t ticks = (uint64_t)(target_us > 0 ? target_us : 0) * 16ull;
    REG_WRITE(SYSTIMER_TARGET_HI(comp), (uint32_t)((ticks >> 32) & 0xfffffu));
    REG_WRITE(SYSTIMER_TARGET_LO(comp), (uint32_t)(ticks & 0xffffffffu));
    REG_WRITE(SYSTIMER_TARGET_CONF(comp), 0u); /* one-shot on UNIT0 */
    REG_WRITE(SYSTIMER_COMP_LOAD(comp), BIT(0));
    REG_SET_BIT(SYSTIMER_INT_ENA_REG, BIT((uint32_t)comp));
    memw();
    return 0;
}

void systimer_disable_target(int comp)
{
    if (comp < 1 || comp > 2) return;
    REG_CLR_BIT(SYSTIMER_INT_ENA_REG, BIT((uint32_t)comp));
    REG_WRITE(SYSTIMER_INT_CLR_REG, BIT((uint32_t)comp));
    memw();
}

void time_init(void)
{
    REG_SET_BIT(SYSTEM_PERIP_CLK_EN0_REG, BIT(29));
    REG_CLR_BIT(SYSTEM_PERIP_RST_EN0_REG, BIT(29));
    REG_SET_BIT(SYSTIMER_CONF_REG, BIT(31) | BIT(30));
    memw();
    time_calibrate_rtc();
    time_init_local();
}

ktime_t ktime_get_us(void)
{
    uint32_t f = spin_lock_irqsave(&time_lock);
    REG_WRITE(SYSTIMER_UNIT0_OP_REG, BIT(30));
    memw();
    for (unsigned retry = 0; retry < 100000; retry++)
        if (REG_READ(SYSTIMER_UNIT0_OP_REG) & BIT(29)) break;
    uint32_t hi = REG_READ(SYSTIMER_UNIT0_VAL_HI);
    uint32_t lo = REG_READ(SYSTIMER_UNIT0_VAL_LO);
    uint64_t ticks = ((uint64_t)(hi & 0xfffffu) << 32) | lo;
    spin_unlock_irqrestore(&time_lock, f);
    return (ktime_t)(ticks / 16u);
}

uint64_t ktime_get_ms(void)
{
    return (uint64_t)(ktime_get_us() / 1000);
}

XIP_TEXT int64_t ktime_get_realtime_ns(void)
{
    ktime_t now = ktime_get_us();
    uint32_t f = spin_lock_irqsave(&time_lock);
    int64_t off = rt_offset_ns;
    spin_unlock_irqrestore(&time_lock, f);
    int64_t elapsed = now * 1000LL;
    return off > INT64_MAX - elapsed ? INT64_MAX : off + elapsed;
}

XIP_TEXT int ktime_set_realtime_ns(int64_t ns)
{
    int64_t elapsed = ktime_get_us() * 1000LL;
    if (ns < INT64_MIN + elapsed) return -EOVERFLOW;
    uint32_t f = spin_lock_irqsave(&time_lock);
    rt_offset_ns = ns - elapsed;
    spin_unlock_irqrestore(&time_lock, f);
    return 0;
}

void hrtimer_init(void)
{
    memset(hr_list, 0, sizeof(hr_list));
}

int hrtimer_start(struct hrtimer *t, ktime_t delay_us, uint32_t period_us,
                  hrtimer_cb_t cb, void *arg)
{
    if (!t || !cb || delay_us < 0) return -EINVAL;
    ktime_t now = ktime_get_us();
    if (delay_us > INT64_MAX - now) return -EOVERFLOW;
    ktime_t exp = now + delay_us;
    uint32_t f = spin_lock_irqsave(&hr_lock);
    t->expires_us = exp;
    t->period_us = period_us;
    t->cb = cb;
    t->arg = arg;
    t->periodic = (period_us > 0);
    if (!t->active) {
        int slot = -1;
        for (int i = 0; i < HRTIMER_MAX; i++) {
            if (!hr_list[i]) { slot = i; break; }
        }
        if (slot < 0) { spin_unlock_irqrestore(&hr_lock, f); return -ENOSPC; }
        hr_list[slot] = t;
        t->active = true;
    }
    ktime_t min_exp = exp;
    for (int i = 0; i < HRTIMER_MAX; i++) {
        if (hr_list[i] && hr_list[i]->active && hr_list[i]->expires_us < min_exp)
            min_exp = hr_list[i]->expires_us;
    }
    spin_unlock_irqrestore(&hr_lock, f);
    systimer_set_target_us(1, min_exp);
    return 0;
}

int hrtimer_cancel(struct hrtimer *t)
{
    if (!t) return -EINVAL;
    uint32_t f = spin_lock_irqsave(&hr_lock);
    for (int i = 0; i < HRTIMER_MAX; i++) {
        if (hr_list[i] == t) hr_list[i] = NULL;
    }
    t->active = false;
    spin_unlock_irqrestore(&hr_lock, f);
    return 0;
}

ktime_t hrtimer_next_event_us(void)
{
    ktime_t next = INT64_MAX;
    uint32_t f = spin_lock_irqsave(&hr_lock);
    for (int i = 0; i < HRTIMER_MAX; i++) {
        if (hr_list[i] && hr_list[i]->active && hr_list[i]->expires_us < next)
            next = hr_list[i]->expires_us;
    }
    spin_unlock_irqrestore(&hr_lock, f);
    return next;
}

void hrtimer_poll(void)
{
    ktime_t now = ktime_get_us();
    for (;;) {
        hrtimer_cb_t cb = NULL;
        void *arg = NULL;
        uint32_t f = spin_lock_irqsave(&hr_lock);
        for (int i = 0; i < HRTIMER_MAX; i++) {
            struct hrtimer *t = hr_list[i];
            if (t && t->active && t->expires_us <= now) {
                cb = t->cb;
                arg = t->arg;
                if (t->periodic && t->period_us > 0) {
                    t->expires_us = now + (ktime_t)t->period_us;
                } else {
                    t->active = false;
                    hr_list[i] = NULL;
                }
                break;
            }
        }
        spin_unlock_irqrestore(&hr_lock, f);
        if (!cb) break;
        cb(arg);
    }
}

XIP_TEXT int hrtimer_format(char *buf, size_t n)
{
    if (!buf || !n) return -EINVAL;
    int active = 0;
    ktime_t next = INT64_MAX;
    uint32_t f = spin_lock_irqsave(&hr_lock);
    for (int i = 0; i < HRTIMER_MAX; i++) {
        if (hr_list[i] && hr_list[i]->active) {
            active++;
            if (hr_list[i]->expires_us < next) next = hr_list[i]->expires_us;
        }
    }
    spin_unlock_irqrestore(&hr_lock, f);
    return snprintf(buf, n, "rtc_slow_hz=%u suspend_us=%u hrtimers_active=%d next_us=%d\n",
                    (unsigned)rtc_slow_hz_cal, (unsigned)suspend_total_us, active,
                    next == INT64_MAX ? -1 : (int)(next - ktime_get_us()));
}

IRAM_ATTR void udelay(uint32_t us)
{
    while (us > 0) {
        uint32_t chunk = us > 10000u ? 10000u : us;
        uint32_t mhz = power_get_cpu_mhz();
        if (!mhz) mhz = 80u;
        uint32_t cycles = chunk * mhz;
        uint32_t start, now;
        __asm__ volatile("rsr.ccount %0" : "=r"(start));
        do {
            __asm__ volatile("rsr.ccount %0" : "=r"(now));
        } while ((uint32_t)(now - start) < cycles);
        us -= chunk;
    }
}
void mdelay(uint32_t ms) { while (ms--) udelay(1000u); }
