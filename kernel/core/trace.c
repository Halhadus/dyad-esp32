/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <dyad/kernel.h>
#include <dyad/trace.h>
#include <dyad/sync.h>
#include <dyad/time.h>

static struct trace_record trace_ring[CONFIG_TRACE_RING_SIZE];
static uint32_t trace_head = 0;
static uint32_t trace_mask = 0xffffffffu;
static bool trace_on = false;
static spinlock_t trace_lock = SPINLOCK_INIT;

void trace_init(void)
{
    uint32_t f = spin_lock_irqsave(&trace_lock);
    trace_head = 0;
    memset(trace_ring, 0, sizeof(trace_ring));
    trace_on = false;
    spin_unlock_irqrestore(&trace_lock, f);
}

void trace_enable(bool on)
{
    uint32_t f = spin_lock_irqsave(&trace_lock);
    trace_on = on;
    spin_unlock_irqrestore(&trace_lock, f);
}

bool trace_enabled(void) { return trace_on; }
void trace_set_mask(uint32_t mask) { trace_mask = mask; }
uint32_t trace_get_mask(void) { return trace_mask; }

void trace_clear(void)
{
    uint32_t f = spin_lock_irqsave(&trace_lock);
    trace_head = 0;
    spin_unlock_irqrestore(&trace_lock, f);
}

void trace_record_event(uint16_t type, uint8_t subsys, uint32_t arg0, uint32_t arg1)
{
    if (!trace_on) return;
    if (subsys < 32 && !(trace_mask & BIT(subsys))) return;
    uint32_t f = spin_lock_irqsave(&trace_lock);
    struct trace_record *r = &trace_ring[trace_head % CONFIG_TRACE_RING_SIZE];
    r->ts_us = (uint64_t)ktime_get_us();
    r->type = type;
    r->subsys = subsys;
    r->core = (uint8_t)cpu_id();
    r->arg0 = arg0;
    r->arg1 = arg1;
    trace_head++;
    spin_unlock_irqrestore(&trace_lock, f);
}

const char *trace_type_name(uint16_t type)
{
    static const char *const names[] = {
        "NONE", "SCHED_SW", "SCHED_WAKE", "SCHED_MIG",
        "IRQ_ENT", "IRQ_EXT", "SYS_ENT", "SYS_EXT",
        "DMA_START", "DMA_DONE", "DMA_ERR",
        "MM_ALLOC", "MM_FREE", "MM_PRESS",
        "PM_FREQ", "PM_SLEEP", "PM_WAKE",
        "LCK_CONT", "LCK_DEAD",
        "IPC_SEND", "IPC_RECV",
        "ACC_SUB", "ACC_DONE",
        "IO_SUB", "IO_DONE", "CUSTOM"
    };
    if (type >= ARRAY_SIZE(names)) return "UNK";
    return names[type];
}

size_t trace_read(struct trace_record *out, size_t max_records)
{
    if (!out || !max_records) return 0;
    uint32_t f = spin_lock_irqsave(&trace_lock);
    size_t avail = MIN((size_t)trace_head, (size_t)CONFIG_TRACE_RING_SIZE);
    if (avail > max_records) avail = max_records;
    size_t start = (size_t)trace_head - avail;
    for (size_t i = 0; i < avail; i++)
        out[i] = trace_ring[(start + i) % CONFIG_TRACE_RING_SIZE];
    spin_unlock_irqrestore(&trace_lock, f);
    return avail;
}

XIP_TEXT int trace_format(char *buf, size_t n)
{
    if (!buf || !n) return -EINVAL;
    struct trace_record tmp[32];
    size_t cnt = trace_read(tmp, 32);
    int w = snprintf(buf, n, "trace=%s events=%u cap=%u\n",
                     trace_on ? "on" : "off", (unsigned)trace_head, (unsigned)CONFIG_TRACE_RING_SIZE);
    if (w < 0) return w;
    for (size_t i = 0; i < cnt && (size_t)w < n - 1; i++) {
        int m = snprintf(buf + w, n - (size_t)w, "%u c%u %-10s a0=0x%x a1=0x%x\n",
                         (unsigned)tmp[i].ts_us, (unsigned)tmp[i].core,
                         trace_type_name(tmp[i].type),
                         (unsigned)tmp[i].arg0, (unsigned)tmp[i].arg1);
        if (m > 0) w += (size_t)m >= n - (size_t)w ? (int)(n - (size_t)w) - 1 : m;
    }
    return w;
}
