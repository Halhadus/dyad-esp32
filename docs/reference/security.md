# Security

Dyad includes hardware-backed security primitives exposed by the ESP32-S3:

## Hardware Randomness

- `drivers/rng.c` collects entropy from the hardware TRNG and SAR ADC, applies NIST SP 800-90B Repetition Count (RCT) and Adaptive Proportion (APT) health checks, and conditions output with SHA-256.
- Optional radio entropy feeding hooks into `rng_feed_entropy()` when wireless blocks are active.

## Cryptographic Accelerators

- `drivers/aes.c` — AES-128/256 (ECB, CBC, CTR, OFB, CFB8, CFB128, GCM)
- `drivers/sha.c` — SHA-1, SHA-224, SHA-256, SHA-384, SHA-512, SHA-512/224, SHA-512/256 streaming
- `drivers/rsa.c` — large-integer modular arithmetic and exponentiation up to 4096-bit
- `drivers/hmac.c` — HMAC-SHA256 with eFuse-backed keys
- `drivers/ds.c` — Digital Signature peripheral backend

## eFuse & Isolation

- `drivers/efuse.c` is strictly read-only, decoding chip MAC, Secure Boot V2 state, Flash Encryption state, and key slot metadata.
- `arch/xtensa/pms.c` integrates Permission Management System and optional World Controller support. When World 1 hardware registers are unavailable (e.g., on QEMU), World 1 launch fails closed.
- Kernel crash dumps and log tails persist across soft resets inside CRC32-protected RTC NOINIT memory.
