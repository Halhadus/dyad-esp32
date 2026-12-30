/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <dyad/kernel.h>
#include <dyad/sync.h>
#include <dyad/sched.h>
#include <dyad/time.h>
#include <dyad/trace.h>
#include <limits.h>

static uint32_t g_deadlocks = 0;
static uint32_t g_total_contentions = 0;
static uint32_t g_total_acquisitions = 0;
static uint16_t g_next_lock_id = 1;
static volatile uint32_t g_rcu_gen = 0;
static volatile uint32_t g_rcu_cpu_epoch[CONFIG_MAX_CORES];
static volatile int g_rcu_readers = 0;

void wq_init(struct wait_queue *wq)
{
    spin_init(&wq->lock);
    list_init(&wq->waiters);
}

void wq_wake_one(struct wait_queue *wq) { wq_wake_n(wq, 1); }

int wq_wake_n(struct wait_queue *wq, int max)
{
    if (max <= 0) return 0;
    int woke = 0;
    uint32_t f = spin_lock_irqsave(&wq->lock);
    while (woke < max) {
        struct list_head *n = list_pop_front(&wq->waiters);
        if (!n) break;
        struct thread *t = list_entry(n, struct thread, wq_node);
        t->in_wq = false;
        t->waiting_on_owner = NULL;
        sched_unblock(t, 0);
        woke++;
    }
    spin_unlock_irqrestore(&wq->lock, f);
    return woke;
}

void wq_wake_all(struct wait_queue *wq) { (void)wq_wake_n(wq, INT_MAX); }

/* Enter with the queue locked and IRQs saved. Drop both before rescheduling. */
static int wait_locked(struct wait_queue *wq, ktime_t timeout_us, bool interruptible, uint32_t f)
{
    struct thread *t = current_thread();
    if (!t) { spin_unlock_irqrestore(&wq->lock, f); return -EINVAL; }
    if (!t->in_wq) {
        list_add_tail(&t->wq_node, &wq->waiters);
        t->in_wq = true;
    }
    if (interruptible) sched_prepare_interruptible(timeout_us);
    else sched_prepare_block(timeout_us);
    spin_unlock_irqrestore(&wq->lock, f);
    sched_resched();
    f = spin_lock_irqsave(&wq->lock);
    if (t->in_wq) {
        list_del(&t->wq_node);
        t->in_wq = false;
    }
    t->waiting_on_owner = NULL;
    spin_unlock_irqrestore(&wq->lock, f);
    return t->wait_status;
}

int wq_wait_timeout(struct wait_queue *wq, ktime_t timeout_us)
{
    return wait_locked(wq, timeout_us, false, spin_lock_irqsave(&wq->lock));
}

int wq_wait_interruptible_locked(struct wait_queue *wq, ktime_t timeout_us, uint32_t flags)
{
    return wait_locked(wq, timeout_us, true, flags);
}

int wq_wait_interruptible(struct wait_queue *wq, ktime_t timeout_us)
{
    return wq_wait_interruptible_locked(wq, timeout_us, spin_lock_irqsave(&wq->lock));
}

/* Keep the predicate protected until wakeups are serialized by the queue lock. */
static void wait_guarded(struct wait_queue *wq, spinlock_t *guard, uint32_t flags, ktime_t delay)
{
    spin_lock(&wq->lock);
    spin_unlock(guard);
    (void)wait_locked(wq, delay, false, flags);
}

static ktime_t wait_slice(ktime_t deadline, ktime_t limit)
{
    if (!deadline) return limit;
    ktime_t remaining = deadline - ktime_get_us();
    return MIN(remaining, limit);
}

bool lock_would_deadlock(void *waiter_ptr, void *owner_ptr)
{
    if (!waiter_ptr || !owner_ptr) return false;
    if (waiter_ptr == owner_ptr) return true;
    struct thread *p = (struct thread *)owner_ptr;
    for (int hop = 0; hop < 16 && p; hop++) {
        void *next = p->waiting_on_owner;
        if (!next) return false;
        if (next == waiter_ptr) return true;
        p = (struct thread *)next;
    }
    return false;
}

