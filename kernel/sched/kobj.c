/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <dyad/kernel.h>
#include <dyad/proc.h>
#include <dyad/sched.h>
#include <dyad/sync.h>
#include <dyad/time.h>

struct kobj {
    bool used;
    int owner;
    int type;
    int flags;
    uint32_t generation;
    uint32_t val;
    uint32_t init;
    uint32_t epoch;
    struct thread *owner_thread;
    int owner_tid;
    uint8_t pi_active;
    struct wait_queue wq;
    spinlock_t lock;
};

static struct kobj kobjs[CONFIG_MAX_KOBJS];
static spinlock_t kobj_table_lock = SPINLOCK_INIT;

#define FUTEX_BUCKETS 16
static struct {
    struct wait_queue wq;
} futex_table[FUTEX_BUCKETS];

static struct kobj *kobj_lookup(int handle, uint32_t *out_gen)
{
    if (handle <= 0) return NULL;
    int idx = (handle & 0xff) - 1;
    uint32_t gen = (uint32_t)handle >> 8;
    if (idx < 0 || idx >= CONFIG_MAX_KOBJS) return NULL;
    struct kobj *o = &kobjs[idx];
    if (!o->used || o->generation != gen) return NULL;
    if (out_gen) *out_gen = gen;
    return o;
}

int kobj_init(void)
{
    memset(kobjs, 0, sizeof(kobjs));
    spin_init(&kobj_table_lock);
    for (int i = 0; i < CONFIG_MAX_KOBJS; i++) {
        wq_init(&kobjs[i].wq);
        spin_init(&kobjs[i].lock);
    }
    for (int i = 0; i < FUTEX_BUCKETS; i++) {
        wq_init(&futex_table[i].wq);
    }
    return 0;
}

int kobj_create(int type, int flags, uint32_t init)
{
    if (type != DYAD_KOBJ_MUTEX && type != DYAD_KOBJ_SEM &&
        type != DYAD_KOBJ_EVENT && type != DYAD_KOBJ_BARRIER) return -EINVAL;
    if (flags != 0) return -EINVAL;
    if (type == DYAD_KOBJ_BARRIER && init == 0) return -EINVAL;
    int owner = proc_current()->pid;
    uint32_t tf = spin_lock_irqsave(&kobj_table_lock);
    for (int i = 0; i < CONFIG_MAX_KOBJS; i++) {
        if (!kobjs[i].used) {
            uint32_t f = spin_lock_irqsave(&kobjs[i].lock);
            kobjs[i].generation = (kobjs[i].generation + 1u) & 0x7fffffu;
            if (!kobjs[i].generation) kobjs[i].generation = 1u;
            kobjs[i].used = true;
            kobjs[i].owner = owner;
            kobjs[i].type = type;
            kobjs[i].flags = flags;
            kobjs[i].val = (type == DYAD_KOBJ_BARRIER) ? 0 : init;
            kobjs[i].init = init;
            kobjs[i].epoch = 0;
            kobjs[i].owner_thread = NULL;
            kobjs[i].owner_tid = 0;
            kobjs[i].pi_active = 0;
            int handle = (int)((kobjs[i].generation << 8) | (uint32_t)(i + 1));
            spin_unlock_irqrestore(&kobjs[i].lock, f);
            spin_unlock_irqrestore(&kobj_table_lock, tf);
            return handle;
        }
    }
    spin_unlock_irqrestore(&kobj_table_lock, tf);
    return -ENOSPC;
}

int kobj_destroy(int handle)
{
    int me = proc_current()->pid;
    uint32_t tf = spin_lock_irqsave(&kobj_table_lock);
    struct kobj *o = kobj_lookup(handle, NULL);
    if (!o) { spin_unlock_irqrestore(&kobj_table_lock, tf); return -EINVAL; }
    uint32_t f = spin_lock_irqsave(&o->lock);
    if (o->owner != me && me != 0) {
        spin_unlock_irqrestore(&o->lock, f);
        spin_unlock_irqrestore(&kobj_table_lock, tf);
        return -EPERM;
    }
    struct thread *restore_target = (o->type == DYAD_KOBJ_MUTEX && o->pi_active &&
                                     o->owner_thread && o->owner_thread->tid == o->owner_tid &&
                                     o->owner_thread->state != TH_UNUSED)
                                  ? o->owner_thread : NULL;
    o->used = false;
    o->owner = -1;
    o->owner_thread = NULL;
    o->owner_tid = 0;
    o->pi_active = 0;
    if (restore_target) sched_restore_prio(restore_target);
    spin_unlock_irqrestore(&o->lock, f);
    spin_unlock_irqrestore(&kobj_table_lock, tf);
    wq_wake_all(&o->wq);
    return 0;
}

