/*
 * abi/input.h - keyboard and mouse events: the definitions shared by the
 * kernel (input/input.h) and user programs (the SYS_INPUT_* system calls).
 *
 * THE BIG PICTURE
 * Every keyboard and mouse driver turns its hardware's bytes into the SAME
 * kind of message, a `struct input_event`, and hands it to the kernel's
 * input hub (input/input.c). The hub keeps track of the modifier keys and
 * the mouse position, works out which character a key types in the chosen
 * keyboard layout, and delivers the event to ONE place:
 *
 *   - normally the text console, which turns key presses into the bytes
 *     that programs read with SYS_CONSOLE_READ (letters as UTF-8, arrow
 *     keys as "ESC [ A" ... like a terminal);
 *   - or the program that has GRABBED the input with SYS_INPUT_OPEN (in
 *     Stage 8: the window manager). It receives every event, key releases
 *     and mouse movements included, and nobody else sees them.
 *
 * KEY CODES name PHYSICAL keys, by what is printed on them on a US
 * keyboard: KEY_Q is the key right of Tab, whatever the layout. On a
 * French keyboard that key types 'a' - which character a key types is in
 * the event's `codepoint`, computed with the layout. Use `key` for
 * shortcuts and games (WASD), `codepoint` for text.
 */
#ifndef ABI_INPUT_H
#define ABI_INPUT_H

#include <stdint.h>

enum key_code {
    KEY_NONE = 0,
    /* Letters (1-26), by their US position. */
    KEY_A, KEY_B, KEY_C, KEY_D, KEY_E, KEY_F, KEY_G, KEY_H, KEY_I, KEY_J,
    KEY_K, KEY_L, KEY_M, KEY_N, KEY_O, KEY_P, KEY_Q, KEY_R, KEY_S, KEY_T,
    KEY_U, KEY_V, KEY_W, KEY_X, KEY_Y, KEY_Z,
    /* The number row (27-36). */
    KEY_1, KEY_2, KEY_3, KEY_4, KEY_5, KEY_6, KEY_7, KEY_8, KEY_9, KEY_0,
    /* Typing keys. */
    KEY_ENTER, KEY_ESCAPE, KEY_BACKSPACE, KEY_TAB, KEY_SPACE,
    KEY_MINUS,          /* - _ */
    KEY_EQUAL,          /* = + */
    KEY_LEFT_BRACKET,   /* [ { */
    KEY_RIGHT_BRACKET,  /* ] } */
    KEY_BACKSLASH,      /* \ | (on ISO keyboards: the key left of Enter) */
    KEY_SEMICOLON,      /* ; : */
    KEY_APOSTROPHE,     /* ' " */
    KEY_GRAVE,          /* ` ~ (left of 1) */
    KEY_COMMA,          /* , < */
    KEY_PERIOD,         /* . > */
    KEY_SLASH,          /* / ? */
    KEY_102ND,          /* ISO keyboards only: the key right of left Shift */
    /* Function and control keys. */
    KEY_CAPS_LOCK,
    KEY_F1, KEY_F2, KEY_F3, KEY_F4, KEY_F5, KEY_F6,
    KEY_F7, KEY_F8, KEY_F9, KEY_F10, KEY_F11, KEY_F12,
    KEY_PRINT_SCREEN, KEY_SCROLL_LOCK, KEY_PAUSE,
    KEY_INSERT, KEY_HOME, KEY_PAGE_UP, KEY_DELETE, KEY_END, KEY_PAGE_DOWN,
    KEY_RIGHT, KEY_LEFT, KEY_DOWN, KEY_UP,
    /* The numeric keypad. */
    KEY_NUM_LOCK, KEY_KP_SLASH, KEY_KP_STAR, KEY_KP_MINUS, KEY_KP_PLUS,
    KEY_KP_ENTER,
    KEY_KP_1, KEY_KP_2, KEY_KP_3, KEY_KP_4, KEY_KP_5,
    KEY_KP_6, KEY_KP_7, KEY_KP_8, KEY_KP_9, KEY_KP_0, KEY_KP_PERIOD,
    KEY_MENU,           /* the "context menu" key */
    /* Modifiers. */
    KEY_LEFT_CTRL, KEY_LEFT_SHIFT, KEY_LEFT_ALT, KEY_LEFT_SUPER,
    KEY_RIGHT_CTRL, KEY_RIGHT_SHIFT, KEY_RIGHT_ALT, KEY_RIGHT_SUPER,
    KEY_COUNT,          /* the v1 keys: 106, frozen (src/abi/interface/v1.lock) */
    /* MEDIA KEYS (K541): the consumer-control keys - USB HID's usage page
     * 0x0C (Play/Pause 0xCD, Scan Next 0xB5, Scan Previous 0xB6, Stop
     * 0xB7, Mute 0xE2, Volume Increment 0xE9, Volume Decrement 0xEA) and
     * the PS/2 keyboards' E0 codes for the same (a laptop's Fn keys: E0
     * 22, E0 19, E0 10, E0 24, E0 20, E0 30, E0 2E). They come after
     * KEY_COUNT, which stays 106 for programs built against v1 (as
     * AUDIO_OP_COUNT stayed 15): such a program may size a table by it,
     * so the desktop never passes these keys on to a window - it acts on
     * the volume keys itself (the master volume and mute, as the panel's
     * speaker does) and keeps the others until a media session decides
     * which app they go to (PLAN.md K541). They type no character. */
    KEY_MEDIA_PLAY_PAUSE = KEY_COUNT,
    KEY_MEDIA_NEXT,
    KEY_MEDIA_PREVIOUS,
    KEY_MEDIA_STOP,
    KEY_VOLUME_MUTE,
    KEY_VOLUME_UP,
    KEY_VOLUME_DOWN,
    KEY_CODE_END        /* keep last: every key code is below it; stays at
                           most 128 (a 128-bit "down" map) */
};

