#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Link and pack immutable, directly mapped Xtensa ELF applications.

The catalog resides in the signed kernel DROM segment. ESP32-S3's shared MMU
provides the corresponding IROM alias. PT_LOAD offsets are normalized to the
actual mapped addresses; applications remain ordinary stripped ELF32 files.
"""
import argparse
import hashlib
import struct
import subprocess
import tempfile
from pathlib import Path

I_ALIAS = 0x06000000
DATA_BASE = 0x3FCE0000
DATA_LIMIT = 0x3FCEFC00
ENTRY = struct.Struct("<32sII32s")
HEADER = struct.Struct("<4sIII")
EH = struct.Struct("<16sHHIIIIIHHHHHH")
PH = struct.Struct("<8I")


def align(n, a=32):
    return (n + a - 1) & -a


def pack_elf(raw, base, data_base):
    eh = list(EH.unpack_from(raw))
    if eh[0][:7] != b"\x7fELF\x01\x01\x01" or eh[1:4] != [2, 94, 1] or eh[9] != PH.size:
        raise ValueError("expected static Xtensa ELF32")
    if eh[5] > len(raw) or eh[10] > (len(raw) - eh[5]) // PH.size:
        raise ValueError("bad program header table")
    loads, writable, text = [], None, None
    end = 0x100
    for i in range(eh[10]):
        ph = list(PH.unpack_from(raw, eh[5] + i * PH.size))
        typ, off, va, _, fs, ms, flags, pa = ph
        if typ != 1:
            raise ValueError("unexpected program header")
        if not ms:
            continue
        if fs > ms or off + fs > len(raw) or pa > 32 or va % 4:
            raise ValueError("invalid load segment")
        if flags == 6:
            if writable is not None or va != data_base or va + ms > DATA_LIMIT:
                raise ValueError("invalid XIP writable segment or static RAM exhausted")
            writable = (ph, raw[off:off + fs])
            continue
        if flags not in (4, 5) or fs != ms:
            raise ValueError("XIP code/rodata must be immutable")
        mapped = va - base - (I_ALIAS if flags == 5 else 0)
        if mapped < 0x100 or mapped % 32:
            raise ValueError("invalid XIP mapping")
        if flags == 5:
            if text is not None or not va <= eh[4] < va + fs:
                raise ValueError("invalid XIP entry")
            text = ph
        for p, _ in loads:
            if mapped < p[1] + p[4] and p[1] < mapped + fs:
                raise ValueError("overlapping XIP load segments")
        ph[1], ph[7] = mapped, 32
        loads.append((ph, raw[off:off + fs]))
        end = max(end, mapped + fs)
    if text is None:
        raise ValueError("no executable segment")
    data_end = data_base
    if writable:
        ph, payload = writable
        ph[1], ph[7] = align(end), 32
        loads.append((ph, payload))
        end = ph[1] + ph[4]
        data_end = align(ph[2] + ph[5])
    # Keep standard ELF and program headers, omit linker-only section metadata.
    eh[5], eh[6], eh[10], eh[11], eh[12], eh[13] = EH.size, 0, len(loads), 0, 0, 0
    if EH.size + len(loads) * PH.size > 0x100:
        raise ValueError("XIP header overflow")
    out = bytearray(end)
    EH.pack_into(out, 0, *eh)
    for i, (ph, payload) in enumerate(loads):
        PH.pack_into(out, EH.size + i * PH.size, *ph)
        out[ph[1]:ph[1] + len(payload)] = payload
    return bytes(out), data_end


def build(args):
    symbols = subprocess.check_output([args.nm, args.kernel], text=True)
    base = int(next(line.split()[0] for line in symbols.splitlines()
                    if line.split()[-1] == "_xip_catalog_start"), 16)
    if base % 32 or not 0x3CB00000 <= base < 0x3CBC0000:
        raise ValueError("invalid kernel XIP catalog address")
    if not 0 < len(args.app) <= 64:
        raise ValueError("invalid application count")
    out = bytearray(align(HEADER.size + len(args.app) * ENTRY.size))
    data_base = DATA_BASE
    names = set()
    with tempfile.TemporaryDirectory() as td:
        for i, app in enumerate(args.app):
            name, obj = app.split("=", 1)
            if not name.isascii() or not name.endswith(".elf") or "/" in name or len(name) >= 32 or name in names:
                raise ValueError("invalid or duplicate XIP application name")
            names.add(name)
            elf = Path(td) / name
            offset = align(len(out))
            out.extend(bytes(offset - len(out)))
            subprocess.run([args.ld, "-nostdlib", "--gc-sections", "-z", "max-page-size=32",
                            "-T", args.script, f"--defsym=xip_file_base={base + offset:#x}",
                            f"--defsym=xip_data_base={data_base:#x}", "-o", str(elf),
                            args.crt, obj, args.lib], check=True)
            packed, data_base = pack_elf(elf.read_bytes(), base + offset, data_base)
            ENTRY.pack_into(out, HEADER.size + i * ENTRY.size, name.encode(), offset,
                            len(packed), hashlib.sha256(packed).digest())
            out.extend(packed)
    HEADER.pack_into(out, 0, b"DXIP", 1, len(args.app), data_base - DATA_BASE)
    if base + len(out) > 0x3CBC0000:
        raise ValueError("XIP catalog exceeds kernel DROM window")
    Path(args.output).write_bytes(out)


def main():
    p = argparse.ArgumentParser(description=__doc__)
    for name in ("nm", "ld", "kernel", "script", "crt", "lib", "output"):
        p.add_argument("--" + name, required=True)
    p.add_argument("--app", action="append", default=[])
    build(p.parse_args())


if __name__ == "__main__":
    main()