void mutex_init_named(struct mutex *m, const char *name, bool recursive, uint8_t ceiling_prio)
{
    m->locked = 0;
    m->pi_active = 0;
    m->recursive = recursive ? 1 : 0;
    m->ceiling_prio = ceiling_prio;
    m->saved_prio = 0;
    m->recursion = 0;
    m->contentions = 0;
    m->acquisitions = 0;
    m->lock_id = g_next_lock_id++;
    m->_pad = 0;
    m->owner = NULL;
    m->name = name;
    wq_init(&m->wq);
    spin_init(&m->lock);
}

void mutex_init(struct mutex *m)
{
    mutex_init_named(m, "mtx", false, 0);
}

int mutex_trylock(struct mutex *m)
{
    struct thread *cur = current_thread();
    uint32_t f = spin_lock_irqsave(&m->lock);
    if (!m->locked) {
        m->locked = 1;
        m->pi_active = 0;
        m->recursion = 1;
        m->owner = cur;
        m->acquisitions++;
        g_total_acquisitions++;
        if (cur && m->ceiling_prio && m->ceiling_prio > cur->prio) {
            m->saved_prio = cur->prio;
            m->pi_active = 1;
            sched_boost_prio(cur, m->ceiling_prio);
        }
        spin_unlock_irqrestore(&m->lock, f);
        return 0;
    }
    if (m->recursive && m->owner == cur) {
        m->recursion++;
        spin_unlock_irqrestore(&m->lock, f);
        return 0;
    }
    spin_unlock_irqrestore(&m->lock, f);
    return -EBUSY;
}

int mutex_lock_timeout(struct mutex *m, ktime_t timeout_us)
{
    struct thread *cur = current_thread();
    ktime_t deadline = ktime_deadline_us(timeout_us);
    for (;;) {
        uint32_t f = spin_lock_irqsave(&m->lock);
        if (!m->locked) {
            m->locked = 1;
            m->pi_active = 0;
            m->recursion = 1;
            m->owner = cur;
            m->acquisitions++;
            g_total_acquisitions++;
            if (cur && m->ceiling_prio && m->ceiling_prio > cur->prio) {
                m->saved_prio = cur->prio;
                m->pi_active = 1;
                sched_boost_prio(cur, m->ceiling_prio);
            }
            if (cur) cur->waiting_on_owner = NULL;
            spin_unlock_irqrestore(&m->lock, f);
            return 0;
        }
        if (m->recursive && m->owner == cur) {
            m->recursion++;
            spin_unlock_irqrestore(&m->lock, f);
            return 0;
        }
        struct thread *owner = (struct thread *)m->owner;
        if (CONFIG_DEADLOCK_DETECT && cur && owner && lock_would_deadlock(cur, owner)) {
            g_deadlocks++;
            trace_record_event(TRACE_LOCK_DEADLK, 0, (uint32_t)m->lock_id, (uint32_t)cur->tid);
            spin_unlock_irqrestore(&m->lock, f);
            klog_warn("sync", "deadlock detected on mutex %s (tid=%d)", m->name ? m->name : "?", cur->tid);
            return -EDEADLK;
        }
        ktime_t delay = wait_slice(deadline, 10000);
        if (delay <= 0) { spin_unlock_irqrestore(&m->lock, f); return -ETIMEDOUT; }
        m->contentions++;
        g_total_contentions++;
        trace_record_event(TRACE_LOCK_CONTEND, 0, (uint32_t)m->lock_id, cur ? (uint32_t)cur->tid : 0);
        if (cur && owner && owner->state != TH_UNUSED) {
            cur->waiting_on_owner = owner;
            if (cur->prio > owner->prio) {
                if (!m->pi_active) {
                    m->pi_active = 1;
                    sched_boost_prio(owner, cur->prio);
                } else {
                    sched_raise_prio(owner, cur->prio);
                }
            }
        }
        wait_guarded(&m->wq, &m->lock, f, delay);
    }
}

void mutex_lock(struct mutex *m)
{
    (void)mutex_lock_timeout(m, 0);
}

