/* SPDX-License-Identifier: GPL-3.0-or-later */
    .text

    .global arch_coproc_enable
    .type arch_coproc_enable, @function
    .align 4
arch_coproc_enable:
    entry   a1, 32
    rsr.cpenable a2
    movi    a3, 0x09       /* CP0 = FPU, CP3 = PIE/SIMD */
    or      a2, a2, a3
    wsr.cpenable a2
    rsync
    retw

    .global arch_cpenable_get
    .type arch_cpenable_get, @function
    .align 4
arch_cpenable_get:
    entry   a1, 32
    rsr.cpenable a2
    retw

    .global arch_cpenable_set
    .type arch_cpenable_set, @function
    .align 4
arch_cpenable_set:
    entry   a1, 32
    wsr.cpenable a2
    rsync
    retw

    .global arch_cp0_save
    .type arch_cp0_save, @function
    .align 4
arch_cp0_save:
    entry   a1, 32
    ssi f0,  a2, 0
    ssi f1,  a2, 4
    ssi f2,  a2, 8
    ssi f3,  a2, 12
    ssi f4,  a2, 16
    ssi f5,  a2, 20
    ssi f6,  a2, 24
    ssi f7,  a2, 28
    ssi f8,  a2, 32
    ssi f9,  a2, 36
    ssi f10, a2, 40
    ssi f11, a2, 44
    ssi f12, a2, 48
    ssi f13, a2, 52
    ssi f14, a2, 56
    ssi f15, a2, 60
    rur.fcr a3
    s32i a3, a2, 64
    rur.fsr a3
    s32i a3, a2, 68
    retw

    .global arch_cp0_restore
    .type arch_cp0_restore, @function
    .align 4
arch_cp0_restore:
    entry   a1, 32
    lsi f0,  a2, 0
    lsi f1,  a2, 4
    lsi f2,  a2, 8
    lsi f3,  a2, 12
    lsi f4,  a2, 16
    lsi f5,  a2, 20
    lsi f6,  a2, 24
    lsi f7,  a2, 28
    lsi f8,  a2, 32
    lsi f9,  a2, 36
    lsi f10, a2, 40
    lsi f11, a2, 44
    lsi f12, a2, 48
    lsi f13, a2, 52
    lsi f14, a2, 56
    lsi f15, a2, 60
    l32i a3, a2, 64
    wur.fcr a3
    l32i a3, a2, 68
    wur.fsr a3
    retw

    .global arch_cp3_save
    .type arch_cp3_save, @function
    .align 4
arch_cp3_save:
    entry   a1, 32
    ee.vst.128.ip q0, a2, 16
    ee.vst.128.ip q1, a2, 16
    ee.vst.128.ip q2, a2, 16
    ee.vst.128.ip q3, a2, 16
    ee.vst.128.ip q4, a2, 16
    ee.vst.128.ip q5, a2, 16
    ee.vst.128.ip q6, a2, 16
    ee.vst.128.ip q7, a2, 16
    rur.accx_0 a3
    s32i a3, a2, 0
    rur.accx_1 a3
    s32i a3, a2, 4
    rur.qacc_h_0 a3
    s32i a3, a2, 8
    rur.qacc_h_1 a3
    s32i a3, a2, 12
    rur.qacc_h_2 a3
    s32i a3, a2, 16
    rur.qacc_h_3 a3
    s32i a3, a2, 20
    rur.qacc_l_0 a3
    s32i a3, a2, 24
    rur.qacc_l_1 a3
    s32i a3, a2, 28
    rur.qacc_l_2 a3
    s32i a3, a2, 32
    rur.qacc_l_3 a3
    s32i a3, a2, 36
    rur.sar_byte a3
    s32i a3, a2, 40
    rur.fft_bit_width a3
    s32i a3, a2, 44
    rur.ua_state_0 a3
    s32i a3, a2, 48
    rur.ua_state_1 a3
    s32i a3, a2, 52
    rur.ua_state_2 a3
    s32i a3, a2, 56
    rur.ua_state_3 a3
    s32i a3, a2, 60
    retw

    .global arch_cp3_restore
    .type arch_cp3_restore, @function
    .align 4
