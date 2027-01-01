# Memory Map

Reference layout for the ESP32-S3FH4R2 target (4 MiB Quad Flash, 2 MiB Quad PSRAM).

## Flash Layout (4 MiB)

| Partition | Offset | Size | End | Notes |
|-----------|--------|------|-----|-------|
| `stage0` | `0x000000` | `0x010000` (64 KiB) | `0x010000` | Max signed image `0x00f000` |
| `kernel` | `0x010000` | `0x0c0000` (768 KiB) | `0x0d0000` | Single kernel image (matches `stage0` `XIP_WINDOW`) |
| `rootfs` | `0x0d0000` | `0x330000` (3264 KiB) | `0x400000` | LittleFS root filesystem |

`stage0/main.c` defines `XIP_WINDOW = 0xc0000u` to match the `irom_seg` and `drom_seg` limits in `kernel/ld/kernel.ld`. A single kernel partition avoids duplicating the kernel image and maximizes `rootfs` capacity on 4 MiB flash.

## External Memory MMU Layout (512 Shared Entries, 64 KiB Pages)

On ESP32-S3, `Cache_Ibus_MMU_Set` (`0x42000000+`) and `Cache_Dbus_MMU_Set` (`0x3c000000+`) share the same 512-entry MMU table at `0x600c5000`:

| MMU Entries | D-bus Virtual Range | I-bus Virtual Range | Purpose |
|-------------|---------------------|---------------------|---------|
| `0` | `0x3c000000..0x3c010000` | — | Encrypted flash read window (`flash.c`) |
| `8..39` (2 MiB) / `8..135` (8 MiB) | `0x3c080000..0x3c880000` | `0x42080000..0x42880000` | Dual-bus PSRAM data + instruction fetch (`psram.c`, up to 9.5 MiB) |
| `160..171` | — | `0x42a00000..0x42ac0000` | Kernel `.flash.text` (768 KiB) |
| `176..187` | `0x3cb00000..0x3cbc0000` | — | Kernel `.flash.rodata` (768 KiB) |

Because D-bus and I-bus share entries `8..N`, a single PSRAM mapping exposes identical physical bytes at both `0x3c080000 + offset` (data read/write) and `0x42080000 + offset` (instruction fetch). Code written via D-bus must be synced with D-cache writeback followed by I-cache invalidation (`psram_sync_exec()`).

## Internal SRAM & Kernel Heap

| Region | Range | Size | Purpose |
|--------|-------|------|---------|
| DRAM heap region 0 | `0x3fcb0000..0x3fcd8000` | ~27–32 KiB dynamic remainder | DMA-capable internal heap |
| DRAM heap region 1 | `0x3fce0000..0x3fcefc00` | 64,512 B (63 KiB) minus XIP static data | Post-`stage0` reclaimed internal SRAM; only catalog writable data reserved |
| World 1 DRAM (conditional) | `0x3fcd8000..0x3fce0000` | 32,768 B (32 KiB) | Reserved when World 1 is active; reclaimed into DMA heap otherwise |
| App IRAM alias (conditional) | `0x3fca0000..0x3fcb0000` | 65,536 B (64 KiB) | `0x40390000..0x403a0000` alias; aligned dynamic SRAM-PIE pool shared with fixed arenas; shared DMA/IRAM heap when World 1 and PMS text lock are inactive |

The usable internal heap depends on the kernel link map and active protection configuration. World 1 is off by default, so 32 KiB of protected DRAM is reclaimed automatically. Normal fixed-address ELF reservations are removed; only the catalog's 32-byte-aligned writable span remains reserved. The 64 KiB aliased application SRAM joins the DMA/IRAM heap whenever World 1 and kernel text protection are inactive. The aliased SRAM is counted once, not as separate IRAM and DRAM capacity.

> **Silicon note:** The upper bound of heap region 1 (`0x3fcefc00`) sits 992 B below the lowest listed ESP32-S3 ROM symbol (`0x3fceffe0`). Verify ROM stack/data boundaries, negotiated PSRAM clock frequency (`CONFIG_PSRAM_FREQ_MHZ`, default `40` MHz with automatic step-down to `20` MHz), and I-bus PSRAM instruction fetch timing on physical silicon under load.

## External PSRAM

- Probed at boot by `kernel/mm/psram.c` (Quad enabled by default; Octal uses an explicit board configuration).
- Mapped symmetrically on D-bus (`0x3c080000`) and I-bus (`0x42080000`).
- Runs an automatic multi-offset data integrity check and a boot-time I-bus execute self-test (`exec=1`).
- Used for larger kernel pools, dynamic split-bus PIE userspace code and data (`psram_alloc_exec`), local memory regions, and optional DMA transfers (`gdma_psram_ready`, 32-byte alignment and explicit D-cache writeback/invalidate).
- When PSRAM is unavailable (for example, default QEMU without `-m`), userspace PIE apps fall back cleanly to the dynamic 64 KiB aligned IRAM pool and internal DRAM heap.

## Application Storage

LittleFS applications are loaded into PSRAM or SRAM. The immutable `/xip` ELF catalog is packed into the existing kernel DROM segment and covered by the kernel signature; the symmetric IROM alias supplies instruction fetch. It shares pages without per-app 64 KiB padding and does not reduce LittleFS capacity. Writable static data for XIP applications leases its linked 32-byte-aligned portion of the reclaimed DRAM region; ordinary PIE remains fully dynamic.

## Kernel Image Pinning

Top-half interrupt handlers (`rmt_isr`, `twai_isr`, `can_hw_read_frame`, `uio_isr`, `ledc_isr`, `pcnt_isr`, `lcd_cam_isr`) and cache/MSPI routines are pinned to `.iram1.text` so they remain safe during flash/cache operations.
