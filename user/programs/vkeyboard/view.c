/*
 * view.c - the Virtual Keyboard's window on the toolkit: its view (the
 * strip with where keys go and the buttons; the keys, or the options),
 * its update (what each click, timer and word from the desktop does),
 * and the settings it keeps.
 *
 * THE KEYS are one KUI_CUSTOM element each (drawn by paint.c), laid out
 * by the board's tree of rows and columns with GROW weights (vk_board.h),
 * each with its name and state in the meaning tree. They follow the
 * pointer themselves (KUI_TRACK): the button down presses the key, up
 * releases it; resting on one types it with hover-to-type on. The whole
 * window is KUI_PERSON_ONLY: an agent can read what it shows but can't
 * press anything in it, and the desktop types only keys clicked by the
 * person's own pointer (wm/protocol.h, THE ON-SCREEN KEYBOARD).
 *
 * WHERE KEYS GO is always shown (docs/AI.md 3.1): "Types into <window>"
 * with a green dot, or "Keys off: <the desktop's reason>" in amber. It
 * comes from the desktop (WM_EV_KEY_TARGET, KUI_WHAT_KEY_TARGET), never
 * from a guess here.
 *
 * MOVING AND SIZING (K786). The floating keyboard moves by its title bar,
 * and also by the grip at the strip's left and by the gaps between the
 * keys: a drag that starts there is handed to the desktop (kui_begin_move,
 * WM_MOVE_START) - a press on a key always types. The docked keyboard
 * has an edge along its top: dragging it makes the keyboard taller or
 * shorter, within VK_DOCK_MIN_PX .. VK_DOCK_MAX_PX (and the desktop's
 * half of the screen), and the height is kept. Both are the person's
 * pointer only.
 *
 * SETTINGS ("vkeyboard": /config/vkeyboard.conf in the person's home):
 *   [board]  numpad, docked, sticky,      [window] width, height (points)
 *            dock_height (pixels, K786)
 *   [hover]  on, ms                       [repeat] on
 *
 * HOVER TO TYPE NEVER COMES ON FROM THE FILE. Any program of the
 * person's (and an agent working for them) can write their settings, and
 * hover to type means "resting the pointer types" - a key the person
 * didn't click. So a saved "on" only offers it: the strip shows a
 * "Hover to type?" button and it starts off; the person's own click
 * there, or on the Options switch, turns it on (both person-only: an
 * agent's or the program's own message changes nothing). While it is on
 * the strip always says "Hover to type is on", and so does the meaning
 * tree's status line.
 */
#include "vkeyboard.h"
#include "input/keymap.h"
#include "wm/wm.h"

/* -------------------------------------------------------------- settings -- */

void vk_app_init(struct vk_app *a, struct settings *prefs, bool headless)
{
    memset(a, 0, sizeof *a);
    a->prefs = prefs;
    a->headless = headless;
    a->numpad = settings_get_bool(prefs, "board", "numpad", false);
    a->docked = settings_get_bool(prefs, "board", "docked", false);
    a->sticky = settings_get_bool(prefs, "board", "sticky", true);
    a->dwell_on = false;                /* never from the file: offered */
    a->dwell_offer = settings_get_bool(prefs, "hover", "on", false);
    int64_t ms = settings_get_int(prefs, "hover", "ms", VK_DWELL_DEFAULT_MS);
    a->dwell_ms = ms < VK_DWELL_MIN_MS ? VK_DWELL_MIN_MS
                : ms > VK_DWELL_MAX_MS ? VK_DWELL_MAX_MS : (uint32_t)ms;
    a->repeat_on = settings_get_bool(prefs, "repeat", "on", true);
    int64_t dock = settings_get_int(prefs, "board", "dock_height", 0);
    if (dock >= VK_DOCK_MIN_PX && dock <= VK_DOCK_MAX_PX)
        a->dock_kept_px = (int32_t)dock;    /* else the screen's share */
    int64_t w = settings_get_int(prefs, "window", "width", 0);
    int64_t h = settings_get_int(prefs, "window", "height", 0);
    /* a size kept from before, if it is one a window can be */
    if (w >= 320 && w <= 4096 && h >= 120 && h <= 2048) {
        a->float_w = (int32_t)w;
        a->float_h = (int32_t)h;
    }
    a->pressed = a->hover = a->dwell_key = -1;
    a->repeat_delay_ms = 500;
    a->repeat_rate = 25;
    for (int i = 0; i < VK_KEYS_MAX; i++) {
        a->faces[i].app = a;
        a->faces[i].index = (uint16_t)i;
        a->faces[i].painter.paint_state = vk_paint_key;
        a->faces[i].painter.user = &a->faces[i];
    }
    a->status_painter.paint = vk_paint_status;
    a->status_painter.user = a;
    a->grip_painter.paint = vk_paint_grip;
    a->grip_painter.user = a;
    a->edge_painter.paint = vk_paint_edge;
    a->edge_painter.user = a;
}

