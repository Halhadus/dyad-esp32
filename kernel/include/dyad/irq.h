/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef DYAD_IRQ_H
#define DYAD_IRQ_H

#include <dyad/kernel.h>

typedef void (*irq_handler_t)(void *arg);

void irq_init(void);
void irq_init_local(void);

#define S3_LEVEL1_MASK        0x000637ffu
#define S3_EXTERNAL_LEVEL     0x8fbe333fu
#define S3_IRQ_DISCONNECTED   6u
static inline bool irq_line_routable(int line)
{
    return (unsigned)line < 32u && ((S3_LEVEL1_MASK & S3_EXTERNAL_LEVEL) & BIT(line));
}

struct irq_stat {
    uint16_t source;
    uint8_t  core;
    uint8_t  cpu_int;
    uint8_t  threaded;
    uint8_t  storm_masked;
    uint16_t _pad;
    uint32_t count;
    uint32_t max_latency_us;
    uint64_t total_us;
    const char *name;
};

int  irq_attach(int core, int source, int cpu_int, irq_handler_t handler, void *arg);
int  irq_attach_ex(int core, int source, int cpu_int, const char *name,
                   irq_handler_t top_half, irq_handler_t thread_fn, void *arg);
void irq_detach(int core, int cpu_int);
int  irq_set_affinity(int source, int target_core);
void irq_balance(void);
void irq_enable_line(int cpu_int);
void irq_disable_line(int cpu_int);
void irq_dispatch(int cpu_int);
void irq_account_cpu1_park(ktime_t elapsed);
void irq_set_source_mask(int core, int source, bool unmask);
void irq_set_storm_limit(uint32_t max_per_10ms);
int  irq_format_stats(char *buf, size_t n);
uint32_t irq_total_count(void);

/* Deferred workqueue (per-core, priority-aware) */
typedef void (*work_fn_t)(void *arg);
struct work_item {
    work_fn_t fn;
    void     *arg;
    ktime_t   run_at_us;
    uint8_t   prio;
    uint8_t   core;
    bool      queued;
    volatile bool running;
};
void wq_sys_init(void);
void kworker_init(void);
uint32_t kworker_online_mask(void);
int  work_submit(struct work_item *w, work_fn_t fn, void *arg);
int  work_submit_prio(struct work_item *w, work_fn_t fn, void *arg, uint8_t prio);
int  work_submit_core(int core, struct work_item *w, work_fn_t fn, void *arg, uint8_t prio);
int  work_submit_delayed(struct work_item *w, work_fn_t fn, void *arg, uint32_t delay_us);
int  work_cancel(struct work_item *w);
/* Returns: 0 = definitively canceled while queued (caller may run locally),
 *          1 = already started/completed (caller MUST NOT re-run),
 *         <0 = timeout/error (still running; caller must wait before freeing ctx). */
int  work_cancel_sync(struct work_item *w, ktime_t timeout_us);
int  work_flush_core(int core);
int  work_flush_all(void);
int  work_poll_budget(uint32_t max_items, uint32_t budget_us);
void work_poll(void);
uint32_t work_overflow_count(void);
uint32_t work_overrun_count(void);
uint32_t work_running_count(void);
uint32_t work_pending_count(void);
uint32_t work_pending_core(int core);
uint32_t work_next_delay_us(int core);
uint64_t work_kworker_runtime_us(int core);
bool work_rescan_pending(int core);

#define CPU_INT_TICK       6
#define CPU_INT_TIMER0     1
#define CPU_INT_SW_IPI     12
#define CPU_INT_GPIO       2
#define CPU_INT_SPI2       3
#define CPU_INT_SPI3       4
#define CPU_INT_USB        5
#define CPU_INT_UART0      8
#define CPU_INT_GDMA       9
#define CPU_INT_PERIPH_LO  0
#define CPU_INT_UIO_BASE   0
#define CPU_INT_PERIPH_HI  13
#define CPU_INT_CAN        17
#define CPU_INT_SDMMC      18

#endif
