/*
 * input.c - the input hub.
 *
 * WHY A HUB?
 * Without one, every driver would talk to every user of input directly:
 * the keyboard driver to the console, the mouse driver to ... whom? With a
 * hub in the middle, drivers only say WHAT HAPPENED ("the key at the
 * position of US-Q went down", "the mouse moved 3 pixels left") and the
 * hub decides what it means and who gets it:
 *
 *    keyboard.c --\                       /--> the console (input/tty.c)
 *    mouse.c    ---+--> input hub --------+       or, instead,
 *    vmmouse.c  --/   (state, layout)      \--> the program that grabbed
 *                                                the input (Stage 8: the
 *                                                window manager)
 *
 * THE STATE THE HUB KEEPS
 *   - which keys are down (a 128-bit map), to tell presses from repeats
 *     and to answer SYS_INPUT_STATE after a reader lost events;
 *   - the modifiers (Shift, Ctrl, ...) and the lock keys (Caps, Num,
 *     Scroll), whose LEDs it asks the keyboard driver to light;
 *   - the keyboard layout and a pending dead key (input/keymap.c);
 *   - the pointer position and buttons. Relative mice (PS/2) move it by
 *     their deltas; VMware's absolute pointer sets it directly. Either way
 *     it stays on the screen - but a relative mouse's event still carries
 *     its whole movement in dx/dy where the edge holds x/y (K1072).
 *   - the pointer configuration (SYS_INPUT_CONFIG, abi/input.h): a speed
 *     for relative mice, left-handed buttons, the scroll direction. It is
 *     applied here, before the event exists, so every program - and the
 *     console's mouse - sees the same, already-adjusted pointer.
 *
 * GRABS
 * At most one client "grabs" the input: it then gets every event and
 * nobody else gets any (not even the console - typing into a game must
 * not also type into the shell). Its queue holds INPUT_QUEUE_SIZE events;
 * mouse movements merge while they wait, so the queue fills only when the
 * reader is stuck. Then new events are dropped, and once the reader has
 * caught up it gets one INPUT_EVENT_OVERFLOW so it knows to re-read the
 * state.
 *
 * Ctrl+Alt+Backspace takes the input away from a grabbing program (its
 * reads then fail with -EPIPE). A frozen program can't hold the keyboard
 * hostage - nor take it straight back (G8b): the program it was taken
 * from is BARRED, it and its children can't grab again until the person
 * hands the foreground over (input.h, "THE BARRIER"); meanwhile the
 * console's Ctrl+C interrupts whatever mode the program set (tty.c).
 *
 * A NEW OWNER STARTS CLEAN. Whenever the input changes hands (a grab, a
 * release, Ctrl+Alt+Backspace, the secure screen, a lock), the keys held
 * at that moment are HIDDEN from the new owner: neither their repeats
 * nor their releases reach it (it never saw them go down - holding
 * Ctrl+Alt+Backspace must not send the console Alt+Backspace), and a
 * dead key waiting for its letter is forgotten (the accent typed into
 * one program must not land on the next one's first letter).
 *
 * WAKE-UPS. A reader (input_read) or poller (SYS_HANDLE_WAIT) is woken
 * when its queue goes from empty to not empty, when events were lost, and
 * when the input is taken from it - not for every event after the first:
 * while events wait, a reader never sleeps (input_read sleeps only with
 * count == 0 and overflowed false, checked under input_lock, and the
 * push that ends that state is the one that wakes). A burst of motion or
 * keys costs one wake-up, not one per event.
 *
 * THE SECURE SCREEN (docs/SERVICES.md section 14)
 * Ctrl+Alt+Del, the secure attention key, is never delivered to any
 * program: it calls the session's attention handler. The kernel's secure
 * screen grabs with input_grab_secure: ON TOP of the ordinary grabber,
 * which keeps its grab but gets nothing until the secure screen lets go -
 * then one INPUT_EVENT_EXPOSE (draw everything again). Ctrl+Alt+Backspace
 * never takes the input from the secure screen (a locked session must not
 * be opened by a key); only the rescue console does (input_revoke_grab).
 *
 * THE AGENTS' STOP (docs/AI.md 3.1, docs/AGENTS.md): Ctrl+Alt+Pause is,
 * like Ctrl+Alt+Del, never delivered to anyone - not a grabbing program,
 * not the secure screen, not the console. It calls the agents' handler,
 * which wakes a kernel thread that pauses every agent. A program can
 * neither see it nor block it: it is handled here, before any queue, in
 * the keyboard's interrupt.
 *
 * LOCKING
 * Drivers report from interrupt handlers, readers run in threads; one
 * spinlock, always taken with interrupts off, protects everything here.
 * Drawing the pointer (slow) and lighting LEDs happen AFTER the lock is
 * dropped. Lock order: input_lock, then the console's input lock (tty.c);
 * input_lock, then process_lock (tty.c notes who had the keyboard at a
 * Ctrl+C, K892) - so nothing may take input_lock while holding
 * process_lock (process.c calls into input only after dropping it).
 */
#include "input/input.h"
#include "sched/poll.h"
#include "abi/syscall.h"
#include "input/keymap.h"
#include "input/tty.h"
#include "drivers/screen.h"
#include "drivers/timer.h"
#include "sync/spinlock.h"
#include "sched/thread.h"
#include "lib/kprintf.h"
#include "lib/string.h"
#include "lib/errno.h"
#include "lib/random.h"

static struct spinlock input_lock = SPINLOCK_INIT("input");

/* Everything below is protected by input_lock. */
static uint64_t keys_down[2];
/* Two 64-bit words: every key code below KEY_CODE_END (the media keys
 * included, K541) must have its bit. */
