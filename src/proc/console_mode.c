/*
 * console_mode.c - console modes: line or raw, echo or not, Ctrl+C as an
 * interrupt or a byte. See console_mode.h and abi/syscall.h
 * (SYS_CONSOLE_MODE).
 *
 * WHERE EACH PART HAPPENS
 *
 *     key pressed ──> tty.c / terminal.c: the key's bytes, by the flags
 *                     in force (Ctrl+C a byte without CONSOLE_SIGNALS,
 *                     Enter '\r' with CONSOLE_ENTER_CR) ──> input ring
 *     SYS_CONSOLE_READ ──> console_mode_read: in line mode, the line is
 *                     edited here as the reader takes bytes from the
 *                     ring, and echoed; in raw mode, min/time decide how
 *                     long to wait, and the bytes are echoed if asked
 *
 * So echo and line editing happen when a program READS, not when a key
 * is pressed - only the foreground program reads, so its keys are shown
 * in its order, and nothing is echoed into another program's screen.
 * The kernel shell does its own editing (lib/line_edit.c) straight from
 * the ring, as before; only Ctrl+C's translation reaches it, and the
 * shell resets the mode before every prompt.
 *
 * ECHO
 * Printable bytes as they are; control bytes as ^X (Linux's ECHOCTL),
 * Enter as a line end. Erasing in line mode writes "\b \b" per cell: one
 * per character, two for a ^X. Tabs count as one cell (they may be more
 * on the screen: an accepted inaccuracy).
 */
#include "proc/console_mode.h"
#include "proc/terminal.h"
#include "proc/process.h"
#include "proc/object.h"
#include "proc/uaccess.h"
#include "proc/signal.h"
#include "abi/signal.h"
#include "input/tty.h"
#include "drivers/timer.h"
#include "sched/wait.h"
#include "lib/kprintf.h"
#include "lib/string.h"
#include "lib/errno.h"
#include "mm/kheap.h"
#include "abi/syscall.h"

static struct console_state screen_console;
static bool screen_console_ready;
static struct spinlock screen_console_init_lock = SPINLOCK_INIT("console mode init");

static const struct console_mode default_mode = {
    .flags = CONSOLE_MODE_DEFAULT, .min = 1, .time = 0,
};

void console_state_init(struct console_state *s, struct terminal *t)
{
    memset(s, 0, sizeof *s);
    s->lock = (struct spinlock)SPINLOCK_INIT("console mode");
    s->terminal = t;
    s->mode = default_mode;
}

struct console_state *console_state_of(struct terminal *t)
{
    if (t != NULL)
        return terminal_console(t);
    if (!__atomic_load_n(&screen_console_ready, __ATOMIC_ACQUIRE)) {
        uint64_t flags = spin_lock_irqsave(&screen_console_init_lock);
        if (!screen_console_ready) {
            console_state_init(&screen_console, NULL);
            __atomic_store_n(&screen_console_ready, true, __ATOMIC_RELEASE);
        }
        spin_unlock_irqrestore(&screen_console_init_lock, flags);
    }
    return &screen_console;
}

uint32_t console_mode_flags(struct console_state *s)
{
    return __atomic_load_n(&s->mode.flags, __ATOMIC_ACQUIRE);
}

void console_mode_get(struct console_state *s, struct console_mode *out)
{
    uint64_t flags = spin_lock_irqsave(&s->lock);
    *out = s->mode;
    out->depth = (uint8_t)s->depth;
    out->reserved = 0;
    spin_unlock_irqrestore(&s->lock, flags);
}

/* Lock held: the mode becomes `mode`; the keys' translation follows it
 * (the screen's in tty.c; a terminal reads console_mode_flags itself).
 * What was half typed in line mode is dropped when line mode ends. */
static void apply_locked(struct console_state *s, const struct console_mode *mode)
{
    bool was_line = (s->mode.flags & CONSOLE_LINE_MODE) != 0;
    s->mode.min = mode->min;
    s->mode.time = mode->time;
    s->mode.depth = 0;
    s->mode.reserved = 0;
    __atomic_store_n(&s->mode.flags, mode->flags, __ATOMIC_RELEASE);
    if (was_line && !(mode->flags & CONSOLE_LINE_MODE)) {
        s->length = 0;
        s->ready = 0;
        s->end_of_input = false;
    }
    if (s->terminal == NULL)
        tty_set_modes(mode->flags);
}

