/*
 * terminal.c - the console of a terminal window. See terminal.h.
 *
 * Two rings, one lock:
 *
 *     output  the shell and its programs write, the window reads (64 KiB:
 *             a long `ls` must not stall the shell on every line)
 *     input   the window writes what is typed, the shell / the foreground
 *             program reads
 *
 * The lock is a spinlock taken with interrupts off, as the wait queues
 * want it. Nothing here prints while holding it (kprintf could end up
 * here again).
 */
#include "proc/handover.h"
#include "proc/terminal.h"
#include "proc/object.h"
#include "proc/account_limits.h"
#include "proc/process.h"
#include "proc/console_mode.h"
#include "proc/uaccess.h"
#include "abi/syscall.h"
#include "input/tty.h"
#include "sched/thread.h"
#include "sched/wait.h"
#include "sched/poll.h"
#include "sync/spinlock.h"
#include "mm/kheap.h"
#include "lib/format.h"
#include "lib/string.h"
#include "lib/errno.h"
#include "lib/klog.h"
#include "fs/vfs.h"
#include "shell/shell.h"
#include "arch/x86_64/idt.h"

/* At most TERMINALS_MAX terminal windows at once: each has a kernel
 * thread and 65 KiB of buffers, and a program must not be able to open
 * them without end. One account other than root may have
 * ACCOUNT_TERMINALS_MAX of them, and all such accounts together leave
 * TERMINALS_ROOT_RESERVE for root (K153, proc/account_limits.h). */

/* Bytes of input taken per SYS_TERMINAL_WRITE (on the kernel stack). */
#define WRITE_CHUNK 1024
/* Bytes of output handed over per SYS_TERMINAL_READ at most. */
#define READ_MAX    (64 * 1024)

struct terminal {
    struct kobject    object;           /* first: see proc/object.h */
    struct spinlock   lock;

    char             *output;           /* TERMINAL_OUTPUT_SIZE bytes */
    size_t            out_head, out_tail;   /* write at head, read at tail */
    char              input[TERMINAL_INPUT_SIZE];
    size_t            in_head, in_tail;

    struct wait_queue readers;          /* input readers                  */
    struct wait_queue writers;          /* waiting for room in the output */
    struct wait_queue foreground_waiters;

    uint64_t          interrupts;       /* Ctrl+C presses                 */
    /* Who had the keyboard at the last press (0: the shell; K892): the
     * kernel's shell may look up to 50 ms later, when that program may
     * have ended and the keyboard gone back to kosh - whose background
     * jobs a Ctrl+C was never meant for. */
    int64_t           interrupt_holder;
    int64_t           foreground;       /* pid, 0: the shell              */
    struct handover   handed;           /* who gave it with SYS_CONSOLE_MODE's
                                           CONSOLE_FOREGROUND_SET, a chain
                                           (proc/handover.h; empty: the
                                           kernel shell did)              */
    uint64_t          foreground_generation;
    int64_t           owner;            /* the window's program           */
    bool              hung_up;          /* the window let go              */
    bool              shell_done;       /* the shell ended                */
    uint32_t          uid;              /* the account it is counted against */
    struct console_state console;       /* its mode, line editing         */
};

static struct spinlock count_lock = SPINLOCK_INIT("terminal count");
static unsigned terminal_count;         /* all terminals                  */
static unsigned others_count;           /* of them, accounts' but root's  */

/* Count a new terminal for `uid`: false if the system has TERMINALS_MAX,
 * or (not root) the others have all but the root reserve, or this account
 * its share. */
static bool count_take(uint32_t uid)
{
    bool root = uid == UID_ROOT;
    uint64_t flags = spin_lock_irqsave(&count_lock);
    bool ok = terminal_count < TERMINALS_MAX &&
              (root || others_count < TERMINALS_MAX - TERMINALS_ROOT_RESERVE);
    if (ok && !root)
        ok = account_charge(uid, ACCOUNT_TERMINALS, 1);
    if (ok) {
        terminal_count++;
        if (!root)
            others_count++;
    }
    spin_unlock_irqrestore(&count_lock, flags);
    return ok;
}

void terminal_counts(unsigned *all, unsigned *others)
{
    uint64_t flags = spin_lock_irqsave(&count_lock);
    *all = terminal_count;
    *others = others_count;
    spin_unlock_irqrestore(&count_lock, flags);
}

