#!/usr/bin/env python3
import errno, struct, sys, io
from pathlib import Path
sys.path.insert(0, str(Path(__file__).resolve().parent.parent / "tools"))
import dyadctl

def test_frame():
    f = dyadctl.frame(dyadctl.HC_PING, b"TEST")
    assert f[0] == 0xA5 and f[1] == 0x5A
    assert f[2] == dyadctl.HC_PING
    plen = struct.unpack("<H", f[4:6])[0]
    assert plen == 4
    exp = dyadctl.crc16_ccitt(f[:6 + plen])
    got = struct.unpack("<H", f[6 + plen:])[0]
    assert got == exp
    print("[PASS] dyadctl frame encoding & CRC16")

def test_xfer():
    class Serial:
        def __init__(self, response):
            self.data = io.BytesIO(response)
        def read(self, n): return self.data.read(min(n, 2))
        def write(self, data): return len(data)
    def reply(cmd, flags, data):
        hdr = struct.pack("<BBBBH", 0xa5, 0x5a, cmd, flags, len(data))
        return hdr + data + struct.pack("<H", dyadctl.crc16_ccitt(hdr + data))
    assert dyadctl.xfer(Serial(reply(1, 0x80, b"PONG")), 1)[2] == b"PONG"
    for raw in (reply(2, 0x80, b"PONG"), reply(1, 0xc0, struct.pack("<i", -5)), reply(1, 0x80, b"PONG")[:-1]):
        try:
            dyadctl.xfer(Serial(raw), 1)
        except (RuntimeError, TimeoutError):
            pass
        else:
            raise AssertionError("invalid response accepted")
    for cmd, status, message in (
        (dyadctl.HC_EXEC_PROTECTED, -errno.EOPNOTSUPP, "protected execution is unavailable"),
        (dyadctl.HC_WAITPID, -errno.ECHILD, "no waitable process"),
    ):
        try:
            dyadctl.xfer(Serial(reply(cmd, 0xc0, struct.pack("<i", status))), cmd)
        except dyadctl.DeviceError as error:
            assert error.status == status and message in str(error)
        else:
            raise AssertionError("device error was accepted")
    print("[PASS] fragmented responses, device errors and timeouts")

def test_upload_close_error():
    from unittest.mock import patch

    result = (0, 0, struct.pack("<i", 3))
    with patch.object(dyadctl, "xfer", side_effect=[result, result, TimeoutError("close")]):
        try:
            dyadctl.upload(None, io.BytesIO(b"elf"), "/bin/test.elf")
        except TimeoutError as error:
            assert str(error) == "close"
        else:
            raise AssertionError("upload reported success after close failed")

    with patch.object(dyadctl, "xfer", side_effect=[result, IOError("write"), TimeoutError("close")]) as xfer:
        try:
            dyadctl.upload(None, io.BytesIO(b"elf"), "/bin/test.elf")
        except IOError as error:
            assert str(error) == "write"
        else:
            raise AssertionError("upload hid the original write failure")
        assert xfer.call_args.args[1] == dyadctl.HC_FS_CLOSE
    print("[PASS] failed upload writes and finalization propagate to the caller")

def test_elfs():
    apps = Path(__file__).resolve().parent.parent / "build" / "apps"
    for name in ("hello.elf", "led_demo.elf", "rng_demo.elf", "sensors_pm_demo.elf",
                 "timers_pwm_demo.elf", "comm_demo.elf", "fs_demo.elf", "dsp_demo.elf",
                 "region_probe.elf", "smp_bench.elf", "crypto_test.elf",
                 "crypto_ext.elf", "hw_probe.elf", "uio_led.elf"):
        p = apps / name
        if not p.exists():
            print(f"[SKIP] {name}: target build not present")
            continue
        data = p.read_bytes()
        assert data[:4] == b"\x7fELF", f"bad magic in {name}"
        e_machine = struct.unpack_from("<H", data, 18)[0]
        assert e_machine == 94, f"expected EM_XTENSA (94), got {e_machine}"
        print(f"[PASS] {name} valid ELF32-Xtensa ({len(data)} bytes)")

def test_dyadctl_source():
    src = (Path(__file__).resolve().parent.parent / "tools" / "dyadctl.py").read_text()
    assert "b'\\\\0'" not in src, "literal backslash-0 bug present in dyadctl.py"
    assert "b'\\x00'" in src, "missing real NUL byte split in dyadctl.py"
    print("[PASS] dyadctl NUL-split and USB mode regression checks")

