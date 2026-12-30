// SPDX-License-Identifier: GPL-3.0-or-later
/* Real scheduler decisions with one simulated register per CP and core.
   Run via ./dyad test. This test does not execute Xtensa instructions. */
#include <stdio.h>
#include <assert.h>
#define sched_yield dyad_test_yield
#include "../kernel/sched/sched.c"
#include <dyad/irq.h>

static int cpu;
static uint32_t enable[2], regval[2][2];
static struct coproc_ctx buffers[2];
bool proc_suspend_active;
uint8_t this_node(void) { return 0; }
int cpu_id(void) { return cpu; }
ktime_t ktime_get_us(void) { return 1; }
unsigned smp_online_count(void) { return 2; }
uint32_t arch_irq_save(void) { return 0; }
void arch_irq_restore(uint32_t f) { (void)f; }
void arch_cpu_relax(void) { __builtin_trap(); }
uint32_t arch_xchg32(volatile uint32_t *p, uint32_t v) { uint32_t o=*p; *p=v; return o; }
void smp_send_ipi(int target) { (void)target; }
void panic(const char *fmt, ...) { (void)fmt; __builtin_trap(); }
void proc_exit(struct proc *p, int code) { (void)p; (void)code; __builtin_trap(); }
void *kmemalign(size_t a, size_t n, uint32_t f) {
    (void)a; (void)n; (void)f; __builtin_trap(); // Context buffers are preallocated.
}
uint32_t arch_cpenable_get(void) { return enable[cpu]; }
void arch_cpenable_set(uint32_t m) { enable[cpu]=m; }
static void save(void *p, int idx) {
    assert(enable[cpu] & BIT(idx ? 3 : 0));
    memcpy(p, &regval[cpu][idx], 4);
}
static void restore(const void *p, int idx) {
    assert(enable[cpu] & BIT(idx ? 3 : 0));
    memcpy(&regval[cpu][idx], p, 4);
}
void arch_cp0_save(void *p) { save(p,0); }
void arch_cp3_save(void *p) { save(p,1); }
void arch_cp0_restore(const void *p) { restore(p,0); }
void arch_cp3_restore(const void *p) { restore(p,1); }
uint32_t rgroup_cpuset(int id) { (void)id; return 0xfu; }
bool rgroup_cpu_throttled(int id) { (void)id; return false; }
bool rgroup_cpu_quota_strict(int id) { (void)id; return false; }
void rgroup_record_stall(int id, enum rgroup_ctrl ctrl, uint32_t us) { (void)id; (void)ctrl; (void)us; }
void rgroup_charge_cpu(int id, uint32_t us) { (void)id; (void)us; }
void rcu_quiescent_state(int cpu) { (void)cpu; }

static void reset_model(void) {
    memset(threads,0,sizeof threads);
    memset(coproc_owner,0,sizeof coproc_owner);
    memset(cur_thread,0,sizeof cur_thread);
    memset(regval,0,sizeof regval);
    memset(buffers,0,sizeof buffers);
    for (int i=0; i<2; ++i) {
        threads[i].tid=i+1;
        threads[i].prio=5;
        threads[i].cpumask=3;
        threads[i].coproc=&buffers[i];
        threads[i].state=TH_READY;
        enable[i]=9;
        need_resched[i]=false;
    }
}
static void select_thread(int c, struct thread *t) {
    cpu=c;
    if (cur_thread[c]) cur_thread[c]->state=TH_READY;
    cur_thread[c]=t;
    if(t) {
        assert(t->cpumask & BIT(c));
        t->state=TH_RUNNING;
        t->core=c;
    }
    coproc_update_on_switch(c,t);
}
static uint32_t *use_cp(int cp) {
    if (!(arch_cpenable_get() & BIT(cp))) sched_lazy_coproc_trap(cp);
    assert(arch_cpenable_get() & BIT(cp));
    return &regval[cpu][cp==3];
}
static int run_case(int cp, int migrate, int src) {
    int dst=1-src;
    reset_model();
    struct thread *a=&threads[0], *b=&threads[1];
    select_thread(src,a);
    *use_cp(cp)=0x12345678u;
    if (migrate) {
        int rc=thread_set_affinity(src ? a->tid : 0,BIT(dst));
        assert(rc==0 && a->cpumask==BIT(dst));
        // The next task on the old CPU does not touch the coprocessor.
        a->state=TH_READY;
        assert(pick_next(src)==b);
        select_thread(src,b);
        assert(pick_next(dst)==a);
        select_thread(dst,a);
    } else {
        select_thread(0,b);
        *use_cp(cp)=0x87654321u;
        select_thread(src,a);
    }
    uint32_t got=*use_cp(cp);
    printf("CP%d %s expected=0x12345678 actual=0x%08x %s\n",cp,
        migrate?(src?"CPU1->CPU0":"CPU0->CPU1"):"CPU0 A->B->A",got,got==0x12345678u?"PASS":"FAIL");
    return got!=0x12345678u;
}
static void test_mixed_transfer(void) {
    reset_model();
    struct thread *a=&threads[0], *b=&threads[1];
    select_thread(1,a);
    *use_cp(0)=11;
    *use_cp(3)=33;
    select_thread(1,b);
    if (CONFIG_LAZY_COPROC) assert(thread_set_affinity(a->tid,1)==-EBUSY);
    select_thread(1,a);
    assert(thread_set_affinity(a->tid,1)==0);
    select_thread(1,b);
    select_thread(0,a);
    assert(*use_cp(3)==33 && *use_cp(0)==11);
    assert((arch_cpenable_get() & 9u)==9u);
    puts("[PASS] mixed CP0/CP3 transfer and ownership");
}
static void test_suspend_and_stop(void)
{
    reset_model();
    struct proc app = { .pid = 1, .frozen = true };
    threads[0].proc = &app;
    assert(pick_next(0) == &threads[1]);
    app.exit_requested = true;
    assert(pick_next(0) == &threads[0]);
    proc_suspend_active = true;
    assert(pick_next(0) == &threads[1]);
    app.exit_requested = false;
    proc_suspend_active = false;
    threads[1].state = TH_UNUSED;
    assert(pick_next(0) == NULL);
    app.frozen = false;
    assert(pick_next(0) == &threads[0]);
    puts("[PASS] system suspend preserves a stopped process and defers exit scheduling");
}

int main(void) {
    assert(irq_line_routable(12) && irq_line_routable(13));
    assert(!irq_line_routable(6) && !irq_line_routable(10) && !irq_line_routable(19));
    assert(!irq_line_routable(-1) && !irq_line_routable(32));
    int failed=0;
    printf("CONFIG_LAZY_COPROC=%d\n",CONFIG_LAZY_COPROC);
    for(int cp=0;cp<=3;cp+=3) {
        failed+=run_case(cp,0,0);
        failed+=run_case(cp,1,0);
        failed+=run_case(cp,1,1);
    }
    threads[0].state = TH_BLOCKED;
    threads[0].wake_time_us = 8;
    assert(sched_next_wake_us() == 7);
    threads[0].wake_time_us = 1;
    assert(sched_next_wake_us() == 0);
    threads[0].wake_time_us = 0;
    assert(sched_next_wake_us() == 50000);
    test_mixed_transfer();
    test_suspend_and_stop();
    return failed!=0;
}