/* Modifier and lock state, in every event (combine with |). */
#define MOD_LEFT_SHIFT    (1u << 0)
#define MOD_RIGHT_SHIFT   (1u << 1)
#define MOD_LEFT_CTRL     (1u << 2)
#define MOD_RIGHT_CTRL    (1u << 3)
#define MOD_LEFT_ALT      (1u << 4)
#define MOD_RIGHT_ALT     (1u << 5)   /* "AltGr" on most European layouts */
#define MOD_LEFT_SUPER    (1u << 6)   /* the Windows key */
#define MOD_RIGHT_SUPER   (1u << 7)
#define MOD_CAPS_LOCK     (1u << 8)
#define MOD_NUM_LOCK      (1u << 9)
#define MOD_SCROLL_LOCK   (1u << 10)
#define MOD_SHIFT  (MOD_LEFT_SHIFT | MOD_RIGHT_SHIFT)
#define MOD_CTRL   (MOD_LEFT_CTRL  | MOD_RIGHT_CTRL)
#define MOD_ALT    (MOD_LEFT_ALT   | MOD_RIGHT_ALT)
#define MOD_SUPER  (MOD_LEFT_SUPER | MOD_RIGHT_SUPER)

/* Mouse buttons (combine with |). */
#define BUTTON_LEFT       (1u << 0)
#define BUTTON_RIGHT      (1u << 1)
#define BUTTON_MIDDLE     (1u << 2)
#define BUTTON_BACK       (1u << 3)   /* "button 4", the side button */
#define BUTTON_FORWARD    (1u << 4)   /* "button 5" */

enum input_event_type {
    INPUT_EVENT_KEY      = 1,
    INPUT_EVENT_POINTER  = 2,   /* the mouse moved, a button or the wheel */
    /* The reader was too slow and events were LOST before this one. Key
     * releases may be missing: ask SYS_INPUT_STATE which keys and buttons
     * are really down now. */
    INPUT_EVENT_OVERFLOW = 3,
    /* "Resync": the program had the input all along but saw nothing for a
     * while - the secure screen (docs/SERVICES.md section 14) or a locked
     * session had it. Draw EVERYTHING again (frames sent meanwhile never
     * reached the screen) AND forget what you believed about the keys:
     * keys pressed or released meanwhile were not told, and keys still
     * held from before send no repeats and no release (G8b). Ask
     * SYS_INPUT_STATE which keys and buttons are down now. Only to the
     * program that has the input under it. */
    INPUT_EVENT_EXPOSE   = 4,
    /* Ctrl+Alt+Del, the secure attention key: never delivered to any
     * program - only this note, and only to the secure screen. */
    INPUT_EVENT_ATTENTION = 5,
};

