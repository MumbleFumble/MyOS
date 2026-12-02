#include "syscall.h"
#include "uaccess.h"
#include "../arch/idt.h"
#include "../arch/gdt.h"
#include "../arch/port_io.h"
#include "../proc/sched.h"
#include "../proc/policy_wf.h"
#include "../proc/policy_ml.h"
#include "../arch/exceptions.h"
#include "../proc/elf.h"
#include "../fs/vfs.h"
#include "../fs/diskfs.h"
#include "../mem/vmm.h"
#include "../mem/pmm.h"
#include "../mem/kheap.h"
#include "../drivers/vga.h"
#include "../drivers/keyboard.h"
#include "../drivers/ata.h"
#include "../drivers/e1000.h"
#include "../drivers/net.h"
#include "../arch/timer.h"
#include "../fs/bcache.h"
#include "../fs/prefetch.h"
#include "../drivers/rtc.h"

/* -----------------------------------------------------------------------
 * Serial helpers — kept for kernel-side debug; sys_write goes to VGA.
 * ----------------------------------------------------------------------- */

static void serial_putchar(char c)
{
    while (!(inb(0x3F8 + 5) & 0x20));
    outb(0x3F8, (uint8_t)c);
}

static void serial_write(const char *buf, uint64_t len)
{
    for (uint64_t i = 0; i < len; i++)
        serial_putchar(buf[i]);
}

/* -----------------------------------------------------------------------
 * Syscall handlers
 * ----------------------------------------------------------------------- */

/* -----------------------------------------------------------------------
 * fd ops (Phase 14 inc.1): every fd dispatches read/write/close
 * through its per-fd ops table; the handlers below contain no
 * fd-number special cases. A NULL op means "not supported on
 * this fd" and the dispatch returns -1, exactly as the old
 * number-based dispatch did (write to stdin, read from stdout,
 * closing the console). The op bodies are the old handler
 * bodies, moved verbatim.
 * ----------------------------------------------------------------------- */

/* Console stdin: the old sys_read FD_STDIN block, verbatim. */
static int64_t console_read(struct file *f, uint8_t *buf, uint64_t count)
{
    (void)f;
    char *dst = (char *)buf;
    uint64_t n = 0;
    dst[n++] = keyboard_getchar_wait();
    if (dst[n - 1] == '\n' || dst[n - 1] == '\r') {
        dst[n - 1] = '\n';
        return (int64_t)n;
    }
    while (n < count) {
        char c = keyboard_getchar();
        if (!c) break;
        dst[n++] = c;
        if (c == '\n' || c == '\r') { dst[n - 1] = '\n'; break; }
    }
    return (int64_t)n;
}

/* Console stdout/stderr: the old sys_write console block. */
static int64_t console_write(struct file *f, const uint8_t *buf,
                             uint64_t count)
{
    (void)f;
    if (count == 0)
        return 0;
    const char *s = (const char *)buf;
    /* Write to VGA screen and mirror to serial */
    vga_write(s, count);
    serial_write(s, count);
    return (int64_t)count;
}

/* File fds: the old sys_read/sys_write file branches, with the
 * offset owned by the fd slot. */
static int64_t file_read(struct file *f, uint8_t *buf, uint64_t count)
{
    int64_t r = vfs_read((vfs_node_t *)f->node, f->offset, count, buf);
    if (r > 0) f->offset += (uint64_t)r;
    return r;
}

static int64_t file_write(struct file *f, const uint8_t *buf,
                          uint64_t count)
{
    int64_t w = vfs_write((vfs_node_t *)f->node, f->offset, count,
                          (uint8_t *)buf);
    if (w > 0) f->offset += (uint64_t)w;
    return w;
}

static int64_t file_close(struct file *f)
{
    vfs_close((vfs_node_t *)f->node);
    return 0;
}

static const struct fd_ops console_in_ops = {
    .read = console_read, .write = 0, .close = 0
};
static const struct fd_ops console_out_ops = {
    .read = 0, .write = console_write, .close = 0
};
static const struct fd_ops file_ops = {
    .read = file_read, .write = file_write, .close = file_close
};

/* -----------------------------------------------------------------------
 * Shared descriptions (Phase 14 inc.2). Slots hold pointers;
 * NULL is the free-slot test. File descriptions come from a
 * fixed pool sized MAX_TASKS * MAX_FDS, so exhaustion is
 * unreachable while tasks are never recycled (the -1 paths
 * stay for when that changes); refcount 0 marks a free pool
 * entry. The console descriptions are static shared objects:
 * their ops never touch node/offset, so every task may point
 * at the same ones. Refcount/pool mutations run with IRQs
 * off (syscalls here are preemptible: the 0x80 gate is a
 * trap gate); backend closes always run with IRQs on.
 * ----------------------------------------------------------------------- */
#define FD_DESC_POOL (MAX_TASKS * MAX_FDS)
static struct file desc_pool[FD_DESC_POOL];

static struct file console_in_desc = {
    .node = 0, .ops = &console_in_ops, .offset = 0,
    .refcount = 0, .flags = FILE_STATIC
};
static struct file console_out_desc = {
    .node = 0, .ops = &console_out_ops, .offset = 0,
    .refcount = 0, .flags = FILE_STATIC
};

static uint64_t fd_cli_save(void)
{
    uint64_t rflags;
    __asm__ volatile("pushfq; popq %0" : "=r"(rflags));
    __asm__ volatile("cli");
    return rflags;
}
static void fd_restore(uint64_t rflags)
{
    if (rflags & 0x200) __asm__ volatile("sti");
}

static void fd_fatal(const char *msg)
{
    serial_write("fd: FATAL: ", 11);
    uint64_t n = 0; while (msg[n]) n++;
    serial_write(msg, n);
    serial_write("\r\n", 2);
    for (;;) __asm__ volatile("hlt");
    __builtin_unreachable();
}

static void desc_get(struct file *f)
{
    if (f->flags & FILE_STATIC) return;
    uint64_t fl = fd_cli_save();
    if (f->refcount <= 0) { fd_restore(fl); fd_fatal("desc_get: dead desc"); }
    f->refcount++;
    fd_restore(fl);
}

static void desc_put(struct file *f)
{
    if (f->flags & FILE_STATIC) return;
    uint64_t fl = fd_cli_save();
    if (f->refcount <= 0) { fd_restore(fl); fd_fatal("desc_put: dead desc"); }
    if (f->refcount > 1) { f->refcount--; fd_restore(fl); return; }
    fd_restore(fl);
    /* Last reference: the entry stays reserved (refcount still
     * 1, and no slot points at it) while the backend close runs
     * with IRQs on; it returns to the pool only afterwards. */
    if (f->ops && f->ops->close) f->ops->close(f);
    fl = fd_cli_save();
    f->node = 0; f->ops = 0; f->offset = 0; f->flags = 0;
    f->bound_port = 0;
    f->refcount = 0;
    fd_restore(fl);
}

/* Drop the reference held by slot fd of task t (if any) and
 * clear the slot, including its pin. Backend close happens
 * inside desc_put when the last alias goes away. */
static void fd_release(struct task *t, int fd)
{
    struct file *f = t->fds[fd];
    t->fds[fd] = 0;
    t->fd_pinned &= (uint16_t)~(1u << fd);
    if (f) desc_put(f);
}

/* Phase 18 inc.2 (fd.h): release every fd slot of a
 * dying task, so description refcounts drop and backend
 * closes run at the last alias (a killed pipe writer
 * delivers EOF). Runs on every death path: sys_exit and
 * the fault kill in the dying task's own context,
 * SYS_KILL in the killer's context under cli. Pinned
 * console slots are released like any other: fd_release
 * clears the slot and desc_put returns immediately for
 * the FILE_STATIC console descriptions, so the shared
 * console is never counted, closed or freed -- only the
 * dying task's own slots go away. */
/* >0 while fd_teardown_task runs (death teardown, from
 * the exit path, kill_mark, or the fault path - all
 * under cli). A counter, not a per-task flag: kill_mark
 * tears down the VICTIM's fds from the killer's
 * context, so the current task is not the owner. */
static int fd_teardown_depth;

void fd_teardown_task(struct task *t)
{
    t->in_teardown = 1;
    fd_teardown_depth++;
    for (int fd = 0; fd < MAX_FDS; fd++)
        if (t->fds[fd]) fd_release(t, fd);
    fd_teardown_depth--;
    t->in_teardown = 0;
}

/* fd.h: all slots free except the pinned console fds 0/1/2. */
void fd_init_std(struct task *t)
{
    for (int i = 0; i < MAX_FDS; i++) t->fds[i] = 0;
    t->fds[0] = &console_in_desc;
    t->fds[1] = &console_out_desc;
    t->fds[2] = &console_out_desc;
    t->fd_pinned = 0x7;
}

/* The one place the free-slot test lives: slot == NULL. */
static struct file *fd_get(uint64_t fd)
{
    if (fd >= MAX_FDS) return 0;
    struct file *f = sched_current_task()->fds[fd];
    if (f && !f->ops) fd_fatal("fd_get: dead desc in slot");
    return f;
}

/* -----------------------------------------------------------------------
 * Pipes (Phase 14 inc.3). One struct pipe is a bounded ring
 * buffer shared by two descriptions: a read end and a write
 * end. readers/writers count live END DESCRIPTIONS (0 or 1
 * each), never aliases: the end close ops run once per end
 * (desc_put, at the end's last alias), so dup2 aliasing an
 * end is transparent to the pipe. The close that takes both
 * counts to 0 returns the pipe to its pool.
 *
 * Semantics are NON-BLOCKING (a task blocking on its own
 * pipe would deadlock; cross-task pipes do not exist yet):
 *   read:  buffered bytes first (short count allowed);
 *          empty + writers > 0 -> E_WOULDBLOCK (-2);
 *          empty + writers == 0 -> 0 (EOF, after draining).
 *   write: readers == 0 -> -1; no free space -> -2;
 *          otherwise copies what fits and returns the short
 *          count. Unread bytes are never dropped or
 *          overwritten. count == 0 returns 0 in both ops.
 * Ring mutations run in one IRQ-off section per call (the
 * state cannot be shared across tasks yet; the section is
 * bounded by the 1024-byte capacity).
 * ----------------------------------------------------------------------- */
#define PIPE_CAP 1024
#define PIPE_POOL_N 16

struct pipe {
    uint8_t  buf[PIPE_CAP];
    uint32_t head;      /* next byte to read */
    uint32_t tail;      /* next byte to write */
    uint32_t count;     /* bytes buffered (full vs empty) */
    int      readers;   /* live read-end descriptions: 0/1 */
    int      writers;   /* live write-end descriptions: 0/1 */
    int      in_use;
};
static struct pipe pipe_pool[PIPE_POOL_N];

static int64_t pipe_read(struct file *f, uint8_t *buf, uint64_t count)
{
    if (count == 0) return 0;
    struct pipe *pp = f->pipe;
    uint64_t fl = fd_cli_save();
    if (pp->count == 0) {
        int w = pp->writers;
        fd_restore(fl);
        return w ? E_WOULDBLOCK : 0;
    }
    uint64_t n = count < pp->count ? count : pp->count;
    for (uint64_t i = 0; i < n; i++) {
        buf[i] = pp->buf[pp->head];
        pp->head = (pp->head + 1) & (PIPE_CAP - 1);
    }
    pp->count -= (uint32_t)n;
    fd_restore(fl);
    return (int64_t)n;
}

