/*
 * keyboard.c - our second driver: the PS/2 keyboard.
 *
 * HOW IT WORKS
 * When you press or release a key, the keyboard controller raises IRQ 1 and
 * puts a "scancode" byte in I/O port 0x60. A scancode is NOT a letter - it is
 * the number of the physical key. For example, the key labelled A sends 0x1E
 * when pressed and 0x9E (0x1E + 0x80) when released.
 *
 * So the driver must:
 *   1. read the scancode in the interrupt handler
 *   2. keep track of Shift / Caps Lock
 *   3. translate the key number into a character using a table
 *   4. store the character in a buffer until the shell asks for it
 *
 * VMware emulates a PS/2 keyboard, even though your real keyboard is USB.
 * (Writing a USB driver is MUCH harder - this is exactly why hobby OSes love
 * PS/2.) The table below is for a US keyboard layout.
 */
#include <stdint.h>
#include "arch/x86_64/io.h"
#include "arch/x86_64/cpu.h"
#include "lib/panic.h"
#include "arch/x86_64/idt.h"
#include "arch/x86_64/pic.h"
#include "drivers/keyboard.h"
#include "sync/spinlock.h"
#include "sched/wait.h"
#include "sched/thread.h"
#include "lib/errno.h"

#define KEYBOARD_DATA_PORT 0x60

/* Scancodes of the special keys we care about. */
#define SC_LEFT_SHIFT   0x2A
#define SC_RIGHT_SHIFT  0x36
#define SC_CAPS_LOCK    0x3A
#define SC_CTRL         0x1D    /* left Ctrl; right Ctrl is 0xE0 0x1D */
#define SC_C            0x2E
#define SC_RELEASED     0x80    /* added to a scancode when a key is let go */

/*
 * Scancode -> character, without Shift. Index = scancode.
 * 0 means "no character" (e.g. Ctrl, F1, ...).
 */
static const char keymap_normal[128] = {
    0,   27,  '1', '2', '3', '4', '5', '6', '7', '8', '9', '0', '-', '=', '\b', /* 0x00-0x0E */
    '\t','q', 'w', 'e', 'r', 't', 'y', 'u', 'i', 'o', 'p', '[', ']', '\n',     /* 0x0F-0x1C */
    0,   'a', 's', 'd', 'f', 'g', 'h', 'j', 'k', 'l', ';', '\'', '`',          /* 0x1D-0x29 */
    0,   '\\','z', 'x', 'c', 'v', 'b', 'n', 'm', ',', '.', '/', 0,             /* 0x2A-0x36 */
    '*', 0,   ' ',                                                             /* 0x37-0x39 */
};

/* The same keys with Shift held down. */
static const char keymap_shift[128] = {
    0,   27,  '!', '@', '#', '$', '%', '^', '&', '*', '(', ')', '_', '+', '\b',
    '\t','Q', 'W', 'E', 'R', 'T', 'Y', 'U', 'I', 'O', 'P', '{', '}', '\n',
    0,   'A', 'S', 'D', 'F', 'G', 'H', 'J', 'K', 'L', ':', '"', '~',
    0,   '|', 'Z', 'X', 'C', 'V', 'B', 'N', 'M', '<', '>', '?', 0,
    '*', 0,   ' ',
};

static int shift_down;
static int caps_lock;
static int ctrl_down;

/* How often Ctrl+C was pressed since boot (see keyboard.h). */
static volatile uint64_t interrupt_presses;

/*
 * A "ring buffer": a small array used as a queue. The interrupt handler
 * writes at `head`, the shell reads at `tail`. When an index reaches the end
 * it wraps back to 0 - like a ring. If the user types faster than the shell
 * reads, keys wait here.
 *
 * Threads waiting for a key sleep on `key_waiters`; the interrupt handler
 * wakes them. `buffer_lock` protects the buffer AND makes "check if empty,
 * then sleep" one step (see wait.h - the lost wake-up trap).
 */
