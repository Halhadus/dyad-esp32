/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Unified Async I/O Engine (§6), Dynamic IRQ/Event Router (§7),
 * Real-Time Cross-Peripheral Pipeline (§37), and Extended Bus/Exec Helpers (§40/§41/§44). */
#ifndef DYAD_HW_BUS_H
#define DYAD_HW_BUS_H

#include <dyad/kernel.h>

#define HWB_SQ_MAX     16u
#define HWB_CQ_MAX     16u
#define HWB_IRQ_MAX    16u
#define HWB_EV_SUB_MAX 16u
#define HWB_PIPE_MAX   4u
#define HWB_STAGE_MAX  6u
#define HWB_BUF_MAX    8u

enum hwb_abort_state {
    HWB_ABORT_NONE = 0,
    HWB_ABORT_TIMEOUT = 1,
    HWB_ABORT_REQ = 2,
    HWB_ABORT_ACK = 3,
};

enum hwb_ovf_policy {
    HWB_OVF_DROP_NEW = 0,
    HWB_OVF_DROP_OLD = 1,
    HWB_OVF_COALESCE = 2,
};

struct hwb_sqe {
    uint32_t req_id;
    uint16_t op_type;
    uint16_t dev_id;
    uint32_t buf_handle;
    uint32_t len;
    uint32_t dep_mask;
    uint64_t deadline_us;
    uint8_t  prio;
    uint8_t  retries;
    uint8_t  multishot;
    uint8_t  linked;
    uint8_t  ts_domain;
    uint8_t  partial_ok;
    uint16_t dst_dev_id; /* zero-copy D2D target */
};

struct hwb_cqe {
    uint32_t req_id;
    int32_t  status;
    uint32_t actual_bytes;
    uint8_t  abort_state;
    uint8_t  partial;
    uint8_t  retries_used;
    uint8_t  ts_domain;
    uint64_t ts_us;
};

struct hwb_irq_slot {
    uint8_t  used;
    uint8_t  src_id;
    uint8_t  line_id;
    uint8_t  prio;
    uint8_t  core;
    uint8_t  storm_masked;
    uint16_t sync_group;
    uint32_t budget_us;
    uint32_t hits;
    uint32_t overruns;
    uint32_t bound_op_id;
    int32_t  owner_pid;
};

struct hwb_pipe_stage {
    uint8_t  used;
    uint8_t  hw_class;
    uint8_t  branch_id;
    uint8_t  missed_pol; /* 0=skip, 1=hold, 2=abort */
    uint32_t input_mask;
    uint32_t deadline_us;
    uint32_t power_mw;
    uint32_t last_dur_us;
};

/* §6 Async I/O API */
int  hwb_aio_submit(const struct hwb_sqe *sqe, int pid, uint32_t *id_out);
int  hwb_aio_complete(uint32_t req_id, int32_t status, uint32_t actual_bytes, uint8_t partial);
int  hwb_aio_cancel(uint32_t req_id, bool is_timeout);
int  hwb_aio_poll_cqe(struct hwb_cqe *out);
int  hwb_aio_drain(uint32_t dev_id, uint32_t *remaining_out);
uint32_t hwb_aio_op_caps(uint16_t op_type);

/* §7 IRQ & Event Router API */
int  hwb_irq_alloc(uint8_t src_id, uint8_t prio, uint8_t core, uint32_t budget_us, int pid, uint8_t *line_out);
int  hwb_irq_migrate(uint8_t line_id, uint8_t new_core);
int  hwb_irq_detach(uint8_t line_id, int pid);
int  hwb_irq_record_hit(uint8_t line_id, uint32_t dur_us);
int  hwb_irq_bind_op(uint8_t line_id, uint32_t op_id, uint16_t sync_group);
int  hwb_ev_subscribe(uint16_t src_id, uint32_t mask, uint8_t ovf_pol, uint8_t ts_dom, int pid, int *sub_out);
int  hwb_ev_publish(uint16_t src_id, uint32_t flags, uint32_t *delivered_out);

/* §37 RT Hardware Pipeline API */
int  hwb_pipe_create(uint32_t e2e_deadline_us, uint64_t abs_start_us, uint32_t period_us, int pid, uint32_t *pid_out);
int  hwb_pipe_add_stage(uint32_t pipe_id, const struct hwb_pipe_stage *st);
int  hwb_pipe_start_atomic(uint32_t pipe_id, uint32_t trig_src);
int  hwb_pipe_run_cycle(uint32_t pipe_id, uint32_t cycle_dur_us, uint32_t *dropped_out, uint32_t *sw_lat_out);
int  hwb_pipe_buf_cycle(uint32_t pipe_id, uint32_t nbufs, uint32_t *cur_idx_out);
int  hwb_pipe_release(uint32_t pipe_id, int pid);

/* §28 Crypto Real Helpers (restoring honest constant-time & PKCS#7 support) */
bool   hw_ct_memeq(const uint8_t *a, const uint8_t *b, size_t n);
size_t hw_pkcs7_pad(uint8_t *buf, size_t data_len, size_t block_sz, size_t cap);
int    hw_pkcs7_unpad(const uint8_t *buf, size_t len, size_t block_sz, size_t *out_len);

void hwb_release_pid(int pid);

#endif