_Static_assert(KEY_CODE_END <= 2 * 64, "keys_down and hidden_releases hold 128 keys");
static uint32_t modifiers;
static uint32_t devices;
static const struct keymap *layout;
static struct keymap_state dead_keys;

static int32_t  pointer_x, pointer_y;
static uint32_t pointer_buttons;
static uint32_t screen_w = 1, screen_h = 1;

static struct input_client *grabber;
static struct input_client *secure;     /* the secure screen: above grabber */
static bool secure_hold;                /* locked: nobody else gets input   */
/* THE BARRIER (input.h): the program the input was taken from, 0: none,
 * and how often the barrier changed (for input_grab_unbarred). */
static int64_t  barred_pid;
static uint64_t barrier_changes;
/* Changes of the key repeat left before -EAGAIN, and when one was last
 * added back (INPUT_REPEAT_CHANGE_*, abi/input.h). */
static uint32_t repeat_changes_left = INPUT_REPEAT_CHANGE_BURST;
static uint64_t repeat_refilled_ms;
/* Keys that were already down when the current destination (a grabbing
 * client, or the console after a grab ended) started receiving: their
 * releases are not passed on - it never saw them go down. Without this,
 * a program started with Enter would begin with "Enter released". */
static uint64_t hidden_releases[2];

/* The pointer configuration, and the fractions of a pixel a slowed-down
 * (or sped-up) relative mouse has moved but not yet shown: at 50 %, two
 * 1-pixel steps make one pixel, instead of none at all. */
static struct input_config config = { .pointer_speed = INPUT_SPEED_DEFAULT,
                                       .repeat_delay_ms = INPUT_REPEAT_DELAY_DEFAULT,
                                       .repeat_rate = INPUT_REPEAT_RATE_DEFAULT };
static int32_t speed_carry_x, speed_carry_y;

static uint64_t key_event_count;
static uint64_t pointer_event_count;
static uint64_t dropped_event_count;

static void (*led_handler)(uint32_t modifiers);
static void (*repeat_handler)(uint32_t delay_ms, uint32_t rate);
static void (*emergency_handler)(void);
static void (*attention_handler)(void);
static void (*agent_pause_handler)(void);

/* ----------------------------------------------------------- helpers -- */

static bool key_is_down(uint16_t key)
{
    return (keys_down[key / 64] >> (key % 64)) & 1;
}

static void set_key_down(uint16_t key, bool down)
{
    uint64_t bit = 1ull << (key % 64);
    if (down)
        keys_down[key / 64] |= bit;
    else
        keys_down[key / 64] &= ~bit;
}

/* The MOD_* bit a modifier key controls, or 0. */
static uint32_t modifier_bit(uint16_t key)
{
    switch (key) {
    case KEY_LEFT_SHIFT:  return MOD_LEFT_SHIFT;
    case KEY_RIGHT_SHIFT: return MOD_RIGHT_SHIFT;
    case KEY_LEFT_CTRL:   return MOD_LEFT_CTRL;
    case KEY_RIGHT_CTRL:  return MOD_RIGHT_CTRL;
    case KEY_LEFT_ALT:    return MOD_LEFT_ALT;
    case KEY_RIGHT_ALT:   return MOD_RIGHT_ALT;
    case KEY_LEFT_SUPER:  return MOD_LEFT_SUPER;
    case KEY_RIGHT_SUPER: return MOD_RIGHT_SUPER;
    default:              return 0;
    }
}

/* The lock a lock key toggles, or 0. */
static uint32_t lock_bit(uint16_t key)
{
    switch (key) {
    case KEY_CAPS_LOCK:   return MOD_CAPS_LOCK;
    case KEY_NUM_LOCK:    return MOD_NUM_LOCK;
    case KEY_SCROLL_LOCK: return MOD_SCROLL_LOCK;
    default:              return 0;
    }
}

static int32_t clamp(int64_t value, int32_t low, int32_t high)
{
    if (value < low)
        return low;
    if (value > high)
        return high;
    return (int32_t)value;
}

/* a + b and -a without overflowing int32 (which C leaves undefined):
 * movements merged while a reader is slow, and wheel values straight
 * from a device or the hypervisor, can be anything. */
static int32_t add_saturating(int32_t a, int32_t b)
{
    return clamp((int64_t)a + b, INT32_MIN, INT32_MAX);
}

static int32_t negate_saturating(int32_t a)
{
    return clamp(-(int64_t)a, INT32_MIN, INT32_MAX);
}

/* The input changes hands (input_lock held): what is held now is hidden
 * from the new owner (its repeats and releases), and a pending dead key
 * is forgotten (see the top, "A NEW OWNER STARTS CLEAN"). */
static void new_owner_locked(void)
{
    hidden_releases[0] = keys_down[0];
    hidden_releases[1] = keys_down[1];
    dead_keys.dead = 0;
}

/* Does the console get the input now (input_lock held)? */
static bool console_has_input_locked(void)
{
    return secure == NULL && !secure_hold && grabber == NULL;
}

/* Wake whoever waits on `client` (input_lock held): its readers, and its
 * pollers (the desktop waits in SYS_HANDLE_WAIT). */
static void client_wake(struct input_client *client)
{
    client->wakeups++;
    wait_queue_wake_all(&client->waiters);
    poll_notify(client);
}

/*
 * Put an event in a client's queue (input_lock held). Pointer movements
 * without button changes merge with a movement still waiting at the end
 * of the queue: the reader sees one bigger step instead of many small
 * ones, which is all it needs.
 */
