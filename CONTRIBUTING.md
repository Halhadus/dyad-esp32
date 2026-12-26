# Contributing to Dyad

Thank you for contributing to `dyad-esp32`.

## Development Setup

```sh
./dyad setup
./dyad test
./dyad build
```

For emulation checks, install the pinned QEMU toolchain with `./dyad setup --with-qemu` and run `tests/qemu_shell_test.py` (see [docs/testing.md](docs/testing.md)).

## Versioning Policy (`xx.x.xxx`)

Dyad uses a three-part numeric format `xx.x.xxx`:

- **`xx` (Major)**: architectural shifts, breaking syscall/UAPI ABI changes, or major milestones (starts at `0`).
- **`x` (Minor)**: significant subsystem or feature additions.
- **`xxx` (Patch, 3-digit zero-padded)**: small fixes, driver corrections, and refinements. After `0.9.0`, the next patch release is `0.9.001`, followed by `0.9.002`, etc.

Keep `VERSION`, `DYAD_VERSION` in `kernel/include/dyad/config.h`, and release tags (`v0.9.0`, `v0.9.001`, ...) synchronized. See [docs/versioning.md](docs/versioning.md) for full details.

## Coding & Hygiene Rules

- Write all code, comments, commit messages, and documentation in English.
- Target `-std=gnu11` with zero warnings under `-Wall -Wextra -Wshadow -Wundef` outside vendored `littlefs/` and `tinyusb/`.
- Use project-native, standards-aligned naming (`rgroup`, `hwcap`, `dyadsh`, etc.)—avoid copying OS-specific names from other kernels.
- Never commit private signing keys, Flash Encryption keys, or local build artifacts.
- Preserve SPDX license headers (`GPL-3.0-or-later`). Vendored components keep their upstream licenses.
- Never mock MMIO success, synthesize RNG entropy, or mark untested hardware paths as verified.

## Pull Request Checklist

- [ ] `python3 -m py_compile tools/*.py tests/*.py` passes.
- [ ] `./dyad test` and relevant standalone host tests pass.
- [ ] `make image` builds cleanly with zero warnings.
- [ ] QEMU dual-core boot smoke test passes (when kernel/bootloader/driver code changes).
- [ ] Documentation under `docs/` and `CHANGELOG.md` are updated when behavior or APIs change.

## Repository Layout

- `stage0/` — first-stage bootloader and kernel image verifier
- `kernel/` — freestanding dual-core kernel, drivers, MM, scheduler, and VFS
- `include/uapi/dyad/` — public syscall, ioctl, PM, and ABI headers
- `sdk/` — freestanding userspace C SDK and examples
- `tools/` — host CLI (`dyadctl`), image signer, LittleFS image builder, and scripts
- `tests/` — native unit tests and QEMU harnesses
- `docs/` — core docs, `docs/reference/` specifications, and `docs/guides/` walkthroughs
