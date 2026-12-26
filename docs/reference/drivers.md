# Drivers & Kernel Layers

Dyad separates direct ESP32-S3 hardware drivers from higher-level stateful policy, accounting, and ABI layers.

## 1. Direct Hardware MMIO Drivers (`kernel/drivers/`, `kernel/arch/xtensa/`)

These modules access ESP32-S3 peripherals, clocks, interrupts, and memory directly:

- **Core/Arch:** `cpu.c` (dual-core SMP, IPI, generation-guarded `smp_park_ap`), `irq.c` (interrupt matrix, per-core `kworker/0..1`, storm masking), `cache.c`, `debug.c`, `pms.c`, `dsp.c`
- **DMA & Memory:** `gdma.c` (5 TX / 5 RX channels, all 10 direction IRQs, async queue with waiter-counted slot reuse, per-channel peripheral mask tracking), `flash.c`, `psram.c`
- **Buses & Storage:** `uart.c`, `uhci.c`, `spi.c`, `comm.c` (I2C0/1 with per-bus non-blocking wait), `i2c_int.c`, `can.c`, `sdmmc.c`, `usb_cdc.c`, `usb/otg.c`, `usb/usb_host.c`
- **Multimedia & Analog:** `audio.c` (I2S0/1), `lcd_cam.c`, `adc.c` (SAR ADC + touch pads 1–14), `pwm.c` (MCPWM/LEDC/SDM), `pulse.c` (PCNT), `rmt.c`, `gpio.c`, `gpio_adv.c`
- **Timers, Power & ULP:** `gptimer.c`, `wdt.c`, `brownout.c`, `rtc.c`, `ulp.c`
- **Security & Radio:** `aes.c`, `sha.c`, `rsa.c`, `hmac.c`, `ds.c`, `rng.c`, `efuse.c`, `radio.c`, `wifi_ble_abi.c`, `uio.c`

Top-half ISRs that execute while flash cache may be unavailable are placed in `.iram1.text`. Driver `ioctl` handlers reside in `XIP_TEXT` (`.flash.text`) to preserve internal IRAM.

## 2. Stateful Software ABI / Policy / Accounting Layers (`kernel/core/`)

The XIP-placed `hw_*.c` and `rt_sync.c` modules (`hw_obj.c`, `hw_bus.c`, `hw_busext.c`, `hw_ctl.c`, `hw_crypto.c`, `hw_ioext.c`, `hw_media.c`, `hw_periph.c`, `hw_pwr.c`, `hw_sec.c`, `hw_abi9.c`, `hw_pipe.c`, `hw_session.c`, `rt_sync.c`) provide flat, pointer-free `/dev/*` ioctl contracts, resource accounting, lazy-allocated state tracking, ownership validation, and teardown hooks on `proc_exit`/`proc_kill`.

These modules do **not** perform direct MMIO register access themselves; hardware register programming lives exclusively in the drivers listed in section 1.

## 3. Silicon Verification Status

All drivers compile cleanly and pass host unit tests plus QEMU dual-core boot checks where emulated peripherals exist. The following require physical ESP32-S3 hardware validation:

- GDMA PSRAM↔PSRAM and 10 peripheral DMA paths
- Quad/Octal PSRAM timing and heap region 1 margin (`0x3fcefc00` vs. ROM symbols)
- Physical USB Host/OTG enumeration and PHY signal integrity
- I2S continuous streaming, LCD/CAM frame timing, SDMMC, and TWAI bus timing
- Deep-sleep `C6`/`C8` current draw and wakeup timing
- Secure Boot V2, Flash Encryption, and World 1 PMS enforcement
- External Wi-Fi/BLE RF firmware blob + backend integration