arch_cp3_restore:
    entry   a1, 32
    ee.vld.128.ip q0, a2, 16
    ee.vld.128.ip q1, a2, 16
    ee.vld.128.ip q2, a2, 16
    ee.vld.128.ip q3, a2, 16
    ee.vld.128.ip q4, a2, 16
    ee.vld.128.ip q5, a2, 16
    ee.vld.128.ip q6, a2, 16
    ee.vld.128.ip q7, a2, 16
    l32i a3, a2, 0
    wur.accx_0 a3
    l32i a3, a2, 4
    wur.accx_1 a3
    l32i a3, a2, 8
    wur.qacc_h_0 a3
    l32i a3, a2, 12
    wur.qacc_h_1 a3
    l32i a3, a2, 16
    wur.qacc_h_2 a3
    l32i a3, a2, 20
    wur.qacc_h_3 a3
    l32i a3, a2, 24
    wur.qacc_l_0 a3
    l32i a3, a2, 28
    wur.qacc_l_1 a3
    l32i a3, a2, 32
    wur.qacc_l_2 a3
    l32i a3, a2, 36
    wur.qacc_l_3 a3
    l32i a3, a2, 40
    wur.sar_byte a3
    l32i a3, a2, 44
    wur.fft_bit_width a3
    l32i a3, a2, 48
    wur.ua_state_0 a3
    l32i a3, a2, 52
    wur.ua_state_1 a3
    l32i a3, a2, 56
    wur.ua_state_2 a3
    l32i a3, a2, 60
    wur.ua_state_3 a3
    retw

    .global arch_ccount
    .type arch_ccount, @function
    .align 4
arch_ccount:
    entry   a1, 32
    rsr.ccount a2
    retw

    .global pie_add_i8
    .type pie_add_i8, @function
    .align 4
pie_add_i8:
    entry   a1, 32
    beqz    a5, .Ladd8_done
    bltz    a5, .Ladd8_done
.Ladd8_loop:
    ee.vld.128.ip   q0, a2, 16
    ee.vld.128.ip   q1, a3, 16
    ee.vadds.s8     q2, q0, q1
    ee.vst.128.ip   q2, a4, 16
    addi    a5, a5, -1
    bnez    a5, .Ladd8_loop
.Ladd8_done:
    retw

    .global pie_sub_i8
    .type pie_sub_i8, @function
    .align 4
pie_sub_i8:
    entry   a1, 32
    beqz    a5, .Lsub8_done
    bltz    a5, .Lsub8_done
.Lsub8_loop:
    ee.vld.128.ip   q0, a2, 16
    ee.vld.128.ip   q1, a3, 16
    ee.vsubs.s8     q2, q0, q1
    ee.vst.128.ip   q2, a4, 16
    addi    a5, a5, -1
    bnez    a5, .Lsub8_loop
.Lsub8_done:
    retw

    .global pie_dot_i8
    .type pie_dot_i8, @function
    .align 4
pie_dot_i8:
    entry   a1, 32
    ee.zero.accx
    beqz    a4, .Ldot8_done
    bltz    a4, .Ldot8_done
.Ldot8_loop:
    ee.vld.128.ip      q0, a2, 16
    ee.vld.128.ip      q1, a3, 16
    ee.vmulas.s8.accx  q0, q1
    addi    a4, a4, -1
    bnez    a4, .Ldot8_loop
.Ldot8_done:
    rur.accx_0 a2
    retw

    .global pie_add_i16
    .type pie_add_i16, @function
    .align 4
pie_add_i16:
    entry   a1, 32
    beqz    a5, .Ladd16_done
    bltz    a5, .Ladd16_done
