# Shell & Procfs

`dyadsh` runs over UART0 (and USB Serial/JTAG when enabled) at 115200 baud and coexists cleanly with binary `dyadctl` RPC frames on the same port.

## Shell Commands

### System & Diagnostics
- `help`, `clear`, `uname`, `uptime`, `mem` / `free`, `df`, `ps`, `reboot`
- `log` — dump ring buffer, `log mode <quiet|normal|verbose|debug|trace>`, `log level <n>`, `log subsys <name> <0|1>`, `log stats`
- `trace` — inspect/toggle/clear kernel trace ring
- `irq`, `dma`, `accel`, `rgroup`, `qos`, `sched`, `lock`, `blk`, `ipc`, `zones`, `mounts`, `devices`, `perf`
- `crash`, `bootinfo`, `autostart`, `selftest`, `bench`

### Filesystem & Processes
- `pwd`, `cd`, `ls`, `cat`, `echo`, `touch`, `cp`, `mv`, `rm`, `mkdir`, `rmdir`, `stat`, `hexdump`
- `exec` / `run`, `kill`
- `autostart [path]` (defaults to `/etc/autostart`)
- `update kernel <path> --confirm`, `update stage0 <path> --confirm`

### Hardware & Power
- `pm` — CPU clock frequency, governor (`performance`, `powersave`, `ondemand`, `conservative`, `loadutil`, `userspace`), peripheral clock gating
- `sleep` — sleep state control
- `dev`, `pin`, `gpio`, `led`, `btn`, `temp`, `rng`, `adc`, `i2c`
- `radio` (`caps`, `on`, `mode`, `tx`, `rx`, `off`), `usb`, `efuse`, `dsp` (`bench`), `dbg`, `cache`, `wdt`, `timer`

## `/proc` Entries

`cat /proc/<entry>` exposes read-only kernel diagnostics:

- `version`, `meminfo`, `cpuinfo`, `uptime`, `last_panic`
- `heap`, `slab`, `zones`, `ps`
- `log`, `trace`, `stats`, `irqs`, `locks`
- `dma`, `accel`, `rgroups`, `qos`, `timers`
- `devices`, `buses`, `pm`, `thermal`, `ipc`, `blk`, `mounts`
