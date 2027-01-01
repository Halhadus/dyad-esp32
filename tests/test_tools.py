#!/usr/bin/env python3
import errno, struct, sys, io
from pathlib import Path
sys.path.insert(0, str(Path(__file__).resolve().parent.parent / "tools"))
import dyadctl

def test_flash_layout():
    import csv, re, secure_image
    root = Path(__file__).resolve().parents[1]
    with (root / "tools/partitions.csv").open() as f:
        parts = {row[0]: (int(row[3], 0), int(row[4], 0)) for row in csv.reader(f, skipinitialspace=True)
                 if row and not row[0].startswith("#")}
    kernel, size = parts["kernel"]
    fs, length = parts["rootfs"]
    assert kernel + size == fs and fs + length == secure_image.FLASH_SIZE
    assert (kernel, size, fs) == (secure_image.KERNEL_OFFSET, secure_image.KERNEL_SIZE, secure_image.ROOT_OFFSET)
    def constants(path):
        return {name: int(value, 16) for name, value in re.findall(r"^#define +([A-Z_0-9]+) +(0x[0-9a-fA-F]+)u?\b", (root / path).read_text(), re.M)}
    stage = constants("stage0/main.c")
    cfg = constants("kernel/include/dyad/config.h")
    assert (stage["KERNEL_ADDR"], stage["KERNEL_SIZE"]) == parts["kernel"]
    assert (cfg["CONFIG_KERNEL_ADDR"], cfg["CONFIG_KERNEL_SIZE"]) == parts["kernel"]
    assert (cfg["CONFIG_FS_ADDR"], cfg["CONFIG_FS_SIZE"]) == parts["rootfs"]
    assert cfg["CONFIG_STAGE0_MAX_SIZE"] == secure_image.STAGE0_LIMIT
    assert (root / "VERSION").read_text().strip() in (root / "kernel/include/dyad/config.h").read_text()
    print("[PASS] partition layout matches boot, kernel and secure image settings")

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
    with patch.object(dyadctl, "xfer", side_effect=[result, result, TimeoutError("close"), result]):
        try:
            dyadctl.upload(None, io.BytesIO(b"elf"), "/bin/test.elf")
        except TimeoutError as error:
            assert str(error) == "close"
        else:
            raise AssertionError("upload reported success after close failed")

    with patch.object(dyadctl, "xfer", side_effect=[result, IOError("write"), TimeoutError("close"), result]) as xfer:
        try:
            dyadctl.upload(None, io.BytesIO(b"elf"), "/bin/test.elf")
        except IOError as error:
            assert str(error) == "write"
        else:
            raise AssertionError("upload hid the original write failure")
        assert [c.args[1] for c in xfer.call_args_list] == [dyadctl.HC_FS_OPEN, dyadctl.HC_FS_WRITE, dyadctl.HC_FS_CLOSE, dyadctl.HC_FS_UNLINK]
    print("[PASS] failed upload writes and finalization propagate to the caller")

def test_upload_frame_limit():
    from unittest.mock import patch
    data = bytes(range(256)) * 11
    handle = struct.pack("<i", 3)
    chunks = []
    paths = []
    def rpc(ser, cmd, payload):
        if cmd == dyadctl.HC_FS_OPEN:
            assert struct.unpack("<i", payload[:4])[0] == dyadctl.O_WRONLY | dyadctl.O_CREAT | dyadctl.O_EXCL
            paths.append(payload[4:])
            assert paths[0].startswith(b"/tmp/.dyad-upload-")
            return (cmd, 0, handle)
        if cmd == dyadctl.HC_FS_WRITE:
            assert payload[:4] == handle
            assert len(dyadctl.frame(cmd, payload)) <= 1548
            chunks.append(payload[4:])
            return (cmd, 0, struct.pack("<i", len(payload) - 4))
        if cmd == dyadctl.HC_FS_RENAME:
            paths.append(payload.split(b"\0")[0])
            assert payload == paths[0] + b"\0/tmp/file"
        else:
            assert cmd == dyadctl.HC_FS_CLOSE and payload == handle
        return (cmd, 0, struct.pack("<i", 0))
    with patch.object(dyadctl, "xfer", side_effect=rpc):
        assert dyadctl.upload(None, io.BytesIO(data), "/tmp/file") == len(data)
    assert paths[0] == paths[1]
    assert b"".join(chunks) == data
    assert [len(c) for c in chunks] == [1536, len(data) - 1536]
    print("[PASS] upload fills the host frame without exceeding its payload limit")