static void count_give(uint32_t uid)
{
    uint64_t flags = spin_lock_irqsave(&count_lock);
    terminal_count--;
    if (uid != UID_ROOT)
        others_count--;
    account_release(uid, ACCOUNT_TERMINALS, 1);
    spin_unlock_irqrestore(&count_lock, flags);
}

/* ------------------------------------------------------------- rings -- */

static size_t out_used(const struct terminal *t)
{
    return (t->out_head - t->out_tail) % TERMINAL_OUTPUT_SIZE;
}

static size_t out_room(const struct terminal *t)
{
    return TERMINAL_OUTPUT_SIZE - 1 - out_used(t);    /* one slot stays empty */
}

static size_t in_used(const struct terminal *t)
{
    return (t->in_head - t->in_tail) % TERMINAL_INPUT_SIZE;
}

static size_t in_room(const struct terminal *t)
{
    return TERMINAL_INPUT_SIZE - 1 - in_used(t);
}

/* --------------------------------------------------------- the object -- */

static void terminal_destroy(struct kobject *object)
{
    struct terminal *t = (struct terminal *)object;
    uint32_t uid = t->uid;
    kfree(t->output);
    kfree(t);
    count_give(uid);
}

/* The window closed its handle (or ended): hang up. Everyone waiting
 * wakes: the shell sees -EPIPE and ends, programs too. */
static void terminal_handle_closed(struct kobject *object, uint32_t rights)
{
    (void)rights;
    struct terminal *t = (struct terminal *)object;
    uint64_t flags = spin_lock_irqsave(&t->lock);
    t->hung_up = true;
    t->out_tail = t->out_head;          /* nobody will show it */
    wait_queue_wake_all(&t->readers);
    wait_queue_wake_all(&t->writers);
    wait_queue_wake_all(&t->foreground_waiters);
    spin_unlock_irqrestore(&t->lock, flags);
}

static uint32_t terminal_poll(struct kobject *object, uint32_t rights)
{
    (void)rights;
    struct terminal *t = (struct terminal *)object;
    uint64_t flags = spin_lock_irqsave(&t->lock);
    uint32_t ready = (out_used(t) > 0 ? HANDLE_READABLE : 0) |
                     (t->shell_done ? HANDLE_HUNG_UP : 0);
    spin_unlock_irqrestore(&t->lock, flags);
    return ready;
}

static const struct kobject_ops terminal_ops = {
    .destroy = terminal_destroy,
    .handle_closed = terminal_handle_closed,
    .poll = terminal_poll,
};

void terminal_get(struct terminal *t)
{
    kobject_get(&t->object);
}

void terminal_put(struct terminal *t)
{
    kobject_put(&t->object);
}

struct terminal *terminal_current(void)
{
    if (in_interrupt())
        return NULL;
    struct thread *self = thread_current();
    if (self == NULL)
        return NULL;
    if (self->process != NULL)
        return self->process->terminal;
    return self->terminal;
}

/* ------------------------------------------------------------ output -- */

long terminal_write(struct terminal *t, const char *data, size_t length, bool interruptible)
{
    bool may_block = sched_may_block();
    size_t done = 0;
    long result = 0;
    uint64_t flags = spin_lock_irqsave(&t->lock);
    while (done < length) {
        if (t->hung_up) {
            done = length;              /* thrown away, as if shown */
            break;
        }
        size_t room = out_room(t);
        if (room == 0) {
            if (!may_block)
                break;                  /* can't wait: drop the rest */
            /* A kernel print (not interruptible: a signal must not cut
             * it) still ends when the thread is asked to stop - else a
             * program whose window stopped reading would be unkillable
             * in its crash report (audit 7, K963). */
            int err = interruptible
                ? wait_queue_wait_interruptible(&t->writers, &t->lock, WAIT_FOREVER)
                : wait_queue_wait_killable(&t->writers, &t->lock, WAIT_FOREVER);
            if (err == -EINTR) {
                result = -EINTR;
                break;
            }
            continue;
        }
        size_t n = length - done < room ? length - done : room;
        for (size_t i = 0; i < n; i++) {
            t->output[t->out_head] = data[done + i];
            t->out_head = (t->out_head + 1) % TERMINAL_OUTPUT_SIZE;
        }
        done += n;
    }
    spin_unlock_irqrestore(&t->lock, flags);
    poll_notify(&t->object);            /* the window has something to show */
    if (result < 0 && done == 0)
        return result;
    return (long)done;
}