void mutex_unlock(struct mutex *m)
{
    uint32_t f = spin_lock_irqsave(&m->lock);
    struct thread *cur = current_thread();
    if (!m->locked || (m->owner && m->owner != cur)) {
        spin_unlock_irqrestore(&m->lock, f);
        return;
    }
    if (m->recursive && m->recursion > 1) {
        m->recursion--;
        spin_unlock_irqrestore(&m->lock, f);
        return;
    }
    bool restore = m->pi_active != 0;
    m->pi_active = 0;
    m->locked = 0;
    m->recursion = 0;
    m->owner = NULL;
    if (restore && cur) sched_restore_prio(cur);
    spin_unlock_irqrestore(&m->lock, f);
    wq_wake_one(&m->wq);
}

void sem_init(struct semaphore *s, int init)
{
    s->count = init;
    s->max_count = INT_MAX;
    wq_init(&s->wq);
    spin_init(&s->lock);
}

void sem_init_binary(struct semaphore *s, int init)
{
    s->count = init ? 1 : 0;
    s->max_count = 1;
    wq_init(&s->wq);
    spin_init(&s->lock);
}

void sem_down(struct semaphore *s) { (void)sem_down_timeout(s, 0); }

int sem_down_timeout(struct semaphore *s, ktime_t timeout_us)
{
    ktime_t deadline = ktime_deadline_us(timeout_us);
    for (;;) {
        uint32_t f = spin_lock_irqsave(&s->lock);
        if (s->count > 0) {
            s->count--;
            spin_unlock_irqrestore(&s->lock, f);
            return 0;
        }
        ktime_t delay = wait_slice(deadline, deadline ? INT64_MAX : 10000);
        if (delay <= 0) { spin_unlock_irqrestore(&s->lock, f); return -ETIMEDOUT; }
        wait_guarded(&s->wq, &s->lock, f, delay);
    }
}

void sem_up(struct semaphore *s)
{
    uint32_t f = spin_lock_irqsave(&s->lock);
    if (s->count < s->max_count) s->count++;
    spin_unlock_irqrestore(&s->lock, f);
    wq_wake_one(&s->wq);
}

/* RWLock */
void rwlock_init(struct rwlock *rw)
{
    rw->readers = 0;
    rw->writer = false;
    rw->writer_owner = NULL;
    wq_init(&rw->rd_wq);
    wq_init(&rw->wr_wq);
    spin_init(&rw->lock);
}

void rwlock_read_lock(struct rwlock *rw)
{
    for (;;) {
        uint32_t f = spin_lock_irqsave(&rw->lock);
        if (!rw->writer) { rw->readers++; spin_unlock_irqrestore(&rw->lock, f); return; }
        wait_guarded(&rw->rd_wq, &rw->lock, f, 5000);
    }
}

void rwlock_read_unlock(struct rwlock *rw)
{
    bool wake_wr = false;
    uint32_t f = spin_lock_irqsave(&rw->lock);
    if (rw->readers > 0 && --rw->readers == 0) wake_wr = true;
    spin_unlock_irqrestore(&rw->lock, f);
    if (wake_wr) wq_wake_one(&rw->wr_wq);
}

void rwlock_write_lock(struct rwlock *rw)
{
    for (;;) {
        uint32_t f = spin_lock_irqsave(&rw->lock);
        if (!rw->writer && rw->readers == 0) {
            rw->writer = true;
            rw->writer_owner = current_thread();
            spin_unlock_irqrestore(&rw->lock, f);
            return;
        }
        wait_guarded(&rw->wr_wq, &rw->lock, f, 5000);
    }
}

void rwlock_write_unlock(struct rwlock *rw)
{
    uint32_t f = spin_lock_irqsave(&rw->lock);
    rw->writer = false;
    rw->writer_owner = NULL;
    spin_unlock_irqrestore(&rw->lock, f);
    wq_wake_one(&rw->wr_wq);
    wq_wake_all(&rw->rd_wq);
}