static int64_t pipe_write(struct file *f, const uint8_t *buf,
                          uint64_t count)
{
    if (count == 0) return 0;
    struct pipe *pp = f->pipe;
    uint64_t fl = fd_cli_save();
    if (pp->readers == 0) { fd_restore(fl); return -1; }
    uint32_t freeb = PIPE_CAP - pp->count;
    if (freeb == 0) { fd_restore(fl); return E_WOULDBLOCK; }
    uint64_t n = count < freeb ? count : freeb;
    for (uint64_t i = 0; i < n; i++) {
        pp->buf[pp->tail] = buf[i];
        pp->tail = (pp->tail + 1) & (PIPE_CAP - 1);
    }
    pp->count += (uint32_t)n;
    fd_restore(fl);
    return (int64_t)n;
}

static int64_t pipe_read_close(struct file *f)
{
    struct pipe *pp = f->pipe;
    uint64_t fl = fd_cli_save();
    pp->readers--;
    if (pp->readers == 0 && pp->writers == 0) pp->in_use = 0;
    fd_restore(fl);
    return 0;
}

static int64_t pipe_write_close(struct file *f)
{
    struct pipe *pp = f->pipe;
    uint64_t fl = fd_cli_save();
    pp->writers--;
    if (pp->readers == 0 && pp->writers == 0) pp->in_use = 0;
    fd_restore(fl);
    return 0;
}

static const struct fd_ops pipe_read_ops = {
    .read = pipe_read, .write = 0, .close = pipe_read_close
};
static const struct fd_ops pipe_write_ops = {
    .read = 0, .write = pipe_write, .close = pipe_write_close
};

/* Reserve a pool description (refcount 1, zeroed, never
 * published). Paired with desc_return_raw for the rollback
 * path of a multi-description creation: nothing was ever
 * visible, so no close op runs. */
static struct file *desc_grab_raw(void)
{
    uint64_t fl = fd_cli_save();
    struct file *f = 0;
    for (int i = 0; i < FD_DESC_POOL; i++) {
        if (desc_pool[i].refcount == 0) { f = &desc_pool[i]; break; }
    }
    if (f) {
        f->node = 0; f->ops = 0; f->offset = 0; f->flags = 0;
        f->nonblock = 0;
        f->bound_port = 0;
        f->refcount = 1;
    }
    fd_restore(fl);
    return f;
}

static void desc_return_raw(struct file *f)
{
    uint64_t fl = fd_cli_save();
    f->node = 0; f->ops = 0; f->offset = 0; f->flags = 0;
    f->nonblock = 0;
    f->refcount = 0;
    fd_restore(fl);
}

/* SYS_PIPE: pipe(fds_out) -> 0 or -1. Installs the read end
 * in the lower of the two lowest free slots >= 3 and the
 * write end in the other. All-or-nothing: on any failure
 * nothing is installed and nothing leaks. */
static int64_t sys_pipe(uint64_t fds_va)
{
    if (!fds_va) return -1;   /* pinned behaviour (pipetest) */
    /* Phase 17 inc.3: the 16-byte out array (two int64_t,
     * matching the lib's long[2]) must be validated user
     * memory before anything is created or written. All
     * failure paths below run before the array write, so a
     * refusal leaves the caller's array untouched. */
    if (!user_range_ok(fds_va, 16, 1)) return EFAULT;
    struct task *t = sched_current_task();
    int rslot = -1, wslot = -1;
    for (int fd = 3; fd < MAX_FDS; fd++) {
        if (!t->fds[fd]) {
            if (rslot < 0) rslot = fd;
            else { wslot = fd; break; }
        }
    }
    if (rslot < 0 || wslot < 0) return -1;

    uint64_t fl = fd_cli_save();
    struct pipe *pp = 0;
    for (int i = 0; i < PIPE_POOL_N; i++) {
        if (!pipe_pool[i].in_use) { pp = &pipe_pool[i]; break; }
    }
    if (pp) {
        pp->head = pp->tail = pp->count = 0;
        pp->readers = 1; pp->writers = 1; pp->in_use = 1;
    }
    fd_restore(fl);
    if (!pp) return -1;

    struct file *fr = desc_grab_raw();
    struct file *fw = fr ? desc_grab_raw() : 0;
    if (!fr || !fw) {
        if (fr) desc_return_raw(fr);
        fl = fd_cli_save(); pp->in_use = 0; fd_restore(fl);
        return -1;
    }
    fr->pipe = pp; fr->ops = &pipe_read_ops;  fr->flags = FILE_PIPE_R;
    fw->pipe = pp; fw->ops = &pipe_write_ops; fw->flags = FILE_PIPE_W;

    /* Caller's array first, then publish the slots. */
    int64_t *out = (int64_t *)fds_va;
    out[0] = rslot;
    out[1] = wslot;
    t->fds[rslot] = fr;
    t->fds[wslot] = fw;
    return 0;
}

/* SYS_WRITE: write(fd, buf, count) */
/* -----------------------------------------------------------------------
 * Syscall staging (Phase 20 inc.5 — the inc-001 audit's
 * adopted socket decision, landed as mechanism).
 *
 * stage_read / stage_write move fd data through the
 * CALLING task's own kernel bounce buffer
 * (task->stage) in chunks of at most sizeof(stage):
 * an fd op only ever sees a kernel pointer, never the
 * raw user pointer the old code passed straight
 * through (the audit's validate-then-use gap). The
 * full user range is still validated by sys_read /
 * sys_write BEFORE the first chunk, so a bad range
 * fails with EFAULT before any byte moves.
 *
 * Why per-task: the buffer is held across the op
 * call, and ops may block (console_read waits for a
 * key; file ops wait on ATA IRQ completion). A single
 * shared buffer would be corrupted by a second task
 * staging while the first is blocked; a per-task
 * buffer cannot be touched by anyone else, so
 * blocking is safe. This is the seam the Phase 20
 * socket ops use per attempt: they stage through the
 * same buffer and functions, so the syscall-layer
 * retry loop never revalidates and never holds a
 * user pointer across a yield.
 *
 * Composition rules (chosen to be byte-identical to
 * the old single call for every backend in the
 * tree): chunks stop at the first short transfer;
 * an error after a partial transfer returns the
 * partial count; an error on the first chunk
 * returns the error. A zero count makes one
 * zero-length op call on the stage buffer, exactly
 * the backend-visible behaviour of the old code.
 * ----------------------------------------------------------------------- */
static int64_t stage_read(struct file *f, uint64_t buf_va, uint64_t count)
{
    struct task *t = sched_current_task();
    if (count == 0)
        return f->ops->read(f, t->stage, 0);
    int64_t total = 0;
    while (total < (int64_t)count) {
        uint64_t chunk = count - (uint64_t)total;
        if (chunk > sizeof t->stage) chunk = sizeof t->stage;
        int64_t n = f->ops->read(f, t->stage, chunk);
        if (n < 0) return total > 0 ? total : n;
        if (n == 0) break;
        if (copy_to_user(buf_va + (uint64_t)total, t->stage,
                         (uint64_t)n) != 0)
            return total > 0 ? total : EFAULT;
        total += n;
        if (n < (int64_t)chunk) break;
    }
    return total;
}

static int64_t stage_write(struct file *f, uint64_t buf_va, uint64_t count)
{
    struct task *t = sched_current_task();
    if (count == 0)
        return f->ops->write(f, t->stage, 0);
    int64_t total = 0;
    while (total < (int64_t)count) {
        uint64_t chunk = count - (uint64_t)total;
        if (chunk > sizeof t->stage) chunk = sizeof t->stage;
        if (copy_from_user(t->stage, buf_va + (uint64_t)total,
                           chunk) != 0)
            return total > 0 ? total : EFAULT;
        int64_t n = f->ops->write(f, t->stage, chunk);
        if (n < 0) return total > 0 ? total : n;
        if (n == 0) break;
        total += n;
        if (n < (int64_t)chunk) break;
    }
    return total;
}

static int64_t sys_write(uint64_t fd, uint64_t buf, uint64_t count)
{
    /* Phase 17 inc.3: the whole buffer range must be
     * validated user memory before the fd op reads it. */
    if (!user_range_ok(buf, count, 0)) return EFAULT;
    struct file *f = fd_get(fd);
    if (!f || !f->ops->write) return -1;
    return stage_write(f, buf, count);
}

/* SYS_READ: read(fd, buf, count) */
static int64_t sys_read(uint64_t fd, uint64_t buf, uint64_t count)
{
    if (count == 0) return 0;
    /* Phase 17 inc.3: the whole buffer range must be
     * validated writable user memory before the fd op
     * fills it. */
    if (!user_range_ok(buf, count, 1)) return EFAULT;
    struct file *f = fd_get(fd);
    if (!f || !f->ops->read) return -1;
    return stage_read(f, buf, count);
}

/* SYS_EXIT: exit(status) */
static int64_t sys_exit(uint64_t status)
{
    /* Phase 18 inc.2: the exit code, the fd teardown and
     * sched_current_exit's mark-and-wake form one cli
     * section (the cli here covers the teardown;
     * sched_current_exit clis itself), so a concurrent
     * SYS_KILL cannot interleave with a half-torn-down
     * exit or overwrite the chosen code: on a single
     * core the killer can only run while this task is
     * scheduled out, which cannot happen mid-section. */
    __asm__ volatile("cli");
    struct task *cur = sched_current_task();
    cur->exit_code = (int32_t)status;
    fd_teardown_task(cur);
    sched_current_exit();
    for (;;) __asm__ volatile("hlt");
    __builtin_unreachable();
}

/* SYS_KILL: kill(pid, sig) -> 0 / -1 (Phase 18 inc.2;
 * inc.3 added the signal). The target collects
 * EXIT_SIGNAL_BASE + sig through SYS_WAIT. The signal
 * is validated FIRST, before any state is touched --
 * including before the self-kill branch, so an invalid
 * signal can never terminate anything, not even the
 * caller. No permission model: any task may kill any
 * user task; kernel tasks are refused inside
 * sched_kill_task. Self-kill is exit with the encoded
 * status, through the same cli + teardown discipline
 * as sys_exit. */
static int64_t sys_kill(uint64_t pid, uint64_t sig)
{
    if (sig != SIGINT && sig != SIGKILL && sig != SIGTERM)
        return -1;
    /* Group form (Phase 18 inc.4, POSIX encoding): a
     * negative pid targets the process group -pid.
     * pid == 0 is NOT special-cased (POSIX would mean
     * the caller's own group): it stays an ordinary
     * nonexistent pid and returns -1, so a stray
     * kill(0, sig) can never wipe out the caller's
     * group. If the caller belongs to the target
     * group it is signalled like any member, and the
     * call finishes through the exit path instead of
     * returning into a dead task. */
    if ((int64_t)pid < 0) {
        int rc = sched_kill_group((uint32_t)(-(int64_t)pid),
                                  (int)sig);
        if (rc == 0 && sched_current_task()->state == TASK_DEAD) {
            sched_current_exit();
            for (;;) __asm__ volatile("hlt");
        }
        return rc;
    }
    struct task *cur = sched_current_task();
    if (cur && (uint32_t)pid == cur->pid) {
        __asm__ volatile("cli");
        cur->exit_code = EXIT_SIGNAL_BASE + (int32_t)sig;
        fd_teardown_task(cur);
        sched_current_exit();
        for (;;) __asm__ volatile("hlt");
        __builtin_unreachable();
    }
    return sched_kill_task((uint32_t)pid, (int)sig);
}

