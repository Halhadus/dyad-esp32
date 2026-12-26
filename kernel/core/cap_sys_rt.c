/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <dyad/kernel.h>
#include <dyad/cap_sys_rt.h>

/* ---- §36 Resource Broker Extended ---- */
int rb_lease_renew(struct dyad_rb_lease *l, uint64_t now_us, uint64_t ttl_us)
{
    if (!l || !l->active) return -ENOENT;
    l->expire_us = now_us + ttl_us;
    return 0;
}

int rb_lease_check_conflict(const struct dyad_rb_lease *a, const struct dyad_rb_lease *b)
{
    if (!a || !b || !a->active || !b->active) return 0;
    return (a->res_class == b->res_class && a->unit_id == b->unit_id) ? -EBUSY : 0;
}

int rb_lease_transfer(struct dyad_rb_lease *l, int new_pid)
{
    if (!l || !l->active || new_pid < 0) return -EINVAL;
    l->owner_pid = new_pid;
    return 0;
}

uint32_t rb_predict_avail(uint32_t total, uint32_t used, uint32_t expiring_soon)
{
    uint32_t free_now = total > used ? (total - used) : 0u;
    uint32_t pred = free_now + expiring_soon;
    return pred > total ? total : pred;
}

/* ---- §37 RT Pipeline ---- */
int rt_pipe_jitter_update(uint32_t *min_us, uint32_t *max_us, uint32_t *jit_us, uint32_t sample_us)
{
    if (!min_us || !max_us || !jit_us) return -EINVAL;
    if (sample_us < *min_us) *min_us = sample_us;
    if (sample_us > *max_us) *max_us = sample_us;
    *jit_us = (*max_us >= *min_us) ? (*max_us - *min_us) : 0u;
    return 0;
}

int rt_pipe_crit_path_us(const uint32_t *stage_us, uint32_t count)
{
    if (!stage_us || count == 0u) return 0;
    uint32_t sum = 0u;
    for (uint32_t i = 0; i < count; i++) sum += stage_us[i];
    return (int)sum;
}

/* ---- §38 Hard-RT Analysis ---- */
int rta_fixed_prio_check(const struct dyad_rta_task *tasks, uint32_t count, uint32_t idx, uint32_t *resp_us_out)
{
    if (!tasks || idx >= count || !tasks[idx].period_us) return -EINVAL;
    uint32_t r = tasks[idx].wcet_us;
    for (int iter = 0; iter < 32; iter++) {
        uint32_t next = tasks[idx].wcet_us;
        for (uint32_t j = 0; j < count; j++) {
            if (j == idx || tasks[j].prio <= tasks[idx].prio || !tasks[j].period_us) continue;
            uint32_t jobs = (r + tasks[j].period_us - 1u) / tasks[j].period_us;
            next += jobs * tasks[j].wcet_us;
        }
        if (next > tasks[idx].deadline_us) {
            if (resp_us_out) *resp_us_out = next;
            return -EBUSY;
        }
        if (next == r) {
            if (resp_us_out) *resp_us_out = r;
            return 0;
        }
        r = next;
    }
    return -ETIMEDOUT;
}

int rta_edf_check(const struct dyad_rta_task *tasks, uint32_t count, uint32_t irq_x1000, uint32_t mem_x1000)
{
    if (!tasks || count == 0u) return -EINVAL;
    uint64_t u = irq_x1000 + mem_x1000;
    for (uint32_t i = 0; i < count; i++) {
        if (!tasks[i].period_us) return -EINVAL;
        u += ((uint64_t)tasks[i].wcet_us * 1000ull) / tasks[i].period_us;
    }
    return (u <= 1000ull) ? 0 : -EBUSY;
}

/* ---- §40 Userspace Driver ---- */
int udrv_register(struct dyad_udrv_desc *d, uint16_t hw_id, uint16_t irq_src, int pid)
{
    if (!d) return -EINVAL;
    uint32_t ng = d->gen + 1u;
    if (!ng) ng = 1u;
    memset(d, 0, sizeof(*d));
    d->gen = ng; d->hw_id = hw_id; d->irq_src = irq_src; d->owner_pid = pid; d->registered = 1u;
    return 0;
}

int udrv_irq_deliver(struct dyad_udrv_desc *d)
{
    if (!d || !d->registered) return -ENOENT;
    d->irq_pending = 1u;
    return 0;
}

int udrv_irq_ack(struct dyad_udrv_desc *d)
{
    if (!d || !d->registered) return -ENOENT;
    d->irq_pending = 0u;
    return 0;
}

int udrv_unregister(struct dyad_udrv_desc *d)
{
    if (!d || !d->registered) return -ENOENT;
    uint32_t g = d->gen;
    memset(d, 0, sizeof(*d));
    d->gen = g;
    return 0;
}

/* ---- §44 Generic Execution Models ---- */
int exec_sess_init(struct dyad_exec_sess *s, enum dyad_exec_model m, uint32_t target_cycles)
{
    if (!s || m > EXEC_BUNDLE) return -EINVAL;
    memset(s, 0, sizeof(*s));
    s->model = (uint8_t)m;
    s->target_cycles = target_cycles;
    s->active = 1u;
    return 0;
}

int exec_sess_step(struct dyad_exec_sess *s)
{
    if (!s || !s->active) return -ENOENT;
    s->cycles++;
    if (s->target_cycles && s->cycles >= s->target_cycles) {
        s->active = 0u;
        return 1; /* complete */
    }
    return 0;
}
