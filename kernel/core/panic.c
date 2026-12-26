/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <dyad/kernel.h>
#include <dyad/sync.h>
#include <dyad/time.h>
#include "../arch/xtensa/regs.h"

extern void software_reset(void);
extern int rtc_get_reset_reason(int cpu_no);
extern int uart0_write_polled(const char *s, size_t n);
extern void uart0_tx_flush(void);
extern int usb_cdc_write_polled(const char *s, size_t n);

#define CRASH_MAGIC 0x44594344u
#define CRASH_VER   1u

struct crash_dump {
    uint32_t magic;
    uint32_t version;
    uint32_t reset_reason;
    uint32_t uptime_ms;
    uint32_t core;
    uint32_t epc1;
    uint32_t exccause;
    uint32_t excvaddr;
    uint32_t ps;
    uint32_t sp;
    uint32_t log_len;
    char msg[128];
    char log_tail[256];
    uint32_t crc32;
};

static struct crash_dump rtc_crash RTC_NOINIT_ATTR;
static struct crash_dump last_crash;
static bool has_last_crash = false;
static uint32_t trap_epc[CONFIG_MAX_CORES], trap_cause[CONFIG_MAX_CORES];
static uint32_t trap_vaddr[CONFIG_MAX_CORES], trap_ps[CONFIG_MAX_CORES], trap_sp[CONFIG_MAX_CORES];
static volatile uint32_t panic_owner = 0;

static uint64_t systimer_now_us_lockless(void)
{
    REG_WRITE(SYSTIMER_UNIT0_OP_REG, BIT(30));
    memw();
    for (unsigned r = 0; r < 10000; r++)
        if (REG_READ(SYSTIMER_UNIT0_OP_REG) & BIT(29)) break;
    uint32_t hi = REG_READ(SYSTIMER_UNIT0_VAL_HI);
    uint32_t lo = REG_READ(SYSTIMER_UNIT0_VAL_LO);
    return ((((uint64_t)(hi & 0xfffffu) << 32) | lo) / 16u);
}

void panic_puts(const char *s, size_t n)
{
    if (!s || !n) return;
    uart0_write_polled(s, n);
#if CONFIG_USB_LOG_MIRROR
    usb_cdc_write_polled(s, n);
#endif
}

void crash_dump_init(void)
{
    uint32_t crc = crc32_ieee(0, &rtc_crash, offsetof(struct crash_dump, crc32));
    if (rtc_crash.magic == CRASH_MAGIC && rtc_crash.version == CRASH_VER &&
        rtc_crash.crc32 == crc && rtc_crash.log_len <= sizeof(rtc_crash.log_tail)) {
        last_crash = rtc_crash;
        last_crash.msg[sizeof(last_crash.msg) - 1] = '\0';
        has_last_crash = true;
    } else {
        has_last_crash = false;
    }
}

bool crash_dump_present(void)
{
    return has_last_crash;
}

void crash_record_trap(uint32_t epc, uint32_t cause, uint32_t vaddr, uint32_t ps, uint32_t sp)
{
    int c = cpu_id();
    if (c < 0 || c >= CONFIG_MAX_CORES) c = 0;
    trap_epc[c] = epc;
    trap_cause[c] = cause;
    trap_vaddr[c] = vaddr;
    trap_ps[c] = ps;
    trap_sp[c] = sp;
}

int crash_dump_format(char *buf, size_t n)
{
    if (!buf || !n) return -EINVAL;
    if (!has_last_crash)
        return snprintf(buf, n, "no crash dump\n");
    int off = snprintf(buf, n,
        "reset=%u uptime=%ums core=%u\n"
        "epc1=0x%08x cause=%u vaddr=0x%08x ps=0x%08x sp=0x%08x\n"
        "msg: %s\n",
        (unsigned)last_crash.reset_reason, (unsigned)last_crash.uptime_ms, (unsigned)last_crash.core,
        (unsigned)last_crash.epc1, (unsigned)last_crash.exccause, (unsigned)last_crash.excvaddr,
        (unsigned)last_crash.ps, (unsigned)last_crash.sp, last_crash.msg);
    if (off < 0) return off;
    if ((size_t)off < n - 1 && last_crash.log_len) {
        size_t take = MIN((size_t)last_crash.log_len, n - 1 - (size_t)off);
        memcpy(buf + off, last_crash.log_tail, take);
        off += (int)take;
        buf[off] = '\0';
    }
    return off;
}

