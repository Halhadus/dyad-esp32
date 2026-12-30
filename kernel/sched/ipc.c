/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <dyad/kernel.h>
#include <dyad/ipc.h>
#include <dyad/mm.h>
#include <dyad/vfs.h>
#include <dyad/time.h>
#include <dyad/trace.h>
#ifndef HOST_TEST
#include <dyad/proc.h>
#include <dyad/rgroup.h>
#endif

static struct ipc_stats g_ipc_stats;
static spinlock_t ipc_lock = SPINLOCK_INIT;

void ipc_ring_init(struct ipc_ring *r, uint8_t *backing, size_t cap)
{
    r->buf = backing;
    r->cap = cap;
    r->used = r->tail = 0;
    spin_init(&r->lock);
}

size_t ipc_ring_avail(const struct ipc_ring *r)
{
    return __atomic_load_n(&r->used, __ATOMIC_RELAXED);
}

size_t ipc_ring_space(const struct ipc_ring *r)
{
    return r->cap - ipc_ring_avail(r);
}

size_t ipc_ring_write(struct ipc_ring *r, const void *src, size_t n)
{
    if (!r || !r->buf || !src || !n) return 0;
    uint32_t f = spin_lock_irqsave(&r->lock);
    size_t used = ipc_ring_avail(r);
    size_t wr = MIN(n, r->cap - used);
    if (wr) {
        size_t end = r->cap - r->tail;
        size_t pos = used < end ? r->tail + used : used - end;
        size_t first = MIN(wr, r->cap - pos);
        memcpy(r->buf + pos, src, first);
        if (wr > first) memcpy(r->buf, (const uint8_t *)src + first, wr - first);
        __atomic_store_n(&r->used, used + wr, __ATOMIC_RELAXED);
    }
    spin_unlock_irqrestore(&r->lock, f);
    return wr;
}

size_t ipc_ring_read(struct ipc_ring *r, void *dst, size_t n)
{
    if (!r || !r->buf || !dst || !n) return 0;
    uint32_t f = spin_lock_irqsave(&r->lock);
    size_t used = ipc_ring_avail(r);
    size_t rd = MIN(n, used);
    if (rd) {
        size_t end = r->cap - r->tail;
        size_t first = MIN(rd, end);
        memcpy(dst, r->buf + r->tail, first);
        if (rd > first) memcpy((uint8_t *)dst + first, r->buf, rd - first);
        r->tail = rd < end ? r->tail + rd : rd - end;
        __atomic_store_n(&r->used, used - rd, __ATOMIC_RELAXED);
    }
    spin_unlock_irqrestore(&r->lock, f);
    return rd;
}

/* Priority Message Queues */
struct mq_msg {
    bool used;
    uint8_t prio;
    uint16_t len;
    uint8_t data[IPC_MQ_MAX_MSG];
};
struct mq_slot {
    bool used;
    int8_t owner_rg;
    char name[24];
    size_t max_msgs;
    size_t count;
    uint8_t order[IPC_MQ_DEPTH];
    struct mq_msg msgs[IPC_MQ_DEPTH];
    struct wait_queue rd_wq;
    struct wait_queue wr_wq;
    spinlock_t lock;
};
static struct mq_slot mqs[IPC_MAX_MQ];

/* Shared memory IPC */
struct shm_slot {
    bool used;
    int8_t owner_rg;
    char name[24];
    void *base;
    size_t size;
    int refs;
};
static struct shm_slot shms[IPC_MAX_SHM];

/* Event channels */
struct evch_slot {
    bool used;
    int8_t owner_rg;
    char name[24];
    struct event_flags evf;
};
static struct evch_slot evchs[IPC_MAX_EVCH];

/* Mailboxes */
struct mbox_entry { uintptr_t token; uint32_t meta; };
struct mbox_slot {
    bool used;
    int8_t owner_rg;
    char name[24];
    size_t cap, head, tail;
    struct mbox_entry items[16];
    struct wait_queue rd_wq, wr_wq;
    spinlock_t lock;
};
static struct mbox_slot mboxes[IPC_MAX_MBOX];

void ipc_init(void)
{
    memset(&g_ipc_stats, 0, sizeof(g_ipc_stats));
    memset(mqs, 0, sizeof(mqs));
    memset(shms, 0, sizeof(shms));
    memset(evchs, 0, sizeof(evchs));
    memset(mboxes, 0, sizeof(mboxes));
    for (int i = 0; i < IPC_MAX_MQ; i++) {
        wq_init(&mqs[i].rd_wq); wq_init(&mqs[i].wr_wq); spin_init(&mqs[i].lock);
    }
    for (int i = 0; i < IPC_MAX_EVCH; i++) evf_init(&evchs[i].evf, 0);
    for (int i = 0; i < IPC_MAX_MBOX; i++) {
        wq_init(&mboxes[i].rd_wq); wq_init(&mboxes[i].wr_wq); spin_init(&mboxes[i].lock);
    }
}

