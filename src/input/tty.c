/*
 * tty.c - the console's keyboard side.
 *
 * Programs that read the console (the shell, `readline` in user
 * programs) don't want key events, they want TEXT - the way a terminal
 * delivers it. So for the console, key presses become bytes:
 *
 *   letters, digits, é, ß, €   the character in UTF-8 (1-3 bytes)
 *   Enter, Tab, Backspace      '\n', '\t', '\b'
 *   Esc                        0x1B
 *   Ctrl+A ... Ctrl+Z          the control bytes 1 ... 26
 *   arrows, Home, End, ...     "escape sequences", as terminals (xterm,
 *                              the Windows console) send them:
 *                                  Up = ESC [ A    Down  = ESC [ B
 *                                  Right = ESC [ C Left  = ESC [ D
 *                                  Home = ESC [ H  End   = ESC [ F
 *                                  Insert = ESC [ 2 ~   Delete = ESC [ 3 ~
 *                                  Page Up/Down = ESC [ 5 ~ / ESC [ 6 ~
 *                                  F1-F4 = ESC O P..S, F5-F12 = ESC [ 15 ~ ...
 *   Alt+key                    ESC, then the key's bytes ("meta")
 *   Ctrl+C                     no byte: it counts as an "interrupt", and
 *                              the shell stops the foreground program -
 *                              unless the console's mode has no
 *                              CONSOLE_SIGNALS (a raw-mode editor): then
 *                              it is the byte 3 (proc/console_mode.h)
 *
 * SCROLLBACK: a few keys are the screen's, not the reader's. While the
 * console shows text on the screen (not lent to a program), they scroll
 * through the lines that went off the top (drivers/screen.c), and never
 * reach the reader:
 *
 *   Shift+Page Up / Down       half a screen back / forward (as Linux)
 *   Shift+Home                 to the oldest line kept
 *   Shift+End                  back to the bottom (only while scrolled
 *                              back; else it is End, as before)
 *   the mouse wheel            three lines a step
 *
 * Plain Page Up/Down keep their sequences. While scrolled back, any other
 * key that types something brings the screen back to the bottom AND goes
 * to the reader as usual.
 *
 * Key releases and other mouse events mean nothing to a text console and
 * are dropped. The bytes wait in a ring buffer until someone reads them; a
 * whole sequence is dropped if it doesn't fit, so a reader never sees half
 * an escape sequence - and counted (tty_dropped_count: the shell's
 * `input`, and SYS_INPUT_STATE's console_dropped), so lost typing is seen.
 *
 * A reader is woken when the buffer goes from empty to not empty (it
 * sleeps only while head == tail, under tty_lock), not for every byte.
 *
 * Ctrl+C after Ctrl+Alt+Backspace (G8b): while the input hub's barrier
 * stands (input.h), Ctrl+C is an interrupt in every console mode - a
 * program that switched CONSOLE_SIGNALS off and then hung must not keep
 * the shell from ending it (tty_force_signals).
 */
#include "input/tty.h"
#include "sync/spinlock.h"
#include "sched/wait.h"
#include "sched/thread.h"
#include "sched/poll.h"
#include "lib/errno.h"
#include "lib/kprintf.h"
#include "drivers/screen.h"
#include "abi/syscall.h"
#include "proc/process.h"

#define TTY_BUFFER_SIZE 256

static char buffer[TTY_BUFFER_SIZE];
static unsigned head, tail;             /* write at head, read at tail */
static struct spinlock tty_lock = SPINLOCK_INIT("tty input");
static struct wait_queue readers = WAIT_QUEUE_INIT(readers, "console input");
/* Atomics (relaxed: counters; each one stands alone): Ctrl+C presses,
 * and whole key sequences dropped for want of room. */
static uint64_t interrupt_presses;
/* Who had the keyboard at the last press (tty_interrupt_holder). Written
 * before the count, read after it (release/acquire). */
static int64_t interrupt_holder;
static uint64_t dropped_sequences;
/* The reading gate's number (tty.h, K1066): moved under tty_lock, read
 * with an atomic load by a reader before its foreground check. */
static uint64_t gate_generation;
/* The real console's CONSOLE_* mode flags (tty_set_modes). */
static volatile uint32_t key_modes = CONSOLE_MODE_DEFAULT;
/* The input hub's barrier stands: Ctrl+C always interrupts. */
static bool force_signals;

/* ----------------------------------------------------- translation -- */

