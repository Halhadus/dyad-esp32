/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef DYAD_CONFIG_H
#define DYAD_CONFIG_H

#define DYAD_NAME                "dyad"
#define DYAD_VERSION             "1.0.001"

/* Logging defaults: 0=EMERG .. 6=INFO, 7=DEBUG, 8=TRACE, -1=OFF */
#ifndef DYAD_LOG_LEVEL
#define DYAD_LOG_LEVEL           6
#endif
#define CONFIG_LOG_LEVEL         DYAD_LOG_LEVEL
#ifndef CONFIG_LOG_MODE
#define CONFIG_LOG_MODE          1   /* 0=quiet 1=normal 2=verbose 3=debug 4=trace */
#endif
#ifndef CONFIG_LOG_SUBSYS_MASK
#define CONFIG_LOG_SUBSYS_MASK   0xffffffffu
#endif
#ifndef CONFIG_LOG_RING_SIZE
#define CONFIG_LOG_RING_SIZE     4096u
#endif
#ifndef CONFIG_TRACE_RING_SIZE
#define CONFIG_TRACE_RING_SIZE   64u
#endif
#ifndef CONFIG_LOG_RTC_TAIL
#define CONFIG_LOG_RTC_TAIL      512u
#endif

#ifndef CONFIG_ALLOW_UNSIGNED_APPS
#define CONFIG_ALLOW_UNSIGNED_APPS 0
#endif

#define CONFIG_CPU_FREQ_MAX_MHZ  240
#define CONFIG_CPU_FREQ_MIN_MHZ  40
#define CONFIG_XTAL_FREQ_MHZ     40
#define CONFIG_XTAL_FREQ_HZ      40000000u
#define CONFIG_APB_FREQ_HZ       80000000u
#define CONFIG_TICK_HZ           1000u
#define CONFIG_SCHED_SLICE_TICKS 5u
#define CONFIG_MAX_CORES         2

#define CONFIG_FLASH_SIZE        (4u * 1024u * 1024u)
#ifndef CONFIG_PSRAM_SIZE
#define CONFIG_PSRAM_SIZE        (2u * 1024u * 1024u)
#endif

#define CONFIG_STAGE0_ADDR       0x000000u
#define CONFIG_STAGE0_MAX_SIZE   0x00f000u
#define CONFIG_PART_TABLE_ADDR   0x00f000u
#define CONFIG_KERNEL_ADDR       0x010000u
#define CONFIG_KERNEL_SIZE       0x0c0000u
#define CONFIG_FS_ADDR           0x0d0000u
#define CONFIG_FS_SIZE           0x330000u

#define CONFIG_STACK_DEFAULT     8192u
#define CONFIG_PROC_STACK_DEF    10240u
#ifndef CONFIG_PROC_MEM_QUOTA
#define CONFIG_PROC_MEM_QUOTA    CONFIG_PSRAM_SIZE
#endif
#define CONFIG_MAX_PROCS         16
#define CONFIG_MAX_THREADS       48
#define CONFIG_MAX_FDS           32
#define CONFIG_MAX_KOBJS         64
#define CONFIG_MAX_DEVS          96
#define CONFIG_MAX_MOUNTS        8

/* Default pin assignments (SPI2/SPI3 are general-purpose user buses) */
#define CONFIG_PIN_SPI2_SCLK     12
#define CONFIG_PIN_SPI2_MOSI     11
#define CONFIG_PIN_SPI2_MISO     13
#define CONFIG_PIN_SPI2_CS       10

#define CONFIG_PIN_SPI3_SCLK     4
#define CONFIG_PIN_SPI3_MOSI     5
#define CONFIG_PIN_SPI3_MISO     6
#define CONFIG_PIN_SPI3_CS       7

#define CONFIG_PIN_LED_RGB       21
#define CONFIG_PIN_USB_DM        19
#define CONFIG_PIN_USB_DP        20
#define CONFIG_PIN_UART0_TX      43
#define CONFIG_PIN_UART0_RX      44

#ifndef CONFIG_QUAD_PSRAM
#define CONFIG_QUAD_PSRAM (!CONFIG_OCTAL_PSRAM)
#endif

#ifndef CONFIG_OCTAL_PSRAM
#define CONFIG_OCTAL_PSRAM 0
#endif
#ifndef CONFIG_PSRAM_FREQ_MHZ
#define CONFIG_PSRAM_FREQ_MHZ (CONFIG_OCTAL_PSRAM ? 40 : 80)
#endif

#ifndef CONFIG_VERIFIED_GDMA
#define CONFIG_VERIFIED_GDMA 1
#endif
#ifndef CONFIG_VERIFIED_RNG_ENTROPY
#define CONFIG_VERIFIED_RNG_ENTROPY 1
#endif

#ifndef CONFIG_XIP_SELFTEST
#define CONFIG_XIP_SELFTEST 0
#endif

#ifndef CONFIG_WORLD1
#define CONFIG_WORLD1 0
#endif

#ifndef CONFIG_PMS_KERNEL_TEXT
#define CONFIG_PMS_KERNEL_TEXT 0
#endif

#ifndef CONFIG_ENABLE_RWDT
#define CONFIG_ENABLE_RWDT 0
#endif

#ifndef CONFIG_WDT_TIMEOUT_MS
#define CONFIG_WDT_TIMEOUT_MS 10000u
#endif

#ifndef CONFIG_USB_LOG_MIRROR
#define CONFIG_USB_LOG_MIRROR 1
#endif

#ifndef CONFIG_LAZY_COPROC
#define CONFIG_LAZY_COPROC 1
#endif

#ifndef CONFIG_TICKLESS
#define CONFIG_TICKLESS 1
#endif

#ifndef CONFIG_AUTO_CORE_PARK
#define CONFIG_AUTO_CORE_PARK 1
#endif

#ifndef CONFIG_DEADLOCK_DETECT
#define CONFIG_DEADLOCK_DETECT 1
#endif

#ifndef CONFIG_MM_POISON
#define CONFIG_MM_POISON 0
#endif

#ifndef CONFIG_MM_GUARD
#define CONFIG_MM_GUARD 1
#endif

#ifndef CONFIG_ZPOOL_MAX_BYTES
#define CONFIG_ZPOOL_MAX_BYTES (64u * 1024u)
#endif

#ifndef CONFIG_BUFCACHE_BLOCKS
#define CONFIG_BUFCACHE_BLOCKS 16
#endif

#ifndef CONFIG_BUFCACHE_BLOCK_SZ
#define CONFIG_BUFCACHE_BLOCK_SZ 512u
#endif

#define CONFIG_TEMP_TRIP_WARN    700   /* 70.0 C */
#define CONFIG_TEMP_TRIP_THROT   850   /* 85.0 C */
#define CONFIG_TEMP_TRIP_CRIT    1000  /* 100.0 C */

#endif
