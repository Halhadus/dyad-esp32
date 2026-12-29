/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <dyad/kernel.h>
#include <dyad/vfs.h>
#include <dyad/proc.h>
#include <dyad/mm.h>
#include <dyad/sched.h>
#include <dyad/time.h>
#ifndef HOST_TEST
#include <dyad/rgroup.h>
#endif

static struct vfs_mount mounts[CONFIG_MAX_MOUNTS];
static int nmounts = 0;
static spinlock_t vfs_mnt_lock = SPINLOCK_INIT;

struct flock_entry {
    struct vfs_file *file;
    int kind;
};
static struct flock_entry flocks[16];
static spinlock_t flock_lock = SPINLOCK_INIT;

static void flock_release(struct vfs_file *file)
{
    uint32_t fl = spin_lock_irqsave(&flock_lock);
    for (size_t i = 0; i < ARRAY_SIZE(flocks); i++)
        if (flocks[i].file == file) flocks[i].file = NULL;
    spin_unlock_irqrestore(&flock_lock, fl);
}

int vfs_init(void)
{
    memset(mounts, 0, sizeof(mounts));
    memset(flocks, 0, sizeof(flocks));
    nmounts = 0;
    spin_init(&vfs_mnt_lock);
    return 0;
}

int XIP_TEXT vfs_mount(const char *prefix, const struct vfs_ops *ops, void *priv)
{
    if (!prefix || prefix[0] != '/' || strlen(prefix) >= sizeof(mounts[0].prefix) || !ops)
        return -EINVAL;
    uint32_t f = spin_lock_irqsave(&vfs_mnt_lock);
    int slot = -1;
    for (int i = 0; i < CONFIG_MAX_MOUNTS; i++) {
        if (mounts[i].used && strcmp(mounts[i].prefix, prefix) == 0) {
            spin_unlock_irqrestore(&vfs_mnt_lock, f);
            return -EEXIST;
        }
        if (!mounts[i].used && slot < 0) slot = i;
    }
    if (slot < 0) {
        spin_unlock_irqrestore(&vfs_mnt_lock, f);
        return -ENOSPC;
    }
    struct vfs_mount *m = &mounts[slot];
    memset(m, 0, sizeof(*m));
    strlcpy(m->prefix, prefix, sizeof(m->prefix));
    m->ops = ops;
    m->priv = priv;
    m->id = (uint8_t)slot;
    m->used = true;
    if (slot >= nmounts) nmounts = slot + 1;
    spin_unlock_irqrestore(&vfs_mnt_lock, f);
    return 0;
}

int XIP_TEXT vfs_unmount(const char *prefix)
{
    if (!prefix || !prefix[0] || !strcmp(prefix, "/")) return -EINVAL;
    uint32_t f = spin_lock_irqsave(&vfs_mnt_lock);
    for (int i = 0; i < nmounts; i++) {
        if (mounts[i].used && strcmp(mounts[i].prefix, prefix) == 0) {
            if (mounts[i].active_ops) {
                spin_unlock_irqrestore(&vfs_mnt_lock, f);
                return -EBUSY;
            }
            mounts[i].used = false;
            mounts[i].prefix[0] = '\0';
            mounts[i].ops = NULL;
            mounts[i].priv = NULL;
            spin_unlock_irqrestore(&vfs_mnt_lock, f);
            return 0;
        }
    }
    spin_unlock_irqrestore(&vfs_mnt_lock, f);
    return -ENOENT;
}

int XIP_TEXT vfs_mounts_format(char *buf, size_t n)
{
    if (!buf || !n) return 0;
    int pos = 0;
    buf[0] = '\0';
    uint32_t f = spin_lock_irqsave(&vfs_mnt_lock);
    for (int i = 0; i < nmounts && (size_t)pos < n - 1u; i++) {
        if (!mounts[i].used) continue;
        size_t rem = n - (size_t)pos;
        int w = snprintf(buf + pos, rem, "%u %s\n", (unsigned)mounts[i].id, mounts[i].prefix);
        if (w > 0) pos += ((size_t)w >= rem) ? (int)(rem - 1u) : w;
    }
    spin_unlock_irqrestore(&vfs_mnt_lock, f);
    return pos;
}