static void clear_line_locked(struct console_state *s)
{
    s->length = 0;
    s->ready = 0;
    s->end_of_input = false;
}

/* Forget the bytes typed but not read yet (and the line being edited). */
static void discard_input(struct console_state *s)
{
    if (s->terminal != NULL)
        terminal_discard_input(s->terminal);
    else
        tty_discard_input();
    uint64_t flags = spin_lock_irqsave(&s->lock);
    clear_line_locked(s);
    spin_unlock_irqrestore(&s->lock, flags);
}

int console_mode_set(struct console_state *s, int64_t pid, const struct console_mode *mode,
                     bool flush)
{
    if ((mode->flags & ~CONSOLE_MODE_FLAGS) != 0 || mode->reserved != 0)
        return -EINVAL;
    if (flush)
        discard_input(s);
    uint64_t flags = spin_lock_irqsave(&s->lock);
    bool kept = false;
    for (unsigned i = 0; i < s->depth; i++)
        if (s->kept[i].pid == pid)
            kept = true;
    if (!kept) {
        if (s->depth == CONSOLE_MODE_DEPTH) {
            spin_unlock_irqrestore(&s->lock, flags);
            return -EBUSY;
        }
        s->kept[s->depth].pid = pid;
        s->kept[s->depth].before = s->mode;
        s->depth++;
    }
    apply_locked(s, mode);
    spin_unlock_irqrestore(&s->lock, flags);
    return 0;
}

void console_mode_reset(struct console_state *s)
{
    uint64_t flags = spin_lock_irqsave(&s->lock);
    s->depth = 0;
    apply_locked(s, &default_mode);
    clear_line_locked(s);
    spin_unlock_irqrestore(&s->lock, flags);
}

void console_mode_process_ended(struct process *p)
{
    console_mode_pid_ended(console_state_of(p->terminal), process_pid(p));
}

void console_mode_pid_ended(struct console_state *s, int64_t pid)
{
    uint64_t flags = spin_lock_irqsave(&s->lock);
    for (unsigned i = 0; i < s->depth; i++) {
        if (s->kept[i].pid != pid)
            continue;
        /* Its programs above it on the stack go with it: their modes
         * were set over its own. */
        struct console_mode before = s->kept[i].before;
        s->depth = i;
        apply_locked(s, &before);
        clear_line_locked(s);           /* its half-typed line is not the next one's */
        break;
    }
    spin_unlock_irqrestore(&s->lock, flags);
}

/* ------------------------------------------------------ reading -- */

/* Called right after a line-mode read took an ESC (tests: a foreground
 * change at that very moment). NULL but in a test. */
static void (*after_escape_for_tests)(void);

void console_mode_after_escape_for_tests(void (*hook)(void))
{
    __atomic_store_n(&after_escape_for_tests, hook, __ATOMIC_RELEASE);
}

/* Bytes from the console's input ring (interruptible). `gate`: the
 * reading gate's number the caller's foreground check was made under, or
 * NULL for none (the kernel's own readers and tests): -ESTALE, before a
 * byte is taken, once the foreground has changed since (K1066). */
static long raw_read(struct console_state *s, char *out, size_t max, uint64_t deadline,
                     const uint64_t *gate)
{
    if (s->terminal != NULL)
        return gate != NULL ? terminal_read_gated(s->terminal, out, max, deadline, *gate)
                            : terminal_read_until(s->terminal, out, max, true, deadline);
    return gate != NULL ? tty_read_gated(out, max, deadline, *gate)
                        : tty_read_until(out, max, true, deadline);
}

/* Has the foreground changed since `gate` (NULL: never asked)? */
static bool gate_moved(const struct console_state *s, const uint64_t *gate)
{
    if (gate == NULL)
        return false;
    uint64_t now = s->terminal != NULL ? terminal_gate_generation(s->terminal)
                                       : tty_gate_generation();
    return now != *gate;
}

static void show(struct console_state *s, const char *text, size_t length)
{
    if (length == 0)
        return;
    if (s->terminal != NULL)
        terminal_write(s->terminal, text, length, true);
    else
        console_write_program(text, length);    /* the program's echo (K1072) */
}