/* SYS_GETPGID / SYS_SETPGID (Phase 18 inc.4): thin
 * wrappers; the rules live with the task table in
 * sched.c (sched_getpgid / sched_setpgid). */
static int64_t sys_getpgid(uint64_t pid)
{
    return sched_getpgid((uint32_t)pid);
}

static int64_t sys_setpgid(uint64_t pid, uint64_t pgid)
{
    return sched_setpgid((uint32_t)pid, (uint32_t)pgid);
}

/* SYS_SETFG (Phase 18 inc.5): record the console's
 * foreground process group for Ctrl-C delivery,
 * together with the caller's pid (the recorded setter
 * is spared by the delivery -- see sched.h). Any user
 * task may set it; in practice only the shell does.
 * pgid 0 is refused: group 0 is the kernel's, and a
 * foreground record pointing at it could only ever
 * be a bug. */
static int64_t sys_setfg(uint64_t pgid)
{
    if (pgid == 0) return -1;
    struct task *cur = sched_current_task();
    sched_fg_set((uint32_t)pgid, cur ? cur->pid : 0);
    return 0;
}

/* SYS_TRYWAIT (Phase 18 inc.6): the WNOHANG analogue
 * of SYS_WAIT, for the shell's prompt-time job
 * reaping. Returns the child's exit code if it is
 * DEAD (repeatable, like SYS_WAIT -- task slots are
 * never reaped), -2 (E_WOULDBLOCK) if it is still
 * running, and -1 if the pid is not the caller's
 * child. A single state read; no lock needed. */
static int64_t sys_trywait(uint64_t pid)
{
    struct task *cur = sched_current_task();
    struct task *t = sched_find_by_pid((uint32_t)pid);
    if (!cur || !t || t->parent_pid != cur->pid) return -1;
    if (t->state != TASK_DEAD) return -2;
    return t->exit_code;
}

/* SYS_SBRK: sbrk(increment)
 * Grows (or queries, if increment==0) the calling task's heap.
 * Returns the old break on success, -1 on failure (OOM).
 * Increment is treated as a signed value to allow shrinking too,
 * but we only support growth for now. */
/* Phase 20 inc.4: sbrk with the leaks closed.
 * Shrink now unmaps and frees the fully released
 * pages (before, it only moved the break and the
 * pages stayed allocated forever). Grow is
 * two-pass per chunk: count the unmapped pages,
 * refuse up front when the PMM cannot cover them
 * plus their page tables (a refused grow maps
 * nothing), then allocate skipping pages already
 * present (the demand window overlaps the heap
 * base). Pass 1 counts the unmapped pages over
 * the whole range and refuses before anything is
 * mapped when the PMM cannot cover them, so a
 * refused grow leaves the free count exactly
 * unchanged; pass 2 maps in chunks, recording
 * each VA so a mid-pass failure unmaps and frees
 * exactly what this call allocated — heap_end
 * unchanged, and a retry allocates the range
 * once, never twice. The record is a static
 * buffer: sbrk never blocks, so no second sbrk
 * can interleave with one in progress. */
#define SBRK_CHUNK 2048
static uint64_t sbrk_mapped[SBRK_CHUNK];

static int64_t sys_sbrk(uint64_t increment_u)
{
    struct task *t = sched_current_task();
    if (!t->cr3) return -1;   /* kernel tasks have no user heap */

    uint64_t old_break = t->heap_end;
    int64_t increment = (int64_t)increment_u;

    if (increment == 0)
        return (int64_t)old_break;

    uint64_t new_break = old_break + increment_u;

    /* Refuse a wrapped or out-of-user-range break. */
    if (increment > 0 &&
        (new_break <= old_break || new_break > 0x800000000000UL))
        return -1;
    if (increment < 0 &&
        (new_break >= old_break || new_break < t->heap_base))
        return -1;

    uint64_t page_start = (old_break + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);
    uint64_t page_end   = (new_break + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1);

    if (increment < 0) {
        /* Shrink: release every page fully above the
         * new break. The page containing the new
         * break (when unaligned) stays mapped. */
        for (uint64_t va = page_end; va < page_start; va += PAGE_SIZE) {
            uint64_t frame = vmm_virt_to_phys(t->cr3, va);
            if (frame) {
                vmm_unmap_page(va);
                pmm_free_page(frame);
            }
        }
        t->heap_end = new_break;
        return (int64_t)old_break;
    }

    /* Grow, pass 1: count the unmapped pages over
     * the WHOLE range and refuse up front when the
     * PMM cannot cover them plus their page tables.
     * A refused grow has mapped nothing, so the
     * free count and heap_end are both unchanged
     * (the inc.4 OOM contract). */
    uint64_t need = 0;
    for (uint64_t v = page_start; v < page_end; v += PAGE_SIZE)
        if (!vmm_virt_to_phys(t->cr3, v)) need++;
    if (need == 0) {
        t->heap_end = new_break;
        return (int64_t)old_break;
    }
    /* Data frames + the tables they can need (a PT
     * per 512 pages, a PD per 512 PTs, plus
     * boundary slack). */
    uint64_t tables = need / 512 + need / 262144 + 8;
    if ((uint64_t)pmm_free_count() < need + tables)
        return -1;

    /* Pass 2: map, in chunks (the chunk record is
     * the rollback list). Pass 1 makes a mid-pass
     * failure a shouldn't-happen; if one occurs
     * anyway (the table estimate ran dry), roll
     * back the current chunk from its record and
     * the earlier chunks by range walk — the only
     * pages in the range that can pre-date this
     * call are the demand window's first 16 pages
     * at the heap base, which the walk skips. */
    uint64_t va = page_start;
    while (va < page_end) {
        uint64_t chunk_end = va + (uint64_t)SBRK_CHUNK * PAGE_SIZE;
        if (chunk_end > page_end) chunk_end = page_end;
        uint64_t n_mapped = 0;
        for (uint64_t v = va; v < chunk_end; v += PAGE_SIZE) {
            if (vmm_virt_to_phys(t->cr3, v)) continue;
            uint64_t frame = pmm_alloc_page();
            if (!frame) goto grow_fail;
            /* Zero the frame (identity-mapped,
             * physical == virtual in kernel) */
            uint64_t *p = (uint64_t *)frame;
            for (int i = 0; i < 512; i++) p[i] = 0;
            vmm_map_page_in(t->cr3, frame, v,
                            PAGE_PRESENT | PAGE_RW | PAGE_USER);
            if (vmm_virt_to_phys(t->cr3, v) != frame) {
                /* The map itself failed (table OOM):
                 * the frame never landed. */
                pmm_free_page(frame);
                goto grow_fail;
            }
            sbrk_mapped[n_mapped++] = v;
            continue;
        grow_fail:
            for (uint64_t i = 0; i < n_mapped; i++) {
                uint64_t fr = vmm_virt_to_phys(t->cr3, sbrk_mapped[i]);
                vmm_unmap_page(sbrk_mapped[i]);
                if (fr) pmm_free_page(fr);
            }
            for (uint64_t v = page_start; v < va; v += PAGE_SIZE) {
                if (v < t->heap_base + 16 * PAGE_SIZE) continue;
                uint64_t fr = vmm_virt_to_phys(t->cr3, v);
                if (fr) {
                    vmm_unmap_page(v);
                    pmm_free_page(fr);
                }
            }
            return -1;
        }
        va = chunk_end;
    }

    t->heap_end = new_break;
    return (int64_t)old_break;
}

/* SYS_CLEAR: clear() — wipe the VGA screen and reset the cursor */
static int64_t sys_clear(void)
{
    vga_clear();
    return 0;
}

/* SYS_GETPID: getpid() — return the calling task's pid */
static int64_t sys_getpid(void)
{
    return (int64_t)sched_current_task()->pid;
}

/* SYS_WAIT: wait(pid) — block until child exits, return its exit code */
static int64_t sys_wait(uint64_t pid)
{
    return (int64_t)sched_wait_pid((uint32_t)pid);
}

/* SYS_EXEC: exec(name, cmdline) — load a named program from the VFS and run it.
 * arg1 = name virtual address (just the program name, looked up in VFS)
 * arg2 = cmdline virtual address (full command line including progname, or 0)
 * Returns the new task's pid, or -1 on error. */
static int64_t sys_exec_impl(uint64_t name_va, uint64_t cmdline_va,
                             const int64_t *pairs, int npairs)
{
    /* Phase 17 inc.3: name and cmdline are copied through
     * the validated layer into kernel buffers first (name
     * bounded by the filesystem name limit, cmdline by the
     * shell's line length); the rest of this handler works
     * on the kernel copies only. */
    char kname[64];
    if (copy_string_from_user(kname, name_va, sizeof kname) < 0)
        return EFAULT;
    char kcmd[256];
    const char *cmdline = kname;
    if (cmdline_va) {
        if (copy_string_from_user(kcmd, cmdline_va, sizeof kcmd) < 0)
            return EFAULT;
        cmdline = kcmd;
    }
    const char *name = kname;

    /* Phase 17 inc.5: validate EVERY inheritance pair before
     * the child exists and before any refcount moves: both
     * fds in range (the unsigned compare also refuses the
     * negative int64 values a crafted map can carry), the
     * parent slot open, no duplicate child target. Any
     * refusal leaves no child and no moved refcount. The
     * parent's table cannot change between here and the
     * install: only a task's own syscalls write its table,
     * the parent is inside this one, and the exec body's
     * file access goes through the VFS directly, never the
     * caller's fd table. */
    struct task *parent = sched_current_task();
    if (pairs) {
        for (int i = 0; i < npairs; i++) {
            uint64_t cfd = (uint64_t)pairs[2 * i];
            uint64_t pfd = (uint64_t)pairs[2 * i + 1];
            if (cfd >= MAX_FDS || pfd >= MAX_FDS) return -1;
            if (!parent->fds[pfd]) return -1;
            for (int j = 0; j < i; j++)
                if ((uint64_t)pairs[2 * j] == cfd) return -1;
        }
    }

    /* First try the VFS (ramfs + future disk) */
    vfs_node_t *node = vfs_open(name);
    if (!node) return -1;

    /* Read the entire file into a kernel buffer via kheap */
    uint64_t fsz = node->size;
    uint8_t *buf = (uint8_t *)kmalloc(fsz);
    if (!buf) { vfs_close(node); return -1; }
    vfs_read(node, 0, fsz, buf);
    vfs_close(node);

    elf_result_t er;
    int r = elf_load(buf, fsz, cmdline, &er);
    kfree(buf);
    if (r != 0) return -1;

    /* Create + parentage + inheritance install run with
     * interrupts off (saved-flags restore, the fd idiom).
     * user_task_create marks the child TASK_READY at once,
     * so without this window the child could be scheduled
     * and observe its default console table, or open files
     * into slots the install is about to overwrite.
     * Nothing inside the window blocks or enables
     * interrupts (user_task_create only kmallocs and writes
     * the task struct; desc_get on a validated live
     * description cannot fail and never allocates). A slot
     * the install displaces can only hold a FILE_STATIC
     * console description or NULL (fd_init_std installs
     * nothing else and the child has never run), so
     * displacement needs no desc_put. */
    uint64_t fl = fd_cli_save();
    uint32_t child_pid = user_task_create(name, er.cr3, er.entry, er.ustack);
    struct task *child = child_pid ? sched_find_by_pid(child_pid) : 0;
    if (child) {
        child->parent_pid = parent->pid;
        if (pairs) {
            for (int i = 0; i < npairs; i++) {
                int cfd = (int)pairs[2 * i];
                int pfd = (int)pairs[2 * i + 1];
                struct file *f = parent->fds[pfd];   /* re-read; validated */
                desc_get(f);
                child->fds[cfd] = f;
                child->fd_pinned &= (uint16_t)~(1u << cfd);
            }
        }
    }
    fd_restore(fl);
    if (!child) {
        /* Phase 20 inc.4: the load succeeded but no
         * task slot adopted the space — destroy it
         * rather than abandoning its frames. */
        vmm_destroy_address_space(er.cr3);
        return -1;
    }
    return (int64_t)child_pid;
}

