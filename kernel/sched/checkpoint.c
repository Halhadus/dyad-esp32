/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <dyad/kernel.h>
#include <dyad/mm.h>
#include <dyad/proc.h>
#include <dyad/sched.h>
#include <dyad/vfs.h>

#define CKPT_MAGIC 0x434b5033u /* "CKP3" */
#define CKPT_MAX_FDS 4u

struct ckpt_fd_rec {
    char     path[32];
    int32_t  flags;
    uint32_t pos;
};

struct ckpt_hdr {
    uint32_t magic;
    uint32_t pid;
    uint32_t data_len;
    uint32_t crc32;
    uint8_t  digest[32];
    int32_t  rgroup_id;
    uint32_t cpumask;
    uint32_t mem_used;
    uint32_t period_us;
    uint32_t budget_max_us;
    uint64_t deadline_us;
    uint16_t gang_id;
    uint16_t open_fd_count;
    uint8_t  prio;
    uint8_t  policy;
    uint16_t region_count;
    char     cwd[64];
    struct ckpt_fd_rec fds[CKPT_MAX_FDS];
};

int proc_checkpoint_save(int pid, void *buf, size_t cap)
{
    struct proc *p = proc_find(pid);
    if (!p) return -ESRCH;
    if (!buf) {
        uint32_t irq = spin_lock_irqsave(&p->lock);
        size_t existing = p->checkpoint_size;
        spin_unlock_irqrestore(&p->lock, irq);
        if (existing) return (int)existing;
        void *initial = kmalloc(64, MEM_KERNEL | MEM_ZERO);
        if (!initial) return -ENOMEM;
        irq = spin_lock_irqsave(&p->lock);
        if (!p->checkpoint) {
            p->checkpoint = initial;
            p->checkpoint_size = 64;
            initial = NULL;
        }
        existing = p->checkpoint_size;
        spin_unlock_irqrestore(&p->lock, irq);
        kfree(initial);
        return (int)existing;
    }
    uint32_t irq = spin_lock_irqsave(&p->lock);
    size_t state_len = p->checkpoint_size;
    if (cap < sizeof(struct ckpt_hdr) || state_len > cap - sizeof(struct ckpt_hdr)) {
        spin_unlock_irqrestore(&p->lock, irq);
        return -ENOBUFS;
    }
    struct ckpt_hdr h;
    memset(&h, 0, sizeof(h));
    h.magic = CKPT_MAGIC;
    h.pid = (uint32_t)p->pid;
    h.data_len = (uint32_t)state_len;
    h.rgroup_id = p->rgroup_id;
    h.mem_used = p->mem_used;
    uint16_t nmaps = 0;
    for (unsigned i = 0; i < PROC_MAPS; i++)
        if (p->maps[i].base) nmaps++;
    h.region_count = nmaps;
    if (strlen(p->cwd) < sizeof(h.cwd)) strlcpy(h.cwd, p->cwd, sizeof(h.cwd));
    struct thread *th = thread_find(p->main_tid);
    if (th) {
        h.cpumask = th->cpumask;
        h.prio = th->prio;
        h.policy = (uint8_t)th->policy;
        h.period_us = th->period_us;
        h.budget_max_us = th->budget_max_us;
        h.deadline_us = th->deadline_us;
        h.gang_id = th->gang_id;
    }
    uint16_t nfds = 0;
    for (int i = 0; i < CONFIG_MAX_FDS && nfds < CKPT_MAX_FDS; i++) {
        if (p->fds[i] && p->fds[i]->path[0] && strlen(p->fds[i]->path) < sizeof(h.fds[0].path)) {
            strlcpy(h.fds[nfds].path, p->fds[i]->path, sizeof(h.fds[nfds].path));
            h.fds[nfds].flags = p->fds[i]->flags;
            h.fds[nfds].pos = (uint32_t)p->fds[i]->pos;
            nfds++;
        }
    }
    h.open_fd_count = nfds;
    memcpy(h.digest, p->exec_digest, 32);
    if (state_len && p->checkpoint) {
        h.crc32 = crc32_ieee(0, p->checkpoint, state_len);
        memcpy((uint8_t *)buf + sizeof(h), p->checkpoint, state_len);
    }
    memcpy(buf, &h, sizeof(h));
    spin_unlock_irqrestore(&p->lock, irq);
    return (int)(sizeof(h) + state_len);
}