static int ipc_name_slot(const char *name, bool used, const char *stored, int index, int *free_slot)
{
    if (used) return strcmp(stored, name) == 0 ? index : -1;
    if (*free_slot < 0) *free_slot = index;
    return -1;
}

int ipc_mq_open(const char *name, size_t max_msgs)
{
    if (!name || !name[0]) return -EINVAL;
    if (strnlen(name, sizeof(mqs[0].name)) == sizeof(mqs[0].name)) return -ENAMETOOLONG;
    if (max_msgs == 0 || max_msgs > IPC_MQ_DEPTH) max_msgs = IPC_MQ_DEPTH;
    int rg = 0;
#ifndef HOST_TEST
    struct proc *curp = proc_current();
    rg = curp ? curp->rgroup_id : 0;
#endif
    uint32_t f = spin_lock_irqsave(&ipc_lock);
    int slot = -1;
    for (int i = 0; i < IPC_MAX_MQ; i++) {
        int existing = ipc_name_slot(name, mqs[i].used, mqs[i].name, i, &slot);
        if (existing >= 0) {
            spin_unlock_irqrestore(&ipc_lock, f);
            return existing;
        }
    }
#ifndef HOST_TEST
    if (!rgroup_check_ipc(rg, 1u)) slot = -1;
#endif
    if (slot < 0) { spin_unlock_irqrestore(&ipc_lock, f); return -ENOSPC; }
    struct mq_slot *q = &mqs[slot];
    spin_lock(&q->lock);
    q->owner_rg = (int8_t)rg;
    strlcpy(q->name, name, sizeof(q->name));
    q->max_msgs = max_msgs;
    q->count = 0;
    memset(q->msgs, 0, sizeof(q->msgs));
    q->used = true;
    spin_unlock(&q->lock);
    spin_unlock_irqrestore(&ipc_lock, f);
#ifndef HOST_TEST
    rgroup_charge_ipc(rg, 1);
#endif
    return slot;
}

int ipc_mq_send(int mqd, const void *msg, size_t len, uint8_t prio, ktime_t timeout_us)
{
    if (mqd < 0 || mqd >= IPC_MAX_MQ || !msg || len > IPC_MQ_MAX_MSG) return -EINVAL;
    struct mq_slot *q = &mqs[mqd];
    ktime_t deadline = ktime_deadline_us(timeout_us);
    for (;;) {
        uint32_t f = spin_lock_irqsave(&q->lock);
        if (!q->used) { spin_unlock_irqrestore(&q->lock, f); return -ENOENT; }
        if (q->count < q->max_msgs) {
            for (int i = 0; i < IPC_MQ_DEPTH; i++) {
                if (!q->msgs[i].used) {
                    q->msgs[i].used = true;
                    q->msgs[i].prio = prio;
                    q->msgs[i].len = (uint16_t)len;
                    memcpy(q->msgs[i].data, msg, len);
                    q->order[q->count++] = (uint8_t)i;
                    g_ipc_stats.mq_sent++;
                    spin_unlock_irqrestore(&q->lock, f);
                    trace_record_event(TRACE_IPC_SEND, 26, (uint32_t)mqd, (uint32_t)len);
                    wq_wake_one(&q->rd_wq);
                    return (int)len;
                }
            }
        }
        g_ipc_stats.backpressure_hits++;
        spin_unlock_irqrestore(&q->lock, f);
        if (timeout_us < 0) { g_ipc_stats.mq_drops++; return -EAGAIN; }
        ktime_t remaining = deadline ? deadline - ktime_get_us() : 5000;
        if (remaining <= 0) { g_ipc_stats.mq_drops++; return -ETIMEDOUT; }
        if (wq_wait_interruptible(&q->wr_wq, MIN(remaining, 5000)) == -EINTR) return -EINTR;
    }
}

int ipc_mq_sendv(int mqd, const struct ipc_iovec *iov, int iovcnt, uint8_t prio, ktime_t timeout_us)
{
    if (!iov || iovcnt <= 0) return -EINVAL;
    uint8_t tmp[IPC_MQ_MAX_MSG];
    size_t off = 0;
    for (int i = 0; i < iovcnt; i++) {
        if (iov[i].len > 0 && !iov[i].base) return -EINVAL;
        if (iov[i].len > sizeof(tmp) - off) return -E2BIG;
        if (iov[i].len > 0) memcpy(tmp + off, iov[i].base, iov[i].len);
        off += iov[i].len;
    }
    return ipc_mq_send(mqd, tmp, off, prio, timeout_us);
}

