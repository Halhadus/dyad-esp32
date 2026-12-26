# Getting Started

This guide walks through setting up the toolchain, running tests, building a 4 MiB flash image, and booting Dyad in QEMU or on ESP32-S3 hardware.

## Prerequisites

- Linux (Ubuntu 22.04/24.04 or similar)
- `gcc`, `make`, `python3` (3.10+), `git`, `curl`
- Xtensa GCC toolchain (`xtensa-esp-elf`)
- Optional: `qemu-system-xtensa` (with ESP32-S3 machine support) for emulation

## Setup

Inspect your environment or run the workspace bootstrap script:

```sh
./dyad env
./dyad setup              # Installs Python deps and Xtensa toolchain
./dyad setup --with-qemu  # Also installs the pinned QEMU build
```

If you already have `xtensa-esp-elf` installed, add its `bin/` directory to `PATH`.

## Run Host Unit Tests

```sh
./dyad test
```

See [Testing](testing.md) for the full list of unit tests, standalone module tests, and QEMU verification steps.

## Build the Flash Image

```sh
./dyad build
# or directly:
make -j$(nproc) image
```

This builds `stage0`, `dyad-kernel.elf`, all sample SDK ELF32 apps, LittleFS `rootfs.bin`, and packs the 4 MiB flash image at `build/flash.bin`.

## Boot in QEMU

```sh
qemu-system-xtensa -nographic -machine esp32s3 \
  -drive file=build/flash.bin,if=mtd,format=raw \
  -serial stdio -monitor none
```

> **Note:** On `qemu-system-xtensa` `esp_develop_9.2.2_20260417`, omit `-m 2M/4M/8M` when booting `build/flash.bin`. See [Testing](testing.md#known-qemu-notes) for details.

Once booted, you will see the `dyadsh` prompt (`dyad> `). Try `uname`, `ps`, `ls /proc`, or `run /bin/hello.elf`.

## Next Steps

- [Flashing & Updates](guides/flashing.md) — flash a physical ESP32-S3 board and perform in-place updates
- [Developing Applications](guides/developing-apps.md) — build and upload your own ELF32 app
- [Architecture](architecture.md) — learn how the kernel, scheduler, and VFS are organized