void crash_dump_clear(void)
{
    memset(&rtc_crash, 0, sizeof(rtc_crash));
    memset(&last_crash, 0, sizeof(last_crash));
    has_last_crash = false;
}

void dyad_reset(void)
{
    uart0_tx_flush();
    software_reset();
}

void dyad_reboot_system(void)
{
    dyad_reset();
}

bool panic_active(void)
{
    return panic_owner != 0u;
}

__noreturn void panic(const char *fmt, ...)
{
    arch_irq_save();
    int c = cpu_id();
    if (c < 0 || c >= CONFIG_MAX_CORES) c = 0;
    if (arch_cas32(&panic_owner, 0u, (uint32_t)(c + 1)) != 0u) {
        for (;;) { __asm__ volatile("waiti 15"); }
    }
    memw();
    if (c == 0)
        REG_SET_BIT(SYSTEM_CORE_1_CONTROL_0_REG, BIT(0)); /* stall CPU1 only from CPU0 */
    else
        REG_WRITE(SYSTEM_CPU_INTR_FROM_CPU_0_REG, 1); /* notify CPU0 to halt */

    char buf[128];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n < 0) n = 0;
    if (n >= (int)sizeof(buf)) n = (int)sizeof(buf) - 1;
    buf[n] = '\0';

    memset(&rtc_crash, 0, sizeof(rtc_crash));
    rtc_crash.magic = CRASH_MAGIC;
    rtc_crash.version = CRASH_VER;
    rtc_crash.reset_reason = (uint32_t)rtc_get_reset_reason(c);
    uint64_t now_us = systimer_now_us_lockless();
    rtc_crash.uptime_ms = (uint32_t)(now_us / 1000u);
    rtc_crash.core = (uint32_t)c;
    rtc_crash.epc1 = trap_epc[c];
    rtc_crash.exccause = trap_cause[c];
    rtc_crash.excvaddr = trap_vaddr[c];
    rtc_crash.ps = trap_ps[c];
    rtc_crash.sp = trap_sp[c];
    strlcpy(rtc_crash.msg, buf, sizeof(rtc_crash.msg));
    rtc_crash.log_len = (uint32_t)klog_snapshot_tail(rtc_crash.log_tail, sizeof(rtc_crash.log_tail));
    rtc_crash.crc32 = crc32_ieee(0, &rtc_crash, offsetof(struct crash_dump, crc32));
    memw();

    char hdr[224];
    int hn = snprintf(hdr, sizeof(hdr),
        "\n[%u.%03u][c%d][M][panic] %s (epc=0x%08x cause=%u vaddr=0x%08x ps=0x%08x sp=0x%08x rst=%u)\n",
        (unsigned)(rtc_crash.uptime_ms / 1000u), (unsigned)(rtc_crash.uptime_ms % 1000u),
        c, buf,
        (unsigned)rtc_crash.epc1, (unsigned)rtc_crash.exccause,
        (unsigned)rtc_crash.excvaddr, (unsigned)rtc_crash.ps,
        (unsigned)rtc_crash.sp, (unsigned)rtc_crash.reset_reason);
    if (hn > 0) {
        size_t hlen = MIN((size_t)hn, sizeof(hdr) - 1u);
        panic_puts(hdr, hlen);
    }
    uart0_tx_flush();
    uint64_t end_us = systimer_now_us_lockless() + 250000u;
    while (systimer_now_us_lockless() < end_us) { }
    dyad_reset();
    for (;;) { __asm__ volatile("waiti 15"); }
}