static struct vfs_mount *find_mount(const char *path, const char **rel)
{
    struct vfs_mount *best = NULL;
    size_t best_len = 0;
    uint32_t f = spin_lock_irqsave(&vfs_mnt_lock);
    for (int i = 0; i < nmounts; i++) {
        if (!mounts[i].used) continue;
        size_t pl = strlen(mounts[i].prefix);
        if (strncmp(path, mounts[i].prefix, pl) == 0 && pl >= best_len) {
            if (pl == 1 || path[pl] == '/' || path[pl] == '\0') {
                best = &mounts[i];
                best_len = pl;
            }
        }
    }
    if (best) best->active_ops++;
    spin_unlock_irqrestore(&vfs_mnt_lock, f);
    if (best && rel) {
        const char *r = path + best_len;
        if (best_len > 1 && *r == '/') r++;
        if (best_len == 1 && *r == '\0') r = "/";
        *rel = r;
    }
    return best;
}

static void put_mount(struct vfs_mount *m)
{
    if (!m) return;
    uint32_t f = spin_lock_irqsave(&vfs_mnt_lock);
    m->active_ops--;
    spin_unlock_irqrestore(&vfs_mnt_lock, f);
}

int vfs_resolve_path(const char *in, char *out, size_t out_sz)
{
    if (!in || !in[0] || !out || out_sz < 2) return -EINVAL;
    char tmp[192];
    if (in[0] == '/') {
        if (strlcpy(tmp, in, sizeof(tmp)) >= sizeof(tmp)) return -ENAMETOOLONG;
    } else {
        struct proc *cp = proc_current();
        if (!cp) return -ESRCH;
        uint32_t irq = spin_lock_irqsave(&cp->lock);
        size_t n = strlcpy(tmp, cp->cwd, sizeof(tmp));
        spin_unlock_irqrestore(&cp->lock, irq);
        if (n >= sizeof(tmp) ||
            strlcat(tmp, "/", sizeof(tmp)) >= sizeof(tmp) ||
            strlcat(tmp, in, sizeof(tmp)) >= sizeof(tmp)) return -ENAMETOOLONG;
    }
    size_t used = 1;
    out[0] = '/'; out[1] = 0;
    const char *p = tmp;
    while (*p) {
        while (*p == '/') p++;
        const char *start = p;
        while (*p && *p != '/') p++;
        size_t n = (size_t)(p - start);
        if (!n || (n == 1 && start[0] == '.')) continue;
        if (n == 2 && start[0] == '.' && start[1] == '.') {
            while (used > 1 && out[used - 1] != '/') used--;
            if (used > 1) used--;
            out[used] = 0;
            continue;
        }
        if (n + (used > 1) >= out_sz - used) return -ENAMETOOLONG;
        if (used > 1) out[used++] = '/';
        memcpy(out + used, start, n); used += n; out[used] = 0;
    }
    return 0;
}

struct vfs_file *vfs_get_file(int fd)
{
    struct proc *p = proc_current();
    if (!p || fd < 0 || fd >= CONFIG_MAX_FDS) return NULL;
    uint32_t irq = spin_lock_irqsave(&p->lock);
    struct vfs_file *f = p->fds[fd];
    if (f) __sync_add_and_fetch(&f->refcnt, 1);
    spin_unlock_irqrestore(&p->lock, irq);
    return f;
}

int vfs_put_file(struct vfs_file *f)
{
    if (!f) return 0;
    int left = __sync_sub_and_fetch(&f->refcnt, 1);
    int r = 0;
    if (left <= 0) {
        if (f->path[0]) flock_release(f);
        if (f->ops && f->ops->close) r = f->ops->close(f);
        kfree(f);
    }
    return r;
}

