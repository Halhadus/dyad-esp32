# Dyad (`dyad-esp32`)

**Version:** `0.9.011` · **Target:** ESP32-S3 (dual-core Xtensa LX7) · **License:** GPL-3.0-or-later

Dyad is a standalone, freestanding C11 bare-metal kernel for a single ESP32-S3 device. It includes a signed first-stage bootloader (`stage0`), a dual-core SMP scheduler, custom syscall ABI, virtual filesystem (LittleFS + `/dev` + `/proc`), hardware driver suite, diagnostic and tracing infrastructure, the `dyadsh` interactive shell, and a freestanding C SDK for static ELF32 userspace applications.

## Design Philosophy & Scope

Dyad owns the stack from reset vector to the userspace syscall boundary for a single ESP32-S3 SoC. Higher-level services (such as an init system, package manager, dynamic linker, or networking stack) are left to userspace applications.

External Wi-Fi 802.11 and Bluetooth LE RF firmware is not bundled; the kernel exposes power control, coexistence, calibration state, and a pluggable backend/firmware-loader ABI (`DYAD_RADIO_LOAD_FW`).

## Flash Layout (4 MiB)

| Partition | Offset | Size | Contents |
|-----------|--------|------|----------|
| `stage0` | `0x000000` | `0x010000` | Signed first-stage bootloader |
| `kernel` | `0x010000` | `0x0c0000` | Single kernel image (768 KiB) |
| `rootfs` | `0x0d0000` | `0x330000` | LittleFS root filesystem (3264 KiB) |

A single kernel partition is used to maximize usable filesystem space on 4 MiB flash devices.

## Quick Start

```sh
./dyad env        # Inspect resolved toolchain and serial port paths
./dyad test       # Run native host unit tests (C + Python)
./dyad build      # Build build/flash.bin (4 MiB)
./dyad flash /dev/ttyACM0
./dyad console /dev/ttyACM0 115200
```

Direct `make` targets are also supported:

```sh
make image        # Build stage0, kernel, SDK apps, rootfs, and build/flash.bin
make clean        # Remove build outputs and object files
make distclean    # Full clean including temporary workspace artifacts
```

See [Getting Started](docs/getting-started.md) for toolchain setup and QEMU emulation instructions.

## Repository Layout

```text
stage0/             First-stage bootloader and kernel image verifier
kernel/             Freestanding dual-core kernel, drivers, MM, scheduler, and VFS
include/uapi/dyad/  Public syscall, ioctl, PM, and ABI headers
sdk/                Freestanding userspace C SDK and sample ELF32 applications
tools/              Host CLI (dyadctl), image signer, LittleFS builder, and scripts
tests/              Native C/Python unit tests and QEMU verification harnesses
docs/               Core overview, reference specs, and step-by-step guides
```

## Documentation

### Core Docs (`docs/`)
- [Getting Started](docs/getting-started.md) — toolchain installation, first build, and QEMU boot
- [Architecture](docs/architecture.md) — boot flow, dual-core SMP scheduler, memory, IPC, VFS, power, and tracing
- [Hardware Support](docs/hardware.md) — ESP32-S3 hardware coverage, boundaries, and silicon notes
- [Userspace](docs/userspace.md) — ELF32 execution model, `/etc/autostart`, sample apps, and `dyadctl`
- [Testing](docs/testing.md) — host unit tests, standalone module tests, and QEMU verification
- [Versioning](docs/versioning.md) — `xx.x.xxx` version scheme and release rules

### Detailed Reference (`docs/reference/`)
- [System Calls](docs/reference/syscalls.md) — Xtensa LX7 calling convention and syscall table
- [Shell & Procfs](docs/reference/shell.md) — `dyadsh` commands and `/proc` diagnostic entries
- [SDK Reference](docs/reference/sdk.md) — headers, build rules, and app signing
- [Drivers & Layers](docs/reference/drivers.md) — hardware MMIO drivers vs. stateful software layers
- [Memory Map](docs/reference/memory-map.md) — flash partitions, IRAM, DRAM heap regions, and PSRAM notes
- [Security](docs/reference/security.md) — TRNG, eFuse, crypto accelerators, PMS, and World Controller
- [Secure Boot & Flash Encryption](docs/reference/secure-boot.md) — RSA-3072 SBv2 and AES-XTS packaging

### Guides (`docs/guides/`)
- [Flashing & Updates](docs/guides/flashing.md) — flashing, serial console, and in-place updates
- [Developing Applications](docs/guides/developing-apps.md) — creating, building, signing, and running ELF32 apps

## Contributing & Security

- Read [CONTRIBUTING.md](CONTRIBUTING.md) before opening a pull request.
- Report security issues following [SECURITY.md](SECURITY.md).
- Release history is tracked in [CHANGELOG.md](CHANGELOG.md).

## License

GPL-3.0-or-later. See [LICENSE](LICENSE). Vendored components (`littlefs`, `tinyusb`) retain their upstream licenses.