static void client_push(struct input_client *client, const struct input_event *event)
{
    /* The media keys (K541) only to a reader that opened with
     * INPUT_OPEN_MEDIA_KEYS: v1 programs know codes below KEY_COUNT. */
    if (event->type == INPUT_EVENT_KEY && event->key >= KEY_COUNT && !client->media_keys)
        return;
    if (client->overflowed) {           /* wait until the reader caught up */
        dropped_event_count++;
        return;
    }
    if (event->type == INPUT_EVENT_POINTER && event->changed == 0 && client->count > 0) {
        struct input_event *last =
            &client->queue[(client->head + client->count - 1) % INPUT_QUEUE_SIZE];
        if (last->type == INPUT_EVENT_POINTER && last->changed == 0 &&
            last->buttons == event->buttons) {
            last->time_ms = event->time_ms;
            last->modifiers = event->modifiers;
            last->x = event->x;
            last->y = event->y;
            last->dx = add_saturating(last->dx, event->dx);
            last->dy = add_saturating(last->dy, event->dy);
            last->wheel = add_saturating(last->wheel, event->wheel);
            last->hwheel = add_saturating(last->hwheel, event->hwheel);
            return;
        }
    }
    if (client->count == INPUT_QUEUE_SIZE) {
        client->overflowed = true;
        dropped_event_count++;
        client_wake(client);
        return;
    }
    client->queue[(client->head + client->count) % INPUT_QUEUE_SIZE] = *event;
    client->count++;
    /* Only the first event wakes (see the top, WAKE-UPS): with more
     * already waiting, nobody sleeps on this queue. */
    if (client->count == 1)
        client_wake(client);
}

/* Send an event to its one destination (input_lock held). */
static void deliver(const struct input_event *event)
{
    if (secure != NULL)
        client_push(secure, event);
    else if (secure_hold)
        return;                         /* locked, between two secure screens */
    else if (grabber != NULL)
        client_push(grabber, event);
    else
        tty_deliver(event);
}

/* Set the barrier on `pid` (input_lock held; see input.h). A kernel
 * client (pid 0) bars nobody. While it stands, the console's Ctrl+C is
 * an interrupt in any mode, so the shell can end the barred program. */
static void bar_locked(int64_t pid)
{
    if (pid == 0)
        return;
    barred_pid = pid;
    barrier_changes++;
    tty_force_signals(true);
}

/* Take the grab away (input_lock held). Returns the client, or NULL. */
static struct input_client *revoke_locked(void)
{
    struct input_client *victim = grabber;
    if (victim != NULL) {
        new_owner_locked();
        victim->grabbing = false;
        victim->revoked = true;
        grabber = NULL;
        bar_locked(victim->owner_pid);
        client_wake(victim);
    }
    return victim;
}

/* Ctrl+Alt+Del (either Delete key; with or without Shift). */
bool key_is_secure_attention(uint16_t key, bool pressed, uint32_t mods)
{
    return pressed && key == KEY_DELETE && (mods & MOD_CTRL) && (mods & MOD_ALT);
}

/* Ctrl+Alt+Pause (PS/2 sends Ctrl+Pause as "Break", E0 46: the same key
 * code here; with or without Shift). */
bool key_is_agent_pause(uint16_t key, bool pressed, uint32_t mods)
{
    return pressed && key == KEY_PAUSE && (mods & MOD_CTRL) && (mods & MOD_ALT);
}

/* ---------------------------------------------------------- drivers -- */