static int find_free_fd_locked(struct proc *p, int start)
{
    STATIC_ASSERT(CONFIG_MAX_FDS <= 32, "FD reservation bitmap");
    for (int i = start; i < CONFIG_MAX_FDS; i++)
        if (!p->fds[i] && !(p->opening_fds & BIT(i))) return i;
    return -EMFILE;
}

static bool reserve_fds(struct proc *p, unsigned count)
{
#ifdef HOST_TEST
    (void)p;
    (void)count;
    return true;
#else
    return rgroup_reserve_fds(p->rgroup_id, count);
#endif
}

static int reserve_open_fd(struct proc *p)
{
    uint32_t irq = spin_lock_irqsave(&p->lock);
    int fd = find_free_fd_locked(p, 0);
    if (fd >= 0) {
        if (reserve_fds(p, 1)) p->opening_fds |= BIT(fd);
        else fd = -EMFILE;
    }
    spin_unlock_irqrestore(&p->lock, irq);
    return fd;
}

int vfs_open(const char *path, int flags, int mode)
{
    if ((flags & DYAD_O_ACCMODE) == DYAD_O_ACCMODE) return -EINVAL;
    struct proc *curp = proc_current();
    if (!curp) return -ESRCH;
    char abs[96];
    int resolve = vfs_resolve_path(path, abs, sizeof(abs));
    if (resolve < 0) return resolve;
#ifndef HOST_TEST
    {
        extern uint32_t sec_path_tag(const char *p);
        extern bool sec_mac_check(int pid, uint32_t obj_tag, uint8_t need);
        extern void sec_audit_log(int pid, uint32_t action, int result);
        uint8_t need = 0;
        int acc = flags & DYAD_O_ACCMODE;
        if (acc == DYAD_O_RDONLY || acc == DYAD_O_RDWR) need |= BIT(0);
        if (acc == DYAD_O_WRONLY || acc == DYAD_O_RDWR ||
            (flags & (DYAD_O_CREAT | DYAD_O_TRUNC))) need |= BIT(1);
        if (need && !sec_mac_check(curp ? curp->pid : 0, sec_path_tag(abs), need)) {
            sec_audit_log(curp ? curp->pid : 0, 0x4d414300u | need, -EACCES);
            return -EACCES;
        }
    }
#endif
    const char *rel = NULL;
    struct vfs_mount *m = find_mount(abs, &rel);
    if (!m || !m->ops->open) {
        put_mount(m);
        return -ENOENT;
    }
    struct vfs_file *f = kzalloc(sizeof(*f), MEM_KERNEL);
    if (!f) {
        put_mount(m);
        return -ENOMEM;
    }
    f->ops = m->ops;
    f->flags = flags;
    f->refcnt = 1;
    strlcpy(f->path, abs, sizeof(f->path));
    int fd = reserve_open_fd(curp);
    if (fd < 0) {
        put_mount(m);
        kfree(f);
        return fd;
    }
    int r = m->ops->open(m, f, rel, flags, mode);
    put_mount(m);
    uint32_t irq = spin_lock_irqsave(&curp->lock);
    if (r >= 0) curp->fds[fd] = f;
    curp->opening_fds &= ~BIT(fd);
    spin_unlock_irqrestore(&curp->lock, irq);
    if (r < 0) {
#ifndef HOST_TEST
        rgroup_charge_fd(curp->rgroup_id, -1);
#endif
        kfree(f);
        return r;
    }
    return fd;
}

int vfs_close(int fd)
{
    struct proc *p = proc_current();
    if (!p || fd < 0 || fd >= CONFIG_MAX_FDS) return -EBADF;
    uint32_t irq = spin_lock_irqsave(&p->lock);
    struct vfs_file *f = p->fds[fd];
    if (!f) { spin_unlock_irqrestore(&p->lock, irq); return -EBADF; }
    p->fds[fd] = NULL;
#ifndef HOST_TEST
    rgroup_charge_fd(p->rgroup_id, -1);
#endif
    spin_unlock_irqrestore(&p->lock, irq);
    return vfs_put_file(f);
}