static size_t put_utf8(char *out, uint32_t c)
{
    if (c < 0x80) {
        out[0] = (char)c;
        return 1;
    }
    if (c < 0x800) {
        out[0] = (char)(0xC0 | (c >> 6));
        out[1] = (char)(0x80 | (c & 0x3F));
        return 2;
    }
    if (c < 0x10000) {
        out[0] = (char)(0xE0 | (c >> 12));
        out[1] = (char)(0x80 | ((c >> 6) & 0x3F));
        out[2] = (char)(0x80 | (c & 0x3F));
        return 3;
    }
    out[0] = (char)(0xF0 | (c >> 18));
    out[1] = (char)(0x80 | ((c >> 12) & 0x3F));
    out[2] = (char)(0x80 | ((c >> 6) & 0x3F));
    out[3] = (char)(0x80 | (c & 0x3F));
    return 4;
}

static size_t put_text(char *out, const char *text)
{
    size_t n = 0;
    while (text[n] != '\0') {
        out[n] = text[n];
        n++;
    }
    return n;
}

/* The escape sequence of a non-character key, or NULL. With Num Lock
 * off, the keypad's digit keys act as the arrow and navigation keys. */
static const char *key_sequence(uint16_t key, bool keypad_navigation)
{
    switch (key) {
    case KEY_UP:        return "\x1b[A";
    case KEY_DOWN:      return "\x1b[B";
    case KEY_RIGHT:     return "\x1b[C";
    case KEY_LEFT:      return "\x1b[D";
    case KEY_HOME:      return "\x1b[H";
    case KEY_END:       return "\x1b[F";
    case KEY_INSERT:    return "\x1b[2~";
    case KEY_DELETE:    return "\x1b[3~";
    case KEY_PAGE_UP:   return "\x1b[5~";
    case KEY_PAGE_DOWN: return "\x1b[6~";
    case KEY_F1:  return "\x1bOP";
    case KEY_F2:  return "\x1bOQ";
    case KEY_F3:  return "\x1bOR";
    case KEY_F4:  return "\x1bOS";
    case KEY_F5:  return "\x1b[15~";
    case KEY_F6:  return "\x1b[17~";
    case KEY_F7:  return "\x1b[18~";
    case KEY_F8:  return "\x1b[19~";
    case KEY_F9:  return "\x1b[20~";
    case KEY_F10: return "\x1b[21~";
    case KEY_F11: return "\x1b[23~";
    case KEY_F12: return "\x1b[24~";
    case KEY_ENTER:
    case KEY_KP_ENTER:  return "\n";
    case KEY_TAB:       return "\t";
    case KEY_BACKSPACE: return "\b";
    case KEY_ESCAPE:    return "\x1b";
    default: break;
    }
    if (!keypad_navigation)
        return NULL;
    switch (key) {
    case KEY_KP_8:      return "\x1b[A";
    case KEY_KP_2:      return "\x1b[B";
    case KEY_KP_6:      return "\x1b[C";
    case KEY_KP_4:      return "\x1b[D";
    case KEY_KP_7:      return "\x1b[H";
    case KEY_KP_1:      return "\x1b[F";
    case KEY_KP_0:      return "\x1b[2~";
    case KEY_KP_PERIOD: return "\x1b[3~";
    case KEY_KP_9:      return "\x1b[5~";
    case KEY_KP_3:      return "\x1b[6~";
    default:            return NULL;
    }
}

size_t tty_translate(const struct input_event *event, char *out, bool *interrupt)
{
    *interrupt = false;
    if (event->type != INPUT_EVENT_KEY || event->action == KEY_ACTION_RELEASE)
        return 0;

    bool ctrl = (event->modifiers & MOD_CTRL) != 0;
    bool alt = (event->modifiers & MOD_LEFT_ALT) != 0;
    uint32_t c = event->codepoint;
    size_t n = 0;

    /* Keys that type no character: their escape sequence, if any. */
    if (c == 0) {
        const char *sequence = key_sequence(event->key, true);
        if (sequence == NULL)
            return 0;
        if (alt && sequence[0] != '\x1b')
            out[n++] = '\x1b';
        return n + put_text(out + n, sequence);
    }

    /* Ctrl + a letter (in the current layout) and a few symbols: the
     * control bytes. Ctrl+C is the interrupt, never a byte. */
    if (ctrl) {
        uint32_t lower = (c >= 'A' && c <= 'Z') ? c - 'A' + 'a' : c;
        if (lower == 'c' && !alt) {
            *interrupt = true;
            return 0;
        }
        char control = 0;
        if (lower >= 'a' && lower <= 'z')
            control = (char)(lower - 'a' + 1);
        else if (c == '[')
            control = 0x1B;
        else if (c == '\\')
            control = 0x1C;
        else if (c == ']')
            control = 0x1D;
        if (control == 0)
            return 0;                   /* Ctrl + something else: nothing */
        if (alt)
            out[n++] = '\x1b';
        out[n++] = control;
        return n;
    }

    if (alt)
        out[n++] = '\x1b';
    if (event->accent != 0)
        n += put_utf8(out + n, event->accent);
    n += put_utf8(out + n, c);
    return n;
}

