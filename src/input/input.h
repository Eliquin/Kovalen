/*
 * input.h - the input hub: where keyboard and mouse events meet.
 * See input.c for the design; the event format is in abi/input.h.
 *
 * WHO CALLS WHAT
 *   Drivers (keyboard.c, mouse.c, vmmouse.c) report what happened, from
 *   their interrupt handlers:  input_report_key / _motion / _position.
 *   The hub delivers each event to the program that grabbed the input, or
 *   else to the text console (input/tty.c).
 *   Readers (a program's input handle, the tests) are "clients": they
 *   grab, then read events from their own queue.
 */
#ifndef INPUT_INPUT_H
#define INPUT_INPUT_H

#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#include "abi/input.h"
#include "sched/wait.h"

struct keymap;

/* Events a client can hold before it must read them. Mouse movements are
 * merged while they wait, so this only fills up if the reader is stuck. */
#define INPUT_QUEUE_SIZE 256

struct input_client {
    const char        *name;            /* for messages                     */
    struct input_event queue[INPUT_QUEUE_SIZE];
    unsigned           head;            /* index of the oldest event        */
    unsigned           count;           /* events waiting                   */
    bool               overflowed;      /* events were lost (see read)      */
    bool               grabbing;        /* it has the input now             */
    bool               revoked;         /* the user took the input back     */
    int64_t            owner_pid;       /* the program it is for, 0: kernel */
    uint32_t           owner_agent;     /* its agent (docs/AGENTS.md), 0    */
    uint64_t           wakeups;         /* times its readers were woken     */
    bool               media_keys;      /* gets codes >= KEY_COUNT (K541)   */
    struct wait_queue  waiters;
};

/* Start the hub (layout "us"; the pointer in the middle of the screen). */
void input_init(void);

/* ---------------------------------------------------- for drivers -- */
/* All of these may be called from interrupt handlers. */

/* A key went down (pressed = true) or up. Repeats are detected here: a
 * press of a key that is already down is reported as KEY_ACTION_REPEAT. */
void input_report_key(uint16_t key, bool pressed);

/* A mouse moved by (dx, dy) pixels (+y = down), scrolled, and/or now has
 * `buttons` (BUTTON_*) held down. */
void input_report_motion(int32_t dx, int32_t dy, int32_t wheel, int32_t hwheel,
                         uint32_t buttons);

/* An ABSOLUTE pointer (VMware's): it is at (x, y) out of 0..range on each
 * axis, i.e. (0,0) is the top left corner and (range,range) the bottom
 * right one of the screen. */
void input_report_position(uint32_t x, uint32_t y, uint32_t range, int32_t wheel,
                           uint32_t buttons);

/* Which devices exist (INPUT_DEVICE_*), for SYS_INPUT_STATE and `input`. */
void input_devices_add(uint32_t devices);
void input_devices_remove(uint32_t devices);

/* The keyboard driver's function to light the Caps/Num/Scroll Lock LEDs.
 * Called (from any context) whenever a lock key changes. */
void input_set_led_handler(void (*handler)(uint32_t modifiers));

/* The keyboard driver's function to set how held keys repeat (the PS/2
 * keyboard repeats them itself). Called, not in interrupt context,
 * whenever SYS_INPUT_CONFIG changes it. */
void input_set_repeat_handler(void (*handler)(uint32_t delay_ms, uint32_t rate));
/* For drivers that repeat keys themselves (USB): the delay before the
 * first repeat and the time between two, in ms. */
void input_repeat_timing(uint32_t *delay_ms, uint32_t *interval_ms);

/* ---------------------------------------------------- for readers -- */

void input_client_init(struct input_client *client, const char *name);

/* Take ALL input for this client: from now on no other client and not
 * the console sees any event. 0, or -EBUSY if someone else has it. */
int  input_grab(struct input_client *client);

/* Give it back (does nothing if the client doesn't have it). Must be
 * called before the client's memory is freed. */
void input_release(struct input_client *client);

/*
 * Take up to `max` events, waiting until `deadline` (timer_deadline_ms;
 * WAIT_FOREVER; 0 = don't wait) for at least one. Returns the count, 0
 * if the deadline passed, -EINTR if the thread is being killed (only when
 * `interruptible`), or -EPIPE if the user took the input back with
 * Ctrl+Alt+Backspace (the client then has no grab).
 */
long input_read(struct input_client *client, struct input_event *out, size_t max,
                uint64_t deadline, bool interruptible);

/* For SYS_HANDLE_WAIT: HANDLE_READABLE if events are waiting,
 * HANDLE_HUNG_UP if the client no longer has the input. */
uint32_t input_poll(struct input_client *client);

/* The kernel's secure screen (docs/SERVICES.md section 14): ALL input
 * for this client, on top of an ordinary grab, which keeps its grab and
 * gets nothing until this one is released (then one INPUT_EVENT_EXPOSE).
 * -EBUSY if a secure grab exists. Released with input_release. */
