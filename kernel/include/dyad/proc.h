/* SPDX-License-Identifier: GPL-3.0-or-later */
#ifndef DYAD_PROC_H
#define DYAD_PROC_H

#include <dyad/kernel.h>
#include <dyad/list.h>
#include <dyad/sync.h>
#include <dyad/vfs.h>

#define APP_IRAM 0x40390000u
#define APP_IRAM_SIZE 0x4000u
#define APP_XIP_DRAM_BASE 0x3fce0000u
#define APP_XIP_DRAM_LIMIT 0x3fcefc00u
#define APP_XIP_DRAM_SIZE (APP_XIP_DRAM_LIMIT - APP_XIP_DRAM_BASE)
#define APP_XIP_ALIGN 32u
#define APP_DRAM_SIZE 0x1000u
#define APP_ARENAS 4u
#define APP_IRAM_POOL_SIZE (APP_ARENAS * APP_IRAM_SIZE) /* 64 KiB */
#define APP_SRAM_D_ALIAS_BASE 0x3fca0000u
#define APP_SRAM_I_D_OFFSET (APP_IRAM - APP_SRAM_D_ALIAS_BASE) /* 0x6f0000 */

enum proc_exec_mode {
    EXEC_NONE = 0,
    EXEC_SRAM_ARENA,
    EXEC_SRAM_PIE,
    EXEC_PSRAM_PIE,
    EXEC_FLASH_XIP,
};

struct elf_alloc;

#define PROC_MAPS 8
#define PROC_USER_STACK 4096u
#define PROC_FRAME_WORDS 76u
#define PROC_WORLD1_VECTOR_SIZE 0x400u
#define PROC_WORLD1_PROBE_OFFSET 0x3f0u
#define PROC_WORLD1_RESUME_OFFSET 0x3f4u
#define PROC_WORLD1_STRIDE (APP_DRAM_SIZE + PROC_USER_STACK)

struct proc_frame { uint32_t word[PROC_FRAME_WORDS]; };

enum proc_state {
    PROC_UNUSED = 0,
    PROC_RUNNING,
    PROC_STOPPED,
    PROC_ZOMBIE,
};

struct proc_rlimit {
    uint32_t mem_bytes;
    uint32_t cpu_us;
    uint32_t max_fds;
    uint32_t stack_bytes;
};

struct proc {
    int pid;
    int ppid;
    int pgid;
    int sid;
    int main_tid;
    int rgroup_id;
    char name[32];
    char cwd[96];
    char exec_path[96];
    uint8_t exec_digest[32];
    void *checkpoint;
    size_t checkpoint_size;
    struct { void *base; size_t size; bool pinned; } maps[PROC_MAPS];
    uint32_t mem_quota;
    uint32_t mem_used;
    struct proc_rlimit rlimit;
    uint32_t sig_pending;
    uint32_t sig_mask;
    uint32_t syscall_allow_mask[4]; /* 128 syscall bits; all-1 = allowed */
    uint32_t caps;
    uint32_t wdt_timeout_ms;
    ktime_t  wdt_last_kick_us;
    int argc;
    uint16_t argv_len;
    char *argv_buf;
    enum proc_state state;
    int exit_code;
    uint32_t exit_requested;
    bool frozen;
    bool reaping;
    bool reap_orphan;
    void *image_base;
    void *entry;
    void *exec_base;
    size_t exec_size;
    void *data_base;
    size_t data_size;
    struct elf_alloc *elf_alloc;
    void *user_stack;
    size_t user_stack_size;
    struct proc_frame *resume_frame;
    bool local_objects_used;
    bool protected;
    bool world_started;
    bool world_resume_valid;
    uint8_t arena;
    uint8_t arena_slots;
    uint8_t exec_mode;
    size_t image_size;
    bool brk_allocating;
    void *brk_base;
    void *brk_cur;
    void *brk_end;
    struct vfs_file *fds[CONFIG_MAX_FDS];
    uint32_t opening_fds;
    struct list_head threads;
    struct wait_queue wait_wq;
    spinlock_t lock;
};

static inline size_t proc_iram_size(const struct proc *p) { return p->exec_size ? p->exec_size : p->arena_slots * APP_IRAM_SIZE; }
static inline void *proc_exec_base(const struct proc *p) { return p->exec_base ? p->exec_base : p->image_base; }
static inline size_t proc_static_size(const struct proc *p) { return p->data_size ? p->data_size : p->arena_slots * APP_DRAM_SIZE; }
static inline size_t proc_user_stack_size(const struct proc *p) { return p->user_stack_size ? p->user_stack_size : p->arena_slots * PROC_USER_STACK; }

extern bool proc_suspend_active;

static inline bool proc_suspending(const struct proc *p)
{
    return p && p->pid != 0 && !p->protected &&
           __atomic_load_n(&proc_suspend_active, __ATOMIC_ACQUIRE);
}

static inline bool proc_exiting(const struct proc *p)
{
    return p && __atomic_load_n(&p->exit_requested, __ATOMIC_ACQUIRE);
}

struct proc *proc_kernel(void);
struct proc *proc_current(void);
struct proc *proc_find(int pid);
struct proc *proc_alloc(const char *name, int ppid);
void proc_discard(struct proc *p);
void proc_exit(struct proc *p, int code) __noreturn;
int  proc_waitpid(int pid, int *status, int options);
int  proc_kill(int pid, int sig);
int  proc_kill_group(int pgid, int sig);
int  proc_setpgid(int pid, int pgid);
int  proc_setsid(int pid);
int  proc_freeze(int pid, bool freeze);
void proc_freeze_all(bool freeze);
int  proc_freeze_all_wait(uint32_t timeout_us);
int  proc_set_rlimit(int pid, const struct proc_rlimit *rl);
int  proc_oom_kill(void);
void proc_check_exit(struct proc *p);
void proc_wdt_kick(int pid);
void proc_wdt_check_all(void);
int  proc_count(void);
int  proc_list(int *pids, int *ppids, uint8_t *states, char names[][32], int max);
int  proc_start_reaper(void);

void elf_release_alloc(struct elf_alloc *alloc);
void elf_sram_pool_lockout(bool locked);
size_t elf_xip_ram_used(void);
void elf_sram_pool_stats(size_t *free_out, size_t *total_out, bool *reclaimed_out);
int  exec_spawn(const char *path, char *const argv[], char *const envp[],
                const struct dyad_spawn_attr *attr);

int  proc_checkpoint_save(int pid, void *buf, size_t cap);
int  proc_checkpoint_restore(int pid, const void *buf, size_t size);
int  proc_checkpoint_save_file(int pid, const char *path);
int  proc_checkpoint_restore_file(int pid, const char *path);

extern char _protected_data[];
int  arch_world_init(void);
bool arch_world_available(void);
bool arch_world_trap(void);
bool arch_world_fault(void);
void arch_world_prepare(struct proc_frame *frame);
void arch_world_vectors(unsigned arena);
void *proc_protected_data(unsigned arena);
void *proc_stack_for_arena(unsigned arena, unsigned slots);
void arch_resume_user(struct proc_frame *frame) __noreturn;

int  syscall_dispatch(uint32_t nr, uint32_t a1, uint32_t a2, uint32_t a3,
                      uint32_t a4, uint32_t a5, uint32_t a6);

#endif
