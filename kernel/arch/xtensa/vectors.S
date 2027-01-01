/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "wcl.h"
    .section .vectors, "ax"
    .balign 1024
    .global _vector_base
_vector_base:
_vec_window_overflow4:
    s32e    a0, a5, -16
    s32e    a1, a5, -12
    s32e    a2, a5, -8
    s32e    a3, a5, -4
    rfwo

    .org 0x0040
_vec_window_underflow4:
    l32e    a0, a5, -16
    l32e    a1, a5, -12
    l32e    a2, a5, -8
    l32e    a3, a5, -4
    rfwu

    .org 0x0080
_vec_window_overflow8:
    s32e    a0, a9, -16
    l32e    a0, a1, -12
    s32e    a1, a9, -12
    s32e    a2, a9, -8
    s32e    a3, a9, -4
    s32e    a4, a0, -32
    s32e    a5, a0, -28
    s32e    a6, a0, -24
    s32e    a7, a0, -20
    rfwo

    .org 0x00c0
_vec_window_underflow8:
    l32e    a0, a9, -16
    l32e    a1, a9, -12
    l32e    a2, a9, -8
    l32e    a7, a1, -12
    l32e    a3, a9, -4
    l32e    a4, a7, -32
    l32e    a5, a7, -28
    l32e    a6, a7, -24
    l32e    a7, a7, -20
    rfwu

    .org 0x0100
_vec_window_overflow12:
    s32e    a0, a13, -16
    l32e    a0, a1, -12
    s32e    a1, a13, -12
    s32e    a2, a13, -8
    s32e    a3, a13, -4
    s32e    a4, a0, -48
    s32e    a5, a0, -44
    s32e    a6, a0, -40
    s32e    a7, a0, -36
    s32e    a8, a0, -32
    s32e    a9, a0, -28
    s32e    a10, a0, -24
    s32e    a11, a0, -20
    rfwo

    .org 0x0140
_vec_window_underflow12:
    l32e    a0, a13, -16
    l32e    a1, a13, -12
    l32e    a2, a13, -8
    l32e    a11, a1, -12
    l32e    a3, a13, -4
    l32e    a4, a11, -48
    l32e    a5, a11, -44
    l32e    a6, a11, -40
    l32e    a7, a11, -36
    l32e    a8, a11, -32
    l32e    a9, a11, -28
    l32e    a10, a11, -24
    l32e    a11, a11, -20
    rfwu

    .org 0x0180
_vec_level2_int:
    rfi     2

    .org 0x01c0
_vec_level3_int:
    rfi     3

    .org 0x0200
_vec_level4_int:
    rfi     4

    .org 0x0240
_vec_level5_int:
    rfi     5

    .org 0x0280
_vec_debug_exc:
    j       _trap_debug

    .org 0x02c0
_vec_nmi_exc:
    rfi     7

    .org 0x0300
_vec_kernel_exc:
    j       _trap_common

    .org 0x0340
_vec_user_exc:
    j       _trap_common

    .org 0x03c0
_vec_double_exc:
    j       _trap_double

    .section .iram1.text, "ax"
    .align 4
    .macro save_bank offset
    wsr.excsave2 a0
    rsr.excsave1 a0
    s32i    a1, a0, \offset+4
    s32i    a2, a0, \offset+8
    s32i    a3, a0, \offset+12
    s32i    a4, a0, \offset+16
    s32i    a5, a0, \offset+20
    s32i    a6, a0, \offset+24
    s32i    a7, a0, \offset+28
    s32i    a8, a0, \offset+32
    s32i    a9, a0, \offset+36
    s32i    a10, a0, \offset+40
    s32i    a11, a0, \offset+44
    s32i    a12, a0, \offset+48
    s32i    a13, a0, \offset+52
    s32i    a14, a0, \offset+56
    s32i    a15, a0, \offset+60
    rsr.excsave2 a1
    s32i    a1, a0, \offset
    .endm

    .macro load_bank offset
    rsr.excsave1 a0
    l32i    a2, a0, \offset+8
    l32i    a3, a0, \offset+12
    l32i    a4, a0, \offset+16
    l32i    a5, a0, \offset+20
    l32i    a6, a0, \offset+24
    l32i    a7, a0, \offset+28
    l32i    a8, a0, \offset+32
    l32i    a9, a0, \offset+36
    l32i    a10, a0, \offset+40
    l32i    a11, a0, \offset+44
    l32i    a12, a0, \offset+48
    l32i    a13, a0, \offset+52
    l32i    a14, a0, \offset+56
    l32i    a15, a0, \offset+60
    l32i    a1, a0, \offset+4
    l32i    a0, a0, \offset
    .endm

_trap_common:
    wsr.excsave4 a0
    wsr.excsave7 a1
    rsr.ps  a0
    bbsi    a0, 5, .Luse_kernel_stack
    movi    a0, proc_fixed_stacks_reserved
    l8ui    a0, a0, 0
    beqz    a0, .Ltrap_stack_selected
    movi    a0, _user_stack_base
    bltu    a1, a0, .Ltrap_stack_selected
    movi    a0, _user_stack_limit
    bgeu    a1, a0, .Ltrap_stack_selected
.Luse_kernel_stack:
    rsr.excsave6 a0
    beqz    a0, .Ltrap_stack_selected
    mov     a1, a0