/* How byte c is echoed (into out, at most 2 bytes). */
static size_t echo_form(char c, char *out)
{
    unsigned char u = (unsigned char)c;
    if (c == '\n' || c == '\r') {
        out[0] = '\n';
        return 1;
    }
    if (u < 0x20 && c != '\t') {
        out[0] = '^';
        out[1] = (char)(u + '@');
        return 2;
    }
    if (u == 0x7F) {
        out[0] = '^';
        out[1] = '?';
        return 2;
    }
    out[0] = c;
    return 1;
}

/* Cells byte c takes on the screen when echoed (0: a UTF-8 continuation). */
static unsigned cells(char c)
{
    unsigned char u = (unsigned char)c;
    if ((u & 0xC0) == 0x80)
        return 0;
    if ((u < 0x20 && c != '\t') || u == 0x7F)
        return 2;
    return 1;
}

/* Lock held: take the last character off the line; its cells. */
static unsigned erase_char_locked(struct console_state *s)
{
    if (s->length == 0)
        return 0;
    size_t at = s->length;
    unsigned n = 0;
    do {
        at--;
        n += cells(s->line[at]);
    } while (at > 0 && cells(s->line[at]) == 0);
    s->length = at;
    return n;
}

static bool is_space(char c)
{
    return c == ' ' || c == '\t';
}

/*
 * Lock held: one byte typed in line mode. What to show is left in
 * echo[] / *erase (cells to rub out first), written by the caller once
 * the lock is let go.
 */
static void feed_locked(struct console_state *s, char c, char *echo, size_t *echo_length,
                        unsigned *erase)
{
    *echo_length = 0;
    *erase = 0;
    switch (c) {
    case '\n':
    case '\r':
        /* The line ends (with the byte typed); a full line still ends. */
        if (s->length < CONSOLE_LINE_MAX)
            s->line[s->length++] = c;
        s->ready = s->length;
        echo[(*echo_length)++] = '\n';
        return;
    case 4:                             /* Ctrl+D */
        if (s->length == 0)
            s->end_of_input = true;
        else
            s->ready = s->length;
        return;
    case '\b':
    case 0x7F:                          /* Backspace (and DEL, as sent elsewhere) */
        *erase = erase_char_locked(s);
        return;
    case 0x15:                          /* Ctrl+U: the whole line */
        while (s->length > 0)
            *erase += erase_char_locked(s);
        return;
    case 0x17:                          /* Ctrl+W: the word before */
        while (s->length > 0 && is_space(s->line[s->length - 1]))
            *erase += erase_char_locked(s);
        while (s->length > 0 && !is_space(s->line[s->length - 1]))
            *erase += erase_char_locked(s);
        return;
    default:
        break;
    }
    /* One byte is kept for the line end. */
    if (s->length + 1 >= CONSOLE_LINE_MAX)
        return;
    s->line[s->length++] = c;
    *echo_length = echo_form(c, echo);
}

/* After an ESC in line mode: the rest of its sequence, if any, is read
 * and dropped (tty.c and terminal.c put a key's whole sequence in at
 * once, so it is there already). An ESC with nothing after it was the Esc
 * key: dropped too. Alt+key (ESC, key): the key is kept - returned, or
 * -1 for none.
 *
 * UNGATED (fresh review, K1066). The ESC was taken under the reader's
 * gate, and the rest is the same key: it belongs to this reader. Read
 * under the gate, a foreground change between the ESC and the rest gave
 * -ESTALE there, and the leftover "[A" reached the next reader as typed
 * text. So the gate is checked only between whole keys (read_line_mode
 * looks again before the next one). */
static int skip_escape(struct console_state *s)
{
    char c;
    if (raw_read(s, &c, 1, timer_deadline_ms(0), NULL) <= 0)
        return -1;
    if (c == 'O') {                     /* SS3: one more byte (F1-F4) */
        raw_read(s, &c, 1, timer_deadline_ms(0), NULL);
        return -1;
    }
    if (c != '[')
        return (unsigned char)c;
    /* CSI: parameters until a final byte (0x40-0x7E). */
    for (int i = 0; i < 16; i++) {
        if (raw_read(s, &c, 1, timer_deadline_ms(0), NULL) <= 0)
            break;
        if ((unsigned char)c >= 0x40 && (unsigned char)c <= 0x7E)
            break;
    }
    return -1;
}

