/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef DYAD_PROFILER_H
#define DYAD_PROFILER_H

#include <dyad/kernel.h>

enum prof_hist_id {
    PROF_IRQ = 0,
    PROF_SCHED,
    PROF_WQ,
    PROF_DMA,
    PROF_ACCEL,
    PROF_LOCK,
    PROF_HIST_COUNT
};

void prof_init(void);
void prof_hist_record(enum prof_hist_id id, uint32_t us);
void prof_sample_pc(uint32_t pc, uint32_t cycles);
void prof_ftrace(uint32_t tag, uint32_t arg);
void prof_bw_record(bool is_psram, uint32_t bytes);
void prof_ctx_sw_record(uint32_t cycles);
void prof_pid_record(int pid, uint32_t us);
void prof_release_pid(int pid);
int  prof_format(char *buf, size_t n);
extern void (*g_prof_pc_hook)(uint32_t pc, uint32_t pid, uint32_t dt_us);

#endif