void input_report_key(uint16_t key, bool pressed)
{
    if (key == KEY_NONE || key >= KEY_CODE_END)
        return;
    random_note_event(RANDOM_SOURCE_KEYBOARD, (uint64_t)key << 1 | pressed);

    uint64_t flags = spin_lock_irqsave(&input_lock);
    bool was_down = key_is_down(key);
    if (!pressed && !was_down) {
        /* A release without a press: the press happened before we were
         * listening, or went to a reader that was revoked. Nothing to do. */
        spin_unlock_irqrestore(&input_lock, flags);
        return;
    }
    bool repeat = pressed && was_down;
    set_key_down(key, pressed);
    uint64_t hidden_bit = 1ull << (key % 64);
    /* A key held since before the current owner got the input: neither
     * its repeats nor its release are the owner's (L2: Ctrl+Alt+Backspace
     * held must not repeat Alt+Backspace into the console). Its next
     * real press, after the release, is. */
    bool hidden = (hidden_releases[key / 64] & hidden_bit) != 0;
    bool hide = hidden && (!pressed || repeat);
    if (!pressed)
        hidden_releases[key / 64] &= ~hidden_bit;

    uint32_t mod = modifier_bit(key);
    uint32_t lock = lock_bit(key);
    bool leds_changed = false;
    if (mod != 0) {
        if (repeat) {                   /* holding Shift: nothing new */
            spin_unlock_irqrestore(&input_lock, flags);
            return;
        }
        if (pressed)
            modifiers |= mod;
        else
            modifiers &= ~mod;
    } else if (lock != 0) {
        if (repeat) {                   /* holding Caps Lock must not blink */
            spin_unlock_irqrestore(&input_lock, flags);
            return;
        }
        if (pressed) {
            modifiers ^= lock;
            leds_changed = true;
        }
    }

    struct input_event event = {
        .time_ms = timer_uptime_ms(),
        .type = INPUT_EVENT_KEY,
        .key = key,
        .action = !pressed ? KEY_ACTION_RELEASE : repeat ? KEY_ACTION_REPEAT
                                                         : KEY_ACTION_PRESS,
        .buttons = pointer_buttons,
        .x = pointer_x,
        .y = pointer_y,
    };
    /* The two chords nobody sees (below) type nothing either: they must
     * not touch a pending dead key. A hidden repeat goes nowhere. */
    bool attention = key_is_secure_attention(key, pressed, modifiers);
    bool agents_stop = key_is_agent_pause(key, pressed, modifiers);
    if (pressed && mod == 0 && lock == 0 && !hide && !attention && !agents_stop)
        keymap_translate(layout, &dead_keys, key, modifiers, &event.codepoint,
                         &event.accent);
    event.modifiers = (uint16_t)modifiers;

    /* The emergency exit: Ctrl+Alt+Backspace takes the input back - and,
     * through the emergency handler, the screen (proc/syscall_display.c).
     * The key press itself goes nowhere. Not while the secure screen is
     * up or the session is locked: the desktop under it gets no input
     * anyway, and taking it away would end a locked person's session for
     * anyone at the keyboard. (The key then goes to the secure screen.) */
    struct input_client *revoked = NULL;
    char revoked_name[PROGRAM_NAME_MAX] = "";
    bool emergency = pressed && !repeat && key == KEY_BACKSPACE &&
                     (modifiers & MOD_CTRL) && (modifiers & MOD_ALT) &&
                     secure == NULL && !secure_hold;
    if (emergency) {
        revoked = revoke_locked();
        /* M1: the name is copied now; the client may be freed the moment
         * the lock is dropped (its program closes the handle). */
        if (revoked != NULL && revoked->name != NULL)
            strlcpy(revoked_name, revoked->name, sizeof revoked_name);
    }
    /* The secure attention key: no program sees it, only the session's
     * handler - and the secure screen, as a note that it was pressed.
     * Its release is hidden too (nobody saw it go down) - but only when
     * this event IS its press. A repeat that became the chord (Delete
     * held and repeating, then Ctrl+Alt pressed: K1072) is swallowed,
     * yet the owner saw Delete go down, so its release must still reach
     * it, and the repeats after Ctrl or Alt is let go too; hiding the
     * release here left the program with Delete held for ever. */
    if (attention) {
        if (!repeat)
            hidden_releases[key / 64] |= hidden_bit;
        if (!repeat && secure != NULL) {
            struct input_event note = event;
            note.type = INPUT_EVENT_ATTENTION;
            note.key = KEY_NONE;
            note.codepoint = 0;
            client_push(secure, &note);
        }
    }
    /* Ctrl+Alt+Pause: every agent is paused (docs/AGENTS.md). Nobody
     * gets the key, its repeats or its release - wherever the input is.
     * As above, only its press hides the release: a Pause that was
     * already down (and delivered) when Ctrl+Alt joined it is released
     * to the owner that saw it go down (K1072). */
    if (agents_stop && !repeat)
        hidden_releases[key / 64] |= hidden_bit;

    key_event_count++;
    if (!emergency && !attention && !agents_stop && !hide)
        deliver(&event);
    bool to_console = console_has_input_locked();
    uint32_t led_state = modifiers;
    void (*leds)(uint32_t) = led_handler;
    void (*on_emergency)(void) = emergency_handler;
    void (*on_attention)(void) = attention && !repeat ? attention_handler : NULL;
    void (*on_agents_stop)(void) = agents_stop && !repeat ? agent_pause_handler : NULL;
    int32_t x = pointer_x, y = pointer_y;
    spin_unlock_irqrestore(&input_lock, flags);

    if (leds_changed && leds != NULL)
        leds(led_state);
    if (emergency && on_emergency != NULL)
        on_emergency();
    if (on_attention != NULL)
        on_attention();
    if (on_agents_stop != NULL)
        on_agents_stop();
    if (revoked != NULL) {
        kprintf("\n[input] Ctrl+Alt+Backspace: keyboard and mouse taken back from \"%s\"\n",
                revoked_name);
        /* The console has the pointer again: draw it where it is now (it
         * was not drawn while the program had it, P2). */
        if (to_console)
            console_pointer_moved(x, y);
    }
    if (console_scroll_pending())
        console_catch_up();             /* a scroll key for the console (tty.c) */
}

/* Common part of both pointer reports (input_lock held): move, update
 * the buttons, build and deliver the event.
 *
 * `relative` is set for a relative mouse (input_report_motion), whose
 * movement is (dx, dy) at the configured speed: the event's dx and dy
 * carry that movement whole, even where the clamp at the screen's edge
 * keeps x and y from changing (K1072). A game or a 3D view that turns
 * by dx would otherwise stop turning once the pointer reached the edge,
 * and lose part of the step that reached it. For the absolute pointer
 * dx and dy are the change of the position, as before. */
static void pointer_update_locked(int32_t new_x, int32_t new_y, bool relative,
                                  int32_t rel_dx, int32_t rel_dy, int32_t wheel,
                                  int32_t hwheel, uint32_t buttons)
{
    buttons &= BUTTON_LEFT | BUTTON_RIGHT | BUTTON_MIDDLE | BUTTON_BACK | BUTTON_FORWARD;
    if ((config.flags & INPUT_CONFIG_LEFT_HANDED) &&
        ((buttons & BUTTON_LEFT) != 0) != ((buttons & BUTTON_RIGHT) != 0))
        buttons ^= BUTTON_LEFT | BUTTON_RIGHT;  /* exactly one of them: swap */
    if (config.flags & INPUT_CONFIG_NATURAL_SCROLL) {
        wheel = negate_saturating(wheel);
        hwheel = negate_saturating(hwheel);
    }
    new_x = clamp(new_x, 0, (int32_t)screen_w - 1);
    new_y = clamp(new_y, 0, (int32_t)screen_h - 1);
    uint32_t changed = buttons ^ pointer_buttons;
    int32_t dx = relative ? rel_dx : new_x - pointer_x;
    int32_t dy = relative ? rel_dy : new_y - pointer_y;
    /* Nothing to tell: no movement (not even one held at the edge), no
     * button, no wheel. */
    if (new_x == pointer_x && new_y == pointer_y && dx == 0 && dy == 0 && changed == 0 &&
        wheel == 0 && hwheel == 0)
        return;

    struct input_event event = {
        .time_ms = timer_uptime_ms(),
        .type = INPUT_EVENT_POINTER,
        .modifiers = (uint16_t)modifiers,
        .buttons = buttons,
        .changed = changed,
        .x = new_x,
        .y = new_y,
        .dx = dx,
        .dy = dy,
        .wheel = wheel,
        .hwheel = hwheel,
    };
    pointer_x = new_x;
    pointer_y = new_y;
    pointer_buttons = buttons;
    pointer_event_count++;
    deliver(&event);
}

