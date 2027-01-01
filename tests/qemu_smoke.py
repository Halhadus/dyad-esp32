#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
import argparse
import errno
from contextlib import ExitStack
import io
import os
from pathlib import Path
import select
import socket
import struct
import subprocess
import sys
from threading import Thread
import time

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
import dyadctl

class SerialPipe:
    def __init__(self, proc, timeout=8):
        self.proc = proc
        self.timeout = timeout
        self.received = bytearray()

    def write(self, data):
        return self.proc.stdin.write(data)

    def read(self, length):
        readable, _, _ = select.select([self.proc.stdout], [], [], self.timeout)
        if not readable:
            return b""
        data = os.read(self.proc.stdout.fileno(), length)
        self.received.extend(data)
        return data

def spawn(wire, path):
    return struct.unpack("<i", dyadctl.xfer(wire, dyadctl.HC_EXEC, path)[2])[0]

def wait_app(wire, pid, expected):
    deadline = time.monotonic() + 6
    while time.monotonic() < deadline:
        done, code = struct.unpack("<ii", dyadctl.xfer(wire, dyadctl.HC_WAITPID, struct.pack("<i", pid))[2])
        if done:
            assert (done, code) == (pid, expected), (done, code)
            return
        time.sleep(0.05)
    raise TimeoutError("ELF did not exit")

def run_app(wire, path, expected):
    wait_app(wire, spawn(wire, path), expected)

def echo_uart_probe(endpoint):
    tail = b""
    try:
        while data := endpoint.recv(64):
            for value in data:
                tail = tail[-3:] + bytes((value,))
                if tail == b"PING":
                    endpoint.sendall(tail)
    except OSError:
        return

