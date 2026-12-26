/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef DYAD_LOG_H
#define DYAD_LOG_H

#include <dyad/kernel.h>

enum dyad_log_subsys {
    LOG_SUB_CORE = 0,
    LOG_SUB_BOOT,
    LOG_SUB_SCHED,
    LOG_SUB_MM,
    LOG_SUB_IRQ,
    LOG_SUB_GDMA,
    LOG_SUB_PM,
    LOG_SUB_THERMAL,
    LOG_SUB_TIMER,
    LOG_SUB_VFS,
    LOG_SUB_BLK,
    LOG_SUB_SPI,
    LOG_SUB_UART,
    LOG_SUB_I2C,
    LOG_SUB_I2S,
    LOG_SUB_LCD,
    LOG_SUB_ADC,
    LOG_SUB_PWM,
    LOG_SUB_PCNT,
    LOG_SUB_RMT,
    LOG_SUB_SDMMC,
    LOG_SUB_TWAI,
    LOG_SUB_USB,
    LOG_SUB_CRYPTO,
    LOG_SUB_ULP,
    LOG_SUB_RADIO,
    LOG_SUB_IPC,
    LOG_SUB_SEC,
    LOG_SUB_ACCEL,
    LOG_SUB_DEV,
    LOG_SUB_RGROUP,
    LOG_SUB_AUDIT,
    LOG_SUB_COUNT
};

enum dyad_log_mode {
    LOG_MODE_QUIET   = 0,  /* ERR and above */
    LOG_MODE_NORMAL  = 1,  /* INFO and above */
    LOG_MODE_VERBOSE = 2,  /* NOTICE/INFO/DEBUG, all subsystems */
    LOG_MODE_DEBUG   = 3,  /* DEBUG and above + subsystem prefix */
    LOG_MODE_TRACE   = 4,  /* TRACE and above + full verbose metadata */
};

struct dyad_log_stats {
    uint32_t total_logged;
    uint32_t dropped;
    uint32_t ring_bytes;
    uint32_t ring_cap;
    uint32_t level_counts[10];
    uint32_t subsys_mask;
    int      level;
    int      mode;
};

void   klog_set_mode(int mode);
int    klog_get_mode(void);
void   klog_set_subsys_mask(uint32_t mask);
uint32_t klog_get_subsys_mask(void);
int    klog_subsys_from_tag(const char *tag);
const char *klog_subsys_name(int id);
void   klog_set_subsys_enabled(const char *name, bool enabled);
void   klog_set_console(bool uart0_en, bool usb_en);
void   klog_get_console(bool *uart0_en, bool *usb_en);
void   klog_clear(void);
void   klog_get_stats(struct dyad_log_stats *out);
int    klog_format_stats(char *buf, size_t n);
size_t klog_rtc_tail_read(char *buf, size_t n);
void   klog_rtc_tail_clear(void);

#endif
