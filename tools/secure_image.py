#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Sign (and optionally AES-XTS encrypt) a 4 MiB Dyad flash image.

Accepts 1 to 3 RSA-3072 private keys in PKCS#1, PKCS#8, or OpenSSH format
(with or without a passphrase). Optional --trusted-digest files verify each
key against a recorded 32-byte Secure Boot V2 public-key digest.
"""
import argparse
import getpass
import hmac
import os
from pathlib import Path
import shutil
import subprocess
import sys
from tempfile import TemporaryDirectory

FLASH_SIZE = 0x400000
STAGE0_LIMIT = 0xF000
ROOT_OFFSET = 0x0D0000
KERNEL_OFFSET = 0x010000
KERNEL_SIZE = 0x0C0000
SECTOR = 0x1000
MAX_SIGNERS = 3
MMU_PAGE = 0x10000


def espsecure(*args):
    subprocess.run([sys.executable, "-m", "espsecure", *map(str, args)], check=True)


def _is_openssh_key(raw: bytes) -> bool:
    return b"BEGIN OPENSSH PRIVATE KEY" in raw


def _is_encrypted_pem(raw: bytes) -> bool:
    return (
        b"ENCRYPTED PRIVATE KEY" in raw
        or b"Proc-Type: 4,ENCRYPTED" in raw
        or b"DEK-Info:" in raw
    )


def _wipe_file(path: Path) -> None:
    try:
        size = path.stat().st_size
        if size > 0:
            with open(path, "r+b", buffering=0) as f:
                f.write(b"\x00" * size)
                f.flush()
                os.fsync(f.fileno())
    except OSError:
        pass
    try:
        path.unlink(missing_ok=True)
    except OSError:
        pass


def _write_private_file(path: Path, data: bytes) -> None:
    fd = os.open(path, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600)
    try:
        with os.fdopen(fd, "wb") as f:
            f.write(data)
            f.flush()
            os.fsync(f.fileno())
    except BaseException:
        _wipe_file(path)
        raise


def _resolve_password(key_path: Path, pass_env: str | None) -> bytes | None:
    if pass_env:
        val = os.environ.get(pass_env)
        if val is None:
            raise ValueError(f"environment variable {pass_env!r} is not set for {key_path}")
        return val.encode("utf-8")
    if sys.stdin.isatty():
        return getpass.getpass(f"Passphrase for {key_path}: ").encode("utf-8")
    return None


def _convert_openssh_fallback(key_path: Path, tmp: Path, index: int, password: bytes | None) -> Path:
    """Fallback when cryptography lacks bcrypt for encrypted OpenSSH keys."""
    out_pem = tmp / f"conv_{index}.pem"
    openssl = shutil.which("openssl")
    if openssl:
        env = dict(os.environ)
        cmd = [openssl, "pkey", "-in", str(key_path), "-out", str(out_pem)]
        if password is not None:
            env["_DYAD_KEY_PASS"] = password.decode("utf-8")
            cmd.extend(["-passin", "env:_DYAD_KEY_PASS"])
        res = subprocess.run(cmd, env=env, capture_output=True, text=True)
        if res.returncode == 0 and out_pem.is_file():
            os.chmod(out_pem, 0o600)
            return out_pem
        _wipe_file(out_pem)

    ssh_keygen = shutil.which("ssh-keygen")
    if ssh_keygen and password is not None:
        copy = tmp / f"copy_{index}.key"
        _write_private_file(copy, key_path.read_bytes())
        try:
            res = subprocess.run(
                [ssh_keygen, "-q", "-p", "-m", "PEM", "-P", password.decode("utf-8"), "-N", "", "-f", str(copy)],
                capture_output=True,
                text=True,
            )
            if res.returncode != 0:
                raise ValueError(f"cannot decrypt OpenSSH key {key_path}: check passphrase")
            return copy
        except BaseException:
            _wipe_file(copy)
            raise

    raise ValueError(
        f"cannot decrypt OpenSSH key {key_path}: install bcrypt (pip install bcrypt) or ensure openssl supports it"
    )


def prepare_signing_key(key_path: Path, tmp: Path, index: int, pass_env: str | None = None) -> Path:
    """Load an RSA-3072 private key (PKCS#1, PKCS#8, or OpenSSH) into a 0600 PKCS#1 PEM in tmp."""
    raw = key_path.read_bytes()
    is_ssh = _is_openssh_key(raw)
    is_enc_pem = _is_encrypted_pem(raw)

    try:
        from cryptography.exceptions import UnsupportedAlgorithm
        from cryptography.hazmat.primitives import serialization
        from cryptography.hazmat.primitives.asymmetric import rsa
    except ImportError as exc:
        if is_ssh or is_enc_pem:
            raise ValueError("cryptography package is required for OpenSSH or encrypted keys") from exc
        return key_path

    password = _resolve_password(key_path, pass_env) if (is_ssh or is_enc_pem) else None
    priv = None
    conv_file: Path | None = None

    if is_ssh:
        try:
            priv = serialization.load_ssh_private_key(raw, password=password)
        except TypeError:
            if password is None:
                password = _resolve_password(key_path, pass_env)
            if password is None:
                raise ValueError(f"key {key_path} is encrypted; pass --key-pass-env <VAR> in non-interactive mode")
            try:
                priv = serialization.load_ssh_private_key(raw, password=password)
            except UnsupportedAlgorithm:
                conv_file = _convert_openssh_fallback(key_path, tmp, index, password)
        except UnsupportedAlgorithm:
            if password is None and not sys.stdin.isatty():
                raise ValueError(f"key {key_path} requires bcrypt or --key-pass-env <VAR>")
            conv_file = _convert_openssh_fallback(key_path, tmp, index, password)
        except ValueError as exc:
            raise ValueError(f"cannot decrypt or parse OpenSSH key {key_path}: {exc}") from exc
    else:
        if is_enc_pem and password is None:
            raise ValueError(f"key {key_path} is encrypted; pass --key-pass-env <VAR> in non-interactive mode")
        try:
            priv = serialization.load_pem_private_key(raw, password=password)
        except TypeError as exc:
            raise ValueError(f"key {key_path} requires a passphrase or has an invalid encoding") from exc
        except ValueError as exc:
            raise ValueError(f"cannot decrypt or parse private key {key_path}: {exc}") from exc

    if conv_file is not None:
        try:
            priv = serialization.load_pem_private_key(conv_file.read_bytes(), password=None)
        finally:
            _wipe_file(conv_file)

    if not isinstance(priv, rsa.RSAPrivateKey) or priv.key_size != 3072:
        raise ValueError(f"key {key_path} must be an RSA-3072 private key for ESP32-S3 Secure Boot V2")

    out_pem = tmp / f"signer_{index}.pem"
    pem_bytes = priv.private_bytes(
        encoding=serialization.Encoding.PEM,
        format=serialization.PrivateFormat.TraditionalOpenSSL,
        encryption_algorithm=serialization.NoEncryption(),
    )
    _write_private_file(out_pem, pem_bytes)
    return out_pem


def sign(source: Path, target: Path, keys: list[Path], limit: int) -> bytes:
    if not keys or len(keys) > MAX_SIGNERS:
        raise ValueError(f"expected between 1 and {MAX_SIGNERS} signing keys")
    espsecure("sign-data", "--version", 2, "--output", target, source, "--keyfile", keys[0])
    for k in keys[1:]:
        nxt = target.with_suffix(".next")
        espsecure(
            "sign-data", "--version", 2, "--append-signatures",
            "--output", nxt, target, "--keyfile", k,
        )
        nxt.replace(target)
    for k in keys:
        espsecure("verify-signature", "--version", 2, target, "--keyfile", k)
    signed = target.read_bytes()
    if not signed or len(signed) % SECTOR or len(signed) > limit:
        raise ValueError(f"{source.name} ({len(signed)} bytes) does not fit in its {limit}-byte signed partition")
    sig_sector = signed[-SECTOR:]
    for sidx in range(len(keys)):
        block = sig_sector[sidx * 1216 : (sidx + 1) * 1216]
        if block[:2] != b"\xe7\x02":
            raise ValueError(f"{source.name} signature block {sidx} is not an RSA-3072 Secure Boot V2 block")
    return signed


def package(
    build: Path,
    sign_keys: list[Path],
    digests: list[bytes] | None,
    xts: Path | None,
    out: Path,
    pass_envs: list[str] | None = None,
) -> None:
    if digests is not None and len(sign_keys) != len(digests):
        raise ValueError("number of --trusted-digest arguments must match --sign-key")
    if not 1 <= len(sign_keys) <= MAX_SIGNERS:
        raise ValueError(f"between 1 and {MAX_SIGNERS} signing keys are supported")
    kernel_size = (build / "kernel-image.bin").stat().st_size
    if not kernel_size or kernel_size % MMU_PAGE or kernel_size + SECTOR > KERNEL_SIZE:
        raise ValueError("kernel needs 64 KiB secure padding and room for the signature sector; rebuild with ./dyad build")
    root_path = build / "rootfs.bin"
    root = root_path.read_bytes()
    if len(root) != FLASH_SIZE - ROOT_OFFSET:
        raise ValueError("unexpected root filesystem size")

    out.parent.mkdir(parents=True, exist_ok=True)
    tmp_parent = Path(os.environ.get("DYAD_WORKSPACE", "")) / "env/tmp"
    tmp_root = tmp_parent if tmp_parent.is_dir() else out.parent
    resolved_keys: list[Path] = []
    temp_keys: list[Path] = []
    with TemporaryDirectory(prefix="dyad-sign-", dir=tmp_root) as folder:
        tmp = Path(folder)
        os.chmod(tmp, 0o700)
        try:
            seen_digests: set[bytes] = set()
            for idx, key_path in enumerate(sign_keys):
                pass_env = None
                if pass_envs:
                    pass_env = pass_envs[idx] if idx < len(pass_envs) else pass_envs[-1]
                prep = prepare_signing_key(key_path, tmp, idx, pass_env)
                resolved_keys.append(prep)
                if prep.parent == tmp:
                    temp_keys.append(prep)
                actual = tmp / f"digest_{idx}.bin"
                espsecure("digest-sbv2-public-key", "--keyfile", prep, "--output", actual)
                actual_bytes = actual.read_bytes()
                if digests is not None:
                    if not hmac.compare_digest(actual_bytes, digests[idx]):
                        raise ValueError(f"signing key {key_path} does not match its trusted public-key digest")
                else:
                    print(f"Signer {idx} SBv2 digest: {actual_bytes.hex()}")
                if actual_bytes in seen_digests:
                    raise ValueError("duplicate signing key supplied; each Secure Boot V2 signer must be distinct")
                seen_digests.add(actual_bytes)

            stage = tmp / "stage0.signed.bin"
            boot = sign(build / "stage0-image.bin", stage, resolved_keys, STAGE0_LIMIT)
            kernel = tmp / "kernel.signed.bin"
            app = sign(build / "kernel-image.bin", kernel, resolved_keys, KERNEL_SIZE)
            image = bytearray(b"\xff" * FLASH_SIZE)
            for address, name, data in (
                (0, stage, boot),
                (KERNEL_OFFSET, kernel, app),
                (ROOT_OFFSET, root_path, root),
            ):
                if xts is not None:
                    encrypted = tmp / "encrypted.bin"
                    espsecure(
                        "encrypt-flash-data",
                        "--aes-xts",
                        "--address",
                        hex(address),
                        "--output",
                        encrypted,
                        name,
                        "--keyfile",
                        xts,
                    )
                    cipher = bytearray(encrypted.read_bytes())
                    if len(cipher) != len(data):
                        raise ValueError("unexpected encrypted length")
                    if address == ROOT_OFFSET:
                        erased = b"\xff" * 32
                        for offset in range(0, len(data), len(erased)):
                            if data[offset:offset + len(erased)] == erased:
                                cipher[offset:offset + len(erased)] = erased
                    data = cipher
                    encrypted.unlink()
                image[address:address + len(data)] = data
            # Atomic publication must use a temporary file on the output filesystem.
            # DYAD_WORKSPACE can be on a different mount.
            with TemporaryDirectory(prefix=".dyad-image-", dir=out.parent) as publish:
                result = Path(publish) / "flash.bin"
                result.write_bytes(image)
                result.replace(out)
        finally:
            for p in temp_keys:
                _wipe_file(p)


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--build", type=Path, default=Path("build"),
                        help="directory containing stage0-image.bin, kernel-image.bin, and rootfs.bin")
    parser.add_argument("--sign-key", type=Path, action="append", required=True,
                        help="RSA-3072 private key (PKCS#1, PKCS#8, or OpenSSH); repeat up to 3 times")
    parser.add_argument("--trusted-digest", type=Path, action="append", default=None,
                        help="optional 32-byte Secure Boot V2 public-key digest matching each --sign-key")
    parser.add_argument("--key-pass-env", action="append", default=None,
                        help="environment variable holding the key passphrase; repeatable per key")
    profile = parser.add_mutually_exclusive_group(required=True)
    profile.add_argument("--xts-key", type=Path, help="existing 32- or 64-byte AES-XTS flash encryption key")
    profile.add_argument("--unencrypted", action="store_true",
                         help="target board has Flash Encryption disabled")
    parser.add_argument("-o", "--output", type=Path, required=True, help="output 4 MiB flash image path")
    args = parser.parse_args()
    try:
        if len(args.sign_key) > MAX_SIGNERS:
            raise ValueError(f"at most {MAX_SIGNERS} signing keys are supported")
        digests = None
        if args.trusted_digest:
            if len(args.sign_key) != len(args.trusted_digest):
                raise ValueError("number of --trusted-digest arguments must match --sign-key")
            digests = []
            for dpath in args.trusted_digest:
                digest = dpath.read_bytes()
                if len(digest) != 32:
                    raise ValueError(f"trusted digest {dpath} must be exactly 32 bytes")
                digests.append(digest)
        if args.xts_key is not None and args.xts_key.stat().st_size not in (32, 64):
            raise ValueError("invalid AES-XTS key size (expected 32 or 64 bytes)")
        protected = {p.resolve() for p in (*args.sign_key, *(args.trusted_digest or ()), args.xts_key) if p}
        if args.output.resolve() in protected:
            raise ValueError("output conflicts with a key or trust input")
        if args.output.exists():
            raise ValueError("output already exists")
        package(args.build, args.sign_key, digests, args.xts_key, args.output, args.key_pass_env)
    except (OSError, ValueError, subprocess.CalledProcessError) as exc:
        parser.exit(1, f"secure-image: {exc}\n")
    print(f"Prepared {args.output} ({FLASH_SIZE} bytes).")


if __name__ == "__main__":
    main()
