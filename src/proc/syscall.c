/*
 * syscall.c - the system calls: what user programs may ask the kernel.
 * The numbers and arguments are listed in abi/syscall.h.
 *
 * Every function here follows the same discipline:
 *   1. Treat every argument as hostile. Numbers are range-checked;
 *      pointers are NEVER dereferenced - data is moved with copy_from_user
 *      / copy_to_user (proc/uaccess.h), which fail with -EFAULT instead of
 *      crashing.
 *   2. Copy input into the kernel FIRST, then validate and use the copy.
 *      (If we checked the program's memory and used it later, the program
 *      could change it in between.)
 *   3. Return a negative error code for anything wrong. A bad system call
 *      must never harm the kernel or any other process.
 */
#include "arch/x86_64/spec.h"
#include "session/account_sys.h"
#include <stdint.h>
#include "session/session.h"
#include "proc/accounts.h"
#include "abi/syscall.h"
#include "arch/x86_64/idt.h"
#include "proc/process.h"
#include "proc/terminal.h"
#include "proc/console_mode.h"     /* SYS_CONSOLE_MODE */
#include "mm/memory.h"
#include "mm/vmm.h"                 /* USER_SPACE_END */
#include "lib/klog.h"
#include "lib/sha256.h"             /* secure_zero */
#include "mm/mem_stats.h"
#include "proc/uaccess.h"
#include "proc/object.h"
#include "proc/shm.h"
#include "proc/port.h"
#include "proc/syscall_file.h"
#include "proc/syscall_input.h"
#include "proc/syscall_display.h"
#include "proc/syscall_wait.h"
#include "proc/syscall_process.h"
#include "proc/syscall_audio.h"     /* SYS_AUDIO */
#include "proc/syscall_camera.h"    /* SYS_CAMERA */
#include "proc/syscall_volume.h"    /* SYS_VOLUME */
#include "proc/syscall_disk.h"      /* SYS_DISK */
#include "proc/syscall_stats.h"     /* SYS_STATS */
#include "proc/syscall_thread.h"    /* SYS_THREAD, SYS_FUTEX, SYS_SCHED */
#include "proc/syscall_spawn.h"     /* SYS_SPAWN */
#include "proc/syscall_test_fault.h" /* K1448: test kernels only */
#include "proc/pipe.h"              /* SYS_PIPE */
#include "proc/signal.h"            /* SYS_SIGNAL */
#include "proc/syscall_memory.h"    /* SYS_MEMORY */
#include "proc/syscall_hwinfo.h"    /* SYS_HWINFO */
#include "proc/syscall_lock.h"      /* SYS_LOCK */
#include "proc/program_log.h"       /* SYS_LOG */
#include "proc/clipboard.h"
#include "net/net.h"                 /* SYS_NET [net] */
#include "net/inet.h"                /* SYS_SOCKET */
#include "security/security.h"       /* SYS_SECURITY */
#include "abi/file.h"
#include "sched/thread.h"
#include "sched/clock.h"               /* SYS_CLOCK */
#include "drivers/timer.h"
#include "input/tty.h"
#include "drivers/screen.h"         /* SYS_CONSOLE_INFO */
#include "lib/time.h"
#include "lib/kprintf.h"
#include "lib/string.h"
#include "lib/errno.h"
#include "mm/kheap.h"
#include "mm/pmm.h"
#include "arch/x86_64/percpu.h"
#include "lib/panic.h"
#include "test/ktest.h"
#include "security/agents.h"

typedef int64_t (*syscall_function)(uint64_t a1, uint64_t a2, uint64_t a3,
                                    uint64_t a4, uint64_t a5);

static struct process *self(void)
{
    return process_current();
}

/* ------------------------------------------------------- basic services -- */

static int64_t sys_exit(uint64_t code, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5)
{
    (void)a2; (void)a3; (void)a4; (void)a5;
    /* Exit codes are 0-255 (as on Unix). Codes above that are reserved for
     * the kernel's own reasons ("killed", "crashed"): a program must not
     * be able to fake those, so only the low 8 bits are passed on. */
    process_exit((int)(code & 0xff));
}

static int64_t sys_console_write(uint64_t text, uint64_t length, uint64_t flags,
                                 uint64_t a4, uint64_t a5)
{
    (void)a4; (void)a5;
    if (flags & ~(uint64_t)CONSOLE_WRITE_FLAGS)
        return -EINVAL;
    /* Output redirected (abi/pipe.h): it is a write to handle 1 (the
     * screen-only flag too: abi/syscall.h). */
    if (self()->std_redirected & (1u << STD_OUTPUT))
        return sys_file_write(STD_OUTPUT, text, length, 0, 0);
    if (!user_range_ok(text, length))
        return -EFAULT;
    /* Screen only (review r3, finding 2): the console's foreground
     * program alone; the serial port gets one note per call. */
    bool screen_only = (flags & CONSOLE_WRITE_SCREEN_ONLY) && self()->terminal == NULL;
    if (screen_only && !process_in_foreground(self()))
        return -EPERM;
    const char *note = "[a program's text: shown on the screen only]\n";
    /* In pieces, through a small kernel buffer. */
    char chunk[256];
    uint64_t done = 0;
    while (done < length) {
        size_t piece = length - done < sizeof chunk ? length - done : sizeof chunk;
        if (copy_from_user(chunk, (const void *)(text + done), piece) < 0)
            return done > 0 ? (int64_t)done : -EFAULT;
        struct terminal *terminal = self()->terminal;
        if (terminal != NULL) {
            /* May wait for the window to make room: interruptible. */
            long taken = terminal_write(terminal, chunk, piece, true);
            if (taken < 0)
                return done > 0 ? (int64_t)done : taken;
        } else if (screen_only) {
            __atomic_store_n(&self()->secret_on_screen, true, __ATOMIC_RELEASE);
            console_write_program_screen_only(chunk, piece, note);
            secure_zero(chunk, piece);  /* (the key: not left on the stack) */
            note = NULL;                /* once per call */
        } else {
            console_write_program(chunk, piece);    /* K1072: a program's text */
        }
        done += piece;
        /* A huge write must not delay a kill for long. */
        if (thread_current()->stop_requested)
            return -EINTR;
    }
    return (int64_t)done;
}

/* SYS_CONSOLE_INFO (abi/syscall.h): what the caller's console is. */
void console_info_fill(struct console_info *out)
{
    struct process *p = self();
    out->columns = CONSOLE_DEFAULT_COLUMNS;
    out->rows = CONSOLE_DEFAULT_ROWS;
    out->flags = 0;
    out->modes = console_mode_flags(console_state_of(p != NULL ? p->terminal : NULL));
    if (p != NULL && p->terminal != NULL) {
        out->flags |= CONSOLE_INFO_WINDOW | CONSOLE_INFO_SIZE_GUESSED;
    } else {
        uint64_t columns = screen_window_columns(), rows = screen_window_rows();
        if (columns > 0 && rows > 0 && columns <= 0xffff && rows <= 0xffff) {
            out->columns = (uint32_t)columns;
            out->rows = (uint32_t)rows;
        } else {
            out->flags |= CONSOLE_INFO_SIZE_GUESSED;   /* no screen (serial only) */
        }
    }
    if (p != NULL && (p->std_redirected & (1u << STD_INPUT)))
        out->flags |= CONSOLE_INFO_INPUT_REDIRECTED;
    if (p != NULL && (p->std_redirected & (1u << STD_OUTPUT)))
        out->flags |= CONSOLE_INFO_OUTPUT_REDIRECTED;
}