.Ladd16_loop:
    ee.vld.128.ip   q0, a2, 16
    ee.vld.128.ip   q1, a3, 16
    ee.vadds.s16    q2, q0, q1
    ee.vst.128.ip   q2, a4, 16
    addi    a5, a5, -1
    bnez    a5, .Ladd16_loop
.Ladd16_done:
    retw

    .global pie_sub_i16
    .type pie_sub_i16, @function
    .align 4
pie_sub_i16:
    entry   a1, 32
    beqz    a5, .Lsub16_done
    bltz    a5, .Lsub16_done
.Lsub16_loop:
    ee.vld.128.ip   q0, a2, 16
    ee.vld.128.ip   q1, a3, 16
    ee.vsubs.s16    q2, q0, q1
    ee.vst.128.ip   q2, a4, 16
    addi    a5, a5, -1
    bnez    a5, .Lsub16_loop
.Lsub16_done:
    retw

    .global pie_dot_i16
    .type pie_dot_i16, @function
    .align 4
pie_dot_i16:
    entry   a1, 32
    ee.zero.accx
    beqz    a4, .Ldot16_done
    bltz    a4, .Ldot16_done
.Ldot16_loop:
    ee.vld.128.ip       q0, a2, 16
    ee.vld.128.ip       q1, a3, 16
    ee.vmulas.s16.accx  q0, q1
    addi    a4, a4, -1
    bnez    a4, .Ldot16_loop
.Ldot16_done:
    rur.accx_0 a2
    retw

    .global pie_dot_i16_wide
    .type pie_dot_i16_wide, @function
    .align 4
pie_dot_i16_wide:
    entry   a1, 32
    ee.zero.accx
    beqz    a4, .Ldot16w_done
    bltz    a4, .Ldot16w_done
.Ldot16w_loop:
    ee.vld.128.ip       q0, a2, 16
    ee.vld.128.ip       q1, a3, 16
    ee.vmulas.s16.accx  q0, q1
    addi    a4, a4, -1
    bnez    a4, .Ldot16w_loop
.Ldot16w_done:
    rur.accx_0 a2
    rur.accx_1 a3
    slli    a3, a3, 24
    srai    a3, a3, 24
    retw

    .global fpu_dot_f32
    .type fpu_dot_f32, @function
    .align 4
fpu_dot_f32:
    entry   a1, 32
    movi    a5, 0
    wfr     f0, a5
    beqz    a4, .Ldotf_done
    bltz    a4, .Ldotf_done
.Ldotf_loop:
    lsi     f1, a2, 0
    lsi     f2, a3, 0
    madd.s  f0, f1, f2
    addi    a2, a2, 4
    addi    a3, a3, 4
    addi    a4, a4, -1
    bnez    a4, .Ldotf_loop
.Ldotf_done:
    rfr     a2, f0
    retw

    .global fpu_vec_add_f32
    .type fpu_vec_add_f32, @function
    .align 4
fpu_vec_add_f32:
    entry   a1, 32
    beqz    a5, .Lvaddf_done
    bltz    a5, .Lvaddf_done
.Lvaddf_loop:
    lsi     f1, a2, 0
    lsi     f2, a3, 0
    add.s   f0, f1, f2
    ssi     f0, a4, 0
    addi    a2, a2, 4
    addi    a3, a3, 4
    addi    a4, a4, 4
    addi    a5, a5, -1
    bnez    a5, .Lvaddf_loop
.Lvaddf_done:
    retw

    .global fpu_vec_mul_f32
    .type fpu_vec_mul_f32, @function
    .align 4
fpu_vec_mul_f32:
    entry   a1, 32
    beqz    a5, .Lvmulf_done
    bltz    a5, .Lvmulf_done
.Lvmulf_loop:
    lsi     f1, a2, 0
    lsi     f2, a3, 0
    mul.s   f0, f1, f2
    ssi     f0, a4, 0
    addi    a2, a2, 4
    addi    a3, a3, 4
    addi    a4, a4, 4
    addi    a5, a5, -1
    bnez    a5, .Lvmulf_loop
.Lvmulf_done:
    retw