void vk_save(struct vk_app *a)
{
    if (a->prefs == NULL)
        return;
    settings_set_bool(a->prefs, "board", "numpad", a->numpad);
    settings_set_bool(a->prefs, "board", "docked", a->docked);
    settings_set_bool(a->prefs, "board", "sticky", a->sticky);
    settings_set_bool(a->prefs, "hover", "on", a->dwell_on || a->dwell_offer);
    settings_set_int(a->prefs, "hover", "ms", a->dwell_ms);
    settings_set_bool(a->prefs, "repeat", "on", a->repeat_on);
    if (a->dock_kept_px > 0)
        settings_set_int(a->prefs, "board", "dock_height", a->dock_kept_px);
    if (a->float_w > 0 && a->float_h > 0) {
        settings_set_int(a->prefs, "window", "width", a->float_w);
        settings_set_int(a->prefs, "window", "height", a->float_h);
    }
    /* A save that fails keeps the choices for this run; the next change
     * tries again (settings.h: the file is replaced whole or not at all). */
    (void)settings_save(a->prefs);
}

void vk_float_size(const struct vk_app *a, int32_t *w, int32_t *h)
{
    /* the board at its pitch, the room round it and the strip */
    *w = (int32_t)((a->board.width_q * VK_PITCH_PT + 2) / 4) + 2 * VK_PAD_PT;
    *h = (int32_t)((a->board.height_q * VK_PITCH_PT + 2) / 4) + VK_STRIP_PT + 2 * VK_PAD_PT;
}

int32_t vk_dock_points(uint32_t screen_h, uint32_t scale)
{
    int64_t px = (int64_t)screen_h * VK_DOCK_SHARE / 100;
    if (px < VK_DOCK_MIN_PX)
        px = VK_DOCK_MIN_PX;
    if (px > VK_DOCK_MAX_PX)
        px = VK_DOCK_MAX_PX;
    if (scale < 100)
        scale = 100;
    return (int32_t)(px * 100 / scale);
}

/* Points for px pixels at scale (at least 100%), and back. */
static int32_t px_to_pt(int64_t px, uint32_t scale)
{
    return (int32_t)(px * 100 / (scale < 100 ? 100 : scale));
}

static int32_t pt_to_px(int64_t pt, uint32_t scale)
{
    return (int32_t)(pt * (scale < 100 ? 100 : scale) / 100);
}

int32_t vk_dock_height(const struct vk_app *a, uint32_t screen_h, uint32_t scale)
{
    if (a->dock_kept_px >= VK_DOCK_MIN_PX && a->dock_kept_px <= VK_DOCK_MAX_PX)
        return px_to_pt(a->dock_kept_px, scale);
    return vk_dock_points(screen_h, scale);
}

int32_t vk_dock_drag(int32_t frame_h, int32_t grab_y, int32_t y, uint32_t scale)
{
    /* the edge follows the pointer: as much taller as it went up */
    int64_t h = (int64_t)frame_h - ((int64_t)y - grab_y);
    int32_t lo = px_to_pt(VK_DOCK_MIN_PX, scale), hi = px_to_pt(VK_DOCK_MAX_PX, scale);
    return h < lo ? lo : h > hi ? hi : (int32_t)h;
}

/* --------------------------------------------------------------- the keys -- */

static const char *const mod_names[VK_MODS] = {
    "Left Shift", "Right Shift", "Left Ctrl", "Right Ctrl", "Left Alt", "Right Alt",
    "Left Super", "Right Super",
};

/* Work out each key's label, look and name from the state (after every
 * message: the view only reads them). */
