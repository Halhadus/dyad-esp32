# System Calls

Dyad uses the Xtensa LX7 `syscall` instruction with the following register convention:

- `a2`: syscall number (on return: `>= 0` on success, negative `-errno` on failure)
- `a6, a3, a4, a5, a8, a9`: arguments 1 through 6

Definitions live in `include/uapi/dyad/syscall_nr.h`.

## Process & Thread Management

| Nr | Name | Purpose |
|----|------|---------|
| 0 | `SYS_exit` | Terminate current process |
| 1 | `SYS_spawn` | Launch an ELF32 binary from VFS |
| 2 | `SYS_waitpid` | Wait for a child process exit status |
| 3 | `SYS_getpid` | Get current process ID |
| 4 | `SYS_kill` | Send termination signal to a process |
| 5 | `SYS_yield` | Yield CPU voluntarily |
| 6 | `SYS_nanosleep` | Sleep for a duration |
| 7 | `SYS_thread_create` | Spawn a userspace thread |
| 8 | `SYS_thread_exit` | Terminate current thread |
| 9 | `SYS_thread_join` | Join a thread |
| 10 | `SYS_gettid` | Get current thread ID |
| 11 | `SYS_sched_setaffinity` | Pin thread to Core 0 / Core 1 mask |
| 12 | `SYS_sched_setprio` | Update thread scheduling priority |
| 13 | `SYS_getppid` | Get parent process ID |
| 14 | `SYS_sched_setpolicy` | Select scheduling policy class |
| 15 | `SYS_setpgid` | Set process group ID |
| 16 | `SYS_setsid` | Create a new session |

## Time & Memory

| Nr | Name | Purpose |
|----|------|---------|
| 20 | `SYS_clock_gettime` | Read monotonic or realtime clock |
| 21 | `SYS_clock_settime` | Set realtime clock |
| 30 | `SYS_mmap` | Allocate userspace memory mapping |
| 31 | `SYS_munmap` | Release memory mapping |
| 32 | `SYS_brk` | Adjust process heap break |
| 33 | `SYS_meminfo` | Query heap/PSRAM memory stats |
| 38 | `SYS_cache_sync` | Synchronize instruction/data caches |

## Synchronization & Kernel Objects

| Nr | Name | Purpose |
|----|------|---------|
| 40 | `SYS_futex` | Fast userspace wait/wake primitive |
| 41 | `SYS_kobj_create` | Create kernel sync object |
| 42 | `SYS_kobj_destroy` | Destroy kernel sync object |
| 43 | `SYS_kobj_wait` | Wait on kernel object |
| 44 | `SYS_kobj_signal` | Signal kernel object |

## Filesystem & Devices

| Nr | Name | Purpose |
|----|------|---------|
| 50 | `SYS_open` | Open file or `/dev/*` node |
| 51 | `SYS_close` | Close file descriptor |
| 52 | `SYS_read` | Read from descriptor |
| 53 | `SYS_write` | Write to descriptor |
| 54 | `SYS_lseek` | Seek within file |
| 55 | `SYS_ioctl` | Device-specific control command |
| 56 | `SYS_fstat` | Stat open descriptor |
| 57 | `SYS_stat` | Stat path |
| 58 | `SYS_unlink` | Remove file |
| 59 | `SYS_mkdir` | Create directory |
| 60 | `SYS_rmdir` | Remove directory |
| 61 | `SYS_rename` | Rename path |
| 62 | `SYS_getdents` | Read directory entries |
| 63 | `SYS_fsync` | Flush file to storage |
| 64 | `SYS_dup` | Duplicate descriptor |
| 65 | `SYS_dup2` | Duplicate descriptor to target slot |
| 66 | `SYS_pipe` | Create anonymous ring-backed pipe |
| 67 | `SYS_poll` | Multiplex descriptor readiness |
| 68 | `SYS_chdir` | Change working directory |
| 69 | `SYS_getcwd` | Query working directory |
| 70 | `SYS_ftruncate` | Resize file |
| 71 | `SYS_statfs` | Query filesystem capacity |
| 72 | `SYS_flock` | Advisory file lock |
| 73 | `SYS_mkfifo` | Create named FIFO |

## System, Regions, Checkpoint & Local IPC

| Nr | Name | Purpose |
|----|------|---------|
| 80 | `SYS_sysinfo` | Read kernel version, CPU count, flags |
| 81 | `SYS_reboot` | Software reset |
| 82 | `SYS_power_ctl` | Frequency scaling, governor, sleep control |
| 83 | `SYS_klog` | Read/write kernel log |
| 84 | `SYS_getrandom` | Read conditioned hardware entropy |
| 86 | `SYS_uio_wait` | Wait on userspace peripheral IRQ |
| 87 | `SYS_klog_ctl` | Control log mode, level, and subsystem mask |
| 96 | `SYS_region_create` | Create local process-owned memory region |
| 97 | `SYS_region_read` | Read from memory region |
| 98 | `SYS_region_write` | Write to memory region |
| 99 | `SYS_region_destroy` | Destroy memory region |
| 100 | `SYS_region_info` | Query memory region metadata |
| 101 | `SYS_checkpoint_save` | Capture local process checkpoint |
| 102 | `SYS_checkpoint_rest` | Restore local process checkpoint |
| 104 | `SYS_mq_open` | Open priority message queue |
| 105 | `SYS_mq_send` | Send message to queue |
| 106 | `SYS_mq_recv` | Receive highest-priority message |
| 107 | `SYS_mq_close` | Close message queue |
| 108 | `SYS_shm_open` | Create or open local shared memory object |
| 109 | `SYS_shm_attach` | Map shared memory object |