/* kprintf collects its characters here and hands them over in pieces. */
struct print_buffer {
    struct terminal *t;
    size_t           length;
    char             text[128];
};

static void print_emit(char c, void *context)
{
    struct print_buffer *b = context;
    b->text[b->length++] = c;
    if (b->length == sizeof b->text) {
        terminal_write(b->t, b->text, b->length, false);
        b->length = 0;
    }
}

void terminal_vprintf(struct terminal *t, const char *format, va_list args)
{
    struct print_buffer b = { .t = t, .length = 0 };
    kvformat(print_emit, &b, format, args);
    if (b.length > 0)
        terminal_write(t, b.text, b.length, false);
}

/* ------------------------------------------------------------- input -- */

long terminal_read(struct terminal *t, char *out, size_t max, bool interruptible)
{
    return terminal_read_until(t, out, max, interruptible, WAIT_FOREVER);
}

/* terminal_read_until, and with `gated` terminal_read_gated (terminal.h). */
static long read_common(struct terminal *t, char *out, size_t max, bool interruptible,
                        uint64_t deadline, bool gated, uint64_t gate)
{
    sched_assert_may_block();
    if (max == 0)
        return 0;
    uint64_t flags = spin_lock_irqsave(&t->lock);
    long result = 0;
    bool timed_out = false;
    for (;;) {
        /* Before the bytes and after every wake-up: a reader that is no
         * longer the terminal's foreground takes nothing (K1066). */
        if (gated && t->foreground_generation != gate) {
            result = -ESTALE;
            break;
        }
        if (in_used(t) != 0)
            break;
        if (t->hung_up) {
            result = -EPIPE;
            break;
        }
        int err = interruptible
            ? wait_queue_wait_interruptible(&t->readers, &t->lock, deadline)
            : wait_queue_wait_idle(&t->readers, &t->lock, deadline);
        if (err == -EINTR) {
            result = -EINTR;
            break;
        }
        if (err == -ETIMEDOUT && in_used(t) == 0) {
            timed_out = true;
            break;
        }
    }
    if (result == 0 && !timed_out) {
        size_t count = 0;
        while (count < max && t->in_head != t->in_tail) {
            out[count++] = t->input[t->in_tail];
            t->in_tail = (t->in_tail + 1) % TERMINAL_INPUT_SIZE;
        }
        result = (long)count;
    }
    spin_unlock_irqrestore(&t->lock, flags);
    return result;
}

long terminal_read_until(struct terminal *t, char *out, size_t max, bool interruptible,
                         uint64_t deadline)
{
    return read_common(t, out, max, interruptible, deadline, false, 0);
}

long terminal_read_gated(struct terminal *t, char *out, size_t max, uint64_t deadline,
                         uint64_t gate)
{
    return read_common(t, out, max, true, deadline, true, gate);
}

/* Lock held. Whole or nothing, so a reader never sees half a sequence. */
static bool put_input_locked(struct terminal *t, const char *bytes, size_t n)
{
    if (n == 0 || n > in_room(t))
        return false;
    for (size_t i = 0; i < n; i++) {
        t->input[t->in_head] = bytes[i];
        t->in_head = (t->in_head + 1) % TERMINAL_INPUT_SIZE;
    }
    wait_queue_wake_all(&t->readers);
    return true;
}

void terminal_discard_input(struct terminal *t)
{
    uint64_t flags = spin_lock_irqsave(&t->lock);
    t->in_tail = t->in_head;
    spin_unlock_irqrestore(&t->lock, flags);
}

struct console_state *terminal_console(struct terminal *t)
{
    return &t->console;
}

uint64_t terminal_interrupts(struct terminal *t)
{
    uint64_t flags = spin_lock_irqsave(&t->lock);
    uint64_t n = t->interrupts;
    spin_unlock_irqrestore(&t->lock, flags);
    return n;
}

int64_t terminal_interrupt_holder(struct terminal *t)
{
    uint64_t flags = spin_lock_irqsave(&t->lock);
    int64_t pid = t->interrupt_holder;
    spin_unlock_irqrestore(&t->lock, flags);
    return pid;
}

bool terminal_hung_up(struct terminal *t)
{
    uint64_t flags = spin_lock_irqsave(&t->lock);
    bool gone = t->hung_up;
    spin_unlock_irqrestore(&t->lock, flags);
    return gone;
}

