# Changelog

All notable changes to `dyad-esp32` are documented in this file.
Versioning follows the `xx.x.xxx` scheme described in [docs/versioning.md](docs/versioning.md).

## [1.0.002] - 2027-01-01

- Buffer USB Serial/JTAG receive packets in an interrupt-driven ring with hardware backpressure; limit CDC transmit critical sections to individual packets and coordinate PHY and UIO ownership.
- Batch shell input echo, stop parsing on device ownership changes and reject truncated command lines.
- Keep the full two-pattern PSRAM boot memory test with explicit cache ordering rather than per-word volatile barriers.
- Count unique LittleFS allocated blocks and cache the result until filesystem allocation state changes; store file ownership in native LittleFS attributes instead of a bounded path-hash sidecar; reject destructive rename/unlink of open entries and concurrent writers to prevent lost updates.
- Publish host uploads with exclusive temporary files and atomic rename; retain the destination after failed writes and add a host filesystem usage command.

## [1.0.001] - 2027-01-01

- Prefer SRAM for smaller PIE code and data when internal memory watermarks permit; retain PSRAM for larger images and fall back according to actual allocation availability.
- Finish self-affinity migration before returning to application code; add immediate core checks and warmed median CPU/PIE measurements with maximum cycle counts.
- Prefer 80 MHz Quad PSRAM with 40/20 MHz fallback, verify every mapped word in two polarities before heap attachment and retry slower clocks when instruction fetch fails.
- Use 512-byte LittleFS caches while retaining the existing inline file limit; align host uploads to 1536-byte chunks within the existing UART receive ring.
- Add LittleFS cache migration, bulk transfer, and SMP affinity/placement regression tests.

## [1.0.0] - 2027-01-01

- Make split-bus Xtensa PIE the default SDK linker profile. Load RX/RW segments dynamically into executable PSRAM and data memory, with an aligned internal 64 KiB SRAM code pool as fallback. Validate ELF headers, segment bounds/alignment, supported dynamic tags and relative relocations.
- Map PSRAM at symmetric instruction/data bus addresses; verify data across mapped pages and instruction fetch at boot. Prefer 40 MHz on Quad PSRAM, with a 20 MHz fallback; retain the explicit frequency override. Keep D-cache writeback and I-cache invalidation at executable publication and release.
- Adopt suitable large ELF staging allocations directly as executable backing, avoiding a second code copy; track image ownership and account loaded images in process/rgroup memory usage. Prefer PSRAM for larger ordinary user allocations and remove the fixed 64 KiB initial brk size ceiling. Add explicit PSRAM mmap placement and include region handles in quota accounting.
- Remove fixed-address normal ELF loading and its reserved DRAM. World 1 isolation remains an explicit build option (off by default); reclaim its inactive 32 KiB DRAM and share the 64 KiB I/D SRAM alias with the internal/DMA allocator when PMS permits.
- Correct allocator capability matching, DMA external-memory eligibility and receive cache synchronization. Stage raw ROM flash reads into internal SRAM for PSRAM or unaligned destinations. Reject cached cyclic RX without a descriptor ownership protocol.
- Add authenticated flash-backed executable storage in the existing kernel image. Build static XIP ELF applications, expose them read-only under `/xip`, execute RX and read-only data directly through the shared MMU, and lease exact 32-byte-aligned writable SRAM ranges within the 63 KiB reclaimed DRAM region. Include stateless and >64 KiB stateful examples; retain dynamic PIE for arbitrary mutable application data and multiple instances.
- Publish signed images atomically even when the tool workspace and destination are on separate filesystems.
- Use the same firmware for the board and QEMU, recognize exact emulated PSRAM model IDs through the normal capacity and execution probes, and rebuild objects when configuration changes. Secure Boot remains controlled by hardware eFuse state.
- Expose PSRAM frequency, executable allocation counts, SRAM pool and flash XIP catalog status; add large PIE, fixed-address ELF rejection, malformed relocation and QEMU application lifecycle tests.