ssize_t vfs_read(int fd, void *buf, size_t n)
{
    struct vfs_file *f = vfs_get_file(fd);
    if (!f) return -EBADF;
    ssize_t r;
    if (!f->ops->read || (f->flags & DYAD_O_ACCMODE) == DYAD_O_WRONLY) r = -EBADF;
    else if (n && !buf) r = -EFAULT;
    else if (f->is_dir) r = -EISDIR;
    else r = f->ops->read(f, buf, n);
    vfs_put_file(f);
    return r;
}

ssize_t vfs_write(int fd, const void *buf, size_t n)
{
    struct vfs_file *f = vfs_get_file(fd);
    if (!f) return -EBADF;
    ssize_t r;
    if (!f->ops->write || (f->flags & DYAD_O_ACCMODE) == DYAD_O_RDONLY) r = -EBADF;
    else if (n && !buf) r = -EFAULT;
    else if (f->is_dir) r = -EISDIR;
    else r = f->ops->write(f, buf, n);
    vfs_put_file(f);
    return r;
}

off_t vfs_lseek(int fd, off_t off, int whence)
{
    struct vfs_file *f = vfs_get_file(fd);
    if (!f) return -EBADF;
    off_t r = f->ops->lseek ? f->ops->lseek(f, off, whence) : -ESPIPE;
    vfs_put_file(f);
    return r;
}

int vfs_ioctl(int fd, uint32_t cmd, void *arg)
{
    struct vfs_file *f = vfs_get_file(fd);
    if (!f) return -EBADF;
    int r = f->ops->ioctl ? f->ops->ioctl(f, cmd, arg) : -ENOTTY;
    vfs_put_file(f);
    return r;
}

int vfs_fstat(int fd, struct dyad_stat *st)
{
    if (!st) return -EINVAL;
    struct vfs_file *f = vfs_get_file(fd);
    if (!f) return -EBADF;
    int r = f->ops->fstat ? f->ops->fstat(f, st) : -EBADF;
    vfs_put_file(f);
    return r;
}

static bool vfs_mac_allow(const char *abs_path, uint8_t need)
{
#ifndef HOST_TEST
    extern uint32_t sec_path_tag(const char *p);
    extern bool sec_mac_check(int pid, uint32_t obj_tag, uint8_t need);
    extern void sec_audit_log(int pid, uint32_t action, int result);
    struct proc *cp = proc_current();
    int pid = cp ? cp->pid : 0;
    if (!sec_mac_check(pid, sec_path_tag(abs_path), need)) {
        sec_audit_log(pid, 0x4d414300u | need, -EACCES);
        return false;
    }
#else
    (void)abs_path; (void)need;
#endif
    return true;
}

int XIP_TEXT vfs_stat(const char *path, struct dyad_stat *st)
{
    if (!st) return -EINVAL;
    char abs[96];
    int resolve = vfs_resolve_path(path, abs, sizeof(abs));
    if (resolve < 0) return resolve;
    if (!vfs_mac_allow(abs, BIT(0))) return -EACCES;
    const char *rel = NULL;
    struct vfs_mount *m = find_mount(abs, &rel);
    int r = (m && m->ops->stat) ? m->ops->stat(m, rel, st) : -ENOENT;
    put_mount(m);
    return r;
}

int XIP_TEXT vfs_unlink(const char *path)
{
    char abs[96];
    int resolve = vfs_resolve_path(path, abs, sizeof(abs));
    if (resolve < 0) return resolve;
    if (!vfs_mac_allow(abs, BIT(1))) return -EACCES;
    const char *rel = NULL;
    struct vfs_mount *m = find_mount(abs, &rel);
    int r = (m && m->ops->unlink) ? m->ops->unlink(m, rel) : -EROFS;
    put_mount(m);
    return r;
}