/* -------------------------------------------------------- foreground -- */

void terminal_set_foreground(struct terminal *t, int64_t pid)
{
    terminal_hand_foreground(t, pid, 0);
}

void terminal_hand_foreground(struct terminal *t, int64_t pid, int64_t by)
{
    uint64_t flags = spin_lock_irqsave(&t->lock);
    handover_give(&t->handed, &t->foreground, pid, by);
    __atomic_store_n(&t->foreground_generation, t->foreground_generation + 1,
                     __ATOMIC_RELEASE);
    wait_queue_wake_all(&t->foreground_waiters);
    wait_queue_wake_all(&t->readers);   /* K1066: each looks again */
    spin_unlock_irqrestore(&t->lock, flags);
}

uint64_t terminal_gate_generation(struct terminal *t)
{
    return __atomic_load_n(&t->foreground_generation, __ATOMIC_ACQUIRE);
}

void terminal_gate_changed(struct terminal *t)
{
    uint64_t flags = spin_lock_irqsave(&t->lock);
    __atomic_store_n(&t->foreground_generation, t->foreground_generation + 1,
                     __ATOMIC_RELEASE);
    wait_queue_wake_all(&t->foreground_waiters);
    wait_queue_wake_all(&t->readers);
    spin_unlock_irqrestore(&t->lock, flags);
}

int64_t terminal_foreground(struct terminal *t, int64_t *handed_by)
{
    uint64_t flags = spin_lock_irqsave(&t->lock);
    int64_t pid = t->foreground;
    if (handed_by != NULL)
        *handed_by = handover_top(&t->handed);
    spin_unlock_irqrestore(&t->lock, flags);
    return pid;
}

void terminal_process_ended(struct terminal *t, int64_t pid)
{
    uint64_t flags = spin_lock_irqsave(&t->lock);
    /* The keyboard goes back to the program that handed it over (kosh,
     * waiting for this one), before it hears of the end. */
    if (handover_ended(&t->handed, &t->foreground, pid) != 0) {
        __atomic_store_n(&t->foreground_generation, t->foreground_generation + 1,
                     __ATOMIC_RELEASE);
        wait_queue_wake_all(&t->foreground_waiters);
        wait_queue_wake_all(&t->readers);   /* K1066 */
    }
    spin_unlock_irqrestore(&t->lock, flags);
}

int terminal_wait_for_foreground(struct terminal *t, struct process *p, uint64_t *gate)
{
    for (;;) {
        uint64_t flags = spin_lock_irqsave(&t->lock);
        if (t->hung_up) {
            spin_unlock_irqrestore(&t->lock, flags);
            return -EPIPE;
        }
        int64_t foreground = t->foreground;
        uint64_t generation = t->foreground_generation;
        spin_unlock_irqrestore(&t->lock, flags);

        /* Asked outside our lock: process.c takes its own. A background
         * job of this terminal and what it starts are not in front, though
         * the shell that started them is (K1066). The generation goes
         * with the answer: a change after it is seen by the read. */
        if (process_in_job(p, foreground)) {
            if (gate != NULL)
                *gate = generation;
            return 0;
        }

        flags = spin_lock_irqsave(&t->lock);
        int err = 0;
        while (err == 0 && generation == t->foreground_generation && !t->hung_up)
            err = wait_queue_wait_interruptible(&t->foreground_waiters, &t->lock,
                                                WAIT_FOREVER);
        spin_unlock_irqrestore(&t->lock, flags);
        if (err == -EINTR)
            return -EINTR;
    }
}

int64_t terminal_owner(const struct terminal *t)
{
    return t->owner;
}

void terminal_shell_ended(struct terminal *t)
{
    uint64_t flags = spin_lock_irqsave(&t->lock);
    t->shell_done = true;
    t->hung_up = true;                  /* programs left over: no more input */
    wait_queue_wake_all(&t->readers);
    wait_queue_wake_all(&t->writers);   /* a full ring's writers: dropped now */
    wait_queue_wake_all(&t->foreground_waiters);
    spin_unlock_irqrestore(&t->lock, flags);
    poll_notify(&t->object);
}

/* ------------------------------------------------------ system calls -- */

struct shell_start {
    struct terminal *t;
    char             cwd[FILE_PATH_MAX];
};

