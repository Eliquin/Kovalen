/*
 * vkeys.c - the desktop's side of the on-screen keyboard (December 2026;
 * wm/protocol.h "THE ON-SCREEN KEYBOARD", the Virtual Keyboard app in
 * user/programs/vkeyboard).
 *
 * WHAT IT DOES
 *   - THE GATE. WM_KEY_SEND is a key the person clicked on the screen.
 *     The desktop types it into the window that has the keys only when
 *     every rule of protocol.h holds: the sender is the system's own
 *     /bin/vkeyboard, started by this desktop (checked as portal.c checks
 *     its portalk: the boot image's program, our child), running as the
 *     desktop's own account (root only on root's desktop), not as an
 *     agent; the key comes through its own
 *     shown no-focus window; the person's real pointer is on that window
 *     (a key exists because someone clicked or hovered there - no program
 *     or agent can move the hardware's pointer), and the keyboard has
 *     stayed put for WM_KEYS_SETTLE_MS (not just shown, raised, moved or
 *     uncovered: no keyboard brought up under a click meant for something
 *     else); a window of a program of the person's own account has the
 *     keys - never root's or another account's, never the desktop's own,
 *     never a system window, never while the root dialog or any portalk
 *     window is up, never while the screen is locked; and not faster
 *     than a person types. Anything else is refused with the rule's
 *     words (docs/AI.md 3.1).
 *   - THE NO-FOCUS FLAG. Only the genuine keyboard may open a
 *     WM_FLAG_NO_FOCUS window (vkeys_may_open_no_focus): a window that
 *     takes clicks without the focus is what a fake keyboard would need.
 *   - STARTING IT. WM_KEYBOARD_START from a program counts only when the
 *     person just asked in that program's window; the desktop's own ways
 *     (menu, Run) always may; never more than one keyboard being started.
 *   - TYPING. The key's character is worked out here, with the person's
 *     layout and the kernel's own tables (src/input/keymap.c, compiled
 *     into the user library), dead accents included, with the on-screen
 *     keyboard's own modifiers and locks; the event goes to the active
 *     window marked WM_INPUT_FROM_KEYBOARD. Nothing passes through the
 *     kernel's input: no raw input path exists for it, and a sent key is
 *     never a desktop shortcut, Ctrl+Alt+Del or the agents' stop key.
 *   - HONEST STATE. The keyboard is told where its keys go (the active
 *     window's title) or why they don't, each time that changes
 *     (WM_EV_KEY_TARGET; vkeys_tick looks after every batch of events).
 *   - NO STUCK KEYS. Keys it holds are let go - released to the window
 *     that got them - when the keys move elsewhere, when a rule stops
 *     holding, and when the keyboard or its window goes.
 *   - THE DOCK. WM_DOCK keeps the bottom of the work area for the
 *     keyboard's window: it loses its frame and spans the screen, and
 *     maximized windows fit above it (layout.c asks vkeys_dock_height).
 *     Given back when the window closes or the program ends.
 *
 * WHAT IT DOES NOT DO: the lock and login screens are separate programs
 * on the kernel's secure screen; the on-screen keyboard can't type there
 * (PLAN.md debt row K781: a keyboard inside the secure screen itself).
 */
#include "desktop.h"
#include "input/keymap.h"

/* Bits of the modifier keys, by key code (MOD_* of abi/input.h). */
static uint32_t modifier_bit(uint32_t key)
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

static uint32_t lock_bit(uint32_t key)
{
    switch (key) {
    case KEY_CAPS_LOCK:   return MOD_CAPS_LOCK;
    case KEY_NUM_LOCK:    return MOD_NUM_LOCK;
    case KEY_SCROLL_LOCK: return MOD_SCROLL_LOCK;
    default:              return 0;
    }
}

#define LOCKS (MOD_CAPS_LOCK | MOD_NUM_LOCK | MOD_SCROLL_LOCK)

/* The on-screen keyboard as the desktop knows it. One at a time: the
 * first genuine one to open its no-focus window is "the" keyboard until
 * it goes (its modifiers and the dock are one set). */