int ipc_mq_recv(int mqd, void *buf, size_t cap, uint8_t *prio_out, ktime_t timeout_us)
{
    if (mqd < 0 || mqd >= IPC_MAX_MQ || !buf) return -EINVAL;
    struct mq_slot *q = &mqs[mqd];
    ktime_t deadline = ktime_deadline_us(timeout_us);
    for (;;) {
        uint32_t f = spin_lock_irqsave(&q->lock);
        if (!q->used) { spin_unlock_irqrestore(&q->lock, f); return -ENOENT; }
        if (q->count > 0) {
            size_t best = 0;
            for (size_t i = 1; i < q->count; i++)
                if (q->msgs[q->order[i]].prio > q->msgs[q->order[best]].prio) best = i;
            struct mq_msg *msg = &q->msgs[q->order[best]];
            size_t len = MIN(cap, (size_t)msg->len);
            memcpy(buf, msg->data, len);
            if (prio_out) *prio_out = msg->prio;
            msg->used = false;
            q->count--;
            memmove(&q->order[best], &q->order[best + 1], q->count - best);
            g_ipc_stats.mq_recv++;
            spin_unlock_irqrestore(&q->lock, f);
            trace_record_event(TRACE_IPC_RECV, 26, (uint32_t)mqd, (uint32_t)len);
            wq_wake_one(&q->wr_wq);
            return (int)len;
        }
        spin_unlock_irqrestore(&q->lock, f);
        if (timeout_us < 0) return -EAGAIN;
        ktime_t remaining = deadline ? deadline - ktime_get_us() : 5000;
        if (remaining <= 0) return -ETIMEDOUT;
        if (wq_wait_interruptible(&q->rd_wq, MIN(remaining, 5000)) == -EINTR) return -EINTR;
    }
}

int ipc_mq_close(int mqd)
{
    if (mqd < 0 || mqd >= IPC_MAX_MQ) return -EINVAL;
    bool was = false;
    int owner = 0;
    uint32_t f = spin_lock_irqsave(&ipc_lock);
    spin_lock(&mqs[mqd].lock);
    if (mqs[mqd].used) {
        mqs[mqd].used = false;
        owner = mqs[mqd].owner_rg;
        mqs[mqd].owner_rg = 0;
        mqs[mqd].count = 0;
        was = true;
    }
    spin_unlock(&mqs[mqd].lock);
    spin_unlock_irqrestore(&ipc_lock, f);
    if (was) {
#ifndef HOST_TEST
        rgroup_charge_ipc(owner, -1);
#else
        (void)owner;
#endif
        wq_wake_all(&mqs[mqd].rd_wq);
        wq_wake_all(&mqs[mqd].wr_wq);
    }
    return 0;
}

/* Shared Memory */
int ipc_shm_create(const char *name, size_t size, uint32_t mem_flags)
{
    if (!name || !size) return -EINVAL;
    if (strnlen(name, sizeof(shms[0].name)) == sizeof(shms[0].name)) return -ENAMETOOLONG;
    int rg = 0;
#ifndef HOST_TEST
    struct proc *curp = proc_current();
    rg = curp ? curp->rgroup_id : 0;
    if (!rgroup_check_ipc(rg, 1u)) return -ENOSPC;
#endif
    uint32_t f = spin_lock_irqsave(&ipc_lock);
    for (int i = 0; i < IPC_MAX_SHM; i++) {
        if (shms[i].used && strcmp(shms[i].name, name) == 0) {
            spin_unlock_irqrestore(&ipc_lock, f);
            return i;
        }
    }
    spin_unlock_irqrestore(&ipc_lock, f);
    void *mem = kzalloc(size, mem_flags ? mem_flags : MEM_KERNEL);
    if (!mem) return -ENOMEM;
    f = spin_lock_irqsave(&ipc_lock);
    int slot = -1;
    for (int i = 0; i < IPC_MAX_SHM; i++) {
        int existing = ipc_name_slot(name, shms[i].used, shms[i].name, i, &slot);
        if (existing >= 0) {
            spin_unlock_irqrestore(&ipc_lock, f);
            kfree(mem);
            return existing;
        }
    }
    if (slot < 0) {
        spin_unlock_irqrestore(&ipc_lock, f);
        kfree(mem);
        return -ENOSPC;
    }
    struct shm_slot *shm = &shms[slot];
    shm->used = true;
    shm->owner_rg = (int8_t)rg;
    strlcpy(shm->name, name, sizeof(shm->name));
    shm->base = mem;
    shm->size = size;
    shm->refs = 0;
    g_ipc_stats.shm_active++;
    spin_unlock_irqrestore(&ipc_lock, f);
#ifndef HOST_TEST
    rgroup_charge_ipc(rg, 1);
#endif
    return slot;
}