/*
 * A relative movement at the configured speed (input_lock held). The
 * hundredths that don't make a whole pixel are kept in *carry for the
 * next movement in that direction; a change of direction starts afresh
 * (else a jitter back and forth would add up to a drift).
 */
static int32_t scale_motion(int32_t delta, int32_t *carry)
{
    if (config.pointer_speed == 100)
        return delta;
    if ((delta > 0 && *carry < 0) || (delta < 0 && *carry > 0))
        *carry = 0;
    /* |delta| is at most a few hundred (one mouse packet), the speed at
     * most 400: the product fits easily in 64 bits. */
    int64_t hundredths = (int64_t)delta * config.pointer_speed + *carry;
    int64_t pixels = hundredths / 100;      /* towards zero, either sign */
    *carry = (int32_t)(hundredths - pixels * 100);
    return clamp(pixels, INT32_MIN, INT32_MAX);
}

void input_report_motion(int32_t dx, int32_t dy, int32_t wheel, int32_t hwheel,
                         uint32_t buttons)
{
    random_note_event(RANDOM_SOURCE_POINTER, (uint64_t)(uint32_t)dx << 32 | (uint32_t)dy);
    uint64_t flags = spin_lock_irqsave(&input_lock);
    int32_t old_x = pointer_x, old_y = pointer_y;
    dx = scale_motion(dx, &speed_carry_x);
    dy = scale_motion(dy, &speed_carry_y);
    pointer_update_locked(clamp((int64_t)pointer_x + dx, INT32_MIN, INT32_MAX),
                          clamp((int64_t)pointer_y + dy, INT32_MIN, INT32_MAX),
                          true, dx, dy, wheel, hwheel, buttons);
    bool moved = pointer_x != old_x || pointer_y != old_y;
    int32_t x = pointer_x, y = pointer_y;
    /* P2: the console's pointer is drawn only while the console has the
     * input; a program holding it (the desktop) draws its own, and the
     * console's is put right when the console gets it back. */
    bool to_console = console_has_input_locked();
    spin_unlock_irqrestore(&input_lock, flags);
    if (!to_console)
        return;
    if (moved)
        console_pointer_moved(x, y);
    else if (wheel != 0 && console_scroll_pending())
        console_catch_up();             /* the console scrolls (tty.c) */
}

void input_report_position(uint32_t x, uint32_t y, uint32_t range, int32_t wheel,
                           uint32_t buttons)
{
    if (range == 0)
        return;
    if (x > range)
        x = range;
    if (y > range)
        y = range;
    uint64_t flags = spin_lock_irqsave(&input_lock);
    /* Scale 0..range to 0..size-1, rounding to the nearest pixel. */
    int32_t px = (int32_t)(((uint64_t)x * (screen_w - 1) + range / 2) / range);
    int32_t py = (int32_t)(((uint64_t)y * (screen_h - 1) + range / 2) / range);
    int32_t old_x = pointer_x, old_y = pointer_y;
    pointer_update_locked(px, py, false, 0, 0, wheel, 0, buttons);
    bool moved = pointer_x != old_x || pointer_y != old_y;
    bool to_console = console_has_input_locked();       /* P2, as above */
    spin_unlock_irqrestore(&input_lock, flags);
    if (!to_console)
        return;
    if (moved)
        console_pointer_moved(px, py);
    else if (wheel != 0 && console_scroll_pending())
        console_catch_up();             /* the console scrolls (tty.c) */
}

void input_devices_add(uint32_t new_devices)
{
    uint64_t flags = spin_lock_irqsave(&input_lock);
    devices |= new_devices;
    spin_unlock_irqrestore(&input_lock, flags);
}

void input_devices_remove(uint32_t old_devices)
{
    uint64_t flags = spin_lock_irqsave(&input_lock);
    devices &= ~old_devices;
    spin_unlock_irqrestore(&input_lock, flags);
}

void input_set_led_handler(void (*handler)(uint32_t modifiers))
{
    /* Not called right away: the keyboard starts with its LEDs off,
     * which matches our state, and its interrupts aren't on yet. */
    uint64_t flags = spin_lock_irqsave(&input_lock);
    led_handler = handler;
    spin_unlock_irqrestore(&input_lock, flags);
}

void input_set_repeat_handler(void (*handler)(uint32_t delay_ms, uint32_t rate))
{
    uint64_t flags = spin_lock_irqsave(&input_lock);
    repeat_handler = handler;
    spin_unlock_irqrestore(&input_lock, flags);
}

void input_repeat_timing(uint32_t *delay_ms, uint32_t *interval_ms)
{
    uint64_t flags = spin_lock_irqsave(&input_lock);
    *delay_ms = config.repeat_delay_ms;
    *interval_ms = 1000u / config.repeat_rate;
    spin_unlock_irqrestore(&input_lock, flags);
}

