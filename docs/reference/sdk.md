# SDK Reference

The freestanding C SDK lives under `sdk/` and builds `libdyad.a` and `crt0.o` against the kernel UAPI headers in `include/uapi/dyad/`.

## Headers

- `sdk/include/dyad/app.h` — high-level wrappers for processes, threads, files, pipes, FIFOs, `flock`, regions, local checkpoint/restore, IPC queues, shared memory, power, logging, and syscalls
- `include/uapi/dyad/syscall_nr.h` — syscall numbers and calling convention
- `include/uapi/dyad/ioctl.h` — device ioctl commands and payload structures
- `include/uapi/dyad/pm.h` — CPU frequency, governor, and peripheral clock-gating IDs
- `include/uapi/dyad/types.h` — shared ABI structures (`dyad_sysinfo`, `dyad_stat`, `dyad_region_info`, etc.)

## Building an Application

Applications are built with `xtensa-esp32s3-elf-gcc` using `sdk/Makefile`:

```sh
make -C sdk all
```

All `.elf` binaries are written to `build/apps/` and automatically included under `/bin/` when `make image` packs `build/rootfs.bin`.

## App Signing

Delegated app-signing certificates and signed ELF payloads are managed via `tools/app_sign.py`:

```sh
./dyad cert <args...>
./dyad sign-app <args...>
```
