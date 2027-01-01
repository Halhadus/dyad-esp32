# Hardware Support

Dyad targets the ESP32-S3 SoC (specifically ESP32-S3FH4R2: dual-core LX7, 4 MiB Quad Flash, 2 MiB Quad PSRAM). See [Drivers & Kernel Layers](reference/drivers.md) for the separation between direct MMIO drivers and stateful policy/ABI layers.

## Core & Memory

| Subsystem | Driver / Source | Key Capabilities |
|-----------|----------------|------------------|
| CPU / SMP | `arch/xtensa/cpu.c`, `context.S` | Dual-core LX7, 40/80/160/240 MHz, FP32 FPU, 128-bit PIE/SIMD |
| Interrupt Matrix | `arch/xtensa/irq.c`, `core/sys_diag.c` | Per-core routing, shared IRQ action chaining across sources, hard-ISR IRAM boundary verifier (`irq_verify_iram_addr()`), dedicated per-core `kworker/0` and `kworker/1` threads with IPI wakeup, running-item guard, overflow retry ring (`WQ_OVF_MAX=8`) drained automatically, single-pass global priority pick, `work_cancel_sync()` (`0`=queued cancel, `1`=started/done, `<0`=timeout), `work_flush_core()`/`work_flush_all()`, overrun & per-worker runtime counters, precise delayed wakeup deadline, threaded IRQ support, storm masking, IRQ stats, `/dev/events` ring, `/proc/health` |
| Cache / MMU | `arch/xtensa/cache.c` | I/D cache sync, writeback/invalidate, flash suspend/resume hooks |
| Debug | `arch/xtensa/debug.c` | Assist Debug stack monitor, IBREAK/DBREAK, `ccount` snapshot |
| Flash / PSRAM | `drivers/flash.c`, `mm/psram.c` | Quad SPI Flash, Quad/Octal PSRAM probing and mapping |
| GDMA | `drivers/gdma.c` | 5 TX / 5 RX channels, IRQs on all 10 channels (`irq_ch=10`), linked-list descriptors, SRAM & PSRAM↔PSRAM self-tests (`m2m_trig=9`), non-blocking async request queue with single-owner state machine (`QUEUED`/`STARTING`/`RUNNING_HW`/`RUNNING_SW`/`DONE`/`CANCELED`), generation-safe request handles, `mm_pin_dma` fail-closed pinning with `kfree()` deferred-free enforcement, unpin-before-callback completion order, `cancel_req` + `active_ch` abort propagation, `owner_rg`-charged worker allocation & cancel+wait teardown in `rgroup_destroy()`/`proc_exit()`, bounded worker re-submission, `async_sync_fallbacks` counter, circular mode, bounce pool, peripheral bindings |

## Communication & Storage Peripherals

| Subsystem | Driver / Source | Key Capabilities |
|-----------|----------------|------------------|
| UART0/1/2 | `drivers/uart.c`, `drivers/comm.c` | Fractional baud, FIFO, RS485, IrDA, loopback, RTS/CTS, autobaud, pattern detect, wakeup, IRQ RX ring |
| UHCI0 | `drivers/uhci.c` | UART↔GDMA DMA framing controller |
| SPI2/SPI3 | `drivers/spi.c` | General-purpose master/slave transactions, multi-CS, Dual/Quad mode flags, GDMA path |
| I2C0/I2C1 | `drivers/comm.c` | Master/slave mode ioctls, 10-bit addressing, glitch filter, open-drain, 9-clock bus recovery |
| RTC I2C | `drivers/i2c_int.c` | Internal analog register access and RTC I2C transfer driver (`DR_RTC_I2C_BASE`) |
| TWAI (CAN 2.0) | `drivers/can.c` | 11/29-bit frames, normal/listen-only/self-test modes, acceptance filter, error counters, bus-off recovery |
| SDMMC | `drivers/sdmmc.c` | Slot 0/1, 1/4/8-bit bus width, command engine, IDMAC descriptor chain, block read/write (`sd0`), CSD v1/v2 capacity |
| USB Serial/JTAG | `drivers/usb_cdc.c` | Console, binary `dyadctl` RPC, UIO |
| USB OTG (FS) | `drivers/usb/otg.c`, `usb_host.c` | TinyUSB device mode (CDC, HID, MSC, Vendor), DWC2 host controller with SRAM/PSRAM DMA address + 4-byte alignment checks, `cache_sync_range` coherence, explicit PID (`SETUP`/`DATA0`/`DATA1`), per-EP data toggle, dynamic `HCTSIZ` packet counts, `actual_len` short-packet reporting, NAK retry + checked channel halt with unhalted channel quarantine (`hc_dirty`), 3-stage control transfers (`usb_host_ctrl_xfer_ex`), dynamic `wTotalLength` config descriptor fetch, interface/endpoint registry, checked `SET_CONFIGURATION`, interrupt IN HID polling helper, boot keyboard & mouse decoders, role-switch ioctl |