static void refresh(struct vk_app *a)
{
    const struct vk_engine *e = &a->engine;
    uint32_t mods = a->modifiers | vk_engine_modifiers(e);
    struct vk_view_state v = {
        .shift = (mods & MOD_SHIFT) != 0,
        .altgr = (mods & MOD_RIGHT_ALT) != 0 && a->map != NULL && keymap_has_altgr(a->map),
        .caps = (mods & MOD_CAPS_LOCK) != 0,
        .num = (mods & MOD_NUM_LOCK) != 0,
        .fn = e->fn != VK_OFF,
    };
    bool off = a->told && a->reason != WM_KEYS_ON;
    for (uint32_t i = 0; i < a->board.key_count; i++) {
        const struct vk_key *k = &a->board.keys[i];
        struct vk_face *f = &a->faces[i];
        vk_key_label(k, a->map, &v, f->label, f->small);
        uint32_t flags = 0;
        int m = vk_mod_index(k->code);
        uint8_t held = k->kind == VK_FN ? e->fn : m >= 0 ? e->mods[m] : VK_OFF;
        if (held == VK_LATCHED)
            flags |= VKF_HELD;
        if (held == VK_LOCKED)
            flags |= VKF_LOCKED;
        if ((k->code == KEY_CAPS_LOCK && v.caps) || (k->code == KEY_NUM_LOCK && v.num) ||
            (k->code == KEY_SCROLL_LOCK && (mods & MOD_SCROLL_LOCK)))
            flags |= VKF_LIT;
        if (v.fn && k->fn_word == NULL && (k->kind == VK_CHAR || k->kind == VK_PAD))
            flags |= VKF_DIM;
        if (a->pressed == (int)i)
            flags |= VKF_DOWN;
        if (a->dwell_key == (int)i && !a->dwell_done && a->dwell_on) {
            flags |= VKF_DWELL;
            uint64_t p = (uint64_t)a->dwell_ticks * VK_DWELL_STEP_MS * 1000 / a->dwell_ms;
            f->dwell_permille = p > 1000 ? 1000 : (uint32_t)p;
        } else {
            f->dwell_permille = 0;
        }
        if (off)
            flags |= VKF_OFF;
        f->flags = flags;
        /* the name: what it is (a typing key: what it types now) and how
         * it is held */
        const char *what = k->kind == VK_CHAR || k->kind == VK_PAD ? f->label
                         : v.fn && k->fn_word != NULL ? k->fn_word : k->name;
        if (k->kind == VK_CHAR && f->label[0] == ' ')
            what = "Space";
        const char *state = held == VK_LATCHED ? ", held for the next key"
                          : held == VK_LOCKED ? ", locked"
                          : (flags & VKF_LIT) ? ", on"
                          : k->kind == VK_LOCK ? ", off" : "";
        snprintf(f->name, sizeof f->name, "%s%s%s", k->kind == VK_PAD ? "Keypad " : "",
                 what[0] != '\0' ? what : k->name, state);
        /* the painter's version: redrawn when what it shows changes */
        uint64_t h = 1469598103934665603ull;
        const unsigned char *bytes[] = { (const unsigned char *)f->label,
                                         (const unsigned char *)f->small };
        for (int b = 0; b < 2; b++)
            for (const unsigned char *c = bytes[b]; *c != '\0'; c++)
                h = (h ^ *c) * 1099511628211ull;
        h = (h ^ flags) * 1099511628211ull;
        h = (h ^ f->dwell_permille) * 1099511628211ull;
        h = (h ^ a->version) * 1099511628211ull;
        f->painter.version = h;
    }
    /* the status line's name: where keys go, the layout, what is held */
    char held[96] = "";
    size_t used = 0;
    for (int i = 0; i < VK_MODS; i++)
        if (e->mods[i] != VK_OFF) {
            int n = snprintf(held + used, sizeof held - used, "%s%s%s", used > 0 ? ", " : "",
                             mod_names[i], e->mods[i] == VK_LOCKED ? " (locked)" : "");
            if (n > 0 && (size_t)n < sizeof held - used)
                used += (size_t)n;
        }
    if (e->fn != VK_OFF && used + 4 < sizeof held)
        used += (size_t)snprintf(held + used, sizeof held - used, "%sFn", used > 0 ? ", " : "");
    if (!a->told)
        snprintf(a->status_name, sizeof a->status_name, "Waiting for the desktop. Layout %s.",
                 a->layout);
    else if (a->reason == WM_KEYS_ON)
        snprintf(a->status_name, sizeof a->status_name, "Types into %s. Layout %s.%s%s%s",
                 a->target, a->layout, used > 0 ? " Held: " : "", held,
                 a->dwell_on ? " Hover to type is on." : "");
    else
        snprintf(a->status_name, sizeof a->status_name, "Keys off: %s. Layout %s.%s",
                 a->reason_text, a->layout, a->dwell_on ? " Hover to type is on." : "");
    uint64_t h = 1469598103934665603ull;
    for (const char *c = a->status_name; *c != '\0'; c++)
        h = (h ^ (unsigned char)*c) * 1099511628211ull;
    a->status_painter.version = (h ^ a->version) * 1099511628211ull;
}

static void emit(void *user, uint32_t code, uint32_t action)
{
    struct vk_app *a = user;
    if (a->app == NULL || kui_key_send(a->app, code, action) < 0)
        a->send_failures++;
}

void vk_app_rebuild(struct vk_app *a)
{
    vk_board_build(&a->board, a->docked, a->numpad, vk_layout_iso(a->map));
    a->pressed = a->hover = a->dwell_key = -1;
    a->version++;
    refresh(a);
}

void vk_app_read_layout(struct vk_app *a, const char *layout_name)
{
    const struct keymap *map = layout_name != NULL ? keymap_find(layout_name) : NULL;
    if (map == NULL)
        map = keymap_default();
    bool changed = map != a->map;
    a->map = map;
    strlcpy(a->layout, keymap_name(map), sizeof a->layout);
    if (changed)
        vk_app_rebuild(a);
}

