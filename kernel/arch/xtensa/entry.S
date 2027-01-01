/* SPDX-License-Identifier: GPL-3.0-or-later */
    .section .entry.text, "ax"
    .global _start
    .type _start, @function
    .align 4
_start:
    movi    a0, 15
    wsr.ps  a0
    rsync
    /* No live caller after the loader jump. Commit WINDOWBASE last:
       a0..a15 name a different bank after RSYNC. */
    movi    a0, 0
    wsr.intenable a0
    movi    a2, 1
    wsr.windowstart a2
    wsr.windowbase a0
    rsync

    movi    a1, _boot_stack_top
    addi    a1, a1, -64
    addi    a0, a1, 64
    addi    a2, a1, -12
    s32i    a0, a2, 0
    movi    a0, 0
    wsr.excsave6 a0
    movi    a2, _vector_base
    wsr.vecbase a2
    rsync

    movi    a2, _bss_start
    movi    a3, _bss_end
    movi    a4, 0
.Lzero_bss:
    bgeu    a2, a3, .Lbss_done
    s32i    a4, a2, 0
    addi    a2, a2, 4
    j       .Lzero_bss
.Lbss_done:
    movi    a2, 0x0004000f
    wsr.ps  a2
    rsync
    movi    a4, kernel_main
    callx4  a4
.Lhang:
    waiti   15
    j       .Lhang

    .global _ap_start
    .type _ap_start, @function
    .align 4
_ap_start:
    movi    a0, 15
    wsr.ps  a0
    rsync
    /* No live caller after the loader jump. Commit WINDOWBASE last:
       a0..a15 name a different bank after RSYNC. */
    movi    a0, 0
    wsr.intenable a0
    movi    a2, 1
    wsr.windowstart a2
    wsr.windowbase a0
    rsync
    movi    a1, _ap_stack_top
    l32i    a1, a1, 0
    addi    a1, a1, -64
    addi    a0, a1, 64
    addi    a2, a1, -12
    s32i    a0, a2, 0
    movi    a0, 0
    wsr.excsave6 a0
    movi    a2, _vector_base
    wsr.vecbase a2
    rsync
    movi    a2, 0x0004000f
    wsr.ps  a2
    rsync
    movi    a4, ap_main
    callx4  a4
.Lap_hang:
    waiti   15
    j       .Lap_hang

    /* Probe copied to PSRAM; call0 preserves a3 as the windowed return address. */
    .section .iram1.text, "ax"
    .align 4
    .global psram_probe_stub_start, psram_probe_stub_end
psram_probe_stub_start:
    movi    a2, 90
    ret
    .align 4
psram_probe_stub_end:
    .global psram_probe_call, psram_probe_fail
    .type psram_probe_call, @function
psram_probe_call:
    entry   a1, 32
    mov     a3, a0
    callx0  a2
    mov     a0, a3
    retw
psram_probe_fail:
    movi    a2, -1
    mov     a0, a3
    retw