/* SYS_INPUT_OPEN's flags. */
#define INPUT_OPEN_SECURE 1u    /* the kernel's secure screen only: on top
                                 * of whoever has the input */
#define INPUT_OPEN_MEDIA_KEYS 2u /* also deliver the media keys, codes from
                                 * KEY_COUNT to KEY_CODE_END (K541): a v1
                                 * program may size a table by KEY_COUNT,
                                 * so only a reader that asks gets them */

enum key_action {
    KEY_ACTION_RELEASE = 0,
    KEY_ACTION_PRESS   = 1,
    KEY_ACTION_REPEAT  = 2,     /* held down: the keyboard repeats it */
};

struct input_event {
    uint64_t time_ms;           /* uptime when it happened                  */
    uint16_t type;              /* enum input_event_type                    */
    uint16_t modifiers;         /* MOD_* after this event                   */

    /* --- INPUT_EVENT_KEY --- */
    uint16_t key;               /* enum key_code                            */
    uint16_t action;            /* enum key_action                          */
    /* The Unicode character this press types in the current layout, or 0
     * (releases, keys like F1, the first half of a dead-key accent). With
     * Ctrl or Alt held this is the plain character of the key ('c' for
     * Ctrl+C), so shortcuts work in every layout. */
    uint32_t codepoint;
    /* Rarely non-zero: a dead-key accent (e.g. '^') that could not be
     * combined with this character. Type it BEFORE `codepoint`. */
    uint32_t accent;

    /* --- INPUT_EVENT_POINTER --- */
    uint32_t buttons;           /* BUTTON_* held down after this event      */
    uint32_t changed;           /* BUTTON_* that went down or up            */
    int32_t  x, y;              /* pointer position, in screen pixels       */
    /* How far it moved, in pixels. For a relative mouse (PS/2, USB):
     * its movement at the configured speed, whole - also where the
     * screen's edge keeps x and y from changing (K1072), so a program
     * that turns or scrolls by dx (a game, a 3D view) keeps getting it.
     * For VMware's absolute pointer: the change of x and y. */
    int32_t  dx, dy;
    int32_t  wheel;             /* scroll steps: + = up (away from you)     */
    int32_t  hwheel;            /* horizontal steps: + = right              */
};

/* SYS_INPUT_STATE: what is true RIGHT NOW. */
#define INPUT_DEVICE_KEYBOARD   (1u << 0)
#define INPUT_DEVICE_MOUSE      (1u << 1)   /* a PS/2 mouse                    */
#define INPUT_DEVICE_WHEEL      (1u << 2)   /* ... with a scroll wheel         */
#define INPUT_DEVICE_5BUTTONS   (1u << 3)   /* ... with back/forward buttons   */
#define INPUT_DEVICE_ABSOLUTE   (1u << 4)   /* VMware's absolute pointer: the
                                               mouse enters and leaves the VM
                                               window freely */

#define INPUT_LAYOUT_NAME_MAX   16
#define INPUT_OWNER_NAME_MAX    64

struct input_state {
    int32_t  x, y;              /* pointer position                         */
    uint32_t buttons;
    uint32_t modifiers;
    uint32_t screen_width;      /* the pointer stays inside this            */
    uint32_t screen_height;
    uint32_t devices;           /* INPUT_DEVICE_*                           */
    uint32_t grabbed;           /* 1 = some program has the input           */
    uint64_t keys_down[2];      /* bit k = key code k is held down          */
    uint64_t key_events;        /* totals since boot                        */
    uint64_t pointer_events;
    uint64_t dropped_events;    /* lost because a reader was too slow       */
    char     layout[INPUT_LAYOUT_NAME_MAX];
};

