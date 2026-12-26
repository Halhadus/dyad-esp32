#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
import hashlib
import os
import sys
from pathlib import Path
from tempfile import NamedTemporaryFile

if len(sys.argv) < 2:
    raise SystemExit("usage: app_digests.py <out.h> [app.elf ...]")
out = Path(sys.argv[1])
digests = [hashlib.sha256(Path(arg).read_bytes()).digest() for arg in sys.argv[2:]]
rows = ["    { " + ", ".join(f"0x{byte:02x}" for byte in digest) + " }," for digest in digests]
header = "static const uint8_t trusted_apps[][32] = {\n" + "\n".join(rows) + "\n};\n"
if not out.exists() or out.read_text() != header:
    out.parent.mkdir(parents=True, exist_ok=True)
    with NamedTemporaryFile("w", dir=out.parent, prefix=".app_digests-", delete=False) as tf:
        tf.write(header)
        tmp = Path(tf.name)
    os.chmod(tmp, 0o644)
    tmp.replace(out)