static int terminal_thread(void *argument)
{
    struct shell_start *start = argument;
    struct terminal *t = start->t;
    char cwd[FILE_PATH_MAX];
    strlcpy(cwd, start->cwd, sizeof cwd);
    kfree(start);
    shell_terminal_main(t, cwd);        /* takes over our reference */
    return 0;
}

/* A new terminal with one reference (ours), counted against `uid`
 * already (count_take); NULL without memory. */
static struct terminal *terminal_make(int64_t owner, uint32_t uid)
{
    struct terminal *t = kzalloc(sizeof *t);
    char *output = kmalloc(TERMINAL_OUTPUT_SIZE);
    if (t == NULL || output == NULL) {
        kfree(t);
        kfree(output);
        return NULL;
    }
    kobject_init(&t->object, KOBJECT_TERMINAL, &terminal_ops);   /* our reference */
    t->lock = (struct spinlock)SPINLOCK_INIT("terminal");
    t->output = output;
    wait_queue_init(&t->readers, "terminal input");
    wait_queue_init(&t->writers, "terminal output");
    wait_queue_init(&t->foreground_waiters, "terminal foreground");
    t->owner = owner;
    t->uid = uid;
    console_state_init(&t->console, t);
    return t;
}

struct terminal *terminal_test_make(void)
{
    if (!count_take(0))
        return NULL;
    struct terminal *t = terminal_make(0, 0);
    if (t == NULL)
        count_give(0);
    return t;
}

bool terminal_test_type(struct terminal *t, const char *bytes, size_t n)
{
    uint64_t flags = spin_lock_irqsave(&t->lock);
    bool taken = put_input_locked(t, bytes, n);
    spin_unlock_irqrestore(&t->lock, flags);
    return taken;
}

int64_t sys_terminal_open(uint64_t cwd_address, uint64_t a2, uint64_t a3, uint64_t a4,
                          uint64_t a5)
{
    (void)a2; (void)a3; (void)a4; (void)a5;
    struct process *self = process_current();
    struct shell_start *start = kzalloc(sizeof *start);
    if (start == NULL)
        return -ENOMEM;
    /* By default the caller's own folder (a terminal opened from the
     * desktop starts in the person's home). */
    char self_cwd[FILE_PATH_MAX];
    process_get_cwd(self, self_cwd);
    strlcpy(start->cwd, self_cwd[0] == '/' ? self_cwd : "/", sizeof start->cwd);
    if (cwd_address != 0) {
        char typed[FILE_PATH_MAX];
        long n = copy_string_from_user(typed, (const char *)cwd_address, sizeof typed);
        if (n < 0) {
            kfree(start);
            return n;
        }
        if (typed[0] != '\0' && vfs_join(self_cwd, typed, start->cwd) < 0)
            strlcpy(start->cwd, "/", sizeof start->cwd);
    }

    /* Counted against the account it runs as (the shell takes the
     * caller's credentials). */
    uint32_t uid = process_cred(self).uid;
    if (!count_take(uid)) {
        kfree(start);
        return -EAGAIN;
    }

    struct terminal *t = terminal_make(process_pid(self), uid);
    if (t == NULL) {
        kfree(start);
        count_give(uid);
        return -ENOMEM;
    }

    int handle = handle_install(&self->handles, &t->object, RIGHT_READ | RIGHT_WRITE);
    if (handle < 0) {
        kfree(start);
        terminal_put(t);
        return handle;
    }
    /* The shell: a kernel thread, running as the caller (threads take
     * their creator's credentials), with our reference. */
    start->t = t;
    struct thread *shell = thread_create("terminal shell", terminal_thread, start);
    if (shell == NULL) {
        kfree(start);
        terminal_shell_ended(t);
        terminal_put(t);
        return handle;                  /* the window sees HUNG_UP at once */
    }
    thread_detach(shell);
    return handle;
}

