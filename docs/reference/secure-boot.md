# Secure Boot V2 & Flash Encryption

`tools/secure_image.py` signs (and optionally AES-XTS encrypts) a complete 4 MiB Dyad flash image using `espsecure`.

## Partition Layout

| Partition | Offset | Size | Signed | Encrypted (when `--xts-key` set) |
|-----------|--------|------|--------|----------------------------------|
| `stage0` | `0x000000` | `0x010000` (limit `0x00f000`) | RSA-3072 SBv2 | AES-XTS |
| `kernel` | `0x010000` | `0x0c0000` | RSA-3072 SBv2 | AES-XTS |
| `rootfs` | `0x0d0000` | `0x330000` | Optional per-app | AES-XTS (32-byte `0xFF` erased blocks preserved) |

## Signing Keys

- Supports 1 to 3 distinct RSA-3072 private keys in PKCS#1, PKCS#8, or OpenSSH format (encrypted or unencrypted).
- Pass `--key-pass-env <VAR>` in non-interactive environments when a key has a passphrase.
- Pass `--trusted-digest <digest.bin>` once per `--sign-key` to verify each key against a recorded 32-byte SBv2 public-key digest.

## Packaging Examples

Signed + AES-XTS encrypted image (for devices with Secure Boot V2 and Flash Encryption enabled):

```sh
python3 tools/secure_image.py \
  --build build \
  --sign-key /path/to/secure-boot.pem \
  --xts-key /path/to/flash-xts.bin \
  -o build/flash-secure.bin
```

Signed without Flash Encryption:

```sh
python3 tools/secure_image.py \
  --build build \
  --sign-key /path/to/secure-boot.pem \
  --unencrypted \
  -o build/flash-signed.bin
```

Flashing in Secure Download Mode over UART requires `--no-stub`:

```sh
python3 -m esptool --chip esp32s3 -p /dev/ttyUSB0 -b 460800 --no-stub write-flash 0x0 build/flash-secure.bin
```