## [0.9.012] - 2026-12-31

- Allow ELF applications to reserve one to four consecutive SRAM arenas with the SDK `APP_SLOTS` option, up to 64 KiB IRAM and 16 KiB static DRAM; protected apps reserve 1 KiB for vectors and gain up to 16 KiB user stack.
- Validate and reserve the entire ELF span atomically, clear it before reuse, and apply the actual span to World 1 permission, trap, syscall and thread-entry checks.
- Prefer PSRAM for staging large ELF files with internal I/O and ROM verification buffers; retain the physical kernel memory layout and default one-arena ABI.
- Add arena loader and linker boundary tests, plus normal and protected large-application probes.

## [0.9.011] - 2026-12-31

- Pin the outer LittleFS transaction to CPU0, serialize quota checks with writes and metadata changes, and skip unchanged owner-map persistence.
- Enforce append-at-EOF semantics, propagate filesystem traversal and size errors, and avoid repeated size probes after successful writes.
- Build contiguous GDMA peripheral transfers across the existing descriptor chain, validate both directions before start and roll back partial duplex setup.
- Serialize LCD/camera buffer operations, send complete supported frames and propagate busy or oversized requests instead of silently truncating them.
- Drain binary host frames and serial reads in bounded RX bursts; use the available host frame payload for uploads.
- Pin core cycle measurements and report individual filesystem phase timings. Add multi-ping latency measurements and upload frame-boundary tests.

## [0.9.010] - 2026-12-30

- Add host file downloads and compare upload/download bytes in QEMU.
- Reuse validated FAT32 cluster traversal for sequential reads and preserve the offset after partial reads.
- Skip LittleFS storage accounting probes for ordinary read-only opens and share VFS path authorization logic.
- Keep event subscription table selection and slot allocation atomic across concurrent opens and closes.
- Serialize wait queue entry with predicate checks, account for barrier timeouts and include timed blockers in scheduler wake estimates.
- Share saturating deadlines across scheduler, IPC, VFS and fence waits.
- Fix pipeline ring thresholds and wrapped transfers. Copy IPC ring data in contiguous spans.
- Count overwritten log bytes across partial and oversized writes and batch RTC tail copies.
- Use native 32-bit slab bitmaps, reduce GPIO status stack usage and visit only pending GPIO interrupts.
- Bound ADC, PWM, RMT, PCNT and I2S calculations and avoid rounding down DMA transfer time or exceeding the requested SPI session rate.
- Let host log reads use the frame payload and retain cursor continuity across log clears.
- Allocate IRQ state per UIO device on demand and close the IRQ check-to-wait race.
- Serialize GDMA handle updates, reject truncated chains and bound UART host response bursts.
- Share SDK benchmark helpers, run all seven standalone module suites locally and check the flash layout in host tests.

## [0.9.009] - 2026-12-30

- Run the LittleFS engine from flash to reclaim IRAM. Keep cache-sensitive flash operations in IRAM.
- Batch raw reads used to detect erased encrypted flash rows and use aligned memory copies for mapped data.
- Reduce host protocol timer reads and use the Python standard library for frame CRC16.
- Defer EEVDF division until needed, speed up heap class selection and avoid repeated region searches.
- Size the LittleFS lookahead bitmap to the partition and flush dirty blocks during removal with one sector of stack staging.

## [0.9.008] - 2026-12-29

