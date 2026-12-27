# SPDX-License-Identifier: GPL-3.0-or-later
"""Exercise the S3 loader's C control flow on a host, never generating firmware."""
from pathlib import Path
from tempfile import TemporaryDirectory
import subprocess
import re
import sys

root = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(root / 'tools'))
import secure_image

def check_arch():
    arch = root / 'kernel/arch/xtensa'
    vectors = (arch / 'vectors.S').read_text()
    entry = (arch / 'entry.S').read_text()
    offsets = [0] + [int(v, 16) for v in re.findall(r'\.org\s+(0x\w+)', vectors)]
    assert offsets == [*range(0, 0x380, 64), 0x3c0]
    assert re.findall(r'^\s+save_bank (\d+)', vectors, re.M) == ['64','176','240','304']
    assert re.findall(r'^\s+load_bank (\d+)', vectors, re.M) == ['176','240','304','64']
    assert '#define PROC_FRAME_WORDS 76u' in (root/'kernel/include/dyad/proc.h').read_text()
    assert entry.count('wsr.vecbase') == 2
    for src in (entry, vectors):
        for after in src.split('wsr.windowbase')[1:]:
            assert after.splitlines()[1].strip() == 'rsync'
    gate = vectors.split('_protected_gate:\n', 1)[1].split('.global _world1_probe_instruction', 1)[0]
    assert re.search(r'\.rept WCL_MESSAGE_LAST\s+addi\s+a2, a2, 1\s+s32i\s+a2, a0, 0', gate)
    assert all(re.fullmatch(r'\s+(?:l32i\s+a2, a0, 0|s32i\s+a2, a0, 0)', line)
               for line in gate.splitlines() if re.search(r'\b[ls]32[ir]\b', line))
    assert re.search(r'l32i\s+a2, a0, 0\s+memw\s+rsr.excsave5', gate)
    assert 'j       _vec_user_exc' in gate
    print('[PASS] S3 vector offsets, trap frame and World 1 entry handshake')

def host_loader():
    # Substitute register/ROM access only in a temporary host translation unit.
    # The slot parser, bounds, validation decisions and map_xip are from stage0.
    src = (root / 'stage0/main.c').read_text().split('__attribute__((section(".entry.text")))')[0]
    src = src[:src.index('static void feed_rwdt')] + 'static void feed_rwdt(void) {}\n' + src[src.index('static int read_next'):]
    src = src.replace('volatile uint32_t *dst = (volatile uint32_t *)(uintptr_t)addr;', 'volatile uint32_t *dst = ram;')
    src = src.replace('*(volatile uint32_t *)(uintptr_t)reg &= ~mask;', 'gates[reg == ICACHE_CTRL1] &= ~mask;')
    src = re.sub(r'\*\(volatile uint32_t \*\)\(uintptr_t\)\(DR_EXTMEM_MMU_DBUS \+ (.+?) \* 4u\)', r'mmu[\1]',src)
    src = src.replace('(const volatile uint32_t *)(uintptr_t)DROM', 'flash')
    src = re.sub(r'__asm__ volatile\("memw[^;"]*(?:; isync)?" ::: "memory"\);','',src)
    assert '__asm__' not in src and '*(volatile uint32_t *)(uintptr_t)' not in src
    return '''#include <stdint.h>
#include <stdio.h>
#include <assert.h>
#include <string.h>
static uint32_t ram[8], gates[2], mmu[512], flash[0x0d0000/4];
''' + src + (root/'tests/boot_rom_model.inc').read_text()

def check_signing_size(tmp):
    for size in (0, 0x11000, 0x0c0000):
        with (tmp/'kernel-image.bin').open('wb') as f:
            f.truncate(size)
        try:
            secure_image.package(tmp,[tmp/'unused'],None,None,tmp/'out')
        except ValueError as err:
            assert '64 KiB' in str(err)
        else:
            raise AssertionError('expected signing preflight rejection')
    print('[PASS] signing rejects empty, unaligned and oversized kernels')

if __name__ == '__main__':
    check_arch()
    with TemporaryDirectory() as d:
        tmp = Path(d)
        check_signing_size(tmp)
        exe = tmp/'loader'
        subprocess.run(['gcc','-std=gnu11','-O2','-fno-builtin','-fno-strict-aliasing',
                        '-x','c','-','-o',str(exe)],input=host_loader(),text=True,check=True)
        subprocess.run([str(exe)],check=True)
