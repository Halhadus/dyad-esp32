/* SPDX-License-Identifier: GPL-3.0-or-later */
    .section .iram1.text, "ax"
    .global arch_ctx_switch
    .type arch_ctx_switch, @function
    .align 4
arch_ctx_switch:
    entry   a1, 32
    call8   __xtensa_libgcc_window_spill
    wsr.excsave6 a5
    addi    a1, a1, -48
    s32i    a0, a1, 16
    movi    a5, 0
    s32i    a5, a1, 20
    s32i    a1, a2, 0

    rsr.windowbase a7
    movi    a6, 1
    ssl     a7
    sll     a6, a6
    wsr.windowstart a6
    rsync
    mov     a1, a3
    l32i    a0, a1, 16
    l32i    a6, a1, 20
    addi    a1, a1, 48
    memw
    s32i    a5, a4, 0
    memw
    bnez    a6, .Lnew
    retw
.Lnew:
    mov     a5, a0
    movi    a0, 0
    jx      a5

    .global arch_trampoline
    .type arch_trampoline, @function
    .align 4
arch_trampoline:
    call8   thread_entry_trampoline
.Lunexpected_return:
    j       .Lunexpected_return