/* The layout the person uses now (SYS_INPUT_STATE; any program may read
 * it) and their key repeat; a self-test keeps what it set. */
static void look_at_system(struct vk_app *a)
{
    a->looks++;
    if (a->headless) {
        if (a->test_layout != NULL)
            vk_app_read_layout(a, a->test_layout);
        return;
    }
    struct input_state st;
    if (input_state(&st) == 0) {
        st.layout[sizeof st.layout - 1] = '\0';
        vk_app_read_layout(a, st.layout);
    }
    struct input_config c;
    if (input_config_get(&c) == 0 && c.repeat_delay_ms > 0 && c.repeat_rate > 0) {
        a->repeat_delay_ms = c.repeat_delay_ms;
        a->repeat_rate = c.repeat_rate;
    }
}

int vk_setup(kui_app *app, void *user)
{
    struct vk_app *a = user;
    a->app = app;
    vk_engine_init(&a->engine, a->sticky, emit, a);
    if (a->map == NULL)
        vk_app_read_layout(a, NULL);
    look_at_system(a);
    int r = kui_keyboard_window(app, MSG_TARGET);
    if (r < 0)
        return r;
    if (!a->headless) {
        int t = kui_timer_start(app, MSG_LAYOUT_TICK, VK_LAYOUT_LOOK_MS, true);
        if (t < 0)
            return t;
    }
    if (a->docked) {
        struct input_state st;
        uint32_t h = !a->headless && input_state(&st) == 0 ? st.screen_height : 1080;
        a->dock_asked_pt = vk_dock_height(a, h, kui_get_choices(kui_app_ui(app))->scale);
        r = kui_dock(app, a->dock_asked_pt);
        if (r < 0)
            return r;
    }
    refresh(a);
    return 0;
}

/* ------------------------------------------------------------------ view -- */

/* Lay out node `at` of the board inside the container open now; returns
 * the node after its subtree. `across`: the parent is a row. */
static uint32_t describe(kui_ui *ui, const struct vk_app *a, uint32_t at, bool across)
{
    const struct vk_board *b = &a->board;
    if (at >= b->node_count)
        return b->node_count;
    const struct vk_node *n = &b->nodes[at];
    struct kui_length along = KUI_GROW_BY(n->weight != 0 ? n->weight : 1);
    struct kui_length width = across ? along : KUI_GROW, height = across ? KUI_GROW : along;
    switch (n->type) {
    case VK_N_KEY: {
        const struct vk_face *f = &a->faces[n->key];
        kui_custom(ui, KUI_KEY_N("key", n->key), .width = width, .height = height,
                   .msg = MSG_KEY_BASE + n->key, .flags = KUI_TRACK | KUI_PERSON_ONLY,
                   .name = f->name, .painter = &f->painter);
        return at + 1;
    }
    case VK_N_GAP:
        /* floating: a place to hold the window by (K786) */
        if (a->docked)
            kui_box(ui, KUI_KEY_N("gap", at), .width = width, .height = height);
        else
            kui_custom(ui, KUI_KEY_N("gap", at), .width = width, .height = height,
                       .msg = MSG_GRIP, .flags = KUI_TRACK | KUI_PERSON_ONLY,
                       .name = "Move the keyboard");
        return at + 1;
    default: {
        bool row = n->type == VK_N_ROW;
        uint32_t c = at + 1;
        kui_open(ui, row ? KUI_ROW : KUI_COLUMN,
                 KUI_P(KUI_KEY_N("part", at), .width = width, .height = height));
        for (uint32_t i = 0; i < n->children && c < b->node_count; i++)
            c = describe(ui, a, c, row);
        kui_close(ui);
        return c;
    }
    }
}

/* A toggle in the strip: the button, tinted with an accent edge while on. */
static const struct kui_setter toggle_on[] = {
    KUI_SET_TOKEN(0, KUI_PR_BACKGROUND, KUI_C_ROW_SELECTED),
    KUI_SET_TOKEN(0, KUI_PR_BORDER, KUI_C_ACCENT),
};

static void toggle(kui_ui *ui, const char *label, const char *key, bool on, uint32_t msg,
                   const char *tip)
{
    char name[48];
    snprintf(name, sizeof name, "%s, %s", label, on ? "on" : "off");
    kui_button(ui, label, KUI_KEY(key), .msg = msg, .name = name, .tooltip = tip,
               .setters = on ? toggle_on : NULL, .setter_count = on ? 2 : 0);
}

