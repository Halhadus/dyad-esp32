/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <dyad/kernel.h>
#include <dyad/time.h>
#include <dyad/sync.h>
#include <dyad/irq.h>
#include <dyad/sched.h>
#include <dyad/proc.h>
#include <dyad/mm.h>
#include <uapi/dyad/syscall_nr.h>
#include "regs.h"

IRAM_ATTR int cpu_id(void)
{
    uint32_t prid;
    __asm__ volatile("rsr.prid %0" : "=r"(prid));
    return (prid & 0x2000u) ? 1 : 0;
}

IRAM_ATTR uint32_t arch_irq_save(void)
{
    uint32_t ps;
    __asm__ volatile("rsil %0, 15" : "=r"(ps) :: "memory");
    return ps;
}

IRAM_ATTR void arch_irq_restore(uint32_t flags)
{
    __asm__ volatile("wsr.ps %0; rsync" :: "r"(flags) : "memory");
}

IRAM_ATTR void arch_cpu_relax(void)
{
    __asm__ volatile("nop");
}

IRAM_ATTR uint32_t arch_cas32(volatile uint32_t *ptr, uint32_t expected, uint32_t desired)
{
    uint32_t ret = desired;
    __asm__ volatile(
        "memw\n"
        "wsr.scompare1 %2\n"
        "s32c1i %0, %1, 0\n"
        "memw\n"
        : "+r"(ret)
        : "r"(ptr), "r"(expected)
        : "memory");
    return ret;
}

uint32_t arch_xchg32(volatile uint32_t *ptr, uint32_t val)
{
    uint32_t cur = *ptr, old;
    while ((old = arch_cas32(ptr, cur, val)) != cur) {
        cur = old;
        arch_cpu_relax();
    }
    return old;
}

void arch_ctx_init(struct thread *t, void (*trampoline)(void))
{
    uint8_t *top = (uint8_t *)t->stack_base + t->stack_size;
    top = (uint8_t *)ALIGN_DOWN((uintptr_t)top, 16);
    uint32_t *frame = (uint32_t *)(top - 112);
    memset(frame, 0, 48);
    frame[4] = (uint32_t)(uintptr_t)trampoline;
    frame[5] = 1;
    frame[9] = (uint32_t)(uintptr_t)top;
    t->sp = frame;
}

extern void ets_set_appcpu_boot_addr(uint32_t addr);
extern void _ap_start(void);
uint32_t _ap_stack_top = 0;
static volatile bool ap_online = false;

void smp_boot_ap(void *stack_top)
{
    _ap_stack_top = (uint32_t)(uintptr_t)stack_top;
    memw();
    ets_set_appcpu_boot_addr((uint32_t)(uintptr_t)_ap_start);
    REG_SET_BIT(SYSTEM_CORE_1_CONTROL_0_REG, BIT(1));
    REG_CLR_BIT(SYSTEM_CORE_1_CONTROL_0_REG, BIT(0));
    REG_SET_BIT(SYSTEM_CORE_1_CONTROL_0_REG, BIT(2));
    for (volatile unsigned d = 0; d < 200u; d++) arch_cpu_relax();
    REG_CLR_BIT(SYSTEM_CORE_1_CONTROL_0_REG, BIT(2));

    for (int i = 0; i < 1000000 && !ap_online; i++) {
        arch_cpu_relax();
    }
    if (ap_online)
        klog_info("smp", "CPU1 online");
    else
        klog_warn("smp", "CPU1 bring-up timeout");
}

void smp_mark_ap_online(void)
{
    memw();
    ap_online = true;
}

static volatile bool ap_park_req = false;
static volatile bool ap_parked = false;
static volatile uint32_t ap_park_gen = 0;
static volatile uint32_t ap_park_ack = 0;
static volatile uint32_t ap_reset_park = 0;
static volatile uint32_t ap_reset_ack = 0;
static volatile uint32_t ap_reclock_req_seq = 0;
static volatile uint32_t ap_reclock_ack_seq = 0;
static uint32_t ap_park_depth = 0;

extern void time_reprogram_tick(void);
extern bool panic_active(void);
IRAM_ATTR void smp_send_ipi(int target_core);