static int64_t sys_console_info(uint64_t out, uint64_t a2, uint64_t a3, uint64_t a4,
                                uint64_t a5)
{
    (void)a2; (void)a3; (void)a4; (void)a5;
    struct console_info info;
    console_info_fill(&info);
    return copy_to_user((void *)out, &info, sizeof info) < 0 ? -EFAULT : 0;
}

static int64_t sys_console_read(uint64_t buffer, uint64_t capacity, uint64_t flags_,
                                uint64_t timeout_ms, uint64_t a5)
{
    (void)a5;
    if (flags_ & ~(uint64_t)CONSOLE_READ_TIMEOUT)
        return -EINVAL;
    uint64_t deadline = (flags_ & CONSOLE_READ_TIMEOUT) ? timer_deadline_ms(timeout_ms)
                                                        : WAIT_FOREVER;
    if (capacity == 0)
        return 0;
    /* Input redirected (abi/pipe.h): read handle 0 - a pipe (with the
     * timeout), or a file (which never waits). No keyboard, so the
     * foreground doesn't matter. */
    if (self()->std_redirected & (1u << STD_INPUT)) {
        int64_t result;
        if (pipe_console_read(buffer, capacity, deadline, &result))
            return result;
        return sys_file_read(STD_INPUT, buffer, capacity, 0, 0);
    }
    if (!user_range_ok(buffer, capacity))
        return -EFAULT;
    /* Only the foreground program may take keys (see process.h; a shell's
     * background job is not in it, K1066). The check gives the reading
     * gate's number, and the read takes no byte once the foreground has
     * moved on since (K1066: a reader that waited for keys used to keep
     * them coming after the keyboard went to another program - sudo's
     * password prompt). Then it checks again: back in front, it reads on;
     * not, it waits to be brought forward like any background reader. */
    struct terminal *terminal = self()->terminal;
    char chunk[256];
    size_t want = capacity < sizeof chunk ? capacity : sizeof chunk;
    long count;
    for (;;) {
        uint64_t gate = 0;
        int err = console_wait_for_foreground(self(), &gate);
        if (err < 0)
            return err;
        /* As the console's mode says (proc/console_mode.h): keys as typed
         * (the default), raw with VMIN/VTIME, or edited lines; echoed or
         * not. */
        count = console_mode_read(console_state_of(terminal), chunk, want,
                                  (flags_ & CONSOLE_READ_TIMEOUT) != 0, deadline, &gate);
        if (count != -ESTALE)
            break;
    }
    if (count < 0)
        return count;
    if (copy_to_user((void *)buffer, chunk, (size_t)count) < 0)
        return -EFAULT;
    return count;
}

static int64_t sys_sleep(uint64_t milliseconds, uint64_t a2, uint64_t a3,
                         uint64_t a4, uint64_t a5)
{
    (void)a2; (void)a3; (void)a4; (void)a5;
    /* Restarted after a signal handler (proc/signal.h)? Then only the
     * time that was left. */
    uint64_t deadline;
    if (!signal_restart_deadline(&deadline))
        deadline = timer_deadline_ms(milliseconds);
    if (deadline == WAIT_FOREVER)
        return -EINVAL;                 /* no queue and no end: never (K857) */
    uint64_t flags = irq_save();
    int result;
    do {
        result = wait_queue_wait_interruptible(NULL, NULL, deadline);
    } while (result == 0);
    irq_restore(flags);
    if (result == -EINTR) {
        signal_note_restart_deadline(deadline);
        return -EINTR;
    }
    return 0;
}

static int64_t sys_uptime(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5)
{
    (void)a1; (void)a2; (void)a3; (void)a4; (void)a5;
    return (int64_t)timer_uptime_ms();
}

static int64_t sys_time(uint64_t out, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5)
{
    (void)a2; (void)a3; (void)a4; (void)a5;
    int64_t now;
    if (!time_now(&now))
        return -EIO;
    return copy_to_user((void *)out, &now, sizeof now);
}

static int64_t sys_system_info(uint64_t out, uint64_t a2, uint64_t a3, uint64_t a4,
                               uint64_t a5)
{
    (void)a2; (void)a3; (void)a4; (void)a5;
    struct mem_summary m;
    mem_stats_summary(&m);
    struct klog_counts counts;
    klog_get_counts(&counts);
    struct system_info info = {
        .uptime_ms = timer_uptime_ms(),
        .ram_reported = m.ram_reported,
        .ram_managed = m.ram_managed,
        .ram_available = m.ram_available,
        .ram_peak_used = m.ram_peak_used,
        .ram_reserved = m.ram_reserved,
        .kernel_heap = m.heap_live,
        .kernel_heap_peak = m.heap_peak,
        .own_memory = process_current()->private_pages * PAGE_SIZE,
        .processes = (uint32_t)process_count(),
        .log_warnings = (uint32_t)counts.warn,
        .log_failures = (uint32_t)counts.fail,
    };
    return copy_to_user((void *)out, &info, sizeof info);
}

static int64_t sys_getpid(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5)
{
    (void)a1; (void)a2; (void)a3; (void)a4; (void)a5;
    return self()->pid;
}

static int64_t sys_yield(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5)
{
    (void)a1; (void)a2; (void)a3; (void)a4; (void)a5;
    thread_yield();
    return 0;
}

/* ------------------------------------------------------------ processes -- */

/* Find one of OUR children by pid (new reference). */
static struct process *find_child(int64_t pid)
{
    struct process *child = process_find(pid);
    if (child != NULL && child->parent != self()) {
        process_put(child);
        child = NULL;
    }
    return child;
}

static int64_t sys_wait(uint64_t pid, uint64_t exit_code_out, uint64_t flags,
                        uint64_t a4, uint64_t a5)
{
    (void)a4; (void)a5;
    if (flags & ~(uint64_t)WAIT_NO_HANG)
        return -EINVAL;
    /* WAIT_NO_HANG: just look (a deadline that has already come). */
    uint64_t deadline = (flags & WAIT_NO_HANG) ? timer_ticks() : WAIT_FOREVER;
    struct process *child;
    int result;
    bool any = (int64_t)pid == -1;
again:
    if (any) {
        /* Any child that has ended (process 1's adopted ones included). */
        result = process_wait_any(self(), deadline, &child);
        if (result == -ECHILD || result == -EINTR)
            return result;
        if (result == -ETIMEDOUT)
            return -EAGAIN;            /* children, none ended yet */
        pid = (uint64_t)child->pid;
    } else {
        child = find_child((int64_t)pid);
        if (child == NULL)
            return -ECHILD;
        result = 0;
    }
    int code;
    if (result == 0)
        result = process_wait(child, &code, true, deadline);
    if (result == -ETIMEDOUT) {
        process_put(child);
        return -EAGAIN;            /* still running */
    }
    if (result == 0 && !process_claim_collect(child)) {
        /* Another thread of this program collects it. */
        process_put(child);
        if (any)
            goto again;
        return -ECHILD;
    }
    if (result == 0 && exit_code_out != 0 &&
        copy_to_user((void *)exit_code_out, &code, sizeof code) < 0) {
        result = -EFAULT;          /* the child stays collectable */
        process_unclaim_collect(child);
    } else if (result == 0) {
        process_release(child);    /* collected: the zombie can go */
    }
    process_put(child);
    return result == 0 ? (int64_t)pid : result;
}