void *ipc_shm_attach(int shmid, size_t *size_out)
{
    if (shmid < 0 || shmid >= IPC_MAX_SHM) return NULL;
    uint32_t f = spin_lock_irqsave(&ipc_lock);
    if (!shms[shmid].used) { spin_unlock_irqrestore(&ipc_lock, f); return NULL; }
    shms[shmid].refs++;
    void *p = shms[shmid].base;
    if (size_out) *size_out = shms[shmid].size;
    spin_unlock_irqrestore(&ipc_lock, f);
    return p;
}

int ipc_shm_detach(int shmid)
{
    if (shmid < 0 || shmid >= IPC_MAX_SHM) return -ENOENT;
    uint32_t f = spin_lock_irqsave(&ipc_lock);
    if (!shms[shmid].used) { spin_unlock_irqrestore(&ipc_lock, f); return -ENOENT; }
    if (shms[shmid].refs > 0) shms[shmid].refs--;
    spin_unlock_irqrestore(&ipc_lock, f);
    return 0;
}

int ipc_shm_unlink(const char *name)
{
    if (!name) return -EINVAL;
    void *to_free = NULL;
    int owner = 0;
    uint32_t f = spin_lock_irqsave(&ipc_lock);
    for (int i = 0; i < IPC_MAX_SHM; i++) {
        if (shms[i].used && strcmp(shms[i].name, name) == 0) {
            if (shms[i].refs > 0) { spin_unlock_irqrestore(&ipc_lock, f); return -EBUSY; }
            to_free = shms[i].base;
            owner = shms[i].owner_rg;
            shms[i].owner_rg = 0;
            shms[i].used = false;
            shms[i].base = NULL;
            if (g_ipc_stats.shm_active > 0) g_ipc_stats.shm_active--;
            break;
        }
    }
    spin_unlock_irqrestore(&ipc_lock, f);
    if (to_free) {
#ifndef HOST_TEST
        rgroup_charge_ipc(owner, -1);
#else
        (void)owner;
#endif
        kfree(to_free);
        return 0;
    }
    return -ENOENT;
}

/* Event Channels */
int ipc_evch_create(const char *name)
{
    if (!name) return -EINVAL;
    int rg = 0;
#ifndef HOST_TEST
    struct proc *curp = proc_current();
    rg = curp ? curp->rgroup_id : 0;
    if (!rgroup_check_ipc(rg, 1u)) return -ENOSPC;
#endif
    uint32_t f = spin_lock_irqsave(&ipc_lock);
    for (int i = 0; i < IPC_MAX_EVCH; i++) {
        if (!evchs[i].used) {
            evchs[i].used = true;
            evchs[i].owner_rg = (int8_t)rg;
            strlcpy(evchs[i].name, name, sizeof(evchs[i].name));
            evf_init(&evchs[i].evf, 0);
            spin_unlock_irqrestore(&ipc_lock, f);
#ifndef HOST_TEST
            rgroup_charge_ipc(rg, 1);
#endif
            return i;
        }
    }
    spin_unlock_irqrestore(&ipc_lock, f);
    return -ENOSPC;
}

int ipc_evch_post(int ch, uint32_t bits)
{
    if (ch < 0 || ch >= IPC_MAX_EVCH || !evchs[ch].used) return -ENOENT;
    evf_set(&evchs[ch].evf, bits);
    g_ipc_stats.evch_posts++;
    return 0;
}

int ipc_evch_wait(int ch, uint32_t mask, uint32_t *out, ktime_t timeout_us)
{
    if (ch < 0 || ch >= IPC_MAX_EVCH || !evchs[ch].used) return -ENOENT;
    return evf_wait(&evchs[ch].evf, mask, false, true, out, timeout_us);
}

int ipc_evch_destroy(int ch)
{
    if (ch < 0 || ch >= IPC_MAX_EVCH) return -EINVAL;
    bool was = false;
    int owner = 0;
    uint32_t f = spin_lock_irqsave(&ipc_lock);
    if (evchs[ch].used) {
        evchs[ch].used = false;
        owner = evchs[ch].owner_rg;
        evchs[ch].owner_rg = 0;
        was = true;
    }
    spin_unlock_irqrestore(&ipc_lock, f);
    if (was) {
#ifndef HOST_TEST
        rgroup_charge_ipc(owner, -1);
#else
        (void)owner;
#endif
    }
    return 0;
}