/* SYS_EXEC: plain spawn, console-only child (unchanged). */
static int64_t sys_exec(uint64_t name_va, uint64_t cmdline_va)
{
    return sys_exec_impl(name_va, cmdline_va, 0, 0);
}

/* SYS_EXEC_INHERIT: spawn with a chosen subset of the
 * caller's fd slots installed in the child. arg3 points to
 * a user map: int64 count (0..MAX_FDS), then count pairs
 * {child_fd, parent_fd}. The map is copied in through the
 * Phase 17 inc.3 layer first (bad pointer -> EFAULT; a NULL
 * map is simply a bad pointer here - callers wanting no
 * inheritance use SYS_EXEC); count is taken only from the
 * kernel copy. Semantic refusals return -1 from
 * sys_exec_impl's validation, before any child exists. */
static int64_t sys_exec_inherit(uint64_t name_va, uint64_t cmdline_va,
                                uint64_t map_va)
{
    int64_t hdr;
    if (copy_from_user(&hdr, map_va, sizeof hdr) < 0)
        return EFAULT;
    if (hdr < 0 || hdr > MAX_FDS) return -1;
    int64_t pairs[MAX_FDS * 2];
    if (hdr > 0
            && copy_from_user(pairs,
                              map_va + sizeof hdr,
                              (uint64_t)hdr * 2 * sizeof(int64_t)) < 0)
        return EFAULT;
    return sys_exec_impl(name_va, cmdline_va, pairs, (int)hdr);
}

static int64_t fd_alloc(struct task *t, vfs_node_t *node)
{
    if (!node) return -1;
    /* Slot first (per-task state), then a pool description;
     * the pointer is published last, fully initialised. */
    int slot = -1;
    for (int fd = 3; fd < MAX_FDS; fd++) {
        if (!t->fds[fd]) { slot = fd; break; }
    }
    if (slot < 0) { vfs_close(node); return -1; }   /* table full */

    uint64_t fl = fd_cli_save();
    struct file *f = 0;
    for (int i = 0; i < FD_DESC_POOL; i++) {
        if (desc_pool[i].refcount == 0) { f = &desc_pool[i]; break; }
    }
    if (f) {
        f->node     = node;
        f->ops      = &file_ops;
        f->offset   = 0;
        f->flags    = 0;
        f->refcount = 1;
        t->fds[slot] = f;
    }
    fd_restore(fl);
    if (!f) { vfs_close(node); return -1; }         /* pool empty */
    return (int64_t)slot;
}

/* SYS_OPEN: open(path) -> fd, or -1 on not-found / table full */
static int64_t sys_open(uint64_t path_va)
{
    char kpath[64];
    if (copy_string_from_user(kpath, path_va, sizeof kpath) < 0)
        return EFAULT;
    const char *path = kpath;
    vfs_node_t *node = vfs_open(path);
    if (!node) return -1;
    return fd_alloc(sched_current_task(), node);
}

/* SYS_FCREATE: fcreate(path) -> fd (Phase 6 inc.3). Creates the
 * file if needed, truncates it if it exists. */
static int64_t sys_fcreate(uint64_t path_va)
{
    char kpath[64];
    if (copy_string_from_user(kpath, path_va, sizeof kpath) < 0)
        return EFAULT;
    const char *path = kpath;
    vfs_node_t *node = vfs_create(path);
    if (!node) return -1;
    return fd_alloc(sched_current_task(), node);
}

/* SYS_CLOSE: close(fd) -> 0 or -1. Refuses pinned slots
 * (the fresh console fds 0/1/2, as closing them has always
 * failed) and free slots; anything else is released through
 * fd_release, so the backend close runs only when the last
 * alias closes. A console ALIAS (an unpinned slot pointing
 * at a console description) closes fine: it just unlinks. */
static int64_t sys_close(uint64_t fd_u)
{
    int fd = (int)fd_u;
    if (fd < 0 || fd >= MAX_FDS) return -1;
    struct task *t = sched_current_task();
    if (!t->fds[fd]) return -1;
    if (t->fd_pinned & (1u << fd)) return -1;
    fd_release(t, fd);
    return 0;
}

/* SYS_DUP2: dup2(oldfd, newfd) -> newfd or -1 (Phase 14
 * inc.2). Both slots end up pointing at oldfd's description:
 * one offset, backend close at the last release. A displaced
 * newfd is released first (bypassing the pin, which is what
 * makes dup2 over fd 1 usable for redirection). */
static int64_t sys_dup2(uint64_t oldfd, uint64_t newfd)
{
    if (oldfd >= MAX_FDS || newfd >= MAX_FDS) return -1;
    struct task *t = sched_current_task();
    struct file *f = t->fds[oldfd];
    if (!f) return -1;
    if (oldfd == newfd) return (int64_t)newfd;
    desc_get(f);                 /* the new alias's ref first */
    fd_release(t, (int)newfd);   /* then displace the old one */
    t->fds[newfd] = f;
    return (int64_t)newfd;
}

/* SYS_READDIR: readdir(index, name_buf) -> 0 or -1 */
static int64_t sys_readdir(uint64_t index, uint64_t name_buf_va)
{
    /* Phase 17 inc.3: the name buffer (VFS_NAME_MAX bytes,
     * written by the callee) must be validated user memory. */
    if (!user_range_ok(name_buf_va, VFS_NAME_MAX, 1)) return EFAULT;
    return (int64_t)vfs_readdir((uint32_t)index, (char *)name_buf_va);
}

/* SYS_TIME: time(buf) — write current RTC time into caller's struct */
static int64_t sys_time(uint64_t buf_va)
{
    /* Phase 21 inc.2: this handler previously had
     * NO check of any kind (not even NULL) and
     * wrote through the raw pointer. Validate the
     * full extent, fill a kernel struct, copy out
     * whole. NULL/bad -> EFAULT (the handler has
     * no -1 arg path of its own). */
    if (!user_range_ok(buf_va, sizeof(rtc_time_t), 1))
        return EFAULT;
    rtc_time_t t;
    rtc_read(&t);
    if (copy_to_user(buf_va, &t, sizeof t) != 0) return EFAULT;
    return 0;
}

/* SYS_TELEMETRY: telemetry(buf_va, max_tasks)
 * Copies up to max_tasks task_stat_t records into the caller's buffer.
 * Returns the number of records written, or -1 on bad args. */
static int64_t sys_telemetry(uint64_t buf_va, uint64_t max_tasks)
{
    if (!buf_va || max_tasks == 0 || max_tasks > MAX_TASKS)
        return -1;
    /* Phase 21 inc.2: validate the full extent,
     * fill the caller's stage (56 x 32 = 1792 <=
     * 4096), copy out whole. */
    if (!user_range_ok(buf_va,
                       max_tasks * sizeof(task_stat_t), 1))
        return EFAULT;
    struct task *t = sched_current_task();
    int n = sched_get_stats((task_stat_t *)t->stage,
                            (int)max_tasks);
    if (n > 0 && copy_to_user(buf_va, t->stage,
                 (uint64_t)n * sizeof(task_stat_t)) != 0)
        return EFAULT;
    return (int64_t)n;
}

/* SYS_SETPOLICY: setpolicy(index) — swap the active scheduling policy.
 * index 0 = round-robin, 1 = weighted-fair, 2 = learned.
 * Returns 0 on success, -1 if the index is unknown. */
static int64_t sys_setpolicy(uint64_t index)
{
    switch (index) {
    case SCHED_POLICY_RR:
        sched_set_policy(0);  /* NULL reverts to built-in round-robin */
        return 0;
    case SCHED_POLICY_WF:
        sched_set_policy(&wf_policy);
        return 0;
    case SCHED_POLICY_ML:
        sched_set_policy(&ml_policy);
        return 0;
    default:
        return -1;
    }
}

/* SYS_TELEMETRY_DRAIN: telemetry_drain(buf_va, max_records)
 * Copies up to max_records switch_record entries (oldest first) into the
 * caller's buffer and clears the trace ring.
 * Returns the number of records written, or -1 on bad args. */
static int64_t sys_telemetry_drain(uint64_t buf_va, uint64_t max_records)
{
    if (max_records == 0 || max_records > 1024)
        return -1;
    /* Phase 20 inc.5: validate the full extent BEFORE
     * the drain touches the ring (a drain clears what
     * it copies — a refused call must clear nothing),
     * then stage through the caller's bounce buffer in
     * chunks of 3 records (3 x 1304 <= 4096). NULL and
     * bad ranges return EFAULT, the standing
     * convention. */
    if (!user_range_ok(buf_va,
                       max_records * sizeof(struct switch_record), 1))
        return EFAULT;
    struct task *t = sched_current_task();
    int64_t total = 0;
    while (total < (int64_t)max_records) {
        int64_t want = (int64_t)max_records - total;
        int chunk = want > 3 ? 3 : (int)want;
        int n = sched_trace_drain((struct switch_record *)t->stage, chunk);
        if (n <= 0) break;
        if (copy_to_user(buf_va + (uint64_t)total * sizeof(struct switch_record),
                         t->stage,
                         (uint64_t)n * sizeof(struct switch_record)) != 0)
            return EFAULT;
        total += n;
        if (n < chunk) break;
    }
    return total;
}

/* SYS_PF_DRAIN: pf_drain(buf_va, max_records)
 * Copies up to max_records pf_record entries (oldest first) into the
 * caller's buffer and clears the fault trace ring.
 * Returns the number of records written, or -1 on bad args. */