static struct {
    int64_t  pid;                       /* 0: none registered              */
    uint32_t window;                    /* its no-focus window             */
    /* Rule 4: the person's real pointer on that window, or when it left. */
    bool     pointer_in;
    uint64_t pointer_left;
    /* What it holds: keys down (bit k = key code k), the window they
     * went to, its own locks (XORed with the hardware's), a dead accent. */
    uint64_t down[2];
    uint32_t sent_to;                   /* window id the held keys went to */
    uint32_t locks;
    struct keymap_state dead;
    /* Rule 6: a bucket of WM_KEYS_BURST, refilled WM_KEYS_PER_SECOND. */
    uint32_t tokens;
    uint64_t refilled_at;
    /* What it was told last (WM_EV_KEY_TARGET only goes out on a change). */
    bool     told;
    uint32_t told_reason, told_modifiers, told_target;
    int32_t  told_dock;
    char     told_title[WM_TITLE_MAX];
    /* The dock: its window, the height kept (contents = frame). */
    uint32_t dock_window;
    int32_t  dock_height;
    /* WM_KEYBOARD_START: a start not yet seen opening its window, and
     * when a program's start was last taken (WM_KEYBOARD_START_GAP_MS). */
    int64_t  starting_pid;
    uint64_t starting_at;
    uint64_t asked_at;
    bool     asked_ever;
    /* Rule 4's stillness: the keyboard as last seen (its frame, shown or
     * not, how many windows over it overlap it) and when keys may come
     * again after it last changed. */
    struct gfx_rect seen_frame;
    bool     seen_minimized;
    int      seen_over;
    uint64_t settled_at;
    /* The dock's window minimized as last seen (the work area follows). */
    bool     dock_minimized;
} kb;

/* A start that never opens a window doesn't block the next one longer. */
#define START_PATIENCE_MS 8000

static const char *const reason_words[WM_KEYS_REASON_COUNT] = {
    [WM_KEYS_ON]           = "",
    [WM_KEYS_NOT_KEYBOARD] = "only the system's Virtual Keyboard, started from the desktop, "
                             "may type",
    [WM_KEYS_NOT_PERSON]   = "it must run as you - not as another account (root, on yours) or an agent",
    [WM_KEYS_NO_WINDOW]    = "keys come only through its own window, shown",
    [WM_KEYS_NOT_PRESENT]  = "the pointer is not on the keyboard",
    [WM_KEYS_NO_TARGET]    = "no window has the keys",
    [WM_KEYS_DESKTOP]      = "the desktop's own windows take only real keys",
    [WM_KEYS_SYSTEM]       = "system windows take only real keys",
    [WM_KEYS_PASSWORD]     = "the system's password dialog is open",
    [WM_KEYS_TOO_FAST]     = "keys came faster than a person types",
    [WM_KEYS_BAD_KEY]      = "that key can't be typed",
    [WM_KEYS_LOCKED]       = "the screen is locked",
    [WM_KEYS_OTHER_ACCOUNT] = "that window runs as another account (root, on yours)",
    [WM_KEYS_JUST_SHOWN]   = "the keyboard just appeared or moved - a moment, then click again",
};

/* ------------------------------------------------------- who it is -- */

/* Rules 1 and 2: is the client the system's on-screen keyboard, run by
 * the person? WM_KEYS_ON, or the rule that says no. Asked of the kernel
 * each time (a client is looked at only when it sends): the process's
 * path, parent, account and agent never change, and pids are never
 * reused, so the answer can't be raced. */
static uint32_t sender_rule(const struct client *c)
{
    struct process_details d;
    if (process_details(c->pid, &d) < 0)
        return WM_KEYS_NOT_KEYBOARD;    /* gone, or not ours to see */
    if (!(d.flags & PROCESS_DETAIL_SYSTEM) || d.parent_pid != desktop.pid ||
        strcmp(d.path, WM_KEYBOARD_PROGRAM) != 0)
        return WM_KEYS_NOT_KEYBOARD;
    if ((d.flags & PROCESS_DETAIL_AGENT) || d.uid != desktop.uid)
        return WM_KEYS_NOT_PERSON;
    return WM_KEYS_ON;
}