/* Mailboxes */
int ipc_mbox_create(const char *name, size_t slots)
{
    if (!name) return -EINVAL;
    if (slots == 0 || slots > 16) slots = 16;
    int rg = 0;
#ifndef HOST_TEST
    struct proc *curp = proc_current();
    rg = curp ? curp->rgroup_id : 0;
    if (!rgroup_check_ipc(rg, 1u)) return -ENOSPC;
#endif
    uint32_t f = spin_lock_irqsave(&ipc_lock);
    for (int i = 0; i < IPC_MAX_MBOX; i++) {
        if (!mboxes[i].used) {
            mboxes[i].used = true;
            mboxes[i].owner_rg = (int8_t)rg;
            strlcpy(mboxes[i].name, name, sizeof(mboxes[i].name));
            mboxes[i].cap = slots;
            mboxes[i].head = mboxes[i].tail = 0;
            spin_unlock_irqrestore(&ipc_lock, f);
#ifndef HOST_TEST
            rgroup_charge_ipc(rg, 1);
#endif
            return i;
        }
    }
    spin_unlock_irqrestore(&ipc_lock, f);
    return -ENOSPC;
}

int ipc_mbox_send(int mb, uintptr_t token, uint32_t meta, ktime_t timeout_us)
{
    if (mb < 0 || mb >= IPC_MAX_MBOX || !mboxes[mb].used) return -ENOENT;
    struct mbox_slot *m = &mboxes[mb];
    uint32_t f = spin_lock_irqsave(&m->lock);
    if (m->head - m->tail >= m->cap) {
        g_ipc_stats.backpressure_hits++;
        spin_unlock_irqrestore(&m->lock, f);
        if (timeout_us < 0) return -EAGAIN;
        return -ENOSPC;
    }
    m->items[m->head % m->cap].token = token;
    m->items[m->head % m->cap].meta = meta;
    m->head++;
    g_ipc_stats.mbox_sent++;
    spin_unlock_irqrestore(&m->lock, f);
    wq_wake_one(&m->rd_wq);
    return 0;
}

int ipc_mbox_recv(int mb, uintptr_t *token, uint32_t *meta, ktime_t timeout_us)
{
    if (mb < 0 || mb >= IPC_MAX_MBOX || !mboxes[mb].used) return -ENOENT;
    struct mbox_slot *m = &mboxes[mb];
    uint32_t f = spin_lock_irqsave(&m->lock);
    if (m->head == m->tail) {
        spin_unlock_irqrestore(&m->lock, f);
        if (timeout_us < 0) return -EAGAIN;
        return -ENOMSG;
    }
    struct mbox_entry e = m->items[m->tail % m->cap];
    m->tail++;
    g_ipc_stats.mbox_recv++;
    spin_unlock_irqrestore(&m->lock, f);
    if (token) *token = e.token;
    if (meta) *meta = e.meta;
    wq_wake_one(&m->wr_wq);
    return 0;
}

int ipc_mbox_destroy(int mb)
{
    if (mb < 0 || mb >= IPC_MAX_MBOX) return -EINVAL;
    bool was = false;
    int owner = 0;
    uint32_t f = spin_lock_irqsave(&ipc_lock);
    if (mboxes[mb].used) {
        mboxes[mb].used = false;
        owner = mboxes[mb].owner_rg;
        mboxes[mb].owner_rg = 0;
        was = true;
    }
    spin_unlock_irqrestore(&ipc_lock, f);
    if (was) {
#ifndef HOST_TEST
        rgroup_charge_ipc(owner, -1);
#else
        (void)owner;
#endif
    }
    return 0;
}

void ipc_get_stats(struct ipc_stats *out)
{
    if (out) *out = g_ipc_stats;
}

XIP_TEXT int ipc_format(char *buf, size_t n)
{
    return snprintf(buf, n,
        "mq_sent=%u mq_recv=%u mq_drops=%u shm=%u mbox_sent=%u mbox_recv=%u evch=%u bp=%u\n",
        (unsigned)g_ipc_stats.mq_sent, (unsigned)g_ipc_stats.mq_recv,
        (unsigned)g_ipc_stats.mq_drops, (unsigned)g_ipc_stats.shm_active,
        (unsigned)g_ipc_stats.mbox_sent, (unsigned)g_ipc_stats.mbox_recv,
        (unsigned)g_ipc_stats.evch_posts, (unsigned)g_ipc_stats.backpressure_hits);
}
