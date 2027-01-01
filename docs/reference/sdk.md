# SDK Reference

The freestanding C SDK lives under `sdk/` and builds `libdyad.a` and `crt0.o` against the kernel UAPI headers in `include/uapi/dyad/`.

## Headers

- `sdk/include/dyad/app.h` — high-level wrappers for processes, threads, files, pipes, FIFOs, `flock`, regions, local checkpoint/restore, IPC queues, shared memory, power, logging, and syscalls
- `include/uapi/dyad/syscall_nr.h` — syscall numbers and calling convention
- `include/uapi/dyad/ioctl.h` — device ioctl commands and payload structures
- `include/uapi/dyad/pm.h` — CPU frequency, governor, and peripheral clock-gating IDs
- `include/uapi/dyad/types.h` — shared ABI structures (`dyad_sysinfo`, `dyad_stat`, `dyad_region_info`, etc.)

## Linker Profiles

| Linker Script | Mode | Target | Notes |
|---------------|------|--------|-------|
| `sdk/app.ld` | Default (`-fPIC -pie --no-dynamic-linker`) | Dynamic split-bus PIE | RX at `0x42000000`, RW/RODATA/BSS at `0x3c000000`; relocated by the kernel into PSRAM I/D-bus or the 64 KiB dynamic SRAM pool with no fixed 16 KiB limit |
| `sdk/app_xip.ld` | Static XIP | Authenticated kernel flash catalog | Immutable RX/R segments directly mapped; optional fixed-address writable SRAM leased by the loader |
| `sdk/app_world1.ld` | World 1 (`app_arena`, `app_slots`) | PMS/WCL SRAM isolation | Optional (`CONFIG_WORLD1=1`). Used by `protected-hello.elf` and `protected-large.elf`; requires aligned internal SRAM arenas |

## Building an Application

Applications are built with `xtensa-esp32s3-elf-gcc` using `sdk/Makefile`:

```sh
make -C sdk all
```

SDK examples are written to `build/apps/` and the configured root application set is automatically included under `/bin/` when `make image` packs `build/rootfs.bin`. World 1 examples are included like other SDK probes; protected execution requires `CONFIG_WORLD1=1`.

Large normal allocations prefer PSRAM. Use `DYAD_MAP_PSRAM` with `dyad_mmap` to require external memory; use `DYAD_MAP_INTERNAL` or `DYAD_MAP_DMA` when internal memory is required. These placement flags are mutually exclusive with explicit PSRAM. Loaded images, mmap/brk allocations and local region handles count against the process memory quota.

### Flash XIP applications

`make image XIP_APPS="hello xip_demo"` links the named SDK examples into the signed kernel image and exposes their ELF files at `/xip/<name>.elf`. The default catalog contains `hello`, `xip_demo`, `dyad_bench`, `crypto_test` and `region_probe`. The normal SDK PIE applications remain under `/bin`. The static XIP profile does not need executable PSRAM or application IRAM. Stateless images can run concurrently; stateful images have a single active instance because their absolute writable addresses lease their exact 32-byte-aligned range within the 63 KiB reclaimed DRAM region. Use PIE for larger writable static data, arbitrary relocation, or concurrently writable instances. Dynamic allocations remain available to XIP apps. XIP images cannot be modified through the VFS or executed from a copied LittleFS file; update them by rebuilding and updating the kernel image. World 1 is available only on explicitly enabled builds; it uses its hardware-isolated SRAM profile.

## App Signing

Delegated app-signing certificates and signed ELF payloads are managed via `tools/app_sign.py`:

```sh
./dyad cert <args...>
./dyad sign-app <args...>
```