int XIP_TEXT vfs_mkdir(const char *path, int mode)
{
    char abs[96];
    int resolve = vfs_resolve_path(path, abs, sizeof(abs));
    if (resolve < 0) return resolve;
    if (!vfs_mac_allow(abs, BIT(1))) return -EACCES;
    const char *rel = NULL;
    struct vfs_mount *m = find_mount(abs, &rel);
    int r = (m && m->ops->mkdir) ? m->ops->mkdir(m, rel, mode) : -EROFS;
    put_mount(m);
    return r;
}

int XIP_TEXT vfs_rmdir(const char *path)
{
    char abs[96];
    int resolve = vfs_resolve_path(path, abs, sizeof(abs));
    if (resolve < 0) return resolve;
    if (!vfs_mac_allow(abs, BIT(1))) return -EACCES;
    const char *rel = NULL;
    struct vfs_mount *m = find_mount(abs, &rel);
    int r = (m && m->ops->rmdir) ? m->ops->rmdir(m, rel) : -EROFS;
    put_mount(m);
    return r;
}

int XIP_TEXT vfs_rename(const char *oldp, const char *newp)
{
    char a1[96], a2[96];
    int resolve = vfs_resolve_path(oldp, a1, sizeof(a1));
    if (resolve < 0) return resolve;
    resolve = vfs_resolve_path(newp, a2, sizeof(a2));
    if (resolve < 0) return resolve;
    if (!vfs_mac_allow(a1, BIT(1)) || !vfs_mac_allow(a2, BIT(1))) return -EACCES;
    const char *r1 = NULL, *r2 = NULL;
    struct vfs_mount *m1 = find_mount(a1, &r1);
    struct vfs_mount *m2 = find_mount(a2, &r2);
    int r = (m1 && m1 == m2 && m1->ops->rename) ? m1->ops->rename(m1, r1, r2) : -EXDEV;
    put_mount(m2);
    put_mount(m1);
    return r;
}

int vfs_getdents(int fd, struct dyad_dirent *buf, size_t n)
{
    struct vfs_file *f = vfs_get_file(fd);
    if (!f) return -EBADF;
    int r = f->ops->getdents ? f->ops->getdents(f, buf, n) : -ENOTDIR;
    vfs_put_file(f);
    return r;
}

int vfs_fsync(int fd)
{
    struct vfs_file *f = vfs_get_file(fd);
    if (!f) return -EBADF;
    int r = f->ops->fsync ? f->ops->fsync(f) : 0;
    vfs_put_file(f);
    return r;
}

int vfs_ftruncate(int fd, off_t len)
{
    if (len < 0) return -EINVAL;
    struct vfs_file *f = vfs_get_file(fd);
    if (!f) return -EBADF;
    int r;
    if (f->is_dir) r = -EISDIR;
    else if ((f->flags & DYAD_O_ACCMODE) == DYAD_O_RDONLY) r = -EBADF;
    else r = f->ops->ftruncate ? f->ops->ftruncate(f, len) : -EINVAL;
    vfs_put_file(f);
    return r;
}

int XIP_TEXT vfs_statfs(const char *path, struct dyad_statfs *st)
{
    if (!st) return -EINVAL;
    char abs[96];
    int resolve = vfs_resolve_path(path ? path : "/", abs, sizeof(abs));
    if (resolve < 0) return resolve;
    const char *rel = NULL;
    struct vfs_mount *m = find_mount(abs, &rel);
    int r = (m && m->ops->statfs) ? m->ops->statfs(m, st) : -ENOENT;
    put_mount(m);
    return r;
}

int XIP_TEXT vfs_dup(int fd)
{
    struct proc *p = proc_current();
    if (!p || fd < 0 || fd >= CONFIG_MAX_FDS) return -EBADF;
    uint32_t irq = spin_lock_irqsave(&p->lock);
    struct vfs_file *f = p->fds[fd];
    if (!f) { spin_unlock_irqrestore(&p->lock, irq); return -EBADF; }
    int nf = find_free_fd_locked(p, 0);
    if (nf >= 0) {
        if (reserve_fds(p, 1)) {
            __sync_add_and_fetch(&f->refcnt, 1);
            p->fds[nf] = f;
        } else {
            nf = -EMFILE;
        }
    }
    spin_unlock_irqrestore(&p->lock, irq);
    return nf;
}

