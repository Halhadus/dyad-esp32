# Security Policy

## Supported Versions

| Version | Supported |
|---------|-----------|
| `0.9.x` | Yes |
| `< 0.9.0` | No |

## Reporting a Vulnerability

Please do **not** open a public GitHub issue for security vulnerabilities.
Instead, use GitHub Security Advisories (Private Vulnerability Reporting) on this repository if enabled, or contact the repository maintainer directly.

Include:
- Affected version and commit hash
- Component (e.g., `stage0`, `kernel/sched/syscall.c`, `kernel/drivers/aes.c`, `tools/secure_image.py`)
- Minimal reproduction steps (host test, QEMU command, or hardware configuration)
- Impact assessment

## Security Notes

- **Never commit secrets**: keep RSA-3072 Secure Boot V2 private keys, delegated app-signing keys, and Flash Encryption AES-XTS keys outside the repository.
- **Hardware validation**: cryptographic, PMS/World 1, Secure Boot V2, and Flash Encryption paths must be verified on physical ESP32-S3 silicon before production deployment.
- **TRNG entropy**: `drivers/rng.c` fails closed when health checks (RCT/APT) fail and reports the active entropy source (`RF+SAR`, `SAR-only`, or `unavailable`).
- **Wireless firmware**: external RF firmware blobs loaded via `DYAD_RADIO_LOAD_FW` are validated with CRC32 before staging; treat untrusted blobs accordingly.