void kobj_destroy_owner(int owner)
{
    for (int i = 0; i < CONFIG_MAX_KOBJS; i++) {
        uint32_t tf = spin_lock_irqsave(&kobj_table_lock);
        uint32_t f = spin_lock_irqsave(&kobjs[i].lock);
        bool match = kobjs[i].used && kobjs[i].owner == owner;
        if (match) {
            struct thread *restore_target = (kobjs[i].type == DYAD_KOBJ_MUTEX && kobjs[i].pi_active &&
                                             kobjs[i].owner_thread && kobjs[i].owner_thread->tid == kobjs[i].owner_tid &&
                                             kobjs[i].owner_thread->state != TH_UNUSED)
                                          ? kobjs[i].owner_thread : NULL;
            kobjs[i].used = false;
            kobjs[i].owner = -1;
            kobjs[i].owner_thread = NULL;
            kobjs[i].owner_tid = 0;
            kobjs[i].pi_active = 0;
            if (restore_target) sched_restore_prio(restore_target);
        }
        spin_unlock_irqrestore(&kobjs[i].lock, f);
        spin_unlock_irqrestore(&kobj_table_lock, tf);
        if (match) wq_wake_all(&kobjs[i].wq);
    }
}

int kobj_wait(int handle, int64_t timeout_us)
{
    uint32_t gen = 0;
    uint32_t tf = spin_lock_irqsave(&kobj_table_lock);
    struct kobj *o = kobj_lookup(handle, &gen);
    if (!o) { spin_unlock_irqrestore(&kobj_table_lock, tf); return -EINVAL; }
    int me = proc_current()->pid;
    if (o->owner != me && me != 0) { spin_unlock_irqrestore(&kobj_table_lock, tf); return -EPERM; }
    spin_unlock_irqrestore(&kobj_table_lock, tf);

    ktime_t deadline = 0;
    if (timeout_us > 0) {
        ktime_t now = ktime_get_us();
        deadline = now + MIN(timeout_us, INT64_MAX - now);
    }
    bool in_barrier = false;
    uint32_t my_epoch = 0;
    struct thread *cur = current_thread();
    for (;;) {
        uint32_t f = spin_lock_irqsave(&o->lock);
        if (!o->used || o->generation != gen) { spin_unlock_irqrestore(&o->lock, f); return -ECANCELED; }
        if (o->type == DYAD_KOBJ_MUTEX) {
            if (o->val == 0) {
                o->val = 1;
                o->owner_thread = cur;
                o->owner_tid = cur ? cur->tid : 0;
                o->pi_active = 0;
                spin_unlock_irqrestore(&o->lock, f);
                return 0;
            }
            if (cur && o->owner_thread && o->owner_thread->tid == o->owner_tid &&
                o->owner_thread->state != TH_UNUSED && cur->prio > o->owner_thread->prio) {
                if (!o->pi_active) {
                    o->pi_active = 1;
                    sched_boost_prio(o->owner_thread, cur->prio);
                } else {
                    sched_raise_prio(o->owner_thread, cur->prio);
                }
            }
        } else if (o->type == DYAD_KOBJ_SEM) {
            if (o->val > 0) { o->val--; spin_unlock_irqrestore(&o->lock, f); return 0; }
        } else if (o->type == DYAD_KOBJ_EVENT) {
            if (o->val != 0) { uint32_t v = o->val; o->val = 0; spin_unlock_irqrestore(&o->lock, f); return (int)v; }
        } else if (o->type == DYAD_KOBJ_BARRIER) {
            if (!in_barrier) {
                my_epoch = o->epoch;
                o->val++;
                in_barrier = true;
                if (o->val >= o->init) {
                    o->val = 0;
                    o->epoch++;
                    spin_unlock_irqrestore(&o->lock, f);
                    wq_wake_all(&o->wq);
                    return 0;
                }
            } else if (o->epoch != my_epoch) {
                spin_unlock_irqrestore(&o->lock, f);
                return 0;
            }
        }
        spin_unlock_irqrestore(&o->lock, f);
        ktime_t wait_us = 10000;
        if (deadline) {
            ktime_t now = ktime_get_us();
            if (now >= deadline) {
                if (in_barrier) {
                    f = spin_lock_irqsave(&o->lock);
                    if (o->used && o->generation == gen) {
                        if (o->epoch != my_epoch) {
                            spin_unlock_irqrestore(&o->lock, f);
                            return 0;
                        }
                        if (o->val > 0) o->val--;
                    }
                    spin_unlock_irqrestore(&o->lock, f);
                }
                return -ETIMEDOUT;
            }
            wait_us = deadline - now;
        }
        int r = wq_wait_interruptible(&o->wq, wait_us);
        if (r == -EINTR || (deadline && r == -ETIMEDOUT)) {
            if (in_barrier) {
                f = spin_lock_irqsave(&o->lock);
                if (o->used && o->generation == gen) {
                    if (o->epoch != my_epoch) {
                        spin_unlock_irqrestore(&o->lock, f);
                        return 0;
                    }
                    if (o->val > 0) o->val--;
                }
                spin_unlock_irqrestore(&o->lock, f);
            }
            return r;
        }
    }
}

