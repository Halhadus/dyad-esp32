#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
import binascii
import argparse, errno, posixpath, secrets, struct, sys, time
from contextlib import contextmanager
from pathlib import Path
from tempfile import NamedTemporaryFile

HOST_MAGIC0 = 0xA5
HOST_MAGIC1 = 0x5A

HC_PING       = 0x01
HC_SYSINFO    = 0x02
HC_MEMINFO    = 0x04
HC_LOG_READ   = 0x05
HC_REBOOT     = 0x06
HC_POWER_CTL  = 0x07
HC_USB_STATE  = 0x08
HC_USB_MODE   = 0x09
HC_PM_STATE   = 0x0a
HC_PM_POLICY  = 0x0b
HC_PM_DELAY   = 0x0c
HC_CRASH      = 0x0d
USB_MODES = ("cdc", "hid", "msc", "vendor")
HC_FS_OPEN    = 0x10
HC_FS_READ    = 0x11
HC_FS_WRITE   = 0x12
HC_FS_CLOSE   = 0x13
HC_FS_UNLINK  = 0x15
HC_FS_STATFS  = 0x17
HC_FS_RENAME  = 0x18
HC_EXEC       = 0x20
HC_WAITPID    = 0x21
HC_EXEC_PEER  = 0x23
HC_EXEC_AUTO  = 0x24
HC_EXEC_MIGRATABLE = 0x25
HC_EXEC_PROTECTED = 0x26
HC_LINK_STATS = 0x40

HOST_PAYLOAD_MAX = 1540
FS_CHUNK_SIZE = 1024
FS_WRITE_CHUNK_SIZE = HOST_PAYLOAD_MAX - 4
O_RDONLY = 0x0000
O_WRONLY = 0x0001
O_CREAT = 0x0200
O_TRUNC = 0x0400
O_EXCL = 0x0800

def crc16_ccitt(data: bytes, crc: int = 0) -> int:
    return binascii.crc_hqx(data, crc)

def frame(cmd: int, payload: bytes = b"") -> bytes:
    if len(payload) > HOST_PAYLOAD_MAX: raise ValueError("payload too large")
    hdr = struct.pack("<BBBBH", HOST_MAGIC0, HOST_MAGIC1, cmd, 0, len(payload))
    crc = crc16_ccitt(hdr + payload)
    return hdr + payload + struct.pack("<H", crc)

def read_exact(ser, count):
    data = bytearray()
    while len(data) < count:
        chunk = ser.read(count - len(data))
        if not chunk: raise TimeoutError("incomplete host response")
        data.extend(chunk)
    return bytes(data)

class DeviceError(RuntimeError):
    def __init__(self, cmd, status):
        self.status = status
        if cmd == HC_EXEC_PROTECTED and status == -errno.EOPNOTSUPP:
            message = "protected execution is unavailable on the device"
        elif cmd == HC_WAITPID and status == -errno.ECHILD:
            message = "no waitable process with that PID"
        else:
            message = f"device rejected command {cmd:#x}: {status}"
        super().__init__(message)


def xfer(ser, cmd: int, payload: bytes = b""):
    packet = frame(cmd, payload)
    if ser.write(packet) != len(packet): raise IOError("short host write")
    prefix = bytes((HOST_MAGIC0, HOST_MAGIC1))
    previous = b""
    for _ in range(8192):
        current = read_exact(ser, 1)
        if previous + current == prefix: break
        previous = current
    else:
        raise RuntimeError("response frame not found")
    hdr = prefix + read_exact(ser, 4)
    rcmd, flags, plen = struct.unpack("<BBH", hdr[2:6])
    if rcmd != cmd or not flags & 0x80 or plen > HOST_PAYLOAD_MAX:
        raise RuntimeError("invalid response metadata")
    data = read_exact(ser, plen)
    got = struct.unpack("<H", read_exact(ser, 2))[0]
    if got != crc16_ccitt(hdr + data): raise RuntimeError("CRC mismatch")
    if flags & 0x40:
        error = struct.unpack("<i", data)[0] if len(data) == 4 else "unknown"
        raise DeviceError(cmd, error)
    return rcmd, flags, data