/* Condition variable */
void cond_init(struct condvar *cv) { wq_init(&cv->wq); }
int cond_wait_timeout(struct condvar *cv, struct mutex *m, ktime_t timeout_us)
{
    uint32_t f = spin_lock_irqsave(&cv->wq.lock);
    mutex_unlock(m);
    int r = wait_locked(&cv->wq, timeout_us, false, f);
    mutex_lock(m);
    return r;
}
void cond_wait(struct condvar *cv, struct mutex *m) { (void)cond_wait_timeout(cv, m, 0); }
void cond_signal(struct condvar *cv) { wq_wake_one(&cv->wq); }
void cond_broadcast(struct condvar *cv) { wq_wake_all(&cv->wq); }

/* Event flags */
void evf_init(struct event_flags *e, uint32_t init)
{
    e->bits = init;
    wq_init(&e->wq);
    spin_init(&e->lock);
}
void evf_set(struct event_flags *e, uint32_t bits)
{
    uint32_t f = spin_lock_irqsave(&e->lock);
    e->bits |= bits;
    spin_unlock_irqrestore(&e->lock, f);
    wq_wake_all(&e->wq);
}
void evf_clear(struct event_flags *e, uint32_t bits)
{
    uint32_t f = spin_lock_irqsave(&e->lock);
    e->bits &= ~bits;
    spin_unlock_irqrestore(&e->lock, f);
}
int evf_wait(struct event_flags *e, uint32_t mask, bool wait_all, bool auto_clear,
             uint32_t *out, ktime_t timeout_us)
{
    ktime_t deadline = ktime_deadline_us(timeout_us);
    for (;;) {
        uint32_t f = spin_lock_irqsave(&e->lock);
        uint32_t b = e->bits;
        bool ok = wait_all ? ((b & mask) == mask) : ((b & mask) != 0);
        if (ok) {
            if (out) *out = b & mask;
            if (auto_clear) e->bits &= ~mask;
            spin_unlock_irqrestore(&e->lock, f);
            return 0;
        }
        ktime_t delay = wait_slice(deadline, 5000);
        if (delay <= 0) { spin_unlock_irqrestore(&e->lock, f); return -ETIMEDOUT; }
        wait_guarded(&e->wq, &e->lock, f, delay);
    }
}

/* Completion */
void comp_init(struct completion *c) { c->done = 0; wq_init(&c->wq); spin_init(&c->lock); }
void comp_reinit(struct completion *c)
{
    uint32_t f = spin_lock_irqsave(&c->lock);
    c->done = 0;
    spin_unlock_irqrestore(&c->lock, f);
}
void comp_complete(struct completion *c)
{
    uint32_t f = spin_lock_irqsave(&c->lock);
    if (c->done < UINT32_MAX / 2u) c->done++;
    spin_unlock_irqrestore(&c->lock, f);
    wq_wake_one(&c->wq);
}
void comp_complete_all(struct completion *c)
{
    uint32_t f = spin_lock_irqsave(&c->lock);
    c->done = UINT32_MAX / 2u;
    spin_unlock_irqrestore(&c->lock, f);
    wq_wake_all(&c->wq);
}
int comp_wait_timeout(struct completion *c, ktime_t timeout_us)
{
    ktime_t deadline = ktime_deadline_us(timeout_us);
    for (;;) {
        uint32_t f = spin_lock_irqsave(&c->lock);
        if (c->done > 0) {
            if (c->done < UINT32_MAX / 2u) c->done--;
            spin_unlock_irqrestore(&c->lock, f);
            return 0;
        }
        ktime_t delay = wait_slice(deadline, 5000);
        if (delay <= 0) { spin_unlock_irqrestore(&c->lock, f); return -ETIMEDOUT; }
        wait_guarded(&c->wq, &c->lock, f, delay);
    }
}