int kobj_signal(int handle, uint32_t arg)
{
    uint32_t gen = 0;
    uint32_t tf = spin_lock_irqsave(&kobj_table_lock);
    struct kobj *o = kobj_lookup(handle, &gen);
    if (!o) { spin_unlock_irqrestore(&kobj_table_lock, tf); return -EINVAL; }
    int me = proc_current()->pid;
    if (o->owner != me && me != 0) { spin_unlock_irqrestore(&kobj_table_lock, tf); return -EPERM; }
    spin_unlock_irqrestore(&kobj_table_lock, tf);

    struct thread *cur = current_thread();
    uint32_t f = spin_lock_irqsave(&o->lock);
    if (!o->used || o->generation != gen) { spin_unlock_irqrestore(&o->lock, f); return -EINVAL; }
    int type = o->type;
    if (type == DYAD_KOBJ_MUTEX) {
        if (!o->val || (o->owner_thread && (o->owner_thread != cur || o->owner_thread->tid != o->owner_tid))) {
            spin_unlock_irqrestore(&o->lock, f);
            return -EPERM;
        }
        if (o->pi_active && o->owner_thread && o->owner_thread->tid == o->owner_tid &&
            o->owner_thread->state != TH_UNUSED)
            sched_restore_prio(o->owner_thread);
        o->pi_active = 0;
        o->owner_thread = NULL;
        o->owner_tid = 0;
        o->val = 0;
    } else if (type == DYAD_KOBJ_SEM) {
        uint32_t add = arg ? arg : 1;
        o->val = (UINT32_MAX - o->val < add) ? UINT32_MAX : o->val + add;
    } else if (type == DYAD_KOBJ_EVENT) {
        o->val |= (arg ? arg : 1);
    } else {
        spin_unlock_irqrestore(&o->lock, f);
        return -EINVAL;
    }
    spin_unlock_irqrestore(&o->lock, f);
    if (type == DYAD_KOBJ_EVENT) wq_wake_all(&o->wq);
    else wq_wake_one(&o->wq);
    return 0;
}

int futex_op(int *uaddr, int op, int val, const struct dyad_timespec *ts)
{
    if (!uaddr || ((uintptr_t)uaddr & 3u)) return -EINVAL;
    size_t bucket = (((uintptr_t)uaddr) >> 2) & (FUTEX_BUCKETS - 1u);
    struct wait_queue *wq = &futex_table[bucket].wq;
    if (op == DYAD_FUTEX_WAIT) {
        struct thread *t = current_thread();
        if (!t) return -EINVAL;
        ktime_t timeout_us = 0;
        bool zero_timeout = false;
        if (ts) {
            if (ts->tv_sec < 0 || ts->tv_nsec < 0 || ts->tv_nsec >= 1000000000 ||
                ts->tv_sec > (INT64_MAX - 999999) / 1000000) return -EINVAL;
            timeout_us = ts->tv_sec * 1000000LL + ts->tv_nsec / 1000;
            if (timeout_us == 0 && ts->tv_nsec > 0) timeout_us = 1;
            if (timeout_us == 0) zero_timeout = true;
        }
        uint32_t f = spin_lock_irqsave(&wq->lock);
        if (*(volatile int *)uaddr != val) {
            spin_unlock_irqrestore(&wq->lock, f);
            return -EAGAIN;
        }
        if (zero_timeout) {
            spin_unlock_irqrestore(&wq->lock, f);
            return -ETIMEDOUT;
        }
        t->futex_addr = uaddr;
        if (!t->in_wq) {
            list_add_tail(&t->wq_node, &wq->waiters);
            t->in_wq = true;
        }
        sched_prepare_interruptible(timeout_us);
        spin_unlock_irqrestore(&wq->lock, f);
        sched_resched();
        f = spin_lock_irqsave(&wq->lock);
        if (t->in_wq) {
            list_del(&t->wq_node);
            t->in_wq = false;
        }
        t->futex_addr = NULL;
        spin_unlock_irqrestore(&wq->lock, f);
        return t->wait_status;
    }
    if (op == DYAD_FUTEX_WAKE) {
        if (val <= 0) return 0;
        int woke = 0;
        uint32_t f = spin_lock_irqsave(&wq->lock);
        struct list_head *pos = wq->waiters.next;
        while (pos != &wq->waiters && woke < val) {
            struct list_head *next = pos->next;
            struct thread *t = list_entry(pos, struct thread, wq_node);
            if (t->futex_addr == uaddr) {
                list_del(pos);
                t->in_wq = false;
                t->futex_addr = NULL;
                sched_unblock(t, 0);
                woke++;
            }
            pos = next;
        }
        spin_unlock_irqrestore(&wq->lock, f);
        return woke;
    }
    return -ENOSYS;
}