static void strip(kui_ui *ui, const struct vk_app *a)
{
    kui_row(ui, KUI_KEY("strip"), .width = KUI_GROW, .height = KUI_FIXED(VK_STRIP_PT - 8),
            .gap = 8, .align_y = KUI_CENTER) {
        if (!a->docked)
            kui_custom(ui, KUI_KEY("grip"), .width = KUI_FIXED(VK_GRIP_PT), .height = KUI_GROW,
                       .msg = MSG_GRIP, .flags = KUI_TRACK | KUI_PERSON_ONLY,
                       .name = "Move the keyboard",
                       .tooltip = "Drag to move the keyboard (the gaps between the keys "
                                  "move it too)",
                       .painter = &a->grip_painter);
        kui_custom(ui, KUI_KEY("status"), .width = KUI_GROW, .height = KUI_GROW,
                   .name = a->status_name, .tooltip = a->status_name,
                   .painter = &a->status_painter);
        if (a->dwell_on)
            kui_text(ui, "Hover to type is on", KUI_KEY("hover-on"),
                     .color = KUI_TOKEN(KUI_C_ACCENT), .font = KUI_FONT(KUI_F_STRONG));
        else if (a->dwell_offer)
            kui_button(ui, "Hover to type?", KUI_KEY("hover-again"), .msg = MSG_DWELL_AGAIN,
                       .flags = KUI_PERSON_ONLY, .name = "Turn hover to type on again",
                       .tooltip = "It was on last time. It never comes back on by itself: "
                                  "click to turn it on");
        toggle(ui, "Number pad", "numpad", a->numpad, MSG_NUMPAD,
               "Show the number pad beside the keys");
        if (!a->docked)
            toggle(ui, "Sticky keys", "sticky", a->sticky, MSG_STICKY,
                   "On: Shift, Ctrl, Alt and Super stay held for the next key; "
                   "click twice to keep them. Off: held until clicked again");
        kui_button(ui, a->docked ? "Float" : "Dock", KUI_KEY("dock"), .msg = MSG_DOCK,
                   .tooltip = a->docked ? "A window you can move and size"
                                        : "Along the bottom of the screen, with windows "
                                          "fitted above it");
        kui_button(ui, a->options ? "Keys" : "Options", KUI_KEY("options"), .msg = MSG_OPTIONS,
                   .tooltip = a->options ? "Back to the keys" : "Hover to type, key repeat");
        if (a->docked)
            kui_button(ui, "Close", KUI_KEY("close"), .msg = MSG_CLOSE,
                       .tooltip = "Close the Virtual Keyboard");
    }
}

static void options(kui_ui *ui, const struct vk_app *a)
{
    char hover[48], repeat[96];
    snprintf(hover, sizeof hover, "Hover time: %u.%u s", a->dwell_ms / 1000,
             a->dwell_ms % 1000 / 100);
    snprintf(repeat, sizeof repeat, "Uses your key repeat: after %u ms, %u a second.",
             a->repeat_delay_ms, a->repeat_rate);
    kui_column(ui, KUI_KEY("options-page"), .width = KUI_GROW, .height = KUI_GROW, .gap = 10,
               .pad = { .left = 4, .top = 8, .right = 4 }) {
        kui_text(ui, "Options", .font = KUI_FONT(KUI_F_SUBTITLE));
        kui_switch(ui, "Hover to type", KUI_KEY("hover"), .checked = a->dwell_on,
                   .msg = MSG_DWELL_ON, .flags = KUI_PERSON_ONLY);
        kui_text(ui, "Rest the pointer on a key to type it, without clicking.",
                 .color = KUI_TOKEN(KUI_C_TEXT_2));
        kui_row(ui, KUI_KEY("hover-row"), .width = KUI_GROW, .gap = 12,
                .align_y = KUI_CENTER) {
            kui_text(ui, hover, .width = KUI_FIXED(140));
            kui_slider(ui, KUI_KEY("hover-ms"), .width = KUI_FIXED(240), .value = (int32_t)a->dwell_ms,
                       .min = VK_DWELL_MIN_MS, .max = VK_DWELL_MAX_MS, .step = 100,
                       .msg = MSG_DWELL_MS, .name = "Hover time",
                       .flags = a->dwell_on ? 0 : KUI_DISABLED);
        }
        kui_switch(ui, "Repeat a key while it is held", KUI_KEY("repeat"),
                   .checked = a->repeat_on, .msg = MSG_REPEAT_ON);
        kui_text(ui, repeat, .color = KUI_TOKEN(KUI_C_TEXT_2));
        kui_text(ui, "Only your own pointer types with the Virtual Keyboard: agents and "
                     "other programs can't press its keys.",
                 .width = KUI_GROW, .flags = KUI_WRAP, .color = KUI_TOKEN(KUI_C_TEXT_2));
    }
}

