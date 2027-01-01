# Testing

## Host Unit Tests

Run all native C and Python unit tests without ESP32-S3 hardware:

```sh
make -C tests run
```

Or via the CLI wrapper:

```sh
./dyad test
```

Covered suites:

- `test_kernel_subsystems` — logging (`OFF`/`EMERG`..`TRACE`, modes, subsystem masks, stats), trace ring, advanced MM (zones, watermarks, reservations, refcounted DMA pinning with `kfree()` deferred-free enforcement and `mm_pin_extend()`/`mm_is_pinned_range()`, leak tracking, RLE zpool, deduplication, reclaim, atomic global `kmalloc` reclaim hook, tiered alloc), SIMD/DSP library (including dispatch memcpy, wide 40-bit `ACCX` INT16 dot product, INT8 quantized dot/linear, image scale), device model (including transactional `dm_suspend_all()` rollback), hierarchical rgroups (all 13 controllers, sliding CPU/IO windows, `cpu_quota_strict`, PSI stalls), QoS, parallel per-engine accelerator scheduler (16-entry `dep_history` ring failing closed with `-ENOENT` on evicted generations under `ACCEL_DEP_REQUIRE_OK`, dual-dependency `accel_submit_pol2()`, strict HW-only `allow_sw=false`, `deadline_misses`, cross-engine wakeup, cycle detection, bounded engine worker, selection-time token-bucket charging with oversized debt admission, atomic `ACCEL_JOB_STAGED` pipeline admission), block layer (LRU write-back cache with `BLK_DIRTY_LIMIT` enforcement, CRC32, async priority queue, pin-before-publish & contiguous-only buffer merge safety, automatic sequential read-ahead + explicit `blk_read_ahead()`, MBR parser), and local IPC (ring, priority mq, `sendv`, shm, event channels, mailboxes with creator-owned `rgroup` accounting)
- `test_platform_ext` — unified buffer ownership (`dyad_buf_*` with strict non-zero generation checks and deferred-free safety on `mm_pin_dma` failure), real handle-backed SRAM/PSRAM tier migration (physical zone verification, watermark, hysteresis, strict pre-move byte budget, compaction sync), borrow-safe relocatable handle compaction, per-core slab cache & trim, emergency reserve, group-aware OOM selector, unified async I/O SQ/CQ ring (`IO_SQ_COMPLETING` reservation, `io_async_cancel_pid()`, `io_async_cq_drops()`, active-slot drain on release, separate `timer_at_us` vs `deadline_us`, strict dep failure propagation, PID-owned CQs, kernel-only `DYAD_IO_CUSTOM`, subscription-specific `hwev_unsubscribe_sync()` returning `-EINPROGRESS` on self-unsubscribe), dual-core parallel compute runtime (sibling-core selection, load-aware partition, 4-slot pool, overflow-checked tiled GEMM using wide INT16 accumulation, wave-parallel DAG execution with pre-validation and error propagation, reduction, gray), global resource broker (created-new rollback safety, graph-walking deadline propagation, PID-owned per-core Liu-Layland RT admission + safe rollback, pressure mitigation, energy governor, overflow-checked DMA bandwidth reservation, timer coalescing), profiler (`/proc/prof` with PC=0 heartbeat separation, `uint64_t` per-PID totals, recency eviction + `pid_evicted`), service supervisor (PID bind, `sup_set_exec_path()`, validated boot config loading & startup, exit reporting, exponential backoff), fault injection (`g_fi_active_mask`, `FI_DMA_TIMEOUT`, `FI_SUSPEND_FAIL`), `.rtc_noinit` + atomic flash hibernation snapshot, security policy (PID-keyed arbitrary-PID caps, syscall allowlist, MAC rules, namespaces, PTY, virtual console), crypto service (non-exportable keys, zeroization audit, PID cleanup, serialized SHA-256 CSPRNG requiring ≥4 entropy samples with `csvc_entropy_ready()`, 4096 B extraction cap, counter-wrap reseed guard, fail-closed ratchet, FIPS 180-4 KAT, `.rtc_noinit` + eFuse anti-rollback), kernel media, sensor, and input frameworks, versioned Wi-Fi/BLE pluggable ABI (`INITIALIZING` guard, bounded drain wait before `deinit`, state-on-success, legacy warn on timeout), GPT/FAT32 BPB parser (refcounted mounts, Floyd cycle detection, real data-region cluster bound), USB MSC BOT/SCSI helpers (persistent DATA toggles, separate IN/OUT MPS, `READ CAPACITY(16)`), `blk_unregister()` (dying flag + lock-free dirty flush + persistent `blk_dirty_lost_total()`), storage hotplug registry, and bare-metal diagnostics (`sys_diag`: `lockdep`, stack HWM/canary, `irq_verify_iram_addr`, `mm_psram_dma_active`, saturating `mm_psram_dma_bytes`, atomic `sysev_pop_if_seq()` `/dev/events` ring, `HWEV_SRC_ULP`, `/proc/health`)
- `test_cap_ext` — all 8 XIP flash capability extension modules (`cap_core`, `cap_io_dma`, `cap_buses`, `cap_analog_pwm`, `cap_media_net`, `cap_pwr_rf`, `cap_sec_store`, `cap_sys_rt`): feature extensions, scheduling contracts/gang/cost/placement, compute job/graph ABI, memory negotiation/registration/RTC layout, PMS/register rules, board/footprint descriptors, `cap_format()` (`/proc/caps`), DMA chain/deadline/cache-batch/period, async I/O CQE ring, IRQ diagnostics, event flags/counting completions/`trwlock`, GPIO/clock/timer/SPI/I2C/UART validators, ADC/touch/PWM/LEDC/SDM/PCNT/RMT/I2S helpers, LCD/CAN/SDIO/USB/USJ descriptors, ULP/power/DFS/RF HCI helpers, crypto session/RNG/flash/block lease/fault escalation/thermal/eFuse policies, extended resource broker leases, RT jitter/response-time/EDF checks, userspace driver descriptor lifecycle, and execution session models
- `test_vfs` — VFS/devfs per-open state, `dup`, UIO directory, path normalization and truncation
- `test_elf` — ELF32 loader validation, entry, bounds, overflow, zero filling
- `test_subsystems` — dynamic pin ownership, 24 PM clock domains, RNG RCT/APT health checks, 168 unique UAPI ioctl codes, `/etc/autostart` line parser, RTC crash dump CRC32
- `test_console_uio` — console gating for UART0/USB, raw/binary modes, ring buffer
- `test_timer_dma_mmio` — repeated GPTimer configuration, capture and alarms, plus peripheral GDMA TX completion and error polling.
- `test_coproc_lazy` / `test_coproc_eager` — CP0/CP3 coprocessor ownership and context transfer
- `test_boot.py` — `stage0` host model (single kernel, checksum, SBv2 trust/signature/digest, MMU page count `0x0d`), vector table checks, signing size bounds
- `test_tools.py` — `dyadctl` framing/CRC16, fragmented responses, PKCS#8/OpenSSH RSA-3072 key loading, ELF32-Xtensa validation of all 14 built apps (`0 SKIP`)