## Multimedia, Analog & Control Peripherals

| Subsystem | Driver / Source | Key Capabilities |
|-----------|----------------|------------------|
| I2S0/I2S1 | `drivers/audio.c` | Standard I2S, TDM, PDM TX/RX, 8/16/24/32-bit, I2S0/I2S1 MCLK output, fractional divider, GDMA TX/RX streaming pump, audio mixing and linear resampling |
| LCD/CAM | `drivers/lcd_cam.c` | RGB/8080/6800 LCD and DVP camera modes, 8/16-bit bus, timing/porch/sync config, triple-buffered framebuffer, LCD GDMA TX flush, camera GDMA RX capture, VSYNC IRQ, SIMD RGB565→gray conversion |
| SAR ADC | `drivers/adc.c` | ADC1/ADC2 one-shot 12-bit conversion, attenuation, RTC control, factory eFuse calibration validity flag, continuous digital mode with active GDMA RX capture into timestamped sample ring (`.read`, dropped-sample counter), ESP32-S3 ADC2 DMA errata enforcement (`-EOPNOTSUPP`), Wi-Fi & RNG arbitration |
| Touch Sensor | `drivers/adc.c` | Touch pads 1–14, raw reading, baseline EMA tracking, event ring (`.read`) forwarded to unified input queue, threshold/filter/scan/interrupt ioctls |
| MCPWM0/1 | `drivers/pwm.c` | 3 timers/operators per group, Comparator A/B, dead-time, fault/brake, capture channels, sync, carrier, IRQ hooks |
| LEDC | `drivers/pwm.c` | 8 channels, 4 timers, 1–14-bit resolution, fractional divider, HPOINT/phase, hardware fading |
| Sigma-Delta | `drivers/pwm.c` | 8 modulation channels with prescaler, density, and release |
| PCNT | `drivers/pulse.c` | 4 units, dual-channel (CH0/CH1) routing, quadrature support, limits, glitch filter, threshold/overflow events |
| RMT | `drivers/rmt.c` | TX0 status LED (WS2812B), TX1–3 / RX4–7, carrier modulation, looping, wrap/continuous, CH3 TX & CH7 RX GDMA paths, extended symbol buffers |
| GPIO / IO MUX | `drivers/gpio.c`, `gpio_adv.c` | Dynamic pin ownership, matrix routing, open-drain, RTC GPIO, sleep hold/config, IRQ wakeup |

## Timers, Power, ULP & Security