size_t tty_translate_mode(const struct input_event *event, char *out, bool *interrupt,
                          uint32_t modes)
{
    size_t n = tty_translate(event, out, interrupt);
    if (*interrupt && !(modes & CONSOLE_SIGNALS)) {
        *interrupt = false;
        out[0] = 3;                     /* Ctrl+C as a byte (ETX) */
        n = 1;
    }
    if ((modes & CONSOLE_ENTER_CR) && n == 1 && out[0] == '\n' &&
        (event->key == KEY_ENTER || event->key == KEY_KP_ENTER))
        out[0] = '\r';
    return n;
}

void tty_set_modes(uint32_t modes)
{
    __atomic_store_n(&key_modes, modes, __ATOMIC_RELEASE);
    poll_notify(tty_state_key());       /* Ctrl+C a byte or not (K1081) */
}

void tty_force_signals(bool on)
{
    __atomic_store_n(&force_signals, on, __ATOMIC_RELEASE);
    poll_notify(tty_state_key());
}

/* ------------------------------------------------------- scrollback -- */

#define WHEEL_LINES 3

/* Is this event one of the scrolling keys (see the top)? Then scroll and
 * say true: it is not for the reader. */
static bool scroll_key(const struct input_event *event)
{
    if (!screen_scrollback_ready())
        return false;                   /* no history, or a program's screen */
    if (event->type == INPUT_EVENT_POINTER) {
        if (event->wheel != 0)
            console_scroll((int64_t)event->wheel * WHEEL_LINES);
        return true;
    }
    if (event->type != INPUT_EVENT_KEY || event->action == KEY_ACTION_RELEASE)
        return false;
    if ((event->modifiers & MOD_SHIFT) == 0 ||
        (event->modifiers & (MOD_CTRL | MOD_ALT | MOD_SUPER)) != 0)
        return false;
    /* The keypad's 9 / 3 / 7 / 1 are Page Up / Down / Home / End when
     * they type no digit. */
    uint16_t key = event->key;
    if (event->codepoint == 0) {
        if (key == KEY_KP_9) key = KEY_PAGE_UP;
        if (key == KEY_KP_3) key = KEY_PAGE_DOWN;
        if (key == KEY_KP_7) key = KEY_HOME;
        if (key == KEY_KP_1) key = KEY_END;
    }
    uint64_t half = screen_window_rows() / 2;
    if (half == 0)
        half = 1;
    switch (key) {
    case KEY_PAGE_UP:
        console_scroll((int64_t)half);
        return true;
    case KEY_PAGE_DOWN:
        console_scroll(-(int64_t)half);
        return true;
    case KEY_HOME:
        console_scroll(INT64_MAX);
        return true;
    case KEY_END:
        if (screen_scrollback_offset() == 0)
            return false;               /* at the bottom: it is End */
        console_scroll(INT64_MIN);
        return true;
    default:
        return false;
    }
}

/* ------------------------------------------------------- the buffer -- */

static unsigned used(void)
{
    return (head - tail) % TTY_BUFFER_SIZE;
}

void tty_deliver(const struct input_event *event)
{
    if (scroll_key(event))
        return;
    char bytes[TTY_SEQUENCE_MAX];
    bool interrupt;
    uint32_t modes = __atomic_load_n(&key_modes, __ATOMIC_ACQUIRE);
    if (__atomic_load_n(&force_signals, __ATOMIC_ACQUIRE))
        modes |= CONSOLE_SIGNALS;
    size_t n = tty_translate_mode(event, bytes, &interrupt, modes);
    /* Scrolled back and a key that means something: back to the bottom
     * (the key still goes on). Shift on its own etc. types nothing. */
    if ((n > 0 || interrupt) && screen_scrollback_offset() > 0)
        console_scroll(INT64_MIN);
    if (interrupt) {
        __atomic_store_n(&interrupt_holder, process_foreground(NULL), __ATOMIC_RELAXED);
        __atomic_add_fetch(&interrupt_presses, 1, __ATOMIC_RELEASE);
        poll_notify(tty_state_key());   /* the waiting shells (K1081) */
        return;
    }
    if (n == 0)
        return;
    tty_push(bytes, n);
}