static int64_t sys_pf_drain(uint64_t buf_va, uint64_t max_records)
{
    if (max_records == 0 || max_records > 1024)
        return -1;
    /* Phase 20 inc.5: same conversion as
     * sys_telemetry_drain — full-extent validation
     * before the ring is touched, staged out through
     * the caller's bounce buffer (128 records of 32
     * bytes per chunk). */
    if (!user_range_ok(buf_va,
                       max_records * sizeof(struct pf_record), 1))
        return EFAULT;
    struct task *t = sched_current_task();
    int64_t total = 0;
    while (total < (int64_t)max_records) {
        int64_t want = (int64_t)max_records - total;
        int chunk = want > 128 ? 128 : (int)want;
        int n = pf_trace_drain((struct pf_record *)t->stage, chunk);
        if (n <= 0) break;
        if (copy_to_user(buf_va + (uint64_t)total * sizeof(struct pf_record),
                         t->stage,
                         (uint64_t)n * sizeof(struct pf_record)) != 0)
            return EFAULT;
        total += n;
        if (n < chunk) break;
    }
    return total;
}

/* SYS_PF_SETPOLICY: pf_setpolicy(index) -> 0 or -1.
 * Index 0 = FIFO, 1 = learned. */
static int64_t sys_pf_setpolicy(uint64_t index)
{
    if (index == 0) { pf_set_policy(&pf_policy_fifo); return 0; }
    if (index == 1) { pf_set_policy(&pf_policy_learned); return 0; }
    return -1;
}

/* SYS_IO_DRAIN: io_drain(buf_va, max_records)
 * Copies up to max_records io_record entries (oldest first) into the
 * caller's buffer and clears the I/O trace ring.
 * Returns the number of records written, or -1 on bad args. */
static int64_t sys_io_drain(uint64_t buf_va, uint64_t max_records)
{
    if (!buf_va || max_records == 0 || max_records > 1024)
        return -1;
    /* Phase 21 inc.2: validate the full extent
     * BEFORE the drain touches the ring (a refused
     * call clears nothing), then stage through
     * the caller's bounce buffer in chunks, the
     * sys_telemetry_drain shape. */
    if (!user_range_ok(buf_va,
                       max_records * sizeof(struct io_record), 1))
        return EFAULT;
    struct task *t = sched_current_task();
    int64_t total = 0;
    while (total < (int64_t)max_records) {
        int64_t want = (int64_t)max_records - total;
        int chunk = (int)(sizeof(t->stage) / sizeof(struct io_record));
        if (want < chunk) chunk = (int)want;
        int n = io_trace_drain((struct io_record *)t->stage, chunk);
        if (n <= 0) break;
        if (copy_to_user(buf_va + (uint64_t)total * sizeof(struct io_record),
                         t->stage,
                         (uint64_t)n * sizeof(struct io_record)) != 0)
            return EFAULT;
        total += n;
        if (n < chunk) break;
    }
    return total;
}

/* SYS_BCACHE_STAT: bcache_stat(hits_va, misses_va)
 * Writes cache hit/miss counters to userspace. Returns 0,
 * -1 on NULL hits/misses, or EFAULT on a bad range. */
static int64_t sys_bcache_stat(uint64_t hits_va, uint64_t misses_va,
                               uint64_t dirty_va)
{
    if (!hits_va || !misses_va)
        return -1;
    /* Phase 21 inc.2: validate ALL THREE pointers
     * (the optional dirty included) before writing
     * any of them - all-or-nothing, so a refused
     * call writes nothing. */
    if (!user_range_ok(hits_va, sizeof(uint64_t), 1) ||
        !user_range_ok(misses_va, sizeof(uint64_t), 1) ||
        (dirty_va && !user_range_ok(dirty_va, sizeof(uint64_t), 1)))
        return EFAULT;
    uint64_t h = bcache_hits();
    uint64_t m = bcache_misses();
    if (copy_to_user(hits_va, &h, sizeof h) != 0) return EFAULT;
    if (copy_to_user(misses_va, &m, sizeof m) != 0) return EFAULT;
    if (dirty_va) {
        uint64_t d = bcache_dirty_count();
        if (copy_to_user(dirty_va, &d, sizeof d) != 0) return EFAULT;
    }
    return 0;
}

/* SYS_NETSTAT (Phase 7): fill the caller's netstat struct. */
struct netstat_out {
    uint8_t  mac[6];
    uint8_t  present;
    uint8_t  link;
    uint64_t rx_frames;
    uint64_t tx_frames;
    uint32_t arp_rx;
    uint32_t arp_tx;
    uint32_t icmp_rx;
    uint32_t icmp_tx;
    uint32_t udp_rx;
    uint32_t udp_tx;
    uint32_t irq_rx;
    uint8_t  ip[4];
    uint8_t  gw[4];
    uint32_t bad_cksum;
    uint32_t frag_drop;   /* Phase 21 inc.4: appended, offsets unchanged */
};

static int64_t sys_netstat(uint64_t out_va)
{
    /* Filled in a kernel struct and copied out once
     * (Phase 19 inc.2): no user memory is written
     * directly. A bad out range is EFAULT. */
    struct netstat_out o;
    o.present = (uint8_t)e1000_present();
    o.link    = (uint8_t)e1000_link_up();
    o.mac[0] = o.mac[1] = o.mac[2] = 0;
    o.mac[3] = o.mac[4] = o.mac[5] = 0;
    if (o.present) e1000_mac_addr(o.mac);
    e1000_stats(&o.rx_frames, &o.tx_frames);
    net_stack_stats(&o.arp_rx, &o.arp_tx, &o.icmp_rx, &o.icmp_tx,
                    &o.udp_rx, &o.udp_tx, &o.bad_cksum, &o.frag_drop);
    o.irq_rx = e1000_rx_irqs();
    net_our_ip(o.ip);
    net_gateway(o.gw);
    if (copy_to_user(out_va, &o, sizeof(o))) return EFAULT;
    return 0;
}

/* SYS_NETSEND (Phase 7): send the fixed test frame. */
static int64_t sys_netsend(void)
{
    return e1000_send_hello();
}

/* Resolve an on-link (or gateway) IP to a MAC via ARP, blocking
 * in 100 ms slices for up to ~3 s. 1 on success. */
static int resolve_mac(const uint8_t *ip, uint8_t mac[6])
{
    if (net_arp_lookup(ip, mac))
        return 1;
    net_arp_request(ip);
    for (int i = 0; i < 30; i++) {
        sched_block_current((uint64_t)timer_ticks() + 10);
        if (net_arp_lookup(ip, mac))
            return 1;
    }
    return 0;
}

/* SYS_PING (Phase 7): resolve ARP if needed, send an ICMP echo
 * request and block (in 100 ms slices) for the reply. Returns
 * the round-trip time in timer ticks (10 ms each) or -1. */
static int64_t sys_ping(uint64_t ip_va, uint64_t seq)
{
    /* The destination is copied in before any
     * network action (Phase 19 inc.2): a bad ip
     * pointer is EFAULT and no ARP or ICMP frame
     * is emitted for the refused call. */
    uint8_t ip[4];
    if (copy_from_user(ip, ip_va, 4)) return EFAULT;
    uint8_t hop[4];
    net_route_ip(ip, hop);
    uint8_t mac[6];
    if (!resolve_mac(hop, mac))
        return -1;
    if (net_ping_send(ip, mac, (uint16_t)seq) != 0) return -1;
    for (int i = 0; i < 30; i++) {
        uint32_t rtt = 0;
        if (net_ping_result(&rtt) == 1) return (int64_t)rtt;
        sched_block_current((uint64_t)timer_ticks() + 10);
    }
    return -1;
}

/* SYS_DHCP (Phase 8): run the DHCP exchange, blocking in 100 ms
 * slices while the RX task collects the OFFER/ACK. On success
 * fills the caller's dhcp_out and returns 0. */
struct dhcp_out {
    uint8_t ip[4];
    uint8_t gw[4];
    uint8_t mask[4];
    uint8_t dns[4];
    uint32_t lease_secs;
    uint32_t renewals;
};

static int64_t sys_dhcp(uint64_t out_va)
{
    /* The out range is validated BEFORE the
     * exchange starts (Phase 19 inc.2): a bad
     * pointer is EFAULT and no DHCP packet is
     * emitted. The result is staged in a kernel
     * struct and copied out on success. */
    if (!user_range_ok(out_va, sizeof(struct dhcp_out), 1))
        return EFAULT;
    net_dhcp_start();
    int offered = 0;
    for (int i = 0; i < 40 && !offered; i++) {
        if (net_dhcp_have_offer()) { offered = 1; break; }
        sched_block_current((uint64_t)timer_ticks() + 10);
    }
    if (!offered) return -1;
    net_dhcp_request();
    for (int i = 0; i < 40; i++) {
        int st = net_dhcp_state();
        if (st == 3) {
            struct dhcp_out o;
            net_dhcp_info(o.ip, o.gw, o.mask, o.dns,
                          &o.lease_secs, &o.renewals);
            if (copy_to_user(out_va, &o, sizeof(o)))
                return EFAULT;
            return 0;
        }
        if (st < 0) return -1;
        sched_block_current((uint64_t)timer_ticks() + 10);
    }
    return -1;
}

/* SYS_NSLOOKUP (Phase 9): resolve a DNS name to an IPv4 address.
 * Server: arg2 pointer to 4 bytes, or 0 for the DHCP-learned
 * server. Blocks in 100 ms slices for up to ~4 s. */
static int64_t sys_nslookup(uint64_t name_va, uint64_t server_va,
                            uint64_t out_va)
{
    /* Every user range is copied in or validated
     * before any network action (Phase 19 inc.2):
     * the name via copy_string_from_user, the
     * explicit server via copy_from_user, and the
     * out range validated up front; the answer is
     * staged in a kernel buffer and copied out on
     * success. Bad ranges are EFAULT. */
    char name[128];
    long nl = copy_string_from_user(name, name_va, sizeof(name));
    if (nl == EFAULT) return EFAULT;
    if (nl == 0) return -1;
    uint8_t server[4];
    if (server_va) {
        if (copy_from_user(server, server_va, 4)) return EFAULT;
    } else {
        net_dns_server(server);
    }
    int zero = 1;
    for (int k = 0; k < 4; k++) if (server[k]) zero = 0;
    if (zero) return -1;
    if (!user_range_ok(out_va, 4, 1)) return EFAULT;
    uint8_t hop[4];
    net_route_ip(server, hop);
    uint8_t mac[6];
    if (!resolve_mac(hop, mac)) return -1;
    if (net_dns_begin(name, server, mac) != 0) return -1;
    uint8_t out[4];
    for (int j = 0; j < 40; j++) {
        int r = net_dns_poll(out);
        if (r == 1) {
            if (copy_to_user(out_va, out, 4)) return EFAULT;
            return 0;
        }
        if (r == -4) return -4;   /* NXDOMAIN (Phase 19 inc.4) */
        if (r == -5) return -5;   /* no record at the chain's end */
        if (r < 0) return -1;
        sched_block_current((uint64_t)timer_ticks() + 10);
    }
    return -6;   /* timeout: the ~4 s budget covers the whole chain */
}

/* SYS_DNSQUERY (Phase 19 inc.5): one DNS string
 * query (TXT 16, MX 15, CNAME 5). EFAULT-safe from
 * birth, in the inc.2 pattern: the args struct,
 * the name and the server are copied in and the
 * out range is validated for the full cap BEFORE
 * any resolver state is touched or any packet is
 * sent; an unsupported qtype returns -1 just as
 * early. The formatted string is staged in a
 * kernel buffer and copied out whole, only on
 * success: a result that does not fit cap returns
 * -1 with out untouched. Outcomes mirror
 * SYS_NSLOOKUP (0 is replaced by the string
 * length): length, EFAULT, -4 NXDOMAIN, -5 no
 * record, -6 timeout, -1 other. */