int XIP_TEXT vfs_dup2(int oldfd, int newfd)
{
    struct proc *p = proc_current();
    if (!p || oldfd < 0 || oldfd >= CONFIG_MAX_FDS || newfd < 0 || newfd >= CONFIG_MAX_FDS) return -EBADF;
    uint32_t irq = spin_lock_irqsave(&p->lock);
    struct vfs_file *f = p->fds[oldfd];
    if (!f) { spin_unlock_irqrestore(&p->lock, irq); return -EBADF; }
    if (oldfd == newfd) { spin_unlock_irqrestore(&p->lock, irq); return newfd; }
    if (p->opening_fds & BIT(newfd)) {
        spin_unlock_irqrestore(&p->lock, irq);
        return -EBUSY;
    }
    struct vfs_file *old_new = p->fds[newfd];
    if (!old_new && !reserve_fds(p, 1)) {
        spin_unlock_irqrestore(&p->lock, irq);
        return -EMFILE;
    }
    p->fds[newfd] = f;
    __sync_add_and_fetch(&f->refcnt, 1);
    spin_unlock_irqrestore(&p->lock, irq);
    vfs_put_file(old_new);
    return newfd;
}

struct vfs_pipe_buf {
    uint8_t data[256];
    uint32_t head, tail;
    int readers, writers;
    spinlock_t lock;
};

static ssize_t pipe_read(struct vfs_file *f, void *buf, size_t n)
{
    struct vfs_pipe_buf *pb = f->priv;
    if (!n) return 0;
    if (!pb || !buf) return -EINVAL;
    uint32_t fl = spin_lock_irqsave(&pb->lock);
    size_t got = MIN(n, (size_t)(pb->head - pb->tail));
    size_t off = pb->tail % sizeof(pb->data);
    size_t first = MIN(got, sizeof(pb->data) - off);
    memcpy(buf, pb->data + off, first);
    if (got > first) memcpy((uint8_t *)buf + first, pb->data, got - first);
    pb->tail += (uint32_t)got;
    int writers = pb->writers;
    spin_unlock_irqrestore(&pb->lock, fl);
    if (got == 0 && writers > 0) return -EAGAIN;
    return (ssize_t)got;
}

static ssize_t pipe_write(struct vfs_file *f, const void *buf, size_t n)
{
    struct vfs_pipe_buf *pb = f->priv;
    if (!n) return 0;
    if (!pb || !buf) return -EINVAL;
    uint32_t fl = spin_lock_irqsave(&pb->lock);
    if (pb->readers <= 0) { spin_unlock_irqrestore(&pb->lock, fl); return -EPIPE; }
    size_t put = MIN(n, sizeof(pb->data) - (size_t)(pb->head - pb->tail));
    size_t off = pb->head % sizeof(pb->data);
    size_t first = MIN(put, sizeof(pb->data) - off);
    memcpy(pb->data + off, buf, first);
    if (put > first) memcpy(pb->data, (const uint8_t *)buf + first, put - first);
    pb->head += (uint32_t)put;
    spin_unlock_irqrestore(&pb->lock, fl);
    return put ? (ssize_t)put : -EAGAIN;
}

static int pipe_close(struct vfs_file *f)
{
    struct vfs_pipe_buf *pb = f->priv;
    if (!pb) return 0;
    uint32_t fl = spin_lock_irqsave(&pb->lock);
    if ((f->flags & DYAD_O_ACCMODE) == DYAD_O_RDONLY) { if (pb->readers > 0) pb->readers--; }
    else { if (pb->writers > 0) pb->writers--; }
    bool free_it = (pb->readers <= 0 && pb->writers <= 0);
    spin_unlock_irqrestore(&pb->lock, fl);
    if (free_it) kfree(pb);
    f->priv = NULL;
    return 0;
}