/*
 * WHO HAS THE KEYBOARD (G8b; docs/AI.md 3.1: honest, machine-readable
 * state). SYS_INPUT_CONFIG(INPUT_CONFIG_GET_OWNER, struct input_owner *out)
 * -> 0: a record any program may read, so a person's tools - and an
 * agent explaining a refusal - can say who has the input and why a
 * program can't take it. `version` and `size` say what this kernel
 * filled in; fields are only ever added at the end.
 *
 *   flags            INPUT_OWNER_*
 *   pid              the program the input goes to now (the secure
 *                    screen's, the grabber's); 0: the console, or nobody
 *                    (INPUT_OWNER_HOLD)
 *   agent            the agent that program runs as (docs/AGENTS.md), 0
 *   barred_pid       Ctrl+Alt+Backspace took the input from this program:
 *                    it and every program it started (even one that
 *                    outlived it and was re-parented, K437) get -EPERM
 *                    from SYS_INPUT_OPEN until the person hands the
 *                    foreground over; 0: none
 *   console_dropped  key sequences the console's buffer had no room for,
 *                    since boot (a whole sequence is dropped, never half)
 *   name             the program's name - for root and the person logged
 *                    in only ("" for anyone else)
 *
 * An agent (docs/AGENTS.md) gets the state only (K437): the flags,
 * version and size; pid, agent and barred_pid only for a program of its
 * own (0 otherwise, even with INPUT_OWNER_BARRED set), no name, and
 * console_dropped 0 (it moves with the person's typing).
 *
 * What is being typed is never in it (SYS_INPUT_STATE keeps that for the
 * program that has the input).
 */
#define INPUT_OWNER_VERSION     1u
#define INPUT_OWNER_GRAB        (1u << 0)   /* a program holds the input    */
#define INPUT_OWNER_SECURE      (1u << 1)   /* the kernel's secure screen   */
#define INPUT_OWNER_HOLD        (1u << 2)   /* locked: nobody gets input    */
#define INPUT_OWNER_BARRED      (1u << 3)   /* barred_pid is set            */

struct input_owner {
    uint32_t version;           /* INPUT_OWNER_VERSION                      */
    uint32_t size;              /* sizeof(struct input_owner) of the kernel */
    uint32_t flags;             /* INPUT_OWNER_*                            */
    uint32_t agent;
    int64_t  pid;
    int64_t  barred_pid;
    uint64_t console_dropped;
    char     name[INPUT_OWNER_NAME_MAX];
};