struct dnsquery_args {
    long qtype;
    char *out;
    long cap;
};

/* SYS_DFPROBE (Phase 20 inc.2): the deliberate double
 * fault for the #DF/IST proof. df_probe_trigger (in
 * exc_stubs.S) points RSP at a non-canonical address and
 * raises #DE; delivering #DE must push the frame onto
 * that stack, the push faults, and a fault during
 * exception delivery is a double fault, delivered on
 * IST1 to double_fault_handler, which prints and halts.
 * Never returns. */
extern void df_probe_trigger(void);
static int64_t sys_dfprobe(void)
{
    df_probe_trigger();
    return 0;   /* unreachable: the #DF handler halts */
}

static int64_t sys_dnsquery(uint64_t name_va, uint64_t server_va,
                            uint64_t args_va)
{
    struct dnsquery_args a;
    if (copy_from_user(&a, args_va, sizeof(a))) return EFAULT;
    char name[128];
    long nl = copy_string_from_user(name, name_va, sizeof(name));
    if (nl == EFAULT) return EFAULT;
    if (nl == 0) return -1;
    if (a.qtype != 16 && a.qtype != 15 && a.qtype != 5) return -1;
    if (a.cap < 1) return -1;   /* nothing fits, not even "" + NUL */
    if (!user_range_ok((uint64_t)(uintptr_t)a.out, (uint64_t)a.cap, 1))
        return EFAULT;
    uint8_t server[4];
    if (server_va) {
        if (copy_from_user(server, server_va, 4)) return EFAULT;
    } else {
        net_dns_server(server);
    }
    int zero = 1;
    for (int k = 0; k < 4; k++) if (server[k]) zero = 0;
    if (zero) return -1;
    uint8_t hop[4];
    net_route_ip(server, hop);
    uint8_t mac[6];
    if (!resolve_mac(hop, mac)) return -1;
    if (net_dns_str_begin(name, server, mac, (uint16_t)a.qtype) != 0)
        return -1;
    static char kbuf[2048];
    for (int j = 0; j < 40; j++) {
        int r = net_dns_str_poll(kbuf, sizeof(kbuf));
        if (r == 1) {
            long len = 0;
            while (len < (long)sizeof(kbuf) && kbuf[len]) len++;
            if (len + 1 > a.cap) return -1;   /* write nothing */
            if (copy_to_user((uint64_t)(uintptr_t)a.out, kbuf,
                             (uint64_t)(len + 1)))
                return EFAULT;
            return len;
        }
        if (r == -4) return -4;
        if (r == -5) return -5;
        if (r < 0) return -1;
        sched_block_current((uint64_t)timer_ticks() + 10);
    }
    return -6;
}

struct tcpaccept_out {
    uint8_t ip[4];
    uint16_t port;
    uint16_t _pad;
};

/* UDP socket fds (Phase 20 inc.7): SYS_SOCKET /
 * SYS_BIND / SYS_SENDTO / SYS_RECVFROM. A socket is
 * a FILE_SOCKET description whose net.c socket id
 * lives in f->sock; the per-socket queue and port
 * live in net.c's socket table. SYS_UDPSEND /
 * SYS_UDPRECV (Phase 19 inc.3) are RETIRED: their
 * dispatch cases return the tree's ENOSYS shape
 * (-1, the dispatch default) by name below.
 * All four handlers are EFAULT-safe from birth on
 * the inc-002 pattern: every user range is copied
 * in or validated BEFORE any network action or
 * state change, so a refused call emits nothing
 * and binds nothing; payload data moves through
 * the caller's per-task staging buffer (inc.5)
 * per attempt, so the recvfrom retry loop never
 * holds a user pointer across a yield. */
static int64_t sock_desc_close(struct file *f)
{
    net_sock_close(f->sock);
    return 0;
}
static const struct fd_ops socket_ops = {
    .read = 0, .write = 0, .close = sock_desc_close
};

/* TCP stream sockets (Phase 20 inc.8): the fd ops
 * below run in the syscall path over the inc.5
 * staging seam (their buf is the caller's kernel
 * stage buffer, never a user pointer), and they
 * implement the round-3 blocking rule themselves:
 * on an empty receive queue / a busy tx slot a
 * blocking description sleeps in 10-tick slices
 * and retries (the inc.6 RX loop drives input
 * and retransmits meanwhile), while a NONBLOCK
 * description gets E_WOULDBLOCK at once. Read
 * returns buffered data first, then -1 on the
 * connection error flag (a reset), then 0 (EOF)
 * once the peer's FIN has drained. Write returns
 * the bytes queued (at most one segment; the
 * staging seam's short-transfer rule lets the
 * caller stream the rest), and -1 on a reset or
 * unconnected socket: there is no SIGPIPE
 * machinery in the tree to raise, so the write
 * simply fails, the same -1 the bespoke path
 * used. Close sends FIN (net_tcp_conn_close_idx)
 * at the last alias via desc_put, as the fd
 * model requires. */
static int64_t tcp_op_read(struct file *f, uint8_t *buf, uint64_t count)
{
    if (count == 0) return 0;
    for (;;) {
        if (f->sock < 0) return -1;
        int n = net_tcp_conn_recv_idx(f->sock, buf, (uint32_t)count);
        if (n > 0) return n;
        if (net_tcp_conn_error_idx(f->sock)) return -1;
        if (net_tcp_conn_eof_idx(f->sock)) return 0;
        if (f->nonblock) return E_WOULDBLOCK;
        sched_block_current((uint64_t)timer_ticks() + 10);
    }
}

static int64_t tcp_op_write(struct file *f, const uint8_t *buf,
                            uint64_t count)
{
    if (count == 0) return 0;
    for (;;) {
        if (f->sock < 0) return -1;
        int n = net_tcp_conn_send_idx(f->sock, buf, (uint32_t)count);
        if (n >= 0) return n;
        if (n != -2) return -1;
        if (f->nonblock) return E_WOULDBLOCK;
        sched_block_current((uint64_t)timer_ticks() + 10);
    }
}

static int64_t tcp_desc_close(struct file *f)
{
    if (f->flags & FILE_LISTEN) {
        /* Listener close (Phase 20 inc.9): an explicit
         * close resets and frees every queued-but-
         * unaccepted connection with the listener
         * slot. On owner DEATH (fd teardown) the queued
         * connections are only detached instead: the
         * inc.6 orphan semantics keep a half-open slot
         * retransmitting from the RX task until
         * SYN_RCVD expiry cleans it up. */
        if (fd_teardown_depth > 0)
            net_tcp_listener_detach_idx(f->sock);
        else
            net_tcp_listener_close_idx(f->sock);
        return 0;
    }
    if (f->sock >= 0) net_tcp_conn_close_idx(f->sock);
    return 0;
}
static const struct fd_ops tcp_socket_ops = {
    .read = tcp_op_read, .write = tcp_op_write, .close = tcp_desc_close
};

/* SYS_LISTEN / SYS_ACCEPT (Phase 20 inc.9): the
 * fd-shaped TCP server surface. listen marks a bound
 * stream socket as a listener owning a LISTEN slot in
 * tcp_conns[]; accept claims the oldest queued
 * connection for a NEW description (its own fd) and
 * optionally reports the peer through out (validated
 * BEFORE a connection is claimed, so a refused accept
 * allocates nothing). Blocking accept sleeps in
 * 10-tick slices at the syscall layer; a non-blocking
 * listener's empty queue returns E_WOULDBLOCK. */
static int64_t sys_listen(uint64_t fd, uint64_t backlog)
{
    struct file *f = fd_get(fd);
    if (!f || !(f->flags & FILE_SOCKET)
        || !(f->flags & FILE_STREAM)) return -1;
    if (f->flags & FILE_LISTEN) return -1;
    if (f->sock >= 0) return -1;          /* connected */
    if (f->bound_port == 0) return -1;    /* unbound */
    int idx = net_tcp_listen_idx(f->bound_port, (int)backlog);
    if (idx < 0) return -1;               /* table full */
    f->sock = idx;
    f->flags |= FILE_LISTEN;
    return 0;
}

static int64_t sys_accept(uint64_t fd, uint64_t out_va)
{
    struct file *f = fd_get(fd);
    if (!f || !(f->flags & FILE_LISTEN)) return -1;
    struct task *t = sched_current_task();
    for (;;) {
        if (out_va != 0
            && !user_range_ok(out_va,
                              sizeof(struct tcpaccept_out), 1))
            return EFAULT;
        int idx = net_tcp_accept_idx(f->sock);
        if (idx >= 0) {
            int slot = -1;
            for (int s = 3; s < MAX_FDS; s++)
                if (!t->fds[s]) { slot = s; break; }
            struct file *nf = slot >= 0 ? desc_grab_raw() : 0;
            if (!nf) {
                /* No fd room: hand the connection back
                 * to the queue unowned. */
                net_tcp_conn_unown_idx(idx);
                return -1;
            }
            nf->ops = &tcp_socket_ops;
            nf->flags = FILE_SOCKET | FILE_STREAM;
            nf->sock = idx;
            /* The accepted description starts BLOCKING
             * even on a non-blocking listener: NONBLOCK
             * is a creation-time property of socket(),
             * not inherited through accept (Linux
             * semantics) - a polling builtin's accepted
             * fd must still read/write blocking. */
            nf->nonblock = 0;
            t->fds[slot] = nf;
            if (out_va != 0) {
                struct tcpaccept_out o;
                net_tcp_conn_peer_idx(idx, o.ip, &o.port);
                if (copy_to_user(out_va, &o, sizeof(o))) {
                    /* The fd is installed and owns the
                     * connection; only the report failed. */
                    return EFAULT;
                }
            }
            return slot;
        }
        if (f->nonblock) return E_WOULDBLOCK;
        sched_block_current((uint64_t)timer_ticks() + 10);
    }
}



/* SYS_CONNECT: claims a tcp_conns[] slot and
 * sends the SYN (net_tcp_connect_idx), then, for
 * a blocking description, sleeps in 10-tick
 * slices until the connection is ESTABLISHED
 * (the bespoke connect wait's 50-slice bound) or
 * the error flag lands. A refused or timed-out
 * connect aborts the slot and leaves the fd
 * unconnected, so the caller may retry. A
 * NONBLOCK description gets the slot attached
 * and E_WOULDBLOCK while the handshake is in
 * flight; it completes in the background and
 * later reads/writes observe it. Table-full is
 * the tree's plain -1 (no distinct errno exists
 * in this tree's convention). */