## QEMU Verification

Build and run against `qemu-system-xtensa` (`-machine esp32s3`):

```sh
qemu-system-xtensa -nographic -machine esp32s3 \
  -drive file=build/flash.bin,if=mtd,format=raw \
  -serial stdio -monitor none
```

Run the automated end-to-end QEMU smoke harness (executed by CI):

```sh
python3 tests/qemu_smoke.py build/flash.bin \
  --qemu qemu-system-xtensa \
  --expect-gdma \
  --expect-world1-unavailable
```

Interactive shell verification against QEMU can be run with:

```sh
python3 tests/qemu_shell_test.py build/flash.bin --qemu qemu-system-xtensa
```

### Verified Checks (`0.9.0`)

- **Build & warnings:** `stage0.elf` (`text=2851 data=0 bss=4096`), `dyad-kernel.elf` (`text=304175 data=11612 bss=122652`); `0` warnings under `-Wall -Wextra` and `0` warnings outside vendored `tinyusb/`/`littlefs/` under strict `-fsyntax-only -Wall -Wextra -Wshadow -Wundef`.
- **Host tests (`16/16`):** `make -C tests run` (9 suites) plus standalone `test_hw_obj`, `test_core_subsystems`, `test_hw_periph`, `test_hw_media`, `test_ext4`, `test_hw_coreext`, `test_hw_abi9` (linked without `kernel/mm/heap.c` because each provides allocator stubs).
- **UAPI ioctl uniqueness:** `168` unique ioctl command codes (`tests/test_subsystems.c`).
- **QEMU dual-core smoke (`11/11 PASS`):**
  - ESP32-S3 ROM boot, `stage0`, scheduler, dual online cores (`dyad 0.9.0`, `cpus=2`), UART RPC, and USB state
  - World 1 launch fails closed on missing PMS hardware registers (`-ENODEV`)
  - Boot GDMA internal SRAM copy self-test (`m2m_trig=9`, `irq_ch=10`)
  - AES-256 ECB, AES-128 CBC/CTR/GCM, SHA-1/384/512/512-256, and RSA MUL vectors
  - PIE/SIMD + FPU, RNG, radio ABI, dynamic pin guard, RMT, MCPWM, I2S, TWAI, SDMMC, LCD_CAM, I2C, and RTC checks
  - Unused peripheral clocks gated off via runtime PM, including `DYAD_TWAI_CFG` teardown
  - Runtime PM suspend/resume, active leases, policy overrides, and CPU governors
  - Fixed-address user stack, separate trap stack, local checkpoint save/restore (`checkpoint_probe.elf`), and SMP threads (`smp_bench.elf`)
  - LittleFS (3264 KiB) upload (`dyadctl`), executable ELF launch, syscalls, region handles, exit, and reaping
  - `/etc/autostart` manual execution (`autostart`) and persistence across reboot
  - Timer preemption between two CPU-bound ELF processes pinned to Core 0
  - Zero IRAM ISR warnings (`ledc_isr`, `pcnt_isr`, `lcd_cam_isr`, `rmt_isr`, `twai_isr`, `uio_isr` placed in `.iram1.text`) and zero UART FIFO underflow warnings