/*
 * SYS_INPUT_CONFIG: how the pointer behaves, for everyone (the hub
 * applies it before any program sees an event).
 *
 *   SYS_INPUT_CONFIG(INPUT_CONFIG_GET, struct input_config *out)      -> 0
 *   SYS_INPUT_CONFIG(INPUT_CONFIG_SET, const struct input_config *in) -> 0
 *   SYS_INPUT_CONFIG(INPUT_CONFIG_SET_LAYOUT, const char *name)       -> 0
 *   SYS_INPUT_CONFIG(INPUT_CONFIG_GET_OWNER, struct input_owner *out) -> 0
 *                  who has the keyboard (above); anyone
 *   SYS_INPUT_CONFIG(INPUT_CONFIG_EXPLAIN, struct input_explain *io)  -> 0
 *                  which rule refuses this program a call (below); anyone
 *
 *   pointer_speed  per cent, INPUT_SPEED_MIN..INPUT_SPEED_MAX: a relative
 *                  mouse's (PS/2) movements are multiplied by it (with
 *                  the fractions carried over, so slow movements are not
 *                  lost). VMware's absolute pointer is not affected: it
 *                  is wherever your own computer's pointer is.
 *   flags          INPUT_CONFIG_LEFT_HANDED: the left and right buttons
 *                  are swapped; INPUT_CONFIG_NATURAL_SCROLL: the wheel
 *                  scrolls the other way ("content follows the finger").
 *   repeat_delay_ms, repeat_rate
 *                  how long a key is held before it repeats (250-1000 ms;
 *                  a PS/2 keyboard knows 250, 500, 750 and 1000) and how
 *                  often it then repeats (2-30 per second). The PS/2
 *                  keyboard is told (it repeats keys by itself); for USB
 *                  keyboards the kernel repeats them. Both 0 in a SET:
 *                  leave them as they are (programs that only change the
 *                  pointer); one of them 0: -EINVAL.
 *   reserved       must be 0.
 *
 * SET_LAYOUT switches the keyboard layout ("us", "de"... - the names
 * the shell's `keymap` lists; at most INPUT_LAYOUT_NAME_MAX - 1 bytes),
 * as `keymap` does: -ENOENT for an unknown one.
 *
 * Anyone may GET. SET and SET_LAYOUT (G8b) are for root, and for the
 * FOREGROUND program of the person logged in (the one they are looking
 * at, or a program it started); with nobody logged in, for root only -
 * and SET_LAYOUT also for the session's login screen (K770, owner, 25
 * December 2026: the program sessionk started as the login screen,
 * running as nobody, in the foreground, while nobody is logged in), so a
 * person can choose the layout their password is typed in. Once someone
 * logs in, the layout goes back to what it was when the login screen
 * started, and the desktop then sets the person's own. A
 * background job, or another account's, must not turn the mouse of
 * whoever sits at the computer upside down or change what their keys
 * type. Errors, each one rule:
 *   -EINVAL   an unknown op, a speed out of range, unknown flags,
 *             reserved not 0
 *   -EFAULT   a bad pointer
 *   -EBUSY    the secure screen has the keyboard, or the session is
 *             locked: nothing about the keys changes under a password
 *   -EPERM    not root, and not the foreground program of the person
 *             logged in (or nobody is logged in)
 *   (INPUT_CONFIG_EXPLAIN says which of the -EBUSY / -EPERM rules it was)
 *   -EAGAIN   the key repeat was changed too often: a PS/2 keyboard
 *             loses the keys typed while it is told (0xF3), so a change
 *             of the repeat is allowed INPUT_REPEAT_CHANGE_BURST times at
 *             once, then one per INPUT_REPEAT_CHANGE_REFILL_MS (the
 *             pointer and the layout are not limited)
 * Nothing is kept on disk: the desktop sets it from its settings
 * ([mouse] and [keyboard] in desktop.conf) when it starts.
 */
#define INPUT_REPEAT_CHANGE_BURST       4u
#define INPUT_REPEAT_CHANGE_REFILL_MS   1000u
#define INPUT_CONFIG_GET            0u
#define INPUT_CONFIG_SET            1u
#define INPUT_CONFIG_SET_LAYOUT     2u
#define INPUT_CONFIG_GET_OWNER      3u    /* struct input_owner *out (G8b) */
#define INPUT_CONFIG_EXPLAIN        4u    /* struct input_explain *io (K436) */

#define INPUT_SPEED_MIN             25u     /* per cent                    */
#define INPUT_SPEED_DEFAULT         100u
#define INPUT_SPEED_MAX             400u

#define INPUT_CONFIG_LEFT_HANDED    (1u << 0)
#define INPUT_CONFIG_NATURAL_SCROLL (1u << 1)
#define INPUT_CONFIG_FLAGS          (INPUT_CONFIG_LEFT_HANDED | INPUT_CONFIG_NATURAL_SCROLL)

#define INPUT_REPEAT_DELAY_MIN      250u    /* ms                          */
#define INPUT_REPEAT_DELAY_DEFAULT  500u
#define INPUT_REPEAT_DELAY_MAX      1000u
#define INPUT_REPEAT_RATE_MIN       2u      /* repeats per second          */
#define INPUT_REPEAT_RATE_DEFAULT   20u
#define INPUT_REPEAT_RATE_MAX       30u

struct input_config {
    uint32_t pointer_speed;     /* per cent                                 */
    uint32_t flags;             /* INPUT_CONFIG_*                           */
    uint16_t repeat_delay_ms;   /* before a held key repeats (0: as it is)  */
    uint16_t repeat_rate;       /* repeats per second (0: as it is)         */
    uint32_t reserved;          /* 0                                        */
};
_Static_assert(sizeof(struct input_config) == 16, "struct input_config is ABI");
_Static_assert(sizeof(struct input_owner) == 104, "struct input_owner is ABI");