static int64_t sys_connect(uint64_t fd, uint64_t ip_va, uint64_t args_va)
{
    struct file *f = fd_get(fd);
    if (!f || !(f->flags & FILE_SOCKET) || !(f->flags & FILE_STREAM))
        return -1;
    if (f->sock >= 0) return -1;
    uint8_t ip[4];
    if (copy_from_user(ip, ip_va, 4)) return EFAULT;
    struct connect_args a;
    if (copy_from_user(&a, args_va, sizeof(a))) return EFAULT;
    if (a.port == 0) return -1;
    uint8_t hop[4];
    net_route_ip(ip, hop);
    uint8_t mac[6];
    if (!resolve_mac(hop, mac)) return -1;
    int idx = net_tcp_connect_idx(ip, mac, a.port);
    if (idx < 0) return -1;
    if (f->nonblock) {
        f->sock = idx;
        return net_tcp_conn_state_idx(idx) == NET_TCP_ESTABLISHED
               ? 0 : E_WOULDBLOCK;
    }
    for (int i = 0; i < 50; i++) {
        if (net_tcp_conn_state_idx(idx) == NET_TCP_ESTABLISHED) {
            f->sock = idx;
            return 0;
        }
        if (net_tcp_conn_error_idx(idx)) {
            net_tcp_conn_abort_idx(idx);
            return -1;
        }
        sched_block_current((uint64_t)timer_ticks() + 10);
    }
    net_tcp_conn_abort_idx(idx);
    return -1;
}

static int64_t sys_socket(uint64_t domain, uint64_t type,
                          uint64_t protocol)
{
    if (domain != AF_INET) return -1;
    if (protocol != 0) return -1;
    if (type & ~(uint64_t)(SOCK_STREAM | SOCK_DGRAM | SOCK_NONBLOCK))
        return -1;
    uint64_t base = type & (SOCK_STREAM | SOCK_DGRAM);
    if (base != SOCK_STREAM && base != SOCK_DGRAM) return -1;
    struct task *t = sched_current_task();
    int slot = -1;
    for (int fd = 3; fd < MAX_FDS; fd++)
        if (!t->fds[fd]) { slot = fd; break; }
    if (slot < 0) return -1;
    struct file *f = desc_grab_raw();
    if (!f) return -1;
    f->nonblock = (type & SOCK_NONBLOCK) ? 1 : 0;
    if (base == SOCK_DGRAM) {
        int id = net_sock_alloc();
        if (id < 0) { desc_return_raw(f); return -1; }
        f->sock = id;
        f->ops = &socket_ops;
        f->flags = FILE_SOCKET;
    } else {
        /* Stream socket: no connection yet (f->sock
         * -1); SYS_CONNECT claims a tcp_conns[]
         * slot for it. */
        f->sock = -1;
        f->ops = &tcp_socket_ops;
        f->flags = FILE_SOCKET | FILE_STREAM;
    }
    t->fds[slot] = f;
    return slot;
}

static int64_t sys_bind(uint64_t fd, uint64_t port)
{
    struct file *f = fd_get(fd);
    if (!f || !(f->flags & FILE_SOCKET)) return -1;
    if (port == 0 || port > 65535) return -1;
    if (f->flags & FILE_STREAM) {
        /* Stream bind (Phase 20 inc.9): the port is
         * recorded on the description for SYS_LISTEN;
         * no net state is claimed until listen. Refused:
         * already bound, already connected/listening,
         * or another listener holds the port. */
        if (f->bound_port != 0 || f->sock >= 0) return -1;
        if (net_tcp_port_listened((uint16_t)port)) return -1;
        f->bound_port = (uint16_t)port;
        return 0;
    }
    return net_sock_bind(f->sock, (uint16_t)port);
}

/* sendto never blocks in this step: the transmit
 * path (route, ARP, one frame out) either completes
 * or fails immediately, exactly as SYS_UDPSEND did;
 * there is no send queue to wait on. */
static int64_t sys_sendto(uint64_t fd, uint64_t ip_va, uint64_t args_va)
{
    struct file *f = fd_get(fd);
    if (!f || !(f->flags & FILE_SOCKET)) return -1;
    uint8_t ip[4];
    if (copy_from_user(ip, ip_va, 4)) return EFAULT;
    struct sendto_args a;
    if (copy_from_user(&a, args_va, sizeof(a))) return EFAULT;
    if (!a.data || a.len == 0 || a.len > 1024 || a.dst_port == 0)
        return -1;
    struct task *t = sched_current_task();
    if (copy_from_user(t->stage, (uint64_t)a.data, a.len))
        return EFAULT;
    uint8_t hop[4];
    net_route_ip(ip, hop);
    uint8_t mac[6];
    if (!resolve_mac(hop, mac)) return -1;
    if (net_sock_send(f->sock, ip, mac, a.dst_port, t->stage,
                      (uint16_t)a.len) != 0)
        return -1;
    return (int64_t)a.len;
}

/* Blocking at the syscall layer (round-3 rule): the
 * loop dequeues through the staging buffer, and on
 * an empty queue either returns E_WOULDBLOCK at
 * once (a SOCK_NONBLOCK description) or blocks in
 * 10-tick slices and retries. The inc-006 RX loop
 * drives timers and input independently, so the
 * wait needs no wake channel of its own: the slice
 * bounds the retry granularity at 10 ticks.
 * Interruption is task death + fd teardown only
 * (the adopted EINTR reduction): a killed task
 * never returns from the block, and teardown
 * releases the socket via the description close. */
static int64_t sys_recvfrom(uint64_t fd, uint64_t args_va)
{
    struct file *f = fd_get(fd);
    if (!f || !(f->flags & FILE_SOCKET)) return -1;
    struct recvfrom_args a;
    if (copy_from_user(&a, args_va, sizeof(a))) return EFAULT;
    if (!a.buf || a.cap == 0 || a.cap > 8192) return -1;
    /* The out range is validated BEFORE any dequeue:
     * a refused call consumes nothing. */
    if (!user_range_ok((uint64_t)a.buf, a.cap, 1)) return EFAULT;
    struct task *t = sched_current_task();
    uint8_t src_ip[4];
    uint16_t src_port = 0;
    for (;;) {
        int n = net_sock_recv(f->sock, t->stage, a.cap,
                              src_ip, &src_port);
        if (n > 0) {
            if (copy_to_user((uint64_t)a.buf, t->stage, (uint64_t)n))
                return EFAULT;
            struct recvfrom_args out = a;
            for (int k = 0; k < 4; k++) out.src_ip[k] = src_ip[k];
            out.src_port = src_port;
            if (copy_to_user(args_va, &out, sizeof(out)))
                return EFAULT;
            return n;
        }
        if (n < 0) return -1;
        if (f->nonblock) return E_WOULDBLOCK;
        sched_block_current((uint64_t)timer_ticks() + 10);
    }
}

/* SYS_BCACHE_SYNC: flush all dirty cache entries to disk. */
static int64_t sys_bcache_sync(void)
{
    return bcache_sync();
}

/* SYS_DMA_STAT: dma_stat(dma_va, err_va, pio_va)
 * Writes ATA DMA/PIO transfer counters to userspace. Returns 0 or -1. */
static int64_t sys_dma_stat(uint64_t dma_va, uint64_t err_va, uint64_t pio_va)
{
    /* Phase 20 inc.5: all three out-pointers validated
     * BEFORE any of them is written (a refused call
     * writes nothing — the battery proves it with
     * sentinels), values staged in locals and copied
     * out. NULL/bad -> EFAULT, the standing
     * convention. */
    if (!user_range_ok(dma_va, sizeof(uint64_t), 1) ||
        !user_range_ok(err_va, sizeof(uint64_t), 1) ||
        !user_range_ok(pio_va, sizeof(uint64_t), 1))
        return EFAULT;
    uint64_t d, e, p;
    ata_dma_stats(&d, &e, &p);
    if (copy_to_user(dma_va, &d, sizeof d) != 0) return EFAULT;
    if (copy_to_user(err_va, &e, sizeof e) != 0) return EFAULT;
    if (copy_to_user(pio_va, &p, sizeof p) != 0) return EFAULT;
    return 0;
}

/* SYS_WSTAT: wstat(dma_va, err_va, pio_va)
 * Writes ATA write-path counters to userspace. Returns 0 or -1. */
static int64_t sys_wstat(uint64_t dma_va, uint64_t err_va, uint64_t pio_va)
{
    /* Phase 20 inc.5: same conversion as sys_dma_stat. */
    if (!user_range_ok(dma_va, sizeof(uint64_t), 1) ||
        !user_range_ok(err_va, sizeof(uint64_t), 1) ||
        !user_range_ok(pio_va, sizeof(uint64_t), 1))
        return EFAULT;
    uint64_t d, e, p;
    ata_write_stats(&d, &e, &p);
    if (copy_to_user(dma_va, &d, sizeof d) != 0) return EFAULT;
    if (copy_to_user(err_va, &e, sizeof e) != 0) return EFAULT;
    if (copy_to_user(pio_va, &p, sizeof p) != 0) return EFAULT;
    return 0;
}

/* SYS_RAW_SECTOR: raw_sector(idx, buf_va, is_write) — driver test
 * hook (Phase 6). Reads or writes ONE sector in a scratch area at
 * the very end of the disk (the last 2048 sectors), far beyond the
 * MyFS image, so tests can exercise ata_read/ata_write (later the
 * block cache) without endangering filesystem data. Returns 0/-1. */
#define RAW_SCRATCH_SECTORS 2048
static int64_t sys_raw_sector(uint64_t idx, uint64_t buf_va, uint64_t is_write)
{
    uint32_t total = ata_total_sectors();
    if (!buf_va || total < 8192 || idx >= RAW_SCRATCH_SECTORS)
        return -1;
    uint32_t lba = total - RAW_SCRATCH_SECTORS + (uint32_t)idx;
    /* Phase 6 inc.2: route through the block cache, so the hook
     * exercises bcache_write (write-back) / bcache_read.
     * Phase 21 inc.2: the transfer stages through
     * the caller's bounce buffer - the write side
     * copies in first, the read side validates the
     * full extent before the read, so a refused
     * call touches no sector and writes nothing. */
    struct task *t = sched_current_task();
    if (is_write) {
        if (copy_from_user(t->stage, buf_va, 512) != 0)
            return EFAULT;
        return bcache_write(lba, (const uint8_t *)t->stage);
    }
    if (!user_range_ok(buf_va, 512, 1)) return EFAULT;
    int rc = bcache_read(lba, (uint8_t *)t->stage);
    if (rc != 0) return rc;
    if (copy_to_user(buf_va, t->stage, 512) != 0) return EFAULT;
    return rc;
}

/* SYS_PREFETCH_POLICY: prefetch_policy(index) -> 0 or -1.
 * Index 0 = none, 1 = sequential, 2 = stride, 3 = learned,
 * 4 = learned-online (Phase 10: weights update at runtime). */
static int64_t sys_prefetch_policy(uint64_t index)
{
    if (index == 0) { prefetch_set_policy(&prefetch_none); return 0; }
    if (index == 1) { prefetch_set_policy(&prefetch_sequential); return 0; }
    if (index == 2) { prefetch_set_policy(&prefetch_stride); return 0; }
    if (index == 3) { prefetch_set_policy(&prefetch_learned); return 0; }
    if (index == 4) { prefetch_set_policy(&prefetch_learned_online); return 0; }
    return -1;
}

/* SYS_PFWEIGHTS (Phase 10): inspect or reset the learned
 * prefetch weights. mode 0 copies {int32 w[13]; uint32 pos, neg}
 * to the caller; mode 1 zeroes the weights; mode 2 reseeds them
 * from the trained values; mode 3 saves them to pfweights.bin
 * on disk (inc.3). */
