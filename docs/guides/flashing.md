# Flashing & Updates

## Initial Flash

Build `build/flash.bin` and flash it to an ESP32-S3 over USB Serial/JTAG or UART:

```sh
./dyad build
./dyad flash /dev/ttyACM0
```

Or using `esptool` directly:

```sh
python3 -m esptool --chip esp32s3 -p /dev/ttyACM0 -b 460800 \
  write-flash 0x0 build/flash.bin
```

For Secure Boot V2 + Flash Encryption devices in Secure Download Mode, see [Secure Boot & Flash Encryption](../reference/secure-boot.md) and pass `--no-stub`.

## Serial Console

```sh
./dyad console /dev/ttyACM0 115200
```

`dyadsh` and binary `dyadctl` RPC frames share the same UART0 or USB Serial/JTAG link cleanly.

## In-Field Kernel & Bootloader Updates

To keep maximum flash space available for `rootfs` on 4 MiB devices, Dyad stores a single kernel partition at `0x010000` (768 KiB) alongside `stage0` at `0x000000`. Both in-place update commands verify the image header, RSA-3072 signature (when Secure Boot V2 is enabled), and SHA-256 readback, and require explicit `--confirm`.

From `dyadsh`:

```text
bootinfo                                 # Inspect kernel address, stage0 version, and boot flags
update kernel /tmp/kernel.bin --confirm  # Write kernel at 0x010000 and verify SHA-256
update stage0 /tmp/stage0.bin --confirm  # Write stage0 at 0x000000 and verify SHA-256
```

Uploading an image over serial from the host:

```sh
./dyad ctl --port /dev/ttyACM0 put build/kernel-image.bin /tmp/kernel.bin
```

On Flash Encryption-enabled devices, update firmware via Secure Download Mode instead of in-place writes.