def encode_path(path):
    encoded = path.encode()
    if not encoded or len(encoded) > 95 or b"\0" in encoded:
        raise ValueError("invalid remote path")
    return encoded

@contextmanager
def remote_file(ser, path, flags):
    _, _, data = xfer(ser, HC_FS_OPEN, struct.pack("<i", flags) + encode_path(path))
    fd = struct.unpack("<i", data)[0]
    if fd < 0:
        raise IOError(f"open failed: {fd}")
    handle = struct.pack("<i", fd)
    try:
        yield handle
    except BaseException:
        try:
            xfer(ser, HC_FS_CLOSE, handle)
        except Exception:
            pass
        raise
    else:
        xfer(ser, HC_FS_CLOSE, handle)

def upload(ser, source, remote):
    target = encode_path(remote)
    parent, name = posixpath.split(remote)
    if not name or name in (".", ".."):
        raise ValueError("invalid remote filename")
    prefix = parent.rstrip("/") + "/" if parent else ""
    room = 95 - len(prefix.encode())
    if room <= 0:
        raise ValueError("remote directory path too long")
    for _ in range(16):
        name = (".dyad-upload-" + secrets.token_hex(8)) if room >= 29 else secrets.token_hex(16)
        temp = prefix + name[:room]
        if posixpath.basename(temp) == posixpath.basename(remote):
            continue
        created = False
        sent = 0
        try:
            with remote_file(ser, temp, O_WRONLY | O_CREAT | O_EXCL) as handle:
                created = True
                while chunk := source.read(FS_WRITE_CHUNK_SIZE):
                    _, _, result = xfer(ser, HC_FS_WRITE, handle + chunk)
                    if struct.unpack("<i", result)[0] != len(chunk):
                        raise IOError("short filesystem write")
                    sent += len(chunk)
            xfer(ser, HC_FS_RENAME, encode_path(temp) + b"\0" + target)
            return sent
        except BaseException as exc:
            if created:
                try:
                    xfer(ser, HC_FS_UNLINK, encode_path(temp))
                except Exception:
                    pass
            elif isinstance(exc, DeviceError) and exc.status == -errno.EEXIST:
                continue
            raise
    raise FileExistsError("cannot reserve a temporary remote file")

def download(ser, remote, destination):
    received = 0
    with remote_file(ser, remote, O_RDONLY) as handle:
        request = handle + struct.pack("<H", FS_CHUNK_SIZE)
        while chunk := xfer(ser, HC_FS_READ, request)[2]:
            if len(chunk) > FS_CHUNK_SIZE:
                raise IOError("oversized filesystem read response")
            if destination.write(chunk) != len(chunk):
                raise IOError("short local write")
            received += len(chunk)
    return received

def download_file(ser, remote, local):
    path = Path(local)
    out = NamedTemporaryFile(dir=path.parent, prefix=".dyad-download-", delete=False)
    temp = Path(out.name)
    try:
        with out:
            received = download(ser, remote, out)
        temp.replace(path)
        return received
    finally:
        temp.unlink(missing_ok=True)

def pm_state(data):
    if len(data) < 64 or (len(data) - 32) % 32 != 0: raise ValueError("invalid PM snapshot size")
    count = (len(data) - 32) // 32
    head = dict(zip(("version", "cpu_mhz", "min_mhz", "max_mhz", "governor",
                     "idle_mask", "idle_delay_ms", "cstate"), struct.unpack_from("<8I", data)))
    if head["version"] not in (1, 2): raise ValueError(f"unknown PM ABI version {head['version']}")
    head["units"] = []
    for index in range(count):
        name, refs, enabled, policy, resumes, suspends = struct.unpack_from("<12s5I", data, 32 + index * 32)
        head["units"].append(dict(id=index, name=name.split(b"\0")[0].decode("ascii"),
                                 refs=refs, enabled=enabled, policy=policy,
                                 resumes=resumes, suspends=suspends))
    return head