#define BUFFER_SIZE 64
static char buffer[BUFFER_SIZE];
static unsigned head, tail;
static struct spinlock buffer_lock = SPINLOCK_INIT("keyboard buffer");
static struct wait_queue key_waiters = WAIT_QUEUE_INIT(key_waiters, "keyboard");

/* Called only from the interrupt handler (interrupts are off there). */
static void buffer_put(char c)
{
    unsigned next = (head + 1) % BUFFER_SIZE;
    if (next != tail) {         /* if the buffer is full, drop the key */
        buffer[head] = c;
        head = next;
    }
}

/* Runs on every key press AND release (IRQ 1). */
static void keyboard_irq(struct interrupt_frame *frame)
{
    (void)frame;
    uint8_t scancode = inb(KEYBOARD_DATA_PORT);

    /* 0xE0 starts a two-byte code (arrow keys, right Ctrl, ...).
     * We keep things simple and ignore those keys. */
    static int extended;
    if (scancode == 0xE0) {
        extended = 1;
        return;
    }
    int released = scancode & SC_RELEASED;
    uint8_t key = scancode & ~SC_RELEASED;
    if (extended) {
        extended = 0;
        if (key == SC_CTRL)             /* right Ctrl counts too */
            ctrl_down = !released;
        return;
    }

    if (key == SC_CTRL) {
        ctrl_down = !released;
        return;
    }

    /* Shift: remember whether it is held down. */
    if (key == SC_LEFT_SHIFT || key == SC_RIGHT_SHIFT) {
        shift_down = !released;
        return;
    }

    /* We only care about key PRESSES from here on. */
    if (released)
        return;

    if (key == SC_CAPS_LOCK) {
        caps_lock = !caps_lock;
        return;
    }

    /* Ctrl+C: not a character, a request to stop the running program. */
    if (ctrl_down && key == SC_C) {
        interrupt_presses++;
        return;
    }

    char c = shift_down ? keymap_shift[key] : keymap_normal[key];

    /* Caps Lock only affects letters, and Shift reverses it. */
    if (caps_lock) {
        if (c >= 'a' && c <= 'z')
            c = c - 'a' + 'A';
        else if (c >= 'A' && c <= 'Z')
            c = c - 'A' + 'a';
    }

    if (c != 0) {
        spin_lock(&buffer_lock);        /* interrupts are already off here */
        buffer_put(c);
        wait_queue_wake_one(&key_waiters);
        spin_unlock(&buffer_lock);
    }
}

void keyboard_init(void)
{
    /* Throw away any old bytes left over from the bootloader. While bit 0
     * of the status port (0x64) is set, there is a byte waiting. */
    while (inb(0x64) & 1)
        inb(KEYBOARD_DATA_PORT);

    irq_register(1, keyboard_irq);
    pic_unmask(1);
}

/*
 * Take up to `max` characters, waiting for at least one. With
 * `interruptible`, a kill request ends the wait: returns -EINTR.
 */
long keyboard_read(char *out, size_t max, bool interruptible)
{
    sched_assert_may_block();
    if (max == 0)
        return 0;

    uint64_t flags = spin_lock_irqsave(&buffer_lock);
    while (head == tail) {
        int result = interruptible
            ? wait_queue_wait_interruptible(&key_waiters, &buffer_lock, WAIT_FOREVER)
            : wait_queue_wait(&key_waiters, &buffer_lock, WAIT_FOREVER);
        if (result == -EINTR) {
            spin_unlock_irqrestore(&buffer_lock, flags);
            return -EINTR;
        }
    }
    size_t count = 0;
    while (count < max && head != tail) {
        out[count++] = buffer[tail];
        tail = (tail + 1) % BUFFER_SIZE;
    }
    spin_unlock_irqrestore(&buffer_lock, flags);
    return (long)count;
}

uint64_t keyboard_interrupt_count(void)
{
    return interrupt_presses;
}

char keyboard_getc(void)
{
    char c;
    keyboard_read(&c, 1, false);
    return c;
}
