/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef DYAD_TIME_H
#define DYAD_TIME_H

#include <dyad/kernel.h>

typedef void (*hrtimer_cb_t)(void *arg);

struct hrtimer {
    ktime_t      expires_us;
    uint32_t     period_us;
    hrtimer_cb_t cb;
    void        *arg;
    bool         active;
    bool         periodic;
};

struct clocksource_info {
    const char *name;
    uint32_t    freq_hz;
    uint64_t    (*read_ticks)(void);
};

void     time_init(void);
void     time_init_local(void);
ktime_t  ktime_get_us(void);

/* A zero deadline means no timer. Saturate long relative waits. */
static inline ktime_t ktime_deadline_us(ktime_t delay)
{
    if (delay <= 0) return 0;
    ktime_t now = ktime_get_us();
    return now + MIN(delay, INT64_MAX - now);
}

uint64_t ktime_get_ms(void);
int64_t  ktime_get_realtime_ns(void);
int      ktime_set_realtime_ns(int64_t ns);
void     udelay(uint32_t us);
void     mdelay(uint32_t ms);

/* Dynamic RTC slow-clock calibration & suspend accounting */
uint32_t time_rtc_slow_hz(void);
uint32_t time_calibrate_rtc(void);
void     time_account_suspend_us(uint64_t delta_us);
uint64_t time_get_suspend_us(void);

/* High-resolution timers & tickless next-event */
void     hrtimer_init(void);
int      hrtimer_start(struct hrtimer *t, ktime_t delay_us, uint32_t period_us,
                       hrtimer_cb_t cb, void *arg);
int      hrtimer_cancel(struct hrtimer *t);
ktime_t  hrtimer_next_event_us(void);
void     hrtimer_poll(void);
int      hrtimer_format(char *buf, size_t n);

/* SYSTIMER comparator 1 & 2 helpers */
int      systimer_set_target_us(int comp, ktime_t target_us);
void     systimer_disable_target(int comp);

#endif
