/* SPDX-License-Identifier: GPL-3.0-or-later */
#include <stdio.h>
#include <assert.h>
#include <dyad/kernel.h>
#include <dyad/mm.h>
#include <dyad/proc.h>
#include <dyad/dev.h>

static struct proc process;
static uint8_t storage[64 * 1024] __aligned(16);
static unsigned open_count, close_count;
static int marker;
static ktime_t test_us;
ktime_t ktime_get_us(void) { return test_us; }
void sched_sleep_us(ktime_t elapsed) { test_us += elapsed; }
uint32_t arch_irq_save(void) { return 0; }
void arch_irq_restore(uint32_t f) { (void)f; }
void arch_cpu_relax(void) {}
uint32_t arch_xchg32(volatile uint32_t *p, uint32_t v) { uint32_t o = *p; *p = v; return o; }
struct proc *proc_current(void) { return &process; }

static int state_open(void *priv, struct vfs_file *f, int flags)
{
    (void)flags; assert(priv == &marker);
    f->priv = kzalloc(32, MEM_INTERNAL);
    if (!f->priv) return -ENOMEM;
    *(int *)f->priv = 123;
    open_count++;
    return 0;
}
static int state_close(void *priv, struct vfs_file *f)
{
    assert(priv == &marker && *(int *)f->priv == 123);
    kfree(f->priv); close_count++; return 0;
}
static ssize_t state_read(void *priv, struct vfs_file *f, void *buf, size_t n)
{
    assert(priv == &marker && *(int *)f->priv == 123);
    if (!n) return 0;
    *(char *)buf = 'x'; return 1;
}
static struct dev_ops ops = { .open = state_open, .close = state_close, .read = state_read };

static int mount_stat(struct vfs_mount *m, const char *path, struct dyad_stat *st)
{
    assert(m->priv == &marker && !strcmp(path, "check"));
    assert(vfs_unmount("/removable") == -EBUSY);
    st->st_size = 17;
    return 0;
}

static void test_mount_lifetime(void)
{
    static const struct vfs_ops mount_ops = { .stat = mount_stat };
    struct dyad_stat st;
    assert(vfs_mount("/removable", &mount_ops, &marker) == 0);
    assert(vfs_open("/removable/check", DYAD_O_RDONLY, 0) == -ENOENT);
    assert(vfs_stat("/removable/check", &st) == 0 && st.st_size == 17);
    assert(vfs_unmount("/removable") == 0);
    assert(vfs_stat("/removable/check", &st) == -ENOENT);
}

static void test_pipe(void)
{
    int fds[2];
    assert(vfs_pipe(fds) == 0);
    assert(vfs_read(fds[0], NULL, 0) == 0);
    assert(vfs_write(fds[1], NULL, 0) == 0);
    uint8_t sent[384], received[256];
    for (size_t i = 0; i < sizeof(sent); i++) sent[i] = (uint8_t)(i ^ (i >> 8));
    assert(vfs_read(fds[0], received, sizeof(received)) == -EAGAIN);
    struct dyad_pollfd pfd = { .fd = fds[0], .events = DYAD_POLLIN };
    assert(vfs_poll(&pfd, 1, 2) == 0 && test_us == 2000 && pfd.revents == 0);
    assert(vfs_write(fds[1], sent, sizeof(sent)) == 256);
    assert(vfs_write(fds[1], sent, 1) == -EAGAIN);
    assert(vfs_poll(&pfd, 1, 0) == 1 && pfd.revents == DYAD_POLLIN);
    assert(vfs_read(fds[0], received, 128) == 128 && !memcmp(received, sent, 128));
    assert(vfs_write(fds[1], sent + 256, 128) == 128);
    assert(vfs_close(fds[1]) == 0);
    assert(vfs_poll(&pfd, 1, 0) == 1 && pfd.revents == (DYAD_POLLIN | DYAD_POLLHUP));
    assert(vfs_read(fds[0], received, sizeof(received)) == 256);
    assert(!memcmp(received, sent + 128, 256));
    assert(vfs_read(fds[0], received, sizeof(received)) == 0);
    assert(vfs_close(fds[0]) == 0);

    int opened[CONFIG_MAX_FDS - 1];
    for (size_t i = 0; i < ARRAY_SIZE(opened); i++) {
        opened[i] = vfs_open("/dev/state", DYAD_O_RDONLY, 0);
        assert(opened[i] >= 0);
    }
    assert(vfs_pipe(fds) == -EMFILE);
    int spare = vfs_open("/dev/state", DYAD_O_RDONLY, 0);
    assert(spare >= 0);
    unsigned count = open_count;
    assert(vfs_open("/dev/state", DYAD_O_WRONLY | DYAD_O_TRUNC, 0) == -EMFILE);
    assert(open_count == count);
    assert(vfs_close(spare) == 0);
    assert(vfs_open("/dev/no-such-device", DYAD_O_RDONLY, 0) == -ENODEV);
    spare = vfs_open("/dev/state", DYAD_O_RDONLY, 0);
    assert(spare >= 0 && vfs_close(spare) == 0);
    for (size_t i = 0; i < ARRAY_SIZE(opened); i++)
        assert(vfs_close(opened[i]) == 0);
}