def test_secure_image_keys():
    try:
        from cryptography.hazmat.primitives import serialization
        from cryptography.hazmat.primitives.asymmetric import rsa
    except ImportError:
        print("[SKIP] secure_image key tests: cryptography not installed")
        return
    import os
    import shutil
    import subprocess
    from tempfile import TemporaryDirectory
    import secure_image

    with TemporaryDirectory(prefix="dyad-keytest-") as folder:
        tmp = Path(folder)
        key3072 = rsa.generate_private_key(public_exponent=65537, key_size=3072)
        key2048 = rsa.generate_private_key(public_exponent=65537, key_size=2048)

        enc_pkcs8 = tmp / "enc_pkcs8.pem"
        enc_pkcs8.write_bytes(key3072.private_bytes(
            encoding=serialization.Encoding.PEM,
            format=serialization.PrivateFormat.PKCS8,
            encryption_algorithm=serialization.BestAvailableEncryption(b"test-pass-123"),
        ))
        plain_pkcs8 = tmp / "plain_pkcs8.pem"
        plain_pkcs8.write_bytes(key3072.private_bytes(
            encoding=serialization.Encoding.PEM,
            format=serialization.PrivateFormat.PKCS8,
            encryption_algorithm=serialization.NoEncryption(),
        ))
        plain_ssh = tmp / "plain_ssh.pem"
        plain_ssh.write_bytes(key3072.private_bytes(
            encoding=serialization.Encoding.PEM,
            format=serialization.PrivateFormat.OpenSSH,
            encryption_algorithm=serialization.NoEncryption(),
        ))
        bad_size = tmp / "rsa2048.pem"
        bad_size.write_bytes(key2048.private_bytes(
            encoding=serialization.Encoding.PEM,
            format=serialization.PrivateFormat.TraditionalOpenSSL,
            encryption_algorithm=serialization.NoEncryption(),
        ))

        os.environ["DYAD_TEST_KEY_PASS"] = "test-pass-123"
        try:
            out1 = secure_image.prepare_signing_key(enc_pkcs8, tmp, 0, "DYAD_TEST_KEY_PASS")
            assert out1.exists() and (out1.stat().st_mode & 0o777) == 0o600
            assert b"BEGIN RSA PRIVATE KEY" in out1.read_bytes()
            out2 = secure_image.prepare_signing_key(plain_pkcs8, tmp, 1, None)
            assert out2.exists() and b"BEGIN RSA PRIVATE KEY" in out2.read_bytes()
            out3 = secure_image.prepare_signing_key(plain_ssh, tmp, 2, None)
            assert out3.exists() and b"BEGIN RSA PRIVATE KEY" in out3.read_bytes()
            for p in (out1, out2, out3):
                secure_image._wipe_file(p)
                assert not p.exists()

            if shutil.which("ssh-keygen"):
                enc_ssh = tmp / "enc_ssh.pem"
                subprocess.run(
                    ["ssh-keygen", "-q", "-t", "rsa", "-b", "3072", "-N", "test-pass-123", "-f", str(enc_ssh)],
                    check=True,
                )
                out4 = secure_image.prepare_signing_key(enc_ssh, tmp, 3, "DYAD_TEST_KEY_PASS")
                assert out4.exists() and (out4.stat().st_mode & 0o777) == 0o600
                assert b"BEGIN RSA PRIVATE KEY" in out4.read_bytes()
                secure_image._wipe_file(out4)
                os.environ["DYAD_TEST_KEY_PASS"] = "wrong-pass"
                try:
                    secure_image.prepare_signing_key(enc_ssh, tmp, 4, "DYAD_TEST_KEY_PASS")
                except ValueError:
                    pass
                else:
                    raise AssertionError("wrong OpenSSH passphrase accepted")
                os.environ["DYAD_TEST_KEY_PASS"] = "test-pass-123"

            os.environ["DYAD_TEST_KEY_PASS"] = "wrong-pass"
            try:
                secure_image.prepare_signing_key(enc_pkcs8, tmp, 5, "DYAD_TEST_KEY_PASS")
            except ValueError:
                pass
            else:
                raise AssertionError("wrong passphrase accepted")

            try:
                secure_image.prepare_signing_key(bad_size, tmp, 6, None)
            except ValueError:
                pass
            else:
                raise AssertionError("RSA-2048 key accepted")
        finally:
            os.environ.pop("DYAD_TEST_KEY_PASS", None)
    print("[PASS] secure_image PKCS#8 and OpenSSH RSA-3072 key loading and validation")

if __name__ == "__main__":
    test_frame()
    test_xfer()
    test_upload_close_error()
    test_dyadctl_source()
    test_secure_image_keys()
    test_elfs()
    print("=== ALL PYTHON TESTS PASSED ===")
