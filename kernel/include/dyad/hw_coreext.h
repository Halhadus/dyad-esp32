/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Final core extension module closing §1-§10 and §36-§41 stateful kernel APIs. */
#ifndef DYAD_HW_COREEXT_H
#define DYAD_HW_COREEXT_H

#include <dyad/kernel.h>

/* §1 Operation Context & §2 SMP/Scheduler Extensions */
int hwcx_opctx_open(uint32_t owner_id, uint32_t flags, uint32_t lat_budget_us, int pid, uint32_t *cid_out);
int hwcx_xcore_call(uint8_t target_core, uint32_t fn_id, uint32_t arg, uint32_t *done_seq);
int hwcx_sched_contract(uint8_t policy_mask, uint32_t max_lat_us, uint32_t exec_us, bool *overrun_out);

/* §3 Compute Graph, Strided/Packed/Wide SIMD Buffers */
int hwcx_buf_alloc(uint32_t bytes, uint32_t stride, uint8_t align, bool scratch, uint32_t *bid_out);
int hwcx_simd_cfg(uint8_t num_mode, bool unaligned, uint64_t acc_in, uint64_t *acc_out);
int hwcx_graph_op(uint8_t op, uint32_t node_id, uint32_t dep_id, uint8_t engine, uint32_t buf_id, uint32_t *out0);

/* §4 Memory Hierarchy, Retention, SG, Loan & Tiering */
int hwcx_mm_alloc_adv(uint32_t bytes, uint32_t align, uint8_t hint, bool retention, bool isol_line, uint32_t *mid_out);
int hwcx_mm_export_loan(uint32_t mid, uint8_t op, int target_pid, uint32_t *gen_out);
int hwcx_mm_tier_eval(uint32_t mid, uint32_t hits, uint32_t residence_ms, uint32_t *bw_used, bool *promote_out);
int hwcx_mm_sg_ring(uint32_t segs, uint32_t ring_sz, uint32_t *crc_out);

/* §5 GDMA Extensions, §6 Async I/O SG/PI, §7 IRQ Caps */
int hwcx_dma_adv(uint8_t op, uint8_t ch, uint32_t wm_bytes, uint32_t arg, uint32_t *out0);
int hwcx_aio_sg(uint32_t iov_cnt, uint32_t total_b, uint8_t prio, uint32_t *seq_out);
int hwcx_irq_caps(uint8_t src_id, uint32_t *caps_out);

/* §8 GPIO Matrix, Inversion, Glitch, Edge Seq, Scheduled Output */
int hwcx_gpio_cfg_adv(uint8_t pin, uint8_t init_st, uint8_t rel_st, bool inv_in, bool inv_out, uint8_t glitch_cyc);
int hwcx_gpio_route(uint8_t pin, uint8_t sig_id, bool direct_mux, uint8_t ded_core, int pid, uint32_t *route_cnt);
int hwcx_gpio_edge_push(uint8_t pin, uint64_t ts_us, uint8_t wake_detail, uint32_t pulse_us, uint32_t *cnt_out);

/* §9 Clock Tree, Accuracy, Drift, Reset Verify */
int hwcx_clk_info(uint8_t clk_id, uint32_t *src_mask, uint32_t *dep_mask);
int hwcx_clk_cal(uint8_t clk_id, int32_t ppm_meas, uint8_t out_pin, uint32_t *notif_cnt);
int hwcx_rst_verify(uint8_t dom_id, bool *done_out, uint32_t *notif_cnt);

/* §10 Timer Caps, Phase, Overrun, Capture, Trigger, Sleep Class */
int hwcx_tmr_caps(uint8_t tmr_id, uint32_t *caps_out, uint32_t *sleep_cls);
int hwcx_tmr_ctl(uint8_t tmr_id, uint8_t clk_dom, uint32_t phase_us, uint8_t ovr_pol, bool trig_en, uint32_t *missed_out);
int hwcx_tmr_evt(uint8_t tmr_id, uint64_t cap_ts, int32_t rate_adj_ppm, bool cancel_fence, uint32_t *seq_out);

/* §36-§39 RT/PI/Pipeline/Sync */
int hwcx_rt_pi_op(uint8_t op, uint32_t owner_tid, uint32_t prio, uint32_t arg, uint32_t *out0);
int hwcx_sync_adv(uint8_t op, uint32_t key, uint32_t val, int pid, uint32_t *out0);

/* §40 External Device Plane & §41 Board Description */
int hwcx_udev_op(uint8_t op, uint32_t dev_id, uint32_t arg0, uint32_t arg1, int pid, uint32_t *out0);
int hwcx_board_desc(uint8_t kind, uint32_t id, uint32_t val, uint32_t *out0, uint32_t *out1);

void hwcx_release_pid(int pid);

#endif