/* Rule 3: `id` is c's own no-focus window, shown. */
static struct window *own_window(const struct client *c, uint32_t id)
{
    struct window *w = window_find(id);
    if (w == NULL || w->client != c || !(w->flags & WM_FLAG_NO_FOCUS) || w->minimized)
        return NULL;
    return w;
}

/* -------------------------------------------------------- the target -- */

/* Rule 5 and the lock: where keys would go now. Sets *target (NULL when
 * refused) and returns WM_KEYS_ON or the rule. */
static uint32_t target_now(struct window **target)
{
    *target = NULL;
    /* The secure screen (a lock, the login screen) or a lock holding the
     * keys: the desktop's windows are hidden and nothing types there. */
    struct input_owner owner;
    if (input_owner_get(&owner) == 0 &&
        (owner.flags & (INPUT_OWNER_SECURE | INPUT_OWNER_HOLD)))
        return WM_KEYS_LOCKED;
    if (lock_requested())
        return WM_KEYS_LOCKED;
    if (portal_root_window() != NULL)
        return WM_KEYS_PASSWORD;
    for (int i = 0; i < stack_count; i++)
        if (stack[i]->system && !stack[i]->minimized)
            return WM_KEYS_SYSTEM;     /* any other portalk window: the file
                                          chooser, an agent's question (K789) */
    struct window *w = window_active();
    if (w == NULL || (w->flags & WM_FLAG_NO_FOCUS))
        return WM_KEYS_NO_TARGET;
    if (w->client == NULL)
        return WM_KEYS_DESKTOP;
    if (w->system || portal_is_portal(w->client->pid))
        return WM_KEYS_SYSTEM;
    /* A program of another account - root's on a person's desktop
     * (`sudo files`, a root task), or anyone's through `su` - never gets
     * the person's on-screen keys: the person's keyboard program would
     * type into a more privileged program. On root's own desktop the
     * person IS root, and root's programs are theirs (owner, 25 December
     * 2026). Its account is the kernel's answer when it connected
     * (main.c), and a process's account never changes. */
    if (w->client->uid != desktop.uid)
        return WM_KEYS_OTHER_ACCOUNT;
    *target = w;
    return WM_KEYS_ON;
}

/* ------------------------------------------------------------ typing -- */

static bool is_down(uint32_t key)
{
    return key < 128 && (kb.down[key / 64] & (1ull << (key % 64))) != 0;
}

static void set_down(uint32_t key, bool down)
{
    if (key >= 128)
        return;
    if (down)
        kb.down[key / 64] |= 1ull << (key % 64);
    else
        kb.down[key / 64] &= ~(1ull << (key % 64));
}

/* The modifiers a key of the keyboard's is typed with: the hardware's
 * held ones and the keyboard's held ones; the locks are the hardware's
 * turned over by the keyboard's own presses of them. */
static uint32_t modifiers_now(void)
{
    uint32_t held = 0;
    for (uint32_t k = KEY_LEFT_CTRL; k <= KEY_RIGHT_SUPER; k++)
        if (is_down(k))
            held |= modifier_bit(k);
    uint32_t hw = desktop.modifiers;
    return (hw & ~LOCKS) | held | ((hw ^ kb.locks) & LOCKS);
}

/* One key event to `w`, marked as the on-screen keyboard's. */
static void deliver(struct window *w, uint32_t key, uint32_t action, uint32_t modifiers,
                    uint32_t codepoint, uint32_t accent)
{
    if (w == NULL || w->client == NULL)
        return;
    struct wm_ev_input_from m;
    memset(&m, 0, sizeof m);
    m.input.header.type = WM_EV_INPUT;
    m.input.header.window = w->id;
    m.input.event.time_ms = uptime_ms();
    m.input.event.type = INPUT_EVENT_KEY;
    m.input.event.modifiers = (uint16_t)modifiers;
    m.input.event.key = (uint16_t)key;
    m.input.event.action = (uint16_t)action;
    m.input.event.codepoint = codepoint;
    m.input.event.accent = accent;
    m.origin = WM_INPUT_FROM_KEYBOARD;
    client_send(w->client, &m, sizeof m, -1);
}