/* Barrier */
void kbar_init(struct kbarrier *b, uint32_t count)
{
    b->target = count ? count : 1u;
    b->waiting = 0;
    b->gen = 0;
    wq_init(&b->wq);
    spin_init(&b->lock);
}
int kbar_wait(struct kbarrier *b, ktime_t timeout_us)
{
    ktime_t deadline = ktime_deadline_us(timeout_us);
    uint32_t f = spin_lock_irqsave(&b->lock);
    uint32_t my_gen = b->gen;
    b->waiting++;
    if (b->waiting >= b->target) {
        b->waiting = 0;
        b->gen++;
        spin_unlock_irqrestore(&b->lock, f);
        wq_wake_all(&b->wq);
        return 1;
    }
    while (b->gen == my_gen) {
        ktime_t delay = wait_slice(deadline, 5000);
        if (delay <= 0) {
            b->waiting--;
            spin_unlock_irqrestore(&b->lock, f);
            return -ETIMEDOUT;
        }
        wait_guarded(&b->wq, &b->lock, f, delay);
        f = spin_lock_irqsave(&b->lock);
    }
    spin_unlock_irqrestore(&b->lock, f);
    return 0;
}

/* Epoch-based RCU with per-core nesting, parked-CPU skip, and wraparound-safe epochs */
static uint16_t g_rcu_depth[CONFIG_MAX_CORES];
#ifndef HOST_TEST
#include <dyad/irq.h>
extern bool smp_ap_parked(void);
static struct work_item g_rcu_work;
static void rcu_drain_work(void *arg) { (void)arg; (void)rcu_drain(); }
#endif

void rcu_read_lock(void)
{
    uint32_t f = arch_irq_save();
    int c = cpu_id();
    if (c >= 0 && c < CONFIG_MAX_CORES) {
        if (g_rcu_depth[c]++ == 0u) g_rcu_cpu_epoch[c] = __atomic_load_n(&g_rcu_gen, __ATOMIC_ACQUIRE);
    }
    __sync_fetch_and_add(&g_rcu_readers, 1);
    memw();
    arch_irq_restore(f);
}

void rcu_read_unlock(void)
{
    uint32_t f = arch_irq_save();
    memw();
    __sync_fetch_and_sub(&g_rcu_readers, 1);
    int c = cpu_id();
    if (c >= 0 && c < CONFIG_MAX_CORES) {
        if (g_rcu_depth[c] > 0u && --g_rcu_depth[c] == 0u)
            __atomic_store_n(&g_rcu_cpu_epoch[c], __atomic_load_n(&g_rcu_gen, __ATOMIC_ACQUIRE), __ATOMIC_RELEASE);
    }
    arch_irq_restore(f);
}

void rcu_quiescent_state(int cpu)
{
    if (cpu >= 0 && cpu < CONFIG_MAX_CORES && __atomic_load_n(&g_rcu_depth[cpu], __ATOMIC_ACQUIRE) == 0u)
        __atomic_store_n(&g_rcu_cpu_epoch[cpu], __atomic_load_n(&g_rcu_gen, __ATOMIC_ACQUIRE), __ATOMIC_RELEASE);
}

static volatile uint32_t g_rcu_timeouts = 0;

#define RCU_CB_MAX 8
struct rcu_cb_slot {
    bool used;
    uint32_t target_gen;
    rcu_cb_t cb;
    void *ptr;
};
static struct rcu_cb_slot g_rcu_cbs[RCU_CB_MAX];
static spinlock_t g_rcu_lock = SPINLOCK_INIT;

uint32_t rcu_grace_timeouts(void) { return g_rcu_timeouts; }

uint32_t rcu_pending_count(void)
{
    uint32_t c = 0;
    uint32_t f = spin_lock_irqsave(&g_rcu_lock);
    for (int i = 0; i < RCU_CB_MAX; i++) if (g_rcu_cbs[i].used) c++;
    spin_unlock_irqrestore(&g_rcu_lock, f);
    return c;
}

int rcu_call(void *ptr, rcu_cb_t cb)
{
    if (!cb) return -EINVAL;
    uint32_t f = spin_lock_irqsave(&g_rcu_lock);
    for (int i = 0; i < RCU_CB_MAX; i++) {
        if (!g_rcu_cbs[i].used) {
            g_rcu_cbs[i].used = true;
            g_rcu_cbs[i].target_gen = __sync_add_and_fetch(&g_rcu_gen, 1u);
            g_rcu_cbs[i].cb = cb;
            g_rcu_cbs[i].ptr = ptr;
            spin_unlock_irqrestore(&g_rcu_lock, f);
#ifndef HOST_TEST
            (void)work_submit(&g_rcu_work, rcu_drain_work, NULL);
#endif
            return 0;
        }
    }
    spin_unlock_irqrestore(&g_rcu_lock, f);
    return -ENOSPC;
}