def test_xip(wire, check_mutable_copy):
    # Direct XIP must work on the same firmware, with or without PSRAM.
    xip_path = "/xip/xip_demo.elf"
    xip_file = io.BytesIO()
    assert dyadctl.download(wire, xip_path, xip_file) > 65536
    assert xip_file.getvalue()[:4] == b"\x7fELF"
    before = struct.unpack_from("<IIII", dyadctl.xfer(wire, dyadctl.HC_MEMINFO)[2])
    for _ in range(3):
        run_app(wire, xip_path.encode(), 0)
        run_app(wire, b"/xip/hello.elf", 2)
    p1 = spawn(wire, b"/xip/hello.elf")
    p2 = spawn(wire, b"/xip/hello.elf")
    wait_app(wire, p1, 2)
    wait_app(wire, p2, 2)
    run_app(wire, b"/xip/crypto_test.elf", 0)
    run_app(wire, b"/xip/region_probe.elf", 0)
    after = struct.unpack_from("<IIII", dyadctl.xfer(wire, dyadctl.HC_MEMINFO)[2])
    assert before == after, (before, after)
    try:
        dyadctl.upload(wire, io.BytesIO(b"not writable"), xip_path)
    except dyadctl.DeviceError as error:
        assert error.status in (-errno.EROFS, -errno.EACCES), error
    else:
        raise AssertionError("XIP filesystem writable")
    print("[PASS] flash XIP (>64 KiB), immutable VFS, static data/BSS, concurrent launch and heap recovery")

    if check_mutable_copy:
        # The same virtual addresses must not be accepted from mutable storage.
        dyadctl.upload(wire, io.BytesIO(xip_file.getvalue()), "/bin/copied-xip.elf")
        try:
            spawn(wire, b"/bin/copied-xip.elf")
        except dyadctl.DeviceError as error:
            assert error.status in (-errno.ENOEXEC, -errno.EACCES, -errno.ENOMEM), error
        else:
            raise AssertionError("mutable copied XIP ELF was executable in place")
        print("[PASS] copied static XIP ELF is not accepted from mutable storage")


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("flash", type=Path)
    parser.add_argument("--qemu", default="qemu-system-xtensa")
    parser.add_argument("--rpc-timeout", type=float, default=8)
    parser.add_argument("--boot-seconds", type=float, default=3)
    parser.add_argument("--psram-mib", type=int, choices=(2, 4, 8))
    parser.add_argument("--expect-psram-exec", action="store_true")
    parser.add_argument("--expect-large-pie", action="store_true", help="Run optional large-pie.elf in rootfs")
    parser.add_argument("--expect-gdma", action="store_true")
    parser.add_argument("--efuse", type=Path)
    parser.add_argument("--secure", action="store_true")
    parser.add_argument("--encrypted", action="store_true")
    parser.add_argument("--expect-xip", action="store_true")
    parser.add_argument("--xip-only", action="store_true", help="Run the direct XIP lifecycle and read-only VFS tests without mutable filesystem stress")
    parser.add_argument("--expect-world1-unavailable", action="store_true")
    parser.add_argument("--expect-shared-sram", action="store_true")
    parser.add_argument("--uart-echo", action="store_true",
                        help="Verify UART1 TX and RX through an external QEMU serial echo")
    args = parser.parse_args()
    cmd = [args.qemu, "-M", "esp32s3", "-drive", f"file={args.flash},if=mtd,format=raw",
           "-display", "none", "-serial", "stdio", "-monitor", "none", "-nic", "none"]
    if args.efuse:
        cmd.extend(["-drive", f"file={args.efuse},if=none,format=raw,id=efuse",
                    "-global", "driver=nvram.esp32s3.efuse,property=drive,value=efuse"])
    if args.psram_mib: cmd.extend(["-m", f"{args.psram_mib}M"])
    with ExitStack() as stack:
        pass_fds = ()
        if args.uart_echo:
            echo, port = socket.socketpair()
            stack.enter_context(echo)
            stack.enter_context(port)
            pass_fds = (port.fileno(),)
            cmd += ["-chardev", f"socket,id=uart1,fd={port.fileno()}", "-serial", "chardev:uart1"]
        proc = stack.enter_context(subprocess.Popen(cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                                    bufsize=0, pass_fds=pass_fds))
        if args.uart_echo:
            port.close()
            echo_thread = Thread(target=echo_uart_probe, args=(echo,), daemon=True)
            echo_thread.start()
        wire = SerialPipe(proc, args.rpc_timeout)
        try:
            time.sleep(args.boot_seconds)
            assert dyadctl.xfer(wire, dyadctl.HC_PING)[2] == b"PONG"
            info = dyadctl.xfer(wire, dyadctl.HC_SYSINFO)[2]
            assert info[64] == 2, info
            if args.secure:
                assert b"secure boot verification succeeded" in wire.received, wire.received
                assert b"dyad stage0 secure boot" in wire.received, wire.received
                verified = wire.received.rfind(b"stage0: signature verified")
                entered = wire.received.rfind(b"stage0: enter kernel")
                assert 0 <= verified < entered, wire.received
                print("[PASS] Secure Boot ROM verification and authenticated stage0-to-kernel handoff")
            if args.encrypted:
                assert b"initialized (encrypted=1)" in wire.received, wire.received
                print("[PASS] encrypted flash and LittleFS mounted")
            usb = dyadctl.xfer(wire, dyadctl.HC_USB_STATE)[2]
            assert len(usb) == 12 and usb[0] == 0, usb
            print("[PASS] ESP32-S3 ROM boot, stage0, scheduler, two online cores, UART RPC and USB state")
            if args.expect_xip:
                assert b"XIP code and read-only data self-test passed" in wire.received, wire.received
                print("[PASS] flash mapping executes code and reads read-only data")
            if args.expect_world1_unavailable or b"World 1 disabled" in wire.received:
                try:
                    dyadctl.xfer(wire, dyadctl.HC_EXEC_PROTECTED, b"/bin/protected-hello.elf")
                except dyadctl.DeviceError as error:
                    assert error.status == -errno.EOPNOTSUPP, error
                else:
                    raise AssertionError("World 1 application started without confirmed protection")
                print("[PASS] World 1 launch fails closed when not available")
            total, free, psram_total, psram_free = struct.unpack_from("<IIII", dyadctl.xfer(wire, dyadctl.HC_MEMINFO)[2])
            if args.expect_shared_sram:
                assert b"shared internal executable/data SRAM enabled" in wire.received, wire.received
                print(f"[PASS] shared SRAM: internal heap {total} B total, {free} B free")
            if args.psram_mib:
                assert psram_total == args.psram_mib * 1024 * 1024, psram_total
                print(f"[PASS] {args.psram_mib} MiB PSRAM detected and attached to allocator")
            elif psram_total == 0:
                print("[PASS] boot without PSRAM")
            if args.expect_gdma:
                assert b"SRAM copy self-test passed (m2m_trig=" in wire.received, wire.received
                print("[PASS] boot GDMA internal SRAM copy self-test")
            if args.xip_only:
                test_xip(wire, check_mutable_copy=False)
                return
            root = Path(__file__).resolve().parents[1]
            app = (root / "build/apps/hello.elf").read_bytes()
            assert dyadctl.upload(wire, io.BytesIO(app), "/bin/uploaded.elf") == len(app)
            received = io.BytesIO()
            assert dyadctl.download(wire, "/bin/uploaded.elf", received) == len(app)
            assert received.getvalue() == app
            print("[PASS] host upload and download preserve every ELF byte")
            before = dyadctl.xfer(wire, dyadctl.HC_MEMINFO)[2]
            for n in (0, 1, 511, 512, 513, 1535, 1536, 1537, 4095, 4096, 4097, 65537):
                data = bytes((i ^ (i >> 8)) & 255 for i in range(n))
                path = "/tmp/rpc-boundary"
                assert dyadctl.upload(wire, io.BytesIO(data), path) == n
                out = io.BytesIO()
                assert dyadctl.download(wire, path, out) == n and out.getvalue() == data
                dyadctl.xfer(wire, dyadctl.HC_FS_UNLINK, path.encode())
            path = "/tmp/atomic"
            assert dyadctl.upload(wire, io.BytesIO(b"old"), path) == 3
            class Interrupted:
                count = 0
                def read(self, size):
                    self.count += 1
                    if self.count == 1: return bytes(size)
                    raise IOError("injected upload failure")
            try:
                dyadctl.upload(wire, Interrupted(), path)
            except IOError as error:
                assert str(error) == "injected upload failure"
            else:
                raise AssertionError("interrupted upload succeeded")
            target = io.BytesIO()
            assert dyadctl.download(wire, path, target) == 3 and target.getvalue() == b"old"
            assert dyadctl.upload(wire, io.BytesIO(b"new data"), path) == 8
            target = io.BytesIO()
            assert dyadctl.download(wire, path, target) == 8 and target.getvalue() == b"new data"
            s1 = dyadctl.xfer(wire, dyadctl.HC_FS_STATFS, b"/")[2]
            assert s1 == dyadctl.xfer(wire, dyadctl.HC_FS_STATFS, b"/")[2]
            dyadctl.xfer(wire, dyadctl.HC_FS_UNLINK, path.encode())
            print("[PASS] atomic upload rollback, replacement and cached filesystem usage")
            assert dyadctl.xfer(wire, dyadctl.HC_MEMINFO)[2] == before
            print("[PASS] 12 host transfer boundaries preserve bytes and release heap")
            run_app(wire, b"/bin/uploaded.elf", 2)
            run_app(wire, b"/bin/arena-large.elf", 0)
            run_app(wire, b"/bin/arena-large.elf", 0)
            run_app(wire, b"/bin/hello.elf", 2)
            print("[PASS] dynamic app executes beyond first IRAM slot, uses large data/stack and releases allocations")
            test_xip(wire, check_mutable_copy=True)

            fixed = struct.pack("<16sHHIIIIIHHHHHH", b"\x7fELF\x01\x01\x01", 2, 94, 1,
                                0x40390000, 52, 0, 0, 52, 32, 1, 0, 0, 0)
            fixed += struct.pack("<8I", 1, 84, 0x40390000, 0x40390000, 4, 4, 5, 4) + bytes(4)
            dyadctl.upload(wire, io.BytesIO(fixed), "/bin/fixed-exec.elf")
            try:
                spawn(wire, b"/bin/fixed-exec.elf")
            except dyadctl.DeviceError as error:
                assert error.status == (-errno.EACCES if args.secure else -errno.ENOEXEC), error
            else:
                raise AssertionError("fixed-address normal ELF accepted")
            print("[PASS] fixed-address normal ELF rejected")
            if args.expect_psram_exec:
                assert b"exec=1" in wire.received, wire.received
                free_before = struct.unpack_from("<I", dyadctl.xfer(wire, dyadctl.HC_MEMINFO)[2], 12)[0]
                run_app(wire, b"/bin/big_pie.elf", 0)
                run_app(wire, b"/bin/big_pie.elf", 0)
                free_after = struct.unpack_from("<I", dyadctl.xfer(wire, dyadctl.HC_MEMINFO)[2], 12)[0]
                assert free_after == free_before, (free_before, free_after)
                print(f"[PASS] large PSRAM executable code, data, relocations and repeated load/release ({free_after} B free)")
            if args.expect_large_pie:
                free_before = struct.unpack_from("<I", dyadctl.xfer(wire, dyadctl.HC_MEMINFO)[2], 12)[0]
                run_app(wire, b"/bin/large-pie.elf", 0)
                free_after = struct.unpack_from("<I", dyadctl.xfer(wire, dyadctl.HC_MEMINFO)[2], 12)[0]
                assert free_after == free_before, (free_before, free_after)
                print("[PASS] >1 MiB RX image fits in 2 MiB PSRAM without duplicate code backing")
            if args.secure:
                unlisted = (root / "build/apps/hello.elf").read_bytes() + b"unlisted"
                dyadctl.upload(wire, io.BytesIO(unlisted), "/bin/unlisted.elf")
                try:
                    spawn(wire, b"/bin/unlisted.elf")
                except dyadctl.DeviceError as error:
                    assert error.status == -errno.EACCES, error
                else:
                    raise AssertionError("unlisted ELF was accepted")
                print("[PASS] authenticated ELF allowlist rejects modified executable")
            run_app(wire, b"/bin/region_probe.elf", 0)
            run_app(wire, b"/bin/crypto_test.elf", 0)
            run_app(wire, b"/bin/crypto_ext.elf", 0)
            print("[PASS] AES-256 ECB, AES-128 CBC/CTR/GCM, SHA-1/384/512/512-256 and RSA MUL vectors")
            run_app(wire, b"/bin/hw_probe.elf", 0)
            assert b"PIE/SIMD + FPU self-test mask=0x7" in wire.received, wire.received
            print("[PASS] PIE/SIMD + FPU, RNG, Wi-Fi/BLE/RF, dynamic pin guard, UART1 configuration and TX, RMT, MCPWM, I2S, TWAI configuration and status, SDMMC, LCD_CAM, I2C, RTC")
            baseline = dyadctl.pm_state(dyadctl.xfer(wire, dyadctl.HC_PM_STATE)[2])
            assert len(baseline["units"]) == 24, len(baseline["units"])
            for unit in (0, 1):
                assert baseline["units"][unit]["refs"] == 0, baseline
            time.sleep(0.08)
            suspended = dyadctl.pm_state(dyadctl.xfer(wire, dyadctl.HC_PM_STATE)[2])
            assert all(suspended["units"][i]["enabled"] == 0 for i in range(24) if suspended["units"][i]["refs"] == 0), suspended
            assert all(suspended["units"][i]["enabled"] == 0 for i in (0, 1, 2, 3, 4, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23)), suspended
            print("[PASS] all unused peripheral clocks gated OFF")
            dyadctl.xfer(wire, dyadctl.HC_PM_POLICY, bytes((0, 1)))
            pinned = dyadctl.pm_state(dyadctl.xfer(wire, dyadctl.HC_PM_STATE)[2])
            assert pinned["units"][0]["enabled"] == 1 and pinned["units"][0]["policy"] == 1, pinned
            run_app(wire, b"/bin/crypto_test.elf", 0)
            dyadctl.xfer(wire, dyadctl.HC_PM_POLICY, bytes((0, 0)))
            time.sleep(0.08)
            resumed = dyadctl.pm_state(dyadctl.xfer(wire, dyadctl.HC_PM_STATE)[2])
            assert resumed["units"][0]["resumes"] > baseline["units"][0]["resumes"], resumed
            assert resumed["units"][0]["suspends"] > baseline["units"][0]["suspends"], resumed
            assert resumed["units"][0]["enabled"] == 0, resumed
            dyadctl.xfer(wire, dyadctl.HC_POWER_CTL, struct.pack("<II", 1, 2))
            low = dyadctl.pm_state(dyadctl.xfer(wire, dyadctl.HC_PM_STATE)[2])
            assert low["cpu_mhz"] == 80, low
            dyadctl.xfer(wire, dyadctl.HC_POWER_CTL, struct.pack("<II", 1, 0))
            high = dyadctl.pm_state(dyadctl.xfer(wire, dyadctl.HC_PM_STATE)[2])
            assert high["cpu_mhz"] == 240, high
            print("[PASS] runtime PM clock suspend/resume, active leases, policy and CPU governors")
            run_app(wire, b"/bin/checkpoint_probe.elf", 0)
            run_app(wire, b"/bin/smp_bench.elf", 0)
            print("[PASS] application stack, checkpoint and immediate SMP affinity")
            print("[PASS] AES-128 encrypt/decrypt and SHA-256 known-answer vectors")
            logs = bytearray()
            for _ in range(12):
                logs.extend(dyadctl.xfer(wire, dyadctl.HC_LOG_READ)[2])
            assert b"hello from userspace!" in logs, logs
            assert b"smp_bench: self-affinity PASS" in logs, logs
            assert b"smp_bench: SRAM executable" in logs, logs
            print("[PASS] small PIE selected internal SRAM automatically")
            print("[PASS] LittleFS upload, executable ELF, syscalls, region handles, exit and reaping")
            first = spawn(wire, b"/bin/preempt-a.elf")
            second = spawn(wire, b"/bin/preempt-b.elf")
            wait_app(wire, first, 0)
            wait_app(wire, second, 0)
            for _ in range(8):
                dyadctl.xfer(wire, dyadctl.HC_LOG_READ)
            log = bytes(wire.received)
            starts = [log.index(b"preempt " + tag + b" start") for tag in (b"a", b"b")]
            ends = [log.index(b"preempt " + tag + b" end") for tag in (b"a", b"b")]
            assert max(starts) < min(ends), (starts, ends)
            print("[PASS] timer preemption between two CPU-bound ELF processes pinned to CPU0")
            for path in (b"/bin/dyad_bench.elf", b"/xip/dyad_bench.elf"):
                run_app(wire, path, 0)
                bench_log = b"".join(dyadctl.xfer(wire, dyadctl.HC_LOG_READ)[2] for _ in range(12))
                assert b"PASS cpu " in bench_log and b"PASS cpu_max" in bench_log, bench_log
            print("[PASS] PIE and flash XIP core benchmark with warmed median")
            if args.uart_echo:
                run_app(wire, b"/bin/comm_demo.elf", 0)
                uart_log = b"".join(dyadctl.xfer(wire, dyadctl.HC_LOG_READ)[2] for _ in range(12))
                assert b"comm_demo: PASS" in uart_log, uart_log
                assert b"comm_demo: uart1 loopback skipped" not in uart_log, uart_log
                print("[PASS] UART1 transmitted and received PING through the QEMU serial backend")
        except Exception:
            print(wire.received.decode("utf-8", errors="replace"), file=sys.stderr)
            raise
        finally:
            proc.kill()
            proc.wait()
            if args.uart_echo:
                echo_thread.join(timeout=2)

if __name__ == "__main__":
    main()