### Physical ESP32-S3FH4R2 Checks

- Boot and software reboot with Secure Boot V2 and flash encryption enabled. Both cores and 2 MiB Quad PSRAM came online.
- GDMA boot copies passed for SRAM and Quad PSRAM, including PSRAM-to-PSRAM. UART1/2 loopback and TWAI self-reception passed.
- The signed `0.9.001` kernel was updated in place on encrypted flash and booted successfully. Repeated `bench hw` runs passed all four GPTimers.
- Board tests on `0.9.002` confirmed ELF arena reuse before `wait`, stable ELF-launch DMA counters, and passing core and hardware benchmarks. The hardware SHA benchmark still recorded DMA timeouts. Board tests on `0.9.003` showed those timeouts cleared and no persistent heap change after repeated IRQ-free UIO claims.
- On `0.9.004`, the board passed repeated DSP self-tests without retaining heap memory, CPU1 parking accounting, and cross-core process teardown.
- For `0.9.005`, run `bench hw` for synchronous and asynchronous GDMA, UIO timer IRQ, and concurrent FPU/PIE register preservation. The benchmark also checks the GDMA timeout and error deltas.
- On the board, check `sleep light 10` followed by `run /bin/hello.elf`. For optional World 1, build with `./dyad build EXTRA_CFLAGS=-DCONFIG_WORLD1=1` and flash that image, then run `./dyad ctl --port /dev/ttyACM0 exec /bin/protected-hello.elf --protected` and collect its reported PID with `wait`. The program should exit with status 2 after the kernel confirms the World 1 transition. QEMU lacks the World Controller registers.

### Known QEMU Notes

- The same image probes physical and emulated Quad PSRAM. QEMU without PSRAM uses internal SRAM only; pass `-m 2M`, `-m 4M`, or `-m 8M` for external RAM. Use `--expect-psram-exec` with the smoke test to require large PSRAM PIE execution. The smoke test also runs the default immutable flash XIP applications repeatedly and checks that the VFS cannot modify them. Use `--xip-only` for a targeted catalog lifecycle test, including on signed/encrypted images; the default smoke test also exercises mutable LittleFS.
- See [Memory Map](reference/memory-map.md) for heap region details and [Drivers & Kernel Layers](reference/drivers.md) for direct MMIO drivers vs. stateful ABI layers and physical hardware test items.


To test an ELF whose RX segment exceeds 1 MiB without including it in every production rootfs:

```sh
./dyad build EXTRA_APPS=build/apps/large-pie.elf
python3 tests/qemu_smoke.py build/flash.bin --psram-mib 2 --expect-psram-exec --expect-large-pie --expect-world1-unavailable
```