static bool rcu_cpu_is_parked(int c)
{
#ifndef HOST_TEST
    return (c == 1 && smp_ap_parked());
#else
    (void)c;
    return false;
#endif
}

int rcu_drain(void)
{
    if (g_rcu_readers != 0) return 0;
    uint32_t min_ep = 0;
    bool any_ep = false;
    for (int c = 0; c < CONFIG_MAX_CORES; c++) {
        if (rcu_cpu_is_parked(c)) continue;
        uint32_t ep = g_rcu_cpu_epoch[c];
        if (ep != 0u) {
            if (!any_ep || (int32_t)(ep - min_ep) < 0) {
                min_ep = ep;
                any_ep = true;
            }
        }
    }
    if (!any_ep) min_ep = g_rcu_gen;
    int ran = 0;
    for (;;) {
        rcu_cb_t cb = NULL;
        void *ptr = NULL;
        uint32_t f = spin_lock_irqsave(&g_rcu_lock);
        for (int i = 0; i < RCU_CB_MAX; i++) {
            if (g_rcu_cbs[i].used && (int32_t)(min_ep - g_rcu_cbs[i].target_gen) >= 0) {
                cb = g_rcu_cbs[i].cb;
                ptr = g_rcu_cbs[i].ptr;
                g_rcu_cbs[i].used = false;
                g_rcu_cbs[i].cb = NULL;
                g_rcu_cbs[i].ptr = NULL;
                break;
            }
        }
        spin_unlock_irqrestore(&g_rcu_lock, f);
        if (!cb) break;
        cb(ptr);
        ran++;
    }
    return ran;
}

int rcu_synchronize_timeout(uint32_t max_spins)
{
    uint32_t target = __sync_add_and_fetch(&g_rcu_gen, 1u);
    int self = cpu_id();
    if (self >= 0 && self < CONFIG_MAX_CORES && g_rcu_depth[self] == 0u)
        g_rcu_cpu_epoch[self] = target;
    for (uint32_t i = 0; i < max_spins; i++) {
        if (g_rcu_readers == 0) {
            bool all_passed = true;
            for (int c = 0; c < CONFIG_MAX_CORES; c++) {
                if (rcu_cpu_is_parked(c)) continue;
                uint32_t ep = g_rcu_cpu_epoch[c];
                if (ep != 0u && (int32_t)(ep - target) < 0) {
                    all_passed = false;
                    break;
                }
            }
            if (all_passed) {
                (void)rcu_drain();
                return 0;
            }
        }
        arch_cpu_relax();
    }
    __sync_fetch_and_add(&g_rcu_timeouts, 1u);
    return -ETIMEDOUT;
}

int rcu_synchronize(void)
{
    int r = rcu_synchronize_timeout(100000u);
    if (r < 0) {
        klog_warn("rcu", "grace period timed out (readers=%d gen=%u)",
                  (int)g_rcu_readers, (unsigned)g_rcu_gen);
    }
    return r;
}

void lock_prof_get(struct lock_stats *out)
{
    if (!out) return;
    out->deadlocks_detected = g_deadlocks;
    out->total_contentions = g_total_contentions;
    out->total_acquisitions = g_total_acquisitions;
    out->tracked_locks = (uint32_t)(g_next_lock_id - 1u);
}

XIP_TEXT int lock_prof_format(char *buf, size_t n)
{
    struct lock_stats st;
    lock_prof_get(&st);
    return snprintf(buf, n,
        "tracked=%u acquisitions=%u contentions=%u deadlocks=%u rcu_gen=%u\n",
        (unsigned)st.tracked_locks, (unsigned)st.total_acquisitions,
        (unsigned)st.total_contentions, (unsigned)st.deadlocks_detected,
        (unsigned)g_rcu_gen);
}
