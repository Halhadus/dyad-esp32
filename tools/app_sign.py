#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Generate an eFuse-anchored app-signing certificate and sign Dyad ELF binaries.

Trust chain:
  1. `cert`: signs an app-signing RSA-3072 public-key digest with the board's
     Secure Boot V2 root key (producing /etc/app_cert.bin, 8192 bytes).
  2. `sign-app`: signs an ELF binary with the separate app-signing RSA-3072 key
     (producing a signed ELF with a trailing SBv2 signature sector + 16-byte footer).

Both keys may be PKCS#1, PKCS#8, or OpenSSH RSA-3072 private keys (optionally
passphrase-protected).
"""
import argparse
import os
from pathlib import Path
import struct
import subprocess
import sys
from tempfile import TemporaryDirectory

sys.path.insert(0, str(Path(__file__).resolve().parent))
import secure_image

CERT_MAGIC = 0x43504144  # "DAPC"
CERT_VER = 1
SIG_MAGIC = 0x53415944   # "DYAS"
SIG_VER = 1
SECTOR = 4096


def _sbv2_digest(pem_path: Path, tmp: Path, tag: str) -> bytes:
    out = tmp / f"{tag}_digest.bin"
    secure_image.espsecure("digest-sbv2-public-key", "--keyfile", pem_path, "--output", out)
    digest = out.read_bytes()
    if len(digest) != 32:
        raise ValueError("unexpected SBv2 digest length")
    return digest


def _sign_sector(payload_path: Path, key_path: Path, tmp: Path, tag: str) -> bytes:
    out = tmp / f"{tag}.signed"
    secure_image.espsecure("sign-data", "--version", 2, "--output", out, payload_path, "--keyfile", key_path)
    secure_image.espsecure("verify-signature", "--version", 2, out, "--keyfile", key_path)
    data = out.read_bytes()
    if len(data) < SECTOR * 2 or len(data) % SECTOR != 0:
        raise ValueError("unexpected signed data alignment")
    if data[-SECTOR:][:2] != b"\xe7\x02":
        raise ValueError("missing RSA-3072 Secure Boot V2 signature block")
    return data


def cmd_cert(args) -> None:
    tmp_parent = Path(os.environ.get("DYAD_WORKSPACE", "")) / "env/tmp"
    tmp_root = tmp_parent if tmp_parent.is_dir() else args.output.parent
    args.output.parent.mkdir(parents=True, exist_ok=True)
    temp_keys = []
    with TemporaryDirectory(prefix="dyad-cert-", dir=tmp_root) as folder:
        tmp = Path(folder)
        os.chmod(tmp, 0o700)
        try:
            root_pem = secure_image.prepare_signing_key(args.root_key, tmp, 0, args.root_pass_env)
            if root_pem.parent == tmp:
                temp_keys.append(root_pem)
            app_pem = secure_image.prepare_signing_key(args.app_key, tmp, 1, args.app_pass_env)
            if app_pem.parent == tmp:
                temp_keys.append(app_pem)
            app_digest = _sbv2_digest(app_pem, tmp, "app")
            body = struct.pack("<IIII", CERT_MAGIC, CERT_VER, 0, 0) + app_digest
            body_padded = body.ljust(SECTOR, b"\x00")
            body_path = tmp / "cert_body.bin"
            body_path.write_bytes(body_padded)
            signed = _sign_sector(body_path, root_pem, tmp, "cert")
            if len(signed) != SECTOR * 2:
                raise ValueError("unexpected certificate size")
            args.output.write_bytes(signed)
            print(f"Wrote {args.output} ({len(signed)} bytes, app key digest {app_digest.hex()}).")
        finally:
            for k in temp_keys:
                secure_image._wipe_file(k)


def cmd_sign_app(args) -> None:
    elf = args.elf.read_bytes()
    if elf[:4] != b"\x7fELF":
        raise ValueError(f"{args.elf} is not an ELF file")
    tmp_parent = Path(os.environ.get("DYAD_WORKSPACE", "")) / "env/tmp"
    tmp_root = tmp_parent if tmp_parent.is_dir() else args.output.parent
    args.output.parent.mkdir(parents=True, exist_ok=True)
    temp_keys = []
    with TemporaryDirectory(prefix="dyad-app-", dir=tmp_root) as folder:
        tmp = Path(folder)
        os.chmod(tmp, 0o700)
        try:
            app_pem = secure_image.prepare_signing_key(args.app_key, tmp, 0, args.app_pass_env)
            if app_pem.parent == tmp:
                temp_keys.append(app_pem)
            pad_len = (SECTOR - (len(elf) % SECTOR)) % SECTOR
            padded_elf = elf + (b"\x00" * pad_len)
            padded_path = tmp / "app_padded.bin"
            padded_path.write_bytes(padded_elf)
            signed = _sign_sector(padded_path, app_pem, tmp, "app")
            sig_sector = signed[-SECTOR:]
            footer = struct.pack("<IIII", SIG_MAGIC, SIG_VER, len(elf), 0)
            result = padded_elf + sig_sector + footer
            args.output.write_bytes(result)
            print(f"Wrote {args.output} ({len(result)} bytes; padded={len(padded_elf)} elf={len(elf)} + sig={SECTOR} + footer=16).")
        finally:
            for k in temp_keys:
                secure_image._wipe_file(k)


def main() -> None:
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = p.add_subparsers(dest="cmd", required=True)

    c = sub.add_parser("cert", help="Create /etc/app_cert.bin signed by the SBv2 root key")
    c.add_argument("--root-key", type=Path, required=True)
    c.add_argument("--app-key", type=Path, required=True)
    c.add_argument("--root-pass-env", default=None)
    c.add_argument("--app-pass-env", default=None)
    c.add_argument("-o", "--output", type=Path, required=True)

    s = sub.add_parser("sign-app", help="Sign an ELF binary with the delegated app-signing key")
    s.add_argument("--app-key", type=Path, required=True)
    s.add_argument("--app-pass-env", default=None)
    s.add_argument("elf", type=Path)
    s.add_argument("-o", "--output", type=Path, required=True)

    args = p.parse_args()
    try:
        if args.cmd == "cert":
            cmd_cert(args)
        else:
            cmd_sign_app(args)
    except (OSError, ValueError, subprocess.CalledProcessError) as exc:
        p.exit(1, f"app-sign: {exc}\n")


if __name__ == "__main__":
    main()
