# Memory Map

Reference layout for the ESP32-S3FH4R2 target (4 MiB Quad Flash, 2 MiB Quad PSRAM).

## Flash Layout (4 MiB)

| Partition | Offset | Size | End | Notes |
|-----------|--------|------|-----|-------|
| `stage0` | `0x000000` | `0x010000` (64 KiB) | `0x010000` | Max signed image `0x00f000` |
| `kernel` | `0x010000` | `0x0c0000` (768 KiB) | `0x0d0000` | Single kernel image (matches `stage0` `XIP_WINDOW`) |
| `rootfs` | `0x0d0000` | `0x330000` (3264 KiB) | `0x400000` | LittleFS root filesystem |

`stage0/main.c` defines `XIP_WINDOW = 0xc0000u` to match the `irom_seg` and `drom_seg` limits in `kernel/ld/kernel.ld`. A single kernel partition avoids duplicating the kernel image and maximizes `rootfs` capacity on 4 MiB flash.

## Internal SRAM & Kernel Heap

| Region | Range | Size | Purpose |
|--------|-------|------|---------|
| DRAM heap region 0 | `0x3fcb0000..0x3fcd8000` | ~31.7 KiB initial dynamic remainder after static data/BSS | DMA-capable internal heap |
| DRAM heap region 1 | `0x3fce4000..0x3fcefc00` | 48,128 B | Post-`stage0` reclaimed internal SRAM |
| Total DMA-capable heap | Region 0 + Region 1 | ~79.8 KiB | Internal kernel allocations, stacks, DMA buffers |

> **Silicon note:** The upper bound of heap region 1 (`0x3fcefc00`) sits 992 B below the lowest listed ESP32-S3 ROM symbol (`0x3fceffe0`). Verify ROM stack/data boundaries on physical silicon under heavy ROM flash/cache workloads.

## External PSRAM

- Probed at boot by `kernel/mm/psram.c` (Quad or Octal PSRAM variants).
- Used for larger kernel pools, userspace ELF heaps/regions, and optional DMA transfers (`gdma_psram_ready`, 32-byte alignment and explicit D-cache writeback/invalidate).
- When running in QEMU without `-m`, no PSRAM is attached (`psram=none`); internal SRAM remains available for core operation and lightweight apps.

## Reference Kernel Image Sizes (`0.9.0`)

Measured with `xtensa-esp-elf-size` on the baseline `0.9.0` build (exact values may vary slightly with compiler version):

- `stage0.elf`: ~2.8 KiB text, ~4 KiB BSS
- `dyad-kernel.elf`: ~304 KiB text (including XIP flash sections), ~11.6 KiB data, ~122.6 KiB BSS

Top-half interrupt handlers (`rmt_isr`, `twai_isr`, `can_hw_read_frame`, `uio_isr`, `ledc_isr`, `pcnt_isr`, `lcd_cam_isr`) are pinned to `.iram1.text` so they remain safe during flash/cache operations.