static long read_line_mode(struct console_state *s, char *out, size_t max, uint64_t deadline,
                           const uint64_t *gate)
{
    for (;;) {
        /* A finished line (or the end of input) first - but only to a
         * reader still in front (K1066): lines get here only through a
         * reader's raw_read, which refuses a stale one, and this look,
         * under the lock the lines are added under, stops a reader that
         * fell behind between two reads from taking another's line. */
        uint64_t flags = spin_lock_irqsave(&s->lock);
        if (gate_moved(s, gate)) {
            spin_unlock_irqrestore(&s->lock, flags);
            return -ESTALE;
        }
        if (s->ready > 0) {
            size_t n = s->ready < max ? s->ready : max;
            memcpy(out, s->line, n);
            memmove(s->line, s->line + n, s->length - n);
            s->length -= n;
            s->ready -= n;
            spin_unlock_irqrestore(&s->lock, flags);
            return (long)n;
        }
        if (s->end_of_input) {
            s->end_of_input = false;
            spin_unlock_irqrestore(&s->lock, flags);
            return 0;
        }
        bool line_mode = (s->mode.flags & CONSOLE_LINE_MODE) != 0;
        spin_unlock_irqrestore(&s->lock, flags);
        if (!line_mode)
            return -EAGAIN;             /* the mode changed while we waited */

        char c;
        long r = raw_read(s, &c, 1, deadline, gate);
        if (r <= 0)
            return r;                   /* 0: time is up; -EINTR, -EPIPE, -ESTALE */
        if (c == '\x1b') {
            void (*hook)(void) = __atomic_load_n(&after_escape_for_tests, __ATOMIC_ACQUIRE);
            if (hook != NULL)
                hook();
            int kept = skip_escape(s);
            if (kept < 0)
                continue;
            c = (char)kept;
        }
        char echo[2];
        size_t echo_length;
        unsigned erase;
        flags = spin_lock_irqsave(&s->lock);
        bool echoing = (s->mode.flags & CONSOLE_ECHO) != 0;
        feed_locked(s, c, echo, &echo_length, &erase);
        spin_unlock_irqrestore(&s->lock, flags);
        if (!echoing)
            continue;
        for (unsigned i = 0; i < erase; i++)
            show(s, "\b \b", 3);
        show(s, echo, echo_length);
    }
}

/* Raw mode: min and time as termios's VMIN and VTIME (abi/syscall.h). */
static long read_raw_mode(struct console_state *s, char *out, size_t max, bool timed,
                          uint64_t deadline, const struct console_mode *mode,
                          const uint64_t *gate)
{
    long n;
    if (timed) {
        n = raw_read(s, out, max, deadline, gate);
    } else if (mode->min == 0) {
        /* Just look, or wait `time` tenths for one byte. */
        n = raw_read(s, out, max, timer_deadline_ms((uint64_t)mode->time * 100), gate);
    } else {
        size_t want = mode->min < max ? mode->min : max;
        n = raw_read(s, out, max, WAIT_FOREVER, gate);
        while (n > 0 && (size_t)n < want) {
            uint64_t next = mode->time > 0 ? timer_deadline_ms((uint64_t)mode->time * 100)
                                           : WAIT_FOREVER;
            long more = raw_read(s, out + n, max - (size_t)n, next, gate);
            if (more <= 0)
                break;                  /* time up, interrupted, or no longer in
                                         * front (K1066): what we have, taken
                                         * while it was */
            n += more;
        }
    }
    if (n > 0 && (mode->flags & CONSOLE_ECHO)) {
        for (long i = 0; i < n; i++) {
            char form[2];
            show(s, form, echo_form(out[i], form));
        }
    }
    return n;
}

long console_mode_read(struct console_state *s, char *out, size_t max, bool timed,
                       uint64_t deadline, const uint64_t *gate)
{
    if (max == 0)
        return 0;
    for (;;) {
        struct console_mode mode;
        console_mode_get(s, &mode);
        if (!(mode.flags & CONSOLE_LINE_MODE))
            return read_raw_mode(s, out, max, timed, deadline, &mode, gate);
        long n = read_line_mode(s, out, max, timed ? deadline : WAIT_FOREVER, gate);
        if (n != -EAGAIN)
            return n;
    }
}

/* ------------------------------------------------------ job control -- */

/* Is `self` (or an ancestor, up to a background job: K1066) in the
 * foreground of its console? */
static bool in_foreground(struct process *self)
{
    if (self->terminal == NULL)
        return process_in_foreground(self);
    return process_in_job(self, terminal_foreground(self->terminal, NULL));
}

