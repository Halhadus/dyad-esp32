#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
import argparse
import os
from pathlib import Path
import select
import re
import struct
import subprocess
import sys
import time

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))
import dyadctl


class SerialPipe:
    def __init__(self, proc, timeout=4.0):
        self.proc = proc
        self.timeout = timeout
        self.received = bytearray()

    def write(self, data):
        n = self.proc.stdin.write(data)
        self.proc.stdin.flush()
        return n

    def read(self, length):
        readable, _, _ = select.select([self.proc.stdout], [], [], self.timeout)
        if not readable:
            return b""
        data = os.read(self.proc.stdout.fileno(), length)
        self.received.extend(data)
        return data

    def drain(self, wait=0.15):
        out = bytearray()
        deadline = time.monotonic() + wait
        while time.monotonic() < deadline:
            r, _, _ = select.select([self.proc.stdout], [], [], 0.05)
            if not r:
                continue
            chunk = os.read(self.proc.stdout.fileno(), 4096)
            if not chunk:
                break
            out.extend(chunk)
            self.received.extend(chunk)
        return bytes(out)

    def wait_prompt(self, timeout=15.0):
        deadline = time.monotonic() + timeout
        buf = bytearray()
        while time.monotonic() < deadline:
            self.write(b"\r\n")
            poll_end = min(deadline, time.monotonic() + 0.6)
            while time.monotonic() < poll_end:
                r, _, _ = select.select([self.proc.stdout], [], [], 0.1)
                if not r:
                    continue
                chunk = os.read(self.proc.stdout.fileno(), 4096)
                if not chunk:
                    raise RuntimeError("QEMU exited before shell prompt appeared")
                buf.extend(chunk)
                self.received.extend(chunk)
                if b"dyad:" in buf and buf.rstrip().endswith(b">"):
                    return
        raise TimeoutError(f"shell prompt not seen within {timeout}s:\n{buf.decode('ascii', errors='replace')}")

    def send_cmd(self, cmd, expect_substrs=(), timeout=6.0):
        self.drain(0.05)
        self.write((cmd + "\r\n").encode("ascii"))
        buf = bytearray()
        expected = [s.encode("ascii") for s in expect_substrs]
        deadline = time.monotonic() + timeout
        while time.monotonic() < deadline:
            r, _, _ = select.select([self.proc.stdout], [], [], 0.1)
            if not r:
                continue
            chunk = os.read(self.proc.stdout.fileno(), 4096)
            if not chunk:
                break
            buf.extend(chunk)
            self.received.extend(chunk)
            # Wait until a newline (echo finished) precedes the final dyad prompt.
            nl = buf.find(b"\n")
            if (nl >= 0 and b"dyad:" in buf[nl:] and buf.rstrip().endswith(b">")
                    and all(marker in buf for marker in expected)):
                break
        text = buf.decode("ascii", errors="replace")
        for s in expect_substrs:
            assert s in text, f"command {cmd!r} missing {s!r} in output:\n{text}"
        return text