static int64_t sys_kill(uint64_t pid, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5)
{
    (void)a2; (void)a3; (void)a4; (void)a5;
    struct process *child = find_child((int64_t)pid);
    if (child == NULL)
        return -ESRCH;
    int result = process_kill(child);
    process_put(child);
    return result;
}

/* ------------------------------------------------------- task manager -- */

/*
 * SYS_PROCESS_LIST: every program, in pid order, into the caller's array.
 * Fetched in small pieces through a buffer on the kernel stack (process
 * _list), each piece copied out before the next is taken: the process
 * lock is never held while touching user memory (a copy may fault), and
 * no large allocation can fail. Programs that start or end between two
 * pieces are seen or missed like in any snapshot; none is listed twice,
 * because each piece starts after the last pid of the one before.
 */
#define PROCESS_LIST_PIECE 8            /* 8 x 128 bytes on the stack */

static int64_t sys_process_list(uint64_t out, uint64_t max, uint64_t a3, uint64_t a4,
                                uint64_t a5)
{
    (void)a3; (void)a4; (void)a5;
    STATIC_ASSERT(PROCESS_LIST_MAX >= PROCESS_MAX_TOTAL,
                  "a PROCESS_LIST_MAX buffer must hold every process");
    if (max == 0)
        return -EINVAL;
    if (max > PROCESS_LIST_MAX)
        max = PROCESS_LIST_MAX;         /* never more exist: no overflow below */
    if (!user_range_ok(out, max * sizeof(struct process_entry)))
        return -EFAULT;

    struct process_entry piece[PROCESS_LIST_PIECE];
    size_t written = 0;
    int64_t after_pid = 0;
    while (written < max) {
        size_t want = max - written < PROCESS_LIST_PIECE ? max - written : PROCESS_LIST_PIECE;
        size_t got = process_list(piece, want, after_pid);
        if (got == 0)
            break;
        if (copy_to_user((struct process_entry *)out + written, piece,
                         got * sizeof piece[0]) < 0)
            return -EFAULT;
        written += got;
        after_pid = piece[got - 1].pid;
        if (got < want)
            break;                      /* that was the end of the list */
    }
    return (int64_t)written;
}

/* SYS_CPU_STATS: the cumulative tick counters of every processor. */
static int64_t sys_cpu_stats(uint64_t out, uint64_t max, uint64_t a3, uint64_t a4,
                             uint64_t a5)
{
    (void)a3; (void)a4; (void)a5;
    STATIC_ASSERT(CPU_STATS_MAX == MAX_CPUS, "CPU_STATS_MAX must match MAX_CPUS");
    if (max == 0)
        return -EINVAL;
    if (max > CPU_STATS_MAX)
        max = CPU_STATS_MAX;
    if (!user_range_ok(out, max * sizeof(struct cpu_stats)))
        return -EFAULT;
    /* Up to 64 descriptions do not belong on a 16 KiB kernel stack. */
    struct cpu_sched_info *info = kmalloc(max * sizeof *info);
    if (info == NULL)
        return -ENOMEM;
    size_t count = sched_cpu_snapshot(info, max);
    int64_t result = (int64_t)count;
    for (size_t i = 0; i < count; i++) {
        struct cpu_stats s = {
            .index = info[i].index,
            .apic_id = info[i].apic_id,
            .total_ticks = info[i].total_ticks,
            .idle_ticks = info[i].idle_ticks,
            .online_ms = info[i].online_ms,
            .ticks_per_second = TIMER_HZ,
        };
        if (copy_to_user((struct cpu_stats *)out + i, &s, sizeof s) < 0) {
            result = -EFAULT;
            break;
        }
    }
    kfree(info);
    return result;
}

/*
 * SYS_PROCESS_END: end any program (a task manager's "End task"). The
 * rules - not yourself, it must still run, others' programs only from the
 * foreground - live in process_end() (process.h), so the kernel tests
 * check exactly what programs get. A process id is a plain number: there
 * is no pointer to validate, and every value (negative, 0, huge) is just a
 * pid that doesn't exist.
 */
static int64_t sys_process_end(uint64_t pid, uint64_t a2, uint64_t a3, uint64_t a4,
                               uint64_t a5)
{
    (void)a2; (void)a3; (void)a4; (void)a5;
    return process_end(self(), (int64_t)pid);
}

/* ------------------------------------------------------------- accounts -- */

/* SYS_IDENTITY: who this program runs as (proc/cred.h). */
static int64_t sys_login(uint64_t op, uint64_t name, uint64_t password, uint64_t info,
                         uint64_t a5)
{
    (void)a5;
    /* An op with high bits set must not alias a real one (audit 6; as
     * SYS_ACCOUNT below). */
    if (op > UINT32_MAX)
        return -EINVAL;
    return session_sys_login((uint32_t)op, (const char *)name, (const char *)password,
                             (struct login_info *)info);
}

/* SYS_ACCOUNT: accounts made and changed by root (session/account_sys.c). */
static int64_t sys_account(uint64_t op, uint64_t request, uint64_t out, uint64_t out_size,
                           uint64_t a5)
{
    /* Unused registers must be zero and the op must fit (K461's rule,
     * docs/APPS-SDK.md): a later version may give them a meaning, and an
     * op with high bits set must not alias a real one. */
    if (a5 != 0 || op > UINT32_MAX)
        return -EINVAL;
    return account_sys(process_current(), (uint32_t)op, request, out, out_size);
}

static int64_t sys_identity(uint64_t out, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5)
{
    (void)a2; (void)a3; (void)a4; (void)a5;
    struct cred cred = process_cred(self());
    struct account_entry e;
    if (!account_by_uid(cred.uid, &e)) {
        /* (Every process runs as a known account; just in case.) */
        memset(&e, 0, sizeof e);
        e.uid = cred.uid;
    }
    e.gid = cred.gid;
    return copy_to_user((void *)out, &e, sizeof e) < 0 ? -EFAULT : 0;
}