bool tty_push(const char *bytes, size_t n)
{
    if (n == 0)
        return true;
    uint64_t flags = spin_lock_irqsave(&tty_lock);
    /* One slot always stays empty, to tell "full" from "empty". (n is
     * small - a key's sequence - but checked against the whole size, so
     * no n can wrap the sum.) */
    bool fits = n < TTY_BUFFER_SIZE && used() + n < TTY_BUFFER_SIZE;
    if (fits) {
        bool was_empty = head == tail;
        for (size_t i = 0; i < n; i++) {
            buffer[head] = bytes[i];
            head = (head + 1) % TTY_BUFFER_SIZE;
        }
        /* Only the first bytes wake: with bytes already there, no reader
         * sleeps (it sleeps only while head == tail). */
        if (was_empty)
            wait_queue_wake_all(&readers);
    } else {
        __atomic_add_fetch(&dropped_sequences, 1, __ATOMIC_RELAXED);
    }
    spin_unlock_irqrestore(&tty_lock, flags);
    return fits;
}

long tty_read(char *out, size_t max, bool interruptible)
{
    return tty_read_until(out, max, interruptible, WAIT_FOREVER);
}

/* tty_read_until, and with `gated` tty_read_gated (tty.h). */
static long read_common(char *out, size_t max, bool interruptible, uint64_t deadline,
                        bool gated, uint64_t gate)
{
    sched_assert_may_block();
    if (max == 0)
        return 0;

    uint64_t flags = spin_lock_irqsave(&tty_lock);
    for (;;) {
        /* Looked at before the bytes, and after every wake-up: a reader
         * that is no longer in front takes nothing (K1066). */
        if (gated && gate_generation != gate) {
            spin_unlock_irqrestore(&tty_lock, flags);
            return -ESTALE;
        }
        if (head != tail)
            break;
        int result = interruptible
            ? wait_queue_wait_interruptible(&readers, &tty_lock, deadline)
            : wait_queue_wait_idle(&readers, &tty_lock, deadline);
        if (result == -EINTR || result == -ETIMEDOUT) {
            spin_unlock_irqrestore(&tty_lock, flags);
            return result == -EINTR ? -EINTR : 0;
        }
    }
    size_t count = 0;
    while (count < max && head != tail) {
        out[count++] = buffer[tail];
        tail = (tail + 1) % TTY_BUFFER_SIZE;
    }
    spin_unlock_irqrestore(&tty_lock, flags);
    return (long)count;
}

long tty_read_until(char *out, size_t max, bool interruptible, uint64_t deadline)
{
    return read_common(out, max, interruptible, deadline, false, 0);
}

long tty_read_gated(char *out, size_t max, uint64_t deadline, uint64_t gate)
{
    return read_common(out, max, true, deadline, true, gate);
}

void tty_gate_changed(void)
{
    uint64_t flags = spin_lock_irqsave(&tty_lock);
    __atomic_store_n(&gate_generation, gate_generation + 1, __ATOMIC_RELEASE);
    wait_queue_wake_all(&readers);      /* each looks at the number again */
    spin_unlock_irqrestore(&tty_lock, flags);
    poll_notify(tty_state_key());       /* a waiting shell looks again (K1081) */
}

uint64_t tty_gate_generation(void)
{
    return __atomic_load_n(&gate_generation, __ATOMIC_ACQUIRE);
}

char tty_getc(void)
{
    char c;
    tty_read(&c, 1, false);
    return c;
}

void tty_discard_input(void)
{
    uint64_t flags = spin_lock_irqsave(&tty_lock);
    tail = head;
    spin_unlock_irqrestore(&tty_lock, flags);
}

const void *tty_state_key(void)
{
    return &interrupt_presses;
}

uint64_t tty_interrupt_count(void)
{
    return __atomic_load_n(&interrupt_presses, __ATOMIC_ACQUIRE);
}

bool tty_interrupt_is_a_byte(void)
{
    return !(__atomic_load_n(&key_modes, __ATOMIC_ACQUIRE) & CONSOLE_SIGNALS) &&
           !__atomic_load_n(&force_signals, __ATOMIC_ACQUIRE);
}

int64_t tty_interrupt_holder(void)
{
    return __atomic_load_n(&interrupt_holder, __ATOMIC_RELAXED);
}

uint64_t tty_dropped_count(void)
{
    return __atomic_load_n(&dropped_sequences, __ATOMIC_RELAXED);
}