/* Let go of every key the keyboard holds: released to the window they
 * went to (if it is still there), modifiers last so the window sees
 * them held until then. A pending dead accent is forgotten. */
static void release_all(void)
{
    struct window *w = kb.sent_to != 0 ? window_find(kb.sent_to) : NULL;
    for (int pass = 0; pass < 2; pass++)
        for (uint32_t k = 1; k < KEY_COUNT; k++) {
            if (!is_down(k) || (modifier_bit(k) != 0) != (pass == 1))
                continue;
            set_down(k, false);
            deliver(w, k, KEY_ACTION_RELEASE, modifiers_now(), 0, 0);
        }
    kb.down[0] = kb.down[1] = 0;
    kb.dead.dead = 0;
}

/* The keyboard is told: where its keys go, or why not (only a change,
 * unless `refused_key` is set: a refusal is always answered). */
static void tell(uint32_t reason, const struct window *target, uint32_t refused_key)
{
    struct client *c = client_of(kb.pid);
    if (c == NULL)
        return;
    const char *title = reason == WM_KEYS_ON && target != NULL ? target->title : "";
    uint32_t mods = modifiers_now();
    uint32_t target_id = target != NULL ? target->id : 0;
    if (refused_key == 0 && kb.told && kb.told_reason == reason &&
        kb.told_modifiers == mods && kb.told_target == target_id &&
        kb.told_dock == kb.dock_height && strcmp(kb.told_title, title) == 0)
        return;
    struct wm_ev_key_target m;
    memset(&m, 0, sizeof m);
    m.header.type = WM_EV_KEY_TARGET;
    m.header.window = kb.window;
    m.reason = reason;
    m.modifiers = mods;
    m.refused_key = refused_key;
    m.dock_height = kb.dock_height;
    strlcpy(m.title, title, sizeof m.title);
    strlcpy(m.text, reason < WM_KEYS_REASON_COUNT ? reason_words[reason] : "", sizeof m.text);
    client_send(c, &m, sizeof m, -1);
    kb.told = true;
    kb.told_reason = reason;
    kb.told_modifiers = mods;
    kb.told_target = target_id;
    kb.told_dock = kb.dock_height;
    strlcpy(kb.told_title, title, sizeof kb.told_title);
}

/* Tell it the state as it is now. */
static void tell_now(void)
{
    struct window *target;
    uint32_t reason = target_now(&target);
    tell(reason, target, 0);
}

/* K788: the layout changed (the desktop switched it): tell the keyboard
 * now, even with nothing else new, so its labels follow at once; it reads
 * the layout again on every message from us. */
void vkeys_layout_changed(void)
{
    kb.told = false;
    tell_now();
}

/* A refusal to a sender that is not (or not yet) the registered keyboard:
 * the answer goes to it, about its own window, with nothing of the
 * person's other windows in it. */
static void refuse_stranger(struct client *c, uint32_t window, uint32_t reason, uint32_t key)
{
    struct wm_ev_key_target m;
    memset(&m, 0, sizeof m);
    m.header.type = WM_EV_KEY_TARGET;
    m.header.window = window;
    m.reason = reason;
    m.refused_key = key;
    strlcpy(m.text, reason_words[reason], sizeof m.text);
    client_send(c, &m, sizeof m, -1);
}

/* Rule 6: take one key's token; false when the bucket is empty. */
static bool take_token(void)
{
    uint64_t now = desktop.now;
    uint64_t gained = (now - kb.refilled_at) * WM_KEYS_PER_SECOND / 1000;
    if (gained > 0) {
        kb.tokens = kb.tokens + gained > WM_KEYS_BURST ? WM_KEYS_BURST
                                                       : kb.tokens + (uint32_t)gained;
        kb.refilled_at = now;
    }
    if (kb.tokens == 0)
        return false;
    kb.tokens--;
    return true;
}