static int pipe_poll(struct vfs_file *f, int events)
{
    struct vfs_pipe_buf *pb = f->priv;
    uint32_t fl = spin_lock_irqsave(&pb->lock);
    int ready = 0;
    if ((f->flags & DYAD_O_ACCMODE) == DYAD_O_RDONLY) {
        if (pb->head != pb->tail) ready |= events & DYAD_POLLIN;
        if (!pb->writers) ready |= DYAD_POLLHUP;
    } else if (!pb->readers) {
        ready = DYAD_POLLERR;
    } else if (pb->head - pb->tail < sizeof(pb->data)) {
        ready = events & DYAD_POLLOUT;
    }
    spin_unlock_irqrestore(&pb->lock, fl);
    return ready;
}

static const struct vfs_ops pipe_ops = {
    .read = pipe_read, .write = pipe_write, .close = pipe_close, .poll = pipe_poll
};

int XIP_TEXT vfs_pipe(int fds[2])
{
    if (!fds) return -EINVAL;
    struct proc *p = proc_current();
    if (!p) return -ESRCH;
    struct vfs_pipe_buf *pb = kzalloc(sizeof(*pb), MEM_KERNEL);
    if (!pb) return -ENOMEM;
    spin_init(&pb->lock);
    pb->readers = 1;
    pb->writers = 1;
    struct vfs_file *fr = kzalloc(sizeof(*fr), MEM_KERNEL);
    struct vfs_file *fw = kzalloc(sizeof(*fw), MEM_KERNEL);
    if (!fr || !fw) { kfree(fr); kfree(fw); kfree(pb); return -ENOMEM; }
    fr->ops = fw->ops = &pipe_ops;
    fr->priv = fw->priv = pb;
    fr->flags = DYAD_O_RDONLY;
    fw->flags = DYAD_O_WRONLY;
    fr->refcnt = fw->refcnt = 1;
    uint32_t irq = spin_lock_irqsave(&p->lock);
    int rfd = find_free_fd_locked(p, 0);
    int wfd = rfd >= 0 ? find_free_fd_locked(p, rfd + 1) : rfd;
    if (wfd < 0 || !reserve_fds(p, 2)) {
        spin_unlock_irqrestore(&p->lock, irq);
        kfree(fr);
        kfree(fw);
        kfree(pb);
        return -EMFILE;
    }
    p->fds[rfd] = fr;
    p->fds[wfd] = fw;
    spin_unlock_irqrestore(&p->lock, irq);
    fds[0] = rfd;
    fds[1] = wfd;
    return 0;
}

struct fifo_slot { bool used; char path[96]; };
static struct fifo_slot fifos[8];
static spinlock_t fifo_lock = SPINLOCK_INIT;

int XIP_TEXT vfs_mkfifo(const char *path)
{
    if (!path || !path[0]) return -EINVAL;
    char abs[96];
    int rr = vfs_resolve_path(path, abs, sizeof(abs));
    if (rr < 0) return rr;
    if (!vfs_mac_allow(abs, BIT(1))) return -EACCES;
    uint32_t f = spin_lock_irqsave(&fifo_lock);
    for (int i = 0; i < 8; i++)
        if (fifos[i].used && strcmp(fifos[i].path, abs) == 0) {
            spin_unlock_irqrestore(&fifo_lock, f);
            return -EEXIST;
        }
    for (int i = 0; i < 8; i++) {
        if (!fifos[i].used) {
            fifos[i].used = true;
            strlcpy(fifos[i].path, abs, sizeof(fifos[i].path));
            spin_unlock_irqrestore(&fifo_lock, f);
            return 0;
        }
    }
    spin_unlock_irqrestore(&fifo_lock, f);
    return -ENOSPC;
}

