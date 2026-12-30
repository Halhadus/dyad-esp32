/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef DYAD_SYNC_H
#define DYAD_SYNC_H

#include <dyad/kernel.h>
#include <dyad/list.h>

typedef struct {
    volatile uint32_t lock;
#if CONFIG_DEADLOCK_DETECT
    uint32_t contentions;
    uint32_t acquisitions;
#endif
} spinlock_t;

#if CONFIG_DEADLOCK_DETECT
#define SPINLOCK_INIT { 0, 0, 0 }
#else
#define SPINLOCK_INIT { 0 }
#endif

static inline void spin_init(spinlock_t *l)
{
    l->lock = 0;
#if CONFIG_DEADLOCK_DETECT
    l->contentions = 0;
    l->acquisitions = 0;
#endif
}
uint32_t arch_irq_save(void);
void     arch_irq_restore(uint32_t flags);
void     arch_cpu_relax(void);
uint32_t arch_cas32(volatile uint32_t *ptr, uint32_t expected, uint32_t desired);
uint32_t arch_xchg32(volatile uint32_t *ptr, uint32_t val);

static inline void spin_lock(spinlock_t *l)
{
    bool contended = false;
    while (arch_xchg32(&l->lock, 1) != 0) {
        contended = true;
        arch_cpu_relax();
    }
    memw();
#if CONFIG_DEADLOCK_DETECT
    l->acquisitions++;
    if (contended) l->contentions++;
#else
    (void)contended;
#endif
}

static inline void spin_unlock(spinlock_t *l)
{
    memw();
    l->lock = 0;
}

static inline uint32_t spin_lock_irqsave(spinlock_t *l)
{
    uint32_t flags = arch_irq_save();
    spin_lock(l);
    return flags;
}

static inline void spin_unlock_irqrestore(spinlock_t *l, uint32_t flags)
{
    spin_unlock(l);
    arch_irq_restore(flags);
}

struct wait_queue {
    spinlock_t lock;
    struct list_head waiters;
};

#define WAIT_QUEUE_INIT(name) { SPINLOCK_INIT, LIST_HEAD_INIT((name).waiters) }

void wq_init(struct wait_queue *wq);
void wq_wake_one(struct wait_queue *wq);
int  wq_wake_n(struct wait_queue *wq, int max);
void wq_wake_all(struct wait_queue *wq);
int  wq_wait_timeout(struct wait_queue *wq, ktime_t timeout_us);
int  wq_wait_interruptible(struct wait_queue *wq, ktime_t timeout_us);
/* Caller holds wq->lock with IRQs disabled. Consumes the lock and restores flags. */
int  wq_wait_interruptible_locked(struct wait_queue *wq, ktime_t timeout_us, uint32_t flags);

/* Mutex with priority inheritance, optional recursion, ceiling, and deadlock tracking */
struct mutex {
    volatile int locked;
    uint8_t  pi_active;
    uint8_t  recursive;
    uint8_t  ceiling_prio;
    uint8_t  saved_prio;
    uint32_t recursion;
    uint32_t contentions;
    uint32_t acquisitions;
    uint16_t lock_id;
    uint16_t _pad;
    void    *owner;
    const char *name;
    struct wait_queue wq;
    spinlock_t lock;
};

void mutex_init(struct mutex *m);
void mutex_init_named(struct mutex *m, const char *name, bool recursive, uint8_t ceiling_prio);
void mutex_lock(struct mutex *m);
int  mutex_lock_timeout(struct mutex *m, ktime_t timeout_us);
int  mutex_trylock(struct mutex *m);
void mutex_unlock(struct mutex *m);

/* Counting / Binary Semaphore */
struct semaphore {
    int count;
    int max_count;
    struct wait_queue wq;
    spinlock_t lock;
};

