/* SPDX-License-Identifier: GPL-3.0-or-later */
    .section .entry.text, "ax"
    .global _start
    .type _start, @function
    .align 4
_start:
    entry   a1, 32
    mov     a10, a2
    mov     a11, a3
    call8   main
    call8   _exit
    retw