- Allocate 4096-byte RX and 1024-byte TX USB Vendor FIFOs in Vendor mode, with smaller built-in FIFOs under memory pressure. Batch IN transfers, service pending events during I/O, and serialize mode and role changes.
- Fix SPI2/SPI3 mode, chip-select and command/address encoding. Wait for register updates, clean up failed transfers, reduce PIO register accesses, and place the SPI driver in flash. Keep CS asserted across PIO chunks in all line modes and emit command, address and dummy phases only on the first chunk.
- Disconnect completed synchronous GDMA peripheral channels before releasing their clock reference. Capture IRQ callbacks and their arguments before a channel can be reused.
- Bound I2C transfers by elapsed time, report FIFO errors, and prevent mid-transfer reconfiguration.
- Serialize I2S control and DMA start/stop, retain queued TX data when DMA submission fails, and copy ring data in contiguous spans.
- Keep interrupts available during SDMMC I/O and card initialization. Use DMA for aligned 16-sector requests in internal DRAM, handle unaligned PIO buffers, and stop the DMA engine before returning.
- Wire VFS poll to pipe and peripheral readiness, including USB Vendor and HID. Copy pipe data in contiguous spans.
- Speed up block cache CRC32 and check dirty blocks before writeback.
- Keep equal-priority MQ messages in FIFO order and prevent duplicate named queues and shared-memory slots.
- Skip runtime-PM idle checks for already-gated peripheral units.
- Skip a truncated final autostart record and reduce Web Serial parser copying on console output.

## [0.9.007] - 2026-12-28

- Reserve GPIO3 only when the eFuse configuration uses it for JTAG source selection at reset.

## [0.9.006] - 2026-12-27

- Complete the World 1 data-bus handshake before accessing kernel memory on exception entry.

## [0.9.005] - 2026-12-27

- Validate the World 1 gate readback encoding observed on ESP32-S3 v0.2 and verify a trusted transition before entering protected ELF code.
- Move protection setup and shell launch code out of IRAM. Wake eligible CPU1 work and bound foreground waits by elapsed time.
- Attribute IRQ counts and time to the interrupt source. Verify runtime DMA copies, DMA deltas, UIO interrupts and coprocessor state in the hardware benchmark.
- Save and restore user PIE registers even when a PIE instruction does not trap on first use.
- Restore RTC and retention configuration after light sleep.

## [0.9.004] - 2026-12-27

- Wake parked CPU1 promptly when a user thread is pinned to it, and report parking time separately from IRQ work.
- Preserve coprocessor state during DSP self-test without retaining a heap allocation in the calling thread.
- Report all World 1 initialization readback mismatches before leaving protection unavailable.

## [0.9.003] - 2026-12-27

- Disconnect the GDMA memory-copy loop after each batch so TX-only peripherals can reuse the channel.
- Allocate UIO interrupt state on demand when using IRQs.

## [0.9.002] - 2026-12-27

- Release ELF arenas after process teardown while retaining exit status for `wait`.
- Keep kernel-local SHA on the block engine so ELF loading cannot time out on peripheral DMA.

## [0.9.001] - 2026-12-27

- Fix ESP32-S3 GPTimer counter capture and reconfiguration across repeated runs.
- Honor peripheral GDMA TX completion when polling with interrupts masked.
- Report GDMA timeouts and errors observed during the core benchmark.
- Identify failed World 1 register readback and show protected-execution errors in `dyadctl`.

## [0.9.0] - 2026-12-26