/* Is the person's pointer on the keyboard's contents now? Asked of the
 * stack as it is: a window raised over the keyboard since the last
 * pointer event (by a key, by a program) counts. */
static bool pointer_on_keyboard(int32_t x, int32_t y)
{
    struct window *w = kb.window != 0 ? window_find(kb.window) : NULL;
    return w != NULL && window_at(x, y) == w && window_part_at(w, x, y) == PART_CONTENT;
}

/* Rule 4: the person's pointer is on the keyboard's window now, or left
 * it moments ago (a click's message can come after the pointer moved). */
static bool person_present(void)
{
    if (pointer_on_keyboard(desktop.pointer_x, desktop.pointer_y))
        return true;
    if (kb.pointer_in) {                /* covered or left without a move */
        kb.pointer_in = false;
        kb.pointer_left = desktop.now;
    }
    return desktop.now - kb.pointer_left < WM_KEYS_POINTER_GRACE_MS;
}

/* Rule 4's stillness: how many shown windows over the keyboard's overlap
 * it (one going uncovers part of it, one coming covers part of it). */
static int windows_over(const struct window *w)
{
    int over = 0;
    bool above = false;
    for (int i = 0; i < stack_count; i++) {
        if (stack[i] == w) {
            above = true;
            continue;
        }
        if (above && !stack[i]->minimized &&
            gfx_rect_overlaps(stack[i]->frame, w->frame))
            over++;
    }
    return over;
}

/* Has the keyboard's window stayed as it is for WM_KEYS_SETTLE_MS? Looked
 * at on every key and every batch of events (vkeys_tick), so a change by
 * any path - raised, shown, moved, docked, a window over it gone - starts
 * the wait, whoever caused it. */
static bool keyboard_settled(void)
{
    struct window *w = kb.window != 0 ? window_find(kb.window) : NULL;
    if (w == NULL)
        return false;
    int over = windows_over(w);
    if ((w->frame.x != kb.seen_frame.x || w->frame.y != kb.seen_frame.y ||
         w->frame.w != kb.seen_frame.w || w->frame.h != kb.seen_frame.h) || w->minimized != kb.seen_minimized ||
        over != kb.seen_over) {
        kb.seen_frame = w->frame;
        kb.seen_minimized = w->minimized;
        kb.seen_over = over;
        kb.settled_at = desktop.now + WM_KEYS_SETTLE_MS;
    }
    return desktop.now >= kb.settled_at;
}

/* Register `c` as the keyboard, through window `w`, if it is the
 * genuine one and none is registered. */
static bool take_keyboard(struct client *c, struct window *w)
{
    if (kb.pid == c->pid)
        return true;
    if (kb.pid != 0 && client_of(kb.pid) != NULL)
        return false;                   /* one at a time */
    if (sender_rule(c) != WM_KEYS_ON)
        return false;
    memset(&kb.down, 0, sizeof kb.down);
    kb.pid = c->pid;
    kb.window = w->id;
    kb.sent_to = 0;
    kb.locks = 0;
    kb.dead.dead = 0;
    kb.tokens = WM_KEYS_BURST;
    kb.refilled_at = desktop.now;
    kb.told = false;
    kb.pointer_in = false;
    kb.pointer_left = 0;
    kb.seen_frame = w->frame;
    kb.seen_minimized = w->minimized;
    kb.seen_over = windows_over(w);
    kb.settled_at = desktop.now + WM_KEYS_SETTLE_MS;  /* it just appeared */
    if (kb.starting_pid == c->pid)
        kb.starting_pid = 0;
    return true;
}

bool vkeys_may_open_no_focus(struct client *c)
{
    return sender_rule(c) == WM_KEYS_ON;
}