static IRAM_ATTR void ipi_clear(void *arg)
{
    REG_WRITE((uintptr_t)arg, 0);
    if (panic_active()) {
        arch_irq_save();
        for (;;) { __asm__ volatile("waiti 15"); }
    }
    if (cpu_id() == 1) {
        uint32_t seq = ap_reclock_req_seq;
        if (seq != ap_reclock_ack_seq) {
            time_reprogram_tick();
            ap_reclock_ack_seq = seq;
            memw();
        }
        uint32_t pgen = ap_park_gen;
        if (ap_park_req) {
            uint32_t f = arch_irq_save();
            if (ap_park_req && ap_park_gen == pgen) {
                ktime_t start = ktime_get_us();
                ap_parked = true;
                memw();
                ap_park_ack = pgen;
                memw();
                while (ap_park_req && ap_park_gen == pgen) {
                    if (ap_reset_park) {
                        ap_reset_ack = 1;
                        memw();
                        for (;;) __asm__ volatile("waiti 15");
                    }
                    arch_cpu_relax();
                }
                ap_parked = false;
                __asm__ volatile("memw; isync" ::: "memory");
                irq_account_cpu1_park(ktime_get_us() - start);
            }
            arch_irq_restore(f);
        }
    }
}

void smp_request_ap_reclock(void)
{
    if (!ap_online) return;
    ap_reclock_req_seq++;
    memw();
    smp_send_ipi(1);
}

IRAM_ATTR int smp_park_ap(void)
{
    if (!ap_online || cpu_id() != 0) return -EPERM;
    uint32_t f = arch_irq_save();
    if (ap_park_depth++) { arch_irq_restore(f); return 0; }
    uint32_t gen = ap_park_gen + 1u;
    ap_park_gen = gen;
    ap_park_req = true;
    memw();
    smp_send_ipi(1);
    for (unsigned i = 0; i < 400000u && (!ap_parked || ap_park_ack != gen); i++)
        arch_cpu_relax();
    if (!ap_parked || ap_park_ack != gen) {
        /* Advance generation so any delayed AP IPI entry exits without parking. */
        ap_park_req = false;
        ap_park_gen++;
        ap_park_depth = 0;
        memw();
        arch_irq_restore(f);
        return -EBUSY;
    }
    arch_irq_restore(f);
    return 0;
}

IRAM_ATTR void smp_unpark_ap(void)
{
    uint32_t f = arch_irq_save();
    if (!ap_park_depth) { arch_irq_restore(f); return; }
    if (--ap_park_depth) { arch_irq_restore(f); return; }
    ap_park_req = false;
    ap_park_gen++;
    memw();
    for (unsigned i = 0; i < 400000u && ap_parked; i++)
        arch_cpu_relax();
    arch_irq_restore(f);
}

bool smp_ap_parked(void) { return ap_parked; }

IRAM_ATTR void smp_stop_parked_ap(void)
{
    if (!ap_parked) return;
    ap_reset_park = 1;
    memw();
    for (unsigned i = 0; i < 400000u && !ap_reset_ack; i++) arch_cpu_relax();
}

extern void arch_coproc_enable(void);

void smp_init_local(void)
{
    int cpu = cpu_id();
    arch_coproc_enable();
    uintptr_t reg = cpu ? SYSTEM_CPU_INTR_FROM_CPU_1_REG : SYSTEM_CPU_INTR_FROM_CPU_0_REG;
    REG_WRITE(reg, 0);
    irq_attach_ex(cpu, cpu ? ETS_FROM_CPU_1_SOURCE : ETS_FROM_CPU_0_SOURCE,
                  CPU_INT_SW_IPI, "smp_ipi", ipi_clear, NULL, (void *)reg);
}

IRAM_ATTR unsigned smp_online_count(void) { return ap_online ? 2u : 1u; }

IRAM_ATTR void smp_send_ipi(int target_core)
{
    if (target_core == 1 && !ap_online) return;
    REG_WRITE(target_core ? SYSTEM_CPU_INTR_FROM_CPU_1_REG : SYSTEM_CPU_INTR_FROM_CPU_0_REG, 1);
}

extern void time_core_tick(void);
bool proc_fixed_stacks_reserved = true;
volatile bool psram_exec_probe_active;
extern void psram_probe_fail(void);