def test_process_exit(wire, fixture):
    baseline = wire.send_cmd("cat /proc/ps", ["TID"])
    for kind, expected in (("normal", 17), ("remote", 137)):
        log_start = len(wire.received)
        remote_path = f"/bin/{kind}-exit.elf"
        with fixture.open("rb") as app:
            dyadctl.upload(wire, app, remote_path)
        output = wire.send_cmd(f"exec {remote_path} bg", ["pid="])
        pid = int(re.search(r"pid=(\d+)", output).group(1))
        deadline = time.monotonic() + 6
        if kind == "remote":
            while b"proc_exit_probe ready" not in wire.received[log_start:]:
                if time.monotonic() >= deadline:
                    raise TimeoutError("Process did not start both workers")
                wire.drain(0.1)
            wire.send_cmd(f"kill {pid}")
        while time.monotonic() < deadline:
            listing = wire.send_cmd("ps", ["PID"])
            if re.search(rf"^\s*{pid}\s+0\s+ZOMBIE\s", listing, re.MULTILINE):
                break
        else:
            raise TimeoutError(f"{kind} process did not become a zombie")

        # Both fixtures and hello.elf are linked for arena 0.
        wire.send_cmd("exec /bin/hello.elf", ["exited status=2"], timeout=8.0)
        listing = wire.send_cmd("ps", ["PID"])
        assert re.search(rf"^\s*{pid}\s+0\s+ZOMBIE\s", listing, re.MULTILINE), listing

        result = dyadctl.xfer(wire, dyadctl.HC_WAITPID, struct.pack("<i", pid))[2]
        assert struct.unpack("<ii", result) == (pid, expected), result
        assert wire.send_cmd("cat /proc/ps", ["TID"]).count("uthread") == baseline.count("uthread")
    print("[PASS] normal exit and cross-core SIGKILL release the ELF arena while the status remains waitable")


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("flash", type=Path)
    parser.add_argument("--qemu", default="qemu-system-xtensa")
    parser.add_argument("--boot-seconds", type=float, default=15.0)
    parser.add_argument("--psram-mib", type=int, choices=(2, 4, 8))
    parser.add_argument("--hardware-bench", action="store_true",
                        help="Require UART and TWAI loopback in the hardware benchmark")
    args = parser.parse_args()
    fixture = ROOT / "build/apps/proc_exit_probe.elf"
    subprocess.run(["make", "-s", "-C", str(ROOT / "sdk"), "../build/apps/proc_exit_probe.elf"], check=True)
    cmd = [args.qemu, "-M", "esp32s3", "-drive", f"file={args.flash},if=mtd,format=raw",
           "-display", "none", "-serial", "stdio", "-monitor", "none", "-nic", "none"]
    if args.psram_mib:
        cmd.extend(["-m", f"{args.psram_mib}M"])

    with subprocess.Popen(cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE, bufsize=0) as proc:
        wire = SerialPipe(proc)
        try:
            wire.wait_prompt(args.boot_seconds)

            # Interactive terminal checks
            wire.send_cmd("help", ["sys:", "fs:", "run:", "hw:"])
            version = (ROOT / "VERSION").read_text().strip()
            wire.send_cmd("uname", [f"dyad {version}", "cpus=2"])
            wire.send_cmd("crash", ["no crash dump"])
            wire.send_cmd("cat /proc/last_panic", ["no crash dump"])
            wire.send_cmd("ls /proc", ["version", "meminfo", "heap", "slab", "ps", "log", "trace", "irqs", "dma", "accel", "rgroups", "zones", "ipc", "blk", "mounts"])
            wire.send_cmd("cat /proc/heap", ["internal:", "invalid_frees=0", "double_frees=0"])
            wire.send_cmd("cat /proc/slab", ["size=32", "size=256", "spills="])
            wire.send_cmd("cat /proc/ps", ["TID", "HWM/STK", "init"])
            wire.send_cmd("cat /proc/accel", ["aes", "sha", "rsa"])
            wire.send_cmd("cat /proc/zones", ["zone=", "zpool=", "dedup="])
            wire.send_cmd("log mode debug", ["mode=debug"])
            wire.send_cmd("log stats", ["mode=", "total=", "ring="])
            wire.send_cmd("log mode normal", ["mode=normal"])
            wire.send_cmd("trace", ["events="])
            wire.send_cmd("irq", ["storm_limit=", "cpu1_park_us=", "smp_ipi", "gdma_rx0"])
            wire.send_cmd("dma", ["tx", "rx"])
            wire.send_cmd("accel", ["aes"])
            wire.send_cmd("rgroup", ["root", "wt="])
            wire.send_cmd("qos", ["degrade_level="])
            wire.send_cmd("sched", ["load"])
            wire.send_cmd("lock", ["dyad:"])
            wire.send_cmd("blk", ["io_sched="])
            wire.send_cmd("ipc", ["mq"])
            wire.send_cmd("devices", ["uart0"])
            wire.send_cmd("zones", ["zone="])
            wire.send_cmd("mounts", ["/"])
            wire.send_cmd("perf", ["ccount=", "mhz="])
            wire.send_cmd("bootinfo", ["kernel=0x", "stage0=19"])
            mem_free = r"internal: (\d+)/"
            mem_before = re.search(mem_free, wire.send_cmd("mem", ["internal:"]))
            assert mem_before is not None
            wire.send_cmd("selftest", ["dsp: PASS", "cache: PASS", "timer: PASS", "heap: PASS", "selftest: PASS"])
            mem_after = re.search(mem_free, wire.send_cmd("mem", ["internal:"]))
            assert mem_after is not None and mem_before.group(1) == mem_after.group(1)
            print("[PASS] DSP self-test leaves the shell heap unchanged")
            wire.send_cmd("pwd", ["/"])
            wire.send_cmd("uptime", [" s"])
            wire.send_cmd("mem", ["internal:", "psram:"])
            wire.send_cmd("df /", ["bsize=", "blocks=", "avail="])
            wire.send_cmd("ps", ["PID", "kernel", "RUN"])
            wire.send_cmd("ls /bin", ["hello.elf", "hw_probe.elf", "dyad_bench.elf", "smp_bench.elf"])
            wire.send_cmd("ls /dev", ["uio/", "radio", "debug", "aes", "tty", "uart0", "spi2", "uhci0"])
            wire.send_cmd("ls /dev/uio", ["uart0", "usb_sjtag", "rmt"])
            wire.send_cmd("log console", ["uart0=1", "usb=1"])
            wire.send_cmd("dev", ["/dev/debug", "/dev/gpio_info", "/dev/radio", "/dev/uio/uart0", "/dev/uio/usb_sjtag"])

            # Filesystem read/write utilities
            wire.send_cmd("mkdir /shtest", ["dyad:"])
            wire.send_cmd("cd /shtest", ["dyad:/shtest>"])
            wire.send_cmd("pwd", ["/shtest"])
            wire.send_cmd("echo hello dyadsh > a.txt", ["dyad:/shtest>"])
            wire.send_cmd("echo line2 >> a.txt", ["dyad:/shtest>"])
            wire.send_cmd("cat a.txt", ["hello dyadsh", "line2"])
            wire.send_cmd("cp a.txt b.txt", ["dyad:/shtest>"])
            wire.send_cmd("mv b.txt c.txt", ["dyad:/shtest>"])
            wire.send_cmd("ls", ["a.txt", "c.txt"])
            wire.send_cmd("stat c.txt", ["type=file", "size="])
            wire.send_cmd("hexdump c.txt 16", ["0000:", "hello"])
            wire.send_cmd("touch d.txt", ["dyad:/shtest>"])
            wire.send_cmd("rm a.txt", ["dyad:/shtest>"])
            wire.send_cmd("rm c.txt", ["dyad:/shtest>"])
            wire.send_cmd("rm d.txt", ["dyad:/shtest>"])
            wire.send_cmd("cd /", ["dyad:/>"])
            wire.send_cmd("rmdir /shtest", ["dyad:/>"])

            # Hardware / subsystem CLI checks
            wire.send_cmd("pm", ["cpu=", "gov=", "AES", "SARADC", "en=0"])
            wire.send_cmd("pin", ["3:free", "19:usb_dm", "20:usb_dp", "43:uart0_tx", "44:uart0_rx", "21:led_rgb", "45:strapping_reserved"])
            wire.send_cmd("dbg", ["core0: sp_mon=1", "core1: sp_mon=1", "guard_switches=", "ccount="])
            wire.send_cmd("cache", ["icache_line=", "dcache_line="])
            wire.send_cmd("wdt", ["mwdt0=", "rwdt="])
            wire.send_cmd("timer", ["now=", "tick_hz="])
            wire.send_cmd("rng 8", ["bytes=", "health_fail="])
            wire.send_cmd("radio caps", ["wifi=1", "ble=1", "coex=1", "tx_rx_ready=0"])
            wire.send_cmd("radio on", ["radio powered on"])
            wire.send_cmd("radio mode loopback 1 10", ["radio mode=loopback"])
            wire.send_cmd("radio tx ping123", ["tx=7B"])
            wire.send_cmd("radio rx", ["rx=7B: ping123"])
            wire.send_cmd("radio off", ["radio powered off"])
            wire.send_cmd("dsp", ["pie=", "fpu=", "selftest="])
            wire.send_cmd("dsp bench", ["ext_mask=0x3f"])
            wire.send_cmd("usb", ["mode=0"])
            wire.send_cmd("efuse", ["mac=", "secure_boot="])
            wire.send_cmd("btn", ["pressed="])
            wire.send_cmd("temp", ["temp="])
            gdma_counters = r"periph_bytes=\d+|timeouts=\d+ errors=\d+"
            gdma_fields = ["periph_bytes=", "timeouts="]
            gdma_before = re.findall(gdma_counters, wire.send_cmd("dma", gdma_fields))
            assert len(gdma_before) == 2, gdma_before
            wire.send_cmd("exec /bin/hello.elf", ["exited status=2"], timeout=8.0)
            gdma_after = re.findall(gdma_counters, wire.send_cmd("dma", gdma_fields))
            assert gdma_after == gdma_before, (gdma_before, gdma_after)
            print("[PASS] ELF loading leaves peripheral DMA counters unchanged")
            output = wire.send_cmd("exec /bin/smp_bench.elf bg", ["pid="])
            pid = int(re.search(r"pid=(\d+)", output).group(1))
            deadline = time.monotonic() + 15
            while time.monotonic() < deadline:
                result = dyadctl.xfer(wire, dyadctl.HC_WAITPID, struct.pack("<i", pid))[2]
                done, status = struct.unpack("<ii", result)
                if done:
                    assert (done, status) == (pid, 0), (done, status)
                    break
                time.sleep(0.05)
            else:
                raise TimeoutError("SMP benchmark did not exit")
            heap_line = r"internal: total=\d+ free=\d+ largest=\d+"
            heap_before = re.search(heap_line, wire.send_cmd("cat /proc/heap", ["internal:"]))
            assert heap_before is not None
            wire.send_cmd("exec /bin/uio_led.elf", ["uio_led done", "exited status=0"])
            heap_after = re.search(heap_line, wire.send_cmd("cat /proc/heap", ["internal:"]))
            assert heap_after is not None and heap_before.group() == heap_after.group()
            print("[PASS] UIO claim and release without IRQ leaves the internal heap unchanged")
            wire.send_cmd("bench core", ["PASS bench_done", "exited status=0"], timeout=12.0)
            dma_errors = r"timeouts=\d+ errors=\d+"
            errors_before = re.search(dma_errors, wire.send_cmd("dma", ["timeouts="]))
            assert errors_before is not None
            hardware_expected = ["PASS gdma_copies", "PASS sha_all mask=127", "PASS gptimers mask=15",
                                 "PASS fpu_context", "PASS pie_context", "PASS uio_irq", "PASS gdma_hw_delta timeouts=0 errors=0"]
            if args.hardware_bench:
                hardware_expected += ["PASS bench_hw_done", "exited status=0"]
            for _ in range(3):
                wire.send_cmd("bench hw", hardware_expected, timeout=12.0)

            errors_after = re.search(dma_errors, wire.send_cmd("dma", ["timeouts="]))
            assert errors_after is not None and errors_before.group() == errors_after.group()
            print("[PASS] SHA and all four GPTimers in three consecutive hardware benchmark runs")

            test_process_exit(wire, fixture)
            wire.send_cmd("exec /bin/normal-exit.elf", ["proc_exit_probe ready", "exited status=17"])
            wire.send_cmd("sleep light 10", ["woke from light sleep"])
            wire.send_cmd("exec /bin/hello.elf", ["exited status=2"])

            # Verify binary dyadctl framing still coexists on the exact same serial port
            assert dyadctl.xfer(wire, dyadctl.HC_PING)[2] == b"PONG"
            print("[PASS] dyadsh interactive terminal (fs, sys, procfs, kernel diagnostics, bench, selftest, hw CLI, exec) + binary RPC coexistence")
        finally:
            proc.terminate()
            try:
                proc.wait(timeout=2)
            except subprocess.TimeoutExpired:
                proc.kill()


if __name__ == "__main__":
    main()