void vkeys_key_send(struct client *c, const struct wm_key_send *m)
{
    uint32_t key = m->key, action = m->action;
    struct window *w = own_window(c, m->header.window);
    uint32_t who = sender_rule(c);
    if (who != WM_KEYS_ON) {
        refuse_stranger(c, m->header.window, who, key < KEY_COUNT ? key : 0);
        return;
    }
    if (w == NULL || !take_keyboard(c, w) || kb.window != w->id) {
        refuse_stranger(c, m->header.window, WM_KEYS_NO_WINDOW, key < KEY_COUNT ? key : 0);
        return;
    }
    if (key == KEY_NONE || key >= KEY_COUNT ||
        (action != KEY_ACTION_PRESS && action != KEY_ACTION_REPEAT &&
         action != KEY_ACTION_RELEASE) ||
        (action == KEY_ACTION_REPEAT && (!is_down(key) || modifier_bit(key) != 0 ||
                                         lock_bit(key) != 0))) {
        tell(WM_KEYS_BAD_KEY, NULL, key < KEY_COUNT ? key : 0);
        return;
    }
    struct window *target;
    uint32_t reason = target_now(&target);
    if (action == KEY_ACTION_RELEASE) {
        /* Letting go is always safe: to the window the press went to. */
        if (!is_down(key))
            return;
        set_down(key, false);
        struct window *to = kb.sent_to != 0 ? window_find(kb.sent_to) : NULL;
        deliver(to, key, KEY_ACTION_RELEASE, modifiers_now(), 0, 0);
        tell(reason, target, 0);        /* its modifiers changed */
        return;
    }
    if (reason == WM_KEYS_ON && !person_present())
        reason = WM_KEYS_NOT_PRESENT;
    if (reason == WM_KEYS_ON && !keyboard_settled())
        reason = WM_KEYS_JUST_SHOWN;
    /* A repeat only while the person holds a button on it: a key held by
     * the pointer, not one a program keeps going. */
    if (reason == WM_KEYS_ON && action == KEY_ACTION_REPEAT &&
        !(desktop.buttons & BUTTON_LEFT))
        reason = WM_KEYS_NOT_PRESENT;
    if (reason == WM_KEYS_ON && !take_token())
        reason = WM_KEYS_TOO_FAST;
    if (reason != WM_KEYS_ON) {
        release_all();                  /* nothing stays held behind a refusal */
        tell(reason, target, key);
        return;
    }
    if (target->id != kb.sent_to) {
        release_all();                  /* held keys belong to the old window */
        kb.sent_to = target->id;
    }
    uint32_t codepoint = 0, accent = 0;
    uint32_t lock = lock_bit(key);
    if (action == KEY_ACTION_PRESS && is_down(key))
        action = KEY_ACTION_REPEAT;     /* pressed twice without a release */
    if (lock != 0 && action == KEY_ACTION_PRESS)
        kb.locks ^= lock;               /* the lock turns over on its press */
    set_down(key, true);
    uint32_t mods = modifiers_now();
    if (modifier_bit(key) == 0 && lock == 0) {
        /* The character, as the hardware keyboard's key would type it. */
        struct input_state st;
        const struct keymap *map = NULL;
        if (input_state(&st) == 0) {
            st.layout[sizeof st.layout - 1] = '\0';
            map = keymap_find(st.layout);
        }
        if (map == NULL)
            map = keymap_default();
        keymap_translate(map, &kb.dead, (uint16_t)key, mods, &codepoint, &accent);
    }
    deliver(target, key, action, mods, codepoint, accent);
    tell(WM_KEYS_ON, target, 0);
}

/* ------------------------------------------------------------ the dock -- */

int32_t vkeys_dock_height(void)
{
    /* A minimized docked keyboard keeps no strip: the work area is whole
     * until it is shown again (vkeys_tick refreshes the layout then). */
    struct window *w = kb.dock_window != 0 ? window_find(kb.dock_window) : NULL;
    return w != NULL && !w->minimized ? kb.dock_height : 0;
}