void sem_init(struct semaphore *s, int init);
void sem_init_binary(struct semaphore *s, int init);
void sem_down(struct semaphore *s);
int  sem_down_timeout(struct semaphore *s, ktime_t timeout_us);
void sem_up(struct semaphore *s);

/* Read-Write Lock */
struct rwlock {
    int readers;
    bool writer;
    void *writer_owner;
    struct wait_queue rd_wq;
    struct wait_queue wr_wq;
    spinlock_t lock;
};

void rwlock_init(struct rwlock *rw);
void rwlock_read_lock(struct rwlock *rw);
void rwlock_read_unlock(struct rwlock *rw);
void rwlock_write_lock(struct rwlock *rw);
void rwlock_write_unlock(struct rwlock *rw);

/* Condition Variable */
struct condvar {
    struct wait_queue wq;
};
void cond_init(struct condvar *cv);
int  cond_wait_timeout(struct condvar *cv, struct mutex *m, ktime_t timeout_us);
void cond_wait(struct condvar *cv, struct mutex *m);
void cond_signal(struct condvar *cv);
void cond_broadcast(struct condvar *cv);

/* Event Flags */
struct event_flags {
    volatile uint32_t bits;
    struct wait_queue wq;
    spinlock_t lock;
};
void evf_init(struct event_flags *e, uint32_t init);
void evf_set(struct event_flags *e, uint32_t bits);
void evf_clear(struct event_flags *e, uint32_t bits);
int  evf_wait(struct event_flags *e, uint32_t mask, bool wait_all, bool auto_clear,
              uint32_t *out, ktime_t timeout_us);

/* Completion */
struct completion {
    volatile uint32_t done;
    struct wait_queue wq;
    spinlock_t lock;
};
void comp_init(struct completion *c);
void comp_reinit(struct completion *c);
void comp_complete(struct completion *c);
void comp_complete_all(struct completion *c);
int  comp_wait_timeout(struct completion *c, ktime_t timeout_us);

/* Barrier */
struct kbarrier {
    uint32_t target;
    uint32_t waiting;
    uint32_t gen;
    struct wait_queue wq;
    spinlock_t lock;
};
void kbar_init(struct kbarrier *b, uint32_t count);
int  kbar_wait(struct kbarrier *b, ktime_t timeout_us);

/* Seqlock */
struct seqlock {
    volatile uint32_t seq;
    spinlock_t lock;
};
static inline void seqlock_init(struct seqlock *sl) { sl->seq = 0; spin_init(&sl->lock); }
static inline uint32_t seqlock_read_begin(const struct seqlock *sl)
{
    uint32_t s;
    do { s = sl->seq; memw(); } while (s & 1u);
    return s;
}
static inline bool seqlock_read_retry(const struct seqlock *sl, uint32_t start)
{
    memw();
    return sl->seq != start;
}
static inline void seqlock_write_lock(struct seqlock *sl) { spin_lock(&sl->lock); sl->seq++; memw(); }
static inline void seqlock_write_unlock(struct seqlock *sl) { memw(); sl->seq++; spin_unlock(&sl->lock); }

/* Epoch-based RCU (read-side critical section / grace period) */
typedef void (*rcu_cb_t)(void *ptr);
void rcu_read_lock(void);
void rcu_read_unlock(void);
void rcu_quiescent_state(int cpu);
int  rcu_synchronize(void);
int  rcu_synchronize_timeout(uint32_t max_spins);
int  rcu_call(void *ptr, rcu_cb_t cb);
int  rcu_drain(void);
uint32_t rcu_pending_count(void);
uint32_t rcu_grace_timeouts(void);

/* Deadlock detector & lock profiling */
struct lock_stats {
    uint32_t deadlocks_detected;
    uint32_t total_contentions;
    uint32_t total_acquisitions;
    uint32_t tracked_locks;
};
void lock_prof_get(struct lock_stats *out);
int  lock_prof_format(char *buf, size_t n);
bool lock_would_deadlock(void *waiter_tid, void *owner_tid);

#endif