int console_wait_for_foreground(struct process *self, uint64_t *gate)
{
    return self->terminal != NULL ? terminal_wait_for_foreground(self->terminal, self, gate)
                                  : process_wait_for_foreground(self, gate);
}

/*
 * CONSOLE_FOREGROUND_SET, CONSOLE_INTERRUPTS, CONSOLE_FOREGROUND_SIGNAL
 * (abi/syscall.h): what the kernel's shell did inside the kernel
 * (shell/jobs.c, wait_foreground), as narrow calls for kosh (G8d). The
 * rules keep each console's keyboard inside one tree of programs: only
 * the foreground passes it on, only down its own tree.
 */
static int64_t job_control(struct process *self, uint64_t op, uint64_t argument)
{
    struct terminal *t = self->terminal;
    int64_t me = process_pid(self);

    if (op == CONSOLE_INTERRUPTS) {
        if (t == NULL)
            return (int64_t)(tty_interrupt_count() & INT64_MAX);
        if (terminal_hung_up(t))
            return -EPIPE;
        return (int64_t)(terminal_interrupts(t) & INT64_MAX);
    }

    if (op == CONSOLE_FOREGROUND_SIGNAL) {
        int signal = (int)argument;
        if (argument > SIGNAL_MAX ||
            (signal != SIGINT && signal != SIGTERM && signal != SIGHUP && signal != SIGKILL))
            return -EINVAL;
        int64_t by = 0;
        int64_t pid = t != NULL ? terminal_foreground(t, &by) : process_foreground(&by);
        if (by != me || pid == me)
            return -EPERM;              /* not the one who handed it over */
        struct process *target = process_find(pid);
        if (target == NULL)
            return -ESRCH;
        int err = 0;
        if (signal == SIGKILL)
            err = process_kill(target);
        else
            signal_send_tree(target, signal);
        process_put(target);
        return err;
    }

    /* CONSOLE_FOREGROUND_SET */
    if (argument == 0 || argument > (uint64_t)INT64_MAX)
        return -ESRCH;
    int64_t pid = (int64_t)argument;
    /* Taking it back is always allowed to the one who handed it over:
     * the program it went to may have ended between the check below and
     * the hand-over, leaving nobody to give it back. */
    int64_t by = 0;
    if (t != NULL)
        terminal_foreground(t, &by);
    else
        process_foreground(&by);
    bool taking_back = pid == me && by == me;
    if (!taking_back && !in_foreground(self))
        return -EPERM;
    /* The screen's foreground (no terminal) is passed on only by the
     * program that HOLDS it, not by any program below it (audit 7, K964):
     * every app started from the desktop descends from the desktop, the
     * holder, and could otherwise take the whole screen's foreground for
     * a child of its own - Task Manager and every other desktop program
     * would then fall out of it (no End, no signals, no su), and only the
     * app could give it back. kosh, su and sudo on the screen's console
     * each hold it when they hand it on (user/lib/command.c), so their
     * chain is unchanged; it comes back down the chain as each one ends
     * (proc/handover.h). */
    if (!taking_back && t == NULL && process_foreground(NULL) != me)
        return -EPERM;
    if (pid != me) {
        struct process *target = process_find(pid);
        if (target == NULL)
            return -ESRCH;
        bool ended = process_has_ended(target);
        bool ours = target != self && process_descends_from(target, me) &&
                    target->terminal == t;
        process_put(target);
        if (ended)
            return -ESRCH;
        if (!ours)
            return -EPERM;
    }
    if (t != NULL)
        terminal_hand_foreground(t, pid, me);
    else
        process_hand_foreground(pid, me);
    return 0;
}

/* ------------------------------------------------- Ctrl+C watches -- */

/*
 * CONSOLE_INTERRUPT_WATCH (K1081): a handle SYS_HANDLE_WAIT can wait on
 * beside a shell's programs. kosh waited with a 50 ms time-out to look at
 * CONSOLE_INTERRUPTS and the hang-up - 20 wake-ups a second for as long
 * as any program ran in every terminal tab. The watch holds the count the
 * shell last saw: readable once the console's count differs, hung up
 * once its terminal is gone. tty.c and terminal.c announce every change
 * under the key the watch's poll_key gives.
 */
struct console_watch {
    struct kobject   object;
    struct terminal *terminal;          /* a reference; NULL: the screen's */
    uint64_t         seen;              /* the count the caller saw        */
};