bool vkeys_is_dock(const struct window *w)
{
    return w != NULL && kb.dock_window != 0 && w->id == kb.dock_window;
}

struct gfx_rect vkeys_dock_rect(struct gfx_rect base)
{
    int32_t h = vkeys_dock_height();
    return gfx_rect_make(base.x, base.y + base.h - h, base.w, h);
}

void vkeys_dock(struct client *c, const struct wm_dock *m)
{
    struct window *w = own_window(c, m->header.window);
    uint32_t who = sender_rule(c);
    if (who != WM_KEYS_ON || w == NULL || !take_keyboard(c, w) || kb.window != w->id ||
        m->reserved != 0) {
        refuse_stranger(c, m->header.window, who != WM_KEYS_ON ? who : WM_KEYS_NO_WINDOW, 0);
        return;
    }
    if (m->height <= 0) {
        if (kb.dock_window == w->id) {
            kb.dock_window = 0;
            kb.dock_height = 0;
            w->docked = false;
            layout_refresh();           /* the work area grows back */
            window_set_frame(w, w->dock_restore);
            w->restore = w->dock_restore;
        }
    } else {
        /* At most half of the work area as it is without a dock. */
        struct gfx_rect base = layout_base_work();
        int32_t h = m->height;
        if (h < WM_WINDOW_MIN_SIDE)
            h = WM_WINDOW_MIN_SIDE;
        if (h > base.h / 2)
            h = base.h / 2;
        if (!w->docked) {
            w->dock_restore = w->frame;
            w->maximized = w->snapped = false;
        }
        w->docked = true;
        kb.dock_window = w->id;
        kb.dock_minimized = false;      /* own_window: it is shown */
        kb.dock_height = h;
        layout_refresh();               /* refits it, and the others above */
        window_activate(w);             /* above every window (K784); keys stay */
    }
    tell_now();
}

/* ------------------------------------------------------ the lifecycle -- */

void vkeys_window_created(struct window *w)
{
    if (w->client == NULL || !(w->flags & WM_FLAG_NO_FOCUS))
        return;
    if (take_keyboard(w->client, w)) {
        tell_now();
    }
}

void vkeys_window_gone(struct window *w)
{
    if (w->id == kb.dock_window) {
        kb.dock_window = 0;
        kb.dock_height = 0;
        kb.dock_minimized = false;
        w->docked = false;
        layout_refresh();               /* maximized windows grow back */
    }
    if (kb.pid != 0 && w->id == kb.window) {
        release_all();
        kb.window = 0;
        kb.pid = 0;
    }
    if (w->id == kb.sent_to) {
        /* The window that got the held keys went: nothing to release to. */
        kb.down[0] = kb.down[1] = 0;
        kb.dead.dead = 0;
        kb.sent_to = 0;
    }
}

void vkeys_client_gone(struct client *c)
{
    if (c->pid == kb.pid) {
        release_all();
        kb.pid = 0;
        kb.window = 0;
    }
}

void vkeys_pointer(const struct input_event *e)
{
    if (kb.pid == 0)
        return;
    bool in = pointer_on_keyboard(e->x, e->y);
    if (kb.pointer_in && !in)
        kb.pointer_left = desktop.now;
    kb.pointer_in = in;
}

void vkeys_tick(void)
{
    if (kb.pid == 0)
        return;
    if (client_of(kb.pid) == NULL) {
        kb.pid = 0;
        kb.window = 0;
        return;
    }
    /* The docked keyboard minimized or shown again: the work area follows. */
    struct window *dock = kb.dock_window != 0 ? window_find(kb.dock_window) : NULL;
    if (dock != NULL && dock->minimized != kb.dock_minimized) {
        kb.dock_minimized = dock->minimized;
        layout_refresh();
    }
    (void)keyboard_settled();           /* a change starts rule 4's wait now */
    struct window *target;
    uint32_t reason = target_now(&target);
    /* Keys held for a window that no longer has them are let go. */
    if (kb.sent_to != 0 && (target == NULL || target->id != kb.sent_to) &&
        (kb.down[0] | kb.down[1]) != 0)
        release_all();
    tell(reason, target, 0);
}