int64_t sys_terminal_read(uint64_t h, uint64_t buffer, uint64_t capacity, uint64_t a4,
                          uint64_t a5)
{
    (void)a4; (void)a5;
    if (capacity == 0)
        return 0;
    if (!user_range_ok(buffer, capacity))
        return -EFAULT;
    struct kobject *object;
    int err = handle_get(&process_current()->handles, handle_from_user(h), KOBJECT_TERMINAL, RIGHT_READ,
                         &object, NULL);
    if (err < 0)
        return err;
    struct terminal *t = (struct terminal *)object;

    /* In pieces of a kernel-stack buffer: take one under the lock, copy
     * it out without the lock (copying to the program may fault in a
     * page), and go on while there is more and room for it - a flood of
     * output then costs one call per READ_MAX, not per KiB. */
    char chunk[1024];
    if (capacity > READ_MAX)
        capacity = READ_MAX;
    size_t done = 0;
    bool ended = false;
    while (done < capacity) {
        size_t want = capacity - done < sizeof chunk ? capacity - done : sizeof chunk;
        uint64_t flags = spin_lock_irqsave(&t->lock);
        size_t count = 0;
        while (count < want && t->out_tail != t->out_head) {
            chunk[count++] = t->output[t->out_tail];
            t->out_tail = (t->out_tail + 1) % TERMINAL_OUTPUT_SIZE;
        }
        ended = done == 0 && count == 0 && t->shell_done;
        if (count > 0)
            wait_queue_wake_all(&t->writers);
        spin_unlock_irqrestore(&t->lock, flags);
        if (count == 0)
            break;
        if (copy_to_user((char *)buffer + done, chunk, count) < 0) {
            kobject_put(object);
            return done > 0 ? (int64_t)done : -EFAULT;
        }
        done += count;
    }
    kobject_put(object);
    if (ended)
        return -EPIPE;
    return (int64_t)done;
}

int64_t sys_terminal_write(uint64_t h, uint64_t data, uint64_t size, uint64_t kind,
                           uint64_t a5)
{
    (void)a5;
    if (kind != TERMINAL_INPUT_KEYS && kind != TERMINAL_INPUT_TEXT)
        return -EINVAL;
    if (!user_range_ok(data, size))
        return -EFAULT;
    /* At most a buffer's worth per call (the window sends again). */
    if (size > WRITE_CHUNK)
        size = WRITE_CHUNK - WRITE_CHUNK % (kind == TERMINAL_INPUT_KEYS
                                            ? sizeof(struct input_event) : 1);
    struct kobject *object;
    int err = handle_get(&process_current()->handles, handle_from_user(h), KOBJECT_TERMINAL, RIGHT_WRITE,
                         &object, NULL);
    if (err < 0)
        return err;
    struct terminal *t = (struct terminal *)object;

    uint8_t copy[WRITE_CHUNK];
    int64_t result = 0;
    if (copy_from_user(copy, (const void *)data, size) < 0) {
        kobject_put(object);
        return -EFAULT;
    }
    /* Keys are translated by the mode in force (console_mode.h): Ctrl+C
     * a byte without CONSOLE_SIGNALS, Enter '\r' with CONSOLE_ENTER_CR -
     * and so are the line ends of pasted text. */
    uint32_t modes = console_mode_flags(&t->console);
    if (kind == TERMINAL_INPUT_TEXT) {
        if (modes & CONSOLE_ENTER_CR)
            for (size_t i = 0; i < size; i++)
                if (copy[i] == '\n')
                    copy[i] = '\r';
        uint64_t flags = spin_lock_irqsave(&t->lock);
        size_t n = size < in_room(t) ? size : in_room(t);
        if (n > 0)
            put_input_locked(t, (const char *)copy, n);
        spin_unlock_irqrestore(&t->lock, flags);
        result = (int64_t)n;
    } else {
        size_t count = size / sizeof(struct input_event), taken = 0;
        for (; taken < count; taken++) {
            struct input_event event;
            memcpy(&event, copy + taken * sizeof event, sizeof event);
            char bytes[TTY_SEQUENCE_MAX];
            bool interrupt;
            size_t n = tty_translate_mode(&event, bytes, &interrupt, modes);
            uint64_t flags = spin_lock_irqsave(&t->lock);
            bool put = true;
            if (interrupt) {
                t->interrupts++;
                t->interrupt_holder = t->foreground;
            }
            else if (n > 0)
                put = put_input_locked(t, bytes, n);
            spin_unlock_irqrestore(&t->lock, flags);
            /* The input is full: stop at this key and say how much was
             * taken, so the window can send the rest later (audit 6:
             * the keys past a full buffer were dropped, all reported
             * taken). */
            if (!put)
                break;
        }
        result = (int64_t)(taken * sizeof(struct input_event));
    }
    kobject_put(object);
    return result;
}