int  input_grab_secure(struct input_client *client);
bool input_secure_active(void);
/* A locked session: while on, input goes to the secure screen or to
 * nobody. Off: the grabber gets it again, with an INPUT_EVENT_EXPOSE. */
void input_secure_hold(bool on);

/* Ctrl+Alt+Del: is this key report the secure attention key? */
bool key_is_secure_attention(uint16_t key, bool pressed, uint32_t modifiers);
/* Ctrl+Alt+Pause: is this key report the "pause every agent" chord? */
bool key_is_agent_pause(uint16_t key, bool pressed, uint32_t modifiers);

/* Call `handler` when Ctrl+Alt+Pause is pressed (interrupt context, no
 * locks held: it must only wake someone up). The agents' registry
 * (security/agents.c) sets it at boot. Like Ctrl+Alt+Del the chord is
 * never delivered to any program, grabbing or not, secure screen or
 * not: nothing a program does can see or stop it. */
typedef void (*input_agent_pause_fn)(void);
input_agent_pause_fn input_set_agent_pause_handler(input_agent_pause_fn handler); /* -> the old */

/* Call `handler` when Ctrl+Alt+Del is pressed (interrupt context, no
 * locks held: it must only wake someone up). The session's. */
typedef void (*input_attention_fn)(void);
input_attention_fn input_set_attention_handler(input_attention_fn handler);   /* -> the old one */

/* Take the input away from whoever grabbed it, and from the secure
 * screen (the rescue console does this). Ctrl+Alt+Backspace takes it
 * from the ordinary grabber only. True if there was a grab. */
bool input_revoke_grab(void);

/*
 * THE BARRIER (G8b). Taking the input back must stick: the program it
 * was taken from (its owner_pid) is BARRED - it and everything it started
 * may not grab again (proc/syscall_input.c refuses them, by the input
 * family SYS_INPUT_OPEN marked, which outlives re-parenting: K437,
 * process_input_family_mark) until the person hands
 * the foreground to something else (input_foreground_handed_over, called
 * by process_set_foreground and terminal_set_foreground). Meanwhile the
 * console's Ctrl+C always interrupts, even in a raw mode the barred
 * program chose (tty.c), so the shell's third Ctrl+C can end it.
 *
 * input_barrier: the barred pid (0: none) and a count of barrier changes
 * (a grab checked against the barrier passes `seen` to
 * input_grab_unbarred, which refuses with -EAGAIN if it changed since).
 * input_unbar: lift it, if it is still for `pid`.
 */
int64_t input_barrier(uint64_t *changes);
void    input_unbar(int64_t pid);
int     input_grab_unbarred(struct input_client *client, uint64_t seen);

/* Also call `handler` when the user presses Ctrl+Alt+Backspace (in
 * interrupt context, no locks held: it must only wake someone up). The
 * display uses it to take the screen back from a stuck program. */
void input_set_emergency_handler(void (*handler)(void));

/* A snapshot of the current state (for the kernel itself). */
void input_get_state(struct input_state *out);

/*
 * The same for a program (SYS_INPUT_STATE, audit 2): what is being typed
 * - the keys and buttons held, the modifiers, the event counts, the
 * pointer - only to the program that has the input now (the secure
 * screen's while it is up), or to root while no secure screen or lock
 * holds the input. Anyone else gets those as zeros: polling them was a
 * key logger, the secure screen's password included. The devices, the
 * layout, the screen size and `grabbed` are for everyone. One look under
 * the lock: the owner checked is the owner whose keys are copied (G8b).
 */
void input_get_state_for(struct input_state *out, int64_t pid, bool root);

/* Who has the input (INPUT_CONFIG_GET_OWNER, abi/input.h): for anyone;
 * the owner's name only with `names` (root, the person logged in). */
void input_get_owner(struct input_owner *out, bool names);

/* The pointer configuration (SYS_INPUT_CONFIG, abi/input.h). Set
 * checks it first (input_config_valid): 0 or -EINVAL; -EAGAIN if it
 * changes the key repeat more often than the PS/2 keyboard can take
 * (INPUT_REPEAT_CHANGE_*; nothing is changed then). Who may set it is
 * the system call's business (proc/syscall_input.c). */
bool input_config_valid(const struct input_config *c);
void input_get_config(struct input_config *out);
int  input_set_config(const struct input_config *c);

/* The keyboard layout: by name ("us", "de", ...). 0 or -ENOENT. */
int  input_set_layout(const char *name);
const struct keymap *input_layout(void);

/* Does the secure screen have the keyboard, or is the session locked?
 * (Then nothing about the keys may change: input_may_configure.) */
bool input_secure_or_held(void);

/* --------------------------------------------- for the tests only -- */

/* Forget the keys and buttons held down, the locks, a pending dead key,
 * the barrier and the repeat-change budget, so a test starts from a
 * known state. */
void input_reset_state(void);

/* Is a dead key waiting for its letter? (The tests' look inside.) */
bool input_dead_key_pending(void);

#endif
