/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Section 9 ABI, Data Plane, Negotiation, Resource Lifecycle, Timing & Analog contracts. */
#ifndef DYAD_HW_ABI9_H
#define DYAD_HW_ABI9_H

#include <dyad/kernel.h>

/* 9.1 Xtensa & 9.2 Memory/Cache */
int hab_xtensa_win(uint8_t core, uint32_t gpio_bundle, uint32_t cyc_budget, uint8_t cp_mask, uint8_t cp_aff, uint32_t *out0);
int hab_mem_policy(uint32_t id, uint8_t init_pol, bool discardable, bool cache_dis, uint32_t *epoch_out);

/* 9.3 Negotiation & Fallback */
int hab_negotiate(uint32_t req_caps, uint32_t fallback_mask, bool exact_only, bool fb_allowed, uint32_t *eff_caps, bool *degraded_out);
int hab_qos_reneg(uint32_t sid, uint32_t min_val, uint32_t max_val, uint32_t *eff_out);

/* 9.4 Resource Lifecycle */
int hab_sublease(uint32_t parent_id, int from_pid, int to_pid, uint8_t scope_id, uint32_t *sub_id_out);
int hab_epoch_replay(uint32_t handle, uint32_t seq, uint32_t *epoch_out, bool *accepted_out);

/* 9.5 Hardware Data Plane */
int hab_buf_view(uint32_t buf_id, uint8_t layout, uint32_t offset, uint32_t valid_len, bool immutable, uint32_t *view_id);
int hab_buf_credit(uint32_t stream_id, int32_t delta, uint32_t *credits_out, uint32_t *epoch_out);

/* 9.6 Timing & Synchronization */
int hab_timing_cfg(uint8_t dom_id, uint32_t holdoff_us, uint32_t burst_cnt, int32_t phase_us, uint32_t lat_max_us, uint32_t *dom_gen_out);
int hab_trigger_rearm(uint8_t dom_id, uint64_t deadline_us, uint32_t rate_hz, uint32_t *seq_out);

/* 9.7 Analog & Electrical */
int hab_gpio_elec(uint8_t pin, uint8_t mode_caps, bool hold_own, bool in_sync, int pid, uint32_t *st_out);
int hab_analog_quiet(uint32_t quiet_us, uint8_t dummy_samples, bool diff_emu, uint32_t *cnt_out);

/* 9.8 Application ABI, Manifest, Batch & Rings */
int hab_manifest_admit(uint32_t abi_ver, uint32_t req_feats, uint32_t opt_feats, uint32_t *granted_feats, uint32_t *err_detail);
int hab_ring_submit(uint32_t count, uint32_t handle_id, uint32_t *sq_tail, uint32_t *cq_head);

/* 7.25/7.31/7.37 remaining raw bridges */
int hab_raw_bridge(uint8_t kind, uint32_t arg0, uint32_t arg1, int pid, uint32_t *out0);

void hab_release_pid(int pid);

#endif
