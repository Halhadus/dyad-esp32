/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef DYAD_IPC_H
#define DYAD_IPC_H

#include <dyad/kernel.h>
#include <dyad/sync.h>

#define IPC_PIPE_SIZE   256u
#define IPC_MAX_MQ      4
#define IPC_MQ_DEPTH    4
#define IPC_MQ_MAX_MSG  64u
#define IPC_MAX_SHM     4
#define IPC_MAX_MBOX    4
#define IPC_MAX_EVCH    4
#define IPC_MAX_FIFOS   4

struct ipc_iovec {
    void  *base;
    size_t len;
};

struct ipc_stats {
    uint32_t pipe_bytes;
    uint32_t mq_sent;
    uint32_t mq_recv;
    uint32_t mq_drops;
    uint32_t shm_active;
    uint32_t mbox_sent;
    uint32_t mbox_recv;
    uint32_t evch_posts;
    uint32_t backpressure_hits;
};

void ipc_init(void);
void ipc_get_stats(struct ipc_stats *out);
int  ipc_format(char *buf, size_t n);

/* Pipes & Named FIFOs */
int  ipc_mkfifo(const char *path);
int  ipc_pipe_create(int fds[2]);

/* Priority Message Queues with flow control / backpressure */
int  ipc_mq_open(const char *name, size_t max_msgs);
int  ipc_mq_send(int mqd, const void *msg, size_t len, uint8_t prio, ktime_t timeout_us);
int  ipc_mq_recv(int mqd, void *buf, size_t cap, uint8_t *prio_out, ktime_t timeout_us);
int  ipc_mq_sendv(int mqd, const struct ipc_iovec *iov, int iovcnt, uint8_t prio, ktime_t timeout_us);
int  ipc_mq_close(int mqd);

/* Shared Memory IPC */
int  ipc_shm_create(const char *name, size_t size, uint32_t mem_flags);
void *ipc_shm_attach(int shmid, size_t *size_out);
int  ipc_shm_detach(int shmid);
int  ipc_shm_unlink(const char *name);

/* Lightweight Event Channels */
int  ipc_evch_create(const char *name);
int  ipc_evch_post(int ch, uint32_t bits);
int  ipc_evch_wait(int ch, uint32_t mask, uint32_t *out, ktime_t timeout_us);
int  ipc_evch_destroy(int ch);

/* Mailboxes (zero-copy slot handoff) */
int  ipc_mbox_create(const char *name, size_t slots);
int  ipc_mbox_send(int mb, uintptr_t token, uint32_t meta, ktime_t timeout_us);
int  ipc_mbox_recv(int mb, uintptr_t *token, uint32_t *meta, ktime_t timeout_us);
int  ipc_mbox_destroy(int mb);

/* Zero-copy ring buffer helpers */
struct ipc_ring {
    uint8_t *buf;
    size_t   cap;
    volatile uint32_t head;
    volatile uint32_t tail;
    spinlock_t lock;
};
void   ipc_ring_init(struct ipc_ring *r, uint8_t *backing, size_t cap);
size_t ipc_ring_write(struct ipc_ring *r, const void *src, size_t n);
size_t ipc_ring_read(struct ipc_ring *r, void *dst, size_t n);
size_t ipc_ring_avail(const struct ipc_ring *r);
size_t ipc_ring_space(const struct ipc_ring *r);

#endif
