/* SPDX-License-Identifier: GPL-3.0-or-later */
/* DMA (§5), Async I/O (§6), IRQ/Event Routing (§7), and Hardware-Oriented IPC (§39) extensions. */
#ifndef DYAD_CAP_IO_DMA_H
#define DYAD_CAP_IO_DMA_H

#include <dyad/kernel.h>

/* §5 Extended DMA Framework */
enum dyad_dma_engine { DMA_ENG_GDMA = 0, DMA_ENG_SDMMC_IDMAC = 1, DMA_ENG_USB_DWC2 = 2 };
enum dyad_dma_err {
    DMA_ERR_NONE = 0, DMA_ERR_DESC = 1, DMA_ERR_FIFO_OVF = 2,
    DMA_ERR_TIMEOUT = 3, DMA_ERR_BUS = 4, DMA_ERR_CANCELED = 5
};
enum dyad_bounce_pol { DMA_BOUNCE_AUTO = 0, DMA_BOUNCE_DIRECT_ONLY = 1, DMA_BOUNCE_FORCE = 2 };

struct dyad_dma_chan_handle {
    uint32_t gen;
    uint8_t  engine;
    uint8_t  ch;
    uint8_t  dir;         /* 0=RX, 1=TX */
    uint8_t  affinity;
    uint8_t  quarantined;
    uint8_t  persistent;
    uint8_t  bounce_pol;
    uint8_t  burst_len;
    uint32_t total_bytes;
    uint32_t done_bytes;
    uint32_t done_descs;
    uint32_t period_bytes;
    uint8_t  last_err;
    uint8_t  paused;
    uint16_t reserved;
};
struct dyad_dma_chain_desc {
    uintptr_t addr;
    uint32_t  len;
    uint8_t   owner;      /* 0=CPU, 1=DMA */
    uint8_t   eof;
    uint16_t  next;
};
int  dma_chain_build(struct dyad_dma_chain_desc *out, uint32_t cap, const uintptr_t *addrs, const uint32_t *lens, uint32_t n, bool cyclic);
int  dma_chan_progress(const struct dyad_dma_chan_handle *h, uint32_t *residue_out, uint32_t *descs_out);
int  dma_chan_admit_deadline(uint32_t bytes, uint32_t bw_kbps, uint32_t queue_wait_us, uint32_t deadline_us);
int  dma_chan_quarantine(struct dyad_dma_chan_handle *h, bool on);
int  dma_chan_pause_resume(struct dyad_dma_chan_handle *h, bool pause);
int  dma_cache_batch_ranges(uintptr_t *addrs, size_t *lens, uint32_t *count_io);
int  dma_handoff_buf(struct dyad_dma_chan_handle *src_rx, struct dyad_dma_chan_handle *dst_tx, uintptr_t buf, size_t len);
int  dma_period_check(struct dyad_dma_chan_handle *h, uint32_t advanced_bytes);

/* §6 Extended Async I/O Framework */
enum dyad_aio_op_ext {
    AIO_EXT_SPI = 10, AIO_EXT_I2C, AIO_EXT_UART_TX, AIO_EXT_UART_RX,
    AIO_EXT_USB_EP, AIO_EXT_ADC, AIO_EXT_I2S, AIO_EXT_LCD_FLUSH, AIO_EXT_RMT
};
enum dyad_aio_abort_st { AIO_ST_OK = 0, AIO_ST_TIMEOUT = 1, AIO_ST_ABORT_REQ = 2, AIO_ST_ABORT_DONE = 3 };
struct dyad_aio_sqe_u {
    uint32_t op;
    uint32_t buf_handle;
    uint32_t offset;
    uint32_t len;
    uint32_t dev_id;
    uint32_t group_id;
    uint64_t abs_ts_us;
    uint32_t dep_mask;
    uint8_t  retries;
    uint8_t  multishot;
    uint8_t  ts_domain;
    uint8_t  flags;
};
struct dyad_aio_cqe_u {
    uint32_t req_id;
    uint32_t actual_bytes;
    int32_t  status;
    uint8_t  abort_st;
    uint8_t  partial;
    uint16_t reserved;
    uint64_t ts_us;
};
struct dyad_aio_ring_u {
    uint32_t cap;
    uint32_t head;
    uint32_t tail;
    uint32_t reserved_cqe;
    struct dyad_aio_cqe_u *cqes;
};
int  aio_ring_init(struct dyad_aio_ring_u *r, struct dyad_aio_cqe_u *buf, uint32_t cap);
int  aio_ring_reserve_cqe(struct dyad_aio_ring_u *r);
int  aio_ring_publish_cqe(struct dyad_aio_ring_u *r, const struct dyad_aio_cqe_u *c);
int  aio_ring_consume_cqe(struct dyad_aio_ring_u *r, struct dyad_aio_cqe_u *out);
int  aio_batch_check(const struct dyad_aio_ring_u *r, uint32_t count);
int  aio_group_cancel(uint32_t *groups, int32_t *states, uint32_t n, uint32_t target_group);
int  aio_wait_flush_seq(uint32_t done_seq, uint32_t target_seq);

/* §7 Interrupt Matrix & Event Routing Extensions */
struct dyad_irq_line_req {
    uint8_t  src_id;
    uint8_t  prio;
    uint8_t  core;
    uint8_t  level_trig;
    uint32_t max_budget_us;
    uint32_t mod_min_us;
};
struct dyad_irq_diag {
    uint32_t count;
    uint32_t max_lat_us;
    uint32_t max_dur_us;
    uint32_t budget_overruns;
    uint64_t last_ts_us;
    uint8_t  masked_userspace;
    uint8_t  domain;
    uint16_t sync_group;
};
int  irq_diag_record(struct dyad_irq_diag *d, uint32_t lat_us, uint32_t dur_us, uint32_t budget_us);
int  irq_mod_allow(struct dyad_irq_diag *d, uint64_t now_us, uint32_t min_interval_us, bool hard_rt);
int  irq_user_ack(struct dyad_irq_diag *d);
int  irq_ev_match_pred(uint32_t ev_flags, uint32_t need_mask, uint32_t ev_seq, uint32_t min_seq);

/* §39 Hardware-Oriented IPC Extensions */
struct dyad_evflags {
    volatile uint32_t bits;
};
void     evflags_init(struct dyad_evflags *ef);
void     evflags_post(struct dyad_evflags *ef, uint32_t mask);
uint32_t evflags_wait(struct dyad_evflags *ef, uint32_t mask, bool wait_all, bool auto_clear);

struct dyad_count_comp {
    volatile uint32_t count;
};
void ccomp_init(struct dyad_count_comp *cc, uint32_t initial);
void ccomp_signal(struct dyad_count_comp *cc);
int  ccomp_try_consume(struct dyad_count_comp *cc);

struct dyad_trwlock {
    volatile int32_t state; /* >0 readers, -1 writer */
};
void trwlock_init(struct dyad_trwlock *rw);
int  trwlock_try_read(struct dyad_trwlock *rw);
void trwlock_read_unlock(struct dyad_trwlock *rw);
int  trwlock_try_write(struct dyad_trwlock *rw);
void trwlock_write_unlock(struct dyad_trwlock *rw);

#endif
