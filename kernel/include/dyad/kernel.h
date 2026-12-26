/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * dyad kernel: common definitions used by every kernel source file.
 * Freestanding C11 kernel targeting standalone dual-core ESP32-S3 SMP.
 */
#ifndef DYAD_KERNEL_H
#define DYAD_KERNEL_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <stdarg.h>
#include <uapi/dyad/types.h>
#include <dyad/config.h>
#include <dyad/errno.h>

#ifdef HOST_TEST
#include <sys/types.h>
#else
typedef int32_t  ssize_t;
typedef int64_t  off_t;
#endif
typedef int64_t  ktime_t;      /* microseconds, monotonic */
typedef uint32_t paddr_t;

/* ------------------------------------------------------------ compiler */
#define __unused         __attribute__((unused))
#define __used           __attribute__((used))
#define __packed         __attribute__((packed))
#define __aligned(x)     __attribute__((aligned(x)))
#define __noreturn       __attribute__((noreturn))
#define __weak           __attribute__((weak))
#define __section(s)     __attribute__((section(s)))
#ifndef __always_inline
#define __always_inline  inline __attribute__((always_inline))
#endif
#define __noinline       __attribute__((noinline))
#define likely(x)        __builtin_expect(!!(x), 1)
#define unlikely(x)      __builtin_expect(!!(x), 0)

#define IRAM_ATTR        __attribute__((section(".iram1.text"), noinline))
#ifdef __xtensa__
#define XIP_TEXT         __attribute__((section(".xip.text"), noinline))
#else
#define XIP_TEXT
#endif
#define DRAM_ATTR        __attribute__((section(".dram1.data")))
#define RTC_DATA_ATTR    __attribute__((section(".rtc.data")))
#define RTC_NOINIT_ATTR  __attribute__((section(".rtc_noinit")))
#define NOINIT_ATTR      __attribute__((section(".noinit")))
#define DMA_ATTR         __attribute__((aligned(4))) DRAM_ATTR

#define ARRAY_SIZE(a)    (sizeof(a) / sizeof((a)[0]))
#define ALIGN_UP(x, a)   (((x) + ((a) - 1)) & ~((__typeof__(x))(a) - 1))
#define ALIGN_DOWN(x, a) ((x) & ~((__typeof__(x))(a) - 1))
#define MIN(a, b)        ((a) < (b) ? (a) : (b))
#define MAX(a, b)        ((a) > (b) ? (a) : (b))
#define BIT(n)           (1u << (n))
#define container_of(p, T, m) ((T *)((char *)(p) - offsetof(T, m)))
#define STATIC_ASSERT(c, m) _Static_assert(c, m)
#define barrier()        __asm__ volatile("" ::: "memory")
#ifdef __xtensa__
#define memw()           __asm__ volatile("memw" ::: "memory")
#else
#define memw()           __sync_synchronize()
#endif

/* ------------------------------------------------------------- logging */
#define LOG_OFF    (-1)
#define LOG_EMERG  0
#define LOG_ALERT  1
#define LOG_CRIT   2
#define LOG_ERR    3
#define LOG_WARN   4
#define LOG_NOTICE 5
#define LOG_INFO   6
#define LOG_DEBUG  7
#define LOG_TRACE  8