void vkeys_screen_locked(void)
{
    kb.pointer_in = false;
    kb.pointer_left = 0;
    release_all();
}

/* WM_KEYBOARD_START from a program: did the person ask, through it?
 * WM_KEYS_ON, or the rule that says no (in words for the log). */
static const char *program_may_start(int64_t pid)
{
    struct process_details d;
    if (process_details(pid, &d) < 0)
        return "the program can't be looked up";
    if (d.uid != desktop.uid || (d.flags & (PROCESS_DETAIL_AGENT | PROCESS_DETAIL_ROOT_TASK)))
        return "only the person's own programs may ask - not root on another account's "
               "desktop, a root task, another account or an agent";
    /* The person just used that program's window: it has the keys, and
     * a key or a button was pressed a moment ago. A program in the
     * background, or an agent working a program's controls, can't. */
    struct window *active = window_active();
    if (active == NULL || active->client == NULL || active->client->pid != pid ||
        !desktop.person_pressed || desktop.now - desktop.person_pressed_at > WM_KEYBOARD_ASK_MS)
        return "the person didn't just ask for it in that program's window";
    if (kb.asked_ever && desktop.now - kb.asked_at < WM_KEYBOARD_START_GAP_MS)
        return "asked again too soon";
    return NULL;
}

int vkeys_keyboard_start(int64_t pid, uint32_t how)
{
    if (how > WM_KEYBOARD_FLOATING)
        return -EINVAL;
    if (pid != 0) {
        const char *no = program_may_start(pid);
        if (no != NULL) {
            program_log(LOG_PROBLEM, "desktop: the Virtual Keyboard's start asked by pid %ld "
                        "refused: %s (wm/protocol.h WM_KEYBOARD_START)", (long)pid, no);
            return -EPERM;
        }
        kb.asked_at = desktop.now;
        kb.asked_ever = true;
    }
    /* Running: show it (a click on its taskbar button would do the same).
     * Rule 4's wait starts: it may now be under the pointer. */
    struct window *w = kb.pid != 0 ? window_find(kb.window) : NULL;
    if (w != NULL) {
        window_activate(w);             /* raised and shown; never focused */
        kb.settled_at = desktop.now + WM_KEYS_SETTLE_MS;
        return 0;
    }
    /* One being started is enough: within the patience, or after it while
     * that program still runs (it may be slow, or stuck - Task Manager
     * ends it). So repeated asks never start a crowd of keyboards. */
    if (kb.starting_pid != 0) {
        struct process_details d;
        if (desktop.now - kb.starting_at < START_PATIENCE_MS)
            return 0;
        if (process_details(kb.starting_pid, &d) == 0 && !(d.flags & PROCESS_DETAIL_FINISHED))
            return -EBUSY;
        kb.starting_pid = 0;
    }
    const char *argv[2] = { WM_KEYBOARD_PROGRAM, how == WM_KEYBOARD_DOCKED ? "--dock"
                                                 : how == WM_KEYBOARD_FLOATING ? "--float"
                                                                               : NULL };
    int64_t started = program_launch_argv_pid(WM_KEYBOARD_PROGRAM, argv,
                                              argv[1] != NULL ? 2 : 1);
    if (started < 0)
        return (int)started;
    kb.starting_pid = started;
    kb.starting_at = desktop.now;
    return 0;
}

/* The Applications menu's Virtual Keyboard: as WM_KEYBOARD_START with
 * the person's saved choice, so a second click shows the running one. */
void vkeyboard_open(void)
{
    int err = vkeys_keyboard_start(0, WM_KEYBOARD_AS_SAVED);
    if (err < 0) {
        char text[160];
        snprintf(text, sizeof text, "The Virtual Keyboard couldn't be started: %s.%s",
                 error_name(err), err == -EBUSY ? " The one started before is still "
                 "starting; Task Manager can end it." : "");
        notify("Virtual Keyboard", text, "info");
    }
}
