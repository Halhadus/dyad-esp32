/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * dyad userspace ABI: system call numbers.
 *
 * Xtensa LX7 syscall calling convention:
 *   a2 = syscall number
 *   a6, a3, a4, a5, a8, a9 = arguments 1..6
 *   `syscall` instruction
 *   a2 = return value (>= 0 success, negative = -errno)
 */
#ifndef DYAD_UAPI_SYSCALL_NR_H
#define DYAD_UAPI_SYSCALL_NR_H

/* --- process / thread ------------------------------------------------- */
#define SYS_exit              0
#define SYS_spawn             1
#define SYS_waitpid           2
#define SYS_getpid            3
#define SYS_kill              4
#define SYS_yield             5
#define SYS_nanosleep         6
#define SYS_thread_create     7
#define SYS_thread_exit       8
#define SYS_thread_join       9
#define SYS_gettid           10
#define SYS_sched_setaffinity 11
#define SYS_sched_setprio    12
#define SYS_getppid          13
#define SYS_sched_setpolicy  14
#define SYS_setpgid          15
#define SYS_setsid           16

/* --- time ----------------------------------------------------------- */
#define SYS_clock_gettime    20
#define SYS_clock_settime    21

/* --- memory --------------------------------------------------------- */
#define SYS_mmap             30
#define SYS_munmap           31
#define SYS_brk              32
#define SYS_meminfo          33
/* 34..37 reserved */
#define SYS_cache_sync       38

/* --- synchronisation ------------------------------------------------ */
#define SYS_futex            40
#define SYS_kobj_create      41
#define SYS_kobj_destroy     42
#define SYS_kobj_wait        43
#define SYS_kobj_signal      44

/* --- files / devices ------------------------------------------------ */
#define SYS_open             50
#define SYS_close            51
#define SYS_read             52
#define SYS_write            53
#define SYS_lseek            54
#define SYS_ioctl            55
#define SYS_fstat            56
#define SYS_stat             57
#define SYS_unlink           58
#define SYS_mkdir            59
#define SYS_rmdir            60
#define SYS_rename           61
#define SYS_getdents         62
#define SYS_fsync            63
#define SYS_dup              64
#define SYS_dup2             65
#define SYS_pipe             66
#define SYS_poll             67
#define SYS_chdir            68
#define SYS_getcwd           69
#define SYS_ftruncate        70
#define SYS_statfs           71
#define SYS_flock            72
#define SYS_mkfifo           73

/* --- system --------------------------------------------------------- */
#define SYS_sysinfo          80
#define SYS_reboot           81
#define SYS_power_ctl        82
#define SYS_klog             83
#define SYS_getrandom        84
/* 85 reserved */
#define SYS_uio_wait         86
#define SYS_klog_ctl         87

/* --- memory regions & local checkpoint/restore ---------------------- */
#define SYS_region_create    96
#define SYS_region_read      97
#define SYS_region_write     98
#define SYS_region_destroy   99
#define SYS_region_info      100
#define SYS_checkpoint_save  101
#define SYS_checkpoint_rest  102
/* 103 reserved */

/* --- local IPC ------------------------------------------------------ */
#define SYS_mq_open          104
#define SYS_mq_send          105
#define SYS_mq_recv          106
#define SYS_mq_close         107
#define SYS_shm_open         108
#define SYS_shm_attach       109

#define SYS__COUNT           112

#endif