void trap_handler_c(uint32_t *frame, uint32_t cause, uint32_t vaddr)
{
    if (psram_exec_probe_active && frame[16] - PSRAM_IADDR_BASE < 32u &&
        (cause == 0u || cause == 2u || cause == 12u || cause == 14u || cause == 16u || cause == 17u || cause == 20u)) {
        frame[16] = (uintptr_t)psram_probe_fail;
        return;
    }
    struct thread *thread = current_thread();
    struct proc *p = thread ? thread->proc : NULL;
    if (p && p->protected && (frame[17] & BIT(5))) {
        bool cause_ok = cause == 1 || cause == 4 || cause == 32 || cause == 35;
        uintptr_t base = (uintptr_t)p->image_base;
        if (!arch_world_trap() || arch_world_fault() ||
            frame[1] - (uintptr_t)p->user_stack > proc_user_stack_size(p) || !cause_ok)
            proc_exit(p, -EFAULT);
        if (!p->world_started) {
            /* Only kernel-written instructions execute before WCL confirms World 1. */
            if (frame[16] != base + PROC_WORLD1_PROBE_OFFSET) proc_exit(p, -EFAULT);
            if (cause == 1) {
                p->world_started = true;
                frame[16] = (uintptr_t)p->entry;
                klog_info("pms", "World 1 transition verified for pid=%d", p->pid);
                return;
            }
            if (cause != 4) proc_exit(p, -EFAULT);
        } else if (frame[16] - (base + PROC_WORLD1_VECTOR_SIZE) >= proc_iram_size(p) - PROC_WORLD1_VECTOR_SIZE) {
            /* A pending IRQ may arrive before the generated resume jump executes. */
            if (cause != 4 || !p->world_resume_valid || frame[16] != base + PROC_WORLD1_RESUME_OFFSET)
                proc_exit(p, -EFAULT);
        }
    }
    if (cause == 4) {
        uint32_t pending, enabled;
        __asm__ volatile("rsr.interrupt %0; rsr.intenable %1" : "=r"(pending), "=r"(enabled));
        pending &= enabled & S3_LEVEL1_MASK;
        bool tick = (pending & BIT(CPU_INT_TICK)) != 0;
        bool ipi = (pending & BIT(CPU_INT_SW_IPI)) != 0;
        for (int i = 0; i < 32; i++) {
            if (!(pending & BIT(i))) continue;
            if (i == CPU_INT_TICK) time_core_tick();
            else irq_dispatch(i);
        }
        struct thread *t = current_thread();
        uintptr_t eb = (t && t->proc) ? (uintptr_t)proc_exec_base(t->proc) : 0u;
        size_t es = (t && t->proc) ? proc_iram_size(t->proc) : 0u;
        if (eb && frame[16] - eb < es)
            proc_check_exit(t->proc);
        if ((tick || ipi) && t && (sched_should_preempt() ||
            (tick && sched_preemptible() && eb && frame[16] - eb < es)))
            sched_resched();
        return;
    }
    if (cause == 1) {
        proc_check_exit(p);
        if (frame[16] <= UINT32_MAX - 3u) frame[16] += 3u;
        frame[2] = syscall_dispatch(frame[2], frame[6], frame[3], frame[4], frame[5], frame[8], frame[9]);
        proc_check_exit(p);
        return;
    }
    if (cause == 32 || cause == 35) {
        sched_lazy_coproc_trap(cause == 35 ? 3 : 0);
        return;
    }
    crash_record_trap(frame[16], cause, vaddr, frame[17], frame[1]);
    panic("CPU%d exception cause=%lu epc=0x%08lx vaddr=0x%08lx",
          cpu_id(), (unsigned long)cause, (unsigned long)frame[16], (unsigned long)vaddr);
}

void debug_trap_c(uint32_t epc6, uint32_t dbgcause)
{
    crash_record_trap(epc6, dbgcause, 0, 0, 0);
    panic("CPU%d debug exception cause=0x%lx epc6=0x%08lx",
          cpu_id(), (unsigned long)dbgcause, (unsigned long)epc6);
}

void double_trap_c(uint32_t depc, uint32_t cause)
{
    crash_record_trap(depc, cause, 0, 0, 0);
    panic("CPU%d double exception cause=%lu depc=0x%08lx", cpu_id(), (unsigned long)cause, (unsigned long)depc);
}