int proc_checkpoint_restore(int pid, const void *buf, size_t size)
{
    if (!buf || size < sizeof(struct ckpt_hdr)) return -EINVAL;
    struct proc *p = proc_find(pid);
    if (!p) return -ESRCH;
    struct ckpt_hdr h;
    memcpy(&h, buf, sizeof(h));
    if (h.magic != CKPT_MAGIC || h.data_len > DYAD_CHECKPOINT_MAX ||
        h.open_fd_count > CKPT_MAX_FDS ||
        size < sizeof(h) + h.data_len) return -EINVAL;
    const uint8_t *payload = (const uint8_t *)buf + sizeof(h);
    void *replacement = NULL;
    if (h.data_len) {
        replacement = kmalloc(h.data_len, MEM_KERNEL);
        if (!replacement) return -ENOMEM;
        memcpy(replacement, payload, h.data_len);
        if (crc32_ieee(0, replacement, h.data_len) != h.crc32) {
            kfree(replacement);
            return -EBADMSG;
        }
    }
    uint32_t irq = spin_lock_irqsave(&p->lock);
    void *previous = p->checkpoint;
    p->checkpoint = replacement;
    p->checkpoint_size = h.data_len;
    h.cwd[sizeof(h.cwd) - 1u] = '\0';
    if (h.cwd[0]) strlcpy(p->cwd, h.cwd, sizeof(p->cwd));
    spin_unlock_irqrestore(&p->lock, irq);
    kfree(previous);
    if (p->main_tid > 0) {
        if (h.cpumask) (void)thread_set_affinity(p->main_tid, h.cpumask);
        if (h.prio) (void)thread_set_prio(p->main_tid, h.prio);
        if (h.policy < SCHED_POLICY_COUNT)
            (void)thread_set_policy(p->main_tid, (enum sched_policy)h.policy, 100u,
                                    h.period_us, h.budget_max_us, h.deadline_us);
        if (h.gang_id) (void)thread_set_gang(p->main_tid, h.gang_id);
    }
    return (int)h.data_len;
}

int proc_checkpoint_save_file(int pid, const char *path)
{
    if (!path) return -EINVAL;
    struct proc *p = proc_find(pid);
    if (!p) return -ESRCH;
    size_t need = sizeof(struct ckpt_hdr) + DYAD_CHECKPOINT_MAX;
    void *tmp = kmalloc(need, MEM_KERNEL);
    if (!tmp) return -ENOMEM;
    int n = proc_checkpoint_save(pid, tmp, need);
    if (n < 0) { kfree(tmp); return n; }
    int fd = vfs_open(path, DYAD_O_WRONLY | DYAD_O_CREAT | DYAD_O_TRUNC, 0);
    if (fd < 0) { kfree(tmp); return fd; }
    size_t written = 0;
    int rc = 0;
    while (written < (size_t)n) {
        ssize_t w = vfs_write(fd, (uint8_t *)tmp + written, (size_t)n - written);
        if (w <= 0) {
            rc = w ? (int)w : -EIO;
            break;
        }
        written += (size_t)w;
    }
    int close_rc = vfs_close(fd);
    kfree(tmp);
    return rc < 0 ? rc : close_rc < 0 ? close_rc : n;
}

int proc_checkpoint_restore_file(int pid, const char *path)
{
    if (!path) return -EINVAL;
    int fd = vfs_open(path, DYAD_O_RDONLY, 0);
    if (fd < 0) return fd;
    size_t cap = sizeof(struct ckpt_hdr) + DYAD_CHECKPOINT_MAX;
    void *tmp = kmalloc(cap, MEM_KERNEL);
    if (!tmp) { vfs_close(fd); return -ENOMEM; }
    size_t received = 0;
    int rc = 0;
    while (received < cap) {
        ssize_t r = vfs_read(fd, (uint8_t *)tmp + received, cap - received);
        if (r <= 0) {
            rc = (int)r;
            break;
        }
        received += (size_t)r;
    }
    int close_rc = vfs_close(fd);
    if (rc == 0)
        rc = close_rc < 0 ? close_rc : proc_checkpoint_restore(pid, tmp, received);
    kfree(tmp);
    return rc;
}
