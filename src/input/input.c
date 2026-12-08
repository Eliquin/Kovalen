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
 *     it stays on the screen.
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
 * hostage.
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
 * LOCKING
 * Drivers report from interrupt handlers, readers run in threads; one
 * spinlock, always taken with interrupts off, protects everything here.
 * Drawing the pointer (slow) and lighting LEDs happen AFTER the lock is
 * dropped. Lock order: input_lock, then the console's input lock (tty.c).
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
/* Two 64-bit words: every key code below KEY_COUNT must have its bit. */
_Static_assert(KEY_COUNT <= 2 * 64, "keys_down and hidden_releases hold 128 keys");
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

/*
 * Put an event in a client's queue (input_lock held). Pointer movements
 * without button changes merge with a movement still waiting at the end
 * of the queue: the reader sees one bigger step instead of many small
 * ones, which is all it needs.
 */
static void client_push(struct input_client *client, const struct input_event *event)
{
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
        wait_queue_wake_all(&client->waiters);
        poll_notify(client);
        return;
    }
    client->queue[(client->head + client->count) % INPUT_QUEUE_SIZE] = *event;
    client->count++;
    wait_queue_wake_all(&client->waiters);
    poll_notify(client);                      /* the desktop waits in SYS_HANDLE_WAIT */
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

/* Take the grab away (input_lock held). Returns the client, or NULL. */
static struct input_client *revoke_locked(void)
{
    struct input_client *victim = grabber;
    if (victim != NULL) {
        hidden_releases[0] = keys_down[0];
        hidden_releases[1] = keys_down[1];
        victim->grabbing = false;
        victim->revoked = true;
        grabber = NULL;
        wait_queue_wake_all(&victim->waiters);
        poll_notify(victim);
    }
    return victim;
}

/* Ctrl+Alt+Del (either Delete key; with or without Shift). */
bool key_is_secure_attention(uint16_t key, bool pressed, uint32_t mods)
{
    return pressed && key == KEY_DELETE && (mods & MOD_CTRL) && (mods & MOD_ALT);
}

/* ---------------------------------------------------------- drivers -- */

void input_report_key(uint16_t key, bool pressed)
{
    if (key == KEY_NONE || key >= KEY_COUNT)
        return;
    random_note_event((uint64_t)key << 1 | pressed);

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
    bool hide = !pressed && (hidden_releases[key / 64] & hidden_bit);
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
    if (pressed && mod == 0 && lock == 0)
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
    bool emergency = pressed && !repeat && key == KEY_BACKSPACE &&
                     (modifiers & MOD_CTRL) && (modifiers & MOD_ALT) &&
                     secure == NULL && !secure_hold;
    if (emergency)
        revoked = revoke_locked();
    /* The secure attention key: no program sees it, only the session's
     * handler - and the secure screen, as a note that it was pressed.
     * Its release is hidden too (nobody saw it go down). */
    bool attention = key_is_secure_attention(key, pressed, modifiers);
    if (attention) {
        hidden_releases[key / 64] |= hidden_bit;
        if (!repeat && secure != NULL) {
            struct input_event note = event;
            note.type = INPUT_EVENT_ATTENTION;
            note.key = KEY_NONE;
            note.codepoint = 0;
            client_push(secure, &note);
        }
    }

    key_event_count++;
    if (!emergency && !attention && !hide)
        deliver(&event);
    uint32_t led_state = modifiers;
    void (*leds)(uint32_t) = led_handler;
    void (*on_emergency)(void) = emergency_handler;
    void (*on_attention)(void) = attention && !repeat ? attention_handler : NULL;
    spin_unlock_irqrestore(&input_lock, flags);

    if (leds_changed && leds != NULL)
        leds(led_state);
    if (emergency && on_emergency != NULL)
        on_emergency();
    if (on_attention != NULL)
        on_attention();
    if (revoked != NULL)
        kprintf("\n[input] Ctrl+Alt+Backspace: keyboard and mouse taken back from \"%s\"\n",
                revoked->name);
    if (console_scroll_pending())
        console_catch_up();             /* a scroll key for the console (tty.c) */
}

/* Common part of both pointer reports (input_lock held): move, update
 * the buttons, build and deliver the event. */
