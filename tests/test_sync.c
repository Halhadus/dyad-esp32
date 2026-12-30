/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <assert.h>
#include <stdio.h>
#include <dyad/sched.h>
#include <dyad/time.h>
#include <dyad/trace.h>

static struct thread task;
static ktime_t now = 20, delay;
static uint32_t irq;
static struct completion done;
static struct condvar cv;
static struct mutex m;
static void (*wake)(void);

uint32_t arch_irq_save(void) { uint32_t old = irq; irq = 1; return old; }
void arch_irq_restore(uint32_t f) { irq = f; }
void arch_cpu_relax(void) { assert(0); }
uint32_t arch_xchg32(volatile uint32_t *p, uint32_t v) { uint32_t old = *p; *p = v; return old; }
ktime_t ktime_get_us(void) { return now; }
struct thread *current_thread(void) { return &task; }
void sched_prepare_block(ktime_t us) { assert(irq && task.in_wq && us > 0); delay = us; }
void sched_prepare_interruptible(ktime_t us) { sched_prepare_block(us); }
void sched_unblock(struct thread *t, int status) { assert(t == &task); t->wait_status = status; }
void sched_boost_prio(struct thread *t, uint8_t prio) {}
void sched_raise_prio(struct thread *t, uint8_t prio) {}
void sched_restore_prio(struct thread *t) {}
void trace_record_event(uint16_t type, uint8_t subsys, uint32_t a, uint32_t b) {}
int klog(int level, const char *tag, const char *fmt, ...) { return 0; }

void sched_resched(void)
{
    assert(!irq && task.in_wq);
    if (wake) { wake(); wake = NULL; assert(!task.in_wq); }
    else { now += delay; task.wait_status = -ETIMEDOUT; }
}

static void signal_done(void) { comp_complete(&done); }
static void signal_cv(void) { assert(!m.locked); cond_signal(&cv); }

int main(void)
{
    assert(ktime_deadline_us(INT64_MAX) == INT64_MAX);
    struct wait_queue wq;
    wq_init(&wq);
    uint32_t flags = spin_lock_irqsave(&wq.lock);
    assert(wq_wait_interruptible_locked(&wq, 3, flags) == -ETIMEDOUT);
    assert(!irq && !task.in_wq && !wq.lock.lock);
    struct kbarrier b;
    kbar_init(&b, 2);
    for (int i = 0; i < 2; i++) {
        assert(kbar_wait(&b, 7) == -ETIMEDOUT && !b.waiting && !b.gen);
        assert(delay == 7 && !task.in_wq);
    }
    comp_init(&done);
    wake = signal_done;
    assert(comp_wait_timeout(&done, INT64_MAX) == 0);
    assert(comp_wait_timeout(&done, 1) == -ETIMEDOUT && delay == 1);
    comp_complete_all(&done);
    assert(comp_wait_timeout(&done, 1) == 0 && comp_wait_timeout(&done, 1) == 0);
    comp_reinit(&done);
    assert(comp_wait_timeout(&done, 5001) == -ETIMEDOUT && delay == 1);
    struct event_flags e;
    evf_init(&e, 1);
    assert(evf_wait(&e, 3, true, true, NULL, 2) == -ETIMEDOUT);
    assert(evf_wait(&e, 3, false, true, NULL, 2) == 0 && !e.bits);
    struct semaphore sem;
    sem_init(&sem, 0);
    assert(sem_down_timeout(&sem, 3) == -ETIMEDOUT && delay == 3);
    cond_init(&cv);
    mutex_init(&m);
    mutex_lock(&m);
    wake = signal_cv;
    assert(cond_wait_timeout(&cv, &m, 10) == 0 && m.locked);
    mutex_unlock(&m);
    assert(!irq && !task.in_wq);
    puts("[PASS] guarded waits, timeout accounting, barrier withdrawal and condition reacquisition");
    return 0;
}
