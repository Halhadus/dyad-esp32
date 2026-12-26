# Userspace

Dyad loads freestanding ELF32 (`EM_XTENSA = 94`) executables stored in LittleFS (typically under `/bin/`).

## Execution Model

- Programs run on either Core 0 or Core 1 as scheduled threads within a process context.
- Processes own their file descriptors, heap (`brk` / `mmap`), local memory regions (`SYS_region_*`), and threads (`SYS_thread_create`, `SYS_thread_join`).
- Standard entry is provided by `sdk/crt0.S`, which invokes `main(int argc, char **argv)` and forwards the return value to `SYS_exit`.
- Protected apps can be verified against eFuse-anchored Secure Boot V2 trust or a delegated app-signing certificate (`tools/app_sign.py`).
- There is no dynamic shared library linker, init system, or multi-user UID/GID layer; applications are statically linked against `libdyad.a`.

## Included Sample Applications

Built automatically into `build/apps/` and packed into `rootfs.bin`:

- `hello.elf`, `protected-hello.elf` — minimal syscall and protected execution probes
- `smp_bench.elf` — dual-core SMP scheduling and multithreading benchmark
- `dyad_bench.elf`, `dyad_bench_hw.elf` — core kernel and peripheral benchmarks
- `led_demo.elf`, `uio_led.elf` — GPIO/RMT status LED and UIO example
- `rng_demo.elf`, `crypto_test.elf`, `crypto_ext.elf` — TRNG, AES, SHA, RSA, HMAC, and DS tests
- `sensors_pm_demo.elf`, `timers_pwm_demo.elf`, `comm_demo.elf`, `dsp_demo.elf`, `fs_demo.elf`, `hw_probe.elf`
- `region_probe.elf`, `checkpoint_probe.elf`, `preempt-a.elf`, `preempt-b.elf`

## Autostart (`/etc/autostart`)

After mounting LittleFS at `/`, the kernel optionally reads `/etc/autostart` (skipped when GPIO0 safe mode is active). Each non-empty line not starting with `#` specifies an absolute ELF path (max 16 entries, 95 chars/line), with an optional trailing `&` to launch in the background:

```text
# Optional boot-time programs
/bin/hello.elf
/bin/led_demo.elf &
```

You can also trigger `/etc/autostart` (or another path) manually from `dyadsh` with `autostart [path]`.

## Host Control

`tools/dyadctl.py` speaks framed CRC16-CCITT RPC over UART0 or USB Serial/JTAG (`./dyad ctl ...`) to query system info, upload/download files, spawn processes, wait for completion, and control power settings.