void vk_view(kui_ui *ui, const void *state, void *user)
{
    (void)user;
    const struct vk_app *a = state;
    int32_t fw, fh;
    kui_frame_points(ui, &fw, &fh);
    int32_t pad_x = VK_PAD_PT, pad_y = a->docked ? 8 : VK_PAD_PT;
    /* the docked edge takes the top padding's place, and a little more */
    int32_t top = a->docked ? 0 : pad_y - 4, edge = a->docked ? VK_EDGE_PT : 0;
    /* the keys keep about their shape: at most a fifth wider or taller
     * than the board's own proportions, centred in the room */
    int32_t room_w = fw - 2 * pad_x, room_h = fh - top - pad_y - 4 - edge - VK_STRIP_PT;
    int32_t max_w = room_w, max_h = room_h;
    if (a->board.height_q > 0 && a->board.width_q > 0 && room_w > 0 && room_h > 0) {
        int64_t wide = (int64_t)room_h * a->board.width_q * 6 / (a->board.height_q * 5);
        int64_t tall = (int64_t)room_w * a->board.height_q * 6 / (a->board.width_q * 5);
        if (max_w > wide)
            max_w = (int32_t)wide;
        if (max_h > tall)
            max_h = (int32_t)tall;
    }
    if (max_w < 1)
        max_w = 1;
    if (max_h < 1)
        max_h = 1;
    kui_column(ui, KUI_KEY("window"), .width = KUI_GROW, .height = KUI_GROW,
               .pad = { .left = a->docked ? 0 : pad_x, .top = top,
                        .right = a->docked ? 0 : pad_x, .bottom = pad_y },
               .gap = a->docked ? 0 : 4, .flags = KUI_PERSON_ONLY,
               .background = KUI_TOKEN(KUI_C_WINDOW)) {
        if (a->docked) {
            char edge_name[64];
            snprintf(edge_name, sizeof edge_name, "Keyboard height, %d points",
                     (int)(fh > 0 ? fh : 0));
            kui_custom(ui, KUI_KEY("edge"), .width = KUI_GROW, .height = KUI_FIXED(VK_EDGE_PT),
                       .msg = MSG_DOCK_EDGE, .flags = KUI_TRACK | KUI_PERSON_ONLY,
                       .cursor = KUI_CURSOR_RESIZE_UD, .name = edge_name,
                       .tooltip = "Drag to make the keyboard taller or shorter",
                       .painter = &a->edge_painter);
        }
        kui_column(ui, KUI_KEY("body"), .width = KUI_GROW, .height = KUI_GROW, .gap = 4,
                   .pad = { .left = a->docked ? pad_x : 0, .top = a->docked ? 4 : 0,
                            .right = a->docked ? pad_x : 0 }) {
            strip(ui, a);
            if (a->options) {
                options(ui, a);
            } else {
                kui_row(ui, KUI_KEY("room"), .width = KUI_GROW, .height = KUI_GROW,
                        .align_x = KUI_CENTER, .align_y = KUI_CENTER) {
                    kui_open(ui, KUI_ROW,
                             KUI_P(KUI_KEY("keys"), .width = KUI_GROW, .height = KUI_GROW,
                                   .max_width = (uint16_t)(max_w > 65535 ? 65535 : max_w),
                                   .max_height = (uint16_t)(max_h > 65535 ? 65535 : max_h),
                                   .name = a->docked ? "Keys, docked" : "Keys"));
                    /* the board's root row's children */
                    const struct vk_node *root = &a->board.nodes[0];
                    uint32_t c = 1;
                    for (uint32_t i = 0; i < root->children && c < a->board.node_count; i++)
                        c = describe(ui, a, c, true);
                    kui_close(ui);
                }
            }
        }
    }
}

/* ----------------------------------------------------------------- update -- */

static void stop_dwell(struct vk_app *a)
{
    if (a->dwell_timer > 0)
        kui_timer_stop(a->app, a->dwell_timer);
    a->dwell_timer = 0;
    a->dwell_key = -1;
    a->dwell_ticks = 0;
    a->dwell_done = false;
}

static void stop_repeat(struct vk_app *a)
{
    if (a->repeat_timer > 0)
        kui_timer_stop(a->app, a->repeat_timer);
    a->repeat_timer = 0;
    a->repeating = false;
}