### Added
- Standalone single-device dual-core SMP kernel (`stage0`, `kernel`, `sdk`, `dyadsh`, `dyadctl`) targeting ESP32-S3 (Xtensa LX7).
- Single-kernel 4 MiB flash layout (`stage0` at `0x000000`, `kernel` at `0x010000`, LittleFS `rootfs` 3264 KiB at `0x0d0000`) to maximize usable filesystem space.
- Optional `/etc/autostart` plain-text boot-time program runner (skipped in safe mode) with `autostart [path]` and `bootinfo` shell commands.
- Full ESP32-S3 peripheral driver suite: GDMA (5 TX / 5 RX channels with IRQs across all 10 direction channels), SPI2/3, UART0–2, UHCI0, I2C0/1, RTC I2C, TWAI (CAN 2.0), SDMMC, USB Serial/JTAG, USB OTG (TinyUSB device + DWC2 host), I2S0/1, LCD/CAM, SAR ADC + touch sensor, MCPWM0/1, LEDC, Sigma-Delta, PCNT, RMT, GPIO/IO MUX, SYSTIMER, GPTimer, Watchdogs, Brownout, RTC, and ULP-FSM/RISC-V.
- Hardware cryptography and security primitives: TRNG with NIST SP 800-90B RCT/APT checks, AES-128/256 (ECB/CBC/CTR/OFB/CFB8/CFB128/GCM), SHA-1/224/256/384/512/512-224/512-256, RSA up to 4096-bit, HMAC-SHA256, Digital Signature, read-only eFuse decoder, PMS/World Controller integration, Secure Boot V2 RSA-3072 verification, and AES-XTS flash encryption packaging.
- Pluggable wireless radio ABI (`DYAD_RADIO_LOAD_FW`) with power control, coexistence hooks, calibration state, software loopback, and external RF firmware staging.
- Freestanding C11 SDK (`libdyad.a`, `crt0.S`), ELF32 loader, delegated app signing (`tools/app_sign.py`), and sample applications.
- Structured repository layout with `docs/`, `docs/reference/`, `docs/guides/`, `VERSION`, `SECURITY.md`, `.editorconfig`, `.gitattributes`, issue/PR templates, and multi-job CI workflow.

### Fixed
- `gdma.c`: tracked per-channel active peripheral bindings so `periph_rx_mask`/`periph_tx_mask` clear properly on stop/completion; added waiter reference counting so canceled queued async requests reclaim their slot without racing concurrent waiters.
- `cpu.c`: guarded `smp_park_ap()` with a monotonic generation counter to prevent permanent AP parking on delayed IPI delivery after timeout.
- `adc.c`: cleared `RTC_CNTL_TOUCH_START_FSM_EN` when driving software-forced touch measurements (`TOUCH_START_FORCE`).
- `simd_lib.c` & `dsp.c`: routed PIE/FPU enable calls through `sched_lazy_coproc_trap()` to preserve lazy coprocessor ownership tracking.
- `comm.c`: released `comm_lock` and interrupts while polling I2C hardware transfer completion, guarded per bus via `i2c_busy[2]`.
- `can.c`: handled `DYAD_TWAI_CFG` with `bitrate=0` to enter reset mode, disable interrupts, and release the `DYAD_PM_TWAI` runtime clock reference.
- `uart.c`: synchronized `uart0_isr()` and `uart0_read_byte()` with `uart_rx_lock` to eliminate empty RX FIFO reads and byte reordering during binary `dyadctl` transfers.
- `sdk/examples/checkpoint_probe.c`: updated to pass a 512-byte checkpoint header buffer and exercise local save/restore end-to-end.
- `tools/dyadctl.py` & `tools/dashboard/app.js`: accepted PM ABI versions 1 and 2 and rendered all 24 peripheral PM entries dynamically.
- `pwm.c`, `pulse.c`, `lcd_cam.c`: pinned top-half ISRs (`ledc_isr`, `pcnt_isr`, `lcd_cam_isr`) to `.iram1.text`.
- `regs.h`, `stage0/main.c`, `hwcap.c`, `usb_host.c`, `otg.c`, `uio.c`, `radio.c`, `aes.c`, `sha.c`: aligned register definitions, XIP window (`0xc0000`), IRQ source numbers, DMA cache synchronization, and reference-counted teardown paths with ESP32-S3 TRM specifications.
- `mm_adv.c`, `buf_owner.c`, `sync.c`, `ipc.c`, `proc.c`, `checkpoint.c`, `syscall.c`, `sched.c`, `hw_session.c`, `res_broker.c`, `accel.c`, `rgroup.c`, `power.c`: resolved lock ordering, overflow guards, atomic refcount handling, and strict warning-clean compilation under `-Wall -Wextra -Wshadow -Wundef`.

### Documentation
- Reorganized documentation into `docs/` (core), `docs/reference/` (specifications), and `docs/guides/` (workflows).
- Adopted `xx.x.xxx` versioning (`0.9.0` -> `0.9.001` for subsequent patch fixes).
