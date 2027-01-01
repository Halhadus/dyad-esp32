/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * dyad userspace ABI: shared types, flags and error numbers.
 *
 * Error numbers and open flags intentionally match newlib (the C library that
 * ships with Espressif's xtensa-esp-elf toolchain) so libdyad can pass them
 * through without translation. Struct layouts are fixed-width and packed by
 * natural alignment; they never change once released (append fields only via
 * a new struct + new syscall).
 */
#ifndef DYAD_UAPI_TYPES_H
#define DYAD_UAPI_TYPES_H

#include <stdint.h>
#include <stddef.h>

/* ---------------------------------------------------------------- errno */
#define DYAD_EPERM        1
#define DYAD_ENOENT       2
#define DYAD_ESRCH        3
#define DYAD_EINTR        4
#define DYAD_EIO          5
#define DYAD_ENXIO        6
#define DYAD_E2BIG        7
#define DYAD_ENOEXEC      8
#define DYAD_EBADF        9
#define DYAD_ECHILD      10
#define DYAD_EAGAIN      11
#define DYAD_ENOMEM      12
#define DYAD_EACCES      13
#define DYAD_EFAULT      14
#define DYAD_EBUSY       16
#define DYAD_EEXIST      17
#define DYAD_EXDEV       18
#define DYAD_ENODEV      19
#define DYAD_ENOTDIR     20
#define DYAD_EISDIR      21
#define DYAD_EINVAL      22
#define DYAD_ENFILE      23
#define DYAD_EMFILE      24
#define DYAD_ENOTTY      25
#define DYAD_EFBIG       27
#define DYAD_ENOSPC      28
#define DYAD_ESPIPE      29
#define DYAD_EROFS       30
#define DYAD_EPIPE       32
#define DYAD_ERANGE      34
#define DYAD_ENOMSG      35
#define DYAD_EDEADLK     45
#define DYAD_ENODATA     61
#define DYAD_ETIME       62
#define DYAD_EPROTO      71
#define DYAD_EBADMSG     77
#define DYAD_ENOSYS      88
#define DYAD_ENOTEMPTY   90
#define DYAD_ENAMETOOLONG 91
#define DYAD_EOPNOTSUPP  95
#define DYAD_ECONNRESET 104
#define DYAD_ENOBUFS    105
#define DYAD_ETIMEDOUT  116
#define DYAD_EHOSTUNREACH 118
#define DYAD_EINPROGRESS 119
#define DYAD_EALREADY   120
#define DYAD_EILSEQ     138
#define DYAD_EOVERFLOW  139
#define DYAD_ECANCELED  140

/* ------------------------------------------------------------ open(2) */
#define DYAD_O_RDONLY     0x0000
#define DYAD_O_WRONLY     0x0001
#define DYAD_O_RDWR       0x0002
#define DYAD_O_ACCMODE    0x0003
#define DYAD_O_APPEND     0x0008
#define DYAD_O_CREAT      0x0200
#define DYAD_O_TRUNC      0x0400
#define DYAD_O_EXCL       0x0800
#define DYAD_O_NONBLOCK   0x4000
#define DYAD_O_DIRECTORY  0x200000

#define DYAD_SEEK_SET 0
#define DYAD_SEEK_CUR 1
#define DYAD_SEEK_END 2

/* --------------------------------------------------------------- time */
struct dyad_timespec { int64_t tv_sec; int32_t tv_nsec; int32_t _pad; };
#define DYAD_CLOCK_REALTIME   0
#define DYAD_CLOCK_MONOTONIC  1   /* SYSTIMER based, synchronised across nodes */
#define DYAD_CLOCK_BOOTTIME   7

/* --------------------------------------------------------------- stat */
#define DYAD_S_IFMT   0170000
#define DYAD_S_IFDIR  0040000
#define DYAD_S_IFCHR  0020000
#define DYAD_S_IFREG  0100000
#define DYAD_S_IFIFO  0010000
#define DYAD_S_IFLNK  0120000

struct dyad_stat {
    uint32_t st_mode;
    uint32_t st_ino;
    uint32_t st_dev;      /* (node << 8) | fs id */
    uint32_t st_nlink;
    uint64_t st_size;
    uint32_t st_blksize;
    uint32_t st_blocks;
    int64_t  st_mtime;
};

#define DYAD_NAME_MAX 63
struct dyad_dirent {
    uint32_t d_ino;
    uint16_t d_reclen;    /* sizeof(struct dyad_dirent) */
    uint8_t  d_type;      /* DYAD_DT_* */
    uint8_t  _pad;
    char     d_name[DYAD_NAME_MAX + 1];
};
#define DYAD_DT_UNKNOWN 0
#define DYAD_DT_FIFO    1
#define DYAD_DT_CHR     2
#define DYAD_DT_DIR     4
#define DYAD_DT_REG     8

struct dyad_statfs {
    uint32_t f_bsize;
    uint32_t f_blocks;
    uint32_t f_bfree;
    uint32_t f_files;
    uint32_t f_type;      /* 'L','F','S' = littlefs, 'D'=devfs, 'P'=procfs, 'XIP'=flash XIP */
};

/* --------------------------------------------------------------- poll */
struct dyad_pollfd { int32_t fd; int16_t events; int16_t revents; };
#define DYAD_POLLIN   0x0001
#define DYAD_POLLOUT  0x0004
#define DYAD_POLLERR  0x0008
#define DYAD_POLLHUP  0x0010

/* --------------------------------------------------------------- mmap */
#define DYAD_PROT_READ   0x1
#define DYAD_PROT_WRITE  0x2
#define DYAD_PROT_EXEC   0x4

#define DYAD_MAP_PRIVATE    0x0002
#define DYAD_MAP_ANON       0x0020
/* placement flags */
#define DYAD_MAP_NODE_LOCAL 0x0100
#define DYAD_MAP_INTERNAL   0x0400   /* internal SRAM (fast, DMA capable)    */
#define DYAD_MAP_DMA        0x0800   /* DMA capable, 4-byte aligned          */
#define DYAD_MAP_PSRAM      0x1000   /* external RAM; fail if unavailable    */
#define DYAD_MAP_PINNED     0x2000   /* pinned for DMA / non-relocatable     */
/* Explicit process-owned memory region handles */
#define DYAD_REGION_INTERNAL 0x01u
#define DYAD_REGION_DMA      0x02u
#define DYAD_REGION_PSRAM    0x04u
#define DYAD_REGION_LOCAL    0u
struct dyad_region_info { uint32_t size, placement, internal_bytes, psram_bytes; };

#define DYAD_MAP_FAILED     ((void *)-1)

/* cache_sync flags */
#define DYAD_CACHE_WB_D      0x1
#define DYAD_CACHE_INV_I     0x2
#define DYAD_CACHE_INV_D     0x4

/* --------------------------------------------------------- kernel objects */
#define DYAD_KOBJ_MUTEX     1
#define DYAD_KOBJ_SEM       2
#define DYAD_KOBJ_EVENT     3   /* 32 event bits                               */
#define DYAD_KOBJ_BARRIER   4   /* init = participant count                    */
#define DYAD_KOBJ_F_LOCAL   0x0

/* futex ops */
#define DYAD_FUTEX_WAIT 0
#define DYAD_FUTEX_WAKE 1

/* ---------------------------------------------------------------- spawn */
struct dyad_spawn_attr {
    uint8_t  policy;        /* sched_policy (0 = RR)                          */
    uint8_t  prio;          /* 0 = default                                    */
    uint16_t flags;         /* DYAD_SPAWN_*                                   */
    uint32_t stack_size;    /* main thread stack, 0 = default                 */
    int32_t  stdin_fd, stdout_fd, stderr_fd; /* -1 = inherit                  */
};
#define DYAD_SPAWN_DETACH       0x0001
#define DYAD_SPAWN_PROTECTED    0x0008
#define DYAD_CHECKPOINT_MAX 1024u
#define DYAD_WAIT_NOHANG 1

struct dyad_thread_attr {
    uint32_t stack_size;    /* 0 = default 8 KiB                              */
    void    *stack;         /* NULL = kernel allocates                        */
    uint32_t cpumask;       /* bit0 core0, bit1 core1, 0 = any                */
    uint8_t  prio;          /* 0 = inherit                                    */
    uint8_t  flags;         /* DYAD_THREAD_*                                  */
    uint16_t _pad;
};
#define DYAD_THREAD_DETACHED       0x01
#define DYAD_THREAD_STACK_INTERNAL 0x02

#define DYAD_PRIO_MIN      1
#define DYAD_PRIO_DEFAULT 16
#define DYAD_PRIO_MAX     30   /* 31 reserved for kernel */

/* ------------------------------------------------------------- info */
struct dyad_meminfo {
    uint32_t internal_total, internal_free;
    uint32_t psram_total, psram_free;
    uint32_t dma_free, iram_free;
    uint32_t zpool_raw, zpool_comp;
    uint8_t  pressure_pct;
    uint8_t  octal_psram;
    uint16_t _pad;
};

struct dyad_sysinfo {
    char     kernel[16];    /* "dyad" */
    char     version[16];   /* "1.0.001" */
    char     build[32];     /* build info */
    uint8_t  cpus;          /* 2 */
    uint8_t  secure;        /* bit0 secure boot, bit1 flash enc */
    uint16_t nprocs;
    uint16_t cpu_mhz;
    int16_t  temp_c10;
    uint8_t  load_pct[2];
    uint8_t  cstate;
    uint8_t  _pad;
    uint32_t uptime_ms;
};

/* reboot */
#define DYAD_REBOOT_RESTART   0
#define DYAD_REBOOT_RECOVERY  1   /* stage0 USB recovery mode */
#define DYAD_REBOOT_POWEROFF  2   /* deep sleep */

/* power_ctl ops */
#define DYAD_PWR_SET_GOVERNOR  1
#define DYAD_PWR_SET_MAX_MHZ   2
#define DYAD_PWR_SET_MIN_MHZ   3
#define DYAD_PWR_ALLOW_CSTATE  4
#define DYAD_PWR_BOOST_MS      5
#define DYAD_PWR_SET_BUDGET_MW 6
#define DYAD_GOV_PERFORMANCE   0
#define DYAD_GOV_ONDEMAND      1
#define DYAD_GOV_POWERSAVE     2
#define DYAD_GOV_CONSERVATIVE  3
#define DYAD_GOV_LOADUTIL     4
#define DYAD_GOV_USERSPACE     5

/* klog levels */
#define DYAD_LOG_OFF   (-1)
#define DYAD_LOG_ERR   3
#define DYAD_LOG_WARN  4
#define DYAD_LOG_INFO  6
#define DYAD_LOG_DEBUG 7
#define DYAD_LOG_TRACE 8

#endif