.Ltrap_stack_selected:
    rsr.excsave4 a0
    addmi   a1, a1, -256
    addi    a1, a1, -128
    wsr.excsave1 a1
    save_bank 64
    rsr.excsave1 a1
    rsr.epc1 a2
    s32i    a2, a1, 128
    rsr.ps  a2
    s32i    a2, a1, 132
    rsr.sar a2
    s32i    a2, a1, 136
    rsr.lbeg a2
    s32i    a2, a1, 140
    rsr.lend a2
    s32i    a2, a1, 144
    rsr.lcount a2
    s32i    a2, a1, 148
    rsr.scompare1 a2
    s32i    a2, a1, 152
    rsr.windowstart a2
    s32i    a2, a1, 156
    rsr.windowbase a2
    s32i    a2, a1, 160
    rsr.exccause a2
    s32i    a2, a1, 164
    rsr.excvaddr a2
    s32i    a2, a1, 168
    movi    a2, 31
    wsr.ps  a2
    rsync

    rotw    4
    save_bank 176
    rotw    4
    save_bank 240
    rotw    4
    save_bank 304
    rotw    4

    rsr.excsave1 a1
    rsr.excsave7 a2
    s32i    a2, a1, 68
    addi    a2, a1, -12
    addi    a3, a1, 48
    s32i    a3, a2, 0
    rsr.windowbase a2
    movi    a3, 1
    ssl     a2
    sll     a3, a3
    wsr.windowstart a3
    movi    a2, 0x0004000f
    wsr.ps  a2
    rsync
    addi    a10, a1, 64
    l32i    a11, a1, 164
    l32i    a12, a1, 168
    call8   trap_handler_c
    addi    a10, a1, 64
    call8   arch_world_prepare

_trap_restore:
    wsr.excsave1 a1
    movi    a2, 31
    wsr.ps  a2
    rsync
    l32i    a2, a1, 160
    wsr.windowbase a2
    rsync
    rsr.excsave1 a1
    l32i    a2, a1, 156
    wsr.windowstart a2
    rsync
    rotw    4
    load_bank 176
    rotw    4
    load_bank 240
    rotw    4
    load_bank 304
    rotw    4
    rsr.excsave1 a1
    l32i    a2, a1, 128
    wsr.epc1 a2
    l32i    a2, a1, 136
    wsr.sar a2
    l32i    a2, a1, 140
    wsr.lbeg a2
    l32i    a2, a1, 144
    wsr.lend a2
    l32i    a2, a1, 148
    wsr.lcount a2
    l32i    a2, a1, 152
    wsr.scompare1 a2
    l32i    a2, a1, 132
    movi    a3, 0x10
    or      a2, a2, a3
    wsr.ps  a2
    rsync
    load_bank 64
    rfe

    .global arch_resume_user
    .type arch_resume_user, @function
    .align 4
arch_resume_user:
    entry   a1, 32
    rsil    a3, 15
    addi    a1, a2, -64
    j       _trap_restore

    .section .protected.gateway, "ax"
    .global _protected_gate
    .type _protected_gate, @function
    .align 4
_protected_gate:
    /* WCL has switched instruction fetch. Drain the World 1 write buffer
       before reading kernel literals or touching the kernel stack. */
    wsr.excsave4 a0
    wsr.excsave5 a2
    movi    a0, (WCL_MESSAGE_WORD >> 28)
    slli    a0, a0, 28
    movi    a2, 0
    s32i    a2, a0, 0
    .rept WCL_MESSAGE_LAST
    addi    a2, a2, 1
    s32i    a2, a0, 0
    .endr
    l32i    a2, a0, 0
    memw
    rsr.excsave5 a2
    rsr.excsave4 a0
    j       _vec_user_exc

    .align 4
    .global _world1_probe_instruction
_world1_probe_instruction:
    syscall
    .byte 0

    .section .iram1.text, "ax"
    .align 4
_trap_debug:
    /* Do not depend on the interrupted window or debug interrupt level. */
    movi    a2, 15
    wsr.ps  a2
    rsync
    movi    a2, 0
    wsr.ibreakenable a2
    wsr.dbreakc0 a2
    wsr.dbreakc1 a2
    isync
    movi    a0, 0
    movi    a2, 1
    wsr.windowstart a2
    wsr.windowbase a0
    rsync
    rsr.epc6 a6
    rsr.debugcause a7
    rsr.prid a4
    extui   a4, a4, 13, 1
    beqz    a4, 1f
    movi    a1, _exc_stack1_top
    j       2f
1:
    movi    a1, _exc_stack0_top
2:
    addi    a1, a1, -64
    /* Supply the caller SP used by the window overflow vectors. */
    addi    a2, a1, -12
    addi    a3, a1, 64
    s32i    a3, a2, 0
    movi    a0, 0x0004000f
    wsr.ps  a0
    rsync
    movi    a4, debug_trap_c
    callx4  a4
.Ldbg_hang:
    waiti   15
    j       .Ldbg_hang

    .align 4
_trap_double:
    movi    a0, 15
    wsr.ps  a0
    rsync
    movi    a0, 0
    movi    a2, 1
    wsr.windowstart a2
    wsr.windowbase a0
    rsync
    rsr.depc a6
    rsr.exccause a7
    rsr.prid a4
    extui   a4, a4, 13, 1
    beqz    a4, 1f
    movi    a1, _exc_stack1_top
    j       2f
1:
    movi    a1, _exc_stack0_top
2:
    addi    a1, a1, -64
    /* Supply the caller SP used by the window overflow vectors. */
    addi    a2, a1, -12
    addi    a3, a1, 64
    s32i    a3, a2, 0
    movi    a0, 0x0004000f
    wsr.ps  a0
    rsync
    movi    a4, double_trap_c
    callx4  a4
.Ldbl_hang:
    waiti   15
    j       .Ldbl_hang