/* SYS_ACCOUNT_LIST: every account - anyone may look, as in /etc/passwd. */
static int64_t sys_account_list(uint64_t out, uint64_t max, uint64_t a3, uint64_t a4,
                                uint64_t a5)
{
    (void)a3; (void)a4; (void)a5;
    if (max > ACCOUNT_LIST_MAX)
        max = ACCOUNT_LIST_MAX;
    if (!user_range_ok(out, max * sizeof(struct account_entry)))
        return -EFAULT;
    /* Root sees every account; anyone else only themselves and root -
     * who else uses the computer is none of their business. */
    struct cred me = process_cred(self());
    size_t n = 0;
    struct account_entry e;
    for (size_t i = 0; n < max && account_at(i, &e); i++) {
        if (!cred_is_root(&me) && e.uid != me.uid && e.uid != UID_ROOT)
            continue;
        if (copy_to_user((struct account_entry *)out + n, &e, sizeof e) < 0)
            return -EFAULT;
        n++;
    }
    return (int64_t)n;
}

/* ------------------------------------------------------------ clipboard -- */

/* SYS_CLIPBOARD_SET: replace the clip. The items array is copied in
 * first; the bytes go straight from the program into the clipboard
 * (clipboard_set with from_user). */
static int64_t sys_clipboard_set(uint64_t items, uint64_t count, uint64_t flags, uint64_t a4,
                                 uint64_t a5)
{
    (void)a4; (void)a5;
    if (count > CLIPBOARD_FORMATS || flags > UINT32_MAX)
        return -EINVAL;
    if (!clipboard_may_use(process_cred(self()).uid))
        return -EPERM;
    struct clipboard_item in[CLIPBOARD_FORMATS];
    if (count > 0 && copy_from_user(in, (const void *)items, count * sizeof in[0]) < 0)
        return -EFAULT;
    struct clipboard_part parts[CLIPBOARD_FORMATS];
    for (size_t i = 0; i < count; i++) {
        if (in[i].reserved != 0)
            return -EINVAL;
        parts[i].format = in[i].format;
        parts[i].data = (const void *)(uintptr_t)in[i].data;
        parts[i].size = in[i].size > SIZE_MAX ? SIZE_MAX : (size_t)in[i].size;
    }
    struct process *me = self();
    return clipboard_set(parts, count, (uint32_t)flags, me->pid, process_cred(me).uid, true);
}

/* SYS_CLIPBOARD_GET: copy one format out; returns its full size. */
static int64_t sys_clipboard_get(uint64_t format, uint64_t buffer, uint64_t capacity,
                                 uint64_t sequence_out, uint64_t a5)
{
    (void)a5;
    if (format > UINT32_MAX)
        return -EINVAL;
    if (!clipboard_may_use(process_cred(self()).uid))
        return -EPERM;
    if (capacity > 0 && !user_range_ok(buffer, capacity))
        return -EFAULT;
    if (sequence_out != 0 && !user_range_ok(sequence_out, sizeof(uint64_t)))
        return -EFAULT;
    uint64_t sequence = 0;
    int64_t result = clipboard_get((uint32_t)format, (void *)buffer, capacity, &sequence, true);
    if (sequence_out != 0 && result != -EFAULT &&
        copy_to_user((void *)sequence_out, &sequence, sizeof sequence) < 0)
        return -EFAULT;
    return result;
}

static int64_t sys_clipboard_info(uint64_t out, uint64_t a2, uint64_t a3, uint64_t a4,
                                  uint64_t a5)
{
    (void)a2; (void)a3; (void)a4; (void)a5;
    if (!clipboard_may_use(process_cred(self()).uid))
        return -EPERM;
    struct clipboard_info info;
    clipboard_info(&info);
    return copy_to_user((void *)out, &info, sizeof info) < 0 ? -EFAULT : 0;
}

static int64_t sys_clipboard_clear(uint64_t expected, uint64_t a2, uint64_t a3, uint64_t a4,
                                   uint64_t a5)
{
    (void)a2; (void)a3; (void)a4; (void)a5;
    if (!clipboard_may_use(process_cred(self()).uid))
        return -EPERM;
    return clipboard_clear(expected);
}

/* SYS_CLIPBOARD_HISTORY (abi/clipboard.h "THE HISTORY"): the person's
 * own items only. Agents never get here (the agent gate refuses the call
 * by default). Unused arguments must be 0. */
static int64_t sys_clipboard_history(uint64_t op, uint64_t a, uint64_t b, uint64_t a4,
                                     uint64_t a5)
{
    if (a4 != 0 || a5 != 0 || op >= CLIPBOARD_HISTORY_OP_COUNT)
        return -EINVAL;
    struct process *me = self();
    uint32_t uid = process_cred(me).uid;
    if (!clipboard_may_use(uid))
        return -EPERM;
    switch (op) {
    case CLIPBOARD_HISTORY_CONFIG_GET: {
        if (b != 0)
            return -EINVAL;
        struct clipboard_history_config c;
        clipboard_history_config_get(&c, uid);
        return copy_to_user((void *)a, &c, sizeof c) < 0 ? -EFAULT : 0;
    }
    case CLIPBOARD_HISTORY_CONFIG_SET: {
        if (b != 0)
            return -EINVAL;
        struct clipboard_history_config c;
        if (copy_from_user(&c, (const void *)a, sizeof c) < 0)
            return -EFAULT;
        return clipboard_history_config_set(&c, uid);
    }
    case CLIPBOARD_HISTORY_LIST: {
        size_t max = b > CLIPBOARD_HISTORY_MAX + CLIPBOARD_HISTORY_PINS_MAX + 1
                         ? CLIPBOARD_HISTORY_MAX + CLIPBOARD_HISTORY_PINS_MAX + 1
                         : (size_t)b;
        if (max > 0 && !user_range_ok(a, max * sizeof(struct clipboard_history_entry)))
            return -EFAULT;
        struct clipboard_history_entry *list = NULL;
        if (max > 0) {
            list = kmalloc(max * sizeof *list);
            if (list == NULL)
                return -ENOMEM;
        }
        int64_t n = clipboard_history_list(list, max, uid);
        size_t copy = (size_t)n < max ? (size_t)n : max;
        if (copy > 0 && copy_to_user((void *)a, list, copy * sizeof *list) < 0)
            n = -EFAULT;
        kfree(list);
        return n;
    }
    case CLIPBOARD_HISTORY_RESTORE:
        if (b != 0)
            return -EINVAL;
        return clipboard_history_restore(a, me->pid, uid);
    case CLIPBOARD_HISTORY_PIN:
        if (b > 1)
            return -EINVAL;
        return clipboard_history_pin(a, b != 0, uid);
    case CLIPBOARD_HISTORY_DELETE:
        if (b != 0)
            return -EINVAL;
        return clipboard_history_delete(a, uid);
    default:                            /* CLIPBOARD_HISTORY_CLEAR */
        if (a > 1 || b != 0)
            return -EINVAL;
        return clipboard_history_clear(uid, a != 0);
    }
}

/* --------------------------------------------------------------- memory -- */

static int64_t sys_memory_map(uint64_t bytes, uint64_t a2, uint64_t a3,
                              uint64_t a4, uint64_t a5)
{
    (void)a2; (void)a3; (void)a4; (void)a5;
    uintptr_t address;
    int err = process_map_anonymous(self(), bytes, &address);
    return err < 0 ? err : (int64_t)address;
}