void input_set_emergency_handler(void (*handler)(void))
{
    uint64_t flags = spin_lock_irqsave(&input_lock);
    emergency_handler = handler;
    spin_unlock_irqrestore(&input_lock, flags);
}

input_agent_pause_fn input_set_agent_pause_handler(input_agent_pause_fn handler)
{
    uint64_t flags = spin_lock_irqsave(&input_lock);
    input_agent_pause_fn old = agent_pause_handler;
    agent_pause_handler = handler;
    spin_unlock_irqrestore(&input_lock, flags);
    return old;
}

input_attention_fn input_set_attention_handler(input_attention_fn handler)
{
    uint64_t flags = spin_lock_irqsave(&input_lock);
    input_attention_fn old = attention_handler;
    attention_handler = handler;
    spin_unlock_irqrestore(&input_lock, flags);
    return old;
}

/* ---------------------------------------------------------- readers -- */

void input_client_init(struct input_client *client, const char *name)
{
    memset(client, 0, sizeof *client);
    client->name = name;
    wait_queue_init(&client->waiters, "input client");
}

/* input_grab and input_grab_unbarred (input_lock held). */
static int grab_locked(struct input_client *client)
{
    if (grabber == client)
        return 0;
    if (grabber != NULL)
        return -EBUSY;
    grabber = client;
    if (secure == NULL && !secure_hold)
        new_owner_locked();             /* else the screen above has it */
    client->grabbing = true;
    client->revoked = false;
    client->overflowed = false;
    client->count = 0;
    client->head = 0;
    return 0;
}

int input_grab(struct input_client *client)
{
    uint64_t flags = spin_lock_irqsave(&input_lock);
    int result = grab_locked(client);
    spin_unlock_irqrestore(&input_lock, flags);
    return result;
}

int input_grab_unbarred(struct input_client *client, uint64_t seen)
{
    uint64_t flags = spin_lock_irqsave(&input_lock);
    /* The barrier moved since the caller checked it (a Ctrl+Alt+Backspace
     * in between): its check must be made again. */
    int result = barrier_changes != seen ? -EAGAIN : grab_locked(client);
    spin_unlock_irqrestore(&input_lock, flags);
    return result;
}

int64_t input_barrier(uint64_t *changes)
{
    uint64_t flags = spin_lock_irqsave(&input_lock);
    int64_t pid = barred_pid;
    if (changes != NULL)
        *changes = barrier_changes;
    spin_unlock_irqrestore(&input_lock, flags);
    return pid;
}

void input_unbar(int64_t pid)
{
    uint64_t flags = spin_lock_irqsave(&input_lock);
    if (barred_pid != 0 && barred_pid == pid) {
        barred_pid = 0;
        barrier_changes++;
        tty_force_signals(false);
    }
    spin_unlock_irqrestore(&input_lock, flags);
}

int input_grab_secure(struct input_client *client)
{
    uint64_t flags = spin_lock_irqsave(&input_lock);
    int result = 0;
    if (secure == client) {
        result = 0;
    } else if (secure != NULL || grabber == client) {
        result = -EBUSY;
    } else {
        secure = client;
        new_owner_locked();
        client->grabbing = true;
        client->revoked = false;
        client->overflowed = false;
        client->count = 0;
        client->head = 0;
    }
    spin_unlock_irqrestore(&input_lock, flags);
    return result;
}

static void expose_locked(void)
{
    if (grabber == NULL)
        return;
    struct input_event expose = {
        .time_ms = timer_uptime_ms(),
        .type = INPUT_EVENT_EXPOSE,
        .modifiers = (uint16_t)modifiers,
        .buttons = pointer_buttons,
        .x = pointer_x,
        .y = pointer_y,
    };
    client_push(grabber, &expose);
}

void input_secure_hold(bool on)
{
    uint64_t flags = spin_lock_irqsave(&input_lock);
    bool was = secure_hold;
    secure_hold = on;
    if (on != was && secure == NULL)
        new_owner_locked();             /* nobody, or the grabber again */
    if (was && !on && secure == NULL)
        expose_locked();
    bool to_console = console_has_input_locked();
    int32_t x = pointer_x, y = pointer_y;
    spin_unlock_irqrestore(&input_lock, flags);
    if (was && !on && to_console)
        console_pointer_moved(x, y);
}

bool input_secure_active(void)
{
    uint64_t flags = spin_lock_irqsave(&input_lock);
    bool active = secure != NULL;
    spin_unlock_irqrestore(&input_lock, flags);
    return active;
}

bool input_secure_or_held(void)
{
    uint64_t flags = spin_lock_irqsave(&input_lock);
    bool busy = secure != NULL || secure_hold;
    spin_unlock_irqrestore(&input_lock, flags);
    return busy;
}

void input_release(struct input_client *client)
{
    uint64_t flags = spin_lock_irqsave(&input_lock);
    bool changed = false;
    if (grabber == client) {
        grabber = NULL;
        if (secure == NULL && !secure_hold)
            new_owner_locked();         /* the console has it now */
        changed = true;
    }
    if (secure == client) {
        /* The secure screen ended: the one under it has the input again,
         * and must draw everything (its frames were dropped meanwhile). */
        secure = NULL;
        new_owner_locked();
        if (!secure_hold)
            expose_locked();
        changed = true;
    }
    client->grabbing = false;
    bool to_console = changed && console_has_input_locked();
    int32_t x = pointer_x, y = pointer_y;
    /* Wake anyone still waiting in input_read so they notice. */
    client_wake(client);
    spin_unlock_irqrestore(&input_lock, flags);
    if (to_console)
        console_pointer_moved(x, y);    /* P2: the console's pointer again */
}

