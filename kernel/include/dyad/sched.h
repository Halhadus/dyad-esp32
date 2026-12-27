/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef DYAD_SCHED_H
#define DYAD_SCHED_H

#include <dyad/kernel.h>
#include <dyad/list.h>
#include <dyad/sync.h>

enum thread_state {
    TH_UNUSED = 0,
    TH_READY,
    TH_RUNNING,
    TH_SLEEPING,
    TH_BLOCKED,
    TH_ZOMBIE,
};

enum sched_policy {
    SCHED_RR = 0,       /* Round-robin time-sliced */
    SCHED_FIFO,         /* Real-time FIFO */
    SCHED_PRIO,         /* Fixed strict priority */
    SCHED_FAIR,         /* Weighted fair (vruntime) */
    SCHED_EEVDF,        /* Earliest Eligible Virtual Deadline First */
    SCHED_EDF,          /* Earliest Deadline First */
    SCHED_RM,           /* Rate Monotonic periodic RT */
    SCHED_SPORADIC,     /* Sporadic RT with budget replenishment */
    SCHED_BATCH,        /* Background batch throughput */
    SCHED_IDLE,         /* Run only when core is otherwise idle */
    SCHED_POLICY_COUNT
};

struct proc;

#define STACK_CANARY 0xdeadc0deu

struct coproc_ctx {
    uint8_t pie[192] __aligned(16);
    uint32_t fpu[18];
};

uint32_t arch_cpenable_get(void);
void arch_cpenable_set(uint32_t mask);
void arch_cp0_save(void *buf);
void arch_cp0_restore(const void *buf);
void arch_cp3_save(void *buf);
void arch_cp3_restore(const void *buf);

struct thread {
    int tid;
    char name[24];
    struct proc *proc;
    enum thread_state state;
    enum sched_policy policy;
    uint8_t prio;
    uint8_t base_prio;
    uint8_t core;
    uint8_t flags;
    uint8_t coproc_mask;
    uint8_t slice;
    uint8_t pi_count;
    uint8_t last_core;
    int16_t lag_ms;             /* EEVDF persistent lag (ms), clamped to int16_t */
    uint32_t cpumask;
    uint32_t weight;            /* FAIR/EEVDF weight (default 100) */
    uint64_t vruntime;          /* virtual runtime (us) */
    uint64_t vdeadline;         /* EEVDF virtual deadline */
    uint64_t deadline_us;       /* EDF absolute deadline */
    uint32_t period_us;         /* RM/Sporadic period */
    uint32_t budget_us;         /* RT/Sporadic remaining budget */
    uint32_t budget_max_us;     /* RT/Sporadic refill budget */
    uint16_t gang_id;           /* 0 = independent, >0 gang group */
    uint16_t aging_ticks;
    uint32_t switches;
    uint32_t migrations;
    uint64_t wake_ts_us;
    uint32_t max_latency_us;
    void *sp;
    void *stack_base;
    size_t stack_size;
    void *coproc;
    void (*entry)(void *);
    void *arg;
    void *retval;
    ktime_t wake_time_us;
    uint64_t runtime_us;
    struct list_head rq_node;
    struct list_head wq_node;
    struct list_head proc_node;
    struct wait_queue join_wq;
    void *futex_addr;
    void *waiting_on_owner;     /* deadlock detector wait-for edge */
    int wait_status;
    bool in_wq;
    bool stack_owned;
    bool cooperative;
    bool interruptible;
};

struct dyad_thread_stat {
    int tid;
    char name[24];
    uint8_t state;
    uint8_t prio;
    uint8_t base_prio;
    uint8_t pi_count;
    uint8_t core;
    uint8_t flags;
    uint8_t policy;
    uint8_t _pad;
    uint32_t stack_size;
    uint32_t stack_hwm;
    uint32_t runtime_us;
};