struct pfweights_out {
    int32_t w[13];
    uint32_t pos;
    uint32_t neg;
};

static int64_t sys_pfweights(uint64_t mode, uint64_t out_va)
{
    if (mode == 0) {
        /* Phase 20 inc.5: validate, fill a kernel
         * struct, copy out whole. NULL/bad -> EFAULT. */
        if (!user_range_ok(out_va, sizeof(struct pfweights_out), 1))
            return EFAULT;
        struct pfweights_out o;
        prefetch_weights_read(o.w, &o.pos, &o.neg);
        if (copy_to_user(out_va, &o, sizeof o) != 0) return EFAULT;
        return 0;
    }
    if (mode == 1) { prefetch_weights_zero(); return 0; }
    if (mode == 2) { prefetch_weights_seed(); return 0; }
    if (mode == 3) { return prefetch_weights_save(); }
    return -1;
}

/* SYS_BCACHE_PROBE (Phase 13 inc.8): cache-state probe for
 * tests: bit0 valid, bit1 dirty, bit2 prefetched-unused. */
static int64_t sys_bcache_probe(uint64_t lba)
{
    return bcache_probe((uint32_t)lba);
}

/* SYS_DF (Phase 13 inc.5): MyFS capacity reporting for the
 * shell `df` command. The out struct mirrors struct diskfs_df
 * in diskfs.h field for field (all uint32_t). */
struct df_out {
    uint32_t cap_sectors, free_sectors, records, live_records,
             live_sectors, dead_records, dead_sectors;
};

static int64_t sys_df(uint64_t out_va)
{
    if (!out_va) return -1;
    /* Phase 21 inc.2: validate, fill a kernel
     * struct, copy out whole. */
    if (!user_range_ok(out_va, sizeof(struct diskfs_df), 1))
        return EFAULT;
    struct diskfs_df o;
    int rc = diskfs_df(&o);
    if (rc != 0) return rc;
    if (copy_to_user(out_va, &o, sizeof o) != 0) return EFAULT;
    return rc;
}

/* SYS_PMMSTAT (Phase 20 inc.3): PMM free/total page counts
 * for the shell `pmmstat` command — the P2 observability
 * the P3 leak fixes are judged against. The out struct
 * mirrors struct pmmstat_out in src/lib/syscall.h. Filled
 * in kernel memory and copied out whole, so the handler
 * is EFAULT-safe from birth (the Phase 17/19 pattern). */
struct pmmstat_out {
    uint32_t free_pages, total_pages;
};

static int64_t sys_pmmstat(uint64_t out_va)
{
    if (!out_va) return -1;
    if (!user_range_ok(out_va, sizeof(struct pmmstat_out), 1))
        return EFAULT;
    struct pmmstat_out o;
    o.free_pages = pmm_free_count();
    o.total_pages = pmm_total_frames();
    if (copy_to_user(out_va, &o, sizeof o) != 0) return EFAULT;
    return 0;
}

/* SYS_FUNLINK / SYS_FRENAME (Phase 11): delete and rename
 * disk files via the VFS. */
static int64_t sys_funlink(uint64_t path_va)
{
    if (!path_va) return -1;
    char kpath[64];
    if (copy_string_from_user(kpath, path_va, sizeof kpath) < 0)
        return EFAULT;
    return vfs_unlink(kpath);
}

static int64_t sys_frename(uint64_t old_va, uint64_t new_va)
{
    if (!old_va || !new_va) return -1;
    char kold[64], knew[64];
    if (copy_string_from_user(kold, old_va, sizeof kold) < 0)
        return EFAULT;
    if (copy_string_from_user(knew, new_va, sizeof knew) < 0)
        return EFAULT;
    return vfs_rename(kold, knew);
}

/* SYS_ACCESS_DRAIN: access_drain(buf_va, max_records)
 * Copies up to max_records demand-access records (oldest first) into
 * the caller's buffer. Returns the number of records written, or -1. */
static int64_t sys_access_drain(uint64_t buf_va, uint64_t max_records)
{
    if (!buf_va || max_records == 0 || max_records > 4096)
        return -1;
    /* Phase 21 inc.2: validate the full extent
     * BEFORE the drain touches the ring (a refused
     * call clears nothing), then stage through
     * the caller's bounce buffer in chunks, the
     * sys_telemetry_drain shape. */
    if (!user_range_ok(buf_va,
                       max_records * sizeof(struct access_record), 1))
        return EFAULT;
    struct task *t = sched_current_task();
    int64_t total = 0;
    while (total < (int64_t)max_records) {
        int64_t want = (int64_t)max_records - total;
        int chunk = (int)(sizeof(t->stage) / sizeof(struct access_record));
        if (want < chunk) chunk = (int)want;
        int n = access_trace_drain((struct access_record *)t->stage, chunk);
        if (n <= 0) break;
        if (copy_to_user(buf_va + (uint64_t)total * sizeof(struct access_record),
                         t->stage,
                         (uint64_t)n * sizeof(struct access_record)) != 0)
            return EFAULT;
        total += n;
        if (n < chunk) break;
    }
    return total;
}

/* -----------------------------------------------------------------------
 * Dispatch table
 * ----------------------------------------------------------------------- */

int64_t syscall_dispatch(uint64_t nr, uint64_t arg1, uint64_t arg2, uint64_t arg3)
{
    /* Count every syscall against the calling task (excluding SYS_EXIT
     * since the task is already tearing down). */
    if (nr != SYS_EXIT) {
        struct task *ct = sched_current_task();
        if (ct) ct->syscall_count++;
    }

    switch (nr) {
    case SYS_WRITE:   return sys_write(arg1, arg2, arg3);
    case SYS_READ:    return sys_read(arg1, arg2, arg3);
    case SYS_EXIT:    return sys_exit(arg1);
    case SYS_SBRK:    return sys_sbrk(arg1);
    case SYS_CLEAR:   return sys_clear();
    case SYS_GETPID:  return sys_getpid();
    case SYS_WAIT:    return sys_wait(arg1);
    case SYS_EXEC:    return sys_exec(arg1, arg2);
    case SYS_EXEC_INHERIT: return sys_exec_inherit(arg1, arg2, arg3);
    case SYS_OPEN:    return sys_open(arg1);
    case SYS_FCREATE: return sys_fcreate(arg1);
    case SYS_NETSTAT: return sys_netstat(arg1);
    case SYS_NETSEND: return sys_netsend();
    case SYS_PING: return sys_ping(arg1, arg2);
    case SYS_DHCP: return sys_dhcp(arg1);
    case SYS_NSLOOKUP: return sys_nslookup(arg1, arg2, arg3);
    /* Phase 20 inc.8: SYS_TCPECHO is retired to
     * ENOSYS (the tree's shape is -1, the dispatch
     * default); its callers ported to TCP socket
     * fds in the same step. */
    case SYS_TCPECHO: return -1;
    /* Phase 20 inc.9: SYS_TCPLISTEN (36), SYS_TCPACCEPT
     * (37), SYS_TCPSRV_CLOSE (38), SYS_TCPSRV_SEND (39)
     * and SYS_TCPSRV_RECV (40) are retired to ENOSYS -
     * TCP servers are socket fds now (SYS_LISTEN /
     * SYS_ACCEPT plus the fd calls). The lib stubs
     * remain for the netbad retirement assertions. */
    case SYS_TCPLISTEN: return -1;
    case SYS_TCPACCEPT: return -1;
    case SYS_TCPSRV_CLOSE: return -1;
    case SYS_TCPSRV_SEND: return -1;
    case SYS_TCPSRV_RECV: return -1;
    case SYS_DF: return sys_df(arg1);
    case SYS_PMMSTAT: return sys_pmmstat(arg1);
    case SYS_BCACHE_PROBE: return sys_bcache_probe(arg1);
    case SYS_DUP2:    return sys_dup2(arg1, arg2);
    case SYS_PIPE:    return sys_pipe(arg1);
    case SYS_KILL:    return sys_kill(arg1, arg2);
    case SYS_GETPGID: return sys_getpgid(arg1);
    case SYS_SETPGID: return sys_setpgid(arg1, arg2);
    case SYS_SETFG:   return sys_setfg(arg1);
    case SYS_TRYWAIT: return sys_trywait(arg1);
    case SYS_DNSQUERY: return sys_dnsquery(arg1, arg2, arg3);
    case SYS_DFPROBE: return sys_dfprobe();
    /* Phase 20 inc.7: SYS_UDPSEND / SYS_UDPRECV are
     * retired to ENOSYS (the tree's shape is -1, the
     * dispatch default); their callers ported to
     * socket fds in the same step. */
    case SYS_UDPSEND: return -1;
    case SYS_UDPRECV: return -1;
    case SYS_SOCKET:  return sys_socket(arg1, arg2, arg3);
    case SYS_BIND:    return sys_bind(arg1, arg2);
    case SYS_SENDTO:  return sys_sendto(arg1, arg2, arg3);
    case SYS_RECVFROM: return sys_recvfrom(arg1, arg2);
    case SYS_CONNECT: return sys_connect(arg1, arg2, arg3);
    case SYS_LISTEN:  return sys_listen(arg1, arg2);
    case SYS_ACCEPT:  return sys_accept(arg1, arg2);
    case SYS_CLOSE:   return sys_close(arg1);
    case SYS_READDIR: return sys_readdir(arg1, arg2);
    case SYS_TIME:    return sys_time(arg1);
    case SYS_TELEMETRY: return sys_telemetry(arg1, arg2);
    case SYS_SETPOLICY: return sys_setpolicy(arg1);
    case SYS_TELEMETRY_DRAIN: return sys_telemetry_drain(arg1, arg2);
    case SYS_PF_DRAIN: return sys_pf_drain(arg1, arg2);
    case SYS_PF_SETPOLICY: return sys_pf_setpolicy(arg1);
    case SYS_IO_DRAIN: return sys_io_drain(arg1, arg2);
    case SYS_BCACHE_STAT: return sys_bcache_stat(arg1, arg2, arg3);
    case SYS_BCACHE_SYNC: return sys_bcache_sync();
    case SYS_DMA_STAT: return sys_dma_stat(arg1, arg2, arg3);
    case SYS_WSTAT: return sys_wstat(arg1, arg2, arg3);
    case SYS_RAW_SECTOR: return sys_raw_sector(arg1, arg2, arg3);
    case SYS_PREFETCH_POLICY: return sys_prefetch_policy(arg1);
    case SYS_PFWEIGHTS: return sys_pfweights(arg1, arg2);
    case SYS_FUNLINK: return sys_funlink(arg1);
    case SYS_FRENAME: return sys_frename(arg1, arg2);
    case SYS_ACCESS_DRAIN: return sys_access_drain(arg1, arg2);
default:          return -1;  /* ENOSYS */
    }
}

/* -----------------------------------------------------------------------
 * Init — install int 0x80 trap gate
 * ----------------------------------------------------------------------- */

extern void isr80(void);

void syscall_init(void)
{
    idt_set_gate(0x80, (uint64_t)isr80, GDT_KERNEL_CODE, 0xEF);
}
