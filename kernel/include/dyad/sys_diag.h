/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Bare-metal kernel diagnostics: lock-order verifier, stack high-water watchdog,
 * hard-ISR IRAM boundary verifier, PSRAM bus contention tracker, unified /dev/events ring. */
#ifndef DYAD_SYS_DIAG_H
#define DYAD_SYS_DIAG_H

#include <dyad/kernel.h>

/* Hardware event source identifiers shared by hwev_emit() and /dev/events */
#define HWEV_SRC_GDMA       1u
#define HWEV_SRC_THERMAL    2u
#define HWEV_SRC_BUTTON     3u
#define HWEV_SRC_USB_MSC    4u
#define HWEV_SRC_SUPERVISOR 5u
#define HWEV_SRC_FAULT      6u
#define HWEV_SRC_ULP        7u

/* Lightweight lock-order / self-deadlock detector (zero heap allocation) */
#define LOCKDEP_MAX_DEPTH 8

void     lockdep_init(void);
void     lockdep_acquire(const char *name, uint8_t rank);
void     lockdep_release(const char *name);
uint32_t lockdep_inversions(void);
uint32_t lockdep_self_deadlocks(void);
uint32_t lockdep_overflows(void);
uint32_t lockdep_bad_releases(void);
const char *lockdep_last_pair(void);

/* Stack canary painting & high-water mark scanner */
#define STACK_CANARY_WORD 0xdeadbeefu
void   stack_paint(void *base, size_t bytes);
size_t stack_hwm_bytes(const void *base, size_t bytes);
bool   stack_canary_ok(const void *base, size_t bytes);

/* Hard-ISR IRAM boundary verifier (linker-derived on target, range-checked on host) */
bool     irq_verify_iram_addr(uintptr_t fn_addr);
uint32_t irq_iram_violations(void);

/* External Quad-PSRAM DMA bus contention tracker (active count + active bytes) */
void     mm_psram_dma_inc(void);
void     mm_psram_dma_dec(void);
void     mm_psram_dma_add_bytes(size_t bytes);
void     mm_psram_dma_sub_bytes(size_t bytes);
uint32_t mm_psram_dma_active(void);
uint32_t mm_psram_dma_bytes(void);

/* Unified monotonic hardware event ring (/dev/events) */
struct sysev_record {
    uint32_t seq;
    uint32_t src_id;
    uint32_t data;
    uint64_t ts_us;
};

void     sysev_init(void);
void     sysev_push(uint32_t src_id, uint32_t data);
bool     sysev_peek(struct sysev_record *out);
void     sysev_pop(void);
bool     sysev_pop_if_seq(uint32_t seq);
int      sysev_read(struct sysev_record *out, int max_out);
uint32_t sysev_dropped(void);
uint32_t sysev_total(void);

/* Per-subscriber filtered event queue (fan-out, overflow policy, gap reporting, counter mode) */
#define SYSEV_OVF_DROP_OLDEST 0u
#define SYSEV_OVF_DROP_NEWEST 1u
#define SYSEV_SUB_COUNTER     BIT(0)

int  sysev_sub_open(uint32_t src_mask, uint8_t ovf_policy, uint8_t flags);
int  sysev_sub_read(int sub_id, struct sysev_record *out, int max_out, uint32_t *gap_out);
int  sysev_sub_counter(int sub_id, uint32_t *count_out, uint64_t *last_ts_out);
int  sysev_sub_close(int sub_id);

/* Combined bare-metal health snapshot (/proc/health) */
int sys_health_format(char *buf, size_t n);

#endif