struct sched_metrics {
    uint64_t ctx_switches[CONFIG_MAX_CORES];
    uint64_t steals[CONFIG_MAX_CORES];
    uint64_t migrations;
    uint32_t max_lat_us;
    uint32_t load_avg_x100[3];  /* 1m, 5m, 15m */
    uint32_t isolated_mask;
    uint32_t parked_mask;
    uint8_t  psi_cpu_pct;
};

#define TH_F_KERNEL    BIT(0)
#define TH_F_DETACHED  BIT(1)
#define TH_F_IDLE      BIT(2)
#define TH_F_PINNED    BIT(3)
#define TH_F_FROZEN    BIT(4)
#define TH_F_DL_MISSED BIT(5)

void sched_init(void);
void sched_start(void) __noreturn;
void sched_start_ap(void) __noreturn;
void sched_tick(void);
void sched_resched(void);
void sched_yield(void);
void sched_sleep_us(ktime_t us);
void sched_prepare_block(ktime_t timeout_us);
void sched_prepare_interruptible(ktime_t timeout_us);
void sched_block_current(ktime_t timeout_us);
void sched_unblock(struct thread *t, int status);
void sched_preempt_disable(void);
void sched_preempt_enable(void);
bool sched_should_preempt(void);
bool sched_preemptible(void);
void sched_lazy_coproc_trap(int cp);
void sched_boost_prio(struct thread *t, uint8_t prio);
void sched_raise_prio(struct thread *t, uint8_t prio);
void sched_restore_prio(struct thread *t);
struct thread *current_thread(void);
struct thread *kthread_create(const char *name, void (*entry)(void *), void *arg,
                              size_t stack_size, uint8_t prio, uint32_t cpumask);
struct thread *thread_create_user(struct proc *p, const char *name, void (*entry)(void *),
                                  void *arg, const struct dyad_thread_attr *attr);
void thread_exit(void *retval) __noreturn;
int  thread_join(int tid, void **retval);
int thread_join_user(struct proc *owner, int tid, void **retval);
bool sched_request_proc_exit(struct proc *p, int code);
bool sched_proc_quiesced(const struct proc *p);
struct thread *thread_find(int tid);
int  thread_set_affinity(int tid, uint32_t cpumask);
int  thread_set_prio(int tid, int prio);
int  thread_set_policy(int tid, enum sched_policy pol, uint32_t weight,
                       uint32_t period_us, uint32_t budget_us, uint64_t deadline_us);
int  thread_set_gang(int tid, uint16_t gang_id);
int  sched_set_isolated_cores(uint32_t mask);
uint32_t sched_get_isolated_cores(void);
bool sched_core_can_park(int core);
int  sched_wait_frozen_safe(uint32_t timeout_us);
uint32_t sched_deadline_miss_count(void);
uint32_t sched_gang_ipi_count(void);
bool sched_admit_rt(uint32_t period_us, uint32_t budget_us);
void sched_thermal_pressure(uint8_t pct);
void sched_balance_tick(void);
uint8_t sched_cpu_load(int core);
int  sched_thread_list(struct dyad_thread_stat *out, int max);
void sched_get_metrics(struct sched_metrics *out);
int  sched_format_stats(char *buf, size_t n);
const char *sched_policy_name(enum sched_policy p);
ktime_t sched_next_wake_us(void);

void arch_ctx_init(struct thread *t, void (*trampoline)(void));
void arch_ctx_switch(void **old_sp, void *new_sp, spinlock_t *handoff, void *trap_top);
void arch_dbg_set_sp_bounds(int core, uintptr_t min_addr, uintptr_t max_addr);
void arch_dbg_clear_sp_bounds(int core);

int kobj_init(void);
int kobj_create(int type, int flags, uint32_t init);
int kobj_destroy(int handle);
void kobj_destroy_owner(int owner);
int kobj_wait(int handle, int64_t timeout_us);
int kobj_signal(int handle, uint32_t arg);

int futex_op(int *uaddr, int op, int val, const struct dyad_timespec *ts);

#endif