uint32_t input_poll(struct input_client *client)
{
    uint64_t flags = spin_lock_irqsave(&input_lock);
    uint32_t ready = 0;
    if (client->count > 0 || client->overflowed)
        ready |= HANDLE_READABLE;
    if (client->revoked || !client->grabbing)
        ready |= HANDLE_HUNG_UP;
    spin_unlock_irqrestore(&input_lock, flags);
    return ready;
}

bool input_revoke_grab(void)
{
    uint64_t flags = spin_lock_irqsave(&input_lock);
    struct input_client *victim = revoke_locked();
    /* The rescue console: the secure screen goes too. */
    if (secure_hold && victim == NULL && secure == NULL)
        new_owner_locked();             /* locked, nobody had it: now the console */
    secure_hold = false;
    struct input_client *top = secure;
    if (top != NULL) {
        secure = NULL;
        top->grabbing = false;
        top->revoked = true;
        new_owner_locked();
        client_wake(top);
    }
    int32_t x = pointer_x, y = pointer_y;
    spin_unlock_irqrestore(&input_lock, flags);
    if (victim != NULL || top != NULL)
        console_pointer_moved(x, y);    /* P2: the console has it again */
    return victim != NULL || top != NULL;
}

long input_read(struct input_client *client, struct input_event *out, size_t max,
                uint64_t deadline, bool interruptible)
{
    if (max == 0)
        return 0;
    if (deadline != 0)
        sched_assert_may_block();

    uint64_t flags = spin_lock_irqsave(&input_lock);
    long result;
    for (;;) {
        if (client->count > 0 || client->overflowed) {
            size_t taken = 0;
            while (taken < max && client->count > 0) {
                out[taken++] = client->queue[client->head];
                client->head = (client->head + 1) % INPUT_QUEUE_SIZE;
                client->count--;
            }
            /* All queued events are out: now report the gap. */
            if (taken < max && client->count == 0 && client->overflowed) {
                out[taken++] = (struct input_event){
                    .time_ms = timer_uptime_ms(),
                    .type = INPUT_EVENT_OVERFLOW,
                    .modifiers = (uint16_t)modifiers,
                    .buttons = pointer_buttons,
                    .x = pointer_x,
                    .y = pointer_y,
                };
                client->overflowed = false;
            }
            result = (long)taken;
            break;
        }
        if (client->revoked) {
            result = -EPIPE;
            break;
        }
        if (!client->grabbing) {
            result = -EPIPE;            /* released: nothing will ever come */
            break;
        }
        if (deadline == 0) {
            result = 0;
            break;
        }
        int waited = interruptible
            ? wait_queue_wait_interruptible(&client->waiters, &input_lock, deadline)
            : wait_queue_wait_idle(&client->waiters, &input_lock, deadline);
        if (waited == -EINTR) {
            result = -EINTR;
            break;
        }
        if (waited == -ETIMEDOUT) {
            /* One last look: an event may have arrived with the timeout. */
            if (client->count == 0 && !client->overflowed && !client->revoked) {
                result = 0;
                break;
            }
        }
    }
    spin_unlock_irqrestore(&input_lock, flags);
    return result;
}

/* The whole record (input_lock held). */
static void state_locked(struct input_state *out)
{
    out->x = pointer_x;
    out->y = pointer_y;
    out->buttons = pointer_buttons;
    out->modifiers = modifiers;
    out->screen_width = screen_w;
    out->screen_height = screen_h;
    out->devices = devices;
    out->grabbed = grabber != NULL;
    out->keys_down[0] = keys_down[0];
    out->keys_down[1] = keys_down[1];
    out->key_events = key_event_count;
    out->pointer_events = pointer_event_count;
    out->dropped_events = dropped_event_count;
    strlcpy(out->layout, keymap_name(layout), sizeof out->layout);
}

void input_get_state(struct input_state *out)
{
    memset(out, 0, sizeof *out);
    uint64_t flags = spin_lock_irqsave(&input_lock);
    state_locked(out);
    spin_unlock_irqrestore(&input_lock, flags);
}

void input_get_owner(struct input_owner *out, bool names)
{
    memset(out, 0, sizeof *out);
    out->version = INPUT_OWNER_VERSION;
    out->size = sizeof *out;
    uint64_t flags = spin_lock_irqsave(&input_lock);
    /* The secure screen above everything; a lock gives it to nobody;
     * else the grabber, else the console. */
    const struct input_client *top = secure != NULL ? secure : secure_hold ? NULL : grabber;
    out->flags = (grabber != NULL ? INPUT_OWNER_GRAB : 0) |
                 (secure != NULL ? INPUT_OWNER_SECURE : 0) |
                 (secure_hold ? INPUT_OWNER_HOLD : 0) |
                 (barred_pid != 0 ? INPUT_OWNER_BARRED : 0);
    out->pid = top != NULL ? top->owner_pid : 0;
    out->agent = top != NULL ? top->owner_agent : 0;
    out->barred_pid = barred_pid;
    if (names && top != NULL && top->name != NULL)
        strlcpy(out->name, top->name, sizeof out->name);
    spin_unlock_irqrestore(&input_lock, flags);
    out->console_dropped = tty_dropped_count();
}