int  printk(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
int  klog(int level, const char *tag, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
int  vklog(int level, const char *tag, const char *fmt, va_list ap);
void klog_set_level(int level);
int  klog_get_level(void);
void klog_write_raw(const char *s, size_t n);
size_t klog_read(size_t *cursor, char *buf, size_t n);

#define klog_emerg(tag, ...)  klog(LOG_EMERG,  tag, __VA_ARGS__)
#define klog_alert(tag, ...)  klog(LOG_ALERT,  tag, __VA_ARGS__)
#define klog_crit(tag, ...)   klog(LOG_CRIT,   tag, __VA_ARGS__)
#define klog_err(tag, ...)    klog(LOG_ERR,    tag, __VA_ARGS__)
#define klog_warn(tag, ...)   klog(LOG_WARN,   tag, __VA_ARGS__)
#define klog_notice(tag, ...) klog(LOG_NOTICE, tag, __VA_ARGS__)
#define klog_info(tag, ...)   klog(LOG_INFO,   tag, __VA_ARGS__)
#define klog_debug(tag, ...)  do { if (klog_get_level() >= LOG_DEBUG) klog(LOG_DEBUG, tag, __VA_ARGS__); } while (0)
#define klog_trace(tag, ...)  do { if (klog_get_level() >= LOG_TRACE) klog(LOG_TRACE, tag, __VA_ARGS__); } while (0)

__noreturn void panic(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
#define BUG_ON(c) do { if (unlikely(c)) panic("BUG_ON(%s) at %s:%d", #c, __FILE__, __LINE__); } while (0)
#define WARN_ON(c) ({ bool __w = !!(c); if (unlikely(__w)) klog_warn("warn", "%s at %s:%d", #c, __FILE__, __LINE__); __w; })

/* ------------------------------------------------------------ initcalls */
typedef int (*initcall_t)(void);
#define __define_initcall(fn, lvl) \
    static const initcall_t __initcall_##fn __used __section(".initcall." #lvl) = fn
#define early_initcall(fn)   __define_initcall(fn, 0)
#define core_initcall(fn)    __define_initcall(fn, 1)
#define soc_initcall(fn)     __define_initcall(fn, 2)
#define driver_initcall(fn)  __define_initcall(fn, 3)
#define bus_initcall(fn)     __define_initcall(fn, 4)
#define fs_initcall(fn)      __define_initcall(fn, 5)
#define service_initcall(fn) __define_initcall(fn, 6)
#define late_initcall(fn)    __define_initcall(fn, 7)

/* ------------------------------------------------------------ kernel lib */
void  *memcpy(void *d, const void *s, size_t n);
void  *memmove(void *d, const void *s, size_t n);
void  *memset(void *d, int c, size_t n);
int    memcmp(const void *a, const void *b, size_t n);
size_t strlen(const char *s);
size_t strnlen(const char *s, size_t n);
int    strcmp(const char *a, const char *b);
int    strncmp(const char *a, const char *b, size_t n);
char  *strchr(const char *s, int c);
char  *strrchr(const char *s, int c);
char  *strcpy(char *d, const char *s);
size_t strspn(const char *s, const char *accept);
size_t strcspn(const char *s, const char *reject);
size_t strlcpy(char *d, const char *s, size_t n);
size_t strlcat(char *d, const char *s, size_t n);
char  *strdup_k(const char *s);
long   strtol(const char *s, char **end, int base);
unsigned long strtoul(const char *s, char **end, int base);
int    snprintf(char *b, size_t n, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
int    vsnprintf(char *b, size_t n, const char *fmt, va_list ap);
uint32_t crc32_ieee(uint32_t crc, const void *buf, size_t n);
uint16_t crc16_ccitt(uint16_t crc, const void *buf, size_t n);
void   explicit_bzero(void *p, size_t n);

/* --------------------------------------------------------- CPU identity */
int  cpu_id(void);              /* local core 0 or 1 (PRID) */
unsigned smp_online_count(void);
int  smp_park_ap(void);
void smp_stop_parked_ap(void);
void smp_unpark_ap(void);
bool smp_ap_parked(void);

/* ---------------------------------------------------------- boot info */
struct boot_info {
    uint32_t magic;
    uint32_t kernel_addr;
    uint32_t reset_reason;
    uint32_t stage0_version;
    uint32_t flags;
};
#define BOOTINFO_MAGIC     0x44594131u
#define BOOTF_SECURE_BOOT  BIT(0)
#define BOOTF_FLASH_ENC    BIT(1)
#define BOOTF_SAFE_MODE    BIT(4)
extern struct boot_info g_boot_info;
void boot_info_init(void);
int  autostart_run(const char *path);

void crash_dump_init(void);
bool crash_dump_present(void);
void crash_record_trap(uint32_t epc, uint32_t cause, uint32_t vaddr, uint32_t ps, uint32_t sp);
int  crash_dump_format(char *buf, size_t n);
void crash_dump_clear(void);
size_t klog_snapshot_tail(char *buf, size_t max);
void panic_puts(const char *s, size_t n);

#endif