static void watch_destroy(struct kobject *object)
{
    struct console_watch *w = (struct console_watch *)object;
    if (w->terminal != NULL)
        terminal_put(w->terminal);
    kfree(w);
}

static uint32_t watch_poll(struct kobject *object, uint32_t rights)
{
    (void)rights;
    struct console_watch *w = (struct console_watch *)object;
    if (w->terminal == NULL)
        return (tty_interrupt_count() & INT64_MAX) != w->seen ? HANDLE_READABLE : 0;
    if (terminal_hung_up(w->terminal))
        return HANDLE_HUNG_UP;
    return (terminal_interrupts(w->terminal) & INT64_MAX) != w->seen ? HANDLE_READABLE : 0;
}

static const void *watch_poll_key(struct kobject *object)
{
    struct console_watch *w = (struct console_watch *)object;
    return w->terminal != NULL ? terminal_interrupt_key(w->terminal) : tty_state_key();
}

static const struct kobject_ops watch_ops = {
    .destroy = watch_destroy,
    .poll = watch_poll,
    .poll_key = watch_poll_key,
};

static int64_t interrupt_watch(struct process *self, uint64_t seen)
{
    if (seen > (uint64_t)INT64_MAX)
        return -EINVAL;
    struct console_watch *w = kzalloc(sizeof *w);
    if (w == NULL)
        return -ENOMEM;
    kobject_init(&w->object, KOBJECT_CONSOLE_WATCH, &watch_ops);
    w->seen = seen;
    w->terminal = self->terminal;
    if (w->terminal != NULL)
        terminal_get(w->terminal);
    int handle = handle_install(&self->handles, &w->object, RIGHT_READ);
    kobject_put(&w->object);            /* the handle holds it (or nobody) */
    return handle;
}

/* -------------------------------------------------- the system call -- */

int64_t sys_console_mode(uint64_t op, uint64_t mode_address, uint64_t handle, uint64_t a4,
                         uint64_t a5)
{
    (void)a4; (void)a5;
    struct process *self = process_current();
    struct console_mode mode;
    if (op == CONSOLE_MODE_GET_TERMINAL) {
        struct kobject *object;
        int err = handle_get(&self->handles, handle_from_user(handle), KOBJECT_TERMINAL,
                             RIGHT_READ, &object, NULL);
        if (err < 0)
            return err;
        console_mode_get(terminal_console((struct terminal *)object), &mode);
        kobject_put(object);
        return copy_to_user((void *)mode_address, &mode, sizeof mode) < 0 ? -EFAULT : 0;
    }
    if (op == CONSOLE_FOREGROUND_SET || op == CONSOLE_INTERRUPTS ||
        op == CONSOLE_FOREGROUND_SIGNAL)
        return handle != 0 ? -EINVAL : job_control(self, op, mode_address);
    if (op == CONSOLE_INTERRUPT_WATCH)
        return handle != 0 ? -EINVAL : interrupt_watch(self, mode_address);
    if (handle != 0)
        return -EINVAL;
    struct console_state *s = console_state_of(self->terminal);
    if (op == CONSOLE_MODE_GET) {
        console_mode_get(s, &mode);
        return copy_to_user((void *)mode_address, &mode, sizeof mode) < 0 ? -EFAULT : 0;
    }
    if (op == CONSOLE_MODE_GIVE_BACK) {
        if (mode_address != 0)
            return -EINVAL;
        /* The foreground's, as SET is: a program in the background must
         * not change how the person's keys are read. */
        int err = console_wait_for_foreground(self, NULL);
        if (err < 0)
            return err;
        console_mode_pid_ended(s, process_pid(self));
        return 0;
    }
    if (op != CONSOLE_MODE_SET && op != CONSOLE_MODE_SET_FLUSH)
        return -EINVAL;
    if (copy_from_user(&mode, (const void *)mode_address, sizeof mode) < 0)
        return -EFAULT;
    if ((mode.flags & ~CONSOLE_MODE_FLAGS) != 0 || mode.reserved != 0)
        return -EINVAL;
    /* Only the foreground program decides how the keys are read, as only
     * it may read them: others wait to be brought forward. */
    int err = console_wait_for_foreground(self, NULL);
    if (err < 0)
        return err;
    return console_mode_set(s, process_pid(self), &mode, op == CONSOLE_MODE_SET_FLUSH);
}