static void key_message(struct vk_app *a, uint32_t index, const struct kui_msg *m)
{
    if (index >= a->board.key_count)
        return;
    /* Only the person's own pointer presses keys (the toolkit already
     * refuses agents: KUI_PERSON_ONLY; the program itself never does). */
    if (m->source != KUI_SOURCE_PERSON)
        return;
    const struct vk_key *k = &a->board.keys[index];
    switch (m->what) {
    case KUI_WHAT_DOWN:
        if (m->button > 1)
            return;                     /* the left button only */
        stop_dwell(a);
        stop_repeat(a);
        a->pressed = (int)index;
        vk_engine_down(&a->engine, k, m->last == 2);
        if (a->repeat_on && vk_engine_can_repeat(&a->engine)) {
            int t = kui_timer_start(a->app, MSG_REPEAT_TICK, a->repeat_delay_ms, false);
            a->repeat_timer = t > 0 ? t : 0;
        }
        break;
    case KUI_WHAT_UP:
        if (a->pressed < 0)
            return;
        stop_repeat(a);
        a->pressed = -1;
        vk_engine_up(&a->engine);
        break;
    case KUI_WHAT_PRESS:
        /* a person's activation that isn't the pointer (an assistive
         * tool driving the meaning tree for them): a click */
        vk_engine_down(&a->engine, k, false);
        vk_engine_up(&a->engine);
        break;
    case KUI_WHAT_HOVER:
        a->hover = (int)index;
        if (a->dwell_on && a->pressed < 0 && a->dwell_key != (int)index) {
            stop_dwell(a);
            int t = kui_timer_start(a->app, MSG_DWELL_TICK, VK_DWELL_STEP_MS, true);
            if (t > 0) {
                a->dwell_timer = t;
                a->dwell_key = (int)index;
            }
        }
        break;
    case KUI_WHAT_LEAVE:
        if (a->hover == (int)index)
            a->hover = -1;
        if (a->dwell_key == (int)index)
            stop_dwell(a);
        break;
    default:
        break;
    }
}

static void dwell_tick(struct vk_app *a)
{
    if (a->dwell_key < 0 || a->dwell_done || !a->dwell_on ||
        (uint32_t)a->dwell_key >= a->board.key_count) {
        stop_dwell(a);
        return;
    }
    a->dwell_ticks++;
    if ((uint64_t)a->dwell_ticks * VK_DWELL_STEP_MS >= a->dwell_ms) {
        const struct vk_key *k = &a->board.keys[a->dwell_key];
        vk_engine_down(&a->engine, k, false);
        vk_engine_up(&a->engine);
        /* typed once: the pointer must leave the key to type it again */
        if (a->dwell_timer > 0)
            kui_timer_stop(a->app, a->dwell_timer);
        a->dwell_timer = 0;
        a->dwell_done = true;
    }
}

static void repeat_tick(struct vk_app *a)
{
    if (a->pressed < 0 || !a->repeat_on || !vk_engine_repeat(&a->engine)) {
        stop_repeat(a);
        return;
    }
    if (!a->repeating) {
        a->repeating = true;
        uint32_t every = a->repeat_rate > 0 ? 1000 / a->repeat_rate : 40;
        int t = kui_timer_start(a->app, MSG_REPEAT_TICK, every > 0 ? every : 1, true);
        a->repeat_timer = t > 0 ? t : 0;
    }
}

static void target_message(struct vk_app *a, const struct kui_msg *m)
{
    if (m->raw == NULL || m->raw_size < sizeof(struct wm_keys_info))
        return;
    const struct wm_keys_info *info = m->raw;
    a->told = true;
    a->reason = info->reason;
    a->modifiers = info->modifiers;
    a->dock_px = info->dock_height;
    strlcpy(a->target, info->title, sizeof a->target);
    strlcpy(a->reason_text, info->text, sizeof a->reason_text);
    if (info->refused_key != 0) {
        /* refused: the desktop let go of everything it held for us */
        vk_engine_forget(&a->engine);
        stop_repeat(a);
    } else {
        vk_engine_sync(&a->engine, info->modifiers);
    }
    look_at_system(a);
}

/* K786: a drag on the grip or a gap moves the window - handed to the
 * desktop once per press, as soon as it moves (a press there types
 * nothing either way). The person's left button only. */
static void grip_message(struct vk_app *a, const struct kui_msg *m)
{
    if (m->source != KUI_SOURCE_PERSON || a->docked)
        return;
    switch (m->what) {
    case KUI_WHAT_DOWN:
        a->moving = false;
        break;
    case KUI_WHAT_DRAG:
        if (!a->moving && m->button == 1 && kui_begin_move(a->app, 0) == 0)
            a->moving = true;
        break;
    case KUI_WHAT_UP:
        a->moving = false;
        break;
    default:
        break;
    }
}

/* K786: the docked keyboard's edge held and dragged: the dock follows
 * the pointer within the limits; the height is kept when it is let go. */
static void edge_message(struct vk_app *a, const struct kui_msg *m)
{
    if (m->source != KUI_SOURCE_PERSON || !a->docked)
        return;
    uint32_t scale = kui_get_choices(kui_app_ui(a->app))->scale;
    switch (m->what) {
    case KUI_WHAT_DOWN:
        if (m->button != 1)
            return;
        a->sizing = true;
        a->size_grab_y = m->y;
        break;
    case KUI_WHAT_DRAG: {
        if (!a->sizing)
            return;
        int32_t fw, fh;
        kui_frame_points(kui_app_ui(a->app), &fw, &fh);
        int32_t want = vk_dock_drag(fh, a->size_grab_y, m->y, scale);
        if (want != a->dock_asked_pt && kui_dock(a->app, want) == 0)
            a->dock_asked_pt = want;
        break;
    }
    case KUI_WHAT_UP:
        if (!a->sizing)
            return;
        a->sizing = false;
        if (a->dock_asked_pt > 0) {
            int32_t px = pt_to_px(a->dock_asked_pt, scale);
            a->dock_kept_px = px < VK_DOCK_MIN_PX ? VK_DOCK_MIN_PX
                            : px > VK_DOCK_MAX_PX ? VK_DOCK_MAX_PX : px;
            vk_save(a);
        }
        break;
    default:
        break;
    }
}

