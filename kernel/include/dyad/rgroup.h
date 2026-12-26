/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef DYAD_RGROUP_H
#define DYAD_RGROUP_H

#include <dyad/kernel.h>

#define RGROUP_MAX 8

enum rgroup_ctrl {
    RG_CPU = 0,
    RG_CPUSET,
    RG_MEM,
    RG_IO,
    RG_PID,
    RG_DMA,
    RG_ACCEL,
    RG_DEVICE,
    RG_IPC,
    RG_POWER,
    RG_STORAGE,
    RG_FD,
    RG_RT,
    RG_COUNT
};

enum qos_class {
    QOS_BEST_EFFORT = 0,
    QOS_THROUGHPUT,
    QOS_LATENCY,
    QOS_REALTIME,
};

struct dyad_rgroup_limits {
    uint32_t cpu_weight;        /* default 100 */
    uint32_t cpu_quota_us;      /* 0 = unlimited, per 100ms window */
    uint32_t cpuset_mask;       /* bit0 core0, bit1 core1 */
    uint32_t mem_limit_bytes;   /* 0 = unlimited */
    uint32_t io_bps_limit;      /* 0 = unlimited, per 1s window */
    uint32_t pid_max;           /* 0 = unlimited */
    uint32_t dma_max_ch;        /* 0 = unlimited */
    uint32_t accel_mask;        /* allowed accel bits, 0 = all */
    uint32_t dev_mask;          /* allowed device classes, 0 = all */
    uint32_t ipc_max_msgs;      /* 0 = unlimited */
    uint32_t power_budget_mw;   /* 0 = unlimited */
    uint32_t storage_limit;     /* 0 = unlimited */
    uint32_t fd_max;            /* 0 = unlimited */
    uint32_t rt_budget_us;      /* 0 = default */
    uint8_t  cpu_quota_strict;  /* 1 = strict throttle (no fallback), 0 = soft */
};

struct dyad_rgroup_usage {
    uint64_t cpu_us;
    uint64_t cpu_win_start_us;
    uint32_t cpu_win_used_us;
    uint32_t mem_bytes;
    uint64_t io_bytes;
    uint64_t io_win_start_us;
    uint32_t io_win_bytes;
    uint32_t pids;
    uint32_t dma_ch;
    uint32_t fds;
    uint32_t ipc_msgs;
    uint32_t storage_bytes;
    uint32_t throttled_events;
    uint32_t oom_events;
    uint64_t psi_cpu_us;
    uint64_t psi_mm_us;
    uint64_t psi_io_us;
};

struct dyad_qos_policy {
    enum qos_class cls;
    uint32_t cpu_min_pct;
    uint32_t mem_reserve_bytes;
    uint32_t max_latency_us;
    uint32_t min_throughput_bps;
    uint8_t  dma_prio;
    uint8_t  ipc_prio;
    uint8_t  io_prio;
    uint8_t  degrade_level;
};

void rgroup_init(void);
int  rgroup_create(const char *name);
int  rgroup_set_parent(int id, int parent_id);
int  rgroup_destroy(int id);
int  rgroup_find(const char *name);
int  rgroup_set_limits(int id, const struct dyad_rgroup_limits *lim);
int  rgroup_get_limits(int id, struct dyad_rgroup_limits *lim);
int  rgroup_get_usage(int id, struct dyad_rgroup_usage *usg);
int  rgroup_attach_pid(int id, int pid);
int  rgroup_of_pid(int pid);

bool rgroup_check_mem(int id, size_t add_bytes);
bool rgroup_reserve_mem(int id, size_t bytes);
bool rgroup_move_mem(int from, int to, size_t bytes);
void rgroup_charge_mem(int id, ssize_t delta);
bool rgroup_check_pid(int id);
bool rgroup_reserve_pid(int id);
void rgroup_charge_pid(int id, int delta);
bool rgroup_check_fd(int id);
bool rgroup_reserve_fds(int id, unsigned count);
void rgroup_charge_fd(int id, int delta);
bool rgroup_check_io(int id, size_t bytes);
bool rgroup_check_dma(int id, uint32_t add_ch);
void rgroup_charge_dma(int id, int delta);
bool rgroup_check_accel(int id, uint32_t accel_id);
bool rgroup_check_device(int id, uint32_t dev_class);
bool rgroup_check_ipc(int id, uint32_t add_msgs);
void rgroup_charge_ipc(int id, int delta);
bool rgroup_check_storage(int id, size_t add_bytes);
void rgroup_charge_storage(int id, ssize_t delta);
uint32_t rgroup_cpuset(int id);
uint32_t rgroup_cpu_weight(int id);
uint32_t rgroup_power_budget_mw(int id);
uint32_t rgroup_rt_budget_us(int id);
void rgroup_charge_cpu(int id, uint32_t us);
bool rgroup_cpu_throttled(int id);
bool rgroup_cpu_quota_strict(int id);
void rgroup_record_stall(int id, enum rgroup_ctrl ctrl, uint32_t us);
int  rgroup_format(char *buf, size_t n);

void qos_init(void);
int  qos_set_policy(int pid, const struct dyad_qos_policy *pol);
int  qos_get_policy(int pid, struct dyad_qos_policy *pol);
void qos_update_overload(uint8_t cpu_load_pct, uint8_t mem_pressure_pct);
uint8_t qos_get_degrade_level(void);
int  qos_format(char *buf, size_t n);

#endif