| Subsystem | Driver / Source | Key Capabilities |
|-----------|----------------|------------------|
| SYSTIMER | `core/time.c` | 1 kHz tick, monotonic clock, high-resolution timers, tickless hooks |
| GPTimer | `drivers/gptimer.c` | TG0/TG1 timers 0–1 (4× 54-bit), prescaler, auto-reload, alarm IRQs and event wait |
| Watchdogs / Brownout | `drivers/wdt.c`, `brownout.c`, `rtc.c` | MWDT0/1, RWDT, SWD, XTAL32K WDT, brownout detector, reset reasons |
| Power Management | `core/power.c`, `runtime_pm.c` | 40/80/160/240 MHz DFS, 6 governors (`loadutil` etc.), 24 peripheral clocks, automatic C-state break-even selector (`C0`–`C8`), latency QoS, global PM transition lock (`pm_in_transition`), GDMA + running-work + block-queue-drained sleep admission, `CONFIG_AUTO_CORE_PARK` automatic AP core parking/unparking guarded by pending/running workqueue, pinned sleeping/blocked user threads, and RT deadlines (with automatic unpark on CPU1 work submission), EXT0 GPIO wakeup (`power_set_wakeup_gpio()`), deep-sleep boot restore (`DYD8` + RTC store), transactional `proc_freeze_all_wait()` → `dm_suspend_all()` rollback → sleep → checked `dm_resume_all()` orchestration, `rgroup` power-budget cap, energy estimation & EAS |
| ULP | `drivers/ulp.c` | ULP-RISC-V and ULP-FSM selection, program load/start/stop, CPU↔ULP mailbox, assembled ULP-FSM sensor-poll runtime (`ADC`, `RTC_GPIO` `REG_RD`, and `RTC_I2C` `I2C_RD` opcodes, threshold jump, `WAKE`, `HALT`) with pre-enable instruction/bounds/`HALT` verifier (`ulp_verify_fsm_prog()`) |
| Crypto | `aes.c`, `sha.c`, `rsa.c`, `hmac.c`, `ds.c`, `core/crypto_svc.c` | AES-128/256 (locked DMA dispatch for ECB/CBC/CTR/OFB/CFB128/CFB8 + HW AES-CTR / SW GHASH GCM), SHA-1/224/256/384/512/512-224/512-256 (all-mode DMA dispatch with continuation), RSA up to 4096-bit, HMAC-SHA256, Digital Signature, SW fallback, non-exportable key slots, `explicit_bzero` audit + PID cleanup, SHA-256 CSPRNG forward-secret entropy pool, `.rtc_noinit` anti-rollback tracker |
| RNG | `drivers/rng.c` | Hardware TRNG, SAR ADC + RF analog entropy arbitration, fail-closed NIST SP 800-90B RCT/APT health checks, SHA-256 conditioning, active source reporting (`RF+SAR` / `SAR-only` / `unavailable`) |
| eFuse | `drivers/efuse.c` | Read-only decoding (MAC, Secure Boot, Flash Encryption, keys metadata, ESP32-S3 chip revision & shared errata flags `efuse_get_chip_rev()`/`efuse_errata_flags()`) |
| Wireless Radio | `drivers/radio.c`, `drivers/wifi_ble_abi.c` | Power control, clock gating, calibration state, coexistence hooks, ADC2/RNG RF arbitration, entropy feed, software loopback, pluggable backend registry (`radio_register_backend()`/`radio_unregister_backend()`), versioned `wireless_ext_ops` ABI with inflight refcount & state-on-success semantics, and PSRAM/heap firmware staging (`DYAD_RADIO_LOAD_FW` / `DYAD_RADIO_UNLOAD_FW` with CRC32 validation) |

## Hardware & Firmware Boundaries

- Higher-level network stacks, wireless authentication daemons, and application-specific protocols run in userspace.
- Features absent from ESP32-S3 silicon are out of scope: FP64 hardware FPU, Bluetooth Classic, 5 GHz Wi-Fi, CAN FD, native analog DAC, USB High-Speed (480 Mbps), native Ethernet MAC, APLL, dedicated GPU/NPU, and a full virtual-memory MMU.
- Wi-Fi 802.11 and Bluetooth LE MAC/PHY operation require external RF firmware and a registered backend via `DYAD_RADIO_LOAD_FW`, `radio_register_backend()`, and `wl_register_ops()`. Without an active backend, `tx_rx_ready` remains `0` and over-the-air TX returns `-EOPNOTSUPP`.
- World 1 defaults off (`CONFIG_WORLD1=0`); enable with `./dyad build EXTRA_CFLAGS=-DCONFIG_WORLD1=1`. `arch_world_init()` verifies PMS/WCL register readback and rolls back cleanly (`-ENODEV`) when PMS registers are unavailable.
- AES-GCM uses hardware AES-CTR block acceleration paired with software GHASH.
- Physical ESP32-S3FH4R2 hardware verification items: GDMA transfer timing, USB Host enumeration with physical FS/LS devices, I2S continuous streaming, LCD/CAM signal timing, Octal PSRAM (on S3R8/S3R16 variants), deep-sleep current draw, and World 1 PMS enforcement.
