#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
import argparse, subprocess, sys
from pathlib import Path
from tempfile import TemporaryDirectory

def crc16_ccitt(data: bytes, crc: int = 0) -> int:
    for b in data:
        crc ^= b << 8
        for _ in range(8):
            crc = ((crc << 1) ^ 0x1021) & 0xffff if crc & 0x8000 else (crc << 1) & 0xffff
    return crc

def build_esp_image(elf: Path, out: Path, flash_size: str = "4MB"):
    cmd = [sys.executable, "-m", "esptool", "--chip", "esp32s3", "elf2image",
           "--flash-mode", "dio", "--flash-freq", "80m", "--flash-size", flash_size,
           "-o", str(out), str(elf)]
    print("+", " ".join(cmd))
    subprocess.run(cmd, check=True)

def main():
    p = argparse.ArgumentParser(description="Package/sign/pre-encrypt dyad images for ESP32-S3")
    p.add_argument("elf", type=Path)
    p.add_argument("-o", "--output", type=Path, required=True)
    p.add_argument("--sign-key", type=Path, help="RSA-3072 PEM for Secure Boot V2")
    p.add_argument("--xts-key", type=Path, help="32- or 64-byte XTS-AES keyfile for pre-encryption")
    p.add_argument("--address", default="0x0", help="Target flash offset for XTS encryption")
    a = p.parse_args()

    a.output.parent.mkdir(parents=True, exist_ok=True)
    with TemporaryDirectory(prefix="dyad-img-", dir=a.output.parent) as folder:
        tmp_dir = Path(folder)
        tmp = tmp_dir / "plain.bin"
        build_esp_image(a.elf, tmp)
        cur = tmp

        if a.sign_key:
            signed = tmp_dir / "signed.bin"
            cmd = [sys.executable, "-m", "espsecure", "sign-data", "--version", "2",
                   "--output", str(signed), str(cur), "--keyfile", str(a.sign_key)]
            print("+", " ".join(cmd))
            subprocess.run(cmd, check=True)
            cur = signed

        if a.xts_key:
            enc = tmp_dir / "encrypted.bin"
            cmd = [sys.executable, "-m", "espsecure", "encrypt-flash-data", "--aes-xts",
                   "--address", a.address, "--output", str(enc), str(cur),
                   "--keyfile", str(a.xts_key)]
            print("+", " ".join(cmd))
            subprocess.run(cmd, check=True)
            enc.replace(a.output)
        else:
            cur.replace(a.output)

    print("Wrote:", a.output, f"({a.output.stat().st_size} bytes)")

if __name__ == "__main__":
    main()