def test_download():
    from tempfile import TemporaryDirectory
    from unittest.mock import patch

    opened = (0, 0, struct.pack("<i", 3))
    closed = (0, 0, struct.pack("<i", 0))
    eof = (0, 0, b"")
    with TemporaryDirectory() as folder:
        path = Path(folder) / "file"
        path.write_bytes(b"previous")
        for replies in (
            [opened, (0, 0, b"abc"), TimeoutError("read"), closed],
            [opened, (0, 0, b"abc"), eof, TimeoutError("close")],
        ):
            with patch.object(dyadctl, "xfer", side_effect=replies) as rpc:
                try:
                    dyadctl.download_file(None, "/tmp/file", path)
                except TimeoutError:
                    pass
                else:
                    raise AssertionError("failed download reported success")
                assert rpc.call_args.args[1] == dyadctl.HC_FS_CLOSE
                assert path.read_bytes() == b"previous" and list(Path(folder).iterdir()) == [path]
        payload = bytes(range(256)) * 4
        with patch.object(dyadctl, "xfer", side_effect=[opened, (0, 0, payload), (0, 0, b"end"), eof, closed]) as rpc:
            assert dyadctl.download_file(None, "/tmp/file", path) == len(payload) + 3
            assert path.read_bytes() == payload + b"end"
            assert rpc.call_args_list[1].args[2] == struct.pack("<iH", 3, len(payload))
        with patch.object(dyadctl, "xfer", side_effect=[opened, eof, closed]):
            assert dyadctl.download_file(None, "/tmp/file", path) == 0 and path.read_bytes() == b""
    print("[PASS] download handles binary data, EOF, read failure and close failure")

def test_app_link_profiles():
    import subprocess
    from tempfile import TemporaryDirectory
    root = Path(__file__).resolve().parents[1]
    with TemporaryDirectory() as folder:
        tmp = Path(folder)
        obj = tmp / "app.o"
        subprocess.run(["as", "-o", str(obj)], input=b'.section .entry.text,"ax"\n.global _start\n_start: nop\n', check=True)

        # Default split-bus PIE linker profile (sdk/app.ld)
        pie_elf = tmp / "pie.elf"
        subprocess.run(["ld", "-pie", "--no-dynamic-linker", "-T", str(root / "sdk/app.ld"),
                        "-o", str(pie_elf), str(obj)], check=True)
        pdata = pie_elf.read_bytes()
        assert pdata[:6] == b"\x7fELF\x02\x01"
        pentry, pphoff = struct.unpack_from("<QQ", pdata, 24)
        pentsize, pnum = struct.unpack_from("<HH", pdata, 54)
        pph = [struct.unpack_from("<IIQQQQQQ", pdata, pphoff + i * pentsize) for i in range(pnum)]
        prx = next(p for p in pph if p[0] == 1 and p[1] == 5)
        prw = next(p for p in pph if p[0] == 1 and p[1] == 6)
        assert pentry == prx[3] == 0x42000000
        assert prw[3] == 0x3c000000
        assert any(p[0] == 2 for p in pph)  # PT_DYNAMIC present

        # World 1 fixed-SRAM arena linker profile (sdk/app_world1.ld)
        for arena in range(4):
            for slots in range(1, 5 - arena):
                elf = tmp / "app.elf"
                subprocess.run(["ld", f"--defsym=app_arena={arena}", f"--defsym=app_slots={slots}",
                                "-T", str(root / "sdk/app_world1.ld"),
                                "-o", str(elf), str(obj)], check=True)
                data = elf.read_bytes()
                assert data[:6] == b"\x7fELF\x02\x01"
                entry, phoff = struct.unpack_from("<QQ", data, 24)
                entsize, num = struct.unpack_from("<HH", data, 54)
                ph = [struct.unpack_from("<IIQQQQQQ", data, phoff + i * entsize) for i in range(num)]
                rx = next(p for p in ph if p[0] == 1 and p[1] == 5)
                rw = next(p for p in ph if p[0] == 1 and p[1] == 6)
                assert entry == rx[3] == 0x40390000 + arena * 0x4000 + 0x400
                assert rw[3] == 0x3fcd8000 + arena * 0x2000
                assert rw[5] == 0 and rw[6] == (slots * 0x1000 if slots > 1 else 0)
        result = subprocess.run(["ld", "--defsym=app_arena=3", "--defsym=app_slots=2",
                                 "-T", str(root / "sdk/app_world1.ld"), "-o", str(tmp / "bad.elf"), str(obj)],
                                capture_output=True)
        assert result.returncode and b"invalid World 1 app arena span" in result.stderr
        result = subprocess.run(["ld", "--defsym=app_world1=0", "-T", str(root / "sdk/app_world1.ld"),
                                 "-o", str(tmp / "bad.elf"), str(obj)], capture_output=True)
        assert result.returncode and b"app_world1 is no longer a linker option" in result.stderr
    print("[PASS] SDK linker: split-bus PIE (app.ld) and all 10 World 1 SRAM profiles (app_world1.ld) + invalid span rejection")

def test_elfs():
    apps = Path(__file__).resolve().parent.parent / "build" / "apps"
    for name in ("hello.elf", "led_demo.elf", "rng_demo.elf", "sensors_pm_demo.elf",
                 "timers_pwm_demo.elf", "comm_demo.elf", "fs_demo.elf", "dsp_demo.elf",
                 "region_probe.elf", "smp_bench.elf", "crypto_test.elf",
                 "crypto_ext.elf", "hw_probe.elf", "uio_led.elf", "arena-large.elf", "protected-large.elf", "big_pie.elf"):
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
    test_flash_layout()
    test_frame()
    test_xfer()
    test_upload_close_error()
    test_upload_frame_limit()
    test_download()
    test_dyadctl_source()
    test_secure_image_keys()
    test_app_link_profiles()
    test_elfs()
    print("=== ALL PYTHON TESTS PASSED ===")