static int64_t sys_memory_unmap(uint64_t address, uint64_t a2, uint64_t a3,
                                uint64_t a4, uint64_t a5)
{
    (void)a2; (void)a3; (void)a4; (void)a5;
    return process_unmap(self(), address);
}

/* -------------------------------------------------------------- handles -- */

static int64_t sys_handle_close(uint64_t handle, uint64_t a2, uint64_t a3,
                                uint64_t a4, uint64_t a5)
{
    (void)a2; (void)a3; (void)a4; (void)a5;
    return handle_close(&self()->handles, handle_from_user(handle));
}

static int64_t sys_shm_create(uint64_t bytes, uint64_t a2, uint64_t a3,
                              uint64_t a4, uint64_t a5)
{
    (void)a2; (void)a3; (void)a4; (void)a5;
    int err;
    struct shm *shm = shm_create(bytes, &err);
    if (shm == NULL)
        return err;
    int handle = handle_install(&self()->handles, &shm->object,
                                RIGHT_READ | RIGHT_WRITE | RIGHT_TRANSFER);
    kobject_put(&shm->object);          /* the handle holds it now */
    return handle;
}

static int64_t sys_shm_map(uint64_t handle, uint64_t map_flags, uint64_t a3,
                           uint64_t a4, uint64_t a5)
{
    (void)a3; (void)a4; (void)a5;
    if (map_flags & ~(uint64_t)(MAP_READ | MAP_WRITE))
        return -EINVAL;
    bool writable = (map_flags & MAP_WRITE) != 0;
    struct kobject *object;
    int err = handle_get(&self()->handles, handle_from_user(handle), KOBJECT_SHM,
                         RIGHT_READ | (writable ? RIGHT_WRITE : 0), &object, NULL);
    if (err < 0)
        return err;
    uintptr_t address;
    err = process_map_shared(self(), shm_from_object(object), writable, &address);
    kobject_put(object);                /* the mapping holds its own */
    return err < 0 ? err : (int64_t)address;
}

/* ---------------------------------------------------------------- ports -- */

static int64_t sys_port_create(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5)
{
    (void)a1; (void)a2; (void)a3; (void)a4; (void)a5;
    struct port *port = port_create();
    if (port == NULL)
        return -ENOMEM;
    int handle = handle_install(&self()->handles, &port->object,
                                RIGHT_SEND | RIGHT_RECEIVE | RIGHT_TRANSFER);
    /* No handle (table full)? Then nobody can ever receive: shut it down
     * while we still hold our reference, THEN drop it (which frees it). */
    if (handle < 0)
        port_shut_down(port);
    kobject_put(&port->object);
    return handle;
}

static int64_t sys_port_publish(uint64_t handle, uint64_t user_name, uint64_t a3,
                                uint64_t a4, uint64_t a5)
{
    (void)a3; (void)a4; (void)a5;
    char name[PORT_NAME_MAX];
    long length = copy_string_from_user(name, (const char *)user_name, sizeof name);
    if (length < 0)
        return length == -ENAMETOOLONG ? -EINVAL : length;
    if (port_name_reserved(name) && !self()->system_program)
        return -EPERM;
    /* "init" is process 1's alone (docs/SERVICES.md section 2): requests
     * to stop services or switch the machine off go there. */
    if (strcmp(name, PORT_NAME_INIT) == 0 && !process_is_init(self()))
        return -EPERM;
    struct kobject *object;
    int err = handle_get(&self()->handles, handle_from_user(handle), KOBJECT_PORT, RIGHT_RECEIVE,
                         &object, NULL);
    if (err < 0)
        return err;
    struct port *port = port_from_object(object);
    /* Every service talks to process 1's port, so one that floods it must
     * not keep the others (or the console's power request) out. Other
     * ports keep the plain limit: a desktop client may send bursts. */
    if (process_is_init(self()))
        port->shared = true;
    err = port_publish(port, name);
    kobject_put(object);
    return err;
}

static int64_t sys_port_lookup(uint64_t user_name, uint64_t a2, uint64_t a3,
                               uint64_t a4, uint64_t a5)
{
    (void)a2; (void)a3; (void)a4; (void)a5;
    char name[PORT_NAME_MAX];
    long length = copy_string_from_user(name, (const char *)user_name, sizeof name);
    if (length < 0)
        return length == -ENAMETOOLONG ? -ENOENT : length;
    struct port *port = port_lookup(name);
    if (port == NULL)
        return -ENOENT;
    int handle = handle_install(&self()->handles, &port->object,
                                RIGHT_SEND | RIGHT_TRANSFER);
    kobject_put(&port->object);
    return handle;
}

static int64_t sys_port_send(uint64_t handle, uint64_t data, uint64_t size,
                             uint64_t attach, uint64_t attach_rights)
{
    if (size > PORT_MESSAGE_MAX)
        return -EMSGSIZE;
    uint8_t buffer[PORT_MESSAGE_MAX];
    if (copy_from_user(buffer, (const void *)data, size) < 0)
        return -EFAULT;

    struct process *me = self();
    struct kobject *port;
    int err = handle_get(&me->handles, handle_from_user(handle), KOBJECT_PORT, RIGHT_SEND, &port, NULL);
    if (err < 0)
        return err;

    /* An attached handle: must be transferable. The receiver gets at most
     * the rights we have, at most the ones asked for, and never RECEIVE. */
    struct kobject *attached = NULL;
    uint32_t rights = 0;
    /* NO_HANDLE as a 64-bit -1 (the library's sign extension) or as a
     * 32-bit one; any other number goes to handle_from_user, which turns
     * one above 32 bits into -EBADF instead of cutting it down (G4). */
    bool none = attach == UINT64_MAX || attach == (uint32_t)NO_HANDLE;
    /* Rights for an attached handle: only the known ones (RECEIVE is
     * never passed on, below). */
    if (!none && (attach_rights & ~(uint64_t)RIGHTS_KNOWN)) {
        kobject_put(port);
        return -EINVAL;
    }
    /* (Rights with NO_HANDLE are ignored, as version 1 always did:
     * programs pass their usual rights whether they attach or not.) */
    if (!none) {
        uint32_t our_rights;
        err = handle_get(&me->handles, handle_from_user(attach), KOBJECT_ANY, RIGHT_TRANSFER,
                         &attached, &our_rights);
        if (err < 0) {
            kobject_put(port);
            return err;
        }
        rights = our_rights & (uint32_t)attach_rights & ~RIGHT_RECEIVE;
    }

    /* Who sent it, as the kernel knows it (K1): the receiver decides by
     * the account and agent, which the sender can't choose. */
    err = port_send_as(port_from_object(port), buffer, size, me->pid, me->cred.uid,
                       me->cred.agent, attached, rights);
    if (err < 0 && attached != NULL)
        kobject_put(attached);          /* not delivered: still ours */
    kobject_put(port);
    return err;
}