/*
 * WHY A CALL IS REFUSED (K436; docs/AI.md 3.1: a refusal says which rule
 * decided). SYS_INPUT_OPEN and SYS_INPUT_CONFIG's SET and SET_LAYOUT
 * return only an error number; the rule behind it is asked for with
 *
 *   SYS_INPUT_CONFIG(INPUT_CONFIG_EXPLAIN, struct input_explain *io) -> 0
 *
 * as `firewall explain` asks NET_FW_EXPLAIN. The program fills in
 * `question` (and 0 in `reserved`); the kernel answers for THE CALLING
 * PROGRAM, as it is now, by the very checks the call itself makes:
 * `result` is what the call would return from its permission rules (0
 * or -EPERM / -EBUSY), `reason` the rule that decided (INPUT_REASON_*,
 * a number programs may switch on: they never change meaning, new ones
 * are only added), `text` the same in words for a person ('\0'-ended).
 * Anyone may ask; it says nothing about other programs that the owner
 * record (INPUT_CONFIG_GET_OWNER) doesn't already say. An answer is a
 * moment: the person can hand the foreground over right after it.
 *
 * What it does not explain: errors about the call's own values (-EINVAL,
 * -EFAULT, -ENOENT for an unknown layout, -EAGAIN for the key repeat's
 * rate limit, above) - the error number is the whole reason there. An
 * agent gets -EACCES for every input call but INPUT_CONFIG_GET_OWNER
 * from the agent gate before any of these rules (docs/AGENTS.md: the
 * refusal is in its action log, with the reason).
 *
 * Errors: -EINVAL an unknown question or reserved not 0; -EFAULT.
 */
#define INPUT_EXPLAIN_VERSION       1u
#define INPUT_EXPLAIN_OPEN          1u  /* SYS_INPUT_OPEN(0)                */
#define INPUT_EXPLAIN_OPEN_SECURE   2u  /* SYS_INPUT_OPEN(INPUT_OPEN_SECURE)*/
#define INPUT_EXPLAIN_CONFIGURE     3u  /* INPUT_CONFIG_SET (and, before
                                           K770, SET_LAYOUT: the same rule) */
#define INPUT_EXPLAIN_SET_LAYOUT    4u  /* INPUT_CONFIG_SET_LAYOUT (K770)   */

#define INPUT_REASON_ALLOWED        0u  /* no rule refuses it now           */
#define INPUT_REASON_NOT_FOREGROUND 1u  /* -EPERM: not the program the person
                                           is looking at (nor started by it) */
#define INPUT_REASON_BARRED         2u  /* -EPERM: Ctrl+Alt+Backspace took the
                                           input from it or a program it
                                           descends from (barred_pid)       */
#define INPUT_REASON_NOT_SECURE_SCREEN 3u /* -EPERM: INPUT_OPEN_SECURE is the
                                           kernel's secure screen's only    */
#define INPUT_REASON_TAKEN          4u  /* -EBUSY: a program has the input
                                           already (one at a time); for
                                           OPEN_SECURE: a secure screen     */
#define INPUT_REASON_SECURE_OR_LOCKED 5u /* -EBUSY: the secure screen or a
                                           locked session has the keyboard  */
#define INPUT_REASON_NOBODY_LOGGED_IN 6u /* -EPERM: nobody is logged in: root
                                           only                             */
#define INPUT_REASON_OTHER_ACCOUNT  7u  /* -EPERM: neither root nor the
                                           person logged in                 */
#define INPUT_EXPLAIN_TEXT_MAX      160u

struct input_explain {
    uint32_t version;           /* out: INPUT_EXPLAIN_VERSION               */
    uint32_t size;              /* out: sizeof(struct input_explain)        */
    uint32_t question;          /* in:  INPUT_EXPLAIN_*                     */
    uint32_t reserved;          /* in:  0                                   */
    int32_t  result;            /* out: 0 or the call's -errno              */
    uint32_t reason;            /* out: INPUT_REASON_*                      */
    char     text[INPUT_EXPLAIN_TEXT_MAX];  /* out: the reason in words     */
};
_Static_assert(sizeof(struct input_explain) == 184, "struct input_explain is ABI");

#endif