int XIP_TEXT vfs_flock(int fd, int op)
{
    int kind = op & ~LOCK_NB;
    if (kind != LOCK_SH && kind != LOCK_EX && kind != LOCK_UN) return -EINVAL;
    struct vfs_file *f = vfs_get_file(fd);
    if (!f) return -EBADF;
    if (!f->path[0]) { vfs_put_file(f); return -EINVAL; }
    if (kind == LOCK_UN) {
        flock_release(f);
        vfs_put_file(f);
        return 0;
    }

    int slot = -1;
    int free_slot = -1;
    int rc = 0;
    uint32_t fl = spin_lock_irqsave(&flock_lock);
    for (size_t i = 0; i < ARRAY_SIZE(flocks); i++) {
        struct vfs_file *owner = flocks[i].file;
        if (!owner) {
            if (free_slot < 0) free_slot = (int)i;
        } else if (owner == f) {
            slot = (int)i;
        } else if ((kind == LOCK_EX || flocks[i].kind == LOCK_EX) &&
                   strcmp(owner->path, f->path) == 0) {
            rc = -EAGAIN;
            goto out;
        }
    }
    if (slot < 0) slot = free_slot;
    if (slot < 0) rc = -ENOSPC;
    else flocks[slot] = (struct flock_entry){ .file = f, .kind = kind };
out:
    spin_unlock_irqrestore(&flock_lock, fl);
    vfs_put_file(f);
    return rc;
}

int vfs_poll(struct dyad_pollfd *pfds, int n, int timeout_ms)
{
    if (n < 0 || n > CONFIG_MAX_FDS || (n && !pfds)) return -EINVAL;
    ktime_t deadline = timeout_ms > 0 ? ktime_get_us() + (ktime_t)timeout_ms * 1000 : 0;
    for (;;) {
        int ready = 0;
        for (int i = 0; i < n; i++) {
            struct dyad_pollfd *pfd = &pfds[i];
            pfd->revents = 0;
            if (pfd->fd < 0) continue;
            struct vfs_file *f = vfs_get_file(pfd->fd);
            if (!f) {
                pfd->revents = DYAD_POLLERR;
            } else {
                int events = pfd->events & (DYAD_POLLIN | DYAD_POLLOUT);
                if ((f->flags & DYAD_O_ACCMODE) == DYAD_O_RDONLY) events &= ~DYAD_POLLOUT;
                if ((f->flags & DYAD_O_ACCMODE) == DYAD_O_WRONLY) events &= ~DYAD_POLLIN;
                int result = f->ops->poll ? f->ops->poll(f, events) : events;
                pfd->revents = (int16_t)(result < 0 ? DYAD_POLLERR : result);
                vfs_put_file(f);
            }
            if (pfd->revents) ready++;
        }
        if (ready || timeout_ms == 0) return ready;
        if (proc_exiting(proc_current())) return -EINTR;
        ktime_t delay = deadline ? deadline - ktime_get_us() : 1000;
        if (delay <= 0) return 0;
        sched_sleep_us(MIN(delay, 1000));
    }
}

int XIP_TEXT vfs_chdir(const char *path)
{
    char abs[96];
    int resolve = vfs_resolve_path(path, abs, sizeof(abs));
    if (resolve < 0) return resolve;
    struct dyad_stat st;
    int r = vfs_stat(abs, &st);
    if (r < 0) return r;
    if ((st.st_mode & DYAD_S_IFMT) != DYAD_S_IFDIR) return -ENOTDIR;
    struct proc *p = proc_current();
    if (!p) return -ESRCH;
    uint32_t irq = spin_lock_irqsave(&p->lock);
    strlcpy(p->cwd, abs, sizeof(p->cwd));
    spin_unlock_irqrestore(&p->lock, irq);
    return 0;
}

int XIP_TEXT vfs_getcwd(char *buf, size_t n)
{
    if (!buf || !n) return -EINVAL;
    struct proc *p = proc_current();
    if (!p) return -ESRCH;
    uint32_t irq = spin_lock_irqsave(&p->lock);
    if (strlen(p->cwd) >= n) { spin_unlock_irqrestore(&p->lock, irq); return -ERANGE; }
    strlcpy(buf, p->cwd, n);
    spin_unlock_irqrestore(&p->lock, irq);
    return 0;
}