/* Tests only (K889): the next receive by a program of the chosen name
 * ("abiprobe", or another for port_test_fail_attached_info_copy_for) that
 * installs an attached handle fails the info copy after the install, as a
 * second thread unmapping `info_out` would make it. The name is set only
 * while the flag is clear, before the program starts. */
static bool fail_attached_info_copy;
static char fail_attached_program[PROGRAM_NAME_MAX] = "abiprobe";

void port_test_fail_attached_info_copy_for(const char *program, bool fail)
{
    KASSERT(ktest_is_running());
    if (fail)
        strlcpy(fail_attached_program, program, sizeof fail_attached_program);
    __atomic_store_n(&fail_attached_info_copy, fail, __ATOMIC_RELEASE);
}

void port_test_fail_attached_info_copy(bool fail)
{
    port_test_fail_attached_info_copy_for("abiprobe", fail);
}

bool port_test_fail_attached_info_copy_pending(void)
{
    return __atomic_load_n(&fail_attached_info_copy, __ATOMIC_ACQUIRE);
}

/* SYS_PORT_RECEIVE and SYS_PORT_RECEIVE_WHO: `who` picks the info struct
 * (16 bytes, or 24 with the sender's account and agent). */
/* The tests' way into PORT_RECEIVE's window between an agent's check of
 * an attached handle and its install (agents_test.c); NULL normally. */
static void (*agent_receive_hook)(void);

void port_test_agent_receive_hook(void (*hook)(void))
{
    __atomic_store_n(&agent_receive_hook, hook, __ATOMIC_RELEASE);
}

/* For the test runner (src/test/ktest_knobs.c): switched off after every
 * test; true if it was still on. */
bool port_test_agent_receive_hook_disarm(void)
{
    return __atomic_exchange_n(&agent_receive_hook, NULL, __ATOMIC_ACQ_REL) != NULL;
}

static int64_t port_receive_common(uint64_t handle, uint64_t buffer, uint64_t capacity,
                                   uint64_t info_out, uint64_t timeout_ms, bool who)
{
    struct process *me = self();
    size_t info_size = who ? sizeof(struct port_message_who) : sizeof(struct port_message_info);
    if (!user_range_ok(buffer, capacity) || !user_range_ok(info_out, info_size))
        return -EFAULT;
    struct kobject *object;
    int err = handle_get(&me->handles, handle_from_user(handle), KOBJECT_PORT, RIGHT_RECEIVE,
                         &object, NULL);
    if (err < 0)
        return err;
    struct port *port = port_from_object(object);

    uint64_t deadline = timeout_ms == TIMEOUT_FOREVER ? WAIT_FOREVER
                      : timeout_ms == 0 ? timer_ticks()       /* just look */
                      : timer_deadline_ms(timeout_ms);
    struct port_message *message;
    err = port_receive(port, &message, deadline);
    if (err < 0) {
        kobject_put(object);
        return err;
    }

    /* Deliver: data and info first. If the program's buffers are bad or
     * too small, the message goes back into the queue, untouched. */
    /* The 16-byte struct is the first part of the 24-byte one. */
    _Static_assert(offsetof(struct port_message_who, size) ==
                       offsetof(struct port_message_info, size) &&
                   sizeof(struct port_message_info) == 16 &&
                   sizeof(struct port_message_who) == 24, "port info layout");
    struct port_message_who info = {
        .sender_pid = message->sender_pid,
        .handle = NO_HANDLE,
        .size = message->size,
        .sender_uid = message->sender_uid,
        .sender_agent = message->sender_agent,
    };
    if (message->size > capacity)
        err = -EMSGSIZE;
    else if (copy_to_user((void *)buffer, message->data, message->size) < 0 ||
             copy_to_user((void *)info_out, &info, info_size) < 0)
        err = -EFAULT;
    if (err < 0) {
        if (err == -EMSGSIZE)
            copy_to_user((void *)info_out, &info, info_size);   /* tell the size */
        port_message_return(port, message);
        kobject_put(object);
        return err;
    }

    /* Then the attached handle, into OUR table. If the table is full, the
     * object is dropped and the program sees NO_HANDLE - and a refusal at
     * the group's handle limit is not the group's own (the sender caused
     * it), so it never ends the group (review of K1430, M1). */
    /* An agent gets a handle only if it may hold it NOW: a kind agents
     * hold, covered by its grants - a file parked in a port queue during
     * a revocation must not come back (audit 6). Refused (recorded): the
     * message without it. The check and the install are one step against
     * a revocation (K889 review): its closing scans the table under
     * agent_map_lock, so a grant taken back after the check finds the
     * handle installed and closes it. */
    int64_t result = message->size;
    bool agent = message->attached != NULL && me->cred.agent != 0;
    if (agent) {
        mutex_lock(&me->agent_map_lock);
        void (*hook)(void) = __atomic_load_n(&agent_receive_hook, __ATOMIC_ACQUIRE);
        if (agent_received_handle_check(me->cred.agent, message->attached,
                                        message->attached_rights) < 0) {
            kobject_put(message->attached);
            message->attached = NULL;
        } else if (hook != NULL) {
            hook();                     /* the tests' window: checked, not installed */
        }
    }
    if (message->attached != NULL) {
        uint32_t generation = 0;
        int h = handle_install_received(&me->handles, message->attached,
                                        message->attached_rights, &generation);
        if (h >= 0) {
            info.handle = h;
            bool fail = __atomic_load_n(&fail_attached_info_copy, __ATOMIC_ACQUIRE) &&
                        strcmp(me->name, fail_attached_program) == 0 &&
                        __atomic_exchange_n(&fail_attached_info_copy, false, __ATOMIC_ACQ_REL);
            if (fail || copy_to_user((void *)info_out, &info, info_size) < 0) {
                /* The program can't be told its handle (another thread
                 * unmapped `info_out`; K889: the handle stayed, never
                 * told). Another of its threads may already have used the
                 * number - guessable, the lowest free one - e.g. taken a
                 * POSIX lock through it, so the handle is closed the
                 * normal way, close callbacks and all (they can't be
                 * undone - a port's receiver or a socket would be gone -
                 * so the message is not put back: it is consumed, and the
                 * program, which pulled its own buffer away, gets -EFAULT).
                 * Only if the slot is still this install: one the
                 * program closed and got filled again, even with the same
                 * object, is its own now (review of K889). */
                handle_close_installed(&me->handles, h, message->attached, generation);
                result = -EFAULT;
            }
        }
    }
    /* One way out, so the agent's map lock is always given back (audit 7,
     * K960: this path once returned with it held - the agent's next open
     * panicked on the recursive lock and every revocation hung). */
    if (agent)
        mutex_unlock(&me->agent_map_lock);
    /* K1433: a service that took an agent's message may record one
     * refusal of it in the agent's action record (AGENT_SERVICE_REFUSED). */
    if (result >= 0 && message->sender_agent != 0 && process_may_record_service_refusals(me))
        process_agent_message_taken(me, message->sender_agent, message->sender_pid);
    port_message_free(message);
    kobject_put(object);
    return result;
}

