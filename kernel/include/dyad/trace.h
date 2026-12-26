/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef DYAD_TRACE_H
#define DYAD_TRACE_H

#include <dyad/kernel.h>

enum trace_event_type {
    TRACE_NONE = 0,
    TRACE_SCHED_SWITCH,
    TRACE_SCHED_WAKE,
    TRACE_SCHED_MIGRATE,
    TRACE_IRQ_ENTER,
    TRACE_IRQ_EXIT,
    TRACE_SYSCALL_ENTER,
    TRACE_SYSCALL_EXIT,
    TRACE_DMA_START,
    TRACE_DMA_DONE,
    TRACE_DMA_ERR,
    TRACE_MM_ALLOC,
    TRACE_MM_FREE,
    TRACE_MM_PRESSURE,
    TRACE_PM_FREQ,
    TRACE_PM_SLEEP,
    TRACE_PM_WAKE,
    TRACE_LOCK_CONTEND,
    TRACE_LOCK_DEADLK,
    TRACE_IPC_SEND,
    TRACE_IPC_RECV,
    TRACE_ACCEL_SUBMIT,
    TRACE_ACCEL_DONE,
    TRACE_IO_SUBMIT,
    TRACE_IO_DONE,
    TRACE_CUSTOM,
};

struct trace_record {
    uint64_t ts_us;
    uint32_t arg0;
    uint32_t arg1;
    uint16_t type;
    uint8_t  core;
    uint8_t  subsys;
};

void   trace_init(void);
void   trace_enable(bool on);
bool   trace_enabled(void);
void   trace_set_mask(uint32_t mask);
uint32_t trace_get_mask(void);
void   trace_clear(void);
void   trace_record_event(uint16_t type, uint8_t subsys, uint32_t arg0, uint32_t arg1);
size_t trace_read(struct trace_record *out, size_t max_records);
int    trace_format(char *buf, size_t n);
const char *trace_type_name(uint16_t type);

#endif