void input_get_state_for(struct input_state *out, int64_t pid, bool root)
{
    memset(out, 0, sizeof *out);
    /* One look: the owner checked here is the owner whose keys are
     * copied (before, the copy and the check were two lock takes, and an
     * owner change between them could hand one program another's keys). */
    uint64_t flags = spin_lock_irqsave(&input_lock);
    state_locked(out);
    const struct input_client *top = secure != NULL ? secure : secure_hold ? NULL : grabber;
    bool live = (top != NULL && top->owner_pid != 0 && top->owner_pid == pid) ||
                (root && secure == NULL && !secure_hold);
    spin_unlock_irqrestore(&input_lock, flags);
    if (live)
        return;
    out->x = out->y = 0;
    out->buttons = 0;
    out->modifiers = 0;
    out->keys_down[0] = out->keys_down[1] = 0;
    out->key_events = 0;
    out->pointer_events = 0;
    out->dropped_events = 0;
}

bool input_config_valid(const struct input_config *c)
{
    bool keep_repeat = c->repeat_delay_ms == 0 && c->repeat_rate == 0;
    bool repeat_ok = keep_repeat ||
        (c->repeat_delay_ms >= INPUT_REPEAT_DELAY_MIN &&
         c->repeat_delay_ms <= INPUT_REPEAT_DELAY_MAX &&
         c->repeat_rate >= INPUT_REPEAT_RATE_MIN && c->repeat_rate <= INPUT_REPEAT_RATE_MAX);
    return c->pointer_speed >= INPUT_SPEED_MIN && c->pointer_speed <= INPUT_SPEED_MAX &&
           (c->flags & ~INPUT_CONFIG_FLAGS) == 0 && repeat_ok && c->reserved == 0;
}

void input_get_config(struct input_config *out)
{
    uint64_t flags = spin_lock_irqsave(&input_lock);
    *out = config;
    spin_unlock_irqrestore(&input_lock, flags);
}

int input_set_config(const struct input_config *c)
{
    if (!input_config_valid(c))
        return -EINVAL;
    uint64_t flags = spin_lock_irqsave(&input_lock);
    struct input_config next = *c;
    if (next.repeat_delay_ms == 0) {        /* (both 0: valid) as it is */
        next.repeat_delay_ms = config.repeat_delay_ms;
        next.repeat_rate = config.repeat_rate;
    }
    bool repeat_changed = next.repeat_delay_ms != config.repeat_delay_ms ||
                          next.repeat_rate != config.repeat_rate;
    if (repeat_changed) {
        /* The budget (abi/input.h, -EAGAIN): one change back per
         * INPUT_REPEAT_CHANGE_REFILL_MS, at most the burst. */
        uint64_t now = timer_uptime_ms();
        uint64_t back = (now - repeat_refilled_ms) / INPUT_REPEAT_CHANGE_REFILL_MS;
        if (back > 0) {
            uint64_t left = repeat_changes_left + back;
            repeat_changes_left = left > INPUT_REPEAT_CHANGE_BURST ? INPUT_REPEAT_CHANGE_BURST
                                                                   : (uint32_t)left;
            repeat_refilled_ms += back * INPUT_REPEAT_CHANGE_REFILL_MS;
        }
        if (repeat_changes_left == 0) {
            spin_unlock_irqrestore(&input_lock, flags);
            return -EAGAIN;
        }
        if (repeat_changes_left == INPUT_REPEAT_CHANGE_BURST)
            repeat_refilled_ms = now;   /* full: the refill starts now */
        repeat_changes_left--;
    }
    config = next;
    speed_carry_x = speed_carry_y = 0;
    void (*repeat)(uint32_t, uint32_t) = repeat_handler;
    spin_unlock_irqrestore(&input_lock, flags);
    if (repeat_changed && repeat != NULL)
        repeat(next.repeat_delay_ms, next.repeat_rate);
    return 0;
}

int input_set_layout(const char *name)
{
    const struct keymap *map = keymap_find(name);
    if (map == NULL)
        return -ENOENT;
    uint64_t flags = spin_lock_irqsave(&input_lock);
    layout = map;
    dead_keys.dead = 0;
    spin_unlock_irqrestore(&input_lock, flags);
    return 0;
}

const struct keymap *input_layout(void)
{
    uint64_t flags = spin_lock_irqsave(&input_lock);
    const struct keymap *map = layout;
    spin_unlock_irqrestore(&input_lock, flags);
    return map;
}

bool input_dead_key_pending(void)
{
    uint64_t flags = spin_lock_irqsave(&input_lock);
    bool pending = dead_keys.dead != 0;
    spin_unlock_irqrestore(&input_lock, flags);
    return pending;
}

void input_reset_state(void)
{
    uint64_t flags = spin_lock_irqsave(&input_lock);
    keys_down[0] = keys_down[1] = 0;
    hidden_releases[0] = hidden_releases[1] = 0;
    modifiers = 0;
    pointer_buttons = 0;
    dead_keys.dead = 0;
    if (barred_pid != 0) {
        barred_pid = 0;
        barrier_changes++;
        tty_force_signals(false);
    }
    repeat_changes_left = INPUT_REPEAT_CHANGE_BURST;
    uint32_t state = modifiers;
    void (*leds)(uint32_t) = led_handler;
    spin_unlock_irqrestore(&input_lock, flags);
    if (leds != NULL)
        leds(state);
}

void input_init(void)
{
    layout = keymap_default();
    if (screen_width() > 0 && screen_height() > 0) {
        screen_w = (uint32_t)screen_width();
        screen_h = (uint32_t)screen_height();
    } else {
        /* No screen: keep a sensible pointer range anyway, so programs
         * that only want relative movement still work. */
        screen_w = 1024;
        screen_h = 768;
    }
    pointer_x = (int32_t)screen_w / 2;
    pointer_y = (int32_t)screen_h / 2;
}
