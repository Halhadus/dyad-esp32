# Architecture

Dyad is a standalone dual-core SMP kernel targeting the ESP32-S3 (Xtensa LX7). For exact flash/SRAM ranges see [Memory Map](reference/memory-map.md); for hardware MMIO vs. software layer separation see [Drivers & Kernel Layers](reference/drivers.md).

## Boot Flow

1. ESP32-S3 ROM verifies and loads `stage0` from flash offset `0x000000`.
2. `stage0` loads and verifies the single kernel image from `0x010000` (using a single kernel partition conserves flash space for the root filesystem on 4 MiB devices), maps DROM/IROM/IRAM via the external memory MMU, and transfers control to the kernel entry point.
3. On Secure Boot V2 builds, `stage0` validates RSA-3072 signatures and SHA-256 digests before mapping segments.
4. Kernel initialization brings up internal DRAM heap, slab allocator, optional Quad/Octal PSRAM, interrupt matrix, SYSTIMER tick, device model, GDMA, crypto accelerators, LittleFS at `/`, `/dev`, `/proc`, and Core 1 via SMP startup. If `/etc/autostart` exists (and safe mode is inactive), its listed executables are launched before interactive shell operation.

## CPU, SMP & Scheduling

- Dual-core Xtensa LX7 SMP with per-core run queues, work stealing, periodic balancing, CPU affinity/pinning, core isolation, and gang scheduling hooks.
- Scheduler classes supporting round-robin, FIFO, priority, fair/weighted, deadline, and batch/idle policies with CPU time accounting, quotas, dynamic priority, priority inheritance, and aging.
- FP32 FPU and 128-bit PIE/SIMD state management with lazy or eager coprocessor context switching (`CONFIG_LAZY_COPROC`).
- Optimized SIMD/DSP library (`simd_lib.c`): word/vector memory operations, saturating integer math, dot products, GEMM (i16/f32), radix-2 FFT, FIR, IIR biquad, 1D/2D convolution, and audio/image helpers.

## Memory Management

- Internal DRAM heap (`0x3fcb0000..0x3fcd8000` plus reclaimed region 1 `0x3fce0000..0x3fcefc00` minus linked XIP writable data) and slab allocator for fixed-size kernel objects (`{32, 32, 32, 8}` pools). Unused World 1 DRAM (32 KiB) is reclaimed when isolation is unavailable; the app IRAM alias (64 KiB) can join the shared heap automatically when World 1 and PMS text protection are inactive.
- Optional external PSRAM (`psram_init`) mapped symmetrically on D-bus (`0x3c080000`) and I-bus (`0x42080000`) with configurable clock negotiation (`CONFIG_PSRAM_FREQ_MHZ`, default `40` MHz with step-down to `20` MHz) and boot-time I-bus execution verification.
- Authenticated static XIP ELF catalog in kernel DROM, with direct instruction fetch from the symmetric IROM alias, read-only VFS exposure, and exclusive SRAM leases for writable statics.
- Dynamic split-bus PIE loader (`elf.c`) relocating `R_XTENSA_RELATIVE` executables into PSRAM (arbitrary size bounded by free memory) or falling back to a 64 KiB coalescing internal SRAM pool when PSRAM is absent; Optional World 1 protected apps retain strict fixed PMS/WCL SRAM arenas (`sdk/app_world1.ld`).
- Memory zones (`internal`, `psram`, `dma`, `iram`, `rtc`) with configurable min/low/high watermarks, reservations, pressure tracking, DMA buffer pinning, optional leak tracking, RLE compressed pool (`zpool`), and immutable block deduplication.
- Process-owned local memory regions (`SYS_region_*`).
- External memory MMU and I/D-cache maintenance (`cache_sync_range`, flash suspend/resume hooks).

## Synchronization & Local IPC

- Spinlocks, mutexes (priority inheritance, optional recursion/ceiling), counting/binary semaphores, rwlocks, condition variables, event flags, completions, barriers, seqlocks, wait queues, lock ownership tracking, deadlock checks, and lock contention profiling.
- Local IPC: ring buffers, anonymous pipes, named FIFOs, priority message queues with scatter-gather (`ipc_mq_sendv`) and backpressure, shared memory regions, event channels, and mailboxes.

## Storage & VFS

- Unified VFS with mount table (`vfs_mount`, `vfs_unmount`), LittleFS mounted at `/` (3264 KiB), devfs at `/dev`, and procfs at `/proc`.
- Advisory file locking (`SYS_flock`), ring-backed pipes (`SYS_pipe`), and named FIFOs (`SYS_mkfifo`).
- Block device layer with LRU buffer cache (`BLK_BUF_SLOTS=4`), write-back sync, CRC32 integrity verification, and selectable I/O scheduler policies (`FIFO`, `DEADLINE`, `PRIO`).

## Device Model, Resource Control & Power

- Unified device/driver/bus registry (`platform`, `spi`, `i2c`, `usb`, `sdmmc`, `internal`), dependency ordering, deferred probe, fault counting/recovery, clock tree, reset controller, regulator interface, and pin control ownership.
- Lightweight rgroups (`RG_CPU`, `RG_CPUSET`, `RG_MEM`, `RG_IO`, `RG_PID`, `RG_DMA`, `RG_ACCEL`, `RG_DEVICE`, `RG_IPC`, `RG_POWER`, `RG_STORAGE`, `RG_FD`, `RG_RT`) and QoS policies with overload degradation tracking.
- Accelerator job scheduler covering AES, SHA, RSA, HMAC, Digital Signature, RNG, GDMA, and PIE with reservation, software fallback thresholds, and utilization stats.
- Power management supporting 40/80/160/240 MHz CPU scaling, 6 governors (`performance`, `powersave`, `ondemand`, `conservative`, `loadutil`, `userspace`), 24 peripheral clock-gating domains with reference-counted runtime PM, thermal monitoring/throttling, and light/deep sleep state entry hooks (`C1`/`C3`/`C6`/`C8`).

## Logging & Tracing

- Log levels: `OFF`, `EMERG`, `ALERT`, `CRIT`, `ERR`, `WARN`, `NOTICE`, `INFO`, `DEBUG`, `TRACE`.
- Log modes: `quiet`, `normal`, `verbose`, `debug`, `trace`.
- 32-bit subsystem filter mask across kernel tags (`core`, `boot`, `sched`, `mm`, `irq`, `gdma`, `pm`, `thermal`, `timer`, `vfs`, `blk`, `spi`, `uart`, `i2c`, `i2s`, `lcd`, `adc`, `pwm`, `pcnt`, `rmt`, `sdmmc`, `twai`, `usb`, `crypto`, `ulp`, `radio`, `ipc`, `sec`, `accel`, `dev`, `rgroup`, `audit`).
- 4 KiB in-memory ring buffer with RTC NOINIT persistent tail across soft resets, plus console gating for UART0 and USB CDC.
- Lock-protected kernel trace ring buffer (`64` records) capturing scheduling, IRQ, syscall, DMA, MM, PM, lock, IPC, accelerator, and block I/O events.