static int64_t sys_port_receive(uint64_t handle, uint64_t buffer, uint64_t capacity,
                                uint64_t info_out, uint64_t timeout_ms)
{
    return port_receive_common(handle, buffer, capacity, info_out, timeout_ms, false);
}

static int64_t sys_port_receive_who(uint64_t handle, uint64_t buffer, uint64_t capacity,
                                    uint64_t info_out, uint64_t timeout_ms)
{
    return port_receive_common(handle, buffer, capacity, info_out, timeout_ms, true);
}

/* -------------------------------------------------------- the dispatcher -- */

static const syscall_function syscall_table[SYS_COUNT] = {
    [SYS_EXIT]          = sys_exit,
    [SYS_CONSOLE_WRITE] = sys_console_write,
    [SYS_CONSOLE_READ]  = sys_console_read,
    [SYS_SLEEP]         = sys_sleep,
    [SYS_UPTIME]        = sys_uptime,
    [SYS_TIME]          = sys_time,
    [SYS_GETPID]        = sys_getpid,
    [SYS_SPAWN]         = sys_spawn,
    [SYS_WAIT]          = sys_wait,
    [SYS_KILL]          = sys_kill,
    [SYS_YIELD]         = sys_yield,
    [SYS_MEMORY_MAP]    = sys_memory_map,
    [SYS_MEMORY_UNMAP]  = sys_memory_unmap,
    [SYS_HANDLE_CLOSE]  = sys_handle_close,
    [SYS_SHM_CREATE]    = sys_shm_create,
    [SYS_SHM_MAP]       = sys_shm_map,
    [SYS_PORT_CREATE]   = sys_port_create,
    [SYS_PORT_PUBLISH]  = sys_port_publish,
    [SYS_PORT_LOOKUP]   = sys_port_lookup,
    [SYS_PORT_SEND]     = sys_port_send,
    [SYS_PORT_RECEIVE]  = sys_port_receive,
    [SYS_FILE_OPEN]     = sys_file_open,
    [SYS_FILE_READ]     = sys_file_read,
    [SYS_FILE_WRITE]    = sys_file_write,
    [SYS_FILE_SEEK]     = sys_file_seek,
    [SYS_FILE_TRUNCATE] = sys_file_truncate,
    [SYS_FILE_FSTAT]    = sys_file_fstat,
    [SYS_DIR_READ]      = sys_dir_read,
    [SYS_FILE_STAT]     = sys_file_stat,
    [SYS_DIR_CREATE]    = sys_dir_create,
    [SYS_FILE_DELETE]   = sys_file_delete,
    [SYS_DIR_DELETE]    = sys_dir_delete,
    [SYS_RENAME]        = sys_rename,
    [SYS_FS_SYNC]       = sys_fs_sync,
    [SYS_FS_INFO]       = sys_fs_info,
    [SYS_CHDIR]         = sys_chdir,
    [SYS_GETCWD]        = sys_getcwd,
    [SYS_INPUT_OPEN]    = sys_input_open,
    [SYS_TERMINAL_OPEN] = sys_terminal_open,
    [SYS_TERMINAL_READ] = sys_terminal_read,
    [SYS_TERMINAL_WRITE] = sys_terminal_write,
    [SYS_LOGIN]          = sys_login,
    [SYS_INPUT_READ]    = sys_input_read,
    [SYS_INPUT_STATE]   = sys_input_state,
    [SYS_DISPLAY_OPEN]    = sys_display_open,
    [SYS_DISPLAY_INFO]    = sys_display_info,
    [SYS_DISPLAY_PRESENT] = sys_display_present,
    [SYS_HANDLE_WAIT]     = sys_handle_wait,
    [SYS_POWER]           = sys_power,
    [SYS_SYSTEM_INFO]     = sys_system_info,
    [SYS_PROCESS_LIST]    = sys_process_list,
    [SYS_CPU_STATS]       = sys_cpu_stats,
    [SYS_PROCESS_END]     = sys_process_end,
    [SYS_CHMOD]           = sys_chmod,
    [SYS_CHOWN]           = sys_chown,
    [SYS_IDENTITY]        = sys_identity,
    [SYS_ACCOUNT_LIST]    = sys_account_list,
    [SYS_CLIPBOARD_SET]   = sys_clipboard_set,
    [SYS_CLIPBOARD_GET]   = sys_clipboard_get,
    [SYS_CLIPBOARD_INFO]  = sys_clipboard_info,
    [SYS_CLIPBOARD_CLEAR] = sys_clipboard_clear,
    [SYS_AUDIO]           = sys_audio,          /* proc/syscall_audio.c */
    [SYS_NET]             = net_syscall,         /* net/net.c [net] */
    [SYS_VOLUME]          = sys_volume,          /* proc/syscall_volume.c */
    [SYS_DISK]            = sys_disk,            /* proc/syscall_disk.c */
    [SYS_INPUT_CONFIG]    = sys_input_config,    /* proc/syscall_input.c */
    [SYS_STATS]           = sys_stats,           /* proc/syscall_stats.c */
    [SYS_SOCKET]          = socket_syscall,      /* net/socket.c */
    [SYS_THREAD]          = sys_thread,          /* proc/syscall_thread.c */
    [SYS_FUTEX]           = sys_futex,           /* proc/syscall_thread.c */
    [SYS_SECURITY]        = security_syscall,    /* security/service.c */
    [SYS_SCHED]           = sys_sched,           /* proc/syscall_thread.c */
    [SYS_PIPE]            = sys_pipe,            /* proc/pipe.c */
    [SYS_SIGNAL]          = sys_signal,          /* proc/signal.c */
    [SYS_CLOCK]           = sys_clock,           /* sched/clock.c */
    [SYS_MEMORY]          = sys_memory,          /* proc/syscall_memory.c */
    [SYS_HWINFO]          = sys_hwinfo,          /* proc/syscall_hwinfo.c */
    [SYS_PROCESS]         = sys_process,         /* proc/syscall_process.c */
    [SYS_SESSION]         = session_syscall,     /* session/session.c */
    [SYS_LOCK]            = sys_lock,            /* proc/syscall_lock.c */
    [SYS_INIT]            = sys_init,            /* proc/syscall_process.c */
    [SYS_LINK]            = sys_link,            /* proc/syscall_file.c */
    [SYS_LOG]             = sys_log,             /* proc/program_log.c */
    [SYS_POWER_POLICY]    = sys_power_policy,    /* proc/syscall_hwinfo.c */
    [SYS_CONSOLE_INFO]    = sys_console_info,
    [SYS_CONSOLE_MODE]    = sys_console_mode,    /* proc/console_mode.c */
    [SYS_FILE_SYNC]       = sys_file_sync,       /* proc/syscall_file.c */
    [SYS_FILE_REPLACE]    = sys_file_replace,
    [SYS_FILE_PREAD]      = sys_file_pread,      /* proc/syscall_file.c */
    [SYS_FILE_PWRITE]     = sys_file_pwrite,     /* proc/syscall_file.c */
    [SYS_ACCOUNT]         = sys_account,         /* session/account_sys.c */
    [SYS_FILE_TIMES]      = sys_file_times,      /* proc/syscall_file.c */
    [SYS_CAMERA]          = sys_camera,          /* proc/syscall_camera.c */
    [SYS_PORT_RECEIVE_WHO] = sys_port_receive_who,
    [SYS_FILE_BENEATH]    = sys_file_beneath,    /* proc/syscall_file.c */
    [SYS_CLIPBOARD_HISTORY] = sys_clipboard_history,
};

