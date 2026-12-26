/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef DYAD_IO_ASYNC_H
#define DYAD_IO_ASYNC_H

#include <dyad/kernel.h>

typedef uint32_t dyad_req_id_t;

enum dyad_io_op {
    DYAD_IO_NOP         = 0,
    DYAD_IO_MEMCPY      = 1,
    DYAD_IO_BLK_RD      = 2,
    DYAD_IO_BLK_WR      = 3,
    DYAD_IO_TIMER       = 4,
    DYAD_IO_CUSTOM      = 5,
    DYAD_IO_GDMA_MEMCPY = 6,
    DYAD_IO_ACCEL       = 7,
};

#define DYAD_IO_F_DEP_ANY BIT(0)

typedef int (*dyad_io_cb_t)(void *ctx);
typedef int (*dyad_io_accel_cb_t)(void *ctx, bool use_hw);

struct dyad_io_sqe {
    enum dyad_io_op op;
    uint8_t  prio;
    int8_t   dev_id;
    uint8_t  flags;
    int16_t  owner_pid;
    uint8_t  hw_only;
    uint32_t lba;
    uint32_t count;
    void    *dst;
    const void *src;
    size_t   len;
    ktime_t  timer_at_us; /* expiration time for DYAD_IO_TIMER */
    ktime_t  deadline_us; /* request timeout deadline (0 = none) */
    dyad_req_id_t dep_id;
    dyad_io_cb_t fn;
    dyad_io_accel_cb_t accel_fn;
    void    *ctx;
};

struct dyad_io_cqe {
    dyad_req_id_t req_id;
    int      result;
    int16_t  owner_pid;
    uint8_t  canceled;
    uint8_t  timed_out;
};

void io_async_init(void);
int  io_async_submit(const struct dyad_io_sqe *sqe, dyad_req_id_t *id_out);
int  io_async_cancel(dyad_req_id_t id);
int  io_async_cancel_pid(int pid, dyad_req_id_t id);
int  io_async_step(void);
void io_async_tick(void);
int  io_async_poll_cq(struct dyad_io_cqe *out);
int  io_async_poll_cq_pid(int pid, struct dyad_io_cqe *out);
int  io_async_wait(dyad_req_id_t id, struct dyad_io_cqe *out, uint32_t timeout_us);
bool io_async_try_release_pid(int pid);
uint32_t io_async_pending(void);
uint32_t io_async_cq_drops(void);

/* Unified multi-source event multiplexer */
#define EVMUX_READ   BIT(0)
#define EVMUX_WRITE  BIT(1)
#define EVMUX_ERROR  BIT(2)
#define EVMUX_TIMER  BIT(3)

struct dyad_ev_item {
    uint32_t tag;
    uint32_t events;
};

int  evmux_create(void);
int  evmux_ctl(int mid, uint32_t tag, uint32_t interest, bool remove);
int  evmux_signal(int mid, uint32_t tag, uint32_t events);
int  evmux_poll(int mid, struct dyad_ev_item *out, int max_out);
int  evmux_close(int mid);

/* Hardware event router */
typedef void (*hwev_cb_t)(uint32_t src_id, uint32_t data, void *arg);
int  hwev_subscribe(uint32_t src_id, hwev_cb_t cb, void *arg);
int  hwev_subscribe_pid(int pid, uint32_t src_id, hwev_cb_t cb, void *arg);
int  hwev_unsubscribe(int sub_id);
int  hwev_unsubscribe_sync(int sub_id);
void hwev_release_pid(int pid);
int  hwev_emit(uint32_t src_id, uint32_t data);
uint32_t hwev_overflow_count(void);

#endif
