/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Unified hardware object & session lifecycle: generation-backed handles, state machine,
 * exclusive/shared leasing, reserve-without-activation, revocation callbacks, ownership
 * transfer, config transactions/dry-run/snapshots, fault containment & lazy registry. */
#ifndef DYAD_HW_SESSION_H
#define DYAD_HW_SESSION_H

#include <dyad/kernel.h>

enum dyad_hw_state {
    HW_ST_OFF = 0,
    HW_ST_CONFIGURED,
    HW_ST_ARMED,
    HW_ST_RUNNING,
    HW_ST_DRAINING,
    HW_ST_FAULTED,
    HW_ST_RESETTING,
};

#define HWS_F_EXCLUSIVE     BIT(0)
#define HWS_F_SHARED        BIT(1)
#define HWS_F_RESERVE_ONLY  BIT(2)

#define HWS_SNAP_WORDS      8u
#define HWS_TX_MAX_OPS      8u
#define HWS_DEFAULT_MAX     16u

typedef uint32_t hws_handle_t;
#define HWS_INVALID 0u

struct dyad_hw_result {
    int      status;
    uint32_t actual_bytes;
    uint32_t hw_err_flags;
    uint16_t retries;
    uint8_t  partial;
    uint8_t  reserved;
    uint64_t ts_us;
};

struct dyad_hw_op_ctx {
    hws_handle_t handle;
    int32_t      owner_pid;
    uint32_t     timeout_us;
    uint64_t     deadline_us;
    uint8_t      prio;
    uint8_t      canceled;
    uint16_t     flags;
    uint32_t     buf_id;
    uint32_t     power_mw_floor;
};

struct dyad_hw_snap {
    uint16_t hw_id;
    uint16_t word_count;
    uint32_t gen;
    uint32_t words[HWS_SNAP_WORDS];
};

struct dyad_hw_tx_item {
    uint16_t hw_id;
    uint16_t reg_idx;
    uint32_t value;
    uint32_t mask;
};

typedef int  (*hws_tx_apply_fn_t)(const struct dyad_hw_tx_item *item, void *ctx);
typedef void (*hws_revoke_cb_t)(hws_handle_t h, uint16_t hw_id, uint32_t grace_us, void *arg);
typedef void (*hws_state_cb_t)(hws_handle_t h, uint16_t hw_id, enum dyad_hw_state old_st,
                               enum dyad_hw_state new_st, void *arg);

int  hws_init(uint32_t max_sessions);
void hws_reclaim_if_idle(void);
int  hws_capacity_free(uint32_t *free_out, uint32_t *total_out);

int  hws_open(uint16_t hw_id, int owner_pid, uint32_t flags, hws_handle_t *out);
int  hws_close(hws_handle_t h);
void hws_release_pid(int pid);

int  hws_set_state(hws_handle_t h, enum dyad_hw_state next);
int  hws_get_state(hws_handle_t h, enum dyad_hw_state *out);
int  hws_transfer_owner(hws_handle_t h, int new_pid);
int  hws_set_revoke_cb(hws_handle_t h, hws_revoke_cb_t cb, void *arg);
int  hws_request_revoke(uint16_t hw_id, uint32_t grace_us);
int  hws_record_result(hws_handle_t h, const struct dyad_hw_result *res);
int  hws_get_last_result(hws_handle_t h, struct dyad_hw_result *out);
int  hws_report_fault(hws_handle_t h, uint32_t err_flags);
int  hws_recover(hws_handle_t h);
int  hws_quarantine(hws_handle_t h, bool on);
bool hws_is_quarantined(uint16_t hw_id);

int  hws_snap_save(hws_handle_t h, const uint32_t *words, uint16_t count, struct dyad_hw_snap *out);
int  hws_snap_restore(hws_handle_t h, const struct dyad_hw_snap *snap, uint32_t *out_words, uint16_t cap);

int  hws_tx_dry_run(const struct dyad_hw_tx_item *items, uint32_t count, int owner_pid);
int  hws_tx_commit(const struct dyad_hw_tx_item *items, uint32_t count, int owner_pid,
                   hws_tx_apply_fn_t apply_fn, void *ctx);

int  hws_subscribe_state(uint16_t hw_id, hws_state_cb_t cb, void *arg);
int  hws_unsubscribe_state(int sub_id);

int  hws_format(char *buf, size_t n);

#endif