/*
 * K872: a `syscall` in the last two bytes of user space leaves its return
 * address in RCX as USER_SPACE_END - not canonical, and an iretq there
 * faults in ring 0 (idt.c catches that too, as a last net). Such a call
 * is never run: the program ends as for any other impossible jump. (No
 * program can get there today - nothing executable is mapped above the
 * image - but executable mappings, a JIT's, would make it possible.)
 * Counted for the tests.
 */
static uint64_t calls_from_the_edge;

uint64_t syscall_refused_at_the_edge(void)
{
    return __atomic_load_n(&calls_from_the_edge, __ATOMIC_RELAXED);
}

__attribute__((noreturn)) static void syscall_from_the_edge(void)
{
    __atomic_add_fetch(&calls_from_the_edge, 1, __ATOMIC_RELAXED);
    struct process *p = process_current();
    klog_warn("'%s' (process %ld): a system call at the very end of user space, which "
              "can't return: ended", p->name, process_pid(p));
    process_exit(EXIT_SIGNALED(SIGSEGV));
}

/* Called by syscall_entry (user_entry.asm) with interrupts enabled. */
#ifndef KOVALEN_RELEASE
/* ------------------------------------ the user-space fault switch -- */
/* K1448, proc/syscall_test_fault.h. Test kernels only. */
static struct {
    struct spinlock lock;
    char     program[PROGRAM_NAME_MAX];
    uint64_t number, op;
    int      error;
    unsigned left, hits, poison_arg;
    size_t   poison_bytes;
} test_fault = { .lock = SPINLOCK_INIT("syscall test fault") };
static bool test_fault_armed;           /* the one load every call pays */

void syscall_test_fault_arm(const char *program, uint64_t number, uint64_t op, int error,
                            unsigned count, unsigned poison_arg, size_t poison_bytes)
{
    KASSERT(error < 0 && count > 0 && poison_arg <= 5 && poison_bytes <= PAGE_SIZE);
    uint64_t flags = spin_lock_irqsave(&test_fault.lock);
    strlcpy(test_fault.program, program, sizeof test_fault.program);
    test_fault.number = number;
    test_fault.op = op;
    test_fault.error = error;
    test_fault.left = count;
    test_fault.hits = 0;
    test_fault.poison_arg = poison_arg;
    test_fault.poison_bytes = poison_arg != 0 ? poison_bytes : 0;
    __atomic_store_n(&test_fault_armed, true, __ATOMIC_RELEASE);
    spin_unlock_irqrestore(&test_fault.lock, flags);
}

unsigned syscall_test_fault_hits(void)
{
    uint64_t flags = spin_lock_irqsave(&test_fault.lock);
    unsigned hits = test_fault.hits;
    spin_unlock_irqrestore(&test_fault.lock, flags);
    return hits;
}

bool syscall_test_fault_disarm(void)
{
    uint64_t flags = spin_lock_irqsave(&test_fault.lock);
    bool was = test_fault.left > 0;
    test_fault.left = 0;
    __atomic_store_n(&test_fault_armed, false, __ATOMIC_RELEASE);
    spin_unlock_irqrestore(&test_fault.lock, flags);
    return was;
}

/* Is this call one to fail? Then *result is its error (the output
 * poisoned first, if asked). */
static bool test_fault_take(uint64_t number, const struct interrupt_frame *frame,
                            int64_t *result)
{
    const uint64_t args[5] = { frame->rdi, frame->rsi, frame->rdx, frame->r10, frame->r8 };
    struct process *me = process_current();
    if (me == NULL)
        return false;
    uint64_t flags = spin_lock_irqsave(&test_fault.lock);
    bool take = test_fault.left > 0 && number == test_fault.number &&
                (test_fault.op == SYSCALL_TEST_FAULT_ANY_OP || args[0] == test_fault.op) &&
                strcmp(me->name, test_fault.program) == 0;
    unsigned poison_arg = 0;
    size_t poison_bytes = 0;
    if (take) {
        *result = test_fault.error;
        test_fault.hits++;
        poison_arg = test_fault.poison_arg;
        poison_bytes = test_fault.poison_bytes;
        if (--test_fault.left == 0)
            __atomic_store_n(&test_fault_armed, false, __ATOMIC_RELEASE);
    }
    spin_unlock_irqrestore(&test_fault.lock, flags);
    if (take && poison_arg != 0 && poison_bytes > 0) {
        static const uint8_t poison[256] = { [0 ... 255] = 0xA5 };
        uint64_t at = args[poison_arg - 1];
        for (size_t done = 0; done < poison_bytes; done += sizeof poison) {
            size_t n = poison_bytes - done < sizeof poison ? poison_bytes - done : sizeof poison;
            if (copy_to_user((void *)(at + done), poison, n) < 0)
                break;                  /* a bad address: the error alone */
        }
    }
    return take;
}
#endif

void syscall_dispatch(struct interrupt_frame *frame)
{
    /* The return address first (K872, above): one compare. */
    if (__builtin_expect(frame->rip >= USER_SPACE_END, 0))
        syscall_from_the_edge();
    uint64_t number = frame->rax;
    int64_t result;
    signal_syscall_enter(frame);        /* which call, for restarting it */
    /* A program running as an AGENT (security/agents.h): only the calls
     * in an agent's lot (one load and a branch for every other program). */
    uint32_t agent = thread_current()->cred.agent;
    /* The table is indexed by `slot`, never by `number`: while the bounds
     * check is still being guessed, a number past the table must not
     * fetch a "function" from memory after it (Spectre v1; spec.h). */
    uint64_t slot = spec_index(number, SYS_COUNT);
    if (number >= SYS_COUNT || syscall_table[slot] == NULL)
        result = -ENOSYS;
    else if (agent != 0 && (result = agent_syscall_gate(agent, slot, frame->rdi)) < 0)
        ;                               /* refused, and recorded */
#ifndef KOVALEN_RELEASE
    else if (__builtin_expect(__atomic_load_n(&test_fault_armed, __ATOMIC_ACQUIRE), 0) &&
             test_fault_take(slot, frame, &result))
        ;                               /* the test kernel's fault switch (K1448) */
#endif
    else
        result = syscall_table[slot](frame->rdi, frame->rsi, frame->rdx,
                                       frame->r10, frame->r8);
    frame->rax = (uint64_t)result;

    /* Killed while in the kernel? Then don't go back to the program. A
     * signal's handler runs now, or an interrupted call is restarted. */
    process_return_to_user_check(frame);
}