static void test_flock_lifetime(void)
{
    int first = vfs_open("/dev/state", DYAD_O_RDONLY, 0);
    int second = vfs_open("/dev/state", DYAD_O_RDONLY, 0);
    assert(first >= 0 && second >= 0);
    assert(vfs_flock(first, LOCK_EX) == 0);
    int dup = vfs_dup(first);
    assert(dup >= 0);
    assert(vfs_close(first) == 0);
    assert(vfs_flock(second, LOCK_SH | LOCK_NB) == -EAGAIN);
    assert(vfs_close(dup) == 0);
    assert(vfs_flock(second, LOCK_SH) == 0);
    assert(vfs_close(second) == 0);
}

int main(void)
{
    heap_init(); slab_init(); heap_add_region(storage, sizeof(storage), MEM_INTERNAL);
    strcpy(process.cwd, "/");
    assert(vfs_init() == 0 && devfs_init() == 0);
    assert(dev_register("state", &ops, &marker, 0) == 0);
    assert(dev_register("state", &ops, &marker, 0) == -EEXIST);
    assert(dev_register("uio/test", &ops, &marker, 0) == 0);
    int fd = vfs_open("/dev//./state", DYAD_O_RDONLY, 0);
    assert(fd >= 0);
    int dup = vfs_dup(fd); assert(dup >= 0);
    char ch = 0;
    assert(vfs_read(fd, &ch, 1) == 1 && ch == 'x');
    assert(vfs_close(fd) == 0 && close_count == 0);
    assert(vfs_read(dup, &ch, 1) == 1);
    struct vfs_file *held = vfs_get_file(dup);
    assert(held);
    assert(vfs_close(dup) == 0 && open_count == 1 && close_count == 0);
    assert(vfs_put_file(held) == 0 && close_count == 1);
    fd = vfs_open("/dev/uio", DYAD_O_RDONLY | DYAD_O_DIRECTORY, 0);
    struct dyad_dirent de;
    assert(fd >= 0 && vfs_getdents(fd, &de, sizeof(de)) == sizeof(de));
    assert(!strcmp(de.d_name, "test"));
    assert(vfs_getdents(fd, &de, sizeof(de)) == 0);
    assert(vfs_close(fd) == 0);
    char path[16]; assert(vfs_resolve_path("/dev/../dev/state", path, sizeof(path)) == 0);
    assert(!strcmp(path, "/dev/state"));
    assert(vfs_resolve_path("/01234567890123456789", path, sizeof(path)) == -ENAMETOOLONG);
    assert(vfs_poll(NULL, 0, 0) == 0);
    test_mount_lifetime();
    test_flock_lifetime();
    test_pipe();
    puts("[PASS] real VFS/devfs per-open state, dup lifetime, UIO directory, path normalization and truncation");
    return 0;
}
