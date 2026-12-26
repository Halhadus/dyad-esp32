/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef DYAD_ACCEL_H
#define DYAD_ACCEL_H

#include <dyad/kernel.h>
#include <dyad/sync.h>

enum dyad_accel_id {
    ACCEL_AES = 0,
    ACCEL_SHA,
    ACCEL_RSA,
    ACCEL_HMAC,
    ACCEL_DS,
    ACCEL_RNG,
    ACCEL_GDMA,
    ACCEL_PIE,
    ACCEL_COUNT
};

#define RES_AES   ACCEL_AES
#define RES_SHA   ACCEL_SHA
#define RES_RSA   ACCEL_RSA
#define RES_RNG   ACCEL_RNG
#define RES_GDMA  ACCEL_GDMA
#define RES_COUNT ACCEL_COUNT

typedef int (*accel_job_fn_t)(void *ctx, bool use_hw);

enum accel_job_state {
    ACCEL_JOB_FREE = 0,
    ACCEL_JOB_STAGED,
    ACCEL_JOB_QUEUED,
    ACCEL_JOB_RUNNING,
    ACCEL_JOB_DONE,
    ACCEL_JOB_CANCELED,
    ACCEL_JOB_FAILED,
};

enum accel_dep_policy {
    ACCEL_DEP_REQUIRE_OK = 0,
    ACCEL_DEP_ANY        = 1,
};

struct accel_stats {
    uint32_t submitted;
    uint32_t completed;
    uint32_t failed;
    uint32_t canceled;
    uint32_t sw_fallbacks;
    uint32_t deadline_misses;
    uint64_t busy_us;
    uint8_t  busy_count;
    uint8_t  reserved;
    uint8_t  _pad[2];
};

void accel_init(void);
void accel_mark_busy(enum dyad_accel_id id);
void accel_mark_idle(enum dyad_accel_id id);
bool accel_is_busy(enum dyad_accel_id id);
int  accel_submit(enum dyad_accel_id id, uint8_t prio, size_t payload_bytes,
                  accel_job_fn_t fn, void *ctx, bool allow_sw_fallback);
int  accel_submit_ex(enum dyad_accel_id id, uint8_t prio, size_t payload_bytes,
                     accel_job_fn_t fn, void *ctx, bool allow_sw_fallback,
                     int dep_job_id, ktime_t deadline_us);
int  accel_submit_pol(enum dyad_accel_id id, uint8_t prio, size_t payload_bytes,
                      accel_job_fn_t fn, void *ctx, bool allow_sw_fallback,
                      int dep_job_id, uint32_t dep_seq, enum accel_dep_policy dep_pol,
                      ktime_t deadline_us);
int  accel_submit_pol2(enum dyad_accel_id id, uint8_t prio, size_t payload_bytes,
                       accel_job_fn_t fn, void *ctx, bool allow_sw_fallback,
                       int dep_job_id, uint32_t dep_seq,
                       int dep2_job_id, uint32_t dep2_seq,
                       enum accel_dep_policy dep_pol, ktime_t deadline_us);
int  accel_submit_pinned(enum dyad_accel_id id, uint8_t prio,
                         void *buf, size_t payload_bytes,
                         accel_job_fn_t fn, bool allow_sw_fallback,
                         int dep_job_id, uint32_t dep_seq,
                         enum accel_dep_policy dep_pol, ktime_t deadline_us);
uint32_t accel_job_seq(int job_id);
int  accel_submit_sync(enum dyad_accel_id id, uint8_t prio, size_t payload_bytes,
                       accel_job_fn_t fn, void *ctx, bool allow_sw_fallback, int *result_out);
int  accel_step(void);
int  accel_step_id(enum dyad_accel_id id);
int  accel_wait(int job_id, ktime_t timeout_us, int *result_out);
int  accel_cancel(int job_id);
int  accel_reserve(enum dyad_accel_id id, int pid);
void accel_release(enum dyad_accel_id id, int pid);
void accel_release_pid(int pid);
void accel_set_sw_threshold(enum dyad_accel_id id, size_t min_hw_bytes);
bool accel_should_use_hw(enum dyad_accel_id id, size_t payload_bytes);
void accel_get_stats(enum dyad_accel_id id, struct accel_stats *out);
int  accel_format(char *buf, size_t n);

/* Multi-engine automatic pipeline, per-engine bandwidth quota & estimated energy (uJ) */
struct accel_stage {
    enum dyad_accel_id id;
    uint8_t            prio;
    uint8_t            allow_sw;
    size_t             payload_bytes;
    accel_job_fn_t     fn;
    void              *ctx;
};
int      accel_pipeline_submit(const struct accel_stage *stages, int count, int *last_job_out);
int      accel_pipeline_cancel(const int *job_ids, int count);
void     accel_set_quota_kbps(enum dyad_accel_id id, uint32_t kbps);
uint32_t accel_get_quota_kbps(enum dyad_accel_id id);
uint64_t accel_get_energy_uj(enum dyad_accel_id id);

static inline void resbal_init(void) { accel_init(); }
static inline void resbal_mark_busy(enum dyad_accel_id id) { accel_mark_busy(id); }
static inline void resbal_mark_idle(enum dyad_accel_id id) { accel_mark_idle(id); }
static inline bool resbal_is_busy(enum dyad_accel_id id) { return accel_is_busy(id); }
static inline int  resbal_format(char *buf, size_t n) { return accel_format(buf, n); }

#endif