def main():
    p = argparse.ArgumentParser(description="dyad host control CLI")
    p.add_argument("--port", "-p", required=True)
    p.add_argument("--baud", "-b", type=int, default=115200)
    sub = p.add_subparsers(dest="cmd", required=True)
    ping = sub.add_parser("ping")
    ping.add_argument("--count", type=int, default=1)
    sub.add_parser("info")
    sub.add_parser("mem")
    sub.add_parser("crash")
    lg = sub.add_parser("log")
    lg.add_argument("--all", action="store_true", help="drain the entire log ring buffer")
    sub.add_parser("reboot")
    fl_cmd = sub.add_parser("flash")
    fl_cmd.add_argument("image", help="image binary to flash via esptool")
    fl_cmd.add_argument("--offset", default="0x0", help="flash offset (default 0x0)")
    fl_cmd.add_argument("--flash-baud", type=int, default=460800)
    pm = sub.add_parser("pm")
    pm.add_argument("--unit", type=int, choices=range(24))
    pm.add_argument("--policy", choices=("auto", "on"))
    pm.add_argument("--delay", type=int)
    pm.add_argument("--governor", choices=("performance", "ondemand", "powersave", "conservative", "loadutil", "userspace"))
    usb = sub.add_parser("usb")
    usb.add_argument("mode", nargs="?", choices=USB_MODES)
    up = sub.add_parser("upload")
    up.add_argument("local")
    up.add_argument("remote")
    down = sub.add_parser("download")
    down.add_argument("remote")
    down.add_argument("local")
    ex = sub.add_parser("exec")
    ex.add_argument("path")
    ex.add_argument("--protected", action="store_true")
    w = sub.add_parser("wait")
    w.add_argument("pid", type=int)
    w.add_argument("--timeout", type=float, default=30.0)
    statfs = sub.add_parser("df")
    statfs.add_argument("path", nargs="?", default="/")
    rm = sub.add_parser("rm")
    rm.add_argument("path")
    a = p.parse_args()

    if a.cmd == "flash":
        import subprocess
        cmd = [sys.executable, "-m", "esptool", "--chip", "esp32s3",
               "-p", a.port, "-b", str(a.flash_baud), "write-flash", a.offset, a.image]
        print("+", " ".join(cmd))
        subprocess.run(cmd, check=True)
        return

    import serial
    with serial.Serial(a.port, a.baud, timeout=2.0) as ser:
        if a.cmd == "ping":
            if a.count < 1: p.error("--count must be positive")
            samples = []
            for _ in range(a.count):
                start = time.perf_counter()
                _, fl, d = xfer(ser, HC_PING)
                samples.append((time.perf_counter() - start) * 1000)
                if d != b"PONG": raise RuntimeError("invalid ping response")
            print(d.decode(errors="replace"), f"(err={bool(fl & 0x40)})")
            if a.count > 1:
                import statistics
                print(f"{a.count} replies: min={min(samples):.3f} ms median={statistics.median(samples):.3f} ms max={max(samples):.3f} ms")
        elif a.cmd == "info":
            _, _, d = xfer(ser, HC_SYSINFO)
            k, v, b, cpus, secure, nprocs, mhz, temp, l0, l1, cstate, up = struct.unpack_from("<16s16s32sBBHHhBBBxI", d, 0)
            kernel = k.split(b'\x00', 1)[0].decode()
            version = v.split(b'\x00', 1)[0].decode()
            print(f"{kernel} {version} "
                  f"cpus={cpus} secure=0x{secure:x} procs={nprocs} mhz={mhz} uptime={up}ms")
        elif a.cmd == "mem":
            _, _, d = xfer(ser, HC_MEMINFO)
            it, ifree, pt, pfree = struct.unpack_from("<IIII", d, 0)
            print(f"internal: {ifree}/{it} bytes free | psram: {pfree}/{pt} bytes free")
        elif a.cmd == "crash":
            _, _, d = xfer(ser, HC_CRASH)
            sys.stdout.write(d.decode(errors="replace"))
        elif a.cmd == "log":
            for _ in range(64 if a.all else 1):
                _, _, d = xfer(ser, HC_LOG_READ)
                if not d:
                    break
                sys.stdout.write(d.decode(errors="replace"))
        elif a.cmd == "pm":
            import json
            if (a.unit is None) != (a.policy is None): p.error("--unit and --policy are required together")
            if a.delay is not None and not (0 <= a.delay <= 0xFFFFFFFF): p.error("--delay must be in 0..4294967295")
            if a.unit is not None:
                xfer(ser, HC_PM_POLICY, bytes((a.unit, ("auto", "on").index(a.policy))))
            if a.delay is not None:
                xfer(ser, HC_PM_DELAY, struct.pack("<I", a.delay))
            if a.governor is not None:
                gov_names = ("performance", "ondemand", "powersave", "conservative", "loadutil", "userspace")
                xfer(ser, HC_POWER_CTL, struct.pack("<iI", 1, gov_names.index(a.governor)))
            print(json.dumps(pm_state(xfer(ser, HC_PM_STATE)[2]), indent=2))
        elif a.cmd == "usb":
            if a.mode is not None:
                xfer(ser, HC_USB_MODE, bytes((USB_MODES.index(a.mode),)))
            _, _, data = xfer(ser, HC_USB_STATE)
            mode, connected, suspended, vbus, rx, tx = struct.unpack("<BBBBII", data)
            mname = USB_MODES[mode] if mode < len(USB_MODES) else f"unknown({mode})"
            print(f"mode={mname} connected={connected} suspended={suspended} vbus={vbus} rx={rx} tx={tx}")
        elif a.cmd == "reboot":
            xfer(ser, HC_REBOOT)
            print("rebooting")
        elif a.cmd == "upload":
            with open(a.local, "rb") as source:
                sent = upload(ser, source, a.remote)
            print(f"uploaded {sent} bytes -> {a.remote}")
        elif a.cmd == "download":
            received = download_file(ser, a.remote, a.local)
            print(f"downloaded {received} bytes -> {a.local}")
        elif a.cmd == "exec":
            command = HC_EXEC_PROTECTED if a.protected else HC_EXEC
            _, fl, d = xfer(ser, command, encode_path(a.path))
            pid = struct.unpack("<i", d)[0]
            print(f"pid={pid} err={bool(fl & 0x40)}")
        elif a.cmd == "wait":
            deadline = time.monotonic() + a.timeout
            while time.monotonic() < deadline:
                _, _, data = xfer(ser, HC_WAITPID, struct.pack("<i", a.pid))
                pid, status = struct.unpack("<ii", data)
                if pid:
                    print(f"pid={pid} exit={status}")
                    break
                time.sleep(0.05)
            else:
                raise TimeoutError(f"process {a.pid} did not exit")
        elif a.cmd == "df":
            _, _, data = xfer(ser, HC_FS_STATFS, encode_path(a.path))
            bsize, blocks, free, _, ftype = struct.unpack("<5I", data)
            print(f"{(blocks - free) * bsize}/{blocks * bsize} bytes used, {free * bsize} free (type={ftype:#x})")
        elif a.cmd == "rm":
            _, fl, _ = xfer(ser, HC_FS_UNLINK, encode_path(a.path))
            print(f"rm {a.path} err={bool(fl & 0x40)}")

if __name__ == "__main__":
    try:
        main()
    except (DeviceError, OSError, ValueError) as exc:
        sys.exit(f"dyadctl: {exc}")
