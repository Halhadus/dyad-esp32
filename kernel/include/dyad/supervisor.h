/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef DYAD_SUPERVISOR_H
#define DYAD_SUPERVISOR_H

#include <dyad/kernel.h>

enum sup_restart_pol {
    SUP_RESTART_NEVER = 0,
    SUP_RESTART_ON_FAIL = 1,
    SUP_RESTART_ALWAYS = 2,
};

enum fi_kind {
    FI_NONE = 0,
    FI_OOM,
    FI_DMA_TIMEOUT,
    FI_IO_ERR,
    FI_SUSPEND_FAIL,
    FI_USB_DISCONNECT,
    FI_POWER_LOSS,
    FI_IRQ_STORM,
    FI_COUNT
};

struct hib_fd_desc {
    int16_t  fd;
    uint16_t flags;
    uint32_t pos;
    char     path[24];
};

struct hib_snapshot {
    uint32_t magic;
    uint32_t version;
    uint32_t pid;
    uint32_t pc;
    uint32_t sp;
    uint32_t a0;
    uint32_t a1;
    uint32_t ps;
    uint32_t mem_size;
    uint32_t flags;
    char     exec_path[32];
    struct hib_fd_desc fds[4];
    uint32_t crc32;
};

void sup_init(void);
int  sup_register(const char *name, enum sup_restart_pol pol, uint8_t max_restarts);
int  sup_set_exec_path(int sid, const char *path);
int  sup_set_dep(int sid, int dep_sid);
int  sup_bind_pid(int sid, int pid);
int  sup_mark_ready(int sid);
int  sup_report_exit(int sid, int status);
void sup_report_pid_exit(int pid, int status);
bool sup_should_restart(int sid);
int  sup_poll_restarts(void);
int  sup_get_restarts(int sid);
uint32_t sup_get_backoff_ms(int sid);
int  sup_save_config(const char *path);
int  sup_load_config(const char *path);

/* Fault injection framework (fast DRAM active mask for IRAM safety) */
extern volatile uint32_t g_fi_active_mask;
void fi_set(enum fi_kind kind, uint32_t trigger_after, uint32_t count);
bool fi_should_fail(enum fi_kind kind);
void fi_reset(void);
int  fi_run_campaign(uint32_t *passed_out, uint32_t *total_out);

/* Application hibernation descriptor in RTC slow retention memory (.rtc_noinit) + flash persistence */
int  hib_save_state(const struct hib_snapshot *snap);
int  hib_load_state(struct hib_snapshot *out);
int  hib_save_flash(const char *path);
int  hib_load_flash(const char *path, struct hib_snapshot *out);
int  hib_recover_boot(void);
void hib_clear(void);

/* System recovery event log */
void recov_record(uint32_t code, int status);
uint32_t recov_count(void);

#endif