static void pointer_update_locked(int32_t new_x, int32_t new_y, int32_t wheel,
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
    if (new_x == pointer_x && new_y == pointer_y && changed == 0 &&
        wheel == 0 && hwheel == 0)
        return;                         /* nothing to tell (e.g. at the edge) */

    struct input_event event = {
        .time_ms = timer_uptime_ms(),
        .type = INPUT_EVENT_POINTER,
        .modifiers = (uint16_t)modifiers,
        .buttons = buttons,
        .changed = changed,
        .x = new_x,
        .y = new_y,
        .dx = new_x - pointer_x,
        .dy = new_y - pointer_y,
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
    random_note_event((uint64_t)(uint32_t)dx << 32 | (uint32_t)dy);
    uint64_t flags = spin_lock_irqsave(&input_lock);
    int32_t old_x = pointer_x, old_y = pointer_y;
    dx = scale_motion(dx, &speed_carry_x);
    dy = scale_motion(dy, &speed_carry_y);
    pointer_update_locked(clamp((int64_t)pointer_x + dx, INT32_MIN, INT32_MAX),
                          clamp((int64_t)pointer_y + dy, INT32_MIN, INT32_MAX),
                          wheel, hwheel, buttons);
    bool moved = pointer_x != old_x || pointer_y != old_y;
    int32_t x = pointer_x, y = pointer_y;
    spin_unlock_irqrestore(&input_lock, flags);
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
    pointer_update_locked(px, py, wheel, 0, buttons);
    bool moved = pointer_x != old_x || pointer_y != old_y;
    spin_unlock_irqrestore(&input_lock, flags);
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

int input_grab(struct input_client *client)
{
    uint64_t flags = spin_lock_irqsave(&input_lock);
    int result = 0;
    if (grabber == client) {
        result = 0;
    } else if (grabber != NULL) {
        result = -EBUSY;
    } else {
        grabber = client;
        hidden_releases[0] = keys_down[0];
        hidden_releases[1] = keys_down[1];
        client->grabbing = true;
        client->revoked = false;
        client->overflowed = false;
        client->count = 0;
        client->head = 0;
    }
    spin_unlock_irqrestore(&input_lock, flags);
    return result;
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
        hidden_releases[0] = keys_down[0];
        hidden_releases[1] = keys_down[1];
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
    if (was && !on && secure == NULL) {
        hidden_releases[0] = keys_down[0];
        hidden_releases[1] = keys_down[1];
        expose_locked();
    }
    spin_unlock_irqrestore(&input_lock, flags);
}

bool input_secure_active(void)
{
    return __atomic_load_n(&secure, __ATOMIC_ACQUIRE) != NULL;
}

void input_release(struct input_client *client)
{
    uint64_t flags = spin_lock_irqsave(&input_lock);
    if (grabber == client) {
        grabber = NULL;
        hidden_releases[0] = keys_down[0];
        hidden_releases[1] = keys_down[1];
    }
    if (secure == client) {
        /* The secure screen ended: the one under it has the input again,
         * and must draw everything (its frames were dropped meanwhile). */
        secure = NULL;
        hidden_releases[0] = keys_down[0];
        hidden_releases[1] = keys_down[1];
        if (grabber != NULL && !secure_hold) {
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
    }
    client->grabbing = false;
    /* Wake anyone still waiting in input_read so they notice. */
    wait_queue_wake_all(&client->waiters);
    spin_unlock_irqrestore(&input_lock, flags);
    poll_notify(client);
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
    secure_hold = false;
    struct input_client *top = secure;
    if (top != NULL) {
        secure = NULL;
        top->grabbing = false;
        top->revoked = true;
        wait_queue_wake_all(&top->waiters);
    }
    spin_unlock_irqrestore(&input_lock, flags);
    if (top != NULL)
        poll_notify(top);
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

void input_get_state(struct input_state *out)
{
    memset(out, 0, sizeof *out);
    uint64_t flags = spin_lock_irqsave(&input_lock);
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
    spin_unlock_irqrestore(&input_lock, flags);
}

void input_get_state_for(struct input_state *out, int64_t pid, bool root)
{
    input_get_state(out);
    uint64_t flags = spin_lock_irqsave(&input_lock);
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
    return layout;
}

void input_reset_state(void)
{
    uint64_t flags = spin_lock_irqsave(&input_lock);
    keys_down[0] = keys_down[1] = 0;
    hidden_releases[0] = hidden_releases[1] = 0;
    modifiers = 0;
    pointer_buttons = 0;
    dead_keys.dead = 0;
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