/* The window's size now, in points, kept as the floating size. */
static void remember_size(struct vk_app *a)
{
    if (a->docked || a->app == NULL)
        return;
    int32_t w, h;
    kui_frame_points(kui_app_ui(a->app), &w, &h);
    if (w >= 320 && h >= 120) {
        a->float_w = w;
        a->float_h = h;
    }
}

void vk_update(kui_app *app, void *state, const struct kui_msg *m, void *user)
{
    (void)user;
    struct vk_app *a = state;
    a->app = app;
    if (m->msg >= MSG_KEY_BASE && m->msg < MSG_KEY_BASE + VK_KEYS_MAX) {
        key_message(a, m->msg - MSG_KEY_BASE, m);
        refresh(a);
        return;
    }
    switch (m->msg) {
    case MSG_NUMPAD: {
        int32_t before = a->board.width_q;
        vk_engine_release_all(&a->engine);
        stop_repeat(a);
        stop_dwell(a);
        a->numpad = !a->numpad;
        vk_app_rebuild(a);
        if (!a->docked) {
            /* the window grows or shrinks by the pad, keys the same size */
            int32_t w, h;
            kui_frame_points(kui_app_ui(app), &w, &h);
            int32_t room = w - 2 * VK_PAD_PT;
            int32_t now = before > 0 ? (int32_t)((int64_t)room * a->board.width_q / before) : room;
            (void)kui_resize(app, now + 2 * VK_PAD_PT, h);
            a->float_w = now + 2 * VK_PAD_PT;
            a->float_h = h;
        }
        vk_save(a);
        break;
    }
    case MSG_STICKY:
        vk_engine_release_all(&a->engine);
        a->sticky = !a->sticky;
        a->engine.sticky = a->sticky;
        vk_save(a);
        break;
    case MSG_DOCK: {
        vk_engine_release_all(&a->engine);
        stop_repeat(a);
        stop_dwell(a);
        remember_size(a);
        a->docked = !a->docked;
        a->options = false;
        vk_app_rebuild(a);
        int32_t height = 0;
        if (a->docked) {
            struct input_state st;
            uint32_t h = !a->headless && input_state(&st) == 0 ? st.screen_height : 1080;
            height = vk_dock_height(a, h, kui_get_choices(kui_app_ui(app))->scale);
        }
        (void)kui_dock(app, height);
        a->dock_asked_pt = height;
        a->sizing = a->moving = false;
        vk_save(a);
        break;
    }
    case MSG_OPTIONS:
        a->options = !a->options;
        stop_dwell(a);
        break;
    case MSG_CLOSE:
        vk_engine_release_all(&a->engine);
        remember_size(a);
        vk_save(a);
        kui_quit(app, 0);
        break;
    case MSG_DWELL_ON:
    case MSG_DWELL_AGAIN:
        /* Only the person turns hover to type on (the window is
         * KUI_PERSON_ONLY; the program's own messages count for nothing). */
        if (m->source != KUI_SOURCE_PERSON)
            break;
        a->dwell_on = m->msg == MSG_DWELL_AGAIN || m->value != 0;
        a->dwell_offer = false;
        stop_dwell(a);
        vk_save(a);
        break;
    case MSG_DWELL_MS:
        a->dwell_ms = m->value < VK_DWELL_MIN_MS ? VK_DWELL_MIN_MS
                    : m->value > VK_DWELL_MAX_MS ? VK_DWELL_MAX_MS : (uint32_t)m->value;
        vk_save(a);
        break;
    case MSG_REPEAT_ON:
        a->repeat_on = m->value != 0;
        stop_repeat(a);
        vk_save(a);
        break;
    case MSG_TARGET:
        /* the desktop tells us of a new layout (K788): target_message
         * looks once, after the modifiers are in step (audit 17 L14:
         * it used to look twice) */
        if (m->what == KUI_WHAT_KEY_TARGET)
            target_message(a, m);
        break;
    case MSG_GRIP:
        grip_message(a, m);
        break;
    case MSG_DOCK_EDGE:
        edge_message(a, m);
        break;
    case MSG_DWELL_TICK:
        dwell_tick(a);
        break;
    case MSG_REPEAT_TICK:
        repeat_tick(a);
        break;
    case MSG_LAYOUT_TICK:
        look_at_system(a);
        break;
    default:
        break;
    }
    refresh(a);
}
